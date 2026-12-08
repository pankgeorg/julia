# This file is a part of Julia. License is MIT: https://julialang.org/license

# Runs a command and interrupts it 0.5 s after it prints "waiting":
#
#   python3 interrupt-run.py signal GAPS TIMEOUT command [args...]
#       sends SIGINT once, then once more after each of the comma-separated
#       GAPS (seconds; "-" for none); standard input is a pipe nobody
#       writes, output a pipe
#   python3 interrupt-run.py stalled GAPS TIMEOUT command [args...]
#       as signal, but standard output is a pipe nobody reads; what the
#       command writes to standard error is shown
#   python3 interrupt-run.py char TIMEOUT command [args...]
#       runs the command on a new pseudo-terminal and types the interrupt
#       character (^C) once
#
# Prints what the command wrote, then "status N" (its exit status) or
# "signal N" (the signal that ended it), and exits 0; exits 1 if the command
# does not finish within the timeout.

import os
import pty
import select
import signal
import subprocess
import sys
import time

mode = sys.argv[1]
if mode in ("signal", "stalled"):
    gaps = [] if sys.argv[2] == "-" else [float(g) for g in sys.argv[2].split(",")]
    count, timeout = len(gaps) + 1, float(sys.argv[3])
    argv = sys.argv[4:]
    if mode == "signal":
        p = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        fd = p.stdout.fileno()
    else:
        p = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        fd = p.stderr.fileno()
    pid = p.pid
    mode = "signal"
else:
    timeout = float(sys.argv[2])
    argv = sys.argv[3:]
    pid, fd = pty.fork()
    if pid == 0:
        os.execvp(argv[0], argv)

out = b""
sent = 0
next_send = None
deadline = time.monotonic() + timeout
status = None
while time.monotonic() < deadline:
    r, _, _ = select.select([fd], [], [], 0.05)
    if r:
        try:
            data = os.read(fd, 4096)
        except OSError:
            data = b""
        out += data
        if not data:
            break
    # The command prints "waiting" just before it waits: give it time to.
    if next_send is None and b"waiting" in out:
        next_send = time.monotonic() + 0.5
    if mode == "signal" and next_send is not None and sent < count and time.monotonic() >= next_send:
        os.kill(pid, signal.SIGINT)
        sent += 1
        next_send = time.monotonic() + (gaps[sent - 1] if sent <= len(gaps) else 0)
    if mode == "char" and next_send is not None and sent == 0 and time.monotonic() >= next_send:
        os.write(fd, b"\x03")
        sent = 1

while status is None and time.monotonic() < deadline:
    done, st = os.waitpid(pid, os.WNOHANG)
    if done:
        status = st
    else:
        time.sleep(0.05)

sys.stdout.write(out.decode(errors="replace").replace("\r\n", "\n"))
if status is None:
    os.kill(pid, signal.SIGKILL)
    os.waitpid(pid, 0)
    print("interrupt-run: timed out")
    sys.exit(1)
if os.WIFSIGNALED(status):
    print(f"signal {os.WTERMSIG(status)}")
else:
    print(f"status {os.WEXITSTATUS(status)}")
