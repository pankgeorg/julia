/* This file is a part of Julia. License is MIT: https://julialang.org/license */

#include "check.h"

enum { CHUNK = 65536 };
typedef enum { OUT, ERR, ALTERNATE, SHARED } output_t;
typedef enum { PROMPT, SLOW, AFTER_EXIT, TIMER } read_mode_t;

static const char* const outputs[] = {"stdout", "stderr", "interleaved", "shared"};
static const char* const modes[] = {"prompt", "slow", "after-exit", "timer"};

typedef struct {
  uv_pipe_t pipe;
  uv_timer_t resume;
  size_t received, expected, size;
  int fd, marked;
  char buf[CHUNK];
} reader_t;

static uv_loop_t* loop;
static const char* self;
static read_mode_t mode;
static reader_t readers[2];
static int nreaders, exited, blocked, ticks, timer_gate;
static uv_timer_t timer;
static uv_pipe_t ready_pipe;

static char byte_at(size_t pos, size_t size, int fd) {
  size_t offset = pos % size;
  return (char) ((offset % 251) ^ ((offset / 251) % 241) ^ (fd * 19) ^ (pos / size));
}

static int writer(size_t size, output_t output, const char* control) {
  char* data = malloc(size);
  int first = output == ERR ? 2 : 1;
  int count = output == ALTERNATE ? 4 : 1;

  CHECK(data != NULL);
  if (control != NULL && strcmp(control, "timer") == 0) {
    char go;
    CHECK_EQ(write(first, "t", 1), 1);
    if (output == ALTERNATE)
      CHECK_EQ(write(2, "t", 1), 1);
    CHECK_EQ(read(0, &go, 1), 1);
    CHECK_EQ(go, 't');
  }
  for (int i = 0; i < count; i++) {
    int fd = first + i % 2;
    for (size_t j = 0; j < size; j++)
      data[j] = byte_at((i / 2) * size + j, size, fd);
    if (i == 0 && control != NULL && strcmp(control, "ready") == 0)
      CHECK_EQ(write(3, "r", 1), 1);
    CHECK_EQ(write(fd, data, size), size);
  }
  free(data);
  return 0;
}

static void alloc_cb(uv_handle_t* h, size_t suggested, uv_buf_t* buf) {
  reader_t* r = h->data;
  *buf = uv_buf_init(r->buf, mode == SLOW ? CHUNK / 2 : CHUNK);
}

static void read_cb(uv_stream_t* stream, ssize_t n, const uv_buf_t* buf);

static void read_start(reader_t* r) {
  CHECK_EQ(uv_read_start((uv_stream_t*) &r->pipe, alloc_cb, read_cb), 0);
}

static void start_readers(void) {
  for (int i = 0; i < nreaders; i++)
    read_start(&readers[i]);
}

static void resume_cb(uv_timer_t* t) {
  read_start(t->data);
}

static void read_cb(uv_stream_t* stream, ssize_t n, const uv_buf_t* buf) {
  reader_t* r = stream->data;
  if (n < 0) {
    CHECK_EQ(n, UV_EOF);
    CHECK_EQ(r->received, r->expected);
    uv_close((uv_handle_t*) stream, NULL);
    uv_close((uv_handle_t*) &r->resume, NULL);
  } else if (n > 0) {
    const char* data = buf->base;
    if (mode == TIMER && !r->marked) {
      CHECK(r->expected > 0);
      CHECK_EQ(*data++, 't');
      r->marked = 1;
      n--;
    }
    CHECK(r->received + n <= r->expected);
    for (ssize_t i = 0; i < n; i++) {
      if (data[i] != byte_at(r->received + i, r->size, r->fd)) {
        fprintf(stderr, "FAIL fd %d differs at byte %zu\n", r->fd, r->received + i);
        exit(1);
      }
    }
    r->received += n;
    if (mode == SLOW) {
      CHECK_EQ(uv_read_stop(stream), 0);
      CHECK_EQ(uv_timer_start(&r->resume, resume_cb, 1, 0), 0);
    }
  }
}

static void exit_cb(uv_process_t* p, int64_t status, int signal) {
  CHECK_EQ(signal, 0);
  CHECK_EQ(status, 0);
  exited = 1;
  if (mode == AFTER_EXIT && !blocked)
    start_readers();
  uv_close((uv_handle_t*) p, NULL);
}

static void tick_cb(uv_timer_t* t) {
  for (int i = 0; i < nreaders; i++) {
    reader_t* r = &readers[i];
    if (r->expected == 0)
      continue;
    if (!r->marked)
      return;
    CHECK(uv_is_active((uv_handle_t*) &r->pipe));
    CHECK(r->received < r->expected);
  }
  if (++ticks == 2) {
    CHECK_EQ(write(timer_gate, "t", 1), 1);
    CHECK_EQ(close(timer_gate), 0);
    CHECK_EQ(uv_timer_stop(t), 0);
  }
}

static void blocked_cb(uv_timer_t* t) {
  CHECK(!exited);
  for (int i = 0; i < nreaders; i++)
    CHECK_EQ(readers[i].received, 0);
  blocked = 1;
  start_readers();
}

static void ready_alloc(uv_handle_t* h, size_t suggested, uv_buf_t* buf) {
  static char marker;
  *buf = uv_buf_init(&marker, 1);
}

static void ready_cb(uv_stream_t* s, ssize_t n, const uv_buf_t* buf) {
  if (n == 0)
    return;
  CHECK_EQ(n, 1);
  CHECK_EQ(buf->base[0], 'r');
  uv_close((uv_handle_t*) s, NULL);
  CHECK_EQ(uv_timer_start(&timer, blocked_cb, 250, 0), 0);
}

static void deadline_cb(uv_timer_t* t) {
  fprintf(stderr, "FAIL %s %s: no completion (exit=%d, stdout=%zu, stderr=%zu)\n",
          (const char*) t->data, modes[mode], exited, readers[0].received, readers[1].received);
  exit(1);
}

static void test_output(size_t size, output_t output, read_mode_t how) {
  uv_stdio_container_t stdio[4] = {0};
  uv_process_options_t opts = {0};
  uv_process_t child;
  uv_timer_t deadline;
  uv_os_fd_t fds[2], gate[2];
  /* Above the pipe capacity, waiting for exit needs a timer to start draining. */
  int expect_block = how == AFTER_EXIT && size > CHUNK;
  char amount[32], which[16], label[64];
  char* control = how == TIMER ? "timer" : expect_block ? "ready" : NULL;
  char* argv[] = {(char*) self, "write", amount, which, control, NULL};

  mode = how;
  nreaders = output == SHARED ? 1 : 2;
  exited = blocked = ticks = 0;
  snprintf(amount, sizeof(amount), "%zu", size);
  snprintf(which, sizeof(which), "%d", output);
  snprintf(label, sizeof(label), "%s %s", amount, outputs[output]);

  memset(readers, 0, sizeof(readers));
  for (int i = 0; i < nreaders; i++) {
    reader_t* r = &readers[i];
    CHECK_EQ(uv_pipe_init(loop, &r->pipe, 0), 0);
    CHECK_EQ(uv_timer_init(loop, &r->resume), 0);
    r->pipe.data = r->resume.data = r;
    r->fd = i + 1;
    r->size = size;
    if (output == ALTERNATE)
      r->expected = 2 * size;
    else if (r->fd == (output == ERR ? 2 : 1))
      r->expected = size;
    stdio[i + 1].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
    stdio[i + 1].data.stream = (uv_stream_t*) &r->pipe;
  }
  if (output == SHARED) {
    CHECK_EQ(uv_pipe(fds, UV_NONBLOCK_PIPE, 0), 0);
    CHECK_EQ(uv_pipe_open(&readers[0].pipe, fds[0]), 0);
    stdio[1].flags = stdio[2].flags = UV_INHERIT_FD;
    stdio[1].data.file = stdio[2].data.file = fds[1];
  }
  if (expect_block) {
    CHECK_EQ(uv_pipe_init(loop, &ready_pipe, 0), 0);
    stdio[3].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
    stdio[3].data.stream = (uv_stream_t*) &ready_pipe;
  }
  if (how == TIMER) {
    CHECK_EQ(uv_pipe(gate, 0, 0), 0);
    stdio[0].flags = UV_INHERIT_FD;
    stdio[0].data.file = gate[0];
    timer_gate = gate[1];
  }
  opts.file = self;
  opts.args = argv;
  opts.stdio = stdio;
  opts.stdio_count = expect_block ? 4 : 3;
  opts.exit_cb = exit_cb;
  CHECK_EQ(uv_spawn(loop, &child, &opts), 0);
  if (output == SHARED)
    CHECK_EQ(close(fds[1]), 0);
  if (how == TIMER)
    CHECK_EQ(close(gate[0]), 0);

  CHECK_EQ(uv_timer_init(loop, &timer), 0);
  if (how != TIMER)
    uv_unref((uv_handle_t*) &timer);
  if (expect_block)
    CHECK_EQ(uv_read_start((uv_stream_t*) &ready_pipe, ready_alloc, ready_cb), 0);
  if (how == TIMER)
    CHECK_EQ(uv_timer_start(&timer, tick_cb, 20, 20), 0);
  if (how != AFTER_EXIT)
    start_readers();

  CHECK_EQ(uv_timer_init(loop, &deadline), 0);
  deadline.data = label;
  CHECK_EQ(uv_timer_start(&deadline, deadline_cb, 20000, 0), 0);
  uv_unref((uv_handle_t*) &deadline);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK(exited);
  CHECK_EQ(blocked, expect_block);
  if (how == TIMER)
    CHECK_EQ(ticks, 2);
  for (int i = 0; i < nreaders; i++)
    CHECK_EQ(readers[i].received, readers[i].expected);
  uv_close((uv_handle_t*) &timer, NULL);
  uv_close((uv_handle_t*) &deadline, NULL);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  printf("ok %s %s%s\n", label, modes[how],
         how == AFTER_EXIT ? (blocked ? " (blocked, then drained)" : " (exited before read)") : "");
}

int main(int argc, char** argv) {
  static const size_t sizes[] = {CHUNK, 1000000, 1100000, 16000000};

  test_init();
  if (argc > 1 && strcmp(argv[1], "write") == 0) {
    CHECK(argc == 4 || argc == 5);
    return writer(strtoul(argv[2], NULL, 10), atoi(argv[3]), argv[4]);
  }

  self = argv[0];
  loop = uv_default_loop();
  if (argc == 1) {
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
      for (output_t output = OUT; output <= ALTERNATE; output++)
        for (read_mode_t how = PROMPT; how <= TIMER; how++)
          test_output(sizes[i], output, how);
  } else {
    CHECK(argc == 2 && strcmp(argv[1], "shared") == 0);
  }
  test_output(1100000, SHARED, SLOW);
  CHECK_EQ(uv_loop_close(loop), 0);
  return 0;
}
