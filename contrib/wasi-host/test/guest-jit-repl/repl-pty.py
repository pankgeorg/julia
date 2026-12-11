#!/usr/bin/env python3
# This file is a part of Julia. License is MIT: https://julialang.org/license

"""Drives the REPL of a Julia command on a new pseudo-terminal of 100 columns and 30 rows.

    repl-pty.py [--lean] [--scale S] [--transcript FILE] JITSTATS command [args...]
    repl-pty.py --eof command [args...]

The session defines, calls, redefines and calls a function, raises an error through compiled
and interpreted frames, interrupts a long compiled loop with Ctrl-C, returns to a prompt each
time and exits with Ctrl-D within EXIT_SECONDS. JITSTATS is jitstats.jl, which the session
includes to ask how each function runs. With --lean the command has no compiler: functions
stay interpreted. Each step prints its time from
its input to its expected output; the last line is "repl: pass" or "repl: FAIL ...". S scales
every deadline. With --eof, one session evaluates 1+1, checks that raw input
is enabled before the next prompt appears, and sends Ctrl-D at that prompt.
Standard error goes to the terminal too, as at a real prompt.
"""
import errno
import fcntl
import os
import pty
import re
import select
import signal
import struct
import sys
import termios
import time

PROMPT = rb"julia> "
# The REPL turns bracketed paste on when it starts reading a line in raw mode.
READY = b"\x1b[?2004h"
CONTROL = re.compile(rb"(" + re.escape(READY) + rb")|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)|\x1b\[[0-?]*[ -/]*[@-~]|\x1b[=>]")
# Julia exits at once after Ctrl-D at the prompt; work left to the host after the module has
# exited (an optimizing compilation of a function the engine is still tiering up) counts too.
EXIT_SECONDS = 10


class Failure(Exception):
    pass


class Session:
    def __init__(self, command, scale, transcript, *, keep_ready=False):
        self.scale = scale
        self.transcript = transcript
        self.keep_ready = keep_ready
        self.output = bytearray()
        self.position = 0
        self.eof = False
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            try:
                fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
                os.execvp(command[0], command)
            except OSError as error:
                print(error, file=sys.stderr, flush=True)
                os._exit(127)

    def read(self, timeout):
        if self.eof or not select.select([self.fd], [], [], timeout)[0]:
            return
        try:
            data = os.read(self.fd, 65536)
        except OSError as error:
            if error.errno != errno.EIO:
                raise
            data = b""
        self.output.extend(data)
        if self.transcript:
            self.transcript.write(data)
            self.transcript.flush()
        if len(self.output) > 4 * 1024 * 1024:
            raise Failure("terminal output exceeded 4 MiB")
        self.eof = not data

    def text(self):
        return CONTROL.sub(rb"\1" if self.keep_ready else b"", self.output).replace(b"\r\n", b"\n").replace(b"\r", b"")

    # Waits for `pattern` after what earlier steps matched; returns the text up to its end.
    def expect(self, pattern, seconds, step):
        start = time.monotonic()
        deadline = start + seconds * self.scale
        while True:
            clean = self.text()
            match = re.search(pattern, clean[self.position:])
            if match:
                seen = clean[self.position:self.position + match.end()]
                self.position += match.end()
                return seen, time.monotonic() - start
            if self.eof:
                raise Failure(f"{step}: terminal closed before the expected output")
            if time.monotonic() >= deadline:
                tail = clean[-400:].decode(errors="replace")
                raise Failure(f"{step}: timed out after {seconds * self.scale:.0f}s; last output:\n{tail}")
            self.read(min(deadline - time.monotonic(), 0.05))

    # Waits until the REPL reads input again: the n-th time it turns bracketed paste on.
    def ready(self, n, seconds, step):
        deadline = time.monotonic() + seconds * self.scale
        while self.output.count(READY) < n:
            if self.eof:
                raise Failure(f"{step}: terminal closed before the REPL read input")
            if time.monotonic() >= deadline:
                raise Failure(f"{step}: the REPL did not read input within {seconds * self.scale:.0f}s")
            self.read(min(deadline - time.monotonic(), 0.05))

    # Everything printed since the last step, once the REPL reads input again and its prompt is
    # the last output. A long input line wraps and redraws the prompt while it is echoed, so a
    # prompt alone does not end a step.
    def settle(self, n, seconds, step):
        self.ready(n, seconds, step)
        deadline = time.monotonic() + seconds * self.scale
        while not self.text().rstrip().endswith(PROMPT.rstrip()):
            if self.eof:
                raise Failure(f"{step}: terminal closed before the prompt")
            if time.monotonic() >= deadline:
                raise Failure(f"{step}: no prompt within {seconds * self.scale:.0f}s")
            self.read(min(deadline - time.monotonic(), 0.05))
        clean = self.text()
        seen = clean[self.position:]
        self.position = len(clean)
        return seen

    def send(self, data):
        deadline = time.monotonic() + 10
        while data:
            if time.monotonic() > deadline or not select.select([], [self.fd], [], 1)[1]:
                raise Failure("timed out writing to the terminal")
            data = data[os.write(self.fd, data):]

    # Sends one line and waits for the next prompt; `want` must appear in what it printed.
    def line(self, code, step, seconds=120, want=None, show=True):
        n = self.output.count(READY)
        self.send(code.encode() + b"\r")
        start = time.monotonic()
        seen = self.settle(n + 1, seconds, step)
        elapsed = time.monotonic() - start
        if want is not None and not re.search(want, seen):
            raise Failure(f"{step}: expected {want!r} in:\n{seen.decode(errors='replace')}")
        if show:
            print(f"step {step}: {elapsed:.3f}s", flush=True)
        return seen, elapsed

    def interrupt(self, code, wait, step, seconds, want):
        n = self.output.count(READY)
        self.send(code.encode() + b"\r")
        start = time.monotonic()
        end = start + wait
        while time.monotonic() < end:
            self.read(min(end - time.monotonic(), 0.05))
        sent = time.monotonic()
        self.send(b"\x03")
        seen = self.settle(n + 1, seconds, step)
        latency = time.monotonic() - sent
        if not re.search(want, seen):
            raise Failure(f"{step}: expected {want!r} in:\n{seen.decode(errors='replace')}")
        print(f"step {step}: Ctrl-C after {sent - start:.3f}s, prompt {latency:.3f}s later", flush=True)
        return seen, latency

    def finish(self, seconds):
        self.send(b"\x04")
        start = time.monotonic()
        while time.monotonic() - start < seconds * self.scale:
            done, raw = os.waitpid(self.pid, os.WNOHANG)
            if done:
                self.pid = None
                return os.waitstatus_to_exitcode(raw), time.monotonic() - start
            if self.eof:
                time.sleep(0.05)
            else:
                self.read(0.05)
        raise Failure(f"exit after Ctrl-D: timed out after {seconds * self.scale:.0f}s")

    def kill(self):
        if self.pid is not None:
            try:
                os.kill(self.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            os.waitpid(self.pid, 0)


def how(lean):
    return rb":interpreted" if lean else rb":compiled"


def check_eof(command):
    s = Session(command, 1, None, keep_ready=True)
    try:
        s.ready(1, 120, "first prompt")
        s.expect(PROMPT, 5, "first prompt")
        s.send(b"1+1\r")
        s.expect(rb"\n2\n", 30, "result")
        seen, _ = s.expect(PROMPT, 5, "prompt after result")
        if READY not in seen:
            raise Failure("the first prompt after the result appeared before raw input was ready")
        status, elapsed = s.finish(5)
        if status != 0:
            raise Failure(f"exit after Ctrl-D: status {status}")
        print(f"repl EOF: status 0 after {elapsed:.3f}s", flush=True)
    except (OSError, Failure) as error:
        print(f"repl EOF: FAIL {error}", flush=True)
        return 1
    finally:
        s.kill()
        os.close(s.fd)
    return 0


def session(s, jitstats, lean):
    start = time.monotonic()
    s.settle(1, 900, "first prompt")
    print(f"step first prompt: {time.monotonic() - start:.3f}s", flush=True)
    s.line("1+1", "first 1+1", want=rb"\n2\n")
    s.line("1+2", "second 1+2", want=rb"\n3\n")
    s.line(f'include("{jitstats}")', "include jitstats", want=rb"JITStats")

    # define, call, promote; redefine, call, promote
    s.line("f(x) = x + 1", "define f")
    s.line("f(1)", "first call f(1)", want=rb"\n2\n")
    s.line("f(2)", "second call f(2)", want=rb"\n3\n")
    s.line("JITStats.how(f, (Int,))", "f before the threshold", want=rb":interpreted")
    s.line("sum(f(i) for i in 1:40)", "f called 40 times", want=rb"\n860\n")
    s.line("JITStats.how(f, (Int,))", "f after the threshold", want=how(lean))
    s.line("f(x) = x + 2", "redefine f")
    s.line("f(1)", "call redefined f(1)", want=rb"\n3\n")
    s.line("JITStats.how(f, (Int,))", "redefined f before the threshold", want=rb":interpreted")
    s.line("sum(f(i) for i in 1:40)", "redefined f called 40 times", want=rb"\n900\n")
    s.line("JITStats.how(f, (Int,))", "redefined f after the threshold", want=how(lean))

    # a numeric loop compiled on its first call, then warm
    s.line("function sumsq(n); s = 0.0; for i in 1:n; s += sqrt(Float64(i)); end; s; end",
           "define sumsq")
    s.line("sumsq(10^6)", "first sumsq(10^6)", seconds=600, want=rb"\n6\.666671664588418e8\n")
    s.line("sumsq(10^6)", "warm sumsq(10^6)", seconds=600, want=rb"\n6\.666671664588418e8\n")
    s.line("JITStats.how(sumsq, (Int,))", "sumsq after its first call", want=how(lean))

    # an error through a compiled callee and an interpreted caller
    s.line('inner(x) = x > 0 ? error("boom ", x) : x', "define inner")
    # Called directly: a compiled caller would inline it and stop counting its entries.
    calls = ", ".join(f"inner(-{i})" for i in range(1, 41))
    s.line(f"+({calls})", "inner called 40 times", want=rb"\n-820\n")
    s.line("JITStats.how(inner, (Int,))", "inner after the threshold", want=how(lean))
    s.line("outer(x) = inner(x) + 1", "define outer")
    seen, _ = s.line("outer(7)", "error from outer(7)", want=rb"ERROR: boom 7")
    trace = seen.partition(b"Stacktrace:")[2]
    for frame in (rb"(?m)^\s*\[\d+\] inner\(", rb"(?m)^\s*\[\d+\] outer\("):
        if not re.search(frame, trace):
            raise Failure(f"backtrace has no frame matching {frame!r}:\n{seen.decode(errors='replace')}")
    print("step backtrace: inner and outer frames present", flush=True)
    s.line("JITStats.how(outer, (Int,))", "outer after one call", want=rb":interpreted")
    s.line("outer(-1)", "outer(-1) after the error", want=rb"\n0\n")

    # Ctrl-C during a long compiled loop
    s.line("spin(n) = (s = 0; for i in 1:n; s = xor(s, i * i); end; s)", "define spin")
    s.line("spin(10)", "first spin(10)", want=rb"\n101\n")
    s.line("JITStats.how(spin, (Int,))", "spin after its first call", want=how(lean))
    s.interrupt("spin(10^15)", 3.0, "Ctrl-C in a running loop", 120, rb"InterruptException")
    s.line("spin(10)", "spin(10) after the interrupt", want=rb"\n101\n")

    s.line("JITStats.report()", "statistics", want=rb"JITSTATS")
    status, elapsed = s.finish(EXIT_SECONDS)
    if status != 0:
        raise Failure(f"exit after Ctrl-D: status {status}")
    print(f"step exit: status 0 after {elapsed:.3f}s", flush=True)


def main():
    args = sys.argv[1:]
    if args and args[0] == "--eof":
        return check_eof(args[1:])
    lean = False
    scale = 1.0
    transcript = None
    while args and args[0].startswith("--"):
        if args[0] == "--lean":
            lean = True
            args = args[1:]
        elif args[0] == "--scale":
            scale = float(args[1])
            args = args[2:]
        elif args[0] == "--transcript":
            transcript = open(args[1], "wb")
            args = args[2:]
        else:
            break
    jitstats, command = args[0], args[1:]
    s = Session(command, scale, transcript)
    try:
        session(s, jitstats, lean)
    except (OSError, Failure) as error:
        print(f"repl: FAIL {error}", flush=True)
        return 1
    finally:
        s.kill()
        clean = s.text()
        stats = re.findall(rb"JITSTATS [^\n]*", clean)
        if stats:
            print(stats[-1].decode(errors="replace"), flush=True)
    if re.search(rb"(?m)^(?:fatal:|host:|WARNING: )", s.text()):
        print("repl: FAIL a fatal, host or warning diagnostic on the terminal", flush=True)
        return 1
    print("repl: pass", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
