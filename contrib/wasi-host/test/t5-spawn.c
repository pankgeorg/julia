/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* uv_spawn: stdio pipes both ways, inherited descriptors, environment and
 * working directory, exit status, termination by uv_process_kill, a missing
 * program, and the loader starting this module again as a child (what
 * Base.julia_cmd() needs). The last case reads the loader's command from
 * the environment: WASI_TEST_NODE (node) and WASI_TEST_LOADER (run.mjs). */

#include "check.h"

static uv_loop_t* loop;

typedef struct {
  uv_process_t proc;
  uv_pipe_t in, out;
  uv_write_t wreq;
  uv_shutdown_t sreq;
  char buf[4096];
  size_t len;
  int64_t status;
  int signal;
  int exited;
  int closed;
} child_t;

static void closed_cb(uv_handle_t* h) { ((child_t*) h->data)->closed++; }

static void exit_cb(uv_process_t* p, int64_t status, int signal) {
  child_t* c = p->data;
  c->status = status;
  c->signal = signal;
  c->exited = 1;
  uv_close((uv_handle_t*) p, closed_cb);
}

static void alloc_cb(uv_handle_t* h, size_t size, uv_buf_t* buf) {
  child_t* c = h->data;
  *buf = uv_buf_init(c->buf + c->len, sizeof(c->buf) - 1 - c->len);
}

static void read_cb(uv_stream_t* s, ssize_t n, const uv_buf_t* buf) {
  child_t* c = s->data;
  if (n == UV_EOF) {
    uv_close((uv_handle_t*) s, closed_cb);
    return;
  }
  CHECK(n >= 0);
  c->len += n;
  c->buf[c->len] = '\0';
}

static void child_init(child_t* c) {
  memset(c, 0, sizeof(*c));
  c->proc.data = c->in.data = c->out.data = c;
  CHECK_EQ(uv_pipe_init(loop, &c->in, 0), 0);
  CHECK_EQ(uv_pipe_init(loop, &c->out, 0), 0);
}

/* Runs argv with stdin and stdout as pipes (input written then closed),
 * stderr inherited. Returns uv_spawn's result. */
static int run(child_t* c, char** argv, char** env, const char* cwd, const char* input) {
  uv_process_options_t o;
  uv_stdio_container_t stdio[3];
  int r;

  child_init(c);
  memset(&o, 0, sizeof(o));
  o.file = argv[0];
  o.args = argv;
  o.env = env;
  o.cwd = cwd;
  o.exit_cb = exit_cb;
  stdio[0].flags = UV_CREATE_PIPE | UV_READABLE_PIPE;
  stdio[0].data.stream = (uv_stream_t*) &c->in;
  stdio[1].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
  stdio[1].data.stream = (uv_stream_t*) &c->out;
  stdio[2].flags = UV_INHERIT_FD;
  stdio[2].data.file = 2;
  o.stdio = stdio;
  o.stdio_count = 3;
  r = uv_spawn(loop, &c->proc, &o);
  if (r != 0) {
    uv_close((uv_handle_t*) &c->proc, NULL);
    uv_close((uv_handle_t*) &c->in, NULL);
    uv_close((uv_handle_t*) &c->out, NULL);
    uv_run(loop, UV_RUN_DEFAULT);
    return r;
  }
  CHECK(c->proc.pid > 0);
  CHECK_EQ(uv_read_start((uv_stream_t*) &c->out, alloc_cb, read_cb), 0);
  if (input != NULL) {
    uv_buf_t b = uv_buf_init((char*) input, strlen(input));
    CHECK_EQ(uv_write(&c->wreq, (uv_stream_t*) &c->in, &b, 1, NULL), 0);
  }
  uv_close((uv_handle_t*) &c->in, closed_cb);
  return 0;
}

static void test_echo(void) {
  child_t c;
  char* argv[] = { "echo", "hello", "from", "a", "child", NULL };

  CHECK_EQ(run(&c, argv, NULL, NULL, NULL), 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK(strcmp(c.buf, "hello from a child\n") == 0);
  CHECK_EQ(c.status, 0);
  CHECK_EQ(c.signal, 0);
  CHECK_EQ(c.closed, 3);
  OK("spawn with a stdout pipe, PATH lookup, exit 0");
}

static void test_cat(void) {
  child_t c;
  char* argv[] = { "sh", "-c", "cat; exit 3", NULL };

  CHECK_EQ(run(&c, argv, NULL, NULL, "through stdin and back\n"), 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK(strcmp(c.buf, "through stdin and back\n") == 0);
  CHECK_EQ(c.status, 3);
  OK("stdin pipe to the child, EOF when closed, exit status 3");
}

static void test_env_cwd(void) {
  child_t c;
  char* argv[] = { "/bin/sh", "-c", "echo \"$W3VAR\"; pwd", NULL };
  char* env[] = { "W3VAR=set by the parent", "PATH=/usr/bin:/bin", NULL };

  CHECK_EQ(run(&c, argv, env, "/tmp", NULL), 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK(strcmp(c.buf, "set by the parent\n/tmp\n") == 0);
  OK("environment and working directory");
}

static void test_inherited_env_cwd(void) {
  static const char set[] = "set in the module\n";
  child_t c;
  char* argv[] = { "/bin/sh", "-c", "echo \"$W3INHERIT\"; pwd", NULL };
  char cwd[1024];
  size_t n = sizeof(cwd);

  CHECK_EQ(setenv("W3INHERIT", "set in the module", 1), 0);
  CHECK_EQ(uv_cwd(cwd, &n), 0);
  CHECK_EQ(run(&c, argv, NULL, NULL, NULL), 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK(strncmp(c.buf, set, sizeof(set) - 1) == 0);
  CHECK(strncmp(c.buf + sizeof(set) - 1, cwd, n) == 0 &&
        c.buf[sizeof(set) - 1 + n] == '\n');
  OK("the child inherits the module's environment and working directory");
}

static void kill_timer_cb(uv_timer_t* t) {
  child_t* c = t->data;
  CHECK_EQ(uv_process_kill(&c->proc, SIGTERM), 0);
  uv_close((uv_handle_t*) t, NULL);
}

static void test_kill(void) {
  child_t c;
  uv_timer_t t;
  char* argv[] = { "sleep", "30", NULL };

  CHECK_EQ(run(&c, argv, NULL, NULL, NULL), 0);
  CHECK_EQ(uv_kill(c.proc.pid, 0), 0);
  uv_timer_init(loop, &t);
  t.data = &c;
  uv_timer_start(&t, kill_timer_cb, 100, 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(c.signal, SIGTERM);
  CHECK_EQ(c.status, 0);
  OK("uv_process_kill(SIGTERM) is reported as the term signal");
}

static void test_missing(void) {
  child_t c;
  char* argv[] = { "/nonexistent/program", NULL };

  CHECK_EQ(run(&c, argv, NULL, NULL, NULL), UV_ENOENT);
  CHECK_EQ(c.exited, 0);
  OK("a missing program fails with UV_ENOENT");
}

static void test_inherit(void) {
  uv_process_options_t o;
  uv_stdio_container_t stdio[3];
  uv_process_t p;
  child_t c;
  char* argv[] = { "sh", "-c", "echo '   (child wrote this on the inherited stdout)'", NULL };

  memset(&c, 0, sizeof(c));
  memset(&o, 0, sizeof(o));
  p.data = &c;
  o.file = argv[0];
  o.args = argv;
  o.exit_cb = exit_cb;
  stdio[0].flags = UV_IGNORE;
  stdio[1].flags = UV_INHERIT_FD;
  stdio[1].data.file = 1;
  stdio[2].flags = UV_INHERIT_FD;
  stdio[2].data.file = 2;
  o.stdio = stdio;
  o.stdio_count = 3;
  fflush(stdout);
  CHECK_EQ(uv_spawn(loop, &p, &o), 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK(c.exited);
  CHECK_EQ(c.status, 0);
  OK("inherited stdout and stderr, ignored stdin");
}

static size_t shared_bytes[2];
static int close_shared_reader;

static void shared_alloc_cb(uv_handle_t* h, size_t size, uv_buf_t* buf) {
  child_t* c = h->data;
  *buf = uv_buf_init(c->buf, sizeof(c->buf));
}

static void shared_read_cb(uv_stream_t* s, ssize_t n, const uv_buf_t* buf) {
  if (n == UV_EOF) {
    uv_close((uv_handle_t*) s, closed_cb);
    return;
  }
  CHECK(n >= 0);
  for (ssize_t i = 0; i < n; i++) {
    char ch = buf->base[i];
    CHECK(ch == 'a' || ch == 'b');
    shared_bytes[ch - 'a']++;
  }
}

static void shared_reader_ready(uv_timer_t* t) {
  child_t* c = t->data;

  if (close_shared_reader)
    uv_close((uv_handle_t*) &c->out, closed_cb);
  else
    CHECK_EQ(uv_read_start((uv_stream_t*) &c->out, shared_alloc_cb, shared_read_cb), 0);
  uv_close((uv_handle_t*) t, NULL);
}

static void test_shared_output(const char* node, int close_early) {
  child_t c = {0};
  uv_timer_t timer;
  uv_process_options_t o = {0};
  uv_stdio_container_t stdio[3] = {0};
  uv_os_fd_t fds[2];
  char* argv[] = { (char*) node, "-e",
    "process.stdout.write(Buffer.alloc(262144, 'a'));"
    "process.stderr.write(Buffer.alloc(262144, 'b'));", NULL };

  CHECK_EQ(uv_pipe(fds, UV_NONBLOCK_PIPE, UV_NONBLOCK_PIPE), 0);
  CHECK_EQ(uv_pipe_init(loop, &c.out, 0), 0);
  CHECK_EQ(uv_pipe_open(&c.out, fds[0]), 0);
  c.proc.data = c.out.data = timer.data = &c;
  o.file = argv[0];
  o.args = argv;
  o.exit_cb = exit_cb;
  stdio[0].flags = UV_IGNORE;
  stdio[1].flags = stdio[2].flags = UV_INHERIT_FD;
  stdio[1].data.file = stdio[2].data.file = fds[1];
  o.stdio = stdio;
  o.stdio_count = 3;
  CHECK_EQ(uv_spawn(loop, &c.proc, &o), 0);
  CHECK_EQ(close(fds[1]), 0);

  close_shared_reader = close_early;
  shared_bytes[0] = shared_bytes[1] = 0;
  CHECK_EQ(uv_timer_init(loop, &timer), 0);
  // Give the child time to fill the pipe before reading or closing it.
  CHECK_EQ(uv_timer_start(&timer, shared_reader_ready, 250, 0), 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(c.closed, 2);
  CHECK_EQ(c.exited, 1);
  if (close_early) {
    /* As with a pipe whose reader is gone: the writer's next write fails,
     * and Node, which ignores SIGPIPE, exits 1 on the unhandled EPIPE. */
    CHECK_EQ(c.signal, 0);
    CHECK_EQ(c.status, 1);
    OK("child's writes fail, and it exits, when the shared output reader closes early");
  } else {
    CHECK_EQ(c.status, 0);
    CHECK_EQ(c.signal, 0);
    CHECK_EQ(shared_bytes[0], 262144);
    CHECK_EQ(shared_bytes[1], 262144);
    OK("shared stdout and stderr drain to EOF");
  }
}

static void test_self(const char* self) {
  child_t c;
  const char* node = getenv("WASI_TEST_NODE");
  const char* host = getenv("WASI_TEST_LOADER");
  char* argv[] = { (char*) node, (char*) host, (char*) self, "child", NULL };

  if (node == NULL || host == NULL) {
    printf("   (WASI_TEST_NODE/WASI_TEST_LOADER not set: loader self-spawn skipped)\n");
    return;
  }
  CHECK_EQ(run(&c, argv, NULL, NULL, "question\n"), 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK(strcmp(c.buf, "child module read: question\n") == 0);
  CHECK_EQ(c.status, 7);
  OK("the loader runs this module as a child (stdio pipes, exit status)");
}

/* As the child of test_self: echo a line from stdin, exit 7. */
static int child_main(void) {
  char line[256];
  if (fgets(line, sizeof(line), stdin) == NULL)
    return 1;
  printf("child module read: %s", line);
  return 7;
}

int main(int argc, char** argv) {
  if (argc == 2 && strcmp(argv[1], "child") == 0)
    return child_main();
  test_init();
  loop = uv_default_loop();
  test_echo();
  test_cat();
  test_env_cwd();
  test_inherited_env_cwd();
  test_kill();
  test_missing();
  test_inherit();
  const char* node = getenv("WASI_TEST_NODE");
  if (node != NULL) {
    test_shared_output(node, 0);
    test_shared_output(node, 1);
  }
  test_self(argv[0]);
  CHECK_EQ(uv_loop_close(loop), 0);
  printf("pass t5-spawn (%d-bit pointers)\n", (int) (8 * sizeof(void*)));
  return 0;
}
