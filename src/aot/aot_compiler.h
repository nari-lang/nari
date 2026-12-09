#pragma once

#include <string>

namespace nari {
namespace bytecode {
struct Chunk;
}

namespace aot {

struct AotCompileOptions {
    std::string output_path;
    std::string runtime_lib; // runtime library override
    std::string argv0;       // tool argv[0] for locating runtime archives
    std::string interpreter = "/lib64/ld-linux-x86-64.so.2";
    std::string source_path;
    int opt_level = 2; // optimization level, 0 to 3
    bool verbose = false;
};

struct AotCompileStats {
    size_t total_functions = 0;
    size_t compiled_functions = 0;
    size_t pruned_functions = 0;
    size_t interpreted_functions = 0;
    size_t leaf_functions = 0;
    size_t skipped_stdlib = 0;
    bool uses_eval = false;
    bool interpreter_free = false;
};

// find runtime libraries next to the tool binary
std::string default_runtime_library(const char *argv0);
std::string minimal_runtime_library(const char *argv0);

// compile bytecode to a native ELF executable with LLVM IR and clang
// functions that cannot compile stay in the embedded chunk and use the interpreter
bool compile_chunk_to_elf(
    const nari::bytecode::Chunk &chunk,
    const AotCompileOptions &options,
    AotCompileStats &stats,
    std::string &error
);

} // namespace aot
} // namespace nari
