# This file is a part of Julia. License is MIT: https://julialang.org/license
#
# Runs `t6-abi stdout` with standard output a non-blocking pipe that nobody
# reads for the first 1.5 s, then reads it all. Exits non-zero if the module
# fails or the bytes read are not the 4 MiB it wrote.
#
#   python3 backpressure.py NODE HOSTDIR t6-abi.wasm

import fcntl, os, subprocess, sys, time

node, host, wasm = sys.argv[1:4]
here = os.path.dirname(os.path.abspath(__file__))
r, w = os.pipe()
fcntl.fcntl(w, fcntl.F_SETFL, fcntl.fcntl(w, fcntl.F_GETFL) | os.O_NONBLOCK)
p = subprocess.Popen([node, os.path.join(here, 'abi-driver.mjs'), host, wasm, 'stdout'],
                     stdin=subprocess.DEVNULL, stdout=w)
os.close(w)
time.sleep(1.5)
total = 0
while True:
    b = os.read(r, 1 << 16)
    if not b:
        break
    total += len(b)
status = p.wait()
print(f'read {total} bytes; module exit status {status}')
sys.exit(0 if status == 0 and total == 4 << 20 else 1)
