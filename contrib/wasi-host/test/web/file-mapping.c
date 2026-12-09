// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "../check.h"
#include <fcntl.h>
#include <sys/mman.h>

static void check_bytes(int fd, const char *expected)
{
    char bytes[3];
    CHECK_EQ(pread(fd, bytes, sizeof(bytes), 0), sizeof(bytes));
    CHECK(memcmp(bytes, expected, sizeof(bytes)) == 0);
}

int main(void)
{
    test_init();
    int fd = open("mapping.bin", O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0);
    CHECK_EQ(write(fd, "abc", 3), 3);
    int reader = open("mapping.bin", O_RDONLY);
    CHECK(reader >= 0);
    char *map = mmap(NULL, 3, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    map[0] = 'x';
    check_bytes(reader, "abc");
    CHECK_EQ(msync(map, 3, MS_SYNC), 0);
    check_bytes(reader, "xbc");
    map[1] = 'y';
    CHECK_EQ(close(fd), 0);
    check_bytes(reader, "xyc");
    map[2] = 'z';
    CHECK_EQ(munmap(map, 3), 0);
    CHECK_EQ(close(reader), 0);
    reader = open("mapping.bin", O_RDONLY);
    CHECK(reader >= 0);
    check_bytes(reader, "xyz");
    CHECK_EQ(close(reader), 0);
    CHECK_EQ(unlink("mapping.bin"), 0);
    OK("shared mapping bytes visible after msync, close and munmap");
    return 0;
}
