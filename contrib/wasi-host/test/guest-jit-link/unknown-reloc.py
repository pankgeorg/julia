"""Replace the first code relocation with an unassigned relocation kind."""
import sys
from pathlib import Path

data = bytearray(Path(sys.argv[1]).read_bytes())
pos = 8


def leb():
    global pos
    out = shift = 0
    while True:
        byte = data[pos]
        pos += 1
        out |= (byte & 127) << shift
        if byte < 128:
            return out
        shift += 7


while pos < len(data):
    kind = data[pos]
    pos += 1
    size = leb()
    end = pos + size
    if kind == 0:
        length = leb()
        if data[pos:pos + length] == b"reloc.CODE":
            pos += length
            leb()
            assert leb() > 0 and data[pos] < 128
            data[pos] = 127
            Path(sys.argv[2]).write_bytes(data)
            break
    pos = end
else:
    raise SystemExit("missing reloc.CODE")
