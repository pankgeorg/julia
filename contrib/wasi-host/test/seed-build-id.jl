# This file is a part of Julia. License is MIT: https://julialang.org/license

module SeedBuildID end
_, lo = ccall(:jl_module_build_id, NTuple{2,UInt64}, (Any,), SeedBuildID)
Core.println(lo)
