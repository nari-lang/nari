// Runtime entry point called from AOT-generated executables.
#include "aot/aot_abi.h"
#ifdef NARI_AOT_NO_INTERPRETER
#include "aot/aot_runtime_hooks.h"
#endif

#include "ast.h"
#include "bytecode.h"
#include "parser/parser_internal.h"
#include "parser_api.h"
#include "runtime.h"
#ifndef NARI_AOT_NO_INTERPRETER
#include "bytecode_serializer.h"
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>

namespace {

const char *g_aot_string_blob = nullptr;

std::string aot_meta_string(const NariAotString &s) {
    if (!g_aot_string_blob || s.len == 0) {
        return {};
    }
    return std::string(g_aot_string_blob + s.offset, static_cast<size_t>(s.len));
}

extern "C" __attribute__((noinline)) void nari_aot_load_types(const NariAotMetadata *md, void *chunk_ptr) {
    g_aot_string_blob = md->string_blob;
    nari::bytecode::Chunk *chunk = static_cast<nari::bytecode::Chunk *>(chunk_ptr);
    if (!md->types || md->type_count == 0) {
        return;
    }
    chunk->types.resize(static_cast<size_t>(md->type_count));
    for (uint64_t ti = 0; ti < md->type_count; ++ti) {
        const NariAotTypeDecl &src = md->types[ti];
        nari::bytecode::TypeInfo &dst = chunk->types[static_cast<size_t>(ti)];
        dst.name = aot_meta_string(src.name);
        dst.is_union = src.is_union != 0;
        dst.alias_target = aot_meta_string(src.alias_target);
        if (Parser::is_registered_type(dst.name)) {
            continue;
        }
        auto type_decl = std::make_unique<nari::TypeDecl>(dst.name, dst.is_union ? nari::TypeDeclKind::Union : nari::TypeDeclKind::Struct);
        if (!dst.alias_target.empty()) {
            type_decl->alias_target = std::make_unique<nari::TypeAnnotation>(dst.alias_target);
        }
        for (uint64_t fi = 0; fi < src.field_count && src.fields; ++fi) {
            const NariAotTypeField &fsrc = src.fields[fi];
            auto field_type = std::make_unique<nari::TypeAnnotation>(aot_meta_string(fsrc.type_name), fsrc.is_array != 0);
            field_type->fixed_array_count = static_cast<size_t>(fsrc.fixed_array_count);
            type_decl->fields.emplace_back(aot_meta_string(fsrc.name), std::move(field_type));
        }
        Parser::register_type(std::move(type_decl));
    }
}

extern "C" __attribute__((noinline)) void nari_aot_load_classes(const NariAotMetadata *md, void *chunk_ptr) {
    g_aot_string_blob = md->string_blob;
    nari::bytecode::Chunk *chunk = static_cast<nari::bytecode::Chunk *>(chunk_ptr);
    if (!md->classes || md->class_count == 0) {
        return;
    }
    for (uint64_t ci = 0; ci < md->class_count; ++ci) {
        const NariAotClassDecl &src = md->classes[ci];
        std::string class_name = aot_meta_string(src.name);
        if (class_name.empty()) {
            continue;
        }
        auto decl = std::make_unique<nari::ClassDecl>(class_name);
        decl->parent_name = aot_meta_string(src.parent_name);
        for (uint64_t gi = 0; gi < src.generic_count && src.generic_params; ++gi) {
            decl->generic_params.push_back(aot_meta_string(src.generic_params[gi]));
        }
        for (uint64_t fi = 0; fi < src.field_count && src.fields; ++fi) {
            const NariAotClassField &fsrc = src.fields[fi];
            decl->fields.emplace_back(aot_meta_string(fsrc.name), static_cast<nari::Visibility>(fsrc.visibility), nullptr);
            decl->fields.back().is_static = fsrc.is_static != 0;
        }
        std::vector<uint64_t> method_funcs;
        method_funcs.reserve(static_cast<size_t>(src.method_count));
        for (uint64_t mi = 0; mi < src.method_count && src.methods; ++mi) {
            const NariAotClassMethod &msrc = src.methods[mi];
            nari::ClassMethod method(aot_meta_string(msrc.name), static_cast<nari::Visibility>(msrc.visibility));
            method.is_static = msrc.is_static != 0;
            method.is_constructor = msrc.is_constructor != 0;
            const uint64_t packed_params = msrc.param_count;
            const uint64_t total_params = packed_params & 0xFFFFu;
            const uint64_t min_params = (packed_params >> 16) & 0x7FFFu;
            const bool has_rest = (packed_params >> 63) != 0;
            method.params.reserve(static_cast<size_t>(total_params));
            for (uint64_t pi = 0; pi < total_params; ++pi) {
                const bool is_rest = has_rest && pi + 1 == total_params;
                const bool is_optional = pi >= min_params && !is_rest;
                method.params.emplace_back("", nullptr, is_rest, nullptr, is_optional);
            }
            decl->methods.push_back(std::move(method));
            method_funcs.push_back(msrc.func_index_plus_one);
        }
        nari::ClassDecl *raw = decl.get();
        Parser::register_class(std::move(decl));
        for (size_t mi = 0; mi < method_funcs.size(); ++mi) {
            if (method_funcs[mi] != 0 && method_funcs[mi] - 1 < chunk->functions.size()) {
                chunk->method_func_idx[&raw->methods[mi]] = static_cast<uint32_t>(method_funcs[mi] - 1);
            }
        }
        if (src.init_func_index != UINT64_MAX && src.init_func_index < chunk->functions.size()) {
            chunk->class_init_idx[raw] = static_cast<uint32_t>(src.init_func_index);
        }
        if (src.has_static_init && src.static_init_func_index < chunk->functions.size()) {
            chunk->class_static_init_idx[raw] = static_cast<uint32_t>(src.static_init_func_index);
        }
    }
}

extern "C" __attribute__((noinline)) void nari_aot_load_enums(const NariAotMetadata *md, void *) {
    g_aot_string_blob = md->string_blob;
    if (!md->enums || md->enum_count == 0) {
        return;
    }
    for (uint64_t ei = 0; ei < md->enum_count; ++ei) {
        const NariAotEnumDecl &src = md->enums[ei];
        std::string enum_name = aot_meta_string(src.name);
        if (enum_name.empty()) {
            continue;
        }
        auto decl = std::make_unique<nari::EnumDecl>(enum_name);
        for (uint64_t gi = 0; gi < src.generic_count && src.generic_params; ++gi) {
            decl->generic_params.push_back(aot_meta_string(src.generic_params[gi]));
        }
        for (uint64_t vi = 0; vi < src.variant_count && src.variants; ++vi) {
            const NariAotEnumVariant &vsrc = src.variants[vi];
            nari::EnumVariant variant(aot_meta_string(vsrc.name));
            if (vsrc.payload_kind == 3) {
                for (uint64_t fi = 0; fi < vsrc.field_count && vsrc.fields; ++fi) {
                    variant.named_fields.emplace_back(aot_meta_string(vsrc.fields[fi]), std::make_unique<nari::TypeAnnotation>("any"));
                }
            } else if (vsrc.payload_kind == 1) {
                variant.tuple_fields.push_back(std::make_unique<nari::TypeAnnotation>("any"));
            } else if (vsrc.payload_kind == 2) {
                variant.tuple_fields.push_back(std::make_unique<nari::TypeAnnotation>("any"));
                variant.tuple_fields.push_back(std::make_unique<nari::TypeAnnotation>("any"));
            }
            decl->variants.push_back(std::move(variant));
        }
        Parser::register_enum(std::move(decl));
    }
}

__attribute__((noinline)) void populate_aot_metadata_chunk(const NariAotMetadata *md, nari::bytecode::Chunk *chunk) {
    g_aot_string_blob = md->string_blob;
    chunk->main_func_idx = static_cast<uint32_t>(md->main_func_idx);

    chunk->strings.reserve(static_cast<size_t>(md->string_count));
    for (uint64_t i = 0; i < md->string_count && md->strings; ++i) {
        const NariAotString &s = md->strings[i];
        if (g_aot_string_blob && s.len) {
            chunk->strings.emplace_back(g_aot_string_blob + s.offset, static_cast<size_t>(s.len));
        } else {
            chunk->strings.emplace_back();
        }
    }
    while (chunk->strings.size() < md->string_count) {
        chunk->strings.emplace_back();
    }

    chunk->functions.resize(static_cast<size_t>(md->function_count));
    for (uint64_t i = 0; i < md->function_count; ++i) {
        nari::bytecode::FunctionMeta &fm = chunk->functions[static_cast<size_t>(i)];
        fm.self_idx = static_cast<uint32_t>(i);
        if (!md->functions || !md->functions[i]) {
            continue;
        }
        const NariAotFunctionMeta &src = *md->functions[i];
        if (g_aot_string_blob && src.name.len) {
            fm.name = std::string(g_aot_string_blob + src.name.offset, static_cast<size_t>(src.name.len));
        } else {
            fm.name.clear();
        }
        fm.param_count = static_cast<uint8_t>(src.param_count);
        fm.capture_count = src.capture_count;
        fm.rest_param_index = static_cast<int8_t>(src.rest_param_index);
        fm.jit_inline_kind = static_cast<JitInlineKind>(static_cast<int32_t>(src.jit_inline_kind));
        fm.jit_inline_imm = src.jit_inline_imm;

        // Pure-native code embeds constants directly.
#ifdef NARI_AOT_NO_INTERPRETER
        fm.local_count = src.var_count;
#else
        fm.var_names.resize(static_cast<size_t>(src.var_count));
#endif
    }

    if (md->load_types && md->type_count) {
        md->load_types(md, chunk);
    }
    if (md->load_classes && md->class_count) {
        md->load_classes(md, chunk);
    }
    if (md->load_enums && md->enum_count) {
        md->load_enums(md, nullptr);
    }
}

#ifdef NARI_AOT_NO_INTERPRETER
__attribute__((noinline)) nari::bytecode::Chunk *build_aot_metadata_chunk(const NariAotMetadata *md) {
    auto *chunk = new nari::bytecode::Chunk();
    populate_aot_metadata_chunk(md, chunk);
    return chunk;
}
#else
__attribute__((noinline)) std::unique_ptr<nari::bytecode::Chunk> build_aot_metadata_chunk(const NariAotMetadata *md) {
    auto chunk = std::make_unique<nari::bytecode::Chunk>();
    populate_aot_metadata_chunk(md, chunk.get());
    return chunk;
}
#endif

#ifdef NARI_AOT_NO_INTERPRETER
extern "C" __attribute__((noinline)) void nari_aot_register_enums(void *vm_ptr) {
    static_cast<nari::bytecode::VM *>(vm_ptr)->register_aot_enum_constructors();
}

extern "C" __attribute__((noinline)) const void *nari_aot_static_fields() {
    return &Parser::get_static_fields();
}

extern "C" __attribute__((noinline)) void nari_aot_run_event_loop(void *vm_ptr) {
    static_cast<nari::bytecode::VM *>(vm_ptr)->run_event_loop();
}

extern "C" __attribute__((noinline)) uint64_t nari_aot_make_variant(void *vm_ptr, uint64_t desc_id, const void *args, uint64_t argc) {
    auto *vm = static_cast<nari::bytecode::VM *>(vm_ptr);
    vm->ensure_registered();
    Value result = vm->runtime->make_variant_value(static_cast<uint16_t>(desc_id), static_cast<const Value *>(args), static_cast<size_t>(argc));
    return result.raw_bits();
}

extern "C" __attribute__((noinline)) uint64_t nari_aot_delegate_call(void *vm_ptr, uint64_t func_bits, const void *args, uint64_t argc) {
    auto *vm = static_cast<nari::bytecode::VM *>(vm_ptr);
    Value func = Value::from_raw(func_bits);
    Value result = vm->runtime->delegate_call(func, static_cast<const Value *>(args), static_cast<size_t>(argc));
    return result.raw_bits();
}
#endif

extern "C" __attribute__((noinline)) int
nari_aot_instantiate_class(void *vm_ptr, const char *name, uint64_t name_len, const void *args_data, uint64_t argc, uint64_t *out_bits) {
    nari::bytecode::VM *vm = static_cast<nari::bytecode::VM *>(vm_ptr);
    std::string class_name(name ? name : "", static_cast<size_t>(name_len));
    if (!Parser::get_registered_class(class_name)) {
        return 0;
    }
    NariVec<Value> args;
    if (argc > 0 && args_data) {
        const Value *vargs = static_cast<const Value *>(args_data);
        for (uint64_t i = 0; i < argc; ++i) {
            args.push_back(vargs[i]);
        }
    }
    Value result = vm->instantiate_class(class_name, std::move(args));
    if (out_bits) {
        *out_bits = result.raw_bits();
    }
    return 1;
}

} // namespace

extern "C" int nari_aot_run(const NariAotModule *module, int argc, char **argv) {
#ifndef NARI_AOT_NO_INTERPRETER
    std::set_new_handler([] { nari_oom_abort("heap allocation failed"); });
#endif

    if (!module || module->abi_version != NARI_AOT_ABI_VERSION) {
        fprintf(stderr, "nari-aot: incompatible runtime/module ABI (got %u, want %u)\n", module ? module->abi_version : 0u, NARI_AOT_ABI_VERSION);
        return 1;
    }

    Runtime::reset_shutdown_flag();
    Runtime::reset_runtime_error_flag();

#ifdef NARI_AOT_NO_INTERPRETER
    if (!module->metadata) {
        fprintf(stderr, "nari-aot: embedded metadata is missing\n");
        return 1;
    }
    nari::bytecode::Chunk *chunk = build_aot_metadata_chunk(module->metadata);
#else
    std::unique_ptr<nari::bytecode::Chunk> chunk_owner;
    if (module->metadata) {
        chunk_owner = build_aot_metadata_chunk(module->metadata);
    } else {
        if (!module->chunk_data || module->chunk_size == 0) {
            fprintf(stderr, "nari-aot: embedded bytecode chunk is missing\n");
            return 1;
        }
        chunk_owner.reset(nari::bytecode::BytecodeSerializer::deserialize(module->chunk_data, module->chunk_size));
        if (!chunk_owner) {
            fprintf(stderr, "nari-aot: failed to deserialize embedded bytecode\n");
            return 1;
        }
    }
    nari::bytecode::Chunk *chunk = chunk_owner.get();
#endif
    if (!chunk) {
        fprintf(stderr, "nari-aot: failed to load embedded metadata\n");
        return 1;
    }

#ifndef NARI_AOT_NO_INTERPRETER
    if (module->source_path && *module->source_path) {
        Parser::set_source_filename(module->source_path);
    }
#endif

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

    // Materialize string constants for direct loads from generated code.
#ifdef NARI_AOT_NO_INTERPRETER
    for (uint32_t i = 0; i < chunk->strings.size(); ++i) {
        chunk->get_const_string(i);
    }
    const uint64_t *string_const_table = reinterpret_cast<const uint64_t *>(chunk->const_string_cache.data());
#else
    std::vector<uint64_t> string_const_table;
    string_const_table.reserve(chunk->strings.size());
    for (uint32_t i = 0; i < chunk->strings.size(); ++i) {
        string_const_table.push_back(chunk->get_const_string(i).raw_bits());
    }
#endif

#ifdef NARI_AOT_NO_INTERPRETER
    // The generated main returns immediately after nari_aot_run, so process
    // teardown reclaims the VM and metadata without running destructors here.
    auto *vm_owner = new nari::bytecode::VM(argc, argv, false);
    nari::bytecode::VM &vm = *vm_owner;
    const AotRuntimeHooks *hooks = static_cast<const AotRuntimeHooks *>(module->metadata->hooks);
    nari_aot_set_runtime_hooks(hooks);
    vm.runtime->set_aot_hooks(hooks);
#else
    nari::bytecode::VM vm(argc, argv, false);
#endif
#ifdef NARI_AOT_NO_INTERPRETER
    vm.aot_string_consts = string_const_table;
#else
    vm.aot_string_consts = string_const_table.data();
#endif
#ifdef NARI_AOT_NO_INTERPRETER
    vm.aot_instantiate_class = module->metadata ? module->metadata->instantiate_class : nullptr;
    vm.aot_register_enums = module->metadata ? module->metadata->register_enums : nullptr;
    vm.runtime->aot_static_fields = module->metadata ? module->metadata->static_fields : nullptr;
    vm.aot_run_event_loop = module->metadata ? module->metadata->run_event_loop : nullptr;
    vm.aot_make_variant = module->metadata ? module->metadata->make_variant : nullptr;
    vm.aot_delegate_call = module->metadata ? module->metadata->delegate_call : nullptr;
#endif
    if (!vm.run(chunk)) {
        return 1;
    }
    return 0;
}

#ifdef NARI_AOT_NO_INTERPRETER
extern "C" __attribute__((noinline)) int nari_aot_run_minimal(const NariAotModule *module, int argc, char **argv) {
    const auto *minimal = reinterpret_cast<const NariAotMinimalModule *>(module);
    if (!minimal || minimal->abi_version != NARI_AOT_ABI_VERSION || !minimal->entry) {
        return 1;
    }
    nari::bytecode::VM *vm_ptr = nari::bytecode::VM::create_minimal(argc, argv);
    vm_ptr->aot_string_consts = minimal->string_consts;
    return vm_ptr->run_minimal(reinterpret_cast<void (*)(nari::bytecode::VM *)>(minimal->entry));
}
#endif
