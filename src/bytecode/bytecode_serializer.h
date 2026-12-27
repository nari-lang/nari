#pragma once

#include "ast.h"
#include "bytecode.h"
#include "bytecode_verify.h"
#include "parser/parser_internal.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

namespace nari {
namespace bytecode {

/*
Nari Bytecode file format (.naric)

Header:
    magic:   4 bytes   "NARI"
    version: 2 bytes   u16 (currently 13)
    flags:   2 bytes   u16 (bit 0: class table present at end of file;
                            bit 1: module-export LUT follows the header)

Module-export LUT (present when header flags bit 1 is set):
    namespace_global:     string (mangled "__module_namespace_N__" name)
    count:                ULEB128
    for each binding:
        export_name:      string
        local_name:       string
        internal_name:    string (mangled function alias, empty for vars)
        is_function:      1 byte  u8

String table:
    count:  ULEB128
    for each string:
        length: ULEB128
        data:   N bytes string

Function table:
    count:  ULEB128
    main_func_idx: ULEB128
    for each function:
        name_length:  ULEB128
        name:  N bytes string
        param_count:  1 byte  u8
        capture_count:  2 bytes u16
        rest_param_idx: 1 byte  i8
        is_lambda:  1 byte  u8
        var_count:  ULEB128
        for each var_name:
            length: ULEB128
            data:  N bytes string
        const_count:  ULEB128
        for each constant:
            type:  1 byte  u8 (0=none, 1=int, 2=float, 3=string, 4=function)
            data:  type-specific (none=0, int=zigzag ULEB128, float=8, string/function=ULEB128)
        code_length:  ULEB128
        code:  N bytes (common u16 operands below 256 use a compact opcode alias)

Class table (present when header flags bit 0 is set):
    count: ULEB128
    for each class:
        name, parent_name, generic params, fields (name/visibility/static),
        methods (name/visibility/static/constructor/param_count/function index),
        init function index, optional static-init function index
*/

static constexpr uint8_t MAGIC[4] = { 'N', 'A', 'R', 'I' };
// v17: per-function trace names added.
// v18: per-function enum identity + origin added to metadata.
static constexpr uint16_t FORMAT_VERSION = 18;

class BytecodeSerializer {
  public:
    // serialize a compiled Chunk to a byte buffer
    static std::vector<uint8_t> serialize(const Chunk &chunk) {
        std::vector<uint8_t> buf;

        // header
        write_bytes(buf, MAGIC, 4);
        write_u16(buf, FORMAT_VERSION);
        uint16_t flags = chunk.class_init_idx.empty() ? 0u : 1u;
        const bool has_exports = !chunk.module_exports.empty() && !chunk.module_namespace_global.empty();
        if (has_exports) {
            flags |= 2u;
        }
        write_u16(buf, flags);

        // module-export LUT (importers read just this section at parse time)
        if (has_exports) {
            write_string(buf, chunk.module_namespace_global);
            write_varuint(buf, chunk.module_exports.size());
            for (const auto &binding : chunk.module_exports) {
                write_string(buf, binding.export_name);
                write_string(buf, binding.local_name);
                write_string(buf, binding.internal_name);
                write_u8(buf, binding.is_function ? 1 : 0);
            }
        }

        // string table
        write_varuint(buf, chunk.strings.size());
        for (const auto &s : chunk.strings) {
            write_string(buf, s);
        }

        // function table
        write_varuint(buf, chunk.functions.size());
        write_varuint(buf, chunk.main_func_idx);

        for (const auto &func : chunk.functions) {
            // name
            write_string(buf, func.name);
            write_string(buf, func.trace_name);
            write_string(buf, func.enum_name);
            write_string(buf, func.variant_name);
            write_u8(buf, func.variant_payload_kind);
            write_u8(buf, func.origin_module);
            write_varuint(buf, func.variant_struct_fields.size());
            for (const auto &sf : func.variant_struct_fields) {
                write_string(buf, sf);
            }

            // metadata
            write_u8(buf, func.param_count);
            write_u16(buf, func.capture_count);
            write_i8(buf, func.rest_param_index);
            write_u8(buf, func.is_lambda ? 1 : 0);
            write_u8(buf, func.js_undefined_params ? 1 : 0);
            write_u8(buf, 1); // reserved (formerly strict_mode)

            // var_names
            write_varuint(buf, func.var_names.size());
            for (const auto &vn : func.var_names) {
                write_string(buf, vn);
            }

            // constants
            write_varuint(buf, func.constants.size());
            for (const auto &c : func.constants) {
                write_u8(buf, static_cast<uint8_t>(c.type));
                switch (c.type) {
                    case Constant::Type::INT:
                        write_varint(buf, c.as_int);
                        break;
                    case Constant::Type::FLOAT:
                        write_f64(buf, c.as_float);
                        break;
                    case Constant::Type::STRING:
                        write_varuint(buf, c.string_idx);
                        break;
                    case Constant::Type::FUNCTION:
                        write_varuint(buf, c.func_idx);
                        break;
                    case Constant::Type::NONE:
                        break;
                }
            }

            // code
            std::vector<uint8_t> serialized_code = compact_code(func.code);
            write_varuint(buf, serialized_code.size());
            write_bytes(buf, serialized_code.data(), serialized_code.size());
        }

        // type declarations (for FFI struct support)
        write_varuint(buf, chunk.types.size());
        for (const auto &type : chunk.types) {
            write_string(buf, type.name);
            write_u8(buf, type.is_union ? 1 : 0);
            write_string(buf, type.alias_target); // empty string if not an alias
            write_varuint(buf, type.fields.size());
            for (const auto &field : type.fields) {
                write_string(buf, field.name);
                write_string(buf, field.type_name);
                write_u8(buf, field.is_array ? 1 : 0);
                write_u64(buf, field.fixed_array_count);
            }
        }

        // class declarations (flags bit 0). The runtime rebuilds ClassDecl /
        // ClassMethod shells so classes work without the parser/compiler.
        if (flags & 1u) {
            write_varuint(buf, chunk.class_init_idx.size());
            for (const auto &entry : chunk.class_init_idx) {
                const nari::ClassDecl *cd = entry.first;
                if (!cd) {
                    continue;
                }
                write_string(buf, cd->name);
                write_string(buf, cd->parent_name);
                write_varuint(buf, cd->generic_params.size());
                for (const auto &gp : cd->generic_params) {
                    write_string(buf, gp);
                }
                write_varuint(buf, cd->fields.size());
                for (const auto &field : cd->fields) {
                    write_string(buf, field.name);
                    write_u8(buf, static_cast<uint8_t>(field.visibility));
                    write_u8(buf, field.is_static ? 1 : 0);
                }
                write_varuint(buf, cd->methods.size());
                for (const auto &method : cd->methods) {
                    write_string(buf, method.name);
                    write_u8(buf, static_cast<uint8_t>(method.visibility));
                    write_u8(buf, method.is_static ? 1 : 0);
                    write_u8(buf, method.is_constructor ? 1 : 0);
                    write_varuint(buf, method.params.size());
                    auto mit = chunk.method_func_idx.find(&method);
                    write_varuint(buf, mit == chunk.method_func_idx.end() ? 0u : mit->second + 1u);
                }
                write_varuint(buf, entry.second);
                auto sit = chunk.class_static_init_idx.find(cd);
                if (sit == chunk.class_static_init_idx.end()) {
                    write_u8(buf, 0);
                } else {
                    write_u8(buf, 1);
                    write_varuint(buf, sit->second);
                }
            }
        }

        return buf;
    }

    // deserialize a byte buffer into a Chunk. No exceptions are thrown for
    // malformed input; any bounds or sanity failure returns nullptr.
    static Chunk *deserialize(const uint8_t *data, size_t length) {
        // header
        if (length < 8) {
            fprintf(stderr, "naric: file too small for header\n");
            return nullptr;
        }

        if (memcmp(data, MAGIC, 4) != 0) {
            fprintf(stderr, "naric: invalid magic bytes (not a .naric file)\n");
            return nullptr;
        }
        Decode d{ data, length, 4, true };

        auto malformed = []() -> Chunk * {
            fprintf(stderr, "naric: malformed or truncated file\n");
            return nullptr;
        };

        // own the Chunk via unique_ptr until the end so OOM frees it automatically
        std::unique_ptr<Chunk> chunk;
        uint16_t version = d.u16();
        if (!d.ok) {
            return malformed();
        }
        if (version != FORMAT_VERSION) {
            fprintf(stderr, "naric: unsupported format version %u (expected %u)\n", version, FORMAT_VERSION);
            return nullptr;
        }

        uint16_t flags = d.u16();
        if (!d.ok) {
            return malformed();
        }

        chunk = std::make_unique<Chunk>();

        // sanity bound for container counts to prevent huge pre-allocation from a crafted file.
        constexpr uint32_t MAX_COUNT = 1u << 20;

        // module-export LUT (flags bit 1)
        if (flags & 2u) {
            if (!read_export_section(d, chunk->module_namespace_global, chunk->module_exports)) {
                return malformed();
            }
        }

        // string table
        uint32_t string_count = d.varuint32();
        if (!d.ok || string_count > MAX_COUNT) {
            return malformed();
        }
        chunk->strings.resize(string_count);
        for (uint32_t i = 0; i < string_count; i++) {
            chunk->strings[i] = d.str();
            if (!d.ok) {
                return malformed();
            }
        }
        chunk->rebuild_string_index();

        // function table
        uint32_t func_count = d.varuint32();
        if (!d.ok || func_count > MAX_COUNT) {
            return malformed();
        }
        chunk->main_func_idx = d.varuint32();
        if (!d.ok) {
            return malformed();
        }
        chunk->functions.resize(func_count);

        for (uint32_t fi = 0; fi < func_count; fi++) {
            FunctionMeta &func = chunk->functions[fi];

            // name
            func.name = d.str();
            func.trace_name = d.str();
            func.enum_name = d.str();
            func.variant_name = d.str();
            func.variant_payload_kind = d.u8();
            func.origin_module = d.u8();
            {
                uint32_t n_fields = d.varuint32();
                if (!d.ok || n_fields > MAX_COUNT) {
                    return malformed();
                }
                for (uint32_t fi2 = 0; fi2 < n_fields; fi2++) {
                    func.variant_struct_fields.push_back(d.str());
                }
            }
            if (!d.ok) {
                return malformed();
            }

            // metadata
            func.param_count = d.u8();
            func.capture_count = d.u16();
            func.rest_param_index = d.i8();
            func.is_lambda = d.u8() != 0;
            func.js_undefined_params = d.u8() != 0;
            (void)d.u8(); // reserved (formerly strict_mode)
            if (!d.ok) {
                return malformed();
            }

            // var_names
            uint32_t var_count = d.varuint32();
            if (!d.ok || var_count > MAX_COUNT) {
                return malformed();
            }
            func.var_names.resize(var_count);
            for (uint32_t vi = 0; vi < var_count; vi++) {
                func.var_names[vi] = d.str();
                if (!d.ok) {
                    return malformed();
                }
            }

            // constants
            uint32_t const_count = d.varuint32();
            if (!d.ok || const_count > MAX_COUNT) {
                return malformed();
            }
            func.constants.resize(const_count);
            for (uint32_t ci = 0; ci < const_count; ci++) {
                Constant &c = func.constants[ci];
                c.type = static_cast<Constant::Type>(d.u8());
                if (!d.ok) {
                    return malformed();
                }
                switch (c.type) {
                    case Constant::Type::INT:
                        // go through make_int() rather than assigning as_int directly
                        c = Constant::make_int(d.varint());
                        break;
                    case Constant::Type::FLOAT:
                        c.as_float = d.f64();
                        break;
                    case Constant::Type::STRING:
                        c.string_idx = d.varuint32();
                        if (!d.ok || c.string_idx >= chunk->strings.size()) {
                            return malformed();
                        }
                        break;
                    case Constant::Type::FUNCTION:
                        c.func_idx = d.varuint32();
                        break;
                    case Constant::Type::NONE:
                        break;
                    default:
                        return malformed();
                }
                if (!d.ok) {
                    return malformed();
                }
            }

            // code
            uint32_t code_len = d.varuint32();
            // Use `code_len > length - pos` form to avoid potential
            // size_t wrap on 32-bit hosts. The (1<<26) ceiling caps the
            // allocation regardless.
            if (!d.ok || code_len > (1u << 26) || d.pos > length || code_len > length - d.pos) {
                return malformed();
            }
            if (!expand_code(data + d.pos, code_len, func.code)) {
                return malformed();
            }
            d.pos += code_len;
        }

        // type declarations (for FFI struct support)
        if (d.pos < length) {
            uint32_t type_count = d.varuint32();
            if (!d.ok || type_count > MAX_COUNT) {
                return malformed();
            }
            chunk->types.resize(type_count);
            for (uint32_t ti = 0; ti < type_count; ti++) {
                TypeInfo &type = chunk->types[ti];
                type.name = d.str();
                type.is_union = d.u8() != 0;
                type.alias_target = d.str();
                if (!d.ok) {
                    return malformed();
                }
                uint32_t field_count = d.varuint32();
                if (!d.ok || field_count > MAX_COUNT) {
                    return malformed();
                }
                type.fields.resize(field_count);
                for (uint32_t fi = 0; fi < field_count; fi++) {
                    type.fields[fi].name = d.str();
                    type.fields[fi].type_name = d.str();
                    type.fields[fi].is_array = d.u8() != 0;
                    type.fields[fi].fixed_array_count = d.u64();
                    if (!d.ok || type.fields[fi].fixed_array_count > nari::MAX_FIXED_ARRAY_COUNT) {
                        return malformed();
                    }
                }
            }
            if (!d.ok) {
                return malformed();
            }
        }

        // class declarations (flags bit 0)
        if (flags & 1u) {
            uint32_t class_count = d.varuint32();
            if (!d.ok || class_count > MAX_COUNT) {
                return malformed();
            }
            for (uint32_t ci = 0; ci < class_count; ci++) {
                std::string class_name = d.str();
                std::string parent_name = d.str();
                if (!d.ok || class_name.empty()) {
                    return malformed();
                }
                auto decl = std::make_unique<nari::ClassDecl>(class_name);
                decl->parent_name = parent_name;
                uint32_t generic_count = d.varuint32();
                if (!d.ok || generic_count > MAX_COUNT) {
                    return malformed();
                }
                decl->generic_params.resize(generic_count);
                for (uint32_t gi = 0; gi < generic_count; gi++) {
                    decl->generic_params[gi] = d.str();
                    if (!d.ok) {
                        return malformed();
                    }
                }
                uint32_t field_count = d.varuint32();
                if (!d.ok || field_count > MAX_COUNT) {
                    return malformed();
                }
                for (uint32_t fi = 0; fi < field_count; fi++) {
                    std::string field_name = d.str();
                    uint8_t visibility = d.u8();
                    bool is_static = d.u8() != 0;
                    if (!d.ok) {
                        return malformed();
                    }
                    decl->fields.emplace_back(field_name, static_cast<nari::Visibility>(visibility), nullptr);
                    decl->fields.back().is_static = is_static;
                }
                uint32_t method_count = d.varuint32();
                if (!d.ok || method_count > MAX_COUNT) {
                    return malformed();
                }
                std::vector<uint32_t> method_funcs(method_count, 0);
                for (uint32_t mi = 0; mi < method_count; mi++) {
                    std::string method_name = d.str();
                    uint8_t visibility = d.u8();
                    bool is_static = d.u8() != 0;
                    bool is_constructor = d.u8() != 0;
                    uint32_t param_count = d.varuint32();
                    uint32_t func_plus_one = d.varuint32();
                    if (!d.ok || param_count > MAX_COUNT) {
                        return malformed();
                    }
                    nari::ClassMethod method(method_name, static_cast<nari::Visibility>(visibility));
                    method.is_static = is_static;
                    method.is_constructor = is_constructor;
                    method.params.reserve(param_count);
                    for (uint32_t pi = 0; pi < param_count; pi++) {
                        method.params.emplace_back("");
                    }
                    decl->methods.push_back(std::move(method));
                    method_funcs[mi] = func_plus_one;
                }
                uint32_t init_func = d.varuint32();
                uint8_t has_static_init = d.u8();
                uint32_t static_init_func = 0;
                if (has_static_init) {
                    static_init_func = d.varuint32();
                }
                if (!d.ok || init_func >= chunk->functions.size()) {
                    return malformed();
                }
                const nari::ClassDecl *raw = decl.get();
                Parser::register_class(std::move(decl));
                for (size_t mi = 0; mi < method_funcs.size(); mi++) {
                    uint32_t func_plus_one = method_funcs[mi];
                    if (func_plus_one == 0) {
                        continue;
                    }
                    uint32_t func_idx = func_plus_one - 1;
                    if (func_idx >= chunk->functions.size()) {
                        return malformed();
                    }
                    chunk->method_func_idx[&raw->methods[mi]] = func_idx;
                }
                chunk->class_init_idx[raw] = init_func;
                if (has_static_init) {
                    if (static_init_func >= chunk->functions.size()) {
                        return malformed();
                    }
                    chunk->class_static_init_idx[raw] = static_init_func;
                }
            }
        }

#ifndef NARI_BYTECODE_ONLY
        // verify every opcode's operands reference valid constants, strings, locals, functions, and jump targets.
        if (!BytecodeVerifier::verify(*chunk)) {
            return nullptr;
        }
#endif

        // Transfer ownership to the caller (matches the pre-existing `Chunk*` return contract).
        return chunk.release();
    }

    // read only the header + module-export LUT of a .naric buffer, without deserializing the whole chunk.
    static bool read_module_export_lut(const uint8_t *data, size_t len, std::string &namespace_global, ModExportBindingList &exports) {
        namespace_global.clear();
        exports.clear();
        if (len < 8 || memcmp(data, MAGIC, 4) != 0) {
            return false;
        }
        Decode d{ data, len, 4, true };
        uint16_t version = d.u16();
        uint16_t flags = d.u16();
        if (!d.ok || version != FORMAT_VERSION) {
            return false;
        }
        if (!(flags & 2u)) {
            return true;
        }
        return read_export_section(d, namespace_global, exports);
    }

  private:
    // Reads one module-export LUT section.
    static bool has_compact_u16_alias(OpCode op) {
        if (opcode_operand_size(op) != 2) {
            return false;
        }
        switch (op) {
            case OpCode::OP_JUMP:
            case OpCode::OP_JUMP_IF_FALSE:
            case OpCode::OP_JUMP_IF_TRUE:
            case OpCode::OP_JUMP_IF_NONE:
                return false;
            default:
                return static_cast<uint8_t>(op) < 0x80;
        }
    }

    static std::vector<uint8_t> compact_code(const ByteArray &code) {
        std::vector<uint8_t> result;
        result.reserve(code.size());
        for (size_t pc = 0; pc < code.size();) {
            OpCode op = static_cast<OpCode>(code[pc]);
            size_t size = decoded_instruction_size(code, pc);
            if (size == 0) {
                result.insert(result.end(), code.begin() + pc, code.end());
                break;
            }
            if (has_compact_u16_alias(op) && code[pc + 1] == 0) {
                result.push_back(static_cast<uint8_t>(op) | 0x80);
                result.push_back(code[pc + 2]);
            } else {
                result.insert(result.end(), code.begin() + pc, code.begin() + pc + size);
            }
            pc += size;
        }
        return result;
    }

    static bool expand_code(const uint8_t *data, size_t length, ByteArray &code) {
        code.clear();
        code.reserve(length);
        for (size_t pc = 0; pc < length;) {
            uint8_t encoded_op = data[pc];
            OpCode alias_op = static_cast<OpCode>(encoded_op & 0x7f);
            if ((encoded_op & 0x80) != 0 && has_compact_u16_alias(alias_op)) {
                if (pc + 2 > length || code.size() > (1u << 26) - 3) {
                    return false;
                }
                code.push_back(static_cast<uint8_t>(alias_op));
                code.push_back(0);
                code.push_back(data[pc + 1]);
                pc += 2;
                continue;
            }

            OpCode op = static_cast<OpCode>(encoded_op);
            const OpcodeInfo *info = opcode_info(op);
            if (!info) {
                code.push_back(encoded_op);
                pc++;
                continue;
            }
            size_t size = 1 + info->operand_size;
            if (size > length - pc) {
                return false;
            }
            if (info->variable_size) {
                uint16_t capture_count = (static_cast<uint16_t>(data[pc + 3]) << 8) | data[pc + 4];
                size += static_cast<size_t>(capture_count) * 3;
                if (size > length - pc) {
                    return false;
                }
            }
            if (code.size() > (1u << 26) - size) {
                return false;
            }
            code.insert(code.end(), data + pc, data + pc + size);
            pc += size;
        }
        return true;
    }

    // write helpers (little-endian)
    static void write_bytes(std::vector<uint8_t> &buf, const uint8_t *data, size_t len) {
        buf.insert(buf.end(), data, data + len);
    }

    static void write_u8(std::vector<uint8_t> &buf, uint8_t v) {
        buf.push_back(v);
    }

    static void write_i8(std::vector<uint8_t> &buf, int8_t v) {
        buf.push_back(static_cast<uint8_t>(v));
    }

    static void write_u16(std::vector<uint8_t> &buf, uint16_t v) {
        buf.push_back(v & 0xFF);
        buf.push_back((v >> 8) & 0xFF);
    }

    static void write_varuint(std::vector<uint8_t> &buf, uint64_t v) {
        do {
            uint8_t byte = static_cast<uint8_t>(v & 0x7f);
            v >>= 7;
            buf.push_back(v ? static_cast<uint8_t>(byte | 0x80) : byte);
        } while (v);
    }

    static void write_varint(std::vector<uint8_t> &buf, int64_t v) {
        uint64_t zigzag = v >= 0 ? static_cast<uint64_t>(v) << 1 : (static_cast<uint64_t>(~v) << 1) | 1;
        write_varuint(buf, zigzag);
    }

    static void write_u64(std::vector<uint8_t> &buf, uint64_t v) {
        for (int i = 0; i < 8; i++) {
            buf.push_back(v & 0xFF);
            v >>= 8;
        }
    }

    static void write_f64(std::vector<uint8_t> &buf, double v) {
        uint64_t u;
        memcpy(&u, &v, sizeof(u));
        for (int i = 0; i < 8; i++) {
            buf.push_back(u & 0xFF);
            u >>= 8;
        }
    }

    static void write_string(std::vector<uint8_t> &buf, const std::string &s) {
        write_varuint(buf, s.size());
        write_bytes(buf, reinterpret_cast<const uint8_t *>(s.data()), s.size());
    }

    // every read has bounds checking
    struct Decode {
        const uint8_t *data = nullptr;
        size_t length = 0;
        size_t pos = 0;
        bool ok = true;

        uint8_t u8() {
            if (!ok || pos + 1 > length) {
                ok = false;
                return 0;
            }
            return data[pos++];
        }
        int8_t i8() {
            if (!ok || pos + 1 > length) {
                ok = false;
                return 0;
            }
            return static_cast<int8_t>(data[pos++]);
        }
        uint16_t u16() {
            if (!ok || pos + 2 > length) {
                ok = false;
                return 0;
            }
            uint16_t v = data[pos] | (static_cast<uint16_t>(data[pos + 1]) << 8);
            pos += 2;
            return v;
        }
        uint64_t varuint() {
            uint64_t value = 0;
            for (unsigned shift = 0; shift < 64; shift += 7) {
                if (!ok || pos + 1 > length) {
                    ok = false;
                    return 0;
                }
                uint8_t byte = data[pos++];
                if (shift == 63 && (byte & 0xfe) != 0) {
                    ok = false;
                    return 0;
                }
                value |= static_cast<uint64_t>(byte & 0x7f) << shift;
                if ((byte & 0x80) == 0) {
                    return value;
                }
            }
            ok = false;
            return 0;
        }
        uint32_t varuint32() {
            uint64_t value = varuint();
            if (!ok || value > UINT32_MAX) {
                ok = false;
                return 0;
            }
            return static_cast<uint32_t>(value);
        }
        int64_t varint() {
            uint64_t zigzag = varuint();
            if (!ok) {
                return 0;
            }
            return (zigzag & 1) ? ~static_cast<int64_t>(zigzag >> 1) : static_cast<int64_t>(zigzag >> 1);
        }
        uint64_t u64() {
            if (!ok || pos + 8 > length) {
                ok = false;
                return 0;
            }
            uint64_t v = 0;
            for (int i = 0; i < 8; i++) {
                v |= static_cast<uint64_t>(data[pos++]) << (i * 8);
            }
            return v;
        }
        double f64() {
            if (!ok || pos + 8 > length) {
                ok = false;
                return 0.0;
            }
            uint64_t u = 0;
            for (int i = 0; i < 8; i++) {
                u |= static_cast<uint64_t>(data[pos++]) << (i * 8);
            }
            double v = 0.0;
            memcpy(&v, &u, sizeof(v));
            return v;
        }
        std::string str() {
            uint32_t len = varuint32();
            // same overflow-safe formulation as the bytecode-length check.
            if (!ok || len > (1u << 24) || pos > length || len > length - pos) {
                ok = false;
                return {};
            }
            std::string s(reinterpret_cast<const char *>(data + pos), len);
            pos += len;
            return s;
        }
    };

    static bool read_export_section(Decode &d, std::string &namespace_global, ModExportBindingList &exports) {
        namespace_global = d.str();
        uint32_t count = d.varuint32();
        if (!d.ok || count == 0 || count > (1u << 20) || namespace_global.empty()) {
            return false;
        }
        exports.clear();
        std::unordered_set<std::string> seen;
        seen.reserve(count);
        for (uint32_t i = 0; i < count; i++) {
            Parser::ModuleExportBinding binding;
            binding.export_name = d.str();
            binding.local_name = d.str();
            binding.internal_name = d.str();
            binding.is_function = d.u8() != 0;
            if (!d.ok || binding.export_name.empty() || binding.local_name.empty()) {
                return false;
            }
            if (!seen.insert(binding.export_name).second) {
                return false;
            }
            exports.push_back(std::move(binding));
        }
        return d.ok;
    }
};

} // namespace bytecode
} // namespace nari
