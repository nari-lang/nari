// Runtime entry point linked into libnari_aot_runtime.so and called by the
// _start stub in AOT-generated executables.
#include "aot/aot_abi.h"

#include "ast.h"
#include "bytecode.h"
#include "bytecode_serializer.h"
#include "parser_api.h"
#include "runtime.h"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <vector>

extern "C" int nari_aot_run(const NariAotModule *module, int argc, char **argv) {
    std::set_new_handler([] { nari_oom_abort("heap allocation failed"); });

    if (!module || module->abi_version != NARI_AOT_ABI_VERSION) {
        fprintf(stderr, "nari-aot: incompatible runtime/module ABI (got %u, want %u)\n", module ? module->abi_version : 0u, NARI_AOT_ABI_VERSION);
        return 1;
    }
    if (!module->chunk_data || module->chunk_size == 0) {
        fprintf(stderr, "nari-aot: embedded bytecode chunk is missing\n");
        return 1;
    }

    Runtime::reset_shutdown_flag();
    Runtime::reset_runtime_error_flag();

    std::unique_ptr<nari::bytecode::Chunk> chunk(nari::bytecode::BytecodeSerializer::deserialize(module->chunk_data, module->chunk_size));
    if (!chunk) {
        fprintf(stderr, "nari-aot: failed to deserialize embedded bytecode\n");
        return 1;
    }

    // Restore type declarations into the type registry for runtime introspection.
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

    if (module->source_path && *module->source_path) {
        Parser::set_source_filename(module->source_path);
    }

    // Install AOT native entry points on the matching FunctionMeta records.
    for (uint64_t i = 0; i < module->function_count; ++i) {
        const NariAotFunction &desc = module->functions[i];
        if (desc.func_index >= chunk->functions.size() || !desc.entry) {
            fprintf(stderr, "nari-aot: invalid function table entry %llu\n", static_cast<unsigned long long>(i));
            return 1;
        }
        chunk->functions[desc.func_index].jit_entry = reinterpret_cast<void (*)(nari::bytecode::VM *)>(desc.entry);
        if (desc.fast_entry) {
            chunk->functions[desc.func_index].aot_fast_entry = reinterpret_cast<nari::bytecode::AotFastFn>(desc.fast_entry);
        }
        chunk->functions[desc.func_index].param1_no_escape = (desc.reserved & NARI_AOT_FUNC_FLAG_PARAM1_NO_ESCAPE) != 0;
    }
    for (uint64_t i = 0; i < module->leaf_function_count; ++i) {
        const NariAotLeafFunction &desc = module->leaf_functions[i];
        if (desc.func_index >= chunk->functions.size()) {
            fprintf(stderr, "nari-aot: invalid leaf function table entry %llu\n", static_cast<unsigned long long>(i));
            return 1;
        }
        if (desc.entry) {
            chunk->functions[desc.func_index].leaf_method = reinterpret_cast<nari::bytecode::LeafMethodFn>(desc.entry);
        }
    }

    // Flat runtime table used by AOT direct-call fast paths to recover the FunctionMeta ptr for a chunk function index
    std::vector<nari::bytecode::FunctionMeta *> function_meta_table;
    function_meta_table.reserve(chunk->functions.size());
    for (auto &fm : chunk->functions) {
        function_meta_table.push_back(&fm);
    }

    // pre-init all chunk string constants into a flat raw bits table so
    // generated code can load string literal Values with a memory read.
    std::vector<uint64_t> string_const_table;
    string_const_table.reserve(chunk->strings.size());
    for (uint32_t i = 0; i < chunk->strings.size(); ++i) {
        string_const_table.push_back(chunk->get_const_string(i).raw_bits());
    }

    nari::bytecode::VM vm(argc, argv, false);
    vm.aot_function_meta = function_meta_table.data();
    vm.aot_string_consts = string_const_table.data();
    if (!vm.run(chunk.get())) {
        return 1;
    }
    return 0;
}
