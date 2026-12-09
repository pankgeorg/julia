/* This file is a part of Julia. License is MIT: https://julialang.org/license */

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>

struct rlimit { uint64_t rlim_cur, rlim_max; };

extern mode_t umask(mode_t mask);
extern int getrlimit(int resource, struct rlimit *limit);
extern int setrlimit(int resource, const struct rlimit *limit);

int main(void)
{
    const int core_limit = 4;
    struct rlimit limit = {1, 2};

    errno = 0;
    assert(umask(077) == (mode_t)-1 && errno == ENOSYS);
    errno = 0;
    assert(getrlimit(core_limit, &limit) == -1 && errno == ENOSYS);
    assert(limit.rlim_cur == 1 && limit.rlim_max == 2);
    errno = 0;
    assert(setrlimit(core_limit, &limit) == -1 && errno == ENOSYS);
    puts("ok process mask and resource limits return ENOSYS");
    return 0;
}
