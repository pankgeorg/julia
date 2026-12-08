/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* Leaves everything open and ends: `t11-teardown exit` returns from main,
 * `t11-teardown trap` traps. Open at the end: a TCP server with a
 * connection to it, a UDP socket, a local socket server, a watch, a signal
 * handler, a read of standard input, a timer, a child with a pipe (its pid
 * in child.pid) and a detached child (detached.pid). teardown-driver.mjs
 * checks what the host has left after it. */

#include "check.h"

static uv_loop_t* loop;

static void connection_cb(uv_stream_t* server, int status) {
  uv_tcp_t* c = malloc(sizeof(*c));
  CHECK_EQ(status, 0);
  CHECK_EQ(uv_tcp_init(loop, c), 0);
  CHECK_EQ(uv_accept(server, (uv_stream_t*) c), 0);
}
static int connected;
static void connect_cb(uv_connect_t* req, int status) {
  (void) req;
  CHECK_EQ(status, 0);
  connected = 1;
}
static void alloc_cb(uv_handle_t* h, size_t size, uv_buf_t* buf) {
  static char b[256];
  (void) h; (void) size;
  *buf = uv_buf_init(b, sizeof(b));
}
static void read_cb(uv_stream_t* s, ssize_t n, const uv_buf_t* buf) { (void) s; (void) n; (void) buf; }
static void fs_event_cb(uv_fs_event_t* h, const char* f, int e, int s) { (void) h; (void) f; (void) e; (void) s; }
static void signal_cb(uv_signal_t* h, int signum) { (void) h; (void) signum; }
static void timer_cb(uv_timer_t* t) { (void) t; }
static void exit_cb(uv_process_t* p, int64_t status, int sig) { (void) p; (void) status; (void) sig; }

static void write_pid(const char* file, int pid) {
  FILE* f = fopen(file, "w");
  CHECK(f != NULL);
  fprintf(f, "%d\n", pid);
  fclose(f);
}

static int start(uv_process_t* p, uv_stdio_container_t* stdio, int detached) {
  static char* args[] = { "/bin/sleep", "30", NULL };
  uv_process_options_t o;
  memset(&o, 0, sizeof(o));
  o.file = args[0];
  o.args = args;
  o.stdio = stdio;
  o.stdio_count = 3;
  o.exit_cb = exit_cb;
  o.flags = detached ? UV_PROCESS_DETACHED : 0;
  CHECK_EQ(uv_spawn(loop, p, &o), 0);
  return p->pid;
}

int main(int argc, char** argv) {
  static uv_tcp_t server, client;
  static uv_udp_t udp;
  static uv_pipe_t local, in, child_out;
  static uv_fs_event_t watch;
  static uv_signal_t sig;
  static uv_timer_t timer;
  static uv_connect_t creq;
  static uv_process_t child, detached;
  uv_stdio_container_t stdio[3];
  struct sockaddr_in addr;
  struct sockaddr_storage name;
  int len = sizeof(name);
  int i;

  test_init();
  CHECK(argc == 2);
  loop = uv_default_loop();

  CHECK_EQ(uv_ip4_addr("127.0.0.1", 0, &addr), 0);
  CHECK_EQ(uv_tcp_init(loop, &server), 0);
  CHECK_EQ(uv_tcp_bind(&server, (struct sockaddr*) &addr, 0), 0);
  CHECK_EQ(uv_listen((uv_stream_t*) &server, 4, connection_cb), 0);
  CHECK_EQ(uv_tcp_getsockname(&server, (struct sockaddr*) &name, &len), 0);
  CHECK_EQ(uv_tcp_init(loop, &client), 0);
  CHECK_EQ(uv_tcp_connect(&creq, &client, (struct sockaddr*) &name, connect_cb), 0);

  CHECK_EQ(uv_udp_init(loop, &udp), 0);
  CHECK_EQ(uv_udp_bind(&udp, (struct sockaddr*) &addr, 0), 0);

  remove("td.sock");
  CHECK_EQ(uv_pipe_init(loop, &local, 0), 0);
  CHECK_EQ(uv_pipe_bind(&local, "td.sock"), 0);
  CHECK_EQ(uv_listen((uv_stream_t*) &local, 4, connection_cb), 0);

  CHECK_EQ(uv_fs_event_init(loop, &watch), 0);
  CHECK_EQ(uv_fs_event_start(&watch, fs_event_cb, ".", 0), 0);
  CHECK_EQ(uv_signal_init(loop, &sig), 0);
  CHECK_EQ(uv_signal_start(&sig, signal_cb, SIGUSR2), 0);
  CHECK_EQ(uv_timer_init(loop, &timer), 0);
  CHECK_EQ(uv_timer_start(&timer, timer_cb, 60000, 0), 0);

  CHECK_EQ(uv_pipe_init(loop, &in, 0), 0);
  CHECK_EQ(uv_pipe_open(&in, 0), 0);
  CHECK_EQ(uv_read_start((uv_stream_t*) &in, alloc_cb, read_cb), 0);

  CHECK_EQ(uv_pipe_init(loop, &child_out, 0), 0);
  stdio[0].flags = UV_IGNORE;
  stdio[1].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
  stdio[1].data.stream = (uv_stream_t*) &child_out;
  stdio[2].flags = UV_IGNORE;
  write_pid("child.pid", start(&child, stdio, 0));
  CHECK_EQ(uv_read_start((uv_stream_t*) &child_out, alloc_cb, read_cb), 0);
  stdio[1].flags = UV_IGNORE;
  write_pid("detached.pid", start(&detached, stdio, 1));

  for (i = 0; i < 50 && !connected; i++)
    uv_run(loop, UV_RUN_ONCE);
  CHECK(connected);
  printf("ok everything open\n");
  fflush(stdout);
  if (strcmp(argv[1], "trap") == 0)
    __builtin_trap();
  return 0;
}
