// This file is a part of Julia. License is MIT: https://julialang.org/license

#include <stddef.h>
#include <stdint.h>
int uv__wasi_io_sync(uint32_t op, const void *req, size_t req_len,
                     void *res, size_t res_cap, uint64_t *value);
