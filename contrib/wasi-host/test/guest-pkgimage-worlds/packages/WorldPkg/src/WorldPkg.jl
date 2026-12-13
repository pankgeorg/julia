# This file is a part of Julia. License is MIT: https://julialang.org/license

module WorldPkg

using WorldDep

const initializations = Ref(0)
__init__() = (initializations[] += 1)
hook(x) = 0

caller(x::Int) = WorldDep.work(WorldDep.work(x)) + 1
const cell = Ref(20)
@eval rooted(x::Int) = x + getfield($cell, :x)
@generated generated(x::Int) = :(x + 30)
const other = Ref(40)
@eval aliased(x::Int) = x + getfield($other, :x)
push!(which(aliased, (Int,)).roots, other)
const outside = Ref(60)
unresolved(x::Int) = x + getfield(outside, :x)

for f in (caller, rooted, generated, aliased, unresolved)
    precompile(f, (Int,))
end

end
