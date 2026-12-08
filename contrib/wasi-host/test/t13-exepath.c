/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* Run through launcher.sh: uv_exepath is the launcher (TEST_LAUNCHER), and
 * starting it starts this module again with the given arguments, whose
 * output, exit status and death by a signal the parent sees.
 *   t13-exepath                 the parent
 *   t13-exepath echo WORDS...   prints "echo:" and WORDS
 *   t13-exepath exit N          exits with status N
 *   t13-exepath kill            ends itself with SIGTERM (uv_kill) */

#include "check.h"
#include <signal.h>

static uv_loop_t* loop;
static char exe[1024];
static char out[1024];
static size_t outlen;
static int64_t status;
static int term_signal;

static void closed_cb(uv_handle_t* h) { (void) h; }
static void exit_cb(uv_process_t* p, int64_t st, int sig) {
  status = st;
  term_signal = sig;
  uv_close((uv_handle_t*) p, closed_cb);
}
static void alloc_cb(uv_handle_t* h, size_t size, uv_buf_t* buf) {
  (void) h; (void) size;
  *buf = uv_buf_init(out + outlen, (unsigned) (sizeof(out) - 1 - outlen));
}
static void read_cb(uv_stream_t* s, ssize_t n, const uv_buf_t* buf) {
  (void) buf;
  if (n > 0) outlen += n;
  if (n < 0) uv_close((uv_handle_t*) s, closed_cb);
}

static void run_self(char** args) {
  uv_process_t proc;
  uv_pipe_t pout;
  uv_process_options_t o;
  uv_stdio_container_t stdio[3];

  memset(&o, 0, sizeof(o));
  outlen = 0;
  status = -1;
  term_signal = -1;
  CHECK_EQ(uv_pipe_init(loop, &pout, 0), 0);
  stdio[0].flags = UV_IGNORE;
  stdio[1].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
  stdio[1].data.stream = (uv_stream_t*) &pout;
  stdio[2].flags = UV_INHERIT_FD;
  stdio[2].data.file = 2;
  o.file = exe;
  o.args = args;
  o.stdio = stdio;
  o.stdio_count = 3;
  o.exit_cb = exit_cb;
  CHECK_EQ(uv_spawn(loop, &proc, &o), 0);
  CHECK_EQ(uv_read_start((uv_stream_t*) &pout, alloc_cb, read_cb), 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  out[outlen] = 0;
}

static int child(int argc, char** argv) {
  int i;
  if (strcmp(argv[1], "echo") == 0) {
    printf("echo:");
    for (i = 2; i < argc; i++)
      printf(" %s", argv[i]);
    printf("\n");
    return 0;
  }
  if (strcmp(argv[1], "exit") == 0)
    return atoi(argv[2]);
  if (strcmp(argv[1], "kill") == 0) {
    fflush(stdout);
    CHECK_EQ(uv_kill(uv_os_getpid(), SIGTERM), 0);
    uv_sleep(5000);
    return 3;
  }
  return 4;
}

int main(int argc, char** argv) {
  size_t size = sizeof(exe);
  const char* want;

  test_init();
  loop = uv_default_loop();
  CHECK_EQ(uv_exepath(exe, &size), 0);
  if (argc > 1)
    return child(argc, argv);

  want = getenv("TEST_LAUNCHER");
  CHECK(want != NULL);
  CHECK(strcmp(exe, want) == 0);
  CHECK(strcmp(argv[0], want) == 0);
  CHECK_EQ(size, strlen(want));
  OK("uv_exepath is the launcher");

  {
    char* args[] = { exe, "echo", "a b", "c", NULL };
    run_self(args);
    CHECK_EQ(status, 0);
    CHECK_EQ(term_signal, 0);
    CHECK(strcmp(out, "echo: a b c\n") == 0);
  }
  OK("the launcher started again: output");
  {
    char* args[] = { exe, "exit", "7", NULL };
    run_self(args);
    CHECK_EQ(status, 7);
    CHECK_EQ(term_signal, 0);
  }
  OK("the launcher started again: exit status");
  {
    char* args[] = { exe, "kill", NULL };
    run_self(args);
    CHECK_EQ(term_signal, SIGTERM);
  }
  OK("the launcher started again: death by a signal");
  return 0;
}
