// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifdef __wasi__

#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "julia.h"

void jl_init_(jl_image_buf_t);
void libsupport_init(void);
void jl_switchto(jl_task_t **);
void jl_set_next_task(jl_task_t *);
void jl_wasm_set_root_suspendable(int);
uint32_t jl_get_num_stack_mappings(void);
int64_t jl_gc_live_bytes(void);

static jl_task_t *root;
static jl_array_t *next_on_done;

static void mark(const char *phase, size_t count)
{
    printf("probe %s %zu maps=%" PRIu32 " pages=%zu gc=%" PRId64 "\n",
           phase, count, jl_get_num_stack_mappings(), __builtin_wasm_memory_size(0),
           jl_gc_live_bytes());
    fflush(stdout);
}

static jl_value_t *eval(const char *code)
{
    jl_value_t *result = jl_eval_string(code);
    if (!result) {
        jl_static_show(JL_STDERR, jl_exception_occurred());
        fputc('\n', stderr);
        exit(1);
    }
    return result;
}

static int start(jl_task_t *task)
{
    int started = 1;
    JL_TRY {
        jl_switchto(&task);
    }
    JL_CATCH {
        jl_set_next_task(NULL);
        if (jl_current_exception(root) != jl_memory_exception)
            jl_rethrow();
        started = 0;
    }
    return started;
}

// A task given a stack size reserves its stack when it is created.
static jl_task_t *create(jl_value_t *body, size_t ssize)
{
    jl_task_t *task = NULL;
    JL_TRY {
        task = jl_new_task(body, jl_nothing, ssize);
    }
    JL_CATCH {
        if (jl_current_exception(root) != jl_memory_exception)
            jl_rethrow();
        task = NULL;
    }
    return task;
}

static void cohort(jl_value_t *body, size_t n, int check_transfer)
{
    const char *stack = getenv("TASK_STACK");
    size_t ssize = stack ? strtoul(stack, NULL, 10) : 0;
    jl_array_t *tasks = jl_alloc_vec_any(n);
    JL_GC_PUSH1(&tasks);
    for (size_t i = 0; ssize == 0 && i < n; i++)
        jl_array_ptr_set(tasks, i, jl_new_task(body, jl_nothing, 0));
    jl_gc_collect(JL_GC_FULL);
    mark("created", ssize == 0 ? n : 0);

    size_t i = 0;
    for (; i < n; i++) {
        if (ssize != 0) {
            jl_task_t *task = create(body, ssize);
            if (task == NULL) {
                mark("oom", i);
                break;
            }
            jl_array_ptr_set(tasks, i, task);
        }
        if (!start((jl_task_t*)jl_array_ptr_ref(tasks, i))) {
            mark("oom", i);
            break;
        }
        if (i >= 1023 && ((i + 1) & i) == 0)
            mark("starting", i + 1);
    }
    jl_gc_collect(JL_GC_FULL);
    mark("suspended", i);
    size_t first = 0;
    // A start that failed after allocating its task's stack leaves that stack
    // with the task; the handoff is checked on a task without one.
    size_t k = i;
    while (k < n && ((jl_task_t*)jl_array_ptr_ref(tasks, k))->ctx.stkbuf != NULL)
        k++;
    if (check_transfer && ssize == 0 && i > 0 && k < n) {
        jl_task_t *old = (jl_task_t*)jl_array_ptr_ref(tasks, 0);
        jl_task_t *next = (jl_task_t*)jl_array_ptr_ref(tasks, k);
        void *stack = old->ctx.stkbuf;
        jl_array_ptr_set(next_on_done, 0, (jl_value_t*)next);
        // Leave no memory for a new stack, so that `next` can start only on
        // `old`'s, and nothing the handoff allocates can succeed.
        void **filled = NULL;
        size_t filled_bytes = 0;
        for (size_t size = (size_t)64 << 20; size >= sizeof(void*); ) {
            void **block = (void**)malloc(size);
            if (block == NULL) {
                size /= 2;
                continue;
            }
            *block = filled;
            filled = block;
            filled_bytes += size;
        }
        mark("filled", filled_bytes);
        jl_switchto(&old);
        assert(old->_state == JL_TASK_STATE_DONE && old->ctx.stkbuf == NULL);
        assert(next->ctx.started && next->ctx.stkbuf == stack);
        jl_switchto(&next);
        assert(next->_state == JL_TASK_STATE_DONE);
        while (filled != NULL) {
            void **block = filled;
            filled = (void**)*block;
            free(block);
        }
        mark("transferred", i);
        first = 1;
    }
    for (size_t j = first; j < i; j++) {
        jl_task_t *task = (jl_task_t*)jl_array_ptr_ref(tasks, j);
        jl_switchto(&task);
        assert(task->_state == JL_TASK_STATE_DONE);
    }
    mark("finished", i);
    tasks = NULL;
    for (size_t j = 0; j < 4; j++)
        jl_gc_collect(JL_GC_FULL);
    mark("collected", i);
    JL_GC_POP();
}

static void churn(jl_value_t *body, size_t n)
{
    jl_task_t *task = NULL;
    size_t pages = __builtin_wasm_memory_size(0);
    uint32_t stacks = jl_get_num_stack_mappings();
    int64_t live_bytes = jl_gc_live_bytes();
    JL_GC_PUSH1(&task);
    for (size_t i = 1; i <= n; i++) {
        task = jl_new_task(body, jl_nothing, 0);
        jl_switchto(&task);
        assert(task->_state == JL_TASK_STATE_DONE);
        if (i % 10000 == 0)
            mark("churn", i);
    }
    task = NULL;
    jl_gc_collect(JL_GC_FULL);
    mark("collected", n);
    assert(jl_get_num_stack_mappings() <= stacks + 1);
    // On wasm64 the per-task exception buffers use malloc-backed GC allocations.
    // Round the 43.75 MiB default collection interval up to sbrk's 16 MiB growth quantum.
    size_t budget = sizeof(void*) == 8 ? 3 * 256 : 512;
    assert(__builtin_wasm_memory_size(0) - pages <= budget);
    // Warmup initializes the shared state. Full collection leaves no additional live task bytes.
    assert(jl_gc_live_bytes() <= live_bytes);
    JL_GC_POP();
}

// Takes the address space through sbrk until it fails. The break must stay
// representable: never the wrapped NULL, and at wasm32 short of the final page.
static void final_page(void)
{
    const size_t page = 65536, max_pages = SIZE_MAX / page;
    size_t chunk = 16384;
    mark("brk-start", (uintptr_t)sbrk(0) / page);
    while (chunk > 0) {
        errno = 0;
        void *got = sbrk((intptr_t)(chunk * page));
        if (got == (void*)-1) {
            assert(errno == ENOMEM);
            chunk /= 2;
        }
    }
    uintptr_t top = (uintptr_t)sbrk(0);
    mark("brk-full", top / page);
    assert(top != 0 && top != (uintptr_t)-1 && top % page == 0);
    if (sizeof(void*) == 4)
        assert(top / page == max_pages);
    errno = 0;
    void *refused = sbrk((intptr_t)page);
    assert(refused == (void*)-1 && errno == ENOMEM);
    assert((uintptr_t)sbrk(0) == top);
    void *big = malloc(64 * page);
    mark(big ? "brk-malloc-fit" : "brk-malloc-refused", top / page);
    free(big);
}

int main(int argc, char **argv)
{
    if (argc != 3 && argc != 4)
        return 2;
    int repeats = !strcmp(argv[1], "repeat") ? 4 : 1;
    int is_churn = !strcmp(argv[1], "churn");
    int is_brk = !strcmp(argv[1], "brk");
    if (repeats == 1 && !is_churn && !is_brk && strcmp(argv[1], "cohort"))
        return 2;
    const char *path = getenv("PWD");
    if (path && chdir(path))
        return 2;
    size_t n = strtoul(argv[2], NULL, 10);
    libsupport_init();
    jl_options.compile_enabled = JL_OPTIONS_COMPILE_MIN;
    jl_init_((jl_image_buf_t){ JL_IMAGE_KIND_NONE });
    jl_wasm_set_root_suspendable(1);
    root = jl_current_task;
    jl_set_const(jl_main_module, jl_symbol("probe_root"), (jl_value_t*)root);
    next_on_done = jl_alloc_vec_any(1);
    jl_array_ptr_set(next_on_done, 0, (jl_value_t*)root);
    jl_set_const(jl_main_module, jl_symbol("probe_next"), (jl_value_t*)next_on_done);
    eval("probe_switch(t) = (ccall(:jl_set_next_task, Core.Nothing, (Core.Any,), t); "
         "ccall(:jl_switch, Core.Nothing, ()))");
    eval("probe_body() = probe_switch(probe_root)");
    eval("probe_noop() = Core.nothing");
    eval("function probe_hook(t)\n"
         "    ccall(:jl_sigatomic_end, Core.Nothing, ())\n"
         "    r = Core.getfield(probe_next, :ref)\n"
         "    next = Core.memoryrefget(r, :not_atomic, true)\n"
         "    Core.memoryrefset!(r, probe_root, :not_atomic, true)\n"
         "    probe_switch(next)\n"
         "end");
    jl_base_module = jl_new_module(jl_symbol("ProbeBase"), jl_main_module);
    jl_set_const(jl_base_module, jl_symbol("task_done_hook"),
                 jl_get_global(jl_main_module, jl_symbol("probe_hook")));
    root->world_age = jl_get_world_counter();
    jl_task_t *warmup = jl_new_task(jl_get_global(jl_main_module, jl_symbol("probe_noop")), jl_nothing, 0);
    jl_switchto(&warmup);
    jl_gc_collect(JL_GC_FULL);
    mark("warm", 0);
    if (is_brk) {
        final_page();
    }
    else if (is_churn) {
        churn(jl_get_global(jl_main_module, jl_symbol("probe_noop")), n);
    }
    else {
        jl_value_t *body = jl_get_global(jl_main_module, jl_symbol("probe_body"));
        for (int i = 0; i < repeats; i++)
            cohort(body, n, argc == 4);
    }
    return 0;
}

#endif
