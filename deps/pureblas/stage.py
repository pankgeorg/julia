import hashlib
from pathlib import Path
import os
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import tomllib


def git_object(kind, content):
    digest = hashlib.sha1(f"{kind} {len(content)}\0".encode())
    digest.update(content)
    return digest.digest()


def git_tree(directory):
    entries = []
    for path in directory.iterdir():
        name = os.fsencode(path.name)
        mode = path.lstat().st_mode
        if stat.S_ISDIR(mode):
            digest, nonempty = git_tree(path)
            if nonempty:
                entries.append((name + b"/", name, b"40000", digest))
            continue
        if stat.S_ISLNK(mode):
            content = os.fsencode(os.readlink(path))
            git_mode = b"120000"
        elif stat.S_ISREG(mode):
            content = path.read_bytes()
            git_mode = b"100755" if mode & stat.S_IXUSR else b"100644"
        else:
            raise ValueError(f"Unexpected file type: {path}")
        entries.append((name, name, git_mode, git_object("blob", content)))
    content = b"".join(mode + b" " + name + b"\0" + digest
                       for _, name, mode, digest in sorted(entries))
    return git_object("tree", content), bool(entries)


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
        "PureBLAS": ["gaps.patch", "pureblas-wasi.patch"],
        "CPUSummary": ["cpusummary-wasi.patch"],
        "CpuId": ["cpuid-wasi.patch"],
        "Preferences": ["preferences-wasi.patch"],
        "PrecompileTools": ["precompiletools-wasi.patch"],
        "StrictMode": ["strictmode-1.14.patch", "strictmode-wasi.patch"],
    }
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
            actual = git_tree(package)[0].hex()
            if actual != tree:
                raise ValueError(f"{name}: expected Git tree {tree}, unpacked {actual}")
            project = tomllib.loads((package / "Project.toml").read_text())
            entry, = manifest["deps"][name]
            if ((project["name"], project["uuid"], project["version"]) != (name, uuid, version)
                    or (entry["uuid"], entry["version"], entry["path"]) != (uuid, version, f"packages/{name}")):
                raise ValueError(f"{name}: package identity does not match the pinned project and manifest")
            print(f"{name}: verified Git tree {actual}", flush=True)
            for patch in patches.get(name, ()):
                with (recipe / patch).open("rb") as patch_file:
                    subprocess.run(["patch", "--batch", "--forward", "--fuzz=0", "-p1"],
                                   cwd=package, stdin=patch_file, check=True)
        for name in ("Project.toml", "Manifest.toml"):
            shutil.copyfile(recipe / name, staging / name)
        for directory, _, files in os.walk(staging, topdown=False):
            for file in files:
                path = Path(directory) / file
                if not path.is_symlink():
                    path.chmod(0o444 | (path.stat().st_mode & 0o111))
            if Path(directory) != staging:
                Path(directory).chmod(0o555)
        remove_tree(dest)
        staging.rename(dest)
        dest.chmod(0o555)


if __name__ == "__main__":
    if sys.argv[1] == "--clean":
        remove_tree(Path(sys.argv[2]))
    else:
        stage(Path(sys.argv[1]), Path(sys.argv[2]))
