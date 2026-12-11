#!/usr/bin/env python3
# This file is a part of Julia. License is MIT: https://julialang.org/license

"""Write a content-addressed package server fixture, including two registry revisions."""

import argparse
import gzip
import hashlib
import io
from pathlib import Path
import tarfile


REGISTRY = "7a1b8c1e-1111-4a2b-9c3d-0000000000ff"
PACKAGES = {
    "BrowserLeaf": "7a1b8c1e-1111-4a2b-9c3d-000000000001",
    "BrowserArtifact": "7a1b8c1e-1111-4a2b-9c3d-000000000002",
    "BrowserUnmirrored": "7a1b8c1e-1111-4a2b-9c3d-000000000003",
}


def git_hash(kind, data):
    return hashlib.sha1(f"{kind} {len(data)}\0".encode() + data).digest()


def tree_hash(files):
    nodes = {}
    for path, data in files.items():
        name, sep, rest = path.partition("/")
        if sep:
            nodes.setdefault(name, {})[rest] = data
        else:
            nodes[name] = data.encode()
    records = []
    for name in sorted(nodes, key=lambda n: n + ("/" if isinstance(nodes[n], dict) else "")):
        data = nodes[name]
        if isinstance(data, dict):
            mode, digest = "40000", tree_hash(data)
        else:
            mode, digest = "100644", git_hash("blob", data)
        records.append(f"{mode} {name}\0".encode() + digest)
    return git_hash("tree", b"".join(records))


def archive(root, route, files, filename=None):
    digest = tree_hash(files).hex()
    target = root / route / (filename or digest)
    target.parent.mkdir(parents=True, exist_ok=True)
    with target.open("wb") as stream, gzip.GzipFile(fileobj=stream, filename="", mode="wb", mtime=0) as zipped, \
            tarfile.open(fileobj=zipped, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        for path, text in sorted(files.items()):
            data = text.encode()
            info = tarfile.TarInfo(path)
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
    return digest


def build(root):
    root.mkdir(parents=True, exist_ok=True)
    artifact = archive(root, "artifact", {"message.txt": "from an artifact\n"})
    artifact_sha = hashlib.sha256((root / "artifact" / artifact).read_bytes()).hexdigest()
    fallback = archive(root, "", {"message.txt": "from an unmirrored artifact\n"}, "unmirrored.tar.gz")
    fallback_sha = hashlib.sha256((root / "unmirrored.tar.gz").read_bytes()).hexdigest()
    registry = {}
    entries = []
    for name, uuid in PACKAGES.items():
        directory = f"{name[0]}/{name}"
        entries.append(f'{uuid} = {{ name = "{name}", path = "{directory}" }}\n')
        # Package-server misses cannot fall through to a public Git host.
        repo = f"http://127.0.0.1:9/{name}.git"
        registry[f"{directory}/Package.toml"] = f'name = "{name}"\nuuid = "{uuid}"\nrepo = "{repo}"\n'
        versions = []
        for version in ("0.1.0", "0.2.0"):
            files = {
                "Project.toml": f'name = "{name}"\nuuid = "{uuid}"\nversion = "{version}"\n',
                f"src/{name}.jl": f'module {name}\nversion() = v"{version}"\nend\n',
            }
            if name == "BrowserArtifact":
                files["Artifacts.toml"] = (
                    f'[payload]\ngit-tree-sha1 = "{artifact}"\n'
                    f'[[payload.download]]\nurl = "http://127.0.0.1:9/mirrored.tar.gz"\n'
                    f'sha256 = "{artifact_sha}"\n'
                )
            if name == "BrowserUnmirrored":
                files["Artifacts.toml"] = (
                    f'[payload]\ngit-tree-sha1 = "{fallback}"\n'
                    f'[[payload.download]]\nurl = "https://example.invalid/unmirrored.tar.gz"\n'
                    f'sha256 = "{fallback_sha}"\n'
                )
            package = archive(root, f"package/{uuid}", files)
            versions.append(f'["{version}"]\ngit-tree-sha1 = "{package}"\n')
        registry[f"{directory}/Versions.toml"] = "\n".join(versions)
    for revision in (1, 2):
        files = dict(registry)
        files["Registry.toml"] = f'name = "BrowserRegistry"\nuuid = "{REGISTRY}"\n[packages]\n' + "".join(entries)
        if revision == 1:
            files = {path: data.split('\n["0.2.0"]')[0] for path, data in files.items()}
        digest = archive(root, f"registry/{REGISTRY}", files)
        (root / f"listing-{revision}").write_text(f"/registry/{REGISTRY}/{digest}\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    build(parser.parse_args().root)
