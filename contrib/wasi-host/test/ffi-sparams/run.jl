# This file is a part of Julia. License is MIT: https://julialang.org/license

using .CallbackTypes: Box, HoldsBox, Tag, Word, word, bits, make_ref, make_boxed_ref, make_arg, make_ret,
    call_ref32, call_ref64, call_ref_any, call_ref_box, call_ref_holds_box, call_arg1, call_arg2,
    call_ret, call_variadic, string_n, make_bare_ret, call_bare_ret, call_noreturn
using .CallbackTypes: make_transform, decompose, make_work, run_work

@assert ccall(:jl_get_LLVM_VERSION, UInt32, ()) == 0
let world = ccall(:jl_get_world_counter, UInt, ())
    function check_image_entry(mi)
        ci = ccall(:jl_method_compiled, Any, (Any, UInt), mi, world)
        @assert ccall(:jl_object_in_image, UInt8, (Any,), ci) == 1
    end
    for (f, tt) in CallbackTypes.templates
        sig = Tuple{typeof(f), tt.parameters...}
        mi = ccall(:jl_get_specialization1, Any, (Any, UInt), sig, world)
        check_image_entry(ccall(:jl_get_unspecialized, Any, (Any,), mi.def))
    end
    for sig in CallbackTypes.specializations
        check_image_entry(ccall(:jl_get_specialization1, Any, (Any, UInt), sig, world))
    end
end
let ref32 = make_ref(Tag{Int32}()), ref64 = make_ref(Tag{Int64}()), refany = make_ref(Tag{Any}()),
    refbox = make_boxed_ref(Tag{Box{Int32}}()), holds = make_ref(Tag{HoldsBox}()),
    arg1 = make_arg(Tag{Word{1}}()), arg2 = make_arg(Tag{Word{2}}()),
    ret1 = make_ret(UInt8(0), Tag{Word{3}}()), ret2 = make_ret(Int32(0), Tag{Word{3}}())
    @assert ref32 != refany
    @assert refbox == make_boxed_ref(Tag{Box{Int64}}())
    @assert arg1 != arg2
    @assert ret1 != ret2
    for pass in 1:2
        @assert call_ref32(ref32, Int32(42)) == UInt32(42)
        @assert call_ref64(ref64, Int64(42)) == UInt32(43)
        @assert call_ref_any(refany, Int32(42)) == UInt32(42)
        @assert call_ref_box(refbox, Box(Int32(42))) == UInt32(44)
        @assert call_ref_holds_box(holds, HoldsBox(Box(Int32(42)))) == UInt32(45)
        @assert call_arg1(arg1, word(Word{1}, UInt32(42))) == UInt32(52)
        @assert call_arg2(arg2, word(Word{2}, UInt32(42))) == UInt32(62)
        @assert bits(call_ret(ret1)) == bits(call_ret(ret2)) == UInt32(42)
        ccall(:jl_gc_collect, Cvoid, (Base.Cint,), 1)
    end
end
let world = ccall(:jl_get_world_counter, UInt, ()), f = make_bare_ret
    sig = Tuple{typeof(f),Tag{Union{}}}
    mi = ccall(:jl_get_specialization1, Any, (Any, UInt), sig, world)
    pinned = Core.svec(Core.svec(TypeVar(:T, Word{3}, Word{3}), true))
    pinned_mi = ccall(:jl_specializations_get_linfo, Any, (Any, Any, Any),
                      mi.def, Tuple{typeof(f),Tag{Word{3}}}, pinned)
    @assert pinned_mi.sparam_vals === pinned
    ptr = ccall(:jl_invoke, Any, (Any, Ptr{Any}, UInt32, Any),
                f, Base.RefValue{Any}(Tag{Word{3}}()), UInt32(1), pinned_mi)
    ci = ccall(:jl_method_compiled, Any, (Any, UInt), pinned_mi, world)
    @assert ccall(:jl_invoke_api, Int32, (Any,), ci) == 3
    @assert bits(call_bare_ret(ptr, UInt32(42))) == UInt32(42)
end
let ptr = make_bare_ret(Tag{Union{}}())
    @assert try
        call_noreturn(ptr)
        false
    catch err
        err === :callback_noreturn
    end
end
let out = Base.RefValue(UInt32(0))
    @assert decompose(make_transform(UInt32(1)), out) == 1
    @assert out[] == UInt32(66)
    run_work(make_work(out, UInt32(42)))
    @assert out[] == UInt32(42)
end
@assert Core.sizeof(string_n(UInt(3))) == 3
@assert call_variadic() > 0
Core.println("compiled callback types: ok")
