#include "aot/aot_compiler.h"
#include "aot/aot_abi.h"
#include "aot/llvm/dyn.h"
#include "aot/llvm/emitter/emitter.h"

#include "bytecode/bytecode.h"
#include "bytecode/bytecode_serializer.h"
#include "core_types.h"
#include "jit/ir.h"
#include "jit/ir_build.h"
#include "jit/ir_opt.h"
#include "parser_api.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <direct.h>
#include <io.h>
#include <process.h>
#include <windows.h>
#else
#include <sys/stat.h>
#include <sys/wait.h>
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

std::string normalize_output_path(const std::string &path) {
#if defined(_WIN32)
    if (!path.empty()) {
        const size_t slash = path.find_last_of("/\\");
        const size_t name_start = slash == std::string::npos ? 0 : slash + 1;
        if (path.find('.', name_start) == std::string::npos) {
            return path + ".exe";
        }
    }
#endif
    return path;
}

static std::string aot_path_dirname(const std::string &path) {
    size_t slash = path.find_last_of("/\\");
    if (slash == std::string::npos) {
        return ".";
    }
    if (slash == 0) {
        return path.substr(0, 1);
    }
#if defined(_WIN32)
    if (slash == 2 && path[1] == ':') {
        return path.substr(0, slash + 1);
    }
#endif
    return path.substr(0, slash);
}

static std::string aot_path_join(const std::string &dir, const std::string &name) {
    if (dir.empty()) {
        return name;
    }
    if (name.empty()) {
        return dir;
    }
    char sep = '/';
#if defined(_WIN32)
    sep = '\\';
#endif
    if (dir.back() == '/' || dir.back() == '\\') {
        return dir + name;
    }
    return dir + sep + name;
}

static bool aot_path_readable(const std::string &path) {
#if defined(_WIN32)
    return _access(path.c_str(), 4) == 0;
#else
    return ::access(path.c_str(), R_OK) == 0;
#endif
}

static bool aot_path_executable(const std::string &path) {
#if defined(_WIN32)
    return _access(path.c_str(), 0) == 0;
#else
    return ::access(path.c_str(), X_OK) == 0;
#endif
}

static bool aot_path_is_dir(const std::string &path) {
#if defined(_WIN32)
    DWORD attrs = GetFileAttributesA(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

static bool aot_path_writable_dir(const std::string &path) {
    if (!aot_path_is_dir(path)) {
        return false;
    }
#if defined(_WIN32)
    return _access(path.c_str(), 2) == 0;
#else
    return ::access(path.c_str(), W_OK | X_OK) == 0;
#endif
}

static bool aot_make_dir(const std::string &path) {
#if defined(_WIN32)
    return ::_mkdir(path.c_str()) == 0 || errno == EEXIST;
#else
    return ::mkdir(path.c_str(), 0755) == 0 || errno == EEXIST;
#endif
}

static bool aot_ensure_dir(const std::string &dir) {
    if (dir.empty()) {
        return false;
    }
    std::string cur;
    size_t i = 0;
    if (dir.size() >= 2 && dir[1] == ':') {
        cur = dir.substr(0, 2);
        i = 2;
    }
    while (i < dir.size()) {
        while (i < dir.size() && (dir[i] == '/' || dir[i] == '\\')) {
            if (cur.empty() || (cur.back() != '/' && cur.back() != '\\')) {
                cur.push_back(dir[i]);
            }
            ++i;
        }
        const size_t start = i;
        while (i < dir.size() && dir[i] != '/' && dir[i] != '\\') {
            ++i;
        }
        if (i > start) {
            cur.append(dir, start, i - start);
        }
        if (!cur.empty() && !aot_path_is_dir(cur)) {
            if (!aot_make_dir(cur) && !aot_path_is_dir(cur)) {
                return false;
            }
        }
    }
    return aot_path_writable_dir(dir);
}

static void aot_remove_file(const std::string &path) {
    if (path.empty()) {
        return;
    }
#if defined(_WIN32)
    DeleteFileA(path.c_str());
#else
    ::unlink(path.c_str());
#endif
}

static bool aot_rename_file(const std::string &from, const std::string &to) {
#if defined(_WIN32)
    return MoveFileExA(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return ::rename(from.c_str(), to.c_str()) == 0;
#endif
}

static std::string aot_executable_dir() {
#if defined(_WIN32)
    char exe_path[4096];
    DWORD n = GetModuleFileNameA(nullptr, exe_path, sizeof(exe_path));
    if (n > 0 && n < sizeof(exe_path)) {
        return aot_path_dirname(std::string(exe_path, n));
    }
#elif defined(__APPLE__)
    char raw_path[4096];
    uint32_t size = sizeof(raw_path);
    if (_NSGetExecutablePath(raw_path, &size) == 0) {
        char resolved_path[4096];
        const char *exe_path = ::realpath(raw_path, resolved_path) ? resolved_path : raw_path;
        return aot_path_dirname(std::string(exe_path));
    }
#else
    char exe_path[4096];
    ssize_t n = ::readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (n > 0) {
        exe_path[n] = '\0';
        return aot_path_dirname(std::string(exe_path, static_cast<size_t>(n)));
    }
#endif
    return {};
}

static std::string find_file_in_runtime_dirs(const char *argv0, const char *filename) {
    auto check_dir = [filename](const std::string &dir) -> std::string {
        if (dir.empty()) {
            return {};
        }
        std::string cand = aot_path_join(dir, filename);
        return aot_path_readable(cand) ? cand : std::string();
    };

    const std::string exe_dir = aot_executable_dir();
    if (!exe_dir.empty()) {
        if (std::string found = check_dir(exe_dir); !found.empty()) {
            return found;
        }
        const std::string parent = aot_path_dirname(exe_dir);
        for (const char *sub : {"lib", "lib64"}) {
            if (std::string found = check_dir(aot_path_join(parent, sub)); !found.empty()) {
                return found;
            }
        }
    }

    if (argv0 && *argv0) {
        const std::string dir = aot_path_dirname(std::string(argv0));
        if (dir != ".") {
            if (std::string found = check_dir(dir); !found.empty()) {
                return found;
            }
        }
    }

#ifdef NARI_AOT_BUILD_DIR
    if (std::string found = check_dir(NARI_AOT_BUILD_DIR); !found.empty()) {
        return found;
    }
#endif

    if (aot_path_readable(filename)) {
        return std::string(filename);
    }
    return {};
}

static std::string find_runtime_library(const char *argv0, const char *base_name) {
    std::vector<std::string> candidates;
#if defined(_WIN32)
    candidates.push_back(std::string(base_name) + ".lib");
    candidates.push_back("lib" + std::string(base_name) + ".a");
    candidates.push_back(std::string(base_name) + ".a");
#else
    candidates.push_back("lib" + std::string(base_name) + ".a");
    candidates.push_back(std::string(base_name) + ".lib");
#endif
    for (const std::string &candidate : candidates) {
        if (std::string found = find_file_in_runtime_dirs(argv0, candidate.c_str()); !found.empty()) {
            return found;
        }
    }
    return {};
}

#ifdef __linux__
enum class LinuxLinkerKind {
    Mold,
    Lld,
    GnuLd,
};

struct LinuxLinkerCandidate {
    std::string path;
    LinuxLinkerKind kind = LinuxLinkerKind::Mold;
    std::vector<std::string> extra_args;
};

struct LinuxLinkTools {
    std::string linker;
    LinuxLinkerKind kind = LinuxLinkerKind::Mold;
    std::vector<std::string> linker_args;
    std::string crt1;
    std::string crti;
    std::string crtn;
    std::string crtbegin;
    std::string crtend;
    std::string dynamic_linker;
    std::string llvm_gold;
    std::string sysroot;
    std::string emulation;
    std::vector<std::string> lib_dirs;
};

static std::string linux_find_on_path(const char *name);

static std::string linux_lower_copy(std::string value) {
    for (char &c : value) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return value;
}

static std::string linux_basename(const std::string &path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

static LinuxLinkerKind linux_linker_kind_for_path(const std::string &path) {
    const std::string base = linux_lower_copy(linux_basename(path));
    if (base.find("mold") != std::string::npos) {
        return LinuxLinkerKind::Mold;
    }
    if (base.find("lld") != std::string::npos) {
        return LinuxLinkerKind::Lld;
    }
    return LinuxLinkerKind::GnuLd;
}

static void linux_finalize_linker_candidate(LinuxLinkerCandidate &candidate) {
    if (candidate.kind == LinuxLinkerKind::Lld && linux_lower_copy(linux_basename(candidate.path)) == "lld") {
        candidate.extra_args = {"-flavor", "gnu"};
    }
}

static void linux_add_linker_candidate(std::vector<LinuxLinkerCandidate> &candidates, const std::string &path, LinuxLinkerKind kind) {
    if (path.empty() || !aot_path_executable(path)) {
        return;
    }
    for (const auto &candidate : candidates) {
        if (candidate.path == path) {
            return;
        }
    }
    LinuxLinkerCandidate candidate;
    candidate.path = path;
    candidate.kind = kind;
    linux_finalize_linker_candidate(candidate);
    candidates.push_back(std::move(candidate));
}

static void
linux_collect_linkers(const char *argv0, std::initializer_list<const char *> names, LinuxLinkerKind kind, std::vector<LinuxLinkerCandidate> &candidates) {
    for (const char *name : names) {
        linux_add_linker_candidate(candidates, find_file_in_runtime_dirs(argv0, name), kind);
        linux_add_linker_candidate(candidates, linux_find_on_path(name), kind);
    }
}

static bool linux_resolve_linker_spec(const char *argv0, const std::string &spec, LinuxLinkerCandidate &candidate) {
    const std::string lower = linux_lower_copy(spec);
    std::vector<LinuxLinkerCandidate> candidates;
    if (lower == "mold") {
        linux_collect_linkers(argv0, {"ld.mold", "mold"}, LinuxLinkerKind::Mold, candidates);
        for (const char *path : {"/usr/bin/ld.mold", "/usr/bin/mold", "/usr/local/bin/mold"}) {
            linux_add_linker_candidate(candidates, path, LinuxLinkerKind::Mold);
        }
    } else if (lower == "lld") {
        linux_collect_linkers(argv0, {"ld.lld", "lld"}, LinuxLinkerKind::Lld, candidates);
        for (const char *path : {"/usr/bin/ld.lld", "/usr/local/bin/ld.lld", "/usr/bin/lld"}) {
            linux_add_linker_candidate(candidates, path, LinuxLinkerKind::Lld);
        }
    } else if (lower == "ld" || lower == "bfd" || lower == "gnu" || lower == "ld.bfd") {
        linux_collect_linkers(argv0, {"ld.bfd", "ld"}, LinuxLinkerKind::GnuLd, candidates);
        for (const char *path : {"/usr/bin/ld.bfd", "/usr/bin/ld", "/usr/local/bin/ld"}) {
            linux_add_linker_candidate(candidates, path, LinuxLinkerKind::GnuLd);
        }
    } else {
        std::string path;
        if (spec.find('/') != std::string::npos) {
            path = spec;
        } else {
            path = linux_find_on_path(spec.c_str());
        }
        if (!path.empty()) {
            linux_add_linker_candidate(candidates, path, linux_linker_kind_for_path(path));
        }
    }
    if (candidates.empty()) {
        return false;
    }
    candidate = std::move(candidates.front());
    return true;
}

static std::vector<std::string> linux_glob(const char *pattern) {
    std::vector<std::string> result;
    glob_t g{};
    if (::glob(pattern, 0, nullptr, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; ++i) {
            if (g.gl_pathv[i]) {
                result.emplace_back(g.gl_pathv[i]);
            }
        }
    }
    ::globfree(&g);
    return result;
}

static std::string linux_find_on_path(const char *name) {
    const char *env = std::getenv("PATH");
    if (!env || !*env) {
        return {};
    }
    const std::string value(env);
    size_t start = 0;
    while (start <= value.size()) {
        const size_t end = value.find(':', start);
        const std::string dir = value.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!dir.empty()) {
            const std::string candidate = aot_path_join(dir, name);
            if (aot_path_executable(candidate)) {
                return candidate;
            }
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return {};
}

static bool linux_find_in_dirs(const std::vector<std::string> &dirs, const char *name, std::string &out) {
    for (const std::string &dir : dirs) {
        std::string path = aot_path_join(dir, name);
        if (aot_path_readable(path)) {
            out = std::move(path);
            return true;
        }
    }
    return false;
}

static bool resolve_linux_link_tools(const char *argv0, LinuxLinkTools &tools, std::string &error) {
    LinuxLinkerCandidate selected;
    bool have_selected = false;
    bool prefer_mold = false;
    std::vector<LinuxLinkerCandidate> mold_candidates;
    std::vector<LinuxLinkerCandidate> lld_candidates;
    std::vector<LinuxLinkerCandidate> bfd_candidates;

    if (const char *env = std::getenv("NARI_AOT_LINKER")) {
        if (*env) {
            if (!linux_resolve_linker_spec(argv0, env, selected)) {
                error = "requested AOT linker not found: " + std::string(env);
                return false;
            }
            have_selected = true;
        }
    }
    if (!have_selected) {
        if (const char *env = std::getenv("NARI_MOLD")) {
            if (*env) {
                const size_t before = mold_candidates.size();
                linux_add_linker_candidate(mold_candidates, env, LinuxLinkerKind::Mold);
                if (mold_candidates.size() > before) {
                    prefer_mold = true;
                }
            }
        }
        linux_collect_linkers(argv0, {"ld.mold", "mold"}, LinuxLinkerKind::Mold, mold_candidates);
        for (const char *path : {"/usr/bin/ld.mold", "/usr/bin/mold", "/usr/local/bin/mold"}) {
            linux_add_linker_candidate(mold_candidates, path, LinuxLinkerKind::Mold);
        }
        linux_collect_linkers(argv0, {"ld.lld", "lld"}, LinuxLinkerKind::Lld, lld_candidates);
        for (const char *path : {"/usr/bin/ld.lld", "/usr/local/bin/ld.lld", "/usr/bin/lld"}) {
            linux_add_linker_candidate(lld_candidates, path, LinuxLinkerKind::Lld);
        }
        linux_collect_linkers(argv0, {"ld.bfd", "ld"}, LinuxLinkerKind::GnuLd, bfd_candidates);
        for (const char *path : {"/usr/bin/ld.bfd", "/usr/bin/ld", "/usr/local/bin/ld"}) {
            linux_add_linker_candidate(bfd_candidates, path, LinuxLinkerKind::GnuLd);
        }
    }

    if (const char *env = std::getenv("NARI_AOT_SYSROOT")) {
        if (*env) {
            tools.sysroot = env;
        }
    }
#if defined(__aarch64__)
    tools.emulation = "aarch64linux";
#else
    tools.emulation = "elf_x86_64";
#endif

    std::vector<std::string> dirs;
#if defined(__aarch64__)
    if (tools.sysroot.empty() && aot_path_readable("/usr/aarch64-linux-gnu/lib")) {
        tools.sysroot = "/usr/aarch64-linux-gnu";
    }
    if (!tools.sysroot.empty() && tools.sysroot != "/") {
        for (const char *sub : {"lib", "lib64", "usr/lib", "usr/lib64"}) {
            const std::string dir = aot_path_join(tools.sysroot, sub);
            if (aot_path_is_dir(dir)) {
                dirs.push_back(dir);
            }
        }
    }
    for (const char *dir : {"/usr/lib/aarch64-linux-gnu", "/lib/aarch64-linux-gnu", "/usr/lib64", "/lib64", "/usr/lib", "/lib", "/usr/local/lib"}) {
        if (aot_path_is_dir(dir)) {
            dirs.emplace_back(dir);
        }
    }
#else
    for (const char *dir : {"/usr/lib/x86_64-linux-gnu", "/usr/lib64", "/lib/x86_64-linux-gnu", "/lib64", "/usr/lib", "/lib", "/usr/local/lib"}) {
        if (aot_path_is_dir(dir)) {
            dirs.emplace_back(dir);
        }
    }
#endif

    std::string crt_dir;
#if defined(__x86_64__)
    const char *gcc_crt_patterns[] = {
        "/usr/lib/gcc/x86_64-linux-gnu/*/crtbegin.o",
        "/usr/lib/gcc/x86_64-pc-linux-gnu/*/crtbegin.o",
        "/usr/lib/gcc/x86_64*-linux-gnu/*/crtbegin.o",
    };
#elif defined(__aarch64__)
    const char *gcc_crt_patterns[] = {
        "/usr/lib/gcc/aarch64-linux-gnu/*/crtbegin.o",
        "/usr/lib/gcc/aarch64*-linux-gnu/*/crtbegin.o",
        "/usr/lib/gcc-cross/aarch64-linux-gnu/*/crtbegin.o",
    };
#else
    const char *gcc_crt_patterns[] = {nullptr};
#endif
    for (const char *pattern : gcc_crt_patterns) {
        if (!pattern) {
            continue;
        }
        for (const std::string &match : linux_glob(pattern)) {
            std::string dir = aot_path_dirname(match);
            if (aot_path_readable(aot_path_join(dir, "crtend.o"))) {
                crt_dir = std::move(dir);
            }
        }
    }
    if (!crt_dir.empty()) {
        dirs.push_back(crt_dir);
        tools.crtbegin = aot_path_join(crt_dir, "crtbegin.o");
        tools.crtend = aot_path_join(crt_dir, "crtend.o");
    }

    if (!linux_find_in_dirs(dirs, "crt1.o", tools.crt1)) {
        error = "AOT linker tools not found: crt1.o is missing (install libc development files)";
        return false;
    }
    if (!linux_find_in_dirs(dirs, "crti.o", tools.crti)) {
        error = "AOT linker tools not found: crti.o is missing (install libc development files)";
        return false;
    }
    if (!linux_find_in_dirs(dirs, "crtn.o", tools.crtn)) {
        error = "AOT linker tools not found: crtn.o is missing (install libc development files)";
        return false;
    }
    if (tools.crtbegin.empty() || tools.crtend.empty()) {
        error = "AOT linker tools not found: crtbegin.o/crtend.o are missing (install gcc runtime files)";
        return false;
    }

    auto find_dynamic_linker = [&](std::initializer_list<const char *> paths) -> std::string {
        for (const char *path : paths) {
            if (!tools.sysroot.empty() && tools.sysroot != "/" && aot_path_readable(aot_path_join(tools.sysroot, path))) {
                return path;
            }
            if (aot_path_readable(path)) {
                return path;
            }
        }
        return {};
    };
#if defined(__aarch64__)
    tools.dynamic_linker =
        find_dynamic_linker({"/lib/ld-linux-aarch64.so.1", "/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1", "/usr/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1"});
#else
    tools.dynamic_linker =
        find_dynamic_linker({"/lib64/ld-linux-x86-64.so.2", "/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2", "/usr/lib64/ld-linux-x86-64.so.2"});
#endif
    if (tools.dynamic_linker.empty()) {
        error = "AOT linker tools not found: dynamic linker is missing";
        return false;
    }

    std::vector<std::string> gold_candidates;
    if (const char *env = std::getenv("NARI_LLVMGOLD")) {
        if (*env) {
            gold_candidates.emplace_back(env);
        }
    }
    std::string dyn_lib = llvm_dyn_library_path();
    if (!dyn_lib.empty()) {
        std::string dir = aot_path_dirname(dyn_lib);
        gold_candidates.push_back(aot_path_join(dir, "LLVMgold.so"));
        std::string parent = aot_path_dirname(dir);
        if (parent != dir) {
            gold_candidates.push_back(aot_path_join(parent, "LLVMgold.so"));
        }
    }
    for (const char *path : {"/usr/lib/LLVMgold.so", "/usr/lib64/LLVMgold.so", "/usr/lib/bfd-plugins/LLVMgold.so"}) {
        gold_candidates.emplace_back(path);
    }
    for (const char *pattern : {"/usr/lib/LLVMgold*.so", "/usr/lib64/LLVMgold*.so", "/usr/lib/bfd-plugins/LLVMgold*.so", "/usr/lib/llvm-*/lib/LLVMgold*.so"}) {
        for (const std::string &match : linux_glob(pattern)) {
            gold_candidates.push_back(match);
        }
    }
    for (const std::string &cand : gold_candidates) {
        if (aot_path_readable(cand)) {
            tools.llvm_gold = cand;
            break;
        }
    }

    if (!have_selected) {
        if (!mold_candidates.empty() && (prefer_mold || !tools.llvm_gold.empty() || lld_candidates.empty())) {
            selected = mold_candidates.front();
            have_selected = true;
        } else if (!lld_candidates.empty()) {
            selected = lld_candidates.front();
            have_selected = true;
        } else if (!mold_candidates.empty()) {
            selected = mold_candidates.front();
            have_selected = true;
        } else if (!bfd_candidates.empty()) {
            selected = bfd_candidates.front();
            have_selected = true;
        }
    }
    if (!have_selected) {
        error = "AOT linker tools not found (need mold, ld.lld, or ld plus CRT objects and a dynamic linker)";
        return false;
    }

    tools.linker = std::move(selected.path);
    tools.kind = selected.kind;
    tools.linker_args = std::move(selected.extra_args);
    tools.lib_dirs = std::move(dirs);
    return true;
}
#endif

#if defined(__APPLE__)
struct DarwinLinkTools {
    std::string linker;
    std::string sdk_root;
    std::string sdk_version;
    std::string min_version;
    std::string arch;
    std::string compiler_rt;
};

static std::string darwin_find_on_path(const char *name) {
    const char *env = std::getenv("PATH");
    if (!env || !*env) {
        return {};
    }
    const std::string value(env);
    size_t start = 0;
    while (start <= value.size()) {
        const size_t end = value.find(':', start);
        const std::string dir = value.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!dir.empty()) {
            const std::string candidate = aot_path_join(dir, name);
            if (aot_path_executable(candidate)) {
                return candidate;
            }
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return {};
}

static std::string darwin_capture_command(const char *command) {
    FILE *pipe = ::popen(command, "r");
    if (!pipe) {
        return {};
    }
    std::string out;
    char buffer[1024];
    while (std::fgets(buffer, sizeof(buffer), pipe)) {
        out += buffer;
    }
    const int rc = ::pclose(pipe);
    if (rc != 0) {
        return {};
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ' || out.back() == '\t')) {
        out.pop_back();
    }
    return out;
}

static std::string darwin_sdk_version_from_root(const std::string &sdk_root) {
    const size_t slash = sdk_root.find_last_of('/');
    const std::string base = slash == std::string::npos ? sdk_root : sdk_root.substr(slash + 1);
    const std::string prefix = "MacOSX";
    if (base.rfind(prefix, 0) == 0) {
        std::string version;
        for (size_t i = prefix.size(); i < base.size(); ++i) {
            const char c = base[i];
            if ((c >= '0' && c <= '9') || c == '.') {
                version.push_back(c);
            } else {
                break;
            }
        }
        if (!version.empty()) {
            return version;
        }
    }
    return {};
}

static bool resolve_darwin_link_tools(DarwinLinkTools &tools, std::string &error) {
#if defined(__aarch64__)
    tools.arch = "arm64";
#elif defined(__x86_64__)
    tools.arch = "x86_64";
#else
    error = "macOS AOT is only supported on x86_64 and arm64";
    return false;
#endif
    if (const char *env = std::getenv("NARI_AOT_LINKER")) {
        if (*env) {
            const std::string spec(env);
            if (spec.find('/') != std::string::npos) {
                if (aot_path_executable(spec)) {
                    tools.linker = spec;
                }
            } else {
                tools.linker = darwin_find_on_path(spec.c_str());
            }
            if (tools.linker.empty()) {
                error = "requested AOT linker not found: " + spec;
                return false;
            }
        }
    }
    if (tools.linker.empty() && aot_path_executable("/usr/bin/ld")) {
        tools.linker = "/usr/bin/ld";
    }
    if (tools.linker.empty()) {
        for (const char *name : {"ld", "ld64.lld"}) {
            tools.linker = darwin_find_on_path(name);
            if (!tools.linker.empty()) {
                break;
            }
        }
    }
    if (tools.linker.empty()) {
        const std::string dyn_lib = llvm_dyn_library_path();
        if (!dyn_lib.empty()) {
            const std::string dir = aot_path_dirname(dyn_lib);
            for (const std::string &candidate : {
                     aot_path_join(dir, "ld64.lld"),
                     aot_path_join(aot_path_dirname(dir), "bin/ld64.lld"),
                 }) {
                if (aot_path_executable(candidate)) {
                    tools.linker = candidate;
                    break;
                }
            }
        }
    }
    if (tools.linker.empty()) {
        error = "macOS AOT linker not found (need Xcode Command Line Tools /usr/bin/ld or ld64.lld, or set NARI_AOT_LINKER)";
        return false;
    }

    if (const char *env = std::getenv("NARI_AOT_SDKROOT")) {
        if (*env && aot_path_is_dir(env)) {
            tools.sdk_root = env;
        }
    }
    if (tools.sdk_root.empty()) {
        tools.sdk_root = darwin_capture_command("/usr/bin/xcrun --sdk macosx --show-sdk-path 2>/dev/null");
    }
    if (tools.sdk_root.empty() || !aot_path_is_dir(tools.sdk_root)) {
        for (const char *candidate : {
                 "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk",
                 "/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk",
             }) {
            if (aot_path_is_dir(candidate)) {
                tools.sdk_root = candidate;
                break;
            }
        }
    }
    if (tools.sdk_root.empty()) {
        error = "macOS SDK not found (install Xcode Command Line Tools or set NARI_AOT_SDKROOT)";
        return false;
    }

    tools.sdk_version = darwin_capture_command("/usr/bin/xcrun --sdk macosx --show-sdk-version 2>/dev/null");
    if (tools.sdk_version.empty()) {
        tools.sdk_version = darwin_sdk_version_from_root(tools.sdk_root);
    }
    if (const char *env = std::getenv("MACOSX_DEPLOYMENT_TARGET")) {
        if (*env) {
            tools.min_version = env;
        }
    }
    if (tools.min_version.empty()) {
        tools.min_version = "11.0";
    }
    if (tools.sdk_version.empty()) {
        tools.sdk_version = tools.min_version;
    }

    if (const char *env = std::getenv("NARI_AOT_COMPILER_RT")) {
        if (*env && aot_path_readable(env)) {
            tools.compiler_rt = env;
        }
    }
    if (tools.compiler_rt.empty()) {
        std::vector<std::string> patterns;
        std::string clang_path = darwin_capture_command("/usr/bin/xcrun --sdk macosx --find clang 2>/dev/null");
        if (!clang_path.empty()) {
            const std::string usr_dir = aot_path_dirname(aot_path_dirname(clang_path));
            patterns.push_back(aot_path_join(aot_path_join(aot_path_join(usr_dir, "lib"), "clang"), "*/lib/darwin/libclang_rt.osx.a"));
        }
        patterns.push_back("/Library/Developer/CommandLineTools/usr/lib/clang/*/lib/darwin/libclang_rt.osx.a");
        patterns.push_back("/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/lib/clang/*/lib/darwin/libclang_rt.osx.a");
        for (const std::string &pattern : patterns) {
            glob_t matches{};
            if (::glob(pattern.c_str(), 0, nullptr, &matches) == 0) {
                for (size_t i = 0; i < matches.gl_pathc; ++i) {
                    if (matches.gl_pathv[i] && aot_path_readable(matches.gl_pathv[i])) {
                        tools.compiler_rt = matches.gl_pathv[i];
                    }
                }
                ::globfree(&matches);
            }
            if (!tools.compiler_rt.empty()) {
                break;
            }
        }
    }
    return true;
}
#endif

#if defined(_WIN32)
struct WindowsLinkTools {
    std::string linker;
    std::string machine;
    bool is_lld = false;
    std::vector<std::string> lib_dirs;
};

static std::string find_executable_on_path(const char *name) {
    if (const char *env = std::getenv("PATH")) {
        const std::string path(env);
        size_t start = 0;
        while (start <= path.size()) {
            const size_t end = path.find(';', start);
            const std::string dir = path.substr(start, end == std::string::npos ? std::string::npos : end - start);
            if (!dir.empty()) {
                const std::string cand = aot_path_join(dir, name);
                if (aot_path_readable(cand)) {
                    return cand;
                }
            }
            if (end == std::string::npos) {
                break;
            }
            start = end + 1;
        }
    }
    return {};
}

static std::vector<std::string> windows_subdirs(const std::string &dir) {
    std::vector<std::string> result;
    WIN32_FIND_DATAA data{};
    const std::string pattern = aot_path_join(dir, "*");
    HANDLE handle = FindFirstFileA(pattern.c_str(), &data);
    if (handle == INVALID_HANDLE_VALUE) {
        return result;
    }
    do {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 && std::strcmp(data.cFileName, ".") != 0 && std::strcmp(data.cFileName, "..") != 0) {
            result.push_back(aot_path_join(dir, data.cFileName));
        }
    } while (FindNextFileA(handle, &data));
    FindClose(handle);
    return result;
}

static void append_windows_lib_dirs(const char *env_name, std::vector<std::string> &dirs) {
    const char *env = std::getenv(env_name);
    if (!env || !*env) {
        return;
    }
    const std::string value(env);
    size_t start = 0;
    while (start <= value.size()) {
        const size_t end = value.find(';', start);
        const std::string dir = value.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!dir.empty() && aot_path_is_dir(dir)) {
            dirs.push_back(dir);
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
}

static void append_portable_msvc_toolchain(const char *argv0, WindowsLinkTools &tools) {
    std::vector<std::string> roots;
#ifdef NARI_AOT_BUILD_DIR
    roots.push_back(aot_path_join(aot_path_dirname(NARI_AOT_BUILD_DIR), "msvc"));
#endif
    const std::string exe_dir = aot_executable_dir();
    if (!exe_dir.empty()) {
        roots.push_back(aot_path_join(aot_path_dirname(exe_dir), "msvc"));
    }
    if (argv0 && *argv0) {
        const std::string argv_dir = aot_path_dirname(std::string(argv0));
        if (argv_dir != ".") {
            roots.push_back(aot_path_join(aot_path_dirname(argv_dir), "msvc"));
        }
    }

    auto add_lib_dir = [&](const std::string &dir) {
        if (aot_path_is_dir(dir) && std::find(tools.lib_dirs.begin(), tools.lib_dirs.end(), dir) == tools.lib_dirs.end()) {
            tools.lib_dirs.push_back(dir);
        }
    };
    for (const std::string &root : roots) {
        if (!aot_path_is_dir(root)) {
            continue;
        }
        const std::string msvc_root = aot_path_join(aot_path_join(aot_path_join(root, "VC"), "Tools"), "MSVC");
        for (const std::string &ver_dir : windows_subdirs(msvc_root)) {
            const std::string link = aot_path_join(aot_path_join(aot_path_join(aot_path_join(ver_dir, "bin"), "Hostx64"), "x64"), "link.exe");
            if (aot_path_readable(link)) {
                if (tools.linker.empty()) {
                    tools.linker = link;
                    tools.is_lld = false;
                }
                add_lib_dir(aot_path_join(aot_path_join(ver_dir, "lib"), "x64"));
            }
        }
        const std::string sdk_root = aot_path_join(aot_path_join(aot_path_join(root, "Windows Kits"), "10"), "Lib");
        for (const std::string &sdk_dir : windows_subdirs(sdk_root)) {
            add_lib_dir(aot_path_join(aot_path_join(sdk_dir, "ucrt"), "x64"));
            add_lib_dir(aot_path_join(aot_path_join(sdk_dir, "um"), "x64"));
        }
    }
}

static bool resolve_windows_link_tools(const char *argv0, WindowsLinkTools &tools) {
#if defined(_M_ARM64) || defined(__aarch64__)
    tools.machine = "arm64";
#elif defined(_M_X64) || defined(__x86_64__)
    tools.machine = "x64";
#else
    return false;
#endif
    if (const char *env = std::getenv("NARI_LLD_LINK")) {
        if (*env && aot_path_readable(env)) {
            tools.linker = env;
            tools.is_lld = tools.linker.find("lld-link") != std::string::npos;
        }
    }
    append_windows_lib_dirs("LIB", tools.lib_dirs);
    append_windows_lib_dirs("LIBPATH", tools.lib_dirs);
    append_portable_msvc_toolchain(argv0, tools);
    if (tools.linker.empty()) {
        // Prefer link.exe so MSVC LTO archives work without lld-link.
        std::string found = find_executable_on_path("link.exe");
        if (!found.empty()) {
            tools.linker = std::move(found);
        }
    }
    if (tools.linker.empty()) {
        std::vector<std::string> candidates;
        std::string dyn_lib = llvm_dyn_library_path();
        if (!dyn_lib.empty()) {
            const std::string dir = aot_path_dirname(dyn_lib);
            candidates.push_back(aot_path_join(dir, "lld-link.exe"));
            candidates.push_back(aot_path_join(aot_path_join(dir, ".."), "bin/lld-link.exe"));
        }
        for (const char *name : {"lld-link.exe", "lld-link"}) {
            std::string found = find_file_in_runtime_dirs(argv0, name);
            if (!found.empty()) {
                candidates.push_back(std::move(found));
            }
            found = find_executable_on_path(name);
            if (!found.empty()) {
                candidates.push_back(std::move(found));
            }
        }
        for (const std::string &cand : candidates) {
            if (aot_path_readable(cand)) {
                tools.linker = cand;
                tools.is_lld = cand.find("lld-link") != std::string::npos;
                break;
            }
        }
    }
    if (tools.linker.empty()) {
        return false;
    }
    return true;
}
#endif

namespace {

struct SubsystemUsage {
    bool uses_eval = false;
    bool uses_regex = false;
    bool uses_archive = false;
    bool uses_ffi = false;
    bool uses_hash = false;
    bool uses_http = false;
    bool uses_io = false;
    bool uses_delegate = false;
};

static bool is_noop_bytecode(const nari::bytecode::FunctionMeta &fn) {
    using namespace nari::bytecode;
    for (size_t pc = 0; pc < fn.code.size();) {
        const OpCode op = static_cast<OpCode>(fn.code[pc]);
        const size_t size = decoded_instruction_size(fn.code, pc);
        if (size == 0) {
            return false;
        }
        switch (op) {
            case OpCode::OP_LOAD_NONE:
            case OpCode::OP_RETURN:
            case OpCode::OP_POP:
            case OpCode::OP_LOAD_VAR:
            case OpCode::OP_STORE_VAR:
                break;
            default:
                return false;
        }
        pc += size;
    }
    return true;
}

struct RuntimeFeatureUsage {
    AotRuntimeFeatures features;
};

// Conservative whole-program value-kind analysis for pure-native runtime
// support. Anything outside simple string/bool/null flow keeps the full
// runtime formatter.
static RuntimeFeatureUsage analyze_runtime_features(const nari::bytecode::Chunk &chunk) {
    using namespace nari::bytecode;
    RuntimeFeatureUsage result;
    AotRuntimeFeatures &f = result.features;
    f.minimal_entry = false;
    f.needs_value_format = true;
    f.needs_print_format = true;
    if (chunk.functions.empty() || chunk.main_func_idx >= chunk.functions.size()) {
        return result;
    }

    bool simple_values = true;
    bool needs_print_format = false;
    bool minimal_candidate = chunk.functions.size() == 1 && chunk.main_func_idx == 0 && chunk.types.empty() && chunk.method_func_idx.empty() &&
                             chunk.class_init_idx.empty() && chunk.class_static_init_idx.empty();

    for (const FunctionMeta &fn : chunk.functions) {
        const ByteArray &code = fn.code;
        for (size_t pc = 0; pc < code.size();) {
            const OpCode op = static_cast<OpCode>(code[pc]);
            const size_t size = decoded_instruction_size(code, pc);
            if (size == 0) {
                break;
            }
            if (op == OpCode::OP_CALL && pc + 4 <= code.size()) {
                const uint8_t argc = code[pc + 1];
                const uint16_t callee_idx = static_cast<uint16_t>((static_cast<uint16_t>(code[pc + 2]) << 8) | code[pc + 3]);
                const bool is_print = callee_idx < chunk.strings.size() && chunk.strings[callee_idx] == "print";
                if (!is_print || argc > 1) {
                    needs_print_format = true;
                }
            } else if (op == OpCode::OP_CALL_SPREAD) {
                needs_print_format = true;
            }
            pc += size;
        }
    }

    for (const FunctionMeta &fn : chunk.functions) {
        if (!fn.variant_name.empty() || fn.capture_count != 0 || fn.is_lambda) {
            simple_values = false;
            minimal_candidate = false;
        }
        if (!fn.variant_name.empty() || fn.capture_count != 0 || fn.is_lambda) {
            continue;
        }
        for (const Constant &c : fn.constants) {
            if (c.type != Constant::Type::STRING && c.type != Constant::Type::NONE) {
                simple_values = false;
                minimal_candidate = false;
            }
        }
        enum Kind : uint8_t {
            KString = 0,
            KBool = 1,
            KNone = 2,
            KPrintFn = 3
        };
        std::vector<uint8_t> stack;
        std::vector<uint8_t> locals(fn.var_names.size(), 0xFF);
        const ByteArray &code = fn.code;
        auto pop_kind = [&]() -> int {
            if (stack.empty()) {
                return -1;
            }
            const int kind = stack.back();
            stack.pop_back();
            return kind;
        };
        for (size_t pc = 0; pc < code.size() && simple_values;) {
            const OpCode op = static_cast<OpCode>(code[pc]);
            const size_t size = decoded_instruction_size(code, pc);
            if (size == 0) {
                simple_values = false;
                break;
            }
            auto read_u16 = [&](size_t off) -> uint16_t { return static_cast<uint16_t>((static_cast<uint16_t>(code[pc + off]) << 8) | code[pc + off + 1]); };
            switch (op) {
                case OpCode::OP_LOAD_CONST: {
                    if (pc + 3 > code.size()) {
                        simple_values = false;
                        break;
                    }
                    const uint16_t cidx = read_u16(1);
                    if (cidx >= fn.constants.size()) {
                        simple_values = false;
                        break;
                    }
                    const Constant &c = fn.constants[cidx];
                    if (c.type == Constant::Type::STRING) {
                        stack.push_back(KString);
                    } else if (c.type == Constant::Type::NONE) {
                        stack.push_back(KNone);
                    } else {
                        simple_values = false;
                    }
                    break;
                }
                case OpCode::OP_LOAD_VAR: {
                    if (pc + 3 > code.size()) {
                        simple_values = false;
                        break;
                    }
                    const uint16_t idx = read_u16(1);
                    if (idx >= locals.size() || locals[idx] == 0xFF) {
                        simple_values = false;
                    } else {
                        stack.push_back(locals[idx]);
                    }
                    break;
                }
                case OpCode::OP_STORE_VAR: {
                    if (pc + 3 > code.size()) {
                        simple_values = false;
                        break;
                    }
                    const uint16_t idx = read_u16(1);
                    const int kind = pop_kind();
                    if (idx >= locals.size() || kind < 0 || kind == KPrintFn) {
                        simple_values = false;
                    } else {
                        locals[idx] = static_cast<uint8_t>(kind);
                    }
                    break;
                }
                case OpCode::OP_LOAD_NONE:
                    stack.push_back(KNone);
                    break;
                case OpCode::OP_LOAD_TRUE:
                case OpCode::OP_LOAD_FALSE:
                    stack.push_back(KBool);
                    break;
                case OpCode::OP_LOAD_GLOBAL: {
                    if (pc + 3 > code.size()) {
                        simple_values = false;
                        break;
                    }
                    const uint16_t sidx = read_u16(1);
                    if (sidx < chunk.strings.size() && chunk.strings[sidx] == "print" && chunk.functions.size() == 1) {
                        stack.push_back(KPrintFn);
                    } else {
                        simple_values = false;
                    }
                    break;
                }
                case OpCode::OP_POP: {
                    if (pop_kind() < 0) {
                        simple_values = false;
                    }
                    break;
                }
                case OpCode::OP_DUP:
                    if (stack.empty()) {
                        simple_values = false;
                    } else {
                        stack.push_back(stack.back());
                    }
                    break;
                case OpCode::OP_RETURN:
                    if (!stack.empty()) {
                        pop_kind();
                    }
                    break;
                case OpCode::OP_MODULE_ENTRY:
                    break;
                case OpCode::OP_CALL: {
                    if (pc + 4 > code.size()) {
                        simple_values = false;
                        break;
                    }
                    const uint8_t argc = code[pc + 1];
                    const uint16_t callee_idx = read_u16(2);
                    const bool is_print = callee_idx < chunk.strings.size() && chunk.strings[callee_idx] == "print";
                    if (!is_print) {
                        needs_print_format = true;
                    }
                    if (argc > 1) {
                        needs_print_format = true;
                    }
                    if (stack.size() < static_cast<size_t>(argc) + 1) {
                        simple_values = false;
                        break;
                    }
                    const size_t base = stack.size() - (static_cast<size_t>(argc) + 1);
                    if (stack[base] != KPrintFn) {
                        simple_values = false;
                        break;
                    }
                    for (size_t ai = 0; ai < argc; ++ai) {
                        const uint8_t kind = stack[base + 1 + ai];
                        if (kind == KPrintFn) {
                            simple_values = false;
                            break;
                        }
                    }
                    if (!simple_values) {
                        break;
                    }
                    stack.resize(base);
                    if (is_print) {
                        stack.push_back(KNone);
                    } else {
                        simple_values = false;
                    }
                    break;
                }
                case OpCode::OP_CALL_SPREAD:
                    needs_print_format = true;
                    simple_values = false;
                    break;
                default:
                    simple_values = false;
                    break;
            }
            pc += size;
        }
        if (!simple_values) {
            minimal_candidate = false;
        }
    }

    if (!simple_values) {
        f.needs_value_format = true;
        f.minimal_entry = false;
    } else {
        f.needs_value_format = needs_print_format;
        f.minimal_entry = minimal_candidate && !needs_print_format;
    }
    f.needs_print_format = needs_print_format;
    return result;
}

static SubsystemUsage analyze_subsystems(const nari::bytecode::Chunk &chunk) {
    using namespace nari::bytecode;
    SubsystemUsage u;
    for (const std::string &s : chunk.strings) {
        if (s == "eval") {
            u.uses_eval = true;
        } else if (s == "Delegate" || s.rfind("delegate_", 0) == 0) {
            u.uses_delegate = true;
        } else if (s.rfind("__regex_", 0) == 0 || s == "Regex") {
            u.uses_regex = true;
        } else if (s.rfind("__archive_", 0) == 0 || s == "Archive") {
            u.uses_archive = true;
            u.uses_io = true;
        } else if (s.rfind("__ffi_", 0) == 0 || s == "ffi") {
            u.uses_ffi = true;
        } else if (s.rfind("__hash_", 0) == 0 || s == "Hash") {
            u.uses_hash = true;
        } else if (s.rfind("__http_", 0) == 0 || s == "HTTP" || s == "http" || s == "http_get" || s == "http_post" || s == "http_fetch" ||
                   s == "http_request" || s.rfind("__net_", 0) == 0 || s == "Net" || s == "net") {
            u.uses_http = true;
            u.uses_io = true;
        } else if (s.rfind("__fs_", 0) == 0 || s.rfind("__udp_", 0) == 0 || s == "__process_exec" || s == "__process_stdin" || s == "<std>/fs" ||
                   s == "<std>/io" || s == "<std>/net" || s == "sleep" || s == "setTimeout" || s == "setInterval" || s == "set_timeout" ||
                   s == "set_interval" || s == "clear_interval" || s == "readFile" || s == "read_file" || s == "writeFile" || s == "write_file" ||
                   s == "appendFile" || s == "append_file" || s == "listDir" || s == "list_dir" || s == "mkdirAll" || s == "mkdir_all" || s == "deleteFile" ||
                   s == "delete_file" || s == "fileExists" || s == "file_exists" || s == "isDirectory" || s == "is_directory" || s == "isSymlink" ||
                   s == "is_symlink" || s == "rename" || s == "exec" || s == "stdin") {
            u.uses_io = true;
        }
    }
    for (const FunctionMeta &fn : chunk.functions) {
        const ByteArray &code = fn.code;
        for (size_t pc = 0; pc < code.size();) {
            const OpCode op = static_cast<OpCode>(code[pc]);
            const size_t size = decoded_instruction_size(code, pc);
            if (size == 0) {
                break;
            }
            if (op == OpCode::OP_MAKE_REGEX) {
                u.uses_regex = true;
            } else if (op == OpCode::OP_SPAWN) {
                u.uses_io = true;
            }
            pc += size;
        }
    }
    // check if bytecode actually references eval
    if (u.uses_eval) {
        u.uses_eval = false;
        uint32_t eval_idx = UINT32_MAX;
        for (uint32_t i = 0; i < chunk.strings.size(); ++i) {
            if (chunk.strings[i] == "eval") {
                eval_idx = i;
                break;
            }
        }
        for (const FunctionMeta &fn : chunk.functions) {
            const ByteArray &code = fn.code;
            for (size_t pc = 0; pc < code.size();) {
                const OpCode op = static_cast<OpCode>(code[pc]);
                const size_t size = decoded_instruction_size(code, pc);
                if (size == 0) {
                    break;
                }
                if ((op == OpCode::OP_LOAD_GLOBAL || op == OpCode::OP_STORE_GLOBAL || op == OpCode::OP_STR_APPEND_GLOBAL) && pc + 3 <= code.size()) {
                    const uint16_t idx = static_cast<uint16_t>((code[pc + 1] << 8) | code[pc + 2]);
                    if (idx == eval_idx) {
                        u.uses_eval = true;
                        break;
                    }
                }
                pc += size;
            }
            if (u.uses_eval) {
                break;
            }
        }
    }
    return u;
}

// Find functions reachable from AOT entry points.
static std::vector<bool> compute_reachable_functions(const nari::bytecode::Chunk &chunk, bool uses_eval, bool include_stdlib_init = true) {
    using namespace nari::bytecode;
    const size_t nfuncs = chunk.functions.size();
    std::vector<bool> reachable(nfuncs, uses_eval);
    if (uses_eval || nfuncs == 0) {
        return reachable;
    }

    std::unordered_map<std::string, std::vector<uint32_t>> funcs_by_name;
    funcs_by_name.reserve(nfuncs);
    uint32_t main_idx = UINT32_MAX;
    uint32_t stdlib_init_idx = UINT32_MAX;
    for (uint32_t i = 0; i < nfuncs; ++i) {
        const auto &fm = chunk.functions[i];
        funcs_by_name[fm.name].push_back(i);
        if (fm.name == "<main>") {
            main_idx = i;
        } else if (fm.name == "__stdlib_init__") {
            stdlib_init_idx = i;
        }
    }
    if (main_idx == UINT32_MAX) {
        main_idx = static_cast<uint32_t>(nfuncs - 1);
    }

    std::unordered_map<std::string, std::vector<uint32_t>> class_methods;
    for (const auto &entry : Parser::get_all_registered_classes()) {
        const ClassDecl *cd = entry.second;
        if (!cd) {
            continue;
        }
        auto &vec = class_methods[cd->name];
        for (const ClassDecl *cur = cd; cur != nullptr;) {
            const std::string prefix = cur->name + ".";
            for (uint32_t i = 0; i < nfuncs; ++i) {
                if (chunk.functions[i].name.rfind(prefix, 0) == 0) {
                    vec.push_back(i);
                }
            }
            for (const auto &m : cur->methods) {
                auto it = chunk.method_func_idx.find(&m);
                if (it != chunk.method_func_idx.end() && it->second < nfuncs) {
                    vec.push_back(it->second);
                }
            }
            cur = !cur->parent_name.empty() ? Parser::get_registered_class(cur->parent_name) : nullptr;
        }
    }

    std::unordered_map<std::string, std::vector<uint32_t>> keyed_stdlib_funcs;
    std::unordered_set<uint32_t> deferred_stdlib_funcs;
    if (stdlib_init_idx != UINT32_MAX) {
        const FunctionMeta &fn = chunk.functions[stdlib_init_idx];
        const ByteArray &code = fn.code;
        std::string pending_key;
        for (size_t pc = 0; pc < code.size();) {
            const OpCode op = static_cast<OpCode>(code[pc]);
            const size_t size = decoded_instruction_size(code, pc);
            if (size == 0) {
                break;
            }
            if (op == OpCode::OP_LOAD_CONST && pc + 3 <= code.size()) {
                const uint16_t cidx = static_cast<uint16_t>((code[pc + 1] << 8) | code[pc + 2]);
                if (cidx < fn.constants.size() && fn.constants[cidx].type == Constant::Type::STRING && fn.constants[cidx].string_idx < chunk.strings.size()) {
                    pending_key = chunk.strings[fn.constants[cidx].string_idx];
                } else {
                    pending_key.clear();
                }
            } else if (op == OpCode::OP_LOAD_GLOBAL && pc + 3 <= code.size() && !pending_key.empty()) {
                const uint16_t sidx = static_cast<uint16_t>((code[pc + 1] << 8) | code[pc + 2]);
                if (sidx < chunk.strings.size()) {
                    auto fit = funcs_by_name.find(chunk.strings[sidx]);
                    if (fit != funcs_by_name.end()) {
                        for (uint32_t fidx : fit->second) {
                            keyed_stdlib_funcs[pending_key].push_back(fidx);
                            deferred_stdlib_funcs.insert(fidx);
                        }
                    }
                }
                pending_key.clear();
            } else {
                pending_key.clear();
            }
            pc += size;
        }
    }

    std::queue<uint32_t> work;
    std::unordered_set<std::string> triggered_keys;
    auto mark = [&](uint32_t idx) {
        if (idx < nfuncs && !reachable[idx]) {
            reachable[idx] = true;
            work.push(idx);
        }
    };
    auto trigger_key = [&](const std::string &key) {
        if (!triggered_keys.insert(key).second) {
            return;
        }
        if (auto it = keyed_stdlib_funcs.find(key); it != keyed_stdlib_funcs.end()) {
            for (uint32_t fidx : it->second) {
                mark(fidx);
            }
        }
        if (auto cit = class_methods.find(key); cit != class_methods.end()) {
            for (uint32_t fidx : cit->second) {
                mark(fidx);
            }
        }
    };

    mark(main_idx);
    if (stdlib_init_idx != UINT32_MAX && include_stdlib_init) {
        mark(stdlib_init_idx);
    }
    if (auto sit = funcs_by_name.find("start"); sit != funcs_by_name.end()) {
        for (uint32_t fidx : sit->second) {
            mark(fidx);
        }
    }
    for (uint32_t i = 0; i < nfuncs; ++i) {
        const std::string &nm = chunk.functions[i].name;
        const std::string suffix = ".__static_init__";
        if (nm.size() >= suffix.size() && nm.compare(nm.size() - suffix.size(), suffix.size(), suffix) == 0) {
            mark(i);
        }
    }

    while (!work.empty()) {
        const uint32_t idx = work.front();
        work.pop();
        const FunctionMeta &fn = chunk.functions[idx];
        const ByteArray &code = fn.code;
        const bool is_stdlib_init = (idx == stdlib_init_idx);

        if (!is_stdlib_init) {
            for (const Constant &c : fn.constants) {
                if (c.type == Constant::Type::STRING && c.string_idx < chunk.strings.size()) {
                    trigger_key(chunk.strings[c.string_idx]);
                } else if (c.type == Constant::Type::FUNCTION) {
                    mark(c.func_idx);
                }
            }
        }

        for (size_t pc = 0; pc < code.size();) {
            const OpCode op = static_cast<OpCode>(code[pc]);
            const size_t size = decoded_instruction_size(code, pc);
            if (size == 0) {
                break;
            }
            auto read_u16 = [&](size_t off) -> uint16_t { return static_cast<uint16_t>((code[pc + off] << 8) | code[pc + off + 1]); };
            switch (op) {
                case OpCode::OP_LOAD_GLOBAL:
                case OpCode::OP_STORE_GLOBAL:
                case OpCode::OP_STR_APPEND_GLOBAL:
                    if (pc + 3 <= code.size()) {
                        const uint16_t sidx = read_u16(1);
                        if (sidx < chunk.strings.size()) {
                            const std::string &name = chunk.strings[sidx];
                            if (auto fit = funcs_by_name.find(name); fit != funcs_by_name.end()) {
                                for (uint32_t fidx : fit->second) {
                                    if (!is_stdlib_init || !deferred_stdlib_funcs.count(fidx)) {
                                        mark(fidx);
                                    }
                                }
                            }
                            if (auto cit = class_methods.find(name); cit != class_methods.end()) {
                                for (uint32_t fidx : cit->second) {
                                    mark(fidx);
                                }
                            }
                            if (!is_stdlib_init) {
                                trigger_key(name);
                            }
                        }
                    }
                    break;
                case OpCode::OP_MAKE_CLOSURE:
                    if (pc + 3 <= code.size()) {
                        mark(read_u16(1));
                    }
                    break;
                case OpCode::OP_GET_PROPERTY:
                case OpCode::OP_SET_PROPERTY:
                case OpCode::OP_CALL_METHOD:
                    if (pc + 3 <= code.size()) {
                        const uint16_t sidx = read_u16(1);
                        if (sidx < chunk.strings.size()) {
                            trigger_key(chunk.strings[sidx]);
                        }
                    }
                    break;
                case OpCode::OP_NEW_INSTANCE:
                    if (pc + 3 <= code.size()) {
                        const uint16_t sidx = read_u16(1);
                        if (sidx < chunk.strings.size()) {
                            if (auto cit = class_methods.find(chunk.strings[sidx]); cit != class_methods.end()) {
                                for (uint32_t fidx : cit->second) {
                                    mark(fidx);
                                }
                            }
                        }
                    }
                    break;
                default:
                    break;
            }
            pc += size;
        }
    }
    return reachable;
}

// scalar replacement for non-escaping local object literals
// replace MakeObject and property loads with direct local slots when safe
static bool scalar_replace_local_objects(nari::jit::ir::Func &f, const nari::bytecode::FunctionMeta &fm) {
    using namespace nari::jit::ir;
    if (f.blocks.empty() || f.num_slots <= f.num_params) {
        return false;
    }

    // count value uses and track local slot reads and writes
    std::vector<uint32_t> val_uses(f.insts.size(), 0);
    std::vector<ValueId> slot_store_val(f.num_slots, InvalidValue);
    std::vector<uint32_t> slot_write_count(f.num_slots, 0);
    std::vector<bool> slot_bad(f.num_slots, false);
    for (uint32_t s = 0; s < f.num_params && s < f.num_slots; ++s) {
        slot_bad[s] = true;
    }
    for (uint32_t s = 0; s < f.captured_local_slots.size() && s < f.num_slots; ++s) {
        if (f.captured_local_slots[s]) {
            slot_bad[s] = true;
        }
    }

    for (const Block &b : f.blocks) {
        auto scan = [&](ValueId vid) {
            const Inst &in = f.inst(vid);
            for (ValueId op : in.operands) {
                if (op >= 0 && static_cast<size_t>(op) < val_uses.size()) {
                    val_uses[op]++;
                }
            }
            switch (in.op) {
                case Op::StoreSlot:
                    if (in.imm_u32 < f.num_slots) {
                        slot_write_count[in.imm_u32]++;
                        slot_store_val[in.imm_u32] = in.operands.empty() ? InvalidValue : in.operands[0];
                    }
                    break;
                case Op::StoreImmSlot:
                case Op::StoreBImmSlot:
                case Op::StoreNSlot:
                case Op::StoreCSlot:
                case Op::StrAppendSlot:
                    if (in.imm_u32 < f.num_slots) {
                        slot_bad[in.imm_u32] = true;
                    }
                    break;
                case Op::CopySlot:
                    if (in.imm_u32 < f.num_slots) {
                        slot_bad[in.imm_u32] = true;
                    }
                    if (static_cast<uint32_t>(in.imm_int) < f.num_slots) {
                        slot_bad[static_cast<uint32_t>(in.imm_int)] = true;
                    }
                    break;
                default:
                    break;
            }
        };
        for (ValueId p : b.phis) {
            scan(p);
        }
        for (ValueId vid : b.insts) {
            scan(vid);
        }
        if (b.terminator != InvalidValue) {
            scan(b.terminator);
        }
    }

    // every LoadSlot use must feed LoadProperty
    std::vector<uint32_t> slot_lp_count(f.num_slots, 0);
    for (const Block &b : f.blocks) {
        auto check_uses = [&](ValueId vid) {
            const Inst &in = f.inst(vid);
            for (size_t i = 0; i < in.operands.size(); ++i) {
                ValueId op = in.operands[i];
                if (op < 0 || static_cast<size_t>(op) >= f.insts.size()) {
                    continue;
                }
                const Inst &oin = f.inst(op);
                if (oin.op == Op::LoadSlot && oin.imm_u32 < f.num_slots) {
                    if (in.op == Op::LoadProperty && i == 0) {
                        slot_lp_count[oin.imm_u32]++;
                    } else {
                        slot_bad[oin.imm_u32] = true;
                    }
                }
            }
        };
        for (ValueId p : b.phis) {
            check_uses(p);
        }
        for (ValueId vid : b.insts) {
            check_uses(vid);
        }
        if (b.terminator != InvalidValue) {
            check_uses(b.terminator);
        }
    }

    // MakeObject must only be used by StoreSlot and optional Pop
    std::vector<uint32_t> non_store_pop_uses(f.insts.size(), 0);
    for (const Block &b : f.blocks) {
        auto scan_esc = [&](ValueId vid) {
            const Inst &in = f.inst(vid);
            if (in.op == Op::StoreSlot || in.op == Op::Pop) {
                return;
            }
            for (ValueId op : in.operands) {
                if (op >= 0 && static_cast<size_t>(op) < non_store_pop_uses.size()) {
                    non_store_pop_uses[op]++;
                }
            }
        };
        for (ValueId p : b.phis) {
            scan_esc(p);
        }
        for (ValueId vid : b.insts) {
            scan_esc(vid);
        }
        if (b.terminator != InvalidValue) {
            scan_esc(b.terminator);
        }
    }

    bool any_changed = false;
    for (uint32_t s = f.num_params; s < f.num_slots; ++s) {
        if (slot_bad[s] || slot_write_count[s] != 1 || slot_lp_count[s] == 0) {
            continue;
        }
        ValueId obj_vid = slot_store_val[s];
        if (obj_vid < 0 || static_cast<size_t>(obj_vid) >= f.insts.size()) {
            continue;
        }
        if (non_store_pop_uses[obj_vid] != 0) {
            continue;
        }
        const Inst &mo = f.inst(obj_vid);
        if (mo.op != Op::MakeObject || mo.imm_u32 == 0 || mo.imm_u32 > 8 || mo.operands.size() != mo.imm_u32 * 2) {
            continue;
        }

        // keys must be distinct string constants
        std::unordered_map<uint32_t, uint32_t> key_to_field_slot;
        std::vector<ValueId> field_vals;
        field_vals.reserve(mo.imm_u32);
        bool keys_ok = true;
        for (uint32_t p = 0; p < mo.imm_u32; ++p) {
            const Inst &kin = f.inst(mo.operands[p * 2]);
            if (kin.op != Op::LoadConst || kin.imm_u32 >= fm.constants.size() || fm.constants[kin.imm_u32].type != nari::bytecode::Constant::Type::STRING) {
                keys_ok = false;
                break;
            }
            uint32_t sidx = fm.constants[kin.imm_u32].string_idx;
            if (key_to_field_slot.count(sidx)) {
                keys_ok = false;
                break;
            }
            uint32_t new_slot = f.num_slots + p;
            key_to_field_slot[sidx] = new_slot;
            field_vals.push_back(mo.operands[p * 2 + 1]);
        }
        if (!keys_ok) {
            continue;
        }

        // allocate field slots
        const uint32_t base_slot = f.num_slots;
        f.num_slots += mo.imm_u32;
        if (f.captured_local_slots.size() < f.num_slots) {
            f.captured_local_slots.resize(f.num_slots, 0);
        }

        // replace MakeObject with scalar stores
        for (Block &b : f.blocks) {
            for (size_t i = 0; i < b.insts.size(); ++i) {
                if (b.insts[i] == obj_vid) {
                    Inst &m = f.inst(obj_vid);
                    m.op = Op::NConst;
                    m.imm_u32 = 0;
                    m.operands.clear();
                    m.type = Ty::None;
                    std::vector<ValueId> extra_stores;
                    extra_stores.reserve(field_vals.size());
                    for (uint32_t p = 0; p < field_vals.size(); ++p) {
                        Inst st;
                        st.op = Op::StoreSlot;
                        st.imm_u32 = base_slot + p;
                        st.operands = {field_vals[p]};
                        st.result = InvalidValue;
                        st.type = Ty::Unknown;
                        ValueId st_id = static_cast<ValueId>(f.insts.size());
                        f.insts.push_back(std::move(st));
                        extra_stores.push_back(st_id);
                    }
                    b.insts.insert(b.insts.begin() + static_cast<std::ptrdiff_t>(i + 1), extra_stores.begin(), extra_stores.end());
                    break;
                }
            }
        }

        // replace property loads with scalar slot loads
        for (Inst &in : f.insts) {
            if (in.op == Op::LoadProperty && !in.operands.empty()) {
                const Inst &base = f.inst(in.operands[0]);
                if (base.op == Op::LoadSlot && base.imm_u32 == s) {
                    auto kit = key_to_field_slot.find(in.imm_u32);
                    if (kit != key_to_field_slot.end()) {
                        in.op = Op::LoadSlot;
                        in.imm_u32 = kit->second;
                        in.operands.clear();
                    } else {
                        in.op = Op::NConst;
                        in.imm_u32 = 0;
                        in.operands.clear();
                        in.type = Ty::None;
                    }
                }
            }
        }
        any_changed = true;
    }
    return any_changed;
}

#if defined(_WIN32)
static std::string quote_windows_arg(const std::string &arg) {
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) {
        return arg;
    }
    std::string out = "\"";
    size_t backslashes = 0;
    for (char c : arg) {
        if (c == '\\') {
            backslashes++;
            continue;
        }
        if (c == '"') {
            out.append(backslashes * 2 + 1, '\\');
            out.push_back('"');
            backslashes = 0;
            continue;
        }
        out.append(backslashes, '\\');
        backslashes = 0;
        out.push_back(c);
    }
    out.append(backslashes * 2, '\\');
    out.push_back('"');
    return out;
}

static int run_process(const std::vector<std::string> &args) {
    if (args.empty()) {
        return -1;
    }
    std::string cmd;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i) {
            cmd.push_back(' ');
        }
        cmd += quote_windows_arg(args[i]);
    }
    std::vector<char> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back('\0');
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(nullptr, cmd_buf.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        return -1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(exit_code);
}
#else
static pid_t spawn_process(const std::vector<std::string> &args) {
    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (const auto &a : args) {
        argv.push_back(const_cast<char *>(a.c_str()));
    }
    argv.push_back(nullptr);

    pid_t pid = ::fork();
    if (pid == 0) {
        ::execvp(argv[0], argv.data());
        _exit(127);
    }
    return pid;
}

static int wait_process(pid_t pid) {
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

static int run_process(const std::vector<std::string> &args) {
    pid_t pid = spawn_process(args);
    return pid < 0 ? -1 : wait_process(pid);
}
#endif

static std::string aot_process_id() {
#if defined(_WIN32)
    return std::to_string(static_cast<unsigned long>(GetCurrentProcessId()));
#else
    return std::to_string(static_cast<long>(::getpid()));
#endif
}

static std::string aot_temp_dir() {
    for (const char *name : {"TMPDIR", "TEMP", "TMP"}) {
        const char *value = std::getenv(name);
        if (value && *value) {
            return std::string(value);
        }
    }
#if defined(_WIN32)
    return ".";
#else
    return "/tmp";
#endif
}

static std::string find_conan_lib(const char *rel_path) {
#ifdef NARI_AOT_CONAN_DIR
    std::string base = NARI_AOT_CONAN_DIR;
    if (!base.empty()) {
        std::string full = aot_path_join(base, rel_path);
        if (aot_path_readable(full)) {
            return full;
        }
    }
#endif
    (void)rel_path;
    return {};
}

static std::string find_conan_library(const char *rel_dir, std::initializer_list<const char *> names) {
#ifdef NARI_AOT_CONAN_DIR
    std::string base = NARI_AOT_CONAN_DIR;
    if (!base.empty()) {
        const std::string dir = aot_path_join(base, rel_dir);
        for (const char *name : names) {
            const std::string full = aot_path_join(dir, name);
            if (aot_path_readable(full)) {
                return full;
            }
        }
    }
#endif
    (void)rel_dir;
    (void)names;
    return {};
}

static bool build_aot_link_command(
    const char *argv0,
    const std::string &output_path,
    const SubsystemUsage &usage,
    bool needs_interpreter,
    const std::vector<std::string> &inputs_for_link,
    const std::string &cache_dir,
    std::vector<std::string> &cmd,
    std::string &error
) {
#if defined(__linux__)
    LinuxLinkTools linux_tools;
    if (!resolve_linux_link_tools(argv0, linux_tools, error)) {
        return false;
    }
    cmd.clear();
    cmd.push_back(linux_tools.linker);
    for (const std::string &arg : linux_tools.linker_args) {
        cmd.push_back(arg);
    }
    cmd.push_back("--hash-style=gnu");
    cmd.push_back("--build-id=none");
    cmd.push_back("--no-eh-frame-hdr");
    if (linux_tools.kind != LinuxLinkerKind::GnuLd) {
        cmd.push_back("--no-rosegment");
    }
    cmd.push_back("-z");
    cmd.push_back("norelro");
    if (linux_tools.kind == LinuxLinkerKind::Mold) {
        cmd.push_back("-z");
        cmd.push_back("nosectionheader");
    }
    cmd.push_back("--no-pie");
    cmd.push_back("-m");
    cmd.push_back(linux_tools.emulation);
    cmd.push_back("-dynamic-linker");
    cmd.push_back(linux_tools.dynamic_linker);
    cmd.push_back("-o");
    cmd.push_back(output_path);
    cmd.push_back(linux_tools.crt1);
    cmd.push_back(linux_tools.crti);
    cmd.push_back(linux_tools.crtbegin);
    if (!linux_tools.sysroot.empty() && linux_tools.sysroot != "/") {
        cmd.push_back("--sysroot=" + linux_tools.sysroot);
    }
    for (const std::string &dir : linux_tools.lib_dirs) {
        cmd.push_back("-L" + dir);
    }
    if (linux_tools.kind == LinuxLinkerKind::Mold || linux_tools.kind == LinuxLinkerKind::GnuLd) {
        if (!linux_tools.llvm_gold.empty()) {
            cmd.push_back("-plugin");
            cmd.push_back(linux_tools.llvm_gold);
            std::string cpu = llvm_dyn_host_cpu();
            if (!cpu.empty()) {
                cmd.push_back("-plugin-opt=mcpu=" + cpu);
            }
            cmd.push_back("-plugin-opt=O3");
            cmd.push_back("-plugin-opt=thinlto");
            cmd.push_back("-plugin-opt=-inline-threshold=120");
        }
        if (linux_tools.kind == LinuxLinkerKind::Mold && !cache_dir.empty()) {
            cmd.push_back("--thinlto-cache-dir=" + cache_dir);
            cmd.push_back("--thinlto-cache-policy=cache_size_bytes=512m:prune_after=168h");
        }
    } else if (linux_tools.kind == LinuxLinkerKind::Lld) {
        // lld has built-in LTO and does not need LLVMgold.so.
        cmd.push_back("--lto-O3");
        if (!cache_dir.empty()) {
            cmd.push_back("--thinlto-cache-dir=" + cache_dir);
            cmd.push_back("--thinlto-cache-policy=cache_size_bytes=512m:prune_after=168h");
        }
    }
    cmd.push_back("--gc-sections");
    if (linux_tools.kind != LinuxLinkerKind::GnuLd) {
        cmd.push_back("--icf=all");
        cmd.push_back("--pack-dyn-relocs=relr");
    } else {
        cmd.push_back("-z");
        cmd.push_back("pack-relative-relocs");
    }
    cmd.push_back("--strip-all");
    for (const auto &inp : inputs_for_link) {
        cmd.push_back(inp);
    }

    if (!needs_interpreter) {
        // The minimal runtime replaces its libc++ symbols, so skip libc++ here.
        cmd.push_back("--as-needed");
        std::string rt_min = find_runtime_library(argv0, "nari_runtime_min");
        std::string cm_min = find_runtime_library(argv0, "nari_common_min");
        if (rt_min.empty() || cm_min.empty()) {
            error = "static AOT runtime archives (libnari_runtime_min.a / libnari_common_min.a) not found";
            return false;
        }
        // optional subsystem archives override weak stubs in runtime_min
        std::vector<std::string> opt_libs;
        auto add_opt = [&](const char *lib_name) {
            std::string p = find_runtime_library(argv0, lib_name);
            if (!p.empty()) {
                opt_libs.push_back(p);
            }
        };
        if (usage.uses_regex) {
            add_opt("nari_aot_opt_regex");
        }
        if (usage.uses_archive) {
            add_opt("nari_aot_opt_archive");
        }
        if (usage.uses_ffi) {
            add_opt("nari_aot_opt_ffi");
        }
        if (usage.uses_hash) {
            add_opt("nari_aot_opt_hash");
        }
        if (usage.uses_http) {
            add_opt("nari_aot_opt_http");
        } else if (usage.uses_io) {
            add_opt("nari_aot_opt_io");
        }
        if (!opt_libs.empty()) {
            cmd.push_back("--whole-archive");
            for (const auto &p : opt_libs) {
                cmd.push_back(p);
            }
            cmd.push_back("--no-whole-archive");
        }

        cmd.push_back(rt_min);
        cmd.push_back(cm_min);

        auto add_thirdparty = [&](const char *conan_rel, const char *sys_flag) {
            std::string p = find_conan_lib(conan_rel);
            if (!p.empty()) {
                cmd.push_back(p);
            } else if (sys_flag) {
                cmd.push_back(sys_flag);
            }
        };
        if (usage.uses_http) {
            add_thirdparty("libcurl/lib/libcurl.a", "-lcurl");
            add_thirdparty("c-ares/lib/libcares.a", "-lcares");
            add_thirdparty("mbedtls/lib/libmbedtls.a", "-lmbedtls");
            add_thirdparty("mbedtls/lib/libmbedx509.a", "-lmbedx509");
            add_thirdparty("mbedtls/lib/libmbedcrypto.a", "-lmbedcrypto");
            add_thirdparty("zlib/lib/libz.a", "-lz");
        }
        if (usage.uses_archive) {
            add_thirdparty("libarchive/lib/libarchive.a", "-larchive");
            add_thirdparty("zlib/lib/libz.a", "-lz");
        }
        if (usage.uses_hash && !usage.uses_http) {
            add_thirdparty("mbedtls/lib/libmbedcrypto.a", "-lmbedcrypto");
        }
        if (usage.uses_ffi) {
            add_thirdparty("libffi/lib/libffi.a", "-lffi");
        }
    } else {
        std::string full_entry = find_runtime_library(argv0, "nari_aot_full_entry");
        std::string rt_full = find_runtime_library(argv0, "nari_runtime");
        std::string cm_full = find_runtime_library(argv0, "nari_common");
        std::string asmjit_a = find_file_in_runtime_dirs(argv0, "subprojects/asmjit/libasmjit.a");
        if (full_entry.empty() || rt_full.empty() || cm_full.empty()) {
            error = "full static AOT runtime archives not found";
            return false;
        }
        cmd.push_back(full_entry);
        cmd.push_back(rt_full);
        cmd.push_back(cm_full);
        if (!asmjit_a.empty()) {
            cmd.push_back(asmjit_a);
        } else {
            std::string conan_asmjit = find_conan_lib("asmjit/lib/libasmjit.a");
            if (!conan_asmjit.empty()) {
                cmd.push_back(conan_asmjit);
            } else {
                cmd.push_back("-lasmjit");
            }
        }

        auto add_thirdparty = [&](const char *conan_rel, const char *sys_flag) {
            std::string p = find_conan_lib(conan_rel);
            if (!p.empty()) {
                cmd.push_back(p);
            } else if (sys_flag) {
                cmd.push_back(sys_flag);
            }
        };
        add_thirdparty("libcurl/lib/libcurl.a", "-lcurl");
        add_thirdparty("c-ares/lib/libcares.a", "-lcares");
        add_thirdparty("mbedtls/lib/libmbedtls.a", "-lmbedtls");
        add_thirdparty("mbedtls/lib/libmbedx509.a", "-lmbedx509");
        add_thirdparty("mbedtls/lib/libmbedcrypto.a", "-lmbedcrypto");
        add_thirdparty("libffi/lib/libffi.a", "-lffi");
        add_thirdparty("libarchive/lib/libarchive.a", "-larchive");
        add_thirdparty("zlib/lib/libz.a", "-lz");
        add_thirdparty("replxx/lib/libreplxx.a", nullptr);
    }

    if (aot_path_readable("/usr/lib/libmimalloc.a")) {
        cmd.push_back("/usr/lib/libmimalloc.a");
    }
#if defined(NARI_AOT_LINK_STDCXX)
    cmd.push_back("-lstdc++");
#elif defined(NARI_AOT_LINK_LIBCXX)
    if (needs_interpreter) {
        cmd.push_back("-lc++");
    }
#endif
    cmd.push_back("-ldl");
    cmd.push_back("-lm");
    cmd.push_back("-lrt");
    cmd.push_back("-lpthread");
    cmd.push_back("-lc");
    cmd.push_back("-lgcc_s");
    cmd.push_back("-lgcc");
    cmd.push_back(linux_tools.crtend);
    cmd.push_back(linux_tools.crtn);
    return true;
#elif defined(__APPLE__)
    DarwinLinkTools mac_tools;
    if (!resolve_darwin_link_tools(mac_tools, error)) {
        return false;
    }
    cmd.clear();
    cmd.push_back(mac_tools.linker);
    cmd.push_back("-arch");
    cmd.push_back(mac_tools.arch);
    cmd.push_back("-platform_version");
    cmd.push_back("macos");
    cmd.push_back(mac_tools.min_version);
    cmd.push_back(mac_tools.sdk_version);
    cmd.push_back("-syslibroot");
    cmd.push_back(mac_tools.sdk_root);
    cmd.push_back("-e");
    cmd.push_back("_main");
    cmd.push_back("-pie");
    cmd.push_back("-dead_strip");
    cmd.push_back("-o");
    cmd.push_back(output_path);
    for (const auto &inp : inputs_for_link) {
        cmd.push_back(inp);
    }

    auto add_conan_or_flag = [&](const char *conan_rel, const char *fallback) {
        std::string p = find_conan_lib(conan_rel);
        if (!p.empty()) {
            cmd.push_back(p);
        } else if (fallback && *fallback) {
            cmd.push_back(fallback);
        }
    };
    auto add_apple_http_system = [&]() {
        cmd.push_back("-lresolv");
        cmd.push_back("-framework");
        cmd.push_back("CoreFoundation");
        cmd.push_back("-framework");
        cmd.push_back("SystemConfiguration");
        cmd.push_back("-framework");
        cmd.push_back("Security");
    };

    if (!needs_interpreter) {
        std::string rt_min = find_runtime_library(argv0, "nari_runtime_min");
        std::string cm_min = find_runtime_library(argv0, "nari_common_min");
        if (rt_min.empty() || cm_min.empty()) {
            error = "static AOT runtime archives (libnari_runtime_min.a / libnari_common_min.a) not found";
            return false;
        }
        std::vector<std::string> opt_libs;
        auto add_opt = [&](const char *lib_name) {
            std::string p = find_runtime_library(argv0, lib_name);
            if (!p.empty()) {
                opt_libs.push_back(p);
            }
        };
        if (usage.uses_regex) {
            add_opt("nari_aot_opt_regex");
        }
        if (usage.uses_archive) {
            add_opt("nari_aot_opt_archive");
        }
        if (usage.uses_ffi) {
            add_opt("nari_aot_opt_ffi");
        }
        if (usage.uses_hash) {
            add_opt("nari_aot_opt_hash");
        }
        if (usage.uses_http) {
            add_opt("nari_aot_opt_http");
        } else if (usage.uses_io) {
            add_opt("nari_aot_opt_io");
        }
        for (const std::string &p : opt_libs) {
            cmd.push_back("-force_load");
            cmd.push_back(p);
        }
        cmd.push_back(rt_min);
        cmd.push_back(cm_min);
        if (usage.uses_http) {
            add_conan_or_flag("libcurl/lib/libcurl.a", "-lcurl");
            add_conan_or_flag("c-ares/lib/libcares.a", "-lcares");
            add_conan_or_flag("mbedtls/lib/libmbedtls.a", "-lmbedtls");
            add_conan_or_flag("mbedtls/lib/libmbedx509.a", "-lmbedx509");
            add_conan_or_flag("mbedtls/lib/libmbedcrypto.a", "-lmbedcrypto");
            add_conan_or_flag("zlib/lib/libz.a", "-lz");
            add_apple_http_system();
        }
        if (usage.uses_archive) {
            add_conan_or_flag("libarchive/lib/libarchive.a", "-larchive");
            add_conan_or_flag("zlib/lib/libz.a", "-lz");
        }
        if (usage.uses_hash && !usage.uses_http) {
            add_conan_or_flag("mbedtls/lib/libmbedcrypto.a", "-lmbedcrypto");
        }
        if (usage.uses_ffi) {
            add_conan_or_flag("libffi/lib/libffi.a", "-lffi");
        }
    } else {
        std::string full_entry = find_runtime_library(argv0, "nari_aot_full_entry");
        std::string rt_full = find_runtime_library(argv0, "nari_runtime");
        std::string cm_full = find_runtime_library(argv0, "nari_common");
        if (full_entry.empty() || rt_full.empty() || cm_full.empty()) {
            error = "full static AOT runtime archives not found";
            return false;
        }
        cmd.push_back(full_entry);
        cmd.push_back(rt_full);
        cmd.push_back(cm_full);
        std::string asmjit_lib = find_conan_lib("asmjit/lib/libasmjit.a");
        if (asmjit_lib.empty()) {
            asmjit_lib = find_runtime_library(argv0, "asmjit");
        }
        if (!asmjit_lib.empty()) {
            cmd.push_back(asmjit_lib);
        } else {
            cmd.push_back("-lasmjit");
        }
        add_conan_or_flag("libcurl/lib/libcurl.a", "-lcurl");
        add_conan_or_flag("c-ares/lib/libcares.a", "-lcares");
        add_conan_or_flag("mbedtls/lib/libmbedtls.a", "-lmbedtls");
        add_conan_or_flag("mbedtls/lib/libmbedx509.a", "-lmbedx509");
        add_conan_or_flag("mbedtls/lib/libmbedcrypto.a", "-lmbedcrypto");
        add_conan_or_flag("libffi/lib/libffi.a", "-lffi");
        add_conan_or_flag("libarchive/lib/libarchive.a", "-larchive");
        add_conan_or_flag("zlib/lib/libz.a", "-lz");
        add_conan_or_flag("replxx/lib/libreplxx.a", nullptr);
        add_apple_http_system();
    }

    if (!mac_tools.compiler_rt.empty()) {
        cmd.push_back(mac_tools.compiler_rt);
    }
    cmd.push_back("-lSystem");
    cmd.push_back("-lc++");
    return true;
#elif defined(_WIN32)
    WindowsLinkTools win_tools;
    if (!resolve_windows_link_tools(argv0, win_tools)) {
        error = "Windows AOT linker not found (need lld-link.exe or link.exe, or set NARI_LLD_LINK)";
        return false;
    }
    cmd = {
        win_tools.linker,
        "/NOLOGO",
        "/OUT:" + output_path,
        "/SUBSYSTEM:CONSOLE",
        "/MACHINE:" + win_tools.machine,
        "/OPT:REF",
        "/OPT:ICF",
        "/INCREMENTAL:NO",
    };
    if (win_tools.is_lld) {
        cmd.push_back("/BREPRO");
        if (!cache_dir.empty()) {
            cmd.push_back("/lldltocache:" + cache_dir);
        }
    }
    for (const std::string &dir : win_tools.lib_dirs) {
        cmd.push_back("/LIBPATH:" + dir);
    }
    for (const auto &inp : inputs_for_link) {
        cmd.push_back(inp);
    }

    auto add_thirdparty = [&](const char *rel_dir, std::initializer_list<const char *> names, const char *fallback) {
        std::string p = find_conan_library(rel_dir, names);
        if (!p.empty()) {
            cmd.push_back(p);
        } else if (fallback && *fallback) {
            cmd.push_back(fallback);
        }
    };
    auto add_http_thirdparty = [&]() {
        add_thirdparty("libcurl/lib", {"libcurl.lib", "curl.lib", "libcurl.a"}, "curl.lib");
        add_thirdparty("c-ares/lib", {"libcares.lib", "cares.lib", "libcares.a"}, "cares.lib");
        add_thirdparty("mbedtls/lib", {"mbedtls.lib", "libmbedtls.a"}, "mbedtls.lib");
        add_thirdparty("mbedtls/lib", {"mbedx509.lib", "libmbedx509.a"}, "mbedx509.lib");
        add_thirdparty("mbedtls/lib", {"mbedcrypto.lib", "libmbedcrypto.a"}, "mbedcrypto.lib");
        add_thirdparty("zlib/lib", {"zlib.lib", "zlibstatic.lib", "zlib.a", "libz.a"}, "zlib.lib");
        for (const char *lib : {"ws2_32.lib", "wldap32.lib", "crypt32.lib", "normaliz.lib", "advapi32.lib", "user32.lib", "bcrypt.lib", "iphlpapi.lib"}) {
            cmd.push_back(lib);
        }
    };
    auto add_archive_thirdparty = [&]() {
        add_thirdparty("libarchive/lib", {"archive.lib", "libarchive.lib", "libarchive.a"}, "archive.lib");
        add_thirdparty("zlib/lib", {"zlib.lib", "zlibstatic.lib", "zlib.a", "libz.a"}, "zlib.lib");
        cmd.push_back("xmllite.lib");
        cmd.push_back("bcrypt.lib");
    };

    if (!needs_interpreter) {
        std::string rt_min = find_runtime_library(argv0, "nari_runtime_min");
        std::string cm_min = find_runtime_library(argv0, "nari_common_min");
        if (rt_min.empty() || cm_min.empty()) {
            error = "static AOT runtime archives (nari_runtime_min.lib / nari_common_min.lib) not found";
            return false;
        }
        std::vector<std::string> opt_libs;
        auto add_opt = [&](const char *lib_name) {
            std::string p = find_runtime_library(argv0, lib_name);
            if (!p.empty()) {
                opt_libs.push_back(p);
            }
        };
        if (usage.uses_regex) {
            add_opt("nari_aot_opt_regex");
        }
        if (usage.uses_archive) {
            add_opt("nari_aot_opt_archive");
        }
        if (usage.uses_ffi) {
            add_opt("nari_aot_opt_ffi");
        }
        if (usage.uses_hash) {
            add_opt("nari_aot_opt_hash");
        }
        if (usage.uses_http) {
            add_opt("nari_aot_opt_http");
        } else if (usage.uses_io) {
            add_opt("nari_aot_opt_io");
        }
        for (const auto &p : opt_libs) {
            cmd.push_back("/WHOLEARCHIVE:" + p);
        }
        cmd.push_back(rt_min);
        cmd.push_back(cm_min);
        if (usage.uses_http) {
            add_http_thirdparty();
        }
        if (usage.uses_archive) {
            add_archive_thirdparty();
        }
        if (usage.uses_hash && !usage.uses_http) {
            add_thirdparty("mbedtls/lib", {"mbedcrypto.lib", "libmbedcrypto.a"}, "mbedcrypto.lib");
        }
        if (usage.uses_ffi) {
            add_thirdparty("libffi/lib", {"ffi.lib", "libffi.lib", "libffi.a"}, "ffi.lib");
        }
    } else {
        std::string full_entry = find_runtime_library(argv0, "nari_aot_full_entry");
        std::string rt_full = find_runtime_library(argv0, "nari_runtime");
        std::string cm_full = find_runtime_library(argv0, "nari_common");
        if (full_entry.empty() || rt_full.empty() || cm_full.empty()) {
            error = "full static AOT runtime archives not found";
            return false;
        }
        cmd.push_back(full_entry);
        cmd.push_back(rt_full);
        cmd.push_back(cm_full);
        std::string asmjit_lib = find_conan_library("asmjit/lib", {"asmjit.lib", "libasmjit.a"});
        if (asmjit_lib.empty()) {
            asmjit_lib = find_runtime_library(argv0, "asmjit");
        }
        if (!asmjit_lib.empty()) {
            cmd.push_back(asmjit_lib);
        } else {
            cmd.push_back("asmjit.lib");
        }
        add_http_thirdparty();
        add_archive_thirdparty();
        add_thirdparty("libffi/lib", {"ffi.lib", "libffi.lib", "libffi.a"}, "ffi.lib");
        add_thirdparty("replxx/lib", {"replxx.lib", "replxx-static.lib", "libreplxx.lib", "libreplxx.a"}, "replxx.lib");
    }
    for (const char *lib :
         {"kernel32.lib",
          "user32.lib",
          "gdi32.lib",
          "winspool.lib",
          "shell32.lib",
          "ole32.lib",
          "oleaut32.lib",
          "uuid.lib",
          "comdlg32.lib",
          "advapi32.lib",
          "ws2_32.lib",
          "bcrypt.lib"}) {
        cmd.push_back(lib);
    }
    return true;
#else
    (void)argv0;
    (void)output_path;
    (void)usage;
    (void)needs_interpreter;
    (void)inputs_for_link;
    (void)cache_dir;
    (void)cmd;
    error = "AOT linking is not implemented on this platform yet";
    return false;
#endif
}

} // namespace

// Prune unused prelude setup from straight-line __stdlib_init__ code.
static bool prune_stdlib_init(const nari::bytecode::Chunk &src, nari::bytecode::Chunk &dst, const std::vector<bool> &prelim_reachable) {
    using namespace nari::bytecode;
    uint32_t init_idx = UINT32_MAX;
    for (uint32_t i = 0; i < src.functions.size(); ++i) {
        if (src.functions[i].name == "__stdlib_init__") {
            init_idx = i;
            break;
        }
    }
    if (init_idx == UINT32_MAX || init_idx >= prelim_reachable.size()) {
        return false;
    }

    // Globals referenced by live code outside __stdlib_init__.
    std::unordered_set<std::string> needed_globals;
    std::unordered_set<std::string> used_strings;
    auto add_sid = [&](uint16_t sidx) {
        if (sidx < src.strings.size()) {
            used_strings.insert(src.strings[sidx]);
        }
    };
    for (uint32_t fi = 0; fi < src.functions.size(); ++fi) {
        if (fi == init_idx) {
            continue;
        }
        if (fi >= prelim_reachable.size() || !prelim_reachable[fi]) {
            continue;
        }
        const FunctionMeta &fn = src.functions[fi];
        for (const Constant &c : fn.constants) {
            if (c.type == Constant::Type::STRING) {
                add_sid(static_cast<uint16_t>(c.string_idx));
            }
        }
        const ByteArray &code = fn.code;
        for (size_t pc = 0; pc < code.size();) {
            const OpCode op = static_cast<OpCode>(code[pc]);
            const size_t sz = decoded_instruction_size(code, pc);
            if (sz == 0) {
                break;
            }
            if (pc + 3 <= code.size()) {
                const uint16_t op16 = static_cast<uint16_t>((static_cast<uint16_t>(code[pc + 1]) << 8) | code[pc + 2]);
                switch (op) {
                    case OpCode::OP_LOAD_GLOBAL:
                    case OpCode::OP_STORE_GLOBAL:
                    case OpCode::OP_STR_APPEND_GLOBAL:
                        add_sid(op16);
                        if (op16 < src.strings.size()) {
                            needed_globals.insert(src.strings[op16]);
                        }
                        break;
                    case OpCode::OP_GET_PROPERTY:
                    case OpCode::OP_SET_PROPERTY:
                    case OpCode::OP_CALL_METHOD:
                    case OpCode::OP_NEW_INSTANCE:
                    case OpCode::OP_CHECK_TYPE:
                    case OpCode::OP_OBJECT_SET:
                        add_sid(op16);
                        break;
                    case OpCode::OP_MAKE_REGEX:
                        add_sid(op16);
                        if (pc + 5 <= code.size()) {
                            add_sid(static_cast<uint16_t>((static_cast<uint16_t>(code[pc + 3]) << 8) | code[pc + 4]));
                        }
                        break;
                    case OpCode::OP_CALL:
                        if (pc + 4 <= code.size()) {
                            add_sid(static_cast<uint16_t>((static_cast<uint16_t>(code[pc + 2]) << 8) | code[pc + 3]));
                        }
                        break;
                    case OpCode::OP_FORMAT_VALUE:
                        if (op16 != 0xFFFF) {
                            add_sid(op16);
                        }
                        break;
                    case OpCode::OP_LOAD_CONST:
                        if (op16 < fn.constants.size() && fn.constants[op16].type == Constant::Type::STRING) {
                            add_sid(static_cast<uint16_t>(fn.constants[op16].string_idx));
                        }
                        break;
                    case OpCode::OP_MAKE_CLOSURE: {
                        // capture names use string operands too
                        if (pc + 5 <= code.size()) {
                            const uint16_t cap_count = static_cast<uint16_t>((static_cast<uint16_t>(code[pc + 3]) << 8) | code[pc + 4]);
                            for (uint16_t ci = 0; ci < cap_count && pc + 5 + ci * 3 + 3 <= code.size(); ++ci) {
                                const size_t cpos = pc + 5 + ci * 3;
                                if (code[cpos] == 2) {
                                    add_sid(static_cast<uint16_t>((static_cast<uint16_t>(code[cpos + 1]) << 8) | code[cpos + 2]));
                                }
                            }
                        }
                        break;
                    }
                    default:
                        break;
                }
            }
            pc += sz;
        }
    }

    std::unordered_set<const EnumDecl *> needed_enums;
    for (const auto &entry : Parser::get_all_registered_enums()) {
        const EnumDecl *decl = entry.second;
        if (!decl) {
            continue;
        }
        for (const auto &variant : decl->variants) {
            if (used_strings.count(variant.name) || used_strings.count(decl->name + "::" + variant.name)) {
                needed_enums.insert(decl);
                break;
            }
        }
    }

    const FunctionMeta &init_fn = src.functions[init_idx];
    const ByteArray &code = init_fn.code;
    // Bail out on control flow.
    for (size_t pc = 0; pc < code.size();) {
        const OpCode op = static_cast<OpCode>(code[pc]);
        switch (op) {
            case OpCode::OP_JUMP:
            case OpCode::OP_JUMP_IF_FALSE:
            case OpCode::OP_JUMP_IF_TRUE:
            case OpCode::OP_JUMP_IF_NONE:
            case OpCode::OP_SETUP_TRY:
            case OpCode::OP_POP_TRY:
            case OpCode::OP_BEGIN_CATCH:
            case OpCode::OP_BEGIN_FINALLY:
            case OpCode::OP_SELF_TAIL_CALL:
                return false;
            default:
                break;
        }
        const size_t sz = decoded_instruction_size(code, pc);
        if (sz == 0) {
            return false;
        }
        pc += sz;
    }
    (void)init_idx;
    bool has_load_var = false;
    for (size_t pc = 0; pc < code.size();) {
        const OpCode op = static_cast<OpCode>(code[pc]);
        const size_t sz = decoded_instruction_size(code, pc);
        if (sz == 0) {
            return false;
        }
        if (op == OpCode::OP_LOAD_VAR) {
            has_load_var = true;
        }
        pc += sz;
    }

    struct Stmt {
        size_t begin = 0;
        size_t end = 0;
    };
    std::vector<Stmt> stmts;
    size_t stmt_begin = 0;
    for (size_t pc = 0; pc < code.size();) {
        const OpCode op = static_cast<OpCode>(code[pc]);
        const size_t sz = decoded_instruction_size(code, pc);
        if (sz == 0) {
            return false;
        }
        if (op == OpCode::OP_POP) {
            stmts.push_back({stmt_begin, pc + sz});
            stmt_begin = pc + sz;
        }
        pc += sz;
    }
    if (stmt_begin < code.size()) {
        stmts.push_back({stmt_begin, code.size()});
    }

    auto read_u16 = [&](size_t p) -> uint16_t { return static_cast<uint16_t>((static_cast<uint16_t>(code[p]) << 8) | code[p + 1]); };

    ByteArray kept;
    for (const Stmt &st : stmts) {
        bool has_store_global = false;
        bool keep = false;
        bool drops_local_cache = false;
        std::string enum_arg;
        bool saw_builtin_reg = false;
        bool saw_first_const = false;
        for (size_t pc = st.begin; pc < st.end;) {
            const OpCode op = static_cast<OpCode>(code[pc]);
            const size_t sz = decoded_instruction_size(code, pc);
            if (pc + 3 <= code.size()) {
                const uint16_t op16 = read_u16(pc + 1);
                switch (op) {
                    case OpCode::OP_STORE_GLOBAL:
                    case OpCode::OP_STR_APPEND_GLOBAL:
                        has_store_global = true;
                        if (op16 >= src.strings.size() || needed_globals.count(src.strings[op16])) {
                            keep = true;
                        }
                        break;
                    case OpCode::OP_LOAD_BUILTIN: {
                        const char *bname = ScriptRuntime::internal_builtin_name(op16);
                        if (bname && std::string(bname) == "__register_variant_methods") {
                            saw_builtin_reg = true;
                        }
                        break;
                    }
                    case OpCode::OP_LOAD_CONST:
                        if (!saw_first_const && op16 < init_fn.constants.size() && init_fn.constants[op16].type == Constant::Type::STRING &&
                            init_fn.constants[op16].string_idx < src.strings.size()) {
                            enum_arg = src.strings[init_fn.constants[op16].string_idx];
                            saw_first_const = true;
                        }
                        break;
                    default:
                        break;
                }
            }
            if (op == OpCode::OP_STORE_VAR) {
                drops_local_cache = true;
            }
            pc += sz;
        }
        if (saw_builtin_reg) {
            const bool synthesized_native = enum_arg == "Result" || enum_arg == "Option" || enum_arg == "Error";
            bool enum_needed = false;
            if (!synthesized_native) {
                for (const auto &entry : Parser::get_all_registered_enums()) {
                    if (entry.second && entry.second->name == enum_arg && needed_enums.count(entry.second)) {
                        enum_needed = true;
                        break;
                    }
                }
            }
            keep = synthesized_native ? false : enum_needed;
        } else if (has_store_global) {
            // Keep only if a written global is referenced.
        } else if (drops_local_cache && !has_load_var) {
            keep = false; // unused local cache store
        } else {
            keep = true; // return or unknown side effect
        }
        if (keep) {
            kept.insert(kept.end(), code.begin() + static_cast<std::ptrdiff_t>(st.begin), code.begin() + static_cast<std::ptrdiff_t>(st.end));
        }
    }
    if (kept.empty() || (kept.size() == code.size() && std::memcmp(kept.data(), code.data(), code.size()) == 0)) {
        return false;
    }
    dst = src;
    dst.functions[init_idx].code = std::move(kept);
    return true;
}

// Build a dense AOT chunk with only reachable functions and referenced data.
// Remaps function, string, and constant indices to match emitted native code.
static bool compact_chunk_for_aot(
    const nari::bytecode::Chunk &src, const std::vector<bool> &reachable, nari::bytecode::Chunk &out, size_t &pruned_count, std::string &error
) {
    using namespace nari::bytecode;
    pruned_count = 0;
    const size_t nfuncs = src.functions.size();
    std::vector<uint32_t> func_remap(nfuncs, UINT32_MAX);
    for (size_t i = 0; i < nfuncs; ++i) {
        // Enum variant constructors are synthesized by the runtime.
        const bool is_enum_ctor = !src.functions[i].variant_name.empty();
        const bool drop_noop_stdlib = src.functions[i].name == "__stdlib_init__" && is_noop_bytecode(src.functions[i]);
        if (!is_enum_ctor && !drop_noop_stdlib && i < reachable.size() && reachable[i]) {
            func_remap[i] = static_cast<uint32_t>(out.functions.size());
            out.functions.push_back(src.functions[i]);
        } else {
            if (!is_enum_ctor) {
                ++pruned_count;
            }
        }
    }
    if (out.functions.empty()) {
        error = "all functions were pruned";
        return false;
    }
    if (src.main_func_idx >= nfuncs || func_remap[src.main_func_idx] == UINT32_MAX) {
        error = "main function was pruned";
        return false;
    }
    out.main_func_idx = func_remap[src.main_func_idx];

    auto used_constants = [](const FunctionMeta &fn) {
        std::vector<uint8_t> used(fn.constants.size(), 0);
        const ByteArray &code = fn.code;
        for (size_t pc = 0; pc < code.size();) {
            const OpCode op = static_cast<OpCode>(code[pc]);
            const size_t sz = decoded_instruction_size(code, pc);
            if (sz == 0) {
                break;
            }
            if (op == OpCode::OP_LOAD_CONST && pc + 3 <= code.size()) {
                const uint16_t cidx = static_cast<uint16_t>((static_cast<uint16_t>(code[pc + 1]) << 8) | code[pc + 2]);
                if (cidx < used.size()) {
                    used[cidx] = 1;
                }
            }
            pc += sz;
        }
        return used;
    };

    // Mark strings referenced by live code and constants.
    std::vector<uint8_t> str_used(src.strings.size(), 0);
    auto mark_str = [&](uint32_t idx) {
        if (idx < str_used.size()) {
            str_used[idx] = 1;
        }
    };
    for (size_t fi = 0; fi < nfuncs; ++fi) {
        if (func_remap[fi] == UINT32_MAX) {
            continue;
        }
        const FunctionMeta &fn = src.functions[fi];
        if (!fn.variant_name.empty()) {
            continue; // enum constructor metadata only
        }
        const std::vector<uint8_t> used_c = used_constants(fn);
        for (size_t ci = 0; ci < used_c.size(); ++ci) {
            if (used_c[ci] && fn.constants[ci].type == Constant::Type::STRING) {
                mark_str(fn.constants[ci].string_idx);
            }
        }
        const ByteArray &code = fn.code;
        for (size_t pc = 0; pc < code.size();) {
            const OpCode op = static_cast<OpCode>(code[pc]);
            const size_t sz = decoded_instruction_size(code, pc);
            if (sz == 0) {
                break;
            }
            auto rd16 = [&](size_t off) -> uint16_t { return static_cast<uint16_t>((static_cast<uint16_t>(code[pc + off]) << 8) | code[pc + off + 1]); };
            switch (op) {
                case OpCode::OP_FORMAT_VALUE: {
                    uint16_t idx = rd16(1);
                    if (idx != 0xFFFF) {
                        mark_str(idx);
                    }
                    break;
                }
                case OpCode::OP_CALL:
                    if (pc + 4 <= code.size()) {
                        mark_str(rd16(2));
                    }
                    break;
                case OpCode::OP_CALL_SPREAD:
                case OpCode::OP_LOAD_GLOBAL:
                case OpCode::OP_STORE_GLOBAL:
                case OpCode::OP_MODULE_ENTRY:
                case OpCode::OP_GET_PROPERTY:
                case OpCode::OP_SET_PROPERTY:
                case OpCode::OP_OBJECT_SET:
                case OpCode::OP_STR_APPEND_GLOBAL:
                    if (pc + 3 <= code.size()) {
                        mark_str(rd16(1));
                    }
                    break;
                case OpCode::OP_MAKE_CLOSURE: {
                    if (pc + 5 > code.size()) {
                        break;
                    }
                    const uint16_t cap_count = rd16(3);
                    const size_t cap_base = pc + 5;
                    for (uint16_t ci = 0; ci < cap_count && cap_base + ci * 3 + 3 <= code.size(); ++ci) {
                        const size_t cpos = cap_base + ci * 3;
                        if (code[cpos] == 2) {
                            mark_str(static_cast<uint16_t>((code[cpos + 1] << 8) | code[cpos + 2]));
                        }
                    }
                    break;
                }
                case OpCode::OP_NEW_INSTANCE:
                case OpCode::OP_CHECK_TYPE:
                case OpCode::OP_CALL_METHOD:
                    if (pc + 3 <= code.size()) {
                        mark_str(rd16(1));
                    }
                    break;
                case OpCode::OP_MAKE_REGEX:
                    if (pc + 3 <= code.size()) {
                        mark_str(rd16(1));
                    }
                    if (pc + 5 <= code.size()) {
                        mark_str(rd16(3));
                    }
                    break;
                default:
                    break;
            }
            pc += sz;
        }
    }

    std::vector<uint32_t> str_remap(src.strings.size(), UINT32_MAX);
    out.strings.reserve(src.strings.size());
    for (size_t i = 0; i < src.strings.size(); ++i) {
        if (str_used[i]) {
            str_remap[i] = static_cast<uint32_t>(out.strings.size());
            out.strings.push_back(src.strings[i]);
        }
    }

    auto remap_string_idx = [&](uint32_t old, uint32_t &out_idx) -> bool {
        if (old >= str_remap.size() || str_remap[old] == UINT32_MAX) {
            error = "compact: string index was not retained";
            return false;
        }
        out_idx = str_remap[old];
        return true;
    };

    for (size_t i = 0; i < out.functions.size(); ++i) {
        FunctionMeta &fn = out.functions[i];
        fn.self_idx = static_cast<uint32_t>(i);
        if (!fn.variant_name.empty()) {
            // Runtime only needs enum constructor metadata.
            fn.code.clear();
            fn.constants.clear();
            fn.var_names.clear();
            continue;
        }
        const std::vector<uint8_t> used_c = used_constants(fn);
        std::vector<uint32_t> const_remap(fn.constants.size(), UINT32_MAX);
        std::vector<Constant> new_consts;
        new_consts.reserve(fn.constants.size());
        for (size_t ci = 0; ci < fn.constants.size(); ++ci) {
            if (!used_c[ci]) {
                continue;
            }
            Constant c = fn.constants[ci];
            if (c.type == Constant::Type::STRING) {
                uint32_t nidx = 0;
                if (!remap_string_idx(c.string_idx, nidx)) {
                    return false;
                }
                c.string_idx = nidx;
            } else if (c.type == Constant::Type::FUNCTION) {
                if (c.func_idx >= func_remap.size() || func_remap[c.func_idx] == UINT32_MAX) {
                    error = "compact: constant function index is unreachable";
                    return false;
                }
                c.func_idx = func_remap[c.func_idx];
            }
            const_remap[ci] = static_cast<uint32_t>(new_consts.size());
            new_consts.push_back(c);
        }
        fn.constants = std::move(new_consts);

        ByteArray &code = fn.code;
        auto patch16 = [&](size_t p, uint16_t v) {
            code[p] = static_cast<uint8_t>((v >> 8) & 0xFF);
            code[p + 1] = static_cast<uint8_t>(v & 0xFF);
        };
        auto remap_string_at = [&](size_t p) -> bool {
            uint16_t old = static_cast<uint16_t>((static_cast<uint16_t>(code[p]) << 8) | code[p + 1]);
            uint32_t nidx = 0;
            if (!remap_string_idx(old, nidx)) {
                return false;
            }
            patch16(p, static_cast<uint16_t>(nidx));
            return true;
        };
        for (size_t pc = 0; pc < code.size();) {
            const OpCode op = static_cast<OpCode>(code[pc]);
            const size_t sz = decoded_instruction_size(code, pc);
            if (sz == 0) {
                error = "compact: malformed bytecode instruction";
                return false;
            }
            switch (op) {
                case OpCode::OP_LOAD_CONST: {
                    uint16_t old = static_cast<uint16_t>((static_cast<uint16_t>(code[pc + 1]) << 8) | code[pc + 2]);
                    if (old >= const_remap.size() || const_remap[old] == UINT32_MAX) {
                        error = "compact: constant index was not retained";
                        return false;
                    }
                    patch16(pc + 1, static_cast<uint16_t>(const_remap[old]));
                    break;
                }
                case OpCode::OP_FORMAT_VALUE: {
                    uint16_t idx = static_cast<uint16_t>((static_cast<uint16_t>(code[pc + 1]) << 8) | code[pc + 2]);
                    if (idx != 0xFFFF && !remap_string_at(pc + 1)) {
                        return false;
                    }
                    break;
                }
                case OpCode::OP_CALL:
                    if (!remap_string_at(pc + 2)) {
                        return false;
                    }
                    break;
                case OpCode::OP_CALL_SPREAD:
                case OpCode::OP_LOAD_GLOBAL:
                case OpCode::OP_STORE_GLOBAL:
                case OpCode::OP_MODULE_ENTRY:
                case OpCode::OP_GET_PROPERTY:
                case OpCode::OP_SET_PROPERTY:
                case OpCode::OP_OBJECT_SET:
                case OpCode::OP_STR_APPEND_GLOBAL:
                    if (!remap_string_at(pc + 1)) {
                        return false;
                    }
                    break;
                case OpCode::OP_MAKE_CLOSURE: {
                    uint16_t old_fidx = static_cast<uint16_t>((static_cast<uint16_t>(code[pc + 1]) << 8) | code[pc + 2]);
                    if (old_fidx >= func_remap.size() || func_remap[old_fidx] == UINT32_MAX) {
                        error = "compact: closure function index is unreachable";
                        return false;
                    }
                    patch16(pc + 1, static_cast<uint16_t>(func_remap[old_fidx]));
                    const uint16_t cap_count = static_cast<uint16_t>((static_cast<uint16_t>(code[pc + 3]) << 8) | code[pc + 4]);
                    const size_t cap_base = pc + 5;
                    for (uint16_t ci = 0; ci < cap_count; ++ci) {
                        const size_t cpos = cap_base + ci * 3;
                        if (code[cpos] == 2 && !remap_string_at(cpos + 1)) {
                            return false;
                        }
                    }
                    break;
                }
                case OpCode::OP_NEW_INSTANCE:
                case OpCode::OP_CHECK_TYPE:
                case OpCode::OP_CALL_METHOD:
                    if (!remap_string_at(pc + 1)) {
                        return false;
                    }
                    break;
                case OpCode::OP_MAKE_REGEX:
                    if (!remap_string_at(pc + 1)) {
                        return false;
                    }
                    if (!remap_string_at(pc + 3)) {
                        return false;
                    }
                    break;
                default:
                    break;
            }
            pc += sz;
        }
    }

    out.types = src.types;

    // Keep metadata for live classes and their ancestor chain.
    std::unordered_set<const ClassDecl *> included_classes;
    auto include_class = [&](const ClassDecl *cd) {
        while (cd) {
            if (!included_classes.insert(cd).second) {
                break;
            }
            if (cd->parent_name.empty()) {
                break;
            }
            cd = Parser::get_registered_class(cd->parent_name);
        }
    };
    for (const auto &entry : src.class_init_idx) {
        const ClassDecl *cd = entry.first;
        if (!cd) {
            continue;
        }
        bool used = entry.second < reachable.size() && reachable[entry.second];
        if (!used) {
            auto sit = src.class_static_init_idx.find(cd);
            if (sit != src.class_static_init_idx.end() && sit->second < reachable.size() && reachable[sit->second]) {
                used = true;
            }
        }
        if (!used) {
            for (const auto &method : cd->methods) {
                auto mit = src.method_func_idx.find(&method);
                if (mit != src.method_func_idx.end() && mit->second < reachable.size() && reachable[mit->second]) {
                    used = true;
                    break;
                }
            }
        }
        if (used) {
            include_class(cd);
        }
    }
    for (const ClassDecl *cd : included_classes) {
        auto iit = src.class_init_idx.find(cd);
        if (iit != src.class_init_idx.end() && iit->second < func_remap.size() && func_remap[iit->second] != UINT32_MAX) {
            out.class_init_idx[cd] = func_remap[iit->second];
        }
        auto sit = src.class_static_init_idx.find(cd);
        if (sit != src.class_static_init_idx.end() && sit->second < func_remap.size() && func_remap[sit->second] != UINT32_MAX) {
            out.class_static_init_idx[cd] = func_remap[sit->second];
        }
        for (const auto &method : cd->methods) {
            auto mit = src.method_func_idx.find(&method);
            if (mit != src.method_func_idx.end() && mit->second < func_remap.size() && func_remap[mit->second] != UINT32_MAX) {
                out.method_func_idx[&method] = func_remap[mit->second];
            }
        }
    }
    return true;
}

bool compile_chunk_to_elf(const nari::bytecode::Chunk &orig_chunk, const AotCompileOptions &options, AotCompileStats &stats, std::string &error) {
    using namespace nari::jit;
    stats = AotCompileStats{};
    stats.total_functions = orig_chunk.functions.size();

    if (options.output_path.empty()) {
        error = "no output path specified";
        return false;
    }
    const std::string output_path = normalize_output_path(options.output_path);

    const SubsystemUsage orig_usage = analyze_subsystems(orig_chunk);
    nari::bytecode::Chunk pruned_source;
    const nari::bytecode::Chunk *source_chunk = &orig_chunk;
    if (!orig_usage.uses_eval) {
        const std::vector<bool> prelim = compute_reachable_functions(orig_chunk, false, false);
        if (prune_stdlib_init(orig_chunk, pruned_source, prelim)) {
            source_chunk = &pruned_source;
        }
    }
    const SubsystemUsage source_usage = analyze_subsystems(*source_chunk);
    const std::vector<bool> reachable = compute_reachable_functions(*source_chunk, source_usage.uses_eval);

    nari::bytecode::Chunk compact_chunk;
    size_t pruned_count = 0;
    if (!compact_chunk_for_aot(*source_chunk, reachable, compact_chunk, pruned_count, error)) {
        return false;
    }
    stats.pruned_functions = pruned_count;
    const nari::bytecode::Chunk &chunk = compact_chunk;
    const SubsystemUsage usage = analyze_subsystems(chunk);
    RuntimeFeatureUsage feature_usage = analyze_runtime_features(chunk);
    feature_usage.features.debug_codegen = options.opt_level == 0;

    nari::bytecode::Chunk out_chunk = chunk;

    // whole-program IR analysis
    const ir::GlobalTypeMap global_const_types = ir::analyze_const_globals(chunk);
    const ir::GlobalIntMap global_const_ints = ir::analyze_const_int_globals(chunk, global_const_types);
    const ir::ImmutableGlobalFuncMap immutable_global_funcs = ir::analyze_immutable_global_funcs(chunk);
    const uint32_t tostring_fuse_idx = ir::analyze_frozen_builtin(chunk, "to_string");
    const uint32_t to_number_idx = ir::analyze_frozen_builtin(chunk, "to_number");
    const uint32_t typeof_idx = ir::analyze_frozen_builtin(chunk, "typeof");

    uint32_t push_idx = UINT32_MAX, length_idx = UINT32_MAX, char_code_at_idx = UINT32_MAX;
    uint32_t starts_with_idx = UINT32_MAX, substr_idx = UINT32_MAX, split_idx = UINT32_MAX, has_key_idx = UINT32_MAX;
    std::unordered_map<std::string, uint32_t> str_name_idx;
    str_name_idx.reserve(chunk.strings.size());
    for (uint32_t i = 0; i < chunk.strings.size(); ++i) {
        str_name_idx.emplace(chunk.strings[i], i);
        if (chunk.strings[i] == "push") {
            push_idx = i;
        } else if (chunk.strings[i] == "length") {
            length_idx = i;
        } else if (chunk.strings[i] == "char_code_at") {
            char_code_at_idx = i;
        } else if (chunk.strings[i] == "starts_with") {
            starts_with_idx = i;
        } else if (chunk.strings[i] == "substr") {
            substr_idx = i;
        } else if (chunk.strings[i] == "split") {
            split_idx = i;
        } else if (chunk.strings[i] == "has_key") {
            has_key_idx = i;
        }
    }

    std::unordered_map<uint32_t, const char *> frozen_global_builtins;
    for (const auto &kv : str_name_idx) {
        const char *thunk = aot_global_builtin_thunk_for_name(kv.first);
        if (!thunk) {
            continue;
        }
        if (ir::analyze_frozen_builtin(chunk, kv.first.c_str()) == kv.second) {
            frozen_global_builtins[kv.second] = thunk;
        }
    }

    struct LeafSpec {
        uint32_t func_idx;
        ClassLayout layout;
        std::string sym;
    };
    std::vector<LeafSpec> leaf_specs;
    LlvmModuleEmitter leaf_probe;
    std::unordered_map<uint32_t, std::vector<LlvmLeafMethodInfo>> leaf_methods_by_name;
    std::unordered_set<uint32_t> emitted_leaf_funcs;
    for (const auto &entry : Parser::get_all_registered_classes()) {
        const nari::ClassDecl *cd = entry.second;
        if (!cd) {
            continue;
        }
        std::vector<const nari::ClassField *> all_fields;
        nari::bytecode::bc_collect_all_fields(cd, all_fields);
        ClassLayout layout;
        layout.names.reserve(all_fields.size());
        layout.index.reserve(all_fields.size());
        for (size_t i = 0; i < all_fields.size(); ++i) {
            layout.names.push_back(all_fields[i]->name);
            layout.index[all_fields[i]->name] = static_cast<uint32_t>(i);
            if (all_fields[i]->visibility == nari::Visibility::Private) {
                layout.private_fields.insert(all_fields[i]->name);
            }
        }
        for (const auto &method : cd->methods) {
            if (method.visibility != nari::Visibility::Public || method.is_static) {
                continue;
            }
            auto fit = chunk.method_func_idx.find(&method);
            if (fit == chunk.method_func_idx.end() || fit->second >= chunk.functions.size()) {
                continue;
            }
            auto nit = str_name_idx.find(method.name);
            if (nit == str_name_idx.end()) {
                continue;
            }
            std::string leaf_sym = "nari_aot_leaf_" + std::to_string(fit->second);
            uint32_t aos_nfields = 0;
            uint64_t aos_fmax = 0;
            if (!emitted_leaf_funcs.count(fit->second)) {
                if (!leaf_probe.emit_leaf_method(chunk, fit->second, layout, global_const_ints, leaf_sym, &aos_nfields, &aos_fmax)) {
                    continue;
                }
                emitted_leaf_funcs.insert(fit->second);
                leaf_specs.push_back(LeafSpec{fit->second, layout, leaf_sym});
            }
            auto &cands = leaf_methods_by_name[nit->second];
            bool dup = false;
            for (const auto &c : cands) {
                if (c.func_index == fit->second) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                LlvmLeafMethodInfo lmi{fit->second, nit->second, leaf_sym, layout, "", aos_nfields, aos_fmax};
                if (aos_nfields > 0) {
                    lmi.aos_symbol = leaf_sym + "_aos";
                }
                cands.push_back(std::move(lmi));
            }
        }
    }

    std::unordered_set<uint32_t> fast_call_funcs;
    std::vector<LlvmFunctionDesc> functions;
    functions.reserve(chunk.functions.size());

    struct PreparedIr {
        uint32_t idx = 0;
        ir::Func irf;
        std::vector<ir::Ty> slot_types;
        bool has_fast_ir = false;
        ir::Func fast_ir;
        std::vector<ir::Ty> fast_slot_types;
    };
    std::vector<PreparedIr> prepared;
    prepared.reserve(chunk.functions.size());

    std::unordered_set<uint32_t> immutable_targets;
    ir::GlobalTypeMap global_func_return_types;
    for (const auto &kv : immutable_global_funcs) {
        immutable_targets.insert(kv.second);
        ir::Func tmp_ir;
        if (!ir::build(chunk, kv.second, tmp_ir)) {
            continue;
        }
        ir::Ty ret_ty = ir::Ty::Bottom;
        bool ok = true;
        for (const auto &b : tmp_ir.blocks) {
            if (b.terminator == ir::InvalidValue) {
                continue;
            }
            const auto &tm = tmp_ir.inst(b.terminator);
            if (tm.op != ir::Op::Return) {
                continue;
            }
            if (tm.operands.empty() || tm.operands[0] == ir::InvalidValue) {
                ok = false;
                break;
            }
            const auto &rv = tmp_ir.inst(tm.operands[0]);
            if (rv.op != ir::Op::CheckType || rv.imm_u32 >= chunk.strings.size()) {
                ok = false;
                break;
            }
            const std::string &tn = chunk.strings[rv.imm_u32];
            ir::Ty t = ir::ir_ty_for_scalar_type_name(tn);
            if (t == ir::Ty::Unknown) {
                ok = false;
                break;
            }
            if (ret_ty == ir::Ty::Bottom) {
                ret_ty = t;
            } else if (ret_ty != t) {
                ok = false;
                break;
            }
        }
        if (ok && ret_ty != ir::Ty::Bottom) {
            global_func_return_types[kv.first] = ret_ty;
        }
    }

    auto run_ir_pipeline = [&](uint32_t idx, bool int48_params, ir::Func &irf, std::vector<ir::Ty> &slot_types) -> bool {
        if (!ir::build(chunk, idx, irf)) {
            return false;
        }
        if (std::getenv("NARI_AOT_DISABLE_INLINE") == nullptr) {
            if (ir::inline_aot_calls(chunk, idx, irf, immutable_global_funcs)) {
                if (irf.num_slots > out_chunk.functions[idx].var_names.size()) {
                    out_chunk.functions[idx].var_names.resize(irf.num_slots);
                }
            }
        }
        ir::optimize(irf);
        if (scalar_replace_local_objects(irf, chunk.functions[idx])) {
            if (irf.num_slots > out_chunk.functions[idx].var_names.size()) {
                out_chunk.functions[idx].var_names.resize(irf.num_slots);
            }
        }
        if (ir::promote_strict_checked_params(irf, chunk.strings)) {
            if (irf.num_slots > out_chunk.functions[idx].var_names.size()) {
                out_chunk.functions[idx].var_names.resize(irf.num_slots);
            }
        }
        ir::mark_bounded_counter_adds(irf, global_const_ints, length_idx);

        ir::infer_types(
            irf,
            slot_types,
            &global_const_types,
            nullptr,
            int48_params,
            nullptr,
            &global_const_ints,
            UINT32_MAX,
            UINT32_MAX,
            nullptr,
            &chunk.strings,
            &global_func_return_types
        );
        ir::IntArraySlots int_arr_slots = ir::int_array_candidates(irf);
        ir::specialize_string_add(irf);
        ir::StringSlots string_slots = ir::analyze_string_slots(irf, chunk);
        if (!int_arr_slots.empty() || !string_slots.empty()) {
            ir::IntArraySlots known_len = int_arr_slots;
            known_len.insert(string_slots.begin(), string_slots.end());
            ir::mark_bounded_counter_adds(irf, global_const_ints, length_idx, &known_len);
        }
        ir::mark_bounded_step_vars(irf, global_const_ints, length_idx);
        ir::mark_fixed_array_bounded_reads(irf, int_arr_slots, length_idx);
        if (!int_arr_slots.empty()) {
            ir::mark_length_guarded_array_reads(irf, int_arr_slots, length_idx, push_idx);
        }
        ir::IntArraySlots filled_slots = ir::mark_filled_array_bounded_reads(irf, push_idx, &global_const_ints);
        ir::IntArraySlots ro_int_arr_slots = ir::analyze_array_of_int_arrays_and_length_loops(irf, push_idx, length_idx);
        ir::infer_types(
            irf,
            slot_types,
            &global_const_types,
            &int_arr_slots,
            int48_params,
            &ro_int_arr_slots,
            &global_const_ints,
            length_idx,
            char_code_at_idx,
            &string_slots,
            &chunk.strings,
            &global_func_return_types
        );
        for (int r = 0; r < 2; ++r) {
            ir::mark_bounded_mod_arith(irf, global_const_ints, char_code_at_idx, &int_arr_slots, push_idx);
            ir::infer_types(
                irf,
                slot_types,
                &global_const_types,
                &int_arr_slots,
                int48_params,
                &ro_int_arr_slots,
                &global_const_ints,
                length_idx,
                char_code_at_idx,
                &string_slots,
                &chunk.strings,
                &global_func_return_types
            );
        }
        for (int it = 0; it < 8; ++it) {
            ir::IntArraySlots next = ir::analyze_int_array_slots(irf, push_idx, length_idx);
            ir::IntArraySlots next_ro = ir::analyze_array_of_int_arrays_and_length_loops(irf, push_idx, length_idx);
            if (next == int_arr_slots && next_ro == ro_int_arr_slots) {
                break;
            }
            int_arr_slots = std::move(next);
            ro_int_arr_slots = std::move(next_ro);
            ir::infer_types(
                irf,
                slot_types,
                &global_const_types,
                &int_arr_slots,
                int48_params,
                &ro_int_arr_slots,
                &global_const_ints,
                length_idx,
                char_code_at_idx,
                &string_slots,
                &chunk.strings,
                &global_func_return_types
            );
        }
        ir::mark_bounded_binary_accumulators(irf, filled_slots, push_idx);
        ir::mark_bounded_count_arrays(irf, filled_slots, push_idx);
        ir::mark_bounded_worklist_counters(irf, filled_slots);
        if (ir::IntArraySlots next = ir::analyze_int_array_slots(irf, push_idx, length_idx); next != int_arr_slots) {
            int_arr_slots = std::move(next);
            ir::infer_types(
                irf,
                slot_types,
                &global_const_types,
                &int_arr_slots,
                int48_params,
                &ro_int_arr_slots,
                &global_const_ints,
                length_idx,
                char_code_at_idx,
                &string_slots,
                &chunk.strings,
                &global_func_return_types
            );
        }
        for (int r = 0; r < 3; ++r) {
            ir::mark_bounded_mod_arith(irf, global_const_ints, char_code_at_idx, &int_arr_slots, push_idx);
            ir::infer_types(
                irf,
                slot_types,
                &global_const_types,
                &int_arr_slots,
                int48_params,
                &ro_int_arr_slots,
                &global_const_ints,
                length_idx,
                char_code_at_idx,
                &string_slots,
                &chunk.strings,
                &global_func_return_types
            );
        }
        ir::specialize_types(irf, &global_const_ints);
        if (!ir::verify_checked_arithmetic(irf)) {
            return false;
        }
        ir::fold_redundant_not(irf);
        ir::fold_branch_not(irf);
        ir::specialize_string_add(irf);
        ir::fuse_tostring_concat(irf, tostring_fuse_idx);
        ir::fuse_concat_chains(irf);
        ir::fuse_substr_to_number(irf, substr_idx, to_number_idx);
        ir::mark_inplace_concat(irf);
        // mark non-captured local slots written only by MakeArray
        {
            std::vector<bool> has_arr_write(irf.num_slots, false);
            std::vector<bool> bad_arr_slot(irf.num_slots, false);
            for (uint32_t s = 0; s < irf.num_params && s < irf.num_slots; ++s) {
                bad_arr_slot[s] = true;
            }
            for (uint32_t s = 0; s < irf.captured_local_slots.size() && s < irf.num_slots; ++s) {
                if (irf.captured_local_slots[s]) {
                    bad_arr_slot[s] = true;
                }
            }
            for (const auto &in : irf.insts) {
                if (in.op == ir::Op::StoreSlot && in.imm_u32 < irf.num_slots) {
                    if (!in.operands.empty() && irf.inst(in.operands[0]).op == ir::Op::MakeArray) {
                        has_arr_write[in.imm_u32] = true;
                    } else {
                        bad_arr_slot[in.imm_u32] = true;
                    }
                } else if ((in.op == ir::Op::StoreImmSlot || in.op == ir::Op::StoreBImmSlot || in.op == ir::Op::StoreNSlot || in.op == ir::Op::StoreCSlot ||
                            in.op == ir::Op::StrAppendSlot) &&
                           in.imm_u32 < irf.num_slots) {
                    bad_arr_slot[in.imm_u32] = true;
                } else if (in.op == ir::Op::CopySlot && static_cast<uint32_t>(in.imm_int) < irf.num_slots) {
                    bad_arr_slot[static_cast<uint32_t>(in.imm_int)] = true;
                }
            }
            for (auto &in : irf.insts) {
                if ((in.op == ir::Op::LoadIndex || in.op == ir::Op::StoreIndex) && !in.operands.empty()) {
                    const auto &r = irf.inst(in.operands[0]);
                    if (r.op == ir::Op::LoadSlot && r.imm_u32 < irf.num_slots && has_arr_write[r.imm_u32] && !bad_arr_slot[r.imm_u32]) {
                        in.proven_array_receiver = true;
                    }
                }
            }
        }
        return true;
    };

    struct FallbackFn {
        uint32_t idx = 0;
        std::string name;
        const char *reason = "";
    };
    std::vector<FallbackFn> fallbacks;
    auto record_fallback = [&](uint32_t idx, const nari::bytecode::FunctionMeta &fm, const char *reason) {
        FallbackFn fb;
        fb.idx = idx;
        fb.name = fm.name.empty() ? "<anonymous>" : fm.name;
        fb.reason = reason;
        fallbacks.push_back(fb);
        stats.interpreted_functions++;
        if (options.verbose) {
            fprintf(stderr, "[aot-llvm] fallback #%u %s: %s\n", idx, fb.name.c_str(), reason);
        }
    };

    for (uint32_t idx = 0; idx < chunk.functions.size(); ++idx) {
        const auto &fm = chunk.functions[idx];
        if (!fm.variant_name.empty()) {
            continue; // synthesized by the runtime
        }
        if (options.verbose) {
            fprintf(stderr, "[aot-llvm] compiling #%u %s ...\n", idx, fm.name.c_str());
        }

        ir::Func irf;
        std::vector<ir::Ty> slot_types;
        if (!run_ir_pipeline(idx, false, irf, slot_types)) {
            record_fallback(idx, fm, "IR construction or optimization rejected function");
            continue;
        }
        if (std::getenv("NARI_AOT_DUMP_IR") != nullptr) {
            fprintf(stderr, "=== IR #%u %s ===\n%s\n", idx, fm.name.c_str(), ir::dump(irf).c_str());
        }

        // check eligibility for a fast-call entry
        if (immutable_targets.count(idx) && fm.param_count <= 6 && fm.rest_param_index < 0 && fm.capture_count == 0 && fm.enum_name.empty() &&
            irf.num_slots <= 32) {
            bool ok = true;
            for (const auto &in : irf.insts) {
                switch (in.op) {
                    case ir::Op::LoadThis:
                    case ir::Op::LoadCapture:
                    case ir::Op::StoreCapture:
                    case ir::Op::CloseUpvalues:
                    case ir::Op::Throw:
                    case ir::Op::Spawn:
                    case ir::Op::MakeClosure:
                    case ir::Op::MakeRegex:
                    case ir::Op::SelfTailCall:
                        ok = false;
                        break;
                    case ir::Op::LoadConst: {
                        if (in.imm_u32 >= fm.constants.size()) {
                            ok = false;
                        } else {
                            auto ct = fm.constants[in.imm_u32].type;
                            if (ct != nari::bytecode::Constant::Type::NONE && ct != nari::bytecode::Constant::Type::INT &&
                                ct != nari::bytecode::Constant::Type::FLOAT && ct != nari::bytecode::Constant::Type::STRING) {
                                ok = false;
                            }
                        }
                        break;
                    }
                    case ir::Op::MakeObject: {
                        uint32_t np = in.imm_u32;
                        if (np < 1 || np > 4 || in.operands.size() != np * 2) {
                            ok = false;
                        } else {
                            uint32_t ks[4] = {};
                            for (uint32_t p = 0; p < np; ++p) {
                                const auto &kin = irf.inst(in.operands[p * 2]);
                                if (kin.op != ir::Op::LoadConst || kin.imm_u32 >= fm.constants.size() ||
                                    fm.constants[kin.imm_u32].type != nari::bytecode::Constant::Type::STRING) {
                                    ok = false;
                                    break;
                                }
                                ks[p] = fm.constants[kin.imm_u32].string_idx;
                                for (uint32_t q = 0; q < p; ++q) {
                                    if (ks[q] == ks[p]) {
                                        ok = false;
                                        break;
                                    }
                                }
                                if (!ok) {
                                    break;
                                }
                            }
                        }
                        break;
                    }
                    default:
                        break;
                }
                if (!ok) {
                    break;
                }
            }
            if (ok) {
                fast_call_funcs.insert(idx);
            }
        }

        prepared.push_back(PreparedIr{idx, std::move(irf), std::move(slot_types), false, {}, {}});
    }

    // specialize fast-call functions when all call sites pass Int48
    std::unordered_set<uint32_t> int48_param_fast_funcs;
    {
        std::unordered_map<uint32_t, bool> all_nonself_int48;
        std::unordered_set<uint32_t> has_nonself_call;
        for (const auto &caller : prepared) {
            for (const auto &in : caller.irf.insts) {
                if (in.op != ir::Op::Call || in.operands.size() != in.imm_u32 + 1) {
                    continue;
                }
                const auto &cin = caller.irf.inst(in.operands[0]);
                if (cin.op != ir::Op::LoadGlobal) {
                    continue;
                }
                auto fit = immutable_global_funcs.find(cin.imm_u32);
                if (fit == immutable_global_funcs.end() || !fast_call_funcs.count(fit->second)) {
                    continue;
                }
                uint32_t target = fit->second;
                if (target == caller.idx || chunk.functions[target].param_count != in.imm_u32 || in.imm_u32 == 0) {
                    continue;
                }
                has_nonself_call.insert(target);
                bool args_i48 = true;
                for (uint32_t a = 0; a < in.imm_u32; ++a) {
                    if (caller.irf.inst(in.operands[1 + a]).type != ir::Ty::Int48) {
                        args_i48 = false;
                        break;
                    }
                }
                if (!all_nonself_int48.count(target)) {
                    all_nonself_int48[target] = args_i48;
                } else {
                    all_nonself_int48[target] = all_nonself_int48[target] && args_i48;
                }
            }
        }
        for (auto &p : prepared) {
            uint32_t idx = p.idx;
            if (!fast_call_funcs.count(idx) || !has_nonself_call.count(idx) || !all_nonself_int48[idx]) {
                continue;
            }
            const uint32_t pc = chunk.functions[idx].param_count;
            ir::Func fir;
            std::vector<ir::Ty> fst;
            if (!run_ir_pipeline(idx, true, fir, fst)) {
                continue;
            }
            bool ok = true;
            for (uint32_t s = 0; s < pc && s < fst.size(); ++s) {
                if (fst[s] != ir::Ty::Int48) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                p.has_fast_ir = true;
                p.fast_ir = std::move(fir);
                p.fast_slot_types = std::move(fst);
                int48_param_fast_funcs.insert(idx);
            }
        }
    }

    // shard functions across LLVM modules for parallel compilation
    const int opt_level = std::max(0, std::min(3, options.opt_level));
    const unsigned hw_threads = std::max(1u, std::thread::hardware_concurrency());
    size_t num_code_shards = 1;
    if (prepared.size() >= 16 && hw_threads > 1 && std::getenv("NARI_AOT_NO_SHARD") == nullptr) {
        num_code_shards = std::min<size_t>(std::min<size_t>(hw_threads, 16), std::max<size_t>(4, prepared.size() / 4));
    }
    if (feature_usage.features.debug_codegen) {
        num_code_shards = 1;
    }
    const bool is_sharded = num_code_shards > 1;
    const size_t total_shards = is_sharded ? (num_code_shards + 1) : 1; // last shard holds shared entry code

    std::vector<std::unique_ptr<LlvmModuleEmitter>> shards;
    shards.reserve(total_shards);
    for (size_t k = 0; k < num_code_shards; ++k) {
        std::string sname = is_sharded ? ("nari_aot_shard_" + std::to_string(k)) : "nari_aot_module";
        shards.push_back(std::make_unique<LlvmModuleEmitter>(sname, is_sharded, feature_usage.features.minimal_entry, feature_usage.features.debug_codegen));
        for (const auto &ls : leaf_specs) {
            shards.back()->emit_leaf_method(chunk, ls.func_idx, ls.layout, global_const_ints, ls.sym);
        }
    }
    if (is_sharded) {
        shards.push_back(std::make_unique<LlvmModuleEmitter>("nari_aot_entry", true));
    }

    for (const auto &p : prepared) {
        const uint32_t idx = p.idx;
        const size_t target_shard = is_sharded ? (static_cast<size_t>(idx) % num_code_shards) : 0;
        std::string sym = "nari_aot_fn_" + std::to_string(idx);
        uint32_t required_slots = static_cast<uint32_t>(out_chunk.functions[idx].var_names.size());
        AotMethodIndices methods;
        methods.length_method_idx = length_idx;
        methods.push_idx = push_idx;
        methods.char_code_at_idx = char_code_at_idx;
        methods.starts_with_idx = starts_with_idx;
        methods.substr_idx = substr_idx;
        methods.split_idx = split_idx;
        methods.has_key_idx = has_key_idx;
        methods.typeof_idx = typeof_idx;
        methods.to_number_idx = to_number_idx;
        methods.frozen_global_builtins = &frozen_global_builtins;
        if (shards[target_shard]->emit_function(
                chunk,
                idx,
                p.irf,
                p.slot_types,
                global_const_ints,
                immutable_global_funcs,
                leaf_methods_by_name,
                fast_call_funcs,
                int48_param_fast_funcs,
                p.has_fast_ir ? &p.fast_ir : nullptr,
                p.has_fast_ir ? &p.fast_slot_types : nullptr,
                methods,
                sym,
                &required_slots
            )) {
            if (required_slots > out_chunk.functions[idx].var_names.size()) {
                out_chunk.functions[idx].var_names.resize(required_slots);
            }
            std::string fast_sym;
            bool param1_no_escape = false;
            if (fast_call_funcs.count(idx) && !int48_param_fast_funcs.count(idx) && p.irf.num_params <= 3) {
                fast_sym = "nari_aot_cfast_" + std::to_string(idx);
                const auto &fm = chunk.functions[idx];
                if (fm.param_count == 2 && fm.rest_param_index < 0 && fm.capture_count == 0) {
                    const auto &irf = p.irf;
                    std::unordered_set<uint32_t> tainted_slots;
                    std::unordered_set<ir::ValueId> tainted_vals;
                    tainted_slots.insert(1);
                    bool changed = true;
                    bool escapes = false;
                    while (changed && !escapes) {
                        changed = false;
                        for (const auto &in : irf.insts) {
                            auto is_t = [&](ir::ValueId v) { return v != ir::InvalidValue && tainted_vals.count(v) != 0; };
                            auto mark_v = [&](ir::ValueId v) {
                                if (v != ir::InvalidValue && tainted_vals.insert(v).second) {
                                    changed = true;
                                }
                            };
                            auto mark_s = [&](uint32_t s) {
                                if (tainted_slots.insert(s).second) {
                                    changed = true;
                                }
                            };
                            if (in.op == ir::Op::LoadSlot && tainted_slots.count(in.imm_u32)) {
                                mark_v(in.result);
                                continue;
                            }
                            if (in.op == ir::Op::CopySlot) {
                                if (in.imm_int >= 0 && tainted_slots.count(static_cast<uint32_t>(in.imm_int))) {
                                    mark_s(in.imm_u32);
                                }
                                continue;
                            }
                            bool uses_t = false;
                            for (ir::ValueId opv : in.operands) {
                                if (is_t(opv)) {
                                    uses_t = true;
                                    break;
                                }
                            }
                            if (!uses_t) {
                                continue;
                            }
                            switch (in.op) {
                                case ir::Op::Pop:
                                    break;
                                case ir::Op::Dup:
                                case ir::Op::CheckType:
                                case ir::Op::IterArray:
                                case ir::Op::Phi:
                                    mark_v(in.result);
                                    break;
                                case ir::Op::StoreSlot:
                                    mark_s(in.imm_u32);
                                    break;
                                case ir::Op::LoadProperty:
                                    if (in.imm_u32 >= chunk.strings.size() || chunk.strings[in.imm_u32] != "length") {
                                        escapes = true;
                                    }
                                    break;
                                case ir::Op::CallMethod:
                                    if (in.operands.size() != 1 || in.imm_u32 >= chunk.strings.size() || chunk.strings[in.imm_u32] != "length") {
                                        escapes = true;
                                    }
                                    break;
                                case ir::Op::LoadIndex:
                                    if (in.operands.size() >= 2 && is_t(in.operands[1])) {
                                        escapes = true;
                                    }
                                    break;
                                default:
                                    escapes = true;
                                    break;
                            }
                            if (escapes) {
                                break;
                            }
                        }
                    }
                    if (!escapes) {
                        for (uint32_t s : tainted_slots) {
                            if (s < irf.captured_local_slots.size() && irf.captured_local_slots[s] != 0) {
                                escapes = true;
                                break;
                            }
                        }
                    }
                    param1_no_escape = !escapes;
                }
            }
            functions.push_back(LlvmFunctionDesc{idx, sym, fast_sym, param1_no_escape});
            stats.compiled_functions++;
        } else {
            record_fallback(idx, chunk.functions[idx], "LLVM lowering rejected function");
        }
    }

    if (functions.empty()) {
        error = "no functions were AOT-compilable";
        return false;
    }

    const bool needs_interpreter = stats.interpreted_functions > 0 || usage.uses_eval;
    if (options.strict_aot && needs_interpreter) {
        std::string msg = "strict AOT requires a fully native executable";
        if (usage.uses_eval) {
            msg += "; runtime eval() requires the interpreter";
        }
        if (!fallbacks.empty()) {
            msg += "; " + std::to_string(fallbacks.size()) + " function(s) lack native compilation: ";
            const size_t shown = std::min<size_t>(fallbacks.size(), 8);
            for (size_t i = 0; i < shown; ++i) {
                if (i) {
                    msg += ", ";
                }
                msg += "#" + std::to_string(fallbacks[i].idx) + " " + fallbacks[i].name + " (" + fallbacks[i].reason + ")";
            }
            if (fallbacks.size() > shown) {
                msg += ", ... (" + std::to_string(fallbacks.size() - shown) + " more)";
            }
        }
        error = std::move(msg);
        return false;
    }

    // Pure-native builds use static metadata. Hybrid builds keep a chunk.
    const bool emit_static_metadata = !needs_interpreter;
    std::vector<uint8_t> chunk_bytes;
    if (!emit_static_metadata) {
        chunk_bytes = nari::bytecode::BytecodeSerializer::serialize(out_chunk, true);
    }
    std::vector<LlvmLeafDesc> leaves;
    if (is_sharded) {
        for (size_t k = 0; k < num_code_shards; ++k) {
            shards[k]->emit_shard_footer();
        }
        shards[num_code_shards]->emit_module_entry(
            out_chunk, chunk_bytes, emit_static_metadata, usage.uses_io, usage.uses_delegate, feature_usage.features, options.source_path, functions, leaves
        );
    } else {
        shards[0]->emit_module_entry(
            out_chunk, chunk_bytes, emit_static_metadata, usage.uses_io, usage.uses_delegate, feature_usage.features, options.source_path, functions, leaves
        );
    }

    // resolve the persistent cache directory
    auto resolve_thinlto_cache_dir = []() -> std::string {
        auto try_dir = [](const std::string &dir) -> bool {
            if (dir.empty() || !aot_ensure_dir(dir)) {
                return false;
            }
            return aot_path_writable_dir(dir);
        };
        if (const char *env = std::getenv("NARI_AOT_CACHE_DIR")) {
            if (std::string(env) == "none" || std::string(env) == "0" || env[0] == '\0') {
                return "";
            }
            if (try_dir(env)) {
                return env;
            }
        }
#if defined(_WIN32)
        if (const char *local = std::getenv("LOCALAPPDATA"); local && local[0] != '\0') {
            std::string d = aot_path_join(aot_path_join(local, "nari"), "thinlto");
            if (try_dir(d)) {
                return d;
            }
        }
#else
        if (const char *xdg = std::getenv("XDG_CACHE_HOME"); xdg && xdg[0] != '\0') {
            std::string d = aot_path_join(aot_path_join(xdg, "nari"), "thinlto");
            if (try_dir(d)) {
                return d;
            }
        }
        if (const char *home = std::getenv("HOME"); home && home[0] != '\0') {
            std::string d = aot_path_join(aot_path_join(aot_path_join(home, ".cache"), "nari"), "thinlto");
            if (try_dir(d)) {
                return d;
            }
        }
#endif
        std::string tmp_d = aot_path_join(aot_temp_dir(), "nari_thinlto_cache");
#if !defined(_WIN32)
        tmp_d += "_" + std::to_string(static_cast<unsigned long>(::getuid()));
#endif
        if (try_dir(tmp_d)) {
            return tmp_d;
        }
        return "";
    };

    const std::string cache_dir = resolve_thinlto_cache_dir();
    const std::string pid_str = aot_process_id();
    std::string dyn_llvm_error;
    if (!llvm_dyn_available(dyn_llvm_error)) {
        error = "dynamic LLVM backend is unavailable: " + dyn_llvm_error;
        return false;
    }
    if (options.verbose) {
        fprintf(stderr, "[aot-llvm] using dynamic LLVM backend: %s\n", llvm_dyn_library_path().c_str());
    }

    // bump when the LLVM optimization pipeline changes
    const uint64_t codegen_cache_version = 2;
    auto hash_shard_ir = [&](const std::string &ir_text) -> std::string {
        uint64_t h1 = 14695981039346656037ULL ^ static_cast<uint64_t>(opt_level) ^ (static_cast<uint64_t>(NARI_AOT_ABI_VERSION) << 8) ^ codegen_cache_version;
        uint64_t h2 = 0x9e3779b97f4a7c15ULL ^ static_cast<uint64_t>(ir_text.size());
        for (unsigned char c : ir_text) {
            h1 ^= c;
            h1 *= 1099511628211ULL;
            h2 = (h2 ^ c) * 0xbf58476d1ce4e5b9ULL;
            h2 ^= (h2 >> 31);
        }
        char buf[64];
        std::snprintf(
            buf,
            sizeof(buf),
            "dyn_o%d_%016llx%016llx%s",
            opt_level,
            static_cast<unsigned long long>(h1),
            static_cast<unsigned long long>(h2),
#if defined(_WIN32)
            "_win"
#elif defined(__APPLE__)
            "_macho"
#else
            "_elf"
#endif
        );
        return std::string(buf);
    };

    std::vector<std::string> temp_obj_paths;
    auto cleanup_temps = [&](const std::vector<std::string> &objs) {
        for (const auto &p : objs) {
            aot_remove_file(p);
        }
    };

    std::vector<std::string> inputs_for_link;
    inputs_for_link.reserve(total_shards);
    const std::string obj_ext =
#if defined(_WIN32)
        ".obj";
#else
        ".o";
#endif

    // Compile each shard to a cached object file.
    {
        std::vector<std::pair<std::string, std::string>> pending_renames;
        const bool keep_ll = std::getenv("NARI_AOT_KEEP_LL") != nullptr;

        for (size_t k = 0; k < total_shards; ++k) {
            const std::string &ir_text = shards[k]->str();
            std::string cached_path;
            if (!cache_dir.empty() && !keep_ll) {
                cached_path = aot_path_join(cache_dir, "shard_" + hash_shard_ir(ir_text) + obj_ext);
                if (aot_path_readable(cached_path)) {
                    inputs_for_link.push_back(cached_path);
                    continue;
                }
            }

            if (keep_ll) {
                std::string ll_p = output_path + "_s" + std::to_string(k) + ".ll";
                FILE *ofs = std::fopen(ll_p.c_str(), "wb");
                if (!ofs) {
                    error = "failed to write LLVM IR file: " + ll_p;
                    return false;
                }
                const bool wrote = std::fwrite(ir_text.data(), 1, ir_text.size(), ofs) == ir_text.size();
                const bool closed = std::fclose(ofs) == 0;
                if (!wrote || !closed) {
                    error = "failed to write LLVM IR file: " + ll_p;
                    return false;
                }
            }

            std::string out_obj;
            if (!cached_path.empty()) {
                out_obj = cached_path + "." + pid_str + ".tmp";
                pending_renames.emplace_back(out_obj, cached_path);
                inputs_for_link.push_back(cached_path);
            } else {
                out_obj = aot_path_join(aot_temp_dir(), "nari_aot_" + pid_str + "_s" + std::to_string(k) + obj_ext);
                temp_obj_paths.push_back(out_obj);
                inputs_for_link.push_back(out_obj);
            }

            if (options.verbose) {
                fprintf(stderr, "[aot-llvm] compiling shard %zu with dynamic LLVM backend\n", k);
            }
            if (!llvm_dyn_compile_module(ir_text, out_obj, opt_level, error)) {
                for (const auto &pr : pending_renames) {
                    aot_remove_file(pr.first);
                }
                cleanup_temps(temp_obj_paths);
                return false;
            }
        }
        for (const auto &pr : pending_renames) {
            if (!aot_rename_file(pr.first, pr.second)) {
                aot_remove_file(pr.first);
            }
        }
    }

    const char *argv0 = options.argv0.empty() ? nullptr : options.argv0.c_str();
    std::vector<std::string> cmd;
    if (!build_aot_link_command(argv0, output_path, usage, needs_interpreter, inputs_for_link, cache_dir, cmd, error)) {
        cleanup_temps(temp_obj_paths);
        return false;
    }

    if (options.verbose) {
#if defined(_WIN32)
        const char *linker_name = "lld-link/link";
#else
        const char *linker_name = cmd.empty() ? "linker" : cmd[0].c_str();
#endif
        fprintf(
            stderr,
            "[aot-llvm] linking %s (%zu/%zu native, %zu pruned, %s runtime, %s)\n",
            output_path.c_str(),
            stats.compiled_functions,
            stats.total_functions,
            stats.pruned_functions,
            needs_interpreter ? "full static" : "minimal static",
            linker_name
        );
    }

    int rc = run_process(cmd);
    cleanup_temps(temp_obj_paths);
    if (rc != 0) {
        error = "AOT link failed (exit code " + std::to_string(rc) + ")";
        return false;
    }
    return true;
} // namespace aot

} // namespace aot
} // namespace nari
