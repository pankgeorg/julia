// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "gc-common.h"
#include "gc-stock.h"
#ifndef _OS_WINDOWS_
#  include <sys/resource.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

uv_mutex_t gc_pages_lock;
#ifdef _OS_WINDOWS_
// Pages whose commit failed, guarded by `gc_pages_lock`. They can't go back on
// the lock-free stack they were popped from (see the invariants in gc-stock.h).
static jl_gc_pagemeta_t *gc_pages_commit_failed;
#endif

JL_DLLEXPORT uint64_t jl_get_pg_size(void)
{
    return GC_PAGE_SZ;
}

// Try to allocate memory in chunks to permit faster allocation
// and improve memory locality of the pools
#ifdef _P64
#define DEFAULT_BLOCK_PG_ALLOC (4096) // 64 MB
#else
#define DEFAULT_BLOCK_PG_ALLOC (1024) // 16 MB
#endif
#define MIN_BLOCK_PG_ALLOC (1) // 16 KB

static int block_pg_cnt = DEFAULT_BLOCK_PG_ALLOC;

void jl_gc_init_page(void)
{
    if (GC_PAGE_SZ * block_pg_cnt < jl_page_size)
        block_pg_cnt = jl_page_size / GC_PAGE_SZ; // exact division
}

#ifndef MAP_NORESERVE // not defined in POSIX, FreeBSD, etc.
#define MAP_NORESERVE (0)
#endif

// Try to allocate a memory block for multiple pages
// Return `NULL` if allocation failed. Result is aligned to `GC_PAGE_SZ`.
static char *jl_gc_try_alloc_pages_(int pg_cnt) JL_NOTSAFEPOINT
{
    size_t pages_sz = GC_PAGE_SZ * pg_cnt;
#ifdef _OS_WINDOWS_
    char *mem = (char*)VirtualAlloc(NULL, pages_sz + GC_PAGE_SZ,
                                    MEM_RESERVE, PAGE_READWRITE);
    if (mem == NULL)
        return NULL;
#elif defined(_OS_WASI_)
    // Linear memory cannot be reserved without being committed, and the C
    // library's emulated mmap returns memory only as aligned as malloc's.
    char *mem = (char*)aligned_alloc(GC_PAGE_SZ, pages_sz);
    if (mem == NULL)
        return NULL;
    memset(mem, 0, pages_sz);
#else
    if (GC_PAGE_SZ > jl_page_size)
        pages_sz += GC_PAGE_SZ;
    char *mem = (char*)mmap(0, pages_sz, PROT_READ | PROT_WRITE,
                            MAP_NORESERVE | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED)
        return NULL;
#endif
    if (GC_PAGE_SZ > jl_page_size)
        // round data pointer up to the nearest gc_page_data-aligned
        // boundary if mmap didn't already do so.
        mem = (char*)gc_page_data(mem + GC_PAGE_SZ - 1);
    jl_atomic_fetch_add_relaxed(&gc_heap_stats.bytes_mapped, pages_sz);
    jl_atomic_fetch_add_relaxed(&gc_heap_stats.bytes_resident, pages_sz);
    return mem;
}

#ifdef _OS_WASI_
static jl_gc_pagemeta_t *jl_gc_try_alloc_page_block(unsigned pg_cnt) JL_NOTSAFEPOINT
{
    char *data = jl_gc_try_alloc_pages_(pg_cnt);
    if (data == NULL)
        return NULL;
    jl_gc_pagemeta_t *meta = (jl_gc_pagemeta_t*)calloc(pg_cnt, sizeof(jl_gc_pagemeta_t));
    if (meta != NULL) {
        for (unsigned i = 0; i < pg_cnt; i++) {
            meta[i].data = data + GC_PAGE_SZ * i;
            if (!gc_alloc_map_maybe_create(meta[i].data)) {
                free(meta);
                meta = NULL;
                break;
            }
        }
    }
    if (meta == NULL) {
        free(data);
        jl_atomic_fetch_add_relaxed(&gc_heap_stats.bytes_mapped, -(ssize_t)(GC_PAGE_SZ * pg_cnt));
        jl_atomic_fetch_add_relaxed(&gc_heap_stats.bytes_resident, -(ssize_t)(GC_PAGE_SZ * pg_cnt));
    }
    return meta;
}
#endif

// Allocate the memory for a new page. Starts with `block_pg_cnt` number
// of pages. Decrease 4x every time so that there is enough space for a few
// more chunks (or other allocations). The final page count is recorded
// and will be used as the starting count next time. If the page count is
// smaller `MIN_BLOCK_PG_ALLOC` a `jl_memory_exception` is thrown.
// Assumes `gc_pages_lock` is acquired, the lock is released before the
// exception is thrown.
#ifdef _OS_WASI_
STATIC_INLINE jl_gc_pagemeta_t *jl_gc_try_alloc_pages(void) JL_NOTSAFEPOINT_LEAVE_ENTER
#else
STATIC_INLINE char *jl_gc_try_alloc_pages(void) JL_NOTSAFEPOINT_LEAVE_ENTER
#endif
{
    unsigned pg_cnt = block_pg_cnt;
#ifdef _OS_WASI_
    jl_gc_pagemeta_t *mem = NULL;
#else
    char *mem = NULL;
#endif
    while (1) {
#ifdef _OS_WASI_
        if (__likely((mem = jl_gc_try_alloc_page_block(pg_cnt))))
#else
        if (__likely((mem = jl_gc_try_alloc_pages_(pg_cnt))))
#endif
            break;
        size_t min_block_pg_alloc = MIN_BLOCK_PG_ALLOC;
        if (GC_PAGE_SZ * min_block_pg_alloc < jl_page_size)
            min_block_pg_alloc = jl_page_size / GC_PAGE_SZ; // exact division
        if (pg_cnt >= 4 * min_block_pg_alloc) {
            pg_cnt /= 4;
            block_pg_cnt = pg_cnt;
        }
        else if (pg_cnt > min_block_pg_alloc) {
            block_pg_cnt = pg_cnt = min_block_pg_alloc;
        }
        else {
            uv_mutex_unlock(&gc_pages_lock);
            jl_throw(jl_memory_exception);
        }
    }
    return mem;
}

// get a new page, either from the freemap
// or from the kernel if none are available
NOINLINE jl_gc_pagemeta_t *jl_gc_alloc_page(void) JL_NOTSAFEPOINT
{
    int last_errno = errno;
#ifdef _OS_WINDOWS_
    DWORD last_error = GetLastError();
#endif
    jl_gc_pagemeta_t *meta = NULL;

    // try to get page from `pool_lazily_freed`
    meta = pop_lf_back(&global_page_pool_lazily_freed);
    if (meta != NULL) {
        jl_atomic_fetch_add_relaxed(&global_page_pool_lazily_freed_n, -(ssize_t)1);
        gc_alloc_map_set(meta->data, GC_PAGE_ALLOCATED);
        // page is already mapped
        return meta;
    }

    // try to get page from `pool_clean`
    meta = pop_lf_back(&global_page_pool_clean);
    if (meta != NULL) {
        gc_alloc_map_set(meta->data, GC_PAGE_ALLOCATED);
        goto exit;
    }

    // try to get page from `pool_freed`
    meta = pop_lf_back(&global_page_pool_freed);
    if (meta != NULL) {
#ifndef _OS_WASI_
        // a freed page was decommitted, except on WASI (jl_gc_free_page)
        jl_atomic_fetch_add_relaxed(&gc_heap_stats.bytes_resident, GC_PAGE_SZ);
#endif
        gc_alloc_map_set(meta->data, GC_PAGE_ALLOCATED);
#ifdef _OS_DARWIN_
        // the page was released with `MADV_FREE_REUSABLE` in `jl_gc_free_page`
        madvise(meta->data, GC_PAGE_SZ, MADV_FREE_REUSE);
#endif
        goto exit;
    }

    uv_mutex_lock(&gc_pages_lock);
    // another thread may have allocated a large block while we were waiting...
    meta = pop_lf_back(&global_page_pool_clean);
    if (meta != NULL) {
        uv_mutex_unlock(&gc_pages_lock);
        gc_alloc_map_set(meta->data, GC_PAGE_ALLOCATED);
        goto exit;
    }
#ifdef _OS_WINDOWS_
    meta = gc_pages_commit_failed;
    if (meta != NULL) {
        gc_pages_commit_failed = meta->next;
        uv_mutex_unlock(&gc_pages_lock);
        jl_atomic_fetch_add_relaxed(&gc_heap_stats.bytes_resident, GC_PAGE_SZ);
        gc_alloc_map_set(meta->data, GC_PAGE_ALLOCATED);
        goto exit;
    }
#endif
    {
        // must map a new set of pages
#ifdef _OS_WASI_
        meta = jl_gc_try_alloc_pages();
#else
        char *data = jl_gc_try_alloc_pages();
        meta = (jl_gc_pagemeta_t*)malloc_s(block_pg_cnt * sizeof(jl_gc_pagemeta_t));
#endif
        for (int i = 0; i < block_pg_cnt; i++) {
            jl_gc_pagemeta_t *pg = &meta[i];
#ifndef _OS_WASI_
            pg->data = data + GC_PAGE_SZ * i;
            gc_alloc_map_maybe_create(pg->data);
#endif
            if (i == 0) {
                gc_alloc_map_set(pg->data, GC_PAGE_ALLOCATED);
            }
            else {
                push_lf_back(&global_page_pool_clean, pg);
            }
        }
        uv_mutex_unlock(&gc_pages_lock);
    }
exit:
#ifdef _OS_WINDOWS_
    // The page was previously only reserved (jl_gc_try_alloc_pages_) or has been
    // decommitted (jl_gc_free_page), so it needs to be committed before use. This
    // charges the page against the system commit limit and can fail when that is
    // exhausted; returning it anyway would hand out memory that raises an access
    // violation on first touch, so undo and report out-of-memory instead (as
    // jl_gc_try_alloc_pages does when the reservation itself fails).
    if (VirtualAlloc(meta->data, GC_PAGE_SZ, MEM_COMMIT, PAGE_READWRITE) == NULL) {
        gc_alloc_map_set(meta->data, GC_PAGE_FREED);
        uv_mutex_lock(&gc_pages_lock);
        meta->next = gc_pages_commit_failed;
        gc_pages_commit_failed = meta;
        uv_mutex_unlock(&gc_pages_lock);
        jl_atomic_fetch_add_relaxed(&gc_heap_stats.bytes_resident, -(int64_t)GC_PAGE_SZ);
        SetLastError(last_error);
        errno = last_errno;
        jl_throw(jl_memory_exception);
    }
    SetLastError(last_error);
#endif
    errno = last_errno;
    return meta;
}

// return a page to the freemap allocator
NOINLINE void jl_gc_free_page(jl_gc_pagemeta_t *pg) JL_NOTSAFEPOINT
{
    void *p = pg->data;
    gc_alloc_map_set((char*)p, GC_PAGE_FREED);
    // Linear memory cannot give pages back to the host: on WASI a freed page
    // stays resident.
#ifndef _OS_WASI_
    // tell the OS we don't need these pages right now
    size_t decommit_size = GC_PAGE_SZ;
    if (GC_PAGE_SZ < jl_page_size) {
        // ensure so we don't release more memory than intended
        size_t n_pages = jl_page_size / GC_PAGE_SZ; // exact division
        decommit_size = jl_page_size;
        void *otherp = (void*)((uintptr_t)p & ~(jl_page_size - 1)); // round down to the nearest physical page
        p = otherp;
        while (n_pages--) {
            if (gc_alloc_map_is_set((char*)otherp)) {
                return;
            }
            otherp = (void*)((char*)otherp + GC_PAGE_SZ);
        }
    }
#ifdef _OS_WINDOWS_
    VirtualFree(p, decommit_size, MEM_DECOMMIT);
#elif defined(MADV_FREE)
    static int supports_madv_free = 1;
#ifdef _OS_DARWIN_
    // Pages released with `MADV_FREE` stay in the physical footprint of the process until
    // the kernel actually reclaims them under memory pressure, so the memory looks as if it
    // were still in use. `MADV_FREE_REUSABLE` drops them from the footprint right away;
    // `jl_gc_alloc_page` marks them with `MADV_FREE_REUSE` again when they are reused.
    if (madvise(p, decommit_size, MADV_FREE_REUSABLE) == 0) {
        msan_unpoison(p, decommit_size);
        jl_atomic_fetch_add_relaxed(&gc_heap_stats.bytes_resident, -decommit_size);
        return;
    }
#endif
    if (supports_madv_free) {
        if (madvise(p, decommit_size, MADV_FREE) == -1) {
            assert(errno == EINVAL);
            supports_madv_free = 0;
        }
    }
    if (!supports_madv_free) {
        madvise(p, decommit_size, MADV_DONTNEED);
    }
#else
    madvise(p, decommit_size, MADV_DONTNEED);
#endif
    msan_unpoison(p, decommit_size);
    jl_atomic_fetch_add_relaxed(&gc_heap_stats.bytes_resident, -decommit_size);
#endif
}

#ifdef __cplusplus
}
#endif
