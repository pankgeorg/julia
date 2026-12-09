# This file is a part of Julia. License is MIT: https://julialang.org/license
#
# body-sizes.py OBJECT...: "symbol size" for each function a relocatable
# WebAssembly object defines, size being the body's bytes after its length
# field (locals declarations included), as engines limit it.
# body-sizes.py --calls OBJECT...: "symbol callee" for each direct call.

import sys

# relocation types that carry an addend
ADDEND = {3, 4, 5, 8, 9, 11, 14, 15, 16, 17, 21, 22, 23, 25}


def leb(data, pos):
    value = shift = 0
    while True:
        byte = data[pos]
        pos += 1
        value |= (byte & 127) << shift
        shift += 7
        if byte < 128:
            return value, pos


def name(data, pos):
    size, pos = leb(data, pos)
    return data[pos:pos + size].decode(), pos + size


def read(path):
    data = open(path, "rb").read()
    pos, section_index = 8, 0
    imports, bodies, symbols, functions, relocs = [], [], [], {}, []
    code_index = None
    while pos < len(data):
        section = data[pos]
        size, pos = leb(data, pos + 1)
        end = pos + size
        if section == 2:  # imports: the names of the imported functions
            count, at = leb(data, pos)
            for _ in range(count):
                _, at = name(data, at)
                field, at = name(data, at)
                kind = data[at]
                at += 1
                if kind == 0:
                    _, at = leb(data, at)
                    imports.append(field)
                elif kind in (1, 2):
                    at += kind == 1
                    flags, at = leb(data, at)
                    _, at = leb(data, at)
                    if flags & 1:
                        _, at = leb(data, at)
                elif kind == 3:
                    at += 2
                elif kind == 4:
                    _, at = leb(data, at + 1)
        elif section == 10:  # code: each body's extent, from the section's payload
            code_index = section_index
            count, at = leb(data, pos)
            for _ in range(count):
                length, start = leb(data, at)
                bodies.append((start - pos, start - pos + length))
                at = start + length
        elif section == 0:
            custom, at = name(data, pos)
            if custom == "linking":
                _, at = leb(data, at)
                while at < end:
                    kind = data[at]
                    length, at = leb(data, at + 1)
                    following = at + length
                    if kind == 8:  # symbol table
                        count, at = leb(data, at)
                        for _ in range(count):
                            symkind = data[at]
                            flags, at = leb(data, at + 1)
                            undefined = flags & 0x10
                            symbol = None
                            if symkind == 1:
                                symbol, at = name(data, at)
                                if not undefined:
                                    for _ in range(3):
                                        _, at = leb(data, at)
                            elif symkind == 3:
                                _, at = leb(data, at)
                            else:
                                index, at = leb(data, at)
                                if not undefined or flags & 0x40:
                                    symbol, at = name(data, at)
                                elif symkind == 0:
                                    symbol = imports[index]
                                if symkind == 0 and not undefined:
                                    functions[index] = symbol
                            symbols.append(symbol)
                    at = following
            elif custom.startswith("reloc."):
                target, at = leb(data, at)
                count, at = leb(data, at)
                for _ in range(count):
                    kind = data[at]
                    offset, at = leb(data, at + 1)
                    index, at = leb(data, at)
                    if kind in ADDEND:
                        _, at = leb(data, at)
                    relocs.append((target, kind, offset, index))
        pos = end
        section_index += 1
    names = [functions.get(i + len(imports), f"#{i + len(imports)}") for i in range(len(bodies))]
    calls = []
    for target, kind, offset, index in relocs:
        if target != code_index or kind != 0:  # R_WASM_FUNCTION_INDEX_LEB
            continue
        for i, (start, stop) in enumerate(bodies):
            if start <= offset < stop:
                calls.append((names[i], symbols[index]))
                break
    return [(names[i], stop - start) for i, (start, stop) in enumerate(bodies)], calls


paths = sys.argv[1:]
show_calls = paths[:1] == ["--calls"]
for path in paths[show_calls:]:
    sizes, calls = read(path)
    for line in (calls if show_calls else sizes):
        print(*line)
