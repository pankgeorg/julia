// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifdef __wasi__

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include "julia.h"
#include "julia_internal.h"
#include "julia_gcext.h"

// Checks stay active whatever the build's assertion setting.
#define CHECK(cond) ((cond) ? (void)0 : check_failed(#cond, __LINE__))

static void check_failed(const char *what, int line)
{
    fprintf(stderr, "probe.c:%d: check failed: %s\n", line, what);
    fflush(stderr);
    abort();
}

void libsupport_init(void);
void jl_init_(jl_image_buf_t);
void jl_exit_on_sigint(int);
void jl_install_sigint_handler(void);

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
    CHECK(object != NULL);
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
    CHECK(sbrk(65536) == (void*)-1);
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

void jl_wasm_stack_check(void);

static NOINLINE unsigned recurse_at_ceiling(unsigned depth)
{
    volatile unsigned char frame[4096];
    jl_wasm_stack_check();
    frame[depth % sizeof(frame)] = 1;
    if (depth == 0)
        return frame[0];
    return recurse_at_ceiling(depth - 1) + frame[depth % sizeof(frame)];
}

static void nested_stack_overflow(jl_excstack_t *stack)
{
    size_t top = stack->top;
    void *brk = sbrk(0);
    JL_TRY {
        recurse_at_ceiling(1024);
        CHECK(!"recursion returned at the ceiling");
    }
    JL_CATCH {
        CHECK(jl_current_exception(jl_current_task) == jl_stackovf_exception);
        CHECK(jl_current_task->excstack == stack);
        CHECK(sbrk(0) == brk);
    }
    CHECK(stack->top == top);
    CHECK(jl_current_exception(jl_current_task) == jl_memory_exception);
    puts("ceiling caught StackOverflowError inside OutOfMemoryError handler");
}

static void expect_oom(int nested)
{
    jl_excstack_t *stack = jl_current_task->excstack;
    JL_TRY {
        new_block(BLOCK_BYTES);
        CHECK(!"allocation succeeded at the ceiling");
    }
    JL_CATCH {
        CHECK(jl_current_exception(jl_current_task) == jl_memory_exception);
        CHECK(jl_current_task->excstack == stack);
        if (nested)
            nested_stack_overflow(stack);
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
    CHECK(result == jl_true);
    CHECK(jl_array_ptr_ref(holder, 0) == jl_nothing);
}

static void pressure(int nested)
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
    CHECK(drop != NULL);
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
        CHECK(pages == full_pages);
        printf("ceiling full %u pages=%zu\n", round, pages);
        fflush(stdout);
        jl_gc_collect(JL_GC_FULL);
        CHECK(sbrk(0) == brk);
        CHECK(((jl_weakref_t*)jl_array_ptr_ref(weakrefs, 0))->value == jl_nothing);
        expect_oom(nested && round == 1);
        catch_in_julia(drop, holder, bytes);
        printf("ceiling caught %u\n", round);
        objects = NULL;
        block = new_block(BLOCK_BYTES);
        CHECK(finalized == round * ROOTS);
        jl_array_data(block, unsigned char)[0] = 0x5a;
        CHECK(sbrk(0) == brk);
        CHECK(__builtin_wasm_memory_size(0) == full_pages);
        printf("ceiling recovered %u finalized=%u\n", round, finalized);
        free_libc(filled);
        block = NULL;
        weakrefs = NULL;
        jl_gc_collect(JL_GC_FULL);
    }
    JL_GC_POP();
}

static void self_interrupt(void)
{
    jl_install_sigint_handler();
    jl_exit_on_sigint(0);
    JL_TRY {
        CHECK(uv_kill(uv_os_getpid(), SIGINT) == 0);
        jl_wasm_safepoint_poll(jl_get_ptls_states());
        CHECK(!"self SIGINT returned from poll");
    }
    JL_CATCH {
        CHECK(jl_current_exception(jl_current_task) == jl_interrupt_exception);
    }
    puts("caught InterruptException from self SIGINT");
}

static int try_weakref(jl_array_t *roots, size_t i)
{
    JL_TRY {
        jl_array_ptr_set(roots, i, (jl_value_t*)jl_gc_new_weakref(jl_nothing));
    }
    JL_CATCH {
        CHECK(jl_current_exception(jl_current_task) == jl_memory_exception);
        return 0;
    }
    return 1;
}

static int try_finalizer(jl_value_t *target)
{
    JL_TRY {
        jl_gc_add_ptr_finalizer(jl_current_task->ptls, target, (void*)count_finalizer);
    }
    JL_CATCH {
        CHECK(jl_current_exception(jl_current_task) == jl_memory_exception);
        return 0;
    }
    return 1;
}

static int try_owned(jl_array_t *roots, size_t i, void *buffer)
{
    JL_TRY {
        jl_array_ptr_set(roots, i, (jl_value_t*)jl_ptr_to_array_1d(jl_array_uint8_type, buffer, 64, 1));
    }
    JL_CATCH {
        CHECK(jl_current_exception(jl_current_task) == jl_memory_exception);
        return 0;
    }
    return 1;
}

// At a full break, each registration fits its tracking list (after the collection the runtime
// runs when the list cannot grow) or raises OutOfMemoryError; once memory is back it succeeds.
static void registration(void)
{
    jl_ptls_t ptls = jl_current_task->ptls;
    jl_array_t *roots = NULL, *target = NULL;
    JL_GC_PUSH2(&roots, &target);

    jl_gc_collect(JL_GC_FULL);
    small_arraylist_t *refs = &ptls->gc_tls_common.heap.weak_refs;
    roots = jl_alloc_vec_any(4 * refs->max + 64);
    size_t n = 0;
    while (refs->len < refs->max)
        CHECK(try_weakref(roots, n++));
    void **filled = fill_libc();
    void *brk = sbrk(0);
    printf("ceiling weak registration full len=%zu\n", (size_t)refs->len);
    fflush(stdout);
    while (try_weakref(roots, n))
        CHECK(++n < jl_array_len(roots));
    CHECK(refs->len == refs->max);
    CHECK(sbrk(0) == brk);
    free_libc(filled);
    CHECK(try_weakref(roots, n));
    roots = NULL;
    jl_gc_collect(JL_GC_FULL);

    arraylist_t *finalizers = &ptls->finalizers;
    target = jl_alloc_vec_any(1);
    unsigned before = finalized;
    size_t pairs = 0;
    while (finalizers->len + 2 <= finalizers->max) {
        CHECK(try_finalizer((jl_value_t*)target));
        pairs++;
    }
    filled = fill_libc();
    brk = sbrk(0);
    printf("ceiling finalizer registration full len=%zu\n", finalizers->len);
    fflush(stdout);
    while (try_finalizer((jl_value_t*)target))
        CHECK(++pairs < ((size_t)1 << 24));
    CHECK(sbrk(0) == brk);
    free_libc(filled);
    CHECK(try_finalizer((jl_value_t*)target));
    pairs++;
    target = NULL;
    jl_gc_collect(JL_GC_FULL);
    CHECK(finalized - before == pairs);

    jl_gc_collect(JL_GC_FULL);
    small_arraylist_t *owned = &ptls->gc_tls_common.heap.mallocarrays;
    size_t nbuffers = 4 * owned->max + 64;
    roots = jl_alloc_vec_any(nbuffers);
    void **buffers = (void**)malloc(nbuffers * sizeof(void*));
    CHECK(buffers != NULL);
    for (size_t i = 0; i < nbuffers; i++)
        CHECK((buffers[i] = malloc(64)) != NULL);
    n = 0;
    while (owned->len < owned->max) {
        CHECK(try_owned(roots, n, buffers[n]));
        n++;
    }
    filled = fill_libc();
    brk = sbrk(0);
    printf("ceiling owned buffer registration full len=%zu\n", (size_t)owned->len);
    fflush(stdout);
    while (try_owned(roots, n, buffers[n]))
        CHECK(++n < nbuffers);
    CHECK(owned->len == owned->max);
    CHECK(sbrk(0) == brk);
    free_libc(filled);
    CHECK(try_owned(roots, n, buffers[n]));
    for (size_t i = n + 1; i < nbuffers; i++)
        free(buffers[i]);
    free(buffers);
    roots = NULL;
    jl_gc_collect(JL_GC_FULL);
    printf("ceiling registrations recovered finalized=%u\n", finalized);
    JL_GC_POP();
}

static void nest_emergencies(const char *errors, jl_excstack_t *stack, void *brk)
{
    if (*errors == '\0')
        return;
    size_t top = stack->top;
    JL_TRY {
        if (*errors == 'S')
            jl_wasm_throw_stack_overflow();
        jl_throw(jl_memory_exception);
    }
    JL_CATCH {
        jl_value_t *expected = *errors == 'S' ? jl_stackovf_exception : jl_memory_exception;
        CHECK(jl_current_exception(jl_current_task) == expected);
        CHECK(jl_current_task->excstack == stack);
        CHECK(stack->top >= top + 2);
        CHECK(sbrk(0) == brk);
        nest_emergencies(errors + 1, stack, brk);
        CHECK(jl_current_exception(jl_current_task) == expected);
    }
    CHECK(stack->top == top);
}

static void seed_exception_stack(jl_excstack_t *stack, size_t free_words)
{
    CHECK(stack->top == 0);
    stack->top = (stack->reserved_size - free_words) & ~(size_t)1;
    jl_bt_element_t *entries = jl_excstack_raw(stack);
    for (size_t i = 0; i < stack->top; i += 2) {
        entries[i].uintptr = 0;
        entries[i + 1].jlvalue = jl_nothing;
    }
}

// Makes the exception stack too large for a pool cell, so growing it needs the C heap.
static void enlarge_exception_stack(void)
{
    jl_bt_element_t bt[1024];
    memset(bt, 0, sizeof(bt));
    jl_push_excstack(jl_current_task, &jl_current_task->excstack, jl_nothing, bt, 1024);
    jl_current_task->excstack->top = 0;
}

static void emergencies(int fatal)
{
    enlarge_exception_stack();
    jl_excstack_t *stack = jl_current_task->excstack;
    void **filled = fill_libc();
    void *brk = sbrk(0);
    if (fatal) {
        seed_exception_stack(stack, 0);
        nest_emergencies("O", stack, brk);
        CHECK(!"emergency stack exhaustion returned");
    }
    const char *cases[] = {"OS", "SO", "OSOSOSOS", "SOSOSOSO", "OOOOOOOO", "SSSSSSSS"};
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        seed_exception_stack(stack, strlen(cases[i]) * 2);
        for (int repeat = 0; repeat < 2; repeat++)
            nest_emergencies(cases[i], stack, brk);
        stack->top = 0;
        printf("ceiling nested %s twice\n", cases[i]);
    }
    free_libc(filled);
    // Beyond the reserve, the exception stack grows by allocating once memory is available.
    seed_exception_stack(stack, 0);
    size_t seeded = stack->top;
    JL_TRY {
        jl_throw(jl_memory_exception);
    }
    JL_CATCH {
        CHECK(jl_current_exception(jl_current_task) == jl_memory_exception);
        CHECK(jl_current_task->excstack != stack);
        CHECK(jl_current_task->excstack->top >= seeded + 2);
        JL_TRY {
            jl_wasm_throw_stack_overflow();
        }
        JL_CATCH {
            CHECK(jl_current_exception(jl_current_task) == jl_stackovf_exception);
        }
    }
    jl_current_task->excstack->top = 0;
    puts("ceiling nested beyond the reserve grew the exception stack");
}

static ws_array_t *mark_queue_array(void)
{
    return jl_atomic_load_relaxed(&jl_current_task->ptls->gc_tls.mark_queue.ptr_queue.array);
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
    const size_t counts[] = {2200000, 3200000};
    const size_t depth = 50000;
    jl_array_t *roots = NULL, *chain = NULL;
    jl_weakref_t *deep_leaf = NULL, *big_leaf = NULL;
    JL_GC_PUSH4(&roots, &chain, &deep_leaf, &big_leaf);
    for (size_t round = 0; round < sizeof(counts) / sizeof(*counts); round++) {
        size_t count = counts[round];
        int enabled = jl_gc_enable(0);
        chain = jl_alloc_vec_any(1);
        deep_leaf = jl_gc_new_weakref((jl_value_t*)chain);
        for (size_t i = 0; i < depth; i++) {
            jl_array_t *link = jl_alloc_vec_any(1);
            jl_array_ptr_set(link, 0, (jl_value_t*)chain);
            chain = link;
        }
        roots = jl_alloc_vec_any(count);
        for (size_t i = 0; i < count; i++)
            jl_array_ptr_set(roots, i, (jl_value_t*)jl_alloc_vec_any(1));
        jl_array_ptr_set((jl_array_t*)jl_array_ptr_ref(roots, count - 2), 0, (jl_value_t*)chain);
        chain = NULL;
        char data[4096] = {0};
        jl_value_t *big = jl_pchar_to_string(data, sizeof(data));
        big_leaf = jl_gc_new_weakref(big);
        jl_array_ptr_set(roots, count - 1, big);

        queue_roots = roots;
        queued = 0;
        jl_gc_set_cb_root_scanner(enqueue_roots, 1);
        void **filled = fill_libc();
        void *brk = sbrk(0);
        jl_gc_enable(enabled);
        printf("ceiling queue full round=%zu roots=%zu depth=%zu pages=%zu\n",
               round + 1, count, depth, __builtin_wasm_memory_size(0));
        fflush(stdout);
        ws_array_t *queue = mark_queue_array();
        size_t capacity = queue->capacity;
        jl_gc_collect(JL_GC_FULL);
        CHECK(mark_queue_array() == queue && queue->capacity == capacity);
        CHECK(queued >= count);
        CHECK(deep_leaf->value != jl_nothing);
        CHECK(big_leaf->value != jl_nothing);
        CHECK(sbrk(0) == brk);
        jl_gc_set_cb_root_scanner(enqueue_roots, 0);
        queue_roots = NULL;
        roots = NULL;
        jl_gc_collect(JL_GC_FULL);
        CHECK(deep_leaf->value == jl_nothing);
        CHECK(big_leaf->value == jl_nothing);
        CHECK(sbrk(0) == brk);
        free_libc(filled);
        printf("ceiling queue recovered queued=%zu\n", queued);
    }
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
    else if (argc == 2 && !strcmp(argv[1], "registration"))
        registration();
    else if (argc == 2 && !strcmp(argv[1], "emergency"))
        emergencies(0);
    else if (argc == 2 && !strcmp(argv[1], "emergency-fatal"))
        emergencies(1);
    else if (argc == 2 && !strcmp(argv[1], "nested-pressure"))
        pressure(1);
    else if (argc == 2 && !strcmp(argv[1], "self-interrupt"))
        self_interrupt();
    else if (argc == 1)
        pressure(0);
    else
        return 2;
    return 0;
}

#endif
