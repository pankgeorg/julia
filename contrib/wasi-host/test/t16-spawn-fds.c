/* This file is a part of Julia. License is MIT: https://julialang.org/license */

#include "check.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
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

static char* self;

static int64_t start(const char* mode, uv_stdio_container_t* stdio, int count, char** env, uv_process_t* process) {
  uv_process_options_t options = {0};
  char* args[] = {self, (char*) mode, NULL};
  options.file = self;
  options.args = args;
  options.stdio = stdio;
  options.stdio_count = count;
  options.env = env;
  options.exit_cb = on_exit;
  status = -1;
  return uv_spawn(loop, process, &options);
}

static void finish(void) {
  while (status < 0) uv_run(loop, UV_RUN_ONCE);
}

static int contains(const char* text, size_t length, const char* word) {
  size_t n = strlen(word);
  for (size_t i = 0; i + n <= length; i++)
    if (memcmp(text + i, word, n) == 0) return 1;
  return 0;
}

/* The module's environment is the one its parent gave; the native process
   that runs it did not start with it. */
static int child_env(void) {
  static char native[1 << 20];
  size_t length = 0;
  ssize_t n;
  const char* guest = getenv("SPAWN_FDS_GUEST");
  const char* options = getenv("NODE_OPTIONS");
  CHECK(guest != NULL && strcmp(guest, "guest only") == 0);
  CHECK(options != NULL && strcmp(options, "--no-such-node-option") == 0);
  int fd = open("/proc/self/environ", O_RDONLY);
  if (fd < 0) return 24;
  while ((n = read(fd, native + length, sizeof(native) - length)) > 0) length += n;
  CHECK_EQ(n, 0);
  CHECK_EQ(close(fd), 0);
  CHECK(length > 0);
  CHECK(!contains(native, length, "SPAWN_FDS_GUEST"));
  CHECK(!contains(native, length, "--no-such-node-option"));
  return 24;
}

static void check_env(void) {
  uv_stdio_container_t stdio[3] = {{UV_IGNORE}, {UV_INHERIT_FD, {.file = 1}}, {UV_INHERIT_FD, {.file = 2}}};
  char* env[] = {"SPAWN_FDS_GUEST=guest only", "NODE_OPTIONS=--no-such-node-option", NULL};
  uv_process_t process;
  CHECK_EQ(start("env", stdio, 3, env, &process), 0);
  finish();
  CHECK_EQ(status, 24);
  OK("a child's environment reaches its module and not its native start-up");
}

/* Reads descriptor 3 to its end: the rest of a stream its parent had
   started to read. */
static int child_rest(void) {
  char buf[16];
  size_t length = 0;
  ssize_t n;
  while ((n = read(3, buf + length, sizeof(buf) - length)) > 0) length += n;
  CHECK_EQ(n, 0);
  CHECK_EQ(length, 5);
  CHECK(memcmp(buf, "BCDEF", 5) == 0);
  return 25;
}

static uv_tcp_t peer;
static int first;

static void on_first(uv_stream_t* stream, ssize_t count, const uv_buf_t* buf) {
  if (count == 0) return;
  CHECK_EQ(count, 1);
  CHECK_EQ(buf->base[0], 'A');
  CHECK_EQ(uv_read_stop(stream), 0);
  first = 1;
}

static int written;
static void on_written(uv_write_t* req, int error) {
  (void) req;
  CHECK_EQ(error, 0);
  written++;
}

static void send_text(const char* text) {
  uv_write_t req;
  uv_buf_t buf = uv_buf_init((char*) text, strlen(text));
  int before = written;
  CHECK_EQ(uv_write(&req, (uv_stream_t*) &peer, &buf, 1, on_written), 0);
  while (written == before) uv_run(loop, UV_RUN_ONCE);
}

static void on_timer(uv_timer_t* timer) { uv_close((uv_handle_t*) timer, NULL); }
static void on_shutdown(uv_shutdown_t* req, int error) { (void) req; CHECK_EQ(error, 0); }

/* The parent reads part of a connected stream, the bytes after that
   arrive at its host, and it gives the connection to a child while keeping
   it open: the child reads everything the parent had not, in order. */
static void check_read_ahead(void) {
  uv_tcp_t server;
  uv_connect_t conn;
  uv_timer_t timer;
  uv_shutdown_t shutdown;
  uv_process_t process;
  struct sockaddr_in addr;
  int addrlen = sizeof(addr);
  char byte;
  uv_stdio_container_t stdio[4] = {{UV_IGNORE}, {UV_INHERIT_FD, {.file = 1}}, {UV_INHERIT_FD, {.file = 2}},
                                   {UV_INHERIT_STREAM, {.stream = (uv_stream_t*) &accepted}}};
  connected = listening = 0;
  CHECK_EQ(uv_tcp_init(loop, &server), 0);
  CHECK_EQ(uv_tcp_init(loop, &peer), 0);
  CHECK_EQ(uv_tcp_init(loop, &accepted), 0);
  CHECK_EQ(uv_ip4_addr("127.0.0.1", 0, &addr), 0);
  CHECK_EQ(uv_tcp_bind(&server, (const struct sockaddr*) &addr, 0), 0);
  CHECK_EQ(uv_listen((uv_stream_t*) &server, 1, on_connection), 0);
  CHECK_EQ(uv_tcp_getsockname(&server, (struct sockaddr*) &addr, &addrlen), 0);
  CHECK_EQ(uv_tcp_connect(&conn, &peer, (const struct sockaddr*) &addr, on_connect), 0);
  while (!connected || !listening) uv_run(loop, UV_RUN_ONCE);
  uv_close((uv_handle_t*) &server, NULL);

  send_text("AB");
  accepted.data = &byte;
  CHECK_EQ(uv_read_start((uv_stream_t*) &accepted, alloc_read, on_first), 0);
  while (!first) uv_run(loop, UV_RUN_ONCE);
  send_text("CD");
  CHECK_EQ(uv_timer_init(loop, &timer), 0);
  CHECK_EQ(uv_timer_start(&timer, on_timer, 200, 0), 0);
  while (!uv_is_closing((uv_handle_t*) &timer)) uv_run(loop, UV_RUN_ONCE);

  CHECK_EQ(start("rest", stdio, 4, NULL, &process), 0);
  send_text("EF");
  CHECK_EQ(uv_shutdown(&shutdown, (uv_stream_t*) &peer, on_shutdown), 0);
  finish();
  CHECK_EQ(status, 25);
  uv_close((uv_handle_t*) &accepted, NULL);
  uv_close((uv_handle_t*) &peer, NULL);
  uv_run(loop, UV_RUN_DEFAULT);
  OK("a connection the parent had read from reaches the child with the bytes the parent had not read");
}

/* Descriptor 6 is the file "0123456789" at position 2; descriptor 7 the
   same file, opened without O_APPEND and given it afterwards. */
static int child_files(void) {
  char buf[2];
  struct stat st;
  CHECK_EQ(fcntl(6, F_GETFL) & O_APPEND, 0);
  CHECK(fcntl(7, F_GETFL) & O_APPEND);
  CHECK_EQ(pread(6, buf, 2, 4), 2);
  CHECK(memcmp(buf, "45", 2) == 0);
  CHECK_EQ(pwrite(6, "x", 1, 0), 1);
  CHECK_EQ(fsync(6), 0);
  CHECK_EQ(fdatasync(6), 0);
  CHECK_EQ(read(6, buf, 1), 1);
  CHECK_EQ(buf[0], '2');
  CHECK_EQ(lseek(6, 0, SEEK_CUR), 3);
  CHECK_EQ(write(7, "Z", 1), 1);
  CHECK_EQ(fstat(6, &st), 0);
  CHECK_EQ(st.st_size, 11);
  CHECK_EQ(close(6), 0);
  CHECK_EQ(close(7), 0);
  return 26;
}

/* A child's regular files keep regular-file operations and status flags;
   each process has its own position, the child's starting at the
   parent's. */
static void check_files(void) {
  uv_stdio_container_t stdio[8] = {{UV_IGNORE}, {UV_INHERIT_FD, {.file = 1}}, {UV_INHERIT_FD, {.file = 2}}};
  uv_process_t process;
  char text[16];
  int plain = open("spawn-files.txt", O_RDWR | O_CREAT | O_TRUNC, 0600);
  int tail = open("spawn-files.txt", O_WRONLY);
  CHECK(plain >= 0 && tail >= 0);
  CHECK_EQ(write(plain, "0123456789", 10), 10);
  CHECK_EQ(lseek(plain, 2, SEEK_SET), 2);
  CHECK_EQ(fcntl(tail, F_SETFL, O_APPEND), 0);
  stdio[6].flags = stdio[7].flags = UV_INHERIT_FD;
  stdio[6].data.file = plain;
  stdio[7].data.file = tail;
  CHECK_EQ(start("files", stdio, 8, NULL, &process), 0);
  finish();
  CHECK_EQ(status, 26);
  CHECK_EQ(read(plain, text, 1), 1);
  CHECK_EQ(text[0], '2');
  CHECK_EQ(write(tail, "!", 1), 1);
  CHECK_EQ(pread(plain, text, sizeof(text), 0), 12);
  CHECK(memcmp(text, "x123456789Z!", 12) == 0);
  CHECK_EQ(close(plain), 0);
  CHECK_EQ(close(tail), 0);
  CHECK_EQ(unlink("spawn-files.txt"), 0);
  OK("inherited regular files keep pread, pwrite, fsync and a later O_APPEND; positions are per process");
}

/* Given only descriptor 3 by its parent, which was itself given 3 and 5. */
static int child_leaf(void) {
  char link[64];
  char byte;
  ssize_t n;
  errno = 0;
  CHECK_EQ(write(5, "x", 1), -1);
  CHECK_EQ(errno, EBADF);
  n = readlink("/proc/self/fd/5", link, sizeof(link) - 1);
  if (n >= 0) {
    link[n] = 0;
    CHECK(strcmp(link, "/dev/null") == 0);
  }
  CHECK_EQ(write(3, "L", 1), 1);
  CHECK_EQ(read(3, &byte, 1), 1);
  CHECK_EQ(byte, 'G');
  return 27;
}

/* Gives a grandchild descriptor 3 only, then writes to 5 and closes it
   while the grandchild runs. */
static int child_middle(void) {
  uv_stdio_container_t stdio[4] = {{UV_IGNORE}, {UV_INHERIT_FD, {.file = 1}}, {UV_INHERIT_FD, {.file = 2}},
                                   {UV_INHERIT_FD, {.file = 3}}};
  uv_process_t process;
  loop = uv_default_loop();
  CHECK_EQ(start("leaf", stdio, 4, NULL, &process), 0);
  CHECK_EQ(write(5, "M", 1), 1);
  CHECK_EQ(close(5), 0);
  finish();
  CHECK_EQ(status, 27);
  return 28;
}

static int from_leaf, middle_wrote, middle_closed;

static void on_three(uv_stream_t* stream, ssize_t count, const uv_buf_t* buf) {
  if (count == 0) return;
  CHECK_EQ(count, 1);
  CHECK_EQ(buf->base[0], 'L');
  CHECK_EQ(uv_read_stop(stream), 0);
  from_leaf = 1;
}

static void on_five(uv_stream_t* stream, ssize_t count, const uv_buf_t* buf) {
  if (count == 0) return;
  if (count == UV_EOF) {
    middle_closed = 1;
    uv_close((uv_handle_t*) stream, NULL);
    return;
  }
  CHECK_EQ(count, 1);
  CHECK_EQ(buf->base[0], 'M');
  middle_wrote = 1;
}

static void on_late(uv_timer_t* timer) {
  (void) timer;
  CHECK(!"descriptor 5 reached EOF while the grandchild ran");
}

/* A child given 3 and 5 gives only 3 to a grandchild: 5 is not open in
   the grandchild, and the child's close of 5 is EOF for the parent while
   the grandchild still runs. */
static void check_grandchild(void) {
  uv_pipe_t three, five;
  uv_timer_t timer;
  uv_write_t req;
  uv_process_t process;
  uv_buf_t go = uv_buf_init("G", 1);
  char in3, in5;
  uv_stdio_container_t stdio[6] = {{UV_IGNORE}, {UV_INHERIT_FD, {.file = 1}}, {UV_INHERIT_FD, {.file = 2}}};
  CHECK_EQ(uv_pipe_init(loop, &three, 0), 0);
  CHECK_EQ(uv_pipe_init(loop, &five, 0), 0);
  stdio[3].flags = UV_CREATE_PIPE | UV_READABLE_PIPE | UV_WRITABLE_PIPE;
  stdio[3].data.stream = (uv_stream_t*) &three;
  stdio[5].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
  stdio[5].data.stream = (uv_stream_t*) &five;
  CHECK_EQ(start("middle", stdio, 6, NULL, &process), 0);
  three.data = &in3;
  five.data = &in5;
  CHECK_EQ(uv_read_start((uv_stream_t*) &three, alloc_read, on_three), 0);
  CHECK_EQ(uv_read_start((uv_stream_t*) &five, alloc_read, on_five), 0);
  CHECK_EQ(uv_timer_init(loop, &timer), 0);
  CHECK_EQ(uv_timer_start(&timer, on_late, 20000, 0), 0);
  while (!from_leaf || !middle_closed) uv_run(loop, UV_RUN_ONCE);
  CHECK(middle_wrote);
  uv_close((uv_handle_t*) &timer, NULL);
  CHECK_EQ(uv_write(&req, (uv_stream_t*) &three, &go, 1, on_written), 0);
  finish();
  CHECK_EQ(status, 28);
  uv_close((uv_handle_t*) &three, NULL);
  uv_run(loop, UV_RUN_DEFAULT);
  OK("a descriptor a child does not give its own child is not open there");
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
  self = argv[0];
  if (argc > 1 && strcmp(argv[1], "env") == 0) return child_env();
  if (argc > 1 && strcmp(argv[1], "rest") == 0) return child_rest();
  if (argc > 1 && strcmp(argv[1], "files") == 0) return child_files();
  if (argc > 1 && strcmp(argv[1], "middle") == 0) return child_middle();
  if (argc > 1 && strcmp(argv[1], "leaf") == 0) return child_leaf();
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
  OK("sparse inherited files, connected sockets, created pipes and relocated preopens");
  check_env();
  check_read_ahead();
  check_files();
  check_grandchild();
#ifndef SPAWN_FDS_JULIA_CORE
  CHECK_EQ(uv_loop_close(loop), 0);
#endif
  return 0;
}
