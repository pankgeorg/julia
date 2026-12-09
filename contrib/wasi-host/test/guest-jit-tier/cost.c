// This file is a part of Julia. License is MIT: https://julialang.org/license

// The cost of entering the interpreter: a method that returns its argument, called through
// dispatch from C, timed over many calls. Linked with the tiering policy and without it
// (baseline.c), where the interpreter's entry hook is absent.

#include "julia.h"
#include "julia_internal.h"
#include <stdio.h>
#include <stdlib.h>

int tier_entry_cost(int argc, char **argv)
{
    long calls = argc > 1 ? atol(argv[1]) : 200000;
    jl_eval_string("cost_identity(x) = x");
    jl_value_t *f = jl_eval_string("cost_identity");
    jl_value_t *arg = jl_box_long(7);
    JL_GC_PUSH2(&f, &arg);
    double best = 1e300;
    for (int round = 0; round < 7; ++round) {
        uint64_t start = jl_hrtime();
        for (long i = 0; i < calls; ++i)
            jl_call1(f, arg);
        double ns = (double)(jl_hrtime() - start) / calls;
        printf("entry cost round %d: %.1f ns per call\n", round, ns);
        if (round > 0 && ns < best)
            best = ns;
    }
    JL_GC_POP();
    printf("entry cost: best %.1f ns per call over %ld calls (rounds 1-6)\n", best, calls);
    return 0;
}
