#pragma once
// Emits LLVM IR for AOT compilation with clang.
#ifndef DISABLE_JIT

#include "bytecode/bytecode.h"
#include "jit/ir.h"
#include "jit/ir_opt.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace nari {
namespace aot {

namespace detail {
struct LoweringContext;
}

struct LlvmFunctionDesc {
    uint32_t func_index = 0;
    std::string symbol;
    std::string fast_symbol;
    bool param1_no_escape = false;
};

struct LlvmLeafDesc {
    uint32_t func_index = 0;
    std::string symbol;
};

// Whole-program feature selection for optional pure-native runtime support.
struct AotRuntimeFeatures {
    bool minimal_entry = false;
    bool debug_codegen = false;
    bool needs_value_format = true;
    bool needs_print_format = true;
};

struct LlvmLeafMethodInfo {
    uint32_t func_index = 0;
    uint32_t method_name_idx = UINT32_MAX;
    std::string symbol;
    ClassLayout layout;
    std::string aos_symbol;
    uint32_t aos_num_fields = 0;
    uint64_t aos_fast_max = 0;
};

// String pool indices for method/builtin names the emitter recognizes.
struct AotMethodIndices {
    uint32_t length_method_idx = UINT32_MAX;
    uint32_t push_idx = UINT32_MAX;
    uint32_t char_code_at_idx = UINT32_MAX;
    uint32_t starts_with_idx = UINT32_MAX;
    uint32_t substr_idx = UINT32_MAX;
    uint32_t split_idx = UINT32_MAX;
    uint32_t has_key_idx = UINT32_MAX;
    uint32_t typeof_idx = UINT32_MAX;
    uint32_t to_number_idx = UINT32_MAX;
    // Frozen global builtin names (LoadGlobal string index -> C thunk symbol).
    const std::unordered_map<uint32_t, const char *> *frozen_global_builtins = nullptr;
};

// Map a public global builtin name to its AOT C thunk symbol, or nullptr.
const char *aot_global_builtin_thunk_for_name(const std::string &name);

class LlvmModuleEmitter {
  public:
    explicit LlvmModuleEmitter(
        const std::string &source_name = "nari_aot_module", bool sharded = false, bool minimal_entry = false, bool debug_codegen = false
    );

    // emit a standalone leaf class method helper
    bool emit_leaf_method(
        const nari::bytecode::Chunk &chunk,
        uint32_t func_idx,
        const ClassLayout &layout,
        const nari::jit::ir::GlobalIntMap &global_const_ints,
        const std::string &symbol,
        uint32_t *out_aos_num_fields = nullptr,
        uint64_t *out_aos_fast_max = nullptr
    );

    // emit one compiled Nari function and optional fast entry
    bool emit_function(
        const nari::bytecode::Chunk &chunk,
        uint32_t chunk_idx,
        const nari::jit::ir::Func &f,
        const std::vector<nari::jit::ir::Ty> &slot_types,
        const nari::jit::ir::GlobalIntMap &global_const_ints,
        const nari::jit::ir::ImmutableGlobalFuncMap &immutable_global_funcs,
        const std::unordered_map<uint32_t, std::vector<LlvmLeafMethodInfo>> &leaf_methods_by_name,
        const std::unordered_set<uint32_t> &fast_call_funcs,
        const std::unordered_set<uint32_t> &int48_param_fast_funcs,
        const nari::jit::ir::Func *fast_ir_override,
        const std::vector<nari::jit::ir::Ty> *fast_slot_types_override,
        const AotMethodIndices &methods,
        const std::string &symbol,
        uint32_t *out_required_slots = nullptr
    );

    // emit chunk data, the module descriptor, builtin tables and main
    void emit_module_entry(
        const nari::bytecode::Chunk &chunk,
        const std::vector<uint8_t> &chunk_bytes,
        bool static_metadata,
        bool has_async,
        bool has_delegate,
        const AotRuntimeFeatures &features,
        const std::string &source_path,
        const std::vector<LlvmFunctionDesc> &functions,
        const std::vector<LlvmLeafDesc> &leaves
    );

    // emit cross-shard declarations, globals, attributes and metadata
    void emit_shard_footer();

    const std::string &str() const {
        return out_;
    }

  private:
    friend struct detail::LoweringContext;
    std::string source_name_;
    bool sharded_ = false;
    bool minimal_entry_ = false;
    bool debug_codegen_ = false;
    std::unordered_set<uint32_t> runtime_string_consts_;
    std::string out_;
    uint64_t tmp_id_ = 0;
    uint64_t obj_site_id_ = 0;
    std::vector<std::string> module_globals_;
    std::unordered_set<uint32_t> defined_fn_funcs_;
    std::unordered_set<uint32_t> defined_fast_funcs_;
    std::unordered_map<uint32_t, uint32_t> called_fast_funcs_;
    std::unordered_set<std::string> direct_builtin_decls_;

    void emit_preamble();
    void emit_cross_shard_fast_decls();
    void emit_common_metadata();
    void prune_unused_declarations();
    std::string tmp(const char *prefix = "t");
    void line(const std::string &s);
    void emit_private_bytes_global(const std::string &symbol, const uint8_t *data, size_t len, int align = 1);
    void emit_static_metadata(const nari::bytecode::Chunk &chunk, bool has_async, bool has_delegate, const AotRuntimeFeatures &features);
};

} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
