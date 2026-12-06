#pragma once
// Emits LLVM IR (.ll) from Nari's optimized typed SSA IR for self-contained
// AOT compilation via clang -O3 -flto=thin.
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

struct LlvmFunctionDesc {
    uint32_t func_index = 0;
    std::string symbol;
    std::string fast_symbol;
};

struct LlvmLeafDesc {
    uint32_t func_index = 0;
    std::string symbol;
};

struct LlvmLeafMethodInfo {
    uint32_t func_index = 0;
    uint32_t method_name_idx = UINT32_MAX;
    std::string symbol;
    ClassLayout layout;
};

class LlvmModuleEmitter {
  public:
    explicit LlvmModuleEmitter(const std::string &source_name = "nari_aot_module", bool sharded = false);

    // Try to emit a standalone `define internal i64 @<symbol>(ptr %vm, ptr %inst) alwaysinline`
    // for a simple leaf class method (reads/writes `this.<field>` with arithmetic).
    bool emit_leaf_method(
        const nari::bytecode::Chunk &chunk,
        uint32_t func_idx,
        const ClassLayout &layout,
        const nari::jit::ir::GlobalIntMap &global_const_ints,
        const std::string &symbol
    );

    // Emit one compiled Nari function as `define void @<symbol>(ptr %vm)`
    // (and optionally a register-passing `define internal i64 @nari_aot_fast_<idx>`).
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
        uint32_t length_method_idx,
        uint32_t push_method_idx,
        uint32_t char_code_at_idx,
        uint32_t starts_with_idx,
        uint32_t substr_idx,
        uint32_t split_idx,
        uint32_t has_key_idx,
        uint32_t typeof_idx,
        uint32_t to_number_idx,
        const std::string &symbol,
        uint32_t *out_required_slots = nullptr
    );

    // Emit embedded chunk bytes, NariAotModule descriptor, selective builtin tables, and C `main()`.
    void emit_module_entry(
        const nari::bytecode::Chunk &chunk,
        const std::vector<uint8_t> &chunk_bytes,
        const std::string &source_path,
        const std::vector<LlvmFunctionDesc> &functions,
        const std::vector<LlvmLeafDesc> &leaves
    );

    // Emit shard-only footer (cross-shard declarations, module globals, attributes, metadata).
    void emit_shard_footer();

    const std::string &str() const {
        return out_;
    }

  private:
    std::string source_name_;
    bool sharded_ = false;
    std::string out_;
    uint64_t tmp_id_ = 0;
    uint64_t obj_site_id_ = 0;
    std::vector<std::string> module_globals_;
    std::unordered_set<uint32_t> defined_fn_funcs_;
    std::unordered_set<uint32_t> defined_fast_funcs_;
    std::unordered_map<uint32_t, uint32_t> called_fast_funcs_;

    void emit_preamble();
    void emit_cross_shard_fast_decls();
    void emit_common_metadata();
    std::string tmp(const char *prefix = "t");
    void line(const std::string &s);
};

} // namespace aot
} // namespace nari

#endif // !DISABLE_JIT
