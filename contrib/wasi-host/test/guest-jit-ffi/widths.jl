# This file is a part of Julia. License is MIT: https://julialang.org/license

struct NarrowResult; value::Cint; end
struct NarrowArg; value::Cint; end

width_set_signed(p, x::Cint) = ccall((:ASN1_INTEGER_set, WIDTH_LIBCRYPTO), Cint, (Ptr{Cvoid}, Cint), p, x)
width_set_unsigned(p, x::Cuint) = ccall((:ASN1_INTEGER_set, WIDTH_LIBCRYPTO), Cint, (Ptr{Cvoid}, Cuint), p, x)
width_set_i8(p, x::Int8) = ccall((:ASN1_INTEGER_set, WIDTH_LIBCRYPTO), Cint, (Ptr{Cvoid}, Int8), p, x)
width_set_i16(p, x::Int16) = ccall((:ASN1_INTEGER_set, WIDTH_LIBCRYPTO), Cint, (Ptr{Cvoid}, Int16), p, x)
width_get(p) = ccall((:ASN1_INTEGER_get, WIDTH_LIBCRYPTO), Clong, (Ptr{Cvoid},), p)
width_result(p) = ccall((:ASN1_INTEGER_get, WIDTH_LIBCRYPTO), Cint, (Ptr{Cvoid},), p)
width_signed_cmp(x, y) = ccall((:BN_cmp, WIDTH_LIBCRYPTO), Clong, (Ptr{Cvoid}, Ptr{Cvoid}), x, y)
width_unsigned_cmp(x, y) = ccall((:BN_cmp, WIDTH_LIBCRYPTO), Culong, (Ptr{Cvoid}, Ptr{Cvoid}), x, y)
width_void(p) = ccall((:BIO_set_flags, WIDTH_LIBCRYPTO), Cint, (Ptr{Cvoid}, Cint), p, 0)
width_bio_ctrl(p) = ccall((:BIO_ctrl, WIDTH_LIBCRYPTO), Cint, (Ptr{Cvoid}, Cint, Cint, Ptr{Cvoid}), p, 10, 0, C_NULL)
width_pointer_arg() = ccall((:BIO_free, WIDTH_LIBCRYPTO), Cint, (Cint,), Cint(0))
width_pointer_result() = ccall((:BIO_s_mem, WIDTH_LIBCRYPTO), Cint, ())
width_struct_result(p) = ccall((:ASN1_INTEGER_get, WIDTH_LIBCRYPTO), NarrowResult, (Ptr{Cvoid},), p)
width_struct_arg(p) = ccall((:ASN1_INTEGER_set, WIDTH_LIBCRYPTO), Cint, (Ptr{Cvoid}, NarrowArg), p, NarrowArg(1))
width_float_result(p) = ccall((:ASN1_INTEGER_get, WIDTH_LIBCRYPTO), Cdouble, (Ptr{Cvoid},), p)
width_declared_pointer(p) = ccall((:BIO_set_flags, WIDTH_LIBCRYPTO), Cvoid, (Ptr{Cvoid}, Ptr{Cvoid}), p, C_NULL)
width_float_arg(p) = ccall((:ASN1_INTEGER_set, WIDTH_LIBCRYPTO), Cint, (Ptr{Cvoid}, Cdouble), p, 1.0)

width_wrapped(x::Cint) = ccall(:jf_width_wrapped, Int64, (Cint,), x)
width_wide() = ccall(:jf_width_wide, Cvoid, (Cint, Int64), Cint(0), Int64(0))
width_integer(x::Cint) = ccall(:jf_width_integer, Int64, (Cint,), x)
width_lib = "libjitffi"
width_vector(x::Cint) = ccall((:jf_width_vector, width_lib), Tuple{VecElement{Cint}}, (Cint,), x)
width_vector_ptr(p::Ptr{Cvoid}, x::Cint) = ccall(p, Tuple{VecElement{Cint}}, (Cint,), x)
width_undeclared() = ccall(:jf_width_undeclared, Cvoid, ())
width_declared() = ccall(:jf_width_declared, Cvoid, ())
width_calls() = ccall(:jf_width_calls, Cint, ())

function width_regressions(compile, image=false)
    callees = image ?
        (img_width_wrapped, img_width_wide, img_width_integer, img_width_vector,
         img_width_vector_ptr, img_width_undeclared, img_width_declared) :
        (width_wrapped, width_wide, width_integer, width_vector,
         width_vector_ptr, width_undeclared, width_declared)
    cases = (
        ("wrapped argument", (Cint(-5),), "ccall: jf_width_wrapped has the wasm type jj, the call has ji"),
        ("wide float", (), "ccall: jf_width_wide has the wasm type vjj, the call has vij"),
        ("C integer", (Cint(-5),), Int64(4294967291)),
        ("one-lane result by deferred name", (Cint(8),), (VecElement(Cint(8)),)),
        ("one-lane result by pointer", (cglobal(:jf_width_vector), Cint(9)), (VecElement(Cint(9)),)),
        ("undeclared scalar result dropped", (), "ccall in interpreted code: no C declaration of jf_width_undeclared was found when the module was linked, so whether it is variadic is not known and the call cannot be checked"),
        ("declared scalar result dropped", (), nothing))
    for (f, (label, args, expected)) in zip(callees, cases)
        width_tier(f, args, compile, true)
        entered = width_calls()
        r = calls_result(f, args)
        @assert jf_tier(sig(f, args)) == (image ? 1 : compile ? 2 : 0)
        if expected isa String
            @assert width_calls() == entered
            @assert r isa ErrorException && r.msg == expected
            Core.println("width ", r.msg)
        else
            @assert width_calls() == entered + 1
            @assert r === expected
            Core.println("width ", label, " ", r)
        end
    end
    return true
end

function widths(compile::Bool, wasi::Bool=true)
    a = ccall((:ASN1_INTEGER_new, WIDTH_LIBCRYPTO), Ptr{Cvoid}, ())
    x = ccall((:BN_new, WIDTH_LIBCRYPTO), Ptr{Cvoid}, ())
    y = ccall((:BN_new, WIDTH_LIBCRYPTO), Ptr{Cvoid}, ())
    method = ccall((:BIO_s_mem, WIDTH_LIBCRYPTO), Ptr{Cvoid}, ())
    b = ccall((:BIO_new, WIDTH_LIBCRYPTO), Ptr{Cvoid}, (Ptr{Cvoid},), method)
    try
        @assert a != C_NULL && x != C_NULL && y != C_NULL && b != C_NULL
        ccall((:BN_set_word, WIDTH_LIBCRYPTO), Cint, (Ptr{Cvoid}, Culong), x, 1)
        ccall((:BN_set_word, WIDTH_LIBCRYPTO), Cint, (Ptr{Cvoid}, Culong), y, 2)
        ccall((:BIO_write, WIDTH_LIBCRYPTO), Cint, (Ptr{Cvoid}, Ptr{UInt8}, Cint), b, "hello", 5)

        for (f, arg, want) in ((width_set_signed, Cint(-5), Clong(4294967291)),
                               (width_set_unsigned, typemax(Cuint), Clong(4294967295)),
                               (width_set_i8, Int8(-5), Clong(-5)), (width_set_i16, Int16(-5), Clong(-5)))
            width_tier(f, (a, arg), compile, wasi)
            @assert f(a, arg) == 1
            width_verify_tier(f, (a, arg), compile, wasi)
            r = width_get(a)
            @assert (!wasi && arg isa Union{Int8, Int16}) || r === want
            Core.println("width ", f, " ", r)
        end
        ccall((:ASN1_INTEGER_set, WIDTH_LIBCRYPTO), Cint, (Ptr{Cvoid}, Clong), a, -7)
        for (f, args, want) in ((width_result, (a,), Cint(-7)), (width_signed_cmp, (x, y), Clong(4294967295)),
                                 (width_unsigned_cmp, (x, y), Culong(4294967295)), (width_void, (b,), Cint(0)),
                                 (width_bio_ctrl, (b,), Cint(5)))
            width_tier(f, args, compile, wasi)
            r = f(args...)
            width_verify_tier(f, args, compile, wasi)
            @assert (!wasi && f === width_void) || r === want
            Core.println("width ", f, " ", r)
        end
        wasi || return true

        for (f, args, expected) in (
            (width_pointer_arg, (), "ccall: BIO_free has the wasm type ij, the call has ii"),
            (width_pointer_result, (), "ccall: BIO_s_mem has the wasm type j, the call has i"),
            (width_struct_result, (a,), "ccall: ASN1_INTEGER_get has the wasm type jj, the call has ij"),
            (width_struct_arg, (a,), "ccall: ASN1_INTEGER_set has the wasm type ijj, the call has iji"),
            (width_float_result, (a,), "ccall: ASN1_INTEGER_get has the wasm type jj, the call has dj"),
            (width_declared_pointer, (b,), "ccall: BIO_set_flags has the wasm type vji, the call has vjj"),
            (width_float_arg, (a,), "ccall: ASN1_INTEGER_set has the wasm type ijj, the call has ijd"),
            # The two review reproducers are repeated after other calls have populated the check cache.
            (width_pointer_arg, (), "ccall: BIO_free has the wasm type ij, the call has ii"),
            (width_struct_result, (a,), "ccall: ASN1_INTEGER_get has the wasm type jj, the call has ij"))
            width_tier(f, args, compile, wasi)
            r = calls_result(f, args)
            width_verify_tier(f, args, compile, wasi)
            @assert r isa ErrorException && r.msg == expected
            Core.println("width ", r.msg)
        end
    finally
        ccall((:ASN1_INTEGER_free, WIDTH_LIBCRYPTO), Cvoid, (Ptr{Cvoid},), a)
        ccall((:BN_free, WIDTH_LIBCRYPTO), Cvoid, (Ptr{Cvoid},), x)
        ccall((:BN_free, WIDTH_LIBCRYPTO), Cvoid, (Ptr{Cvoid},), y)
        ccall((:BIO_free, WIDTH_LIBCRYPTO), Cint, (Ptr{Cvoid},), b)
    end
    return width_regressions(compile)
end

function width_tier(f, args, compile, wasi)
    if wasi && compile
        tt = sig(f, args)
        if jf_tier(tt) != 2
            @assert jf_compile(tt) == STATUS_OK
        end
    end
end

function width_verify_tier(f, args, compile, wasi)
    if wasi
        @assert jf_tier(sig(f, args)) == (compile ? 2 : 0)
    end
end
