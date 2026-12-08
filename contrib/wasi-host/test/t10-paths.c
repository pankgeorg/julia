/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* Paths cannot leave a preopened directory. Run with only the host
 * directory TEST_BOX preopened as /box, from inside it; TEST_OUTSIDE is a
 * host directory beside it holding the file "secret". Checks escapes
 * through "..", absolute and relative symbolic links, and the targets of
 * rename and link; that links inside the box work; that a local socket's
 * relative name, a watched path and a child's working directory resolve
 * against the module's working directory. */

#include "check.h"
#include <fcntl.h>
#include <sys/stat.h>

static uv_loop_t* loop;
static const char* box;
static const char* outside;

#define FS(call)                                                          \
  ({                                                                      \
    uv_fs_t req_;                                                         \
    int r_ = call;                                                        \
    if (r_ == 0) r_ = (int) req_.result;                                  \
    uv_fs_req_cleanup(&req_);                                             \
    r_;                                                                   \
  })

static int open_read(const char* path) {
  int fd = FS(uv_fs_open(NULL, &req_, path, O_RDONLY, 0, NULL));
  if (fd >= 0)
    CHECK_EQ(FS(uv_fs_close(NULL, &req_, fd, NULL)), 0);
  return fd < 0 ? fd : 0;
}

static int stat_mode(const char* path, int follow, unsigned* mode) {
  uv_fs_t req;
  int r = follow ? uv_fs_stat(NULL, &req, path, NULL) : uv_fs_lstat(NULL, &req, path, NULL);
  if (r == 0)
    *mode = (unsigned) req.statbuf.st_mode;
  uv_fs_req_cleanup(&req);
  return r;
}

static char* join(const char* a, const char* b) {
  static char buf[4][1024];
  static int i;
  i = (i + 1) % 4;
  snprintf(buf[i], sizeof(buf[i]), "%s/%s", a, b);
  return buf[i];
}

static void setup(void) {
  int fd;
  char cwd[256];
  size_t len = sizeof(cwd);

  CHECK_EQ(uv_cwd(cwd, &len), 0);
  CHECK(strcmp(cwd, "/box") == 0);
  FS(uv_fs_mkdir(NULL, &req_, "a", 0755, NULL));
  fd = FS(uv_fs_open(NULL, &req_, "a/f", O_CREAT | O_TRUNC | O_WRONLY, 0644, NULL));
  CHECK(fd >= 0);
  CHECK_EQ(FS(uv_fs_close(NULL, &req_, fd, NULL)), 0);
  /* Absolute link targets are the host's names. */
  CHECK_EQ(FS(uv_fs_symlink(NULL, &req_, outside, "esc_abs", 0, NULL)), 0);
  CHECK_EQ(FS(uv_fs_symlink(NULL, &req_, "../outside", "esc_rel", 0, NULL)), 0);
  CHECK_EQ(FS(uv_fs_symlink(NULL, &req_, "../../outside/secret", "a/esc_deep", 0, NULL)), 0);
  CHECK_EQ(FS(uv_fs_symlink(NULL, &req_, "a/f", "ok_rel", 0, NULL)), 0);
  CHECK_EQ(FS(uv_fs_symlink(NULL, &req_, join(box, "a/f"), "ok_abs", 0, NULL)), 0);
  CHECK_EQ(FS(uv_fs_symlink(NULL, &req_, "../a", "a/up", 0, NULL)), 0);
  CHECK_EQ(FS(uv_fs_symlink(NULL, &req_, "loop2", "loop1", 0, NULL)), 0);
  CHECK_EQ(FS(uv_fs_symlink(NULL, &req_, "loop1", "loop2", 0, NULL)), 0);
}

static void test_escapes(void) {
  unsigned mode;

  /* A path outside every preopen names nothing; the host resolves the
   * rest and keeps ".." and links inside the box. */
  CHECK_EQ(open_read(join(outside, "secret")), UV_ENOENT);
  CHECK_EQ(open_read("../outside/secret"), UV_EPERM);
  CHECK_EQ(open_read("a/../../outside/secret"), UV_EPERM);
  CHECK_EQ(open_read("/box/../outside/secret"), UV_EPERM);
  CHECK_EQ(open_read("esc_abs/secret"), UV_EPERM);
  CHECK_EQ(open_read("esc_rel/secret"), UV_EPERM);
  CHECK_EQ(open_read("a/esc_deep"), UV_EPERM);
  CHECK_EQ(stat_mode("esc_rel", 1, &mode), UV_EPERM);
  CHECK_EQ(stat_mode("esc_rel", 0, &mode), 0);
  CHECK(S_ISLNK(mode));
  CHECK_EQ(FS(uv_fs_access(NULL, &req_, "esc_abs/secret", F_OK, NULL)), UV_EPERM);
  CHECK_EQ(FS(uv_fs_chmod(NULL, &req_, "esc_abs/secret", 0777, NULL)), UV_EPERM);
  CHECK_EQ(FS(uv_fs_unlink(NULL, &req_, "esc_rel/secret", NULL)), UV_EPERM);
  CHECK_EQ(FS(uv_fs_mkdir(NULL, &req_, "esc_rel/new", 0755, NULL)), UV_EPERM);
  CHECK_EQ(open_read("loop1"), UV_ELOOP);
  OK("escapes through .., absolute and relative links");
}

static void test_rename_link_targets(void) {
  unsigned mode;

  CHECK_EQ(FS(uv_fs_rename(NULL, &req_, "a/f", "esc_rel/stolen", NULL)), UV_EPERM);
  CHECK_EQ(FS(uv_fs_rename(NULL, &req_, "esc_rel/secret", "taken", NULL)), UV_EPERM);
  CHECK_EQ(FS(uv_fs_link(NULL, &req_, "a/f", "esc_abs/hard", NULL)), UV_EPERM);
  CHECK_EQ(FS(uv_fs_link(NULL, &req_, "esc_abs/secret", "hard", NULL)), UV_EPERM);
  CHECK_EQ(FS(uv_fs_copyfile(NULL, &req_, "esc_abs/secret", "copy", 0, NULL)), UV_EPERM);
  CHECK_EQ(FS(uv_fs_copyfile(NULL, &req_, "a/f", "esc_abs/copy", 0, NULL)), UV_EPERM);
  /* The link itself, not its target, is renamed. */
  CHECK_EQ(FS(uv_fs_rename(NULL, &req_, "esc_rel", "esc_moved", NULL)), 0);
  CHECK_EQ(stat_mode("esc_moved", 0, &mode), 0);
  CHECK(S_ISLNK(mode));
  CHECK_EQ(stat_mode(join(outside, "stolen"), 0, &mode), UV_ENOENT);
  OK("rename and link targets");
}

static void test_inside(void) {
  unsigned mode;

  CHECK_EQ(open_read("ok_rel"), 0);
  CHECK_EQ(open_read("ok_abs"), 0);
  CHECK_EQ(open_read("a/up/up/up/f"), 0);
  CHECK_EQ(open_read("/box/a/up/f"), 0);
  CHECK_EQ(stat_mode("a/up/", 1, &mode), 0);
  CHECK(S_ISDIR(mode));
  CHECK_EQ(stat_mode("a/f/", 1, &mode), UV_ENOTDIR);
  CHECK_EQ(FS(uv_fs_link(NULL, &req_, "a/f", "a/hard", NULL)), 0);
  CHECK_EQ(FS(uv_fs_rename(NULL, &req_, "a/hard", "a/up/renamed", NULL)), 0);
  CHECK_EQ(open_read("a/renamed"), 0);
  OK("links that stay inside");
}

static void closed_cb(uv_handle_t* h) { (void) h; }
static int connected;
static void connect_cb(uv_connect_t* req, int status) {
  CHECK_EQ(status, 0);
  connected = 1;
  uv_close((uv_handle_t*) req->handle, closed_cb);
}
static void connection_cb(uv_stream_t* server, int status) {
  uv_pipe_t* c = malloc(sizeof(*c));
  CHECK_EQ(status, 0);
  CHECK_EQ(uv_pipe_init(loop, c, 0), 0);
  CHECK_EQ(uv_accept(server, (uv_stream_t*) c), 0);
  uv_close((uv_handle_t*) c, closed_cb);
  uv_close((uv_handle_t*) server, closed_cb);
}

static void test_local_socket(void) {
  uv_pipe_t server, client;
  uv_connect_t req;
  char name[256];
  size_t len = sizeof(name);
  unsigned mode;

  CHECK_EQ(uv_pipe_init(loop, &server, 0), 0);
  CHECK_EQ(uv_pipe_bind(&server, "a/sock"), 0);
  CHECK_EQ(stat_mode("a/sock", 0, &mode), 0);
  CHECK(S_ISSOCK(mode));
  CHECK_EQ(uv_pipe_getsockname(&server, name, &len), 0);
  CHECK(strcmp(name, "/box/a/sock") == 0);
  CHECK_EQ(uv_listen((uv_stream_t*) &server, 1, connection_cb), 0);
  CHECK_EQ(uv_pipe_init(loop, &client, 0), 0);
  uv_pipe_connect(&req, &client, "a/up/sock", connect_cb);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK(connected);

  CHECK_EQ(uv_pipe_init(loop, &server, 0), 0);
  CHECK_EQ(uv_pipe_bind(&server, "esc_abs/sock"), UV_EPERM);
  uv_close((uv_handle_t*) &server, closed_cb);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  OK("local socket names relative to the working directory");
}

static int changed;
static void fs_event_cb(uv_fs_event_t* h, const char* file, int events, int status) {
  CHECK_EQ(status, 0);
  (void) events;
  if (file != NULL && strcmp(file, "new") == 0) {
    changed = 1;
    uv_close((uv_handle_t*) h, closed_cb);
  }
}
static void touch_cb(uv_timer_t* t) {
  int fd = FS(uv_fs_open(NULL, &req_, "a/new", O_CREAT | O_WRONLY, 0644, NULL));
  CHECK(fd >= 0);
  CHECK_EQ(FS(uv_fs_close(NULL, &req_, fd, NULL)), 0);
  uv_close((uv_handle_t*) t, closed_cb);
}

static void test_watch(void) {
  uv_fs_event_t ev;
  uv_timer_t t;
  char path[256];
  size_t len = sizeof(path);

  CHECK_EQ(uv_fs_event_init(loop, &ev), 0);
  CHECK_EQ(uv_fs_event_start(&ev, fs_event_cb, "esc_abs", 0), UV_EPERM);
  CHECK_EQ(uv_fs_event_start(&ev, fs_event_cb, "a", 0), 0);
  CHECK_EQ(uv_fs_event_getpath(&ev, path, &len), 0);
  CHECK_EQ(uv_timer_init(loop, &t), 0);
  CHECK_EQ(uv_timer_start(&t, touch_cb, 100, 0), 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK(changed);
  OK("watching a relative path");
}

static char out[1024];
static size_t outlen;
static int64_t exit_status = -1;
static void alloc_cb(uv_handle_t* h, size_t size, uv_buf_t* buf) {
  (void) h; (void) size;
  *buf = uv_buf_init(out + outlen, (unsigned) (sizeof(out) - 1 - outlen));
}
static void read_cb(uv_stream_t* s, ssize_t n, const uv_buf_t* buf) {
  (void) buf;
  if (n > 0) outlen += n;
  if (n < 0) uv_close((uv_handle_t*) s, closed_cb);
}
static void exit_cb(uv_process_t* p, int64_t status, int sig) {
  (void) sig;
  exit_status = status;
  uv_close((uv_handle_t*) p, closed_cb);
}

static void test_spawn_cwd(void) {
  uv_process_t proc;
  uv_pipe_t pout;
  uv_process_options_t o;
  uv_stdio_container_t stdio[3];
  char* args[] = { "/bin/sh", "-c", "pwd -P", NULL };

  memset(&o, 0, sizeof(o));
  CHECK_EQ(uv_pipe_init(loop, &pout, 0), 0);
  stdio[0].flags = UV_IGNORE;
  stdio[1].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
  stdio[1].data.stream = (uv_stream_t*) &pout;
  stdio[2].flags = UV_INHERIT_FD;
  stdio[2].data.file = 2;
  o.file = args[0];
  o.args = args;
  o.cwd = "a";
  o.stdio = stdio;
  o.stdio_count = 3;
  o.exit_cb = exit_cb;
  CHECK_EQ(uv_spawn(loop, &proc, &o), 0);
  CHECK_EQ(uv_read_start((uv_stream_t*) &pout, alloc_cb, read_cb), 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(exit_status, 0);
  out[outlen] = 0;
  if (outlen > 0 && out[outlen - 1] == '\n')
    out[--outlen] = 0;
  CHECK(strcmp(out, join(box, "a")) == 0);
  OK("a child's working directory");
}

int main(void) {
  test_init();
  loop = uv_default_loop();
  box = getenv("TEST_BOX");
  outside = getenv("TEST_OUTSIDE");
  CHECK(box != NULL && outside != NULL);
  setup();
  test_escapes();
  test_rename_link_targets();
  test_inside();
  test_local_socket();
  test_watch();
  test_spawn_cwd();
  return 0;
}
