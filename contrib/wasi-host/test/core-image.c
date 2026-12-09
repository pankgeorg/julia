// This file is a part of Julia. License is MIT: https://julialang.org/license

#include "julia.h"
#include "processor.h"

const jl_image_pointers_t jl_image_pointers;
jl_image_unpack_func_t jl_image_unpack;
const uint32_t jl_system_image_checksum;
const char jl_system_image_data[1];
const size_t jl_system_image_size;
