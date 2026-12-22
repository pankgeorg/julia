// This file is a part of Julia. License is MIT: https://julialang.org/license

// Signal handling on WASI, `#include`d by "signal-handling.c".
//
// A WASI module receives no asynchronous signals, takes no faults it can
// recover from and runs one mutator thread. There is no signal-listener
// thread, no handler and no other thread to suspend. Safepoints poll
// (julia_threads.h) instead of faulting on a protected page, and an interrupt
// requested by the host is delivered at the next poll.

#include "wasm-host.h"
#include <gmp.h>

extern JL_DLLEXPORT sig_atomic_t jl_signal_pending;
JL_DLLEXPORT void jl_fprint_backtracet(ios_t *s, jl_task_t *t) JL_NOTSAFEPOINT;

// Nonzero from jl_install_sigint_handler, which runs only with
// --handle-signals=yes once the runtime is up, until teardown begins. A
// request made while it is zero stays pending.
static int jl_wasm_sigint_open = 0;
static int jl_wasi_signal_exiting;

// Set by the host through the "interrupt" export; read only by the mutator.
static volatile sig_atomic_t jl_wasm_interrupt_requested = 0;

// Interrupts raised through a deferral; a handler that cannot rethrow what it caught compares
// it before and after.
JL_DLLEXPORT uint32_t jl_wasm_interrupts_forced = 0;

JL_WASM_HOST_EXPORT("request_signal_exit") int jl_wasm_request_signal_exit(int sig)
{
    if (jl_wasi_signal_exiting)
        return 0;
    if (!jl_atomic_load_relaxed(&jl_exit_thread0_pending))
        jl_atomic_store_relaxed(&jl_exit_thread0_pending, sig);
    return 1;
}

// It also ends a wait of the event loop, after which the scheduler polls.
JL_WASM_HOST_EXPORT("interrupt") void jl_wasm_interrupt(void)
{
    jl_wasm_interrupt_requested = 1;
    if (jl_wasm_sigint_open)
        jl_wake_libuv();
}

void jl_wasm_sigint_close(void) JL_NOTSAFEPOINT
{
    jl_wasm_sigint_open = 0;
    jl_wasi_signal_exiting = 1;
    jl_profile_stop_timer();
}

static void (*jl_wasi_saved_handlers[NSIG])(int);
static int jl_wasi_sigint_watched;

static int jl_wasm_signal_unblocked(jl_ptls_t ptls) JL_NOTSAFEPOINT
{
    return ptls->defer_signal == 0 && ptls->locks.len == 0 && ptls->finalizers_inhibited == 0 &&
           ptls->in_finalizer == 0 &&
           jl_atomic_load_relaxed(&ptls->gc_state) == JL_GC_STATE_UNSAFE;
}

// An interrupt is handled as SIGINT is by the signal-listener thread on Unix,
// and delivered at the next poll unless signals are deferred. Interrupts in
// quick succession are delivered even then (jl_check_force_sigint). It is
// delivered only where a handler can catch it, and only in the unsafe GC
// state: leaving a GC-safe region is a safepoint (julia_threads.h).
//
// `compiled`: at a poll of compiled code (jl_wasm_loop_poll), where the values
// the code holds may have no roots (wasm-loop-poll.cpp). There the interrupt is
// raised without allocating (jl_wasm_throw_interrupt); when it cannot be, it
// stays pending for the next poll. Fatal shutdown discards the old GC frames
// before running exit hooks, and never returns to the polling frame.
static void jl_wasm_take_interrupt(jl_ptls_t ptls, int compiled)
{
    if (jl_atomic_load_relaxed(&jl_exit_thread0_pending))
        jl_exit_thread0_pending_cb();

    if (!jl_wasm_interrupt_requested && !jl_signal_pending)
        return;
    if (!jl_wasm_sigint_open || ptls->tid != 0)
        return;
    if (jl_atomic_load_relaxed(&ptls->gc_state) != JL_GC_STATE_UNSAFE)
        return;
    jl_task_t *ct = jl_current_task;
    if (ct == NULL || ct->eh == NULL)
        return;
    int force = 0;
    if (jl_wasm_interrupt_requested) {
        jl_wasm_interrupt_requested = 0;
        if (!jl_ignore_sigint() && !jl_notify_signal_watchers(SIGINT) &&
                jl_wasi_saved_handlers[SIGINT] != SIG_IGN) {
            if (exit_on_sigint) {
                jl_wasm_request_signal_exit(SIGINT);
                jl_exit_thread0_pending_cb();
                return;
            }
            jl_safepoint_enable_sigint();
            force = jl_check_force_sigint();
        }
    }
    if (!jl_signal_pending)
        return;
    if (ptls->defer_signal && !force) {
        jl_safepoint_defer_sigint();
    }
    else if (jl_safepoint_consume_sigint()) {
        if (force) {
            jl_safe_printf("WARNING: Force throwing a SIGINT\n");
            if (ptls->defer_signal)
                jl_wasm_interrupts_forced++;
        }
        jl_clear_force_sigint();
        if (!compiled)
            jl_throw(jl_interrupt_exception);
        jl_wasm_throw_interrupt(ct);
        jl_safepoint_enable_sigint();
    }
}

static uint64_t jl_wasi_profile_last;
static size_t jl_wasi_profile_next;
static uv_timer_t *jl_wasi_profile_timer;

// One live task per tick, including the root task which has no pool entry.
// The single mutator cannot sweep stacks or switch tasks during the walk.
static jl_task_t *jl_wasi_profile_task(jl_ptls_t ptls) JL_NOTSAFEPOINT
{
    small_arraylist_t *tasks = &ptls->gc_tls_common.heap.live_tasks;
    size_t count = mtarraylist_length(tasks);
    // A copy-stack task joins the list on its first suspension.
    jl_task_t *ct = jl_current_task;
    int extra = ct != ptls->root_task && !ct->ctx.stkbuf;
    for (size_t i = 0; i <= count + extra; i++) {
        if (jl_wasi_profile_next > count + extra)
            jl_wasi_profile_next = 0;
        size_t index = jl_wasi_profile_next++;
        if (index > count)
            return ct;
        jl_task_t *t = index ? (jl_task_t*)mtarraylist_get(tasks, index - 1) : ptls->root_task;
        if (t && t->ctx.stkbuf && t->gcstack && jl_atomic_load_relaxed(&t->_state) == JL_TASK_STATE_RUNNABLE)
            return t;
    }
    return jl_current_task;
}

static void jl_wasi_profile_poll(jl_ptls_t ptls, uint64_t now) JL_NOTSAFEPOINT
{
    uint64_t elapsed = now - jl_wasi_profile_last;
    uint64_t period = nsecprof;
    if (elapsed < period || ptls->previous_task ||
        jl_atomic_load_relaxed(&ptls->gc_state) != JL_GC_STATE_UNSAFE)
        return;

    // Missed ticks share a single observation. Preserve the phase of the clock.
    jl_wasi_profile_last = period ? now - elapsed % period : now;
    if (jl_profile_is_buffer_full() || !profile_bt_data_prof) {
        jl_profile_stop_timer();
        return;
    }
    int saved_errno = errno;
    jl_task_t *t = profile_all_tasks ? jl_wasi_profile_task(ptls) : jl_current_task;
    size_t offset = profile_bt_size_cur;
    jl_bt_element_t *data = (jl_bt_element_t*)profile_bt_data_prof + offset;
    size_t n = jl_wasm_profile_backtrace(t, data, profile_bt_size_max - offset - 6);
    if (n) {
        int16_t tid = jl_atomic_load_relaxed(&t->tid);
        data[n++].uintptr = tid == -1 ? (uintptr_t)-1 : (uintptr_t)tid + 1;
        data[n++].uintptr = (uintptr_t)t;
        data[n++].uintptr = (uintptr_t)now ? (uintptr_t)now : 1;
        int sleeping = jl_atomic_load_relaxed(&ptls->sleep_check_state);
        data[n++].uintptr = profile_all_tasks ? PROFILE_STATE_WALL_TIME_PROFILING :
            (sleeping ? PROFILE_STATE_THREAD_SLEEPING : PROFILE_STATE_THREAD_NOT_SLEEPING);
        data[n++].uintptr = 0;
        data[n++].uintptr = 0;
        profile_bt_size_cur = offset + n;
        if (jl_profile_is_buffer_full())
            jl_profile_stop_timer();
    }
    errno = saved_errno;
}

static void jl_wasi_profile_tick(uv_timer_t *timer)
{
    (void)timer;
    jl_wasi_profile_poll(jl_current_task->ptls, uv_hrtime());
}

JL_DLLEXPORT void jl_wasm_safepoint_poll(jl_ptls_t ptls)
{
    if (profile_running)
        jl_wasi_profile_poll(ptls, uv_hrtime());
    jl_wasm_take_interrupt(ptls, 0);
}

// The host's event loop runs only while the module waits, so a computation
// that does not wait lets it run every JL_WASM_HOST_YIELD_NS (the clock is
// read every JL_WASM_POLLS_PER_CLOCK calls), so that an interrupt and the
// host's own I/O are not held up. Called only where the running code may be
// suspended (interpreted backward jumps and the scheduler's poll of the event
// loop); it does not wait while signals are deferred, a runtime lock is held
// (libuv's callbacks run under the event loop's lock), finalizers are
// inhibited (as while a Base.ReentrantLock is held), a finalizer runs, the
// thread is not in the unsafe GC state, or the execution may not suspend.
#define JL_WASM_HOST_YIELD_NS 20000000
#define JL_WASM_POLLS_PER_CLOCK 256
static uint32_t jl_wasm_polls;
static uint64_t jl_wasm_last_yield;

static int jl_wasm_may_suspend(jl_ptls_t ptls) JL_NOTSAFEPOINT
{
    return jl_wasm_signal_unblocked(ptls) && jl_wasm_execution_may_suspend();
}

void jl_wasm_yield_point(jl_ptls_t ptls)
{
    if (++jl_wasm_polls % JL_WASM_POLLS_PER_CLOCK == 0) {
        uint64_t now = uv_hrtime();
        if (now - jl_wasm_last_yield >= JL_WASM_HOST_YIELD_NS && jl_wasm_may_suspend(ptls)) {
            jl_wasm_last_yield = now;
            jl_wasm_yield_to_host();
        }
    }
    jl_wasm_safepoint_poll(ptls);
}

void jl_wasm_io_yield_point(jl_ptls_t ptls)
{
    if (jl_wasm_may_suspend(ptls)) {
        jl_wasm_yield_to_host();
        jl_wasm_last_yield = uv_hrtime();
        jl_wasm_safepoint_poll(ptls);
    }
    else {
        jl_wasm_yield_point(ptls);
    }
}

// Compiled code counts jl_wasm_loop_budget down at each call (task.c) and on
// the backward edges of its loops (wasm-loop-poll.cpp), and calls
// jl_wasm_loop_poll when it goes below zero. The budget adapts so that polls
// come about every JL_WASM_LOOP_POLL_NS of compiled code, which bounds how
// long it holds up an interrupt and the host. Neither returning nor throwing
// can trigger a Julia allocation or collection. Fatal shutdown discards the
// current GC frames and can allocate in exit hooks. The host can record
// signal requests while the execution waits (wasm-host.h).
#define JL_WASM_LOOP_POLL_NS 1000000
#define JL_WASM_LOOP_BUDGET_MIN (1 << 6)
#define JL_WASM_LOOP_BUDGET_MAX (1 << 24)
JL_DLLEXPORT int32_t jl_wasm_loop_budget = JL_WASM_LOOP_BUDGET_MIN;
static int32_t jl_wasm_loop_quota = JL_WASM_LOOP_BUDGET_MIN;
static uint64_t jl_wasm_loop_last;

JL_DLLEXPORT void jl_wasm_loop_poll(void)
{
    uint64_t now = uv_hrtime();
    uint64_t dt = now - jl_wasm_loop_last;
    jl_wasm_loop_last = now;
    if (dt < JL_WASM_LOOP_POLL_NS / 2 && jl_wasm_loop_quota < JL_WASM_LOOP_BUDGET_MAX)
        jl_wasm_loop_quota *= 2;
    else if (dt > JL_WASM_LOOP_POLL_NS * 2 && jl_wasm_loop_quota > JL_WASM_LOOP_BUDGET_MIN)
        jl_wasm_loop_quota /= 2;
    jl_wasm_loop_budget = jl_wasm_loop_quota;
    jl_ptls_t ptls = jl_current_task->ptls;
    if (profile_running)
        jl_wasi_profile_poll(ptls, now);
    if (now - jl_wasm_last_yield >= JL_WASM_HOST_YIELD_NS && jl_wasm_may_suspend(ptls)) {
        jl_wasm_last_yield = now;
        jl_wasm_yield_to_host();
    }
    jl_wasm_take_interrupt(ptls, 1);
}

static uv_signal_t *jl_wasi_signal_handles[JL_MAX_WATCHED_SIGNAL + 1];

int __real_raise(int sig);

JL_NORETURN void __wrap___gmp_divide_by_zero(void);
JL_NORETURN void __wrap___gmp_divide_by_zero(void)
{
    jl_throw(jl_diverror_exception);
}

JL_NORETURN void __wrap___gmp_exception(int error_bit);
JL_NORETURN void __wrap___gmp_exception(int error_bit)
{
    jl_static_symbol_info_t info;
    if (jl_static_symbol_find(NULL, "__gmp_errno", &info))
        *(int *)info.address |= error_bit;
    jl_throw(jl_diverror_exception);
}

JL_NORETURN void __wrap___gmp_sqrt_of_negative(void);
JL_NORETURN void __wrap___gmp_sqrt_of_negative(void)
{
    __wrap___gmp_exception(GMP_ERROR_SQRT_OF_NEGATIVE);
}

JL_NORETURN void __wrap___gmp_overflow_in_mpz(void);
JL_NORETURN void __wrap___gmp_overflow_in_mpz(void)
{
    __wrap___gmp_exception(GMP_ERROR_MPZ_OVERFLOW);
}

JL_NORETURN void __wrap___gmp_invalid_operation(void);
JL_NORETURN void __wrap___gmp_invalid_operation(void)
{
    jl_throw(jl_diverror_exception);
}

int __wrap_raise(int sig)
{
    if (sig <= 0) {
        errno = EINVAL;
        return -1;
    }
    if (sig < NSIG && sig != SIGKILL && sig != SIGSTOP &&
            jl_wasi_signal_handles[sig] == NULL &&
            (sig != SIGINT || !jl_wasi_sigint_watched)) {
        // Explicit C handlers still use libc's in-process delivery.
        void (*handler)(int) = signal(sig, SIG_DFL);
        if (handler == SIG_ERR)
            return -1;
        if (handler != SIG_DFL) {
            signal(sig, handler);
            return __real_raise(sig);
        }
    }
    int err = uv_kill(uv_os_getpid(), sig);
    if (err == 0)
        return 0;
    errno = -err;
    return -1;
}

static void jl_wasi_signal_cb(uv_signal_t *handle, int sig)
{
    (void)handle;
    if (jl_notify_signal_watchers(sig) || jl_wasi_saved_handlers[sig] == SIG_IGN ||
            uv_wasi_signal_is_ignored(sig) || jl_wasi_signal_exiting)
        return;
    // The host ignores these defaults and cannot suspend the guest.
    switch (sig) {
    case SIGCHLD: case SIGCONT: case SIGURG: case SIGWINCH:
    case SIGSTOP: case SIGTSTP: case SIGTTIN: case SIGTTOU:
        return;
    }
    jl_wasm_request_signal_exit(sig);
}

static void jl_wasi_signal_free(uv_handle_t *handle)
{
    free(handle);
}

static int jl_signal_watch_install(int sig)
{
    if (sig >= NSIG)
        return UV_EINVAL;
    // SIGINT already notifies watchers at safepoints and compiled loop polls.
    uv_signal_t *handle = NULL;
    if (sig != SIGINT) {
        handle = (uv_signal_t*)malloc(sizeof(uv_signal_t));
        if (handle == NULL)
            return UV_ENOMEM;
        int err = uv_signal_init(jl_io_loop, handle);
        if (err) {
            free(handle);
            return err;
        }
        handle->data = NULL;
        err = uv_signal_start(handle, jl_wasi_signal_cb, sig);
        if (err) {
            uv_close((uv_handle_t*)handle, jl_wasi_signal_free);
            return err;
        }
        uv_unref((uv_handle_t*)handle);
    }
    // The emulated libc exposes only a handler pointer, with no sigaction.
    void (*saved)(int) = signal(sig, SIG_DFL);
    if (saved == SIG_ERR) {
        if (handle != NULL)
            uv_close((uv_handle_t*)handle, jl_wasi_signal_free);
        return -errno;
    }
    if (sig == SIGINT)
        jl_wasi_sigint_watched = 1;
    jl_wasi_saved_handlers[sig] = saved;
    jl_wasi_signal_handles[sig] = handle;
    return 0;
}

static void jl_signal_watch_uninstall(int sig)
{
    if (sig != SIGINT) {
        uv_close((uv_handle_t*)jl_wasi_signal_handles[sig], jl_wasi_signal_free);
        jl_wasi_signal_handles[sig] = NULL;
    }
    else {
        jl_wasi_sigint_watched = 0;
    }
    signal(sig, jl_wasi_saved_handlers[sig]);
    jl_wasi_saved_handlers[sig] = SIG_DFL;
}

JL_DLLEXPORT int jl_signal_is_reserved(int sig)
{
    return sig <= 0 || sig == SIGKILL || sig == SIGSTOP || sig == SIGCHLD;
}

JL_DLLEXPORT int jl_sigrtmin(void)
{
    return -1;
}

JL_DLLEXPORT int jl_sigrtmax(void)
{
    return -1;
}

int jl_thread_suspend(int16_t tid, bt_context_t *ctx) JL_NOTSAFEPOINT
{
    (void)tid;
    (void)ctx;
    return 0;
}

void jl_thread_resume(int tid) JL_NOTSAFEPOINT
{
    (void)tid;
}

void jl_exit_thread0_pending_cb(void) JL_CANSAFEPOINT
{
    jl_ptls_t ptls = jl_current_task->ptls;
    if (!jl_wasm_may_suspend(ptls) || jl_atomic_load_relaxed(&ptls->sleep_check_state))
        return;
    int sig = jl_atomic_exchange(&jl_exit_thread0_pending, 0);
    if (sig && !jl_wasi_signal_exiting) {
        if (sig == SIGQUIT) {
            jl_safe_printf("\nsignal (%d): %s\n", sig, jl_strsignal(sig));
            jl_fprint_backtracet(ios_safe_stderr, jl_current_task);
        }
        jl_atexit_hook(128 + sig);
        jl_raise(sig);
    }
}

JL_DLLEXPORT int jl_profile_start_timer(uint8_t all_tasks) JL_NOTSAFEPOINT
{
    if (jl_wasi_signal_exiting || !jl_io_loop)
        return -2;
    // The timer wakes a waiting scheduler. Busy Julia code observes the
    // same deadline at polls without waiting for a host event loop turn.
    if (!jl_wasi_profile_timer) {
        uv_timer_t *timer = (uv_timer_t*)calloc(1, sizeof(uv_timer_t));
        if (!timer || uv_timer_init(jl_io_loop, timer)) {
            free(timer);
            return -2;
        }
        uv_unref((uv_handle_t*)timer);
        jl_wasi_profile_timer = timer;
    }
    uint64_t ms = nsecprof / 1000000;
    if (ms == 0)
        ms = 1;
    uv_update_time(jl_io_loop);
    if (uv_timer_start(jl_wasi_profile_timer, jl_wasi_profile_tick, ms, ms))
        return -3;
    jl_wasi_profile_last = uv_hrtime();
    jl_wasi_profile_next = 0;
    profile_all_tasks = all_tasks;
    profile_running = 1;
    return 0;
}

JL_DLLEXPORT void jl_profile_stop_timer(void) JL_NOTSAFEPOINT
{
    if (profile_running)
        uv_timer_stop(jl_wasi_profile_timer);
    profile_running = 0;
    profile_all_tasks = 0;
}

void jl_install_thread_signal_handler(jl_ptls_t ptls)
{
    (void)ptls;
}

void restore_signals(void)
{
}

void jl_install_default_signal_handlers(void)
{
    const int ignored[] = { SIGPIPE, SIGTRAP, SIGUSR1, SIGUSR2 };
    const int deferred[] = { SIGQUIT, SIGTERM };
    for (size_t i = 0; i < sizeof(ignored) / sizeof(*ignored); i++) {
        if (uv_wasi_signal_ignore(ignored[i], 1) != 0)
            jl_errorf("could not ignore signal %d", ignored[i]);
    }
    for (size_t i = 0; i < sizeof(deferred) / sizeof(*deferred); i++) {
        if (uv_wasi_signal_defer_default(deferred[i]) != 0)
            jl_errorf("could not defer default action for signal %d", deferred[i]);
    }
}

JL_DLLEXPORT void jl_install_sigint_handler(void)
{
    jl_wasm_sigint_open = 1;
}

JL_DLLEXPORT int jl_repl_raise_sigtstp(void)
{
    // The host interface has no process suspension operation.
    return UV_ENOSYS;
}

JL_DLLEXPORT void jl_membarrier(void)
{
    jl_fence();
}
