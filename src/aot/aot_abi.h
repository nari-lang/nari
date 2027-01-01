#pragma once
// ABI shared between generated AOT ELF code and libnari_aot_runtime.so.
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NARI_AOT_ABI_VERSION 8u
#define NARI_AOT_FUNC_FLAG_PARAM1_NO_ESCAPE 1u
#define NARI_AOT_MODULE_FLAG_STATIC_METADATA 1u
// Minimal-entry literal strings are tagged pointers to [u64 len][bytes].
#define NARI_AOT_STATIC_STRING_TAG 0xFFFA000000000000ULL
#define NARI_AOT_STATIC_STRING_TAG_MASK 0xFFFF000000000000ULL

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

// Static metadata emitted directly in the AOT module for fully native builds
// (no bytecode/serialized chunk needed at runtime).
struct NariAotString {
    uint32_t offset;
    uint32_t len;
};

struct NariAotConstant {
    uint32_t type;  // 0=none, 1=int, 2=float, 3=string, 4=function
    uint32_t index; // string_idx or func_idx
    uint64_t value; // int64 bits or double bits
};

struct NariAotFunctionMeta {
    struct NariAotString name;
    int64_t jit_inline_imm;
    uint32_t var_count;
    uint16_t capture_count;
    int16_t rest_param_index;
    uint8_t param_count;
    uint8_t jit_inline_kind;
    uint16_t reserved;
};

struct NariAotTypeField {
    struct NariAotString name;
    struct NariAotString type_name;
    uint64_t fixed_array_count;
    uint64_t is_array;
};

struct NariAotTypeDecl {
    struct NariAotString name;
    struct NariAotString alias_target;
    const struct NariAotTypeField *fields;
    uint64_t field_count;
    uint64_t is_union;
};

struct NariAotClassField {
    struct NariAotString name;
    uint64_t visibility;
    uint64_t is_static;
};

struct NariAotClassMethod {
    struct NariAotString name;
    uint64_t visibility;
    uint64_t is_static;
    uint64_t is_constructor;
    uint64_t param_count;
    uint64_t func_index_plus_one;
};

struct NariAotClassDecl {
    struct NariAotString name;
    struct NariAotString parent_name;
    const struct NariAotString *generic_params;
    uint64_t generic_count;
    const struct NariAotClassField *fields;
    uint64_t field_count;
    const struct NariAotClassMethod *methods;
    uint64_t method_count;
    uint64_t init_func_index;
    uint64_t has_static_init;
    uint64_t static_init_func_index;
};

struct NariAotEnumVariant {
    struct NariAotString name;
    uint64_t payload_kind;
    const struct NariAotString *fields;
    uint64_t field_count;
};

struct NariAotEnumDecl {
    struct NariAotString name;
    const struct NariAotString *generic_params;
    uint64_t generic_count;
    const struct NariAotEnumVariant *variants;
    uint64_t variant_count;
};

struct NariAotMetadata;
typedef void (*NariAotLoadMetaFn)(const struct NariAotMetadata *, void *);
typedef int (*NariAotInstantiateClassFn)(void *vm, const char *name, uint64_t name_len, const void *args, uint64_t argc, uint64_t *out_bits);

struct NariAotMetadata {
    const struct NariAotString *strings;
    uint64_t string_count;
    const struct NariAotFunctionMeta *const *functions;
    uint64_t function_count;
    const struct NariAotTypeDecl *types;
    uint64_t type_count;
    const struct NariAotClassDecl *classes;
    uint64_t class_count;
    const struct NariAotEnumDecl *enums;
    uint64_t enum_count;
    uint64_t main_func_idx;
    NariAotLoadMetaFn load_types;
    NariAotLoadMetaFn load_classes;
    NariAotLoadMetaFn load_enums;
    NariAotInstantiateClassFn instantiate_class;
    void (*register_enums)(void *);
    const void *(*static_fields)(void);
    void (*run_event_loop)(void *);
    uint64_t (*make_variant)(void *, uint64_t, const void *, uint64_t);
    uint64_t (*delegate_call)(void *, uint64_t, const void *, uint64_t);
    const char *string_blob;
    const void *hooks;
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
    const struct NariAotMetadata *metadata;
};

struct NariAotMinimalModule {
    uint32_t abi_version;
    uint32_t reserved;
    NariAotFn entry;
    const uint64_t *string_consts;
};

int nari_aot_run(const struct NariAotModule *module, int argc, char **argv);
int nari_aot_run_minimal(const struct NariAotModule *module, int argc, char **argv);

#ifdef __cplusplus
}
#endif
