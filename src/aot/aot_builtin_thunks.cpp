// Per-builtin C thunks for interpreter-free AOT binaries.
// Compiled with -ffunction-sections so --gc-sections drops every unused builtin
#include "aot/aot_abi.h"
#include "runtime.h"

struct NariAotBuiltinAccess {
#define DEFINE_AOT_GLOBAL_ACCESS(bname, method)                                                                                                                \
    static uint64_t bg_##method(void *rt, void *argv, uint64_t argc, const void *call) {                                                                       \
        return static_cast<ScriptRuntime *>(rt)                                                                                                                \
            ->method(static_cast<Value *>(argv), static_cast<size_t>(argc), static_cast<const nari::CallExpr *>(call))                                         \
            .raw_bits();                                                                                                                                       \
    }
#define DEFINE_AOT_METHOD_ACCESS(bname, method)                                                                                                                \
    static uint64_t bm_##method(void *rt, void *argv, uint64_t argc, const void *call) {                                                                       \
        return static_cast<ScriptRuntime *>(rt)                                                                                                                \
            ->method(static_cast<Value *>(argv), static_cast<size_t>(argc), static_cast<const nari::CallExpr *>(call))                                         \
            .raw_bits();                                                                                                                                       \
    }
#define DEFINE_AOT_INTERNAL_ACCESS(bname, method)                                                                                                              \
    static uint64_t bi_##method(void *rt, void *argv, uint64_t argc, const void *call) {                                                                       \
        return static_cast<ScriptRuntime *>(rt)                                                                                                                \
            ->method(static_cast<Value *>(argv), static_cast<size_t>(argc), static_cast<const nari::CallExpr *>(call))                                         \
            .raw_bits();                                                                                                                                       \
    }

    BUILTIN_FUNCTIONS(DEFINE_AOT_GLOBAL_ACCESS)
    METHOD_ONLY_BUILTINS(DEFINE_AOT_METHOD_ACCESS)
    INTERNAL_BUILTIN_ALL_LISTS(DEFINE_AOT_INTERNAL_ACCESS)
};

#define DEFINE_AOT_GLOBAL_THUNK(bname, method)                                                                                                                 \
    extern "C" uint64_t nari_aot_bg_##method(void *rt, void *argv, uint64_t argc, const void *call) {                                                          \
        return NariAotBuiltinAccess::bg_##method(rt, argv, argc, call);                                                                                        \
    }

#define DEFINE_AOT_METHOD_THUNK(bname, method)                                                                                                                 \
    extern "C" uint64_t nari_aot_bm_##method(void *rt, void *argv, uint64_t argc, const void *call) {                                                          \
        return NariAotBuiltinAccess::bm_##method(rt, argv, argc, call);                                                                                        \
    }

#define DEFINE_AOT_INTERNAL_THUNK(bname, method)                                                                                                               \
    extern "C" uint64_t nari_aot_bi_##method(void *rt, void *argv, uint64_t argc, const void *call) {                                                          \
        return NariAotBuiltinAccess::bi_##method(rt, argv, argc, call);                                                                                        \
    }

BUILTIN_FUNCTIONS(DEFINE_AOT_GLOBAL_THUNK)
METHOD_ONLY_BUILTINS(DEFINE_AOT_METHOD_THUNK)
INTERNAL_BUILTIN_ALL_LISTS(DEFINE_AOT_INTERNAL_THUNK)
