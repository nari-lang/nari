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

Value VM::call_function_value_sync(const Value &func_val, const std::vector<Value> &args, const Value *receiver) {
    return call_function_value_span(func_val, args.data(), args.size(), receiver);
}

Value VM::call_function_value_span(const Value &func_val, const Value *args, size_t argc, const Value *receiver) {
    if (!func_val.is_function()) {
        return Value::none();
    }
    const auto &fn = func_val.get_function();

    if (fn.variant_id) {
        return runtime->make_variant_value(fn.variant_id, args, argc);
    }

    // Resolve the bytecode function index
    // this runs on every trap invocation so we cache the resolved index on the FunctionData to avoid re-hashing
    uint32_t func_idx;
    if (fn.jit_func_idx >= 0) {
        func_idx = static_cast<uint32_t>(fn.jit_func_idx);
    } else {
        auto it = func_indices.find(fn.name);
        if (it == func_indices.end()) {
            return Value::none();
        }
        fn.jit_func_idx = static_cast<int32_t>(it->second);
        func_idx = it->second;
    }

    CallFrame *saved_frame_end = frames.storage_end;
    Value *saved_stack_end = stack.storage_end;

#ifndef DISABLE_JIT
    // Fast path for non-closure, non-rest JIT-compiled callbacks/traps (e.g. proxy/delegate traps):
    // skips TempRootScope, std::vector arg staging, frames.size() division, and resolve_jit_method lookup.
    FunctionMeta *fast_func = &chunk->functions[func_idx];
    auto fast_compiled = fast_func->jit_entry;
    if (NARI_UNLIKELY(fast_compiled == nullptr) && jit_session) {
        fast_compiled = jit_session->method_entry(func_idx);
        if (fast_compiled != nullptr) {
            fast_func->jit_entry = fast_compiled;
        }
    }
    if (NARI_LIKELY(
            fast_compiled != nullptr && (!fn.captures || fn.captures->empty()) && fast_func->rest_param_index < 0 && !receiver && !gdb_nari_active &&
            ::ffi_reentry_depth() == 0 && saved_frame_end < frames.storage_begin + MAX_CALL_DEPTH
        )) {
        const size_t locals_needed = fast_func->var_names.size();
        if (NARI_LIKELY(saved_stack_end + locals_needed <= stack.storage_capacity)) {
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
            stack.storage_end = dst + locals_needed;
            push_jit_frame(fast_func, static_cast<size_t>(saved_stack_end - stack.storage_begin), Value::none());
            auto *prev_captures = jit_captures_raw;
            jit_captures_raw = nullptr;
            jit_call_depth++;
            fast_compiled(this);
            jit_call_depth--;
            jit_captures_raw = prev_captures;
            if (NARI_UNLIKELY(frames.storage_end > saved_frame_end)) {
                while (frames.storage_end > saved_frame_end) {
                    if (!execute_instruction()) {
                        break;
                    }
                }
            }
            if (NARI_UNLIKELY(jit_bail)) {
                return Value::none();
            }
            return (stack.storage_end > saved_stack_end) ? *--stack.storage_end : Value::none();
        }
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
    while (frames.size() > saved_frame_depth) {
        if (!execute_instruction()) {
            break;
        }
    }

    Value result = Value::none();
    if (stack.size() > saved_stack_size) {
        result = pop();
    }

    return result;
}

Value VM::call_class_function_sync(uint32_t func_idx, const Value *args, size_t argc, const Value *receiver) {
    size_t saved_frame_depth = frames.size();
    size_t saved_stack_size = stack.size();

#ifndef DISABLE_JIT
    FunctionMeta *fast_func = &chunk->functions[func_idx];
    auto fast_compiled = fast_func->jit_entry;
    if (NARI_LIKELY(
            fast_compiled != nullptr && fast_func->rest_param_index < 0 && !gdb_nari_active && ::ffi_reentry_depth() == 0 && saved_frame_depth < MAX_CALL_DEPTH
        )) {
        const size_t locals_needed = fast_func->var_names.size();
        if (NARI_LIKELY(saved_stack_size + locals_needed <= stack.capacity())) {
            Value *dst = stack.storage_end;
            const size_t arg_fill = argc < locals_needed ? argc : locals_needed;
            for (size_t i = 0; i < arg_fill; i++) {
                dst[i] = args[i];
            }
            if (arg_fill < locals_needed) {
                for (size_t i = arg_fill; i < locals_needed; i++) {
                    dst[i] = Value::none();
                }
            }
            stack.storage_end = dst + locals_needed;
            CallFrame &frame = push_jit_frame(fast_func, saved_stack_size, Value::none());
            if (receiver) {
                frame.receiver = *receiver;
            }
            auto *prev_captures = jit_captures_raw;
            jit_captures_raw = nullptr;
            jit_call_depth++;
            fast_compiled(this);
            jit_call_depth--;
            jit_captures_raw = prev_captures;
            if (NARI_UNLIKELY(frames.size() > saved_frame_depth)) {
                while (frames.size() > saved_frame_depth) {
                    if (!execute_instruction()) {
                        break;
                    }
                }
            }
            if (NARI_UNLIKELY(jit_bail)) {
                // Error dispatched while frames were at/below our entry depth
                return Value::none();
            }
            return stack.size() > saved_stack_size ? pop() : Value::none();
        }
    }
#endif

    // NOTE: a JIT-compiled callee runs inline and never pushes a frame, so the drain loop
    // below is naturally skipped in that case -- same contract as call_function_value_span.
    call_user_function_span(func_idx, args, argc, {}, receiver);

    while (frames.size() > saved_frame_depth) {
        if (!execute_instruction()) {
            break;
        }
    }

    Value result = Value::none();
    if (stack.size() > saved_stack_size) {
        result = pop();
    }

    return result;
}

bool VM::dispatch_throw(Value error) {
    // capture the call stack now, before any frame unwinding, so it can be printed if the exception turns out to be
    // uncaught.
    std::vector<std::string> trace;
    trace.reserve(frames.size());
    for (int fi = static_cast<int>(frames.size()) - 1; fi >= 0; fi--) {
        const CallFrame &frame = frames[fi];
        if (!frame.function) {
            continue;
        }
        const std::string displayed_name = frame.function->display_name();
        const std::string &fn_name = (displayed_name.empty() || displayed_name == "<main>") ? "<top level>" : displayed_name;
        size_t pc_offset = static_cast<size_t>((frame.ip - frame.function->code.data()));
        // if ip points one byte past the last consumed byte, back off by 1.
        if (pc_offset > 0) {
            pc_offset--;
        }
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
        if (!fn || handler.catch_ip >= fn->code.size()) {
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

    last_runtime_error = error.to_string();
    fprintf(stderr, "panic: %s\n", last_runtime_error.c_str());
    for (const auto &entry : trace) {
        fprintf(stderr, "%s\n", entry.c_str());
    }
    has_error = true;
    return false;
}

void VM::runtime_panic(Value error) {
    // Runtime panics are fatal even inside script try/catch blocks.
    try_stack.clear();
    dispatch_throw(std::move(error));
}

void VM::register_chunk_functions(size_t from) {
    if (from == 0) {
        runtime->build_variant_descriptors();
    }
    constexpr const char *export_prefix = "__module_export_";
    constexpr size_t export_prefix_len = sizeof("__module_export_") - 1;
    for (size_t i = from; i < chunk->functions.size(); i++) {
        FunctionMeta &fmeta = chunk->functions[i];
        fmeta.self_idx = static_cast<uint32_t>(i);
        auto cls = jit_classify_inline(fmeta);
        fmeta.jit_inline_kind = cls.kind;
        fmeta.jit_inline_imm = cls.imm;
        const std::string &name = fmeta.name;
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
            if (starts_with(name, export_prefix)) {
                size_t i = export_prefix_len;
                while (i < name.size() && name[i] >= '0' && name[i] <= '9') {
                    ++i;
                }
                if (i > export_prefix_len && name.compare(i, 2, "__") == 0 && i + 2 < name.size()) {
                    globals[name.substr(i + 2)] = ctor;
                }
            }
            continue;
        }
        if (name != "<main>" && !name.empty()) {
            func_indices[name] = i;
            // also register as global so OP_LOAD_GLOBAL can find them
            globals[name] = Value::make_function(name);
            // Populate JIT metadata now so the trace JIT can inline calls to these functions without aborting the trace
            FunctionData &fd = globals[name].get_function();
            fd.jit_func_idx = i;
            fd.jit_locals_count = fmeta.var_names.size();
            fd.jit_meta = &fmeta;
            fd.jit_param_count = static_cast<uint8_t>(fmeta.param_count);
            fd.jit_rest_param_index = static_cast<int8_t>(fmeta.rest_param_index);

            fd.jit_inline_kind = fmeta.jit_inline_kind;
            fd.jit_inline_imm = fmeta.jit_inline_imm;

            if (starts_with(name, export_prefix)) {
                size_t i = export_prefix_len;
                while (i < name.size() && name[i] >= '0' && name[i] <= '9') {
                    ++i;
                }
                if (i > export_prefix_len && name.compare(i, 2, "__") == 0 && i + 2 < name.size()) {
                    globals[name.substr(i + 2)] = globals[name]; // copy with all metadata intact
                }
            }
        }
    }
}

// Backs the eval() builtin: compile into the live chunk, register the new names so
// calls (and later evals) resolve them, run any eval'd module top-levels, then the entry.
#ifdef NARI_BYTECODE_ONLY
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
    std::jmp_buf buf;
    jmp_buf *saved_jmp = overflow_jmp;
    overflow_jmp = &buf;
    const GcRootSnapshot saved_gc_roots = snapshot_gc_roots();
    const int jmp_val = setjmp(buf);
    if (jmp_val != 0) {
        jit_call_depth = 0;
#ifndef DISABLE_JIT
        set_jit_captures_raw(nullptr);
#endif
        restore_gc_roots(saved_gc_roots);
    }
    if (jmp_val == 1) {
        overflow_jmp = saved_jmp;
        reset_execution_state();
        return false;
    }
    if (jmp_val == 3) {
        overflow_jmp = saved_jmp;
        reset_execution_state();
        return true;
    }
    if (jmp_val == 0) {
        eval_compile_run(funcs, "");
    }
    // jmp_val 2/4: error unwound to here. The line is done either way.
    overflow_jmp = saved_jmp;
    const bool ok = !has_error && !Runtime::g_runtime_error_occurred.load();
    if (!ok) {
        reset_execution_state();
    }
    return ok;
}

} // namespace bytecode
} // namespace nari
