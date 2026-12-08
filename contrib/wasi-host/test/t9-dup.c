/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* dup and dup2 as Julia's redirect_stdio uses them (Libc.dup): descriptors
 * 0-2 redirected to a file and to a pipe and back, through both the C
 * library (write, read) and libuv (a uv_pipe_t on the descriptor). This
 * platform's C library has no working dup or dup2, so libuv provides
 * uv_wasi_dup and uv_wasi_dup2. */

#include "check.h"
#include <errno.h>
#include <fcntl.h>

static uv_loop_t* loop;

static int file_open(const char* path, int flags) {
  uv_fs_t req;
  int r = uv_fs_open(NULL, &req, path, flags, 0644, NULL);
  if (r == 0)
    r = (int) req.result;
  uv_fs_req_cleanup(&req);
  return r;
}

static int fs_close(int fd) {
  uv_fs_t req;
  int r = uv_fs_close(NULL, &req, fd, NULL);
  uv_fs_req_cleanup(&req);
  return r;
}

static void slurp(const char* path, char* buf, size_t cap) {
  uv_fs_t req;
  uv_buf_t b = uv_buf_init(buf, (unsigned) cap - 1);
  int fd = file_open(path, O_RDONLY);
  int n;
  CHECK(fd >= 0);
  n = uv_fs_read(NULL, &req, fd, &b, 1, 0, NULL);
  uv_fs_req_cleanup(&req);
  CHECK(n >= 0);
  buf[n] = 0;
  CHECK_EQ(fs_close(fd), 0);
}

static void put(int fd, const char* s) {
  ssize_t n = write(fd, s, strlen(s));
  if (n < 0)
    fprintf(stderr, "write to %d: %s\n", fd, strerror(errno));
  CHECK_EQ(n, (long) strlen(s));
}

/* Writes through libuv to descriptor fd, as Julia's stdout stream does. */
static void uv_put(int fd, const char* s) {
  uv_pipe_t p;
  uv_buf_t b = uv_buf_init((char*) s, (unsigned) strlen(s));
  int dupd = uv_wasi_dup(fd);
  CHECK(dupd >= 0);
  CHECK_EQ(uv_pipe_init(loop, &p, 0), 0);
  CHECK_EQ(uv_pipe_open(&p, dupd), 0);
  CHECK_EQ(uv_try_write((uv_stream_t*) &p, &b, 1), (long) strlen(s));
  uv_close((uv_handle_t*) &p, NULL);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
}

static void test_errors(void) {
  errno = 0;
  CHECK_EQ(uv_wasi_dup(1000), -1);
  CHECK_EQ(errno, EBADF);
  errno = 0;
  CHECK_EQ(uv_wasi_dup2(1000, 20), -1);
  CHECK_EQ(errno, EBADF);
  errno = 0;
  CHECK_EQ(uv_wasi_dup2(1, -1), -1);
  CHECK_EQ(errno, EBADF);
  CHECK_EQ(uv_wasi_dup2(1, 1), 1);
  OK("dup and dup2 errors");
}

static void test_stdout_to_file(void) {
  char buf[256];
  int saved, fd;

  saved = uv_wasi_dup(1);
  CHECK(saved > 2);
  fd = file_open("out.txt", O_CREAT | O_TRUNC | O_WRONLY);
  CHECK(fd >= 0);
  CHECK_EQ(uv_wasi_dup2(fd, 1), 1);
  CHECK_EQ(fs_close(fd), 0);
  put(1, "one ");
  printf("two ");
  fflush(stdout);
  uv_put(1, "three");
  CHECK_EQ(uv_wasi_dup2(saved, 1), 1);
  CHECK_EQ(fs_close(saved), 0);
  slurp("out.txt", buf, sizeof(buf));
  CHECK(strcmp(buf, "one two three") == 0);
  OK("stdout to a file and back");
}

static void test_stderr_to_pipe(void) {
  uv_os_fd_t fds[2];
  char buf[64];
  int saved;
  ssize_t n;

  CHECK_EQ(uv_pipe(fds, 0, 0), 0);
  saved = uv_wasi_dup(2);
  CHECK(saved >= 0);
  CHECK_EQ(uv_wasi_dup2(fds[1], 2), 2);
  CHECK_EQ(fs_close(fds[1]), 0);
  fprintf(stderr, "to the pipe");
  uv_put(2, "!");
  CHECK_EQ(uv_wasi_dup2(saved, 2), 2);
  CHECK_EQ(fs_close(saved), 0);
  /* The pipe's only write end was descriptor 2: now end of file follows. */
  n = 0;
  for (;;) {
    ssize_t r = read(fds[0], buf + n, sizeof(buf) - 1 - n);
    CHECK(r >= 0);
    if (r == 0)
      break;
    n += r;
  }
  buf[n] = 0;
  CHECK(strcmp(buf, "to the pipe!") == 0);
  CHECK_EQ(fs_close(fds[0]), 0);
  OK("stderr to a pipe and back");
}

static void test_stdin_from_file_and_pipe(void) {
  uv_os_fd_t fds[2];
  char buf[64];
  int saved, fd;
  ssize_t n;

  fd = file_open("in.txt", O_CREAT | O_TRUNC | O_WRONLY);
  CHECK(fd >= 0);
  put(fd, "from a file");
  CHECK_EQ(fs_close(fd), 0);
  saved = uv_wasi_dup(0);
  CHECK(saved >= 0);
  fd = file_open("in.txt", O_RDONLY);
  CHECK_EQ(uv_wasi_dup2(fd, 0), 0);
  CHECK_EQ(fs_close(fd), 0);
  n = read(0, buf, sizeof(buf) - 1);
  CHECK_EQ(n, 11);
  buf[n] = 0;
  CHECK(strcmp(buf, "from a file") == 0);
  CHECK_EQ(read(0, buf, sizeof(buf)), 0);

  CHECK_EQ(uv_pipe(fds, 0, 0), 0);
  CHECK_EQ(uv_wasi_dup2(fds[0], 0), 0);
  CHECK_EQ(fs_close(fds[0]), 0);
  put(fds[1], "from a pipe");
  CHECK_EQ(fs_close(fds[1]), 0);
  n = read(0, buf, sizeof(buf) - 1);
  CHECK_EQ(n, 11);
  buf[n] = 0;
  CHECK(strcmp(buf, "from a pipe") == 0);
  CHECK_EQ(uv_wasi_dup2(saved, 0), 0);
  CHECK_EQ(fs_close(saved), 0);
  OK("stdin from a file and from a pipe and back");
}

/* Descriptors from dup share the file offset and status flags. */
static void test_shared_offset(void) {
  char buf[64];
  int fd, d;

  fd = file_open("shared.txt", O_CREAT | O_TRUNC | O_WRONLY);
  CHECK(fd >= 0);
  d = uv_wasi_dup(fd);
  CHECK(d >= 0 && d != fd);
  put(fd, "ab");
  put(d, "cd");
  CHECK_EQ(fs_close(fd), 0);
  put(d, "ef");
  CHECK_EQ(fs_close(d), 0);
  slurp("shared.txt", buf, sizeof(buf));
  CHECK(strcmp(buf, "abcdef") == 0);
  OK("a duplicate shares the offset");
}

int main(void) {
  test_init();
  loop = uv_default_loop();
  test_errors();
  test_stdout_to_file();
  test_stderr_to_pipe();
  test_stdin_from_file_and_pipe();
  test_shared_offset();
  printf("ok stdout restored\n");
  return 0;
}
