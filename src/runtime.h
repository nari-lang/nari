#pragma once

#include "core_types.h"
#ifdef NARI_AOT_NO_INTERPRETER
#include "aot/aot_runtime_hooks.h"
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "gc.h"
#include "io.h"
#ifdef NARI_AOT_NO_INTERPRETER
#include "aot/aot_abi.h"
extern "C" {
IOThreadPool *nari_aot_io_create(size_t num_threads);
void nari_aot_io_destroy(IOThreadPool *p);
void nari_aot_io_shutdown(IOThreadPool *p);
void nari_aot_io_submit(IOThreadPool *p, const IOOperationPtr *op);
bool nari_aot_io_has_completed(IOThreadPool *p);
void nari_aot_io_pop_completed(IOThreadPool *p, IOOperationPtr *out);
bool nari_aot_io_is_stopped(IOThreadPool *p);
}
#endif
#ifdef __linux__
#include <malloc.h>
#endif

#include "nari_platform.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef NARI_AOT_NO_INTERPRETER
// Lightweight function-pointer + context wrapper replacing std::function in
// pure-native AOT builds (avoids libc++ std::function template code/allocs).
template <typename Sig>
struct AotFn;
template <typename R, typename... A>
struct AotFn<R(A...)> {
    R (*fn)(void *, A...) = nullptr;
    void *ctx = nullptr;
    explicit operator bool() const noexcept {
        return fn != nullptr;
    }
    R operator()(A... args) const {
        return fn(ctx, static_cast<A>(args)...);
    }
};
#endif

// Only the nari names this header uses unqualified. Do not add a blanket
// using-directive here: it leaks into every translation unit including this
// header. Prefer explicit qualification at use sites instead.
using nari::CallExpr;
using nari::Function;

// forward declaration for friend class
namespace nari {
namespace bytecode {
class VM;
#ifdef NARI_AOT_NO_INTERPRETER
void aot_collect_vm_roots(void *ctx, NariVec<const Value *> &roots);
Value aot_call_function_value(void *ctx, const Value &func_val, const std::vector<Value> &args, const Value *receiver);
Value aot_call_function_value_span(void *ctx, const Value &func_val, const Value *args, size_t argc, const Value *receiver);
Value aot_get_global(void *ctx, const std::string &name);
#endif
} // namespace bytecode
} // namespace nari

namespace Runtime {

enum class TraceLevel {
    None = 0,  // no tracing
    Error = 1, // only fatal/runtime errors
    Info = 2,  // important runtime events
    Debug = 3  // verbose tracing (enter/exit/stmt traces)
};

// global flag for graceful shutdown
inline std::atomic<bool> g_shutdown_requested = false;
inline void reset_shutdown_flag() {
    g_shutdown_requested.store(false);
}
// global flag to signal runtime error occurred and execution should halt
inline std::atomic<bool> g_runtime_error_occurred{false};
// reset the runtime error flag (useful for running multiple scripts or REPL scenarios)
inline void reset_runtime_error_flag() {
    g_runtime_error_occurred.store(false);
}

bool runtime_trace_enabled();
void set_runtime_trace_level(TraceLevel level);
void runtime_log(TraceLevel level, const std::string &msg);

} // namespace Runtime

#include "builtins/builtin_lists.h"

class ScriptRuntime {
    friend class nari::bytecode::VM;

  public:
    // external GC roots provider (set by bytecode VM to include its state)
#ifdef NARI_AOT_NO_INTERPRETER
    void *aot_vm_ctx = nullptr;
    void set_aot_hooks(const AotRuntimeHooks *hooks) {
        aot_hooks = hooks;
    }
#else
    std::function<void(NariVec<const Value *> &)> external_gc_roots_provider;
#endif

    // temporary GC roots for C++ locals in builtins that hold heap Values across a nested callback
    NariVec<const Value *> gc_extra_value_roots;
    NariVec<const std::vector<Value> *> gc_extra_vec_roots;
    struct GcTempRoot {
        ScriptRuntime &rt;
        size_t vbase, cbase;
        explicit GcTempRoot(ScriptRuntime &r) : rt(r), vbase(r.gc_extra_value_roots.size()), cbase(r.gc_extra_vec_roots.size()) {
        }
        void add(const Value *v) {
            rt.gc_extra_value_roots.push_back(v);
        }
        void add_vec(const std::vector<Value> *c) {
            rt.gc_extra_vec_roots.push_back(c);
        }
        ~GcTempRoot() {
            if (rt.gc_extra_value_roots.size() > vbase) {
                rt.gc_extra_value_roots.erase(rt.gc_extra_value_roots.begin() + vbase, rt.gc_extra_value_roots.end());
            }
            if (NARI_UNLIKELY(rt.gc_extra_vec_roots.size() > cbase)) {
                rt.gc_extra_vec_roots.erase(rt.gc_extra_vec_roots.begin() + cbase, rt.gc_extra_vec_roots.end());
            }
        }
        GcTempRoot(const GcTempRoot &) = delete;
        GcTempRoot &operator=(const GcTempRoot &) = delete;
    };

    // Async callback roots: a pending I/O op captures Values (callbacks) in a
    // lambda that lives in the io_pool's queues, out of reach of the normal root scan.
#ifdef NARI_AOT_NO_INTERPRETER
    NariVec<std::pair<const void *, NariVec<Value>>> gc_async_roots;
    void async_root_set(const void *key, NariVec<Value> vals) {
        for (auto &entry : gc_async_roots) {
            if (entry.first == key) {
                entry.second = std::move(vals);
                return;
            }
        }
        gc_async_roots.emplace_back(key, std::move(vals));
    }
    void async_root_clear(const void *key) {
        for (size_t i = 0; i < gc_async_roots.size(); ++i) {
            if (gc_async_roots[i].first == key) {
                gc_async_roots[i] = std::move(gc_async_roots.back());
                gc_async_roots.pop_back();
                return;
            }
        }
    }
#else
    std::unordered_map<const void *, std::vector<Value>> gc_async_roots;
    void async_root_set(const void *key, std::vector<Value> vals) {
        gc_async_roots[key] = std::move(vals);
    }
    void async_root_clear(const void *key) {
        gc_async_roots.erase(key);
    }
#endif

    void submit_handle_io(const IOOperationPtr &op, HandlePtr handle) {
        if (io_pool) {
            // HandlePtr is a GC-managed raw pointer. Capturing it in a C++
            // callback does not keep the handle or its result alive.
            async_root_set(op.get(), {Value::make_handle(handle)});
            io_pool->submit(op);
        }
    }

    enum TypeofIdx : size_t {
        TY_NULL = 0,
        TY_INT,
        TY_FLOAT,
        TY_STRING,
        TY_BOOL,
        TY_ARRAY,
        TY_OBJECT,
        TY_FUNCTION,
        TY_REGEX,
        TY_HANDLE,
        TY_BYTES,
        TY_COUNT
    };
    std::array<Value, TY_COUNT> typeof_values;

#ifdef NARI_AOT_NO_INTERPRETER
    void ensure_typeof_values() const {
        if (!typeof_values[TY_NULL].is_none()) {
            return;
        }
        static constexpr const char *type_names[] = {"null", "int", "float", "string", "bool", "array", "object", "function", "regex", "handle", "bytes"};
        auto *self = const_cast<ScriptRuntime *>(this);
        for (size_t i = 0; i < typeof_values.size(); ++i) {
            self->typeof_values[i] = Value::make_const_string(type_names[i]);
        }
    }
#endif

    Value typeof_value(const Value &v) const {
#ifdef NARI_AOT_NO_INTERPRETER
        ensure_typeof_values();
#endif
        const uint16_t tag = v.tag_word();
        if (tag == Value::TAG_NONE) {
            return typeof_values[TY_NULL];
        }
        if (tag == Value::TAG_INT) {
            return typeof_values[TY_INT];
        }
        if (tag == Value::TAG_BOOL) {
            return typeof_values[TY_BOOL];
        }
        // is_float() is defined as exactly "not HEAP/INT/BOOL/NONE".
        if (tag != Value::TAG_HEAP) {
            return typeof_values[TY_FLOAT];
        }
        switch (v.heap_ptr()->type_tag) {
            case ValueTag::String:
                return typeof_values[TY_STRING];
            case ValueTag::Array:
                return typeof_values[TY_ARRAY];
            case ValueTag::Object:
                return typeof_values[TY_OBJECT];
            case ValueTag::Function:
                return typeof_values[TY_FUNCTION];
            case ValueTag::Regex:
                return typeof_values[TY_REGEX];
            case ValueTag::Handle:
                return typeof_values[TY_HANDLE];
            case ValueTag::Bytes:
                return typeof_values[TY_BYTES];
            case ValueTag::ClassInstance:
                return Value::make_string(v.get_class_instance()->class_name);
            default:
                return typeof_values[TY_NULL];
        }
    }
    // callback for dispatching function calls to the bytecode VM (for FFI callbacks)
#ifdef NARI_AOT_NO_INTERPRETER
    // compile+run parsed source in the active execution tier (backs eval())
    AotFn<Value(const FuncList &, const std::string &)> external_eval_source;
#else
    std::function<Value(const Value &, const std::vector<Value> &, const Value *)> external_call_function_value;
    std::function<Value(const Value &, const Value *, size_t, const Value *)> external_call_function_value_span;
    Value (*fast_call_function_value_span)(void *, const Value &, const Value *, size_t, const Value *) = nullptr;
    void *fast_call_vm_ctx = nullptr;
    // resolve a global by name from the active execution tier
    std::function<Value(const std::string &)> external_global_lookup;
    // compile+run parsed source in the active execution tier (backs eval())
    std::function<Value(const FuncList &, const std::string &)> external_eval_source;
#endif
#ifdef NARI_AOT_NO_INTERPRETER
    // Optional class-field GC root source, wired only when the AOT module has classes.
    const void *(*aot_static_fields)() = nullptr;
#endif
#ifdef NARI_AOT_NO_INTERPRETER
    AotFn<void()> external_before_exit;
#else
    std::function<void()> external_before_exit;
    // optional stdout sink used by the DAP server
    std::function<void(const std::string &)> stdout_writer;
#endif
    // optional statement hook used by the bytecode debugger

    // Panic from a builtin.
    // throwing is an *uncatchable* panic, since we have no try/catch by design.
    // This should *only* be used for situations where it's literally impossible to recover.
    // Otherwise you should be using Result/Option return values.
    bool has_pending_throw() const {
        return pending_throw_flag;
    }
    Value take_pending_throw() {
        Value v = pending_throw_value;
        pending_throw_flag = false;
        pending_throw_value = Value::none();
        return v;
    }
    void request_pending_throw(Value v) {
        pending_throw_value = std::move(v);
        pending_throw_flag = true;
    }

    ScriptRuntime(int argc = 0, char **argv = nullptr) : process_argc(argc) {
#ifndef NARI_AOT_NO_INTERPRETER
        static constexpr const char *type_names[] = {"null", "int", "float", "string", "bool", "array", "object", "function", "regex", "handle", "bytes"};
        static_assert(sizeof(type_names) / sizeof(type_names[0]) == TY_COUNT, "type_names must match TypeofIdx");
        for (size_t i = 0; i < typeof_values.size(); ++i) {
            typeof_values[i] = Value::make_const_string(type_names[i]);
        }
#else
        process_argv_raw = argv;
#endif
#ifndef NARI_AOT_NO_INTERPRETER
        if (argv) {
            for (int i = 0; i < argc; ++i) {
                process_argv.push_back(argv[i]);
            }
        }
#endif
#ifndef NO_THREADS
#ifdef NARI_AOT_NO_INTERPRETER
        io_pool.init(4);
#else
        io_pool = std::make_unique<IOThreadPool>(4);
#endif
#endif
    }

    ~ScriptRuntime() {
        // Workers stop before any sockets or callback roots are released.
        if (io_pool) {
            io_pool->shutdown();
        }
#ifndef DISABLE_HTTP
        sockets.clear();
#endif
        // Discard callbacks and unclaimed results while the runtime still lives.
        io_pool.reset();
    }

    // call a function Value (for FFI callbacks)
    Value call_function_value(const Value &func_val, const std::vector<Value> &args, const Value *receiver = nullptr) {
        if (!func_val.is_function()) {
            return Value::none();
        }
#ifdef NARI_AOT_NO_INTERPRETER
        return aot_vm_ctx ? nari::bytecode::aot_call_function_value(aot_vm_ctx, func_val, args, receiver) : Value::none();
#else
        if (external_call_function_value) {
            return external_call_function_value(func_val, args, receiver);
        }
        return Value::none();
#endif
    }

    // same resolution order, but this case passes the args straight through without making a vector<Value>.
    Value call_function_value(const Value &func_val, const Value *args, size_t argc, const Value *receiver = nullptr) {
        if (!func_val.is_function()) {
            return Value::none();
        }
#ifdef NARI_AOT_NO_INTERPRETER
        return aot_vm_ctx ? nari::bytecode::aot_call_function_value_span(aot_vm_ctx, func_val, args, argc, receiver) : Value::none();
#else
        if (NARI_LIKELY(fast_call_function_value_span != nullptr)) {
            return fast_call_function_value_span(fast_call_vm_ctx, func_val, args, argc, receiver);
        }
        if (external_call_function_value_span) {
            return external_call_function_value_span(func_val, args, argc, receiver);
        }
        if (external_call_function_value) {
            return external_call_function_value(func_val, std::vector<Value>(args, args + argc), receiver);
        }
        return Value::none();
#endif
    }

    // resolve a global by name from whichever execution tier is active
    Value resolve_global(const std::string &name) {
#ifdef NARI_AOT_NO_INTERPRETER
        return aot_vm_ctx ? nari::bytecode::aot_get_global(aot_vm_ctx, name) : Value::none();
#else
        if (external_global_lookup) {
            return external_global_lookup(name);
        }
        return Value::none();
#endif
    }

    uint16_t ok_variant_desc() const noexcept {
        return ok_variant_desc_;
    }
    bool json_stringify_compact_direct(const Value &val, Value &out_str);
    bool json_parse_direct(const Value &src_val, Value &out_val);
    Value make_ok(const Value &value) {
        if (NARI_UNLIKELY(ok_variant_desc_ == 0)) {
            Value ctor = resolve_global("Ok");
            if (ctor.is_function() && ctor.get_function().variant_id != 0) {
                ok_variant_desc_ = ctor.get_function().variant_id;
            } else {
                return construct_variant("Ok", "Result", {value}, true);
            }
        }
        return make_variant_value(ok_variant_desc_, &value, 1);
    }
    Value make_err(const Value &error) {
        if (NARI_UNLIKELY(err_variant_desc_ == 0)) {
            Value ctor = resolve_global("Err");
            if (ctor.is_function() && ctor.get_function().variant_id != 0) {
                err_variant_desc_ = ctor.get_function().variant_id;
            } else {
                return construct_variant("Err", "Result", {error}, true);
            }
        }
        return make_variant_value(err_variant_desc_, &error, 1);
    }
    Value make_enum_variant(const std::string &enum_name, const std::string &variant_name, std::vector<Value> args = {}) {
        uint8_t kind = args.empty() ? 0 : (args.size() > 1 ? 2 : 1);
        uint16_t desc = find_or_create_variant_descriptor(enum_name, variant_name, kind, {});
        return make_variant_value(desc, args.empty() ? nullptr : args.data(), args.size());
    }
    Value make_error_result(const char *kind, const std::string &message) {
        Value error = make_enum_variant("Error", kind ? kind : "OtherError", {Value::make_string(message)});
        return make_err(error);
    }
    // Enum variant descriptors, built from Parser enum decls at VM start.
    // Ids are 1-based indices into this table, 0 means "not a variant".
    struct VariantDescriptor {
        std::string enum_name;
        std::string variant_name;
        uint8_t payload_kind = 0; // 0 none, 1 single, 2 tuple, 3 struct
        NariVec<std::string> struct_fields;
        NariVec<std::pair<std::string, Value>> methods;
        mutable const ObjectShape *cached_shape = nullptr;
        mutable NariVec<Value> cached_method_vals;
        Value variant_value;
        Value enum_value;
    };

    uint16_t find_or_create_variant_descriptor(
        const std::string &enum_name, const std::string &variant_name, uint8_t payload_kind, const NariVec<std::string> &struct_fields
    );
    const VariantDescriptor *variant_descriptor(uint16_t id) const {
        return (id >= 1 && id <= variant_descriptors_.size()) ? &variant_descriptors_[id - 1] : nullptr;
    }
    void build_variant_descriptors();
    Value make_variant_value(uint16_t desc_id, const Value *args, size_t argc);

    static bool is_variant_object(const Value &v) {
        return v.is_object() && v.get_obj_ptr() && v.get_obj_ptr()->extras && v.get_obj_ptr()->extras->variant_desc != 0;
    }
    static uint16_t variant_desc_of(const Value &v) {
        return is_variant_object(v) ? v.get_obj_ptr()->extras->variant_desc : 0;
    }
    // Payload of a variant value (extras slot shared with lazy_payload).
    static Value variant_payload_of(const Value &v) {
        return is_variant_object(v) ? v.get_obj_ptr()->extras->lazy_payload : Value::none();
    }

  private:
    NariVec<VariantDescriptor> variant_descriptors_;
    uint16_t ok_variant_desc_ = 0;
    uint16_t err_variant_desc_ = 0;

    Value construct_variant(const char *variant, const char *enum_name, std::vector<Value> args, bool has_data) {
        Value ctor = resolve_global(variant);
        if (ctor.is_function()) {
            return call_function_value(ctor, args);
        }
        uint8_t kind = has_data ? (args.size() > 1 ? 2 : 1) : 0;
        uint16_t desc = find_or_create_variant_descriptor(enum_name, variant, kind, {});
        return make_variant_value(desc, args.data(), args.size());
    }

  public:
    Value delegate_get(const Value &del, const Value &key);
    void delegate_set(const Value &del, const Value &key, const Value &val);
    bool delegate_has(const Value &del, const Value &key);
    Value delegate_call(const Value &del, const std::vector<Value> &args);
    Value delegate_call(const Value &del, const Value *args, size_t argc);
    Value delegate_call_method(const Value &del, const std::string &method, std::vector<Value> args);

    // Fixed-arity trap invocation
    //  (get/has: {target,key}; set: {target,key,val}; call: {target,argsArr})
    // default (no-trap) behavior against the wrapped target, also used directly by the trap dispatchers.
    Value delegate_default_get(const Value &target, const Value &key);
    void delegate_default_set(Value &target, const Value &key, const Value &val);
    bool delegate_default_has(const Value &target, const Value &key);

    void collect_garbage();
    NariVec<const Value *> collect_gc_roots() const;

    // Extension builtin registration. Call register_extension(name, fn)
    // BEFORE constructing the VM, the name becomes a regular Nari builtin.
    using ExtBuiltinFn = Value (*)(const Value *, size_t);
    static void register_extension(const std::string &name, ExtBuiltinFn fn) {
#ifdef NARI_AOT_NO_INTERPRETER
        auto &tbl = get_extension_table();
        for (auto &entry : tbl) {
            if (entry.first == name) {
                entry.second = fn;
                return;
            }
        }
        tbl.emplace_back(name, fn);
#else
        get_extension_table()[name] = fn;
#endif
    }

    // Pointer to a builtin function. Public so the VM can cache resolved builtins per call site.
    // In interpreter-free AOT builds, plain C thunks allow --gc-sections to strip unused builtins.
    friend struct NariAotBuiltinAccess;
#ifdef NARI_AOT_NO_INTERPRETER
    using BuiltinFn = NariAotBuiltinThunk;
#else
    using BuiltinFn = Value (ScriptRuntime::*)(Value *, size_t, const CallExpr *);
#endif

#ifdef NARI_AOT_NO_INTERPRETER
    static BuiltinFn find_named_builtin(const NariAotNamedBuiltin *tbl, uint64_t count, const char *name) {
        for (uint64_t i = 0; i < count; ++i) {
            if (std::strcmp(tbl[i].name, name) == 0) {
                return tbl[i].fn;
            }
        }
        return nullptr;
    }
    static BuiltinFn find_internal_builtin_named(const char *name) {
        for (uint64_t i = 0; i < nari_aot_internal_builtin_count; ++i) {
            if (std::strcmp(nari_aot_internal_builtins[i].name, name) == 0) {
                return nari_aot_internal_builtins[i].fn;
            }
        }
        return nullptr;
    }
#endif
    // Resolve a builtin name to its member-function pointer
    BuiltinFn lookup_builtin_member(const std::string &name) const {
#ifdef NARI_AOT_NO_INTERPRETER
        BuiltinFn fn = find_named_builtin(nari_aot_global_builtins, nari_aot_global_builtin_count, name.c_str());
        if (fn) {
            return fn;
        }
        fn = find_named_builtin(nari_aot_method_builtins, nari_aot_method_builtin_count, name.c_str());
        if (fn) {
            return fn;
        }
        return find_internal_builtin_named(name.c_str());
#else
        const auto &gt = get_global_builtin_table();
        auto it = gt.find(name);
        if (it != gt.end()) {
            return it->second;
        }
        const auto &mt = get_method_builtin_table();
        auto it2 = mt.find(name);
        if (it2 != mt.end()) {
            return it2->second;
        }
        const auto &it_tbl = get_internal_builtin_table();
        auto it3 = it_tbl.find(name);
        if (it3 != it_tbl.end()) {
            return it3->second;
        }
        return nullptr;
#endif
    }

    // Public + method tables only, no internal.
    BuiltinFn lookup_method_builtin(const std::string &name) const {
#ifdef NARI_AOT_NO_INTERPRETER
        BuiltinFn fn = find_named_builtin(nari_aot_global_builtins, nari_aot_global_builtin_count, name.c_str());
        if (fn) {
            return fn;
        }
        return find_named_builtin(nari_aot_method_builtins, nari_aot_method_builtin_count, name.c_str());
#else
        const auto &gt = get_global_builtin_table();
        auto it = gt.find(name);
        if (it != gt.end()) {
            return it->second;
        }
        const auto &mt = get_method_builtin_table();
        auto it2 = mt.find(name);
        return (it2 != mt.end()) ? it2->second : nullptr;
#endif
    }

    // invoke a previously-resolved builtin member pointer directly.
    Value call_builtin_member(BuiltinFn fn, Value *argv, size_t argc, const CallExpr *callExpr) {
#ifdef NARI_AOT_NO_INTERPRETER
        return Value::from_raw(fn(this, argv, argc, callExpr));
#else
        return (this->*fn)(argv, argc, callExpr);
#endif
    }

    static NariVec<BuiltinFn> &jit_builtin_table() {
        static NariVec<BuiltinFn> table(1); // slot 0 reserved as the "none" sentinel
        return table;
    }
    static uint16_t intern_jit_builtin(BuiltinFn fn) {
        auto &t = jit_builtin_table();
        t.push_back(fn);
        return static_cast<uint16_t>((t.size() - 1));
    }

    // lookup a module scoped internal builtin
    static uint16_t lookup_internal_builtin_id(nari::ModuleOrigin origin, const std::string &name) {
        if (origin == nari::ModuleOrigin::None) {
            return 0;
        }
        const auto &mod = get_internal_module_table(origin);
        auto it = mod.find(name);
        if (it != mod.end()) {
            return it->second;
        }
        const auto &common = get_internal_module_table(nari::ModuleOrigin::Common);
        auto it2 = common.find(name);
        return it2 != common.end() ? it2->second : 0;
    }

    static BuiltinFn internal_builtin_fn(uint16_t id) {
#ifdef NARI_AOT_NO_INTERPRETER
        for (uint64_t i = 0; i < nari_aot_internal_builtin_count; ++i) {
            if (nari_aot_internal_builtins[i].id == id) {
                return nari_aot_internal_builtins[i].fn;
            }
        }
        return nullptr;
#else
        const auto &by_id = get_internal_builtin_by_id();
        return (id < by_id.size()) ? by_id[id] : nullptr;
#endif
    }

    static const char *internal_builtin_name(uint16_t id) {
#ifdef NARI_AOT_NO_INTERPRETER
        for (uint64_t i = 0; i < nari_aot_internal_builtin_count; ++i) {
            if (nari_aot_internal_builtins[i].id == id) {
                return nari_aot_internal_builtins[i].name;
            }
        }
        return nullptr;
#else
        return (id < static_cast<uint16_t>(InternalBuiltin::Count)) ? get_internal_builtin_names()[id] : nullptr;
#endif
    }

    // jit_builtin_table slot for an internal builtin, interned once
    static uint16_t internal_jit_builtin_id(uint16_t id) {
#ifdef NARI_AOT_NO_INTERPRETER
        (void)id;
        return 0;
#else
        static const std::vector<uint16_t> jit_ids = [] {
            std::vector<uint16_t> ids(static_cast<size_t>(InternalBuiltin::Count), 0);
            const auto &by_id = get_internal_builtin_by_id();
            for (size_t i = 1; i < ids.size() && i < by_id.size(); i++) {
                if (by_id[i]) {
                    ids[i] = intern_jit_builtin(by_id[i]);
                }
            }
            return ids;
        }();
        return (id < jit_ids.size()) ? jit_ids[id] : 0;
#endif
    }

    // A callable builtin value for `id`.
    static Value make_internal_function(uint16_t id) {
#ifdef NARI_AOT_NO_INTERPRETER
        for (uint64_t i = 0; i < nari_aot_internal_builtin_count; ++i) {
            if (nari_aot_internal_builtins[i].id == id) {
                Value v = Value::make_function(nari_aot_internal_builtins[i].name);
                v.get_function().jit_builtin_id = intern_jit_builtin(nari_aot_internal_builtins[i].fn);
                return v;
            }
        }
        return Value::none();
#else
        if (!internal_builtin_fn(id)) {
            return Value::none();
        }
        Value v = Value::make_function(internal_builtin_name(id));
        v.get_function().jit_builtin_id = internal_jit_builtin_id(id);
        return v;
#endif
    }

  private:
#define BUILTIN_NARI_ENTRY(bname, method) {bname, &ScriptRuntime::method},

#ifdef NARI_AOT_NO_INTERPRETER
    using ExtBuiltinFnList = NariVec<std::pair<std::string, ExtBuiltinFn>>;
    static ExtBuiltinFnList &get_extension_table() {
        static ExtBuiltinFnList table;
        return table;
    }
    static ExtBuiltinFn find_extension_builtin(const std::string &name) {
        for (const auto &entry : get_extension_table()) {
            if (entry.first == name) {
                return entry.second;
            }
        }
        return nullptr;
    }
#else
    // builtin dispatch via hash lookup instead of linear string comparison
    // builtins take a raw pointer + count
    using BuiltinFnList = std::unordered_map<std::string, BuiltinFn>;
    using ExtBuiltinFnList = std::unordered_map<std::string, ExtBuiltinFn>;

    static ExtBuiltinFnList &get_extension_table() {
        static ExtBuiltinFnList table;
        return table;
    }

    static const BuiltinFnList &get_global_builtin_table() {
        static const BuiltinFnList table = {BUILTIN_FUNCTIONS(BUILTIN_NARI_ENTRY)};
        return table;
    }

    static const BuiltinFnList &get_method_builtin_table() {
        static const BuiltinFnList table = {METHOD_ONLY_BUILTINS(BUILTIN_NARI_ENTRY)};
        return table;
    }

    static const BuiltinFnList &get_internal_builtin_table() {
        static const BuiltinFnList table = {INTERNAL_BUILTIN_ALL_LISTS(BUILTIN_NARI_ENTRY)};
        return table;
    }

    // id -> member pointer, in InternalBuiltin enum order.
    static const std::vector<BuiltinFn> &get_internal_builtin_by_id() {
        static const std::vector<BuiltinFn> table = {
            nullptr,
#define INTERNAL_BUILTIN_FN_ENTRY(bname, method) &ScriptRuntime::method,
            INTERNAL_BUILTIN_ALL_LISTS(INTERNAL_BUILTIN_FN_ENTRY)
#undef INTERNAL_BUILTIN_FN_ENTRY
        };
        return table;
    }
#endif

#ifndef NARI_AOT_NO_INTERPRETER
    static const char *const *get_internal_builtin_names() {
        static const char *const table[] = {
            nullptr,
#define INTERNAL_BUILTIN_NAME_ENTRY(bname, method) bname,
            INTERNAL_BUILTIN_ALL_LISTS(INTERNAL_BUILTIN_NAME_ENTRY)
#undef INTERNAL_BUILTIN_NAME_ENTRY
        };
        return table;
    }
#endif

    using InternalBuiltinNameMap = std::unordered_map<std::string, uint16_t>;

    // script-visible dunder name -> InternalBuiltin id, per owning module.
    // Common holds the shared group every trusted origin may use.
    static const InternalBuiltinNameMap &get_internal_module_table(nari::ModuleOrigin origin) {
        static const InternalBuiltinNameMap empty;
#define INTERNAL_BUILTIN_ID_ENTRY(bname, method) {bname, static_cast<uint16_t>(InternalBuiltin::method)},
#define STATIC_INTERNAL_TABLE(varname, list_macro) static const InternalBuiltinNameMap varname = {list_macro(INTERNAL_BUILTIN_ID_ENTRY)}
        switch (origin) {
            case nari::ModuleOrigin::Common: {
                STATIC_INTERNAL_TABLE(common, INTERNAL_BUILTIN_COMMON_LIST);
                return common;
            }
            case nari::ModuleOrigin::Prelude: {
                STATIC_INTERNAL_TABLE(prelude, INTERNAL_BUILTIN_PRELUDE_LIST);
                return prelude;
            }
            case nari::ModuleOrigin::Fs: {
                STATIC_INTERNAL_TABLE(fs, INTERNAL_BUILTIN_FS_LIST);
                return fs;
            }
            case nari::ModuleOrigin::Net: {
                STATIC_INTERNAL_TABLE(net, INTERNAL_BUILTIN_NET_LIST);
                return net;
            }
            case nari::ModuleOrigin::Http: {
                STATIC_INTERNAL_TABLE(http, INTERNAL_BUILTIN_HTTP_LIST);
                return http;
            }
            case nari::ModuleOrigin::Process: {
                STATIC_INTERNAL_TABLE(process, INTERNAL_BUILTIN_PROCESS_LIST);
                return process;
            }
            case nari::ModuleOrigin::Date: {
                STATIC_INTERNAL_TABLE(date, INTERNAL_BUILTIN_DATE_LIST);
                return date;
            }
            case nari::ModuleOrigin::Hash: {
                STATIC_INTERNAL_TABLE(hash, INTERNAL_BUILTIN_HASH_LIST);
                return hash;
            }
            case nari::ModuleOrigin::Encoding: {
                STATIC_INTERNAL_TABLE(encoding, INTERNAL_BUILTIN_ENCODING_LIST);
                return encoding;
            }
            case nari::ModuleOrigin::Url: {
                STATIC_INTERNAL_TABLE(url, INTERNAL_BUILTIN_URL_LIST);
                return url;
            }
            case nari::ModuleOrigin::Archive: {
                STATIC_INTERNAL_TABLE(archive, INTERNAL_BUILTIN_ARCHIVE_LIST);
                return archive;
            }
            case nari::ModuleOrigin::Serialization: {
                STATIC_INTERNAL_TABLE(serialization, INTERNAL_BUILTIN_SERIALIZATION_LIST);
                return serialization;
            }
            case nari::ModuleOrigin::Regex: {
                STATIC_INTERNAL_TABLE(regex, INTERNAL_BUILTIN_REGEX_LIST);
                return regex;
            }
            case nari::ModuleOrigin::Platform: {
                // Platform bindings live in Common; the fallback finds them.
                return empty;
            }
#ifndef DISABLE_FFI
            case nari::ModuleOrigin::Ffi: {
                STATIC_INTERNAL_TABLE(ffi, INTERNAL_BUILTIN_FFI_LIST);
                return ffi;
            }
#else
            case nari::ModuleOrigin::Ffi: {
                return empty;
            }
#endif
            case nari::ModuleOrigin::None:
                break;
        }
        return empty;
#undef STATIC_INTERNAL_TABLE
#undef INTERNAL_BUILTIN_ID_ENTRY
    }

    bool is_builtin_name(const std::string &name) const {
#ifdef NARI_AOT_NO_INTERPRETER
        if (lookup_builtin_member(name)) {
            return true;
        }
        return find_extension_builtin(name) != nullptr;
#else
        return get_global_builtin_table().count(name) || get_method_builtin_table().count(name) || get_internal_builtin_table().count(name) ||
               get_extension_table().count(name);
#endif
    }

    // call_builtin: raw pointer + count, zero heap allocation.
    Value call_builtin(const std::string &name, Value *argv, size_t argc, const CallExpr *callExpr) {
#ifdef NARI_AOT_NO_INTERPRETER
        if (BuiltinFn fn = lookup_builtin_member(name)) {
            return call_builtin_member(fn, argv, argc, callExpr);
        }
        if (ExtBuiltinFn ext = find_extension_builtin(name)) {
            return ext(argv, argc);
        }
        return Value::none();
#else
        auto &globals_tbl = get_global_builtin_table();
        auto it = globals_tbl.find(name);
        if (it != globals_tbl.end()) {
            return call_builtin_member(it->second, argv, argc, callExpr);
        }

        auto &methods_tbl = get_method_builtin_table();
        auto it2 = methods_tbl.find(name);
        if (it2 != methods_tbl.end()) {
            return call_builtin_member(it2->second, argv, argc, callExpr);
        }

        // Host-side dispatch only
        auto &internal_tbl = get_internal_builtin_table();
        auto it4 = internal_tbl.find(name);
        if (it4 != internal_tbl.end()) {
            return call_builtin_member(it4->second, argv, argc, callExpr);
        }

        // Fall through to extension builtins (platform/hardware modules).
        auto &ext_tbl = get_extension_table();
        auto it3 = ext_tbl.find(name);
        if (it3 != ext_tbl.end()) {
            return it3->second(argv, argc);
        }

        return Value::none();
#endif
    }

    // NOTE: there is intentionally no const-vector overload. All callers pass
    // mutable storage (VM stack slots, stack arrays, local vectors).

    bool pending_throw_flag = false;
    Value pending_throw_value;
#ifdef NARI_AOT_NO_INTERPRETER
    struct AotIoPoolHandle {
        IOThreadPool *ptr = nullptr;
        void init(size_t n) {
            ptr = nari_aot_io_create(n);
        }
        void reset() {
            if (ptr) {
                nari_aot_io_destroy(ptr);
                ptr = nullptr;
            }
        }
        explicit operator bool() const noexcept {
            return ptr != nullptr;
        }
        AotIoPoolHandle *operator->() noexcept {
            return this;
        }
        void shutdown() {
            nari_aot_io_shutdown(ptr);
        }
        void submit(const IOOperationPtr &op) {
            nari_aot_io_submit(ptr, &op);
        }
        bool has_completed() {
            return nari_aot_io_has_completed(ptr);
        }
        IOOperationPtr pop_completed() {
            IOOperationPtr out;
            nari_aot_io_pop_completed(ptr, &out);
            return out;
        }
        bool is_stopped() {
            return nari_aot_io_is_stopped(ptr);
        }
    };
    AotIoPoolHandle io_pool;
#else
    std::unique_ptr<IOThreadPool> io_pool;
#endif
#ifdef NARI_AOT_NO_INTERPRETER
    NariVec<std::pair<int64_t, IntervalData>> active_intervals;
    IntervalData *find_interval(int64_t id) {
        for (auto &entry : active_intervals) {
            if (entry.first == id) {
                return &entry.second;
            }
        }
        return nullptr;
    }
    void set_interval(int64_t id, const IntervalData &interval) {
        if (IntervalData *existing = find_interval(id)) {
            *existing = interval;
            return;
        }
        active_intervals.emplace_back(id, interval);
    }
    void clear_interval(int64_t id) {
        for (size_t i = 0; i < active_intervals.size(); ++i) {
            if (active_intervals[i].first == id) {
                active_intervals[i] = std::move(active_intervals.back());
                active_intervals.pop_back();
                return;
            }
        }
    }
#else
    std::unordered_map<int64_t, IntervalData> active_intervals;
    IntervalData *find_interval(int64_t id) {
        auto it = active_intervals.find(id);
        return it == active_intervals.end() ? nullptr : &it->second;
    }
    void set_interval(int64_t id, const IntervalData &interval) {
        active_intervals[id] = interval;
    }
    void clear_interval(int64_t id) {
        active_intervals.erase(id);
    }
#endif
    int64_t next_interval_id = 1;
    // set_timeout ops in flight.
    // counted separately from completed I/O so the end-of-program timer loop waits for timers
    //  without also waiting on a blocking TcpAccept, which would never complete and would hang every server script.
    int64_t pending_timeouts = 0;

    int process_argc;
#ifdef NARI_AOT_NO_INTERPRETER
    char **process_argv_raw = nullptr;
#else
    std::vector<std::string> process_argv;
#endif

#ifndef DISABLE_HTTP
    // Script-visible fd values are stable IDs. Native handles stay at their full
    // platform width and never pass through Nari's 48-bit integer payload.
#ifdef NARI_AOT_NO_INTERPRETER
    NariVec<std::pair<int64_t, NariSocketPtr>> sockets;
#else
    std::unordered_map<int64_t, NariSocketPtr> sockets;
#endif
    int64_t next_socket_id = 1;
    size_t active_servers = 0;

    int64_t adopt_socket(nari_socket_t fd) {
        if (next_socket_id > Value::INT48_MAX) {
            std::fprintf(stderr, "Fatal error: socket handle limit exceeded\n");
            std::abort();
        }
        int64_t id = next_socket_id++;
        auto sock = std::make_shared<NariSocket>(fd);
#ifdef NARI_AOT_NO_INTERPRETER
        sockets.emplace_back(id, std::move(sock));
#else
        sockets.emplace(id, std::move(sock));
#endif
        return id;
    }

    NariSocketPtr find_socket(int64_t id) const {
#ifdef NARI_AOT_NO_INTERPRETER
        for (const auto &entry : sockets) {
            if (entry.first == id) {
                return entry.second;
            }
        }
        return nullptr;
#else
        auto it = sockets.find(id);
        return it == sockets.end() ? nullptr : it->second;
#endif
    }

    void close_socket(int64_t id) {
#ifdef NARI_AOT_NO_INTERPRETER
        for (size_t i = 0; i < sockets.size(); ++i) {
            if (sockets[i].first == id) {
                sockets[i].second->closed.store(true);
                sockets[i] = std::move(sockets.back());
                sockets.pop_back();
                return;
            }
        }
#else
        auto it = sockets.find(id);
        if (it == sockets.end()) {
            return;
        }
        it->second->closed.store(true);
        sockets.erase(it);
#endif
    }

    Value build_conn_object(nari_socket_t fd, const std::string &remote_ip, int remote_port);
    Value build_udp_socket_object(nari_socket_t fd, int port);
    void queue_server_accept(int64_t id, Value callback);
#endif

    // Is there timer work still owed to the script? Deliberately narrower than
    // see pending_timeouts above.
    bool has_pending_timers() const {
        return pending_timeouts > 0 || !active_intervals.empty();
    }

    bool has_pending_events() const {
#ifndef DISABLE_HTTP
        if (active_servers != 0) {
            return true;
        }
#endif
        return has_pending_timers();
    }

    // Runs every interval whose deadline has passed.
    void fire_due_intervals();

    void process_completed_io() {
        if (!io_pool) {
            return;
        }

        bool did_any = false;
        while (io_pool->has_completed()) {
            IOOperationPtr op = io_pool->pop_completed();
            if (!op) {
                continue;
            }
            // Keep the operation alive and detach its callback while it
            // re-enters the VM or pumps more completions.
            auto callback = std::move(op->callback);
            if (callback) {
                // run cb on main thread
                callback();
                did_any = true;
            }
            async_root_clear(op.get());
        }

        if (did_any) {
            // Run the cycle-collecting GC if the threshold has been reached
            collect_garbage();

#if defined(__GLIBC__)
            // ask the os to release freed memory back to the system immediately
            malloc_trim(0);
#endif
        }
    }

    Value builtin_eval(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_print(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_write_stdout(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_write_stderr(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_panic(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_setTimeout(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_setInterval(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_clearInterval(Value *argvals, size_t argc, const CallExpr *);

    Value builtin_math_floor(Value *, size_t, const CallExpr *);
    Value builtin_math_ceil(Value *, size_t, const CallExpr *);
    Value builtin_math_sqrt(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_math_rand(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_math_sin(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_math_cos(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_math_tan(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_math_log(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_math_exp(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_math_atan(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_math_atan2(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_fs_readFile(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_fs_readFileBytes(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_fs_writeFile(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_fs_appendFile(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_fs_fileExists(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_fs_isDirectory(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_fs_isSymlink(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_fs_rename(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_fs_mkdirAll(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_fs_deleteFile(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_fs_listDir(Value *argvals, size_t argc, const CallExpr *);

#ifndef DISABLE_HTTP
    Value builtin_net_createServer(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_net_conn_read(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_net_conn_write(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_net_conn_close(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_net_connect(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_net_listen(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_net_accept(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_net_server_close(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_udp_bind(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_udp_send(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_udp_recv(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_udp_close(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_http_fetch(Value *argvals, size_t argc, const CallExpr *);
#endif
    Value builtin_push(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_pop(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_length(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_slice(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_concat(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_sort(Value *, size_t, const CallExpr *);
    Value builtin_map(Value *, size_t, const CallExpr *);
    Value builtin_filter(Value *, size_t, const CallExpr *);
    Value builtin_reduce(Value *, size_t, const CallExpr *);
    Value builtin_find(Value *, size_t, const CallExpr *);
    Value builtin_find_index(Value *, size_t, const CallExpr *);
    Value builtin_reverse(Value *, size_t, const CallExpr *);
    Value builtin_includes(Value *, size_t, const CallExpr *);
    Value builtin_every(Value *, size_t, const CallExpr *);
    Value builtin_some(Value *, size_t, const CallExpr *);
    Value builtin_for_each(Value *, size_t, const CallExpr *);
    Value builtin_splice(Value *, size_t, const CallExpr *);
    Value builtin_fill(Value *, size_t, const CallExpr *);
    Value builtin_flat(Value *, size_t, const CallExpr *);
    Value builtin_flat_map(Value *, size_t, const CallExpr *);
    Value builtin_keys(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_values(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_has_key(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_entries(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_assign(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_freeze(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_is_frozen(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_yield(Value *, size_t, const CallExpr *);
    Value builtin_shutdown_requested(Value *, size_t, const CallExpr *);
    Value builtin_substr(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_index_of(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_last_index_of(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_split(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_replace(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_replace_all(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_trim(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_to_upper(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_to_lower(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_starts_with(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_ends_with(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_char_at(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_char_code_at(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_pad_start(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_pad_end(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_repeat(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_trim_start(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_trim_end(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_string_at(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_to_char_array(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_from_char_code(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_hex_encode(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_hex_decode(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_base64_encode(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_base64_decode(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_join(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_typeof(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_regex_test(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_regex_exec(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_regex_new(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_toNumber(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_toString(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_formatValue(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_toBool(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_isNumber(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_isString(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_isBool(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_isArray(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_isBytes(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_bytes(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_bytes_toArray(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_isObject(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_isFunction(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_delegate_new(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_isDelegate(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_delegateTarget(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_delegateHandler(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_module_import_namespace(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_module_import_named(Value *argvals, size_t argc, const CallExpr *);
#ifndef NARI_ESP_IDF
    Value builtin_readLine(Value *, size_t, const CallExpr *);
    Value builtin_readAll(Value *, size_t, const CallExpr *);
#endif
    Value builtin_time(Value *, size_t, const CallExpr *);
    Value builtin_time_now_ms(Value *, size_t, const CallExpr *);
    Value builtin_time_components(Value *, size_t, const CallExpr *);
    Value builtin_time_from_components(Value *, size_t, const CallExpr *);
    Value builtin_time_format(Value *, size_t, const CallExpr *);
    Value builtin_time_parse_iso(Value *, size_t, const CallExpr *);
    Value builtin_url_encode(Value *, size_t, const CallExpr *);
    Value builtin_url_decode(Value *, size_t, const CallExpr *);

#ifndef DISABLE_FFI
    Value builtin_ffi_load_library(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_ffi_get_symbol(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_ffi_call(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_ffi_membersof(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_ffi_alloc(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_ffi_alloc_struct(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_ffi_managed_struct(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_ffi_read_struct(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_ffi_write_struct(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_ffi_sizeof(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_ffi_utf16(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_ffi_utf16_read(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_ffi_free(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_ffi_create_callback(Value *argvals, size_t argc, const CallExpr *);
    Value builtin_ffi_free_callback(Value *argvals, size_t argc, const CallExpr *);
#endif

    Value builtin_platform_arch(Value *, size_t, const CallExpr *);
    Value builtin_platform_os(Value *, size_t, const CallExpr *);
    Value builtin_platform_endianness(Value *, size_t, const CallExpr *);
    Value builtin_platform_jit(Value *, size_t, const CallExpr *);
    Value builtin_platform_hostname(Value *, size_t, const CallExpr *);
    Value builtin_platform_getenv(Value *, size_t, const CallExpr *);
    Value builtin_platform_environ(Value *, size_t, const CallExpr *);
    Value builtin_platform_cwd(Value *, size_t, const CallExpr *);
    Value builtin_platform_isatty(Value *, size_t, const CallExpr *);
    Value builtin_stdlib_version(Value *, size_t, const CallExpr *);
    Value builtin_register_variant_methods(Value *, size_t, const CallExpr *);

    Value builtin_process_argc(Value *, size_t, const CallExpr *);
    Value builtin_process_argv(Value *, size_t, const CallExpr *);
    Value builtin_process_exec(Value *, size_t, const CallExpr *);
    Value builtin_process_exit(Value *, size_t, const CallExpr *);
    Value builtin_process_stdin(Value *, size_t, const CallExpr *);

    Value builtin_gc_collect(Value *, size_t, const CallExpr *);
    Value builtin_gc_stats(Value *, size_t, const CallExpr *);
    Value builtin_gc_enable(Value *, size_t, const CallExpr *);
    Value builtin_gc_set_threshold(Value *, size_t, const CallExpr *);
    Value builtin_gc_set_memory_limit(Value *, size_t, const CallExpr *);
    Value builtin_gc_get_memory_usage(Value *, size_t, const CallExpr *);

    // utility builtins (shared by AST interpreter and bytecode VM)

    Value builtin_parse_int(Value *, size_t, const CallExpr *);
    Value builtin_parse_float(Value *, size_t, const CallExpr *);
    Value builtin_random(Value *, size_t, const CallExpr *);
    Value builtin_range(Value *, size_t, const CallExpr *);
    Value builtin_contains(Value *, size_t, const CallExpr *);
    Value builtin_json_parse(Value *, size_t, const CallExpr *);
    const ObjectShape *json_shape_cache[8] = {};
    Value builtin_json_stringify(Value *, size_t, const CallExpr *);

    // cryptographic hashes (mbedtls-backed); see src/builtins/hash.cpp
    Value builtin_hash_sha1(Value *, size_t, const CallExpr *);
    Value builtin_hash_sha256(Value *, size_t, const CallExpr *);
    Value builtin_hash_sha256_file(Value *, size_t, const CallExpr *);

    // archive read/write (libarchive-backed); see src/builtins/archive.cpp
    Value builtin_archive_list(Value *, size_t, const CallExpr *);
    Value builtin_archive_extract(Value *, size_t, const CallExpr *);
    Value builtin_archive_create(Value *, size_t, const CallExpr *);

#ifdef NARI_AOT_NO_INTERPRETER
  private:
    const AotRuntimeHooks *aot_hooks = nullptr;
#endif
};

constexpr size_t MAX_CALL_DEPTH = 1000;

// Fatal runtime errors use status returns, not exceptions. Both helpers below
// print the diagnostic, latch Runtime::g_runtime_error_occurred, and return
// Value::none(). Callers must `return` the result immediately; the VM
// converts the latched flag into has_error at the next builtin boundary.
Value runtime_fatal(const std::string &msg, const nari::ASTNode *node = nullptr);
inline Value bytecode_runtime_fatal(const std::string &msg, const std::string &fname, int line = 0, int col = 0) {
    fprintf(stderr, "Runtime error: %s\n", fname.c_str());
    fprintf(stderr, "  %s\n", msg.c_str());

    Runtime::g_runtime_error_occurred.store(true);
    return Value::none();
}
