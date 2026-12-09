# This file is a part of Julia. License is MIT: https://julialang.org/license

# The Julia frames of a backtrace, as Base.StackTraces.stacktrace gives them, for the seed,
# which has no stacktraces.jl: the same lookups (jl_lookup_code_address, the CodeInstance's
# DebugInfo and its inlining edges, jl_cdi_firstxy) and the same frame order, keeping only
# (function, file, line, inlined).

function eh_method_name(m)
    m isa Core.MethodInstance && (m = m.def)
    m isa Method && (m = m.name)
    m isa Module && return Symbol("top-level scope")
    m isa Symbol && return m
    return Symbol("")
end
function eh_debuginfo_file(di::Core.DebugInfo)
    while di.linetable isa Core.DebugInfo
        di = di.linetable
    end
    def = di.def
    def isa Core.MethodInstance && (def = def.def)
    def isa Method && (def = def.file)
    return def isa Symbol ? def : Symbol("<unknown>")
end
eh_line(di::Core.DebugInfo, pc::Integer) = Int(ccall(:jl_cdi_firstxy, NTuple{2, Int32}, (Any, Int32), di, pc)[1])

function eh_linetable_frames!(frames, di::Core.DebugInfo, pc::Int)
    lt, ltpc = Base.Compiler.prev_debuginfo(di, pc)
    if lt isa Core.DebugInfo
        eh_linetable_frames!(frames, lt, ltpc)
        edi, epc = Base.Compiler.edge_debuginfo(lt, ltpc)
        edi !== nothing && eh_di_frames!(frames, edi, epc)
    end
    nothing
end
function eh_di_frames!(frames, di::Core.DebugInfo, pc::Int)
    name = di.def isa Symbol ? Symbol("macro expansion") : eh_method_name(di.def)
    push!(frames, (name, eh_debuginfo_file(di), eh_line(di, pc), !isempty(frames)))
    eh_linetable_frames!(frames, di, pc)
    edi, epc = Base.Compiler.edge_debuginfo(di, pc)
    edi !== nothing && eh_di_frames!(frames, edi, epc)
    nothing
end

# A compiled frame (StackTraces.lookup(::Ptr{Cvoid})): C frames are left out.
function eh_lookup(pointer::Ptr{Cvoid})
    found = ccall(:jl_lookup_code_address, Any, (Ptr{Cvoid}, Cint), pointer, false)::Core.SimpleVector
    isempty(found) && return Any[]
    last = found[length(found)]
    last[5]::Bool && return Any[]
    pc = last[7]::Int
    di = last[4] isa Core.CodeInstance ? last[4].debuginfo : nothing
    if pc <= 0 || !(di isa Core.DebugInfo)
        return Any[(f[1]::Symbol, f[2]::Symbol, f[3]::Int, f[6]::Bool) for f in found]
    end
    frames = Any[]
    eh_di_frames!(frames, di, pc)
    return reverse!(frames)
end
# An interpreted frame (StackTraces.lookup(::Base.InterpreterIP)).
function eh_lookup(ip::Base.InterpreterIP)
    code = ip.code
    pc = max(Int(ip.stmt) + 1, 0)
    code === nothing && return Any[(Symbol("top-level scope"), Symbol(""), 0, false)]
    if code isa Core.MethodInstance && code.def isa Method
        func = code.def.name
        codeinfo = code.def.source
    elseif code isa Core.CodeInstance
        def = code.def isa Core.ABIOverride ? code.def.def : code.def
        meth = def.def
        func = meth isa Method ? meth.name : Symbol("top-level scope")
        codeinfo = code.inferred::Core.CodeInfo
    else
        func = Symbol("top-level scope")
        codeinfo = code::Core.CodeInfo
    end
    di = codeinfo.debuginfo
    line = pc > 0 ? eh_line(di, pc) : Int(ccall(:jl_cdi_firstline_all, Int32, (Any,), di))
    frames = Any[(func, eh_debuginfo_file(di), line, false)]
    edi, epc = Base.Compiler.edge_debuginfo(di, pc)
    edi !== nothing && eh_di_frames!(frames, edi, epc)
    return reverse!(frames)
end

# (function, file, line, inlined) of each Julia frame of a trace, innermost first.
function eh_frames(bt)
    frames = Any[]
    for ip in bt
        for f in eh_lookup(ip)
            push!(frames, f)
        end
    end
    return frames
end

eh_method(@nospecialize f) = ccall(:jl_gf_invoke_lookup, Any, (Any, Any, UInt),
    Tuple{typeof(f), Int}, nothing, ccall(:jl_get_world_counter, UInt, ()))::Method
function eh_frame_ok(fr, @nospecialize(f), offset::Int, inlined::Bool=false)
    m = eh_method(f)
    return fr[1] === m.name && fr[2] === m.file && fr[3] == m.line + offset && fr[4] == inlined
end
function eh_show(frames)
    i = 0
    for fr in frames
        i += 1
        Core.println("    [", i, "] ", fr[1], " at ", fr[2], ":", fr[3], fr[4] ? " [inlined]" : "")
    end
end
