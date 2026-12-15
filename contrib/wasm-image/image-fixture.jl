# This file is a part of Julia. License is MIT: https://julialang.org/license

# Producer program of the WASI image fixture (cli/wasm-image.mk), run in the seed producer:
#     image-fixture.jl COLLECTOR BASE
# Its image compiles a few methods of ImageFixture with the functions of collector.jl:
#   bump(::Cell{Int})   inferred: a specialized method over a mutable reference
#   callhook(::Int)     boxed: a dynamic call of `hook`, whose Int method is defined after reload
#   catcher(::Int)      boxed: throws and catches an exception
#   literal()           boxed, from a copy of its source that returns a string no other object
#                       holds or equals, so only compiled code keeps that string alive
#   mkp(::Int), getw    boxed: build and read a struct with a pointer field and an Int128 field
#   prefetch(::LLVMPtr)             inferred: llvm.prefetch with literal immediate operands
#   prefetch_at(::LLVMPtr, ::Int32) inferred: llvm.prefetch with a run-time locality operand,
#                                   which must be an immediate: the call throws
# Image check: image-fixture-check.jl.

Core.include(Main, Core.ARGS[2])
Core.include(WasmImageCollect, Core.ARGS[3])

module ImageFixture
mutable struct Cell{T}
    x::T
end
function bump(c::Cell{Int})
    c.x += 1
    return c.x
end
const box = Cell{Int}(40)

hook(x) = x
callhook(x::Int) = hook(x)

function catcher(x::Int)
    try
        throw(ErrorException("thrown in compiled code"))
    catch
        return x + 1
    end
    return x
end

literal() = :compiled_literal_placeholder

struct P
    p::Any
    w::Int128
end
mkp(x::Int) = P(literal(), Int128(x))
getw(p::P) = p.w
const pinst = P(Cell{Int}(99), (Int128(0x0123456789abcdef) << 64) | Int128(0xfedcba9876543210))

swap(x::UInt32) = ccall("llvm.bswap", llvmcall, UInt32, (UInt32,), x)

const BytePtr = Core.LLVMPtr{Int8, 0}
prefetch(p::BytePtr) = ccall("llvm.prefetch", llvmcall, Cvoid, (BytePtr, Int32, Int32, Int32), p, 0, 3, 1)
prefetch_at(p::BytePtr, locality::Int32) =
    ccall("llvm.prefetch", llvmcall, Cvoid, (BytePtr, Int32, Int32, Int32), p, 0, locality, 1)

# literal()'s compiled body returns this template with every byte shifted down by one.
const literal_template = "b!mjufsbm!sfbdibcmf!pomz!gspn!dpnqjmfe!dpef"
end

function shifted_copy(template::String)
    n = Core.sizeof(template)
    s = ccall(:jl_alloc_string, Any, (Csize_t,), n)::String
    from = ccall(:jl_string_ptr, Ptr{UInt8}, (Any,), template)
    to = ccall(:jl_string_ptr, Ptr{UInt8}, (Any,), s)
    for i in 1:n
        Core.Intrinsics.pointerset(to, Core.Intrinsics.pointerref(from, i, 1) - 0x01, i, 1)
    end
    return s
end

function fixture_method(f)
    ms = Base.Compiler._methods_by_ftype(Tuple{typeof(f), Vararg{Any}}, -1, ccall(:jl_get_world_counter, UInt, ()))
    length(ms) == 1 || WasmImageCollect.fail("expected one method of ", f)
    return (ms[1]::Core.MethodMatch).method
end

function collect_fixture(worlds)
    F = ImageFixture
    codeinfos = Any[]; cis = Any[]
    for f in (F.callhook, F.catcher, F.literal, F.mkp, F.getw)
        (ci, src) = WasmImageCollect.boxed_entry(fixture_method(f))::Tuple
        if f === F.literal
            src = ccall(:jl_copy_code_info, Any, (Any,), src)::Core.CodeInfo
            length(src.code) == 1 || WasmImageCollect.fail("expected a one-statement body")
            src.code = Any[Core.ReturnNode(shifted_copy(F.literal_template))]
        end
        push!(codeinfos, ci); push!(codeinfos, src); push!(cis, ci)
    end
    worlds = WasmImageCollect.collection_worlds(worlds)
    mis = Any[ccall(:jl_get_specialization1, Any, (Any, Csize_t), tt, worlds[end])
               for tt in (Tuple{typeof(F.bump), F.Cell{Int}}, Tuple{typeof(F.prefetch), F.BytePtr},
                          Tuple{typeof(F.prefetch_at), F.BytePtr, Int32})]
    m = fixture_method(F.swap)
    code = ccall(:jl_uncompress_ir, Any, (Any, Ptr{Cvoid}, Any), m, C_NULL, m.source)::Core.CodeInfo
    if any(x -> WasmImageCollect.calls_llvmcall(code.code, x), code.code)
        push!(mis, Base.Compiler.specialize_method(m, m.sig, Core.svec()))
    end
    pairs, inferred = WasmImageCollect.infer(mis, worlds, 1)
    length(inferred) >= 3 || WasmImageCollect.fail("bump, prefetch and prefetch_at were not all inferred")
    append!(codeinfos, pairs)
    append!(cis, inferred)
    WasmImageCollect.restore()
    Core.println("image fixture: ", div(length(codeinfos), 2), " entries to compile")
    return Core.svec(codeinfos, cis)
end

WasmImageCollect.install_collector(collect_fixture, false)
