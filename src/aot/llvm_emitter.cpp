#ifndef DISABLE_JIT

#include "aot/llvm_emitter.h"
#include "aot/aot_abi.h"
#include "core_types.h"
#include "jit/abi.h"
#include "jit/ir_build.h"
#include "runtime.h"
#include "text_builder.h"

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

const char *aot_global_builtin_thunk_for_name(const std::string &name) {
#define NARI_AOT_BUILTIN_THUNK_NAME(bname, method)                                                                                                             \
    if (name == bname)                                                                                                                                         \
        return "nari_aot_bg_" #method;
    BUILTIN_FUNCTIONS(NARI_AOT_BUILTIN_THUNK_NAME)
#undef NARI_AOT_BUILTIN_THUNK_NAME
    return nullptr;
}

namespace {

static const char *llvm_ty_for(Ty t) {
    switch (t) {
        case Ty::Int48:
            return "i64";
        case Ty::Float:
            return "double";
        case Ty::Bool:
            return "i1";
        default:
            return "i64"; // NaN-boxed Value
    }
}

static bool aot_type_check_is_simple(const std::string &tn) {
    if (tn == "int" || tn == "float" || tn == "number" || tn == "string" || tn == "bool" || tn == "null" || tn == "array" || tn == "object" ||
        tn == "function" || tn == "regex" || tn == "any" || tn == "unknown" || tn == "void" || tn == "bytes" || tn == "number | null" || tn == "int | null") {
        return true;
    }
    if (tn == "Result" || tn.rfind("Result<", 0) == 0 || tn == "Option" || tn.rfind("Option<", 0) == 0 || tn == "Error") {
        return true;
    }
    if (!tn.empty() && tn[0] == '(' && tn.find("=>") != std::string::npos && tn.find('|') == std::string::npos && tn.find('<') == std::string::npos) {
        return true;
    }
    if (tn.size() > 2 && tn.compare(tn.size() - 2, 2, "[]") == 0) {
        const std::string base = tn.substr(0, tn.size() - 2);
        return base == "any" || base == "unknown" || base == "int" || base == "float" || base == "number" || base == "string" || base == "bool" ||
               base == "null" || base == "array" || base == "object" || base == "function" || base == "bytes";
    }
    return false;
}

static bool is_unboxed_ty(Ty t) {
    return t == Ty::Int48 || t == Ty::Float || t == Ty::Bool;
}

static std::string fmt_double_hex(double d) {
    // use exact 64-bit IEEE-754 hex float constants
    uint64_t bits = 0;
    std::memcpy(&bits, &d, sizeof(bits));
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%016llX", static_cast<unsigned long long>(bits));
    return std::string(buf);
}

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
#endif
static constexpr int64_t kHeapHeaderTypeTagOff = static_cast<int64_t>(__builtin_offsetof(HeapHeader, type_tag));
static constexpr int64_t kHeapHeaderGcFastObjOff = static_cast<int64_t>(__builtin_offsetof(HeapHeader, gc_fast_obj));
static constexpr int64_t kCMICSize = static_cast<int64_t>(sizeof(VM::ClassMethodIC));
static constexpr int64_t kCMICLayout0Off = static_cast<int64_t>(__builtin_offsetof(VM::ClassMethodIC, layout0));
static constexpr int64_t kCMICFuncIdx0Off = static_cast<int64_t>(__builtin_offsetof(VM::ClassMethodIC, func_idx0));
static constexpr int64_t kCMICLayout1Off = static_cast<int64_t>(__builtin_offsetof(VM::ClassMethodIC, layout1));
static constexpr int64_t kCMICFuncIdx1Off = static_cast<int64_t>(__builtin_offsetof(VM::ClassMethodIC, func_idx1));
static constexpr int64_t kVMJitCallDepthOff = static_cast<int64_t>(__builtin_offsetof(VM, jit_call_depth));
static constexpr int64_t kVMGdbNariActiveOff = static_cast<int64_t>(__builtin_offsetof(VM, gdb_nari_active));
static constexpr int64_t kDelegateTargetOff = static_cast<int64_t>(__builtin_offsetof(DelegateData, target));
static constexpr int64_t kDelegateHandlerOff = static_cast<int64_t>(__builtin_offsetof(DelegateData, handler));
static constexpr int64_t kDelegateTrapShapeOff = static_cast<int64_t>(__builtin_offsetof(DelegateData, trap_shape));
static constexpr int64_t kDelegateTrapSlotsOff = static_cast<int64_t>(__builtin_offsetof(DelegateData, trap_slots));
static constexpr int64_t kDelegateTrapFnRawOff = static_cast<int64_t>(__builtin_offsetof(DelegateData, trap_fn_raw));
static constexpr int64_t kObjInlineFieldsOff = static_cast<int64_t>(__builtin_offsetof(ObjectObj, inline_fields_raw));
static constexpr int64_t kDelegateTrapFastEntryOff = static_cast<int64_t>(__builtin_offsetof(DelegateData, trap_fast_entry));
static constexpr int64_t kDelegateTrapCallNoEscapeOff = static_cast<int64_t>(__builtin_offsetof(DelegateData, trap_call_no_escape));
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

struct PreparedDelegateInfo {
    std::unordered_set<uint32_t> slots;
    std::unordered_map<uint32_t, std::array<uint32_t, 4>> trap_fn;
    std::unordered_set<ValueId> prepare_vids;
};

static PreparedDelegateInfo find_prepared_delegates(
    const Chunk &chunk,
    const FunctionMeta &fm,
    const Func &f,
    uint32_t orig_slots,
    const ImmutableGlobalFuncMap &immutable_global_funcs,
    const std::unordered_set<uint32_t> &fast_call_funcs
) {
    // Detect immutable Delegate locals: `let d = Delegate(target, { ...fresh handler object... })`
    // whose handler is never exposed via delegate_handler(). Their trap metadata can be
    // resolved once, letting hot trap calls skip handler-shape/field validation.
    PreparedDelegateInfo info;
    {
        bool uses_delegate_handler = false;
        for (const std::string &str : chunk.strings) {
            if (str == "delegate_handler") {
                uses_delegate_handler = true;
                break;
            }
        }
        const uint32_t delegate_builtin_idx = uses_delegate_handler ? UINT32_MAX : ir::analyze_frozen_builtin(chunk, "Delegate");
        if (delegate_builtin_idx != UINT32_MAX && f.entry != InvalidBlock) {
            std::vector<uint32_t> use_count(f.insts.size(), 0);
            auto bump_use = [&](ValueId v) {
                if (v >= 0 && static_cast<size_t>(v) < use_count.size()) {
                    use_count[static_cast<size_t>(v)]++;
                }
            };
            for (const Block &b : f.blocks) {
                for (ValueId p : b.phis) {
                    for (ValueId op : f.inst(p).operands) {
                        bump_use(op);
                    }
                }
                for (ValueId v : b.insts) {
                    for (ValueId op : f.inst(v).operands) {
                        bump_use(op);
                    }
                }
                if (b.terminator != InvalidValue) {
                    for (ValueId op : f.inst(b.terminator).operands) {
                        bump_use(op);
                    }
                }
            }
            std::vector<uint32_t> slot_writes(orig_slots, 0);
            std::vector<ValueId> slot_write_val(orig_slots, InvalidValue);
            std::vector<BlockId> slot_write_block(orig_slots, InvalidBlock);
            for (const Block &b : f.blocks) {
                for (ValueId vid : b.insts) {
                    const Inst &in = f.inst(vid);
                    if ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot ||
                         in.op == Op::StoreCSlot || in.op == Op::CopySlot || in.op == Op::StrAppendSlot) &&
                        in.imm_u32 < orig_slots) {
                        const uint32_t s = in.imm_u32;
                        slot_writes[s]++;
                        slot_write_block[s] = b.id;
                        slot_write_val[s] = (in.op == Op::StoreSlot && in.operands.size() == 1) ? in.operands[0] : InvalidValue;
                    }
                }
            }
            for (const Block &b : f.blocks) {
                for (ValueId vid : b.insts) {
                    const Inst &in = f.inst(vid);
                    if (in.op != Op::Call || in.imm_u32 != 2 || in.operands.size() != 3) {
                        continue;
                    }
                    const Inst &callee = f.inst(in.operands[0]);
                    if (callee.op != Op::LoadGlobal || callee.imm_u32 != delegate_builtin_idx) {
                        continue;
                    }
                    const ValueId hv = in.operands[2];
                    if (hv < 0 || static_cast<size_t>(hv) >= f.insts.size()) {
                        continue;
                    }
                    if (f.inst(hv).op != Op::MakeObject || use_count[static_cast<size_t>(hv)] != 1) {
                        continue;
                    }
                    bool matched = false;
                    for (uint32_t s = f.num_params; s < orig_slots && !matched; ++s) {
                        if (s < f.captured_local_slots.size() && f.captured_local_slots[s]) {
                            continue;
                        }
                        if (slot_writes[s] != 1 || slot_write_val[s] != vid || slot_write_block[s] != f.entry) {
                            continue;
                        }
                        info.slots.insert(s);
                        info.prepare_vids.insert(vid);
                        std::array<uint32_t, 4> tfn = {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
                        const Inst &hobj = f.inst(hv);
                        for (uint32_t p = 0; p < hobj.imm_u32 && (p * 2 + 1) < hobj.operands.size(); ++p) {
                            const Inst &kin = f.inst(hobj.operands[p * 2]);
                            const Inst &vin = f.inst(hobj.operands[p * 2 + 1]);
                            if (kin.op != Op::LoadConst || kin.imm_u32 >= fm.constants.size() || fm.constants[kin.imm_u32].type != Constant::Type::STRING) {
                                continue;
                            }
                            const uint32_t sidx = fm.constants[kin.imm_u32].string_idx;
                            if (sidx >= chunk.strings.size()) {
                                continue;
                            }
                            const std::string &kname = chunk.strings[sidx];
                            int tid = (kname == "get") ? 0 : (kname == "set") ? 1 : (kname == "has") ? 2 : (kname == "call") ? 3 : -1;
                            if (tid < 0) {
                                continue;
                            }
                            if (vin.op == Op::MakeClosure) {
                                const size_t pc = static_cast<size_t>(vin.bytecode_pc);
                                if (pc + 2 < fm.code.size()) {
                                    const uint32_t child_idx = static_cast<uint32_t>((fm.code[pc + 1] << 8) | fm.code[pc + 2]);
                                    if (fast_call_funcs.count(child_idx) != 0) {
                                        tfn[tid] = child_idx;
                                    }
                                }
                            } else if (vin.op == Op::LoadGlobal) {
                                auto git = immutable_global_funcs.find(vin.imm_u32);
                                if (git != immutable_global_funcs.end() && fast_call_funcs.count(git->second) != 0) {
                                    tfn[tid] = git->second;
                                }
                            }
                        }
                        info.trap_fn[s] = tfn;
                        matched = true;
                    }
                }
            }
        }
    }

    return info;
}

struct GcRootInfo {
    std::vector<uint32_t> gc_root_slot;
    std::vector<BlockId> def_blk;
    std::vector<std::vector<uint32_t>> clear_gc_roots_after;
    uint32_t num_slots = 0;
};

static GcRootInfo assign_gc_roots(const Func &f, uint32_t orig_slots) {
    // Identify temporary boxed SSA values that are live across any potentially
    // GC-triggering instruction, and assign each a VM stack root slot so the
    // non-moving mark-sweep GC always sees them.
    auto may_gc = [](Op op) -> bool {
        switch (op) {
            case Op::IConst:
            case Op::FConst:
            case Op::BConst:
            case Op::NConst:
            case Op::LoadConst:
            case Op::LoadSlot:
            case Op::StoreSlot:
            case Op::StoreImmSlot:
            case Op::StoreBImmSlot:
            case Op::StoreNSlot:
            case Op::StoreCSlot:
            case Op::CopySlot:
            case Op::LoadGlobal:
            case Op::LoadCapture:
            case Op::LoadThis:
            case Op::Pop:
            case Op::Dup:
            case Op::IAdd:
            case Op::ISub:
            case Op::IMul:
            case Op::IMod:
            case Op::INeg:
            case Op::IAnd:
            case Op::IOr:
            case Op::IXor:
            case Op::INot:
            case Op::IShl:
            case Op::IShr:
            case Op::FAdd:
            case Op::FSub:
            case Op::FMul:
            case Op::FDiv:
            case Op::ICmpLt:
            case Op::ICmpLe:
            case Op::ICmpGt:
            case Op::ICmpGe:
            case Op::ICmpEq:
            case Op::ICmpNe:
            case Op::FCmpLt:
            case Op::FCmpLe:
            case Op::FCmpGt:
            case Op::FCmpGe:
            case Op::FCmpEq:
            case Op::FCmpNe:
            case Op::Not:
            case Op::IsNone:
            case Op::Phi:
            case Op::Jump:
            case Op::Branch:
            case Op::Return:
                return false;
            default:
                return true;
        }
    };

    std::vector<uint32_t> gc_root_slot(f.insts.size(), UINT32_MAX);
    std::vector<BlockId> def_blk(f.insts.size(), InvalidBlock);
    std::vector<std::vector<uint32_t>> clear_gc_roots_after(f.insts.size());
    uint32_t num_slots = orig_slots;
    {
        // Map each ValueId to (defining block, index in block).
        std::vector<size_t> def_pos(f.insts.size(), 0);
        for (const Block &b : f.blocks) {
            for (ValueId p : b.phis) {
                def_blk[p] = b.id;
                def_pos[p] = 0;
            }
            for (size_t i = 0; i < b.insts.size(); ++i) {
                def_blk[b.insts[i]] = b.id;
                def_pos[b.insts[i]] = i + 1;
            }
        }
        std::vector<bool> used_outside_def_blk(f.insts.size(), false);
        std::vector<size_t> last_use_in_def_blk(f.insts.size(), 0);
        // Check each use: if defined in another block or a GC-capable op occurs
        // strictly between def and use in the same block, give it a GC root slot.
        auto mark_if_needed = [&](ValueId v, BlockId use_blk, size_t use_pos) {
            if (v < 0 || static_cast<size_t>(v) >= f.insts.size()) {
                return;
            }
            if (def_blk[v] != use_blk) {
                used_outside_def_blk[v] = true;
            } else if (use_pos > last_use_in_def_blk[v]) {
                last_use_in_def_blk[v] = use_pos;
            }
            if (gc_root_slot[v] != UINT32_MAX) {
                return;
            }
            const Inst &def = f.inst(v);
            if (def.result == InvalidValue || is_unboxed_ty(def.type) || def.type == Ty::None) {
                return;
            }
            if (def.op == Op::LoadConst || def.op == Op::LoadGlobal || def.op == Op::LoadSlot) {
                return;
            }
            bool crosses_gc = (def_blk[v] != use_blk);
            if (!crosses_gc && use_blk >= 0) {
                const Block &b = f.blocks[use_blk];
                for (size_t k = def_pos[v]; k < use_pos && k < b.insts.size(); ++k) {
                    if (may_gc(f.inst(b.insts[k]).op)) {
                        crosses_gc = true;
                        break;
                    }
                }
            }
            if (crosses_gc) {
                gc_root_slot[v] = num_slots++;
            }
        };
        for (const Block &b : f.blocks) {
            for (ValueId p : b.phis) {
                for (ValueId op : f.inst(p).operands) {
                    mark_if_needed(op, b.id, 0);
                }
            }
            for (size_t i = 0; i < b.insts.size(); ++i) {
                for (ValueId op : f.inst(b.insts[i]).operands) {
                    mark_if_needed(op, b.id, i);
                }
            }
            if (b.terminator != InvalidValue) {
                for (ValueId op : f.inst(b.terminator).operands) {
                    mark_if_needed(op, b.id, b.insts.size());
                }
            }
        }
        // Clear single-block GC root slots immediately after their last use so
        // dropped objects are not pinned alive across subsequent __gc_collect().
        for (size_t v = 0; v < f.insts.size(); ++v) {
            if (gc_root_slot[v] == UINT32_MAX || used_outside_def_blk[v]) {
                continue;
            }
            BlockId db = def_blk[v];
            if (db < 0 || static_cast<size_t>(db) >= f.blocks.size()) {
                continue;
            }
            const Block &b = f.blocks[db];
            size_t lu = last_use_in_def_blk[v];
            if (lu < b.insts.size()) {
                clear_gc_roots_after[b.insts[lu]].push_back(gc_root_slot[v]);
            }
        }
    }
    return GcRootInfo{std::move(gc_root_slot), std::move(def_blk), std::move(clear_gc_roots_after), num_slots};
}

struct LocalSlotAllocas {
    std::vector<bool> in_alloca;
    std::vector<bool> wt_alloca;
    std::vector<Ty> alloca_ty;
};

static LocalSlotAllocas classify_local_slots(const Func &f, const std::vector<Ty> &slot_types, uint32_t orig_slots, uint32_t num_slots, bool raw_int48_params) {
    // Local slot storage:
    // - slot_in_alloca: unboxed Int48/Float/Bool values in LLVM allocas
    // - slot_wt_alloca: write-through boxed values, mirrored to vm->stack for GC
    //   and read from the alloca so LLVM can keep handles in registers
    std::vector<bool> slot_in_alloca(num_slots, false);
    std::vector<bool> slot_wt_alloca(num_slots, false);
    std::vector<Ty> slot_alloca_ty(num_slots, Ty::Unknown);
    for (uint32_t s = 0; s < orig_slots; ++s) {
        bool captured = s < f.captured_local_slots.size() && f.captured_local_slots[s] != 0;
        if (captured) {
            continue;
        }
        if (s < f.num_params && raw_int48_params) {
            slot_in_alloca[s] = true;
            slot_alloca_ty[s] = Ty::Int48;
        } else if (s >= f.num_params && s < slot_types.size() && is_unboxed_ty(slot_types[s])) {
            slot_in_alloca[s] = true;
            slot_alloca_ty[s] = slot_types[s];
        } else {
            slot_wt_alloca[s] = true;
            slot_alloca_ty[s] = Ty::Unknown;
        }
    }

    return LocalSlotAllocas{std::move(slot_in_alloca), std::move(slot_wt_alloca), std::move(slot_alloca_ty)};
}

static std::vector<bool> find_skippable_load_globals(
    const Chunk &chunk,
    const Func &f,
    const ImmutableGlobalFuncMap &immutable_global_funcs,
    const std::unordered_set<uint32_t> &fast_call_funcs,
    const std::unordered_map<uint32_t, const char *> *frozen_global_builtins
) {
    // Skip LoadGlobal callees of direct fast calls so the hot path avoids
    // a redundant global_cache lookup.
    std::vector<bool> skip_load_global(f.insts.size(), false);
    {
        std::vector<uint32_t> total_uses(f.insts.size(), 0);
        std::vector<uint32_t> fast_call_uses(f.insts.size(), 0);
        for (const Block &b : f.blocks) {
            auto count_inst = [&](ValueId vid) {
                const Inst &in = f.inst(vid);
                if (in.op == Op::Pop) {
                    return;
                }
                for (size_t i = 0; i < in.operands.size(); ++i) {
                    ValueId opv = in.operands[i];
                    if (opv < 0 || static_cast<size_t>(opv) >= total_uses.size()) {
                        continue;
                    }
                    total_uses[opv]++;
                    if (i == 0 && in.op == Op::Call && in.operands.size() == in.imm_u32 + 1) {
                        const Inst &cin = f.inst(opv);
                        if (cin.op == Op::LoadGlobal) {
                            auto fit = immutable_global_funcs.find(cin.imm_u32);
                            if (fit != immutable_global_funcs.end() && fast_call_funcs.count(fit->second) && fit->second < chunk.functions.size() &&
                                chunk.functions[fit->second].param_count == in.imm_u32) {
                                fast_call_uses[opv]++;
                            } else if (frozen_global_builtins && frozen_global_builtins->count(cin.imm_u32) != 0) {
                                fast_call_uses[opv]++;
                            }
                        }
                    }
                }
            };
            for (ValueId pvid : b.phis) {
                count_inst(pvid);
            }
            for (ValueId vid : b.insts) {
                count_inst(vid);
            }
            if (b.terminator != InvalidValue) {
                count_inst(b.terminator);
            }
        }
        for (size_t v = 0; v < f.insts.size(); ++v) {
            if (total_uses[v] > 0 && total_uses[v] == fast_call_uses[v]) {
                skip_load_global[v] = true;
            } else if (total_uses[v] == 0 && f.inst(v).op == Op::LoadGlobal &&
                       (immutable_global_funcs.count(f.inst(v).imm_u32) || (frozen_global_builtins && frozen_global_builtins->count(f.inst(v).imm_u32) != 0))) {
                skip_load_global[v] = true;
            }
        }
    }

    return skip_load_global;
}

} // namespace

LlvmModuleEmitter::LlvmModuleEmitter(const std::string &source_name, bool sharded, bool minimal_entry, bool debug_codegen)
    : source_name_(source_name), sharded_(sharded), minimal_entry_(minimal_entry), debug_codegen_(debug_codegen) {
    out_.reserve(256 * 1024);
    emit_preamble();
}

std::string LlvmModuleEmitter::tmp(const char *prefix) {
    return std::string("%") + prefix + std::to_string(tmp_id_++);
}

void LlvmModuleEmitter::line(const std::string &s) {
    out_.append(s);
    out_.push_back('\n');
}

void LlvmModuleEmitter::emit_private_bytes_global(const std::string &symbol, const uint8_t *data, size_t len, int align) {
    std::string decl = symbol + " = private unnamed_addr constant [" + std::to_string(len) + " x i8] c\"";
    char hex[4];
    for (size_t i = 0; i < len; ++i) {
        uint8_t c = data[i];
        if (c >= 32 && c < 127 && c != '"' && c != '\\') {
            decl.push_back(static_cast<char>(c));
        } else {
            std::snprintf(hex, sizeof(hex), "\\%02X", c);
            decl += hex;
        }
    }
    decl += "\", align " + std::to_string(align);
    module_globals_.push_back(std::move(decl));
}

void LlvmModuleEmitter::emit_preamble() {
    TextBuilder ss;
    ss.append("; Nari AOT LLVM IR module\n");
    ss.append("source_filename = \"").append(source_name_).append("\"\n");
    ss.append("target datalayout = \"e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128\"\n");
    ss.append("target triple = \"x86_64-pc-linux-gnu\"\n\n");

    // runtime entry point and LLVM intrinsics
    ss.append("declare i32 @nari_aot_run(ptr, i32, ptr)\n");
    ss.append("declare i32 @nari_aot_run_minimal(ptr, i32, ptr)\n");
    ss.append("declare void @nari_aot_load_types(ptr, ptr)\n");
    ss.append("declare void @nari_aot_load_classes(ptr, ptr)\n");
    ss.append("declare void @nari_aot_load_enums(ptr, ptr)\n");
    ss.append("declare i32 @nari_aot_instantiate_class(ptr, ptr, i64, ptr, i64, ptr)\n");
    ss.append("declare void @nari_aot_register_enums(ptr)\n");
    ss.append("declare ptr @nari_aot_static_fields()\n");
    ss.append("declare void @nari_aot_run_event_loop(ptr)\n");
    ss.append("declare i64 @nari_aot_make_variant(ptr, i64, ptr, i64)\n");
    ss.append("declare i64 @nari_aot_delegate_call(ptr, i64, ptr, i64)\n");
    ss.append("declare { i64, i1 } @llvm.smul.with.overflow.i64(i64, i64)\n\n");

    // External C runtime helpers (defined in libnari_runtime_min.a / libnari_runtime.a)
    auto declare_fns = [&](const char *ret, const char *params, std::initializer_list<const char *> names) {
        for (const char *name : names) {
            ss.append("declare ").append(ret).append(" @").append(name).append(params).append("\n");
        }
    };
    declare_fns("void", "(ptr, i32)", {"jit_reserve",      "jit_load_const",      "jit_load_var",          "jit_store_var",    "jit_load_global",
                                       "jit_store_global", "jit_load_capture",    "jit_store_capture",     "jit_load_builtin", "jit_close_upvalues",
                                       "jit_call_spread",  "jit_method_substr",   "jit_make_array",        "jit_get_property", "jit_set_property",
                                       "jit_str_concat_n", "jit_str_append_slot", "jit_str_append_global", "jit_format_value", "jit_object_set"});
    declare_fns(
        "void",
        "(ptr)",
        {"jit_load_this",
         "jit_add_op",
         "jit_sub_op",
         "jit_mul_op",
         "jit_div_op",
         "jit_mod_op",
         "jit_neg_op",
         "jit_pow",
         "jit_bit_and",
         "jit_bit_or",
         "jit_bit_xor",
         "jit_bit_not",
         "jit_lshift",
         "jit_rshift",
         "jit_eq",
         "jit_ne",
         "jit_strict_eq",
         "jit_strict_ne",
         "jit_lt",
         "jit_le",
         "jit_gt",
         "jit_ge",
         "jit_call_typeof",
         "jit_call_to_number",
         "jit_method_starts_with",
         "jit_method_split",
         "jit_method_has_key",
         "jit_array_push",
         "jit_array_spread",
         "jit_iter_array",
         "jit_get_index",
         "jit_set_index",
         "jit_str_concat",
         "jit_str_concat_chain_head",
         "jit_str_concat_inplace",
         "jit_substr_to_number",
         "jit_variant_tag",
         "jit_variant_enum",
         "jit_variant_data",
         "jit_object_spread",
         "jit_throw",
         "jit_spawn",
         "jit_make_kv_pairs",
         "jit_safepoint_keep",
         "free"}
    );
    declare_fns("i64", "(ptr)", {"jit_check_truthy"});
    declare_fns("void", "(ptr, i32, i32)", {"jit_call_value", "jit_call_method", "jit_new_instance", "jit_make_regex"});
    declare_fns("void", "(ptr, i32, ptr)", {"aot_make_object_site"});
    declare_fns("void", "(ptr, ptr)", {"jit_make_closure"});
    declare_fns("ptr", "(ptr, ptr, i32, i64, i64)", {"aot_object_shape_for_site"});
    declare_fns("i64", "(ptr, i32, ptr, i64)", {"aot_str_concat_to_buf"});
    declare_fns("i64", "(i64)", {"aot_coerce_index_raw"});
    declare_fns("i64", "(i64, i64)", {"aot_substr_to_number_raw", "aot_str_concat_str_int_raw"});
    declare_fns("i64", "(ptr, i64, i8, ptr, ptr, i64)", {"aot_split_1char_to_slices"});
    declare_fns("i64", "(ptr, i64, i64)", {"aot_slice_substr_to_number_raw", "aot_obj_get_raw"});
    declare_fns("i32", "(ptr, i64, i64)", {"aot_obj_has_key_raw"});
    declare_fns("i32", "(ptr, i64, i64, i64)", {"aot_obj_set_raw"});
    declare_fns("i64", "(ptr, i64)", {"aot_result_unwrap_raw", "aot_make_string_from_buf"});
    declare_fns("i64", "(ptr, i64, i64, i32)", {"aot_json_stringify_unwrap_raw", "aot_json_parse_unwrap_raw"});
    declare_fns("i32", "(ptr, i64, i32)", {"aot_json_check_stringify_raw", "aot_json_check_parse_raw"});
    declare_fns("ptr", "(ptr, i64)", {"aot_json_buf_put_int", "realloc"});
    declare_fns("ptr", "(ptr, ptr, i64)", {"aot_json_buf_put_str"});
    declare_fns("i32", "(i64, ptr, i32, ptr)", {"aot_json_parse_scalar_raw"});
    declare_fns("i64", "(ptr, i32)", {"aot_load_global_slow"});
    declare_fns("i64", "(ptr, i64, i32, ptr, ptr)", {"aot_load_prop_slow"});
    declare_fns("i64", "(ptr, i64, i64, i64, i64)", {"aot_call_delegate_3_raw", "aot_call_delegate_3_prepared"});
    declare_fns("void", "(ptr, i64)", {"aot_delegate_prepare"});
    declare_fns("i64", "(i64, i64, i64)", {"aot_make_array_3_raw"});
    declare_fns("i64", "(ptr, ptr, ptr, i64)", {"aot_call_builtin", "aot_call_builtin_throw"});
    declare_fns("i64", "(ptr, i32, i32, i64, i64, i64, i64, i64, i64, i64)", {"aot_call_user_slow"});
    declare_fns("void", "(ptr, i32, i64)", {"jit_check_type", "jit_check_type_aot"});
    declare_fns("i64", "(ptr, i32, i64, i64, i64, i64)", {"jit_make_object_shaped_raw"});
    declare_fns("i64", "(ptr, i32, i64, i64, i64, i64, i64, i64)", {"jit_make_object_shaped_raw6"});
    if (!minimal_entry_) {
        ss.append("declare void @llvm.prefetch.p0(ptr, i32, i32, i32)\n");
        ss.append("declare void @_ZN16GarbageCollector12grow_trackedEv(ptr)\n");
        ss.append("@_ZN16PooledHeapObjectI9ObjectObjE4poolE = external global i8\n");
        ss.append("@_ZN16GarbageCollector9singletonE = external global i8\n");
    }
    declare_fns("ptr", "(ptr, ptr, i32, i64, i64, i64)", {"aot_object_shape_for_site6"});
    declare_fns("i64", "(i32)", {"jit_make_array_reserved_raw"});
    declare_fns("ptr", "(i64)", {"malloc"});
    ss.append("declare void @llvm.memcpy.p0.p0.i64(ptr noalias nocapture writeonly, ptr noalias nocapture readonly, i64, i1 immarg)\n\n");

    ss.append("define internal i64 @nb_box_bool(i1 %b) alwaysinline {\n")
        .append("  %z = zext i1 %b to i64\n")
        .append("  %r = or i64 %z, ")
        .append(nb.bool_tag)
        .append("\n")
        .append("  ret i64 %r\n")
        .append("}\n\n");

    if (!minimal_entry_) {
        // clang-format off
    // cold slow paths for dynamic arithmetic
    for (const char *opname : {"add", "sub", "mul", "mod"}) {
        ss.append("define internal i64 @aot_dyn_").append(opname).append("_slow(ptr %vm, i64 %a, i64 %b) #0 noinline {\n").append("  %bgp = getelementptr i8, ptr %vm, i64 ").append(VMStackStartOff).append("\n").append("  %edp = getelementptr i8, ptr %vm, i64 ").append(VMStackFinishOff).append("\n").append("  %bg = load ptr, ptr %bgp\n").append("  %ed = load ptr, ptr %edp\n").append("  %bgi = ptrtoint ptr %bg to i64\n").append("  %edi = ptrtoint ptr %ed to i64\n").append("  %df = sub i64 %edi, %bgi\n").append("  %sb = lshr i64 %df, 3\n").append("  store i64 %a, ptr %ed\n").append("  %p1 = getelementptr i64, ptr %ed, i64 1\n").append("  store i64 %b, ptr %p1\n").append("  %ne = getelementptr i64, ptr %ed, i64 2\n").append("  store ptr %ne, ptr %edp\n").append("  call void @jit_").append(opname).append("_op(ptr %vm)\n").append("  %bg2 = load ptr, ptr %bgp\n").append("  %ed2 = load ptr, ptr %edp\n").append("  %top = getelementptr i8, ptr %ed2, i64 -8\n").append("  %res = load i64, ptr %top\n").append("  %rst = getelementptr i64, ptr %bg2, i64 %sb\n").append("  store ptr %rst, ptr %edp\n").append("  ret i64 %res\n").append("}\n\n");
    }

    // Cold growth helpers for local int arrays return updated
    // { ptr, cap } / { ptr, len, cap } by value so allocas stay in registers.
    auto emit_ua_grow = [&](const char *fname, int elem_shift) {
        ss.append("define internal { ptr, i64 } @").append(fname).append("(ptr %cur, ptr %sbuf, i64 %len, i64 %cap, i64 %need) #0 noinline {\n").append("  %dbl = shl i64 %cap, 1\n").append("  %gt = icmp sgt i64 %dbl, %need\n").append("  %ncap = select i1 %gt, i64 %dbl, i64 %need\n").append("  %bytes = shl i64 %ncap, ").append(elem_shift).append("\n").append("  %is_st = icmp eq ptr %cur, %sbuf\n").append("  br i1 %is_st, label %from_stack, label %from_heap\n").append("from_stack:\n").append("  %nb = call ptr @malloc(i64 %bytes)\n").append("  %cbytes = shl i64 %len, ").append(elem_shift).append("\n").append("  call void @llvm.memcpy.p0.p0.i64(ptr %nb, ptr %sbuf, i64 %cbytes, i1 false)\n").append("  %r1 = insertvalue { ptr, i64 } undef, ptr %nb, 0\n").append("  %r2 = insertvalue { ptr, i64 } %r1, i64 %ncap, 1\n").append("  ret { ptr, i64 } %r2\n").append("from_heap:\n").append("  %rb = call ptr @realloc(ptr %cur, i64 %bytes)\n").append("  %r3 = insertvalue { ptr, i64 } undef, ptr %rb, 0\n").append("  %r4 = insertvalue { ptr, i64 } %r3, i64 %ncap, 1\n").append("  ret { ptr, i64 } %r4\n").append("}\n\n");
    };
    emit_ua_grow("aot_ua_grow", 3);
    emit_ua_grow("aot_ua_grow32", 2);

    ss.append("define internal void @aot_ua_free(ptr %cur, ptr %sbuf) alwaysinline {\n").append("  %is_st = icmp eq ptr %cur, %sbuf\n").append("  br i1 %is_st, label %done, label %do_free, !prof !7\n").append("do_free:\n").append("  call void @free(ptr %cur)\n").append("  br label %done\n").append("done:\n").append("  ret void\n").append("}\n\n");

    ss.append("define internal { ptr, i64 } @aot_f2d_grow(ptr %cur, i64 %cap, i64 %need, i64 %esz) #0 noinline {\n").append("  %dbl = shl i64 %cap, 1\n").append("  %gt = icmp sgt i64 %dbl, %need\n").append("  %ncap = select i1 %gt, i64 %dbl, i64 %need\n").append("  %min_gt = icmp sgt i64 %ncap, 256\n").append("  %fcap = select i1 %min_gt, i64 %ncap, i64 256\n").append("  %bytes = mul i64 %fcap, %esz\n").append("  %rb = call ptr @realloc(ptr %cur, i64 %bytes)\n").append("  %r1 = insertvalue { ptr, i64 } undef, ptr %rb, 0\n").append("  %r2 = insertvalue { ptr, i64 } %r1, i64 %fcap, 1\n").append("  ret { ptr, i64 } %r2\n").append("}\n\n");

    auto emit_ua_store_slow = [&](const char *fname, const char *grow_fn, const char *ety, const char *vty, const char *extra_sig, const char *hole_store) {
        ss.append("define internal { ptr, i64, i64 } @").append(fname).append("(ptr %p, ptr %sbuf, i64 %ln, i64 %cap, i64 %idx, ").append(vty).append(" %val").append(extra_sig).append(") #0 noinline {\n").append("  %nn = icmp sge i64 %idx, 0\n").append("  br i1 %nn, label %grow, label %neg\n").append("grow:\n").append("  %need = add i64 %idx, 1\n").append("  %ok = icmp ule i64 %need, %cap\n").append("  br i1 %ok, label %fill_init, label %do_grow\n").append("do_grow:\n").append("  %gr = call { ptr, i64 } @").append(grow_fn).append("(ptr %p, ptr %sbuf, i64 %ln, i64 %cap, i64 %need)\n").append("  %gp = extractvalue { ptr, i64 } %gr, 0\n").append("  %gc = extractvalue { ptr, i64 } %gr, 1\n").append("  br label %fill_init\n").append("fill_init:\n").append("  %fp = phi ptr [ %p, %grow ], [ %gp, %do_grow ]\n").append("  %fc_out = phi i64 [ %cap, %grow ], [ %gc, %do_grow ]\n").append("  br label %fill_loop\n").append("fill_loop:\n").append("  %fi = phi i64 [ %ln, %fill_init ], [ %fi1, %fill_step ]\n").append("  %fc = icmp slt i64 %fi, %idx\n").append("  br i1 %fc, label %fill_step, label %write_ext\n").append("fill_step:\n").append("  %fep = getelementptr inbounds ").append(ety).append(", ptr %fp, i64 %fi\n").append("  store ").append(hole_store).append(", ptr %fep\n").append("  %fi1 = add i64 %fi, 1\n").append("  br label %fill_loop\n").append("write_ext:\n").append("  %wep = getelementptr inbounds ").append(ety).append(", ptr %fp, i64 %idx\n").append("  store ").append(vty).append(" %val, ptr %wep\n").append("  %w1 = insertvalue { ptr, i64, i64 } undef, ptr %fp, 0\n").append("  %w2 = insertvalue { ptr, i64, i64 } %w1, i64 %need, 1\n").append("  %w3 = insertvalue { ptr, i64, i64 } %w2, i64 %fc_out, 2\n").append("  ret { ptr, i64, i64 } %w3\n").append("neg:\n").append("  %nidx = add i64 %idx, %ln\n").append("  %ninb = icmp ult i64 %nidx, %ln\n").append("  br i1 %ninb, label %neg_ok, label %done\n").append("neg_ok:\n").append("  %nep = getelementptr inbounds ").append(ety).append(", ptr %p, i64 %nidx\n").append("  store ").append(vty).append(" %val, ptr %nep\n").append("  br label %done\n").append("done:\n").append("  %d1 = insertvalue { ptr, i64, i64 } undef, ptr %p, 0\n").append("  %d2 = insertvalue { ptr, i64, i64 } %d1, i64 %ln, 1\n").append("  %d3 = insertvalue { ptr, i64, i64 } %d2, i64 %cap, 2\n").append("  ret { ptr, i64, i64 } %d3\n").append("}\n\n");
    };
    emit_ua_store_slow("aot_ua_store_slow", "aot_ua_grow", "i64", "i64", ", i64 %hole", "i64 %hole");
    emit_ua_store_slow("aot_ua_store_slow32", "aot_ua_grow32", "i32", "i32", "", "i32 -2147483648");

    // inline NaN boxing and VM helpers
    ss.append("define internal i64 @nb_box_int(i64 %v) alwaysinline {\n").append("  %m = and i64 %v, ").append(nb.ptr_mask).append("\n").append("  %r = or i64 %m, ").append(nb.int_tag).append("\n").append("  ret i64 %r\n").append("}\n\n");

    ss.append("define internal i64 @nb_unbox_int(i64 %v) alwaysinline {\n").append("  %s = shl i64 %v, 16\n").append("  %r = ashr i64 %s, 16\n").append("  ret i64 %r\n").append("}\n\n");

    ss.append("define internal i1 @nb_is_int(i64 %v) alwaysinline {\n").append("  %t = lshr i64 %v, 48\n").append("  %r = icmp eq i64 %t, ").append(tag._int).append("\n").append("  ret i1 %r\n").append("}\n\n");

    const uint64_t heap_tag_bits = static_cast<uint64_t>(tag._heap) << 48;
    ss.append("define internal i1 @nb_is_heap(i64 %v) alwaysinline {\n").append("  %d = xor i64 %v, ").append(heap_tag_bits).append("\n").append("  %r = icmp ult i64 %d, ").append((nb.ptr_mask + 1ULL)).append("\n").append("  ret i1 %r\n").append("}\n\n");

    // Inline the always-inline object allocation fast path so LTO-only
    // allocation inlining is preserved with native shard objects.
    ss.append("define internal i64 @aot_make_object_shaped_direct(ptr %shape, i32 %size, i64 %v0, i64 %v1, i64 %v2, i64 %v3) alwaysinline {\n").append("entry:\n").append("  %pool_cur_p = getelementptr inbounds i8, ptr @_ZN16PooledHeapObjectI9ObjectObjE4poolE, i64 8\n").append("  %pool_cur = load ptr, ptr %pool_cur_p, align 8\n").append("  %pool_beg = load ptr, ptr @_ZN16PooledHeapObjectI9ObjectObjE4poolE, align 8\n").append("  %has_free = icmp ne ptr %pool_cur, %pool_beg\n").append("  br i1 %has_free, label %pop, label %slow, !prof !7\n").append("pop:\n").append("  %cur_i = ptrtoint ptr %pool_cur to i64\n").append("  %beg_i = ptrtoint ptr %pool_beg to i64\n").append("  %span = sub i64 %cur_i, %beg_i\n").append("  %far = icmp sgt i64 %span, 24\n").append("  br i1 %far, label %prefetch, label %next_slot, !prof !7\n").append("prefetch:\n").append("  %pf_slot = getelementptr i8, ptr %pool_cur, i64 -32\n").append("  %pf_obj = load ptr, ptr %pf_slot, align 8\n").append("  call void @llvm.prefetch.p0(ptr %pf_obj, i32 1, i32 3, i32 1)\n").append("  %pf_obj2 = getelementptr i8, ptr %pf_obj, i64 64\n").append("  call void @llvm.prefetch.p0(ptr %pf_obj2, i32 1, i32 3, i32 1)\n").append("  br label %next_slot\n").append("next_slot:\n").append("  %slot = getelementptr i8, ptr %pool_cur, i64 -8\n").append("  store ptr %slot, ptr %pool_cur_p, align 8\n").append("  %oobj = load ptr, ptr %slot, align 8\n").append("  %nonnull = icmp ne ptr %oobj, null\n").append("  br i1 %nonnull, label %chk_fast, label %undo_slow, !prof !7\n").append("chk_fast:\n").append("  %fast_p = getelementptr inbounds i8, ptr %oobj, i64 3\n").append("  %fast_v = load i8, ptr %fast_p, align 1\n").append("  %is_fast = icmp eq i8 %fast_v, 1\n").append("  br i1 %is_fast, label %fast, label %undo_slow, !prof !7\n").append("undo_slow:\n").append("  store ptr %pool_cur, ptr %pool_cur_p, align 8\n").append("  br label %slow\n").append("slow:\n").append("  %slow_v = call i64 @jit_make_object_shaped_raw(ptr %shape, i32 %size, i64 %v0, i64 %v1, i64 %v2, i64 %v3)\n").append("  ret i64 %slow_v\n").append("fast:\n").append("  %shape_p = getelementptr inbounds i8, ptr %oobj, i64 16\n").append("  store ptr %shape, ptr %shape_p, align 8\n").append("  %dst = getelementptr inbounds i8, ptr %oobj, i64 24\n").append("  %sz64 = zext i32 %size to i64\n").append("  %sz8 = shl nuw nsw i64 %sz64, 3\n").append("  %end = getelementptr inbounds i8, ptr %dst, i64 %sz8\n").append("  %end_p = getelementptr inbounds i8, ptr %oobj, i64 80\n").append("  store ptr %end, ptr %end_p, align 8\n").append("  %ver_p = getelementptr inbounds i8, ptr %oobj, i64 120\n").append("  %ver = load i32, ptr %ver_p, align 8\n").append("  %ver_ok = icmp eq i32 %ver, %size\n").append("  br i1 %ver_ok, label %fields, label %set_ver, !prof !7\n").append("set_ver:\n").append("  store i32 %size, ptr %ver_p, align 8\n").append("  br label %fields\n").append("fields:\n").append("  %ge1 = icmp uge i32 %size, 1\n").append("  br i1 %ge1, label %st0, label %tracking\n").append("st0:\n").append("  store i64 %v0, ptr %dst, align 8\n").append("  %ge2 = icmp uge i32 %size, 2\n").append("  br i1 %ge2, label %st1, label %tracking\n").append("st1:\n").append("  %dst1 = getelementptr inbounds i8, ptr %dst, i64 8\n").append("  store i64 %v1, ptr %dst1, align 8\n").append("  %ge3 = icmp uge i32 %size, 3\n").append("  br i1 %ge3, label %st2, label %tracking\n").append("st2:\n").append("  %dst2 = getelementptr inbounds i8, ptr %dst, i64 16\n").append("  store i64 %v2, ptr %dst2, align 8\n").append("  %ge4 = icmp uge i32 %size, 4\n").append("  br i1 %ge4, label %st3, label %tracking\n").append("st3:\n").append("  %dst3 = getelementptr inbounds i8, ptr %dst, i64 24\n").append("  store i64 %v3, ptr %dst3, align 8\n").append("  br label %tracking\n").append("tracking:\n").append("  %est_sh = shl nuw i32 %size, 3\n").append("  %est32 = add nuw i32 %est_sh, 128\n").append("  %en_p = getelementptr inbounds i8, ptr @_ZN16GarbageCollector9singletonE, i64 129\n").append("  %en_v = load i8, ptr %en_p, align 1\n").append("  %enabled = icmp ne i8 %en_v, 0\n").append("  br i1 %enabled, label %track, label %done, !prof !7\n").append("track:\n").append("  %count_p = getelementptr inbounds i8, ptr @_ZN16GarbageCollector9singletonE, i64 16\n").append("  %cap_p = getelementptr inbounds i8, ptr @_ZN16GarbageCollector9singletonE, i64 24\n").append("  %count = load i64, ptr %count_p, align 8\n").append("  %cap = load i64, ptr %cap_p, align 8\n").append("  %has_cap = icmp ult i64 %count, %cap\n").append("  br i1 %has_cap, label %record, label %grow, !prof !7\n").append("grow:\n").append("  call void @_ZN16GarbageCollector12grow_trackedEv(ptr @_ZN16GarbageCollector9singletonE)\n").append("  br label %record\n").append("record:\n").append("  %est_p = getelementptr inbounds i8, ptr %oobj, i64 4\n").append("  store i32 %est32, ptr %est_p, align 4\n").append("  %idx_p = getelementptr inbounds i8, ptr %oobj, i64 8\n").append("  store i64 %count, ptr %idx_p, align 8\n").append("  %tracked_p = getelementptr inbounds i8, ptr %oobj, i64 2\n").append("  store i8 1, ptr %tracked_p, align 2\n").append("  %objs = load ptr, ptr @_ZN16GarbageCollector9singletonE, align 8\n").append("  %objs_e = getelementptr inbounds i64, ptr %objs, i64 %count\n").append("  store ptr %oobj, ptr %objs_e, align 8\n").append("  %fbits = and i32 %size, 7\n").append("  %fl_sh = shl nuw i32 %fbits, 2\n").append("  %fl32 = or i32 %fl_sh, 2\n").append("  %fl8 = trunc i32 %fl32 to i8\n").append("  %fls_p = getelementptr inbounds i8, ptr @_ZN16GarbageCollector9singletonE, i64 8\n").append("  %fls = load ptr, ptr %fls_p, align 8\n").append("  %fls_e = getelementptr inbounds i8, ptr %fls, i64 %count\n").append("  store i8 %fl8, ptr %fls_e, align 1\n").append("  %next = add i64 %count, 1\n").append("  store i64 %next, ptr %count_p, align 8\n").append("  %ac_p = getelementptr inbounds i8, ptr @_ZN16GarbageCollector9singletonE, i64 104\n").append("  %ac = load i64, ptr %ac_p, align 8\n").append("  %ac1 = add i64 %ac, 1\n").append("  store i64 %ac1, ptr %ac_p, align 8\n").append("  %ta_p = getelementptr inbounds i8, ptr @_ZN16GarbageCollector9singletonE, i64 152\n").append("  %ta = load i64, ptr %ta_p, align 8\n").append("  %ta1 = add i64 %ta, 1\n").append("  store i64 %ta1, ptr %ta_p, align 8\n").append("  %em_p = getelementptr inbounds i8, ptr @_ZN16GarbageCollector9singletonE, i64 184\n").append("  %em = load i64, ptr %em_p, align 8\n").append("  %est64 = zext i32 %est32 to i64\n").append("  %em1 = add i64 %em, %est64\n").append("  store i64 %em1, ptr %em_p, align 8\n").append("  %ct_p = getelementptr inbounds i8, ptr @_ZN16GarbageCollector9singletonE, i64 120\n").append("  %target = load i64, ptr %ct_p, align 8\n").append("  %over_target = icmp uge i64 %next, %target\n").append("  br i1 %over_target, label %trigger, label %check_mem\n").append("check_mem:\n").append("  %mt_p = getelementptr inbounds i8, ptr @_ZN16GarbageCollector9singletonE, i64 176\n").append("  %mt = load i64, ptr %mt_p, align 8\n").append("  %mt_on = icmp ne i64 %mt, 0\n").append("  %over_mem = icmp ugt i64 %em1, %mt\n").append("  %trig2 = and i1 %mt_on, %over_mem\n").append("  br i1 %trig2, label %trigger, label %done, !prof !7\n").append("trigger:\n").append("  %tr_p = getelementptr inbounds i8, ptr @_ZN16GarbageCollector9singletonE, i64 128\n").append("  store i8 1, ptr %tr_p, align 1\n").append("  br label %done\n").append("done:\n").append("  %o_int = ptrtoint ptr %oobj to i64\n").append("  %tagged = or i64 %o_int, ").append(heap_tag_bits).append("\n").append("  ret i64 %tagged\n").append("}\n\n");

    // shared helpers for global loads, property loads and dynamic arithmetic
    ss.append("define internal i64 @aot_load_global(ptr %vm, i32 %idx) {\n").append("  %i64 = zext i32 %idx to i64\n").append("  %vbp = getelementptr inbounds i8, ptr %vm, i64 ").append(VMGlobalCacheValidStartOff).append("\n").append("  %vep = getelementptr inbounds i8, ptr %vm, i64 ").append(VMGlobalCacheValidFinishOff).append("\n").append("  %vb = load ptr, ptr %vbp\n").append("  %ve = load ptr, ptr %vep\n").append("  %vbi = ptrtoint ptr %vb to i64\n").append("  %vei = ptrtoint ptr %ve to i64\n").append("  %vlen = sub i64 %vei, %vbi\n").append("  %inb = icmp ult i64 %i64, %vlen\n").append("  br i1 %inb, label %chk, label %miss, !prof !7\n").append("chk:\n").append("  %vp = getelementptr inbounds i8, ptr %vb, i64 %i64\n").append("  %vv = load i8, ptr %vp\n").append("  %val = icmp ne i8 %vv, 0\n").append("  br i1 %val, label %hit, label %miss, !prof !7\n").append("hit:\n").append("  %cbp = getelementptr inbounds i8, ptr %vm, i64 ").append(VMGlobalCacheStartOff).append("\n").append("  %cb = load ptr, ptr %cbp\n").append("  %cp = getelementptr inbounds i64, ptr %cb, i64 %i64\n").append("  %cv = load i64, ptr %cp\n").append("  ret i64 %cv\n").append("miss:\n").append("  %sv = tail call i64 @aot_load_global_slow(ptr %vm, i32 %idx) #0\n").append("  ret i64 %sv\n").append("}\n\n");

    ss.append("define internal i64 @aot_load_prop(ptr %vm, i64 %ob, i32 %name_idx, ptr %g_shape, ptr %g_slot) {\n").append("  %ih = call i1 @nb_is_heap(i64 %ob)\n").append("  br i1 %ih, label %hp, label %slow, !prof !7\n").append("hp:\n").append("  %op = call ptr @nb_heap_ptr(i64 %ob)\n").append("  %gfp = getelementptr inbounds i8, ptr %op, i64 ").append(kHeapHeaderGcFastObjOff).append("\n").append("  %gf = load i8, ptr %gfp, !tbaa !5\n").append("  %isgf = icmp eq i8 %gf, 1\n").append("  br i1 %isgf, label %obj_inl, label %chk_gen, !prof !7\n").append("obj_inl:\n").append("  %cshi = load ptr, ptr %g_shape, !tbaa !4\n").append("  %oshpi = getelementptr inbounds i8, ptr %op, i64 ").append(ObjShapeOff).append("\n").append("  %oshi = load ptr, ptr %oshpi, !tbaa !5\n").append("  %eqsi = icmp eq ptr %cshi, %oshi\n").append("  br i1 %eqsi, label %fast_inl, label %slow, !prof !7\n").append("fast_inl:\n").append("  %sl32i = load i32, ptr %g_slot, !tbaa !4\n").append("  %sl64i = zext i32 %sl32i to i64\n").append("  %fbi = getelementptr inbounds i8, ptr %op, i64 ").append(kObjInlineFieldsOff).append("\n").append("  %fpi = getelementptr inbounds i64, ptr %fbi, i64 %sl64i\n").append("  %fvi = load i64, ptr %fpi, !tbaa !6\n").append("  ret i64 %fvi\n").append("chk_gen:\n").append("  %ttp = getelementptr inbounds i8, ptr %op, i64 ").append(kHeapHeaderTypeTagOff).append("\n").append("  %tt = load i8, ptr %ttp, !tbaa !5\n").append("  %iso = icmp eq i8 %tt, ").append(static_cast<int>(ValueTag::Object)).append("\n").append("  br i1 %iso, label %obj_g, label %slow\n").append("obj_g:\n").append("  %dmp = getelementptr inbounds i8, ptr %op, i64 ").append(ObjDictModeOff).append("\n").append("  %dm = load i8, ptr %dmp, !tbaa !5\n").append("  %lmp = getelementptr inbounds i8, ptr %op, i64 ").append(ObjLazyFieldMaskOff).append("\n").append("  %lm = load i64, ptr %lmp, !tbaa !5\n").append("  %ndm = icmp eq i8 %dm, 0\n").append("  %nlm = icmp eq i64 %lm, 0\n").append("  %ok1 = and i1 %ndm, %nlm\n").append("  br i1 %ok1, label %obj, label %slow\n").append("obj:\n").append("  %csh = load ptr, ptr %g_shape, !tbaa !4\n").append("  %oshp = getelementptr inbounds i8, ptr %op, i64 ").append(ObjShapeOff).append("\n").append("  %osh = load ptr, ptr %oshp, !tbaa !5\n").append("  %eqs = icmp eq ptr %csh, %osh\n").append("  br i1 %eqs, label %fast, label %slow, !prof !7\n").append("fast:\n").append("  %sl32 = load i32, ptr %g_slot, !tbaa !4\n").append("  %sl64 = zext i32 %sl32 to i64\n").append("  %fbp = getelementptr inbounds i8, ptr %op, i64 ").append(ObjFieldsStartOff).append("\n").append("  %fb = load ptr, ptr %fbp, !tbaa !5\n").append("  %fp = getelementptr inbounds i64, ptr %fb, i64 %sl64\n").append("  %fv = load i64, ptr %fp, !tbaa !6\n").append("  ret i64 %fv\n").append("slow:\n").append("  %sv = tail call i64 @aot_load_prop_slow(ptr %vm, i64 %ob, i32 %name_idx, ptr %g_shape, ptr %g_slot) #0\n").append("  ret i64 %sv\n").append("}\n\n");

    auto emit_dyn_binop_helper = [&](const char *fname, const char *slow_fn, int kind) {
        ss.append("define internal i64 @").append(fname).append("(ptr %vm, i64 %a, i64 %b) {\n").append("  %ia = call i1 @nb_is_int(i64 %a)\n").append("  %ib = call i1 @nb_is_int(i64 %b)\n").append("  %both = and i1 %ia, %ib\n").append("  br i1 %both, label %fast, label %slow, !prof !7\n").append("fast:\n").append("  %ua = call i64 @nb_unbox_int(i64 %a)\n").append("  %ub = call i64 @nb_unbox_int(i64 %b)\n");
        if (kind == 0 || kind == 1) { // add / sub
            ss.append("  %rv = ").append((kind == 0 ? "add" : "sub")).append(" i64 %ua, %ub\n").append("  %sh = shl i64 %rv, 16\n").append("  %as = ashr i64 %sh, 16\n").append("  %ov = icmp ne i64 %as, %rv\n").append("  br i1 %ov, label %slow, label %ok, !prof !8\n");
        } else if (kind == 2) { // mul
            ss.append("  %pr = call { i64, i1 } @llvm.smul.with.overflow.i64(i64 %ua, i64 %ub)\n").append("  %rv = extractvalue { i64, i1 } %pr, 0\n").append("  %ov64 = extractvalue { i64, i1 } %pr, 1\n").append("  %sh = shl i64 %rv, 16\n").append("  %as = ashr i64 %sh, 16\n").append("  %ov48 = icmp ne i64 %as, %rv\n").append("  %ov = or i1 %ov64, %ov48\n").append("  br i1 %ov, label %slow, label %ok, !prof !8\n");
        } else { // mod
            ss.append("  %z = icmp eq i64 %ub, 0\n").append("  br i1 %z, label %slow, label %nz, !prof !8\n").append("nz:\n").append("  %rv = srem i64 %ua, %ub\n").append("  br label %ok\n");
        }
        ss.append("ok:\n").append("  %bx = call i64 @nb_box_int(i64 %rv)\n").append("  ret i64 %bx\n").append("slow:\n").append("  %sv = tail call i64 @").append(slow_fn).append("(ptr %vm, i64 %a, i64 %b) #0\n").append("  ret i64 %sv\n").append("}\n\n");
    };
    emit_dyn_binop_helper("aot_dyn_add", "aot_dyn_add_slow", 0);
    emit_dyn_binop_helper("aot_dyn_sub", "aot_dyn_sub_slow", 1);
    emit_dyn_binop_helper("aot_dyn_mul", "aot_dyn_mul_slow", 2);
    emit_dyn_binop_helper("aot_dyn_mod", "aot_dyn_mod_slow", 3);

    ss.append("define internal i64 @aot_dyn_mod_m31(ptr %vm, i64 %a) {\n").append("  %ia = call i1 @nb_is_int(i64 %a)\n").append("  br i1 %ia, label %fast, label %slow, !prof !7\n").append("fast:\n").append("  %ua = call i64 @nb_unbox_int(i64 %a)\n").append("  %nn = icmp sge i64 %ua, 0\n").append("  br i1 %nn, label %pos, label %neg, !prof !7\n").append("pos:\n").append("  %lo1 = and i64 %ua, 2147483647\n").append("  %hi1 = lshr i64 %ua, 31\n").append("  %t1 = add nuw nsw i64 %lo1, %hi1\n").append("  %lo2 = and i64 %t1, 2147483647\n").append("  %hi2 = lshr i64 %t1, 31\n").append("  %t2 = add nuw nsw i64 %lo2, %hi2\n").append("  %ism = icmp eq i64 %t2, 2147483647\n").append("  %rp = select i1 %ism, i64 0, i64 %t2\n").append("  %bxp = call i64 @nb_box_int(i64 %rp)\n").append("  ret i64 %bxp\n").append("neg:\n").append("  %rn = srem i64 %ua, 2147483647\n").append("  %bxn = call i64 @nb_box_int(i64 %rn)\n").append("  ret i64 %bxn\n").append("slow:\n").append("  %sv = tail call i64 @aot_dyn_mod_slow(ptr %vm, i64 %a, i64 ").append(Value::make_int(2147483647LL).raw_bits()).append(") #0\n").append("  ret i64 %sv\n").append("}\n\n");

    ss.append("define internal i64 @aot_dyn_add_mod_m31(ptr %vm, i64 %a, i64 %b) {\n").append("  %ia = call i1 @nb_is_int(i64 %a)\n").append("  %ib = call i1 @nb_is_int(i64 %b)\n").append("  %both = and i1 %ia, %ib\n").append("  br i1 %both, label %fast, label %slow, !prof !7\n").append("fast:\n").append("  %ua = call i64 @nb_unbox_int(i64 %a)\n").append("  %ub = call i64 @nb_unbox_int(i64 %b)\n").append("  %sum = add nsw i64 %ua, %ub\n").append("  %nn = icmp sge i64 %sum, 0\n").append("  br i1 %nn, label %pos, label %neg, !prof !7\n").append("pos:\n").append("  %lo1 = and i64 %sum, 2147483647\n").append("  %hi1 = lshr i64 %sum, 31\n").append("  %t1 = add nuw nsw i64 %lo1, %hi1\n").append("  %lo2 = and i64 %t1, 2147483647\n").append("  %hi2 = lshr i64 %t1, 31\n").append("  %t2 = add nuw nsw i64 %lo2, %hi2\n").append("  %ism = icmp eq i64 %t2, 2147483647\n").append("  %rp = select i1 %ism, i64 0, i64 %t2\n").append("  %bxp = call i64 @nb_box_int(i64 %rp)\n").append("  ret i64 %bxp\n").append("neg:\n").append("  %rn = srem i64 %sum, 2147483647\n").append("  %bxn = call i64 @nb_box_int(i64 %rn)\n").append("  ret i64 %bxn\n").append("slow:\n").append("  %sv0 = call i64 @aot_dyn_add_slow(ptr %vm, i64 %a, i64 %b) #0\n").append("  %sv = tail call i64 @aot_dyn_mod_m31(ptr %vm, i64 %sv0)\n").append("  ret i64 %sv\n").append("}\n\n");

    ss.append("define internal ptr @nb_heap_ptr(i64 %v) alwaysinline {\n").append("  %d = xor i64 %v, ").append(heap_tag_bits).append("\n").append("  %p = inttoptr i64 %d to ptr\n").append("  ret ptr %p\n").append("}\n\n");

    ss.append("define internal i64 @nb_box_float(double %d) alwaysinline {\n").append("  %u = fcmp uno double %d, %d\n").append("  %b = bitcast double %d to i64\n").append("  %r = select i1 %u, i64 9221120237041090560, i64 %b\n").append("  ret i64 %r\n").append("}\n\n");

    ss.append("define internal double @nb_to_double(i64 %v) alwaysinline {\n").append("  %ii = call i1 @nb_is_int(i64 %v)\n").append("  br i1 %ii, label %int_c, label %flt_c\n").append("int_c:\n").append("  %iv = call i64 @nb_unbox_int(i64 %v)\n").append("  %fd = sitofp i64 %iv to double\n").append("  ret double %fd\n").append("flt_c:\n").append("  %dd = bitcast i64 %v to double\n").append("  ret double %dd\n").append("}\n\n");

    // truthiness check with scalar fast paths
    ss.append("define internal i1 @nb_is_truthy(ptr %vm, i64 %v) alwaysinline {\n").append("  %tag = lshr i64 %v, 48\n").append("  %is_bool = icmp eq i64 %tag, ").append(tag._bool).append("\n").append("  br i1 %is_bool, label %l_bool, label %l_chk_int\n").append("l_bool:\n").append("  %bv = trunc i64 %v to i1\n").append("  ret i1 %bv\n").append("l_chk_int:\n").append("  %is_int = icmp eq i64 %tag, ").append(tag._int).append("\n").append("  br i1 %is_int, label %l_int, label %l_chk_none\n").append("l_int:\n").append("  %iv = and i64 %v, ").append(nb.ptr_mask).append("\n").append("  %nz = icmp ne i64 %iv, 0\n").append("  ret i1 %nz\n").append("l_chk_none:\n").append("  %is_none = icmp eq i64 %tag, ").append(tag._none).append("\n").append("  br i1 %is_none, label %l_none, label %l_slow\n").append("l_none:\n").append("  ret i1 false\n").append("l_slow:\n").append("  %endp_ptr = getelementptr i8, ptr %vm, i64 ").append(VMStackFinishOff).append("\n").append("  %endp = load ptr, ptr %endp_ptr\n").append("  store i64 %v, ptr %endp\n").append("  %endp1 = getelementptr i8, ptr %endp, i64 8\n").append("  store ptr %endp1, ptr %endp_ptr\n").append("  %r = call i64 @jit_check_truthy(ptr %vm)\n").append("  %rb = icmp ne i64 %r, 0\n").append("  ret i1 %rb\n").append("}\n\n");
        // clang-format on
    }
    // inline function return helper
    ss.append("define internal void @vm_inline_return(ptr %vm, i64 %ret_val) alwaysinline {\n")
        .append("  %ff_ptr = getelementptr i8, ptr %vm, i64 ")
        .append(FramesFinishOff)
        .append("\n")
        .append("  %ff_old = load ptr, ptr %ff_ptr\n")
        .append("  %ff = getelementptr i8, ptr %ff_old, i64 ")
        .append((-FrameSize))
        .append("\n")
        .append("  store ptr %ff, ptr %ff_ptr\n")
        .append("  %sb_ptr = getelementptr i8, ptr %ff, i64 ")
        .append(SlotBaseOff)
        .append("\n")
        .append("  %sb_idx = load i64, ptr %sb_ptr\n")
        .append("  %st_start_ptr = getelementptr i8, ptr %vm, i64 ")
        .append(VMStackStartOff)
        .append("\n")
        .append("  %st_start = load ptr, ptr %st_start_ptr\n")
        .append("  %dst = getelementptr i64, ptr %st_start, i64 %sb_idx\n")
        .append("  store i64 %ret_val, ptr %dst\n")
        .append("  %new_end = getelementptr i64, ptr %dst, i64 1\n")
        .append("  %st_end_ptr = getelementptr i8, ptr %vm, i64 ")
        .append(VMStackFinishOff)
        .append("\n")
        .append("  store ptr %new_end, ptr %st_end_ptr\n")
        .append("  ret void\n")
        .append("}\n\n");

    // load a VM slot pointer
    ss.append("define internal ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 %slot) alwaysinline {\n")
        .append("  %st_start_ptr = getelementptr i8, ptr %vm, i64 ")
        .append(VMStackStartOff)
        .append("\n")
        .append("  %st_start = load ptr, ptr %st_start_ptr\n")
        .append("  %idx = add i64 %sb_idx, %slot\n")
        .append("  %p = getelementptr i64, ptr %st_start, i64 %idx\n")
        .append("  ret ptr %p\n")
        .append("}\n\n");

    // reset vm->stack.end for a frame
    ss.append("define internal ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 %num_slots) alwaysinline {\n")
        .append("  %p = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 %num_slots)\n")
        .append("  %st_end_ptr = getelementptr i8, ptr %vm, i64 ")
        .append(VMStackFinishOff)
        .append("\n")
        .append("  store ptr %p, ptr %st_end_ptr\n")
        .append("  ret ptr %p\n")
        .append("}\n\n");

    out_.append(ss.str());
}

bool LlvmModuleEmitter::emit_leaf_method(
    const Chunk &chunk,
    uint32_t func_idx,
    const ClassLayout &layout,
    const GlobalIntMap &global_const_ints,
    const std::string &symbol,
    uint32_t *out_aos_num_fields,
    uint64_t *out_aos_fast_max
) {
    if (func_idx >= chunk.functions.size()) {
        return false;
    }
    const FunctionMeta &fm = chunk.functions[func_idx];
    if (fm.param_count != 0 || fm.capture_count != 0 || fm.rest_param_index >= 0) {
        return false;
    }

    Func f;
    if (!ir::build(chunk, func_idx, f)) {
        return false;
    }
    ir::remove_unreachable_blocks(f);
    if (f.blocks.size() != 1 || f.entry == InvalidBlock) {
        return false;
    }
    const Block &b = f.blocks[f.entry];
    if (!b.phis.empty() || b.terminator == InvalidValue) {
        return false;
    }
    if (f.inst(b.terminator).op != Op::Return) {
        return false;
    }

    // validate a pure leaf field or Int48 body
    auto field_slot_of = [&](uint32_t name_idx) -> int32_t {
        if (name_idx >= chunk.strings.size()) {
            return -1;
        }
        auto it = layout.index.find(chunk.strings[name_idx]);
        return it != layout.index.end() ? static_cast<int32_t>(it->second) : -1;
    };
    // check for the small non-negative fast path
    bool fast_small_nonneg = true;
    bool has_var_mul = false;
    bool has_const_mod = false;
    int64_t max_const_mul = 1;
    std::vector<int32_t> read_field_slots;
    std::unordered_set<int32_t> read_field_seen;
    for (ValueId vid : b.insts) {
        const Inst &in = f.inst(vid);
        switch (in.op) {
            case Op::LoadThis:
            case Op::NConst:
            case Op::Pop:
            case Op::Dup:
                break;
            case Op::CheckType: {
                if (in.operands.size() != 1 || in.imm_u32 >= chunk.strings.size()) {
                    return false;
                }
                const std::string &tn = chunk.strings[in.imm_u32];
                // leaf method values satisfy int, float, number, any and unknown checks
                if (tn != "int" && tn != "float" && tn != "number" && tn != "any" && tn != "unknown") {
                    return false;
                }
                break;
            }
            case Op::IConst:
                if (in.imm_int < 0 || in.imm_int > 0x7FFFFFFFLL) {
                    fast_small_nonneg = false;
                }
                break;
            case Op::LoadGlobal: {
                auto git = global_const_ints.find(in.imm_u32);
                if (git == global_const_ints.end()) {
                    return false;
                }
                if (git->second < 0 || git->second > 0x7FFFFFFFLL) {
                    fast_small_nonneg = false;
                }
                break;
            }
            case Op::LoadProperty: {
                if (in.operands.size() != 1 || f.inst(in.operands[0]).op != Op::LoadThis) {
                    return false;
                }
                int32_t fs = field_slot_of(in.imm_u32);
                if (fs < 0) {
                    return false;
                }
                if (read_field_seen.insert(fs).second) {
                    read_field_slots.push_back(fs);
                }
                break;
            }
            case Op::StoreProperty:
                if (in.operands.size() != 2 || f.inst(in.operands[0]).op != Op::LoadThis || field_slot_of(in.imm_u32) < 0) {
                    return false;
                }
                break;
            case Op::DynAdd:
            case Op::IAdd:
                if (in.operands.size() != 2) {
                    return false;
                }
                break;
            case Op::DynSub:
            case Op::ISub:
                if (in.operands.size() != 2) {
                    return false;
                }
                fast_small_nonneg = false;
                break;
            case Op::DynMul:
            case Op::IMul: {
                if (in.operands.size() != 2) {
                    return false;
                }
                const Inst &la = f.inst(in.operands[0]);
                const Inst &lb = f.inst(in.operands[1]);
                if (la.op != Op::IConst && lb.op != Op::IConst) {
                    has_var_mul = true;
                } else {
                    int64_t mc = (la.op == Op::IConst) ? la.imm_int : lb.imm_int;
                    if (mc > max_const_mul) {
                        max_const_mul = mc;
                    }
                }
                if (la.op == Op::DynMul || la.op == Op::IMul || lb.op == Op::DynMul || lb.op == Op::IMul) {
                    fast_small_nonneg = false;
                }
                break;
            }
            case Op::DynMod:
            case Op::IMod: {
                if (in.operands.size() != 2) {
                    return false;
                }
                const Inst &rb = f.inst(in.operands[1]);
                int64_t mod_c = 0;
                if (rb.op == Op::IConst) {
                    mod_c = rb.imm_int;
                } else if (rb.op == Op::LoadGlobal && global_const_ints.count(rb.imm_u32)) {
                    mod_c = global_const_ints.at(rb.imm_u32);
                }
                if (mod_c > 0 && mod_c <= 0x7FFFFFFFLL) {
                    has_const_mod = true;
                } else {
                    fast_small_nonneg = false;
                }
                break;
            }
            default:
                return false;
        }
    }
    if (read_field_slots.size() > 6) {
        fast_small_nonneg = false;
    }
    const uint64_t leaf_fast_max = (has_var_mul && has_const_mod) ? 0x00007FFFULL : 0x007FFFFFULL;
    const bool leaf_fits_u32 = (leaf_fast_max <= 0x7FFFULL) || (!has_var_mul && max_const_mul <= 128);

    // emit the leaf method helper
    // return boxed value on success or -1 to use the slow fallback
    line("define internal i64 @" + symbol + "(ptr %vm, ptr %inst) alwaysinline {");
    line("entry:");
    std::string fbase = tmp("fb");
    if (layout.names.size() <= ClassInstance::kInlineFieldCap) {
        line("  " + fbase + " = getelementptr inbounds i8, ptr %inst, i64 " + std::to_string(ClassInstanceInlineFieldsOff));
    } else {
        std::string fsp = tmp("fsp");
        line("  " + fsp + " = getelementptr inbounds i8, ptr %inst, i64 " + std::to_string(ClassInstanceFieldsStartOff));
        line("  " + fbase + " = load ptr, ptr " + fsp + ", !tbaa !5");
    }

    std::unordered_map<int32_t, std::string> preloaded_field;
    if (fast_small_nonneg) {
        // unbox read fields and validate them with one range check
        // Since leaf_fast_max is (2^k - 1), (u0 | u1 | ...) <= leaf_fast_max iff every ui in [0, leaf_fast_max].
        std::string combined;
        for (int32_t fs : read_field_slots) {
            std::string ep = tmp("fp"), raw = tmp("fv"), u = tmp("fu");
            line("  " + ep + " = getelementptr inbounds i64, ptr " + fbase + ", i64 " + std::to_string(fs));
            line("  " + raw + " = load i64, ptr " + ep + ", !tbaa !6");
            line("  " + u + " = sub i64 " + raw + ", " + std::to_string(nb.int_tag));
            preloaded_field[fs] = u;
            if (combined.empty()) {
                combined = u;
            } else {
                std::string nxt = tmp("for");
                line("  " + nxt + " = or i64 " + combined + ", " + u);
                combined = nxt;
            }
        }
        if (!combined.empty()) {
            std::string ok = tmp("fok");
            std::string l_ok = "fok_" + std::to_string(tmp_id_++);
            line("  " + ok + " = icmp ule i64 " + combined + ", " + std::to_string(leaf_fast_max));
            line("  br i1 " + ok + ", label %" + l_ok + ", label %deopt, !prof !7");
            line(l_ok + ":");
        }
    }

    std::vector<std::string> vname(f.insts.size());
    std::vector<bool> is_raw_i64(f.insts.size(), false);

    auto get_i64 = [&](ValueId v) -> std::string {
        if (is_raw_i64[v]) {
            return vname[v];
        }
        return "0";
    };

    for (ValueId vid : b.insts) {
        const Inst &in = f.inst(vid);
        switch (in.op) {
            case Op::LoadThis:
            case Op::Pop:
                break;
            case Op::IConst:
                vname[vid] = std::to_string(in.imm_int);
                is_raw_i64[vid] = true;
                break;
            case Op::NConst:
                vname[vid] = std::to_string(nb.none_tag);
                break;
            case Op::Dup:
            case Op::CheckType:
                vname[vid] = vname[in.operands[0]];
                is_raw_i64[vid] = is_raw_i64[in.operands[0]];
                break;
            case Op::LoadGlobal:
                vname[vid] = std::to_string(global_const_ints.at(in.imm_u32));
                is_raw_i64[vid] = true;
                break;
            case Op::LoadProperty: {
                int32_t fidx = field_slot_of(in.imm_u32);
                if (fast_small_nonneg) {
                    auto pit = preloaded_field.find(fidx);
                    if (pit != preloaded_field.end()) {
                        vname[vid] = pit->second;
                        is_raw_i64[vid] = true;
                        break;
                    }
                }
                std::string ep = tmp("fp"), raw = tmp("fv"), ii = tmp("fi"), uv = tmp("fu");
                std::string l_ok = "fok_" + std::to_string(tmp_id_++);
                line("  " + ep + " = getelementptr inbounds i64, ptr " + fbase + ", i64 " + std::to_string(fidx));
                line("  " + raw + " = load i64, ptr " + ep + ", !tbaa !6");
                line("  " + ii + " = call i1 @nb_is_int(i64 " + raw + ")");
                line("  br i1 " + ii + ", label %" + l_ok + ", label %deopt");
                line(l_ok + ":");
                line("  " + uv + " = call i64 @nb_unbox_int(i64 " + raw + ")");
                vname[vid] = uv;
                is_raw_i64[vid] = true;
                break;
            }
            case Op::StoreProperty: {
                int32_t fidx = field_slot_of(in.imm_u32);
                std::string ep = tmp("fp"), bx = tmp("fbx");
                std::string val = is_raw_i64[in.operands[1]] ? get_i64(in.operands[1]) : "";
                if (!val.empty()) {
                    if (fast_small_nonneg) {
                        line("  " + bx + " = or i64 " + val + ", " + std::to_string(nb.int_tag));
                        preloaded_field[fidx] = val;
                    } else {
                        line("  " + bx + " = call i64 @nb_box_int(i64 " + val + ")");
                    }
                } else {
                    bx = vname[in.operands[1]];
                    preloaded_field.erase(fidx);
                }
                line("  " + ep + " = getelementptr inbounds i64, ptr " + fbase + ", i64 " + std::to_string(fidx));
                line("  store i64 " + bx + ", ptr " + ep + ", !tbaa !6");
                vname[vid] = val.empty() ? bx : val;
                is_raw_i64[vid] = !val.empty();
                break;
            }
            case Op::DynAdd:
            case Op::IAdd:
            case Op::DynSub:
            case Op::ISub:
            case Op::DynMul:
            case Op::IMul: {
                std::string a = get_i64(in.operands[0]);
                std::string b_op = get_i64(in.operands[1]);
                std::string rv = tmp("lr");
                if (fast_small_nonneg) {
                    const char *opn = (in.op == Op::DynMul || in.op == Op::IMul) ? "mul nuw nsw" : "add nuw nsw";
                    line("  " + rv + " = " + std::string(opn) + " i64 " + a + ", " + b_op);
                    vname[vid] = rv;
                    is_raw_i64[vid] = true;
                    break;
                }
                std::string ovf;
                if (in.op == Op::DynMul || in.op == Op::IMul) {
                    std::string pr = tmp("lpr"), ov64 = tmp("lov64"), sh = tmp("lsh"), as = tmp("las"), ov48 = tmp("lov48");
                    line("  " + pr + " = call { i64, i1 } @llvm.smul.with.overflow.i64(i64 " + a + ", i64 " + b_op + ")");
                    line("  " + rv + " = extractvalue { i64, i1 } " + pr + ", 0");
                    line("  " + ov64 + " = extractvalue { i64, i1 } " + pr + ", 1");
                    line("  " + sh + " = shl i64 " + rv + ", 16");
                    line("  " + as + " = ashr i64 " + sh + ", 16");
                    line("  " + ov48 + " = icmp ne i64 " + as + ", " + rv);
                    ovf = tmp("lov");
                    line("  " + ovf + " = or i1 " + ov64 + ", " + ov48);
                } else {
                    const char *opn = (in.op == Op::DynAdd || in.op == Op::IAdd) ? "add" : "sub";
                    line("  " + rv + " = " + std::string(opn) + " i64 " + a + ", " + b_op);
                    std::string sh = tmp("lsh"), as = tmp("las");
                    line("  " + sh + " = shl i64 " + rv + ", 16");
                    line("  " + as + " = ashr i64 " + sh + ", 16");
                    ovf = tmp("lov");
                    line("  " + ovf + " = icmp ne i64 " + as + ", " + rv);
                }
                std::string l_ok = "lok_" + std::to_string(tmp_id_++);
                line("  br i1 " + ovf + ", label %deopt, label %" + l_ok);
                line(l_ok + ":");
                vname[vid] = rv;
                is_raw_i64[vid] = true;
                break;
            }
            case Op::DynMod:
            case Op::IMod: {
                std::string a = get_i64(in.operands[0]);
                std::string b_op = get_i64(in.operands[1]);
                if (fast_small_nonneg) {
                    // use 32-bit urem when values fit in u32
                    if (leaf_fits_u32) {
                        std::string a32 = tmp("la32"), b32 = tmp("lb32"), r32 = tmp("lr32"), r64 = tmp("lm");
                        line("  " + a32 + " = trunc i64 " + a + " to i32");
                        line("  " + b32 + " = trunc i64 " + b_op + " to i32");
                        line("  " + r32 + " = urem i32 " + a32 + ", " + b32);
                        line("  " + r64 + " = zext i32 " + r32 + " to i64");
                        vname[vid] = r64;
                    } else {
                        std::string r64 = tmp("lm");
                        line("  " + r64 + " = urem i64 " + a + ", " + b_op);
                        vname[vid] = r64;
                    }
                    is_raw_i64[vid] = true;
                    break;
                }
                std::string z = tmp("lz"), r = tmp("lm");
                std::string l_ok = "lmok_" + std::to_string(tmp_id_++);
                line("  " + z + " = icmp eq i64 " + b_op + ", 0");
                line("  br i1 " + z + ", label %deopt, label %" + l_ok);
                line(l_ok + ":");
                line("  " + r + " = srem i64 " + a + ", " + b_op);
                vname[vid] = r;
                is_raw_i64[vid] = true;
                break;
            }
            default:
                break;
        }
    }
    const Inst &ret = f.inst(b.terminator);
    if (ret.operands.empty() || ret.operands[0] == InvalidValue) {
        line("  ret i64 " + std::to_string(nb.none_tag));
    } else if (is_raw_i64[ret.operands[0]]) {
        std::string bx = tmp("rbx");
        line("  " + bx + " = call i64 @nb_box_int(i64 " + vname[ret.operands[0]] + ")");
        line("  ret i64 " + bx);
    } else {
        line("  ret i64 " + vname[ret.operands[0]]);
    }
    line("deopt:");
    line("  ret i64 -1");
    line("}\n");

    // emit a pure i32 AoS leaf variant when all fields fit in u32
    bool self_contained_u32 = fast_small_nonneg && leaf_fits_u32 && layout.names.size() <= 6 && !read_field_slots.empty();
    if (self_contained_u32) {
        const Inst &ret_check = f.inst(b.terminator);
        if (!ret_check.operands.empty() && ret_check.operands[0] != InvalidValue && f.inst(ret_check.operands[0]).op != Op::NConst) {
            self_contained_u32 = false;
        }
    }
    if (self_contained_u32) {
        for (ValueId vid : b.insts) {
            const Inst &in = f.inst(vid);
            if (in.op == Op::StoreProperty) {
                ValueId rvid = in.operands[1];
                while (rvid != InvalidValue && (f.inst(rvid).op == Op::Dup || f.inst(rvid).op == Op::CheckType) && !f.inst(rvid).operands.empty()) {
                    rvid = f.inst(rvid).operands[0];
                }
                const Inst &rv = f.inst(rvid);
                if (rv.op == Op::IConst && rv.imm_int >= 0 && static_cast<uint64_t>(rv.imm_int) <= leaf_fast_max) {
                    continue;
                }
                if ((rv.op == Op::IMod || rv.op == Op::DynMod) && rv.operands.size() == 2) {
                    ValueId mvid = rv.operands[1];
                    while (mvid != InvalidValue && (f.inst(mvid).op == Op::Dup || f.inst(mvid).op == Op::CheckType) && !f.inst(mvid).operands.empty()) {
                        mvid = f.inst(mvid).operands[0];
                    }
                    const Inst &mi = f.inst(mvid);
                    int64_t mc = 0;
                    if (mi.op == Op::IConst) {
                        mc = mi.imm_int;
                    } else if (mi.op == Op::LoadGlobal && global_const_ints.count(mi.imm_u32)) {
                        mc = global_const_ints.at(mi.imm_u32);
                    }
                    if (mc > 0 && static_cast<uint64_t>(mc) <= leaf_fast_max) {
                        continue;
                    }
                }
                self_contained_u32 = false;
                break;
            }
        }
    }
    if (self_contained_u32) {
        if (out_aos_num_fields) {
            *out_aos_num_fields = static_cast<uint32_t>(layout.names.size());
        }
        if (out_aos_fast_max) {
            *out_aos_fast_max = leaf_fast_max;
        }
        line("@" + symbol + "_lay = internal global ptr null, align 8\n");
        line("define internal void @" + symbol + "_aos(ptr nocapture %f) alwaysinline {");
        line("entry:");
        std::unordered_map<int32_t, std::string> af;
        for (int32_t fs : read_field_slots) {
            std::string ep = tmp("afp"), v = tmp("afv");
            line("  " + ep + " = getelementptr inbounds i32, ptr %f, i64 " + std::to_string(fs));
            line("  " + v + " = load i32, ptr " + ep);
            af[fs] = v;
        }
        std::vector<std::string> av(f.insts.size());
        for (ValueId vid : b.insts) {
            const Inst &in = f.inst(vid);
            switch (in.op) {
                case Op::LoadThis:
                case Op::Pop:
                case Op::NConst:
                    break;
                case Op::IConst:
                    av[vid] = std::to_string(static_cast<uint32_t>(in.imm_int));
                    break;
                case Op::LoadGlobal:
                    av[vid] = std::to_string(static_cast<uint32_t>(global_const_ints.at(in.imm_u32)));
                    break;
                case Op::Dup:
                case Op::CheckType:
                    av[vid] = av[in.operands[0]];
                    break;
                case Op::LoadProperty:
                    av[vid] = af[field_slot_of(in.imm_u32)];
                    break;
                case Op::StoreProperty: {
                    int32_t fs = field_slot_of(in.imm_u32);
                    std::string ep = tmp("afsp");
                    line("  " + ep + " = getelementptr inbounds i32, ptr %f, i64 " + std::to_string(fs));
                    line("  store i32 " + av[in.operands[1]] + ", ptr " + ep);
                    af[fs] = av[in.operands[1]];
                    av[vid] = av[in.operands[1]];
                    break;
                }
                case Op::DynAdd:
                case Op::IAdd: {
                    std::string r = tmp("afa");
                    line("  " + r + " = add nuw i32 " + av[in.operands[0]] + ", " + av[in.operands[1]]);
                    av[vid] = r;
                    break;
                }
                case Op::DynMul:
                case Op::IMul: {
                    std::string r = tmp("afm");
                    line("  " + r + " = mul nuw i32 " + av[in.operands[0]] + ", " + av[in.operands[1]]);
                    av[vid] = r;
                    break;
                }
                case Op::DynMod:
                case Op::IMod: {
                    std::string r = tmp("afr");
                    line("  " + r + " = urem i32 " + av[in.operands[0]] + ", " + av[in.operands[1]]);
                    av[vid] = r;
                    break;
                }
                default:
                    break;
            }
        }
        line("  ret void");
        line("}\n");
    }
    return true;
}

bool LlvmModuleEmitter::emit_function(
    const Chunk &chunk,
    uint32_t chunk_idx,
    const Func &f_main,
    const std::vector<Ty> &slot_types_main,
    const GlobalIntMap &global_const_ints,
    const ImmutableGlobalFuncMap &immutable_global_funcs,
    const std::unordered_map<uint32_t, std::vector<LlvmLeafMethodInfo>> &leaf_methods_by_name,
    const std::unordered_set<uint32_t> &fast_call_funcs,
    const std::unordered_set<uint32_t> &int48_param_fast_funcs,
    const Func *fast_ir_override,
    const std::vector<Ty> *fast_slot_types_override,
    const AotMethodIndices &methods,
    const std::string &symbol,
    uint32_t *out_required_slots
) {
    if (chunk_idx >= chunk.functions.size()) {
        return false;
    }
    const FunctionMeta &fm = chunk.functions[chunk_idx];

    auto emit_variant = [&](const Func &f, const std::vector<Ty> &slot_types, bool is_fast_call, bool raw_int48_params) -> bool {
        if (f.blocks.empty() || f.entry == InvalidBlock || !f.meta) {
            return false;
        }
        const uint32_t orig_slots = f.num_slots;

        PreparedDelegateInfo delegate_info = find_prepared_delegates(chunk, fm, f, orig_slots, immutable_global_funcs, fast_call_funcs);
        const auto &prepared_delegate_slots = delegate_info.slots;
        auto &prepared_delegate_trap_fn = delegate_info.trap_fn;
        const auto &delegate_prepare_vids = delegate_info.prepare_vids;

        GcRootInfo gc_info = assign_gc_roots(f, orig_slots);
        auto gc_root_slot = std::move(gc_info.gc_root_slot);
        auto def_blk = std::move(gc_info.def_blk);
        auto clear_gc_roots_after = std::move(gc_info.clear_gc_roots_after);
        uint32_t num_slots = gc_info.num_slots;
        if (!is_fast_call && out_required_slots) {
            *out_required_slots = num_slots;
        }
        const uint32_t reserve_slots = num_slots + 64;

        LocalSlotAllocas slot_alloc = classify_local_slots(f, slot_types, orig_slots, num_slots, raw_int48_params);
        auto slot_in_alloca = std::move(slot_alloc.in_alloca);
        auto slot_wt_alloca = std::move(slot_alloc.wt_alloca);
        auto slot_alloca_ty = std::move(slot_alloc.alloca_ty);
        // Find non-escaping local int and scalar arrays. They use raw stack or
        // malloc buffers and skip ArrayObj allocation, tag checks, and alias barriers.
        std::vector<bool> slot_unboxed_arr(orig_slots, false);
        std::vector<bool> slot_ua_is_boxed(orig_slots, false);
        std::vector<bool> slot_ua_is_i32(orig_slots, false);
        std::unordered_map<ValueId, uint32_t> make_array_ua_slot;
        auto ua_check_type_satisfied = [&](uint32_t type_idx, bool int_elements) -> bool {
            if (type_idx >= chunk.strings.size()) {
                return false;
            }
            const std::string &tn = chunk.strings[type_idx];
            if (tn == "any" || tn == "unknown" || tn == "array" || tn == "Array" || tn == "any[]") {
                return true;
            }
            if (!int_elements) {
                return false;
            }
            auto accepts_int = [](const std::string &base) {
                return base == "int" || base == "number" || base == "float" || base == "any" || base == "unknown";
            };
            if (tn.size() > 2 && tn.compare(tn.size() - 2, 2, "[]") == 0) {
                return accepts_int(tn.substr(0, tn.size() - 2));
            }
            if (tn.size() > 7 && tn.compare(0, 6, "Array<") == 0 && tn.back() == '>') {
                return accepts_int(tn.substr(6, tn.size() - 7));
            }
            return false;
        };
        {
            ir::IntArraySlots cand = ir::analyze_int_array_slots(f, methods.push_idx, methods.length_method_idx);
            // Build user lists for MakeArray instructions so we can verify every use.
            std::unordered_map<ValueId, std::vector<ValueId>> ma_users;
            for (const Block &b : f.blocks) {
                auto record_uses = [&](ValueId uid) {
                    const Inst &uin = f.inst(uid);
                    for (ValueId op : uin.operands) {
                        if (op != InvalidValue && f.inst(op).op == Op::MakeArray) {
                            ma_users[op].push_back(uid);
                        }
                    }
                };
                for (ValueId p : b.phis) {
                    record_uses(p);
                }
                for (ValueId vid : b.insts) {
                    record_uses(vid);
                }
                if (b.terminator != InvalidValue) {
                    record_uses(b.terminator);
                }
            }
            auto unwrap_dup = [&](ValueId v) -> ValueId {
                for (int d = 0; d < 8 && v != InvalidValue; ++d) {
                    const Inst &di = f.inst(v);
                    if (di.op == Op::Dup && di.operands.size() == 1) {
                        v = di.operands[0];
                    } else {
                        break;
                    }
                }
                return v;
            };
            auto check_non_escaping_arr_slot = [&](uint32_t s, bool require_i48_vals, std::vector<ValueId> &my_mas) -> bool {
                if (s < f.num_params || s >= orig_slots) {
                    return false;
                }
                bool captured = s < f.captured_local_slots.size() && f.captured_local_slots[s] != 0;
                if (captured) {
                    return false;
                }
                my_mas.clear();
                auto is_my_load = [&](ValueId v) -> bool {
                    ValueId u = unwrap_dup(v);
                    return u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 == s;
                };
                std::function<bool(ValueId, int)> is_scalar_val = [&](ValueId v, int depth) -> bool {
                    if (v == InvalidValue || depth > 8) {
                        return false;
                    }
                    v = unwrap_dup(v);
                    const Inst &in = f.inst(v);
                    if (in.type == Ty::Int48 || in.type == Ty::Float || in.type == Ty::Bool || in.type == Ty::None || in.type == Ty::Number) {
                        return true;
                    }
                    if (in.op == Op::LoadIndex && in.operands.size() >= 2 && is_my_load(in.operands[0])) {
                        return true;
                    }
                    if ((in.op == Op::DynAdd || in.op == Op::DynSub || in.op == Op::DynMul || in.op == Op::DynMod || in.op == Op::DynDiv) &&
                        in.operands.size() == 2) {
                        return is_scalar_val(in.operands[0], depth + 1) && is_scalar_val(in.operands[1], depth + 1);
                    }
                    return false;
                };
                for (const Block &b : f.blocks) {
                    for (ValueId p : b.phis) {
                        for (ValueId op : f.inst(p).operands) {
                            if (is_my_load(op)) {
                                return false;
                            }
                        }
                    }
                    for (ValueId vid : b.insts) {
                        const Inst &in = f.inst(vid);
                        if ((in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot ||
                             in.op == Op::StrAppendSlot) &&
                            in.imm_u32 == s) {
                            return false;
                        }
                        if (in.op == Op::CopySlot && (in.imm_u32 == s || static_cast<uint32_t>(in.imm_int) == s)) {
                            return false;
                        }
                        if (in.op == Op::StoreSlot && in.imm_u32 == s) {
                            ValueId rhs = unwrap_dup(in.operands[0]);
                            const Inst &ri = f.inst(rhs);
                            if (ri.op == Op::MakeArray) {
                                if (!require_i48_vals) {
                                    for (ValueId ev : ri.operands) {
                                        if (!is_scalar_val(ev, 0)) {
                                            return false;
                                        }
                                    }
                                }
                                my_mas.push_back(rhs);
                            } else if (ri.op == Op::LoadSlot && ri.imm_u32 == s) {
                                // self copy
                            } else {
                                return false;
                            }
                            continue;
                        }
                        if (in.op == Op::Pop || in.op == Op::Dup) {
                            continue;
                        }
                        if (in.op == Op::CheckType && in.operands.size() == 1 && is_my_load(in.operands[0])) {
                            // ignore a dead type check on a non-escaping local array
                            bool only_pop = true;
                            for (const Block &ub : f.blocks) {
                                for (ValueId uvid : ub.insts) {
                                    const Inst &uin = f.inst(uvid);
                                    if (uin.op == Op::Pop) {
                                        continue;
                                    }
                                    for (ValueId op : uin.operands) {
                                        if (op == vid) {
                                            only_pop = false;
                                            break;
                                        }
                                    }
                                    if (!only_pop) {
                                        break;
                                    }
                                }
                                if (!only_pop) {
                                    break;
                                }
                            }
                            if (only_pop && ua_check_type_satisfied(in.imm_u32, require_i48_vals)) {
                                continue;
                            }
                            return false;
                        }
                        if (in.op == Op::LoadIndex && in.operands.size() >= 2) {
                            if (is_my_load(in.operands[1])) {
                                return false;
                            }
                            continue;
                        }
                        if (in.op == Op::StoreIndex && in.operands.size() >= 3) {
                            if (is_my_load(in.operands[1]) || is_my_load(in.operands[2])) {
                                return false;
                            }
                            if (is_my_load(in.operands[0])) {
                                if (require_i48_vals) {
                                    if (f.inst(in.operands[2]).type != Ty::Int48) {
                                        return false;
                                    }
                                } else {
                                    if (!is_scalar_val(in.operands[2], 0)) {
                                        return false;
                                    }
                                }
                            }
                            continue;
                        }
                        if (in.op == Op::CallMethod && !in.operands.empty()) {
                            for (size_t oi = 1; oi < in.operands.size(); ++oi) {
                                if (is_my_load(in.operands[oi])) {
                                    return false;
                                }
                            }
                            if (is_my_load(in.operands[0])) {
                                const bool is_len = (in.imm_u32 == methods.length_method_idx && in.imm_int == 0 && in.operands.size() == 1);
                                const bool is_push = (in.imm_u32 == methods.push_idx && in.imm_int == 1 && in.operands.size() == 2);
                                if (is_len) {
                                    continue;
                                }
                                if (is_push) {
                                    if (require_i48_vals) {
                                        if (f.inst(in.operands[1]).type != Ty::Int48) {
                                            return false;
                                        }
                                    } else {
                                        if (!is_scalar_val(in.operands[1], 0)) {
                                            return false;
                                        }
                                    }
                                    continue;
                                }
                                return false;
                            }
                            continue;
                        }
                        if (in.op == Op::LoadProperty && !in.operands.empty()) {
                            if (is_my_load(in.operands[0]) && in.imm_u32 != methods.length_method_idx) {
                                return false;
                            }
                            continue;
                        }
                        for (ValueId op : in.operands) {
                            if (is_my_load(op)) {
                                return false;
                            }
                        }
                    }
                    if (b.terminator != InvalidValue) {
                        const Inst &tm = f.inst(b.terminator);
                        if (tm.op == Op::SelfTailCall) {
                            return false;
                        }
                        for (ValueId op : tm.operands) {
                            if (is_my_load(op)) {
                                return false;
                            }
                        }
                    }
                }
                if (my_mas.empty()) {
                    return false;
                }
                for (ValueId mv : my_mas) {
                    if (make_array_ua_slot.count(mv)) {
                        return false;
                    }
                    auto uit = ma_users.find(mv);
                    if (uit != ma_users.end()) {
                        for (ValueId uid : uit->second) {
                            const Inst &uin = f.inst(uid);
                            if (uin.op == Op::Pop) {
                                continue;
                            }
                            if (uin.op == Op::StoreSlot && uin.imm_u32 == s) {
                                continue;
                            }
                            if (uin.op == Op::CallMethod && !uin.operands.empty() && uin.operands[0] == mv && uin.imm_u32 == methods.length_method_idx &&
                                uin.imm_int == 0) {
                                continue;
                            }
                            if (uin.op == Op::LoadProperty && !uin.operands.empty() && uin.operands[0] == mv && uin.imm_u32 == methods.length_method_idx) {
                                continue;
                            }
                            return false;
                        }
                    }
                }
                return true;
            };
            for (uint32_t s : cand) {
                std::vector<ValueId> my_mas;
                if (!check_non_escaping_arr_slot(s, true, my_mas)) {
                    continue;
                }
                slot_unboxed_arr[s] = true;
                slot_ua_is_boxed[s] = false;
                slot_in_alloca[s] = false;
                slot_wt_alloca[s] = false;
                for (ValueId mv : my_mas) {
                    make_array_ua_slot[mv] = s;
                    gc_root_slot[mv] = UINT32_MAX;
                }
            }
            // also promote non-escaping scalar arrays to stack storage
            for (uint32_t s = f.num_params; s < orig_slots; ++s) {
                if (slot_unboxed_arr[s] || slot_in_alloca[s]) {
                    continue;
                }
                std::vector<ValueId> my_mas;
                if (!check_non_escaping_arr_slot(s, false, my_mas)) {
                    continue;
                }
                slot_unboxed_arr[s] = true;
                slot_ua_is_boxed[s] = true;
                slot_in_alloca[s] = false;
                slot_wt_alloca[s] = false;
                for (ValueId mv : my_mas) {
                    make_array_ua_slot[mv] = s;
                    gc_root_slot[mv] = UINT32_MAX;
                }
            }
        }
        // detect read-only constant int arrays
        std::unordered_map<uint32_t, std::pair<std::string, size_t>> const_int_arr_global;
        for (uint32_t s = 0; s < orig_slots; ++s) {
            if (!slot_unboxed_arr[s] || slot_ua_is_boxed[s]) {
                continue;
            }
            ValueId single_ma = InvalidValue;
            int ma_count = 0;
            bool has_mut = false;
            auto unwrap_d = [&](ValueId v) -> ValueId {
                for (int d = 0; d < 8 && v != InvalidValue; ++d) {
                    const Inst &di = f.inst(v);
                    if (di.op == Op::Dup && di.operands.size() == 1) {
                        v = di.operands[0];
                    } else {
                        break;
                    }
                }
                return v;
            };
            for (const Block &b : f.blocks) {
                for (ValueId vid : b.insts) {
                    const Inst &in = f.inst(vid);
                    if (in.op == Op::MakeArray) {
                        auto mit = make_array_ua_slot.find(vid);
                        if (mit != make_array_ua_slot.end() && mit->second == s) {
                            single_ma = vid;
                            ma_count++;
                        }
                    } else if (in.op == Op::StoreIndex && !in.operands.empty()) {
                        ValueId u = unwrap_d(in.operands[0]);
                        if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 == s) {
                            has_mut = true;
                        }
                    } else if (in.op == Op::CallMethod && !in.operands.empty() && in.imm_u32 == methods.push_idx) {
                        ValueId u = unwrap_d(in.operands[0]);
                        if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 == s) {
                            has_mut = true;
                        }
                    }
                }
            }
            if (has_mut || ma_count != 1 || single_ma == InvalidValue) {
                continue;
            }
            const Inst &ma = f.inst(single_ma);
            if (ma.operands.empty() || ma.operands.size() > 256) {
                continue;
            }
            std::vector<int64_t> cvals;
            bool all_const = true;
            for (ValueId ev : ma.operands) {
                ValueId u = unwrap_d(ev);
                const Inst &ei = f.inst(u);
                if (ei.op == Op::IConst) {
                    cvals.push_back(ei.imm_int);
                } else if (ei.op == Op::LoadGlobal && global_const_ints.count(ei.imm_u32)) {
                    cvals.push_back(global_const_ints.at(ei.imm_u32));
                } else {
                    all_const = false;
                    break;
                }
            }
            if (!all_const) {
                continue;
            }
            std::string gname = "@aot_carr_" + std::to_string(obj_site_id_++);
            TextBuilder gdef;
            gdef.append(gname).append(" = private unnamed_addr constant [").append(cvals.size()).append(" x i64] [");
            for (size_t i = 0; i < cvals.size(); ++i) {
                if (i) {
                    gdef.append(", ");
                }
                gdef.append("i64 ").append(cvals[i]);
            }
            gdef.append("], align 16");
            module_globals_.push_back(gdef.str());
            const_int_arr_global[s] = {gname, cvals.size()};
        }
        bool has_unboxed_arr = false;
        for (uint32_t s = 0; s < orig_slots; ++s) {
            if (slot_unboxed_arr[s] && !const_int_arr_global.count(s)) {
                has_unboxed_arr = true;
                break;
            }
        }
        auto ua_slot_of = [&](ValueId v) -> int {
            for (int d = 0; d < 8 && v != InvalidValue; ++d) {
                const Inst &di = f.inst(v);
                if (di.op == Op::Dup && di.operands.size() == 1) {
                    v = di.operands[0];
                } else {
                    break;
                }
            }
            if (v == InvalidValue) {
                return -1;
            }
            auto mit = make_array_ua_slot.find(v);
            if (mit != make_array_ua_slot.end()) {
                return static_cast<int>(mit->second);
            }
            const Inst &in = f.inst(v);
            if (in.op == Op::LoadSlot && in.imm_u32 < orig_slots && slot_unboxed_arr[in.imm_u32]) {
                return static_cast<int>(in.imm_u32);
            }
            return -1;
        };
        // identify non-escaping flat 2D fixed-degree int arrays
        struct Flat2DInfo {
            uint32_t adj_slot = UINT32_MAX;
            uint32_t row_slot = UINT32_MAX;
            int64_t degree = 0;
            bool use_i32 = false;
            int64_t elem_nonneg_lt = 0;
            std::vector<uint32_t> view_slots;
        };
        std::vector<Flat2DInfo> flat2d_infos;
        std::unordered_map<uint32_t, size_t> flat2d_adj_map;  // adj_slot -> info idx
        std::unordered_map<uint32_t, size_t> flat2d_row_map;  // row_slot -> info idx
        std::unordered_map<uint32_t, size_t> flat2d_view_map; // view_slot -> info idx
        std::unordered_map<ValueId, size_t> flat2d_ma_adj;    // MakeArray vid -> info idx
        std::unordered_map<ValueId, size_t> flat2d_ma_row;    // MakeArray vid -> info idx
        std::unordered_map<ValueId, uint32_t> flat2d_li_view; // LoadIndex(adj, u) vid -> view_slot
        {
            auto unwrap_dup = [&](ValueId v) -> ValueId {
                for (int d = 0; d < 8 && v != InvalidValue; ++d) {
                    const Inst &di = f.inst(v);
                    if (di.op == Op::Dup && di.operands.size() == 1) {
                        v = di.operands[0];
                    } else {
                        break;
                    }
                }
                return v;
            };
            auto is_slot_load = [&](ValueId v, uint32_t s) -> bool {
                ValueId u = unwrap_dup(v);
                return u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 == s;
            };
            std::unordered_map<ValueId, std::vector<ValueId>> users_of;
            for (const Block &b : f.blocks) {
                for (ValueId p : b.phis) {
                    for (ValueId op : f.inst(p).operands) {
                        if (op != InvalidValue) {
                            users_of[op].push_back(p);
                        }
                    }
                }
                for (ValueId vid : b.insts) {
                    for (ValueId op : f.inst(vid).operands) {
                        if (op != InvalidValue) {
                            users_of[op].push_back(vid);
                        }
                    }
                }
                if (b.terminator != InvalidValue) {
                    for (ValueId op : f.inst(b.terminator).operands) {
                        if (op != InvalidValue) {
                            users_of[op].push_back(b.terminator);
                        }
                    }
                }
            }
            auto slot_ok_base = [&](uint32_t s) -> bool {
                if (s < f.num_params || s >= orig_slots) {
                    return false;
                }
                if (s < f.captured_local_slots.size() && f.captured_local_slots[s] != 0) {
                    return false;
                }
                if (slot_unboxed_arr[s] || flat2d_adj_map.count(s) || flat2d_row_map.count(s) || flat2d_view_map.count(s)) {
                    return false;
                }
                return true;
            };
            // find row degree from the counted push loop
            auto find_row_degree = [&](uint32_t adj_s, uint32_t row_s, ValueId &out_row_ma, int64_t &out_k) -> bool {
                if (!slot_ok_base(row_s) || row_s == adj_s) {
                    return false;
                }
                out_row_ma = InvalidValue;
                BlockId row_ma_blk = InvalidBlock;
                std::vector<std::pair<BlockId, ValueId>> row_pushes;
                std::vector<std::pair<BlockId, ValueId>> adj_pushes;
                for (const Block &b : f.blocks) {
                    for (ValueId p : b.phis) {
                        for (ValueId op : f.inst(p).operands) {
                            if (is_slot_load(op, row_s)) {
                                return false;
                            }
                        }
                    }
                    for (ValueId vid : b.insts) {
                        const Inst &in = f.inst(vid);
                        if ((in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot ||
                             in.op == Op::StrAppendSlot) &&
                            in.imm_u32 == row_s) {
                            return false;
                        }
                        if (in.op == Op::CopySlot && (in.imm_u32 == row_s || static_cast<uint32_t>(in.imm_int) == row_s)) {
                            return false;
                        }
                        if (in.op == Op::StoreSlot && in.imm_u32 == row_s) {
                            ValueId rhs = unwrap_dup(in.operands[0]);
                            const Inst &ri = f.inst(rhs);
                            if (ri.op == Op::MakeArray && ri.operands.empty()) {
                                if (out_row_ma != InvalidValue && out_row_ma != rhs) {
                                    return false;
                                }
                                out_row_ma = rhs;
                                row_ma_blk = b.id;
                                continue;
                            }
                            if (ri.op == Op::LoadSlot && ri.imm_u32 == row_s) {
                                continue;
                            }
                            return false;
                        }
                        if (in.op == Op::Pop || in.op == Op::Dup) {
                            continue;
                        }
                        if (in.op == Op::CallMethod && !in.operands.empty()) {
                            if (is_slot_load(in.operands[0], row_s)) {
                                if (in.imm_u32 == methods.push_idx && in.imm_int == 1 && in.operands.size() == 2 && f.inst(in.operands[1]).type == Ty::Int48 &&
                                    !is_slot_load(in.operands[1], row_s)) {
                                    row_pushes.emplace_back(b.id, vid);
                                    continue;
                                }
                                return false;
                            }
                            for (size_t oi = 1; oi < in.operands.size(); ++oi) {
                                if (is_slot_load(in.operands[oi], row_s)) {
                                    if (oi == 1 && in.operands.size() == 2 && in.imm_u32 == methods.push_idx && in.imm_int == 1 &&
                                        is_slot_load(in.operands[0], adj_s)) {
                                        adj_pushes.emplace_back(b.id, vid);
                                    } else {
                                        return false;
                                    }
                                }
                            }
                            continue;
                        }
                        for (ValueId op : in.operands) {
                            if (is_slot_load(op, row_s)) {
                                return false;
                            }
                        }
                    }
                    if (b.terminator != InvalidValue) {
                        for (ValueId op : f.inst(b.terminator).operands) {
                            if (is_slot_load(op, row_s)) {
                                return false;
                            }
                        }
                    }
                }
                if (out_row_ma == InvalidValue || row_pushes.empty() || adj_pushes.size() != 1) {
                    return false;
                }
                auto uit = users_of.find(out_row_ma);
                if (uit != users_of.end()) {
                    for (ValueId uid : uit->second) {
                        const Inst &uin = f.inst(uid);
                        if (uin.op == Op::Pop || (uin.op == Op::StoreSlot && uin.imm_u32 == row_s)) {
                            continue;
                        }
                        return false;
                    }
                }
                // validate the counted loop that fills each row
                if (row_pushes.size() == 1) {
                    const BlockId body_id = row_pushes[0].first;
                    const BlockId exit_id = adj_pushes[0].first;
                    const Block &pre = f.blocks[row_ma_blk];
                    if (pre.succs.size() != 1) {
                        return false;
                    }
                    const BlockId hdr_id = pre.succs[0];
                    const Block &hdr = f.blocks[hdr_id];
                    if (hdr.succs.size() != 2 || hdr.succs[0] != body_id || hdr.succs[1] != exit_id) {
                        return false;
                    }
                    if (hdr.terminator == InvalidValue) {
                        return false;
                    }
                    const Inst &tm = f.inst(hdr.terminator);
                    if (tm.op != Op::Branch || tm.operands.size() != 1) {
                        return false;
                    }
                    const Inst &cmp = f.inst(tm.operands[0]);
                    if (cmp.op != Op::ICmpLt || cmp.operands.size() != 2) {
                        return false;
                    }
                    const Inst &cl = f.inst(cmp.operands[0]);
                    const Inst &cr = f.inst(cmp.operands[1]);
                    if (cl.op != Op::LoadSlot || cr.op != Op::IConst) {
                        return false;
                    }
                    if (cr.imm_int < 1 || cr.imm_int > 16) {
                        return false;
                    }
                    const uint32_t ctr = cl.imm_u32;
                    if (ctr == adj_s || ctr == row_s) {
                        return false;
                    }
                    const Block &body = f.blocks[body_id];
                    if (body.succs.size() != 1 || body.succs[0] != hdr_id) {
                        return false;
                    }
                    // counter starts at 0 and increments by 1
                    bool init_zero = false;
                    for (ValueId vid : pre.insts) {
                        const Inst &in = f.inst(vid);
                        if (in.op == Op::StoreImmSlot && in.imm_u32 == ctr && in.imm_int == 0) {
                            init_zero = true;
                        }
                    }
                    if (!init_zero) {
                        return false;
                    }
                    int ctr_writes_body = 0;
                    for (const Block &b : f.blocks) {
                        for (ValueId vid : b.insts) {
                            const Inst &in = f.inst(vid);
                            bool writes_ctr =
                                ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot ||
                                  in.op == Op::StoreCSlot || in.op == Op::CopySlot || in.op == Op::StrAppendSlot) &&
                                 in.imm_u32 == ctr);
                            if (!writes_ctr) {
                                continue;
                            }
                            if (b.id == row_ma_blk && in.op == Op::StoreImmSlot && in.imm_int == 0) {
                                continue;
                            }
                            if (b.id == body_id && in.op == Op::StoreSlot) {
                                const Inst &add = f.inst(unwrap_dup(in.operands[0]));
                                if (add.op == Op::IAdd && add.operands.size() == 2 && is_slot_load(add.operands[0], ctr) &&
                                    f.inst(add.operands[1]).op == Op::IConst && f.inst(add.operands[1]).imm_int == 1) {
                                    ctr_writes_body++;
                                    continue;
                                }
                            }
                            return false;
                        }
                    }
                    if (ctr_writes_body != 1) {
                        return false;
                    }
                    out_k = cr.imm_int;
                    return true;
                }
                return false;
            };

            for (uint32_t adj_s = f.num_params; adj_s < orig_slots; ++adj_s) {
                if (!slot_ok_base(adj_s)) {
                    continue;
                }
                ValueId adj_ma = InvalidValue;
                uint32_t row_s = UINT32_MAX;
                std::vector<ValueId> adj_load_idxs;
                std::unordered_set<uint32_t> view_set;
                bool ok = true;
                for (const Block &b : f.blocks) {
                    for (ValueId p : b.phis) {
                        for (ValueId op : f.inst(p).operands) {
                            if (is_slot_load(op, adj_s)) {
                                ok = false;
                                break;
                            }
                        }
                        if (!ok) {
                            break;
                        }
                    }
                    if (!ok) {
                        break;
                    }
                    for (ValueId vid : b.insts) {
                        const Inst &in = f.inst(vid);
                        if ((in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot ||
                             in.op == Op::StrAppendSlot) &&
                            in.imm_u32 == adj_s) {
                            ok = false;
                            break;
                        }
                        if (in.op == Op::CopySlot && (in.imm_u32 == adj_s || static_cast<uint32_t>(in.imm_int) == adj_s)) {
                            ok = false;
                            break;
                        }
                        if (in.op == Op::StoreSlot && in.imm_u32 == adj_s) {
                            ValueId rhs = unwrap_dup(in.operands[0]);
                            const Inst &ri = f.inst(rhs);
                            if (ri.op == Op::MakeArray && ri.operands.empty()) {
                                if (adj_ma != InvalidValue && adj_ma != rhs) {
                                    ok = false;
                                    break;
                                }
                                adj_ma = rhs;
                                continue;
                            }
                            if (ri.op == Op::LoadSlot && ri.imm_u32 == adj_s) {
                                continue;
                            }
                            ok = false;
                            break;
                        }
                        if (in.op == Op::Pop || in.op == Op::Dup) {
                            continue;
                        }
                        if (in.op == Op::CallMethod && !in.operands.empty()) {
                            for (size_t oi = 1; oi < in.operands.size(); ++oi) {
                                if (is_slot_load(in.operands[oi], adj_s)) {
                                    ok = false;
                                    break;
                                }
                            }
                            if (!ok) {
                                break;
                            }
                            if (is_slot_load(in.operands[0], adj_s)) {
                                if (in.imm_u32 == methods.length_method_idx && in.imm_int == 0 && in.operands.size() == 1) {
                                    continue;
                                }
                                if (in.imm_u32 == methods.push_idx && in.imm_int == 1 && in.operands.size() == 2) {
                                    ValueId arg = unwrap_dup(in.operands[1]);
                                    if (f.inst(arg).op != Op::LoadSlot) {
                                        ok = false;
                                        break;
                                    }
                                    uint32_t rs = f.inst(arg).imm_u32;
                                    if (row_s == UINT32_MAX) {
                                        row_s = rs;
                                    } else if (row_s != rs) {
                                        ok = false;
                                        break;
                                    }
                                    continue;
                                }
                                ok = false;
                                break;
                            }
                            continue;
                        }
                        if (in.op == Op::LoadProperty && !in.operands.empty() && is_slot_load(in.operands[0], adj_s)) {
                            if (in.imm_u32 != methods.length_method_idx) {
                                ok = false;
                                break;
                            }
                            continue;
                        }
                        if (in.op == Op::LoadIndex && in.operands.size() >= 2) {
                            if (is_slot_load(in.operands[1], adj_s)) {
                                ok = false;
                                break;
                            }
                            if (is_slot_load(in.operands[0], adj_s)) {
                                adj_load_idxs.push_back(vid);
                                continue;
                            }
                            continue;
                        }
                        for (ValueId op : in.operands) {
                            if (is_slot_load(op, adj_s)) {
                                ok = false;
                                break;
                            }
                        }
                        if (!ok) {
                            break;
                        }
                    }
                    if (!ok) {
                        break;
                    }
                    if (b.terminator != InvalidValue) {
                        for (ValueId op : f.inst(b.terminator).operands) {
                            if (is_slot_load(op, adj_s)) {
                                ok = false;
                                break;
                            }
                        }
                    }
                    if (!ok) {
                        break;
                    }
                }
                if (!ok || adj_ma == InvalidValue || row_s == UINT32_MAX || adj_load_idxs.empty()) {
                    continue;
                }
                auto uit = users_of.find(adj_ma);
                if (uit != users_of.end()) {
                    for (ValueId uid : uit->second) {
                        const Inst &uin = f.inst(uid);
                        if (uin.op == Op::Pop || (uin.op == Op::StoreSlot && uin.imm_u32 == adj_s)) {
                            continue;
                        }
                        ok = false;
                        break;
                    }
                }
                if (!ok) {
                    continue;
                }
                // every row load must flow into the view slot
                std::unordered_map<ValueId, uint32_t> local_li_view;
                for (ValueId lid : adj_load_idxs) {
                    uint32_t vs = UINT32_MAX;
                    auto lit = users_of.find(lid);
                    if (lit == users_of.end()) {
                        ok = false;
                        break;
                    }
                    for (ValueId uid : lit->second) {
                        const Inst &uin = f.inst(uid);
                        if (uin.op == Op::Pop) {
                            continue;
                        }
                        if (uin.op == Op::CallMethod && uin.operands.size() == 1 && uin.operands[0] == lid && uin.imm_u32 == methods.length_method_idx &&
                            uin.imm_int == 0) {
                            continue;
                        }
                        if (uin.op == Op::LoadProperty && uin.operands.size() == 1 && uin.operands[0] == lid && uin.imm_u32 == methods.length_method_idx) {
                            continue;
                        }
                        if (uin.op == Op::StoreSlot && uin.operands.size() == 1 && unwrap_dup(uin.operands[0]) == lid) {
                            if (vs == UINT32_MAX) {
                                vs = uin.imm_u32;
                            } else if (vs != uin.imm_u32) {
                                ok = false;
                                break;
                            }
                            continue;
                        }
                        ok = false;
                        break;
                    }
                    if (!ok || vs == UINT32_MAX || !slot_ok_base(vs) || vs == adj_s || vs == row_s) {
                        ok = false;
                        break;
                    }
                    local_li_view[lid] = vs;
                    view_set.insert(vs);
                }
                if (!ok) {
                    continue;
                }
                ValueId row_ma = InvalidValue;
                int64_t degree = 0;
                if (!find_row_degree(adj_s, row_s, row_ma, degree)) {
                    continue;
                }
                // validate view slots read only length or indexed values
                for (uint32_t vs : view_set) {
                    for (const Block &b : f.blocks) {
                        for (ValueId p : b.phis) {
                            for (ValueId op : f.inst(p).operands) {
                                if (is_slot_load(op, vs)) {
                                    ok = false;
                                    break;
                                }
                            }
                            if (!ok) {
                                break;
                            }
                        }
                        if (!ok) {
                            break;
                        }
                        for (ValueId vid : b.insts) {
                            const Inst &in = f.inst(vid);
                            if ((in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot ||
                                 in.op == Op::StrAppendSlot) &&
                                in.imm_u32 == vs) {
                                ok = false;
                                break;
                            }
                            if (in.op == Op::CopySlot && (in.imm_u32 == vs || static_cast<uint32_t>(in.imm_int) == vs)) {
                                ok = false;
                                break;
                            }
                            if (in.op == Op::StoreSlot && in.imm_u32 == vs) {
                                ValueId rhs = unwrap_dup(in.operands[0]);
                                auto mit = local_li_view.find(rhs);
                                if (mit != local_li_view.end() && mit->second == vs) {
                                    continue;
                                }
                                if (f.inst(rhs).op == Op::LoadSlot && f.inst(rhs).imm_u32 == vs) {
                                    continue;
                                }
                                ok = false;
                                break;
                            }
                            if (in.op == Op::Pop || in.op == Op::Dup) {
                                continue;
                            }
                            if (in.op == Op::CallMethod && !in.operands.empty()) {
                                for (size_t oi = 1; oi < in.operands.size(); ++oi) {
                                    if (is_slot_load(in.operands[oi], vs)) {
                                        ok = false;
                                        break;
                                    }
                                }
                                if (!ok) {
                                    break;
                                }
                                if (is_slot_load(in.operands[0], vs)) {
                                    if (in.imm_u32 == methods.length_method_idx && in.imm_int == 0 && in.operands.size() == 1) {
                                        continue;
                                    }
                                    ok = false;
                                    break;
                                }
                                continue;
                            }
                            if (in.op == Op::LoadProperty && !in.operands.empty() && is_slot_load(in.operands[0], vs)) {
                                if (in.imm_u32 != methods.length_method_idx) {
                                    ok = false;
                                    break;
                                }
                                continue;
                            }
                            if (in.op == Op::LoadIndex && in.operands.size() >= 2) {
                                if (is_slot_load(in.operands[1], vs)) {
                                    ok = false;
                                    break;
                                }
                                continue;
                            }
                            for (ValueId op : in.operands) {
                                if (is_slot_load(op, vs)) {
                                    ok = false;
                                    break;
                                }
                            }
                            if (!ok) {
                                break;
                            }
                        }
                        if (!ok) {
                            break;
                        }
                        if (b.terminator != InvalidValue) {
                            for (ValueId op : f.inst(b.terminator).operands) {
                                if (is_slot_load(op, vs)) {
                                    ok = false;
                                    break;
                                }
                            }
                        }
                        if (!ok) {
                            break;
                        }
                    }
                    if (!ok) {
                        break;
                    }
                }
                if (!ok) {
                    continue;
                }

                const size_t idx = flat2d_infos.size();
                Flat2DInfo info;
                info.adj_slot = adj_s;
                info.row_slot = row_s;
                info.degree = degree;
                info.use_i32 = true;
                int64_t max_nonneg_lt = 0;
                bool all_nonneg_bounded = true;
                auto is_slot_nonneg = [&](uint32_t ns) -> bool {
                    if (ns >= orig_slots) {
                        return false;
                    }
                    bool saw_w = false;
                    for (const Block &nb : f.blocks) {
                        for (ValueId nvid : nb.insts) {
                            const Inst &ni = f.inst(nvid);
                            if ((ni.op == Op::StoreSlot || ni.op == Op::StoreImmSlot || ni.op == Op::CopySlot || ni.op == Op::StoreNSlot ||
                                 ni.op == Op::StoreBImmSlot || ni.op == Op::StoreCSlot) &&
                                ni.imm_u32 == ns) {
                                saw_w = true;
                                if (ni.op == Op::StoreImmSlot && ni.imm_int >= 0) {
                                    continue;
                                }
                                if (ni.op == Op::StoreSlot && ni.operands.size() == 1) {
                                    const Inst &rv = f.inst(unwrap_dup(ni.operands[0]));
                                    if (rv.op == Op::IConst && rv.imm_int >= 0) {
                                        continue;
                                    }
                                    // match an LCG multiply and modulo with safe bounds
                                    if (rv.op == Op::IMod && rv.operands.size() == 2) {
                                        int64_t mv = 0;
                                        const Inst &mi = f.inst(rv.operands[1]);
                                        if (mi.op == Op::IConst) {
                                            mv = mi.imm_int;
                                        } else if (mi.op == Op::LoadGlobal && global_const_ints.count(mi.imm_u32)) {
                                            mv = global_const_ints.at(mi.imm_u32);
                                        }
                                        const Inst &li = f.inst(rv.operands[0]);
                                        if (mv > 0 && mv <= 2147483647LL && li.op == Op::IMul && li.operands.size() == 2 && is_slot_load(li.operands[0], ns) &&
                                            f.inst(li.operands[1]).op == Op::IConst && f.inst(li.operands[1]).imm_int > 0 &&
                                            f.inst(li.operands[1]).imm_int <= 1000000LL) {
                                            continue;
                                        }
                                    }
                                }
                                return false;
                            }
                        }
                    }
                    return saw_w;
                };
                for (const Block &b : f.blocks) {
                    for (ValueId vid : b.insts) {
                        const Inst &in = f.inst(vid);
                        if (in.op == Op::CallMethod && in.imm_u32 == methods.push_idx && in.imm_int == 1 && in.operands.size() == 2 &&
                            is_slot_load(in.operands[0], row_s)) {
                            const Inst &val_i = f.inst(unwrap_dup(in.operands[1]));
                            const bool ok_i32 = (val_i.op == Op::IConst && val_i.imm_int >= -2147483647LL && val_i.imm_int <= 2147483647LL) ||
                                                (val_i.op == Op::IMod && val_i.operands.size() == 2 && f.inst(val_i.operands[1]).op == Op::IConst &&
                                                 f.inst(val_i.operands[1]).imm_int >= 1 && f.inst(val_i.operands[1]).imm_int <= 2147483647LL);
                            if (!ok_i32) {
                                info.use_i32 = false;
                            }
                            if (val_i.op == Op::IConst && val_i.imm_int >= 0 && val_i.imm_int < 2147483647LL) {
                                max_nonneg_lt = std::max(max_nonneg_lt, val_i.imm_int + 1);
                            } else if (val_i.op == Op::IMod && val_i.operands.size() == 2 && f.inst(val_i.operands[1]).op == Op::IConst &&
                                       f.inst(val_i.operands[1]).imm_int >= 1 && f.inst(val_i.operands[1]).imm_int <= 2147483647LL &&
                                       f.inst(unwrap_dup(val_i.operands[0])).op == Op::LoadSlot &&
                                       is_slot_nonneg(f.inst(unwrap_dup(val_i.operands[0])).imm_u32)) {
                                max_nonneg_lt = std::max(max_nonneg_lt, f.inst(val_i.operands[1]).imm_int);
                            } else {
                                all_nonneg_bounded = false;
                            }
                        }
                    }
                }
                if (all_nonneg_bounded && max_nonneg_lt > 0) {
                    info.elem_nonneg_lt = max_nonneg_lt;
                }
                info.view_slots.assign(view_set.begin(), view_set.end());
                flat2d_infos.push_back(std::move(info));
                flat2d_adj_map[adj_s] = idx;
                flat2d_row_map[row_s] = idx;
                flat2d_ma_adj[adj_ma] = idx;
                flat2d_ma_row[row_ma] = idx;
                gc_root_slot[adj_ma] = UINT32_MAX;
                gc_root_slot[row_ma] = UINT32_MAX;
                slot_in_alloca[adj_s] = false;
                slot_wt_alloca[adj_s] = false;
                slot_in_alloca[row_s] = false;
                slot_wt_alloca[row_s] = false;
                for (uint32_t vs : view_set) {
                    flat2d_view_map[vs] = idx;
                    slot_in_alloca[vs] = false;
                    slot_wt_alloca[vs] = false;
                }
                for (const auto &kv : local_li_view) {
                    flat2d_li_view[kv.first] = kv.second;
                }
            }
        }
        // compact unboxed int arrays to i32 when all writes fit in i32
        std::vector<int64_t> ua_filled_min_len(orig_slots, 0);
        std::vector<int64_t> slot_from_f2d_lt(orig_slots, 0);
        {
            // detect unboxed arrays filled by a counted push loop
            for (const Block &hb : f.blocks) {
                if (hb.terminator == InvalidValue) {
                    continue;
                }
                const Inst &tm = f.inst(hb.terminator);
                if (tm.op != Op::Branch || tm.operands.empty()) {
                    continue;
                }
                const Inst &cmp = f.inst(tm.operands[0]);
                if (cmp.op != Op::ICmpLt || cmp.operands.size() != 2) {
                    continue;
                }
                const Inst &cl = f.inst(cmp.operands[0]);
                const Inst &cr = f.inst(cmp.operands[1]);
                if (cl.op != Op::LoadSlot || cr.op != Op::IConst || cr.imm_int <= 0 || cr.imm_int > 100000000LL) {
                    continue;
                }
                const uint32_t cs = cl.imm_u32;
                const int64_t N = cr.imm_int;
                const BlockId body_id = tm.target0;
                if (body_id < 0 || static_cast<size_t>(body_id) >= f.blocks.size()) {
                    continue;
                }
                const Block &body = f.blocks[body_id];
                bool init_zero = false;
                bool inc_one = false;
                for (const Block &pb : f.blocks) {
                    if (pb.id == body_id || pb.id == hb.id) {
                        continue;
                    }
                    for (ValueId pvid : pb.insts) {
                        const Inst &pi = f.inst(pvid);
                        if (pi.op == Op::StoreImmSlot && pi.imm_u32 == cs && pi.imm_int == 0) {
                            init_zero = true;
                        }
                    }
                }
                for (ValueId bvid : body.insts) {
                    const Inst &bi = f.inst(bvid);
                    if (bi.op == Op::StoreSlot && bi.imm_u32 == cs && bi.operands.size() == 1) {
                        const Inst &rhs = f.inst(bi.operands[0]);
                        if (rhs.op == Op::IAdd && rhs.operands.size() == 2 && f.inst(rhs.operands[1]).op == Op::IConst &&
                            f.inst(rhs.operands[1]).imm_int == 1) {
                            inc_one = true;
                        }
                    }
                }
                if (!init_zero || !inc_one) {
                    continue;
                }
                for (ValueId bvid : body.insts) {
                    const Inst &bi = f.inst(bvid);
                    if (bi.op == Op::CallMethod && bi.imm_u32 == methods.push_idx && bi.imm_int == 1 && bi.operands.size() == 2 &&
                        f.inst(bi.operands[0]).op == Op::LoadSlot) {
                        const uint32_t arr_s = f.inst(bi.operands[0]).imm_u32;
                        if (arr_s < orig_slots && slot_unboxed_arr[arr_s] && !slot_ua_is_boxed[arr_s]) {
                            // require a single MakeArray and no later reallocation
                            int ma_cnt = 0;
                            for (const Block &ab : f.blocks) {
                                for (ValueId avid : ab.insts) {
                                    const Inst &ai = f.inst(avid);
                                    if (ai.op == Op::MakeArray && make_array_ua_slot.count(avid) && make_array_ua_slot[avid] == arr_s) {
                                        ma_cnt++;
                                    }
                                }
                            }
                            if (ma_cnt == 1 && N > ua_filled_min_len[arr_s]) {
                                ua_filled_min_len[arr_s] = N;
                            }
                        }
                    }
                }
            }
            // track slots assigned only from flat2d views with known non-negative bounds
            for (uint32_t s = 0; s < orig_slots; ++s) {
                int64_t bound = 0;
                bool ok = true;
                for (const Block &b : f.blocks) {
                    for (ValueId vid : b.insts) {
                        const Inst &in = f.inst(vid);
                        const bool w =
                            ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot ||
                              in.op == Op::StoreCSlot || in.op == Op::CopySlot || in.op == Op::StrAppendSlot) &&
                             in.imm_u32 == s);
                        if (!w) {
                            continue;
                        }
                        if (in.op == Op::StoreSlot && in.operands.size() == 1) {
                            const Inst &rhs = f.inst(in.operands[0]);
                            if (rhs.op == Op::LoadIndex && rhs.operands.size() == 2 && f.inst(rhs.operands[0]).op == Op::LoadSlot &&
                                flat2d_view_map.count(f.inst(rhs.operands[0]).imm_u32)) {
                                const auto &fi = flat2d_infos[flat2d_view_map[f.inst(rhs.operands[0]).imm_u32]];
                                if (fi.elem_nonneg_lt > 0) {
                                    bound = std::max(bound, fi.elem_nonneg_lt);
                                    continue;
                                }
                            }
                        }
                        ok = false;
                        break;
                    }
                    if (!ok) {
                        break;
                    }
                }
                if (ok && bound > 0) {
                    slot_from_f2d_lt[s] = bound;
                }
            }
        }
        std::vector<bool> slot_nonneg(orig_slots, false);
        for (uint32_t s = 0; s < orig_slots; ++s) {
            if (s < f.num_params) {
                continue;
            }
            bool has_write = false;
            bool ok = true;
            for (const Block &b : f.blocks) {
                for (ValueId vid : b.insts) {
                    const Inst &in = f.inst(vid);
                    const bool w =
                        ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot ||
                          in.op == Op::StoreCSlot || in.op == Op::CopySlot || in.op == Op::StrAppendSlot) &&
                         in.imm_u32 == s);
                    if (!w) {
                        continue;
                    }
                    has_write = true;
                    if (in.op == Op::StoreImmSlot && in.imm_int >= 0) {
                        continue;
                    }
                    if (in.op == Op::StoreSlot && in.operands.size() == 1) {
                        const Inst &rhs = f.inst(in.operands[0]);
                        if (rhs.op == Op::IConst && rhs.imm_int >= 0) {
                            continue;
                        }
                        if (rhs.op == Op::IAdd && rhs.operands.size() == 2 && f.inst(rhs.operands[0]).op == Op::LoadSlot &&
                            f.inst(rhs.operands[0]).imm_u32 == s && f.inst(rhs.operands[1]).op == Op::IConst && f.inst(rhs.operands[1]).imm_int >= 0) {
                            continue;
                        }
                    }
                    ok = false;
                    break;
                }
                if (!ok) {
                    break;
                }
            }
            if (ok && has_write) {
                slot_nonneg[s] = true;
            }
        }
        {
            std::vector<bool> slot_fits_i32(orig_slots, false);
            for (const Block &hb : f.blocks) {
                if (hb.terminator == InvalidValue) {
                    continue;
                }
                const Inst &tm = f.inst(hb.terminator);
                if (tm.op != Op::Branch || tm.operands.empty()) {
                    continue;
                }
                const Inst &cmp = f.inst(tm.operands[0]);
                if ((cmp.op != Op::ICmpLt && cmp.op != Op::ICmpLe) || cmp.operands.size() != 2) {
                    continue;
                }
                const Inst &cl = f.inst(cmp.operands[0]);
                const Inst &cr = f.inst(cmp.operands[1]);
                if (cl.op != Op::LoadSlot || cr.op != Op::IConst || cr.imm_int < 0 || cr.imm_int > 1000000000LL) {
                    continue;
                }
                const uint32_t cs = cl.imm_u32;
                if (cs >= orig_slots) {
                    continue;
                }
                bool ok = true;
                for (const Block &b : f.blocks) {
                    for (ValueId vid : b.insts) {
                        const Inst &in = f.inst(vid);
                        const bool w =
                            ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot ||
                              in.op == Op::StoreCSlot || in.op == Op::CopySlot || in.op == Op::StrAppendSlot) &&
                             in.imm_u32 == cs);
                        if (!w) {
                            continue;
                        }
                        if (in.op == Op::StoreImmSlot && in.imm_int >= 0 && in.imm_int <= cr.imm_int) {
                            continue;
                        }
                        if (b.id != hb.id && in.op == Op::StoreSlot && in.operands.size() == 1) {
                            const Inst &rhs = f.inst(in.operands[0]);
                            const Inst *addp = (rhs.op == Op::Dup && !rhs.operands.empty()) ? &f.inst(rhs.operands[0]) : &rhs;
                            if (addp->op == Op::IAdd && addp->operands.size() == 2) {
                                const Inst &a0 = f.inst(addp->operands[0]);
                                const Inst &a1 = f.inst(addp->operands[1]);
                                const bool is_iv = (a0.op == Op::LoadSlot && a0.imm_u32 == cs) ||
                                                   (a0.op == Op::Dup && !a0.operands.empty() && f.inst(a0.operands[0]).op == Op::LoadSlot &&
                                                    f.inst(a0.operands[0]).imm_u32 == cs);
                                if (is_iv && a1.op == Op::IConst && a1.imm_int == 1) {
                                    continue;
                                }
                            }
                        }
                        ok = false;
                        break;
                    }
                    if (!ok) {
                        break;
                    }
                }
                if (ok) {
                    slot_fits_i32[cs] = true;
                }
            }
            auto val_fits_i32 = [&](ValueId v, int depth) -> bool {
                if (v == InvalidValue || depth > 4) {
                    return false;
                }
                const Inst &vi = f.inst(v);
                if (vi.op == Op::Dup && !vi.operands.empty()) {
                    const Inst &inner = f.inst(vi.operands[0]);
                    if (inner.op == Op::IConst) {
                        return inner.imm_int >= -2147483647LL && inner.imm_int <= 2147483647LL;
                    }
                    if (inner.op == Op::IMod && inner.operands.size() == 2) {
                        const Inst &m = f.inst(inner.operands[1]);
                        if (m.op == Op::IConst && m.imm_int >= 1 && m.imm_int <= 2147483647LL) {
                            return true;
                        }
                    }
                }
                if (vi.op == Op::IConst) {
                    return vi.imm_int >= -2147483647LL && vi.imm_int <= 2147483647LL;
                }
                if (vi.op == Op::IMod && vi.operands.size() == 2) {
                    const Inst &m = f.inst(vi.operands[1]);
                    if (m.op == Op::IConst && m.imm_int >= 1 && m.imm_int <= 2147483647LL) {
                        return true;
                    }
                    if (m.op == Op::LoadGlobal) {
                        auto git = global_const_ints.find(m.imm_u32);
                        if (git != global_const_ints.end() && git->second >= 1 && git->second <= 2147483647LL) {
                            return true;
                        }
                    }
                }
                if (vi.op == Op::LoadIndex && vi.operands.size() >= 1) {
                    const Inst &obj = f.inst(vi.operands[0]);
                    if (obj.op == Op::LoadSlot && obj.imm_u32 < orig_slots && slot_ua_is_i32[obj.imm_u32]) {
                        return true;
                    }
                    if (obj.op == Op::LoadSlot && flat2d_view_map.count(obj.imm_u32) && flat2d_infos[flat2d_view_map[obj.imm_u32]].use_i32) {
                        return true;
                    }
                }
                if (vi.op == Op::LoadSlot && vi.imm_u32 < orig_slots && slot_fits_i32[vi.imm_u32]) {
                    return true;
                }
                return false;
            };
            // propagate i32 bounds for local scalar slots
            for (bool chg = true; chg;) {
                chg = false;
                for (uint32_t s = 0; s < orig_slots; ++s) {
                    if (slot_fits_i32[s]) {
                        continue;
                    }
                    int wcount = 0;
                    bool ok = true;
                    for (const Block &b : f.blocks) {
                        for (ValueId vid : b.insts) {
                            const Inst &in = f.inst(vid);
                            const bool w =
                                ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot ||
                                  in.op == Op::StoreCSlot || in.op == Op::CopySlot || in.op == Op::StrAppendSlot) &&
                                 in.imm_u32 == s);
                            if (!w) {
                                continue;
                            }
                            wcount++;
                            if (in.op == Op::StoreSlot && in.operands.size() == 1 && val_fits_i32(in.operands[0], 0)) {
                                continue;
                            }
                            if (in.op == Op::StoreImmSlot && in.imm_int >= -2147483647LL && in.imm_int <= 2147483647LL) {
                                continue;
                            }
                            ok = false;
                            break;
                        }
                        if (!ok) {
                            break;
                        }
                    }
                    if (ok && wcount > 0) {
                        slot_fits_i32[s] = true;
                        chg = true;
                    }
                }
            }
            for (uint32_t s = 0; s < orig_slots; ++s) {
                if (slot_unboxed_arr[s] && !slot_ua_is_boxed[s] && !const_int_arr_global.count(s)) {
                    slot_ua_is_i32[s] = true;
                }
            }
            for (bool chg = true; chg;) {
                chg = false;
                for (uint32_t s = 0; s < orig_slots; ++s) {
                    if (!slot_ua_is_i32[s]) {
                        continue;
                    }
                    bool ok = true;
                    for (const Block &b : f.blocks) {
                        for (ValueId vid : b.insts) {
                            const Inst &in = f.inst(vid);
                            if (in.op == Op::MakeArray && make_array_ua_slot.count(vid) && make_array_ua_slot[vid] == s) {
                                for (ValueId ev : in.operands) {
                                    if (!val_fits_i32(ev, 0)) {
                                        ok = false;
                                        break;
                                    }
                                }
                            } else if (in.op == Op::CallMethod && in.imm_u32 == methods.push_idx && in.imm_int == 1 && in.operands.size() == 2 &&
                                       f.inst(in.operands[0]).op == Op::LoadSlot && f.inst(in.operands[0]).imm_u32 == s) {
                                if (!val_fits_i32(in.operands[1], 0)) {
                                    ok = false;
                                }
                            } else if (in.op == Op::StoreIndex && in.operands.size() == 3 && f.inst(in.operands[0]).op == Op::LoadSlot &&
                                       f.inst(in.operands[0]).imm_u32 == s) {
                                if (!val_fits_i32(in.operands[2], 0)) {
                                    ok = false;
                                }
                            }
                            if (!ok) {
                                break;
                            }
                        }
                        if (!ok) {
                            break;
                        }
                    }
                    if (!ok) {
                        slot_ua_is_i32[s] = false;
                        chg = true;
                    }
                }
            }
        }
        auto emit_ua_cleanup = [&]() {
            if (has_unboxed_arr) {
                for (uint32_t s = 0; s < orig_slots; ++s) {
                    if (!slot_unboxed_arr[s] || const_int_arr_global.count(s)) {
                        continue;
                    }
                    std::string p = tmp("uafp");
                    line("  " + p + " = load ptr, ptr %uap_" + std::to_string(s));
                    line("  call void @aot_ua_free(ptr " + p + ", ptr %uas_" + std::to_string(s) + ")");
                }
            }
            for (const auto &fi : flat2d_infos) {
                std::string p = tmp("f2fp");
                line("  " + p + " = load ptr, ptr %f2p_" + std::to_string(fi.adj_slot));
                line("  call void @free(ptr " + p + ")");
            }
        };

        // find non-escaping local StrConcatN string slots
        std::vector<bool> slot_stack_str(orig_slots, false);
        std::unordered_map<ValueId, uint32_t> strconcat_stack_slot;
        std::vector<bool> slot_stack_split(orig_slots, false);
        std::unordered_map<ValueId, uint32_t> split_stack_slot; // CallMethod(split) vid -> split slot
        std::vector<bool> slot_str_slice(orig_slots, false);
        std::unordered_map<ValueId, uint32_t> loadidx_slice_slot; // LoadIndex vid -> slice slot
        {
            auto unwrap_dup = [&](ValueId v) -> ValueId {
                for (int d = 0; d < 8 && v != InvalidValue; ++d) {
                    const Inst &di = f.inst(v);
                    if (di.op == Op::Dup && di.operands.size() == 1) {
                        v = di.operands[0];
                    } else {
                        break;
                    }
                }
                return v;
            };
            auto is_const_str_len = [&](ValueId v, size_t min_l, size_t max_l) -> bool {
                const Inst &ci = f.inst(v);
                if (ci.op != Op::LoadConst || ci.imm_u32 >= fm.constants.size() || fm.constants[ci.imm_u32].type != Constant::Type::STRING) {
                    return false;
                }
                uint32_t sidx = fm.constants[ci.imm_u32].string_idx;
                return sidx < chunk.strings.size() && chunk.strings[sidx].size() >= min_l && chunk.strings[sidx].size() <= max_l;
            };
            // find candidate split and slice slots
            std::vector<std::vector<ValueId>> split_defs(orig_slots);
            std::vector<bool> split_bad(orig_slots, false);
            std::vector<std::vector<ValueId>> slice_defs(orig_slots);
            std::vector<bool> slice_bad(orig_slots, false);
            for (uint32_t s = 0; s < orig_slots; ++s) {
                bool base_bad =
                    (s < f.num_params || (s < f.captured_local_slots.size() && f.captured_local_slots[s] != 0) || slot_unboxed_arr[s] || slot_in_alloca[s]);
                split_bad[s] = base_bad;
                slice_bad[s] = base_bad;
            }
            // record split call and index users
            std::unordered_map<ValueId, std::vector<ValueId>> val_users;
            for (const Block &b : f.blocks) {
                auto rec = [&](ValueId uid) {
                    const Inst &uin = f.inst(uid);
                    for (ValueId op : uin.operands) {
                        if (op != InvalidValue) {
                            val_users[op].push_back(uid);
                        }
                    }
                };
                for (ValueId p : b.phis) {
                    rec(p);
                }
                for (ValueId vid : b.insts) {
                    rec(vid);
                }
                if (b.terminator != InvalidValue) {
                    rec(b.terminator);
                }
            }
            for (const Block &b : f.blocks) {
                for (ValueId p : b.phis) {
                    for (ValueId op : f.inst(p).operands) {
                        ValueId u = unwrap_dup(op);
                        if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 < orig_slots) {
                            split_bad[f.inst(u).imm_u32] = true;
                            slice_bad[f.inst(u).imm_u32] = true;
                        }
                    }
                }
                for (ValueId vid : b.insts) {
                    const Inst &in = f.inst(vid);
                    if ((in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot ||
                         in.op == Op::StrAppendSlot) &&
                        in.imm_u32 < orig_slots) {
                        split_bad[in.imm_u32] = true;
                        slice_bad[in.imm_u32] = true;
                    } else if (in.op == Op::CopySlot) {
                        if (in.imm_u32 < orig_slots) {
                            split_bad[in.imm_u32] = true;
                            slice_bad[in.imm_u32] = true;
                        }
                        if (static_cast<uint32_t>(in.imm_int) < orig_slots) {
                            split_bad[static_cast<uint32_t>(in.imm_int)] = true;
                            slice_bad[static_cast<uint32_t>(in.imm_int)] = true;
                        }
                    } else if (in.op == Op::StoreSlot && in.imm_u32 < orig_slots) {
                        ValueId rhs = unwrap_dup(in.operands[0]);
                        const Inst &ri = f.inst(rhs);
                        if (ri.op == Op::CallMethod && ri.imm_u32 == methods.split_idx && ri.imm_int == 1 && ri.operands.size() == 2 &&
                            is_const_str_len(ri.operands[1], 1, 1)) {
                            split_defs[in.imm_u32].push_back(rhs);
                        } else if (!(ri.op == Op::LoadSlot && ri.imm_u32 == in.imm_u32)) {
                            split_bad[in.imm_u32] = true;
                        }
                        if (ri.op == Op::LoadIndex && ri.operands.size() == 2) {
                            slice_defs[in.imm_u32].push_back(rhs);
                        } else if (!(ri.op == Op::LoadSlot && ri.imm_u32 == in.imm_u32)) {
                            slice_bad[in.imm_u32] = true;
                        }
                    } else if (in.op == Op::Pop || in.op == Op::Dup) {
                        // benign
                    } else if (in.op == Op::LoadIndex && in.operands.size() == 2) {
                        ValueId u0 = unwrap_dup(in.operands[0]);
                        if (u0 != InvalidValue && f.inst(u0).op == Op::LoadSlot && f.inst(u0).imm_u32 < orig_slots) {
                            slice_bad[f.inst(u0).imm_u32] = true;
                        }
                        ValueId u1 = unwrap_dup(in.operands[1]);
                        if (u1 != InvalidValue && f.inst(u1).op == Op::LoadSlot && f.inst(u1).imm_u32 < orig_slots) {
                            split_bad[f.inst(u1).imm_u32] = true;
                            slice_bad[f.inst(u1).imm_u32] = true;
                        }
                    } else if (in.op == Op::CallMethod && !in.operands.empty()) {
                        const bool ok_split_m = (in.imm_u32 == methods.length_method_idx && in.imm_int == 0 && in.operands.size() == 1);
                        const bool ok_slice_m =
                            (in.imm_u32 == methods.length_method_idx && in.imm_int == 0 && in.operands.size() == 1) ||
                            (in.imm_u32 == methods.starts_with_idx && in.imm_int == 1 && in.operands.size() == 2 && is_const_str_len(in.operands[1], 1, 8));
                        for (size_t oi = 0; oi < in.operands.size(); ++oi) {
                            ValueId u = unwrap_dup(in.operands[oi]);
                            if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 < orig_slots) {
                                if (!(oi == 0 && ok_split_m)) {
                                    split_bad[f.inst(u).imm_u32] = true;
                                }
                                if (!(oi == 0 && ok_slice_m)) {
                                    slice_bad[f.inst(u).imm_u32] = true;
                                }
                            }
                        }
                    } else if (in.op == Op::SubstrToNumber && in.operands.size() == 2) {
                        ValueId u0 = unwrap_dup(in.operands[0]);
                        if (u0 != InvalidValue && f.inst(u0).op == Op::LoadSlot && f.inst(u0).imm_u32 < orig_slots) {
                            split_bad[f.inst(u0).imm_u32] = true;
                        }
                        ValueId u1 = unwrap_dup(in.operands[1]);
                        if (u1 != InvalidValue && f.inst(u1).op == Op::LoadSlot && f.inst(u1).imm_u32 < orig_slots) {
                            split_bad[f.inst(u1).imm_u32] = true;
                            slice_bad[f.inst(u1).imm_u32] = true;
                        }
                    } else {
                        for (ValueId op : in.operands) {
                            ValueId u = unwrap_dup(op);
                            if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 < orig_slots) {
                                split_bad[f.inst(u).imm_u32] = true;
                                slice_bad[f.inst(u).imm_u32] = true;
                            }
                        }
                    }
                }
                if (b.terminator != InvalidValue) {
                    for (ValueId op : f.inst(b.terminator).operands) {
                        ValueId u = unwrap_dup(op);
                        if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 < orig_slots) {
                            split_bad[f.inst(u).imm_u32] = true;
                            slice_bad[f.inst(u).imm_u32] = true;
                        }
                    }
                }
            }
            // validate slice slots
            std::unordered_map<ValueId, uint32_t> cand_loadidx_to_slice;
            std::unordered_set<uint32_t> valid_slice_slots;
            for (uint32_t kv = 0; kv < orig_slots; ++kv) {
                if (slice_bad[kv] || slice_defs[kv].empty()) {
                    continue;
                }
                bool ok = true;
                for (ValueId lv : slice_defs[kv]) {
                    auto uit = val_users.find(lv);
                    if (uit != val_users.end()) {
                        for (ValueId uid : uit->second) {
                            const Inst &uin = f.inst(uid);
                            if (uin.op == Op::Pop) {
                                continue;
                            }
                            if (uin.op == Op::StoreSlot && uin.imm_u32 == kv) {
                                continue;
                            }
                            if (uin.op == Op::CallMethod && !uin.operands.empty() && uin.operands[0] == lv &&
                                ((uin.imm_u32 == methods.length_method_idx && uin.imm_int == 0) ||
                                 (uin.imm_u32 == methods.starts_with_idx && uin.imm_int == 1 && is_const_str_len(uin.operands[1], 1, 8)))) {
                                continue;
                            }
                            if (uin.op == Op::SubstrToNumber && uin.operands.size() == 2 && uin.operands[0] == lv) {
                                continue;
                            }
                            ok = false;
                            break;
                        }
                    }
                    if (!ok) {
                        break;
                    }
                }
                if (ok) {
                    valid_slice_slots.insert(kv);
                    for (ValueId lv : slice_defs[kv]) {
                        cand_loadidx_to_slice[lv] = kv;
                    }
                }
            }
            // validate split slots
            std::unordered_map<ValueId, uint32_t> cand_split_to_slot;
            std::unordered_map<uint32_t, uint32_t> split_slot_src_str;
            for (uint32_t p = 0; p < orig_slots; ++p) {
                if (split_bad[p] || split_defs[p].size() != 1) {
                    continue;
                }
                ValueId sv = split_defs[p][0];
                ValueId src_u = unwrap_dup(f.inst(sv).operands[0]);
                if (src_u == InvalidValue || f.inst(src_u).op != Op::LoadSlot || f.inst(src_u).imm_u32 >= orig_slots) {
                    continue;
                }
                uint32_t src_s = f.inst(src_u).imm_u32;
                bool ok = true;
                auto uit = val_users.find(sv);
                if (uit != val_users.end()) {
                    for (ValueId uid : uit->second) {
                        const Inst &uin = f.inst(uid);
                        if (uin.op == Op::Pop) {
                            continue;
                        }
                        if (uin.op == Op::StoreSlot && uin.imm_u32 == p) {
                            continue;
                        }
                        if (uin.op == Op::CallMethod && !uin.operands.empty() && uin.operands[0] == sv && uin.imm_u32 == methods.length_method_idx &&
                            uin.imm_int == 0) {
                            continue;
                        }
                        ok = false;
                        break;
                    }
                }
                if (!ok) {
                    continue;
                }
                // Every LoadIndex(p, idx) must be in cand_loadidx_to_slice.
                for (const Block &b : f.blocks) {
                    for (ValueId vid : b.insts) {
                        const Inst &in = f.inst(vid);
                        if (in.op == Op::LoadIndex && in.operands.size() == 2) {
                            ValueId r = unwrap_dup(in.operands[0]);
                            if (r != InvalidValue && f.inst(r).op == Op::LoadSlot && f.inst(r).imm_u32 == p) {
                                if (!cand_loadidx_to_slice.count(vid)) {
                                    ok = false;
                                    break;
                                }
                            }
                        }
                    }
                    if (!ok) {
                        break;
                    }
                }
                if (ok) {
                    cand_split_to_slot[sv] = p;
                    split_slot_src_str[p] = src_s;
                }
            }

            std::vector<std::vector<ValueId>> slot_scns(orig_slots);
            std::vector<bool> slot_bad(orig_slots, false);
            for (uint32_t s = 0; s < orig_slots; ++s) {
                if (s < f.num_params || (s < f.captured_local_slots.size() && f.captured_local_slots[s] != 0) || slot_unboxed_arr[s] || slot_in_alloca[s]) {
                    slot_bad[s] = true;
                }
            }
            for (const Block &b : f.blocks) {
                for (ValueId p : b.phis) {
                    for (ValueId op : f.inst(p).operands) {
                        ValueId u = unwrap_dup(op);
                        if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 < orig_slots) {
                            slot_bad[f.inst(u).imm_u32] = true;
                        }
                    }
                }
                for (ValueId vid : b.insts) {
                    const Inst &in = f.inst(vid);
                    if ((in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot ||
                         in.op == Op::StrAppendSlot) &&
                        in.imm_u32 < orig_slots) {
                        slot_bad[in.imm_u32] = true;
                    } else if (in.op == Op::CopySlot) {
                        if (in.imm_u32 < orig_slots) {
                            slot_bad[in.imm_u32] = true;
                        }
                        if (static_cast<uint32_t>(in.imm_int) < orig_slots) {
                            slot_bad[static_cast<uint32_t>(in.imm_int)] = true;
                        }
                    } else if (in.op == Op::StoreSlot && in.imm_u32 < orig_slots) {
                        ValueId rhs = unwrap_dup(in.operands[0]);
                        if (rhs != InvalidValue && f.inst(rhs).op == Op::StrConcatN && f.inst(rhs).operands.size() <= 16) {
                            slot_scns[in.imm_u32].push_back(rhs);
                        } else if (!(rhs != InvalidValue && f.inst(rhs).op == Op::LoadSlot && f.inst(rhs).imm_u32 == in.imm_u32)) {
                            slot_bad[in.imm_u32] = true;
                        }
                    } else if (in.op == Op::Pop || in.op == Op::Dup) {
                        // benign
                    } else if (in.op == Op::CallMethod && !in.operands.empty()) {
                        const bool ok_m =
                            (in.imm_u32 == methods.length_method_idx && in.imm_int == 0 && in.operands.size() == 1) ||
                            (in.imm_u32 == methods.char_code_at_idx && in.imm_int == 1 && in.operands.size() == 2) ||
                            (in.imm_u32 == methods.starts_with_idx && in.imm_int == 1 && in.operands.size() == 2 && is_const_str_len(in.operands[1], 1, 8)) ||
                            (cand_split_to_slot.count(vid) != 0);
                        for (size_t oi = 0; oi < in.operands.size(); ++oi) {
                            if (oi == 0 && ok_m) {
                                continue;
                            }
                            ValueId u = unwrap_dup(in.operands[oi]);
                            if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 < orig_slots) {
                                slot_bad[f.inst(u).imm_u32] = true;
                            }
                        }
                    } else if (in.op == Op::LoadProperty && !in.operands.empty()) {
                        const bool ok_p = (in.imm_u32 == methods.length_method_idx && in.operands.size() == 1);
                        if (!ok_p) {
                            ValueId u = unwrap_dup(in.operands[0]);
                            if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 < orig_slots) {
                                slot_bad[f.inst(u).imm_u32] = true;
                            }
                        }
                    } else {
                        for (ValueId op : in.operands) {
                            ValueId u = unwrap_dup(op);
                            if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 < orig_slots) {
                                slot_bad[f.inst(u).imm_u32] = true;
                            }
                        }
                    }
                }
                if (b.terminator != InvalidValue) {
                    for (ValueId op : f.inst(b.terminator).operands) {
                        ValueId u = unwrap_dup(op);
                        if (u != InvalidValue && f.inst(u).op == Op::LoadSlot && f.inst(u).imm_u32 < orig_slots) {
                            slot_bad[f.inst(u).imm_u32] = true;
                        }
                    }
                }
            }
            for (uint32_t s = 0; s < orig_slots; ++s) {
                if (slot_bad[s] || slot_scns[s].empty()) {
                    continue;
                }
                bool ok = true;
                for (ValueId sv : slot_scns[s]) {
                    if (strconcat_stack_slot.count(sv)) {
                        ok = false;
                        break;
                    }
                    auto uit = val_users.find(sv);
                    if (uit != val_users.end()) {
                        for (ValueId uid : uit->second) {
                            const Inst &uin = f.inst(uid);
                            if (uin.op == Op::Pop) {
                                continue;
                            }
                            if (uin.op == Op::StoreSlot && uin.imm_u32 == s) {
                                continue;
                            }
                            if (uin.op == Op::CallMethod && !uin.operands.empty() && uin.operands[0] == sv &&
                                ((uin.imm_u32 == methods.length_method_idx && uin.imm_int == 0) ||
                                 (uin.imm_u32 == methods.char_code_at_idx && uin.imm_int == 1) ||
                                 (uin.imm_u32 == methods.starts_with_idx && uin.imm_int == 1 && is_const_str_len(uin.operands[1], 1, 8)) ||
                                 cand_split_to_slot.count(uid) != 0)) {
                                continue;
                            }
                            if (uin.op == Op::LoadProperty && !uin.operands.empty() && uin.operands[0] == sv && uin.imm_u32 == methods.length_method_idx) {
                                continue;
                            }
                            ok = false;
                            break;
                        }
                    }
                    if (!ok) {
                        break;
                    }
                }
                if (!ok) {
                    continue;
                }
                slot_stack_str[s] = true;
                for (ValueId sv : slot_scns[s]) {
                    strconcat_stack_slot[sv] = s;
                    gc_root_slot[sv] = UINT32_MAX;
                }
            }
            // activate stack split slots and their slice slots
            for (const auto &[sv, p] : cand_split_to_slot) {
                uint32_t src_s = split_slot_src_str[p];
                if (!slot_stack_str[src_s]) {
                    continue;
                }
                slot_stack_split[p] = true;
                split_stack_slot[sv] = p;
                gc_root_slot[sv] = UINT32_MAX;
                for (const Block &b : f.blocks) {
                    for (ValueId vid : b.insts) {
                        const Inst &in = f.inst(vid);
                        if (in.op == Op::LoadIndex && in.operands.size() == 2) {
                            ValueId r = unwrap_dup(in.operands[0]);
                            if (r != InvalidValue && f.inst(r).op == Op::LoadSlot && f.inst(r).imm_u32 == p) {
                                uint32_t kv = cand_loadidx_to_slice[vid];
                                slot_str_slice[kv] = true;
                                loadidx_slice_slot[vid] = kv;
                                gc_root_slot[vid] = UINT32_MAX;
                            }
                        }
                    }
                }
            }
        }
        auto sstr_slot_of = [&](ValueId v) -> int {
            for (int d = 0; d < 8 && v != InvalidValue; ++d) {
                const Inst &di = f.inst(v);
                if (di.op == Op::Dup && di.operands.size() == 1) {
                    v = di.operands[0];
                } else {
                    break;
                }
            }
            if (v == InvalidValue) {
                return -1;
            }
            auto mit = strconcat_stack_slot.find(v);
            if (mit != strconcat_stack_slot.end()) {
                return static_cast<int>(mit->second);
            }
            const Inst &in = f.inst(v);
            if (in.op == Op::LoadSlot && in.imm_u32 < orig_slots && slot_stack_str[in.imm_u32]) {
                return static_cast<int>(in.imm_u32);
            }
            return -1;
        };
        auto ssplit_slot_of = [&](ValueId v) -> int {
            for (int d = 0; d < 8 && v != InvalidValue; ++d) {
                const Inst &di = f.inst(v);
                if (di.op == Op::Dup && di.operands.size() == 1) {
                    v = di.operands[0];
                } else {
                    break;
                }
            }
            if (v == InvalidValue) {
                return -1;
            }
            auto mit = split_stack_slot.find(v);
            if (mit != split_stack_slot.end()) {
                return static_cast<int>(mit->second);
            }
            const Inst &in = f.inst(v);
            if (in.op == Op::LoadSlot && in.imm_u32 < orig_slots && slot_stack_split[in.imm_u32]) {
                return static_cast<int>(in.imm_u32);
            }
            return -1;
        };
        auto sslice_slot_of = [&](ValueId v) -> int {
            for (int d = 0; d < 8 && v != InvalidValue; ++d) {
                const Inst &di = f.inst(v);
                if (di.op == Op::Dup && di.operands.size() == 1) {
                    v = di.operands[0];
                } else {
                    break;
                }
            }
            if (v == InvalidValue) {
                return -1;
            }
            auto mit = loadidx_slice_slot.find(v);
            if (mit != loadidx_slice_slot.end()) {
                return static_cast<int>(mit->second);
            }
            const Inst &in = f.inst(v);
            if (in.op == Op::LoadSlot && in.imm_u32 < orig_slots && slot_str_slice[in.imm_u32]) {
                return static_cast<int>(in.imm_u32);
            }
            return -1;
        };

        // clear GC roots for provably scalar values
        std::vector<int8_t> scalar_memo(f.insts.size(), -1);
        std::function<bool(ValueId, int)> is_provably_scalar = [&](ValueId v, int depth) -> bool {
            if (v == InvalidValue || static_cast<size_t>(v) >= f.insts.size() || depth > 8) {
                return false;
            }
            if (scalar_memo[v] != -1) {
                return scalar_memo[v] == 1;
            }
            const Inst &in = f.inst(v);
            bool res = false;
            if (in.type == Ty::Int48 || in.type == Ty::Float || in.type == Ty::Bool || in.type == Ty::None || in.type == Ty::Number) {
                res = true;
            } else if (in.op == Op::Dup && in.operands.size() == 1) {
                res = is_provably_scalar(in.operands[0], depth + 1);
            } else if (in.op == Op::LoadIndex && in.operands.size() >= 2 && ua_slot_of(in.operands[0]) >= 0) {
                res = true;
            } else if ((in.op == Op::DynAdd || in.op == Op::DynSub || in.op == Op::DynMul || in.op == Op::DynMod || in.op == Op::DynDiv) &&
                       in.operands.size() == 2) {
                res = is_provably_scalar(in.operands[0], depth + 1) && is_provably_scalar(in.operands[1], depth + 1);
            } else if (in.op == Op::CheckType && in.operands.size() == 1 && in.imm_u32 < chunk.strings.size()) {
                const std::string &tn = chunk.strings[in.imm_u32];
                if (tn == "int" || tn == "float" || tn == "number" || tn == "bool" || tn == "null") {
                    res = is_provably_scalar(in.operands[0], depth + 1);
                }
            }
            scalar_memo[v] = res ? 1 : 0;
            return res;
        };
        {
            std::unordered_set<uint32_t> cleared_slots;
            for (size_t v = 0; v < f.insts.size(); ++v) {
                if (gc_root_slot[v] != UINT32_MAX && is_provably_scalar(static_cast<ValueId>(v), 0)) {
                    cleared_slots.insert(gc_root_slot[v]);
                    gc_root_slot[v] = UINT32_MAX;
                }
            }
            if (!cleared_slots.empty()) {
                for (auto &vec : clear_gc_roots_after) {
                    vec.erase(std::remove_if(vec.begin(), vec.end(), [&](uint32_t s) { return cleared_slots.count(s) != 0; }), vec.end());
                }
            }
            // promote scalar-only write-through slots to pure allocas
            std::vector<bool> slot_scalar_ok(orig_slots, false);
            for (uint32_t s = f.num_params; s < orig_slots; ++s) {
                if (slot_wt_alloca[s]) {
                    slot_scalar_ok[s] = true;
                }
            }
            for (const Block &b : f.blocks) {
                for (ValueId vid : b.insts) {
                    const Inst &in = f.inst(vid);
                    if (in.op == Op::StoreSlot && in.imm_u32 < orig_slots && slot_scalar_ok[in.imm_u32]) {
                        if (!is_provably_scalar(in.operands[0], 0)) {
                            slot_scalar_ok[in.imm_u32] = false;
                        }
                    } else if (in.op == Op::StoreCSlot && in.imm_u32 < orig_slots && slot_scalar_ok[in.imm_u32]) {
                        slot_scalar_ok[in.imm_u32] = false;
                    } else if (in.op == Op::CopySlot && in.imm_u32 < orig_slots && slot_scalar_ok[in.imm_u32]) {
                        slot_scalar_ok[in.imm_u32] = false;
                    }
                }
            }
            for (uint32_t s = f.num_params; s < orig_slots; ++s) {
                if (slot_scalar_ok[s]) {
                    slot_in_alloca[s] = true;
                    slot_wt_alloca[s] = false;
                    slot_alloca_ty[s] = Ty::Unknown;
                }
            }
        }

        // detect short bounded loops that can skip shutdown polls
        std::vector<bool> aot_short_loop(f.blocks.size(), false);
        std::vector<int> aot_unroll_loop(f.blocks.size(), 0);
        std::unordered_set<ValueId> flat2d_inbounds_loads;
        for (int sl_pass = 0; sl_pass < 2; ++sl_pass) {
            for (int hbi = static_cast<int>(f.blocks.size()) - 1; hbi >= 0; --hbi) {
                const Block &hb = f.blocks[hbi];
                if (aot_short_loop[hb.id] && sl_pass > 0) {
                    continue;
                }
                if (hb.short_bounded_loop) {
                    aot_short_loop[hb.id] = true;
                }
                if (hb.terminator == InvalidValue) {
                    continue;
                }
                const Inst &tm = f.inst(hb.terminator);
                if (tm.op != Op::Branch || tm.operands.empty()) {
                    continue;
                }
                const Inst &cmp = f.inst(tm.operands[0]);
                if ((cmp.op != Op::ICmpLt && cmp.op != Op::ICmpLe) || cmp.operands.size() != 2) {
                    continue;
                }
                const Inst &lhs = f.inst(cmp.operands[0]);
                const Inst &rhs = f.inst(cmp.operands[1]);
                if (lhs.op != Op::LoadSlot) {
                    continue;
                }
                int64_t bound = -1;
                uint32_t f2d_guard_vs = UINT32_MAX;
                if (rhs.op == Op::IConst) {
                    bound = rhs.imm_int;
                } else if (rhs.op == Op::LoadSlot) {
                    // accept slots assigned only a small constant
                    int64_t only_c = -1;
                    bool ok_c = true;
                    uint32_t f2d_vs = UINT32_MAX;
                    for (const Block &cb : f.blocks) {
                        for (ValueId vid : cb.insts) {
                            const Inst &ci = f.inst(vid);
                            if (ci.op == Op::StoreSlot && ci.imm_u32 == rhs.imm_u32) {
                                const Inst &sv = f.inst(ci.operands[0]);
                                if (sv.op == Op::CallMethod && sv.imm_u32 == methods.length_method_idx && sv.imm_int == 0 && !sv.operands.empty()) {
                                    int uas = ua_slot_of(sv.operands[0]);
                                    if (uas >= 0 && const_int_arr_global.count(static_cast<uint32_t>(uas))) {
                                        int64_t cl = static_cast<int64_t>(const_int_arr_global.at(static_cast<uint32_t>(uas)).second);
                                        if (only_c == -1 || only_c == cl) {
                                            only_c = cl;
                                            continue;
                                        }
                                    }
                                    int sss = sstr_slot_of(sv.operands[0]);
                                    if (sss >= 0) {
                                        if (only_c == -1 || only_c == 512) {
                                            only_c = 512;
                                            continue;
                                        }
                                    }
                                    if (f.inst(sv.operands[0]).op == Op::LoadSlot && flat2d_view_map.count(f.inst(sv.operands[0]).imm_u32)) {
                                        uint32_t vs = f.inst(sv.operands[0]).imm_u32;
                                        int64_t cl = flat2d_infos[flat2d_view_map[vs]].degree;
                                        if (only_c == -1 || only_c == cl) {
                                            only_c = cl;
                                            f2d_vs = (f2d_vs == UINT32_MAX || f2d_vs == vs) ? vs : UINT32_MAX - 1;
                                            continue;
                                        }
                                    }
                                    if (auto f2lv = flat2d_li_view.find(sv.operands[0]); f2lv != flat2d_li_view.end()) {
                                        uint32_t vs = f2lv->second;
                                        int64_t cl = flat2d_infos[flat2d_view_map[vs]].degree;
                                        if (only_c == -1 || only_c == cl) {
                                            only_c = cl;
                                            f2d_vs = (f2d_vs == UINT32_MAX || f2d_vs == vs) ? vs : UINT32_MAX - 1;
                                            continue;
                                        }
                                    }
                                }
                                ok_c = false;
                            } else if (ci.op == Op::StoreImmSlot && ci.imm_u32 == rhs.imm_u32) {
                                if (only_c == -1 || only_c == ci.imm_int) {
                                    only_c = ci.imm_int;
                                } else {
                                    ok_c = false;
                                }
                            }
                        }
                    }
                    if (ok_c && only_c >= 0) {
                        bound = only_c;
                        if (f2d_vs < UINT32_MAX - 1 && cmp.op == Op::ICmpLt) {
                            f2d_guard_vs = f2d_vs;
                        }
                    }
                }
                if (bound < 0 || bound > 8192) {
                    continue;
                }
                // require a positive counter increment and no nested loops or general calls
                const uint32_t iv_slot = lhs.imm_u32;
                bool has_pos_inc = false;
                bool reads_const_arr = false;
                bool has_poly_leaf = false;
                bool body_ok = true;
                std::vector<uint8_t> vis(f.blocks.size(), 0);
                std::vector<BlockId> q;
                BlockId body_start = tm.target0;
                if (body_start >= 0 && static_cast<size_t>(body_start) < f.blocks.size() && body_start != hb.id) {
                    q.push_back(body_start);
                }
                while (!q.empty() && body_ok) {
                    BlockId cur = q.back();
                    q.pop_back();
                    if (cur == hb.id || cur < 0 || static_cast<size_t>(cur) >= f.blocks.size() || vis[cur]) {
                        continue;
                    }
                    vis[cur] = 1;
                    const Block &cb = f.blocks[cur];
                    for (ValueId vid : cb.insts) {
                        const Inst &ci = f.inst(vid);
                        if (ci.op == Op::Call || ci.op == Op::CallSpread) {
                            body_ok = false;
                            break;
                        }
                        if (ci.op == Op::CallMethod) {
                            auto lmit = leaf_methods_by_name.find(ci.imm_u32);
                            if (lmit != leaf_methods_by_name.end()) {
                                if (lmit->second.size() >= 2) {
                                    has_poly_leaf = true;
                                }
                            } else if (ci.imm_u32 != methods.length_method_idx && ci.imm_u32 != methods.char_code_at_idx) {
                                body_ok = false;
                                break;
                            }
                        }
                        if (ci.op == Op::LoadIndex && !ci.operands.empty()) {
                            int uas = ua_slot_of(ci.operands[0]);
                            if (uas >= 0 && const_int_arr_global.count(static_cast<uint32_t>(uas))) {
                                reads_const_arr = true;
                            }
                            if (f.inst(ci.operands[0]).op == Op::LoadSlot && flat2d_view_map.count(f.inst(ci.operands[0]).imm_u32)) {
                                reads_const_arr = true;
                            }
                        }
                        if (ci.op == Op::StoreSlot && ci.imm_u32 == iv_slot && !ci.operands.empty()) {
                            const Inst &rhs_i = f.inst(ci.operands[0]);
                            if (rhs_i.op == Op::IAdd && rhs_i.operands.size() == 2) {
                                const Inst &a0 = f.inst(rhs_i.operands[0]);
                                const Inst &a1 = f.inst(rhs_i.operands[1]);
                                auto is_iv = [&](const Inst &x) {
                                    if (x.op == Op::LoadSlot && x.imm_u32 == iv_slot) {
                                        return true;
                                    }
                                    if (x.op == Op::Dup && !x.operands.empty()) {
                                        const Inst &y = f.inst(x.operands[0]);
                                        return y.op == Op::LoadSlot && y.imm_u32 == iv_slot;
                                    }
                                    return false;
                                };
                                if ((is_iv(a0) && a1.op == Op::IConst && a1.imm_int > 0) || (is_iv(a1) && a0.op == Op::IConst && a0.imm_int > 0)) {
                                    has_pos_inc = true;
                                }
                            }
                        }
                    }
                    for (BlockId succ : cb.succs) {
                        if (succ >= 0 && static_cast<size_t>(succ) < f.blocks.size()) {
                            if (succ != hb.id && succ <= cur) {
                                if (!(bound <= 128 && aot_short_loop[succ])) {
                                    body_ok = false; // nested loop
                                    break;
                                }
                            }
                            if (succ != hb.id && !vis[succ]) {
                                q.push_back(succ);
                            }
                        }
                    }
                }
                if (body_ok && has_pos_inc) {
                    aot_short_loop[hb.id] = true;
                    if (bound <= 32 && reads_const_arr) {
                        aot_unroll_loop[hb.id] = 1;
                    } else if (bound >= 32 && (bound % 4 == 0) && has_poly_leaf) {
                        aot_unroll_loop[hb.id] = 2;
                    }
                    if (f2d_guard_vs != UINT32_MAX) {
                        bool view_invariant = true;
                        bool iv_nonneg = true;
                        for (const Block &cb : f.blocks) {
                            const bool in_body = vis[cb.id] || cb.id == hb.id;
                            for (ValueId cvid : cb.insts) {
                                const Inst &ci = f.inst(cvid);
                                if (in_body && (ci.op == Op::StoreSlot || ci.op == Op::StoreImmSlot || ci.op == Op::CopySlot) && ci.imm_u32 == f2d_guard_vs) {
                                    view_invariant = false;
                                }
                                if (!in_body && ci.imm_u32 == iv_slot) {
                                    if (ci.op == Op::StoreImmSlot && ci.imm_int >= 0) {
                                        continue;
                                    }
                                    if (ci.op == Op::StoreSlot && ci.operands.size() == 1) {
                                        const Inst &sv = f.inst(ci.operands[0]);
                                        if (sv.op == Op::IConst && sv.imm_int >= 0) {
                                            continue;
                                        }
                                        if (sv.op == Op::Dup && !sv.operands.empty() && f.inst(sv.operands[0]).op == Op::IConst &&
                                            f.inst(sv.operands[0]).imm_int >= 0) {
                                            continue;
                                        }
                                        iv_nonneg = false;
                                    } else if (ci.op == Op::StoreImmSlot || ci.op == Op::CopySlot || ci.op == Op::StoreNSlot || ci.op == Op::StoreBImmSlot ||
                                               ci.op == Op::StoreCSlot) {
                                        iv_nonneg = false;
                                    }
                                }
                            }
                        }
                        if (view_invariant && iv_nonneg) {
                            for (BlockId bi = 0; bi < static_cast<BlockId>(f.blocks.size()); ++bi) {
                                if (!vis[bi]) {
                                    continue;
                                }
                                for (ValueId lvid : f.blocks[bi].insts) {
                                    const Inst &li = f.inst(lvid);
                                    if (li.op == Op::LoadIndex && li.operands.size() == 2) {
                                        const Inst &obj = f.inst(li.operands[0]);
                                        const Inst &idx = f.inst(li.operands[1]);
                                        if (obj.op == Op::LoadSlot && obj.imm_u32 == f2d_guard_vs && idx.op == Op::LoadSlot && idx.imm_u32 == iv_slot) {
                                            flat2d_inbounds_loads.insert(lvid);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        std::unordered_map<BlockId, std::string> unroll_loop_md;
        for (BlockId hb_id = 0; hb_id < static_cast<BlockId>(f.blocks.size()); ++hb_id) {
            if (aot_unroll_loop[hb_id] != 0) {
                std::string md_id = "!" + std::to_string(100 + obj_site_id_++);
                const char *hint = (aot_unroll_loop[hb_id] == 1) ? "!10" : "!11";
                module_globals_.push_back(md_id + " = distinct !{" + md_id + ", " + hint + "}");
                unroll_loop_md[hb_id] = md_id;
            }
        }

        std::vector<bool> skip_load_global = find_skippable_load_globals(chunk, f, immutable_global_funcs, fast_call_funcs, methods.frozen_global_builtins);
        // Track LLVM value name for each ValueId.
        std::vector<std::string> vname(f.insts.size());
        std::vector<std::string> ua_raw_i64(f.insts.size());
        std::unordered_map<uint32_t, std::string> block_ua_raw;

        auto get_val = [&](ValueId vid) -> std::string {
            if (vid < 0 || static_cast<size_t>(vid) >= vname.size()) {
                return std::to_string(nb.none_tag);
            }
            if (vname[vid].empty()) {
                const Inst &in = f.inst(vid);
                if (in.op == Op::IConst) {
                    return std::to_string(in.imm_int);
                }
                if (in.op == Op::FConst) {
                    return fmt_double_hex(in.imm_float);
                }
                if (in.op == Op::BConst) {
                    return in.imm_int ? "true" : "false";
                }
                if (in.op == Op::NConst) {
                    return std::to_string(nb.none_tag);
                }
                return std::to_string(nb.none_tag);
            }
            return vname[vid];
        };

        auto as_boxed = [&](ValueId vid) -> std::string {
            const Ty ty = f.inst(vid).type;
            const std::string v = get_val(vid);
            if (ty == Ty::Int48) {
                std::string r = tmp("bi");
                line("  " + r + " = call i64 @nb_box_int(i64 " + v + ")");
                return r;
            }
            if (ty == Ty::Float) {
                std::string r = tmp("bf");
                line("  " + r + " = call i64 @nb_box_float(double " + v + ")");
                return r;
            }
            if (ty == Ty::Bool) {
                std::string r = tmp("bb");
                line("  " + r + " = call i64 @nb_box_bool(i1 " + v + ")");
                return r;
            }
            return v;
        };

        auto as_i64 = [&](ValueId vid) -> std::string {
            const Ty ty = f.inst(vid).type;
            const std::string v = get_val(vid);
            if (ty == Ty::Int48) {
                return v;
            }
            if (ty == Ty::Float) {
                std::string r = tmp("f2i");
                line("  " + r + " = fptosi double " + v + " to i64");
                return r;
            }
            if (ty == Ty::Bool) {
                std::string r = tmp("b2i");
                line("  " + r + " = zext i1 " + v + " to i64");
                return r;
            }
            std::string r = tmp("ui");
            line("  " + r + " = call i64 @nb_unbox_int(i64 " + v + ")");
            return r;
        };

        auto as_f64 = [&](ValueId vid) -> std::string {
            const Ty ty = f.inst(vid).type;
            const std::string v = get_val(vid);
            if (ty == Ty::Float) {
                return v;
            }
            if (ty == Ty::Int48) {
                std::string r = tmp("i2f");
                line("  " + r + " = sitofp i64 " + v + " to double");
                return r;
            }
            std::string r = tmp("uf");
            line("  " + r + " = call double @nb_to_double(i64 " + v + ")");
            return r;
        };

        auto as_i1 = [&](ValueId vid) -> std::string {
            const Ty ty = f.inst(vid).type;
            const std::string v = get_val(vid);
            if (ty == Ty::Bool) {
                return v;
            }
            if (ty == Ty::Int48) {
                std::string r = tmp("i2b");
                line("  " + r + " = icmp ne i64 " + v + ", 0");
                return r;
            }
            if (ty == Ty::None) {
                return "false";
            }
            std::string r = tmp("tr");
            line("  " + r + " = call i1 @nb_is_truthy(ptr %vm, i64 " + v + ")");
            return r;
        };

        auto convert_from_boxed = [&](const std::string &boxed, Ty dst_ty) -> std::string {
            if (dst_ty == Ty::Int48) {
                std::string r = tmp("u");
                line("  " + r + " = call i64 @nb_unbox_int(i64 " + boxed + ")");
                return r;
            }
            if (dst_ty == Ty::Float) {
                std::string r = tmp("uf");
                line("  " + r + " = call double @nb_to_double(i64 " + boxed + ")");
                return r;
            }
            if (dst_ty == Ty::Bool) {
                std::string r = tmp("ub");
                line("  " + r + " = call i1 @nb_is_truthy(ptr %vm, i64 " + boxed + ")");
                return r;
            }
            return boxed;
        };

        auto emit_check_bail = [&]() {
            std::string bp = tmp("bp");
            std::string bv = tmp("bv");
            std::string bc = tmp("bc");
            std::string ok_lbl = "ok_" + std::to_string(tmp_id_++);
            line("  " + bp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMJitBailOff));
            line("  " + bv + " = load i8, ptr " + bp);
            line("  " + bc + " = icmp ne i8 " + bv + ", 0");
            line("  br i1 " + bc + ", label %error_bail, label %" + ok_lbl + ", !prof !8");
            line(ok_lbl + ":");
        };

        // check if a fast-call function can skip the VM stack
        bool can_fast_no_stack = true;
        if (can_fast_no_stack) {
            for (uint32_t s = 0; s < orig_slots; ++s) {
                if (!slot_in_alloca[s] && !slot_wt_alloca[s]) {
                    can_fast_no_stack = false;
                    break;
                }
            }
        }
        if (can_fast_no_stack) {
            for (const Inst &in : f.insts) {
                switch (in.op) {
                    case Op::MakeObject:
                    case Op::MakeArray:
                    case Op::ArrayPush:
                    case Op::ArraySpread:
                    case Op::ObjectSpread:
                    case Op::ObjectSet:
                    case Op::MakeClosure:
                    case Op::NewInstance:
                    case Op::StrConcat:
                    case Op::StrConcatN:
                    case Op::StrAppendSlot:
                    case Op::StrAppendGlobal:
                    case Op::SubstrToNumber:
                    case Op::FormatValue:
                    case Op::MakeKvPairs:
                    case Op::CallSpread:
                    case Op::StoreGlobal:
                    case Op::StoreProperty:
                        can_fast_no_stack = false;
                        break;
                    case Op::IterArray: {
                        // safe in fast_no_stack when iterating param 0 and no other param is loaded
                        bool iter_safe = false;
                        if (is_fast_call && num_slots == orig_slots && in.operands.size() == 1 && !f.blocks.empty()) {
                            const Inst &oi = f.inst(in.operands[0]);
                            if (oi.op == Op::LoadSlot && oi.imm_u32 < f.num_params) {
                                const uint32_t ps = oi.imm_u32;
                                bool in_b0 = false;
                                for (ValueId bvid : f.blocks[0].insts) {
                                    if (&f.inst(bvid) == &in) {
                                        in_b0 = true;
                                        break;
                                    }
                                }
                                if (in_b0) {
                                    bool other_param_used = false;
                                    for (const Block &cb : f.blocks) {
                                        for (ValueId cvid : cb.insts) {
                                            const Inst &ci = f.inst(cvid);
                                            if (ci.op == Op::LoadSlot && ci.imm_u32 < f.num_params && ci.imm_u32 != ps) {
                                                other_param_used = true;
                                                break;
                                            }
                                        }
                                        if (other_param_used) {
                                            break;
                                        }
                                    }
                                    if (!other_param_used) {
                                        iter_safe = true;
                                    }
                                }
                            }
                        }
                        if (!iter_safe) {
                            can_fast_no_stack = false;
                        }
                        break;
                    }
                    case Op::StoreIndex: {
                        // only safe in fast_no_stack when no GC roots are live across it
                        if (num_slots != orig_slots) {
                            can_fast_no_stack = false;
                        } else {
                            bool tail_safe = false;
                            for (const Block &tb : f.blocks) {
                                for (size_t ti = 0; ti < tb.insts.size(); ++ti) {
                                    if (&f.inst(tb.insts[ti]) == &in) {
                                        // must be the last instruction before Return, ignoring Pop
                                        bool only_pop_after = true;
                                        for (size_t tj = ti + 1; tj < tb.insts.size(); ++tj) {
                                            const Op top = f.inst(tb.insts[tj]).op;
                                            if (top != Op::Pop && top != Op::CheckType && top != Op::NConst) {
                                                only_pop_after = false;
                                                break;
                                            }
                                        }
                                        if (only_pop_after && tb.terminator != InvalidValue && f.inst(tb.terminator).op == Op::Return) {
                                            tail_safe = true;
                                        }
                                    }
                                }
                            }
                            if (!tail_safe) {
                                can_fast_no_stack = false;
                            }
                        }
                        break;
                    }
                    case Op::Call: {
                        if (in.operands.empty() || in.operands.size() != in.imm_u32 + 1) {
                            can_fast_no_stack = false;
                        } else {
                            const Inst &cin = f.inst(in.operands[0]);
                            if (cin.op != Op::LoadGlobal) {
                                can_fast_no_stack = false;
                            } else {
                                auto fit = immutable_global_funcs.find(cin.imm_u32);
                                if (fit == immutable_global_funcs.end() || fit->second != chunk_idx || chunk.functions[fit->second].param_count != in.imm_u32) {
                                    can_fast_no_stack = false;
                                }
                            }
                        }
                        break;
                    }
                    case Op::CallMethod: {
                        if (in.imm_u32 == methods.length_method_idx || in.imm_u32 == methods.char_code_at_idx) {
                            break;
                        }
                        if (in.imm_u32 == methods.has_key_idx && num_slots == orig_slots) {
                            bool tail_safe = false;
                            for (const Block &tb : f.blocks) {
                                for (size_t ti = 0; ti < tb.insts.size(); ++ti) {
                                    if (&f.inst(tb.insts[ti]) == &in) {
                                        bool only_trivial_after = true;
                                        for (size_t tj = ti + 1; tj < tb.insts.size(); ++tj) {
                                            const Op top = f.inst(tb.insts[tj]).op;
                                            if (top != Op::Pop && top != Op::CheckType) {
                                                only_trivial_after = false;
                                                break;
                                            }
                                        }
                                        if (only_trivial_after && tb.terminator != InvalidValue && f.inst(tb.terminator).op == Op::Return) {
                                            tail_safe = true;
                                        }
                                    }
                                }
                            }
                            if (tail_safe) {
                                break;
                            }
                        }
                        can_fast_no_stack = false;
                        break;
                    }
                    default:
                        break;
                }
                if (!can_fast_no_stack) {
                    break;
                }
            }
        }

        const bool fast_no_stack = is_fast_call && can_fast_no_stack;
        // start compacted GC root slots at 0 when all locals live in allocas
        bool compact_fast_gc_slots = false;
        if (is_fast_call && !fast_no_stack && orig_slots > 0) {
            bool all_orig_in_alloca = true;
            for (uint32_t s = 0; s < orig_slots; ++s) {
                if (!slot_in_alloca[s] && !slot_unboxed_arr[s]) {
                    all_orig_in_alloca = false;
                    break;
                }
            }
            if (all_orig_in_alloca) {
                uint32_t compact_slots = 0;
                std::unordered_map<uint32_t, uint32_t> remap;
                for (size_t v = 0; v < gc_root_slot.size(); ++v) {
                    if (gc_root_slot[v] != UINT32_MAX) {
                        auto it = remap.find(gc_root_slot[v]);
                        if (it == remap.end()) {
                            uint32_t ns = compact_slots++;
                            remap[gc_root_slot[v]] = ns;
                            gc_root_slot[v] = ns;
                        } else {
                            gc_root_slot[v] = it->second;
                        }
                    }
                }
                for (auto &vec : clear_gc_roots_after) {
                    for (uint32_t &s : vec) {
                        auto it = remap.find(s);
                        if (it != remap.end()) {
                            s = it->second;
                        }
                    }
                }
                num_slots = compact_slots;
                compact_fast_gc_slots = true;
            }
        }
        // lazily push a single short-lived GC root only while it is live
        bool lazy_1slot_gc = false;
        if (compact_fast_gc_slots && num_slots == 1) {
            int wr_cnt = 0, clr_cnt = 0;
            BlockId wr_blk = InvalidBlock, clr_blk = InvalidBlock;
            for (const Block &b : f.blocks) {
                for (ValueId vid : b.insts) {
                    if (gc_root_slot[vid] == 0) {
                        wr_cnt++;
                        wr_blk = b.id;
                    }
                    for (uint32_t cs : clear_gc_roots_after[vid]) {
                        if (cs == 0) {
                            clr_cnt++;
                            clr_blk = b.id;
                        }
                    }
                }
            }
            if (wr_cnt == 1 && clr_cnt == 1 && wr_blk == clr_blk && wr_blk != InvalidBlock) {
                lazy_1slot_gc = true;
            }
        }
        if (minimal_entry_) {
            lazy_1slot_gc = false;
        }
        // cache param 0 shape and property loads for read-only fast functions
        bool p0_readonly_cache = fast_no_stack && f.num_params >= 1 && !raw_int48_params;
        if (p0_readonly_cache) {
            bool has_p0_lp = false;
            for (const Inst &in : f.insts) {
                if ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot) &&
                    in.imm_u32 == 0) {
                    p0_readonly_cache = false;
                    break;
                }
                if (in.op == Op::CopySlot && static_cast<uint32_t>(in.imm_int) == 0) {
                    p0_readonly_cache = false;
                    break;
                }
                if (in.op == Op::LoadProperty && !in.operands.empty()) {
                    const Inst &base = f.inst(in.operands[0]);
                    if (base.op == Op::LoadSlot && base.imm_u32 == 0) {
                        has_p0_lp = true;
                    }
                }
            }
            if (!has_p0_lp) {
                p0_readonly_cache = false;
            }
        }
        std::unordered_set<uint32_t> p0_entry_props;
        if (p0_readonly_cache) {
            for (ValueId vid : f.blocks[f.entry].insts) {
                const Inst &in = f.inst(vid);
                if (in.op == Op::LoadProperty && !in.operands.empty()) {
                    const Inst &base = f.inst(in.operands[0]);
                    if (base.op == Op::LoadSlot && base.imm_u32 == 0) {
                        p0_entry_props.insert(in.imm_u32);
                    }
                }
            }
        }
        std::unordered_set<uint32_t> p0_cached_props_emitted;
        bool p0_hdr_emitted = false;
        auto emit_stack_helper =
            [&](const char *helper_name, const std::vector<ValueId> &ops, const std::string &extra_args, bool has_result, Ty res_ty, bool is_cold = false
            ) -> std::string {
            std::string base;
            std::string saved_sb = "%sb_idx";
            if (fast_no_stack || lazy_1slot_gc) {
                std::string bgp = tmp("lbgp"), edp = tmp("ledp"), bg = tmp("lbg"), ed = tmp("led");
                std::string bgi = tmp("lbgi"), edi = tmp("ledi"), df = tmp("ldf");
                line("  " + bgp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackStartOff));
                line("  " + edp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                line("  " + bg + " = load ptr, ptr " + bgp);
                line("  " + ed + " = load ptr, ptr " + edp);
                line("  " + bgi + " = ptrtoint ptr " + bg + " to i64");
                line("  " + edi + " = ptrtoint ptr " + ed + " to i64");
                line("  " + df + " = sub i64 " + edi + ", " + bgi);
                saved_sb = tmp("lsb");
                line("  " + saved_sb + " = lshr i64 " + df + ", 3");
                base = ed;
            } else {
                base = tmp("hsp");
                line("  " + base + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
            }
            for (size_t i = 0; i < ops.size(); ++i) {
                std::string bv = as_boxed(ops[i]);
                std::string ep = tmp("hep");
                line("  " + ep + " = getelementptr i64, ptr " + base + ", i64 " + std::to_string(i));
                line("  store i64 " + bv + ", ptr " + ep);
            }
            if (!ops.empty()) {
                std::string new_end = tmp("hne");
                std::string endp_ptr = tmp("hepp");
                line("  " + new_end + " = getelementptr i64, ptr " + base + ", i64 " + std::to_string(ops.size()));
                line("  " + endp_ptr + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                line("  store ptr " + new_end + ", ptr " + endp_ptr);
            }
            line("  call void @" + std::string(helper_name) + "(ptr %vm" + extra_args + ")" + (is_cold ? " #0" : ""));
            emit_check_bail();
            std::string res;
            if (has_result) {
                std::string endp_ptr = tmp("hrpp");
                std::string endp = tmp("hrp");
                std::string top = tmp("htop");
                std::string raw = tmp("hraw");
                line("  " + endp_ptr + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                line("  " + endp + " = load ptr, ptr " + endp_ptr);
                line("  " + top + " = getelementptr i8, ptr " + endp + ", i64 -8");
                line("  " + raw + " = load i64, ptr " + top);
                res = convert_from_boxed(raw, res_ty);
            }
            line("  call ptr @vm_reset_stack_end(ptr %vm, i64 " + saved_sb + ", i64 " + std::to_string((fast_no_stack || lazy_1slot_gc) ? 0 : num_slots) + ")");
            return res;
        };
        auto call_helper = emit_stack_helper;
        vname.assign(f.insts.size(), "");
        // detect small numeric fast-call functions for an unboxed fast path
        bool can_emit_int_fast = false;
        if (is_fast_call && fast_no_stack && !raw_int48_params && f.blocks.size() == 1 && f.num_params >= 1 && f.num_params <= 4 && f.insts.size() <= 32) {
            const Block &eb = f.blocks[f.entry];
            if (eb.phis.empty() && eb.terminator != InvalidValue && f.inst(eb.terminator).op == Op::Return && f.inst(eb.terminator).operands.size() == 1) {
                bool all_ok = true;
                uint32_t dyn_cnt = 0;
                for (ValueId vid : eb.insts) {
                    const Inst &in = f.inst(vid);
                    switch (in.op) {
                        case Op::LoadSlot:
                            if (in.imm_u32 >= f.num_params) {
                                all_ok = false;
                            }
                            break;
                        case Op::IConst:
                        case Op::Pop:
                            break;
                        case Op::LoadGlobal:
                            if (!global_const_ints.count(in.imm_u32)) {
                                all_ok = false;
                            }
                            break;
                        case Op::DynAdd:
                        case Op::DynSub:
                        case Op::DynMul:
                        case Op::DynMod:
                            ++dyn_cnt;
                            break;
                        case Op::IAdd:
                        case Op::ISub:
                        case Op::IMul:
                        case Op::IMod:
                        case Op::IAnd:
                        case Op::IOr:
                        case Op::IXor:
                        case Op::IShl:
                        case Op::IShr:
                        case Op::INeg:
                            break;
                        default:
                            all_ok = false;
                            break;
                    }
                    if (!all_ok) {
                        break;
                    }
                }
                if (all_ok && dyn_cnt >= 2) {
                    can_emit_int_fast = true;
                }
            }
        }

        // mark large loop-free non-fast functions as optsize
        bool has_back_edge = false;
        for (const Block &b : f.blocks) {
            if (b.terminator != InvalidValue) {
                const Inst &t = f.inst(b.terminator);
                if ((t.op == Op::Jump || t.op == Op::Branch) &&
                    ((t.target0 != InvalidBlock && t.target0 <= b.id) || (t.target1 != InvalidBlock && t.target1 <= b.id))) {
                    has_back_edge = true;
                    break;
                }
            }
        }
        const bool cold_entry_optsize = !is_fast_call && (f.insts.size() > 64 || fm.name == "<main>") && (!has_back_edge || fm.name == "<main>");

        // emit function header and prologue
        if (!is_fast_call) {
            defined_fn_funcs_.insert(chunk_idx);
            line("define void @" + symbol + "(ptr nonnull noundef %vm)" + (cold_entry_optsize ? " optsize {" : " {"));
        } else {
            defined_fast_funcs_.insert(chunk_idx);
            const char *vis = sharded_ ? "hidden" : "internal";
            std::string hdr = std::string("define ") + vis + " fastcc i64 @nari_aot_fast_" + std::to_string(chunk_idx) + "(ptr nonnull noundef %vm";
            for (uint32_t p = 0; p < f.num_params; ++p) {
                hdr += ", i64 %arg_" + std::to_string(p);
            }
            hdr += can_emit_int_fast ? ") alwaysinline {" : ") {";
            line(hdr);
        }
        line("entry:");

        // allocate slot, phi and scratch allocas
        line("  %poll_ctr = alloca i32");
        line("  store i32 0, ptr %poll_ctr");
        line("  %tmp_i64 = alloca i64");
        line("  %tmp_i1 = alloca i1");
        if (!prepared_delegate_slots.empty()) {
            line("  %dc3_buf = alloca [3 x i64], align 8");
            line("  %dc3_arr = alloca [48 x i8], align 8");
        }
        {
            bool has_stringify_call = false;
            for (const Block &jb : f.blocks) {
                for (ValueId jv : jb.insts) {
                    const Inst &ji = f.inst(jv);
                    if (ji.op == Op::CallMethod && ji.imm_u32 < chunk.strings.size() && chunk.strings[ji.imm_u32] == "stringify") {
                        has_stringify_call = true;
                        break;
                    }
                }
                if (has_stringify_call) {
                    break;
                }
            }
            if (has_stringify_call) {
                line("  %jsb = alloca [512 x i8], align 8");
                for (uint32_t s = 0; s < orig_slots; ++s) {
                    line("  %jpok_" + std::to_string(s) + " = alloca i1");
                    line("  store i1 false, ptr %jpok_" + std::to_string(s));
                    line("  %jpo_" + std::to_string(s) + " = alloca [16 x i64], align 8");
                }
            }
        }
        // detect nested tick loops over self-contained leaf methods
        struct AosTickLoop {
            BlockId outer_hdr = InvalidBlock;
            BlockId exit_blk = InvalidBlock;
            uint32_t t_slot = UINT32_MAX;
            uint32_t arr_slot = UINT32_MAX;
            int64_t T = 0;
            int64_t N = 0;
            std::vector<LlvmLeafMethodInfo> cands;
        };
        std::unordered_map<BlockId, AosTickLoop> aos_tick_loops;
        if (is_fast_call) {
            for (const Block &oh : f.blocks) {
                if (!oh.phis.empty() || oh.terminator == InvalidValue) {
                    continue;
                }
                const Inst &otm = f.inst(oh.terminator);
                if (otm.op != Op::Branch || otm.operands.size() != 1) {
                    continue;
                }
                const Inst &ocmp = f.inst(otm.operands[0]);
                if (ocmp.op != Op::ICmpLt || ocmp.operands.size() != 2) {
                    continue;
                }
                const Inst &ol = f.inst(ocmp.operands[0]);
                const Inst &orhs = f.inst(ocmp.operands[1]);
                if (ol.op != Op::LoadSlot || orhs.op != Op::IConst || orhs.imm_int < 2) {
                    continue;
                }
                const BlockId init_id = otm.target0, exit_id = otm.target1;
                if (init_id < 0 || static_cast<size_t>(init_id) >= f.blocks.size()) {
                    continue;
                }
                if (exit_id < 0 || static_cast<size_t>(exit_id) >= f.blocks.size()) {
                    continue;
                }
                const Block &ib = f.blocks[init_id];
                if (!ib.phis.empty() || ib.insts.size() != 1 || ib.terminator == InvalidValue) {
                    continue;
                }
                const Inst &ii0 = f.inst(ib.insts[0]);
                const Inst &itm = f.inst(ib.terminator);
                if (ii0.op != Op::StoreImmSlot || ii0.imm_int != 0 || itm.op != Op::Jump) {
                    continue;
                }
                const uint32_t i_slot = ii0.imm_u32;
                const BlockId ih_id = itm.target0;
                if (ih_id < 0 || static_cast<size_t>(ih_id) >= f.blocks.size()) {
                    continue;
                }
                const Block &ih = f.blocks[ih_id];
                if (!ih.phis.empty() || ih.terminator == InvalidValue) {
                    continue;
                }
                const Inst &ihtm = f.inst(ih.terminator);
                if (ihtm.op != Op::Branch || ihtm.operands.size() != 1) {
                    continue;
                }
                const Inst &ihcmp = f.inst(ihtm.operands[0]);
                if (ihcmp.op != Op::ICmpLt || ihcmp.operands.size() != 2) {
                    continue;
                }
                const Inst &ihl = f.inst(ihcmp.operands[0]);
                const Inst &ihr = f.inst(ihcmp.operands[1]);
                if (ihl.op != Op::LoadSlot || ihl.imm_u32 != i_slot || ihr.op != Op::IConst || ihr.imm_int < 1 || ihr.imm_int > 4096) {
                    continue;
                }
                const BlockId body_id = ihtm.target0, oinc_id = ihtm.target1;
                if (body_id < 0 || static_cast<size_t>(body_id) >= f.blocks.size()) {
                    continue;
                }
                if (oinc_id < 0 || static_cast<size_t>(oinc_id) >= f.blocks.size()) {
                    continue;
                }
                const Block &bd = f.blocks[body_id];
                if (!bd.phis.empty() || bd.terminator == InvalidValue || f.inst(bd.terminator).op != Op::Jump || f.inst(bd.terminator).target0 != ih_id) {
                    continue;
                }
                uint32_t arr_s = UINT32_MAX, m_idx = UINT32_MAX;
                int call_cnt = 0, inc_cnt = 0;
                bool ok = true;
                for (ValueId bvid : bd.insts) {
                    const Inst &bi = f.inst(bvid);
                    if (bi.op == Op::LoadSlot || bi.op == Op::Pop || bi.op == Op::Dup || bi.op == Op::IConst) {
                        continue;
                    }
                    if (bi.op == Op::LoadIndex && bi.operands.size() == 2 && f.inst(bi.operands[0]).op == Op::LoadSlot &&
                        f.inst(bi.operands[1]).op == Op::LoadSlot && f.inst(bi.operands[1]).imm_u32 == i_slot) {
                        arr_s = f.inst(bi.operands[0]).imm_u32;
                        continue;
                    }
                    if (bi.op == Op::CallMethod && bi.imm_int == 0 && bi.operands.size() == 1 && f.inst(bi.operands[0]).op == Op::LoadIndex) {
                        m_idx = bi.imm_u32;
                        call_cnt++;
                        continue;
                    }
                    if (bi.op == Op::IAdd && bi.operands.size() == 2 && f.inst(bi.operands[1]).op == Op::IConst && f.inst(bi.operands[1]).imm_int == 1) {
                        continue;
                    }
                    if (bi.op == Op::StoreSlot && bi.imm_u32 == i_slot && bi.operands.size() == 1 && f.inst(bi.operands[0]).op == Op::IAdd) {
                        inc_cnt++;
                        continue;
                    }
                    ok = false;
                    break;
                }
                if (!ok || call_cnt != 1 || inc_cnt != 1 || arr_s >= orig_slots || !slot_wt_alloca[arr_s]) {
                    continue;
                }
                const Block &oi = f.blocks[oinc_id];
                if (!oi.phis.empty() || oi.terminator == InvalidValue || f.inst(oi.terminator).op != Op::Jump || f.inst(oi.terminator).target0 != oh.id) {
                    continue;
                }
                int oinc_cnt = 0;
                bool o_ok = true;
                for (ValueId ovid : oi.insts) {
                    const Inst &oin = f.inst(ovid);
                    if (oin.op == Op::LoadSlot || oin.op == Op::Pop || oin.op == Op::Dup || oin.op == Op::IConst) {
                        continue;
                    }
                    if (oin.op == Op::IAdd && oin.operands.size() == 2 && f.inst(oin.operands[1]).op == Op::IConst && f.inst(oin.operands[1]).imm_int == 1) {
                        continue;
                    }
                    if (oin.op == Op::StoreSlot && oin.imm_u32 == ol.imm_u32 && oin.operands.size() == 1 && f.inst(oin.operands[0]).op == Op::IAdd) {
                        oinc_cnt++;
                        continue;
                    }
                    o_ok = false;
                    break;
                }
                if (!o_ok || oinc_cnt != 1) {
                    continue;
                }
                auto lmit = leaf_methods_by_name.find(m_idx);
                if (lmit == leaf_methods_by_name.end() || lmit->second.empty() || lmit->second.size() > 4) {
                    continue;
                }
                bool all_aos = true;
                for (const auto &c : lmit->second) {
                    if (c.aos_symbol.empty()) {
                        all_aos = false;
                        break;
                    }
                }
                if (!all_aos) {
                    continue;
                }
                const std::string bid = std::to_string(oh.id);
                const std::string ns = std::to_string(ihr.imm_int);
                line("  %aos_ptrs_" + bid + " = alloca [" + ns + " x ptr], align 8");
                line("  %aos_fields_" + bid + " = alloca [" + ns + " x [6 x i32]], align 8");
                line("  %aos_kinds_" + bid + " = alloca [" + ns + " x i8], align 8");
                aos_tick_loops[oh.id] = AosTickLoop{oh.id, exit_id, ol.imm_u32, arr_s, orhs.imm_int, ihr.imm_int, lmit->second};
            }
        }
        // cache ArrayObj begin and length for read-only IterArray locals in fast_no_stack functions
        std::unordered_set<uint32_t> iter_arr_slots;
        std::unordered_map<ValueId, uint32_t> iter_arr_def_slot;
        if (fast_no_stack && f.entry != InvalidBlock) {
            std::vector<uint32_t> sw(orig_slots, 0);
            std::vector<ValueId> sv(orig_slots, InvalidValue);
            std::vector<BlockId> sb(orig_slots, InvalidBlock);
            std::vector<bool> mutated(orig_slots, false);
            for (const Block &cb : f.blocks) {
                for (ValueId cvid : cb.insts) {
                    const Inst &ci = f.inst(cvid);
                    if ((ci.op == Op::StoreSlot || ci.op == Op::StoreImmSlot || ci.op == Op::StoreBImmSlot || ci.op == Op::StoreNSlot ||
                         ci.op == Op::StoreCSlot || ci.op == Op::CopySlot || ci.op == Op::StrAppendSlot) &&
                        ci.imm_u32 < orig_slots) {
                        sw[ci.imm_u32]++;
                        sb[ci.imm_u32] = cb.id;
                        sv[ci.imm_u32] = (ci.op == Op::StoreSlot && ci.operands.size() == 1) ? ci.operands[0] : InvalidValue;
                    }
                    if (ci.op == Op::StoreIndex && !ci.operands.empty() && f.inst(ci.operands[0]).op == Op::LoadSlot &&
                        f.inst(ci.operands[0]).imm_u32 < orig_slots) {
                        mutated[f.inst(ci.operands[0]).imm_u32] = true;
                    }
                }
            }
            for (uint32_t s = f.num_params; s < orig_slots; ++s) {
                if (sw[s] == 1 && sb[s] == f.entry && sv[s] != InvalidValue && !mutated[s] && f.inst(sv[s]).op == Op::IterArray) {
                    iter_arr_slots.insert(s);
                    iter_arr_def_slot[sv[s]] = s;
                    line("  %ia_beg_" + std::to_string(s) + " = alloca ptr");
                    line("  store ptr null, ptr %ia_beg_" + std::to_string(s));
                    line("  %ia_len_" + std::to_string(s) + " = alloca i64");
                    line("  store i64 0, ptr %ia_len_" + std::to_string(s));
                }
            }
        }
        if (lazy_1slot_gc) {
            line("  %lazy_gc_pushed = alloca i1");
            line("  store i1 false, ptr %lazy_gc_pushed");
        }
        if (p0_readonly_cache) {
            line("  %p0_hdr_ok = alloca i1");
            line("  store i1 false, ptr %p0_hdr_ok");
            line("  %p0_shape = alloca ptr");
            line("  %p0_fb = alloca ptr");
            for (uint32_t pn : p0_entry_props) {
                line("  %p0_prop_" + std::to_string(pn) + " = alloca i64");
            }
        }
        for (uint32_t s = 0; s < orig_slots; ++s) {
            if (s < orig_slots && slot_stack_str[s]) {
                std::string ss_id = std::to_string(s);
                line("  %ssb_" + ss_id + " = alloca [512 x i8], align 16");
                line("  %ssl_" + ss_id + " = alloca i64");
                line("  store i64 -1, ptr %ssl_" + ss_id);
                line("  %ssa_" + ss_id + " = alloca [16 x i64], align 16");
            }
            if (s < orig_slots && slot_stack_split[s]) {
                std::string sp_id = std::to_string(s);
                line("  %spp_" + sp_id + " = alloca [32 x ptr], align 16");
                line("  %spl_" + sp_id + " = alloca [32 x i64], align 16");
                line("  %spc_" + sp_id + " = alloca i64");
                line("  store i64 -1, ptr %spc_" + sp_id);
            }
            if (s < orig_slots && slot_str_slice[s]) {
                std::string sl_id = std::to_string(s);
                line("  %slp_" + sl_id + " = alloca ptr");
                line("  %sll_" + sl_id + " = alloca i64");
                line("  store i64 -1, ptr %sll_" + sl_id);
            }
            if (s < orig_slots && slot_unboxed_arr[s]) {
                if (const_int_arr_global.count(s)) {
                    continue;
                }
                std::string ss_id = std::to_string(s);
                const char *ety = slot_ua_is_i32[s] ? "i32" : "i64";
                line("  %uas_" + ss_id + " = alloca [64 x " + ety + "], align 16");
                line("  %uap_" + ss_id + " = alloca ptr");
                line("  store ptr %uas_" + ss_id + ", ptr %uap_" + ss_id);
                line("  %ual_" + ss_id + " = alloca i64");
                line("  store i64 0, ptr %ual_" + ss_id);
                line("  %uac_" + ss_id + " = alloca i64");
                line("  store i64 64, ptr %uac_" + ss_id);
            } else if (s < orig_slots && flat2d_adj_map.count(s)) {
                const auto &fi = flat2d_infos[flat2d_adj_map[s]];
                std::string id = std::to_string(s);
                const char *ety = fi.use_i32 ? "i32" : "i64";
                line("  %f2p_" + id + " = alloca ptr");
                line("  store ptr null, ptr %f2p_" + id);
                line("  %f2r_" + id + " = alloca i64");
                line("  store i64 0, ptr %f2r_" + id);
                line("  %f2c_" + id + " = alloca i64");
                line("  store i64 0, ptr %f2c_" + id);
                line("  %f2t_" + id + " = alloca [" + std::to_string(fi.degree) + " x " + ety + "], align 16");
                line("  %f2rl_" + id + " = alloca i64");
                line("  store i64 0, ptr %f2rl_" + id);
            } else if (s < orig_slots && flat2d_view_map.count(s)) {
                line("  %f2v_" + std::to_string(s) + " = alloca i64");
                line("  store i64 -1, ptr %f2v_" + std::to_string(s));
            } else if (s < orig_slots && flat2d_row_map.count(s)) {
                // backed by the flat 2D table and row length allocas
            } else if (slot_in_alloca[s]) {
                const char *ty = llvm_ty_for(slot_alloca_ty[s]);
                line("  %slot_" + std::to_string(s) + " = alloca " + ty);
                if (slot_alloca_ty[s] == Ty::Int48) {
                    line("  store i64 0, ptr %slot_" + std::to_string(s));
                } else if (slot_alloca_ty[s] == Ty::Float) {
                    line("  store double 0.0, ptr %slot_" + std::to_string(s));
                } else if (slot_alloca_ty[s] == Ty::Bool) {
                    line("  store i1 false, ptr %slot_" + std::to_string(s));
                } else {
                    line("  store i64 " + std::to_string(nb.none_tag) + ", ptr %slot_" + std::to_string(s));
                }
            } else if (slot_wt_alloca[s]) {
                line("  %slot_" + std::to_string(s) + " = alloca i64");
                line("  store i64 " + std::to_string(nb.none_tag) + ", ptr %slot_" + std::to_string(s));
            }
        }
        for (const Block &b : f.blocks) {
            for (ValueId pvid : b.phis) {
                const char *ty = llvm_ty_for(f.inst(pvid).type);
                line("  %phi_" + std::to_string(pvid) + " = alloca " + ty);
            }
        }

        // Reserve VM stack headroom
        if (!fast_no_stack && !lazy_1slot_gc && !minimal_entry_) {
            std::string endp_ptr = tmp("rep");
            std::string capp_ptr = tmp("rcp");
            std::string endp = tmp("re");
            std::string capp = tmp("rc");
            std::string need = tmp("rn");
            std::string ok = tmp("rok");
            line("  " + endp_ptr + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
            line("  " + capp_ptr + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackCapacityOff));
            line("  " + endp + " = load ptr, ptr " + endp_ptr);
            line("  " + capp + " = load ptr, ptr " + capp_ptr);
            line("  " + need + " = getelementptr i64, ptr " + endp + ", i64 " + std::to_string(reserve_slots));
            line("  " + ok + " = icmp ult ptr " + need + ", " + capp);
            line("  br i1 " + ok + ", label %entry_ready, label %entry_reserve, !prof !7");
            line("entry_reserve:");
            line("  call void @jit_reserve(ptr %vm, i32 " + std::to_string(reserve_slots) + ") #0");
            {
                std::string bp = tmp("bp"), bv = tmp("bv"), bc = tmp("bc");
                std::string ok_lbl = "ok_" + std::to_string(tmp_id_++);
                line("  " + bp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMJitBailOff));
                line("  " + bv + " = load i8, ptr " + bp);
                line("  " + bc + " = icmp ne i8 " + bv + ", 0");
                line("  br i1 " + bc + ", label %entry_bail, label %" + ok_lbl);
                line(ok_lbl + ":");
            }
            line("  br label %entry_ready");
            line("entry_bail:");
            if (!is_fast_call) {
                line("  ret void");
            } else {
                line("  ret i64 0");
            }
            line("entry_ready:");
        }

        // load current frame slot base
        if (!is_fast_call) {
            std::string ff_ptr = tmp("ffp");
            std::string ff = tmp("ff");
            std::string topf = tmp("topf");
            std::string sbp = tmp("sbp");
            line("  " + ff_ptr + " = getelementptr i8, ptr %vm, i64 " + std::to_string(FramesFinishOff));
            line("  " + ff + " = load ptr, ptr " + ff_ptr);
            line("  " + topf + " = getelementptr i8, ptr " + ff + ", i64 " + std::to_string(-FrameSize));
            line("  " + sbp + " = getelementptr i8, ptr " + topf + ", i64 " + std::to_string(SlotBaseOff));
            line("  %sb_idx = load i64, ptr " + sbp);
            line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
            // copy parameter values from the VM frame
            for (uint32_t s = 0; s < f.num_params && s < num_slots; ++s) {
                if (slot_wt_alloca[s]) {
                    std::string pp = tmp("pp"), pv = tmp("pv");
                    line("  " + pp + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(s) + ")");
                    line("  " + pv + " = load i64, ptr " + pp);
                    line("  store i64 " + pv + ", ptr %slot_" + std::to_string(s));
                }
            }
        } else if (fast_no_stack || lazy_1slot_gc) {
            // fast-call entry with no VM stack traffic
            for (uint32_t s = 0; s < f.num_params && s < orig_slots; ++s) {
                if (slot_in_alloca[s] || slot_wt_alloca[s]) {
                    line("  store i64 %arg_" + std::to_string(s) + ", ptr %slot_" + std::to_string(s));
                }
            }
        } else {
            // fast-call entry using the top of the VM stack
            std::string bgp = tmp("fbgp"), edp = tmp("fedp"), bg = tmp("fbg"), ed = tmp("fed");
            std::string bgi = tmp("fbgi"), edi = tmp("fedi"), df = tmp("fdf");
            line("  " + bgp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackStartOff));
            line("  " + edp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
            line("  " + bg + " = load ptr, ptr " + bgp);
            line("  " + ed + " = load ptr, ptr " + edp);
            line("  " + bgi + " = ptrtoint ptr " + bg + " to i64");
            line("  " + edi + " = ptrtoint ptr " + ed + " to i64");
            line("  " + df + " = sub i64 " + edi + ", " + bgi);
            line("  %sb_idx = lshr i64 " + df + ", 3");
            if (compact_fast_gc_slots) {
                for (uint32_t s = 0; s < f.num_params && s < orig_slots; ++s) {
                    if (slot_in_alloca[s]) {
                        line("  store i64 %arg_" + std::to_string(s) + ", ptr %slot_" + std::to_string(s));
                    }
                }
                for (uint32_t s = 0; s < num_slots; ++s) {
                    std::string ep = tmp("fsp");
                    line("  " + ep + " = getelementptr i64, ptr " + ed + ", i64 " + std::to_string(s));
                    line("  store i64 " + std::to_string(nb.none_tag) + ", ptr " + ep);
                }
            } else {
                for (uint32_t s = 0; s < num_slots; ++s) {
                    if (s < f.num_params && raw_int48_params) {
                        line("  store i64 %arg_" + std::to_string(s) + ", ptr %slot_" + std::to_string(s));
                        std::string ep = tmp("fsp");
                        line("  " + ep + " = getelementptr i64, ptr " + ed + ", i64 " + std::to_string(s));
                        line("  store i64 " + std::to_string(nb.none_tag) + ", ptr " + ep);
                        continue;
                    }
                    if (s >= f.num_params && slot_in_alloca[s]) {
                        continue;
                    }
                    std::string ep = tmp("fsp");
                    line("  " + ep + " = getelementptr i64, ptr " + ed + ", i64 " + std::to_string(s));
                    if (s < f.num_params) {
                        std::string arg_name = "%arg_" + std::to_string(s);
                        line("  store i64 " + arg_name + ", ptr " + ep);
                        if (slot_wt_alloca[s]) {
                            line("  store i64 " + arg_name + ", ptr %slot_" + std::to_string(s));
                        }
                    } else {
                        line("  store i64 " + std::to_string(nb.none_tag) + ", ptr " + ep);
                    }
                }
            }
            std::string ned = tmp("fned");
            line("  " + ned + " = getelementptr i64, ptr " + ed + ", i64 " + std::to_string(num_slots));
            line("  store ptr " + ned + ", ptr " + edp);
        }
        if (can_emit_int_fast) {
            std::string guard = "";
            for (uint32_t p = 0; p < f.num_params; ++p) {
                std::string is_i = tmp("ifi");
                line("  " + is_i + " = call i1 @nb_is_int(i64 %arg_" + std::to_string(p) + ")");
                if (guard.empty()) {
                    guard = is_i;
                } else {
                    std::string g2 = tmp("ifg");
                    line("  " + g2 + " = and i1 " + guard + ", " + is_i);
                    guard = g2;
                }
            }
            line("  br i1 " + guard + ", label %int_fast, label %b" + std::to_string(f.entry) + ", !prof !7");
            line("int_fast:");
            std::vector<std::string> if_arg(f.num_params);
            for (uint32_t p = 0; p < f.num_params; ++p) {
                if_arg[p] = tmp("ifu");
                line("  " + if_arg[p] + " = call i64 @nb_unbox_int(i64 %arg_" + std::to_string(p) + ")");
            }
            std::vector<std::string> if_val(f.insts.size());
            const Block &eb = f.blocks[f.entry];
            for (ValueId vid : eb.insts) {
                const Inst &in = f.inst(vid);
                switch (in.op) {
                    case Op::LoadSlot:
                        if_val[vid] = if_arg[in.imm_u32];
                        break;
                    case Op::IConst:
                        if_val[vid] = std::to_string(in.imm_int);
                        break;
                    case Op::LoadGlobal:
                        if_val[vid] = std::to_string(global_const_ints.at(in.imm_u32));
                        break;
                    case Op::DynAdd:
                    case Op::DynSub:
                    case Op::DynMul: {
                        const std::string &a = if_val[in.operands[0]];
                        const std::string &b = if_val[in.operands[1]];
                        std::string rv = tmp("ifrv"), ovf;
                        if (in.op == Op::DynMul) {
                            std::string pr = tmp("ifpr"), ov64 = tmp("ifo64"), sh = tmp("ifsh"), as = tmp("ifas"), ov48 = tmp("ifo48");
                            line("  " + pr + " = call { i64, i1 } @llvm.smul.with.overflow.i64(i64 " + a + ", i64 " + b + ")");
                            line("  " + rv + " = extractvalue { i64, i1 } " + pr + ", 0");
                            line("  " + ov64 + " = extractvalue { i64, i1 } " + pr + ", 1");
                            line("  " + sh + " = shl i64 " + rv + ", 16");
                            line("  " + as + " = ashr i64 " + sh + ", 16");
                            line("  " + ov48 + " = icmp ne i64 " + as + ", " + rv);
                            ovf = tmp("ifov");
                            line("  " + ovf + " = or i1 " + ov64 + ", " + ov48);
                        } else {
                            const char *opn = (in.op == Op::DynAdd) ? "add" : "sub";
                            line("  " + rv + " = " + std::string(opn) + " i64 " + a + ", " + b);
                            std::string sh = tmp("ifsh"), as = tmp("ifas");
                            line("  " + sh + " = shl i64 " + rv + ", 16");
                            line("  " + as + " = ashr i64 " + sh + ", 16");
                            ovf = tmp("ifov");
                            line("  " + ovf + " = icmp ne i64 " + as + ", " + rv);
                        }
                        std::string l_ok = "ifok_" + std::to_string(tmp_id_++);
                        line("  br i1 " + ovf + ", label %b" + std::to_string(f.entry) + ", label %" + l_ok + ", !prof !8");
                        line(l_ok + ":");
                        if_val[vid] = rv;
                        break;
                    }
                    case Op::DynMod:
                    case Op::IMod: {
                        const std::string &a = if_val[in.operands[0]];
                        const std::string &b = if_val[in.operands[1]];
                        int64_t mod_c = 0;
                        const Inst &bi = f.inst(in.operands[1]);
                        if (bi.op == Op::IConst) {
                            mod_c = bi.imm_int;
                        } else if (bi.op == Op::LoadGlobal && global_const_ints.count(bi.imm_u32)) {
                            mod_c = global_const_ints.at(bi.imm_u32);
                        }
                        if (mod_c == 2147483647LL) {
                            std::string nn = tmp("ifnn");
                            std::string l_pos = "ifmp_" + std::to_string(tmp_id_++);
                            std::string l_neg = "ifmn_" + std::to_string(tmp_id_++);
                            std::string l_join = "ifmj_" + std::to_string(tmp_id_++);
                            line("  " + nn + " = icmp sge i64 " + a + ", 0");
                            line("  br i1 " + nn + ", label %" + l_pos + ", label %" + l_neg + ", !prof !7");
                            line(l_pos + ":");
                            std::string lo1 = tmp("ifl1"), hi1 = tmp("ifh1"), t1 = tmp("ift1");
                            std::string lo2 = tmp("ifl2"), hi2 = tmp("ifh2"), t2 = tmp("ift2");
                            std::string ism = tmp("ifim"), rp = tmp("ifrp");
                            line("  " + lo1 + " = and i64 " + a + ", 2147483647");
                            line("  " + hi1 + " = lshr i64 " + a + ", 31");
                            line("  " + t1 + " = add nuw nsw i64 " + lo1 + ", " + hi1);
                            line("  " + lo2 + " = and i64 " + t1 + ", 2147483647");
                            line("  " + hi2 + " = lshr i64 " + t1 + ", 31");
                            line("  " + t2 + " = add nuw nsw i64 " + lo2 + ", " + hi2);
                            line("  " + ism + " = icmp eq i64 " + t2 + ", 2147483647");
                            line("  " + rp + " = select i1 " + ism + ", i64 0, i64 " + t2);
                            line("  br label %" + l_join);
                            line(l_neg + ":");
                            std::string rn = tmp("ifrn");
                            line("  " + rn + " = srem i64 " + a + ", 2147483647");
                            line("  br label %" + l_join);
                            line(l_join + ":");
                            std::string rm = tmp("ifrm");
                            line("  " + rm + " = phi i64 [ " + rp + ", %" + l_pos + " ], [ " + rn + ", %" + l_neg + " ]");
                            if_val[vid] = rm;
                        } else {
                            std::string z = tmp("ifz"), l_nz = "ifnz_" + std::to_string(tmp_id_++);
                            line("  " + z + " = icmp eq i64 " + b + ", 0");
                            line("  br i1 " + z + ", label %b" + std::to_string(f.entry) + ", label %" + l_nz + ", !prof !8");
                            line(l_nz + ":");
                            std::string rm = tmp("ifrm");
                            line("  " + rm + " = srem i64 " + a + ", " + b);
                            if_val[vid] = rm;
                        }
                        break;
                    }
                    case Op::IAdd:
                        if_val[vid] = tmp("ifa");
                        line("  " + if_val[vid] + " = add i64 " + if_val[in.operands[0]] + ", " + if_val[in.operands[1]]);
                        break;
                    case Op::ISub:
                        if_val[vid] = tmp("ifs");
                        line("  " + if_val[vid] + " = sub i64 " + if_val[in.operands[0]] + ", " + if_val[in.operands[1]]);
                        break;
                    case Op::IMul:
                        if_val[vid] = tmp("ifm");
                        line("  " + if_val[vid] + " = mul i64 " + if_val[in.operands[0]] + ", " + if_val[in.operands[1]]);
                        break;
                    case Op::IAnd:
                        if_val[vid] = tmp("ifan");
                        line("  " + if_val[vid] + " = and i64 " + if_val[in.operands[0]] + ", " + if_val[in.operands[1]]);
                        break;
                    case Op::IOr:
                        if_val[vid] = tmp("ifor");
                        line("  " + if_val[vid] + " = or i64 " + if_val[in.operands[0]] + ", " + if_val[in.operands[1]]);
                        break;
                    case Op::IXor:
                        if_val[vid] = tmp("ifxo");
                        line("  " + if_val[vid] + " = xor i64 " + if_val[in.operands[0]] + ", " + if_val[in.operands[1]]);
                        break;
                    case Op::IShl:
                        if_val[vid] = tmp("ifsl");
                        line("  " + if_val[vid] + " = shl i64 " + if_val[in.operands[0]] + ", " + if_val[in.operands[1]]);
                        break;
                    case Op::IShr:
                        if_val[vid] = tmp("ifsr");
                        line("  " + if_val[vid] + " = ashr i64 " + if_val[in.operands[0]] + ", " + if_val[in.operands[1]]);
                        break;
                    case Op::INeg:
                        if_val[vid] = tmp("ifng");
                        line("  " + if_val[vid] + " = sub i64 0, " + if_val[in.operands[0]]);
                        break;
                    default:
                        break;
                }
            }
            const ValueId ret_op = f.inst(eb.terminator).operands[0];
            std::string rbx = tmp("ifbx");
            line("  " + rbx + " = call i64 @nb_box_int(i64 " + if_val[ret_op] + ")");
            line("  ret i64 " + rbx);
        } else {
            line("  br label %b" + std::to_string(f.entry));
        }

        // Shared error bail block
        line("error_bail:");
        emit_ua_cleanup();
        if (!is_fast_call) {
            line("  ret void");
        } else if (fast_no_stack) {
            line("  ret i64 0");
        } else if (lazy_1slot_gc) {
            std::string lp = tmp("elgp");
            std::string l_pop = "elgpop_" + std::to_string(tmp_id_++);
            std::string l_ret = "elgret_" + std::to_string(tmp_id_++);
            line("  " + lp + " = load i1, ptr %lazy_gc_pushed");
            line("  br i1 " + lp + ", label %" + l_pop + ", label %" + l_ret);
            line(l_pop + ":");
            std::string edp = tmp("elgedp"), ed = tmp("elged"), ed1 = tmp("elged1");
            line("  " + edp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
            line("  " + ed + " = load ptr, ptr " + edp);
            line("  " + ed1 + " = getelementptr i64, ptr " + ed + ", i64 -1");
            line("  store ptr " + ed1 + ", ptr " + edp);
            line("  br label %" + l_ret);
            line(l_ret + ":");
            line("  ret i64 0");
        } else {
            line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 0)");
            line("  ret i64 0");
        }

        // emit a shutdown poll inside loops without an opaque call
        auto emit_backedge_poll = [&]() {
            std::string c0 = tmp("pc0");
            std::string c1 = tmp("pc1");
            std::string m = tmp("pcm");
            std::string chk = tmp("pcc");
            std::string l_poll = "poll_" + std::to_string(tmp_id_++);
            std::string l_cont = "pcont_" + std::to_string(tmp_id_++);
            line("  " + c0 + " = load i32, ptr %poll_ctr");
            line("  " + c1 + " = add i32 " + c0 + ", 1");
            line("  store i32 " + c1 + ", ptr %poll_ctr");
            line("  " + m + " = and i32 " + c1 + ", 4095");
            line("  " + chk + " = icmp eq i32 " + m + ", 0");
            line("  br i1 " + chk + ", label %" + l_poll + ", label %" + l_cont + ", !prof !8");
            line(l_poll + ":");
            std::string sfp_ptr = tmp("sfpp");
            std::string sfp = tmp("sfp");
            std::string sfv = tmp("sfv");
            std::string sfc = tmp("sfc");
            std::string l_bail = "pbail_" + std::to_string(tmp_id_++);
            line("  " + sfp_ptr + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(VMAotShutdownFlagOff));
            line("  " + sfp + " = load ptr, ptr " + sfp_ptr + ", !tbaa !4");
            line("  " + sfv + " = load atomic i8, ptr " + sfp + " monotonic, align 1");
            line("  " + sfc + " = icmp ne i8 " + sfv + ", 0");
            line("  br i1 " + sfc + ", label %" + l_bail + ", label %" + l_cont + ", !prof !8");
            line(l_bail + ":");
            std::string bp = tmp("pbp");
            line("  " + bp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(VMJitBailOff));
            line("  store i8 1, ptr " + bp);
            line("  br label %error_bail");
            line(l_cont + ":");
        };

        // write incoming phi values for an edge
        auto emit_phi_stores = [&](BlockId from_bid, BlockId to_bid) {
            if (to_bid < 0 || static_cast<size_t>(to_bid) >= f.blocks.size()) {
                return;
            }
            const Block &tb = f.blocks[to_bid];
            if (tb.phis.empty()) {
                return;
            }
            size_t pred_pos = SIZE_MAX;
            for (size_t i = 0; i < tb.preds.size(); ++i) {
                if (tb.preds[i] == from_bid) {
                    pred_pos = i;
                    break;
                }
            }
            if (pred_pos == SIZE_MAX) {
                return;
            }
            for (ValueId pvid : tb.phis) {
                const Inst &phi = f.inst(pvid);
                ValueId src = InvalidValue;
                // prefer operands defined in the source block
                for (ValueId op : phi.operands) {
                    if (op >= 0 && static_cast<size_t>(op) < def_blk.size() && def_blk[op] == from_bid) {
                        src = op;
                        break;
                    }
                }
                if (src == InvalidValue && pred_pos < phi.operands.size()) {
                    src = phi.operands[pred_pos];
                }
                if (src == InvalidValue) {
                    continue;
                }
                const Ty dst_ty = phi.type;
                std::string val;
                if (dst_ty == Ty::Int48) {
                    val = as_i64(src);
                } else if (dst_ty == Ty::Float) {
                    val = as_f64(src);
                } else if (dst_ty == Ty::Bool) {
                    val = as_i1(src);
                } else {
                    val = as_boxed(src);
                }
                line("  store " + std::string(llvm_ty_for(dst_ty)) + " " + val + ", ptr %phi_" + std::to_string(pvid));
            }
        };

        // Emit each basic block
        std::unordered_set<BlockId> skip_blocks;
        for (const Block &b : f.blocks) {
            if (skip_blocks.count(b.id)) {
                continue;
            }
            if (aot_unroll_loop[b.id]) {
                line("latch_b" + std::to_string(b.id) + ":");
                line("  br label %b" + std::to_string(b.id) + ", !llvm.loop " + unroll_loop_md[b.id]);
            }
            block_ua_raw.clear();
            line("b" + std::to_string(b.id) + ":");
            if (auto alit = aos_tick_loops.find(b.id); alit != aos_tick_loops.end()) {
                const auto &al = alit->second;
                const std::string id = std::to_string(al.outer_hdr);
                const std::string ns = std::to_string(al.N);
                const std::string ts = std::to_string(al.T);
                const std::string l_orig = "aos_orig_" + id;
                const std::string l_chk = "aos_chk_" + id;
                const std::string l_cin_h = "aos_ch_" + id;
                const std::string l_cin_b = "aos_cb_" + id;
                const std::string l_t_h = "aos_th_" + id;
                const std::string l_i_h = "aos_ih_" + id;
                const std::string l_i_b = "aos_ib_" + id;
                const std::string l_i_latch = "aos_il_" + id;
                const std::string l_t_inc = "aos_ti_" + id;
                const std::string l_cout_h = "aos_oh_" + id;
                const std::string l_cout_b = "aos_ob_" + id;
                const std::string l_done = "aos_dn_" + id;
                // enter the AoS path only when layouts are warmed and t is below T
                std::string tv0 = tmp("aost0"), tlt0 = tmp("aostl"), all_ok = tlt0;
                line("  " + tv0 + " = load i64, ptr %slot_" + std::to_string(al.t_slot));
                line("  " + tlt0 + " = icmp slt i64 " + tv0 + ", " + ts);
                for (size_t ci = 0; ci < al.cands.size(); ++ci) {
                    std::string lv = tmp("aosl"), nn = tmp("aosnn"), nxt = tmp("aosok");
                    line("  " + lv + " = load ptr, ptr @" + al.cands[ci].symbol + "_lay, !tbaa !4");
                    line("  " + nn + " = icmp ne ptr " + lv + ", null");
                    line("  " + nxt + " = and i1 " + all_ok + ", " + nn);
                    all_ok = nxt;
                }
                std::string av = tmp("aosa"), ah = tmp("aosah");
                line("  " + av + " = load i64, ptr %slot_" + std::to_string(al.arr_slot));
                line("  " + ah + " = call i1 @nb_is_heap(i64 " + av + ")");
                std::string aok = tmp("aosaok");
                line("  " + aok + " = and i1 " + all_ok + ", " + ah);
                line("  br i1 " + aok + ", label %" + l_chk + ", label %" + l_orig);
                line(l_chk + ":");
                std::string ap = tmp("aosap"), attp = tmp("aostp"), att = tmp("aostt"), aia = tmp("aosia");
                std::string abp = tmp("aosabp"), aep = tmp("aosaep"), abg = tmp("aosbg"), aed = tmp("aosed");
                std::string abi = tmp("aosbi"), aei = tmp("aosei"), adf = tmp("aosdf"), aln = tmp("aosln"), alok = tmp("aoslok"), achk = tmp("aosck");
                line("  " + ap + " = call ptr @nb_heap_ptr(i64 " + av + ")");
                line("  " + attp + " = getelementptr inbounds i8, ptr " + ap + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                line("  " + att + " = load i8, ptr " + attp + ", !tbaa !5");
                line("  " + aia + " = icmp eq i8 " + att + ", " + std::to_string(tag._array));
                line("  " + abp + " = getelementptr inbounds i8, ptr " + ap + ", i64 " + std::to_string(ArrayVecStartOff));
                line("  " + aep + " = getelementptr inbounds i8, ptr " + ap + ", i64 " + std::to_string(ArrayVecFinishOff));
                line("  " + abg + " = load ptr, ptr " + abp + ", !tbaa !5");
                line("  " + aed + " = load ptr, ptr " + aep + ", !tbaa !5");
                line("  " + abi + " = ptrtoint ptr " + abg + " to i64");
                line("  " + aei + " = ptrtoint ptr " + aed + " to i64");
                line("  " + adf + " = sub i64 " + aei + ", " + abi);
                line("  " + aln + " = lshr i64 " + adf + ", 3");
                line("  " + alok + " = icmp uge i64 " + aln + ", " + ns);
                line("  " + achk + " = and i1 " + aia + ", " + alok);
                std::string ci_idx = tmp("aosci"), ti_idx = tmp("aosti"), ii_idx = tmp("aosii"), co_idx = tmp("aosco");
                line("  br i1 " + achk + ", label %" + l_cin_h + ", label %" + l_orig);
                // copy in and validate loop
                line(l_cin_h + ":");
                line("  " + ci_idx + " = phi i64 [ 0, %" + l_chk + " ], [ %aos_cn_" + id + ", %aos_cok_" + id + " ]");
                std::string cdone = tmp("aoscd");
                line("  " + cdone + " = icmp ult i64 " + ci_idx + ", " + ns);
                line("  br i1 " + cdone + ", label %" + l_cin_b + ", label %" + l_t_h);
                line(l_cin_b + ":");
                std::string ep = tmp("aosep"), ev = tmp("aosev"), eh = tmp("aoseh");
                std::string l_chp = "aos_chp_" + id;
                line("  " + ep + " = getelementptr inbounds i64, ptr " + abg + ", i64 " + ci_idx);
                line("  " + ev + " = load i64, ptr " + ep + ", !tbaa !6");
                line("  " + eh + " = call i1 @nb_is_heap(i64 " + ev + ")");
                line("  br i1 " + eh + ", label %" + l_chp + ", label %" + l_orig);
                line(l_chp + ":");
                std::string ip = tmp("aosip"), ittp = tmp("aositp"), itt = tmp("aositt"), ici = tmp("aosici");
                std::string l_clay = "aos_cly_" + id;
                line("  " + ip + " = call ptr @nb_heap_ptr(i64 " + ev + ")");
                line("  " + ittp + " = getelementptr inbounds i8, ptr " + ip + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                line("  " + itt + " = load i8, ptr " + ittp + ", !tbaa !5");
                line("  " + ici + " = icmp eq i8 " + itt + ", " + std::to_string(static_cast<int>(ValueTag::ClassInstance)));
                line("  br i1 " + ici + ", label %" + l_clay + ", label %" + l_orig);
                line(l_clay + ":");
                std::string ilp = tmp("aosilp"), ilay = tmp("aosily");
                line("  " + ilp + " = getelementptr inbounds i8, ptr " + ip + ", i64 " + std::to_string(ClassInstanceLayoutOff));
                line("  " + ilay + " = load ptr, ptr " + ilp + ", !tbaa !5");
                std::string l_cok = "aos_cok_" + id;
                for (size_t ci = 0; ci < al.cands.size(); ++ci) {
                    const auto &cand = al.cands[ci];
                    const std::string l_match = "aos_cm_" + id + "_" + std::to_string(ci);
                    const std::string l_next = (ci + 1 < al.cands.size()) ? ("aos_cnxt_" + id + "_" + std::to_string(ci)) : l_orig;
                    std::string gl = tmp("aosgl"), eq = tmp("aoseq");
                    line("  " + gl + " = load ptr, ptr @" + cand.symbol + "_lay, !tbaa !4");
                    line("  " + eq + " = icmp eq ptr " + ilay + ", " + gl);
                    line("  br i1 " + eq + ", label %" + l_match + ", label %" + l_next);
                    line(l_match + ":");
                    std::string fbase = tmp("aosfb"), comb;
                    line("  " + fbase + " = getelementptr inbounds i8, ptr " + ip + ", i64 " + std::to_string(ClassInstanceInlineFieldsOff));
                    std::vector<std::string> uvals(cand.aos_num_fields);
                    for (uint32_t fi = 0; fi < cand.aos_num_fields; ++fi) {
                        std::string ffp = tmp("aosfp"), fv = tmp("aosfv"), fu = tmp("aosfu");
                        line("  " + ffp + " = getelementptr inbounds i64, ptr " + fbase + ", i64 " + std::to_string(fi));
                        line("  " + fv + " = load i64, ptr " + ffp + ", !tbaa !6");
                        line("  " + fu + " = sub i64 " + fv + ", " + std::to_string(nb.int_tag));
                        uvals[fi] = fu;
                        if (comb.empty()) {
                            comb = fu;
                        } else {
                            std::string nx = tmp("aosor");
                            line("  " + nx + " = or i64 " + comb + ", " + fu);
                            comb = nx;
                        }
                    }
                    std::string fok = tmp("aosfok"), l_cp = "aos_cp_" + id + "_" + std::to_string(ci);
                    line("  " + fok + " = icmp ule i64 " + comb + ", " + std::to_string(cand.aos_fast_max));
                    line("  br i1 " + fok + ", label %" + l_cp + ", label %" + l_orig);
                    line(l_cp + ":");
                    for (uint32_t fi = 0; fi < cand.aos_num_fields; ++fi) {
                        std::string v32 = tmp("aosv32"), dstp = tmp("aosdp");
                        line("  " + v32 + " = trunc i64 " + uvals[fi] + " to i32");
                        line(
                            "  " + dstp + " = getelementptr inbounds [" + ns + " x [6 x i32]], ptr %aos_fields_" + id + ", i64 0, i64 " + ci_idx + ", i64 " +
                            std::to_string(fi)
                        );
                        line("  store i32 " + v32 + ", ptr " + dstp);
                    }
                    std::string pp = tmp("aospp"), kp = tmp("aoskp");
                    line("  " + pp + " = getelementptr inbounds [" + ns + " x ptr], ptr %aos_ptrs_" + id + ", i64 0, i64 " + ci_idx);
                    line("  store ptr " + ip + ", ptr " + pp);
                    line("  " + kp + " = getelementptr inbounds [" + ns + " x i8], ptr %aos_kinds_" + id + ", i64 0, i64 " + ci_idx);
                    line("  store i8 " + std::to_string(ci) + ", ptr " + kp);
                    line("  br label %" + l_cok);
                    if (ci + 1 < al.cands.size()) {
                        line(l_next + ":");
                    }
                }
                line(l_cok + ":");
                line("  %aos_cn_" + id + " = add nuw nsw i64 " + ci_idx + ", 1");
                line("  br label %" + l_cin_h);
                // hot flat i32 AoS loop
                line(l_t_h + ":");
                line("  " + ti_idx + " = load i64, ptr %slot_" + std::to_string(al.t_slot));
                std::string tcond = tmp("aostc");
                line("  " + tcond + " = icmp slt i64 " + ti_idx + ", " + ts);
                line("  br i1 " + tcond + ", label %" + l_i_h + ", label %" + l_cout_h);
                line(l_i_h + ":");
                line("  " + ii_idx + " = phi i64 [ 0, %" + l_t_h + " ], [ %aos_in_" + id + ", %" + l_i_latch + " ]");
                std::string icond = tmp("aosic");
                line("  " + icond + " = icmp ult i64 " + ii_idx + ", " + ns);
                line("  br i1 " + icond + ", label %" + l_i_b + ", label %" + l_t_inc);
                line(l_i_b + ":");
                std::string kp2 = tmp("aoskp"), kv = tmp("aoskv"), fp2 = tmp("aosf");
                line("  " + kp2 + " = getelementptr inbounds [" + ns + " x i8], ptr %aos_kinds_" + id + ", i64 0, i64 " + ii_idx);
                line("  " + kv + " = load i8, ptr " + kp2);
                line("  " + fp2 + " = getelementptr inbounds [" + ns + " x [6 x i32]], ptr %aos_fields_" + id + ", i64 0, i64 " + ii_idx + ", i64 0");
                if (al.cands.size() == 1) {
                    line("  call void @" + al.cands[0].aos_symbol + "(ptr " + fp2 + ")");
                    line("  br label %" + l_i_latch);
                } else {
                    std::string sw = "  switch i8 " + kv + ", label %" + l_i_latch + " [";
                    for (size_t ci = 0; ci < al.cands.size(); ++ci) {
                        sw += " i8 " + std::to_string(ci) + ", label %aos_sw_" + id + "_" + std::to_string(ci);
                    }
                    sw += " ]";
                    line(sw);
                    for (size_t ci = 0; ci < al.cands.size(); ++ci) {
                        line("aos_sw_" + id + "_" + std::to_string(ci) + ":");
                        line("  call void @" + al.cands[ci].aos_symbol + "(ptr " + fp2 + ")");
                        line("  br label %" + l_i_latch);
                    }
                }
                line(l_i_latch + ":");
                line("  %aos_in_" + id + " = add nuw nsw i64 " + ii_idx + ", 1");
                if (al.N % 4 == 0 && al.N >= 32) {
                    std::string md_id = "!" + std::to_string(100 + obj_site_id_++);
                    module_globals_.push_back(md_id + " = distinct !{" + md_id + ", !11}");
                    line("  br label %" + l_i_h + ", !llvm.loop " + md_id);
                } else {
                    line("  br label %" + l_i_h);
                }
                line(l_t_inc + ":");
                emit_backedge_poll();
                line("  %aos_tn_" + id + " = add nsw i64 " + ti_idx + ", 1");
                line("  store i64 %aos_tn_" + id + ", ptr %slot_" + std::to_string(al.t_slot));
                line("  br label %" + l_t_h);
                // copy out loop
                line(l_cout_h + ":");
                line("  " + co_idx + " = phi i64 [ 0, %" + l_t_h + " ], [ %aos_on_" + id + ", %aos_odn_" + id + " ]");
                std::string ocond = tmp("aosoc");
                line("  " + ocond + " = icmp ult i64 " + co_idx + ", " + ns);
                line("  br i1 " + ocond + ", label %" + l_cout_b + ", label %" + l_done);
                line(l_cout_b + ":");
                std::string pp3 = tmp("aospp"), ip3 = tmp("aosip"), kp3 = tmp("aoskp"), kv3 = tmp("aoskv");
                line("  " + pp3 + " = getelementptr inbounds [" + ns + " x ptr], ptr %aos_ptrs_" + id + ", i64 0, i64 " + co_idx);
                line("  " + ip3 + " = load ptr, ptr " + pp3);
                line("  " + kp3 + " = getelementptr inbounds [" + ns + " x i8], ptr %aos_kinds_" + id + ", i64 0, i64 " + co_idx);
                line("  " + kv3 + " = load i8, ptr " + kp3);
                std::string osw = "  switch i8 " + kv3 + ", label %aos_odn_" + id + " [";
                for (size_t ci = 0; ci < al.cands.size(); ++ci) {
                    osw += " i8 " + std::to_string(ci) + ", label %aos_osw_" + id + "_" + std::to_string(ci);
                }
                osw += " ]";
                line(osw);
                for (size_t ci = 0; ci < al.cands.size(); ++ci) {
                    line("aos_osw_" + id + "_" + std::to_string(ci) + ":");
                    std::string fbase = tmp("aosfb");
                    line("  " + fbase + " = getelementptr inbounds i8, ptr " + ip3 + ", i64 " + std::to_string(ClassInstanceInlineFieldsOff));
                    for (uint32_t fi = 0; fi < al.cands[ci].aos_num_fields; ++fi) {
                        std::string srcp = tmp("aosp"), v32 = tmp("aosv"), v64 = tmp("aosz"), bx = tmp("aosbx"), ffp = tmp("aosfp");
                        line(
                            "  " + srcp + " = getelementptr inbounds [" + ns + " x [6 x i32]], ptr %aos_fields_" + id + ", i64 0, i64 " + co_idx + ", i64 " +
                            std::to_string(fi)
                        );
                        line("  " + v32 + " = load i32, ptr " + srcp);
                        line("  " + v64 + " = zext i32 " + v32 + " to i64");
                        line("  " + bx + " = or i64 " + v64 + ", " + std::to_string(nb.int_tag));
                        line("  " + ffp + " = getelementptr inbounds i64, ptr " + fbase + ", i64 " + std::to_string(fi));
                        line("  store i64 " + bx + ", ptr " + ffp + ", !tbaa !6");
                    }
                    line("  br label %aos_odn_" + id);
                }
                line("aos_odn_" + id + ":");
                line("  %aos_on_" + id + " = add nuw nsw i64 " + co_idx + ", 1");
                line("  br label %" + l_cout_h);
                line(l_done + ":");
                line("  store i64 " + ts + ", ptr %slot_" + std::to_string(al.t_slot));
                line("  br label %b" + std::to_string(al.exit_blk));
                line(l_orig + ":");
            }

            // load phi values from allocas
            for (ValueId pvid : b.phis) {
                const Ty pty = f.inst(pvid).type;
                std::string r = tmp("p");
                line("  " + r + " = load " + std::string(llvm_ty_for(pty)) + ", ptr %phi_" + std::to_string(pvid));
                vname[pvid] = r;
            }

            // find JSON.parse and JSON.stringify wrapper functions
            uint32_t json_stringify_fn_idx = UINT32_MAX;
            uint32_t json_parse_fn_idx = UINT32_MAX;
            for (uint32_t fi = 0; fi < chunk.functions.size(); ++fi) {
                const auto &cfm = chunk.functions[fi];
                if (cfm.capture_count != 0 || cfm.code.size() > 96) {
                    continue;
                }
                if (cfm.param_count != 1 && cfm.param_count != 2) {
                    continue;
                }
                // scan bytecode for the JSON wrapper builtins
                // allow wrapper opcodes and parameter check prelude
                size_t pc = 0;
                bool only_wrapper_ops = true;
                bool has_parse = false, has_stringify = false;
                int call_cnt = 0;
                while (pc < cfm.code.size()) {
                    OpCode op = static_cast<OpCode>(cfm.code[pc]);
                    size_t osz = nari::bytecode::opcode_operand_size(op);
                    if (pc + 1 + osz > cfm.code.size()) {
                        only_wrapper_ops = false;
                        break;
                    }
                    if (op == OpCode::OP_LOAD_BUILTIN) {
                        uint16_t bid = static_cast<uint16_t>((cfm.code[pc + 1] << 8) | cfm.code[pc + 2]);
                        const char *bn = ScriptRuntime::internal_builtin_name(bid);
                        if (bn && std::strcmp(bn, "__json_parse") == 0) {
                            has_parse = true;
                        } else if (bn && std::strcmp(bn, "__json_stringify") == 0) {
                            has_stringify = true;
                        } else {
                            only_wrapper_ops = false;
                            break;
                        }
                    } else if (op == OpCode::OP_CALL) {
                        call_cnt++;
                    } else if (op == OpCode::OP_RETURN) {
                        break;
                    } else if (op == OpCode::OP_LOAD_VAR || op == OpCode::OP_STORE_VAR || op == OpCode::OP_LOAD_NONE || op == OpCode::OP_POP ||
                               op == OpCode::OP_DUP || op == OpCode::OP_CHECK_TYPE || op == OpCode::OP_JUMP || op == OpCode::OP_JUMP_IF_NONE ||
                               op == OpCode::OP_NOT) {
                        // allow wrapper and parameter check opcodes
                    } else {
                        only_wrapper_ops = false;
                        break;
                    }
                    pc += 1 + osz;
                }
                if (only_wrapper_ops && call_cnt == 1) {
                    if (has_parse && cfm.param_count == 1) {
                        json_parse_fn_idx = fi;
                    }
                    if (has_stringify && cfm.param_count == 2) {
                        json_stringify_fn_idx = fi;
                    }
                }
            }
            // find stringify or parse calls followed by unwrap
            std::unordered_set<ValueId> fused_json_producer;
            struct FusedJsonUnwrap {
                ValueId prod_vid;
                bool is_stringify;
            };
            std::unordered_map<ValueId, FusedJsonUnwrap> fused_json_unwrap;
            if (json_stringify_fn_idx != UINT32_MAX || json_parse_fn_idx != UINT32_MAX) {
                std::vector<uint32_t> v_use_cnt(f.insts.size(), 0);
                for (const Block &ub : f.blocks) {
                    for (ValueId p : ub.phis) {
                        for (ValueId op : f.inst(p).operands) {
                            if (op < v_use_cnt.size()) {
                                v_use_cnt[op]++;
                            }
                        }
                    }
                    for (ValueId iv : ub.insts) {
                        for (ValueId op : f.inst(iv).operands) {
                            if (op < v_use_cnt.size()) {
                                v_use_cnt[op]++;
                            }
                        }
                    }
                    if (ub.terminator != InvalidValue) {
                        for (ValueId op : f.inst(ub.terminator).operands) {
                            if (op < v_use_cnt.size()) {
                                v_use_cnt[op]++;
                            }
                        }
                    }
                }
                for (const Block &ub : f.blocks) {
                    for (size_t ii = 0; ii + 1 < ub.insts.size(); ++ii) {
                        ValueId v0 = ub.insts[ii];
                        ValueId v1 = ub.insts[ii + 1];
                        const Inst &i0 = f.inst(v0);
                        const Inst &i1 = f.inst(v1);
                        if (i0.op == Op::CallMethod && i1.op == Op::CallMethod && i0.imm_int == 1 && i0.operands.size() == 2 && i1.imm_int == 0 &&
                            i1.operands.size() == 1 && i1.operands[0] == v0 && v_use_cnt[v0] == 1 && i1.imm_u32 < chunk.strings.size() &&
                            chunk.strings[i1.imm_u32] == "unwrap" && i0.imm_u32 < chunk.strings.size()) {
                            const std::string &mname = chunk.strings[i0.imm_u32];
                            if (mname == "stringify" && json_stringify_fn_idx != UINT32_MAX) {
                                fused_json_producer.insert(v0);
                                fused_json_unwrap[v1] = {v0, true};
                            } else if (mname == "parse" && json_parse_fn_idx != UINT32_MAX) {
                                fused_json_producer.insert(v0);
                                fused_json_unwrap[v1] = {v0, false};
                            }
                        }
                    }
                }
            }

            struct SpecJsonField {
                enum Kind {
                    Int,
                    Bool,
                    Str,
                    IntArray
                };
                Kind kind;
                std::string key;
                ValueId val = InvalidValue;
                std::vector<ValueId> arr_elems;
            };
            struct SpecJsonStringify {
                ValueId mk_vid = InvalidValue;
                std::vector<SpecJsonField> fields;
            };
            std::unordered_map<ValueId, SpecJsonStringify> spec_json_stringify;
            std::unordered_set<ValueId> skipped_json_make_obj;
            std::unordered_set<ValueId> skipped_json_make_arr;
            std::unordered_set<ValueId> skipped_json_store_slot;
            // Transparent CheckType/Dup wrappers around specialized JSON values
            // (e.g. `let o: Tp = {...}`). Elide them on the fast path since they
            // alias the wrapped value.
            std::unordered_set<ValueId> skipped_json_transparent;
            if (!fused_json_unwrap.empty()) {
                auto is_clean_json_key = [](const std::string &s) -> bool {
                    if (s.size() > 64) {
                        return false;
                    }
                    for (unsigned char c : s) {
                        if (c < 0x20 || c == '"' || c == '\\') {
                            return false;
                        }
                    }
                    return true;
                };
                auto is_string_like_vid = [&](ValueId v) -> bool {
                    const Inst &vi = f.inst(v);
                    if (vi.op == Op::StrConcat) {
                        return true;
                    }
                    if (vi.op == Op::LoadConst && vi.imm_u32 < fm.constants.size() && fm.constants[vi.imm_u32].type == Constant::Type::STRING) {
                        return true;
                    }
                    return false;
                };
                std::vector<uint32_t> slot_writes_j(orig_slots, 0);
                std::vector<uint32_t> slot_reads_j(orig_slots, 0);
                std::vector<ValueId> slot_store_vid_j(orig_slots, InvalidValue);
                std::vector<ValueId> slot_val_vid_j(orig_slots, InvalidValue);
                std::vector<BlockId> slot_store_blk_j(orig_slots, InvalidBlock);
                for (const Block &jb : f.blocks) {
                    for (ValueId jv : jb.insts) {
                        const Inst &ji = f.inst(jv);
                        if (ji.op == Op::LoadSlot && ji.imm_u32 < orig_slots) {
                            slot_reads_j[ji.imm_u32]++;
                        } else if ((ji.op == Op::StoreSlot || ji.op == Op::StoreImmSlot || ji.op == Op::StoreBImmSlot || ji.op == Op::StoreNSlot ||
                                    ji.op == Op::StoreCSlot || ji.op == Op::CopySlot || ji.op == Op::StrAppendSlot) &&
                                   ji.imm_u32 < orig_slots) {
                            slot_writes_j[ji.imm_u32]++;
                            slot_store_vid_j[ji.imm_u32] = jv;
                            slot_val_vid_j[ji.imm_u32] = (ji.op == Op::StoreSlot && ji.operands.size() == 1) ? ji.operands[0] : InvalidValue;
                            slot_store_blk_j[ji.imm_u32] = jb.id;
                        }
                    }
                }
                std::vector<uint32_t> v_use_cnt_j(f.insts.size(), 0);
                for (const Block &jb : f.blocks) {
                    for (ValueId p : jb.phis) {
                        for (ValueId op : f.inst(p).operands) {
                            if (op >= 0 && op < (ValueId)v_use_cnt_j.size()) {
                                v_use_cnt_j[op]++;
                            }
                        }
                    }
                    for (ValueId jv : jb.insts) {
                        if (f.inst(jv).op == Op::Pop) {
                            continue;
                        }
                        for (ValueId op : f.inst(jv).operands) {
                            if (op >= 0 && op < (ValueId)v_use_cnt_j.size()) {
                                v_use_cnt_j[op]++;
                            }
                        }
                    }
                    if (jb.terminator != InvalidValue) {
                        for (ValueId op : f.inst(jb.terminator).operands) {
                            if (op >= 0 && op < (ValueId)v_use_cnt_j.size()) {
                                v_use_cnt_j[op]++;
                            }
                        }
                    }
                }
                std::vector<BlockId> vid_block(f.insts.size(), InvalidBlock);
                for (const Block &jb : f.blocks) {
                    for (ValueId jv : jb.insts) {
                        if (jv >= 0 && jv < (ValueId)vid_block.size()) {
                            vid_block[jv] = jb.id;
                        }
                    }
                }
                for (const auto &kv : fused_json_unwrap) {
                    if (!kv.second.is_stringify) {
                        continue;
                    }
                    const ValueId unwrap_vid = kv.first;
                    const Inst &pin = f.inst(kv.second.prod_vid);
                    const BlockId use_blk = vid_block[unwrap_vid];
                    const ValueId arg_vid = pin.operands[1];
                    ValueId mk_vid = InvalidValue;
                    ValueId store_vid = InvalidValue;
                    std::vector<ValueId> obj_wrappers;
                    if (f.inst(arg_vid).op == Op::MakeObject && v_use_cnt_j[arg_vid] == 1 && vid_block[arg_vid] == use_blk) {
                        mk_vid = arg_vid;
                    } else if (f.inst(arg_vid).op == Op::LoadSlot && f.inst(arg_vid).imm_u32 < orig_slots) {
                        const uint32_t s = f.inst(arg_vid).imm_u32;
                        const bool is_cap = s < f.captured_local_slots.size() && f.captured_local_slots[s] != 0;
                        if (!is_cap && slot_writes_j[s] == 1 && slot_reads_j[s] == 1 && slot_store_blk_j[s] == use_blk) {
                            ValueId cand = slot_val_vid_j[s];
                            std::vector<ValueId> wrappers;
                            bool chain_ok = true;
                            for (int d = 0; cand != InvalidValue && d < 8; ++d) {
                                const Inst &ci = f.inst(cand);
                                if ((ci.op == Op::CheckType || ci.op == Op::Dup) && ci.operands.size() == 1) {
                                    if (v_use_cnt_j[cand] != 1 || vid_block[cand] != use_blk) {
                                        chain_ok = false;
                                        break;
                                    }
                                    wrappers.push_back(cand);
                                    cand = ci.operands[0];
                                } else {
                                    break;
                                }
                            }
                            if (chain_ok && cand != InvalidValue && f.inst(cand).op == Op::MakeObject && v_use_cnt_j[cand] == 1 && vid_block[cand] == use_blk) {
                                mk_vid = cand;
                                store_vid = slot_store_vid_j[s];
                                obj_wrappers = std::move(wrappers);
                            }
                        }
                    }
                    if (mk_vid == InvalidValue) {
                        continue;
                    }
                    const Inst &mk = f.inst(mk_vid);
                    const uint32_t n_pairs = mk.imm_u32;
                    if (n_pairs < 1 || n_pairs > 12 || mk.operands.size() != n_pairs * 2) {
                        continue;
                    }
                    SpecJsonStringify spec;
                    spec.mk_vid = mk_vid;
                    std::unordered_set<std::string> seen_keys;
                    std::vector<ValueId> local_skipped_arrs;
                    bool ok = true;
                    for (uint32_t p = 0; p < n_pairs; ++p) {
                        const Inst &kin = f.inst(mk.operands[p * 2]);
                        if (kin.op != Op::LoadConst || kin.imm_u32 >= fm.constants.size() || fm.constants[kin.imm_u32].type != Constant::Type::STRING) {
                            ok = false;
                            break;
                        }
                        const uint32_t sidx = fm.constants[kin.imm_u32].string_idx;
                        if (sidx >= chunk.strings.size()) {
                            ok = false;
                            break;
                        }
                        const std::string &kstr = chunk.strings[sidx];
                        if (!is_clean_json_key(kstr) || !seen_keys.insert(kstr).second) {
                            ok = false;
                            break;
                        }
                        const ValueId fvid = mk.operands[p * 2 + 1];
                        const Inst &fin = f.inst(fvid);
                        SpecJsonField sf;
                        sf.key = kstr;
                        sf.val = fvid;
                        if (fin.type == Ty::Int48) {
                            sf.kind = SpecJsonField::Int;
                        } else if (fin.type == Ty::Bool) {
                            sf.kind = SpecJsonField::Bool;
                        } else if (is_string_like_vid(fvid)) {
                            sf.kind = SpecJsonField::Str;
                        } else if (fin.op == Op::MakeArray && fin.imm_u32 <= 16 && fin.operands.size() == fin.imm_u32 && v_use_cnt_j[fvid] == 1 &&
                                   vid_block[fvid] == use_blk) {
                            bool all_int = true;
                            for (ValueId ev : fin.operands) {
                                if (f.inst(ev).type != Ty::Int48) {
                                    all_int = false;
                                    break;
                                }
                            }
                            if (!all_int) {
                                ok = false;
                                break;
                            }
                            sf.kind = SpecJsonField::IntArray;
                            sf.arr_elems = fin.operands;
                            local_skipped_arrs.push_back(fvid);
                        } else {
                            ok = false;
                            break;
                        }
                        spec.fields.push_back(std::move(sf));
                    }
                    if (!ok) {
                        continue;
                    }
                    spec_json_stringify[unwrap_vid] = std::move(spec);
                    skipped_json_make_obj.insert(mk_vid);
                    for (ValueId ov : obj_wrappers) {
                        skipped_json_transparent.insert(ov);
                    }
                    if (store_vid != InvalidValue) {
                        skipped_json_store_slot.insert(store_vid);
                    }
                    for (ValueId av : local_skipped_arrs) {
                        skipped_json_make_arr.insert(av);
                    }
                }
            }

            struct ScalarJsonFieldInfo {
                uint8_t kind = 0; // 0=Int, 1=Bool, 2=SkipStr, 3=IntArray
                uint8_t arr_len = 0;
                uint16_t out_offset = 0;
            };
            struct ScalarJsonParse {
                uint32_t p_slot = UINT32_MAX;
                std::string desc_global;
                uint32_t n_fields = 0;
                std::unordered_map<std::string, ScalarJsonFieldInfo> field_map;
            };
            std::unordered_map<ValueId, ScalarJsonParse> spec_json_parse;
            std::unordered_map<ValueId, std::pair<uint32_t, ScalarJsonFieldInfo>> scalar_json_prop_read;
            std::unordered_set<ValueId> scalar_json_arr_prop_skip;
            std::unordered_map<ValueId, std::tuple<uint32_t, uint16_t, ValueId>> scalar_json_arr_idx_read; // LoadIndex -> (p_slot, off, arr_prop_vid)
            if (!spec_json_stringify.empty()) {
                // map string result slots
                std::unordered_map<uint32_t, ValueId> str_slot_to_spec;
                std::vector<uint32_t> s_writes(orig_slots, 0);
                std::vector<ValueId> s_write_val(orig_slots, InvalidValue);
                for (const Block &jb : f.blocks) {
                    for (ValueId jv : jb.insts) {
                        const Inst &ji = f.inst(jv);
                        if ((ji.op == Op::StoreSlot || ji.op == Op::StoreImmSlot || ji.op == Op::StoreBImmSlot || ji.op == Op::StoreNSlot ||
                             ji.op == Op::StoreCSlot || ji.op == Op::CopySlot || ji.op == Op::StrAppendSlot) &&
                            ji.imm_u32 < orig_slots) {
                            s_writes[ji.imm_u32]++;
                            s_write_val[ji.imm_u32] = (ji.op == Op::StoreSlot && ji.operands.size() == 1) ? ji.operands[0] : InvalidValue;
                        }
                    }
                }
                std::vector<BlockId> v_blk(f.insts.size(), InvalidBlock);
                for (const Block &jb : f.blocks) {
                    for (ValueId jv : jb.insts) {
                        if (jv >= 0 && jv < (ValueId)v_blk.size()) {
                            v_blk[jv] = jb.id;
                        }
                    }
                }
                // Build user lists for each ValueId (ignoring Pop).
                std::vector<std::vector<ValueId>> v_users(f.insts.size());
                for (const Block &jb : f.blocks) {
                    for (ValueId p : jb.phis) {
                        for (ValueId op : f.inst(p).operands) {
                            if (op >= 0 && op < (ValueId)v_users.size()) {
                                v_users[op].push_back(p);
                            }
                        }
                    }
                    for (ValueId jv : jb.insts) {
                        if (f.inst(jv).op == Op::Pop) {
                            continue;
                        }
                        for (ValueId op : f.inst(jv).operands) {
                            if (op >= 0 && op < (ValueId)v_users.size()) {
                                v_users[op].push_back(jv);
                            }
                        }
                    }
                    if (jb.terminator != InvalidValue) {
                        for (ValueId op : f.inst(jb.terminator).operands) {
                            if (op >= 0 && op < (ValueId)v_users.size()) {
                                v_users[op].push_back(jb.terminator);
                            }
                        }
                    }
                }
                for (uint32_t s = 0; s < orig_slots; ++s) {
                    if (s_writes[s] != 1 || s_write_val[s] == InvalidValue) {
                        continue;
                    }
                    ValueId stored = s_write_val[s];
                    bool chain_ok = true;
                    for (int d = 0; stored != InvalidValue && d < 8; ++d) {
                        const Inst &si = f.inst(stored);
                        if ((si.op == Op::CheckType || si.op == Op::Dup) && si.operands.size() == 1) {
                            if (v_users[stored].size() != 1) {
                                chain_ok = false;
                                break;
                            }
                            stored = si.operands[0];
                        } else {
                            break;
                        }
                    }
                    if (chain_ok && stored != InvalidValue && spec_json_stringify.count(stored)) {
                        // Keep the wrapper emitted for runtime-checked slow paths.
                        // Trace through it only to find the producing schema.
                        str_slot_to_spec[s] = stored;
                    }
                }
                for (const auto &kv : fused_json_unwrap) {
                    if (kv.second.is_stringify) {
                        continue;
                    }
                    const ValueId unwrap_vid = kv.first;
                    const Inst &pin = f.inst(kv.second.prod_vid);
                    const ValueId sarg = pin.operands[1];
                    if (f.inst(sarg).op != Op::LoadSlot) {
                        continue;
                    }
                    const uint32_t s_slot = f.inst(sarg).imm_u32;
                    auto sit = str_slot_to_spec.find(s_slot);
                    if (sit == str_slot_to_spec.end()) {
                        continue;
                    }
                    const SpecJsonStringify &sspec = spec_json_stringify[sit->second];
                    // find the single write local slot receiving the unwrapped value
                    uint32_t p_slot = UINT32_MAX;
                    std::vector<ValueId> p_wrappers;
                    {
                        ValueId cur = unwrap_vid;
                        std::vector<ValueId> wrappers;
                        for (int d = 0; cur != InvalidValue && d < 8; ++d) {
                            if (v_users[cur].size() != 1) {
                                break;
                            }
                            const ValueId u = v_users[cur][0];
                            const Inst &ui = f.inst(u);
                            if ((ui.op == Op::CheckType || ui.op == Op::Dup) && ui.operands.size() == 1 && ui.operands[0] == cur &&
                                v_blk[u] == v_blk[unwrap_vid]) {
                                wrappers.push_back(u);
                                cur = u;
                                continue;
                            }
                            if (ui.op == Op::StoreSlot && ui.operands.size() == 1 && ui.operands[0] == cur && ui.imm_u32 < orig_slots &&
                                s_writes[ui.imm_u32] == 1 && !(ui.imm_u32 < f.captured_local_slots.size() && f.captured_local_slots[ui.imm_u32] != 0) &&
                                v_blk[u] == v_blk[unwrap_vid]) {
                                p_slot = ui.imm_u32;
                                p_wrappers = std::move(wrappers);
                            }
                            break;
                        }
                    }
                    if (p_slot == UINT32_MAX) {
                        continue;
                    }
                    // build expected schema
                    ScalarJsonParse ps;
                    ps.p_slot = p_slot;
                    uint16_t out_off = 0;
                    for (const auto &sf : sspec.fields) {
                        ScalarJsonFieldInfo fi;
                        fi.out_offset = out_off;
                        if (sf.kind == SpecJsonField::Int) {
                            fi.kind = 0;
                            out_off += 1;
                        } else if (sf.kind == SpecJsonField::Bool) {
                            fi.kind = 1;
                            out_off += 1;
                        } else if (sf.kind == SpecJsonField::Str) {
                            fi.kind = 2;
                        } else {
                            fi.kind = 3;
                            fi.arr_len = static_cast<uint8_t>(sf.arr_elems.size());
                            out_off += fi.arr_len;
                        }
                        ps.field_map[sf.key] = fi;
                    }
                    // Verify every use of p_slot is a non-escaping LoadProperty on a known scalar/int-array field.
                    bool ok = true;
                    std::vector<std::pair<ValueId, ScalarJsonFieldInfo>> prop_reads;
                    std::vector<ValueId> arr_props;
                    std::vector<std::tuple<ValueId, uint16_t, ValueId>> arr_idx_reads;
                    for (const Block &jb : f.blocks) {
                        for (ValueId jv : jb.insts) {
                            const Inst &ji = f.inst(jv);
                            if (ji.op != Op::LoadSlot || ji.imm_u32 != p_slot) {
                                continue;
                            }
                            if (v_users[jv].empty()) {
                                continue;
                            }
                            for (ValueId u : v_users[jv]) {
                                const Inst &ui = f.inst(u);
                                if (ui.op != Op::LoadProperty || ui.operands.size() != 1 || ui.operands[0] != jv || ui.imm_u32 >= chunk.strings.size()) {
                                    ok = false;
                                    break;
                                }
                                const std::string &pname = chunk.strings[ui.imm_u32];
                                auto fit = ps.field_map.find(pname);
                                if (fit == ps.field_map.end()) {
                                    ok = false;
                                    break;
                                }
                                const ScalarJsonFieldInfo &fi = fit->second;
                                if (fi.kind == 2) {
                                    ok = false;
                                    break;
                                } // string field read not scalarized
                                if (fi.kind == 0 || fi.kind == 1) {
                                    prop_reads.push_back({u, fi});
                                } else {
                                    // int array reads must use constant indices within bounds
                                    for (ValueId au : v_users[u]) {
                                        const Inst &ai = f.inst(au);
                                        if (ai.op != Op::LoadIndex || ai.operands.size() != 2 || ai.operands[0] != u ||
                                            f.inst(ai.operands[1]).op != Op::IConst) {
                                            ok = false;
                                            break;
                                        }
                                        const int64_t idx = f.inst(ai.operands[1]).imm_int;
                                        if (idx < 0 || idx >= fi.arr_len) {
                                            ok = false;
                                            break;
                                        }
                                        arr_idx_reads.push_back({au, static_cast<uint16_t>(fi.out_offset + idx), u});
                                    }
                                    if (!ok) {
                                        break;
                                    }
                                    arr_props.push_back(u);
                                }
                            }
                            if (!ok) {
                                break;
                            }
                        }
                        if (!ok) {
                            break;
                        }
                    }
                    if (!ok) {
                        continue;
                    }
                    // emit the parse site descriptor
                    uint64_t site_id = obj_site_id_++;
                    std::string tbl_name = "@aot_jpd_" + std::to_string(site_id);
                    std::string tbl = tbl_name + " = internal constant [" + std::to_string(sspec.fields.size()) + " x { ptr, i32, i8, i8, i16 }] [\n";
                    for (size_t fi_i = 0; fi_i < sspec.fields.size(); ++fi_i) {
                        const auto &sf = sspec.fields[fi_i];
                        std::string pfx = (fi_i == 0 ? "{\"" : ",\"") + sf.key + "\":";
                        std::string sname = "@aot_jps_" + std::to_string(site_id) + "_" + std::to_string(fi_i);
                        std::string escaped;
                        for (unsigned char c : pfx) {
                            if (c == '"' || c == '\\') {
                                char hex[4];
                                snprintf(hex, sizeof(hex), "\\%02X", c);
                                escaped += hex;
                            } else {
                                escaped += static_cast<char>(c);
                            }
                        }
                        module_globals_.push_back(
                            sname + " = private unnamed_addr constant [" + std::to_string(pfx.size()) + " x i8] c\"" + escaped + "\", align 1"
                        );
                        const auto &info = ps.field_map[sf.key];
                        tbl += "  { ptr, i32, i8, i8, i16 } { ptr " + sname + ", i32 " + std::to_string(pfx.size()) + ", i8 " + std::to_string(info.kind) +
                               ", i8 " + std::to_string(info.arr_len) + ", i16 " + std::to_string(info.out_offset) +
                               (fi_i + 1 < sspec.fields.size() ? " },\n" : " }\n");
                    }
                    tbl += "], align 8";
                    module_globals_.push_back(tbl);
                    ps.desc_global = tbl_name;
                    ps.n_fields = static_cast<uint32_t>(sspec.fields.size());
                    spec_json_parse[unwrap_vid] = std::move(ps);
                    for (ValueId pw : p_wrappers) {
                        skipped_json_transparent.insert(pw);
                    }
                    for (const auto &pr : prop_reads) {
                        scalar_json_prop_read[pr.first] = {p_slot, pr.second};
                    }
                    for (ValueId ap : arr_props) {
                        scalar_json_arr_prop_skip.insert(ap);
                    }
                    for (const auto &ar : arr_idx_reads) {
                        scalar_json_arr_idx_read[std::get<0>(ar)] = {p_slot, std::get<1>(ar), std::get<2>(ar)};
                    }
                }
            }

            // emit inline DelegateData trap call for a get, set or has trap
            // call aot_fast_entry directly
            // fall back to l_miss if a guard fails, otherwise return the raw result
            auto emit_delegate_trap_fast = [&](const std::string &dptr,
                                               int trap_id,
                                               const std::string &a1,
                                               const std::string &a2,
                                               const std::string &l_miss,
                                               bool prepared = false,
                                               uint32_t devirt_fn_idx = UINT32_MAX) -> std::string {
                if (prepared) {
                    std::string fnp = tmp("dlfnp"), fnv = tmp("dlfnv"), fnok = tmp("dlfnok");
                    std::string gdboff = tmp("dlgdb"), gdbv = tmp("dlgdbv"), nogdb = tmp("dlnogdb");
                    std::string dpp = tmp("dldpp"), dv0 = tmp("dldv0"), dok = tmp("dldok"), ck = tmp("dlck");
                    std::string l_call = "dlcl_" + std::to_string(tmp_id_++);
                    line("  " + fnp + " = getelementptr inbounds i8, ptr " + dptr + ", i64 " + std::to_string(kDelegateTrapFastEntryOff + trap_id * 8));
                    line("  " + fnv + " = load ptr, ptr " + fnp + ", !tbaa !5");
                    line("  " + fnok + " = icmp ne ptr " + fnv + ", null");
                    line("  " + gdboff + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(kVMGdbNariActiveOff));
                    line("  " + gdbv + " = load i8, ptr " + gdboff);
                    line("  " + nogdb + " = icmp eq i8 " + gdbv + ", 0");
                    line("  " + dpp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(kVMJitCallDepthOff));
                    line("  " + dv0 + " = load i32, ptr " + dpp);
                    line("  " + dok + " = icmp ult i32 " + dv0 + ", 512");
                    line("  " + ck + " = and i1 " + fnok + ", " + nogdb);
                    std::string ck2 = tmp("dlck2");
                    line("  " + ck2 + " = and i1 " + ck + ", " + dok);
                    line("  br i1 " + ck2 + ", label %" + l_call + ", label %" + l_miss + ", !prof !7");
                    line(l_call + ":");
                    std::string tgp = tmp("dltgp"), tgv = tmp("dltgv"), dv1 = tmp("dldv1"), rv = tmp("dlrv");
                    line("  " + tgp + " = getelementptr inbounds i8, ptr " + dptr + ", i64 " + std::to_string(kDelegateTargetOff));
                    line("  " + tgv + " = load i64, ptr " + tgp + ", !tbaa !5");
                    line("  " + dv1 + " = add i32 " + dv0 + ", 1");
                    line("  store i32 " + dv1 + ", ptr " + dpp);
                    if (devirt_fn_idx != UINT32_MAX && !sharded_) {
                        std::string dsym = "@nari_aot_cfast_" + std::to_string(devirt_fn_idx);
                        std::string isd = tmp("dlisd"), rvd = tmp("dlrvd"), rvi = tmp("dlrvi");
                        std::string l_dir = "dldir_" + std::to_string(tmp_id_++);
                        std::string l_ind = "dlind_" + std::to_string(tmp_id_++);
                        std::string l_jn = "dljn_" + std::to_string(tmp_id_++);
                        line("  " + isd + " = icmp eq ptr " + fnv + ", " + dsym);
                        line("  br i1 " + isd + ", label %" + l_dir + ", label %" + l_ind + ", !prof !7");
                        line(l_dir + ":");
                        line("  " + rvd + " = call i64 " + dsym + "(ptr %vm, i64 " + tgv + ", i64 " + a1 + ", i64 " + a2 + ") alwaysinline");
                        line("  br label %" + l_jn);
                        line(l_ind + ":");
                        line("  " + rvi + " = call i64 " + fnv + "(ptr %vm, i64 " + tgv + ", i64 " + a1 + ", i64 " + a2 + ")");
                        line("  br label %" + l_jn);
                        line(l_jn + ":");
                        line("  " + rv + " = phi i64 [ " + rvd + ", %" + l_dir + " ], [ " + rvi + ", %" + l_ind + " ]");
                    } else {
                        line("  " + rv + " = call i64 " + fnv + "(ptr %vm, i64 " + tgv + ", i64 " + a1 + ", i64 " + a2 + ")");
                    }
                    line("  store i32 " + dv0 + ", ptr " + dpp);
                    emit_check_bail();
                    return rv;
                }
                std::string hp = tmp("dlhp"), hv = tmp("dlhv"), hih = tmp("dlhih");
                std::string l_obj = "dlo_" + std::to_string(tmp_id_++);
                std::string l_chk_d = "dlcd_" + std::to_string(tmp_id_++);
                std::string l_chk_t = "dlct_" + std::to_string(tmp_id_++);
                std::string l_chk_f = "dlcf_" + std::to_string(tmp_id_++);
                std::string l_call = "dlcl_" + std::to_string(tmp_id_++);
                line("  " + hp + " = getelementptr inbounds i8, ptr " + dptr + ", i64 " + std::to_string(kDelegateHandlerOff));
                line("  " + hv + " = load i64, ptr " + hp + ", !tbaa !5");
                line("  " + hih + " = call i1 @nb_is_heap(i64 " + hv + ")");
                line("  br i1 " + hih + ", label %" + l_obj + ", label %" + l_miss + ", !prof !7");
                line(l_obj + ":");
                std::string ho = tmp("dlho"), htt = tmp("dlhtt"), httv = tmp("dlhttv"), isobj = tmp("dliso");
                line("  " + ho + " = call ptr @nb_heap_ptr(i64 " + hv + ")");
                line("  " + htt + " = getelementptr inbounds i8, ptr " + ho + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                line("  " + httv + " = load i8, ptr " + htt + ", !tbaa !5");
                line("  " + isobj + " = icmp eq i8 " + httv + ", " + std::to_string(static_cast<int>(ValueTag::Object)));
                line("  br i1 " + isobj + ", label %" + l_chk_d + ", label %" + l_miss + ", !prof !7");
                line(l_chk_d + ":");
                std::string dmp = tmp("dldmp"), dmv = tmp("dldmv"), lmp = tmp("dllmp"), lmv = tmp("dllmv");
                std::string hsp = tmp("dlhsp"), hsv = tmp("dlhsv"), tsp = tmp("dltsp"), tsv = tmp("dltsv");
                std::string nodm = tmp("dlnodm"), nolm = tmp("dlnolm"), shok = tmp("dlshok"), ok1 = tmp("dlok1"), ok2 = tmp("dlok2");
                line("  " + dmp + " = getelementptr inbounds i8, ptr " + ho + ", i64 " + std::to_string(ObjDictModeOff));
                line("  " + dmv + " = load i8, ptr " + dmp + ", !tbaa !5");
                line("  " + nodm + " = icmp eq i8 " + dmv + ", 0");
                line("  " + lmp + " = getelementptr inbounds i8, ptr " + ho + ", i64 " + std::to_string(ObjLazyMaskOff));
                line("  " + lmv + " = load i64, ptr " + lmp + ", !tbaa !5");
                line("  " + nolm + " = icmp eq i64 " + lmv + ", 0");
                line("  " + hsp + " = getelementptr inbounds i8, ptr " + ho + ", i64 " + std::to_string(ObjShapeOff));
                line("  " + hsv + " = load ptr, ptr " + hsp + ", !tbaa !5");
                line("  " + tsp + " = getelementptr inbounds i8, ptr " + dptr + ", i64 " + std::to_string(kDelegateTrapShapeOff));
                line("  " + tsv + " = load ptr, ptr " + tsp + ", !tbaa !5");
                line("  " + shok + " = icmp eq ptr " + hsv + ", " + tsv);
                line("  " + ok1 + " = and i1 " + nodm + ", " + nolm);
                line("  " + ok2 + " = and i1 " + ok1 + ", " + shok);
                line("  br i1 " + ok2 + ", label %" + l_chk_t + ", label %" + l_miss + ", !prof !7");
                line(l_chk_t + ":");
                std::string slp = tmp("dlslp"), slv = tmp("dlslv"), slok = tmp("dlslok");
                line("  " + slp + " = getelementptr inbounds i8, ptr " + dptr + ", i64 " + std::to_string(kDelegateTrapSlotsOff + trap_id * 4));
                line("  " + slv + " = load i32, ptr " + slp + ", !tbaa !5");
                line("  " + slok + " = icmp sge i32 " + slv + ", 0");
                line("  br i1 " + slok + ", label %" + l_chk_f + ", label %" + l_miss + ", !prof !7");
                line(l_chk_f + ":");
                std::string sl64 = tmp("dlsl64"), fbp = tmp("dlfbp"), fbv = tmp("dlfbv"), fep = tmp("dlfep"), fev = tmp("dlfev");
                std::string frp = tmp("dlfrp"), frv = tmp("dlfrv"), fnp = tmp("dlfnp"), fnv = tmp("dlfnv");
                std::string fmatch = tmp("dlfm"), fnok = tmp("dlfnok"), gdboff = tmp("dlgdb"), gdbv = tmp("dlgdbv"), nogdb = tmp("dlnogdb");
                std::string dpp = tmp("dldpp"), dv0 = tmp("dldv0"), dok = tmp("dldok"), ck1 = tmp("dlck1"), ck2 = tmp("dlck2"), ck3 = tmp("dlck3");
                line("  " + sl64 + " = sext i32 " + slv + " to i64");
                line("  " + fbp + " = getelementptr inbounds i8, ptr " + ho + ", i64 " + std::to_string(ObjFieldsStartOff));
                line("  " + fbv + " = load ptr, ptr " + fbp + ", !tbaa !5");
                line("  " + fep + " = getelementptr inbounds i64, ptr " + fbv + ", i64 " + sl64);
                line("  " + fev + " = load i64, ptr " + fep + ", !tbaa !6");
                line("  " + frp + " = getelementptr inbounds i8, ptr " + dptr + ", i64 " + std::to_string(kDelegateTrapFnRawOff + trap_id * 8));
                line("  " + frv + " = load i64, ptr " + frp + ", !tbaa !5");
                line("  " + fmatch + " = icmp eq i64 " + fev + ", " + frv);
                line("  " + fnp + " = getelementptr inbounds i8, ptr " + dptr + ", i64 " + std::to_string(kDelegateTrapFastEntryOff + trap_id * 8));
                line("  " + fnv + " = load ptr, ptr " + fnp + ", !tbaa !5");
                line("  " + fnok + " = icmp ne ptr " + fnv + ", null");
                line("  " + gdboff + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(kVMGdbNariActiveOff));
                line("  " + gdbv + " = load i8, ptr " + gdboff);
                line("  " + nogdb + " = icmp eq i8 " + gdbv + ", 0");
                line("  " + dpp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(kVMJitCallDepthOff));
                line("  " + dv0 + " = load i32, ptr " + dpp);
                line("  " + dok + " = icmp ult i32 " + dv0 + ", 512");
                line("  " + ck1 + " = and i1 " + fmatch + ", " + fnok);
                line("  " + ck2 + " = and i1 " + nogdb + ", " + dok);
                line("  " + ck3 + " = and i1 " + ck1 + ", " + ck2);
                line("  br i1 " + ck3 + ", label %" + l_call + ", label %" + l_miss + ", !prof !7");
                line(l_call + ":");
                std::string tgp = tmp("dltgp"), tgv = tmp("dltgv"), dv1 = tmp("dldv1"), rv = tmp("dlrv");
                line("  " + tgp + " = getelementptr inbounds i8, ptr " + dptr + ", i64 " + std::to_string(kDelegateTargetOff));
                line("  " + tgv + " = load i64, ptr " + tgp + ", !tbaa !5");
                line("  " + dv1 + " = add i32 " + dv0 + ", 1");
                line("  store i32 " + dv1 + ", ptr " + dpp);
                line("  " + rv + " = call i64 " + fnv + "(ptr %vm, i64 " + tgv + ", i64 " + a1 + ", i64 " + a2 + ")");
                line("  store i32 " + dv0 + ", ptr " + dpp);
                emit_check_bail();
                return rv;
            };

            for (ValueId vid : b.insts) {
                if (fused_json_producer.count(vid)) {
                    continue;
                }
                const Inst &in = f.inst(vid);
                switch (in.op) {
                    case Op::IConst:
                        vname[vid] = std::to_string(in.imm_int);
                        break;
                    case Op::FConst:
                        vname[vid] = fmt_double_hex(in.imm_float);
                        break;
                    case Op::BConst:
                        vname[vid] = in.imm_int ? "true" : "false";
                        break;
                    case Op::NConst:
                        vname[vid] = std::to_string(nb.none_tag);
                        break;
                    case Op::Pop:
                        break;
                    case Op::Dup: {
                        const ValueId src = in.operands[0];
                        if (in.type == f.inst(src).type) {
                            vname[vid] = get_val(src);
                        } else if (in.type == Ty::Int48) {
                            vname[vid] = as_i64(src);
                        } else if (in.type == Ty::Float) {
                            vname[vid] = as_f64(src);
                        } else if (in.type == Ty::Bool) {
                            vname[vid] = as_i1(src);
                        } else {
                            vname[vid] = as_boxed(src);
                        }
                        break;
                    }
                    case Op::LoadConst: {
                        if (in.imm_u32 < fm.constants.size()) {
                            const Constant &c = fm.constants[in.imm_u32];
                            if (c.type == Constant::Type::STRING) {
                                runtime_string_consts_.insert(c.string_idx);
                                if (minimal_entry_ && debug_codegen_) {
                                    std::string lit_ptr = tmp("dmlitp");
                                    std::string lit_val = tmp("dmlitv");
                                    line("  " + lit_ptr + " = getelementptr inbounds i8, ptr @.mlit_" + std::to_string(c.string_idx) + ", i64 8");
                                    line("  " + lit_val + " = ptrtoint ptr " + lit_ptr + " to i64");
                                    vname[vid] = lit_val;
                                    break;
                                }
                                std::string tbl_ptr = tmp("stblp");
                                std::string tbl = tmp("stbl");
                                std::string ep = tmp("sep");
                                std::string val = tmp("sval");
                                line("  " + tbl_ptr + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMAotStringConstsOff));
                                line("  " + tbl + " = load ptr, ptr " + tbl_ptr);
                                line("  " + ep + " = getelementptr i64, ptr " + tbl + ", i64 " + std::to_string(c.string_idx));
                                line("  " + val + " = load i64, ptr " + ep);
                                if (debug_codegen_) {
                                    line("  store volatile ptr @.dstr_" + std::to_string(c.string_idx) + ", ptr @nari_aot_debug_literal_sink");
                                }
                                vname[vid] = val;
                                break;
                            }
                            if (c.type == Constant::Type::INT) {
                                vname[vid] = (in.type == Ty::Int48) ? std::to_string(c.as_int) : std::to_string(Value::make_int(c.as_int).raw_bits());
                                break;
                            }
                            if (c.type == Constant::Type::FLOAT) {
                                vname[vid] = (in.type == Ty::Float) ? fmt_double_hex(c.as_float) : std::to_string(Value::make_float(c.as_float).raw_bits());
                                break;
                            }
                            if (c.type == Constant::Type::NONE || c.type == Constant::Type::FUNCTION) {
                                vname[vid] = std::to_string(nb.none_tag);
                                break;
                            }
                        }
                        vname[vid] = emit_stack_helper("jit_load_const", {}, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    }
                    case Op::LoadSlot: {
                        const uint32_t s = in.imm_u32;
                        const bool is_captured = s < f.captured_local_slots.size() && f.captured_local_slots[s] != 0;
                        if (is_captured) {
                            vname[vid] = emit_stack_helper("jit_load_var", {}, ", i32 " + std::to_string(s), true, in.type);
                            break;
                        }
                        if (s < orig_slots && (slot_unboxed_arr[s] || flat2d_adj_map.count(s) || flat2d_row_map.count(s) || flat2d_view_map.count(s))) {
                            vname[vid] = "0";
                            break;
                        }
                        if (s < num_slots && slot_wt_alloca[s]) {
                            auto uit = block_ua_raw.find(s);
                            if (uit != block_ua_raw.end()) {
                                ua_raw_i64[vid] = uit->second;
                            }
                            std::string raw = tmp("ls");
                            line("  " + raw + " = load i64, ptr %slot_" + std::to_string(s));
                            vname[vid] = convert_from_boxed(raw, in.type);
                        } else if (s < orig_slots && slot_in_alloca[s]) {
                            std::string r = tmp("ls");
                            line("  " + r + " = load " + std::string(llvm_ty_for(slot_alloca_ty[s])) + ", ptr %slot_" + std::to_string(s));
                            if (slot_alloca_ty[s] == Ty::Unknown) {
                                auto uit = block_ua_raw.find(s);
                                if (uit != block_ua_raw.end()) {
                                    ua_raw_i64[vid] = uit->second;
                                }
                            }
                            if (slot_alloca_ty[s] == in.type) {
                                vname[vid] = r;
                            } else {
                                // convert if the slot type differs
                                std::string boxed = r;
                                if (slot_alloca_ty[s] == Ty::Int48) {
                                    boxed = tmp("lsb");
                                    line("  " + boxed + " = call i64 @nb_box_int(i64 " + r + ")");
                                } else if (slot_alloca_ty[s] == Ty::Float) {
                                    boxed = tmp("lsb");
                                    line("  " + boxed + " = call i64 @nb_box_float(double " + r + ")");
                                } else if (slot_alloca_ty[s] == Ty::Bool) {
                                    boxed = tmp("lsb");
                                    line("  " + boxed + " = call i64 @nb_box_bool(i1 " + r + ")");
                                }
                                vname[vid] = convert_from_boxed(boxed, in.type);
                            }
                        } else {
                            std::string p = tmp("sp");
                            std::string raw = tmp("sr");
                            line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(s) + ")");
                            line("  " + raw + " = load i64, ptr " + p);
                            vname[vid] = convert_from_boxed(raw, in.type);
                        }
                        break;
                    }
                    case Op::StoreSlot: {
                        if (skipped_json_store_slot.count(vid)) {
                            vname[vid] = "0";
                            break;
                        }
                        const uint32_t s = in.imm_u32;
                        const ValueId src = in.operands[0];
                        const bool is_captured = s < f.captured_local_slots.size() && f.captured_local_slots[s] != 0;
                        if (is_captured) {
                            emit_stack_helper("jit_store_var", {src}, ", i32 " + std::to_string(s), false, Ty::Unknown);
                            break;
                        }
                        if (s < orig_slots && (slot_unboxed_arr[s] || flat2d_adj_map.count(s) || flat2d_row_map.count(s) || flat2d_view_map.count(s))) {
                            break;
                        }
                        if (s < orig_slots && slot_in_alloca[s]) {
                            if (slot_alloca_ty[s] == Ty::Unknown && !ua_raw_i64[src].empty()) {
                                block_ua_raw[s] = ua_raw_i64[src];
                            } else {
                                block_ua_raw.erase(s);
                            }
                            std::string v;
                            if (slot_alloca_ty[s] == Ty::Int48) {
                                v = as_i64(src);
                            } else if (slot_alloca_ty[s] == Ty::Float) {
                                v = as_f64(src);
                            } else if (slot_alloca_ty[s] == Ty::Bool) {
                                v = as_i1(src);
                            } else {
                                v = as_boxed(src);
                            }
                            line("  store " + std::string(llvm_ty_for(slot_alloca_ty[s])) + " " + v + ", ptr %slot_" + std::to_string(s));
                        } else {
                            if (!ua_raw_i64[src].empty()) {
                                block_ua_raw[s] = ua_raw_i64[src];
                            } else {
                                block_ua_raw.erase(s);
                            }
                            std::string bv = as_boxed(src);
                            if (s < num_slots && slot_wt_alloca[s]) {
                                line("  store i64 " + bv + ", ptr %slot_" + std::to_string(s));
                            }
                            if (!fast_no_stack) {
                                std::string p = tmp("sp");
                                line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(s) + ")");
                                line("  store i64 " + bv + ", ptr " + p);
                            }
                        }
                        break;
                    }
                    case Op::StoreImmSlot: {
                        const uint32_t s = in.imm_u32;
                        block_ua_raw.erase(s);
                        const bool is_captured = s < f.captured_local_slots.size() && f.captured_local_slots[s] != 0;
                        if (is_captured) {
                            std::string base = tmp("hsp");
                            line("  " + base + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                            line("  store i64 " + std::to_string(Value::make_int(in.imm_int).raw_bits()) + ", ptr " + base);
                            std::string ne = tmp("hne"), epp = tmp("hepp");
                            line("  " + ne + " = getelementptr i64, ptr " + base + ", i64 1");
                            line("  " + epp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                            line("  store ptr " + ne + ", ptr " + epp);
                            line("  call void @jit_store_var(ptr %vm, i32 " + std::to_string(s) + ")");
                            emit_check_bail();
                            line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                            break;
                        }
                        if (s < orig_slots && slot_in_alloca[s]) {
                            if (slot_alloca_ty[s] == Ty::Int48) {
                                line("  store i64 " + std::to_string(in.imm_int) + ", ptr %slot_" + std::to_string(s));
                            } else if (slot_alloca_ty[s] == Ty::Float) {
                                line("  store double " + fmt_double_hex(static_cast<double>(in.imm_int)) + ", ptr %slot_" + std::to_string(s));
                            } else if (slot_alloca_ty[s] == Ty::Bool) {
                                line("  store i1 " + std::string(in.imm_int ? "true" : "false") + ", ptr %slot_" + std::to_string(s));
                            } else {
                                line("  store i64 " + std::to_string(Value::make_int(in.imm_int).raw_bits()) + ", ptr %slot_" + std::to_string(s));
                            }
                        } else {
                            std::string bits = std::to_string(Value::make_int(in.imm_int).raw_bits());
                            if (s < num_slots && slot_wt_alloca[s]) {
                                line("  store i64 " + bits + ", ptr %slot_" + std::to_string(s));
                            }
                            if (!fast_no_stack) {
                                std::string p = tmp("sp");
                                line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(s) + ")");
                                line("  store i64 " + bits + ", ptr " + p);
                            }
                        }
                        break;
                    }
                    case Op::StoreBImmSlot: {
                        const uint32_t s = in.imm_u32;
                        block_ua_raw.erase(s);
                        if (s < orig_slots && slot_in_alloca[s] && slot_alloca_ty[s] == Ty::Bool) {
                            line("  store i1 " + std::string(in.imm_int ? "true" : "false") + ", ptr %slot_" + std::to_string(s));
                        } else if (s < orig_slots && slot_in_alloca[s] && slot_alloca_ty[s] == Ty::Unknown) {
                            line("  store i64 " + std::to_string(Value::make_bool(in.imm_int != 0).raw_bits()) + ", ptr %slot_" + std::to_string(s));
                        } else {
                            std::string bits = std::to_string(Value::make_bool(in.imm_int != 0).raw_bits());
                            if (s < num_slots && slot_wt_alloca[s]) {
                                line("  store i64 " + bits + ", ptr %slot_" + std::to_string(s));
                            }
                            if (!fast_no_stack) {
                                std::string p = tmp("sp");
                                line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(s) + ")");
                                line("  store i64 " + bits + ", ptr " + p);
                            }
                        }
                        break;
                    }
                    case Op::StoreNSlot: {
                        const uint32_t s = in.imm_u32;
                        block_ua_raw.erase(s);
                        if (s < orig_slots && slot_in_alloca[s] && slot_alloca_ty[s] == Ty::Unknown) {
                            line("  store i64 " + std::to_string(nb.none_tag) + ", ptr %slot_" + std::to_string(s));
                        } else if (s < num_slots && !slot_in_alloca[s]) {
                            if (slot_wt_alloca[s]) {
                                line("  store i64 " + std::to_string(nb.none_tag) + ", ptr %slot_" + std::to_string(s));
                            }
                            if (!fast_no_stack) {
                                std::string p = tmp("sp");
                                line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(s) + ")");
                                line("  store i64 " + std::to_string(nb.none_tag) + ", ptr " + p);
                            }
                        }
                        break;
                    }
                    case Op::StoreCSlot: {
                        const uint32_t s = in.imm_u32;
                        block_ua_raw.erase(s);
                        const uint32_t cidx = static_cast<uint32_t>(in.imm_int);
                        std::string boxed;
                        if (cidx < fm.constants.size() && fm.constants[cidx].type == Constant::Type::STRING) {
                            const uint32_t sidx = fm.constants[cidx].string_idx;
                            runtime_string_consts_.insert(sidx);
                            if (minimal_entry_ && debug_codegen_) {
                                std::string lit_ptr = tmp("dmlitp");
                                boxed = tmp("dmlitv");
                                line("  " + lit_ptr + " = getelementptr inbounds i8, ptr @.mlit_" + std::to_string(sidx) + ", i64 8");
                                line("  " + boxed + " = ptrtoint ptr " + lit_ptr + " to i64");
                            } else {
                                std::string tbl_ptr = tmp("stblp");
                                std::string tbl = tmp("stbl");
                                std::string ep = tmp("sep");
                                boxed = tmp("sval");
                                line("  " + tbl_ptr + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMAotStringConstsOff));
                                line("  " + tbl + " = load ptr, ptr " + tbl_ptr);
                                line("  " + ep + " = getelementptr i64, ptr " + tbl + ", i64 " + std::to_string(sidx));
                                line("  " + boxed + " = load i64, ptr " + ep);
                                if (debug_codegen_) {
                                    line("  store volatile ptr @.dstr_" + std::to_string(sidx) + ", ptr @nari_aot_debug_literal_sink");
                                }
                            }
                        } else {
                            boxed = emit_stack_helper("jit_load_const", {}, ", i32 " + std::to_string(cidx), true, Ty::Unknown);
                        }
                        if (s < orig_slots && slot_in_alloca[s]) {
                            std::string cv = convert_from_boxed(boxed, slot_alloca_ty[s]);
                            line("  store " + std::string(llvm_ty_for(slot_alloca_ty[s])) + " " + cv + ", ptr %slot_" + std::to_string(s));
                        } else {
                            if (s < num_slots && slot_wt_alloca[s]) {
                                line("  store i64 " + boxed + ", ptr %slot_" + std::to_string(s));
                            }
                            if (!fast_no_stack) {
                                std::string p = tmp("sp");
                                line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(s) + ")");
                                line("  store i64 " + boxed + ", ptr " + p);
                            }
                        }
                        break;
                    }
                    case Op::CopySlot: {
                        const uint32_t src_s = static_cast<uint32_t>(in.imm_int);
                        const uint32_t dst_s = in.imm_u32;
                        block_ua_raw.erase(dst_s);
                        if (src_s < orig_slots && dst_s < orig_slots && slot_in_alloca[src_s] && slot_in_alloca[dst_s] &&
                            slot_alloca_ty[src_s] == slot_alloca_ty[dst_s]) {
                            std::string v = tmp("cs");
                            const char *ty = llvm_ty_for(slot_alloca_ty[src_s]);
                            line("  " + v + " = load " + ty + ", ptr %slot_" + std::to_string(src_s));
                            line("  store " + std::string(ty) + " " + v + ", ptr %slot_" + std::to_string(dst_s));
                        } else {
                            std::string boxed;
                            if (src_s < orig_slots && slot_in_alloca[src_s]) {
                                std::string v = tmp("cs");
                                const char *ty = llvm_ty_for(slot_alloca_ty[src_s]);
                                line("  " + v + " = load " + ty + ", ptr %slot_" + std::to_string(src_s));
                                if (slot_alloca_ty[src_s] == Ty::Int48) {
                                    boxed = tmp("csb");
                                    line("  " + boxed + " = call i64 @nb_box_int(i64 " + v + ")");
                                } else if (slot_alloca_ty[src_s] == Ty::Float) {
                                    boxed = tmp("csb");
                                    line("  " + boxed + " = call i64 @nb_box_float(double " + v + ")");
                                } else if (slot_alloca_ty[src_s] == Ty::Bool) {
                                    boxed = tmp("csb");
                                    line("  " + boxed + " = call i64 @nb_box_bool(i1 " + v + ")");
                                } else {
                                    boxed = v;
                                }
                            } else if (src_s < num_slots && slot_wt_alloca[src_s]) {
                                boxed = tmp("csr");
                                line("  " + boxed + " = load i64, ptr %slot_" + std::to_string(src_s));
                            } else {
                                std::string p = tmp("csp");
                                boxed = tmp("csr");
                                line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(src_s) + ")");
                                line("  " + boxed + " = load i64, ptr " + p);
                            }
                            if (dst_s < orig_slots && slot_in_alloca[dst_s]) {
                                std::string cv = convert_from_boxed(boxed, slot_alloca_ty[dst_s]);
                                line("  store " + std::string(llvm_ty_for(slot_alloca_ty[dst_s])) + " " + cv + ", ptr %slot_" + std::to_string(dst_s));
                            } else {
                                if (dst_s < num_slots && slot_wt_alloca[dst_s]) {
                                    line("  store i64 " + boxed + ", ptr %slot_" + std::to_string(dst_s));
                                }
                                if (!fast_no_stack) {
                                    std::string p = tmp("cdp");
                                    line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(dst_s) + ")");
                                    line("  store i64 " + boxed + ", ptr " + p);
                                }
                            }
                        }
                        break;
                    }
                    case Op::LoadGlobal: {
                        if (skip_load_global[vid]) {
                            vname[vid] = std::to_string(nb.none_tag);
                            break;
                        }
                        auto git = global_const_ints.find(in.imm_u32);
                        if (git != global_const_ints.end()) {
                            vname[vid] = (in.type == Ty::Int48) ? std::to_string(git->second) : std::to_string(Value::make_int(git->second).raw_bits());
                            break;
                        }
                        std::string final_raw = tmp("lgr");
                        line("  " + final_raw + " = call i64 @aot_load_global(ptr %vm, i32 " + std::to_string(in.imm_u32) + ")");
                        emit_check_bail();
                        vname[vid] = convert_from_boxed(final_raw, in.type);
                        break;
                    }
                    case Op::StoreGlobal:
                        emit_stack_helper("jit_store_global", in.operands, ", i32 " + std::to_string(in.imm_u32), false, Ty::Unknown);
                        break;
                    case Op::IAdd:
                    case Op::ISub:
                    case Op::IMul: {
                        std::string a = as_i64(in.operands[0]);
                        std::string b_op = as_i64(in.operands[1]);
                        if (in.type == Ty::Int48 && in.proven_int48) {
                            std::string r = tmp("ia");
                            const char *opname = (in.op == Op::IAdd) ? "add nsw" : (in.op == Op::ISub ? "sub nsw" : "mul nsw");
                            line("  " + r + " = " + std::string(opname) + " i64 " + a + ", " + b_op);
                            vname[vid] = r;
                        } else {
                            // promote checked Int48 to boxed Float on overflow
                            std::string res_raw = tmp("ci_res");
                            std::string ovf;
                            std::string iv = tmp("ci_v");
                            if (in.op == Op::IMul) {
                                std::string pair = tmp("mp");
                                std::string ov64 = tmp("mov");
                                line("  " + pair + " = call { i64, i1 } @llvm.smul.with.overflow.i64(i64 " + a + ", i64 " + b_op + ")");
                                line("  " + iv + " = extractvalue { i64, i1 } " + pair + ", 0");
                                line("  " + ov64 + " = extractvalue { i64, i1 } " + pair + ", 1");
                                std::string sh = tmp("sh"), as = tmp("as"), ov48 = tmp("ov48");
                                line("  " + sh + " = shl i64 " + iv + ", 16");
                                line("  " + as + " = ashr i64 " + sh + ", 16");
                                line("  " + ov48 + " = icmp ne i64 " + as + ", " + iv);
                                ovf = tmp("ov");
                                line("  " + ovf + " = or i1 " + ov64 + ", " + ov48);
                            } else {
                                const char *opname = (in.op == Op::IAdd) ? "add" : "sub";
                                line("  " + iv + " = " + std::string(opname) + " i64 " + a + ", " + b_op);
                                std::string sh = tmp("sh"), as = tmp("as");
                                line("  " + sh + " = shl i64 " + iv + ", 16");
                                line("  " + as + " = ashr i64 " + sh + ", 16");
                                ovf = tmp("ov");
                                line("  " + ovf + " = icmp ne i64 " + as + ", " + iv);
                            }
                            std::string l_ov = "ovf_" + std::to_string(tmp_id_++);
                            std::string l_ok = "ovok_" + std::to_string(tmp_id_++);
                            std::string l_dn = "ovdn_" + std::to_string(tmp_id_++);
                            const std::string slot = "%tmp_i64";
                            line("  br i1 " + ovf + ", label %" + l_ov + ", label %" + l_ok);
                            line(l_ok + ":");
                            std::string bx = tmp("obx");
                            line("  " + bx + " = call i64 @nb_box_int(i64 " + iv + ")");
                            line("  store i64 " + bx + ", ptr " + slot);
                            line("  br label %" + l_dn);
                            line(l_ov + ":");
                            std::string fa = tmp("fa"), fb = tmp("fb"), fr = tmp("fr"), fbx = tmp("fbx");
                            const char *fop = (in.op == Op::IAdd) ? "fadd" : (in.op == Op::ISub ? "fsub" : "fmul");
                            line("  " + fa + " = sitofp i64 " + a + " to double");
                            line("  " + fb + " = sitofp i64 " + b_op + " to double");
                            line("  " + fr + " = " + std::string(fop) + " double " + fa + ", " + fb);
                            line("  " + fbx + " = call i64 @nb_box_float(double " + fr + ")");
                            line("  store i64 " + fbx + ", ptr " + slot);
                            line("  br label %" + l_dn);
                            line(l_dn + ":");
                            line("  " + res_raw + " = load i64, ptr " + slot);
                            vname[vid] = convert_from_boxed(res_raw, in.type);
                        }
                        break;
                    }
                    case Op::IMod: {
                        std::string a = as_i64(in.operands[0]);
                        std::string b_op = as_i64(in.operands[1]);
                        if (in.type == Ty::Int48) {
                            // fast non-negative modulo for 2147483647
                            int64_t mod_c = 0;
                            const Inst &bi = f.inst(in.operands[1]);
                            if (bi.op == Op::IConst) {
                                mod_c = bi.imm_int;
                            } else if (bi.op == Op::LoadGlobal && global_const_ints.count(bi.imm_u32)) {
                                mod_c = global_const_ints.at(bi.imm_u32);
                            }
                            if (mod_c == 2147483647LL) {
                                std::string nn = tmp("mnn");
                                std::string l_pos = "mpos_" + std::to_string(tmp_id_++);
                                std::string l_neg = "mneg_" + std::to_string(tmp_id_++);
                                std::string l_dn = "mdn_" + std::to_string(tmp_id_++);
                                line("  " + nn + " = icmp sge i64 " + a + ", 0");
                                line("  br i1 " + nn + ", label %" + l_pos + ", label %" + l_neg + ", !prof !7");
                                line(l_pos + ":");
                                std::string lo1 = tmp("mlo1"), hi1 = tmp("mhi1"), t1 = tmp("mt1");
                                std::string lo2 = tmp("mlo2"), hi2 = tmp("mhi2"), t2 = tmp("mt2");
                                std::string is_m = tmp("mism"), rp = tmp("mrp");
                                line("  " + lo1 + " = and i64 " + a + ", 2147483647");
                                line("  " + hi1 + " = lshr i64 " + a + ", 31");
                                line("  " + t1 + " = add nuw nsw i64 " + lo1 + ", " + hi1);
                                line("  " + lo2 + " = and i64 " + t1 + ", 2147483647");
                                line("  " + hi2 + " = lshr i64 " + t1 + ", 31");
                                line("  " + t2 + " = add nuw nsw i64 " + lo2 + ", " + hi2);
                                line("  " + is_m + " = icmp eq i64 " + t2 + ", 2147483647");
                                line("  " + rp + " = select i1 " + is_m + ", i64 0, i64 " + t2);
                                line("  br label %" + l_dn);
                                line(l_neg + ":");
                                std::string rn = tmp("mrn");
                                line("  " + rn + " = srem i64 " + a + ", 2147483647");
                                line("  br label %" + l_dn);
                                line(l_dn + ":");
                                std::string r = tmp("im");
                                line("  " + r + " = phi i64 [ " + rp + ", %" + l_pos + " ], [ " + rn + ", %" + l_neg + " ]");
                                vname[vid] = r;
                                break;
                            }
                            std::string r = tmp("im");
                            line("  " + r + " = srem i64 " + a + ", " + b_op);
                            vname[vid] = r;
                        } else {
                            const std::string slot = "%tmp_i64";
                            std::string z = tmp("mz");
                            std::string l_z = "mz_" + std::to_string(tmp_id_++);
                            std::string l_nz = "mnz_" + std::to_string(tmp_id_++);
                            std::string l_dn = "mdn_" + std::to_string(tmp_id_++);
                            line("  " + z + " = icmp eq i64 " + b_op + ", 0");
                            line("  br i1 " + z + ", label %" + l_z + ", label %" + l_nz);
                            line(l_z + ":");
                            line("  store i64 9221120237041090560, ptr " + slot);
                            line("  br label %" + l_dn);
                            line(l_nz + ":");
                            std::string rem = tmp("rem"), bx = tmp("mbx");
                            line("  " + rem + " = srem i64 " + a + ", " + b_op);
                            line("  " + bx + " = call i64 @nb_box_int(i64 " + rem + ")");
                            line("  store i64 " + bx + ", ptr " + slot);
                            line("  br label %" + l_dn);
                            line(l_dn + ":");
                            std::string res = tmp("mr");
                            line("  " + res + " = load i64, ptr " + slot);
                            vname[vid] = res;
                        }
                        break;
                    }
                    case Op::INeg: {
                        if (in.type == Ty::Float) {
                            std::string a = as_f64(in.operands[0]);
                            std::string r = tmp("fneg");
                            line("  " + r + " = fneg double " + a);
                            vname[vid] = r;
                        } else if (in.type == Ty::Int48) {
                            std::string a = as_i64(in.operands[0]);
                            std::string r = tmp("neg");
                            line("  " + r + " = sub i64 0, " + a);
                            vname[vid] = r;
                        } else {
                            vname[vid] = emit_stack_helper("jit_neg_op", in.operands, "", true, in.type);
                        }
                        break;
                    }
                    case Op::IAnd:
                    case Op::IOr:
                    case Op::IXor:
                    case Op::IShl:
                    case Op::IShr: {
                        if (f.inst(in.operands[0]).type != Ty::Int48 || f.inst(in.operands[1]).type != Ty::Int48) {
                            const char *helper = (in.op == Op::IAnd)   ? "jit_bit_and"
                                                 : (in.op == Op::IOr)  ? "jit_bit_or"
                                                 : (in.op == Op::IXor) ? "jit_bit_xor"
                                                 : (in.op == Op::IShl) ? "jit_lshift"
                                                                       : "jit_rshift";
                            vname[vid] = emit_stack_helper(helper, in.operands, "", true, in.type);
                            break;
                        }
                        // bitwise ops use signed 32-bit integers
                        std::string a = as_i64(in.operands[0]);
                        std::string b_op = as_i64(in.operands[1]);
                        std::string a32 = tmp("a32"), b32 = tmp("b32"), r32 = tmp("r32"), r64 = tmp("r64");
                        line("  " + a32 + " = trunc i64 " + a + " to i32");
                        line("  " + b32 + " = trunc i64 " + b_op + " to i32");
                        if (in.op == Op::IAnd) {
                            line("  " + r32 + " = and i32 " + a32 + ", " + b32);
                        } else if (in.op == Op::IOr) {
                            line("  " + r32 + " = or i32 " + a32 + ", " + b32);
                        } else if (in.op == Op::IXor) {
                            line("  " + r32 + " = xor i32 " + a32 + ", " + b32);
                        } else if (in.op == Op::IShl) {
                            std::string sh = tmp("sh");
                            line("  " + sh + " = and i32 " + b32 + ", 31");
                            line("  " + r32 + " = shl i32 " + a32 + ", " + sh);
                        } else {
                            std::string sh = tmp("sh");
                            line("  " + sh + " = and i32 " + b32 + ", 31");
                            line("  " + r32 + " = ashr i32 " + a32 + ", " + sh);
                        }
                        line("  " + r64 + " = sext i32 " + r32 + " to i64");
                        vname[vid] = r64;
                        break;
                    }
                    case Op::INot: {
                        if (f.inst(in.operands[0]).type != Ty::Int48) {
                            vname[vid] = emit_stack_helper("jit_bit_not", in.operands, "", true, in.type);
                            break;
                        }
                        std::string a = as_i64(in.operands[0]);
                        std::string a32 = tmp("a32"), r32 = tmp("r32"), r64 = tmp("r64");
                        line("  " + a32 + " = trunc i64 " + a + " to i32");
                        line("  " + r32 + " = xor i32 " + a32 + ", -1");
                        line("  " + r64 + " = sext i32 " + r32 + " to i64");
                        vname[vid] = r64;
                        break;
                    }
                    case Op::FAdd:
                    case Op::FSub:
                    case Op::FMul:
                    case Op::FDiv: {
                        std::string a = as_f64(in.operands[0]);
                        std::string b_op = as_f64(in.operands[1]);
                        std::string r = tmp("f");
                        const char *fop =
                            (in.op == Op::FAdd) ? "fadd contract" : (in.op == Op::FSub ? "fsub contract" : (in.op == Op::FMul ? "fmul contract" : "fdiv"));
                        line("  " + r + " = " + std::string(fop) + " double " + a + ", " + b_op);
                        if (in.type == Ty::Float) {
                            vname[vid] = r;
                        } else {
                            std::string bx = tmp("fb");
                            line("  " + bx + " = call i64 @nb_box_float(double " + r + ")");
                            vname[vid] = bx;
                        }
                        break;
                    }
                    case Op::ICmpLt:
                    case Op::ICmpLe:
                    case Op::ICmpGt:
                    case Op::ICmpGe:
                    case Op::ICmpEq:
                    case Op::ICmpNe: {
                        std::string a = as_i64(in.operands[0]);
                        std::string b_op = as_i64(in.operands[1]);
                        const char *pred = (in.op == Op::ICmpLt)   ? "slt"
                                           : (in.op == Op::ICmpLe) ? "sle"
                                           : (in.op == Op::ICmpGt) ? "sgt"
                                           : (in.op == Op::ICmpGe) ? "sge"
                                           : (in.op == Op::ICmpEq) ? "eq"
                                                                   : "ne";
                        std::string r = tmp("ic");
                        line("  " + r + " = icmp " + std::string(pred) + " i64 " + a + ", " + b_op);
                        vname[vid] = r;
                        break;
                    }
                    case Op::FCmpLt:
                    case Op::FCmpLe:
                    case Op::FCmpGt:
                    case Op::FCmpGe:
                    case Op::FCmpEq:
                    case Op::FCmpNe: {
                        std::string a = as_f64(in.operands[0]);
                        std::string b_op = as_f64(in.operands[1]);
                        const char *pred = (in.op == Op::FCmpLt)   ? "olt"
                                           : (in.op == Op::FCmpLe) ? "ole"
                                           : (in.op == Op::FCmpGt) ? "ogt"
                                           : (in.op == Op::FCmpGe) ? "oge"
                                           : (in.op == Op::FCmpEq) ? "oeq"
                                                                   : "une";
                        std::string r = tmp("fc");
                        line("  " + r + " = fcmp " + std::string(pred) + " double " + a + ", " + b_op);
                        vname[vid] = r;
                        break;
                    }
                    case Op::Not: {
                        std::string c = as_i1(in.operands[0]);
                        std::string r = tmp("not");
                        line("  " + r + " = xor i1 " + c + ", true");
                        vname[vid] = r;
                        break;
                    }
                    case Op::IsNone: {
                        const Ty ot = f.inst(in.operands[0]).type;
                        if (ot == Ty::None) {
                            vname[vid] = "true";
                        } else if (ot == Ty::Int48 || ot == Ty::Float || ot == Ty::Bool) {
                            vname[vid] = "false";
                        } else {
                            std::string v = as_boxed(in.operands[0]);
                            std::string t = tmp("nt"), r = tmp("isn");
                            line("  " + t + " = lshr i64 " + v + ", 48");
                            line("  " + r + " = icmp eq i64 " + t + ", " + std::to_string(tag._none));
                            vname[vid] = r;
                        }
                        break;
                    }
                    case Op::DynAdd:
                    case Op::DynSub:
                    case Op::DynMul:
                    case Op::DynMod:
                    case Op::DynDiv: {
                        auto is_scalar_numeric = [&](ValueId v) {
                            const Ty t = f.inst(v).type;
                            return (t == Ty::Int48 || t == Ty::Float || t == Ty::Number) && is_provably_scalar(v, 0);
                        };
                        if (in.type == Ty::Float && in.operands.size() == 2 && is_scalar_numeric(in.operands[0]) && is_scalar_numeric(in.operands[1])) {
                            const std::string a = as_f64(in.operands[0]);
                            const std::string b_op = as_f64(in.operands[1]);
                            const std::string r = tmp("f");
                            if (in.op == Op::DynDiv) {
                                const std::string nz = tmp("fdnz"), q = tmp("fdq"), nanv = tmp("fdnan");
                                line("  " + nz + " = fcmp une double " + b_op + ", 0.000000e+00");
                                line("  " + q + " = fdiv double " + a + ", " + b_op);
                                line("  " + nanv + " = bitcast i64 9221120237041090560 to double");
                                line("  " + r + " = select i1 " + nz + ", double " + q + ", double " + nanv);
                            } else if (in.op == Op::DynMod) {
                                line("  " + r + " = frem double " + a + ", " + b_op);
                            } else {
                                const char *fop = (in.op == Op::DynAdd) ? "fadd contract" : (in.op == Op::DynSub ? "fsub contract" : "fmul contract");
                                line("  " + r + " = " + std::string(fop) + " double " + a + ", " + b_op);
                            }
                            vname[vid] = r;
                            break;
                        }
                        if (in.op == Op::DynDiv) {
                            vname[vid] = emit_stack_helper("jit_div_op", in.operands, "", true, in.type);
                            break;
                        }
                        // skip DynAdd when its only real use is a fused modulo 2147483647
                        if (in.op == Op::DynAdd && in.operands.size() == 2) {
                            int uses = 0;
                            bool fused_to_m31 = false;
                            for (const Block &ub : f.blocks) {
                                for (ValueId uvid : ub.insts) {
                                    const Inst &ui = f.inst(uvid);
                                    if (ui.op == Op::Pop) {
                                        continue;
                                    }
                                    for (size_t oi = 0; oi < ui.operands.size(); ++oi) {
                                        if (ui.operands[oi] == vid) {
                                            uses++;
                                            if (oi == 0 && ui.op == Op::DynMod && ui.operands.size() == 2) {
                                                const Inst &mbi = f.inst(ui.operands[1]);
                                                int64_t mc = 0;
                                                if (mbi.op == Op::IConst) {
                                                    mc = mbi.imm_int;
                                                } else if (mbi.op == Op::LoadGlobal && global_const_ints.count(mbi.imm_u32)) {
                                                    mc = global_const_ints.at(mbi.imm_u32);
                                                }
                                                if (mc == 2147483647LL) {
                                                    fused_to_m31 = true;
                                                }
                                            }
                                        }
                                    }
                                }
                                if (ub.terminator != InvalidValue) {
                                    const Inst &ti = f.inst(ub.terminator);
                                    for (ValueId opv : ti.operands) {
                                        if (opv == vid) {
                                            uses++;
                                        }
                                    }
                                }
                            }
                            if (uses == 1 && fused_to_m31) {
                                break;
                            }
                        }
                        const bool both_scalar = is_provably_scalar(in.operands[0], 0) && is_provably_scalar(in.operands[1], 0);
                        std::string raw = tmp("dar");
                        if (in.op == Op::DynMod) {
                            int64_t mod_c = 0;
                            const Inst &bi = f.inst(in.operands[1]);
                            if (bi.op == Op::IConst) {
                                mod_c = bi.imm_int;
                            } else if (bi.op == Op::LoadGlobal && global_const_ints.count(bi.imm_u32)) {
                                mod_c = global_const_ints.at(bi.imm_u32);
                            }
                            if (mod_c == 2147483647LL) {
                                // fused Int48 add, sub or small mul with mod M31 always fits in Int48
                                const Inst &ai = f.inst(in.operands[0]);
                                bool fused = false;
                                if ((ai.op == Op::IAdd || ai.op == Op::ISub || ai.op == Op::IMul) && ai.operands.size() == 2 &&
                                    f.inst(ai.operands[0]).type == Ty::Int48 && f.inst(ai.operands[1]).type == Ty::Int48) {
                                    bool safe_i64 = (ai.op != Op::IMul);
                                    if (ai.op == Op::IMul) {
                                        const Inst &mc0 = f.inst(ai.operands[0]);
                                        const Inst &mc1 = f.inst(ai.operands[1]);
                                        if (mc1.op == Op::IConst && mc1.imm_int >= -65535 && mc1.imm_int <= 65535) {
                                            safe_i64 = true;
                                        } else if (mc0.op == Op::IConst && mc0.imm_int >= -65535 && mc0.imm_int <= 65535) {
                                            safe_i64 = true;
                                        }
                                    }
                                    if (safe_i64) {
                                        std::string x = as_i64(ai.operands[0]);
                                        std::string y = as_i64(ai.operands[1]);
                                        std::string av = tmp("mfa");
                                        const char *aop = (ai.op == Op::IAdd) ? "add nsw" : (ai.op == Op::ISub) ? "sub nsw" : "mul nsw";
                                        line("  " + av + " = " + std::string(aop) + " i64 " + x + ", " + y);
                                        std::string nn = tmp("mfnn"), l_p = "mfp_" + std::to_string(tmp_id_++);
                                        std::string l_n = "mfn_" + std::to_string(tmp_id_++), l_d = "mfd_" + std::to_string(tmp_id_++);
                                        std::string lo1 = tmp("mfl1"), hi1 = tmp("mfh1"), t1 = tmp("mft1");
                                        std::string lo2 = tmp("mfl2"), hi2 = tmp("mfh2"), t2 = tmp("mft2");
                                        std::string ism = tmp("mfi"), rp = tmp("mfrp"), rn = tmp("mfrn"), res = tmp("mfr");
                                        line("  " + nn + " = icmp sge i64 " + av + ", 0");
                                        line("  br i1 " + nn + ", label %" + l_p + ", label %" + l_n + ", !prof !7");
                                        line(l_p + ":");
                                        line("  " + lo1 + " = and i64 " + av + ", 2147483647");
                                        line("  " + hi1 + " = lshr i64 " + av + ", 31");
                                        line("  " + t1 + " = add nuw nsw i64 " + lo1 + ", " + hi1);
                                        line("  " + lo2 + " = and i64 " + t1 + ", 2147483647");
                                        line("  " + hi2 + " = lshr i64 " + t1 + ", 31");
                                        line("  " + t2 + " = add nuw nsw i64 " + lo2 + ", " + hi2);
                                        line("  " + ism + " = icmp eq i64 " + t2 + ", 2147483647");
                                        line("  " + rp + " = select i1 " + ism + ", i64 0, i64 " + t2);
                                        line("  br label %" + l_d);
                                        line(l_n + ":");
                                        line("  " + rn + " = srem i64 " + av + ", 2147483647");
                                        line("  br label %" + l_d);
                                        line(l_d + ":");
                                        line("  " + res + " = phi i64 [ " + rp + ", %" + l_p + " ], [ " + rn + ", %" + l_n + " ]");
                                        if (in.type == Ty::Int48) {
                                            vname[vid] = res;
                                        } else {
                                            std::string bx = tmp("mfbx");
                                            line("  " + bx + " = call i64 @nb_box_int(i64 " + res + ")");
                                            vname[vid] = convert_from_boxed(bx, in.type);
                                        }
                                        fused = true;
                                    }
                                }
                                if (fused) {
                                    break;
                                }
                                if (ai.op == Op::DynAdd && ai.operands.size() == 2) {
                                    std::string da = as_boxed(ai.operands[0]);
                                    std::string db = as_boxed(ai.operands[1]);
                                    line("  " + raw + " = call i64 @aot_dyn_add_mod_m31(ptr %vm, i64 " + da + ", i64 " + db + ")");
                                    if (!both_scalar) {
                                        emit_check_bail();
                                    }
                                    vname[vid] = convert_from_boxed(raw, in.type);
                                    break;
                                }
                                std::string ab = as_boxed(in.operands[0]);
                                line("  " + raw + " = call i64 @aot_dyn_mod_m31(ptr %vm, i64 " + ab + ")");
                            } else {
                                std::string ab = as_boxed(in.operands[0]);
                                std::string bb = as_boxed(in.operands[1]);
                                line("  " + raw + " = call i64 @aot_dyn_mod(ptr %vm, i64 " + ab + ", i64 " + bb + ")");
                            }
                        } else {
                            const char *dfn = (in.op == Op::DynAdd) ? "@aot_dyn_add" : (in.op == Op::DynSub) ? "@aot_dyn_sub" : "@aot_dyn_mul";
                            std::string ab = as_boxed(in.operands[0]);
                            std::string bb = as_boxed(in.operands[1]);
                            line("  " + raw + " = call i64 " + std::string(dfn) + "(ptr %vm, i64 " + ab + ", i64 " + bb + ")");
                        }
                        if (!both_scalar) {
                            emit_check_bail();
                        }
                        vname[vid] = convert_from_boxed(raw, in.type);
                        break;
                    }
                    case Op::DynCmpLt:
                    case Op::DynCmpLe:
                    case Op::DynCmpGt:
                    case Op::DynCmpGe:
                    case Op::DynCmpEq:
                    case Op::DynCmpNe:
                    case Op::DynStrictCmpEq:
                    case Op::DynStrictCmpNe: {
                        const bool is_eq_op = (in.op == Op::DynCmpEq || in.op == Op::DynCmpNe || in.op == Op::DynStrictCmpEq || in.op == Op::DynStrictCmpNe);
                        const bool eq_true = (in.op == Op::DynCmpEq || in.op == Op::DynStrictCmpEq);
                        // unboxed int array element never equals Int48 for a hole or out of bounds value
                        if (is_eq_op) {
                            const ValueId op0 = in.operands[0];
                            const ValueId op1 = in.operands[1];
                            const bool l_ua_r_i48 = !ua_raw_i64[op0].empty() && f.inst(op1).type == Ty::Int48;
                            const bool l_i48_r_ua = !ua_raw_i64[op1].empty() && f.inst(op0).type == Ty::Int48;
                            if (l_ua_r_i48 || l_i48_r_ua) {
                                const std::string lhs = l_ua_r_i48 ? ua_raw_i64[op0] : as_i64(op0);
                                const std::string rhs = l_ua_r_i48 ? as_i64(op1) : ua_raw_i64[op1];
                                std::string r = tmp("uaeq");
                                line("  " + r + " = icmp " + std::string(eq_true ? "eq" : "ne") + " i64 " + lhs + ", " + rhs);
                                vname[vid] = r;
                                break;
                            }
                        }
                        std::string ab = as_boxed(in.operands[0]);
                        std::string bb = as_boxed(in.operands[1]);
                        const char *pred = (in.op == Op::DynCmpLt)                                  ? "slt"
                                           : (in.op == Op::DynCmpLe)                                ? "sle"
                                           : (in.op == Op::DynCmpGt)                                ? "sgt"
                                           : (in.op == Op::DynCmpGe)                                ? "sge"
                                           : (in.op == Op::DynCmpEq || in.op == Op::DynStrictCmpEq) ? "eq"
                                                                                                    : "ne";
                        const char *helper = (in.op == Op::DynCmpLt)         ? "jit_lt"
                                             : (in.op == Op::DynCmpLe)       ? "jit_le"
                                             : (in.op == Op::DynCmpGt)       ? "jit_gt"
                                             : (in.op == Op::DynCmpGe)       ? "jit_ge"
                                             : (in.op == Op::DynCmpEq)       ? "jit_eq"
                                             : (in.op == Op::DynCmpNe)       ? "jit_ne"
                                             : (in.op == Op::DynStrictCmpEq) ? "jit_strict_eq"
                                                                             : "jit_strict_ne";
                        const std::string slot = "%tmp_i1";
                        std::string l_fast = "dcf_" + std::to_string(tmp_id_++);
                        std::string l_slow = "dcs_" + std::to_string(tmp_id_++);
                        std::string l_done = "dcd_" + std::to_string(tmp_id_++);
                        if (is_eq_op) {
                            // fast equality for equal non-float values
                            std::string er = tmp("dcer"), nf = tmp("dcnf"), eok = tmp("dceok");
                            std::string l_eq_hit = "dceh_" + std::to_string(tmp_id_++);
                            std::string l_chk_int = "dcci_" + std::to_string(tmp_id_++);
                            line("  " + er + " = icmp eq i64 " + ab + ", " + bb);
                            line("  " + nf + " = icmp uge i64 " + ab + ", 18445336698825998336");
                            line("  " + eok + " = and i1 " + er + ", " + nf);
                            line("  br i1 " + eok + ", label %" + l_eq_hit + ", label %" + l_chk_int);
                            line(l_eq_hit + ":");
                            line("  store i1 " + std::string(eq_true ? "true" : "false") + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_chk_int + ":");
                            // fast unequal check for string literals
                            const Inst &in0 = f.inst(in.operands[0]);
                            const Inst &in1 = f.inst(in.operands[1]);
                            const bool a_cstr =
                                (in0.op == Op::LoadConst && in0.imm_u32 < fm.constants.size() && fm.constants[in0.imm_u32].type == Constant::Type::STRING &&
                                 fm.constants[in0.imm_u32].string_idx < chunk.strings.size());
                            const bool b_cstr =
                                (in1.op == Op::LoadConst && in1.imm_u32 < fm.constants.size() && fm.constants[in1.imm_u32].type == Constant::Type::STRING &&
                                 fm.constants[in1.imm_u32].string_idx < chunk.strings.size());
                            if (a_cstr != b_cstr) {
                                const std::string &other = a_cstr ? bb : ab;
                                const uint32_t lit_len = static_cast<uint32_t>(chunk.strings[fm.constants[(a_cstr ? in0 : in1).imm_u32].string_idx].size());
                                std::string oih = tmp("dsoh"), ohp = tmp("dshp"), ottp = tmp("dstp"), ott = tmp("dstt"), ois = tmp("dsis");
                                std::string oslp = tmp("dslp"), osl = tmp("dsll"), dlen = tmp("dsdl");
                                std::string l_chk_str = "dcschk_" + std::to_string(tmp_id_++);
                                std::string l_chk_len = "dcslen_" + std::to_string(tmp_id_++);
                                std::string l_ne_str = "dcsne_" + std::to_string(tmp_id_++);
                                line("  " + oih + " = call i1 @nb_is_heap(i64 " + other + ")");
                                line("  br i1 " + oih + ", label %" + l_chk_str + ", label %" + l_slow + ", !prof !7");
                                line(l_chk_str + ":");
                                line("  " + ohp + " = call ptr @nb_heap_ptr(i64 " + other + ")");
                                line("  " + ottp + " = getelementptr inbounds i8, ptr " + ohp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                                line("  " + ott + " = load i8, ptr " + ottp + ", !tbaa !5");
                                line("  " + ois + " = icmp eq i8 " + ott + ", " + std::to_string(tag._string));
                                line("  br i1 " + ois + ", label %" + l_chk_len + ", label %" + l_slow + ", !prof !7");
                                line(l_chk_len + ":");
                                line("  " + oslp + " = getelementptr inbounds i8, ptr " + ohp + ", i64 " + std::to_string(StringObjLenOff));
                                line("  " + osl + " = load i64, ptr " + oslp + ", !tbaa !5");
                                line("  " + dlen + " = icmp ne i64 " + osl + ", " + std::to_string(lit_len));
                                line("  br i1 " + dlen + ", label %" + l_ne_str + ", label %" + l_slow + ", !prof !7");
                                line(l_ne_str + ":");
                                line("  store i1 " + std::string(eq_true ? "false" : "true") + ", ptr " + slot);
                                line("  br label %" + l_done);
                                line(l_slow + ":");
                                std::string sv = emit_stack_helper(helper, in.operands, "", true, Ty::Bool, true);
                                line("  store i1 " + sv + ", ptr " + slot);
                                line("  br label %" + l_done);
                                line(l_done + ":");
                                std::string r = tmp("dcr");
                                line("  " + r + " = load i1, ptr " + slot);
                                vname[vid] = r;
                                break;
                            }
                            // fast check against None for Int48 and Bool values
                            const bool a_none = (f.inst(in.operands[0]).type == Ty::None);
                            const bool b_none = (f.inst(in.operands[1]).type == Ty::None);
                            if (a_none || b_none) {
                                std::string other = a_none ? bb : ab;
                                std::string oii = tmp("dcoi");
                                std::string l_ne_hit = "dcnh_" + std::to_string(tmp_id_++);
                                line("  " + oii + " = call i1 @nb_is_int(i64 " + other + ")");
                                line("  br i1 " + oii + ", label %" + l_ne_hit + ", label %" + l_slow);
                                line(l_ne_hit + ":");
                                line("  store i1 " + std::string(eq_true ? "false" : "true") + ", ptr " + slot);
                                line("  br label %" + l_done);
                                line(l_slow + ":");
                                std::string sv = emit_stack_helper(helper, in.operands, "", true, Ty::Bool, true);
                                line("  store i1 " + sv + ", ptr " + slot);
                                line("  br label %" + l_done);
                                line(l_done + ":");
                                std::string r = tmp("dcr");
                                line("  " + r + " = load i1, ptr " + slot);
                                vname[vid] = r;
                                break;
                            }
                        }
                        std::string ia = tmp("dc_ia"), ib = tmp("dc_ib"), both = tmp("dc_b");
                        line("  " + ia + " = call i1 @nb_is_int(i64 " + ab + ")");
                        line("  " + ib + " = call i1 @nb_is_int(i64 " + bb + ")");
                        line("  " + both + " = and i1 " + ia + ", " + ib);
                        line("  br i1 " + both + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                        line(l_fast + ":");
                        if (is_eq_op) {
                            // unequal Int48 values are guaranteed not equal
                            line("  store i1 " + std::string(eq_true ? "false" : "true") + ", ptr " + slot);
                            line("  br label %" + l_done);
                        } else {
                            std::string ua = tmp("ua"), ub = tmp("ub"), cr = tmp("cr");
                            line("  " + ua + " = call i64 @nb_unbox_int(i64 " + ab + ")");
                            line("  " + ub + " = call i64 @nb_unbox_int(i64 " + bb + ")");
                            line("  " + cr + " = icmp " + std::string(pred) + " i64 " + ua + ", " + ub);
                            line("  store i1 " + cr + ", ptr " + slot);
                            line("  br label %" + l_done);
                        }
                        line(l_slow + ":");
                        std::string sv = emit_stack_helper(helper, in.operands, "", true, Ty::Bool, true);
                        line("  store i1 " + sv + ", ptr " + slot);
                        line("  br label %" + l_done);
                        line(l_done + ":");
                        std::string r = tmp("dcr");
                        line("  " + r + " = load i1, ptr " + slot);
                        vname[vid] = r;
                        break;
                    }
                    case Op::LoadIndex: {
                        if (auto sjait = scalar_json_arr_idx_read.find(vid); sjait != scalar_json_arr_idx_read.end()) {
                            const uint32_t ps = std::get<0>(sjait->second);
                            const uint16_t off = std::get<1>(sjait->second);
                            const ValueId ap_vid = std::get<2>(sjait->second);
                            std::string ps_s = std::to_string(ps);
                            std::string okv = tmp("jpok"), l_f = "jpaf_" + std::to_string(tmp_id_++), l_s = "jpas_" + std::to_string(tmp_id_++),
                                        l_d = "jpad_" + std::to_string(tmp_id_++);
                            line("  " + okv + " = load i1, ptr %jpok_" + ps_s);
                            line("  br i1 " + okv + ", label %" + l_f + ", label %" + l_s + ", !prof !7");
                            line(l_f + ":");
                            std::string gep = tmp("jpap"), raw = tmp("jpav"), bx = tmp("jpab");
                            line("  " + gep + " = getelementptr inbounds [16 x i64], ptr %jpo_" + ps_s + ", i64 0, i64 " + std::to_string(off));
                            line("  " + raw + " = load i64, ptr " + gep);
                            line("  " + bx + " = call i64 @nb_box_int(i64 " + raw + ")");
                            line("  store i64 " + bx + ", ptr %tmp_i64");
                            line("  br label %" + l_d);
                            line(l_s + ":");
                            std::string ob = as_boxed(f.inst(ap_vid).operands[0]);
                            std::string pv = tmp("jpapv");
                            line(
                                "  " + pv + " = call i64 @aot_load_prop(ptr %vm, i64 " + ob + ", i32 " + std::to_string(f.inst(ap_vid).imm_u32) +
                                ", ptr @aot_prop_sh_" + std::to_string(obj_site_id_) + ", ptr @aot_prop_sl_" + std::to_string(obj_site_id_) + ")"
                            );
                            module_globals_.push_back("@aot_prop_sh_" + std::to_string(obj_site_id_) + " = internal global ptr null, align 8");
                            module_globals_.push_back("@aot_prop_sl_" + std::to_string(obj_site_id_) + " = internal global i32 0, align 4");
                            obj_site_id_++;
                            emit_check_bail();
                            std::string base = tmp("hsp"), ep0 = tmp("hep"), ep1 = tmp("hep"), ne = tmp("hne"), epp = tmp("hepp");
                            line("  " + base + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                            line("  " + ep0 + " = getelementptr i64, ptr " + base + ", i64 0");
                            line("  store i64 " + pv + ", ptr " + ep0);
                            line("  " + ep1 + " = getelementptr i64, ptr " + base + ", i64 1");
                            std::string idx_b = as_boxed(in.operands[1]);
                            line("  store i64 " + idx_b + ", ptr " + ep1);
                            line("  " + ne + " = getelementptr i64, ptr " + base + ", i64 2");
                            line("  " + epp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                            line("  store ptr " + ne + ", ptr " + epp);
                            line("  call void @jit_get_index(ptr %vm) #0");
                            emit_check_bail();
                            std::string rp = tmp("hrp"), top = tmp("htop"), sv = tmp("hraw");
                            line("  " + rp + " = load ptr, ptr " + epp);
                            line("  " + top + " = getelementptr i8, ptr " + rp + ", i64 -8");
                            line("  " + sv + " = load i64, ptr " + top);
                            line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                            line("  store i64 " + sv + ", ptr %tmp_i64");
                            line("  br label %" + l_d);
                            line(l_d + ":");
                            std::string res = tmp("jpares");
                            line("  " + res + " = load i64, ptr %tmp_i64");
                            vname[vid] = convert_from_boxed(res, in.type);
                            break;
                        }
                        auto lit_sl = loadidx_slice_slot.find(vid);
                        if (lit_sl != loadidx_slice_slot.end()) {
                            int sp_s = ssplit_slot_of(in.operands[0]);
                            if (sp_s >= 0) {
                                std::string sp_id = std::to_string(sp_s);
                                std::string kv_id = std::to_string(lit_sl->second);
                                std::string cnt = tmp("spcnt"), okc = tmp("spokc");
                                std::string l_chk = "splc_" + std::to_string(tmp_id_++);
                                std::string l_fast = "splf_" + std::to_string(tmp_id_++);
                                std::string l_slow = "spls_" + std::to_string(tmp_id_++);
                                std::string l_done = "spld_" + std::to_string(tmp_id_++);
                                line("  " + cnt + " = load i64, ptr %spc_" + sp_id);
                                line("  " + okc + " = icmp sge i64 " + cnt + ", 0");
                                line("  br i1 " + okc + ", label %" + l_chk + ", label %" + l_slow + ", !prof !7");
                                line(l_chk + ":");
                                std::string idx;
                                if (f.inst(in.operands[1]).type == Ty::Int48) {
                                    idx = as_i64(in.operands[1]);
                                } else {
                                    std::string ib = as_boxed(in.operands[1]);
                                    std::string ii = tmp("spii");
                                    std::string l_oki = "spoki_" + std::to_string(tmp_id_++);
                                    line("  " + ii + " = call i1 @nb_is_int(i64 " + ib + ")");
                                    line("  br i1 " + ii + ", label %" + l_oki + ", label %" + l_slow + ", !prof !7");
                                    line(l_oki + ":");
                                    idx = tmp("spui");
                                    line("  " + idx + " = call i64 @nb_unbox_int(i64 " + ib + ")");
                                }
                                std::string inb = tmp("spib");
                                line("  " + inb + " = icmp ult i64 " + idx + ", " + cnt);
                                line("  br i1 " + inb + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                                line(l_fast + ":");
                                std::string pp = tmp("sppp"), pv = tmp("sppv"), lp = tmp("splp"), lv = tmp("splv");
                                line("  " + pp + " = getelementptr inbounds [32 x ptr], ptr %spp_" + sp_id + ", i64 0, i64 " + idx);
                                line("  " + pv + " = load ptr, ptr " + pp);
                                line("  " + lp + " = getelementptr inbounds [32 x i64], ptr %spl_" + sp_id + ", i64 0, i64 " + idx);
                                line("  " + lv + " = load i64, ptr " + lp);
                                line("  store ptr " + pv + ", ptr %slp_" + kv_id);
                                line("  store i64 " + lv + ", ptr %sll_" + kv_id);
                                line("  store i64 " + std::to_string(nb.none_tag) + ", ptr %tmp_i64");
                                line("  br label %" + l_done);
                                line(l_slow + ":");
                                line("  store i64 -1, ptr %sll_" + kv_id);
                                std::string sv = call_helper("jit_get_index", in.operands, "", true, Ty::Unknown, true);
                                line("  store i64 " + sv + ", ptr %tmp_i64");
                                line("  br label %" + l_done);
                                line(l_done + ":");
                                std::string raw = tmp("splr");
                                line("  " + raw + " = load i64, ptr %tmp_i64");
                                vname[vid] = raw;
                                break;
                            }
                        }
                        if (auto f2li = flat2d_li_view.find(vid); f2li != flat2d_li_view.end()) {
                            const uint32_t vs = f2li->second;
                            const auto &fi = flat2d_infos[flat2d_view_map[vs]];
                            std::string id = std::to_string(fi.adj_slot);
                            std::string rows = tmp("f2r"), ok = tmp("f2ok"), idx;
                            if (f.inst(in.operands[1]).type == Ty::Int48) {
                                idx = as_i64(in.operands[1]);
                                line("  " + rows + " = load i64, ptr %f2r_" + id);
                                line("  " + ok + " = icmp ult i64 " + idx + ", " + rows);
                            } else if (!ua_raw_i64[in.operands[1]].empty()) {
                                // INT64_MIN hole or out of bounds value fails the unsigned compare
                                idx = ua_raw_i64[in.operands[1]];
                                line("  " + rows + " = load i64, ptr %f2r_" + id);
                                line("  " + ok + " = icmp ult i64 " + idx + ", " + rows);
                            } else {
                                std::string ib = as_boxed(in.operands[1]);
                                std::string ii = tmp("f2ii"), l_oki = "f2oi_" + std::to_string(tmp_id_++);
                                std::string l_bad = "f2bi_" + std::to_string(tmp_id_++), l_dn = "f2di_" + std::to_string(tmp_id_++);
                                line("  " + ii + " = call i1 @nb_is_int(i64 " + ib + ")");
                                line("  br i1 " + ii + ", label %" + l_oki + ", label %" + l_bad + ", !prof !7");
                                line(l_oki + ":");
                                std::string ui = tmp("f2ui"), r2 = tmp("f2r2"), inb = tmp("f2ib"), sel = tmp("f2sl");
                                line("  " + ui + " = call i64 @nb_unbox_int(i64 " + ib + ")");
                                line("  " + r2 + " = load i64, ptr %f2r_" + id);
                                line("  " + inb + " = icmp ult i64 " + ui + ", " + r2);
                                line("  " + sel + " = select i1 " + inb + ", i64 " + ui + ", i64 -1");
                                line("  store i64 " + sel + ", ptr %f2v_" + std::to_string(vs));
                                line("  br label %" + l_dn);
                                line(l_bad + ":");
                                line("  store i64 -1, ptr %f2v_" + std::to_string(vs));
                                line("  br label %" + l_dn);
                                line(l_dn + ":");
                                vname[vid] = "0";
                                break;
                            }
                            std::string sel = tmp("f2sl");
                            line("  " + sel + " = select i1 " + ok + ", i64 " + idx + ", i64 -1");
                            line("  store i64 " + sel + ", ptr %f2v_" + std::to_string(vs));
                            vname[vid] = "0";
                            break;
                        }
                        if (f.inst(in.operands[0]).op == Op::LoadSlot && flat2d_view_map.count(f.inst(in.operands[0]).imm_u32)) {
                            const uint32_t vs = f.inst(in.operands[0]).imm_u32;
                            const auto &fi = flat2d_infos[flat2d_view_map[vs]];
                            std::string id = std::to_string(fi.adj_slot);
                            std::string idx = as_i64(in.operands[1]);
                            if (flat2d_inbounds_loads.count(vid)) {
                                std::string rv = tmp("f2rv"), fp = tmp("f2fp"), base = tmp("f2bs"), pos = tmp("f2ps"), ep = tmp("f2ep"), val = tmp("f2vl");
                                line("  " + rv + " = load i64, ptr %f2v_" + std::to_string(vs));
                                line("  " + fp + " = load ptr, ptr %f2p_" + id);
                                line("  " + base + " = mul nuw nsw i64 " + rv + ", " + std::to_string(fi.degree));
                                line("  " + pos + " = add nuw nsw i64 " + base + ", " + idx);
                                if (fi.use_i32) {
                                    std::string v32 = tmp("f2v32");
                                    line("  " + ep + " = getelementptr inbounds i32, ptr " + fp + ", i64 " + pos);
                                    line("  " + v32 + " = load i32, ptr " + ep);
                                    line("  " + val + " = sext i32 " + v32 + " to i64");
                                } else {
                                    line("  " + ep + " = getelementptr inbounds i64, ptr " + fp + ", i64 " + pos);
                                    line("  " + val + " = load i64, ptr " + ep);
                                }
                                if (in.type == Ty::Int48) {
                                    vname[vid] = val;
                                } else {
                                    ua_raw_i64[vid] = val;
                                    std::string bx = tmp("f2bx");
                                    line("  " + bx + " = call i64 @nb_box_int(i64 " + val + ")");
                                    vname[vid] = convert_from_boxed(bx, in.type);
                                }
                                break;
                            }
                            std::string rv = tmp("f2rv"), rok = tmp("f2rok");
                            std::string jok = tmp("f2jok"), ok = tmp("f2ok");
                            std::string l_hit = "f2lh_" + std::to_string(tmp_id_++);
                            std::string l_oob = "f2lo_" + std::to_string(tmp_id_++);
                            std::string l_dn = "f2ld_" + std::to_string(tmp_id_++);
                            line("  " + rv + " = load i64, ptr %f2v_" + std::to_string(vs));
                            line("  " + rok + " = icmp sge i64 " + rv + ", 0");
                            line("  " + jok + " = icmp ult i64 " + idx + ", " + std::to_string(fi.degree));
                            line("  " + ok + " = and i1 " + rok + ", " + jok);
                            line("  br i1 " + ok + ", label %" + l_hit + ", label %" + l_oob + ", !prof !7");
                            line(l_hit + ":");
                            std::string fp = tmp("f2fp"), base = tmp("f2bs"), pos = tmp("f2ps"), ep = tmp("f2ep"), val = tmp("f2vl");
                            line("  " + fp + " = load ptr, ptr %f2p_" + id);
                            line("  " + base + " = mul nuw nsw i64 " + rv + ", " + std::to_string(fi.degree));
                            line("  " + pos + " = add nuw nsw i64 " + base + ", " + idx);
                            if (fi.use_i32) {
                                std::string v32 = tmp("f2v32");
                                line("  " + ep + " = getelementptr inbounds i32, ptr " + fp + ", i64 " + pos);
                                line("  " + v32 + " = load i32, ptr " + ep);
                                line("  " + val + " = sext i32 " + v32 + " to i64");
                            } else {
                                line("  " + ep + " = getelementptr inbounds i64, ptr " + fp + ", i64 " + pos);
                                line("  " + val + " = load i64, ptr " + ep);
                            }
                            line("  br label %" + l_dn);
                            line(l_oob + ":");
                            line("  br label %" + l_dn);
                            line(l_dn + ":");
                            if (in.type == Ty::Int48) {
                                std::string pr = tmp("f2pr");
                                line("  " + pr + " = phi i64 [ " + val + ", %" + l_hit + " ], [ 0, %" + l_oob + " ]");
                                vname[vid] = pr;
                            } else {
                                std::string pr = tmp("f2pr");
                                line("  " + pr + " = phi i64 [ " + val + ", %" + l_hit + " ], [ -9223372036854775808, %" + l_oob + " ]");
                                ua_raw_i64[vid] = pr;
                                std::string bx = tmp("f2bx"), is_h = tmp("f2ih"), sel = tmp("f2sel");
                                line("  " + is_h + " = icmp eq i64 " + pr + ", -9223372036854775808");
                                line("  " + bx + " = call i64 @nb_box_int(i64 " + pr + ")");
                                line("  " + sel + " = select i1 " + is_h + ", i64 " + std::to_string(nb.none_tag) + ", i64 " + bx);
                                vname[vid] = convert_from_boxed(sel, in.type);
                            }
                            break;
                        }
                        if (f.inst(in.operands[0]).op == Op::LoadSlot && iter_arr_slots.count(f.inst(in.operands[0]).imm_u32) && in.operands.size() == 2 &&
                            f.inst(in.operands[1]).type == Ty::Int48) {
                            const std::string sid = std::to_string(f.inst(in.operands[0]).imm_u32);
                            std::string bg = tmp("iabg"), ln = tmp("ialn"), idx = as_i64(in.operands[1]), inb = tmp("iab");
                            std::string slot = "%tmp_i64";
                            std::string l_ok = "iailf_" + std::to_string(tmp_id_++);
                            std::string l_oob = "iailo_" + std::to_string(tmp_id_++);
                            std::string l_dn = "iaild_" + std::to_string(tmp_id_++);
                            line("  " + bg + " = load ptr, ptr %ia_beg_" + sid);
                            line("  " + ln + " = load i64, ptr %ia_len_" + sid);
                            line("  " + inb + " = icmp ult i64 " + idx + ", " + ln);
                            line("  br i1 " + inb + ", label %" + l_ok + ", label %" + l_oob + ", !prof !7");
                            line(l_ok + ":");
                            std::string ep = tmp("iaep"), ev = tmp("iaev");
                            line("  " + ep + " = getelementptr inbounds i64, ptr " + bg + ", i64 " + idx);
                            line("  " + ev + " = load i64, ptr " + ep + ", !tbaa !6");
                            line("  store i64 " + ev + ", ptr " + slot);
                            line("  br label %" + l_dn);
                            line(l_oob + ":");
                            line("  store i64 " + std::to_string(nb.none_tag) + ", ptr " + slot);
                            line("  br label %" + l_dn);
                            line(l_dn + ":");
                            std::string raw = tmp("iair");
                            line("  " + raw + " = load i64, ptr " + slot);
                            vname[vid] = convert_from_boxed(raw, in.type);
                            break;
                        }
                        int ua_s = ua_slot_of(in.operands[0]);
                        if (ua_s >= 0) {
                            auto cit = const_int_arr_global.find(static_cast<uint32_t>(ua_s));
                            if (cit != const_int_arr_global.end()) {
                                const std::string &gname = cit->second.first;
                                const size_t clen = cit->second.second;
                                std::string idx = as_i64(in.operands[1]);
                                if (in.proven_inbounds && in.type == Ty::Int48) {
                                    std::string ep = tmp("caep"), v = tmp("cav");
                                    line("  " + ep + " = getelementptr inbounds [" + std::to_string(clen) + " x i64], ptr " + gname + ", i64 0, i64 " + idx);
                                    line("  " + v + " = load i64, ptr " + ep);
                                    vname[vid] = v;
                                    break;
                                }
                                const std::string slot = "%tmp_i64";
                                std::string inb = tmp("cab");
                                std::string l_fast = "calf_" + std::to_string(tmp_id_++);
                                std::string l_oob = "calo_" + std::to_string(tmp_id_++);
                                std::string l_done = "cald_" + std::to_string(tmp_id_++);
                                line("  " + inb + " = icmp ult i64 " + idx + ", " + std::to_string(clen));
                                line("  br i1 " + inb + ", label %" + l_fast + ", label %" + l_oob + ", !prof !7");
                                line(l_fast + ":");
                                std::string ep = tmp("caep"), v = tmp("cav");
                                line("  " + ep + " = getelementptr inbounds [" + std::to_string(clen) + " x i64], ptr " + gname + ", i64 0, i64 " + idx);
                                line("  " + v + " = load i64, ptr " + ep);
                                if (in.type == Ty::Int48) {
                                    line("  store i64 " + v + ", ptr " + slot);
                                } else {
                                    std::string bx = tmp("cabx");
                                    line("  " + bx + " = call i64 @nb_box_int(i64 " + v + ")");
                                    line("  store i64 " + bx + ", ptr " + slot);
                                }
                                line("  br label %" + l_done);
                                line(l_oob + ":");
                                line("  store i64 " + std::to_string(in.type == Ty::Int48 ? 0ULL : nb.none_tag) + ", ptr " + slot);
                                line("  br label %" + l_done);
                                line(l_done + ":");
                                std::string raw = tmp("calr");
                                line("  " + raw + " = load i64, ptr " + slot);
                                vname[vid] = (in.type == Ty::Int48) ? raw : convert_from_boxed(raw, in.type);
                                break;
                            }
                            const bool is_boxed_ua = slot_ua_is_boxed[ua_s];
                            const bool is_i32_ua = slot_ua_is_i32[ua_s];
                            const bool idx_is_i48 = f.inst(in.operands[1]).type == Ty::Int48;
                            std::string ss_id = std::to_string(ua_s);
                            const bool f2d_inb = idx_is_i48 && f.inst(in.operands[1]).op == Op::LoadSlot && f.inst(in.operands[1]).imm_u32 < orig_slots &&
                                                 slot_from_f2d_lt[f.inst(in.operands[1]).imm_u32] > 0 &&
                                                 slot_from_f2d_lt[f.inst(in.operands[1]).imm_u32] <= ua_filled_min_len[ua_s];
                            if (!is_boxed_ua && (in.proven_inbounds || f2d_inb) && idx_is_i48) {
                                std::string idx = as_i64(in.operands[1]);
                                std::string p = tmp("uap"), ep = tmp("uaep"), v = tmp("uav");
                                line("  " + p + " = load ptr, ptr %uap_" + ss_id);
                                if (is_i32_ua) {
                                    std::string v32 = tmp("uav32");
                                    line("  " + ep + " = getelementptr inbounds i32, ptr " + p + ", i64 " + idx);
                                    line("  " + v32 + " = load i32, ptr " + ep);
                                    line("  " + v + " = sext i32 " + v32 + " to i64");
                                } else {
                                    line("  " + ep + " = getelementptr inbounds i64, ptr " + p + ", i64 " + idx);
                                    line("  " + v + " = load i64, ptr " + ep);
                                }
                                if (in.type == Ty::Int48) {
                                    vname[vid] = v;
                                } else {
                                    ua_raw_i64[vid] = v;
                                    std::string bx = tmp("uabx");
                                    line("  " + bx + " = call i64 @nb_box_int(i64 " + v + ")");
                                    vname[vid] = convert_from_boxed(bx, in.type);
                                }
                                break;
                            }
                            const std::string slot = "%tmp_i64";
                            std::string l_fast = "ualf_" + std::to_string(tmp_id_++);
                            std::string l_oob = "ualo_" + std::to_string(tmp_id_++);
                            std::string l_done = "uald_" + std::to_string(tmp_id_++);
                            std::string idx;
                            if (idx_is_i48) {
                                idx = as_i64(in.operands[1]);
                            } else {
                                std::string ib = as_boxed(in.operands[1]);
                                std::string cb = tmp("uacb");
                                std::string ii = tmp("uaii");
                                std::string l_oki = "uaoki_" + std::to_string(tmp_id_++);
                                line("  " + cb + " = call i64 @aot_coerce_index_raw(i64 " + ib + ")");
                                line("  " + ii + " = call i1 @nb_is_int(i64 " + cb + ")");
                                line("  br i1 " + ii + ", label %" + l_oki + ", label %" + l_oob + ", !prof !7");
                                line(l_oki + ":");
                                idx = tmp("uaui");
                                line("  " + idx + " = call i64 @nb_unbox_int(i64 " + cb + ")");
                            }
                            std::string p = tmp("uap"), ln = tmp("ual"), inb = tmp("uab");
                            line("  " + p + " = load ptr, ptr %uap_" + ss_id);
                            line("  " + ln + " = load i64, ptr %ual_" + ss_id);
                            line("  " + inb + " = icmp ult i64 " + idx + ", " + ln);
                            line("  br i1 " + inb + ", label %" + l_fast + ", label %" + l_oob + ", !prof !7");
                            line(l_fast + ":");
                            std::string ep = tmp("uaep"), v = tmp("uav");
                            if (is_i32_ua) {
                                std::string v32 = tmp("uav32");
                                line("  " + ep + " = getelementptr inbounds i32, ptr " + p + ", i64 " + idx);
                                line("  " + v32 + " = load i32, ptr " + ep);
                                line("  " + v + " = sext i32 " + v32 + " to i64");
                            } else {
                                line("  " + ep + " = getelementptr inbounds i64, ptr " + p + ", i64 " + idx);
                                line("  " + v + " = load i64, ptr " + ep);
                            }
                            if (is_boxed_ua) {
                                line("  store i64 " + v + ", ptr " + slot);
                            } else if (in.type == Ty::Int48) {
                                line("  store i64 " + v + ", ptr " + slot);
                            } else {
                                std::string is_hole = tmp("uah"), bx = tmp("uabx"), sel = tmp("uasel");
                                line("  " + is_hole + " = icmp eq i64 " + v + ", " + (is_i32_ua ? "-2147483648" : "-9223372036854775808"));
                                line("  " + bx + " = call i64 @nb_box_int(i64 " + v + ")");
                                line("  " + sel + " = select i1 " + is_hole + ", i64 " + std::to_string(nb.none_tag) + ", i64 " + bx);
                                line("  store i64 " + sel + ", ptr " + slot);
                            }
                            line("  br label %" + l_done);
                            line(l_oob + ":");
                            line("  store i64 " + std::to_string((!is_boxed_ua && in.type == Ty::Int48) ? 0ULL : nb.none_tag) + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_done + ":");
                            if (!is_boxed_ua && in.type != Ty::Int48) {
                                std::string ur = tmp("uaraw");
                                line("  " + ur + " = phi i64 [ " + v + ", %" + l_fast + " ], [ -9223372036854775808, %" + l_oob + " ]");
                                ua_raw_i64[vid] = ur;
                            }
                            std::string raw = tmp("ualr");
                            line("  " + raw + " = load i64, ptr " + slot);
                            vname[vid] = (!is_boxed_ua && in.type == Ty::Int48) ? raw : convert_from_boxed(raw, in.type);
                            break;
                        }
                        // inline ArrayObj fast path
                        std::string arr_b = as_boxed(in.operands[0]);
                        const bool idx_is_i48 = f.inst(in.operands[1]).type == Ty::Int48;
                        if (in.proven_inbounds && idx_is_i48 && in.type == Ty::Int48) {
                            // unchecked int-array element load
                            std::string aptr = tmp("ap"), begp = tmp("abp"), beg = tmp("ab"), ep = tmp("aep"), raw = tmp("araw"), uv = tmp("auv");
                            std::string idx = as_i64(in.operands[1]);
                            line("  " + aptr + " = call ptr @nb_heap_ptr(i64 " + arr_b + ")");
                            line("  " + begp + " = getelementptr i8, ptr " + aptr + ", i64 " + std::to_string(ArrayVecStartOff));
                            line("  " + beg + " = load ptr, ptr " + begp + ", !tbaa !5");
                            line("  " + ep + " = getelementptr i64, ptr " + beg + ", i64 " + idx);
                            line("  " + raw + " = load i64, ptr " + ep + ", !tbaa !6");
                            line("  " + uv + " = call i64 @nb_unbox_int(i64 " + raw + ")");
                            vname[vid] = uv;
                            break;
                        }
                        const std::string slot = "%tmp_i64";
                        std::string l_chk_arr = "lia_" + std::to_string(tmp_id_++);
                        std::string l_chk_idx = "lii_" + std::to_string(tmp_id_++);
                        std::string l_fast = "lif_" + std::to_string(tmp_id_++);
                        std::string l_slow = "lis_" + std::to_string(tmp_id_++);
                        std::string l_done = "lid_" + std::to_string(tmp_id_++);
                        std::string aptr = tmp("lap");
                        if (in.proven_array_receiver) {
                            line("  " + aptr + " = call ptr @nb_heap_ptr(i64 " + arr_b + ")");
                            line("  br label %" + l_chk_idx);
                        } else {
                            std::string ih = tmp("lih");
                            line("  " + ih + " = call i1 @nb_is_heap(i64 " + arr_b + ")");
                            line("  br i1 " + ih + ", label %" + l_chk_arr + ", label %" + l_slow + ", !prof !7");
                            line(l_chk_arr + ":");
                            std::string ttp = tmp("lttp"), tt = tmp("ltt"), isa = tmp("lisa");
                            std::string l_chk_obj = "lico_" + std::to_string(tmp_id_++);
                            std::string l_obj_get = "liog_" + std::to_string(tmp_id_++);
                            line("  " + aptr + " = call ptr @nb_heap_ptr(i64 " + arr_b + ")");
                            line("  " + ttp + " = getelementptr i8, ptr " + aptr + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                            line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
                            line("  " + isa + " = icmp eq i8 " + tt + ", " + std::to_string(tag._array));
                            line("  br i1 " + isa + ", label %" + l_chk_idx + ", label %" + l_chk_obj + ", !prof !7");
                            line(l_chk_obj + ":");
                            std::string iso = tmp("liso"), isd = tmp("lisd");
                            std::string l_del_get = "lidg_" + std::to_string(tmp_id_++);
                            std::string l_not_del = "lind_" + std::to_string(tmp_id_++);
                            std::string kb = as_boxed(in.operands[1]);
                            line("  " + isd + " = icmp eq i8 " + tt + ", " + std::to_string(static_cast<int>(ValueTag::Delegate)));
                            line("  br i1 " + isd + ", label %" + l_del_get + ", label %" + l_not_del);
                            line(l_del_get + ":");
                            const bool prep_del =
                                f.inst(in.operands[0]).op == Op::LoadSlot && prepared_delegate_slots.count(f.inst(in.operands[0]).imm_u32) != 0;
                            const uint32_t devirt_get = (prep_del && prepared_delegate_trap_fn.count(f.inst(in.operands[0]).imm_u32))
                                                            ? prepared_delegate_trap_fn[f.inst(in.operands[0]).imm_u32][0]
                                                            : UINT32_MAX;
                            std::string dgv = emit_delegate_trap_fast(aptr, 0, kb, std::to_string(nb.none_tag), l_slow, prep_del, devirt_get);
                            line("  store i64 " + dgv + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_not_del + ":");
                            line("  " + iso + " = icmp eq i8 " + tt + ", " + std::to_string(static_cast<int>(ValueTag::Object)));
                            line("  br i1 " + iso + ", label %" + l_obj_get + ", label %" + l_slow);
                            line(l_obj_get + ":");
                            std::string ogv = tmp("liogv"), ogok = tmp("liogok");
                            std::string l_og_hit = "liogh_" + std::to_string(tmp_id_++);
                            line("  " + ogv + " = call i64 @aot_obj_get_raw(ptr %vm, i64 " + arr_b + ", i64 " + kb + ")");
                            line("  " + ogok + " = icmp ne i64 " + ogv + ", -1");
                            line("  br i1 " + ogok + ", label %" + l_og_hit + ", label %" + l_slow + ", !prof !7");
                            line(l_og_hit + ":");
                            emit_check_bail();
                            line("  store i64 " + ogv + ", ptr " + slot);
                            line("  br label %" + l_done);
                        }
                        line(l_chk_idx + ":");
                        std::string idx;
                        if (idx_is_i48) {
                            idx = as_i64(in.operands[1]);
                        } else {
                            std::string ib = as_boxed(in.operands[1]);
                            std::string ii = tmp("lii");
                            std::string l_ok_i = "lioki_" + std::to_string(tmp_id_++);
                            line("  " + ii + " = call i1 @nb_is_int(i64 " + ib + ")");
                            line("  br i1 " + ii + ", label %" + l_ok_i + ", label %" + l_slow + ", !prof !7");
                            line(l_ok_i + ":");
                            idx = tmp("lui");
                            line("  " + idx + " = call i64 @nb_unbox_int(i64 " + ib + ")");
                        }
                        std::string begp = tmp("lbp"), endp = tmp("lep"), beg = tmp("lb"), end = tmp("le");
                        line("  " + begp + " = getelementptr i8, ptr " + aptr + ", i64 " + std::to_string(ArrayVecStartOff));
                        line("  " + endp + " = getelementptr i8, ptr " + aptr + ", i64 " + std::to_string(ArrayVecFinishOff));
                        line("  " + beg + " = load ptr, ptr " + begp + ", !tbaa !5");
                        line("  " + end + " = load ptr, ptr " + endp + ", !tbaa !5");
                        if (!in.proven_inbounds) {
                            std::string bi = tmp("lbi"), ei = tmp("lei"), diff = tmp("ldiff"), len = tmp("llen"), inb = tmp("linb");
                            line("  " + bi + " = ptrtoint ptr " + beg + " to i64");
                            line("  " + ei + " = ptrtoint ptr " + end + " to i64");
                            line("  " + diff + " = sub i64 " + ei + ", " + bi);
                            line("  " + len + " = lshr i64 " + diff + ", 3");
                            line("  " + inb + " = icmp ult i64 " + idx + ", " + len);
                            line("  br i1 " + inb + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                        } else {
                            line("  br label %" + l_fast);
                        }
                        line(l_fast + ":");
                        std::string elp = tmp("lelp"), elv = tmp("lelv");
                        line("  " + elp + " = getelementptr i64, ptr " + beg + ", i64 " + idx);
                        line("  " + elv + " = load i64, ptr " + elp + ", !tbaa !6");
                        line("  store i64 " + elv + ", ptr " + slot);
                        line("  br label %" + l_done);
                        line(l_slow + ":");
                        std::string sv = call_helper("jit_get_index", in.operands, "", true, Ty::Unknown, true);
                        line("  store i64 " + sv + ", ptr " + slot);
                        line("  br label %" + l_done);
                        line(l_done + ":");
                        std::string raw = tmp("lir");
                        line("  " + raw + " = load i64, ptr " + slot);
                        vname[vid] = convert_from_boxed(raw, in.type);
                        break;
                    }
                    case Op::StoreIndex: {
                        int ua_s = ua_slot_of(in.operands[0]);
                        if (ua_s >= 0) {
                            auto cit = const_int_arr_global.find(static_cast<uint32_t>(ua_s));
                            if (cit != const_int_arr_global.end()) {
                                const std::string &gname = cit->second.first;
                                const size_t clen = cit->second.second;
                                std::string idx = as_i64(in.operands[1]);
                                if (in.proven_inbounds && in.type == Ty::Int48) {
                                    std::string ep = tmp("caep"), v = tmp("cav");
                                    line("  " + ep + " = getelementptr inbounds [" + std::to_string(clen) + " x i64], ptr " + gname + ", i64 0, i64 " + idx);
                                    line("  " + v + " = load i64, ptr " + ep);
                                    vname[vid] = v;
                                    break;
                                }
                                const std::string slot = "%tmp_i64";
                                std::string inb = tmp("cab");
                                std::string l_fast = "calf_" + std::to_string(tmp_id_++);
                                std::string l_oob = "calo_" + std::to_string(tmp_id_++);
                                std::string l_done = "cald_" + std::to_string(tmp_id_++);
                                line("  " + inb + " = icmp ult i64 " + idx + ", " + std::to_string(clen));
                                line("  br i1 " + inb + ", label %" + l_fast + ", label %" + l_oob + ", !prof !7");
                                line(l_fast + ":");
                                std::string ep = tmp("caep"), v = tmp("cav");
                                line("  " + ep + " = getelementptr inbounds [" + std::to_string(clen) + " x i64], ptr " + gname + ", i64 0, i64 " + idx);
                                line("  " + v + " = load i64, ptr " + ep);
                                if (in.type == Ty::Int48) {
                                    line("  store i64 " + v + ", ptr " + slot);
                                } else {
                                    std::string bx = tmp("cabx");
                                    line("  " + bx + " = call i64 @nb_box_int(i64 " + v + ")");
                                    line("  store i64 " + bx + ", ptr " + slot);
                                }
                                line("  br label %" + l_done);
                                line(l_oob + ":");
                                line("  store i64 " + std::to_string(in.type == Ty::Int48 ? 0ULL : nb.none_tag) + ", ptr " + slot);
                                line("  br label %" + l_done);
                                line(l_done + ":");
                                std::string raw = tmp("calr");
                                line("  " + raw + " = load i64, ptr " + slot);
                                vname[vid] = (in.type == Ty::Int48) ? raw : convert_from_boxed(raw, in.type);
                                break;
                            }
                            const bool is_boxed_ua = slot_ua_is_boxed[ua_s];
                            const bool is_i32_ua = slot_ua_is_i32[ua_s];
                            const bool idx_is_i48 = f.inst(in.operands[1]).type == Ty::Int48;
                            std::string ss_id = std::to_string(ua_s);
                            std::string val = is_boxed_ua ? as_boxed(in.operands[2]) : as_i64(in.operands[2]);
                            const bool f2d_inb_st = idx_is_i48 && f.inst(in.operands[1]).op == Op::LoadSlot && f.inst(in.operands[1]).imm_u32 < orig_slots &&
                                                    slot_from_f2d_lt[f.inst(in.operands[1]).imm_u32] > 0 &&
                                                    slot_from_f2d_lt[f.inst(in.operands[1]).imm_u32] <= ua_filled_min_len[ua_s];
                            if ((in.proven_inbounds || f2d_inb_st) && idx_is_i48) {
                                std::string idx = as_i64(in.operands[1]);
                                std::string p = tmp("uap"), ep = tmp("uaep");
                                line("  " + p + " = load ptr, ptr %uap_" + ss_id);
                                if (is_i32_ua) {
                                    std::string v32 = tmp("uav32");
                                    line("  " + v32 + " = trunc i64 " + val + " to i32");
                                    line("  " + ep + " = getelementptr inbounds i32, ptr " + p + ", i64 " + idx);
                                    line("  store i32 " + v32 + ", ptr " + ep);
                                } else {
                                    line("  " + ep + " = getelementptr inbounds i64, ptr " + p + ", i64 " + idx);
                                    line("  store i64 " + val + ", ptr " + ep);
                                }
                                if (is_boxed_ua) {
                                    vname[vid] = convert_from_boxed(val, in.type);
                                } else if (in.type == Ty::Int48) {
                                    vname[vid] = val;
                                } else {
                                    std::string bx = tmp("uasbx");
                                    line("  " + bx + " = call i64 @nb_box_int(i64 " + val + ")");
                                    vname[vid] = convert_from_boxed(bx, in.type);
                                }
                                break;
                            }
                            std::string l_fast = "uasf_" + std::to_string(tmp_id_++);
                            std::string l_slow = "uass_" + std::to_string(tmp_id_++);
                            std::string l_done = "uasd_" + std::to_string(tmp_id_++);
                            std::string idx;
                            if (idx_is_i48) {
                                idx = as_i64(in.operands[1]);
                            } else {
                                std::string ib = as_boxed(in.operands[1]);
                                std::string cb = tmp("uascb");
                                std::string ii = tmp("uasii");
                                std::string l_oki = "uasoki_" + std::to_string(tmp_id_++);
                                line("  " + cb + " = call i64 @aot_coerce_index_raw(i64 " + ib + ")");
                                line("  " + ii + " = call i1 @nb_is_int(i64 " + cb + ")");
                                line("  br i1 " + ii + ", label %" + l_oki + ", label %" + l_done + ", !prof !7");
                                line(l_oki + ":");
                                idx = tmp("uasui");
                                line("  " + idx + " = call i64 @nb_unbox_int(i64 " + cb + ")");
                            }
                            std::string p = tmp("uap"), ln = tmp("ual"), inb = tmp("uab");
                            std::string l_append = "uasa_" + std::to_string(tmp_id_++);
                            const bool skip_inline_append = (ua_filled_min_len[ua_s] > 0);
                            line("  " + p + " = load ptr, ptr %uap_" + ss_id);
                            line("  " + ln + " = load i64, ptr %ual_" + ss_id);
                            line("  " + inb + " = icmp ult i64 " + idx + ", " + ln);
                            line("  br i1 " + inb + ", label %" + l_fast + ", label %" + (skip_inline_append ? l_slow : l_append) + ", !prof !7");
                            line(l_fast + ":");
                            std::string ep = tmp("uaep");
                            if (is_i32_ua) {
                                std::string v32 = tmp("uav32");
                                line("  " + v32 + " = trunc i64 " + val + " to i32");
                                line("  " + ep + " = getelementptr inbounds i32, ptr " + p + ", i64 " + idx);
                                line("  store i32 " + v32 + ", ptr " + ep);
                            } else {
                                line("  " + ep + " = getelementptr inbounds i64, ptr " + p + ", i64 " + idx);
                                line("  store i64 " + val + ", ptr " + ep);
                            }
                            line("  br label %" + l_done);
                            line(l_append + ":");
                            std::string cap0 = tmp("uac0"), eq_ln = tmp("uaeq"), has_rm = tmp("uarm"), can_ap = tmp("uaap");
                            std::string l_do_ap = "uasda_" + std::to_string(tmp_id_++);
                            line("  " + cap0 + " = load i64, ptr %uac_" + ss_id);
                            line("  " + eq_ln + " = icmp eq i64 " + idx + ", " + ln);
                            line("  " + has_rm + " = icmp ult i64 " + ln + ", " + cap0);
                            line("  " + can_ap + " = and i1 " + eq_ln + ", " + has_rm);
                            line("  br i1 " + can_ap + ", label %" + l_do_ap + ", label %" + l_slow + ", !prof !7");
                            line(l_do_ap + ":");
                            std::string aep = tmp("uaaep"), ln1 = tmp("ualn1");
                            if (is_i32_ua) {
                                std::string v32 = tmp("uav32");
                                line("  " + v32 + " = trunc i64 " + val + " to i32");
                                line("  " + aep + " = getelementptr inbounds i32, ptr " + p + ", i64 " + ln);
                                line("  store i32 " + v32 + ", ptr " + aep);
                            } else {
                                line("  " + aep + " = getelementptr inbounds i64, ptr " + p + ", i64 " + ln);
                                line("  store i64 " + val + ", ptr " + aep);
                            }
                            line("  " + ln1 + " = add nuw i64 " + ln + ", 1");
                            line("  store i64 " + ln1 + ", ptr %ual_" + ss_id);
                            line("  br label %" + l_done);
                            line(l_slow + ":");
                            std::string cap = tmp("uac"), sr = tmp("uasr"), np = tmp("uanp"), nl = tmp("uanl"), nc = tmp("uanc");
                            line("  " + cap + " = load i64, ptr %uac_" + ss_id);
                            if (is_i32_ua) {
                                std::string v32 = tmp("uav32");
                                line("  " + v32 + " = trunc i64 " + val + " to i32");
                                line(
                                    "  " + sr + " = call { ptr, i64, i64 } @aot_ua_store_slow32(ptr " + p + ", ptr %uas_" + ss_id + ", i64 " + ln + ", i64 " +
                                    cap + ", i64 " + idx + ", i32 " + v32 + ") #0"
                                );
                            } else {
                                std::string hole_val = is_boxed_ua ? std::to_string(nb.none_tag) : "-9223372036854775808";
                                line(
                                    "  " + sr + " = call { ptr, i64, i64 } @aot_ua_store_slow(ptr " + p + ", ptr %uas_" + ss_id + ", i64 " + ln + ", i64 " +
                                    cap + ", i64 " + idx + ", i64 " + val + ", i64 " + hole_val + ") #0"
                                );
                            }
                            line("  " + np + " = extractvalue { ptr, i64, i64 } " + sr + ", 0");
                            line("  " + nl + " = extractvalue { ptr, i64, i64 } " + sr + ", 1");
                            line("  " + nc + " = extractvalue { ptr, i64, i64 } " + sr + ", 2");
                            line("  store ptr " + np + ", ptr %uap_" + ss_id);
                            line("  store i64 " + nl + ", ptr %ual_" + ss_id);
                            line("  store i64 " + nc + ", ptr %uac_" + ss_id);
                            line("  br label %" + l_done);
                            line(l_done + ":");
                            if (is_boxed_ua) {
                                vname[vid] = convert_from_boxed(val, in.type);
                            } else if (in.type == Ty::Int48) {
                                vname[vid] = val;
                            } else {
                                std::string bx = tmp("uasbx");
                                line("  " + bx + " = call i64 @nb_box_int(i64 " + val + ")");
                                vname[vid] = convert_from_boxed(bx, in.type);
                            }
                            break;
                        }
                        std::string arr_b = as_boxed(in.operands[0]);
                        std::string val_b = as_boxed(in.operands[2]);
                        const bool idx_is_i48 = f.inst(in.operands[1]).type == Ty::Int48;
                        std::string l_chk_arr = "sia_" + std::to_string(tmp_id_++);
                        std::string l_chk_idx = "sii_" + std::to_string(tmp_id_++);
                        std::string l_fast = "sif_" + std::to_string(tmp_id_++);
                        std::string l_slow = "sis_" + std::to_string(tmp_id_++);
                        std::string l_done = "sid_" + std::to_string(tmp_id_++);
                        std::string aptr = tmp("sap");
                        if (in.proven_array_receiver) {
                            line("  " + aptr + " = call ptr @nb_heap_ptr(i64 " + arr_b + ")");
                            line("  br label %" + l_chk_idx);
                        } else {
                            std::string ih = tmp("sih");
                            line("  " + ih + " = call i1 @nb_is_heap(i64 " + arr_b + ")");
                            line("  br i1 " + ih + ", label %" + l_chk_arr + ", label %" + l_slow + ", !prof !7");
                            line(l_chk_arr + ":");
                            std::string ttp = tmp("sttp"), tt = tmp("stt"), isa = tmp("sisa");
                            std::string l_chk_obj = "sico_" + std::to_string(tmp_id_++);
                            std::string l_obj_set = "sios_" + std::to_string(tmp_id_++);
                            line("  " + aptr + " = call ptr @nb_heap_ptr(i64 " + arr_b + ")");
                            line("  " + ttp + " = getelementptr i8, ptr " + aptr + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                            line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
                            line("  " + isa + " = icmp eq i8 " + tt + ", " + std::to_string(tag._array));
                            line("  br i1 " + isa + ", label %" + l_chk_idx + ", label %" + l_chk_obj + ", !prof !7");
                            line(l_chk_obj + ":");
                            std::string iso = tmp("siso"), isd = tmp("sisd");
                            std::string l_del_set = "sids_" + std::to_string(tmp_id_++);
                            std::string l_not_del = "sind_" + std::to_string(tmp_id_++);
                            std::string kb = as_boxed(in.operands[1]);
                            line("  " + isd + " = icmp eq i8 " + tt + ", " + std::to_string(static_cast<int>(ValueTag::Delegate)));
                            line("  br i1 " + isd + ", label %" + l_del_set + ", label %" + l_not_del);
                            line(l_del_set + ":");
                            const bool prep_del =
                                f.inst(in.operands[0]).op == Op::LoadSlot && prepared_delegate_slots.count(f.inst(in.operands[0]).imm_u32) != 0;
                            const uint32_t devirt_set = (prep_del && prepared_delegate_trap_fn.count(f.inst(in.operands[0]).imm_u32))
                                                            ? prepared_delegate_trap_fn[f.inst(in.operands[0]).imm_u32][1]
                                                            : UINT32_MAX;
                            (void)emit_delegate_trap_fast(aptr, 1, kb, val_b, l_slow, prep_del, devirt_set);
                            line("  br label %" + l_done);
                            line(l_not_del + ":");
                            line("  " + iso + " = icmp eq i8 " + tt + ", " + std::to_string(static_cast<int>(ValueTag::Object)));
                            line("  br i1 " + iso + ", label %" + l_obj_set + ", label %" + l_slow);
                            line(l_obj_set + ":");
                            std::string osr = tmp("siosr"), osok = tmp("siosok");
                            std::string l_os_hit = "siosh_" + std::to_string(tmp_id_++);
                            line("  " + osr + " = call i32 @aot_obj_set_raw(ptr %vm, i64 " + arr_b + ", i64 " + kb + ", i64 " + val_b + ")");
                            line("  " + osok + " = icmp ne i32 " + osr + ", 0");
                            line("  br i1 " + osok + ", label %" + l_os_hit + ", label %" + l_slow + ", !prof !7");
                            line(l_os_hit + ":");
                            emit_check_bail();
                            line("  br label %" + l_done);
                        }
                        line(l_chk_idx + ":");
                        std::string idx;
                        if (idx_is_i48) {
                            idx = as_i64(in.operands[1]);
                        } else {
                            std::string ib = as_boxed(in.operands[1]);
                            std::string ii = tmp("sii");
                            std::string l_ok_i = "sioki_" + std::to_string(tmp_id_++);
                            line("  " + ii + " = call i1 @nb_is_int(i64 " + ib + ")");
                            line("  br i1 " + ii + ", label %" + l_ok_i + ", label %" + l_slow + ", !prof !7");
                            line(l_ok_i + ":");
                            idx = tmp("sui");
                            line("  " + idx + " = call i64 @nb_unbox_int(i64 " + ib + ")");
                        }
                        std::string begp = tmp("sbp"), endp = tmp("sep"), beg = tmp("sb"), end = tmp("se");
                        std::string bi = tmp("sbi"), ei = tmp("sei"), diff = tmp("sdiff"), len = tmp("slen"), inb = tmp("sinb");
                        line("  " + begp + " = getelementptr i8, ptr " + aptr + ", i64 " + std::to_string(ArrayVecStartOff));
                        line("  " + endp + " = getelementptr i8, ptr " + aptr + ", i64 " + std::to_string(ArrayVecFinishOff));
                        line("  " + beg + " = load ptr, ptr " + begp + ", !tbaa !5");
                        line("  " + end + " = load ptr, ptr " + endp + ", !tbaa !5");
                        line("  " + bi + " = ptrtoint ptr " + beg + " to i64");
                        line("  " + ei + " = ptrtoint ptr " + end + " to i64");
                        line("  " + diff + " = sub i64 " + ei + ", " + bi);
                        line("  " + len + " = lshr i64 " + diff + ", 3");
                        line("  " + inb + " = icmp ult i64 " + idx + ", " + len);
                        line("  br i1 " + inb + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                        line(l_fast + ":");
                        std::string elp = tmp("selp");
                        line("  " + elp + " = getelementptr i64, ptr " + beg + ", i64 " + idx);
                        line("  store i64 " + val_b + ", ptr " + elp + ", !tbaa !6");
                        line("  br label %" + l_done);
                        line(l_slow + ":");
                        call_helper("jit_set_index", in.operands, "", false, Ty::Unknown, true);
                        line("  br label %" + l_done);
                        line(l_done + ":");
                        vname[vid] = convert_from_boxed(val_b, in.type);
                        break;
                    }
                    case Op::CallMethod: {
                        const uint32_t midx = in.imm_u32;
                        const uint32_t argc = static_cast<uint32_t>(in.imm_int);
                        // Inline arr.length() / str.length()
                        if (midx == methods.length_method_idx && argc == 0 && in.operands.size() == 1) {
                            const Inst &recv_i = f.inst(in.operands[0]);
                            if (recv_i.op == Op::LoadSlot && flat2d_adj_map.count(recv_i.imm_u32)) {
                                std::string ln = tmp("f2len");
                                line("  " + ln + " = load i64, ptr %f2r_" + std::to_string(recv_i.imm_u32));
                                vname[vid] = (in.type == Ty::Int48) ? ln : [&]() {
                                    std::string bx = tmp("f2lbx");
                                    line("  " + bx + " = call i64 @nb_box_int(i64 " + ln + ")");
                                    return convert_from_boxed(bx, in.type);
                                }();
                                break;
                            }
                            if (recv_i.op == Op::LoadSlot && flat2d_view_map.count(recv_i.imm_u32)) {
                                const auto &fi = flat2d_infos[flat2d_view_map[recv_i.imm_u32]];
                                std::string rv = tmp("f2vr"), ok = tmp("f2ok"), ln = tmp("f2vln");
                                line("  " + rv + " = load i64, ptr %f2v_" + std::to_string(recv_i.imm_u32));
                                line("  " + ok + " = icmp sge i64 " + rv + ", 0");
                                line("  " + ln + " = select i1 " + ok + ", i64 " + std::to_string(fi.degree) + ", i64 0");
                                vname[vid] = (in.type == Ty::Int48) ? ln : [&]() {
                                    std::string bx = tmp("f2lbx");
                                    line("  " + bx + " = call i64 @nb_box_int(i64 " + ln + ")");
                                    return convert_from_boxed(bx, in.type);
                                }();
                                break;
                            }
                            if (auto f2lv = flat2d_li_view.find(in.operands[0]); f2lv != flat2d_li_view.end()) {
                                const uint32_t vs = f2lv->second;
                                const auto &fi = flat2d_infos[flat2d_view_map[vs]];
                                std::string rv = tmp("f2vr"), ok = tmp("f2ok"), ln = tmp("f2vln");
                                line("  " + rv + " = load i64, ptr %f2v_" + std::to_string(vs));
                                line("  " + ok + " = icmp sge i64 " + rv + ", 0");
                                line("  " + ln + " = select i1 " + ok + ", i64 " + std::to_string(fi.degree) + ", i64 0");
                                vname[vid] = (in.type == Ty::Int48) ? ln : [&]() {
                                    std::string bx = tmp("f2lbx");
                                    line("  " + bx + " = call i64 @nb_box_int(i64 " + ln + ")");
                                    return convert_from_boxed(bx, in.type);
                                }();
                                break;
                            }
                            int ua_s = ua_slot_of(in.operands[0]);
                            if (ua_s >= 0) {
                                auto cit = const_int_arr_global.find(static_cast<uint32_t>(ua_s));
                                if (cit != const_int_arr_global.end()) {
                                    int64_t clen = static_cast<int64_t>(cit->second.second);
                                    vname[vid] = (in.type == Ty::Int48) ? std::to_string(clen) : std::to_string(Value::make_int(clen).raw_bits());
                                    break;
                                }
                                std::string ln = tmp("ualen");
                                line("  " + ln + " = load i64, ptr %ual_" + std::to_string(ua_s));
                                if (in.type == Ty::Int48) {
                                    vname[vid] = ln;
                                } else {
                                    std::string bx = tmp("ualbx");
                                    line("  " + bx + " = call i64 @nb_box_int(i64 " + ln + ")");
                                    vname[vid] = convert_from_boxed(bx, in.type);
                                }
                                break;
                            }
                            int sp_s = ssplit_slot_of(in.operands[0]);
                            if (sp_s >= 0) {
                                std::string sp_id = std::to_string(sp_s);
                                std::string cnt = tmp("spcnt"), ok = tmp("spok");
                                std::string l_fast = "spllf_" + std::to_string(tmp_id_++);
                                std::string l_slow = "splls_" + std::to_string(tmp_id_++);
                                std::string l_sjoin = "spllj_" + std::to_string(tmp_id_++);
                                std::string l_done = "splld_" + std::to_string(tmp_id_++);
                                line("  " + cnt + " = load i64, ptr %spc_" + sp_id);
                                line("  " + ok + " = icmp sge i64 " + cnt + ", 0");
                                line("  br i1 " + ok + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                                line(l_fast + ":");
                                std::string fv = cnt;
                                if (in.type != Ty::Int48) {
                                    fv = tmp("splbx");
                                    line("  " + fv + " = call i64 @nb_box_int(i64 " + cnt + ")");
                                }
                                line("  br label %" + l_done);
                                line(l_slow + ":");
                                std::string sv = call_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 0", true, in.type, true);
                                line("  br label %" + l_sjoin);
                                line(l_sjoin + ":");
                                line("  br label %" + l_done);
                                line(l_done + ":");
                                std::string r = tmp("splr");
                                line("  " + r + " = phi i64 [ " + fv + ", %" + l_fast + " ], [ " + sv + ", %" + l_sjoin + " ]");
                                vname[vid] = r;
                                break;
                            }
                            int ss_s = sstr_slot_of(in.operands[0]);
                            if (ss_s >= 0) {
                                std::string ss_id = std::to_string(ss_s);
                                std::string ln = tmp("ssln"), ok = tmp("ssok");
                                std::string l_fast = "sslf_" + std::to_string(tmp_id_++);
                                std::string l_slow = "ssls_" + std::to_string(tmp_id_++);
                                std::string l_sjoin = "sslj_" + std::to_string(tmp_id_++);
                                std::string l_done = "ssld_" + std::to_string(tmp_id_++);
                                line("  " + ln + " = load i64, ptr %ssl_" + ss_id);
                                line("  " + ok + " = icmp sge i64 " + ln + ", 0");
                                line("  br i1 " + ok + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                                line(l_fast + ":");
                                std::string fv = ln;
                                if (in.type != Ty::Int48) {
                                    fv = tmp("sslbx");
                                    line("  " + fv + " = call i64 @nb_box_int(i64 " + ln + ")");
                                }
                                line("  br label %" + l_done);
                                line(l_slow + ":");
                                std::string sv = call_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 0", true, in.type, true);
                                line("  br label %" + l_sjoin);
                                line(l_sjoin + ":");
                                line("  br label %" + l_done);
                                line(l_done + ":");
                                std::string r = tmp("sslr");
                                line("  " + r + " = phi i64 [ " + fv + ", %" + l_fast + " ], [ " + sv + ", %" + l_sjoin + " ]");
                                vname[vid] = r;
                                break;
                            }
                            std::string rb = as_boxed(in.operands[0]);
                            const std::string slot = "%tmp_i64";
                            std::string ih = tmp("lm_h");
                            std::string l_hp = "lmhp_" + std::to_string(tmp_id_++);
                            std::string l_arr = "lma_" + std::to_string(tmp_id_++);
                            std::string l_str = "lms_" + std::to_string(tmp_id_++);
                            std::string l_chk_str = "lmcs_" + std::to_string(tmp_id_++);
                            std::string l_slow = "lmf_" + std::to_string(tmp_id_++);
                            std::string l_done = "lmd_" + std::to_string(tmp_id_++);
                            line("  " + ih + " = call i1 @nb_is_heap(i64 " + rb + ")");
                            line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_slow);
                            line(l_hp + ":");
                            std::string hp = tmp("lhp"), ttp = tmp("lttp"), tt = tmp("ltt"), ia = tmp("lia");
                            line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + rb + ")");
                            line("  " + ttp + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                            line("  " + tt + " = load i8, ptr " + ttp);
                            line("  " + ia + " = icmp eq i8 " + tt + ", " + std::to_string(tag._array));
                            line("  br i1 " + ia + ", label %" + l_arr + ", label %" + l_chk_str);
                            line(l_arr + ":");
                            std::string bp = tmp("abp"), ep = tmp("aep"), bg = tmp("abg"), ed = tmp("aed"), bi = tmp("abi"), ei = tmp("aei"), df = tmp("adf"),
                                        ln = tmp("aln"), bx = tmp("abx");
                            line("  " + bp + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(ArrayVecStartOff));
                            line("  " + ep + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(ArrayVecFinishOff));
                            line("  " + bg + " = load ptr, ptr " + bp);
                            line("  " + ed + " = load ptr, ptr " + ep);
                            line("  " + bi + " = ptrtoint ptr " + bg + " to i64");
                            line("  " + ei + " = ptrtoint ptr " + ed + " to i64");
                            line("  " + df + " = sub i64 " + ei + ", " + bi);
                            line("  " + ln + " = lshr i64 " + df + ", 3");
                            line("  " + bx + " = call i64 @nb_box_int(i64 " + ln + ")");
                            line("  store i64 " + bx + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_chk_str + ":");
                            std::string is_s = tmp("liss");
                            line("  " + is_s + " = icmp eq i8 " + tt + ", " + std::to_string(tag._string));
                            line("  br i1 " + is_s + ", label %" + l_str + ", label %" + l_slow);
                            line(l_str + ":");
                            std::string slp = tmp("slp"), sln = tmp("sln"), sbx = tmp("sbx");
                            line("  " + slp + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(StringObjLenOff));
                            line("  " + sln + " = load i64, ptr " + slp);
                            line("  " + sbx + " = call i64 @nb_box_int(i64 " + sln + ")");
                            line("  store i64 " + sbx + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_slow + ":");
                            std::string sv = call_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 0", true, Ty::Unknown, true);
                            line("  store i64 " + sv + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_done + ":");
                            std::string raw = tmp("lmr");
                            line("  " + raw + " = load i64, ptr " + slot);
                            vname[vid] = convert_from_boxed(raw, in.type);
                            break;
                        }
                        // Inline arr.push(val)
                        if (midx == methods.push_idx && argc == 1 && in.operands.size() == 2) {
                            const Inst &recv_i = f.inst(in.operands[0]);
                            if (recv_i.op == Op::LoadSlot && flat2d_row_map.count(recv_i.imm_u32)) {
                                const auto &fi = flat2d_infos[flat2d_row_map[recv_i.imm_u32]];
                                std::string id = std::to_string(fi.adj_slot);
                                std::string rl = tmp("f2rl"), ep = tmp("f2rep"), rl2 = tmp("f2rl2");
                                std::string val = as_i64(in.operands[1]);
                                line("  " + rl + " = load i64, ptr %f2rl_" + id);
                                if (fi.use_i32) {
                                    std::string v32 = tmp("f2v32");
                                    line("  " + v32 + " = trunc i64 " + val + " to i32");
                                    line(
                                        "  " + ep + " = getelementptr inbounds [" + std::to_string(fi.degree) + " x i32], ptr %f2t_" + id + ", i64 0, i64 " + rl
                                    );
                                    line("  store i32 " + v32 + ", ptr " + ep);
                                } else {
                                    line(
                                        "  " + ep + " = getelementptr inbounds [" + std::to_string(fi.degree) + " x i64], ptr %f2t_" + id + ", i64 0, i64 " + rl
                                    );
                                    line("  store i64 " + val + ", ptr " + ep);
                                }
                                line("  " + rl2 + " = add nuw nsw i64 " + rl + ", 1");
                                line("  store i64 " + rl2 + ", ptr %f2rl_" + id);
                                vname[vid] = std::to_string(nb.none_tag);
                                break;
                            }
                            if (recv_i.op == Op::LoadSlot && flat2d_adj_map.count(recv_i.imm_u32)) {
                                const auto &fi = flat2d_infos[flat2d_adj_map[recv_i.imm_u32]];
                                std::string id = std::to_string(fi.adj_slot);
                                std::string k_str = std::to_string(fi.degree);
                                std::string p = tmp("f2p"), rows = tmp("f2r"), cap = tmp("f2c");
                                std::string off = tmp("f2off"), need = tmp("f2nd"), room = tmp("f2rm");
                                std::string l_grow = "f2g_" + std::to_string(tmp_id_++);
                                std::string l_wr = "f2w_" + std::to_string(tmp_id_++);
                                line("  " + p + " = load ptr, ptr %f2p_" + id);
                                line("  " + rows + " = load i64, ptr %f2r_" + id);
                                line("  " + cap + " = load i64, ptr %f2c_" + id);
                                line("  " + off + " = mul nuw nsw i64 " + rows + ", " + k_str);
                                line("  " + need + " = add nuw nsw i64 " + off + ", " + k_str);
                                line("  " + room + " = icmp ule i64 " + need + ", " + cap);
                                line("  br i1 " + room + ", label %" + l_wr + ", label %" + l_grow + ", !prof !7");
                                line(l_grow + ":");
                                std::string gr = tmp("f2gr"), np = tmp("f2np"), nc = tmp("f2nc");
                                line(
                                    "  " + gr + " = call { ptr, i64 } @aot_f2d_grow(ptr " + p + ", i64 " + cap + ", i64 " + need + ", i64 " +
                                    std::to_string(fi.use_i32 ? 4 : 8) + ") #0"
                                );
                                line("  " + np + " = extractvalue { ptr, i64 } " + gr + ", 0");
                                line("  " + nc + " = extractvalue { ptr, i64 } " + gr + ", 1");
                                line("  store ptr " + np + ", ptr %f2p_" + id);
                                line("  store i64 " + nc + ", ptr %f2c_" + id);
                                line("  br label %" + l_wr);
                                line(l_wr + ":");
                                std::string wp = tmp("f2wp"), dstp = tmp("f2dp"), nr = tmp("f2nr");
                                line("  " + wp + " = load ptr, ptr %f2p_" + id);
                                const char *ety = fi.use_i32 ? "i32" : "i64";
                                const int64_t esz = fi.use_i32 ? 4 : 8;
                                line("  " + dstp + " = getelementptr inbounds " + ety + ", ptr " + wp + ", i64 " + off);
                                line(
                                    "  call void @llvm.memcpy.p0.p0.i64(ptr " + dstp + ", ptr %f2t_" + id + ", i64 " + std::to_string(fi.degree * esz) +
                                    ", i1 false)"
                                );
                                line("  " + nr + " = add nuw nsw i64 " + rows + ", 1");
                                line("  store i64 " + nr + ", ptr %f2r_" + id);
                                vname[vid] = std::to_string(nb.none_tag);
                                break;
                            }
                            int ua_s = ua_slot_of(in.operands[0]);
                            if (ua_s >= 0) {
                                std::string ss_id = std::to_string(ua_s);
                                const bool is_i32_ua = slot_ua_is_i32[ua_s];
                                std::string val = slot_ua_is_boxed[ua_s] ? as_boxed(in.operands[1]) : as_i64(in.operands[1]);
                                std::string p = tmp("uap"), ln = tmp("ual"), cap = tmp("uac"), room = tmp("uarm");
                                std::string l_grow = "uapg_" + std::to_string(tmp_id_++);
                                std::string l_wr = "uapw_" + std::to_string(tmp_id_++);
                                line("  " + p + " = load ptr, ptr %uap_" + ss_id);
                                line("  " + ln + " = load i64, ptr %ual_" + ss_id);
                                line("  " + cap + " = load i64, ptr %uac_" + ss_id);
                                line("  " + room + " = icmp ult i64 " + ln + ", " + cap);
                                line("  br i1 " + room + ", label %" + l_wr + ", label %" + l_grow + ", !prof !7");
                                line(l_grow + ":");
                                std::string need = tmp("uapn"), gr = tmp("uagr"), np = tmp("uanp"), nc = tmp("uanc");
                                line("  " + need + " = add i64 " + ln + ", 1");
                                line(
                                    "  " + gr + " = call { ptr, i64 } " + std::string(is_i32_ua ? "@aot_ua_grow32" : "@aot_ua_grow") + "(ptr " + p +
                                    ", ptr %uas_" + ss_id + ", i64 " + ln + ", i64 " + cap + ", i64 " + need + ") #0"
                                );
                                line("  " + np + " = extractvalue { ptr, i64 } " + gr + ", 0");
                                line("  " + nc + " = extractvalue { ptr, i64 } " + gr + ", 1");
                                line("  store ptr " + np + ", ptr %uap_" + ss_id);
                                line("  store i64 " + nc + ", ptr %uac_" + ss_id);
                                line("  br label %" + l_wr);
                                line(l_wr + ":");
                                std::string wp = tmp("uawp"), ep = tmp("uaep"), ln1 = tmp("ual1");
                                line("  " + wp + " = load ptr, ptr %uap_" + ss_id);
                                if (is_i32_ua) {
                                    std::string v32 = tmp("uav32");
                                    line("  " + v32 + " = trunc i64 " + val + " to i32");
                                    line("  " + ep + " = getelementptr inbounds i32, ptr " + wp + ", i64 " + ln);
                                    line("  store i32 " + v32 + ", ptr " + ep);
                                } else {
                                    line("  " + ep + " = getelementptr inbounds i64, ptr " + wp + ", i64 " + ln);
                                    line("  store i64 " + val + ", ptr " + ep);
                                }
                                line("  " + ln1 + " = add i64 " + ln + ", 1");
                                line("  store i64 " + ln1 + ", ptr %ual_" + ss_id);
                                vname[vid] = std::to_string(nb.none_tag);
                                break;
                            }
                            std::string rb = as_boxed(in.operands[0]);
                            std::string vb = as_boxed(in.operands[1]);
                            const std::string slot = "%tmp_i64";
                            std::string ih = tmp("psh_h");
                            std::string l_hp = "pshhp_" + std::to_string(tmp_id_++);
                            std::string l_arr = "psha_" + std::to_string(tmp_id_++);
                            std::string l_fast = "pshf_" + std::to_string(tmp_id_++);
                            std::string l_slow = "pshs_" + std::to_string(tmp_id_++);
                            std::string l_done = "pshd_" + std::to_string(tmp_id_++);
                            line("  " + ih + " = call i1 @nb_is_heap(i64 " + rb + ")");
                            line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_slow);
                            line(l_hp + ":");
                            std::string hp = tmp("php"), ttp = tmp("pttp"), tt = tmp("ptt"), is_a = tmp("pisa");
                            line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + rb + ")");
                            line("  " + ttp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                            line("  " + tt + " = load i8, ptr " + ttp);
                            line("  " + is_a + " = icmp eq i8 " + tt + ", " + std::to_string(tag._array));
                            line("  br i1 " + is_a + ", label %" + l_arr + ", label %" + l_slow);
                            line(l_arr + ":");
                            std::string fp = tmp("pfp"), cp = tmp("pcp"), fv = tmp("pfv"), cv = tmp("pcv"), room = tmp("prm");
                            line("  " + fp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(ArrayVecFinishOff));
                            line("  " + cp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(ArrayVecCapacityOff));
                            line("  " + fv + " = load ptr, ptr " + fp);
                            line("  " + cv + " = load ptr, ptr " + cp);
                            line("  " + room + " = icmp ult ptr " + fv + ", " + cv);
                            line("  br i1 " + room + ", label %" + l_fast + ", label %" + l_slow);
                            line(l_fast + ":");
                            std::string nfv = tmp("pnfv");
                            line("  store i64 " + vb + ", ptr " + fv);
                            line("  " + nfv + " = getelementptr inbounds i64, ptr " + fv + ", i64 1");
                            line("  store ptr " + nfv + ", ptr " + fp);
                            line("  store i64 " + std::to_string(nb.none_tag) + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_slow + ":");
                            std::string sv = call_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 1", true, Ty::Unknown, true);
                            line("  store i64 " + sv + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_done + ":");
                            std::string raw = tmp("pshr");
                            line("  " + raw + " = load i64, ptr " + slot);
                            vname[vid] = convert_from_boxed(raw, in.type);
                            break;
                        }
                        // Inline str.char_code_at(i)
                        if (midx == methods.char_code_at_idx && argc == 1 && in.operands.size() == 2) {
                            int ss_s = sstr_slot_of(in.operands[0]);
                            if (ss_s >= 0) {
                                std::string ss_id = std::to_string(ss_s);
                                std::string ln = tmp("ssln"), is_buf = tmp("ssibuf");
                                std::string l_buf = "sscb_" + std::to_string(tmp_id_++);
                                std::string l_fast = "sscf_" + std::to_string(tmp_id_++);
                                std::string l_oob = "ssco_" + std::to_string(tmp_id_++);
                                std::string l_slow = "sscs_" + std::to_string(tmp_id_++);
                                std::string l_sjoin = "sscj_" + std::to_string(tmp_id_++);
                                std::string l_done = "sscd_" + std::to_string(tmp_id_++);
                                line("  " + ln + " = load i64, ptr %ssl_" + ss_id);
                                line("  " + is_buf + " = icmp sge i64 " + ln + ", 0");
                                line("  br i1 " + is_buf + ", label %" + l_buf + ", label %" + l_slow + ", !prof !7");
                                line(l_buf + ":");
                                std::string idx;
                                if (f.inst(in.operands[1]).type == Ty::Int48) {
                                    idx = as_i64(in.operands[1]);
                                } else {
                                    std::string ib = as_boxed(in.operands[1]);
                                    std::string ii = tmp("ssii");
                                    std::string l_oki = "ssoki_" + std::to_string(tmp_id_++);
                                    line("  " + ii + " = call i1 @nb_is_int(i64 " + ib + ")");
                                    line("  br i1 " + ii + ", label %" + l_oki + ", label %" + l_oob + ", !prof !7");
                                    line(l_oki + ":");
                                    idx = tmp("ssui");
                                    line("  " + idx + " = call i64 @nb_unbox_int(i64 " + ib + ")");
                                }
                                std::string inb = tmp("ssib");
                                line("  " + inb + " = icmp ult i64 " + idx + ", " + ln);
                                line("  br i1 " + inb + ", label %" + l_fast + ", label %" + l_oob + ", !prof !7");
                                line(l_fast + ":");
                                std::string bp = tmp("ssbp"), ch = tmp("ssch"), ch64 = tmp("ssch64");
                                line("  " + bp + " = getelementptr inbounds i8, ptr %ssb_" + ss_id + ", i64 " + idx);
                                line("  " + ch + " = load i8, ptr " + bp);
                                line("  " + ch64 + " = zext i8 " + ch + " to i64");
                                std::string fv = ch64;
                                if (in.type != Ty::Int48) {
                                    fv = tmp("sscbx");
                                    line("  " + fv + " = call i64 @nb_box_int(i64 " + ch64 + ")");
                                }
                                line("  br label %" + l_done);
                                line(l_oob + ":");
                                std::string oob_v = (in.type == Ty::Int48) ? "-1" : std::to_string(Value::make_int(-1).raw_bits());
                                line("  br label %" + l_done);
                                line(l_slow + ":");
                                std::string sv = call_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 1", true, in.type, true);
                                line("  br label %" + l_sjoin);
                                line(l_sjoin + ":");
                                line("  br label %" + l_done);
                                line(l_done + ":");
                                std::string r = tmp("sscr");
                                line(
                                    "  " + r + " = phi i64 [ " + fv + ", %" + l_fast + " ], [ " + oob_v + ", %" + l_oob + " ], [ " + sv + ", %" + l_sjoin + " ]"
                                );
                                vname[vid] = r;
                                break;
                            }
                            std::string rb = as_boxed(in.operands[0]);
                            const std::string slot = "%tmp_i64";
                            std::string ih = tmp("cca_h");
                            std::string l_hp = "ccahp_" + std::to_string(tmp_id_++);
                            std::string l_idx = "ccai_" + std::to_string(tmp_id_++);
                            std::string l_fast = "ccaf_" + std::to_string(tmp_id_++);
                            std::string l_slow = "ccas_" + std::to_string(tmp_id_++);
                            std::string l_done = "ccad_" + std::to_string(tmp_id_++);
                            line("  " + ih + " = call i1 @nb_is_heap(i64 " + rb + ")");
                            line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_slow);
                            line(l_hp + ":");
                            std::string hp = tmp("chp"), ttp = tmp("cttp"), tt = tmp("ctt"), is_s = tmp("ciss");
                            line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + rb + ")");
                            line("  " + ttp + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                            line("  " + tt + " = load i8, ptr " + ttp);
                            line("  " + is_s + " = icmp eq i8 " + tt + ", " + std::to_string(tag._string));
                            line("  br i1 " + is_s + ", label %" + l_idx + ", label %" + l_slow);
                            line(l_idx + ":");
                            std::string idx;
                            if (f.inst(in.operands[1]).type == Ty::Int48) {
                                idx = as_i64(in.operands[1]);
                            } else {
                                std::string ib = as_boxed(in.operands[1]);
                                std::string ii = tmp("cii");
                                std::string l_oki = "coki_" + std::to_string(tmp_id_++);
                                line("  " + ii + " = call i1 @nb_is_int(i64 " + ib + ")");
                                line("  br i1 " + ii + ", label %" + l_oki + ", label %" + l_slow);
                                line(l_oki + ":");
                                idx = tmp("cui");
                                line("  " + idx + " = call i64 @nb_unbox_int(i64 " + ib + ")");
                            }
                            std::string slp = tmp("cslp"), sln = tmp("csln"), inb = tmp("cinb");
                            line("  " + slp + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(StringObjLenOff));
                            line("  " + sln + " = load i64, ptr " + slp);
                            line("  " + inb + " = icmp ult i64 " + idx + ", " + sln);
                            line("  br i1 " + inb + ", label %" + l_fast + ", label %" + l_slow);
                            line(l_fast + ":");
                            std::string sdp = tmp("csdp"), sd = tmp("csd"), bp = tmp("cbp"), ch = tmp("cch"), ch64 = tmp("cch64"), bx = tmp("cbx");
                            line("  " + sdp + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(StringObjDataOff));
                            line("  " + sd + " = load ptr, ptr " + sdp);
                            line("  " + bp + " = getelementptr i8, ptr " + sd + ", i64 " + idx);
                            line("  " + ch + " = load i8, ptr " + bp);
                            line("  " + ch64 + " = zext i8 " + ch + " to i64");
                            line("  " + bx + " = call i64 @nb_box_int(i64 " + ch64 + ")");
                            line("  store i64 " + bx + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_slow + ":");
                            std::string sv = call_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 1", true, Ty::Unknown, true);
                            line("  store i64 " + sv + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_done + ":");
                            std::string raw = tmp("ccar");
                            line("  " + raw + " = load i64, ptr " + slot);
                            vname[vid] = convert_from_boxed(raw, in.type);
                            break;
                        }
                        // Inline arr.push(val) fast path when capacity allows
                        if (midx == methods.push_idx && argc == 1 && in.operands.size() == 2) {
                            std::string rb = as_boxed(in.operands[0]);
                            std::string vb = as_boxed(in.operands[1]);
                            std::string ih = tmp("ph");
                            std::string l_hp = "php_" + std::to_string(tmp_id_++);
                            std::string l_cap = "pcap_" + std::to_string(tmp_id_++);
                            std::string l_fast = "pfast_" + std::to_string(tmp_id_++);
                            std::string l_slow = "pslow_" + std::to_string(tmp_id_++);
                            std::string l_done = "pdone_" + std::to_string(tmp_id_++);
                            line("  " + ih + " = call i1 @nb_is_heap(i64 " + rb + ")");
                            line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_slow);
                            line(l_hp + ":");
                            std::string hp = tmp("php"), ttp = tmp("pttp"), tt = tmp("ptt"), ia = tmp("pia");
                            line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + rb + ")");
                            line("  " + ttp + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                            line("  " + tt + " = load i8, ptr " + ttp);
                            line("  " + ia + " = icmp eq i8 " + tt + ", " + std::to_string(tag._array));
                            line("  br i1 " + ia + ", label %" + l_cap + ", label %" + l_slow);
                            line(l_cap + ":");
                            std::string ep = tmp("pep"), cp = tmp("pcp"), ed = tmp("ped"), ca = tmp("pca"), room = tmp("proom");
                            line("  " + ep + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(ArrayVecFinishOff));
                            line("  " + cp + " = getelementptr i8, ptr " + hp + ", i64 " + std::to_string(ArrayVecCapacityOff));
                            line("  " + ed + " = load ptr, ptr " + ep);
                            line("  " + ca + " = load ptr, ptr " + cp);
                            line("  " + room + " = icmp ult ptr " + ed + ", " + ca);
                            line("  br i1 " + room + ", label %" + l_fast + ", label %" + l_slow);
                            line(l_fast + ":");
                            std::string ne = tmp("pne");
                            line("  store i64 " + vb + ", ptr " + ed);
                            line("  " + ne + " = getelementptr i8, ptr " + ed + ", i64 8");
                            line("  store ptr " + ne + ", ptr " + ep);
                            line("  br label %" + l_done);
                            line(l_slow + ":");
                            emit_stack_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 1", false, Ty::Unknown);
                            line("  br label %" + l_done);
                            line(l_done + ":");
                            vname[vid] = std::to_string(nb.none_tag);
                            break;
                        }
                        // fused JSON stringify or parse with unwrap
                        if (auto fjit = fused_json_unwrap.find(vid); fjit != fused_json_unwrap.end()) {
                            const Inst &pin = f.inst(fjit->second.prod_vid);
                            const bool is_str = fjit->second.is_stringify;
                            const uint32_t exp_fi = is_str ? json_stringify_fn_idx : json_parse_fn_idx;
                            if (auto sjit = spec_json_stringify.find(vid); sjit != spec_json_stringify.end()) {
                                const SpecJsonStringify &spec = sjit->second;
                                std::string recv_b = as_boxed(pin.operands[0]);
                                std::string chk = tmp("jsc"), chk_ok = tmp("jsco");
                                std::string l_body = "jsbd_" + std::to_string(tmp_id_++);
                                std::string l_slow = "jssl_" + std::to_string(tmp_id_++);
                                std::string l_sjoin = "jssj_" + std::to_string(tmp_id_++);
                                std::string l_done = "jsdn_" + std::to_string(tmp_id_++);
                                line("  " + chk + " = call i32 @aot_json_check_stringify_raw(ptr %vm, i64 " + recv_b + ", i32 " + std::to_string(exp_fi) + ")");
                                line("  " + chk_ok + " = icmp ne i32 " + chk + ", 0");
                                line("  br i1 " + chk_ok + ", label %" + l_body + ", label %" + l_slow + ", !prof !7");
                                line(l_body + ":");
                                std::string cur = tmp("jscur"), endp = tmp("jsend");
                                line("  " + cur + " = getelementptr inbounds [512 x i8], ptr %jsb, i64 0, i64 0");
                                line("  " + endp + " = getelementptr inbounds [512 x i8], ptr %jsb, i64 0, i64 512");
                                auto emit_put_lit = [&](const std::string &lit) {
                                    size_t pos = 0;
                                    while (pos < lit.size()) {
                                        const size_t rem = lit.size() - pos;
                                        std::string p = tmp("jslp");
                                        line("  " + p + " = getelementptr inbounds i8, ptr " + cur + ", i64 " + std::to_string(pos));
                                        if (rem >= 8) {
                                            uint64_t w = 0;
                                            std::memcpy(&w, lit.data() + pos, 8);
                                            line("  store i64 " + std::to_string(w) + ", ptr " + p + ", align 1");
                                            pos += 8;
                                        } else if (rem >= 4) {
                                            uint32_t w = 0;
                                            std::memcpy(&w, lit.data() + pos, 4);
                                            line("  store i32 " + std::to_string(w) + ", ptr " + p + ", align 1");
                                            pos += 4;
                                        } else if (rem >= 2) {
                                            uint16_t w = 0;
                                            std::memcpy(&w, lit.data() + pos, 2);
                                            line("  store i16 " + std::to_string(w) + ", ptr " + p + ", align 1");
                                            pos += 2;
                                        } else {
                                            uint8_t w = static_cast<uint8_t>(lit[pos]);
                                            line("  store i8 " + std::to_string(w) + ", ptr " + p);
                                            pos += 1;
                                        }
                                    }
                                    if (!lit.empty()) {
                                        std::string ncur = tmp("jscur");
                                        line("  " + ncur + " = getelementptr inbounds i8, ptr " + cur + ", i64 " + std::to_string(lit.size()));
                                        cur = ncur;
                                    }
                                };
                                auto emit_need_space = [&](size_t need) {
                                    std::string ci = tmp("jsci"), ei = tmp("jsei"), rm = tmp("jsrm"), ok = tmp("jsok");
                                    std::string l_ok = "jsok_" + std::to_string(tmp_id_++);
                                    line("  " + ci + " = ptrtoint ptr " + cur + " to i64");
                                    line("  " + ei + " = ptrtoint ptr " + endp + " to i64");
                                    line("  " + rm + " = sub i64 " + ei + ", " + ci);
                                    line("  " + ok + " = icmp uge i64 " + rm + ", " + std::to_string(need));
                                    line("  br i1 " + ok + ", label %" + l_ok + ", label %" + l_slow + ", !prof !7");
                                    line(l_ok + ":");
                                };
                                for (size_t fi = 0; fi < spec.fields.size(); ++fi) {
                                    const SpecJsonField &sf = spec.fields[fi];
                                    std::string prefix = (fi == 0 ? "{\"" : ",\"") + sf.key + "\":";
                                    emit_need_space(prefix.size() + (sf.kind == SpecJsonField::IntArray ? (sf.arr_elems.size() * 24 + 4) : 28));
                                    emit_put_lit(prefix);
                                    if (sf.kind == SpecJsonField::Int) {
                                        std::string iv = as_i64(sf.val);
                                        std::string ncur = tmp("jscur");
                                        line("  " + ncur + " = call ptr @aot_json_buf_put_int(ptr " + cur + ", i64 " + iv + ")");
                                        cur = ncur;
                                    } else if (sf.kind == SpecJsonField::Bool) {
                                        std::string bv = as_i1(sf.val);
                                        std::string l_t = "jsbt_" + std::to_string(tmp_id_++);
                                        std::string l_f = "jsbf_" + std::to_string(tmp_id_++);
                                        std::string l_bd = "jsbe_" + std::to_string(tmp_id_++);
                                        std::string cbase = cur;
                                        std::string ct = tmp("jscbt"), cf = tmp("jscbf");
                                        line("  br i1 " + bv + ", label %" + l_t + ", label %" + l_f);
                                        line(l_t + ":");
                                        cur = cbase;
                                        emit_put_lit("true");
                                        ct = cur;
                                        line("  br label %" + l_bd);
                                        line(l_f + ":");
                                        cur = cbase;
                                        emit_put_lit("false");
                                        cf = cur;
                                        line("  br label %" + l_bd);
                                        line(l_bd + ":");
                                        cur = tmp("jscur");
                                        line("  " + cur + " = phi ptr [ " + ct + ", %" + l_t + " ], [ " + cf + ", %" + l_f + " ]");
                                    } else if (sf.kind == SpecJsonField::Str) {
                                        std::string sb = as_boxed(sf.val);
                                        std::string ncur = tmp("jscur"), sok = tmp("jssok");
                                        std::string l_sok = "jsso_" + std::to_string(tmp_id_++);
                                        line("  " + ncur + " = call ptr @aot_json_buf_put_str(ptr " + cur + ", ptr " + endp + ", i64 " + sb + ")");
                                        line("  " + sok + " = icmp ne ptr " + ncur + ", null");
                                        line("  br i1 " + sok + ", label %" + l_sok + ", label %" + l_slow + ", !prof !7");
                                        line(l_sok + ":");
                                        cur = ncur;
                                    } else { // IntArray
                                        emit_put_lit("[");
                                        for (size_t ei = 0; ei < sf.arr_elems.size(); ++ei) {
                                            if (ei > 0) {
                                                emit_put_lit(",");
                                            }
                                            std::string iv = as_i64(sf.arr_elems[ei]);
                                            std::string ncur = tmp("jscur");
                                            line("  " + ncur + " = call ptr @aot_json_buf_put_int(ptr " + cur + ", i64 " + iv + ")");
                                            cur = ncur;
                                        }
                                        emit_put_lit("]");
                                    }
                                }
                                emit_need_space(1);
                                emit_put_lit("}");
                                std::string b0i = tmp("jsb0i"), ci = tmp("jscfi"), slen = tmp("jslen"), sres = tmp("jssrs");
                                std::string l_fjoin = "jsfj_" + std::to_string(tmp_id_++);
                                line("  " + b0i + " = ptrtoint ptr %jsb to i64");
                                line("  " + ci + " = ptrtoint ptr " + cur + " to i64");
                                line("  " + slen + " = sub i64 " + ci + ", " + b0i);
                                line("  " + sres + " = call i64 @aot_make_string_from_buf(ptr %jsb, i64 " + slen + ")");
                                line("  br label %" + l_fjoin);
                                line(l_fjoin + ":");
                                line("  br label %" + l_done);
                                line(l_slow + ":");
                                // rebuild skipped object on the cold path
                                const Inst &mk = f.inst(spec.mk_vid);
                                std::vector<ValueId> mk_ops;
                                std::string slow_obj_b;
                                std::vector<std::string> slow_obj_vals;
                                slow_obj_vals.reserve(mk.operands.size());
                                for (size_t fi = 0; fi < spec.fields.size(); ++fi) {
                                    const SpecJsonField &sf = spec.fields[fi];
                                    slow_obj_vals.push_back(as_boxed(mk.operands[fi * 2]));
                                    if (sf.kind == SpecJsonField::IntArray) {
                                        std::string arr_b = emit_stack_helper(
                                            "jit_make_array", sf.arr_elems, ", i32 " + std::to_string(sf.arr_elems.size()), true, Ty::Unknown, true
                                        );
                                        slow_obj_vals.push_back(arr_b);
                                    } else {
                                        slow_obj_vals.push_back(as_boxed(sf.val));
                                    }
                                }
                                // push key value pairs and call jit_make_object_site_aot
                                {
                                    std::string base = tmp("jmsp"), epp = tmp("jmepp");
                                    line("  " + base + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                                    for (size_t k = 0; k < slow_obj_vals.size(); ++k) {
                                        std::string ep = tmp("jmep");
                                        line("  " + ep + " = getelementptr i64, ptr " + base + ", i64 " + std::to_string(k));
                                        line("  store i64 " + slow_obj_vals[k] + ", ptr " + ep);
                                    }
                                    std::string ne = tmp("jmne");
                                    line("  " + ne + " = getelementptr i64, ptr " + base + ", i64 " + std::to_string(slow_obj_vals.size()));
                                    line("  " + epp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                                    line("  store ptr " + ne + ", ptr " + epp);
                                    std::string site_name = "@aot_obj_site_" + std::to_string(obj_site_id_++);
                                    module_globals_.push_back(site_name + " = internal global i8 0, align 1");
                                    line("  call void @aot_make_object_site(ptr %vm, i32 " + std::to_string(mk.imm_u32) + ", ptr " + site_name + ") #0");
                                    emit_check_bail();
                                    std::string rp = tmp("jmrp"), tp = tmp("jmtp");
                                    line("  " + rp + " = load ptr, ptr " + epp);
                                    line("  " + tp + " = getelementptr i8, ptr " + rp + ", i64 -8");
                                    slow_obj_b = tmp("jmobj");
                                    line("  " + slow_obj_b + " = load i64, ptr " + tp);
                                    line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                                }
                                std::string s_fast = tmp("jsfr"), s_ok = tmp("jsfk");
                                std::string l_sf = "jssf_" + std::to_string(tmp_id_++);
                                std::string l_ss = "jsss_" + std::to_string(tmp_id_++);
                                line(
                                    "  " + s_fast + " = call i64 @aot_json_stringify_unwrap_raw(ptr %vm, i64 " + recv_b + ", i64 " + slow_obj_b + ", i32 " +
                                    std::to_string(exp_fi) + ")"
                                );
                                line("  " + s_ok + " = icmp ne i64 " + s_fast + ", -1");
                                line("  br i1 " + s_ok + ", label %" + l_sf + ", label %" + l_ss + ", !prof !7");
                                line(l_sf + ":");
                                line("  store i64 " + s_fast + ", ptr %tmp_i64");
                                line("  br label %" + l_sjoin);
                                line(l_ss + ":");
                                std::string sv;
                                {
                                    std::string base = tmp("hsp"), ep0 = tmp("hep"), ep1 = tmp("hep"), ne = tmp("hne"), epp = tmp("hepp");
                                    line("  " + base + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                                    line("  " + ep0 + " = getelementptr i64, ptr " + base + ", i64 0");
                                    line("  store i64 " + recv_b + ", ptr " + ep0);
                                    line("  " + ep1 + " = getelementptr i64, ptr " + base + ", i64 1");
                                    line("  store i64 " + slow_obj_b + ", ptr " + ep1);
                                    line("  " + ne + " = getelementptr i64, ptr " + base + ", i64 2");
                                    line("  " + epp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                                    line("  store ptr " + ne + ", ptr " + epp);
                                    line("  call void @jit_call_method(ptr %vm, i32 " + std::to_string(pin.imm_u32) + ", i32 1) #0");
                                    emit_check_bail();
                                    std::string rpp = tmp("hrpp"), rp = tmp("hrp"), top = tmp("htop"), res0 = tmp("hraw");
                                    line("  " + rpp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                                    line("  " + rp + " = load ptr, ptr " + rpp);
                                    line("  " + top + " = getelementptr i8, ptr " + rp + ", i64 -8");
                                    line("  " + res0 + " = load i64, ptr " + top);
                                    std::string base2 = tmp("hsp"), ep2 = tmp("hep"), ne2 = tmp("hne");
                                    line("  " + base2 + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                                    line("  " + ep2 + " = getelementptr i64, ptr " + base2 + ", i64 0");
                                    line("  store i64 " + res0 + ", ptr " + ep2);
                                    line("  " + ne2 + " = getelementptr i64, ptr " + base2 + ", i64 1");
                                    line("  store ptr " + ne2 + ", ptr " + rpp);
                                    line("  call void @jit_call_method(ptr %vm, i32 " + std::to_string(midx) + ", i32 0) #0");
                                    emit_check_bail();
                                    std::string rp2 = tmp("hrp"), top2 = tmp("htop");
                                    line("  " + rp2 + " = load ptr, ptr " + rpp);
                                    line("  " + top2 + " = getelementptr i8, ptr " + rp2 + ", i64 -8");
                                    sv = tmp("hraw");
                                    line("  " + sv + " = load i64, ptr " + top2);
                                    line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                                }
                                line("  store i64 " + sv + ", ptr %tmp_i64");
                                line("  br label %" + l_sjoin);
                                line(l_sjoin + ":");
                                std::string s_res = tmp("jsrs");
                                line("  " + s_res + " = load i64, ptr %tmp_i64");
                                line("  br label %" + l_done);
                                line(l_done + ":");
                                std::string raw = tmp("jsur");
                                line("  " + raw + " = phi i64 [ " + sres + ", %" + l_fjoin + " ], [ " + s_res + ", %" + l_sjoin + " ]");
                                vname[vid] = convert_from_boxed(raw, in.type);
                                break;
                            }
                            if (auto pit = spec_json_parse.find(vid); pit != spec_json_parse.end()) {
                                const ScalarJsonParse &ps = pit->second;
                                std::string recv_b = as_boxed(pin.operands[0]);
                                std::string arg_b = as_boxed(pin.operands[1]);
                                std::string ps_s = std::to_string(ps.p_slot);
                                std::string chk = tmp("jpc"), cok = tmp("jpco");
                                std::string l_try = "jpt_" + std::to_string(tmp_id_++);
                                std::string l_ok = "jpo_" + std::to_string(tmp_id_++);
                                std::string l_slow = "jps_" + std::to_string(tmp_id_++);
                                std::string l_sf = "jpsf_" + std::to_string(tmp_id_++);
                                std::string l_ss = "jpss_" + std::to_string(tmp_id_++);
                                std::string l_sj = "jpsj_" + std::to_string(tmp_id_++);
                                std::string l_done = "jpd_" + std::to_string(tmp_id_++);
                                line("  " + chk + " = call i32 @aot_json_check_parse_raw(ptr %vm, i64 " + recv_b + ", i32 " + std::to_string(exp_fi) + ")");
                                line("  " + cok + " = icmp ne i32 " + chk + ", 0");
                                line("  br i1 " + cok + ", label %" + l_try + ", label %" + l_slow + ", !prof !7");
                                line(l_try + ":");
                                std::string sc = tmp("jpsc"), scok = tmp("jpsco");
                                line(
                                    "  " + sc + " = call i32 @aot_json_parse_scalar_raw(i64 " + arg_b + ", ptr " + ps.desc_global + ", i32 " +
                                    std::to_string(ps.n_fields) + ", ptr %jpo_" + ps_s + ")"
                                );
                                line("  " + scok + " = icmp ne i32 " + sc + ", 0");
                                line("  br i1 " + scok + ", label %" + l_ok + ", label %" + l_slow + ", !prof !7");
                                line(l_ok + ":");
                                line("  store i1 true, ptr %jpok_" + ps_s);
                                line("  br label %" + l_done);
                                line(l_slow + ":");
                                line("  store i1 false, ptr %jpok_" + ps_s);
                                std::string jv = tmp("jsu"), jok = tmp("jsok");
                                line(
                                    "  " + jv + " = call i64 @aot_json_parse_unwrap_raw(ptr %vm, i64 " + recv_b + ", i64 " + arg_b + ", i32 " +
                                    std::to_string(exp_fi) + ")"
                                );
                                line("  " + jok + " = icmp ne i64 " + jv + ", -1");
                                line("  br i1 " + jok + ", label %" + l_sf + ", label %" + l_ss + ", !prof !7");
                                line(l_sf + ":");
                                line("  store i64 " + jv + ", ptr %tmp_i64");
                                line("  br label %" + l_sj);
                                line(l_ss + ":");
                                std::string res0 = emit_stack_helper(
                                    "jit_call_method", pin.operands, ", i32 " + std::to_string(pin.imm_u32) + ", i32 1", true, Ty::Unknown, true
                                );
                                std::string base = tmp("hsp"), ep0 = tmp("hep"), ne = tmp("hne"), epp = tmp("hepp");
                                line("  " + base + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                                line("  " + ep0 + " = getelementptr i64, ptr " + base + ", i64 0");
                                line("  store i64 " + res0 + ", ptr " + ep0);
                                line("  " + ne + " = getelementptr i64, ptr " + base + ", i64 1");
                                line("  " + epp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                                line("  store ptr " + ne + ", ptr " + epp);
                                line("  call void @jit_call_method(ptr %vm, i32 " + std::to_string(midx) + ", i32 0) #0");
                                emit_check_bail();
                                std::string rpp = tmp("hrpp"), rp = tmp("hrp"), top = tmp("htop"), sv = tmp("hraw");
                                line("  " + rpp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                                line("  " + rp + " = load ptr, ptr " + rpp);
                                line("  " + top + " = getelementptr i8, ptr " + rp + ", i64 -8");
                                line("  " + sv + " = load i64, ptr " + top);
                                line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                                line("  store i64 " + sv + ", ptr %tmp_i64");
                                line("  br label %" + l_sj);
                                line(l_sj + ":");
                                std::string sres = tmp("jpsr");
                                line("  " + sres + " = load i64, ptr %tmp_i64");
                                line("  br label %" + l_done);
                                line(l_done + ":");
                                std::string raw = tmp("jsur");
                                line("  " + raw + " = phi i64 [ " + std::to_string(nb.none_tag) + ", %" + l_ok + " ], [ " + sres + ", %" + l_sj + " ]");
                                vname[vid] = convert_from_boxed(raw, in.type);
                                break;
                            }
                            const char *helper = is_str ? "@aot_json_stringify_unwrap_raw" : "@aot_json_parse_unwrap_raw";
                            std::string recv_b = as_boxed(pin.operands[0]);
                            std::string arg_b = as_boxed(pin.operands[1]);
                            std::string jv = tmp("jsu"), jok = tmp("jsok");
                            std::string l_fast = "jsuf_" + std::to_string(tmp_id_++);
                            std::string l_slow = "jsus_" + std::to_string(tmp_id_++);
                            std::string l_sjoin = "jsuj_" + std::to_string(tmp_id_++);
                            std::string l_done = "jsud_" + std::to_string(tmp_id_++);
                            line(
                                "  " + jv + " = call i64 " + std::string(helper) + "(ptr %vm, i64 " + recv_b + ", i64 " + arg_b + ", i32 " +
                                std::to_string(exp_fi) + ")"
                            );
                            line("  " + jok + " = icmp ne i64 " + jv + ", -1");
                            line("  br i1 " + jok + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                            line(l_fast + ":");
                            line("  br label %" + l_done);
                            line(l_slow + ":");
                            std::string res0 =
                                emit_stack_helper("jit_call_method", pin.operands, ", i32 " + std::to_string(pin.imm_u32) + ", i32 1", true, Ty::Unknown, true);
                            std::string base = tmp("hsp"), ep0 = tmp("hep"), ne = tmp("hne"), epp = tmp("hepp");
                            line("  " + base + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                            line("  " + ep0 + " = getelementptr i64, ptr " + base + ", i64 0");
                            line("  store i64 " + res0 + ", ptr " + ep0);
                            line("  " + ne + " = getelementptr i64, ptr " + base + ", i64 1");
                            line("  " + epp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                            line("  store ptr " + ne + ", ptr " + epp);
                            line("  call void @jit_call_method(ptr %vm, i32 " + std::to_string(midx) + ", i32 0) #0");
                            emit_check_bail();
                            std::string rpp = tmp("hrpp"), rp = tmp("hrp"), top = tmp("htop"), sv = tmp("hraw");
                            line("  " + rpp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                            line("  " + rp + " = load ptr, ptr " + rpp);
                            line("  " + top + " = getelementptr i8, ptr " + rp + ", i64 -8");
                            line("  " + sv + " = load i64, ptr " + top);
                            line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                            line("  br label %" + l_sjoin);
                            line(l_sjoin + ":");
                            line("  br label %" + l_done);
                            line(l_done + ":");
                            std::string raw = tmp("jsur");
                            line("  " + raw + " = phi i64 [ " + jv + ", %" + l_fast + " ], [ " + sv + ", %" + l_sjoin + " ]");
                            vname[vid] = convert_from_boxed(raw, in.type);
                            break;
                        }
                        // inline Result Ok unwrap
                        if (argc == 0 && in.operands.size() == 1 && midx < chunk.strings.size() && chunk.strings[midx] == "unwrap") {
                            std::string ob = as_boxed(in.operands[0]);
                            std::string uv = tmp("unwv"), ok = tmp("unwok");
                            std::string l_fast = "unwf_" + std::to_string(tmp_id_++);
                            std::string l_slow = "unws_" + std::to_string(tmp_id_++);
                            std::string l_sjoin = "unwj_" + std::to_string(tmp_id_++);
                            std::string l_done = "unwd_" + std::to_string(tmp_id_++);
                            line("  " + uv + " = call i64 @aot_result_unwrap_raw(ptr %vm, i64 " + ob + ")");
                            line("  " + ok + " = icmp ne i64 " + uv + ", -1");
                            line("  br i1 " + ok + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                            line(l_fast + ":");
                            line("  br label %" + l_done);
                            line(l_slow + ":");
                            std::string sv =
                                emit_stack_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 0", true, Ty::Unknown, true);
                            line("  br label %" + l_sjoin);
                            line(l_sjoin + ":");
                            line("  br label %" + l_done);
                            line(l_done + ":");
                            std::string raw = tmp("unwr");
                            line("  " + raw + " = phi i64 [ " + uv + ", %" + l_fast + " ], [ " + sv + ", %" + l_sjoin + " ]");
                            vname[vid] = convert_from_boxed(raw, in.type);
                            break;
                        }
                        // Direct fast-path helpers for common string/dict methods
                        if (midx == methods.starts_with_idx && argc == 1 && in.operands.size() == 2) {
                            // Inline str.starts_with("const_lit") for 1..8 byte literals.
                            const Inst &parg = f.inst(in.operands[1]);
                            std::string lit;
                            bool has_lit = false;
                            if (parg.op == Op::LoadConst && parg.imm_u32 < fm.constants.size() && fm.constants[parg.imm_u32].type == Constant::Type::STRING) {
                                uint32_t sidx = fm.constants[parg.imm_u32].string_idx;
                                if (sidx < chunk.strings.size() && chunk.strings[sidx].size() >= 1 && chunk.strings[sidx].size() <= 8) {
                                    lit = chunk.strings[sidx];
                                    has_lit = true;
                                }
                            }
                            if (has_lit) {
                                int ss_s = sstr_slot_of(in.operands[0]);
                                int sl_s = sslice_slot_of(in.operands[0]);
                                if (ss_s >= 0 || sl_s >= 0) {
                                    const size_t klen = lit.size();
                                    const std::string slot = "%tmp_i64";
                                    std::string ln = tmp("swsln"), okb = tmp("swsok");
                                    std::string l_buf = "swsb_" + std::to_string(tmp_id_++);
                                    std::string l_cmp = "swsc_" + std::to_string(tmp_id_++);
                                    std::string l_false = "swsf_" + std::to_string(tmp_id_++);
                                    std::string l_slow = "swssl_" + std::to_string(tmp_id_++);
                                    std::string l_done = "swsd_" + std::to_string(tmp_id_++);
                                    if (ss_s >= 0) {
                                        line("  " + ln + " = load i64, ptr %ssl_" + std::to_string(ss_s));
                                    } else {
                                        line("  " + ln + " = load i64, ptr %sll_" + std::to_string(sl_s));
                                    }
                                    line("  " + okb + " = icmp sge i64 " + ln + ", 0");
                                    line("  br i1 " + okb + ", label %" + l_buf + ", label %" + l_slow + ", !prof !7");
                                    line(l_buf + ":");
                                    std::string ge = tmp("swsge");
                                    line("  " + ge + " = icmp uge i64 " + ln + ", " + std::to_string(klen));
                                    line("  br i1 " + ge + ", label %" + l_cmp + ", label %" + l_false);
                                    line(l_cmp + ":");
                                    std::string d;
                                    if (ss_s >= 0) {
                                        d = "%ssb_" + std::to_string(ss_s);
                                    } else {
                                        d = tmp("swsd");
                                        line("  " + d + " = load ptr, ptr %slp_" + std::to_string(sl_s));
                                    }
                                    std::string acc_eq;
                                    size_t off = 0;
                                    while (off < klen) {
                                        size_t rem = klen - off;
                                        size_t w = (rem >= 8) ? 8 : (rem >= 4) ? 4 : (rem >= 2) ? 2 : 1;
                                        uint64_t expected = 0;
                                        for (size_t bi = 0; bi < w; ++bi) {
                                            expected |= static_cast<uint64_t>(static_cast<uint8_t>(lit[off + bi])) << (bi * 8);
                                        }
                                        const char *ity = (w == 8) ? "i64" : (w == 4) ? "i32" : (w == 2) ? "i16" : "i8";
                                        std::string ptr_off = d;
                                        if (off > 0) {
                                            ptr_off = tmp("swspo");
                                            line("  " + ptr_off + " = getelementptr inbounds i8, ptr " + d + ", i64 " + std::to_string(off));
                                        }
                                        std::string lv = tmp("swslv"), eq = tmp("swseq");
                                        line("  " + lv + " = load " + std::string(ity) + ", ptr " + ptr_off + ", align 1");
                                        line("  " + eq + " = icmp eq " + std::string(ity) + " " + lv + ", " + std::to_string(expected));
                                        if (acc_eq.empty()) {
                                            acc_eq = eq;
                                        } else {
                                            std::string na = tmp("swsa");
                                            line("  " + na + " = and i1 " + acc_eq + ", " + eq);
                                            acc_eq = na;
                                        }
                                        off += w;
                                    }
                                    std::string bx = tmp("swsbx");
                                    line("  " + bx + " = call i64 @nb_box_bool(i1 " + acc_eq + ")");
                                    line("  store i64 " + bx + ", ptr " + slot);
                                    line("  br label %" + l_done);
                                    line(l_false + ":");
                                    line("  store i64 " + std::to_string(Value::make_bool(false).raw_bits()) + ", ptr " + slot);
                                    line("  br label %" + l_done);
                                    line(l_slow + ":");
                                    std::string sv = emit_stack_helper("jit_method_starts_with", in.operands, "", true, Ty::Unknown, true);
                                    line("  store i64 " + sv + ", ptr " + slot);
                                    line("  br label %" + l_done);
                                    line(l_done + ":");
                                    std::string raw = tmp("swsr");
                                    line("  " + raw + " = load i64, ptr " + slot);
                                    vname[vid] = convert_from_boxed(raw, in.type);
                                    break;
                                }
                                std::string rb = as_boxed(in.operands[0]);
                                const size_t klen = lit.size();
                                const std::string slot = "%tmp_i64";
                                std::string ih = tmp("swh");
                                std::string l_hp = "swhp_" + std::to_string(tmp_id_++);
                                std::string l_str = "sws_" + std::to_string(tmp_id_++);
                                std::string l_cmp = "swc_" + std::to_string(tmp_id_++);
                                std::string l_false = "swf_" + std::to_string(tmp_id_++);
                                std::string l_slow = "swsl_" + std::to_string(tmp_id_++);
                                std::string l_done = "swd_" + std::to_string(tmp_id_++);
                                line("  " + ih + " = call i1 @nb_is_heap(i64 " + rb + ")");
                                line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_slow + ", !prof !7");
                                line(l_hp + ":");
                                std::string hp = tmp("swhp"), ttp = tmp("swttp"), tt = tmp("swtt"), iss = tmp("swis");
                                line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + rb + ")");
                                line("  " + ttp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                                line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
                                line("  " + iss + " = icmp eq i8 " + tt + ", " + std::to_string(tag._string));
                                line("  br i1 " + iss + ", label %" + l_str + ", label %" + l_slow + ", !prof !7");
                                line(l_str + ":");
                                std::string lp = tmp("swlp"), ln = tmp("swln"), ge = tmp("swge");
                                line("  " + lp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(StringObjLenOff));
                                line("  " + ln + " = load i64, ptr " + lp + ", !tbaa !5");
                                line("  " + ge + " = icmp uge i64 " + ln + ", " + std::to_string(klen));
                                line("  br i1 " + ge + ", label %" + l_cmp + ", label %" + l_false);
                                line(l_cmp + ":");
                                std::string dp = tmp("swdp"), d = tmp("swd");
                                line("  " + dp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(StringObjDataOff));
                                line("  " + d + " = load ptr, ptr " + dp + ", !tbaa !5");
                                // compare fixed-size chunks within bounds
                                std::string acc_eq;
                                size_t off = 0;
                                while (off < klen) {
                                    size_t rem = klen - off;
                                    size_t w = (rem >= 8) ? 8 : (rem >= 4) ? 4 : (rem >= 2) ? 2 : 1;
                                    uint64_t expected = 0;
                                    for (size_t bi = 0; bi < w; ++bi) {
                                        expected |= static_cast<uint64_t>(static_cast<uint8_t>(lit[off + bi])) << (bi * 8);
                                    }
                                    const char *ity = (w == 8) ? "i64" : (w == 4) ? "i32" : (w == 2) ? "i16" : "i8";
                                    std::string ptr_off = d;
                                    if (off > 0) {
                                        ptr_off = tmp("swpo");
                                        line("  " + ptr_off + " = getelementptr inbounds i8, ptr " + d + ", i64 " + std::to_string(off));
                                    }
                                    std::string lv = tmp("swlv"), eq = tmp("sweq");
                                    line("  " + lv + " = load " + std::string(ity) + ", ptr " + ptr_off + ", align 1");
                                    line("  " + eq + " = icmp eq " + std::string(ity) + " " + lv + ", " + std::to_string(expected));
                                    if (acc_eq.empty()) {
                                        acc_eq = eq;
                                    } else {
                                        std::string na = tmp("swa");
                                        line("  " + na + " = and i1 " + acc_eq + ", " + eq);
                                        acc_eq = na;
                                    }
                                    off += w;
                                }
                                std::string bx = tmp("swbx");
                                line("  " + bx + " = call i64 @nb_box_bool(i1 " + acc_eq + ")");
                                line("  store i64 " + bx + ", ptr " + slot);
                                line("  br label %" + l_done);
                                line(l_false + ":");
                                line("  store i64 " + std::to_string(Value::make_bool(false).raw_bits()) + ", ptr " + slot);
                                line("  br label %" + l_done);
                                line(l_slow + ":");
                                std::string sv = emit_stack_helper("jit_method_starts_with", in.operands, "", true, Ty::Unknown, true);
                                line("  store i64 " + sv + ", ptr " + slot);
                                line("  br label %" + l_done);
                                line(l_done + ":");
                                std::string raw = tmp("swr");
                                line("  " + raw + " = load i64, ptr " + slot);
                                vname[vid] = convert_from_boxed(raw, in.type);
                                break;
                            }
                            vname[vid] = emit_stack_helper("jit_method_starts_with", in.operands, "", true, in.type);
                            break;
                        }
                        if (midx == methods.substr_idx && (argc == 1 || argc == 2) && in.operands.size() == argc + 1) {
                            vname[vid] = emit_stack_helper("jit_method_substr", in.operands, ", i32 " + std::to_string(argc), true, in.type);
                            break;
                        }
                        if (midx == methods.split_idx && argc == 1 && in.operands.size() == 2) {
                            auto spit = split_stack_slot.find(vid);
                            if (spit != split_stack_slot.end()) {
                                int ss_s = sstr_slot_of(in.operands[0]);
                                const Inst &darg = f.inst(in.operands[1]);
                                if (ss_s >= 0 && darg.op == Op::LoadConst && darg.imm_u32 < fm.constants.size() &&
                                    fm.constants[darg.imm_u32].type == Constant::Type::STRING) {
                                    uint32_t dsidx = fm.constants[darg.imm_u32].string_idx;
                                    if (dsidx < chunk.strings.size() && chunk.strings[dsidx].size() == 1) {
                                        uint8_t delim = static_cast<uint8_t>(chunk.strings[dsidx][0]);
                                        std::string ss_id = std::to_string(ss_s);
                                        std::string sp_id = std::to_string(spit->second);
                                        std::string ln = tmp("spsln"), ok = tmp("spsok");
                                        std::string l_fast = "spsf_" + std::to_string(tmp_id_++);
                                        std::string l_slow = "spss_" + std::to_string(tmp_id_++);
                                        std::string l_done = "spsd_" + std::to_string(tmp_id_++);
                                        line("  " + ln + " = load i64, ptr %ssl_" + ss_id);
                                        line("  " + ok + " = icmp sge i64 " + ln + ", 0");
                                        line("  br i1 " + ok + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                                        line(l_fast + ":");
                                        std::string cnt = tmp("spcnt"), cntok = tmp("spcntok");
                                        line(
                                            "  " + cnt + " = call i64 @aot_split_1char_to_slices(ptr %ssb_" + ss_id + ", i64 " + ln + ", i8 " +
                                            std::to_string(delim) + ", ptr %spp_" + sp_id + ", ptr %spl_" + sp_id + ", i64 32)"
                                        );
                                        line("  store i64 " + cnt + ", ptr %spc_" + sp_id);
                                        line("  " + cntok + " = icmp sge i64 " + cnt + ", 0");
                                        line("  store i64 " + std::to_string(nb.none_tag) + ", ptr %tmp_i64");
                                        line("  br i1 " + cntok + ", label %" + l_done + ", label %" + l_slow + ", !prof !7");
                                        line(l_slow + ":");
                                        line("  store i64 -1, ptr %spc_" + sp_id);
                                        std::string sv = emit_stack_helper("jit_method_split", in.operands, "", true, Ty::Unknown, true);
                                        line("  store i64 " + sv + ", ptr %tmp_i64");
                                        line("  br label %" + l_done);
                                        line(l_done + ":");
                                        std::string raw = tmp("spsr");
                                        line("  " + raw + " = load i64, ptr %tmp_i64");
                                        vname[vid] = raw;
                                        break;
                                    }
                                }
                            }
                            vname[vid] = emit_stack_helper("jit_method_split", in.operands, "", true, in.type);
                            break;
                        }
                        if (midx == methods.has_key_idx && argc == 1 && in.operands.size() == 2) {
                            std::string ob = as_boxed(in.operands[0]);
                            std::string kb = as_boxed(in.operands[1]);
                            std::string ih = tmp("hkih"), hp = tmp("hkhp"), ttp = tmp("hkttp"), tt = tmp("hktt"), isd = tmp("hkisd");
                            std::string l_hp = "hkhp_" + std::to_string(tmp_id_++);
                            std::string l_del = "hkdel_" + std::to_string(tmp_id_++);
                            std::string l_djoin = "hkdj_" + std::to_string(tmp_id_++);
                            std::string l_obj = "hkobj_" + std::to_string(tmp_id_++);
                            std::string l_fast = "hkf_" + std::to_string(tmp_id_++);
                            std::string l_fjoin = "hkfj_" + std::to_string(tmp_id_++);
                            std::string l_slow = "hks_" + std::to_string(tmp_id_++);
                            std::string l_sjoin = "hkj_" + std::to_string(tmp_id_++);
                            std::string l_done = "hkd_" + std::to_string(tmp_id_++);
                            line("  " + ih + " = call i1 @nb_is_heap(i64 " + ob + ")");
                            line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_obj + ", !prof !7");
                            line(l_hp + ":");
                            line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + ob + ")");
                            line("  " + ttp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                            line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
                            line("  " + isd + " = icmp eq i8 " + tt + ", " + std::to_string(static_cast<int>(ValueTag::Delegate)));
                            line("  br i1 " + isd + ", label %" + l_del + ", label %" + l_obj);
                            line(l_del + ":");
                            const bool prep_del =
                                f.inst(in.operands[0]).op == Op::LoadSlot && prepared_delegate_slots.count(f.inst(in.operands[0]).imm_u32) != 0;
                            const uint32_t devirt_has = (prep_del && prepared_delegate_trap_fn.count(f.inst(in.operands[0]).imm_u32))
                                                            ? prepared_delegate_trap_fn[f.inst(in.operands[0]).imm_u32][2]
                                                            : UINT32_MAX;
                            std::string dv = emit_delegate_trap_fast(hp, 2, kb, std::to_string(nb.none_tag), l_slow, prep_del, devirt_has);
                            line("  br label %" + l_djoin);
                            line(l_djoin + ":");
                            line("  br label %" + l_done);
                            line(l_obj + ":");
                            std::string hr = tmp("hkr"), ok = tmp("hkok");
                            line("  " + hr + " = call i32 @aot_obj_has_key_raw(ptr %vm, i64 " + ob + ", i64 " + kb + ")");
                            line("  " + ok + " = icmp sge i32 " + hr + ", 0");
                            line("  br i1 " + ok + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                            line(l_fast + ":");
                            emit_check_bail();
                            std::string b1 = tmp("hkb1"), bx = tmp("hkbx");
                            line("  " + b1 + " = icmp ne i32 " + hr + ", 0");
                            line("  " + bx + " = call i64 @nb_box_bool(i1 " + b1 + ")");
                            line("  br label %" + l_fjoin);
                            line(l_fjoin + ":");
                            line("  br label %" + l_done);
                            line(l_slow + ":");
                            std::string sv = emit_stack_helper("jit_method_has_key", in.operands, "", true, Ty::Unknown, true);
                            line("  br label %" + l_sjoin);
                            line(l_sjoin + ":");
                            line("  br label %" + l_done);
                            line(l_done + ":");
                            std::string raw = tmp("hkrw");
                            line(
                                "  " + raw + " = phi i64 [ " + dv + ", %" + l_djoin + " ], [ " + bx + ", %" + l_fjoin + " ], [ " + sv + ", %" + l_sjoin + " ]"
                            );
                            vname[vid] = convert_from_boxed(raw, in.type);
                            break;
                        }
                        // inline leaf class method calls by checking the instance layout
                        if (argc == 0 && in.operands.size() == 1) {
                            auto lmit = leaf_methods_by_name.find(midx);
                            if (lmit != leaf_methods_by_name.end() && !lmit->second.empty()) {
                                const auto &cands = lmit->second;
                                std::string rb = as_boxed(in.operands[0]);
                                const std::string slot = "%tmp_i64";
                                std::string ih = tmp("cmh");
                                std::string l_hp = "cmhp_" + std::to_string(tmp_id_++);
                                std::string l_disp = "cmdp_" + std::to_string(tmp_id_++);
                                std::string l_ic = "cmic_" + std::to_string(tmp_id_++);
                                std::string l_h0 = "cmh0_" + std::to_string(tmp_id_++);
                                std::string l_h1 = "cmh1_" + std::to_string(tmp_id_++);
                                std::string l_sw = "cmsw_" + std::to_string(tmp_id_++);
                                std::string l_slow = "cmsl_" + std::to_string(tmp_id_++);
                                std::string l_done = "cmdn_" + std::to_string(tmp_id_++);
                                std::vector<std::string> g_lays, clbls, cset_lbls;
                                g_lays.reserve(cands.size());
                                clbls.reserve(cands.size());
                                cset_lbls.reserve(cands.size());
                                for (size_t ci = 0; ci < cands.size(); ++ci) {
                                    uint64_t csid = obj_site_id_++;
                                    std::string gl = "@aot_cm_lay_" + std::to_string(csid);
                                    module_globals_.push_back(gl + " = internal global ptr null, align 8");
                                    g_lays.push_back(gl);
                                    clbls.push_back("cmlf_" + std::to_string(tmp_id_++));
                                    cset_lbls.push_back("cmst_" + std::to_string(tmp_id_++));
                                }
                                line("  " + ih + " = call i1 @nb_is_heap(i64 " + rb + ")");
                                line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_slow + ", !prof !7");
                                line(l_hp + ":");
                                std::string inst = tmp("cmi"), ttp = tmp("cmttp"), tt = tmp("cmtt"), is_ci = tmp("cmci");
                                line("  " + inst + " = call ptr @nb_heap_ptr(i64 " + rb + ")");
                                line("  " + ttp + " = getelementptr inbounds i8, ptr " + inst + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                                line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
                                line("  " + is_ci + " = icmp eq i8 " + tt + ", " + std::to_string(static_cast<int>(ValueTag::ClassInstance)));
                                line("  br i1 " + is_ci + ", label %" + l_disp + ", label %" + l_slow + ", !prof !7");
                                line(l_disp + ":");
                                std::string lp = tmp("cmlp"), lay = tmp("cmlay");
                                line("  " + lp + " = getelementptr inbounds i8, ptr " + inst + ", i64 " + std::to_string(ClassInstanceLayoutOff));
                                line("  " + lay + " = load ptr, ptr " + lp + ", !tbaa !5");
                                // check cached layouts first
                                for (size_t ci = 0; ci < cands.size(); ++ci) {
                                    std::string glv = tmp("cmgl"), gcmp = tmp("cmgc");
                                    const bool is_last = (ci + 1 == cands.size());
                                    std::string l_next = !is_last ? ("cmnx_" + std::to_string(tmp_id_++)) : l_ic;
                                    line("  " + glv + " = load ptr, ptr " + g_lays[ci] + ", !tbaa !4");
                                    line("  " + gcmp + " = icmp eq ptr " + lay + ", " + glv);
                                    line("  br i1 " + gcmp + ", label %" + clbls[ci] + ", label %" + l_next + (is_last ? ", !prof !7" : ""));
                                    if (!is_last) {
                                        line(l_next + ":");
                                    }
                                }
                                // fall back to the class method IC on a cache miss
                                line(l_ic + ":");
                                std::string icdp = tmp("cmidp"), icd = tmp("cmid");
                                std::string ic = tmp("cmice"), l0p = tmp("cml0p"), l0 = tmp("cml0"), m0 = tmp("cmm0");
                                line("  " + icdp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(VMClassMethodICDataOff));
                                line("  " + icd + " = load ptr, ptr " + icdp + ", !tbaa !4");
                                line(
                                    "  " + ic + " = getelementptr inbounds i8, ptr " + icd + ", i64 " + std::to_string(static_cast<int64_t>(midx) * kCMICSize)
                                );
                                line("  " + l0p + " = getelementptr inbounds i8, ptr " + ic + ", i64 " + std::to_string(kCMICLayout0Off));
                                line("  " + l0 + " = load ptr, ptr " + l0p + ", !tbaa !4");
                                line("  " + m0 + " = icmp eq ptr " + lay + ", " + l0);
                                line("  br i1 " + m0 + ", label %" + l_h0 + ", label %" + l_h1);
                                line(l_h0 + ":");
                                std::string f0p = tmp("cmf0p"), f0 = tmp("cmf0");
                                line("  " + f0p + " = getelementptr inbounds i8, ptr " + ic + ", i64 " + std::to_string(kCMICFuncIdx0Off));
                                line("  " + f0 + " = load i32, ptr " + f0p + ", !tbaa !4");
                                line("  br label %" + l_sw);
                                line(l_h1 + ":");
                                std::string l1p = tmp("cml1p"), l1 = tmp("cml1"), m1 = tmp("cmm1"), l_h1ok = "cmh1ok_" + std::to_string(tmp_id_++);
                                line("  " + l1p + " = getelementptr inbounds i8, ptr " + ic + ", i64 " + std::to_string(kCMICLayout1Off));
                                line("  " + l1 + " = load ptr, ptr " + l1p + ", !tbaa !4");
                                line("  " + m1 + " = icmp eq ptr " + lay + ", " + l1);
                                line("  br i1 " + m1 + ", label %" + l_h1ok + ", label %" + l_slow);
                                line(l_h1ok + ":");
                                std::string f1p = tmp("cmf1p"), f1 = tmp("cmf1");
                                line("  " + f1p + " = getelementptr inbounds i8, ptr " + ic + ", i64 " + std::to_string(kCMICFuncIdx1Off));
                                line("  " + f1 + " = load i32, ptr " + f1p + ", !tbaa !4");
                                line("  br label %" + l_sw);
                                line(l_sw + ":");
                                std::string fidx_phi = tmp("cmfi");
                                line("  " + fidx_phi + " = phi i32 [ " + f0 + ", %" + l_h0 + " ], [ " + f1 + ", %" + l_h1ok + " ]");
                                std::string sw = "  switch i32 " + fidx_phi + ", label %" + l_slow + " [";
                                for (size_t ci = 0; ci < cands.size(); ++ci) {
                                    sw += " i32 " + std::to_string(cands[ci].func_index) + ", label %" + cset_lbls[ci];
                                }
                                sw += " ]";
                                line(sw);
                                for (size_t ci = 0; ci < cands.size(); ++ci) {
                                    line(cset_lbls[ci] + ":");
                                    std::string cur_gl = tmp("cmcg"), is_null = tmp("cmcn");
                                    std::string l_wr = "cmwr_" + std::to_string(tmp_id_++);
                                    line("  " + cur_gl + " = load ptr, ptr " + g_lays[ci] + ", !tbaa !4");
                                    line("  " + is_null + " = icmp eq ptr " + cur_gl + ", null");
                                    line("  br i1 " + is_null + ", label %" + l_wr + ", label %" + clbls[ci]);
                                    line(l_wr + ":");
                                    line("  store ptr " + lay + ", ptr " + g_lays[ci] + ", !tbaa !4");
                                    if (!cands[ci].aos_symbol.empty()) {
                                        line("  store ptr " + lay + ", ptr @" + cands[ci].symbol + "_lay, !tbaa !4");
                                    }
                                    line("  br label %" + clbls[ci]);
                                    line(clbls[ci] + ":");
                                    std::string lr = tmp("cmlr"), ok = tmp("cmok"), l_ok = "cmlok_" + std::to_string(tmp_id_++);
                                    line("  " + lr + " = call i64 @" + cands[ci].symbol + "(ptr %vm, ptr " + inst + ")");
                                    line("  " + ok + " = icmp ne i64 " + lr + ", -1");
                                    line("  br i1 " + ok + ", label %" + l_ok + ", label %" + l_slow + ", !prof !7");
                                    line(l_ok + ":");
                                    line("  store i64 " + lr + ", ptr " + slot);
                                    line("  br label %" + l_done);
                                }
                                line(l_slow + ":");
                                std::string sv =
                                    call_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 0", true, Ty::Unknown, true);
                                line("  store i64 " + sv + ", ptr " + slot);
                                line("  br label %" + l_done);
                                line(l_done + ":");
                                std::string raw = tmp("cmr");
                                line("  " + raw + " = load i64, ptr " + slot);
                                vname[vid] = convert_from_boxed(raw, in.type);
                                break;
                            }
                        }
                        vname[vid] =
                            emit_stack_helper("jit_call_method", in.operands, ", i32 " + std::to_string(midx) + ", i32 " + std::to_string(argc), true, in.type);
                        break;
                    }
                    case Op::Call: {
                        const uint32_t argc = in.imm_u32;
                        const uint32_t callee_lbl = static_cast<uint32_t>(in.imm_int);
                        if (argc == 1 && in.operands.size() == 2) {
                            const Inst &cin = f.inst(in.operands[0]);
                            if (cin.op == Op::LoadGlobal && methods.typeof_idx != UINT32_MAX && cin.imm_u32 == methods.typeof_idx) {
                                vname[vid] = emit_stack_helper("jit_call_typeof", {in.operands[1]}, "", true, in.type);
                                break;
                            }
                            if (cin.op == Op::LoadGlobal && methods.to_number_idx != UINT32_MAX && cin.imm_u32 == methods.to_number_idx) {
                                vname[vid] = emit_stack_helper("jit_call_to_number", {in.operands[1]}, "", true, in.type);
                                break;
                            }
                        }
                        // Direct call to an unshadowable global builtin via its C thunk.
                        if (!in.operands.empty() && in.operands.size() == argc + 1 && methods.frozen_global_builtins) {
                            const Inst &cin = f.inst(in.operands[0]);
                            if (cin.op == Op::LoadGlobal) {
                                auto bit = methods.frozen_global_builtins->find(cin.imm_u32);
                                if (bit != methods.frozen_global_builtins->end()) {
                                    std::string thunk = bit->second;
                                    const bool minimal_print = minimal_entry_ && thunk == "nari_aot_bg_builtin_print";
                                    if (minimal_print) {
                                        thunk = debug_codegen_ ? "nari_aot_bg_builtin_print_debug" : "nari_aot_bg_builtin_print_min";
                                    }
                                    direct_builtin_decls_.insert(thunk);
                                    std::string base;
                                    std::string saved_sb = "%sb_idx";
                                    if (fast_no_stack || lazy_1slot_gc) {
                                        std::string bgp = tmp("bbgp"), edp = tmp("bedp"), bg = tmp("bbg"), ed = tmp("bed");
                                        std::string bgi = tmp("bbgi"), edi = tmp("bedi"), df = tmp("bdf");
                                        line("  " + bgp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackStartOff));
                                        line("  " + edp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                                        line("  " + bg + " = load ptr, ptr " + bgp);
                                        line("  " + ed + " = load ptr, ptr " + edp);
                                        line("  " + bgi + " = ptrtoint ptr " + bg + " to i64");
                                        line("  " + edi + " = ptrtoint ptr " + ed + " to i64");
                                        line("  " + df + " = sub i64 " + edi + ", " + bgi);
                                        saved_sb = tmp("bsb");
                                        line("  " + saved_sb + " = lshr i64 " + df + ", 3");
                                        base = ed;
                                    } else {
                                        base = tmp("bsp");
                                        line("  " + base + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                                    }
                                    for (uint32_t a = 0; a < argc; ++a) {
                                        std::string bv = as_boxed(in.operands[1 + a]);
                                        std::string ep = tmp("bap");
                                        line("  " + ep + " = getelementptr i64, ptr " + base + ", i64 " + std::to_string(a));
                                        line("  store i64 " + bv + ", ptr " + ep);
                                    }
                                    if (argc > 0 && !minimal_print) {
                                        std::string nend = tmp("bne");
                                        std::string epp = tmp("bepp");
                                        line("  " + nend + " = getelementptr i64, ptr " + base + ", i64 " + std::to_string(argc));
                                        line("  " + epp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                                        line("  store ptr " + nend + ", ptr " + epp);
                                    }
                                    std::string raw = tmp("braw");
                                    if (minimal_print) {
                                        line("  " + raw + " = call i64 @" + thunk + "(ptr null, ptr " + base + ", i64 " + std::to_string(argc) + ", ptr null)");
                                    } else {
                                        const char *helper = thunk == "nari_aot_bg_builtin_panic" ? "aot_call_builtin_throw" : "aot_call_builtin";
                                        line(
                                            "  " + raw + " = call i64 @" + std::string(helper) + "(ptr %vm, ptr @" + thunk + ", ptr " + base + ", i64 " +
                                            std::to_string(argc) + ")"
                                        );
                                        emit_check_bail();
                                    }
                                    line(
                                        "  call ptr @vm_reset_stack_end(ptr %vm, i64 " + saved_sb + ", i64 " +
                                        std::to_string((fast_no_stack || lazy_1slot_gc) ? 0 : num_slots) + ")"
                                    );
                                    vname[vid] = convert_from_boxed(raw, in.type);
                                    break;
                                }
                            }
                        }
                        // direct fast call to immutable global functions
                        if (!in.operands.empty() && in.operands.size() == argc + 1) {
                            const Inst &cin = f.inst(in.operands[0]);
                            if (cin.op == Op::LoadGlobal) {
                                auto fit = immutable_global_funcs.find(cin.imm_u32);
                                if (fit != immutable_global_funcs.end() && fast_call_funcs.count(fit->second) && fit->second < chunk.functions.size() &&
                                    chunk.functions[fit->second].param_count == argc) {
                                    const uint32_t target_idx = fit->second;
                                    const bool pass_raw_i48 = int48_param_fast_funcs.count(target_idx) > 0;
                                    const std::string slot = "%tmp_i64";
                                    std::string dp = tmp("fcdp"), d0 = tmp("fcd0"), dok = tmp("fcdok");
                                    std::string l_chk_args = "fcca_" + std::to_string(tmp_id_++);
                                    std::string l_fast = "fcf_" + std::to_string(tmp_id_++);
                                    std::string l_slow = "fcs_" + std::to_string(tmp_id_++);
                                    std::string l_done = "fcd_" + std::to_string(tmp_id_++);
                                    line("  " + dp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(kVMJitCallDepthOff));
                                    line("  " + d0 + " = load i32, ptr " + dp);
                                    line("  " + dok + " = icmp ult i32 " + d0 + ", 512");
                                    line("  br i1 " + dok + ", label %" + l_chk_args + ", label %" + l_slow + ", !prof !7");
                                    line(l_chk_args + ":");
                                    std::vector<std::string> fast_args;
                                    fast_args.reserve(argc);
                                    for (uint32_t a = 0; a < argc; ++a) {
                                        ValueId arg_v = in.operands[1 + a];
                                        if (!pass_raw_i48) {
                                            fast_args.push_back(as_boxed(arg_v));
                                        } else if (f.inst(arg_v).type == Ty::Int48) {
                                            fast_args.push_back(as_i64(arg_v));
                                        } else {
                                            std::string ab = as_boxed(arg_v);
                                            std::string ii = tmp("fcii");
                                            std::string l_aok = "fcaok_" + std::to_string(tmp_id_++);
                                            line("  " + ii + " = call i1 @nb_is_int(i64 " + ab + ")");
                                            line("  br i1 " + ii + ", label %" + l_aok + ", label %" + l_slow + ", !prof !7");
                                            line(l_aok + ":");
                                            std::string ui = tmp("fcui");
                                            line("  " + ui + " = call i64 @nb_unbox_int(i64 " + ab + ")");
                                            fast_args.push_back(ui);
                                        }
                                    }
                                    line("  br label %" + l_fast);
                                    line(l_fast + ":");
                                    std::string d1 = tmp("fcd1"), rv = tmp("fcrv");
                                    line("  " + d1 + " = add i32 " + d0 + ", 1");
                                    line("  store i32 " + d1 + ", ptr " + dp);
                                    called_fast_funcs_[target_idx] = argc;
                                    std::string call_str = "  " + rv + " = call fastcc i64 @nari_aot_fast_" + std::to_string(target_idx) + "(ptr %vm";
                                    for (uint32_t a = 0; a < argc; ++a) {
                                        call_str += ", i64 " + fast_args[a];
                                    }
                                    call_str += ")";
                                    line(call_str);
                                    line("  store i32 " + d0 + ", ptr " + dp);
                                    emit_check_bail();
                                    line("  store i64 " + rv + ", ptr " + slot);
                                    line("  br label %" + l_done);
                                    line(l_slow + ":");
                                    {
                                        std::string call_args;
                                        for (uint32_t a = 0; a < 6; ++a) {
                                            call_args += ", i64 ";
                                            if (a < argc) {
                                                call_args += as_boxed(in.operands[1 + a]);
                                            } else {
                                                call_args += std::to_string(nb.none_tag);
                                            }
                                        }
                                        std::string sv = tmp("fslow");
                                        line(
                                            "  " + sv + " = call i64 @aot_call_user_slow(ptr %vm, i32 " + std::to_string(target_idx) + ", i32 " +
                                            std::to_string(argc) + call_args + ")"
                                        );
                                        emit_check_bail();
                                        line("  store i64 " + sv + ", ptr " + slot);
                                    }
                                    line("  br label %" + l_done);
                                    line(l_done + ":");
                                    std::string raw = tmp("fcr");
                                    line("  " + raw + " = load i64, ptr " + slot);
                                    vname[vid] = convert_from_boxed(raw, in.type);
                                    break;
                                }
                            }
                        }
                        // fast register path for 3-arg delegates
                        if (argc == 3 && in.operands.size() == 4) {
                            std::string cb = as_boxed(in.operands[0]);
                            std::string a0 = as_boxed(in.operands[1]);
                            std::string a1 = as_boxed(in.operands[2]);
                            std::string a2 = as_boxed(in.operands[3]);
                            std::string cih = tmp("cdih"), chp = tmp("cdhp"), ctp = tmp("cdtp"), ctt = tmp("cdtt"), cid = tmp("cdid");
                            std::string dv = tmp("cdv"), dok = tmp("cdok");
                            std::string l_chk = "cdc_" + std::to_string(tmp_id_++);
                            std::string l_call = "cdf_" + std::to_string(tmp_id_++);
                            std::string l_hit = "cdh_" + std::to_string(tmp_id_++);
                            std::string l_slow = "cds_" + std::to_string(tmp_id_++);
                            std::string l_sjoin = "cdj_" + std::to_string(tmp_id_++);
                            std::string l_done = "cdd_" + std::to_string(tmp_id_++);
                            line("  " + cih + " = call i1 @nb_is_heap(i64 " + cb + ")");
                            line("  br i1 " + cih + ", label %" + l_chk + ", label %" + l_slow + ", !prof !7");
                            line(l_chk + ":");
                            line("  " + chp + " = call ptr @nb_heap_ptr(i64 " + cb + ")");
                            line("  " + ctp + " = getelementptr inbounds i8, ptr " + chp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                            line("  " + ctt + " = load i8, ptr " + ctp + ", !tbaa !5");
                            line("  " + cid + " = icmp eq i8 " + ctt + ", " + std::to_string(static_cast<int>(ValueTag::Delegate)));
                            line("  br i1 " + cid + ", label %" + l_call + ", label %" + l_slow);
                            line(l_call + ":");
                            const bool prep_del =
                                f.inst(in.operands[0]).op == Op::LoadSlot && prepared_delegate_slots.count(f.inst(in.operands[0]).imm_u32) != 0;
                            if (prep_del) {
                                // inline prepared 3-arg delegate call with a stack ArrayObj
                                std::string fnp = tmp("dc3fp"), fn = tmp("dc3fn"), fn_ok = tmp("dc3fno");
                                std::string nep = tmp("dc3np"), ne = tmp("dc3ne"), ne_ok = tmp("dc3neo");
                                std::string h0 = tmp("dc3h0"), h1 = tmp("dc3h1"), h2 = tmp("dc3h2");
                                std::string h01 = tmp("dc3h01"), h012 = tmp("dc3h012"), noh = tmp("dc3nh");
                                std::string gbp = tmp("dc3gbp"), gbv = tmp("dc3gbv"), gb_ok = tmp("dc3gbo");
                                std::string dpp = tmp("dc3dpp"), dpv = tmp("dc3dpv"), dp_ok = tmp("dc3dpo");
                                std::string ok1 = tmp("dc3o1"), ok2 = tmp("dc3o2"), ok3 = tmp("dc3o3"), ok4 = tmp("dc3o4");
                                std::string l_inl = "dc3i_" + std::to_string(tmp_id_++);
                                std::string l_fb = "dc3f_" + std::to_string(tmp_id_++);
                                std::string l_end = "dc3e_" + std::to_string(tmp_id_++);
                                const bool s0 = is_provably_scalar(in.operands[1], 0);
                                const bool s1 = is_provably_scalar(in.operands[2], 0);
                                const bool s2 = is_provably_scalar(in.operands[3], 0);
                                line("  " + fnp + " = getelementptr inbounds i8, ptr " + chp + ", i64 " + std::to_string(kDelegateTrapFastEntryOff + 24));
                                line("  " + fn + " = load ptr, ptr " + fnp + ", !tbaa !5");
                                line("  " + fn_ok + " = icmp ne ptr " + fn + ", null");
                                line("  " + nep + " = getelementptr inbounds i8, ptr " + chp + ", i64 " + std::to_string(kDelegateTrapCallNoEscapeOff));
                                line("  " + ne + " = load i8, ptr " + nep + ", !tbaa !5");
                                line("  " + ne_ok + " = icmp ne i8 " + ne + ", 0");
                                if (!s0) {
                                    line("  " + h0 + " = call i1 @nb_is_heap(i64 " + a0 + ")");
                                }
                                if (!s1) {
                                    line("  " + h1 + " = call i1 @nb_is_heap(i64 " + a1 + ")");
                                }
                                if (!s2) {
                                    line("  " + h2 + " = call i1 @nb_is_heap(i64 " + a2 + ")");
                                }
                                const std::string c0 = s0 ? "false" : h0;
                                const std::string c1 = s1 ? "false" : h1;
                                const std::string c2 = s2 ? "false" : h2;
                                if (s0 && s1 && s2) {
                                    line("  " + noh + " = add i1 true, false");
                                } else {
                                    line("  " + h01 + " = or i1 " + c0 + ", " + c1);
                                    line("  " + h012 + " = or i1 " + h01 + ", " + c2);
                                    line("  " + noh + " = xor i1 " + h012 + ", true");
                                }
                                line("  " + gbp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(kVMGdbNariActiveOff));
                                line("  " + gbv + " = load i8, ptr " + gbp + ", !tbaa !4");
                                line("  " + gb_ok + " = icmp eq i8 " + gbv + ", 0");
                                line("  " + dpp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(kVMJitCallDepthOff));
                                line("  " + dpv + " = load i32, ptr " + dpp + ", !tbaa !4");
                                line("  " + dp_ok + " = icmp slt i32 " + dpv + ", 512");
                                line("  " + ok1 + " = and i1 " + fn_ok + ", " + ne_ok);
                                line("  " + ok2 + " = and i1 " + ok1 + ", " + noh);
                                line("  " + ok3 + " = and i1 " + ok2 + ", " + gb_ok);
                                line("  " + ok4 + " = and i1 " + ok3 + ", " + dp_ok);
                                line("  br i1 " + ok4 + ", label %" + l_inl + ", label %" + l_fb + ", !prof !7");
                                line(l_inl + ":");
                                std::string abuf = "%dc3_buf", aobj = "%dc3_arr";
                                std::string bp0 = tmp("dc3p0"), bp1 = tmp("dc3p1"), bp2 = tmp("dc3p2"), bend = tmp("dc3be");
                                std::string vst = tmp("dc3vs"), ven = tmp("dc3ve"), ttp = tmp("dc3tt");
                                std::string aoi = tmp("dc3ai"), abits = tmp("dc3ab");
                                std::string tgp = tmp("dc3tgp"), tgv = tmp("dc3tgv");
                                std::string dp1 = tmp("dc3dp1"), res = tmp("dc3rv"), dp2 = tmp("dc3dp2");
                                line("  " + bp0 + " = getelementptr inbounds [3 x i64], ptr " + abuf + ", i64 0, i64 0");
                                line("  " + bp1 + " = getelementptr inbounds [3 x i64], ptr " + abuf + ", i64 0, i64 1");
                                line("  " + bp2 + " = getelementptr inbounds [3 x i64], ptr " + abuf + ", i64 0, i64 2");
                                line("  " + bend + " = getelementptr inbounds [3 x i64], ptr " + abuf + ", i64 0, i64 3");
                                line("  store i64 " + a0 + ", ptr " + bp0);
                                line("  store i64 " + a1 + ", ptr " + bp1);
                                line("  store i64 " + a2 + ", ptr " + bp2);
                                line("  " + ttp + " = getelementptr inbounds i8, ptr " + aobj + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                                line("  store i8 " + std::to_string(tag._array) + ", ptr " + ttp);
                                line("  " + vst + " = getelementptr inbounds i8, ptr " + aobj + ", i64 " + std::to_string(ArrayVecStartOff));
                                line("  " + ven + " = getelementptr inbounds i8, ptr " + aobj + ", i64 " + std::to_string(ArrayVecFinishOff));
                                line("  store ptr " + bp0 + ", ptr " + vst);
                                line("  store ptr " + bend + ", ptr " + ven);
                                line("  " + aoi + " = ptrtoint ptr " + aobj + " to i64");
                                line("  " + abits + " = or i64 " + aoi + ", " + std::to_string(Value::NB_HEAP_TAG));
                                line("  " + tgp + " = getelementptr inbounds i8, ptr " + chp + ", i64 " + std::to_string(kDelegateTargetOff));
                                line("  " + tgv + " = load i64, ptr " + tgp + ", !tbaa !5");
                                line("  " + dp1 + " = add i32 " + dpv + ", 1");
                                line("  store i32 " + dp1 + ", ptr " + dpp + ", !tbaa !4");
                                std::string l_inl_exit = l_inl;
                                const uint32_t devirt_call = prepared_delegate_trap_fn.count(f.inst(in.operands[0]).imm_u32)
                                                                 ? prepared_delegate_trap_fn[f.inst(in.operands[0]).imm_u32][3]
                                                                 : UINT32_MAX;
                                if (devirt_call != UINT32_MAX && !sharded_) {
                                    std::string dsym = "@nari_aot_cfast_" + std::to_string(devirt_call);
                                    std::string isd = tmp("dc3id"), rvd = tmp("dc3rvd"), rvi = tmp("dc3rvi");
                                    std::string l_dir = "dc3dir_" + std::to_string(tmp_id_++);
                                    std::string l_ind = "dc3ind_" + std::to_string(tmp_id_++);
                                    std::string l_jn = "dc3jn_" + std::to_string(tmp_id_++);
                                    l_inl_exit = l_jn;
                                    line("  " + isd + " = icmp eq ptr " + fn + ", " + dsym);
                                    line("  br i1 " + isd + ", label %" + l_dir + ", label %" + l_ind + ", !prof !7");
                                    line(l_dir + ":");
                                    line(
                                        "  " + rvd + " = call i64 " + dsym + "(ptr %vm, i64 " + tgv + ", i64 " + abits + ", i64 " +
                                        std::to_string(nb.none_tag) + ") alwaysinline"
                                    );
                                    line("  br label %" + l_jn);
                                    line(l_ind + ":");
                                    line(
                                        "  " + rvi + " = call i64 " + fn + "(ptr %vm, i64 " + tgv + ", i64 " + abits + ", i64 " + std::to_string(nb.none_tag) +
                                        ")"
                                    );
                                    line("  br label %" + l_jn);
                                    line(l_jn + ":");
                                    line("  " + res + " = phi i64 [ " + rvd + ", %" + l_dir + " ], [ " + rvi + ", %" + l_ind + " ]");
                                } else {
                                    line(
                                        "  " + res + " = call i64 " + fn + "(ptr %vm, i64 " + tgv + ", i64 " + abits + ", i64 " + std::to_string(nb.none_tag) +
                                        ")"
                                    );
                                }
                                line("  " + dp2 + " = load i32, ptr " + dpp + ", !tbaa !4");
                                std::string dp3 = tmp("dc3dp3");
                                line("  " + dp3 + " = sub i32 " + dp2 + ", 1");
                                line("  store i32 " + dp3 + ", ptr " + dpp + ", !tbaa !4");
                                std::string bp_p = tmp("dc3bp"), bp_v = tmp("dc3bv"), b_ok = tmp("dc3bk");
                                line("  " + bp_p + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(VMJitBailOff));
                                line("  " + bp_v + " = load i8, ptr " + bp_p);
                                line("  " + b_ok + " = icmp eq i8 " + bp_v + ", 0");
                                line("  br i1 " + b_ok + ", label %" + l_end + ", label %" + l_slow + ", !prof !7");
                                line(l_fb + ":");
                                std::string fbrv = tmp("dc3fr"), fbok = tmp("dc3fk");
                                line(
                                    "  " + fbrv + " = call i64 @aot_call_delegate_3_prepared(ptr %vm, i64 " + cb + ", i64 " + a0 + ", i64 " + a1 + ", i64 " +
                                    a2 + ")"
                                );
                                line("  " + fbok + " = icmp ne i64 " + fbrv + ", -1");
                                line("  br i1 " + fbok + ", label %" + l_end + ", label %" + l_slow + ", !prof !7");
                                line(l_end + ":");
                                line("  " + dv + " = phi i64 [ " + res + ", %" + l_inl_exit + " ], [ " + fbrv + ", %" + l_fb + " ]");
                                line("  br label %" + l_hit);
                            } else {
                                line(
                                    "  " + dv + " = call i64 @aot_call_delegate_3_raw(ptr %vm, i64 " + cb + ", i64 " + a0 + ", i64 " + a1 + ", i64 " + a2 + ")"
                                );
                                line("  " + dok + " = icmp ne i64 " + dv + ", -1");
                                line("  br i1 " + dok + ", label %" + l_hit + ", label %" + l_slow + ", !prof !7");
                            }
                            line(l_hit + ":");
                            line("  br label %" + l_done);
                            line(l_slow + ":");
                            emit_check_bail();
                            std::string sv = emit_stack_helper(
                                "jit_call_value", in.operands, ", i32 " + std::to_string(argc) + ", i32 " + std::to_string(callee_lbl), true, Ty::Unknown, true
                            );
                            line("  br label %" + l_sjoin);
                            line(l_sjoin + ":");
                            line("  br label %" + l_done);
                            line(l_done + ":");
                            std::string raw = tmp("cdr");
                            line("  " + raw + " = phi i64 [ " + dv + ", %" + l_hit + " ], [ " + sv + ", %" + l_sjoin + " ]");
                            vname[vid] = convert_from_boxed(raw, in.type);
                            break;
                        }
                        vname[vid] = emit_stack_helper(
                            "jit_call_value", in.operands, ", i32 " + std::to_string(argc) + ", i32 " + std::to_string(callee_lbl), true, in.type
                        );
                        break;
                    }
                    case Op::CallSpread:
                        vname[vid] = emit_stack_helper("jit_call_spread", in.operands, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    case Op::MakeArray: {
                        if (skipped_json_make_arr.count(vid)) {
                            vname[vid] = "0";
                            break;
                        }
                        if (auto f2a = flat2d_ma_adj.find(vid); f2a != flat2d_ma_adj.end()) {
                            const auto &fi = flat2d_infos[f2a->second];
                            std::string id = std::to_string(fi.adj_slot);
                            std::string cp = tmp("f2cp");
                            line("  " + cp + " = load ptr, ptr %f2p_" + id);
                            line("  call void @free(ptr " + cp + ")");
                            line("  store ptr null, ptr %f2p_" + id);
                            line("  store i64 0, ptr %f2r_" + id);
                            line("  store i64 0, ptr %f2c_" + id);
                            vname[vid] = "0";
                            break;
                        }
                        if (auto f2r = flat2d_ma_row.find(vid); f2r != flat2d_ma_row.end()) {
                            const auto &fi = flat2d_infos[f2r->second];
                            line("  store i64 0, ptr %f2rl_" + std::to_string(fi.adj_slot));
                            vname[vid] = "0";
                            break;
                        }
                        auto mit = make_array_ua_slot.find(vid);
                        if (mit != make_array_ua_slot.end()) {
                            if (const_int_arr_global.count(mit->second)) {
                                vname[vid] = "0";
                                break;
                            }
                            std::string ss_id = std::to_string(mit->second);
                            std::string curp = tmp("uacp");
                            line("  " + curp + " = load ptr, ptr %uap_" + ss_id);
                            line("  call void @aot_ua_free(ptr " + curp + ", ptr %uas_" + ss_id + ")");
                            line("  store ptr %uas_" + ss_id + ", ptr %uap_" + ss_id);
                            line("  store i64 64, ptr %uac_" + ss_id);
                            const bool is_i32_ua = slot_ua_is_i32[mit->second];
                            const size_t n = in.operands.size();
                            if (n > 64) {
                                std::string gr = tmp("uagr"), np = tmp("uanp"), nc = tmp("uanc");
                                line(
                                    "  " + gr + " = call { ptr, i64 } " + std::string(is_i32_ua ? "@aot_ua_grow32" : "@aot_ua_grow") + "(ptr %uas_" + ss_id +
                                    ", ptr %uas_" + ss_id + ", i64 0, i64 64, i64 " + std::to_string(n) + ") #0"
                                );
                                line("  " + np + " = extractvalue { ptr, i64 } " + gr + ", 0");
                                line("  " + nc + " = extractvalue { ptr, i64 } " + gr + ", 1");
                                line("  store ptr " + np + ", ptr %uap_" + ss_id);
                                line("  store i64 " + nc + ", ptr %uac_" + ss_id);
                            }
                            if (n > 0) {
                                std::string wp = tmp("uawp");
                                line("  " + wp + " = load ptr, ptr %uap_" + ss_id);
                                for (size_t i = 0; i < n; ++i) {
                                    std::string v = slot_ua_is_boxed[mit->second] ? as_boxed(in.operands[i]) : as_i64(in.operands[i]);
                                    std::string ep = tmp("uaep");
                                    if (is_i32_ua) {
                                        std::string v32 = tmp("uav32");
                                        line("  " + v32 + " = trunc i64 " + v + " to i32");
                                        line("  " + ep + " = getelementptr inbounds i32, ptr " + wp + ", i64 " + std::to_string(i));
                                        line("  store i32 " + v32 + ", ptr " + ep);
                                    } else {
                                        line("  " + ep + " = getelementptr inbounds i64, ptr " + wp + ", i64 " + std::to_string(i));
                                        line("  store i64 " + v + ", ptr " + ep);
                                    }
                                }
                            }
                            line("  store i64 " + std::to_string(n) + ", ptr %ual_" + ss_id);
                            vname[vid] = "0";
                            break;
                        }
                        if ((in.imm_u32 == 0 && in.operands.empty() && !fast_no_stack) || (in.imm_u32 == 3 && in.operands.size() == 3 && !fast_no_stack)) {
                            std::string av = tmp("arrv");
                            if (in.imm_u32 == 0) {
                                line("  " + av + " = call i64 @jit_make_array_reserved_raw(i32 4)");
                            } else {
                                std::string a0 = as_boxed(in.operands[0]);
                                std::string a1 = as_boxed(in.operands[1]);
                                std::string a2 = as_boxed(in.operands[2]);
                                line("  " + av + " = call i64 @aot_make_array_3_raw(i64 " + a0 + ", i64 " + a1 + ", i64 " + a2 + ")");
                            }
                            std::string gtp = tmp("agtp"), gt = tmp("agt"), gtv = tmp("agtv"), gtc = tmp("agtc");
                            std::string l_gc = "agc_" + std::to_string(tmp_id_++);
                            std::string l_ok = "agok_" + std::to_string(tmp_id_++);
                            line("  " + gtp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(VMAotGcTriggerOff));
                            line("  " + gt + " = load ptr, ptr " + gtp);
                            line("  " + gtv + " = load i8, ptr " + gt);
                            line("  " + gtc + " = icmp ne i8 " + gtv + ", 0");
                            line("  br i1 " + gtc + ", label %" + l_gc + ", label %" + l_ok + ", !prof !8");
                            line(l_gc + ":");
                            std::string gbase = tmp("agsp"), gep = tmp("agep"), gne = tmp("agne"), gepp = tmp("agepp");
                            line("  " + gbase + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                            line("  " + gep + " = getelementptr i64, ptr " + gbase + ", i64 0");
                            line("  store i64 " + av + ", ptr " + gep);
                            line("  " + gne + " = getelementptr i64, ptr " + gbase + ", i64 1");
                            line("  " + gepp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                            line("  store ptr " + gne + ", ptr " + gepp);
                            line("  call void @jit_safepoint_keep(ptr %vm) #0");
                            line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                            line("  br label %" + l_ok);
                            line(l_ok + ":");
                            vname[vid] = convert_from_boxed(av, in.type);
                            break;
                        }
                        vname[vid] = emit_stack_helper("jit_make_array", in.operands, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    }
                    case Op::ArrayPush:
                        vname[vid] = emit_stack_helper("jit_array_push", in.operands, "", true, in.type);
                        break;
                    case Op::ArraySpread:
                        vname[vid] = emit_stack_helper("jit_array_spread", in.operands, "", true, in.type);
                        break;
                    case Op::MakeObject: {
                        if (skipped_json_make_obj.count(vid)) {
                            vname[vid] = "0";
                            break;
                        }
                        const uint32_t n_pairs = in.imm_u32;
                        bool can_shape_inline = (n_pairs >= 1 && n_pairs <= 6 && in.operands.size() == n_pairs * 2);
                        uint32_t sidx[6] = {0, 0, 0, 0, 0, 0};
                        if (can_shape_inline) {
                            for (uint32_t p = 0; p < n_pairs; ++p) {
                                const Inst &kin = f.inst(in.operands[p * 2]);
                                if (kin.op != Op::LoadConst || kin.imm_u32 >= fm.constants.size() || fm.constants[kin.imm_u32].type != Constant::Type::STRING) {
                                    can_shape_inline = false;
                                    break;
                                }
                                sidx[p] = fm.constants[kin.imm_u32].string_idx;
                                for (uint32_t q = 0; q < p; ++q) {
                                    if (sidx[q] == sidx[p]) {
                                        can_shape_inline = false;
                                        break;
                                    }
                                }
                                if (!can_shape_inline) {
                                    break;
                                }
                            }
                        }
                        if (can_shape_inline) {
                            std::string v[6] = {"0", "0", "0", "0", "0", "0"};
                            for (uint32_t p = 0; p < n_pairs; ++p) {
                                v[p] = as_boxed(in.operands[p * 2 + 1]);
                            }
                            uint64_t site_id = obj_site_id_++;
                            std::string gname = "@aot_obj_shape_" + std::to_string(site_id);
                            module_globals_.push_back(gname + " = internal global ptr null, align 8");
                            uint64_t s01 = static_cast<uint64_t>(sidx[0]) | (static_cast<uint64_t>(sidx[1]) << 32);
                            uint64_t s23 = static_cast<uint64_t>(sidx[2]) | (static_cast<uint64_t>(sidx[3]) << 32);
                            uint64_t s45 = static_cast<uint64_t>(sidx[4]) | (static_cast<uint64_t>(sidx[5]) << 32);
                            std::string sh0 = tmp("osh0"), isnull = tmp("oshn"), sh1 = tmp("osh1"), sh = tmp("osh");
                            std::string l_init = "oshi_" + std::to_string(tmp_id_++);
                            std::string l_alloc = "osha_" + std::to_string(tmp_id_++);
                            line("  " + sh0 + " = load ptr, ptr " + gname);
                            line("  " + isnull + " = icmp eq ptr " + sh0 + ", null");
                            line("  br i1 " + isnull + ", label %" + l_init + ", label %" + l_alloc + ", !prof !8");
                            line(l_init + ":");
                            if (n_pairs <= 4) {
                                line(
                                    "  " + sh1 + " = call ptr @aot_object_shape_for_site(ptr %vm, ptr " + gname + ", i32 " + std::to_string(n_pairs) +
                                    ", i64 " + std::to_string(s01) + ", i64 " + std::to_string(s23) + ") #0"
                                );
                            } else {
                                line(
                                    "  " + sh1 + " = call ptr @aot_object_shape_for_site6(ptr %vm, ptr " + gname + ", i32 " + std::to_string(n_pairs) +
                                    ", i64 " + std::to_string(s01) + ", i64 " + std::to_string(s23) + ", i64 " + std::to_string(s45) + ") #0"
                                );
                            }
                            line("  store ptr " + sh1 + ", ptr " + gname);
                            line("  br label %" + l_alloc);
                            line(l_alloc + ":");
                            line("  " + sh + " = load ptr, ptr " + gname);
                            std::string objv = tmp("objv");
                            if (n_pairs <= 4) {
                                line(
                                    "  " + objv + " = call i64 @aot_make_object_shaped_direct(ptr " + sh + ", i32 " + std::to_string(n_pairs) + ", i64 " +
                                    v[0] + ", i64 " + v[1] + ", i64 " + v[2] + ", i64 " + v[3] + ")"
                                );
                            } else {
                                line(
                                    "  " + objv + " = call i64 @jit_make_object_shaped_raw6(ptr " + sh + ", i32 " + std::to_string(n_pairs) + ", i64 " + v[0] +
                                    ", i64 " + v[1] + ", i64 " + v[2] + ", i64 " + v[3] + ", i64 " + v[4] + ", i64 " + v[5] + ")"
                                );
                            }
                            // check GC trigger byte after allocation
                            std::string gtp = tmp("gtp"), gt = tmp("gt"), gtv = tmp("gtv"), gtc = tmp("gtc");
                            std::string l_gc = "ogc_" + std::to_string(tmp_id_++);
                            std::string l_ok = "ogok_" + std::to_string(tmp_id_++);
                            line("  " + gtp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(VMAotGcTriggerOff));
                            line("  " + gt + " = load ptr, ptr " + gtp);
                            line("  " + gtv + " = load i8, ptr " + gt);
                            line("  " + gtc + " = icmp ne i8 " + gtv + ", 0");
                            line("  br i1 " + gtc + ", label %" + l_gc + ", label %" + l_ok + ", !prof !8");
                            line(l_gc + ":");
                            if (lazy_1slot_gc) {
                                std::string edp = tmp("ogedp"), ed = tmp("oged"), gne = tmp("ogne");
                                line("  " + edp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                                line("  " + ed + " = load ptr, ptr " + edp);
                                line("  store i64 " + objv + ", ptr " + ed);
                                line("  " + gne + " = getelementptr i64, ptr " + ed + ", i64 1");
                                line("  store ptr " + gne + ", ptr " + edp);
                                line("  call void @jit_safepoint_keep(ptr %vm) #0");
                                std::string ed2 = tmp("oged2"), edr = tmp("ogedr");
                                line("  " + ed2 + " = load ptr, ptr " + edp);
                                line("  " + edr + " = getelementptr i64, ptr " + ed2 + ", i64 -1");
                                line("  store ptr " + edr + ", ptr " + edp);
                            } else {
                                std::string gbase = tmp("gsp"), gep = tmp("gep"), gne = tmp("gne"), gepp = tmp("gepp");
                                line("  " + gbase + " = call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                                line("  store i64 " + objv + ", ptr " + gbase);
                                line("  " + gne + " = getelementptr inbounds i64, ptr " + gbase + ", i64 1");
                                line("  " + gepp + " = getelementptr inbounds i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                                line("  store ptr " + gne + ", ptr " + gepp);
                                line("  call void @jit_safepoint_keep(ptr %vm) #0");
                                line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                            }
                            line("  br label %" + l_ok);
                            line(l_ok + ":");
                            vname[vid] = convert_from_boxed(objv, in.type);
                            break;
                        }
                        std::string site_name = "@aot_obj_site_" + std::to_string(obj_site_id_++);
                        module_globals_.push_back(site_name + " = internal global i8 0, align 1");
                        vname[vid] =
                            emit_stack_helper("aot_make_object_site", in.operands, ", i32 " + std::to_string(in.imm_u32) + ", ptr " + site_name, true, in.type);
                        break;
                    }
                    case Op::ObjectSpread:
                        vname[vid] = emit_stack_helper("jit_object_spread", in.operands, "", true, in.type);
                        break;
                    case Op::ObjectSet:
                        vname[vid] = emit_stack_helper("jit_object_set", in.operands, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    case Op::MakeClosure: {
                        const uint32_t pc = static_cast<uint32_t>(in.bytecode_pc);
                        if (pc + 5 > fm.code.size()) {
                            return false;
                        }
                        const uint16_t cap_count = static_cast<uint16_t>((fm.code[pc + 3] << 8) | fm.code[pc + 4]);
                        const size_t desc_len = 5 + static_cast<size_t>(cap_count) * 3;
                        if (pc + desc_len > fm.code.size()) {
                            return false;
                        }
                        std::string desc_name = "@aot_closure_site_" + std::to_string(obj_site_id_++);
                        emit_private_bytes_global(desc_name, fm.code.data() + pc, desc_len, 1);
                        vname[vid] = emit_stack_helper("jit_make_closure", in.operands, ", ptr " + desc_name, true, in.type);
                        break;
                    }
                    case Op::StrConcat: {
                        if (in.imm_u32 == 0 && in.operands.size() == 2 && f.inst(in.operands[1]).type == Ty::Int48) {
                            std::string sb = as_boxed(in.operands[0]);
                            std::string iv = as_i64(in.operands[1]);
                            // per-site cache for short constant string plus small int concatenation
                            const Inst &lhs_in = f.inst(in.operands[0]);
                            bool has_site_cache = false;
                            std::string sc_gname;
                            if (lhs_in.op == Op::LoadConst && lhs_in.imm_u32 < fm.constants.size() &&
                                fm.constants[lhs_in.imm_u32].type == Constant::Type::STRING) {
                                const uint32_t sidx = fm.constants[lhs_in.imm_u32].string_idx;
                                if (sidx < chunk.strings.size() && chunk.strings[sidx].size() >= 1 && chunk.strings[sidx].size() <= 4) {
                                    has_site_cache = true;
                                    sc_gname = "@aot_sc_" + std::to_string(obj_site_id_++);
                                    module_globals_.push_back(sc_gname + " = internal global [16 x i64] zeroinitializer, align 8");
                                }
                            }
                            if (has_site_cache) {
                                std::string rng = tmp("scrng"), sc_ep = tmp("scep"), sc_v = tmp("scv"), sc_ok = tmp("scok");
                                std::string l_chk = "scck_" + std::to_string(tmp_id_++);
                                std::string l_hit = "scht_" + std::to_string(tmp_id_++);
                                std::string l_miss = "scms_" + std::to_string(tmp_id_++);
                                std::string l_mfill = "scmf_" + std::to_string(tmp_id_++);
                                std::string l_mslow = "scml_" + std::to_string(tmp_id_++);
                                std::string l_msjoin = "scmj_" + std::to_string(tmp_id_++);
                                std::string l_done = "scdn_" + std::to_string(tmp_id_++);
                                line("  " + rng + " = icmp ult i64 " + iv + ", 16");
                                line("  br i1 " + rng + ", label %" + l_chk + ", label %" + l_miss + ", !prof !7");
                                line(l_chk + ":");
                                line("  " + sc_ep + " = getelementptr inbounds [16 x i64], ptr " + sc_gname + ", i64 0, i64 " + iv);
                                line("  " + sc_v + " = load i64, ptr " + sc_ep + ", !tbaa !4");
                                line("  " + sc_ok + " = icmp ne i64 " + sc_v + ", 0");
                                line("  br i1 " + sc_ok + ", label %" + l_hit + ", label %" + l_miss + ", !prof !7");
                                line(l_hit + ":");
                                line("  br label %" + l_done);
                                line(l_miss + ":");
                                std::string cv = tmp("scsi"), cok = tmp("scsok");
                                line("  " + cv + " = call i64 @aot_str_concat_str_int_raw(i64 " + sb + ", i64 " + iv + ")");
                                line("  " + cok + " = icmp ne i64 " + cv + ", -1");
                                line("  br i1 " + cok + ", label %" + l_mfill + ", label %" + l_mslow + ", !prof !7");
                                line(l_mfill + ":");
                                std::string l_st = "scst_" + std::to_string(tmp_id_++), l_nost = "scns_" + std::to_string(tmp_id_++);
                                line("  br i1 " + rng + ", label %" + l_st + ", label %" + l_nost + ", !prof !7");
                                line(l_st + ":");
                                std::string st_ep = tmp("scsep");
                                line("  " + st_ep + " = getelementptr inbounds [16 x i64], ptr " + sc_gname + ", i64 0, i64 " + iv);
                                line("  store i64 " + cv + ", ptr " + st_ep + ", !tbaa !4");
                                line("  br label %" + l_done);
                                line(l_nost + ":");
                                line("  br label %" + l_done);
                                line(l_mslow + ":");
                                std::string sv = emit_stack_helper("jit_str_concat", in.operands, "", true, Ty::Unknown, true);
                                line("  br label %" + l_msjoin);
                                line(l_msjoin + ":");
                                line("  br label %" + l_done);
                                line(l_done + ":");
                                std::string raw = tmp("scsir");
                                line(
                                    "  " + raw + " = phi i64 [ " + sc_v + ", %" + l_hit + " ], [ " + cv + ", %" + l_st + " ], [ " + cv + ", %" + l_nost +
                                    " ], [ " + sv + ", %" + l_msjoin + " ]"
                                );
                                vname[vid] = convert_from_boxed(raw, in.type);
                                break;
                            }
                            std::string cv = tmp("scsi"), cok = tmp("scsok");
                            std::string l_fast = "scsif_" + std::to_string(tmp_id_++);
                            std::string l_slow = "scsis_" + std::to_string(tmp_id_++);
                            std::string l_sjoin = "scsij_" + std::to_string(tmp_id_++);
                            std::string l_done = "scsid_" + std::to_string(tmp_id_++);
                            line("  " + cv + " = call i64 @aot_str_concat_str_int_raw(i64 " + sb + ", i64 " + iv + ")");
                            line("  " + cok + " = icmp ne i64 " + cv + ", -1");
                            line("  br i1 " + cok + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                            line(l_fast + ":");
                            line("  br label %" + l_done);
                            line(l_slow + ":");
                            std::string sv = emit_stack_helper("jit_str_concat", in.operands, "", true, Ty::Unknown, true);
                            line("  br label %" + l_sjoin);
                            line(l_sjoin + ":");
                            line("  br label %" + l_done);
                            line(l_done + ":");
                            std::string raw = tmp("scsir");
                            line("  " + raw + " = phi i64 [ " + cv + ", %" + l_fast + " ], [ " + sv + ", %" + l_sjoin + " ]");
                            vname[vid] = convert_from_boxed(raw, in.type);
                            break;
                        }
                        // choose the concat mode for in-place or chain heads
                        const char *fn = (in.imm_u32 == 1) ? "jit_str_concat_inplace" : (in.imm_u32 == 2) ? "jit_str_concat_chain_head" : "jit_str_concat";
                        vname[vid] = emit_stack_helper(fn, in.operands, "", true, in.type);
                        break;
                    }
                    case Op::StrConcatN: {
                        auto sit = strconcat_stack_slot.find(vid);
                        if (sit != strconcat_stack_slot.end()) {
                            std::string ss_id = std::to_string(sit->second);
                            for (size_t i = 0; i < in.operands.size(); ++i) {
                                std::string bv = as_boxed(in.operands[i]);
                                std::string ap = tmp("ssap");
                                line("  " + ap + " = getelementptr inbounds i64, ptr %ssa_" + ss_id + ", i64 " + std::to_string(i));
                                line("  store i64 " + bv + ", ptr " + ap);
                            }
                            std::string rlen = tmp("ssrl"), ok = tmp("ssrok");
                            std::string l_slow = "scns_" + std::to_string(tmp_id_++);
                            std::string l_done = "scnd_" + std::to_string(tmp_id_++);
                            line(
                                "  " + rlen + " = call i64 @aot_str_concat_to_buf(ptr %ssa_" + ss_id + ", i32 " + std::to_string(in.imm_u32) + ", ptr %ssb_" +
                                ss_id + ", i64 512)"
                            );
                            line("  store i64 " + rlen + ", ptr %ssl_" + ss_id);
                            line("  " + ok + " = icmp sge i64 " + rlen + ", 0");
                            line("  store i64 " + std::to_string(nb.none_tag) + ", ptr %tmp_i64");
                            line("  br i1 " + ok + ", label %" + l_done + ", label %" + l_slow + ", !prof !7");
                            line(l_slow + ":");
                            std::string sv = emit_stack_helper("jit_str_concat_n", in.operands, ", i32 " + std::to_string(in.imm_u32), true, Ty::Unknown, true);
                            line("  store i64 " + sv + ", ptr %tmp_i64");
                            line("  br label %" + l_done);
                            line(l_done + ":");
                            std::string raw = tmp("scnr");
                            line("  " + raw + " = load i64, ptr %tmp_i64");
                            vname[vid] = raw;
                            break;
                        }
                        vname[vid] = emit_stack_helper("jit_str_concat_n", in.operands, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    }
                    case Op::SubstrToNumber: {
                        if (in.operands.size() == 2 && f.inst(in.operands[1]).type == Ty::Int48) {
                            int sl_s = sslice_slot_of(in.operands[0]);
                            if (sl_s >= 0) {
                                std::string sl_id = std::to_string(sl_s);
                                std::string pos = as_i64(in.operands[1]);
                                const std::string slot = "%tmp_i64";
                                std::string ln = tmp("stsln"), okb = tmp("stsok");
                                std::string l_buf = "stsb_" + std::to_string(tmp_id_++);
                                std::string l_fast = "stsf_" + std::to_string(tmp_id_++);
                                std::string l_slow = "stss_" + std::to_string(tmp_id_++);
                                std::string l_done = "stsd_" + std::to_string(tmp_id_++);
                                line("  " + ln + " = load i64, ptr %sll_" + sl_id);
                                line("  " + okb + " = icmp sge i64 " + ln + ", 0");
                                line("  br i1 " + okb + ", label %" + l_buf + ", label %" + l_slow + ", !prof !7");
                                line(l_buf + ":");
                                std::string sp = tmp("stsp"), rv = tmp("stsrv"), ok = tmp("stsrok");
                                line("  " + sp + " = load ptr, ptr %slp_" + sl_id);
                                line("  " + rv + " = call i64 @aot_slice_substr_to_number_raw(ptr " + sp + ", i64 " + ln + ", i64 " + pos + ")");
                                line("  " + ok + " = icmp ne i64 " + rv + ", -1");
                                line("  br i1 " + ok + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                                line(l_fast + ":");
                                line("  store i64 " + rv + ", ptr " + slot);
                                line("  br label %" + l_done);
                                line(l_slow + ":");
                                std::string sv = emit_stack_helper("jit_substr_to_number", in.operands, "", true, Ty::Unknown, true);
                                line("  store i64 " + sv + ", ptr " + slot);
                                line("  br label %" + l_done);
                                line(l_done + ":");
                                std::string raw = tmp("stsrw");
                                line("  " + raw + " = load i64, ptr " + slot);
                                vname[vid] = convert_from_boxed(raw, in.type);
                                break;
                            }
                            std::string sb = as_boxed(in.operands[0]);
                            std::string pos = as_i64(in.operands[1]);
                            const std::string slot = "%tmp_i64";
                            std::string rv = tmp("stnr"), ok = tmp("stnok");
                            std::string l_fast = "stnf_" + std::to_string(tmp_id_++);
                            std::string l_slow = "stns_" + std::to_string(tmp_id_++);
                            std::string l_done = "stnd_" + std::to_string(tmp_id_++);
                            line("  " + rv + " = call i64 @aot_substr_to_number_raw(i64 " + sb + ", i64 " + pos + ")");
                            line("  " + ok + " = icmp ne i64 " + rv + ", -1");
                            line("  br i1 " + ok + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                            line(l_fast + ":");
                            line("  store i64 " + rv + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_slow + ":");
                            std::string sv = emit_stack_helper("jit_substr_to_number", in.operands, "", true, Ty::Unknown, true);
                            line("  store i64 " + sv + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_done + ":");
                            std::string raw = tmp("stnrw");
                            line("  " + raw + " = load i64, ptr " + slot);
                            vname[vid] = convert_from_boxed(raw, in.type);
                            break;
                        }
                        vname[vid] = emit_stack_helper("jit_substr_to_number", in.operands, "", true, in.type);
                        break;
                    }
                    case Op::StrAppendSlot: {
                        block_ua_raw.erase(in.imm_u32);
                        vname[vid] = emit_stack_helper("jit_str_append_slot", in.operands, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        if (in.imm_u32 < num_slots && slot_wt_alloca[in.imm_u32]) {
                            std::string p = tmp("sap"), rv = tmp("sar");
                            line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(in.imm_u32) + ")");
                            line("  " + rv + " = load i64, ptr " + p);
                            line("  store i64 " + rv + ", ptr %slot_" + std::to_string(in.imm_u32));
                        }
                        break;
                    }
                    case Op::StrAppendGlobal:
                        vname[vid] = emit_stack_helper("jit_str_append_global", in.operands, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    case Op::FormatValue:
                        vname[vid] = emit_stack_helper("jit_format_value", in.operands, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    case Op::IterArray: {
                        // skip allocation when IterArray receives an ArrayObj
                        std::string xb = as_boxed(in.operands[0]);
                        const std::string slot = "%tmp_i64";
                        std::string ih = tmp("iah");
                        std::string l_hp = "iahp_" + std::to_string(tmp_id_++);
                        std::string l_fast = "iaf_" + std::to_string(tmp_id_++);
                        std::string l_slow = "ias_" + std::to_string(tmp_id_++);
                        std::string l_done = "iad_" + std::to_string(tmp_id_++);
                        line("  " + ih + " = call i1 @nb_is_heap(i64 " + xb + ")");
                        line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_slow + ", !prof !7");
                        line(l_hp + ":");
                        std::string hp = tmp("iahp"), ttp = tmp("iattp"), tt = tmp("iatt"), isa = tmp("iaisa");
                        line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + xb + ")");
                        line("  " + ttp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                        line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
                        line("  " + isa + " = icmp eq i8 " + tt + ", " + std::to_string(tag._array));
                        line("  br i1 " + isa + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                        line(l_fast + ":");
                        line("  store i64 " + xb + ", ptr " + slot);
                        line("  br label %" + l_done);
                        line(l_slow + ":");
                        std::string sv = emit_stack_helper("jit_iter_array", in.operands, "", true, Ty::Unknown, true);
                        line("  store i64 " + sv + ", ptr " + slot);
                        line("  br label %" + l_done);
                        line(l_done + ":");
                        std::string raw = tmp("iar");
                        line("  " + raw + " = load i64, ptr " + slot);
                        if (auto ias = iter_arr_def_slot.find(vid); ias != iter_arr_def_slot.end()) {
                            const std::string sid = std::to_string(ias->second);
                            std::string ahp = tmp("iahdr"), bp = tmp("iabp"), ep = tmp("iaep");
                            std::string bg = tmp("iabg"), ed = tmp("iaed"), bi = tmp("iabi"), ei = tmp("iaei"), df = tmp("iadf"), ln = tmp("ialn");
                            line("  " + ahp + " = call ptr @nb_heap_ptr(i64 " + raw + ")");
                            line("  " + bp + " = getelementptr inbounds i8, ptr " + ahp + ", i64 " + std::to_string(ArrayVecStartOff));
                            line("  " + ep + " = getelementptr inbounds i8, ptr " + ahp + ", i64 " + std::to_string(ArrayVecFinishOff));
                            line("  " + bg + " = load ptr, ptr " + bp + ", !tbaa !5");
                            line("  " + ed + " = load ptr, ptr " + ep + ", !tbaa !5");
                            line("  " + bi + " = ptrtoint ptr " + bg + " to i64");
                            line("  " + ei + " = ptrtoint ptr " + ed + " to i64");
                            line("  " + df + " = sub i64 " + ei + ", " + bi);
                            line("  " + ln + " = lshr i64 " + df + ", 3");
                            line("  store ptr " + bg + ", ptr %ia_beg_" + sid);
                            line("  store i64 " + ln + ", ptr %ia_len_" + sid);
                        }
                        vname[vid] = convert_from_boxed(raw, in.type);
                        break;
                    }
                    case Op::LoadProperty: {
                        if (scalar_json_arr_prop_skip.count(vid)) {
                            vname[vid] = "0";
                            break;
                        }
                        if (auto sjpit = scalar_json_prop_read.find(vid); sjpit != scalar_json_prop_read.end()) {
                            const uint32_t ps = sjpit->second.first;
                            const ScalarJsonFieldInfo &fi = sjpit->second.second;
                            std::string ps_s = std::to_string(ps);
                            std::string okv = tmp("jpok"), l_f = "jppf_" + std::to_string(tmp_id_++), l_s = "jpps_" + std::to_string(tmp_id_++),
                                        l_d = "jppd_" + std::to_string(tmp_id_++);
                            line("  " + okv + " = load i1, ptr %jpok_" + ps_s);
                            line("  br i1 " + okv + ", label %" + l_f + ", label %" + l_s + ", !prof !7");
                            line(l_f + ":");
                            std::string gep = tmp("jppp"), raw = tmp("jppv"), fbx = tmp("jppb");
                            line("  " + gep + " = getelementptr inbounds [16 x i64], ptr %jpo_" + ps_s + ", i64 0, i64 " + std::to_string(fi.out_offset));
                            line("  " + raw + " = load i64, ptr " + gep);
                            if (fi.kind == 1) {
                                std::string bi = tmp("jppbi");
                                line("  " + bi + " = icmp ne i64 " + raw + ", 0");
                                line("  " + fbx + " = call i64 @nb_box_bool(i1 " + bi + ")");
                            } else {
                                line("  " + fbx + " = call i64 @nb_box_int(i64 " + raw + ")");
                            }
                            line("  store i64 " + fbx + ", ptr %tmp_i64");
                            line("  br label %" + l_d);
                            line(l_s + ":");
                            std::string ob = as_boxed(in.operands[0]);
                            std::string sv = tmp("jppsv");
                            line(
                                "  " + sv + " = call i64 @aot_load_prop(ptr %vm, i64 " + ob + ", i32 " + std::to_string(in.imm_u32) + ", ptr @aot_prop_sh_" +
                                std::to_string(obj_site_id_) + ", ptr @aot_prop_sl_" + std::to_string(obj_site_id_) + ")"
                            );
                            module_globals_.push_back("@aot_prop_sh_" + std::to_string(obj_site_id_) + " = internal global ptr null, align 8");
                            module_globals_.push_back("@aot_prop_sl_" + std::to_string(obj_site_id_) + " = internal global i32 0, align 4");
                            obj_site_id_++;
                            emit_check_bail();
                            line("  store i64 " + sv + ", ptr %tmp_i64");
                            line("  br label %" + l_d);
                            line(l_d + ":");
                            std::string res = tmp("jppres");
                            line("  " + res + " = load i64, ptr %tmp_i64");
                            vname[vid] = convert_from_boxed(res, in.type);
                            break;
                        }
                        // Inline arr.length and str.length property reads.
                        if (in.imm_u32 == methods.length_method_idx && in.operands.size() == 1) {
                            int ua_s = ua_slot_of(in.operands[0]);
                            if (ua_s >= 0) {
                                auto cit = const_int_arr_global.find(static_cast<uint32_t>(ua_s));
                                if (cit != const_int_arr_global.end()) {
                                    int64_t clen = static_cast<int64_t>(cit->second.second);
                                    vname[vid] = (in.type == Ty::Int48) ? std::to_string(clen) : std::to_string(Value::make_int(clen).raw_bits());
                                    break;
                                }
                                std::string ln = tmp("ualen");
                                line("  " + ln + " = load i64, ptr %ual_" + std::to_string(ua_s));
                                if (in.type == Ty::Int48) {
                                    vname[vid] = ln;
                                } else {
                                    std::string bx = tmp("ualbx");
                                    line("  " + bx + " = call i64 @nb_box_int(i64 " + ln + ")");
                                    vname[vid] = convert_from_boxed(bx, in.type);
                                }
                                break;
                            }
                            if (f.inst(in.operands[0]).op == Op::LoadSlot && iter_arr_slots.count(f.inst(in.operands[0]).imm_u32)) {
                                const std::string sid = std::to_string(f.inst(in.operands[0]).imm_u32);
                                std::string ln = tmp("ialr");
                                line("  " + ln + " = load i64, ptr %ia_len_" + sid);
                                if (in.type == Ty::Int48) {
                                    vname[vid] = ln;
                                } else {
                                    std::string bx = tmp("ialbx");
                                    line("  " + bx + " = call i64 @nb_box_int(i64 " + ln + ")");
                                    vname[vid] = convert_from_boxed(bx, in.type);
                                }
                                break;
                            }
                            std::string rb = as_boxed(in.operands[0]);
                            const std::string slot = "%tmp_i64";
                            std::string ih = tmp("lplh");
                            std::string l_hp = "lplhp_" + std::to_string(tmp_id_++);
                            std::string l_arr = "lpla_" + std::to_string(tmp_id_++);
                            std::string l_chk_str = "lplcs_" + std::to_string(tmp_id_++);
                            std::string l_str = "lpls_" + std::to_string(tmp_id_++);
                            std::string l_slow = "lplf_" + std::to_string(tmp_id_++);
                            std::string l_done = "lpld_" + std::to_string(tmp_id_++);
                            line("  " + ih + " = call i1 @nb_is_heap(i64 " + rb + ")");
                            line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_slow + ", !prof !7");
                            line(l_hp + ":");
                            std::string hp = tmp("lplp"), ttp = tmp("lplttp"), tt = tmp("lpltt"), ia = tmp("lplia");
                            line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + rb + ")");
                            line("  " + ttp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                            line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
                            line("  " + ia + " = icmp eq i8 " + tt + ", " + std::to_string(tag._array));
                            line("  br i1 " + ia + ", label %" + l_arr + ", label %" + l_chk_str + ", !prof !7");
                            line(l_arr + ":");
                            std::string bp = tmp("lplbp"), ep = tmp("lplep"), bg = tmp("lplbg"), ed = tmp("lpled"), bi = tmp("lplbi"), ei = tmp("lplei"),
                                        df = tmp("lpldf"), ln = tmp("lplln"), bx = tmp("lplbx");
                            line("  " + bp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(ArrayVecStartOff));
                            line("  " + ep + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(ArrayVecFinishOff));
                            line("  " + bg + " = load ptr, ptr " + bp + ", !tbaa !5");
                            line("  " + ed + " = load ptr, ptr " + ep + ", !tbaa !5");
                            line("  " + bi + " = ptrtoint ptr " + bg + " to i64");
                            line("  " + ei + " = ptrtoint ptr " + ed + " to i64");
                            line("  " + df + " = sub i64 " + ei + ", " + bi);
                            line("  " + ln + " = lshr i64 " + df + ", 3");
                            line("  " + bx + " = call i64 @nb_box_int(i64 " + ln + ")");
                            line("  store i64 " + bx + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_chk_str + ":");
                            std::string is_s = tmp("lpliss");
                            line("  " + is_s + " = icmp eq i8 " + tt + ", " + std::to_string(tag._string));
                            line("  br i1 " + is_s + ", label %" + l_str + ", label %" + l_slow);
                            line(l_str + ":");
                            std::string slp = tmp("lplslp"), sln = tmp("lplsln"), sbx = tmp("lplsbx");
                            line("  " + slp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(StringObjLenOff));
                            line("  " + sln + " = load i64, ptr " + slp + ", !tbaa !5");
                            line("  " + sbx + " = call i64 @nb_box_int(i64 " + sln + ")");
                            line("  store i64 " + sbx + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_slow + ":");
                            std::string sv = emit_stack_helper("jit_get_property", in.operands, ", i32 " + std::to_string(in.imm_u32), true, Ty::Unknown, true);
                            line("  store i64 " + sv + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_done + ":");
                            std::string raw = tmp("lplr");
                            line("  " + raw + " = load i64, ptr " + slot);
                            vname[vid] = convert_from_boxed(raw, in.type);
                            break;
                        }
                        const bool is_p0_recv =
                            p0_readonly_cache && !in.operands.empty() && f.inst(in.operands[0]).op == Op::LoadSlot && f.inst(in.operands[0]).imm_u32 == 0;
                        // reuse cached entry-block property on param 0
                        if (is_p0_recv && p0_cached_props_emitted.count(in.imm_u32)) {
                            const std::string slot = "%tmp_i64";
                            std::string hok = tmp("p0hok");
                            std::string l_hit = "p0ph_" + std::to_string(tmp_id_++);
                            std::string l_miss = "p0pm_" + std::to_string(tmp_id_++);
                            std::string l_done = "p0pd_" + std::to_string(tmp_id_++);
                            line("  " + hok + " = load i1, ptr %p0_hdr_ok");
                            line("  br i1 " + hok + ", label %" + l_hit + ", label %" + l_miss);
                            line(l_hit + ":");
                            std::string cv = tmp("p0cv");
                            line("  " + cv + " = load i64, ptr %p0_prop_" + std::to_string(in.imm_u32));
                            line("  store i64 " + cv + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_miss + ":");
                            std::string sv = emit_stack_helper("jit_get_property", in.operands, ", i32 " + std::to_string(in.imm_u32), true, Ty::Unknown, true);
                            line("  store i64 " + sv + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_done + ":");
                            std::string raw = tmp("p0pr");
                            line("  " + raw + " = load i64, ptr " + slot);
                            vname[vid] = convert_from_boxed(raw, in.type);
                            break;
                        }
                        // per-site monomorphic object shape cache
                        uint64_t psite = obj_site_id_++;
                        std::string g_shape = "@aot_prop_sh_" + std::to_string(psite);
                        std::string g_slot = "@aot_prop_sl_" + std::to_string(psite);
                        module_globals_.push_back(g_shape + " = internal global ptr null, align 8");
                        module_globals_.push_back(g_slot + " = internal global i32 0, align 4");
                        std::string ob = as_boxed(in.operands[0]);
                        if (!is_p0_recv) {
                            std::string raw = tmp("lpr");
                            line(
                                "  " + raw + " = call i64 @aot_load_prop(ptr %vm, i64 " + ob + ", i32 " + std::to_string(in.imm_u32) + ", ptr " + g_shape +
                                ", ptr " + g_slot + ")"
                            );
                            emit_check_bail();
                            vname[vid] = convert_from_boxed(raw, in.type);
                            break;
                        }
                        const std::string slot = "%tmp_i64";
                        std::string l_fast = "lpf_" + std::to_string(tmp_id_++);
                        std::string l_slow = "lps_" + std::to_string(tmp_id_++);
                        std::string l_done = "lpd_" + std::to_string(tmp_id_++);
                        if (is_p0_recv && p0_hdr_emitted) {
                            // param 0 header is already validated in the entry block
                            std::string hok = tmp("p0ok"), osh = tmp("p0sh"), csh = tmp("p0csh"), eqs = tmp("p0eq"), ok2 = tmp("p0ok2");
                            line("  " + hok + " = load i1, ptr %p0_hdr_ok");
                            line("  " + osh + " = load ptr, ptr %p0_shape");
                            line("  " + csh + " = load ptr, ptr " + g_shape + ", !tbaa !4");
                            line("  " + eqs + " = icmp eq ptr " + csh + ", " + osh);
                            line("  " + ok2 + " = and i1 " + hok + ", " + eqs);
                            line("  br i1 " + ok2 + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                            line(l_fast + ":");
                            std::string sl32 = tmp("lpsl32"), sl64 = tmp("lpsl64"), fb = tmp("lpfb"), fp = tmp("lpfp"), fv = tmp("lpfv");
                            line("  " + sl32 + " = load i32, ptr " + g_slot + ", !tbaa !4");
                            line("  " + sl64 + " = zext i32 " + sl32 + " to i64");
                            line("  " + fb + " = load ptr, ptr %p0_fb");
                            line("  " + fp + " = getelementptr inbounds i64, ptr " + fb + ", i64 " + sl64);
                            line("  " + fv + " = load i64, ptr " + fp + ", !tbaa !6");
                            if (b.id == f.entry && p0_entry_props.count(in.imm_u32)) {
                                line("  store i64 " + fv + ", ptr %p0_prop_" + std::to_string(in.imm_u32));
                                p0_cached_props_emitted.insert(in.imm_u32);
                            }
                            line("  store i64 " + fv + ", ptr " + slot);
                            line("  br label %" + l_done);
                        } else {
                            std::string ih = tmp("lph");
                            std::string l_hp = "lphp_" + std::to_string(tmp_id_++);
                            std::string l_chk_gen = "lpcg_" + std::to_string(tmp_id_++);
                            std::string l_obj = "lpob_" + std::to_string(tmp_id_++);
                            line("  " + ih + " = call i1 @nb_is_heap(i64 " + ob + ")");
                            line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_slow + ", !prof !7");
                            line(l_hp + ":");
                            std::string op = tmp("lpop"), gfp = tmp("lpgfp"), gf = tmp("lpgf"), isgf = tmp("lpisgf");
                            line("  " + op + " = call ptr @nb_heap_ptr(i64 " + ob + ")");
                            line("  " + gfp + " = getelementptr inbounds i8, ptr " + op + ", i64 " + std::to_string(kHeapHeaderGcFastObjOff));
                            line("  " + gf + " = load i8, ptr " + gfp + ", !tbaa !5");
                            line("  " + isgf + " = icmp eq i8 " + gf + ", 1");
                            line("  br i1 " + isgf + ", label %" + l_obj + "_inl, label %" + l_chk_gen + ", !prof !7");
                            line(l_obj + "_inl:");
                            std::string cshi = tmp("lpcshi"), oshpi = tmp("lpospi"), oshi = tmp("lposhi"), eqsi = tmp("lpeqsi");
                            line("  " + cshi + " = load ptr, ptr " + g_shape + ", !tbaa !4");
                            line("  " + oshpi + " = getelementptr inbounds i8, ptr " + op + ", i64 " + std::to_string(ObjShapeOff));
                            line("  " + oshi + " = load ptr, ptr " + oshpi + ", !tbaa !5");
                            line("  " + eqsi + " = icmp eq ptr " + cshi + ", " + oshi);
                            line("  br i1 " + eqsi + ", label %" + l_fast + "_inl, label %" + l_slow + ", !prof !7");
                            line(l_fast + "_inl:");
                            std::string sl32i = tmp("lpsl32i"), sl64i = tmp("lpsl64i"), fbi = tmp("lpfbi"), fpi = tmp("lpfpi"), fvi = tmp("lpfvi");
                            line("  " + sl32i + " = load i32, ptr " + g_slot + ", !tbaa !4");
                            line("  " + sl64i + " = zext i32 " + sl32i + " to i64");
                            line("  " + fbi + " = getelementptr inbounds i8, ptr " + op + ", i64 " + std::to_string(kObjInlineFieldsOff));
                            line("  " + fpi + " = getelementptr inbounds i64, ptr " + fbi + ", i64 " + sl64i);
                            line("  " + fvi + " = load i64, ptr " + fpi + ", !tbaa !6");
                            if (is_p0_recv && b.id == f.entry) {
                                line("  store i1 true, ptr %p0_hdr_ok");
                                line("  store ptr " + oshi + ", ptr %p0_shape");
                                line("  store ptr " + fbi + ", ptr %p0_fb");
                                if (p0_entry_props.count(in.imm_u32)) {
                                    line("  store i64 " + fvi + ", ptr %p0_prop_" + std::to_string(in.imm_u32));
                                }
                            }
                            line("  store i64 " + fvi + ", ptr " + slot);
                            line("  br label %" + l_done);
                            line(l_chk_gen + ":");
                            std::string ttp = tmp("lpttp"), tt = tmp("lptt"), iso = tmp("lpiso");
                            std::string dmp = tmp("lpdm"), dm = tmp("lpdmv"), lmp = tmp("lplm"), lm = tmp("lplmv");
                            std::string ndm = tmp("lpndm"), nlm = tmp("lpnl"), ok0 = tmp("lpok0"), ok1 = tmp("lpok1");
                            line("  " + ttp + " = getelementptr inbounds i8, ptr " + op + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                            line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
                            line("  " + iso + " = icmp eq i8 " + tt + ", " + std::to_string(static_cast<int>(ValueTag::Object)));
                            line("  br i1 " + iso + ", label %" + l_obj + "_g, label %" + l_slow);
                            line(l_obj + "_g:");
                            line("  " + dmp + " = getelementptr inbounds i8, ptr " + op + ", i64 " + std::to_string(ObjDictModeOff));
                            line("  " + dm + " = load i8, ptr " + dmp + ", !tbaa !5");
                            line("  " + lmp + " = getelementptr inbounds i8, ptr " + op + ", i64 " + std::to_string(ObjLazyFieldMaskOff));
                            line("  " + lm + " = load i64, ptr " + lmp + ", !tbaa !5");
                            line("  " + ndm + " = icmp eq i8 " + dm + ", 0");
                            line("  " + nlm + " = icmp eq i64 " + lm + ", 0");
                            line("  " + ok1 + " = and i1 " + ndm + ", " + nlm);
                            line("  br i1 " + ok1 + ", label %" + l_obj + ", label %" + l_slow);
                            line(l_obj + ":");
                            std::string csh = tmp("lpcsh"), oshp = tmp("lposp"), osh = tmp("lposh"), eqs = tmp("lpeqs");
                            line("  " + csh + " = load ptr, ptr " + g_shape + ", !tbaa !4");
                            line("  " + oshp + " = getelementptr inbounds i8, ptr " + op + ", i64 " + std::to_string(ObjShapeOff));
                            line("  " + osh + " = load ptr, ptr " + oshp + ", !tbaa !5");
                            line("  " + eqs + " = icmp eq ptr " + csh + ", " + osh);
                            line("  br i1 " + eqs + ", label %" + l_fast + ", label %" + l_slow + ", !prof !7");
                            line(l_fast + ":");
                            std::string sl32 = tmp("lpsl32"), sl64 = tmp("lpsl64"), fbp = tmp("lpfbp"), fb = tmp("lpfb"), fp = tmp("lpfp"), fv = tmp("lpfv");
                            line("  " + sl32 + " = load i32, ptr " + g_slot + ", !tbaa !4");
                            line("  " + sl64 + " = zext i32 " + sl32 + " to i64");
                            line("  " + fbp + " = getelementptr inbounds i8, ptr " + op + ", i64 " + std::to_string(ObjFieldsStartOff));
                            line("  " + fb + " = load ptr, ptr " + fbp + ", !tbaa !5");
                            line("  " + fp + " = getelementptr inbounds i64, ptr " + fb + ", i64 " + sl64);
                            line("  " + fv + " = load i64, ptr " + fp + ", !tbaa !6");
                            if (is_p0_recv && b.id == f.entry) {
                                line("  store i1 true, ptr %p0_hdr_ok");
                                line("  store ptr " + osh + ", ptr %p0_shape");
                                line("  store ptr " + fb + ", ptr %p0_fb");
                                p0_hdr_emitted = true;
                                if (p0_entry_props.count(in.imm_u32)) {
                                    line("  store i64 " + fv + ", ptr %p0_prop_" + std::to_string(in.imm_u32));
                                    p0_cached_props_emitted.insert(in.imm_u32);
                                }
                            }
                            line("  store i64 " + fv + ", ptr " + slot);
                            line("  br label %" + l_done);
                        }
                        line(l_slow + ":");
                        std::string sv = tmp("lpsv");
                        line(
                            "  " + sv + " = call i64 @aot_load_prop_slow(ptr %vm, i64 " + ob + ", i32 " + std::to_string(in.imm_u32) + ", ptr " + g_shape +
                            ", ptr " + g_slot + ") #0"
                        );
                        emit_check_bail();
                        line("  store i64 " + sv + ", ptr " + slot);
                        line("  br label %" + l_done);
                        line(l_done + ":");
                        std::string raw = tmp("lpr");
                        line("  " + raw + " = load i64, ptr " + slot);
                        vname[vid] = convert_from_boxed(raw, in.type);
                        break;
                    }
                    case Op::StoreProperty:
                        vname[vid] = emit_stack_helper("jit_set_property", in.operands, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    case Op::LoadCapture:
                        vname[vid] = emit_stack_helper("jit_load_capture", {}, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    case Op::StoreCapture:
                        emit_stack_helper("jit_store_capture", in.operands, ", i32 " + std::to_string(in.imm_u32), false, Ty::Unknown);
                        break;
                    case Op::LoadBuiltin:
                        vname[vid] = emit_stack_helper("jit_load_builtin", {}, ", i32 " + std::to_string(in.imm_u32), true, in.type);
                        break;
                    case Op::LoadThis:
                        vname[vid] = emit_stack_helper("jit_load_this", {}, "", true, in.type);
                        break;
                    case Op::NewInstance:
                        vname[vid] = emit_stack_helper(
                            "jit_new_instance",
                            in.operands,
                            ", i32 " + std::to_string(in.imm_u32) + ", i32 " + std::to_string(static_cast<uint32_t>(in.imm_int)),
                            true,
                            in.type
                        );
                        break;
                    case Op::VariantTag:
                        vname[vid] = emit_stack_helper("jit_variant_tag", in.operands, "", true, in.type);
                        break;
                    case Op::VariantEnum:
                        vname[vid] = emit_stack_helper("jit_variant_enum", in.operands, "", true, in.type);
                        break;
                    case Op::VariantData:
                        vname[vid] = emit_stack_helper("jit_variant_data", in.operands, "", true, in.type);
                        break;
                    case Op::MakeRegex:
                        vname[vid] = emit_stack_helper(
                            "jit_make_regex",
                            {},
                            ", i32 " + std::to_string(in.imm_u32) + ", i32 " + std::to_string(static_cast<uint32_t>(in.imm_int)),
                            true,
                            in.type
                        );
                        break;
                    case Op::Spawn:
                        vname[vid] = emit_stack_helper("jit_spawn", in.operands, "", true, in.type);
                        break;
                    case Op::MakeKvPairs:
                        vname[vid] = emit_stack_helper("jit_make_kv_pairs", in.operands, "", true, in.type);
                        break;
                    case Op::CheckType: {
                        if (skipped_json_transparent.count(vid)) {
                            const ValueId src = in.operands[0];
                            if (in.type == f.inst(src).type) {
                                vname[vid] = get_val(src);
                            } else if (in.type == Ty::Int48) {
                                vname[vid] = as_i64(src);
                            } else if (in.type == Ty::Float) {
                                vname[vid] = as_f64(src);
                            } else if (in.type == Ty::Bool) {
                                vname[vid] = as_i1(src);
                            } else {
                                vname[vid] = as_boxed(src);
                            }
                            break;
                        }
                        const std::string tn = (in.imm_u32 < chunk.strings.size()) ? chunk.strings[in.imm_u32] : "";
                        if (!in.operands.empty()) {
                            const Inst &src = f.inst(in.operands[0]);
                            if (src.op == Op::LoadSlot && src.imm_u32 < orig_slots && slot_unboxed_arr[src.imm_u32] &&
                                ua_check_type_satisfied(in.imm_u32, !slot_ua_is_boxed[src.imm_u32])) {
                                vname[vid] = "0";
                                break;
                            }
                        }
                        if (tn == "any" || tn == "unknown") {
                            // top types are always satisfied
                            if (in.type == f.inst(in.operands[0]).type) {
                                vname[vid] = vname[in.operands[0]];
                            } else {
                                vname[vid] = convert_from_boxed(as_boxed(in.operands[0]), in.type);
                            }
                            break;
                        }
                        Ty expected_ty = Ty::Unknown;
                        if (tn == "int") {
                            expected_ty = Ty::Int48;
                        } else if (tn == "float") {
                            expected_ty = Ty::Float;
                        } else if (tn == "number") {
                            expected_ty = Ty::Number;
                        } else if (tn == "bool") {
                            expected_ty = Ty::Bool;
                        } else if (tn == "null") {
                            expected_ty = Ty::None;
                        }

                        const Ty src_ty = f.inst(in.operands[0]).type;
                        const bool satisfied =
                            (expected_ty != Ty::Unknown && src_ty == expected_ty) ||
                            ((expected_ty == Ty::Float || expected_ty == Ty::Number) && (src_ty == Ty::Int48 || src_ty == Ty::Float || src_ty == Ty::Number));
                        if (satisfied) {
                            // type check is known at compile time
                            if (in.type == src_ty) {
                                vname[vid] = vname[in.operands[0]];
                            } else {
                                vname[vid] = convert_from_boxed(as_boxed(in.operands[0]), in.type);
                            }
                            break;
                        }
                        auto emit_check_fail_slow = [&](const std::string &bx, const std::string &l_ok, const std::string &l_fail) {
                            line(l_fail + ":");
                            const uint64_t ctx_pc = (static_cast<uint64_t>(static_cast<uint32_t>(in.imm_int)) << 32) | static_cast<uint32_t>(in.bytecode_pc);
                            emit_stack_helper(
                                "jit_check_type_aot",
                                in.operands,
                                ", i32 " + std::to_string(in.imm_u32) + ", i64 " + std::to_string(ctx_pc),
                                true,
                                Ty::Unknown,
                                true
                            );
                            line("  br label %" + l_ok);
                            line(l_ok + ":");
                            vname[vid] = convert_from_boxed(bx, in.type);
                        };
                        if (tn == "string" || tn == "array" || tn == "Array" || tn == "any[]") {
                            const auto expected_tag = (tn == "string") ? tag._string : tag._array;
                            std::string bx = as_boxed(in.operands[0]);
                            std::string ih = tmp("cts_h"), hp = tmp("cts_p"), ttp = tmp("cts_tp"), tt = tmp("cts_t"), iss = tmp("cts_ok");
                            std::string l_hp = "ctsh_" + std::to_string(tmp_id_++);
                            std::string l_ok = "ctok_" + std::to_string(tmp_id_++);
                            std::string l_fail = "ctfl_" + std::to_string(tmp_id_++);
                            line("  " + ih + " = call i1 @nb_is_heap(i64 " + bx + ")");
                            line("  br i1 " + ih + ", label %" + l_hp + ", label %" + l_fail + ", !prof !7");
                            line(l_hp + ":");
                            line("  " + hp + " = call ptr @nb_heap_ptr(i64 " + bx + ")");
                            line("  " + ttp + " = getelementptr inbounds i8, ptr " + hp + ", i64 " + std::to_string(kHeapHeaderTypeTagOff));
                            line("  " + tt + " = load i8, ptr " + ttp + ", !tbaa !5");
                            line("  " + iss + " = icmp eq i8 " + tt + ", " + std::to_string(expected_tag));
                            line("  br i1 " + iss + ", label %" + l_ok + ", label %" + l_fail + ", !prof !7");
                            emit_check_fail_slow(bx, l_ok, l_fail);
                            break;
                        }
                        if (expected_ty != Ty::Unknown) {
                            // inline tag check with cold helper fallback
                            std::string bx = as_boxed(in.operands[0]);
                            std::string ok_c;
                            if (expected_ty == Ty::Int48) {
                                ok_c = tmp("cti");
                                line("  " + ok_c + " = call i1 @nb_is_int(i64 " + bx + ")");
                            } else if (expected_ty == Ty::Bool) {
                                std::string sh = tmp("ctsh");
                                ok_c = tmp("ctb");
                                line("  " + sh + " = lshr i64 " + bx + ", 48");
                                line("  " + ok_c + " = icmp eq i64 " + sh + ", " + std::to_string(tag._bool));
                            } else if (expected_ty == Ty::None) {
                                std::string sh = tmp("ctsh");
                                ok_c = tmp("ctn");
                                line("  " + sh + " = lshr i64 " + bx + ", 48");
                                line("  " + ok_c + " = icmp eq i64 " + sh + ", " + std::to_string(tag._none));
                            } else if (expected_ty == Ty::Number || expected_ty == Ty::Float) {
                                std::string sh = tmp("ctsh"), isf = tmp("ctfl"), isi = tmp("ctin");
                                ok_c = tmp("ctnm");
                                line("  " + sh + " = lshr i64 " + bx + ", 48");
                                line("  " + isf + " = icmp ult i64 " + sh + ", " + std::to_string(tag._heap));
                                line("  " + isi + " = call i1 @nb_is_int(i64 " + bx + ")");
                                line("  " + ok_c + " = or i1 " + isf + ", " + isi);
                            }
                            std::string l_ok = "ctok_" + std::to_string(tmp_id_++);
                            std::string l_fail = "ctfl_" + std::to_string(tmp_id_++);
                            line("  br i1 " + ok_c + ", label %" + l_ok + ", label %" + l_fail + ", !prof !7");
                            emit_check_fail_slow(bx, l_ok, l_fail);
                            break;
                        }
                        const uint64_t ctx_pc = (static_cast<uint64_t>(static_cast<uint32_t>(in.imm_int)) << 32) | static_cast<uint32_t>(in.bytecode_pc);
                        const char *chk_helper = aot_type_check_is_simple(tn) ? "jit_check_type_aot" : "jit_check_type";
                        vname[vid] = emit_stack_helper(
                            chk_helper, in.operands, ", i32 " + std::to_string(in.imm_u32) + ", i64 " + std::to_string(ctx_pc), true, in.type
                        );
                        break;
                    }
                    case Op::CloseUpvalues:
                        emit_stack_helper("jit_close_upvalues", {}, ", i32 " + std::to_string(in.imm_u32), false, Ty::Unknown);
                        break;
                    case Op::Pow:
                        vname[vid] = emit_stack_helper("jit_pow", in.operands, "", true, in.type);
                        break;
                    default:
                        return false;
                }
                if (delegate_prepare_vids.count(vid)) {
                    std::string dvprep = as_boxed(vid);
                    line("  call void @aot_delegate_prepare(ptr %vm, i64 " + dvprep + ")");
                }
                if (lazy_1slot_gc && gc_root_slot[vid] == 0 && !vname[vid].empty()) {
                    std::string edp = tmp("lgredp"), capp = tmp("lgrcap"), ed = tmp("lgred"), cap = tmp("lgrc");
                    std::string need = tmp("lgrn"), ok = tmp("lgrok");
                    std::string l_res = "lgrres_" + std::to_string(tmp_id_++);
                    std::string l_psh = "lgrpsh_" + std::to_string(tmp_id_++);
                    line("  " + edp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                    line("  " + capp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackCapacityOff));
                    line("  " + ed + " = load ptr, ptr " + edp);
                    line("  " + cap + " = load ptr, ptr " + capp);
                    line("  " + need + " = getelementptr i64, ptr " + ed + ", i64 64");
                    line("  " + ok + " = icmp ult ptr " + need + ", " + cap);
                    line("  br i1 " + ok + ", label %" + l_psh + ", label %" + l_res + ", !prof !7");
                    line(l_res + ":");
                    line("  call void @jit_reserve(ptr %vm, i32 64) #0");
                    emit_check_bail();
                    line("  br label %" + l_psh);
                    line(l_psh + ":");
                    std::string ed2 = tmp("lgred2"), ed3 = tmp("lgred3");
                    line("  " + ed2 + " = load ptr, ptr " + edp);
                    line("  store i64 " + vname[vid] + ", ptr " + ed2);
                    line("  " + ed3 + " = getelementptr i64, ptr " + ed2 + ", i64 1");
                    line("  store ptr " + ed3 + ", ptr " + edp);
                    line("  store i1 true, ptr %lazy_gc_pushed");
                } else if (!fast_no_stack && !lazy_1slot_gc && gc_root_slot[vid] != UINT32_MAX && !vname[vid].empty()) {
                    std::string gp = tmp("gcr");
                    line("  " + gp + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(gc_root_slot[vid]) + ")");
                    line("  store i64 " + vname[vid] + ", ptr " + gp);
                }
                if (lazy_1slot_gc) {
                    for (uint32_t clr_slot : clear_gc_roots_after[vid]) {
                        if (clr_slot == 0) {
                            std::string edp = tmp("lgcedp"), ed = tmp("lgced"), ed1 = tmp("lgced1");
                            line("  " + edp + " = getelementptr i8, ptr %vm, i64 " + std::to_string(VMStackFinishOff));
                            line("  " + ed + " = load ptr, ptr " + edp);
                            line("  " + ed1 + " = getelementptr i64, ptr " + ed + ", i64 -1");
                            line("  store ptr " + ed1 + ", ptr " + edp);
                            line("  store i1 false, ptr %lazy_gc_pushed");
                        }
                    }
                } else if (!fast_no_stack) {
                    for (uint32_t clr_slot : clear_gc_roots_after[vid]) {
                        std::string cp = tmp("gclr");
                        line("  " + cp + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(clr_slot) + ")");
                        line("  store i64 " + std::to_string(nb.none_tag) + ", ptr " + cp);
                    }
                }
            }

            // Emit terminator
            if (b.terminator == InvalidValue) {
                if (!is_fast_call) {
                    line("  call void @vm_inline_return(ptr %vm, i64 " + std::to_string(nb.none_tag) + ")");
                    line("  ret void");
                } else if (fast_no_stack) {
                    line("  ret i64 " + std::to_string(nb.none_tag));
                } else {
                    line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 0)");
                    line("  ret i64 " + std::to_string(nb.none_tag));
                }
                continue;
            }
            const Inst &term = f.inst(b.terminator);
            switch (term.op) {
                case Op::Jump:
                    emit_phi_stores(b.id, term.target0);
                    if (term.target0 <= b.id && !aot_short_loop[term.target0]) {
                        emit_backedge_poll();
                    }
                    if (term.target0 <= b.id && aot_unroll_loop[term.target0]) {
                        line("  br label %latch_b" + std::to_string(term.target0));
                    } else {
                        line("  br label %b" + std::to_string(term.target0));
                    }
                    break;
                case Op::Branch: {
                    std::string cond = as_i1(term.operands[0]);
                    const bool t_has_phi = !f.blocks[term.target0].phis.empty();
                    const bool f_has_phi = !f.blocks[term.target1].phis.empty();
                    const bool t_back = term.target0 <= b.id && !aot_short_loop[term.target0];
                    const bool f_back = term.target1 <= b.id && !aot_short_loop[term.target1];
                    const bool t_unroll = term.target0 <= b.id && aot_unroll_loop[term.target0];
                    const bool f_unroll = term.target1 <= b.id && aot_unroll_loop[term.target1];
                    if (!t_has_phi && !f_has_phi && !t_back && !f_back && !t_unroll && !f_unroll) {
                        // branchless merge diamond for sorted array merges
                        const BlockId t0 = term.target0, t1 = term.target1;
                        if (t0 > b.id && t1 > b.id && t0 != t1 && f.blocks[t0].preds.size() == 1 && f.blocks[t1].preds.size() == 1 &&
                            f.blocks[t0].phis.empty() && f.blocks[t1].phis.empty() && f.blocks[t0].terminator != InvalidValue &&
                            f.blocks[t1].terminator != InvalidValue) {
                            const Inst &tm0 = f.inst(f.blocks[t0].terminator);
                            const Inst &tm1 = f.inst(f.blocks[t1].terminator);
                            if (tm0.op == Op::Jump && tm1.op == Op::Jump && tm0.target0 == tm1.target0 && tm0.target0 >= 0 &&
                                static_cast<size_t>(tm0.target0) < f.blocks.size() && f.blocks[tm0.target0].phis.empty() && tm0.target0 > b.id) {
                                const Inst &cmp = f.inst(term.operands[0]);
                                if ((cmp.op == Op::ICmpLe || cmp.op == Op::ICmpLt || cmp.op == Op::ICmpGe || cmp.op == Op::ICmpGt) &&
                                    cmp.operands.size() == 2) {
                                    const Inst &li0 = f.inst(cmp.operands[0]);
                                    const Inst &li1 = f.inst(cmp.operands[1]);
                                    if (li0.op == Op::LoadIndex && li1.op == Op::LoadIndex && li0.operands.size() == 2 && li1.operands.size() == 2 &&
                                        li0.type == Ty::Int48 && li1.type == Ty::Int48 && f.inst(li0.operands[0]).op == Op::LoadSlot &&
                                        f.inst(li1.operands[0]).op == Op::LoadSlot && f.inst(li0.operands[0]).imm_u32 == f.inst(li1.operands[0]).imm_u32 &&
                                        f.inst(li0.operands[1]).op == Op::LoadSlot && f.inst(li1.operands[1]).op == Op::LoadSlot) {
                                        const uint32_t src_s = f.inst(li0.operands[0]).imm_u32;
                                        const uint32_t i_s = f.inst(li0.operands[1]).imm_u32;
                                        const uint32_t j_s = f.inst(li1.operands[1]).imm_u32;
                                        if (src_s < orig_slots && slot_unboxed_arr[src_s] && !slot_ua_is_boxed[src_s] && i_s != j_s && i_s < orig_slots &&
                                            j_s < orig_slots && slot_in_alloca[i_s] && slot_in_alloca[j_s] && slot_alloca_ty[i_s] == Ty::Int48 &&
                                            slot_alloca_ty[j_s] == Ty::Int48) {
                                            auto match_arm = [&](const Block &ab, uint32_t idx_s, uint32_t &out_dst, uint32_t &out_k) -> bool {
                                                int stores = 0, incs = 0;
                                                for (ValueId avid : ab.insts) {
                                                    const Inst &ai = f.inst(avid);
                                                    if (ai.op == Op::LoadSlot || ai.op == Op::Pop || ai.op == Op::IConst) {
                                                        continue;
                                                    }
                                                    if (ai.op == Op::LoadIndex && ai.operands.size() == 2 && f.inst(ai.operands[0]).op == Op::LoadSlot &&
                                                        f.inst(ai.operands[0]).imm_u32 == src_s && f.inst(ai.operands[1]).op == Op::LoadSlot &&
                                                        f.inst(ai.operands[1]).imm_u32 == idx_s) {
                                                        continue;
                                                    }
                                                    if (ai.op == Op::StoreIndex && ai.operands.size() == 3 && f.inst(ai.operands[0]).op == Op::LoadSlot &&
                                                        f.inst(ai.operands[1]).op == Op::LoadSlot && f.inst(ai.operands[2]).op == Op::LoadIndex) {
                                                        const Inst &rli = f.inst(ai.operands[2]);
                                                        if (f.inst(rli.operands[0]).op == Op::LoadSlot && f.inst(rli.operands[0]).imm_u32 == src_s &&
                                                            f.inst(rli.operands[1]).op == Op::LoadSlot && f.inst(rli.operands[1]).imm_u32 == idx_s) {
                                                            out_dst = f.inst(ai.operands[0]).imm_u32;
                                                            out_k = f.inst(ai.operands[1]).imm_u32;
                                                            stores++;
                                                            continue;
                                                        }
                                                    }
                                                    if (ai.op == Op::IAdd && ai.operands.size() == 2 && f.inst(ai.operands[0]).op == Op::LoadSlot &&
                                                        f.inst(ai.operands[0]).imm_u32 == idx_s && f.inst(ai.operands[1]).op == Op::IConst &&
                                                        f.inst(ai.operands[1]).imm_int == 1) {
                                                        continue;
                                                    }
                                                    if (ai.op == Op::StoreSlot && ai.imm_u32 == idx_s && ai.operands.size() == 1 &&
                                                        f.inst(ai.operands[0]).op == Op::IAdd) {
                                                        incs++;
                                                        continue;
                                                    }
                                                    return false;
                                                }
                                                return stores == 1 && incs == 1;
                                            };
                                            uint32_t d0 = UINT32_MAX, k0 = UINT32_MAX, d1 = UINT32_MAX, k1 = UINT32_MAX;
                                            if (match_arm(f.blocks[t0], i_s, d0, k0) && match_arm(f.blocks[t1], j_s, d1, k1) && d0 == d1 && k0 == k1 &&
                                                d0 != src_s && d0 < orig_slots && slot_unboxed_arr[d0] && !slot_ua_is_boxed[d0] && k0 != i_s && k0 != j_s &&
                                                k0 < orig_slots && slot_in_alloca[k0] && slot_alloca_ty[k0] == Ty::Int48) {
                                                std::string av = as_i64(cmp.operands[0]);
                                                std::string bv = as_i64(cmp.operands[1]);
                                                std::string sv = tmp("mdv");
                                                std::string iv = tmp("mdi"), jv = tmp("mdj"), iv1 = tmp("mdi1"), jv1 = tmp("mdj1");
                                                std::string ni = tmp("mdni"), nj = tmp("mdnj"), kv = tmp("mdk");
                                                line("  " + sv + " = select i1 " + cond + ", i64 " + av + ", i64 " + bv);
                                                line("  " + iv + " = load i64, ptr %slot_" + std::to_string(i_s));
                                                line("  " + jv + " = load i64, ptr %slot_" + std::to_string(j_s));
                                                line("  " + iv1 + " = add nsw i64 " + iv + ", 1");
                                                line("  " + jv1 + " = add nsw i64 " + jv + ", 1");
                                                line("  " + ni + " = select i1 " + cond + ", i64 " + iv1 + ", i64 " + iv);
                                                line("  " + nj + " = select i1 " + cond + ", i64 " + jv + ", i64 " + jv1);
                                                line("  store i64 " + ni + ", ptr %slot_" + std::to_string(i_s));
                                                line("  store i64 " + nj + ", ptr %slot_" + std::to_string(j_s));
                                                line("  " + kv + " = load i64, ptr %slot_" + std::to_string(k0));
                                                const std::string ds_id = std::to_string(d0);
                                                const bool is_i32_ua = slot_ua_is_i32[d0];
                                                std::string dp = tmp("mdp"), dln = tmp("mdl"), dinb = tmp("mdb");
                                                std::string l_f = "mdf_" + std::to_string(tmp_id_++);
                                                std::string l_s = "mds_" + std::to_string(tmp_id_++);
                                                std::string l_d = "mdd_" + std::to_string(tmp_id_++);
                                                line("  " + dp + " = load ptr, ptr %uap_" + ds_id);
                                                line("  " + dln + " = load i64, ptr %ual_" + ds_id);
                                                line("  " + dinb + " = icmp ult i64 " + kv + ", " + dln);
                                                line("  br i1 " + dinb + ", label %" + l_f + ", label %" + l_s + ", !prof !7");
                                                line(l_f + ":");
                                                std::string ep = tmp("mdep");
                                                if (is_i32_ua) {
                                                    std::string v32 = tmp("mdv32");
                                                    line("  " + v32 + " = trunc i64 " + sv + " to i32");
                                                    line("  " + ep + " = getelementptr inbounds i32, ptr " + dp + ", i64 " + kv);
                                                    line("  store i32 " + v32 + ", ptr " + ep);
                                                } else {
                                                    line("  " + ep + " = getelementptr inbounds i64, ptr " + dp + ", i64 " + kv);
                                                    line("  store i64 " + sv + ", ptr " + ep);
                                                }
                                                line("  br label %" + l_d);
                                                line(l_s + ":");
                                                std::string cap = tmp("mdc"), sr = tmp("mdsr"), np = tmp("mdnp"), nl = tmp("mdnl"), nc = tmp("mdnc");
                                                line("  " + cap + " = load i64, ptr %uac_" + ds_id);
                                                if (is_i32_ua) {
                                                    std::string v32 = tmp("mdv32");
                                                    line("  " + v32 + " = trunc i64 " + sv + " to i32");
                                                    line(
                                                        "  " + sr + " = call { ptr, i64, i64 } @aot_ua_store_slow32(ptr " + dp + ", ptr %uas_" + ds_id +
                                                        ", i64 " + dln + ", i64 " + cap + ", i64 " + kv + ", i32 " + v32 + ") #0"
                                                    );
                                                } else {
                                                    line(
                                                        "  " + sr + " = call { ptr, i64, i64 } @aot_ua_store_slow(ptr " + dp + ", ptr %uas_" + ds_id +
                                                        ", i64 " + dln + ", i64 " + cap + ", i64 " + kv + ", i64 " + sv + ", i64 -9223372036854775808) #0"
                                                    );
                                                }
                                                line("  " + np + " = extractvalue { ptr, i64, i64 } " + sr + ", 0");
                                                line("  " + nl + " = extractvalue { ptr, i64, i64 } " + sr + ", 1");
                                                line("  " + nc + " = extractvalue { ptr, i64, i64 } " + sr + ", 2");
                                                line("  store ptr " + np + ", ptr %uap_" + ds_id);
                                                line("  store i64 " + nl + ", ptr %ual_" + ds_id);
                                                line("  store i64 " + nc + ", ptr %uac_" + ds_id);
                                                line("  br label %" + l_d);
                                                line(l_d + ":");
                                                line("  br label %b" + std::to_string(tm0.target0));
                                                skip_blocks.insert(t0);
                                                skip_blocks.insert(t1);
                                                break;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        line("  br i1 " + cond + ", label %b" + std::to_string(term.target0) + ", label %b" + std::to_string(term.target1));
                    } else {
                        std::string lt = "bt_" + std::to_string(tmp_id_++);
                        std::string lf = "bf_" + std::to_string(tmp_id_++);
                        line("  br i1 " + cond + ", label %" + lt + ", label %" + lf);
                        line(lt + ":");
                        emit_phi_stores(b.id, term.target0);
                        if (t_back) {
                            emit_backedge_poll();
                        }
                        line("  br label %" + std::string(t_unroll ? "latch_b" : "b") + std::to_string(term.target0));
                        line(lf + ":");
                        emit_phi_stores(b.id, term.target1);
                        if (f_back) {
                            emit_backedge_poll();
                        }
                        line("  br label %" + std::string(f_unroll ? "latch_b" : "b") + std::to_string(term.target1));
                    }
                    break;
                }
                case Op::SelfTailCall: {
                    // evaluate new arguments before overwriting parameter slots
                    std::vector<std::string> new_args;
                    new_args.reserve(term.operands.size());
                    for (ValueId arg : term.operands) {
                        new_args.push_back(as_boxed(arg));
                    }
                    for (size_t i = 0; i < new_args.size(); ++i) {
                        if (i < num_slots && slot_wt_alloca[i]) {
                            line("  store i64 " + new_args[i] + ", ptr %slot_" + std::to_string(i));
                        }
                        std::string p = tmp("tcp");
                        line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(i) + ")");
                        line("  store i64 " + new_args[i] + ", ptr " + p);
                    }
                    const uint64_t fill_bits = nb.none_tag;
                    for (uint32_t s = static_cast<uint32_t>(new_args.size()); s < num_slots; ++s) {
                        if (!slot_in_alloca[s]) {
                            if (slot_wt_alloca[s]) {
                                line("  store i64 " + std::to_string(fill_bits) + ", ptr %slot_" + std::to_string(s));
                            }
                            std::string p = tmp("tcp");
                            line("  " + p + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb_idx, i64 " + std::to_string(s) + ")");
                            line("  store i64 " + std::to_string(fill_bits) + ", ptr " + p);
                        }
                    }
                    line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 " + std::to_string(num_slots) + ")");
                    emit_backedge_poll();
                    line("  br label %b" + std::to_string(term.target0));
                    break;
                }
                case Op::Throw:
                    emit_stack_helper("jit_throw", term.operands, "", false, Ty::Unknown);
                    emit_ua_cleanup();
                    if (!is_fast_call) {
                        line("  ret void");
                    } else {
                        line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 0)");
                        line("  ret i64 0");
                    }
                    break;
                case Op::Return: {
                    std::string ret_v = term.operands.empty() ? std::to_string(nb.none_tag) : as_boxed(term.operands[0]);
                    emit_ua_cleanup();
                    if (!is_fast_call) {
                        line("  call void @vm_inline_return(ptr %vm, i64 " + ret_v + ")");
                        line("  ret void");
                    } else if (fast_no_stack || lazy_1slot_gc) {
                        line("  ret i64 " + ret_v);
                    } else {
                        line("  call ptr @vm_reset_stack_end(ptr %vm, i64 %sb_idx, i64 0)");
                        line("  ret i64 " + ret_v);
                    }
                    break;
                }
                default:
                    return false;
            }
        }

        line("}\n");
        return true;
    }; // end emit_variant

    const bool has_fast = fast_call_funcs.count(chunk_idx) > 0;
    const bool raw_i48 = has_fast && int48_param_fast_funcs.count(chunk_idx) > 0 && fast_ir_override && fast_slot_types_override;

    if (has_fast && !raw_i48) {
        // emit the fast entry and small VM and C ABI thunks
        if (!emit_variant(f_main, slot_types_main, true, false)) {
            return false;
        }
        const bool prevent_inline = f_main.insts.size() > 32;
        const std::string call_attr = prevent_inline ? " noinline" : "";
        defined_fn_funcs_.insert(chunk_idx);
        line("define void @" + symbol + "(ptr nonnull noundef %vm) optsize {");
        line("  %ffp = getelementptr i8, ptr %vm, i64 " + std::to_string(FramesFinishOff));
        line("  %ff = load ptr, ptr %ffp");
        line("  %topf = getelementptr i8, ptr %ff, i64 " + std::to_string(-FrameSize));
        line("  %sbp = getelementptr i8, ptr %topf, i64 " + std::to_string(SlotBaseOff));
        line("  %sb = load i64, ptr %sbp");
        std::string fargs;
        for (uint32_t pi = 0; pi < f_main.num_params; ++pi) {
            std::string pp = "%pp" + std::to_string(pi);
            std::string pv = "%pv" + std::to_string(pi);
            line("  " + pp + " = call ptr @vm_slot_ptr(ptr %vm, i64 %sb, i64 " + std::to_string(pi) + ")");
            line("  " + pv + " = load i64, ptr " + pp);
            fargs += ", i64 " + pv;
        }
        line("  %r = call fastcc i64 @nari_aot_fast_" + std::to_string(chunk_idx) + "(ptr %vm" + fargs + ")" + call_attr);
        line("  %bp = getelementptr i8, ptr %vm, i64 " + std::to_string(VMJitBailOff));
        line("  %bv = load i8, ptr %bp");
        line("  %bc = icmp ne i8 %bv, 0");
        line("  br i1 %bc, label %bail, label %ok, !prof !8");
        line("ok:");
        line("  call void @vm_inline_return(ptr %vm, i64 %r)");
        line("  ret void");
        line("bail:");
        line("  ret void");
        line("}\n");

        if (f_main.num_params <= 3) {
            std::string args;
            for (uint32_t pi = 0; pi < f_main.num_params; ++pi) {
                args += ", i64 %a" + std::to_string(pi);
            }
            const char *cvis = sharded_ ? "hidden" : "internal";
            line(
                std::string("define ") + cvis + " i64 @nari_aot_cfast_" + std::to_string(chunk_idx) + "(ptr nonnull noundef %vm, i64 %a0, i64 %a1, i64 %a2) {"
            );
            line(
                "  %r = tail call fastcc i64 @nari_aot_fast_" + std::to_string(chunk_idx) + "(ptr %vm" + args + ")" +
                (f_main.insts.size() <= 96 ? " alwaysinline" : call_attr)
            );
            line("  ret i64 %r");
            line("}\n");
        }
        return true;
    }

    if (!emit_variant(f_main, slot_types_main, false, false)) {
        return false;
    }
    if (has_fast) {
        if (!emit_variant(*fast_ir_override, *fast_slot_types_override, true, true)) {
            return false;
        }
    }
    return true;
}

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

    const bool need_value_hooks = features.needs_value_format || !used_enums.empty();
    const bool need_entry_error_hook = !used_enums.empty();
    std::string hooks_sym = "null";
    if (need_value_hooks || features.needs_print_format || need_entry_error_hook) {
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
        line("%struct.AotRuntimeHooks = type { ptr, ptr, ptr, ptr }");
        line("@nari_aot_runtime_hooks = private unnamed_addr constant %struct.AotRuntimeHooks {");
        line(std::string("  ptr ") + (need_value_hooks ? "@nari_aot_format_value_impl" : "null") + ",");
        line(std::string("  ptr ") + (need_value_hooks ? "@nari_aot_print_value_impl" : "null") + ",");
        line(std::string("  ptr ") + (features.needs_print_format ? "@nari_aot_print_format_impl" : "null") + ",");
        line(std::string("  ptr ") + (need_entry_error_hook ? "@nari_aot_report_entry_error_impl" : "null"));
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

    auto emit_run_hook = [&](const char *symbol, const char *fn_name, bool skip_noop) {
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
                    return;
                }
            }
            line(std::string("define i64 @") + symbol + "(ptr %vm) {");
            line("  %r = call i64 @aot_call_user_slow(ptr %vm, i32 " + std::to_string(i) + ", i32 0, i64 0, i64 0, i64 0, i64 0, i64 0, i64 0)");
            line("  ret i64 %r");
            line("}");
            return;
        }
    };
    emit_run_hook("nari_aot_run_start", "start", false);
    emit_run_hook("nari_aot_run_stdlib_init", "__stdlib_init__", true);
}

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
