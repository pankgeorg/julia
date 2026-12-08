"""Make an object that exceeds the chunk budget only after adding elements."""
import sys
from pathlib import Path


def uleb(value):
    payload = bytearray()
    while value >= 128:
        payload.append((value & 127) | 128)
        value >>= 7
    payload.append(value)
    return bytes(payload)


def sized(payload):
    return uleb(len(payload)) + payload


def section(kind, payload):
    return bytes([kind]) + sized(payload)


def make_object(width, padding):
    count = 128
    memory = b'\x02' + bytes([4 if width == 64 else 0]) + b'\x00'
    imports = b'\x01' + sized(b'env') + sized(b'__linear_memory') + memory
    body = sized(b'\x00' + b'\x01' * padding + b'\x0b')
    code = uleb(count) + body + sized(b'\x00\x0b') * (count - 1)
    symbols = b'\x01\x00\x00\x00' + sized(b'fixture_entry')
    return (b'\x00asm\x01\x00\x00\x00' + section(1, b'\x01\x60\x00\x00') + section(2, imports)
            + section(3, uleb(count) + b'\x00' * count) + section(10, code)
            + section(0, sized(b'linking') + b'\x02' + section(8, symbols)))


width = int(sys.argv[1])
budget = 1024 * 1024
padding = budget - len(make_object(width, 0))
result = make_object(width, padding)
result = make_object(width, padding - (len(result) - budget))
assert len(result) == budget
Path(sys.argv[2]).write_bytes(result)
