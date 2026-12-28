// Include resolution + error context helpers
#include "builtins/builtin_lists.h"
#include "common_data.h"
#include "module_resolver.h"
#include "nari_fs.h"
#include "parser_api.h"
#include "parser_internal.h"
#include "stdio_utils.h"
#include "token.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

// Defined in embedded_stdlib.cpp (global namespace).
const std::string &nari_std_module_source(const std::string &name);

namespace Parser {

// Stdlib std/* virtual paths: anything imported as "std/<name>" maps to the
// virtual path "<std>/<name>". The include_source_import lambda recognizes
// this prefix and pulls the source from the embedded module table instead of
// touching the filesystem.
static constexpr const char *kStdVirtualPrefix = "<std>/";

static bool is_std_module_import(const std::string &inc) {
    return inc.size() > 4 && starts_with(inc, "std/");
}

static std::string std_module_name_from_spec(const std::string &inc) {
    if (!is_std_module_import(inc)) {
        return "";
    }
    return inc.substr(4);
}

static std::string make_std_virtual_path(const std::string &name) {
    return std::string(kStdVirtualPrefix) + name;
}

bool is_std_virtual_path(const std::string &path) {
    return path.size() > 6 && starts_with(path, kStdVirtualPrefix);
}

std::string resolve_include_path(const std::string &inc, const std::string &basefile) {
    namespace fs = nari::fs;
    g_last_import_resolution_error.clear();
    if (inc.empty()) {
        return inc;
    }

    if (is_std_module_import(inc)) {
        std::string name = std_module_name_from_spec(inc);
        // Native modules have no source file, the decl file is for the LSP only.
        if (!native_module_exports(nari::module_origin_for_std_name(name)).empty()) {
            return make_std_virtual_path(name);
        }
        const std::string &src = ::nari_std_module_source(name);
        if (src.empty()) {
            g_last_import_resolution_error = "Unknown stdlib module: 'std/" + name + "'";
            return "";
        }
        return make_std_virtual_path(name);
    }

    fs::Path incp(inc);
    if (incp.is_absolute()) {
        return resolve_package_directory_path(incp.lexically_normal().string(), g_last_import_resolution_error);
    }

    if (is_package_import_spec(inc)) {
        std::string package_path = resolve_package_import_path(inc, basefile, g_last_import_resolution_error);
        if (!package_path.empty()) {
            return package_path;
        }
        return "";
    }

    // get base path to resolve relative includes against
    fs::Path basepath;
    if (basefile.empty()) {
        basepath = fs::current_path();
    } else {
        fs::Path bf(basefile);
        if (bf.has_parent_path()) {
            basepath = bf.parent_path();
        } else {
            basepath = fs::current_path();
        }
    }

    fs::Path combined = basepath / incp;
    return resolve_package_directory_path(combined.lexically_normal().string(), g_last_import_resolution_error);
}

/*
  NOTE: these functions do not imply that an error *has* occured
  it just adds the context to the error stack for if one does happen.
*/
void push_error_context(const std::string &ctx) {
    error_contexts.push_back(ctx);
}

void pop_error_context() {
    if (!error_contexts.empty()) {
        error_contexts.pop_back();
    }
}

void report_fatal_at(const std::string &msg, const std::string &fname, int line, int col, bool with_loc_suffix) {
    fprintf(stderr, "Exception at %s:%d:%d\n", fname.c_str(), line, col);
    if (with_loc_suffix) {
        fprintf(stderr, "  %s %s:%d:%d\n", msg.c_str(), fname.c_str(), line, col);
    } else {
        fprintf(stderr, "  %s\n", msg.c_str());
    }

    nari::print_source_context(fname, line, col);

    // prints out a trace of included files up to this point
    if (!error_contexts.empty()) {
        for (int i = static_cast<int>(error_contexts.size()) - 1; i >= 0; --i) {
            if (with_loc_suffix) {
                fprintf(stderr, "  included from %s:%d:%d\n", error_contexts[i].c_str(), line, col);
            } else {
                fprintf(stderr, "  included from %s\n", error_contexts[i].c_str());
            }
        }
    }

    std::exit(1);
}

// prints filename:line:col header + message, and then exits.
// (declared in parser/lexer.h so the lexer can report lexical errors.)
void fatal_error(const std::string &msg, const Token *tok) {
    std::string fname = current_filename.empty() ? std::string("<input>") : current_filename;
    int l = 0, c = 0;
    if (tok) {
        if (!tok->filename.empty()) {
            fname = tok->filename;
        }
        l = tok->line;
        c = tok->col;
    }

    report_fatal_at(msg, fname, l, c, false);
}

} // namespace Parser
