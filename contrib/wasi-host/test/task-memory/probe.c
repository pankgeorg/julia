// This file is a part of Julia. License is MIT: https://julialang.org/license

#ifdef __wasi__

#include <assert.h>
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

void *jl_image_pointers[6];
void *jl_image_unpack;
uint32_t jl_system_image_checksum;
const char jl_system_image_data[1];
size_t jl_system_image_size;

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

static void cohort(jl_value_t *body, size_t n, int check_transfer)
{
    jl_array_t *tasks = jl_alloc_vec_any(n);
    JL_GC_PUSH1(&tasks);
    for (size_t i = 0; i < n; i++)
        jl_array_ptr_set(tasks, i, jl_new_task(body, jl_nothing, 0));
    jl_gc_collect(JL_GC_FULL);
    mark("created", n);

    size_t i = 0;
    for (; i < n; i++) {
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
    if (check_transfer && i > 0 && i < n) {
        jl_task_t *old = (jl_task_t*)jl_array_ptr_ref(tasks, 0);
        jl_task_t *next = (jl_task_t*)jl_array_ptr_ref(tasks, i);
        void *stack = old->ctx.stkbuf;
        jl_array_ptr_set(next_on_done, 0, (jl_value_t*)next);
        jl_switchto(&old);
        assert(old->_state == JL_TASK_STATE_DONE && old->ctx.stkbuf == NULL);
        assert(next->ctx.started && next->ctx.stkbuf == stack);
        jl_switchto(&next);
        assert(next->_state == JL_TASK_STATE_DONE);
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
    assert(__builtin_wasm_memory_size(0) - pages <= 512);
    JL_GC_POP();
}

int main(int argc, char **argv)
{
    if (argc != 3 && argc != 4)
        return 2;
    int repeats = !strcmp(argv[1], "repeat") ? 4 : 1;
    int is_churn = !strcmp(argv[1], "churn");
    if (repeats == 1 && !is_churn && strcmp(argv[1], "cohort"))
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
    if (is_churn) {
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
