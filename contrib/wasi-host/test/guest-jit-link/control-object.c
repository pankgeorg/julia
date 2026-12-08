// This file is a part of Julia. License is MIT: https://julialang.org/license

extern int fixture_data;
extern int fixture_runtime(int);
static volatile int local_data = 1;

static int step(int x)
{
    return x + local_data;
}

int (*volatile indirect_step)(int) = step;

int fixture_entry(int x)
{
    return fixture_runtime(indirect_step(x)) + fixture_data;
}
