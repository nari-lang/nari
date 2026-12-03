// Fallback stubs for optional AOT runtime subsystems (HTTP, regex, archive, FFI, cryptographic hashes).
// When an AOT-compiled program does not use one of these subsystems, naric omits the corresponding static library
#include "nari_ffi.h"
#include "runtime.h"

#define NARI_AOT_WEAK __attribute__((weak))

extern "C" NARI_AOT_WEAK int ffi_reentry_depth() {
    return 0;
}

extern "C" NARI_AOT_WEAK IOThreadPool *nari_aot_io_create(size_t) {
    return nullptr;
}
extern "C" NARI_AOT_WEAK void nari_aot_io_destroy(IOThreadPool *) {
}
extern "C" NARI_AOT_WEAK void nari_aot_io_shutdown(IOThreadPool *) {
}
extern "C" NARI_AOT_WEAK void nari_aot_io_submit(IOThreadPool *, const IOOperationPtr *) {
}
extern "C" NARI_AOT_WEAK bool nari_aot_io_has_completed(IOThreadPool *) {
    return false;
}
extern "C" NARI_AOT_WEAK void nari_aot_io_pop_completed(IOThreadPool *, IOOperationPtr *) {
}
extern "C" NARI_AOT_WEAK bool nari_aot_io_is_stopped(IOThreadPool *) {
    return true;
}

NARI_AOT_WEAK nari::FFICallback::~FFICallback() {
}

static Value aot_disabled_stub(const char *subsystem, const nari::CallExpr *call) {
    return runtime_fatal(std::string(subsystem) + " support was not linked into this AOT binary", call);
}

NARI_AOT_WEAK Value ScriptRuntime::builtin_http_fetch(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("HTTP", call);
}

NARI_AOT_WEAK Value ScriptRuntime::builtin_regex_new(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("Regex", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_regex_test(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("Regex", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_regex_exec(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("Regex", call);
}

NARI_AOT_WEAK Value ScriptRuntime::builtin_archive_list(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("Archive", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_archive_extract(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("Archive", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_archive_create(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("Archive", call);
}

NARI_AOT_WEAK Value ScriptRuntime::builtin_hash_sha1(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("Hash", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_hash_sha256(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("Hash", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_hash_sha256_file(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("Hash", call);
}

NARI_AOT_WEAK Value ScriptRuntime::builtin_ffi_load_library(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("FFI", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_ffi_get_symbol(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("FFI", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_ffi_call(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("FFI", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_ffi_membersof(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("FFI", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_ffi_alloc(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("FFI", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_ffi_alloc_struct(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("FFI", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_ffi_managed_struct(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("FFI", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_ffi_read_struct(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("FFI", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_ffi_write_struct(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("FFI", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_ffi_sizeof(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("FFI", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_ffi_utf16(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("FFI", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_ffi_utf16_read(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("FFI", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_ffi_free(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("FFI", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_ffi_create_callback(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("FFI", call);
}
NARI_AOT_WEAK Value ScriptRuntime::builtin_ffi_free_callback(Value *, size_t, const nari::CallExpr *call) {
    return aot_disabled_stub("FFI", call);
}
