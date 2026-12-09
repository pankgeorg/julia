# This file is a part of Julia. License is MIT: https://julialang.org/license

# The program of a WASI bootstrap stage producer (cli/wasm-image.mk):
#
#     collect.jl lowered
#     collect.jl kernel ROOTS
#     collect.jl compiler [BATCH]
#
# It loads collector.jl from its own directory and installs that stage's collector.

let program = Core.ARGS[1]
    p = ccall(:jl_string_ptr, Ptr{UInt8}, (Any,), program)
    n = Core.sizeof(program)
    while n > 0 && Core.Intrinsics.pointerref(p + (n - 1), 1, 1) != 0x2f
        n -= 1
    end
    dir = ccall(:jl_pchar_to_string, Any, (Ptr{UInt8}, Csize_t), p, n)::String
    Core.include(Main, Base.strcat(dir, "collector.jl"))
end

let args = String[]
    for i in 2:length(Core.ARGS)
        push!(args, Core.ARGS[i])
    end
    WasmImageCollect.install(args)
end
