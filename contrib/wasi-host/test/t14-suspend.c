/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* The preview1 imports that may wait (fd_read, sock_recv, poll_oneoff),
 * reached through the C library. main (a suspendable entry) waits in each
 * for standard input, which suspend-driver.mjs feeds slowly. The exports
 * are called by the driver from plain (not suspendable) and suspendable
 * calls: those that need not wait must not suspend, and those that must
 * wait fail where the caller cannot be suspended. Then two executions at
 * once: one suspended in a preview1 read while another moves the stack
 * pointer and suspends in turn, and one blocked in a loop poll while
 * another yields and takes events (it must get none of the loop's). Linked
 * with __stack_pointer exported. */

#include "check.h"
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include "wasi-host.h"

extern void* __attribute__((address_space(1))) __stack_pointer;

/* preview1's fd_read itself, not the C library's read(), whose epilogue
 * would set the stack pointer again before the caller could look. */
#ifdef __wasm64__
#define PREVIEW1_NAME(n) n "_wasm64"
#else
#define PREVIEW1_NAME(n) n
#endif
__attribute__((import_module("wasi_snapshot_preview1"), import_name(PREVIEW1_NAME("fd_read"))))
int32_t raw_fd_read(int32_t fd, const __wasi_iovec_t* iovs, size_t count, size_t* nread);

static uv_os_fd_t ready[2], empty[2];
static char buf[64];

/* A pipe holding one byte, and one holding none (its write end open). */
static void make_pipes(void) {
  CHECK_EQ(uv_pipe(ready, 0, 0), 0);
  CHECK_EQ(uv_pipe(empty, 0, 0), 0);
}
static void refill(void) { CHECK_EQ(write(ready[1], "x", 1), 1); }

__attribute__((export_name("read_ready"))) int read_ready(void) {
  refill();
  return (int) read(ready[0], buf, sizeof(buf));
}
__attribute__((export_name("recv_ready"))) int recv_ready(void) {
  refill();
  return (int) recv(ready[0], buf, sizeof(buf), 0);
}
__attribute__((export_name("poll_ready"))) int poll_ready(void) {
  struct pollfd p = { ready[0], POLLIN, 0 };
  int r;
  refill();
  r = poll(&p, 1, 1000);
  CHECK_EQ(read(ready[0], buf, sizeof(buf)), 1);
  return r == 1 && (p.revents & POLLIN) ? 1 : 0;
}
__attribute__((export_name("poll_timeout"))) int poll_timeout(void) {
  struct pollfd p = { empty[0], POLLIN, 0 };
  return poll(&p, 1, 0);
}
/* Sleeps ms milliseconds (poll_oneoff with a clock only); returns the
 * milliseconds slept. */
__attribute__((export_name("sleep_ms"))) int sleep_ms(int ms) {
  uint64_t t0 = uv_hrtime();
  struct timespec ts = { 0, ms * 1000000L };
  CHECK_EQ(nanosleep(&ts, NULL), 0);
  return (int) ((uv_hrtime() - t0) / 1000000);
}
__attribute__((export_name("read_empty"))) int read_empty(void) {
  return (int) read(empty[0], buf, sizeof(buf));
}
__attribute__((export_name("poll_empty"))) int poll_empty(void) {
  struct pollfd p = { empty[0], POLLIN, 0 };
  return poll(&p, 1, 100000);
}

/* Execution A: waits in fd_read (of `empty`) and returns 1 if the stack
 * pointer is its own again when the import returns. */
__attribute__((export_name("sp_read"))) int sp_read(void) {
  volatile char frame[256];
  __wasi_iovec_t iov;
  size_t got = 0;
  void* sp;
  void* after;
  char c;

  frame[0] = 1;
  iov.buf = (uint8_t*) &c;
  iov.buf_len = 1;
  sp = __stack_pointer;
  CHECK_EQ(raw_fd_read(empty[0], &iov, 1, &got), 0);
  after = __stack_pointer;
  if (after != sp)
    fprintf(stderr, "stack pointer %p after fd_read, was %p\n", after, sp);
  return after == sp && got == 1 && frame[0] == 1;
}
/* Execution B: moves the stack pointer down by a large frame, waits in
 * poll_oneoff (a clock), and returns 1 if it is its own again. */
__attribute__((export_name("sp_sleep"))) int sp_sleep(int ms) {
  volatile char frame[8192];
  struct timespec ts = { 0, ms * 1000000L };
  void* sp;

  frame[0] = 2;
  sp = __stack_pointer;
  CHECK_EQ(nanosleep(&ts, NULL), 0);
  return __stack_pointer == sp && frame[0] == 2;
}
__attribute__((export_name("feed"))) void feed(void) { CHECK_EQ(write(empty[1], "y", 1), 1); }

/* A loop blocked in a poll while events for it arrive. */
static uv_loop_t two;
static uv_async_t async;
static uv_getaddrinfo_t gai;
static int got_async, got_gai;
static void async_cb(uv_async_t* a) { got_async = 1; uv_close((uv_handle_t*) a, NULL); }
static void gai_cb(uv_getaddrinfo_t* r, int status, struct addrinfo* res) {
  (void) r;
  CHECK_EQ(status, 0);
  uv_freeaddrinfo(res);
  got_gai = 1;
}
/* Execution A: runs the loop until both events came; returns 1. */
__attribute__((export_name("loop_main"))) int loop_main(void) {
  CHECK_EQ(uv_loop_init(&two), 0);
  CHECK_EQ(uv_async_init(&two, &async, async_cb), 0);
  CHECK_EQ(uv_run(&two, UV_RUN_DEFAULT), 0);
  CHECK_EQ(uv_loop_close(&two), 0);
  return got_async && got_gai;
}
/* Execution B: yields to the host (wait, deadline 0) and asks for events
 * as a loop would, for ms milliseconds; after 50 ms it starts a resolution
 * on A's loop and wakes it, as another task might. Returns the loop events
 * it got. */
__attribute__((export_name("yield_loop"))) int yield_loop(int ms) {
  uv__wasi_event_t ev[8];
  uint64_t start = uv_hrtime();
  int got = 0, poked = 0, r;

  while (uv_hrtime() - start < (uint64_t) ms * 1000000) {
    if (!poked && uv_hrtime() - start > 50000000) {
      CHECK_EQ(uv_getaddrinfo(&two, &gai, gai_cb, "localhost", NULL, NULL), 0);
      CHECK_EQ(uv_async_send(&async), 0);
      poked = 1;
    }
    r = uv__wasi_host_io(UV__WASI_OP_EVENTS, NULL, 0, ev, sizeof(ev), 0);
    CHECK(r >= 0);
    got += r;
    r = uv__wasi_host_wait_import(0, ev, 8, 0);
    CHECK(r >= 0);
    got += r;
  }
  return got;
}

static void expect_line(ssize_t n, const char* want) {
  CHECK(n >= 0);
  buf[n] = 0;
  if (strcmp(buf, want) != 0) {
    fprintf(stderr, "read \"%s\", expected \"%s\"\n", buf, want);
    CHECK(0);
  }
}

int main(int argc, char** argv) {
  struct pollfd p = { 0, POLLIN, 0 };
  int ms;

  test_init();
  make_pipes();
  if (argc < 2)
    return 0;
  expect_line(read(0, buf, sizeof(buf) - 1), "one\n");
  OK("fd_read waited");
  expect_line(recv(0, buf, sizeof(buf) - 1, 0), "two\n");
  OK("sock_recv waited");
  CHECK_EQ(poll(&p, 1, 10000), 1);
  expect_line(read(0, buf, sizeof(buf) - 1), "three\n");
  OK("poll_oneoff waited for input");
  ms = sleep_ms(50);
  CHECK(ms >= 50);
  OK("poll_oneoff waited for a clock");
  return 0;
}
