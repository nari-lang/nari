#pragma once

#include "ast.h"

#include <string>
#include <unordered_map>
#include <vector>

namespace nari {

struct TypeCheckError {
    std::string message;
    std::string filename;
    int line = 0;
    int col = 0;

    std::string format() const {
        std::string loc;
        if (!filename.empty()) {
            loc = " (" + filename + ":" + std::to_string(line) + ":" + std::to_string(col) + ")";
        } else if (line > 0) {
            loc = " (" + std::to_string(line) + ":" + std::to_string(col) + ")";
        }
        return "TypeError: " + message + loc;
    }
};

// Resolved declaration types recorded by the checker for editor tooling.
// Keyed by AST statement node and binding name.
struct TypeCheckInfo {
    std::unordered_map<const Stmt *, std::unordered_map<std::string, std::string>> declarations;
};

// Compile-time static type checker.
// Enforces required annotations (functions, methods, class fields, uninitialized vars)
// and verifies static type compatibility across expressions, statements, calls, and returns.
bool type_check_program(const std::vector<FunctionPtr> &functions, std::vector<TypeCheckError> &errors, TypeCheckInfo *info = nullptr);

} // namespace nari
