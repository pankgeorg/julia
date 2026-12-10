# This file is a part of Julia. License is MIT: https://julialang.org/license

module PCMidWeakExt

using PCMid, PCWeak

PCMid.weakhook(w::PCWeak.W) = "extension " * string(w.v)

end
