// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "platform.h"

#ifdef _OS_WASI_
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

#define WASM_PAGE_SIZE 65536
#define GROW_PAGES 256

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
