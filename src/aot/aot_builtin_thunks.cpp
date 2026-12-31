// per-builtin C thunks for interpreter-free AOT binaries
#include "aot/aot_abi.h"
#include "runtime.h"

struct NariAotBuiltinAccess {
#define DEFINE_AOT_ACCESS(prefix, method)                                                                                                                      \
    static uint64_t prefix##method(void *rt, void *argv, uint64_t argc, const void *call) {                                                                    \
        return static_cast<ScriptRuntime *>(rt)                                                                                                                \
            ->method(static_cast<Value *>(argv), static_cast<size_t>(argc), static_cast<const nari::CallExpr *>(call))                                         \
            .raw_bits();                                                                                                                                       \
    }
#define DEFINE_AOT_GLOBAL_ACCESS(bname, method) DEFINE_AOT_ACCESS(bg_, method)
#define DEFINE_AOT_METHOD_ACCESS(bname, method) DEFINE_AOT_ACCESS(bm_, method)
#define DEFINE_AOT_INTERNAL_ACCESS(bname, method) DEFINE_AOT_ACCESS(bi_, method)
    BUILTIN_FUNCTIONS(DEFINE_AOT_GLOBAL_ACCESS)
    METHOD_ONLY_BUILTINS(DEFINE_AOT_METHOD_ACCESS)
    INTERNAL_BUILTIN_ALL_LISTS(DEFINE_AOT_INTERNAL_ACCESS)
#undef DEFINE_AOT_INTERNAL_ACCESS
#undef DEFINE_AOT_METHOD_ACCESS
#undef DEFINE_AOT_GLOBAL_ACCESS
#undef DEFINE_AOT_ACCESS
};

#define DEFINE_AOT_THUNK(export_prefix, access_prefix, method)                                                                                                 \
    extern "C" uint64_t export_prefix##method(void *rt, void *argv, uint64_t argc, const void *call) {                                                         \
        return NariAotBuiltinAccess::access_prefix##method(rt, argv, argc, call);                                                                              \
    }
#define DEFINE_AOT_GLOBAL_THUNK(bname, method) DEFINE_AOT_THUNK(nari_aot_bg_, bg_, method)
#define DEFINE_AOT_METHOD_THUNK(bname, method) DEFINE_AOT_THUNK(nari_aot_bm_, bm_, method)
#define DEFINE_AOT_INTERNAL_THUNK(bname, method) DEFINE_AOT_THUNK(nari_aot_bi_, bi_, method)
BUILTIN_FUNCTIONS(DEFINE_AOT_GLOBAL_THUNK)
METHOD_ONLY_BUILTINS(DEFINE_AOT_METHOD_THUNK)
INTERNAL_BUILTIN_ALL_LISTS(DEFINE_AOT_INTERNAL_THUNK)
#undef DEFINE_AOT_INTERNAL_THUNK
#undef DEFINE_AOT_METHOD_THUNK
#undef DEFINE_AOT_GLOBAL_THUNK
#undef DEFINE_AOT_THUNK
