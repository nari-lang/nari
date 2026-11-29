// IOThreadPool bridge for AOT binaries that use async/IO/net/http/fs.
// Linked via libnari_aot_opt_io.a
#include "io_pool.h"

extern "C" {

IOThreadPool *nari_aot_io_create(size_t num_threads) {
    return new IOThreadPool(num_threads);
}

void nari_aot_io_destroy(IOThreadPool *p) {
    delete p;
}

void nari_aot_io_shutdown(IOThreadPool *p) {
    if (p) {
        p->shutdown();
    }
}

void nari_aot_io_submit(IOThreadPool *p, const IOOperationPtr *op) {
    if (p && op) {
        p->submit(*op);
    }
}

bool nari_aot_io_has_completed(IOThreadPool *p) {
    return p ? p->has_completed() : false;
}

void nari_aot_io_pop_completed(IOThreadPool *p, IOOperationPtr *out) {
    if (p && out) {
        *out = p->pop_completed();
    }
}

bool nari_aot_io_is_stopped(IOThreadPool *p) {
    return p ? p->is_stopped() : true;
}

} // extern "C"
