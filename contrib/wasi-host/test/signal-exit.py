# This file is a part of Julia. License is MIT: https://julialang.org/license

import argparse
import concurrent.futures
import csv
import os
from pathlib import Path
import re
import resource
import selectors
import signal
import subprocess
import tempfile
import time


def run_case(command, case, cwd, ready_limit=None):
    sender, state, signum, exit_on_int, count = case
    argv = [*command, *map(str, case)]
    with tempfile.TemporaryDirectory() as work:
        # start_new_session invokes setsid before exec. The only process
        # this driver can signal is the child it started.
        proc = subprocess.Popen(
            argv, cwd=cwd or work, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, start_new_session=True,
        )
        output = {"stdout": b"", "stderr": b""}
        start = time.monotonic()
        ready = None
        sends = 0
        closed = False
        timed_out = False
        try:
            with selectors.DefaultSelector() as streams:
                streams.register(proc.stdout, selectors.EVENT_READ, "stdout")
                streams.register(proc.stderr, selectors.EVENT_READ, "stderr")
                while streams.get_map() or proc.poll() is None:
                    now = time.monotonic()
                    if now - start > 20 or (ready_limit is not None and ready is not None
                                            and now - ready > ready_limit):
                        timed_out = True
                        break
                    if ready is not None:
                        if sender == "external" and sends < count and now - ready >= 0.06 + 0.04 * sends:
                            proc.send_signal(signum)
                            sends += 1
                        if state == "read" and not closed and now - ready >= 0.3:
                            proc.stdin.close()
                            closed = True
                    for key, _ in streams.select(0.02):
                        data = os.read(key.fd, 65536)
                        if data:
                            output[key.data] += data
                        else:
                            streams.unregister(key.fileobj)
                    if ready is None and re.search(rb"^ready(?:\||$)", output["stderr"], re.M):
                        ready = time.monotonic()
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.wait()
            for pipe in (proc.stdin, proc.stdout, proc.stderr):
                pipe.close()
        err = output["stderr"].decode(errors="replace")
        path = re.search(r"^ready\|(.+)$", err, re.M)
        child = re.search(r"^child exitcode=(-?\d+) termsignal=(\d+)$", err, re.M)
        hook = re.search(r"^atexit=(-?\d+)$", err, re.M)
        return {
            "sender": sender, "state": state, "signal": signum, "exit_on_int": exit_on_int,
            "count": count, "rc": proc.returncode, "ready": ready is not None,
            "child_exitcode": int(child[1]) if child else "",
            "child_termsignal": int(child[2]) if child else "",
            "hook": int(hook[1]) if hook else "",
            "stdout": b"buffered stdout" in output["stdout"],
            "temp_removed": not Path(path[1]).exists() if path else "",
            "finalizer": bool(re.search(r"^finalizer$", err, re.M)),
            "interrupt": "InterruptException" in err,
            "quit_trace": bool(re.search(r"signal (?:\(3\)|3):", err)),
            "time_after_ready": round(time.monotonic() - ready, 3) if ready is not None else "",
            "timeout": timed_out, "stderr": err.replace("\n", " | "),
        }


def matrix():
    for sender in ("external", "managed", "raise", "kill"):
        for state in ("wait", "poll", "read", "foreign"):
            for sig in (signal.SIGTERM, signal.SIGHUP, signal.SIGQUIT, signal.SIGPIPE,
                        signal.SIGUSR1, signal.SIGUSR2):
                yield sender, state, int(sig), 1, 1
            for exit_on_int in (0, 1):
                for count in (1, 5):
                    yield sender, state, int(signal.SIGINT), exit_on_int, count


def check_drain(command, cwd):
    failed = []
    for mode in ("timeout", "external repeat", "self repeat"):
        count = 2 if mode == "self repeat" else 1
        read_fd, write_fd = os.pipe2(os.O_NONBLOCK | os.O_CLOEXEC)
        try:
            while True:
                try:
                    os.write(write_fd, bytes(4096))
                except BlockingIOError:
                    break
            with subprocess.Popen(
                [*command, "kill", "drain", str(int(signal.SIGTERM)), "1", str(count)],
                cwd=cwd, stdout=write_fd, stderr=subprocess.PIPE, start_new_session=True,
            ) as proc:
                output = b""
                ready = None
                sent = False
                start = time.monotonic()
                try:
                    with selectors.DefaultSelector() as streams:
                        streams.register(proc.stderr, selectors.EVENT_READ)
                        while time.monotonic() - start < 8:
                            if not streams.select(0.1):
                                continue
                            data = os.read(proc.stderr.fileno(), 4096)
                            if not data:
                                break
                            output += data
                            if ready is None and b"ready\n" in output:
                                ready = time.monotonic()
                            if mode == "external repeat" and b"draining\n" in output and not sent:
                                proc.send_signal(signal.SIGTERM)
                                sent = True
                    proc.wait(timeout=0.1)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
                elapsed = time.monotonic() - ready if ready is not None else -1
                within_bound = (0.8 <= elapsed < 1.8) if mode == "timeout" else (0 <= elapsed < 0.8)
                drained = b"draining\n" in output
                if (proc.returncode == 143 and within_bound and drained == (count == 1)
                        and (mode != "external repeat" or sent)):
                    print("ok unread stdout", mode, f"{elapsed:.3f}s")
                else:
                    failed.append((mode, proc.returncode, elapsed, output))
        finally:
            os.close(write_fd)
            os.close(read_fd)
    return failed


def check(command, julia, cwd):
    cases = [
        ("raise", "wait", int(signal.SIGTERM), 1, 1),
        ("kill", "wait", int(signal.SIGHUP), 1, 1),
        ("external", "wait", int(signal.SIGHUP), 1, 1),
        ("managed", "wait", int(signal.SIGHUP), 1, 1),
        ("external", "poll", int(signal.SIGQUIT), 1, 1),
        ("external", "read", int(signal.SIGTERM), 1, 1),
        ("managed", "wait", int(signal.SIGTERM), 1, 1),
        ("managed", "wait", int(signal.SIGINT), 1, 1),
    ]
    if julia:
        cases.extend([("external", "foreign", int(signal.SIGTERM), 1, 1),
                      ("external", "locked", int(signal.SIGTERM), 1, 1),
                      ("kill", "observed", int(signal.SIGHUP), 1, 1)])
    else:
        cases.append(("kill", "inhibited", int(signal.SIGTERM), 1, 1))
    failed = []
    for case in cases:
        row = run_case(command, case, cwd)
        sig = row["signal"]
        cleanup = sig != signal.SIGHUP or row["state"] == "observed"
        expected = row["ready"] and not row["timeout"] and row["stdout"] == cleanup
        if row["sender"] == "managed":
            expected &= row["rc"] == 0 and row["child_exitcode"] == 0 and row["child_termsignal"] == sig
        elif sig == signal.SIGHUP and row["sender"] == "external":
            expected &= row["rc"] == -sig
        else:
            expected &= row["rc"] == 128 + sig
        if row["state"] == "locked":
            expected &= "lock held at exit=false" in row["stderr"]
        if row["state"] == "inhibited":
            expected &= "exit deferred while finalizers inhibited" in row["stderr"]
        if row["state"] == "read" and not julia:
            expected &= "read=-1 errno=27" in row["stderr"]
        if sig == signal.SIGQUIT:
            expected &= row["quit_trace"]
            if julia:
                expected &= "loop_without_yield at" in row["stderr"]
        if julia:
            if cleanup:
                expected &= row["hook"] == 128 + sig and row["temp_removed"] and row["finalizer"]
            else:
                expected &= row["hook"] == "" and not row["temp_removed"] and not row["finalizer"]
        if expected:
            print("ok", case)
        else:
            failed.append(row)
    if not julia:
        for sig in (signal.SIGUSR1, signal.SIGUSR2):
            for sender in ("raise", "kill", "external", "managed"):
                case = (sender, "wait", int(sig), 1, 1)
                row = run_case(command, case, cwd)
                expected = row["ready"] and not row["timeout"] and row["stdout"] and row["rc"] == 0
                if sender == "managed":
                    expected &= row["child_exitcode"] == 0 and row["child_termsignal"] == 0
                if expected:
                    print("ok continued after unwatched user signal", case)
                else:
                    failed.append(row)
        failed.extend(check_drain(command, cwd))
        for sender, count in (("raise", 1), ("external", 2)):
            row = run_case(command, (sender, "held", int(signal.SIGTERM), 1, count), cwd)
            elapsed = row["time_after_ready"]
            deadline_ok = elapsed and (0.9 <= elapsed < 1.8 if count == 1 else elapsed < 0.9)
            if row["rc"] == 143 and row["ready"] and deadline_ok and not row["stdout"]:
                print("ok forced termination", sender, count, f"{elapsed:.3f}s")
            else:
                failed.append(row)
        short_grace = [*command[:-1], "--signal-exit-grace-ms=250", command[-1]]
        row = run_case(short_grace, ("raise", "held", int(signal.SIGTERM), 1, 1), cwd)
        elapsed = row["time_after_ready"]
        if row["rc"] == 143 and row["ready"] and 0.18 <= elapsed < 0.8 and not row["stdout"]:
            print("ok configured grace period", f"{elapsed:.3f}s")
        else:
            failed.append(row)
        row = run_case(command, ("external", "busy", int(signal.SIGTERM), 1, 2), cwd, 1.3)
        if row["rc"] == -signal.SIGKILL and row["ready"] and row["timeout"] and not row["stdout"]:
            print("ok a no-poll loop needs termination from outside")
        else:
            failed.append(row)
    for row in failed:
        print("FAIL", row)
    return bool(failed)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--julia", action="store_true")
    parser.add_argument("--cwd", type=Path)
    parser.add_argument("--matrix", type=Path)
    parser.add_argument("--jobs", type=int, default=1)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = [str(Path(arg).resolve()) if Path(arg).is_file() else arg for arg in args.command[1:]]
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    if args.matrix:
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool, args.matrix.open("w") as out:
            rows = pool.map(lambda case: run_case(command, case, args.cwd), matrix())
            writer = None
            for row in rows:
                if writer is None:
                    writer = csv.DictWriter(out, fieldnames=row)
                    writer.writeheader()
                writer.writerow(row)
                out.flush()
        return 0
    return check(command, args.julia, args.cwd)


if __name__ == "__main__":
    raise SystemExit(main())
