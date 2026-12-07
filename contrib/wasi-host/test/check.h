/* This file is a part of Julia. License is MIT: https://julialang.org/license */

/* Assertions for the host's C tests: a failed check prints where and why
 * and exits with status 1. */

#ifndef CHECK_H
#define CHECK_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <uv.h>

#define CHECK(c)                                                          \
  do {                                                                    \
    if (!(c)) {                                                           \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);        \
      exit(1);                                                            \
    }                                                                     \
  } while (0)

#define CHECK_EQ(a, b)                                                    \
  do {                                                                    \
    long long a_ = (long long) (a), b_ = (long long) (b);                 \
    if (a_ != b_) {                                                       \
      fprintf(stderr, "FAIL %s:%d: %s == %s (%lld != %lld%s%s)\n",        \
              __FILE__, __LINE__, #a, #b, a_, b_,                         \
              a_ < 0 && a_ > -5000 ? ", " : "",                           \
              a_ < 0 && a_ > -5000 ? uv_err_name((int) a_) : "");         \
      exit(1);                                                            \
    }                                                                     \
  } while (0)

#define OK(name) printf("ok %s\n", name)

/* Line-buffered output; the module's working directory is the host's
 * (PWD). */
static void test_init(void) {
  const char* pwd;

  setvbuf(stdout, NULL, _IOLBF, 0);
  pwd = getenv("PWD");
  if (pwd != NULL)
    CHECK(chdir(pwd) == 0);
}

#endif
