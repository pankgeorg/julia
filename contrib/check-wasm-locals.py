#!/usr/bin/env python3
# This file is a part of Julia. License is MIT: https://julialang.org/license

"""Fail when a function of a WebAssembly module declares more locals than a bound.

Engines keep the state of every local at each control-flow merge while they compile
a function, so their time and memory grow with locals times merges. Optimized code
stays far below the bound; a large function built without optimization does not.
"""

import argparse
import mmap
import sys

MAX_LOCALS = 1000


def uleb(data, pos):
    value = shift = 0
    while True:
        byte = data[pos]
        pos += 1
        value |= (byte & 0x7f) << shift
        if byte < 0x80:
            return value, pos
        shift += 7
        if shift > 63:
            raise ValueError('invalid LEB128')


def name(data, pos):
    size, pos = uleb(data, pos)
    return data[pos:pos + size].decode('utf-8', 'replace'), pos + size


def skip_limits(data, pos):
    flags, pos = uleb(data, pos)
    _, pos = uleb(data, pos)
    if flags & 1:
        _, pos = uleb(data, pos)
    return pos


def scan(data):
    """Yield (function index, locals) for each defined function, then the name map."""
    if data[:8] != b'\0asm\1\0\0\0':
        raise ValueError('not a WebAssembly module')
    pos = 8
    imported = 0
    found = []
    names = {}
    while pos < len(data):
        kind = data[pos]
        size, pos = uleb(data, pos + 1)
        end = pos + size
        if end > len(data):
            raise ValueError('truncated section')
        if kind == 2:
            count, pos = uleb(data, pos)
            for _ in range(count):
                _, pos = name(data, pos)
                _, pos = name(data, pos)
                sort = data[pos]
                pos += 1
                if sort == 0:
                    _, pos = uleb(data, pos)
                    imported += 1
                elif sort == 1:
                    pos = skip_limits(data, pos + 1)
                elif sort == 2:
                    pos = skip_limits(data, pos)
                elif sort == 3:
                    pos += 2
                elif sort == 4:
                    _, pos = uleb(data, pos + 1)
                else:
                    raise ValueError(f'unknown import kind {sort}')
        elif kind == 10:
            count, pos = uleb(data, pos)
            for index in range(count):
                body_size, pos = uleb(data, pos)
                body_end = pos + body_size
                if body_end > end:
                    raise ValueError('truncated function body')
                groups, pos = uleb(data, pos)
                locals_count = 0
                for _ in range(groups):
                    n, pos = uleb(data, pos)
                    locals_count += n
                    valtype = data[pos]
                    pos += 1
                    if valtype in (0x63, 0x64):
                        _, pos = uleb(data, pos)
                if pos >= body_end:
                    raise ValueError('truncated function instructions')
                found.append((imported + index, locals_count))
                pos = body_end
            if pos != end:
                raise ValueError('invalid code section size')
        elif kind == 0:
            section, pos = name(data, pos)
            if section == 'name':
                while pos < end:
                    sub = data[pos]
                    length, pos = uleb(data, pos + 1)
                    sub_end = pos + length
                    if sub == 1:
                        count, pos = uleb(data, pos)
                        for _ in range(count):
                            index, pos = uleb(data, pos)
                            names[index], pos = name(data, pos)
                    pos = sub_end
        pos = end
    return found, names


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('module')
    parser.add_argument('--max-locals', type=int, default=MAX_LOCALS)
    args = parser.parse_args(argv)
    try:
        with open(args.module, 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as data:
            found, names = scan(data)
    except (IndexError, OSError, ValueError) as error:
        print(f'{args.module}: cannot read the function bodies: {error}', file=sys.stderr)
        return 1
    over = [(n, i) for i, n in found if n > args.max_locals]
    for n, i in sorted(over, reverse=True):
        print(f'{args.module}: function {i} ({names.get(i, "unnamed")}) declares {n} locals '
              f'(at most {args.max_locals})', file=sys.stderr)
    return 1 if over else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
