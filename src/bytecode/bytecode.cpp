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

VM::VM(int argc, char **argv, bool enable_jit)
    : chunk(nullptr),
#ifdef NARI_BYTECODE_ONLY
      gdb_nari_active(false) {
#else
      gdb_nari_active(gdb_nari_functions_enabled()) {
#endif
#ifdef NARI_MCU
    // smaller reserve given less memory on MCUs
    stack.reserve(256);
    frames.reserve(16);
#else
    stack.reserve(1024);
    frames.reserve(128);
#endif

    runtime = std::make_unique<ScriptRuntime>(argc, argv);

    // register GC roots
#ifdef NARI_AOT_NO_INTERPRETER
    runtime->external_gc_roots_provider = {
        +[](void *ctx, std::vector<const Value *> &roots) {
            VM *self = static_cast<VM *>(ctx);
            for (const auto &[key, val] : self->globals) {
                roots.push_back(&val);
            }
            for (const auto &val : self->stack) {
                roots.push_back(&val);
            }
            for (const auto &[key, val] : self->builtins) {
                roots.push_back(&val);
            }
            for (const auto &val : self->internal_builtins) {
                roots.push_back(&val);
            }
            if (self->chunk) {
                for (size_t i = 0; i < self->chunk->const_string_cache.size() && i < self->chunk->const_string_valid.size(); i++) {
                    if (self->chunk->const_string_valid[i]) {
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
        },
        this
    };
#else
    runtime->external_gc_roots_provider = [&](std::vector<const Value *> &roots) {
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
            for (size_t i = 0; i < chunk->const_string_cache.size() && i < chunk->const_string_valid.size(); i++) {
                if (chunk->const_string_valid[i]) {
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

    register_all_builtins();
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
