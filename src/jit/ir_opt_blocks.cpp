// Block-level IR optimization passes
#ifndef DISABLE_JIT
#include "ir_opt_internal.h"

#include "ir_opt.h"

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
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace nari {
namespace jit {
namespace ir {

bool is_int(Ty t) {
    return t == Ty::Int48;
}
bool is_float(Ty t) {
    return t == Ty::Float;
}
bool numeric(Ty t) {
    return t == Ty::Int48 || t == Ty::Float || t == Ty::Number;
}

// Lattice join. Bottom is the identity (no info yet), Unknown is absorbing (top).
// Numeric types merge to Number rather than collapsing to Unknown
Ty join(Ty a, Ty b) {
    if (a == Ty::Bottom) {
        return b;
    }
    if (b == Ty::Bottom) {
        return a;
    }
    if (a == b) {
        return a;
    }
    if (numeric(a) && numeric(b)) {
        return Ty::Number;
    }
    return Ty::Unknown;
}

// Result type of an arithmetic Dyn op. A Bottom operand means it's not computable *yet*
Ty arith_type(Op op, Ty a, Ty b) {
    if (a == Ty::Bottom || b == Ty::Bottom) {
        return Ty::Bottom;
    }
    switch (op) {
        case Op::DynAdd:
        case Op::DynSub:
        case Op::DynMul:
        case Op::DynMod:
            if (is_int(a) && is_int(b)) {
                // Add/sub/mul can promote to float; modulo also yields a float
                // NaN when the divisor is zero, so it cannot be typed as Int48.
                return Ty::Number;
            }
            if ((is_float(a) || is_float(b)) && numeric(a) && numeric(b)) {
                return Ty::Float;
            }
            // Number is a boxed numeric result (for example an integer add that may overflow to float).
            // Keep subsequent numeric operations numeric, widening it to Unknown poisons loop counters and then
            // every float expression that depends on them
            return (numeric(a) && numeric(b)) ? Ty::Number : Ty::Unknown;
        case Op::DynDiv:
            if ((is_float(a) || is_float(b)) && numeric(a) && numeric(b)) {
                return Ty::Float;
            }
            return (numeric(a) && numeric(b)) ? Ty::Number : Ty::Unknown;
        default:
            return Ty::Unknown;
    }
}

static constexpr int64_t kInt48Max = (1LL << 47) - 1;
static constexpr int64_t kInt48Min = -(1LL << 47);

bool fits_int48_i64(int64_t v) {
    return v >= kInt48Min && v <= kInt48Max;
}

static bool multiply_fits_int48(int64_t a, int64_t b, int64_t &out) {
    if (!fits_int48_i64(a) || !fits_int48_i64(b)) {
        return false;
    }
    const uint64_t magnitude_a = a < 0 ? static_cast<uint64_t>(-a) : static_cast<uint64_t>(a);
    const uint64_t magnitude_b = b < 0 ? static_cast<uint64_t>(-b) : static_cast<uint64_t>(b);
    const uint64_t limit = (a < 0) != (b < 0) ? (uint64_t{1} << 47) : ((uint64_t{1} << 47) - 1);
    if (magnitude_b != 0 && magnitude_a > limit / magnitude_b) {
        return false;
    }
    out = a * b; // product is now proven to fit Int48, hence also int64_t
    return true;
}

static bool reaches_without(const Func &f, BlockId start, BlockId target, BlockId excluded, BlockId excluded2 = InvalidBlock) {
    if (start < 0 || static_cast<size_t>(start) >= f.blocks.size()) {
        return false;
    }
    if (start == target) {
        return true;
    }
    if (start == excluded || start == excluded2) {
        return false;
    }
    std::vector<uint8_t> seen(f.blocks.size());
    std::vector<BlockId> pending{start};
    while (!pending.empty()) {
        BlockId b = pending.back();
        pending.pop_back();
        if (b < 0 || static_cast<size_t>(b) >= seen.size() || seen[b]) {
            continue;
        }
        // Reaching the target counts even when target == excluded: the first
        // arrival at that block is the target itself, not a pass through it.
        if (b == target) {
            return true;
        }
        if (b == excluded || b == excluded2) {
            continue;
        }
        seen[b] = 1;
        for (BlockId next : f.blocks[b].succs) {
            pending.push_back(next);
        }
    }
    return false;
}

// True if every path from f.entry to `target` must go along the branch edge `guard -> taken`
static bool edge_dominates(const Func &f, BlockId guard, BlockId taken, BlockId other, BlockId target) {
    if (guard == InvalidBlock || taken == InvalidBlock || other == InvalidBlock || target == InvalidBlock) {
        return false;
    }
    if (taken == other || target == guard) {
        return false;
    }
    return !reaches_without(f, f.entry, target, guard) && !reaches_without(f, other, target, guard);
}

static inline bool is_slot_write_op(Op op) {
    return op == Op::StoreSlot || op == Op::StoreImmSlot || op == Op::StoreBImmSlot || op == Op::StoreNSlot || op == Op::StoreCSlot || op == Op::CopySlot;
}

static inline bool valid_value(const Func &f, ValueId id) {
    return id >= 0 && static_cast<size_t>(id) < f.insts.size();
}

static inline bool valid_block(const Func &f, BlockId id) {
    return id >= 0 && static_cast<size_t>(id) < f.blocks.size();
}

static inline bool is_uncaptured_local(const Func &f, uint32_t slot) {
    return slot < f.num_slots && slot >= f.num_params && (slot >= f.captured_local_slots.size() || !f.captured_local_slots[slot]);
}

static inline bool within_block_analysis_limits(const Func &f) {
    return f.entry != InvalidBlock && !f.blocks.empty() && f.num_slots <= 256 && f.blocks.size() <= 512 && f.insts.size() <= 4096;
}

static inline bool load_from_slot(const Func &f, ValueId value, uint32_t slot) {
    if (!valid_value(f, value)) {
        return false;
    }
    const Inst *source = &f.inst(value);
    if (source->op == Op::Dup && source->operands.size() == 1) {
        source = &f.inst(source->operands[0]);
    }
    return source->op == Op::LoadSlot && source->imm_u32 == slot;
}

static inline ValueId unwrap_dups(const Func &f, ValueId id) {
    for (int d = 0; d < 8 && valid_value(f, id); ++d) {
        const Inst &in = f.inst(id);
        if (in.op != Op::Dup || in.operands.size() != 1) {
            break;
        }
        id = in.operands[0];
    }
    return id;
}

struct SlotWriteSummary {
    ValueId id = InvalidValue;
    BlockId block = InvalidBlock;
    size_t position = 0;
    unsigned count = 0;
};

static inline bool is_self_check_store(const Func &f, const Inst &in) {
    if (in.op != Op::StoreSlot || in.operands.size() != 1 || !valid_value(f, in.operands[0])) {
        return false;
    }
    const Inst &val = f.inst(in.operands[0]);
    return val.op == Op::CheckType && val.operands.size() == 1 && load_from_slot(f, val.operands[0], in.imm_u32);
}

static std::vector<SlotWriteSummary> collect_slot_write_summaries(const Func &f) {
    std::vector<SlotWriteSummary> writes(f.num_slots);
    for (const Block &b : f.blocks) {
        for (size_t pos = 0; pos < b.insts.size(); ++pos) {
            const ValueId id = b.insts[pos];
            const Inst &in = f.inst(id);
            if (in.imm_u32 < writes.size() && is_slot_write_op(in.op) && !is_self_check_store(f, in)) {
                SlotWriteSummary &w = writes[in.imm_u32];
                w.id = id;
                w.block = b.id;
                w.position = pos;
                ++w.count;
            }
        }
    }
    return writes;
}

struct LocatedSlotWrite {
    BlockId block = InvalidBlock;
    size_t position = 0;
    ValueId id = InvalidValue;
};

static std::vector<std::vector<LocatedSlotWrite>> collect_all_slot_writes(const Func &f) {
    std::vector<std::vector<LocatedSlotWrite>> all_writes(f.num_slots);
    for (const Block &b : f.blocks) {
        for (size_t pos = 0; pos < b.insts.size(); ++pos) {
            const Inst &in = f.inst(b.insts[pos]);
            if (in.imm_u32 < all_writes.size() && is_slot_write_op(in.op) && !is_self_check_store(f, in)) {
                all_writes[in.imm_u32].push_back({b.id, pos, b.insts[pos]});
            }
        }
    }
    return all_writes;
}

static bool unwrap_branch_cmp(const Func &f, const Inst &branch, const Inst *&cmp, bool &inverted) {
    if (branch.op != Op::Branch || branch.operands.size() != 1) {
        return false;
    }
    cmp = &f.inst(branch.operands[0]);
    inverted = false;
    for (int depth = 0; depth < 8 && cmp->op == Op::Not && cmp->operands.size() == 1; ++depth) {
        cmp = &f.inst(cmp->operands[0]);
        inverted = !inverted;
    }
    return true;
}

static bool loads_dominated_by_block(const Func &f, const std::vector<BlockId> &loads, BlockId init_block) {
    for (BlockId load : loads) {
        if (load == init_block || reaches_without(f, f.entry, load, init_block)) {
            return false;
        }
    }
    return true;
}

static bool slot_loads_dominated_by_write(const Func &f, uint32_t slot, BlockId write_block, size_t write_pos) {
    for (const Block &b : f.blocks) {
        for (size_t pos = 0; pos < b.insts.size(); ++pos) {
            const Inst &in = f.inst(b.insts[pos]);
            if (in.op == Op::LoadSlot && in.imm_u32 == slot &&
                ((b.id == write_block && pos <= write_pos) || (b.id != write_block && reaches_without(f, f.entry, b.id, write_block)))) {
                return false;
            }
        }
    }
    return true;
}

static bool rechecks_guard(const Func &f, BlockId body_id, BlockId guard_id) {
    for (BlockId next : f.blocks[body_id].succs) {
        if (reaches_without(f, next, body_id, guard_id)) {
            return false;
        }
    }
    return true;
}

static size_t find_inst_pos(const Func &f, const Block &b, const Inst *target) {
    for (size_t pos = 0; pos < b.insts.size(); ++pos) {
        if (&f.inst(b.insts[pos]) == target) {
            return pos;
        }
    }
    return b.insts.size();
}

static bool slot_written_between(const Func &f, uint32_t slot, BlockId guard_id, size_t cmp_pos, BlockId taken, BlockId target_id, size_t target_pos) {
    for (const Block &wb : f.blocks) {
        for (size_t pos = 0; pos < wb.insts.size(); ++pos) {
            const Inst &w = f.inst(wb.insts[pos]);
            if (!is_slot_write_op(w.op) || w.imm_u32 != slot) {
                continue;
            }
            if (wb.id == guard_id) {
                if (pos >= cmp_pos) {
                    return true;
                }
            } else if (wb.id == target_id) {
                if (pos < target_pos) {
                    return true;
                }
            } else if (reaches_without(f, taken, wb.id, guard_id) && reaches_without(f, wb.id, target_id, guard_id)) {
                return true;
            }
        }
    }
    return false;
}

template <typename AllowFn>
static bool scan_private_array_uses(const Func &f, uint32_t slot, ValueId maker, const SlotWriteSummary &w, AllowFn &&allow_use) {
    auto is_ref = [&](ValueId value) {
        const Inst &source = f.inst(value);
        return value == maker || (source.op == Op::LoadSlot && source.imm_u32 == slot);
    };
    for (const Block &b : f.blocks) {
        for (ValueId phi_id : b.phis) {
            for (ValueId value : f.inst(phi_id).operands) {
                if (!valid_value(f, value) || is_ref(value)) {
                    return false;
                }
            }
        }
        for (size_t pos = 0; pos < b.insts.size(); ++pos) {
            const ValueId id = b.insts[pos];
            const Inst &in = f.inst(id);
            if (in.op == Op::LoadSlot && in.imm_u32 == slot && b.id == w.block && pos <= w.position) {
                return false;
            }
            for (size_t arg = 0; arg < in.operands.size(); ++arg) {
                const ValueId value = in.operands[arg];
                if (!valid_value(f, value)) {
                    return false;
                }
                if (!is_ref(value)) {
                    continue;
                }
                const bool binding = in.op == Op::StoreSlot && in.imm_u32 == slot && arg == 0 && value == maker;
                const bool discard = in.op == Op::Pop && arg == 0;
                if (!binding && !discard && !allow_use(b.id, id, in, arg)) {
                    return false;
                }
            }
        }
        if (b.terminator != InvalidValue) {
            for (ValueId value : f.inst(b.terminator).operands) {
                if (!valid_value(f, value) || is_ref(value)) {
                    return false;
                }
            }
        }
    }
    return true;
}

static bool match_zero_init_stride_counter(
    const Func &f,
    uint32_t counter,
    const Block &body,
    bool allow_store_iconst_zero,
    bool require_unit_stride,
    BlockId &init_block,
    size_t &increment_pos,
    int64_t &stride,
    ValueId tracked_id = InvalidValue,
    size_t *tracked_pos = nullptr
) {
    init_block = InvalidBlock;
    increment_pos = body.insts.size();
    stride = 0;
    if (tracked_pos) {
        *tracked_pos = body.insts.size();
    }
    for (const Block &b : f.blocks) {
        for (size_t pos = 0; pos < b.insts.size(); ++pos) {
            const ValueId id = b.insts[pos];
            const Inst &in = f.inst(id);
            if (tracked_pos && id == tracked_id) {
                *tracked_pos = pos;
            }
            if (in.imm_u32 != counter || !is_slot_write_op(in.op)) {
                continue;
            }
            if (in.op == Op::StoreImmSlot && in.imm_int == 0 && init_block == InvalidBlock && b.id != body.id) {
                init_block = b.id;
            } else if (in.op == Op::StoreSlot && in.operands.size() == 1 && b.id == body.id && increment_pos == body.insts.size()) {
                const Inst &add = f.inst(in.operands[0]);
                if (add.op != Op::DynAdd || add.operands.size() != 2 || !load_from_slot(f, add.operands[0], counter) ||
                    f.inst(add.operands[1]).op != Op::IConst || (require_unit_stride && f.inst(add.operands[1]).imm_int != 1)) {
                    return false;
                }
                stride = f.inst(add.operands[1]).imm_int;
                increment_pos = pos;
            } else if (allow_store_iconst_zero && in.op == Op::StoreSlot && in.operands.size() == 1 && f.inst(in.operands[0]).op == Op::IConst &&
                       f.inst(in.operands[0]).imm_int == 0 && init_block == InvalidBlock && b.id != body.id) {
                init_block = b.id;
            } else {
                return false;
            }
        }
    }
    return init_block != InvalidBlock && increment_pos < body.insts.size();
}

void mark_bounded_counter_adds(Func &f, const GlobalIntMap &global_ints, uint32_t length_method_name_idx, const IntArraySlots *known_array_slots) {
    if (!within_block_analysis_limits(f)) {
        return;
    }
    std::unordered_map<ValueId, int64_t> fresh_lengths;
    if (length_method_name_idx != UINT32_MAX) {
        for (const Block &b : f.blocks) {
            for (size_t pos = 0; pos < b.insts.size(); ++pos) {
                ValueId id = b.insts[pos];
                Inst &call = f.inst(id);
                if (call.op != Op::CallMethod || call.imm_u32 != length_method_name_idx || call.operands.size() != 1) {
                    continue;
                }
                ValueId array_id = call.operands[0];
                const Inst &array = f.inst(array_id);
                if (known_array_slots && !known_array_slots->empty() && array.op == Op::LoadSlot && known_array_slots->count(array.imm_u32)) {
                    call.proven_int48 = true;
                    fresh_lengths.emplace(id, int64_t{1} << 40);
                    continue;
                }
                if (array.op != Op::MakeArray) {
                    continue;
                }
                size_t source_pos = 0;
                while (source_pos < pos && b.insts[source_pos] != array_id) {
                    ++source_pos;
                }
                if (source_pos == pos) {
                    continue;
                }
                // The receiver is still the fresh array: between its creation
                // and length(), permit only binding it to a non-captured local.
                bool untouched = true;
                for (size_t i = source_pos + 1; i < pos; ++i) {
                    const Inst &between = f.inst(b.insts[i]);
                    if (between.op != Op::StoreSlot || between.operands.size() != 1 || between.operands[0] != array_id || between.imm_u32 >= f.num_slots ||
                        (between.imm_u32 < f.captured_local_slots.size() && f.captured_local_slots[between.imm_u32])) {
                        untouched = false;
                        break;
                    }
                }
                if (untouched) {
                    call.proven_int48 = true;
                    fresh_lengths.emplace(id, static_cast<int64_t>(array.imm_u32));
                }
            }
        }
    }
    std::vector<std::optional<int64_t>> fixed_lengths(f.num_slots);
    std::vector<unsigned> length_writes(f.num_slots, 0);
    for (const Block &b : f.blocks) {
        for (size_t pos = 0; pos < b.insts.size(); ++pos) {
            const Inst &in = f.inst(b.insts[pos]);
            if (in.imm_u32 >= f.num_slots) {
                continue;
            }
            if (is_slot_write_op(in.op)) {
                uint32_t slot = in.imm_u32;
                ++length_writes[slot];
                if (in.op != Op::StoreSlot || in.operands.size() != 1 || !is_uncaptured_local(f, slot)) {
                    continue;
                }
                auto length = fresh_lengths.find(in.operands[0]);
                if (length == fresh_lengths.end()) {
                    continue;
                }
                if (b.id != f.entry && !(known_array_slots && !known_array_slots->empty())) {
                    continue;
                }
                bool earlier_read = false;
                for (size_t i = 0; i < pos; ++i) {
                    const Inst &previous = f.inst(b.insts[i]);
                    earlier_read |= previous.op == Op::LoadSlot && previous.imm_u32 == slot;
                }
                if (!earlier_read) {
                    fixed_lengths[slot] = length->second;
                }
            }
        }
    }
    for (uint32_t slot = 0; slot < f.num_slots; ++slot) {
        if (length_writes[slot] != 1) {
            fixed_lengths[slot].reset();
        }
    }
    struct Increment {
        BlockId block;
        ValueId value;
        int64_t delta;
    };
    struct Candidate {
        bool bad = false;
        BlockId init_block = InvalidBlock;
        int64_t init_value = 0;
        int64_t max_value = 0;
        std::vector<Increment> increments;
        std::vector<BlockId> loads;
    };
    std::vector<Candidate> slots(f.num_slots);
    auto positive_test = [&](const Inst &branch, const Inst *&comparison, BlockId &true_target) {
        bool inverted = false;
        if (!unwrap_branch_cmp(f, branch, comparison, inverted)) {
            return false;
        }
        true_target = inverted ? branch.target1 : branch.target0;
        return true_target != InvalidBlock && (comparison->op == Op::DynCmpLt || comparison->op == Op::DynCmpLe);
    };
    for (const Block &b : f.blocks) {
        for (ValueId id : b.insts) {
            const Inst &in = f.inst(id);
            if (in.op == Op::LoadSlot && in.imm_u32 < slots.size()) {
                slots[in.imm_u32].loads.push_back(b.id);
            }
            if (in.imm_u32 >= slots.size()) {
                continue;
            }
            Candidate &c = slots[in.imm_u32];
            if (in.op == Op::StoreImmSlot || (in.op == Op::StoreSlot && in.operands.size() == 1 && f.inst(in.operands[0]).op == Op::IConst)) {
                const int64_t value = in.op == Op::StoreImmSlot ? in.imm_int : f.inst(in.operands[0]).imm_int;
                if (c.init_block != InvalidBlock || !fits_int48_i64(value)) {
                    c.bad = true;
                } else {
                    c.init_block = b.id;
                    c.init_value = value;
                    c.max_value = value;
                }
            } else if (in.op == Op::StoreSlot && in.operands.size() == 1) {
                ValueId value = in.operands[0];
                const Inst &add = f.inst(value);
                if (add.op != Op::DynAdd || add.operands.size() != 2 || !load_from_slot(f, add.operands[0], in.imm_u32) ||
                    f.inst(add.operands[1]).op != Op::IConst) {
                    c.bad = true;
                } else {
                    const int64_t delta = f.inst(add.operands[1]).imm_int;
                    if (delta <= 0 || delta > INT32_MAX) {
                        c.bad = true;
                    } else {
                        c.increments.push_back({b.id, value, delta});
                    }
                }
            } else if (in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot || in.op == Op::CopySlot) {
                c.bad = true;
            }
        }
    }
    struct Range {
        int64_t lo;
        int64_t hi;
    };
    std::vector<std::optional<Range>> slot_ranges(f.num_slots);
    for (uint32_t slot = 0; slot < slots.size(); ++slot) {
        Candidate &c = slots[slot];
        if (c.bad || c.init_block == InvalidBlock || c.increments.size() != 1 || !is_uncaptured_local(f, slot)) {
            continue;
        }
        // The initializer must execute before every read, including the loop
        // guard itself. Require strict block dominance for a simple proof.
        if (!loads_dominated_by_block(f, c.loads, c.init_block)) {
            continue;
        }
        bool safe = true;
        for (const Increment &inc : c.increments) {
            bool guarded = false;
            for (const Block &guard : f.blocks) {
                const Inst &branch = f.inst(guard.terminator);
                const Inst *cmp = nullptr;
                BlockId true_target = InvalidBlock;
                if (!positive_test(branch, cmp, true_target)) {
                    continue;
                }
                const BlockId false_target = true_target == branch.target0 ? branch.target1 : branch.target0;
                if (!edge_dominates(f, guard.id, true_target, false_target, inc.block)) {
                    continue;
                }
                if (cmp->operands.size() != 2 || !load_from_slot(f, cmp->operands[0], slot)) {
                    continue;
                }
                const Inst &limit_inst = f.inst(cmp->operands[1]);
                std::optional<int64_t> known_limit;
                if (limit_inst.op == Op::IConst) {
                    known_limit = limit_inst.imm_int;
                } else if (limit_inst.op == Op::LoadSlot && limit_inst.imm_u32 < fixed_lengths.size()) {
                    known_limit = fixed_lengths[limit_inst.imm_u32];
                }
                if (!known_limit) {
                    continue;
                }
                const int64_t limit = *known_limit;
                if (limit > kInt48Max - inc.delta) {
                    continue;
                }
                // Every repetition of this increment must recheck the guard.
                if (rechecks_guard(f, inc.block, guard.id)) {
                    guarded = true;
                    c.max_value = std::max(c.max_value, limit + inc.delta);
                    const int64_t span = limit - c.init_value + (cmp->op == Op::DynCmpLe ? 1 : 0);
                    if (span >= 0 && span <= 256 * inc.delta && !reaches_without(f, true_target, guard.id, inc.block, false_target) &&
                        !reaches_without(f, inc.block, c.init_block, false_target)) {
                        // Allow a max of 256 iters without a shutdown poll only when the loop body is a leaf, if not then cap at 16.
                        bool leaf_body = (span <= 16 * inc.delta);
                        if (!leaf_body) {
                            leaf_body = true;
                            std::vector<uint8_t> vis(f.blocks.size(), 0);
                            std::vector<BlockId> q{true_target};
                            while (!q.empty() && leaf_body) {
                                BlockId cur = q.back();
                                q.pop_back();
                                if (cur < 0 || static_cast<size_t>(cur) >= vis.size() || cur == guard.id || cur == false_target || vis[cur]) {
                                    continue;
                                }
                                vis[cur] = 1;
                                const Block &cb = f.blocks[cur];
                                for (ValueId vid : cb.insts) {
                                    const Op cop = f.inst(vid).op;
                                    if (cop == Op::Call || cop == Op::CallMethod || cop == Op::CallSpread) {
                                        leaf_body = false;
                                        break;
                                    }
                                }
                                for (BlockId succ : cb.succs) {
                                    if (succ >= 0 && static_cast<size_t>(succ) < vis.size() && succ != guard.id && f.blocks[succ].start_pc <= cb.start_pc) {
                                        leaf_body = false;
                                        break;
                                    }
                                    q.push_back(succ);
                                }
                            }
                        }
                        if (leaf_body) {
                            f.blocks[guard.id].short_bounded_loop = true;
                        }
                    }
                    break;
                }
            }
            if (!guarded) {
                safe = false;
                break;
            }
        }
        if (safe) {
            slot_ranges[slot] = Range{c.init_value, c.max_value};
            for (const Increment &inc : c.increments) {
                f.inst(inc.value).proven_int48 = true;
            }
        }
    }
    // Propagate conservative intervals through exprs built from bounded counters and immutable slots.
    // This proves grid indexes without assuming that arbitrary arith stays inside the tagged int range.
    std::function<std::optional<Range>(ValueId, unsigned)> range_of = [&](ValueId id, unsigned depth) -> std::optional<Range> {
        if (id < 0 || static_cast<size_t>(id) >= f.insts.size() || depth > 32) {
            return std::nullopt;
        }
        const Inst &in = f.inst(id);
        if (in.op == Op::IConst) {
            return fits_int48_i64(in.imm_int) ? std::optional<Range>(Range{in.imm_int, in.imm_int}) : std::nullopt;
        }
        if (in.op == Op::LoadSlot) {
            if (in.imm_u32 >= slot_ranges.size()) {
                return std::nullopt;
            }
            if (slot_ranges[in.imm_u32]) {
                return slot_ranges[in.imm_u32];
            }
            if (fixed_lengths[in.imm_u32]) {
                const int64_t n = *fixed_lengths[in.imm_u32];
                return Range{n, n};
            }
            return std::nullopt;
        }
        if (in.op == Op::CallMethod) {
            auto length = fresh_lengths.find(id);
            if (length != fresh_lengths.end()) {
                return Range{length->second, length->second};
            }
        }
        if (in.op == Op::LoadGlobal) {
            auto global = global_ints.find(in.imm_u32);
            return global != global_ints.end() ? std::optional<Range>(Range{global->second, global->second}) : std::nullopt;
        }
        if (in.op == Op::Dup && in.operands.size() == 1) {
            return range_of(in.operands[0], depth + 1);
        }
        if ((in.op != Op::DynAdd && in.op != Op::DynSub && in.op != Op::DynMul && in.op != Op::DynMod && in.op != Op::IMod) || in.operands.size() != 2) {
            return std::nullopt;
        }
        auto lhs = range_of(in.operands[0], depth + 1);
        auto rhs = range_of(in.operands[1], depth + 1);
        if (!lhs || !rhs) {
            return std::nullopt;
        }
        if (in.op == Op::DynMod || in.op == Op::IMod) {
            if (rhs->lo != rhs->hi || rhs->lo == 0) {
                return std::nullopt;
            }
            const int64_t bound = rhs->lo < 0 ? -rhs->lo : rhs->lo;
            // Integer remainder has the dividend's sign and magnitude below
            // the divisor's. This holds for either divisor sign.
            return Range{lhs->lo >= 0 ? 0 : std::max(lhs->lo, 1 - bound), lhs->hi <= 0 ? 0 : std::min(lhs->hi, bound - 1)};
        }
        int64_t lo = 0, hi = 0;
        if (in.op == Op::DynAdd) {
            lo = lhs->lo + rhs->lo;
            hi = lhs->hi + rhs->hi;
        } else if (in.op == Op::DynSub) {
            lo = lhs->lo - rhs->hi;
            hi = lhs->hi - rhs->lo;
        } else {
            int64_t products[4];
            if (!multiply_fits_int48(lhs->lo, rhs->lo, products[0]) || !multiply_fits_int48(lhs->lo, rhs->hi, products[1]) ||
                !multiply_fits_int48(lhs->hi, rhs->lo, products[2]) || !multiply_fits_int48(lhs->hi, rhs->hi, products[3])) {
                return std::nullopt;
            }
            lo = *std::min_element(std::begin(products), std::end(products));
            hi = *std::max_element(std::begin(products), std::end(products));
        }
        if (lo < kInt48Min || hi > kInt48Max) {
            return std::nullopt;
        }
        return Range{lo, hi};
    };
    std::vector<SlotWriteSummary> writes = collect_slot_write_summaries(f);
    // A common integer recurrence is x = (x * multiplier) % modulus. If the
    // write-once modulus and multiplier bound the full product to Int48, the
    // recurrence stays integer for every iteration, including the first.
    for (uint32_t slot = 0; slot < writes.size(); ++slot) {
        const Candidate &c = slots[slot];
        const SlotWriteSummary &w = writes[slot];
        if (slot_ranges[slot] || c.init_block == InvalidBlock || w.count != 2 || !is_uncaptured_local(f, slot)) {
            continue;
        }
        const Inst &store = f.inst(w.id);
        if (store.op != Op::StoreSlot || store.operands.size() != 1) {
            continue;
        }
        Inst &mod = f.inst(store.operands[0]);
        if (mod.op != Op::DynMod || mod.operands.size() != 2) {
            continue;
        }
        Inst &mul = f.inst(mod.operands[0]);
        if (mul.op != Op::DynMul || mul.operands.size() != 2 || !load_from_slot(f, mul.operands[0], slot) || f.inst(mul.operands[1]).op != Op::IConst) {
            continue;
        }
        const Inst &modulus_inst = f.inst(mod.operands[1]);
        std::optional<int64_t> modulus;
        if (modulus_inst.op == Op::IConst) {
            modulus = modulus_inst.imm_int;
        } else if (modulus_inst.op == Op::LoadGlobal) {
            auto found = global_ints.find(modulus_inst.imm_u32);
            if (found != global_ints.end()) {
                modulus = found->second;
            }
        }
        const int64_t multiplier = f.inst(mul.operands[1]).imm_int;
        int64_t max_product = 0;
        if (!modulus || *modulus <= 0 || multiplier < 0 || c.init_value < 0 || c.init_value >= *modulus ||
            !multiply_fits_int48(*modulus - 1, multiplier, max_product)) {
            continue;
        }
        if (loads_dominated_by_block(f, c.loads, c.init_block)) {
            slot_ranges[slot] = Range{0, *modulus - 1};
            mul.proven_int48 = true;
            mod.proven_int48 = true;
        }
    }
    for (size_t round = 0; round < f.num_slots; ++round) {
        bool changed = false;
        for (uint32_t slot = 0; slot < writes.size(); ++slot) {
            const SlotWriteSummary &w = writes[slot];
            if (slot_ranges[slot] || w.count != 1 || !is_uncaptured_local(f, slot)) {
                continue;
            }
            const Inst &store = f.inst(w.id);
            std::optional<Range> value;
            if (store.op == Op::StoreImmSlot && fits_int48_i64(store.imm_int)) {
                value = Range{store.imm_int, store.imm_int};
            } else if (store.op == Op::StoreSlot && store.operands.size() == 1) {
                value = range_of(store.operands[0], 0);
            }
            if (!value) {
                continue;
            }
            if (slot_loads_dominated_by_write(f, slot, w.block, w.position)) {
                slot_ranges[slot] = value;
                changed = true;
            }
        }
        if (!changed) {
            break;
        }
    }
    // Repeat with guarded recurrences whose step or loop bound is a previously
    // bounded slot. Examples include a doubling merge width, a row offset that
    // advances by that width, and merge cursors bounded by derived endpoints.
    // A slot qualifies only when every write is accounted for and every update
    // must pass through its own bound check before it can execute again.
    std::vector<std::vector<LocatedSlotWrite>> all_writes = collect_all_slot_writes(f);
    for (size_t round = 0; round < f.num_slots; ++round) {
        bool changed = false;
        for (uint32_t slot = 0; slot < all_writes.size(); ++slot) {
            if (slot_ranges[slot] || all_writes[slot].empty() || !is_uncaptured_local(f, slot)) {
                continue;
            }
            std::optional<Range> initial;
            std::vector<LocatedSlotWrite> updates;
            std::vector<LocatedSlotWrite> initial_writes;
            bool valid = true;
            for (const LocatedSlotWrite &w : all_writes[slot]) {
                const Inst &store = f.inst(w.id);
                std::optional<Range> value;
                if (store.op == Op::StoreImmSlot && fits_int48_i64(store.imm_int)) {
                    value = Range{store.imm_int, store.imm_int};
                } else if (store.op == Op::CopySlot && store.imm_int >= 0 && static_cast<size_t>(store.imm_int) < slot_ranges.size()) {
                    value = slot_ranges[static_cast<size_t>(store.imm_int)];
                } else if (store.op == Op::StoreSlot && store.operands.size() == 1) {
                    const Inst &source = f.inst(store.operands[0]);
                    if ((source.op == Op::DynAdd || source.op == Op::DynMul) && source.operands.size() == 2 && load_from_slot(f, source.operands[0], slot)) {
                        updates.push_back(w);
                        continue;
                    }
                    value = range_of(store.operands[0], 0);
                }
                if (!value) {
                    valid = false;
                    break;
                }
                initial_writes.push_back(w);
                if (!initial) {
                    initial = value;
                } else {
                    initial->lo = std::min(initial->lo, value->lo);
                    initial->hi = std::max(initial->hi, value->hi);
                }
            }
            if (!valid || !initial) {
                continue;
            }
            bool initialized = false;
            for (const LocatedSlotWrite &w : initial_writes) {
                if (slot_loads_dominated_by_write(f, slot, w.block, w.position)) {
                    initialized = true;
                    break;
                }
            }
            if (!initialized) {
                continue;
            }
            int64_t upper = initial->hi;
            for (const LocatedSlotWrite &update : updates) {
                const Inst &arithmetic = f.inst(f.inst(update.id).operands[0]);
                auto step = range_of(arithmetic.operands[1], 0);
                if (!step || initial->lo < 0 || (arithmetic.op == Op::DynAdd && step->lo < 0) || (arithmetic.op == Op::DynMul && step->lo < 1)) {
                    valid = false;
                    break;
                }
                bool guarded = false;
                for (const Block &guard : f.blocks) {
                    const Inst &branch = f.inst(guard.terminator);
                    const Inst *cmp = nullptr;
                    BlockId true_target = InvalidBlock;
                    if (!positive_test(branch, cmp, true_target)) {
                        continue;
                    }
                    const BlockId false_target = true_target == branch.target0 ? branch.target1 : branch.target0;
                    if (!edge_dominates(f, guard.id, true_target, false_target, update.block)) {
                        continue;
                    }
                    if (cmp->operands.size() != 2 || !load_from_slot(f, cmp->operands[0], slot)) {
                        continue;
                    }
                    auto bound = range_of(cmp->operands[1], 0);
                    if (!bound || bound->hi < 0) {
                        continue;
                    }
                    const int64_t old_max = cmp->op == Op::DynCmpLt ? bound->hi - 1 : bound->hi;
                    if (old_max < 0) {
                        continue;
                    }
                    int64_t result_max = 0;
                    if (arithmetic.op == Op::DynAdd) {
                        if (step->hi > kInt48Max || old_max > kInt48Max - step->hi || initial->hi > kInt48Max - step->hi) {
                            continue;
                        }
                        result_max = old_max + step->hi;
                    } else {
                        int64_t initial_product = 0;
                        if (!multiply_fits_int48(old_max, step->hi, result_max) || !multiply_fits_int48(initial->hi, step->hi, initial_product)) {
                            continue;
                        }
                    }
                    bool bypass = false;
                    for (const LocatedSlotWrite &other : updates) {
                        if (other.id != update.id && other.block == update.block) {
                            bypass = true;
                        }
                        for (BlockId next : f.blocks[other.block].succs) {
                            bypass |= reaches_without(f, next, update.block, guard.id);
                        }
                    }
                    if (!bypass) {
                        upper = std::max(upper, result_max);
                        guarded = true;
                        break;
                    }
                }
                if (!guarded) {
                    valid = false;
                    break;
                }
            }
            // companion-counter fallback: one init block dominates every update
            // and is the only reset of a bounded witness counter bumped by each
            // update (or its predecessor), bounding the increments between resets.
            if (!valid && initial_writes.size() == 1 && !updates.empty() && initial->lo >= 0) {
                const BlockId init_blk = initial_writes[0].block;
                bool all_add_ok = true;
                int64_t max_step = 0;
                std::vector<uint32_t> updates_in_block(f.blocks.size(), 0);
                for (const LocatedSlotWrite &update : updates) {
                    const Inst &arithmetic = f.inst(f.inst(update.id).operands[0]);
                    auto step = range_of(arithmetic.operands[1], 0);
                    if (arithmetic.op != Op::DynAdd || !step || step->lo < 0 || step->hi > (1LL << 30) || update.block == init_blk ||
                        reaches_without(f, f.entry, update.block, init_blk)) {
                        all_add_ok = false;
                        break;
                    }
                    max_step = std::max(max_step, step->hi);
                    if (++updates_in_block[update.block] > 1) {
                        all_add_ok = false;
                        break;
                    }
                }
                if (all_add_ok) {
                    // identify private slots with known slot_ranges whose every write outside
                    // `init_blk` is a strictly positive increment `c = c + d` (d >= 1).
                    std::vector<int64_t> witness_span(f.num_slots, -1);
                    std::vector<std::vector<uint32_t>> block_witnesses(f.blocks.size());
                    for (uint32_t c = 0; c < f.num_slots; ++c) {
                        if (c == slot || !slot_ranges[c] || all_writes[c].empty()) {
                            continue;
                        }
                        const int64_t span = slot_ranges[c]->hi - slot_ranges[c]->lo;
                        if (span < 0 || span > (1LL << 38)) {
                            continue;
                        }
                        bool c_ok = true;
                        std::vector<BlockId> inc_blocks;
                        for (const LocatedSlotWrite &cw : all_writes[c]) {
                            if (cw.block == init_blk) {
                                continue;
                            }
                            const Inst &st = f.inst(cw.id);
                            if (st.op != Op::StoreSlot || st.operands.size() != 1) {
                                c_ok = false;
                                break;
                            }
                            const Inst &ar = f.inst(st.operands[0]);
                            if (ar.op != Op::DynAdd || ar.operands.size() != 2 || !load_from_slot(f, ar.operands[0], c)) {
                                c_ok = false;
                                break;
                            }
                            auto d = range_of(ar.operands[1], 0);
                            if (!d || d->lo < 1) {
                                c_ok = false;
                                break;
                            }
                            inc_blocks.push_back(cw.block);
                        }
                        if (c_ok && !inc_blocks.empty()) {
                            witness_span[c] = span;
                            for (BlockId ib : inc_blocks) {
                                block_witnesses[ib].push_back(c);
                            }
                        }
                    }
                    std::vector<bool> used_witness(f.num_slots, false);
                    bool all_witnessed = true;
                    for (const LocatedSlotWrite &update : updates) {
                        const Block &ub = f.blocks[update.block];
                        if (!block_witnesses[ub.id].empty()) {
                            used_witness[block_witnesses[ub.id][0]] = true;
                            continue;
                        }
                        if (ub.preds.empty()) {
                            all_witnessed = false;
                            break;
                        }
                        bool preds_ok = true;
                        for (BlockId p : ub.preds) {
                            if (p == ub.id || p == init_blk || block_witnesses[p].empty()) {
                                preds_ok = false;
                                break;
                            }
                            used_witness[block_witnesses[p][0]] = true;
                        }
                        if (!preds_ok) {
                            all_witnessed = false;
                            break;
                        }
                    }
                    if (all_witnessed) {
                        int64_t total_budget = 0;
                        bool budget_ok = true;
                        for (uint32_t c = 0; c < f.num_slots; ++c) {
                            if (!used_witness[c]) {
                                continue;
                            }
                            if (witness_span[c] < 0 || total_budget > (1LL << 40) - witness_span[c]) {
                                budget_ok = false;
                                break;
                            }
                            total_budget += witness_span[c];
                        }
                        int64_t delta = 0;
                        if (budget_ok && total_budget <= (1LL << 40) && multiply_fits_int48(total_budget * 2, max_step, delta) &&
                            initial->hi <= kInt48Max - delta) {
                            upper = initial->hi + delta;
                            valid = true;
                        }
                    }
                }
            }
            if (valid) {
                slot_ranges[slot] = Range{initial->lo, upper};
                for (const LocatedSlotWrite &update : updates) {
                    f.inst(f.inst(update.id).operands[0]).proven_int48 = true;
                }
                changed = true;
            }
        }
        if (!changed) {
            break;
        }
    }
    for (const Block &b : f.blocks) {
        for (ValueId id : b.insts) {
            Inst &in = f.inst(id);
            if ((in.op == Op::DynAdd || in.op == Op::DynSub || in.op == Op::DynMul) && range_of(id, 0)) {
                in.proven_int48 = true;
            }
        }
    }
    // unbox for-in loop counters because array lengths fit in Int48
    if (length_method_name_idx != UINT32_MAX) {
        for (const Block &hdr : f.blocks) {
            if (hdr.terminator == InvalidValue || hdr.succs.size() != 2) {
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
            const Inst &inc = f.inst(cmp.operands[0]);
            const Inst &len_inst = f.inst(cmp.operands[1]);
            if ((inc.op != Op::DynAdd && inc.op != Op::IAdd) || inc.operands.size() != 2) {
                continue;
            }
            if (len_inst.op != Op::LoadProperty || len_inst.imm_u32 != length_method_name_idx || len_inst.operands.size() != 1) {
                continue;
            }
            const Inst &arr_ld = f.inst(len_inst.operands[0]);
            if (arr_ld.op != Op::LoadSlot) {
                continue;
            }
            const uint32_t arr_s = arr_ld.imm_u32;
            const Inst &ctr_ld = f.inst(inc.operands[0]);
            const Inst &one_i = f.inst(inc.operands[1]);
            if (ctr_ld.op != Op::LoadSlot || one_i.op != Op::IConst || one_i.imm_int != 1) {
                continue;
            }
            const uint32_t ctr_s = ctr_ld.imm_u32;
            if (!is_uncaptured_local(f, ctr_s) || !is_uncaptured_local(f, arr_s)) {
                continue;
            }
            // require arr_s written only by IterArray and ctr_s only by init and increment
            bool arr_ok = false, ctr_init = false, ok = true;
            int ctr_writes = 0;
            for (const Block &b : f.blocks) {
                for (ValueId vid : b.insts) {
                    const Inst &in = f.inst(vid);
                    if (is_slot_write_op(in.op) && in.imm_u32 == arr_s) {
                        if (in.op == Op::StoreSlot && in.operands.size() == 1 && f.inst(in.operands[0]).op == Op::IterArray) {
                            arr_ok = true;
                        } else {
                            ok = false;
                            break;
                        }
                    }
                    if (is_slot_write_op(in.op) && in.imm_u32 == ctr_s) {
                        ctr_writes++;
                        if (in.op == Op::StoreImmSlot && in.imm_int == -1) {
                            ctr_init = true;
                        } else if (in.op == Op::StoreSlot && in.operands.size() == 1 && f.inst(in.operands[0]).op == Op::INeg &&
                                   f.inst(in.operands[0]).operands.size() == 1 && f.inst(f.inst(in.operands[0]).operands[0]).op == Op::IConst &&
                                   f.inst(f.inst(in.operands[0]).operands[0]).imm_int == 1) {
                            ctr_init = true;
                        } else if (in.op == Op::StoreSlot && in.operands.size() == 1 && in.operands[0] == inc.result) {
                            // the loop increment
                        } else {
                            ok = false;
                            break;
                        }
                    }
                }
                if (!ok) {
                    break;
                }
            }
            if (ok && arr_ok && ctr_init && ctr_writes == 2) {
                f.inst(inc.result).proven_int48 = true;
                f.inst(len_inst.result).proven_int48 = true;
            }
        }
    }
}

/*
    Recognize reads of a private, fixed-size integer array in a guarded stride loop.
    For example,
        while (pc < program.length()) {
            program[pc];
            program[pc + 1];
            pc += 2;
        }
    is in bounds when the program length is a multiple of two

    this check being separate from int element analysis is very important. an int only array can return None outside of it's bounds.
*/
void mark_fixed_array_bounded_reads(Func &f, const IntArraySlots &int_array_slots, uint32_t length_method_name_idx) {
    if (int_array_slots.empty() || length_method_name_idx == UINT32_MAX || !within_block_analysis_limits(f)) {
        return;
    }
    std::vector<SlotWriteSummary> writes = collect_slot_write_summaries(f);
    struct ArrayInfo {
        ValueId maker = InvalidValue;
        int64_t length = 0;
    };
    std::vector<std::optional<ArrayInfo>> arrays(f.num_slots);
    for (uint32_t slot : int_array_slots) {
        if (!is_uncaptured_local(f, slot) || writes[slot].count != 1 || writes[slot].block != f.entry) {
            continue;
        }
        const Inst &store = f.inst(writes[slot].id);
        if (store.op != Op::StoreSlot || store.operands.size() != 1) {
            continue;
        }
        ValueId maker = store.operands[0];
        const Inst &array = f.inst(maker);
        if (array.op != Op::MakeArray || array.imm_u32 == 0) {
            continue;
        }
        const bool private_array = scan_private_array_uses(f, slot, maker, writes[slot], [&](BlockId, ValueId, const Inst &in, size_t arg) {
            const bool reading = in.op == Op::LoadIndex && arg == 0;
            const bool length = in.op == Op::CallMethod && in.imm_u32 == length_method_name_idx && in.imm_int == 0 && in.operands.size() == 1 && arg == 0;
            return reading || length;
        });
        if (private_array) {
            arrays[slot] = ArrayInfo{maker, static_cast<int64_t>(array.imm_u32)};
        }
    }
    struct LengthInfo {
        uint32_t array_slot;
        int64_t length;
    };
    std::vector<std::optional<LengthInfo>> lengths(f.num_slots);
    for (uint32_t slot = 0; slot < f.num_slots; ++slot) {
        if (!is_uncaptured_local(f, slot) || writes[slot].count != 1 || writes[slot].block != f.entry) {
            continue;
        }
        const Inst &store = f.inst(writes[slot].id);
        if (store.op != Op::StoreSlot || store.operands.size() != 1) {
            continue;
        }
        const Inst &call = f.inst(store.operands[0]);
        if (call.op != Op::CallMethod || call.imm_u32 != length_method_name_idx || call.imm_int != 0 || call.operands.size() != 1) {
            continue;
        }
        for (uint32_t array_slot = 0; array_slot < arrays.size(); ++array_slot) {
            if (!arrays[array_slot]) {
                continue;
            }
            const Inst &receiver = f.inst(call.operands[0]);
            if (call.operands[0] == arrays[array_slot]->maker || (receiver.op == Op::LoadSlot && receiver.imm_u32 == array_slot)) {
                lengths[slot] = LengthInfo{array_slot, arrays[array_slot]->length};
                break;
            }
        }
    }
    for (const Block &guard : f.blocks) {
        if (guard.terminator == InvalidValue) {
            continue;
        }
        const Inst &branch = f.inst(guard.terminator);
        if (branch.op != Op::Branch || branch.operands.size() != 1 || branch.target0 == InvalidBlock || branch.target1 == InvalidBlock) {
            continue;
        }
        const Inst &cmp = f.inst(branch.operands[0]);
        if ((cmp.op != Op::DynCmpLt && cmp.op != Op::ICmpLt) || cmp.operands.size() != 2) {
            continue;
        }
        const Inst &counter = f.inst(cmp.operands[0]);
        const Inst &limit = f.inst(cmp.operands[1]);
        if (counter.op != Op::LoadSlot || limit.op != Op::LoadSlot || counter.imm_u32 >= writes.size() || limit.imm_u32 >= lengths.size() ||
            !lengths[limit.imm_u32]) {
            continue;
        }
        const uint32_t counter_slot = counter.imm_u32;
        const LengthInfo info = *lengths[limit.imm_u32];
        const BlockId body_id = branch.target0;
        if (!valid_block(f, body_id) || !is_uncaptured_local(f, counter_slot) || writes[counter_slot].count != 2 ||
            reaches_without(f, f.entry, body_id, guard.id) || reaches_without(f, branch.target1, body_id, guard.id)) {
            continue;
        }
        const Block &body = f.blocks[body_id];
        size_t increment_pos = body.insts.size();
        int64_t stride = 0;
        BlockId init_block = InvalidBlock;
        if (!match_zero_init_stride_counter(f, counter_slot, body, true, false, init_block, increment_pos, stride) || stride <= 0 ||
            info.length % stride != 0 || reaches_without(f, f.entry, guard.id, init_block) || !rechecks_guard(f, body_id, guard.id)) {
            continue;
        }
        for (size_t pos = 0; pos < increment_pos; ++pos) {
            Inst &read = f.inst(body.insts[pos]);
            if ((read.op != Op::LoadIndex && read.op != Op::StoreIndex) || read.operands.size() < 2) {
                continue;
            }
            const Inst &receiver = f.inst(read.operands[0]);
            if (receiver.op != Op::LoadSlot || receiver.imm_u32 != info.array_slot) {
                continue;
            }
            ValueId key = read.operands[1];
            const Inst &index = f.inst(key);
            int64_t offset = 0;
            if (!load_from_slot(f, key, counter_slot)) {
                if (index.op != Op::DynAdd || index.operands.size() != 2 || !load_from_slot(f, index.operands[0], counter_slot) ||
                    f.inst(index.operands[1]).op != Op::IConst) {
                    continue;
                }
                offset = f.inst(index.operands[1]).imm_int;
            }
            if (offset >= 0 && offset < stride) {
                read.proven_inbounds = true;
            }
        }
    }
}

// Mark LoadIndex(arr[i]) as proven_inbounds inside loops guarded by `i < len`
// where `len = arr.length()`, `arr` is an int-array slot not mutated inside
// the loop, and `i` is a non-negative monotonic counter.
void mark_length_guarded_array_reads(Func &f, const IntArraySlots &int_array_slots, uint32_t length_method_name_idx, uint32_t push_method_name_idx) {
    if (int_array_slots.empty() || length_method_name_idx == UINT32_MAX || f.entry == InvalidBlock || f.num_slots > 256 || f.blocks.size() > 512 ||
        f.insts.size() > 4096) {
        return;
    }
    struct Write {
        unsigned count = 0;
        BlockId block = InvalidBlock;
        ValueId id = InvalidValue;
    };
    std::vector<Write> writes(f.num_slots);
    std::vector<uint8_t> nonneg_counter(f.num_slots, 1);
    std::vector<uint8_t> has_init(f.num_slots, 0);
    for (uint32_t s = 0; s < f.num_params && s < f.num_slots; ++s) {
        nonneg_counter[s] = 0;
    }
    for (uint32_t s = 0; s < f.captured_local_slots.size() && s < f.num_slots; ++s) {
        if (f.captured_local_slots[s]) {
            nonneg_counter[s] = 0;
        }
    }

    auto from_slot = [&](ValueId value, uint32_t slot) {
        if (value < 0 || static_cast<size_t>(value) >= f.insts.size()) {
            return false;
        }
        const Inst *source = &f.inst(value);
        if (source->op == Op::Dup && source->operands.size() == 1) {
            source = &f.inst(source->operands[0]);
        }
        return source->op == Op::LoadSlot && source->imm_u32 == slot;
    };

    for (const Block &b : f.blocks) {
        for (ValueId id : b.insts) {
            const Inst &in = f.inst(id);
            if (in.imm_u32 >= f.num_slots) {
                continue;
            }
            switch (in.op) {
                case Op::StoreImmSlot:
                    ++writes[in.imm_u32].count;
                    writes[in.imm_u32].block = b.id;
                    writes[in.imm_u32].id = id;
                    has_init[in.imm_u32] = 1;
                    if (in.imm_int < 0) {
                        nonneg_counter[in.imm_u32] = 0;
                    }
                    break;
                case Op::StoreSlot:
                    ++writes[in.imm_u32].count;
                    writes[in.imm_u32].block = b.id;
                    writes[in.imm_u32].id = id;
                    if (in.operands.size() == 1) {
                        const Inst &rhs = f.inst(in.operands[0]);
                        if (rhs.op == Op::IConst) {
                            has_init[in.imm_u32] = 1;
                            if (rhs.imm_int < 0) {
                                nonneg_counter[in.imm_u32] = 0;
                            }
                        } else if ((rhs.op == Op::DynAdd || rhs.op == Op::IAdd) && rhs.operands.size() == 2 && from_slot(rhs.operands[0], in.imm_u32) &&
                                   f.inst(rhs.operands[1]).op == Op::IConst && f.inst(rhs.operands[1]).imm_int > 0) {
                            // positive increment keeps counter non-negative
                        } else {
                            nonneg_counter[in.imm_u32] = 0;
                        }
                    } else {
                        nonneg_counter[in.imm_u32] = 0;
                    }
                    break;
                case Op::StoreBImmSlot:
                case Op::StoreNSlot:
                case Op::StoreCSlot:
                case Op::CopySlot:
                case Op::StrAppendSlot:
                    ++writes[in.imm_u32].count;
                    writes[in.imm_u32].block = b.id;
                    writes[in.imm_u32].id = id;
                    nonneg_counter[in.imm_u32] = 0;
                    break;
                default:
                    break;
            }
        }
    }

    // Identify single-write slots holding `arr_slot.length()` where arr_slot is in int_array_slots.
    std::vector<uint32_t> len_of_array(f.num_slots, UINT32_MAX);
    for (uint32_t slot = 0; slot < f.num_slots; ++slot) {
        if (writes[slot].count != 1 || slot < f.num_params || (slot < f.captured_local_slots.size() && f.captured_local_slots[slot])) {
            continue;
        }
        const Inst &st = f.inst(writes[slot].id);
        if (st.op != Op::StoreSlot || st.operands.size() != 1) {
            continue;
        }
        const Inst &call = f.inst(st.operands[0]);
        if (call.op != Op::CallMethod || call.imm_u32 != length_method_name_idx || call.imm_int != 0 || call.operands.size() != 1) {
            continue;
        }
        const Inst &recv = f.inst(call.operands[0]);
        if (recv.op == Op::LoadSlot && int_array_slots.count(recv.imm_u32)) {
            len_of_array[slot] = recv.imm_u32;
        }
    }

    for (const Block &guard : f.blocks) {
        if (guard.terminator == InvalidValue) {
            continue;
        }
        const Inst &branch = f.inst(guard.terminator);
        if (branch.op != Op::Branch || branch.operands.size() != 1 || branch.target0 == InvalidBlock || branch.target1 == InvalidBlock) {
            continue;
        }
        const Inst &cmp = f.inst(branch.operands[0]);
        if ((cmp.op != Op::DynCmpLt && cmp.op != Op::ICmpLt) || cmp.operands.size() != 2) {
            continue;
        }
        const Inst &counter = f.inst(cmp.operands[0]);
        const Inst &limit = f.inst(cmp.operands[1]);
        if (counter.op != Op::LoadSlot || limit.op != Op::LoadSlot) {
            continue;
        }
        const uint32_t i_slot = counter.imm_u32;
        const uint32_t len_slot = limit.imm_u32;
        if (i_slot >= f.num_slots || len_slot >= f.num_slots || !has_init[i_slot] || !nonneg_counter[i_slot]) {
            continue;
        }
        const uint32_t arr_slot = len_of_array[len_slot];
        if (arr_slot == UINT32_MAX) {
            continue;
        }

        // Collect blocks in the loop body reachable from target0 without passing through guard or target1.
        std::vector<uint8_t> in_loop(f.blocks.size(), 0);
        std::vector<BlockId> q{branch.target0};
        bool arr_mutated = false;
        while (!q.empty() && !arr_mutated) {
            BlockId cur = q.back();
            q.pop_back();
            if (cur < 0 || static_cast<size_t>(cur) >= f.blocks.size() || cur == guard.id || cur == branch.target1 || in_loop[cur]) {
                continue;
            }
            in_loop[cur] = 1;
            const Block &cb = f.blocks[cur];
            for (ValueId vid : cb.insts) {
                const Inst &in = f.inst(vid);
                if ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot ||
                     in.op == Op::CopySlot) &&
                    in.imm_u32 == arr_slot) {
                    arr_mutated = true;
                    break;
                }
                if (in.op == Op::CallMethod && !in.operands.empty() && from_slot(in.operands[0], arr_slot) && in.imm_u32 != length_method_name_idx) {
                    arr_mutated = true;
                    break;
                }
                if (in.op == Op::Call || in.op == Op::CallSpread) {
                    // Calls could mutate the array if passed; conservatively reject if arr_slot is an arg.
                    for (ValueId op : in.operands) {
                        if (from_slot(op, arr_slot)) {
                            arr_mutated = true;
                            break;
                        }
                    }
                    if (arr_mutated) {
                        break;
                    }
                }
            }
            for (BlockId s : cb.succs) {
                if (s != guard.id && s != branch.target1 && !in_loop[s]) {
                    q.push_back(s);
                }
            }
        }
        if (arr_mutated) {
            continue;
        }

        // Mark LoadIndex(arr_slot, i_slot) in target0 (guaranteed before any increment of i_slot in target0).
        Block &body = f.blocks[branch.target0];
        for (ValueId vid : body.insts) {
            Inst &in = f.inst(vid);
            if ((in.op == Op::StoreSlot || in.op == Op::StoreImmSlot) && in.imm_u32 == i_slot) {
                break; // stop if i_slot is modified in body
            }
            if (in.op == Op::LoadIndex && in.operands.size() == 2 && from_slot(in.operands[0], arr_slot) && from_slot(in.operands[1], i_slot)) {
                in.proven_inbounds = true;
            }
        }
    }
}

// A loop that appends once per counter value can establish a minimum array
// length for subsequent loops. Indexed writes may extend that array but never
// shrink it. Reject aliases and any other method call on the array so that a
// later read can rely on that minimum length.
IntArraySlots mark_filled_array_bounded_reads(Func &f, uint32_t push_method_name_idx, const GlobalIntMap *global_const_ints) {
    if (push_method_name_idx == UINT32_MAX || !within_block_analysis_limits(f)) {
        return {};
    }
    std::vector<SlotWriteSummary> writes = collect_slot_write_summaries(f);
    struct Filled {
        int64_t min_length;
        BlockId after;
    };
    std::vector<std::optional<Filled>> filled(f.num_slots);
    for (uint32_t slot = 0; slot < f.num_slots; ++slot) {
        if (!is_uncaptured_local(f, slot) || writes[slot].count != 1) {
            continue;
        }
        const Inst &store = f.inst(writes[slot].id);
        if (store.op != Op::StoreSlot || store.operands.size() != 1) {
            continue;
        }
        ValueId maker = store.operands[0];
        const Inst &array = f.inst(maker);
        if (array.op != Op::MakeArray || array.imm_u32 != 0) {
            continue;
        }
        unsigned pushes = 0;
        BlockId push_block = InvalidBlock;
        BlockId push_block2 = InvalidBlock;
        ValueId push_id = InvalidValue;
        const bool private_array = scan_private_array_uses(f, slot, maker, writes[slot], [&](BlockId bid, ValueId id, const Inst &in, size_t arg) {
            const bool read = in.op == Op::LoadIndex && arg == 0;
            const bool write = in.op == Op::StoreIndex && arg == 0;
            const bool push = in.op == Op::CallMethod && in.imm_u32 == push_method_name_idx && in.imm_int == 1 && in.operands.size() == 2 && arg == 0;
            if (push) {
                ++pushes;
                if (pushes == 1) {
                    push_block = bid;
                    push_id = id;
                } else if (pushes == 2) {
                    push_block2 = bid;
                }
            }
            return read || write || push;
        });
        if (!private_array || (pushes != 1 && pushes != 2) || push_block == InvalidBlock) {
            continue;
        }
        for (const Block &guard : f.blocks) {
            if (guard.terminator == InvalidValue) {
                continue;
            }
            const Inst &branch = f.inst(guard.terminator);
            if (branch.op != Op::Branch || branch.operands.size() != 1 || !valid_block(f, branch.target0) || !valid_block(f, branch.target1)) {
                continue;
            }
            BlockId inc_block = InvalidBlock;
            if (pushes == 1) {
                if (branch.target0 != push_block) {
                    continue;
                }
                const Block &body = f.blocks[push_block];
                if (body.terminator == InvalidValue || f.inst(body.terminator).op != Op::Jump || f.inst(body.terminator).target0 != guard.id) {
                    continue;
                }
                inc_block = push_block;
            } else {
                // 2-branch diamond fill loop: guard.target0 branches to push_block & push_block2,
                // both jump to join_block, which increments counter and jumps back to guard.
                const Block &head_b = f.blocks[branch.target0];
                if (head_b.terminator == InvalidValue) {
                    continue;
                }
                const Inst &hbr = f.inst(head_b.terminator);
                if (hbr.op != Op::Branch ||
                    !((hbr.target0 == push_block && hbr.target1 == push_block2) || (hbr.target0 == push_block2 && hbr.target1 == push_block))) {
                    continue;
                }
                const Block &pb1 = f.blocks[push_block];
                const Block &pb2 = f.blocks[push_block2];
                if (pb1.terminator == InvalidValue || pb2.terminator == InvalidValue) {
                    continue;
                }
                const Inst &jt1 = f.inst(pb1.terminator);
                const Inst &jt2 = f.inst(pb2.terminator);
                if (jt1.op != Op::Jump || jt2.op != Op::Jump || jt1.target0 != jt2.target0 || jt1.target0 < 0 ||
                    static_cast<size_t>(jt1.target0) >= f.blocks.size()) {
                    continue;
                }
                inc_block = jt1.target0;
                const Block &jb = f.blocks[inc_block];
                if (jb.terminator == InvalidValue || f.inst(jb.terminator).op != Op::Jump || f.inst(jb.terminator).target0 != guard.id) {
                    continue;
                }
            }
            const Inst &cmp = f.inst(branch.operands[0]);
            if (cmp.op != Op::DynCmpLt || cmp.operands.size() != 2 || f.inst(cmp.operands[0]).op != Op::LoadSlot || f.inst(cmp.operands[1]).op != Op::IConst) {
                continue;
            }
            const uint32_t counter = f.inst(cmp.operands[0]).imm_u32;
            const int64_t limit = f.inst(cmp.operands[1]).imm_int;
            if (!is_uncaptured_local(f, counter) || limit <= 0 || limit > kInt48Max - 1 || writes[counter].count != 2 ||
                f.blocks[branch.target1].preds.size() != 1 || f.blocks[branch.target1].preds[0] != guard.id ||
                reaches_without(f, f.entry, guard.id, writes[slot].block)) {
                continue;
            }
            const Block &body = f.blocks[inc_block];
            BlockId init_block = InvalidBlock;
            size_t push_pos = (pushes == 1) ? body.insts.size() : 0;
            size_t increment_pos = body.insts.size();
            int64_t stride = 0;
            if (!match_zero_init_stride_counter(
                    f, counter, body, false, true, init_block, increment_pos, stride, pushes == 1 ? push_id : InvalidValue, pushes == 1 ? &push_pos : nullptr
                ) ||
                (pushes == 1 && push_pos >= increment_pos) || reaches_without(f, f.entry, guard.id, init_block) ||
                reaches_without(f, f.entry, branch.target0, guard.id)) {
                continue;
            }
            filled[slot] = Filled{limit, branch.target1};
            break;
        }
    }

    // Direct counter reads in the true successor of a bounds guard.
    for (const Block &guard : f.blocks) {
        if (guard.terminator == InvalidValue) {
            continue;
        }
        const Inst &branch = f.inst(guard.terminator);
        if (branch.op != Op::Branch || branch.operands.size() != 1 || !valid_block(f, branch.target0)) {
            continue;
        }
        const Inst &cmp = f.inst(branch.operands[0]);
        if (cmp.op != Op::DynCmpLt || cmp.operands.size() != 2 || f.inst(cmp.operands[0]).op != Op::LoadSlot || f.inst(cmp.operands[1]).op != Op::IConst) {
            continue;
        }
        const uint32_t counter = f.inst(cmp.operands[0]).imm_u32;
        const int64_t limit = f.inst(cmp.operands[1]).imm_int;
        if (!is_uncaptured_local(f, counter) || limit <= 0 || writes[counter].count != 2 || reaches_without(f, f.entry, branch.target0, guard.id) ||
            reaches_without(f, branch.target1, branch.target0, guard.id)) {
            continue;
        }
        const Block &body = f.blocks[branch.target0];
        BlockId init_block = InvalidBlock;
        size_t increment_pos = body.insts.size();
        int64_t stride = 0;
        if (!match_zero_init_stride_counter(f, counter, body, false, false, init_block, increment_pos, stride) || stride <= 0 || limit % stride != 0 ||
            limit > (1LL << 46) || stride > (1LL << 46) || reaches_without(f, f.entry, guard.id, init_block) || !rechecks_guard(f, body.id, guard.id)) {
            continue;
        }
        for (size_t pos = 0; pos < increment_pos; ++pos) {
            Inst &read = f.inst(body.insts[pos]);
            if ((read.op != Op::LoadIndex && read.op != Op::StoreIndex) || read.operands.size() < 2) {
                continue;
            }
            const Inst &recv = f.inst(read.operands[0]);
            if (recv.op != Op::LoadSlot || recv.imm_u32 >= filled.size() || !filled[recv.imm_u32] ||
                reaches_without(f, f.entry, body.id, filled[recv.imm_u32]->after)) {
                continue;
            }
            int64_t offset = 0;
            if (!load_from_slot(f, read.operands[1], counter)) {
                const Inst &key = f.inst(read.operands[1]);
                if (key.op != Op::DynAdd || key.operands.size() != 2 || !load_from_slot(f, key.operands[0], counter) ||
                    f.inst(key.operands[1]).op != Op::IConst) {
                    continue;
                }
                offset = f.inst(key.operands[1]).imm_int;
            }
            if (offset == 0 || (offset > 0 && offset < stride && limit % stride == 0)) {
                read.proven_inbounds = true;
            }
        }
    }
    // Modulo-bounded reads on filled arrays: if `idx = nonneg % C` with 0 < C <= filled[arr].min_length,
    // then 0 <= idx < C <= arr.length, so `arr[idx]` is guaranteed in-bounds.
    if (global_const_ints) {
        auto pos_const_of = [&](ValueId v) -> int64_t {
            if (v < 0 || static_cast<size_t>(v) >= f.insts.size()) {
                return -1;
            }
            const Inst &in = f.inst(v);
            if (in.op == Op::IConst && in.imm_int > 0) {
                return in.imm_int;
            }
            if (in.op == Op::LoadGlobal) {
                auto it = global_const_ints->find(in.imm_u32);
                if (it != global_const_ints->end() && it->second > 0) {
                    return it->second;
                }
            }
            return -1;
        };
        std::vector<uint8_t> nonneg_val(f.insts.size(), 0);
        // Optimistic init for private slots so self-cycles like `x = (x * 48271) % MOD`
        // converge to non-negative; any non-nonneg write immediately clears the bit.
        std::vector<uint8_t> nonneg_slot(f.num_slots, 0);
        for (uint32_t s = 0; s < f.num_slots; ++s) {
            if (is_uncaptured_local(f, s) && writes[s].count > 0) {
                nonneg_slot[s] = 1;
            }
        }
        std::vector<int64_t> mod_slot(f.num_slots, -1);
        for (int iter = 0; iter < 6; ++iter) {
            std::fill(nonneg_val.begin(), nonneg_val.end(), 0);
            for (size_t vid = 0; vid < f.insts.size(); ++vid) {
                const Inst &in = f.inst(static_cast<ValueId>(vid));
                if (in.op == Op::IConst && in.imm_int >= 0) {
                    nonneg_val[vid] = 1;
                } else if (in.op == Op::LoadGlobal && pos_const_of(static_cast<ValueId>(vid)) > 0) {
                    nonneg_val[vid] = 1;
                } else if (in.op == Op::LoadSlot && in.imm_u32 < f.num_slots && nonneg_slot[in.imm_u32]) {
                    nonneg_val[vid] = 1;
                } else if ((in.op == Op::Dup || in.op == Op::CheckType) && !in.operands.empty() && in.operands[0] >= 0 && nonneg_val[in.operands[0]]) {
                    nonneg_val[vid] = 1;
                } else if ((in.op == Op::DynAdd || in.op == Op::IAdd || in.op == Op::DynMul || in.op == Op::IMul) && in.operands.size() == 2 &&
                           in.operands[0] >= 0 && in.operands[1] >= 0 && nonneg_val[in.operands[0]] && nonneg_val[in.operands[1]]) {
                    nonneg_val[vid] = 1;
                } else if ((in.op == Op::DynMod || in.op == Op::IMod) && in.operands.size() == 2 && in.operands[0] >= 0 && nonneg_val[in.operands[0]] &&
                           pos_const_of(in.operands[1]) > 0) {
                    nonneg_val[vid] = 1;
                }
            }
            std::vector<uint8_t> seen(f.num_slots, 0), bad_nn(f.num_slots, 0), bad_mod(f.num_slots, 0);
            std::vector<int64_t> next_mod(f.num_slots, -1);
            for (uint32_t s = 0; s < f.num_slots; ++s) {
                if (!is_uncaptured_local(f, s)) {
                    bad_nn[s] = 1;
                    bad_mod[s] = 1;
                }
            }
            for (const Block &b : f.blocks) {
                for (ValueId id : b.insts) {
                    const Inst &in = f.inst(id);
                    if (in.imm_u32 >= f.num_slots) {
                        continue;
                    }
                    const uint32_t s = in.imm_u32;
                    if (in.op == Op::StoreImmSlot) {
                        seen[s] = 1;
                        if (in.imm_int < 0) {
                            bad_nn[s] = 1;
                        }
                        bad_mod[s] = 1;
                    } else if (in.op == Op::StoreSlot && in.operands.size() == 1 && in.operands[0] >= 0) {
                        seen[s] = 1;
                        ValueId rhs_id = in.operands[0];
                        if (!nonneg_val[rhs_id]) {
                            bad_nn[s] = 1;
                        }
                        while (valid_value(f, rhs_id) && (f.inst(rhs_id).op == Op::Dup || f.inst(rhs_id).op == Op::CheckType) &&
                               f.inst(rhs_id).operands.size() == 1) {
                            rhs_id = f.inst(rhs_id).operands[0];
                        }
                        const Inst &rhs = f.inst(rhs_id);
                        int64_t c =
                            ((rhs.op == Op::DynMod || rhs.op == Op::IMod) && rhs.operands.size() == 2 && rhs.operands[0] >= 0 && nonneg_val[rhs.operands[0]])
                                ? pos_const_of(rhs.operands[1])
                                : -1;
                        if (c < 0 && rhs.op == Op::LoadSlot && rhs.imm_u32 < f.num_slots && mod_slot[rhs.imm_u32] > 0) {
                            c = mod_slot[rhs.imm_u32];
                        }
                        if (c > 0) {
                            next_mod[s] = (next_mod[s] < 0) ? c : std::max(next_mod[s], c);
                        } else if (rhs.op == Op::IConst && rhs.imm_int >= 0 && rhs.imm_int < 0x7FFFFFFFLL) {
                            // small non-negative constant init keeps the mod bound at least value plus one
                            const int64_t bound = rhs.imm_int + 1;
                            next_mod[s] = (next_mod[s] < 0) ? bound : std::max(next_mod[s], bound);
                        } else {
                            bad_mod[s] = 1;
                        }
                    } else if (in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot || in.op == Op::CopySlot ||
                               in.op == Op::StrAppendSlot) {
                        seen[s] = 1;
                        bad_nn[s] = 1;
                        bad_mod[s] = 1;
                    }
                }
            }
            for (uint32_t s = 0; s < f.num_slots; ++s) {
                nonneg_slot[s] = (seen[s] && !bad_nn[s]) ? 1 : 0;
                mod_slot[s] = (seen[s] && !bad_mod[s]) ? next_mod[s] : -1;
            }
        }
        for (const Block &b : f.blocks) {
            for (ValueId id : b.insts) {
                Inst &read = f.inst(id);
                if ((read.op != Op::LoadIndex && read.op != Op::StoreIndex) || read.proven_inbounds || read.operands.size() < 2) {
                    continue;
                }
                const Inst &recv = f.inst(read.operands[0]);
                if (recv.op != Op::LoadSlot || recv.imm_u32 >= filled.size() || !filled[recv.imm_u32] ||
                    reaches_without(f, f.entry, b.id, filled[recv.imm_u32]->after)) {
                    continue;
                }
                const int64_t min_len = filled[recv.imm_u32]->min_length;
                const ValueId key_id = read.operands[1];
                if (key_id < 0) {
                    continue;
                }
                const Inst &key = f.inst(key_id);
                if (key.op == Op::LoadSlot && key.imm_u32 < f.num_slots && mod_slot[key.imm_u32] > 0 && mod_slot[key.imm_u32] <= min_len) {
                    read.proven_inbounds = true;
                } else if ((key.op == Op::DynMod || key.op == Op::IMod) && key.operands.size() == 2 && key.operands[0] >= 0 && nonneg_val[key.operands[0]]) {
                    int64_t c = pos_const_of(key.operands[1]);
                    if (c > 0 && c <= min_len) {
                        read.proven_inbounds = true;
                    }
                }
            }
        }
    }
    // Any private local slot written exactly once with MakeArray is a guaranteed ArrayObj at every block dominated by that MakeArray.
    std::vector<BlockId> single_array_def(f.num_slots, InvalidBlock);
    for (uint32_t s = 0; s < f.num_slots; ++s) {
        if (!is_uncaptured_local(f, s) || writes[s].count != 1 || writes[s].id == InvalidValue) {
            continue;
        }
        const Inst &in = f.inst(writes[s].id);
        if (in.op == Op::StoreSlot && in.imm_u32 == s && in.operands.size() == 1 && f.inst(in.operands[0]).op == Op::MakeArray) {
            single_array_def[s] = writes[s].block;
        }
    }
    for (const Block &b : f.blocks) {
        for (ValueId id : b.insts) {
            Inst &inst = f.inst(id);
            if ((inst.op != Op::StoreIndex && inst.op != Op::LoadIndex) || inst.operands.empty()) {
                continue;
            }
            const Inst &receiver = f.inst(inst.operands[0]);
            if (receiver.op == Op::LoadSlot && receiver.imm_u32 < filled.size()) {
                if (filled[receiver.imm_u32] && !reaches_without(f, f.entry, b.id, filled[receiver.imm_u32]->after)) {
                    inst.proven_array_receiver = true;
                } else if (single_array_def[receiver.imm_u32] != InvalidBlock && !reaches_without(f, f.entry, b.id, single_array_def[receiver.imm_u32])) {
                    inst.proven_array_receiver = true;
                }
            }
        }
    }
    // A row-major index is in bounds when both coordinates have explicit
    // nonnegative and upper-bound guards that every path to the read crosses.
    // Require single-write coordinate slots so the checked values cannot be
    // changed between those branches and the load.
    struct CoordBounds {
        bool nonnegative = false;
        std::optional<int64_t> upper;
    };
    auto nonnegative_counter = [&](uint32_t slot, BlockId read_block) {
        if (!is_uncaptured_local(f, slot) || writes[slot].count != 2) {
            return false;
        }
        BlockId initializer = InvalidBlock;
        BlockId increment = InvalidBlock;
        for (const Block &block : f.blocks) {
            for (ValueId id : block.insts) {
                const Inst &store = f.inst(id);
                if (store.imm_u32 != slot || !is_slot_write_op(store.op)) {
                    continue;
                }
                if (store.op == Op::StoreImmSlot && store.imm_int == 0 && initializer == InvalidBlock) {
                    initializer = block.id;
                    continue;
                }
                if (store.op != Op::StoreSlot || store.operands.size() != 1 || increment != InvalidBlock) {
                    return false;
                }
                const Inst &add = f.inst(store.operands[0]);
                if (add.op != Op::DynAdd || add.operands.size() != 2 || !load_from_slot(f, add.operands[0], slot) || f.inst(add.operands[1]).op != Op::IConst ||
                    f.inst(add.operands[1]).imm_int <= 0 || !add.proven_int48) {
                    return false;
                }
                increment = block.id;
            }
        }
        return initializer != InvalidBlock && increment != InvalidBlock && initializer != increment && !reaches_without(f, f.entry, increment, initializer) &&
               !reaches_without(f, f.entry, read_block, initializer);
    };
    for (const Block &b : f.blocks) {
        for (size_t read_pos = 0; read_pos < b.insts.size(); ++read_pos) {
            ValueId id = b.insts[read_pos];
            Inst &read = f.inst(id);
            if ((read.op != Op::LoadIndex && read.op != Op::StoreIndex) || read.operands.size() < 2) {
                continue;
            }
            const Inst &receiver = f.inst(read.operands[0]);
            if (receiver.op != Op::LoadSlot || receiver.imm_u32 >= filled.size() || !filled[receiver.imm_u32] ||
                reaches_without(f, f.entry, b.id, filled[receiver.imm_u32]->after)) {
                continue;
            }
            const Inst &index = f.inst(read.operands[1]);
            if ((index.op != Op::DynAdd && index.op != Op::IAdd) || index.operands.size() != 2) {
                continue;
            }
            const Inst &product = f.inst(index.operands[0]);
            const Inst &column = f.inst(index.operands[1]);
            if ((product.op != Op::DynMul && product.op != Op::IMul) || product.operands.size() != 2 || column.op != Op::LoadSlot) {
                continue;
            }
            const Inst &row = f.inst(product.operands[0]);
            const Inst &stride_inst = f.inst(product.operands[1]);
            if (row.op != Op::LoadSlot || stride_inst.op != Op::IConst || stride_inst.imm_int <= 0 || row.type != Ty::Int48 || column.type != Ty::Int48 ||
                !is_uncaptured_local(f, row.imm_u32) || !is_uncaptured_local(f, column.imm_u32) ||
                (writes[row.imm_u32].count != 1 && !nonnegative_counter(row.imm_u32, b.id)) ||
                (writes[column.imm_u32].count != 1 && !nonnegative_counter(column.imm_u32, b.id))) {
                continue;
            }
            const int64_t stride = stride_inst.imm_int;
            CoordBounds row_bounds, col_bounds;
            if (writes[row.imm_u32].count == 2) {
                row_bounds.nonnegative = true;
            }
            if (writes[column.imm_u32].count == 2) {
                col_bounds.nonnegative = true;
            }
            for (const Block &guard : f.blocks) {
                if (guard.terminator == InvalidValue) {
                    continue;
                }
                const Inst &branch = f.inst(guard.terminator);
                const Inst *cmp = nullptr;
                bool inverted = false;
                if (!unwrap_branch_cmp(f, branch, cmp, inverted) || branch.target0 == InvalidBlock || branch.target1 == InvalidBlock ||
                    !edge_dominates(f, guard.id, branch.target0, branch.target1, b.id)) {
                    continue;
                }
                if (cmp->operands.size() != 2 || f.inst(cmp->operands[0]).op != Op::LoadSlot || f.inst(cmp->operands[1]).op != Op::IConst) {
                    continue;
                }
                const uint32_t checked_slot = f.inst(cmp->operands[0]).imm_u32;
                CoordBounds *bounds = checked_slot == row.imm_u32 ? &row_bounds : checked_slot == column.imm_u32 ? &col_bounds : nullptr;
                if (!bounds) {
                    continue;
                }
                size_t comparison_pos = find_inst_pos(f, guard, cmp);
                if (comparison_pos == guard.insts.size()) {
                    comparison_pos = 0;
                }
                if (slot_written_between(f, checked_slot, guard.id, comparison_pos, branch.target0, b.id, read_pos)) {
                    continue;
                }
                const int64_t limit = f.inst(cmp->operands[1]).imm_int;
                const bool ge = cmp->op == Op::DynCmpGe || cmp->op == Op::ICmpGe;
                const bool lt = cmp->op == Op::DynCmpLt || cmp->op == Op::ICmpLt;
                if (((!inverted && ge) || (inverted && lt)) && limit == 0) {
                    bounds->nonnegative = true;
                } else if (((!inverted && lt) || (inverted && ge)) && limit > 0) {
                    if (!bounds->upper || limit < *bounds->upper) {
                        bounds->upper = limit;
                    }
                }
            }
            if (row_bounds.nonnegative && col_bounds.nonnegative && row_bounds.upper && col_bounds.upper && *col_bounds.upper <= stride &&
                *row_bounds.upper <= filled[receiver.imm_u32]->min_length / stride) {
                read.proven_inbounds = true;
            }
        }
    }
    // a LoadIndex(filled_arr, idx_slot) is proven in-bounds when idx_slot is a non-negative Int48 private slot
    // and a dominating branch guarantees idx_slot < U where U is either
    // a constant <= min_length or a private slot clamped to <= min_length before the check.
    std::vector<bool> nonneg_slot(f.num_slots, false);
    for (uint32_t s = 0; s < f.num_slots; ++s) {
        if (is_uncaptured_local(f, s) && writes[s].count > 0) {
            nonneg_slot[s] = true;
        }
    }
    auto expr_nonneg = [&](auto &&self, ValueId vid, int depth) -> bool {
        if (depth > 8 || !valid_value(f, vid)) {
            return false;
        }
        const Inst &in = f.inst(vid);
        if (in.op == Op::Dup && in.operands.size() == 1) {
            return self(self, in.operands[0], depth + 1);
        }
        if (in.op == Op::IConst) {
            return in.imm_int >= 0;
        }
        if (in.op == Op::LoadSlot) {
            return in.imm_u32 < nonneg_slot.size() && nonneg_slot[in.imm_u32] && in.type == Ty::Int48;
        }
        if ((in.op == Op::DynAdd || in.op == Op::IAdd || in.op == Op::DynMul || in.op == Op::IMul) && in.operands.size() == 2 &&
            (in.proven_int48 || in.type == Ty::Int48)) {
            return self(self, in.operands[0], depth + 1) && self(self, in.operands[1], depth + 1);
        }
        return false;
    };
    for (uint32_t iter = 0; iter < f.num_slots; ++iter) {
        bool changed = false;
        for (const Block &b : f.blocks) {
            for (ValueId id : b.insts) {
                const Inst &in = f.inst(id);
                if (!is_slot_write_op(in.op) || in.imm_u32 >= nonneg_slot.size() || !nonneg_slot[in.imm_u32]) {
                    continue;
                }
                bool ok = false;
                if (in.op == Op::StoreImmSlot) {
                    ok = in.imm_int >= 0;
                } else if (in.op == Op::CopySlot) {
                    ok = in.imm_int >= 0 && static_cast<size_t>(in.imm_int) < nonneg_slot.size() && nonneg_slot[static_cast<size_t>(in.imm_int)];
                } else if (in.op == Op::StoreSlot && in.operands.size() == 1) {
                    ok = expr_nonneg(expr_nonneg, in.operands[0], 0);
                }
                if (!ok) {
                    nonneg_slot[in.imm_u32] = false;
                    changed = true;
                }
            }
        }
        if (!changed) {
            break;
        }
    }
    auto slot_clamped_le_at = [&](uint32_t bound_slot, int64_t max_val, BlockId at_block, size_t at_pos) -> bool {
        if (!is_uncaptured_local(f, bound_slot)) {
            return false;
        }
        for (const Block &cblk : f.blocks) {
            if (cblk.terminator == InvalidValue) {
                continue;
            }
            const Inst &br = f.inst(cblk.terminator);
            const Inst *cmp = nullptr;
            bool inverted = false;
            if (!unwrap_branch_cmp(f, br, cmp, inverted) || br.target0 == InvalidBlock || br.target1 == InvalidBlock) {
                continue;
            }
            if (cmp->operands.size() != 2 || f.inst(cmp->operands[0]).op != Op::LoadSlot || f.inst(cmp->operands[0]).imm_u32 != bound_slot ||
                f.inst(cmp->operands[1]).op != Op::IConst) {
                continue;
            }
            const int64_t clamp_lim = f.inst(cmp->operands[1]).imm_int;
            if (clamp_lim > max_val) {
                continue;
            }
            const bool is_gt = cmp->op == Op::DynCmpGt || cmp->op == Op::ICmpGt || cmp->op == Op::DynCmpGe || cmp->op == Op::ICmpGe;
            const bool is_le = cmp->op == Op::DynCmpLe || cmp->op == Op::ICmpLe || cmp->op == Op::DynCmpLt || cmp->op == Op::ICmpLt;
            if (!is_gt && !is_le) {
                continue;
            }
            const bool over_on_true = (is_gt && !inverted) || (is_le && inverted);
            const BlockId over_id = over_on_true ? br.target0 : br.target1;
            const BlockId merge_id = over_on_true ? br.target1 : br.target0;
            if (over_id == merge_id || over_id == cblk.id || merge_id == cblk.id) {
                continue;
            }
            const Block &over = f.blocks[over_id];
            const Block &merge = f.blocks[merge_id];
            if (over.terminator == InvalidValue || f.inst(over.terminator).op != Op::Jump || f.inst(over.terminator).target0 != merge_id) {
                continue;
            }
            // Merge must only be entered from cblk (where bound_slot <= clamp_lim) or over.
            bool merge_preds_ok = !merge.preds.empty();
            for (BlockId p : merge.preds) {
                if (p != cblk.id && p != over_id) {
                    merge_preds_ok = false;
                    break;
                }
            }
            if (!merge_preds_ok || reaches_without(f, f.entry, at_block, merge_id)) {
                continue;
            }
            // Check cblk does not overwrite bound_slot after cmp.
            const size_t cmp_pos = find_inst_pos(f, cblk, cmp);
            bool cblk_ok = cmp_pos < cblk.insts.size();
            for (size_t pos = cmp_pos + 1; cblk_ok && pos < cblk.insts.size(); ++pos) {
                const Inst &w = f.inst(cblk.insts[pos]);
                if (is_slot_write_op(w.op) && w.imm_u32 == bound_slot) {
                    cblk_ok = false;
                }
            }
            if (!cblk_ok) {
                continue;
            }
            // Check over sets bound_slot to a constant <= max_val (and does not overwrite it later).
            bool over_set_ok = false;
            for (ValueId oid : over.insts) {
                const Inst &w = f.inst(oid);
                if (!is_slot_write_op(w.op) || w.imm_u32 != bound_slot) {
                    continue;
                }
                if (w.op == Op::StoreImmSlot && w.imm_int <= max_val) {
                    over_set_ok = true;
                } else if (w.op == Op::StoreSlot && w.operands.size() == 1 && f.inst(w.operands[0]).op == Op::IConst &&
                           f.inst(w.operands[0]).imm_int <= max_val) {
                    over_set_ok = true;
                } else {
                    over_set_ok = false;
                }
            }
            if (!over_set_ok) {
                continue;
            }
            // Verify bound_slot is not written on any path from merge_id to (at_block, at_pos) without re-entering merge_id.
            bool modified = false;
            for (const Block &wb : f.blocks) {
                for (size_t pos = 0; pos < wb.insts.size(); ++pos) {
                    const Inst &w = f.inst(wb.insts[pos]);
                    if (!is_slot_write_op(w.op) || w.imm_u32 != bound_slot) {
                        continue;
                    }
                    if (wb.id == merge_id) {
                        if (wb.id != at_block || pos < at_pos) {
                            modified = true;
                        }
                    } else if (wb.id == at_block) {
                        if (pos < at_pos) {
                            modified = true;
                        }
                    } else {
                        bool from_merge = false;
                        for (BlockId s : merge.succs) {
                            if (reaches_without(f, s, wb.id, merge_id)) {
                                from_merge = true;
                                break;
                            }
                        }
                        if (from_merge && reaches_without(f, wb.id, at_block, merge_id)) {
                            modified = true;
                        }
                    }
                }
            }
            if (!modified) {
                return true;
            }
        }
        return false;
    };
    for (const Block &b : f.blocks) {
        for (size_t read_pos = 0; read_pos < b.insts.size(); ++read_pos) {
            Inst &read = f.inst(b.insts[read_pos]);
            if ((read.op != Op::LoadIndex && read.op != Op::StoreIndex) || read.proven_inbounds || read.operands.size() < 2) {
                continue;
            }
            const Inst &receiver = f.inst(read.operands[0]);
            if (receiver.op != Op::LoadSlot || receiver.imm_u32 >= filled.size() || !filled[receiver.imm_u32] ||
                reaches_without(f, f.entry, b.id, filled[receiver.imm_u32]->after)) {
                continue;
            }
            const Inst *idx_inst = &f.inst(read.operands[1]);
            if (idx_inst->op == Op::Dup && idx_inst->operands.size() == 1) {
                idx_inst = &f.inst(idx_inst->operands[0]);
            }
            if (idx_inst->op != Op::LoadSlot || idx_inst->type != Ty::Int48 || idx_inst->imm_u32 >= nonneg_slot.size() || !nonneg_slot[idx_inst->imm_u32]) {
                continue;
            }
            const uint32_t idx_slot = idx_inst->imm_u32;
            const int64_t arr_len = filled[receiver.imm_u32]->min_length;
            for (const Block &guard : f.blocks) {
                if (guard.terminator == InvalidValue) {
                    continue;
                }
                const Inst &branch = f.inst(guard.terminator);
                const Inst *cmp = nullptr;
                bool inverted = false;
                if (!unwrap_branch_cmp(f, branch, cmp, inverted) || branch.target0 == InvalidBlock || branch.target1 == InvalidBlock) {
                    continue;
                }
                const bool true_doms = edge_dominates(f, guard.id, branch.target0, branch.target1, b.id);
                const bool false_doms = !true_doms && edge_dominates(f, guard.id, branch.target1, branch.target0, b.id);
                if (!true_doms && !false_doms) {
                    continue;
                }
                if (false_doms) {
                    inverted = !inverted;
                }
                if (cmp->operands.size() != 2 || f.inst(cmp->operands[0]).op != Op::LoadSlot || f.inst(cmp->operands[0]).imm_u32 != idx_slot) {
                    continue;
                }
                const bool is_lt = cmp->op == Op::DynCmpLt || cmp->op == Op::ICmpLt;
                const bool is_ge = cmp->op == Op::DynCmpGe || cmp->op == Op::ICmpGe;
                if (!((!inverted && is_lt) || (inverted && is_ge))) {
                    continue;
                }
                const size_t cmp_pos = find_inst_pos(f, guard, cmp);
                if (cmp_pos >= guard.insts.size()) {
                    continue;
                }
                const BlockId taken = true_doms ? branch.target0 : branch.target1;
                if (slot_written_between(f, idx_slot, guard.id, cmp_pos, taken, b.id, read_pos)) {
                    continue;
                }
                const Inst &rhs = f.inst(cmp->operands[1]);
                if (rhs.op == Op::IConst && rhs.imm_int <= arr_len) {
                    read.proven_inbounds = true;
                    break;
                }
                if (rhs.op == Op::LoadSlot && slot_clamped_le_at(rhs.imm_u32, arr_len, guard.id, cmp_pos)) {
                    read.proven_inbounds = true;
                    break;
                }
            }
        }
    }
    IntArraySlots result;
    for (uint32_t slot = 0; slot < filled.size(); ++slot) {
        if (filled[slot]) {
            result.insert(slot);
        }
    }
    return result;
}

// Prove a small integer accumulator when every added element is in [-1, 1]
// and exhaustive control-flow exploration finds at most 32 additions between
// resets. The exploration tracks only simple constant-start, unit-step loop
// counters; all other branches are treated as nondeterministic. This keeps the
// proof valid even when the loop body contains data-dependent branches.
void mark_bounded_binary_accumulators(Func &f, const IntArraySlots &filled_array_slots, uint32_t push_method_name_idx) {
    if (filled_array_slots.empty() || !within_block_analysis_limits(f)) {
        return;
    }
    std::vector<std::vector<LocatedSlotWrite>> writes = collect_all_slot_writes(f);
    std::vector<bool> binary_scalar(f.num_slots, false);
    for (uint32_t slot = 0; slot < f.num_slots; ++slot) {
        if (!is_uncaptured_local(f, slot) || writes[slot].empty()) {
            continue;
        }
        bool valid = true;
        for (const LocatedSlotWrite &w : writes[slot]) {
            const Inst &store = f.inst(w.id);
            if (store.op == Op::StoreImmSlot) {
                valid &= store.imm_int >= -1 && store.imm_int <= 1;
            } else if (store.op == Op::StoreSlot && store.operands.size() == 1) {
                const Inst &value = f.inst(store.operands[0]);
                valid &= value.op == Op::IConst && value.imm_int >= -1 && value.imm_int <= 1;
            } else {
                valid = false;
            }
        }
        if (!valid) {
            continue;
        }
        bool initialized = false;
        for (const LocatedSlotWrite &w : writes[slot]) {
            if (slot_loads_dominated_by_write(f, slot, w.block, w.position)) {
                initialized = true;
                break;
            }
        }
        binary_scalar[slot] = initialized;
    }
    IntArraySlots binary_arrays = filled_array_slots;
    auto binary_value = [&](ValueId id, const IntArraySlots &arrays) {
        if (!valid_value(f, id)) {
            return false;
        }
        const Inst *in = &f.inst(id);
        if (in->op == Op::Dup && in->operands.size() == 1) {
            in = &f.inst(in->operands[0]);
        }
        if (in->op == Op::IConst) {
            return in->imm_int >= -1 && in->imm_int <= 1;
        }
        if (in->op == Op::LoadSlot) {
            return in->imm_u32 < binary_scalar.size() && binary_scalar[in->imm_u32];
        }
        if ((in->op == Op::IMod || in->op == Op::DynMod) && in->operands.size() == 2 && f.inst(in->operands[0]).type == Ty::Int48) {
            const Inst &divisor = f.inst(in->operands[1]);
            return divisor.op == Op::IConst && divisor.imm_int == 2;
        }
        if (in->op == Op::LoadIndex && in->type == Ty::Int48 && in->proven_inbounds && in->operands.size() == 2) {
            const Inst &receiver = f.inst(in->operands[0]);
            return receiver.op == Op::LoadSlot && arrays.count(receiver.imm_u32) != 0;
        }
        return false;
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (auto it = binary_arrays.begin(); it != binary_arrays.end();) {
            const uint32_t slot = *it;
            bool valid = true;
            for (const Block &b : f.blocks) {
                for (ValueId id : b.insts) {
                    const Inst &in = f.inst(id);
                    if (in.operands.empty() || !load_from_slot(f, in.operands[0], slot)) {
                        continue;
                    }
                    if (in.op == Op::StoreIndex) {
                        valid &= in.operands.size() == 3 && binary_value(in.operands[2], binary_arrays);
                    } else if (in.op == Op::CallMethod && in.imm_u32 == push_method_name_idx && in.imm_int == 1) {
                        valid &= in.operands.size() == 2 && binary_value(in.operands[1], binary_arrays);
                    }
                }
            }
            if (!valid) {
                it = binary_arrays.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
    }
    if (binary_arrays.empty()) {
        return;
    }

    struct Counter {
        uint32_t slot;
        BlockId init;
        BlockId guard;
        BlockId body;
    };
    std::vector<Counter> counters;
    for (uint32_t slot = 0; slot < f.num_slots; ++slot) {
        if (!is_uncaptured_local(f, slot) || writes[slot].size() != 2) {
            continue;
        }
        BlockId init = InvalidBlock, increment = InvalidBlock;
        int64_t start = 0;
        for (const LocatedSlotWrite &w : writes[slot]) {
            const Inst &store = f.inst(w.id);
            if (store.op == Op::StoreImmSlot && store.imm_int >= -8 && store.imm_int <= 8) {
                init = w.block;
                start = store.imm_int;
            } else if (store.op == Op::StoreSlot && store.operands.size() == 1) {
                const Inst &add = f.inst(store.operands[0]);
                if (add.op == Op::DynAdd && add.operands.size() == 2 && load_from_slot(f, add.operands[0], slot) && f.inst(add.operands[1]).op == Op::IConst &&
                    f.inst(add.operands[1]).imm_int == 1 && add.proven_int48) {
                    increment = w.block;
                }
            }
        }
        if (init == InvalidBlock || increment == InvalidBlock || init == increment) {
            continue;
        }
        for (const Block &b : f.blocks) {
            if (b.terminator == InvalidValue) {
                continue;
            }
            const Inst &branch = f.inst(b.terminator);
            if (branch.op != Op::Branch || branch.operands.size() != 1 || branch.target0 == InvalidBlock || branch.target1 == InvalidBlock) {
                continue;
            }
            const Inst &cmp = f.inst(branch.operands[0]);
            if ((cmp.op != Op::DynCmpLe && cmp.op != Op::DynCmpLt) || cmp.operands.size() != 2 || !load_from_slot(f, cmp.operands[0], slot) ||
                f.inst(cmp.operands[1]).op != Op::IConst) {
                continue;
            }
            const int64_t limit = f.inst(cmp.operands[1]).imm_int;
            if (b.id == init || b.id == increment || limit < start || limit > 8 || limit - start > 16 || reaches_without(f, f.entry, b.id, init) ||
                reaches_without(f, branch.target0, b.id, increment)) {
                continue;
            }
            counters.push_back({slot, init, b.id, branch.target0});
            break;
        }
    }
    if (counters.size() < 2) {
        return;
    }

    for (uint32_t slot = 0; slot < f.num_slots; ++slot) {
        if (!is_uncaptured_local(f, slot) || writes[slot].size() != 2) {
            continue;
        }
        const LocatedSlotWrite *reset = nullptr, *update = nullptr;
        Inst *add = nullptr;
        for (const LocatedSlotWrite &w : writes[slot]) {
            const Inst &store = f.inst(w.id);
            if (store.op == Op::StoreImmSlot && store.imm_int == 0) {
                reset = &w;
            } else if (store.op == Op::StoreSlot && store.operands.size() == 1) {
                Inst &candidate = f.inst(store.operands[0]);
                if (candidate.op == Op::DynAdd && candidate.operands.size() == 2 && load_from_slot(f, candidate.operands[0], slot) &&
                    binary_value(candidate.operands[1], binary_arrays)) {
                    update = &w;
                    add = &candidate;
                }
            }
        }
        if (!reset || !update || !add || reset->block == update->block || reaches_without(f, f.entry, update->block, reset->block)) {
            continue;
        }
        // All reads of the accumulator must follow its reset.
        if (!slot_loads_dominated_by_write(f, slot, reset->block, reset->position)) {
            continue;
        }
        for (const Counter &outer : counters) {
            if (outer.init != reset->block || reaches_without(f, f.entry, update->block, outer.body)) {
                continue;
            }
            for (const Counter &inner : counters) {
                if (inner.slot == outer.slot || inner.init != outer.body || reaches_without(f, f.entry, update->block, inner.body)) {
                    continue;
                }
                // The inner body cannot restart its counter, or reach the
                // outer guard, without passing through the outer increment.
                BlockId outer_inc = InvalidBlock;
                for (const LocatedSlotWrite &w : writes[outer.slot]) {
                    if (w.block != outer.init) {
                        outer_inc = w.block;
                    }
                }
                if (outer_inc == InvalidBlock || reaches_without(f, inner.body, inner.init, outer_inc) ||
                    reaches_without(f, inner.body, outer.guard, outer_inc)) {
                    continue;
                }

                struct State {
                    BlockId block;
                    int outer;
                    int inner;
                    int additions;
                    bool first;
                };
                std::vector<State> pending{{reset->block, 100, 100, 0, true}};
                std::set<std::tuple<BlockId, int, int, int, bool>> seen;
                bool safe = true;
                while (!pending.empty() && safe) {
                    State s = pending.back();
                    pending.pop_back();
                    if (s.block == reset->block && !s.first) {
                        continue;
                    }
                    if (s.block < 0 || static_cast<size_t>(s.block) >= f.blocks.size() ||
                        !seen.emplace(s.block, s.outer, s.inner, s.additions, s.first).second) {
                        continue;
                    }
                    if (seen.size() > 20000) {
                        safe = false;
                        break;
                    }
                    const Block &b = f.blocks[s.block];
                    for (ValueId id : b.insts) {
                        const Inst &in = f.inst(id);
                        if (in.op == Op::StoreImmSlot) {
                            if (in.imm_u32 == outer.slot) {
                                s.outer = static_cast<int>(in.imm_int);
                            }
                            if (in.imm_u32 == inner.slot) {
                                s.inner = static_cast<int>(in.imm_int);
                            }
                        } else if (in.op == Op::StoreSlot && in.operands.size() == 1) {
                            if (in.imm_u32 == outer.slot) {
                                ++s.outer;
                            }
                            if (in.imm_u32 == inner.slot) {
                                ++s.inner;
                            }
                        }
                        if (id == update->id && ++s.additions > 32) {
                            safe = false;
                            break;
                        }
                    }
                    if (!safe) {
                        break;
                    }
                    if (s.outer < -16 || s.outer > 100 || s.inner < -16 || s.inner > 100) {
                        safe = false;
                        break;
                    }
                    if (b.terminator == InvalidValue) {
                        continue;
                    }
                    const Inst &term = f.inst(b.terminator);
                    if (term.op == Op::Jump) {
                        pending.push_back({term.target0, s.outer, s.inner, s.additions, false});
                    } else if (term.op == Op::Branch) {
                        int decision = -1;
                        if (s.block == outer.guard || s.block == inner.guard) {
                            const Inst &cmp = f.inst(term.operands[0]);
                            const int value = s.block == outer.guard ? s.outer : s.inner;
                            const int limit = static_cast<int>(f.inst(cmp.operands[1]).imm_int);
                            if (value == 100) {
                                safe = false;
                                break;
                            }
                            decision = cmp.op == Op::DynCmpLe ? value <= limit : value < limit;
                        }
                        if (decision != 0) {
                            pending.push_back({term.target0, s.outer, s.inner, s.additions, false});
                        }
                        if (decision != 1) {
                            pending.push_back({term.target1, s.outer, s.inner, s.additions, false});
                        }
                    } else if (term.op != Op::Return) {
                        safe = false;
                    }
                }
                if (safe) {
                    add->proven_int48 = true;
                    break;
                }
            }
            if (add->proven_int48) {
                break;
            }
        }
    }
}

bool is_const(Op op) {
    return op == Op::IConst || op == Op::FConst || op == Op::BConst || op == Op::NConst;
}

bool is_pure_stack_value(Op op) {
    switch (op) {
        case Op::IConst:
        case Op::FConst:
        case Op::BConst:
        case Op::NConst:
        case Op::LoadConst:
        case Op::Dup:
            return true;
        default:
            return false;
    }
}

bool is_foldable_binary(Op op) {
    switch (op) {
        case Op::DynAdd:
        case Op::DynSub:
        case Op::DynMul:
        case Op::DynMod:
        case Op::DynDiv:
        case Op::DynCmpLt:
        case Op::DynCmpLe:
        case Op::DynCmpGt:
        case Op::DynCmpGe:
        case Op::DynCmpEq:
        case Op::DynCmpNe:
        case Op::IAdd:
        case Op::ISub:
        case Op::IMul:
        case Op::IMod:
        case Op::ICmpLt:
        case Op::ICmpLe:
        case Op::ICmpGt:
        case Op::ICmpGe:
        case Op::ICmpEq:
        case Op::ICmpNe:
            return true;
        default:
            return false;
    }
}

bool is_nonfolding_binary(Op op) {
    switch (op) {
        case Op::IAnd:
        case Op::IOr:
        case Op::IXor:
        case Op::IShl:
        case Op::IShr:
        case Op::StrConcat:
        case Op::Pow:
            return true;
        default:
            return false;
    }
}

bool numeric_const(const Inst &in) {
    return in.op == Op::IConst || in.op == Op::FConst;
}

double const_number(const Inst &in) {
    return in.op == Op::IConst ? static_cast<double>(in.imm_int) : in.imm_float;
}

bool truthy_const(const Inst &in) {
    switch (in.op) {
        case Op::IConst:
            return in.imm_int != 0;
        case Op::FConst:
            return in.imm_float != 0.0;
        case Op::BConst:
            return in.imm_int != 0;
        case Op::NConst:
            return false;
        default:
            return true;
    }
}

Inst make_int_const(int64_t v, size_t pc) {
    Inst out;
    out.op = Op::IConst;
    out.type = Ty::Int48;
    out.imm_int = v;
    out.bytecode_pc = pc;
    return out;
}

Inst make_float_const(double v, size_t pc) {
    Inst out;
    out.op = Op::FConst;
    out.type = Ty::Float;
    out.imm_float = v;
    out.bytecode_pc = pc;
    return out;
}

Inst make_bool_const(bool v, size_t pc) {
    Inst out;
    out.op = Op::BConst;
    out.type = Ty::Bool;
    out.imm_int = v ? 1 : 0;
    out.bytecode_pc = pc;
    return out;
}

// `overflowed` = exact integer result didn't fit int64 (so certainly not int48)
Inst number_result_checked(bool overflowed, int64_t v, double fallback, size_t pc) {
    if (!overflowed && fits_int48_i64(v)) {
        return make_int_const(v, pc);
    }
    return make_float_const(fallback, pc);
}

bool fold_binary_const(Op op, const Inst &lhs, const Inst &rhs, size_t pc, Inst &out) {
    switch (op) {
        case Op::DynAdd:
            if (lhs.op == Op::IConst && rhs.op == Op::IConst) {
                int64_t r;
                bool ovf = add_overflow_i64(lhs.imm_int, rhs.imm_int, &r);
                out = number_result_checked(ovf, r, static_cast<double>(lhs.imm_int) + static_cast<double>(rhs.imm_int), pc);
                return true;
            }
            if (numeric_const(lhs) && numeric_const(rhs)) {
                out = make_float_const(const_number(lhs) + const_number(rhs), pc);
                return true;
            }
            return false;
        case Op::DynSub:
            if (lhs.op == Op::IConst && rhs.op == Op::IConst) {
                int64_t r;
                bool ovf = sub_overflow_i64(lhs.imm_int, rhs.imm_int, &r);
                out = number_result_checked(ovf, r, static_cast<double>(lhs.imm_int) - static_cast<double>(rhs.imm_int), pc);
                return true;
            }
            if (numeric_const(lhs) && numeric_const(rhs)) {
                out = make_float_const(const_number(lhs) - const_number(rhs), pc);
                return true;
            }
            return false;
        case Op::DynMul:
            if (lhs.op == Op::IConst && rhs.op == Op::IConst) {
                int64_t r;
                if (mul_overflow_i48(lhs.imm_int, rhs.imm_int, &r)) {
                    out = make_float_const(static_cast<double>(lhs.imm_int) * static_cast<double>(rhs.imm_int), pc);
                } else {
                    out = make_int_const(r, pc);
                }
                return true;
            }
            if (numeric_const(lhs) && numeric_const(rhs)) {
                out = make_float_const(const_number(lhs) * const_number(rhs), pc);
                return true;
            }
            return false;
        case Op::DynMod:
            if (lhs.op == Op::IConst && rhs.op == Op::IConst) {
                if (rhs.imm_int == 0) {
                    out = make_float_const(std::nan(""), pc);
                } else {
                    out = make_int_const(lhs.imm_int % rhs.imm_int, pc);
                }
                return true;
            }
            if (numeric_const(lhs) && numeric_const(rhs)) {
                out = make_float_const(std::fmod(const_number(lhs), const_number(rhs)), pc);
                return true;
            }
            return false;
        case Op::DynDiv:
            if (numeric_const(lhs) && numeric_const(rhs)) {
                double rn = const_number(rhs);
                if (rn == 0.0) {
                    out = make_float_const(std::nan(""), pc);
                } else if (lhs.op == Op::IConst && rhs.op == Op::IConst && lhs.imm_int % rhs.imm_int == 0) {
                    out = make_int_const(lhs.imm_int / rhs.imm_int, pc);
                } else {
                    out = make_float_const(const_number(lhs) / rn, pc);
                }
                return true;
            }
            return false;
        case Op::DynCmpLt:
        case Op::DynCmpLe:
        case Op::DynCmpGt:
        case Op::DynCmpGe: {
            if (!numeric_const(lhs) || !numeric_const(rhs)) {
                return false;
            }
            const double ln = const_number(lhs);
            const double rn = const_number(rhs);
            const bool res = op == Op::DynCmpLt ? ln < rn : op == Op::DynCmpLe ? ln <= rn : op == Op::DynCmpGt ? ln > rn : ln >= rn;
            out = make_bool_const(res, pc);
            return true;
        }
        case Op::DynCmpEq:
        case Op::DynCmpNe: {
            bool known = false;
            bool eq = false;
            if (numeric_const(lhs) && numeric_const(rhs)) {
                known = true;
                eq = const_number(lhs) == const_number(rhs);
            } else if (lhs.op == rhs.op && (lhs.op == Op::BConst || lhs.op == Op::NConst)) {
                known = true;
                eq = lhs.op == Op::NConst || lhs.imm_int == rhs.imm_int;
            }
            if (!known) {
                return false;
            }
            out = make_bool_const(op == Op::DynCmpEq ? eq : !eq, pc);
            return true;
        }
        case Op::IAdd:
            if (lhs.op == Op::IConst && rhs.op == Op::IConst) {
                int64_t r;
                if (!add_overflow_i64(lhs.imm_int, rhs.imm_int, &r) && fits_int48_i64(r)) {
                    out = make_int_const(r, pc);
                    return true;
                }
            }
            return false;
        case Op::ISub:
            if (lhs.op == Op::IConst && rhs.op == Op::IConst) {
                int64_t r;
                if (!sub_overflow_i64(lhs.imm_int, rhs.imm_int, &r) && fits_int48_i64(r)) {
                    out = make_int_const(r, pc);
                    return true;
                }
            }
            return false;
        case Op::IMul:
            if (lhs.op == Op::IConst && rhs.op == Op::IConst) {
                int64_t r;
                if (!mul_overflow_i48(lhs.imm_int, rhs.imm_int, &r)) {
                    out = make_int_const(r, pc);
                    return true;
                }
            }
            return false;
        case Op::IMod:
            if (lhs.op == Op::IConst && rhs.op == Op::IConst && rhs.imm_int != 0) {
                out = make_int_const(lhs.imm_int % rhs.imm_int, pc);
                return true;
            }
            return false;
        case Op::ICmpLt:
        case Op::ICmpLe:
        case Op::ICmpGt:
        case Op::ICmpGe:
        case Op::ICmpEq:
        case Op::ICmpNe: {
            if (lhs.op != Op::IConst || rhs.op != Op::IConst) {
                return false;
            }
            const int64_t li = lhs.imm_int;
            const int64_t ri = rhs.imm_int;
            const bool res = op == Op::ICmpLt   ? li < ri
                             : op == Op::ICmpLe ? li <= ri
                             : op == Op::ICmpGt ? li > ri
                             : op == Op::ICmpGe ? li >= ri
                             : op == Op::ICmpEq ? li == ri
                                                : li != ri;
            out = make_bool_const(res, pc);
            return true;
        }
        default:
            return false;
    }
}

struct StackEntry {
    ValueId value = InvalidValue;
    bool removable = false;
};

bool simplify_block(Func &f, Block &b) {
    bool changed = false;
    std::vector<ValueId> old = b.insts;
    std::vector<ValueId> body;
    std::vector<StackEntry> stack;

    auto push_existing = [&](ValueId v, bool removable) {
        body.push_back(v);
        stack.push_back({v, removable});
    };
    auto clear_removable = [&]() {
        for (StackEntry &e : stack) {
            e.removable = false;
        }
    };

    for (ValueId v : old) {
        Inst &in = f.inst(v);
        switch (in.op) {
            case Op::IConst:
            case Op::FConst:
            case Op::BConst:
            case Op::NConst:
            case Op::LoadConst:
                push_existing(v, true);
                break;
            case Op::LoadSlot:
                push_existing(v, false);
                break;
            case Op::LoadGlobal:
                push_existing(v, false);
                break;
            case Op::LoadCapture:
                push_existing(v, false);
                break;
            case Op::LoadBuiltin:
                push_existing(v, false);
                break;
            case Op::MakeRegex:
            case Op::MakeKvPairs:
            case Op::Spawn:
                push_existing(v, false);
                break;
            case Op::MakeClosure:
                push_existing(v, false);
                break;
            case Op::Dup:
                if (stack.empty()) {
                    push_existing(v, false);
                    break;
                }
                body.push_back(v);
                stack.push_back({v, true});
                break;
            case Op::Pop:
                if (stack.empty()) {
                    body.push_back(v);
                    break;
                }
                if (stack.back().removable && !body.empty() && body.back() == stack.back().value) {
                    body.pop_back();
                    stack.pop_back();
                    changed = true;
                } else {
                    body.push_back(v);
                    stack.pop_back();
                    clear_removable();
                }
                break;
            case Op::StoreSlot:
                body.push_back(v);
                clear_removable();
                break;
            case Op::StrAppendSlot:
            case Op::StrAppendGlobal:
                if (stack.empty()) {
                    body.push_back(v);
                    break;
                }
                stack.pop_back();
                push_existing(v, false);
                break;
            case Op::StoreGlobal:
                body.push_back(v);
                clear_removable();
                break;
            case Op::StoreCapture:
                body.push_back(v);
                clear_removable();
                break;
            case Op::Not:
                if (stack.empty()) {
                    body.push_back(v);
                    break;
                }
                if (stack.back().removable && !body.empty() && body.back() == stack.back().value && f.inst(stack.back().value).op == Op::BConst) {
                    bool bv = f.inst(stack.back().value).imm_int != 0;
                    body.pop_back();
                    stack.pop_back();
                    Inst folded = make_bool_const(!bv, in.bytecode_pc);
                    folded.result = v;
                    f.inst(v) = std::move(folded);
                    push_existing(v, true);
                    changed = true;
                    break;
                }
                stack.pop_back();
                push_existing(v, false);
                break;
            case Op::IsNone:
            case Op::CheckType:
            case Op::VariantTag:
            case Op::VariantEnum:
            case Op::VariantData:
            case Op::INeg:
            case Op::INot:
            case Op::FormatValue:
            case Op::IterArray:
                if (stack.empty()) {
                    body.push_back(v);
                    break;
                }
                stack.pop_back();
                push_existing(v, false);
                break;
            case Op::Call: {
                size_t n = static_cast<size_t>(in.imm_u32) + 1;
                if (stack.size() < n) {
                    body.push_back(v);
                    stack.clear();
                    break;
                }
                for (size_t i = 0; i < n; i++) {
                    stack.pop_back();
                }
                push_existing(v, false);
                break;
            }
            case Op::CallSpread:
                if (stack.size() < 2) {
                    body.push_back(v);
                    stack.clear();
                    break;
                }
                stack.pop_back();
                stack.pop_back();
                push_existing(v, false);
                break;
            case Op::CallMethod: {
                size_t n = static_cast<size_t>(in.imm_int) + 1;
                if (stack.size() < n) {
                    body.push_back(v);
                    stack.clear();
                    break;
                }
                for (size_t i = 0; i < n; i++) {
                    stack.pop_back();
                }
                push_existing(v, false);
                break;
            }
            case Op::LoadIndex:
                if (stack.size() < 2) {
                    body.push_back(v);
                    stack.clear();
                    break;
                }
                stack.pop_back();
                stack.pop_back();
                push_existing(v, false);
                break;
            case Op::ArrayPush:
            case Op::ArraySpread:
            case Op::ObjectSpread:
            case Op::ObjectSet:
                if (stack.size() < 2) {
                    body.push_back(v);
                    stack.clear();
                    break;
                }
                stack.pop_back();
                stack.pop_back();
                push_existing(v, false);
                break;
            case Op::StoreIndex:
                if (stack.size() < 3) {
                    body.push_back(v);
                    stack.clear();
                    break;
                }
                stack.pop_back();
                stack.pop_back();
                body.push_back(v);
                clear_removable();
                break;
            case Op::MakeArray:
            case Op::MakeObject: {
                size_t n = in.op == Op::MakeArray ? static_cast<size_t>(in.imm_u32) : static_cast<size_t>(in.imm_u32) * 2;
                if (stack.size() < n) {
                    body.push_back(v);
                    stack.clear();
                    break;
                }
                for (size_t i = 0; i < n; i++) {
                    stack.pop_back();
                }
                push_existing(v, false);
                break;
            }
            default:
                if ((is_foldable_binary(in.op) || is_nonfolding_binary(in.op)) && stack.size() >= 2) {
                    StackEntry rhs = stack.back();
                    StackEntry lhs = stack[stack.size() - 2];
                    Inst folded;
                    bool operands_are_trailing = body.size() >= 2 && body[body.size() - 2] == lhs.value && body[body.size() - 1] == rhs.value;
                    if (is_foldable_binary(in.op) && lhs.removable && rhs.removable && operands_are_trailing &&
                        fold_binary_const(in.op, f.inst(lhs.value), f.inst(rhs.value), in.bytecode_pc, folded)) {
                        body.pop_back();
                        body.pop_back();
                        stack.pop_back();
                        stack.pop_back();
                        folded.result = v;
                        f.inst(v) = std::move(folded);
                        push_existing(v, true);
                        changed = true;
                        break;
                    }
                    stack.pop_back();
                    stack.pop_back();
                    push_existing(v, is_pure_stack_value(in.op));
                    break;
                }
                body.push_back(v);
                clear_removable();
                break;
        }
    }

    if (body != b.insts) {
        b.insts = std::move(body);
        changed = true;
    }
    return changed;
}

bool eliminate_slot_round_trips(Func &f, Block &b) {
    bool changed = false;
    std::vector<ValueId> body;
    std::unordered_map<ValueId, ValueId> remap;
    body.reserve(b.insts.size());

    for (size_t i = 0; i < b.insts.size();) {
        if (i + 2 < b.insts.size()) {
            const Inst &a = f.inst(b.insts[i]);
            const Inst &mid = f.inst(b.insts[i + 1]);
            const Inst &c = f.inst(b.insts[i + 2]);

            // StoreSlot leaves the stored value on the VM stack. A following
            // Pop + LoadSlot of the same slot can be dropped and the original
            // stored value remains on top of the stack for the consumer.
            if (a.op == Op::StoreSlot && mid.op == Op::Pop && c.op == Op::LoadSlot && a.imm_u32 == c.imm_u32) {
                body.push_back(b.insts[i]);
                remap[b.insts[i + 2]] = a.operands[0];
                i += 3;
                changed = true;
                continue;
            }

            // `x = x` used as a statement lowers to LoadSlot, StoreSlot, Pop.
            // The slot and final stack are unchanged, so all three helpers are
            // dead. Keep this exact and local to avoid crossing side effects.
            if (a.op == Op::LoadSlot && mid.op == Op::StoreSlot && c.op == Op::Pop && a.imm_u32 == mid.imm_u32) {
                i += 3;
                changed = true;
                continue;
            }
        }

        body.push_back(b.insts[i]);
        i++;
    }

    if (changed) {
        b.insts = std::move(body);
        for (Inst &in : f.insts) {
            for (ValueId &operand : in.operands) {
                auto it = remap.find(operand);
                if (it != remap.end()) {
                    operand = it->second;
                }
            }
        }
    }
    return changed;
}

// Fuse producer -> StoreSlot -> Pop trios into a single fused store op that
// writes the slot directly, bypassing the operand stack. Fires only when the
// producer's SSA value has no other users in the block.
//
// Recognized shapes (i, i+1, i+2 must be a contiguous triple in b.insts):
//   IConst v; StoreSlot v @X; Pop v      ->  StoreImmSlot #imm -> @X
//   BConst v; StoreSlot v @X; Pop v      ->  StoreBImmSlot #imm -> @X
//   NConst v; StoreSlot v @X; Pop v      ->  StoreNSlot -> @X
//   LoadConst v @K; StoreSlot v @X; Pop  ->  StoreCSlot const#K -> @X
//   LoadSlot v @Y; StoreSlot v @X; Pop v ->  CopySlot @Y -> @X   (X != Y, X == Y is eliminated by eliminate_slot_round_trips)
bool slot_aliased(const Func &f, uint32_t slot) {
    return slot < f.captured_local_slots.size() && f.captured_local_slots[slot] != 0;
}

bool fuse_slot_stores(Func &f, Block &b) {
    bool changed = false;
    std::vector<ValueId> body;
    body.reserve(b.insts.size());

    // Cheap in-block user check: does any inst outside {store_i, pop_i} reference
    // the producer's ValueId? For the patterns we match, the producer is at
    // position i; the store is at i+1 and consumes it; the pop is at i+2 and
    // consumes it. In stack-machine IR the only other in-block users would be
    // subsequent ops; we scan forward from i+3. Terminators can also read it.
    auto no_other_users = [&](ValueId prod, size_t after_idx) -> bool {
        for (size_t j = after_idx; j < b.insts.size(); j++) {
            const Inst &in = f.inst(b.insts[j]);
            for (ValueId o : in.operands) {
                if (o == prod) {
                    return false;
                }
            }
        }
        if (b.terminator != InvalidValue) {
            const Inst &t = f.inst(b.terminator);
            for (ValueId o : t.operands) {
                if (o == prod) {
                    return false;
                }
            }
        }
        for (const Block &ob : f.blocks) {
            for (ValueId phi : ob.phis) {
                const Inst &pi = f.inst(phi);
                for (ValueId o : pi.operands) {
                    if (o == prod) {
                        return false;
                    }
                }
            }
        }
        return true;
    };

    for (size_t i = 0; i < b.insts.size();) {
        if (i + 2 < b.insts.size()) {
            const Inst &a = f.inst(b.insts[i]);
            const Inst &mid = f.inst(b.insts[i + 1]);
            const Inst &c = f.inst(b.insts[i + 2]);
            ValueId prod_id = b.insts[i];

            bool prod_is_const = (a.op == Op::IConst || a.op == Op::BConst || a.op == Op::NConst || a.op == Op::LoadConst || a.op == Op::LoadSlot);

            // the fused forms (StoreImmSlot/StoreCSlot/CopySlot/...) write raw slot
            // memory and would silently skip the cell write-through
            if (prod_is_const && mid.op == Op::StoreSlot && c.op == Op::Pop && !mid.operands.empty() && mid.operands[0] == prod_id && !c.operands.empty() &&
                c.operands[0] == prod_id && !slot_aliased(f, mid.imm_u32) && no_other_users(prod_id, i + 3)) {
                // Snapshot immediates BEFORE add_inst() may reallocate f.insts.
                Op prod_op = a.op;
                int64_t prod_imm_int = a.imm_int;
                uint32_t prod_imm_u32 = a.imm_u32;
                uint32_t dst_slot = mid.imm_u32;
                size_t bpc = mid.bytecode_pc;

                Inst fused;
                fused.bytecode_pc = bpc;
                fused.imm_u32 = dst_slot;
                switch (prod_op) {
                    case Op::IConst:
                        fused.op = Op::StoreImmSlot;
                        fused.imm_int = prod_imm_int;
                        break;
                    case Op::BConst:
                        fused.op = Op::StoreBImmSlot;
                        fused.imm_int = prod_imm_int ? 1 : 0;
                        break;
                    case Op::NConst:
                        fused.op = Op::StoreNSlot;
                        break;
                    case Op::LoadConst:
                        fused.op = Op::StoreCSlot;
                        fused.imm_int = static_cast<int64_t>(prod_imm_u32); // const pool idx
                        break;
                    case Op::LoadSlot:
                        // Skip the copy-to-self case: eliminate_slot_round_trips
                        // handles LoadSlot @X; StoreSlot @X; Pop as a no-op.
                        if (prod_imm_u32 == dst_slot) {
                            goto no_fuse;
                        }
                        // CopySlot reads the source slot raw, bypassing its cell
                        if (slot_aliased(f, prod_imm_u32)) {
                            goto no_fuse;
                        }
                        fused.op = Op::CopySlot;
                        fused.imm_int = static_cast<int64_t>(prod_imm_u32); // src slot
                        break;
                    default:
                        goto no_fuse;
                }
                {
                    ValueId fused_id = f.add_inst(std::move(fused));
                    body.push_back(fused_id);
                    i += 3;
                    changed = true;
                    continue;
                }
            no_fuse:;
            }
        }
        body.push_back(b.insts[i]);
        i++;
    }
    if (changed) {
        b.insts = std::move(body);
    }
    return changed;
}

bool fold_branch(Func &f, Block &b) {
    if (b.terminator == InvalidValue) {
        return false;
    }
    Inst &t = f.inst(b.terminator);
    if (t.op != Op::Branch || t.operands.empty() || b.insts.empty()) {
        return false;
    }
    ValueId cond = t.operands[0];
    if (b.insts.back() != cond) {
        return false;
    }
    if (t.target0 == t.target1 && t.target0 != InvalidBlock) {
        const Inst &ci = f.inst(cond);
        const bool pure_icmp =
            (ci.op == Op::ICmpEq || ci.op == Op::ICmpNe || ci.op == Op::ICmpLt || ci.op == Op::ICmpLe || ci.op == Op::ICmpGt || ci.op == Op::ICmpGe) &&
            ci.operands.size() == 2 && b.insts.size() >= 3 && b.insts[b.insts.size() - 3] == ci.operands[0] && b.insts[b.insts.size() - 2] == ci.operands[1];
        if (pure_icmp) {
            const Op o0 = f.inst(ci.operands[0]).op;
            const Op o1 = f.inst(ci.operands[1]).op;
            auto is_pure_leaf = [](Op op) { return op == Op::LoadSlot || op == Op::IConst || op == Op::BConst; };
            if (is_pure_leaf(o0) && is_pure_leaf(o1)) {
                b.insts.resize(b.insts.size() - 3);
                t.op = Op::Jump;
                t.operands.clear();
                t.target1 = InvalidBlock;
                b.succs.clear();
                b.succs.push_back(t.target0);
                return true;
            }
        }
    }
    if (!is_const(f.inst(cond).op)) {
        return false;
    }
    bool take_true = truthy_const(f.inst(cond));
    BlockId taken = take_true ? t.target0 : t.target1;
    BlockId untaken = take_true ? t.target1 : t.target0;
    if (untaken != taken && untaken >= 0 && static_cast<size_t>(untaken) < f.blocks.size()) {
        Block &U = f.blocks[untaken];
        for (size_t pi = 0; pi < U.preds.size(); ++pi) {
            if (U.preds[pi] == b.id) {
                U.preds.erase(U.preds.begin() + static_cast<std::ptrdiff_t>(pi));
                for (ValueId pv : U.phis) {
                    Inst &phi = f.inst(pv);
                    if (pi < phi.operands.size()) {
                        phi.operands.erase(phi.operands.begin() + static_cast<std::ptrdiff_t>(pi));
                    }
                }
                break;
            }
        }
    }
    b.insts.pop_back();
    t.op = Op::Jump;
    t.operands.clear();
    t.target0 = taken;
    t.target1 = InvalidBlock;
    b.succs.clear();
    b.succs.push_back(t.target0);
    return true;
}

BlockId jump_thread_target(const Func &f, BlockId target) {
    BlockId cur = target;
    for (size_t depth = 0; depth < f.blocks.size(); depth++) {
        if (cur < 0 || static_cast<size_t>(cur) >= f.blocks.size()) {
            return target;
        }
        const Block &b = f.blocks[cur];
        if (!b.phis.empty() || !b.insts.empty() || b.terminator == InvalidValue) {
            return cur;
        }
        const Inst &t = f.inst(b.terminator);
        if (t.op != Op::Jump || t.target0 == cur) {
            return cur;
        }
        cur = t.target0;
    }
    return target; // cycle guard
}

bool thread_jumps(Func &f) {
    bool changed = false;
    for (Block &b : f.blocks) {
        if (b.terminator == InvalidValue) {
            continue;
        }
        Inst &t = f.inst(b.terminator);
        if (t.op == Op::Jump) {
            BlockId nt = jump_thread_target(f, t.target0);
            if (nt != t.target0) {
                t.target0 = nt;
                b.succs.clear();
                b.succs.push_back(nt);
                changed = true;
            }
        } else if (t.op == Op::Branch) {
            BlockId nt0 = jump_thread_target(f, t.target0);
            BlockId nt1 = jump_thread_target(f, t.target1);
            if (nt0 != t.target0 || nt1 != t.target1) {
                t.target0 = nt0;
                t.target1 = nt1;
                b.succs.clear();
                b.succs.push_back(nt0);
                b.succs.push_back(nt1);
                changed = true;
            }
        }
    }
    return changed;
}

// Local (within-block) constant propagation through slots.
// Between a StoreSlot of a constant and the next StoreSlot to that slot,
// every LoadSlot of it yields that constant, so the load is rewritten in place to a copy of the constant.
// This is stack-safe within a block (a LoadSlot and a constant both push exactly one value).
bool propagate_slot_consts(Func &f, Block &b) {
    bool changed = false;
    std::unordered_map<uint32_t, ValueId> known; // slot -> const-valued inst id
    for (ValueId v : b.insts) {
        Inst &in = f.inst(v);
        if (in.op == Op::LoadSlot) {
            if (slot_aliased(f, in.imm_u32)) {
                continue; // a call may have rewritten the cell; the load must stand
            }
            auto it = known.find(in.imm_u32);
            if (it != known.end()) {
                const Inst &c = f.inst(it->second);
                in.op = c.op; // rewrite load -> constant, keeping this value's id
                in.type = c.type;
                in.imm_int = c.imm_int;
                in.imm_float = c.imm_float;
                in.operands.clear();
                changed = true;
            }
        } else if (in.op == Op::StoreSlot) {
            ValueId sv = in.operands.empty() ? InvalidValue : in.operands[0];
            if (sv != InvalidValue && is_const(f.inst(sv).op) && !slot_aliased(f, in.imm_u32)) {
                known[in.imm_u32] = sv;
            } else {
                known.erase(in.imm_u32);
            }
        } else if (in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot || in.op == Op::CopySlot ||
                   in.op == Op::StrAppendSlot) {
            known.erase(in.imm_u32);
        }
    }
    return changed;
}

// Dead store elimination: a StoreSlot to a slot that is never read (no LoadSlot anywhere)
//  and is not captured by a closure is unobservable, since a non-aliased slot is purely function-local.
//
// StoreSlot is stack-neutral (it peeks), so dropping it preserves the value stack, the peeked value stays on the stack.
// Composes with const-prop and DCE (which then removes the now-unused value + its Pop).
bool eliminate_dead_stores(Func &f) {
    std::vector<bool> loaded(f.num_slots, false);
    // An aliased slot's store also writes its upvalue cell, which a closure can read
    // even if this function never loads the slot again, so it is never unobservable.
    for (uint32_t sl = 0; sl < f.num_slots; sl++) {
        if (slot_aliased(f, sl)) {
            loaded[sl] = true;
        }
    }
    for (const Inst &in : f.insts) {
        if ((in.op == Op::LoadSlot || in.op == Op::StrAppendSlot) && in.imm_u32 < loaded.size()) {
            loaded[in.imm_u32] = true;
        } else if (in.op == Op::CopySlot && static_cast<uint32_t>(in.imm_int) < loaded.size()) {
            loaded[static_cast<uint32_t>(in.imm_int)] = true;
        }
    }
    bool changed = false;
    for (Block &b : f.blocks) {
        std::vector<ValueId> body;
        body.reserve(b.insts.size());
        for (ValueId v : b.insts) {
            const Inst &in = f.inst(v);
            if (in.op == Op::StoreSlot && in.imm_u32 < loaded.size() && !loaded[in.imm_u32]) {
                changed = true; // unobservable write -> drop
                continue;
            }
            body.push_back(v);
        }
        if (body.size() != b.insts.size()) {
            b.insts = std::move(body);
        }
    }
    return changed;
}

void rebuild_preds(Func &f);

// Local value numbering (within-block CSE). Simulates the block's operand stack,
// giving each value an exact integer value-number.
// When a freshly pushed value equals the entry directly below it on the stack (i.e.
// a sub-expression was recomputed immediately after an identical one), its whole
// span is replaced by a single Dup of that lower value.
bool local_value_numbering(Func &f, Block &b) {
    std::unordered_map<std::string, int> vnmap;
    int next_vn = 0;
    auto getvn = [&](const std::string &key) -> int {
        auto it = vnmap.find(key);
        if (it != vnmap.end()) {
            return it->second;
        }
        return vnmap[key] = next_vn++;
    };
    std::unordered_map<uint32_t, int> slot_version;
    auto slot_ver = [&](uint32_t s) -> int {
        auto it = slot_version.find(s);
        return it == slot_version.end() ? 0 : it->second;
    };
    auto bump_aliased_slots = [&]() {
        for (uint32_t sl = 0; sl < f.num_slots; sl++) {
            if (slot_aliased(f, sl)) {
                slot_version[sl]++;
            }
        }
    };

    struct E {
        int vn;
        ValueId vid;
        size_t body_pos; // index in `body` where this value's sub-expression begins
    };
    std::vector<E> st;
    std::vector<ValueId> body;
    bool changed = false;

    auto push_leaf = [&](ValueId v, int vn) {
        // CSE a leaf (const / LoadSlot) that re-pushes the value already on top.
        if (!st.empty() && st.back().vn == vn) {
            Inst dup;
            dup.op = Op::Dup;
            dup.operands = {st.back().vid};
            dup.bytecode_pc = f.inst(v).bytecode_pc;
            dup.type = f.inst(v).type;
            dup.result = v;
            f.inst(v) = std::move(dup);
            body.push_back(v);
            st.push_back({vn, v, body.size() - 1});
            changed = true;
        } else {
            body.push_back(v);
            st.push_back({vn, v, body.size() - 1});
        }
    };

    for (ValueId v : b.insts) {
        Inst &in = f.inst(v);
        switch (in.op) {
            case Op::IConst:
                push_leaf(v, getvn("i:" + std::to_string(in.imm_int)));
                break;
            case Op::FConst: {
                int64_t bits;
                memcpy(&bits, &in.imm_float, sizeof(bits));
                push_leaf(v, getvn("f:" + std::to_string(bits)));
                break;
            }
            case Op::BConst:
                push_leaf(v, getvn("b:" + std::to_string(in.imm_int)));
                break;
            case Op::NConst:
                push_leaf(v, getvn("none"));
                break;
            case Op::LoadConst:
                push_leaf(v, getvn("const:" + std::to_string(in.imm_u32)));
                break;
            case Op::LoadSlot:
                push_leaf(v, getvn("ld:" + std::to_string(in.imm_u32) + ":" + std::to_string(slot_ver(in.imm_u32))));
                break;
            case Op::LoadGlobal:
                push_leaf(v, getvn("global:" + std::to_string(in.imm_u32)));
                break;
            case Op::LoadCapture:
                // Capture cell idx is fixed for the whole function body, so
                // "capture:idx" is a stable key like a global.
                // The immediate-CSE window only fires against a matching stack top.
                // StoreCapture (clears vnmap) and Call (pushes a distinct vn) both break it.
                push_leaf(v, getvn("capture:" + std::to_string(in.imm_u32)));
                break;
            case Op::LoadBuiltin:
                push_leaf(v, getvn("builtin:" + std::to_string(in.imm_u32)));
                break;
            case Op::VariantTag:
            case Op::VariantEnum:
            case Op::VariantData: {
                if (st.empty()) {
                    body.push_back(v);
                    st.clear();
                    break;
                }
                E a = st.back();
                st.pop_back();
                in.operands = {a.vid};
                int vn = getvn(std::to_string(static_cast<int>(in.op)) + ":" + std::to_string(a.vn));
                body.push_back(v);
                st.push_back({vn, v, a.body_pos});
                break;
            }
            case Op::CheckType: {
                if (st.empty()) {
                    body.push_back(v);
                    st.clear();
                    break;
                }
                E a = st.back();
                st.pop_back();
                in.operands = {a.vid};
                int vn = getvn("checktype:" + std::to_string(in.imm_u32) + ":" + std::to_string(in.imm_int) + ":" + std::to_string(a.vn));
                body.push_back(v);
                st.push_back({vn, v, a.body_pos});
                break;
            }
            case Op::MakeRegex:
            case Op::MakeKvPairs:
            case Op::Spawn: {
                // Fresh allocation / nested execution: never CSE.
                const bool consumes = in.op != Op::MakeRegex;
                if (consumes) {
                    if (st.empty()) {
                        body.push_back(v);
                        st.clear();
                        break;
                    }
                    E a = st.back();
                    st.pop_back();
                    in.operands = {a.vid};
                }
                if (in.op == Op::Spawn) {
                    vnmap.clear();
                }
                body.push_back(v);
                st.push_back({getvn("fresh:" + std::to_string(static_cast<int>(v))), v, body.size() - 1});
                break;
            }
            case Op::StrAppendGlobal: {
                vnmap.clear();
                body.push_back(v);
                if (st.empty()) {
                    st.clear();
                } else {
                    E rhs = st.back();
                    st.pop_back();
                    in.operands = {rhs.vid};
                    st.push_back({getvn("strappg:" + std::to_string(static_cast<int>(v))), v, body.size() - 1});
                }
                break;
            }
            case Op::ObjectSpread:
            case Op::ObjectSet: {
                vnmap.clear();
                body.push_back(v);
                if (st.size() < 2) {
                    st.clear();
                } else {
                    E rhs = st.back();
                    st.pop_back();
                    E lhs = st.back();
                    st.pop_back();
                    in.operands = {lhs.vid, rhs.vid};
                    st.push_back({getvn("objmut:" + std::to_string(static_cast<int>(v))), v, body.size() - 1});
                }
                break;
            }
            case Op::Dup:
                body.push_back(v);
                if (st.empty()) {
                    st.clear();
                } else {
                    st.push_back({st.back().vn, v, body.size() - 1});
                }
                break;
            case Op::StoreSlot:
                // stack-neutral (peek); invalidate later loads of this slot
                slot_version[in.imm_u32] = slot_ver(in.imm_u32) + 1;
                body.push_back(v);
                break;
            case Op::StrAppendSlot:
                slot_version[in.imm_u32] = slot_ver(in.imm_u32) + 1;
                vnmap.clear();
                body.push_back(v);
                if (st.empty()) {
                    st.clear();
                } else {
                    E rhs = st.back();
                    st.pop_back();
                    in.operands = {rhs.vid};
                    st.push_back({getvn("strapp:" + std::to_string(static_cast<int>(v))), v, body.size() - 1});
                }
                break;
            case Op::StoreGlobal:
                // stack-neutral (peek); invalidate global/load-index value numbers.
                vnmap.clear();
                body.push_back(v);
                break;
            case Op::StoreCapture:
                // stack-neutral (peek); a write-through to a captured cell can be
                // observed by aliasing loads, so drop all value numbers.
                vnmap.clear();
                body.push_back(v);
                break;
            case Op::Not:
            case Op::IsNone:
            case Op::INeg:
            case Op::INot:
            case Op::FormatValue: {
                if (st.empty()) {
                    body.push_back(v);
                    st.clear();
                    break;
                }
                E a = st.back();
                st.pop_back();
                in.operands = {a.vid};
                int vn = getvn(std::to_string(static_cast<int>(in.op)) + ":" + std::to_string(a.vn));
                body.push_back(v);
                st.push_back({vn, v, a.body_pos});
                break;
            }
            case Op::Pop:
                body.push_back(v);
                if (!st.empty()) {
                    st.pop_back();
                }
                break;
            case Op::DynAdd:
            case Op::DynSub:
            case Op::DynMul:
            case Op::DynMod:
            case Op::DynDiv:
            case Op::DynCmpLt:
            case Op::DynCmpLe:
            case Op::DynCmpGt:
            case Op::DynCmpGe:
            case Op::DynCmpEq:
            case Op::DynCmpNe:
            case Op::DynStrictCmpEq:
            case Op::DynStrictCmpNe: {
                if (st.size() < 2) {
                    body.push_back(v);
                    st.clear(); // lost track -> stop CSE for the rest of the block
                    break;
                }
                E rhs = st.back();
                st.pop_back();
                E lhs = st.back();
                st.pop_back();
                in.operands = {lhs.vid, rhs.vid}; // keep operands consistent with CSE
                int o1 = lhs.vn, o2 = rhs.vn;
                if ((in.op == Op::DynAdd || in.op == Op::DynMul || in.op == Op::DynStrictCmpEq || in.op == Op::DynStrictCmpNe) && o1 > o2) {
                    std::swap(o1, o2); // commutative: normalize operand order
                }
                int vn = getvn(std::to_string(static_cast<int>(in.op)) + ":" + std::to_string(o1) + ":" + std::to_string(o2));
                size_t span_start = lhs.body_pos; // expression begins at the left operand
                // CSE: identical to the value directly below? -> replace span with Dup.
                if (!st.empty() && st.back().vn == vn) {
                    ValueId below = st.back().vid;
                    Inst dup;
                    dup.op = Op::Dup;
                    dup.operands = {below};
                    dup.bytecode_pc = in.bytecode_pc;
                    dup.type = in.type;
                    dup.result = v;
                    f.inst(v) = std::move(dup);
                    body.resize(span_start);
                    body.push_back(v);
                    st.push_back({vn, v, span_start});
                    changed = true;
                } else {
                    body.push_back(v);
                    st.push_back({vn, v, span_start});
                }
                break;
            }
            case Op::StrConcat:
            case Op::Pow:
            case Op::IAnd:
            case Op::IOr:
            case Op::IXor:
            case Op::IShl:
            case Op::IShr: {
                if (st.size() < 2) {
                    body.push_back(v);
                    st.clear();
                    break;
                }
                E rhs = st.back();
                st.pop_back();
                E lhs = st.back();
                st.pop_back();
                in.operands = {lhs.vid, rhs.vid};
                int o1 = lhs.vn, o2 = rhs.vn;
                if ((in.op == Op::IAnd || in.op == Op::IOr || in.op == Op::IXor) && o1 > o2) {
                    std::swap(o1, o2);
                }
                int vn = getvn(std::to_string(static_cast<int>(in.op)) + ":" + std::to_string(o1) + ":" + std::to_string(o2));
                body.push_back(v);
                st.push_back({vn, v, lhs.body_pos});
                break;
            }
            case Op::Call:
            case Op::CallMethod: {
                const bool is_method = in.op == Op::CallMethod;
                size_t n = (is_method ? static_cast<size_t>(in.imm_int) : static_cast<size_t>(in.imm_u32)) + 1;
                body.push_back(v);
                vnmap.clear();
                bump_aliased_slots();
                if (st.size() < n) {
                    st.clear();
                } else {
                    for (size_t i = 0; i < n; i++) {
                        st.pop_back();
                    }
                    st.push_back({getvn((is_method ? "callm:" : "call:") + std::to_string(static_cast<int>(v))), v, body.size() - 1});
                }
                break;
            }
            case Op::CallSpread:
                body.push_back(v);
                bump_aliased_slots();
                if (st.size() < 2) {
                    st.clear();
                } else {
                    E args = st.back();
                    st.pop_back();
                    E callee = st.back();
                    st.pop_back();
                    in.operands = {callee.vid, args.vid};
                    vnmap.clear();
                    st.push_back({getvn("calls:" + std::to_string(static_cast<int>(v))), v, body.size() - 1});
                }
                break;
            case Op::LoadIndex:
                body.push_back(v);
                if (st.size() < 2) {
                    st.clear();
                } else {
                    st.pop_back();
                    st.pop_back();
                    st.push_back({getvn("idx:" + std::to_string(static_cast<int>(v))), v, body.size() - 1});
                }
                break;
            case Op::ArrayPush:
            case Op::ArraySpread:
                body.push_back(v);
                if (st.size() < 2) {
                    st.clear();
                } else {
                    E iterable = st.back();
                    st.pop_back();
                    E target = st.back();
                    st.pop_back();
                    in.operands = {target.vid, iterable.vid};
                    vnmap.clear();
                    st.push_back({getvn("arraymut:" + std::to_string(static_cast<int>(v))), v, body.size() - 1});
                }
                break;
            case Op::StoreIndex:
                body.push_back(v);
                if (st.size() < 3) {
                    st.clear();
                } else {
                    st.pop_back();
                    st.pop_back();
                    // object remains on stack; unknown mutation invalidates index values
                    vnmap.clear();
                }
                break;
            case Op::MakeArray:
            case Op::MakeObject: {
                size_t n = in.op == Op::MakeArray ? static_cast<size_t>(in.imm_u32) : static_cast<size_t>(in.imm_u32) * 2;
                body.push_back(v);
                if (st.size() < n) {
                    st.clear();
                } else {
                    for (size_t i = 0; i < n; i++) {
                        st.pop_back();
                    }
                    st.push_back({getvn("agg:" + std::to_string(static_cast<int>(v))), v, body.size() - 1});
                }
                break;
            }
            case Op::MakeClosure:
                body.push_back(v);
                st.push_back({getvn("closure:" + std::to_string(static_cast<int>(v))), v, body.size() - 1});
                break;
            case Op::IterArray: {
                // Pop 1 / push 1. Use a per-instruction unique value number so it
                // is never CSE-deduped (normalizing the same object twice yields
                // distinct fresh key-arrays; two calls must not be merged).
                body.push_back(v);
                if (st.empty()) {
                    st.clear();
                } else {
                    E a = st.back();
                    st.pop_back();
                    in.operands = {a.vid};
                    st.push_back({getvn("iter:" + std::to_string(static_cast<int>(v))), v, body.size() - 1});
                }
                break;
            }
            case Op::StoreImmSlot:
            case Op::StoreBImmSlot:
            case Op::StoreNSlot:
            case Op::StoreCSlot:
            case Op::CopySlot:
                slot_version[in.imm_u32] = slot_ver(in.imm_u32) + 1;
                body.push_back(v);
                break;
            default:
                body.push_back(v);
                st.clear();
                break;
        }
    }

    if (changed && body != b.insts) {
        b.insts = std::move(body);
        return true;
    }
    return false;
}

// Phi-branch threading: collapse a merge block B of the shape
//   B: v = phi(s0..sk);  branch v ? T : F        (one phi, empty body)
// by pushing the branch into every predecessor.
//
// Requires: phi.operands[i] positionally matches B.preds[i], T and F have no
// phis, and the phi result is used only as B's branch condition (otherwise a live use dangles when B is removed).
bool thread_phi_branches(Func &f) {
    bool any = false;
    for (size_t guard = 0; guard <= f.blocks.size(); guard++) {
        rebuild_preds(f);
        bool changed = false;
        for (size_t bi = 0; bi < f.blocks.size(); bi++) {
            if (static_cast<BlockId>(bi) == f.entry) {
                continue;
            }
            Block &B = f.blocks[bi];
            if (B.preds.empty() || !B.insts.empty() || B.phis.size() != 1 || B.terminator == InvalidValue) {
                continue;
            }
            Inst &term = f.inst(B.terminator);
            if (term.op != Op::Branch || term.operands.size() != 1) {
                continue;
            }
            ValueId phi_id = B.phis[0];
            if (term.operands[0] != phi_id) {
                continue; // branch must test the phi
            }
            Inst &phi = f.inst(phi_id);
            if (phi.op != Op::Phi || phi.operands.size() != B.preds.size()) {
                continue; // desynced operands<->preds: skip (never true pre-fixpoint)
            }
            BlockId T = term.target0, F = term.target1;
            if (T < 0 || F < 0 || static_cast<size_t>(T) >= f.blocks.size() || static_cast<size_t>(F) >= f.blocks.size() || T == static_cast<BlockId>(bi) ||
                F == static_cast<BlockId>(bi)) {
                continue;
            }
            if (!f.blocks[T].phis.empty() || !f.blocks[F].phis.empty()) {
                continue; // targets would gain preds needing phi fixup
            }
            // Every predecessor must reach B via an unconditional Jump.
            bool preds_ok = true;
            for (BlockId p : B.preds) {
                if (p < 0 || static_cast<size_t>(p) >= f.blocks.size()) {
                    preds_ok = false;
                    break;
                }
                const Block &P = f.blocks[p];
                if (P.terminator == InvalidValue) {
                    preds_ok = false;
                    break;
                }
                const Inst &pt = f.inst(P.terminator);
                if (pt.op != Op::Jump || pt.target0 != static_cast<BlockId>(bi)) {
                    preds_ok = false;
                    break;
                }
            }
            if (!preds_ok) {
                continue;
            }
            // The phi result must feed nothing but B's branch condition.
            int uses = 0;
            for (const Block &blk : f.blocks) {
                for (ValueId pv : blk.phis) {
                    for (ValueId o : f.inst(pv).operands) {
                        if (o == phi_id) {
                            uses++;
                        }
                    }
                }
                for (ValueId iv : blk.insts) {
                    for (ValueId o : f.inst(iv).operands) {
                        if (o == phi_id) {
                            uses++;
                        }
                    }
                }
                if (blk.terminator != InvalidValue) {
                    for (ValueId o : f.inst(blk.terminator).operands) {
                        if (o == phi_id) {
                            uses++;
                        }
                    }
                }
            }
            if (uses != 1) {
                continue;
            }
            // Rewrite each pred's terminating Jump into the merged Branch.
            for (size_t i = 0; i < B.preds.size(); i++) {
                Block &P = f.blocks[B.preds[i]];
                Inst &pt = f.inst(P.terminator);
                pt.op = Op::Branch;
                pt.operands = {phi.operands[i]};
                pt.target0 = T;
                pt.target1 = F;
                P.succs.clear();
                P.succs.push_back(T);
                P.succs.push_back(F);
            }
            // B is now unreachable. Drop its outgoing edges so a subsequent
            // rebuild_preds cannot hand T/F a phantom predecessor before
            // dead-block removal compacts B away.
            B.succs.clear();
            B.preds.clear();
            changed = true;
            any = true;
            break; // preds mutated -> rebuild and rescan
        }
        if (!changed) {
            break;
        }
    }
    if (any) {
        rebuild_preds(f);
    }
    return any;
}

// Straight-line block merging: when A ends in an unconditional Jump to B and B's
// only predecessor is A, fuse B's body and terminator into A and drop the jump.
bool merge_blocks(Func &f) {
    std::vector<bool> removed(f.blocks.size(), false);
    bool changed = false;
    for (size_t ai = 0; ai < f.blocks.size(); ai++) {
        if (removed[ai]) {
            continue;
        }
        Block &A = f.blocks[ai];
        if (A.terminator == InvalidValue) {
            continue;
        }
        if (f.inst(A.terminator).op != Op::Jump) {
            continue;
        }
        BlockId bid = f.inst(A.terminator).target0;
        if (bid < 0 || static_cast<size_t>(bid) >= f.blocks.size() || bid == static_cast<BlockId>(ai) || bid == f.entry || removed[bid]) {
            continue;
        }
        Block &B = f.blocks[bid];
        if (B.preds.size() != 1 || B.preds[0] != static_cast<BlockId>(ai) || !B.phis.empty()) {
            continue; // B must be entered only from A
        }
        A.insts.insert(A.insts.end(), B.insts.begin(), B.insts.end());
        A.terminator = B.terminator;
        A.succs = B.succs;
        for (BlockId s : B.succs) {
            if (s >= 0 && static_cast<size_t>(s) < f.blocks.size()) {
                for (BlockId &p : f.blocks[s].preds) {
                    if (p == bid) {
                        p = static_cast<BlockId>(ai);
                    }
                }
            }
        }
        removed[bid] = true;
        B.insts.clear();
        B.terminator = InvalidValue;
        B.succs.clear();
        B.preds.clear();
        changed = true;
    }
    return changed;
}

// Remove blocks unreachable from the entry (left behind by branch-folding and jump-threading) from the IR proper.
// Compacts f.blocks and remaps every BlockId reference: Func::entry, each Block::id/succs/preds, and Jump/Branch
// terminator targets.
bool remove_unreachable_blocks(Func &f) {
    if (f.blocks.empty() || f.entry < 0 || static_cast<size_t>(f.entry) >= f.blocks.size()) {
        return false;
    }
    std::vector<bool> reach(f.blocks.size(), false);
    std::vector<BlockId> stk;
    stk.push_back(f.entry);
    reach[f.entry] = true;
    while (!stk.empty()) {
        BlockId b = stk.back();
        stk.pop_back();
        for (BlockId s : f.blocks[b].succs) {
            if (s >= 0 && static_cast<size_t>(s) < reach.size() && !reach[s]) {
                reach[s] = true;
                stk.push_back(s);
            }
        }
    }

    size_t nreach = 0;
    for (bool r : reach) {
        if (r) {
            nreach++;
        }
    }
    if (nreach == f.blocks.size()) {
        return false; // nothing unreachable
    }

    // old BlockId -> new (compacted) BlockId
    std::vector<BlockId> remap(f.blocks.size(), InvalidBlock);
    BlockId next = 0;
    for (size_t i = 0; i < f.blocks.size(); i++) {
        if (reach[i]) {
            remap[i] = next++;
        }
    }

    std::vector<Block> compact;
    compact.reserve(nreach);
    for (size_t i = 0; i < f.blocks.size(); i++) {
        if (!reach[i]) {
            continue;
        }
        Block b = std::move(f.blocks[i]);
        b.id = remap[i];
        for (BlockId &s : b.succs) {
            s = remap[s]; // every succ of a reachable block is reachable
        }
        if (!b.phis.empty() && !b.preds.empty()) {
            for (ValueId pv : b.phis) {
                Inst &phi = f.inst(pv);
                if (phi.operands.size() == b.preds.size()) {
                    std::vector<ValueId> kept;
                    kept.reserve(phi.operands.size());
                    for (size_t pi = 0; pi < b.preds.size(); ++pi) {
                        BlockId p = b.preds[pi];
                        if (p >= 0 && static_cast<size_t>(p) < reach.size() && reach[p]) {
                            kept.push_back(phi.operands[pi]);
                        }
                    }
                    phi.operands = std::move(kept);
                }
            }
        }
        if (b.terminator != InvalidValue) {
            Inst &t = f.inst(b.terminator);
            if (t.op == Op::Jump || t.op == Op::SelfTailCall) {
                t.target0 = remap[t.target0];
            } else if (t.op == Op::Branch) {
                t.target0 = remap[t.target0];
                t.target1 = remap[t.target1];
            }
        }
        b.preds.clear(); // rebuilt below
        compact.push_back(std::move(b));
    }
    f.blocks = std::move(compact);
    f.entry = remap[f.entry];
    rebuild_preds(f);
    return true;
}

void rebuild_preds(Func &f) {
    for (Block &b : f.blocks) {
        b.preds.clear();
    }
    for (Block &b : f.blocks) {
        for (BlockId s : b.succs) {
            if (s >= 0 && static_cast<size_t>(s) < f.blocks.size()) {
                f.blocks[s].preds.push_back(b.id);
            }
        }
    }
}
// Fully unroll tiny constant-trip-count (2..4) unit-step leaf loops such as
// `for (let dc = -1; dc <= 1; dc++)`. Replaces the variable loads with compile-time constants in each unrolled iteration,
// so that simplify_block + cleanup_branches can fold constant guards and branches.
bool unroll_tiny_loops(Func &f) {
    if (f.entry == InvalidBlock || f.blocks.size() > 256 || f.insts.size() > 4096) {
        return false;
    }
    rebuild_preds(f);

    bool any_unrolled = false;
    for (size_t hi = 0; hi < f.blocks.size(); ++hi) {
        const Block &H = f.blocks[hi];
        if (!H.phis.empty() || H.preds.size() != 2 || H.insts.size() != 3 || H.terminator == InvalidValue) {
            continue;
        }
        const Inst &ht = f.inst(H.terminator);
        if (ht.op != Op::Branch || ht.operands.size() != 1 || ht.operands[0] != H.insts[2] || ht.target0 == InvalidBlock || ht.target1 == InvalidBlock ||
            ht.target0 == H.id || ht.target1 == H.id || ht.target0 == ht.target1) {
            continue;
        }
        const Inst &h0 = f.inst(H.insts[0]);
        const Inst &h1 = f.inst(H.insts[1]);
        const Inst &h2 = f.inst(H.insts[2]);
        if (h0.op != Op::LoadSlot || h1.op != Op::IConst || (h2.op != Op::ICmpLe && h2.op != Op::ICmpLt) || h2.operands.size() != 2 ||
            h2.operands[0] != H.insts[0] || h2.operands[1] != H.insts[1]) {
            continue;
        }
        const uint32_t ctr = h0.imm_u32;
        if (slot_aliased(f, ctr)) {
            continue;
        }
        const BlockId body_id = ht.target0;
        const BlockId exit_id = ht.target1;

        // collect loop body blocks reachable from body_id without passing through H or exit_id.
        std::vector<uint8_t> in_loop(f.blocks.size(), 0);
        std::vector<BlockId> loop_blocks;
        std::vector<BlockId> work{body_id};
        in_loop[body_id] = 1;
        while (!work.empty()) {
            BlockId cur = work.back();
            work.pop_back();
            loop_blocks.push_back(cur);
            for (BlockId s : f.blocks[cur].succs) {
                if (s == H.id || s == exit_id || s < 0 || static_cast<size_t>(s) >= f.blocks.size()) {
                    continue;
                }
                if (!in_loop[s]) {
                    in_loop[s] = 1;
                    work.push_back(s);
                }
            }
        }
        if (in_loop[f.entry] || in_loop[H.id] || in_loop[exit_id]) {
            continue;
        }

        // Identify Preheader (outside loop) and Latch (inside loop).
        BlockId pre_id = InvalidBlock;
        BlockId latch_id = InvalidBlock;
        for (BlockId p : H.preds) {
            if (p >= 0 && static_cast<size_t>(p) < f.blocks.size() && in_loop[p]) {
                latch_id = p;
            } else {
                pre_id = p;
            }
        }
        if (pre_id == InvalidBlock || latch_id == InvalidBlock || pre_id == latch_id) {
            continue;
        }
        const Block &Pre = f.blocks[pre_id];
        if (Pre.terminator == InvalidValue || f.inst(Pre.terminator).op != Op::Jump || f.inst(Pre.terminator).target0 != H.id) {
            continue;
        }
        // find constant start S from the last write to `ctr` in Pre.
        bool found_init = false;
        int64_t start_val = 0;
        for (ValueId vid : Pre.insts) {
            const Inst &in = f.inst(vid);
            if (!is_slot_write_op(in.op) || in.imm_u32 != ctr) {
                continue;
            }
            if (in.op == Op::StoreImmSlot) {
                found_init = true;
                start_val = in.imm_int;
            } else {
                found_init = false;
            }
        }
        if (!found_init) {
            continue;
        }
        const int64_t last_val = (h2.op == Op::ICmpLe) ? h1.imm_int : (h1.imm_int - 1);
        const int64_t trips = last_val - start_val + 1;
        if (trips < 2 || trips > 4) {
            continue;
        }

        // Validate loop body: single-entry, leaf (no inner backedges), small size,
        // and only a single unit increment of `ctr` at the end of `Latch`.
        size_t total_insts = 0;
        bool body_ok = true;
        for (BlockId bid : loop_blocks) {
            const Block &B = f.blocks[bid];
            if (!B.phis.empty() || B.terminator == InvalidValue) {
                body_ok = false;
                break;
            }
            total_insts += B.insts.size();
            for (BlockId p : B.preds) {
                if (bid == body_id) {
                    if (p != H.id && !in_loop[p]) {
                        body_ok = false;
                        break;
                    }
                } else if (!in_loop[p]) {
                    body_ok = false;
                    break;
                }
            }
            if (!body_ok) {
                break;
            }
            for (BlockId s : B.succs) {
                if (s == H.id) {
                    if (bid != latch_id) {
                        body_ok = false;
                        break;
                    }
                } else if (in_loop[s]) {
                    if (f.blocks[s].start_pc <= B.start_pc) {
                        body_ok = false; // inner backedge (not a leaf loop)
                        break;
                    }
                } else if (s != exit_id) {
                    body_ok = false;
                    break;
                }
            }
            if (!body_ok) {
                break;
            }
            if (bid != latch_id) {
                for (ValueId vid : B.insts) {
                    const Inst &in = f.inst(vid);
                    if (is_slot_write_op(in.op) && in.imm_u32 == ctr) {
                        body_ok = false;
                        break;
                    }
                }
            }
        }
        if (!body_ok || total_insts > 140) {
            continue;
        }

        // verify Latch ends with `Jump(H)` and its trailing instructions are a unit increment of `ctr`:
        // either `[LoadSlot(ctr), Dup, IConst(1), IAdd, StoreSlot(ctr), Pop, Pop]`
        // or `[LoadSlot(ctr), IConst(1), IAdd, StoreSlot(ctr), Pop]`.
        const Block &Latch = f.blocks[latch_id];
        if (f.inst(Latch.terminator).op != Op::Jump || f.inst(Latch.terminator).target0 != H.id) {
            continue;
        }
        const size_t ln = Latch.insts.size();
        auto inst_in = [&](size_t index) -> const Inst & { return f.inst(Latch.insts[index]); };
        auto is_op = [&](size_t index, Op op) { return inst_in(index).op == op; };
        auto is_unary = [&](size_t index, Op op, size_t src) {
            const Inst &in = inst_in(index);
            return in.op == op && in.operands.size() == 1 && in.operands[0] == Latch.insts[src];
        };
        auto is_binary = [&](size_t index, Op op, size_t lhs, size_t rhs) {
            const Inst &in = inst_in(index);
            return in.op == op && in.operands.size() == 2 && in.operands[0] == Latch.insts[lhs] && in.operands[1] == Latch.insts[rhs];
        };
        auto is_load = [&](size_t index, uint32_t slot) {
            const Inst &in = inst_in(index);
            return in.op == Op::LoadSlot && in.imm_u32 == slot;
        };
        auto is_const = [&](size_t index, int64_t value) {
            const Inst &in = inst_in(index);
            return in.op == Op::IConst && in.imm_int == value;
        };
        auto is_store = [&](size_t index, uint32_t slot, size_t src) {
            const Inst &in = inst_in(index);
            return in.op == Op::StoreSlot && in.imm_u32 == slot && in.operands.size() == 1 && in.operands[0] == Latch.insts[src];
        };

        size_t inc_len = 0;
        if (ln >= 7 && is_load(ln - 7, ctr) && is_unary(ln - 6, Op::Dup, ln - 7) && is_const(ln - 5, 1) && is_binary(ln - 4, Op::IAdd, ln - 6, ln - 5) &&
            is_store(ln - 3, ctr, ln - 4) && is_op(ln - 2, Op::Pop) && is_op(ln - 1, Op::Pop)) {
            inc_len = 7;
        } else if (ln >= 5 && is_load(ln - 5, ctr) && is_const(ln - 4, 1) && is_binary(ln - 3, Op::IAdd, ln - 5, ln - 4) && is_store(ln - 2, ctr, ln - 3) &&
                   is_op(ln - 1, Op::Pop)) {
            inc_len = 5;
        }
        if (inc_len == 0) {
            continue;
        }
        // Ensure no earlier instruction in Latch writes `ctr`.
        bool latch_prefix_ok = true;
        for (size_t i = 0; i < ln - inc_len; ++i) {
            const Inst &in = f.inst(Latch.insts[i]);
            if (is_slot_write_op(in.op) && in.imm_u32 == ctr) {
                latch_prefix_ok = false;
                break;
            }
        }
        if (!latch_prefix_ok) {
            continue;
        }

        // Order loop_blocks by ascending start_pc so cloned blocks preserve topological forward order.
        std::sort(loop_blocks.begin(), loop_blocks.end(), [&](BlockId a, BlockId b) { return f.blocks[a].start_pc < f.blocks[b].start_pc; });
        std::unordered_map<BlockId, size_t> loop_pos;
        for (size_t i = 0; i < loop_blocks.size(); ++i) {
            loop_pos[loop_blocks[i]] = i;
        }

        // Scale existing start_pc values so cloned blocks fit strictly between H and exit_id.
        const uint32_t kScale = 64;
        for (Block &b : f.blocks) {
            b.start_pc *= kScale;
        }
        const uint32_t base_pc = f.blocks[H.id].start_pc + 1;

        const size_t orig_block_count = f.blocks.size();
        const size_t n_body = loop_blocks.size();
        f.blocks.resize(orig_block_count + static_cast<size_t>(trips) * n_body);

        auto cloned_bid = [&](int64_t k, BlockId orig) -> BlockId {
            return static_cast<BlockId>(orig_block_count + static_cast<size_t>(k) * n_body + loop_pos[orig]);
        };

        for (int64_t k = 0; k < trips; ++k) {
            const int64_t cur_val = start_val + k;
            for (size_t bi = 0; bi < n_body; ++bi) {
                const BlockId orig_id = loop_blocks[bi];
                const BlockId new_id = cloned_bid(k, orig_id);
                Block &NB = f.blocks[new_id];
                NB.id = new_id;
                NB.start_pc = base_pc + static_cast<uint32_t>(static_cast<size_t>(k) * n_body + bi);

                auto clone_inst_subst_ctr = [&](ValueId ov, std::unordered_map<ValueId, ValueId> &vmap) {
                    const ValueId ni_id = static_cast<ValueId>(f.insts.size());
                    Inst ni = f.inst(ov);
                    if (ni.op == Op::LoadSlot && ni.imm_u32 == ctr) {
                        ni.op = Op::IConst;
                        ni.imm_int = cur_val;
                        ni.imm_u32 = 0;
                        ni.operands.clear();
                        ni.type = Ty::Int48;
                    } else if (ni.op == Op::CopySlot && ni.imm_int == static_cast<int64_t>(ctr)) {
                        ni.op = Op::StoreImmSlot;
                        ni.imm_int = cur_val;
                        ni.operands.clear();
                        ni.type = Ty::None;
                    } else {
                        for (ValueId &opv : ni.operands) {
                            auto it = vmap.find(opv);
                            if (it != vmap.end()) {
                                opv = it->second;
                            }
                        }
                    }
                    f.insts.push_back(ni);
                    vmap[ov] = ni_id;
                    NB.insts.push_back(ni_id);
                };

                if (orig_id == latch_id) {
                    // Clone any prefix instructions in Latch before the trailing ctr increment.
                    std::unordered_map<ValueId, ValueId> lvmap;
                    const std::vector<ValueId> linsts = f.blocks[orig_id].insts;
                    const size_t prefix_end = linsts.size() - inc_len;
                    for (size_t i = 0; i < prefix_end; ++i) {
                        clone_inst_subst_ctr(linsts[i], lvmap);
                    }
                    if (k == trips - 1) {
                        const ValueId st_id = static_cast<ValueId>(f.insts.size());
                        Inst st;
                        st.op = Op::StoreImmSlot;
                        st.imm_u32 = ctr;
                        st.imm_int = start_val + trips;
                        st.type = Ty::None;
                        f.insts.push_back(st);
                        NB.insts.push_back(st_id);
                    }
                    const ValueId jmp_id = static_cast<ValueId>(f.insts.size());
                    Inst jmp;
                    jmp.op = Op::Jump;
                    jmp.target0 = (k + 1 < trips) ? cloned_bid(k + 1, body_id) : exit_id;
                    f.insts.push_back(jmp);
                    NB.terminator = jmp_id;
                    NB.succs.push_back(jmp.target0);
                    continue;
                }

                // Clone instructions of orig_id, substituting LoadSlot(ctr) -> IConst(cur_val).
                std::unordered_map<ValueId, ValueId> vmap;
                const std::vector<ValueId> orig_insts = f.blocks[orig_id].insts;
                for (ValueId ov : orig_insts) {
                    clone_inst_subst_ctr(ov, vmap);
                }

                // Clone terminator and remap targets inside loop_blocks.
                const ValueId nt_id = static_cast<ValueId>(f.insts.size());
                Inst nt = f.inst(f.blocks[orig_id].terminator);
                for (ValueId &opv : nt.operands) {
                    auto it = vmap.find(opv);
                    if (it != vmap.end()) {
                        opv = it->second;
                    }
                }
                auto remap_target = [&](BlockId t) -> BlockId {
                    auto it = loop_pos.find(t);
                    if (it != loop_pos.end()) {
                        return cloned_bid(k, t);
                    }
                    return t;
                };
                if (nt.op == Op::Jump) {
                    nt.target0 = remap_target(nt.target0);
                    NB.succs.push_back(nt.target0);
                } else if (nt.op == Op::Branch) {
                    nt.target0 = remap_target(nt.target0);
                    nt.target1 = remap_target(nt.target1);
                    NB.succs.push_back(nt.target0);
                    NB.succs.push_back(nt.target1);
                }
                f.insts.push_back(nt);
                NB.terminator = nt_id;
            }
        }

        // Redirect Preheader directly to trip 0 Body.
        Block &PreMut = f.blocks[pre_id];
        Inst &pt = f.inst(PreMut.terminator);
        pt.target0 = cloned_bid(0, body_id);
        PreMut.succs.clear();
        PreMut.succs.push_back(pt.target0);

        rebuild_preds(f);
        any_unrolled = true;
        break; // One unroll per pass; cleanup_branches cleans up dead H/orig body.
    }
    return any_unrolled;
}
// Recognize non-escaping 2D arrays of Int48 arrays (like matrices)
// and read-only element-view slots loaded from them
//    (`let nbrs = adj[u]; let deg = nbrs.length(); for (let j = 0; j < deg; j++) { nbrs[j] }`).
// Marks:
//   - `nbrs.length()` as `proven_int48 = true` (ArrayObj.length() is in [0, INT32_MAX];
//     if `nbrs` is None on an OOB `adj[u]`, `.length()` throws and never returns),
//   - loop counters `j` bounded by `j < deg` as `proven_int48 = true`,
//   - `nbrs[j]` guarded by `0 <= j < deg` as `proven_inbounds = true`,
// and returns the set of read only int-array view slots so `infer_types` can type `nbrs[j]` as `Ty::Int48`.
IntArraySlots analyze_array_of_int_arrays_and_length_loops(Func &f, uint32_t push_method_name_idx, uint32_t length_method_name_idx) {
    IntArraySlots readonly_views;
    if (!within_block_analysis_limits(f) || f.num_slots == 0 || push_method_name_idx == UINT32_MAX || length_method_name_idx == UINT32_MAX) {
        return readonly_views;
    }

    auto load_slot_of = [&](ValueId id, uint32_t *out_s) -> bool {
        id = unwrap_dups(f, id);
        if (!valid_value(f, id)) {
            return false;
        }
        const Inst &in = f.inst(id);
        if (in.op == Op::LoadSlot && in.imm_u32 < f.num_slots) {
            *out_s = in.imm_u32;
            return true;
        }
        return false;
    };

    // identify row candidates (arrays of Int48 that may be pushed/stored into a 2D array)
    std::vector<bool> row_cand(f.num_slots, false);
    std::vector<bool> row_bad(f.num_slots, false);
    std::vector<bool> arr2d_cand(f.num_slots, false);
    std::vector<bool> arr2d_bad(f.num_slots, false);
    for (uint32_t s = 0; s < f.num_slots; ++s) {
        if (!is_uncaptured_local(f, s)) {
            row_bad[s] = true;
            arr2d_bad[s] = true;
        }
    }

    // track definitions of every slot
    std::vector<std::vector<uint32_t>> row_targets(f.num_slots);   // row slot -> 2D slots it is pushed/stored into
    std::vector<std::vector<uint32_t>> arr2d_sources(f.num_slots); // 2D slot -> row slots pushed/stored into it

    for (const Block &b : f.blocks) {
        for (ValueId vid : b.insts) {
            const Inst &in = f.inst(vid);
            if (in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot || in.op == Op::CopySlot ||
                in.op == Op::StrAppendSlot) {
                if (in.imm_u32 < f.num_slots) {
                    row_bad[in.imm_u32] = true;
                    arr2d_bad[in.imm_u32] = true;
                }
                continue;
            }
            if (in.op != Op::StoreSlot || in.imm_u32 >= f.num_slots || in.operands.size() != 1) {
                continue;
            }
            const uint32_t s = in.imm_u32;
            const ValueId rhs_id = unwrap_dups(f, in.operands[0]);
            if (!valid_value(f, rhs_id)) {
                row_bad[s] = true;
                arr2d_bad[s] = true;
                continue;
            }
            const Inst &rhs = f.inst(rhs_id);
            if (rhs.op == Op::LoadSlot && rhs.imm_u32 == s) {
                continue;
            }
            if (rhs.op == Op::MakeArray) {
                bool all_int = true;
                bool all_slot = true;
                for (ValueId ev : rhs.operands) {
                    if (f.inst(ev).type != Ty::Int48) {
                        all_int = false;
                    }
                    uint32_t es = 0;
                    if (!load_slot_of(ev, &es)) {
                        all_slot = false;
                    } else {
                        arr2d_sources[s].push_back(es);
                        row_targets[es].push_back(s);
                    }
                }
                if (all_int && !row_bad[s]) {
                    row_cand[s] = true;
                } else {
                    row_bad[s] = true;
                }
                if (all_slot && !arr2d_bad[s]) {
                    arr2d_cand[s] = true;
                } else {
                    arr2d_bad[s] = true;
                }
            } else {
                row_bad[s] = true;
                arr2d_bad[s] = true;
            }
        }
    }
    for (uint32_t s = 0; s < f.num_slots; ++s) {
        if (row_bad[s]) {
            row_cand[s] = false;
        }
        if (arr2d_bad[s]) {
            arr2d_cand[s] = false;
        }
    }

    // check all uses of row_cand and arr2d_cand slots.
    for (const Block &b : f.blocks) {
        for (ValueId phi_id : b.phis) {
            for (ValueId op : f.inst(phi_id).operands) {
                uint32_t s = 0;
                if (load_slot_of(op, &s)) {
                    row_cand[s] = false;
                    arr2d_cand[s] = false;
                }
            }
        }
        for (ValueId vid : b.insts) {
            const Inst &in = f.inst(vid);
            switch (in.op) {
                case Op::Pop:
                case Op::Dup:
                case Op::StoreSlot:
                    break;
                case Op::LoadIndex: {
                    // operand[0] = receiver (benign for both); operand[1] = index (cannot be array).
                    uint32_t s = 0;
                    if (in.operands.size() >= 2 && load_slot_of(in.operands[1], &s)) {
                        row_cand[s] = false;
                        arr2d_cand[s] = false;
                    }
                    break;
                }
                case Op::StoreIndex: {
                    if (in.operands.size() < 3) {
                        break;
                    }
                    uint32_t recv_s = 0;
                    const bool recv_is_slot = load_slot_of(in.operands[0], &recv_s);
                    uint32_t idx_s = 0;
                    if (load_slot_of(in.operands[1], &idx_s)) {
                        row_cand[idx_s] = false;
                        arr2d_cand[idx_s] = false;
                    }
                    uint32_t val_s = 0;
                    const bool val_is_slot = load_slot_of(in.operands[2], &val_s);
                    if (recv_is_slot) {
                        if (row_cand[recv_s] && f.inst(in.operands[2]).type != Ty::Int48) {
                            row_cand[recv_s] = false;
                        }
                        if (arr2d_cand[recv_s]) {
                            if (val_is_slot && row_cand[val_s]) {
                                arr2d_sources[recv_s].push_back(val_s);
                                row_targets[val_s].push_back(recv_s);
                            } else {
                                arr2d_cand[recv_s] = false;
                            }
                        }
                    }
                    if (val_is_slot) {
                        arr2d_cand[val_s] = false;
                        if (!recv_is_slot || !arr2d_cand[recv_s]) {
                            row_cand[val_s] = false;
                        }
                    }
                    break;
                }
                case Op::CallMethod: {
                    if (in.operands.empty()) {
                        break;
                    }
                    const bool is_push = in.imm_u32 == push_method_name_idx && in.imm_int == 1 && in.operands.size() == 2;
                    const bool is_len = in.imm_u32 == length_method_name_idx && in.imm_int == 0 && in.operands.size() == 1;
                    uint32_t recv_s = 0;
                    const bool recv_is_slot = load_slot_of(in.operands[0], &recv_s);
                    if (recv_is_slot) {
                        if (is_push) {
                            if (row_cand[recv_s] && f.inst(in.operands[1]).type != Ty::Int48) {
                                row_cand[recv_s] = false;
                            }
                            if (arr2d_cand[recv_s]) {
                                uint32_t arg_s = 0;
                                if (load_slot_of(in.operands[1], &arg_s) && row_cand[arg_s]) {
                                    arr2d_sources[recv_s].push_back(arg_s);
                                    row_targets[arg_s].push_back(recv_s);
                                } else {
                                    arr2d_cand[recv_s] = false;
                                }
                            }
                        } else if (!is_len) {
                            row_cand[recv_s] = false;
                            arr2d_cand[recv_s] = false;
                        }
                    }
                    for (size_t i = 1; i < in.operands.size(); ++i) {
                        uint32_t arg_s = 0;
                        if (load_slot_of(in.operands[i], &arg_s)) {
                            arr2d_cand[arg_s] = false;
                            if (!(is_push && i == 1 && recv_is_slot && arr2d_cand[recv_s])) {
                                row_cand[arg_s] = false;
                            }
                        }
                    }
                    break;
                }
                default: {
                    for (ValueId op : in.operands) {
                        uint32_t s = 0;
                        if (load_slot_of(op, &s)) {
                            row_cand[s] = false;
                            arr2d_cand[s] = false;
                        }
                    }
                    break;
                }
            }
        }
    }

    // Fixpoint between row_cand and arr2d_cand: a row pushed into a disqualified
    // container escapes, and a container receiving a disqualified row is invalid.
    for (bool changed = true; changed;) {
        changed = false;
        for (uint32_t r = 0; r < f.num_slots; ++r) {
            if (!row_cand[r]) {
                continue;
            }
            for (uint32_t a : row_targets[r]) {
                if (!arr2d_cand[a]) {
                    row_cand[r] = false;
                    changed = true;
                    break;
                }
            }
        }
        for (uint32_t a = 0; a < f.num_slots; ++a) {
            if (!arr2d_cand[a]) {
                continue;
            }
            for (uint32_t r : arr2d_sources[a]) {
                if (!row_cand[r]) {
                    arr2d_cand[a] = false;
                    changed = true;
                    break;
                }
            }
        }
    }

    // find read-only element view slots `v` where every write is
    // `v = adj[idx]` with `arr2d_cand[adj]` and every use is `v.length()` or `v[j]`.
    struct SingleWrite {
        unsigned count = 0;
        BlockId block = InvalidBlock;
        size_t pos = 0;
        ValueId rhs = InvalidValue;
    };
    std::vector<SingleWrite> slot_writes(f.num_slots);
    std::vector<bool> view_cand(f.num_slots, false);
    std::vector<bool> view_bad(f.num_slots, false);
    for (uint32_t s = 0; s < f.num_slots; ++s) {
        if (!is_uncaptured_local(f, s)) {
            view_bad[s] = true;
        }
    }
    for (const Block &b : f.blocks) {
        for (size_t pos = 0; pos < b.insts.size(); ++pos) {
            const Inst &in = f.inst(b.insts[pos]);
            if (in.op == Op::StoreImmSlot || in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot || in.op == Op::CopySlot ||
                in.op == Op::StrAppendSlot) {
                if (in.imm_u32 < f.num_slots) {
                    view_bad[in.imm_u32] = true;
                    slot_writes[in.imm_u32].count++;
                }
                continue;
            }
            if (in.op != Op::StoreSlot || in.imm_u32 >= f.num_slots || in.operands.size() != 1) {
                continue;
            }
            const uint32_t s = in.imm_u32;
            slot_writes[s].count++;
            slot_writes[s].block = b.id;
            slot_writes[s].pos = pos;
            slot_writes[s].rhs = unwrap_dups(f, in.operands[0]);
            if (view_bad[s]) {
                continue;
            }
            const ValueId rhs_id = slot_writes[s].rhs;
            if (valid_value(f, rhs_id)) {
                const Inst &rhs = f.inst(rhs_id);
                uint32_t src_a = 0;
                if (rhs.op == Op::LoadIndex && rhs.operands.size() >= 2 && load_slot_of(rhs.operands[0], &src_a) && arr2d_cand[src_a]) {
                    view_cand[s] = true;
                    continue;
                }
            }
            view_bad[s] = true;
        }
    }
    for (uint32_t s = 0; s < f.num_slots; ++s) {
        if (view_bad[s]) {
            view_cand[s] = false;
        }
    }
    for (const Block &b : f.blocks) {
        for (ValueId phi_id : b.phis) {
            for (ValueId op : f.inst(phi_id).operands) {
                uint32_t s = 0;
                if (load_slot_of(op, &s)) {
                    view_cand[s] = false;
                }
            }
        }
        for (ValueId vid : b.insts) {
            const Inst &in = f.inst(vid);
            if (in.op == Op::Pop || in.op == Op::Dup) {
                continue;
            }
            if (in.op == Op::LoadIndex && in.operands.size() >= 2) {
                uint32_t idx_s = 0;
                if (load_slot_of(in.operands[1], &idx_s)) {
                    view_cand[idx_s] = false;
                }
                continue;
            }
            if (in.op == Op::CallMethod && in.imm_u32 == length_method_name_idx && in.imm_int == 0 && in.operands.size() == 1) {
                continue;
            }
            for (ValueId op : in.operands) {
                uint32_t s = 0;
                if (load_slot_of(op, &s)) {
                    view_cand[s] = false;
                }
            }
        }
    }
    for (uint32_t s = 0; s < f.num_slots; ++s) {
        if (view_cand[s]) {
            readonly_views.insert(s);
        }
    }
    if (readonly_views.empty()) {
        return readonly_views;
    }

    // Mark `v.length()` (and `adj.length()`) as proven_int48 and record which slots hold `v.length()`.
    //
    // Note: CSE/forwarding often feeds the `LoadIndex` SSA value `v155` directly
    // into `call.method v155 .length()` right after `store.slot v155 @v`.
    std::unordered_map<ValueId, uint32_t> view_rhs_to_slot;
    for (uint32_t s : readonly_views) {
        if (slot_writes[s].count == 1 && slot_writes[s].rhs != InvalidValue) {
            view_rhs_to_slot[slot_writes[s].rhs] = s;
        }
    }
    std::unordered_map<ValueId, uint32_t> length_call_of;
    for (Block &b : f.blocks) {
        for (ValueId vid : b.insts) {
            Inst &in = f.inst(vid);
            if (in.op == Op::CallMethod && in.imm_u32 == length_method_name_idx && in.imm_int == 0 && in.operands.size() == 1) {
                uint32_t s = 0;
                const ValueId recv_id = unwrap_dups(f, in.operands[0]);
                auto rit = view_rhs_to_slot.find(recv_id);
                if (load_slot_of(recv_id, &s) && (readonly_views.count(s) || arr2d_cand[s])) {
                    in.proven_int48 = true;
                    length_call_of[vid] = s;
                } else if (rit != view_rhs_to_slot.end()) {
                    in.proven_int48 = true;
                    length_call_of[vid] = rit->second;
                }
            }
        }
    }

    std::vector<int32_t> len_holder_of(f.num_slots, -1);
    for (uint32_t d = 0; d < f.num_slots; ++d) {
        if (!is_uncaptured_local(f, d) || slot_writes[d].count != 1) {
            continue;
        }
        auto it = length_call_of.find(slot_writes[d].rhs);
        if (it != length_call_of.end()) {
            len_holder_of[d] = static_cast<int32_t>(it->second);
        }
    }

    // Find loop counters `j` bounded by `j < d` where `d` holds `v.length()`
    struct CounterCand {
        bool bad = false;
        BlockId init_block = InvalidBlock;
        int64_t init_val = 0;
        BlockId inc_block = InvalidBlock;
        ValueId inc_val = InvalidValue;
        int64_t delta = 0;
        unsigned inc_count = 0;
        std::vector<BlockId> loads;
    };
    std::vector<CounterCand> cands(f.num_slots);
    for (const Block &b : f.blocks) {
        for (ValueId vid : b.insts) {
            const Inst &in = f.inst(vid);
            if (in.op == Op::LoadSlot && in.imm_u32 < f.num_slots) {
                cands[in.imm_u32].loads.push_back(b.id);
            }
            if (in.imm_u32 >= f.num_slots) {
                continue;
            }
            CounterCand &c = cands[in.imm_u32];
            if (in.op == Op::StoreImmSlot || (in.op == Op::StoreSlot && in.operands.size() == 1 && f.inst(in.operands[0]).op == Op::IConst)) {
                const int64_t v = in.op == Op::StoreImmSlot ? in.imm_int : f.inst(in.operands[0]).imm_int;
                if (c.init_block != InvalidBlock || v < 0 || v > INT32_MAX) {
                    c.bad = true;
                } else {
                    c.init_block = b.id;
                    c.init_val = v;
                }
            } else if (in.op == Op::StoreSlot && in.operands.size() == 1) {
                const ValueId rhs = in.operands[0];
                const Inst &add = f.inst(rhs);
                uint32_t lhs_s = 0;
                if ((add.op == Op::DynAdd || add.op == Op::IAdd) && add.operands.size() == 2 && load_slot_of(add.operands[0], &lhs_s) && lhs_s == in.imm_u32 &&
                    f.inst(add.operands[1]).op == Op::IConst) {
                    const int64_t d = f.inst(add.operands[1]).imm_int;
                    if (d <= 0 || d > INT32_MAX) {
                        c.bad = true;
                    } else {
                        c.inc_block = b.id;
                        c.inc_val = rhs;
                        c.delta = d;
                        c.inc_count++;
                    }
                } else {
                    c.bad = true;
                }
            } else if (in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot || in.op == Op::CopySlot ||
                       in.op == Op::StrAppendSlot) {
                c.bad = true;
            }
        }
    }

    for (uint32_t j = 0; j < f.num_slots; ++j) {
        const CounterCand &c = cands[j];
        if (!is_uncaptured_local(f, j) || c.bad || c.init_block == InvalidBlock || c.inc_count != 1) {
            continue;
        }
        if (!loads_dominated_by_block(f, c.loads, c.init_block)) {
            continue;
        }
        for (const Block &guard : f.blocks) {
            if (guard.terminator == InvalidValue) {
                continue;
            }
            const Inst &br = f.inst(guard.terminator);
            const Inst *cmp = nullptr;
            bool inverted = false;
            if (!unwrap_branch_cmp(f, br, cmp, inverted)) {
                continue;
            }
            if ((cmp->op != Op::DynCmpLt && cmp->op != Op::ICmpLt) || cmp->operands.size() != 2) {
                continue;
            }
            const BlockId true_target = inverted ? br.target1 : br.target0;
            const BlockId false_target = inverted ? br.target0 : br.target1;
            if (true_target == InvalidBlock || false_target == InvalidBlock) {
                continue;
            }
            uint32_t lhs_s = 0, rhs_s = 0;
            if (!load_slot_of(cmp->operands[0], &lhs_s) || lhs_s != j || !load_slot_of(cmp->operands[1], &rhs_s) || len_holder_of[rhs_s] < 0) {
                continue;
            }
            if (!edge_dominates(f, guard.id, true_target, false_target, c.inc_block) || !rechecks_guard(f, c.inc_block, guard.id)) {
                continue;
            }
            // j is non-negative and guarded by j < deg where deg <= INT32_MAX, so j + delta <= INT32_MAX + INT32_MAX << INT48_MAX.
            f.inst(c.inc_val).proven_int48 = true;

            // If view slot `s` and length holder `rhs_s` are both single-write in the
            // same block outside the loop with `write(s)` preceding `write(rhs_s)`,
            // then every `s[j]` dominated by `j < rhs_s` is strictly in-bounds.
            const uint32_t arr_s = static_cast<uint32_t>(len_holder_of[rhs_s]);
            if (readonly_views.count(arr_s) && slot_writes[arr_s].count == 1 && slot_writes[arr_s].block == slot_writes[rhs_s].block &&
                slot_writes[arr_s].pos < slot_writes[rhs_s].pos && !edge_dominates(f, guard.id, true_target, false_target, slot_writes[arr_s].block)) {
                for (Block &b : f.blocks) {
                    if (!edge_dominates(f, guard.id, true_target, false_target, b.id)) {
                        continue;
                    }
                    for (ValueId vid : b.insts) {
                        Inst &in = f.inst(vid);
                        uint32_t obj_s = 0, idx_s = 0;
                        if (in.op == Op::LoadIndex && in.operands.size() >= 2 && load_slot_of(in.operands[0], &obj_s) && obj_s == arr_s &&
                            load_slot_of(in.operands[1], &idx_s) && idx_s == j) {
                            in.proven_inbounds = true;
                        }
                    }
                }
            }
            break;
        }
    }

    return readonly_views;
}

void mark_bounded_step_vars(Func &f, const GlobalIntMap &global_ints, uint32_t length_method_name_idx) {
    (void)global_ints;
    (void)length_method_name_idx;
    static constexpr int64_t kMaxInitAbs = int64_t{1} << 30;
    static constexpr int64_t kMaxStepAbs = 1024;
    if (f.entry == InvalidBlock || f.blocks.empty() || f.num_slots > 256 || f.blocks.size() > 512 || f.insts.size() > 4096) {
        return;
    }
    auto from_slot = [&](ValueId v, uint32_t slot) {
        if (v < 0 || static_cast<size_t>(v) >= f.insts.size()) {
            return false;
        }
        const Inst *src = &f.inst(v);
        if (src->op == Op::Dup && src->operands.size() == 1) {
            src = &f.inst(src->operands[0]);
        }
        return src->op == Op::LoadSlot && src->imm_u32 == slot;
    };

    // Find bounded loop guards: Branch(i_slot < limit) where i_slot has a proven_int48
    // positive increment.
    std::vector<BlockId> bounded_guards;
    for (const Block &g : f.blocks) {
        if (g.terminator == InvalidValue) {
            continue;
        }
        const Inst &br = f.inst(g.terminator);
        if (br.op != Op::Branch || br.operands.size() != 1) {
            continue;
        }
        const Inst &cmp = f.inst(br.operands[0]);
        if ((cmp.op != Op::DynCmpLt && cmp.op != Op::DynCmpLe && cmp.op != Op::ICmpLt && cmp.op != Op::ICmpLe) || cmp.operands.size() != 2) {
            continue;
        }
        const Inst &lhs = f.inst(cmp.operands[0]);
        if (lhs.op != Op::LoadSlot || lhs.imm_u32 >= f.num_slots) {
            continue;
        }
        const uint32_t cslot = lhs.imm_u32;
        bool has_proven_inc = false;
        for (const Block &b : f.blocks) {
            for (ValueId vid : b.insts) {
                const Inst &in = f.inst(vid);
                if (in.op == Op::StoreSlot && in.imm_u32 == cslot && in.operands.size() == 1 && in.operands[0] >= 0) {
                    const Inst &rhs = f.inst(in.operands[0]);
                    if ((rhs.op == Op::DynAdd || rhs.op == Op::IAdd) && rhs.proven_int48) {
                        has_proven_inc = true;
                        break;
                    }
                }
            }
            if (has_proven_inc) {
                break;
            }
        }
        if (has_proven_inc) {
            bounded_guards.push_back(g.id);
        }
    }
    if (bounded_guards.empty()) {
        return;
    }

    struct StepSlot {
        bool bad = false;
        bool has_init = false;
        bool has_step = false;
        BlockId init_block = InvalidBlock;
        std::vector<BlockId> step_blocks;
    };
    std::vector<StepSlot> slots(f.num_slots);
    for (uint32_t s = 0; s < f.num_params && s < f.num_slots; ++s) {
        slots[s].bad = true;
    }
    for (uint32_t s = 0; s < f.captured_local_slots.size() && s < f.num_slots; ++s) {
        if (f.captured_local_slots[s]) {
            slots[s].bad = true;
        }
    }

    for (const Block &b : f.blocks) {
        for (ValueId vid : b.insts) {
            const Inst &in = f.inst(vid);
            if (in.imm_u32 >= f.num_slots) {
                continue;
            }
            StepSlot &ss = slots[in.imm_u32];
            if (in.op == Op::StoreImmSlot || (in.op == Op::StoreSlot && in.operands.size() == 1 && f.inst(in.operands[0]).op == Op::IConst)) {
                int64_t val = (in.op == Op::StoreImmSlot) ? in.imm_int : f.inst(in.operands[0]).imm_int;
                if (ss.has_init || val < -kMaxInitAbs || val > kMaxInitAbs) {
                    ss.bad = true;
                } else {
                    ss.has_init = true;
                    ss.init_block = b.id;
                }
            } else if (in.op == Op::StoreSlot && in.operands.size() == 1 && in.operands[0] >= 0) {
                const Inst &rhs = f.inst(in.operands[0]);
                if ((rhs.op == Op::DynAdd || rhs.op == Op::DynSub || rhs.op == Op::IAdd || rhs.op == Op::ISub) && rhs.operands.size() == 2 &&
                    from_slot(rhs.operands[0], in.imm_u32) && f.inst(rhs.operands[1]).op == Op::IConst) {
                    int64_t d = f.inst(rhs.operands[1]).imm_int;
                    if (d >= -kMaxStepAbs && d <= kMaxStepAbs) {
                        ss.has_step = true;
                        ss.step_blocks.push_back(b.id);
                    } else {
                        ss.bad = true;
                    }
                } else {
                    ss.bad = true;
                }
            } else if (in.op == Op::StoreBImmSlot || in.op == Op::StoreNSlot || in.op == Op::StoreCSlot || in.op == Op::CopySlot ||
                       in.op == Op::StrAppendSlot) {
                ss.bad = true;
            }
        }
    }

    for (uint32_t s = 0; s < f.num_slots; ++s) {
        const StepSlot &ss = slots[s];
        if (ss.bad || !ss.has_init || !ss.has_step) {
            continue;
        }
        bool ok = true;
        for (BlockId sb : ss.step_blocks) {
            if (reaches_without(f, f.entry, sb, ss.init_block)) {
                ok = false;
                break;
            }
            bool guarded = false;
            for (BlockId g : bounded_guards) {
                bool bypass = false;
                for (BlockId succ : f.blocks[sb].succs) {
                    if (succ == ss.init_block) {
                        continue;
                    }
                    std::vector<uint8_t> vis(f.blocks.size(), 0);
                    std::vector<BlockId> q{succ};
                    while (!q.empty()) {
                        BlockId cur = q.back();
                        q.pop_back();
                        if (cur == g || cur == ss.init_block || cur < 0 || static_cast<size_t>(cur) >= f.blocks.size() || vis[cur]) {
                            continue;
                        }
                        if (cur == sb) {
                            bypass = true;
                            break;
                        }
                        vis[cur] = 1;
                        for (BlockId nx : f.blocks[cur].succs) {
                            q.push_back(nx);
                        }
                    }
                    if (bypass) {
                        break;
                    }
                }
                if (!bypass) {
                    guarded = true;
                    break;
                }
            }
            if (!guarded) {
                ok = false;
                break;
            }
        }
        if (!ok) {
            continue;
        }

        for (Block &b : f.blocks) {
            for (ValueId vid : b.insts) {
                Inst &in = f.inst(vid);
                if ((in.op == Op::DynAdd || in.op == Op::DynSub || in.op == Op::IAdd || in.op == Op::ISub) && in.operands.size() == 2 &&
                    from_slot(in.operands[0], s) && f.inst(in.operands[1]).op == Op::IConst) {
                    int64_t d = f.inst(in.operands[1]).imm_int;
                    if (d >= -kMaxStepAbs && d <= kMaxStepAbs) {
                        in.proven_int48 = true;
                    }
                }
            }
        }
    }
}

} // namespace ir
} // namespace jit
} // namespace nari
#endif // !DISABLE_JIT
