"""Corrupt a width-matched Clang object without changing its other records."""
import sys
from pathlib import Path

source = Path(sys.argv[1]).read_bytes()
out = Path(sys.argv[2])
pos = 8


def leb():
    global pos
    out = shift = 0
    while True:
        byte = source[pos]
        pos += 1
        out |= (byte & 127) << shift
        if byte < 128:
            return out
        shift += 7


def replace(start, end, value):
    payload = bytearray()
    for _ in range(end - start - 1):
        payload.append((value & 127) | 128)
        value >>= 7
    payload.append(value)
    return source[:start] + payload + source[end:]


(out / 'truncated.o').write_bytes(source[:-1])
while pos < len(source):
    kind = source[pos]
    pos += 1
    size = leb()
    end = pos + size
    if kind == 0:
        length = leb()
        name = source[pos:pos + length]
        pos += length
        if name == b'linking':
            leb()  # version
            pos += 1  # subsection kind
            start = pos
            leb()
            (out / 'bad-subsection.o').write_bytes(replace(start, pos, end - pos + 1))
        elif name == b'reloc.CODE':
            leb()  # target section
            assert leb() > 0
            start = pos
            leb()
            (out / 'unknown-reloc.o').write_bytes(replace(start, pos, 127))
            leb()  # offset
            start = pos
            leb()
            (out / 'bad-reloc-index.o').write_bytes(replace(start, pos, 127))
    pos = end
