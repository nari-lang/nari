#pragma once

#include <string>

namespace nari {
namespace aot {

// Compile LLVM IR text to an object file using a dynamically loaded LLVM C API library.
// The library is loaded from NARI_LLVM_DYLIB, next to naric, or from the system.
bool llvm_dyn_compile_module(const std::string &ir_text, const std::string &object_path, int opt_level, std::string &error);

// Check whether the dynamic LLVM backend can be loaded.
bool llvm_dyn_available(std::string &error);

// Path of the loaded LLVM shared library, or empty if not loaded.
std::string llvm_dyn_library_path();

// Host CPU name reported by LLVM, or empty if unavailable.
std::string llvm_dyn_host_cpu();

} // namespace aot
} // namespace nari
