# This file is a part of Julia. License is MIT: https://julialang.org/license

for m in Base.loaded_modules_array()
    id = Base.PkgId(m)
    uuid = id.uuid === nothing ? repeat("0", 32) : replace(string(id.uuid), "-" => "")
    println(id.name, ' ', uuid, ' ', string(Base.module_build_id(m); base=16, pad=32))
end
