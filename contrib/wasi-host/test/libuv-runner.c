/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* Runs one test of libuv's own suite in this process:
 *   libuv-runner <test name>
 * libuv's runner starts every test as a child process of itself, which a
 * WASI module cannot do; the calling script starts one module per test
 * instead. Tests whose file was not built are declared weak and reported
 * with exit status 3. Status: 0 pass, 7 skip, 3 not built, other failure. */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "runner.h"

#undef TEST_DECLARE
#define TEST_DECLARE(name) int run_test_##name(void) __attribute__((weak));
#undef HELPER_DECLARE
#define HELPER_DECLARE(name) int run_helper_##name(void) __attribute__((weak));
#undef BENCHMARK_DECLARE
#define BENCHMARK_DECLARE(name) int run_benchmark_##name(void) __attribute__((weak));

#include "test-list.h"

__attribute__((weak)) int pipe(int fds[2]) {
  (void) fds;
  errno = ENOSYS;
  return -1;
}

char executable_path[4096];

char* fmt(char (*buf)[32], double d) {
  snprintf(*buf, sizeof(*buf), "%.2f", d);
  return *buf;
}

void notify_parent_process(void) {
}

int main(int argc, char** argv) {
  task_entry_t* t;
  const char* pwd;

  if (argc < 2) {
    for (t = TASKS; t->task_name != NULL; t++)
      if (!t->is_helper)
        printf("%s %d\n", t->task_name, t->timeout);
    return 0;
  }
  pwd = getenv("PWD");
  if (pwd != NULL && chdir(pwd) != 0)
    return 2;
  snprintf(executable_path, sizeof(executable_path), "%s", argv[0]);
  setvbuf(stdout, NULL, _IONBF, 0);
  setvbuf(stderr, NULL, _IONBF, 0);
  for (t = TASKS; t->task_name != NULL; t++) {
    if (t->is_helper || strcmp(t->task_name, argv[1]) != 0)
      continue;
    if (t->main == NULL)
      return 3;
    return t->main();
  }
  fprintf(stderr, "no test %s\n", argv[1]);
  return 2;
}
