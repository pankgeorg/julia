/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* Large output from a child: a child writes megabytes in one write() to a
 * pipe its parent reads promptly, late or slowly, and the parent reads all
 * of it and sees the child exit 0. The pipe is one libuv creates for the
 * child, or the write end of a raw pipe given to the child as both stdout
 * and stderr; and the same again one level down, in a child whose own
 * output goes to a file.
 *
 *   t18-output                 all checks (children are this module, argv[0])
 *   t18-output write N         writes N bytes to stdout and N to stderr,
 *                              each in one write()
 *   t18-output relay N HOW     runs `write N` on a raw pipe read HOW
 *                              (prompt, late, slow) and prints what it read */

#include "check.h"

#include <fcntl.h>

static uv_loop_t* loop;
static const char* self;

typedef struct {
  uv_pipe_t pipe;
  uv_timer_t timer;
  const char* how;
  size_t total;
  int eof;
  char buf[65536];
} reader_t;

typedef struct {
  uv_process_t proc;
  int64_t status;
  int signal;
  int exited;
} kid_t;

static void kid_exit(uv_process_t* p, int64_t status, int signal) {
  kid_t* k = p->data;
  k->status = status;
  k->signal = signal;
  k->exited = 1;
  uv_close((uv_handle_t*) p, NULL);
}

static void reader_alloc(uv_handle_t* h, size_t size, uv_buf_t* buf) {
  reader_t* r = h->data;
  /* A slow reader takes little at a time. */
  *buf = uv_buf_init(r->buf, strcmp(r->how, "slow") == 0 ? 4096 : sizeof(r->buf));
}

static void reader_read(uv_stream_t* s, ssize_t n, const uv_buf_t* buf);

static void reader_resume(uv_timer_t* t) {
  reader_t* r = t->data;
  CHECK_EQ(uv_read_start((uv_stream_t*) &r->pipe, reader_alloc, reader_read), 0);
}

static void reader_read(uv_stream_t* s, ssize_t n, const uv_buf_t* buf) {
  reader_t* r = s->data;
  if (n < 0) {
    CHECK_EQ(n, UV_EOF);
    r->eof = 1;
    uv_close((uv_handle_t*) s, NULL);
    uv_close((uv_handle_t*) &r->timer, NULL);
    return;
  }
  r->total += n;
  if (strcmp(r->how, "slow") == 0 && n > 0) {
    CHECK_EQ(uv_read_stop(s), 0);
    CHECK_EQ(uv_timer_start(&r->timer, reader_resume, 2, 0), 0);
  }
}

static void reader_init(reader_t* r, const char* how) {
  r->how = how;
  r->total = 0;
  r->eof = 0;
  r->pipe.data = r->timer.data = r;
  CHECK_EQ(uv_pipe_init(loop, &r->pipe, 0), 0);
  CHECK_EQ(uv_timer_init(loop, &r->timer), 0);
}

/* Starts reading now, or after 1.5 s when late. */
static void reader_start(reader_t* r) {
  if (strcmp(r->how, "late") == 0)
    CHECK_EQ(uv_timer_start(&r->timer, reader_resume, 1500, 0), 0);
  else
    CHECK_EQ(uv_read_start((uv_stream_t*) &r->pipe, reader_alloc, reader_read), 0);
}

static void deadline_cb(uv_timer_t* t) {
  fprintf(stderr, "FAIL %s: not done after 60 s\n", (const char*) t->data);
  exit(1);
}

static void run_until_done(const char* what) {
  uv_timer_t t;

  CHECK_EQ(uv_timer_init(loop, &t), 0);
  t.data = (void*) what;
  CHECK_EQ(uv_timer_start(&t, deadline_cb, 60000, 0), 0);
  uv_unref((uv_handle_t*) &t);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  uv_close((uv_handle_t*) &t, NULL);
  uv_run(loop, UV_RUN_DEFAULT);
}

static void spawn(kid_t* k, char** argv, uv_stdio_container_t* stdio) {
  uv_process_options_t o;

  memset(k, 0, sizeof(*k));
  memset(&o, 0, sizeof(o));
  k->proc.data = k;
  o.file = argv[0];
  o.args = argv;
  o.exit_cb = kid_exit;
  o.stdio = stdio;
  o.stdio_count = 3;
  CHECK_EQ(uv_spawn(loop, &k->proc, &o), 0);
}

/* `write N` with stdout and stderr the write end of one raw pipe, read HOW
 * here. Returns the bytes read. */
static size_t raw_pipe_child(const char* n, const char* how, kid_t* k) {
  char* argv[] = {(char*) self, "write", (char*) n, NULL};
  uv_stdio_container_t stdio[3];
  uv_os_fd_t fds[2];
  static reader_t r;

  CHECK_EQ(uv_pipe(fds, UV_NONBLOCK_PIPE, UV_NONBLOCK_PIPE), 0);
  reader_init(&r, how);
  CHECK_EQ(uv_pipe_open(&r.pipe, fds[0]), 0);
  stdio[0].flags = UV_IGNORE;
  stdio[1].flags = stdio[2].flags = UV_INHERIT_FD;
  stdio[1].data.file = stdio[2].data.file = fds[1];
  spawn(k, argv, stdio);
  CHECK_EQ(close(fds[1]), 0);
  reader_start(&r);
  run_until_done(how);
  CHECK(r.eof);
  return r.total;
}

static int write_all(int fd, const char* p, size_t n) {
  while (n > 0) {
    ssize_t w = write(fd, p, n);
    if (w < 0)
      return -1;
    p += w;
    n -= (size_t) w;
  }
  return 0;
}

static int child_main(int argc, char** argv) {
  if (strcmp(argv[1], "write") == 0 && argc == 3) {
    size_t n = strtoul(argv[2], NULL, 10);
    char* p = malloc(n);
    for (size_t i = 0; i < n; i++)
      p[i] = i % 64 == 63 ? '\n' : 'x';
    if (write_all(1, p, n) != 0 || write_all(2, p, n) != 0)
      return 2;
    return 0;
  }
  if (strcmp(argv[1], "relay") == 0 && argc == 4) {
    kid_t k;
    size_t total = raw_pipe_child(argv[2], argv[3], &k);
    printf("relayed %zu status %d signal %d\n", total, (int) k.status, k.signal);
    return 0;
  }
  fprintf(stderr, "t18-output: unknown mode %s\n", argv[1]);
  return 2;
}

/* `write N` with stdout and stderr pipes libuv creates, read HOW here. */
static void test_created_pipes(const char* how) {
  char* argv[] = {(char*) self, "write", "2097152", NULL};
  uv_stdio_container_t stdio[3];
  static reader_t out, err;
  kid_t k;

  reader_init(&out, how);
  reader_init(&err, how);
  stdio[0].flags = UV_IGNORE;
  stdio[1].flags = stdio[2].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
  stdio[1].data.stream = (uv_stream_t*) &out.pipe;
  stdio[2].data.stream = (uv_stream_t*) &err.pipe;
  spawn(&k, argv, stdio);
  reader_start(&out);
  reader_start(&err);
  run_until_done(how);
  CHECK(k.exited);
  CHECK_EQ(k.status, 0);
  CHECK_EQ(out.total, 2097152);
  CHECK_EQ(err.total, 2097152);
  printf("ok 2 MiB each on stdout and stderr in one write, read %s\n", how);
}

static void test_raw_pipe(const char* how) {
  kid_t k;
  size_t total = raw_pipe_child("2097152", how, &k);
  CHECK(k.exited);
  CHECK_EQ(k.status, 0);
  CHECK_EQ(total, 2 * 2097152);
  printf("ok 4 MiB through one raw pipe as stdout and stderr, read %s\n", how);
}

/* The middle child's own output goes to a file, as a precompiling
 * process's does when its parent logs it. */
static void test_chain(const char* how) {
  char* argv[] = {(char*) self, "relay", "1200000", (char*) how, NULL};
  uv_stdio_container_t stdio[3];
  char log[64], got[256], want[128];
  kid_t k;
  int fd;
  ssize_t n;

  snprintf(log, sizeof(log), "t18-chain-%d.txt", (int) (8 * sizeof(void*)));
  fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  CHECK(fd >= 0);
  stdio[0].flags = UV_IGNORE;
  stdio[1].flags = stdio[2].flags = UV_INHERIT_FD;
  stdio[1].data.file = stdio[2].data.file = fd;
  spawn(&k, argv, stdio);
  CHECK_EQ(close(fd), 0);
  run_until_done(how);
  CHECK(k.exited);
  CHECK_EQ(k.status, 0);
  fd = open(log, O_RDONLY);
  CHECK(fd >= 0);
  n = read(fd, got, sizeof(got) - 1);
  CHECK(n > 0);
  got[n] = '\0';
  close(fd);
  unlink(log);
  snprintf(want, sizeof(want), "relayed %d status 0 signal 0\n", 2 * 1200000);
  if (strcmp(got, want) != 0) {
    fprintf(stderr, "FAIL chain %s: the middle child wrote: %s", how, got);
    exit(1);
  }
  printf("ok a child's child writes 2.3 MB to a raw pipe read %s, the child's output in a file\n", how);
}

int main(int argc, char** argv) {
  static const char* hows[] = {"prompt", "late", "slow"};

  test_init();
  self = argv[0];
  loop = uv_default_loop();
  if (argc > 1)
    return child_main(argc, argv);
  for (int i = 0; i < 3; i++)
    test_created_pipes(hows[i]);
  for (int i = 0; i < 3; i++)
    test_raw_pipe(hows[i]);
  for (int i = 0; i < 3; i++)
    test_chain(hows[i]);
  printf("pass t18-output (%d-bit pointers)\n", (int) (8 * sizeof(void*)));
  return 0;
}
