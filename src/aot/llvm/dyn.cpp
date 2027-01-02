// Experimental in-process LLVM backend loaded at runtime.
#include "aot/llvm/dyn.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#if defined(__linux__) || defined(__APPLE__)
#include <glob.h>
#endif
#endif

namespace nari {
namespace aot {
namespace {

using LLVMBool = int;

struct LLVMOpaqueContext;
struct LLVMOpaqueModule;
struct LLVMOpaqueMemoryBuffer;
struct LLVMTarget;
struct LLVMOpaqueTargetMachine;
struct LLVMOpaqueError;
struct LLVMOpaquePassBuilderOptions;

using LLVMContextRef = LLVMOpaqueContext *;
using LLVMModuleRef = LLVMOpaqueModule *;
using LLVMMemoryBufferRef = LLVMOpaqueMemoryBuffer *;
using LLVMTargetRef = LLVMTarget *;
using LLVMTargetMachineRef = LLVMOpaqueTargetMachine *;
using LLVMErrorRef = LLVMOpaqueError *;
using LLVMPassBuilderOptionsRef = LLVMOpaquePassBuilderOptions *;

struct LlvmApi {
    LLVMContextRef (*ContextCreate)() = nullptr;
    void (*ContextDispose)(LLVMContextRef) = nullptr;
    LLVMMemoryBufferRef (*CreateMemoryBufferWithMemoryRangeCopy)(const char *, size_t, const char *) = nullptr;
    LLVMBool (*ParseIRInContext)(LLVMContextRef, LLVMMemoryBufferRef, LLVMModuleRef *, char **) = nullptr;
    void (*DisposeMessage)(char *) = nullptr;
    void (*DisposeModule)(LLVMModuleRef) = nullptr;
    const char *(*GetTarget)(LLVMModuleRef) = nullptr;
    char *(*GetDefaultTargetTriple)() = nullptr;
    char *(*NormalizeTargetTriple)(const char *) = nullptr;
    LLVMBool (*GetTargetFromTriple)(const char *, LLVMTargetRef *, char **) = nullptr;
    char *(*GetHostCPUName)() = nullptr;
    char *(*GetHostCPUFeatures)() = nullptr;
    LLVMTargetMachineRef (*CreateTargetMachine)(LLVMTargetRef, const char *, const char *, const char *, int, int, int) = nullptr;
    void (*DisposeTargetMachine)(LLVMTargetMachineRef) = nullptr;
    LLVMBool (*TargetMachineEmitToFile)(LLVMTargetMachineRef, LLVMModuleRef, const char *, int, char **) = nullptr;
    LLVMPassBuilderOptionsRef (*CreatePassBuilderOptions)() = nullptr;
    void (*DisposePassBuilderOptions)(LLVMPassBuilderOptionsRef) = nullptr;
    void (*SetLoopVectorization)(LLVMPassBuilderOptionsRef, LLVMBool) = nullptr;
    void (*SetSLPVectorization)(LLVMPassBuilderOptionsRef, LLVMBool) = nullptr;
    void (*SetLoopInterleaving)(LLVMPassBuilderOptionsRef, LLVMBool) = nullptr;
    void (*ParseCommandLineOptions)(int, const char *const *, const char *) = nullptr;
    LLVMErrorRef (*RunPasses)(LLVMModuleRef, const char *, LLVMTargetMachineRef, LLVMPassBuilderOptionsRef) = nullptr;
    char *(*GetErrorMessage)(LLVMErrorRef) = nullptr;
    void (*DisposeErrorMessage)(char *) = nullptr;
    void (*InitTargetInfo)() = nullptr;
    void (*InitTarget)() = nullptr;
    void (*InitTargetMC)() = nullptr;
    void (*InitAsmPrinter)() = nullptr;
};

struct LoadedBackend {
    void *handle = nullptr;
    LlvmApi api;
    std::string path;
};

std::mutex g_load_mutex;
bool g_load_attempted = false;
bool g_loaded = false;
LoadedBackend g_backend;
std::string g_load_error;

void *open_library(const std::string &path, std::string &error) {
#ifdef _WIN32
    HMODULE handle = LoadLibraryA(path.c_str());
    if (!handle) {
        error = "LoadLibrary failed for " + path;
    }
    return reinterpret_cast<void *>(handle);
#else
    dlerror();
    void *handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        const char *msg = dlerror();
        error = msg ? msg : ("dlopen failed for " + path);
    }
    return handle;
#endif
}

template <typename Fn>
bool resolve_symbol(void *handle, const char *name, Fn &out) {
#ifdef _WIN32
    FARPROC sym = GetProcAddress(reinterpret_cast<HMODULE>(handle), name);
    if (!sym) {
        return false;
    }
    out = reinterpret_cast<Fn>(reinterpret_cast<void *>(sym));
#else
    void *sym = dlsym(handle, name);
    if (!sym) {
        return false;
    }
    std::memcpy(&out, &sym, sizeof(out));
#endif
    return true;
}

static int llvm_path_version(const std::string &path) {
    std::string lower = path;
    for (char &c : lower) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    int best = -1;
    auto parse_at = [&](size_t pos, int &out) {
        int value = 0;
        bool found = false;
        while (pos < lower.size() && std::isdigit(static_cast<unsigned char>(lower[pos]))) {
            value = value * 10 + (lower[pos] - '0');
            pos++;
            found = true;
        }
        out = found ? value : 0;
        if (found) {
            best = std::max(best, value);
        }
    };
    auto scan_prefix = [&](const char *needle) {
        size_t pos = 0;
        const size_t len = std::strlen(needle);
        while ((pos = lower.find(needle, pos)) != std::string::npos) {
            int value = 0;
            parse_at(pos + len, value);
            pos += len;
        }
    };
    scan_prefix("llvm-");
    scan_prefix("llvm@");
    scan_prefix("llvm/");
    const size_t slash = lower.find_last_of('/');
    const std::string name = slash == std::string::npos ? lower : lower.substr(slash + 1);
    for (const char *prefix : {"llvm.so.", "llvm.", "llvm-"}) {
        const size_t pos = name.find(prefix);
        if (pos != std::string::npos) {
            int value = 0;
            parse_at(pos + std::strlen(prefix), value);
        }
    }
    return best;
}

std::vector<std::string> library_candidates() {
    std::vector<std::string> paths;
    if (const char *env = std::getenv("NARI_LLVM_DYLIB")) {
        if (*env) {
            paths.emplace_back(env);
        }
    }

#ifdef _WIN32
    char exe_path[MAX_PATH];
    DWORD n = GetModuleFileNameA(nullptr, exe_path, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::string exe(exe_path, n);
        size_t slash = exe.find_last_of("\\/");
        if (slash != std::string::npos) {
            std::string dir = exe.substr(0, slash + 1);
            paths.push_back(dir + "LLVM-C.dll");
            paths.push_back(dir + "llvm-c.dll");
            std::string root = exe.substr(0, slash);
            size_t parent_slash = root.find_last_of("\\/");
            if (parent_slash != std::string::npos) {
                std::string prefix = root.substr(0, parent_slash + 1);
                paths.push_back(prefix + "lib\\llvm\\LLVM-C.dll");
                paths.push_back(prefix + "lib/llvm/LLVM-C.dll");
                paths.push_back(prefix + "lib\\LLVM-C.dll");
                paths.push_back(prefix + "lib/LLVM-C.dll");
            }
        }
    }
    paths.push_back("LLVM-C.dll");
#else
    char exe_path[4096];
    bool have_exe = false;
#ifdef __APPLE__
    char raw_path[4096];
    uint32_t exe_size = sizeof(raw_path);
    if (_NSGetExecutablePath(raw_path, &exe_size) == 0) {
        char resolved_path[4096];
        if (::realpath(raw_path, resolved_path)) {
            std::snprintf(exe_path, sizeof(exe_path), "%s", resolved_path);
        } else {
            std::snprintf(exe_path, sizeof(exe_path), "%s", raw_path);
        }
        have_exe = true;
    }
#else
    ssize_t n = ::readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (n > 0) {
        exe_path[n] = '\0';
        have_exe = true;
    }
#endif
    std::string exe_dir;
    std::string prefix_dir;
    if (have_exe) {
        std::string exe(exe_path);
        size_t slash = exe.find_last_of('/');
        if (slash != std::string::npos) {
            exe_dir = exe.substr(0, slash + 1);
            std::string root = exe.substr(0, slash);
            size_t parent_slash = root.find_last_of('/');
            if (parent_slash != std::string::npos) {
                prefix_dir = root.substr(0, parent_slash + 1);
            }
#ifdef __APPLE__
            paths.push_back(exe_dir + "libLLVM.dylib");
            paths.push_back(exe_dir + "libLLVM-C.dylib");
#else
            paths.push_back(exe_dir + "libLLVM.so");
            paths.push_back(exe_dir + "libLLVM-C.so");
#endif
        }
    }
    if (!prefix_dir.empty()) {
#ifdef __APPLE__
        paths.push_back(prefix_dir + "lib/llvm/libLLVM.dylib");
        paths.push_back(prefix_dir + "lib/libLLVM.dylib");
#else
        paths.push_back(prefix_dir + "lib/llvm/libLLVM.so");
        paths.push_back(prefix_dir + "lib/llvm/libLLVM.so.1");
        paths.push_back(prefix_dir + "lib/libLLVM.so");
        paths.push_back(prefix_dir + "lib/libLLVM.so.1");
#endif
    }
#if defined(__linux__) || defined(__APPLE__)
    auto add_glob = [&](const std::string &pattern, std::vector<std::string> &out) {
        glob_t g{};
        if (::glob(pattern.c_str(), 0, nullptr, &g) == 0) {
            for (size_t i = 0; i < g.gl_pathc; ++i) {
                if (g.gl_pathv[i]) {
                    out.emplace_back(g.gl_pathv[i]);
                }
            }
        }
        ::globfree(&g);
    };
    if (!prefix_dir.empty()) {
#ifdef __APPLE__
        add_glob(prefix_dir + "lib/llvm/libLLVM*.dylib", paths);
        add_glob(prefix_dir + "lib/libLLVM*.dylib", paths);
#else
        add_glob(prefix_dir + "lib/llvm/libLLVM*.so*", paths);
        add_glob(prefix_dir + "lib/libLLVM*.so*", paths);
#endif
    }
    if (!exe_dir.empty()) {
#ifdef __APPLE__
        add_glob(exe_dir + "libLLVM*.dylib", paths);
#else
        add_glob(exe_dir + "libLLVM*.so*", paths);
#endif
    }
    std::vector<std::string> system_paths;
#ifdef __linux__
    for (const char *pattern : {
             "/usr/lib/llvm-*/lib/libLLVM*.so*",
             "/usr/lib/*-linux-gnu/libLLVM*.so*",
             "/usr/lib64/libLLVM*.so*",
             "/usr/lib/libLLVM*.so*",
             "/lib/*-linux-gnu/libLLVM*.so*",
             "/usr/local/lib/libLLVM*.so*",
         }) {
        add_glob(pattern, system_paths);
    }
#elif defined(__APPLE__)
    for (const char *pattern : {
             "/opt/homebrew/opt/llvm/lib/libLLVM*.dylib",
             "/opt/homebrew/opt/llvm@*/lib/libLLVM*.dylib",
             "/opt/homebrew/Cellar/llvm/*/lib/libLLVM*.dylib",
             "/opt/homebrew/Cellar/llvm@*/*/lib/libLLVM*.dylib",
             "/opt/homebrew/lib/libLLVM*.dylib",
             "/usr/local/opt/llvm/lib/libLLVM*.dylib",
             "/usr/local/opt/llvm@*/lib/libLLVM*.dylib",
             "/usr/local/Cellar/llvm/*/lib/libLLVM*.dylib",
             "/usr/local/Cellar/llvm@*/*/lib/libLLVM*.dylib",
             "/usr/local/lib/libLLVM*.dylib",
             "/opt/local/libexec/llvm-*/lib/libLLVM*.dylib",
             "/opt/local/lib/libLLVM*.dylib",
             "/Library/Developer/CommandLineTools/usr/lib/libLLVM*.dylib",
             "/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/lib/libLLVM*.dylib",
         }) {
        add_glob(pattern, system_paths);
    }
#endif
    std::stable_sort(system_paths.begin(), system_paths.end(), [](const std::string &a, const std::string &b) {
        return llvm_path_version(a) > llvm_path_version(b);
    });
    paths.insert(paths.end(), system_paths.begin(), system_paths.end());
#endif
#ifdef __APPLE__
    paths.push_back("libLLVM.dylib");
#else
    paths.push_back("libLLVM.so");
    for (int version = 23; version >= 18; --version) {
        paths.push_back("libLLVM.so." + std::to_string(version));
        paths.push_back("libLLVM.so." + std::to_string(version) + ".1");
        paths.push_back("libLLVM-" + std::to_string(version) + ".so");
        paths.push_back("libLLVM-" + std::to_string(version) + ".so.1");
    }
#endif
#endif
    return paths;
}

struct TargetInitNames {
    const char *info;
    const char *target;
    const char *mc;
    const char *asm_printer;
};

bool target_init_names(TargetInitNames &names) {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    names = {"LLVMInitializeX86TargetInfo", "LLVMInitializeX86Target", "LLVMInitializeX86TargetMC", "LLVMInitializeX86AsmPrinter"};
    return true;
#elif defined(__aarch64__) || defined(_M_ARM64)
    names = {"LLVMInitializeAArch64TargetInfo", "LLVMInitializeAArch64Target", "LLVMInitializeAArch64TargetMC", "LLVMInitializeAArch64AsmPrinter"};
    return true;
#else
    (void)names;
    return false;
#endif
}

bool load_backend_locked(std::string &error) {
    TargetInitNames init_names{};
    if (!target_init_names(init_names)) {
        error = "dynamic LLVM backend does not support this target architecture yet";
        return false;
    }

    std::vector<std::string> candidates = library_candidates();
    std::vector<std::string> errors;
    void *handle = nullptr;
    std::string opened_path;
    for (const std::string &path : candidates) {
        std::string open_error;
        handle = open_library(path, open_error);
        if (handle) {
            opened_path = path;
            break;
        }
        if (!open_error.empty()) {
            errors.push_back(path + ": " + open_error);
        }
    }
    if (!handle) {
        error = "failed to load LLVM dynamic library";
        for (const std::string &e : errors) {
            error += "\n  " + e;
        }
        return false;
    }

    LlvmApi api;
    auto required = [&](auto &fn, const char *name) -> bool {
        if (resolve_symbol(handle, name, fn)) {
            return true;
        }
        error = std::string("LLVM library is missing required symbol: ") + name;
        return false;
    };
    auto optional = [&](auto &fn, const char *name) -> void { resolve_symbol(handle, name, fn); };

    bool ok = required(api.ContextCreate, "LLVMContextCreate") && required(api.ContextDispose, "LLVMContextDispose") &&
              required(api.CreateMemoryBufferWithMemoryRangeCopy, "LLVMCreateMemoryBufferWithMemoryRangeCopy") &&
              required(api.ParseIRInContext, "LLVMParseIRInContext") && required(api.DisposeMessage, "LLVMDisposeMessage") &&
              required(api.DisposeModule, "LLVMDisposeModule") && required(api.GetTarget, "LLVMGetTarget") &&
              required(api.NormalizeTargetTriple, "LLVMNormalizeTargetTriple") && required(api.GetTargetFromTriple, "LLVMGetTargetFromTriple") &&
              required(api.GetHostCPUName, "LLVMGetHostCPUName") && required(api.CreateTargetMachine, "LLVMCreateTargetMachine") &&
              required(api.DisposeTargetMachine, "LLVMDisposeTargetMachine") && required(api.TargetMachineEmitToFile, "LLVMTargetMachineEmitToFile") &&
              required(api.CreatePassBuilderOptions, "LLVMCreatePassBuilderOptions") &&
              required(api.DisposePassBuilderOptions, "LLVMDisposePassBuilderOptions") && required(api.RunPasses, "LLVMRunPasses") &&
              required(api.GetErrorMessage, "LLVMGetErrorMessage") && required(api.DisposeErrorMessage, "LLVMDisposeErrorMessage") &&
              required(api.InitTargetInfo, init_names.info) && required(api.InitTarget, init_names.target) && required(api.InitTargetMC, init_names.mc) &&
              required(api.InitAsmPrinter, init_names.asm_printer);
    optional(api.GetDefaultTargetTriple, "LLVMGetDefaultTargetTriple");
    optional(api.GetHostCPUFeatures, "LLVMGetHostCPUFeatures");
    optional(api.SetLoopVectorization, "LLVMPassBuilderOptionsSetLoopVectorization");
    optional(api.SetSLPVectorization, "LLVMPassBuilderOptionsSetSLPVectorization");
    optional(api.SetLoopInterleaving, "LLVMPassBuilderOptionsSetLoopInterleaving");
    optional(api.ParseCommandLineOptions, "LLVMParseCommandLineOptions");
    if (!ok) {
        return false;
    }

    api.InitTargetInfo();
    api.InitTarget();
    api.InitTargetMC();
    api.InitAsmPrinter();
    if (api.ParseCommandLineOptions) {
        const char *cl_args[] = {"nari-aot", "-unroll-runtime=false"};
        api.ParseCommandLineOptions(2, cl_args, nullptr);
    }

    g_backend.handle = handle;
    g_backend.api = api;
    g_backend.path = opened_path;
    return true;
}

bool ensure_loaded(std::string &error) {
    std::lock_guard<std::mutex> lock(g_load_mutex);
    if (!g_load_attempted) {
        g_load_attempted = true;
        std::string load_error;
        g_loaded = load_backend_locked(load_error);
        if (!g_loaded) {
            g_load_error = std::move(load_error);
        }
    }
    if (!g_loaded) {
        error = g_load_error;
        return false;
    }
    return true;
}

std::string take_message(const LlvmApi &api, char *&message) {
    std::string result;
    if (message) {
        result = message;
        api.DisposeMessage(message);
        message = nullptr;
    }
    return result;
}

std::string take_error(const LlvmApi &api, LLVMErrorRef err) {
    if (!err) {
        return {};
    }
    char *message = api.GetErrorMessage(err);
    std::string result;
    if (message) {
        result = message;
        api.DisposeErrorMessage(message);
    }
    return result;
}

} // namespace

bool llvm_dyn_available(std::string &error) {
    return ensure_loaded(error);
}

std::string llvm_dyn_library_path() {
    std::lock_guard<std::mutex> lock(g_load_mutex);
    return g_loaded ? g_backend.path : std::string();
}

std::string llvm_dyn_host_cpu() {
    std::lock_guard<std::mutex> lock(g_load_mutex);
    if (!g_loaded || !g_backend.api.GetHostCPUName) {
        return {};
    }
    char *cpu = g_backend.api.GetHostCPUName();
    if (!cpu) {
        return {};
    }
    std::string result = cpu;
    g_backend.api.DisposeMessage(cpu);
    return result;
}

bool llvm_dyn_compile_module(const std::string &ir_text, const std::string &object_path, int opt_level, std::string &error) {
    if (!ensure_loaded(error)) {
        return false;
    }
    const LlvmApi &api = g_backend.api;

    LLVMContextRef context = api.ContextCreate();
    if (!context) {
        error = "LLVMContextCreate failed";
        return false;
    }
    LLVMMemoryBufferRef buffer = api.CreateMemoryBufferWithMemoryRangeCopy(ir_text.data(), ir_text.size(), "nari_aot_module");
    if (!buffer) {
        api.ContextDispose(context);
        error = "LLVMCreateMemoryBufferWithMemoryRangeCopy failed";
        return false;
    }

    LLVMModuleRef module = nullptr;
    char *parse_error = nullptr;
    if (api.ParseIRInContext(context, buffer, &module, &parse_error)) {
        error = "LLVM IR parse failed: " + take_message(api, parse_error);
        api.ContextDispose(context);
        return false;
    }

    const char *module_triple = api.GetTarget(module);
    char *default_triple = nullptr;
    if (!module_triple || !*module_triple) {
        if (api.GetDefaultTargetTriple) {
            default_triple = api.GetDefaultTargetTriple();
        }
        module_triple = default_triple ? default_triple : "";
    }
    char *triple = api.NormalizeTargetTriple(module_triple);
    if (default_triple) {
        api.DisposeMessage(default_triple);
    }
    if (!triple) {
        api.DisposeModule(module);
        api.ContextDispose(context);
        error = "LLVMNormalizeTargetTriple failed";
        return false;
    }

    LLVMTargetRef target = nullptr;
    char *target_error = nullptr;
    if (api.GetTargetFromTriple(triple, &target, &target_error)) {
        error = "LLVM target lookup failed for '" + std::string(triple) + "': " + take_message(api, target_error);
        api.DisposeMessage(triple);
        api.DisposeModule(module);
        api.ContextDispose(context);
        return false;
    }

    char *cpu = api.GetHostCPUName();
    char *features = api.GetHostCPUFeatures ? api.GetHostCPUFeatures() : nullptr;
    const int codegen_level = std::clamp(opt_level, 0, 3);
#if defined(_WIN32) || defined(__APPLE__)
    const int reloc_model = 2; // LLVMRelocPIC
#else
    const int reloc_model = 1; // LLVMRelocStatic
#endif
    LLVMTargetMachineRef target_machine = api.CreateTargetMachine(target, triple, cpu ? cpu : "", features ? features : "", codegen_level, reloc_model, 0);
    api.DisposeMessage(triple);
    if (cpu) {
        api.DisposeMessage(cpu);
    }
    if (features) {
        api.DisposeMessage(features);
    }
    if (!target_machine) {
        api.DisposeModule(module);
        api.ContextDispose(context);
        error = "LLVMCreateTargetMachine failed";
        return false;
    }

    if (opt_level > 0) {
        const int pass_count = opt_level >= 2 ? 3 : 1;
        const int pipeline_level = opt_level >= 2 ? 3 : opt_level;
        const std::string pipeline = "default<O" + std::to_string(pipeline_level) + ">";
        for (int pass = 0; pass < pass_count; ++pass) {
            LLVMPassBuilderOptionsRef options = api.CreatePassBuilderOptions();
            if (api.SetLoopVectorization) {
                api.SetLoopVectorization(options, 1);
            }
            if (api.SetSLPVectorization) {
                api.SetSLPVectorization(options, 1);
            }
            if (api.SetLoopInterleaving) {
                api.SetLoopInterleaving(options, 1);
            }
            LLVMErrorRef pass_error = api.RunPasses(module, pipeline.c_str(), target_machine, options);
            api.DisposePassBuilderOptions(options);
            if (pass_error) {
                error = "LLVM optimization failed: " + take_error(api, pass_error);
                api.DisposeTargetMachine(target_machine);
                api.DisposeModule(module);
                api.ContextDispose(context);
                return false;
            }
        }
    }

    char *emit_error = nullptr;
    if (api.TargetMachineEmitToFile(target_machine, module, object_path.c_str(), 1, &emit_error)) {
        error = "LLVM object emission failed: " + take_message(api, emit_error);
        api.DisposeTargetMachine(target_machine);
        api.DisposeModule(module);
        api.ContextDispose(context);
        return false;
    }

    api.DisposeTargetMachine(target_machine);
    api.DisposeModule(module);
    api.ContextDispose(context);
    return true;
}

} // namespace aot
} // namespace nari
