// IR analysis + optimization passes
#ifndef DISABLE_JIT
#include "ir_opt.h"
#include "ir_build.h"
#include "ir_opt_internal.h"

#include "bytecode.h"
#include "int_overflow.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace nari {
namespace jit {
namespace ir {

// Decides, per alias-free proven int-array slot, the OUTERMOST natural loop
// across which the slot's backing pointer is invariant and that has a
// dedicated preheader.
ArrayHeaderHoist plan_array_header_hoist(const Func &f, const IntArraySlots &int_arr_slots, const IntArraySlots &guarded_slots) {
    ArrayHeaderHoist plan;
    if (int_arr_slots.empty() && guarded_slots.empty()) {
        return plan;
    }
    const size_t NB = f.blocks.size();
    if (NB == 0 || f.entry < 0 || static_cast<size_t>(f.entry) >= NB) {
        return plan;
    }

    auto unwrap_dup = [&](ValueId v) -> ValueId {
        for (int depth = 0; depth < 8 && v >= 0 && static_cast<size_t>(v) < f.insts.size(); depth++) {
            const Inst &in = f.inst(v);
            if (in.op != Op::Dup || in.operands.size() != 1) {
                break;
            }
            v = in.operands[0];
        }
        return v;
    };

    // drop any proven slot that is copied to another slot.
    // analyze_int_array_slots treats `t = s` (StoreSlot @t = LoadSlot @s) and CopySlot(src=s) as benign for s
    std::unordered_set<uint32_t> aliased;
    for (const Block &b : f.blocks) {
        for (ValueId v : b.insts) {
            const Inst &in = f.inst(v);
            if (in.op == Op::StoreSlot && !in.operands.empty()) {
                const Inst &rhs = f.inst(unwrap_dup(in.operands[0]));
                if (rhs.op == Op::LoadSlot && rhs.imm_u32 != in.imm_u32) {
                    aliased.insert(rhs.imm_u32);
                }
            } else if (in.op == Op::CopySlot) {
                uint32_t src = static_cast<uint32_t>(in.imm_int);
                if (src != in.imm_u32) {
                    aliased.insert(src);
                }
            }
        }
    }
    std::unordered_set<uint32_t> safe_slots;
    for (uint32_t s : int_arr_slots) {
        if (!aliased.count(s)) {
            safe_slots.insert(s);
        }
    }
    for (uint32_t s : guarded_slots) {
        if (!aliased.count(s)) {
            safe_slots.insert(s);
        }
    }
    if (safe_slots.empty()) {
        return plan;
    }

    // reverse-postorder over reachable blocks
    std::vector<int> rpo_num(NB, -1);
    std::vector<BlockId> order;
    {
        std::vector<char> seen(NB, 0);
        std::vector<std::pair<BlockId, size_t>> stk;
        stk.push_back({f.entry, 0});
        seen[f.entry] = 1;
        while (!stk.empty()) {
            BlockId b = stk.back().first;
            size_t &i = stk.back().second;
            const Block &B = f.blocks[b];
            if (i < B.succs.size()) {
                BlockId s = B.succs[i++];
                if (s >= 0 && static_cast<size_t>(s) < NB && !seen[s]) {
                    seen[s] = 1;
                    stk.push_back({s, 0});
                }
            } else {
                order.push_back(b);
                stk.pop_back();
            }
        }
    }
    std::vector<BlockId> rpo(order.rbegin(), order.rend());
    for (size_t i = 0; i < rpo.size(); i++) {
        rpo_num[rpo[i]] = static_cast<int>(i);
    }

    // dominator tree (Cooper-Harvey-Kennedy)
    std::vector<BlockId> idom(NB, InvalidBlock);
    idom[f.entry] = f.entry;
    auto intersect = [&](BlockId a, BlockId b) -> BlockId {
        while (a != b) {
            while (rpo_num[a] > rpo_num[b]) {
                a = idom[a];
            }
            while (rpo_num[b] > rpo_num[a]) {
                b = idom[b];
            }
        }
        return a;
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (BlockId b : rpo) {
            if (b == f.entry) {
                continue;
            }
            BlockId newidom = InvalidBlock;
            for (BlockId p : f.blocks[b].preds) {
                if (p < 0 || static_cast<size_t>(p) >= NB || rpo_num[p] < 0) {
                    continue;
                }
                if (idom[p] == InvalidBlock) {
                    continue;
                }
                newidom = (newidom == InvalidBlock) ? p : intersect(p, newidom);
            }
            if (newidom != InvalidBlock && idom[b] != newidom) {
                idom[b] = newidom;
                changed = true;
            }
        }
    }
    auto dominates = [&](BlockId a, BlockId b) -> bool {
        if (a == b) {
            return true;
        }
        for (BlockId x = b; x != InvalidBlock && x != f.entry; x = idom[x]) {
            if (idom[x] == x) {
                break;
            }
            if (idom[x] == a) {
                return true;
            }
        }
        return a == f.entry;
    };

    // natural loops: header h + body set (back edge n->h where h dom n)
    // Multiple back edges to the same header union into one loop.
    std::unordered_map<BlockId, std::vector<char>> loop_body; // header -> body mask
    for (BlockId n : rpo) {
        for (BlockId h : f.blocks[n].succs) {
            if (h < 0 || static_cast<size_t>(h) >= NB || rpo_num[h] < 0) {
                continue;
            }
            if (!dominates(h, n)) {
                continue; // not a back edge
            }
            auto &body = loop_body[h];
            if (body.empty()) {
                body.assign(NB, 0);
            }
            body[h] = 1;
            if (!body[n]) {
                body[n] = 1;
                std::vector<BlockId> work{n};
                while (!work.empty()) {
                    BlockId x = work.back();
                    work.pop_back();
                    for (BlockId p : f.blocks[x].preds) {
                        if (p < 0 || static_cast<size_t>(p) >= NB) {
                            continue;
                        }
                        if (!body[p]) {
                            body[p] = 1;
                            work.push_back(p);
                        }
                    }
                }
            }
        }
    }
    if (loop_body.empty()) {
        return plan;
    }

    // within a block, does an instruction resize/rebind slot s?
    //   StoreSlot @s                (rebind: the slot may point elsewhere)
    //   StoreIndex(obj=LoadSlot@s)  (OOB miss escapes to jit_set_index -> resize)
    //   CallMethod(recv=LoadSlot@s) (push -> resize, any method)
    auto block_resizes = [&](const Block &b, uint32_t s) -> bool {
        for (ValueId v : b.insts) {
            const Inst &in = f.inst(v);
            if (in.op == Op::StoreSlot && in.imm_u32 == s) {
                return true;
            };

            if (in.op == Op::CopySlot && in.imm_u32 == s) {
                return true;
            };

            if ((in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot) && in.imm_u32 == s) {
                return true;
            }
            if (in.op == Op::CallMethod && !in.operands.empty()) {
                const Inst &recv = f.inst(unwrap_dup(in.operands[0]));
                if (recv.op == Op::LoadSlot && recv.imm_u32 == s) {
                    return true;
                }
            }
        }
        return false;
    };

    // Does block b read slot s via LoadIndex(obj=LoadSlot@s)?
    auto block_reads_index = [&](const Block &b, uint32_t s) -> bool {
        for (ValueId v : b.insts) {
            const Inst &in = f.inst(v);
            if (in.op == Op::LoadIndex && !in.operands.empty()) {
                const Inst &obj = f.inst(unwrap_dup(in.operands[0]));
                if (obj.op == Op::LoadSlot && obj.imm_u32 == s) {
                    return true;
                }
            }
        }
        return false;
    };

    auto block_has_call = [&](const Block &b) -> bool {
        for (ValueId v : b.insts) {
            const Inst &in = f.inst(v);
            if (in.op == Op::Call || in.op == Op::CallMethod || in.op == Op::CallSpread || in.op == Op::NewInstance) {
                return true;
            }
        }
        return false;
    };

    // For each safe slot, pick the OUTERMOST loop (largest body) that both contains
    // at least one qualifying LoadIndex of slot, is resize/rebind-free for slot in
    // every body block, and has a unique loop-external predecessor of its
    // header (the preheader) which is itself resize/rebind-free for slot.
    for (uint32_t slot : safe_slots) {
        const bool is_guarded = int_arr_slots.count(slot) == 0;
        BlockId best_hdr = InvalidBlock;
        BlockId best_pre = InvalidBlock;
        long best_size = -1;
        for (auto &kv : loop_body) {
            BlockId h = kv.first;
            const std::vector<char> &body = kv.second;
            bool reads = false;
            long bsize = 0;
            bool resizes = false;
            for (BlockId bb = 0; bb < static_cast<BlockId>(NB); bb++) {
                if (!body[bb]) {
                    continue;
                }
                bsize++;
                if (block_resizes(f.blocks[bb], slot) || (is_guarded && block_has_call(f.blocks[bb]))) {
                    resizes = true;
                    break;
                }
                if (!reads && block_reads_index(f.blocks[bb], slot)) {
                    reads = true;
                }
            }
            if (resizes || !reads) {
                continue;
            }
            BlockId pre = InvalidBlock;
            bool unique_pre = true;

            for (BlockId p : f.blocks[h].preds) {
                if (p < 0 || static_cast<size_t>(p) >= NB) {
                    continue;
                }
                if (body[p]) {
                    continue; // back edge, inside loop
                }
                if (pre == InvalidBlock) {
                    pre = p;
                } else {
                    unique_pre = false;
                    break;
                }
            }

            if (!unique_pre || pre == InvalidBlock) {
                continue;
            }
            if (is_guarded) {
                if (f.blocks[pre].terminator == InvalidValue || f.inst(f.blocks[pre].terminator).op != Op::Jump ||
                    f.inst(f.blocks[pre].terminator).target0 != h) {
                    continue;
                }
            } else if (block_resizes(f.blocks[pre], slot)) {
                continue;
            }

            if (bsize > best_size) {
                best_size = bsize;
                best_hdr = h;
                best_pre = pre;
            }
        }
        if (best_hdr == InvalidBlock) {
            continue;
        }
        plan.materialize[best_pre].push_back(slot);
        const std::vector<char> &body = loop_body[best_hdr];
        for (BlockId bb = 0; bb < static_cast<BlockId>(NB); bb++) {
            if (body[bb]) {
                plan.valid[bb].insert(slot);
            }
        }
        plan.slots.insert(slot);
    }
    return plan;
}

static bool run_opt_loop(Func &f, int max_iters, bool full_block_opts) {
    bool any = false;
    for (int iter = 0; iter < max_iters; iter++) {
        bool changed = false;
        for (Block &b : f.blocks) {
            if (full_block_opts) {
                changed |= propagate_slot_consts(f, b);
                changed |= local_value_numbering(f, b);
            }
            changed |= simplify_block(f, b);
            if (full_block_opts) {
                changed |= eliminate_slot_round_trips(f, b);
                changed |= fuse_slot_stores(f, b);
            }
        }
        changed |= eliminate_dead_stores(f);
        bool preds_changed = false;
        for (Block &b : f.blocks) {
            preds_changed |= fold_branch(f, b);
        }
        if (preds_changed) {
            rebuild_preds(f);
            changed = true;
        }
        if (thread_jumps(f)) {
            rebuild_preds(f);
            changed = true;
        }
        if (merge_blocks(f)) {
            changed = true;
        }
        if (remove_unreachable_blocks(f)) {
            changed = true;
        }
        any |= changed;
        if (!changed) {
            break;
        }
    }
    return any;
}

bool cleanup_branches(Func &f) {
    return run_opt_loop(f, 8, false);
}

bool optimize(Func &f) {
    bool any = thread_phi_branches(f);
    // Iterate to a fixpoint: each pass can expose work for the others
    //      (const-prop -> const-fold -> branch-fold -> jump-thread -> more dead/foldable code)
    any |= run_opt_loop(f, 16, true);
    return any;
}

// Map a Constant pool entry to an IR type
// STRING/FUNCTION -> Ty::Heap (boxed references, LoadGlobal lowering already produces a Value)
// NONE -> Ty::None
// INT -> Int48 (range-checked by the bytecode emitter for OP_LOAD_CONST)
// FLOAT -> Ty::Float
static Ty const_pool_type(const nari::bytecode::Constant &c) {
    using nari::bytecode::Constant;
    switch (c.type) {
        case Constant::Type::INT:
            return Ty::Int48;
        case Constant::Type::FLOAT:
            return Ty::Float;
        case Constant::Type::NONE:
            return Ty::None;
        case Constant::Type::STRING:
        case Constant::Type::FUNCTION:
            return Ty::Heap;
    }
    return Ty::Unknown;
}

// tracks a running "top-of-stack type" over a function's bytecode and records it at each OP_STORE_GLOBAL / OP_STORE_VAR
// handles `let X = <literal>`
struct GlobalStoreInfo {
    Ty value_ty = Ty::Bottom;
    bool poisoned = false; // multiple stores or unrecognized initializer
    uint32_t count = 0;
};

GlobalTypeMap analyze_const_globals(const nari::bytecode::Chunk &chunk) {
    using namespace nari::bytecode;
    GlobalTypeMap out;
    std::unordered_map<uint32_t, GlobalStoreInfo> infos;

    // Bytecode shorts are big-endian
    auto u16_at = [&](const ByteArray &code, size_t pc) -> uint16_t { return uint16_t((uint16_t(code[pc]) << 8) | uint16_t(code[pc + 1])); };

    for (const FunctionMeta &fn : chunk.functions) {
        const ByteArray &code = fn.code;
        // tos: type of value currently on top of abstract stack (Bottom = unknown / nothing tracked).
        Ty tos = Ty::Bottom;
        // local_ty[slot] = type if known, Bottom otherwise. Limited to function's locals.
        std::vector<Ty> local_ty(fn.var_names.size(), Ty::Bottom);

        auto clear_all = [&]() {
            tos = Ty::Bottom;
            std::fill(local_ty.begin(), local_ty.end(), Ty::Bottom);
        };

        size_t pc = 0;
        while (pc < code.size()) {
            OpCode op = OpCode(code[pc]);
            size_t op_pc = pc;
            size_t instruction_size = decoded_instruction_size(code, pc);
            if (instruction_size == 0) {
                clear_all();
                break;
            }
            if (op == OpCode::OP_MAKE_CLOSURE) {
                // MAKE_CLOSURE pushes a function value; treat as unknown tos.
                tos = Ty::Unknown;
            }
            switch (op) {
                case OpCode::OP_LOAD_CONST: {
                    uint16_t idx = u16_at(code, pc + 1);
                    if (idx < fn.constants.size()) {
                        tos = const_pool_type(fn.constants[idx]);
                    } else {
                        tos = Ty::Unknown;
                    }
                    break;
                }
                case OpCode::OP_LOAD_NONE:
                    tos = Ty::None;
                    break;
                case OpCode::OP_LOAD_TRUE:
                case OpCode::OP_LOAD_FALSE:
                    tos = Ty::Bool;
                    break;
                case OpCode::OP_LOAD_ZERO:
                case OpCode::OP_LOAD_ONE:
                    tos = Ty::Int48;
                    break;
                case OpCode::OP_LOAD_VAR: {
                    uint16_t slot = u16_at(code, pc + 1);
                    tos = (slot < local_ty.size()) ? local_ty[slot] : Ty::Bottom;
                    if (tos == Ty::Bottom) {
                        tos = Ty::Unknown;
                    }
                    break;
                }
                case OpCode::OP_STORE_VAR: {
                    uint16_t slot = u16_at(code, pc + 1);
                    // Record (peek without consuming)
                    if (slot < local_ty.size()) {
                        // subsequent store to same slot with a different type invalidates record
                        Ty new_ty = (tos == Ty::Bottom) ? Ty::Unknown : tos;
                        if (local_ty[slot] == Ty::Bottom) {
                            local_ty[slot] = new_ty;
                        } else if (local_ty[slot] != new_ty) {
                            local_ty[slot] = Ty::Unknown;
                        }
                    }
                    break;
                }
                case OpCode::OP_STORE_GLOBAL: {
                    uint16_t name = u16_at(code, pc + 1);
                    GlobalStoreInfo &gi = infos[name];
                    gi.count++;
                    if (gi.count > 1) {
                        gi.poisoned = true;
                    } else {
                        Ty t = (tos == Ty::Bottom) ? Ty::Unknown : tos;
                        if (t == Ty::Unknown) {
                            gi.poisoned = true;
                        } else {
                            gi.value_ty = t;
                        }
                    }
                    break;
                }
                case OpCode::OP_POP:
                    tos = Ty::Bottom;
                    break;
                case OpCode::OP_DUP:
                    // tos unchanged on top.
                    break;
                // Anything that branches, calls, returns, or otherwise hides dataflow, clear all tracked state.
                case OpCode::OP_JUMP:
                case OpCode::OP_JUMP_IF_FALSE:
                case OpCode::OP_JUMP_IF_TRUE:
                case OpCode::OP_JUMP_IF_NONE:
                case OpCode::OP_CALL:
                case OpCode::OP_SELF_TAIL_CALL:
                case OpCode::OP_RETURN:
                case OpCode::OP_THROW:
                case OpCode::OP_SETUP_TRY:
                case OpCode::OP_POP_TRY:
                case OpCode::OP_BEGIN_CATCH:
                case OpCode::OP_BEGIN_FINALLY:
                    clear_all();
                    break;
                default:
                    // Unmodeled op: clear tos but keep local map (most ops
                    // don't store to locals). For safety on STORE_CAPTURE,
                    // SET_INDEX, etc., we just lose tos.
                    tos = Ty::Bottom;
                    break;
            }
            pc = op_pc + instruction_size;
        }
    }

    for (const auto &kv : infos) {
        const GlobalStoreInfo &gi = kv.second;
        if (!gi.poisoned && gi.count == 1 && gi.value_ty != Ty::Bottom && gi.value_ty != Ty::Unknown) {
            out[kv.first] = gi.value_ty;
        }
    }

    return out;
}

GlobalIntMap analyze_const_int_globals(const nari::bytecode::Chunk &chunk, const GlobalTypeMap &types) {
    using namespace nari::bytecode;
    GlobalIntMap out;
    for (const FunctionMeta &fn : chunk.functions) {
        const ByteArray &code = fn.code;
        std::vector<std::optional<int64_t>> locals(fn.var_names.size());
        std::optional<int64_t> top;
        for (size_t pc = 0; pc < code.size();) {
            const size_t size = decoded_instruction_size(code, pc);
            if (size == 0) {
                break;
            }
            const OpCode op = OpCode(code[pc]);
            const uint32_t operand = pc + 2 < code.size() ? (uint32_t(code[pc + 1]) << 8) | code[pc + 2] : UINT32_MAX;
            if (op == OpCode::OP_LOAD_CONST) {
                top = operand < fn.constants.size() && fn.constants[operand].type == Constant::Type::INT ? std::optional<int64_t>(fn.constants[operand].as_int)
                                                                                                         : std::nullopt;
            } else if (op == OpCode::OP_LOAD_ZERO || op == OpCode::OP_LOAD_ONE) {
                top = op == OpCode::OP_LOAD_ONE ? 1 : 0;
            } else if (op == OpCode::OP_LOAD_VAR) {
                top = operand < locals.size() ? locals[operand] : std::nullopt;
            } else if (op == OpCode::OP_STORE_VAR) {
                if (operand < locals.size()) {
                    locals[operand] = top;
                }
            } else if (op == OpCode::OP_STORE_GLOBAL) {
                auto type = types.find(operand);
                if (top && type != types.end() && type->second == Ty::Int48) {
                    out[operand] = *top;
                }
            } else if (op == OpCode::OP_DUP) {
                // The top value is unchanged.
            } else if (op == OpCode::OP_JUMP || op == OpCode::OP_JUMP_IF_FALSE || op == OpCode::OP_JUMP_IF_TRUE || op == OpCode::OP_JUMP_IF_NONE ||
                       op == OpCode::OP_CALL || op == OpCode::OP_RETURN || op == OpCode::OP_SELF_TAIL_CALL || op == OpCode::OP_THROW) {
                top.reset();
                std::fill(locals.begin(), locals.end(), std::nullopt);
            } else {
                top.reset();
            }
            pc += size;
        }
    }
    return out;
}

// Identify slots whose runtime value is always an int-only array.
// roughly, every definition must be a MakeArray of int initializers (or empty) or a self
// round-trip, and every mutation (push / SetIndex) must store an int.
//
// Any other use escapes the contents and disqualifies the slot.
IntArraySlots int_array_candidates(const Func &f) {
    IntArraySlots out;
    if (f.num_slots == 0) {
        return out;
    }

    // Candidate set = slots written by at least one int-initialized MakeArray
    // and never written by anything else or a self round-trip (params excluded).
    // Every disqualification is unconditional
    std::vector<bool> candidate(f.num_slots, false);
    std::vector<bool> disqualified(f.num_slots, false);
    for (uint32_t s = 0; s < f.num_params && s < f.num_slots; s++) {
        disqualified[s] = true;
    }
    for (uint32_t s = 0; s < f.captured_local_slots.size() && s < f.num_slots; s++) {
        if (f.captured_local_slots[s]) {
            disqualified[s] = true;
        }
    }

    auto is_int_ty = [](Ty t) { return t == Ty::Int48; };

    // Collect StoreSlot definitions for each slot
    for (const Block &b : f.blocks) {
        for (ValueId v : b.insts) {
            const Inst &in = f.inst(v);
            if (in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot || in.op == Op::CopySlot ||
                in.op == Op::StrAppendSlot) {
                if (in.imm_u32 < f.num_slots) {
                    disqualified[in.imm_u32] = true;
                }
                continue;
            }
            if (in.op != Op::StoreSlot) {
                continue;
            }
            uint32_t s = in.imm_u32;
            if (s >= f.num_slots || disqualified[s]) {
                continue;
            }
            const Inst &val = f.inst(in.operands[0]);
            if (val.op == Op::MakeArray) {
                // Every initializer must be Int48-typed (or the array is empty).
                bool ok = true;
                for (ValueId iv : val.operands) {
                    if (!is_int_ty(f.inst(iv).type)) {
                        ok = false;
                        break;
                    }
                }
                if (ok) {
                    candidate[s] = true;
                    continue;
                }
                disqualified[s] = true;
            } else if (val.op == Op::LoadSlot && val.imm_u32 == s) {
                // self round-trip (`grid = grid` no-op); ignore
                continue;
            } else if (val.op == Op::LoadSlot && val.imm_u32 < f.num_slots) {
                // cross-slot rebind: only allow if the source is also a
                // candidate int-array slot. We can't decide that here in a
                // single pass, disqualify just in case
                // but i'll revisit this later when multipass happens.
                disqualified[s] = true;
            } else {
                // Any other RHS (Call result, LoadGlobal, LoadIndex, etc.) could be a non-int array.
                disqualified[s] = true;
            }
        }
    }

    for (uint32_t s = 0; s < f.num_slots; s++) {
        if (candidate[s] && !disqualified[s]) {
            out.insert(s);
        }
    }
    return out;
}

IntArraySlots analyze_int_array_slots(const Func &f, uint32_t push_method_name_idx, uint32_t length_method_name_idx) {
    IntArraySlots out;
    if (f.num_slots == 0) {
        return out;
    }

    // whitelist `arr.length()` as a non-escaping pure read on an int-array candidate.
    const bool length_ok = length_method_name_idx != UINT32_MAX;

    // candidate set = slots that COULD hold an int-array based on their definitions alone
    IntArraySlots cand_set = int_array_candidates(f);
    std::vector<bool> candidate(f.num_slots, false);
    std::vector<bool> disqualified(f.num_slots, false);
    for (uint32_t s : cand_set) {
        candidate[s] = true;
    }
    for (uint32_t s = 0; s < f.num_slots; s++) {
        if (!candidate[s]) {
            disqualified[s] = true;
        }
    }

    auto is_int_ty = [](Ty t) { return t == Ty::Int48; };

    // walk every Inst's operands.
    // For each operand that is a LoadSlot of a candidate slot, decide whether the parent instruction is allowed.
    auto is_loadslot_of_candidate = [&](ValueId op, uint32_t *out_slot) -> bool {
        if (op == InvalidValue) {
            return false;
        }
        for (int depth = 0; depth < 8; depth++) {
            const Inst &dup = f.inst(op);
            if (dup.op != Op::Dup || dup.operands.size() != 1) {
                break;
            }
            op = dup.operands[0];
            if (op == InvalidValue) {
                return false;
            }
        }
        const Inst &src = f.inst(op);
        if (src.op != Op::LoadSlot) {
            return false;
        }
        if (src.imm_u32 >= f.num_slots) {
            return false;
        }
        if (!candidate[src.imm_u32] || disqualified[src.imm_u32]) {
            return false;
        }
        *out_slot = src.imm_u32;
        return true;
    };

    for (const Block &b : f.blocks) {
        for (ValueId v : b.insts) {
            const Inst &in = f.inst(v);
            // Examine each operand position by the parent's op.
            switch (in.op) {
                case Op::Pop:
                case Op::Dup:
                case Op::CheckType:
                    // pure stack and type check ops do not escape or mutate the array
                    break;
                case Op::StoreSlot: {
                    // Already classified above. Re-validate: the RHS is the
                    // only operand; if it was a LoadSlot of a candidate, that
                    // candidate is being read - the read alone doesn't escape.
                    // We treat StoreSlot reading a candidate as benign.
                    break;
                }
                case Op::LoadIndex: {
                    // operand[0] = obj, operand[1] = idx. Reading is benign.
                    break;
                }
                case Op::StoreIndex: {
                    // operand[0]=obj, operand[1]=idx, operand[2]=val. If obj
                    // is candidate, the value stored must be Int48.
                    uint32_t s = 0;
                    if (is_loadslot_of_candidate(in.operands[0], &s)) {
                        const Inst &val = f.inst(in.operands[2]);
                        if (!is_int_ty(val.type)) {
                            disqualified[s] = true;
                        }
                    }
                    // operand[2] could itself be a LoadSlot of a candidate; if
                    // so it's just a read - benign.
                    break;
                }
                case Op::CallMethod: {
                    // operand[0] = receiver; rest = args. If receiver is a
                    // candidate, only two method calls keep it int-array-pure:
                    //   push(<Int48>)  (argc==1) - in-place int append,
                    //   length()       (argc==0) - pure read of the element count
                    //
                    // any other method conservatively escapes the receiver.
                    if (in.operands.empty()) {
                        break;
                    }
                    uint32_t s = 0;
                    bool recv_is_cand = is_loadslot_of_candidate(in.operands[0], &s);
                    if (recv_is_cand) {
                        bool is_push = in.imm_u32 == push_method_name_idx && in.imm_int == 1 && in.operands.size() == 2;
                        bool is_length = length_ok && in.imm_u32 == length_method_name_idx && in.imm_int == 0 && in.operands.size() == 1;
                        if (is_push) {
                            const Inst &arg = f.inst(in.operands[1]);
                            if (!is_int_ty(arg.type)) {
                                disqualified[s] = true;
                            }
                        } else if (is_length) {
                            // pure read: benign, keep the slot a candidate.
                        } else {
                            disqualified[s] = true;
                        }
                    }
                    // Any non-receiver argument that's a candidate -> escape.
                    for (size_t i = 1; i < in.operands.size(); i++) {
                        uint32_t s2 = 0;
                        if (is_loadslot_of_candidate(in.operands[i], &s2)) {
                            disqualified[s2] = true;
                        }
                    }
                    break;
                }
                case Op::Call:
                case Op::CallSpread:
                case Op::StoreGlobal:
                case Op::StoreCapture:
                case Op::StoreProperty:
                case Op::LoadProperty:
                case Op::MakeArray:
                case Op::ArrayPush:
                case Op::ArraySpread:
                case Op::MakeObject:
                case Op::ObjectSpread:
                case Op::ObjectSet:
                case Op::StrConcat:
                case Op::StrAppendSlot:
                case Op::StrAppendGlobal:
                case Op::FormatValue:
                case Op::IterArray:
                case Op::MakeRegex:
                case Op::Spawn:
                case Op::MakeKvPairs:
                case Op::Return:
                case Op::Throw: {
                    // Any candidate flowing into these ops escapes (StoreCapture
                    // writes the value into a shared closure cell).
                    for (ValueId op : in.operands) {
                        uint32_t s = 0;
                        if (is_loadslot_of_candidate(op, &s)) {
                            disqualified[s] = true;
                        }
                    }
                    break;
                }
                default: {
                    // Conservative for any op we didn't enumerate: if it has a
                    // candidate operand, mark escape.
                    for (ValueId op : in.operands) {
                        uint32_t s = 0;
                        if (is_loadslot_of_candidate(op, &s)) {
                            disqualified[s] = true;
                        }
                    }
                    break;
                }
            }
        }
        for (ValueId pv : b.phis) {
            for (ValueId op : f.inst(pv).operands) {
                uint32_t s = 0;
                if (is_loadslot_of_candidate(op, &s)) {
                    disqualified[s] = true;
                }
            }
        }
        if (b.terminator != InvalidValue) {
            for (ValueId op : f.inst(b.terminator).operands) {
                uint32_t s = 0;
                if (is_loadslot_of_candidate(op, &s)) {
                    disqualified[s] = true;
                }
            }
        }
    }

    for (uint32_t s = 0; s < f.num_slots; s++) {
        if (candidate[s] && !disqualified[s]) {
            out.insert(s);
        }
    }

    return out;
}

static bool mod_divisor_nonzero(const Func &func, const Inst &in, const GlobalIntMap *global_const_ints) {
    if (in.proven_int48) {
        return true;
    }
    if (in.operands.size() < 2) {
        return false;
    }
    const Inst &rhs = func.inst(in.operands[1]);
    if (rhs.op == Op::IConst) {
        return rhs.imm_int != 0;
    }
    if (rhs.op == Op::LoadGlobal && global_const_ints != nullptr) {
        auto it = global_const_ints->find(rhs.imm_u32);
        return it != global_const_ints->end() && it->second != 0;
    }
    return false;
}

bool promote_strict_checked_params(Func &f, const std::vector<std::string> &chunk_strings) {
    // Nari is statically typed everywhere now; entry CheckType checks on params are always strict.
    if (f.blocks.empty() || f.entry == InvalidBlock || f.num_params == 0 || !f.meta) {
        return false;
    }
    Block &eb = f.blocks[f.entry];
    auto is_primitive_type_name = [&](uint32_t str_idx) -> bool {
        if (str_idx >= chunk_strings.size()) {
            return false;
        }
        const std::string &tn = chunk_strings[str_idx];
        return tn == "int" || tn == "float" || tn == "bool" || tn == "null";
    };

    // Match entry block strict parameter checks:
    //   v_ld = LoadSlot(s) -> v_chk = CheckType(v_ld, primitive, ctx=0) -> StoreSlot(s, v_chk)
    // and redirect subsequent uses of `s` to a fresh local slot so `slot_ty[new_s]`
    // starts at Bottom and specializes to the primitive type across all blocks/loops.
    std::unordered_map<uint32_t, std::pair<uint32_t, size_t>> remaps; // old_slot -> (new_slot, store_pos_in_entry)
    std::vector<bool> seen_use(f.num_params, false);
    for (size_t idx = 0; idx < eb.insts.size(); ++idx) {
        const Inst &in = f.inst(eb.insts[idx]);
        if (in.op == Op::StoreSlot && in.imm_u32 < f.num_params && in.operands.size() == 1 && !remaps.count(in.imm_u32)) {
            uint32_t s = in.imm_u32;
            if (s < f.captured_local_slots.size() && f.captured_local_slots[s]) {
                continue;
            }
            const Inst &chk = f.inst(in.operands[0]);
            if (chk.op == Op::CheckType && chk.imm_int == 0 && chk.operands.size() == 1 && is_primitive_type_name(chk.imm_u32)) {
                const Inst &ld = f.inst(chk.operands[0]);
                if (ld.op == Op::LoadSlot && ld.imm_u32 == s && !seen_use[s]) {
                    uint32_t new_s = f.num_slots++;
                    if (f.captured_local_slots.size() < f.num_slots) {
                        f.captured_local_slots.resize(f.num_slots, 0);
                    }
                    remaps[s] = {new_s, idx};
                    continue;
                }
            }
        }
        if ((in.op == Op::LoadSlot || in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot ||
             in.op == Op::StoreCSlot) &&
            in.imm_u32 < f.num_params) {
            if (in.op == Op::LoadSlot && idx + 2 < eb.insts.size()) {
                const Inst &n1 = f.inst(eb.insts[idx + 1]);
                const Inst &n2 = f.inst(eb.insts[idx + 2]);
                if (n1.op == Op::CheckType && n1.imm_int == 0 && n1.operands.size() == 1 && n1.operands[0] == eb.insts[idx] && n2.op == Op::StoreSlot &&
                    n2.imm_u32 == in.imm_u32 && n2.operands.size() == 1 && n2.operands[0] == eb.insts[idx + 1]) {
                    continue;
                }
            }
            seen_use[in.imm_u32] = true;
        }
    }
    if (remaps.empty()) {
        return false;
    }

    auto rewrite_inst = [&](Inst &in, BlockId bid, size_t pos) {
        auto remap_slot = [&](uint32_t s) -> uint32_t {
            auto it = remaps.find(s);
            if (it == remaps.end()) {
                return s;
            }
            if (bid == f.entry && pos < it->second.second) {
                return s;
            }
            return it->second.first;
        };
        switch (in.op) {
            case Op::LoadSlot:
            case Op::StoreSlot:
            case Op::StoreImmSlot:
            case Op::StoreBImmSlot:
            case Op::StoreNSlot:
            case Op::StoreCSlot:
            case Op::StrAppendSlot:
                in.imm_u32 = remap_slot(in.imm_u32);
                break;
            case Op::CopySlot:
                in.imm_u32 = remap_slot(in.imm_u32);
                in.imm_int = static_cast<int64_t>(remap_slot(static_cast<uint32_t>(in.imm_int)));
                break;
            default:
                break;
        }
    };

    for (Block &b : f.blocks) {
        for (size_t i = 0; i < b.insts.size(); ++i) {
            rewrite_inst(f.inst(b.insts[i]), b.id, i);
        }
    }
    return true;
}

void infer_types(
    Func &func,
    std::vector<Ty> &slot_ty,
    const GlobalTypeMap *global_types,
    const IntArraySlots *int_array_slots,
    bool int48_params,
    const IntArraySlots *readonly_int_array_slots,
    const GlobalIntMap *global_const_ints,
    uint32_t length_method_name_idx,
    uint32_t char_code_at_name_idx,
    const StringSlots *string_slots,
    const std::vector<std::string> *chunk_strings,
    const GlobalTypeMap *global_func_return_types
) {
    // Optimistic init: non-param slots start Bottom (refined upward by their stores).
    // Params are dynamically typed at entry, so Unknown.
    // Non-const value types start Bottom, constants are fixed.
    const Ty param_seed_ty = int48_params ? Ty::Int48 : Ty::Unknown;

    slot_ty.assign(func.num_slots, Ty::Bottom);
    for (uint32_t s = 0; s < func.num_params && s < func.num_slots; s++) {
        slot_ty[s] = param_seed_ty;
    }
    for (uint32_t s = 0; s < func.captured_local_slots.size() && s < func.num_slots; s++) {
        if (func.captured_local_slots[s]) {
            slot_ty[s] = Ty::Unknown;
        }
    }
    for (Inst &in : func.insts) {
        switch (in.op) {
            case Op::IConst:
                in.type = Ty::Int48;
                break;
            case Op::FConst:
                in.type = Ty::Float;
                break;
            case Op::BConst:
                in.type = Ty::Bool;
                break;
            case Op::NConst:
                in.type = Ty::None;
                break;
            default:
                in.type = Ty::Bottom;
                break;
        }
    }

    bool changed = true;
    int guard = 0;
    while (changed && guard++ < 128) {
        changed = false;

        // value types from operands / slot types
        for (Inst &in : func.insts) {
            Ty nt = in.type;
            switch (in.op) {
                case Op::LoadSlot:
                    nt = (in.imm_u32 < slot_ty.size()) ? slot_ty[in.imm_u32] : Ty::Unknown;
                    break;
                case Op::LoadGlobal: {
                    Ty t = Ty::Unknown;
                    if (global_types) {
                        auto it = global_types->find(in.imm_u32);
                        if (it != global_types->end()) {
                            t = it->second;
                        }
                    }
                    nt = t;
                    break;
                }
                case Op::Call:
                    nt = Ty::Unknown;
                    if (global_func_return_types && !in.operands.empty()) {
                        const Inst &callee = func.inst(in.operands[0]);
                        if (callee.op == Op::LoadGlobal) {
                            auto it = global_func_return_types->find(callee.imm_u32);
                            if (it != global_func_return_types->end()) {
                                nt = it->second;
                            }
                        }
                    }
                    break;
                case Op::LoadProperty:
                    nt = in.proven_int48 ? Ty::Int48 : Ty::Unknown;
                    break;
                case Op::CallSpread:
                case Op::LoadCapture:
                case Op::LoadBuiltin:
                case Op::VariantTag:
                case Op::VariantEnum:
                case Op::VariantData:
                case Op::MakeRegex:
                case Op::Spawn:
                case Op::MakeKvPairs:
                case Op::ObjectSpread:
                case Op::ObjectSet:
                case Op::StrAppendGlobal:
                case Op::MakeArray:
                case Op::ArrayPush:
                case Op::ArraySpread:
                case Op::MakeObject:
                case Op::StrConcat:
                case Op::StrAppendSlot:
                case Op::FormatValue:
                case Op::IterArray:
                    nt = Ty::Unknown;
                    break;
                case Op::CheckType: {
                    Ty checked = Ty::Unknown;
                    if (chunk_strings && in.imm_u32 < chunk_strings->size()) {
                        const std::string &tn = (*chunk_strings)[in.imm_u32];
                        if (tn == "int") {
                            checked = Ty::Int48;
                        } else if (tn == "float") {
                            checked = Ty::Float;
                        } else if (tn == "number") {
                            checked = Ty::Number;
                        } else if (tn == "bool") {
                            checked = Ty::Bool;
                        } else if (tn == "null") {
                            checked = Ty::None;
                        }
                    }
                    const Ty op_ty = func.inst(in.operands[0]).type;
                    if (checked == Ty::Number && (op_ty == Ty::Int48 || op_ty == Ty::Float)) {
                        nt = op_ty;
                    } else {
                        nt = (checked != Ty::Unknown) ? checked : op_ty;
                    }
                    break;
                }
                case Op::CallMethod:
                    if (in.proven_int48) {
                        nt = Ty::Int48;
                    } else if (length_method_name_idx != UINT32_MAX && in.imm_u32 == length_method_name_idx && in.imm_int == 0 && in.operands.size() == 1) {
                        const Inst &recv = func.inst(in.operands[0]);
                        if (recv.op == Op::LoadSlot && ((int_array_slots && int_array_slots->count(recv.imm_u32)) ||
                                                        (readonly_int_array_slots && readonly_int_array_slots->count(recv.imm_u32)) ||
                                                        (string_slots && string_slots->count(recv.imm_u32)))) {
                            nt = Ty::Int48;
                        } else {
                            nt = Ty::Unknown;
                        }
                    } else if (char_code_at_name_idx != UINT32_MAX && in.imm_u32 == char_code_at_name_idx && in.imm_int == 1 && in.operands.size() == 2) {
                        const Inst &recv = func.inst(in.operands[0]);
                        if (recv.op == Op::LoadSlot && string_slots && string_slots->count(recv.imm_u32)) {
                            nt = Ty::Int48;
                        } else {
                            nt = Ty::Unknown;
                        }
                    } else {
                        nt = Ty::Unknown;
                    }
                    break;
                case Op::LoadIndex: {
                    // Integer-only elements imply an integer result only when
                    // control flow also proves the read stays in bounds.
                    nt = Ty::Unknown;
                    if (in.proven_inbounds && (int_array_slots || readonly_int_array_slots) && in.operands.size() >= 2 &&
                        func.inst(in.operands[1]).type == Ty::Int48) {
                        const Inst &obj = func.inst(in.operands[0]);
                        if (obj.op == Op::LoadSlot && ((int_array_slots && int_array_slots->count(obj.imm_u32)) ||
                                                       (readonly_int_array_slots && readonly_int_array_slots->count(obj.imm_u32)))) {
                            nt = Ty::Int48;
                        }
                    }
                    break;
                }
                case Op::StoreIndex:
                    nt = func.inst(in.operands[2]).type;
                    break;
                case Op::StoreProperty:
                    nt = func.inst(in.operands[1]).type;
                    break;
                case Op::Dup:
                    nt = func.inst(in.operands[0]).type;
                    break;
                case Op::Not:
                case Op::IsNone:
                    nt = Ty::Bool;
                    break;
                case Op::INeg: {
                    const Inst &src = func.inst(in.operands[0]);
                    if (src.op == Op::IConst && src.imm_int != Value::INT48_MIN) {
                        nt = Ty::Int48;
                    } else if (src.type == Ty::Float || src.type == Ty::Bool || src.type == Ty::None || src.type == Ty::Heap) {
                        nt = Ty::Float;
                    } else {
                        nt = Ty::Number;
                    }
                    break;
                }
                case Op::INot:
                case Op::IAnd:
                case Op::IOr:
                case Op::IXor:
                case Op::IShl:
                case Op::IShr:
                    nt = Ty::Int48;
                    break;
                case Op::DynAdd:
                case Op::DynSub:
                case Op::DynMul:
                case Op::DynDiv:
                    nt = in.proven_int48 ? Ty::Int48 : arith_type(in.op, func.inst(in.operands[0]).type, func.inst(in.operands[1]).type);
                    break;
                case Op::DynMod: {
                    if (in.proven_int48) {
                        nt = Ty::Int48;
                        break;
                    }
                    // modulo by zero yields float NaN
                    // a nonzero divisor lets specialize_types promote this to IMod
                    const Ty at = func.inst(in.operands[0]).type;
                    const Ty bt = func.inst(in.operands[1]).type;
                    if (at == Ty::Int48 && bt == Ty::Int48 && mod_divisor_nonzero(func, in, global_const_ints)) {
                        nt = Ty::Int48;
                    } else {
                        nt = arith_type(in.op, at, bt);
                    }
                    break;
                }
                case Op::DynCmpLt:
                case Op::DynCmpLe:
                case Op::DynCmpGt:
                case Op::DynCmpGe:
                case Op::DynCmpEq:
                case Op::DynCmpNe:
                case Op::DynStrictCmpEq:
                case Op::DynStrictCmpNe:
                    nt = Ty::Bool;
                    break;
                case Op::Phi: {
                    // Type of a phi is the join of its operand types.
                    // (Operands may be a subset of predecessors when some are
                    // back-edges; that's fine - join over what's known is sound
                    // because back-edges into phi-bearing blocks were rejected
                    // by the builder.)
                    Ty acc = Ty::Bottom;
                    for (ValueId op : in.operands) {
                        if (op != InvalidValue) {
                            acc = join(acc, func.inst(op).type);
                        }
                    }
                    nt = acc;
                    break;
                }
                default:
                    break;
            }
            if (nt != in.type) {
                in.type = nt;
                changed = true;
            }
        }

        // 2) slot types = join of all values stored to them
        std::vector<Ty> ns(func.num_slots, Ty::Bottom);
        for (uint32_t s = 0; s < func.num_params && s < func.num_slots; s++) {
            ns[s] = param_seed_ty;
        }
        for (uint32_t s = 0; s < func.captured_local_slots.size() && s < func.num_slots; s++) {
            if (func.captured_local_slots[s]) {
                ns[s] = Ty::Unknown;
            }
        }
        for (const Block &b : func.blocks) {
            for (ValueId v : b.insts) {
                const Inst &in = func.inst(v);
                // fused slot-store ops (StoreImmSlot/StoreBImmSlot/ StoreNSlot/StoreCSlot/CopySlot)
                // contribute the same slot-type information as the split IConst/BConst/.../StoreSlot form they replaced
                if (in.imm_u32 >= ns.size()) {
                    continue;
                }
                switch (in.op) {
                    case Op::StoreSlot:
                        ns[in.imm_u32] = join(ns[in.imm_u32], func.inst(in.operands[0]).type);
                        break;
                    case Op::StoreImmSlot:
                        ns[in.imm_u32] = join(ns[in.imm_u32], Ty::Int48);
                        break;
                    case Op::StoreBImmSlot:
                        ns[in.imm_u32] = join(ns[in.imm_u32], Ty::Bool);
                        break;
                    case Op::StoreNSlot:
                        ns[in.imm_u32] = join(ns[in.imm_u32], Ty::None);
                        break;
                    case Op::StoreCSlot:
                        // LoadConst had type Unknown in the original inference
                        // (constants can be any of int/float/string/none/func), preserve that type for parity.
                        ns[in.imm_u32] = join(ns[in.imm_u32], Ty::Unknown);
                        break;
                    case Op::StrAppendSlot:
                        ns[in.imm_u32] = join(ns[in.imm_u32], Ty::Unknown);
                        break;
                    case Op::CopySlot: {
                        // CopySlot @src -> @dst propagates the src slot type.
                        // The source slot is stored in in.imm_int (see fuse_slot_stores).
                        uint32_t src = static_cast<uint32_t>(in.imm_int);
                        if (src < slot_ty.size()) {
                            ns[in.imm_u32] = join(ns[in.imm_u32], slot_ty[src]);
                        } else {
                            ns[in.imm_u32] = join(ns[in.imm_u32], Ty::Unknown);
                        }
                        break;
                    }
                    default:
                        break;
                }
            }
        }
        for (uint32_t s = 0; s < func.num_slots; s++) {
            if (ns[s] != slot_ty[s]) {
                slot_ty[s] = ns[s];
                changed = true;
            }
        }
    }

    // Any value/slot still Bottom is unreachable/uncomputed -> treat as Unknown so the lowering uses the safe dynamic
    // path.
    for (Inst &in : func.insts) {
        if (in.type == Ty::Bottom) {
            in.type = Ty::Unknown;
        }
    }
    for (Ty &ty : slot_ty) {
        if (ty == Ty::Bottom) {
            ty = Ty::Unknown;
        }
    }
}

bool specialize_types(Func &f, const GlobalIntMap *global_const_ints) {
    bool changed = false;
    auto ty = [&](ValueId v) -> Ty { return v == InvalidValue ? Ty::Unknown : f.inst(v).type; };
    for (Inst &in : f.insts) {
        if (in.operands.size() < 2) {
            continue;
        }
        Ty a = ty(in.operands[0]);
        Ty b = ty(in.operands[1]);
        Op old = in.op;
        switch (in.op) {
            case Op::DynAdd:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::IAdd;
                } else if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FAdd;
                }
                break;
            case Op::DynSub:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::ISub;
                } else if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FSub;
                }
                break;
            case Op::DynMul:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::IMul;
                } else if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FMul;
                }
                break;
            case Op::DynMod:
                // Only promote to IMod when the divisor is proven non-zero (or analysis proved an Int48 result).
                // Otherwise modulo by zero must stay DynMod to return float NaN.
                if (a == Ty::Int48 && b == Ty::Int48 && mod_divisor_nonzero(f, in, global_const_ints)) {
                    in.op = Op::IMod;
                    in.type = Ty::Int48;
                }
                break;
            case Op::DynDiv:
                if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FDiv;
                }
                break;
            case Op::DynCmpLt:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::ICmpLt;
                } else if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FCmpLt;
                }
                break;
            case Op::DynCmpLe:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::ICmpLe;
                } else if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FCmpLe;
                }
                break;
            case Op::DynCmpGt:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::ICmpGt;
                } else if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FCmpGt;
                }
                break;
            case Op::DynCmpGe:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::ICmpGe;
                } else if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FCmpGe;
                }
                break;
            case Op::DynCmpEq:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::ICmpEq;
                } else if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FCmpEq;
                }
                break;
            case Op::DynCmpNe:
                if (a == Ty::Int48 && b == Ty::Int48) {
                    in.op = Op::ICmpNe;
                } else if (a == Ty::Float && b == Ty::Float) {
                    in.op = Op::FCmpNe;
                }
                break;
            default:
                break;
        }
        changed |= in.op != old;
    }
    return changed;
}

static std::unordered_map<ValueId, int> count_value_uses(const Func &f) {
    std::unordered_map<ValueId, int> uses;
    auto bump = [&](ValueId v) {
        if (v != InvalidValue) {
            uses[v]++;
        }
    };
    for (const Block &b : f.blocks) {
        for (ValueId p : b.phis) {
            for (ValueId op : f.inst(p).operands) {
                bump(op);
            }
        }
        for (ValueId i : b.insts) {
            for (ValueId op : f.inst(i).operands) {
                bump(op);
            }
        }
        if (b.terminator != InvalidValue) {
            for (ValueId op : f.inst(b.terminator).operands) {
                bump(op);
            }
        }
    }
    return uses;
}

// After redundant-pair folding, the only Not left feeding a Branch is `if (!x) ...`.
// Fold it into the terminator by swapping true/false targets.
bool fold_branch_not(Func &f) {
    // count uses of every ValueId across operands of all live insts.
    // We only fold when the Not in question has exactly one use,
    // otherwise it may also feed a Phi / StoreSlot / math op that needs the negated value.
    std::unordered_map<ValueId, int> uses = count_value_uses(f);
    bool changed = false;
    for (Block &b : f.blocks) {
        if (b.terminator == InvalidValue || b.insts.empty()) {
            continue;
        }
        Inst &term = f.inst(b.terminator);
        if (term.op != Op::Branch || term.operands.empty()) {
            continue;
        }
        ValueId last_id = b.insts.back();
        if (term.operands[0] != last_id) {
            continue;
        }
        Inst &last = f.inst(last_id);
        if (last.op != Op::Not || last.operands.empty()) {
            continue;
        }
        // check that the Not feeds exactly one operand slot (the Branch condition we matched above).
        auto it = uses.find(last_id);
        if (it == uses.end() || it->second != 1) {
            continue;
        }
        ValueId x = last.operands[0];
        // drop the Not from the block body and rewrite the Branch.
        b.insts.pop_back();
        term.operands[0] = x;
        std::swap(term.target0, term.target1);
        // block successor list mirrors target0/target1 ordering.
        if (b.succs.size() >= 2) {
            std::swap(b.succs[0], b.succs[1]);
        }
        changed = true;
    }
    return changed;
}

bool fold_redundant_not(Func &f) {
    // build remap: pairs of ValueIds we drop -> their replacement (X)
    std::unordered_map<ValueId, ValueId> remap;
    for (Block &b : f.blocks) {
        std::vector<ValueId> out_body;
        out_body.reserve(b.insts.size());
        for (size_t i = 0; i < b.insts.size(); i++) {
            ValueId v = b.insts[i];
            // try to recognize [X, Not_a, Not_b] starting from `out_body.back()`
            if (i + 1 < b.insts.size() && !out_body.empty()) {
                const Inst &a = f.inst(v);
                const Inst &c = f.inst(b.insts[i + 1]);
                ValueId x = out_body.back();
                if (a.op == Op::Not && c.op == Op::Not && !a.operands.empty() && a.operands[0] == x && !c.operands.empty() && c.operands[0] == v &&
                    f.inst(x).type == Ty::Bool) {
                    // drop nots, redirect any user of either to X.
                    remap[v] = x;
                    remap[b.insts[i + 1]] = x;
                    i++; // skip Not_b too
                    continue;
                }
            }
            out_body.push_back(v);
        }
        b.insts = std::move(out_body);
    }
    if (remap.empty()) {
        return false;
    }
    auto rewrite = [&](ValueId &op) {
        // walk chains (in case a later pair's X was remapped).
        while (true) {
            auto it = remap.find(op);
            if (it == remap.end()) {
                break;
            }
            op = it->second;
        }
    };
    for (Inst &in : f.insts) {
        for (ValueId &op : in.operands) {
            if (op != InvalidValue) {
                rewrite(op);
            }
        }
    }
    return true;
}

// Rewrite DynAdd to StrConcat whenever either operand is statically guaranteed to be a string.
bool specialize_string_add(Func &f) {
    auto is_known_string = [&](ValueId v) -> bool {
        for (int depth = 0; depth < 8 && v != InvalidValue && static_cast<size_t>(v) < f.insts.size(); ++depth) {
            const Inst &in = f.inst(v);
            if (in.op == Op::Dup && in.operands.size() == 1) {
                v = in.operands[0];
                continue;
            }
            if (in.op == Op::StrConcat || in.op == Op::FormatValue) {
                return true;
            }
            if (in.op == Op::LoadConst && f.meta && in.imm_u32 < f.meta->constants.size()) {
                return f.meta->constants[in.imm_u32].type == nari::bytecode::Constant::Type::STRING;
            }
            return false;
        }
        return false;
    };

    bool changed = false;
    for (const Block &b : f.blocks) {
        for (ValueId v : b.insts) {
            Inst &in = f.inst(v);
            if (in.op == Op::DynAdd && in.operands.size() == 2 && (is_known_string(in.operands[0]) || is_known_string(in.operands[1]))) {
                in.op = Op::StrConcat;
                in.imm_u32 = 0;
                in.type = Ty::Unknown;
                changed = true;
            }
        }
    }
    return changed;
}

// Mark StrConcat instructions whose left operand is a freshly-allocated, single-use temporary
// so codegen can append into the left's existing StringObj buffer, instead of copying the prefix and allocating
bool mark_inplace_concat(Func &f) {
    // global use-count over every operand slot of every live inst (same as fold_branch_not).
    // A producer used exactly once is uniquely referenced.
    std::unordered_map<ValueId, int> uses = count_value_uses(f);
    bool changed = false;
    for (Inst &in : f.insts) {
        if (in.op != Op::StrConcat || in.operands.empty()) {
            continue;
        }
        ValueId lhs = in.operands[0];
        if (lhs == InvalidValue) {
            continue;
        }
        // lhs must be a StrConcat result (=> fresh mutable StringObj) used only here.
        if (f.inst(lhs).op != Op::StrConcat) {
            continue;
        }
        auto it = uses.find(lhs);
        if (it == uses.end() || it->second != 1) {
            continue;
        }
        in.imm_u32 = 1;
        if (f.inst(lhs).imm_u32 == 0) {
            f.inst(lhs).imm_u32 = 2; // chain head: pre-reserve buffer for downstream appends
        }
        changed = true;
    }
    return changed;
}

bool fuse_concat_chains(Func &f) {
    constexpr size_t kMaxParts = 16;
    std::unordered_map<ValueId, int> uses = count_value_uses(f);

    auto is_pure_between = [](Op op) -> bool {
        switch (op) {
            case Op::IConst:
            case Op::FConst:
            case Op::BConst:
            case Op::NConst:
            case Op::LoadConst:
            case Op::LoadSlot:
            case Op::LoadGlobal:
            case Op::LoadBuiltin:
            case Op::LoadProperty:
            case Op::LoadIndex:
            case Op::VariantTag:
            case Op::VariantEnum:
            case Op::VariantData:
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
            case Op::DynAdd:
            case Op::DynSub:
            case Op::DynMul:
            case Op::DynMod:
            case Op::DynDiv:
            case Op::Dup:
            case Op::FormatValue:
            case Op::StrConcat:
                return true;
            default:
                return false;
        }
    };

    bool any_changed = false;
    for (Block &b : f.blocks) {
        if (b.insts.size() < 2) {
            continue;
        }
        std::unordered_map<ValueId, size_t> pos_in_block;
        pos_in_block.reserve(b.insts.size());
        for (size_t i = 0; i < b.insts.size(); ++i) {
            pos_in_block[b.insts[i]] = i;
        }

        // Identify maximal chains ending at a StrConcat that is not itself consumed
        // as the single-use LHS of another in-block StrConcat.
        std::unordered_set<ValueId> is_chained_lhs;
        for (ValueId v : b.insts) {
            const Inst &in = f.inst(v);
            if (in.op == Op::StrConcat && in.operands.size() == 2) {
                ValueId lhs = in.operands[0];
                auto pit = pos_in_block.find(lhs);
                auto uit = uses.find(lhs);
                if (pit != pos_in_block.end() && f.inst(lhs).op == Op::StrConcat && uit != uses.end() && uit->second == 1) {
                    is_chained_lhs.insert(lhs);
                }
            }
        }
        if (is_chained_lhs.empty()) {
            continue;
        }

        std::unordered_set<ValueId> dropped;
        bool block_changed = false;
        for (ValueId tail : b.insts) {
            const Inst &tail_in = f.inst(tail);
            if (tail_in.op != Op::StrConcat || tail_in.operands.size() != 2 || is_chained_lhs.count(tail)) {
                continue;
            }
            // Walk backwards through single-use in-block StrConcat LHS links.
            std::vector<ValueId> chain; // ordered tail -> head
            chain.push_back(tail);
            while (chain.size() + 1 < kMaxParts) {
                ValueId cur = chain.back();
                ValueId lhs = f.inst(cur).operands[0];
                auto pit = pos_in_block.find(lhs);
                auto uit = uses.find(lhs);
                if (pit == pos_in_block.end() || f.inst(lhs).op != Op::StrConcat || f.inst(lhs).operands.size() != 2 || uit == uses.end() || uit->second != 1) {
                    break;
                }
                const size_t lhs_pos = pit->second;
                const size_t cur_pos = pos_in_block[cur];
                bool ok = true;
                for (size_t k = lhs_pos + 1; k < cur_pos; ++k) {
                    if (!is_pure_between(f.inst(b.insts[k]).op)) {
                        ok = false;
                        break;
                    }
                }
                if (!ok) {
                    break;
                }
                chain.push_back(lhs);
            }
            if (chain.size() < 2) {
                continue;
            }
            // Build flat operand list: head.lhs, head.rhs, ..., tail.rhs
            std::vector<ValueId> flat_ops;
            flat_ops.reserve(chain.size() + 1);
            ValueId head = chain.back();
            flat_ops.push_back(f.inst(head).operands[0]);
            for (size_t i = chain.size(); i-- > 0;) {
                flat_ops.push_back(f.inst(chain[i]).operands[1]);
                if (i > 0) {
                    dropped.insert(chain[i]);
                }
            }
            Inst &t = f.inst(tail);
            t.op = Op::StrConcatN;
            t.imm_u32 = static_cast<uint32_t>(flat_ops.size());
            t.operands = std::move(flat_ops);
            block_changed = true;
        }
        if (block_changed) {
            std::vector<ValueId> body;
            body.reserve(b.insts.size() - dropped.size());
            for (ValueId v : b.insts) {
                if (!dropped.count(v)) {
                    body.push_back(v);
                }
            }
            b.insts = std::move(body);
            any_changed = true;
        }
    }
    return any_changed;
}

bool fuse_substr_to_number(Func &f, uint32_t substr_name_idx, uint32_t to_number_name_idx) {
    if (substr_name_idx == UINT32_MAX || to_number_name_idx == UINT32_MAX) {
        return false;
    }
    std::unordered_map<ValueId, int> uses = count_value_uses(f);
    bool changed = false;
    for (Block &b : f.blocks) {
        if (b.insts.size() < 3) {
            continue;
        }
        std::unordered_set<ValueId> drop;
        bool block_changed = false;
        for (size_t i = 0; i < b.insts.size(); ++i) {
            ValueId call_id = b.insts[i];
            const Inst &call = f.inst(call_id);
            if (call.op != Op::Call || call.imm_u32 != 1 || call.operands.size() != 2) {
                continue;
            }
            ValueId callee_id = call.operands[0];
            ValueId arg_id = call.operands[1];
            if (callee_id == InvalidValue || arg_id == InvalidValue) {
                continue;
            }
            const Inst &callee = f.inst(callee_id);
            const Inst &arg = f.inst(arg_id);
            if (callee.op != Op::LoadGlobal || callee.imm_u32 != to_number_name_idx) {
                continue;
            }
            if (arg.op != Op::CallMethod || arg.imm_u32 != substr_name_idx || arg.imm_int != 1 || arg.operands.size() != 2) {
                continue;
            }
            if (uses[callee_id] != 1 || uses[arg_id] != 1) {
                continue;
            }
            // Verify callee_id and arg_id are in this block and arg_id is immediately
            // before call_id (so stack layout stays identical when we drop callee_id & arg_id).
            if (i < 1 || b.insts[i - 1] != arg_id) {
                continue;
            }
            bool callee_in_block = false;
            for (size_t j = 0; j < i - 1; ++j) {
                if (b.insts[j] == callee_id) {
                    callee_in_block = true;
                    break;
                }
            }
            if (!callee_in_block) {
                continue;
            }
            drop.insert(callee_id);
            drop.insert(arg_id);
            Inst &fused = f.inst(call_id);
            fused.op = Op::SubstrToNumber;
            fused.imm_u32 = 0;
            fused.imm_int = 0;
            fused.operands = arg.operands;
            block_changed = true;
        }
        if (block_changed) {
            std::vector<ValueId> body;
            body.reserve(b.insts.size() - drop.size());
            for (ValueId v : b.insts) {
                if (!drop.count(v)) {
                    body.push_back(v);
                }
            }
            b.insts = std::move(body);
            changed = true;
        }
    }
    return changed;
}

// prove a builtin global (e.g. "to_string") is unshadowable in this chunk
uint32_t analyze_frozen_builtin(const nari::bytecode::Chunk &chunk, const char *name) {
    using namespace nari::bytecode;
    uint32_t name_idx = UINT32_MAX;
    for (uint32_t i = 0; i < chunk.strings.size(); i++) {
        if (chunk.strings[i] == name) {
            name_idx = i;
            break;
        }
    }
    if (name_idx == UINT32_MAX) {
        return UINT32_MAX;
    }
    for (const FunctionMeta &fn : chunk.functions) {
        if (fn.name == name) {
            return UINT32_MAX;
        }
    }
    auto u16_at = [&](const ByteArray &code, size_t pc) -> uint16_t { return uint16_t((uint16_t(code[pc]) << 8) | uint16_t(code[pc + 1])); };
    for (const FunctionMeta &fn : chunk.functions) {
        const ByteArray &code = fn.code;
        size_t pc = 0;
        while (pc < code.size()) {
            OpCode op = OpCode(code[pc]);
            size_t instruction_size = decoded_instruction_size(code, pc);
            if (instruction_size == 0) {
                return UINT32_MAX;
            }
            if (op == OpCode::OP_STORE_GLOBAL) {
                if (pc + 3 > code.size()) {
                    return UINT32_MAX;
                }
                if (u16_at(code, pc + 1) == name_idx) {
                    return UINT32_MAX;
                }
            }
            pc += instruction_size;
        }
    }
    return name_idx;
}

// Elide a temporary StringObj from to_string(x) consumed only by string interpolation.
bool fuse_tostring_concat(Func &f, uint32_t tostring_name_idx) {
    if (tostring_name_idx == UINT32_MAX) {
        return false;
    }
    // Global single-use count over every operand slot.
    // A call result used exactly once is uniquely referenced, so eliding it is invisible to the rest of the function.
    std::unordered_map<ValueId, int> uses = count_value_uses(f);

    // A Call qualifies if: argc==1, callee (operand[0]) is a LoadGlobal of the
    // frozen "to_string" name used only by this call, and the call's result is used exactly once.
    auto is_fusable_call = [&](const Inst &call) -> bool {
        if (call.op != Op::Call || call.imm_u32 != 1 || call.operands.size() != 2) {
            return false;
        }
        ValueId callee = call.operands[0];
        if (callee == InvalidValue) {
            return false;
        }
        const Inst &cf = f.inst(callee);
        if (cf.op != Op::LoadGlobal || cf.imm_u32 != tostring_name_idx) {
            return false;
        }
        auto cu = uses.find(callee);
        if (cu == uses.end() || cu->second != 1) {
            return false; // shared callee: cannot drop its push safely
        }
        auto it = uses.find(call.result);
        return it != uses.end() && it->second == 1;
    };

    bool changed = false;
    for (Block &b : f.blocks) {
        // find fusable triples in this block.
        std::unordered_set<ValueId> fuse_call;         // committed call result ids to drop
        std::unordered_map<ValueId, ValueId> pend_arg; // pending callResult -> arg
        std::unordered_set<ValueId> drop_callee;       // callee LoadGlobal ids to drop
        std::unordered_map<ValueId, ValueId> retarget; // strConcat id -> new rhs (=arg)

        for (ValueId v : b.insts) {
            const Inst &in = f.inst(v);
            // A StrConcat consuming a pending fusable call's result commits it.
            if (in.op == Op::StrConcat && in.operands.size() == 2) {
                ValueId rhs = in.operands[1];
                auto pit = pend_arg.find(rhs);
                if (pit != pend_arg.end()) {
                    fuse_call.insert(rhs);                       // commit: drop the call
                    drop_callee.insert(f.inst(rhs).operands[0]); // drop its callee
                    retarget[v] = pit->second;                   // StrConcat RHS -> arg
                    pend_arg.erase(pit);
                    continue;
                }
            }
            if (is_fusable_call(in)) {
                pend_arg[in.result] = in.operands[1];
            }
        }
        // Any call left in pend_arg had no in-block StrConcat consumer,
        // leave it untouched, since fusing would unbalance the stack.
        if (fuse_call.empty()) {
            continue; // nothing committed in this block
        }

        // rebuild the instruction stream.
        // Skip committed calls and their sole-use callee LoadGlobals, retarget consumer StrConcats
        std::vector<ValueId> body;
        body.reserve(b.insts.size());
        for (ValueId v : b.insts) {
            if (fuse_call.count(v)) {
                continue; // drop the to_string Call
            }
            if (drop_callee.count(v)) {
                continue; // drop its callee LoadGlobal push
            }
            auto rit = retarget.find(v);
            if (rit != retarget.end()) {
                f.inst(v).operands[1] = rit->second;
            }
            body.push_back(v);
        }
        b.insts = std::move(body);
        changed = true;
    }
    return changed;
}

ImmutableGlobalFuncMap analyze_immutable_global_funcs(const nari::bytecode::Chunk &chunk) {
    using namespace nari::bytecode;
    ImmutableGlobalFuncMap out;
    if (chunk.functions.empty() || chunk.strings.empty()) {
        return out;
    }

    // Collect every global name that is ever written or appended to.
    std::unordered_set<uint32_t> mutated_globals;
    for (const FunctionMeta &fn : chunk.functions) {
        const ByteArray &code = fn.code;
        for (size_t pc = 0; pc < code.size();) {
            const OpCode op = static_cast<OpCode>(code[pc]);
            const size_t sz = decoded_instruction_size(code, pc);
            if (sz == 0) {
                break;
            }
            if ((op == OpCode::OP_STORE_GLOBAL || op == OpCode::OP_STR_APPEND_GLOBAL) && pc + 3 <= code.size()) {
                const uint16_t sidx = static_cast<uint16_t>((code[pc + 1] << 8) | code[pc + 2]);
                mutated_globals.insert(sidx);
            }
            pc += sz;
        }
    }

    // Map unique function names -> function index.
    std::unordered_map<std::string, int64_t> name_to_fidx;
    name_to_fidx.reserve(chunk.functions.size());
    for (uint32_t i = 0; i < chunk.functions.size(); ++i) {
        const FunctionMeta &fm = chunk.functions[i];
        if (fm.name.empty()) {
            continue;
        }
        auto it = name_to_fidx.find(fm.name);
        if (it == name_to_fidx.end()) {
            name_to_fidx[fm.name] = static_cast<int64_t>(i);
        } else {
            it->second = -1; // ambiguous name
        }
    }

    for (uint32_t sidx = 0; sidx < chunk.strings.size(); ++sidx) {
        if (mutated_globals.count(sidx)) {
            continue;
        }
        auto it = name_to_fidx.find(chunk.strings[sidx]);
        if (it == name_to_fidx.end() || it->second < 0) {
            continue;
        }
        const uint32_t fidx = static_cast<uint32_t>(it->second);
        const FunctionMeta &fm = chunk.functions[fidx];
        if (fm.capture_count != 0 || fm.rest_param_index >= 0 || !fm.enum_name.empty()) {
            continue;
        }
        out[sidx] = fidx;
    }
    return out;
}

static void rebuild_cfg_edges(Func &f) {
    for (Block &b : f.blocks) {
        b.preds.clear();
        b.succs.clear();
    }
    for (Block &b : f.blocks) {
        if (b.terminator == InvalidValue) {
            continue;
        }
        const Inst &term = f.inst(b.terminator);
        if (term.op == Op::Jump) {
            if (term.target0 != InvalidBlock) {
                b.succs.push_back(term.target0);
                f.blocks[term.target0].preds.push_back(b.id);
            }
        } else if (term.op == Op::Branch) {
            if (term.target0 != InvalidBlock) {
                b.succs.push_back(term.target0);
                f.blocks[term.target0].preds.push_back(b.id);
            }
            if (term.target1 != InvalidBlock) {
                b.succs.push_back(term.target1);
                f.blocks[term.target1].preds.push_back(b.id);
            }
        }
    }
}

static void replace_all_uses(Func &f, ValueId old_v, ValueId new_v) {
    for (Inst &in : f.insts) {
        for (ValueId &op : in.operands) {
            if (op == old_v) {
                op = new_v;
            }
        }
    }
}

static void sort_blocks_rpo(Func &f) {
    if (f.blocks.size() <= 1 || f.entry == InvalidBlock) {
        return;
    }
    std::vector<uint8_t> vis(f.blocks.size(), 0);
    std::vector<BlockId> post;
    post.reserve(f.blocks.size());
    std::function<void(BlockId)> dfs = [&](BlockId b) {
        if (b < 0 || static_cast<size_t>(b) >= f.blocks.size() || vis[b]) {
            return;
        }
        vis[b] = 1;
        // Visit false/exit edge first so in RPO the true/loop-body edge comes before the exit.
        const auto &succs = f.blocks[b].succs;
        for (size_t i = succs.size(); i-- > 0;) {
            dfs(succs[i]);
        }
        post.push_back(b);
    };
    dfs(f.entry);
    std::reverse(post.begin(), post.end());
    if (post.size() == f.blocks.size()) {
        bool already_sorted = true;
        for (size_t i = 0; i < post.size(); ++i) {
            if (post[i] != static_cast<BlockId>(i)) {
                already_sorted = false;
                break;
            }
        }
        if (already_sorted) {
            return;
        }
    }
    std::vector<BlockId> old_to_new(f.blocks.size(), InvalidBlock);
    std::vector<Block> new_blocks;
    new_blocks.reserve(post.size());
    for (BlockId old_b : post) {
        old_to_new[old_b] = static_cast<BlockId>(new_blocks.size());
        new_blocks.push_back(std::move(f.blocks[old_b]));
    }
    for (size_t i = 0; i < new_blocks.size(); ++i) {
        Block &b = new_blocks[i];
        b.id = static_cast<BlockId>(i);
        std::vector<std::pair<BlockId, size_t>> pred_order;
        pred_order.reserve(b.preds.size());
        for (size_t k = 0; k < b.preds.size(); ++k) {
            BlockId p = b.preds[k];
            if (p >= 0 && static_cast<size_t>(p) < old_to_new.size() && old_to_new[p] != InvalidBlock) {
                pred_order.emplace_back(old_to_new[p], k);
            }
        }
        std::sort(pred_order.begin(), pred_order.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        std::vector<BlockId> new_preds;
        new_preds.reserve(pred_order.size());
        for (const auto &po : pred_order) {
            new_preds.push_back(po.first);
        }
        b.preds = std::move(new_preds);
        for (ValueId pvid : b.phis) {
            Inst &phi = f.inst(pvid);
            std::vector<ValueId> new_ops;
            new_ops.reserve(pred_order.size());
            for (const auto &po : pred_order) {
                new_ops.push_back(po.second < phi.operands.size() ? phi.operands[po.second] : InvalidValue);
            }
            phi.operands = std::move(new_ops);
        }
        for (BlockId &s : b.succs) {
            if (s >= 0 && static_cast<size_t>(s) < old_to_new.size()) {
                s = old_to_new[s];
            }
        }
        if (b.terminator != InvalidValue) {
            Inst &t = f.inst(b.terminator);
            if (t.target0 != InvalidBlock) {
                t.target0 = old_to_new[t.target0];
            }
            if (t.target1 != InvalidBlock) {
                t.target1 = old_to_new[t.target1];
            }
        }
    }
    f.entry = old_to_new[f.entry];
    f.blocks = std::move(new_blocks);
}

bool inline_aot_calls(const nari::bytecode::Chunk &chunk, uint32_t caller_fidx, Func &caller, const ImmutableGlobalFuncMap &immutable_global_funcs) {
    if (!caller.meta || immutable_global_funcs.empty() || caller.blocks.empty()) {
        return false;
    }

    auto is_callee_inlineable = [&](uint32_t callee_fidx, uint32_t argc, Func &callee_ir) -> bool {
        if (callee_fidx == caller_fidx || callee_fidx >= chunk.functions.size()) {
            return false;
        }
        const auto &fm = chunk.functions[callee_fidx];
        if (fm.param_count != argc || fm.capture_count != 0 || fm.rest_param_index >= 0 || !fm.enum_name.empty()) {
            return false;
        }
        if (!ir::build(chunk, callee_fidx, callee_ir)) {
            return false;
        }
        remove_unreachable_blocks(callee_ir);
        if (callee_ir.blocks.empty() || callee_ir.entry == InvalidBlock) {
            return false;
        }
        if (callee_ir.insts.size() > 96 || callee_ir.blocks.size() > 14) {
            return false;
        }
        if (caller.insts.size() + callee_ir.insts.size() > 500 || caller.blocks.size() + callee_ir.blocks.size() > 24 ||
            caller.num_slots + callee_ir.num_slots + 2 > 128) {
            return false;
        }
        // Inlining a loop with MakeArray inside an outer loop can
        // create nested-loop array-header hoist patterns that reg-tier don't expect, so reject.
        bool callee_has_loop = false;
        bool callee_has_make_array = false;
        for (const Block &cb : callee_ir.blocks) {
            if (cb.terminator == InvalidValue) {
                return false;
            }
            const Inst &t = callee_ir.inst(cb.terminator);
            if ((t.op == Op::Jump || t.op == Op::Branch) &&
                ((t.target0 != InvalidBlock && t.target0 <= cb.id) || (t.target1 != InvalidBlock && t.target1 <= cb.id))) {
                callee_has_loop = true;
            }
            for (ValueId vid : cb.insts) {
                if (callee_ir.inst(vid).op == Op::MakeArray) {
                    callee_has_make_array = true;
                }
            }
        }
        if (callee_has_loop && callee_has_make_array) {
            return false;
        }
        for (uint8_t cap : callee_ir.captured_local_slots) {
            if (cap) {
                return false;
            }
        }
        // Reject ops that depend on callee's constant pool, bytecode_pc operands,
        // captures, receiver, or non-local control flow, and reject direct recursion.
        for (const Inst &in : callee_ir.insts) {
            switch (in.op) {
                case Op::LoadConst:
                case Op::StoreCSlot:
                case Op::MakeClosure:
                case Op::MakeObject:
                case Op::LoadThis:
                case Op::LoadCapture:
                case Op::StoreCapture:
                case Op::SelfTailCall:
                case Op::Throw:
                case Op::CloseUpvalues:
                case Op::MakeRegex:
                case Op::NewInstance:
                    return false;
                case Op::LoadGlobal: {
                    auto it = immutable_global_funcs.find(in.imm_u32);
                    if (it != immutable_global_funcs.end() && (it->second == callee_fidx || it->second == caller_fidx)) {
                        return false; // direct or mutual recursion
                    }
                    break;
                }
                default:
                    break;
            }
        }
        return true;
    };

    bool any_inlined = false;
    int inline_budget = 24;

    for (int round = 0; round < 4 && inline_budget > 0; ++round) {
        bool round_inlined = false;

        // Track single assignment slots holding an immutable global function.
        std::vector<int> slot_writes(caller.num_slots, 0);
        std::vector<ValueId> slot_single_val(caller.num_slots, InvalidValue);
        for (const Block &b : caller.blocks) {
            for (ValueId vid : b.insts) {
                const Inst &in = caller.inst(vid);
                auto note_write = [&](uint32_t s, ValueId v) {
                    if (s < caller.num_slots) {
                        slot_writes[s]++;
                        slot_single_val[s] = v;
                    }
                };
                switch (in.op) {
                    case Op::StoreSlot: {
                        // self-checking store leaves the slot unchanged
                        if (!in.operands.empty() && in.imm_u32 < caller.num_slots) {
                            const Inst &val = caller.inst(in.operands[0]);
                            if (val.op == Op::CheckType && val.operands.size() == 1) {
                                const Inst &ld = caller.inst(val.operands[0]);
                                if (ld.op == Op::LoadSlot && ld.imm_u32 == in.imm_u32) {
                                    break;
                                }
                            }
                        }
                        note_write(in.imm_u32, in.operands.empty() ? InvalidValue : in.operands[0]);
                        break;
                    }
                    case Op::StoreImmSlot:
                    case Op::StoreBImmSlot:
                    case Op::StoreNSlot:
                    case Op::StoreCSlot:
                    case Op::CopySlot:
                    case Op::StrAppendSlot:
                        note_write(in.imm_u32, InvalidValue);
                        break;
                    default:
                        break;
                }
            }
        }

        auto resolve_callee = [&](ValueId v) -> int64_t {
            for (int depth = 0; depth < 6 && v != InvalidValue; ++depth) {
                const Inst &in = caller.inst(v);
                if ((in.op == Op::Dup || in.op == Op::CheckType) && !in.operands.empty()) {
                    v = in.operands[0];
                    continue;
                }
                if (in.op == Op::LoadGlobal) {
                    auto it = immutable_global_funcs.find(in.imm_u32);
                    return it != immutable_global_funcs.end() ? static_cast<int64_t>(it->second) : -1;
                }
                if (in.op == Op::LoadSlot && in.imm_u32 < caller.num_slots && slot_writes[in.imm_u32] == 1 && slot_single_val[in.imm_u32] != InvalidValue) {
                    v = slot_single_val[in.imm_u32];
                    continue;
                }
                break;
            }
            return -1;
        };

        // Find one inlineable Call site, splice, and restart scan for this round.
        for (BlockId bid = 0; bid < static_cast<BlockId>(caller.blocks.size()) && !round_inlined; ++bid) {
            for (size_t pos = 0; pos < caller.blocks[bid].insts.size(); ++pos) {
                const ValueId call_vid = caller.blocks[bid].insts[pos];
                const Inst call_copy = caller.inst(call_vid);
                if (call_copy.op != Op::Call || call_copy.operands.empty()) {
                    continue;
                }
                const uint32_t argc = static_cast<uint32_t>(call_copy.operands.size() - 1);
                const int64_t resolved = resolve_callee(call_copy.operands[0]);
                if (resolved < 0) {
                    continue;
                }
                const uint32_t callee_fidx = static_cast<uint32_t>(resolved);
                Func callee_ir;
                if (!is_callee_inlineable(callee_fidx, argc, callee_ir)) {
                    continue;
                }

                // Determine which callee parameters are mutated inside callee_ir.
                std::vector<bool> param_written(callee_ir.num_params, false);
                for (const Inst &ci : callee_ir.insts) {
                    switch (ci.op) {
                        case Op::StoreSlot:
                        case Op::StoreImmSlot:
                        case Op::StoreBImmSlot:
                        case Op::StoreNSlot:
                        case Op::StoreCSlot:
                        case Op::CopySlot:
                        case Op::StrAppendSlot:
                            if (ci.imm_u32 < callee_ir.num_params) {
                                param_written[ci.imm_u32] = true;
                            }
                            break;
                        default:
                            break;
                    }
                }

                // Decide the parameter binding strategy
                // - Read-only param whose arg is a caller LoadSlot(cs) or immutable LoadGlobal(gs):
                //      substitute LoadSlot(p) directly with a fresh LoadSlot(cs) / LoadGlobal(gs)
                //      so IntArray analysis, header hoisting, and nested closure inlining see it!
                // - Otherwise, bind to a fresh local slot in caller.
                enum class ParamBind {
                    Slot,
                    CallerSlot,
                    ImmutableGlobal
                };
                std::vector<ParamBind> pbind(callee_ir.num_params, ParamBind::Slot);
                std::vector<uint32_t> pbind_idx(callee_ir.num_params, 0);
                std::vector<uint32_t> slot_map(callee_ir.num_slots, UINT32_MAX);

                for (uint32_t p = 0; p < callee_ir.num_params; ++p) {
                    const ValueId arg_v = call_copy.operands[1 + p];
                    const Inst &arg_in = caller.inst(arg_v);
                    if (!param_written[p] && arg_in.op == Op::LoadSlot && arg_in.imm_u32 < caller.num_slots) {
                        pbind[p] = ParamBind::CallerSlot;
                        pbind_idx[p] = arg_in.imm_u32;
                    } else if (!param_written[p] && arg_in.op == Op::LoadGlobal && immutable_global_funcs.count(arg_in.imm_u32)) {
                        pbind[p] = ParamBind::ImmutableGlobal;
                        pbind_idx[p] = arg_in.imm_u32;
                    } else {
                        slot_map[p] = caller.num_slots++;
                    }
                }
                for (uint32_t s = callee_ir.num_params; s < callee_ir.num_slots; ++s) {
                    slot_map[s] = caller.num_slots++;
                }
                if (caller.captured_local_slots.size() < caller.num_slots) {
                    caller.captured_local_slots.resize(caller.num_slots, 0);
                }

                const size_t call_pc = call_copy.bytecode_pc;
                const bool single_block = (callee_ir.blocks.size() == 1);

                // Multi-block inlining splits `caller.blocks[bid]` at `pos`.
                // Both ir_emit_reg and ir_emit_stack require the operand stack
                // to be empty at block boundaries, so reject multi-block inlining
                // if any value produced earlier in this block (other than this
                // call's own operands) is still live after `call_vid`.
                if (!single_block) {
                    const auto &binsts = caller.blocks[bid].insts;
                    std::unordered_set<ValueId> prefix_defs;
                    prefix_defs.reserve(pos);
                    for (size_t k = 0; k < pos; ++k) {
                        ValueId pv = binsts[k];
                        if (caller.inst(pv).result != InvalidValue) {
                            prefix_defs.insert(pv);
                        }
                    }
                    // Any value used in 0..pos-1 is consumed before the call (except Dup/StoreSlot
                    // peek, which are still consumed before the call if no later use exists).
                    // Check if any prefix_def is referenced by suffix instructions, terminator, or other blocks.
                    bool has_live_across = false;
                    for (size_t k = pos + 1; k < binsts.size() && !has_live_across; ++k) {
                        for (ValueId op : caller.inst(binsts[k]).operands) {
                            if (prefix_defs.count(op)) {
                                has_live_across = true;
                                break;
                            }
                        }
                    }
                    if (!has_live_across && caller.blocks[bid].terminator != InvalidValue) {
                        for (ValueId op : caller.inst(caller.blocks[bid].terminator).operands) {
                            if (prefix_defs.count(op)) {
                                has_live_across = true;
                                break;
                            }
                        }
                    }
                    if (!has_live_across) {
                        for (BlockId ob = 0; ob < static_cast<BlockId>(caller.blocks.size()) && !has_live_across; ++ob) {
                            if (ob == bid) {
                                continue;
                            }
                            for (ValueId pv : caller.blocks[ob].phis) {
                                for (ValueId op : caller.inst(pv).operands) {
                                    if (prefix_defs.count(op)) {
                                        has_live_across = true;
                                        break;
                                    }
                                }
                                if (has_live_across) {
                                    break;
                                }
                            }
                            for (ValueId iv : caller.blocks[ob].insts) {
                                for (ValueId op : caller.inst(iv).operands) {
                                    if (prefix_defs.count(op)) {
                                        has_live_across = true;
                                        break;
                                    }
                                }
                                if (has_live_across) {
                                    break;
                                }
                            }
                            if (!has_live_across && caller.blocks[ob].terminator != InvalidValue) {
                                for (ValueId op : caller.inst(caller.blocks[ob].terminator).operands) {
                                    if (prefix_defs.count(op)) {
                                        has_live_across = true;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    if (has_live_across) {
                        continue;
                    }
                }

                auto emit_cloned_inst = [&](const Inst &src, const std::vector<ValueId> &vmap) -> ValueId {
                    Inst dst = src;
                    dst.result = InvalidValue;
                    dst.bytecode_pc = call_pc;
                    dst.type = Ty::Unknown;
                    dst.proven_int48 = false;
                    dst.proven_inbounds = false;
                    dst.proven_array_receiver = false;
                    for (ValueId &op : dst.operands) {
                        if (op != InvalidValue) {
                            op = vmap[op];
                        }
                    }
                    // Remap slot references.
                    if (dst.op == Op::LoadSlot && dst.imm_u32 < callee_ir.num_params) {
                        if (pbind[dst.imm_u32] == ParamBind::CallerSlot) {
                            dst.imm_u32 = pbind_idx[dst.imm_u32];
                        } else if (pbind[dst.imm_u32] == ParamBind::ImmutableGlobal) {
                            dst.op = Op::LoadGlobal;
                            dst.imm_u32 = pbind_idx[dst.imm_u32];
                        } else {
                            dst.imm_u32 = slot_map[dst.imm_u32];
                        }
                    } else if (dst.op == Op::LoadSlot || dst.op == Op::StoreSlot || dst.op == Op::StoreImmSlot || dst.op == Op::StoreBImmSlot ||
                               dst.op == Op::StoreNSlot || dst.op == Op::StrAppendSlot) {
                        dst.imm_u32 = slot_map[dst.imm_u32];
                    } else if (dst.op == Op::CopySlot) {
                        uint32_t src_s = static_cast<uint32_t>(dst.imm_int);
                        dst.imm_u32 = slot_map[dst.imm_u32];
                        if (src_s < callee_ir.num_params && pbind[src_s] == ParamBind::CallerSlot) {
                            dst.imm_int = static_cast<int64_t>(pbind_idx[src_s]);
                        } else if (src_s < callee_ir.num_params && pbind[src_s] == ParamBind::ImmutableGlobal) {
                            // Materialize global load + store.
                            Inst lg;
                            lg.op = Op::LoadGlobal;
                            lg.imm_u32 = pbind_idx[src_s];
                            lg.bytecode_pc = call_pc;
                            ValueId lg_id = caller.add_inst(std::move(lg));
                            // Cannot emit two instructions from helper, handled below by falling back.
                            dst.op = Op::StoreSlot;
                            dst.operands = {lg_id};
                        } else {
                            dst.imm_int = static_cast<int64_t>(slot_map[src_s]);
                        }
                    }
                    return caller.add_inst(std::move(dst));
                };

                // Build init instructions for slot bound params, popping all call
                // operands in stack order so both register tier and stack tier lowering stay balanced
                std::vector<ValueId> init_insts;
                for (int p = static_cast<int>(callee_ir.num_params) - 1; p >= 0; --p) {
                    const ValueId arg_v = call_copy.operands[1 + p];
                    if (pbind[p] == ParamBind::Slot) {
                        Inst st;
                        st.op = Op::StoreSlot;
                        st.imm_u32 = slot_map[p];
                        st.operands = {arg_v};
                        st.bytecode_pc = call_pc;
                        init_insts.push_back(caller.add_inst(std::move(st)));
                    }
                    Inst pop_arg;
                    pop_arg.op = Op::Pop;
                    pop_arg.operands = {arg_v};
                    pop_arg.bytecode_pc = call_pc;
                    init_insts.push_back(caller.add_inst(std::move(pop_arg)));
                }
                {
                    Inst pop_callee;
                    pop_callee.op = Op::Pop;
                    pop_callee.operands = {call_copy.operands[0]};
                    pop_callee.bytecode_pc = call_pc;
                    init_insts.push_back(caller.add_inst(std::move(pop_callee)));
                }

                if (single_block) {
                    const Block &cb = callee_ir.blocks[callee_ir.entry];
                    if (cb.terminator == InvalidValue || callee_ir.inst(cb.terminator).op != Op::Return) {
                        continue;
                    }
                    std::vector<ValueId> vmap(callee_ir.insts.size(), InvalidValue);
                    std::vector<ValueId> spliced = std::move(init_insts);
                    for (ValueId cv : cb.insts) {
                        ValueId nv = emit_cloned_inst(callee_ir.inst(cv), vmap);
                        vmap[cv] = nv;
                        spliced.push_back(nv);
                    }
                    const Inst &ret = callee_ir.inst(cb.terminator);
                    ValueId ret_val = InvalidValue;
                    if (!ret.operands.empty() && ret.operands[0] != InvalidValue) {
                        ret_val = vmap[ret.operands[0]];
                    } else {
                        Inst nc;
                        nc.op = Op::NConst;
                        nc.bytecode_pc = call_pc;
                        ret_val = caller.add_inst(std::move(nc));
                        spliced.push_back(ret_val);
                    }
                    // Replace call_vid in caller.blocks[bid].insts with spliced.
                    auto &binsts = caller.blocks[bid].insts;
                    std::vector<ValueId> rebuilt;
                    rebuilt.reserve(binsts.size() - 1 + spliced.size());
                    rebuilt.insert(rebuilt.end(), binsts.begin(), binsts.begin() + pos);
                    rebuilt.insert(rebuilt.end(), spliced.begin(), spliced.end());
                    rebuilt.insert(rebuilt.end(), binsts.begin() + pos + 1, binsts.end());
                    binsts = std::move(rebuilt);
                    replace_all_uses(caller, call_vid, ret_val);
                } else {
                    // Multi-block splice: split caller.blocks[bid] into prefix + cont.
                    const uint32_t ret_slot = caller.num_slots++;
                    if (caller.captured_local_slots.size() < caller.num_slots) {
                        caller.captured_local_slots.resize(caller.num_slots, 0);
                    }

                    BlockId cont_bid = caller.add_block(call_pc);
                    {
                        auto &binsts = caller.blocks[bid].insts;
                        std::vector<ValueId> suffix(binsts.begin() + pos + 1, binsts.end());
                        binsts.resize(pos);
                        binsts.insert(binsts.end(), init_insts.begin(), init_insts.end());

                        Inst ld_ret;
                        ld_ret.op = Op::LoadSlot;
                        ld_ret.imm_u32 = ret_slot;
                        ld_ret.bytecode_pc = call_pc;
                        ValueId res_val = caller.add_inst(std::move(ld_ret));

                        caller.blocks[cont_bid].insts.push_back(res_val);
                        caller.blocks[cont_bid].insts.insert(caller.blocks[cont_bid].insts.end(), suffix.begin(), suffix.end());
                        caller.blocks[cont_bid].terminator = caller.blocks[bid].terminator;
                        replace_all_uses(caller, call_vid, res_val);
                    }

                    // Allocate cloned blocks for callee_ir.
                    std::vector<BlockId> bmap(callee_ir.blocks.size(), InvalidBlock);
                    for (size_t i = 0; i < callee_ir.blocks.size(); ++i) {
                        bmap[i] = caller.add_block(call_pc);
                    }
                    // Jump from caller prefix block to callee entry.
                    {
                        Inst jmp;
                        jmp.op = Op::Jump;
                        jmp.target0 = bmap[callee_ir.entry];
                        jmp.bytecode_pc = call_pc;
                        caller.blocks[bid].terminator = caller.add_inst(std::move(jmp));
                    }

                    // Clone instructions (and Phis) across all blocks, then remap
                    // all operands in a second pass once vmap is fully populated
                    // (immune to non-topological block ordering).
                    std::vector<ValueId> vmap(callee_ir.insts.size(), InvalidValue);
                    std::vector<ValueId> all_cloned;
                    for (size_t i = 0; i < callee_ir.blocks.size(); ++i) {
                        const Block &cb = callee_ir.blocks[i];
                        const BlockId dst_bid = bmap[i];
                        for (ValueId cp : cb.phis) {
                            Inst phi = callee_ir.inst(cp);
                            phi.result = InvalidValue;
                            phi.bytecode_pc = call_pc;
                            phi.type = Ty::Unknown;
                            ValueId np = caller.add_inst(std::move(phi));
                            vmap[cp] = np;
                            caller.blocks[dst_bid].phis.push_back(np);
                            all_cloned.push_back(np);
                        }
                        for (ValueId cv : cb.insts) {
                            Inst dst = callee_ir.inst(cv);
                            dst.result = InvalidValue;
                            dst.bytecode_pc = call_pc;
                            dst.type = Ty::Unknown;
                            dst.proven_int48 = false;
                            dst.proven_inbounds = false;
                            dst.proven_array_receiver = false;
                            if (dst.op == Op::LoadSlot && dst.imm_u32 < callee_ir.num_params) {
                                if (pbind[dst.imm_u32] == ParamBind::CallerSlot) {
                                    dst.imm_u32 = pbind_idx[dst.imm_u32];
                                } else if (pbind[dst.imm_u32] == ParamBind::ImmutableGlobal) {
                                    dst.op = Op::LoadGlobal;
                                    dst.imm_u32 = pbind_idx[dst.imm_u32];
                                } else {
                                    dst.imm_u32 = slot_map[dst.imm_u32];
                                }
                            } else if (dst.op == Op::LoadSlot || dst.op == Op::StoreSlot || dst.op == Op::StoreImmSlot || dst.op == Op::StoreBImmSlot ||
                                       dst.op == Op::StoreNSlot || dst.op == Op::StrAppendSlot) {
                                dst.imm_u32 = slot_map[dst.imm_u32];
                            } else if (dst.op == Op::CopySlot) {
                                uint32_t src_s = static_cast<uint32_t>(dst.imm_int);
                                dst.imm_u32 = slot_map[dst.imm_u32];
                                if (src_s < callee_ir.num_params && pbind[src_s] == ParamBind::CallerSlot) {
                                    dst.imm_int = static_cast<int64_t>(pbind_idx[src_s]);
                                } else {
                                    dst.imm_int = static_cast<int64_t>(slot_map[src_s]);
                                }
                            }
                            ValueId nv = caller.add_inst(std::move(dst));
                            vmap[cv] = nv;
                            caller.blocks[dst_bid].insts.push_back(nv);
                            all_cloned.push_back(nv);
                        }
                    }
                    for (ValueId nv : all_cloned) {
                        for (ValueId &op : caller.inst(nv).operands) {
                            if (op != InvalidValue) {
                                op = vmap[op];
                            }
                        }
                    }
                    for (size_t i = 0; i < callee_ir.blocks.size(); ++i) {
                        const Block &cb = callee_ir.blocks[i];
                        const BlockId dst_bid = bmap[i];
                        if (cb.terminator == InvalidValue) {
                            continue;
                        }
                        const Inst &ct = callee_ir.inst(cb.terminator);
                        if (ct.op == Op::Return) {
                            ValueId rv = InvalidValue;
                            if (!ct.operands.empty() && ct.operands[0] != InvalidValue) {
                                rv = vmap[ct.operands[0]];
                            } else {
                                Inst nc;
                                nc.op = Op::NConst;
                                nc.bytecode_pc = call_pc;
                                rv = caller.add_inst(std::move(nc));
                                caller.blocks[dst_bid].insts.push_back(rv);
                            }
                            Inst st;
                            st.op = Op::StoreSlot;
                            st.imm_u32 = ret_slot;
                            st.operands = {rv};
                            st.bytecode_pc = call_pc;
                            caller.blocks[dst_bid].insts.push_back(caller.add_inst(std::move(st)));

                            Inst pop_rv;
                            pop_rv.op = Op::Pop;
                            pop_rv.operands = {rv};
                            pop_rv.bytecode_pc = call_pc;
                            caller.blocks[dst_bid].insts.push_back(caller.add_inst(std::move(pop_rv)));

                            Inst jmp;
                            jmp.op = Op::Jump;
                            jmp.target0 = cont_bid;
                            jmp.bytecode_pc = call_pc;
                            caller.blocks[dst_bid].terminator = caller.add_inst(std::move(jmp));
                        } else {
                            Inst dt = ct;
                            dt.result = InvalidValue;
                            dt.bytecode_pc = call_pc;
                            for (ValueId &op : dt.operands) {
                                if (op != InvalidValue) {
                                    op = vmap[op];
                                }
                            }
                            if (dt.target0 != InvalidBlock) {
                                dt.target0 = bmap[dt.target0];
                            }
                            if (dt.target1 != InvalidBlock) {
                                dt.target1 = bmap[dt.target1];
                            }
                            caller.blocks[dst_bid].terminator = caller.add_inst(std::move(dt));
                        }
                    }

                    // Update CFG edges while preserving predecessor order on both existing
                    // caller blocks and cloned callee blocks (required for Phi nodes).
                    caller.blocks[cont_bid].succs = caller.blocks[bid].succs;
                    for (BlockId succ : caller.blocks[cont_bid].succs) {
                        for (BlockId &p : caller.blocks[succ].preds) {
                            if (p == bid) {
                                p = cont_bid;
                            }
                        }
                    }
                    caller.blocks[bid].succs = {bmap[callee_ir.entry]};
                    caller.blocks[bmap[callee_ir.entry]].preds.push_back(bid);
                    for (size_t i = 0; i < callee_ir.blocks.size(); ++i) {
                        const Block &cb = callee_ir.blocks[i];
                        const BlockId dst_bid = bmap[i];
                        for (BlockId p : cb.preds) {
                            caller.blocks[dst_bid].preds.push_back(bmap[p]);
                        }
                        const ValueId term_id = caller.blocks[dst_bid].terminator;
                        if (term_id == InvalidValue) {
                            continue;
                        }
                        const Inst &term = caller.inst(term_id);
                        if (term.op == Op::Jump && term.target0 != InvalidBlock) {
                            caller.blocks[dst_bid].succs.push_back(term.target0);
                            if (term.target0 == cont_bid) {
                                caller.blocks[cont_bid].preds.push_back(dst_bid);
                            }
                        } else if (term.op == Op::Branch) {
                            if (term.target0 != InvalidBlock) {
                                caller.blocks[dst_bid].succs.push_back(term.target0);
                            }
                            if (term.target1 != InvalidBlock) {
                                caller.blocks[dst_bid].succs.push_back(term.target1);
                            }
                        }
                    }
                }

                any_inlined = true;
                round_inlined = true;
                --inline_budget;
                break;
            }
        }
        if (!round_inlined) {
            break;
        }
    }

    if (any_inlined) {
        sort_blocks_rpo(caller);
        // propagate read-only slot copies created by inlining
        // so array and range analyses see the underlying local slot
        auto is_self_check = [&](const Inst &in) -> bool {
            if (in.op != Op::StoreSlot || in.operands.size() != 1) {
                return false;
            }
            const Inst &v = caller.inst(in.operands[0]);
            if (v.op != Op::CheckType || v.operands.size() != 1) {
                return false;
            }
            const Inst &ld = caller.inst(v.operands[0]);
            return ld.op == Op::LoadSlot && ld.imm_u32 == in.imm_u32;
        };
        std::vector<int> wcount(caller.num_slots, 0);
        std::vector<ValueId> wval(caller.num_slots, InvalidValue);
        for (const Block &b : caller.blocks) {
            for (ValueId vid : b.insts) {
                const Inst &in = caller.inst(vid);
                if (in.imm_u32 >= caller.num_slots) {
                    continue;
                }
                switch (in.op) {
                    case Op::StoreSlot:
                        if (is_self_check(in)) {
                            break;
                        }
                        wcount[in.imm_u32]++;
                        wval[in.imm_u32] = in.operands.empty() ? InvalidValue : in.operands[0];
                        break;
                    case Op::StoreImmSlot:
                    case Op::StoreBImmSlot:
                    case Op::StoreNSlot:
                    case Op::StoreCSlot:
                    case Op::CopySlot:
                    case Op::StrAppendSlot:
                        wcount[in.imm_u32]++;
                        wval[in.imm_u32] = InvalidValue;
                        break;
                    default:
                        break;
                }
            }
        }
        auto is_uncap = [&](uint32_t s) { return s < caller.num_slots && (s >= caller.captured_local_slots.size() || !caller.captured_local_slots[s]); };
        std::vector<uint32_t> alias(caller.num_slots, UINT32_MAX);
        for (uint32_t dst = caller.num_params; dst < caller.num_slots; ++dst) {
            if (wcount[dst] != 1 || wval[dst] == InvalidValue || !is_uncap(dst)) {
                continue;
            }
            ValueId v = wval[dst];
            for (int d = 0; d < 4 && v != InvalidValue; ++d) {
                const Inst &vi = caller.inst(v);
                if ((vi.op == Op::Dup || vi.op == Op::CheckType) && !vi.operands.empty()) {
                    v = vi.operands[0];
                    continue;
                }
                break;
            }
            if (v == InvalidValue) {
                continue;
            }
            const Inst &src_in = caller.inst(v);
            if (src_in.op == Op::LoadSlot && src_in.imm_u32 != dst && is_uncap(src_in.imm_u32) && wcount[src_in.imm_u32] == 1) {
                alias[dst] = src_in.imm_u32;
            }
        }
        // rewrite LoadSlot targets unless inside a self-check store
        for (Inst &in : caller.insts) {
            if (in.op == Op::LoadSlot && in.imm_u32 < alias.size() && alias[in.imm_u32] != UINT32_MAX) {
                uint32_t target = alias[in.imm_u32];
                for (int d = 0; d < 4 && target < alias.size() && alias[target] != UINT32_MAX; ++d) {
                    target = alias[target];
                }
                in.imm_u32 = target;
            }
        }
    }
    return any_inlined;
}

StringSlots analyze_string_slots(const Func &f, const nari::bytecode::Chunk &chunk) {
    StringSlots out;
    if (!f.meta || f.num_slots == 0) {
        return out;
    }
    auto is_string_const = [&](uint32_t cidx) -> bool {
        return cidx < f.meta->constants.size() && f.meta->constants[cidx].type == nari::bytecode::Constant::Type::STRING;
    };

    std::vector<uint8_t> has_write(f.num_slots, 0);
    std::vector<uint8_t> bad(f.num_slots, 0);
    for (uint32_t s = 0; s < f.num_params && s < f.num_slots; ++s) {
        bad[s] = 1;
    }
    for (uint32_t s = 0; s < f.captured_local_slots.size() && s < f.num_slots; ++s) {
        if (f.captured_local_slots[s]) {
            bad[s] = 1;
        }
    }

    auto is_str_value = [&](ValueId v) -> bool {
        if (v < 0 || static_cast<size_t>(v) >= f.insts.size()) {
            return false;
        }
        const Inst &in = f.inst(v);
        switch (in.op) {
            case Op::StrConcat:
            case Op::StrConcatN:
            case Op::FormatValue:
            case Op::StrAppendSlot:
                return true;
            case Op::LoadConst:
                return is_string_const(in.imm_u32);
            case Op::LoadSlot:
                return in.imm_u32 < f.num_slots && !bad[in.imm_u32] && has_write[in.imm_u32];
            case Op::Dup:
                return !in.operands.empty() && in.operands[0] >= 0 && f.inst(in.operands[0]).op == Op::StrConcat;
            default:
                return false;
        }
    };

    for (int iter = 0; iter < 4; ++iter) {
        bool changed = false;
        for (const Block &b : f.blocks) {
            for (ValueId vid : b.insts) {
                const Inst &in = f.inst(vid);
                switch (in.op) {
                    case Op::StoreSlot:
                        if (in.imm_u32 < f.num_slots) {
                            has_write[in.imm_u32] = 1;
                            if (in.operands.empty() || !is_str_value(in.operands[0])) {
                                if (!bad[in.imm_u32]) {
                                    bad[in.imm_u32] = 1;
                                    changed = true;
                                }
                            }
                        }
                        break;
                    case Op::StoreCSlot:
                        if (in.imm_u32 < f.num_slots) {
                            has_write[in.imm_u32] = 1;
                            if (!is_string_const(static_cast<uint32_t>(in.imm_int))) {
                                if (!bad[in.imm_u32]) {
                                    bad[in.imm_u32] = 1;
                                    changed = true;
                                }
                            }
                        }
                        break;
                    case Op::StrAppendSlot:
                        if (in.imm_u32 < f.num_slots) {
                            has_write[in.imm_u32] = 1;
                        }
                        break;
                    case Op::StoreImmSlot:
                    case Op::StoreBImmSlot:
                    case Op::StoreNSlot:
                    case Op::CopySlot:
                        if (in.imm_u32 < f.num_slots) {
                            has_write[in.imm_u32] = 1;
                            if (!bad[in.imm_u32]) {
                                bad[in.imm_u32] = 1;
                                changed = true;
                            }
                        }
                        break;
                    default:
                        break;
                }
            }
        }
        if (!changed) {
            break;
        }
    }

    for (uint32_t s = 0; s < f.num_slots; ++s) {
        if (has_write[s] && !bad[s]) {
            out.insert(s);
        }
    }
    return out;
}

void mark_bounded_mod_arith(
    Func &f, const GlobalIntMap &global_const_ints, uint32_t char_code_at_name_idx, const IntArraySlots *int_arr_slots, uint32_t push_method_name_idx
) {
    static constexpr int64_t kInt48Max = (int64_t{1} << 47) - 1;
    static constexpr int64_t kUnknownBound = -1;
    const size_t n = f.insts.size();
    if (n == 0 || f.num_slots == 0) {
        return;
    }

    std::vector<int64_t> vbound(n, kUnknownBound);
    std::vector<int64_t> sbound(f.num_slots, kUnknownBound);
    std::vector<int64_t> abound(f.num_slots, kUnknownBound);

    auto const_val_of = [&](ValueId v) -> std::optional<int64_t> {
        if (v < 0 || static_cast<size_t>(v) >= n) {
            return std::nullopt;
        }
        const Inst &in = f.inst(v);
        if (in.op == Op::IConst) {
            return in.imm_int;
        }
        if (in.op == Op::LoadGlobal) {
            auto it = global_const_ints.find(in.imm_u32);
            if (it != global_const_ints.end()) {
                return it->second;
            }
        }
        return std::nullopt;
    };

    auto abs_i64 = [](int64_t x) -> int64_t {
        if (x == INT64_MIN) {
            return kInt48Max + 1;
        }
        return x < 0 ? -x : x;
    };

    // Seed constants.
    for (size_t i = 0; i < n; ++i) {
        const Inst &in = f.inst(static_cast<ValueId>(i));
        if (in.op == Op::IConst) {
            int64_t a = abs_i64(in.imm_int);
            if (a <= kInt48Max) {
                vbound[i] = a;
            }
        } else if (in.op == Op::LoadGlobal) {
            auto it = global_const_ints.find(in.imm_u32);
            if (it != global_const_ints.end()) {
                int64_t a = abs_i64(it->second);
                if (a <= kInt48Max) {
                    vbound[i] = a;
                }
            }
        } else if (in.op == Op::CallMethod && char_code_at_name_idx != UINT32_MAX && in.imm_u32 == char_code_at_name_idx && in.imm_int == 1 &&
                   in.type == Ty::Int48) {
            vbound[i] = 0x110000;
        }
    }

    // Iterate to fixpoint
    for (int round = 0; round < 6; ++round) {
        bool changed = false;

        // Value bounds from operands and slot bounds.
        for (size_t i = 0; i < n; ++i) {
            Inst &in = f.inst(static_cast<ValueId>(i));
            int64_t nb = vbound[i];
            switch (in.op) {
                case Op::LoadSlot:
                    if (in.imm_u32 < f.num_slots && sbound[in.imm_u32] != kUnknownBound) {
                        nb = sbound[in.imm_u32];
                    }
                    break;
                case Op::LoadIndex:
                    if (in.type == Ty::Int48 && in.operands.size() >= 1 && in.operands[0] >= 0) {
                        const Inst &arr = f.inst(in.operands[0]);
                        if (arr.op == Op::LoadSlot && arr.imm_u32 < f.num_slots && abound[arr.imm_u32] != kUnknownBound) {
                            nb = abound[arr.imm_u32];
                        }
                    }
                    break;
                case Op::Dup:
                case Op::CheckType:
                    if (!in.operands.empty() && in.operands[0] >= 0) {
                        nb = vbound[in.operands[0]];
                    }
                    break;
                case Op::DynMod:
                case Op::IMod:
                    if (in.operands.size() == 2) {
                        auto c = const_val_of(in.operands[1]);
                        if (c && *c != 0) {
                            int64_t a = abs_i64(*c) - 1;
                            if (a >= 0 && a <= kInt48Max) {
                                nb = (nb == kUnknownBound) ? a : std::min(nb, a);
                            }
                            if (in.op == Op::DynMod && !in.proven_int48 && in.operands[0] >= 0) {
                                const Inst &lhs = f.inst(in.operands[0]);
                                const bool safe_i64_op = (lhs.op == Op::IAdd || lhs.op == Op::DynAdd || lhs.op == Op::ISub || lhs.op == Op::DynSub) &&
                                                         lhs.operands.size() == 2 && f.inst(lhs.operands[0]).type == Ty::Int48 &&
                                                         f.inst(lhs.operands[1]).type == Ty::Int48;
                                bool safe_i64_mul = false;
                                if ((lhs.op == Op::IMul || lhs.op == Op::DynMul) && lhs.operands.size() == 2 && f.inst(lhs.operands[0]).type == Ty::Int48 &&
                                    f.inst(lhs.operands[1]).type == Ty::Int48) {
                                    auto c0 = const_val_of(lhs.operands[0]);
                                    auto c1 = const_val_of(lhs.operands[1]);
                                    safe_i64_mul = (c0 && abs_i64(*c0) <= 65535) || (c1 && abs_i64(*c1) <= 65535);
                                }
                                if ((safe_i64_op || safe_i64_mul) && abs_i64(*c) <= kInt48Max) {
                                    in.proven_int48 = true;
                                    in.type = Ty::Int48;
                                    changed = true;
                                }
                            }
                        }
                    }
                    break;
                case Op::DynMul:
                case Op::IMul:
                    if (in.operands.size() == 2 && in.operands[0] >= 0 && in.operands[1] >= 0) {
                        const Inst &a = f.inst(in.operands[0]);
                        const Inst &b = f.inst(in.operands[1]);
                        int64_t ba = vbound[in.operands[0]];
                        int64_t bb = vbound[in.operands[1]];
                        const bool a_int = (a.type == Ty::Int48 || a.type == Ty::Number);
                        const bool b_int = (b.type == Ty::Int48 || b.type == Ty::Number);
                        if (a_int && b_int && ba != kUnknownBound && bb != kUnknownBound) {
                            __int128 prod = static_cast<__int128>(ba) * static_cast<__int128>(bb);
                            if (prod <= kInt48Max) {
                                nb = static_cast<int64_t>(prod);
                                if (!in.proven_int48) {
                                    in.proven_int48 = true;
                                    in.type = Ty::Int48;
                                    changed = true;
                                }
                            }
                        }
                    }
                    break;
                case Op::DynAdd:
                case Op::IAdd:
                case Op::DynSub:
                case Op::ISub:
                    if (in.operands.size() == 2 && in.operands[0] >= 0 && in.operands[1] >= 0) {
                        const Inst &a = f.inst(in.operands[0]);
                        const Inst &b = f.inst(in.operands[1]);
                        int64_t ba = vbound[in.operands[0]];
                        int64_t bb = vbound[in.operands[1]];
                        const bool a_int = (a.type == Ty::Int48 || a.type == Ty::Number);
                        const bool b_int = (b.type == Ty::Int48 || b.type == Ty::Number);
                        if (a_int && b_int && ba != kUnknownBound && bb != kUnknownBound) {
                            __int128 sum = static_cast<__int128>(ba) + static_cast<__int128>(bb);
                            if (sum <= kInt48Max) {
                                nb = static_cast<int64_t>(sum);
                                if (!in.proven_int48) {
                                    in.proven_int48 = true;
                                    in.type = Ty::Int48;
                                    changed = true;
                                }
                            }
                        }
                    }
                    break;
                default:
                    break;
            }
            if (nb != vbound[i]) {
                vbound[i] = nb;
                changed = true;
            }
        }

        // Slot bounds = max over all writes to that slot (only if EVERY write is bounded).
        std::vector<int64_t> next_sbound(f.num_slots, kUnknownBound);
        std::vector<uint8_t> s_seen(f.num_slots, 0);
        std::vector<uint8_t> s_bad(f.num_slots, 0);
        for (uint32_t s = 0; s < f.num_params && s < f.num_slots; ++s) {
            s_bad[s] = 1;
        }
        for (uint32_t s = 0; s < f.captured_local_slots.size() && s < f.num_slots; ++s) {
            if (f.captured_local_slots[s]) {
                s_bad[s] = 1;
            }
        }
        for (const Block &b : f.blocks) {
            for (ValueId vid : b.insts) {
                const Inst &in = f.inst(vid);
                auto merge_slot = [&](uint32_t s, int64_t wb) {
                    if (s >= f.num_slots) {
                        return;
                    }
                    s_seen[s] = 1;
                    if (wb == kUnknownBound || wb > kInt48Max) {
                        s_bad[s] = 1;
                    } else if (!s_bad[s]) {
                        next_sbound[s] = (next_sbound[s] == kUnknownBound) ? wb : std::max(next_sbound[s], wb);
                    }
                };
                switch (in.op) {
                    case Op::StoreImmSlot:
                        merge_slot(in.imm_u32, abs_i64(in.imm_int));
                        break;
                    case Op::StoreSlot: {
                        if (!in.operands.empty() && in.operands[0] >= 0) {
                            // ignore self-check stores when updating mod bounds
                            const Inst &rhs = f.inst(in.operands[0]);
                            if (rhs.op == Op::CheckType && !rhs.operands.empty() && rhs.operands[0] >= 0) {
                                const Inst &inner = f.inst(rhs.operands[0]);
                                if (inner.op == Op::LoadSlot && inner.imm_u32 == in.imm_u32) {
                                    break;
                                }
                            }
                        }
                        merge_slot(in.imm_u32, (!in.operands.empty() && in.operands[0] >= 0) ? vbound[in.operands[0]] : kUnknownBound);
                        break;
                    }
                    case Op::CopySlot: {
                        uint32_t src = static_cast<uint32_t>(in.imm_int);
                        merge_slot(in.imm_u32, src < f.num_slots ? sbound[src] : kUnknownBound);
                        break;
                    }
                    case Op::StoreBImmSlot:
                    case Op::StoreNSlot:
                    case Op::StoreCSlot:
                    case Op::StrAppendSlot:
                        merge_slot(in.imm_u32, kUnknownBound);
                        break;
                    default:
                        break;
                }
            }
        }
        for (uint32_t s = 0; s < f.num_slots; ++s) {
            int64_t nb = (s_seen[s] && !s_bad[s]) ? next_sbound[s] : kUnknownBound;
            if (nb != sbound[s]) {
                sbound[s] = nb;
                changed = true;
            }
        }

        // Element bounds for proven int-array slots (from MakeArray / push / StoreIndex).
        if (int_arr_slots && !int_arr_slots->empty()) {
            std::vector<int64_t> next_abound(f.num_slots, kUnknownBound);
            std::vector<uint8_t> a_seen(f.num_slots, 0);
            std::vector<uint8_t> a_bad(f.num_slots, 0);
            auto merge_arr = [&](uint32_t s, int64_t eb) {
                if (s >= f.num_slots || !int_arr_slots->count(s)) {
                    return;
                }
                a_seen[s] = 1;
                if (eb == kUnknownBound || eb > kInt48Max) {
                    a_bad[s] = 1;
                } else if (!a_bad[s]) {
                    next_abound[s] = (next_abound[s] == kUnknownBound) ? eb : std::max(next_abound[s], eb);
                }
            };
            for (const Block &b : f.blocks) {
                for (ValueId vid : b.insts) {
                    const Inst &in = f.inst(vid);
                    if (in.op == Op::StoreSlot && in.imm_u32 < f.num_slots && int_arr_slots->count(in.imm_u32) && in.operands.size() == 1 &&
                        in.operands[0] >= 0) {
                        const Inst &rhs = f.inst(in.operands[0]);
                        if (rhs.op == Op::MakeArray) {
                            for (ValueId elem : rhs.operands) {
                                merge_arr(in.imm_u32, elem >= 0 ? vbound[elem] : kUnknownBound);
                            }
                        } else if (rhs.op == Op::LoadSlot && rhs.imm_u32 < f.num_slots && int_arr_slots->count(rhs.imm_u32)) {
                            merge_arr(in.imm_u32, abound[rhs.imm_u32]);
                        } else {
                            a_bad[in.imm_u32] = 1;
                        }
                    } else if (in.op == Op::CallMethod && push_method_name_idx != UINT32_MAX && in.imm_u32 == push_method_name_idx && in.imm_int == 1 &&
                               in.operands.size() == 2 && in.operands[0] >= 0 && in.operands[1] >= 0) {
                        const Inst &recv = f.inst(in.operands[0]);
                        if (recv.op == Op::LoadSlot) {
                            merge_arr(recv.imm_u32, vbound[in.operands[1]]);
                        }
                    } else if (in.op == Op::StoreIndex && in.operands.size() == 3 && in.operands[0] >= 0 && in.operands[2] >= 0) {
                        const Inst &recv = f.inst(in.operands[0]);
                        if (recv.op == Op::LoadSlot) {
                            merge_arr(recv.imm_u32, vbound[in.operands[2]]);
                        }
                    }
                }
            }
            for (uint32_t s = 0; s < f.num_slots; ++s) {
                int64_t nb = (a_seen[s] && !a_bad[s]) ? next_abound[s] : kUnknownBound;
                if (nb != abound[s]) {
                    abound[s] = nb;
                    changed = true;
                }
            }
        }
        if (!changed) {
            break;
        }
    }
}

void mark_bounded_count_arrays(Func &f, const IntArraySlots &filled_array_slots, uint32_t push_method_name_idx) {
    if (filled_array_slots.empty() || f.blocks.empty() || f.num_slots == 0) {
        return;
    }
    static constexpr int64_t kMaxCountBound = (int64_t{1} << 40);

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
        v = unwrap_dup(v);
        return v != InvalidValue && f.inst(v).op == Op::LoadSlot && f.inst(v).imm_u32 == s;
    };

    // map simple counted loop bodies to their trip count
    std::unordered_map<BlockId, int64_t> body_trip_count;
    for (const Block &hdr : f.blocks) {
        if (hdr.succs.size() != 2 || hdr.terminator == InvalidValue) {
            continue;
        }
        const Inst &tm = f.inst(hdr.terminator);
        if (tm.op != Op::Branch || tm.operands.size() != 1) {
            continue;
        }
        const Inst &cmp = f.inst(tm.operands[0]);
        if ((cmp.op != Op::ICmpLt && cmp.op != Op::DynCmpLt) || cmp.operands.size() != 2) {
            continue;
        }
        const Inst &cl = f.inst(cmp.operands[0]);
        const Inst &cr = f.inst(cmp.operands[1]);
        if (cl.op != Op::LoadSlot || cr.op != Op::IConst) {
            continue;
        }
        if (cr.imm_int <= 0 || cr.imm_int > 100000000LL) {
            continue;
        }
        const uint32_t ctr = cl.imm_u32;
        const BlockId body_id = hdr.succs[0];
        const Block &body = f.blocks[body_id];
        if (body.succs.size() != 1 || body.succs[0] != hdr.id) {
            continue;
        }
        bool has_init = false;
        int writes = 0;
        for (const Block &b : f.blocks) {
            for (ValueId vid : b.insts) {
                const Inst &in = f.inst(vid);
                const bool w =
                    ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot ||
                      in.op == Op::CopySlot || in.op == Op::StrAppendSlot) &&
                     in.imm_u32 == ctr);
                if (!w) {
                    continue;
                }
                writes++;
                if (in.op == Op::StoreImmSlot && in.imm_int == 0 && b.succs.size() == 1 && b.succs[0] == hdr.id) {
                    has_init = true;
                    continue;
                }
                if (b.id == body_id && in.op == Op::StoreSlot && in.operands.size() == 1) {
                    const Inst &add = f.inst(unwrap_dup(in.operands[0]));
                    if ((add.op == Op::IAdd || add.op == Op::DynAdd) && add.operands.size() == 2 && is_slot_load(add.operands[0], ctr) &&
                        f.inst(add.operands[1]).op == Op::IConst && f.inst(add.operands[1]).imm_int == 1) {
                        continue;
                    }
                }
                has_init = false;
                writes = -1000;
                break;
            }
            if (writes < 0) {
                break;
            }
        }
        if (has_init && writes == 2) {
            body_trip_count[body_id] = cr.imm_int;
        }
    }
    if (body_trip_count.empty()) {
        return;
    }

    for (uint32_t s : filled_array_slots) {
        if (s >= f.num_slots) {
            continue;
        }
        if (s < f.captured_local_slots.size() && f.captured_local_slots[s] != 0) {
            continue;
        }
        std::vector<ValueId> adds_to_mark;
        int64_t max_accum = 0;
        bool ok = true;
        for (const Block &b : f.blocks) {
            for (ValueId vid : b.insts) {
                const Inst &in = f.inst(vid);
                if (in.op == Op::CallMethod && !in.operands.empty() && is_slot_load(in.operands[0], s)) {
                    if (in.imm_u32 == push_method_name_idx && in.imm_int == 1 && in.operands.size() == 2) {
                        const Inst &av = f.inst(unwrap_dup(in.operands[1]));
                        if (av.op == Op::IConst && av.imm_int == 0) {
                            continue;
                        }
                    }
                    ok = false;
                    break;
                }
                if (in.op == Op::StoreIndex && in.operands.size() == 3 && is_slot_load(in.operands[0], s)) {
                    const ValueId rhs_id = unwrap_dup(in.operands[2]);
                    const Inst &rhs = f.inst(rhs_id);
                    if (rhs.op == Op::IConst && rhs.imm_int == 0) {
                        continue;
                    }
                    if ((rhs.op == Op::DynAdd || rhs.op == Op::IAdd) && rhs.operands.size() == 2) {
                        auto tit = body_trip_count.find(b.id);
                        if (tit == body_trip_count.end()) {
                            ok = false;
                            break;
                        }
                        const Inst &lhs_i = f.inst(unwrap_dup(rhs.operands[0]));
                        const Inst &c_i = f.inst(unwrap_dup(rhs.operands[1]));
                        if (lhs_i.op == Op::LoadIndex && lhs_i.proven_inbounds && lhs_i.operands.size() == 2 && is_slot_load(lhs_i.operands[0], s) &&
                            c_i.op == Op::IConst && c_i.imm_int >= 1 && c_i.imm_int <= 1024) {
                            const int64_t inc = tit->second * c_i.imm_int;
                            if (max_accum > kMaxCountBound - inc) {
                                ok = false;
                                break;
                            }
                            max_accum += inc;
                            adds_to_mark.push_back(rhs_id);
                            continue;
                        }
                    }
                    ok = false;
                    break;
                }
            }
            if (!ok) {
                break;
            }
        }
        if (ok && !adds_to_mark.empty()) {
            for (ValueId aid : adds_to_mark) {
                Inst &ain = f.inst(aid);
                ain.proven_int48 = true;
                ain.type = Ty::Int48;
            }
        }
    }
}

void mark_bounded_worklist_counters(Func &f, const IntArraySlots &filled_array_slots) {
    if (filled_array_slots.empty() || f.blocks.empty() || f.num_slots == 0) {
        return;
    }

    auto is_uncaptured_local = [&](const Func &fn, uint32_t s) -> bool {
        if (s < fn.num_params || s >= fn.num_slots) {
            return false;
        }
        return s >= fn.captured_local_slots.size() || fn.captured_local_slots[s] == 0;
    };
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
    auto slot_of_load = [&](ValueId v) -> uint32_t {
        v = unwrap_dup(v);
        if (v == InvalidValue || f.inst(v).op != Op::LoadSlot) {
            return UINT32_MAX;
        }
        return f.inst(v).imm_u32;
    };
    auto is_slot_add1 = [&](ValueId v, uint32_t s) -> bool {
        v = unwrap_dup(v);
        if (v == InvalidValue) {
            return false;
        }
        const Inst &in = f.inst(v);
        if ((in.op != Op::DynAdd && in.op != Op::IAdd) || in.operands.size() != 2) {
            return false;
        }
        if (slot_of_load(in.operands[0]) != s) {
            return false;
        }
        const Inst &rhs = f.inst(unwrap_dup(in.operands[1]));
        return rhs.op == Op::IConst && rhs.imm_int == 1;
    };

    for (const Block &hdr : f.blocks) {
        if (hdr.succs.size() != 2 || hdr.terminator == InvalidValue) {
            continue;
        }
        const Inst &tm = f.inst(hdr.terminator);
        if (tm.op != Op::Branch || tm.operands.size() != 1) {
            continue;
        }
        const Inst &cmp = f.inst(tm.operands[0]);
        if ((cmp.op != Op::DynCmpLt && cmp.op != Op::ICmpLt) || cmp.operands.size() != 2) {
            continue;
        }
        const uint32_t head_s = slot_of_load(cmp.operands[0]);
        const uint32_t tail_s = slot_of_load(cmp.operands[1]);
        if (head_s == UINT32_MAX || tail_s == UINT32_MAX || head_s == tail_s) {
            continue;
        }
        if (!is_uncaptured_local(f, head_s) || !is_uncaptured_local(f, tail_s)) {
            continue;
        }

        const BlockId body_id = hdr.succs[0];
        const BlockId exit_id = hdr.succs[1];

        // collect blocks inside the worklist loop reachable from body_id without exit_id
        std::unordered_set<BlockId> loop_blocks;
        std::vector<BlockId> wl = {body_id};
        loop_blocks.insert(body_id);
        while (!wl.empty()) {
            BlockId cur = wl.back();
            wl.pop_back();
            for (BlockId succ : f.blocks[cur].succs) {
                if (succ == hdr.id || succ == exit_id) {
                    continue;
                }
                if (loop_blocks.insert(succ).second) {
                    wl.push_back(succ);
                }
            }
        }
        if (loop_blocks.empty()) {
            continue;
        }

        // find the unique tail increment guarded by the visited marker check
        BlockId enq_id = InvalidBlock;
        ValueId tail_inc_id = InvalidValue;
        bool tail_ok = true;
        for (const Block &b : f.blocks) {
            for (ValueId vid : b.insts) {
                const Inst &in = f.inst(vid);
                const bool w =
                    ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot ||
                      in.op == Op::CopySlot || in.op == Op::StrAppendSlot) &&
                     in.imm_u32 == tail_s);
                if (!w) {
                    continue;
                }
                if (loop_blocks.count(b.id)) {
                    if (enq_id == InvalidBlock && in.op == Op::StoreSlot && in.operands.size() == 1 && is_slot_add1(in.operands[0], tail_s)) {
                        enq_id = b.id;
                        tail_inc_id = unwrap_dup(in.operands[0]);
                    } else {
                        tail_ok = false;
                        break;
                    }
                } else {
                    if (!(in.op == Op::StoreImmSlot && in.imm_int >= 0 && in.imm_int <= 1024)) {
                        tail_ok = false;
                        break;
                    }
                }
            }
            if (!tail_ok) {
                break;
            }
        }
        if (!tail_ok || enq_id == InvalidBlock) {
            continue;
        }

        // verify enq_id has one guarded predecessor that stores the visited marker
        const Block &enq = f.blocks[enq_id];
        if (enq.preds.size() != 1) {
            continue;
        }
        const Block &gblk = f.blocks[enq.preds[0]];
        if (gblk.terminator == InvalidValue || gblk.succs.size() != 2 || gblk.succs[0] != enq_id) {
            continue;
        }
        const Inst &gtm = f.inst(gblk.terminator);
        if (gtm.op != Op::Branch || gtm.operands.size() != 1) {
            continue;
        }
        const Inst &gcmp = f.inst(gtm.operands[0]);
        if ((gcmp.op != Op::DynCmpNe && gcmp.op != Op::DynStrictCmpNe) || gcmp.operands.size() != 2) {
            continue;
        }
        const Inst &li = f.inst(unwrap_dup(gcmp.operands[0]));
        if (li.op != Op::LoadIndex || li.operands.size() != 2) {
            continue;
        }
        const uint32_t vis_s = slot_of_load(li.operands[0]);
        const uint32_t v_s = slot_of_load(li.operands[1]);
        const uint32_t m_s = slot_of_load(gcmp.operands[1]);
        if (vis_s == UINT32_MAX || v_s == UINT32_MAX || m_s == UINT32_MAX) {
            continue;
        }
        if (!filled_array_slots.count(vis_s)) {
            continue;
        }

        bool marks_visited = false;
        bool vis_clean = true;
        bool marker_mutated = false;
        for (BlockId bid : loop_blocks) {
            for (ValueId vid : f.blocks[bid].insts) {
                const Inst &in = f.inst(vid);
                if (in.op == Op::StoreIndex && in.operands.size() == 3 && slot_of_load(in.operands[0]) == vis_s) {
                    if (bid == enq_id && slot_of_load(in.operands[1]) == v_s && slot_of_load(in.operands[2]) == m_s) {
                        marks_visited = true;
                    } else {
                        vis_clean = false;
                    }
                }
                if ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot ||
                     in.op == Op::CopySlot || in.op == Op::StrAppendSlot) &&
                    in.imm_u32 == m_s) {
                    marker_mutated = true;
                }
            }
        }
        if (!marks_visited || !vis_clean || marker_mutated) {
            continue;
        }

        // head_s starts at 0 and increments only in body_id
        ValueId head_inc_id = InvalidValue;
        bool head_ok = true;
        for (const Block &b : f.blocks) {
            for (ValueId vid : b.insts) {
                const Inst &in = f.inst(vid);
                const bool w =
                    ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot ||
                      in.op == Op::CopySlot || in.op == Op::StrAppendSlot) &&
                     in.imm_u32 == head_s);
                if (!w) {
                    continue;
                }
                if (loop_blocks.count(b.id)) {
                    if (b.id == body_id && head_inc_id == InvalidValue && in.op == Op::StoreSlot && in.operands.size() == 1 &&
                        is_slot_add1(in.operands[0], head_s)) {
                        head_inc_id = unwrap_dup(in.operands[0]);
                    } else {
                        head_ok = false;
                        break;
                    }
                } else {
                    if (!(in.op == Op::StoreImmSlot && in.imm_int == 0)) {
                        head_ok = false;
                        break;
                    }
                }
            }
            if (!head_ok) {
                break;
            }
        }
        if (!head_ok || head_inc_id == InvalidValue) {
            continue;
        }

        f.inst(tail_inc_id).proven_int48 = true;
        f.inst(tail_inc_id).type = Ty::Int48;
        f.inst(head_inc_id).proven_int48 = true;
        f.inst(head_inc_id).type = Ty::Int48;

        // also mark sibling counters initialized to 0 and incremented only in body_id
        for (uint32_t s = 0; s < f.num_slots; ++s) {
            if (s == head_s || s == tail_s || !is_uncaptured_local(f, s)) {
                continue;
            }
            ValueId sib_inc = InvalidValue;
            bool sib_init = false, sib_ok = true;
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
                    if (loop_blocks.count(b.id)) {
                        if (b.id == body_id && sib_inc == InvalidValue && in.op == Op::StoreSlot && in.operands.size() == 1 &&
                            is_slot_add1(in.operands[0], s)) {
                            sib_inc = unwrap_dup(in.operands[0]);
                        } else {
                            sib_ok = false;
                            break;
                        }
                    } else {
                        if (in.op == Op::StoreImmSlot && in.imm_int == 0) {
                            sib_init = true;
                        } else {
                            sib_ok = false;
                            break;
                        }
                    }
                }
                if (!sib_ok) {
                    break;
                }
            }
            if (sib_ok && sib_init && sib_inc != InvalidValue) {
                f.inst(sib_inc).proven_int48 = true;
                f.inst(sib_inc).type = Ty::Int48;
            }
        }
    }
}

} // namespace ir
} // namespace jit
} // namespace nari
#endif // !DISABLE_JIT
