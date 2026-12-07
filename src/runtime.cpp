#include "runtime.h"
#include "ast.h"
#include "int_overflow.h"
#include "nari_ffi.h"
#include "parser_api.h"
#include "stdio_utils.h"
#include "util.h"

#include <cmath>
#include <stdexcept>

namespace chrono = std::chrono;

std::string nari_std_prelude_source();

// trace state
static bool g_trace_enabled = false;
static int g_trace_level = 0;

namespace Runtime {
bool runtime_trace_enabled() {
    return g_trace_enabled;
}
void set_runtime_trace_level(TraceLevel level) {
    g_trace_level = static_cast<int>(level);
    g_trace_enabled = (g_trace_level > 0);
}
TraceLevel get_runtime_trace_level() {
    return static_cast<TraceLevel>(g_trace_level);
}
void runtime_log(TraceLevel level, const std::string &msg) {
    if (g_trace_enabled && static_cast<int>(level) <= g_trace_level) {
        fprintf(stderr, "%s\n", msg.c_str());
    }
}
} // namespace Runtime

// report fatal runtime error with source location.
// Status-return style: prints the diagnostic, latches the global error flag,
// and returns none. Callers must return this value immediately.
Value runtime_fatal(const std::string &msg, const nari::ASTNode *node) {
    std::string fname = "<runtime>";
    int l = 0, c = 0;
    if (node) {
        if (!node->filename.empty()) {
            fname = node->filename;
        }
        l = node->line;
        c = node->col;
    }

    fprintf(stderr, "Runtime error at %s:%d:%d\n", fname.c_str(), l, c);
    fprintf(stderr, "  %s\n", msg.c_str());

    nari::print_source_context(fname, l, c);

    Runtime::g_runtime_error_occurred.store(true);
    return Value::none();
}

using namespace nari;
using namespace Runtime;

// Default get: behave like a normal property/index read on the wrapped target.
Value ScriptRuntime::delegate_default_get(const Value &target, const Value &key) {
    if (target.is_object()) {
        const Value *v = target.get_obj_ptr()->get_field(key.to_string());
        return v ? *v : Value::none();
    }
    if (target.is_array()) {
        const auto &arr = target.get_array();
        if (key.is_int()) {
            int64_t idx = key.get_int();
            if (idx >= 0 && idx < static_cast<int64_t>(arr.size())) {
                return arr[idx];
            }
        }
        return Value::none();
    }
    if (target.is_delegate()) {
        // Chained delegates: forward to the inner delegate's get trap.
        return delegate_get(target, key);
    }
    return Value::none();
}

void ScriptRuntime::delegate_default_set(Value &target, const Value &key, const Value &val) {
    if (target.is_object()) {
        target.get_obj_ptr()->set_field(key.to_string(), val);
        return;
    }
    if (target.is_array()) {
        if (key.is_int()) {
            auto &arr = target.get_array();
            int64_t idx = key.get_int();
            if (idx >= 0 && idx < static_cast<int64_t>(arr.size())) {
                arr[idx] = val;
            }
        }
        return;
    }
    if (target.is_delegate()) {
        delegate_set(target, key, val);
    }
}

bool ScriptRuntime::delegate_default_has(const Value &target, const Value &key) {
    if (target.is_object()) {
        if (key.is_string()) {
            auto *string_key = static_cast<StringObj *>(key.heap_ptr());
            if (string_key->immutable) {
                if (string_key->field_id == UINT32_MAX) {
                    string_key->field_id = intern_field(string_key->s);
                }
                return target.get_obj_ptr()->has_field_by_id(string_key->field_id);
            }
        }
        return target.get_obj_ptr()->has_field(key.to_string());
    }
    if (target.is_array()) {
        if (key.is_int()) {
            int64_t idx = key.get_int();
            return idx >= 0 && idx < static_cast<int64_t>(target.get_array().size());
        }
        return false;
    }
    if (target.is_delegate()) {
        return delegate_has(target, key);
    }
    return false;
}

// The four handler trap names, interned to their stable field ids once. The
// ids are process-global (field_intern_map never renumbers),
// so a Delegate handler's trap can be resolved via ObjectObj::get_field_by_id
enum class TrapId {
    Get,
    Set,
    Has,
    Call
};
static uint32_t trap_field_id(TrapId which) {
    static const uint32_t ids[4] = {
        intern_field("get"),
        intern_field("set"),
        intern_field("has"),
        intern_field("call"),
    };
    return ids[static_cast<size_t>(which)];
}

// Look up a trap on the handler object, returns a function Value or none.
// Semantically identical to reading handler[name] each call.
static NARI_ALWAYS_INLINE Value delegate_trap_ptr(DelegateData *d, TrapId which) {
    if (NARI_UNLIKELY(!d->handler.is_object())) {
        return Value::none();
    }
    ObjectObj *h = d->handler.get_obj_ptr();
    if (NARI_LIKELY(!h->dict_mode && h->lazy_field_mask == 0)) {
        if (NARI_UNLIKELY(h->shape != d->trap_shape)) {
            // (re)resolve all four trap slots against this shape
            for (int i = 0; i < 4; i++) {
                const uint32_t slot = h->shape->slot_of(trap_field_id(static_cast<TrapId>(i)));
                d->trap_slots[i] = slot != ObjectShape::NoSlot ? static_cast<int32_t>(slot) : -1;
            }
            d->trap_shape = h->shape;
        }
        int32_t slot = d->trap_slots[static_cast<size_t>(which)];
        if (slot < 0 || static_cast<size_t>(slot) >= h->fields.size()) {
            return Value::none();
        }
        const Value &t = h->fields[static_cast<size_t>(slot)];
        return t.is_function() ? t : Value::none();
    }
    // dict-mode or pending-lazy handler: full id lookup
    const Value *t = h->get_field_by_id(trap_field_id(which));
    return (t && t->is_function()) ? *t : Value::none();
}

// Invoke a resolved trap function with a fixed-arity argument list
Value ScriptRuntime::invoke_trap(const Value &trap, const Value &a, const Value &b) {
    GcTempRoot temp_root(*this);
    temp_root.add(&trap);
    Value args[2] = { a, b };
    temp_root.add(&args[0]);
    temp_root.add(&args[1]);
    return call_function_value(trap, args, 2);
}

Value ScriptRuntime::invoke_trap(const Value &trap, const Value &a, const Value &b, const Value &c) {
    GcTempRoot temp_root(*this);
    temp_root.add(&trap);
    Value args[3] = { a, b, c };
    temp_root.add(&args[0]);
    temp_root.add(&args[1]);
    temp_root.add(&args[2]);
    return call_function_value(trap, args, 3);
}

Value ScriptRuntime::delegate_get(const Value &del, const Value &key) {
    DelegateData *d = del.get_delegate();
    if (NARI_UNLIKELY(!d)) {
        return Value::none();
    }
    Value target = d->target;
    Value trap = delegate_trap_ptr(d, TrapId::Get);
    if (NARI_LIKELY(trap.is_function())) {
        GcTempRoot temp_root(*this);
        temp_root.add(&del);
        Value args[2] = { target, key };
        return call_function_value(trap, args, 2);
    }
    return delegate_default_get(target, key);
}

void ScriptRuntime::delegate_set(const Value &del, const Value &key, const Value &val) {
    DelegateData *d = del.get_delegate();
    if (NARI_UNLIKELY(!d)) {
        return;
    }
    Value target = d->target;
    Value trap = delegate_trap_ptr(d, TrapId::Set);
    if (NARI_LIKELY(trap.is_function())) {
        GcTempRoot temp_root(*this);
        temp_root.add(&del);
        Value args[3] = { target, key, val };
        call_function_value(trap, args, 3);
        return;
    }
    delegate_default_set(target, key, val);
}

bool ScriptRuntime::delegate_has(const Value &del, const Value &key) {
    DelegateData *d = del.get_delegate();
    if (NARI_UNLIKELY(!d)) {
        return false;
    }
    Value target = d->target;
    Value trap = delegate_trap_ptr(d, TrapId::Has);
    if (NARI_LIKELY(trap.is_function())) {
        GcTempRoot temp_root(*this);
        temp_root.add(&del);
        Value args[2] = { target, key };
        return call_function_value(trap, args, 2).as_bool();
    }
    return delegate_default_has(target, key);
}

Value ScriptRuntime::delegate_call(const Value &del, const std::vector<Value> &args) {
    return delegate_call(del, args.data(), args.size());
}

Value ScriptRuntime::delegate_call(const Value &del, const Value *args, size_t argc) {
    DelegateData *d = del.get_delegate();
    if (NARI_UNLIKELY(!d)) {
        return Value::none();
    }
    Value target = d->target;
    Value trap = delegate_trap_ptr(d, TrapId::Call);
    if (NARI_LIKELY(trap.is_function())) {
        GcTempRoot temp_root(*this);
        temp_root.add(&del);
        Value arr = Value::make_array(args, argc);
        Value trap_args[2] = { target, arr };
        return call_function_value(trap, trap_args, 2);
    }
    // No call trap, forward to the target if it is itself callable.
    // The span passes through unchanged, its values stay rooted at the source until the VM copies them.
    if (target.is_function()) {
        GcTempRoot temp_root(*this);
        temp_root.add(&target);
        return call_function_value(target, args, argc);
    }
    if (target.is_delegate()) {
        return delegate_call(target, args, argc);
    }
    return Value::none();
}

// Method call on a delegate: resolve the member via the get trap, then invoke the resulting callable with the given
// args.
Value ScriptRuntime::delegate_call_method(const Value &del, const std::string &method, std::vector<Value> args) {
    GcTempRoot temp_root(*this);
    temp_root.add(&del);
    temp_root.add_vec(&args);
    Value key = Value::make_string(method);
    temp_root.add(&key);
    Value callee = delegate_get(del, key);
    temp_root.add(&callee);
    if (callee.is_function()) {
        return call_function_value(callee, args);
    }
    if (callee.is_delegate()) {
        return delegate_call(callee, args);
    }
    return Value::none();
}

// pattern matching, this is for match, not regex :)
Value ScriptRuntime::construct_result_variant(const char *variant, const Value &payload, const Value &constructor) {
    ResultConstructorTmpl &cache = std::strcmp(variant, "Ok") == 0 ? ok_template : err_template;
    const Value &standard = std::strcmp(variant, "Ok") == 0 ? standard_ok_constructor : standard_err_constructor;
    if (constructor.raw_bits() != standard.raw_bits()) {
        std::vector<Value> args{ payload };
        return call_function_value(constructor, args);
    }
    if (cache.initialized && cache.constructor.raw_bits() == constructor.raw_bits() && cache.usable) {
        return instantiate_result_template(cache, payload);
    }

    std::vector<Value> args{ payload };
    Value result = call_function_value(constructor, args);
    if (!cache.initialized) {
        initialize_result_template(cache, constructor, result, payload);
    }
    return result;
}

bool ScriptRuntime::initialize_result_template(
    ResultConstructorTmpl &cache, const Value &constructor, const Value &result, const Value &payload
) {
    cache.initialized = true;
    cache.constructor = constructor;
    if (!result.is_object()) {
        return false;
    }

    const ObjectObj *obj = result.get_obj_ptr();
    if (obj->dict_mode || !obj->shape || obj->shape->field_ids.size() != obj->fields.size()) {
        return false;
    }

    cache.shape = obj->shape;
    cache.fields.assign(obj->fields.begin(), obj->fields.end());
    cache.shape_version = obj->shape_version;
    if (const Value *variant = obj->get_field("__variant")) {
        cache.unwrap_returns_payload = variant->is_string() && variant->get_string() == "Ok";
    }
    bool found_data = false;
    CellRef payload_cell;
    for (size_t slot = 0; slot < obj->shape->field_ids.size(); ++slot) {
        if (obj->shape->name_at(slot) == "__data") {
            cache.data_slot = slot;
            found_data = true;
        }

        const Value &field = obj->fields[slot];
        if (!field.is_function() || !field.get_function().captures) {
            continue;
        }
        const FunctionData &fn = field.get_function();
        if (fn.captures->size() != 1 || !(*fn.captures)[0] || !Value::values_equal(*(*fn.captures)[0], payload)) {
            cache.fields.clear();
            cache.methods.clear();
            return false;
        }
        if (!payload_cell) {
            payload_cell = (*fn.captures)[0];
        } else if (payload_cell != (*fn.captures)[0]) {
            cache.fields.clear();
            cache.methods.clear();
            return false;
        }
        cache.methods.push_back(ResultMethodTmpl{ slot, fn.name, fn.jit_func_idx, fn.jit_locals_count, fn.jit_meta, fn.jit_inline_kind,
                                                  fn.jit_native_kind, fn.jit_inline_imm, fn.jit_param_count, fn.jit_rest_param_index,
                                                  fn.jit_js_undefined_params });
        if (slot < 64) {
            cache.lazy_mask_all |= uint64_t{ 1 } << slot;
            if (cache.unwrap_returns_payload && obj->shape->name_at(slot) == "unwrap") {
                cache.unwrap_lazy_mask = uint64_t{ 1 } << slot;
            }
        }
        cache.fields[slot] = Value::none();
    }
    cache.usable = found_data && !cache.methods.empty();
    return cache.usable;
}

Value ScriptRuntime::instantiate_result_template(ResultConstructorTmpl &cache, const Value &payload) {
    Value result = Value::make_object();
    ObjectObj *obj = result.get_obj_ptr();
    obj->shape = cache.shape;
    Value *dst = obj->init_fields_uninitialized(static_cast<uint32_t>(cache.fields.size()));
    std::copy(cache.fields.begin(), cache.fields.end(), dst);
    dst[cache.data_slot] = payload;
    obj->shape_version = cache.shape_version;
    obj->lazy_field_mask = cache.lazy_mask_all;
    ObjectExtras &ex = obj->ensure_extras();
    ex.lazy_field_context = &cache;
    ex.lazy_field_factory = &ScriptRuntime::make_result_method;
    ex.lazy_field_invoker = &ScriptRuntime::invoke_result_method;
    ex.lazy_payload = payload;
    return result;
}

Value ScriptRuntime::make_result_method(void *context, const ObjectObj *obj, uint32_t slot) {
    const auto *cache = static_cast<const ResultConstructorTmpl *>(context);
    const ResultMethodTmpl *method = nullptr;
    for (const ResultMethodTmpl &candidate : cache->methods) {
        if (candidate.slot == slot) {
            method = &candidate;
            break;
        }
    }
    if (!method || !obj->extras) {
        return Value::none();
    }
    ObjectExtras &ex = *obj->extras;
    if (!ex.lazy_captures) {
        ex.lazy_captures = std::make_shared<std::vector<CellRef>>();
        ex.lazy_captures->push_back(CellRef::make(ex.lazy_payload));
    }
    Value closure = Value::make_function(method->name);
    FunctionData &fn = closure.get_function();
    fn.captures = ex.lazy_captures;
    fn.cache_jit_captures();
    fn.jit_func_idx = method->jit_func_idx;
    fn.jit_locals_count = method->jit_locals_count;
    fn.jit_meta = method->jit_meta;
    fn.jit_param_count = method->jit_param_count;
    fn.jit_rest_param_index = method->jit_rest_param_index;
    fn.jit_js_undefined_params = method->jit_js_undefined_params;
    fn.jit_inline_kind = method->jit_inline_kind;
    fn.jit_native_kind = method->jit_native_kind;
    fn.jit_inline_imm = method->jit_inline_imm;
    GarbageCollector::instance().track(&fn, GarbageCollector::TrackedType::Function);
    return closure;
}

bool ScriptRuntime::invoke_result_method(void *context, const ObjectObj *obj, uint32_t slot, const Value *, size_t argc, Value &result) {
    if (argc != 0) {
        return false;
    }
    const auto *cache = static_cast<const ResultConstructorTmpl *>(context);
    if (cache->unwrap_returns_payload && obj->extras && slot < cache->shape->field_ids.size() && cache->shape->name_at(slot) == "unwrap") {
        result = obj->extras->lazy_payload;
        return true;
    }
    return false;
}

// collects from
//  globals call stack, block scopes, module-local vars, closure scope, task queue,
//  flags, external roots, async roots, builtin roots, and static class fields.
std::vector<const Value *> ScriptRuntime::collect_gc_roots() const {
    std::vector<const Value *> roots;

    for (const auto *cache : { &ok_template, &err_template }) {
        if (cache->initialized) {
            roots.push_back(&cache->constructor);
            for (const Value &field : cache->fields) {
                roots.push_back(&field);
            }
        }
    }
    roots.push_back(&standard_ok_constructor);
    roots.push_back(&standard_err_constructor);

    // an armed interval owns its callback; set_timeout uses async_root_set instead
    for (const auto &[id, interval] : active_intervals) {
        roots.push_back(&interval.callback);
    }

    if (!pending_throw_value.is_none()) {
        roots.push_back(&pending_throw_value);
    }

    if (external_gc_roots_provider) {
        external_gc_roots_provider(roots);
    }

    for (const Value *v : gc_extra_value_roots) {
        if (v) {
            roots.push_back(v);
        }
    }
    for (const std::vector<Value> *c : gc_extra_vec_roots) {
        if (c) {
            for (const Value &e : *c) {
                roots.push_back(&e);
            }
        }
    }
    for (const std::map<std::string, Value> *m : gc_extra_map_roots) {
        if (m) {
            for (const auto &[key, value] : *m) {
                roots.push_back(&value);
            }
        }
    }

    for (const auto &[key, vals] : gc_async_roots) {
        for (const Value &v : vals) {
            roots.push_back(&v);
        }
    }

    for (const Value &v : this->typeof_values) {
        roots.push_back(&v);
    }

#ifndef DISABLE_FFI
    FFICallbackManager::instance().collect_roots(roots);
#endif

    // static class fields persist for the program's lifetime
    // and live in a global map outside the call stack / globals.
    for (const auto &[key, val] : Parser::get_static_fields()) {
        roots.push_back(&val);
    }

    return roots;
}

// lookup variable through scopes (block -> call -> module -> global)
// store variable through scopes (block -> call -> module -> global)
void ScriptRuntime::collect_garbage() {
    auto &gc = GarbageCollector::instance();

    if (!gc.is_enabled() || !gc.should_collect()) {
        return;
    }

    auto roots = collect_gc_roots();

    size_t collected = gc.collect(roots);

    if (Runtime::runtime_trace_enabled()) {
        Runtime::runtime_log(
            Runtime::TraceLevel::Debug, "GC: Collected " + std::to_string(collected) + " unreachable objects. " +
                                            "Tracked objects: " + std::to_string(gc.get_tracked_count())
        );
    }
}
