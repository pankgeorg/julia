# WebAssembly (WASI)

Julia has experimental support for cross-compiling to a
WebAssembly command module for WASI preview 1. Use `wasm32-wasip1` for
32-bit pointers or `wasm64-wasip1` for 64-bit pointers. The runtime has one
Julia thread. It uses
`wasi_snapshot_preview1` for system calls and the small `julia_host` import
module for task switching and asynchronous libuv operations (`task_switch`,
`wait`, `wake`, and `io`). The 64-bit sysroot uses the preview 1 calls with
`_wasm64` suffixes and 64-bit pointer arguments.

The full wasm64 image runs scripts and the REPL on Node and in a browser.
It includes Pkg and numerical libraries. The default command
interprets Julia code that has no compiled entry in the image. An optional
build can compile eligible methods at run time. Packages that call native
libraries need those libraries available to the command. See
[Running Julia](#running-julia) for the differences between the two hosts.

## Prerequisites

* The source builds of GMP, libgit2, OpenBLAS and SuiteSparse read patches
  from the WASI JLL recipes. Make fetches the Git commit pinned in
  `deps/wasi-jll-recipes.version` into the source cache. To use a local
  checkout instead, set `WASI_JLL_DIR` to its absolute path in `Make.user`.
  It should contain `recipes/<Name>/patches/`.
* Install the native C and C++ build tools from the [general build
  instructions](build.md#required-build-tools-and-external-libraries),
  including Git, GNU Make 4.3 or later and CMake 3.23 or later for SuiteSparse.
  Make builds a native flisp
  and its dependencies in a host prefix to generate the bootstrap data.
  The native compilers default to `gcc` and `g++` and can be set with
  `HOSTCC` and `HOSTCXX`. Python 3.11 or later is needed for the
  standard-library image preflight, which uses `tomllib`, and for the WASI
  link tools. The target uses OpenBLAS's C translation of LAPACK, so the
  WASI compiler configuration has no Fortran compiler.
* The tested host tools are Clang/LLVM and LLD 23.1.4 from
  `JuliaLang/llvm-project`, tag `julia-23.1.4-2` (revision
  `998dcd33d849921c6d45fba9ae02d89401bc51b3`). The LLVM binaries, including
  `wasm-ld` and the LLVM archive and object utilities, run on the build host.
  Clang must support WASI at the selected width and use the standard
  WebAssembly exception-handling encoding for SjLj. The target LLVM and SDK
  runtime sources use the separate `LLVM_WASI_SHA1` pin in
  `deps/llvm.version`. Make supplies the target and exception-handling flags.
* Use Node.js with JavaScript Promise Integration (JSPI,
  `WebAssembly.Suspending` and `WebAssembly.promising`). The engine also
  needs standard WebAssembly exception handling and tail calls. For
  `wasm64-wasip1` it needs Memory64, including 64-bit tables. Node.js
  24.22.1 on AArch64 Linux was tested without feature flags.

For a full wasm64 build with target LLVM already available, budget several
hours, around 24 GiB of host memory and around 25 GiB of free disk space.
These are planning estimates for a four-job build with the full standard
library image.

### WASI SDK

By default (`USE_SYSTEM_WASI_SDK=1`), use an installed SDK and set
`WASI_SYSROOT` if Clang needs an explicit sysroot path. To build the SDK
from the tree's pinned sources, put `USE_SYSTEM_WASI_SDK := 0` in
`Make.user` in place of the `WASI_SYSROOT` line below. This needs Git and
Ninja in addition to CMake and the Clang/LLVM tools above. The Julia build
installs the selected width's SDK before compiling target dependencies.
To build the SDK alone, run `make -j4 -C "$build/deps" install-wasi-sdk`
after configuring the build directory.

The sysroot supplies the command CRT, libc, libm, `libsetjmp`, `libdl`,
the WASI signal, mmap, process-clock and getpid emulation archives, and the
static C++ runtime. A separately installed sysroot can contain both widths
in separate `include/<triple>` and `lib/<triple>` directories.

* The wasm32 SDK uses `WebAssembly/wasi-libc` at wasi-sdk 34 (revision
  `2e6fb9d8ee0cdf9e431fbcabe8af3115de000a13`), built statically with setjmp
  and dlmalloc enabled.
* The wasm64 SDK uses the memory64 port in `trcrsired/wasi-libc` at
  `33983baf671eaa50da2ec0f7c9e9eeceb1f089b1` with the setjmp runtime from
  the wasm32 pin above, including its 32-bit label and `__c_longjmp` tag.
  The port corrects the types of the 64-bit constants and their format macros
  for `int64_t` and `uint64_t`. At wasm64 the single-thread pthread stubs are
  in the separate `libwasi-emulated-pthread.a` archive. At wasm32 the
  requisite stubs are in `libc.a`.
* At both widths the SDK builds libc++, libc++abi and libunwind from
  `LLVM_WASI_SHA1` with libc++ ABI version 1. The libraries enable RTTI,
  filesystem, localization and wide characters, with serial parallel
  algorithms and the pthread backend over the single-thread stubs. The
  libc++ configuration leaves `LIBCXX_HAS_MUSL_LIBC` off. It uses standard
  WebAssembly exception handling (`-fwasm-exceptions` and
  `-mllvm -wasm-use-legacy-eh=false`) and
  `-fno-optimize-sibling-calls`. The members of `libunwind.a` are included
  in `libc++abi.a`. A libc++ patch restricts the z/OS locale fallback in
  `libcxx/include/__locale_dir/locale_base_api.h` to `__MVS__`.

The recipe uses the Git commits in `deps/wasi-sdk.version` and
`deps/llvm.version` and stages the SDK at `$build/deps/wasi-sdk/<triple>/sysroot`. It builds
compiler-rt builtins from `LLVM_WASI_SHA1` if Clang's resource directory
lacks them. The sysroot records the C++ source revision in
`.cxx-notices.json` and locally built compiler-rt in `.compiler-rt-notices.json`.
The build uses a resource directory at
`$sysroot/lib/clang-resource` inside the generated sysroot. Pass
`-resource-dir="$sysroot/lib/clang-resource"` along with
`--sysroot="$sysroot"` to Clang when using this SDK outside Julia's Makefiles.

For an installed SDK, use compiler-rt builtins from `LLVM_WASI_SHA1`.
Clang looks for `libclang_rt.builtins.a` under `lib/<target>` in its resource
directory. Check that it finds a readable archive for each width you intend
to use.

```sh
toolchain=/path/to/llvm/bin
sysroot=/path/to/wasi-sysroot

for sdk_width in 64 32; do
    target=wasm${sdk_width}-wasip1
    builtins=$("$toolchain/clang" --target="$target" --sysroot="$sysroot" \
        -print-libgcc-file-name) || exit 1
    printf '%s: %s\n' "$target" "$builtins"
    test -f "$builtins" && test -r "$builtins" || exit 1
done
```

The output should name the archives under `wasm64-unknown-wasip1` and
`wasm32-unknown-wasip1`, respectively.

## Compiling Julia

Start from a fresh source checkout. For example, from an existing Julia clone,
run `git worktree add --detach /path/to/julia HEAD`. Set the example paths to
the checkout, an empty out-of-tree build directory, the installed tools, and
the intended installation prefix. Use a separate build directory per target
width and code-generation configuration.

```sh
src=/path/to/julia
build=/path/to/build-wasm64
prefix=/path/to/install-wasm64
toolchain=/path/to/llvm/bin
sysroot=/path/to/wasi-sysroot
notices=/path/to/wasi-notices.toml
node=/path/to/node
python=/path/to/python3
width=64

make -C "$src" O="$build" PYTHON="$python" configure
cat > "$build/Make.user" <<EOF_CONFIG
XC_HOST := wasm${width}-wasip1
WASI_TOOLCHAIN_BINDIR := $toolchain
WASI_SYSROOT := $sysroot
WASI_NOTICE_MANIFEST := $notices
WASI_NODE := $node
WASI_PYTHON := $python
JULIACODEGEN := none
EOF_CONFIG

make -j4 -C "$build" PYTHON="$python" julia-src-release
```

Set `width=32` and choose new build and installation paths for wasm32.
On a fresh build directory, `configure` may print an incomplete-arguments
diagnostic from `relative_path.py` and `find` diagnostics for `base` and `doc`
before it creates the directories.
`PYTHON` selects the interpreter for dependency staging, while `WASI_PYTHON`
selects it for the command link and the image preflight. The checkout needs
to be writable for the default dependency and standard-library source caches.
The recipes fetch inputs during the build. WASI-specific Git sources use
a shallow fetch of the commit in each `.version` file. For a local mirror,
use Git's `url.<base>.insteadOf` setting to redirect the repository URLs.
The cache stores bare repositories by name and commit. Run `make -C "$build/deps" get`
and `make -C "$build/stdlib" get` to fetch the inputs for the selected target
configuration ahead of time. The standard-library target downloads JLL
`StdlibArtifacts.toml` metadata directly into the checkout. The native
flisp dependencies use a separate cache at `$build/deps/host/srccache`.
The generated Base files and staged libraries go in the build directory.
`julia-src-release` builds the static runtime archive
`usr/lib/libjulia-internal.a` and its dependencies. The release executable
target is `julia-wasm`, which links `usr/bin/julia.wasm`. The usual `release`
target also selects the WASI command link.

To stage Base sources and standard libraries separately from the command link,
run `make -j4 -C "$build" PYTHON="$python" julia-base julia-stdlib`.

At wasm64, `make` (or `julia-wasm`, `release`) also builds the full image
and links it into `usr/bin/julia.wasm`. It configures an IR-only producer
build in `wasm-bootstrap/wasm64/release/producer` inside the build directory
and runs the bootstrap stages there: the Compiler seed, the lowered, kernel
and compiler stages, Base, and the standard libraries (see "Optional code
generation" below). The command is then linked from the verified manifest of
the last stage with this build's runtime. The producer needs the
[target LLVM prefix described below](#optional-code-generation). Prepare
that prefix before starting the full build. The native emitter requires a
host LLVM with the WebAssembly backend. Make builds this tool in the
producer's sibling `host` directory by default. To use one built from the
same checkout with `make julia-image`, set `WASI_JULIA_IMAGE` to its path.
The producer takes the target settings of this build and records them on first use.

```sh
cat >> "$build/Make.user" <<EOF_CONFIG
WASI_LLVM_PREFIX := /path/to/target-llvm
EOF_CONFIG

make -j4 -C "$build" PYTHON="$python"
make -j4 -C "$build" PYTHON="$python" install prefix="$prefix"
```

In a build that links stage 5 from a managed or shared producer, the image
expects the data and configuration directories at `../share` and `../etc`
relative to the executable directory. `make install` checks those relative
paths. Set `prefix` and `DESTDIR` to place the installation. The installation
can be moved as a whole.

The JavaScript host is pinned in `deps/wasi-host.version`. The build fetches
that Git snapshot into the source cache and checks its interface version
against `cli/wasm-host.json`. Set `WASI_HOST_DIR` to an absolute checkout
to work locally. Use `WASI_HOST_GIT_URL` and `WASI_NOTICES_GIT_URL` for
mirrors of the pinned repositories. The host pins the notice collector and
renderer in `notices.version`. Use `WASI_NOTICES_DIR` for a local copy.

Set `WASI_JULIA_SOURCE_URL` (default `https://github.com/JuliaLang/julia`)
and `WASI_HOST_SOURCE_URL` (default the host pin repository) to the canonical
repositories for the checkouts being installed. Fetch mirrors do not change
these values. The receipt labels both revisions as local by default. Set
`WASI_JULIA_PUBLISHED=1` or `WASI_HOST_PUBLISHED=1` only after verifying that
the corresponding repository serves the exact commit used for the build.

The WASI install saves licence files and a link receipt under
`share/wasi-licenses`. The collector reads the
command's link configuration, resolves the compiler driver's implicit inputs,
and includes notices for the archives, installed standard libraries and bundled
artifacts. It checks installed files against the Julia sources, generated Base
files, standard-library receipts and source archives, and artifact tree hashes.
Keep the dependency sources, archives and build receipts until installation
finishes. To prepare a distribution, use the host checkout or the
extracted host directory in the same source cache. For example, with
the default cache and the pinned host, run

```sh
sha=$(awk '/^HOST_WASI_SHA1 / {print $3}' "$src/deps/wasi-host.version")
host="$src/deps/srccache/wasi-host-$sha"
make -C "$host" distribution JULIA_SOURCE="$src" prefix="$prefix"
```

This writes `THIRD-PARTY-NOTICES.txt`, `.html` and `.json` in
`share/julia`. Text and HTML stand alone. Ship the licence directory
alongside the machine-readable manifest. For a nondefault cache pass
`SRCCACHE` to both makes. For a staged install pass the same `DESTDIR`.

The in-tree SDK and LLVM recipes record archive hashes and source revisions.
Provide notices for an external SDK, LLVM from `WASI_LLVM_PREFIX`, compiler-rt
builtins copied from Clang, or other inputs without a matching build receipt
using `WASI_NOTICE_MANIFEST`. This is a TOML file with one `[[component]]` table
per component. Each table needs `name`, `version`, `license`, `source`, and
`texts`. Use `inputs` for linked object and archive paths and `bundled` for
individual installed paths relative to `share/julia`. Input and full licence
text paths resolve relative to the manifest. An input may appear in multiple
component tables. Use an SPDX expression in `license` and include
`commit` or `sha256` if neither the version nor the URL gives a full commit.
When supplying a custom image, add an entry for its object to record any
additional components baked into it. A manifest-linked image's relocated
input is `cli/wasm-release/image.o` in the build directory (use `wasm-debug`
for a debug build).

Building the full image from scratch takes substantial time to infer and emit
code. The Base-stage guest can use substantial memory while building its
image. An unchanged build can reuse the guest, emission and link outputs.
In a Git-enabled build, a change to `base/version_git.jl` invalidates the
Base and library stages.

The full image uses the library list in `contrib/wasm-image/stdlib-full.txt`. Set
`WASI_IMAGE_STDLIB_PROFILE=minimum` to use
`contrib/wasm-image/stdlib-minimum.txt`. Image settings such as
`WASI_IMAGE_HELD` also reach the managed producer's stages.

The full profile uses `contrib/wasm-image/stdlib-precompile.jl` for additional
concrete specializations. Set `WASI_IMAGE_STDLIB_PRECOMPILE` to an absolute
path to select a different file, or set it to an empty value to disable this
input. The minimum profile defaults to an empty value. Use one
`precompile(Tuple{...})` statement per line, with standard libraries qualified
by their module names. Stage 5 resolves the signatures after loading the
profile. It skips and counts statements that name an absent library. A
statement that names resident libraries must resolve to a concrete
specialization. A command with a run-time compiler can use the same stage-5
manifest.

The checked-in inventory was generated with the AArch64 Linux Julia binary
at commit `1eaa2a1bb5a304a54f0d28704fe9af6eadc8cbf9` and its bundled default
system image (`lib/julia/sys.so`). To reproduce it, run that binary as
`julia --startup-file=no --compiled-modules=existing contrib/wasm-image/generate-stdlib-precompile.jl`.
The generator loads libraries from `@stdlib` and traces the workloads in
`contrib/wasm-image/precompile-workloads/` with the same standard-library
load path and isolated, offline depots.

`WASI_IMAGE_STDLIB_SOURCE` and `WASI_IMAGE_STDLIB_ROOTS` build a variant of the
library stage in `stage5-variant`. In the IR-only build directory that owns
the stages, set the variant variables and run `make julia-wasm-image` to link
the variant command or `make check-wasm-image` to link and check it. The
default command and `make install` reject variant settings when they use
stage 5 from either a managed or a shared producer. A build that selects a
shared producer also rejects stage-building goals.

The stage goals stop earlier. From a build directory with a managed producer,
`julia-wasm-build`, `julia-wasm-seed`, `julia-wasm-lowered`,
`julia-wasm-kernel`, `julia-wasm-compiler`, `julia-wasm-base` and
`julia-wasm-image` build the producer module and stages 0 to 5 in the
producer, and the corresponding `check-wasm-*` goals boot the images.

`WASI_IMAGE_MANIFEST` or `WASI_IMAGE_OBJECTS` replaces the stages with an
image you already have. Pass one of them as a Make variable to `make` and
`install`, or set it in `Make.user`, with an absolute path. They are
mutually exclusive.

* `WASI_IMAGE_OBJECTS` names a single already-relocated WebAssembly image
  object.
* `WASI_IMAGE_MANIFEST` names the manifest for the image members. The linker
  recipe checks it against the target runtime layout and relocates its
  members. Set `WASI_JULIA_IMAGE` to the native `usr/bin/julia-image` executable
  from a separate out-of-tree Julia build of the same source, configured
  without `XC_HOST` and built with `make julia-image`. This is also the host
  tool that emits objects and a manifest from target-produced bitcode and a
  serialized heap. For WebAssembly emission, the native LLVM build must
  include the WebAssembly backend. If the native build uses source
  dependencies (`USE_BINARYBUILDER=0`) and an installed host linker, set
  `USE_SYSTEM_LLD=1` to skip the bundled LLD build.

If the manifest path points to a file that has yet to be created, Make reports
`No rule to make target '…/manifest.json', needed by '…/cli/wasm-release/image.o'`
for the release link.

At wasm32 the default goal does not build the image yet. `julia-wasm` and
`install` stop with this message:

```text
The compiler-free WASI command for wasm32-wasip1 requires an image. Build one with make julia-wasm-image, then set WASI_IMAGE_MANIFEST to the manifest it names, or set WASI_IMAGE_OBJECTS.
```

`make julia-wasm-image` writes the manifest to
`wasm-bootstrap/wasm32/release/producer/cli/wasm-release/stage5/emitted/manifest.json`.

Installation puts the module in `bin/julia.wasm`, a shell launcher in
`bin/julia`, the JavaScript host in `share/wasi-host`, Julia's sources and
staged data, including the standard libraries' sources, in `share/julia`, and
the startup file in `etc/julia`. The installation does not refer to the
build directory. The launcher runs `NODE`, or `node` from `PATH`, which must
be Node 24 or later. The command uses code from the linked image and
the interpreter by default. C calls can use symbols from the command
and its startup libraries. The
runtime build omits libssh2 and builds and installs SuiteSparse's static libraries.
OpenBLAS is a single-threaded static library whose LAPACK is its C
translation, and libblastrampoline's interface forwards to it without loading
libraries. libgit2 is built without threads or SSH, with
HTTPS over OpenSSL; preview 1 has no permission bits, so repositories it
creates have `core.filemode` false. `umask`, `getrlimit` and `setrlimit` fail with
`errno` set to `ENOSYS`. The Node host delivers guest interrupts cooperatively
at suspension points. The default linear stack is 16 MiB. The engine stack
the host grants also bounds the usable depth. The default linear-memory limit
is 4 GiB at wasm32 and 16 GiB at wasm64.

### Replacing a library

The default WASI build installs six shared libraries beside the command.
The same files work with release, debug and application commands built
against the same SDK and library ABI. Each is a stock `wasm-ld -shared`
module. A replacement takes effect on the next start. No Julia object,
command link or image build is needed.

| File | Installed source | Other startup library it may import |
| --- | --- | --- |
| `libgmp.wasm` | GMP 6.3.0 | |
| `libmpfr.wasm` | MPFR 4.2.2 | GMP |
| `libbtf.wasm` | SuiteSparse 7.14.0, BTF | |
| `libklu.wasm` | SuiteSparse 7.14.0, KLU | BTF |
| `libldl.wasm` | SuiteSparse 7.14.0, LDL | |
| `libgit2.wasm` | libgit2 1.9.8 including LibXDiff | |

Build Julia with `WASI_HOST_DIR` pointing to a host checkout with loader
ABI 3 until the host pin includes it. Set `WASI_STATIC_LIBS=1` for a static
command. Installing that command removes the six managed files and their
replacement kit from the prefix.

#### Build and swap one file

Start in an empty directory on Linux. Put the matching LLVM tools
(`clang`, `llvm-ar`, `llvm-nm`, `llvm-ranlib`, `wasm-ld`) on PATH.
Use Bash, GCC for build-machine tools, GNU make, tar, bzip2, gzip and
patch. Set `prefix` to the installation and `sysroot` to the matching
WASI SDK sysroot. Use absolute paths without spaces. Choose any name from
the table without its `.wasm` suffix and use the command's pointer width.

```sh
arch=wasm64
name=libgmp
spec="$prefix/share/wasi-libraries"
bash "$spec/unpack-library.sh" "$name" "$name-src"
```

The exact archives are in `$spec/sources`, including libgit2 at
`22ebbe6b04048de51b74d4735de48503f9f3a7b6`. The unpack script applies
the files in `$spec/patches` in build order. MPFR has no patch. Edit
`$name-src` now. When adding translation units, include them in the source
build or the file list in a local copy of the kit. Then run

```sh
bash "$spec/build-library.sh" "$name" "$name-src" "$arch" "$sysroot"
cp "$prefix/bin/$name.wasm" "$name.original"
cp "$name.wasm" "$prefix/bin/"
"$prefix/bin/julia" -e 'println(Base.GMP._version(), " ", big(123)*big(321))'
```

The last line checks startup and GMP arithmetic. Check the modified API
with a library-qualified call, for example
`ccall((:added_gmp, "libgmp"), Cint, (Cint,), 8)` for a new
`int added_gmp(int)`. Restore with
`cp "$name.original" "$prefix/bin/$name.wasm"`. MPFR builds a temporary
GMP for configure checks. Only the MPFR archive enters its shared link.

#### Interface

Use trusted replacements. They share Julia's memory, table, stack pointer,
exception tag and access to host services. Keep the C calling conventions,
structure layouts, library data, allocation callbacks and required symbols.
The loader checks names and kinds. A wrong signature can trap on use.
Julia checks GMP's major version and limb width when it first loads GMP.

The command provides the SDK libc and libm functions and data, including
the common allocator, streams and errno. The installed
`wasi-library-exports.rsp` lists command exports by name.
`wasi-library-symbols.txt` lists additional runtime and bundled-library
entries including OpenSSL, zlib, PCRE2, libuv, AMD, COLAMD and
SuiteSparse_config. Keep these as imports. The loader binds command names
first, then the dependency in the table. The runtime interposes on
`close`, `mmap`, `munmap` and `raise`. The GMP exception shim in
`wasm-gmp.c` forwards to Julia's exception handlers.

The link script exports all definitions and `__wasm_call_ctors`, and uses
position-independent code, `dylink.0` and local binding with `-Bsymbolic`.
The loader allocates aligned static data and table space, resolves GOT
entries and applies relocations. Unresolved weak addresses are zero and
unresolved weak calls trap. Strong imports and required command bindings
must resolve before constructors run. Constructors run in table order
after host attachment and stack setup. They may suspend through JSPI.
Julia is still uninitialized. A failure prevents startup and cannot undo
external effects of earlier constructors.

Opening a known library reuses the loaded instance. Additional C exports
are visible through its handle and qualified calls. A Wasm function type
does not encode pointer annotations or variadic declarations. New functions
use fixed signatures. Wrap new variadic APIs in fixed C functions. Use explicit
C argument types and the supported Julia foreign-call ABI. Resolve pointers
in `__init__` when precompiling packages. Arbitrary late loading, unloading,
extra dependencies, TLS and shared memory are unsupported. The linear stack
and engine stack have separate limits. Ordinary C frames lack Julia's
generated stack checks.

Serve all six siblings as `application/wasm` in browsers. Workers fetch
them in parallel with revalidation and streaming compilation. Restart the
Worker or call `loadImage` again. A cached compiled command retains its
compiled companions. Invalidate service-worker caches and update any
deployment-specific integrity pins for the changed URL. The Julia image
manifest covers only the command and image chunks.

### Installing the image data separately

The default installation embeds image data in the command. To install the code
and data chunks into a separate prefix, run

```sh
split_prefix=/path/to/install-wasm64-split
make -j4 -C "$build" PYTHON="$python" install prefix="$split_prefix" \
    WASI_IMAGE_DATA_SPLIT=24000000
```

Give `WASI_IMAGE_DATA_SPLIT` a positive byte count to set the maximum data file
size, or use `WASI_IMAGE_DATA_SPLIT=single` for one data file.
The launcher still points to `bin/julia.wasm`. Keep that file, its
`julia.wasm.data.json` manifest and the chunk files together. The Node and
browser hosts recognize the split marker in the module and load all data
before Julia starts.

To package an existing linked command, run:

```sh
python3 contrib/wasm-split-data.py input.wasm output/julia.wasm --chunk-size 24000000
```

Create the output directory first and copy the companion libraries into it. Add `--separate-debug` to move DWARF and
Wasm names into `julia.wasm.debug.wasm`. The loader does not need that file.
The splitter supports constant-offset active segments in one defined memory
exported as `memory`. It rejects modules with a Wasm start section or a
data-count section.

Both hosts check the layout and file sizes, recompute the layout digest
in the module's marker, and verify the SHA-256 of the code and each chunk.
Deployments that provide file integrity separately can skip file hashes
with `--no-verify-image` on the Node host (or in `WASM_HOST_OPTIONS` for the
installed launcher) or `config.verifyImage = false` when calling browser
`boot`. The browser verifies the code and chunks with Web Crypto. It streams
chunks into memory and needs an extra chunk buffer when a chunk crosses an
extent boundary. Serve the manifest and chunks beside the code URL in a
secure context, and serve the code as `application/wasm`.
To reuse a compiled split module with browser `start`, obtain it with
`loadImage`. Each instance loads its own copy of the data into its memory.

Version 2 of the manifest stores the initial memory in 64 KiB pages.
The first Wasm section, `julia.image_data`, carries the 32-byte SHA-256 of
compact UTF-8 JSON. The field order is
`[version, initial_pages, [[name, size, sha256], ...], [[offset, length], ...]]`.
The code size and hash describe the complete Wasm, including this marker.

The Wasm engine's module size limit applies to the remaining Wasm file,
including any custom sections kept in it. The data chunks still contribute
to total transfer size and must fit at their original offsets in initial
linear memory.

### Building a Julia image from a project

Use an installed wasm64 Julia with the application tools below. The builder
runs on Linux and needs GNU coreutils, util-linux `unshare` with user and
network namespaces enabled, and a **native** Julia of the same version
(`JULIA`, default `julia` on PATH). Supply a project with a resolved v2
`Manifest.toml`. Populate the native depot first, for example with
`julia --project=myproject -e 'using Pkg; Pkg.instantiate()'` if you want
Pkg to fetch missing sources. The builder uses the depots in `JULIA_DEPOT_PATH`
for read-only lookup and keeps its native Julia cache in scratch.

For a project that depends on DataStructures, with optional hints in
`statements.jl`, check the inputs and then build and run the image.

```sh
export JULIA=/path/to/native/bin/julia
"$prefix/bin/julia-wasm-image" myproject my-wasm --check --compiler=no --precompile statements.jl
"$prefix/bin/julia-wasm-image" myproject my-wasm --compiler=no --precompile statements.jl
NODE=/path/to/node24 my-wasm/bin/julia --startup-file=no -e 'using DataStructures'
```

Choose a new output directory whose absolute path contains no whitespace
or `::`. The builder publishes it after all requested variants have linked,
started, passed verification and finished packaging. It includes a launcher,
the split module and data files, and a private copy of the project, package
sources and selected cached artifacts in `share/julia`. Leave `JULIA_PROJECT`
unset and keep the bundled depot on the depot path. Like a native sysimage,
the image retains the versions of modules it loaded even after a project switch.

Use trusted inputs. The producer executes package code and evaluates hints.
The producer and automatic checks use separate network namespaces with no
external routes, offline Pkg settings and explicit guest directories. The
checks start the assembled module with the bundled host, project and depot,
private scratch and no guest access to host processes or inherited environment
variables. They check resident dependencies, versions, package origins and
the compiler setting. The installed launcher for normal use retains its
usual host filesystem, environment, process and network access.

* `--check` stops after host preflight. It checks build tools, the manifest
  dependency graph, direct UUIDs, bundled standard-library pins and cached
  package tree hashes. Re-resolve with the target Julia version if
  `julia_version` differs. Replace path dependencies with pinned trees.
  The builder selects portable and matching WASI artifacts from the cache.
  It rejects bindings without a target match, including ones in packages
  that might never load. Warnings about `deps/build.jl` and unlinked
  `ccall` and `@ccall` libraries can include inactive branches and miss
  computed names. A host binary or build script cannot supply a missing
  target library. A linked library may lack specific symbols or signatures.
* `--allow-adapted` is for a depot you deliberately modified for WASI.
  It lists mismatched package hashes and missing target bindings and allows
  these cases to proceed as **unverified** against the manifest and target
  artifacts. It does not patch sources, substitute host binaries or relax
  graph, version or missing-source checks. A successful boot cannot establish
  that every package feature works.
* `--compiler=no` (default) interprets calls without compiled code.
  `--compiler=yes` links the run-time compiler. `--compiler=both` links
  the same emitted image twice into `lean/` and `compiler/` under the output.
  The latter two settings need the optional compiler archives described below.
* `--precompile FILE` adds one `precompile(Tuple{...})` per line, for example
  `precompile(Tuple{typeof(Base.pop!), DataStructures.Stack{Int}})`.
  Blank lines and comment lines are ignored. Stage 5 loads the full library
  list and the project's direct dependencies, including the dependencies
  and extensions those imports actually load. It keeps the standard
  precompile roots and skips the additional held-specialization pass
  (`WASI_IMAGE_HELD=0`). It reports user lines without an exact concrete
  specialization and continues. Accepted roots request compilation.
  The host preflight cannot check guest method resolution.
* `--browser` adds `browser/` in each prefix with the module and sidecars,
  host modules and `julia-share.tar` for `boot` below. Use
  `JULIA_PROJECT=/julia/share/julia/environments/image` in the browser.
  Packages that store absolute build paths may also need the depot at
  `/depot`. The default Node launcher maps this path when
  `WASM_HOST_OPTIONS` is unset. Review bundled sources, manifests, preferences
  and artifacts before distributing an image.

Allow an hour or more, at least 10 GiB of temporary disk and substantial
memory. A full stage can use 12 GiB of guest memory and large workloads
can exceed 23 GiB. Set `TMPDIR` for scratch space. Stock Node limits
wasm64 memory to 16 GiB. Going higher requires both a producer built
with a suitable `WASI_MAX_MEMORY` (0 omits the maximum) and a higher-limit
engine selected with `NODE`. Splitting data helps keep the code module
below V8's 1 GiB module limit. It does not lower guest memory requirements.

### Tools for building programs

`make install-wasm-app-tools` installs, on top of `make install` and with the
same `prefix` and `DESTDIR`, what compiling and linking a program for the
target needs without the build directory. Use a compiler-free
`wasm64-wasip1` build with staged images.
The tools are a separate target because the producer, native emitter, target
runtime archives and headers add substantially to the installation size.
If `WASI_IMAGE_PRODUCER` is set, keep the shared producer's stage 4, including
`cli/wasm-<mode>/stage4/julia.wasm`, and its host emitter available as well as
stage 5. The goal stops with an error for wasm32 and for builds given
`WASI_IMAGE_MANIFEST` or `WASI_IMAGE_OBJECTS`.

To include the compiler link for project images, first complete a matching
run-time-codegen command build as described below, then install from the
compiler-free build with
`make -C "$build" install-wasm-app-tools prefix="$prefix" WASI_IMAGE_COMPILER_BUILD="$jit_build"`.
This includes the second command's link recipe, runtime, LLVM archives and
foreign-call tables. The image builder checks both links against the same
runtime layout.

* `libexec/julia/julia-producer.wasm` is the producer module of the Base
  stage: the code-generating runtime with Base's heap and code linked in. It
  runs Julia for the target and writes a program's serialized heap and its
  unoptimized IR. It holds no standard libraries. A program loads the ones
  it uses from `share/julia/stdlib` and must declare them in its project, or
  load them with `using` from `@stdlib`.
* `libexec/julia/host` holds the native emitter `julia-image` with its shared
  libraries. It turns the heap and IR into target objects and a manifest.
* `libexec/julia/wasi-link` links those with the runtime, its libraries and
  the command entry into a module, as the build links `julia.wasm`.
* `lib/julia/wasi` holds the runtime and library archives, the command entry
  object, and the target C runtime and headers with the compiler's builtins.
  `share/julia/wasi` holds the foreign-call tables, the link scripts and
  `app-tools.sh`, the recipe the two scripts read.
* `bin/julia-wasi-config` prints the commands and flags, one argument per
  line.

The host needs the build's Clang, `wasm-ld`, `llvm-nm`, Node 24 or later and
Python 3. Put these tools on PATH under the names used at build time. The installation
can be moved as a whole: the compiler flags name the installed sysroot and
resource directory relative to the prefix, whether the build used an explicit
`WASI_SYSROOT`, Clang's default sysroot or the tree's SDK. As with `install`,
the prefix must not contain spaces.

A program's C entry is `julia_app_main`, which takes the command's arguments
as `main` does. The installed `main` starts the runtime from the linked
image, calls it, runs the exit hooks with its result and returns that result
as the exit status. An uncaught exception is reported on stderr and the
command exits with status 1. Run `make check-wasm-app-tools` after installing
the application tools, with the same `prefix` and `DESTDIR`. The check builds
`contrib/wasi-app-tools/hello.jl` with `--trim=safe` from the installation,
runs it and checks its arguments, exit status, exit hook and an uncaught
exception.

`--trim` support is partial. A trimmed program must replace the parts of
Base's start-up that trimming cannot keep, as `hello.jl` does. Base's own exit
hook runs the functions registered with `atexit` by dynamic calls, which
trimming removes, and a trimmed image keeps the hook's binding only while the
program's code refers to it, so `atexit` functions do not run. Code that
keeps a call to `Base.donotdelete` fails to link, because the generated call
does not match the builtin's WebAssembly signature.

### Optional code generation

For the image-production guest, configure another build directory as above
with `JULIACODEGEN := LLVM`. The default dependency recipe cross-compiles the
pinned LLVM IR libraries without a backend. It uses a native `llvm-tblgen`
23.1.4. Set `LLVM_HOST_TABLEGEN` to its path in `Make.user` or provide a
matching tool in `usr/host/tools`, the toolchain binary directory, or `PATH`.

To build a target LLVM prefix from source, configure an empty directory
using the same target, toolchain and SDK settings as the runtime.

```sh
llvm_build=/path/to/build-target-llvm
tblgen=/path/to/native-llvm-tblgen
make -C "$src" O="$llvm_build" PYTHON="$python" configure
sed 's/^JULIACODEGEN := none$/JULIACODEGEN := LLVM/' "$build/Make.user" \
    > "$llvm_build/Make.user"
cat >> "$llvm_build/Make.user" <<EOF_CONFIG
LLVM_HOST_TABLEGEN := $tblgen
EOF_CONFIG
make -j4 -C "$llvm_build/deps" PYTHON="$python" install-llvm
```

Use `$llvm_build/usr` as `WASI_LLVM_PREFIX`. Run these commands before adding
`WASI_LLVM_PREFIX` to the runtime's `Make.user`. If you also want a run-time
compiler, add `LLVM_WASI_CODEGEN := 1` to the LLVM build configuration before
running `install-llvm`. The resulting prefix can serve both builds.

To reuse a target LLVM, set `WASI_LLVM_PREFIX := /path/to/target-llvm` in
the new build directory's `Make.user`. Use an absolute path containing only
ASCII letters, digits, underscores, dots, slashes, plus signs and hyphens.
A source build stages a reusable prefix at `$build/usr`
as part of the build, or you can stage LLVM alone with
`make -j4 -C "$build/deps" install-llvm` from a configuration without
`WASI_LLVM_PREFIX`. The prefix contains `lib/libLLVM*.a` and LLVM's
public and generated headers under `include/llvm` and `include/llvm-c`.
When staging an existing LLVM build tree, use its `llvm-headers` install
component and copy its static component archives into `lib/`.

Use `LLVM_WASI_SHA1` in `deps/llvm.version` and the settings in `deps/llvm.mk`.
The generated `include/llvm/Support/VCSRevision.h` uses `LLVM_WASI_VC_REVISION`,
the upstream commit behind `LLVM_SHA1`, for the bitcode producer string.
The installed `lib/.wasi-llvm-notices.json` receipt records the upstream tag
and the actual WASI source commit. Build LLVM with RTTI, C++ exceptions,
assertions and ABI-breaking
checks disabled, and leave `LLVM_ASSERTIONS=0` in Julia's configuration.
Use the matching WASI SDK and libc++ ABI and the same standard WebAssembly
exception-handling and setjmp/longjmp flags as Julia, including
`-mexception-handling -mllvm -wasm-enable-sjlj -mllvm -wasm-use-legacy-eh=false`.
Keep sibling-call optimization disabled with `-fno-optimize-sibling-calls`.

Before compiling or linking against the prefix, Make reads the version,
target triples and requested backend from installed headers and checks that
the expected static archives are readable and nonempty. It also requires
disabled LLVM threads, zlib, zstd and ABI-breaking checks. The check samples
the headers and trusts the archives. The prefix provider must supply all
generated headers, including `llvm/IR/Attributes.inc`, and ensure the archive
objects match the headers, assertion mode, C++ ABI and exception model.
For the image producer a prefix with no backend is sufficient. The runtime
compiler needs a prefix built with the WebAssembly backend and its additional
static libraries. Reusing target LLVM requires neither TableGen nor
`llvm-config`. Use a fresh build directory when changing the LLVM prefix.

From the Julia build directory configured with `JULIACODEGEN := LLVM`,
`make -j4 PYTHON="$python" julia-wasm-build` builds `usr/bin/julia-build.wasm`.
The build module can start without an image when invoked for image output.
Set `WASI_JULIA_IMAGE` in `Make.user` to the native emitter, then run
`make -j4 PYTHON="$python" julia-wasm-seed` to build the Compiler seed.
See `contrib/julia-image.md` for the seed and the host emitter inputs. The
seed contains a partial Base.
`make -j4 PYTHON="$python" julia-wasm-lowered`, `julia-wasm-kernel` and
`julia-wasm-compiler` build bootstrap stages 1 to 3, each with the linked
producer of the stage before it. The default goal does not build them. These
goals need `WASI_LLVM_PREFIX`. The compiler stage compiles the inferred
closure of the selected Compiler and bootstrap methods.
`julia-wasm-base` builds stage 4 on the compiler stage: the producer runs
`base/sysimg.jl` with the native build's arguments and no standard libraries.
The image compiles the Julia frontend's entry points listed in
`contrib/wasm-image/frontend-roots-<arch>.txt` and carries Compiler code
valid in the worlds the image uses. With `WASI_IMAGE_HELD=1` (the default),
the collector also adds eligible specializations retained by the build that
lack compiled code in the latest world (`contrib/wasm-image/held.jl`).
`WASI_IMAGE_HELD=0` omits this extra collection pass.

`julia-wasm-image` builds stage 5 on the Base image in the same IR-only
producer. It uses Python 3.11 or later to check the staged library projects
and verifies that the target dSFMT symbol used by Random is a linker root.
The library set defaults to `full`. Set `WASI_IMAGE_STDLIB_PROFILE=minimum`
for a smaller image with Test, Random and LinearAlgebra. Both lists are in
`contrib/wasm-image/`. The producer loads their packages in dependency
order from the target's staged standard-library directory. With
`WASI_IMAGE_HELD=1` the library stage also collects eligible specializations
retained by its build and infers them in the stage's worlds. It runs each of
the REPL and Pkg workloads only if `WASI_IMAGE_HELD=1` and the selected
profile includes the corresponding library. The REPL workload
(`contrib/wasm-image/repl-workload.jl`) types a few lines with input
highlighting on to exercise the keystroke path. The full profile includes
Pkg, Tar and their dependencies. The offline Pkg workload
(`contrib/wasm-image/pkg-workload.jl`) installs a packed registry, installs
and resolves packages, and installs an artifact from a local file server.
It uses a temporary depot and removes it before image collection.

The manifest is `cli/wasm-<mode>/stage5/emitted/manifest.json` in the
producer build. The goal links it into `stage5/command/julia.wasm` with
`JULIACODEGEN=none`. A variant uses `stage5-variant` for both paths.
Use `check-wasm-image` to boot that command, check library residency, run
Test and Random, and audit the compiled Compiler and frontend code.

The command without a compiler cannot interpret a body that calls `llvmcall`.
Stages 4 and 5 therefore compile every method that does and whose signature
names its only specialization, whether or not the build called it
(`llvmcall_specializations` in `contrib/wasm-image/base.jl`). A type argument
gives a second specialization, `Core.TypeEgal{T}` in place of `Type{T}`, which
is the one an interpreted call reaches; both are compiled. With the full
library set these are Random's SIMD helpers, which `rand(1000)` reaches, and
three `Base.FastMath.pow_fast` methods. A method with type variables that
calls `llvmcall`, such as one in a package loaded at run time, is compiled
only for the specializations the image's compiled code or the stage's other
roots reach. Any other call fails with "`llvmcall` requires the compiler".

From a WASI build directory, `make -j4 wasm-image-inputs` prepares an
IR-only producer under `wasm-bootstrap/<arch>/<mode>/producer`. It also
builds the native `julia-image` in the sibling `host` directory if
`WASI_JULIA_IMAGE` is unset. To build just the native tool, run
`make -j4 wasm-image-host-tool`. Set `HOSTCC` and `HOSTCXX` in the calling
build as needed. Put other native settings in the host build's
`Make.wasi-image-host.user` to, for example, select a system host LLVM
with the WebAssembly backend. The producer uses the caller's target SDK
and `WASI_LLVM_PREFIX`. The two builds use separate build directories and
configuration files.
The producer records its target configuration on first use. If the compiler,
SDK, LLVM prefix or build flags change, use a fresh build directory or remove
the managed `producer` directory before rebuilding.

`make -j4 wasm-image-base-files` stages the producer's generated Base
files and the Compiler, JuliaSyntax and JuliaLowering source links.
Their input list is `producer/base/wasm-image-inputs.list`.
`make -j4 wasm-image-layout` writes the calling build's runtime fingerprint
to `cli/wasm-<mode>/runtime-layout.txt`. The producer's fingerprint is at
the same relative path inside its build directory.

To build the experimental runtime compiler and linker into the command
module, configure a separate build directory with `WASM_RUNTIME_CODEGEN := 1`
and a compatible `WASI_LLVM_PREFIX` with the WebAssembly backend. At wasm64,
`make` and `make install` use a local producer by default, just as in the
compiler-free build. This lets either command build independently. The
runtime compiler exports a growable function table, and the Node and browser
hosts supply the service that installs generated code.

#### Building both commands from one image

First run `make` in the compiler-free build as above. Use the same source
revision, SDK, target and build mode in the runtime-codegen build. Point
`WASI_IMAGE_PRODUCER` at the completed producer and set `jit_llvm` to the
target LLVM prefix with the WebAssembly backend.

```sh
jit_build=/path/to/build-wasm64-jit
jit_prefix=/path/to/install-wasm64-jit
jit_llvm=/path/to/target-llvm-with-webassembly-backend
make -C "$src" O="$jit_build" PYTHON="$python" configure
sed '/^WASI_LLVM_PREFIX[[:space:]]*:=/d' "$build/Make.user" > "$jit_build/Make.user"
cat >> "$jit_build/Make.user" <<EOF_CONFIG
WASM_RUNTIME_CODEGEN := 1
WASI_LLVM_PREFIX := $jit_llvm
WASI_IMAGE_PRODUCER := $build/wasm-bootstrap/wasm64/release/producer
EOF_CONFIG

make -j4 -C "$jit_build" PYTHON="$python" julia-stdlib
make -j4 -C "$jit_build" PYTHON="$python"
make -j4 -C "$jit_build" PYTHON="$python" install prefix="$jit_prefix"
```

The shared producer supplies `cli/wasm-<mode>/stage5/emitted/manifest.json`,
all its object members and `cli/wasm-<mode>/stage5/link.sources`. The source
list starts with `wasi-link-sources-v1` and has one `root relative-path sha256`
record per Julia source used by the foreign-call symbol scan. The consumer
checks the SHA-256 of each file, including the required `base/gmp.jl` and
`base/mpfr.jl` entries, before building its runtime. The scanners use the
resolved paths that passed verification. The consumer compares its runtime
layout with the manifest before preparing the link.

| Root | Make override | Default |
|:-----|:--------------|:--------|
| `source` | `WASI_FFI_SOURCE_ROOT` | The consumer's Julia source checkout |
| `data` | `WASI_FFI_DATA_ROOT` | The consumer's build data directory (`usr/share`) |
| `extra` | `WASI_FFI_EXTRA_ROOT` | The directory of `WASI_IMAGE_STDLIB_SOURCE`, when set |

Use absolute paths for overrides and leave `WASI_FFI_EXTRA_ROOT` empty only
when the list has no `extra` entries. The source paths must fit in Make words
and cannot contain whitespace. Keep the bundle and byte-identical copies of
the listed sources. Stage the consumer's standard libraries with
`make julia-stdlib` first, as above, or set `WASI_FFI_DATA_ROOT` to an existing
matching data tree, such as an installation's `share` directory. Source
symlinks stay within their root. Standard-library package staging symlinks
may also point to the corresponding package under the configured `source`
root or, for a build's `usr/share`, the build's `stdlib` directory. Files
within such a staged package stay within that package. Legacy lists of
absolute paths still work when every listed file exists and is readable and
the required numeric sources are listed, without content verification.

Run stage-building goals in the owning build directory and finish any producer rebuild before
linking a consumer. The consumer uses the native emitter in the producer's
sibling `host/usr/bin` unless `WASI_JULIA_IMAGE` names a different one. Set it
in the consumer if the first build used an external emitter. Use `WASI_IMAGE_PRODUCER`,
`WASI_IMAGE_MANIFEST` or `WASI_IMAGE_OBJECTS` one at a time.

The same variable can select a completed producer for either command at
wasm32. Build that image explicitly with the stage goals first.

Each installation uses `bin/julia` and `bin/julia.wasm`.
To stage both in one prefix, give one launcher and its module matching basenames such as `julia-jit` and `julia-jit.wasm`.
The launchers can share `share` and `etc` when both builds use the same sources and install layout.

In such a command, `--compile` selects when the compiler is asked for code.
`--compile=no` never asks, whatever a module sets. `--compile=min` asks only
for bodies the interpreter cannot run, such as `llvmcall`, and on explicit
requests for a code instance's code (`jl_compile_codeinst`, as `invoke` with a
code instance makes); so do `yes` and `all`. `--compile=yes`, the default,
also asks for a specialization on the third interpreter entry for a method
outside the system image. A force-compile marker or a loop outside the
system image triggers a request on the first entry.

An explicit `invoke` keeps the supplied CodeInstance's callable entry.
Under `yes`, dispatch counts boxed template calls separately for each
existing concrete specialization. Observation never creates a specialization.
The next call after eleven samples of at least one millisecond each
(excluding nested compilation) requests specialized code. To limit clock
reads on cheap calls, dispatch samples every call for the first twelve
visits, every twelfth up to visit 144, then every 144th. An expensive
sample restarts this schedule. The intervals use the boxed threshold
and its square.

Interpreted methods from the system image normally request code on entry 24.
This gives a hot boxed caller time to specialize and inline its callees.
The three thresholds scale together as one, four and eight times
`JULIA_WASM_TIER_THRESHOLD`. Set `JULIA_WASM_TIER_IMAGE=0` to skip automatic
requests for system image methods. Methods loaded from source or a package
cache are still counted.

Under `yes` and `all`, `precompile` explicitly requests code for an eligible
specialization without waiting for its entry count. `--compile=all` asks
on the first interpreter entry and keeps existing compiled entries.
Top-level code, opaque closures and an interpreted unspecialized template
stay interpreted under every setting. A template whose body the interpreter
cannot run leads to a request for the specialization of the call. Code that
runs during a request or inference is not counted. Nothing is asked for while
an image is being produced. A process that writes a package's cache file
runs as the command without a
compiler does: calls are interpreted and not inferred at dispatch, except a call
whose body the interpreter cannot run, which is still inferred at dispatch. A
module's `Base.Experimental.@compiler_options compile=min`, the only value the
macro accepts, applies `min` to its methods and those of its submodules.
`JULIA_WASM_TIER_THRESHOLD`, `_LOOPS`, `_MAX_STATEMENTS`, `_BUDGET_MS`,
`_BUDGET_SHARE`, `_RETRIES`, `_MIN_STACK`, `_MAX_COUNTERS`, `_IMAGE` and `_TRACE` adjust
the automatic policy. They are described in `src/wasm-jit-tier.h`.
`host/test/guest-jit-tier/check-jit-tier.sh` checks these
policies; it takes the width and inputs as the drivers below do.

The command built without codegen also defaults to `--compile=yes`. Calls
reuse compiled image code when available and interpret other supported bodies
without inferring them for execution. Explicit requests for inference still
run the inference engine.

The `guest-jit-link/check-jit-link.sh`, `guest-jit-worlds/check-jit-worlds.sh`
and `guest-jit-ffi/check-jit-ffi.sh` drivers under `host/test/`
take the width and use `WASI_JULIA_INPUTS` to locate the configured
runtime-codegen build. Set `WASI_JIT_OUTPUT` to the fixture output directory.
The linker driver always runs its standalone controls. Clang compiles the
wrong-width control object from a C source with no sysroot headers.
To run that driver's image checks, set `WASI_JULIA_LEAN_INPUTS` to a
compiler-free build and `WASI_BASELINE_HEADERS` to the baseline Julia tree's
`src` directory. Select the Compiler seed with `WASI_JULIA_PRODUCER` or supply
a relocated object with `WASI_JIT_IMAGE`. The worlds driver also accepts those
image settings. When using `WASI_JULIA_PRODUCER`, use the same source revision,
target width and build mode (`JULIA_BUILD_MODE`) for the producer and the
runtime builds. The drivers run `make julia-wasm-seed` in the producer.

The worlds driver's image modes and the foreign-call driver emit small
images using the seed module, heap, emitter and runtime layout.
`WASI_JULIA_PRODUCER` supplies these by default. To specify them directly, set
`WASI_JULIA_SEED_MODULE`, `WASI_JULIA_SEED_HEAP`, `WASI_JULIA_IMAGE_TOOL` and
`WASI_RUNTIME_LAYOUT`. These four settings supply inputs for image emission.
The worlds driver first links a separate initial fixture and requires
`WASI_JIT_IMAGE` or `WASI_JULIA_PRODUCER` for that link, including in its
image modes. The `wasm-fixture-jit-ffi` target links its C test
library into the module and includes it in the linked-library descriptor.

`guest-jit-repl/check-jit-repl.sh` needs an image with Base, the standard
libraries and REPL: by default it builds `julia-wasm-image` in
`WASI_JULIA_PRODUCER` and uses that build's staged standard libraries, and
`WASI_JIT_IMAGE` with `WASI_JULIA_STDLIB` selects another image. Through the
`wasm-fixture-jit-repl` goal it links the ordinary command from that image in
the runtime-codegen build (`WASI_JULIA_INPUTS`) and, if
`WASI_JULIA_LEAN_INPUTS` names a build without codegen, the lean command too.
It installs each beside the standard libraries and runs scripts, `-e`, a
package from the depot in `WASI_JIT_DEPOT`, and the REPL on a pseudo-terminal.
It runs the lean command with the default compile setting.

A Julia callback called from C that throws transfers control to the Julia
handler selected for the exception, through the C frames between them, as
`longjmp` does. A C frame's own `setjmp` is bypassed, its code after the call
does not run, and resources held by C are not released. This is the same as
on native platforms. The callback runs on the stack of its task.

Before a call of a C function pointer, compiled code checks that the callee's
wasm type is the call's: a function of a linked library, a callback, or a
`@cfunction` of generated code has a known type. A call of another type, of
data or of an unknown address raises an error instead of trapping. A null
function pointer raises `UndefRefError`.

## Running Julia

With an installed image, run either the shell launcher (which uses `NODE`
or looks up `node` on `PATH`) or the Node loader directly.

```sh
NODE="$node" "$prefix/bin/julia" -e 'println(1+1)'
"$node" "$prefix/share/wasi-host/run.mjs" --argv0="$prefix/bin/julia" \
    "$prefix/bin/julia.wasm" -e 'println(1+1)'
```

On a terminal, start the full-image REPL and enter `1+1`. Press Ctrl-D to
exit. To try the script entry point, write a Julia file and pass its path.

```sh
NODE="$node" "$prefix/bin/julia"
printf '%s\n' 'println(1+1)' > hello.jl
NODE="$node" "$prefix/bin/julia" hello.jl
```

The Compiler seed also accepts a file through its bootstrap script entry point.

The default Node launcher is for trusted modules. It preopens the host's
root directory, passes the host environment, and lets the guest start and
signal processes with the launching user's permissions. TCP, UDP and DNS
are available through libuv, including with explicit preopens or
`--self-spawn`. The installed launcher forwards loader options from
`WASM_HOST_OPTIONS`.

* `--dir=HOST[::GUEST]` replaces the default root preopen with the specified
  directories. Repeat it for each directory and use an absolute guest path.
  Explicit preopens disable environment inheritance and spawning by default
  and permit the guest to signal only itself and its own children. Use
  `--env=NAME[=VALUE]` or `--host-env` to pass selected values or the whole
  host environment. The loader sets `PWD` to the guest path of the host
  working directory when a preopen contains it.
* `--allow-processes` restores permission to start processes and to signal
  other processes the launching user can signal. A native child runs with
  the launching user's permissions outside the guest's preopens.
* `--self-spawn` limits an already permitted spawn to the guest's `argv[0]`,
  which starts another instance of the same module. With explicit preopens,
  spawning still requires `--allow-processes`. This filter applies only to
  the executable.
* `--signal-exit-grace-ms=N` sets the time Node allows for deferred fatal
  signal handling, including output drain, after it accepts the signal.
  The default is 1000 milliseconds and child instances inherit the setting.
  A timeout ends the run with status 128 plus the original signal number.
  A second deferred fatal signal ends the run with status 128 plus the
  second signal number. A managed parent sees the corresponding signal.
  Node must get an event-loop turn to deliver a signal or act on a timeout.

Self-signals are handled within the module, and children are signalled
through their process handles. When permitted, signals to ancestor module
instances travel over the loader's control streams. Signals to a process
group or to all processes are rejected.

With Julia's signal handlers enabled on WASI, unwatched `SIGUSR1` and
`SIGUSR2` are ignored. Linux Julia uses `SIGUSR1` for a profile peek
and `SIGUSR2` for internal thread signalling.

Guest file names and symbolic link targets retain their bytes. Managed
child instances also receive argument and environment bytes. On Linux,
child processes can start in directories with arbitrary path bytes.
Native processes launched through Node require UTF-8 executable names,
arguments and environment entries. Unix socket paths and recursive watch
roots also require UTF-8. Node can omit recursive events for names that
are not UTF-8. A recursive event delivered without a filename reports a
filename encoding error.

For a browser, serve the module and `share/wasi-host/` over HTTP with
`application/wasm` for the module. Use a browser with the same WebAssembly
features listed above. Import `boot` from `web-run.mjs` in a page or
dedicated worker. Call `boot(config, out)` with the module URL, Julia arguments
(including `argv[0]`), and a tar of the installed `share/julia` tree as a bundle.
Create the tar with `tar --format=gnu --owner=0 --group=0 -cf julia-share.tar -C "$prefix" share/julia`
and unpack it at `/julia` in the guest by setting `at` on the bundle entry.
See the `config` object in `host/test/web/cases/e-1plus1.json`.

To serve a local smoke-test page from the split installation, copy the
installed module and host files and mount the standard-library bundle.

```sh
page=$(mktemp -d)
cp -R "$split_prefix/bin" "$split_prefix/share/wasi-host" "$page/"
tar --format=gnu --owner=0 --group=0 -cf "$page/julia-share.tar" \
    -C "$split_prefix" share/julia
cat > "$page/index.html" <<'EOF_HTML'
<!doctype html>
<meta charset="utf-8">
<title>Julia WASI</title>
<pre id="output"></pre>
<script type="module">
import { boot } from "./wasi-host/web-run.mjs";
const output = document.getElementById("output");
const decoder = new TextDecoder();
const { run } = await boot({
    module: "./bin/julia.wasm",
    args: ["/julia/bin/julia", "-e", "println(1+1)"],
    bundles: [{ url: "./julia-share.tar", at: "/julia" }],
    files: [{ path: "/julia/bin/julia", text: "#!/bin/sh\n" }],
}, (fd, bytes) => { output.textContent += decoder.decode(bytes); });
const status = await run.done;
if (status !== 0) output.textContent += `Julia exited with status ${status}\n`;
</script>
EOF_HTML
"$python" -m http.server --bind 127.0.0.1 --directory "$page" 8000
```

Open `http://127.0.0.1:8000/` in a browser that passes the engine probe
below. The page should print `2`.

`boot`, including the worker's start message, and the lower-level `start`
take an `installCode` option that defaults to `true`. The loader synchronously
compiles and installs the modules emitted by the guest compiler. A Content
Security Policy with `script-src` or its `default-src` fallback must allow
WebAssembly byte compilation in the realm running the host. Include
`'wasm-unsafe-eval'` in the page's policy or in the worker script's HTTP
response policy for a URL-backed dedicated worker. See the [Content Security Policy specification](https://www.w3.org/TR/CSP/#can-compile-wasm-bytes).

With `installCode: false`, the guest receives `ENOSYS` and stops asking
the host to install code. If the engine or its policy refuses to compile a
generated module, the guest receives status 9 (`host could not compile WASI
runtime module`). It keeps that method specialization interpreted without
retrying it if its body can run in the interpreter. This fallback applies to
code generated after startup. The loader still needs permission to compile
the command module itself.

The loader preopens the in-memory root and supplies output through `out(fd, bytes)`.
Supply `config.engineStack` in bytes if the loader cannot measure the engine's
JSPI stack bound. The web host has no child processes. Its TCP sockets are
loopback only: the guest can listen on and connect to `127.0.0.0/8`, `::1`,
IPv4-mapped loopback and the wildcard addresses within one instance. Binding
another address fails with `EADDRNOTAVAIL` and connecting to one with
`ENETUNREACH`. Each direction of a connection holds at most 256 KiB that its
reader has not read; a non-blocking write takes what fits. The page can open
a byte stream to a guest listener. In a page that runs the host itself, call
`connect(port, {address, ondata, ondrain, onend, onclose})` on the object
`web.mjs` returns (`(await boot(...)).sys` with `boot`). Its `write`
returns the number of bytes accepted, and `ondrain` reports when room is
available again. When the host runs in a dedicated worker (`web-worker.mjs`), call
`new WorkerLoopback(worker).connect(port, callbacks)` from `loopback.mjs` on
the page side. The promise resolves to a connection with `space`, `write`,
`end` and `close`, and it uses the same callbacks as the direct connection.
Only the direct connection exposes `queued`, `pause()` and `resume()`.
The connection is refused with `ECONNREFUSED` when nothing listens on the
port or its backlog is full. Name lookup handles numeric addresses, `localhost`, and empty or null
node names for wildcard or loopback addresses.

## Checks

The following targets use the compiler-free runtime build from above. They
link their own fixture modules and can run before a full image is available.

```sh
make -j4 -C "$build/cli" check-wasm-sockets
make -j4 -C "$build/cli" check-wasm-gc-ceiling
```

`make -j4 PYTHON="$python" check-wasm-seed` runs from the top level of that
LLVM-enabled IR-only build directory with `WASI_JULIA_IMAGE` set as above.
Run it at each target width when checking a reused LLVM prefix. It loads the
seed image and checks rejection of mismatched image members.

`check-wasm-lowered`, `check-wasm-kernel`, `check-wasm-compiler`,
`check-wasm-base` and `check-wasm-image-fixture` check the bootstrap stages and
a small fixture image the same way. `check-wasm-base` also boots the Base image
with `argv[0]` pointing into the build's `usr/bin` directory and checks that it
prints `2` for `println(1+1)` and runs inference compiled. `check-wasm-stages-reproducible` builds stages 0 to 3
twice and compares them byte for byte. See `contrib/julia-image.md`.

`make -j4 PYTHON="$python" check-wasm-seed-reproducible` runs three fresh
seed stages with the same build module and input paths. It compares the
heap, unoptimized archive, manifest and linked command byte for byte.
The seed producer uses the standard Node runner with logical wall,
monotonic and CPU clocks. The wall clock starts at the Unix epoch or
at `SOURCE_DATE_EPOCH` if passed in the guest environment. A timed wait
advances the wall and monotonic clocks to the deadline on timeout.
These clocks are independent of host file timestamps. The entropy stream
depends on the build module, stage program and source contents, guest
arguments and environment, and any input heap. The temporary output names
are ignored.
The seed recipe passes `--reproducible-image` and the stage's source list
before the module name. This mode takes Julia options followed by
`-- PROGRAM [args...]`. The source list is a host file containing guest
paths. The producer stages Base and Compiler under one preopen, starts in
`/julia/share/julia/base`, and writes the candidate archive and heap under
`/julia/output`. Its working directory and executable name are guest paths.
Base and Compiler record filenames relative to the source directory as in
a native build. The WASI compile rules use fixed prefixes for the checkout,
build directory, dependency source cache, sysroot, Clang resource directory,
toolchain binaries and target LLVM prefix in file macros and debug information.
Use fresh out-of-tree build directories to apply these flags to dependencies.

Comparisons across tool locations use the same tool versions, options and
archive contents. The pinned SDK recipe also maps paths when it compiles
wasi-libc, the C++ runtimes and any missing compiler-rt builtins. An external
SDK, reused compiler-rt archive or prebuilt target LLVM can still contribute
paths from its own build. For example, an installed `libc++abi.a` can carry
source literals from `fallback_malloc.cpp.o` and `private_typeinfo.cpp.o`.
Moving the same archive leaves those literals in place. To change them,
rebuild the archive with source prefix maps.

The command retains DWARF by default. To produce a smaller copy, keep the
original and run `llvm-objcopy --strip-debug INPUT.wasm OUTPUT.wasm`.
Runtime source literals remain in the stripped copy.

The three-run target reuses one compiled runtime and stages the sources
and candidate outputs in fresh host directories. The third run also adds
the build directory as a caller preopen option.

`WASI_RUNNER` sets the runner command prefix. The recipe appends its
filesystem mappings with `--image-dir`. These mappings define the complete
set of guest preopens and determine the guest working directory. Guest libc
allocates memory for the preopen table during startup, and the image
preserves the identity hashes of objects allocated in that process.
The runner ignores caller `--dir` entries during image production and
reports an error if their guest names are `/julia` or below it. Use
`WASI_IMAGE_RUNNER_FLAGS` for additional producer options, including explicit
environment entries passed with `--env`. `--host-env` applies to ordinary
runs only.

The host checkout's `./check` runs its tests, and `TESTS.md` lists their
inputs. A test runs when the inputs it needs are given and is reported
skipped otherwise; `./check --list` shows which. Arguments select tests by
name or area, `--width=32` or `--width=64` selects a memory width, and
`--slow` adds the long tests, such as libuv's own tests. Set `NODE` to the
Node executable, `JULIA_SOURCE` to `$src`, `BUILD32` and `BUILD64` to
configured builds without codegen (with `julia-src-release` built in each),
and `INSTALL` to an installed wasm64 Julia. The fixture modules of the
builds' tests are built once per width with
`make -C "$build/cli" wasm-fixture-<name>`. The checks use Bash, Python 3
with access to a pseudo-terminal, and the `openssl` command for a loopback
TLS certificate.

```sh
build32=/path/to/build-wasm32
build64=/path/to/build-wasm64
work=/path/to/host-checks

NODE="$node" JULIA_SOURCE="$src" BUILD32="$build32" BUILD64="$build64" \
    INSTALL="$prefix" "$host/check" --work="$work"
NODE="$node" JULIA_SOURCE="$src" BUILD64="$build64" "$host/check" --width=64 uv-signals
```

To smoke-test installed release images on Linux without a build directory, run the
following command with the prefixes and browser executable paths for the release.
Omit any optional prefix or browser that you do not have. If the release was
linked from a different commit than the one baked into the image, set
`link_revision` to the release link's Git commit. Otherwise omit `--revision`
to use the baked commit as the release revision.

```sh
"$host/test/smoke/smoke.sh" --node "$node" --prefix "$prefix" \
    --revision "$link_revision" \
    --jit-prefix "$jit_prefix" --split-prefix "$split_prefix" \
    --browser "chromium=$chromium,firefox=$firefox" --out "$work/smoke"
```

The smoke check writes `results.tsv`, `summary.md` and a log per executed case.
It measures time to first guest output and records the module and split data
sizes in bytes. Browser checks use the installed host files and the split
prefix when supplied. They run in a loopback-only Bubblewrap network namespace.

The runner uses `make -C "$build/cli" wasm-fixture-<name>` to build
each module from the configured SDK, staged headers, and target archives.
The standalone fixtures exercise libc and libuv directly. The Core
fixtures use the command's runtime archives and generated FFI tables.
To link an embedding fixture, use `wasm-fixture-embed-core` with a
compiler-free build or `wasm-fixture-embed-image` with an image.
`WASI_IMAGE_MANIFEST` or `WASI_IMAGE_OBJECTS` gives one as for the normal
command. Without either, the image fixtures (`embed-image` and the `jit-`
fixtures) link the seed manifest of the IR-only build `WASI_JULIA_PRODUCER`,
and `jit-repl` its library image, verified with the emitter in
`WASI_JULIA_IMAGE`. Build them there first with `julia-wasm-seed` or
`julia-wasm-image`. `WASI_JULIA_PRODUCER` defaults to the build itself when it
is the IR-only build, and otherwise to its managed producer in
`wasm-bootstrap/<arch>/<mode>/producer`.
Set `WASI_FIXTURE_SOURCE` to the absolute path of the C main. Core fixtures
link an empty image ABI object and initialize Julia in Core-only mode.
`WASI_FIXTURE_OBJECTS` accepts additional objects for the fixture and
`WASI_FIXTURE_WRAP` accepts the names of symbols they wrap.
`WASI_FIXTURE_DIR` selects the output directory and defaults to
`$build/cli/wasm-fixtures-release` for a release build.

To probe browser engine features before building a Julia image, set `browser`
to the path of a Chromium or Firefox executable and run the standalone probe.
It checks the engine in a page and in a worker.

```sh
web_tests="$host/test/web"
browser_work=/path/to/browser-checks
"$node" "$web_tests/serve.mjs" --browser="$browser" \
    --profile="$browser_work/profile" --map=t="$web_tests" --timeout=45 /t/probe.html
```

The browser tests are those of the `web` area: set `BROWSER` as well to run
them. They use Bash, GNU `tar`, `pgrep`, Python 3, Node for the local
server, and a headless browser. The fixture cases take their modules from
`BUILD64`, and `BUILD32` with `--slow`, and two cases of compiled code take
`LOOP64`, the module that `host/test/loop-poll/check.sh` links from the seed
of an IR-only build at wasm64. Set `JIT_INSTALL` to the installation prefix of
the compiler command and its standard libraries to also check run-time code
installation. `host/test/web/run-web-checks.sh --case CASE worker` runs one
browser case in a worker, with `BROWSER`, `NODE`, `WORK` and the inputs of
that case. Use
`--case jit-install page` or `--case jit-install worker` to check a first call
and a redefinition. The `jit-install-csp` and `jit-install-throw` page cases
check that compilation refusal leaves the method running in the interpreter.
