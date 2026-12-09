# This file is a part of Julia. License is MIT: https://julialang.org/license

# Runs a command and, each time it prints "START name", sends it SIGINT DELAY
# seconds later, unless the name ends in "-deleted" or in "-self" (a case that
# raises its own interrupt); for each "END name" it
# prints the milliseconds from that SIGINT to the line:
#
#   python3 interrupt.py DELAY TIMEOUT command [args...]
#
# Prints the command's output as it comes, then "status N"; exits 1 if the
# command does not finish within the timeout.

import os
import select
import signal
import subprocess
import sys
import time

delay, timeout = float(sys.argv[1]), float(sys.argv[2])
p = subprocess.Popen(sys.argv[3:], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
fd = p.stdout.fileno()
deadline = time.monotonic() + timeout
buf = b""
send_at = sent_at = None
while time.monotonic() < deadline:
    if send_at is not None and time.monotonic() >= send_at:
        os.kill(p.pid, signal.SIGINT)
        sent_at, send_at = time.monotonic(), None
    wait = 0.05 if send_at is None else max(0.0, min(0.05, send_at - time.monotonic()))
    r, _, _ = select.select([fd], [], [], wait)
    if not r:
        continue
    data = os.read(fd, 4096)
    if not data:
        break
    buf += data
    while b"\n" in buf:
        line, buf = buf.split(b"\n", 1)
        text = line.decode(errors="replace")
        print(text, flush=True)
        words = text.split()
        if len(words) >= 2 and words[0] == "START" and not words[1].endswith(("-deleted", "-self")):
            send_at = time.monotonic() + delay
        elif len(words) >= 2 and words[0] == "END" and sent_at is not None:
            print("latency %s: %.1f ms from SIGINT" % (words[1], (time.monotonic() - sent_at) * 1000), flush=True)
            sent_at = None
try:
    status = p.wait(max(0.0, deadline - time.monotonic()))
except subprocess.TimeoutExpired:
    p.kill()
    print("timeout")
    sys.exit(1)
print("status %d" % status)
