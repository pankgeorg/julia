/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* Standard streams: t3-tty <stdin kind> <stdout kind>, kinds tty, file or
 * pipe.
 *   tty:  uv_tty on descriptors 0 and 1; window size (the driver sets 100x30);
 *         raw mode, shown by reading one byte the driver sends without a
 *         newline; back to normal mode.
 *   file: read with uv_fs_read / write with uv_fs_write.
 *   pipe: read with uv_pipe_open + uv_read_start to EOF / write with
 *         uv_pipe_open + uv_write.
 * The output names the byte count and checksum of what was read. */

#include "check.h"

static uv_loop_t* loop;
static const char* in_kind;
static const char* out_kind;
static size_t nread_total;
static unsigned sum;

static uv_handle_type expected(const char* kind) {
  if (strcmp(kind, "tty") == 0) return UV_TTY;
  if (strcmp(kind, "file") == 0) return UV_FILE;
  if (strcmp(kind, "pipe") == 0) return UV_NAMED_PIPE;
  fprintf(stderr, "unknown kind %s\n", kind);
  exit(2);
}

static uv_tty_t tty_in;
static uv_tty_t tty_out;
static uv_pipe_t pipe_in;
static uv_pipe_t pipe_out;
static char got;

static void alloc_cb(uv_handle_t* h, size_t size, uv_buf_t* buf) {
  static char storage[65536];
  *buf = uv_buf_init(storage, sizeof(storage));
}

static void tty_read_cb(uv_stream_t* s, ssize_t n, const uv_buf_t* buf) {
  if (n == 0)
    return;
  CHECK(n > 0);
  got = buf->base[0];
  uv_read_stop(s);
}

static void write_out(const char* text) {
  uv_write_t req;
  uv_buf_t buf;
  uv_fs_t freq;

  buf = uv_buf_init((char*) text, strlen(text));
  if (strcmp(out_kind, "file") == 0) {
    CHECK_EQ(uv_fs_write(NULL, &freq, 1, &buf, 1, -1, NULL), (int) buf.len);
    uv_fs_req_cleanup(&freq);
    return;
  }
  CHECK_EQ(uv_write(&req,
                    strcmp(out_kind, "tty") == 0 ? (uv_stream_t*) &tty_out
                                                 : (uv_stream_t*) &pipe_out,
                    &buf, 1, NULL), 0);
  uv_run(loop, UV_RUN_DEFAULT);
}

static void test_tty_in(void) {
  int w, h;

  CHECK_EQ(uv_tty_init(loop, &tty_in, 0, 1), 0);
  CHECK_EQ(uv_tty_get_winsize(&tty_out, &w, &h), 0);
  CHECK_EQ(w, 100);
  CHECK_EQ(h, 30);
  write_out("winsize 100x30\r\n");

  CHECK_EQ(uv_tty_set_mode(&tty_in, UV_TTY_MODE_RAW), 0);
  write_out("ready\r\n");
  CHECK_EQ(uv_read_start((uv_stream_t*) &tty_in, alloc_cb, tty_read_cb), 0);
  uv_run(loop, UV_RUN_DEFAULT);
  CHECK_EQ(got, 'x');
  CHECK_EQ(uv_tty_set_mode(&tty_in, UV_TTY_MODE_NORMAL), 0);
  CHECK_EQ(uv_tty_reset_mode(), 0);
  write_out("got x in raw mode\r\n");
  nread_total = 1;
  sum = 'x';
  uv_close((uv_handle_t*) &tty_in, NULL);
}

static void pipe_read_cb(uv_stream_t* s, ssize_t n, const uv_buf_t* buf) {
  ssize_t i;

  if (n == UV_EOF) {
    uv_close((uv_handle_t*) s, NULL);
    return;
  }
  CHECK(n >= 0);
  for (i = 0; i < n; i++)
    sum = sum * 31 + (unsigned char) buf->base[i];
  nread_total += n;
}

static void test_pipe_in(void) {
  CHECK_EQ(uv_pipe_init(loop, &pipe_in, 0), 0);
  CHECK_EQ(uv_pipe_open(&pipe_in, 0), 0);
  CHECK_EQ(uv_read_start((uv_stream_t*) &pipe_in, alloc_cb, pipe_read_cb), 0);
  uv_run(loop, UV_RUN_DEFAULT);
}

static void test_file_in(void) {
  static char buf[4096];
  uv_buf_t b;
  uv_fs_t req;
  int n;
  int i;

  for (;;) {
    b = uv_buf_init(buf, sizeof(buf));
    n = uv_fs_read(NULL, &req, 0, &b, 1, -1, NULL);
    uv_fs_req_cleanup(&req);
    CHECK(n >= 0);
    if (n == 0)
      break;
    for (i = 0; i < n; i++)
      sum = sum * 31 + (unsigned char) buf[i];
    nread_total += n;
  }
}

int main(int argc, char** argv) {
  char line[128];
  int r;

  test_init();
  CHECK_EQ(argc, 3);
  in_kind = argv[1];
  out_kind = argv[2];
  loop = uv_default_loop();

  CHECK_EQ(uv_guess_handle(0), expected(in_kind));
  CHECK_EQ(uv_guess_handle(1), expected(out_kind));

  if (strcmp(out_kind, "tty") == 0) {
    CHECK_EQ(uv_tty_init(loop, &tty_out, 1, 0), 0);
  } else if (strcmp(out_kind, "pipe") == 0) {
    CHECK_EQ(uv_pipe_init(loop, &pipe_out, 0), 0);
    CHECK_EQ(uv_pipe_open(&pipe_out, 1), 0);
  } else {
    r = uv_tty_init(loop, &tty_out, 1, 0);
    CHECK_EQ(r, UV_EINVAL);
  }

  if (strcmp(in_kind, "tty") == 0)
    test_tty_in();
  else if (strcmp(in_kind, "pipe") == 0)
    test_pipe_in();
  else
    test_file_in();

  snprintf(line, sizeof(line), "read %zu bytes, checksum %08x\n", nread_total, sum);
  write_out(line);
  write_out(strcmp(in_kind, "tty") == 0 ? "pass t3-tty\r\n" : "pass t3-tty\n");
  if (strcmp(out_kind, "file") != 0)
    uv_close(strcmp(out_kind, "tty") == 0 ? (uv_handle_t*) &tty_out
                                          : (uv_handle_t*) &pipe_out, NULL);
  uv_run(loop, UV_RUN_DEFAULT);
  CHECK_EQ(uv_loop_close(loop), 0);
  return 0;
}
