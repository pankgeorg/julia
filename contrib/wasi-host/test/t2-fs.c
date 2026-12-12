/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* uv_fs_*: open, read, write, stat, readdir, rename, unlink and friends,
 * synchronous and through the thread pool; short reads; errno mapping. */

#include "check.h"
#include <fcntl.h>

static uv_loop_t* loop;
static char dir[256];

static const char* in_dir(const char* name) {
  static char buf[4][512];
  static int i;
  i = (i + 1) % 4;
  snprintf(buf[i], sizeof(buf[i]), "%s/%s", dir, name);
  return buf[i];
}

static int sync_open(const char* path, int flags, int mode) {
  uv_fs_t req;
  int r = uv_fs_open(NULL, &req, path, flags, mode, NULL);
  if (r == 0)
    r = (int) req.result;
  uv_fs_req_cleanup(&req);
  return r;
}

static int sync_close(int fd) {
  uv_fs_t req;
  int r = uv_fs_close(NULL, &req, fd, NULL);
  uv_fs_req_cleanup(&req);
  return r;
}

static void test_mkdtemp(void) {
  uv_fs_t req;
  CHECK_EQ(uv_fs_mkdtemp(NULL, &req, "uv-fs-XXXXXX", NULL), 0);
  snprintf(dir, sizeof(dir), "%s", req.path);
  CHECK(strncmp(dir, "uv-fs-", sizeof("uv-fs-") - 1) == 0 && strcmp(dir, "uv-fs-XXXXXX") != 0);
  uv_fs_req_cleanup(&req);
  OK("mkdtemp");
}

static void test_write_read(void) {
  uv_fs_t req;
  uv_buf_t bufs[3];
  char out[64];
  int fd;

  fd = sync_open(in_dir("a.txt"), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  CHECK(fd >= 0);
  bufs[0] = uv_buf_init("hello ", 6);
  bufs[1] = uv_buf_init("wasm ", 5);
  bufs[2] = uv_buf_init("world\n", 6);
  CHECK_EQ(uv_fs_write(NULL, &req, fd, bufs, 3, -1, NULL), 17);
  uv_fs_req_cleanup(&req);
  bufs[0] = uv_buf_init("W", 1);
  CHECK_EQ(uv_fs_write(NULL, &req, fd, bufs, 1, 6, NULL), 1);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(sync_close(fd), 0);
  OK("write (writev and pwrite)");

  fd = sync_open(in_dir("a.txt"), O_RDONLY, 0);
  CHECK(fd >= 0);
  memset(out, 0, sizeof(out));
  bufs[0] = uv_buf_init(out, 4);
  bufs[1] = uv_buf_init(out + 4, 60);
  CHECK_EQ(uv_fs_read(NULL, &req, fd, bufs, 2, -1, NULL), 17);
  uv_fs_req_cleanup(&req);
  CHECK(memcmp(out, "hello Wasm world\n", 17) == 0);
  bufs[0] = uv_buf_init(out, sizeof(out));
  CHECK_EQ(uv_fs_read(NULL, &req, fd, bufs, 1, -1, NULL), 0);
  uv_fs_req_cleanup(&req);
  OK("read (readv), then 0 at end of file");

  bufs[0] = uv_buf_init(out, sizeof(out));
  CHECK_EQ(uv_fs_read(NULL, &req, fd, bufs, 1, 12, NULL), 5);
  uv_fs_req_cleanup(&req);
  CHECK(memcmp(out, "orld\n", 5) == 0);
  CHECK_EQ(uv_fs_read(NULL, &req, fd, bufs, 1, 100, NULL), 0);
  uv_fs_req_cleanup(&req);
  OK("short pread at an offset; pread past the end");
  CHECK_EQ(sync_close(fd), 0);
}

static void test_stat(void) {
  uv_fs_t req;
  int fd;

  CHECK_EQ(uv_fs_stat(NULL, &req, in_dir("a.txt"), NULL), 0);
  CHECK_EQ(req.statbuf.st_size, 17);
  CHECK(S_ISREG(req.statbuf.st_mode));
  CHECK(req.statbuf.st_mtim.tv_sec > 1600000000);
  uv_fs_req_cleanup(&req);

  CHECK_EQ(uv_fs_stat(NULL, &req, dir, NULL), 0);
  CHECK(S_ISDIR(req.statbuf.st_mode));
  uv_fs_req_cleanup(&req);

  fd = sync_open(in_dir("a.txt"), O_RDWR, 0);
  CHECK_EQ(uv_fs_ftruncate(NULL, &req, fd, 5, NULL), 0);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_fstat(NULL, &req, fd, NULL), 0);
  CHECK_EQ(req.statbuf.st_size, 5);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_fsync(NULL, &req, fd, NULL), 0);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(sync_close(fd), 0);

  CHECK_EQ(uv_fs_utime(NULL, &req, in_dir("a.txt"), 1000000000.5, 1200000000.25, NULL), 0);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_stat(NULL, &req, in_dir("a.txt"), NULL), 0);
  CHECK_EQ(req.statbuf.st_mtim.tv_sec, 1200000000);
  CHECK_EQ(req.statbuf.st_atim.tv_sec, 1000000000);
  uv_fs_req_cleanup(&req);

  CHECK_EQ(uv_fs_access(NULL, &req, in_dir("a.txt"), R_OK, NULL), 0);
  uv_fs_req_cleanup(&req);
  OK("stat, fstat, ftruncate, fsync, utime, access");
}

static void test_dirs(void) {
  uv_fs_t req;
  uv_dirent_t ent;
  uv_dirent_t ents[8];
  uv_dir_t* d;
  int seen;
  int n;

  CHECK_EQ(uv_fs_mkdir(NULL, &req, in_dir("sub"), 0755, NULL), 0);
  uv_fs_req_cleanup(&req);
  CHECK(sync_close(sync_open(in_dir("sub/x"), O_WRONLY | O_CREAT, 0644)) == 0);
  CHECK(sync_close(sync_open(in_dir("sub/y"), O_WRONLY | O_CREAT, 0644)) == 0);

  CHECK_EQ(uv_fs_scandir(NULL, &req, in_dir("sub"), 0, NULL), 2);
  seen = 0;
  while (uv_fs_scandir_next(&req, &ent) != UV_EOF) {
    CHECK_EQ(ent.type, UV_DIRENT_FILE);
    seen |= strcmp(ent.name, "x") == 0 ? 1 : strcmp(ent.name, "y") == 0 ? 2 : 4;
  }
  CHECK_EQ(seen, 3);
  uv_fs_req_cleanup(&req);

  CHECK_EQ(uv_fs_scandir(NULL, &req, dir, 0, NULL), 2);
  seen = 0;
  while (uv_fs_scandir_next(&req, &ent) != UV_EOF)
    if (strcmp(ent.name, "sub") == 0) {
      CHECK_EQ(ent.type, UV_DIRENT_DIR);
      seen = 1;
    }
  CHECK(seen);
  uv_fs_req_cleanup(&req);

  CHECK_EQ(uv_fs_opendir(NULL, &req, in_dir("sub"), NULL), 0);
  d = req.ptr;
  uv_fs_req_cleanup(&req);
  d->dirents = ents;
  d->nentries = 8;
  n = uv_fs_readdir(NULL, &req, d, NULL);
  CHECK_EQ(n, 2);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_readdir(NULL, &req, d, NULL), 0);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_closedir(NULL, &req, d, NULL), 0);
  uv_fs_req_cleanup(&req);
  OK("mkdir, scandir, opendir/readdir/closedir");
}

static void test_rename_unlink_links(void) {
  uv_fs_t req;

  CHECK_EQ(uv_fs_rename(NULL, &req, in_dir("a.txt"), in_dir("b.txt"), NULL), 0);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_stat(NULL, &req, in_dir("a.txt"), NULL), UV_ENOENT);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_stat(NULL, &req, in_dir("b.txt"), NULL), 0);
  uv_fs_req_cleanup(&req);

  CHECK_EQ(uv_fs_symlink(NULL, &req, "b.txt", in_dir("l"), 0, NULL), 0);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_readlink(NULL, &req, in_dir("l"), NULL), 0);
  CHECK(strcmp(req.ptr, "b.txt") == 0);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_lstat(NULL, &req, in_dir("l"), NULL), 0);
  CHECK(S_ISLNK(req.statbuf.st_mode));
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_link(NULL, &req, in_dir("b.txt"), in_dir("h"), NULL), 0);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_stat(NULL, &req, in_dir("b.txt"), NULL), 0);
  CHECK_EQ(req.statbuf.st_nlink, 2);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_copyfile(NULL, &req, in_dir("b.txt"), in_dir("c.txt"), 0, NULL), 0);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_stat(NULL, &req, in_dir("c.txt"), NULL), 0);
  CHECK_EQ(req.statbuf.st_size, 5);
  uv_fs_req_cleanup(&req);

  CHECK_EQ(uv_fs_unlink(NULL, &req, in_dir("b.txt"), NULL), 0);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_unlink(NULL, &req, in_dir("b.txt"), NULL), UV_ENOENT);
  uv_fs_req_cleanup(&req);
  OK("rename, symlink, readlink, lstat, link, copyfile, unlink");
}

static void test_errors(void) {
  uv_fs_t req;
  uv_buf_t buf;
  char c;

  CHECK_EQ(sync_open(in_dir("missing"), O_RDONLY, 0), UV_ENOENT);
  CHECK_EQ(sync_open(in_dir("sub/x"), O_WRONLY | O_CREAT | O_EXCL, 0644), UV_EEXIST);
  CHECK_EQ(sync_open(in_dir("sub"), O_WRONLY, 0), UV_EISDIR);
  CHECK_EQ(sync_open(in_dir("sub/x/y"), O_RDONLY, 0), UV_ENOTDIR);
  CHECK_EQ(uv_fs_mkdir(NULL, &req, in_dir("sub"), 0755, NULL), UV_EEXIST);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_rmdir(NULL, &req, in_dir("sub"), NULL), UV_ENOTEMPTY);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_unlink(NULL, &req, in_dir("sub"), NULL), UV_EISDIR);
  uv_fs_req_cleanup(&req);
  buf = uv_buf_init(&c, 1);
  CHECK_EQ(uv_fs_read(NULL, &req, 9999, &buf, 1, -1, NULL), UV_EBADF);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_scandir(NULL, &req, in_dir("missing"), 0, NULL), UV_ENOENT);
  uv_fs_req_cleanup(&req);
  OK("errno mapping: ENOENT EEXIST EISDIR ENOTDIR ENOTEMPTY EBADF");
}

static int async_steps;
static uv_fs_t areq;
static char abuf[16];

static void async_after_unlink(uv_fs_t* req) {
  CHECK_EQ(req->result, 0);
  uv_fs_req_cleanup(req);
  async_steps++;
}

static void async_after_read(uv_fs_t* req) {
  CHECK_EQ(req->result, 5);
  CHECK(memcmp(abuf, "hello", 5) == 0);
  uv_fs_req_cleanup(req);
  async_steps++;
  CHECK_EQ(uv_fs_unlink(loop, &areq, in_dir("c.txt"), async_after_unlink), 0);
}

static void async_after_open(uv_fs_t* req) {
  uv_buf_t buf;
  CHECK(req->result >= 0);
  buf = uv_buf_init(abuf, sizeof(abuf));
  uv_fs_req_cleanup(req);
  async_steps++;
  CHECK_EQ(uv_fs_read(loop, &areq, (uv_os_fd_t) req->result, &buf, 1, 0, async_after_read), 0);
}

static void test_async(void) {
  CHECK_EQ(uv_fs_open(loop, &areq, in_dir("c.txt"), O_RDONLY, 0, async_after_open), 0);
  CHECK_EQ(async_steps, 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(async_steps, 3);
  OK("asynchronous open, read, unlink through the thread pool");
}

static uv_fs_event_t watch;
static uv_timer_t watch_timer;
static int watch_seen;

static void watch_cb(uv_fs_event_t* h, const char* filename, int events, int status) {
  CHECK_EQ(status, 0);
  CHECK(events & (UV_RENAME | UV_CHANGE));
  if (filename == NULL || strcmp(filename, "watched.txt") != 0)
    return;
  watch_seen++;
  uv_close((uv_handle_t*) &watch, NULL);
  uv_close((uv_handle_t*) &watch_timer, NULL);
}

static void watch_create(uv_timer_t* t) {
  CHECK(sync_close(sync_open(in_dir("watched.txt"), O_WRONLY | O_CREAT, 0644)) == 0);
  uv_timer_start(t, (uv_timer_cb) abort, 5000, 0);
}

static void test_fs_event(void) {
  uv_fs_t req;

  CHECK_EQ(uv_fs_event_init(loop, &watch), 0);
  CHECK_EQ(uv_fs_event_start(&watch, watch_cb, dir, 0), 0);
  CHECK_EQ(uv_timer_init(loop, &watch_timer), 0);
  CHECK_EQ(uv_timer_start(&watch_timer, watch_create, 50, 0), 0);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  CHECK_EQ(watch_seen, 1);
  CHECK_EQ(uv_fs_unlink(NULL, &req, in_dir("watched.txt"), NULL), 0);
  uv_fs_req_cleanup(&req);
  OK("uv_fs_event reports a file created in a watched directory");
}

static void cleanup(void) {
  const char* names[] = { "sub/x", "sub/y", "l", "h" };
  uv_fs_t req;
  size_t i;

  for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    uv_fs_unlink(NULL, &req, in_dir(names[i]), NULL);
    uv_fs_req_cleanup(&req);
  }
  CHECK_EQ(uv_fs_rmdir(NULL, &req, in_dir("sub"), NULL), 0);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_rmdir(NULL, &req, dir, NULL), 0);
  uv_fs_req_cleanup(&req);
  OK("cleanup, rmdir");
}

int main(void) {
  test_init();
  loop = uv_default_loop();
  test_mkdtemp();
  test_write_read();
  test_stat();
  test_dirs();
  test_rename_unlink_links();
  test_errors();
  test_async();
  test_fs_event();
  cleanup();
  CHECK_EQ(uv_loop_close(loop), 0);
  printf("pass t2-fs (%d-bit pointers)\n", (int) (8 * sizeof(void*)));
  return 0;
}
