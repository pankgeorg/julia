/* This file is a part of Julia. License is MIT: https://julialang.org/license */

#include "check.h"
#include "julia.h"
#include "julia_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

void libsupport_init(void);
void jl_init_(jl_image_buf_t);
void jl_exit_on_sigint(int);
void jl_wasm_loop_poll(void);

void *jl_image_pointers[6];
void *jl_image_unpack;
uint32_t jl_system_image_checksum;
const char jl_system_image_data[1];
size_t jl_system_image_size;

static void stop_wait(uv_timer_t *timer)
{
    uv_stop(timer->loop);
}

static void free_timer(uv_handle_t *timer)
{
    free(timer);
}

static void host_wait(uint64_t ms, uv_run_mode mode)
{
    uv_timer_t *timer = malloc(sizeof(*timer));
    CHECK(timer != NULL);
    CHECK_EQ(uv_timer_init(jl_io_loop, timer), 0);
    timer->data = NULL;
    CHECK_EQ(uv_timer_start(timer, stop_wait, ms, 0), 0);
    do {
        uv_run(jl_io_loop, mode);
        jl_wasm_loop_poll();
    } while (uv_is_active((uv_handle_t *)timer));
    uv_close((uv_handle_t *)timer, free_timer);
    jl_process_events();
}

static void self_signal(const char *sender, int sig)
{
    if (!strcmp(sender, "raise"))
        CHECK_EQ(raise(sig), 0);
    if (!strcmp(sender, "kill"))
        CHECK_EQ(uv_kill(uv_os_getpid(), sig), 0);
}

static volatile unsigned work;

__attribute__((noinline)) static void foreign_work(void)
{
    const uint64_t deadline = uv_hrtime() + 450000000;
    do
        work++;
    while (uv_hrtime() < deadline);
    fputs("returned from C\n", stderr);
}

static void exercise(const char *sender, const char *state, int sig, int count)
{
    if (!strcmp(state, "held"))
        jl_sigatomic_begin();
    if (!strcmp(state, "inhibited"))
        jl_gc_enable_finalizers(jl_current_task, 0);
    for (int i = 0; i < count; i++) {
        self_signal(sender, sig);
        if (sig == SIGINT && strcmp(state, "held"))
            jl_wasm_loop_poll();
    }
    if (!strcmp(state, "wait")) {
        host_wait(450, UV_RUN_ONCE);
    }
    else if (!strcmp(state, "poll")) {
        const uint64_t deadline = uv_hrtime() + 450000000;
        while (uv_hrtime() < deadline)
            jl_wasm_loop_poll();
    }
    else if (!strcmp(state, "read")) {
        char c;
        ssize_t result = read(0, &c, 1);
        fprintf(stderr, "read=%zd errno=%d\n", result, result == -1 ? errno : 0);
    }
    else if (!strcmp(state, "foreign")) {
        foreign_work();
        host_wait(450, UV_RUN_ONCE);
    }
    else if (!strcmp(state, "held")) {
        host_wait(2000, UV_RUN_DEFAULT);
        jl_sigatomic_end();
    }
    else if (!strcmp(state, "inhibited")) {
        jl_exit_thread0_pending_cb();
        fputs("exit deferred while finalizers inhibited\n", stderr);
        jl_gc_enable_finalizers(jl_current_task, 1);
    }
    else if (!strcmp(state, "busy")) {
        while (1)
            work++;
    }
    else {
        CHECK(!"unknown state");
    }
    jl_wasm_loop_poll();
}

static uv_process_t child;
static uv_pipe_t input;
static uv_timer_t send_timer;
static uv_timer_t release_timer;
static int child_signal;
static int sends_left;

static void child_exit(uv_process_t *proc, int64_t status, int sig)
{
    fprintf(stderr, "child exitcode=%lld termsignal=%d\n", (long long)status, sig);
    uv_close((uv_handle_t *)proc, NULL);
    uv_close((uv_handle_t *)&send_timer, NULL);
    uv_close((uv_handle_t *)&release_timer, NULL);
    if (!uv_is_closing((uv_handle_t *)&input))
        uv_close((uv_handle_t *)&input, NULL);
}

static void release_read(uv_timer_t *timer)
{
    (void)timer;
    uv_close((uv_handle_t *)&input, NULL);
}

static void send_child(uv_timer_t *timer)
{
    CHECK_EQ(uv_process_kill(&child, child_signal), 0);
    if (--sends_left == 0)
        uv_timer_stop(timer);
}

static void alloc_ready(uv_handle_t *stream, size_t suggested, uv_buf_t *buf)
{
    static char byte;
    (void)stream;
    (void)suggested;
    *buf = uv_buf_init(&byte, 1);
}

static void child_ready(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf)
{
    if (nread == 0)
        return;
    CHECK_EQ(nread, 1);
    CHECK_EQ(buf->base[0], 'R');
    uv_close((uv_handle_t *)stream, NULL);
    CHECK_EQ(uv_timer_start(&send_timer, send_child, 60, 40), 0);
    CHECK_EQ(uv_timer_start(&release_timer, release_read, 300, 0), 0);
}

static void managed(char **argv, int sig, int count)
{
    uv_pipe_t ready;
    CHECK_EQ(uv_pipe_init(jl_io_loop, &input, 0), 0);
    CHECK_EQ(uv_pipe_init(jl_io_loop, &ready, 0), 0);
    CHECK_EQ(uv_timer_init(jl_io_loop, &send_timer), 0);
    CHECK_EQ(uv_timer_init(jl_io_loop, &release_timer), 0);
    uv_stdio_container_t stdio[] = {
        { .flags = UV_CREATE_PIPE | UV_READABLE_PIPE, .data.stream = (uv_stream_t *)&input },
        { .flags = UV_INHERIT_FD, .data.file = 1 },
        { .flags = UV_INHERIT_FD, .data.file = 2 },
        { .flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE, .data.stream = (uv_stream_t *)&ready },
    };
    char *args[] = { argv[0], "child", argv[2], argv[3], argv[4], argv[5], NULL };
    uv_process_options_t options = {
        .file = argv[0], .args = args, .exit_cb = child_exit, .stdio_count = 4, .stdio = stdio,
    };
    child_signal = sig;
    sends_left = count;
    CHECK_EQ(uv_spawn(jl_io_loop, &child, &options), 0);
    CHECK_EQ(uv_read_start((uv_stream_t *)&ready, alloc_ready, child_ready), 0);
    while (uv_loop_alive(jl_io_loop))
        jl_process_events();
}

int main(int argc, char **argv)
{
    test_init();
    CHECK_EQ(argc, 6);
    libsupport_init();
    jl_options.compile_enabled = JL_OPTIONS_COMPILE_MIN;
    jl_options.handle_signals = JL_OPTIONS_HANDLE_SIGNALS_ON;
    jl_init_((jl_image_buf_t){ JL_IMAGE_KIND_NONE });
    jl_wasm_set_root_suspendable(1);
    jl_install_sigint_handler();
    jl_exit_on_sigint(atoi(argv[4]));
    int sig = atoi(argv[3]);
    int count = atoi(argv[5]);
    if (!strcmp(argv[1], "managed")) {
        managed(argv, sig, count);
        return 0;
    }

    if (!strcmp(argv[2], "drain")) {
        static char payload[32768];
        static char diagnostics[BUFSIZ];
        CHECK_EQ(setvbuf(stderr, diagnostics, _IOFBF, sizeof(diagnostics)), 0);
        CHECK_EQ(write(1, payload, sizeof(payload)), (ssize_t)sizeof(payload));
        fputs("ready\n", stderr);
        CHECK_EQ(fflush(stderr), 0);
        fputs("draining\n", stderr);
        for (int i = 0; i < count; i++)
            self_signal(argv[1], sig);
        jl_wasm_loop_poll();
        CHECK(!"fatal signal returned");
    }
    static char line[BUFSIZ];
    CHECK_EQ(setvbuf(stdout, line, _IOFBF, sizeof(line)), 0);
    if (!strcmp(argv[2], "read"))
        CHECK_EQ(fcntl(0, F_SETFL, 0), 0);
    fputs("buffered stdout\n", stdout);
    fputs("ready\n", stderr);
    if (!strcmp(argv[1], "child")) {
        CHECK_EQ(write(3, "R", 1), 1);
        CHECK_EQ(close(3), 0);
    }
    JL_TRY {
        exercise(argv[1], argv[2], sig, count);
    }
    JL_CATCH {
        CHECK(jl_current_exception(jl_current_task) == jl_interrupt_exception);
        fputs("InterruptException\n", stderr);
        if (count > 1 && !strcmp(argv[1], "external"))
            host_wait(450, UV_RUN_ONCE);
    }
    return 0;
}
