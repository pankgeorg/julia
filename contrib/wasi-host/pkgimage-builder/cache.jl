# This file is a part of Julia. License is MIT: https://julialang.org/license

empty!(Base.EXT_DORMITORY)
let pkg = Base.PkgId(Base.UUID(ARGS[1]), ARGS[2])
    spec = Base.locate_package_load_spec(pkg)
    @assert spec !== nothing && spec.julia_edition == (1, 13)
    Base.track_nested_precomp([pkg])
    Base.include_package_for_output(pkg, spec.path, spec.julia_edition, copy(DEPOT_PATH),
                                    copy(Base.DL_LOAD_PATH), copy(LOAD_PATH), nothing)
end
