// This file is a part of Julia. License is MIT: https://julialang.org/license

extern int helper(int);
extern int *cell;
static int increment(int x) { return x + 1; }
static int values[2] = { 11, 12 };
int *volatile data = values + 1;
int (*volatile functions[])(int) = { increment, helper };

int entry(int x)
{
    return functions[x & 1](x) + *cell + *data;
}
