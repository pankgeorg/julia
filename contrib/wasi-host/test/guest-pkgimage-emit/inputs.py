#!/usr/bin/env python3
# This file is a part of Julia. License is MIT: https://julialang.org/license

"""Local release and request inputs for the single-package fixture."""

import hashlib
import json
import mmap
from pathlib import Path
import runpy
import sys

here = Path(__file__).resolve().parent
tree = here.parents[3]
split = runpy.run_path(str(tree / "contrib/wasm-split-data.py"))
exe, build, cache, package = map(Path, sys.argv[1:])
link = build / "cli/wasm-release"


def digest(*files):
    h = hashlib.sha256()
    for path in files:
        h.update(path.read_bytes())
    return h.hexdigest()


def git_object(kind, data):
    return hashlib.sha1(kind + b" " + str(len(data)).encode() + b"\0" + data).digest()


def git_tree(directory):
    entries = []
    for path in sorted(directory.iterdir()):
        if path.is_dir():
            mode, value = b"40000", git_tree(path)
        else:
            mode = b"100755" if path.stat().st_mode & 0o111 else b"100644"
            value = git_object(b"blob", path.read_bytes())
        entries.append(mode + b" " + path.name.encode() + b"\0" + value)
    return git_object(b"tree", b"".join(entries))


with Path(str(exe) + ".wasm").open("rb") as file, mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ) as data:
    sections, _, extents, _ = split["read_module"](data, False)
    code = dict(length=len(data), sha256=hashlib.sha256(data).hexdigest())
    active = hashlib.sha256()
    for _, length, start in extents:
        active.update(memoryview(data)[start:start + length])
    image = dict(length=sum(length for _, length, _ in extents), sha256=active.hexdigest())
    features = set()
    for start, end in sections:
        if data[start] == 0:
            reader = split["Reader"](data, start + 1, end)
            reader.leb()
            if reader.name() == b"target_features":
                for _ in range(reader.leb()):
                    prefix, name = reader.byte(), reader.name()
                    if prefix == ord("+"):
                        features.add(name.decode())
                reader.finish()

raw = cache.read_bytes()
bits = raw[12] * 8
os, arch, version, gc, suffix = raw[13:].split(b"\0", 4)
branch, commit, _ = suffix[4:].split(b"\0", 2)
abi = dict(version=int.from_bytes(raw[8:10], "little"), os=os.decode(), arch=arch.decode(),
           juliaVersion=version.decode(), gc=gc.decode(), branch=branch.decode(), commit=commit.decode())
modules = [dict(name=name, uuid=uuid, buildId=build) for name, uuid, build in
           (line.split() for line in Path("modules.txt").read_text().splitlines())]
adapter = digest(link / "adapters.c", link / "libraries.c")
libraries = [dict(name=p.stem, product=digest(p), adapter=adapter)
             for p in sorted((build / "usr/lib").glob("lib*.a")) if not p.name.startswith("libjulia")]
src = tree / "src"
release = dict(variant="jit", code=code, imageData=image, split=None,
               systemModules=sorted(modules, key=lambda x: (x["uuid"], x["name"])),
               julia="1eaa2a1bb5a304a54f0d28704fe9af6eadc8cbf9", jiAbi=abi,
               target=dict(pointerBits=bits, tableBits=bits), triple=f"{arch.decode()}-unknown-wasip1",
               cpu="generic", features=sorted(features), eh="exnref", sjlj=True,
               layout=digest(link / "runtime-layout.txt"),
               frameAbi=digest(src / "wasm-frames.cpp", src / "task.c", src / "codegen.cpp"),
               identityAbi=hashlib.sha256(b"julia-wasm-ci-v1").hexdigest(),
               libraries=libraries, installerVersion=1, formatVersion=1, symbolMapVersion=1)
entry = package / "src" / (package.name + ".jl")
request = dict(workload=digest(entry), compiler=digest(build / "usr/lib/libjulia-codegen.a"),
               llvm=digest(tree / "deps/llvm.version"), recipe=digest(here.parents[1] / "pkgimage-emit.mjs"))
print(json.dumps(dict(release=release, request=request, tree=git_tree(package).hex(),
                      source=digest(package / "Project.toml", entry))))
