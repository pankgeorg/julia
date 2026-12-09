#!/usr/bin/env python3
# This file is a part of Julia. License is MIT: https://julialang.org/license

"""Check that no function of a WebAssembly module declares more locals than a bound.

Engines keep the state of every local at each control-flow merge while they compile
a function, so their time and memory grow with locals times merges. Optimized C stays
far below the bound; a large function built without optimization does not.

A function over the bound is an error when its name is defined in one of the --audited
archives and in no --julia object. Every other function over the bound (named in a
--julia object, defined nowhere given, or unnamed because the module has no name
section) is a warning: code emitted by Julia is not held to the bound.
"""

import argparse
import mmap
import subprocess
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


def span(data, pos, size, end):
    if pos + size > end:
        raise ValueError('field runs past its section')
    return pos + size


def name(data, pos, end):
    size, pos = uleb(data, pos)
    stop = span(data, pos, size, end)
    return bytes(data[pos:stop]).decode('utf-8', 'replace'), stop


def skip_valtype(data, pos):
    code = data[pos]
    pos += 1
    if code in (0x63, 0x64):
        # A reference type with a heap type (signed LEB128, same length rules).
        _, pos = uleb(data, pos)
    return pos


def skip_limits(data, pos):
    flags, pos = uleb(data, pos)
    if flags & ~0xf:
        raise ValueError(f'unknown limits flags {flags:#x}')
    _, pos = uleb(data, pos)
    if flags & 1:
        _, pos = uleb(data, pos)
    if flags & 8:
        _, pos = uleb(data, pos)
    return pos


def scan(data):
    """Return the locals of each defined function by index, and the function name map."""
    if data[:8] != b'\0asm\1\0\0\0':
        raise ValueError('not a WebAssembly module')
    pos = 8
    imported = 0
    declared = None
    found = []
    names = {}
    while pos < len(data):
        kind = data[pos]
        size, pos = uleb(data, pos + 1)
        end = span(data, pos, size, len(data))
        if kind == 2:
            count, pos = uleb(data, pos)
            for _ in range(count):
                _, pos = name(data, pos, end)
                _, pos = name(data, pos, end)
                sort = data[pos]
                pos += 1
                if sort == 0:
                    _, pos = uleb(data, pos)
                    imported += 1
                elif sort == 1:
                    pos = skip_limits(data, skip_valtype(data, pos))
                elif sort == 2:
                    pos = skip_limits(data, pos)
                elif sort == 3:
                    pos = skip_valtype(data, pos) + 1
                elif sort == 4:
                    _, pos = uleb(data, pos + 1)
                else:
                    raise ValueError(f'unknown import kind {sort}')
            if pos != end:
                raise ValueError('invalid import section size')
        elif kind == 3:
            declared, _ = uleb(data, pos)
        elif kind == 10:
            count, pos = uleb(data, pos)
            if declared is not None and count != declared:
                raise ValueError('function and code section counts differ')
            for index in range(count):
                body_size, pos = uleb(data, pos)
                body_end = span(data, pos, body_size, end)
                groups, pos = uleb(data, pos)
                locals_count = 0
                for _ in range(groups):
                    n, pos = uleb(data, pos)
                    locals_count += n
                    pos = skip_valtype(data, pos)
                if pos >= body_end:
                    raise ValueError('truncated function instructions')
                found.append((imported + index, locals_count))
                pos = body_end
            if pos != end:
                raise ValueError('invalid code section size')
        elif kind == 0:
            section, pos = name(data, pos, end)
            if section == 'name':
                while pos < end:
                    sub = data[pos]
                    length, pos = uleb(data, pos + 1)
                    sub_end = span(data, pos, length, end)
                    if sub == 1:
                        count, pos = uleb(data, pos)
                        for _ in range(count):
                            index, pos = uleb(data, pos)
                            names[index], pos = name(data, pos, sub_end)
                    pos = sub_end
        pos = end
    return found, names


def defined_names(nm, files):
    """Every symbol name the files define, as written and demangled."""
    result = set()
    if not files:
        return result
    for demangle in ('--no-demangle', '--demangle'):
        out = subprocess.run([nm, '--defined-only', '--format=just-symbols', demangle, *files],
                             check=True, stdout=subprocess.PIPE, encoding='utf-8', errors='replace').stdout
        result.update(line for line in out.splitlines() if line)
    return result


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('module')
    parser.add_argument('--max-locals', type=int, default=MAX_LOCALS)
    parser.add_argument('--nm', default='llvm-nm', help='llvm-nm that reads the inputs')
    parser.add_argument('--audited', action='append', default=[], metavar='ARCHIVE',
                        help='an archive or object whose functions must stay within the bound')
    parser.add_argument('--julia', action='append', default=[], metavar='OBJECT',
                        help='an object of code emitted by Julia')
    args = parser.parse_args(argv)
    try:
        with open(args.module, 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as data:
            found, names = scan(data)
    except (IndexError, OSError, ValueError) as error:
        print(f'{args.module}: cannot read the function bodies: {error}', file=sys.stderr)
        return 1
    over = sorted(((n, i) for i, n in found if n > args.max_locals), reverse=True)
    if not over:
        return 0
    try:
        julia = defined_names(args.nm, args.julia)
        audited = defined_names(args.nm, args.audited) - julia
    except (OSError, subprocess.CalledProcessError) as error:
        print(f'{args.module}: cannot list the symbols of the link inputs: {error}', file=sys.stderr)
        return 1
    failed = False
    for n, i in over:
        label = names.get(i)
        if label is None:
            level, source = 'warning', 'source unknown'
        elif label in audited:
            level, source = 'error', 'audited C'
            failed = True
        elif label in julia:
            level, source = 'warning', 'emitted by Julia'
        else:
            level, source = 'warning', 'source unknown'
        print(f'{args.module}: {level}: function {i} ({label or "unnamed"}, {source}) declares '
              f'{n} locals (at most {args.max_locals})', file=sys.stderr)
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
