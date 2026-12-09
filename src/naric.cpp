#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include "ast.h"
#include "bytecode.h"
#include "bytecode_serializer.h"
#include "file_io.h"
#include "parser_api.h"
#include "stdio_utils.h"

#ifdef NARI_HAVE_AOT
#include "aot/aot_compiler.h"
#endif

// embedded stdlib
extern std::string nari_std_prelude_source();

static void print_usage(const char *prog) {
    fprintf(stderr, "naric - Nari bytecode compiler\n\n");
    fprintf(stderr, "Usage: %s [options] <input.nari>\n\n", prog);
    fprintf(stderr, "Options:\n");
    fprintf(stderr, "  -o <file>  Output file (default: <input>.naric)\n");
    fprintf(stderr, "  --dump  Print bytecode disassembly instead of writing file\n");
    fprintf(stderr, "  --aot  Compile to a native ELF executable instead of .naric\n");
    fprintf(stderr, "  -O0/-O1/-O2/-O3  AOT optimization level (default: -O2)\n");
    fprintf(stderr, "  --runtime-lib <file>  AOT runtime shared library (default: next to naric)\n");
    fprintf(stderr, "  --interpreter <path>  ELF interpreter for AOT executables\n");
    fprintf(stderr, "  --verbose  Verbose AOT diagnostics\n");
    fprintf(stderr, "  --no-stdlib  Don't include the standard library\n");
    fprintf(stderr, "  --version  Show version\n");
    fprintf(stderr, "  -h, --help  Show this help\n");
}

int main(int argc, char **argv) {
    // Heap exhaustion is unrecoverable: abort instead of throwing std::bad_alloc.
    std::set_new_handler([] { nari_oom_abort("heap allocation failed"); });
    std::string input_path;
    std::string output_path;
    bool dump_mode = false;
    bool aot_mode = false;
    bool verbose = false;
    bool include_stdlib = true;
    int opt_level = 2;
    std::string runtime_lib;
    std::string interpreter = "/lib64/ld-linux-x86-64.so.2";

    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "--version" || arg == "-version") {
            printf("naric %s\n", NARI_CLI_VERSION_STR);
            return 0;
        } else if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        } else if (arg == "--dump") {
            dump_mode = true;
        } else if (arg == "--aot") {
            aot_mode = true;
        } else if (arg == "-O0") {
            opt_level = 0;
        } else if (arg == "-O1") {
            opt_level = 1;
        } else if (arg == "-O2") {
            opt_level = 2;
        } else if (arg == "-O3") {
            opt_level = 3;
        } else if (arg == "--verbose") {
            verbose = true;
        } else if (arg == "--runtime-lib" && i + 1 < argc) {
            runtime_lib = argv[++i];
        } else if (arg == "--interpreter" && i + 1 < argc) {
            interpreter = argv[++i];
        } else if (arg == "--no-stdlib") {
            include_stdlib = false;
        } else if (arg == "-o" && i + 1 < argc) {
            output_path = argv[++i];
        } else if (!arg.empty() && arg[0] == '-') {
            fprintf(stderr, "Unknown option: %s\n", arg.c_str());
            print_usage(argv[0]);
            return 1;
        } else {
            input_path = arg;
        }
    }

    if (input_path.empty()) {
        fprintf(stderr, "Error: no input file specified\n");
        print_usage(argv[0]);
        return 1;
    }

    if (output_path.empty() && !dump_mode) {
        output_path = input_path;
        size_t dot = output_path.rfind('.');
        if (dot != std::string::npos) {
            output_path = output_path.substr(0, dot);
        }
        output_path += aot_mode ? "" : ".naric";
    }

    std::string src;
    std::error_code file_error;
    if (!nari::read_file(input_path, src, file_error)) {
        fprintf(stderr, "Error: failed to read '%s': %s\n", input_path.c_str(), file_error.message().c_str());
        return 2;
    }
    if (src.empty()) {
        fprintf(stderr, "Error: input file is empty: '%s'\n", input_path.c_str());
        return 2;
    }

    Parser::set_source_filename(input_path);

    FuncList combined;

    if (include_stdlib) {
        Parser::set_source_filename("<embedded_stdlib>");
        Parser::set_source_origin_module(nari::ModuleOrigin::Prelude);
        std::string embedded = nari_std_prelude_source();
        FuncList stdlib_funcs = Parser::parse_program_from_source(embedded, false);
        Parser::set_source_origin_module(nari::ModuleOrigin::None);
        for (auto &f : stdlib_funcs) {
            combined.push_back(std::move(f));
        }
        Parser::set_source_filename(input_path);
    }

    Parser::ParseResult user_parse = Parser::parse_program_recovering(src);
    if (!user_parse.ok()) {
        for (const auto &err : user_parse.errors) {
            fprintf(stderr, "Parse error at %s:%d:%d: %s\n", err.filename.c_str(), err.line, err.col, err.message.c_str());
            nari::print_source_context(err.filename, err.line, err.col);
        }
        return 3;
    }
    FuncList user_funcs = std::move(user_parse.functions);
    if (user_funcs.empty()) {
        fprintf(stderr, "Error: parser produced no functions from '%s'\n", input_path.c_str());
        return 3;
    }

    for (auto &f : user_funcs) {
        combined.push_back(std::move(f));
    }

    std::unique_ptr<nari::bytecode::Chunk> chunk(nari::bytecode::compile_bytecode(combined));
    if (!chunk) {
        fprintf(stderr, "Error: bytecode compilation failed\n");
        return 4;
    }

    // preserve this module's export LUT in the chunk so importers can resolve named imports from the compiled file alone
    {
        const auto &exports = Parser::get_module_exports(input_path);
        std::string namespace_global = Parser::get_module_namespace_global_name(input_path);
        if (!exports.empty() && !namespace_global.empty()) {
            chunk->module_namespace_global = namespace_global;
            for (const auto &binding : exports) {
                std::string internal = Parser::get_module_function_internal_name(input_path, binding.local_name);
                chunk->module_exports.push_back(Parser::ModuleExportBinding{binding.export_name, binding.local_name, internal, !internal.empty()});
            }
        }
    }

    // Merge any .naric modules this file imports so the output is self-contained.
    for (const auto &naric_import : Parser::get_pending_naric_imports()) {
        std::string module_src;
        if (!nari::read_file(naric_import.path, module_src, file_error)) {
            fprintf(stderr, "Error: failed to read naric module '%s': %s\n", naric_import.path.c_str(), file_error.message().c_str());
            return 4;
        }
        std::unique_ptr<nari::bytecode::Chunk> mod_chunk(
            nari::bytecode::BytecodeSerializer::deserialize(reinterpret_cast<const uint8_t *>(module_src.data()), module_src.size())
        );
        if (!mod_chunk) {
            fprintf(stderr, "Error: failed to deserialize naric module '%s'\n", naric_import.path.c_str());
            return 4;
        }
        for (const auto &ti : mod_chunk->types) {
            bool present = false;
            for (const auto &existing : chunk->types) {
                if (existing.name == ti.name) {
                    present = true;
                    break;
                }
            }
            if (!present) {
                chunk->types.push_back(ti);
            }
        }
        if (!nari::bytecode::merge_naric_into_chunk(chunk.get(), mod_chunk.get(), naric_import.init_name, naric_import.renames)) {
            fprintf(stderr, "Error: failed to merge naric module '%s'\n", naric_import.path.c_str());
            return 4;
        }
    }
    Parser::clear_pending_naric_imports();

    if (aot_mode) {
#ifdef NARI_HAVE_AOT
        nari::aot::AotCompileOptions opts;
        opts.output_path = output_path;
        opts.runtime_lib = runtime_lib;
        opts.argv0 = argv[0];
        opts.interpreter = interpreter;
        opts.source_path = input_path;
        opts.opt_level = opt_level;
        opts.verbose = verbose || std::getenv("NARI_AOT_VERBOSE") != nullptr;
        nari::aot::AotCompileStats stats;
        std::string error;
        if (!nari::aot::compile_chunk_to_elf(*chunk, opts, stats, error)) {
            fprintf(stderr, "Error: AOT compilation failed: %s\n", error.c_str());
            return 7;
        }
        size_t active_functions = stats.compiled_functions + stats.interpreted_functions;
        printf("AOT compiled %s -> %s (%zu/%zu functions native, %zu interpreted)\n",
               input_path.c_str(), output_path.c_str(), stats.compiled_functions, active_functions,
               stats.interpreted_functions);
        return 0;
#else
        fprintf(stderr, "Error: this build does not support --aot\n");
        return 7;
#endif
    }

    if (dump_mode) {
        nari::bytecode::dump_chunk(*chunk);
        return 0;
    }

    auto bytes = nari::bytecode::BytecodeSerializer::serialize(*chunk);

    if (!nari::write_file(output_path, bytes.data(), bytes.size(), file_error)) {
        fprintf(stderr, "Error: failed to write '%s': %s\n", output_path.c_str(), file_error.message().c_str());
        return 5;
    }

    printf("Compiled %s -> %s (%zu bytes)\n", input_path.c_str(), output_path.c_str(), bytes.size());
    return 0;
}
