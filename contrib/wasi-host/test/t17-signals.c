/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* Signals and broken pipes. A signal the module sends itself is handled in
 * the module: caught by a uv_signal_t, ignored, or its default action ends
 * the module, and a parent instance sees the child ended by that signal.
 * Signals to process groups, to every process and (without process
 * authority) to processes the module did not start fail with UV_EPERM. A
 * writer whose reader is gone gets EPIPE and SIGPIPE, for pipes between
 * native children, instances, and the module itself.
 *
 *   t17-signals            all checks (children are this module, argv[0])
 *   t17-signals policy     the checks of a module without process authority
 *   t17-signals MODE ...   a child (see child_main)
 *
 * Only signal 0 is sent to processes other than this module, its own
 * children and the instances it descends from, and a child is signalled
 * only while it runs. T17_NO_USR1 set skips the SIGUSR1 cases; T17_GROUPS (a
 * list of the group names main() checks) runs only those groups. */

#include "check.h"

#include <errno.h>
#include <signal.h>

static uv_loop_t* loop;
static const char* self;

typedef struct {
  uv_process_t proc;
  uv_pipe_t out, err;
  char obuf[4096], ebuf[8192];
  size_t olen, elen;
  int64_t status;
  int signal;
  int exited;
  int open;
} kid_t;

static void kid_closed(uv_handle_t* h) { ((kid_t*) h->data)->open--; }

static void kid_exit(uv_process_t* p, int64_t status, int signal) {
  kid_t* k = p->data;
  k->status = status;
  k->signal = signal;
  k->exited = 1;
  uv_close((uv_handle_t*) p, kid_closed);
}

static void kid_alloc(uv_handle_t* h, size_t size, uv_buf_t* buf) {
  kid_t* k = h->data;
  if (h == (uv_handle_t*) &k->out)
    *buf = uv_buf_init(k->obuf + k->olen, sizeof(k->obuf) - 1 - k->olen);
  else
    *buf = uv_buf_init(k->ebuf + k->elen, sizeof(k->ebuf) - 1 - k->elen);
}

static void kid_read(uv_stream_t* s, ssize_t n, const uv_buf_t* buf) {
  kid_t* k = s->data;
  if (n < 0) {
    uv_close((uv_handle_t*) s, kid_closed);
    return;
  }
  if (s == (uv_stream_t*) &k->out) {
    k->olen += n;
    k->obuf[k->olen] = '\0';
    if (k->olen == sizeof(k->obuf) - 1)
      uv_read_stop(s);
  } else {
    k->elen += n;
    k->ebuf[k->elen] = '\0';
    if (k->elen == sizeof(k->ebuf) - 1)
      uv_read_stop(s);
  }
}

/* Starts argv with descriptor `in` (-1: none) as stdin and `out` (-1: a
 * pipe read here) as stdout; stderr is a pipe read here. */
static void kid_start(kid_t* k, char** argv, int in, int out) {
  uv_process_options_t o;
  uv_stdio_container_t stdio[3];

  memset(k, 0, sizeof(*k));
  memset(&o, 0, sizeof(o));
  k->proc.data = k->out.data = k->err.data = k;
  CHECK_EQ(uv_pipe_init(loop, &k->out, 0), 0);
  CHECK_EQ(uv_pipe_init(loop, &k->err, 0), 0);
  k->open = 3;
  o.file = argv[0];
  o.args = argv;
  o.exit_cb = kid_exit;
  if (in < 0) {
    stdio[0].flags = UV_IGNORE;
  } else {
    stdio[0].flags = UV_INHERIT_FD;
    stdio[0].data.file = in;
  }
  if (out < 0) {
    stdio[1].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
    stdio[1].data.stream = (uv_stream_t*) &k->out;
  } else {
    stdio[1].flags = UV_INHERIT_FD;
    stdio[1].data.file = out;
  }
  stdio[2].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
  stdio[2].data.stream = (uv_stream_t*) &k->err;
  o.stdio = stdio;
  o.stdio_count = 3;
  CHECK_EQ(uv_spawn(loop, &k->proc, &o), 0);
  if (out < 0)
    CHECK_EQ(uv_read_start((uv_stream_t*) &k->out, kid_alloc, kid_read), 0);
  else
    uv_close((uv_handle_t*) &k->out, kid_closed);
  CHECK_EQ(uv_read_start((uv_stream_t*) &k->err, kid_alloc, kid_read), 0);
}

static void deadline_cb(uv_timer_t* t) {
  fprintf(stderr, "FAIL %s: not done after %d s\n", (const char*) t->data, 30);
  exit(1);
}

/* Runs the loop until every child started is done, failing after 30 s. */
static void run_until_done(const char* what) {
  uv_timer_t t;

  CHECK_EQ(uv_timer_init(loop, &t), 0);
  t.data = (void*) what;
  CHECK_EQ(uv_timer_start(&t, deadline_cb, 30000, 0), 0);
  uv_unref((uv_handle_t*) &t);
  CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
  uv_close((uv_handle_t*) &t, NULL);
  uv_run(loop, UV_RUN_DEFAULT);
}

static void check_no_inspector(kid_t* k) {
  if (strstr(k->ebuf, "Debugger") != NULL || strstr(k->ebuf, "inspector") != NULL) {
    fprintf(stderr, "FAIL: a child's host reacted to SIGUSR1: %s\n", k->ebuf);
    exit(1);
  }
}

static void child(kid_t* k, const char* mode, const char* arg, int in, int out) {
  char* argv[] = { (char*) self, (char*) mode, (char*) arg, NULL };
  kid_start(k, argv, in, out);
}

static void child2(kid_t* k, const char* mode, const char* arg, const char* arg2) {
  char* argv[] = { (char*) self, (char*) mode, (char*) arg, (char*) arg2, NULL };
  kid_start(k, argv, -1, -1);
}

/* A child sends itself `sig` (default action): it ends by that signal. */
static void check_self_default(int sig, const char* name) {
  kid_t k;
  char arg[8];

  snprintf(arg, sizeof(arg), "%d", sig);
  child(&k, "self", arg, -1, -1);
  run_until_done(name);
  CHECK_EQ(k.exited, 1);
  CHECK_EQ(k.signal, sig);
  CHECK_EQ(k.status, 0);
  CHECK(strstr(k.obuf, "survived") == NULL);
  check_no_inspector(&k);
}

static void test_self_signals(void) {
  kid_t k;

  check_self_default(SIGTERM, "self SIGTERM");
  check_self_default(SIGKILL, "self SIGKILL");
  check_self_default(SIGQUIT, "self SIGQUIT");
  check_self_default(SIGPIPE, "self SIGPIPE");
  OK("a signal a child instance sends itself ends it by that signal (TERM, KILL, QUIT, PIPE)");
  if (getenv("T17_NO_USR1") == NULL) {
    check_self_default(SIGUSR1, "self SIGUSR1");
    OK("SIGUSR1 sent to itself ends a child instance; its host's inspector does not start");
  }

  child(&k, "ignore", NULL, -1, -1);
  run_until_done("ignore");
  CHECK_EQ(k.signal, 0);
  CHECK_EQ(k.status, 0);
  CHECK(strcmp(k.obuf, "survived\n") == 0);
  OK("ignored, default-ignored and stop signals sent to itself leave a child running");

  child(&k, "catch", NULL, -1, -1);
  run_until_done("catch");
  CHECK_EQ(k.signal, 0);
  CHECK_EQ(k.status, 0);
  CHECK(strcmp(k.obuf, "caught 12\ncaught 10\ncaught 15\n") == 0);
  OK("a signal a child sends itself reaches its uv_signal_t watcher (USR2, USR1, TERM)");
}

static void usr1_timer_cb(uv_timer_t* t) {
  kid_t* k = t->data;
  if (strstr(k->obuf, "ready") == NULL)
    return;
  CHECK_EQ(uv_process_kill(&k->proc, SIGUSR1), 0);
  uv_close((uv_handle_t*) t, NULL);
}

static const uint64_t usr1_delays[] = { 0, 5, 10, 15, 20, 30, 40, 60, 80, 120, 160 };

static void usr1_now_cb(uv_timer_t* t) {
  CHECK_EQ(uv_process_kill(&((kid_t*) t->data)->proc, SIGUSR1), 0);
  uv_close((uv_handle_t*) t, NULL);
}

static void test_usr1_to_child(void) {
  kid_t k;
  uv_timer_t t;

  if (getenv("T17_NO_USR1") != NULL)
    return;
  child(&k, "wait", NULL, -1, -1);
  CHECK_EQ(uv_timer_init(loop, &t), 0);
  t.data = &k;
  CHECK_EQ(uv_timer_start(&t, usr1_timer_cb, 50, 50), 0);
  run_until_done("SIGUSR1 to a child");
  CHECK_EQ(k.signal, SIGUSR1);
  check_no_inspector(&k);
  OK("SIGUSR1 to a child instance ends it by SIGUSR1; its host's inspector does not start");

  /* While the child's host starts: some of these land after Node has its
   * own SIGUSR1 action and before the host's listener. */
  for (size_t i = 0; i < sizeof(usr1_delays) / sizeof(usr1_delays[0]); i++) {
    child(&k, "wait", NULL, -1, -1);
    if (usr1_delays[i] == 0) {
      CHECK_EQ(uv_process_kill(&k.proc, SIGUSR1), 0);
    } else {
      CHECK_EQ(uv_timer_init(loop, &t), 0);
      t.data = &k;
      CHECK_EQ(uv_timer_start(&t, usr1_now_cb, usr1_delays[i], 0), 0);
    }
    run_until_done("SIGUSR1 to a starting child");
    check_no_inspector(&k);
    CHECK_EQ(k.signal, SIGUSR1);
    CHECK_EQ(k.status, 0);
  }
  OK("SIGUSR1 to a child instance from the moment it is spawned ends it by SIGUSR1; no inspector starts");
}

/* An instance that a descendant signals ends by that signal, or catches
 * it. SIGPIPE is the case: the host's process ignores a real one. */
static void test_ancestors(void) {
  kid_t k;
  char arg[8];

  snprintf(arg, sizeof(arg), "%d", SIGPIPE);
  child(&k, "parent", arg, -1, -1);
  run_until_done("child signals its parent");
  CHECK_EQ(k.signal, SIGPIPE);
  CHECK_EQ(k.status, 0);
  CHECK(strstr(k.obuf, "child done") == NULL);
  OK("an instance whose child sends it SIGPIPE (getppid) ends by SIGPIPE");

  child(&k, "grandparent", arg, -1, -1);
  run_until_done("grandchild signals its grandparent");
  CHECK_EQ(k.signal, SIGPIPE);
  CHECK_EQ(k.status, 0);
  CHECK(strstr(k.obuf, "child done") == NULL);
  OK("an instance whose grandchild sends it SIGPIPE ends by SIGPIPE");

  snprintf(arg, sizeof(arg), "%d", SIGUSR2);
  child(&k, "parent", arg, -1, -1);
  run_until_done("child signals its parent, which catches it");
  CHECK_EQ(k.signal, 0);
  CHECK_EQ(k.status, 0);
  CHECK(strcmp(k.obuf, "caught 12\nchild done\n") == 0);
  OK("an instance catches a signal its child sends it");
}

/* A child that has exited and whose exit the module has not taken yet is a
 * zombie: signal 0 to it succeeds. Nothing else is signalled. */
static void test_reaped(void) {
  kid_t k;

  /* The loop does not run while the child starts and exits. */
  child(&k, "self", "0", -1, -1);
  usleep(3000000);
  CHECK_EQ(k.exited, 0);
  CHECK_EQ(uv_kill(k.proc.pid, 0), 0);
  run_until_done("reaped child");
  CHECK_EQ(k.exited, 1);
  CHECK_EQ(k.status, 0);
  CHECK_EQ(k.signal, 0);
  CHECK(strcmp(k.obuf, "survived 0\n") == 0);
  OK("a child that exited is signalled as a zombie until the module takes its exit");
}

/* Writer | reader through a pipe this module makes and closes its ends of. */
static void pipeline(char** writer, char** reader, kid_t* w, kid_t* r, const char* what) {
  uv_os_fd_t fds[2];

  CHECK_EQ(uv_pipe(fds, 0, 0), 0);
  kid_start(w, writer, -1, fds[1]);
  kid_start(r, reader, fds[0], -1);
  CHECK_EQ(close(fds[0]), 0);
  CHECK_EQ(close(fds[1]), 0);
  run_until_done(what);
  CHECK_EQ(w->exited, 1);
  CHECK_EQ(r->exited, 1);
}

static void test_pipelines(void) {
  char* yes[] = { "yes", NULL };
  char* head[] = { "head", "-n", "1", NULL };
  char* spam[] = { (char*) self, "spam", NULL };
  char* spamign[] = { (char*) self, "spamignore", NULL };
  char* readone[] = { (char*) self, "readone", NULL };
  kid_t w, r;

  /* A native writer's stdout is a socket pair at the host: its first
   * failed write may be ECONNRESET, on which yes exits 1. */
  pipeline(yes, head, &w, &r, "yes | head -n 1");
  CHECK(strcmp(r.obuf, "y\n") == 0);
  CHECK_EQ(r.status, 0);
  CHECK(w.signal == SIGPIPE || (w.signal == 0 && w.status == 1));
  printf("   (yes: %s)\n", w.signal == SIGPIPE ? "SIGPIPE" : "exit 1");
  OK("native | native: yes | head -n 1 ends, and yes fails");

  pipeline(spam, head, &w, &r, "instance | head -n 1");
  CHECK(strcmp(r.obuf, "y\n") == 0);
  CHECK_EQ(w.signal, SIGPIPE);
  CHECK_EQ(w.status, 0);
  OK("instance | native: a child instance writing to its stdout ends by SIGPIPE");

  pipeline(spamign, head, &w, &r, "instance ignoring SIGPIPE | head -n 1");
  CHECK_EQ(w.signal, 0);
  CHECK_EQ(w.status, 3);
  OK("instance | native: a child instance that ignores SIGPIPE gets EPIPE");

  pipeline(yes, readone, &w, &r, "yes | instance");
  CHECK(strcmp(r.obuf, "read y\n") == 0);
  CHECK_EQ(r.status, 0);
  CHECK(w.signal == SIGPIPE || (w.signal == 0 && w.status == 1));
  OK("native | instance: yes fails when the child instance reading it exits");

  pipeline(spam, readone, &w, &r, "instance | instance");
  CHECK(strcmp(r.obuf, "read y\n") == 0);
  CHECK_EQ(w.signal, SIGPIPE);
  OK("instance | instance: the writer ends by SIGPIPE when the reader exits");
}

/* The reader exits only after the writer has filled the pipe. */
static void test_blocking_writer(void) {
  char* spam[] = { (char*) self, "spam", NULL };
  char* slowread[] = { (char*) self, "readone", "late", NULL };
  char* slowhead[] = { "sh", "-c", "head -n 1; sleep 1", NULL };
  kid_t w, r;

  pipeline(spam, slowhead, &w, &r, "instance | head -n 1 that exits later");
  CHECK(strcmp(r.obuf, "y\n") == 0);
  CHECK_EQ(r.status, 0);
  CHECK_EQ(w.signal, SIGPIPE);
  OK("a blocking writer that never waits, its pipe full, ends by SIGPIPE when the reader exits");

  pipeline(spam, slowread, &w, &r, "instance | instance that exits later");
  CHECK(strcmp(r.obuf, "read y\n") == 0);
  CHECK_EQ(w.signal, SIGPIPE);
  OK("the same between two instances");
}

static void test_pipe_count(void) {
  char* head[] = { "head", "-n", "1", NULL };
  char* catchpipe[] = { (char*) self, "catchpipe", NULL };
  kid_t w, r;

  pipeline(catchpipe, head, &w, &r, "instance catching SIGPIPE | head -n 1");
  printf("   (writer: %s)\n", strtok(w.ebuf, "\n"));
  CHECK_EQ(w.status, 0);
  CHECK(strcmp(w.ebuf, "failed 2 caught 2") == 0);
  OK("a watcher gets one SIGPIPE per failed write");
}

static void test_own_pipe(void) {
  kid_t k;

  child(&k, "ownpipe", NULL, -1, -1);
  run_until_done("own pipe");
  CHECK_EQ(k.signal, SIGPIPE);
  child(&k, "ownpipe", "ignore", -1, -1);
  run_until_done("own pipe, ignored");
  CHECK_EQ(k.signal, 0);
  CHECK_EQ(k.status, 4);
  OK("a write to a pipe whose read end the module closed raises SIGPIPE, or gives EPIPE when ignored");
}

/* Only signal 0 is sent: it delivers nothing. */
static void test_policy(int trusted) {
  CHECK_EQ(uv_kill(uv_os_getpid(), 0), 0);
  CHECK_EQ(uv_kill(uv_os_getpid(), 40), UV_EINVAL);
  CHECK_EQ(uv_kill(0, 0), UV_EPERM);
  CHECK_EQ(uv_kill(-1, 0), UV_EPERM);
  CHECK_EQ(uv_kill(-(int) uv_os_getppid(), 0), UV_EPERM);
  OK("signals to the module's process group, to every process or to a group fail with EPERM");
  CHECK_EQ(uv_kill(uv_os_getppid(), 0), trusted ? 0 : UV_EPERM);
  OK(trusted ? "a process the module did not start can be signalled with process authority"
             : "a process the module did not start cannot be signalled without process authority");
}

static void caught_cb(uv_signal_t* h, int signum) {
  printf("caught %d\n", signum);
  uv_close((uv_handle_t*) h, NULL);
}

static void exit_timer_cb(uv_timer_t* t) { exit(5); }

static int pipes_caught;

static void pipe_caught_cb(uv_signal_t* h, int signum) { pipes_caught++; }

static void stop_timer_cb(uv_timer_t* t) { uv_stop(t->loop); }

/* Starts `self mode arg [arg2]` with no output to this module, and waits
 * for it. */
static void run_child(const char* mode, const char* arg, const char* arg2) {
  kid_t k;
  child2(&k, mode, arg, arg2);
  run_until_done(mode);
}

static const char* argv2;

static int child_main(const char* mode, const char* arg) {
  static const char line[] = "y\n";
  char buf[64];

  setvbuf(stdout, NULL, _IONBF, 0);
  if (getenv("PWD") != NULL)
    CHECK(chdir(getenv("PWD")) == 0);
  if (strcmp(mode, "self") == 0) {
    int r = uv_kill(uv_os_getpid(), atoi(arg));
    printf("survived %d\n", r);
    return 0;
  }
  if (strcmp(mode, "ignore") == 0) {
    CHECK_EQ(uv_wasi_signal_ignore(SIGTERM, 1), 0);
    CHECK_EQ(uv_kill(uv_os_getpid(), SIGTERM), 0);
    CHECK_EQ(uv_kill(uv_os_getpid(), SIGCHLD), 0);
    CHECK_EQ(uv_kill(uv_os_getpid(), SIGWINCH), 0);
    CHECK_EQ(uv_kill(uv_os_getpid(), SIGSTOP), UV_ENOSYS);
    CHECK_EQ(uv_kill(uv_os_getpid(), SIGTSTP), UV_ENOSYS);
    printf("survived\n");
    return 0;
  }
  if (strcmp(mode, "catch") == 0) {
    int sigs[] = { SIGUSR2, SIGUSR1, SIGTERM };
    for (int i = 0; i < 3; i++) {
      uv_signal_t h;
      CHECK_EQ(uv_signal_init(loop, &h), 0);
      CHECK_EQ(uv_signal_start(&h, caught_cb, sigs[i]), 0);
      CHECK_EQ(uv_kill(uv_os_getpid(), sigs[i]), 0);
      CHECK_EQ(uv_run(loop, UV_RUN_DEFAULT), 0);
    }
    return 0;
  }
  if (strcmp(mode, "wait") == 0) {
    uv_timer_t t;
    printf("ready\n");
    CHECK_EQ(uv_timer_init(loop, &t), 0);
    CHECK_EQ(uv_timer_start(&t, exit_timer_cb, 20000, 0), 0);
    uv_run(loop, UV_RUN_DEFAULT);
    return 6;
  }
  if (strcmp(mode, "spam") == 0 || strcmp(mode, "spamignore") == 0) {
    if (mode[4] == 'i')
      CHECK_EQ(uv_wasi_signal_ignore(SIGPIPE, 1), 0);
    for (;;)
      if (write(1, line, 2) < 0 && errno == EPIPE)
        return 3;
  }
  if (strcmp(mode, "readone") == 0) {
    if (fgets(buf, sizeof(buf), stdin) == NULL)
      return 1;
    printf("read %s", buf);
    if (arg != NULL)
      usleep(1000000);
    return 0;
  }
  if (strcmp(mode, "catchpipe") == 0) {
    uv_signal_t h;
    uv_timer_t t;
    int failed = 0;
    CHECK_EQ(uv_signal_init(loop, &h), 0);
    CHECK_EQ(uv_signal_start(&h, pipe_caught_cb, SIGPIPE), 0);
    /* Waiting between writes, so that each reaches the host's pipe. */
    while (failed < 2) {
      if (write(1, line, 2) < 0) {
        CHECK_EQ(errno, EPIPE);
        failed++;
      }
      usleep(1000);
    }
    CHECK_EQ(uv_timer_init(loop, &t), 0);
    CHECK_EQ(uv_timer_start(&t, stop_timer_cb, 300, 0), 0);
    uv_run(loop, UV_RUN_DEFAULT);
    fprintf(stderr, "failed %d caught %d\n", failed, pipes_caught);
    return 0;
  }
  if (strcmp(mode, "parent") == 0) {
    uv_signal_t h;
    CHECK_EQ(uv_signal_init(loop, &h), 0);
    if (atoi(arg) == SIGUSR2)
      CHECK_EQ(uv_signal_start_oneshot(&h, caught_cb, SIGUSR2), 0);
    run_child("kill", "0", arg);
    if (!uv_is_closing((uv_handle_t*) &h))
      uv_close((uv_handle_t*) &h, NULL);
    uv_run(loop, UV_RUN_DEFAULT);
    printf("child done\n");
    return 0;
  }
  if (strcmp(mode, "grandparent") == 0) {
    run_child("middle", arg, NULL);
    printf("child done\n");
    return 0;
  }
  if (strcmp(mode, "middle") == 0) {
    snprintf(buf, sizeof(buf), "%d", (int) uv_os_getppid());
    run_child("kill", buf, arg);
    return 0;
  }
  if (strcmp(mode, "kill") == 0) {
    /* "kill PID SIG": PID 0 is the parent. */
    uv_pid_t pid = atoi(arg) == 0 ? uv_os_getppid() : atoi(arg);
    CHECK_EQ(uv_kill(pid, 0), 0);
    CHECK_EQ(uv_kill(pid, atoi(argv2)), 0);
    return 0;
  }
  if (strcmp(mode, "ownpipe") == 0) {
    uv_os_fd_t fds[2];
    if (arg != NULL)
      CHECK_EQ(uv_wasi_signal_ignore(SIGPIPE, 1), 0);
    CHECK_EQ(uv_pipe(fds, 0, 0), 0);
    CHECK_EQ(close(fds[0]), 0);
    if (write(fds[1], line, 2) < 0 && errno == EPIPE)
      return 4;
    return 1;
  }
  fprintf(stderr, "unknown mode %s\n", mode);
  return 2;
}


static int group(const char* name) {
  const char* g = getenv("T17_GROUPS");
  return g == NULL || strstr(g, name) != NULL;
}

int main(int argc, char** argv) {
  self = argv[0];
  loop = uv_default_loop();
  if (argc >= 2 && strcmp(argv[1], "policy") != 0) {
    argv2 = argc >= 4 ? argv[3] : NULL;
    return child_main(argv[1], argc >= 3 ? argv[2] : NULL);
  }
  test_init();
  if (argc >= 2) {
    test_policy(0);
  } else {
    if (group("policy"))
      test_policy(1);
    if (group("self"))
      test_self_signals();
    if (group("usr1"))
      test_usr1_to_child();
    if (group("ancestors"))
      test_ancestors();
    if (group("reaped"))
      test_reaped();
    if (group("pipelines"))
      test_pipelines();
    if (group("blocking"))
      test_blocking_writer();
    if (group("pipecount"))
      test_pipe_count();
    if (group("ownpipe"))
      test_own_pipe();
  }
  CHECK_EQ(uv_loop_close(loop), 0);
  printf("pass t17-signals (%d-bit pointers)\n", (int) (8 * sizeof(void*)));
  return 0;
}
