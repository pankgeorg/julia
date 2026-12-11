#!/usr/bin/env python3
# This file is a part of Julia. License is MIT: https://julialang.org/license

from hashlib import sha256
from pathlib import Path
import re
import sys


HEADER = "wasi-link-sources-v1"


def fail(message):
    sys.exit(f"WASI_FFI_SOURCE_LIST: {message}")


def digest(path, label):
    try:
        if not path.is_file():
            fail(f"{label}: missing source ({path})")
        return sha256(path.read_bytes()).hexdigest()
    except OSError as error:
        fail(f"{label}: {error}")


def record(roots, extra, sources):
    entries = []
    for path in sorted(set(map(Path, sources))):
        if extra and path == Path(extra):
            root = "extra"
        else:
            root = next((name for name in ("data", "source") if path.is_relative_to(roots[name])), None)
            if root is None:
                fail(f"source is outside the configured roots: {path}")
        relative = path.relative_to(roots[root]).as_posix()
        entries.append(f"{root} {relative} {digest(path, f'{root}:{relative}')}")
    return [HEADER, *sorted(entries)]


def legacy_paths(words, inventory):
    for word in words:
        path = Path(word)
        if not path.is_absolute():
            fail(f"expected an absolute source path in {inventory}: {word}")
        try:
            if not path.is_file():
                fail(f"missing source listed in {inventory}: {path}")
            with path.open("rb"):
                pass
        except OSError as error:
            fail(f"cannot read source listed in {inventory}: {error}")
    return words


def resolve(inventory, roots):
    try:
        content = Path(inventory).read_text().strip()
    except (OSError, UnicodeError) as error:
        fail(f"cannot read {inventory}: {error}")
    if not content:
        fail(f"empty source list: {inventory}")
    header, *entries = content.splitlines()
    if header != HEADER:
        if Path(content.split(maxsplit=1)[0]).is_absolute():
            return legacy_paths(content.split(), inventory)
        fail(f"unknown source list format in {inventory}")
    if not entries:
        fail(f"empty source list: {inventory}")
    paths = []
    for entry in entries:
        fields = entry.split()
        if len(fields) != 3:
            fail(f"invalid source entry in {inventory}: {entry}")
        root, relative, expected = fields
        label = f"{root}:{relative}"
        if root not in roots:
            fail(f"{label}: unknown source root")
        if roots[root] is None:
            fail(f"{label}: source root is not configured")
        path = Path(relative)
        if path.is_absolute() or path.as_posix() != relative or ".." in path.parts or relative == ".":
            fail(f"{label}: invalid relative source path")
        if not re.fullmatch(r"[a-f0-9]{64}", expected):
            fail(f"{label}: invalid SHA-256 in {inventory}")
        path = roots[root] / path
        actual = digest(path, label)
        if actual != expected:
            fail(f"{label}: different content ({path}, SHA-256 expected {expected}, got {actual})")
        paths.append(path)
    return paths


if __name__ == "__main__":
    mode, source, data, extra, *args = sys.argv[1:]
    roots = {"source": Path(source), "data": Path(data), "extra": Path(extra) if extra else None}
    if mode == "record":
        extra_source, *sources = args
        output = record(roots, extra_source, sources)
    else:
        inventory, = args
        output = resolve(inventory, roots)
    print(*output, sep="\n")
