#ifndef DISABLE_JIT

#include "aot/llvm/emitter/internal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>

using namespace nari::bytecode;
using namespace nari::jit;
using namespace nari::jit::abi;
using namespace nari::jit::ir;

namespace nari {
namespace aot {
namespace detail {

const char *llvm_ty_for(Ty t) {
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

bool aot_type_check_is_simple(const std::string &tn) {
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

bool is_unboxed_ty(Ty t) {
    return t == Ty::Int48 || t == Ty::Float || t == Ty::Bool;
}

std::string fmt_double_hex(double d) {
    // use exact 64-bit IEEE-754 hex float constants
    uint64_t bits = 0;
    std::memcpy(&bits, &d, sizeof(bits));
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%016llX", static_cast<unsigned long long>(bits));
    return std::string(buf);
}

PreparedDelegateInfo find_prepared_delegates(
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

GcRootInfo assign_gc_roots(const Func &f, uint32_t orig_slots) {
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

LocalSlotAllocas classify_local_slots(const Func &f, const std::vector<Ty> &slot_types, uint32_t orig_slots, uint32_t num_slots, bool raw_int48_params) {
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

std::vector<bool> find_skippable_load_globals(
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

} // namespace detail
} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
