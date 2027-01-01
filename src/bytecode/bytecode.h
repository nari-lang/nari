#pragma once

#include "common_data.h"
#include "compiler_support.h" // NARI_UNLIKELY
#include "core_types.h"
#include "int_overflow.h" // mul_overflow_i48 and friends
#include "parser_api.h"
#include "runtime.h"
#include <cmath> // std::nan, std::fmod
#include <csetjmp>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#if !defined(DISABLE_JIT) && !defined(NARI_AOT_NO_INTERPRETER)
#include "trace_jit.h"
#endif

namespace nari {
struct Function;
namespace jit {
class AsmJITMethodCompiler;
class JitSession;
} // namespace jit
} // namespace nari

namespace nari {
namespace bytecode {

#define OPCODE_LIST(X)                                                                                                                                         \
    X(LOAD_CONST, 2, false)                                                                                                                                    \
    X(LOAD_VAR, 2, false)                                                                                                                                      \
    X(STORE_VAR, 2, false)                                                                                                                                     \
    X(LOAD_GLOBAL, 2, false)                                                                                                                                   \
    X(STORE_GLOBAL, 2, false)                                                                                                                                  \
    X(POP, 0, false)                                                                                                                                           \
    X(DUP, 0, false)                                                                                                                                           \
    X(LOAD_NONE, 0, false)                                                                                                                                     \
    X(LOAD_TRUE, 0, false)                                                                                                                                     \
    X(LOAD_FALSE, 0, false)                                                                                                                                    \
    X(LOAD_ZERO, 0, false)                                                                                                                                     \
    X(LOAD_ONE, 0, false)                                                                                                                                      \
    X(ADD, 0, false)                                                                                                                                           \
    X(SUB, 0, false)                                                                                                                                           \
    X(MUL, 0, false)                                                                                                                                           \
    X(DIV, 0, false)                                                                                                                                           \
    X(MOD, 0, false)                                                                                                                                           \
    X(POW, 0, false)                                                                                                                                           \
    X(NEG, 0, false)                                                                                                                                           \
    X(STR_CONCAT, 0, false)                                                                                                                                    \
    /* Retained for compatibility with existing bytecode files. */                                                                                             \
    X(STR_APPEND_VAR, 2, false)                                                                                                                                \
    X(STR_APPEND_GLOBAL, 2, false)                                                                                                                             \
    X(BIT_AND, 0, false)                                                                                                                                       \
    X(BIT_OR, 0, false)                                                                                                                                        \
    X(BIT_XOR, 0, false)                                                                                                                                       \
    X(BIT_NOT, 0, false)                                                                                                                                       \
    X(LSHIFT, 0, false)                                                                                                                                        \
    X(RSHIFT, 0, false)                                                                                                                                        \
    X(NOT, 0, false)                                                                                                                                           \
    X(EQ, 0, false)                                                                                                                                            \
    X(NE, 0, false)                                                                                                                                            \
    X(LT, 0, false)                                                                                                                                            \
    X(LE, 0, false)                                                                                                                                            \
    X(GT, 0, false)                                                                                                                                            \
    X(GE, 0, false)                                                                                                                                            \
    X(JUMP, 2, false)                                                                                                                                          \
    X(JUMP_IF_FALSE, 2, false)                                                                                                                                 \
    X(JUMP_IF_TRUE, 2, false)                                                                                                                                  \
    X(JUMP_IF_NONE, 2, false)                                                                                                                                  \
    X(CALL, 3, false)                                                                                                                                          \
    X(SELF_TAIL_CALL, 1, false)                                                                                                                                \
    X(RETURN, 0, false)                                                                                                                                        \
    X(MAKE_CLOSURE, 4, true)                                                                                                                                   \
    X(SPAWN, 0, false)                                                                                                                                         \
    X(MAKE_ARRAY, 2, false)                                                                                                                                    \
    X(MAKE_OBJECT, 2, false)                                                                                                                                   \
    X(ARRAY_PUSH, 0, false)                                                                                                                                    \
    X(ARRAY_SPREAD, 0, false)                                                                                                                                  \
    X(OBJECT_SPREAD, 0, false)                                                                                                                                 \
    X(OBJECT_SET, 2, false)                                                                                                                                    \
    X(CALL_SPREAD, 2, false)                                                                                                                                   \
    X(MAKE_REGEX, 4, false)                                                                                                                                    \
    X(GET_INDEX, 0, false)                                                                                                                                     \
    X(SET_INDEX, 0, false)                                                                                                                                     \
    X(GET_PROPERTY, 2, false)                                                                                                                                  \
    X(SET_PROPERTY, 2, false)                                                                                                                                  \
    X(MAKE_ITERATOR, 0, false)                                                                                                                                 \
    X(ITER_NEXT, 0, false)                                                                                                                                     \
    X(MAKE_ITERATOR_KV, 0, false)                                                                                                                              \
    X(ITER_NEXT_KV, 0, false)                                                                                                                                  \
    X(LOAD_CAPTURE, 2, false)                                                                                                                                  \
    X(STORE_CAPTURE, 2, false)                                                                                                                                 \
    X(THROW, 0, false)                                                                                                                                         \
    X(SETUP_TRY, 4, false)                                                                                                                                     \
    X(POP_TRY, 0, false)                                                                                                                                       \
    X(BEGIN_CATCH, 0, false)                                                                                                                                   \
    X(BEGIN_FINALLY, 0, false)                                                                                                                                 \
    X(NEW_INSTANCE, 3, false)                                                                                                                                  \
    X(LOAD_THIS, 0, false)                                                                                                                                     \
    X(CALL_METHOD, 3, false)                                                                                                                                   \
    X(CHECK_TYPE, 3, false)                                                                                                                                    \
    X(FORMAT_VALUE, 2, false)                                                                                                                                  \
    X(ITER_ARRAY, 0, false)                                                                                                                                    \
    X(STRICT_EQ, 0, false)                                                                                                                                     \
    X(STRICT_NE, 0, false)                                                                                                                                     \
    X(CLOSE_UPVALUES, 2, false)                                                                                                                                \
    /* Marker for a source module whose statements are folded into <main>. */                                                                                  \
    X(MODULE_ENTRY, 2, false)                                                                                                                                  \
    /* LOAD_BUILTIN <InternalBuiltin id>: push a module-scoped internal builtin value. */                                                                      \
    X(LOAD_BUILTIN, 2, false)                                                                                                                                  \
    /* Variant accessors: replace receiver on stack top with its enum name, */                                                                                 \
    /* variant name, or payload (none when the receiver is not a variant).  */                                                                                 \
    X(VARIANT_TAG, 0, false)                                                                                                                                   \
    X(VARIANT_ENUM, 0, false)                                                                                                                                  \
    X(VARIANT_DATA, 0, false)

enum class OpCode : uint8_t {
#define X(name, operands, variable) OP_##name,
    OPCODE_LIST(X)
#undef X
};

struct OpcodeInfo {
    const char *name;
    uint8_t operand_size;
    bool variable_size;
};

inline constexpr OpcodeInfo OPCODE_INFO[] = {
#define X(name, operands, variable) {#name, operands, variable},
    OPCODE_LIST(X)
#undef X
};

inline constexpr const OpcodeInfo *opcode_info(OpCode op) {
    size_t index = static_cast<size_t>(op);
    return index < sizeof(OPCODE_INFO) / sizeof(OPCODE_INFO[0]) ? &OPCODE_INFO[index] : nullptr;
}

inline const char *opcode_name(OpCode op) {
    const OpcodeInfo *info = opcode_info(op);
    if (info) {
        return info->name;
    }
    return "???";
}

// Number of fixed operand bytes after the opcode byte.
// Returns -1 for unknown opcodes. OP_MAKE_CLOSURE is variable-length: the
// fixed header is 4 bytes (func_idx:u16 + capture_count:u16), followed by
// capture_count * 3 bytes.
inline int opcode_operand_size(OpCode op) {
    const OpcodeInfo *info = opcode_info(op);
    return info ? info->operand_size : -1;
}

inline size_t opcode_fixed_size(OpCode op) {
    int operands = opcode_operand_size(op);
    return operands < 0 ? 0 : 1 + static_cast<size_t>(operands);
}

template <typename Bytecode>
inline size_t decoded_instruction_size(const Bytecode &code, size_t pc) {
    if (pc >= code.size()) {
        return 0;
    }

    const OpcodeInfo *info = opcode_info(static_cast<OpCode>(code[pc]));
    if (!info) {
        return 0;
    }

    size_t size = 1 + info->operand_size;
    if (size > code.size() - pc) {
        return 0;
    }
    if (info->variable_size) {
        size += static_cast<size_t>((static_cast<uint16_t>(code[pc + 3]) << 8) | code[pc + 4]) * 3;
        if (size > code.size() - pc) {
            return 0;
        }
    }
    return size;
}

struct Constant {
    enum class Type {
        NONE,
        INT,
        FLOAT,
        STRING,
        FUNCTION
    };

    Type type;
    union {
        int64_t as_int;
        double as_float;
        uint32_t string_idx; // index into string table
        uint32_t func_idx;   // index into function table
    };

    Constant() : type(Type::NONE), as_int(0) {
    }

    static Constant make_int(int64_t val) {
        Constant c;
        // Values are NaN-boxed with a 48-bit int payload, so an INT constant outside int48 cannot be materialized.
        // so, promote to float if out of range
        if (!Value::fits_int48(val)) {
            return make_float(static_cast<double>(val));
        }
        c.type = Type::INT;
        c.as_int = val;
        return c;
    }

    static Constant make_float(double val) {
        Constant c;
        c.type = Type::FLOAT;
        c.as_float = val;
        return c;
    }

    static Constant make_string(uint32_t idx) {
        Constant c;
        c.type = Type::STRING;
        c.string_idx = idx;
        return c;
    }

    static Constant make_function(uint32_t idx) {
        Constant c;
        c.type = Type::FUNCTION;
        c.func_idx = idx;
        return c;
    }
};

// Maps a bytecode offset to the source line that generated it.
// Entries are sorted by pc_offset and emitted sparsely (one per statement).
struct LineEntry {
    uint32_t pc_offset;
    int32_t line;
};

class VM;
__attribute__((noinline)) Value invoke_builtin_variant_method(VM *vm, uint16_t method_id, const Value &receiver, const Value *args, size_t argc);
bool value_matches_runtime_type(const ScriptRuntime *runtime, const Value &val, const std::string &expected);
using LeafMethodFn = uint64_t (*)(VM *, void *);
using AotFastFn = uint64_t (*)(VM *, uint64_t, uint64_t, uint64_t);
inline constexpr uint64_t kLeafDeoptSentinel = 0xFFFFFFFFFFFFFFFFULL;
inline uint64_t leaf_method_deopt_stub(VM *, void *) noexcept {
    return kLeafDeoptSentinel;
}

inline std::string_view strip_module_export_prefix(const std::string &name) {
    constexpr const char prefix[] = "__module_export_";
    constexpr size_t prefix_len = sizeof(prefix) - 1;
    if (name.size() <= prefix_len + 3 || std::memcmp(name.data(), prefix, prefix_len) != 0) {
        return {};
    }
    size_t i = prefix_len;
    while (i < name.size() && name[i] >= '0' && name[i] <= '9') {
        ++i;
    }
    if (i > prefix_len && i + 2 < name.size() && name[i] == '_' && name[i + 1] == '_') {
        return std::string_view(name.data() + i + 2, name.size() - i - 2);
    }
    return {};
}

struct FunctionMeta {
    // index of this meta within Chunk::functions; set during registration. Replaces
    // pointer arithmetic off functions.data(), which a deque cannot provide.
    uint32_t self_idx = 0;
    std::string name;
#ifdef NARI_AOT_NO_INTERPRETER
    // Metadata used by the pure-native runtime and GC.
    uint32_t local_count = 0;
    uint8_t param_count = 0;
    uint16_t capture_count = 0;
    int8_t rest_param_index = -1;
    JitInlineKind jit_inline_kind = JitInlineKind::None;
    int64_t jit_inline_imm = 0;
    mutable void (*jit_entry)(VM *) = nullptr;
    mutable LeafMethodFn leaf_method = nullptr;
    mutable AotFastFn aot_fast_entry = nullptr;
    mutable bool param1_no_escape = false;
#else
    std::string trace_name;   // shown in traces when set (lambdas from vars)
    std::string enum_name;    // owning enum for enum ctor functions, else empty
    std::string variant_name; // variant name for enum ctor functions, else empty
    std::vector<std::string> variant_struct_fields;
    uint8_t variant_payload_kind = 0;   // 0 none, 1 single, 2 tuple, 3 struct (enum ctors)
    uint8_t origin_module = 0;          // ModuleOrigin of the defining code (serializer-trusted gates)
    std::string source_file;            // original source filename (for error messages)
    ByteArray code;                     // bytecode instructions
    std::vector<Constant> constants;    // constant pool
    std::vector<std::string> var_names; // local variable names
    std::vector<LineEntry> line_map;    // pc -> source line (sorted, sparse)
    uint8_t param_count;
    uint16_t capture_count;  // number of captured variables (for closures)
    int8_t rest_param_index; // index of rest param (-1 if none)
    bool is_lambda;
    int8_t return_vt; // JIT vt of return value: 0=unknown, 1=int, 2=float
    JitInlineKind jit_inline_kind = JitInlineKind::None;
    int64_t jit_inline_imm = 0;
    mutable void (*jit_entry)(VM *) = nullptr;
    mutable LeafMethodFn leaf_method = nullptr;
    mutable AotFastFn aot_fast_entry = nullptr;
    mutable bool param1_no_escape = false;

    FunctionMeta() : param_count(0), capture_count(0), rest_param_index(-1), is_lambda(false), return_vt(0) {
    }

    // Module ranges inside merged <main>, built lazily by source_file_for_pc.
    mutable bool module_ranges_built_ = false;
    mutable std::vector<std::pair<size_t, std::string>> module_ranges_;
#endif

    uint32_t num_locals() const {
#ifdef NARI_AOT_NO_INTERPRETER
        return local_count;
#else
        return static_cast<uint32_t>(var_names.size());
#endif
    }

    // File containing pc_offset, via OP_MODULE_ENTRY markers
    std::string source_file_for_pc(const NariVec<std::string> &strings, size_t pc_offset) const {
#ifdef NARI_AOT_NO_INTERPRETER
        (void)strings;
        (void)pc_offset;
        return {};
#else
        if (!module_ranges_built_) {
            module_ranges_built_ = true;
            for (size_t pc = 0; pc + 2 < code.size();) {
                if (static_cast<OpCode>(code[pc]) == OpCode::OP_MODULE_ENTRY) {
                    uint16_t idx = (static_cast<uint16_t>(code[pc + 1]) << 8) | code[pc + 2];
                    if (idx < strings.size()) {
                        const std::string &name = strings[idx];
                        module_ranges_.push_back({pc, starts_with(name, top_level_pfx) ? name.substr(top_level_pfx.size()) : name});
                    }
                    pc += 3;
                    continue;
                }
                size_t sz = decoded_instruction_size(code, pc);
                if (sz == 0) {
                    break;
                }
                pc += sz;
            }
        }
        std::string file = source_file;
        for (const auto &[begin, range_file] : module_ranges_) {
            if (begin > pc_offset) {
                break;
            }
            file = range_file;
        }
        return file;
#endif
    }

    // strip the "__module_export_N__" alias prefix from display names
    std::string display_name() const {
#ifndef NARI_AOT_NO_INTERPRETER
        if (!trace_name.empty()) {
            return trace_name;
        }
#endif
        if (starts_with(name, top_level_pfx)) {
            return "<top level>";
        }
        if (std::string_view alias = strip_module_export_prefix(name); !alias.empty()) {
            return std::string(alias);
        }
        return name;
    }

    // Return the source line number for a given bytecode offset.
    // Returns the line of the last entry whose pc_offset <= the given offset.
    int resolve_line(size_t pc_offset) const {
#ifdef NARI_AOT_NO_INTERPRETER
        (void)pc_offset;
        return 0;
#else
        if (line_map.empty()) {
            return 0;
        }
        int line = line_map[0].line;
        for (const auto &e : line_map) {
            if (e.pc_offset > pc_offset) {
                break;
            }
            line = e.line;
        }
        return line;
#endif
    }
};

#ifndef NARI_AOT_NO_INTERPRETER
// Result of scanning a FunctionMeta for an inlineable body pattern.
// `imm` holds the constant operand for MulConst/AddConst/SubConst and
// ClosureAddConst; it is unused (0) for the other kinds.
struct InlineClassification {
    JitInlineKind kind;
    int64_t imm;
};

// scan a FunctionMeta body for a trivially inlineable pattern. See
// JitInlineKind in core_types.h for the catalogue of recognised shapes.
inline InlineClassification jit_classify_inline(const FunctionMeta &func_meta) {
    const auto &func_code = func_meta.code;

    // Never inline a function whose bytecode contains a runtime type check.
    // The trace JIT does not execute OP_CHECK_TYPE in its inlined fast paths,
    // so treating such a function as an inlineable shape would silently bypass
    // parameter/return boundary enforcement (e.g. `any` flowing across a typed
    // return). Fall back to the interpreter, which executes the checks.
    for (size_t p = 0; p < func_code.size();) {
        OpCode op = static_cast<OpCode>(func_code[p]);
        if (op == OpCode::OP_CHECK_TYPE) {
            return {JitInlineKind::None, 0};
        }
        size_t w = decoded_instruction_size(func_code, p);
        if (w == 0) {
            break;
        }
        p += w;
    }

    // Check if offset `end_off` is a valid inlineable body terminator (OP_CHECK_TYPE
    // functions already bailed out above).
    constexpr size_t base = 0;
    auto is_return_end = [&](size_t end_off) -> bool { return end_off < func_code.size() && static_cast<OpCode>(func_code[end_off]) == OpCode::OP_RETURN; };

    // 0-arg closure getter: LOAD_CAPTURE(0) [CHECK_TYPE] RETURN.
    if (func_meta.param_count == 0 && base + 3 < func_code.size() && static_cast<OpCode>(func_code[base]) == OpCode::OP_LOAD_CAPTURE &&
        func_code[base + 1] == 0 && func_code[base + 2] == 0 && is_return_end(base + 3)) {
        return {JitInlineKind::Capture0, 0};
    }

    // 2-arg body: LOAD_VAR(0) LOAD_VAR(1) op [CHECK_TYPE] RETURN
    if (base + 7 <= func_code.size() && static_cast<OpCode>(func_code[base + 0]) == OpCode::OP_LOAD_VAR && func_code[base + 1] == 0 &&
        func_code[base + 2] == 0 && static_cast<OpCode>(func_code[base + 3]) == OpCode::OP_LOAD_VAR && func_code[base + 4] == 0 && func_code[base + 5] == 1 &&
        is_return_end(base + 7)) {
        switch (static_cast<OpCode>(func_code[base + 6])) {
            case OpCode::OP_ADD:
                return {JitInlineKind::IntAdd, 0};
            case OpCode::OP_SUB:
                return {JitInlineKind::IntSub, 0};
            case OpCode::OP_MUL:
                return {JitInlineKind::IntMul, 0};
            case OpCode::OP_LT:
                return {JitInlineKind::LT, 0};
            case OpCode::OP_LE:
                return {JitInlineKind::LE, 0};
            case OpCode::OP_GT:
                return {JitInlineKind::GT, 0};
            case OpCode::OP_GE:
                return {JitInlineKind::GE, 0};
            case OpCode::OP_EQ:
                return {JitInlineKind::EQ, 0};
            case OpCode::OP_NE:
                return {JitInlineKind::NE, 0};
            default:
                break;
        }
    }
    // 1-arg const: LOAD_VAR(0) LOAD_CONST(k) op [CHECK_TYPE] RETURN
    if (base + 7 <= func_code.size() && static_cast<OpCode>(func_code[base + 0]) == OpCode::OP_LOAD_VAR && func_code[base + 1] == 0 &&
        func_code[base + 2] == 0 && static_cast<OpCode>(func_code[base + 3]) == OpCode::OP_LOAD_CONST && is_return_end(base + 7)) {
        uint16_t cidx = (uint16_t(func_code[base + 4]) << 8) | func_code[base + 5];
        if (cidx < func_meta.constants.size() && func_meta.constants[cidx].type == Constant::Type::INT) {
            int64_t imm = func_meta.constants[cidx].as_int;
            switch (static_cast<OpCode>(func_code[base + 6])) {
                case OpCode::OP_MUL:
                    return {JitInlineKind::MulConst, imm};
                case OpCode::OP_ADD:
                    return {JitInlineKind::AddConst, imm};
                case OpCode::OP_SUB:
                    return {JitInlineKind::SubConst, imm};
                default:
                    break;
            }
        }
    }
    // 1-arg const (commutative): LOAD_CONST(k) LOAD_VAR(0) op [CHECK_TYPE] RETURN
    if (base + 7 <= func_code.size() && static_cast<OpCode>(func_code[base + 0]) == OpCode::OP_LOAD_CONST &&
        static_cast<OpCode>(func_code[base + 3]) == OpCode::OP_LOAD_VAR && func_code[base + 4] == 0 && func_code[base + 5] == 0 && is_return_end(base + 7)) {
        uint16_t cidx = (uint16_t(func_code[base + 1]) << 8) | func_code[base + 2];
        if (cidx < func_meta.constants.size() && func_meta.constants[cidx].type == Constant::Type::INT) {
            int64_t imm = func_meta.constants[cidx].as_int;
            switch (static_cast<OpCode>(func_code[base + 6])) {
                case OpCode::OP_MUL:
                    return {JitInlineKind::MulConst, imm};
                case OpCode::OP_ADD:
                    return {JitInlineKind::AddConst, imm};
                default:
                    break;
            }
        }
    }
    // 0-arg closure that increments capture[0] by 1 and returns it.
    // Matches: LOAD_CAPTURE(0) LOAD_ONE ADD STORE_CAPTURE(0) POP
    //  LOAD_CAPTURE(0) [CHECK_TYPE(ctx=1)] RETURN
    // (13 or 17 bytes; bytecode compiler may append LOAD_NONE+RETURN as
    // unreachable)
    if (func_code.size() >= 13 && static_cast<OpCode>(func_code[0]) == OpCode::OP_LOAD_CAPTURE && func_code[1] == 0 && func_code[2] == 0 &&
        static_cast<OpCode>(func_code[3]) == OpCode::OP_LOAD_ONE && static_cast<OpCode>(func_code[4]) == OpCode::OP_ADD &&
        static_cast<OpCode>(func_code[5]) == OpCode::OP_STORE_CAPTURE && func_code[6] == 0 && func_code[7] == 0 &&
        static_cast<OpCode>(func_code[8]) == OpCode::OP_POP && static_cast<OpCode>(func_code[9]) == OpCode::OP_LOAD_CAPTURE && func_code[10] == 0 &&
        func_code[11] == 0 && is_return_end(12)) {
        return {JitInlineKind::ClosureInc, 1};
    }
    // 0-arg closure that adds a constant to capture[0] and returns it.
    // Matches: LOAD_CAPTURE(0) LOAD_CONST(k) ADD STORE_CAPTURE(0) POP
    //  LOAD_CAPTURE(0) [CHECK_TYPE(ctx=1)] RETURN
    if (func_code.size() >= 15 && static_cast<OpCode>(func_code[0]) == OpCode::OP_LOAD_CAPTURE && func_code[1] == 0 && func_code[2] == 0 &&
        static_cast<OpCode>(func_code[3]) == OpCode::OP_LOAD_CONST && static_cast<OpCode>(func_code[6]) == OpCode::OP_ADD &&
        static_cast<OpCode>(func_code[7]) == OpCode::OP_STORE_CAPTURE && func_code[8] == 0 && func_code[9] == 0 &&
        static_cast<OpCode>(func_code[10]) == OpCode::OP_POP && static_cast<OpCode>(func_code[11]) == OpCode::OP_LOAD_CAPTURE && func_code[12] == 0 &&
        func_code[13] == 0 && is_return_end(14)) {
        uint16_t cidx = (uint16_t(func_code[4]) << 8) | func_code[5];
        if (cidx < func_meta.constants.size() && func_meta.constants[cidx].type == Constant::Type::INT) {
            return {JitInlineKind::ClosureAddConst, func_meta.constants[cidx].as_int};
        }
    }
    // 1-arg identity: LOAD_VAR(0) [CHECK_TYPE] RETURN  (4+ bytes)
    if (base + 3 < func_code.size() && static_cast<OpCode>(func_code[base + 0]) == OpCode::OP_LOAD_VAR && func_code[base + 1] == 0 &&
        func_code[base + 2] == 0 && is_return_end(base + 3)) {
        return {JitInlineKind::Identity, 0};
    }
    // 1-arg negate: LOAD_VAR(0) NEG [CHECK_TYPE] RETURN
    if (base + 4 < func_code.size() && static_cast<OpCode>(func_code[base + 0]) == OpCode::OP_LOAD_VAR && func_code[base + 1] == 0 &&
        func_code[base + 2] == 0 && static_cast<OpCode>(func_code[base + 3]) == OpCode::OP_NEG && is_return_end(base + 4)) {
        return {JitInlineKind::Negate, 0};
    }
    return {JitInlineKind::None, 0};
}

#endif

// serialized type field for FFI struct support
struct TypeFieldInfo {
    std::string name;
    std::string type_name;
    bool is_array;
    uint64_t fixed_array_count;

    TypeFieldInfo() : is_array(false), fixed_array_count(0) {
    }
    TypeFieldInfo(std::string n, std::string t, bool arr = false, uint64_t fixed_count = 0)
        : name(std::move(n)), type_name(std::move(t)), is_array(arr), fixed_array_count(fixed_count) {
    }
};

struct TypeInfo {
    std::string name;
    bool is_union = false;
    std::vector<TypeFieldInfo> fields;
    std::string alias_target; // non-empty if this is a type alias
};

typedef std::vector<Parser::ModuleExportBinding> ModExportBindingList;

#ifdef NARI_AOT_NO_INTERPRETER
// Small pointer-keyed map for pure-native AOT metadata.
template <typename K, typename V>
class AotFlatPtrMap {
  public:
    using value_type = std::pair<K, V>;
    using iterator = typename NariVec<value_type>::iterator;
    using const_iterator = typename NariVec<value_type>::const_iterator;
    iterator begin() {
        return items_.begin();
    }
    iterator end() {
        return items_.end();
    }
    const_iterator begin() const {
        return items_.begin();
    }
    const_iterator end() const {
        return items_.end();
    }
    bool empty() const {
        return items_.empty();
    }
    size_t size() const {
        return items_.size();
    }
    void clear() {
        items_.clear();
    }
    void reserve(size_t n) {
        items_.reserve(n);
    }
    void emplace(const K &key, const V &val) {
        items_.emplace_back(key, val);
    }
    iterator find(const K &key) {
        for (auto it = items_.begin(); it != items_.end(); ++it) {
            if (it->first == key) {
                return it;
            }
        }
        return items_.end();
    }
    const_iterator find(const K &key) const {
        for (auto it = items_.begin(); it != items_.end(); ++it) {
            if (it->first == key) {
                return it;
            }
        }
        return items_.end();
    }
    V &operator[](const K &key) {
        auto it = find(key);
        if (it != items_.end()) {
            return it->second;
        }
        items_.emplace_back(key, V{});
        return items_.back().second;
    }

  private:
    NariVec<value_type> items_;
};
#endif

// bytecode chunk (compilation unit, script, or module)
struct Chunk {
    // deque because eval() appends functions to a chunk that is already running,
    // and live CallFrames hold FunctionMeta* into this container
#ifdef NARI_AOT_NO_INTERPRETER
    NariVec<FunctionMeta> functions; // fixed size in pure-native AOT
#else
    std::deque<FunctionMeta> functions; // all functions in this chunk
#endif
    NariVec<std::string> strings;
    NariVec<TypeInfo> types; // FFI type decls
    // Module export LUT for parser-compiled chunks.
#ifndef NARI_AOT_NO_INTERPRETER
    ModExportBindingList module_exports;
    std::string module_namespace_global;
#endif
    uint32_t main_func_idx;

    // Compiled class methods and initializers, keyed by AST pointer.
    // TODO: not yet serialized
#ifdef NARI_AOT_NO_INTERPRETER
    AotFlatPtrMap<const nari::ClassMethod *, uint32_t> method_func_idx;
    AotFlatPtrMap<const nari::ClassDecl *, uint32_t> class_init_idx;
    AotFlatPtrMap<const nari::ClassDecl *, uint32_t> class_static_init_idx;
#else
    std::unordered_map<const nari::ClassMethod *, uint32_t> method_func_idx;
    std::unordered_map<const nari::ClassDecl *, uint32_t> class_init_idx;        // field defaults + ctor forward
    std::unordered_map<const nari::ClassDecl *, uint32_t> class_static_init_idx; // static field defaults
#endif

    // Lazy init shared immutable Value for each string-table entry
    mutable NariVec<Value> const_string_cache;

    Chunk() : main_func_idx(0) {
    }

    // Shared immutable Value for string-table entry `sidx` (lazily materialized).
    // LOAD_CONST of a string literal reuses this instead of re-allocating.
    const Value &get_const_string(uint32_t sidx) const {
        const_string_cache.resize(strings.size());
        Value &slot = const_string_cache[sidx];
        if (slot.is_none()) {
            slot = Value::make_const_string(strings[sidx]);
        }
        return slot;
    }

    uint32_t add_string(const std::string &str) {
        auto it = string_index.find(str);
        if (it != string_index.end()) {
            return it->second;
        }
        uint32_t idx = strings.size();
        strings.push_back(str);
        string_index[str] = idx;
        return idx;
    }

    void rebuild_string_index() {
        string_index.clear();
        string_index.reserve(strings.size());
        for (uint32_t i = 0; i < strings.size(); i++) {
            string_index.emplace(strings[i], i);
        }
    }

  private:
#ifdef NARI_AOT_NO_INTERPRETER
    AotFlatPtrMap<std::string, uint32_t> string_index; // string dedup index
#else
    std::unordered_map<std::string, uint32_t> string_index; // dedup index
#endif
};

struct TryHandler {
    size_t catch_ip;
    size_t finally_ip;
    size_t stack_depth;
    size_t frame_depth;
};

typedef std::vector<std::pair<uint16_t, CellRef>> CaptureMap;

struct CallFrame {
    FunctionMeta *function;
    uint8_t *ip;
    size_t slot_base; // base index for locals in stack
    CapturesList captures;
    Value closure_root;
    Value receiver;

    CallFrame() : function(nullptr), ip(nullptr), slot_base(0), closure_root(Value::none()), receiver(Value::none()), inline_upvalue_idx(UINT16_MAX) {
    }

    // get or create upvalue cell for a local variable
    CellRef get_or_create_cell(uint16_t local_idx, const Value &val) {
        if (inline_upvalue_idx == local_idx) {
            return inline_upvalue;
        }
        if (inline_upvalue_idx == UINT16_MAX) {
            inline_upvalue_idx = local_idx;
            inline_upvalue = CellRef::make(val);
            return inline_upvalue;
        }
        if (!open_upvalues) {
            open_upvalues = std::make_unique<CaptureMap>();
        }
        for (auto &entry : *open_upvalues) {
            if (entry.first == local_idx) {
                return entry.second;
            }
        }
        auto cell = CellRef::make(val);
        open_upvalues->emplace_back(local_idx, cell);
        return cell;
    }

    // Drops open upvalue cells for locals at or above first_slot.
    void close_upvalues_from(uint16_t first_slot) {
        if (inline_upvalue_idx != UINT16_MAX && inline_upvalue_idx >= first_slot) {
            inline_upvalue_idx = UINT16_MAX;
            inline_upvalue.reset();
        }
        if (open_upvalues && !open_upvalues->empty()) {
            for (size_t i = open_upvalues->size(); i-- > 0;) {
                if ((*open_upvalues)[i].first >= first_slot) {
                    open_upvalues->erase(open_upvalues->begin() + (ptrdiff_t)i);
                }
            }
        }
    }

    Value *find_open_upvalue(uint16_t local_idx) {
        if (inline_upvalue_idx == local_idx) {
            return inline_upvalue.get();
        }
        if (open_upvalues) {
            for (const auto &entry : *open_upvalues) {
                if (entry.first == local_idx) {
                    return entry.second.get();
                }
            }
        }
        return nullptr;
    }

    uint16_t inline_upvalue_idx;
    CellRef inline_upvalue;

    // lazily-allocated because common case is no closures in frame
    std::unique_ptr<CaptureMap> open_upvalues;
    CapturesList single_capture_cache;
};

using FrameArray = OwnedArray<CallFrame>;
static_assert(std::is_standard_layout<FrameArray>::value, "FrameArray layout is part of the JIT ABI");

struct PropStaticIC {
    const ObjectShape *shape = nullptr;
    uint32_t slot = 0;
    uint64_t lazy_mask = 0;
    const ObjectShape *shape2 = nullptr;
    uint32_t slot2 = 0;
    uint64_t lazy_mask2 = 0;
};
using PropStaticICArray = OwnedArray<PropStaticIC>;
static_assert(std::is_standard_layout<PropStaticIC>::value, "PropStaticIC layout is part of the JIT ABI");
static_assert(std::is_standard_layout<PropStaticICArray>::value, "PropStaticICArray layout is part of the JIT ABI");

#ifdef NARI_AOT_NO_INTERPRETER
void aot_collect_vm_roots(void *ctx, NariVec<const Value *> &roots);
#endif

class VM {
#ifdef NARI_AOT_NO_INTERPRETER
    friend void aot_collect_vm_roots(void *ctx, NariVec<const Value *> &roots);
#endif
#ifndef DISABLE_JIT
    friend class nari::jit::AsmJITMethodCompiler;
    friend class nari::jit::JitSession;
#endif
    // JIT helpers and internal code access stack/frame directly
  public:
    Array stack;
    FrameArray frames;
    Chunk *chunk;
    // flat string constant Values for AOT code
    const uint64_t *aot_string_consts = nullptr;
    // AOT runtime flag pointers
    const uint8_t *aot_shutdown_flag = nullptr;
    const uint8_t *aot_gc_trigger = nullptr;
    bool gdb_nari_active = false;
    CallFrame &current_frame() {
        return frames.back();
    }
    FunctionMeta *current_function() {
        return current_frame().function;
    }
    NARI_ALWAYS_INLINE CallFrame &push_jit_frame(FunctionMeta *function, size_t slot_base, const Value &closure_root) {
        if (NARI_UNLIKELY(frames.storage_end == frames.storage_capacity)) {
            frames.emplace_back();
        } else {
            CallFrame *frame = frames.storage_end++;
            if (NARI_UNLIKELY(frame->captures || frame->inline_upvalue || frame->open_upvalues || frame->single_capture_cache)) {
                frame->captures.reset();
                frame->inline_upvalue.reset();
                frame->inline_upvalue_idx = UINT16_MAX;
                frame->open_upvalues.reset();
                frame->single_capture_cache.reset();
            }
        }
        CallFrame &frame = frames.back();
        frame.function = function;
#ifdef NARI_AOT_NO_INTERPRETER
        frame.ip = nullptr;
#else
        frame.ip = function->code.data();
#endif
        frame.slot_base = slot_base;
        frame.closure_root = closure_root;
        frame.receiver = Value::none();
        return frame;
    }
    void push(const Value &val) {
        stack.push_back(val);
    }
    void push(Value &&val) {
        stack.push_back(std::move(val));
    }
    Value pop() {
        Value val = std::move(stack.back());
        stack.pop_back();
        return val;
    }
    // safe-point usable from JIT helpers
    void jit_safepoint();
    // Cached object-property read for the method-JIT LoadProperty helper.
    Value jit_lookup_object_property(ObjectObj *oobj, uint16_t name_idx);
    uint32_t field_id_for_name(uint16_t name_idx);
    void process_completed_io_for_jit();
    void run_event_loop();
    void ensure_static_fields_inited_for_jit(const std::string &class_name, const nari::ClassDecl *class_decl);
    Value &peek(size_t offset = 0) {
        return stack[stack.size() - 1 - offset];
    }

  private:
    ValuesList globals;
#ifndef NARI_AOT_NO_INTERPRETER
    std::vector<TryHandler> try_stack;
#else
    alignas(std::vector<TryHandler>) char try_stack_storage[sizeof(std::vector<TryHandler>)];
#endif

    // Static class fields initialization helper
    void ensure_static_fields_inited(const std::string &class_name, const nari::ClassDecl *class_decl);

  public:
    Array global_cache;
    ByteArray global_cache_valid;
    PropStaticICArray prop_static_ic;

  private:
    void rebuild_global_cache();

  public:
    void ensure_string_ic_caches();

  private:
    void gc_collect_roots();

    // C++ locals that hold heap Values across a *nested* VM execution (e.g. OP_SPAWN running a task, callbacks, etc)
    // are not on the operand stack while that nested code runs,
    // so we mark them to prevent them from being unintentionally swept by the GC.
    NariVec<const Value *> gc_temp_roots;

  public:
    struct TempRootScope {
        VM &vm;
        size_t base;
        explicit TempRootScope(VM &v) : vm(v), base(v.gc_temp_roots.size()) {
        }
        void add(const Value *p) {
            vm.gc_temp_roots.push_back(p);
        }
        ~TempRootScope() {
            if (vm.gc_temp_roots.size() > base) {
                vm.gc_temp_roots.erase(vm.gc_temp_roots.begin() + base, vm.gc_temp_roots.end());
            }
        }
        TempRootScope(const TempRootScope &) = delete;
        TempRootScope &operator=(const TempRootScope &) = delete;
    };

    // Heights of every temp-root stack, saved before a setjmp-guarded call.
    // std::longjmp skips TempRootScope/GcTempRoot destructors, so the
    // setjmp landing site restores these heights to drop dangling entries.
    struct GcRootSnapshot {
        size_t temp = 0;
        size_t extra_value = 0;
        size_t extra_vec = 0;
    };
    GcRootSnapshot snapshot_gc_roots() const {
        GcRootSnapshot snap;
        snap.temp = gc_temp_roots.size();
        if (runtime) {
            snap.extra_value = runtime->gc_extra_value_roots.size();
            snap.extra_vec = runtime->gc_extra_vec_roots.size();
        }
        return snap;
    }
    void restore_gc_roots(const GcRootSnapshot &snap) {
        if (gc_temp_roots.size() > snap.temp) {
            gc_temp_roots.resize(snap.temp);
        }
        if (runtime) {
            if (runtime->gc_extra_value_roots.size() > snap.extra_value) {
                runtime->gc_extra_value_roots.resize(snap.extra_value);
            }
            if (runtime->gc_extra_vec_roots.size() > snap.extra_vec) {
                runtime->gc_extra_vec_roots.resize(snap.extra_vec);
            }
        }
    }

    // Builtin-method inline cache, keyed by CALL_METHOD's name_idx (string idx).
    // Resolves a method name to its runtime builtin member-function pointer once, repeated calls skip the hash lookup.
  public:
    NariVec<ScriptRuntime::BuiltinFn> method_ic_fn;
    NariVec<uint8_t> method_ic_state;
    NariVec<uint32_t> property_field_ids;
    NariVec<uint32_t> method_field_ids;
    NariVec<const ObjectShape *> method_ic_shapes;
    NariVec<uint32_t> method_ic_slots;
    NariVec<const ObjectShape *> method_ic_shapes2;
    NariVec<uint32_t> method_ic_slots2;

    // 2-way polymorphic ICs for ClassInstance method calls and field accesses, keyed by string table index.
    struct ClassMethodIC {
        const ClassLayout *layout0 = nullptr;
        FunctionMeta *meta0 = nullptr;
        void (*compiled0)(VM *) = nullptr;
        LeafMethodFn leaf0 = &leaf_method_deopt_stub;
        uint32_t func_idx0 = UINT32_MAX;
        uint32_t locals0 = 0;
        uint8_t priv0 = 0;
        uint8_t fast0 = 0;
        const ClassLayout *layout1 = nullptr;
        FunctionMeta *meta1 = nullptr;
        void (*compiled1)(VM *) = nullptr;
        LeafMethodFn leaf1 = &leaf_method_deopt_stub;
        uint32_t func_idx1 = UINT32_MAX;
        uint32_t locals1 = 0;
        uint8_t priv1 = 0;
        uint8_t fast1 = 0;
    };
    struct ClassPropIC {
        const ClassLayout *layout0 = nullptr;
        uint32_t slot0 = UINT32_MAX;
        uint8_t priv0 = 0;
        const ClassLayout *layout1 = nullptr;
        uint32_t slot1 = UINT32_MAX;
        uint8_t priv1 = 0;
    };
    struct NewInstanceIC {
        const ClassLayout *layout = nullptr;
        uint32_t field_count = 0;
        uint32_t init_func_idx = UINT32_MAX;
        bool has_ctor = false;
        uint32_t ctor_min_args = 0;
        uint32_t ctor_max_args = 0; // UINT32_MAX = rest param
    };
    NariVec<ClassMethodIC> class_method_ic;
    ClassMethodIC *class_method_ic_data = nullptr;
    NariVec<ClassPropIC> class_prop_ic;
    ClassPropIC *class_prop_ic_data = nullptr;
    NariVec<NewInstanceIC> new_instance_ic;

    // Per-site direct-mapped shape cache for OP_MAKE_OBJECT (object literals).
    struct MakeObjectIC {
        const uint8_t *site = nullptr;
        const ObjectShape *shape = nullptr;
        uint64_t key_raw[ObjectObj::kInlineFieldCap] = {};
        uint8_t raw_keys_valid = 0;
    };
    static constexpr size_t MAKE_OBJ_IC_SIZE = 256;
    static constexpr size_t MAKE_OBJ_IC_MASK = MAKE_OBJ_IC_SIZE - 1;
    MakeObjectIC *make_object_ic_data = nullptr;

  private:
    MakeObjectIC make_object_ic[MAKE_OBJ_IC_SIZE] = {};

  public:
    // Pop `size` key/value pairs and build an object, using the per-site shape cache keyed by `site`
    Value make_object_cached(const uint8_t *site, uint32_t size);

    // return the ObjectShape for a constant-key literal site
    const ObjectShape *aot_object_shape_for_site(const uint8_t *site, uint32_t size, const uint32_t *string_indices);

#if !defined(DISABLE_JIT) && !defined(NARI_AOT_NO_INTERPRETER)
    // Count a call to `func_idx` made from JIT-compiled code and compile it once it crosses JIT_THRESHOLD.
    void note_jit_callee(uint32_t func_idx);
#endif

  private:
    // Property inline cache
    // Direct-mapped, keyed by instruction pointer's name_idx hash.
    // Each entry is a shape pointer + name_idx + slot index.
    struct PropIC {
        const ObjectShape *shape; // cached shape pointer (uniqued, stable)
        uint16_t name_idx;        // string-table index at cache time (collision discriminator)
        uint32_t slot;            // field index within shape->field_ids
    };
    static constexpr size_t PROP_IC_BITS = 4;
    static constexpr size_t PROP_IC_SIZE = 1u << PROP_IC_BITS;
    static constexpr size_t PROP_IC_MASK = PROP_IC_SIZE - 1;
    PropIC prop_ic[PROP_IC_SIZE] = {};

#ifndef DISABLE_JIT
    using JitMethodEntry = void (*)(VM *);
    JitMethodEntry resolve_jit_method(uint32_t func_idx, const CapturesList &cell_captures);
    bool invoke_jit_method(JitMethodEntry compiled, const CapturesList &cell_captures);
#endif

  public:
    // class instance tracking
    // MUST be null-initialized, gc_collect_roots reads it on every collection
    ClassInstancePtr current_instance = nullptr;
    std::string current_class_name;

    struct ClassContextScope {
        VM &vm;
        ClassInstancePtr saved_instance;
        std::string saved_class;
        ClassContextScope(VM &v, ClassInstance *inst, const std::string &cls)
            : vm(v), saved_instance(v.current_instance), saved_class(std::move(v.current_class_name)) {
            vm.current_instance = inst;
            vm.current_class_name = cls;
        }
        ~ClassContextScope() {
            vm.current_instance = saved_instance;
            vm.current_class_name = std::move(saved_class);
        }
        ClassContextScope(const ClassContextScope &) = delete;
        ClassContextScope &operator=(const ClassContextScope &) = delete;
    };

    // runtime error flag, set by JIT helpers or execute_instruction on unrecoverable error.
    bool has_error = false;
    // Last fatal panic text, for host-side recovery diagnostics.
#ifndef NARI_AOT_NO_INTERPRETER
    std::string last_runtime_error;
#else
    alignas(std::string) char last_runtime_error_storage[sizeof(std::string)];
#endif

    // Value returned by the outermost frame, captured when OP_RETURN empties the frame stack.
    Value entry_result;
    bool entry_result_set = false;

    // setjmp target for fatal runtime recovery
    std::jmp_buf *overflow_jmp = nullptr;

    // depth counter for active JIT-compiled function calls on the C++ stack
    uint32_t jit_call_depth = 0;

    // Set by JIT helpers instead of longjmping out of generated code
    bool jit_bail = false;

    // JIT-only: borrowed capture views for the current closure call.
    CaptureVec *jit_captures_raw = nullptr;
    Value *jit_capture0_raw = nullptr;
    Value *jit_capture1_raw = nullptr;
    Value *jit_capture2_raw = nullptr;

    void set_jit_captures_raw(CaptureVec *captures) {
        jit_captures_raw = captures;
        jit_capture0_raw = captures && !captures->empty() ? (*captures)[0].get() : nullptr;
        jit_capture1_raw = captures && captures->size() > 1 ? (*captures)[1].get() : nullptr;
        jit_capture2_raw = captures && captures->size() > 2 ? (*captures)[2].get() : nullptr;
    }

    // dispatch a throw to the nearest try/catch handler (returns false if uncaught)
    bool dispatch_throw(Value error);
    // report an uncatchable runtime panic and terminate execution.
    void runtime_panic(Value error);

  private:
    uint8_t *&ip() {
        return current_frame().ip;
    }

    // instruction helpers
    uint8_t read_byte() {
        return *ip()++;
    }
    uint16_t read_short() {
        uint16_t val = (ip()[0] << 8) | ip()[1];
        ip() += 2;
        return val;
    }
    int16_t read_signed_short() {
        return static_cast<int16_t>(read_short());
    }

  public:
    // these need to be accessible from JIT helpers
    ValuesList builtins;
    // InternalBuiltin id -> builtin function value.
    // Deliberately separate from `builtins`, nothing here is reachable by name from script code.
    NariVec<Value> internal_builtins;
#ifndef NARI_AOT_NO_INTERPRETER
    std::unordered_map<std::string, uint32_t> func_indices;
#else
    alignas(std::unordered_map<std::string, uint32_t>) char func_indices_storage[sizeof(std::unordered_map<std::string, uint32_t>)];
#endif
#ifdef NARI_AOT_NO_INTERPRETER
    ScriptRuntime *runtime = nullptr;
#else
    std::unique_ptr<ScriptRuntime> runtime;
#endif
    ScriptRuntime *runtime_ptr() const {
#ifdef NARI_AOT_NO_INTERPRETER
        return runtime;
#else
        return runtime.get();
#endif
    }
    bool lookup_function_index(const std::string &name, uint32_t &out) const;

    // execution
    bool execute_instruction();
    NARI_ALWAYS_INLINE void drain_to_depth(size_t depth) {
#ifdef NARI_AOT_NO_INTERPRETER
        (void)depth;
#else
        while (frames.size() > depth) {
            if (!execute_instruction()) {
                break;
            }
        }
#endif
    }
    void drain_frames();
#ifdef NARI_AOT_NO_INTERPRETER
    static VM *create_minimal(int argc, char **argv);
    int run_with_recovery(bool retry_on_caught, void (*fn)(void *), void *ctx);
    int run_minimal(void (*entry)(VM *));
#endif
    template <typename Fn>
    int run_with_recovery(bool retry_on_caught, Fn &&fn) {
        std::jmp_buf buf;
        std::jmp_buf *saved_jmp = overflow_jmp;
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
        if (jmp_val == 0 || (retry_on_caught && jmp_val == 2)) {
            fn();
        }
        overflow_jmp = saved_jmp;
        return jmp_val;
    }
#ifndef NARI_AOT_NO_INTERPRETER
    bool dispatch_call_slow(size_t args_base, size_t argc, uint16_t callee_label_idx, bool is_spread = false);
    bool dispatch_callable_value(const Value &func, std::vector<Value> &&args, const Value *receiver, const std::string *fatal_method_name);
#endif
    void handle_call_stack_overflow();
    void pack_rest_args(const Value *args, size_t argc, size_t rest_idx, size_t locals_needed);
    NARI_ALWAYS_INLINE void finish_call_frame(
        FunctionMeta *func,
        uint32_t func_idx,
        size_t slot_base,
        const Value &closure_root,
        const CapturesList &cell_captures,
        const Value *receiver
#ifndef DISABLE_JIT
        ,
        void (*compiled)(VM *)
#endif
    );
    Value call_builtin(const std::string &name, Value *argv, size_t argc);
    Value call_builtin_member(ScriptRuntime::BuiltinFn fn, Value *argv, size_t argc);
    // pushes a builtin's return value, but first promotes any pending
    // ScriptRuntime throw_flag into a bytecode-VM throw via dispatch_throw, false when the throw is uncaught.
    bool push_builtin_result(Value result);
    void call_user_function(
        uint32_t func_idx,
        const std::vector<Value> &args,
        const std::vector<Value> *captures = nullptr,
        const CapturesList &cell_captures = {},
        const Value *receiver = nullptr
    );
    // allocation-free variant: reads argc args from the top of the VM stack WITHOUT popping them.
    // The caller is responsible for popping args + func after this returns!!
    void call_user_function_stack(uint32_t func_idx, size_t args_base, size_t argc, const CapturesList &cell_captures = {}, const Value *receiver = nullptr);
    // span variant for runtime re-entry (delegate traps, FFI callbacks)
    void call_user_function_span(uint32_t func_idx, const Value *args, size_t argc, const CapturesList &cell_captures = {}, const Value *receiver = nullptr);

  public:
    VM(int argc = 0, char **argv = nullptr, bool enable_jit = true);
    ~VM();
#if !defined(DISABLE_JIT) && !defined(NARI_AOT_NO_INTERPRETER)
    jit::JitSession *jit() const {
        return jit_session.get();
    }
#endif

    // run a compiled chunk
    bool run(Chunk *compiled_chunk);

    // synchronously execute a function to completion
    Value call_function_value_sync(const Value &func_val, const std::vector<Value> &args, const Value *receiver = nullptr);
    // span variant: same concept but without making a vector
    Value call_function_value_span(const Value &func_val, const Value *args, size_t argc, const Value *receiver = nullptr);
    // synchronously run a compiled class function (field/ctor init, method, static init) to completion
    Value call_class_function_sync(uint32_t func_idx, const Value *args, size_t argc, const Value *receiver = nullptr);
#ifndef NARI_AOT_NO_INTERPRETER
    // compile `funcs` into the running chunk and run `entry_name` (backs the eval() builtin)
    Value eval_compile_run(const FuncList &funcs, const std::string &entry_name);
    // Run one REPL line: append its top-level code and run it. False if it errored.
    bool run_repl_line(const FuncList &funcs);
    // Clear frames/stack/error flags so the next REPL line starts clean.
    void reset_execution_state();
#endif
    // name -> index registration for chunk functions [from, size); also seeds JIT metadata
    void register_chunk_functions(size_t from);

    // create and return a new class instance
    Value instantiate_class(const std::string &class_name, NariVec<Value> args);
    Value instantiate_class_cached(uint32_t name_idx, const Value *args, size_t argc);

    // call a named method on a class instance
    Value call_class_method(ClassInstance *instance, const std::string &method_name, NariVec<Value> args);
    bool resolve_class_method_ic(ClassInstance *instance, uint32_t method_name_idx, uint32_t &out_func_idx, bool &out_is_private);
    void refresh_class_method_ic_jit(uint32_t method_name_idx, const ClassLayout *layout);

    // access globals, mainly used for builtins
    void set_global(const std::string &name, const Value &val);
    const Value &get_global(const std::string &name);
    // the cached function value for a module-scoped internal builtin id
    const Value &get_internal_builtin(uint16_t id);
    // OP_STR_APPEND_GLOBAL, append the popped stack value to a global string and return the updated value
    Value append_global_string(uint32_t name_idx);

    // builtin registration
    void register_builtin(const std::string &name);
    void register_all_builtins();
    void ensure_registered();

    // Optional AOT hooks, kept after layout-sensitive fields.
#ifdef NARI_AOT_NO_INTERPRETER
    using AotInstantiateClassFn = int (*)(void *, const char *, uint64_t, const void *, uint64_t, uint64_t *);
    using AotVoidHookFn = void (*)(void *);
    using AotMakeVariantFn = uint64_t (*)(void *, uint64_t, const void *, uint64_t);
    using AotDelegateCallFn = uint64_t (*)(void *, uint64_t, const void *, uint64_t);
    AotInstantiateClassFn aot_instantiate_class = nullptr;
    AotVoidHookFn aot_register_enums = nullptr;
    AotVoidHookFn aot_run_event_loop = nullptr;
    AotMakeVariantFn aot_make_variant = nullptr;
    AotDelegateCallFn aot_delegate_call = nullptr;
    bool aot_registered = false;
    void register_aot_enum_constructors();
#endif

#if !defined(DISABLE_JIT) && !defined(NARI_AOT_NO_INTERPRETER)
  private:
    // Method JIT compilation tracking
    std::unique_ptr<jit::JitSession> jit_session;
    std::unordered_map<uint32_t, uint32_t> call_counts;
    static constexpr uint32_t JIT_THRESHOLD = 50;
    // Recording observes interpreter values and property/index scratch state.
    jit::TraceRecording trace_recorder;

  public:
    // A compiled trace writes the number of loop iterations it ran here.
    uint64_t trace_last_iters = 0;

  private:
    // scratch populated during OP_GET_PROPERTY / OP_SET_PROPERTY execution while a trace is recording.
    uint32_t trace_prop_slot = 0;
    bool trace_prop_recordable = false;
    // scratch populated during OP_GET_INDEX / OP_SET_INDEX while a trace is recording.
    void *trace_arr_ptr = nullptr;
    size_t trace_arr_size_bytes = 0;
    bool trace_arr_recordable = false;
    void trace_record_step(OpCode op, const uint8_t *insn_base, size_t insn_pc, uint32_t func_idx);
#endif
};

// compile AST to bytecode
Chunk *compile_bytecode(const FuncList &functions);

// Result of appending code to a live chunk (see compile_bytecode_append).
struct AppendedCode {
    uint32_t entry_idx = UINT32_MAX;     // function to run, or UINT32_MAX for declarations-only
    std::vector<uint32_t> toplevel_idxs; // module top-levels from eval'd imports, in source order
    bool ok = true;                      // false when compilation failed (no exceptions thrown)
};

// Merge a deserialized .naric module chunk into `dest`, remapping strings and function indices
bool merge_naric_into_chunk(Chunk *dest, Chunk *src, const std::string &module_main_name, const std::vector<std::pair<std::string, std::string>> &renames = {});

// Compile extra functions into an already-running chunk, for eval().
// Safe because calls resolve by name at runtime (OP_CALL carries a name label)
AppendedCode compile_bytecode_append(Chunk *existing, const FuncList &functions, const std::string &entry_name);

// Print a full disassembly of a compiled chunk (used by naric --dump and GDB helpers).
void dump_chunk(const Chunk &chunk);
// Print one function or a module's bytecode range within <main>.
void dump_function_range(const Chunk &chunk, uint32_t func_idx, size_t begin_pc, size_t end_pc);

// collect all fields in MRO order, parent fields, then child fields.
inline void bc_collect_all_fields(const nari::ClassDecl *class_decl, std::vector<const nari::ClassField *> &all_fields) {
    if (!class_decl) {
        return;
    }
    if (!class_decl->parent_name.empty()) {
        const nari::ClassDecl *parent = Parser::get_registered_class(class_decl->parent_name);
        if (parent) {
            bc_collect_all_fields(parent, all_fields);
        }
    }
    for (const auto &field : class_decl->fields) {
        if (!field.is_static) {
            all_fields.push_back(&field);
        }
    }
}

// search class hierarchy for a method
inline const nari::ClassMethod *bc_find_method(const nari::ClassDecl *class_decl, const std::string &method_name) {
    if (!class_decl) {
        return nullptr;
    }

    for (const auto &m : class_decl->methods) {
        if (m.name == method_name) {
            return &m;
        }
    }
    if (!class_decl->parent_name.empty()) {
        const nari::ClassDecl *parent = Parser::get_registered_class(class_decl->parent_name);
        if (parent) {
            return bc_find_method(parent, method_name);
        }
    }
    return nullptr;
}

// Shared VM op bodies. These live here, not in jit_helpers.h, because the interpreter needs them in EVERY build config

// Shared arithmetic op bodies.
// These are the single definition used by both the bytecode interpreter and JIT-emitted code
inline void jit_add(VM *vm) {
    Value &b = vm->peek(0);
    Value &a = vm->peek(1);
    if (a.is_int() && b.is_int()) {
        a.set_int_checked(a.get_int() + b.get_int());
    } else if (a.is_bytes() && b.is_bytes()) {
        std::vector<uint8_t> joined(a.get_bytes().begin(), a.get_bytes().end());
        const auto &rhs = b.get_bytes();
        joined.insert(joined.end(), rhs.begin(), rhs.end());
        a = Value::make_bytes(std::move(joined));
    } else if (a.is_string() || b.is_string()) {
        a = Value::make_string(a.to_string() + b.to_string());
    } else {
        a.set_float(a.as_number() + b.as_number());
    }
    vm->stack.pop_back();
}

inline void jit_sub(VM *vm) {
    Value &b = vm->peek(0);
    Value &a = vm->peek(1);
    if (a.is_int() && b.is_int()) {
        a.set_int_checked(a.get_int() - b.get_int());
    } else {
        a.set_float(a.as_number() - b.as_number());
    }
    vm->stack.pop_back();
}

inline void jit_mul(VM *vm) {
    Value &b = vm->peek(0);
    Value &a = vm->peek(1);
    if (a.is_int() && b.is_int()) {
        // fused check: product outside int48 promotes to float in one branch
        int64_t product;
        if (NARI_UNLIKELY(mul_overflow_i48(a.get_int(), b.get_int(), &product))) {
            a.set_float(a.as_number() * b.as_number());
        } else {
            a.set_int(product);
        }
    } else {
        a.set_float(a.as_number() * b.as_number());
    }
    vm->stack.pop_back();
}

inline void jit_div(VM *vm) {
    Value &b = vm->peek(0);
    Value &a = vm->peek(1);
    double bn = b.as_number();
    if (bn == 0.0) {
        a.set_float(std::nan(""));
    } else if (a.is_int() && b.is_int()) {
        int64_t av = a.get_int(), bv = b.get_int();
        if (av == Value::INT48_MIN && bv == -1) {
            a.set_float(-static_cast<double>(Value::INT48_MIN));
        } else if (av % bv == 0) {
            a.set_int_checked(av / bv);
        } else {
            a.set_float(a.as_number() / bn);
        }
    } else {
        a.set_float(a.as_number() / bn);
    }
    vm->stack.pop_back();
}

inline void jit_mod(VM *vm) {
    Value &b = vm->peek(0);
    Value &a = vm->peek(1);
    if (a.is_int() && b.is_int()) {
        int64_t bv = b.get_int();
        if (bv == 0) {
            a.set_float(std::nan(""));
        } else {
            int64_t av = a.get_int();
            if (av == Value::INT48_MIN && bv == -1) {
                a.set_int(0);
            } else {
                a.set_int(av % bv);
            }
        }
    } else {
        a.set_float(std::fmod(a.as_number(), b.as_number()));
    }
    vm->stack.pop_back();
}

inline void jit_neg(VM *vm) {
    Value &a = vm->peek(0);
    if (a.is_int()) {
        // -INT48_MIN doesn't fit in int48; set_int_checked promotes to
        // float instead of silently wrapping. -get_int() itself is in-range
        // because get_int() returns an int48 (so its negation fits int64).
        a.set_int_checked(-a.get_int());
    } else {
        a.set_float(-a.as_number());
    }
}

// Shared by bytecode.cpp OP_FORMAT_VALUE and jit_format_value(); the bound
// check was duplicated in both. Returns true if __format_value ran -- the only
// case needing jit_abort_on_runtime_error(), which stays in the JIT wrapper
// because the interpreter must NOT longjmp out of its dispatch loop.
inline bool jit_format_value_body(VM *vm, uint32_t spec_idx) {
    Value value = vm->pop();
    if (spec_idx == 0xFFFF || spec_idx >= vm->chunk->strings.size()) {
        vm->push(Value::make_string(value.to_string()));
        return false;
    }
    VM::TempRootScope root_scope(*vm);
    root_scope.add(&value);
    Value spec_val = Value::make_string(vm->chunk->strings[spec_idx]);
    Value args[2] = {value, spec_val};
    root_scope.add(&args[1]);
    vm->push(vm->call_builtin("__format_value", args, 2));
    return true;
}

} // namespace bytecode
} // namespace nari
