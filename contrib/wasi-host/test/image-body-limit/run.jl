# This file is a part of Julia. License is MIT: https://julialang.org/license

# run.jl LARGE CONTROL [mixed]: calls the generated methods in a compiler-free
# command and checks their results. LARGE and CONTROL are compiled or
# interpreted: whether the method's unspecialized instance has code. With
# `mixed`, the image also holds inferred specializations of the large method
# and its caller for (Any, Int, Int, Int): the large one without code, the
# caller with code that calls it directly.
@assert ccall(:jl_get_LLVM_VERSION, UInt32, ()) == 0

const mixed = Core.ARGS[end] == "mixed"
const args = (Core.ARGS[end - 1 - mixed], Core.ARGS[end - mixed])

struct BlockError <: Exception
    block::Int
    r::Int
end

# Selects blocks, throws in some, collects garbage in others, and suspends the
# task in others, so the values compiled code keeps across calls and handlers
# must survive a full collection and a task switch.
const yields = Base.RefValue(0)

# Runs a new task, which switches back at once; the command has no scheduler.
function switch_away_and_back()
    ct = ccall(:jl_get_current_task, Ref{Task}, ())
    task = Core._task(() -> begin
        yields[] += 1
        ccall(:jl_set_next_task, Cvoid, (Any,), ct)
        ccall(:jl_switch, Cvoid, ())
    end, 0)
    ccall(:jl_set_next_task, Cvoid, (Any,), task)
    ccall(:jl_switch, Cvoid, ())
end

struct Blocks end
(::Blocks)(x::Int, k::Int) = (x + k) % 3 != 0
function (::Blocks)(r::Int, t::Tuple)
    k = t[1]
    k % 5 == 0 && throw(BlockError(k, r))
    if k % 17 == 0
        ccall(:jl_gc_collect, Cvoid, (Cint,), 1)
        Base.RefValue{Any}(Any[k, t])
    end
    k % 7 == 0 && switch_away_and_back()
    return r + k * t[2] + t[3] - t[4] + sizeof(t[5])
end
(::Blocks)(e::BlockError, k::Int) = (@assert e.block == k; e.r + 1000 * k)

# The result and the task switches of a method of `blocks` blocks of `kind`
# (generate.py: 0 try, 1 nested, 2 straight).
function expected(blocks, kind, x, a, b)
    r = 0
    switches = 0
    for k in 1:blocks
        kind == 2 || (x + k) % 3 != 0 || continue
        if k % 5 != 0
            switches += k % 7 == 0
            r = kind == 1 ? r + k + k * x + a - b + 5 : r + k * x + a - b + 5
        elseif kind == 0
            r = r + 1000 * k
        elseif kind == 1
            r = r + 1002 * k + (k % 3 == 0 ? 7 : 0)
        end
    end
    return r, switches
end

function fixture_method(name)
    method = Base.RefValue{Any}(nothing)
    Base.visit(Core.methodtable) do m
        m.module === Base && m.name === name && (method[] = m)
        return true
    end
    return method[]::Core.Method
end

function has_code(instance)
    ci = isdefined(instance, :cache) ? instance.cache : nothing
    return ci !== nothing && getfield(ci, :invoke, :monotonic) != C_NULL
end

function check(what, f, blocks, kind, offset)
    for (x, a, b) in ((7, 11, 2), (8, 1000003, 5))
        before = yields[]
        got = f(x, a, b)
        want, switches = expected(blocks, kind, x, a, b)
        Core.println("image-body-limit: ", what, (x, a, b), " = ", got, ", expected ", want + offset,
                     "; task switches ", yields[] - before, ", expected ", switches)
        @assert got == want + offset
        @assert yields[] - before == switches
    end
end

for (i, (name, count, kind)) in enumerate(((:body_limit_large, :body_limit_large_blocks, :body_limit_large_kind),
                                           (:body_limit_control, :body_limit_control_blocks, :body_limit_control_kind)))
    f = getfield(Base, name)
    blocks = getfield(Base, count)::Int
    kind = getfield(Base, kind)::Int
    compiled = has_code(ccall(:jl_get_unspecialized, Any, (Any,), fixture_method(name)))
    Core.println("image-body-limit: ", name, ": expected ", args[i], ", compiled = ", compiled)
    @assert compiled == (args[i] == "compiled")
    check(name, (x, a, b) -> f(Blocks(), x, a, b), blocks, kind, 0)
    Core.println("ok ", name, ": ", args[i], ", ", blocks, " blocks, results as expected")
end

if mixed
    large = Base.body_limit_large
    caller = Base.body_limit_caller
    specialization(f, m) = ccall(:jl_specializations_get_linfo, Any, (Any, Any, Any),
                                 fixture_method(m), Tuple{typeof(f), Any, Int, Int, Int}, Core.svec())
    large_code = has_code(specialization(large, :body_limit_large))
    caller_code = has_code(specialization(caller, :body_limit_caller))
    Core.println("image-body-limit: specializations for (Any, Int, Int, Int): body_limit_large compiled = ",
                 large_code, ", body_limit_caller compiled = ", caller_code)
    @assert !large_code && caller_code
    check(:body_limit_caller, (x, a, b) -> invoke(caller, Tuple{Any, Int, Int, Int}, Blocks(), x, a, b),
          Base.body_limit_large_blocks, Base.body_limit_large_kind, 1)
    Core.println("ok body_limit_caller: compiled, calls the specialization without code, results as expected")
end
