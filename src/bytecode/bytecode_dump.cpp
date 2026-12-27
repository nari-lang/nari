#include "bytecode.h"
#include <algorithm>
#include <cstdio>

namespace nari {
namespace bytecode {

static void dump_chunk_impl(const Chunk &chunk, int64_t selected_func, size_t begin_pc, size_t end_pc) {

    if (selected_func < 0) {
        printf("=== Nari Bytecode Dump ===\n");
        printf("Strings: %zu\n", chunk.strings.size());
        for (size_t i = 0; i < chunk.strings.size(); i++) {
            printf("  [%zu] \"%s\"\n", i, chunk.strings[i].c_str());
        }
        printf("\nFunctions: %zu (main = #%u)\n", chunk.functions.size(), chunk.main_func_idx);
    }

    for (size_t func_idx = 0; func_idx < chunk.functions.size(); func_idx++) {
        if (selected_func >= 0 && static_cast<size_t>(selected_func) != func_idx) {
            continue;
        }
        const auto &func = chunk.functions[func_idx];
        printf("\n--- Function #%zu: %s ---\n", func_idx, func.name.c_str());
        printf(
            "  params: %u, captures: %u, rest_param: %d, lambda: %s\n",
            func.param_count,
            func.capture_count,
            func.rest_param_index,
            func.is_lambda ? "yes" : "no"
        );
        printf("  locals: %zu [", func.var_names.size());
        for (size_t var_idx = 0; var_idx < func.var_names.size(); var_idx++) {
            if (var_idx > 0) {
                printf(", ");
            }
            printf("%s", func.var_names[var_idx].c_str());
        }
        printf("]\n");

        printf("  constants: %zu\n", func.constants.size());
        for (size_t constants_idx = 0; constants_idx < func.constants.size(); constants_idx++) {
            const auto &constant = func.constants[constants_idx];
            printf("  [%zu] ", constants_idx);
            switch (constant.type) {
                typedef bytecode::Constant::Type CType;
                case CType::NONE:
                    printf("none\n");
                    break;
                case CType::INT:
#ifdef _WIN32
                    printf("int(%lld)\n", constant.as_int);
#else
                    printf("int(%ld)\n", constant.as_int);
#endif
                    break;
                case CType::FLOAT:
                    printf("float(%g)\n", constant.as_float);
                    break;
                case CType::STRING:
                    printf(
                        "string(%u) \"%s\"\n",
                        constant.string_idx,
                        constant.string_idx < chunk.strings.size() ? chunk.strings[constant.string_idx].c_str() : "???"
                    );
                    break;
                case CType::FUNCTION:
                    printf("func(%u)\n", constant.func_idx);
                    break;
            }
        }

        size_t first_pc = selected_func >= 0 ? std::min(begin_pc, func.code.size()) : 0;
        size_t last_pc = selected_func >= 0 ? std::min(end_pc, func.code.size()) : func.code.size();
        printf("  code: %zu bytes (showing %zu..%zu)\n", func.code.size(), first_pc, last_pc);
        size_t ip = first_pc;
        while (ip < last_pc) {
            printf("  %04zu  ", ip);
            OpCode op = static_cast<OpCode>(func.code[ip++]);
            int operand_size = opcode_operand_size(op);

            if (op == OpCode::OP_MAKE_CLOSURE) {
                // variable-length: 2 (func_idx) + 2 (capture_count) + N*3
                uint16_t func_idx = (func.code[ip] << 8) | func.code[ip + 1];
                ip += 2;
                uint16_t capture_count = (func.code[ip] << 8) | func.code[ip + 1];
                ip += 2;
                printf("%-16s func=#%u captures=%u\n", opcode_name(op), func_idx, capture_count);
                for (uint16_t capture_index = 0; capture_index < capture_count; capture_index++) {
                    uint8_t src = func.code[ip++];
                    uint16_t idx = (func.code[ip] << 8) | func.code[ip + 1];
                    ip += 2;
                    printf("  capture[%u]: %s #%u\n", capture_index, src == 0 ? "local" : src == 1 ? "upvalue" : "global", idx);
                }
            } else if (operand_size == 0) {
                printf("%s\n", opcode_name(op));
            } else if (operand_size == 1) {
                uint8_t val = func.code[ip++];
                printf("%-16s %u\n", opcode_name(op), val);
            } else if (operand_size == 2) {
                uint16_t val = (func.code[ip] << 8) | func.code[ip + 1];
                ip += 2;
                // for jumps, show signed offset
                if (op == OpCode::OP_JUMP || op == OpCode::OP_JUMP_IF_FALSE || op == OpCode::OP_JUMP_IF_TRUE || op == OpCode::OP_JUMP_IF_NONE) {
                    int16_t sval = static_cast<int16_t>(val);
                    printf("%-16s %+d (-> %04zu)\n", opcode_name(op), sval, ip + sval);
                } else if (op == OpCode::OP_LOAD_BUILTIN) {
                    const char *bname = ScriptRuntime::internal_builtin_name(static_cast<uint16_t>(val));
                    printf("%-16s #%u (%s)\n", opcode_name(op), val, bname ? bname : "???");
                } else if (op == OpCode::OP_LOAD_GLOBAL || op == OpCode::OP_STORE_GLOBAL || op == OpCode::OP_MODULE_ENTRY ||
                           op == OpCode::OP_STR_APPEND_GLOBAL) {
                    printf("%-16s #%u", opcode_name(op), val);
                    if (val < chunk.strings.size()) {
                        printf(" (\"%s\")", chunk.strings[val].c_str());
                    }
                    printf("\n");
                } else if (op == OpCode::OP_FORMAT_VALUE) {
                    if (val == 0xFFFF) {
                        printf("%-16s default\n", opcode_name(op));
                    } else {
                        printf("%-16s #%u", opcode_name(op), val);
                        if (val < chunk.strings.size()) {
                            printf(" (\"%s\")", chunk.strings[val].c_str());
                        }
                        printf("\n");
                    }
                } else if (op == OpCode::OP_GET_PROPERTY || op == OpCode::OP_JS_GET_PROP_STATIC || op == OpCode::OP_SET_PROPERTY ||
                           op == OpCode::OP_JS_SET_PROP_STATIC || op == OpCode::OP_JS_POSTINC || op == OpCode::OP_OBJECT_SET) {
                    printf("%-16s #%u", opcode_name(op), val);
                    if (val < chunk.strings.size()) {
                        printf(" (.%s)", chunk.strings[val].c_str());
                    }
                    printf("\n");
                } else if (op == OpCode::OP_CLOSE_UPVALUES) {
                    printf("%-16s first_slot=%u\n", opcode_name(op), val);
                } else if (op == OpCode::OP_CALL_SPREAD) {
                    printf("%-16s callee=#%u", opcode_name(op), val);
                    if (val < chunk.strings.size()) {
                        printf(" (\"%s\")", chunk.strings[val].c_str());
                    }
                    printf("\n");
                } else {
                    printf("%-16s %u\n", opcode_name(op), val);
                }
            } else if (operand_size == 3) {
                if (op == OpCode::OP_CALL) {
                    uint8_t argc = func.code[ip++];
                    uint16_t label = (func.code[ip] << 8) | func.code[ip + 1];
                    ip += 2;
                    printf("%-16s argc=%u callee=#%u", opcode_name(op), argc, label);
                    if (label < chunk.strings.size()) {
                        printf(" (\"%s\")", chunk.strings[label].c_str());
                    }
                    printf("\n");
                } else {
                    uint16_t val = (func.code[ip] << 8) | func.code[ip + 1];
                    ip += 2;
                    uint8_t argc = func.code[ip++];
                    if (op == OpCode::OP_CALL_METHOD) {
                        printf("%-16s #%u", opcode_name(op), val);
                        if (val < chunk.strings.size()) {
                            printf(" (.%s)", chunk.strings[val].c_str());
                        }
                        printf(" argc=%u\n", argc);
                    } else {
                        printf("%-16s #%u argc=%u\n", opcode_name(op), val, argc);
                    }
                }
            } else if (operand_size == 4) {
                uint16_t a = (func.code[ip] << 8) | func.code[ip + 1];
                ip += 2;
                uint16_t b = (func.code[ip] << 8) | func.code[ip + 1];
                ip += 2;
                if (op == OpCode::OP_MAKE_REGEX) {
                    printf("%-16s pat=#%u", opcode_name(op), a);
                    if (a < chunk.strings.size()) {
                        printf(" (/%s/)", chunk.strings[a].c_str());
                    }
                    printf(" flags=#%u", b);
                    if (b < chunk.strings.size()) {
                        printf(" (\"%s\")", chunk.strings[b].c_str());
                    }
                    printf("\n");
                } else {
                    int16_t sa = static_cast<int16_t>(a);
                    int16_t sb = static_cast<int16_t>(b);
                    printf("%-16s catch=%+d (-> %04zu) finally=%+d (-> %04zu)\n", opcode_name(op), sa, ip - 2 + sa, sb, ip + sb);
                }
            }
        }
    }
}

void dump_chunk(const Chunk &chunk) {
    dump_chunk_impl(chunk, -1, 0, 0);
}

void dump_function_range(const Chunk &chunk, uint32_t func_idx, size_t begin_pc, size_t end_pc) {
    if (func_idx >= chunk.functions.size()) {
        return;
    }
    dump_chunk_impl(chunk, func_idx, begin_pc, end_pc);
}

} // namespace bytecode
} // namespace nari
