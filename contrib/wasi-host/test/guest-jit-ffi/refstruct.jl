# This file is a part of Julia. License is MIT: https://julialang.org/license

# Run with a full installation, both with and without runtime code generation.
struct Single
    cell::Base.RefValue{Int}
end
struct Mixed
    offset::Int
    cell::Base.RefValue{Int}
end
struct Choice
    cell::Union{Nothing,Base.RefValue{Int}}
end
struct AbstractField
    items::AbstractVector{Int}
end

@noinline collected(x) = (GC.gc(); x)
function capture(counter)
    return x -> begin
        counter[] += 1
        collected(x)
    end
end

const wasm = Sys.KERNEL === :WASI
for (T, x) in ((Single, Single(Ref(42))),
               (Mixed, Mixed(5, Ref(37))),
               (Choice, Choice(Ref(42))),
               (AbstractField, AbstractField([42])),
               (Tuple{Single,Mixed}, (Single(Ref(42)), Mixed(5, Ref(37)))),
               (Ref{Mixed}, Mixed(5, Ref(37))),
               (Any, Mixed(5, Ref(37))),
               (Union{Nothing,Mixed}, Mixed(5, Ref(37))))
    !wasm && T isa Union && continue
    for R in (T !== Any && (wasm || T === Ref{Mixed}) ? (Any, T) : (Any,))
        @eval function plain(::Type{$T}, ::Type{$R}, x)
            ptr = @cfunction(collected, $R, ($T,))
            ccall(ptr, $R, ($T,), x)
        end
        @assert Base.invokelatest(plain, T, R, x) === x
        if wasm
            @eval function captured(::Type{$T}, ::Type{$R}, x, f)
                cf = @cfunction($(Expr(:$, :f)), $R, ($T,))
                GC.@preserve cf begin
                    ptr = Base.unsafe_convert(Ptr{Cvoid}, cf)
                    ccall(ptr, $R, ($T,), x)
                end
            end
            count = Ref(0)
            @assert Base.invokelatest(captured, T, R, x, capture(count)) === x
            @assert count[] == 1
        end
    end
end

struct Add
    offset::Int
end
(f::Add)(x) = f.offset + x.offset + x.cell[]
struct Apply end
(::Apply)(f, x) = f(x)
const apply_object = Apply()
@generated function make_pointer(::Type{T}) where T
    :(@cfunction(apply_object, Int, (Ref{Add}, $T)))
end
function call_pointer(p, f, x)
    GC.@preserve f ccall(p, Int, (Ptr{Cvoid}, Mixed), Base.unsafe_convert(Ref{Add}, f), x)
end
@assert call_pointer(make_pointer(Mixed), Ref(Add(3)), Mixed(2, Ref(37))) == 42

struct Tagged{T}
    value::Single
end
addcell(x, b) = x + b.cell[]
function param_ref(x::T, b) where T
    ptr = @cfunction(addcell, Int, (Ref{T}, Single))
    ccall(ptr, Int, (Ref{T}, Single), x, b)
end
@assert param_ref(5, Single(Ref(37))) == 42

module Interpreted
    Base.Experimental.@compiler_options compile=min
    using ..Main: Mixed, collected
    make() = @cfunction(collected, Mixed, (Mixed,))
    invoke_ptr(p, x) = ccall(p, Mixed, (Mixed,), x)
end

if wasm
    function param_value(x::Tagged{T}) where T
        ptr = @cfunction(collected, Tagged{T}, (Tagged{T},))
        ccall(ptr, Tagged{T}, (Tagged{T},), x)
    end
    tagged = Tagged{Int}(Single(Ref(42)))
    @assert param_value(tagged) === tagged
    make() = @cfunction(collected, Mixed, (Mixed,))
    invoke_ptr(p, x) = ccall(p, Mixed, (Mixed,), x)
    value = Mixed(5, Ref(37))
    @assert invoke_ptr(Interpreted.make(), value) === value
    @assert Interpreted.invoke_ptr(make(), value) === value

    shift(k) = x -> Mixed(x.offset + k, x.cell)
    function live_callbacks(x)
        callbacks = Base.CFunction[]
        for k in 1:17
            f = shift(k)
            push!(callbacks, @cfunction($f, Mixed, (Mixed,)))
        end
        GC.gc()
        GC.@preserve callbacks begin
            for k in eachindex(callbacks)
                p = Base.unsafe_convert(Ptr{Cvoid}, callbacks[k])
                @assert invoke_ptr(p, x) === Mixed(x.offset + k, x.cell)
            end
            @cfunction(identity, Mixed, (Mixed,))
        end
    end
    saved = live_callbacks(value)
    GC.gc()
    @assert saved == @cfunction(identity, Mixed, (Mixed,))
    @assert invoke_ptr(saved, value) === value

    permanent = Ptr{Cvoid}[]
    for k in 1:17
        f = shift(k)
        push!(permanent, @eval @cfunction($f, Mixed, (Mixed,)))
    end
    GC.gc()
    for k in eachindex(permanent)
        @assert invoke_ptr(permanent[k], value) === Mixed(value.offset + k, value.cell)
    end

    compare(x, y) = Cint(0)
    function from_c()
        p = @cfunction(compare, Cint, (Mixed, Mixed))
        data = Cint[1, 2]
        ccall(:qsort, Cvoid, (Ptr{Cint}, Csize_t, Csize_t, Ptr{Cvoid}), data, 2, sizeof(Cint), p)
    end
    rejection = try
        from_c()
        nothing
    catch e
        e
    end
    @assert rejection isa ErrorException && occursin("C cannot call", rejection.msg)

    function wrong_target(p, x)
        ccall(p, Int, (Mixed,), x)
    end
    function wrong_signature(p, x)
        ccall(p, Single, (Single,), x)
    end
    for (fn, ptr, x) in ((wrong_target, cglobal(:strlen), Mixed(1, Ref(2))),
                         (wrong_signature, @cfunction(collected, Mixed, (Mixed,)), Single(Ref(3))))
        err = try
            fn(ptr, x)
            nothing
        catch e
            e
        end
        @assert err isa ErrorException && occursin("Julia callback", err.msg)
    end
end
println("reference callbacks passed")
