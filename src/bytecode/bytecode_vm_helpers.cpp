// VM setup/registration/call helpers
#include "ast.h"
#include "bytecode.h"
#include "compiler_support.h"
#include "debugger.h"
#include "gdb_bridge.h"
#include "int_overflow.h"
#include "parser_api.h"
#include "runtime.h"
#ifndef DISABLE_JIT
#include "jit_helpers.h"
#include "jit_tls.h"
#endif
#if !defined(DISABLE_JIT) && !defined(NARI_AOT_NO_INTERPRETER)
#include "jit/runtime/session.h"
#endif
#include <algorithm>
#include <cassert>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>

// returns the number of nested FFI callback frames currently active on this thread.
extern "C" int ffi_reentry_depth();

namespace nari {
namespace bytecode {

// force a full precise mark-sweep using the complete root set (bytecode-VM roots via external_gc_roots_provider)
void VM::jit_safepoint() {
    if (GarbageCollector::instance().should_collect()) {
        gc_collect_roots();
    }
}

// cached object-property read used by the method-JIT LoadProperty helper.
// Mirrors the OP_GET_PROPERTY inline cache
uint32_t VM::field_id_for_name(uint16_t name_idx) {
    if (NARI_UNLIKELY(name_idx >= property_field_ids.size())) {
        property_field_ids.resize(chunk->strings.size(), UINT32_MAX);
    }
    uint32_t &field_id = property_field_ids[name_idx];
    if (field_id == UINT32_MAX) {
        field_id = intern_field(chunk->strings[name_idx]);
    }
    return field_id;
}

Value VM::jit_lookup_object_property(ObjectObj *oobj, uint16_t name_idx) {
    auto &ic = prop_ic[(static_cast<unsigned>(name_idx)) & PROP_IC_MASK];
    if (!oobj->dict_mode && ic.shape == oobj->shape && ic.name_idx == name_idx && ic.slot < oobj->fields.size()) {
        if (aot_string_consts != nullptr && name_idx < chunk->strings.size()) {
            Value sv = Value::from_raw(aot_string_consts[name_idx]);
            if (sv.is_string() && !sv.is_sso()) {
                auto *sk = static_cast<StringObj *>(sv.heap_ptr());
                if (sk->cached_shape != oobj->shape) {
                    sk->cached_shape = oobj->shape;
                    sk->cached_slot = ic.slot;
                }
            }
        }
        if (name_idx < prop_static_ic.size() && prop_static_ic[name_idx].shape != oobj->shape) {
            auto &sic = prop_static_ic[name_idx];
            sic.shape2 = sic.shape;
            sic.slot2 = sic.slot;
            sic.lazy_mask2 = sic.lazy_mask;
            sic.shape = oobj->shape;
            sic.slot = ic.slot;
            sic.lazy_mask = ic.slot < 64 ? uint64_t{1} << ic.slot : uint64_t{0};
        }
        return NARI_LIKELY(oobj->lazy_field_mask == 0) ? oobj->fields[ic.slot] : *oobj->materialize_lazy_field(ic.slot);
    }
    if (!oobj->dict_mode) {
        const uint32_t sit = oobj->shape->slot_of(field_id_for_name(name_idx));
        if (sit != ObjectShape::NoSlot) {
            ic.shape = oobj->shape;
            ic.name_idx = name_idx;
            ic.slot = sit;
            if (aot_string_consts != nullptr && name_idx < chunk->strings.size()) {
                Value sv = Value::from_raw(aot_string_consts[name_idx]);
                if (sv.is_string() && !sv.is_sso()) {
                    auto *sk = static_cast<StringObj *>(sv.heap_ptr());
                    sk->cached_shape = oobj->shape;
                    sk->cached_slot = sit;
                }
            }
            if (name_idx < prop_static_ic.size()) {
                auto &sic = prop_static_ic[name_idx];
                if (sic.shape != oobj->shape) {
                    sic.shape2 = sic.shape;
                    sic.slot2 = sic.slot;
                    sic.lazy_mask2 = sic.lazy_mask;
                    sic.shape = oobj->shape;
                    sic.slot = sit;
                    sic.lazy_mask = sit < 64 ? uint64_t{1} << sit : uint64_t{0};
                }
            }
            return NARI_LIKELY(oobj->lazy_field_mask == 0) ? oobj->fields[sit] : *oobj->materialize_lazy_field(sit);
        }
        return Value::none();
    }
    Value *value = oobj->get_field_by_id(field_id_for_name(name_idx));
    return value ? *value : Value::none();
}

void VM::run_event_loop() {
    while (runtime->has_pending_events() && !has_error && !Runtime::g_shutdown_requested.load() && !Runtime::g_runtime_error_occurred.load()) {
        runtime->process_completed_io(); // set_timeout completions
        runtime->fire_due_intervals();   // set_interval deadlines
        NARI_SLEEP_MILLIS(1);
    }
}

void VM::process_completed_io_for_jit() {
    runtime->process_completed_io();
}

void VM::ensure_static_fields_inited_for_jit(const std::string &class_name, const nari::ClassDecl *class_decl) {
    ensure_static_fields_inited(class_name, class_decl);
}

void VM::gc_collect_roots() {
    auto &gc = GarbageCollector::instance();
    if (!gc.is_enabled() || !runtime) {
        return;
    }
    auto roots = runtime->collect_gc_roots();
    // root the current 'this' receiver, which lives only as a raw ClassInstance* while a method body runs nested
    // statements.
    Value recv_root;
    if (current_instance) {
        recv_root = Value::from_class_instance(current_instance);
        roots.push_back(&recv_root);
    }
    gc.collect(roots);
}

const ObjectShape *VM::aot_object_shape_for_site(const uint8_t *site, uint32_t size, const uint32_t *string_indices) {
    MakeObjectIC &ic = make_object_ic[(reinterpret_cast<uintptr_t>(site) * 2654435761ull >> 24) & MAKE_OBJ_IC_MASK];
    if (NARI_LIKELY(ic.site == site && ic.shape != nullptr && ic.shape->field_ids.size() == size)) {
        return ic.shape;
    }
    const ObjectShape *sh = object_shape_registry().empty_shape();
    for (uint32_t i = 0; i < size; i++) {
        if (string_indices[i] >= chunk->strings.size()) {
            return sh;
        }
        sh = object_shape_registry().extend(sh, intern_field(chunk->strings[string_indices[i]]));
    }
    ic.site = site;
    ic.shape = sh;
    ic.raw_keys_valid = 0;
    return sh;
}

Value VM::make_object_cached(const uint8_t *site, uint32_t size) {
    const size_t pairs_base = stack.size() - size * 2;
    MakeObjectIC &ic = make_object_ic[(reinterpret_cast<uintptr_t>(site) * 2654435761ull >> 24) & MAKE_OBJ_IC_MASK];

    // Fast path: compare cached raw immutable-key bits (zero StringObj derefs) or interned field_ids.
    if (NARI_LIKELY(ic.site == site && ic.shape != nullptr && ic.shape->field_ids.size() == size)) {
        const ObjectShape *cached = ic.shape;
        const Value *pairs = stack.data() + pairs_base;
        bool match = true;
        if (NARI_LIKELY(ic.raw_keys_valid && size <= ObjectObj::kInlineFieldCap)) {
            for (uint32_t i = 0; i < size; i++) {
                if (NARI_UNLIKELY(pairs[i * 2].raw_bits() != ic.key_raw[i])) {
                    match = false;
                    break;
                }
            }
        } else {
            const uint32_t *fids = cached->field_ids.data();
            for (uint32_t i = 0; i < size; i++) {
                const Value &key = pairs[i * 2];
                if (NARI_LIKELY(key.is_string() && !key.is_sso())) {
                    auto *sk = static_cast<StringObj *>(key.heap_ptr());
                    if (NARI_UNLIKELY(sk->field_id == UINT32_MAX)) {
                        sk->field_id = intern_field(sk->s);
                    }
                    if (NARI_LIKELY(sk->field_id == fids[i])) {
                        continue;
                    }
                    match = false;
                    break;
                }
                if (!key.is_string() || key.get_string() != cached->name_at(i)) {
                    match = false;
                    break;
                }
            }
        }
        if (NARI_LIKELY(match)) {
            ObjectObj *oobj;
            Value *dst;
            if (NARI_LIKELY(size <= ObjectObj::kInlineFieldCap)) {
                oobj = new ObjectObj(cached, size);
                dst = oobj->inline_fields_ptr();
            } else {
                oobj = new ObjectObj(cached);
                dst = oobj->init_fields_uninitialized(size);
                oobj->shape_version = size;
            }
            for (uint32_t i = 0; i < size; i++) {
                dst[i] = pairs[i * 2 + 1];
            }
            GarbageCollector::instance().track_sized(oobj, static_cast<uint32_t>(sizeof(ObjectObj) + size * sizeof(Value)));
            stack.storage_end = stack.storage_begin + pairs_base;
            return Value::from_raw(Value::NB_HEAP_TAG | reinterpret_cast<uint64_t>(oobj));
        }
    }

    // Slow path: materialize dynamic keys and establish the site's shape.
    uint64_t raw_keys[ObjectObj::kInlineFieldCap] = {};
    bool all_immutable_keys = (size <= ObjectObj::kInlineFieldCap);
    NariVec<std::pair<std::string, Value>> pairs(size);
    for (int i = static_cast<int>(size) - 1; i >= 0; i--) {
        pairs[i].second = pop();
        Value k = pop();
        if (all_immutable_keys) {
            if (k.is_string() && !k.is_sso() && static_cast<StringObj *>(k.heap_ptr())->immutable) {
                raw_keys[i] = k.raw_bits();
            } else {
                all_immutable_keys = false;
            }
        }
        pairs[i].first = k.to_string();
    }
    Value obj_val = Value::make_object();
    ObjectObj *oobj = obj_val.get_obj_ptr();

    // slow path: build via set_field, then cache the resulting shape.
    if (size > ObjectObj::kInlineFieldCap && size <= ObjectObj::kDictModeThreshold) {
        oobj->detach_inline_fields_for_grow(size);
    }
    for (auto &[k, v] : pairs) {
        oobj->set_field(k, std::move(v));
    }
    if (!oobj->dict_mode && oobj->shape->field_ids.size() == size) {
        ic.site = site;
        ic.shape = oobj->shape;
        ic.raw_keys_valid = all_immutable_keys ? 1 : 0;
        if (all_immutable_keys) {
            for (uint32_t i = 0; i < size; i++) {
                ic.key_raw[i] = raw_keys[i];
            }
        }
    }
    return obj_val;
}

VM::~VM() {
#if !defined(DISABLE_JIT) && !defined(NARI_AOT_NO_INTERPRETER)
    jit_session.reset();
#endif
#ifdef NARI_AOT_NO_INTERPRETER
    // Standalone AOT executables exit right after run(). Release the runtime
    // through normal member destruction without walking the GC heap at exit.
#else
    // Stop I/O workers before the final sweep: in-flight ops can still
    // write through HandleData* and must finish while the heap is intact.
    // ~ScriptRuntime would do this, but only after this body runs.
    if (runtime && runtime->io_pool) {
        runtime->io_pool->shutdown();
        runtime->io_pool.reset();
    }
    // drop every VM-owned reference first so any still tracked
    // heap object is unreachable by roots then force a final sweep
    stack.clear();
    globals.clear();
    builtins.clear();
    frames.clear();
    try_stack.clear();
    global_cache.clear();
    global_cache_valid.clear();
    // The chunk (caller-owned) and Parser static fields outlive this VM,
    // so their Values must survive the final sweep.
    NariVec<const Value *> persistent_roots;
    if (chunk) {
        for (size_t i = 0; i < chunk->const_string_cache.size(); i++) {
            if (!chunk->const_string_cache[i].is_none()) {
                persistent_roots.push_back(&chunk->const_string_cache[i]);
            }
        }
    }
    for (const auto &[key, val] : Parser::get_static_fields()) {
        (void)key;
        persistent_roots.push_back(&val);
    }
    GarbageCollector::instance().force_collect(persistent_roots);
#endif
}

void VM::set_global(const std::string &name, const Value &val) {
#ifdef NARI_AOT_NO_INTERPRETER
    ensure_registered();
#endif
    globals[name] = val;
    // Compiled bytecode reads through an indexed global cache. Host-side
    // writes (extensions, recovery paths) must update that cache as well or
    // scripts keep seeing the stale value.
    if (chunk) {
        const size_t n = std::min(chunk->strings.size(), global_cache.size());
        for (size_t i = 0; i < n; ++i) {
            if (chunk->strings[i] == name) {
                global_cache[i] = val;
                global_cache_valid[i] = 1;
                break;
            }
        }
    }
}

Value VM::append_global_string(uint32_t name_idx) {
#ifdef NARI_AOT_NO_INTERPRETER
    ensure_registered();
#endif
    const std::string &name = chunk->strings[name_idx];
    Value rhs = pop();
    // Pop rhs before taking a reference into globals to avoid aliasing if the same variable is also the right-hand side.
    Value &slot = globals[name];
    if (slot.is_mutable_heap_string()) {
        static_cast<StringObj *>(slot.heap_ptr())->invalidate_field_cache();
        std::string &dst = slot.get_string();
        if (rhs.is_sso()) {
            uint8_t len = rhs.sso_len();
            if (len == 1) {
                dst += rhs.sso_char(0);
            } else if (len > 0) {
                char buf[5];
                for (uint8_t i = 0; i < len; i++) {
                    buf[i] = rhs.sso_char(i);
                }
                dst.append(buf, len);
            }
        } else if (rhs.is_string()) {
            dst += ((const Value &)rhs).get_string();
        } else {
            slot = Value::make_string(slot.to_string() + rhs.to_string());
        }
    } else {
        slot = Value::make_string(slot.to_string() + rhs.to_string());
    }
    if (name_idx < global_cache.size()) {
        global_cache[name_idx] = slot;
        global_cache_valid[name_idx] = 1;
    }
    return slot;
}

bool VM::lookup_function_index(const std::string &name, uint32_t &out) const {
#ifdef NARI_AOT_NO_INTERPRETER
    if (!chunk) {
        return false;
    }
    for (uint32_t i = 0; i < chunk->functions.size(); ++i) {
        const std::string &fn_name = chunk->functions[i].name;
        if (fn_name.size() == name.size() && (name.empty() || std::memcmp(fn_name.data(), name.data(), name.size()) == 0)) {
            out = i;
            return true;
        }
    }
    return false;
#else
    auto it = func_indices.find(name);
    if (it == func_indices.end()) {
        return false;
    }
    out = it->second;
    return true;
#endif
}

const Value &VM::get_global(const std::string &name) {
#ifdef NARI_AOT_NO_INTERPRETER
    ensure_registered();
#endif
    static const Value none_val;

    auto it = globals.find(name);
    if (it != globals.end()) {
        return it->second;
    }

    auto bit = builtins.find(name);
    if (bit != builtins.end()) {
        return bit->second;
    }

#ifdef NARI_AOT_NO_INTERPRETER
    if (chunk) {
        for (const auto &ti : chunk->types) {
            if (ti.name == name) {
                globals[name] = Value::make_string(name);
                return globals[name];
            }
        }
    }
#else
    if (Parser::get_registered_type(name)) {
        globals[name] = Value::make_string(name);
        return globals[name];
    }
#endif

    return none_val;
}

const Value &VM::get_internal_builtin(uint16_t id) {
#ifdef NARI_AOT_NO_INTERPRETER
    ensure_registered();
#endif
    static const Value none_val;
    if (id < internal_builtins.size()) {
        return internal_builtins[id];
    }
    return none_val;
}

void VM::ensure_string_ic_caches() {
    if (!chunk) {
        return;
    }
    const size_t n = chunk->strings.size();
    if (prop_static_ic.size() == n) {
        return;
    }
    prop_static_ic.resize(n);
    method_ic_fn.resize(n, nullptr);
    method_ic_state.resize(n, 0);
    property_field_ids.resize(n, UINT32_MAX);
    method_field_ids.resize(n, UINT32_MAX);
    method_ic_shapes.resize(n, nullptr);
    method_ic_slots.resize(n, UINT32_MAX);
    method_ic_shapes2.resize(n, nullptr);
    method_ic_slots2.resize(n, UINT32_MAX);
    class_method_ic.resize(n);
    class_method_ic_data = class_method_ic.data();
    class_prop_ic.resize(n);
    class_prop_ic_data = class_prop_ic.data();
    new_instance_ic.resize(n);
}

void VM::rebuild_global_cache() {
    if (!chunk) {
        return;
    }
    const size_t n = chunk->strings.size();
    global_cache.assign(n, Value{});
    global_cache_valid.assign(n, 0);
    make_object_ic_data = make_object_ic;
#ifndef NARI_AOT_NO_INTERPRETER
    ensure_string_ic_caches();
#endif
    for (size_t i = 0; i < n; i++) {
        const std::string &name = chunk->strings[i];
        auto it = globals.find(name);
        if (it != globals.end()) {
            global_cache[i] = it->second;
            global_cache_valid[i] = 1;
            continue;
        }
        auto bit = builtins.find(name);
        if (bit != builtins.end()) {
            global_cache[i] = bit->second;
            global_cache_valid[i] = 1;
        }
    }
}

void VM::register_builtin(const std::string &name) {
    Value &slot = builtins[name];
    slot = Value::make_function(name);
    // pre-resolve the runtime builtin member-fn pointer so that JIT call
    // sites can skip the per-call hash lookups in builtins.find + runtime->call_builtin.
    if (runtime) {
        ScriptRuntime::BuiltinFn func = runtime->lookup_builtin_member(name);
        if (func) {
            auto &data = slot.get_function();
            data.jit_builtin_id = ScriptRuntime::intern_jit_builtin(func);
        }
    }
}

void VM::ensure_static_fields_inited(const std::string &class_name, const nari::ClassDecl *class_decl) {
    auto &inited = Parser::get_static_inited_classes();
    if (inited.count(class_name)) {
        return;
    }
    inited.insert(class_name);
    auto &fields = Parser::get_static_fields();
    // seed every static field first: the compiled initializer only assigns the defaulted ones,
    // and a default expression may read another static field of the same class.
    for (const auto &field : class_decl->fields) {
        if (field.is_static) {
            fields[class_name + "." + field.name] = Value::none();
        }
    }

    auto it = chunk->class_static_init_idx.find(class_decl);
    if (it != chunk->class_static_init_idx.end()) {
        ClassContextScope ctx_scope(*this, nullptr, class_name);
        call_class_function_sync(it->second, nullptr, 0, nullptr);
    }
}

static ClassLayout *get_or_create_class_layout(const std::string &class_name, const std::vector<const nari::ClassField *> &all_fields) {
    auto &layout_reg = class_layout_registry();
    auto layout_it = layout_reg.find(class_name);
    if (layout_it == layout_reg.end()) {
        ClassLayout layout;
        layout.names.reserve(all_fields.size());
        layout.index.reserve(all_fields.size());
        for (size_t i = 0; i < all_fields.size(); i++) {
            layout.names.push_back(all_fields[i]->name);
            layout.index[all_fields[i]->name] = i;
            if (all_fields[i]->visibility == nari::Visibility::Private) {
                layout.private_fields.insert(all_fields[i]->name);
            }
        }
        layout_it = layout_reg.emplace(class_name, std::move(layout)).first;
    }
    return &layout_it->second;
}

// Min args = params with no default.
// Max = all params, or UINT32_MAX for rest params.
static void ctor_min_max_args(const nari::ClassMethod *ctor, uint32_t &min_args, uint32_t &max_args) {
    min_args = 0;
    max_args = 0;
    for (const auto &p : ctor->params) {
        if (p.is_rest) {
            max_args = UINT32_MAX;
            return;
        }
        max_args++;
        if (!p.default_value && !p.is_optional) {
            min_args++;
        }
    }
}

// Warns if got is outside [min_args, max_args].
// UINT32_MAX max_args means rest params.
static void warn_bad_ctor_argc(const std::string &class_name, uint32_t min_args, uint32_t max_args, size_t got) {
    if (got >= min_args && (max_args == UINT32_MAX || got <= max_args)) {
        return;
    }
    if (min_args == max_args) {
        fprintf(stderr, "constructor '%s' takes %u %s, got %zu\n", class_name.c_str(), min_args, min_args == 1 ? "argument" : "arguments", got);
    } else if (max_args == UINT32_MAX) {
        fprintf(stderr, "constructor '%s' takes at least %u arguments, got %zu\n", class_name.c_str(), min_args, got);
    } else {
        fprintf(stderr, "constructor '%s' takes %u-%u arguments, got %zu\n", class_name.c_str(), min_args, max_args, got);
    }
}

Value VM::instantiate_class(const std::string &class_name, NariVec<Value> args) {
#ifdef NARI_AOT_NO_INTERPRETER
    ensure_registered();
#endif
    const nari::ClassDecl *class_decl = Parser::get_registered_class(class_name);
    if (!class_decl) {
        fprintf(stderr, "bytecode: unknown class '%s'\n", class_name.c_str());
        return Value::none();
    }

    ClassInstance *instance = new ClassInstance(class_name);
    instance->type_tag = ValueTag::ClassInstance;
    GarbageCollector::instance().track(instance, GarbageCollector::TrackedType::ClassInstance);

    std::vector<const nari::ClassField *> all_fields;
    bc_collect_all_fields(class_decl, all_fields);

    // register class layout once (shared across all instances)
    instance->layout = get_or_create_class_layout(class_name, all_fields);

    // fields start empty; the compiled initializer assigns each declared default in MRO order
    instance->init_fields(all_fields.size());

    // Warn if arg count is outside the ctor's accepted range.
    const nari::ClassMethod *ctor = bc_find_method(class_decl, "init");
    if (ctor && ctor->is_constructor) {
        uint32_t min_args = 0;
        uint32_t max_args = 0;
        ctor_min_max_args(ctor, min_args, max_args);
        warn_bad_ctor_argc(class_name, min_args, max_args, args.size());
    }

    // run <Class>.__init__: field defaults, then a forward to the (possibly inherited) constructor
    auto init_it = chunk->class_init_idx.find(class_decl);
    if (init_it != chunk->class_init_idx.end()) {
        Value recv = Value::from_class_instance(instance);
        // keeps the half-built instance GC-rooted and lets defaults/ctor touch private fields
        ClassContextScope ctx_scope(*this, instance, class_name);
        call_class_function_sync(init_it->second, args.data(), args.size(), &recv);
    }

    return Value::from_class_instance(instance);
}

Value VM::instantiate_class_cached(uint32_t name_idx, const Value *args, size_t argc) {
    if (NARI_UNLIKELY(new_instance_ic.size() != chunk->strings.size())) {
        ensure_string_ic_caches();
    }
    if (NARI_UNLIKELY(name_idx >= new_instance_ic.size())) {
        NariVec<Value> vargs;
        if (args && argc > 0) {
            for (size_t i = 0; i < argc; ++i) {
                vargs.push_back(args[i]);
            }
        }
        return instantiate_class(chunk->strings[name_idx], std::move(vargs));
    }
    const std::string &class_name = chunk->strings[name_idx];
    NewInstanceIC &ic = new_instance_ic[name_idx];
    if (NARI_UNLIKELY(ic.layout == nullptr)) {
        const nari::ClassDecl *class_decl = Parser::get_registered_class(class_name);
        if (!class_decl) {
            fprintf(stderr, "bytecode: unknown class '%s'\n", class_name.c_str());
            return Value::none();
        }
        std::vector<const nari::ClassField *> all_fields;
        bc_collect_all_fields(class_decl, all_fields);
        ic.layout = get_or_create_class_layout(class_name, all_fields);
        ic.field_count = static_cast<uint32_t>(all_fields.size());
        const nari::ClassMethod *ctor = bc_find_method(class_decl, "init");
        if (ctor && ctor->is_constructor) {
            ic.has_ctor = true;
            ctor_min_max_args(ctor, ic.ctor_min_args, ic.ctor_max_args);
        }
        auto init_it = chunk->class_init_idx.find(class_decl);
        ic.init_func_idx = (init_it != chunk->class_init_idx.end()) ? init_it->second : UINT32_MAX;
    }

    ClassInstance *instance = new ClassInstance(class_name);
    instance->type_tag = ValueTag::ClassInstance;
    instance->layout = ic.layout;
    instance->init_fields(ic.field_count);
    GarbageCollector::instance().track(instance, GarbageCollector::TrackedType::ClassInstance);

    if (NARI_UNLIKELY(ic.has_ctor)) {
        warn_bad_ctor_argc(class_name, ic.ctor_min_args, ic.ctor_max_args, argc);
    }

    if (NARI_LIKELY(ic.init_func_idx != UINT32_MAX)) {
        Value recv = Value::from_class_instance(instance);
        ClassContextScope ctx_scope(*this, instance, class_name);
        call_class_function_sync(ic.init_func_idx, args, argc, &recv);
    }

    return Value::from_class_instance(instance);
}

Value VM::call_class_method(ClassInstance *instance, const std::string &method_name, NariVec<Value> args) {
#ifdef NARI_AOT_NO_INTERPRETER
    ensure_registered();
#endif
    const nari::ClassDecl *class_decl = Parser::get_registered_class(instance->class_name);
    if (!class_decl) {
        return bytecode_runtime_fatal("Unknown class '" + instance->class_name + "'!", "");
    }

    const nari::ClassMethod *method = bc_find_method(class_decl, method_name);
    if (!method) {
        return bytecode_runtime_fatal("Class '" + instance->class_name + "' has no method '" + method_name + "'!", "");
    }

    if (method->visibility == nari::Visibility::Private) {
        if (current_class_name != instance->class_name) {
            return bytecode_runtime_fatal("Cannot call private method '" + method_name + "' of " + "'" + instance->class_name + "'!", "");
        }
    }

    // bc_find_method may resolve to a parent's method; method_func_idx is keyed by the
    // ClassMethod pointer, so inherited dispatch lands on the parent's compiled function.
    auto it = chunk->method_func_idx.find(method);
    if (it == chunk->method_func_idx.end()) {
        return Value::none();
    }

    Value recv = Value::from_class_instance(instance);
    ClassContextScope ctx_scope(*this, instance, instance->class_name);
    return call_class_function_sync(it->second, args.data(), args.size(), &recv);
}

bool VM::resolve_class_method_ic(ClassInstance *instance, uint32_t method_name_idx, uint32_t &out_func_idx, bool &out_is_private) {
    const std::string &method_name = chunk->strings[method_name_idx];
    const nari::ClassDecl *class_decl = Parser::get_registered_class(instance->class_name);
    if (!class_decl) {
        return false;
    }
    const nari::ClassMethod *method = bc_find_method(class_decl, method_name);
    if (!method) {
        return false;
    }
    auto it = chunk->method_func_idx.find(method);
    if (it == chunk->method_func_idx.end()) {
        return false;
    }
    out_func_idx = it->second;
    out_is_private = (method->visibility == nari::Visibility::Private);
    if (class_method_ic.size() != chunk->strings.size()) {
        ensure_string_ic_caches();
    }
    if (instance->layout && method_name_idx < class_method_ic.size() && instance->layout->index.find(method_name) == instance->layout->index.end()) {
        FunctionMeta *meta = &chunk->functions[out_func_idx];
        const bool fast_ok =
            !out_is_private && instance->layout->private_fields.empty() && meta->rest_param_index < 0 && meta->capture_count == 0 && meta->num_locals() <= 8;
        ClassMethodIC &ic = class_method_ic[method_name_idx];
        const LeafMethodFn leaf = (fast_ok && meta->leaf_method) ? meta->leaf_method : &nari::bytecode::leaf_method_deopt_stub;
        if (ic.layout0 == nullptr || ic.layout0 == instance->layout) {
            ic.layout0 = instance->layout;
            ic.meta0 = meta;
            ic.compiled0 = nullptr;
            ic.leaf0 = leaf;
            ic.func_idx0 = out_func_idx;
            ic.locals0 = meta->num_locals();
            ic.priv0 = out_is_private ? 1 : 0;
            ic.fast0 = fast_ok ? 1 : 0;
        } else {
            ic.layout1 = instance->layout;
            ic.meta1 = meta;
            ic.compiled1 = nullptr;
            ic.leaf1 = leaf;
            ic.func_idx1 = out_func_idx;
            ic.locals1 = meta->num_locals();
            ic.priv1 = out_is_private ? 1 : 0;
            ic.fast1 = fast_ok ? 1 : 0;
        }
    }
    return true;
}

void VM::refresh_class_method_ic_jit(uint32_t method_name_idx, const ClassLayout *layout) {
#if !defined(DISABLE_JIT) && !defined(NARI_AOT_NO_INTERPRETER)
    if (!layout || method_name_idx >= class_method_ic.size()) {
        return;
    }
    ClassMethodIC &ic = class_method_ic[method_name_idx];
    if (ic.layout0 == layout && ic.fast0 && !ic.compiled0) {
        ic.compiled0 = resolve_jit_method(ic.func_idx0, {});
        if (ic.meta0 && ic.meta0->leaf_method) {
            ic.leaf0 = ic.meta0->leaf_method;
        } else if (ic.compiled0 && jit_session) {
            // TODO(jit): leaf-method inlining is not wired up yet!
            // deopt to the interpreter until the emit support lands.
            ic.leaf0 = &nari::bytecode::leaf_method_deopt_stub;
        }
    } else if (ic.layout1 == layout && ic.fast1 && !ic.compiled1) {
        ic.compiled1 = resolve_jit_method(ic.func_idx1, {});
        if (ic.meta1 && ic.meta1->leaf_method) {
            ic.leaf1 = ic.meta1->leaf_method;
        } else if (ic.compiled1 && jit_session) {
            // TODO(jit): leaf-method inlining is not wired up yet!
            // deopt to the interpreter until the emit support lands.
            ic.leaf1 = &nari::bytecode::leaf_method_deopt_stub;
        }
    }
#else
    (void)method_name_idx;
    (void)layout;
#endif
}

void VM::ensure_registered() {
#ifdef NARI_AOT_NO_INTERPRETER
    if (aot_registered) {
        return;
    }
    aot_registered = true;
    register_all_builtins();
    if (chunk) {
        register_chunk_functions(0);
        rebuild_global_cache();
    }
#endif
}

void VM::register_all_builtins() {
    // Public globals only!
#ifdef NARI_AOT_NO_INTERPRETER
    for (uint64_t i = 0; i < nari_aot_global_builtin_count; ++i) {
        register_builtin(nari_aot_global_builtins[i].name);
    }
#else
#define REGISTER_BUILTIN(bname, method) register_builtin(bname);
    BUILTIN_FUNCTIONS(REGISTER_BUILTIN)
#undef REGISTER_BUILTIN
#endif
    // Module-scoped internal builtins
    internal_builtins.clear();
    internal_builtins.resize(static_cast<size_t>(InternalBuiltin::Count));
#ifdef NARI_AOT_NO_INTERPRETER
    for (uint64_t i = 0; i < nari_aot_internal_builtin_count; ++i) {
        const NariAotInternalBuiltin &entry = nari_aot_internal_builtins[i];
        if (entry.id < internal_builtins.size()) {
            Value v = Value::make_function(entry.name);
            v.get_function().jit_builtin_id = ScriptRuntime::intern_jit_builtin(entry.fn);
            internal_builtins[entry.id] = v;
        }
    }
#else
    for (uint16_t id = 1; id < static_cast<uint16_t>(InternalBuiltin::Count); id++) {
        if (ScriptRuntime::internal_builtin_fn(id)) {
            internal_builtins[id] = ScriptRuntime::make_internal_function(id);
        }
    }
#endif
    // also register any extension builtins added via ScriptRuntime::register_extension()
    for (auto &[name, _] : ScriptRuntime::get_extension_table()) {
        register_builtin(name);
    }
}

Value VM::call_builtin(const std::string &name, Value *argv, size_t argc) {
    Value result = runtime->call_builtin(name, argv, argc, nullptr);
    if (NARI_UNLIKELY(Runtime::g_runtime_error_occurred.load())) {
        has_error = true;
        return Value::none();
    }
    return result;
}

Value VM::call_builtin_member(ScriptRuntime::BuiltinFn fn, Value *argv, size_t argc) {
    Value result = runtime->call_builtin_member(fn, argv, argc, nullptr);
    if (NARI_UNLIKELY(Runtime::g_runtime_error_occurred.load())) {
        has_error = true;
        return Value::none();
    }
    return result;
}

// push the result of a builtin call, but first check whether the builtin raised a script-catchable throw
bool VM::push_builtin_result(Value result) {
    if (has_error) {
        return false;
    }
    if (NARI_UNLIKELY(Runtime::g_runtime_error_occurred.load())) {
        has_error = true;
        return false;
    }
    if (runtime->has_pending_throw()) {
        Value err = runtime->take_pending_throw();
        return dispatch_throw(err);
    }
    VM::push(std::move(result));
    return true;
}

#if !defined(DISABLE_JIT) && !defined(NARI_AOT_NO_INTERPRETER)
void VM::note_jit_callee(uint32_t func_idx) {
    // Once compiled, stop touching the call_counts hash map on every call, saves a map lookup
    if (jit_session.get() && !jit_session.get()->method_compiled(func_idx) && ++call_counts[func_idx] == JIT_THRESHOLD &&
        !jit_session->has_profitable_trace(func_idx)) {
        // jit_captures_raw currently points at func_idx's own closure captures
        // (see jit_call_value_impl), letting the compiler resolve LoadCapture callees.
        jit_session.get()->compile_method(*chunk, func_idx, this, true);
    }
}
#endif

void VM::call_user_function(
    uint32_t func_idx, const std::vector<Value> &args, const std::vector<Value> *captures, const CapturesList &cell_captures, const Value *receiver
) {
    if (captures && !captures->empty() && !cell_captures) {
        auto cells = make_captures();
        cells->reserve(captures->size());
        for (const auto &v : *captures) {
            cells->push_back(CellRef::make(v));
        }
        call_user_function_span(func_idx, args.data(), args.size(), cells, receiver);
        return;
    }
    call_user_function_span(func_idx, args.data(), args.size(), cell_captures, receiver);
}

#ifndef DISABLE_JIT
VM::JitMethodEntry VM::resolve_jit_method(uint32_t func_idx, const CapturesList &cell_captures) {
    FunctionMeta &meta = chunk->functions[func_idx];
#ifdef NARI_AOT_NO_INTERPRETER
    (void)cell_captures;
    return meta.jit_entry;
#else
    if (NARI_LIKELY(meta.jit_entry != nullptr)) {
        return meta.jit_entry;
    }
    auto *session = jit_session.get();
    if (!session) {
        return nullptr;
    }
    auto compiled = session->method_entry(func_idx);
    if (!compiled && ++call_counts[func_idx] == JIT_THRESHOLD && !session->has_profitable_trace(func_idx)) {
        auto *saved_caps = jit_captures_raw;
        jit_captures_raw = cell_captures.get();
        session->compile_method(*chunk, func_idx, this, true);
        jit_captures_raw = saved_caps;
        compiled = session->method_entry(func_idx);
    }
    if (compiled) {
        meta.jit_entry = compiled;
    }
    return compiled;
#endif
}

bool VM::invoke_jit_method(JitMethodEntry compiled, const CapturesList &cell_captures) {
    if (!compiled || ffi_reentry_depth() != 0) {
        return false;
    }
    auto *prev_captures = jit_captures_raw;
    set_jit_captures_raw(cell_captures.get());
    jit_call_depth++;
    compiled(this);
    jit_call_depth--;
    set_jit_captures_raw(prev_captures);
    return true;
}
#endif

#ifdef NARI_AOT_NO_INTERPRETER
__attribute__((noinline))
#endif
void VM::handle_call_stack_overflow() {
    fprintf(stderr, "Stack Overflow: maximum call-depth exceeded!\n");
    has_error = true;
    if (jit_call_depth > 0) {
        jit_bail = true;
    } else if (this->overflow_jmp) {
        std::longjmp(*this->overflow_jmp, 1);
    }
}

#ifdef NARI_AOT_NO_INTERPRETER
__attribute__((noinline))
#endif
void VM::pack_rest_args(const Value *args, size_t argc, size_t rest_idx, size_t locals_needed) {
    const Value missing_arg = Value::none();
    for (size_t i = 0; i < locals_needed; i++) {
        if (i < rest_idx) {
            stack.push_back(i < argc ? args[i] : missing_arg);
        } else if (i == rest_idx) {
            const size_t rest_count = argc > rest_idx ? argc - rest_idx : 0;
            stack.push_back(Value::make_array(rest_count ? args + rest_idx : nullptr, rest_count));
        } else {
            stack.push_back(Value::none());
        }
    }
}

#ifdef NARI_AOT_NO_INTERPRETER
__attribute__((noinline))
#endif
void VM::finish_call_frame(
    FunctionMeta *func,
    uint32_t func_idx,
    size_t slot_base,
    const Value &closure_root,
    const CapturesList &cell_captures,
    const Value *receiver
#ifndef DISABLE_JIT
    ,
    JitMethodEntry compiled
#endif
) {
    CallFrame &frame = push_jit_frame(func, slot_base, closure_root);
    if (receiver) {
        frame.receiver = *receiver;
    }
    // Root captures on the frame before any JIT call: compiled code can
    // overwrite jit_captures_raw with a callee's captures and trigger GC.
    if (cell_captures) {
        frame.captures = cell_captures;
    }

#if !defined(NARI_BYTECODE_ONLY) && !defined(NARI_AOT_NO_INTERPRETER)
    if (NARI_UNLIKELY(gdb_nari_active)) {
        gdb_nari_note_function(*this, func_idx);
    }
#endif

#ifndef DISABLE_JIT
    invoke_jit_method(compiled, cell_captures);
#endif
}

// no alloc version of call_user_function
void VM::call_user_function_stack(uint32_t func_idx, size_t args_base, size_t argc, const CapturesList &cell_captures, const Value *receiver) {
    if (frames.size() >= MAX_CALL_DEPTH) {
        handle_call_stack_overflow();
        return;
    }

    FunctionMeta *func = &chunk->functions[func_idx];

#ifndef DISABLE_JIT
    auto compiled = resolve_jit_method(func_idx, cell_captures);
#endif

    size_t locals_needed = func->num_locals();
    const size_t param_count = func->param_count;
    const Value missing_arg = Value::none();

    // new frame's locals start right after the current stack top.
    // func_val is at args_base-1. Args were args_base ... args_base + argc - 1
    size_t slot_base = args_base - 1;
    Value closure_root = stack[slot_base];

    if (func->rest_param_index >= 0) {
        // Rest packing still needs the original arguments after the caller's stack is trimmed
        Value arg_buf[16];
        std::vector<Value> arg_vec;
        const Value *args_ptr;
        if (argc <= 16) {
            for (size_t i = 0; i < argc; i++) {
                arg_buf[i] = std::move(stack[args_base + i]);
            }
            args_ptr = arg_buf;
        } else {
            arg_vec.assign(std::make_move_iterator(stack.begin() + args_base), std::make_move_iterator(stack.begin() + args_base + argc));
            args_ptr = arg_vec.data();
        }
        stack.resize(slot_base);
        pack_rest_args(args_ptr, argc, func->rest_param_index, locals_needed);
    } else {
        // Shift arguments over the function slot in place. The destination
        // precedes the source, so the one-slot overlap is safe going forward.
        const size_t arg_fill = std::min(argc, locals_needed);
        for (size_t i = 0; i < arg_fill; i++) {
            stack[slot_base + i] = std::move(stack[args_base + i]);
        }
        stack.resize(slot_base + locals_needed);
        // resize() initializes newly grown slots. Only the old top slot after
        // the shifted arguments can still contain a stale argument value.
        if (arg_fill < locals_needed) {
            stack[slot_base + arg_fill] = arg_fill < param_count ? missing_arg : Value::none();
            for (size_t i = arg_fill + 1; i < std::min(param_count, locals_needed); i++) {
                stack[slot_base + i] = missing_arg;
            }
        }
    }

    finish_call_frame(
        func,
        func_idx,
        slot_base,
        closure_root,
        cell_captures,
        receiver
#ifndef DISABLE_JIT
        ,
        compiled
#endif
    );
}

// Span variant of call_user_function for runtime re-entry, this avoids creating a Vector<Value>.
void VM::call_user_function_span(uint32_t func_idx, const Value *args, size_t argc, const CapturesList &cell_captures, const Value *receiver) {
    if (frames.size() >= MAX_CALL_DEPTH) {
        handle_call_stack_overflow();
        return;
    }

    FunctionMeta *func = &chunk->functions[func_idx];

#ifndef DISABLE_JIT
    auto compiled = resolve_jit_method(func_idx, cell_captures);
#endif

    size_t slot_base = stack.size();
    size_t locals_needed = func->num_locals();
    const size_t param_count = func->param_count;
    const Value missing_arg = Value::none();

    if (NARI_UNLIKELY(func->rest_param_index >= 0)) {
        NariVec<Value> argv(args, args + argc);
        pack_rest_args(argv.data(), argv.size(), func->rest_param_index, locals_needed);
    } else {
        size_t need = slot_base + locals_needed;
        Value arg_buf[8];
        NariVec<Value> arg_vec;
        if (NARI_UNLIKELY(need > stack.capacity())) {
            // growing would invalidate a span that points into the stack
            if (argc <= 8) {
                for (size_t i = 0; i < argc; i++) {
                    arg_buf[i] = args[i];
                }
                args = arg_buf;
            } else {
                arg_vec.assign(args, args + argc);
                args = arg_vec.data();
            }
            stack.reserve(std::max(need, stack.capacity() * 2));
        }
        // assign through storage_end exactly like push_back, minus the per-push check
        Value *dst = stack.storage_end;
        size_t arg_fill = argc < locals_needed ? argc : locals_needed;
        for (size_t i = 0; i < arg_fill; i++) {
            dst[i] = args[i];
        }
        for (size_t i = arg_fill; i < locals_needed; i++) {
            dst[i] = i < param_count ? missing_arg : Value::none();
        }
        stack.storage_end = dst + locals_needed;
    }

    finish_call_frame(
        func,
        func_idx,
        slot_base,
        Value::none(),
        cell_captures,
        receiver
#ifndef DISABLE_JIT
        ,
        compiled
#endif
    );
}

} // namespace bytecode
} // namespace nari
