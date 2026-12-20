#pragma once

// Tag stamped on AST functions by the parser.
//
// Only code parsed from the embedded stdlib (the prelude, or a `std/*` module) gets a non-None origin.
// The bytecode compiler uses it to decide whether an unresolved identifier may resolve to an internal builtin
#include <cstdint>
#include <string_view>

namespace nari {

enum class ModuleOrigin : uint8_t {
    None = 0,
    Prelude,
    Common,
    Fs,
    Net,
    Http,
    Process,
    Date,
    Hash,
    Encoding,
    Url,
    Archive,
    Serialization,
    Regex,
    Platform,
    Ffi,
};

// Map an embedded std module name to its origin.
inline ModuleOrigin module_origin_for_std_name(std::string_view name) {
    if (name == "fs") {
        return ModuleOrigin::Fs;
    }
    if (name == "net") {
        return ModuleOrigin::Net;
    }
    if (name == "http") {
        return ModuleOrigin::Http;
    }
    if (name == "process") {
        return ModuleOrigin::Process;
    }
    if (name == "date") {
        return ModuleOrigin::Date;
    }
    if (name == "hash") {
        return ModuleOrigin::Hash;
    }
    if (name == "encoding") {
        return ModuleOrigin::Encoding;
    }
    if (name == "url") {
        return ModuleOrigin::Url;
    }
    if (name == "archive") {
        return ModuleOrigin::Archive;
    }
    if (name == "serialization") {
        return ModuleOrigin::Serialization;
    }
    if (name == "regex") {
        return ModuleOrigin::Regex;
    }
    if (name == "platform") {
        return ModuleOrigin::Platform;
    }
    if (name == "ffi") {
        return ModuleOrigin::Ffi;
    }
    if (name == "prelude") {
        return ModuleOrigin::Prelude;
    }
    return ModuleOrigin::Common;
}

} // namespace nari
