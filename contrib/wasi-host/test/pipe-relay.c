/* This file is a part of Julia. License is MIT: https://julialang.org/license */

#include "check.h"

#include <errno.h>
#include <signal.h>

enum { CHUNK = 32768, SMALL_WRITE = 4093, BROKEN = 7 };
typedef enum {
  TWO, PARENT, THREE, SHARED, EARLY, EOF_AFTER_EXIT, TWO_READERS, BLOCKING_PARENT,
  CONCURRENT, CLOSE_INPUT, LARGE_EXIT
} topology_t;
typedef enum { PROMPT, SLOW, DELAYED } pace_t;
typedef enum { ONE, MANY } writes_t;
typedef enum { DEFAULT, IGNORE, CATCH } disposition_t;

static const size_t sizes[] = {65536, 1000000, 1100000, 16000000};
static const char* const topologies[] = {
  "two", "parent", "three", "shared", "early", "eof-after-exit", "two-readers", "blocking-parent",
  "concurrent", "close-input", "large-exit"
};
static const char* const paces[] = {"prompt", "slow", "delayed"};
static const char* const writes[] = {"one", "many"};
static const char* const dispositions[] = {"default", "ignore", "catch"};
static const char* self;
static uv_loop_t* loop;

static unsigned char byte_at(size_t pos) {
  return (pos % 251) ^ ((pos / 251) % 241) ^ ((pos / (251 * 241)) % 239);
}

static void fill(char* buf, size_t offset, size_t n) {
  for (size_t i = 0; i < n; i++)
    buf[i] = (char) byte_at(offset + i);
}

static void check_bytes(const char* buf, size_t offset, size_t n) {
  for (size_t i = 0; i < n; i++)
    if ((unsigned char) buf[i] != byte_at(offset + i)) {
      fprintf(stderr, "FAIL payload differs at byte %zu\n", offset + i);
      exit(1);
    }
}

static int caught;
static void catch_cb(uv_signal_t* handle, int signum) {
  CHECK_EQ(signum, SIGPIPE);
  caught++;
}

static int breaks_pipe(topology_t topology) {
  return topology == EARLY || topology == CLOSE_INPUT;
}

static int writer(size_t size, writes_t mode, topology_t topology, disposition_t disposition, int output) {
  size_t capacity = mode == ONE ? size : SMALL_WRITE;
  char* data = malloc(capacity);
  uv_signal_t watcher;
  CHECK(data != NULL);
#ifndef __wasi__
  if (disposition == DEFAULT)
    CHECK(signal(SIGPIPE, SIG_DFL) != SIG_ERR);
#endif
  if (disposition == IGNORE) {
#ifdef __wasi__
    CHECK_EQ(uv_wasi_signal_ignore(SIGPIPE, 1), 0);
#else
    CHECK(signal(SIGPIPE, SIG_IGN) != SIG_ERR);
#endif
  } else if (disposition == CATCH) {
    CHECK_EQ(uv_signal_init(loop, &watcher), 0);
    CHECK_EQ(uv_signal_start(&watcher, catch_cb, SIGPIPE), 0);
  }
  if (topology == CONCURRENT)
    CHECK_EQ(read(3, data, 1), 0);
  for (int fd = output; fd <= output + (topology == SHARED); fd++) {
    size_t sent = 0;
    while (sent < size) {
      size_t n = size - sent < capacity ? size - sent : capacity;
      fill(data, sent + (fd - output) * size, n);
      if (topology == CONCURRENT)
        for (size_t i = 0; i < n; i++)
          data[i] = ((unsigned char) data[i] & 127) | ((output - 1) << 7);
      ssize_t written = write(fd, data, n);
      if (breaks_pipe(topology)) {
        if (written == -1) {
          CHECK_EQ(errno, EPIPE);
          CHECK(disposition != DEFAULT);
          if (disposition == CATCH) {
            CHECK_EQ(uv_run(loop, UV_RUN_NOWAIT), 1);
            CHECK(caught > 0);
            uv_close((uv_handle_t*) &watcher, NULL);
            CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
          }
          free(data);
          return BROKEN;
        }
        CHECK(written > 0 && (size_t) written <= n);
      } else {
        CHECK_EQ(written, n);
      }
      sent += written;
    }
    /* The reader has consumed stdout before stderr can add to the same pipe. */
    if (topology == SHARED && fd == 1) {
      char ack;
      CHECK_EQ(read(3, &ack, 1), 1);
      CHECK_EQ(ack, 'a');
    }
  }
  CHECK(!breaks_pipe(topology));
  free(data);
  return 0;
}

static int reader(size_t size, pace_t pace, topology_t topology, int forward) {
  char data[CHUNK];
  size_t received = 0;
  size_t streams[2] = {0, 0};
  size_t expected = topology == SHARED || topology == CONCURRENT ? 2 * size : size;
  if (topology == TWO_READERS) {
    if (forward) {
      CHECK_EQ(read(0, data, 1), 1);
      check_bytes(data, 0, 1);
      return 0;
    }
    CHECK_EQ(read(3, data, 1), 0);
    received = 1;
    forward = 0;
  }
  /* The parent closes the gate when it sees the writer exit. */
  if (topology == EOF_AFTER_EXIT || topology == LARGE_EXIT)
    CHECK_EQ(read(3, data, 1), 0);
  if (!forward && pace == DELAYED)
    uv_sleep(250);

  for (;;) {
    size_t room = sizeof(data);
    if (topology == SHARED && received < size && size - received < room)
      room = size - received;
    ssize_t n = read(0, data, room);
    CHECK(n >= 0);
    if (n == 0)
      break;
    CHECK(received + n <= expected);
    if (topology == CONCURRENT) {
      for (ssize_t i = 0; i < n; i++) {
        unsigned char byte = data[i];
        unsigned source = byte >> 7;
        CHECK(streams[source] < size);
        CHECK_EQ(byte & 127, byte_at(streams[source]++) & 127);
      }
    } else {
      check_bytes(data, received, n);
    }
    received += n;
    if (topology == EARLY)
      return 0;
    if (topology == CLOSE_INPUT) {
      CHECK_EQ(close(0), 0);
      CHECK_EQ(read(3, data, 1), 0);
      return 0;
    }
    if (topology == SHARED && received == size)
      CHECK_EQ(write(3, "a", 1), 1);
    if (forward)
      CHECK_EQ(write(1, data, n), n);
    if (!forward && pace == SLOW)
      uv_sleep(2);
  }
  CHECK_EQ(received, expected);
  if (topology == CONCURRENT) {
    CHECK_EQ(streams[0], size);
    CHECK_EQ(streams[1], size);
  }
  return 0;
}

typedef struct {
  uv_process_t proc;
  int exited;
  int64_t status;
  int signal;
  int gate;
} child_t;

static void exit_cb(uv_process_t* p, int64_t status, int signal) {
  child_t* child = p->data;
  child->exited = 1;
  child->status = status;
  child->signal = signal;
  if (child->gate >= 0)
    CHECK_EQ(close(child->gate), 0);
  uv_close((uv_handle_t*) p, NULL);
}

static void spawn(child_t* child, const char* role, const char* size, int mode,
                  topology_t topology, int kind, const int fds[4]) {
  uv_stdio_container_t stdio[4] = {0};
  uv_process_options_t opts = {0};
  char mode_arg[16], topology_arg[16], kind_arg[16];
  char* argv[] = {(char*) self, (char*) role, (char*) size,
                  mode_arg, topology_arg, kind_arg, NULL};

  snprintf(mode_arg, sizeof(mode_arg), "%d", mode);
  snprintf(topology_arg, sizeof(topology_arg), "%d", topology);
  snprintf(kind_arg, sizeof(kind_arg), "%d", kind);
  for (int i = 0; i < 4; i++) {
    if (fds[i] < 0)
      continue;
    stdio[i].flags = UV_INHERIT_FD;
    stdio[i].data.file = fds[i];
  }
  opts.file = self;
  opts.args = argv;
  opts.stdio = stdio;
  opts.stdio_count = 4;
  opts.exit_cb = exit_cb;
  child->gate = -1;
  child->proc.data = child;
  CHECK_EQ(uv_spawn(loop, &child->proc, &opts), 0);
}

typedef struct {
  uv_pipe_t pipe;
  uv_write_t req;
  size_t size, sent, chunk;
  char* data;
} parent_writer_t;

static void submit(parent_writer_t* w);

static void written_cb(uv_write_t* req, int status) {
  parent_writer_t* w = req->data;
  CHECK_EQ(status, 0);
  if (w->sent == w->size)
    uv_close((uv_handle_t*) &w->pipe, NULL);
  else
    submit(w);
}

static void submit(parent_writer_t* w) {
  size_t n = w->size - w->sent < w->chunk ? w->size - w->sent : w->chunk;
  fill(w->data, w->sent, n);
  w->sent += n;
  uv_buf_t buf = uv_buf_init(w->data, n);
  CHECK_EQ(uv_write(&w->req, (uv_stream_t*) &w->pipe, &buf, 1, written_cb), 0);
}

typedef struct {
  const char* label;
  child_t children[3];
  int count;
} relay_t;

static void deadline_cb(uv_timer_t* t) {
  relay_t* relay = t->data;
  fprintf(stderr, "FAIL %s: deadline; child exits (seen/status/signal)", relay->label);
  for (int i = 0; i < relay->count; i++) {
    child_t* c = &relay->children[i];
    fprintf(stderr, " %d/%lld/%d", c->exited, (long long) c->status, c->signal);
    if (!c->exited)
      uv_process_kill(&c->proc, SIGKILL);
  }
  fputc('\n', stderr);
  exit(1);
}

static void test_relay(topology_t topology, size_t size, pace_t pace, writes_t mode,
                       disposition_t disposition, unsigned timeout_ms) {
  char amount[32], label[96];
  uv_os_fd_t p[2], q[2], control[2];
  parent_writer_t w = {0};
  uv_timer_t timeout;
  relay_t relay = {0};
  child_t* writer_child = &relay.children[0];
  int ack = topology == SHARED;
  int concurrent = topology == CONCURRENT;
  int gate = topology == EOF_AFTER_EXIT || topology == TWO_READERS || topology == CLOSE_INPUT || topology == LARGE_EXIT;
  int parent_writes = topology == PARENT || topology == BLOCKING_PARENT;

  snprintf(amount, sizeof(amount), "%zu", size);
  snprintf(label, sizeof(label), "%s %s %s %s %s", topologies[topology],
           amount, paces[pace], writes[mode], dispositions[disposition]);
  relay.label = label;
#ifndef __wasi__
  /* The native writer has the same headroom to exit before its reader starts. */
  if (topology == LARGE_EXIT)
    CHECK_EQ(uv_socketpair(SOCK_STREAM, 0, p, 0, 0), 0);
  else
#endif
    CHECK_EQ(uv_pipe(p, 0, topology == PARENT ? UV_NONBLOCK_PIPE : 0), 0);
  if (topology == THREE)
    CHECK_EQ(uv_pipe(q, 0, 0), 0);
  if (ack || gate || concurrent)
    CHECK_EQ(uv_pipe(control, 0, 0), 0);

  if (topology == TWO_READERS) {
    child_t* first = &relay.children[relay.count++];
    spawn(first, "reader", amount, PROMPT, topology, 1, (int[4]) {p[0], -1, 2, -1});
    first->gate = control[1];
  }
  if (!parent_writes) {
    spawn(&relay.children[relay.count++], "writer", amount, mode, topology, disposition,
          (int[4]) {-1, p[1], ack ? p[1] : 2, ack || concurrent ? control[0] : -1});
    if (concurrent) {
      spawn(&relay.children[relay.count++], "stderr-writer", amount, mode, topology, disposition,
            (int[4]) {-1, -1, p[1], control[0]});
      CHECK_EQ(close(control[1]), 0);
    }
    CHECK_EQ(close(p[1]), 0);
    if (ack || concurrent)
      CHECK_EQ(close(control[0]), 0);
    if (gate && topology != TWO_READERS)
      writer_child->gate = control[1];
  }
  if (topology == THREE) {
    spawn(&relay.children[relay.count++], "reader", amount, PROMPT, topology, 1,
          (int[4]) {p[0], q[1], 2, -1});
    CHECK_EQ(close(p[0]), 0);
    CHECK_EQ(close(q[1]), 0);
  }
  int input = topology == THREE ? q[0] : p[0];
  spawn(&relay.children[relay.count++], "reader", amount, pace, topology, 0,
        (int[4]) {input, -1, 2, ack ? control[1] : gate ? control[0] : -1});
  CHECK_EQ(close(input), 0);
  if (ack || gate)
    CHECK_EQ(close(control[ack ? 1 : 0]), 0);

  if (topology == BLOCKING_PARENT) {
    CHECK_EQ(writer(size, mode, topology, disposition, p[1]), 0);
    CHECK_EQ(close(p[1]), 0);
  } else if (topology == PARENT) {
    w.size = size;
    w.chunk = mode == ONE ? size : SMALL_WRITE;
    w.data = malloc(w.chunk);
    CHECK(w.data != NULL);
    CHECK_EQ(uv_pipe_init(loop, &w.pipe, 0), 0);
    CHECK_EQ(uv_pipe_open(&w.pipe, p[1]), 0);
    w.req.data = &w;
    submit(&w);
  }

  CHECK_EQ(uv_timer_init(loop, &timeout), 0);
  timeout.data = &relay;
  CHECK_EQ(uv_timer_start(&timeout, deadline_cb, timeout_ms, 0), 0);
  uv_unref((uv_handle_t*) &timeout);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  uv_close((uv_handle_t*) &timeout, NULL);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  free(w.data);

  for (int i = 0; i < relay.count; i++) {
    int broken = i == 0 && breaks_pipe(topology);
    CHECK(relay.children[i].exited);
    CHECK_EQ(relay.children[i].status, broken && disposition != DEFAULT ? BROKEN : 0);
    CHECK_EQ(relay.children[i].signal, broken && disposition == DEFAULT ? SIGPIPE : 0);
  }
  OK(label);
}

int main(int argc, char** argv) {
  test_init();
  self = argv[0];
  loop = uv_default_loop();
  if (argc == 6) {
    size_t size = strtoul(argv[2], NULL, 10);
    if (strcmp(argv[1], "writer") == 0)
      return writer(size, atoi(argv[3]), atoi(argv[4]), atoi(argv[5]), 1);
    if (strcmp(argv[1], "stderr-writer") == 0)
      return writer(size, atoi(argv[3]), atoi(argv[4]), atoi(argv[5]), 2);
    if (strcmp(argv[1], "reader") == 0)
      return reader(size, atoi(argv[3]), atoi(argv[4]), atoi(argv[5]));
    CHECK(0);
  }
  if (argc == 8 && strcmp(argv[1], "case") == 0) {
    test_relay(atoi(argv[3]), strtoul(argv[2], NULL, 10), atoi(argv[4]), atoi(argv[5]),
               atoi(argv[6]), strtoul(argv[7], NULL, 10));
  } else {
    CHECK_EQ(argc, 1);
    for (topology_t topology = TWO; topology <= SHARED; topology++)
      for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
        for (pace_t pace = PROMPT; pace <= DELAYED; pace++)
          for (writes_t mode = ONE; mode <= MANY; mode++)
            test_relay(topology, sizes[i], pace, mode, DEFAULT, 20000);
    for (disposition_t disposition = DEFAULT; disposition <= CATCH; disposition++)
      for (writes_t mode = ONE; mode <= MANY; mode++)
        test_relay(EARLY, sizes[3], DELAYED, mode, disposition, 20000);
    test_relay(EOF_AFTER_EXIT, 4096, PROMPT, ONE, DEFAULT, 20000);
    test_relay(TWO_READERS, 1100000, PROMPT, ONE, DEFAULT, 20000);
    test_relay(BLOCKING_PARENT, 16000000, DELAYED, ONE, DEFAULT, 20000);
    for (writes_t mode = ONE; mode <= MANY; mode++)
      test_relay(CONCURRENT, 1100000, DELAYED, mode, DEFAULT, 20000);
    for (disposition_t disposition = DEFAULT; disposition <= CATCH; disposition++)
      test_relay(CLOSE_INPUT, 16000000, DELAYED, ONE, disposition, 20000);
    test_relay(LARGE_EXIT, 160000, PROMPT, ONE, DEFAULT, 20000);
  }
  CHECK_EQ(uv_loop_close(loop), 0);
  return 0;
}
