import hashlib
import os
from pathlib import Path
import stat
import sys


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


if __name__ == "__main__":
    directory, expected, name = sys.argv[1:]
    actual = git_tree(Path(directory))[0].hex()
    if actual != expected:
        sys.exit(f"{name}: expected Git tree {expected}, unpacked {actual}")
    print(f"{name}: verified Git tree {actual}", flush=True)
