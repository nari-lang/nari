#include "aot/aot_compiler.h"
#include "aot/aot_abi.h"
#include "aot/llvm_emitter.h"

#include "bytecode/bytecode.h"
#include "bytecode/bytecode_serializer.h"
#include "core_types.h"
#include "jit/ir.h"
#include "jit/ir_build.h"
#include "jit/ir_opt.h"
#include "parser_api.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <queue>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace nari {
namespace aot {

static std::string find_file_in_runtime_dirs(const char *argv0, const char *filename) {
    auto check_dir = [filename](const std::string &dir) -> std::string {
        if (dir.empty()) return {};
        std::string cand = dir + (dir.back() == '/' ? "" : "/") + filename;
        return ::access(cand.c_str(), R_OK) == 0 ? cand : std::string();
    };

    char exe_path[4096];
    ssize_t n = ::readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (n > 0) {
        exe_path[n] = '\0';
        std::string dir(exe_path);
        size_t slash = dir.rfind('/');
        if (slash != std::string::npos) {
            dir.resize(slash);
            if (std::string found = check_dir(dir); !found.empty()) return found;
            size_t up = dir.rfind('/');
            if (up != std::string::npos) {
                std::string parent = (up == 0) ? std::string("/") : dir.substr(0, up);
                for (const char *sub : { "lib", "lib64" }) {
                    if (std::string found = check_dir(parent + "/" + sub); !found.empty()) return found;
                }
            }
        }
    }

    if (argv0 && *argv0) {
        std::string dir(argv0);
        size_t slash = dir.rfind('/');
        if (slash != std::string::npos) {
            dir.resize(slash);
            if (std::string found = check_dir(dir); !found.empty()) return found;
        }
    }

#ifdef NARI_AOT_BUILD_DIR
    if (std::string found = check_dir(NARI_AOT_BUILD_DIR); !found.empty()) return found;
#endif

    if (::access(filename, R_OK) == 0) {
        return std::string(filename);
    }
    return {};
}

namespace {

struct SubsystemUsage {
    bool uses_eval = false;
    bool uses_regex = false;
    bool uses_archive = false;
    bool uses_ffi = false;
    bool uses_hash = false;
    bool uses_http = false;
    bool uses_io = false;
    bool uses_delegate = false;
};

static SubsystemUsage analyze_subsystems(const nari::bytecode::Chunk &chunk) {
    using namespace nari::bytecode;
    SubsystemUsage u;
    for (const std::string &s : chunk.strings) {
        if (s == "eval") u.uses_eval = true;
        else if (s == "Delegate" || s.rfind("delegate_", 0) == 0) u.uses_delegate = true;
        else if (s.rfind("__regex_", 0) == 0 || s == "Regex") u.uses_regex = true;
        else if (s.rfind("__archive_", 0) == 0 || s == "Archive") { u.uses_archive = true; u.uses_io = true; }
        else if (s.rfind("__ffi_", 0) == 0 || s == "ffi") u.uses_ffi = true;
        else if (s.rfind("__hash_", 0) == 0 || s == "Hash") u.uses_hash = true;
        else if (s.rfind("__http_", 0) == 0 || s == "HTTP" || s == "http" || s == "http_get" || s == "http_post" ||
                 s == "http_fetch" || s == "http_request" || s.rfind("__net_", 0) == 0 || s == "Net" || s == "net") {
            u.uses_http = true;
            u.uses_io = true;
        } else if (s.rfind("__fs_", 0) == 0 || s.rfind("__udp_", 0) == 0 || s == "__process_exec" ||
                   s == "__process_stdin" || s == "<std>/fs" || s == "<std>/io" || s == "<std>/net" ||
                   s == "sleep" || s == "setTimeout" || s == "setInterval" || s == "set_timeout" ||
                   s == "set_interval" || s == "clear_interval" || s == "readFile" || s == "read_file" ||
                   s == "writeFile" || s == "write_file" || s == "appendFile" || s == "append_file" ||
                   s == "listDir" || s == "list_dir" || s == "mkdirAll" || s == "mkdir_all" ||
                   s == "deleteFile" || s == "delete_file" || s == "fileExists" || s == "file_exists" ||
                   s == "isDirectory" || s == "is_directory" || s == "isSymlink" || s == "is_symlink" ||
                   s == "rename" || s == "exec" || s == "stdin") {
            u.uses_io = true;
        }
    }
    for (const FunctionMeta &fn : chunk.functions) {
        const ByteArray &code = fn.code;
        for (size_t pc = 0; pc < code.size();) {
            const OpCode op = static_cast<OpCode>(code[pc]);
            const size_t size = decoded_instruction_size(code, pc);
            if (size == 0) break;
            if (op == OpCode::OP_MAKE_REGEX) {
                u.uses_regex = true;
            } else if (op == OpCode::OP_SPAWN) {
                u.uses_io = true;
            }
            pc += size;
        }
    }
    // check if bytecode actually references eval
    if (u.uses_eval) {
        u.uses_eval = false;
        uint32_t eval_idx = UINT32_MAX;
        for (uint32_t i = 0; i < chunk.strings.size(); ++i) {
            if (chunk.strings[i] == "eval") {
                eval_idx = i;
                break;
            }
        }
        for (const FunctionMeta &fn : chunk.functions) {
            const ByteArray &code = fn.code;
            for (size_t pc = 0; pc < code.size();) {
                const OpCode op = static_cast<OpCode>(code[pc]);
                const size_t size = decoded_instruction_size(code, pc);
                if (size == 0) break;
                if ((op == OpCode::OP_LOAD_GLOBAL || op == OpCode::OP_STORE_GLOBAL || op == OpCode::OP_STR_APPEND_GLOBAL) &&
                    pc + 3 <= code.size()) {
                    const uint16_t idx = static_cast<uint16_t>((code[pc + 1] << 8) | code[pc + 2]);
                    if (idx == eval_idx) {
                        u.uses_eval = true;
                        break;
                    }
                }
                pc += size;
            }
            if (u.uses_eval) break;
        }
    }
    return u;
}

// conservative whole-program reachability for AOT dead function elimination
static std::vector<bool> compute_reachable_functions(const nari::bytecode::Chunk &chunk, bool uses_eval) {
    using namespace nari::bytecode;
    const size_t nfuncs = chunk.functions.size();
    std::vector<bool> reachable(nfuncs, uses_eval);
    if (uses_eval || nfuncs == 0) {
        return reachable;
    }

    std::unordered_map<std::string, std::vector<uint32_t>> funcs_by_name;
    funcs_by_name.reserve(nfuncs);
    uint32_t main_idx = UINT32_MAX;
    uint32_t stdlib_init_idx = UINT32_MAX;
    for (uint32_t i = 0; i < nfuncs; ++i) {
        const auto &fm = chunk.functions[i];
        funcs_by_name[fm.name].push_back(i);
        if (fm.name == "<main>") main_idx = i;
        else if (fm.name == "__stdlib_init__") stdlib_init_idx = i;
    }
    if (main_idx == UINT32_MAX) {
        main_idx = static_cast<uint32_t>(nfuncs - 1);
    }

    std::unordered_map<std::string, std::vector<uint32_t>> class_methods;
    for (const auto &entry : Parser::get_all_registered_classes()) {
        const ClassDecl *cd = entry.second;
        if (!cd) continue;
        auto &vec = class_methods[cd->name];
        for (const ClassDecl *cur = cd; cur != nullptr;) {
            const std::string prefix = cur->name + ".";
            for (uint32_t i = 0; i < nfuncs; ++i) {
                if (chunk.functions[i].name.rfind(prefix, 0) == 0) {
                    vec.push_back(i);
                }
            }
            for (const auto &m : cur->methods) {
                auto it = chunk.method_func_idx.find(&m);
                if (it != chunk.method_func_idx.end() && it->second < nfuncs) {
                    vec.push_back(it->second);
                }
            }
            cur = !cur->parent_name.empty() ? Parser::get_registered_class(cur->parent_name) : nullptr;
        }
    }

    std::unordered_map<std::string, std::vector<uint32_t>> keyed_stdlib_funcs;
    std::unordered_set<uint32_t> deferred_stdlib_funcs;
    if (stdlib_init_idx != UINT32_MAX) {
        const FunctionMeta &fn = chunk.functions[stdlib_init_idx];
        const ByteArray &code = fn.code;
        std::string pending_key;
        for (size_t pc = 0; pc < code.size();) {
            const OpCode op = static_cast<OpCode>(code[pc]);
            const size_t size = decoded_instruction_size(code, pc);
            if (size == 0) break;
            if (op == OpCode::OP_LOAD_CONST && pc + 3 <= code.size()) {
                const uint16_t cidx = static_cast<uint16_t>((code[pc + 1] << 8) | code[pc + 2]);
                if (cidx < fn.constants.size() && fn.constants[cidx].type == Constant::Type::STRING &&
                    fn.constants[cidx].string_idx < chunk.strings.size()) {
                    pending_key = chunk.strings[fn.constants[cidx].string_idx];
                } else {
                    pending_key.clear();
                }
            } else if (op == OpCode::OP_LOAD_GLOBAL && pc + 3 <= code.size() && !pending_key.empty()) {
                const uint16_t sidx = static_cast<uint16_t>((code[pc + 1] << 8) | code[pc + 2]);
                if (sidx < chunk.strings.size()) {
                    auto fit = funcs_by_name.find(chunk.strings[sidx]);
                    if (fit != funcs_by_name.end()) {
                        for (uint32_t fidx : fit->second) {
                            keyed_stdlib_funcs[pending_key].push_back(fidx);
                            deferred_stdlib_funcs.insert(fidx);
                        }
                    }
                }
                pending_key.clear();
            } else {
                pending_key.clear();
            }
            pc += size;
        }
    }

    std::queue<uint32_t> work;
    std::unordered_set<std::string> triggered_keys;
    auto mark = [&](uint32_t idx) {
        if (idx < nfuncs && !reachable[idx]) {
            reachable[idx] = true;
            work.push(idx);
        }
    };
    auto trigger_key = [&](const std::string &key) {
        if (!triggered_keys.insert(key).second) return;
        if (auto it = keyed_stdlib_funcs.find(key); it != keyed_stdlib_funcs.end()) {
            for (uint32_t fidx : it->second) mark(fidx);
        }
        if (auto cit = class_methods.find(key); cit != class_methods.end()) {
            for (uint32_t fidx : cit->second) mark(fidx);
        }
    };

    mark(main_idx);
    if (stdlib_init_idx != UINT32_MAX) mark(stdlib_init_idx);
    if (auto sit = funcs_by_name.find("start"); sit != funcs_by_name.end()) {
        for (uint32_t fidx : sit->second) mark(fidx);
    }
    for (uint32_t i = 0; i < nfuncs; ++i) {
        const std::string &nm = chunk.functions[i].name;
        const std::string suffix = ".__static_init__";
        if (nm.size() >= suffix.size() && nm.compare(nm.size() - suffix.size(), suffix.size(), suffix) == 0) {
            mark(i);
        }
    }

    while (!work.empty()) {
        const uint32_t idx = work.front();
        work.pop();
        const FunctionMeta &fn = chunk.functions[idx];
        const ByteArray &code = fn.code;
        const bool is_stdlib_init = (idx == stdlib_init_idx);

        if (!is_stdlib_init) {
            for (const Constant &c : fn.constants) {
                if (c.type == Constant::Type::STRING && c.string_idx < chunk.strings.size()) {
                    trigger_key(chunk.strings[c.string_idx]);
                } else if (c.type == Constant::Type::FUNCTION) {
                    mark(c.func_idx);
                }
            }
        }

        for (size_t pc = 0; pc < code.size();) {
            const OpCode op = static_cast<OpCode>(code[pc]);
            const size_t size = decoded_instruction_size(code, pc);
            if (size == 0) break;
            auto read_u16 = [&](size_t off) -> uint16_t {
                return static_cast<uint16_t>((code[pc + off] << 8) | code[pc + off + 1]);
            };
            switch (op) {
                case OpCode::OP_LOAD_GLOBAL:
                case OpCode::OP_STORE_GLOBAL:
                case OpCode::OP_STR_APPEND_GLOBAL:
                    if (pc + 3 <= code.size()) {
                        const uint16_t sidx = read_u16(1);
                        if (sidx < chunk.strings.size()) {
                            const std::string &name = chunk.strings[sidx];
                            if (auto fit = funcs_by_name.find(name); fit != funcs_by_name.end()) {
                                for (uint32_t fidx : fit->second) {
                                    if (!is_stdlib_init || !deferred_stdlib_funcs.count(fidx)) mark(fidx);
                                }
                            }
                            if (auto cit = class_methods.find(name); cit != class_methods.end()) {
                                for (uint32_t fidx : cit->second) mark(fidx);
                            }
                            if (!is_stdlib_init) trigger_key(name);
                        }
                    }
                    break;
                case OpCode::OP_MAKE_CLOSURE:
                    if (pc + 3 <= code.size()) mark(read_u16(1));
                    break;
                case OpCode::OP_GET_PROPERTY:
                case OpCode::OP_SET_PROPERTY:
                case OpCode::OP_CALL_METHOD:
                    if (pc + 3 <= code.size()) {
                        const uint16_t sidx = read_u16(1);
                        if (sidx < chunk.strings.size()) trigger_key(chunk.strings[sidx]);
                    }
                    break;
                case OpCode::OP_NEW_INSTANCE:
                    if (pc + 3 <= code.size()) {
                        const uint16_t sidx = read_u16(1);
                        if (sidx < chunk.strings.size()) {
                            if (auto cit = class_methods.find(chunk.strings[sidx]); cit != class_methods.end()) {
                                for (uint32_t fidx : cit->second) mark(fidx);
                            }
                        }
                    }
                    break;
                default:
                    break;
            }
            pc += size;
        }
    }
    return reachable;
}

// scalar replacement for non-escaping local object literals
// replace MakeObject and property loads with direct local slots when safe
static bool scalar_replace_local_objects(nari::jit::ir::Func &f, const nari::bytecode::FunctionMeta &fm) {
    using namespace nari::jit::ir;
    if (f.blocks.empty() || f.num_slots <= f.num_params) return false;

    // count value uses and track local slot reads and writes
    std::vector<uint32_t> val_uses(f.insts.size(), 0);
    std::vector<ValueId> slot_store_val(f.num_slots, InvalidValue);
    std::vector<uint32_t> slot_write_count(f.num_slots, 0);
    std::vector<bool> slot_bad(f.num_slots, false);
    for (uint32_t s = 0; s < f.num_params && s < f.num_slots; ++s) slot_bad[s] = true;
    for (uint32_t s = 0; s < f.captured_local_slots.size() && s < f.num_slots; ++s) {
        if (f.captured_local_slots[s]) slot_bad[s] = true;
    }

    for (const Block &b : f.blocks) {
        auto scan = [&](ValueId vid) {
            const Inst &in = f.inst(vid);
            for (ValueId op : in.operands) {
                if (op >= 0 && static_cast<size_t>(op) < val_uses.size()) val_uses[op]++;
            }
            switch (in.op) {
                case Op::StoreSlot:
                    if (in.imm_u32 < f.num_slots) {
                        slot_write_count[in.imm_u32]++;
                        slot_store_val[in.imm_u32] = in.operands.empty() ? InvalidValue : in.operands[0];
                    }
                    break;
                case Op::StoreImmSlot:
                case Op::StoreBImmSlot:
                case Op::StoreNSlot:
                case Op::StoreCSlot:
                case Op::StrAppendSlot:
                    if (in.imm_u32 < f.num_slots) slot_bad[in.imm_u32] = true;
                    break;
                case Op::CopySlot:
                    if (in.imm_u32 < f.num_slots) slot_bad[in.imm_u32] = true;
                    if (static_cast<uint32_t>(in.imm_int) < f.num_slots) slot_bad[static_cast<uint32_t>(in.imm_int)] = true;
                    break;
                default:
                    break;
            }
        };
        for (ValueId p : b.phis) scan(p);
        for (ValueId vid : b.insts) scan(vid);
        if (b.terminator != InvalidValue) scan(b.terminator);
    }

    // every LoadSlot use must feed LoadProperty
    std::vector<uint32_t> slot_lp_count(f.num_slots, 0);
    for (const Block &b : f.blocks) {
        auto check_uses = [&](ValueId vid) {
            const Inst &in = f.inst(vid);
            for (size_t i = 0; i < in.operands.size(); ++i) {
                ValueId op = in.operands[i];
                if (op < 0 || static_cast<size_t>(op) >= f.insts.size()) continue;
                const Inst &oin = f.inst(op);
                if (oin.op == Op::LoadSlot && oin.imm_u32 < f.num_slots) {
                    if (in.op == Op::LoadProperty && i == 0) {
                        slot_lp_count[oin.imm_u32]++;
                    } else {
                        slot_bad[oin.imm_u32] = true;
                    }
                }
            }
        };
        for (ValueId p : b.phis) check_uses(p);
        for (ValueId vid : b.insts) check_uses(vid);
        if (b.terminator != InvalidValue) check_uses(b.terminator);
    }

    // MakeObject must only be used by StoreSlot and optional Pop
    std::vector<uint32_t> non_store_pop_uses(f.insts.size(), 0);
    for (const Block &b : f.blocks) {
        auto scan_esc = [&](ValueId vid) {
            const Inst &in = f.inst(vid);
            if (in.op == Op::StoreSlot || in.op == Op::Pop) return;
            for (ValueId op : in.operands) {
                if (op >= 0 && static_cast<size_t>(op) < non_store_pop_uses.size()) non_store_pop_uses[op]++;
            }
        };
        for (ValueId p : b.phis) scan_esc(p);
        for (ValueId vid : b.insts) scan_esc(vid);
        if (b.terminator != InvalidValue) scan_esc(b.terminator);
    }

    bool any_changed = false;
    for (uint32_t s = f.num_params; s < f.num_slots; ++s) {
        if (slot_bad[s] || slot_write_count[s] != 1 || slot_lp_count[s] == 0) continue;
        ValueId obj_vid = slot_store_val[s];
        if (obj_vid < 0 || static_cast<size_t>(obj_vid) >= f.insts.size()) continue;
        if (non_store_pop_uses[obj_vid] != 0) continue;
        const Inst &mo = f.inst(obj_vid);
        if (mo.op != Op::MakeObject || mo.imm_u32 == 0 || mo.imm_u32 > 8 || mo.operands.size() != mo.imm_u32 * 2) continue;

        // keys must be distinct string constants
        std::unordered_map<uint32_t, uint32_t> key_to_field_slot;
        std::vector<ValueId> field_vals;
        field_vals.reserve(mo.imm_u32);
        bool keys_ok = true;
        for (uint32_t p = 0; p < mo.imm_u32; ++p) {
            const Inst &kin = f.inst(mo.operands[p * 2]);
            if (kin.op != Op::LoadConst || kin.imm_u32 >= fm.constants.size() ||
                fm.constants[kin.imm_u32].type != nari::bytecode::Constant::Type::STRING) {
                keys_ok = false;
                break;
            }
            uint32_t sidx = fm.constants[kin.imm_u32].string_idx;
            if (key_to_field_slot.count(sidx)) {
                keys_ok = false;
                break;
            }
            uint32_t new_slot = f.num_slots + p;
            key_to_field_slot[sidx] = new_slot;
            field_vals.push_back(mo.operands[p * 2 + 1]);
        }
        if (!keys_ok) continue;

        // allocate field slots
        const uint32_t base_slot = f.num_slots;
        f.num_slots += mo.imm_u32;
        if (f.captured_local_slots.size() < f.num_slots) {
            f.captured_local_slots.resize(f.num_slots, 0);
        }

        // replace MakeObject with scalar stores
        for (Block &b : f.blocks) {
            for (size_t i = 0; i < b.insts.size(); ++i) {
                if (b.insts[i] == obj_vid) {
                    Inst &m = f.inst(obj_vid);
                    m.op = Op::NConst;
                    m.imm_u32 = 0;
                    m.operands.clear();
                    m.type = Ty::None;
                    std::vector<ValueId> extra_stores;
                    extra_stores.reserve(field_vals.size());
                    for (uint32_t p = 0; p < field_vals.size(); ++p) {
                        Inst st;
                        st.op = Op::StoreSlot;
                        st.imm_u32 = base_slot + p;
                        st.operands = { field_vals[p] };
                        st.result = InvalidValue;
                        st.type = Ty::Unknown;
                        ValueId st_id = static_cast<ValueId>(f.insts.size());
                        f.insts.push_back(std::move(st));
                        extra_stores.push_back(st_id);
                    }
                    b.insts.insert(b.insts.begin() + static_cast<std::ptrdiff_t>(i + 1), extra_stores.begin(), extra_stores.end());
                    break;
                }
            }
        }

        // replace property loads with scalar slot loads
        for (Inst &in : f.insts) {
            if (in.op == Op::LoadProperty && !in.operands.empty()) {
                const Inst &base = f.inst(in.operands[0]);
                if (base.op == Op::LoadSlot && base.imm_u32 == s) {
                    auto kit = key_to_field_slot.find(in.imm_u32);
                    if (kit != key_to_field_slot.end()) {
                        in.op = Op::LoadSlot;
                        in.imm_u32 = kit->second;
                        in.operands.clear();
                    } else {
                        in.op = Op::NConst;
                        in.imm_u32 = 0;
                        in.operands.clear();
                        in.type = Ty::None;
                    }
                }
            }
        }
        any_changed = true;
    }
    return any_changed;
}

static int run_process(const std::vector<std::string> &args) {
    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (const auto &a : args) {
        argv.push_back(const_cast<char *>(a.c_str()));
    }
    argv.push_back(nullptr);

    pid_t pid = ::fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        ::execvp(argv[0], argv.data());
        _exit(127);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 1;
}

static std::string find_conan_lib(const char *rel_path) {
#ifdef NARI_AOT_CONAN_DIR
    std::string base = NARI_AOT_CONAN_DIR;
    if (!base.empty()) {
        std::string full = base + "/" + rel_path;
        if (::access(full.c_str(), R_OK) == 0) return full;
    }
#endif
    return {};
}

} // namespace

static int run_processes_parallel(const std::vector<std::vector<std::string>> &cmds, size_t max_jobs) {
    if (cmds.empty()) return 0;
    if (cmds.size() == 1 || max_jobs <= 1) {
        for (const auto &c : cmds) {
            int rc = run_process(c);
            if (rc != 0) return rc;
        }
        return 0;
    }
    size_t next = 0;
    size_t active = 0;
    int first_err = 0;
    while (next < cmds.size() || active > 0) {
        while (next < cmds.size() && active < max_jobs && first_err == 0) {
            const auto &args = cmds[next++];
            pid_t pid = ::fork();
            if (pid < 0) {
                first_err = -1;
                break;
            }
            if (pid == 0) {
                std::vector<char *> argv;
                argv.reserve(args.size() + 1);
                for (const std::string &a : args) {
                    argv.push_back(const_cast<char *>(a.c_str()));
                }
                argv.push_back(nullptr);
                ::execvp(argv[0], argv.data());
                _exit(127);
            }
            ++active;
        }
        if (active > 0) {
            int status = 0;
            pid_t done = ::waitpid(-1, &status, 0);
            if (done > 0) {
                --active;
                int rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
                if (rc != 0 && first_err == 0) {
                    first_err = rc;
                }
            } else {
                break;
            }
        }
    }
    return first_err;
}

bool compile_chunk_to_elf(
    const nari::bytecode::Chunk &chunk,
    const AotCompileOptions &options,
    AotCompileStats &stats,
    std::string &error
) {
    using namespace nari::jit;
    stats = AotCompileStats{};
    stats.total_functions = chunk.functions.size();

    if (options.output_path.empty()) {
        error = "no output path specified";
        return false;
    }

    nari::bytecode::Chunk out_chunk = chunk;
    const SubsystemUsage usage = analyze_subsystems(chunk);

    const std::vector<bool> reachable = compute_reachable_functions(chunk, usage.uses_eval);

    // whole-program IR analysis
    const ir::GlobalTypeMap global_const_types = ir::analyze_const_globals(chunk);
    const ir::GlobalIntMap global_const_ints = ir::analyze_const_int_globals(chunk, global_const_types);
    const ir::ImmutableGlobalFuncMap immutable_global_funcs = ir::analyze_immutable_global_funcs(chunk);
    const uint32_t tostring_fuse_idx = ir::analyze_frozen_builtin(chunk, "to_string");
    const uint32_t to_number_idx = ir::analyze_frozen_builtin(chunk, "to_number");
    const uint32_t typeof_idx = ir::analyze_frozen_builtin(chunk, "typeof");

    uint32_t push_idx = UINT32_MAX, length_idx = UINT32_MAX, char_code_at_idx = UINT32_MAX;
    uint32_t starts_with_idx = UINT32_MAX, substr_idx = UINT32_MAX, split_idx = UINT32_MAX, has_key_idx = UINT32_MAX;
    std::unordered_map<std::string, uint32_t> str_name_idx;
    str_name_idx.reserve(chunk.strings.size());
    for (uint32_t i = 0; i < chunk.strings.size(); ++i) {
        str_name_idx.emplace(chunk.strings[i], i);
        if (chunk.strings[i] == "push") push_idx = i;
        else if (chunk.strings[i] == "length") length_idx = i;
        else if (chunk.strings[i] == "char_code_at") char_code_at_idx = i;
        else if (chunk.strings[i] == "starts_with") starts_with_idx = i;
        else if (chunk.strings[i] == "substr") substr_idx = i;
        else if (chunk.strings[i] == "split") split_idx = i;
        else if (chunk.strings[i] == "has_key") has_key_idx = i;
    }

    std::unordered_map<uint32_t, const char *> frozen_global_builtins;
    for (const auto &kv : str_name_idx) {
        const char *thunk = aot_global_builtin_thunk_for_name(kv.first);
        if (!thunk) continue;
        if (ir::analyze_frozen_builtin(chunk, kv.first.c_str()) == kv.second) {
            frozen_global_builtins[kv.second] = thunk;
        }
    }

    struct LeafSpec {
        uint32_t func_idx;
        ClassLayout layout;
        std::string sym;
    };
    std::vector<LeafSpec> leaf_specs;
    LlvmModuleEmitter leaf_probe;
    std::unordered_map<uint32_t, std::vector<LlvmLeafMethodInfo>> leaf_methods_by_name;
    std::unordered_set<uint32_t> emitted_leaf_funcs;
    for (const auto &entry : Parser::get_all_registered_classes()) {
        const nari::ClassDecl *cd = entry.second;
        if (!cd) continue;
        std::vector<const nari::ClassField *> all_fields;
        nari::bytecode::bc_collect_all_fields(cd, all_fields);
        ClassLayout layout;
        layout.names.reserve(all_fields.size());
        layout.index.reserve(all_fields.size());
        for (size_t i = 0; i < all_fields.size(); ++i) {
            layout.names.push_back(all_fields[i]->name);
            layout.index[all_fields[i]->name] = static_cast<uint32_t>(i);
            if (all_fields[i]->visibility == nari::Visibility::Private) {
                layout.private_fields.insert(all_fields[i]->name);
            }
        }
        for (const auto &method : cd->methods) {
            if (method.visibility != nari::Visibility::Public || method.is_static) continue;
            auto fit = chunk.method_func_idx.find(&method);
            if (fit == chunk.method_func_idx.end() || fit->second >= chunk.functions.size()) continue;
            if (!reachable[fit->second]) continue;
            auto nit = str_name_idx.find(method.name);
            if (nit == str_name_idx.end()) continue;
            std::string leaf_sym = "nari_aot_leaf_" + std::to_string(fit->second);
            uint32_t aos_nfields = 0;
            uint64_t aos_fmax = 0;
            if (!emitted_leaf_funcs.count(fit->second)) {
                if (!leaf_probe.emit_leaf_method(chunk, fit->second, layout, global_const_ints, leaf_sym, &aos_nfields, &aos_fmax)) {
                    continue;
                }
                emitted_leaf_funcs.insert(fit->second);
                leaf_specs.push_back(LeafSpec{ fit->second, layout, leaf_sym });
            }
            auto &cands = leaf_methods_by_name[nit->second];
            bool dup = false;
            for (const auto &c : cands) {
                if (c.func_index == fit->second) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                LlvmLeafMethodInfo lmi{ fit->second, nit->second, leaf_sym, layout, "", aos_nfields, aos_fmax };
                if (aos_nfields > 0) lmi.aos_symbol = leaf_sym + "_aos";
                cands.push_back(std::move(lmi));
            }
        }
    }

    std::unordered_set<uint32_t> fast_call_funcs;
    std::vector<LlvmFunctionDesc> functions;
    functions.reserve(chunk.functions.size());

    struct PreparedIr {
        uint32_t idx = 0;
        ir::Func irf;
        std::vector<ir::Ty> slot_types;
        bool has_fast_ir = false;
        ir::Func fast_ir;
        std::vector<ir::Ty> fast_slot_types;
    };
    std::vector<PreparedIr> prepared;
    prepared.reserve(chunk.functions.size());

    std::unordered_set<uint32_t> immutable_targets;
    ir::GlobalTypeMap global_func_return_types;
    for (const auto &kv : immutable_global_funcs) {
        immutable_targets.insert(kv.second);
        ir::Func tmp_ir;
        if (!ir::build(chunk, kv.second, tmp_ir)) continue;
        ir::Ty ret_ty = ir::Ty::Bottom;
        bool ok = true;
        for (const auto &b : tmp_ir.blocks) {
            if (b.terminator == ir::InvalidValue) continue;
            const auto &tm = tmp_ir.inst(b.terminator);
            if (tm.op != ir::Op::Return) continue;
            if (tm.operands.empty() || tm.operands[0] == ir::InvalidValue) { ok = false; break; }
            const auto &rv = tmp_ir.inst(tm.operands[0]);
            if (rv.op != ir::Op::CheckType || rv.imm_u32 >= chunk.strings.size()) { ok = false; break; }
            const std::string &tn = chunk.strings[rv.imm_u32];
            ir::Ty t = (tn == "int") ? ir::Ty::Int48
                     : (tn == "float") ? ir::Ty::Float
                     : (tn == "bool") ? ir::Ty::Bool
                     : (tn == "null") ? ir::Ty::None
                                      : ir::Ty::Unknown;
            if (t == ir::Ty::Unknown) { ok = false; break; }
            if (ret_ty == ir::Ty::Bottom) ret_ty = t;
            else if (ret_ty != t) { ok = false; break; }
        }
        if (ok && ret_ty != ir::Ty::Bottom) {
            global_func_return_types[kv.first] = ret_ty;
        }
    }

    auto run_ir_pipeline = [&](uint32_t idx, bool int48_params, ir::Func &irf, std::vector<ir::Ty> &slot_types) -> bool {
        if (!ir::build(chunk, idx, irf)) {
            return false;
        }
        if (std::getenv("NARI_AOT_DISABLE_INLINE") == nullptr) {
            if (ir::inline_aot_calls(chunk, idx, irf, immutable_global_funcs)) {
                if (irf.num_slots > out_chunk.functions[idx].var_names.size()) {
                    out_chunk.functions[idx].var_names.resize(irf.num_slots);
                }
            }
        }
        ir::optimize(irf);
        if (scalar_replace_local_objects(irf, chunk.functions[idx])) {
            if (irf.num_slots > out_chunk.functions[idx].var_names.size()) {
                out_chunk.functions[idx].var_names.resize(irf.num_slots);
            }
        }
        if (ir::promote_strict_checked_params(irf, chunk.strings)) {
            if (irf.num_slots > out_chunk.functions[idx].var_names.size()) {
                out_chunk.functions[idx].var_names.resize(irf.num_slots);
            }
        }
        ir::mark_bounded_counter_adds(irf, global_const_ints, length_idx);

        ir::infer_types(
            irf, slot_types, &global_const_types, nullptr, int48_params, nullptr, &global_const_ints,
            UINT32_MAX, UINT32_MAX, nullptr, &chunk.strings, &global_func_return_types
        );
        ir::IntArraySlots int_arr_slots = ir::int_array_candidates(irf);
        ir::specialize_string_add(irf);
        ir::StringSlots string_slots = ir::analyze_string_slots(irf, chunk);
        if (!int_arr_slots.empty() || !string_slots.empty()) {
            ir::IntArraySlots known_len = int_arr_slots;
            known_len.insert(string_slots.begin(), string_slots.end());
            ir::mark_bounded_counter_adds(irf, global_const_ints, length_idx, &known_len);
        }
        ir::mark_bounded_step_vars(irf, global_const_ints, length_idx);
        ir::mark_fixed_array_bounded_reads(irf, int_arr_slots, length_idx);
        if (!int_arr_slots.empty()) {
            ir::mark_length_guarded_array_reads(irf, int_arr_slots, length_idx, push_idx);
        }
        ir::IntArraySlots filled_slots = ir::mark_filled_array_bounded_reads(irf, push_idx, &global_const_ints);
        ir::IntArraySlots ro_int_arr_slots = ir::analyze_array_of_int_arrays_and_length_loops(irf, push_idx, length_idx);
        ir::infer_types(
            irf, slot_types, &global_const_types, &int_arr_slots, int48_params, &ro_int_arr_slots, &global_const_ints,
            length_idx, char_code_at_idx, &string_slots, &chunk.strings, &global_func_return_types
        );
        for (int r = 0; r < 2; ++r) {
            ir::mark_bounded_mod_arith(irf, global_const_ints, char_code_at_idx, &int_arr_slots, push_idx);
            ir::infer_types(
                irf, slot_types, &global_const_types, &int_arr_slots, int48_params, &ro_int_arr_slots, &global_const_ints,
                length_idx, char_code_at_idx, &string_slots, &chunk.strings, &global_func_return_types
            );
        }
        for (int it = 0; it < 8; ++it) {
            ir::IntArraySlots next = ir::analyze_int_array_slots(irf, push_idx, length_idx);
            ir::IntArraySlots next_ro = ir::analyze_array_of_int_arrays_and_length_loops(irf, push_idx, length_idx);
            if (next == int_arr_slots && next_ro == ro_int_arr_slots) break;
            int_arr_slots = std::move(next);
            ro_int_arr_slots = std::move(next_ro);
            ir::infer_types(
                irf, slot_types, &global_const_types, &int_arr_slots, int48_params, &ro_int_arr_slots, &global_const_ints,
                length_idx, char_code_at_idx, &string_slots, &chunk.strings, &global_func_return_types
            );
        }
        ir::mark_bounded_binary_accumulators(irf, filled_slots, push_idx);
        ir::mark_bounded_count_arrays(irf, filled_slots, push_idx);
        ir::mark_bounded_worklist_counters(irf, filled_slots);
        if (ir::IntArraySlots next = ir::analyze_int_array_slots(irf, push_idx, length_idx); next != int_arr_slots) {
            int_arr_slots = std::move(next);
            ir::infer_types(
                irf, slot_types, &global_const_types, &int_arr_slots, int48_params, &ro_int_arr_slots, &global_const_ints,
                length_idx, char_code_at_idx, &string_slots, &chunk.strings, &global_func_return_types
            );
        }
        for (int r = 0; r < 3; ++r) {
            ir::mark_bounded_mod_arith(irf, global_const_ints, char_code_at_idx, &int_arr_slots, push_idx);
            ir::infer_types(
                irf, slot_types, &global_const_types, &int_arr_slots, int48_params, &ro_int_arr_slots, &global_const_ints,
                length_idx, char_code_at_idx, &string_slots, &chunk.strings, &global_func_return_types
            );
        }
        ir::specialize_types(irf, &global_const_ints);
        if (!ir::verify_checked_arithmetic(irf)) {
            return false;
        }
        ir::fold_redundant_not(irf);
        ir::fold_branch_not(irf);
        ir::specialize_string_add(irf);
        ir::fuse_tostring_concat(irf, tostring_fuse_idx);
        ir::fuse_concat_chains(irf);
        ir::fuse_substr_to_number(irf, substr_idx, to_number_idx);
        ir::mark_inplace_concat(irf);
        // mark non-captured local slots written only by MakeArray
        {
            std::vector<bool> has_arr_write(irf.num_slots, false);
            std::vector<bool> bad_arr_slot(irf.num_slots, false);
            for (uint32_t s = 0; s < irf.num_params && s < irf.num_slots; ++s) bad_arr_slot[s] = true;
            for (uint32_t s = 0; s < irf.captured_local_slots.size() && s < irf.num_slots; ++s) {
                if (irf.captured_local_slots[s]) bad_arr_slot[s] = true;
            }
            for (const auto &in : irf.insts) {
                if (in.op == ir::Op::StoreSlot && in.imm_u32 < irf.num_slots) {
                    if (!in.operands.empty() && irf.inst(in.operands[0]).op == ir::Op::MakeArray) {
                        has_arr_write[in.imm_u32] = true;
                    } else {
                        bad_arr_slot[in.imm_u32] = true;
                    }
                } else if ((in.op == ir::Op::StoreImmSlot || in.op == ir::Op::StoreBImmSlot ||
                            in.op == ir::Op::StoreNSlot || in.op == ir::Op::StoreCSlot ||
                            in.op == ir::Op::StrAppendSlot) && in.imm_u32 < irf.num_slots) {
                    bad_arr_slot[in.imm_u32] = true;
                } else if (in.op == ir::Op::CopySlot && static_cast<uint32_t>(in.imm_int) < irf.num_slots) {
                    bad_arr_slot[static_cast<uint32_t>(in.imm_int)] = true;
                }
            }
            for (auto &in : irf.insts) {
                if ((in.op == ir::Op::LoadIndex || in.op == ir::Op::StoreIndex) && !in.operands.empty()) {
                    const auto &r = irf.inst(in.operands[0]);
                    if (r.op == ir::Op::LoadSlot && r.imm_u32 < irf.num_slots &&
                        has_arr_write[r.imm_u32] && !bad_arr_slot[r.imm_u32]) {
                        in.proven_array_receiver = true;
                    }
                }
            }
        }
        return true;
    };

    struct FallbackFn {
        uint32_t idx = 0;
        std::string name;
        const char *reason = "";
    };
    std::vector<FallbackFn> fallbacks;
    auto record_fallback = [&](uint32_t idx, const nari::bytecode::FunctionMeta &fm, const char *reason) {
        FallbackFn fb;
        fb.idx = idx;
        fb.name = fm.name.empty() ? "<anonymous>" : fm.name;
        fb.reason = reason;
        fallbacks.push_back(fb);
        stats.interpreted_functions++;
        if (options.verbose) {
            fprintf(stderr, "[aot-llvm] fallback #%u %s: %s\n", idx, fb.name.c_str(), reason);
        }
    };

    for (uint32_t idx = 0; idx < chunk.functions.size(); ++idx) {
        if (!reachable[idx]) {
            stats.pruned_functions++;
            continue;
        }
        const auto &fm = chunk.functions[idx];
        if (options.verbose) {
            fprintf(stderr, "[aot-llvm] compiling #%u %s ...\n", idx, fm.name.c_str());
        }

        ir::Func irf;
        std::vector<ir::Ty> slot_types;
        if (!run_ir_pipeline(idx, false, irf, slot_types)) {
            record_fallback(idx, fm, "IR construction or optimization rejected function");
            continue;
        }
        if (std::getenv("NARI_AOT_DUMP_IR") != nullptr) {
            fprintf(stderr, "=== IR #%u %s ===\n%s\n", idx, fm.name.c_str(), ir::dump(irf).c_str());
        }

        // check eligibility for a fast-call entry
        if (immutable_targets.count(idx) && fm.param_count <= 6 && fm.rest_param_index < 0 &&
            fm.capture_count == 0 && fm.enum_name.empty() && irf.num_slots <= 32) {
            bool ok = true;
            for (const auto &in : irf.insts) {
                switch (in.op) {
                    case ir::Op::LoadThis:
                    case ir::Op::LoadCapture:
                    case ir::Op::StoreCapture:
                    case ir::Op::CloseUpvalues:
                    case ir::Op::Throw:
                    case ir::Op::Spawn:
                    case ir::Op::MakeClosure:
                    case ir::Op::MakeRegex:
                    case ir::Op::SelfTailCall:
                        ok = false;
                        break;
                    case ir::Op::LoadConst: {
                        if (in.imm_u32 >= fm.constants.size()) {
                            ok = false;
                        } else {
                            auto ct = fm.constants[in.imm_u32].type;
                            if (ct != nari::bytecode::Constant::Type::NONE &&
                                ct != nari::bytecode::Constant::Type::INT &&
                                ct != nari::bytecode::Constant::Type::FLOAT &&
                                ct != nari::bytecode::Constant::Type::STRING) {
                                ok = false;
                            }
                        }
                        break;
                    }
                    case ir::Op::MakeObject: {
                        uint32_t np = in.imm_u32;
                        if (np < 1 || np > 4 || in.operands.size() != np * 2) {
                            ok = false;
                        } else {
                            uint32_t ks[4] = {};
                            for (uint32_t p = 0; p < np; ++p) {
                                const auto &kin = irf.inst(in.operands[p * 2]);
                                if (kin.op != ir::Op::LoadConst || kin.imm_u32 >= fm.constants.size() ||
                                    fm.constants[kin.imm_u32].type != nari::bytecode::Constant::Type::STRING) {
                                    ok = false;
                                    break;
                                }
                                ks[p] = fm.constants[kin.imm_u32].string_idx;
                                for (uint32_t q = 0; q < p; ++q) {
                                    if (ks[q] == ks[p]) { ok = false; break; }
                                }
                                if (!ok) break;
                            }
                        }
                        break;
                    }
                    default:
                        break;
                }
                if (!ok) break;
            }
            if (ok) {
                fast_call_funcs.insert(idx);
            }
        }

        prepared.push_back(PreparedIr{ idx, std::move(irf), std::move(slot_types), false, {}, {} });
    }

    // specialize fast-call functions when all call sites pass Int48
    std::unordered_set<uint32_t> int48_param_fast_funcs;
    {
        std::unordered_map<uint32_t, bool> all_nonself_int48;
        std::unordered_set<uint32_t> has_nonself_call;
        for (const auto &caller : prepared) {
            for (const auto &in : caller.irf.insts) {
                if (in.op != ir::Op::Call || in.operands.size() != in.imm_u32 + 1) continue;
                const auto &cin = caller.irf.inst(in.operands[0]);
                if (cin.op != ir::Op::LoadGlobal) continue;
                auto fit = immutable_global_funcs.find(cin.imm_u32);
                if (fit == immutable_global_funcs.end() || !fast_call_funcs.count(fit->second)) continue;
                uint32_t target = fit->second;
                if (target == caller.idx || chunk.functions[target].param_count != in.imm_u32 || in.imm_u32 == 0) continue;
                has_nonself_call.insert(target);
                bool args_i48 = true;
                for (uint32_t a = 0; a < in.imm_u32; ++a) {
                    if (caller.irf.inst(in.operands[1 + a]).type != ir::Ty::Int48) {
                        args_i48 = false;
                        break;
                    }
                }
                if (!all_nonself_int48.count(target)) all_nonself_int48[target] = args_i48;
                else all_nonself_int48[target] = all_nonself_int48[target] && args_i48;
            }
        }
        for (auto &p : prepared) {
            uint32_t idx = p.idx;
            if (!fast_call_funcs.count(idx) || !has_nonself_call.count(idx) || !all_nonself_int48[idx]) continue;
            const uint32_t pc = chunk.functions[idx].param_count;
            ir::Func fir;
            std::vector<ir::Ty> fst;
            if (!run_ir_pipeline(idx, true, fir, fst)) continue;
            bool ok = true;
            for (uint32_t s = 0; s < pc && s < fst.size(); ++s) {
                if (fst[s] != ir::Ty::Int48) { ok = false; break; }
            }
            if (ok) {
                p.has_fast_ir = true;
                p.fast_ir = std::move(fir);
                p.fast_slot_types = std::move(fst);
                int48_param_fast_funcs.insert(idx);
            }
        }
    }

    // shard functions across LLVM modules for parallel compilation
    const int opt_level = std::max(0, std::min(3, options.opt_level));
    const unsigned hw_threads = std::max(1u, std::thread::hardware_concurrency());
    size_t num_code_shards = 1;
    if (prepared.size() >= 16 && hw_threads > 1 && std::getenv("NARI_AOT_NO_SHARD") == nullptr) {
        num_code_shards = std::min<size_t>(std::min<size_t>(hw_threads, 16), std::max<size_t>(4, prepared.size() / 4));
    }
    const bool is_sharded = num_code_shards > 1;
    const size_t total_shards = is_sharded ? (num_code_shards + 1) : 1; // last shard holds shared entry code

    std::vector<std::unique_ptr<LlvmModuleEmitter>> shards;
    shards.reserve(total_shards);
    for (size_t k = 0; k < num_code_shards; ++k) {
        std::string sname = is_sharded ? ("nari_aot_shard_" + std::to_string(k)) : "nari_aot_module";
        shards.push_back(std::make_unique<LlvmModuleEmitter>(sname, is_sharded));
        for (const auto &ls : leaf_specs) {
            shards.back()->emit_leaf_method(chunk, ls.func_idx, ls.layout, global_const_ints, ls.sym);
        }
    }
    if (is_sharded) {
        shards.push_back(std::make_unique<LlvmModuleEmitter>("nari_aot_entry", true));
    }

    for (const auto &p : prepared) {
        const uint32_t idx = p.idx;
        const size_t target_shard = is_sharded ? (static_cast<size_t>(idx) % num_code_shards) : 0;
        std::string sym = "nari_aot_fn_" + std::to_string(idx);
        uint32_t required_slots = static_cast<uint32_t>(out_chunk.functions[idx].var_names.size());
        AotMethodIndices methods;
        methods.length_method_idx = length_idx;
        methods.push_idx = push_idx;
        methods.char_code_at_idx = char_code_at_idx;
        methods.starts_with_idx = starts_with_idx;
        methods.substr_idx = substr_idx;
        methods.split_idx = split_idx;
        methods.has_key_idx = has_key_idx;
        methods.typeof_idx = typeof_idx;
        methods.to_number_idx = to_number_idx;
        methods.frozen_global_builtins = &frozen_global_builtins;
        if (shards[target_shard]->emit_function(
                chunk, idx, p.irf, p.slot_types, global_const_ints, immutable_global_funcs,
                leaf_methods_by_name, fast_call_funcs, int48_param_fast_funcs,
                p.has_fast_ir ? &p.fast_ir : nullptr,
                p.has_fast_ir ? &p.fast_slot_types : nullptr,
                methods, sym, &required_slots)) {
            if (required_slots > out_chunk.functions[idx].var_names.size()) {
                out_chunk.functions[idx].var_names.resize(required_slots);
            }
            std::string fast_sym;
            bool param1_no_escape = false;
            if (fast_call_funcs.count(idx) && !int48_param_fast_funcs.count(idx) && p.irf.num_params <= 3) {
                fast_sym = "nari_aot_cfast_" + std::to_string(idx);
                const auto &fm = chunk.functions[idx];
                if (fm.param_count == 2 && fm.rest_param_index < 0 && fm.capture_count == 0) {
                    const auto &irf = p.irf;
                    std::unordered_set<uint32_t> tainted_slots;
                    std::unordered_set<ir::ValueId> tainted_vals;
                    tainted_slots.insert(1);
                    bool changed = true;
                    bool escapes = false;
                    while (changed && !escapes) {
                        changed = false;
                        for (const auto &in : irf.insts) {
                            auto is_t = [&](ir::ValueId v) { return v != ir::InvalidValue && tainted_vals.count(v) != 0; };
                            auto mark_v = [&](ir::ValueId v) {
                                if (v != ir::InvalidValue && tainted_vals.insert(v).second) changed = true;
                            };
                            auto mark_s = [&](uint32_t s) {
                                if (tainted_slots.insert(s).second) changed = true;
                            };
                            if (in.op == ir::Op::LoadSlot && tainted_slots.count(in.imm_u32)) {
                                mark_v(in.result);
                                continue;
                            }
                            if (in.op == ir::Op::CopySlot) {
                                if (in.imm_int >= 0 && tainted_slots.count(static_cast<uint32_t>(in.imm_int))) {
                                    mark_s(in.imm_u32);
                                }
                                continue;
                            }
                            bool uses_t = false;
                            for (ir::ValueId opv : in.operands) {
                                if (is_t(opv)) { uses_t = true; break; }
                            }
                            if (!uses_t) continue;
                            switch (in.op) {
                                case ir::Op::Pop:
                                    break;
                                case ir::Op::Dup:
                                case ir::Op::CheckType:
                                case ir::Op::IterArray:
                                case ir::Op::Phi:
                                    mark_v(in.result);
                                    break;
                                case ir::Op::StoreSlot:
                                    mark_s(in.imm_u32);
                                    break;
                                case ir::Op::LoadProperty:
                                    if (in.imm_u32 >= chunk.strings.size() || chunk.strings[in.imm_u32] != "length") {
                                        escapes = true;
                                    }
                                    break;
                                case ir::Op::CallMethod:
                                    if (in.operands.size() != 1 || in.imm_u32 >= chunk.strings.size() || chunk.strings[in.imm_u32] != "length") {
                                        escapes = true;
                                    }
                                    break;
                                case ir::Op::LoadIndex:
                                    if (in.operands.size() >= 2 && is_t(in.operands[1])) {
                                        escapes = true;
                                    }
                                    break;
                                default:
                                    escapes = true;
                                    break;
                            }
                            if (escapes) break;
                        }
                    }
                    if (!escapes) {
                        for (uint32_t s : tainted_slots) {
                            if (s < irf.captured_local_slots.size() && irf.captured_local_slots[s] != 0) {
                                escapes = true;
                                break;
                            }
                        }
                    }
                    param1_no_escape = !escapes;
                }
            }
            functions.push_back(LlvmFunctionDesc{ idx, sym, fast_sym, param1_no_escape });
            stats.compiled_functions++;
        } else {
            record_fallback(idx, chunk.functions[idx], "LLVM lowering rejected function");
        }
    }

    if (functions.empty()) {
        error = "no functions were AOT-compilable";
        return false;
    }

    const bool needs_interpreter = stats.interpreted_functions > 0 || usage.uses_eval;
    if (options.strict_aot && needs_interpreter) {
        std::string msg = "strict AOT requires a fully native executable";
        if (usage.uses_eval) {
            msg += "; runtime eval() requires the interpreter";
        }
        if (!fallbacks.empty()) {
            msg += "; " + std::to_string(fallbacks.size()) + " function(s) lack native compilation: ";
            const size_t shown = std::min<size_t>(fallbacks.size(), 8);
            for (size_t i = 0; i < shown; ++i) {
                if (i) msg += ", ";
                msg += "#" + std::to_string(fallbacks[i].idx) + " " + fallbacks[i].name + " (" + fallbacks[i].reason + ")";
            }
            if (fallbacks.size() > shown) {
                msg += ", ... (" + std::to_string(fallbacks.size() - shown) + " more)";
            }
        }
        error = std::move(msg);
        return false;
    }

    std::vector<uint8_t> chunk_bytes = nari::bytecode::BytecodeSerializer::serialize(out_chunk);
    std::vector<LlvmLeafDesc> leaves;
    if (is_sharded) {
        for (size_t k = 0; k < num_code_shards; ++k) {
            shards[k]->emit_shard_footer();
        }
        shards[num_code_shards]->emit_module_entry(
            out_chunk, chunk_bytes, false, usage.uses_io, usage.uses_delegate, options.source_path, functions, leaves
        );
    } else {
        shards[0]->emit_module_entry(out_chunk, chunk_bytes, false, usage.uses_io, usage.uses_delegate, options.source_path, functions, leaves);
    }

    // resolve the persistent cache directory
    auto resolve_thinlto_cache_dir = []() -> std::string {
        auto try_dir = [](const std::string &dir) -> bool {
            std::string cur;
            for (size_t i = 0; i < dir.size(); ++i) {
                cur.push_back(dir[i]);
                if (dir[i] == '/' && cur.size() > 1) {
                    ::mkdir(cur.c_str(), 0755);
                }
            }
            ::mkdir(dir.c_str(), 0755);
            return ::access(dir.c_str(), W_OK | X_OK) == 0;
        };
        if (const char *env = std::getenv("NARI_AOT_CACHE_DIR")) {
            if (std::string(env) == "none" || std::string(env) == "0" || env[0] == '\0') {
                return "";
            }
            if (try_dir(env)) return env;
        }
        if (const char *xdg = std::getenv("XDG_CACHE_HOME"); xdg && xdg[0] != '\0') {
            std::string d = std::string(xdg) + "/nari/thinlto";
            if (try_dir(d)) return d;
        }
        if (const char *home = std::getenv("HOME"); home && home[0] != '\0') {
            std::string d = std::string(home) + "/.cache/nari/thinlto";
            if (try_dir(d)) return d;
        }
        std::string tmp_d = "/tmp/nari_thinlto_cache_" + std::to_string(static_cast<unsigned long>(::getuid()));
        if (try_dir(tmp_d)) return tmp_d;
        return "";
    };

    const std::string cache_dir = resolve_thinlto_cache_dir();
    const std::string pid_str = std::to_string(static_cast<long>(::getpid()));
    const bool user_lto = (opt_level >= 3);

    auto hash_shard_ir = [&](const std::string &ir_text) -> std::string {
        uint64_t h1 = 14695981039346656037ULL ^ static_cast<uint64_t>(opt_level) ^ (user_lto ? 0x100ULL : 0x200ULL);
        uint64_t h2 = 0x9e3779b97f4a7c15ULL ^ static_cast<uint64_t>(ir_text.size());
        for (unsigned char c : ir_text) {
            h1 ^= c;
            h1 *= 1099511628211ULL;
            h2 = (h2 ^ c) * 0xbf58476d1ce4e5b9ULL;
            h2 ^= (h2 >> 31);
        }
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%s_o%d_%016llx%016llx", user_lto ? "lto" : "nat", opt_level,
                      static_cast<unsigned long long>(h1), static_cast<unsigned long long>(h2));
        return std::string(buf);
    };

    std::vector<std::string> ll_paths;
    std::vector<std::string> temp_obj_paths;
    auto cleanup_temps = [&](const std::vector<std::string> &objs) {
        for (const auto &p : objs) {
            if (!p.empty()) ::unlink(p.c_str());
        }
        if (std::getenv("NARI_AOT_KEEP_LL") == nullptr) {
            for (const auto &p : ll_paths) {
                if (!p.empty()) ::unlink(p.c_str());
            }
        }
    };

    std::vector<std::string> inputs_for_link;
    inputs_for_link.reserve(total_shards);

    // compile each shard to a cached object file
    {
        std::vector<std::vector<std::string>> shard_cmds;
        std::vector<std::vector<std::string>> shard_pass2_cmds;
        std::vector<std::string> pass2_bc_temps;
        std::vector<std::pair<std::string, std::string>> pending_renames;
        const char *cc_opt = (opt_level == 0) ? "-O0" : (opt_level == 1 ? "-O1" : "-O3");
        const char *ext = user_lto ? ".bc" : ".o";

        for (size_t k = 0; k < total_shards; ++k) {
            const std::string &ir_text = shards[k]->str();
            const bool two_pass_nat = (!user_lto && opt_level >= 2 &&
                                       ir_text.find("llvm.loop.unroll.full") != std::string::npos);
            std::string cached_path;
            if (!cache_dir.empty() && std::getenv("NARI_AOT_KEEP_LL") == nullptr) {
                cached_path = cache_dir + "/shard_" + hash_shard_ir(ir_text) + (two_pass_nat ? "_2p" : "") + ext;
                if (::access(cached_path.c_str(), R_OK) == 0) {
                    inputs_for_link.push_back(cached_path);
                    continue;
                }
            }

            std::string ll_p = "/tmp/nari_aot_" + pid_str + "_s" + std::to_string(k) + ".ll";
            {
                std::ofstream ofs(ll_p, std::ios::binary | std::ios::trunc);
                if (!ofs || !ofs.write(ir_text.data(), static_cast<std::streamsize>(ir_text.size()))) {
                    cleanup_temps(temp_obj_paths);
                    error = "failed to write temporary LLVM IR file: " + ll_p;
                    return false;
                }
            }
            ll_paths.push_back(ll_p);

            std::string out_obj;
            if (!cached_path.empty()) {
                out_obj = cached_path + "." + pid_str + ".tmp";
                pending_renames.emplace_back(out_obj, cached_path);
                inputs_for_link.push_back(cached_path);
            } else {
                out_obj = "/tmp/nari_aot_" + pid_str + "_s" + std::to_string(k) + ext;
                temp_obj_paths.push_back(out_obj);
                inputs_for_link.push_back(out_obj);
            }

            std::vector<std::string> sc = {
                "clang++",
                cc_opt,
                "-fno-pic",
                "-fno-pie",
                "-fno-stack-protector",
                "-fno-ident",
            };
            if (opt_level >= 1) {
                sc.push_back("-march=native");
            }
            sc.push_back("-fno-asynchronous-unwind-tables");
            sc.push_back("-fno-unwind-tables");
            if (user_lto) {
                sc.push_back("-mllvm");
                sc.push_back("-inline-threshold=120");
                sc.push_back("-mllvm");
                sc.push_back("-unroll-runtime=false");
                sc.push_back("-Wno-override-module");
                sc.push_back("-c");
                sc.push_back("-emit-llvm");
                sc.push_back(ll_p);
                sc.push_back("-o");
                sc.push_back(out_obj);
            } else if (two_pass_nat) {
                std::string mid_bc = "/tmp/nari_aot_" + pid_str + "_s" + std::to_string(k) + ".mid.bc";
                pass2_bc_temps.push_back(mid_bc);
                sc.push_back("-mllvm");
                sc.push_back("-inline-threshold=120");
                sc.push_back("-Wno-override-module");
                sc.push_back("-c");
                sc.push_back("-emit-llvm");
                sc.push_back(ll_p);
                sc.push_back("-o");
                sc.push_back(mid_bc);

                std::vector<std::string> sc2 = {
                    "clang++",
                    "-O3",
                    "-fno-pic",
                    "-fno-pie",
                    "-fno-stack-protector",
                    "-fno-ident",
                    "-march=native",
                    "-fno-asynchronous-unwind-tables",
                    "-fno-unwind-tables",
                    "-ffunction-sections",
                    "-fdata-sections",
                    "-mllvm",
                    "-inline-threshold=120",
                    "-Wno-override-module",
                    "-c",
                    mid_bc,
                    "-o",
                    out_obj,
                };
                shard_pass2_cmds.push_back(std::move(sc2));
            } else {
                sc.push_back("-ffunction-sections");
                sc.push_back("-fdata-sections");
                if (opt_level >= 2) {
                    sc.push_back("-mllvm");
                    sc.push_back("-inline-threshold=120");
                }
                sc.push_back("-Wno-override-module");
                sc.push_back("-c");
                sc.push_back(ll_p);
                sc.push_back("-o");
                sc.push_back(out_obj);
            }
            shard_cmds.push_back(std::move(sc));
        }

        int orc = run_processes_parallel(shard_cmds, hw_threads);
        if (orc == 0 && !shard_pass2_cmds.empty()) {
            orc = run_processes_parallel(shard_pass2_cmds, hw_threads);
        }
        cleanup_temps(pass2_bc_temps);
        if (orc != 0) {
            for (const auto &pr : pending_renames) ::unlink(pr.first.c_str());
            cleanup_temps(temp_obj_paths);
            error = "clang++ LLVM AOT shard compile failed (exit code " + std::to_string(orc) + ")";
            return false;
        }
        for (const auto &pr : pending_renames) {
            if (::rename(pr.first.c_str(), pr.second.c_str()) != 0) {
                ::unlink(pr.first.c_str());
            }
        }
    }

    const char *argv0 = options.argv0.empty() ? nullptr : options.argv0.c_str();
    std::vector<std::string> cmd = {
        "clang++",
        "-O3",
        "-march=native",
        "-fno-asynchronous-unwind-tables",
        "-fno-unwind-tables",
        "-flto=thin",
        "-Wno-override-module",
        "-stdlib=libc++",
        "-fuse-ld=mold",
        "-no-pie",
        "-Wl,--build-id=none",
        "-Wl,-plugin-opt=O3",
        "-Wl,-plugin-opt=-inline-threshold=120",
    };
    if (!cache_dir.empty()) {
        cmd.push_back("-Wl,--thinlto-cache-dir=" + cache_dir);
        cmd.push_back("-Wl,--thinlto-cache-policy=cache_size_bytes=512m:prune_after=168h");
    }
    cmd.push_back("-Wl,--gc-sections");
    cmd.push_back("-Wl,--icf=all");
    cmd.push_back("-Wl,--pack-dyn-relocs=relr");
    cmd.push_back("-Wl,--strip-all");
    for (const auto &inp : inputs_for_link) {
        cmd.push_back(inp);
    }

    if (!needs_interpreter) {
        // The minimal runtime replaces the few libc++ out-of-line symbols it
        // uses, so pure-native AOT binaries do not link libc++
#ifdef __linux__
        cmd.push_back("-nostdlib++");
        cmd.push_back("-Wl,--as-needed");
#endif
        std::string rt_min = find_file_in_runtime_dirs(argv0, "libnari_runtime_min.a");
        std::string cm_min = find_file_in_runtime_dirs(argv0, "libnari_common_min.a");
        if (rt_min.empty() || cm_min.empty()) {
            error = "static AOT runtime archives (libnari_runtime_min.a / libnari_common_min.a) not found";
            return false;
        }
        // optional subsystem archives override weak stubs in runtime_min
        std::vector<std::string> opt_libs;
        auto add_opt = [&](const char *lib_name) {
            std::string p = find_file_in_runtime_dirs(argv0, lib_name);
            if (!p.empty()) opt_libs.push_back(p);
        };
        if (usage.uses_regex) add_opt("libnari_aot_opt_regex.a");
        if (usage.uses_archive) add_opt("libnari_aot_opt_archive.a");
        if (usage.uses_ffi) add_opt("libnari_aot_opt_ffi.a");
        if (usage.uses_hash) add_opt("libnari_aot_opt_hash.a");
        if (usage.uses_http) add_opt("libnari_aot_opt_http.a");
        else if (usage.uses_io) add_opt("libnari_aot_opt_io.a");
        if (!opt_libs.empty()) {
            cmd.push_back("-Wl,--whole-archive");
            for (const auto &p : opt_libs) cmd.push_back(p);
            cmd.push_back("-Wl,--no-whole-archive");
        }

        cmd.push_back(rt_min);
        cmd.push_back(cm_min);

        auto add_thirdparty = [&](const char *conan_rel, const char *sys_flag) {
            std::string p = find_conan_lib(conan_rel);
            if (!p.empty()) cmd.push_back(p);
            else if (sys_flag) cmd.push_back(sys_flag);
        };
        if (usage.uses_http) {
            add_thirdparty("libcurl/lib/libcurl.a", "-lcurl");
            add_thirdparty("c-ares/lib/libcares.a", "-lcares");
            add_thirdparty("mbedtls/lib/libmbedtls.a", "-lmbedtls");
            add_thirdparty("mbedtls/lib/libmbedx509.a", "-lmbedx509");
            add_thirdparty("mbedtls/lib/libmbedcrypto.a", "-lmbedcrypto");
            add_thirdparty("zlib/lib/libz.a", "-lz");
        }
        if (usage.uses_archive) {
            add_thirdparty("libarchive/lib/libarchive.a", "-larchive");
            add_thirdparty("zlib/lib/libz.a", "-lz");
        }
        if (usage.uses_hash && !usage.uses_http) {
            add_thirdparty("mbedtls/lib/libmbedcrypto.a", "-lmbedcrypto");
        }
        if (usage.uses_ffi) {
            add_thirdparty("libffi/lib/libffi.a", "-lffi");
        }
    } else {
        std::string full_entry = find_file_in_runtime_dirs(argv0, "libnari_aot_full_entry.a");
        std::string rt_full = find_file_in_runtime_dirs(argv0, "libnari_runtime.a");
        std::string cm_full = find_file_in_runtime_dirs(argv0, "libnari_common.a");
        std::string asmjit_a = find_file_in_runtime_dirs(argv0, "subprojects/asmjit/libasmjit.a");
        if (full_entry.empty() || rt_full.empty() || cm_full.empty()) {
            error = "full static AOT runtime archives not found";
            return false;
        }
        cmd.push_back(full_entry);
        cmd.push_back(rt_full);
        cmd.push_back(cm_full);
        if (!asmjit_a.empty()) {
            cmd.push_back(asmjit_a);
        } else {
            std::string conan_asmjit = find_conan_lib("asmjit/lib/libasmjit.a");
            if (!conan_asmjit.empty()) cmd.push_back(conan_asmjit);
            else cmd.push_back("-lasmjit");
        }

        auto add_thirdparty = [&](const char *conan_rel, const char *sys_flag) {
            std::string p = find_conan_lib(conan_rel);
            if (!p.empty()) cmd.push_back(p);
            else if (sys_flag) cmd.push_back(sys_flag);
        };
        add_thirdparty("libcurl/lib/libcurl.a", "-lcurl");
        add_thirdparty("c-ares/lib/libcares.a", "-lcares");
        add_thirdparty("mbedtls/lib/libmbedtls.a", "-lmbedtls");
        add_thirdparty("mbedtls/lib/libmbedx509.a", "-lmbedx509");
        add_thirdparty("mbedtls/lib/libmbedcrypto.a", "-lmbedcrypto");
        add_thirdparty("zlib/lib/libz.a", "-lz");
        add_thirdparty("libffi/lib/libffi.a", "-lffi");
        add_thirdparty("libarchive/lib/libarchive.a", "-larchive");
        add_thirdparty("replxx/lib/libreplxx.a", nullptr);
    }

    if (::access("/usr/lib/libmimalloc.a", R_OK) == 0) {
        cmd.push_back("/usr/lib/libmimalloc.a");
    }
    cmd.push_back("-pthread");
    cmd.push_back("-ldl");
    cmd.push_back("-lm");
    cmd.push_back("-lrt");
    cmd.push_back("-o");
    cmd.push_back(options.output_path);

    if (options.verbose) {
        fprintf(stderr, "[aot-llvm] linking %s (%zu/%zu native, %zu pruned, %s)\n",
                options.output_path.c_str(), stats.compiled_functions, stats.total_functions, stats.pruned_functions,
                needs_interpreter ? "full static runtime" : "minimal static runtime");
    }

    int rc = run_process(cmd);
    cleanup_temps(temp_obj_paths);
    if (rc != 0) {
        error = "clang++ LLVM AOT link failed (exit code " + std::to_string(rc) + ")";
        return false;
    }
    return true;
}

} // namespace aot
} // namespace nari
