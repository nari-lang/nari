// Native implementations for standard Result/Option/Error variant methods.
#include "bytecode/bytecode.h"
#include "compiler_support.h"
#include "core_types.h"
#include "runtime.h"

#include <string>
#include <utility>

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
            if (result_ok) return payload;
            if (result_err) return pending_panic(vm, a0);
            return Value::none();
        case BuiltinVariantMethod::ResultUnwrap:
            if (result_ok) return payload;
            if (result_err) return pending_panic(vm, payload);
            return Value::none();
        case BuiltinVariantMethod::ResultUnwrapOr:
            if (result_ok) return payload;
            if (result_err) return a0;
            return Value::none();
        case BuiltinVariantMethod::ResultUnwrapErr:
            if (result_err) return payload;
            if (result_ok) return pending_panic(vm, Value::make_string("Called unwrap_err on Ok value"));
            return Value::none();
        case BuiltinVariantMethod::ResultMap:
            if (result_ok) {
                result = invoke_method_callable(vm, a0, &payload, 1);
                if (method_state_failed(vm)) return Value::none();
                return construct_named_variant(vm, "Result", "Ok", true, result);
            }
            return result_err ? recv : Value::none();
        case BuiltinVariantMethod::ResultMapErr:
            if (result_err) {
                result = invoke_method_callable(vm, a0, &payload, 1);
                if (method_state_failed(vm)) return Value::none();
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
            if (option_some) return payload;
            if (option_none) return pending_panic(vm, a0);
            return Value::none();
        case BuiltinVariantMethod::OptionUnwrap:
            if (option_some) return payload;
            if (option_none) return pending_panic(vm, Value::make_string("Called unwrap on None value"));
            return Value::none();
        case BuiltinVariantMethod::OptionUnwrapOr:
            if (option_some) return payload;
            if (option_none) return a0;
            return Value::none();
        case BuiltinVariantMethod::OptionMap:
            if (option_some) {
                result = invoke_method_callable(vm, a0, &payload, 1);
                if (method_state_failed(vm)) return Value::none();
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
                if (method_state_failed(vm)) return Value::none();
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
