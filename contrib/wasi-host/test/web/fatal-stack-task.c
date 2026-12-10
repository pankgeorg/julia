// This file is a part of Julia. License is MIT: https://julialang.org/license

#include <stdio.h>
#include "../../../../src/support/platform.h"
#include "../../../../src/wasm-host.h"

static unsigned recurse(void);
static unsigned (*volatile next_call)(void) = recurse;
static unsigned recurse(void)
{
    return next_call() + 1;
}

static int root;
static int task;

JL_WASM_HOST_EXPORT("task_entry")
unsigned task_entry(struct _jl_wasm_execution_t *execution)
{
    return recurse();
}

int main(void)
{
    puts("starting unchecked task");
    fflush(stdout);
    // The host finds its import module by wait, wake or io, as the runtime imports them.
    jl_wasm_host_wait(0, NULL, 0, JL_WASM_HOST_NO_OPERATION);
    jl_wasm_host_task_switch((void *)&root, (void *)&task, 1);
    puts("unexpected task return");
    return 0;
}
