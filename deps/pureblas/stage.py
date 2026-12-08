from pathlib import Path
import os
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import tomllib


def extract(archive, dest, strip_root):
    def package_file(member, root):
        if strip_root:
            root_name, _, name = member.name.partition("/")
            if not name and member.isdir():
                return None
            if not root_name or not name:
                raise tarfile.FilterError(f"Missing archive root: {member.name}")
            member = member.replace(name=name)
        if ".git" in Path(member.name).parts or member.islnk():
            raise tarfile.FilterError(f"Unsupported package archive entry: {member.name}")
        return tarfile.data_filter(member, root)

    with tarfile.open(archive, "r:*") as source:
        source.extractall(dest, filter=package_file)


def remove_tree(path):
    if path.exists():
        for directory, _, _ in os.walk(path):
            Path(directory).chmod(0o755)
        shutil.rmtree(path)


def stage(cache, dest):
    recipe = Path(__file__).parent
    patches = {
        "PureBLAS": ["gaps.patch", "ilp64-pivots.patch", "ilp64-spans.patch", "sme-emission.patch", "pureblas-wasi.patch"],
        "CPUSummary": ["cpusummary-wasi.patch"],
        "CpuId": ["cpuid-wasi.patch"],
        "Preferences": ["preferences-wasi.patch"],
        "PrecompileTools": ["precompiletools-wasi.patch"],
        "StrictMode": ["strictmode-1.14.patch", "strictmode-wasi.patch"],
    }
    verifier = recipe.parent / "tools" / "verify-git-tree.py"
    manifest = tomllib.loads((recipe / "Manifest.toml").read_text())
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest.parent) as temp:
        staging = Path(temp) / dest.name
        packages = staging / "packages"
        packages.mkdir(parents=True)
        for line in (recipe / "sources.tsv").read_text().splitlines():
            if line.startswith("#"):
                continue
            name, uuid, version, tree, _, *archive = line.split()
            package = packages / name
            package.mkdir()
            extract(cache / uuid / f"{tree}.tar.gz", package, bool(archive))
            subprocess.run([sys.executable, verifier, package, tree, name], check=True)
            project = tomllib.loads((package / "Project.toml").read_text())
            entry, = manifest["deps"][name]
            if ((project["name"], project["uuid"], project["version"]) != (name, uuid, version)
                    or (entry["uuid"], entry["version"], entry["path"]) != (uuid, version, f"packages/{name}")):
                raise ValueError(f"{name}: package identity does not match the pinned project and manifest")
            for patch in patches.get(name, ()):
                with (recipe / patch).open("rb") as patch_file:
                    subprocess.run(["patch", "--batch", "--forward", "--fuzz=0", "--no-backup-if-mismatch", "-p1"],
                                   cwd=package, stdin=patch_file, check=True)
        for name in ("Project.toml", "Manifest.toml"):
            shutil.copyfile(recipe / name, staging / name)
        for directory, _, files in os.walk(staging, topdown=False):
            directory = Path(directory)
            for file in files:
                path = directory / file
                if not path.is_symlink():
                    path.chmod(0o555 if path.stat().st_mode & stat.S_IXUSR else 0o444)
            if directory != staging:
                if any(directory.iterdir()):
                    directory.chmod(0o555)
                else:
                    directory.rmdir()
        remove_tree(dest)
        staging.rename(dest)
        dest.chmod(0o555)


if __name__ == "__main__":
    if sys.argv[1] == "--clean":
        remove_tree(Path(sys.argv[2]))
    else:
        stage(Path(sys.argv[1]), Path(sys.argv[2]))
