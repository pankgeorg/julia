#!/usr/bin/env python3
# This file is a part of Julia. License is MIT: https://julialang.org/license
"""Make OpenBLAS's C LAPACK (NOFORTRAN=1) declare every routine with the type of the
definition it links against.

Usage: openblas-c-lapack-prototypes.py OPENBLAS_SRC_DIR

The f2c translations in lapack-netlib disagree with the definitions in places: some
declare subroutines `int` that are defined `void` and the reverse, some typedef
`logical` as `int` where the rest use `blasint`, some call xerbla_ without the string
length, and all declare xerbla_'s length and lsame_'s result with other widths than
OpenBLAS defines them. Targets that check call types at link time (WebAssembly) refuse
such calls. After this rewrite, a subroutine returns `int` exactly when OpenBLAS's own
LAPACK interface (interface/lapack) defines it, and `void` otherwise.
"""
import re
import sys
from pathlib import Path

DIRS = ('lapack-netlib/SRC', 'lapack-netlib/SRC/DEPRECATED', 'lapack-netlib/TESTING/MATGEN',
        'lapack-netlib/INSTALL')

EXTERN = re.compile(r'\bextern\s+(/\*\s*(?:Subroutine|Complex|Double Complex)\s*\*/\s*)?(\w+)\s+(?=\w+\s*\()')
DEFINITION = re.compile(r'^/\* Subroutine \*/ (int|void) (\w+)\(', re.M)


def int_subroutines(root):
    """Names of the LAPACK routines OpenBLAS defines itself, all returning int."""
    makefile = Path(root, 'interface/Makefile').read_text()
    names = set()
    for prec in 'SDCZ':
        m = re.search(r'^%sLAPACKOBJS\s*=((?:.*\\\n)*.*)' % prec, makefile, re.M)
        for obj in re.findall(r'(\w+)\.\$\(SUFFIX\)', m.group(1)) if m else ():
            base = obj[1:]
            sources = [Path(root, 'interface/lapack', base + '.c'),
                       Path(root, 'interface/lapack', 'z' + base + '.c')]
            for src in sources:
                if src.is_file() and re.search(r'^int\s+NAME\s*\(', src.read_text(), re.M):
                    names.add(obj + '_')
                    break
    return names


def split_top(text, sep=','):
    parts, depth, start = [], 0, 0
    for i, c in enumerate(text):
        if c == '(':
            depth += 1
        elif c == ')':
            depth -= 1
        elif c == sep and depth == 0:
            parts.append(text[start:i])
            start = i + 1
    parts.append(text[start:])
    return parts


def statement_end(text, pos):
    depth = 0
    for i in range(pos, len(text)):
        c = text[i]
        if c == '(':
            depth += 1
        elif c == ')':
            depth -= 1
        elif c == ';' and depth == 0:
            return i
    raise ValueError('unterminated declaration')


def required_type(name, marker, declared, ints):
    if name in ints or name == 'xerbla_':
        return 'int'
    if name == 'lsame_':
        return 'int'
    if marker and 'Subroutine' in marker:
        return 'void'
    return declared


def fix_declarator(decl):
    m = re.match(r'\s*(\w+)\s*\(', decl)
    if not m:
        raise ValueError('unexpected declarator: ' + decl.strip()[:80])
    name = m.group(1)
    if name == 'xerbla_':
        decl = re.sub(r'\(.*\)', '(char *, integer *, integer)', decl, flags=re.S)
    return name, decl


def rewrite_externs(text, ints):
    out, pos, short_xerbla = [], 0, False
    for m in EXTERN.finditer(text):
        if m.start() < pos or '//' in text[text.rfind('\n', 0, m.start()) + 1:m.start()]:
            continue
        end = statement_end(text, m.end())
        marker, declared = m.group(1) or '', m.group(2)
        groups = {}
        changed = False
        for decl in split_top(text[m.end():end]):
            name, fixed = fix_declarator(decl)
            if name == 'xerbla_' and len(split_top(re.search(r'\((.*)\)', decl, re.S).group(1))) == 2:
                short_xerbla = True
            want = required_type(name, marker, declared, ints)
            changed |= fixed != decl or want != declared
            groups.setdefault(want, []).append(fixed.strip())
        if not changed:
            continue
        stmts = ['extern %s%s %s;' % (marker, t, ', '.join(ds)) for t, ds in groups.items()]
        out.append(text[pos:m.start()])
        out.append(' '.join(stmts))
        pos = end + 1
    out.append(text[pos:])
    return ''.join(out), short_xerbla


def add_xerbla_lengths(text):
    def fix(m):
        args = split_top(m.group(1))
        if len(args) != 2:
            return m.group(0)
        name = re.fullmatch(r'\s*"([^"]*)"\s*', args[0])
        if not name:
            raise ValueError('xerbla_ call without a literal name: ' + m.group(0))
        return 'xerbla_(%s, (integer)%d)' % (m.group(1), len(name.group(1)))
    return re.sub(r'\bxerbla_\(((?:[^()]|\([^()]*\))*)\)', fix, text)


def rewrite_definitions(text, ints):
    starts = [m.start() for m in DEFINITION.finditer(text)]
    if not starts:
        return text
    out = [text[:starts[0]]]
    for start, end in zip(starts, starts[1:] + [len(text)]):
        body = text[start:end]
        declared, name = DEFINITION.match(body).groups()
        want = 'int' if name in ints or name == 'xerbla_' else 'void'
        if want != declared:
            body = '/* Subroutine */ %s %s(' % (want, name) + body[DEFINITION.match(body).end():]
            if want == 'void':
                body = re.sub(r'\breturn 0;', 'return;', body)
            else:
                body = re.sub(r'\breturn;', 'return 0;', body)
        out.append(body)
    return ''.join(out)


def main():
    root = sys.argv[1]
    ints = int_subroutines(root)
    if not ints:
        sys.exit('no LAPACK routines found in %s/interface/Makefile' % root)
    changed = 0
    for d in DIRS:
        for path in sorted(Path(root, d).glob('*.c')):
            text = path.read_text()
            new = text
            if 'typedef blasint integer;' in new:
                new = new.replace('typedef int logical;', 'typedef blasint logical;')
            new, short_xerbla = rewrite_externs(new, ints)
            if short_xerbla:
                new = add_xerbla_lengths(new)
            new = rewrite_definitions(new, ints)
            if new != text:
                path.write_text(new)
                changed += 1
    print('%s: rewrote %d files; %d routines return int' % (sys.argv[0], changed, len(ints)))


if __name__ == '__main__':
    main()
