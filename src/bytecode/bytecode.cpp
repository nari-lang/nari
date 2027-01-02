#include "bytecode.h"
#include "ast.h"
#include "compiler_support.h"
#include "debugger.h"
#include "gdb_bridge.h"
#include "int_overflow.h"
#include "parser_api.h"
#include "runtime.h"
#if !defined(DISABLE_JIT) && !defined(NARI_AOT_NO_INTERPRETER)
#include "jit/runtime/session.h"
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
void aot_collect_vm_roots(void *ctx, NariVec<const Value *> &roots) {
    VM *self = static_cast<VM *>(ctx);
    for (const auto &[key, val] : self->globals) {
        (void)key;
        roots.push_back(&val);
    }
    for (const auto &val : self->stack) {
        roots.push_back(&val);
    }
    for (const auto &[key, val] : self->builtins) {
        (void)key;
        roots.push_back(&val);
    }
    for (const auto &val : self->internal_builtins) {
        roots.push_back(&val);
    }
    if (self->chunk) {
        for (size_t i = 0; i < self->chunk->const_string_cache.size(); i++) {
            if (!self->chunk->const_string_cache[i].is_none()) {
                roots.push_back(&self->chunk->const_string_cache[i]);
            }
        }
    }
    // prevent cycle-collector from freeing objects the cache points to
    for (size_t i = 0; i < self->global_cache.size(); i++) {
        if (self->global_cache_valid[i]) {
            roots.push_back(&self->global_cache[i]);
        }
    }
    // root captures, receivers, and open upvalues in all active call frames
    for (const auto &frame : self->frames) {
        if (!frame.closure_root.is_none()) {
            roots.push_back(&frame.closure_root);
        }
        if (!frame.receiver.is_none()) {
            roots.push_back(&frame.receiver);
        }
        if (frame.captures) {
            for (const auto &cell : *frame.captures) {
                if (cell) {
                    roots.push_back(cell.get());
                }
            }
        }
        if (frame.inline_upvalue) {
            roots.push_back(frame.inline_upvalue.get());
        }
        if (frame.open_upvalues) {
            for (const auto &[idx, cell] : *frame.open_upvalues) {
                (void)idx;
                if (cell) {
                    roots.push_back(cell.get());
                }
            }
        }
    }
    if (self->jit_captures_raw) {
        for (const auto &cell : *self->jit_captures_raw) {
            if (cell) {
                roots.push_back(cell.get());
            }
        }
    }
    // C++ temporaries held across nested execution
    for (const Value *root : self->gc_temp_roots) {
        if (root) {
            roots.push_back(root);
        }
    }
}
#endif

#ifdef NARI_AOT_NO_INTERPRETER
VM *VM::create_minimal(int argc, char **argv) {
    (void)argc;
    (void)argv;
    auto *vm = static_cast<VM *>(std::calloc(1, sizeof(VM)));
    if (!vm) {
        std::abort();
    }
    // Minimal entry only touches stack, frames, and string constants.
    static constexpr size_t kMinimalStackCap = 131072;
    static uint64_t minimal_stack[kMinimalStackCap];
    auto *stack = reinterpret_cast<Value *>(minimal_stack);
    const Value none = Value::none();
    for (size_t i = 0; i < kMinimalStackCap; ++i) {
        stack[i] = none;
    }
    vm->stack.storage_begin = stack;
    vm->stack.storage_end = stack;
    vm->stack.storage_capacity = stack + kMinimalStackCap;
    return vm;
}
#endif

VM::VM(int argc, char **argv, bool enable_jit)
    : chunk(nullptr),
#if defined(NARI_BYTECODE_ONLY) || defined(NARI_AOT_NO_INTERPRETER)
      gdb_nari_active(false) {
#else
      gdb_nari_active(gdb_nari_functions_enabled()) {
#endif
#ifndef NARI_AOT_NO_INTERPRETER
#ifdef NARI_MCU
    // smaller reserve given less memory on MCUs
    stack.reserve(256);
    frames.reserve(16);
#else
    stack.reserve(1024);
    frames.reserve(128);
#endif
#endif

    // register GC roots
#ifdef NARI_AOT_NO_INTERPRETER
    runtime = new ScriptRuntime(argc, argv);
    runtime->aot_vm_ctx = this;
#else
    runtime = std::make_unique<ScriptRuntime>(argc, argv);
    runtime->external_gc_roots_provider = [&](NariVec<const Value *> &roots) {
        for (const auto &[key, val] : globals) {
            roots.push_back(&val);
        }
        for (const auto &val : stack) {
            roots.push_back(&val);
        }
        for (const auto &[key, val] : builtins) {
            roots.push_back(&val);
        }
        for (const auto &val : internal_builtins) {
            roots.push_back(&val);
        }
        if (chunk) {
            for (size_t i = 0; i < chunk->const_string_cache.size(); i++) {
                if (!chunk->const_string_cache[i].is_none()) {
                    roots.push_back(&chunk->const_string_cache[i]);
                }
            }
        }
        // prevent cycle-collector from freeing objects the cache points to
        for (size_t i = 0; i < global_cache.size(); i++) {
            if (global_cache_valid[i]) {
                roots.push_back(&global_cache[i]);
            }
        }
        // root captures, receivers, and open upvalues in all active call frames
        for (const auto &frame : frames) {
            if (!frame.closure_root.is_none()) {
                roots.push_back(&frame.closure_root);
            }
            if (!frame.receiver.is_none()) {
                roots.push_back(&frame.receiver);
            }
            if (frame.captures) {
                for (const auto &cell : *frame.captures) {
                    if (cell) {
                        roots.push_back(cell.get());
                    }
                }
            }
            if (frame.inline_upvalue) {
                roots.push_back(frame.inline_upvalue.get());
            }
            if (frame.open_upvalues) {
                for (const auto &[idx, cell] : *frame.open_upvalues) {
                    if (cell) {
                        roots.push_back(cell.get());
                    }
                }
            }
        }
        if (jit_captures_raw) {
            for (const auto &cell : *jit_captures_raw) {
                if (cell) {
                    roots.push_back(cell.get());
                }
            }
        }
        // C++ temporaries held across nested execution
        for (const Value *root : gc_temp_roots) {
            if (root) {
                roots.push_back(root);
            }
        }
    };
#endif

#ifndef NARI_AOT_NO_INTERPRETER
    register_all_builtins();
#endif
    make_object_ic_data = make_object_ic;
    aot_shutdown_flag = reinterpret_cast<const uint8_t *>(&Runtime::g_shutdown_requested);
    aot_gc_trigger = reinterpret_cast<const uint8_t *>(GarbageCollector::instance().trigger_collection_ptr());

#if !defined(DISABLE_JIT) && !defined(NARI_AOT_NO_INTERPRETER)
    if (enable_jit) {
        jit_session = jit::create_session();
    }
#else
    (void)enable_jit;
#endif

#ifdef NARI_MCU
    // collect more aggressively to keep heap pressure low
    GarbageCollector::instance().set_collection_threshold(100);
#endif
}

} // namespace bytecode
} // namespace nari
