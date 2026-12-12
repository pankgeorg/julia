#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license

set -euo pipefail
if [[ $# != 2 ]]; then
    echo "usage: $0 LEAN_PREFIX COMPILER_PREFIX" >&2
    exit 2
fi

here=$(cd "$(dirname "$0")" && pwd)
lean=$(realpath "$1")/bin/julia
compiler=$(realpath "$2")/bin/julia
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT

export http_proxy=http://127.0.0.1:9
export https_proxy=$http_proxy all_proxy=$http_proxy HTTP_PROXY=$http_proxy HTTPS_PROXY=$http_proxy ALL_PROXY=$http_proxy
export no_proxy=127.0.0.1,localhost NO_PROXY=127.0.0.1,localhost
export JULIA_PKG_OFFLINE=true JULIA_PKG_SERVER=$http_proxy JULIA_PKG_USE_CLI_GIT=false
export JULIA_PKG_PRECOMPILE_AUTO=1 JULIA_LOAD_PATH="@:@stdlib"

mkdir "$work/project" "$work/add"
cp -r "$here/packages/PCLeaf" "$work/PCLeaf"
git -C "$work/PCLeaf" init --quiet --template=
git -C "$work/PCLeaf" add Project.toml src
git -C "$work/PCLeaf" -c user.name='WASI fixture' -c user.email=fixture@localhost \
    commit --quiet --no-gpg-sign -m 'Add fixture package'
cat >"$work/project/Project.toml" <<'TOML'
[deps]
PCLeaf = "c35602ea-71de-4f12-9978-bb6b11c3406e"
TOML
cat >"$work/project/Manifest.toml" <<'TOML'
manifest_format = "2.0"

[[deps.PCLeaf]]
path = "../PCLeaf"
uuid = "c35602ea-71de-4f12-9978-bb6b11c3406e"
version = "0.1.0"
TOML

load='
    @assert Base.JLOptions().use_compiled_modules == 1
    @assert Base.JLOptions().use_pkgimages == 0
    @assert !Base.CacheFlags().use_pkgimages
    @assert !any(p -> p.name in ("Profile", "PCLeaf"), keys(Base.loaded_modules))
    start = time_ns()
    using Profile
    println("Profile load_ms=", (time_ns() - start) / 1e6)
    start = time_ns()
    using PCLeaf
    println("PCLeaf load_ms=", (time_ns() - start) / 1e6)
    @assert PCLeaf.sumsq(3) == 14
    for mod in (Profile, PCLeaf)
        path = Base.pkgorigins[Base.PkgId(mod)].cachepath
        @assert path !== nothing && isfile(path) && endswith(path, ".ji")
        @assert startswith(path, joinpath(only(DEPOT_PATH), "compiled") * "/")
        println("cache ", path, " bytes=", filesize(path))
    end
'

for mode in lean compiler; do
    julia=${!mode}
    export JULIA_DEPOT_PATH=$work/depot-$mode
    mkdir "$JULIA_DEPOT_PATH"
    for pass in cold warm; do
        echo "$mode $pass"
        "$julia" --startup-file=no --project="$work/project" -e "$load"
        find "$JULIA_DEPOT_PATH/compiled" -name '*.ji' -exec stat -c '%n %i %s %y' {} + |
            sort >"$work/$pass"
    done
    cmp "$work/cold" "$work/warm"
    if "$julia" --startup-file=no --pkgimages=yes -e 'println("evaluation ran")' >"$work/error" 2>&1; then
        echo "--pkgimages=yes unexpectedly succeeded" >&2
        exit 1
    fi
    cat "$work/error"
    grep -Fq -- '--pkgimages=yes is unsupported on WASI' "$work/error"
    if grep -Fq 'evaluation ran' "$work/error"; then
        exit 1
    fi
done

# Supply an empty local registry so Pkg has no default registry to download.
for action in precompile add; do
    export JULIA_DEPOT_PATH=$work/depot-$action
    mkdir -p "$JULIA_DEPOT_PATH/registries/Fixture"
    cat >"$JULIA_DEPOT_PATH/registries/Fixture/Registry.toml" <<'TOML'
name = "Fixture"
uuid = "520316c6-f414-4abc-b8db-a58e0d1ea67c"
repo = ""
[packages]
TOML
done

has_cache='
    @assert Pkg.OFFLINE_MODE[]
    id = Base.identify_package("PCLeaf")
    cache = only(Base.find_all_in_cache_path(id))
    @assert endswith(cache, ".ji") && isfile(cache)
    println("Pkg cache ", cache, " bytes=", filesize(cache))
'
echo 'compiler Pkg.precompile'
JULIA_DEPOT_PATH=$work/depot-precompile "$compiler" --startup-file=no --project="$work/project" \
    -e "using Pkg; Pkg.precompile(); $has_cache"
echo 'compiler Pkg.add'
JULIA_DEPOT_PATH=$work/depot-add "$compiler" --startup-file=no --project="$work/add" \
    -e "using Pkg; Pkg.add(path=only(ARGS)); $has_cache" "$work/PCLeaf"
