// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "check.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <uv.h>
#include <wasi/api.h>

static int open_file(int flags)
{
    int fd = open("mapping.bin", flags, 0600);
    CHECK(fd >= 0);
    CHECK_EQ(fcntl(fd, F_GETFL) & O_RDWR, flags & O_RDWR);
    return fd;
}

static int byte_at(int fd, off_t offset)
{
    unsigned char byte;
    CHECK_EQ(pread(fd, &byte, 1, offset), 1);
    return byte;
}

static void map_fails(int fd, size_t length, int prot, int flags, off_t offset, int error)
{
    CHECK(mmap(NULL, length, prot, flags, fd, offset) == MAP_FAILED);
    CHECK_EQ(errno, error);
}

static void check_descriptor_ownership(void)
{
    int source = open_file(O_RDWR | O_TRUNC);
    CHECK_EQ(write(source, "a", 1), 1);
    int duplicate = uv_wasi_dup(source);
    CHECK(duplicate >= 0);
    int rw = PROT_READ | PROT_WRITE;
    char *data = mmap(NULL, 1, rw, MAP_SHARED, source, 0);
    CHECK(data != MAP_FAILED);
    data[0] = 'b';
    CHECK_EQ(close(duplicate), 0);
    CHECK_EQ(byte_at(source, 0), 'a');
    CHECK_EQ(munmap(data, 1), 0);
    CHECK_EQ(byte_at(source, 0), 'b');

    duplicate = uv_wasi_dup(source);
    CHECK(duplicate >= 0);
    data = mmap(NULL, 1, rw, MAP_SHARED, source, 0);
    CHECK(data != MAP_FAILED);
    data[0] = 'c';
    CHECK_EQ(close(source), 0);
    CHECK_EQ(byte_at(duplicate, 0), 'c');
    data[0] = 'd';
    CHECK_EQ(close(duplicate), 0);
    CHECK_EQ(munmap(data, 1), 0);
    source = open_file(O_RDWR);
    CHECK_EQ(byte_at(source, 0), 'd');

    for (int same_inode = 0; same_inode <= 1; same_inode++) {
        int retained = uv_wasi_dup(source);
        CHECK(retained >= 0);
        CHECK_EQ(close(retained), 0);
        data = mmap(NULL, 1, rw, MAP_SHARED, source, 0);
        CHECK(data != MAP_FAILED);
        data[0] = 'e';
        if (same_inode) {
            CHECK_EQ(uv_wasi_dup2(source, retained), retained);
        }
        else {
            int replacement = open("replacement.bin", O_RDWR | O_CREAT | O_TRUNC, 0600);
            CHECK(replacement >= 0);
            CHECK_EQ(write(replacement, "z", 1), 1);
            CHECK_EQ(__wasi_fd_renumber(replacement, retained), 0);
        }
        CHECK_EQ(munmap(data, 1), -1);
        CHECK_EQ(errno, EBADF);
        CHECK_EQ(byte_at(retained, 0), same_inode ? 'd' : 'z');
        CHECK_EQ(close(retained), 0);
        CHECK_EQ(byte_at(source, 0), 'd');
    }
    CHECK_EQ(close(source), 0);
    CHECK_EQ(unlink("replacement.bin"), 0);
    puts("ok descriptor close orders and replacement slots");
}

int main(int argc, char **argv)
{
    test_init();
    _Static_assert(sizeof(off_t) == 8, "WASI file offsets are 64-bit");
    size_t page = getpagesize();
    int rw = PROT_READ | PROT_WRITE;
    if (argc == 2 && !strcmp(argv[1], "verify-exit")) {
        int fd = open_file(O_RDONLY);
        CHECK_EQ(byte_at(fd, 0), 'E');
        CHECK_EQ(close(fd), 0);
        puts("ok live mapping written at exit");
        return 0;
    }
    int fd = open_file(O_RDWR | O_CREAT | O_TRUNC);
    if (argc == 2) {
        CHECK_EQ(ftruncate(fd, 1), 0);
        char *data = mmap(NULL, 1, rw, MAP_SHARED, fd, 0);
        CHECK(data != MAP_FAILED);
        data[0] = 'E';
        if (!strcmp(argv[1], "exit-conflict"))
            CHECK_EQ(pwrite(fd, "F", 1, 0), 1);
        return 0;
    }

    off_t offset = INT64_C(1) << 32;
    CHECK_EQ(ftruncate(fd, offset + page + 3), 0);
    CHECK_EQ(pwrite(fd, "abc", 3, offset + page), 3);
    int reader = open_file(O_RDONLY);
    int writer = open_file(O_WRONLY);
    CHECK_EQ(close(writer), 0);
    CHECK_EQ(link("mapping.bin", "mapping-alias.bin"), 0);
    int alias = open("mapping-alias.bin", O_RDWR);
    CHECK(alias >= 0);

    const unsigned char *snapshot = mmap(NULL, 1, PROT_READ, MAP_SHARED, reader, offset);
    CHECK(snapshot != MAP_FAILED);
    map_fails(alias, 1, rw, MAP_SHARED, offset, EBUSY);
    CHECK_EQ(munmap((void *)snapshot, 1), 0);
    map_fails(reader, 1, rw, MAP_SHARED, offset, EACCES);
    map_fails(fd, 1, rw, MAP_SHARED, offset + 1, EINVAL);
    map_fails(fd, page * 2 + 1, rw, MAP_SHARED, offset, EINVAL);
    map_fails(fd, SIZE_MAX, rw, MAP_PRIVATE, 0, ENOMEM);
    map_fails(-1, 128 * 1024 * 1024, rw, MAP_PRIVATE | MAP_ANONYMOUS, 0, ENOMEM);
    int append = open_file(O_RDWR | O_APPEND);
    map_fails(append, 1, rw, MAP_SHARED, offset, ENOTSUP);
    CHECK_EQ(close(append), 0);

    size_t length = page * 2;
    unsigned char *data = mmap(NULL, length, rw, MAP_SHARED, fd, offset);
    CHECK(data != MAP_FAILED);
    CHECK_EQ((uintptr_t)data % page, 0);
    CHECK_EQ(data[page + 1], 'b');
    CHECK_EQ(data[length - 1], 0);
    map_fails(alias, 1, rw, MAP_SHARED, offset + page, EBUSY);
    map_fails(reader, 1, PROT_READ, MAP_SHARED, offset, EBUSY);
    data[0] = 'X';
    data[page + 1] = 'Y';
    data[page + 3] = 'Z';
    CHECK_EQ(byte_at(reader, offset), 0);
    CHECK_EQ(byte_at(reader, offset + page + 1), 'b');
    CHECK_EQ(msync(data + page, page, MS_SYNC), 0);
    CHECK_EQ(byte_at(reader, offset), 0);
    CHECK_EQ(byte_at(reader, offset + page + 1), 'Y');
    CHECK_EQ(lseek(reader, 0, SEEK_END), offset + page + 3);
    CHECK_EQ(lseek(fd, 0, SEEK_CUR), 0);
    CHECK_EQ(close(fd), 0);
    CHECK_EQ(byte_at(reader, offset), 'X');
    fd = open_file(O_RDWR);
    data[1] = 'W';
    CHECK_EQ(munmap(data, length), 0);
    CHECK_EQ(byte_at(reader, offset + 1), 'W');
    puts("ok offsets, sync range, close, unmap and EOF tail");

    data = mmap(NULL, page + 3, rw, MAP_SHARED, fd, offset);
    CHECK(data != MAP_FAILED);
    data[0] = 'G';
    CHECK_EQ(pwrite(alias, "C", 1, offset + page + 2), 1);
    CHECK_EQ(msync(data, 1, MS_SYNC), -1);
    CHECK_EQ(errno, EBUSY);
    CHECK_EQ(byte_at(reader, offset), 'X');
    CHECK_EQ(close(fd), -1);
    CHECK_EQ(errno, EBUSY);
    CHECK_EQ(munmap(data, page + 3), -1);
    CHECK_EQ(errno, EBUSY);
    CHECK_EQ(byte_at(reader, offset + page + 2), 'C');

    data = mmap(NULL, 2, rw, MAP_SHARED, alias, offset);
    CHECK(data != MAP_FAILED);
    data[0] = 'H';
    CHECK_EQ(ftruncate(alias, offset + page + 4), 0);
    CHECK_EQ(msync(data, 2, MS_ASYNC), -1);
    CHECK_EQ(errno, EBUSY);
    CHECK_EQ(munmap(data, 2), -1);
    CHECK_EQ(errno, EBUSY);
    CHECK_EQ(byte_at(reader, offset), 'X');
    puts("ok shared aliases, concurrent writes and file growth refused");

    data = mmap(NULL, 2, rw, MAP_PRIVATE, reader, offset);
    CHECK(data != MAP_FAILED);
    data[0] = 'P';
    CHECK_EQ(msync(data, 2, MS_SYNC), 0);
    CHECK_EQ(munmap(data, 2), 0);
    CHECK_EQ(byte_at(reader, offset), 'X');
    data = mmap(NULL, 2, rw, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(data != MAP_FAILED);
    CHECK_EQ(data[0], 0);
    CHECK_EQ(data[1], 0);
    data[1] = 'A';
    CHECK_EQ(msync(data, 2, MS_SYNC), 0);
    CHECK_EQ(data[1], 'A');
    CHECK_EQ(munmap(data, 2), 0);
    CHECK_EQ(close(reader), 0);
    CHECK_EQ(close(alias), 0);
    CHECK_EQ(unlink("mapping-alias.bin"), 0);
    check_descriptor_ownership();
    CHECK_EQ(unlink("mapping.bin"), 0);
    puts("ok private and anonymous mappings");
    return 0;
}
