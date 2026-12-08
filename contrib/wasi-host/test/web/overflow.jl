# This file is a part of Julia. License is MIT: https://julialang.org/license
# Stack overflow in interpreted code, in the root and in a task: caught, and the session continues.
const D = Ref(0)
r(n) = (D[] = n; r(n + 1) + 1)
function attempt(where)
    D[] = 0
    try
        where == :root ? r(1) : fetch(@async r(1))
        println("no error?")
    catch e
        e isa TaskFailedException && (e = e.task.result)
        println(where, ": caught ", typeof(e), " at depth ", D[])
    end
end
attempt(:root); attempt(:task); attempt(:root)
deep(n) = n == 0 ? 0 : deep(n - 1) + 1
println("deep 300 = ", deep(300), "; in a task: ", fetch(@async deep(40)),
        "; in a 1 MiB task: ", fetch(schedule(Task(() -> deep(300), 1 << 20))))
st = try r(1) catch; stacktrace(catch_backtrace()) end
println("trace frames: ", length(st), " first: ", st[1], " last: ", st[end])
