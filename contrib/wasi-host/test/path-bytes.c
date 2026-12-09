// This file is a part of Julia. License is MIT: https://julialang.org/license

#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <uv.h>

int main(int argc, char **argv)
{
    const char name[] = "\xba\xdd";
    const char renamed[] = "moved-\xba\xdd";
    const char symlink_name[] = "link-\xba\xdd";
    const char hardlink_name[] = "hardlink-\xba\xdd";
    const char directory[] = "dir-\xba\xdd-XXXXXX";
    assert(argc == 2 && chdir(argv[1]) == 0);
    int fd = open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0);
    assert(write(fd, "x", 1) == 1);
    assert(close(fd) == 0);

    DIR *dir = opendir(".");
    assert(dir != NULL);
    int found = 0;
    for (struct dirent *entry; (entry = readdir(dir)) != NULL;) {
        if (!strcmp(entry->d_name, name))
            found = 1;
    }
    assert(closedir(dir) == 0);
    printf("readdir kept %s\n", found ? "ba dd" : "different bytes");
    fflush(stdout);
    assert(found);

    struct stat st;
    assert(stat(name, &st) == 0 && st.st_size == 1);
    assert(symlink(name, symlink_name) == 0);
    char target[16];
    assert(readlink(symlink_name, target, sizeof(target)) == sizeof(name) - 1);
    assert(!memcmp(target, name, sizeof(name) - 1));
    assert(stat(symlink_name, &st) == 0 && st.st_size == 1);
    uv_fs_t req;
    assert(uv_fs_realpath(NULL, &req, symlink_name, NULL) == 0);
    const char *filename = strrchr(req.ptr, '/');
    assert(filename && !strcmp(filename + 1, name));
    uv_fs_req_cleanup(&req);
    assert(unlink(symlink_name) == 0);

    ino_t ino = st.st_ino;
    assert(link(name, hardlink_name) == 0);
    assert(stat(hardlink_name, &st) == 0 && st.st_ino == ino && st.st_nlink == 2);
    assert(unlink(hardlink_name) == 0);

    assert(rename(name, renamed) == 0);
    assert(stat(name, &st) != 0);
    assert(stat(renamed, &st) == 0 && st.st_size == 1);
    assert(unlink(renamed) == 0);

    assert(uv_fs_mkdtemp(NULL, &req, directory, NULL) == 0);
    assert(!memcmp(req.path, directory, sizeof(directory) - 7));
    assert(stat(req.path, &st) == 0 && S_ISDIR(st.st_mode));
    assert(rmdir(req.path) == 0);
    uv_fs_req_cleanup(&req);
    puts("open, readdir, stat, symlink, readlink, realpath, hard link, rename, unlink, mkdtemp passed");
    return 0;
}
