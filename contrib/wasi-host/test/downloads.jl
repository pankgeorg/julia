# This file is a part of Julia. License is MIT: https://julialang.org/license

using Downloads

function check_downloads(http, https, cert)
    mktempdir() do dir
        output = joinpath(dir, "download")
        payload = repeat("loopback\n", 1024)
        progress = Ref((0, 0))
        report(total, now) = (progress[] = (total, now); nothing)
        @assert Downloads.download(http * "/redirect", output; timeout=10, progress=report) == output
        @assert read(output, String) == payload
        @assert progress[] == (ncodeunits(payload), ncodeunits(payload))

        function check_error(code, url; timeout=10)
            caught = try
                Downloads.download(url, output; timeout)
                nothing
            catch e
                e
            end
            caught isa Downloads.RequestError || error("expected a curl error, got ", caught)
            @assert caught.code == code
        end

        check_error(28, http * "/stall"; timeout=0.25)
        check_error(60, https * "/body")
        withenv("JULIA_SSL_CA_ROOTS_PATH" => cert) do
            downloader = Downloads.Downloader(; grace=0)
            @assert Downloads.download(https * "/body", output; timeout=10, downloader) == output
            @assert read(output, String) == payload
        end
    end
    println("Downloads redirect, progress, timeout and certificate verification passed")
    println("HAS_SSH defined: ", isdefined(Downloads.Curl, :HAS_SSH))
end

check_downloads(ARGS...)
