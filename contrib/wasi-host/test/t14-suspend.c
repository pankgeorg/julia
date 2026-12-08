/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* The preview1 imports that may wait (fd_read, sock_recv, poll_oneoff),
 * reached through the C library. main (a suspendable entry) waits in each
 * for standard input, which suspend-driver.mjs feeds slowly. The exports
 * are called by the driver from plain (not suspendable) and suspendable
 * calls: those that need not wait must not suspend, and those that must
 * wait fail where the caller cannot be suspended. */

#include "check.h"
#include <poll.h>
#include <sys/socket.h>
#include <time.h>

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
