// VM call/dispatch helpers
#include "ast.h"
#include "bytecode.h"
#include "compiler_support.h"
#include "debugger.h"
#include "int_overflow.h"
#include "parser_api.h"
#include "runtime.h"
#ifndef DISABLE_JIT
#include "jit_helpers.h"
#include "jit_tls.h"
#endif
#if !defined(DISABLE_JIT) && !defined(NARI_AOT_NO_INTERPRETER)
#include "runtime/session.h"
#include "trace_jit.h"
#endif
#include <algorithm>
#include <cassert>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>

// returns the number of nested FFI callback frames currently active on this thread.
extern "C" int ffi_reentry_depth();

namespace nari {
namespace bytecode {

#ifdef NARI_AOT_NO_INTERPRETER
Value aot_call_function_value(void *ctx, const Value &func_val, const std::vector<Value> &args, const Value *receiver) {
    return static_cast<VM *>(ctx)->call_function_value_sync(func_val, args, receiver);
}

Value aot_call_function_value_span(void *ctx, const Value &func_val, const Value *args, size_t argc, const Value *receiver) {
    return static_cast<VM *>(ctx)->call_function_value_span(func_val, args, argc, receiver);
}

Value aot_get_global(void *ctx, const std::string &name) {
    return static_cast<VM *>(ctx)->get_global(name);
}
#endif

#ifndef DISABLE_JIT
static NARI_ALWAYS_INLINE Value run_jit_fast_sync(
    VM &vm,
    FunctionMeta *fast_func,
    void (*fast_compiled)(VM *),
    const Value *args,
    size_t argc,
    const Value *receiver,
    CallFrame *saved_frame_end,
    Value *saved_stack_end,
    size_t saved_frame_depth,
    size_t saved_stack_size
) {
    const size_t locals_needed = fast_func->num_locals();
    Value *dst = saved_stack_end;
    const size_t arg_fill = argc < locals_needed ? argc : locals_needed;
    for (size_t i = 0; i < arg_fill; i++) {
        dst[i] = args[i];
    }
    if (arg_fill < locals_needed) {
        for (size_t i = arg_fill; i < locals_needed; i++) {
            dst[i] = Value::none();
        }
    }
    vm.stack.storage_end = dst + locals_needed;
    CallFrame &frame = vm.push_jit_frame(fast_func, saved_stack_size, Value::none());
    if (receiver) {
        frame.receiver = *receiver;
    }
    auto *prev_captures = vm.jit_captures_raw;
    vm.jit_captures_raw = nullptr;
    vm.jit_call_depth++;
    fast_compiled(&vm);
    vm.jit_call_depth--;
    vm.jit_captures_raw = prev_captures;
    if (NARI_UNLIKELY(vm.frames.storage_end > saved_frame_end)) {
        vm.drain_to_depth(saved_frame_depth);
    }
    if (NARI_UNLIKELY(vm.jit_bail)) {
        return Value::none();
    }
    return (vm.stack.storage_end > saved_stack_end) ? *--vm.stack.storage_end : Value::none();
}
#endif

Value VM::call_function_value_sync(const Value &func_val, const std::vector<Value> &args, const Value *receiver) {
    return call_function_value_span(func_val, args.data(), args.size(), receiver);
}

Value VM::call_function_value_span(const Value &func_val, const Value *args, size_t argc, const Value *receiver) {
    if (!func_val.is_function()) {
        return Value::none();
    }
    const auto &fn = func_val.get_function();

    if (fn.variant_id) {
#ifdef NARI_AOT_NO_INTERPRETER
        if (aot_make_variant) {
            return Value::from_raw(aot_make_variant(this, fn.variant_id, args, argc));
        }
        return Value::none();
#else
        return runtime->make_variant_value(fn.variant_id, args, argc);
#endif
    }
    if (fn.variant_method_fn) {
        return fn.variant_method_fn(this, fn.variant_method_id, receiver ? *receiver : Value::none(), args, argc);
    }

    // Resolve the bytecode function index
    // this runs on every trap invocation so we cache the resolved index on the FunctionData to avoid re-hashing
    uint32_t func_idx;
    if (fn.jit_func_idx >= 0) {
        func_idx = static_cast<uint32_t>(fn.jit_func_idx);
    } else {
        if (!lookup_function_index(fn.name, func_idx)) {
            return Value::none();
        }
        fn.jit_func_idx = static_cast<int32_t>(func_idx);
    }

    CallFrame *saved_frame_end = frames.storage_end;
    Value *saved_stack_end = stack.storage_end;

#ifndef DISABLE_JIT
    // Fast path for non-closure, non-rest JIT-compiled callbacks/traps (e.g. proxy/delegate traps):
    // skips TempRootScope, std::vector arg staging, frames.size() division, and resolve_jit_method lookup.
    FunctionMeta *fast_func = &chunk->functions[func_idx];
    auto fast_compiled = fast_func->jit_entry;
#if !defined(NARI_AOT_NO_INTERPRETER)
    if (NARI_UNLIKELY(fast_compiled == nullptr) && jit_session) {
        fast_compiled = jit_session->method_entry(func_idx);
        if (fast_compiled != nullptr) {
            fast_func->jit_entry = fast_compiled;
        }
    }
#endif
    if (NARI_LIKELY(
            fast_compiled != nullptr && (!fn.captures || fn.captures->empty()) && fast_func->rest_param_index < 0 && !receiver && !gdb_nari_active &&
            ::ffi_reentry_depth() == 0 && saved_frame_end < frames.storage_begin + MAX_CALL_DEPTH &&
            saved_stack_end + fast_func->num_locals() <= stack.storage_capacity
        )) {
        return run_jit_fast_sync(
            *this,
            fast_func,
            fast_compiled,
            args,
            argc,
            nullptr,
            saved_frame_end,
            saved_stack_end,
            static_cast<size_t>(saved_frame_end - frames.storage_begin),
            static_cast<size_t>(saved_stack_end - stack.storage_begin)
        );
    }
#endif
    size_t saved_frame_depth = static_cast<size_t>(saved_frame_end - frames.storage_begin);
    size_t saved_stack_size = static_cast<size_t>(saved_stack_end - stack.storage_begin);

    TempRootScope root_scope(*this);
    root_scope.add(&func_val);
    if (receiver) {
        root_scope.add(receiver);
    }

    // Pass the closure's captures so the frame owns them before the body runs.
    call_user_function_span(func_idx, args, argc, fn.captures, receiver);

    // Execute instructions until this function returns
    drain_to_depth(saved_frame_depth);

    Value result = Value::none();
    if (stack.size() > saved_stack_size) {
        result = pop();
    }

    return result;
}

Value VM::call_class_function_sync(uint32_t func_idx, const Value *args, size_t argc, const Value *receiver) {
    CallFrame *saved_frame_end = frames.storage_end;
    Value *saved_stack_end = stack.storage_end;
    size_t saved_frame_depth = frames.size();
    size_t saved_stack_size = stack.size();

#ifndef DISABLE_JIT
    FunctionMeta *fast_func = &chunk->functions[func_idx];
    auto fast_compiled = fast_func->jit_entry;
    if (NARI_LIKELY(
            fast_compiled != nullptr && fast_func->rest_param_index < 0 && !gdb_nari_active && ::ffi_reentry_depth() == 0 &&
            saved_frame_depth < MAX_CALL_DEPTH && saved_stack_size + fast_func->num_locals() <= stack.capacity()
        )) {
        return run_jit_fast_sync(*this, fast_func, fast_compiled, args, argc, receiver, saved_frame_end, saved_stack_end, saved_frame_depth, saved_stack_size);
    }
#endif

    // NOTE: a JIT-compiled callee runs inline and never pushes a frame, so the drain loop
    // below is naturally skipped in that case -- same contract as call_function_value_span.
    call_user_function_span(func_idx, args, argc, {}, receiver);

    drain_to_depth(saved_frame_depth);

    Value result = Value::none();
    if (stack.size() > saved_stack_size) {
        result = pop();
    }

    return result;
}

bool VM::dispatch_throw(Value error) {
    // capture the call stack now, before any frame unwinding, so it can be printed if the exception turns out to be
    // uncaught.
    NariVec<std::string> trace;
    trace.reserve(frames.size());
    for (int fi = static_cast<int>(frames.size()) - 1; fi >= 0; fi--) {
        const CallFrame &frame = frames[fi];
        if (!frame.function) {
            continue;
        }
        const std::string displayed_name = frame.function->display_name();
        const std::string &fn_name = (displayed_name.empty() || displayed_name == "<main>") ? "<top level>" : displayed_name;
        size_t pc_offset = 0;
#ifndef NARI_AOT_NO_INTERPRETER
        if (!frame.function->code.empty() && frame.ip) {
            pc_offset = static_cast<size_t>(frame.ip - frame.function->code.data());
            // if ip points one byte past the last consumed byte, back off by 1.
            if (pc_offset > 0) {
                pc_offset--;
            }
        }
#endif
        int src_line = frame.function->resolve_line(pc_offset);
        const std::string src_file = frame.function->source_file_for_pc(chunk->strings, pc_offset);
        std::string entry = "  at " + fn_name;
        if (!src_file.empty()) {
            entry += " (" + src_file;
            if (src_line > 0) {
                entry += ":" + std::to_string(src_line);
            }
            entry += ")";
        }
        trace.push_back(std::move(entry));
    }
#ifndef NARI_AOT_NO_INTERPRETER
    while (!try_stack.empty()) {
        TryHandler handler = try_stack.back();
        try_stack.pop_back();

        // basic check for a stale handler, we obviously can't target a frame that no longer exists
        if (handler.frame_depth > frames.size()) {
            fprintf(stderr, "warning: discarding stale try handler (frame_depth=%zu, size=%zu)\n", handler.frame_depth, frames.size());
            continue;
        }

        // unwind call frames back to the frame that installed the handler.
        while (frames.size() > handler.frame_depth) {
            size_t slot_base = current_frame().slot_base;
            frames.pop_back();
            if (!frames.empty()) {
                stack.resize(slot_base);
            }
        }

        // after unwinding, we must have at least one frame to land in.
        if (frames.empty()) {
            fprintf(stderr, "warning: try handler left no call frame; treating as uncaught!\n");
            break;
        }

        // stack_depth must not exceed the current unwound stack size, and we can't grow it here
        if (handler.stack_depth > stack.size()) {
            fprintf(stderr, "warning: try handler stack_depth=%zu > stack.size()=%zu; clamping\n", handler.stack_depth, stack.size());
            handler.stack_depth = stack.size();
        }
        stack.resize(handler.stack_depth);

        // catch_ip must be a valid offset inside the current function
        FunctionMeta *fn = current_function();
        if (!fn || fn->code.empty() || handler.catch_ip >= fn->code.size()) {
            fprintf(stderr, "warning: try handler catch_ip=%zu out of range (code.size()=%zu)\n", handler.catch_ip, fn ? fn->code.size() : 0);
            break;
        }

        // push error value for the catch block and then jump to the handler.
        VM::push(error);
        ip() = fn->code.data() + handler.catch_ip;
        return true; // caught
    }

    // flush any remaining stale handlers so they cannot cause issues for a top level panic
    try_stack.clear();
#endif

#ifdef NARI_AOT_NO_INTERPRETER
    std::string panic_text = error.to_string();
    fprintf(stderr, "panic: %s\n", panic_text.c_str());
#else
    last_runtime_error = error.to_string();
    fprintf(stderr, "panic: %s\n", last_runtime_error.c_str());
#endif
    for (const auto &entry : trace) {
        fprintf(stderr, "%s\n", entry.c_str());
    }
    has_error = true;
    return false;
}

void VM::runtime_panic(Value error) {
    // Runtime panics are fatal even inside script try/catch blocks.
#ifndef NARI_AOT_NO_INTERPRETER
    try_stack.clear();
#endif
    dispatch_throw(std::move(error));
}

#ifdef NARI_AOT_NO_INTERPRETER
void VM::register_aot_enum_constructors() {
    runtime->build_variant_descriptors();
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
                    fields.push_back(tf.name);
                }
            } else if (variant.is_tuple()) {
                kind = variant.tuple_fields.size() == 1 ? 1 : 2;
            }
            uint16_t desc_id = runtime->find_or_create_variant_descriptor(enum_name, variant.name, kind, fields);
            Value ctor = Value::make_function(variant.name);
            ctor.get_function().variant_id = desc_id;
            globals[enum_name + "::" + variant.name] = ctor;
            globals[variant.name] = ctor;
        }
    }
}
#endif

void VM::register_chunk_functions(size_t from) {
    if (from == 0) {
#ifdef NARI_AOT_NO_INTERPRETER
        if (aot_register_enums) {
            aot_register_enums(this);
        }
#else
        runtime->build_variant_descriptors();
#endif
    }
    for (size_t i = from; i < chunk->functions.size(); i++) {
        FunctionMeta &fmeta = chunk->functions[i];
        fmeta.self_idx = static_cast<uint32_t>(i);
#ifndef NARI_AOT_NO_INTERPRETER
        if (!fmeta.code.empty()) {
            auto cls = jit_classify_inline(fmeta);
            fmeta.jit_inline_kind = cls.kind;
            fmeta.jit_inline_imm = cls.imm;
        }
#endif
        const std::string &name = fmeta.name;
#ifndef NARI_AOT_NO_INTERPRETER
        if (name != "<main>" && !name.empty() && !fmeta.variant_name.empty()) {
            // Enum ctor: register a native variant constructor instead of
            // the generated AST function (which stays in the chunk, unused).
            uint16_t desc_id =
                runtime->find_or_create_variant_descriptor(fmeta.enum_name, fmeta.variant_name, fmeta.variant_payload_kind, fmeta.variant_struct_fields);
            Value ctor = Value::make_function(fmeta.variant_name);
            ctor.get_function().variant_id = desc_id;
            // Scoped constructor: Enum::Variant always resolves unambiguously.
            globals[name] = ctor;
            // Legacy unscoped constructor name (Ok, Err, Some, None, ...).
            // If two enums share a variant name the unscoped alias is
            // inherently ambiguous; scoped references remain distinct.
            globals[fmeta.variant_name] = ctor;
            if (std::string_view alias = strip_module_export_prefix(name); !alias.empty()) {
                globals[std::string(alias)] = ctor;
            }
            continue;
        }
#endif
        if (name != "<main>" && !name.empty()) {
#ifndef NARI_AOT_NO_INTERPRETER
            func_indices[name] = i;
#endif
            // also register as global so OP_LOAD_GLOBAL can find them
            Value &slot = globals[name];
            slot = Value::make_function(name);
            // Populate JIT metadata now so the trace JIT can inline calls to these functions without aborting the trace
            FunctionData &fd = slot.get_function();
            fd.jit_func_idx = i;
            fd.jit_locals_count = fmeta.num_locals();
            fd.jit_meta = &fmeta;
            fd.jit_param_count = static_cast<uint8_t>(fmeta.param_count);
            fd.jit_rest_param_index = static_cast<int8_t>(fmeta.rest_param_index);

            fd.jit_inline_kind = fmeta.jit_inline_kind;
            fd.jit_inline_imm = fmeta.jit_inline_imm;

            if (std::string_view alias = strip_module_export_prefix(name); !alias.empty()) {
                const Value alias_value = slot;
                globals[std::string(alias)] = alias_value; // copy with all metadata intact
            }
        }
    }
}

// Backs the eval() builtin: compile into the live chunk, register the new names so
// calls (and later evals) resolve them, run any eval'd module top-levels, then the entry.
#ifndef NARI_AOT_NO_INTERPRETER
#if defined(NARI_BYTECODE_ONLY)
Value VM::eval_compile_run(const FuncList &, const std::string &) {
    return Value::none();
}
#else
Value VM::eval_compile_run(const FuncList &funcs, const std::string &entry_name) {
    if (!chunk) {
        return Value::none();
    }
    const size_t first_new = chunk->functions.size();
    AppendedCode added = compile_bytecode_append(chunk, funcs, entry_name);
    if (!added.ok) {
        return Value::none();
    }
    register_chunk_functions(first_new);
    chunk->const_string_cache.resize(chunk->strings.size(), Value::none());
    rebuild_global_cache();

    for (uint32_t idx : added.toplevel_idxs) {
        call_class_function_sync(idx, nullptr, 0, nullptr);
    }
    if (!added.toplevel_idxs.empty()) {
        rebuild_global_cache();
    }
    if (added.entry_idx == UINT32_MAX) {
        return Value::none(); // declarations only
    }
    return call_class_function_sync(added.entry_idx, nullptr, 0, nullptr);
}
#endif

void VM::reset_execution_state() {
    frames.clear();
    stack.clear();
    try_stack.clear();
    current_instance = nullptr;
    current_class_name.clear();
    has_error = false;
    entry_result = Value::none();
    entry_result_set = false;
    jit_call_depth = 0;
#ifndef DISABLE_JIT
    set_jit_captures_raw(nullptr);
    jit_bail = false;
#endif
    overflow_jmp = nullptr;
}

// Runs one REPL line in this live VM.
// A panics leaves the VM reset and ready for the next line
bool VM::run_repl_line(const FuncList &funcs) {
    reset_execution_state();
    const int jmp_val = run_with_recovery(false, [&] { eval_compile_run(funcs, ""); });
    if (jmp_val == 1) {
        reset_execution_state();
        return false;
    }
    if (jmp_val == 3) {
        reset_execution_state();
        return true;
    }
    // jmp_val 2/4: error unwound to here. The line is done either way.
    const bool ok = !has_error && !Runtime::g_runtime_error_occurred.load();
    if (!ok) {
        reset_execution_state();
    }
    return ok;
}
#endif

} // namespace bytecode
} // namespace nari
