/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* Interrupts from the host: the export `interrupt` is called while the
 * module waits in uv_run. Prints "waiting" when it is about to wait.
 *   respond   the next loop iteration sees the interrupt and ends the loop
 *   ignore    counts interrupts and goes on waiting
 *   busy      computes without waiting, forever
 *   raw       as respond, with the terminal (standard input) in raw mode
 *   rawread   reads standard input in raw mode: the interrupt character is
 *             data, and `interrupt` must not be called */

#include "check.h"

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

static void check_cb(uv_check_t* c) {
  (void) c;
  if (interrupts == 0)
    return;
  say("interrupted");
  uv_close((uv_handle_t*) &timer, NULL);
  uv_close((uv_handle_t*) &check, NULL);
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
