#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>
#ifndef _WIN32
#include <signal.h>
#else
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif
#include <atomic>
#include <new>

#include "ast.h"

#include "bytecode.h"
#include "bytecode_serializer.h"
#include "common_data.h"
#include "dap/dap_server.h"
#include "file_io.h"
#include "parser_api.h"
#include "stdio_utils.h"

#include "fmt/fmt_cli.h"
#include "repl.h"
#include "runtime.h"

enum ReturnCode {
    SUCCESS = 0,
    ERROR_GENERIC = 1,
    ERROR_READING_FILE = 2,
    ERROR_PARSING = 3,
    ERROR_RUNTIME = 6,
    ERROR_BYTECODE_COMPILATION = 7,
    ERROR_BYTECODE_EXECUTION = 8
};

extern std::string nari_std_prelude_source();

namespace Runtime {
extern std::atomic<bool> g_shutdown_requested;
extern std::atomic<bool> g_runtime_error_occurred;
void reset_shutdown_flag();
void reset_runtime_error_flag();
} // namespace Runtime

#ifndef _WIN32
static void signal_handler(int signum) {
    Runtime::g_shutdown_requested.store(true);
}
#else
// Windows has no SIGINT/SIGTERM, this is the rough equivalent here
static BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    switch (ctrl_type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
            Runtime::g_shutdown_requested.store(true);
            return TRUE;
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            Runtime::g_shutdown_requested.store(true);
            return FALSE;
        default:
            return FALSE;
    }
}
#endif

int main(int argc, char **argv) {
    // Heap exhaustion is unrecoverable, abort instead of throwing
    std::set_new_handler([] { nari_oom_abort("heap allocation failed"); });
    // `nari fmt ...`: code formatter subcommand. Handled before everything else
    // so no runtime/JIT initialization happens for a formatting run.
    if (argc > 1 && std::string(argv[1]) == "fmt") {
        return nari::fmt::run_fmt(argc - 1, argv + 1);
    }

    const char *usage = { "Usage: nari [--repl] [--dap] "
                          "[--trace-level=<none|error|info|debug>] "
                          "<script.nari | compiled.naric> [script args...]\n"
                          "       nari fmt [options] <files...>  (format source code; see 'nari fmt --help')\n" };

    // --dap: start as a Debug Adapter Protocol server on stdin/stdout.
    {
        bool dap_mode = false;
        std::string dap_script;
        std::vector<std::string> dap_rest;
        for (int i = 1; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--dap") {
                dap_mode = true;
            } else if (dap_mode && dap_script.empty() && !a.empty() && a[0] != '-') {
                dap_script = a;
            } else if (dap_mode) {
                dap_rest.push_back(a);
            }
        }
        if (dap_mode) {
#ifndef DISABLE_JIT
            // JIT disabled in --dap mode since the per-instruction debug hook exists
            // only in the bytecode VM dispatch, not in compiled native code.
#endif
            return nari::dap::run_dap_server(dap_script, dap_rest);
        }
    }

    // drop straight into the REPL if no args
    if (argc < 2) {
        run_repl(argc, argv);
        return SUCCESS;
    }

    std::string path;
    std::vector<std::string> script_args;
    std::string trace_level_str;
#ifndef DISABLE_REPL
    bool force_repl = false;
#endif

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        const std::string tl_opt = "--trace-level=";

        if (a == "--version" || a == "-version") {
            printf("nari %s\n", NARI_CLI_VERSION_STR);
            return SUCCESS;
        }
        if (starts_with(a, "--help") || starts_with(a, "-h")) {
            fprintf(stderr, "%s", usage);
            return SUCCESS;
        }
        // hooo janky hack
#ifndef DISABLE_REPL
        if (a == "--repl") {
            force_repl = true;
        } else
#endif
            if (starts_with(a, tl_opt)) {
            trace_level_str = a.substr(tl_opt.size());
        } else if (!a.empty() && a[0] == '-') {
            fprintf(stderr, "Unknown option: %s\n%s", a.c_str(), usage);
            return ERROR_GENERIC;
        } else {
            if (path.empty()) {
                path = a;
                // All subsequent arguments belong to the script, not the interpreter.
                for (int j = i + 1; j < argc; ++j) {
                    script_args.push_back(argv[j]);
                }
                break;
            } else {
                script_args.push_back(a);
            }
        }
    }

#ifndef DISABLE_REPL
    // --repl flag or no script file launches the interactive REPL.
    if (force_repl || path.empty()) {
        run_repl(argc, argv);
        return SUCCESS;
    }
#endif // !DISABLE_REPL

    if (!trace_level_str.empty()) {
        if (trace_level_str == "none") {
            Runtime::set_runtime_trace_level(Runtime::TraceLevel::None);
        } else if (trace_level_str == "error") {
            Runtime::set_runtime_trace_level(Runtime::TraceLevel::Error);
        } else if (trace_level_str == "info") {
            Runtime::set_runtime_trace_level(Runtime::TraceLevel::Info);
        } else if (trace_level_str == "debug") {
            Runtime::set_runtime_trace_level(Runtime::TraceLevel::Debug);
        } else {
            fprintf(stderr, "Unknown trace level: %s\n%s", trace_level_str.c_str(), usage);
            return ERROR_GENERIC;
        }
    }

    // install signal handlers if possible for graceful shutdown
    Runtime::reset_shutdown_flag();
#ifndef _WIN32
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);
#else
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
#endif

    std::string src;
    std::error_code file_error;
    if (!nari::read_file(path, src, file_error)) {
        fprintf(stderr, "Failed to read script file '%s': %s\n", path.c_str(), file_error.message().c_str());
        return ERROR_READING_FILE;
    }
    if (src.empty()) {
        fprintf(stderr, "Script file is empty: %s\n", path.c_str());
        return ERROR_READING_FILE;
    }

    // check if input is a pre-compiled .naric file
    bool is_naric = (path.size() >= 6 && path.substr(path.size() - 6) == ".naric");

    std::vector<std::string> runtime_argv_storage;
    runtime_argv_storage.push_back(path);
    for (const auto &arg : script_args) {
        runtime_argv_storage.push_back(arg);
    }

    std::vector<char *> runtime_argv;
    runtime_argv.reserve(runtime_argv_storage.size());
    for (auto &arg : runtime_argv_storage) {
        runtime_argv.push_back(arg.data());
    }

    int runtime_argc = static_cast<int>(runtime_argv.size());
    char **runtime_argv_ptr = runtime_argv.empty() ? nullptr : runtime_argv.data();

    FuncList funcs;

    if (!is_naric) {
        Parser::set_source_filename(path);

        Parser::ParseResult parse_result = Parser::parse_program_recovering(src);
        if (!parse_result.ok()) {
            for (const auto &err : parse_result.errors) {
                fprintf(stderr, "Parse error at %s:%d:%d: %s\n", err.filename.c_str(), err.line, err.col, err.message.c_str());
                nari::print_source_context(err.filename, err.line, err.col);
            }
            return ERROR_PARSING;
        }
        funcs = std::move(parse_result.functions);

        if (funcs.empty()) {
            fprintf(stderr, "Parser produced no functions! (or parsing failed..)\n");
            return ERROR_PARSING;
        }
    }

    Runtime::reset_runtime_error_flag();

    {
        std::unique_ptr<nari::bytecode::Chunk> chunk;

        if (is_naric) {
            auto bc_data = reinterpret_cast<const uint8_t *>(src.data());
            chunk.reset(nari::bytecode::BytecodeSerializer::deserialize(bc_data, src.size()));
            if (!chunk) {
                fprintf(stderr, "Failed to load bytecode file: %s\n", path.c_str());
                return ERROR_BYTECODE_COMPILATION;
            }
            // restore type declarations from the bytecode file into the parser's
            // type registry so that __ffi_membersof() and other runtime type
            // introspection works without needing the original source
            for (const auto &ti : chunk->types) {
                if (Parser::is_registered_type(ti.name)) {
                    continue;
                }
                auto type_decl = std::make_unique<nari::TypeDecl>(ti.name, ti.is_union ? nari::TypeDeclKind::Union : nari::TypeDeclKind::Struct);
                if (!ti.alias_target.empty()) {
                    type_decl->alias_target = std::make_unique<nari::TypeAnnotation>(ti.alias_target);
                }
                for (const auto &fi : ti.fields) {
                    auto field_type = std::make_unique<nari::TypeAnnotation>(fi.type_name, fi.is_array);
                    field_type->fixed_array_count = fi.fixed_array_count;
                    type_decl->fields.emplace_back(fi.name, std::move(field_type));
                }
                Parser::register_type(std::move(type_decl));
            }
        } else {
            // parse stdlib and combine with user functions
            Parser::set_source_filename("<embedded_stdlib>");
            Parser::set_source_origin_module(nari::ModuleOrigin::Prelude);
            std::string embedded = nari_std_prelude_source();
            FuncList stdlib_funcs = Parser::parse_program_from_source(embedded, false);
            Parser::set_source_origin_module(nari::ModuleOrigin::None);

            FuncList combined;
            combined.reserve(stdlib_funcs.size() + funcs.size());
            for (auto &f : stdlib_funcs) {
                combined.push_back(std::move(f));
            }
            for (auto &f : funcs) {
                combined.push_back(std::move(f));
            }

            // restore original filename
            Parser::set_source_filename(path);

            chunk.reset(nari::bytecode::compile_bytecode(combined));
            if (!chunk) {
                fprintf(stderr, "Bytecode compilation failed!\n");
                return ERROR_BYTECODE_COMPILATION;
            }
            if (getenv("NARI_DUMP_CHUNK")) {
                nari::bytecode::dump_chunk(*chunk);
            }
        }

        // merge any pre-compiled .naric modules that were imported from source.
        // each module's top-level function is renamed to the unique init-function name the parser emitted a CallExpr for
        if (!is_naric) {
            const auto &naric_imports = Parser::get_pending_naric_imports();
            for (const auto &naric_import : naric_imports) {
                const std::string &init_name = naric_import.init_name;
                const std::string &module_path = naric_import.path;
                std::string module_src;
                if (!nari::read_file(module_path, module_src, file_error)) {
                    fprintf(stderr, "Failed to read naric module '%s': %s\n", module_path.c_str(), file_error.message().c_str());
                    Parser::clear_pending_naric_imports();
                    return ERROR_READING_FILE;
                }
                auto bc_data = reinterpret_cast<const uint8_t *>(module_src.data());
                std::unique_ptr<nari::bytecode::Chunk> mod_chunk(nari::bytecode::BytecodeSerializer::deserialize(bc_data, module_src.size()));
                if (!mod_chunk) {
                    fprintf(stderr, "Failed to deserialize naric module: %s\n", module_path.c_str());
                    Parser::clear_pending_naric_imports();
                    return ERROR_BYTECODE_COMPILATION;
                }
                for (const auto &ti : mod_chunk->types) {
                    if (Parser::is_registered_type(ti.name)) {
                        continue;
                    }
                    auto type_decl = std::make_unique<nari::TypeDecl>(ti.name, ti.is_union ? nari::TypeDeclKind::Union : nari::TypeDeclKind::Struct);
                    if (!ti.alias_target.empty()) {
                        type_decl->alias_target = std::make_unique<nari::TypeAnnotation>(ti.alias_target);
                    }
                    for (const auto &fi : ti.fields) {
                        auto field_type = std::make_unique<nari::TypeAnnotation>(fi.type_name, fi.is_array);
                        field_type->fixed_array_count = fi.fixed_array_count;
                        type_decl->fields.emplace_back(fi.name, std::move(field_type));
                    }
                    Parser::register_type(std::move(type_decl));
                }
                if (!nari::bytecode::merge_naric_into_chunk(chunk.get(), mod_chunk.get(), init_name, naric_import.renames)) {
                    fprintf(stderr, "Failed to merge naric module: %s\n", module_path.c_str());
                    Parser::clear_pending_naric_imports();
                    return ERROR_BYTECODE_COMPILATION;
                }
            }
            Parser::clear_pending_naric_imports();
        }

        nari::bytecode::VM vm(runtime_argc, runtime_argv_ptr);
        if (!vm.run(chunk.get())) {
            fprintf(stderr, "\n=== Execution stopped due to runtime error ===\n");
            return ERROR_BYTECODE_EXECUTION;
        }
    }

    return SUCCESS;
}
