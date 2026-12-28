#pragma once

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#ifdef _MSC_VER
#include <corecrt_io.h> // _isatty, _fileno
#else
#include <io.h> // _isatty, _fileno
#endif
#else
#include <unistd.h> // isatty, fileno
#endif
#include "../compiler_support.h"
#include "../nari_fs.h"
#ifdef __linux__
#include <endian.h>
#endif
#if defined(__APPLE__) && defined(__MACH__)
#include <machine/endian.h>
#endif
#include <algorithm>
#include <random>
#include <string>
#include <system_error>
#include <vector>

#include "../runtime.h"
#ifndef DISABLE_HTTP
#include "../io.h"
#endif
#ifndef DISABLE_FFI
#include "../nari_ffi.h"
#endif
#include "../parser_api.h"

// Returns a human-readable type name for a Value (used in TypeError messages).
static inline std::string value_type_name(const Value &val) {
    if (val.is_none()) {
        return "null";
    }
    if (val.is_int()) {
        return "int";
    }
    if (val.is_float()) {
        return "float";
    }
    if (val.is_string()) {
        return "string";
    }
    if (val.is_bool()) {
        return "bool";
    }
    if (val.is_bytes()) {
        return "bytes";
    }
    if (val.is_array()) {
        return "array";
    }
    if (val.is_object()) {
        return "object";
    }
    if (val.is_function()) {
        return "function";
    }
    if (val.is_regex()) {
        return "regex";
    }
    if (val.is_class_instance()) {
        return val.get_class_instance()->class_name;
    }
    return "unknown";
}

// Map a std::error_code to the matching standard Error enum variant.
inline const char *std_error_kind(const std::error_code &error) {
    if (error == std::errc::no_such_file_or_directory || error == std::errc::not_a_directory) {
        return "NotFoundError";
    }
    if (error == std::errc::permission_denied) {
        return "PermissionDeniedError";
    }
    if (error == std::errc::file_exists) {
        return "AlreadyExistsError";
    }
    if (error == std::errc::invalid_argument || error == std::errc::is_a_directory) {
        return "InvalidInputError";
    }
    if (error == std::errc::timed_out) {
        return "TimeoutError";
    }
    if (error == std::errc::operation_not_supported) {
        return "UnsupportedError";
    }
    return "IoError";
}

inline const char *network_error_kind(const std::string &message) {
    if (message.find("timeout") != std::string::npos || message.find("timed out") != std::string::npos || message.find("Timeout") != std::string::npos) {
        return "TimeoutError";
    }
    return "NetworkError";
}

// Submit an async IO operation whose callback sets handle->end_time,
// handle->result (via Ok(on_ok(op)) on success or on_err(op) on failure),
// and handle->state = Completed.
template <typename OpPtr, typename OnOk, typename OnErr>
inline Value submit_async_result(ScriptRuntime *rt, const OpPtr &op, OnOk &&on_ok, OnErr &&on_err) {
    auto handle = Value::make_handle_ptr();
    handle->state = HandleData::Running;
    auto *raw_op = op.get();
    op->callback = [rt, handle, raw_op, on_ok = std::forward<OnOk>(on_ok), on_err = std::forward<OnErr>(on_err)]() mutable {
        handle->end_time = std::chrono::steady_clock::now();
        handle->result = raw_op->success ? rt->make_ok(on_ok(raw_op)) : on_err(rt, raw_op);
        handle->state = HandleData::Completed;
    };
    rt->submit_handle_io(op, handle);
    return Value::make_handle(handle);
}

#define STDLIB_VERSION "0.4.0"

// Builtin implementations are split across src/builtins/*.cpp and share this common prelude header.
