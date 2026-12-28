#pragma once

#include <string>

namespace nari {
namespace bytecode {
struct Chunk;
}

namespace aot {

struct AotCompileOptions {
    std::string output_path;
    std::string argv0; // tool argv[0] used to locate the runtime archives
    std::string source_path;
    int opt_level = 2; // optimization level, 0 to 3
    bool verbose = false;
    bool strict_aot = false; // fail instead of linking interpreter fallback runtime
};

struct AotCompileStats {
    size_t total_functions = 0;
    size_t compiled_functions = 0;
    size_t pruned_functions = 0;
    size_t interpreted_functions = 0;
};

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
