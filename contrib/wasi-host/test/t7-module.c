/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* A module that reaches the host through an import module of its own name:
 * the loader reads the name from the module. With SECOND_MODULE it names a
 * second host module, which the loader refuses. */

#include <stdio.h>

#define HOST_IMPORT(module, name) \
  __attribute__((import_module(module), import_name(name)))

HOST_IMPORT("another_host", "wake") void host_wake(void);
#ifdef SECOND_MODULE
HOST_IMPORT(SECOND_MODULE, "wake") void second_wake(void);
#endif

int main(void) {
  host_wake();
#ifdef SECOND_MODULE
  second_wake();
#endif
  puts("ok module name");
  return 0;
}
