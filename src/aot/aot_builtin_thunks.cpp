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

#ifdef NARI_AOT_NO_INTERPRETER
extern "C" __attribute__((noinline)) uint64_t nari_aot_bg_builtin_print_debug(void *, void *argv, uint64_t argc, const void *) {
    if (argc) {
        const Value &value = static_cast<const Value *>(argv)[0];
        const uint64_t raw = value.raw_bits();
        if (raw != 0 && (raw & NARI_AOT_STATIC_STRING_TAG_MASK) == 0) {
            const char *text = reinterpret_cast<const char *>(raw);
            const uint64_t len = *reinterpret_cast<const uint64_t *>(text - 8);
            if (len) {
                fwrite(text, 1, static_cast<size_t>(len), stdout);
            }
        } else if (value.is_bool()) {
            if (value.get_bool()) {
                fwrite("true", 1, 4, stdout);
            } else {
                fwrite("false", 1, 5, stdout);
            }
        } else if (value.is_none()) {
            fwrite("<null>", 1, 6, stdout);
        }
    }
    fwrite("\n", 1, 1, stdout);
    fflush(stdout);
    return Value::none().raw_bits();
}

extern "C" __attribute__((noinline)) uint64_t nari_aot_bg_builtin_print_min(void *, void *argv, uint64_t argc, const void *) {
    if (argc) {
        const Value &value = static_cast<const Value *>(argv)[0];
        const uint64_t raw = value.raw_bits();
        if ((raw & NARI_AOT_STATIC_STRING_TAG_MASK) == NARI_AOT_STATIC_STRING_TAG) {
            const auto *literal = reinterpret_cast<const uint64_t *>(raw & Value::PTR_MASK);
            const size_t len = static_cast<size_t>(literal[0]);
            if (len) {
                fwrite(reinterpret_cast<const char *>(literal + 1), 1, len, stdout);
            }
        } else if (value.is_string()) {
            const std::string &text = static_cast<const StringObj *>(value.heap_ptr())->s;
            if (!text.empty()) {
                fwrite(text.data(), 1, text.size(), stdout);
            }
        } else if (value.is_bool()) {
            if (value.get_bool()) {
                fwrite("true", 1, 4, stdout);
            } else {
                fwrite("false", 1, 5, stdout);
            }
        } else if (value.is_none()) {
            fwrite("<null>", 1, 6, stdout);
        }
    }
    fwrite("\n", 1, 1, stdout);
    fflush(stdout);
    return Value::none().raw_bits();
}
#endif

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
