#!/usr/bin/env python3
# This file is a part of Julia. License is MIT: https://julialang.org/license

"""Package the active data segments of a linked WASI command separately."""

import argparse
import hashlib
import json
import mmap
from pathlib import Path
import tempfile


HEADER = b'\0asm\1\0\0\0'
MARKER = b'julia.image_data'
BLOCK = 1024 * 1024
MAX_SAFE = (1 << 53) - 1


class Reader:
    def __init__(self, source, start, end):
        self.source = source
        self.pos = start
        self.end = end

    def take(self, size):
        if size > self.end - self.pos:
            raise ValueError('truncated WebAssembly section')
        start = self.pos
        self.pos += size
        return start

    def byte(self):
        return self.source[self.take(1)]

    def leb(self, bits=32, signed=False):
        result = 0
        for shift in range(0, bits, 7):
            byte = self.byte()
            result |= (byte & 127) << shift
            if byte < 128:
                if signed and byte & 64:
                    result -= 1 << (shift + 7)
                low, high = (-(1 << (bits - 1)), 1 << (bits - 1)) if signed else (0, 1 << bits)
                if low <= result < high:
                    return result
                break
        raise ValueError('invalid WebAssembly LEB128')

    def name(self):
        size = self.leb()
        start = self.take(size)
        return self.source[start:start + size]

    def finish(self):
        if self.pos != self.end:
            raise ValueError('unexpected bytes in WebAssembly section')

    def ref_type(self, kind):
        if kind in (0x63, 0x64):
            self.leb(33, signed=True)
        elif not 0x65 <= kind <= 0x73:
            raise ValueError('unsupported WebAssembly reference type')

    def limits(self):
        flags = self.leb()
        if flags not in (0, 1, 4, 5):
            raise ValueError('unsupported WebAssembly limits flags')
        bits = 64 if flags & 4 else 32
        minimum = self.leb(bits)
        if flags & 1 and self.leb(bits) < minimum:
            raise ValueError('invalid WebAssembly limits')
        return bits, minimum


def check_imports(reader):
    for _ in range(reader.leb()):
        reader.name()
        reader.name()
        kind = reader.byte()
        if kind == 0:
            reader.leb()
        elif kind == 1:
            reader.ref_type(reader.byte())
            reader.limits()
        elif kind == 2:
            raise ValueError('imported memory is unsupported')
        elif kind == 3:
            value_type = reader.byte()
            if value_type not in range(0x7b, 0x80):
                reader.ref_type(value_type)
            if reader.byte() not in (0, 1):
                raise ValueError('unsupported WebAssembly global type')
        elif kind == 4:
            if reader.byte() != 0:
                raise ValueError('unsupported WebAssembly tag type')
            reader.leb()
        else:
            raise ValueError('unsupported WebAssembly import kind')
    reader.finish()


def read_extents(reader, bits, initial_bytes):
    extents = []
    for _ in range(reader.leb()):
        mode = reader.leb()
        if mode == 1:
            raise ValueError('passive data segments are unsupported')
        if mode not in (0, 2) or (mode == 2 and reader.leb() != 0):
            raise ValueError('unsupported data segment memory or mode')
        if reader.byte() != (0x42 if bits == 64 else 0x41):
            raise ValueError('data offset must be a constant of the memory address type')
        offset = reader.leb(bits, signed=True) % (1 << bits)
        if reader.byte() != 0x0b:
            raise ValueError('data offset must be a single constant')
        length = reader.leb()
        if offset + length > initial_bytes:
            raise ValueError('data segment exceeds initial memory')
        extents.append((offset, length, reader.take(length)))
    reader.finish()
    return extents


def read_module(source, separate_debug):
    if source[:len(HEADER)] != HEADER:
        raise ValueError('expected a WebAssembly core module')
    code, debug, extents = [], [], []
    reader = Reader(source, len(HEADER), len(source))
    seen = set()
    pages = bits = 0
    exported = False
    while reader.pos < reader.end:
        start = reader.pos
        kind = reader.byte()
        size = reader.leb()
        payload = reader.take(size)
        body = Reader(source, payload, reader.pos)
        if kind:
            if kind in seen or kind > 13:
                raise ValueError(f'unsupported or duplicate WebAssembly section {kind}')
            seen.add(kind)
        if kind == 0:
            name = body.name()
            if name in (MARKER, b'linking') or name.startswith(b'reloc.'):
                raise ValueError(f'expected an unsplit linked module, found {name!r}')
            if separate_debug and (name == b'name' or name.startswith((b'.debug_', b'.zdebug_'))):
                debug.append((start, reader.pos))
                continue
        elif kind == 2:
            check_imports(body)
        elif kind == 5:
            if body.leb() != 1:
                raise ValueError('expected exactly one defined memory')
            bits, pages = body.limits()
            body.finish()
            if pages * 65536 > MAX_SAFE:
                raise ValueError('initial memory exceeds the host address range')
        elif kind == 7:
            for _ in range(body.leb()):
                name, export_kind, index = body.name(), body.byte(), body.leb()
                if name == b'memory':
                    exported = export_kind == 2 and index == 0
            body.finish()
        elif kind == 8:
            raise ValueError('a WebAssembly start section can run before image data is loaded')
        elif kind == 12:
            raise ValueError('a data-count section may be required by the code')
        elif kind == 11:
            if not bits:
                raise ValueError('data section precedes the memory definition')
            extents = read_extents(body, bits, pages * 65536)
            continue
        code.append((start, reader.pos))
    if not bits or not exported:
        raise ValueError('expected one defined memory exported as "memory"')
    return code, debug, extents, pages


def uleb(value):
    out = bytearray()
    while value >= 128:
        out.append((value & 127) | 128)
        value >>= 7
    out.append(value)
    return bytes(out)


def write_range(target, source, start, end, digest=None):
    for at in range(start, end, BLOCK):
        data = source[at:min(at + BLOCK, end)]
        target.write(data)
        if digest is not None:
            digest.update(data)


def write_chunks(source, extents, chunk_size, directory, prefix):
    chunks = []
    pending = directory / 'chunk'
    remaining = sum(length for _, length, _ in extents)
    ranges = iter((start, length) for _, length, start in extents if length)
    start, available = next(ranges, (0, 0))
    while remaining:
        size = min(remaining, chunk_size)
        digest = hashlib.sha256()
        with pending.open('wb') as target:
            left = size
            while left:
                count = min(left, available)
                write_range(target, source, start, start + count, digest)
                start += count
                available -= count
                left -= count
                if not available:
                    start, available = next(ranges, (0, 0))
        sha256 = digest.hexdigest()
        name = f'{prefix}.data.{len(chunks):06d}.{sha256}.bin'
        pending.rename(directory / name)
        chunks.append(dict(name=name, size=size, sha256=sha256))
        remaining -= size
    return chunks


def encoded(value):
    return (json.dumps(value, sort_keys=True, indent=2) + '\n').encode()


def manifest_identity(manifest):
    fields = [manifest['version'], manifest['initial_pages'],
              [[c['name'], c['size'], c['sha256']] for c in manifest['chunks']],
              [[e['offset'], e['length']] for e in manifest['extents']]]
    return hashlib.sha256(json.dumps(fields, ensure_ascii=False, separators=(',', ':')).encode()).digest()


def split(source, output, size, separate_debug):
    if any(ord(c) < 32 or c in ':\\' for c in output.name):
        raise ValueError('output name contains an unsupported character')
    with source.open('rb') as file, mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ) as data:
        code, debug, extents, pages = read_module(data, separate_debug)
        with tempfile.TemporaryDirectory(dir=output.parent) as temp:
            directory = Path(temp)
            chunks = write_chunks(data, extents, size, directory, output.name)
            manifest = dict(version=2, initial_pages=pages, chunks=chunks,
                            extents=[dict(offset=offset, length=length) for offset, length, _ in extents])
            identity = manifest_identity(manifest)
            marker = uleb(len(MARKER)) + MARKER + identity
            digest = hashlib.sha256()
            with (directory / output.name).open('wb') as target:
                prefix = HEADER + b'\0' + uleb(len(marker)) + marker
                target.write(prefix)
                digest.update(prefix)
                for start, end in code:
                    write_range(target, data, start, end, digest)
                manifest['code'] = dict(size=target.tell(), sha256=digest.hexdigest())
            debug_name = output.name + '.debug.wasm'
            if separate_debug:
                with (directory / debug_name).open('wb') as target:
                    target.write(HEADER)
                    for start, end in debug:
                        write_range(target, data, start, end)
            manifest_name = output.name + '.data.json'
            (directory / manifest_name).write_bytes(encoded(manifest))
            for name in [*(chunk['name'] for chunk in chunks),
                         *([debug_name] if separate_debug else []), output.name, manifest_name]:
                (directory / name).replace(output.parent / name)
    keep = {chunk['name'] for chunk in chunks}
    for path in output.parent.iterdir():
        if path.name.startswith(output.name + '.data.') and path.suffix == '.bin' and path.name not in keep:
            ordinal, dot, digest = path.name[len(output.name + '.data.'):-4].partition('.')
            if dot and ordinal.isascii() and ordinal.isdigit() and len(digest) == 64 and all(
                    c in '0123456789abcdef' for c in digest):
                path.unlink()
    if not separate_debug:
        output.with_name(debug_name).unlink(missing_ok=True)


def chunk_size(value):
    if value == 'single':
        return MAX_SAFE
    if not value.isascii() or not value.isdecimal() or not 1 <= int(value) <= MAX_SAFE:
        raise argparse.ArgumentTypeError('expected "single" or a positive byte count')
    return int(value)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('input', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--chunk-size', type=chunk_size, default='single', metavar='BYTES',
                        help='maximum bytes per data file, or "single" (default)')
    parser.add_argument('--separate-debug', action='store_true', help='save DWARF and names to OUTPUT.debug.wasm')
    args = parser.parse_args()
    try:
        split(args.input, args.output, args.chunk_size, args.separate_debug)
    except (OSError, ValueError) as error:
        parser.exit(1, f'{parser.prog}: {error}\n')


if __name__ == '__main__':
    main()
