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

void LlvmModuleEmitter::emit_static_metadata(const nari::bytecode::Chunk &chunk, bool has_async, bool has_delegate, const AotRuntimeFeatures &features) {
    using namespace nari::bytecode;
    line("%struct.NariAotString = type { i32, i32 }");
    line("%struct.NariAotConstant = type { i32, i32, i64 }");
    line("%struct.NariAotFunctionMeta = type { %struct.NariAotString, i64, i32, i16, i16, i8, i8, i16 }");
    line("%struct.NariAotTypeField = type { %struct.NariAotString, %struct.NariAotString, i64, i64 }");
    line("%struct.NariAotTypeDecl = type { %struct.NariAotString, %struct.NariAotString, ptr, i64, i64 }");
    line("%struct.NariAotClassField = type { %struct.NariAotString, i64, i64 }");
    line("%struct.NariAotClassMethod = type { %struct.NariAotString, i64, i64, i64, i64, i64 }");
    line("%struct.NariAotClassDecl = type { %struct.NariAotString, %struct.NariAotString, ptr, i64, ptr, i64, ptr, i64, i64, i64, i64 }");
    line("%struct.NariAotEnumVariant = type { %struct.NariAotString, i64, ptr, i64 }");
    line("%struct.NariAotEnumDecl = type { %struct.NariAotString, ptr, i64, ptr, i64 }");
    line("%struct.NariAotMetadata = type { ptr, i64, ptr, i64, ptr, i64, ptr, i64, ptr, i64, i64, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr }");

    std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> str_cache;
    std::string string_blob;
    size_t meta_id = 0;
    auto intern_string = [&](const std::string &s) -> std::pair<uint32_t, uint32_t> {
        auto it = str_cache.find(s);
        if (it != str_cache.end()) {
            return it->second;
        }
        const uint32_t off = static_cast<uint32_t>(string_blob.size());
        string_blob.append(s);
        auto entry = std::make_pair(off, static_cast<uint32_t>(s.size()));
        str_cache.emplace(s, entry);
        return entry;
    };
    auto str_ref = [&](const std::string &s) -> std::string {
        auto [off, len] = intern_string(s);
        return "{ i32 " + std::to_string(off) + ", i32 " + std::to_string(len) + " }";
    };
    auto emit_string_array = [&](const std::vector<std::string> &vals) -> std::string {
        if (vals.empty()) {
            return {};
        }
        std::string name = "@.mstrarr_" + std::to_string(meta_id++);
        std::string decl = name + " = private unnamed_addr constant [" + std::to_string(vals.size()) + " x %struct.NariAotString] [\n";
        for (size_t i = 0; i < vals.size(); ++i) {
            decl += "  %struct.NariAotString " + str_ref(vals[i]);
            decl += (i + 1 < vals.size()) ? ",\n" : "\n";
        }
        decl += "], align 8";
        module_globals_.push_back(std::move(decl));
        return name;
    };

    // String table (dense after AOT compaction).
    {
        std::string decl = "@nari_aot_metadata_strings = private unnamed_addr constant [" + std::to_string(chunk.strings.size()) +
                           " x %struct.NariAotString] [" + (chunk.strings.empty() ? "" : "\n");
        for (size_t i = 0; i < chunk.strings.size(); ++i) {
            std::string entry = "  %struct.NariAotString " + str_ref(chunk.strings[i]);
            entry += (i + 1 < chunk.strings.size()) ? ",\n" : "\n";
            decl += entry;
        }
        decl += "], align 8";
        module_globals_.push_back(std::move(decl));
    }

    // Function metadata pointer table (null for enum-constructor placeholders).
    std::vector<std::string> fn_ptrs;
    fn_ptrs.reserve(chunk.functions.size());
    for (size_t i = 0; i < chunk.functions.size(); ++i) {
        const FunctionMeta &fm = chunk.functions[i];
        if (!fm.variant_name.empty()) {
            fn_ptrs.push_back("null");
            continue;
        }
        // Generated code embeds constants directly, so pure-native FunctionMeta
        // does not need a constant pool.
        const InlineClassification cls = jit_classify_inline(fm);
        std::string fname = "@.mfn_" + std::to_string(meta_id++);
        std::string decl = fname + " = private unnamed_addr constant %struct.NariAotFunctionMeta {\n";
        decl += "  %struct.NariAotString " + str_ref(fm.name) + ",\n";
        decl += "  i64 " + std::to_string(cls.imm) + ",\n";
        decl += "  i32 " + std::to_string(fm.var_names.size()) + ",\n";
        decl += "  i16 " + std::to_string(fm.capture_count) + ",\n";
        decl += "  i16 " + std::to_string(fm.rest_param_index) + ",\n";
        decl += "  i8 " + std::to_string(fm.param_count) + ",\n";
        decl += "  i8 " + std::to_string(static_cast<int>(cls.kind)) + ",\n";
        decl += "  i16 0\n";
        decl += "}, align 8";
        module_globals_.push_back(std::move(decl));
        fn_ptrs.push_back(fname);
    }
    {
        std::string decl =
            "@nari_aot_metadata_functions = private unnamed_addr constant [" + std::to_string(fn_ptrs.size()) + " x ptr] [" + (fn_ptrs.empty() ? "" : "\n");
        for (size_t i = 0; i < fn_ptrs.size(); ++i) {
            decl += "  ptr " + fn_ptrs[i];
            decl += (i + 1 < fn_ptrs.size()) ? ",\n" : "\n";
        }
        decl += "], align 8";
        module_globals_.push_back(std::move(decl));
    }

    // Type metadata.
    std::string types_sym = "null";
    if (!chunk.types.empty()) {
        std::vector<std::string> type_entries;
        type_entries.reserve(chunk.types.size());
        for (const TypeInfo &ti : chunk.types) {
            std::string fields_ptr = "null";
            if (!ti.fields.empty()) {
                std::string fname = "@.mtypefields_" + std::to_string(meta_id++);
                std::string decl = fname + " = private unnamed_addr constant [" + std::to_string(ti.fields.size()) + " x %struct.NariAotTypeField] [\n";
                for (size_t i = 0; i < ti.fields.size(); ++i) {
                    const TypeFieldInfo &fi = ti.fields[i];
                    decl += "  %struct.NariAotTypeField { %struct.NariAotString " + str_ref(fi.name) + ", %struct.NariAotString " + str_ref(fi.type_name) +
                            ", i64 " + std::to_string(fi.fixed_array_count) + ", i64 " + std::to_string(fi.is_array ? 1 : 0) + " }";
                    decl += (i + 1 < ti.fields.size()) ? ",\n" : "\n";
                }
                decl += "], align 8";
                module_globals_.push_back(std::move(decl));
                fields_ptr = fname;
            }
            std::string entry = "{ %struct.NariAotString " + str_ref(ti.name) + ", %struct.NariAotString " + str_ref(ti.alias_target) + ", ptr " + fields_ptr +
                                ", i64 " + std::to_string(ti.fields.size()) + ", i64 " + std::to_string(ti.is_union ? 1 : 0) + " }";
            type_entries.push_back(std::move(entry));
        }
        types_sym = "@.mtypes_" + std::to_string(meta_id++);
        std::string decl = types_sym + " = private unnamed_addr constant [" + std::to_string(type_entries.size()) + " x %struct.NariAotTypeDecl] [\n";
        for (size_t i = 0; i < type_entries.size(); ++i) {
            decl += "  %struct.NariAotTypeDecl " + type_entries[i];
            decl += (i + 1 < type_entries.size()) ? ",\n" : "\n";
        }
        decl += "], align 8";
        module_globals_.push_back(std::move(decl));
    }

    // Class metadata (only classes retained by compaction).
    std::vector<const ClassDecl *> class_decls;
    class_decls.reserve(chunk.class_init_idx.size());
    for (const auto &entry : chunk.class_init_idx) {
        if (entry.first) {
            class_decls.push_back(entry.first);
        }
    }
    std::sort(class_decls.begin(), class_decls.end(), [](const ClassDecl *a, const ClassDecl *b) { return a->name < b->name; });
    std::string classes_sym = "null";
    if (!class_decls.empty()) {
        std::vector<std::string> class_entries;
        for (const ClassDecl *cd : class_decls) {
            std::string gen_ptr = "null";
            if (!cd->generic_params.empty()) {
                gen_ptr = emit_string_array(cd->generic_params);
            }
            std::string fields_ptr = "null";
            if (!cd->fields.empty()) {
                std::string fname = "@.mclassfields_" + std::to_string(meta_id++);
                std::string decl = fname + " = private unnamed_addr constant [" + std::to_string(cd->fields.size()) + " x %struct.NariAotClassField] [\n";
                for (size_t i = 0; i < cd->fields.size(); ++i) {
                    const ClassField &f = cd->fields[i];
                    decl += "  %struct.NariAotClassField { %struct.NariAotString " + str_ref(f.name) + ", i64 " +
                            std::to_string(static_cast<int>(f.visibility)) + ", i64 " + std::to_string(f.is_static ? 1 : 0) + " }";
                    decl += (i + 1 < cd->fields.size()) ? ",\n" : "\n";
                }
                decl += "], align 8";
                module_globals_.push_back(std::move(decl));
                fields_ptr = fname;
            }
            std::string methods_ptr = "null";
            if (!cd->methods.empty()) {
                std::string mname = "@.mclassmethods_" + std::to_string(meta_id++);
                std::string decl = mname + " = private unnamed_addr constant [" + std::to_string(cd->methods.size()) + " x %struct.NariAotClassMethod] [\n";
                for (size_t i = 0; i < cd->methods.size(); ++i) {
                    const ClassMethod &m = cd->methods[i];
                    uint64_t fplus = 0;
                    auto mit = chunk.method_func_idx.find(&m);
                    if (mit != chunk.method_func_idx.end()) {
                        fplus = mit->second + 1;
                    }
                    uint64_t min_params = 0;
                    bool has_rest = false;
                    for (const Param &p : m.params) {
                        if (p.is_rest) {
                            has_rest = true;
                        } else if (!p.default_value && !p.is_optional) {
                            ++min_params;
                        }
                    }
                    const uint64_t packed_params = static_cast<uint64_t>(m.params.size()) | (min_params << 16) | (has_rest ? (uint64_t{1} << 63) : 0);
                    decl += "  %struct.NariAotClassMethod { %struct.NariAotString " + str_ref(m.name) + ", i64 " +
                            std::to_string(static_cast<int>(m.visibility)) + ", i64 " + std::to_string(m.is_static ? 1 : 0) + ", i64 " +
                            std::to_string(m.is_constructor ? 1 : 0) + ", i64 " + std::to_string(packed_params) + ", i64 " + std::to_string(fplus) + " }";
                    decl += (i + 1 < cd->methods.size()) ? ",\n" : "\n";
                }
                decl += "], align 8";
                module_globals_.push_back(std::move(decl));
                methods_ptr = mname;
            }
            uint64_t init_idx = UINT64_MAX;
            auto iit = chunk.class_init_idx.find(cd);
            if (iit != chunk.class_init_idx.end()) {
                init_idx = iit->second;
            }
            uint64_t static_idx = 0;
            uint64_t has_static = 0;
            auto sit = chunk.class_static_init_idx.find(cd);
            if (sit != chunk.class_static_init_idx.end()) {
                has_static = 1;
                static_idx = sit->second;
            }
            std::string entry = "{ %struct.NariAotString " + str_ref(cd->name) + ", %struct.NariAotString " + str_ref(cd->parent_name) + ", ptr " + gen_ptr +
                                ", i64 " + std::to_string(cd->generic_params.size()) + ", ptr " + fields_ptr + ", i64 " + std::to_string(cd->fields.size()) +
                                ", ptr " + methods_ptr + ", i64 " + std::to_string(cd->methods.size()) + ", i64 " +
                                (init_idx == UINT64_MAX ? std::string("-1") : std::to_string(init_idx)) + ", i64 " + std::to_string(has_static) + ", i64 " +
                                std::to_string(static_idx) + " }";
            class_entries.push_back(std::move(entry));
        }
        classes_sym = "@.mclasses_" + std::to_string(meta_id++);
        std::string decl = classes_sym + " = private unnamed_addr constant [" + std::to_string(class_entries.size()) + " x %struct.NariAotClassDecl] [\n";
        for (size_t i = 0; i < class_entries.size(); ++i) {
            decl += "  %struct.NariAotClassDecl " + class_entries[i];
            decl += (i + 1 < class_entries.size()) ? ",\n" : "\n";
        }
        decl += "], align 8";
        module_globals_.push_back(std::move(decl));
    }

    // Enum metadata: only enums whose variant names are actually referenced
    // by live code (or by live enum method bodies) are emitted.
    std::unordered_set<std::string> used_strings(chunk.strings.begin(), chunk.strings.end());
    std::vector<const EnumDecl *> used_enums;
    for (const auto &entry : Parser::get_all_registered_enums()) {
        const EnumDecl *decl = entry.second;
        if (!decl) {
            continue;
        }
        bool used = false;
        for (const auto &variant : decl->variants) {
            if (used_strings.count(variant.name) || used_strings.count(decl->name + "::" + variant.name)) {
                used = true;
                break;
            }
        }
        if (used) {
            used_enums.push_back(decl);
        }
    }
    std::string enums_sym = "null";
    if (!used_enums.empty()) {
        std::vector<std::string> enum_entries;
        for (const EnumDecl *decl : used_enums) {
            std::string gen_ptr = "null";
            if (!decl->generic_params.empty()) {
                gen_ptr = emit_string_array(decl->generic_params);
            }
            std::vector<std::string> var_entries;
            for (const auto &variant : decl->variants) {
                uint64_t kind = 0;
                std::vector<std::string> field_names;
                if (variant.is_struct()) {
                    kind = 3;
                    for (const auto &tf : variant.named_fields) {
                        field_names.push_back(tf.name);
                    }
                } else if (variant.is_tuple()) {
                    kind = variant.tuple_fields.size() == 1 ? 1 : 2;
                }
                std::string fptr = "null";
                if (!field_names.empty()) {
                    fptr = emit_string_array(field_names);
                }
                var_entries.push_back(
                    "{ %struct.NariAotString " + str_ref(variant.name) + ", i64 " + std::to_string(kind) + ", ptr " + fptr + ", i64 " +
                    std::to_string(field_names.size()) + " }"
                );
            }
            std::string vname = "@.menumvars_" + std::to_string(meta_id++);
            std::string vdecl = vname + " = private unnamed_addr constant [" + std::to_string(var_entries.size()) + " x %struct.NariAotEnumVariant] [\n";
            for (size_t i = 0; i < var_entries.size(); ++i) {
                vdecl += "  %struct.NariAotEnumVariant " + var_entries[i];
                vdecl += (i + 1 < var_entries.size()) ? ",\n" : "\n";
            }
            vdecl += "], align 8";
            module_globals_.push_back(std::move(vdecl));
            enum_entries.push_back(
                "{ %struct.NariAotString " + str_ref(decl->name) + ", ptr " + gen_ptr + ", i64 " + std::to_string(decl->generic_params.size()) + ", ptr " +
                vname + ", i64 " + std::to_string(var_entries.size()) + " }"
            );
        }
        enums_sym = "@.menums_" + std::to_string(meta_id++);
        std::string decl = enums_sym + " = private unnamed_addr constant [" + std::to_string(enum_entries.size()) + " x %struct.NariAotEnumDecl] [\n";
        for (size_t i = 0; i < enum_entries.size(); ++i) {
            decl += "  %struct.NariAotEnumDecl " + enum_entries[i];
            decl += (i + 1 < enum_entries.size()) ? ",\n" : "\n";
        }
        decl += "], align 8";
        module_globals_.push_back(std::move(decl));
    }

    if (string_blob.empty()) {
        string_blob.push_back('\0');
    }
    emit_private_bytes_global("@nari_aot_metadata_string_blob", reinterpret_cast<const uint8_t *>(string_blob.data()), string_blob.size(), 1);

    auto find_run_hook = [&](const char *fn_name, bool skip_noop) -> uint32_t {
        for (size_t i = 0; i < chunk.functions.size(); ++i) {
            const FunctionMeta &fn = chunk.functions[i];
            if (fn.name != fn_name) {
                continue;
            }
            if (skip_noop) {
                bool noop = true;
                for (size_t pc = 0; pc < fn.code.size();) {
                    const OpCode op = static_cast<OpCode>(fn.code[pc]);
                    const size_t sz = decoded_instruction_size(fn.code, pc);
                    if (sz == 0 || (op != OpCode::OP_LOAD_NONE && op != OpCode::OP_RETURN && op != OpCode::OP_POP && op != OpCode::OP_LOAD_VAR &&
                                    op != OpCode::OP_STORE_VAR)) {
                        noop = false;
                        break;
                    }
                    pc += sz;
                }
                if (noop) {
                    return UINT32_MAX;
                }
            }
            return static_cast<uint32_t>(i);
        }
        return UINT32_MAX;
    };
    auto emit_run_hook = [&](const char *symbol, uint32_t fn_idx) {
        line(std::string("define i64 @") + symbol + "(ptr %vm) {");
        line("  %r = call i64 @aot_call_user_slow(ptr %vm, i32 " + std::to_string(fn_idx) + ", i32 0, i64 0, i64 0, i64 0, i64 0, i64 0, i64 0)");
        line("  ret i64 %r");
        line("}");
    };
    const uint32_t run_start_idx = find_run_hook("start", false);
    const uint32_t run_stdlib_idx = find_run_hook("__stdlib_init__", true);
    const bool has_run_start = run_start_idx != UINT32_MAX;
    const bool has_run_stdlib = run_stdlib_idx != UINT32_MAX;
    if (has_run_start) {
        emit_run_hook("nari_aot_run_start", run_start_idx);
    }
    if (has_run_stdlib) {
        emit_run_hook("nari_aot_run_stdlib_init", run_stdlib_idx);
    }

    const bool need_value_hooks = features.needs_value_format || !used_enums.empty();
    const bool need_entry_error_hook = !used_enums.empty();
    std::string hooks_sym = "null";
    if (need_value_hooks || features.needs_print_format || need_entry_error_hook || has_run_start || has_run_stdlib) {
        if (need_value_hooks) {
            line("declare void @nari_aot_format_value_impl(ptr, i1, ptr)");
            line("declare void @nari_aot_print_value_impl(ptr)");
        }
        if (features.needs_print_format) {
            line("declare void @nari_aot_print_format_impl(ptr, i64)");
        }
        if (need_entry_error_hook) {
            line("declare i1 @nari_aot_report_entry_error_impl(ptr, ptr)");
        }
        line("%struct.AotRuntimeHooks = type { ptr, ptr, ptr, ptr, ptr, ptr }");
        line("@nari_aot_runtime_hooks = private unnamed_addr constant %struct.AotRuntimeHooks {");
        line(std::string("  ptr ") + (need_value_hooks ? "@nari_aot_format_value_impl" : "null") + ",");
        line(std::string("  ptr ") + (need_value_hooks ? "@nari_aot_print_value_impl" : "null") + ",");
        line(std::string("  ptr ") + (features.needs_print_format ? "@nari_aot_print_format_impl" : "null") + ",");
        line(std::string("  ptr ") + (need_entry_error_hook ? "@nari_aot_report_entry_error_impl" : "null") + ",");
        line(std::string("  ptr ") + (has_run_start ? "@nari_aot_run_start" : "null") + ",");
        line(std::string("  ptr ") + (has_run_stdlib ? "@nari_aot_run_stdlib_init" : "null"));
        line("}, align 8");
        hooks_sym = "@nari_aot_runtime_hooks";
    }

    line("@nari_aot_metadata = private unnamed_addr constant %struct.NariAotMetadata {");
    line("  ptr @nari_aot_metadata_strings,");
    line("  i64 " + std::to_string(chunk.strings.size()) + ",");
    line("  ptr @nari_aot_metadata_functions,");
    line("  i64 " + std::to_string(chunk.functions.size()) + ",");
    line("  ptr " + types_sym + ",");
    line("  i64 " + std::to_string(chunk.types.size()) + ",");
    line("  ptr " + classes_sym + ",");
    line("  i64 " + std::to_string(class_decls.size()) + ",");
    line("  ptr " + enums_sym + ",");
    line("  i64 " + std::to_string(used_enums.size()) + ",");
    line("  i64 " + std::to_string(chunk.main_func_idx) + ",");
    line(std::string("  ptr ") + (chunk.types.empty() ? "null" : "@nari_aot_load_types") + ",");
    line(std::string("  ptr ") + (class_decls.empty() ? "null" : "@nari_aot_load_classes") + ",");
    line(std::string("  ptr ") + (used_enums.empty() ? "null" : "@nari_aot_load_enums") + ",");
    line(std::string("  ptr ") + (class_decls.empty() ? "null" : "@nari_aot_instantiate_class") + ",");
    line(std::string("  ptr ") + (used_enums.empty() ? "null" : "@nari_aot_register_enums") + ",");
    line(std::string("  ptr ") + (class_decls.empty() ? "null" : "@nari_aot_static_fields") + ",");
    line(std::string("  ptr ") + (has_async ? "@nari_aot_run_event_loop" : "null") + ",");
    line(std::string("  ptr ") + (used_enums.empty() ? "null" : "@nari_aot_make_variant") + ",");
    line(std::string("  ptr ") + (has_delegate ? "@nari_aot_delegate_call" : "null") + ",");
    line("  ptr @nari_aot_metadata_string_blob,");
    line("  ptr " + hooks_sym);
    line("}, align 8");
}

} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
