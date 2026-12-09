// This file is a part of Julia. License is MIT: https://julialang.org/license

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <uv.h>

static const char name[] = "\xba\xdd";
static const char directory[] = "dir-\xba\xdd";
static int seen;

static void watched(uv_fs_event_t *watch, const char *entry, int events, int status)
{
    assert(status == 0);
    if (!entry || strcmp(entry, name))
        return;
    assert(events & UV_RENAME);
    seen = 1;
    uv_close((uv_handle_t *)watch, NULL);
}

static void exited(uv_process_t *child, int64_t status, int signal)
{
    assert(status == 0 && signal == 0);
    uv_close((uv_handle_t *)child, NULL);
    seen = 1;
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "child")) {
        assert(!strcmp(argv[2], name));
        assert(getenv("RAW_PATH") && !strcmp(getenv("RAW_PATH"), name));
        const char *cwd = getenv("PWD");
        assert(cwd && chdir(cwd) == 0);
        const char *base = strrchr(cwd, '/');
        assert(base && !strcmp(base + 1, directory));
        puts("managed child preserved argv, environment and cwd");
        return 0;
    }
    assert(argc == 2 && chdir(argv[1]) == 0);
    uv_loop_t *loop = uv_default_loop();
    assert(mkdir(directory, 0700) == 0);
    uv_fs_event_t watch;
    assert(uv_fs_event_init(loop, &watch) == 0);
    assert(uv_fs_event_start(&watch, watched, directory, 0) == 0);
    const char entry[] = "dir-\xba\xdd/\xba\xdd";
    int fd = open(entry, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0);
    assert(close(fd) == 0);
    uv_run(loop, UV_RUN_DEFAULT);
    assert(seen);
    assert(unlink(entry) == 0);
    puts("watcher preserved directory and entry names");
    fflush(stdout);

    seen = 0;
    uv_process_t child;
    char *args[] = {argv[0], "child", (char *)name, NULL};
    char *env[] = {"RAW_PATH=\xba\xdd", NULL};
    uv_stdio_container_t stdio[] = {
        { .flags = UV_IGNORE },
        { .flags = UV_INHERIT_FD, .data.file = 1 },
        { .flags = UV_INHERIT_FD, .data.file = 2 }
    };
    uv_process_options_t options = {
        .file = argv[0], .args = args, .env = env, .cwd = directory,
        .exit_cb = exited, .stdio_count = 3, .stdio = stdio,
    };
    int result = uv_spawn(loop, &child, &options);
    if (result != 0) fprintf(stderr, "spawn: %s\n", uv_strerror(result));
    assert(result == 0);
    uv_run(loop, UV_RUN_DEFAULT);
    assert(seen);

    const char marker[] = "dir-\xba\xdd/marker";
    fd = open(marker, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0);
    assert(close(fd) == 0);
    char *native_args[] = {"/bin/sh", "-c", "test -f marker", NULL};
    options.file = native_args[0];
    options.args = native_args;
    options.env = NULL;
    seen = 0;
    assert(uv_spawn(loop, &child, &options) == 0);
    uv_run(loop, UV_RUN_DEFAULT);
    assert(seen);
    assert(unlink(marker) == 0);
    assert(rmdir(directory) == 0);
    puts("native child started in a directory with raw path bytes");
    return 0;
}
