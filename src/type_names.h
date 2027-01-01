#pragma once
// Shared helpers for classifying Nari type names.

#include "common_data.h"
#include "util.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace nari {
namespace type_names {

enum class Kind : uint8_t {
    Unsupported = 0,
    Any,
    Unknown,
    Int,
    Float,
    Number,
    String,
    Bool,
    Null,
    Void,
    Array,
    Object,
    Function,
    Regex,
    Bytes,
    NumberOrNull,
    IntOrNull,
    Result,
    Option,
    Error,
    FunctionType,
    PrimitiveArray,
};

struct Pattern {
    Kind kind = Kind::Unsupported;
    Kind element = Kind::Unsupported;
};

inline bool is_top_type_name(std::string_view name) noexcept {
    return name == "any" || name == "unknown";
}

inline bool is_bottom_type_name(std::string_view name) noexcept {
    return name == "never";
}

inline bool is_nullish_type_name(std::string_view name) noexcept {
    return name == "null" || name == "void";
}

inline bool is_int_type_name(std::string_view name) noexcept {
    return is_one_of(name, {"int", "i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "usize", "isize", "char"});
}

inline bool is_float_type_name(std::string_view name) noexcept {
    return is_one_of(name, {"float", "f32", "f64"});
}

inline bool is_bool_type_name(std::string_view name) noexcept {
    return name == "bool" || name == "boolean";
}

inline bool is_string_type_name(std::string_view name) noexcept {
    return name == "string" || name == "cstr";
}

inline bool is_array_alias(std::string_view name) noexcept {
    return name == "array" || name == "Array";
}

inline bool is_object_alias(std::string_view name) noexcept {
    return name == "object" || name == "Object";
}

inline bool is_handle_alias(std::string_view name) noexcept {
    return name == "handle" || name == "Handle";
}

inline bool is_pointer_alias(std::string_view name) noexcept {
    return name == "ptr" || name == "pointer";
}

inline bool is_primitive_type_name(std::string_view name) noexcept {
    return is_one_of(name, {"int",    "float",  "number",   "string", "bool",   "boolean", "null",  "void",    "any",  "unknown", "never", "array",
                            "object", "Object", "function", "regex",  "handle", "bytes",   "ptr",   "pointer", "i8",   "i16",     "i32",   "i64",
                            "u8",     "u16",    "u32",      "u64",    "f32",    "f64",     "usize", "isize",   "cstr", "char"});
}

inline std::string normalize_scalar_type_name(std::string_view name) {
    if (is_int_type_name(name)) {
        return "int";
    }
    if (is_float_type_name(name)) {
        return "float";
    }
    if (is_bool_type_name(name)) {
        return "bool";
    }
    return std::string(name);
}

inline bool is_scalar_type_name(std::string_view name) noexcept {
    return is_one_of(name, {"int", "float", "number", "bool", "null"});
}

inline bool accepts_int_element_type_name(std::string_view name) noexcept {
    return is_one_of(name, {"int", "number", "float", "any", "unknown"});
}

inline std::string_view array_suffix_element_type_name(std::string_view name) noexcept {
    if (name.size() > 2 && name.compare(name.size() - 2, 2, "[]") == 0) {
        return name.substr(0, name.size() - 2);
    }
    return {};
}

inline std::string_view array_element_type_name(std::string_view name) noexcept {
    if (std::string_view suffix = array_suffix_element_type_name(name); !suffix.empty()) {
        return suffix;
    }
    if (name.size() > 7 && starts_with(name, "Array<") && name.back() == '>') {
        return name.substr(6, name.size() - 7);
    }
    return {};
}

inline Kind base_runtime_kind(std::string_view name) noexcept {
    if (name == "any") {
        return Kind::Any;
    }
    if (name == "unknown") {
        return Kind::Unknown;
    }
    if (name == "int") {
        return Kind::Int;
    }
    if (name == "float") {
        return Kind::Float;
    }
    if (name == "number") {
        return Kind::Number;
    }
    if (name == "string") {
        return Kind::String;
    }
    if (name == "bool") {
        return Kind::Bool;
    }
    if (name == "null") {
        return Kind::Null;
    }
    if (name == "void") {
        return Kind::Void;
    }
    if (name == "array") {
        return Kind::Array;
    }
    if (name == "object") {
        return Kind::Object;
    }
    if (name == "function") {
        return Kind::Function;
    }
    if (name == "regex") {
        return Kind::Regex;
    }
    if (name == "bytes") {
        return Kind::Bytes;
    }
    return Kind::Unsupported;
}

inline Pattern classify_runtime_type_name(std::string_view name) noexcept {
    const Kind base = base_runtime_kind(name);
    if (base != Kind::Unsupported) {
        return {base, Kind::Unsupported};
    }
    if (name == "number | null") {
        return {Kind::NumberOrNull, Kind::Unsupported};
    }
    if (name == "int | null") {
        return {Kind::IntOrNull, Kind::Unsupported};
    }
    if (name == "Result" || starts_with(name, "Result<")) {
        return {Kind::Result, Kind::Unsupported};
    }
    if (name == "Option" || starts_with(name, "Option<")) {
        return {Kind::Option, Kind::Unsupported};
    }
    if (name == "Error") {
        return {Kind::Error, Kind::Unsupported};
    }
    if (!name.empty() && name[0] == '(' && name.find("=>") != std::string_view::npos && name.find('|') == std::string_view::npos &&
        name.find('<') == std::string_view::npos) {
        return {Kind::FunctionType, Kind::Unsupported};
    }
    const std::string_view element = array_suffix_element_type_name(name);
    if (!element.empty()) {
        const Kind element_kind = base_runtime_kind(element);
        switch (element_kind) {
            case Kind::Any:
            case Kind::Unknown:
            case Kind::Int:
            case Kind::Float:
            case Kind::Number:
            case Kind::String:
            case Kind::Bool:
            case Kind::Null:
            case Kind::Array:
            case Kind::Object:
            case Kind::Function:
            case Kind::Bytes:
                return {Kind::PrimitiveArray, element_kind};
            default:
                break;
        }
    }
    return {Kind::Unsupported, Kind::Unsupported};
}

inline bool is_simple_runtime_type_name(std::string_view name) noexcept {
    return classify_runtime_type_name(name).kind != Kind::Unsupported;
}

} // namespace type_names
} // namespace nari
