# This file is a part of Julia. License is MIT: https://julialang.org/license

import argparse
from contextlib import ExitStack, suppress
import csv
import ctypes
from dataclasses import dataclass
import json
import os
from pathlib import Path
import re
from selectors import DefaultSelector, EVENT_READ
import shutil
import signal
import subprocess
import sys
import tempfile
import time

from downloads import serve

HERE = Path(__file__).resolve().parent
JULIA_FLAGS = ("--startup-file=no", "--history-file=no", "--compiled-modules=existing")
PROXY = "http://127.0.0.1:9"
BROWSERS = ("chromium", "firefox")
PR_SET_CHILD_SUBREAPER = 36


@dataclass
class Image:
    variant: str
    prefix: Path
    baked_commit: str = ""
    module_bytes: int = 0
    payload_bytes: int = 0
    manifest_bytes: int = 0
    bundle_bytes: int = 0

    def julia(self, *args):
        return [self.prefix / "bin/julia", *JULIA_FLAGS, *args]

    def inspect(self):
        module = self.prefix / "bin/julia.wasm"
        self.module_bytes = module.stat().st_size
        manifest = module.with_suffix(".wasm.data.json")
        if not manifest.exists():
            if self.variant == "split":
                raise ValueError(f"missing split image manifest: {manifest}")
            return
        self.manifest_bytes = manifest.stat().st_size
        data = json.loads(manifest.read_text())
        chunks = data.get("chunks") if isinstance(data, dict) else None
        if not isinstance(chunks, list) or not chunks:
            raise ValueError(f"no image chunks in {manifest}")
        names = set()
        for chunk in chunks:
            if not isinstance(chunk, dict):
                raise ValueError(f"invalid image chunk in {manifest}")
            name = chunk.get("name")
            if not isinstance(name, str) or Path(name).name != name or name in names:
                raise ValueError(f"invalid or repeated image chunk: {name!r}")
            names.add(name)
            size = module.with_name(name).stat().st_size
            if size != chunk.get("size"):
                raise ValueError(f"{name}: found {size} bytes, expected {chunk.get('size')}")
            self.payload_bytes += size


def guest_environment(work, node):
    settings = os.environ.copy()
    for name in tuple(settings):
        if name in ("WASM_HOST", "WASM_MODULE", "WASM_HOST_OPTIONS", "JULIA_PROJECT") or name.startswith(
            "JULIA_WASM_TIER_"
        ):
            settings.pop(name)
    for name in ("home", "depot", "tmp"):
        (work / name).mkdir()
    settings.update(
        HOME=str(work / "home"), TMPDIR=str(work / "tmp"), NODE=node, TERM="xterm",
        JULIA_DEPOT_PATH=str(work / "depot"), JULIA_LOAD_PATH="@:@stdlib", JULIA_NUM_THREADS="1",
        JULIA_PKG_OFFLINE="true", JULIA_PKG_SERVER=PROXY, JULIA_PKG_PRECOMPILE_AUTO="0",
        JULIA_PKG_USE_CLI_GIT="false",
    )
    for name in ("http_proxy", "https_proxy", "all_proxy", "ftp_proxy", "no_proxy"):
        settings[name] = settings[name.upper()] = "127.0.0.1,localhost" if name == "no_proxy" else PROXY
    return settings


def reap_command(proc):
    deadline = time.monotonic() + 5
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=1)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=max(0, deadline - time.monotonic()))

    # Commands run serially. Any children left here were adopted from this command.
    children = Path(f"/proc/self/task/{os.getpid()}/children")
    while True:
        try:
            pid, _ = os.waitpid(-1, os.WNOHANG)
        except ChildProcessError:
            return
        if pid:
            continue
        for child in children.read_text().split():
            with suppress(ProcessLookupError):
                os.kill(int(child), signal.SIGKILL)
        if time.monotonic() >= deadline:
            raise RuntimeError("could not reap command descendants within 5 seconds")
        time.sleep(0.02)


class Case:
    def __init__(self, work, settings, log):
        self.work = work
        self.settings = settings
        self.log = log
        self.startup_ms = ""

    def run(self, command, *, seconds=45, capture=False, measure=False):
        libc = ctypes.CDLL(None, use_errno=True)
        if libc.prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) != 0:
            errno = ctypes.get_errno()
            raise OSError(errno, os.strerror(errno))

        start = time.monotonic()
        deadline = start + seconds
        interrupted = None

        def remember_signal(number, _frame):
            nonlocal interrupted
            if interrupted is None:
                interrupted = number

        output = bytearray()
        timed_out = False
        handlers = {sig: signal.signal(sig, remember_signal) for sig in (signal.SIGINT, signal.SIGTERM)}
        try:
            proc = subprocess.Popen(command, cwd=self.work, env=self.settings,
                                    stdout=subprocess.PIPE if capture else self.log, stderr=self.log,
                                    stdin=subprocess.DEVNULL, start_new_session=True)
            try:
                with DefaultSelector() as selector:
                    if capture:
                        selector.register(proc.stdout, EVENT_READ)
                    while interrupted is None:
                        if proc.poll() is not None and not selector.get_map():
                            break
                        remaining = deadline - time.monotonic()
                        if remaining <= 0:
                            timed_out = True
                            break
                        for key, _ in selector.select(min(remaining, 0.1)):
                            chunk = os.read(key.fd, 65536)
                            if chunk:
                                if measure and not output:
                                    self.startup_ms = f"{(time.monotonic() - start) * 1000:.1f}"
                                output.extend(chunk)
                            else:
                                selector.unregister(key.fileobj)
            finally:
                try:
                    reap_command(proc)
                finally:
                    if capture:
                        proc.stdout.close()
                        self.log.write(b"\n--- stdout ---\n" + output)
        finally:
            for sig, handler in handlers.items():
                signal.signal(sig, handler)
        if interrupted is not None:
            message = f"smoke: interrupted by {signal.Signals(interrupted).name}"
            self.log.write(f"\n{message}\n".encode())
            print(message, file=sys.stderr)
            raise SystemExit(128 + interrupted)
        if timed_out:
            raise RuntimeError(f"timed out after {seconds:g} seconds")
        if proc.returncode:
            raise RuntimeError(f"exit status {proc.returncode}")
        return bytes(output)

    def expect(self, command, *lines, seconds=45):
        output = self.run(command, capture=True, seconds=seconds)
        for line in lines:
            if line not in output.splitlines():
                raise RuntimeError(f"missing output line {line!r}")


def inspect_image(case, image):
    image.inspect()
    output = case.run(image.julia("-e", "println(Base.GIT_VERSION_INFO.commit)"), capture=True)
    if not re.fullmatch(rb"[0-9a-f]{40}\n", output):
        raise ValueError(f"could not read the baked Git commit: {output!r}")
    image.baked_commit = output.decode().strip()


def node_startup(case, image):
    output = case.run(image.julia("-e", "println(1+1)"), capture=True, measure=True)
    if output != b"2\n":
        raise RuntimeError(f"expected exactly b'2\\n', got {output!r}")


def offline_pkg(case, image):
    for name in tuple(case.settings):
        if name.startswith("GIT_"):
            case.settings.pop(name)
    case.settings.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull)
    package = case.work / "SmokePackage"
    (package / "src").mkdir(parents=True)
    (package / "Project.toml").write_text(
        'name = "SmokePackage"\nuuid = "1571be46-0863-400e-8e3d-a655ec945c1a"\nversion = "0.1.0"\n'
    )
    (package / "src/SmokePackage.jl").write_text("module SmokePackage\nanswer() = 42\nend\n")
    git = ["git", "-C", package]
    case.run([*git, "init", "--quiet", "--template="])
    case.run([*git, "add", "Project.toml", "src"])
    case.run([*git, "-c", "user.name=Smoke Check", "-c", "user.email=smoke@localhost",
              "commit", "--quiet", "--no-gpg-sign", "-m", "Fixture"])
    case.expect(image.julia(HERE / "smoke.jl", "offline-pkg", package),
                b"offline Pkg.add and import passed", seconds=90)


def downloads(case, image):
    with ExitStack() as stack:
        url = serve(stack)
        case.expect(image.julia(HERE / "smoke.jl", "downloads", url), b"loopback HTTP download passed")


def compiled_loop(case, image):
    output = case.run(image.julia("--compile=yes", HERE / "smoke.jl", "compiled-loop"),
                      capture=True, seconds=90)
    if not re.search(rb"^compiled loop passed \([1-9][0-9]* promoted calls\)$", output, re.MULTILINE):
        raise RuntimeError("missing compiled loop success output")


def web(case, image, engine, browser, where, bundle):
    case.settings.update(BROWSER=browser, WORK=str(case.work), BUNDLE=str(bundle), RUN="",
                         INSTALL=str(image.prefix), INSTALLED_WEB_HOST="1")
    fixture = "e-1plus1" if where == "page" else "persist-reload"
    options = ["--timeout=90"]
    if engine == "chromium":
        options.extend(("--browser-flag=--proxy-server=http://127.0.0.1:9", "--browser-flag=--disable-quic"))
    try:
        # Chromium's singleton socket must fit in a Unix-domain socket address.
        with tempfile.TemporaryDirectory(prefix="wsm-", dir="/tmp") as alias:
            short_tmp = Path(alias) / "tmp"
            short_tmp.symlink_to(case.work / "tmp", target_is_directory=True)
            case.settings["TMPDIR"] = str(short_tmp)
            case.expect(["bwrap", "--unshare-net", "--die-with-parent", "--dev-bind", "/", "/", "--",
                         HERE / "web/run-web-checks.sh", "--case", fixture, where, "1", *options],
                        b"1 of 1 passed", seconds=200)
        if where == "page":
            output = (case.work / "case-e-1plus1-page-1.out").read_bytes()
            if output != b"2\n":
                raise RuntimeError(f"expected exactly b'2\\n', got {output!r}")
        else:
            for step, marker in (("write", b"WRITTEN"), ("verify", b"PERSIST OK")):
                if marker not in (case.work / f"persist-{step}.out").read_bytes().splitlines():
                    raise RuntimeError(f"missing persistence marker {marker!r}")
    finally:
        if bundle.exists():
            image.bundle_bytes = bundle.stat().st_size
        for pattern in ("*.log", "*.out", "profiles/*.browser.log"):
            for path in sorted(case.work.glob(pattern)):
                case.log.write(f"\n--- {path.relative_to(case.work)} ---\n".encode() + path.read_bytes())
        log = case.work / ("case-e-1plus1-page-1.log" if where == "page" else "persist-write.log")
        if log.exists():
            match = re.search(rb"first byte on standard output at ([0-9.]+) s", log.read_bytes())
            if match:
                case.startup_ms = f"{float(match[1]) * 1000:.1f}"


def browser_options(spec):
    result = {}
    for entry in spec.split(","):
        name, sep, path = entry.partition("=")
        if name not in BROWSERS or not sep or not path or name in result:
            raise argparse.ArgumentTypeError("expected chromium=PATH,firefox=PATH (either may be omitted)")
        executable = shutil.which(os.path.abspath(os.path.expanduser(path)))
        if executable is None:
            raise argparse.ArgumentTypeError(f"no executable for {name} at {path!r}")
        if (name == "firefox") != ("firefox" in Path(executable).name):
            raise argparse.ArgumentTypeError("the Firefox executable name must contain 'firefox'")
        result[name] = executable
    return result


def metadata(image, revision):
    if image is None:
        return [revision, "", "", "", "", "", ""]
    return [revision or image.baked_commit, image.baked_commit, image.variant, str(image.prefix),
            image.module_bytes, image.payload_bytes, image.manifest_bytes]


def write_results(out, rows, revision, elapsed):
    with (out / "results.tsv").open("w", newline="") as stream:
        writer = csv.writer(stream, delimiter="\t", lineterminator="\n")
        writer.writerow(["image_revision", "baked_commit", "variant", "prefix", "module_bytes", "payload_bytes",
                         "payload_manifest_bytes", "browser_bundle_bytes", "case", "status", "wall_ms",
                         "startup_ms", "log", "failure_output"])
        for image, name, status, wall, startup, log, failure in rows:
            bundle = image.bundle_bytes if image and name.startswith(BROWSERS) else ""
            writer.writerow([*metadata(image, revision), bundle, name, status, wall, startup, log, failure])
    with (out / "summary.md").open("w") as stream:
        counts = {status: sum(row[2] == status for row in rows) for status in ("PASS", "FAIL", "SKIP")}
        stream.write(f"# WASI release smoke check\n\n"
                     f"{counts['PASS']} passed, {counts['FAIL']} failed, {counts['SKIP']} skipped in {elapsed:.1f} s. "
                     "See [results.tsv](results.tsv) for case durations and failure output.\n\n"
                     "| Variant | Image revision | Baked commit | Module bytes | Split payload bytes |\n"
                     "| --- | --- | --- | ---: | ---: |\n")
        for image, name, *_ in rows:
            if name == "image":
                label, baked, variant, _, module, payload, _ = metadata(image, revision)
                stream.write(f"| {variant} | `{label or 'unknown'}` | `{baked or 'unknown'}` | {module:,} | {payload:,} |\n")
        stream.write("\nStartup is time to first guest stdout. Browser worker timing is for the write session. "
                     "The TSV also records the split manifest and browser standard library bundle sizes.\n\n"
                     "| Variant | Case | Result | Startup (ms) | Log |\n"
                     "| --- | --- | --- | ---: | --- |\n")
        for image, name, status, _, startup, log, _ in rows:
            link = f"[log]({log})" if log else ""
            stream.write(f"| {image.variant if image else ''} | {name} | {status} | {startup} | {link} |\n")
    return int(counts["FAIL"] != 0)


def matrix(args, root):
    rows = []
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    (out / "logs").mkdir(exist_ok=True)

    def check(image, name, action):
        label = f"{image.variant}-{name}"
        work = root / label
        work.mkdir()
        log = Path("logs") / (label + ".log")
        status, failure = "PASS", ""
        start = time.monotonic()
        with (out / log).open("wb") as stream:
            case = Case(work, guest_environment(work, args.node), stream)
            case.settings["INSTALL"] = str(image.prefix)
            try:
                action(case, image)
            except (OSError, RuntimeError, ValueError) as error:
                status = "FAIL"
                stream.write(f"\n{error}\n".encode())
        elapsed = (time.monotonic() - start) * 1000
        if status == "FAIL":
            with (out / log).open("rb") as stream:
                stream.seek(max(0, stream.seek(0, os.SEEK_END) - 8192))
                failure = stream.read().decode(errors="replace").strip()
            failure = failure.replace("\\", "\\\\").replace("\n", "\\n").replace("\r", "\\r").replace("\t", "\\t")
        rows.append((image, name, status, f"{elapsed:.1f}", case.startup_ms, log, failure))
        print(f"{label} {status} ({elapsed / 1000:.1f} s)", flush=True)

    def skip(name, option):
        rows.append((None, name, "SKIP", "", "", "", f"{option} omitted"))

    start = time.monotonic()
    lean = Image("lean", args.prefix.resolve())
    split = Image("split", args.split_prefix.resolve()) if args.split_prefix else None
    jit = Image("jit", args.jit_prefix.resolve()) if args.jit_prefix else None
    for image in filter(None, (lean, split, jit)):
        check(image, "image", inspect_image)
        check(image, "println", node_startup)
    if split is None:
        skip("split-println", "--split-prefix")
    check(lean, "repl-pty", lambda c, i: c.run(
        [HERE / "run-checks.sh", "--repl-eof", c.work / "repl"], seconds=170))
    for name, line, argv in (
        ("script-args", b"script arguments passed", ("two words", "", "--flag")),
        ("task-channel", b"task and channel passed", ()),
        ("subprocess", b"subprocess passed", ()),
        ("linear-algebra", b"50 by 50 LU solve passed", ()),
    ):
        check(lean, name, lambda c, i: c.expect(i.julia(HERE / "smoke.jl", name, *argv), line))
    check(lean, "tcp-echo", lambda c, i: c.expect(i.julia(HERE / "sockets-julia.jl", "loopback"),
          b"TCP task echo passed on 127.0.0.1"))
    check(lean, "stack-overflow", lambda c, i: c.expect(i.julia(HERE / "stack-depth.jl", "overflow"),
          b"StackOverflowError caught and recovered"))
    check(lean, "interrupt", lambda c, i: c.expect(
        ["python3", HERE / "interrupt-run.py", "signal", "-", "35", *i.julia(HERE / "smoke.jl", "interrupt")],
        b"waiting in loop", b"caught InterruptException", b"status 0"))
    check(lean, "offline-pkg", offline_pkg)
    check(lean, "downloads", downloads)
    if jit:
        check(jit, "compiled-loop", compiled_loop)
    else:
        skip("compiled-loop", "--jit-prefix")
    bundle = root / "julia-share.tar"
    for engine in BROWSERS:
        for where in ("page", "worker"):
            name = f"{engine}-{where}"
            if engine in args.browser:
                check(split or lean, name, lambda c, i: web(c, i, engine, args.browser[engine], where, bundle))
            else:
                skip(name, f"--browser {engine}=PATH")
    return write_results(out, rows, args.revision, time.monotonic() - start)


def main():
    parser = argparse.ArgumentParser(description="Smoke-test an installed WASI release over loopback.",
        epilog="Requires Linux, Bash, Python 3, Git and Node with JSPI. Browser checks also require "
               "GNU tar, pgrep and Bubblewrap with permission to create a loopback-only network namespace. "
               "Use a separate output directory per image revision. Scratch uses TMPDIR and is removed on exit.")
    parser.add_argument("--prefix", type=Path, required=True, help="lean installation to test on Node")
    parser.add_argument("--jit-prefix", type=Path, help="compiler-enabled installation")
    parser.add_argument("--split-prefix", type=Path, help="split installation, also used in browsers if supplied")
    parser.add_argument("--browser", type=browser_options, default={}, metavar="chromium=PATH,firefox=PATH",
                        help="browser executable paths (either may be omitted)")
    parser.add_argument("--node", default=os.environ.get("NODE", "node"), help="Node executable (default NODE or node)")
    parser.add_argument("--revision", default="", help="release link revision, if different from the baked commit")
    parser.add_argument("--out", type=Path, required=True, help="directory for TSV, Markdown summary and logs")
    args = parser.parse_args()
    if args.revision and not re.fullmatch(r"[0-9a-fA-F]{7,40}", args.revision):
        parser.error("--revision must be a Git commit hash")
    node = shutil.which(args.node)
    if not node:
        parser.error(f"cannot find Node executable {args.node!r}")
    args.node = os.path.abspath(node)
    with tempfile.TemporaryDirectory(prefix="wasi-smoke-") as directory:
        return matrix(args, Path(directory))


if __name__ == "__main__":
    raise SystemExit(main())
