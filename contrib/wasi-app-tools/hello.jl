# This file is a part of Julia. License is MIT: https://julialang.org/license

# A program for the WASI command entry (cli/wasm-image-main.c), compiled with --trim=safe.
# Base's start-up reaches code that trimming cannot keep; app builders replace it as below.
@eval Base begin
    reinit_stdio() = nothing
    init_active_project() = ACTIVE_PROJECT[] = nothing
    disable_library_threading() = nothing
    start_profile_listener() = nothing
    wait_forever() = while true; wait(); end
    JuliaSyntax.enable_in_core!() = nothing
    setfield!(typeof(print_to_string).name, :max_args, Int32(10), :monotonic)
end
@eval Base.CoreLogging @inline current_logger_for_env(std_level::LogLevel, group, _module) = nothing
isdefined(Base, :start_sigint_listener) && @eval Base start_sigint_listener() = nothing

# Base._atexit runs the registered hooks by dynamic calls, which trimming cannot keep; this
# program's exit hook is a typed function, so the check sees each run of Julia's exit hook.
# The runtime finds the hook through its binding, which a trimmed image keeps only while the
# program's code refers to it.
@eval Base _atexit(exitcode::Cint) = Main.at_exit(exitcode)
at_exit(exitcode::Cint) = Core.println("exit hook, status " * string(exitcode))
Base.Experimental.entrypoint(Base._atexit, (Cint,))
const exit_hook_binding = GlobalRef(Base, :_atexit)

# `throw` throws, `status N` returns N; otherwise the arguments are printed between bars.
function app_main(argc::Cint, argv::Ptr{Ptr{Cchar}})::Cint
    ccall(:jl_typeof, Any, (Any,), exit_hook_binding)
    args = String[unsafe_string(unsafe_load(argv, i)) for i in 2:argc]
    if !isempty(args) && args[1] == "throw"
        error("the program threw")
    elseif length(args) == 2 && args[1] == "status"
        return parse(Cint, args[2])
    end
    Core.println("Hello from a trimmed app, " * join(args, '|'))
    return Cint(0)
end
Base.Experimental.entrypoint(app_main, (Cint, Ptr{Ptr{Cchar}}))
Base._ccallable("julia_app_main", Cint, Tuple{typeof(app_main), Cint, Ptr{Ptr{Cchar}}})
