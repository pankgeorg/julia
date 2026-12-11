# What the module sees of each host service, one line each:
#   SERVICE name: result
# On the web platform (web.mjs) some answers are synthetic: CPU time is the
# time since the module started, free memory is total memory (itself
# navigator.deviceMemory, else 4 GiB), the load average is zero, the file
# system's capacity is twice what it holds (at least 2^18 blocks of 4 KiB),
# and fsync returns without making anything outlast the page.
using Sockets, Random
show_result(name, f) = println("SERVICE ", name, ": ", try
        r = f()
        "returns " * repr(r)
    catch e
        "throws " * sprint(showerror, e)
    end)
show_result("time() vs ENV clock", () -> (round(time(); digits = 0) > 1.7e9))
show_result("time_ns resolution (ns, min nonzero step of 1000 reads)", () -> begin
    m = typemax(UInt64); a = time_ns()
    for _ in 1:1000; b = time_ns(); b > a && (m = min(m, b - a)); a = b; end
    Int(m)
end)
show_result("rand(RandomDevice(), UInt64) != 0", () -> rand(Random.RandomDevice(), UInt64) != 0)
show_result("ARGS", () -> ARGS)
show_result("ENV[\"HOME\"]", () -> ENV["HOME"])
show_result("Sys.CPU_THREADS", () -> Sys.CPU_THREADS)
show_result("Sys.total_memory() / 2^30", () -> Sys.total_memory() / 2^30)
show_result("gethostname()", () -> gethostname())
show_result("getpid()", () -> getpid())
show_result("Libc.getpid via uv", () -> ccall(:uv_os_getpid, Cint, ()))
show_result("Sys.uptime() > 0", () -> Sys.uptime() > 0)
show_result("Sys.loadavg()", () -> Sys.loadavg())
show_result("getipaddrs()", () -> getipaddrs())
show_result("getaddrinfo(\"localhost\")", () -> getaddrinfo("localhost"))
show_result("getaddrinfo(\"127.0.0.1\")", () -> getaddrinfo("127.0.0.1"))
show_result("getaddrinfo(\"example.org\")", () -> getaddrinfo("example.org"))
show_result("getnameinfo(ip\"127.0.0.1\")", () -> getnameinfo(ip"127.0.0.1"))
for name in ["1:2:3", "12345::1", "256.1.1.1", ":::", "1::2::3", "::ffff:1.2.3.4", "fe80::1%eth0"]
    show_result("getaddrinfo($(repr(name)))", () -> getaddrinfo(name))
end
show_result("connect(\"127.0.0.1\", 80)", () -> connect(ip"127.0.0.1", 80))
show_result("connect(\"192.0.2.1\", 80)", () -> connect(ip"192.0.2.1", 80))
show_result("loopback echo", () -> begin
    server = listen(ip"127.0.0.1", 0)
    port = getsockname(server)[2]
    echo = @async (c = accept(server); write(c, readline(c) * "!\n"); close(c))
    c = connect(ip"127.0.0.1", port)
    println(c, "ping")
    r = readline(c)
    close(c); wait(echo); close(server)
    r
end)
show_result("listen(8080)", () -> (s = listen(8080); close(s); "listened"))
show_result("UDPSocket() bind", () -> bind(UDPSocket(), ip"127.0.0.1", 0))
show_result("listen(local socket)", () -> listen(joinpath(tempdir(), "sock")))
show_result("run(`true`)", () -> run(`true`))
show_result("read(Base.julia_cmd() -e 1)", () -> read(`$(Base.julia_cmd()) -e 'print(1)'`, String))
show_result("ccall kill(getpid(), 0)", () -> ccall(:uv_kill, Cint, (Cint, Cint), getpid(), 0))
show_result("ccall kill(1234, 15)", () -> ccall(:uv_kill, Cint, (Cint, Cint), 1234, 15))
using FileWatching
show_result("watch_file", () -> (p = tempname(); write(p, "x"); @async (sleep(0.2); write(p, "y")); watch_file(p, 2)))
show_result("displaysize(stdout)", () -> displaysize(stdout))
show_result("isatty(stdout)", () -> stdout isa Base.TTY)
show_result("stat(\"/julia/share/julia\").mode", () -> string(stat("/julia/share/julia").mode; base = 8))
show_result("chmod/stat round trip", () -> (p = tempname(); touch(p); chmod(p, 0o600); string(filemode(p) & 0o777; base = 8)))
show_result("symlink + readlink", () -> (p = tempname(); symlink("/julia/share", p); readlink(p)))
show_result("diskstat(\"/\").total > 0", () -> Base.Filesystem.diskstat("/").total > 0)
println("SERVICES DONE")
