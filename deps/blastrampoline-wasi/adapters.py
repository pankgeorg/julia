# This file is a part of Julia. License is MIT: https://julialang.org/license
"""Write the exported functions of libblastrampoline for a static WebAssembly
build, in which the trampoline cannot load a library or jump through a pointer
of unknown type.

    adapters.py TYPES EXPORTS FORTRAN_DIR CBLAS_H SUFFIX BACKEND_PREFIX POINTER OUT_C OUT_H REPORT
    adapters.py --backend-header EXPORTS BACKEND_PREFIX

TYPES lists the functions the BLAS archive defines with their wasm types (as
contrib/wasm-archive-functions.mjs writes them); EXPORTS is libblastrampoline's
exported_funcs.inc; FORTRAN_DIR is the reference LAPACK tree the archive was
translated from; CBLAS_H is the archive's installed cblas.h; POINTER is the
wasm type letter of a pointer (j for wasm64, i for wasm32).

Each name libblastrampoline exports and the archive defines becomes a function
NAME+SUFFIX with the type of the reference Fortran interface as gfortran compiles
it: a subroutine returns nothing, a LOGICAL function returns a blasint (gfortran's
default LOGICAL has the width of its default INTEGER, whatever the archive's C
definition returns), and every CHARACTER argument is followed at the end of the
list by its length as a size_t. It calls the archive's BACKEND_PREFIX+NAME, which
takes no lengths or declares them itself. A CBLAS function keeps its C
declaration. Names whose interface cannot be established are left out and
listed in REPORT.

The backend header renames the OpenBLAS symbols that would otherwise share
their names with the public LP64 interface.
"""
import re
import sys
from pathlib import Path

C_TYPE = {'i': 'int32_t', 'j': 'int64_t', 'f': 'float', 'd': 'double', 'v': 'void'}


def fortran_units(path):
    text = path.read_text(errors='replace')
    stmts = []
    if path.suffix in ('.f', '.F'):
        for line in text.splitlines():
            if not line or line[0] in 'cC*!':
                continue
            line = line.split('!', 1)[0]
            if len(line) > 5 and line[:5].strip() == '' and line[5] not in ' 0' and stmts:
                stmts[-1] += ' ' + line[6:]
            else:
                stmts.append(line)
    else:
        cont = False
        for line in text.splitlines():
            line = line.split('!', 1)[0].rstrip()
            if not line.strip():
                continue
            body = line.strip().lstrip('&')
            if cont and stmts:
                stmts[-1] += ' ' + body
            else:
                stmts.append(body)
            cont = stmts[-1].endswith('&')
            if cont:
                stmts[-1] = stmts[-1][:-1]
    header = re.compile(r'^\s*([A-Z][A-Z0-9*()\s,=]*?\s)?(SUBROUTINE|FUNCTION)\s+([A-Z][A-Z0-9_]*)\s*\((.*?)\)', re.I)
    unit = None
    for s in stmts:
        m = header.match(s)
        if m and not re.match(r'^\s*END\b', s, re.I):
            kind = m.group(2).upper()
            if kind == 'FUNCTION' and re.search(r'\bLOGICAL\b', m.group(1) or '', re.I):
                kind = 'LOGICAL FUNCTION'
            unit = {'kind': kind, 'name': m.group(3).lower(),
                    'args': [a.strip().upper() for a in m.group(4).split(',') if a.strip()], 'chars': set()}
            yield unit
            continue
        if unit is None:
            continue
        d = re.match(r'^\s*CHARACTER\b\s*(\*\s*(\(\s*\*\s*\)|\d+)|\([^)]*\))?\s*(,[^:]*)?(::)?(.*)$', s, re.I)
        if d:
            depth, name, names = 0, '', []
            for ch in d.group(5):
                if ch == '(':
                    depth += 1
                elif ch == ')':
                    depth -= 1
                elif ch == ',' and depth == 0:
                    names.append(name)
                    name = ''
                    continue
                if depth == 0 and ch != ')':
                    name += ch
            names.append(name)
            for n in names:
                n = re.split(r'[*(=]', n.strip())[0].strip().upper()
                if n:
                    unit['chars'].add(n)


def fortran_interfaces(root):
    found = {}
    for sub in ('SRC', 'SRC/DEPRECATED', 'BLAS/SRC', 'INSTALL', 'TESTING/MATGEN'):
        for path in sorted(p for ext in ('*.f', '*.F', '*.f90') for p in Path(root, sub).glob(ext)):
            for u in list(fortran_units(path)):
                nchar = [i for i, a in enumerate(u['args']) if a in u['chars']]
                found.setdefault(u['name'] + '_', (u['kind'], len(u['args']), nchar))
    return found


# OpenBLAS's own Fortran-interface extensions, which have no reference source:
# kind, number of arguments, and which are CHARACTER (interface/*.c).
EXTENSIONS = {}
for p in 'sdcz':
    for name in ('gemmt_', 'gemmtr_'):
        EXTENSIONS[p + name] = ('SUBROUTINE', 13, [0, 1, 2])
    EXTENSIONS[p + 'axpby_'] = ('SUBROUTINE', 7, [])
    EXTENSIONS[p + 'omatcopy_'] = ('SUBROUTINE', 9, [0, 1])
    EXTENSIONS[p + 'imatcopy_'] = ('SUBROUTINE', 8, [0, 1])
    EXTENSIONS[p + 'geadd_'] = ('SUBROUTINE', 10, [8, 9])
for p in 'cz':
    EXTENSIONS[p + 'sbmv_'] = ('SUBROUTINE', 11, [0])
    EXTENSIONS[p + 'spr2_'] = ('SUBROUTINE', 8, [0])
    EXTENSIONS[p + 'syr2_'] = ('SUBROUTINE', 9, [0])
for name in ('samax_', 'damax_', 'scamax_', 'dzamax_', 'samin_', 'damin_', 'scamin_', 'dzamin_',
             'smax_', 'dmax_', 'smin_', 'dmin_', 'ssum_', 'dsum_', 'scsum_', 'dzsum_',
             'icamin_', 'idamin_', 'isamin_', 'izamin_', 'idmax_', 'ismax_', 'idmin_', 'ismin_'):
    EXTENSIONS[name] = ('FUNCTION', 3, [])


def exports(path):
    names = re.findall(r'XX\((\w+),\s*(\d+)\)', Path(path).read_text())
    return {name: int(index) for name, index in names}


def cblas_declarations(path):
    text = re.sub(r'/\*.*?\*/', ' ', Path(path).read_text(), flags=re.S)
    text = '\n'.join(l for l in text.splitlines() if not l.lstrip().startswith('#'))
    decls = {}
    for stmt in text.split(';'):
        m = re.match(r'^\s*(.*?\S)\s*\b(cblas_\w+)\s*\((.*)\)\s*$', ' '.join(stmt.split()))
        if not m or '(' in m.group(1) or 'typedef' in m.group(1):
            continue
        ret, name, params = m.groups()
        params = [p.strip() for p in params.split(',')] if params.strip() not in ('', 'void') else []
        pnames = []
        for p in params:
            pm = re.search(r'(\w+)\s*(\[\s*\])?$', p)
            if not pm or pm.group(1) in ('int', 'float', 'double', 'void', 'blasint', 'size_t'):
                break
            pnames.append(pm.group(1))
        else:
            decls[name] = (ret, params, pnames)
    return decls


def backend_header(exports_path, prefix):
    for name in exports(exports_path):
        print(f'#define {name} {prefix}{name}')


def main(types_path, exports_path, fortran_dir, cblas_h, suffix, backend_prefix, ptr, out_c, out_h, report_path):
    types = dict(l.split() for l in Path(types_path).read_text().splitlines() if l.strip())
    exported = exports(exports_path)
    fortran = fortran_interfaces(fortran_dir)
    fortran.update({k: v for k, v in EXTENSIONS.items() if k not in fortran})
    cblas = cblas_declarations(cblas_h)

    protos, bodies, forwards, skipped = [], [], [], []
    for name, index in sorted(exported.items(), key=lambda kv: kv[1]):
        public = name + suffix
        backend = backend_prefix + name
        if public in types:
            raise SystemExit(f'OpenBLAS defines the public trampoline symbol {public}')
        actual = types.get(backend)
        if actual is None:
            skipped.append((name, 'not defined by the archive'))
            continue
        if name.startswith('cblas_'):
            d = cblas.get(name)
            if d is None:
                skipped.append((name, 'no declaration in cblas.h'))
                continue
            ret, params, pnames = d
            parameters = ", ".join(params) or "void"
            proto = f'{ret} {public}({parameters})'
            call = f'{backend}({", ".join(pnames)})'
            protos.append(proto + ';')
            if backend_prefix:
                bodies.append(f'extern {ret} {backend}({parameters});')
            bodies.append(f'{proto} {{ {"" if ret.strip() == "void" else "return "}{call}; }}')
            forwards.append((index, public))
            continue
        if not name.endswith('_'):
            skipped.append((name, 'not a Fortran or CBLAS interface'))
            continue
        info = fortran.get(name)
        if info is None:
            skipped.append((name, 'no reference Fortran interface'))
            continue
        kind, nargs, chars = info
        result, params = actual[0], actual[1:]
        sret = kind == 'FUNCTION' and result == 'v' and len(params) in (nargs + 1, nargs + 1 + len(chars))
        fixed = nargs + (1 if sret else 0)
        if len(params) == fixed:
            lengths = None
        elif len(params) == fixed + len(chars) and len(chars) > 0:
            lengths = params[fixed:]
        else:
            skipped.append((name, f'definition {actual} does not fit {kind.lower()} of {nargs} arguments, {len(chars)} CHARACTER'))
            continue
        if any(p != ptr for p in params[:fixed]):
            skipped.append((name, f'definition {actual} passes an argument by value'))
            continue
        ret = {'SUBROUTINE': 'void', 'LOGICAL FUNCTION': 'blasint'}.get(kind, C_TYPE[result])
        args = [f'void *a{k}' for k in range(fixed)] + [f'size_t n{k}' for k in range(len(chars))]
        call_args = [f'a{k}' for k in range(fixed)]
        if lengths is not None:
            call_args += [f'({C_TYPE[l]})n{k}' for k, l in enumerate(lengths)]
        target = f'{C_TYPE[result]} {backend}({", ".join(["void *"] * fixed + [C_TYPE[l] for l in (lengths or [])]) or "void"})'
        proto = f'{ret} {public}({", ".join(args) or "void"})'
        protos.append(proto + ';')
        bodies.append(f'extern {target};\n{proto} {{ {"" if ret == "void" else "return "}{backend}({", ".join(call_args)}); }}')
        forwards.append((index, public))

    guard = '#include <stddef.h>\n#include <stdint.h>\n'
    Path(out_h).write_text('/* Generated by adapters.py. */\n#ifndef LBT_WASI_ADAPTERS_H\n#define LBT_WASI_ADAPTERS_H\n'
                           + guard + '#include <cblas.h>\n' + '\n'.join(protos) + '\n#endif\n')
    with open(out_c, 'w') as f:
        f.write('/* Generated by adapters.py. */\n' + guard + '#include <cblas.h>\n')
        f.write('#include "lbt_wasi_forwards.h"\n')
        for b in bodies:
            f.write(b + '\n')
        f.write('const lbt_wasi_forward_t lbt_wasi_forwards[] = {\n')
        for index, sym in forwards:
            f.write(f'    {{ {index}, (const void *)&{sym} }},\n')
        f.write('};\n')
        f.write(f'const size_t lbt_wasi_nforwards = {len(forwards)};\n')
    with open(report_path, 'w') as f:
        f.write(f'{len(forwards)} exported, {len(skipped)} left out\n')
        for name, why in skipped:
            f.write(f'{name}: {why}\n')


if __name__ == '__main__':
    if sys.argv[1:2] == ['--backend-header']:
        backend_header(*sys.argv[2:])
    else:
        main(*sys.argv[1:])
