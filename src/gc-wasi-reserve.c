// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "platform.h"

#ifdef _OS_WASI_

#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gc-wasi-reserve.h"

#ifdef _P64
#define RESERVE_BYTES (16 * 1024 * 1024)
#else
#define RESERVE_BYTES (8 * 1024 * 1024)
#endif

typedef union {
    max_align_t align;
    struct {
        size_t size;
        int available;
    } block;
} reserve_header_t;

// Only collector metadata can borrow storage, and a live buffer can span collections.
static reserve_header_t reserve[RESERVE_BYTES / sizeof(reserve_header_t)];
static int reserve_enabled;

int jl_gc_wasi_reserve_enable(int enabled)
{
    int previous = reserve_enabled;
    reserve_enabled = enabled;
    return previous;
}

static int in_reserve(const void *ptr)
{
    return (uintptr_t)ptr - (uintptr_t)reserve < sizeof(reserve);
}

static reserve_header_t *next_block(reserve_header_t *block)
{
    return block + 1 + block->block.size;
}

static void *reserve_alloc(size_t bytes)
{
    if (!reserve_enabled || bytes > sizeof(reserve) - sizeof(*reserve))
        return NULL;
    const size_t count = (bytes + sizeof(*reserve) - 1) / sizeof(*reserve);
    reserve_header_t *end = reserve + sizeof(reserve) / sizeof(*reserve);
    if (reserve->block.size == 0) {
        reserve->block.size = end - reserve - 1;
        reserve->block.available = 1;
    }
    for (reserve_header_t *block = reserve; block < end; block = next_block(block)) {
        if (!block->block.available)
            continue;
        reserve_header_t *next = next_block(block);
        while (next < end && next->block.available) {
            block->block.size += 1 + next->block.size;
            next = next_block(block);
        }
        if (block->block.size < count)
            continue;
        if (block->block.size > count + 1) {
            reserve_header_t *tail = block + 1 + count;
            tail->block.size = block->block.size - count - 1;
            tail->block.available = 1;
            block->block.size = count;
        }
        block->block.available = 0;
        return block + 1;
    }
    return NULL;
}

void jl_gc_wasi_free(void *ptr)
{
    if (in_reserve(ptr))
        ((reserve_header_t *)ptr - 1)->block.available = 1;
    else
        free(ptr);
}

void *jl_gc_wasi_realloc(void *ptr, size_t old_size, size_t size)
{
    assert(size != 0);
    int saved_errno = errno;
    int reserved = in_reserve(ptr);
    void *result = reserved || ptr == NULL ? malloc(size) : realloc(ptr, size);
    if (result != NULL && !reserved) {
        errno = saved_errno;
        return result;
    }
    if (result == NULL)
        result = reserve_alloc(size);
    if (result == NULL) {
        perror(reserve_enabled ? "(julia) collector memory reserve exhausted" : "(julia) metadata allocation");
        abort();
    }
    if (ptr != NULL) {
        memcpy(result, ptr, old_size < size ? old_size : size);
        jl_gc_wasi_free(ptr);
    }
    errno = saved_errno;
    return result;
}

void *jl_gc_wasi_malloc(size_t size)
{
    return jl_gc_wasi_realloc(NULL, 0, size);
}

#endif
