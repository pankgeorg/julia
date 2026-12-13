// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"
#include "julia_internal.h"
#include "julia_gcext.h"
#include "wasm-pkgimage.h"

extern int jl_repl_entrypoint(int argc, char **argv);
extern int __real_jl_wasm_pkg_snapshot(ios_t *, jl_image_buf_t *, uint8_t *);
extern ios_t *__real_ios_static_buffer(ios_t *, char *, size_t);
extern int __real_ios_close(ios_t *);
extern void __real_jl_wasm_pkg_capture(jl_svec_t *, const uint8_t *);
extern void __real_ijl_gc_set_cb_root_scanner(jl_gc_cb_root_scanner_t, int);
extern jl_svec_t *__real_ijl_alloc_svec(size_t);

static const char *fault;
static ios_t *owner;
static int capturing;

int __wrap_jl_wasm_pkg_snapshot(ios_t *f, jl_image_buf_t *buf, uint8_t *digest)
{
    int ok = __real_jl_wasm_pkg_snapshot(f, buf, digest);
    if (ok && !strcmp(fault, "restore"))
        owner = f;
    return ok;
}

ios_t *__wrap_ios_static_buffer(ios_t *f, char *buf, size_t size)
{
    ios_t *stream = __real_ios_static_buffer(f, buf, size);
    if (owner && owner->buf == buf) {
        if (!owner->ownfd || owner->fd < 0 || !owner->ownbuf || buf == owner->local)
            abort();
        puts("throw during buffered restore");
        jl_throw(jl_memory_exception);
    }
    return stream;
}

int __wrap_ios_close(ios_t *f)
{
    int err = __real_ios_close(f);
    if (owner == f) {
        if (err || f->fd != -1 || f->buf)
            abort();
        owner = NULL;
        puts("closed owning stream");
    }
    return err;
}

void __wrap_jl_wasm_pkg_capture(jl_svec_t *result, const uint8_t *digest)
{
    capturing = 1;
    __real_jl_wasm_pkg_capture(result, digest);
    capturing = 0;
}

void __wrap_ijl_gc_set_cb_root_scanner(jl_gc_cb_root_scanner_t cb, int enable)
{
    if (capturing && !strcmp(fault, "scanner")) {
        capturing = 0;
        puts("inject scanner");
        jl_throw(jl_memory_exception);
    }
    __real_ijl_gc_set_cb_root_scanner(cb, enable);
}

jl_svec_t *__wrap_ijl_alloc_svec(size_t n)
{
    if (capturing) {
        capturing = 0;
        printf("inject %s\n", fault);
        if (!strcmp(fault, "interrupt"))
            jl_throw(jl_interrupt_exception);
        return __real_ijl_alloc_svec(SIZE_MAX);
    }
    return __real_ijl_alloc_svec(n);
}

static void unexpected_hook(jl_wasm_pkg_t *pkg)
{
    abort();
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    fault = getenv("IDENTITY_FAULT");
    if (fault)
        jl_wasm_pkg_hook = unexpected_hook;
    return jl_repl_entrypoint(argc, argv);
}
