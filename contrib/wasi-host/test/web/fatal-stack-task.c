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
    jl_wasm_host_task_switch((void *)&root, (void *)&task, 1);
    puts("unexpected task return");
    return 0;
}
