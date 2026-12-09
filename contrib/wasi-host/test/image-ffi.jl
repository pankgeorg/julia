# This file is a part of Julia. License is MIT: https://julialang.org/license

function linked_function(library, name)
    handle = ccall(:jl_load_dynamic_library, Ptr{Cvoid}, (Ptr{UInt8}, Cuint, Cint), library, 0, 1)
    address = Base.RefValue{Ptr{Cvoid}}(C_NULL)
    @assert ccall(:jl_dlsym, Cint, (Ptr{Cvoid}, Ptr{UInt8}, Ptr{Ptr{Cvoid}}, Cint, Cint),
        handle, name, address, 1, 0) == 1
    @assert address[] != C_NULL
    return address[]
end

let arch = "x86_64", cpu = "haswell"
    nbytes = ccall(cglobal(:jl_cpufeatures_cross_nbytes), Csize_t, (Ptr{UInt8},), arch)
    @assert nbytes > 0
    buf = Vector{UInt8}(undef, nbytes)
    @assert ccall(cglobal(:jl_cpufeatures_cross_lookup), Csize_t,
        (Ptr{UInt8}, Ptr{UInt8}, Ptr{UInt8}, Csize_t), arch, cpu, buf, nbytes) == nbytes
    @assert ccall(cglobal(:jl_cpufeatures_cross_num_features), Cuint, (Ptr{UInt8},), arch) > 0
    @assert ccall(cglobal(:jl_cpufeatures_cross_feature_name), Ptr{UInt8},
        (Ptr{UInt8}, Cuint), arch, 0) != C_NULL
    @assert ccall(cglobal(:jl_cpufeatures_cross_feature_bit), Cint, (Ptr{UInt8}, Cuint), arch, 0) >= 0
    nbytes = ccall(cglobal(:jl_cpufeatures_nbytes), Csize_t, ())
    @assert nbytes > 0
    ccall(cglobal(:jl_cpufeatures_host), Cvoid, (Ptr{UInt8}, Csize_t), Vector{UInt8}(undef, nbytes), nbytes)
end
Core.println("image FFI: CPUID")

let gmp = "libgmp", mpfr = "libmpfr"
    storage = ccall(:malloc, Ptr{Cvoid}, (Csize_t,), 64)
    @assert storage != C_NULL
    try
        init = linked_function(gmp, "__gmpz_init_set_ui")
        add = linked_function(gmp, Base.strcat("__gmpz_", "add"))
        get = linked_function(gmp, "__gmpz_get_ui")
        clear = linked_function(gmp, "__gmpz_clear")
        ccall(init, Cvoid, (Ptr{Cvoid}, Culong), storage, 21)
        ccall(add, Cvoid, (Ptr{Cvoid}, Ptr{Cvoid}, Ptr{Cvoid}), storage, storage, storage)
        @assert ccall(get, Culong, (Ptr{Cvoid},), storage) == 42
        ccall(clear, Cvoid, (Ptr{Cvoid},), storage)

        init = linked_function(mpfr, "mpfr_init2")
        set = linked_function(mpfr, "mpfr_set_d")
        mul = linked_function(mpfr, Base.strcat("mpfr_", "mul_ui"))
        get = linked_function(mpfr, "mpfr_get_d")
        clear = linked_function(mpfr, "mpfr_clear")
        ccall(init, Cvoid, (Ptr{Cvoid}, Clong), storage, 53)
        @assert ccall(set, Cint, (Ptr{Cvoid}, Cdouble, Cint), storage, 21.0, 0) == 0
        @assert ccall(mul, Cint, (Ptr{Cvoid}, Ptr{Cvoid}, Culong, Cint), storage, storage, 2, 0) == 0
        @assert ccall(get, Cdouble, (Ptr{Cvoid}, Cint), storage, 0) == 42.0
        ccall(clear, Cvoid, (Ptr{Cvoid},), storage)
    finally
        ccall(:free, Cvoid, (Ptr{Cvoid},), storage)
    end
end
Core.println("image FFI: dynamic GMP and MPFR names")

let env = cglobal((:environ, :libc), Ptr{Ptr{UInt8}})
    @assert env != C_NULL
    @assert unsafe_load(env) != C_NULL
    @assert unsafe_load(unsafe_load(env)) != C_NULL
end
let name = Vector{UInt8}(undef, 256)
    @assert ccall(cglobal(:gethostname), Cint, (Ptr{UInt8}, Csize_t), name, length(name)) == 0
    @assert name[1] != 0
end
Core.println("image FFI: environ and weak gethostname")

let lib = "libdSFMT"
    minsize = linked_function(lib, "dsfmt_get_min_array_size")
    id = linked_function(lib, "dsfmt_get_idstring")
    init = linked_function(lib, "dsfmt_init_gen_rand")
    init_array = linked_function(lib, "dsfmt_init_by_array")
    init_global = linked_function(lib, "dsfmt_gv_init_by_array")
    close_open = linked_function(lib, "dsfmt_fill_array_close_open")
    close1_open2 = linked_function(lib, "dsfmt_fill_array_close1_open2")
    copy = linked_function("libc", "memcpy")
    n = Int(ccall(minsize, Cint, ()))
    @assert n == 382
    @assert ccall(id, Ptr{UInt8}, ()) != C_NULL
    state_bytes = (n + 2) * sizeof(UInt64) + 2 * sizeof(Int32)
    sample_offset = (state_bytes + 15) & -16
    storage = ccall(:malloc, Ptr{Cvoid}, (Csize_t,), 15 + sample_offset + n * sizeof(Float64))
    @assert storage != C_NULL
    try
        state = Ptr{Cvoid}((UInt(storage) + UInt(15)) & ~UInt(15))
        sample = Ptr{Float64}(UInt(state) + UInt(sample_offset))
        seed = UInt32[123, 456]
        key = Ptr{UInt32}(sample)
        @assert ccall(copy, Ptr{Cvoid}, (Ptr{Cvoid}, Ptr{Cvoid}, Csize_t), key, seed, 2 * sizeof(UInt32)) == key
        ccall(init_global, Cvoid, (Ptr{UInt32}, Cint), key, 2)
        ccall(init_array, Cvoid, (Ptr{Cvoid}, Ptr{UInt32}, Cint), state, key, 2)
        ccall(close_open, Cvoid, (Ptr{Cvoid}, Ptr{Float64}, Int), state, sample, n)
        for i in 1:n
            @assert 0.0 <= unsafe_load(sample, i) < 1.0
        end
        ccall(init, Cvoid, (Ptr{Cvoid}, UInt32), state, seed[1])
        ccall(close1_open2, Cvoid, (Ptr{Cvoid}, Ptr{Float64}, Int), state, sample, n)
        for i in 1:n
            @assert 1.0 <= unsafe_load(sample, i) < 2.0
        end
    finally
        ccall(:free, Cvoid, (Ptr{Cvoid},), storage)
    end
end
Core.println("image FFI: dSFMT (", 8 * sizeof(Ptr{Cvoid}), "-bit pointers)")
