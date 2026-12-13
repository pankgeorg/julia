# This file is a part of Julia. License is MIT: https://julialang.org/license

module MissingLib
value() = ccall((:value, "libmissing"), Cint, ())
end
