# This file is a part of Julia. License is MIT: https://julialang.org/license

cachedir = joinpath(only(DEPOT_PATH), "compiled")
@assert !ispath(cachedir)
@assert !any(pkg -> pkg.name == "Profile", keys(Base.loaded_modules))
started = time_ns()
using Profile
elapsed_ms = (time_ns() - started) / 1e6
@assert Base.JLOptions().use_compiled_modules == 2
@assert Base.pkgorigins[Base.PkgId(Profile)].cachepath === nothing
@assert !ispath(cachedir)
println("COLD IMPORT OK (Profile in ", round(elapsed_ms; digits=2), " ms)")
