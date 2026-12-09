// This file is a part of Julia. License is MIT: https://julialang.org/license

// What the runtime asks of a WebAssembly host beyond WASI preview1. Every
// import comes from one module, named by JL_WASM_HOST_MODULE.

#ifndef JL_WASM_HOST_H
#define JL_WASM_HOST_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_CPU_WASM_)

#ifndef JL_WASM_HOST_MODULE
#define JL_WASM_HOST_MODULE "julia_host"
#endif

#define JL_WASM_HOST_IMPORT(name) \
    __attribute__((import_module(JL_WASM_HOST_MODULE), import_name(name)))
#define JL_WASM_HOST_EXPORT(name) __attribute__((export_name(name), used))

// An execution is one engine stack, named by the address of its record in
// linear memory (unique while it lives). Suspends the calling execution under
// the name `self` and continues the execution `next`: if `start` is nonzero the
// host starts it, on a new engine stack, by calling the export "task_entry"
// with `next`; otherwise it resumes the execution suspended under that name.
// When `self` is NULL the calling execution has ended: the call returns at
// once, and the host continues `next` when the caller has returned to it.
struct _jl_wasm_execution_t;
JL_WASM_HOST_IMPORT("task_switch")
void jl_wasm_host_task_switch(struct _jl_wasm_execution_t *self, struct _jl_wasm_execution_t *next, int32_t start);

// libuv's wait (deps/patches/libuv-wasi.patch, src/unix/wasi-host.h). With
// deadline 0 and the token JL_WASM_HOST_NO_OPERATION, which no operation has,
// it lets the host's event loop run once and takes no event.
#define JL_WASM_HOST_NO_OPERATION UINT64_MAX
JL_WASM_HOST_IMPORT("wait")
int32_t jl_wasm_host_wait(uint64_t deadline, void *events, uint32_t capacity, uint64_t token);

// Suspension: task_switch and wait suspend the calling execution, which the
// host must therefore have entered so that it can suspend (with JSPI, through
// WebAssembly.promising), with no plain call from the host between that entry
// and the import. The host enters "task_entry" so, and the command's "_start".
// It may call "interrupt" and "request_signal_exit" plainly at any time, also
// while executions are suspended. The latter records a fatal signal for the
// next safe poll and returns zero once shutdown has started.
// A reactor's "_initialize" and jl_init_with_image_handle may be
// called plainly: they neither switch tasks nor wait. Any other export that
// runs Julia code may switch tasks, wait for the event loop or exit (which
// flushes and closes the loop's handles), and must be entered as a
// suspendable call; entered plainly, the first suspension fails in the host.
// Waits the runtime makes only to let the host run (with deadline 0) are
// skipped where suspending is not known to be allowed: in the root execution
// unless the command entered it, and in the states jl_wasm_yield_point names.

// Stack: the export "engine_stack" (size_t bytes) tells the runtime how much
// engine stack each execution has, the root's and every one the host starts
// for task_switch; give the smallest if they differ. The runtime keeps each
// task's use of its linear stack under that size less a reserve (64 KiB and
// the largest engine stack the module's compiled code takes between two of
// its checks; half of the size when that is less than twice the reserve) and
// throws StackOverflowError there; every frame that can recur
// takes at least as much linear stack as an upper estimate of its engine frame
// (julia_internal.h), so the engine stack stays within the size given. Call it plainly, before "_start" or "_initialize";
// a later call takes effect at the next task switch. Values below 64 KiB or
// above 1 GiB are ignored; without a call 984 KiB is assumed. A host that
// cannot read its engine's size (a browser) passes a value it knows to be no
// larger, such as one measured by recursing to the limit in an execution of
// the same kind; too small a value only lowers the depth reached.
// If an execution exhausts its engine stack anyway, the engine unwinds all of
// its frames without running a handler, leaving the runtime's state as it was
// mid-call: the host must not call into the module again. It reports the
// overflow, lets output already written drain, and exits with a nonzero status.

#endif

#ifdef __cplusplus
}
#endif

#endif
