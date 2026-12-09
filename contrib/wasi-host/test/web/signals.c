// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "../check.h"
#include <errno.h>
#include <signal.h>

static int watched_signal;
static int calls;

static void caught(uv_signal_t *watch, int signum)
{
    (void)watch;
    CHECK_EQ(signum, watched_signal);
    calls++;
}

static uv_os_fd_t pipe_without_reader(void)
{
    uv_os_fd_t fds[2];
    CHECK_EQ(uv_pipe(fds, 0, 0), 0);
    CHECK_EQ(close(fds[0]), 0);
    return fds[1];
}

static void write_broken_pipe(uv_os_fd_t fd)
{
    CHECK_EQ(write(fd, "x", 1), -1);
    CHECK_EQ(errno, EPIPE);
}

static void watch_once(int signum)
{
    uv_loop_t *loop = uv_default_loop();
    uv_signal_t watch;
    watched_signal = signum;
    calls = 0;
    CHECK_EQ(uv_signal_init(loop, &watch), 0);
    CHECK_EQ(uv_signal_start(&watch, caught, signum), 0);
    if (signum == SIGPIPE) {
        uv_os_fd_t fd = pipe_without_reader();
        uv_run(loop, UV_RUN_NOWAIT);
        CHECK_EQ(calls, 0);
        write_broken_pipe(fd);
        uv_run(loop, UV_RUN_NOWAIT);
        CHECK_EQ(calls, 1);
        CHECK_EQ(close(fd), 0);
    }
    else
        CHECK_EQ(uv_kill(uv_os_getpid(), signum), 0);
    uv_run(loop, UV_RUN_NOWAIT);
    CHECK_EQ(calls, 1);
    uv_close((uv_handle_t *)&watch, NULL);
    CHECK_EQ(uv_run(loop, UV_RUN_NOWAIT), 0);
}

static void check_dispositions(void)
{
    int pid = uv_os_getpid();
    CHECK_EQ(uv_kill(pid, 0), 0);
    CHECK_EQ(uv_kill(pid, SIGCHLD), 0);
    CHECK_EQ(uv_kill(pid, SIGWINCH), 0);
    CHECK_EQ(uv_kill(pid, SIGSTOP), UV_ENOSYS);
    CHECK_EQ(uv_kill(pid, SIGTSTP), UV_ENOSYS);
    CHECK_EQ(uv_kill(pid, SIGTTIN), UV_ENOSYS);
    CHECK_EQ(uv_kill(pid, SIGTTOU), UV_ENOSYS);
    CHECK_EQ(uv_kill(pid, 40), UV_EINVAL);
    CHECK_EQ(uv_kill(0, 0), UV_EPERM);
    CHECK_EQ(uv_kill(-1, SIGTERM), UV_EPERM);
    CHECK_EQ(uv_wasi_signal_ignore(SIGTERM, 1), 0);
    CHECK_EQ(uv_kill(pid, SIGTERM), 0);
    OK("self probe and ignored signals returned 0; stop UV_ENOSYS; invalid UV_EINVAL; groups UV_EPERM");
    watch_once(SIGUSR1);
    watch_once(SIGPIPE);
    OK("caught one self SIGUSR1; broken pipe returned EPIPE and delivered one SIGPIPE");
    CHECK_EQ(uv_wasi_signal_ignore(SIGPIPE, 1), 0);
    uv_os_fd_t fd = pipe_without_reader();
    write_broken_pipe(fd);
    CHECK_EQ(close(fd), 0);
    OK("ignored SIGPIPE: write returned EPIPE");
}

static void check_child_calls(char *self)
{
    uv_loop_t *loop = uv_default_loop();
    uv_process_t child;
    char *args[] = { self, NULL };
    uv_process_options_t options = { .file = self, .args = args };
    CHECK_EQ(uv_spawn(loop, &child, &options), UV_ENOSYS);
    CHECK_EQ(uv_process_kill(&child, SIGTERM), UV_ESRCH);
    CHECK_EQ(uv_kill(uv_os_getpid() + 1, 0), UV_ESRCH);
    CHECK_EQ(uv_kill(uv_os_getpid() + 1, SIGTERM), UV_ESRCH);
    uv_close((uv_handle_t *)&child, NULL);
    CHECK_EQ(uv_run(loop, UV_RUN_NOWAIT), 0);
    OK("spawn UV_ENOSYS; kill by failed child handle and foreign pid UV_ESRCH");
}

int main(int argc, char **argv)
{
    test_init();
    CHECK_EQ(argc, 2);
    if (!strcmp(argv[1], "default-pipe")) {
        uv_os_fd_t fd = pipe_without_reader();
        OK("writing to a pipe with its read end closed");
        write_broken_pipe(fd);
        return 2;
    }
    if (!strcmp(argv[1], "default-term")) {
        OK("sending self SIGTERM");
        CHECK_EQ(uv_kill(uv_os_getpid(), SIGTERM), 0);
        return 2;
    }
    CHECK(strcmp(argv[1], "dispositions") == 0);
    check_dispositions();
    check_child_calls(argv[0]);
    CHECK_EQ(uv_loop_close(uv_default_loop()), 0);
    return 0;
}
