#include "common.h"
#include "compat.h" // nari::compat::endian for the no-__BYTE_ORDER path (MSVC)
#include <iostream>
#ifndef _WIN32
#include <unistd.h> // _exit
#endif
#ifndef DISABLE_JIT
#include "jit/asmjit_jit.h"      // perf_jitdump_close
#include "jit/runtime/session.h" // jit_available
#endif

constexpr const char *get_architecture_name() {
#if defined(__EMSCRIPTEN__)
#if defined(__wasm64__)
    return "Wasm64";
#else
    return "Wasm32";
#endif

#elif defined(__x86_64__) || defined(_M_X64)
    return "X86_64";
#elif defined(__i386__) || defined(_M_IX86)
    return "X86";

#elif defined(__aarch64__) || defined(_M_ARM64)
    return "Arm64";
#elif defined(__arm__) || defined(_M_ARM)
    return "Arm";

#elif defined(__ppc64__) || defined(__PPC64__) || defined(__powerpc64__)
    return "Ppc64";
#elif defined(__ppc__) || defined(__PPC__) || defined(__powerpc__)
    return "Ppc";

#elif defined(__mips64)
    return "Mips64";
#elif defined(__mips__) || defined(__MIPS__)
    return "Mips";

#elif defined(__riscv)
#if __riscv_xlen == 32
    return "Riscv32";
#elif __riscv_xlen == 64
    return "Riscv64";
#else
    return "Riscv";
#endif

#elif defined(__loongarch__)
// +1000 social credit
#if __loongarch_grlen == 32
    return "Loongarch32";
#elif __loongarch_grlen == 64
    return "Loongarch64";
#else
    return "Loongarch";
#endif

#elif defined(__XTENSA__)
    return "Xtensa";

#elif defined(__s390x__)
    return "S390x";
#elif defined(__s390__)
    return "S390";

#elif defined(__sparcv9)
    return "Sparc64";
#elif defined(__sparc__)
    return "Sparc";

#elif defined(__sh__)
    return "Superh";
#elif defined(__AVR__)
    return "Avr";
#elif defined(__m68k__)
    return "M68k";
#elif defined(__hppa__)
    return "PaRisc";

#else
    return "UnknownArch";
#endif
}

// NOTE: jit only exists for x86_64 and arm64, since unfortunately i have very little desire and hardware to test other architectures with.
Value ScriptRuntime::builtin_platform_arch(Value *, size_t, const nari::CallExpr *) {
    return make_enum_variant("Arch", get_architecture_name());
}

constexpr const char *get_os_name() {
#if defined(__EMSCRIPTEN__)
    return "Emscripten";
#elif defined(_WIN32)
    return "Windows";
#elif defined(__ANDROID__)
    return "Android";
#elif defined(__APPLE__) && defined(__MACH__)
    return "MacOS";
#elif defined(__linux__)
    return "Linux";
#elif defined(__unix__) || defined(__unix)
    return "Unix";
#else
    return "UnknownOS";
#endif
}

Value ScriptRuntime::builtin_platform_os(Value *, size_t, const nari::CallExpr *) {
    return make_enum_variant("OS", get_os_name());
}

#ifdef __BYTE_ORDER
#if __BYTE_ORDER == __LITTLE_ENDIAN
#define ENDIAN_VARIANT "LittleEndian"
#else
#define ENDIAN_VARIANT "BigEndian"
#endif
#else
#define ENDIAN_VARIANT (nari::compat::endian::native == nari::compat::endian::little) ? "LittleEndian" : "BigEndian"
#endif

Value ScriptRuntime::builtin_platform_endianness(Value *, size_t, const nari::CallExpr *) {
    return make_enum_variant("Endianness", ENDIAN_VARIANT);
}

// __register_variant_methods(enum_name, { method: func, ... })
// Called once from the prelude; methods are shared by all values of the enum.
Value ScriptRuntime::builtin_register_variant_methods(Value *argvals, size_t argc, const nari::CallExpr *call) {
    const char *err = "__register_variant_methods expects (enum_name: string, methods: object)";
    if (argc != 2 || !argvals[0].is_string() || !argvals[1].is_object()) {
        return runtime_fatal(err, call);
    }
    const std::string enum_name = argvals[0].get_string();
#ifdef NARI_AOT_NO_INTERPRETER
    if (enum_name == "Result" || enum_name == "Option" || enum_name == "Error") {
        // Pure-native AOT seeds these methods at descriptor creation.
        return Value::none();
    }
#endif
    const ObjectObj *table = argvals[1].get_obj_ptr();
    if (!table) {
        return runtime_fatal(err, call);
    }
    NariVec<std::pair<std::string, Value>> methods;
    for (const auto &key : table->get_keys()) {
        if (const Value *v = table->get_field(key)) {
            methods.push_back({key, *v});
        }
    }
    for (auto &desc : variant_descriptors_) {
        if (desc.enum_name == enum_name) {
            desc.methods = methods;
        }
    }
    return Value::none();
}

Value ScriptRuntime::builtin_stdlib_version(Value *, size_t, const nari::CallExpr *) {
    return Value::make_string(NARI_VERSION_STR);
}

// true when jit is available, otherwise false if it's not compiled in or the STL layout ABI check fails
Value ScriptRuntime::builtin_platform_jit(Value *, size_t, const nari::CallExpr *) {
#ifndef DISABLE_JIT
    return Value::make_bool(nari::jit::jit_available());
#else
    return Value::make_bool(false);
#endif
}

#ifndef NARI_MCU
Value ScriptRuntime::builtin_platform_hostname(Value *, size_t, const nari::CallExpr *) {
    char hostname[256] = {};
    if (gethostname(hostname, sizeof(hostname) - 1) != 0) {
        return Value::make_string("");
    }
    hostname[sizeof(hostname) - 1] = '\0';
    return Value::make_string(hostname);
}
#else
Value ScriptRuntime::builtin_platform_hostname(Value *, size_t, const nari::CallExpr *) {
    return Value::make_string("generic_mcu");
}
#endif

Value ScriptRuntime::builtin_platform_getenv(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc >= 1 && argvals[0].is_string()) {
        const char *value = getenv(argvals[0].get_string().c_str());
        if (value) {
            return Value::make_string(value);
        }
    }
    return Value::make_string("");
}

#if defined(_WIN32)
#include <stdlib.h>
#define NARI_ENVIRON _environ
#else
extern char **environ;
#define NARI_ENVIRON environ
#endif

Value ScriptRuntime::builtin_platform_environ(Value *, size_t, const nari::CallExpr *) {
    // Snapshot the whole environment as a name -> value object
    Value env = Value::make_object();
    ObjectObj *oobj = env.get_obj_ptr();
    for (char **cur = NARI_ENVIRON; cur != nullptr && *cur != nullptr; ++cur) {
        std::string entry(*cur);
        size_t eq = entry.find('=');
        if (eq == std::string::npos || eq == 0) {
            continue;
        }
        oobj->set_field(entry.substr(0, eq), Value::make_string(entry.substr(eq + 1)));
    }
    return env;
}

Value ScriptRuntime::builtin_platform_cwd(Value *, size_t, const nari::CallExpr *) {
    return Value::make_string(nari::fs::current_path().string());
}

Value ScriptRuntime::builtin_platform_isatty(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc < 1 || !argvals[0].is_int()) {
        return Value::make_bool(false);
    }
    int fd = static_cast<int>(argvals[0].get_int());
#ifdef _WIN32
    return Value::make_bool(_isatty(fd) != 0);
#else
    return Value::make_bool(isatty(fd) != 0);
#endif
}

Value ScriptRuntime::builtin_process_argc(Value *, size_t, const nari::CallExpr *) {
    return Value::make_int(static_cast<int64_t>(this->process_argc));
}

// TODO?: should we cache this? array building can be expensive.
Value ScriptRuntime::builtin_process_argv(Value *, size_t, const nari::CallExpr *) {
#ifdef NARI_AOT_NO_INTERPRETER
    NariVec<Value> args;
    for (int i = 0; i < this->process_argc; ++i) {
        const char *arg = this->process_argv_raw ? this->process_argv_raw[i] : "";
        args.push_back(Value::make_string(arg ? arg : ""));
    }
    return Value::make_array(args.data(), args.size());
#else
    std::vector<Value> args;
    for (int i = 0; i < this->process_argc; ++i) {
        args.push_back(Value::make_string(this->process_argv[i]));
    }
    return Value::make_array(std::move(args));
#endif
}

Value ScriptRuntime::builtin_process_exit(Value *argvals, size_t argc, const nari::CallExpr *) {
    int exit_code = 0;
    if (argc >= 1 && argvals[0].is_int()) {
        exit_code = static_cast<int>(argvals[0].get_int());
    }
    // Stop native file work before flushing CRT streams. A pending writer may
    // hold a stream lock, and _exit bypasses both destructors and atexit hooks.
    if (io_pool) {
        io_pool->shutdown();
    }
    if (external_before_exit) {
        external_before_exit();
    }
#ifndef DISABLE_JIT
    nari::jit::perf_jitdump_close();
#endif
    fflush(stdout);
    fflush(stderr);
    fflush(nullptr);
    _exit(exit_code);
}

// Makes the stdin object for std/process. read/read_line are public
// builtins, so reuse their function values.
Value ScriptRuntime::builtin_process_stdin(Value *, size_t, const CallExpr *) {
    auto fn_value = [](ScriptRuntime *rt, const char *name) {
        BuiltinFn f = rt->lookup_builtin_member(name);
        if (!f) {
            return Value::none();
        }
        Value v = Value::make_function(name);
        v.get_function().jit_builtin_id = intern_jit_builtin(f);
        return v;
    };
    Value obj = Value::make_object();
    ObjectObj *o = obj.get_obj_ptr();
    o->set_field("read", fn_value(this, "read_all"));
    o->set_field("read_line", fn_value(this, "read_line"));
    return obj;
}

Value ScriptRuntime::builtin_process_exec(Value *argvals, size_t argc, const nari::CallExpr *) {
    if (argc >= 1 && argvals[0].is_string()) {
        std::string command = argvals[0].get_string();
        int ret = system(command.c_str());
        return Value::make_int(ret);
    }
    return Value::make_int(-1);
}

// Garbage Collector builtin functions
Value ScriptRuntime::builtin_gc_collect(Value *, size_t, const CallExpr *) {
    auto &gc = GarbageCollector::instance();

    auto roots = collect_gc_roots();
    size_t collected = gc.force_collect(roots);

    auto stats = gc.get_stats();
    auto result_gc = Value::make_object();
    ObjectObj *gc_oobj = result_gc.get_obj_ptr();

    gc_oobj->set_field("collected", Value::make_int(collected));
    gc_oobj->set_field("tracked", Value::make_int(stats.tracked_count));
    gc_oobj->set_field("totalCollections", Value::make_int(stats.total_collections));
    gc_oobj->set_field("totalCollected", Value::make_int(stats.total_collected));
    gc_oobj->set_field("totalAllocated", Value::make_int(stats.total_allocated));
    gc_oobj->set_field("peakTracked", Value::make_int(stats.peak_tracked));

    return result_gc;
}

Value ScriptRuntime::builtin_gc_stats(Value *, size_t, const CallExpr *) {
    auto &gc = GarbageCollector::instance();
    auto stats = gc.get_stats();

    auto result_gs = Value::make_object();
    ObjectObj *gs_oobj = result_gs.get_obj_ptr();

    gs_oobj->set_field("tracked", Value::make_int(stats.tracked_count));
    gs_oobj->set_field("allocationCount", Value::make_int(stats.allocation_count));
    gs_oobj->set_field("totalCollections", Value::make_int(stats.total_collections));
    gs_oobj->set_field("totalCollected", Value::make_int(stats.total_collected));
    gs_oobj->set_field("totalAllocated", Value::make_int(stats.total_allocated));
    gs_oobj->set_field("peakTracked", Value::make_int(stats.peak_tracked));
    gs_oobj->set_field("threshold", Value::make_int(stats.collection_threshold));
    gs_oobj->set_field("enabled", Value::make_bool(stats.enabled));

    return result_gs;
}

Value ScriptRuntime::builtin_gc_enable(Value *argvals, size_t argc, const CallExpr *) {
    auto &gc = GarbageCollector::instance();

    if (argc >= 1 && argvals[0].is_bool()) {
        gc.set_enabled(argvals[0].get_bool());
        return Value::make_bool(true);
    }

    return Value::make_bool(false);
}

Value ScriptRuntime::builtin_gc_set_threshold(Value *argvals, size_t argc, const CallExpr *) {
    auto &gc = GarbageCollector::instance();

    if (argc >= 1) {
        int64_t threshold = 0;
        if (argvals[0].is_int()) {
            threshold = argvals[0].get_int();
        } else if (argvals[0].is_float()) {
            threshold = static_cast<int64_t>(argvals[0].get_float());
        } else {
            return Value::make_bool(false);
        }

        if (threshold > 0) {
            gc.set_collection_threshold(static_cast<size_t>(threshold));
            return Value::make_bool(true);
        }
    }

    return Value::make_bool(false);
}

// __gc_set_memory_limit(bytes) - set artificial memory limit (0 = unlimited)
// Useful for testing how apps behave under memory constraints
Value ScriptRuntime::builtin_gc_set_memory_limit(Value *argvals, size_t argc, const CallExpr *) {
    auto &gc = GarbageCollector::instance();

    if (argc >= 1) {
        int64_t limit = 0;
        if (argvals[0].is_int()) {
            limit = argvals[0].get_int();
        } else if (argvals[0].is_float()) {
            limit = static_cast<int64_t>(argvals[0].get_float());
        } else {
            return Value::make_bool(false);
        }

        if (limit >= 0) {
            gc.set_memory_limit(static_cast<size_t>(limit));
            return Value::make_bool(true);
        }
    }

    return Value::make_bool(false);
}

// __gc_get_memory_usage() - Get estimated memory usage in bytes
Value ScriptRuntime::builtin_gc_get_memory_usage(Value *argvals, size_t argc, const CallExpr *) {
    auto &gc = GarbageCollector::instance();
    return Value::make_int(static_cast<int64_t>(gc.get_estimated_memory_usage()));
}
