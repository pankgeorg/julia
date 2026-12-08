// This file is a part of Julia. License is MIT: https://julialang.org/license

#if defined(__wasi__)

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <uv.h>

struct mapping {
    struct mapping *next;
    unsigned char *data;
    unsigned char *original;
    size_t length;
    size_t backed;
    off_t offset;
    struct stat file;
    int fd;
    uint64_t lease;
    int source_fd;
    int shared_file;
    int *unmap_result;
};

static struct mapping *mappings;
static int finalizer_error;

int __real_close(int fd);

static int mapping_error(int error)
{
    errno = error;
    return -1;
}

static int same_file(const struct stat *a, const struct stat *b)
{
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

static int check_mapping_conflict(const struct stat *st, int shared, int writable, int growing)
{
    for (struct mapping *m = mappings; m; m = m->next) {
        if (m->shared_file && same_file(st, &m->file) &&
            ((shared && writable) || (m->fd >= 0 && (shared || growing))))
            return mapping_error(EBUSY);
    }
    return 0;
}

int jl_wasi_mmap_grow(int fd, int prot, int flags, int64_t extent)
{
    struct stat st;
    if (fstat(fd, &st) < 0)
        return -1;
    if (!S_ISREG(st.st_mode) || extent <= st.st_size)
        return 0;
    int shared = (flags & MAP_TYPE) == MAP_SHARED;
    if (check_mapping_conflict(&st, shared, prot & PROT_WRITE, 1) < 0)
        return -1;
    return ftruncate(fd, extent);
}

static int read_mapping(int fd, void *data, size_t length, off_t offset, int require_all)
{
    unsigned char *p = (unsigned char *)data;
    while (length > 0) {
        size_t count = length > SSIZE_MAX ? SSIZE_MAX : length;
        ssize_t n = pread(fd, p, count, offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return -1;
        if (n == 0) {
            if (require_all)
                return mapping_error(EBUSY);
            memset(p, 0, length);
            break;
        }
        p += n;
        offset += n;
        length -= n;
    }
    return 0;
}

static int flush_mapping(struct mapping *m, size_t start, size_t length)
{
    if (m->fd < 0)
        return 0;

    struct stat st;
    if (uv_wasi_fd_lease(m->fd, &m->lease) < 0 || fstat(m->fd, &st) < 0)
        return -1;
    if (!same_file(&m->file, &st) || st.st_size != m->file.st_size)
        return mapping_error(EBUSY);
    int flags = fcntl(m->fd, F_GETFL);
    if (flags < 0)
        return -1;
    if (flags & O_APPEND)
        return mapping_error(ENOTSUP);

    // Check the backing bytes before writing any part of the requested range.
    unsigned char current[4096];
    for (size_t pos = 0; pos < m->backed;) {
        size_t n = m->backed - pos;
        if (n > sizeof(current))
            n = sizeof(current);
        if (read_mapping(m->fd, current, n, m->offset + (off_t)pos, 1) < 0)
            return -1;
        if (memcmp(current, m->original + pos, n) != 0)
            return mapping_error(EBUSY);
        pos += n;
    }

    if (start < m->backed) {
        size_t count = m->backed - start;
        if (count > length)
            count = length;
        while (count > 0 && memcmp(m->original + start, m->data + start, count) != 0) {
            size_t chunk = count > SSIZE_MAX ? SSIZE_MAX : count;
            ssize_t n = pwrite(m->fd, m->data + start, chunk, m->offset + (off_t)start);
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0)
                return -1;
            if (n == 0)
                return mapping_error(EIO);
            memcpy(m->original + start, m->data + start, n);
            start += n;
            count -= n;
        }
    }
    return fsync(m->fd);
}

static void flush_live_mappings(void)
{
    int error = finalizer_error;
    for (struct mapping *m = mappings; m; m = m->next) {
        if (flush_mapping(m, 0, m->length) < 0 && !error)
            error = errno;
    }
    if (error) {
        fprintf(stderr, "mmap write-back at exit: %s\n", strerror(error));
        fflush(stderr);
        _Exit(EXIT_FAILURE);
    }
}

void *__wrap_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset)
{
    (void)addr;
    size_t page = getpagesize();
    int type = flags & MAP_TYPE;
    if (length == 0 || offset < 0 || (uint64_t)offset % page != 0 ||
        (type != MAP_SHARED && type != MAP_PRIVATE) || prot == PROT_NONE ||
        (prot & ~(PROT_READ | PROT_WRITE))) {
        errno = EINVAL;
        return MAP_FAILED;
    }
    if (flags & ~(MAP_TYPE | MAP_ANONYMOUS)) {
        errno = ENOTSUP;
        return MAP_FAILED;
    }
    if (length > SIZE_MAX - (page - 1)) {
        errno = ENOMEM;
        return MAP_FAILED;
    }

    if ((uint64_t)length > (uint64_t)(INT64_MAX - offset)) {
        errno = EOVERFLOW;
        return MAP_FAILED;
    }

    struct stat st = {0};
    int anonymous = (flags & MAP_ANONYMOUS) != 0;
    int shared = !anonymous && type == MAP_SHARED;
    int writable = shared && (prot & PROT_WRITE);
    size_t backed = anonymous ? 0 : length;
    if (!anonymous) {
        int mode = fcntl(fd, F_GETFL);
        if (mode < 0 || fstat(fd, &st) < 0)
            return MAP_FAILED;
        if (!(mode & O_RDONLY) || (writable && !(mode & O_WRONLY))) {
            errno = EACCES;
            return MAP_FAILED;
        }
        if (writable && ((mode & O_APPEND) || !S_ISREG(st.st_mode))) {
            errno = ENOTSUP;
            return MAP_FAILED;
        }
        if (S_ISREG(st.st_mode)) {
            uint64_t remaining = offset < st.st_size ? (uint64_t)(st.st_size - offset) : 0;
            if (remaining == 0 || length > (remaining + page - 1) / page * page) {
                errno = EINVAL;
                return MAP_FAILED;
            }
            if (length > remaining)
                backed = remaining;
        }
        if (shared && check_mapping_conflict(&st, shared, writable, 0) < 0)
            return MAP_FAILED;
    }

    struct mapping *m = (struct mapping *)calloc(1, sizeof(*m));
    if (m == NULL)
        return MAP_FAILED;
    m->fd = -1;
    m->source_fd = fd;
    m->length = length;
    m->backed = backed;
    m->offset = offset;
    m->file = st;
    m->shared_file = shared;
    size_t allocation = (length + page - 1) / page * page;
    void *data;
    int error = posix_memalign(&data, page, allocation);
    if (error) {
        errno = error;
        goto fail;
    }
    m->data = (unsigned char *)data;
    if (backed && read_mapping(fd, data, backed, offset, S_ISREG(st.st_mode)) < 0)
        goto fail;
    memset(m->data + backed, 0, allocation - backed);
    if (writable) {
        static int registered;
        m->original = (unsigned char *)malloc(backed);
        if (!m->original)
            goto fail;
        memcpy(m->original, data, backed);
        m->fd = uv_wasi_fd_lease(fd, &m->lease);
        if (m->fd < 0)
            goto fail;
        if (!registered) {
            if (atexit(flush_live_mappings) != 0) {
                errno = ENOMEM;
                goto fail;
            }
            registered = 1;
        }
    }
    m->next = mappings;
    mappings = m;
    return data;

fail:
    error = errno;
    if (m->fd >= 0)
        __real_close(m->fd);
    free(m->original);
    free(m->data);
    free(m);
    errno = error;
    return MAP_FAILED;
}

int msync(void *addr, size_t length, int flags)
{
    size_t page = getpagesize();
    if ((flags != MS_SYNC && flags != MS_ASYNC) || (uintptr_t)addr % page != 0)
        return mapping_error((flags & MS_INVALIDATE) ? ENOTSUP : EINVAL);
    for (struct mapping *m = mappings; m; m = m->next) {
        uintptr_t start = (uintptr_t)addr - (uintptr_t)m->data;
        size_t allocation = (m->length + page - 1) / page * page;
        if (start < allocation && length <= allocation - start)
            return length ? flush_mapping(m, start, length) : 0;
    }
    return mapping_error(ENOMEM);
}

static int unmap(void *addr, size_t length, int finalizing)
{
    for (struct mapping **link = &mappings; *link; link = &(*link)->next) {
        struct mapping *m = *link;
        if (m->data != addr)
            continue;
        if (length != m->length)
            return mapping_error(ENOTSUP);
        int error = flush_mapping(m, 0, length) < 0 ? errno : 0;
        *link = m->next;
        if (m->fd >= 0 && uv_wasi_fd_lease(m->fd, &m->lease) >= 0)
            __real_close(m->fd);
        if (finalizing) {
            if (m->unmap_result) {
                *m->unmap_result = error;
                error = 0;
            }
            else if (error && !finalizer_error) {
                finalizer_error = error;
            }
        }
        free(m->original);
        free(m->data);
        free(m);
        return error ? mapping_error(error) : 0;
    }
    return mapping_error(EINVAL);
}

int __wrap_munmap(void *addr, size_t length)
{
    return unmap(addr, length, 0);
}

int jl_wasi_munmap_finalizer(void *addr, size_t length)
{
    return unmap(addr, length, 1);
}

void jl_wasi_munmap_result(void *addr, int *result, int reset)
{
    for (struct mapping *m = mappings; m; m = m->next) {
        if ((uintptr_t)addr - (uintptr_t)m->data >= m->length)
            continue;
        if (reset) {
            if (m->unmap_result == result)
                m->unmap_result = NULL;
        }
        else if (!m->unmap_result) {
            m->unmap_result = result;
        }
        return;
    }
}

int __wrap_close(int fd)
{
    int error = 0;
    for (struct mapping *m = mappings; m; m = m->next) {
        if (m->fd < 0 || m->source_fd != fd)
            continue;
        m->source_fd = -1;
        struct stat st;
        if (fstat(fd, &st) == 0 && same_file(&m->file, &st) &&
            flush_mapping(m, 0, m->length) < 0 && !error)
            error = errno;
    }
    int result = __real_close(fd);
    return error ? mapping_error(error) : result;
}

#endif
