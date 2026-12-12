# This file is a part of Julia. License is MIT: https://julialang.org/license

# Foreign calls and callbacks from methods defined after boot and compiled at run time.
# Every method here is defined when this file is loaded, after the image (image.jl) booted.
# The C oracles are jitffi.c; the image's img_* methods are the same calls in image code.

const Mi64 = Int64
jf_compile(@nospecialize(tt)) = ccall(:jitffi_compile, Int32, (Any,), tt)
jf_tier(@nospecialize(tt)) = ccall(:jitffi_tier, Int32, (Any,), tt)
jf_symbol() = ccall(:jitffi_symbol, Ptr{UInt8}, ())
jf_stat(i) = ccall(:jitffi_stat, Int64, (Int32,), i)
jf_failures() = unsafe_load(cglobal(:jf_failures, Int64))
jf_contains(s::String, part::String) = ccall(:jitffi_contains, Int32, (Ptr{UInt8}, Ptr{UInt8}), s, part) != 0
sig(@nospecialize(f), @nospecialize(args::Tuple)) = Core.apply_type(Tuple, typeof(f), map(typeof, args)...)
const STATUS_OK = Int32(0)
const STATUS_UNSUPPORTED = Int32(14)
errmsg(@nospecialize e) = e isa ErrorException ? e.msg : ""

# The fixture's struct and layout types, as C declares them in jitffi.h.
struct S1; d::Float64; end
struct S2; a::Int32; b::Int32; end
struct Big; a::Int64; b::Int64; c::Int64; d::Float64; end
struct L128; a::Int64; b::Int128; end
struct Pad; a::Int8; b::Int64; c::Int8; end
struct Mpz; alloc::Cint; size::Cint; d::Ptr{Cvoid}; end
struct V4; v::NTuple{4, VecElement{Float32}}; end

# ---- the cases ----
# Named calls: the fixture's library, libc, the runtime, the linked providers.
c_add(a::Int64, b::Int64) = ccall(:jf_add, Int64, (Int64, Int64), a, b)
c_add_lib(a::Int64, b::Int64) = ccall((:jf_add, "libjitffi"), Int64, (Int64, Int64), a, b)
c_fma(a::Float64, b::Float64, c::Float64) = ccall(:jf_fma, Float64, (Float64, Float64, Float64), a, b, c)
c_halve(x::Float32) = ccall(:jf_halve, Float32, (Float32,), x)
c_strlen(s::String) = ccall(:strlen, Csize_t, (Ptr{UInt8},), s)
c_hrtime(x::Int64) = (ccall(:jl_hrtime, UInt64, ()) > 0) + x
c_gmp(x::Int64) = begin
    z = Base.RefValue{Mpz}()
    ccall((:__gmpz_init_set_si, :libgmp), Cvoid, (Ptr{Mpz}, Clong), z, x % Clong)
    ccall((:__gmpz_mul_si, :libgmp), Cvoid, (Ptr{Mpz}, Ptr{Mpz}, Clong), z, z, Clong(3))
    r = ccall((:__gmpz_get_si, :libgmp), Clong, (Ptr{Mpz},), z)
    ccall((:__gmpz_clear, :libgmp), Cvoid, (Ptr{Mpz},), z)
    Int64(r)
end
c_mpfr(x::Int64) = Int64(ccall(:strlen, Csize_t, (Ptr{UInt8},), ccall((:mpfr_get_version, :libmpfr), Ptr{UInt8}, ()))) + x
c_pcre(x::Int64) = Int64(ccall((:pcre2_config_8, "libpcre2-8"), Cint, (UInt32, Ptr{Cvoid}), UInt32(11), C_NULL)) + x
c_zlib(x::Int64) = Int64(ccall(:strlen, Csize_t, (Ptr{UInt8},), ccall((:zlibVersion, :libz), Ptr{UInt8}, ()))) + x
# compiler-rt and libm reached from Julia operations, not ccall.
c_mul128(a::Int128, b::Int128) = a * b
c_div128(a::Int128, b::Int128) = Core.Intrinsics.sdiv_int(a, b)
c_f16(x::Float16) = Float32(x)
c_tof16(x::Float32) = Float16(x)
c_pow(x::Float64, y::Float64) = ccall("llvm.pow.f64", llvmcall, Float64, (Float64, Float64), x, y)
# Narrow integers.
c_neg8(x::Int8) = ccall(:jf_neg8, Int8, (Int8,), x)
c_flip8(x::UInt8) = ccall(:jf_flip8, UInt8, (UInt8,), x)
c_neg16(x::Int16) = ccall(:jf_neg16, Int16, (Int16,), x)
c_not(x::Bool) = ccall(:jf_not, Bool, (Bool,), x)
# Aggregates.
c_s1_get(x::Float64) = ccall(:jf_s1_get, Float64, (S1,), S1(x))
c_s1_make(x::Float64) = ccall(:jf_s1_make, S1, (Float64,), x).d
c_s2_sum(a::Int32, b::Int32) = ccall(:jf_s2_sum, Int64, (S2,), S2(a, b))
c_s2_swap(a::Int32, b::Int32) = (s = ccall(:jf_s2_swap, S2, (S2,), S2(a, b)); Int64(s.a) * 1000 + s.b)
c_big(a::Int64, k::Int64) = begin
    x = Big(a, a + 1, a + 2, 4.5)
    r = ccall(:jf_big_scale, Big, (Big, Int64), x, k)
    (x.a == a && x.d == 4.5) ? r.a + r.b + r.c + Core.Intrinsics.fptosi(Int64, r.d) : Int64(-1)
end
c_i128(a::Int128, b::Int128) = ccall(:jf_i128_mul, Int128, (Int128, Int128), a, b)
c_l128(a::Int64) = ccall(:jf_l128_check, Int64, (L128,), L128(a, (Int128(a) << 64) | Int128(7)))
c_l128_make(a::Int64) = (s = ccall(:jf_l128_make, L128, (Int64, Int64, UInt64), a, a + 1, UInt64(9)); s.a + Int64(s.b >> 64) + Int64(s.b % UInt64))
c_pad(a::Int8, b::Int64) = ccall(:jf_pad_sum, Int64, (Pad,), Pad(a, b, Int8(3)))
# Variadic calls.
c_vsum(a::Int64) = @ccall jf_vsum("jdi"::Ptr{UInt8}; a::Int64, 2.0::Float64, Cint(3)::Cint)::Int64
c_vsum128(a::Int64) = @ccall jf_vsum("qj"::Ptr{UInt8}; (Int128(a) << 64 | Int128(5))::Int128, a::Int64)::Int64
# Pointers and GC preservation.
c_ref(x::Int64) = (r = Base.RefValue{Int64}(0); ccall(:jf_store, Cvoid, (Ptr{Int64}, Int64), r, x); r[])
c_vec(n::Int64) = begin
    v = Int64[]
    for i in 1:n; push!(v, i); end
    GC.@preserve v ccall(:jf_sum, Int64, (Ptr{Int64}, Csize_t), pointer(v), length(v) % Csize_t)
end
c_vec_conv(n::Int64) = begin
    v = Int64[]
    for i in 1:n; push!(v, i); end
    ccall(:jf_sum, Int64, (Ptr{Int64}, Csize_t), v, length(v) % Csize_t)
end
# cglobal of data and of functions, and calls through pointers.
c_glob(x::Int64) = (p = cglobal(:jf_counter, Int64); unsafe_store!(p, x); unsafe_load(p) + ccall(:jf_bump, Int64, ()))
c_glob_lib(x::Int64) = unsafe_load(cglobal((:jf_counter, "libjitffi"), Int64)) + x
c_glob_fn(x::Int64) = ccall(cglobal(:jf_add), Int64, (Int64, Int64), x, Int64(2))
const ADD_PTR = Base.RefValue{Ptr{Cvoid}}(C_NULL)
c_ptr(x::Int64) = ccall(ADD_PTR[], Int64, (Int64, Int64), x, Int64(3))
c_glob_runtime(x::Int64) = x + (cglobal(:jl_typeinf_world, UInt) != C_NULL)
# llvmcall: an intrinsic by name, and a function body.
c_ctpop(x::Int64) = ccall("llvm.ctpop.i64", llvmcall, Int64, (Int64,), x)
c_llvm_body(x::Int64) = Core.Intrinsics.llvmcall("%3 = add i64 %0, %1\nret i64 %3", Int64, Tuple{Int64, Int64}, x, Int64(10))
c_llvm_module(x::Int64) = Core.Intrinsics.llvmcall(("define i64 @entry(i64 %a) alwaysinline {\n%b = mul i64 %a, 3\nret i64 %b\n}", "entry"), Int64, Tuple{Int64}, x)
# Callbacks: a static @cfunction and a closure.
cb_sq(x::Int64) = x * x
c_cfunc(x::Int64) = ccall(:jf_apply, Int64, (Ptr{Cvoid}, Int64), @cfunction(cb_sq, Int64, (Int64,)), x)
# Calls the image emitter took before the checks and still takes: a zero-argument
# scalar callee declared Cvoid, by name and through a pointer; a SIMD vector
# argument; a scalar result through a pointer declared Cvoid; and pointer calls of
# @cfunction wrappers of run-time code and of the image.
const ALT_PTR = Base.RefValue{Ptr{Cvoid}}(C_NULL)
const TICK_PTR = Base.RefValue{Ptr{Cvoid}}(C_NULL)
function set_ptrs()
    ADD_PTR[] = cglobal(:jf_add)
    ALT_PTR[] = cglobal(:jf_add_alt)
    TICK_PTR[] = cglobal(:jf_tick)
    return nothing
end
c_tick_drop(x::Int64) = (t = ccall(:jf_tick, Cint, ()); ccall(:jf_tick, Cvoid, ()); ccall(:jf_tick, Cint, ()) - t)
c_tick_drop_ptr(x::Int64) = (p = TICK_PTR[]; t = ccall(p, Cint, ()); ccall(p, Cvoid, ()); ccall(p, Cint, ()) - t)
c_v4sum(x::Float32) = ccall(:jf_v4sum, Float32, (V4,),
    V4((VecElement(x), VecElement(x + 1.0f0), VecElement(x + 2.0f0), VecElement(x + 3.0f0))))
c_ptr_dropped(x::Int64) = ccall(ADD_PTR[], Cvoid, (Int64, Int64), x, x)
c_rt_cfunc_ptr(x::Int64) = ccall(@cfunction(cb_sq, Int64, (Int64,)), Int64, (Int64,), x)
rt_cfunction_pointer() = @cfunction(cb_sq, Int64, (Int64,))
c_img_cfunc_ptr(x::Int64) = (IMG_F[] = cb_sq; ccall(img_cfunction_pointer(), Int64, (Int64,), x))
c_cfunc_dd(x::Float64) = ccall(:jf_apply_dd, Float64, (Ptr{Cvoid}, Float64, Float64), @cfunction(Core.Intrinsics.add_float, Float64, (Float64, Float64)), x, 1.5)
c_closure(x::Int64) = begin
    k = x + 1
    f = y::Int64 -> y * k
    cf = @cfunction($f, Int64, (Int64,))
    GC.@preserve cf ccall(:jf_apply, Int64, (Ptr{Cvoid}, Int64), Base.unsafe_convert(Ptr{Cvoid}, cf), x)
end
# Diagnostics.
c_missing(x::Int64) = ccall(:jf_no_such_symbol, Int64, (Int64,), x)
c_mismatch(x::Int32) = ccall(:jf_add, Int32, (Int32,), x)
c_data_call(x::Int64) = ccall(:jf_counter, Int64, (Int64,), x)
c_ptr_mismatch(x::Int64) = ccall(ADD_PTR[], Float64, (Float64,), Float64(x))

const CASES = Any[
    ("named: fixture library", c_add, (Int64(40), Int64(2)), Int64(42)),
    ("named: fixture library by name", c_add_lib, (Int64(40), Int64(2)), Int64(42)),
    ("named: f64", c_fma, (2.0, 3.0, 1.0), 7.0),
    ("named: f32", c_halve, (Float32(3),), Float32(1.5)),
    ("named: libc strlen(String)", c_strlen, ("hello",), Csize_t(5)),
    ("named: runtime export", c_hrtime, (Int64(1),), Int64(2)),
    ("named: GMP", c_gmp, (Int64(14),), Int64(42)),
    ("named: MPFR", c_mpfr, (Int64(0),), Int64(5)),
    ("named: PCRE2", c_pcre, (Int64(0),), nothing),
    ("named: zlib", c_zlib, (Int64(0),), nothing),
    ("compiler-rt: Int128 *", c_mul128, (Int128(1) << 70, Int128(3)), Int128(3) << 70),
    ("compiler-rt: Int128 div", c_div128, (Int128(3) << 70, Int128(3)), Int128(1) << 70),
    ("compiler-rt: Float16 -> Float32", c_f16, (Float16(1.5),), Float32(1.5)),
    ("compiler-rt: Float32 -> Float16", c_tof16, (Float32(2.5),), Float16(2.5)),
    ("libm: llvm.pow libcall", c_pow, (2.0, 10.0), 1024.0),
    ("narrow: Int8", c_neg8, (Int8(5),), Int8(-5)),
    ("narrow: UInt8", c_flip8, (UInt8(0x0f),), UInt8(0xf0)),
    ("narrow: Int16", c_neg16, (Int16(-300),), Int16(300)),
    ("narrow: Bool", c_not, (false,), true),
    ("aggregate: one-field argument", c_s1_get, (1.25,), 2.5),
    ("aggregate: one-field result", c_s1_make, (1.0,), 1.5),
    ("aggregate: two-field byval", c_s2_sum, (Int32(4), Int32(2)), Int64(4002)),
    ("aggregate: two-field sret", c_s2_swap, (Int32(4), Int32(2)), Int64(2004)),
    ("aggregate: sret+byval 32 bytes", c_big, (Int64(1), Int64(2)), Int64(21)),
    ("layout: Int128 args and result", c_i128, (Int128(1) << 70, Int128(5)), Int128(5) << 70),
    ("layout: 16-aligned Int128 field", c_l128, (Int64(1),), Int64(9)),
    ("layout: Int128 field in sret", c_l128_make, (Int64(1),), Int64(12)),
    ("layout: padded struct", c_pad, (Int8(1), Int64(2)), Int64(10203)),
    ("varargs: j d i", c_vsum, (Int64(1),), Int64(6)),
    ("varargs: Int128", c_vsum128, (Int64(1),), Int64(7)),
    ("gc: Ref", c_ref, (Int64(9),), Int64(9)),
    ("gc: preserved pointer", c_vec, (Int64(10),), Int64(55)),
    ("gc: array conversion", c_vec_conv, (Int64(10),), Int64(55)),
    ("cglobal: data", c_glob, (Int64(7),), Int64(15)),
    ("cglobal: data by library", c_glob_lib, (Int64(0),), Int64(8)),
    ("cglobal: function, called", c_glob_fn, (Int64(40),), Int64(42)),
    ("pointer call", c_ptr, (Int64(39),), Int64(42)),
    ("cglobal: runtime data", c_glob_runtime, (Int64(1),), Int64(2)),
    ("llvmcall: intrinsic", c_ctpop, (Int64(255),), Int64(8)),
    ("llvmcall: body", c_llvm_body, (Int64(32),), Int64(42)),
    ("llvmcall: module", c_llvm_module, (Int64(14),), Int64(42)),
    ("@cfunction: static", c_cfunc, (Int64(6),), Int64(37)),
    ("@cfunction: static intrinsic", c_cfunc_dd, (1.0,), 5.0),
    ("@cfunction: closure", c_closure, (Int64(3),), Int64(13)),
    ("named: zero-argument scalar declared Cvoid", c_tick_drop, (Int64(0),), Int32(2)),
    ("pointer: zero-argument scalar declared Cvoid", c_tick_drop_ptr, (Int64(0),), Int32(2)),
    ("pointer: a scalar result declared Cvoid", c_ptr_dropped, (Int64(1),), nothing),
    ("SIMD vector argument", c_v4sum, (1.0f0,), 10.0f0),
    ("pointer call of a run-time @cfunction", c_rt_cfunc_ptr, (Int64(7),), Int64(49)),
    ("pointer call of the image's @cfunction", c_img_cfunc_ptr, (Int64(7),), Int64(49)),
    ("diagnostic: missing symbol", c_missing, (Int64(1),), :error),
    ("diagnostic: signature mismatch", c_mismatch, (Int32(1),), :error),
    ("diagnostic: data called", c_data_call, (Int64(1),), :error),
    ("diagnostic: pointer mismatch", c_ptr_mismatch, (Int64(1),), :error),
]

function show_value(@nospecialize v)
    v isa Exception ? Core.print("error: ", v) : Core.print(v)
end

# One line per case: the compile status (and symbol), the tier that ran the call, the
# result, and whether it is the oracle's.
function survey(first::Int, compile::Bool=true)
    set_ptrs()
    i = 0
    for case in CASES
        i += 1
        i < first && continue
        label, f, args, expected = case
        Core.println("case ", i, ": ", label)
        failures = jf_failures()
        tt = sig(f, args)
        status = compile ? jf_compile(tt) : Int32(-1)
        tier = jf_tier(tt)
        r = try
            f(args...)
        catch e
            e
        end
        ok = expected === :error ? r isa Exception : expected === nothing ? !(r isa Exception) : r === expected
        ok &= jf_failures() == failures
        Core.print("  status=", status, " tier=", tier, " ")
        show_value(r)
        Core.println(ok ? "  [right]" : "  [WRONG]")
    end
    return true
end

# ---- checks ----
const FAILED = Base.RefValue{Int}(0)
function check(ok::Bool, label::String)
    Core.println(ok ? "  ok: " : "  FAILED: ", label)
    ok || (FAILED[] += 1)
    return ok
end
full_gc() = ccall(:jl_gc_collect, Cvoid, (Cint,), Cint(1))
# Compiles `f` for `args` and requires the code to be installed and run.
function compiled(@nospecialize(f), @nospecialize(args::Tuple))
    tt = sig(f, args)
    status = jf_compile(tt)
    check(status == STATUS_OK, "compiled")
    return check(jf_tier(tt) == 2, "runs compiled code")
end
function same(@nospecialize(a), @nospecialize(b))
    a === b && return true
    Core.print("    got "); show_value(a); Core.print(", expected "); show_value(b); Core.println()
    return false
end
calls_result(@nospecialize(f), @nospecialize(args::Tuple)) = try; f(args...); catch e; e; end
function expect_error(@nospecialize(f), @nospecialize(args::Tuple), parts::Tuple)
    r = calls_result(f, args)
    parts === (:undefref,) && return r isa UndefRefError
    ok = r isa ErrorException
    if ok
        for part in parts
            ok &= jf_contains(r.msg, part)
        end
    end
    ok || (Core.print("    got "); show_value(r); Core.println())
    return ok
end

rt_ref_identity(x::RefAggregate) = (full_gc(); x)
rt_ref_pointer() = @cfunction(rt_ref_identity, RefAggregate, (RefAggregate,))
rt_ref_call(p::Ptr{Cvoid}, x::RefAggregate) = ccall(p, RefAggregate, (RefAggregate,), x)
interp_ref_pointer() = @cfunction(rt_ref_identity, RefAggregate, (RefAggregate,))
interp_ref_call(p::Ptr{Cvoid}, x::RefAggregate) = ccall(p, RefAggregate, (RefAggregate,), x)

function ref_callbacks()
    x = RefAggregate(Base.RefValue{Int64}(Int64(37)), Int64(5))
    compiled(rt_ref_identity, (x,))
    compiled(rt_ref_pointer, ())
    compiled(rt_ref_call, (img_ref_pointer(), x))
    for (make, call, tier) in Any[(interp_ref_pointer, interp_ref_call, 0),
                                   (img_ref_pointer, img_ref_call, 1),
                                   (rt_ref_pointer, rt_ref_call, 2)]
        p = make()
        check(jf_tier(sig(make, ())) == tier, "callback creation tier")
        for invoke_ptr in (interp_ref_call, img_ref_call, rt_ref_call)
            check(invoke_ptr(p, x) === x, "reference aggregate across tiers")
        end
        check(jf_tier(sig(call, (p, x))) == tier, "callback caller tier")
    end
end

# Julia calling C: every case of the survey that is not a diagnostic, compiled and right.
function calls()
    ref_callbacks()
    set_ptrs()
    for case in CASES
        label, f, args, expected = case
        expected === :error && continue
        Core.println(label)
        failures = jf_failures()
        compiled(f, args)
        r = calls_result(f, args)
        check((expected === nothing ? !(r isa Exception) : same(r, expected)) && jf_failures() == failures,
              "the oracle's result")
    end
    Core.println("image code: pointer calls and names its producer did not link")
    compiled(rt_cfunction_pointer, ())
    rt_ptr = rt_cfunction_pointer()
    IMG_F[] = cb_sq
    for (label, f, args, expected) in Any[
            ("image code: its own @cfunction through its pointer", img_call_own, (Int64(7),), Int64(49)),
            ("image code: a run-time @cfunction through its pointer", img_call_ptr, (rt_ptr, Int64(7)), Int64(49)),
            ("image code: a linked function through its pointer", img_ptr_loop, (ADD_PTR[], Int64(10)), Int64(55)),
            ("image code: two linked functions alternating", img_ptr_alt_loop, (ADD_PTR[], ALT_PTR[], Int64(10)), Int64(55)),
            ("image code: a deferred name declared Cvoid drops its result", img_tick_drop, (), Int32(2))]
        Core.println(label)
        check(jf_tier(sig(f, args)) == 1, "runs image code")
        check(same(calls_result(f, args), expected), "the oracle's result")
    end
    image_widths()
    Core.println("GC preservation across collections inside the call")
    compiled(c_gc_keep, (Int64(10),))
    check(same(c_gc_keep(Int64(10)), Int64(20 * 55)), "a preserved array read by C after full collections")
    compiled(c_gc_closure_ref, (Int64(5),))
    check(same(c_gc_closure_ref(Int64(5)), Int64(5 * 7 + 1)), "a Ref passed to C while collecting")
    Core.println("a foreign call that suspends to the host, in a task")
    compiled(c_suspend, (Int64(41),))
    compiled(suspend_body, ())
    yields = ccall(:jitffi_yields, Int64, ())
    SW_ROOT[] = ccall(:jl_get_current_task, Any, ())
    SW_VALUE[] = 41
    sw_switch(ccall(:jl_new_task, Any, (Any, Any, Int), suspend_body, nothing, 0))
    check(same(SW_VALUE[], Int64(42)), "the call returns after the host ran")
    check(ccall(:jitffi_yields, Int64, ()) > yields, "the guest suspended inside the call")
    Core.println("a task switch inside a callback from C")
    compiled(c_task_switch, (Int64(5),))
    check(same(c_task_switch(Int64(5)), Int64(5 * 100 + 1)), "the callback switched tasks and came back")
    return FAILED[] == 0
end

# GC preservation: the array and a Ref stay where C reads them across full collections
# made by callbacks.
function c_gc_keep(n::Int64)
    v = Int64[]
    for i in 1:n; push!(v, i); end
    s = Int64(0)
    GC.@preserve v begin
        p = pointer(v)
        for k in 1:20
            garbage = Any[]
            for j in 1:200; push!(garbage, Base.RefValue{Int64}(j)); end
            full_gc()
            s += ccall(:jf_sum, Int64, (Ptr{Int64}, Csize_t), p, length(v) % Csize_t)
        end
    end
    return s
end
const GC_CB = Base.RefValue{Int64}(0)
cb_collect(x::Int64) = (full_gc(); GC_CB[] = x; x * 7)
function c_gc_closure_ref(x::Int64)
    r = Base.RefValue{Int64}(x)
    y = ccall(:jf_apply, Int64, (Ptr{Cvoid}, Int64), @cfunction(cb_collect, Int64, (Int64,)), r[])
    ccall(:jf_store, Cvoid, (Ptr{Int64}, Int64), r, y)
    return r[]
end
c_suspend(x::Int64) = (r = Base.RefValue{Int64}(x); ccall(:jf_suspend, Int64, (Ptr{Int64},), r))
const SW_ROOT = Base.RefValue{Any}(nothing)
const SW_VALUE = Base.RefValue{Int64}(0)
sw_switch(@nospecialize t) = (ccall(:jl_set_next_task, Cvoid, (Any,), t); ccall(:jl_switch, Cvoid, ()); nothing)
suspend_body() = (SW_VALUE[] = c_suspend(SW_VALUE[]); sw_switch(SW_ROOT[]); nothing)
sw_body() = (SW_VALUE[] = SW_VALUE[] * 100; sw_switch(SW_ROOT[]); nothing)
function cb_switch(x::Int64)
    SW_ROOT[] = ccall(:jl_get_current_task, Any, ())
    SW_VALUE[] = x
    t = ccall(:jl_new_task, Any, (Any, Any, Int), sw_body, nothing, 0)
    sw_switch(t)
    return SW_VALUE[]
end
c_task_switch(x::Int64) = ccall(:jf_apply, Int64, (Ptr{Cvoid}, Int64), @cfunction(cb_switch, Int64, (Int64,)), x)

# ---- C calling Julia ----
cb_big(x::Big, k::Int64) = Big(x.a * k, x.b * k, x.c * k, x.d * k)
c_cb_big(k::Int64) = (r = ccall(:jf_apply_big, Big, (Ptr{Cvoid}, Int64), @cfunction(cb_big, Big, (Big, Int64)), k);
    r.a + r.b + r.c + Core.Intrinsics.fptosi(Int64, r.d))
cb_i128(x::Int128) = x * Int128(3)
c_cb_i128(x::Int128) = ccall(:jf_apply_i128, Int128, (Ptr{Cvoid}, Int128), @cfunction(cb_i128, Int128, (Int128,)), x)
cb_narrow(a::Int8, b::UInt16) = (a + (b % Int8)) % Int8
c_cb_narrow(a::Int8, b::UInt16) = ccall(:jf_apply_narrow, Int8, (Ptr{Cvoid}, Int8, UInt16), @cfunction(cb_narrow, Int8, (Int8, UInt16)), a, b)
cb_l128(x::L128) = L128(x.a + 1, x.b + Int128(1))
c_cb_l128(a::Int64) = (r = ccall(:jf_apply_l128, L128, (Ptr{Cvoid}, Int64), @cfunction(cb_l128, L128, (L128,)), a);
    r.a + Int64(r.b >> 64) + Int64(r.b % UInt64))
cb_compare(a::Ptr{Int64}, b::Ptr{Int64}) = (x = unsafe_load(a); y = unsafe_load(b); Cint(x < y ? 1 : x > y ? -1 : 0))
function c_sort(n::Int64)
    v = Int64[]
    for i in 1:n; push!(v, i); end
    GC.@preserve v ccall(:jf_sort, Cvoid, (Ptr{Int64}, Csize_t, Ptr{Cvoid}), pointer(v), length(v) % Csize_t,
        @cfunction(cb_compare, Cint, (Ptr{Int64}, Ptr{Int64})))
    return v[1] * 1000 + v[n]
end
cb_inner(x::Int64) = x + 1000
cb_outer(x::Int64) = ccall(:jf_apply, Int64, (Ptr{Cvoid}, Int64), @cfunction(cb_inner, Int64, (Int64,)), x * 2)
c_nested(x::Int64) = ccall(:jf_apply, Int64, (Ptr{Cvoid}, Int64), @cfunction(cb_outer, Int64, (Int64,)), x)
cb_redef(x::Int64) = x + 1
c_redef(x::Int64) = ccall(:jf_apply, Int64, (Ptr{Cvoid}, Int64), @cfunction(cb_redef, Int64, (Int64,)), x)
c_loop_cb(n::Int64) = ccall(:jf_apply_loop, Int64, (Ptr{Cvoid}, Int64), @cfunction(cb_sq, Int64, (Int64,)), n)
# Closures: the pool callback owned by each CFunction.
adder(a::Base.RefValue{Int64}) = y::Int64 -> y + a[]
function c_closure_gc(x::Int64)
    cf = @cfunction($(adder(Base.RefValue{Int64}(x))), Int64, (Int64,))
    full_gc()
    return GC.@preserve cf ccall(:jf_apply, Int64, (Ptr{Cvoid}, Int64), Base.unsafe_convert(Ptr{Cvoid}, cf), Int64(2))
end
make_closure(k::Int64) = (f = y::Int64 -> y * k; @cfunction($f, Int64, (Int64,)))
call_cf(cf::Base.CFunction, x::Int64) = GC.@preserve cf ccall(:jf_apply, Int64, (Ptr{Cvoid}, Int64), Base.unsafe_convert(Ptr{Cvoid}, cf), x)

# Each step in its own function: the interpreter keeps a frame's values until it returns.
function pool_fill()
    held = Any[]
    for k in 1:64
        cf = try
            make_closure(Int64(k))
        catch e
            return held, e
        end
        push!(held, cf)
    end
    return held, nothing
end
pool_one(k::Int64, x::Int64) = call_cf(make_closure(k), x)
function pool_refill(n::Int)
    held = Any[]
    for k in 1:n
        push!(held, make_closure(Int64(k)))
    end
    return length(held)
end

function callbacks()
    for (label, f, args, expected) in Any[
            ("static @cfunction", c_cfunc, (Int64(6),), Int64(37)),
            ("static @cfunction of an intrinsic", c_cfunc_dd, (1.0,), 5.0),
            ("sret and byval callback", c_cb_big, (Int64(2),), Int64(2 + 4 + 6 + 9)),
            ("Int128 callback", c_cb_i128, (Int128(1) << 66,), (Int128(3) << 66) + Int128(1)),
            ("narrow callback", c_cb_narrow, (Int8(-3), UInt16(0x0105)), Int8(2)),
            ("Int128-field callback", c_cb_l128, (Int64(4),), Int64(5 + 4 + 8)),
            ("qsort comparator", c_sort, (Int64(9),), Int64(9001)),
            ("nested callbacks", c_nested, (Int64(5),), Int64(1012)),
            ("a callback looping from C", c_loop_cb, (Int64(10),), Int64(285)),
            ("closure", c_closure, (Int64(3),), Int64(13)),
            ("closure whose capture is held by its CFunction across a collection", c_closure_gc, (Int64(40),), Int64(43))]
        Core.println(label)
        failures = jf_failures()
        compiled(f, args)
        check(same(calls_result(f, args), expected) && jf_failures() == failures, "the oracle's result")
    end
    Core.println("a callback after its function is redefined runs in the latest world")
    compiled(c_redef, (Int64(1),))
    check(same(c_redef(Int64(1)), Int64(3)), "before")
    Core.eval(Main, :(cb_redef(x::Int64) = x + 100))
    check(same(c_redef(Int64(1)), Int64(102)), "after, from the same compiled caller")
    check(jf_tier(sig(c_redef, (Int64(1),))) == 2, "the caller is still compiled code")
    Core.println("the image calls run-time code through its own @cfunction")
    compiled(cb_sq, (Int64(1),))
    check(same(img_apply(cb_sq, Int64(7)), Int64(50)), "image wrapper, run-time callee")
    Core.println("closure callbacks: the pool, its limit and release")
    compiled(make_closure, (Int64(1),))
    compiled(call_cf, (make_closure(Int64(2)), Int64(1)))
    full_gc()
    held, limit_error = pool_fill()
    n = length(held)
    Core.println("    ", n, " closures of one wasm type held at once")
    check(limit_error isa ErrorException && jf_contains(limit_error.msg, "callbacks of wasm type jj are in use"),
          "the pool limit is a Julia error naming the wasm type")
    ok = true
    for k in 1:n
        r = call_cf(held[k], Int64(10))
        r == Int64(10) * Int64(k) + Int64(1) || (Core.println("    closure ", k, " gave ", r); ok = false)
    end
    check(ok, "every held closure calls its own function")
    for cf in held
        ccall(:jl_finalize_th, Cvoid, (Any, Any), ccall(:jl_get_current_task, Any, ()), cf)
    end
    check(same(pool_one(Int64(7), Int64(6)), Int64(43)), "finalized closures release their slots")
    full_gc()
    check(pool_refill(n) == n, "as many closures again")
    full_gc()
    full_gc()
    check(same(pool_one(Int64(3), Int64(5)), Int64(16)), "collected closures release their slots")
    return FAILED[] == 0
end

# ---- callbacks that throw ----
cb_throw(x::Int64) = x == 3 ? error("thrown by the callback") : x == 4 ? throw(DomainError(x)) : x + 1
c_through(x::Int64) = ccall(:jf_apply, Int64, (Ptr{Cvoid}, Int64), @cfunction(cb_throw, Int64, (Int64,)), x)
c_through_frame(x::Int64) = ccall(:jf_apply_frame, Int64, (Ptr{Cvoid}, Int64), @cfunction(cb_throw, Int64, (Int64,)), x)
cb_compare_throw(a::Ptr{Int64}, b::Ptr{Int64}) = unsafe_load(a) == 2 ? error("comparator") : cb_compare(a, b)
function c_through_sort(x::Int64)
    v = Int64[3, 1, 2]
    GC.@preserve v ccall(:jf_sort, Cvoid, (Ptr{Int64}, Csize_t, Ptr{Cvoid}), pointer(v), Csize_t(3),
        @cfunction(cb_compare_throw, Cint, (Ptr{Int64}, Ptr{Int64})))
    return v[1]
end
c_through_closure(x::Int64) = (f = y::Int64 -> cb_throw(y); cf = @cfunction($f, Int64, (Int64,));
    GC.@preserve cf ccall(:jf_apply, Int64, (Ptr{Cvoid}, Int64), Base.unsafe_convert(Ptr{Cvoid}, cf), x))
function rt_catch(@nospecialize(g), x::Int64)
    try
        return g(x)
    catch e
        return -1000 - (e isa ErrorException ? 1 : e isa DomainError ? 2 : 0)
    end
end
function interp_catch(@nospecialize(g), x::Int64)
    try
        return g(x)
    catch e
        return -1000 - (e isa ErrorException ? 1 : e isa DomainError ? 2 : 0)
    end
end
const SP_SEEN = Base.RefValue{UInt}(0)
function rt_catch_sp(x::Int64)
    sp = ccall(:jf_stack_pointer, UInt, ())
    r = try
        c_through_frame(x)
    catch
        -1
    end
    SP_SEEN[] = ccall(:jf_stack_pointer, UInt, ()) - sp
    return r
end
img_catcher_rt(g, x) = img_catch(g, x)

function throws()
    compiled(rt_catch, (c_through, Int64(1)))
    for g in Any[c_through, c_through_frame, c_through_closure]
        compiled(g, (Int64(1),))
    end
    compiled(c_through_sort, (Int64(1),))
    compiled(cb_throw, (Int64(1),))
    compiled(rt_catch_sp, (Int64(1),))
    for (name, g, expected) in Any[
            ("a C frame", c_through, (Int64(3), Int64(-1001), Int64(-1002), Int64(7))),
            ("a C frame with its own setjmp and stack locals", c_through_frame, (Int64(2), Int64(-1001), Int64(-1002), Int64(6))),
            ("a closure through a C frame", c_through_closure, (Int64(3), Int64(-1001), Int64(-1002), Int64(7)))]
        Core.println("thrown through ", name)
        for (catcher, cname) in Any[(rt_catch, "caught by run-time code"), (img_catch, "caught by image code"),
                                    (interp_catch, "caught by interpreted code")]
            entered = ccall(:jf_frames_entered, Int64, ())
            left = ccall(:jf_frames_left, Int64, ())
            r = map(Int64, (catcher(g, Int64(1)), catcher(g, Int64(3)), catcher(g, Int64(4)), catcher(g, Int64(5))))
            check(same(r, expected), cname)
            if g === c_through_frame
                check(ccall(:jf_frames_entered, Int64, ()) - entered == 4 &&
                      ccall(:jf_frames_left, Int64, ()) - left == 2, "the C frame's code after the call did not run")
            end
        end
    end
    check(jf_tier(sig(interp_catch, (c_through, Int64(1)))) != 2, "interp_catch is interpreted")
    Core.println("thrown through libc's qsort")
    check(same(Int64(rt_catch(c_through_sort, Int64(1))), Int64(-1001)), "caught by run-time code")
    Core.println("the linear stack after a caught throw")
    for i in 1:3
        r = rt_catch_sp(Int64(3))
        check(r == -1 && SP_SEEN[] == 0, "the stack pointer is the catcher's")
    end
    Core.println("the image's @cfunction calling run-time code that throws, caught by run-time code")
    check(same(Int64(rt_catch(x -> img_apply(cb_throw, x), Int64(3))), Int64(-1001)), "caught")
    check(same(img_apply(cb_throw, Int64(5)), Int64(7)), "the same wrapper works after")
    check(jf_failures() == 0, "the oracles saw no wrong value")
    return FAILED[] == 0
end

# ---- diagnostics ----
d_missing_lib(x::Int64) = ccall((:jf_add, "libnosuch"), Int64, (Int64, Int64), x, x)
d_mismatch_lib(x::Int32) = ccall((:jf_add, "libjitffi"), Int32, (Int32,), x)
d_data_lib(x::Int64) = ccall((:jf_counter, "libjitffi"), Int64, (Int64,), x)
d_variadic_fixed(x::Int64) = ccall(:jf_vsum, Int64, (Ptr{UInt8}, Int64), "j", x)
d_fixed_variadic(x::Int64) = @ccall jf_add(x::Int64; x::Int64)::Int64
d_layout(x::Float32) = ccall(:jf_halve, Float32, (V4,), V4((VecElement(x), VecElement(x), VecElement(x), VecElement(x))))
const UNKNOWN_PTR = Base.RefValue{Ptr{Cvoid}}(C_NULL)
d_ptr_unknown(x::Int64) = ccall(UNKNOWN_PTR[], Int64, (Int64,), x)
d_ptr_null(x::Int64) = ccall(Ptr{Cvoid}(C_NULL), Int64, (Int64,), x)
interp_ptr_null(x::Int64) = ccall(Ptr{Cvoid}(C_NULL), Int64, (Int64,), x)
# llvmcall modules the code generator refuses: an entry with no body, of another arity,
# of another result type.
d_llvm_decl(k::Int64) = Core.Intrinsics.llvmcall(("declare i64 @entry(i64)", "entry"), Int64, Tuple{Int64}, k)
d_llvm_arity(k::Int64) = Core.Intrinsics.llvmcall(("define i64 @entry(i64 %a, i64 %b) {\nret i64 %a\n}", "entry"),
    Int64, Tuple{Int64}, k)
d_llvm_rettype(k::Int64) = Core.Intrinsics.llvmcall(("define i32 @entry(i64 %a) {\nret i32 0\n}", "entry"),
    Int64, Tuple{Int64}, k)
# One whose function sets target features the run-time compiler's profile does not have.
d_llvm_features(k::Int64) = Core.Intrinsics.llvmcall((
    "define i64 @entry(i64 %a) #0 {\nret i64 %a\n}\nattributes #0 = { \"target-features\"=\"+simd128\" }", "entry"),
    Int64, Tuple{Int64}, k)
d_dropped(x::Int64) = ccall(:jf_add, Cvoid, (Int64, Int64), x, x)

const DIAGNOSTICS = Any[
    ("missing symbol", c_missing, (Int64(1),), ("jf_no_such_symbol",)),
    ("missing library", d_missing_lib, (Int64(1),), ("libnosuch",)),
    ("signature mismatch", c_mismatch, (Int32(1),), ("jf_add", "wasm type jjj", "the call has ii")),
    ("signature mismatch, library given", d_mismatch_lib, (Int32(1),), ("jf_add", "wasm type jjj", "the call has ii")),
    ("data called", c_data_call, (Int64(1),), ("jf_counter", "data, not a function")),
    ("data called, library given", d_data_lib, (Int64(1),), ("jf_counter", "data, not a function")),
    ("variadic callee called with fixed arguments", d_variadic_fixed, (Int64(1),), ("jf_vsum", "the call has")),
    ("fixed callee called as variadic", d_fixed_variadic, (Int64(1),), ("jf_add",)),
    ("a SIMD vector argument of another type", d_layout, (1.0f0,), ("jf_halve", "wasm type ff", "the call has fffff")),
    ("pointer: wrong type", c_ptr_mismatch, (Int64(1),), ("function pointer", "wasm type jjj", "the call has dd")),
    ("pointer: not a function the module knows", d_ptr_unknown, (Int64(1),), ("function pointer", "cannot be checked")),
    ("pointer: null (Julia's null-pointer check)", d_ptr_null, (Int64(1),), (:undefref,)),
    ("image code: a name its producer did not link, of another type", img_bad_named, (Int32(1),),
     ("jf_add", "wasm type jjj", "the call has ii")),
    ("llvmcall: an entry with no body", d_llvm_decl, (Int64(1),), ("entry function has no body",)),
    ("llvmcall: an entry of another arity", d_llvm_arity, (Int64(1),), ("the call passes 1 arguments",)),
    ("llvmcall: an entry of another result type", d_llvm_rettype, (Int64(1),), ("does not match declared return type",)),
]

function diagnostics()
    set_ptrs()
    UNKNOWN_PTR[] = cglobal(:jf_counter)
    for (label, f, args, parts) in DIAGNOSTICS
        Core.println(label)
        tt = sig(f, args)
        status = jf_compile(tt)
        tier = jf_tier(tt)
        Core.println("    status ", status, ", tier ", tier)
        check(status == STATUS_OK || tier != 2, "compiled, or left to the interpreter")
        Core.print("    "); show_value(calls_result(f, args)); Core.println()
        check(expect_error(f, args, parts), "a Julia error naming the symbol and the reason")
        check(expect_error(f, args, parts), "the same error the second time")
        compiled(c_add, (Int64(1), Int64(2)))
    end
    for (label, def, part) in Any[
            ("invalid declaration: an argument type with no C type",
             :(d_invalid(x::Int64) = ccall(:jf_add, Int64, (Integer, Int64), x, x)), "argument 1 type doesn't correspond to a C type"),
            ("invalid declaration: a result type with no C type",
             :(d_invalid_rt(x::Int64) = ccall(:jf_add, Ptr, (Int64, Int64), x, x)), "return type doesn't correspond to a C type")]
        Core.println(label)
        r = try
            Core.eval(Main, def)
        catch e
            e
        end
        check(r isa ErrorException && jf_contains(r.msg, part), "an error when the method is defined")
        compiled(c_add, (Int64(1), Int64(2)))
    end
    Core.println("a null function pointer, interpreted")
    check(calls_result(interp_ptr_null, (Int64(1),)) isa UndefRefError, "the exception compiled code raises")
    check(jf_tier(sig(interp_ptr_null, (Int64(1),))) != 2, "interp_ptr_null is interpreted")
    Core.println("llvmcall: a function with target features the compiler's profile does not have")
    tt = sig(d_llvm_features, (Int64(1),))
    check(jf_compile(tt) == STATUS_UNSUPPORTED, "refused before the profile is applied")
    check(jf_tier(tt) != 2, "left to the interpreter")
    compiled(c_add, (Int64(1), Int64(2)))
    check(same(c_add(Int64(40), Int64(2)), Int64(42)), "the next request compiles and runs")
    Core.println("a call of a scalar result declared as nothing drops it")
    compiled(d_dropped, (Int64(1),))
    check(d_dropped(Int64(1)) === nothing, "named callee")
    check(same(c_add(Int64(40), Int64(2)), Int64(42)), "the compiler is usable after the diagnostics")
    return FAILED[] == 0
end

# ---- measurements ----
function rt_add_loop(n::Int64)
    s = Int64(0)
    i = Int64(1)
    while i <= n
        s = ccall(:jf_add, Int64, (Int64, Int64), s, i)
        i += Int64(1)
    end
    return s
end
function interp_add_loop(n::Int64)
    s = Int64(0)
    i = Int64(1)
    while i <= n
        s = ccall(:jf_add, Int64, (Int64, Int64), s, i)
        i += Int64(1)
    end
    return s
end
function rt_ptr_loop(n::Int64)
    s = Int64(0)
    i = Int64(1)
    p = ADD_PTR[]
    while i <= n
        s = ccall(p, Int64, (Int64, Int64), s, i)
        i += Int64(1)
    end
    return s
end
function rt_ptr_alt_loop(n::Int64)
    s = Int64(0)
    i = Int64(1)
    p = ADD_PTR[]
    q = ALT_PTR[]
    while i <= n
        r = (i & Int64(1)) == Int64(0) ? p : q
        s = ccall(r, Int64, (Int64, Int64), s, i)
        i += Int64(1)
    end
    return s
end
m_img_ptr(n::Int64) = img_ptr_loop(ADD_PTR[], n)
m_img_ptr_alt(n::Int64) = img_ptr_alt_loop(ADD_PTR[], ALT_PTR[], n)
hrtime() = ccall(:jl_hrtime, UInt64, ())
function per_call_ns(@nospecialize(f), n::Int64)
    f(Int64(10))
    best = typemax(UInt64)
    for round in 1:5
        t = hrtime()
        f(n)
        d = hrtime() - t
        d < best && (best = d)
    end
    return Core.Intrinsics.div_float(Core.Intrinsics.sitofp(Float64, best % Int64), Core.Intrinsics.sitofp(Float64, n))
end
function measure()
    set_ptrs()
    Core.println("a first compile, then rt_add_loop's (stats on the compile line)")
    compiled(c_add, (Int64(1), Int64(2)))
    compiled(rt_add_loop, (Int64(1),))
    compiled(rt_ptr_loop, (Int64(1),))
    compiled(rt_ptr_alt_loop, (Int64(1),))
    compiled(c_loop_cb, (Int64(1),))
    compiled(cb_sq, (Int64(1),))
    n = Int64(200000)
    check(rt_add_loop(n) == img_add_loop(n) && rt_ptr_loop(n) == img_add_loop(n) &&
          rt_ptr_alt_loop(n) == img_add_loop(n) && m_img_ptr(n) == img_add_loop(n) && m_img_ptr_alt(n) == img_add_loop(n) &&
          interp_add_loop(Int64(1000)) == rt_add_loop(Int64(1000)), "the loops agree")
    for round in 1:3
        Core.println("ns per call: run-time ", per_call_ns(rt_add_loop, n))
        Core.println("ns per call: image ", per_call_ns(img_add_loop, n))
        Core.println("ns per call: interpreter ", per_call_ns(interp_add_loop, Int64(20000)))
        Core.println("ns per call: run-time, through a pointer ", per_call_ns(rt_ptr_loop, n))
        Core.println("ns per call: run-time, through two alternating pointers ", per_call_ns(rt_ptr_alt_loop, n))
        Core.println("ns per call: image, through a pointer ", per_call_ns(m_img_ptr, n))
        Core.println("ns per call: image, through two alternating pointers ", per_call_ns(m_img_ptr_alt, n))
        Core.println("ns per callback: run-time @cfunction from C ", per_call_ns(c_loop_cb, Int64(20000)))
    end
    check(jf_tier(sig(interp_add_loop, (Int64(1),))) != 2, "interp_add_loop is interpreted")
    return FAILED[] == 0
end

function image_widths()
    for (f, args, expected) in ((img_width_arg, (Cint(-5),), Int64(4294967292)),
                                (img_width_variadic, (Int64(10),), Cint(15)))
        check(jf_tier(sig(f, args)) == 1, "width conversion runs image code")
        check(same(calls_result(f, args), expected), "the oracle's result")
    end
    pico = ccall((:picosat_init, "libpicosat"), Ptr{Cvoid}, ())
    try
        ccall((:picosat_add, "libpicosat"), Cint, (Ptr{Cvoid}, Cint), pico, 1)
        ccall((:picosat_add, "libpicosat"), Cint, (Ptr{Cvoid}, Cint), pico, 0)
        args = (pico, Cint(-1))
        check(jf_tier(sig(img_width_void, args)) == 1, "picosat_assume runs image code")
        check(same(calls_result(img_width_void, args), Cint(0)), "picosat_assume returns zero")
        check(ccall((:picosat_sat, "libpicosat"), Cint, (Ptr{Cvoid}, Cint), pico, -1) == 20,
              "picosat_assume made the instance unsatisfiable")
    finally
        ccall((:picosat_reset, "libpicosat"), Cvoid, (Ptr{Cvoid},), pico)
    end
    width_regressions(false, true)
    return FAILED[] == 0
end

const WIDTH_LIBCRYPTO = "libcrypto"
Base.include(Main, "/ffi/widths.jl")

function ffi_main(mode::String, arg::Int)
    mode == "survey" && return survey(arg)
    mode == "interp" && return survey(arg, false)
    mode == "widths" && return widths(true)
    mode == "widths-interp" && return widths(false)
    mode == "image-widths" && return image_widths()
    mode == "calls" && return calls()
    mode == "callbacks" && return callbacks()
    mode == "throws" && return throws()
    mode == "diagnostics" && return diagnostics()
    mode == "measure" && return measure()
    error("unknown mode")
end
