#include "runtime.h"
#include "ast.h"
#include "bytecode/bytecode.h"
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
                d->trap_fn_raw[i] = 0;
                d->trap_fast_entry[i] = nullptr;
            }
            d->trap_call_no_escape = false;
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
        Value args[2] = {target, key};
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
        Value args[3] = {target, key, val};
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
        Value args[2] = {target, key};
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
        Value trap_args[2] = {target, arr};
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

uint16_t ScriptRuntime::find_or_create_variant_descriptor(
    const std::string &enum_name, const std::string &variant_name, uint8_t payload_kind, const NariVec<std::string> &struct_fields
) {
    for (size_t i = 0; i < variant_descriptors_.size(); i++) {
        const auto &d = variant_descriptors_[i];
        if (d.enum_name == enum_name && d.variant_name == variant_name) {
            return static_cast<uint16_t>(i + 1);
        }
    }
    VariantDescriptor desc;
    desc.enum_name = enum_name;
    desc.variant_name = variant_name;
    desc.payload_kind = payload_kind;
    desc.struct_fields = struct_fields;
    desc.variant_value = Value::make_string(variant_name);
    desc.enum_value = Value::make_string(enum_name);
    auto add_method = [&](const char *name, BuiltinVariantMethod code) {
        Value fn = Value::make_function(name);
        fn.get_function().variant_method_id = static_cast<uint16_t>(code);
        fn.get_function().variant_method_fn = &nari::bytecode::invoke_builtin_variant_method;
        desc.methods.emplace_back(name, std::move(fn));
    };
    if (enum_name == "Result") {
        add_method("is_ok", BuiltinVariantMethod::ResultIsOk);
        add_method("is_err", BuiltinVariantMethod::ResultIsErr);
        add_method("expect", BuiltinVariantMethod::ResultExpect);
        add_method("unwrap", BuiltinVariantMethod::ResultUnwrap);
        add_method("unwrap_or", BuiltinVariantMethod::ResultUnwrapOr);
        add_method("unwrap_err", BuiltinVariantMethod::ResultUnwrapErr);
        add_method("map", BuiltinVariantMethod::ResultMap);
        add_method("map_err", BuiltinVariantMethod::ResultMapErr);
        add_method("and_then", BuiltinVariantMethod::ResultAndThen);
        add_method("or_else", BuiltinVariantMethod::ResultOrElse);
    } else if (enum_name == "Option") {
        add_method("is_some", BuiltinVariantMethod::OptionIsSome);
        add_method("is_none", BuiltinVariantMethod::OptionIsNone);
        add_method("expect", BuiltinVariantMethod::OptionExpect);
        add_method("unwrap", BuiltinVariantMethod::OptionUnwrap);
        add_method("unwrap_or", BuiltinVariantMethod::OptionUnwrapOr);
        add_method("map", BuiltinVariantMethod::OptionMap);
        add_method("and_then", BuiltinVariantMethod::OptionAndThen);
        add_method("or_else", BuiltinVariantMethod::OptionOrElse);
        add_method("filter", BuiltinVariantMethod::OptionFilter);
    } else if (enum_name == "Error") {
        add_method("message", BuiltinVariantMethod::ErrorMessage);
    }
    variant_descriptors_.push_back(std::move(desc));
    return static_cast<uint16_t>(variant_descriptors_.size());
}

void ScriptRuntime::build_variant_descriptors() {
    for (const auto &[enum_name, decl] : Parser::get_all_registered_enums()) {
        if (!decl) {
            continue;
        }
        for (const auto &variant : decl->variants) {
            uint8_t kind = 0;
            NariVec<std::string> fields;
            if (variant.is_struct()) {
                kind = 3;
                for (const auto &tf : variant.named_fields) {
                    const auto &fname = tf.name;
                    const auto &ftype = tf.type;
                    (void)ftype;
                    fields.push_back(fname);
                }
            } else if (variant.is_tuple()) {
                kind = variant.tuple_fields.size() == 1 ? 1 : 2;
            }
            find_or_create_variant_descriptor(enum_name, variant.name, kind, fields);
        }
    }
}

Value ScriptRuntime::make_variant_value(uint16_t desc_id, const Value *args, size_t argc) {
    const VariantDescriptor *desc = variant_descriptor(desc_id);
    if (!desc) {
        return Value::make_object();
    }
    Value payload = Value::none();
    switch (desc->payload_kind) {
        case 1:
            payload = (argc > 0 && args) ? args[0] : Value::none();
            break;
        case 2: {
            std::vector<Value> elems;
            for (size_t i = 0; i < argc; i++) {
                elems.push_back(args[i]);
            }
            payload = Value::make_array(std::move(elems));
            break;
        }
        case 3: {
            Value data_obj = Value::make_object();
            ObjectObj *data_o = data_obj.get_obj_ptr();
            for (size_t i = 0; i < desc->struct_fields.size() && i < argc; i++) {
                data_o->set_field(desc->struct_fields[i], args[i]);
            }
            payload = data_obj;
            break;
        }
        default:
            break;
    }

    Value obj = Value::make_object();
    ObjectObj *o = obj.get_obj_ptr();
    ObjectExtras &ex = o->ensure_extras();
    ex.variant_desc = desc_id;
    ex.variant_display = desc->variant_name;
    ex.variant_kind = desc->payload_kind;
    ex.lazy_payload = payload;
    // Tag fields stay out of the field table, access goes through the variant helpers.
    if (!desc->methods.empty()) {
        if (NARI_UNLIKELY(desc->cached_shape == nullptr)) {
            const ObjectShape *sh = object_shape_registry().empty_shape();
            desc->cached_method_vals.clear();
            desc->cached_method_vals.reserve(desc->methods.size());
            for (const auto &[mname, mfn] : desc->methods) {
                uint32_t fid = intern_field(mname);
                uint32_t existing = sh->slot_of(fid);
                if (existing != ObjectShape::NoSlot) {
                    desc->cached_method_vals[existing] = mfn;
                } else {
                    sh = object_shape_registry().extend(sh, fid);
                    desc->cached_method_vals.push_back(mfn);
                }
            }
            desc->cached_shape = sh;
        }
        const size_t n = desc->cached_method_vals.size();
        o->shape = desc->cached_shape;
        o->shape_version++;
        if (o->inline_fields_active && n > ObjectObj::kInlineFieldCap) {
            o->detach_inline_fields_for_grow(n);
        } else if (!o->inline_fields_active && o->fields.capacity() < n) {
            o->fields.reserve(n);
        }
        std::memcpy(o->fields.storage_begin, desc->cached_method_vals.data(), n * sizeof(Value));
        o->fields.storage_end = o->fields.storage_begin + n;
    }
    return obj;
}

// collects from
//  globals call stack, block scopes, module-local vars, closure scope, task queue,
//  flags, external roots, async roots, builtin roots, and static class fields.
NariVec<const Value *> ScriptRuntime::collect_gc_roots() const {
    NariVec<const Value *> roots;

    for (const auto &desc : variant_descriptors_) {
        roots.push_back(&desc.variant_value);
        roots.push_back(&desc.enum_value);
        for (const auto &[mname, mfn] : desc.methods) {
            (void)mname;
            roots.push_back(&mfn);
        }
    }

    for (const auto &[id, interval] : active_intervals) {
        roots.push_back(&interval.callback);
    }

    if (!pending_throw_value.is_none()) {
        roots.push_back(&pending_throw_value);
    }

#ifdef NARI_AOT_NO_INTERPRETER
    if (aot_vm_ctx) {
        nari::bytecode::aot_collect_vm_roots(aot_vm_ctx, roots);
    }
#else
    if (external_gc_roots_provider) {
        external_gc_roots_provider(roots);
    }
#endif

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
#ifdef NARI_AOT_NO_INTERPRETER
    if (aot_static_fields) {
        const auto *fields = static_cast<const ValuesList *>(aot_static_fields());
        for (const auto &[key, val] : *fields) {
            roots.push_back(&val);
        }
    }
#else
    for (const auto &[key, val] : Parser::get_static_fields()) {
        roots.push_back(&val);
    }
#endif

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
            Runtime::TraceLevel::Debug,
            "GC: Collected " + std::to_string(collected) + " unreachable objects. " + "Tracked objects: " + std::to_string(gc.get_tracked_count())
        );
    }
}
