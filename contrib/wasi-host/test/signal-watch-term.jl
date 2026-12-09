# This file is a part of Julia. License is MIT: https://julialang.org/license

atexit() do status
    println("SIGTERM atexit status ", status)
end
s = Base.SignalCondition(Base.SIGTERM)
@assert ccall(:raise, Cint, (Cint,), Base.SIGTERM) == 0
wait(s)
error("an observed SIGTERM returned to the waiting task")
