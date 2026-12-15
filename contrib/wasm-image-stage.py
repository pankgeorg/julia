# This file is a part of Julia. License is MIT: https://julialang.org/license

import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile


def replace_link(path, target):
    temporary = path.with_name(path.name + ".new")
    temporary.unlink(missing_ok=True)
    temporary.symlink_to(target)
    os.replace(temporary, path)


def publish_image(stage, generation):
    current = stage / ".image"
    archive, heap, emitted = (stage / name for name in ("stage.a", "stage.ji", "emitted"))
    # During migration the public pair continues to resolve to the old files until commit.
    if not current.is_symlink() and (archive.is_file() or heap.is_file() or emitted.is_dir()):
        legacy = Path(tempfile.mkdtemp(prefix=".image-", dir=stage))
        for path in (archive, heap):
            if path.is_file():
                os.link(path, legacy / path.name)
        replace_link(current, legacy.name)
    if emitted.is_dir() and not emitted.is_symlink():
        emitted.rename(current / emitted.name)
    for path in (archive, heap, emitted):
        replace_link(path, ".image/" + path.name)
    replace_link(current, generation.name)


def run_guest(generation, command, log, omissions=""):
    checkout, compiler, *runner = command
    # Further sources, --copy=HOST::PATH, are copied to PATH in the guest's source tree.
    copies = []
    while runner and runner[0].startswith("--copy="):
        copies.append(runner.pop(0)[len("--copy="):].split("::", 1))
    request = generation / "stage.a.omissions"
    if omissions:
        request.write_text(omissions)
    # Keep relative bootstrap includes within one preopen.
    with tempfile.TemporaryDirectory(prefix="sources-", dir=generation) as sources:
        share = Path(sources) / "share" / "julia"
        shutil.copytree(Path(checkout) / "base", share / "base")
        shutil.copytree(compiler, share / "Compiler")
        shutil.copyfile(Path(checkout) / "VERSION", share / "VERSION")
        for host, path in copies:
            target = Path(sources) / path
            if Path(host).is_dir():
                shutil.copytree(host, target)
            else:
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(host, target)
        places = {"@WASI_STAGE_SOURCES@": sources, "@WASI_STAGE_OUTPUT@": str(generation)}
        for placeholder, path in places.items():
            runner = [arg.replace(placeholder, path) for arg in runner]
        subprocess.run(runner, cwd=share / "base", stdout=log, stderr=log, check=True)
    request.unlink(missing_ok=True)
    if not all((generation / name).stat().st_size for name in ("stage.a", "stage.ji")):
        raise ValueError("the guest must write a nonempty archive and heap")


def emit_with_body_limit(stage, generation, command, log):
    tool, layout, arch, features, optlevel = command
    archive, heap = (generation / name for name in ("stage.a", "stage.ji"))
    report = generation / "oversized.json"
    approved = generation / "omissions.json"
    # Functions the emitter cannot bring within the engines' limit, all of one
    # emission, are left without code by one run of the producer.
    for replay in (False, True):
        report.unlink(missing_ok=True)
        args = [tool, "emit", "--runtime-layout", layout, "--heap", heap, "--oversize-report", report]
        if replay:
            args += ["--oversize-omissions", approved]
        result = subprocess.run([*args, arch + "-unknown-wasip1", "generic", features, optlevel,
                                 "0", archive, generation / "emitted", "object"], stdout=log, stderr=log)
        if result.returncode != 3:
            result.check_returncode()
            approved.unlink(missing_ok=True)
            return
        oversized = json.loads(report.read_text())
        if replay or not oversized:
            listed = "; ".join(f"{e['symbol']} ({e['size']} bytes, {e['final_size']} after {','.join(e['tried']) or 'nothing'})"
                               for e in oversized)
            raise ValueError("functions over the engines' limit after the producer left methods without code: "
                             + (listed or "none reported"))
        approved.write_text(json.dumps(sorted(oversized, key=lambda e: e["symbol"])))
        replay_command = json.loads((stage / ".guest" / "replay.json").read_text())
        archive.unlink()
        heap.unlink()
        run_guest(generation, replay_command, log, "".join(e["symbol"] + "\n" for e in oversized))


def generate(stage, action, log, command):
    pointer = stage / (".guest" if action == "guest" else ".image")
    for old in stage.glob(pointer.name + "-*"):
        if old.resolve() != pointer.resolve():
            shutil.rmtree(old)

    generation = Path(tempfile.mkdtemp(prefix=pointer.name + "-", dir=stage))
    try:
        if action == "guest":
            run_guest(generation, command, log)
            (generation / "replay.json").write_text(json.dumps(command))
            replace_link(pointer, generation.name)
        else:
            tool, layout, arch, *_ = command
            for name in ("stage.a", "stage.ji"):
                os.link(stage / ".guest" / name, generation / name)
            emitted = generation / "emitted"
            emit_with_body_limit(stage, generation, command, log)
            members = subprocess.check_output([tool, "verify", emitted / "manifest.json", arch, layout],
                                              stderr=log, text=True)
            if not members or sorted(members.splitlines()) != sorted(p.name for p in emitted.glob("*.o")):
                raise ValueError("emitted object files disagree with the verified manifest")
            (emitted / "members.list").write_text(members)
            publish_image(stage, generation)
    finally:
        if pointer.resolve() != generation:
            shutil.rmtree(generation)
    for old in stage.glob(pointer.name + "-*"):
        if old != generation:
            shutil.rmtree(old, ignore_errors=True)


def interrupt(signum, frame):
    raise InterruptedError(f"interrupted by signal {signum}")


def main(action, directory, *args):
    stage = Path(directory)
    if action == "lock":
        import fcntl

        stage.mkdir(parents=True, exist_ok=True)
        lock = os.open(stage / ".image-lock", os.O_CREAT | os.O_RDWR, 0o666)
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            sys.exit(f"WASI image build already running in {stage}; use a separate build directory")
        os.set_inheritable(lock, True)
        os.execvp(args[0], args)

    logfile, *command = args
    signal.signal(signal.SIGTERM, interrupt)
    signal.signal(signal.SIGHUP, interrupt)
    try:
        with open(logfile, "w") as log:
            try:
                if action in ("guest", "emit"):
                    generate(stage, action, log, command)
                else:
                    subprocess.run(command, stdout=log, stderr=log, check=True, close_fds=False)
            except (OSError, ValueError, subprocess.CalledProcessError, KeyboardInterrupt) as error:
                print(error, file=log)
                raise
    except (OSError, ValueError, subprocess.CalledProcessError, KeyboardInterrupt):
        print(f"WASI {stage.name} {action} failed; see {logfile}", file=sys.stderr)
        if action == "relocate":
            print("If verification identified a damaged member, remove that member and rebuild.", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main(*sys.argv[1:])
