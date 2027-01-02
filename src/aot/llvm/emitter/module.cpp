#ifndef DISABLE_JIT

#include "aot/llvm/emitter/internal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <unordered_map>

using namespace nari::bytecode;
using namespace nari::jit;
using namespace nari::jit::abi;
using namespace nari::jit::ir;

namespace nari {
namespace aot {

using namespace detail;

void LlvmModuleEmitter::emit_module_entry(
    const nari::bytecode::Chunk &chunk,
    const std::vector<uint8_t> &chunk_bytes,
    bool static_metadata,
    bool has_async,
    bool has_delegate,
    const AotRuntimeFeatures &features,
    const std::string &source_path,
    const std::vector<LlvmFunctionDesc> &functions,
    const std::vector<LlvmLeafDesc> &leaves
) {
    if (static_metadata && features.minimal_entry) {
        // Debug codegen uses direct literal pointers so disassemblers see string references.
        const bool debug_literals = features.debug_codegen;
        std::vector<std::string> literal_names(chunk.strings.size());
        for (size_t i = 0; i < chunk.strings.size(); ++i) {
            if (!runtime_string_consts_.count(static_cast<uint32_t>(i))) {
                continue;
            }
            const std::string &text = chunk.strings[i];
            std::vector<uint8_t> bytes(8 + text.size() + (debug_literals ? 1 : 0), 0);
            const uint64_t len = static_cast<uint64_t>(text.size());
            std::memcpy(bytes.data(), &len, sizeof(len));
            if (!text.empty()) {
                std::memcpy(bytes.data() + 8, text.data(), text.size());
            }
            literal_names[i] = "@.mlit_" + std::to_string(i);
            emit_private_bytes_global(literal_names[i], bytes.data(), bytes.size(), 8);
        }
        if (!debug_literals) {
            std::string arr;
            if (chunk.strings.empty()) {
                arr = "@nari_aot_minimal_strings = private unnamed_addr constant [1 x i64] zeroinitializer, align 8";
            } else {
                arr = "@nari_aot_minimal_strings = private unnamed_addr constant [" + std::to_string(chunk.strings.size()) + " x i64] [\n";
                for (size_t i = 0; i < chunk.strings.size(); ++i) {
                    if (literal_names[i].empty()) {
                        arr += "  i64 " + std::to_string(Value::NB_NONE);
                    } else {
                        arr += "  i64 add (i64 ptrtoint (ptr " + literal_names[i] + " to i64), i64 " + std::to_string(NARI_AOT_STATIC_STRING_TAG) + ")";
                    }
                    arr += (i + 1 < chunk.strings.size()) ? ",\n" : "\n";
                }
                arr += "], align 8";
            }
            module_globals_.push_back(std::move(arr));
        }

        std::string main_sym;
        for (const auto &fd : functions) {
            if (fd.func_index == chunk.main_func_idx) {
                main_sym = fd.symbol;
                break;
            }
        }
        if (main_sym.empty() && !functions.empty()) {
            main_sym = functions[0].symbol;
        }
        line("%struct.NariAotMinimalModule = type { i32, i32, ptr, ptr }");
        line("@nari_aot_module = private unnamed_addr constant %struct.NariAotMinimalModule {");
        line("  i32 " + std::to_string(NARI_AOT_ABI_VERSION) + ",");
        line("  i32 0,");
        line("  ptr @" + main_sym + ",");
        line(std::string("  ptr ") + (debug_literals ? "null" : "@nari_aot_minimal_strings"));
        line("}, align 8");
        line("define i32 @main(i32 %argc, ptr %argv) {");
        line("  %rc = call i32 @nari_aot_run_minimal(ptr @nari_aot_module, i32 %argc, ptr %argv)");
        line("  ret i32 %rc");
        line("}");
#if defined(_WIN32)
        // Minimal modules still define empty builtin tables so Windows linkers
        // can resolve references from unused runtime helper sections.
        line("%struct.NariAotNamedBuiltin = type { ptr, ptr }");
        line("%struct.NariAotInternalBuiltin = type { i32, i32, ptr, ptr }");
        line("@nari_aot_global_builtins = constant [1 x %struct.NariAotNamedBuiltin] zeroinitializer, align 8");
        line("@nari_aot_global_builtin_count = constant i64 0, align 8");
        line("@nari_aot_method_builtins = constant [1 x %struct.NariAotNamedBuiltin] zeroinitializer, align 8");
        line("@nari_aot_method_builtin_count = constant i64 0, align 8");
        line("@nari_aot_internal_builtins = constant [1 x %struct.NariAotInternalBuiltin] zeroinitializer, align 8");
        line("@nari_aot_internal_builtin_count = constant i64 0, align 8");
#endif
        emit_common_metadata();
        prune_unused_declarations();
        return;
    }

    // Emit chunk_bytes (hybrid builds) or static metadata (pure native builds).
    if (static_metadata) {
        emit_static_metadata(chunk, has_async, has_delegate, features);
    } else if (chunk_bytes.empty()) {
        module_globals_.push_back("@nari_aot_chunk_data = private unnamed_addr constant [1 x i8] zeroinitializer, align 8");
    } else {
        emit_private_bytes_global("@nari_aot_chunk_data", chunk_bytes.data(), chunk_bytes.size(), 8);
    }

    std::vector<uint8_t> src_bytes(source_path.begin(), source_path.end());
    src_bytes.push_back(0);
    emit_private_bytes_global("@nari_aot_source_path", src_bytes.data(), src_bytes.size(), 8);

    if (features.debug_codegen) {
        std::vector<uint32_t> debug_string_idxs(runtime_string_consts_.begin(), runtime_string_consts_.end());
        std::sort(debug_string_idxs.begin(), debug_string_idxs.end());
        for (uint32_t idx : debug_string_idxs) {
            if (idx >= chunk.strings.size()) {
                continue;
            }
            const std::string &text = chunk.strings[idx];
            std::vector<uint8_t> bytes(text.begin(), text.end());
            bytes.push_back(0);
            emit_private_bytes_global("@.dstr_" + std::to_string(idx), bytes.data(), bytes.size(), 1);
        }
        module_globals_.push_back("@nari_aot_debug_literal_sink = private global ptr null, align 8");
    }

    // NariAotFunction layout
    line("%struct.NariAotFunction = type { i32, i32, ptr, ptr }");
    line("%struct.NariAotLeafFunction = type { i32, i32, ptr }");
    if (functions.empty()) {
        line("@nari_aot_fn_table = private unnamed_addr constant [1 x %struct.NariAotFunction] zeroinitializer, align 8");
    } else {
        out_.append("@nari_aot_fn_table = private unnamed_addr constant [");
        out_.append(std::to_string(functions.size()));
        out_.append(" x %struct.NariAotFunction] [\n");
        for (size_t i = 0; i < functions.size(); ++i) {
            out_.append("  %struct.NariAotFunction { i32 ");
            out_.append(std::to_string(functions[i].func_index));
            out_.append(", i32 ");
            out_.append(functions[i].param1_no_escape ? "1" : "0");
            out_.append(", ptr @");
            out_.append(functions[i].symbol);
            out_.append(", ptr ");
            if (functions[i].fast_symbol.empty()) {
                out_.append("null");
            } else {
                out_.append("@");
                out_.append(functions[i].fast_symbol);
            }
            out_.append(i + 1 < functions.size() ? " },\n" : " }\n");
        }
        out_.append("], align 8\n");
    }

    if (leaves.empty()) {
        // Empty leaf table is represented by a null pointer.
    } else {
        out_.append("@nari_aot_leaf_table = private unnamed_addr constant [");
        out_.append(std::to_string(leaves.size()));
        out_.append(" x %struct.NariAotLeafFunction] [\n");
        for (size_t i = 0; i < leaves.size(); ++i) {
            out_.append("  %struct.NariAotLeafFunction { i32 ");
            out_.append(std::to_string(leaves[i].func_index));
            out_.append(", i32 0, ptr @");
            out_.append(leaves[i].symbol);
            out_.append(i + 1 < leaves.size() ? " },\n" : " }\n");
        }
        out_.append("], align 8\n");
    }

    // struct NariAotModule { i32 abi_version, i32 flags, ptr chunk_data, i64 chunk_size,
    //                        ptr functions, i64 function_count, ptr source_path,
    //                        ptr leaf_functions, i64 leaf_function_count, ptr metadata }
    line("%struct.NariAotModule = type { i32, i32, ptr, i64, ptr, i64, ptr, ptr, i64, ptr }");
    TextBuilder ms;
    ms.append("@nari_aot_module = private unnamed_addr constant %struct.NariAotModule {\n")
        .append("  i32 ")
        .append(NARI_AOT_ABI_VERSION)
        .append(",\n")
        .append("  i32 ")
        .append((static_metadata ? NARI_AOT_MODULE_FLAG_STATIC_METADATA : 0u))
        .append(",\n")
        .append("  ptr ")
        .append((static_metadata ? "null" : "@nari_aot_chunk_data"))
        .append(",\n")
        .append("  i64 ")
        .append((static_metadata ? 0u : chunk_bytes.size()))
        .append(",\n")
        .append("  ptr @nari_aot_fn_table,\n")
        .append("  i64 ")
        .append(functions.size())
        .append(",\n")
        .append("  ptr @nari_aot_source_path,\n")
        .append("  ptr ")
        .append((leaves.empty() ? "null" : "@nari_aot_leaf_table"))
        .append(",\n")
        .append("  i64 ")
        .append(leaves.size())
        .append(",\n")
        .append("  ptr ")
        .append((static_metadata ? "@nari_aot_metadata" : "null"))
        .append("\n")
        .append("}, align 8\n\n");
    ms.append("define i32 @main(i32 %argc, ptr %argv) {\n")
        .append("  %rc = call i32 @nari_aot_run(ptr @nari_aot_module, i32 %argc, ptr %argv)\n")
        .append("  ret i32 %rc\n")
        .append("}\n");

    // emit builtin tables for only the builtins this program uses
    std::unordered_set<std::string> used_names;
    std::unordered_set<uint16_t> used_internal_ids;
    auto add_str_idx = [&](uint16_t sidx) {
        if (sidx < chunk.strings.size()) {
            const std::string &s = chunk.strings[sidx];
            used_names.insert(s);
            if (s.rfind("<std>/", 0) == 0) {
                if (s == "<std>/process") {
                    // builtin_process_stdin resolves these two public builtins by name.
                    used_names.insert("read_all");
                    used_names.insert("read_line");
                }
                const auto &native = native_module_exports(nari::module_origin_for_std_name(s.substr(6)));
                for (const auto &e : native) {
                    used_internal_ids.insert(e.builtin_id);
                }
            }
        }
    };
    std::unordered_set<uint32_t> live_func_indices;
    live_func_indices.reserve(functions.size());
    for (const auto &fd : functions) {
        live_func_indices.insert(fd.func_index);
    }
    for (uint32_t fn_idx = 0; fn_idx < chunk.functions.size(); ++fn_idx) {
        if (!live_func_indices.count(fn_idx)) {
            continue;
        }
        const FunctionMeta &fn = chunk.functions[fn_idx];
        const ByteArray &code = fn.code;
        if (code.empty()) {
            continue;
        }
        for (size_t pc = 0; pc < code.size();) {
            const OpCode op = static_cast<OpCode>(code[pc]);
            const size_t sz = decoded_instruction_size(code, pc);
            if (sz == 0) {
                break;
            }
            if (pc + 3 <= code.size()) {
                uint16_t op16 = static_cast<uint16_t>((static_cast<uint16_t>(code[pc + 1]) << 8) | code[pc + 2]);
                switch (op) {
                    case OpCode::OP_LOAD_BUILTIN:
                        used_internal_ids.insert(op16);
                        break;
                    case OpCode::OP_LOAD_CONST:
                        if (op16 < fn.constants.size() && fn.constants[op16].type == Constant::Type::STRING) {
                            const uint32_t sidx = fn.constants[op16].string_idx;
                            if (sidx < chunk.strings.size()) {
                                const std::string &s = chunk.strings[sidx];
                                if (s.rfind("<std>/", 0) == 0) {
                                    if (s == "<std>/process") {
                                        used_names.insert("read_all");
                                        used_names.insert("read_line");
                                    }
                                    const auto &native = native_module_exports(nari::module_origin_for_std_name(s.substr(6)));
                                    for (const auto &e : native) {
                                        used_internal_ids.insert(e.builtin_id);
                                    }
                                }
                            }
                        }
                        break;
                    case OpCode::OP_FORMAT_VALUE:
                        if (op16 != 0xFFFF) {
                            used_names.insert("__format_value");
                        }
                        break;
                    case OpCode::OP_LOAD_GLOBAL:
                    case OpCode::OP_STORE_GLOBAL:
                    case OpCode::OP_STR_APPEND_GLOBAL:
                    case OpCode::OP_GET_PROPERTY:
                    case OpCode::OP_SET_PROPERTY:
                    case OpCode::OP_CALL_METHOD:
                        add_str_idx(op16);
                        break;
                    default:
                        break;
                }
            }
            pc += sz;
        }
    }

    struct NamedB {
        const char *name;
        const char *sym;
    };
    struct IntB {
        uint32_t id;
        const char *name;
        const char *sym;
    };
    std::vector<NamedB> used_globals;
    std::vector<NamedB> used_methods;
    std::vector<IntB> used_internals;
    std::unordered_set<std::string> declared_thunks;

#define COLLECT_AOT_GLOBAL(bname, method)                                                                                                                      \
    if (used_names.count(bname)) {                                                                                                                             \
        used_globals.push_back({bname, "nari_aot_bg_" #method});                                                                                               \
    }
    BUILTIN_FUNCTIONS(COLLECT_AOT_GLOBAL)
#undef COLLECT_AOT_GLOBAL

#define COLLECT_AOT_METHOD(bname, method)                                                                                                                      \
    if (used_names.count(bname)) {                                                                                                                             \
        used_methods.push_back({bname, "nari_aot_bm_" #method});                                                                                               \
    }
    METHOD_ONLY_BUILTINS(COLLECT_AOT_METHOD)
#undef COLLECT_AOT_METHOD

#define COLLECT_AOT_INTERNAL(bname, method)                                                                                                                    \
    if (used_internal_ids.count(static_cast<uint16_t>(InternalBuiltin::method)) || used_names.count(bname)) {                                                  \
        used_internals.push_back({static_cast<uint32_t>(InternalBuiltin::method), bname, "nari_aot_bi_" #method});                                             \
    }
    INTERNAL_BUILTIN_ALL_LISTS(COLLECT_AOT_INTERNAL)
#undef COLLECT_AOT_INTERNAL

    auto declare_thunk = [&](const char *sym) {
        if (direct_builtin_decls_.count(sym)) {
            return;
        }
        if (declared_thunks.insert(sym).second) {
            line(std::string("declare i64 @") + sym + "(ptr, ptr, i64, ptr)");
        }
    };
    size_t bstr_id = 0;
    auto emit_bstr = [&](const char *s) -> std::string {
        std::string gname = "@.nbstr_" + std::to_string(bstr_id++);
        size_t slen = std::strlen(s);
        out_.append(gname);
        out_.append(" = private unnamed_addr constant [");
        out_.append(std::to_string(slen + 1));
        out_.append(" x i8] c\"");
        for (size_t i = 0; i < slen; ++i) {
            uint8_t c = static_cast<uint8_t>(s[i]);
            if (c >= 32 && c < 127 && c != '"' && c != '\\') {
                out_.push_back(static_cast<char>(c));
            } else {
                char hex[4];
                std::snprintf(hex, sizeof(hex), "\\%02X", c);
                out_.append(hex);
            }
        }
        out_.append("\\00\", align 1\n");
        return gname;
    };

    line("%struct.NariAotNamedBuiltin = type { ptr, ptr }");
    line("%struct.NariAotInternalBuiltin = type { i32, i32, ptr, ptr }");

    auto emit_named_table = [&](const char *tbl_sym, const char *cnt_sym, const std::vector<NamedB> &items) {
        if (items.empty()) {
            line(std::string("@") + tbl_sym + " = constant [1 x %struct.NariAotNamedBuiltin] zeroinitializer, align 8");
        } else {
            std::vector<std::string> str_syms;
            str_syms.reserve(items.size());
            for (const auto &it : items) {
                declare_thunk(it.sym);
                str_syms.push_back(emit_bstr(it.name));
            }
            out_.append("@");
            out_.append(tbl_sym);
            out_.append(" = constant [");
            out_.append(std::to_string(items.size()));
            out_.append(" x %struct.NariAotNamedBuiltin] [\n");
            for (size_t i = 0; i < items.size(); ++i) {
                out_.append("  %struct.NariAotNamedBuiltin { ptr ");
                out_.append(str_syms[i]);
                out_.append(", ptr @");
                out_.append(items[i].sym);
                out_.append(i + 1 < items.size() ? " },\n" : " }\n");
            }
            out_.append("], align 8\n");
        }
        line(std::string("@") + cnt_sym + " = constant i64 " + std::to_string(items.size()) + ", align 8");
    };

    emit_named_table("nari_aot_global_builtins", "nari_aot_global_builtin_count", used_globals);
    emit_named_table("nari_aot_method_builtins", "nari_aot_method_builtin_count", used_methods);

    if (used_internals.empty()) {
        line("@nari_aot_internal_builtins = constant [1 x %struct.NariAotInternalBuiltin] zeroinitializer, align 8");
    } else {
        std::vector<std::string> str_syms;
        str_syms.reserve(used_internals.size());
        for (const auto &it : used_internals) {
            declare_thunk(it.sym);
            str_syms.push_back(emit_bstr(it.name));
        }
        out_.append("@nari_aot_internal_builtins = constant [");
        out_.append(std::to_string(used_internals.size()));
        out_.append(" x %struct.NariAotInternalBuiltin] [\n");
        for (size_t i = 0; i < used_internals.size(); ++i) {
            out_.append("  %struct.NariAotInternalBuiltin { i32 ");
            out_.append(std::to_string(used_internals[i].id));
            out_.append(", i32 0, ptr ");
            out_.append(str_syms[i]);
            out_.append(", ptr @");
            out_.append(used_internals[i].sym);
            out_.append(i + 1 < used_internals.size() ? " },\n" : " }\n");
        }
        out_.append("], align 8\n");
    }
    line("@nari_aot_internal_builtin_count = constant i64 " + std::to_string(used_internals.size()) + ", align 8");
    if (sharded_) {
        for (const auto &fd : functions) {
            if (!defined_fn_funcs_.count(fd.func_index)) {
                line("declare void @" + fd.symbol + "(ptr)");
            }
            if (!fd.fast_symbol.empty() && !defined_fast_funcs_.count(fd.func_index)) {
                line("declare hidden i64 @" + fd.fast_symbol + "(ptr, i64, i64, i64)");
            }
        }
    }
    emit_cross_shard_fast_decls();
    emit_common_metadata();
    out_.append(ms.str());
    prune_unused_declarations();
}

void LlvmModuleEmitter::prune_unused_declarations() {
    auto is_ident_char = [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '$' || c == '-';
    };
    std::unordered_map<std::string, uint32_t> uses;
    for (size_t i = 0; i < out_.size(); ++i) {
        if (out_[i] != '@') {
            continue;
        }
        size_t j = i + 1;
        while (j < out_.size() && is_ident_char(static_cast<unsigned char>(out_[j]))) {
            ++j;
        }
        if (j > i + 1) {
            uses[out_.substr(i, j - i)]++;
            i = j - 1;
        }
    }
    std::string kept;
    kept.reserve(out_.size());
    for (size_t pos = 0; pos < out_.size();) {
        size_t nl = out_.find('\n', pos);
        size_t end = (nl == std::string::npos) ? out_.size() : nl;
        bool drop = false;
        if (end - pos >= 8 && out_.compare(pos, 8, "declare ") == 0) {
            size_t at = out_.find('@', pos);
            if (at != std::string::npos && at < end) {
                size_t j = at + 1;
                while (j < end && is_ident_char(static_cast<unsigned char>(out_[j]))) {
                    ++j;
                }
                if (j > at + 1) {
                    auto it = uses.find(out_.substr(at, j - at));
                    drop = (it == uses.end() || it->second <= 1);
                }
            }
        }
        if (!drop) {
            kept.append(out_, pos, (nl == std::string::npos ? out_.size() : nl + 1) - pos);
        }
        pos = (nl == std::string::npos) ? out_.size() : nl + 1;
    }
    out_.swap(kept);
}

void LlvmModuleEmitter::emit_cross_shard_fast_decls() {
    if (!sharded_) {
        return;
    }
    for (const auto &kv : called_fast_funcs_) {
        if (!defined_fast_funcs_.count(kv.first)) {
            std::string decl = "declare hidden fastcc i64 @nari_aot_fast_" + std::to_string(kv.first) + "(ptr";
            for (uint32_t a = 0; a < kv.second; ++a) {
                decl += ", i64";
            }
            decl += ")";
            line(decl);
        }
    }
}

void LlvmModuleEmitter::emit_common_metadata() {
    for (const std::string &g : module_globals_) {
        line(g);
    }
    for (const std::string &sym : direct_builtin_decls_) {
        line("declare i64 @" + sym + "(ptr, ptr, i64, ptr)");
    }
    line("attributes #0 = { cold }");
    line("!0 = !{!\"nari_tbaa\"}");
    line("!1 = !{!\"vm_meta\", !0, i64 0}");
    line("!2 = !{!\"heap_hdr\", !0, i64 0}");
    line("!3 = !{!\"val_elem\", !0, i64 0}");
    line("!4 = !{!1, !1, i64 0}");
    line("!5 = !{!2, !2, i64 0}");
    line("!6 = !{!3, !3, i64 0}");
    line("!7 = !{!\"branch_weights\", i32 2000, i32 1}");
    line("!8 = !{!\"branch_weights\", i32 1, i32 2000}");
    line("!9 = distinct !{!9, !10}");
    line("!10 = !{!\"llvm.loop.unroll.full\"}");
    line("!11 = !{!\"llvm.loop.unroll.count\", i32 4}");
}

void LlvmModuleEmitter::emit_shard_footer() {
    emit_cross_shard_fast_decls();
    emit_common_metadata();
    prune_unused_declarations();
}

} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
