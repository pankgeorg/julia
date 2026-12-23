#!/usr/bin/env python3
# This file is a part of Julia. License is MIT: https://julialang.org/license
"""Install what a WASI build needs to compile and link programs without its build tree.

The command link of the build directory records its compiler, link flags and inputs
(cli/wasm-<mode>/config, ffi-config and image-config). This script checks that every input
exists, then copies those inputs, the foreign-call tables the link derives from Julia's
sources, the build-only producer module of the stage before the standard libraries, the
host emitter with its shared libraries, and the target C runtime and headers into an
installation prefix, and writes the link recipe (share/julia/wasi/app-tools.sh) with paths
relative to the prefix.
"""

import argparse
import os
import re
from pathlib import Path
import shlex
import shutil
import subprocess
import sys

NAME = 'install-wasm-app-tools'


def fail(message):
    sys.exit(f'{NAME}: {message}')


def lines(path):
    return path.read_text().splitlines()


def words(line):
    return shlex.split(line)


def copy(src, dst):
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(src, dst)
    shutil.copymode(src, dst)
    return dst


def loader_libraries(libjulia):
    """The libraries libjulia's loader opens itself, from the list it is built with."""
    m = re.search(rb'(?:@?lib[\w.+-]+\.so[\w.]*:){2,}', libjulia.read_bytes())
    return [n.lstrip('@') for n in m.group(0).decode().split(':') if n] if m else []


def host_libraries(readobj, tool, libdir):
    """The shared libraries `tool` needs that its build directory provides, transitively,
    including those libjulia's loader opens."""
    found, pending = {}, [tool]
    while pending:
        current = pending.pop()
        out = subprocess.run([readobj, '--needed-libs', str(current)],
                             check=True, capture_output=True, text=True).stdout
        names = [line.strip() for line in out.splitlines()]
        if current.name.startswith('libjulia.so'):
            names += loader_libraries(current)
        for name in names:
            if not name.startswith('lib') or name in found:
                continue
            path = libdir / name
            if path.exists():
                found[name] = path
                pending.append(path.resolve())
    return found


# Options of the compiler driver whose value is a path, given as the next word or after `=`
# (or directly, for the one-letter ones).
PATH_OPTIONS = ('--sysroot', '-resource-dir', '-isysroot', '-isystem', '-iquote', '-idirafter',
                '-include', '-imacros', '--gcc-toolchain', '-I', '-L', '-B')
PREFIX_MAPS = ('-ffile-prefix-map=', '-fdebug-prefix-map=', '-fmacro-prefix-map=')


def has_path(word):
    return bool(re.search(r'(^|[=,@])/', word)) or \
        any(word.startswith(o) and word[len(o):].lstrip('=').startswith('/') for o in PATH_OPTIONS)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--work', required=True, type=Path, help='the command link directory, cli/wasm-<mode>')
    p.add_argument('--compiler-work', type=Path, help='optional runtime-codegen command link directory')
    p.add_argument('--producer', required=True, type=Path, help='the producer stage directory')
    p.add_argument('--emitter', required=True, type=Path, help='the host julia-image')
    p.add_argument('--headers', required=True, type=Path, help='the built include/julia directory')
    p.add_argument('--contrib', required=True, type=Path)
    p.add_argument('--host', required=True, type=Path)
    p.add_argument('--triple', required=True)
    p.add_argument('--arch', required=True)
    p.add_argument('--features', required=True)
    p.add_argument('--optlevel', required=True)
    p.add_argument('--readobj', required=True)
    p.add_argument('--destdir', default='')
    p.add_argument('--prefix', required=True)
    p.add_argument('--bindir', required=True, help='relative to the prefix')
    p.add_argument('--libexecdir', required=True, help='relative to the prefix')
    p.add_argument('--libdir', required=True, help='relative to the prefix')
    p.add_argument('--includedir', required=True, help='relative to the prefix')
    p.add_argument('--datarootdir', required=True, help='relative to the prefix')
    a = p.parse_args()
    if a.compiler_work:
        for work in (a.work, a.compiler_work):
            if not (work / 'runtime-layout.txt').is_file():
                fail(f'missing runtime layout in {work}, build the command first')
        if lines(a.work / 'runtime-layout.txt') != lines(a.compiler_work / 'runtime-layout.txt'):
            fail('the two commands have different runtime layouts')
        install(a, True, check_only=True)
    install(a, False)
    if a.compiler_work:
        install(a, True)
    else:
        (Path(a.destdir + a.prefix) / a.libexecdir / 'julia' / 'wasi-link-compiler').unlink(missing_ok=True)


def project_program(path):
    # Only the installed project producer takes a seventh argument for optional roots.
    program = path.read_text()
    condition = '\nif length(ARGS) > 5 && !isempty(ARGS[6])\n'
    strict = '        append!(roots, WasmImageCollect.resolve_precompile_roots(ARGS[6]))\n    end\n'
    if program.count(condition) != 1 or program.count(strict) != 1:
        fail(f'cannot locate the standard precompile input in {path}')
    program = program.replace(condition, '\nif any(!isempty, ARGS[6:end])\n')
    return program.replace(strict, strict + """    if length(ARGS) > 6 && !isempty(ARGS[7])
        append!(roots, WasmImageCollect.project_precompile_roots(ARGS[7]))
    end
""")


def install(a, compiler, check_only=False):
    work = a.compiler_work if compiler else a.work
    root = Path(a.destdir + a.prefix)
    tools_lib = Path(a.libdir) / 'julia' / 'wasi'
    tools_share = Path(a.datarootdir) / 'julia' / 'wasi'
    tools_exec = Path(a.libexecdir) / 'julia'
    if compiler:
        tools_lib /= 'compiler'
        tools_share /= 'compiler'
    triple_lib = Path('lib') / a.triple
    if any(c.isspace() for c in str(root)):
        fail(f'the prefix {root} contains whitespace, which an installation does not support')

    # Check every input before anything is copied.
    def need(path, what, executable=False):
        path = Path(path)
        if not path.is_file() or (executable and not os.access(path, os.X_OK)):
            fail(f'missing {what}: {path}')
        return path

    def need_lines(path, count, what):
        text = lines(need(path, what))
        if len(text) < count:
            fail(f'{what} {path} has {len(text)} lines, expected at least {count}')
        return text

    config = need_lines(work / 'config', 3, 'the command link configuration (build the command first)')
    ffi = need_lines(work / 'ffi-config', 8, 'the foreign-call configuration')
    image_config = need_lines(work / 'image-config', 2, 'the image link configuration')
    cxx, ldflags, inputs = (words(line) for line in config[:3])
    sides = words(config[3]) if len(config) > 3 else []
    cc = words(ffi[0])
    nm, node, python = ffi[2], ffi[4], ffi[5]
    runtime, c_sdk_archives = words(ffi[6]), words(ffi[7])
    generator_flags = words(ffi[8]) if len(ffi) > 8 else []
    ld = image_config[1]

    if '-Wl,--whole-archive' not in inputs or '-Wl,--no-whole-archive' not in inputs:
        fail(f'the link inputs in {work / "config"} have no runtime group')
    start, end = inputs.index('-Wl,--whole-archive'), inputs.index('-Wl,--no-whole-archive')
    if inputs[start + 1:end] != runtime:
        fail(f'the runtime in {work / "ffi-config"} differs from the link inputs')
    if compiler != ('--undefined=jl_wasm_compile_method' in ','.join(ldflags)):
        fail(f'unexpected runtime-codegen setting in {work}')
    command = need(work.parent / inputs[0], 'the Julia command entry object')
    archives = [w for w in inputs[end + 1:] if w.endswith('.a')]
    llvm = [w for w in archives if Path(w).name.startswith('libLLVM')]
    archives = [w for w in archives if w not in llvm]
    libraries = [w for w in inputs[end + 1:] if w.startswith('-l')]
    if len(archives) + len(llvm) + len(libraries) != len(inputs) - end - 1:
        fail(f'unexpected link input in {work / "config"}')

    for tool, what in ((cc[0], 'C compiler'), (cxx[0], 'C++ compiler'), (nm, 'llvm-nm'),
                       (node, 'Node'), (python, 'Python'), (ld, 'wasm-ld'), (a.readobj, 'llvm-readobj')):
        need(shutil.which(tool) or tool, f'host tool ({what})', executable=True)
    emitter = need(a.emitter, 'the host emitter julia-image', executable=True)
    producer = need(a.producer / 'julia.wasm',
                    'the producer module (made by the image stages of a compiler-free wasm64 build)')
    producer_config = need_lines(a.producer / 'config', 3, 'the producer link configuration')
    producer_sides = [need(a.producer / (name + '.wasm'), 'a producer library')
                      for name in words(producer_config[3])] if len(producer_config) > 3 else []
    need(a.headers / 'julia.h', 'the built headers')
    project_tools = ('wasm-split-data.py', 'wasm-image-stage.py', a.host / 'launcher.sh',
                     'wasm-image/verify-project.jl')
    project_sources = ('base.jl', 'collector.jl', 'stdlib.jl', 'stdlib-full.txt', 'stdlib-precompile.jl',
                       f'frontend-roots-{a.arch}.txt', 'precompile-roots.jl', 'project.jl', 'prepare-project.jl')
    hints = need(a.contrib / 'wasm-image' / 'project-precompile.jl', 'the project precompile resolver')
    for name in project_sources:
        need(a.contrib / 'wasm-image' / name, 'an image source')
    program = project_program(a.contrib / 'wasm-image' / 'stdlib.jl')
    need(a.contrib.parent / 'VERSION', 'the Julia version')
    for name in ('wasi-link-flags.rsp', 'link-wasm-image.sh', 'wasm-ffi-adapters.mjs',
                 'wasm-ffi-libraries.py', 'check-wasm-locals.py', 'wasi-app-tools/wasi-link.sh',
                 'wasi-app-tools/julia-wasi-config.sh', 'wasm-image/project.sh', *project_tools):
        need(a.contrib / name, 'a script of the source tree')
    entry_source = need(a.contrib.parent / 'cli' / 'wasm-image-main.c', 'the command entry source')
    need(work / 'runtime-layout.txt', 'the runtime layout')
    need(work / 'roots.rsp', 'the foreign-call link roots')
    for f in runtime + archives + llvm + c_sdk_archives:
        need(f, 'a link input')

    def ask(option):
        out = subprocess.run([*cc, option], capture_output=True, text=True)
        if out.returncode != 0:
            fail(f'{cc[0]} {option} failed: {out.stderr.strip()}')
        return out.stdout.strip()

    # The sysroot and resource directory the compiler actually uses: an explicit --sysroot,
    # or the compiler's default one, and the resource directory after any -resource-dir.
    sysroot = None
    for i, w in enumerate(cc):
        if w.startswith('--sysroot='):
            sysroot = Path(w[len('--sysroot='):])
        elif w == '--sysroot' and i + 1 < len(cc):
            sysroot = Path(cc[i + 1])
    if sysroot is None:
        libc = Path(ask('-print-file-name=libc.a'))
        if not (libc.is_absolute() and libc.parent == libc.parents[2] / triple_lib):
            fail(f'cannot find the C sysroot: {cc[0]} has no --sysroot and finds no lib/{a.triple}/libc.a')
        sysroot = libc.parents[2]
    sysroot_lib = sysroot / triple_lib
    resource_dir, builtins = Path(ask('-print-resource-dir')), Path(ask('-print-libgcc-file-name'))
    target_c = {sysroot_lib / n for n in ('crt1-command.o', 'libc++.a', 'libc++abi.a')}
    target_c |= {Path(f) for f in c_sdk_archives}
    target_c |= {sysroot_lib / ('lib' + l[2:] + '.a') for l in libraries}
    target_c |= {Path(f) for f in archives if Path(f).parent == sysroot_lib}
    for f in sorted(target_c):
        need(f, 'a file of the C sysroot')
    c_packages = [Path(f).name[3:-2] for f in archives
                  if Path(f).parent != sysroot_lib and Path(f).name != 'libtarget_parsing.a']
    for f in (work / f'{lib}.{kind}' for lib in ['julia', 'libc'] + c_packages
              for kind in ('functions', 'data', 'decl')):
        need(f, 'a foreign-call table')
    need(builtins, 'the compiler runtime builtins')
    for d, what in ((sysroot / 'include' / a.triple, 'C library headers'), (resource_dir / 'include', 'compiler headers')):
        if not d.is_dir():
            fail(f'missing {what}: {d}')
    if not str(builtins).startswith(str(resource_dir) + '/'):
        fail(f'the builtins {builtins} are outside the resource directory {resource_dir}')

    # The recipe's compiler flags: the build's path options are replaced by the installed
    # sysroot and resource directory, and any other path in a flag stops the installation.
    sysroot_flags = ['--sysroot="$prefix/' + str(tools_lib / 'sysroot') + '"',
                     '-resource-dir="$prefix/' + str(tools_lib / 'clang') + '"']
    def driver(cmd, what):
        out, i = [shlex.quote(Path(cmd[0]).name)], 1
        while i < len(cmd):
            w = cmd[i]
            if w in ('--sysroot', '-resource-dir'):
                i += 2
                continue
            if w.startswith(('--sysroot=', '-resource-dir=') + PREFIX_MAPS):
                i += 1
                continue
            if has_path(w) or (w in PATH_OPTIONS and i + 1 < len(cmd)):
                fail(f'the {what} flags name a path of the build, which an installation cannot keep: {w}')
            out.append(shlex.quote(w))
            i += 1
        return out + sysroot_flags

    def link_flag(w):
        if w.startswith('-Wl,@') and w.endswith('wasi-link-flags.rsp'):
            return '-Wl,@"$prefix/' + str(tools_share / 'wasi-link-flags.rsp') + '"'
        if w.startswith('-Wl,--allow-undefined-file='):
            return None
        if has_path(w):
            fail(f'the link flags name a path of the build, which an installation cannot keep: {w}')
        return shlex.quote(w)

    for w in generator_flags:
        if has_path(w):
            fail(f'the generator flags name a path of the build, which an installation cannot keep: {w}')
    recipe_cc, recipe_cxx = driver(cc, 'C compiler'), driver(cxx, 'C++ compiler')
    recipe_ldflags = [f for f in map(link_flag, ldflags) if f is not None]
    if check_only:
        return

    # The target C runtime and headers, at the layout the compiler driver searches.
    for f in sorted(target_c):
        copy(f, root / tools_lib / 'sysroot' / triple_lib / f.name)
    copy(builtins, root / tools_lib / 'clang' / builtins.relative_to(resource_dir))
    shutil.copytree(sysroot / 'include' / a.triple, root / tools_lib / 'sysroot' / 'include' / a.triple,
                    dirs_exist_ok=True)
    shutil.copytree(resource_dir / 'include', root / tools_lib / 'clang' / 'include', dirs_exist_ok=True)

    # The runtime and its libraries.
    julia_archives = [Path(f) for f in runtime + archives + llvm if Path(f).parent != sysroot_lib]
    for f in julia_archives:
        copy(f, root / tools_lib / f.name)

    copy(command, root / tools_lib / 'loader_exe.o')
    if sides:
        copy(Path(archives[0]).parent / 'wasi-library-exports.rsp', root / tools_share / 'wasi-library-exports.rsp')

    # Foreign-call tables and the link's scripts.
    for f in sorted(work.iterdir()):
        if f.suffix in ('.functions', '.data', '.decl') or f.name == 'roots.rsp':
            copy(f, root / tools_share / 'ffi' / f.name)
    copy(work / 'runtime-layout.txt', root / tools_share / 'runtime-layout.txt')
    for name in ('wasi-link-flags.rsp', 'link-wasm-image.sh', 'wasm-ffi-adapters.mjs',
                 'wasm-ffi-libraries.py', 'check-wasm-locals.py'):
        copy(a.contrib / name, root / tools_share / name)

    entry = root / tools_lib / 'wasm-image-main.o'
    if not compiler:
        # The producer and the emitter.
        copy(producer, root / tools_exec / 'julia-producer.wasm')
        for side in producer_sides:
            copy(side, root / tools_exec / side.name)
        host = root / tools_exec / 'host'
        copy(emitter, host / 'bin' / emitter.name)
        for name, path in host_libraries(a.readobj, emitter, emitter.parent.parent / 'lib').items():
            copy(path, host / 'lib' / name)

        # Headers.
        shutil.copytree(a.headers, root / a.includedir / 'julia', dirs_exist_ok=True)

        # The command entry for an image that defines julia_app_main.
        entry.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run([*cc, *generator_flags, '-c', str(entry_source), '-o', str(entry)], check=True)

        copy(a.contrib.parent / 'VERSION', root / tools_share.parent / 'VERSION')
        for name in project_tools:
            copy(a.contrib / name, root / tools_share / Path(name).name)
        image = root / tools_share / 'wasm-image'
        for name in project_sources:
            copy(a.contrib / 'wasm-image' / name, image / name)
        (image / 'stdlib.jl').write_text(program)
        with (image / 'precompile-roots.jl').open('a') as f:
            f.write('\n' + hints.read_text())

    def installed(f):
        return '"$prefix/' + str(tools_lib / Path(f).name) + '"'

    def installed_c(f):
        return '"$prefix/' + str(tools_lib / 'sysroot' / triple_lib / Path(f).name) + '"'

    recipe = [
        '# Generated by contrib/wasi-app-tools/install-app-tools.py. Sourced by bash with $prefix set.',
        'wasi_triple=' + shlex.quote(a.triple),
        'wasi_arch=' + shlex.quote(a.arch),
        'wasi_features=' + shlex.quote(a.features),
        'wasi_optlevel=' + shlex.quote(a.optlevel),
        'wasi_cc=(' + ' '.join(recipe_cc) + ')',
        'wasi_cxx=(' + ' '.join(recipe_cxx) + ')',
        'wasi_generator_flags=(' + ' '.join(map(shlex.quote, generator_flags)) + ')',
        'wasi_ldflags=(' + ' '.join(recipe_ldflags) + ')',
        'wasi_runtime=(' + ' '.join(map(installed, runtime)) + ')',
        'wasi_archives=(' + ' '.join(installed(f) for f in archives if Path(f).parent != sysroot_lib) + ')',
        'wasi_llvm=(' + ' '.join(map(installed, llvm)) + ')',
        'wasi_libs=(' + ' '.join([*map(shlex.quote, libraries)] +
                                 [installed_c(f) for f in archives if Path(f).parent == sysroot_lib]) + ')',
        'wasi_c_sdk_archives=(' + ' '.join(map(installed_c, c_sdk_archives)) + ')',
        'wasi_bin="$prefix/' + a.bindir + '"',
        'wasi_spec="$prefix/' + a.datarootdir + '/wasi-libraries"',
        'wasi_sides=(' + ' '.join(sides) + ')',
        'wasi_c_packages=(' + ' '.join(c_packages) + ')',
        'wasi_ld=' + shlex.quote(Path(ld).name),
        'wasi_nm=' + shlex.quote(Path(nm).name),
        'wasi_node=' + shlex.quote(Path(node).name),
        'wasi_python=' + shlex.quote(Path(python).name),
        'wasi_lib="$prefix/' + str(tools_lib) + '"',
        'wasi_share="$prefix/' + str(tools_share) + '"',
        'wasi_entry="$prefix/' + str(tools_lib / 'wasm-image-main.o') + '"',
        'wasi_emitter="$prefix/' + str(tools_exec / 'host' / 'bin' / emitter.name) + '"',
        'wasi_producer="$prefix/' + str(tools_exec / 'julia-producer.wasm') + '"',
        'wasi_host="$prefix/' + str(Path(a.datarootdir) / 'wasi-host' / 'run.mjs') + '"',
        'wasi_julia="$prefix/' + str(Path(a.bindir) / 'julia') + '"',
        'wasi_includedir="$prefix/' + str(Path(a.includedir) / 'julia') + '"',
    ]
    (root / tools_share / 'app-tools.sh').write_text('\n'.join(recipe) + '\n')

    scripts = [('wasi-app-tools/wasi-link.sh', tools_exec / ('wasi-link-compiler' if compiler else 'wasi-link'))]
    if not compiler:
        scripts += [('wasi-app-tools/julia-wasi-config.sh', Path(a.bindir) / 'julia-wasi-config'),
                    ('wasm-image/project.sh', Path(a.bindir) / 'julia-wasm-image')]
    for script, dest in scripts:
        text = (a.contrib / script).read_text()
        depth = '/'.join('..' for _ in dest.parent.parts)
        text = text.replace('@PREFIX_FROM_SCRIPT@', depth).replace('@RECIPE@', str(tools_share / 'app-tools.sh'))\
            .replace('@LIBEXEC_JULIA@', str(tools_exec))
        out = root / dest
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(text)
        out.chmod(0o755)


if __name__ == '__main__':
    main()
