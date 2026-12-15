#pragma once
// ABI shared between generated AOT ELF code and libnari_aot_runtime.so.
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NARI_AOT_ABI_VERSION 2u
#define NARI_AOT_FUNC_FLAG_PARAM1_NO_ESCAPE 1u

typedef void (*NariAotFn)(void *vm);
typedef uint64_t (*NariAotFastFn)(void *vm, uint64_t a0, uint64_t a1, uint64_t a2);
typedef uint64_t (*NariAotLeafFn)(void *vm, void *instance);
typedef uint64_t (*NariAotBuiltinThunk)(void *runtime, void *argv, uint64_t argc, const void *call_expr);

struct NariAotNamedBuiltin {
    const char *name;
    NariAotBuiltinThunk fn;
};

struct NariAotInternalBuiltin {
    uint32_t id;
    uint32_t reserved;
    const char *name;
    NariAotBuiltinThunk fn;
};

extern const struct NariAotNamedBuiltin nari_aot_global_builtins[];
extern const uint64_t nari_aot_global_builtin_count;
extern const struct NariAotNamedBuiltin nari_aot_method_builtins[];
extern const uint64_t nari_aot_method_builtin_count;
extern const struct NariAotInternalBuiltin nari_aot_internal_builtins[];
extern const uint64_t nari_aot_internal_builtin_count;

struct NariAotFunction {
    uint32_t func_index;
    uint32_t reserved;
    NariAotFn entry;
    NariAotFastFn fast_entry;
};

struct NariAotLeafFunction {
    uint32_t func_index;
    uint32_t reserved;
    NariAotLeafFn entry;
};

struct NariAotModule {
    uint32_t abi_version;
    uint32_t flags;
    const uint8_t *chunk_data;
    uint64_t chunk_size;
    const NariAotFunction *functions;
    uint64_t function_count;
    const char *source_path;
    const NariAotLeafFunction *leaf_functions;
    uint64_t leaf_function_count;
};

int nari_aot_run(const struct NariAotModule *module, int argc, char **argv);

#ifdef __cplusplus
}
#endif
