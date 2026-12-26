#ifndef DISABLE_JIT
#include "jit_helpers.h"
#include "common_data.h"
#include "compiler_support.h"
#include "int_overflow.h"
#include "io.h"
#include "parser_api.h"
#include "runtime/session.h"
#include "stl_layout.h"
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <thread>
#include <unordered_set>
#include <vector>

using namespace nari::bytecode;

// Helper functions called from JIT-compiled code.
// Same operations as execute_instruction() but as standalone functions so the JIT can call them directly.

static void jit_dispatch_script_throw(VM *vm, Value error) {
    // Bail by return; longjmp through JIT frames crashes on Windows ARM64.
    bool caught = vm->dispatch_throw(std::move(error));
    vm->has_error = !caught;
    vm->jit_bail = true;
}

static inline bool jit_handle_runtime_error_and_throw(VM *vm) {
    if (NARI_UNLIKELY(Runtime::g_runtime_error_occurred.load())) {
        vm->has_error = true;
        vm->jit_bail = true;
        return true;
    }
    if (NARI_UNLIKELY(vm->has_error)) {
        vm->jit_bail = true;
    }
    if (NARI_UNLIKELY(vm->runtime->has_pending_throw())) {
        Value err = vm->runtime->take_pending_throw();
        jit_dispatch_script_throw(vm, std::move(err));
    }
    return false;
}

template <typename Call>
static auto jit_runtime_call(VM *vm, Call &&call) -> decltype(call()) {
    auto result = call();
    if (NARI_UNLIKELY(jit_handle_runtime_error_and_throw(vm))) {
        return decltype(call()){};
    }
    return result;
}

template <typename Call>
static void jit_runtime_call_void(VM *vm, Call &&call) {
    call();
    jit_handle_runtime_error_and_throw(vm);
}

static inline void jit_abort_on_runtime_error(VM *vm) {
    if (NARI_UNLIKELY(vm->has_error)) {
        vm->jit_bail = true;
    }
}

extern "C" {

void jit_poll_shutdown(VM *vm) {
    if (NARI_UNLIKELY(Runtime::g_shutdown_requested.load())) {
        vm->jit_bail = true;
    }
}

void jit_push_bool(VM *vm, int64_t v) {
    vm->push(Value::make_bool(v != 0));
}

void jit_load_const(VM *vm, uint32_t idx) {
    auto *func = vm->current_function();
    Constant &c = func->constants[idx];
    switch (c.type) {
        case Constant::Type::NONE:
            vm->push(Value::none());
            break;
        case Constant::Type::INT:
            vm->push(Value::make_int(c.as_int));
            break;
        case Constant::Type::FLOAT:
            vm->push(Value::make_float(c.as_float));
            break;
        case Constant::Type::STRING:
            // shared immutable constant -- no per-load alloc/copy
            vm->push(vm->chunk->get_const_string(c.string_idx));
            break;
        case Constant::Type::FUNCTION:
            vm->push(Value::none());
            break;
    }
}

void jit_load_var(VM *vm, uint32_t idx) {
    auto &frame = vm->current_frame();
    if (Value *cell = frame.find_open_upvalue(idx)) {
        Value to_push = *cell;
        vm->push(std::move(to_push));
        return;
    }
    // push_back may reallocate vm->stack and invalidate the reference, so copy to a local first
    Value to_push = vm->stack[frame.slot_base + idx];
    vm->push(std::move(to_push));
}

void jit_store_var(VM *vm, uint32_t idx) {
    Value val = vm->peek();
    auto &frame = vm->current_frame();
    vm->stack[frame.slot_base + idx] = val;
    if (Value *cell = frame.find_open_upvalue(idx)) {
        *cell = val;
    }
}

// Ends a loop iteration: drops this frame's upvalue cells for locals at or above
// first_slot so the next iteration's closures get fresh cells instead of aliasing.
void jit_close_upvalues(VM *vm, uint32_t first_slot) {
    vm->current_frame().close_upvalues_from(static_cast<uint16_t>(first_slot));
}

void jit_load_global(VM *vm, uint32_t name_idx) {
    // Fast path: the indexed global cache (same one the interpreter's
    // OP_LOAD_GLOBAL uses) skips the get_global name-hash lookup. Hot for globals
    // referenced in loops (e.g. MOD / mix in the benchmark).
    if (NARI_LIKELY(name_idx < vm->global_cache_valid.size() && vm->global_cache_valid[name_idx])) {
        vm->push(vm->global_cache[name_idx]);
        return;
    }
    vm->push(vm->get_global(vm->chunk->strings[name_idx]));
}

void jit_store_global(VM *vm, uint32_t name_idx) {
    const std::string &name = vm->chunk->strings[name_idx];
    vm->set_global(name, vm->peek());
    // Keep the indexed global cache in sync, exactly like the interpreter's
    // OP_STORE_GLOBAL. jit_load_global now reads this cache, so a stale entry
    // here would make a subsequent load (JIT or interpreter) return the old value.
    if (name_idx < vm->global_cache.size()) {
        vm->global_cache[name_idx] = vm->peek();
        vm->global_cache_valid[name_idx] = 1;
    }
}

void jit_load_capture(VM *vm, uint32_t idx) {
    // Mirror the interpreter's OP_LOAD_CAPTURE (bytecode.cpp), but a JIT-compiled
    // closure carries its captures on vm->jit_captures_raw (a borrowed raw ptr set
    // by every compiled-code entry point) to avoid shared_ptr work on each load.
    auto *captures = vm->jit_captures_raw;
    if (captures && idx < captures->size()) {
        vm->push(*(*captures)[idx]); // dereference cell
    } else {
        vm->push(Value::none());
    }
}

void jit_store_capture(VM *vm, uint32_t idx) {
    // Mirror the interpreter's OP_STORE_CAPTURE: write through the cell, leaving the
    // stored value on the stack (peek, no pop). Reads vm->jit_captures_raw.
    auto *captures = vm->jit_captures_raw;
    if (captures && idx < captures->size()) {
        *(*captures)[idx] = vm->peek(); // write through cell
    }
}

void jit_load_builtin(VM *vm, uint32_t id) {
    vm->push(vm->get_internal_builtin(static_cast<uint16_t>(id)));
}

void jit_variant_tag(VM *vm) {
    const Value receiver = vm->peek(0);
    const auto *desc = vm->runtime->variant_descriptor(ScriptRuntime::variant_desc_of(receiver));
    vm->peek(0) = desc ? desc->variant_value : Value::none();
}

void jit_variant_enum(VM *vm) {
    const Value receiver = vm->peek(0);
    const auto *desc = vm->runtime->variant_descriptor(ScriptRuntime::variant_desc_of(receiver));
    vm->peek(0) = desc ? desc->enum_value : Value::none();
}

void jit_variant_data(VM *vm) {
    const Value receiver = vm->peek(0);
    vm->peek(0) = ScriptRuntime::variant_payload_of(receiver);
}

void jit_make_regex(VM *vm, uint32_t pattern_idx, uint32_t flags_idx) {
    const auto &strings = vm->chunk->strings;
    if (pattern_idx >= strings.size() || flags_idx >= strings.size()) {
        vm->has_error = true;
        vm->push(Value::none());
        return;
    }
    vm->push(Value::make_regex(strings[pattern_idx], strings[flags_idx]));
    vm->jit_safepoint();
}

void jit_object_spread(VM *vm) {
    Value source = vm->pop();
    Value &target_ref = vm->peek(0);
    if (!target_ref.is_object() || !source.is_object()) {
        fprintf(stderr, "OP_OBJECT_SPREAD: expected objects\n");
        vm->has_error = true;
        return;
    }
    ObjectObj *src = source.get_obj_ptr();
    ObjectObj *tgt = target_ref.get_obj_ptr();
    for (const auto &name : src->get_keys()) {
        if (const Value *val = src->get_field(name)) {
            tgt->set_field(name, *val);
        }
    }
}

void jit_object_set(VM *vm, uint32_t key_idx) {
    Value val = vm->pop();
    Value &obj_ref = vm->peek(0);
    if (!obj_ref.is_object()) {
        fprintf(stderr, "OP_OBJECT_SET: expected object\n");
        vm->has_error = true;
        return;
    }
    obj_ref.get_obj_ptr()->set_field(vm->chunk->strings[key_idx], std::move(val));
}

void jit_str_append_global(VM *vm, uint32_t name_idx) {
    Value result = vm->append_global_string(name_idx);
    vm->push(std::move(result));
    vm->jit_safepoint();
}

void jit_make_kv_pairs(VM *vm) {
    Value iterable = vm->pop();
    std::vector<Value> pairs;
    if (iterable.is_bytes()) {
        const auto &data = iterable.get_bytes();
        pairs.reserve(data.size());
        for (size_t i = 0; i < data.size(); i++) {
            std::vector<Value> pair;
            pair.push_back(Value::make_int(static_cast<int64_t>(i)));
            pair.push_back(Value::make_int(static_cast<int64_t>(data[i])));
            pairs.push_back(Value::make_array(std::move(pair)));
        }
    } else if (iterable.is_array()) {
        const auto &arr = iterable.get_array();
        pairs.reserve(arr.size());
        for (size_t i = 0; i < arr.size(); i++) {
            std::vector<Value> pair;
            pair.push_back(Value::make_int(static_cast<int64_t>(i)));
            pair.push_back(arr[i]);
            pairs.push_back(Value::make_array(std::move(pair)));
        }
    } else if (iterable.is_object()) {
        const ObjectObj *obj = iterable.get_obj_ptr();
        for (const auto &name : obj->get_keys()) {
            const Value *val = obj->get_field(name);
            if (!val) {
                continue;
            }
            std::vector<Value> pair;
            pair.push_back(Value::make_string(name));
            pair.push_back(*val);
            pairs.push_back(Value::make_array(std::move(pair)));
        }
    } else {
        fprintf(stderr, "bytecode: for-each (key, value) requires an array or object\n");
        vm->has_error = true;
    }
    vm->push(Value::make_array(std::move(pairs)));
    vm->jit_safepoint();
}

void jit_spawn(VM *vm) {
    Value func_val = vm->pop();
    auto handle = Value::make_handle_ptr();
    handle->state = HandleData::Running;
    Value handle_val = Value::make_handle(handle);
    {
        VM::TempRootScope rs(*vm);
        rs.add(&func_val);
        rs.add(&handle_val);
        namespace chrono = std::chrono;
        Value result = vm->call_function_value_sync(func_val, {});
        handle->result = result;
        handle->end_time = chrono::steady_clock::now();
        handle->state = HandleData::Completed;
    }
    vm->push(std::move(handle_val));
    vm->jit_safepoint();
}

void jit_throw(VM *vm) {
    Value error = vm->pop();
    jit_dispatch_script_throw(vm, std::move(error));
}

static bool jit_check_type_simple(VM *vm, const Value &val, const std::string &expected, bool &handled) {
    handled = true;
    if (expected == "int") return val.is_int();
    if (expected == "float") return val.is_float() || val.is_int(); // int widens to float, as in the static checker
    if (expected == "number") return val.is_numeric();
    if (expected == "string") return val.is_string();
    if (expected == "bool") return val.is_bool();
    if (expected == "null") return val.is_none();
    if (expected == "array") return val.is_array();
    if (expected == "object") return val.is_object() || val.is_class_instance();
    if (expected == "function") return val.is_function() || val.is_delegate();
    if (expected == "regex") return val.is_regex();
    if (expected == "any" || expected == "unknown") return true;
    if (expected == "void") return val.is_none();
    if (expected == "bytes") return val.is_bytes();
    if (expected == "Result" || expected.rfind("Result<", 0) == 0 ||
        expected == "Option" || expected.rfind("Option<", 0) == 0 ||
        expected == "Error") {
        const char *enum_name = expected.rfind("Result", 0) == 0 ? "Result"
                              : expected.rfind("Option", 0) == 0 ? "Option" : "Error";
        const auto *desc = vm->runtime->variant_descriptor(ScriptRuntime::variant_desc_of(val));
        return desc ? (desc->enum_name == enum_name) : val.is_object();
    }
    if (!expected.empty() && expected[0] == '(' && expected.find("=>") != std::string::npos &&
        expected.find('|') == std::string::npos && expected.find('<') == std::string::npos) {
        return val.is_function() || val.is_delegate();
    }
    if (expected == "number | null") return val.is_none() || val.is_numeric();
    if (expected == "int | null") return val.is_none() || val.is_int();
    if (expected.size() > 2 && expected.compare(expected.size() - 2, 2, "[]") == 0) {
        const std::string base = expected.substr(0, expected.size() - 2);
        auto primitive_ok = [&](const Value &v) -> bool {
            if (base == "any" || base == "unknown") return true;
            if (base == "int") return v.is_int();
            if (base == "float") return v.is_float() || v.is_int();
            if (base == "number") return v.is_numeric();
            if (base == "string") return v.is_string();
            if (base == "bool") return v.is_bool();
            if (base == "null") return v.is_none();
            if (base == "array") return v.is_array();
            if (base == "object") return v.is_object() || v.is_class_instance();
            if (base == "function") return v.is_function() || v.is_delegate();
            if (base == "bytes") return v.is_bytes();
            return false;
        };
        const bool known = base == "any" || base == "unknown" || base == "int" || base == "float" ||
                           base == "number" || base == "string" || base == "bool" || base == "null" ||
                           base == "array" || base == "object" || base == "function" || base == "bytes";
        if (known) {
            if (!val.is_array()) return false;
            const Array &arr = val.get_array();
            for (size_t i = 0; i < arr.size(); ++i) {
                if (!primitive_ok(arr[i])) return false;
            }
            return true;
        }
    }
    handled = false;
    return false;
}

static void jit_check_type_report(VM *vm, const Value &val, const std::string &expected, uint8_t ctx_byte, size_t instr_pc) {
    std::string actual;
    if (val.is_none()) {
        actual = "null";
    } else if (val.is_int()) {
        actual = "int";
    } else if (val.is_float()) {
        actual = "float";
    } else if (val.is_string()) {
        actual = "string";
    } else if (val.is_bool()) {
        actual = "bool";
    } else if (val.is_array()) {
        actual = "array";
    } else if (val.is_object()) {
        actual = "object";
    } else if (val.is_function()) {
        actual = "function";
    } else if (val.is_regex()) {
        actual = "regex";
    } else if (val.is_class_instance()) {
        actual = val.get_class_instance()->class_name;
    } else {
        actual = "unknown";
    }
    const char *ctx_str = ctx_byte == 0 ? "parameter" : ctx_byte == 1 ? "return value" : "variable";
    const FunctionMeta *fn = vm->current_function();
    int src_line = fn ? fn->resolve_line(instr_pc) : 0;
    const std::string fn_name = fn ? fn->display_name() : "";
    const std::string src_file = fn ? fn->source_file_for_pc(vm->chunk->strings, instr_pc) : "";
    std::string loc;
    if (!src_file.empty()) {
        loc = " at '" + (fn_name.empty() ? std::string("<anonymous>") : fn_name) + "' (" + src_file;
        if (src_line > 0) {
            loc += ":" + std::to_string(src_line);
        }
        loc += ")";
    } else if (!fn_name.empty()) {
        loc = " at '" + fn_name + "'";
    }
    std::string msg = std::string("TypeError: expected ") + ctx_str + " of type '" + expected + "', got '" + actual + "'" + loc;
    jit_dispatch_script_throw(vm, Value::make_string(msg));
}

void jit_check_type(VM *vm, uint32_t type_idx, uint64_t ctx_pc) {
    const uint8_t ctx_byte = static_cast<uint8_t>(ctx_pc >> 32);
    const size_t instr_pc = static_cast<size_t>(ctx_pc & 0xFFFFFFFFu);
    const Value &val = vm->peek(0);
    const std::string &expected = vm->chunk->strings[type_idx];
    bool handled = false;
    bool ok = jit_check_type_simple(vm, val, expected, handled);
    if (!handled) {
        ok = value_matches_runtime_type(vm->runtime.get(), val, expected);
    }
    if (ok) {
        return;
    }
    jit_check_type_report(vm, val, expected, ctx_byte, instr_pc);
}

void jit_check_type_aot(VM *vm, uint32_t type_idx, uint64_t ctx_pc) {
    const uint8_t ctx_byte = static_cast<uint8_t>(ctx_pc >> 32);
    const size_t instr_pc = static_cast<size_t>(ctx_pc & 0xFFFFFFFFu);
    const Value &val = vm->peek(0);
    const std::string &expected = vm->chunk->strings[type_idx];
    bool handled = false;
    const bool ok = jit_check_type_simple(vm, val, expected, handled);
    if (!handled || ok) {
        return;
    }
    jit_check_type_report(vm, val, expected, ctx_byte, instr_pc);
}

void jit_pop(VM *vm) {
    vm->pop();
}

void jit_load_none(VM *vm) {
    vm->push(Value::none());
}

void jit_pow(VM *vm) {
    Value &b = vm->peek(0);
    Value &a = vm->peek(1);
    if (a.is_int() && b.is_int() && b.get_int() >= 0) {
        int64_t result = 1;
        int64_t base = a.get_int();
        int64_t exp = b.get_int();
        bool overflowed = false;
        while (exp > 0) {
            if ((exp & 1) && mul_overflow_i64(result, base, &result)) {
                overflowed = true;
                break;
            }
            exp >>= 1;
            if (exp > 0 && mul_overflow_i64(base, base, &base)) {
                overflowed = true;
                break;
            }
        }
        if (overflowed) {
            a.set_float(std::pow(a.as_number(), b.as_number()));
        } else {
            a.set_int_checked(result);
        }
    } else {
        a.set_float(std::pow(a.as_number(), b.as_number()));
    }
    vm->stack.pop_back();
}

static inline void append_sso_string(std::string &out, const Value &v) {
    uint8_t len = v.sso_len();
    char buf[5];
    for (uint8_t i = 0; i < len; i++) {
        buf[i] = v.sso_char(i);
    }
    out.append(buf, len);
}

// Append `b`'s string form onto the std::string `out`. Shared by the copying
// and in-place concat helpers so both produce byte-identical results.
// Avoids exact-size reserve() so std::string keeps its geometric growth across chains.
static inline void append_concat_rhs(std::string &out, const Value &b) {
    if (b.is_sso()) {
        append_sso_string(out, b);
    } else if (b.is_string()) {
        out.append(b.get_string());
    } else if (b.is_int()) {
        char buf[32];
        auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), b.get_int());
        if (NARI_LIKELY(ec == std::errc())) {
            out.append(buf, static_cast<size_t>(p - buf));
        } else {
            out.append(std::to_string(b.get_int()));
        }
    } else if (b.is_bool()) {
        out.append(b.get_bool() ? "true" : "false");
    } else if (b.is_none()) {
        out.append("<null>", 6);
    } else if (b.is_float()) {
        char buf[64];
        auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), b.get_float());
        if (NARI_LIKELY(ec == std::errc())) {
            out.append(buf, static_cast<size_t>(p - buf));
        } else {
            out.append(std::to_string(b.get_float()));
        }
    } else {
        out.append(b.to_string());
    }
}

void jit_str_concat(VM *vm) {
    Value &b = vm->peek(0);
    Value &a = vm->peek(1);
    if (NARI_LIKELY(a.is_string() && b.is_int())) {
        const std::string &lhs = a.get_string();
        const int64_t iv = b.get_int();
        if (NARI_LIKELY(lhs.size() >= 1 && lhs.size() <= 4 && iv >= 0 && iv < 64)) {
            struct ShortConcatEntry {
                uint64_t key = 0;
                uint64_t val = 0;
            };
            static ShortConcatEntry cache[256];
            uint32_t prefix = 0;
            std::memcpy(&prefix, lhs.data(), lhs.size());
            const uint64_t ckey = (static_cast<uint64_t>(prefix) << 16) | (static_cast<uint64_t>(lhs.size()) << 8) | static_cast<uint64_t>(iv);
            const size_t slot = ((ckey * 0x9E3779B97F4A7C15ULL) >> 56) & 255;
            ShortConcatEntry &e = cache[slot];
            if (NARI_LIKELY(e.val != 0 && e.key == ckey)) {
                a = Value::from_raw(e.val);
                vm->stack.pop_back();
                return;
            }
            if (e.val == 0) {
                char buf[16];
                std::memcpy(buf, lhs.data(), lhs.size());
                auto res = std::to_chars(buf + lhs.size(), buf + sizeof(buf), iv);
                auto *sobj = new StringObj(buf, static_cast<size_t>(res.ptr - buf));
                e.key = ckey;
                e.val = Value::NB_HEAP_TAG | reinterpret_cast<uint64_t>(sobj);
                a = Value::from_raw(e.val);
                vm->stack.pop_back();
                return;
            }
        }
        if (NARI_LIKELY(lhs.size() <= 40)) {
            char buf[64];
            std::memcpy(buf, lhs.data(), lhs.size());
            auto res = std::to_chars(buf + lhs.size(), buf + sizeof(buf), iv);
            a = Value::make_string_sv(buf, static_cast<size_t>(res.ptr - buf));
            vm->stack.pop_back();
            vm->jit_safepoint();
            return;
        }
    }
    std::string out;
    if (NARI_LIKELY(a.is_string() && b.is_string())) {
        const std::string &lhs = a.get_string();
        const std::string &rhs = b.get_string();
        out.reserve(lhs.size() + rhs.size());
        out.append(lhs);
        out.append(rhs);
    } else {
        out = a.to_string();
        append_concat_rhs(out, b);
    }
    a = Value::make_string(std::move(out));
    vm->stack.pop_back();
    vm->jit_safepoint(); // concat result is on the stack (rooted) before any collect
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
                auto [p, ec] = std::to_chars(dst, out_end, iv);
                if (NARI_LIKELY(ec == std::errc())) {
                    dst = p;
                } else {
                    return -1;
                }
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

void jit_str_concat_n(VM *vm, uint32_t count) {
    const size_t base = vm->stack.size() - count;
    const Value *vals = vm->stack.data() + base;


    // stack buffer fast path, formats ints and copies strings directly into `out_buf` in one pass
    char out_buf[512];
    char *dst = out_buf;
    char *const out_end = out_buf + sizeof(out_buf);
    uint32_t i = 0;
    for (; i < count; ++i) {
        const Value &v = vals[i];
        if (v.is_string() && !v.is_sso()) {
            const auto *so = static_cast<const StringObj *>(v.heap_ptr());
            const size_t n = so->cached_len;
            if (NARI_UNLIKELY(static_cast<size_t>(out_end - dst) < n)) {
                break;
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
                auto [p, ec] = std::to_chars(dst, out_end, iv);
                if (NARI_LIKELY(ec == std::errc())) {
                    dst = p;
                } else {
                    break;
                }
            } else {
                break;
            }
        } else if (v.is_bool()) {
            const char *s = v.get_bool() ? "true" : "false";
            const size_t n = v.get_bool() ? 4 : 5;
            if (NARI_UNLIKELY(static_cast<size_t>(out_end - dst) < n)) {
                break;
            }
            std::memcpy(dst, s, n);
            dst += n;
        } else if (v.is_none()) {
            if (NARI_UNLIKELY(out_end - dst < 6)) {
                break;
            }
            std::memcpy(dst, "<null>", 6);
            dst += 6;
        } else {
            break;
        }
    }

    auto &gc = GarbageCollector::instance();
    StringObj *sobj = gc.pop_recycled_string();
    if (NARI_LIKELY(i == count)) {
        const size_t total_len = static_cast<size_t>(dst - out_buf);
        if (NARI_LIKELY(sobj != nullptr)) {
            sobj->s.assign(out_buf, total_len);
            sobj->cached_data = sobj->s.data();
            sobj->cached_len = total_len;
        } else {
            sobj = new StringObj(out_buf, total_len);
        }
    } else {
        std::string out(out_buf, static_cast<size_t>(dst - out_buf));
        for (; i < count; ++i) {
            append_concat_rhs(out, vals[i]);
        }
        if (sobj != nullptr) {
            sobj->s = std::move(out);
            sobj->cached_data = sobj->s.data();
            sobj->cached_len = sobj->s.size();
        } else {
            sobj = new StringObj(std::move(out));
        }
    }
    gc.track_sized(sobj, static_cast<uint32_t>(sizeof(StringObj)));
    vm->stack[base] = Value::from_raw(Value::NB_HEAP_TAG | reinterpret_cast<uint64_t>(sobj));
    vm->stack.storage_end = vm->stack.storage_begin + base + 1;
    vm->jit_safepoint();
}

void jit_str_concat_chain_head(VM *vm) {
    Value &b = vm->peek(0);
    Value &a = vm->peek(1);
    std::string out;
    // Pre-reserve so downstream jit_str_concat_inplace links avoid intermediate reallocs.
    if (NARI_LIKELY(a.is_string())) {
        const std::string &lhs = a.get_string();
        out.reserve(std::max<size_t>(lhs.size() + 64, 96));
        out.append(lhs);
    } else {
        out.reserve(96);
        append_concat_rhs(out, a);
    }
    append_concat_rhs(out, b);
    a = Value::make_string(std::move(out));
    vm->stack.pop_back();
    vm->jit_safepoint();
}

// Append in place when mark_inplace_concat() proved `a` is a unique mutable string.
// Falls back to copying otherwise.
void jit_str_concat_inplace(VM *vm) {
    Value &b = vm->peek(0);
    Value &a = vm->peek(1);
    if (NARI_LIKELY(a.is_mutable_heap_string())) {
        auto *string_obj = static_cast<StringObj *>(a.heap_ptr());
        string_obj->invalidate_field_cache();
        append_concat_rhs(string_obj->s, b);
        string_obj->cached_data = string_obj->s.data();
        string_obj->cached_len = string_obj->s.size();
        // `a` keeps its existing StringObj, which is already rooted on the stack
        vm->stack.pop_back();
        return;
    }
    // Fallback: identical to jit_str_concat.
    std::string out = a.to_string();
    append_concat_rhs(out, b);
    a = Value::make_string(std::move(out));
    vm->stack.pop_back();
    vm->jit_safepoint();
}

void jit_str_append_slot(VM *vm, uint32_t idx) {
    Value rhs = vm->pop();
    auto &frame = vm->current_frame();
    Value *slot_ptr = &vm->stack[frame.slot_base + idx];
    Value *cell = frame.find_open_upvalue(idx);
    if (cell) {
        slot_ptr = cell;
    }
    Value &slot = *slot_ptr;
    if (slot.is_mutable_heap_string()) {
        auto *so = static_cast<StringObj *>(slot.heap_ptr());
        so->invalidate_field_cache();
        std::string &dst = so->s;
        if (rhs.is_sso()) {
            append_sso_string(dst, rhs);
        } else if (rhs.is_string()) {
            dst += ((const Value &)rhs).get_string();
        } else {
            slot = Value::make_string(slot.to_string() + rhs.to_string());
            so = nullptr;
        }
        if (so != nullptr) {
            so->cached_data = dst.data();
            so->cached_len = dst.size();
        }
    } else {
        slot = Value::make_string(slot.to_string() + rhs.to_string());
    }
    if (cell) {
        vm->stack[frame.slot_base + idx] = *cell;
    }
    Value result = slot;
    vm->push(std::move(result));
}

void jit_format_value(VM *vm, uint32_t spec_idx) {
    if (jit_format_value_body(vm, spec_idx)) {
        jit_abort_on_runtime_error(vm);
    }
    vm->jit_safepoint();
}

static inline int64_t jit_value_as_int(const Value &v) noexcept {
    return v.is_int() ? v.get_int() : safe_double_to_i64(v.as_number());
}

#define DEFINE_BIT_BINOP(name, op, rhs_expr)                                                                                                                   \
    void name(VM *vm) {                                                                                                                                        \
        int64_t val = jit_value_as_int(vm->peek(0));                                                                                                           \
        vm->stack.pop_back();                                                                                                                                  \
        vm->peek(0).set_int(jit_value_as_int(vm->peek(0)) op(rhs_expr));                                                                                       \
    }

DEFINE_BIT_BINOP(jit_bit_and, &, val)
DEFINE_BIT_BINOP(jit_bit_or, |, val)
DEFINE_BIT_BINOP(jit_bit_xor, ^, val)

void jit_bit_not(VM *vm) {
    vm->peek(0).set_int(~jit_value_as_int(vm->peek(0)));
}

// mask the shift count to [0, 63]
DEFINE_BIT_BINOP(jit_lshift, <<, val & 63)
DEFINE_BIT_BINOP(jit_rshift, >>, val & 63)
#undef DEFINE_BIT_BINOP

void jit_not(VM *vm) {
    bool r = !is_truthy(vm->peek(0));
    vm->peek(0).set_bool(r);
}

static NARI_ALWAYS_INLINE uint32_t jit_string_field_id(StringObj *s) {
    if (NARI_UNLIKELY(s->field_id == UINT32_MAX)) {
        s->field_id = intern_field(s->s);
    }
    return s->field_id;
}

static NARI_ALWAYS_INLINE uint32_t jit_lookup_obj_string_slot(const ObjectObj *o, StringObj *sk) {
    if (NARI_LIKELY(sk->cached_shape == o->shape)) {
        return sk->cached_slot;
    }
    const uint32_t slot = o->shape->slot_of(jit_string_field_id(sk));
    if (slot != ObjectShape::NoSlot) {
        sk->cached_shape = o->shape;
        sk->cached_slot = slot;
    }
    return slot;
}

static NARI_ALWAYS_INLINE void jit_coerce_float_key_to_int(Value &key) {
    if (NARI_UNLIKELY(key.is_float())) {
        double f = key.get_float();
        if (f == std::floor(f) && !std::isinf(f) && !std::isnan(f)) {
            key = Value::make_int(static_cast<int64_t>(f));
        }
    }
}

static NARI_ALWAYS_INLINE bool jit_strict_strings_equal(StringObj *a, StringObj *b) {
    if (NARI_LIKELY(a->immutable && b->immutable)) {
        return jit_string_field_id(a) == jit_string_field_id(b);
    }
    return a->s == b->s;
}

static NARI_ALWAYS_INLINE bool jit_values_equal(const Value &a, const Value &b) {
    const uint16_t a_tag = a.tag_word();
    const uint16_t b_tag = b.tag_word();

    if (a._raw == b._raw && a_tag != Value::TAG_INT && a_tag != Value::TAG_HEAP && a_tag != Value::TAG_BOOL && a_tag != Value::TAG_NONE) {
        const double x = a.as_number();
        return !std::isnan(x);
    }
    if (a._raw == b._raw) {
        return true;
    }
    if (NARI_LIKELY(a_tag == Value::TAG_HEAP)) {
        if (NARI_UNLIKELY(b_tag != Value::TAG_HEAP)) {
            return false;
        }
        HeapHeader *a_heap = reinterpret_cast<HeapHeader *>(a._raw & Value::PTR_MASK);
        HeapHeader *b_heap = reinterpret_cast<HeapHeader *>(b._raw & Value::PTR_MASK);
        if (a_heap->type_tag == ValueTag::Bytes || b_heap->type_tag == ValueTag::Bytes) {
            return Value::values_equal(a, b);
        }
        if (a_heap->type_tag == ValueTag::Object || b_heap->type_tag == ValueTag::Object) {
            return Value::values_equal(a, b);
        }
        if (NARI_LIKELY(a_heap->type_tag == ValueTag::String)) {
            if (NARI_UNLIKELY(b_heap->type_tag != ValueTag::String)) {
                return false;
            }
            return jit_strict_strings_equal(static_cast<StringObj *>(a_heap), static_cast<StringObj *>(b_heap));
        }
        return false;
    }
    if (a_tag == Value::TAG_INT && b_tag == Value::TAG_INT) {
        return false;
    }
    if (a.is_numeric() && b.is_numeric()) {
        const double x = a.as_number();
        const double y = b.as_number();
        if (std::isnan(x) || std::isnan(y)) {
            return false;
        }
        if (std::isinf(x) || std::isinf(y)) {
            return x == y;
        }
        return std::fabs(x - y) < 1e-12;
    }
    return false;
}

static NARI_ALWAYS_INLINE bool jit_values_strict_equal(const Value &a, const Value &b) {
    const uint16_t a_tag = a.tag_word();

    if (a._raw == b._raw) {
        return a_tag == Value::TAG_HEAP || a_tag == Value::TAG_INT || a_tag == Value::TAG_BOOL || a_tag == Value::TAG_NONE || !std::isnan(a.as_number());
    }

    const uint16_t b_tag = b.tag_word();

    if (a_tag != b_tag && (a_tag == Value::TAG_HEAP || a_tag == Value::TAG_BOOL || a_tag == Value::TAG_NONE || b_tag == Value::TAG_HEAP ||
                           b_tag == Value::TAG_BOOL || b_tag == Value::TAG_NONE)) {
        return false;
    }

    if (a_tag == Value::TAG_HEAP && b_tag == Value::TAG_HEAP) {
        HeapHeader *a_heap = reinterpret_cast<HeapHeader *>(a._raw & Value::PTR_MASK);
        HeapHeader *b_heap = reinterpret_cast<HeapHeader *>(b._raw & Value::PTR_MASK);
        if (a_heap->type_tag == ValueTag::Bytes || b_heap->type_tag == ValueTag::Bytes) {
            return Value::values_strict_equal(a, b);
        }
        if (a_heap->type_tag != ValueTag::String || b_heap->type_tag != ValueTag::String) {
            return false;
        }
        return jit_strict_strings_equal(static_cast<StringObj *>(a_heap), static_cast<StringObj *>(b_heap));
    }
    if (a_tag == Value::TAG_INT && b_tag == Value::TAG_INT) {
        return a._raw == b._raw;
    }
    if (a.is_numeric() && b.is_numeric()) {
        return a.as_number() == b.as_number();
    }
    return a_tag == b_tag && a._raw == b._raw;
}

#define DEFINE_CMP_HELPER(name, expr)                                                                                                                          \
    void name(VM *vm) {                                                                                                                                        \
        Value &b = vm->peek(0);                                                                                                                                \
        Value &a = vm->peek(1);                                                                                                                                \
        bool r = (expr);                                                                                                                                       \
        vm->stack.pop_back();                                                                                                                                  \
        a.set_bool(r);                                                                                                                                         \
    }

DEFINE_CMP_HELPER(jit_eq, jit_values_equal(a, b))
DEFINE_CMP_HELPER(jit_ne, !jit_values_equal(a, b))
DEFINE_CMP_HELPER(jit_strict_eq, jit_values_strict_equal(a, b))
DEFINE_CMP_HELPER(jit_strict_ne, !jit_values_strict_equal(a, b))
DEFINE_CMP_HELPER(jit_lt, Value::values_lt(a, b))
DEFINE_CMP_HELPER(jit_le, Value::values_le(a, b))
DEFINE_CMP_HELPER(jit_gt, Value::values_gt(a, b))
DEFINE_CMP_HELPER(jit_ge, Value::values_ge(a, b))
#undef DEFINE_CMP_HELPER

// returns 1 if top of stack is truthy, then pops
int64_t jit_check_truthy(VM *vm) {
    int64_t result = is_truthy(vm->peek()) ? 1 : 0;
    vm->pop();
    return result;
}

// returns 1 if top of stack is none, then pops
int64_t jit_check_none(VM *vm) {
    int64_t result = vm->peek().is_none() ? 1 : 0;
    vm->pop();
    return result;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline, cold))
#endif
static void
jit_call_depth_overflow(VM *vm) {
    Value err = Value::make_string("Stack Overflow: maximum call-depth exceeded!");
    bool caught = vm->dispatch_throw(err);
    vm->has_error = !caught;
    vm->jit_bail = true;
}

#ifndef NARI_AOT_NO_INTERPRETER
static const bool g_call_census = getenv("NARI_CALL_CENSUS") != nullptr;
static const bool g_dc_census = getenv("NARI_DC_CENSUS") != nullptr;
#endif

static NARI_ALWAYS_INLINE void jit_check_call_depth(VM *vm) {
    // Both pointers are within the allocated frame array. Forming
    // storage_begin + MAX_CALL_DEPTH is undefined while capacity is smaller.
    if (NARI_UNLIKELY(vm->frames.size() >= MAX_CALL_DEPTH)) {
        jit_call_depth_overflow(vm);
    }
}

static inline void jit_deliver_pending_throw(VM *vm) {
    if (NARI_LIKELY(!vm->runtime->has_pending_throw())) {
        return;
    }
    Value err = vm->runtime->take_pending_throw();
    jit_dispatch_script_throw(vm, std::move(err));
}

static NARI_ALWAYS_INLINE void jit_finish_call(VM *vm) {
    jit_abort_on_runtime_error(vm);
    jit_deliver_pending_throw(vm);
    vm->jit_safepoint();
}

static NARI_ALWAYS_INLINE uint32_t jit_method_field_id(VM *vm, uint32_t method_name_idx, const std::string &method_name) {
    uint32_t fid = vm->method_field_ids[method_name_idx];
    if (NARI_UNLIKELY(fid == UINT32_MAX)) {
        fid = intern_field(method_name);
        vm->method_field_ids[method_name_idx] = fid;
    }
    return fid;
}

struct JitStackArgs {
    Value buf[8];
    std::vector<Value> vec;
    const Value *ptr;
    JitStackArgs(const VM *vm, size_t args_base, uint32_t argc) {
        if (NARI_LIKELY(argc <= 8)) {
            for (uint32_t i = 0; i < argc; ++i) {
                buf[i] = vm->stack[args_base + i];
            }
            ptr = buf;
        } else {
            vec.assign(vm->stack.begin() + args_base, vm->stack.end());
            ptr = vec.data();
        }
    }
};

static NARI_ALWAYS_INLINE bool jit_lookup_class_prop_ic(VM *vm, const ClassLayout *layout, uint32_t name_idx, uint32_t &out_slot, uint8_t &out_priv) {
    if (NARI_UNLIKELY(layout == nullptr || name_idx >= vm->class_prop_ic.size())) {
        return false;
    }
    VM::ClassPropIC &ic = vm->class_prop_ic[name_idx];
    if (NARI_LIKELY(ic.layout0 == layout)) {
        out_slot = ic.slot0;
        out_priv = ic.priv0;
        return out_slot != UINT32_MAX;
    }
    if (ic.layout1 == layout) {
        out_slot = ic.slot1;
        out_priv = ic.priv1;
        return out_slot != UINT32_MAX;
    }
    const std::string &name = vm->chunk->strings[name_idx];
    auto it = layout->index.find(name);
    if (it == layout->index.end()) {
        return false;
    }
    out_slot = static_cast<uint32_t>(it->second);
    out_priv = layout->private_fields.count(name) ? 1 : 0;
    if (ic.layout0 == nullptr) {
        ic.layout0 = layout;
        ic.slot0 = out_slot;
        ic.priv0 = out_priv;
    } else {
        ic.layout1 = layout;
        ic.slot1 = out_slot;
        ic.priv1 = out_priv;
    }
    return true;
}

// Forward declaration (defined below jit_call_value)
void jit_call(VM *vm, uint32_t argc);
static void jit_call_value_impl(VM *vm, uint32_t argc, uint32_t callee_label_idx);

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline, cold))
#endif
static void
jit_call_non_function(VM *vm, uint32_t argc, uint32_t callee_label_idx, size_t slot_base) {
    Value &func_val = vm->stack[slot_base];
    if (func_val.is_delegate()) {
        jit_call(vm, argc);
        return;
    }
    const char *actual_type = func_val.is_none()     ? "null"
                              : func_val.is_string() ? "string"
                              : func_val.is_int()    ? "int"
                              : func_val.is_float()  ? "float"
                              : func_val.is_bool()   ? "bool"
                              : func_val.is_array()  ? "array"
                              : func_val.is_object() ? "object"
                                                     : "other";
    std::string actual_value = func_val.to_string();
    vm->stack.resize(slot_base);
    vm->runtime_panic(
        Value::make_string("called a non-function value '" + vm->chunk->strings[callee_label_idx] + "' (type " + actual_type + ", value " + actual_value + ")")
    );
    vm->jit_bail = true;
}

#ifndef NARI_AOT_NO_INTERPRETER
namespace {
struct CallCensus {
    std::unordered_map<std::string, uint64_t> counts;
    ~CallCensus() {
        if (counts.empty()) {
            return;
        }
        std::vector<std::pair<std::string, uint64_t>> v(counts.begin(), counts.end());
        std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        uint64_t total = 0;
        for (const auto &e : v) {
            total += e.second;
        }
        fprintf(stderr, "\n=== dynamic call census (total %llu) ===\n", static_cast<unsigned long long>(total));
        size_t n = v.size() < 40 ? v.size() : 40;
        for (size_t i = 0; i < n; i++) {
            fprintf(
                stderr, "%10llu  %5.2f%%  %s\n", static_cast<unsigned long long>(v[i].second),
                100.0 * static_cast<double>(v[i].second) / static_cast<double>(total), v[i].first.c_str()
            );
        }
    }
};
} // namespace

static void jit_call_census_record(const FunctionData &fd) {
    static CallCensus census;
    const std::string &nm = fd.name;
    census.counts[nm.empty() ? std::string("<anon>") : nm]++;
}

// direct-call blocker census
// For every dynamic call that reached the generic path, bucket the reason resolve_direct_callee() would have refused it.
namespace {
struct DcCensus {
    uint64_t total = 0, native = 0, no_meta = 0, rest = 0, cap0 = 0, argc_gt4 = 0, arity = 0;
    uint64_t fill[9] = {}; // fill[i] = locals-argc == i, i>=8 lumps the tail into fill[8]
    uint64_t eligible = 0;
    ~DcCensus() {
        if (total == 0) {
            return;
        }
        fprintf(stderr, "\n=== direct-call blocker census (total %llu) ===\n", static_cast<unsigned long long>(total));
        auto p = [&](const char *n, uint64_t v) {
            fprintf(stderr, "%12llu  %5.2f%%  %s\n", static_cast<unsigned long long>(v), 100.0 * static_cast<double>(v) / static_cast<double>(total), n);
        };
        p("native_kind (intrinsic)", native);
        p("no jit_meta / not user fn", no_meta);
        p("rest param", rest);
        p("Capture0 inline kind", cap0);
        p("argc > 4", argc_gt4);
        p("arity mismatch", arity);
        p("eligible today (fill<=8)", eligible);
        for (int i = 0; i < 9; i++) {
            char buf[64];
            snprintf(buf, sizeof buf, i == 8 ? "  locals-argc >= 8" : "  locals-argc == %d", i);
            p(buf, fill[i]);
        }
    }
};
} // namespace

static void jit_dc_census_record(const FunctionData &fd, uint32_t argc) {
    static DcCensus c;
    c.total++;
    if (fd.jit_func_idx < 0 || fd.jit_meta == nullptr) {
        c.no_meta++;
        return;
    }
    if (fd.jit_rest_param_index >= 0) {
        c.rest++;
        return;
    }
    if (fd.jit_inline_kind == JitInlineKind::Capture0) {
        c.cap0++;
        return;
    }
    if (argc > 4) {
        c.argc_gt4++;
        return;
    }
    if (static_cast<uint32_t>(fd.jit_param_count) != argc || fd.jit_locals_count < argc) {
        c.arity++;
        return;
    }
    const uint32_t fillcount = fd.jit_locals_count - argc;
    c.fill[fillcount < 8 ? fillcount : 8]++;
    if (fillcount <= 8) {
        c.eligible++;
    }
}
#endif // !NARI_AOT_NO_INTERPRETER

// fast-dispatch call when caller loaded the function from a variable (not a statically-resolved global)
// Diagnostic only (NARI_CALL_CENSUS=1): which callees dominate dynamic dispatch.
// Reports callee execution counts for JIT intrinsic decisions.
#ifndef NARI_AOT_NO_INTERPRETER
static void jit_call_census_record(const FunctionData &fd);
#endif

static void jit_call_value_impl(VM *vm, uint32_t argc, uint32_t callee_label_idx) {
    jit_check_call_depth(vm);
    const size_t args_base = vm->stack.size() - argc;
    const size_t slot_base = args_base - 1; // func_val slot

    Value &func_val = vm->stack[slot_base];
    if (!func_val.is_function()) {
        // Calling a class name string constructs an instance (matches OP_CALL).
        if (func_val.is_string()) {
            std::string class_name = func_val.get_string();
            if (Parser::get_registered_class(class_name)) {
                std::vector<Value> args(vm->stack.begin() + args_base, vm->stack.end());
                vm->stack.resize(slot_base);
                Value result = vm->instantiate_class(class_name, std::move(args));
                vm->push(std::move(result));
                jit_abort_on_runtime_error(vm);
                jit_deliver_pending_throw(vm);
                return;
            }
        }
        jit_call_non_function(vm, argc, callee_label_idx, slot_base);
        return;
    }
    FunctionData &fd = func_val.get_function();
    const int32_t fidx = fd.jit_func_idx;

    if (fd.variant_method_fn) {
        Value *argv = argc > 0 ? &vm->stack[args_base] : nullptr;
        Value result = fd.variant_method_fn(vm, fd.variant_method_id, Value::none(), argv, argc);
        vm->stack[slot_base] = std::move(result);
        vm->stack.storage_end = vm->stack.storage_begin + slot_base + 1;
        jit_abort_on_runtime_error(vm);
        jit_deliver_pending_throw(vm);
        return;
    }

#ifndef NARI_AOT_NO_INTERPRETER
    if (NARI_UNLIKELY(g_call_census)) {
        jit_call_census_record(fd);
    }
    if (NARI_UNLIKELY(g_dc_census)) {
        jit_dc_census_record(fd, argc);
    }
#endif

    if (fd.jit_inline_kind == JitInlineKind::Capture0 && fd.jit_capture0_raw) {
        Value result = *fd.jit_capture0_raw;
        vm->stack[slot_base] = std::move(result);
        vm->stack.resize(slot_base + 1);
        return;
    }

    if (fidx >= 0) {
        FunctionMeta *func = fd.jit_meta ? fd.jit_meta : &vm->chunk->functions[static_cast<uint32_t>(fidx)];
        // Read the three call-shape scalars from FunctionData when it has them,
        // so this path never dereferences FunctionMeta's second cache line
        const bool meta_cached = fd.jit_meta != nullptr;
        // Rest arguments must be packed before entering the callee. The
        // general call path already performs that setup; the in-place fast
        // path below deliberately only handles one argument per local slot.
        const int rest_param_index = meta_cached ? static_cast<int>(fd.jit_rest_param_index) : static_cast<int>(func->rest_param_index);
        if (NARI_UNLIKELY(rest_param_index >= 0)) {
            jit_call(vm, argc);
            return;
        }
        const size_t locals_needed = meta_cached ? fd.jit_locals_count : func->var_names.size();
        const size_t param_count = meta_cached ? static_cast<size_t>(fd.jit_param_count) : static_cast<size_t>(func->param_count);
        Value closure_root = func_val;

        // in-place arg move: shift args down over the func_val slot.
        Value *base = vm->stack.data() + slot_base;
        if (NARI_LIKELY(argc <= 4)) {
            for (uint32_t i = 0; i < argc; i++) {
                base[i] = base[i + 1];
            }
        } else {
            std::memmove(base, base + 1, argc * sizeof(Value));
        }

        const size_t new_size = slot_base + locals_needed;
        if (NARI_LIKELY(new_size <= vm->stack.size())) {
            vm->stack.storage_end = vm->stack.storage_begin + new_size;
            if (NARI_UNLIKELY(argc < locals_needed)) {
                const size_t missing_end = std::min(param_count, locals_needed);
                for (size_t i = argc; i < missing_end; i++) {
                    base[i] = Value::none();
                }
                for (size_t i = missing_end; i < locals_needed; i++) {
                    base[i] = Value::none();
                }
            }
        } else {
            vm->stack.resize(new_size);
            if (argc < locals_needed) {
                const size_t missing_end = std::min(param_count, locals_needed);
                for (size_t i = argc; i < missing_end; i++) {
                    base[i] = Value::none();
                }
            }
        }
        // Push the call frame and retain captures for the frame's lifetime.
        CallFrame &frame = vm->push_jit_frame(func, slot_base, closure_root);

        auto compiled = func->jit_entry;
        if (NARI_UNLIKELY(!compiled)) {
            if (auto *jsession = vm->jit()) {
                auto *prev_captures = vm->jit_captures_raw;
                vm->jit_captures_raw = fd.jit_captures_raw;
                vm->note_jit_callee(static_cast<uint32_t>(fidx)); // count + compile hot callees reached only via JIT
                vm->jit_captures_raw = prev_captures;
                compiled = jsession->method_entry(static_cast<uint32_t>(fidx));
            }
        }
        if (compiled) {
            func->jit_entry = compiled;
        }
        if (NARI_LIKELY(compiled != nullptr)) {
            if (NARI_LIKELY(fd.jit_captures_raw == nullptr && vm->jit_captures_raw == nullptr)) {
                vm->jit_call_depth++;
                compiled(vm);
                vm->jit_call_depth--;
                return;
            }
            auto *prev_captures = vm->jit_captures_raw;
            Value *prev_capture0 = vm->jit_capture0_raw;
            Value *prev_capture1 = vm->jit_capture1_raw;
            Value *prev_capture2 = vm->jit_capture2_raw;
            vm->jit_captures_raw = fd.jit_captures_raw;
            vm->jit_capture0_raw = fd.jit_capture0_raw;
            vm->jit_capture1_raw = fd.jit_capture1_raw;
            vm->jit_capture2_raw = fd.jit_capture2_raw;
            vm->jit_call_depth++;
            compiled(vm);
            vm->jit_call_depth--;
            vm->jit_captures_raw = prev_captures;
            vm->jit_capture0_raw = prev_capture0;
            vm->jit_capture1_raw = prev_capture1;
            vm->jit_capture2_raw = prev_capture2;
            return;
        }

        // Interpreter capture opcodes read ownership from the frame. Compiled
        // calls borrow through jit_captures_raw and keep the closure rooted.
        frame.captures = fd.captures;
        // run interpreter loop.
        const size_t target_depth = vm->frames.size() - 1;
        vm->jit_call_depth++;
        while (vm->frames.size() > target_depth) {
            if (!vm->execute_instruction()) {
                break;
            }
        }
        vm->jit_call_depth--;
        jit_abort_on_runtime_error(vm);
        return;
    }

    if (fd.jit_builtin_id) {
        const ScriptRuntime::BuiltinFn fn = ScriptRuntime::jit_builtin_table()[fd.jit_builtin_id];
        Value *argv = argc > 0 ? &vm->stack[args_base] : nullptr;
        vm->stack[slot_base] = vm->call_builtin_member(fn, argv, argc);
        vm->stack.resize(slot_base + 1);
        jit_abort_on_runtime_error(vm);
        jit_deliver_pending_throw(vm);
        return;
    }

    // unknown func_idx (extension builtin, AST lambda, or runtime function).
    // fall back to full jit_call.
    jit_call(vm, argc);
}

void jit_call_value(VM *vm, uint32_t argc, uint32_t callee_label_idx) {
    jit_call_value_impl(vm, argc, callee_label_idx);
    vm->jit_safepoint();
}

void jit_call_typeof(VM *vm) {
    const size_t func_slot = vm->stack.size() - 2;
    Value result = vm->runtime->typeof_value(vm->stack[func_slot + 1]);
    vm->stack[func_slot] = std::move(result);
    vm->stack.resize(func_slot + 1);
    vm->jit_safepoint();
}

static __attribute__((noinline, cold)) bool jit_invoke_delegate_trap_slow(VM *vm, DelegateData *d, int trap_id, const Value *args, size_t argc, Value &out_res) {
    const ObjectObj *h = d->handler.get_obj_ptr();
    const int32_t slot = d->trap_slots[trap_id];
    const Value &trap = h->fields[static_cast<size_t>(slot)];
    if (NARI_UNLIKELY(!trap.is_function())) {
        return false;
    }
    const auto &fn = trap.get_function();
    if (NARI_UNLIKELY(fn.jit_func_idx < 0 || (fn.captures && !fn.captures->empty()))) {
        return false;
    }
    FunctionMeta *fast_func = &vm->chunk->functions[static_cast<uint32_t>(fn.jit_func_idx)];
    if (NARI_LIKELY(fast_func->aot_fast_entry != nullptr && argc <= 3 && fast_func->rest_param_index < 0 && !vm->gdb_nari_active &&
                    vm->jit_call_depth < 512)) {
        d->trap_fn_raw[trap_id] = trap.raw_bits();
        d->trap_fast_entry[trap_id] = reinterpret_cast<void *>(fast_func->aot_fast_entry);
        if (trap_id == 3) {
            d->trap_call_no_escape = fast_func->param1_no_escape;
        }
        const uint64_t defv = Value::none().raw_bits();
        const uint64_t a0 = argc > 0 ? args[0].raw_bits() : defv;
        const uint64_t a1 = argc > 1 ? args[1].raw_bits() : defv;
        const uint64_t a2 = argc > 2 ? args[2].raw_bits() : defv;
        vm->jit_call_depth++;
        const uint64_t rbits = fast_func->aot_fast_entry(vm, a0, a1, a2);
        vm->jit_call_depth--;
        if (NARI_UNLIKELY(vm->jit_bail)) {
            return false;
        }
        out_res = Value::from_raw(rbits);
        return true;
    }
    auto fast_compiled = fast_func->jit_entry;
    if (NARI_UNLIKELY(fast_compiled == nullptr || fast_func->rest_param_index >= 0 || vm->gdb_nari_active)) {
        return false;
    }
    CallFrame *saved_frame_end = vm->frames.storage_end;
    Value *saved_stack_end = vm->stack.storage_end;
    const size_t locals_needed = fast_func->var_names.size();
    if (NARI_UNLIKELY(saved_frame_end >= vm->frames.storage_begin + MAX_CALL_DEPTH || saved_stack_end + locals_needed > vm->stack.storage_capacity)) {
        return false;
    }
    Value *dst = saved_stack_end;
    const size_t param_count = fast_func->param_count;
    const size_t arg_fill = argc < locals_needed ? argc : locals_needed;
    for (size_t i = 0; i < arg_fill; i++) {
        dst[i] = args[i];
    }
    if (arg_fill < locals_needed) {
        for (size_t i = arg_fill; i < locals_needed; i++) {
            dst[i] = Value::none();
        }
    }
    vm->stack.storage_end = dst + locals_needed;
    vm->push_jit_frame(fast_func, static_cast<size_t>(saved_stack_end - vm->stack.storage_begin), Value::none());
    auto *prev_captures = vm->jit_captures_raw;
    vm->jit_captures_raw = nullptr;
    vm->jit_call_depth++;
    fast_compiled(vm);
    vm->jit_call_depth--;
    vm->jit_captures_raw = prev_captures;
    if (NARI_UNLIKELY(vm->frames.storage_end > saved_frame_end)) {
        while (vm->frames.storage_end > saved_frame_end) {
            if (!vm->execute_instruction()) {
                break;
            }
        }
    }
    out_res = (vm->stack.storage_end > saved_stack_end) ? *--vm->stack.storage_end : Value::none();
    if (NARI_UNLIKELY(vm->has_error || Runtime::g_runtime_error_occurred.load(std::memory_order_relaxed))) {
        jit_abort_on_runtime_error(vm);
    }
    return true;
}

static NARI_ALWAYS_INLINE bool jit_invoke_delegate_trap_fast_raw(
    VM *vm, DelegateData *d, int trap_id, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t &out_bits
) {
    if (NARI_UNLIKELY(!d || !d->handler.is_object())) {
        return false;
    }
    const ObjectObj *h = d->handler.get_obj_ptr();
    if (NARI_UNLIKELY(h->dict_mode || h->lazy_field_mask != 0 || d->trap_shape != h->shape)) {
        return false;
    }
    const int32_t slot = d->trap_slots[trap_id];
    if (NARI_UNLIKELY(slot < 0)) {
        return false;
    }
    const Value &trap = h->fields[static_cast<size_t>(slot)];
    if (NARI_LIKELY(trap.raw_bits() == d->trap_fn_raw[trap_id] && d->trap_fast_entry[trap_id] != nullptr &&
                    !vm->gdb_nari_active && vm->jit_call_depth < 512)) {
        vm->jit_call_depth++;
        const uint64_t rbits = reinterpret_cast<AotFastFn>(d->trap_fast_entry[trap_id])(vm, a0, a1, a2);
        vm->jit_call_depth--;
        if (NARI_UNLIKELY(vm->jit_bail)) {
            return false;
        }
        out_bits = rbits;
        return true;
    }
    return false;
}

static NARI_ALWAYS_INLINE bool jit_invoke_delegate_trap_fast(VM *vm, DelegateData *d, int trap_id, const Value *args, size_t argc, Value &out_res) {
    if (NARI_LIKELY(argc <= 3)) {
        const uint64_t defv = Value::none().raw_bits();
        const uint64_t a0 = argc > 0 ? args[0].raw_bits() : defv;
        const uint64_t a1 = argc > 1 ? args[1].raw_bits() : defv;
        const uint64_t a2 = argc > 2 ? args[2].raw_bits() : defv;
        uint64_t rbits = 0;
        if (NARI_LIKELY(jit_invoke_delegate_trap_fast_raw(vm, d, trap_id, a0, a1, a2, rbits))) {
            out_res = Value::from_raw(rbits);
            return true;
        }
    }
    return jit_invoke_delegate_trap_slow(vm, d, trap_id, args, argc, out_res);
}

// handles the full OP_CALL: pop args, pop func, dispatch, run callee to completion
static void jit_call_impl(VM *vm, uint32_t argc, const Value *receiver = nullptr) {
    jit_check_call_depth(vm);
    // read args directly from the VM stack top, no heap alloc
    size_t stack_top = vm->stack.size();
    size_t args_base = stack_top - argc;   // index of arg0 in vm->stack
    Value func = vm->stack[args_base - 1]; // func_val sits just below the args

    if (!func.is_function()) {
        // Calling a class name string constructs an instance
        if (func.is_string()) {
            std::string class_name = func.get_string();
            if (Parser::get_registered_class(class_name)) {
                std::vector<Value> args(vm->stack.begin() + args_base, vm->stack.end());
                vm->stack.resize(args_base - 1);
                Value result = vm->instantiate_class(class_name, std::move(args));
                vm->push(std::move(result));
                jit_abort_on_runtime_error(vm);
                jit_deliver_pending_throw(vm);
                return;
            }
        }
        // Delegate call trap: d(args) -> handler.call(target, [args]).
        // After the is_function() fast path so ordinary calls are untouched
        if (func.is_delegate()) {
            DelegateData *d = func.get_delegate();
            Value result;
            Value arr = Value::make_array(vm->stack.data() + args_base, argc);
            Value trap_args[2] = {d->target, arr};
            if (!jit_invoke_delegate_trap_fast(vm, d, 3, trap_args, 2, result)) {
                result = jit_runtime_call(vm, [&] { return vm->runtime->delegate_call(func, vm->stack.data() + args_base, argc); });
            }
            vm->stack[args_base - 1] = std::move(result);
            vm->stack.storage_end = vm->stack.storage_begin + args_base;
            return;
        }
        vm->stack.resize(args_base - 1); // pop args + func
        vm->runtime_panic(Value::make_string("attempt to call non-function value: " + func.to_string()));
        vm->jit_bail = true;
        return;
    }

    auto &fdata = func.get_function();
    const std::string &fname = fdata.name;

    // Enum variant ctor: build a variant value directly (no call overhead).
    if (fdata.variant_id) {
        Value *argv = (argc > 0) ? &vm->stack[args_base] : nullptr;
        Value result = vm->runtime->make_variant_value(fdata.variant_id, argv, argc);
        vm->stack.resize(args_base - 1); // pop args + func
        vm->push(result);
        return;
    }

    if (fdata.variant_method_fn) {
        Value recv = receiver ? *receiver : Value::none();
        Value *argv = argc > 0 ? &vm->stack[args_base] : nullptr;
        Value result = fdata.variant_method_fn(vm, fdata.variant_method_id, recv, argv, argc);
        vm->stack.resize(args_base - 1);
        vm->push(std::move(result));
        jit_abort_on_runtime_error(vm);
        jit_deliver_pending_throw(vm);
        return;
    }

    // fast path: builtin's member-fn pointer is pre-resolved on FunctionData, skips a name-hash lookup
    if (fdata.jit_builtin_id) {
        const ScriptRuntime::BuiltinFn fn = ScriptRuntime::jit_builtin_table()[fdata.jit_builtin_id];
        Value *argv = (argc > 0) ? &vm->stack[args_base] : nullptr;
        Value result = vm->call_builtin_member(fn, argv, argc);
        vm->stack.resize(args_base - 1); // pop args + func
        vm->push(result);
        jit_abort_on_runtime_error(vm);
        jit_deliver_pending_throw(vm);
        return;
    }

    // user function call cache: `jit_func_idx` is pre-resolved on the FunctionData
    // at registration (VM::run, top-level fns) and at OP_CLOSURE creation
    // so that a repeat call to a user bytecode function can skip builtins.find(fname) and func_indices.find(fname).
    int32_t user_idx = fdata.jit_func_idx;
    if (user_idx < 0) {
        // extension builtins (registered via ScriptRuntime::register_extension)
        // aren't in the member-fn table, so they have no cached pointer.
        auto bit = vm->builtins.find(fname);
        if (bit != vm->builtins.end()) {
            Value *argv = (argc > 0) ? &vm->stack[args_base] : nullptr;
            Value result = vm->call_builtin(fname, argv, argc);
            vm->stack.resize(args_base - 1); // pop args + func
            vm->push(result);
            jit_abort_on_runtime_error(vm);
            jit_deliver_pending_throw(vm);
            return;
        }

        auto fit = vm->func_indices.find(fname);
        if (fit == vm->func_indices.end()) {
            user_idx = -1; // not a user bytecode function; fall to func_ptr path
        } else {
            user_idx = static_cast<int32_t>(fit->second);
            // Populate the IC for future calls (jit_func_idx is a mutable cache field).
            fdata.jit_func_idx = user_idx;
        }
    }

    if (user_idx >= 0) {
        size_t saved_frame_depth = vm->frames.size();
        const auto &captures = func.get_function().captures;

        if (captures && !captures->empty()) {
            std::vector<Value> args(vm->stack.begin() + args_base, vm->stack.end());
            vm->stack.resize(args_base - 1);
            vm->call_user_function(static_cast<uint32_t>(user_idx), args, nullptr, captures, receiver);
        } else {
            vm->call_user_function_stack(static_cast<uint32_t>(user_idx), args_base, argc, {}, receiver);
        }

        // run the callee to completion (interpreter loop)
        vm->jit_call_depth++;
        while (vm->frames.size() > saved_frame_depth) {
            if (!vm->execute_instruction()) {
                break;
            }
        }
        vm->jit_call_depth--;
        jit_abort_on_runtime_error(vm);
        return;
    }

    // Not a chunk function: dispatch the Value through the runtime (FFI/native callbacks).
    std::vector<Value> args(vm->stack.begin() + args_base, vm->stack.end());
    vm->stack.resize(args_base - 1);

    Value func_val_copy = func;
    Value result = jit_runtime_call(vm, [&] { return vm->runtime->call_function_value(func_val_copy, args, receiver); });
    vm->push(result);
}

// the called global may be an allocating builtin (to_string, etc.)
// that never re-enters the interpreter safe-point, poll here on return.
void jit_call(VM *vm, uint32_t argc) {
    jit_call_impl(vm, argc);
    vm->jit_safepoint();
}

void jit_call_spread(VM *vm, uint32_t callee_label_idx) {
    Value args_array = vm->pop();
    Value callee = vm->pop();
    if (!args_array.is_array()) {
        fprintf(stderr, "OP_CALL_SPREAD: expected args array\n");
        vm->has_error = true;
        jit_abort_on_runtime_error(vm);
        return;
    }

    const auto &args = args_array.get_array();
    vm->push(std::move(callee));
    for (const Value &arg : args) {
        vm->push(arg);
    }
    jit_call_value(vm, static_cast<uint32_t>(args.size()), callee_label_idx);
}

void jit_call_method(VM *vm, uint32_t method_name_idx, uint32_t argc) {
    if (NARI_UNLIKELY(vm->method_ic_state.size() != vm->chunk->strings.size())) {
        vm->ensure_string_ic_caches();
    }
    const std::string &method_name = vm->chunk->strings[method_name_idx];
    const size_t stack_top = vm->stack.size();
    const size_t args_base = stack_top - argc;
    const size_t obj_idx = args_base - 1;
    Value obj = vm->stack[obj_idx];

    // An object's, class instance's, or callable object's own field shadows any builtin member of the same name.
    const Value *method = nullptr;
    if (NARI_LIKELY(obj.is_class_instance())) {
        ClassInstance *inst = obj.get_class_instance();
        const ClassLayout *layout = inst->layout;
        if (NARI_LIKELY(layout != nullptr && method_name_idx < vm->class_method_ic.size())) {
            const VM::ClassMethodIC &ic = vm->class_method_ic[method_name_idx];
            uint32_t func_idx = UINT32_MAX;
            bool is_private = false;
            if (NARI_LIKELY(ic.layout0 == layout)) {
                func_idx = ic.func_idx0;
                is_private = ic.priv0 != 0;
            } else if (ic.layout1 == layout) {
                func_idx = ic.func_idx1;
                is_private = ic.priv1 != 0;
            } else if (inst->get_field(method_name) == nullptr) {
                vm->resolve_class_method_ic(inst, method_name_idx, func_idx, is_private);
            }
            if (NARI_LIKELY(func_idx != UINT32_MAX && (!is_private || vm->current_class_name == inst->class_name))) {
                // Copy args to small stack buffer before shrinking VM stack so callee can push cleanly.
                JitStackArgs args(vm, args_base, argc);
                vm->stack.storage_end = vm->stack.storage_begin + obj_idx;
                ClassInstancePtr saved_inst = vm->current_instance;
                std::string saved_cls = vm->current_class_name;
                vm->current_instance = inst;
                if (vm->current_class_name != inst->class_name) {
                    vm->current_class_name = inst->class_name;
                }
                Value result = vm->call_class_function_sync(func_idx, args.ptr, argc, &obj);
                vm->refresh_class_method_ic_jit(method_name_idx, layout);
                vm->current_instance = saved_inst;
                if (vm->current_class_name != saved_cls) {
                    vm->current_class_name = std::move(saved_cls);
                }
                vm->push(std::move(result));
                jit_finish_call(vm);
                return;
            }
        }
        // Fallback: own field shadowing or slow class method resolution.
        method = inst->get_field(method_name);
        if (!method) {
            std::vector<Value> args(vm->stack.begin() + args_base, vm->stack.end());
            vm->stack.resize(obj_idx);
            vm->push(vm->call_class_method(inst, method_name, std::move(args)));
            jit_finish_call(vm);
            return;
        }
    } else if (obj.is_string() && !Parser::get_all_registered_classes().empty()) {
        // Static class method call, ClassName.method(args)
        std::string class_name = obj.get_string();
        const nari::ClassDecl *class_decl = Parser::get_registered_class(class_name);
        if (class_decl) {
            const nari::ClassMethod *found = nullptr;
            for (const auto &m : class_decl->methods) {
                if (m.name == method_name && m.is_static) {
                    found = &m;
                    break;
                }
            }
            if (found) {
                std::vector<Value> args(vm->stack.begin() + args_base, vm->stack.end());
                vm->stack.resize(obj_idx);
                Value result = Value::none();
                auto mit = vm->chunk->method_func_idx.find(found);
                if (mit != vm->chunk->method_func_idx.end()) {
                    ClassInstancePtr saved_inst = vm->current_instance;
                    std::string saved_cls = vm->current_class_name;
                    vm->current_instance = nullptr;
                    vm->current_class_name = class_name;
                    result = vm->call_class_function_sync(mit->second, args.data(), args.size(), nullptr);
                    vm->current_instance = saved_inst;
                    vm->current_class_name = std::move(saved_cls);
                }
                vm->push(std::move(result));
                jit_abort_on_runtime_error(vm);
                jit_deliver_pending_throw(vm);
                vm->jit_safepoint();
                return;
            }
            vm->ensure_static_fields_inited_for_jit(class_name, class_decl);
            std::string key = class_name + "." + method_name;
            auto &sf = Parser::get_static_fields();
            auto sit = sf.find(key);
            if (sit != sf.end() && sit->second.is_function()) {
                std::vector<Value> args(vm->stack.begin() + args_base, vm->stack.end());
                Value func = sit->second;
                vm->stack.resize(obj_idx);
                const FunctionData &fn = func.get_function();
                ScriptRuntime::BuiltinFn builtin_fn = fn.jit_builtin_id ? ScriptRuntime::jit_builtin_table()[fn.jit_builtin_id] : nullptr;
                if (builtin_fn) {
                    vm->push(vm->call_builtin_member(builtin_fn, args.data(), args.size()));
                } else {
                    auto bit = vm->builtins.find(fn.name);
                    if (bit != vm->builtins.end()) {
                        vm->push(vm->call_builtin(fn.name, args.data(), args.size()));
                    } else {
                        auto fit = vm->func_indices.find(fn.name);
                        if (fit != vm->func_indices.end()) {
                            vm->call_user_function(fit->second, args, nullptr, fn.captures);
                        } else {
                            vm->push(Value::none());
                        }
                    }
                }
                jit_abort_on_runtime_error(vm);
                jit_deliver_pending_throw(vm);
                vm->jit_safepoint();
                return;
            }
        }
    } else if (obj.is_object()) {
        ObjectObj *method_obj = obj.get_obj_ptr();
        if (!method_obj->dict_mode) {
            uint32_t slot = UINT32_MAX;
            if (vm->method_ic_shapes[method_name_idx] == method_obj->shape) {
                slot = vm->method_ic_slots[method_name_idx];
            } else if (vm->method_ic_shapes2[method_name_idx] == method_obj->shape) {
                slot = vm->method_ic_slots2[method_name_idx];
            } else {
                const uint32_t method_fid = jit_method_field_id(vm, method_name_idx, method_name);
                const auto &field_ids = method_obj->shape->field_ids;
                auto method_slot = std::find(field_ids.begin(), field_ids.end(), method_fid);
                if (method_slot != field_ids.end()) {
                    slot = static_cast<uint32_t>(method_slot - field_ids.begin());
                }
                vm->method_ic_shapes2[method_name_idx] = vm->method_ic_shapes[method_name_idx];
                vm->method_ic_slots2[method_name_idx] = vm->method_ic_slots[method_name_idx];
                vm->method_ic_shapes[method_name_idx] = method_obj->shape;
                vm->method_ic_slots[method_name_idx] = slot;
            }
            if (slot != UINT32_MAX) {
                Value lazy_result;
                if (method_obj->invoke_lazy_field(slot, vm->stack.data() + args_base, argc, lazy_result)) {
                    vm->stack.resize(obj_idx);
                    vm->push(std::move(lazy_result));
                    return;
                }
                // reuse the resolved slot instead of a second get_field lookup
                method = method_obj->materialize_lazy_field(slot);
            }
        } else {
            method = method_obj->get_field(method_name);
        }
    } else if (obj.is_function()) {
        method = obj.get_function().get_property_by_id(jit_method_field_id(vm, method_name_idx, method_name));
    }
    if (method && method->is_function()) {
        vm->stack[obj_idx] = *method;
        jit_call_impl(vm, argc, &obj);
        vm->jit_safepoint();
        return;
    }

    if (obj.is_delegate()) {
        // delegate method call, comes after the object fast path so shape prop-IC is untouched.
        if (method_name == "has_key" && argc == 1) {
            Value key = vm->stack[args_base];
            bool result = jit_runtime_call(vm, [&] { return vm->runtime->delegate_has(obj, key); });
            vm->stack.resize(obj_idx);
            vm->push(Value::make_bool(result));
        } else {
            std::vector<Value> args(vm->stack.begin() + args_base, vm->stack.end());
            vm->stack.resize(obj_idx);
            vm->push(jit_runtime_call(vm, [&] { return vm->runtime->delegate_call_method(obj, method_name, std::move(args)); }));
        }
        vm->jit_safepoint();
        return;
    }

    if (method_name == "has_key" && argc == 1 && (obj.is_array() || obj.is_object() || obj.is_function())) {
        const Value &key = vm->stack[args_base];
        bool result;
        if (obj.is_array()) {
            result = static_cast<ArrayObj *>(obj.heap_ptr())->has_property(key.to_string());
        } else {
            // fn.length is kept out of the property bag; see FunctionData::int_length.
            if (obj.is_function() && !obj.get_function().int_length.is_none() && key.is_string() &&
                FunctionData::is_length_name(static_cast<StringObj *>(key.heap_ptr())->s)) {
                vm->stack.resize(obj_idx);
                vm->push(Value::make_bool(true));
                return;
            }
            const ObjectObj *object = obj.is_object() ? obj.get_obj_ptr() : obj.get_function().properties.get();
            if (!object) {
                result = false;
            } else if (key.is_string()) {
                auto *string_key = static_cast<StringObj *>(key.heap_ptr());
                if (string_key->immutable) {
                    result = object->has_field_by_id(jit_string_field_id(string_key));
                } else {
                    result = object->has_field(string_key->s);
                }
            } else {
                result = object->has_field(key.to_string());
            }
        }
        vm->stack.resize(obj_idx);
        vm->push(Value::make_bool(result));
        return;
    }

    ScriptRuntime::BuiltinFn fn = nullptr;
    if (method_name_idx < vm->method_ic_state.size() && vm->method_ic_state[method_name_idx]) {
        fn = vm->method_ic_fn[method_name_idx];
    } else {
        fn = vm->runtime->lookup_builtin_member(method_name);
        if (fn && method_name_idx < vm->method_ic_state.size()) {
            vm->method_ic_fn[method_name_idx] = fn;
            vm->method_ic_state[method_name_idx] = 1;
        }
    }
    if (fn) {
        Value result = vm->call_builtin_member(fn, &vm->stack[obj_idx], static_cast<size_t>(argc) + 1);
        vm->stack.resize(obj_idx);
        vm->push(std::move(result));
        jit_finish_call(vm);
        return;
    }

    vm->stack.resize(obj_idx);
    vm->runtime_panic(Value::make_string("'" + method_name + "' is not a method!"));
    vm->jit_bail = true;
}

// shared shadow-precedence guard for the inline method fast paths below.
static inline bool jit_try_shadow_method(VM *vm, const char *name, uint32_t argc) {
    const size_t obj_idx = vm->stack.size() - argc - 1;
    const Value &obj = vm->stack[obj_idx];
    // User objects, class instances, and callable objects can carry a
    // shadowing field.
    const ValueTag t = obj.heap_tag();
    const Value *method = nullptr;
    if (t == ValueTag::Object) {
        method = obj.get_obj_ptr()->get_field(name);
    } else if (t == ValueTag::ClassInstance) {
        method = obj.get_class_instance()->get_field(name);
    } else if (t == ValueTag::Function) {
        method = obj.get_function().get_property(name);
    } else if (t == ValueTag::Delegate) {
        // A delegate receiver reached a name-dispatched inline method helper (length/char_code_at/starts_with/substr).
        const size_t args_base = obj_idx + 1;
        Value del = obj; // copy before resizing invalidates the stack ref
        if (vm->stack.size() - args_base == 1 && std::strcmp(name, "has_key") == 0) {
            Value key = vm->stack[args_base];
            vm->stack.resize(obj_idx);
            vm->push(Value::make_bool(jit_runtime_call(vm, [&] { return vm->runtime->delegate_has(del, key); })));
            return true;
        }
        std::vector<Value> args(vm->stack.begin() + args_base, vm->stack.end());
        vm->stack.resize(obj_idx);
        vm->push(jit_runtime_call(vm, [&] { return vm->runtime->delegate_call_method(del, name, std::move(args)); }));
        return true;
    } else {
        return false;
    }
    if (method && method->is_function()) {
        Value receiver = obj;
        vm->stack[obj_idx] = *method;
        jit_call_impl(vm, argc, &receiver);
        vm->jit_safepoint();
        return true;
    }
    return false;
}

void jit_array_push_val(VM *vm, uint32_t method_idx) {
    Value &recv = vm->peek(1);
    if (NARI_LIKELY(recv.is_array())) {
        Value val = vm->peek(0);
        recv.get_array().push_back(val);
        recv = Value::none();
        vm->stack.storage_end--;
        return;
    }
    jit_call_method(vm, method_idx, 1);
}

void jit_method_length(VM *vm) {
    Value &receiver = vm->peek(0);
    if (receiver.is_array()) {
        receiver = Value::make_int(static_cast<int64_t>(receiver.get_array().size()));
        return;
    }
    if (receiver.is_string()) {
        receiver = Value::make_int(static_cast<int64_t>(receiver.get_string().size()));
        return;
    }
    if (receiver.is_bytes()) {
        receiver = Value::make_int(static_cast<int64_t>(receiver.get_bytes().size()));
        return;
    }
    if (jit_try_shadow_method(vm, "length", 0)) {
        return;
    }
    Value obj = vm->pop();
    if (obj.is_object()) {
        vm->push(Value::make_int(static_cast<int64_t>(obj.get_obj_ptr()->field_count())));
    } else {
        vm->push(Value::make_int(0));
    }
}

// Per-helper cached builtin member-fn pointer
// Caching here removes the two hash lookups per call (builtins.find + globals_tbl.find)
static ScriptRuntime::BuiltinFn s_fn_char_code_at = nullptr;
static ScriptRuntime::BuiltinFn s_fn_starts_with = nullptr;
static ScriptRuntime::BuiltinFn s_fn_substr = nullptr;

static inline ScriptRuntime::BuiltinFn resolve_method_fn(VM *vm, ScriptRuntime::BuiltinFn &slot, const char *name) {
    if (!slot) {
        slot = vm->runtime->lookup_builtin_member(name);
    }
    return slot;
}

static inline void jit_method_fallback_1(VM *vm, ScriptRuntime::BuiltinFn &slot, const char *name) {
    if (jit_try_shadow_method(vm, name, 1)) {
        return;
    }
    auto fn = resolve_method_fn(vm, slot, name);
    Value args[2] = {vm->peek(1), vm->peek(0)};
    vm->pop();
    vm->pop();
    vm->push(vm->call_builtin_member(fn, args, 2));
    jit_abort_on_runtime_error(vm);
}

void jit_method_char_code_at(VM *vm) {
    {
        const Value &recv = vm->peek(1);
        const Value &arg = vm->peek(0);
        if (NARI_LIKELY(recv.is_string() && arg.is_int())) {
            const std::string &str = recv.get_string();
            const int64_t idx = arg.get_int();
            const int64_t code =
                (idx >= 0 && static_cast<size_t>(idx) < str.size()) ? static_cast<int64_t>(static_cast<unsigned char>(str[static_cast<size_t>(idx)])) : -1;
            vm->peek(1) = Value::make_int(code);
            vm->stack.pop_back();
            return;
        }
    }
    jit_method_fallback_1(vm, s_fn_char_code_at, "char_code_at");
}

static ScriptRuntime::BuiltinFn s_fn_to_number = nullptr;

void jit_call_to_number(VM *vm) {
    Value arg = vm->peek(0);
    Value res;
    if (NARI_LIKELY(arg.is_string() && !arg.is_sso())) {
        const std::string &s = arg.get_string();
        if (NARI_LIKELY(!s.empty() && ((s[0] >= '0' && s[0] <= '9') || s[0] == '-'))) {
            int64_t iv = 0;
            const char *last = s.data() + s.size();
            auto [p, ec] = std::from_chars(s.data(), last, iv);
            if (NARI_LIKELY(ec == std::errc() && p == last)) {
                vm->peek(1) = Value::make_int_checked(iv);
                vm->stack.pop_back();
                return;
            }
        }
        auto fn = resolve_method_fn(vm, s_fn_to_number, "to_number");
        res = vm->call_builtin_member(fn, &arg, 1);
    } else if (arg.is_int() || arg.is_float()) {
        res = arg;
    } else if (arg.is_bool()) {
        res = Value::make_int(arg.get_bool() ? 1 : 0);
    } else {
        auto fn = resolve_method_fn(vm, s_fn_to_number, "to_number");
        res = vm->call_builtin_member(fn, &arg, 1);
    }
    vm->peek(1) = res;
    vm->stack.pop_back();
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

__attribute__((always_inline)) int32_t aot_obj_has_key_raw(VM *vm, uint64_t obj_bits, uint64_t key_bits) {
    Value recv = Value::from_raw(obj_bits);
    Value key = Value::from_raw(key_bits);
    if (NARI_LIKELY(recv.is_object() && key.is_string())) {
        const ObjectObj *o = recv.get_obj_ptr();
        auto *sk = static_cast<StringObj *>(key.heap_ptr());
        if (NARI_LIKELY(o->dict_mode)) {
            if (NARI_UNLIKELY(sk->field_id == UINT32_MAX)) {
                sk->field_id = intern_field(sk->s);
            }
            return o->dict_has_cached(sk) ? 1 : 0;
        }
        if (NARI_LIKELY(sk->cached_shape == o->shape)) {
            return 1;
        }
        if (NARI_UNLIKELY(sk->field_id == UINT32_MAX)) {
            sk->field_id = intern_field(sk->s);
        }
        const uint32_t slot = o->shape->slot_of(sk->field_id);
        if (slot != ObjectShape::NoSlot) {
            sk->cached_shape = o->shape;
            sk->cached_slot = slot;
            return 1;
        }
        return 0;
    }
    if (recv.is_delegate()) {
        DelegateData *d = recv.get_delegate();
        uint64_t rbits = 0;
        if (NARI_LIKELY(jit_invoke_delegate_trap_fast_raw(vm, d, 2, d->target.raw_bits(), key_bits, Value::none().raw_bits(), rbits))) {
            const Value res = Value::from_raw(rbits);
            return (NARI_LIKELY(res.is_bool()) ? res.get_bool() : res.as_bool()) ? 1 : 0;
        }
        Value trap_args[2] = { d->target, key };
        Value res;
        if (NARI_LIKELY(jit_invoke_delegate_trap_slow(vm, d, 2, trap_args, 2, res))) {
            return (NARI_LIKELY(res.is_bool()) ? res.get_bool() : res.as_bool()) ? 1 : 0;
        }
    }
    return -1;
}

__attribute__((always_inline)) uint64_t aot_obj_get_raw(VM *vm, uint64_t obj_bits, uint64_t key_bits) {
    Value obj = Value::from_raw(obj_bits);
    Value key = Value::from_raw(key_bits);
    if (NARI_LIKELY(obj.is_object() && key.is_string())) {
        ObjectObj *o = obj.get_obj_ptr();
        auto *sk = static_cast<StringObj *>(key.heap_ptr());
        if (NARI_LIKELY(o->dict_mode)) {
            if (NARI_UNLIKELY(sk->field_id == UINT32_MAX)) {
                sk->field_id = intern_field(sk->s);
            }
            const Value *v = o->dict_get_cached(sk);
            return v ? v->raw_bits() : Value::none().raw_bits();
        }
        if (NARI_LIKELY(o->lazy_field_mask == 0)) {
            if (NARI_LIKELY(sk->cached_shape == o->shape)) {
                return o->fields[sk->cached_slot].raw_bits();
            }
            if (NARI_UNLIKELY(sk->field_id == UINT32_MAX)) {
                sk->field_id = intern_field(sk->s);
            }
            const uint32_t slot = o->shape->slot_of(sk->field_id);
            if (slot != ObjectShape::NoSlot) {
                sk->cached_shape = o->shape;
                sk->cached_slot = slot;
                return o->fields[slot].raw_bits();
            }
            return Value::none().raw_bits();
        }
    }
    if (obj.is_delegate()) {
        DelegateData *d = obj.get_delegate();
        uint64_t rbits = 0;
        if (NARI_LIKELY(jit_invoke_delegate_trap_fast_raw(vm, d, 0, d->target.raw_bits(), key_bits, Value::none().raw_bits(), rbits))) {
            return rbits;
        }
        Value trap_args[2] = { d->target, key };
        Value res;
        if (NARI_LIKELY(jit_invoke_delegate_trap_slow(vm, d, 0, trap_args, 2, res))) {
            return res.raw_bits();
        }
    }
    return UINT64_MAX;
}

__attribute__((always_inline)) int32_t aot_obj_set_raw(VM *vm, uint64_t obj_bits, uint64_t key_bits, uint64_t val_bits) {
    Value obj = Value::from_raw(obj_bits);
    Value key = Value::from_raw(key_bits);
    if (NARI_LIKELY(obj.is_object() && key.is_string())) {
        ObjectObj *o = obj.get_obj_ptr();
        if (NARI_UNLIKELY(o->frozen)) {
            return 1;
        }
        auto *sk = static_cast<StringObj *>(key.heap_ptr());
        if (NARI_LIKELY(o->dict_mode)) {
            if (NARI_UNLIKELY(sk->field_id == UINT32_MAX)) {
                sk->field_id = intern_field(sk->s);
            }
            o->dict_set_cached(sk, Value::from_raw(val_bits));
            return 1;
        }
        if (NARI_LIKELY(o->lazy_field_mask == 0 && sk->cached_shape == o->shape)) {
            o->fields[sk->cached_slot] = Value::from_raw(val_bits);
            return 1;
        }
        if (NARI_UNLIKELY(sk->field_id == UINT32_MAX)) {
            sk->field_id = intern_field(sk->s);
        }
        o->set_field_by_id(sk->field_id, Value::from_raw(val_bits));
        return 1;
    }
    if (obj.is_delegate()) {
        DelegateData *d = obj.get_delegate();
        uint64_t ignored = 0;
        if (NARI_LIKELY(jit_invoke_delegate_trap_fast_raw(vm, d, 1, d->target.raw_bits(), key_bits, val_bits, ignored))) {
            return 1;
        }
        Value trap_args[3] = { d->target, key, Value::from_raw(val_bits) };
        Value res;
        if (NARI_LIKELY(jit_invoke_delegate_trap_slow(vm, d, 1, trap_args, 3, res))) {
            return 1;
        }
    }
    return 0;
}

uint64_t aot_result_unwrap_raw(VM *vm, uint64_t obj_bits) {
    Value obj = Value::from_raw(obj_bits);
    if (NARI_LIKELY(obj.is_object())) {
        ObjectObj *o = obj.get_obj_ptr();
        const uint16_t ok_id = vm->runtime->ok_variant_desc();
        if (NARI_LIKELY(ok_id != 0 && o->extras && o->extras->variant_desc == ok_id)) {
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
    VM *vm, uint64_t recv_bits, uint32_t expected_fn_idx,
    const char *method_name, const ObjectShape *&cached_sh, uint32_t &cached_slot, uint32_t &cached_fid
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

uint64_t aot_call_delegate_3_raw(VM *vm, uint64_t callee_bits, uint64_t a0, uint64_t a1, uint64_t a2) {
    Value callee = Value::from_raw(callee_bits);
    if (NARI_LIKELY(callee.is_delegate())) {
        DelegateData *d = callee.get_delegate();
        // validate the trap entry before allocating the args array
        if (NARI_LIKELY(d && d->handler.is_object())) {
            const ObjectObj *h = d->handler.get_obj_ptr();
            const int32_t slot = d->trap_slots[3];
            if (NARI_LIKELY(!h->dict_mode && h->lazy_field_mask == 0 && d->trap_shape == h->shape && slot >= 0 &&
                            h->fields[static_cast<size_t>(slot)].raw_bits() == d->trap_fn_raw[3] &&
                            d->trap_fast_entry[3] != nullptr && !vm->gdb_nari_active && vm->jit_call_depth < 512)) {
                static constexpr size_t kScratchDepth = 4;
                thread_local uint32_t scratch_depth = 0;
                thread_local ArrayObj scratch_arrs[kScratchDepth];
                const bool use_scratch = d->trap_call_no_escape && scratch_depth < kScratchDepth &&
                                         !Value::from_raw(a0).is_heap() && !Value::from_raw(a1).is_heap() &&
                                         !Value::from_raw(a2).is_heap();
                if (NARI_LIKELY(use_scratch)) {
                    ArrayObj *arr_obj = &scratch_arrs[scratch_depth++];
                    arr_obj->type_tag = ValueTag::Array;
                    if (NARI_UNLIKELY(arr_obj->v.capacity() < 3)) {
                        arr_obj->v.reserve(3);
                    }
                    Value *dst = arr_obj->v.storage_begin;
                    dst[0] = Value::from_raw(a0);
                    dst[1] = Value::from_raw(a1);
                    dst[2] = Value::from_raw(a2);
                    arr_obj->v.storage_end = dst + 3;
                    const uint64_t arr_bits = Value::NB_HEAP_TAG | reinterpret_cast<uint64_t>(arr_obj);
                    vm->jit_call_depth++;
                    const uint64_t rbits =
                        reinterpret_cast<AotFastFn>(d->trap_fast_entry[3])(vm, d->target.raw_bits(), arr_bits, Value::none().raw_bits());
                    vm->jit_call_depth--;
                    scratch_depth--;
                    if (NARI_UNLIKELY(vm->jit_bail)) {
                        return UINT64_MAX;
                    }
                    return rbits;
                }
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
                dst[0] = Value::from_raw(a0);
                dst[1] = Value::from_raw(a1);
                dst[2] = Value::from_raw(a2);
                arr_obj->v.storage_end = dst + 3;
                gc.track_new_fast(arr_obj, static_cast<uint32_t>(sizeof(ArrayObj)));
                const uint64_t arr_bits = Value::NB_HEAP_TAG | reinterpret_cast<uint64_t>(arr_obj);
                vm->jit_call_depth++;
                const uint64_t rbits =
                    reinterpret_cast<AotFastFn>(d->trap_fast_entry[3])(vm, d->target.raw_bits(), arr_bits, Value::none().raw_bits());
                vm->jit_call_depth--;
                if (NARI_UNLIKELY(vm->jit_bail)) {
                    return UINT64_MAX;
                }
                return rbits;
            }
        }
        // slow fallback allocates once and calls jit_invoke_delegate_trap_slow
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
        dst[0] = Value::from_raw(a0);
        dst[1] = Value::from_raw(a1);
        dst[2] = Value::from_raw(a2);
        arr_obj->v.storage_end = dst + 3;
        gc.track_new_fast(arr_obj, static_cast<uint32_t>(sizeof(ArrayObj)));
        Value arr = Value::from_raw(Value::NB_HEAP_TAG | reinterpret_cast<uint64_t>(arr_obj));
        Value trap_args[2] = { d->target, arr };
        Value res;
        if (NARI_LIKELY(jit_invoke_delegate_trap_slow(vm, d, 3, trap_args, 2, res))) {
            return res.raw_bits();
        }
    }
    return UINT64_MAX;
}

void aot_delegate_prepare(VM *vm, uint64_t delegate_bits) {
    Value del = Value::from_raw(delegate_bits);
    if (!del.is_delegate() || !vm || !vm->chunk) return;
    DelegateData *d = del.get_delegate();
    if (!d || !d->handler.is_object()) return;
    ObjectObj *h = d->handler.get_obj_ptr();
    if (!h || h->dict_mode || h->lazy_field_mask != 0) return;
    static const uint32_t trap_ids[4] = { intern_field("get"), intern_field("set"), intern_field("has"), intern_field("call") };
    d->trap_shape = h->shape;
    d->trap_call_no_escape = false;
    for (int i = 0; i < 4; ++i) {
        const uint32_t slot = h->shape ? h->shape->slot_of(trap_ids[i]) : ObjectShape::NoSlot;
        d->trap_slots[i] = slot != ObjectShape::NoSlot ? static_cast<int32_t>(slot) : -1;
        d->trap_fn_raw[i] = 0;
        d->trap_fast_entry[i] = nullptr;
        if (d->trap_slots[i] < 0 || static_cast<size_t>(d->trap_slots[i]) >= h->fields.size()) continue;
        const Value &trap = h->fields[static_cast<size_t>(d->trap_slots[i])];
        if (!trap.is_function()) continue;
        const FunctionData &fd = trap.get_function();
        if (fd.jit_func_idx < 0 || static_cast<size_t>(fd.jit_func_idx) >= vm->chunk->functions.size() || (fd.captures && !fd.captures->empty())) continue;
        const FunctionMeta *fast_func = &vm->chunk->functions[static_cast<uint32_t>(fd.jit_func_idx)];
        if (fast_func->aot_fast_entry == nullptr || fast_func->rest_param_index >= 0) continue;
        d->trap_fn_raw[i] = trap.raw_bits();
        d->trap_fast_entry[i] = reinterpret_cast<void *>(fast_func->aot_fast_entry);
        if (i == 3) d->trap_call_no_escape = fast_func->param1_no_escape;
    }
}

__attribute__((always_inline)) uint64_t aot_call_delegate_3_prepared(VM *vm, uint64_t callee_bits, uint64_t a0, uint64_t a1, uint64_t a2) {
    Value callee = Value::from_raw(callee_bits);
    DelegateData *d = callee.is_delegate() ? callee.get_delegate() : nullptr;
    if (NARI_LIKELY(d && d->trap_fast_entry[3] != nullptr && d->trap_call_no_escape &&
                    !vm->gdb_nari_active && vm->jit_call_depth < 512 &&
                    !Value::from_raw(a0).is_heap() && !Value::from_raw(a1).is_heap() &&
                    !Value::from_raw(a2).is_heap())) {
        Value buf[3] = { Value::from_raw(a0), Value::from_raw(a1), Value::from_raw(a2) };
        ArrayObj arr_obj;
        arr_obj.type_tag = ValueTag::Array;
        arr_obj.v.storage_begin = buf;
        arr_obj.v.storage_end = buf + 3;
        arr_obj.v.storage_capacity = buf + 3;
        const uint64_t arr_bits = Value::NB_HEAP_TAG | reinterpret_cast<uint64_t>(&arr_obj);
        vm->jit_call_depth++;
        const uint64_t rbits =
            reinterpret_cast<AotFastFn>(d->trap_fast_entry[3])(vm, d->target.raw_bits(), arr_bits, Value::none().raw_bits());
        vm->jit_call_depth--;
        arr_obj.v.reset_empty_without_free();
        if (NARI_UNLIKELY(vm->jit_bail)) return UINT64_MAX;
        return rbits;
    }
    return UINT64_MAX;
}

__attribute__((noinline, cold)) static uint64_t aot_str_concat_str_int_long(
    const char *pdata, size_t plen, const char *np, size_t nlen
) {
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
            auto res = std::to_chars(buf + plen, buf + sizeof(buf), n);
            auto *sobj = new StringObj(buf, static_cast<size_t>(res.ptr - buf));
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
        if (plen) std::memcpy(out, pdata, plen);
        std::memcpy(out + plen, np, nlen);
        return Value::make_string_sv(out, total).raw_bits();
    }
    return aot_str_concat_str_int_long(pdata, plen, np, nlen);
}

void jit_substr_to_number(VM *vm) {
    const Value &start_val = vm->peek(0);
    const Value &recv = vm->peek(1);
    if (NARI_LIKELY(recv.is_string() && !recv.is_sso() && start_val.is_int())) {
        const std::string &s = recv.get_string();
        const int64_t pos = start_val.get_int();
        if (NARI_LIKELY(pos >= 0 && static_cast<size_t>(pos) < s.size())) {
            const char *first = s.data() + pos;
            const char *last = s.data() + s.size();
            if (NARI_LIKELY((*first >= '0' && *first <= '9') || *first == '-')) {
                int64_t iv = 0;
                auto [p, ec] = std::from_chars(first, last, iv);
                if (NARI_LIKELY(ec == std::errc() && p == last)) {
                    vm->peek(1) = Value::make_int_checked(iv);
                    vm->stack.pop_back();
                    return;
                }
            }
        }
    }
    jit_method_substr(vm, 1);
    Value arg = vm->peek(0);
    auto fn = resolve_method_fn(vm, s_fn_to_number, "to_number");
    vm->peek(0) = vm->call_builtin_member(fn, &arg, 1);
}

static ScriptRuntime::BuiltinFn s_fn_has_key = nullptr;

void jit_method_has_key(VM *vm) {
    const Value &recv = vm->peek(1);
    const Value &key = vm->peek(0);
    if (recv.is_object() && key.is_string() && !key.is_sso()) {
        auto *sk = static_cast<StringObj *>(key.heap_ptr());
        const ObjectObj *o = recv.get_obj_ptr();
        bool has = NARI_LIKELY(!o->dict_mode) ? (jit_lookup_obj_string_slot(o, sk) != ObjectShape::NoSlot) : o->has_field_by_id(jit_string_field_id(sk));
        vm->peek(1) = Value::make_bool(has);
        vm->stack.pop_back();
        return;
    }
    if (recv.is_delegate()) {
        DelegateData *d = recv.get_delegate();
        Value trap_args[2] = {d->target, key};
        Value res;
        if (NARI_LIKELY(jit_invoke_delegate_trap_fast(vm, d, 2, trap_args, 2, res))) {
            vm->peek(1) = NARI_LIKELY(res.is_bool()) ? res : Value::make_bool(res.as_bool());
            vm->stack.pop_back();
            return;
        }
        Value del = recv;
        Value k = key;
        vm->stack.pop_back();
        vm->stack.pop_back();
        bool has = vm->runtime->delegate_has(del, k);
        vm->push(Value::make_bool(has));
        jit_abort_on_runtime_error(vm);
        return;
    }
    jit_method_fallback_1(vm, s_fn_has_key, "has_key");
}

static ScriptRuntime::BuiltinFn s_fn_split = nullptr;

void jit_method_split(VM *vm) {
    {
        const Value &recv = vm->peek(1);
        const Value &arg = vm->peek(0);
        if (NARI_LIKELY(recv.is_string() && arg.is_string())) {
            const std::string &str = recv.get_string();
            const std::string &delim = arg.get_string();
            if (NARI_LIKELY(delim.size() == 1)) {
                const char d = delim[0];
                const char *data = str.data();
                const size_t len = str.size();
                Value arr_val = Value::make_array();
                Array &result = arr_val.get_array();
                result.reserve(8);
                size_t start = 0;
                while (start <= len) {
                    const void *hit = std::memchr(data + start, static_cast<unsigned char>(d), len - start);
                    if (!hit) {
                        result.push_back(Value::make_string_sv(data + start, len - start));
                        break;
                    }
                    const size_t pos = static_cast<const char *>(hit) - data;
                    result.push_back(Value::make_string_sv(data + start, pos - start));
                    start = pos + 1;
                }
                vm->peek(1) = arr_val;
                vm->stack.pop_back();
                vm->jit_safepoint();
                return;
            }
        }
    }
    jit_method_fallback_1(vm, s_fn_split, "split");
}

void jit_method_starts_with(VM *vm) {
    // fast path: plain string receiver + plain string arg. starts_with cannot be shadowed on a string receiver
    {
        const Value &recv = vm->peek(1);
        const Value &arg = vm->peek(0);
        if (NARI_LIKELY(recv.is_string() && arg.is_string())) {
            const std::string &str = recv.get_string();
            const std::string &prefix = arg.get_string();
            const size_t plen = prefix.size();
            bool r = plen == 0 || (str.size() >= plen && str[0] == prefix[0] && (plen == 1 || std::memcmp(str.data() + 1, prefix.data() + 1, plen - 1) == 0));
            vm->peek(1) = Value::make_bool(r);
            vm->stack.pop_back();
            return;
        }
    }
    jit_method_fallback_1(vm, s_fn_starts_with, "starts_with");
}

// accepts ints and floats that can be coerced without loss, rejects fractional floats and non-numerics.
static inline bool jit_coerce_index(const Value &v, int &out) {
    if (v.is_int()) {
        out = static_cast<int>(v.get_int());
        return true;
    }
    if (v.is_float()) {
        double f = v.get_float();
        if (std::floor(f) != f) {
            return false;
        }
        out = static_cast<int>(f);
        return true;
    }
    return false;
}

void jit_method_substr(VM *vm, uint32_t argc) {
    // plain string receiver with the arg count the asmjit call site allows (0..2).
    // Avoids BOTH the 4-layer dispatch AND the per-call std::vector<Value> heap alloc/free
    if (argc <= 2) {
        const Value &recv = vm->peek(argc); // receiver is below the args
        if (recv.is_string()) {
            // Compute the whole result while the receiver is still rooted on the stack, THEN pop.
            // This keeps the source string alive across the read.
            const std::string &str = recv.get_string();
            int start = 0;
            size_t count = std::string::npos;
            bool ok = true;
            if (argc >= 1) {
                ok = jit_coerce_index(vm->peek(argc - 1), start);
            }
            if (ok && argc >= 2) {
                int len = 0;
                ok = jit_coerce_index(vm->peek(argc - 2), len);
                count = static_cast<size_t>(std::max(len, 0));
            }
            const char *res_ptr = "";
            size_t res_len = 0;
            if (ok) {
                if (start < 0) {
                    start = 0;
                }
                const size_t pos = static_cast<size_t>(start);
                if (pos < str.size()) {
                    res_ptr = str.data() + pos;
                    res_len = std::min(count, str.size() - pos);
                }
            }
            vm->peek(argc) = Value::make_string_sv(res_ptr, res_len);
            vm->stack.storage_end -= argc;
            return;
        }
    }
    if (jit_try_shadow_method(vm, "substr", argc)) {
        return;
    }
    auto fn = resolve_method_fn(vm, s_fn_substr, "substr");
    std::vector<Value> args(static_cast<size_t>(argc) + 1);
    for (int64_t i = static_cast<int64_t>(argc); i >= 0; i--) {
        args[static_cast<size_t>(i)] = vm->pop();
    }
    vm->push(vm->call_builtin_member(fn, args.data(), args.size()));
    jit_abort_on_runtime_error(vm);
}

// handles OP_RETURN: pop result, pop frame, restore stack, push result

void jit_make_array(VM *vm, uint32_t size) {
    const size_t elements_begin = vm->stack.size() - size;
    Value array = Value::make_array(vm->stack.data() + elements_begin, size);
    vm->stack.resize(elements_begin);
    vm->push(std::move(array));
    vm->jit_safepoint(); // result is on the stack (rooted) before any collect
}

uint64_t jit_make_array_reserved_raw(uint32_t reserve_cap) {
    auto &gc = GarbageCollector::instance();
    ArrayObj *arr = gc.pop_recycled_array();
    if (NARI_UNLIKELY(!arr)) {
        arr = new ArrayObj();
        arr->type_tag = ValueTag::Array;
    }
    if (reserve_cap > 0 && arr->v.capacity() < reserve_cap) {
        arr->v.reserve(reserve_cap);
    }
    gc.track_sized(arr, static_cast<uint32_t>(sizeof(ArrayObj)));
    return Value::NB_HEAP_TAG | reinterpret_cast<uint64_t>(arr);
}

void jit_array_push(VM *vm) {
    Value value = vm->pop();
    Value &target = vm->peek();
    if (!target.is_array()) {
        fprintf(stderr, "OP_ARRAY_PUSH: expected array\n");
        vm->has_error = true;
        return;
    }
    target.get_array().push_back(std::move(value));
}

void jit_array_spread(VM *vm) {
    Value iterable = vm->pop();
    Value &target_value = vm->peek();
    if (!target_value.is_array()) {
        fprintf(stderr, "OP_ARRAY_SPREAD: expected array\n");
        vm->has_error = true;
        return;
    }
    auto &target = target_value.get_array();
    if (iterable.is_bytes()) {
        for (uint8_t byte : iterable.get_bytes()) {
            target.push_back(Value::make_int(static_cast<int64_t>(byte)));
        }
        return;
    }
    if (!iterable.is_array()) {
        fprintf(stderr, "Spread operator requires an iterable (array)\n");
        vm->has_error = true;
        return;
    }

    const auto &source = iterable.get_array();
    if (target_value.heap_ptr() == iterable.heap_ptr()) {
        std::vector<Value> copy(source.begin(), source.end());
        target.insert(target.end(), copy.data(), copy.data() + copy.size());
    } else {
        target.insert(target.end(), source.begin(), source.end());
    }
}

void jit_make_closure(VM *vm, void *site_ptr) {
    const uint8_t *site = static_cast<const uint8_t *>(site_ptr);
    auto read_u16 = [](const uint8_t *p) -> uint16_t { return static_cast<uint16_t>(((p[0] << 8) | p[1])); };
    uint16_t func_idx = read_u16(site + 1);
    uint16_t capture_count = read_u16(site + 3);
    const uint8_t *descriptor = site + 5;
    FunctionMeta *func = &vm->chunk->functions[func_idx];
    CapturesList captures;
    auto &frame = vm->current_frame();
    const CapturesList &hit = frame.single_capture_cache;
    bool tracking = capture_count >= 1 && hit && hit->size() == static_cast<size_t>(capture_count);
    bool cacheable = true;
    auto detach_cache = [&](uint16_t upto) {
        captures = std::make_shared<std::vector<CellRef>>(capture_count);
        for (uint16_t k = 0; k < upto; k++) {
            (*captures)[k] = (*hit)[k];
        }
        tracking = false;
    };
    for (uint16_t i = 0; i < capture_count; i++, descriptor += 3) {
        uint8_t source = descriptor[0];
        uint16_t idx = read_u16(descriptor + 1);
        CellRef cell;
        if (source == 0) {
            cell = frame.get_or_create_cell(idx, vm->stack[frame.slot_base + idx]);
            vm->stack[frame.slot_base + idx] = *cell;
        } else if (source == 1) {
            auto *parent_captures = vm->jit_captures_raw;
            if (parent_captures && idx < parent_captures->size()) {
                cell = (*parent_captures)[idx];
            } else {
                cell = CellRef::make(Value::none());
            }
        } else {
            cell = CellRef::make(vm->get_global(vm->chunk->strings[idx]));
            cacheable = false;
            if (tracking) {
                detach_cache(i);
            }
        }
        if (tracking) {
            if ((*hit)[i] == cell) {
                continue; // cached vector still correct at this index
            }
            detach_cache(i);
        }
        if (!captures) {
            captures = std::make_shared<std::vector<CellRef>>(capture_count);
        }
        (*captures)[i] = std::move(cell);
    }
    if (tracking) {
        captures = hit;
    } else if (cacheable && captures) {
        frame.single_capture_cache = captures;
    }

    Value closure = Value::make_function(func->name);
    auto &function = closure.get_function();

    function.captures = std::move(captures);
    function.cache_jit_captures();
    function.jit_func_idx = static_cast<int32_t>(func_idx);
    function.jit_locals_count = static_cast<uint32_t>(func->var_names.size());
    function.jit_meta = func;
    function.jit_param_count = static_cast<uint8_t>(func->param_count);
    function.jit_rest_param_index = static_cast<int8_t>(func->rest_param_index);
    function.jit_inline_kind = func->jit_inline_kind;
    function.jit_inline_imm = func->jit_inline_imm;
    vm->push(std::move(closure));
    vm->jit_safepoint();
}

// normalize an iterable to a plain array for the desugared for-in index loop.
//   array  -> itself (no allocation)
//   object -> its keys materialized as an array
void jit_iter_array(VM *vm) {
    Value iterable = vm->pop();
    if (iterable.is_array()) {
        vm->push(std::move(iterable));
        return; // no allocation, so no safepoint needed
    }
    if (iterable.is_bytes()) {
        std::vector<Value> elements;
        const auto &data = iterable.get_bytes();
        elements.reserve(data.size());
        for (uint8_t byte : data) {
            elements.push_back(Value::make_int(static_cast<int64_t>(byte)));
        }
        vm->push(Value::make_array(std::move(elements)));
        vm->jit_safepoint();
        return;
    }
    if (iterable.is_object()) {
        const ObjectObj *oobj = iterable.get_obj_ptr();
        std::vector<Value> keys;
        for (const auto &name : oobj->get_keys()) {
            keys.push_back(Value::make_string(name));
        }
        vm->push(Value::make_array(std::move(keys)));
        vm->jit_safepoint(); // result is on the stack (rooted) before any collect
        return;
    }
    fprintf(stderr, "bytecode: for-each requires an array or object\n");
    vm->has_error = true;          // match the interpreter's OP_ITER_ARRAY path
    vm->push(Value::make_array()); // dummy empty array keeps the VM sane
}

// Uses the per-site shape cache keyed by the literal's bytecode address
void jit_make_object_site(VM *vm, uint32_t size, void *site) {
    Value obj = vm->make_object_cached(static_cast<const uint8_t *>(site), size);
    if (NARI_LIKELY(size > 0)) {
        *vm->stack.storage_end++ = obj;
    } else {
        vm->push(obj);
    }
    vm->jit_safepoint(); // result is on the stack (rooted) before any collect
}

// Fast register-ABI object literal allocation for compile-time-known shapes (1..4 fields).
static __attribute__((noinline, cold)) ObjectObj *jit_make_object_shaped_alloc_slow(const ObjectShape *shape, uint32_t size, ObjectObj *oobj) {
    if (oobj != nullptr) {
        new (oobj) ObjectObj(shape, size);
    } else {
        oobj = new ObjectObj(shape, size);
    }
    return oobj;
}

__attribute__((always_inline)) uint64_t jit_make_object_shaped_raw(const void *shape_ptr, uint32_t size, uint64_t v0, uint64_t v1, uint64_t v2, uint64_t v3) {
    const auto *shape = static_cast<const ObjectShape *>(shape_ptr);
    ObjectObj *oobj = static_cast<ObjectObj *>(ObjectObj::pool.try_pop_fast());
    Value *dst;
    if (NARI_LIKELY(oobj != nullptr && oobj->gc_fast_obj == 1)) {
        // Recycled fast-path ObjectObj already has type_tag, gc_marked=0, gc_fast_obj=1,
        // inline_fields_active=1, dict=null, extras=null, lazy_field_mask=0,
        // fields.storage_begin=inline_fields_ptr(), storage_capacity=base+6.
        oobj->shape = shape;
        dst = oobj->inline_fields_ptr();
        oobj->fields.storage_end = dst + size;
        if (NARI_UNLIKELY(oobj->shape_version != size)) {
            oobj->shape_version = size;
        }
    } else {
        oobj = jit_make_object_shaped_alloc_slow(shape, size, oobj);
        dst = oobj->inline_fields_ptr();
    }
    if (NARI_LIKELY(size == 4)) {
        dst[0] = Value::from_raw(v0);
        dst[1] = Value::from_raw(v1);
        dst[2] = Value::from_raw(v2);
        dst[3] = Value::from_raw(v3);
    } else {
        if (size >= 1) {
            dst[0] = Value::from_raw(v0);
        }
        if (size >= 2) {
            dst[1] = Value::from_raw(v1);
        }
        if (size >= 3) {
            dst[2] = Value::from_raw(v2);
        }
    }
    GarbageCollector::instance().track_new_fast(oobj, static_cast<uint32_t>(sizeof(ObjectObj) + size * sizeof(Value)));
    return Value::NB_HEAP_TAG | reinterpret_cast<uint64_t>(oobj);
}

__attribute__((always_inline)) uint64_t jit_make_object_shaped_raw6(const void *shape_ptr, uint32_t size, uint64_t v0, uint64_t v1, uint64_t v2, uint64_t v3, uint64_t v4, uint64_t v5) {
    const auto *shape = static_cast<const ObjectShape *>(shape_ptr);
    ObjectObj *oobj = static_cast<ObjectObj *>(ObjectObj::pool.try_pop_fast());
    Value *dst;
    if (NARI_LIKELY(oobj != nullptr && oobj->gc_fast_obj == 1)) {
        oobj->shape = shape;
        dst = oobj->inline_fields_ptr();
        oobj->fields.storage_end = dst + size;
        if (NARI_UNLIKELY(oobj->shape_version != size)) {
            oobj->shape_version = size;
        }
    } else if (oobj != nullptr) {
        new (oobj) ObjectObj(shape, size);
        dst = oobj->inline_fields_ptr();
    } else {
        oobj = new ObjectObj(shape, size);
        dst = oobj->inline_fields_ptr();
    }
    dst[0] = Value::from_raw(v0);
    dst[1] = Value::from_raw(v1);
    dst[2] = Value::from_raw(v2);
    dst[3] = Value::from_raw(v3);
    if (size >= 5) {
        dst[4] = Value::from_raw(v4);
    }
    if (size >= 6) {
        dst[5] = Value::from_raw(v5);
    }
    GarbageCollector::instance().track_new_fast(oobj, static_cast<uint32_t>(sizeof(ObjectObj) + size * sizeof(Value)));
    return Value::NB_HEAP_TAG | reinterpret_cast<uint64_t>(oobj);
}

void jit_safepoint_keep(VM *vm) {
    vm->jit_safepoint();
}

// ensure the VM value stack has headroom for `n` more entries before JIT code manually advances _M_finish to
// batch-store
void jit_reserve(VM *vm, uint32_t n) {
    vm->stack.reserve(vm->stack.size() + static_cast<size_t>(n));
}

void jit_get_index(VM *vm) {
    const Value &obj_ref = vm->peek(1);
    const Value &key_ref = vm->peek(0);
    if (obj_ref.is_delegate()) {
        DelegateData *d = obj_ref.get_delegate();
        Value key = key_ref;
        jit_coerce_float_key_to_int(key);
        Value trap_args[2] = {d->target, key};
        Value res;
        if (NARI_LIKELY(jit_invoke_delegate_trap_fast(vm, d, 0, trap_args, 2, res))) {
            vm->peek(1) = res;
            vm->stack.pop_back();
            return;
        }
    }
    Value key = vm->pop();
    Value obj = vm->pop();
    jit_coerce_float_key_to_int(key);
    if (obj.is_bytes()) {
        const auto &data = obj.get_bytes();
        if (key.is_int()) {
            int64_t idx = key.get_int();
            if (idx >= 0 && idx < static_cast<int64_t>(data.size())) {
                vm->push(Value::make_int(static_cast<int64_t>(data[static_cast<size_t>(idx)])));
            } else {
                vm->push(Value::none());
            }
        } else {
            vm->push(Value::none());
        }
    } else if (obj.is_array()) {
        auto *array_obj = static_cast<ArrayObj *>(obj.heap_ptr());
        auto &arr = array_obj->v;
        if (!key.is_int()) {
            const Value *v = array_obj->get_property(key.to_string());
            vm->push(v ? *v : Value::none());
            return;
        }
        int64_t idx = key.get_int();
        if (idx >= 0 && idx < static_cast<int64_t>(arr.size())) {
            vm->push(arr[idx]);
        } else {
            vm->push(Value::none());
        }
    } else if (obj.is_object()) {
        const Value *v = nullptr;
        ObjectObj *o = obj.get_obj_ptr();
        if (NARI_LIKELY(key.is_string() && !key.is_sso())) {
            auto *string_key = static_cast<StringObj *>(key.heap_ptr());
            if (NARI_LIKELY(!o->dict_mode && o->lazy_field_mask == 0)) {
                const uint32_t slot = jit_lookup_obj_string_slot(o, string_key);
                if (slot != ObjectShape::NoSlot) {
                    v = &o->fields[slot];
                }
            } else {
                v = o->get_field_by_id(jit_string_field_id(string_key));
            }
        } else {
            v = o->get_field(key.to_string());
        }
        vm->push(v ? *v : Value::none());
    } else if (obj.is_function()) {
        const Value *v;
        if (key.is_string() && !key.is_sso()) {
            auto *string_key = static_cast<StringObj *>(key.heap_ptr());
            if (string_key->immutable) {
                v = obj.get_function().get_property_by_id(jit_string_field_id(string_key));
            } else {
                v = obj.get_function().get_property(string_key->s);
            }
        } else {
            v = obj.get_function().get_property(key.to_string());
        }
        vm->push(v ? *v : Value::none());
    } else if (obj.is_delegate()) {
        // Delegate get trap. After the object fast path so shape prop-IC is untouched.
        vm->push(jit_runtime_call(vm, [&] { return vm->runtime->delegate_get(obj, key); }));
    } else if (obj.is_string()) {
        if (!key.is_int()) {
            vm->push(Value::none());
            return;
        }
        int64_t idx = key.get_int();
        const std::string &s = obj.get_string();
        if (idx >= 0 && idx < static_cast<int64_t>(s.size())) {
            vm->push(Value::make_string(std::string(1, s[idx])));
        } else {
            vm->push(Value::none());
        }
    } else {
        vm->push(Value::none());
    }
}

void jit_set_index(VM *vm) {
    const Value &obj_ref = vm->peek(2);
    if (obj_ref.is_delegate()) {
        DelegateData *d = obj_ref.get_delegate();
        Value key = vm->peek(1);
        Value val = vm->peek(0);
        jit_coerce_float_key_to_int(key);
        Value trap_args[3] = {d->target, key, val};
        Value ignored;
        if (NARI_LIKELY(jit_invoke_delegate_trap_fast(vm, d, 1, trap_args, 3, ignored))) {
            vm->peek(2) = val;
            vm->stack.storage_end -= 2;
            return;
        }
    }
    Value val = vm->pop();
    Value key = vm->pop();
    Value obj = vm->pop();
    jit_coerce_float_key_to_int(key);
    if (obj.is_bytes()) {
        auto &data = obj.get_bytes();
        if (!key.is_int()) {
            fprintf(stderr, "TypeError: bytes index must be an integer\n");
            vm->has_error = true;
        } else if (!val.is_int() || val.get_int() < 0 || val.get_int() > 255) {
            fprintf(stderr, "TypeError: byte value must be an integer in 0..255\n");
            vm->has_error = true;
        } else {
            int64_t idx = key.get_int();
            if (idx < 0) {
                idx += static_cast<int64_t>(data.size());
            }
            if (idx < 0 || idx >= static_cast<int64_t>(data.size())) {
                fprintf(stderr, "IndexError: bytes assignment index out of bounds (use push to grow)\n");
                vm->has_error = true;
            } else {
                data[static_cast<size_t>(idx)] = static_cast<uint8_t>(val.get_int());
            }
        }
    } else if (obj.is_array()) {
        auto *array_obj = static_cast<ArrayObj *>(obj.heap_ptr());
        auto &arr = array_obj->v;
        if (key.is_int()) {
            int64_t idx = key.get_int();
            if (idx < 0) {
                idx += arr.size();
            }
            if (idx >= 0 && idx < static_cast<int64_t>(arr.size())) {
                arr[idx] = val;
            } else if (idx >= static_cast<int64_t>(arr.size()) && idx < 10000000) {
                arr.resize(static_cast<size_t>(idx) + 1, Value::none());
                arr[idx] = val;
            }
        } else {
            array_obj->set_property(key.to_string(), val);
        }
    } else if (obj.is_object()) {
        ObjectObj *o = obj.get_obj_ptr();
        if (NARI_LIKELY(key.is_string() && !key.is_sso())) {
            auto *string_key = static_cast<StringObj *>(key.heap_ptr());
            if (NARI_LIKELY(!o->dict_mode && !o->frozen && o->lazy_field_mask == 0)) {
                const uint32_t slot = jit_lookup_obj_string_slot(o, string_key);
                if (NARI_LIKELY(slot != ObjectShape::NoSlot)) {
                    o->fields[slot] = val;
                } else {
                    o->set_field_by_id(string_key->field_id, val);
                }
            } else {
                o->set_field_by_id(jit_string_field_id(string_key), val);
            }
        } else {
            o->set_field(key.to_string(), val);
        }
    } else if (obj.is_function()) {
        obj.get_function().set_property(key.to_string(), val);
    } else if (obj.is_delegate()) {
        // delegate set trap, after the object fast path so shape prop-IC is untouched.
        jit_runtime_call_void(vm, [&] { vm->runtime->delegate_set(obj, key, val); });
    }
    vm->push(val);
}

void jit_load_this(VM *vm) {
    const auto &frame = vm->current_frame();
    if (NARI_LIKELY(!frame.receiver.is_none())) {
        vm->push(frame.receiver);
    } else if (vm->current_instance) {
        vm->push(Value::from_class_instance(vm->current_instance));
    } else {
        vm->push(Value::none());
    }
}

void jit_new_instance(VM *vm, uint32_t class_name_idx, uint32_t argc) {
    const size_t args_base = vm->stack.size() - argc;
    JitStackArgs args(vm, args_base, argc);
    vm->stack.storage_end = vm->stack.storage_begin + args_base;
    Value inst = vm->instantiate_class_cached(class_name_idx, args.ptr, argc);
    vm->push(std::move(inst));
    jit_finish_call(vm);
}

// non-IC property helpers (used by non-JIT-compiled call sites and IC misses)
void jit_get_property(VM *vm, uint32_t name_idx) {
    if (NARI_UNLIKELY(vm->prop_static_ic.size() != vm->chunk->strings.size())) {
        vm->ensure_string_ic_caches();
    }
    Value &slot = vm->peek(0);
    if (NARI_LIKELY(slot.is_object())) {
        slot = vm->jit_lookup_object_property(slot.get_obj_ptr(), static_cast<uint16_t>(name_idx));
        return;
    }
    if (NARI_LIKELY(slot.is_class_instance())) {
        ClassInstance *instance = slot.get_class_instance();
        uint32_t fslot = UINT32_MAX;
        uint8_t is_priv = 0;
        if (NARI_LIKELY(jit_lookup_class_prop_ic(vm, instance->layout, name_idx, fslot, is_priv))) {
            if (NARI_UNLIKELY(is_priv && vm->current_class_name != instance->class_name)) {
                const std::string &name = vm->chunk->strings[name_idx];
                fprintf(stderr, "Cannot access private field '%s' of class %s\n", name.c_str(), instance->class_name.c_str());
                vm->has_error = true;
                slot = Value::none();
                return;
            }
            slot = instance->field_values[fslot];
            return;
        }
    }
    const std::string &name = vm->chunk->strings[name_idx];
    Value obj = vm->pop();

    if (obj.is_function()) {
        const Value *v = obj.get_function().get_property(name);
        vm->push(v ? *v : Value::none());
    } else if (obj.is_class_instance()) {
        const auto &instance = obj.get_class_instance();
        if (instance->layout && instance->layout->private_fields.count(name) && vm->current_class_name != instance->class_name) {
            fprintf(stderr, "Cannot access private field '%s' of class %s\n", name.c_str(), instance->class_name.c_str());
            vm->has_error = true;
            vm->push(Value::none());
        } else {
            const Value *fv = instance->get_field(name);
            vm->push(fv ? *fv : Value::none());
        }
    } else if (obj.is_delegate()) {
        // delegate get trap, after the object fast path so shape prop-IC is untouched.
        // a delegate (tag 11) misses the inline caches emitted by the method JIT and lowers to this helper.
        vm->push(jit_runtime_call(vm, [&] { return vm->runtime->delegate_get(obj, Value::make_string(name)); }));
    } else if (obj.is_array() && name == "length") {
        vm->push(Value::make_int(static_cast<int64_t>(obj.get_array().size())));
    } else if (obj.is_bytes() && name == "length") {
        vm->push(Value::make_int(static_cast<int64_t>(obj.get_bytes().size())));
    } else if (obj.is_string() && name == "length") {
        vm->push(Value::make_int(static_cast<int64_t>(obj.get_string().size())));
    } else if (obj.is_handle()) {
        const auto &handle = obj.get_handle();
        if (!handle) {
            vm->push(Value::none());
        } else if (name == "await") {
            {
                ScriptRuntime::GcTempRoot root(*vm->runtime);
                root.add(&obj);
                while (handle->state == HandleData::Running && !Runtime::g_shutdown_requested.load()) {
                    vm->process_completed_io_for_jit();
                    if (handle->state == HandleData::Running) {
                        NARI_SLEEP_MILLIS(1);
                    }
                }
            }
            // Drop temporary GC roots before the shutdown jump unwinds C++.
            jit_poll_shutdown(vm);
            if (Runtime::g_shutdown_requested.load()) {
                vm->push(Value::none());
                return;
            }
            if (handle->state == HandleData::Failed) {
                bool caught = vm->dispatch_throw(handle->error);
                vm->has_error = !caught;
                vm->jit_bail = true;
            } else {
                vm->push(handle->result);
            }
        } else if (name == "ready") {
            {
                ScriptRuntime::GcTempRoot root(*vm->runtime);
                root.add(&obj);
                vm->process_completed_io_for_jit();
            }
            vm->push(Value::make_bool(handle->state != HandleData::Running));
        } else if (name == "failed") {
            vm->push(Value::make_bool(handle->state == HandleData::Failed));
        } else if (name == "error") {
            vm->push(handle->error);
        } else if (name == "status_code") {
            const Value *sc = handle->result.is_object() ? handle->result.get_obj_ptr()->get_field("status_code") : nullptr;
            vm->push(sc ? *sc : Value::none());
        } else if (name == "duration") {
            if (handle->state == HandleData::Running) {
                auto now = chrono::steady_clock::now();
                auto elapsed = chrono::duration_cast<chrono::milliseconds>(now - handle->start_time);
                vm->push(Value::make_int(elapsed.count()));
            } else {
                auto elapsed = chrono::duration_cast<chrono::milliseconds>(handle->end_time - handle->start_time);
                vm->push(Value::make_int(elapsed.count()));
            }
        } else if (starts_with(name, "__")) {
            // compiler-internal speculative probes stay silent
            vm->push(Value::none());
        } else {
            // a handle is not it's result
            fprintf(stderr, "RuntimeError: unknown handle member '%s' (valid: await, ready, failed, error, status_code, duration)\n", name.c_str());
            vm->has_error = true;
            vm->push(Value::none());
        }
    } else if (obj.is_string()) {
        std::string class_name = obj.get_string();
        const nari::ClassDecl *class_decl = Parser::get_registered_class(class_name);
        if (class_decl) {
            vm->ensure_static_fields_inited_for_jit(class_name, class_decl);
            std::string key = class_name + "." + name;
            auto &sf = Parser::get_static_fields();
            auto it = sf.find(key);
            vm->push(it != sf.end() ? it->second : Value::none());
        } else if (starts_with(name, "__")) {
            vm->push(Value::none());
        } else {
            fprintf(stderr, "RuntimeError: cannot access property '%s' on string value\n", name.c_str());
            vm->has_error = true;
            vm->push(Value::none());
        }
    } else {
        // compiler-internal properties (like __variant, __data) are used as speculative probes in match/pattern
        // expressions
        if (starts_with(name, "__")) {
            vm->push(Value::none());
        } else {
            // JIT helpers cannot throw C++ exceptions through JIT-compiled frames; use the has_error flag pattern
            // instead.
            fprintf(stderr, "RuntimeError: cannot access property '%s' on %s value\n", name.c_str(), obj.is_none() ? "null" : "non-object");
            vm->has_error = true;
            vm->push(Value::none());
        }
    }
}

void jit_set_property(VM *vm, uint32_t name_idx) {
    if (NARI_UNLIKELY(vm->prop_static_ic.size() != vm->chunk->strings.size())) {
        vm->ensure_string_ic_caches();
    }
    Value val = vm->pop();
    Value obj = vm->pop();

    if (NARI_LIKELY(obj.is_object())) {
        obj.get_obj_ptr()->set_field_by_id(vm->field_id_for_name(static_cast<uint16_t>(name_idx)), val);
        vm->push(val);
        return;
    }
    if (NARI_LIKELY(obj.is_class_instance())) {
        ClassInstance *instance = obj.get_class_instance();
        uint32_t fslot = UINT32_MAX;
        uint8_t is_priv = 0;
        if (NARI_LIKELY(jit_lookup_class_prop_ic(vm, instance->layout, name_idx, fslot, is_priv))) {
            instance->field_values[fslot] = val;
            vm->push(val);
            return;
        }
        const std::string &name = vm->chunk->strings[name_idx];
        Value *fv = instance->get_field(name);
        if (fv) {
            *fv = val;
        }
        vm->push(val);
        return;
    }
    const std::string &name = vm->chunk->strings[name_idx];
    if (obj.is_function()) {
        obj.get_function().set_property_by_id(vm->field_id_for_name(static_cast<uint16_t>(name_idx)), val);
    } else if (obj.is_string()) {
        std::string cname = obj.get_string();
        if (Parser::get_registered_class(cname)) {
            Parser::get_static_fields()[cname + "." + name] = val;
        }
    } else if (obj.is_delegate()) {
        // delegate set trap, after the object fast path so shape prop-IC is untouched.
        jit_runtime_call_void(vm, [&] { vm->runtime->delegate_set(obj, Value::make_string(name), val); });
    }
    vm->push(val);
}


void jit_add_op(VM *vm) { jit_add(vm); }
void jit_sub_op(VM *vm) { jit_sub(vm); }
void jit_mul_op(VM *vm) { jit_mul(vm); }
void jit_div_op(VM *vm) { jit_div(vm); }
void jit_mod_op(VM *vm) { jit_mod(vm); }
void jit_neg_op(VM *vm) { jit_neg(vm); }

// in aot the bytecode stream lives in the runtime chunk, 
// so pass a pc offset and get the site pointer from the curr frame's FunctionMeta.
void jit_make_object_site_aot(VM *vm, uint32_t size, uint32_t pc_offset) {
    FunctionMeta *fn = vm->current_frame().function;
    jit_make_object_site(vm, size, const_cast<uint8_t *>(fn->code.data() + pc_offset));
}

void jit_make_closure_aot(VM *vm, uint32_t pc_offset) {
    FunctionMeta *fn = vm->current_frame().function;
    jit_make_closure(vm, const_cast<uint8_t *>(fn->code.data() + pc_offset));
}

// The GC's safepoint trigger byte lives in the runtime's GC singleton. 
// AOT code cannot bake the address, so we ask the runtime for it.
const void *jit_aot_gc_trigger_ptr() {
    return GarbageCollector::instance().trigger_collection_ptr();
}

const void *jit_aot_object_shape_for_site(void *vm_ptr, uint64_t pc_and_size, uint64_t s01, uint64_t s23) {
    VM *vm = static_cast<VM *>(vm_ptr);
    FunctionMeta *fn = vm->current_frame().function;
    const uint8_t *site = fn->code.data() + static_cast<uint32_t>(pc_and_size & 0xFFFFFFFFu);
    const uint32_t size = static_cast<uint32_t>(pc_and_size >> 32);
    uint32_t sidx[4] = {
        static_cast<uint32_t>(s01 & 0xFFFFFFFFu),
        static_cast<uint32_t>(s01 >> 32),
        static_cast<uint32_t>(s23 & 0xFFFFFFFFu),
        static_cast<uint32_t>(s23 >> 32),
    };
    return vm->aot_object_shape_for_site(site, size, sidx);
}

const void *jit_aot_object_shape_for_site6(void *vm_ptr, uint64_t pc_and_size, uint64_t s01, uint64_t s23, uint64_t s45) {
    VM *vm = static_cast<VM *>(vm_ptr);
    FunctionMeta *fn = vm->current_frame().function;
    const uint8_t *site = fn->code.data() + static_cast<uint32_t>(pc_and_size & 0xFFFFFFFFu);
    const uint32_t size = static_cast<uint32_t>(pc_and_size >> 32);
    uint32_t sidx[6] = {
        static_cast<uint32_t>(s01 & 0xFFFFFFFFu),
        static_cast<uint32_t>(s01 >> 32),
        static_cast<uint32_t>(s23 & 0xFFFFFFFFu),
        static_cast<uint32_t>(s23 >> 32),
        static_cast<uint32_t>(s45 & 0xFFFFFFFFu),
        static_cast<uint32_t>(s45 >> 32),
    };
    return vm->aot_object_shape_for_site(site, size, sidx);
}

} // extern "C"

// called by OP_CHECK_TYPE in strict mode.
// Peeks TOS, verifies it matches type_name, throws TypeError on mismatch.
extern "C" {} // extern "C"

// global JIT instance

namespace nari {
namespace jit {

// generated frame setup clears smart-pointer slots with zero stores
// we require that CellRef is all-zero when null, and that CapturesList is a pair of pointers without padding.
bool stl_layouts_ok() {
    static const bool ok = [] {
        bool good = stl::null_is_all_zero<CellRef>() && stl::null_is_all_zero<CapturesList>() && sizeof(CapturesList) == 2 * sizeof(void *);
        if (!good) {
            fprintf(stderr, "nari: smart-pointer ABI check failed; JIT disabled (interpreter only)\n");
        }
        return good;
    }();
    return ok;
}

} // namespace jit
} // namespace nari

#endif // !DISABLE_JIT
