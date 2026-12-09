/* This file is a part of Julia. License is MIT: https://julialang.org/license */

#include "check.h"
#include "julia.h"
#include "julia_internal.h"
#include <errno.h>
#include <signal.h>

void libsupport_init(void);
void jl_init_(jl_image_buf_t);
void jl_exit_on_sigint(int);
void jl_iolock_begin(void);
void jl_iolock_end(void);
int jl_signal_watch_start(int sig, int intercept, uv_async_cb cb);
void jl_signal_watch_stop(int sig, int intercept);
int jl_signal_take_pending(void);
void jl_wasm_loop_poll(void);

void *jl_image_pointers[6];
void *jl_image_unpack;
uint32_t jl_system_image_checksum;
const char jl_system_image_data[1];
size_t jl_system_image_size;

static int deliveries[NSIG];
static int close_on_delivery;

static void drain_signals(uv_async_t* handle) {
  int sig;
  (void) handle;
  while ((sig = jl_signal_take_pending()) != 0) {
    deliveries[sig]++;
    if (sig == close_on_delivery)
      jl_signal_watch_stop(sig, 1);
  }
}

static int watch(int sig, int intercept) {
  jl_iolock_begin();
  int err = jl_signal_watch_start(sig, intercept, drain_signals);
  jl_iolock_end();
  return err;
}

static void unwatch(int sig, int intercept) {
  jl_iolock_begin();
  jl_signal_watch_stop(sig, intercept);
  jl_iolock_end();
}

static void wait_for_signal(int sig, int count) {
  uint64_t deadline = uv_hrtime() + 10000000000ull;
  while (deliveries[sig] < count && uv_hrtime() < deadline)
    jl_process_events();
  CHECK_EQ(deliveries[sig], count);
}

static void self_interrupt(void) {
  JL_TRY {
    CHECK_EQ(raise(SIGINT), 0);
    jl_wasm_loop_poll();
    CHECK(!"SIGINT returned from the loop poll");
  }
  JL_CATCH {
    CHECK(jl_current_exception(jl_current_task) == jl_interrupt_exception);
  }
}

static void self_signals(void) {
  CHECK_EQ(watch(0, 0), UV_EINVAL);
  CHECK_EQ(watch(-1, 0), UV_EINVAL);
  CHECK_EQ(watch(SIGKILL, 0), UV_EINVAL);
  CHECK_EQ(watch(SIGSTOP, 0), UV_EINVAL);
  CHECK_EQ(watch(32, 0), UV_EINVAL);
  CHECK_EQ(raise(SIGSTOP), -1);
  CHECK_EQ(errno, ENOSYS);
  CHECK_EQ(uv_kill(uv_os_getpid(), SIGTSTP), UV_ENOSYS);
  OK("invalid watchers and unsupported stop actions");

  CHECK_EQ(watch(SIGWINCH, 0), 0);
  CHECK_EQ(watch(SIGWINCH, 1), 0);
  CHECK_EQ(raise(SIGWINCH), 0);
  wait_for_signal(SIGWINCH, 1);
  unwatch(SIGWINCH, 1);
  CHECK_EQ(uv_kill(uv_os_getpid(), SIGWINCH), 0);
  wait_for_signal(SIGWINCH, 2);
  unwatch(SIGWINCH, 0);
  CHECK_EQ(raise(SIGWINCH), 0);
  jl_process_events();
  CHECK_EQ(deliveries[SIGWINCH], 2);
  CHECK_EQ(watch(SIGWINCH, 0), 0);
  CHECK_EQ(raise(SIGWINCH), 0);
  wait_for_signal(SIGWINCH, 3);
  unwatch(SIGWINCH, 0);
  OK("raise and self kill notify until last close; watcher can reopen");

  CHECK_EQ(uv_wasi_signal_ignore(SIGHUP, 1), 0);
  CHECK_EQ(watch(SIGHUP, 0), 0);
  CHECK_EQ(raise(SIGHUP), 0);
  wait_for_signal(SIGHUP, 1);
  CHECK_EQ(raise(SIGHUP), 0);
  wait_for_signal(SIGHUP, 2);
  unwatch(SIGHUP, 0);
  CHECK_EQ(raise(SIGHUP), 0);
  CHECK_EQ(uv_wasi_signal_ignore(SIGHUP, 0), 0);
  OK("observing and closing preserves the saved ignore disposition");

  self_interrupt();
  jl_process_events();
  CHECK_EQ(deliveries[SIGINT], 0);
  CHECK_EQ(watch(SIGINT, 0), 0);
  self_interrupt();
  wait_for_signal(SIGINT, 1);
  unwatch(SIGINT, 0);
  self_interrupt();
  jl_process_events();
  CHECK_EQ(deliveries[SIGINT], 1);
  OK("interrupt reaches the loop poll before, during and after observation");
}

static void close_from_callback(void) {
  close_on_delivery = SIGWINCH;
  CHECK_EQ(watch(SIGWINCH, 1), 0);
  CHECK_EQ(raise(SIGWINCH), 0);
  wait_for_signal(SIGWINCH, 1);
  CHECK_EQ(raise(SIGWINCH), 0);
  jl_process_events();
  CHECK_EQ(deliveries[SIGWINCH], 1);
  OK("watcher closed itself from its notification callback");
}

static void terminal_signals(void) {
  CHECK_EQ(watch(SIGWINCH, 0), 0);
  puts("ready for resize");
  wait_for_signal(SIGWINCH, 1);
  unwatch(SIGWINCH, 0);
  OK("terminal resize notified the watcher");

  CHECK_EQ(watch(SIGINT, 0), 0);
  JL_TRY {
    uint64_t deadline = uv_hrtime() + 10000000000ull;
    puts("ready for interrupt");
    while (uv_hrtime() < deadline)
      jl_wasm_loop_poll();
    CHECK(!"host interrupt did not reach the loop poll");
  }
  JL_CATCH {
    CHECK(jl_current_exception(jl_current_task) == jl_interrupt_exception);
  }
  wait_for_signal(SIGINT, 1);
  unwatch(SIGINT, 0);
  OK("host interrupt reached the loop poll and notified once");
}

static void exit_with_open_watcher(void) {
  uv_signal_t* dirty = malloc(sizeof(*dirty));
  CHECK(dirty != NULL);
  uv_handle_set_data((uv_handle_t*) dirty, (void*) (uintptr_t) 0x5a5a);
  free(dirty);
  CHECK_EQ(watch(SIGWINCH, 0), 0);
  jl_atexit_hook(0);
  OK("exit cleanup closed the open watcher");
}

static void close_before_poll(void) {
  CHECK_EQ(watch(SIGHUP, 0), 0);
  CHECK_EQ(uv_kill(uv_os_getpid(), SIGHUP), 0);
  OK("queued an observed signal before close");
  unwatch(SIGHUP, 0);
  jl_process_events();
  CHECK(!"closing a watcher dropped an observed signal's default action");
}

static void reopen_before_poll(void) {
  CHECK_EQ(watch(SIGHUP, 1), 0);
  CHECK_EQ(raise(SIGHUP), 0);
  unwatch(SIGHUP, 1);
  CHECK_EQ(watch(SIGHUP, 0), 0);
  jl_process_events();
  CHECK_EQ(deliveries[SIGHUP], 0);
  unwatch(SIGHUP, 0);
  OK("reopening as observer did not turn an intercepted signal fatal");
}

static int libc_signals;

static void libc_handler(int sig) {
  CHECK_EQ(sig, SIGWINCH);
  libc_signals++;
}

static void check_no_interrupt(void) {
  JL_TRY {
    jl_wasm_loop_poll();
  }
  JL_CATCH {
    CHECK(!"ignored SIGINT interrupted Julia");
  }
}

static void libc_dispositions(void) {
  CHECK(signal(SIGHUP, SIG_IGN) == SIG_DFL);
  CHECK_EQ(watch(SIGHUP, 0), 0);
  CHECK_EQ(raise(SIGHUP), 0);
  wait_for_signal(SIGHUP, 1);
  unwatch(SIGHUP, 0);
  CHECK_EQ(raise(SIGHUP), 0);
  CHECK(signal(SIGHUP, SIG_DFL) == SIG_IGN);

  CHECK(signal(SIGWINCH, libc_handler) == SIG_DFL);
  CHECK_EQ(raise(SIGWINCH), 0);
  CHECK_EQ(libc_signals, 1);
  CHECK_EQ(watch(SIGWINCH, 0), 0);
  CHECK_EQ(raise(SIGWINCH), 0);
  wait_for_signal(SIGWINCH, 1);
  CHECK_EQ(libc_signals, 1);
  unwatch(SIGWINCH, 0);
  CHECK_EQ(raise(SIGWINCH), 0);
  CHECK_EQ(libc_signals, 2);
  CHECK(signal(SIGWINCH, SIG_DFL) == libc_handler);

  CHECK(signal(SIGINT, SIG_IGN) == SIG_DFL);
  CHECK_EQ(raise(SIGINT), 0);
  check_no_interrupt();
  CHECK_EQ(watch(SIGINT, 0), 0);
  CHECK_EQ(raise(SIGINT), 0);
  check_no_interrupt();
  wait_for_signal(SIGINT, 1);
  unwatch(SIGINT, 0);
  CHECK_EQ(raise(SIGINT), 0);
  check_no_interrupt();
  CHECK(signal(SIGINT, SIG_DFL) == SIG_IGN);
  self_interrupt();
  OK("libc dispositions survive observation and last close");
}

static void raw_signal_cb(uv_signal_t* handle, int sig) {
  (void) handle;
  (void) sig;
}

static void terminating_signal(int sig, int intercept) {
  if (!intercept) {
    uv_signal_t *handle = malloc(sizeof(*handle));
    CHECK(handle != NULL);
    CHECK_EQ(uv_signal_init(jl_io_loop, handle), 0);
    handle->data = NULL;
    CHECK_EQ(uv_signal_start(handle, raw_signal_cb, sig), 0);
  }
  CHECK_EQ(watch(sig, intercept), 0);
  CHECK_EQ(raise(sig), 0);
  if (intercept) {
    wait_for_signal(sig, 1);
    unwatch(sig, 1);
    OK("intercepted signal before last close");
    CHECK_EQ(raise(sig), 0);
    jl_wasm_loop_poll();
  } else {
    OK("raised signal with a non-intercepting watcher");
    wait_for_signal(sig, 1);
  }
  CHECK(!"expected the default signal action to terminate");
}

static void child_exit(uv_process_t* p, int64_t status, int sig) {
  CHECK_EQ(status, 0);
  CHECK_EQ(sig, 0);
  uv_close((uv_handle_t*) p, NULL);
}

static void watch_ancestor(const char* launcher) {
  uv_process_t child;
  char* args[] = { (char*) launcher, "signal-parent", NULL };
  uv_process_options_t options = { .file = launcher, .args = args, .exit_cb = child_exit };
  CHECK_EQ(watch(SIGUSR2, 1), 0);
  CHECK_EQ(uv_spawn(jl_io_loop, &child, &options), 0);
  wait_for_signal(SIGUSR2, 1);
  while (uv_loop_alive(jl_io_loop))
    jl_process_events();
  unwatch(SIGUSR2, 1);
  OK("managed child signalled its watching parent");
}

static void alloc_ready(uv_handle_t* handle, size_t suggested, uv_buf_t* buf) {
  static char byte;
  (void) handle;
  (void) suggested;
  *buf = uv_buf_init(&byte, 1);
}

static void child_ready(uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf) {
  if (nread == 0)
    return;
  CHECK_EQ(nread, 1);
  CHECK_EQ(buf->base[0], 'R');
  CHECK_EQ(uv_process_kill(stream->data, SIGUSR2), 0);
  uv_close((uv_handle_t*) stream, NULL);
}

static void watch_child(const char* launcher) {
  uv_process_t child;
  uv_pipe_t output;
  CHECK_EQ(uv_pipe_init(jl_io_loop, &output, 0), 0);
  output.data = &child;
  uv_stdio_container_t stdio[] = {
    { .flags = UV_IGNORE },
    { .flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE, .data.stream = (uv_stream_t*) &output },
    { .flags = UV_INHERIT_FD, .data.file = 2 }
  };
  char* args[] = { (char*) launcher, "watching-child", NULL };
  uv_process_options_t options = {
    .file = launcher, .args = args, .exit_cb = child_exit, .stdio_count = 3, .stdio = stdio
  };
  CHECK_EQ(uv_spawn(jl_io_loop, &child, &options), 0);
  CHECK_EQ(uv_read_start((uv_stream_t*) &output, alloc_ready, child_ready), 0);
  while (uv_loop_alive(jl_io_loop))
    jl_process_events();
  OK("parent signalled its watching managed child");
}

static void watching_child(void) {
  CHECK_EQ(watch(SIGUSR2, 1), 0);
  CHECK_EQ(putchar('R'), 'R');
  CHECK_EQ(fflush(stdout), 0);
  wait_for_signal(SIGUSR2, 1);
  unwatch(SIGUSR2, 1);
}

int main(int argc, char** argv) {
  test_init();
  libsupport_init();
  jl_options.compile_enabled = JL_OPTIONS_COMPILE_MIN;
  jl_options.handle_signals = JL_OPTIONS_HANDLE_SIGNALS_ON;
  jl_init_((jl_image_buf_t){ JL_IMAGE_KIND_NONE });
  jl_wasm_set_root_suspendable(1);
  jl_install_sigint_handler();
  jl_exit_on_sigint(0);
  if (argc == 1) {
    self_signals();
  } else if (argc == 2 && !strcmp(argv[1], "open-exit")) {
    exit_with_open_watcher();
    return 0;
  } else if (argc == 2 && !strcmp(argv[1], "close-before-poll")) {
    close_before_poll();
  } else if (argc == 2 && !strcmp(argv[1], "reopen-before-poll")) {
    reopen_before_poll();
  } else if (argc == 2 && !strcmp(argv[1], "libc-dispositions")) {
    libc_dispositions();
  } else if (argc == 2 && !strcmp(argv[1], "callback-close")) {
    close_from_callback();
  } else if (argc == 2 && !strcmp(argv[1], "terminal")) {
    terminal_signals();
  } else if (argc == 2 && !strcmp(argv[1], "ancestor")) {
    watch_ancestor(argv[0]);
  } else if (argc == 2 && !strcmp(argv[1], "managed-child")) {
    watch_child(argv[0]);
  } else if (argc == 2 && !strcmp(argv[1], "watching-child")) {
    watching_child();
  } else if (argc == 2 && !strcmp(argv[1], "signal-parent")) {
    CHECK_EQ(uv_kill(uv_os_getppid(), SIGUSR2), 0);
  } else {
    CHECK_EQ(argc, 3);
    CHECK(!strcmp(argv[1], "observe") || !strcmp(argv[1], "intercept"));
    CHECK(!strcmp(argv[2], "hup") || !strcmp(argv[2], "term"));
    terminating_signal(!strcmp(argv[2], "hup") ? SIGHUP : SIGTERM, !strcmp(argv[1], "intercept"));
  }
  jl_process_events();
  return 0;
}
