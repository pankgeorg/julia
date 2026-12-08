/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* Interrupts from the host: the export `interrupt` is called while the
 * module waits in uv_run, or at its next wait. Prints "waiting" when it is
 * about to wait.
 *   respond      the next loop iteration sees the interrupt and ends the
 *                loop
 *   ignore       counts interrupts and goes on waiting
 *   busy         computes without waiting, forever
 *   yield        computes, letting the host run every millisecond (wait
 *                with deadline 0), until it sees an interrupt
 *   yieldignore  the same, ignoring interrupts
 *   read, poll   a preview1 read of standard input (a pipe nobody writes)
 *                or poll of a pipe nobody writes ends with EINTR
 *   flood        writes more to standard output than its reader takes
 *                (it takes nothing), then waits; says "waiting" on
 *                standard error
 *   raw          as respond, with the terminal (standard input) in raw
 *                mode; the interrupt character is then not input
 *   rawread      reads standard input in raw mode: the interrupt character
 *                is data, and `interrupt` must not be called */

#include "check.h"
#include <errno.h>
#include <poll.h>
#include "wasi-host.h"

static uv_loop_t* loop;
static volatile int interrupts;
static uv_timer_t timer;
static uv_check_t check;
static uv_tty_t tty;
static int raw;

__attribute__((export_name("interrupt"))) void interrupt(void) {
  interrupts++;
}

static void say(const char* s) {
  if (raw) {
    char line[128];
    snprintf(line, sizeof(line), "%s\r\n", s);
    CHECK_EQ(write(1, line, strlen(line)), (long) strlen(line));
  } else {
    printf("%s\n", s);
    fflush(stdout);
  }
}

static void timer_cb(uv_timer_t* t) { (void) t; say("timed out"); exit(2); }

static uv_timer_t settle;

static void left_cb(uv_stream_t* s, ssize_t n, const uv_buf_t* buf) {
  (void) s;
  if (n > 0 && memchr(buf->base, 3, (size_t) n) != NULL) {
    say("the interrupt character was also input");
    exit(3);
  }
}

static void settle_cb(uv_timer_t* t) {
  uv_read_stop((uv_stream_t*) &tty);
  uv_close((uv_handle_t*) t, NULL);
}

static void alloc_cb(uv_handle_t* h, size_t size, uv_buf_t* buf);
static void ignore_cb(uv_check_t* c);

static void check_cb(uv_check_t* c) {
  (void) c;
  if (interrupts == 0)
    return;
  say("interrupted");
  uv_close((uv_handle_t*) &timer, NULL);
  uv_close((uv_handle_t*) &check, NULL);
  if (raw) {
    /* Whatever input arrives in the next 300 ms must not hold ^C. */
    CHECK_EQ(uv_read_start((uv_stream_t*) &tty, alloc_cb, left_cb), 0);
    CHECK_EQ(uv_timer_init(loop, &settle), 0);
    CHECK_EQ(uv_timer_start(&settle, settle_cb, 300, 0), 0);
  }
}

/* Computes for 20 s at most, letting the host run every millisecond as a
 * scheduler would: wait with deadline 0 and a token naming no operation. */
static int compute(int respond) {
  uv__wasi_event_t ev[4];
  uint64_t start = uv_hrtime(), last = start;
  volatile unsigned long spin = 0;
  int seen = 0;

  say("waiting");
  while (uv_hrtime() - start < 20000000000ull) {
    spin++;
    if (uv_hrtime() - last < 1000000)
      continue;
    CHECK_EQ(uv__wasi_host_wait_import(0, ev, 4, UINT64_MAX), 0);
    last = uv_hrtime();
    if (interrupts != seen) {
      seen = interrupts;
      if (respond) {
        say("interrupted while computing");
        return 0;
      }
      say("ignored an interrupt while computing");
    }
  }
  say("timed out");
  return 2;
}

static int blocked(int use_poll) {
  uv_os_fd_t p[2];
  char c;
  struct pollfd pfd;

  CHECK_EQ(uv_pipe(p, 0, 0), 0);
  say("waiting");
  errno = 0;
  if (use_poll) {
    pfd.fd = p[0];
    pfd.events = POLLIN;
    pfd.revents = 0;
    CHECK_EQ(poll(&pfd, 1, 20000), -1);
  } else {
    CHECK_EQ(read(0, &c, 1), -1);
  }
  CHECK_EQ(errno, EINTR);
  CHECK_EQ(interrupts, 1);
  say(use_poll ? "poll: EINTR" : "read: EINTR");
  return 0;
}

static int flood(void) {
  static char block[65536];
  int i;

  memset(block, 'x', sizeof(block));
  for (i = 0; i < 64; i++)
    CHECK_EQ(write(1, block, sizeof(block)), (long) sizeof(block));
  CHECK_EQ(write(2, "waiting\n", 8), 8);
  CHECK_EQ(uv_check_start(&check, ignore_cb), 0);
  return uv_run(loop, UV_RUN_DEFAULT);
}

static void ignore_cb(uv_check_t* c) {
  static int seen;
  (void) c;
  if (interrupts != seen) {
    seen = interrupts;
    say("ignored an interrupt; waiting");
  }
}

static void alloc_cb(uv_handle_t* h, size_t size, uv_buf_t* buf) {
  static char b[64];
  (void) h; (void) size;
  *buf = uv_buf_init(b, sizeof(b));
}

static void read_cb(uv_stream_t* s, ssize_t n, const uv_buf_t* buf) {
  if (n <= 0)
    return;
  if (buf->base[0] == 3) {
    say(interrupts == 0 ? "read the interrupt character" : "interrupt was called");
    CHECK_EQ(uv_tty_set_mode(&tty, UV_TTY_MODE_NORMAL), 0);
    raw = 0;
    uv_close((uv_handle_t*) s, NULL);
    uv_close((uv_handle_t*) &timer, NULL);
  }
}

int main(int argc, char** argv) {
  const char* mode;
  volatile unsigned long spin = 0;

  test_init();
  CHECK(argc == 2);
  mode = argv[1];
  loop = uv_default_loop();
  CHECK_EQ(uv_timer_init(loop, &timer), 0);
  CHECK_EQ(uv_timer_start(&timer, timer_cb, 20000, 0), 0);
  CHECK_EQ(uv_check_init(loop, &check), 0);

  if (strcmp(mode, "busy") == 0) {
    say("waiting");
    for (;;)
      spin++;
  }
  if (strcmp(mode, "yield") == 0 || strcmp(mode, "yieldignore") == 0)
    return compute(strcmp(mode, "yield") == 0);
  if (strcmp(mode, "read") == 0 || strcmp(mode, "poll") == 0)
    return blocked(strcmp(mode, "poll") == 0);
  if (strcmp(mode, "flood") == 0)
    return flood();
  if (strcmp(mode, "raw") == 0 || strcmp(mode, "rawread") == 0) {
    CHECK_EQ(uv_tty_init(loop, &tty, 0, 1), 0);
    CHECK_EQ(uv_tty_set_mode(&tty, UV_TTY_MODE_RAW), 0);
    raw = 1;
  }
  if (strcmp(mode, "rawread") == 0) {
    uv_close((uv_handle_t*) &check, NULL);
    CHECK_EQ(uv_read_start((uv_stream_t*) &tty, alloc_cb, read_cb), 0);
  } else {
    CHECK_EQ(uv_check_start(&check, strcmp(mode, "ignore") == 0 ? ignore_cb : check_cb), 0);
    CHECK(strcmp(mode, "respond") == 0 || strcmp(mode, "ignore") == 0 || strcmp(mode, "raw") == 0);
  }
  say("waiting");
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  if (raw) {
    CHECK_EQ(uv_tty_set_mode(&tty, UV_TTY_MODE_NORMAL), 0);
    raw = 0;
    uv_close((uv_handle_t*) &tty, NULL);
    uv_run(loop, UV_RUN_DEFAULT);
  }
  say("done");
  return 0;
}
