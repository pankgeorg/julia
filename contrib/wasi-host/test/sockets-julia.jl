# This file is a part of Julia. License is MIT: https://julialang.org/license

using Sockets

function echo(socket)
    try
        Sockets.quickack(socket, true)
        println(socket, readline(socket))
    finally
        close(socket)
    end
end

function check_echo(exchange, addr)
    server = listen(addr, 0)
    try
        host, port = getsockname(server)
        @assert host == addr
        exchange(server, host, port)
    finally
        close(server)
    end
end

function check_same_instance(server, host, port)
    @sync begin
        @async echo(accept(server))
        @async begin
            socket = connect(host, port)
            try
                @assert getpeername(socket) == (host, port)
                println(socket, "same instance")
                @assert readline(socket) == "same instance"
            finally
                close(socket)
            end
        end
    end
end

function check_child(server, host, port)
    julia = `$(Base.julia_cmd()) --startup-file=no`
    proc = run(`$julia $(@__FILE__) child $host $port`; wait=false)
    try
        socket = accept(server)
        try
            @assert getpeername(socket)[1] == host
            println(socket, "child instance")
            @assert readline(socket) == "child instance"
        finally
            close(socket)
        end
        @assert success(proc)
    finally
        process_running(proc) && kill(proc)
        wait(proc)
    end
end

if !isempty(ARGS) && first(ARGS) == "child"
    echo(connect(parse(IPAddr, ARGS[2]), parse(UInt16, ARGS[3])))
elseif ARGS == ["loopback"]
    check_echo(check_same_instance, ip"127.0.0.1")
    println("TCP task echo passed on 127.0.0.1")
else
    for host in (ip"127.0.0.1", ip"::1")
        check_echo(check_same_instance, host)
        check_echo(check_child, host)
        println("TCP task and child echo passed on ", host)
    end
end
