#pragma once
// Optional pure-native runtime hooks. The AOT emitter only installs pointers
// for features reachable from the compiled program so unreferenced helpers can
// be dropped by the linker.

#include <cstddef>
#include <cstdint>
#include <string>

struct Value;
class ScriptRuntime;

struct AotRuntimeHooks {
    void (*format_value)(const Value &v, bool in_container_context, std::string &out);
    void (*print_value)(const Value &v);
    void (*print_format)(Value *argvals, size_t argc);
    bool (*report_entry_error)(const ScriptRuntime &runtime, const Value &v);
    uint64_t (*run_start)(void *vm);
    uint64_t (*run_stdlib_init)(void *vm);
};
