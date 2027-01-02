#pragma once
#ifndef DISABLE_JIT

#include "aot/aot_abi.h"
#include "aot/llvm/emitter/emitter.h"
#include "bytecode/bytecode.h"
#include "core_types.h"
#include "jit/abi.h"
#include "jit/ir_build.h"
#include "jit/ir_opt.h"
#include "runtime.h"
#include "text_builder.h"

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace nari {
namespace aot {
namespace detail {

const char *llvm_ty_for(nari::jit::ir::Ty t);
bool aot_type_check_is_simple(const std::string &tn);
bool aot_unboxed_array_type_satisfied(const nari::bytecode::Chunk &chunk, uint32_t type_idx, bool int_elements);
bool is_unboxed_ty(nari::jit::ir::Ty t);
std::string fmt_double_hex(double d);

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
#endif
inline constexpr int64_t kHeapHeaderTypeTagOff = static_cast<int64_t>(__builtin_offsetof(HeapHeader, type_tag));
inline constexpr int64_t kHeapHeaderGcFastObjOff = static_cast<int64_t>(__builtin_offsetof(HeapHeader, gc_fast_obj));
inline constexpr int64_t kCMICSize = static_cast<int64_t>(sizeof(nari::bytecode::VM::ClassMethodIC));
inline constexpr int64_t kCMICLayout0Off = static_cast<int64_t>(__builtin_offsetof(nari::bytecode::VM::ClassMethodIC, layout0));
inline constexpr int64_t kCMICFuncIdx0Off = static_cast<int64_t>(__builtin_offsetof(nari::bytecode::VM::ClassMethodIC, func_idx0));
inline constexpr int64_t kCMICLayout1Off = static_cast<int64_t>(__builtin_offsetof(nari::bytecode::VM::ClassMethodIC, layout1));
inline constexpr int64_t kCMICFuncIdx1Off = static_cast<int64_t>(__builtin_offsetof(nari::bytecode::VM::ClassMethodIC, func_idx1));
inline constexpr int64_t kVMJitCallDepthOff = static_cast<int64_t>(__builtin_offsetof(nari::bytecode::VM, jit_call_depth));
inline constexpr int64_t kVMGdbNariActiveOff = static_cast<int64_t>(__builtin_offsetof(nari::bytecode::VM, gdb_nari_active));
inline constexpr int64_t kDelegateTargetOff = static_cast<int64_t>(__builtin_offsetof(DelegateData, target));
inline constexpr int64_t kDelegateHandlerOff = static_cast<int64_t>(__builtin_offsetof(DelegateData, handler));
inline constexpr int64_t kDelegateTrapShapeOff = static_cast<int64_t>(__builtin_offsetof(DelegateData, trap_shape));
inline constexpr int64_t kDelegateTrapSlotsOff = static_cast<int64_t>(__builtin_offsetof(DelegateData, trap_slots));
inline constexpr int64_t kDelegateTrapFnRawOff = static_cast<int64_t>(__builtin_offsetof(DelegateData, trap_fn_raw));
inline constexpr int64_t kObjInlineFieldsOff = static_cast<int64_t>(__builtin_offsetof(ObjectObj, inline_fields_raw));
inline constexpr int64_t kDelegateTrapFastEntryOff = static_cast<int64_t>(__builtin_offsetof(DelegateData, trap_fast_entry));
inline constexpr int64_t kDelegateTrapCallNoEscapeOff = static_cast<int64_t>(__builtin_offsetof(DelegateData, trap_call_no_escape));
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

struct PreparedDelegateInfo {
    std::unordered_set<uint32_t> slots;
    std::unordered_map<uint32_t, std::array<uint32_t, 4>> trap_fn;
    std::unordered_set<nari::jit::ir::ValueId> prepare_vids;
};

struct GcRootInfo {
    std::vector<uint32_t> gc_root_slot;
    std::vector<nari::jit::ir::BlockId> def_blk;
    std::vector<std::vector<uint32_t>> clear_gc_roots_after;
    uint32_t num_slots = 0;
};

struct LocalSlotAllocas {
    std::vector<bool> in_alloca;
    std::vector<bool> wt_alloca;
    std::vector<nari::jit::ir::Ty> alloca_ty;
};

struct Flat2DInfo {
    uint32_t adj_slot = UINT32_MAX;
    uint32_t row_slot = UINT32_MAX;
    int64_t degree = 0;
    bool use_i32 = false;
    int64_t elem_nonneg_lt = 0;
    std::vector<uint32_t> view_slots;
};

struct FusedJsonUnwrap {
    nari::jit::ir::ValueId prod_vid = nari::jit::ir::InvalidValue;
    bool is_stringify = false;
};

struct SpecJsonField {
    enum Kind {
        Int,
        Bool,
        Str,
        IntArray
    };
    Kind kind;
    std::string key;
    nari::jit::ir::ValueId val = nari::jit::ir::InvalidValue;
    std::vector<nari::jit::ir::ValueId> arr_elems;
};

struct SpecJsonStringify {
    nari::jit::ir::ValueId mk_vid = nari::jit::ir::InvalidValue;
    std::vector<SpecJsonField> fields;
};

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

struct JsonSpecInfo {
    uint32_t json_stringify_fn_idx = UINT32_MAX;
    uint32_t json_parse_fn_idx = UINT32_MAX;
    std::unordered_set<nari::jit::ir::ValueId> fused_json_producer;
    std::unordered_map<nari::jit::ir::ValueId, FusedJsonUnwrap> fused_json_unwrap;
    std::unordered_map<nari::jit::ir::ValueId, SpecJsonStringify> spec_json_stringify;
    std::unordered_set<nari::jit::ir::ValueId> skipped_json_make_obj;
    std::unordered_set<nari::jit::ir::ValueId> skipped_json_make_arr;
    std::unordered_set<nari::jit::ir::ValueId> skipped_json_store_slot;
    std::unordered_set<nari::jit::ir::ValueId> skipped_json_transparent;
    std::unordered_map<nari::jit::ir::ValueId, ScalarJsonParse> spec_json_parse;
    std::unordered_map<nari::jit::ir::ValueId, std::pair<uint32_t, ScalarJsonFieldInfo>> scalar_json_prop_read;
    std::unordered_set<nari::jit::ir::ValueId> scalar_json_arr_prop_skip;
    std::unordered_map<nari::jit::ir::ValueId, std::tuple<uint32_t, uint16_t, nari::jit::ir::ValueId>> scalar_json_arr_idx_read;
};

JsonSpecInfo analyze_json_specialization(
    const nari::bytecode::Chunk &chunk,
    const nari::bytecode::FunctionMeta &fm,
    const nari::jit::ir::Func &f,
    uint32_t orig_slots,
    uint64_t &obj_site_id,
    std::vector<std::string> &module_globals
);

struct AosTickLoop {
    nari::jit::ir::BlockId outer_hdr = nari::jit::ir::InvalidBlock;
    nari::jit::ir::BlockId exit_blk = nari::jit::ir::InvalidBlock;
    uint32_t t_slot = UINT32_MAX;
    uint32_t arr_slot = UINT32_MAX;
    int64_t T = 0;
    int64_t N = 0;
    std::vector<LlvmLeafMethodInfo> cands;
};

struct LoweringContext {
    LlvmModuleEmitter &emitter;
    const nari::bytecode::Chunk &chunk;
    const nari::bytecode::FunctionMeta &fm;
    const nari::jit::ir::Func &f;
    const std::vector<nari::jit::ir::Ty> &slot_types;
    const std::unordered_map<uint32_t, std::vector<LlvmLeafMethodInfo>> &leaf_methods_by_name;
    const std::unordered_set<uint32_t> &fast_call_funcs;
    const nari::jit::ir::GlobalIntMap &global_const_ints;
    const nari::jit::ir::ImmutableGlobalFuncMap &immutable_global_funcs;
    const std::unordered_set<uint32_t> &int48_param_fast_funcs;
    const AotMethodIndices &methods;
    uint32_t orig_slots;
    uint32_t num_slots;
    uint32_t reserve_slots;
    bool is_fast_call;
    bool raw_int48_params;
    bool fast_no_stack;
    const std::unordered_set<uint32_t> &prepared_delegate_slots;
    std::unordered_map<uint32_t, std::array<uint32_t, 4>> &prepared_delegate_trap_fn;
    const std::unordered_set<nari::jit::ir::ValueId> &delegate_prepare_vids;
    std::vector<uint32_t> &gc_root_slot;
    std::vector<nari::jit::ir::BlockId> &def_blk;
    std::vector<std::vector<uint32_t>> &clear_gc_roots_after;
    std::vector<bool> &slot_in_alloca;
    std::vector<bool> &slot_wt_alloca;
    std::vector<nari::jit::ir::Ty> &slot_alloca_ty;
    std::vector<bool> &slot_unboxed_arr;
    std::vector<bool> &slot_ua_is_boxed;
    std::vector<bool> &slot_ua_is_i32;
    std::unordered_map<nari::jit::ir::ValueId, uint32_t> &make_array_ua_slot;
    std::unordered_map<uint32_t, std::pair<std::string, size_t>> &const_int_arr_global;
    bool &has_unboxed_arr;
    std::vector<Flat2DInfo> &flat2d_infos;
    std::unordered_map<uint32_t, size_t> &flat2d_adj_map;
    std::unordered_map<uint32_t, size_t> &flat2d_row_map;
    std::unordered_map<uint32_t, size_t> &flat2d_view_map;
    std::unordered_map<nari::jit::ir::ValueId, size_t> &flat2d_ma_adj;
    std::unordered_map<nari::jit::ir::ValueId, size_t> &flat2d_ma_row;
    std::unordered_map<nari::jit::ir::ValueId, uint32_t> &flat2d_li_view;
    std::vector<int64_t> &ua_filled_min_len;
    std::vector<int64_t> &slot_from_f2d_lt;
    std::vector<bool> &slot_stack_str;
    std::vector<bool> &slot_stack_split;
    std::vector<bool> &slot_str_slice;
    std::unordered_map<nari::jit::ir::ValueId, uint32_t> &strconcat_stack_slot;
    std::unordered_map<nari::jit::ir::ValueId, uint32_t> &split_stack_slot;
    std::unordered_map<nari::jit::ir::ValueId, uint32_t> &loadidx_slice_slot;
    std::vector<int8_t> &scalar_memo;
    std::vector<bool> &aot_short_loop;
    std::vector<int> &aot_unroll_loop;
    std::unordered_set<nari::jit::ir::ValueId> &flat2d_inbounds_loads;
    std::unordered_map<nari::jit::ir::BlockId, std::string> &unroll_loop_md;
    std::vector<bool> &skip_load_global;
    std::vector<std::string> &vname;
    std::vector<std::string> &ua_raw_i64;
    std::unordered_map<uint32_t, std::string> &block_ua_raw;
    bool &compact_fast_gc_slots;
    bool &lazy_1slot_gc;
    bool &p0_readonly_cache;
    std::unordered_set<uint32_t> &p0_entry_props;
    std::unordered_set<uint32_t> &p0_cached_props_emitted;
    bool &p0_hdr_emitted;
    bool &can_emit_int_fast;
    bool &has_back_edge;
    std::unordered_map<nari::jit::ir::BlockId, AosTickLoop> &aos_tick_loops;
    std::unordered_set<uint32_t> &iter_arr_slots;
    std::unordered_map<nari::jit::ir::ValueId, uint32_t> &iter_arr_def_slot;
    std::unordered_set<nari::jit::ir::BlockId> &skip_blocks;
    JsonSpecInfo &json_info;
    std::unordered_set<nari::jit::ir::ValueId> &fused_json_producer;
    std::unordered_map<nari::jit::ir::ValueId, FusedJsonUnwrap> &fused_json_unwrap;
    std::unordered_map<nari::jit::ir::ValueId, SpecJsonStringify> &spec_json_stringify;
    std::unordered_set<nari::jit::ir::ValueId> &skipped_json_make_obj;
    std::unordered_set<nari::jit::ir::ValueId> &skipped_json_make_arr;
    std::unordered_set<nari::jit::ir::ValueId> &skipped_json_store_slot;
    std::unordered_set<nari::jit::ir::ValueId> &skipped_json_transparent;
    std::unordered_map<nari::jit::ir::ValueId, ScalarJsonParse> &spec_json_parse;
    std::unordered_map<nari::jit::ir::ValueId, std::pair<uint32_t, ScalarJsonFieldInfo>> &scalar_json_prop_read;
    std::unordered_set<nari::jit::ir::ValueId> &scalar_json_arr_prop_skip;
    std::unordered_map<nari::jit::ir::ValueId, std::tuple<uint32_t, uint16_t, nari::jit::ir::ValueId>> &scalar_json_arr_idx_read;
    uint64_t &tmp_id_;
    uint64_t &obj_site_id_;
    bool &sharded_;
    bool &minimal_entry_;
    bool &debug_codegen_;
    std::vector<std::string> &module_globals_;
    std::unordered_set<uint32_t> &defined_fn_funcs_;
    std::unordered_set<uint32_t> &defined_fast_funcs_;
    std::unordered_map<uint32_t, uint32_t> &called_fast_funcs_;
    std::unordered_set<std::string> &direct_builtin_decls_;

    std::function<bool(uint32_t, bool)> ua_check_type_satisfied;
    std::function<int(nari::jit::ir::ValueId)> ua_slot_of;
    std::function<void()> emit_ua_cleanup;
    std::function<int(nari::jit::ir::ValueId)> sstr_slot_of;
    std::function<int(nari::jit::ir::ValueId)> ssplit_slot_of;
    std::function<int(nari::jit::ir::ValueId)> sslice_slot_of;
    std::function<bool(nari::jit::ir::ValueId, int)> is_provably_scalar;
    std::function<std::string(nari::jit::ir::ValueId)> get_val;
    std::function<std::string(nari::jit::ir::ValueId)> as_boxed;
    std::function<std::string(nari::jit::ir::ValueId)> as_i64;
    std::function<std::string(nari::jit::ir::ValueId)> as_f64;
    std::function<std::string(nari::jit::ir::ValueId)> as_i1;
    std::function<std::string(const std::string &, nari::jit::ir::Ty)> convert_from_boxed;
    std::function<void()> emit_check_bail;
    std::function<std::string(const char *, const std::vector<nari::jit::ir::ValueId> &, const std::string &, bool, nari::jit::ir::Ty, bool)> stack_helper_fn;
    std::function<void(nari::jit::ir::BlockId, nari::jit::ir::BlockId)> phi_stores_fn;
    std::function<void()> backedge_poll_fn;

    void line(const std::string &s) {
        emitter.line(s);
    }
    std::string tmp(const char *prefix = "t") {
        return emitter.tmp(prefix);
    }
    void emit_private_bytes_global(const std::string &symbol, const uint8_t *data, size_t len, int align = 1) {
        emitter.emit_private_bytes_global(symbol, data, len, align);
    }
    std::string emit_stack_helper(
        const char *helper_name,
        const std::vector<nari::jit::ir::ValueId> &ops,
        const std::string &extra_args,
        bool has_result,
        nari::jit::ir::Ty res_ty,
        bool is_cold = false
    ) {
        return stack_helper_fn(helper_name, ops, extra_args, has_result, res_ty, is_cold);
    }
    std::string call_helper(
        const char *helper_name,
        const std::vector<nari::jit::ir::ValueId> &ops,
        const std::string &extra_args,
        bool has_result,
        nari::jit::ir::Ty res_ty,
        bool is_cold = false
    ) {
        return emit_stack_helper(helper_name, ops, extra_args, has_result, res_ty, is_cold);
    }
    std::string emit_delegate_trap_fast(
        const std::string &dptr,
        int trap_id,
        const std::string &a1,
        const std::string &a2,
        const std::string &l_miss,
        bool prepared = false,
        uint32_t devirt_fn_idx = UINT32_MAX
    );
    void emit_phi_stores(nari::jit::ir::BlockId from_bid, nari::jit::ir::BlockId to_bid) {
        phi_stores_fn(from_bid, to_bid);
    }
    void emit_backedge_poll() {
        backedge_poll_fn();
    }

    void emit_call_method_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_call_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_load_index_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_store_index_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_load_property_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_iadd_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_imod_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_ineg_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_iand_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_inot_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_fadd_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_icmplt_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_fcmplt_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_not_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_isnone_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_dynadd_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_dyncmplt_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_makearray_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_makeobject_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_strconcat_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_strconcatn_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_substrtonumber_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_iterarray_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
    void emit_checktype_case(const nari::jit::ir::Block &b, nari::jit::ir::ValueId vid, const nari::jit::ir::Inst &in);
};

struct FunctionPrep {
    PreparedDelegateInfo delegate_info;
    std::vector<uint32_t> gc_root_slot;
    std::vector<nari::jit::ir::BlockId> def_blk;
    std::vector<std::vector<uint32_t>> clear_gc_roots_after;
    uint32_t num_slots = 0;
    std::vector<bool> slot_in_alloca;
    std::vector<bool> slot_wt_alloca;
    std::vector<nari::jit::ir::Ty> slot_alloca_ty;
    std::vector<bool> slot_unboxed_arr;
    std::vector<bool> slot_ua_is_boxed;
    std::vector<bool> slot_ua_is_i32;
    std::unordered_map<nari::jit::ir::ValueId, uint32_t> make_array_ua_slot;
    std::unordered_map<uint32_t, std::pair<std::string, size_t>> const_int_arr_global;
    bool has_unboxed_arr = false;
    std::vector<Flat2DInfo> flat2d_infos;
    std::unordered_map<uint32_t, size_t> flat2d_adj_map;
    std::unordered_map<uint32_t, size_t> flat2d_row_map;
    std::unordered_map<uint32_t, size_t> flat2d_view_map;
    std::unordered_map<nari::jit::ir::ValueId, size_t> flat2d_ma_adj;
    std::unordered_map<nari::jit::ir::ValueId, size_t> flat2d_ma_row;
    std::unordered_map<nari::jit::ir::ValueId, uint32_t> flat2d_li_view;
    std::vector<int64_t> ua_filled_min_len;
    std::vector<int64_t> slot_from_f2d_lt;
    std::vector<bool> slot_stack_str;
    std::vector<bool> slot_stack_split;
    std::vector<bool> slot_str_slice;
    std::unordered_map<nari::jit::ir::ValueId, uint32_t> strconcat_stack_slot;
    std::unordered_map<nari::jit::ir::ValueId, uint32_t> split_stack_slot;
    std::unordered_map<nari::jit::ir::ValueId, uint32_t> loadidx_slice_slot;
    std::vector<int8_t> scalar_memo;
    std::vector<bool> aot_short_loop;
    std::vector<int> aot_unroll_loop;
    std::unordered_set<nari::jit::ir::ValueId> flat2d_inbounds_loads;
};

FunctionPrep analyze_function_variant(
    const nari::bytecode::Chunk &chunk,
    const nari::bytecode::FunctionMeta &fm,
    const nari::jit::ir::Func &f,
    const std::vector<nari::jit::ir::Ty> &slot_types,
    const nari::jit::ir::GlobalIntMap &global_const_ints,
    const nari::jit::ir::ImmutableGlobalFuncMap &immutable_global_funcs,
    const std::unordered_set<uint32_t> &fast_call_funcs,
    const AotMethodIndices &methods,
    const std::unordered_map<uint32_t, std::vector<LlvmLeafMethodInfo>> &leaf_methods_by_name,
    uint32_t orig_slots,
    bool raw_int48_params,
    uint64_t &obj_site_id,
    std::vector<std::string> &module_globals
);

PreparedDelegateInfo find_prepared_delegates(
    const nari::bytecode::Chunk &chunk,
    const nari::bytecode::FunctionMeta &fm,
    const nari::jit::ir::Func &f,
    uint32_t orig_slots,
    const nari::jit::ir::ImmutableGlobalFuncMap &immutable_global_funcs,
    const std::unordered_set<uint32_t> &fast_call_funcs
);
GcRootInfo assign_gc_roots(const nari::jit::ir::Func &f, uint32_t orig_slots);
LocalSlotAllocas classify_local_slots(
    const nari::jit::ir::Func &f, const std::vector<nari::jit::ir::Ty> &slot_types, uint32_t orig_slots, uint32_t num_slots, bool raw_int48_params
);
std::vector<bool> find_skippable_load_globals(
    const nari::bytecode::Chunk &chunk,
    const nari::jit::ir::Func &f,
    const nari::jit::ir::ImmutableGlobalFuncMap &immutable_global_funcs,
    const std::unordered_set<uint32_t> &fast_call_funcs,
    const std::unordered_map<uint32_t, const char *> *frozen_global_builtins
);

} // namespace detail
} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
