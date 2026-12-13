# This file is a part of Julia. License is MIT: https://julialang.org/license

module WorldExt

using WorldPkg, PCWeak
const initializations = Ref(0)
__init__() = (initializations[] += 1)
WorldPkg.hook(w::PCWeak.W) = w.v + 50

end
