# This file is a part of Julia. License is MIT: https://julialang.org/license

# Runs a command on a new pseudo-terminal of 100 columns and 30 rows. When the
# command prints "ready", sends it one "x" with no newline (which a program
# reads only in raw mode). Prints what the command wrote and exits with its
# status, or 1 if it does not finish within the timeout.
#
#   python3 pty-run.py TIMEOUT command [args...]

import fcntl
import os
import pty
import select
import struct
import sys
import termios
import time

timeout = float(sys.argv[1])
argv = sys.argv[2:]

pid, fd = pty.fork()
if pid == 0:
    fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
    os.execvp(argv[0], argv)

out = b""
sent = False
deadline = time.monotonic() + timeout
status = None
while time.monotonic() < deadline:
    r, _, _ = select.select([fd], [], [], 0.1)
    if r:
        try:
            data = os.read(fd, 4096)
        except OSError:
            data = b""
        if not data:
            break
        out += data
        if not sent and b"ready" in out:
            os.write(fd, b"x")
            sent = True
    done, st = os.waitpid(pid, os.WNOHANG)
    if done:
        status = st
        while True:
            r, _, _ = select.select([fd], [], [], 0.1)
            if not r:
                break
            try:
                data = os.read(fd, 4096)
            except OSError:
                break
            if not data:
                break
            out += data
        break

while status is None and time.monotonic() < deadline:
    done, st = os.waitpid(pid, os.WNOHANG)
    if done:
        status = st
    else:
        time.sleep(0.05)

sys.stdout.write(out.decode(errors="replace").replace("\r\n", "\n"))
if status is None:
    try:
        os.kill(pid, 9)
        os.waitpid(pid, 0)
    except OSError:
        pass
    sys.stdout.write("pty-run: timed out\n")
    sys.exit(1)
sys.exit(os.waitstatus_to_exitcode(status))
