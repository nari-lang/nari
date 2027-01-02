#pragma once
// Analysis passes and optimization passes for the mid-level IR.
// Refer to docs/JIT_OPTIMIZING_PIPELINE.md.
#ifndef DISABLE_JIT
#include "ir.h"

#include <unordered_map>
#include <unordered_set>

namespace nari {
namespace bytecode {
struct Chunk;
}
namespace jit {
namespace ir {

// Maps a write-once global to the proven type of its value.
using GlobalTypeMap = std::unordered_map<uint32_t, Ty>;
using GlobalIntMap = std::unordered_map<uint32_t, int64_t>;
using ImmutableGlobalFuncMap = std::unordered_map<uint32_t, uint32_t>;

// Builds that map. A global qualifies if it has one OP_STORE_GLOBAL and an
// initializer with a known constant type.
GlobalTypeMap analyze_const_globals(const nari::bytecode::Chunk &chunk);
GlobalIntMap analyze_const_int_globals(const nari::bytecode::Chunk &chunk, const GlobalTypeMap &types);

// Maps string-table global name index -> unique chunk function index for
// top-level functions / non-capturing lambdas that are never reassigned.
ImmutableGlobalFuncMap analyze_immutable_global_funcs(const nari::bytecode::Chunk &chunk);

// AOT whole-program IR inliner: inlines calls to immutable global functions
// and known closures (including multi-block functions and higher-order
// callbacks) before type inference and optimization.
bool inline_aot_calls(const nari::bytecode::Chunk &chunk, uint32_t caller_fidx, Func &caller, const ImmutableGlobalFuncMap &immutable_global_funcs);

// Local slots that always hold an array of Int48 values.
using IntArraySlots = std::unordered_set<uint32_t>;
using StringSlots = std::unordered_set<uint32_t>;

// Local slots that always hold a String value.
StringSlots analyze_string_slots(const Func &f, const nari::bytecode::Chunk &chunk);

// Finds those slots. Call infer_types() first.
IntArraySlots analyze_int_array_slots(const Func &f, uint32_t push_method_name_idx, uint32_t length_method_name_idx = UINT32_MAX);

// Every slot that can possibly be an int-array. The hoist pass below uses this
// to select candidates.
IntArraySlots int_array_candidates(const Func &f);

// Mark positive loop-counter increments whose initialization and loop guard
// prove that the result cannot overflow Int48.
void mark_bounded_counter_adds(Func &f, const GlobalIntMap &global_ints, uint32_t length_method_name_idx, const IntArraySlots *known_array_slots = nullptr);
void mark_bounded_step_vars(Func &f, const GlobalIntMap &global_ints, uint32_t length_method_name_idx);
void mark_fixed_array_bounded_reads(Func &f, const IntArraySlots &int_array_slots, uint32_t length_method_name_idx);
void mark_length_guarded_array_reads(Func &f, const IntArraySlots &int_array_slots, uint32_t length_method_name_idx, uint32_t push_method_name_idx);
IntArraySlots mark_filled_array_bounded_reads(Func &f, uint32_t push_method_name_idx, const GlobalIntMap *global_const_ints = nullptr);
void mark_bounded_binary_accumulators(Func &f, const IntArraySlots &filled_array_slots, uint32_t push_method_name_idx);
void mark_bounded_count_arrays(Func &f, const IntArraySlots &filled_array_slots, uint32_t push_method_name_idx);
void mark_bounded_worklist_counters(Func &f, const IntArraySlots &filled_array_slots);
IntArraySlots analyze_array_of_int_arrays_and_length_loops(Func &f, uint32_t push_method_name_idx, uint32_t length_method_name_idx);

// Range propagation over modulo-bounded Int48 arithmetic; marks proven_int48
// on add/sub/mul operations whose operand bounds guarantee no Int48 overflow.
void mark_bounded_mod_arith(
    Func &f,
    const GlobalIntMap &global_const_ints,
    uint32_t char_code_at_name_idx = UINT32_MAX,
    const IntArraySlots *int_arr_slots = nullptr,
    uint32_t push_method_name_idx = UINT32_MAX
);

// Split strict-mode checked parameter slots (`s = CheckType(s, "int"|"float"|"bool"|"null")`)
// into fresh typed local slots so infer_types can specialize all uses across loops.
bool promote_strict_checked_params(Func &f, const std::vector<std::string> &chunk_strings);

// Gives a type to every SSA value and to each local slot. Repeats until the CFG
// comes to a fixpoint. A type that the pass cannot prove stays Unknown.
void infer_types(
    Func &func,
    std::vector<Ty> &out_slot_types,
    const GlobalTypeMap *global_types = nullptr,
    const IntArraySlots *int_array_slots = nullptr,
    bool int48_params = false,
    const IntArraySlots *readonly_int_array_slots = nullptr,
    const GlobalIntMap *global_const_ints = nullptr,
    uint32_t length_method_name_idx = UINT32_MAX,
    uint32_t char_code_at_name_idx = UINT32_MAX,
    const StringSlots *string_slots = nullptr,
    const std::vector<std::string> *chunk_strings = nullptr,
    const GlobalTypeMap *global_func_return_types = nullptr
);

// Changes dynamic numeric operations into typed operations when the lattice
// proves both operands.
bool specialize_types(Func &f, const GlobalIntMap *global_const_ints = nullptr);

// Removes pairs of `Not` when the operand is known Bool.
bool fold_redundant_not(Func &f);

// Folds the `Not` of `if (!x)` into the terminator. Exchanges the true target
// and the false target.
bool fold_branch_not(Func &f);

// Marks left-associative StrConcat chains that have one use, so lowering can
// append in place. This prevents O(n^2) copies of the prefix.
bool mark_inplace_concat(Func &f);

// Proves that no code in this chunk can shadow a builtin global, such as
// "to_string".
uint32_t analyze_frozen_builtin(const nari::bytecode::Chunk &chunk, const char *name);

// Removes a temporary to_string(x) result consumed only by string interpolation.
bool fuse_tostring_concat(Func &f, uint32_t tostring_name_idx);

// Plans LICM of an array base address and element count out of a read loop.
// Caches a slot only when nothing in the loop can resize or rebind it.
// Changes nothing.
struct ArrayHeaderHoist {
    // Preheader block -> slots whose header to calculate at block entry.
    std::unordered_map<BlockId, std::vector<uint32_t>> materialize;
    // Block -> slots whose cached header a LoadIndex here can use.
    std::unordered_map<BlockId, std::unordered_set<uint32_t>> valid;
    // All the cached slots.
    std::unordered_set<uint32_t> slots;
    bool empty() const {
        return slots.empty();
    }
};
ArrayHeaderHoist plan_array_header_hoist(const Func &f, const IntArraySlots &int_arr_slots, const IntArraySlots &guarded_slots = {});

// Rewrites DynAdd to StrConcat when either operand is statically known to be a string,
// to allow for fuse_tostring_concat and mark_inplace_concat with `+` string chains.
bool specialize_string_add(Func &f);

// Collapses in-block left-associative StrConcat chains (3..16 parts) into a single StrConcatN instruction
bool fuse_concat_chains(Func &f);

// Fuses single-use to_number(s.substr(start)) into SubstrToNumber, avoiding the temporary substring StringObj allocation.
bool fuse_substr_to_number(Func &f, uint32_t substr_name_idx, uint32_t to_number_name_idx);

// Runs the IR optimization passes that are safe at this time.
// They are stack-aware, because generic lowering still uses the value stack of the VM.
bool optimize(Func &f);
bool remove_unreachable_blocks(Func &f);
bool thread_phi_branches(Func &f);
bool cleanup_branches(Func &f);
bool unroll_tiny_loops(Func &f);

} // namespace ir
} // namespace jit
} // namespace nari
#endif // !DISABLE_JIT
