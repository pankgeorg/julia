# This file is a part of Julia. License is MIT: https://julialang.org/license
# How deep a task of a given stack size can go, one line per attempt:
#   depth.jl KIND SIZE [N...]   SIZE root (or 0) runs on the root task, default on a task without
#                               a stack size, a number on a task of that stack size
# KIND interpreted: recursion of interpreted code until StackOverflowError
#      compiled:    copy(::Expr) (compiled in the image) of an expression nested N deep
#      inference:   Base.return_types of a chain of N calls
#      parse:       Meta.parse, then Meta.lower, of N nested parentheses and N nested calls
#      lower:       Meta.lower of N nested calls built without the parser
# Attempts run in increasing N; a failure the instance cannot survive ends the output.

say(x...) = (println(x...); flush(stdout))

function on_stack(f, size)
    size == 0 && return f()
    t = size < 0 ? Task(f) : Task(f, size)
    schedule(t)
    return fetch(t)
end

function attempt(f)
    try
        return string(f())
    catch err
        return string("error ", typeof(err))
    end
end

const D = Ref(0)
r(n) = (D[] = n; r(n + 1) + 1)

function nest(N)
    e = :x
    for _ in 1:N
        e = Expr(:call, :f, e)
    end
    return e
end

function chain(N, tag)
    m = Module()
    Core.eval(m, :($(Symbol(:c, tag, :_, N))(x) = x))
    for i in N-1:-1:1
        Core.eval(m, :($(Symbol(:c, tag, :_, i))(x) = $(Symbol(:c, tag, :_, i + 1))(x) + 1))
    end
    return getglobal(m, Symbol(:c, tag, :_, 1))
end

function main(kind, size, Ns)
    if kind == "interpreted"
        on_stack(size) do
            D[] = 0
            say("interpreted size=", size, " ", attempt(() -> r(1)), " depth=", D[])
        end
    elseif kind == "compiled"
        for N in Ns
            e = nest(N)
            say("compiled size=", size, " N=", N, " ", on_stack(() -> attempt(() -> copy(e) == e), size))
        end
    elseif kind == "inference"
        for (k, N) in enumerate(Ns)
            f = chain(N, k)
            say("inference size=", size, " N=", N, " ",
                on_stack(() -> attempt(() -> only(Base.return_types(f, (Int,)))), size))
        end
    elseif kind == "parse"
        for N in Ns
            for (what, s) in (("parens", "("^N * "1" * ")"^N), ("calls", "f("^N * "1" * ")"^N))
                ex = on_stack(() -> try Meta.parse(s) catch err; err end, size)
                say("parse size=", size, " N=", N, " ", what, " ",
                    ex isa Exception ? string("error ", typeof(ex)) : "ok")
                ex isa Exception && continue
                say("lower size=", size, " N=", N, " ", what, " ",
                    on_stack(() -> attempt(() -> typeof(Meta.lower(Main, ex))), size))
            end
        end
    elseif kind == "lower"
        for N in Ns
            ex = Expr(:block, nest(N))
            say("lower size=", size, " N=", N, " built ",
                on_stack(() -> attempt(() -> typeof(Meta.lower(Main, ex))), size))
        end
    else
        error("unknown kind")
    end
end

size = ARGS[2] == "root" ? 0 : ARGS[2] == "default" ? -1 : parse(Int, ARGS[2])
main(ARGS[1], size, map(a -> parse(Int, a), ARGS[3:end]))
