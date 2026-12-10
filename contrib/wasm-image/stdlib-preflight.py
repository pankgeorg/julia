# This file is a part of Julia. License is MIT: https://julialang.org/license

from pathlib import Path
import sys
import tomllib
from uuid import UUID


def check_projects(profile, stdlib):
    packages = {}
    for name in profile.read_text().split():
        if not name.isidentifier() or name in packages:
            raise ValueError(f"{profile}: invalid or duplicate package {name}")
        directory = stdlib / name
        project = directory / "Project.toml"
        with project.open("rb") as stream:
            data = tomllib.load(stream)
        if data.get("name") != name or not (directory / "src" / f"{name}.jl").is_file():
            raise ValueError(f"{project}: expected the staged source for {name}")
        for dependency, uuid in data.get("deps", {}).items():
            if packages.get(dependency) != UUID(uuid):
                raise ValueError(f"{project}: {dependency} ({uuid}) must precede {name}")
        uuid = UUID(data["uuid"])
        if uuid in packages.values():
            raise ValueError(f"{project}: duplicate package UUID {uuid}")
        packages[name] = uuid
    if not packages:
        raise ValueError(f"{profile}: empty library set")
    print(f"{profile.name}: verified {len(packages)} staged projects in dependency order")


def main(profile, stdlib, roots, functions):
    check_projects(profile, stdlib)
    symbol = "dsfmt_get_min_array_size"
    if f"--undefined={symbol}" not in roots.read_text().split() or symbol not in functions.read_text().split():
        raise ValueError(f"{symbol} must be a link root defined in the target dSFMT archive")
    print(f"image preflight: {symbol} is a link root defined in dSFMT")


if __name__ == "__main__":
    try:
        main(*map(Path, sys.argv[1:]))
    except (OSError, KeyError, ValueError) as error:
        sys.exit(f"image preflight: {error}")
