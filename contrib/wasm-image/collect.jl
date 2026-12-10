# This file is a part of Julia. License is MIT: https://julialang.org/license

# The program of a WASI bootstrap stage producer (cli/wasm-image.mk):
#
#     collect.jl lowered
#     collect.jl kernel ROOTS
#     collect.jl compiler [BATCH]
#     collect.jl base ROOTS BATCH SETTINGS PROGRAM [ARGUMENTS...]
#
# It loads collector.jl from its own directory, and base.jl for the base stage, and installs that
# stage's collector. The base stage first runs Base's image program PROGRAM (base/sysimg.jl) with
# its ARGUMENTS, after loading the build settings file SETTINGS into Base.BuildSettings.

const COLLECT_DIR = let program = Core.ARGS[1]
    p = ccall(:jl_string_ptr, Ptr{UInt8}, (Any,), program)
    n = Core.sizeof(program)
    while n > 0 && Core.Intrinsics.pointerref(p + (n - 1), 1, 1) != 0x2f
        n -= 1
    end
    ccall(:jl_pchar_to_string, Any, (Ptr{UInt8}, Csize_t), p, n)::String
end

Core.include(Main, Base.strcat(COLLECT_DIR, "collector.jl"))

if length(Core.ARGS) >= 2 && Core.ARGS[2] === "base"
    Core.include(WasmImageCollect, Base.strcat(COLLECT_DIR, "base.jl"))
    Core.include(WasmImageCollect, Base.strcat(COLLECT_DIR, "held.jl"))
end

let args = String[]
    for i in 2:length(Core.ARGS)
        push!(args, Core.ARGS[i])
    end
    WasmImageCollect.install(args)
end
