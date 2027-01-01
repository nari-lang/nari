// AOT-only runtime helpers called directly from LLVM-emitted code.
#include "aot/aot_abi.h"
#include "bytecode/bytecode.h"
#include "common_data.h"
#include "compiler_support.h"
#include "core_types.h"
#include "gc.h"
#include "jit/jit_helpers.h"
#include "runtime.h"

#include <charconv>
#include <cstring>
#include <string>

using namespace nari::bytecode;

extern "C" {

uint64_t aot_coerce_index_raw(uint64_t raw) {
    Value v = Value::from_raw(raw);
    if (!v.is_float()) {
        return raw;
    }
    const double f = v.get_float();
    if (f >= -140737488355328.0 && f < 140737488355328.0 && f == f) {
        const int64_t iv = static_cast<int64_t>(f);
        if (static_cast<double>(iv) == f) {
            return Value::make_int(iv).raw_bits();
        }
    }
    return raw;
}

uint64_t aot_call_builtin(VM *vm, void *fn_ptr, void *argv, uint64_t argc) {
    auto fn = reinterpret_cast<NariAotBuiltinThunk>(fn_ptr);
    uint64_t raw = fn(vm->runtime_ptr(), argv, argc, nullptr);
    if (NARI_UNLIKELY(Runtime::g_runtime_error_occurred.load())) {
        vm->has_error = true;
        vm->jit_bail = true;
        return Value::none().raw_bits();
    }
    if (NARI_UNLIKELY(vm->has_error || vm->jit_bail)) {
        vm->jit_bail = true;
        return Value::none().raw_bits();
    }
    return raw;
}

uint64_t aot_call_user_slow(VM *vm, uint32_t func_idx, uint32_t argc, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    Value args[6] = {Value::from_raw(a0), Value::from_raw(a1), Value::from_raw(a2), Value::from_raw(a3), Value::from_raw(a4), Value::from_raw(a5)};
    size_t saved_frame_depth = vm->frames.size();
    size_t saved_stack_size = vm->stack.size();
    vm->call_user_function_span(func_idx, args, argc, {}, nullptr);
    vm->drain_to_depth(saved_frame_depth);
    Value result = Value::none();
    if (vm->stack.size() > saved_stack_size) {
        result = vm->pop();
    }
    if (NARI_UNLIKELY(Runtime::g_runtime_error_occurred.load())) {
        vm->has_error = true;
    }
    if (NARI_UNLIKELY(vm->has_error)) {
        vm->jit_bail = true;
        return Value::none().raw_bits();
    }
    if (NARI_UNLIKELY(vm->runtime->has_pending_throw())) {
        Value err = vm->runtime->take_pending_throw();
        bool caught = vm->dispatch_throw(std::move(err));
        vm->has_error = !caught;
        vm->jit_bail = true;
        return Value::none().raw_bits();
    }
    return result.raw_bits();
}

uint64_t aot_call_builtin_throw(VM *vm, void *fn_ptr, void *argv, uint64_t argc) {
    uint64_t raw = aot_call_builtin(vm, fn_ptr, argv, argc);
    if (NARI_UNLIKELY(vm->runtime->has_pending_throw())) {
        Value err = vm->runtime->take_pending_throw();
        bool caught = vm->dispatch_throw(std::move(err));
        vm->has_error = !caught;
        vm->jit_bail = true;
        return Value::none().raw_bits();
    }
    return raw;
}

int64_t aot_str_concat_to_buf(const uint64_t *raw_vals, uint32_t count, char *out_buf, size_t out_cap) {
    char *dst = out_buf;
    char *const out_end = out_buf + out_cap;
    const Value *vals = reinterpret_cast<const Value *>(raw_vals);
    for (uint32_t i = 0; i < count; ++i) {
        const Value &v = vals[i];
        if (v.is_string() && !v.is_sso()) {
            const auto *so = static_cast<const StringObj *>(v.heap_ptr());
            const size_t n = so->cached_len;
            if (NARI_UNLIKELY(static_cast<size_t>(out_end - dst) < n)) {
                return -1;
            }
            if (n) {
                std::memcpy(dst, so->cached_data, n);
                dst += n;
            }
        } else if (v.is_int()) {
            const int64_t iv = v.get_int();
            if (NARI_LIKELY(iv >= 0 && iv <= 4294967295LL && out_end - dst >= 12)) {
                uint32_t u = static_cast<uint32_t>(iv);
                if (u < 10) {
                    *dst++ = static_cast<char>('0' + u);
                } else if (u < 100) {
                    std::memcpy(dst, digits_lut + u * 2, 2);
                    dst += 2;
                } else if (u < 10000) {
                    uint32_t hi = u / 100;
                    uint32_t lo = u - hi * 100;
                    if (hi < 10) {
                        *dst++ = static_cast<char>('0' + hi);
                    } else {
                        std::memcpy(dst, digits_lut + hi * 2, 2);
                        dst += 2;
                    }
                    std::memcpy(dst, digits_lut + lo * 2, 2);
                    dst += 2;
                } else if (u < 1000000) {
                    uint32_t hi = u / 10000;
                    uint32_t rem = u - hi * 10000;
                    uint32_t mid = rem / 100;
                    uint32_t lo = rem - mid * 100;
                    if (hi < 10) {
                        *dst++ = static_cast<char>('0' + hi);
                    } else {
                        std::memcpy(dst, digits_lut + hi * 2, 2);
                        dst += 2;
                    }
                    std::memcpy(dst, digits_lut + mid * 2, 2);
                    dst += 2;
                    std::memcpy(dst, digits_lut + lo * 2, 2);
                    dst += 2;
                } else {
                    char tmp[12];
                    char *p = tmp + 12;
                    while (u >= 100) {
                        uint32_t q = u / 100;
                        uint32_t r = u - q * 100;
                        p -= 2;
                        std::memcpy(p, digits_lut + r * 2, 2);
                        u = q;
                    }
                    if (u >= 10) {
                        p -= 2;
                        std::memcpy(p, digits_lut + u * 2, 2);
                    } else {
                        *--p = static_cast<char>('0' + u);
                    }
                    size_t n = static_cast<size_t>((tmp + 12) - p);
                    std::memcpy(dst, p, n);
                    dst += n;
                }
            } else if (NARI_LIKELY(out_end - dst >= 24)) {
                dst = nari_small_num::format_i64(dst, iv);
            } else {
                return -1;
            }
        } else if (v.is_bool()) {
            const char *s = v.get_bool() ? "true" : "false";
            const size_t n = v.get_bool() ? 4 : 5;
            if (NARI_UNLIKELY(static_cast<size_t>(out_end - dst) < n)) {
                return -1;
            }
            std::memcpy(dst, s, n);
            dst += n;
        } else if (v.is_none()) {
            if (NARI_UNLIKELY(out_end - dst < 6)) {
                return -1;
            }
            std::memcpy(dst, "<null>", 6);
            dst += 6;
        } else {
            return -1;
        }
    }
    return static_cast<int64_t>(dst - out_buf);
}

int64_t aot_split_1char_to_slices(const char *data, int64_t len, uint8_t delim, const char **out_ptrs, int64_t *out_lens, int64_t max_parts) {
    int64_t cnt = 0;
    int64_t start = 0;
    while (start <= len) {
        if (NARI_UNLIKELY(cnt >= max_parts)) {
            return -1;
        }
        const void *hit = std::memchr(data + start, delim, static_cast<size_t>(len - start));
        if (!hit) {
            out_ptrs[cnt] = data + start;
            out_lens[cnt] = len - start;
            ++cnt;
            break;
        }
        const int64_t pos = static_cast<const char *>(hit) - data;
        out_ptrs[cnt] = data + start;
        out_lens[cnt] = pos - start;
        ++cnt;
        start = pos + 1;
    }
    return cnt;
}

uint64_t aot_slice_substr_to_number_raw(const char *data, int64_t len, int64_t pos) {
    if (NARI_LIKELY(pos >= 0 && pos < len)) {
        const char *p = data + pos;
        const char *end = data + len;
        const size_t rem = static_cast<size_t>(end - p);
        if (NARI_LIKELY(rem >= 1 && rem <= 14 && *p >= '0' && *p <= '9')) {
            int64_t iv = 0;
            while (p < end) {
                unsigned d = static_cast<unsigned>(*p) - '0';
                if (NARI_UNLIKELY(d > 9)) {
                    return UINT64_MAX;
                }
                iv = iv * 10 + static_cast<int64_t>(d);
                ++p;
            }
            return Value::make_int(iv).raw_bits();
        }
    }
    return UINT64_MAX;
}

uint64_t aot_substr_to_number_raw(uint64_t str_bits, int64_t pos) {
    Value recv = Value::from_raw(str_bits);
    if (NARI_LIKELY(recv.is_string() && !recv.is_sso())) {
        const auto *so = static_cast<const StringObj *>(recv.heap_ptr());
        const size_t len = so->cached_len;
        if (NARI_LIKELY(pos >= 0 && static_cast<size_t>(pos) < len)) {
            const char *p = so->cached_data + pos;
            const char *end = so->cached_data + len;
            const size_t rem = static_cast<size_t>(end - p);
            if (NARI_LIKELY(rem >= 1 && rem <= 14 && *p >= '0' && *p <= '9')) {
                int64_t iv = 0;
                while (p < end) {
                    unsigned d = static_cast<unsigned>(*p) - '0';
                    if (NARI_UNLIKELY(d > 9)) {
                        return UINT64_MAX;
                    }
                    iv = iv * 10 + static_cast<int64_t>(d);
                    ++p;
                }
                return Value::make_int(iv).raw_bits();
            }
        }
    }
    return UINT64_MAX;
}

uint64_t aot_result_unwrap_raw(VM *vm, uint64_t obj_bits) {
    Value obj = Value::from_raw(obj_bits);
    if (NARI_LIKELY(obj.is_object())) {
        ObjectObj *o = obj.get_obj_ptr();
        const uint16_t ok_id = vm->runtime->ok_variant_desc();
        if (NARI_LIKELY(ok_id != 0 && o && o->extras && o->extras->variant_desc == ok_id)) {
            // Respect an own `unwrap` field when it shadows the standard
            // variant method (dict-mode or added fields fall back too).
            if (NARI_UNLIKELY(o->dict_mode)) {
                return UINT64_MAX;
            }
            static const uint32_t unwrap_fid = intern_field("unwrap");
            if (o->shape) {
                const uint32_t slot = o->shape->slot_of(unwrap_fid);
                if (NARI_UNLIKELY(slot != ObjectShape::NoSlot)) {
                    const ScriptRuntime::VariantDescriptor *desc = vm->runtime->variant_descriptor(ok_id);
                    const bool standard = desc && desc->cached_shape == o->shape && slot < desc->cached_method_vals.size() && slot < o->fields.size() &&
                                          o->fields[slot].raw_bits() == desc->cached_method_vals[slot].raw_bits();
                    if (!standard) {
                        return UINT64_MAX;
                    }
                }
            }
            return o->extras->lazy_payload.raw_bits();
        }
    }
    return UINT64_MAX;
}

uint64_t aot_load_global_slow(VM *vm, uint32_t name_idx) {
    jit_load_global(vm, name_idx);
    if (NARI_UNLIKELY(vm->jit_bail)) {
        return Value::none().raw_bits();
    }
    return vm->pop().raw_bits();
}

uint64_t aot_load_prop_slow(VM *vm, uint64_t obj_bits, uint32_t name_idx, const void **ic_shape, uint32_t *ic_slot) {
    vm->push(Value::from_raw(obj_bits));
    jit_get_property(vm, name_idx);
    if (NARI_UNLIKELY(vm->jit_bail)) {
        return Value::none().raw_bits();
    }
    Value res = vm->pop();
    if (vm->aot_string_consts && ic_shape && ic_slot) {
        Value key_v = Value::from_raw(vm->aot_string_consts[name_idx]);
        if (key_v.is_string()) {
            const auto *kstr = static_cast<const StringObj *>(key_v.heap_ptr());
            if (kstr->cached_shape && (reinterpret_cast<uintptr_t>(kstr->cached_shape) & 1u) == 0) {
                *ic_shape = kstr->cached_shape;
                *ic_slot = kstr->cached_slot;
            }
        }
    }
    return res.raw_bits();
}

static NARI_ALWAYS_INLINE bool aot_json_method_matches(
    VM *vm, uint64_t recv_bits, uint32_t expected_fn_idx, const char *method_name, const ObjectShape *&cached_sh, uint32_t &cached_slot, uint32_t &cached_fid
) {
    Value recv = Value::from_raw(recv_bits);
    if (NARI_UNLIKELY(!recv.is_object() || !vm->chunk || expected_fn_idx >= vm->chunk->functions.size())) {
        return false;
    }
    const ObjectObj *o = recv.get_obj_ptr();
    const Value *m = nullptr;
    if (NARI_LIKELY(!o->dict_mode && o->shape == cached_sh && cached_slot < o->fields.size())) {
        m = &o->fields[cached_slot];
    } else {
        if (NARI_UNLIKELY(cached_fid == UINT32_MAX)) {
            cached_fid = intern_field(method_name);
        }
        if (!o->dict_mode) {
            uint32_t sl = o->shape->slot_of(cached_fid);
            if (sl != ObjectShape::NoSlot && sl < o->fields.size()) {
                cached_sh = o->shape;
                cached_slot = sl;
                m = &o->fields[sl];
            }
        } else {
            m = o->get_field_by_id(cached_fid);
        }
    }
    return NARI_LIKELY(m && m->is_function() && m->get_function().jit_meta == &vm->chunk->functions[expected_fn_idx]);
}

int32_t aot_json_check_stringify_raw(VM *vm, uint64_t recv_bits, uint32_t expected_fn_idx) {
    static const ObjectShape *cached_sh = nullptr;
    static uint32_t cached_slot = ObjectShape::NoSlot;
    static uint32_t cached_fid = UINT32_MAX;
    return aot_json_method_matches(vm, recv_bits, expected_fn_idx, "stringify", cached_sh, cached_slot, cached_fid) ? 1 : 0;
}

int32_t aot_json_check_parse_raw(VM *vm, uint64_t recv_bits, uint32_t expected_fn_idx) {
    static const ObjectShape *cached_sh = nullptr;
    static uint32_t cached_slot = ObjectShape::NoSlot;
    static uint32_t cached_fid = UINT32_MAX;
    return aot_json_method_matches(vm, recv_bits, expected_fn_idx, "parse", cached_sh, cached_slot, cached_fid) ? 1 : 0;
}

uint64_t aot_json_stringify_unwrap_raw(VM *vm, uint64_t recv_bits, uint64_t arg_bits, uint32_t expected_fn_idx) {
    if (NARI_LIKELY(aot_json_check_stringify_raw(vm, recv_bits, expected_fn_idx))) {
        Value out_str;
        if (NARI_LIKELY(vm->runtime->json_stringify_compact_direct(Value::from_raw(arg_bits), out_str))) {
            return out_str.raw_bits();
        }
    }
    return UINT64_MAX;
}

uint64_t aot_json_parse_unwrap_raw(VM *vm, uint64_t recv_bits, uint64_t arg_bits, uint32_t expected_fn_idx) {
    if (NARI_LIKELY(aot_json_check_parse_raw(vm, recv_bits, expected_fn_idx))) {
        Value out_val;
        if (NARI_LIKELY(vm->runtime->json_parse_direct(Value::from_raw(arg_bits), out_val))) {
            return out_val.raw_bits();
        }
    }
    return UINT64_MAX;
}

uint64_t aot_make_array_3_raw(uint64_t v0, uint64_t v1, uint64_t v2) {
    auto &gc = GarbageCollector::instance();
    ArrayObj *arr_obj = gc.pop_recycled_array();
    if (NARI_UNLIKELY(!arr_obj)) {
        arr_obj = new ArrayObj();
        arr_obj->type_tag = ValueTag::Array;
    }
    if (NARI_UNLIKELY(arr_obj->v.capacity() < 3)) {
        arr_obj->v.reserve(3);
    }
    Value *dst = arr_obj->v.storage_begin;
    dst[0] = Value::from_raw(v0);
    dst[1] = Value::from_raw(v1);
    dst[2] = Value::from_raw(v2);
    arr_obj->v.storage_end = dst + 3;
    gc.track_new_fast(arr_obj, static_cast<uint32_t>(sizeof(ArrayObj)));
    return Value::NB_HEAP_TAG | reinterpret_cast<uint64_t>(arr_obj);
}

void aot_delegate_prepare(VM *vm, uint64_t delegate_bits) {
    Value del = Value::from_raw(delegate_bits);
    if (!del.is_delegate() || !vm || !vm->chunk) {
        return;
    }
    DelegateData *d = del.get_delegate();
    if (!d || !d->handler.is_object()) {
        return;
    }
    ObjectObj *h = d->handler.get_obj_ptr();
    if (!h || h->dict_mode || h->lazy_field_mask != 0) {
        return;
    }
    static const uint32_t trap_ids[4] = {intern_field("get"), intern_field("set"), intern_field("has"), intern_field("call")};
    d->trap_shape = h->shape;
    d->trap_call_no_escape = false;
    for (int i = 0; i < 4; ++i) {
        const uint32_t slot = h->shape ? h->shape->slot_of(trap_ids[i]) : ObjectShape::NoSlot;
        d->trap_slots[i] = slot != ObjectShape::NoSlot ? static_cast<int32_t>(slot) : -1;
        d->trap_fn_raw[i] = 0;
        d->trap_fast_entry[i] = nullptr;
        if (d->trap_slots[i] < 0 || static_cast<size_t>(d->trap_slots[i]) >= h->fields.size()) {
            continue;
        }
        const Value &trap = h->fields[static_cast<size_t>(d->trap_slots[i])];
        if (!trap.is_function()) {
            continue;
        }
        const FunctionData &fd = trap.get_function();
        if (fd.jit_func_idx < 0 || static_cast<size_t>(fd.jit_func_idx) >= vm->chunk->functions.size() || (fd.captures && !fd.captures->empty())) {
            continue;
        }
        const FunctionMeta *fast_func = &vm->chunk->functions[static_cast<uint32_t>(fd.jit_func_idx)];
        if (fast_func->aot_fast_entry == nullptr || fast_func->rest_param_index >= 0) {
            continue;
        }
        d->trap_fn_raw[i] = trap.raw_bits();
        d->trap_fast_entry[i] = reinterpret_cast<void *>(fast_func->aot_fast_entry);
        if (i == 3) {
            d->trap_call_no_escape = fast_func->param1_no_escape;
        }
    }
}

__attribute__((always_inline)) uint64_t aot_call_delegate_3_prepared(VM *vm, uint64_t callee_bits, uint64_t a0, uint64_t a1, uint64_t a2) {
    Value callee = Value::from_raw(callee_bits);
    DelegateData *d = callee.is_delegate() ? callee.get_delegate() : nullptr;
    if (NARI_LIKELY(
            d && d->trap_fast_entry[3] != nullptr && d->trap_call_no_escape && !vm->gdb_nari_active && vm->jit_call_depth < 512 &&
            !Value::from_raw(a0).is_heap() && !Value::from_raw(a1).is_heap() && !Value::from_raw(a2).is_heap()
        )) {
        Value buf[3] = {Value::from_raw(a0), Value::from_raw(a1), Value::from_raw(a2)};
        ArrayObj arr_obj;
        arr_obj.type_tag = ValueTag::Array;
        arr_obj.v.storage_begin = buf;
        arr_obj.v.storage_end = buf + 3;
        arr_obj.v.storage_capacity = buf + 3;
        const uint64_t arr_bits = Value::NB_HEAP_TAG | reinterpret_cast<uint64_t>(&arr_obj);
        vm->jit_call_depth++;
        const uint64_t rbits = reinterpret_cast<AotFastFn>(d->trap_fast_entry[3])(vm, d->target.raw_bits(), arr_bits, Value::none().raw_bits());
        vm->jit_call_depth--;
        arr_obj.v.reset_empty_without_free();
        if (NARI_UNLIKELY(vm->jit_bail)) {
            return UINT64_MAX;
        }
        return rbits;
    }
    return UINT64_MAX;
}

__attribute__((noinline, cold)) static uint64_t aot_str_concat_str_int_long(const char *pdata, size_t plen, const char *np, size_t nlen) {
    std::string out;
    out.reserve(plen + nlen);
    out.append(pdata, plen);
    out.append(np, nlen);
    return Value::make_string(std::move(out)).raw_bits();
}

__attribute__((always_inline)) uint64_t aot_str_concat_str_int_raw(uint64_t str_bits, int64_t n) {
    Value sv = Value::from_raw(str_bits);
    if (NARI_UNLIKELY(!sv.is_string())) {
        return UINT64_MAX;
    }
    const auto *so = static_cast<const StringObj *>(sv.heap_ptr());
    const char *pdata = so->cached_data;
    const size_t plen = so->cached_len;
    if (NARI_LIKELY(plen >= 1 && plen <= 4 && n >= 0 && n < 64)) {
        struct ShortConcatEntry {
            uint64_t key = 0;
            uint64_t val = 0;
        };
        static ShortConcatEntry cache[256];
        uint32_t prefix = 0;
        std::memcpy(&prefix, pdata, plen);
        const uint64_t ckey = (static_cast<uint64_t>(prefix) << 16) | (static_cast<uint64_t>(plen) << 8) | static_cast<uint64_t>(n);
        ShortConcatEntry &e = cache[((ckey * 0x9E3779B97F4A7C15ULL) >> 56) & 255];
        if (NARI_LIKELY(e.val != 0 && e.key == ckey)) {
            return e.val;
        }
        if (e.val == 0) {
            char buf[16];
            std::memcpy(buf, pdata, plen);
            char *num_end = nari_small_num::format_i64(buf + plen, n);
            auto *sobj = new StringObj(buf, static_cast<size_t>(num_end - buf));
            e.key = ckey;
            e.val = Value::NB_HEAP_TAG | reinterpret_cast<uint64_t>(sobj);
            return e.val;
        }
    }
    char num_buf[24];
    char *np = num_buf + sizeof(num_buf);
    uint64_t u = n < 0 ? static_cast<uint64_t>(-(n + 1)) + 1 : static_cast<uint64_t>(n);
    while (u >= 100) {
        uint64_t r = u % 100;
        u /= 100;
        np -= 2;
        std::memcpy(np, digits_lut + r * 2, 2);
    }
    if (u >= 10) {
        np -= 2;
        std::memcpy(np, digits_lut + u * 2, 2);
    } else {
        *--np = static_cast<char>('0' + u);
    }
    if (n < 0) {
        *--np = '-';
    }
    const size_t nlen = static_cast<size_t>((num_buf + sizeof(num_buf)) - np);
    const size_t total = plen + nlen;
    if (NARI_LIKELY(total <= 128)) {
        char out[128];
        if (plen) {
            std::memcpy(out, pdata, plen);
        }
        std::memcpy(out + plen, np, nlen);
        return Value::make_string_sv(out, total).raw_bits();
    }
    return aot_str_concat_str_int_long(pdata, plen, np, nlen);
}

// AOT emitters pass stable, site-unique addresses emitted in LLVM IR. Object
// ICs only use them as identity keys. Closure sites point to emitted capture
// descriptor bytes, so no bytecode stream is needed at runtime.
void aot_make_object_site(VM *vm, uint32_t size, const void *site) {
    jit_make_object_site(vm, size, const_cast<void *>(site));
}

const void *aot_object_shape_for_site(void *vm_ptr, const void *site_ptr, uint32_t size, uint64_t s01, uint64_t s23) {
    VM *vm = static_cast<VM *>(vm_ptr);
    uint32_t sidx[4] = {
        static_cast<uint32_t>(s01 & 0xFFFFFFFFu),
        static_cast<uint32_t>(s01 >> 32),
        static_cast<uint32_t>(s23 & 0xFFFFFFFFu),
        static_cast<uint32_t>(s23 >> 32),
    };
    return vm->aot_object_shape_for_site(static_cast<const uint8_t *>(site_ptr), size, sidx);
}

const void *aot_object_shape_for_site6(void *vm_ptr, const void *site_ptr, uint32_t size, uint64_t s01, uint64_t s23, uint64_t s45) {
    VM *vm = static_cast<VM *>(vm_ptr);
    uint32_t sidx[6] = {
        static_cast<uint32_t>(s01 & 0xFFFFFFFFu),
        static_cast<uint32_t>(s01 >> 32),
        static_cast<uint32_t>(s23 & 0xFFFFFFFFu),
        static_cast<uint32_t>(s23 >> 32),
        static_cast<uint32_t>(s45 & 0xFFFFFFFFu),
        static_cast<uint32_t>(s45 >> 32),
    };
    return vm->aot_object_shape_for_site(static_cast<const uint8_t *>(site_ptr), size, sidx);
}

} // extern "C"

namespace nari {
namespace bytecode {
namespace {

Value invoke_method_callable(VM *vm, const Value &fn_arg, Value *args, size_t argc) {
    Value fn = fn_arg;
    VM::TempRootScope roots(*vm);
    roots.add(&fn);
    if (NARI_UNLIKELY(!fn.is_function())) {
        vm->runtime->request_pending_throw(Value::make_string("attempt to call non-function value: " + fn.to_string()));
        return Value::none();
    }
    const FunctionData &fd = fn.get_function();
    if (fd.variant_id) {
        return vm->runtime->make_variant_value(fd.variant_id, args, argc);
    }
    if (fd.variant_method_fn) {
        return fd.variant_method_fn(vm, fd.variant_method_id, Value::none(), args, argc);
    }
    if (fd.jit_builtin_id) {
        const ScriptRuntime::BuiltinFn bf = ScriptRuntime::jit_builtin_table()[fd.jit_builtin_id];
        if (bf) {
            return vm->call_builtin_member(bf, args, argc);
        }
    }
    return vm->call_function_value_span(fn, args, argc, nullptr);
}

Value construct_named_variant(VM *vm, const char *enum_name, const char *variant_name, bool has_payload, Value payload) {
    VM::TempRootScope roots(*vm);
    roots.add(&payload);
    Value ctor = vm->get_global(variant_name);
    roots.add(&ctor);
    if (ctor.is_function()) {
        return invoke_method_callable(vm, ctor, has_payload ? &payload : nullptr, has_payload ? 1 : 0);
    }
    const uint8_t kind = has_payload ? 1 : 0;
    const uint16_t desc = vm->runtime->find_or_create_variant_descriptor(enum_name, variant_name, kind, {});
    return vm->runtime->make_variant_value(desc, has_payload ? &payload : nullptr, has_payload ? 1 : 0);
}

Value pending_panic(VM *vm, Value error) {
    vm->runtime->request_pending_throw(std::move(error));
    return Value::none();
}

bool method_state_failed(VM *vm) {
    return vm->has_error || vm->jit_bail || vm->runtime->has_pending_throw();
}

} // namespace

__attribute__((noinline)) Value invoke_builtin_variant_method(VM *vm, uint16_t method_id, const Value &receiver, const Value *args, size_t argc) {
    if (NARI_UNLIKELY(!vm || !vm->runtime || method_id == 0)) {
        return Value::none();
    }
    Value recv = receiver;
    Value a0 = (args && argc > 0) ? args[0] : Value::none();
    Value payload = Value::none();
    Value result = Value::none();
    VM::TempRootScope roots(*vm);
    roots.add(&recv);
    roots.add(&a0);
    roots.add(&payload);
    roots.add(&result);

    const uint16_t vd = ScriptRuntime::variant_desc_of(recv);
    const ScriptRuntime::VariantDescriptor *desc = vm->runtime->variant_descriptor(vd);
    if (!desc) {
        return Value::none();
    }
    const bool is_result = desc->enum_name == "Result";
    const bool is_option = desc->enum_name == "Option";
    const bool is_error = desc->enum_name == "Error";
    const bool result_ok = is_result && desc->variant_name == "Ok";
    const bool result_err = is_result && desc->variant_name == "Err";
    const bool option_some = is_option && desc->variant_name == "Some";
    const bool option_none = is_option && desc->variant_name == "None";
    payload = ScriptRuntime::variant_payload_of(recv);

    switch (static_cast<BuiltinVariantMethod>(method_id)) {
        case BuiltinVariantMethod::ResultIsOk:
            return result_ok ? Value::make_bool(true) : (result_err ? Value::make_bool(false) : Value::none());
        case BuiltinVariantMethod::ResultIsErr:
            return result_err ? Value::make_bool(true) : (result_ok ? Value::make_bool(false) : Value::none());
        case BuiltinVariantMethod::ResultExpect:
            if (result_ok) {
                return payload;
            }
            if (result_err) {
                return pending_panic(vm, a0);
            }
            return Value::none();
        case BuiltinVariantMethod::ResultUnwrap:
            if (result_ok) {
                return payload;
            }
            if (result_err) {
                return pending_panic(vm, payload);
            }
            return Value::none();
        case BuiltinVariantMethod::ResultUnwrapOr:
            if (result_ok) {
                return payload;
            }
            if (result_err) {
                return a0;
            }
            return Value::none();
        case BuiltinVariantMethod::ResultUnwrapErr:
            if (result_err) {
                return payload;
            }
            if (result_ok) {
                return pending_panic(vm, Value::make_string("Called unwrap_err on Ok value"));
            }
            return Value::none();
        case BuiltinVariantMethod::ResultMap:
            if (result_ok) {
                result = invoke_method_callable(vm, a0, &payload, 1);
                if (method_state_failed(vm)) {
                    return Value::none();
                }
                return construct_named_variant(vm, "Result", "Ok", true, result);
            }
            return result_err ? recv : Value::none();
        case BuiltinVariantMethod::ResultMapErr:
            if (result_err) {
                result = invoke_method_callable(vm, a0, &payload, 1);
                if (method_state_failed(vm)) {
                    return Value::none();
                }
                return construct_named_variant(vm, "Result", "Err", true, result);
            }
            return result_ok ? recv : Value::none();
        case BuiltinVariantMethod::ResultAndThen:
            if (result_ok) {
                return invoke_method_callable(vm, a0, &payload, 1);
            }
            return result_err ? recv : Value::none();
        case BuiltinVariantMethod::ResultOrElse:
            if (result_err) {
                return invoke_method_callable(vm, a0, &payload, 1);
            }
            return result_ok ? recv : Value::none();
        case BuiltinVariantMethod::OptionIsSome:
            return option_some ? Value::make_bool(true) : (option_none ? Value::make_bool(false) : Value::none());
        case BuiltinVariantMethod::OptionIsNone:
            return option_none ? Value::make_bool(true) : (option_some ? Value::make_bool(false) : Value::none());
        case BuiltinVariantMethod::OptionExpect:
            if (option_some) {
                return payload;
            }
            if (option_none) {
                return pending_panic(vm, a0);
            }
            return Value::none();
        case BuiltinVariantMethod::OptionUnwrap:
            if (option_some) {
                return payload;
            }
            if (option_none) {
                return pending_panic(vm, Value::make_string("Called unwrap on None value"));
            }
            return Value::none();
        case BuiltinVariantMethod::OptionUnwrapOr:
            if (option_some) {
                return payload;
            }
            if (option_none) {
                return a0;
            }
            return Value::none();
        case BuiltinVariantMethod::OptionMap:
            if (option_some) {
                result = invoke_method_callable(vm, a0, &payload, 1);
                if (method_state_failed(vm)) {
                    return Value::none();
                }
                return construct_named_variant(vm, "Option", "Some", true, result);
            }
            return option_none ? construct_named_variant(vm, "Option", "None", false, Value::none()) : Value::none();
        case BuiltinVariantMethod::OptionAndThen:
            if (option_some) {
                return invoke_method_callable(vm, a0, &payload, 1);
            }
            return option_none ? construct_named_variant(vm, "Option", "None", false, Value::none()) : Value::none();
        case BuiltinVariantMethod::OptionOrElse:
            if (option_some) {
                return construct_named_variant(vm, "Option", "Some", true, payload);
            }
            if (option_none) {
                result = invoke_method_callable(vm, a0, nullptr, 0);
                return result;
            }
            return Value::none();
        case BuiltinVariantMethod::OptionFilter:
            if (option_some) {
                result = invoke_method_callable(vm, a0, &payload, 1);
                if (method_state_failed(vm)) {
                    return Value::none();
                }
                if (is_truthy(result)) {
                    return construct_named_variant(vm, "Option", "Some", true, payload);
                }
                return construct_named_variant(vm, "Option", "None", false, Value::none());
            }
            return option_none ? construct_named_variant(vm, "Option", "None", false, Value::none()) : Value::none();
        case BuiltinVariantMethod::ErrorMessage:
            return is_error ? payload : Value::none();
        case BuiltinVariantMethod::None:
            return Value::none();
    }
    return Value::none();
}

} // namespace bytecode
} // namespace nari
