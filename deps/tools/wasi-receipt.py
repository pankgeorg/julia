# This file is a part of Julia. License is MIT: https://julialang.org/license

"""Record the source revision and hashes of staged WASI archives."""

import hashlib
import json
from pathlib import Path
import sys


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def read_receipt(path, root):
    if not path.is_file():
        return {}
    record = json.loads(path.read_text())
    return {(root / name).resolve(): (record["revision"], checksum)
            for name, checksum in record["files"].items()}


if __name__ == "__main__":
    dest, revision, root, *files = sys.argv[1:]
    dest, root = Path(dest), Path(root)
    record = {"revision": revision, "files": {
        str(path.relative_to(root)): digest(path) for path in map(Path, files)
    }}
    tmp = dest.with_suffix(".tmp")
    tmp.write_text(json.dumps(record, sort_keys=True) + "\n")
    tmp.replace(dest)
