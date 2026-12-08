// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifdef __wasi__

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "julia.h"
#include "julia_gcext.h"

void libsupport_init(void);
void jl_init_(jl_image_buf_t);

void *jl_image_pointers[6];
void *jl_image_unpack;
uint32_t jl_system_image_checksum;
const char jl_system_image_data[1];
size_t jl_system_image_size;

#define BLOCK_BYTES (4 * 1024 * 1024)
#define ROOTS 4096
#define ROUNDS 6

static unsigned finalized;

static void count_finalizer(void *object)
{
    assert(object != NULL);
    finalized++;
}

static void **fill_libc(void)
{
    void **first = NULL;
    for (size_t size = 64 * 1024 * 1024; size >= sizeof(void*); ) {
        void **block = (void**)malloc(size);
        if (block == NULL) {
            size /= 2;
            continue;
        }
        *block = first;
        first = block;
    }
    assert(sbrk(65536) == (void*)-1);
    return first;
}

static void free_libc(void **first)
{
    while (first != NULL) {
        void **next = (void**)*first;
        free(first);
        first = next;
    }
}

static jl_array_t *new_block(size_t size)
{
    return jl_alloc_array_1d(jl_array_uint8_type, size);
}

static void expect_oom(void)
{
    jl_excstack_t *stack = jl_current_task->excstack;
    JL_TRY {
        new_block(BLOCK_BYTES);
        assert(!"allocation succeeded at the ceiling");
    }
    JL_CATCH {
        assert(jl_current_exception(jl_current_task) == jl_memory_exception);
        assert(jl_current_task->excstack == stack);
    }
}

static void catch_in_julia(jl_value_t *drop, jl_array_t *holder, jl_value_t *bytes)
{
    jl_value_t *result = jl_call2(drop, (jl_value_t*)holder, bytes);
    if (result == NULL) {
        jl_static_show(JL_STDERR, jl_exception_occurred());
        fputc('\n', stderr);
        exit(1);
    }
    assert(result == jl_true);
    assert(jl_array_ptr_ref(holder, 0) == jl_nothing);
}

static void pressure(void)
{
    jl_array_t *weakrefs = NULL, *objects = NULL, *holder = NULL, *block = NULL;
    jl_value_t *bytes = NULL;
    JL_GC_PUSH5(&weakrefs, &objects, &holder, &block, &bytes);
    holder = jl_alloc_vec_any(1);
    jl_set_const(jl_main_module, jl_symbol("ceiling_oom"), jl_memory_exception);
    jl_value_t *drop = jl_eval_string(
        "function ceiling_drop(holder, bytes)\n"
        "    try\n"
        "        ccall(:jl_gc_managed_malloc, Core.Ptr{Core.Cvoid}, (Core.UInt,), bytes)\n"
        "        return false\n"
        "    catch err\n"
        "        Core.:(===)(err, ceiling_oom) || Core.throw(err)\n"
        "        r = Core.getfield(holder, :ref)\n"
        "        Core.memoryrefset!(r, Core.nothing, :not_atomic, true)\n"
        "        return true\n"
        "    end\n"
        "end\n"
        "ceiling_drop");
    assert(drop != NULL);
    bytes = jl_box_ulong(BLOCK_BYTES);
    catch_in_julia(drop, holder, jl_box_ulong(SIZE_MAX));
    size_t full_pages = 0;
    for (unsigned round = 1; round <= ROUNDS; round++) {
        weakrefs = jl_alloc_vec_any(ROOTS);
        objects = jl_alloc_vec_any(ROOTS);
        for (size_t i = 0; i < ROOTS; i++) {
            jl_weakref_t *wr = jl_gc_new_weakref(jl_nothing);
            jl_array_ptr_set(weakrefs, i, (jl_value_t*)wr);
            jl_value_t *obj = (jl_value_t*)jl_alloc_vec_any(1);
            jl_array_ptr_set(objects, i, obj);
            jl_gc_add_ptr_finalizer(jl_get_ptls_states(), obj, (void*)count_finalizer);
        }
        jl_array_ptr_set(holder, 0, (jl_value_t*)new_block(2 * BLOCK_BYTES));
        for (int i = 0; i < 4; i++)
            jl_gc_collect(JL_GC_INCREMENTAL);
        jl_value_t *young = (jl_value_t*)jl_alloc_vec_any(1);
        for (size_t i = 0; i < ROOTS; i++) {
            jl_weakref_t *wr = (jl_weakref_t*)jl_array_ptr_ref(weakrefs, i);
            wr->value = young;
            jl_gc_wb(wr, &wr->value, young);
        }

        void **filled = fill_libc();
        void *brk = sbrk(0);
        size_t pages = __builtin_wasm_memory_size(0);
        if (round == 1)
            full_pages = pages;
        assert(pages == full_pages);
        printf("ceiling full %u pages=%zu\n", round, pages);
        fflush(stdout);
        jl_gc_collect(JL_GC_FULL);
        assert(sbrk(0) == brk);
        assert(((jl_weakref_t*)jl_array_ptr_ref(weakrefs, 0))->value == jl_nothing);
        expect_oom();
        catch_in_julia(drop, holder, bytes);
        printf("ceiling caught %u\n", round);
        objects = NULL;
        block = new_block(BLOCK_BYTES);
        assert(finalized == round * ROOTS);
        jl_array_data(block, unsigned char)[0] = 0x5a;
        assert(sbrk(0) == brk);
        assert(__builtin_wasm_memory_size(0) == full_pages);
        printf("ceiling recovered %u finalized=%u\n", round, finalized);
        free_libc(filled);
        block = NULL;
        weakrefs = NULL;
        jl_gc_collect(JL_GC_FULL);
    }
    JL_GC_POP();
}

static jl_array_t *queue_roots;
static size_t queued;

static void enqueue_roots(int collection)
{
    (void)collection;
    for (size_t i = 0; i < jl_array_len(queue_roots); i++)
        queued += jl_gc_mark_queue_obj(jl_get_ptls_states(), jl_array_ptr_ref(queue_roots, i));
}

static void grow_queue(void)
{
    const size_t count = 300000;
    jl_array_t *roots = NULL;
    JL_GC_PUSH1(&roots);
    int enabled = jl_gc_enable(0);
    roots = jl_alloc_vec_any(count);
    for (size_t i = 0; i < count; i++)
        jl_array_ptr_set(roots, i, (jl_value_t*)jl_alloc_vec_any(1));
    queue_roots = roots;
    jl_gc_set_cb_root_scanner(enqueue_roots, 1);
    void **filled = fill_libc();
    void *brk = sbrk(0);
    jl_gc_enable(enabled);
    printf("ceiling queue full pages=%zu\n", __builtin_wasm_memory_size(0));
    fflush(stdout);
    jl_gc_collect(JL_GC_FULL);
    assert(queued >= count);
    assert(sbrk(0) == brk);
    jl_gc_set_cb_root_scanner(enqueue_roots, 0);
    queue_roots = NULL;
    roots = NULL;
    jl_gc_collect(JL_GC_FULL);
    free_libc(filled);
    printf("ceiling queue recovered queued=%zu\n", queued);
    JL_GC_POP();
}

uint64_t jl_hrtime(void);

static void timing(void)
{
    jl_array_t *roots = jl_alloc_vec_any(16384);
    JL_GC_PUSH1(&roots);
    for (size_t i = 0; i < jl_array_len(roots); i++)
        jl_array_ptr_set(roots, i, (jl_value_t*)jl_alloc_vec_any(1));
    for (int i = 0; i < 8; i++) {
        uint64_t start = jl_hrtime();
        for (int j = 0; j < 40; j++)
            jl_gc_collect(JL_GC_FULL);
        printf("ceiling timing %d %llu pages=%zu\n", i,
               (unsigned long long)(jl_hrtime() - start), __builtin_wasm_memory_size(0));
    }
    JL_GC_POP();
}

int main(int argc, char **argv)
{
    const char *path = getenv("PWD");
    if (path && chdir(path))
        return 2;
    libsupport_init();
    jl_options.compile_enabled = JL_OPTIONS_COMPILE_MIN;
    jl_init_((jl_image_buf_t){ JL_IMAGE_KIND_NONE });
    if (argc == 2 && !strcmp(argv[1], "timing"))
        timing();
    else if (argc == 2 && !strcmp(argv[1], "queue"))
        grow_queue();
    else if (argc == 1)
        pressure();
    else
        return 2;
    return 0;
}

#endif
