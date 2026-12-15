#!/usr/bin/env python3
# This file is a part of Julia. License is MIT: https://julialang.org/license

from hashlib import sha256
from pathlib import Path
import re
import sys


HEADER = "wasi-link-sources-v1"
NUMERIC_SOURCES = ("base/gmp.jl", "base/mpfr.jl")
ROOT_VARIABLES = ("WASI_FFI_SOURCE_ROOT", "WASI_FFI_DATA_ROOT", "WASI_FFI_EXTRA_ROOT")


def fail(message):
    sys.exit(f"WASI_FFI_SOURCE_LIST: {message}")


def digest(path, label):
    try:
        if not path.is_file():
            fail(f"{label}: missing source ({path})")
        return sha256(path.read_bytes()).hexdigest()
    except OSError as error:
        fail(f"{label}: {error}")


def check_path_word(path, label):
    if not re.fullmatch(r"[\w./+@,~'!?*\[\]-]+", str(path)):
        fail(f"{label}: whitespace or unsupported character in source path ({path})")


def stdlib_target(data, source, relative):
    # Linux stages each package separately, in the checkout or the build's stdlib directory.
    parts = relative.parts
    if len(parts) < 5 or parts[:2] != ("julia", "stdlib") or not re.fullmatch(r"v\d+\.\d+", parts[2]):
        return None
    name = parts[3]
    link = data.joinpath(*parts[:4])
    if not link.is_symlink() or link.parent.resolve() != link.parent:
        return None
    package = link.resolve()
    if package == source / "stdlib" / name:
        return package
    if (data.name == "share" and data.parent.name == "usr"
            and package.parent == data.parent.parent / "stdlib"
            and re.fullmatch(re.escape(name) + r"(?:-[a-f0-9]{40})?(?:-patched)?", package.name)):
        return package
    return None


def resolve_path(roots, root, relative, label):
    if ".." in relative.parts or relative == Path("."):
        fail(f"{label}: invalid relative source path")
    check_path_word(relative, label)
    directory = roots[root]
    try:
        path = (directory / relative).resolve()
        if not path.is_relative_to(directory):
            package = stdlib_target(directory, roots["source"], relative) if root == "data" else None
            if package is None or not path.is_relative_to(package):
                fail(f"{label}: symlink escapes source root ({path})")
    except (OSError, RuntimeError) as error:
        fail(f"{label}: cannot resolve source ({error})")
    check_path_word(path, label)
    return path


def numeric_first(paths):
    # The first two output paths also feed the generated numeric-wrapper scan.
    numeric = []
    for relative in NUMERIC_SOURCES:
        matches = {path for (root, name), path in paths
                   if (root, name) == ("source", relative)}
        if not matches:
            fail(f"source:{relative}: missing required source entry")
        if len(matches) != 1:
            fail(f"source:{relative}: ambiguous required source entry")
        numeric.extend(matches)
    return numeric + [path for _, path in paths if path not in numeric]


def record(roots, extra, sources):
    entries = []
    resolved_roots = resolve_roots(roots)
    for path in sorted(set(map(Path, sources))):
        if extra and path == Path(extra):
            root = "extra"
        else:
            root = next((name for name in ("data", "source") if path.is_relative_to(roots[name])), None)
            if root is None:
                fail(f"source is outside the configured roots: {path}")
        relative = path.relative_to(roots[root])
        label = f"{root}:{relative}"
        resolved = resolve_path(resolved_roots, root, relative, label)
        entries.append(f"{root} {relative} {digest(resolved, label)}")
    return [HEADER, *sorted(entries)]


def legacy_paths(words, inventory):
    paths = []
    for word in words:
        path = Path(word)
        if not path.is_absolute():
            fail(f"expected an absolute source path in {inventory}: {word}")
        check_path_word(path, word)
        try:
            if not path.is_file():
                fail(f"missing source listed in {inventory}: {path}")
            with path.open("rb"):
                pass
        except OSError as error:
            fail(f"cannot read source listed in {inventory}: {error}")
        paths.append((("source", "/".join(path.parts[-2:])), path))
    return numeric_first(paths)


def source_roots(values):
    roots = {}
    for root, variable, value in zip(("source", "data", "extra"), ROOT_VARIABLES, values):
        if root == "extra" and not value:
            roots[root] = None
            continue
        if not Path(value).is_absolute():
            fail(f"{root}: {variable} must be an absolute directory (got {value!r})")
        roots[root] = Path(value)
    return roots


def resolve_roots(roots):
    resolved = {}
    for root, directory in roots.items():
        try:
            resolved[root] = directory.resolve() if directory is not None else None
        except (OSError, RuntimeError) as error:
            fail(f"{root}: cannot resolve source root ({error})")
    return resolved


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
    roots = resolve_roots(roots)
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
        path = resolve_path(roots, root, path, label)
        actual = digest(path, label)
        if actual != expected:
            fail(f"{label}: different content ({path}, SHA-256 expected {expected}, got {actual})")
        paths.append(((root, relative), path))
    return numeric_first(paths)


if __name__ == "__main__":
    mode, source, data, extra, *args = sys.argv[1:]
    roots = source_roots((source, data, extra))
    if mode == "record":
        extra_source, *sources = args
        output = record(roots, extra_source, sources)
    else:
        inventory, = args
        output = resolve(inventory, roots)
    print(*output, sep="\n")
