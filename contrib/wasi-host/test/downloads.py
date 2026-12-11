#!/usr/bin/env python3
# This file is a part of Julia. License is MIT: https://julialang.org/license

"""Check loopback Downloads on an installed Julia command (pass the command as argv[1])."""

from contextlib import ExitStack
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
import shutil
from pathlib import Path
import ssl
import subprocess
import sys
import tempfile
import threading
import time


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == "/redirect":
            self.send_response(302)
            self.send_header("Location", "/body")
            self.end_headers()
        elif self.path == "/stall":
            # Stay open long enough for the guest's request timeout to fire.
            time.sleep(2)
        elif self.path == "/body":
            body = b"loopback\n" * 1024
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        else:
            self.send_error(404)

    def log_message(self, *_):
        pass


def serve(stack, tls=None):
    server = stack.enter_context(ThreadingHTTPServer(("127.0.0.1", 0), Handler))
    if tls is not None:
        server.socket = tls.wrap_socket(server.socket, server_side=True)
    thread = threading.Thread(target=server.serve_forever)
    thread.start()
    stack.callback(thread.join)
    stack.callback(server.shutdown)
    scheme = "http" if tls is None else "https"
    return f"{scheme}://127.0.0.1:{server.server_port}"


def main():
    if shutil.which("openssl") is None:
        print("SKIP: no openssl command to make the loopback certificate")
        return
    with ExitStack() as stack:
        tmp = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        cert, key = tmp / "cert.pem", tmp / "key.pem"
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                        "-subj", "/CN=127.0.0.1", "-days", "1",
                        "-addext", "subjectAltName=IP:127.0.0.1",
                        "-keyout", key, "-out", cert], check=True, capture_output=True)
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(cert, key)
        http, https = serve(stack), serve(stack, tls)
        env = os.environ.copy()
        for name in ("JULIA_SSL_CA_ROOTS_PATH", "JULIA_SSL_NO_VERIFY_HOSTS",
                     "JULIA_NO_VERIFY_HOSTS", "SSL_CERT_FILE", "SSL_CERT_DIR"):
            env.pop(name, None)
        env["JULIA_PKG_OFFLINE"] = "true"
        env["JULIA_PKG_SERVER"] = "http://127.0.0.1:9"
        for name in ("http_proxy", "https_proxy", "all_proxy", "ftp_proxy"):
            env[name] = env[name.upper()] = "http://127.0.0.1:9"
        env["no_proxy"] = env["NO_PROXY"] = "127.0.0.1,localhost"
        guest = Path(__file__).with_suffix(".jl").resolve()
        result = subprocess.run([sys.argv[1], "--startup-file=no", "--compiled-modules=existing",
                                 guest, http, https, cert], env=env, text=True,
                                capture_output=True, timeout=90)
        print(result.stdout, end="")
        if result.returncode:
            print(result.stderr, file=sys.stderr, end="")
            raise SystemExit(result.returncode)
        errors = [line for line in result.stderr.splitlines() if "Error: curl_easy_setopt:" in line]
        if "HAS_SSH defined: true" not in result.stdout.splitlines():
            # Downloads without the SSH capability test sets SSH options libcurl may not know.
            print(f"SKIP: {len(errors)} curl_easy_setopt diagnostics not checked; "
                  "this Downloads sets SSH options unconditionally")
            return
        if errors:
            print(*errors, sep="\n", file=sys.stderr)
            raise SystemExit(f"{len(errors)} curl_easy_setopt diagnostics")
        print("No curl_easy_setopt diagnostics")


if __name__ == "__main__":
    main()
