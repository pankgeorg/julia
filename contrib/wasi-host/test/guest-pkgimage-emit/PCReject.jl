# This file is a part of Julia. License is MIT: https://julialang.org/license

module PCReject
literal(x::Int) = x + unsafe_load(Ptr{Int}(UInt(0x12345678)))
foreign(x::Int) = x + Int(ccall(:jl_gc_enable, Cint, (Cint,), 1))
@noinline dep(x::Int, y::Int) = x + y
caller(x::Int) = dep(x, 3) + 1
precompile(literal, (Int,))
precompile(foreign, (Int,))
precompile(caller, (Int,))
end
