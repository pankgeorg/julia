/* This file is a part of Julia. License is MIT: https://julialang.org/license */

#include "check.h"
#include <errno.h>
#include <fcntl.h>
#include <wasi/api.h>
#ifdef SPAWN_FDS_JULIA_CORE
#include "julia.h"
void jl_init_(jl_image_buf_t);
void libsupport_init(void);
void jl_wasm_set_root_suspendable(int);
void *jl_image_pointers[6];
void *jl_image_unpack;
uint32_t jl_system_image_checksum;
const char jl_system_image_data[1];
size_t jl_system_image_size;
#endif

static uv_loop_t* loop;
static uv_tcp_t client;
static uv_tcp_t accepted;
static int connected;
static int listening;
static int64_t status;

static void on_connection(uv_stream_t* server, int error) {
  CHECK_EQ(error, 0);
  CHECK_EQ(uv_accept(server, (uv_stream_t*) &accepted), 0);
  listening = 1;
}

static void on_connect(uv_connect_t* request, int error) {
  (void) request;
  CHECK_EQ(error, 0);
  connected = 1;
}

static void on_exit(uv_process_t* process, int64_t code, int signal) {
  CHECK_EQ(signal, 0);
  status = code;
  uv_close((uv_handle_t*) process, NULL);
}

static void alloc_read(uv_handle_t* h, size_t size, uv_buf_t* buf) {
  (void) size;
  *buf = uv_buf_init(h->data, 1);
}

static void on_read(uv_stream_t* stream, ssize_t count, const uv_buf_t* buf) {
  if (count == 0) return;
  CHECK_EQ(count, 1);
  CHECK_EQ(buf->base[0], 'T');
  uv_close((uv_handle_t*) stream, NULL);
}

static void on_write(uv_write_t* req, int error) {
  CHECK_EQ(error, 0);
  uv_close((uv_handle_t*) req->handle, NULL);
}

static void check_preopen(int fd) {
  __wasi_prestat_t stat;
  CHECK_EQ(__wasi_fd_prestat_get(fd, &stat), 0);
  CHECK_EQ(stat.tag, __WASI_PREOPENTYPE_DIR);
}

static int child(void) {
  char byte;
  errno = 0;
  CHECK_EQ(read(4, &byte, 1), -1);
  CHECK_EQ(errno, EBADF);
  check_preopen(16);
  CHECK_EQ(uv_guess_handle(5), UV_FILE);
  CHECK_EQ(read(5, &byte, 1), 1);
  CHECK_EQ(byte, 'F');
  CHECK_EQ(close(5), 0);

  CHECK_EQ(uv_guess_handle(9), UV_TCP);
  CHECK_EQ(write(9, "T", 1), 1);
  CHECK_EQ(close(9), 0);

  CHECK_EQ(uv_guess_handle(14), UV_NAMED_PIPE);
  CHECK_EQ(read(14, &byte, 1), 1);
  CHECK_EQ(byte, 'P');
  CHECK_EQ(close(14), 0);
  CHECK_EQ(uv_guess_handle(15), UV_NAMED_PIPE);
  CHECK_EQ(write(15, "T", 1), 1);
  CHECK_EQ(close(15), 0);
  return 23;
}

int main(int argc, char** argv) {
  uv_pipe_t input;
  uv_pipe_t output;
  uv_tcp_t server;
  uv_connect_t conn;
  uv_write_t write_req;
  uv_process_t process, rejected;
  struct sockaddr_in addr;
  int addrlen = sizeof(addr);
  uv_stdio_container_t stdio[16] = {0};
  uv_process_options_t options = {0};
  char* args[] = {argv[0], "child", NULL};
  uv_buf_t buffer = uv_buf_init("P", 1);
  char received[2];
  int fd;

  test_init();
#ifdef SPAWN_FDS_JULIA_CORE
  libsupport_init();
  jl_options.compile_enabled = JL_OPTIONS_COMPILE_MIN;
  jl_init_((jl_image_buf_t){ JL_IMAGE_KIND_NONE });
  jl_wasm_set_root_suspendable(1);
#endif
  if (argc > 1) return child();
  check_preopen(3);
  loop = uv_default_loop();
  fd = open("spawn-fds.txt", O_RDWR | O_CREAT | O_TRUNC, 0600);
  CHECK(fd >= 0);
  CHECK_EQ(write(fd, "!F", 2), 2);
  CHECK_EQ(lseek(fd, 1, SEEK_SET), 1);

  CHECK_EQ(uv_tcp_init(loop, &server), 0);
  CHECK_EQ(uv_tcp_init(loop, &client), 0);
  CHECK_EQ(uv_tcp_init(loop, &accepted), 0);
  CHECK_EQ(uv_ip4_addr("127.0.0.1", 0, &addr), 0);
  CHECK_EQ(uv_tcp_bind(&server, (const struct sockaddr*) &addr, 0), 0);
  CHECK_EQ(uv_listen((uv_stream_t*) &server, 1, on_connection), 0);

  stdio[2].flags = UV_INHERIT_FD;
  stdio[2].data.file = 2;
  stdio[9].flags = UV_INHERIT_STREAM;
  stdio[9].data.stream = (uv_stream_t*) &server;
  options.file = argv[0];
  options.args = args;
  options.stdio = stdio;
  options.stdio_count = 16;
  options.exit_cb = on_exit;
  CHECK_EQ(uv_spawn(loop, &rejected, &options), UV_ENOTSUP);
  uv_close((uv_handle_t*) &rejected, NULL);
  OK("listener inheritance fails at spawn with ENOTSUP");

  CHECK_EQ(uv_tcp_getsockname(&server, (struct sockaddr*) &addr, &addrlen), 0);
  CHECK_EQ(uv_tcp_connect(&conn, &client, (const struct sockaddr*) &addr, on_connect), 0);
  while (!connected || !listening) uv_run(loop, UV_RUN_ONCE);
  uv_close((uv_handle_t*) &server, NULL);

  CHECK_EQ(uv_pipe_init(loop, &input, 0), 0);
  CHECK_EQ(uv_pipe_init(loop, &output, 0), 0);
  stdio[5].flags = UV_INHERIT_FD;
  stdio[5].data.file = fd;
  stdio[9].data.stream = (uv_stream_t*) &accepted;
  stdio[14].flags = UV_CREATE_PIPE | UV_READABLE_PIPE;
  stdio[14].data.stream = (uv_stream_t*) &input;
  stdio[15].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
  stdio[15].data.stream = (uv_stream_t*) &output;

  CHECK_EQ(uv_spawn(loop, &process, &options), 0);
  uv_close((uv_handle_t*) &accepted, NULL);
  CHECK_EQ(close(fd), 0);
  CHECK_EQ(unlink("spawn-fds.txt"), 0);
  client.data = &received[0];
  output.data = &received[1];
  CHECK_EQ(uv_read_start((uv_stream_t*) &client, alloc_read, on_read), 0);
  CHECK_EQ(uv_read_start((uv_stream_t*) &output, alloc_read, on_read), 0);
  CHECK_EQ(uv_write(&write_req, (uv_stream_t*) &input, &buffer, 1, on_write), 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(status, 23);
  CHECK_EQ(received[0], 'T');
  CHECK_EQ(received[1], 'T');
#ifndef SPAWN_FDS_JULIA_CORE
  CHECK_EQ(uv_loop_close(loop), 0);
#endif
  OK("sparse inherited files, connected sockets, created pipes and relocated preopens");
  return 0;
}
