# This file is a part of Julia. License is MIT: https://julialang.org/license

module CallbackTypes
const Base = Main.Base
const templates = ()
if Main.fixture_mode === :runtime
    Core.eval(CallbackTypes, :(bad(n::UInt) = $(Expr(:foreigncall, QuoteNode(:jl_alloc_string),
                                                    Any, Core.svec(UInt), 1, QuoteNode(:ccall), :n))))
    const specializations = (Tuple{typeof(bad),UInt},)
elseif Main.fixture_mode === :libc
    bad(p::Ptr{UInt8}) = ccall((:strlen, "libc"), UInt, (Ptr{UInt8}, Base.Cint...), p, Base.Cint(0))
    const specializations = (Tuple{typeof(bad),Ptr{UInt8}},)
else
    bad(p::Ptr{UInt8}) = ccall((:strlen, "libfixture"), UInt, (Ptr{UInt8}, Base.Cint...), p, Base.Cint(0))
    const specializations = (Tuple{typeof(bad),Ptr{UInt8}},)
end
end
