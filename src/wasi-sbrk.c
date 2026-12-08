// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "platform.h"

#ifdef _OS_WASI_
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

#define WASM_PAGE_SIZE 65536
#define GROW_PAGES 256
// The break, and so every address sbrk returns, stays at most this many pages
// so that it is representable and never (void*)-1. On wasm32 this withholds
// the final page of the 4 GiB address space.
#define MAX_BREAK_PAGES (SIZE_MAX / WASM_PAGE_SIZE)

void *sbrk(intptr_t increment)
{
    if (increment < 0 || increment % WASM_PAGE_SIZE)
        abort();

    // Keep the program break separate from the pages reserved for later calls.
    static size_t unused_pages;
    static size_t reserved_end;
    size_t end = __builtin_wasm_memory_size(0);
    if (end != reserved_end)
        unused_pages = 0;
    size_t start = end - unused_pages;
    size_t pages = (size_t)increment / WASM_PAGE_SIZE;
    if (start > MAX_BREAK_PAGES || pages > MAX_BREAK_PAGES - start) {
        errno = ENOMEM;
        return (void*)-1;
    }
    if (pages > unused_pages) {
        size_t needed = pages - unused_pages;
        size_t grow = needed;
        if (needed < GROW_PAGES && __builtin_wasm_memory_grow(0, GROW_PAGES) != SIZE_MAX) {
            grow = GROW_PAGES;
        }
        else if (__builtin_wasm_memory_grow(0, needed) == SIZE_MAX) {
            errno = ENOMEM;
            return (void*)-1;
        }
        reserved_end = end + grow;
        unused_pages += grow;
    }
    unused_pages -= pages;
    return (void*)(start * WASM_PAGE_SIZE);
}
#endif
