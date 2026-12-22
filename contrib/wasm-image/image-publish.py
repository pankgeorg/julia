# This file is a part of Julia. License is MIT: https://julialang.org/license

# A failed guest, emission or verification of a WASI stage leaves the published generation as it
# was (contrib/wasm-image-stage.py). Usage:
#     image-publish.py HELPER STAGE CHECKOUT COMPILER TOOL LAYOUT ARCH FEATURES OPTLEVEL
# The steps run on a copy of STAGE that shares its files.

import hashlib
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile


def state(stage):
    def digest(path):
        return hashlib.sha256(path.read_bytes()).hexdigest() if path.is_file() else None

    return {
        "links": {name: os.readlink(stage / name) for name in (".guest", ".image", "stage.a", "stage.ji", "emitted")
                  if (stage / name).is_symlink()},
        "generations": sorted(p.name for p in stage.iterdir() if p.name.startswith((".guest-", ".image-"))),
        "heap": digest(stage / "stage.ji"),
        "archive": digest(stage / "stage.a"),
        "candidate": digest(stage / ".guest" / "stage.ji"),
        "manifest": digest(stage / "emitted" / "manifest.json"),
        "members": digest(stage / "emitted" / "members.list"),
    }


def main(helper, stage, checkout, compiler, tool, layout, arch, features, optlevel):
    stage = Path(stage)
    with tempfile.TemporaryDirectory(prefix="image-publish-", dir=stage.parent) as tmp:
        tmp = Path(tmp)
        copy = tmp / "stage"
        copy.mkdir()
        for entry in stage.iterdir():
            if entry.name in (".guest", ".image", "stage.a", "stage.ji", "emitted") or \
                    entry.name.startswith((".guest-", ".image-")):
                if entry.is_symlink():
                    os.symlink(os.readlink(entry), copy / entry.name)
                else:
                    shutil.copytree(entry, copy / entry.name, symlinks=True, copy_function=os.link)
        before = state(copy)
        if before["heap"] is None or before["manifest"] is None or before["candidate"] is None:
            sys.exit(f"{stage} has no published generation")

        # Verification reports one member fewer than the emitter wrote.
        short_verify = tmp / "short-verify"
        short_verify.write_text(f'#!/bin/sh\nif [ "$1" = verify ]; then "{tool}" "$@" | sed 1d; '
                                f'else exec "{tool}" "$@"; fi\n')
        short_verify.chmod(short_verify.stat().st_mode | stat.S_IXUSR)

        cases = [
            ("guest exits with an error", "guest", [checkout, compiler, "/bin/sh", "-c", "exit 3"]),
            ("guest writes an empty archive", "guest",
             [checkout, compiler, "/bin/sh", "-c", 'touch "$0/stage.a" "$0/stage.ji"', "@WASI_STAGE_OUTPUT@"]),
            ("emitter fails", "emit", ["/bin/false", layout, arch, features, optlevel]),
            ("verification disagrees with the emitted objects", "emit",
             [str(short_verify), layout, arch, features, optlevel]),
        ]
        failures = 0
        for name, action, command in cases:
            log = tmp / "step.log"
            result = subprocess.run([sys.executable, helper, action, copy, log, *command],
                                    stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
            after = state(copy)
            ok = result.returncode != 0 and after == before
            failures += not ok
            print(f"stage publish ({name}): {'previous generation kept' if ok else 'FAILED'}")
            if not ok:
                print(f"  exit {result.returncode}; before {before}; after {after}")
                print(log.read_text() if log.exists() else "", end="")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main(*sys.argv[1:])
