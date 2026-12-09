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
function compiled_entries(@nospecialize(tt), inferred::Bool)
    n = 0
    ci = specialization(tt).cache
    while ci !== nothing
        p = getfield(ci, :invoke, :monotonic)
        if p != C_NULL && p != INTERPRETER && (!inferred || ci.rettype !== Any)
            n += 1
        end
        ci = isdefined(ci, :next) ? ci.next : nothing
    end
    return n
end

a = F.bump(F.box)
b = F.bump(F.box)
check(a == 41 && b == 42, "a == 41 && b == 42")
check(compiled_entries(Tuple{typeof(F.bump), F.Cell{Int}}, true) > 0,
      "compiled_entries(Tuple{typeof(F.bump), F.Cell{Int}}, true) > 0")
Core.println("image fixture: bump(box) returned 41 and 42 from inferred compiled code")

Core.eval(F, :(hook(x::Int) = 2x))
check(F.callhook(21) == 42, "F.callhook(21) == 42")
check(compiled_entries(Tuple{typeof(F.callhook), Int}, false) > 0,
      "compiled_entries(Tuple{typeof(F.callhook), Int}, false) > 0")
Core.println("image fixture: callhook(21) after defining hook(::Int) after reload: 42")

check(F.catcher(1) == 2, "F.catcher(1) == 2")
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
let m = C._methods_by_ftype(Tuple{typeof(F.literal)}, -1, world())[1].method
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
check(F.pinst.p isa F.Cell{Int} && F.pinst.p.x == 99,
      "F.pinst.p isa F.Cell{Int} && F.pinst.p.x == 99")
let align = Base.datatype_alignment(Int128), offset = fieldoffset(F.P, 2)
    check(offset % align == 0 && Core.sizeof(F.P) == offset + Core.sizeof(Int128),
          "offset % align == 0 && Core.sizeof(F.P) == offset + Core.sizeof(Int128)")
    Core.println("image fixture: P holds a pointer and an Int128 (alignment ", align, ", offset ", offset,
                 ") after a full GC; getw and mkp compiled")
end
Core.println("image fixture: ok")
