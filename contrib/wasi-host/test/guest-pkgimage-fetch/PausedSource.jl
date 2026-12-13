# This file is a part of Julia. License is MIT: https://julialang.org/license

module PausedSource

function __init__()
    notify(Main.entered)
    wait(Main.resume)
    @assert !islocked(Base.require_lock)
    @assert Base.LOADING_CACHE[] === nothing
    @assert !haskey(Base.package_locks, Main.id)
end

end
