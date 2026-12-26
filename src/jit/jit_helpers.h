#pragma once

#include "asmjit_jit.h"
// needed by the shared arithmetic bodies defined at the bottom of this header
#include "compiler_support.h" // NARI_UNLIKELY
#include "int_overflow.h"     // mul_overflow_i48, sub/add overflow helpers
#include <cmath>              // std::nan
#include <cstdint>            // INT64_MIN

// helper function definitions for asmjit

using nari::bytecode::VM;

extern "C" {
#ifndef NARI_DISABLE_GDB_JIT
void nari_jit_initial_load_complete();
#endif
void jit_load_const(VM *, uint32_t);
void jit_push_bool(VM *, int64_t);
void jit_load_var(VM *, uint32_t);
void jit_store_var(VM *, uint32_t);
void jit_load_global(VM *, uint32_t);
void jit_store_global(VM *, uint32_t);
void jit_close_upvalues(VM *, uint32_t);
void jit_pop(VM *);
void jit_load_none(VM *);
void jit_str_concat(VM *);
void jit_str_concat_chain_head(VM *);
void jit_str_concat_inplace(VM *);
void jit_str_concat_n(VM *, uint32_t);
int64_t aot_str_concat_to_buf(const uint64_t *raw_vals, uint32_t count, char *out_buf, size_t out_cap);
uint64_t aot_substr_to_number_raw(uint64_t str_bits, int64_t pos);
int64_t aot_split_1char_to_slices(const char *data, int64_t len, uint8_t delim, const char **out_ptrs, int64_t *out_lens, int64_t max_parts);
uint64_t aot_slice_substr_to_number_raw(const char *data, int64_t len, int64_t pos);
int32_t aot_obj_has_key_raw(VM *vm, uint64_t obj_bits, uint64_t key_bits);
uint64_t aot_obj_get_raw(VM *vm, uint64_t obj_bits, uint64_t key_bits);
int32_t aot_obj_set_raw(VM *vm, uint64_t obj_bits, uint64_t key_bits, uint64_t val_bits);
uint64_t aot_result_unwrap_raw(VM *vm, uint64_t obj_bits);
void jit_str_append_slot(VM *, uint32_t);
void jit_format_value(VM *, uint32_t);
void jit_bit_and(VM *);
void jit_bit_or(VM *);
void jit_bit_xor(VM *);
void jit_bit_not(VM *);
void jit_lshift(VM *);
void jit_rshift(VM *);
void jit_not(VM *);
void jit_eq(VM *);
void jit_ne(VM *);
void jit_strict_eq(VM *);
void jit_strict_ne(VM *);
void jit_lt(VM *);
void jit_le(VM *);
void jit_gt(VM *);
void jit_ge(VM *);
int64_t jit_check_truthy(VM *);
int64_t jit_check_none(VM *);
void jit_call(VM *, uint32_t);
void jit_call_value(VM *, uint32_t, uint32_t);
void jit_call_spread(VM *, uint32_t);
void jit_call_typeof(VM *);
void jit_call_to_number(VM *);
void jit_substr_to_number(VM *);
void jit_load_this(VM *);
void jit_new_instance(VM *, uint32_t, uint32_t);
void jit_make_array(VM *, uint32_t);
uint64_t jit_make_array_reserved_raw(uint32_t);
uint64_t aot_make_array_3_raw(uint64_t, uint64_t, uint64_t);
uint64_t aot_str_concat_str_int_raw(uint64_t, int64_t);
uint64_t aot_json_stringify_unwrap_raw(VM *, uint64_t, uint64_t, uint32_t);
uint64_t aot_json_parse_unwrap_raw(VM *, uint64_t, uint64_t, uint32_t);
int32_t aot_json_check_stringify_raw(VM *, uint64_t, uint32_t);
int32_t aot_json_check_parse_raw(VM *, uint64_t, uint32_t);
char *aot_json_buf_put_int(char *, int64_t);
char *aot_json_buf_put_str(char *, char *, uint64_t);
uint64_t aot_make_string_from_buf(const char *, uint64_t);
int32_t aot_json_parse_scalar_raw(uint64_t, const void *, uint32_t, int64_t *);
uint64_t aot_call_delegate_3_raw(VM *, uint64_t, uint64_t, uint64_t, uint64_t);
void aot_delegate_prepare(VM *, uint64_t);
uint64_t aot_call_delegate_3_prepared(VM *, uint64_t, uint64_t, uint64_t, uint64_t);
void jit_array_push(VM *);
void jit_array_spread(VM *);
void jit_iter_array(VM *);
void jit_make_object_site(VM *, uint32_t, void *);
uint64_t jit_make_object_shaped_raw(const void *, uint32_t, uint64_t, uint64_t, uint64_t, uint64_t);
uint64_t jit_make_object_shaped_raw6(const void *, uint32_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
void jit_safepoint_keep(VM *);
void jit_make_closure(VM *, void *);
void jit_reserve(VM *, uint32_t);
void jit_get_index(VM *);
void jit_set_index(VM *);
void jit_get_property(VM *, uint32_t);
void jit_set_property(VM *, uint32_t);
void jit_load_capture(VM *, uint32_t);
void jit_store_capture(VM *, uint32_t);
void jit_load_builtin(VM *, uint32_t);
void jit_variant_tag(VM *);
void jit_variant_enum(VM *);
void jit_variant_data(VM *);
void jit_make_regex(VM *, uint32_t, uint32_t);
void jit_object_spread(VM *);
void jit_object_set(VM *, uint32_t);
void jit_str_append_global(VM *, uint32_t);
void jit_check_type(VM *, uint32_t, uint64_t);
void jit_check_type_aot(VM *, uint32_t, uint64_t);
void jit_throw(VM *);
void jit_spawn(VM *);
void jit_make_kv_pairs(VM *);
void jit_pow(VM *);
void jit_call_method(VM *, uint32_t, uint32_t);
void jit_array_push_val(VM *, uint32_t);
void jit_method_length(VM *);
void jit_method_char_code_at(VM *);
void jit_method_starts_with(VM *);
void jit_method_substr(VM *, uint32_t);
void jit_method_split(VM *);
void jit_method_has_key(VM *);
void jit_poll_shutdown(VM *);
void jit_add_op(VM *);
void jit_sub_op(VM *);
void jit_mul_op(VM *);
void jit_div_op(VM *);
void jit_mod_op(VM *);
void jit_neg_op(VM *);
void jit_make_object_site_aot(VM *, uint32_t, uint32_t);
void jit_make_closure_aot(VM *, uint32_t);
const void *jit_aot_gc_trigger_ptr();
const void *jit_aot_object_shape_for_site(void *, uint64_t, uint64_t, uint64_t);
const void *jit_aot_object_shape_for_site6(void *, uint64_t, uint64_t, uint64_t, uint64_t);
uint64_t aot_load_global_slow(VM *, uint32_t);
uint64_t aot_load_prop_slow(VM *, uint64_t, uint32_t, const void **, uint32_t *);
}

extern "C" {} // extern "C"
