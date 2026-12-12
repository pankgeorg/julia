#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
set -euo pipefail

[[ $# == 1 ]] || { echo "usage: $0 PREFIX" >&2; exit 2; }
builder=$1/bin/julia-wasm-image
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
export JULIA_DEPOT_PATH=$work/depot
version=$(cat "$(dirname "$0")/../../VERSION")
uuid=10669e6f-a128-4c79-8d70-760d97edc041
tree=bd77924452e7c671c0692c950094c539aa716fe8
slug=$("${JULIA:-julia}" --startup-file=no -e 'print(Base.version_slug(Base.UUID(ARGS[1]), Base.SHA1(ARGS[2])))' "$uuid" "$tree")
pkg=$JULIA_DEPOT_PATH/packages/LocalExample/$slug
mkdir -p "$pkg/src" "$pkg/deps"
printf '[deps]\nLocalExample = "%s"\n' "$uuid" >"$work/Project.toml"
cat >"$work/Manifest.toml" <<EOF
julia_version = "$version"
manifest_format = "2.0"
[[deps.LocalExample]]
uuid = "$uuid"
git-tree-sha1 = "$tree"
EOF
echo 'error("do not run build scripts")' >"$pkg/deps/build.jl"
cat >"$pkg/src/LocalExample.jl" <<'EOF'
module LocalExample
f() = ccall((:f, "libmissing"), Cint, ())
g() = @ccall libother.g()::Cint
h() = ccall((:malloc, "libc"), Ptr{Cvoid}, (Csize_t,), 8)
end
EOF
echo '[[native_binary]]' >"$pkg/Artifacts.toml"
check() { "$builder" "$work" "$work/output" --check >"$work/log" 2>&1; }
check
for finding in deps/build.jl native_binary libmissing libother; do
    grep -F "$finding" "$work/log"
done
if grep -F libc "$work/log"; then exit 1; fi
[[ ! -e $work/output ]]
mv "$pkg" "$work/absent"
if check; then exit 1; fi
grep -F 'missing packages/LocalExample' "$work/log"
sed 's/^julia_version = .*/julia_version = "0.1.0"/' "$work/Manifest.toml" >"$work/wrong"
mv "$work/wrong" "$work/Manifest.toml"
if check; then exit 1; fi
grep -F 're-resolve' "$work/log"
