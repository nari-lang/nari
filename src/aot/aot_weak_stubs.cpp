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

#define AOT_WEAK_BUILTIN(subsystem, method)                                                                                                                    \
    NARI_AOT_WEAK Value ScriptRuntime::method(Value *, size_t, const CallExpr *call) {                                                                         \
        return aot_disabled_stub(subsystem, call);                                                                                                             \
    }
#define AOT_WEAK_HTTP(bname, method) AOT_WEAK_BUILTIN("HTTP", method)
#define AOT_WEAK_REGEX(bname, method) AOT_WEAK_BUILTIN("Regex", method)
#define AOT_WEAK_ARCHIVE(bname, method) AOT_WEAK_BUILTIN("Archive", method)
#define AOT_WEAK_HASH(bname, method) AOT_WEAK_BUILTIN("Hash", method)
#define AOT_WEAK_FFI(bname, method) AOT_WEAK_BUILTIN("FFI", method)

INTERNAL_BUILTIN_HTTP_LIST(AOT_WEAK_HTTP)
regex_methods(AOT_WEAK_REGEX) INTERNAL_BUILTIN_REGEX_LIST(AOT_WEAK_REGEX) INTERNAL_BUILTIN_ARCHIVE_LIST(AOT_WEAK_ARCHIVE)
    INTERNAL_BUILTIN_HASH_LIST(AOT_WEAK_HASH) INTERNAL_BUILTIN_FFI_LIST(AOT_WEAK_FFI)

#undef AOT_WEAK_FFI
#undef AOT_WEAK_HASH
#undef AOT_WEAK_ARCHIVE
#undef AOT_WEAK_REGEX
#undef AOT_WEAK_HTTP
#undef AOT_WEAK_BUILTIN
