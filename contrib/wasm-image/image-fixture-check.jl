# This file is a part of Julia. License is MIT: https://julialang.org/license

# Check of the WASI image fixture (image-fixture.jl) in a compiler-free command.
const F = Main.ImageFixture
const C = Base.Compiler
# Reports a failed check without Base.string, which these images do not define.
function check(ok::Bool, what::String)
    ok && return
    Core.println(Core.stderr, "check failed: ", what)
    throw(ErrorException("image check failed"))
end
check(ccall(:jl_get_LLVM_VERSION, UInt32, ()) == 0,
      "ccall(:jl_get_LLVM_VERSION, UInt32, ()) == 0")
world() = ccall(:jl_get_world_counter, UInt, ())
specialization(@nospecialize(tt)) = ccall(:jl_get_specialization1, Any, (Any, Csize_t), tt, world())::Core.MethodInstance

interpreted_probe() = 1
interpreted_probe()
const INTERPRETER = getfield(specialization(Tuple{typeof(interpreted_probe)}).cache, :invoke, :monotonic)
# Entries of `mi` with compiled code; `inferred` counts only those with an inferred return type.
function compiled_entries(mi::Core.MethodInstance, inferred::Bool)
    n = 0
    ci = isdefined(mi, :cache) ? mi.cache : nothing
    while ci !== nothing
        p = getfield(ci, :invoke, :monotonic)
        if p != C_NULL && p != INTERPRETER && (!inferred || ci.rettype !== Any)
            n += 1
        end
        ci = isdefined(ci, :next) ? ci.next : nothing
    end
    return n
end
method_of(@nospecialize(tt)) = C._methods_by_ftype(tt, -1, world())[1].method
boxed_entries(@nospecialize(tt)) = compiled_entries(method_of(tt).unspecialized, false)

check(compiled_entries(specialization(Tuple{typeof(F.swap), UInt32}), true) > 0,
      "named llvm.bswap has an inferred compiled entry")
check(F.swap(0x12345678) == 0x78563412, "first call of llvm.bswap after reload")

a = F.bump(F.box)
b = F.bump(F.box)
check(a == 41 && b == 42, "a == 41 && b == 42")
check(compiled_entries(specialization(Tuple{typeof(F.bump), F.Cell{Int}}), true) > 0,
      "bump(::Cell{Int}) has an inferred compiled entry")
Core.println("image fixture: bump(box) returned 41 and 42 from inferred compiled code")

Core.eval(F, :(hook(x::Int) = 2x))
check(F.callhook(21) == 42, "F.callhook(21) == 42")
check(boxed_entries(Tuple{typeof(F.callhook), Int}) > 0, "callhook has a boxed entry")
Core.println("image fixture: callhook(21) after defining hook(::Int) after reload: 42")

check(F.catcher(1) == 2, "F.catcher(1) == 2")
check(boxed_entries(Tuple{typeof(F.catcher), Int}) > 0, "catcher has a boxed entry")
Core.println("image fixture: catcher(1) caught its exception: 2")

function literal_text()
    s = F.literal()::String
    t = F.literal_template
    Core.sizeof(s) == Core.sizeof(t) || return false
    p = ccall(:jl_string_ptr, Ptr{UInt8}, (Any,), s)
    q = ccall(:jl_string_ptr, Ptr{UInt8}, (Any,), t)
    for i in 1:Core.sizeof(s)
        Core.Intrinsics.pointerref(p, i, 1) == Core.Intrinsics.pointerref(q, i, 1) - 0x01 || return false
    end
    return true
end
ccall(:jl_gc_collect, Cvoid, (Cint,), 1)
check(literal_text(), "literal_text()")
check(F.literal() === F.literal(), "F.literal() === F.literal()")
check(boxed_entries(Tuple{typeof(F.literal)}) > 0, "literal has a boxed entry")
let m = method_of(Tuple{typeof(F.literal)})
    if isdefined(m, :roots)
        for r in m.roots
            check(r !== F.literal(), "r !== F.literal()")
        end
    end
    src = ccall(:jl_uncompress_ir, Any, (Any, Ptr{Cvoid}, Any), m, C_NULL, m.source)::Core.CodeInfo
    check(src.code[1] isa Core.ReturnNode && src.code[1].val !== F.literal(),
          "src.code[1] isa Core.ReturnNode && src.code[1].val !== F.literal()")
end
Core.println("image fixture: literal() after a full GC: a string only compiled code holds")

p = F.mkp(7)
check(p.p === F.literal() && F.getw(p) == 7, "p.p === F.literal() && F.getw(p) == 7")
check(F.getw(F.pinst) == (Int128(0x0123456789abcdef) << 64) | Int128(0xfedcba9876543210),
      "F.getw(F.pinst) == (Int128(0x0123456789abcdef) << 64) | Int128(0xfedcba9876543210)")
check(boxed_entries(Tuple{typeof(F.mkp), Int}) > 0 && boxed_entries(Tuple{typeof(F.getw), F.P}) > 0,
      "mkp and getw have boxed entries")
check(F.pinst.p isa F.Cell{Int} && F.pinst.p.x == 99,
      "F.pinst.p isa F.Cell{Int} && F.pinst.p.x == 99")
let align = Base.datatype_alignment(Int128), offset = fieldoffset(F.P, 2)
    check(offset % align == 0 && Core.sizeof(F.P) == offset + Core.sizeof(Int128),
          "offset % align == 0 && Core.sizeof(F.P) == offset + Core.sizeof(Int128)")
    Core.println("image fixture: P holds a pointer and an Int128 (alignment ", align, ", offset ", offset,
                 ") after a full GC; getw and mkp compiled")
end
let q = Core.Intrinsics.bitcast(F.BytePtr, ccall(:jl_string_ptr, Ptr{UInt8}, (Any,), F.literal_template))
    check(compiled_entries(specialization(Tuple{typeof(F.prefetch), F.BytePtr}), true) > 0 &&
          compiled_entries(specialization(Tuple{typeof(F.prefetch_at), F.BytePtr, Int32}), true) > 0,
          "prefetch and prefetch_at have inferred compiled entries")
    check(F.prefetch(q) === nothing, "F.prefetch(q) === nothing")
    msg = try
        F.prefetch_at(q, Int32(3))
        "returned"
    catch e
        e isa ErrorException ? e.msg : "not an ErrorException"
    end
    check(msg === "llvmcall: argument 3 of llvm.prefetch must be a constant",
          "prefetch_at(q, 3) throws: llvmcall: argument 3 of llvm.prefetch must be a constant")
    check(F.prefetch(q) === nothing, "F.prefetch(q) === nothing after the error")
    Core.println("image fixture: prefetch with literal operands ran; a run-time locality threw: ", msg)
end
Core.println("image fixture: ok")
