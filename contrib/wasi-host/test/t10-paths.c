/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* Paths cannot leave a preopened directory. Run with only the host
 * directory TEST_BOX preopened as /box, from inside it; TEST_OUTSIDE is a
 * host directory beside it holding the files "secret" and "sock". Checks
 * escapes through "..", absolute and relative symbolic links, and the
 * targets of rename and link; through a directory descriptor whose
 * directory was moved and replaced by a link; through the host interface's
 * path records with the follow flag clear; through a recursive watch and
 * the removal of a local socket whose directory was moved; that links
 * inside the box work; that a local socket's relative name and a watched
 * path resolve against the module's working directory; that processes
 * and the host's environment are refused. With TEST_PROCESSES set (run
 * with --allow-processes) it checks instead that a child gets the module's
 * working directory and environment, also when the request names
 * neither. */

#include "check.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <sys/stat.h>
#include "wasi-host.h"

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

static void test_removed_cwd(void) {
  const char cwd_path[] = "/box/removed-cwd";
  char cwd[256];
  size_t len = sizeof(cwd);
  struct stat st, dot;
  DIR* dir;
  struct dirent* entry;
  uv_fs_event_t watch;
  uv_pipe_t socket;
  unsigned mode;
  int fd;

  CHECK_EQ(FS(uv_fs_mkdir(NULL, &req_, "/box/search-only", 0111, NULL)), 0);
  CHECK_EQ(chdir("search-only"), 0);
  CHECK_EQ(FS(uv_fs_rmdir(NULL, &req_, "/box/search-only", NULL)), 0);
  CHECK_EQ(uv_cwd(cwd, &len), UV_ENOENT);
  CHECK_EQ(uv_chdir("/box"), 0);

  CHECK_EQ(FS(uv_fs_mkdir(NULL, &req_, cwd_path, 0755, NULL)), 0);
  CHECK_EQ(chdir("removed-cwd"), 0);
  CHECK_EQ(stat(".", &st), 0);
  CHECK_EQ(uv_chdir("/box/missing"), UV_ENOENT);
  CHECK_EQ(FS(uv_fs_rmdir(NULL, &req_, cwd_path, NULL)), 0);
  CHECK_EQ(uv_cwd(cwd, &len), UV_ENOENT);
  CHECK(getcwd(cwd, sizeof(cwd)) == NULL && errno == ENOENT);
  CHECK_EQ(FS(uv_fs_scandir(NULL, &req_, cwd_path, 0, NULL)), UV_ENOENT);

  CHECK_EQ(FS(uv_fs_mkdir(NULL, &req_, cwd_path, 0755, NULL)), 0);
  fd = open("/box/removed-cwd/file", O_CREAT | O_WRONLY, 0644);
  CHECK(fd >= 0);
  CHECK_EQ(close(fd), 0);
  CHECK_EQ(open_read("file"), UV_ENOENT);
  CHECK_EQ(open_read("./file"), UV_ENOENT);
  CHECK(open("file", O_RDONLY) == -1 && errno == ENOENT);
  CHECK_EQ(stat_mode("file", 1, &mode), UV_ENOENT);
  CHECK_EQ(FS(uv_fs_mkdir(NULL, &req_, "new", 0700, NULL)), UV_ENOENT);
  CHECK_EQ(FS(uv_fs_unlink(NULL, &req_, "file", NULL)), UV_ENOENT);
  CHECK_EQ(uv_fs_event_init(loop, &watch), 0);
  CHECK_EQ(uv_fs_event_start(&watch, NULL, "file", 0), UV_ENOENT);
  uv_close((uv_handle_t*) &watch, NULL);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);

  CHECK_EQ(stat("./", &dot), 0);
  CHECK_EQ(st.st_ino, dot.st_ino);
  CHECK_EQ(dot.st_nlink, 0);
  CHECK_EQ(uv_chdir("./"), 0);
  CHECK_EQ(uv_cwd(cwd, &len), UV_ENOENT);
  CHECK_EQ(FS(uv_fs_scandir(NULL, &req_, ".", 0, NULL)), 0);
  CHECK_EQ(FS(uv_fs_scandir(NULL, &req_, "./", 0, NULL)), 0);
  dir = opendir("./");
  CHECK(dir != NULL);
  while ((entry = readdir(dir)) != NULL)
    CHECK(strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0);
  CHECK_EQ(closedir(dir), 0);
  CHECK_EQ(FS(uv_fs_scandir(NULL, &req_, cwd_path, 0, NULL)), 1);
  CHECK_EQ(uv_pipe_init(loop, &socket, 0), 0);
  CHECK_EQ(uv_pipe_bind(&socket, "../parent.sock"), 0);
  CHECK_EQ(stat_mode("/box/parent.sock", 0, &mode), 0);
  CHECK(S_ISSOCK(mode));
  uv_close((uv_handle_t*) &socket, NULL);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);

  CHECK_EQ(chdir(".."), 0);
  CHECK_EQ(uv_cwd(cwd, &len), 0);
  CHECK(strcmp(cwd, "/box") == 0);
  CHECK_EQ(chdir(cwd_path), 0);
  CHECK_EQ(open_read("file"), 0);
  CHECK_EQ(uv_chdir("/box"), 0);
  CHECK_EQ(FS(uv_fs_unlink(NULL, &req_, "/box/removed-cwd/file", NULL)), 0);
  CHECK_EQ(FS(uv_fs_rmdir(NULL, &req_, cwd_path, NULL)), 0);
  OK("an unlinked cwd stays empty even if its pathname is reused");
}

static void test_renamed_cwd(void) {
  char cwd[256];
  char* allocated;
  size_t len = sizeof(cwd);
  int fd;

  CHECK_EQ(FS(uv_fs_mkdir(NULL, &req_, "before", 0755, NULL)), 0);
  CHECK_EQ(uv_chdir("before"), 0);
  fd = open("kept", O_CREAT | O_WRONLY, 0600);
  CHECK(fd >= 0);
  CHECK_EQ(close(fd), 0);
  CHECK_EQ(FS(uv_fs_rename(NULL, &req_, "/box/before", "/box/after", NULL)), 0);
  CHECK_EQ(FS(uv_fs_mkdir(NULL, &req_, "/box/before", 0755, NULL)), 0);
  CHECK_EQ(uv_cwd(cwd, &len), 0);
  CHECK(strcmp(cwd, "/box/after") == 0);
  CHECK(getcwd(cwd, sizeof(cwd)) == cwd && strcmp(cwd, "/box/after") == 0);
  allocated = getcwd(NULL, 0);
  CHECK(allocated != NULL && strcmp(allocated, "/box/after") == 0);
  free(allocated);
  CHECK_EQ(open_read("kept"), 0);
  CHECK_EQ(FS(uv_fs_scandir(NULL, &req_, "./", 0, NULL)), 1);
  CHECK_EQ(open_read("../../outside/secret"), UV_EPERM);
  CHECK_EQ(chdir("."), 0);
  CHECK_EQ(FS(uv_fs_unlink(NULL, &req_, "./kept", NULL)), 0);
  CHECK_EQ(uv_chdir("/box"), 0);
  CHECK_EQ(FS(uv_fs_rmdir(NULL, &req_, "after", NULL)), 0);
  CHECK_EQ(FS(uv_fs_rmdir(NULL, &req_, "before", NULL)), 0);
  OK("rename preserves cwd identity and confinement");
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

/* A directory descriptor keeps naming the directory it opened: once that
 * has moved and its old name is a link out of the box, the descriptor
 * fails with ESTALE rather than follow the name. */
static void test_moved_directory(void) {
  struct stat st;
  int d, a, f;
  DIR* dir;

  FS(uv_fs_mkdir(NULL, &req_, "d1", 0755, NULL));
  f = FS(uv_fs_open(NULL, &req_, "d1/mine", O_CREAT | O_WRONLY, 0644, NULL));
  CHECK(f >= 0);
  CHECK_EQ(FS(uv_fs_close(NULL, &req_, f, NULL)), 0);
  d = open("d1", O_RDONLY | O_DIRECTORY);
  CHECK(d >= 0);
  CHECK_EQ(fstatat(d, "mine", &st, 0), 0);
  CHECK_EQ(FS(uv_fs_rename(NULL, &req_, "d1", "d2", NULL)), 0);
  CHECK_EQ(FS(uv_fs_symlink(NULL, &req_, "../outside", "d1", 0, NULL)), 0);
  errno = 0;
  CHECK_EQ(openat(d, "secret", O_RDONLY), -1);
  CHECK_EQ(errno, ESTALE);
  CHECK_EQ(fstatat(d, "secret", &st, 0), -1);
  CHECK_EQ(errno, ESTALE);
  CHECK_EQ(openat(d, "stolen", O_CREAT | O_WRONLY, 0644), -1);
  CHECK_EQ(errno, ESTALE);
  /* The C library reads the directory in fdopendir or in readdir. */
  errno = 0;
  dir = fdopendir(d);
  if (dir != NULL) {
    CHECK(readdir(dir) == NULL);
    closedir(dir);
  } else {
    close(d);
  }
  CHECK_EQ(errno, ESTALE);
  /* Moved within the box, without a link: stale as well. */
  d = open("d2", O_RDONLY | O_DIRECTORY);
  CHECK(d >= 0);
  CHECK_EQ(FS(uv_fs_rename(NULL, &req_, "d2", "d3", NULL)), 0);
  CHECK_EQ(openat(d, "mine", O_RDONLY), -1);
  CHECK_EQ(errno, ESTALE);
  close(d);
  /* Not moved: works. */
  a = open("a", O_RDONLY | O_DIRECTORY);
  CHECK(a >= 0);
  f = openat(a, "f", O_RDONLY);
  CHECK(f >= 0);
  close(f);
  close(a);
  OK("a directory descriptor whose directory moved is stale");
}

/* The host interface's path records, with UV__WASI_PATH_FOLLOW clear:
 * ACCESS and STATFS cannot act on a link itself, so the host follows it
 * (and refuses to leave the box) whatever the flag says. */
static void test_path_records(void) {
  struct {
    uv__wasi_path_t path;
    uint32_t mode, pad;
  } r;
  unsigned char res[sizeof(uv__wasi_statfs_t)];
  int d = open(".", O_RDONLY | O_DIRECTORY);
  const char* names[] = { "esc_abs", "esc_moved", "ok_rel" };
  int want[] = { UV_EPERM, UV_EPERM, 0 };
  int i;

  CHECK(d >= 0);
  for (i = 0; i < 3; i++) {
    memset(&r, 0, sizeof(r));
    r.path.fd = d;
    r.path.flags = 0;
    r.path.path = (uintptr_t) names[i];
    r.path.path_len = strlen(names[i]);
    r.mode = UV__WASI_ACCESS_R;
    CHECK_EQ(uv__wasi_host_io(UV__WASI_OP_ACCESS, &r, sizeof(r), NULL, 0, 0), want[i]);
    CHECK_EQ(uv__wasi_host_io(UV__WASI_OP_STATFS, &r.path, sizeof(r.path), res, sizeof(res), 0),
             want[i]);
  }
  close(d);
  OK("ACCESS and STATFS follow a final link inside the box only");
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

  /* The host removes a socket's name when the socket closes, in the
   * directory it was made in, even after that directory moved and its old
   * name became a link out of the box (where a file "sock" must stay). */
  FS(uv_fs_mkdir(NULL, &req_, "sd", 0755, NULL));
  CHECK_EQ(uv_pipe_init(loop, &server, 0), 0);
  CHECK_EQ(uv_pipe_bind(&server, "sd/sock"), 0);
  CHECK_EQ(uv_listen((uv_stream_t*) &server, 1, connection_cb), 0);
  CHECK_EQ(FS(uv_fs_rename(NULL, &req_, "sd", "sd2", NULL)), 0);
  CHECK_EQ(FS(uv_fs_symlink(NULL, &req_, outside, "sd", 0, NULL)), 0);
  CHECK_EQ(stat_mode("sd2/sock", 0, &mode), 0);
  uv_close((uv_handle_t*) &server, closed_cb);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(stat_mode("sd2/sock", 0, &mode), UV_ENOENT);
  OK("a local socket's name is removed where it was made");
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
  /* The host's recursive watcher follows links: refused in a box. */
  CHECK_EQ(uv_fs_event_start(&ev, fs_event_cb, "a", UV_FS_EVENT_RECURSIVE), UV_ENOTSUP);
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

/* A SPAWN request with neither working directory nor environment: the
 * child gets the module's (/box, and TEST_BOX but not HOME). */
static void test_spawn_defaults(void) {
  char* args[] = { "/bin/sh", "-c", "pwd -P; echo \"$TEST_BOX:$HOME\"", NULL };
  uv__wasi_stdio_t stdio[3];
  uv__wasi_spawn_req_t req;
  uint64_t pid, token = 0;
  struct timespec ts = { 0, 20 * 1000000L };
  char want[2048], got[2048];
  int fd, i, n = 0;

  fd = FS(uv_fs_open(NULL, &req_, "spawn.out", O_CREAT | O_TRUNC | O_WRONLY, 0644, NULL));
  CHECK(fd >= 0);
  memset(stdio, 0, sizeof(stdio));
  stdio[1].mode = UV__WASI_STDIO_FD;
  stdio[1].fd = fd;
  stdio[2].mode = UV__WASI_STDIO_FD;
  stdio[2].fd = 2;
  memset(&req, 0, sizeof(req));
  req.file = (uintptr_t) args[0];
  req.argv = (uintptr_t) args;
  req.argc = 3;
  req.stdio = (uintptr_t) stdio;
  req.stdio_count = 3;
  req.uid = UINT32_MAX;
  req.gid = UINT32_MAX;
  req.exit_token = UV__WASI_TOKEN(&token);
  CHECK_EQ(uv__wasi_io_sync(UV__WASI_OP_SPAWN, &req, sizeof(req), NULL, 0, &pid), 0);
  CHECK_EQ(FS(uv_fs_close(NULL, &req_, fd, NULL)), 0);
  snprintf(want, sizeof(want), "%s\n%s:\n", box, box);
  for (i = 0; i < 250; i++) {
    fd = FS(uv_fs_open(NULL, &req_, "spawn.out", O_RDONLY, 0, NULL));
    CHECK(fd >= 0);
    n = (int) read(fd, got, sizeof(got) - 1);
    CHECK_EQ(FS(uv_fs_close(NULL, &req_, fd, NULL)), 0);
    if (n == (int) strlen(want))
      break;
    nanosleep(&ts, NULL);
  }
  got[n < 0 ? 0 : n] = 0;
  if (strcmp(got, want) != 0) {
    fprintf(stderr, "child wrote \"%s\", expected \"%s\"\n", got, want);
    CHECK(0);
  }
  CHECK_EQ(uv__wasi_host_io(UV__WASI_OP_FORGET, &token, sizeof(token), NULL, 0, 0), 0);
  OK("a child without working directory or environment gets the module's");
}

static void test_spawn_removed_cwd(char* self) {
  uv_process_options_t o = {0};
  uv_process_t proc;
  char* args[] = { "/bin/sh", "-c",
                  "test \"$(/usr/bin/stat -c %h .)\" = 0 && test ! -e replacement", NULL };
  char* own_args[] = { self, NULL };
  const char* dirs[] = { NULL, "./" };
  int fd;

  CHECK_EQ(FS(uv_fs_mkdir(NULL, &req_, "gone", 0755, NULL)), 0);
  CHECK_EQ(uv_chdir("gone"), 0);
  CHECK_EQ(FS(uv_fs_rmdir(NULL, &req_, "/box/gone", NULL)), 0);
  CHECK_EQ(FS(uv_fs_mkdir(NULL, &req_, "/box/gone", 0755, NULL)), 0);
  fd = open("/box/gone/replacement", O_CREAT | O_WRONLY, 0600);
  CHECK(fd >= 0);
  CHECK_EQ(close(fd), 0);

  o.file = args[0];
  o.args = args;
  o.exit_cb = exit_cb;
  for (size_t i = 0; i < sizeof(dirs) / sizeof(*dirs); i++) {
    o.cwd = dirs[i];
    exit_status = -1;
    CHECK_EQ(uv_spawn(loop, &proc, &o), 0);
    CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
    CHECK_EQ(exit_status, 0);
  }
  o.file = self;
  o.args = own_args;
  o.cwd = NULL;
  CHECK_EQ(uv_spawn(loop, &proc, &o), UV_ENOENT);
  CHECK_EQ(uv_chdir(".."), 0);
  OK("default and relative spawn inherit a detached cwd");
}

/* Confined without --allow-processes and --host-env. */
static void test_processes_refused(void) {
  uv_process_t proc;
  uv_process_options_t o;
  char* args[] = { "/bin/true", NULL };

  memset(&o, 0, sizeof(o));
  o.file = args[0];
  o.args = args;
  CHECK_EQ(uv_spawn(loop, &proc, &o), UV_EPERM);
  CHECK_EQ(uv_kill(1, 0), UV_EPERM);
  /* A signal to itself stays in the module. */
  CHECK_EQ(uv_kill(uv_os_getpid(), 0), 0);
  CHECK(getenv("HOME") == NULL);
  CHECK(getenv("PATH") == NULL);
  OK("processes and the host's environment are refused");
}

int main(int argc, char** argv) {
  CHECK(argc > 0);
  test_init();
  loop = uv_default_loop();
  box = getenv("TEST_BOX");
  outside = getenv("TEST_OUTSIDE");
  CHECK(box != NULL && outside != NULL);
  if (getenv("TEST_PROCESSES") != NULL) {
    FS(uv_fs_mkdir(NULL, &req_, "a", 0755, NULL));
    test_spawn_cwd();
    test_spawn_defaults();
    test_spawn_removed_cwd(argv[0]);
    return 0;
  }
  setup();
  test_removed_cwd();
  test_renamed_cwd();
  test_escapes();
  test_rename_link_targets();
  test_inside();
  test_moved_directory();
  test_path_records();
  test_local_socket();
  test_watch();
  test_processes_refused();
  return 0;
}
