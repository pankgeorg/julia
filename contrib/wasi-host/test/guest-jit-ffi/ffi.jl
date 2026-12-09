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
    ADD_PTR[] = cglobal(:jf_add)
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

function ffi_main(mode::String, arg::Int)
    mode == "survey" && return survey(arg)
    mode == "interp" && return survey(arg, false)
    error("unknown mode")
end
