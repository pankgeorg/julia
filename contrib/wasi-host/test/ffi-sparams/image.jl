# This file is a part of Julia. License is MIT: https://julialang.org/license

module CallbackTypes
const Base = Main.Base

mutable struct Box{T}
    value::T
    Box(x::T) where T = new{T}(x)
end

struct HoldsBox
    box::Box{Int32}
    HoldsBox(x::Box{Int32}) = new(x)
end

primitive type Word{N} 32 end

struct Tag{T}
    Tag{T}() where T = new{T}()
end

word(::Type{Word{N}}, x::UInt32) where N = Core.Intrinsics.bitcast(Word{N}, x)
bits(x::Word) = Core.Intrinsics.bitcast(UInt32, x)

read_ref(x::Int32) = UInt32(x)
read_ref(x::Int64) = UInt32(x + 1)
read_ref(x::Box) = UInt32(x.value + 2)
read_ref(x::HoldsBox) = UInt32(x.box.value + 3)

read_word(x::Word{1}) = bits(x) + UInt32(10)
read_word(x::Word{2}) = bits(x) + UInt32(20)

return_word() = word(Word{3}, UInt32(42))
return_or_throw(x::UInt32) = x == 0 ? throw(:callback_noreturn) : word(Word{3}, x)

make_ref(::Tag{T}) where T = Base.@cfunction(read_ref, UInt32, (Ref{T},))
make_boxed_ref(::Tag{T}) where {T<:Box} = Base.@cfunction(read_ref, UInt32, (Ref{T},))
make_arg(::Tag{Word{N}}) where N = Base.@cfunction(read_word, UInt32, (Word{N},))
make_ret(::T, ::Tag{Word{N}}) where {T,N} = Base.@cfunction(return_word, Word{N}, ())
make_bare_ret(::Tag{T}) where T = Base.@cfunction(return_or_throw, Ref{T}, (UInt32,))

call_ref32(f, x::Int32) = ccall(f, UInt32, (Ptr{Int32},), Base.RefValue(x))
call_ref64(f, x::Int64) = ccall(f, UInt32, (Ptr{Int64},), Base.RefValue(x))
call_ref_any(f, x) = ccall(f, UInt32, (Ptr{Any},), Base.RefValue{Any}(x))
call_ref_box(f, x::Box{Int32}) = ccall(f, UInt32, (Ptr{Box{Int32}},), Base.RefValue(x))
call_ref_holds_box(f, x::HoldsBox) = ccall(f, UInt32, (Ptr{HoldsBox},), Base.RefValue(x))
call_arg1(f, x::Word{1}) = ccall(f, UInt32, (Word{1},), x)
call_arg2(f, x::Word{2}) = ccall(f, UInt32, (Word{2},), x)
call_ret(f) = ccall(f, Word{3}, ())
call_bare_ret(f, x::UInt32) = ccall(f, Word{3}, (UInt32,), x)
call_noreturn(f) = ccall(f, Cvoid, (UInt32,), UInt32(0))

make_transform(offset::UInt32) = x -> x + offset
apply_transform(codepoint::UInt32, f) = f(codepoint)::UInt32
function decompose(f::F, out) where F
    src = ccall(:jl_string_ptr, Ptr{UInt8}, (Any,), "A")
    cb = Base.@cfunction(apply_transform, UInt32, (UInt32, Ref{F}))
    return ccall(:utf8proc_decompose_custom, Int,
                 (Ptr{UInt8}, Int, Ptr{UInt32}, Int, Base.Cint, Ptr{Cvoid}, Ptr{F}),
                 src, 1, out, 1, Base.Cint(0), cb, Base.RefValue(f))
end

make_work(result, x) = () -> (result[] = x; nothing)
apply_work(f) = (f(); nothing)
function run_work(f::F) where F
    cb = Base.@cfunction(apply_work, Cvoid, (Ref{F},))
    ccall(cb, Cvoid, (Ptr{Cvoid},), Base.RefValue{Any}(f))
end

Core.eval(CallbackTypes, :(string_n(n::Integer) = $(Expr(:foreigncall, QuoteNode(:jl_alloc_string),
    Ref{String}, Core.svec(UInt), 0, QuoteNode((:ccall, 0x04ee, false)), :(Base.convert(UInt, n))))))

function call_variadic()
    s = ccall(:jl_string_ptr, Ptr{UInt8}, (Any,), "variadic positive: %d\n")
    return ccall((:printf, "libc"), Base.Cint, (Ptr{UInt8}, Base.Cint...), s, Base.Cint(42))
end

const templates = ((make_ref, Tuple{Tag{Int32}}), (make_boxed_ref, Tuple{Tag{Box{Int32}}}),
                   (make_arg, Tuple{Tag{Word{1}}}), (make_ret, Tuple{UInt8,Tag{Word{3}}}),
                   (make_bare_ret, Tuple{Tag{Union{}}}), (string_n, Tuple{UInt}),
                   (decompose, Tuple{typeof(make_transform(UInt32(1))),Base.RefValue{UInt32}}),
                   (run_work, Tuple{typeof(make_work(Base.RefValue(UInt32(0)), UInt32(42)))}))
const specializations = (
    Tuple{typeof(make_ref),Tag{Int64}}, Tuple{typeof(make_arg),Tag{Word{2}}},
    Tuple{typeof(make_ret),Int32,Tag{Word{3}}},
    Tuple{typeof(call_ref32),Ptr{Cvoid},Int32}, Tuple{typeof(call_ref64),Ptr{Cvoid},Int64},
    Tuple{typeof(call_ref_any),Ptr{Cvoid},Int32}, Tuple{typeof(call_ref_box),Ptr{Cvoid},Box{Int32}},
    Tuple{typeof(call_ref_holds_box),Ptr{Cvoid},HoldsBox},
    Tuple{typeof(call_arg1),Ptr{Cvoid},Word{1}}, Tuple{typeof(call_arg2),Ptr{Cvoid},Word{2}},
    Tuple{typeof(call_ret),Ptr{Cvoid}}, Tuple{typeof(call_bare_ret),Ptr{Cvoid},UInt32},
    Tuple{typeof(call_noreturn),Ptr{Cvoid}}, Tuple{typeof(call_variadic)})
end
