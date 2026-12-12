#!/usr/bin/env bash
# This file is a part of Julia. License is MIT: https://julialang.org/license
set -euo pipefail

[[ $# == 1 ]] || { echo "usage: $0 PREFIX" >&2; exit 2; }
builder=$1/bin/julia-wasm-image
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
export JULIA_DEPOT_PATH=$work/depot:
version=$(cat "$(dirname "$0")/../../VERSION")
uuid=10669e6f-a128-4c79-8d70-760d97edc041
pkg=$work/source
mkdir -p "$pkg/src" "$pkg/deps"
printf '[deps]\nLocalExample = "%s"\n' "$uuid" >"$work/Project.toml"
echo 'error("do not run build scripts")' >"$pkg/deps/build.jl"
cat >"$pkg/src/LocalExample.jl" <<'EOF'
module LocalExample
f() = ccall((:f, "libmissing"), Cint, ())
g() = @ccall libother.g()::Cint
h() = ccall((:malloc, "libc"), Ptr{Cvoid}, (Csize_t,), 8)
end
EOF
cat >"$pkg/Artifacts.toml" <<'EOF'
[[native_binary]]
arch = "aarch64"
os = "linux"
git-tree-sha1 = "bd77924452e7c671c0692c950094c539aa716fe8"
EOF
read -r tree slug < <("${JULIA:-julia}" --startup-file=no --project=@stdlib -e '
    using Pkg
    tree = Base.SHA1(Pkg.GitTools.tree_hash(ARGS[1]))
    println(tree, " ", Base.version_slug(Base.UUID(ARGS[2]), tree))' "$pkg" "$uuid")
mkdir -p "$work/depot/packages/LocalExample"
mv "$pkg" "$work/depot/packages/LocalExample/$slug"
pkg=$work/depot/packages/LocalExample/$slug
cat >"$work/Manifest.toml" <<EOF
julia_version = "$version"
manifest_format = "2.0"
[[deps.LocalExample]]
uuid = "$uuid"
git-tree-sha1 = "$tree"
EOF
check() { "$builder" "$work" "$work/output" --check "$@" >"$work/log" 2>&1; }
if check; then exit 1; fi
grep -F 'unsupported artifact native_binary' "$work/log"
check --allow-adapted
grep -F 'UNVERIFIED' "$work/log"
for finding in deps/build.jl native_binary libmissing libother; do
    grep -F "$finding" "$work/log"
done
if grep -F libc "$work/log"; then exit 1; fi
[[ ! -e $work/output ]]
cp "$work/Manifest.toml" "$work/saved"
echo 'deps = ["Absent"]' >>"$work/Manifest.toml"
if check; then exit 1; fi
grep -F Absent "$work/log"
cp "$work/saved" "$work/Manifest.toml"
cat >>"$work/Manifest.toml" <<'EOF'
[[deps.Downloads]]
uuid = "f43a241f-c20a-4ad4-852c-f6b1247861c6"
version = "1.6.0"
EOF
if check; then exit 1; fi
grep -F 'Downloads: manifest pins 1.6.0' "$work/log"
mv "$work/saved" "$work/Manifest.toml"
touch "$pkg/changed"
if check; then exit 1; fi
grep -F 'tree hash mismatch' "$work/log"
mv "$pkg" "$work/absent"
if check; then exit 1; fi
grep -F 'missing packages/LocalExample' "$work/log"
sed 's/^julia_version = .*/julia_version = "0.1.0"/' "$work/Manifest.toml" >"$work/wrong"
mv "$work/wrong" "$work/Manifest.toml"
if check; then exit 1; fi
grep -F 're-resolve' "$work/log"
