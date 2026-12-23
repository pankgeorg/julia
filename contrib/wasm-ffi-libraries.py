#!/usr/bin/env python3
# This file is a part of Julia. License is MIT: https://julialang.org/license

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys


C_TYPES = {'v': 'void', 'i': 'int32_t', 'j': 'int64_t', 'f': 'float', 'd': 'double'}
WASM_TYPES = {0x7f: 'i', 0x7e: 'j', 0x7d: 'f', 0x7c: 'd'}
VARIADIC_SECTION = b'julia.ccall.variadic'
LITERAL_SYMBOL = r'(?::([A-Za-z_][A-Za-z_0-9]*)|"([A-Za-z_][A-Za-z_0-9]*)")'
LITERAL_LOOKUP = re.compile(
    r'\bcglobal\s*\(\s*\(?\s*' + LITERAL_SYMBOL + r'\s*[,)]'
    r'|\bdlsym(?:_e)?\s*\(\s*(?:[^(),;"\n]|"[^"\n]*"|\([^()]*\))+?,\s*'
    + LITERAL_SYMBOL + r'\s*[,;)]')


class Section:
    def __init__(self, data):
        self.data = data
        self.pos = 0

    def byte(self):
        value = self.data[self.pos]
        self.pos += 1
        return value

    def leb(self):
        value = shift = 0
        while True:
            byte = self.byte()
            value |= (byte & 0x7f) << shift
            if byte < 0x80:
                return value
            shift += 7

    def name(self):
        size = self.leb()
        start = self.pos
        self.pos += size
        return self.data[start:self.pos].decode()

    def skip_limits(self):
        flags = self.leb()
        self.leb()
        if flags & 1:
            self.leb()

    def subsection(self):
        size = self.leb()
        start = self.pos
        self.pos += size
        return Section(self.data[start:self.pos])


def stream_leb(module):
    value = shift = 0
    while True:
        byte = module.read(1)[0]
        value |= (byte & 0x7f) << shift
        if byte < 0x80:
            return value
        shift += 7


def wasm_sections(path):
    with open(path, 'rb') as module:
        if module.read(8) != b'\0asm\1\0\0\0':
            raise ValueError(f'{path}: expected a WebAssembly module')
        while kind := module.read(1):
            size = stream_leb(module)
            end = module.tell() + size
            if kind[0] == 0:
                name = module.read(stream_leb(module))
                if name == b'linking':
                    yield 0, Section(module.read(end - module.tell()))
                elif name == VARIADIC_SECTION:
                    yield name, Section(module.read(end - module.tell()))
            elif kind[0] in (1, 2, 3, 5, 7):
                yield kind[0], Section(module.read(size))
            module.seek(end)


def linked_symbols(section):
    if section.leb() != 2:
        raise ValueError('unsupported WebAssembly linking metadata version')
    while section.pos < len(section.data):
        kind, symbols = section.byte(), section.subsection()
        if kind != 8:
            continue
        for _ in range(symbols.leb()):
            kind, flags = symbols.byte(), symbols.leb()
            defined = not (flags & 0x10)
            if kind == 1:  # data
                symbols.name()
                if defined:
                    symbols.leb()
                    symbols.leb()
                    symbols.leb()
            elif kind == 3:  # section
                symbols.leb()
            else:
                index = symbols.leb()
                name = symbols.name() if defined or flags & 0x40 else None
                if kind == 0 and defined and not (flags & 0x02):
                    yield name, index


def linked_functions(path):
    types, functions, definitions = [], [], {}
    exports = {}
    variadic_calls = set()
    memory64 = False
    for kind, section in wasm_sections(path):
        if kind == 1:
            for _ in range(section.leb()):
                if section.byte() != 0x60:
                    raise ValueError('unsupported WebAssembly type form')
                params = ''.join(WASM_TYPES.get(section.byte(), '?') for _ in range(section.leb()))
                results = ''.join(WASM_TYPES.get(section.byte(), '?') for _ in range(section.leb()))
                types.append((results or 'v') + params if len(results) < 2 else '?')
        elif kind == 2:
            for _ in range(section.leb()):
                section.name()
                section.name()
                import_kind = section.byte()
                if import_kind == 0:
                    functions.append(section.leb())
                elif import_kind == 1:
                    section.byte()
                    section.skip_limits()
                elif import_kind == 2:
                    section.skip_limits()
                elif import_kind in (3, 4):
                    section.byte()
                    section.leb()
                else:
                    raise ValueError(f'unsupported WebAssembly import kind {import_kind}')
        elif kind == 3:
            functions.extend(section.leb() for _ in range(section.leb()))
        elif kind == 5:
            if section.leb() != 1:
                raise ValueError('expected one linear memory in the command module')
            memory64 = bool(section.leb() & 4)
        elif kind == 7:
            for _ in range(section.leb()):
                name, export_kind, index = section.name(), section.byte(), section.leb()
                if export_kind == 0:
                    exports[name] = index
        elif kind == 0:
            definitions.update(linked_symbols(section))
        elif kind == VARIADIC_SECTION:
            fields = section.data.split(b'\0')
            if fields[-1] or len(fields) % 2 != 1 or any(not name for name in fields[1::2]):
                sys.exit(f'{path}: malformed {VARIADIC_SECTION.decode()} section')
            variadic_calls.update(zip(fields[:-1:2], fields[1::2]))
    if not definitions:
        raise ValueError('the link probe must retain its WebAssembly symbol table')
    by_index = {index: name for name, index in definitions.items()}
    # A command wrapper has the C symbol's public name but a different function index.
    targets = {name: name if name in definitions else by_index.get(index)
               for name, index in exports.items()}
    return ({name: types[functions[index]] for name, index in definitions.items()},
            'j' if memory64 else 'i', variadic_calls, targets)


def write_symbols(args):
    kinds = set('DBR' if args.data else 'TW')
    result = subprocess.run([args.nm, '-g', '--defined-only', '-P', *args.archives],
                            capture_output=True, text=True)
    for line in result.stderr.splitlines():
        if not line.endswith(': no symbols'):
            print(line, file=sys.stderr)
    result.check_returncode()
    symbols = set()
    for line in result.stdout.splitlines():
        fields = line.split()
        if len(fields) >= 3 and fields[1] in kinds:
            name = fields[0]
            if not name.startswith('_Z') and re.fullmatch(r'[A-Za-z_][A-Za-z_0-9]*', name) and (
                    not args.data or name.startswith(('jl_', 'ijl_'))):
                symbols.add(name)
    print(*sorted(symbols), sep='\n')


def literal_lookups(source):
    return {name for match in LITERAL_LOOKUP.findall(source) for name in match if name}


def julia_sources(inventory):
    for path in Path(inventory).read_text().splitlines():
        if path:
            yield Path(path).read_text(encoding='utf-8')


def write_referenced_data(args):
    names = set()
    for source in julia_sources(args.sources):
        names.update(literal_lookups(source))
    names.update(args.public_data)
    # llvm-nm reports weak wasm data and function symbols alike as W.
    result = subprocess.run([args.readobj, '--symbols', *args.archives],
                            stdout=subprocess.PIPE, text=True, check=True)
    data = set()
    for symbol in re.findall(r'(?ms)^  Symbol \{(.*?)^  \}', result.stdout):
        if 'Type: DATA ' in symbol and 'UNDEFINED ' not in symbol and 'BINDING_LOCAL ' not in symbol:
            name = re.search(r'(?m)^    Name: (.+)$', symbol).group(1)
            if name in names:
                data.add(name)
    for name in sorted(data):
        print(name)


def lines(path):
    return Path(path).read_text().split()


def numeric_references(path, symbols):
    source = Path(path).read_text(encoding='utf-8')
    names = set(re.findall(r'(?<![:\w]):([A-Za-z_]\w*)', source))
    choices = '(?:' + '|'.join(sorted(names)) + ')'
    templates = []
    for prefix in re.findall(r'\bSymbol\(\s*:(__gmp[zq]_),', source):
        templates.append(prefix + choices)
    for constructor in re.findall(r'\$\(\s*string\(\s*(:mpfr_[^()]*)\)\s*\)', source):
        parts = (part.strip() for part in constructor.split(','))
        templates.append(''.join(re.escape(part[1:]) if part.startswith(':') else choices
                                 for part in parts))
    return {name for template in templates for name in symbols if re.fullmatch(template, name)}


def write_link_flags(args):
    symbols = {name for path in args.symbols for name in lines(path)}
    symbol = r'([A-Za-z_][A-Za-z_0-9]*)'
    call = re.compile(r'\bccall\s*\(\s*\(?\s*' + LITERAL_SYMBOL
                      + r'\s*[,)]|@ccall\s+(?:(?:\w+|"[^"\n]*")\.)?'
                      + symbol + r'\s*\(')
    irrational = re.compile(r'(?m)^[ \t]*(?:Base\.)?@irrational[ \t]+\S+[ \t]+' +
                            symbol + r'[ \t]*$')
    names = set()
    for source in julia_sources(args.sources):
        names.update(name for match in call.findall(source) for name in match if name)
        names.update(literal_lookups(source))
        names.update('mpfr_const_' + name for name in irrational.findall(source))
    for path in args.root_declarations:
        names.update(line.split()[0] for line in Path(path).read_text().splitlines() if line)
    for path in args.numeric_sources:
        names.update(numeric_references(path, symbols))
    for name in sorted(names & symbols):
        print(f'--undefined={name}')


def check_variadic_calls(module, calls, libraries, signatures, renamed):
    libraries = [(aliases, aliases.split(','), symbols) for aliases, symbols in libraries]
    for lib, name in sorted(calls):
        symbol = name.decode(errors='surrogateescape')
        actual = symbol
        if lib:
            basename = lib.decode(errors='surrogateescape').rsplit('/', 1)[-1]
            for group, aliases, symbols in libraries:
                if any(basename == alias or basename == alias + '.so' or basename.startswith(alias + '.so.')
                       for alias in aliases):
                    actual = renamed.get(group, {}).get(symbol, symbol)
                    if actual not in symbols:
                        actual = None
                    break
            else:
                continue
        sig = signatures.get(actual)
        if sig and not sig.endswith('.'):
            sys.exit(f'{module}: ccall: {symbol} is declared variadic, but its linked definition is non-variadic')


def renamed_symbols(maps, libraries):
    groups = {aliases for aliases, _ in libraries}
    renamed = {}
    for aliases, path in maps:
        if aliases not in groups or aliases in renamed:
            sys.exit(f'{path}: expected a single symbol map for a described library: {aliases}')
        symbols = {}
        for number, line in enumerate(Path(path).read_text().splitlines(), 1):
            fields = line.split()
            if len(fields) != 2:
                sys.exit(f'{path}:{number}: expected public and target symbols for {aliases}')
            public, actual = fields
            if public in symbols:
                sys.exit(f'{path}: duplicate public symbol {public}')
            symbols[public] = actual
        renamed[aliases] = symbols
    return renamed


def side_bindings(args, library, index, symbols, functions, types, roots):
    binding = f'__jl_dylib_v3_{args.side.index(library)}_{library}'
    print(f'const uintptr_t {binding}[] = {{')
    print(f'    (uintptr_t)&extra{index},')
    for number, (_, name) in enumerate(symbols):
        kind = int(name in functions)
        if name in functions and name not in roots:
            kind |= 2
        print(f'    (uintptr_t)"{name}", (uintptr_t)&symbols{index}[{number}].address, {kind},')
    print('    0 };')

    # Direct relocations use typed wasm calls. Only referenced forwarders survive GC.
    for number, (_, name) in enumerate(symbols):
        if name not in functions:
            continue
        result, *params = types[name]
        decl = ', '.join(f'{C_TYPES[t]} a{i}' for i, t in enumerate(params)) or 'void'
        call = ', '.join(f'a{i}' for i in range(len(params)))
        label = f'ffi_{index}_{number}'
        ret = '' if result == 'v' else 'return '
        print(f'{C_TYPES[result]} {label}({decl}) {{')
        print(f'    if (!symbols{index}[{number}].address) __builtin_trap();')
        print(f'    {ret}((__typeof__(&{label}))symbols{index}[{number}].address)({call});')
        print('}')


def command_functions(targets, types):
    for i, (name, symbol) in enumerate(targets.items()):
        if symbol is None:
            sys.exit(f'no C symbol for command export {name}')
        result, *params = types[symbol]
        decl = ', '.join(C_TYPES[t] for t in params) or 'void'
        print(f'extern {C_TYPES[result]} command_{i}({decl}) __asm__({json.dumps(symbol)});')
    print('const uintptr_t __jl_command_functions[] = {')
    for i, name in enumerate(targets):
        print(f'    (uintptr_t){json.dumps(name)}, (uintptr_t)&command_{i},')
    print('    0 };')


def write_descriptor(args):
    functions_by_name, intptr, variadic_calls, targets = linked_functions(args.module)
    roots = {line.split('=', 1)[1] for line in lines(args.roots)}
    data = {aliases: set(lines(path)) for aliases, path in args.library_data}
    declarations, pointers = {}, {}
    for path in args.declarations:
        for line in Path(path).read_text().splitlines():
            if line:
                name, signature, mask = line.split()
                declarations.setdefault(name, set()).add(signature)
                old = pointers.get(name, mask)
                pointers[name] = ''.join('p' if 'p' in pair else 'i' if pair == ('i', 'i') else '-'
                                         for pair in zip(old, mask))

    libraries = [(aliases, set(lines(path)) & functions_by_name.keys()) for aliases, path in args.library]
    linked = set().union(*(functions for _, functions in libraries))
    unsupported = {name for name in linked if '?' in functions_by_name[name]}
    print(f'WASM FFI: dropped {len(unsupported)} functions with unsupported WebAssembly types',
          file=sys.stderr)
    if unsupported:
        print('  ' + ', '.join(sorted(unsupported)), file=sys.stderr)

    signatures = {}
    for name in linked - unsupported:
        actual = functions_by_name[name]
        if declarations.get(name) == {actual}:
            signatures[name] = actual
        elif actual.endswith(intptr) and declarations.get(name) == {actual[:-1] + '.'}:
            signatures[name] = actual[:-1] + '.'
    renamed = renamed_symbols(args.library_symbol_map, libraries)
    check_variadic_calls(args.module, variadic_calls, libraries, signatures, renamed)
    missing = roots.difference(signatures, *data.values())
    if missing:
        print('WASM FFI: rooted symbols without usable descriptor entries:', file=sys.stderr)
        for name in sorted(missing):
            actual = functions_by_name.get(name, 'not linked')
            declared = ', '.join(sorted(declarations.get(name, ()))) or 'none'
            print(f'  {name}: linked type {actual}, declarations {declared}', file=sys.stderr)
        sys.exit(1)

    print('''#include <stddef.h>
#include <stdint.h>
typedef struct { const char *name; void *address; const char *signature; const char *pointers; int qualified_only; } jl_linked_symbol_t;
typedef struct { const jl_linked_symbol_t *symbols; size_t nsymbols; } jl_linked_extra_t;
typedef struct { const char *const *names; const jl_linked_symbol_t *symbols; size_t nsymbols; const jl_linked_extra_t *extra; } jl_linked_library_t;
typedef struct { const jl_linked_library_t *libraries; size_t nlibraries; } jl_linked_libraries_t;''')
    if args.side:
        command_functions(targets, functions_by_name)
    counts = []
    for index, (aliases, functions) in enumerate(libraries):
        side = aliases in args.side
        functions = functions - unsupported
        actual_symbols = functions | data.get(aliases, set())
        public_symbols = {name: name for name in actual_symbols}
        for public, actual in renamed.get(aliases, {}).items():
            if actual not in actual_symbols:
                sys.exit(f'{aliases}: alias {public} targets {actual}, which has no usable descriptor entry')
            if public in public_symbols and public_symbols[public] != actual:
                sys.exit(f'{aliases}: conflicting definition for public symbol {public}')
            public_symbols[public] = actual
        symbols = sorted(public_symbols.items())
        counts.append(len(symbols))
        for number, (_, name) in enumerate(symbols):
            label = f'ffi_{index}_{number}'
            asm_name = f'__asm__("{name}")'
            if name in functions:
                result, *params = functions_by_name[name]
                params = ', '.join(C_TYPES[param] for param in params) or 'void'
                print(f'extern {C_TYPES[result]} {label}({params}) {asm_name};')
            else:
                print(f'extern char {label} {asm_name};')
        names = ', '.join(json.dumps(alias) for alias in aliases.split(','))
        if side:
            names += ", " + json.dumps(aliases + ".wasm")
        print(f'static const char *const names{index}[] = {{ {names}, NULL }};')
        qualifier = '' if side else 'const '
        print(f'static {qualifier}jl_linked_symbol_t symbols{index}[] = {{')
        for number, (public, name) in enumerate(symbols):
            signature = mask = 'NULL'
            if name in functions:
                signature = json.dumps(signatures.get(name, functions_by_name[name] + '?'))
                if name in signatures:
                    mask = json.dumps(pointers[name])
            qualified_only = int(public != name)
            address = 'NULL' if side else f'(void *)&ffi_{index}_{number}'
            print(f'    {{ {json.dumps(public)}, {address}, {signature}, {mask}, {qualified_only} }},')
        print('};')
        if side:
            print(f'static jl_linked_extra_t extra{index};')
            side_bindings(args, aliases, index, symbols, functions, functions_by_name, roots)
    print('static const jl_linked_library_t libraries[] = {')
    for index, count in enumerate(counts):
        extra = f'&extra{index}' if libraries[index][0] in args.side else 'NULL'
        print(f'    {{ names{index}, symbols{index}, {count}, {extra} }},')
    print('};')
    print(f'const jl_linked_libraries_t jl_linked_libraries = {{ libraries, {len(counts)} }};')
    print(f'WASM FFI: {sum(counts)} linked symbols', file=sys.stderr)


def main():
    parser = argparse.ArgumentParser(description='Generate WASI static library descriptors')
    commands = parser.add_subparsers(required=True)
    symbols = commands.add_parser('symbols')
    symbols.add_argument('--data', action='store_true')
    symbols.add_argument('nm')
    symbols.add_argument('archives', nargs='+')
    symbols.set_defaults(run=write_symbols)
    data = commands.add_parser('referenced-data')
    data.add_argument('readobj')
    data.add_argument('archives', nargs='+')
    data.add_argument('--sources', required=True)
    data.add_argument('--public-data', action='append', default=[])
    data.set_defaults(run=write_referenced_data)
    flags = commands.add_parser('link-flags')
    flags.add_argument('symbols', nargs='+')
    flags.add_argument('--sources', required=True)
    flags.add_argument('--root-declarations', action='append', default=[])
    flags.add_argument('--numeric-sources', nargs='+', default=[])
    flags.set_defaults(run=write_link_flags)
    descriptor = commands.add_parser('descriptor')
    descriptor.add_argument('--library', nargs=2, action='append', required=True)
    descriptor.add_argument('--declarations', nargs='+', required=True)
    descriptor.add_argument('--roots', required=True)
    descriptor.add_argument('module')
    descriptor.add_argument('--library-data', nargs=2, action='append', default=[])
    descriptor.add_argument('--library-symbol-map', nargs=2, action='append', default=[])
    descriptor.add_argument('--side', action='append', default=[])
    descriptor.set_defaults(run=write_descriptor)
    args = parser.parse_args()
    args.run(args)


if __name__ == '__main__':
    main()
