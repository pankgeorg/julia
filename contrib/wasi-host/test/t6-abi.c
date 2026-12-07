/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* Checks of the host interface's contract, run by abi-driver.mjs:
 *   t6-abi nowait    a loop probe (UV_RUN_NOWAIT) from an export that cannot
 *                    suspend, after main returned
 *   t6-abi stack     the linear stack pointer is the caller's again when a
 *                    wait returns, though another entry moved it meanwhile
 *   t6-abi capacity  a wake while retained readiness fills the poller's
 *                    batch; readiness of descriptor 0
 *   t6-abi steal     a synchronous bind completes while another execution
 *                    blocks in a loop poll of another loop
 *   t6-abi restart   a file watch stopped and restarted at the same address
 *                    in its callback gets no event of the old watch
 *   t6-abi waiters   timer-only waits (libuv's and preview1's) leave no
 *                    waiter behind at the host
 *   t6-abi tcpclose  bytes a TCP write accepted arrive though the handle is
 *                    closed at once after the write completes
 *   t6-abi stdout    a 4 MiB write to standard output, a pipe nobody reads
 *                    yet (backpressure.py), leaves timers running
 * The driver checks every wait from outside as well (abi-driver.mjs). */

#include "check.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/stat.h>

#define EXPORT(name) __attribute__((export_name(name), used))

static uv_loop_t* loop;
static int poke;

/* What the driver should do next while main waits: 1 move the stack
 * pointer (stack), 2 start steal_poll (steal); 0 nothing. */
EXPORT("test_poke_wanted") int test_poke_wanted(void) {
  return poke;
}


/* nowait */

static uv_timer_t idle_timer;

static void idle_cb(uv_timer_t* handle) {
  (void) handle;
}

EXPORT("poll_nowait") int poll_nowait(void) {
  return uv_run(loop, UV_RUN_NOWAIT);
}

static int test_nowait(void) {
  CHECK_EQ(uv_timer_init(loop, &idle_timer), 0);
  CHECK_EQ(uv_timer_start(&idle_timer, idle_cb, 60000, 0), 0);
  return 0;
}


/* stack */

extern void* __attribute__((address_space(1))) __stack_pointer;
static uintptr_t stack_high;
static uv_async_t stack_async;
static int stack_async_called;

/* The stack pointer the driver moves to while main waits. */
EXPORT("stack_high") uintptr_t stack_high_value(void) {
  return stack_high;
}

/* Wakes main's wait; the driver then moves the stack pointer. */
EXPORT("stack_wake") void stack_wake(void) {
  poke = 0;
  CHECK_EQ(uv_async_send(&stack_async), 0);
}

static void stack_async_cb(uv_async_t* handle) {
  volatile unsigned char scratch[8192];
  size_t i;

  for (i = 0; i < sizeof(scratch); i++)
    scratch[i] = 0x5a;
  stack_async_called++;
  uv_close((uv_handle_t*) handle, NULL);
}

__attribute__((noinline)) static int stack_inner(void) {
  volatile unsigned char canary[2048];
  size_t i;
  int bad;

  for (i = 0; i < sizeof(canary); i++)
    canary[i] = (unsigned char) (i * 7 + 1);
  CHECK_EQ(uv_async_init(loop, &stack_async, stack_async_cb), 0);
  poke = 1;
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  bad = 0;
  for (i = 0; i < sizeof(canary); i++)
    if (canary[i] != (unsigned char) (i * 7 + 1))
      bad++;
  return bad;
}

static int test_stack(void) {
  int bad;

  stack_high = (uintptr_t) __stack_pointer;
  bad = stack_inner();
  CHECK_EQ(stack_async_called, 1);
  CHECK_EQ(bad, 0);
  return 0;
}


/* capacity */

#define BINDS 80

static uv_poll_t cap_poll;
static uv_poll_t stdin_poll;
static uv_async_t cap_async;
static uv_tcp_t cap_tcp[BINDS];
static int cap_writable;
static int cap_async_called;
static int stdin_readable;

static void cap_poll_cb(uv_poll_t* handle, int status, int events) {
  CHECK_EQ(status, 0);
  if (events & UV_WRITABLE)
    cap_writable++;
}

static void stdin_poll_cb(uv_poll_t* handle, int status, int events) {
  CHECK_EQ(status, 0);
  if (events & UV_READABLE)
    stdin_readable++;
  uv_poll_stop(handle);
}

static void cap_async_cb(uv_async_t* handle) {
  cap_async_called++;
}

static int test_capacity(void) {
  struct sockaddr_in addr;
  uv_os_fd_t fds[2];
  int i;

  CHECK_EQ(uv_pipe(fds, UV_NONBLOCK_PIPE, UV_NONBLOCK_PIPE), 0);
  CHECK_EQ(uv_poll_init(loop, &cap_poll, fds[1]), 0);
  CHECK_EQ(uv_poll_start(&cap_poll, UV_WRITABLE, cap_poll_cb), 0);
  CHECK_EQ(uv_async_init(loop, &cap_async, cap_async_cb), 0);
  /* Descriptor 0 is a pipe with data (the driver's caller sees to it). */
  CHECK_EQ(uv_poll_init(loop, &stdin_poll, 0), 0);
  CHECK_EQ(uv_poll_start(&stdin_poll, UV_READABLE, stdin_poll_cb), 0);
  while (stdin_readable == 0)
    uv_run(loop, UV_RUN_ONCE);
  CHECK(cap_writable > 0);

  /* Synchronous waits while the pipe stays writable. */
  CHECK_EQ(uv_ip4_addr("127.0.0.1", 0, &addr), 0);
  for (i = 0; i < BINDS; i++) {
    CHECK_EQ(uv_tcp_init(loop, &cap_tcp[i]), 0);
    CHECK_EQ(uv_tcp_bind(&cap_tcp[i], (const struct sockaddr*) &addr, 0), 0);
  }

  CHECK_EQ(uv_async_send(&cap_async), 0);
  for (i = 0; i < 4 && cap_async_called == 0; i++)
    uv_run(loop, UV_RUN_NOWAIT);
  CHECK_EQ(cap_async_called, 1);
  return 0;
}


/* steal */

static uv_loop_t other_loop;
static uv_timer_t other_timer;
static int other_started;

static void other_cb(uv_timer_t* handle) {
  (void) handle;
}

/* Another execution: blocks in a loop poll of other_loop for 1.5 s. */
EXPORT("steal_poll") int steal_poll(void) {
  poke = 0;
  CHECK_EQ(uv_loop_init(&other_loop), 0);
  CHECK_EQ(uv_timer_init(&other_loop, &other_timer), 0);
  CHECK_EQ(uv_timer_start(&other_timer, other_cb, 1500, 0), 0);
  other_started = 1;
  return uv_run(&other_loop, UV_RUN_DEFAULT);
}

static int test_steal(void) {
  struct sockaddr_in addr;
  uv_tcp_t tcp;

  poke = 2;
  while (!other_started)
    usleep(10000);
  /* The socket exists before the other execution settles in its poll, so
   * that the bind's completion is the next event. */
  CHECK_EQ(uv_tcp_init_ex(loop, &tcp, AF_INET), 0);
  usleep(100000);
  CHECK_EQ(uv_ip4_addr("127.0.0.1", 0, &addr), 0);
  CHECK_EQ(uv_tcp_bind(&tcp, (const struct sockaddr*) &addr, 0), 0);
  return 0;
}


/* restart */

static uv_fs_event_t watch;
static int watch_events;
static int watch_stale;

static void watch_cb(uv_fs_event_t* handle, const char* filename, int events,
                     int status) {
  watch_events++;
  if (watch_events > 1) {
    fprintf(stderr, "event of the stopped watch: %s status %d\n",
            filename ? filename : "(none)", status);
    watch_stale++;
    return;
  }
  CHECK_EQ(uv_fs_event_stop(handle), 0);
  CHECK_EQ(uv_fs_event_start(handle, watch_cb, "t6-watch-b", 0), 0);
}

static void touch(const char* path) {
  FILE* f = fopen(path, "w");
  CHECK(f != NULL);
  fputs("x", f);
  CHECK(fclose(f) == 0);
}

static int test_restart(void) {
  char path[64];
  int i;

  for (i = 0; i < 2; i++) {
    const char* dir = i ? "t6-watch-b" : "t6-watch-a";
    CHECK(mkdir(dir, 0755) == 0 || errno == EEXIST);
  }
  CHECK_EQ(uv_fs_event_init(loop, &watch), 0);
  CHECK_EQ(uv_fs_event_start(&watch, watch_cb, "t6-watch-a", 0), 0);
  for (i = 0; i < 4; i++) {
    snprintf(path, sizeof(path), "t6-watch-a/f%d", i);
    touch(path);
  }
  /* The host queues the changes while the module sleeps; one poll then
   * receives them together. */
  usleep(300000);
  uv_run(loop, UV_RUN_NOWAIT);
  for (i = 0; i < 10; i++) {
    usleep(10000);
    uv_run(loop, UV_RUN_NOWAIT);
  }
  CHECK_EQ(watch_events >= 1, 1);
  CHECK_EQ(watch_stale, 0);
  uv_close((uv_handle_t*) &watch, NULL);
  uv_run(loop, UV_RUN_DEFAULT);
  return 0;
}


/* waiters */

static uv_timer_t tick_timer;
static int ticks;

static void tick_cb(uv_timer_t* handle) {
  if (++ticks == 200)
    uv_timer_stop(handle);
}

static int test_waiters(void) {
  int i;

  CHECK_EQ(uv_timer_init(loop, &tick_timer), 0);
  CHECK_EQ(uv_timer_start(&tick_timer, tick_cb, 1, 1), 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(ticks, 200);
  for (i = 0; i < 100; i++)
    usleep(1000);
  return 0;
}


/* tcpclose */

#define TCP_WRITES 4
#define TCP_CHUNK (1 << 20)

static uv_tcp_t tcp_server;
static uv_tcp_t tcp_client;
static uv_tcp_t tcp_conn;
static uv_connect_t tcp_connect_req;
static uv_write_t tcp_writes[TCP_WRITES];
static char* tcp_data;
static size_t tcp_received;
static int tcp_written;
static int tcp_ended;

static void tcp_alloc(uv_handle_t* handle, size_t size, uv_buf_t* buf) {
  static char space[65536];
  *buf = uv_buf_init(space, sizeof(space));
}

static void tcp_read_cb(uv_stream_t* stream, ssize_t nread,
                        const uv_buf_t* buf) {
  if (nread > 0) {
    tcp_received += nread;
    return;
  }
  if (nread == 0)
    return;
  if (nread != UV_EOF)
    fprintf(stderr, "server read: %s\n", uv_err_name((int) nread));
  tcp_ended = 1;
  uv_close((uv_handle_t*) stream, NULL);
  uv_close((uv_handle_t*) &tcp_server, NULL);
}

static void tcp_connection_cb(uv_stream_t* server, int status) {
  CHECK_EQ(status, 0);
  CHECK_EQ(uv_tcp_init(loop, &tcp_conn), 0);
  CHECK_EQ(uv_accept(server, (uv_stream_t*) &tcp_conn), 0);
  CHECK_EQ(uv_read_start((uv_stream_t*) &tcp_conn, tcp_alloc, tcp_read_cb), 0);
}

static void tcp_write_cb(uv_write_t* req, int status) {
  CHECK_EQ(status, 0);
  if (++tcp_written == TCP_WRITES)
    uv_close((uv_handle_t*) &tcp_client, NULL);
}

static void tcp_connect_cb(uv_connect_t* req, int status) {
  uv_buf_t buf;
  int i;

  CHECK_EQ(status, 0);
  for (i = 0; i < TCP_WRITES; i++) {
    buf = uv_buf_init(tcp_data + (size_t) i * TCP_CHUNK, TCP_CHUNK);
    CHECK_EQ(uv_write(&tcp_writes[i], req->handle, &buf, 1, tcp_write_cb), 0);
  }
}

static int test_tcpclose(void) {
  struct sockaddr_in addr;
  struct sockaddr_storage name;
  int len;

  tcp_data = malloc((size_t) TCP_WRITES * TCP_CHUNK);
  CHECK(tcp_data != NULL);
  memset(tcp_data, 'w', (size_t) TCP_WRITES * TCP_CHUNK);
  CHECK_EQ(uv_ip4_addr("127.0.0.1", 0, &addr), 0);
  CHECK_EQ(uv_tcp_init(loop, &tcp_server), 0);
  CHECK_EQ(uv_tcp_bind(&tcp_server, (const struct sockaddr*) &addr, 0), 0);
  CHECK_EQ(uv_listen((uv_stream_t*) &tcp_server, 1, tcp_connection_cb), 0);
  len = sizeof(name);
  CHECK_EQ(uv_tcp_getsockname(&tcp_server, (struct sockaddr*) &name, &len), 0);
  CHECK_EQ(uv_tcp_init(loop, &tcp_client), 0);
  CHECK_EQ(uv_tcp_connect(&tcp_connect_req, &tcp_client,
                          (const struct sockaddr*) &name, tcp_connect_cb), 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(tcp_written, TCP_WRITES);
  CHECK_EQ(tcp_ended, 1);
  CHECK_EQ(tcp_received, (size_t) TCP_WRITES * TCP_CHUNK);
  return 0;
}


/* stdout */

#define OUT_BYTES (4 << 20)

static uv_pipe_t out_pipe;
static uv_timer_t out_timer;
static uv_write_t out_write;
static int out_ticks;
static int out_ticks_at_done;

static void out_tick(uv_timer_t* handle) {
  out_ticks++;
}

static void out_write_cb(uv_write_t* req, int status) {
  CHECK_EQ(status, 0);
  out_ticks_at_done = out_ticks;
  uv_close((uv_handle_t*) &out_timer, NULL);
  uv_close((uv_handle_t*) &out_pipe, NULL);
}

static int test_stdout(void) {
  uv_buf_t buf;
  uint64_t t0;
  uint64_t t1;
  char* data;

  data = malloc(OUT_BYTES);
  CHECK(data != NULL);
  memset(data, 'o', OUT_BYTES);
  CHECK_EQ(uv_guess_handle(1), UV_NAMED_PIPE);
  CHECK_EQ(uv_pipe_init(loop, &out_pipe, 0), 0);
  CHECK_EQ(uv_pipe_open(&out_pipe, 1), 0);
  CHECK_EQ(uv_timer_init(loop, &out_timer), 0);
  CHECK_EQ(uv_timer_start(&out_timer, out_tick, 10, 10), 0);
  buf = uv_buf_init(data, OUT_BYTES);
  t0 = uv_hrtime();
  CHECK_EQ(uv_write(&out_write, (uv_stream_t*) &out_pipe, &buf, 1,
                    out_write_cb), 0);
  t1 = uv_hrtime();
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  fprintf(stderr, "uv_write returned after %llu ms; %d timer ticks before "
          "the write completed\n", (unsigned long long) ((t1 - t0) / 1000000),
          out_ticks_at_done);
  CHECK(t1 - t0 < 200000000);
  CHECK(out_ticks_at_done >= 20);
  fprintf(stderr, "ok stdout\n");
  return 0;
}


int main(int argc, char** argv) {
  const char* mode;
  int r;

  test_init();
  loop = uv_default_loop();
  mode = argc > 1 ? argv[1] : "";
  if (strcmp(mode, "nowait") == 0)
    r = test_nowait();
  else if (strcmp(mode, "stack") == 0)
    r = test_stack();
  else if (strcmp(mode, "capacity") == 0)
    r = test_capacity();
  else if (strcmp(mode, "steal") == 0)
    r = test_steal();
  else if (strcmp(mode, "restart") == 0)
    r = test_restart();
  else if (strcmp(mode, "waiters") == 0)
    r = test_waiters();
  else if (strcmp(mode, "tcpclose") == 0)
    r = test_tcpclose();
  else if (strcmp(mode, "stdout") == 0)
    return test_stdout();
  else {
    fprintf(stderr, "unknown mode %s\n", mode);
    return 2;
  }
  if (r == 0)
    OK(mode);
  return r;
}
