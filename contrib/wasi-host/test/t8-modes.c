/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* File modes and ownership through uv_fs_*: permission bits and owners in
 * stat/fstat/lstat, chmod/fchmod, the chown family, access, statfs, the
 * modes mkdir, open, mkdtemp, mkstemp and copyfile give, utime precision,
 * and the status of a pipe. The host's uid and umask come from the
 * environment: TEST_UID, TEST_UMASK (octal). TEST_ROOT_CHOWN_ERROR is
 * EINVAL when either target ID is unmapped, and defaults to EPERM. */

#include "check.h"
#include <fcntl.h>
#include <sys/stat.h>

static unsigned host_uid, mask;
static char dir[256];

static const char* in_dir(const char* name) {
  static char buf[4][512];
  static int i;
  i = (i + 1) % 4;
  snprintf(buf[i], sizeof(buf[i]), "%s/%s", dir, name);
  return buf[i];
}

static void keep(uv_stat_t* to, const uv_stat_t* from) {
  if (to != NULL)
    *to = *from;
}

/* Runs a synchronous uv_fs call naming its request req_, giving its result;
 * *st (if not NULL) gets the status. */
#define FS(call, st)                                                      \
  ({                                                                      \
    uv_fs_t req_;                                                         \
    int r_ = call;                                                        \
    if (r_ == 0) r_ = (int) req_.result;                                  \
    if (r_ >= 0) keep((st), &req_.statbuf);                               \
    uv_fs_req_cleanup(&req_);                                             \
    r_;                                                                   \
  })
#define NOST ((uv_stat_t*) NULL)

static uv_stat_t stat_of(const char* path) {
  uv_stat_t st;
  CHECK_EQ(FS(uv_fs_stat(NULL, &req_, path, NULL), &st), 0);
  return st;
}

static unsigned perm(uv_stat_t st) { return (unsigned) st.st_mode & 07777; }

static void test_create_modes(void) {
  uv_fs_t req;
  uv_stat_t st;
  int fd;

  CHECK_EQ(uv_fs_mkdtemp(NULL, &req, "uv-modes-XXXXXX", NULL), 0);
  snprintf(dir, sizeof(dir), "%s", req.path);
  uv_fs_req_cleanup(&req);
  st = stat_of(dir);
  CHECK(S_ISDIR(st.st_mode));
  CHECK_EQ(perm(st), 0700);
  CHECK_EQ(st.st_uid, UV_WASI_SYNTHETIC_ID);
  CHECK_EQ(st.st_gid, UV_WASI_SYNTHETIC_ID);

  fd = FS(uv_fs_open(NULL, &req_, in_dir("f"), O_CREAT | O_WRONLY, 0640, NULL), NOST);
  CHECK(fd >= 0);
  CHECK_EQ(FS(uv_fs_fstat(NULL, &req_, fd, NULL), &st), 0);
  CHECK(S_ISREG(st.st_mode));
  CHECK_EQ(perm(st), 0640 & ~mask);
  CHECK_EQ(st.st_uid, UV_WASI_SYNTHETIC_ID);
  CHECK_EQ(st.st_gid, UV_WASI_SYNTHETIC_ID);
  CHECK_EQ(st.st_nlink, 1);
  CHECK_EQ(FS(uv_fs_close(NULL, &req_, fd, NULL), NOST), 0);

  CHECK_EQ(FS(uv_fs_mkdir(NULL, &req_, in_dir("d"), 0751, NULL), NOST), 0);
  st = stat_of(in_dir("d"));
  CHECK(S_ISDIR(st.st_mode));
  CHECK_EQ(perm(st), 0751 & ~mask);

  CHECK_EQ(uv_fs_mkstemp(NULL, &req, in_dir("tXXXXXX"), NULL), 0);
  fd = (int) req.result;
  CHECK(fd >= 0);
  st = stat_of(req.path);
  CHECK_EQ(perm(st), 0600);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(FS(uv_fs_close(NULL, &req_, fd, NULL), NOST), 0);
  OK("modes of created files and directories");
}

static void test_chmod(void) {
  uv_stat_t st;
  int fd;

  CHECK_EQ(FS(uv_fs_chmod(NULL, &req_, in_dir("f"), 0604, NULL), NOST), 0);
  CHECK_EQ(perm(stat_of(in_dir("f"))), 0604);
  CHECK_EQ(FS(uv_fs_chmod(NULL, &req_, in_dir("f"), 04755, NULL), NOST), 0);
  CHECK_EQ(perm(stat_of(in_dir("f"))) & 0777, 0755);

  fd = FS(uv_fs_open(NULL, &req_, in_dir("f"), O_RDONLY, 0, NULL), NOST);
  CHECK(fd >= 0);
  CHECK_EQ(FS(uv_fs_fchmod(NULL, &req_, fd, 0620, NULL), NOST), 0);
  CHECK_EQ(FS(uv_fs_fstat(NULL, &req_, fd, NULL), &st), 0);
  CHECK_EQ(perm(st), 0620);
  CHECK_EQ(FS(uv_fs_close(NULL, &req_, fd, NULL), NOST), 0);

  CHECK_EQ(FS(uv_fs_chmod(NULL, &req_, in_dir("missing"), 0600, NULL), NOST), UV_ENOENT);

  /* copyfile gives the copy the source's mode. */
  CHECK_EQ(FS(uv_fs_chmod(NULL, &req_, in_dir("f"), 0654, NULL), NOST), 0);
  CHECK_EQ(FS(uv_fs_copyfile(NULL, &req_, in_dir("f"), in_dir("copy"), 0, NULL), NOST), 0);
  CHECK_EQ(perm(stat_of(in_dir("copy"))), 0654);
  OK("chmod and fchmod");
}

static void test_links(void) {
  uv_stat_t st;

  CHECK_EQ(FS(uv_fs_symlink(NULL, &req_, "f", in_dir("l"), 0, NULL), NOST), 0);
  CHECK_EQ(FS(uv_fs_lstat(NULL, &req_, in_dir("l"), NULL), &st), 0);
  CHECK(S_ISLNK(st.st_mode));
  CHECK_EQ(st.st_size, 1);
  CHECK_EQ(st.st_uid, UV_WASI_SYNTHETIC_ID);
  st = stat_of(in_dir("l"));
  CHECK(S_ISREG(st.st_mode));
  CHECK_EQ(perm(st), 0654);
  CHECK_EQ(FS(uv_fs_link(NULL, &req_, in_dir("f"), in_dir("h"), NULL), NOST), 0);
  CHECK_EQ(stat_of(in_dir("f")).st_nlink, 2);
  CHECK_EQ(stat_of(in_dir("f")).st_ino, stat_of(in_dir("h")).st_ino);
  OK("lstat and stat of links");
}

static void test_chown(void) {
  int fd;

  CHECK_EQ(FS(uv_fs_chown(NULL, &req_, in_dir("f"), UV_WASI_SYNTHETIC_ID, UV_WASI_SYNTHETIC_ID, NULL), NOST), 0);
  CHECK_EQ(FS(uv_fs_chown(NULL, &req_, in_dir("f"), -1, -1, NULL), NOST), 0);
  CHECK_EQ(FS(uv_fs_lchown(NULL, &req_, in_dir("l"), UV_WASI_SYNTHETIC_ID, -1, NULL), NOST), 0);
  fd = FS(uv_fs_open(NULL, &req_, in_dir("f"), O_RDONLY, 0, NULL), NOST);
  CHECK(fd >= 0);
  CHECK_EQ(FS(uv_fs_fchown(NULL, &req_, fd, -1, UV_WASI_SYNTHETIC_ID, NULL), NOST), 0);
  CHECK_EQ(FS(uv_fs_close(NULL, &req_, fd, NULL), NOST), 0);
  if (host_uid != 0) {
    const char* error = getenv("TEST_ROOT_CHOWN_ERROR");
    CHECK(error == NULL || strcmp(error, "EPERM") == 0 || strcmp(error, "EINVAL") == 0);
    int expected = error != NULL && strcmp(error, "EINVAL") == 0 ? UV_EINVAL : UV_EPERM;
    CHECK_EQ(FS(uv_fs_chown(NULL, &req_, in_dir("f"), 0, 0, NULL), NOST), expected);
  }
  CHECK_EQ(FS(uv_fs_chown(NULL, &req_, in_dir("missing"), UV_WASI_SYNTHETIC_ID, UV_WASI_SYNTHETIC_ID, NULL), NOST), UV_ENOENT);
  CHECK_EQ(stat_of(in_dir("f")).st_uid, UV_WASI_SYNTHETIC_ID);
  OK("chown, lchown and fchown");
}

static void test_access(void) {
  CHECK_EQ(FS(uv_fs_chmod(NULL, &req_, in_dir("f"), 0400, NULL), NOST), 0);
  CHECK_EQ(FS(uv_fs_access(NULL, &req_, in_dir("f"), F_OK, NULL), NOST), 0);
  CHECK_EQ(FS(uv_fs_access(NULL, &req_, in_dir("f"), R_OK, NULL), NOST), 0);
  if (host_uid != 0) {
    CHECK_EQ(FS(uv_fs_access(NULL, &req_, in_dir("f"), W_OK, NULL), NOST), UV_EACCES);
    CHECK_EQ(FS(uv_fs_access(NULL, &req_, in_dir("f"), R_OK | W_OK, NULL), NOST), UV_EACCES);
  }
  CHECK_EQ(FS(uv_fs_access(NULL, &req_, in_dir("f"), X_OK, NULL), NOST), UV_EACCES);
  CHECK_EQ(FS(uv_fs_chmod(NULL, &req_, in_dir("f"), 0700, NULL), NOST), 0);
  CHECK_EQ(FS(uv_fs_access(NULL, &req_, in_dir("f"), R_OK | W_OK | X_OK, NULL), NOST), 0);
  CHECK_EQ(FS(uv_fs_access(NULL, &req_, in_dir("missing"), F_OK, NULL), NOST), UV_ENOENT);
  CHECK_EQ(FS(uv_fs_access(NULL, &req_, in_dir("d"), X_OK, NULL), NOST), 0);
  OK("access");
}

static void test_statfs(void) {
  uv_fs_t req;
  uv_statfs_t* s;

  CHECK_EQ(uv_fs_statfs(NULL, &req, dir, NULL), 0);
  s = req.ptr;
  CHECK(s->f_type != 0);
  CHECK(s->f_bsize > 0);
  CHECK(s->f_blocks > 0);
  CHECK(s->f_bfree >= s->f_bavail);
  CHECK(s->f_files > 0);
  uv_fs_req_cleanup(&req);
  CHECK_EQ(uv_fs_statfs(NULL, &req, in_dir("missing"), NULL), UV_ENOENT);
  uv_fs_req_cleanup(&req);
  OK("statfs");
}

/* Node takes times as a double number of seconds: about 0.2 us for the
 * present. */
static void check_time(uv_timespec_t t, long sec, long nsec) {
  long long d = ((long long) t.tv_sec - sec) * 1000000000LL + (t.tv_nsec - nsec);
  if (d < -1000 || d > 1000) {
    fprintf(stderr, "time %lld.%09ld, expected %ld.%09ld\n", (long long) t.tv_sec, (long) t.tv_nsec, sec, nsec);
    CHECK(0);
  }
}

static void test_utime(void) {
  uv_stat_t st;
  int fd;

  CHECK_EQ(FS(uv_fs_utime(NULL, &req_, in_dir("f"), 1700000000.25, 1700000001.123456, NULL), NOST), 0);
  st = stat_of(in_dir("f"));
  check_time(st.st_atim, 1700000000, 250000000);
  check_time(st.st_mtim, 1700000001, 123456000);

  fd = FS(uv_fs_open(NULL, &req_, in_dir("f"), O_RDONLY, 0, NULL), NOST);
  CHECK(fd >= 0);
  CHECK_EQ(FS(uv_fs_futime(NULL, &req_, fd, 1600000000.5, 1600000002.75, NULL), NOST), 0);
  CHECK_EQ(FS(uv_fs_fstat(NULL, &req_, fd, NULL), &st), 0);
  check_time(st.st_atim, 1600000000, 500000000);
  check_time(st.st_mtim, 1600000002, 750000000);
  CHECK_EQ(FS(uv_fs_close(NULL, &req_, fd, NULL), NOST), 0);

  CHECK_EQ(FS(uv_fs_lutime(NULL, &req_, in_dir("l"), 1500000000.0, 1500000003.0, NULL), NOST), 0);
  CHECK_EQ(FS(uv_fs_lstat(NULL, &req_, in_dir("l"), NULL), &st), 0);
  check_time(st.st_mtim, 1500000003, 0);
  check_time(stat_of(in_dir("f")).st_mtim, 1600000002, 750000000);
  OK("utime, futime and lutime");
}

static void test_pipe_stat(void) {
  uv_os_fd_t fds[2];
  uv_stat_t st;

  CHECK_EQ(uv_pipe(fds, 0, 0), 0);
  CHECK_EQ(FS(uv_fs_fstat(NULL, &req_, fds[0], NULL), &st), 0);
  CHECK(S_ISFIFO(st.st_mode));
  CHECK_EQ(st.st_uid, UV_WASI_SYNTHETIC_ID);
  CHECK_EQ(FS(uv_fs_close(NULL, &req_, fds[0], NULL), NOST), 0);
  CHECK_EQ(FS(uv_fs_close(NULL, &req_, fds[1], NULL), NOST), 0);
  OK("fstat of a pipe");
}

static unsigned env_number(const char* name, int base) {
  const char* v = getenv(name);
  CHECK(v != NULL);
  return (unsigned) strtoul(v, NULL, base);
}

static void test_home(void) {
  const char* home;
  char* startup_home;
  char* buf;
  size_t size;
  uv_passwd_t pwd;

  home = getenv("HOME");
  startup_home = strdup(home != NULL ? home : "/");
  CHECK(startup_home != NULL);
  CHECK_EQ(setenv("HOME", "/modified-home", 1), 0);
  CHECK_EQ(uv_os_get_passwd(&pwd), 0);
  CHECK_EQ(pwd.uid, UV_WASI_SYNTHETIC_ID);
  CHECK_EQ(pwd.gid, UV_WASI_SYNTHETIC_ID);
  CHECK(strcmp(pwd.username, "wasi") == 0);
  CHECK(strcmp(pwd.homedir, startup_home) == 0);
  uv_os_free_passwd(&pwd);
  CHECK_EQ(unsetenv("HOME"), 0);
  size = strlen(startup_home) + 1;
  buf = malloc(size);
  CHECK(buf != NULL);
  CHECK_EQ(uv_os_homedir(buf, &size), 0);
  CHECK(strcmp(buf, startup_home) == 0);
  free(buf);
  free(startup_home);
  OK("passwd home captured at startup");
}

int main(void) {
  test_init();
  host_uid = env_number("TEST_UID", 10);
  mask = env_number("TEST_UMASK", 8);
  test_home();
  test_create_modes();
  test_chmod();
  test_links();
  test_chown();
  test_access();
  test_statfs();
  test_utime();
  test_pipe_stat();
  CHECK_EQ(FS(uv_fs_chmod(NULL, &req_, in_dir("f"), 0600, NULL), NOST), 0);
  return 0;
}
