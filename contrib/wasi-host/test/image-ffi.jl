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

let minsize = linked_function("libdSFMT", "dsfmt_get_min_array_size"),
    id = linked_function("libdSFMT", "dsfmt_get_idstring")
    @assert ccall(minsize, Cint, ()) == 382
    @assert ccall(id, Ptr{UInt8}, ()) != C_NULL
end
Core.println("image FFI: dSFMT (", 8 * sizeof(Ptr{Cvoid}), "-bit pointers)")
