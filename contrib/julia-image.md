# Emitting a code image on a host

`make julia-image` builds an opt-in tool in `usr/bin` with the host's LLVM-enabled Julia build.
It is excluded from `make install`.
The tool links the AOT pipeline and backend emission code into the executable.
It initializes LLVM without starting Julia or creating a JIT. Native replay is
tested on AArch64 Linux with the default AOT compiler settings. WebAssembly emission requires
the WebAssembly backend in the host LLVM build.

```sh
contrib/wasm-runtime-layout.sh llvm-ar wasm-ld node wasm32 libjulia-internal.a > runtime-layout.txt
julia-image emit --runtime-layout runtime-layout.txt --heap input.ji wasm32-wasip1 generic '+exception-handling,+tail-call' 2 1 input.a image object bitcode
julia-image verify image/manifest.json
contrib/link-wasm-image.sh julia-image wasm-ld wasm32 runtime-layout.txt image/manifest.json image.o
```

The `emit` arguments are the triple, CPU, LLVM feature string, optimization level (0–3),
debug level (0–2), input archive, new output directory and one or more output kinds
(`object`, `bitcode`, `assembly`). Write `-` for an empty feature string. The supported cross
triples are wasm32 and wasm64 WASI preview 1. Use the producer's LLVM version
and resolved CPU and feature string. The optimization and debug levels select
the settings for host emission. The bootstrap guest defaults to `-O1 -g1`.
Set `WASI_IMAGE_GUEST_FLAGS` to override those defaults. Host emission uses
`WASI_IMAGE_OPTLEVEL`, which defaults to 2, and debug level 0.
WebAssembly emission uses
static relocation, the small code model, standard WebAssembly exception handling, SjLj and
tail calls.

WASI emission requires `--runtime-layout FILE`. Generate this file from the exact target runtime
release archive selected for the final link. The script extracts the archive's layout object,
links it as a small module and calls the same fingerprint function used by the runtime's startup
check. The module needs no imports
or Julia initialization. Use a Node version with memory64 support for a wasm64 runtime.
Native replay omits this option.

Use the self-contained `--output-unopt-bc` archive from `jl_dump_native`. Its order is
`text_unopt#0.bc` through `text_unopt#N.bc`, then `metadata_unopt.bc` and `sysimg_unopt.bc`.
The producer assigns fvar and gvar ordinals, preannotates multiversioning and partitions the
text before writing the archive. Every WebAssembly member carries the target triple, Julia
IR DataLayout, runtime-layout record and matching CPU/features, and a `julia.image.checksum`
flag equal to the checksum of the heap written with it. WASI requires the heap written
separately, as raw bytes: use `--output-unopt-bc` together with `--output-ji` and
`--compress-sysimage=no`, and pass the `.ji` file to `--heap`. `sysimg` then carries a 32-bit
`jl_system_image_checksum`, `jl_image_unpack` pointing to `jl_image_unpack_split`, and
declarations of `jl_system_image_data`, with the alignment the heap needs, and of a
target-word-sized `jl_system_image_size`. A statically linked WASI runtime links the heap into
the module as data, so its split unpacker takes the heap from those two symbols. The tool checks
that the heap's header is one the target runtime reads (image format version, byte order, pointer
size, operating system, architecture, Julia version, GC ABI, split flag, payload bounds and the
payload start at the alignment the runtime requires), recomputes its checksum, which must equal
every member's flag, and emits it as a last member, `heap.o`, that defines both symbols at the
alignment `sysimg` declares, which must be at least that required alignment.

The tool validates the full archive before generating outputs. It stages the results next to the
destination and publishes the directory with one rename after emission and verification succeed.
WASI object output includes `manifest.json`. Version 3 has a `header` with the normalized target
triple, pointer width in bits, a 16-digit hexadecimal runtime-layout fingerprint, codegen profile,
tool version, LLVM version, and lowercase `producer_input_sha256`. That digest covers the bytes
`julia-image-input-set-v1` followed by LF and, for each bitcode member in order, the member's
basename and contents, then the name `sysimg.ji` and the heap's contents. Each of those two fields is prefixed by its byte count as a little-endian
unsigned 64-bit integer. The `members` array holds the object basenames and lowercase SHA-256
digests in archive order, followed by `heap.o` with `kind` `raw` and the heap's size, SHA-256
and alignment. Each object carries a `julia.image.member` custom section containing
its zero-based index, total member count and the compact header JSON, joined by `:` and terminated
by LF. This puts the same producer digest in each object and the manifest.

The verifier checks the ordered filenames and hashes, the per-object header binding and the
priority-zero constructor's fingerprint. It also checks that `sysimg` defines the checksum and
the unpacker relocation to the split unpacker and not the heap, and that `heap.o` defines the
heap at exactly the manifest's alignment, which must be at least the runtime's, with the
manifest's size and SHA-256. On success it prints the verified basenames in linker order. The link
script also compares the manifest's architecture and fingerprint with the selected runtime.
It passes the verified members in order to `wasm-ld -r` and publishes the relocatable result
as an input to the final link with the runtime and imports.

Keep the image symbols and constructors reachable in the final link. Before restoring
Julia state, the loader must run WASI startup (or reactor initialization) so the constructors
compare the recorded layout against the linked runtime. Carry the producer input digest into
the trusted final-link record and associate it with the verified manifest and the digest of
the final wasm module. The heap object registers with the same startup check as the code
objects, so a heap from another producer run is rejected before restore. Startup then checks the
linked heap itself before restoring it: the fixed header validated by `jl_verify_header`, the split
flag, a payload that ends exactly at the linked size and starts, like the linked data, at the
alignment the serializer laid it out for, and the payload's CRC-32C recomputed over the linked
bytes against the checksum the code was compiled with.

## Building the WASI Compiler seed

Build `julia-image` on the host with `make julia-image` in a separate native Julia build.
Configure a WASI build directory with `make O=/absolute/path/to/wasm-build configure` and
put these settings in that directory's `Make.user`:

```make
XC_HOST := wasm32-wasip1
JULIACODEGEN := LLVM
WASI_TOOLCHAIN_BINDIR := /path/to/llvm/bin
WASI_SYSROOT := /path/to/wasi-sysroot
WASI_LLVM_PREFIX := /path/to/target-llvm
WASI_NODE := /path/to/node24
WASI_JULIA_IMAGE := /path/to/native-build/usr/bin/julia-image
```

Use a distinct build directory with `XC_HOST := wasm64-wasip1` for wasm64. The SDK
needs the target libc, C++ runtime, compiler-rt and WASI emulation archives.
Use a target LLVM prefix for the selected width. To stage LLVM from source,
use `LLVM_HOST_TABLEGEN` and `make -C /absolute/path/to/llvm-build/deps install-llvm`
in an LLVM-enabled WASI build configured without `WASI_LLVM_PREFIX`. Then use
that build's `usr` directory as the prefix above. Use GNU Make 4.3 or later.
Set `WASI_PYTHON` to Python 3.11 or later when building stage 5.

Run `make -C /absolute/path/to/wasm-build julia-wasm-seed` to build the dependencies and
`usr/bin/julia-build.wasm`, interpret `Base_compiler.jl` without pre-inference, and emit the
seed. For a release build, `cli/wasm-release/stage0` contains the guest's `stage.a` and
`stage.ji`, the verified `emitted/manifest.json` and its members, and the linked `julia.wasm`.
The linked module carries the Compiler definitions and can produce the next stage.
`make check-wasm-seed` boots the same seed in a compiler-free command, runs a full
GC, checks the restored caches and rejects invalid member sets.

`WASI_RUNNER` is the command prefix for running a module and its Julia arguments.
By default it uses `WASI_NODE` with
`run.mjs` from the pinned WASI host and 16 MiB engine and JSPI stacks. The seed recipe
passes one Julia thread and explicit preopens for a temporary Base and Compiler
source tree, the module directory and the candidate output directory. The guest
sees these at fixed paths and starts in the staged `base` directory.
The boot fixture uses the same runner with an identity preopen of `/`.
A custom runner must accept the same host options before the module name.
Make tracks the runner's first word and the in-tree host scripts; list any other file
the runner reads, such as a script passed to an interpreter, in
`WASI_RUNNER_DEPENDENCIES` so that editing it rebuilds the stage images.

`WASI_IMAGE_FEATURES` selects features for the guest and host emission. The guest's
`native` CPU maps to LLVM's `generic` WASI target.
`WASI_IMAGE_GUEST_FLAGS` adds Julia options, such as a heap-size hint.
`WASI_IMAGE_OPTLEVEL` sets the host emission optimization level.

## Building the WASI bootstrap stages

Five goals build stage images in turn, each with the linked producer of the previous stage:

| Goal | Directory | Program | Compiled code |
|---|---|---|---|
| `julia-wasm-lowered` | `stage1` | `collect.jl lowered` | boxed entries for eligible methods with lowered source |
| `julia-wasm-kernel` | `stage2` | `collect.jl kernel kernel-roots.jl` | also the inferred closure of the kernel roots |
| `julia-wasm-compiler` | `stage3` | `collect.jl compiler 500` by default | also the inferred closure of eligible specializations of non-macro methods outside `Main` |
| `julia-wasm-base` | `stage4` | `collect.jl base` running `base/sysimg.jl` | also Base and the frontend entry points in `frontend-roots-<arch>.txt` |
| `julia-wasm-image` | `stage5` | `stdlib.jl` with `stdlib-full.txt` or `stdlib-minimum.txt` | also the selected standard libraries, each resident |

The program and its library `collector.jl` are in `contrib/wasm-image`. Each stage loads the
previous stage's heap with `-J`, runs the program and installs a collector that the runtime
calls when it writes the image. A boxed entry is compiled from a method's lowered source for its
unspecialized method instance at the generic calling convention. Inferred entries come from
`Compiler.typeinf_ext_toplevel`, called with every specialization that the image holds of the
selected methods that are visible and eligible for compilation. Stages 2 and 3 keep the
inferred source of the code they compile. The collector restores the saved image callback and
Compiler world after collection.
`kernel-roots.jl` names its methods by module, function, file and line. When an edit moves a
method that shares its name and file with others, the stage fails and lists the candidates'
lines.

`WASI_IMAGE_COMPILER_BATCH` sets the number of roots in each `typeinf_ext_toplevel` call of the
compiler stage. Batches share the inference caches, so the batch size changes run time and peak
memory but not which code is compiled.

Each stage uses the seed's runner, preopens, guest options and emission. Its candidate is
published only after verification. A stage rebuilds when its input module or heap, program, runner,
sources, guest command, emitter or link configuration changes. Edits to the rules alone do
not rebuild it.
`check-wasm-lowered`, `check-wasm-kernel` and `check-wasm-compiler` boot each stage in a
compiler-free command and run a full garbage collection. All three checks verify a boxed
entry for `Compiler.widenconst(::Compiler.Const)`. The lowered check asserts that
`length(::Vector{Any})` has no inferred compiled entry. The kernel and compiler checks
assert that this signature has one. The compiler check runs inference on specializations
of the first 32 kernel roots in two passes with fresh cache owners. It asserts that the
count of interpreter entries for Compiler is unchanged. Each check also rejects invalid
member sets of the stage's manifest.
`check-wasm-image-fixture` builds a small image from the seed with the collector's functions
and checks inferred and boxed calls, a method defined after reload, an exception, a string held
only by compiled code, and an `Int128` field. It then runs failed guest, emission and verification
steps on a copy of that stage and checks that each leaves the published generation unchanged.
`check-wasm-stages-reproducible` builds stages 0 to 3 twice in a fresh directory and compares each
stage's heap, archive, manifest, member list and linked module byte for byte. When a comparison
fails it keeps both builds and prints their paths.
Run the bootstrap stages in the IR-only `JULIACODEGEN=LLVM` configuration.
The stage 1 through 5 build and check goals, `julia-wasm-image-manifest`,
`julia-wasm-image-fixture`, `check-wasm-image-fixture` and
`check-wasm-stages-reproducible` stop at Makefile evaluation when
`WASI_LLVM_PREFIX` is empty. The seed can use a source build of target LLVM
with `WASI_LLVM_PREFIX` unset.

The seed and stages 1 to 3 are bootstrap images with a partial Base. Stage 5 is the full
image. `julia-wasm-image` also links it into `stage5/command/julia.wasm` with
`JULIACODEGEN=none`, and `check-wasm-image` boots that command.

## The full image in a compiler-free build

In a `JULIACODEGEN=none` wasm64 build directory, `make` builds the full image and links the
command. The build directory holds a managed `JULIACODEGEN=LLVM` producer build in
`wasm-bootstrap/<arch>/<mode>/producer`, configured with its own target settings, and a native
`julia-image` build in the sibling `host` directory unless `WASI_JULIA_IMAGE` names one. The
producer runs stages 0 to 5 and stops at stage 5's verified manifest, its members and the list
of Julia sources its link reads (`stage5/link.sources`), with root-relative paths and SHA-256
hashes. See the [WASI build guide](../doc/src/devdocs/build/wasi.md#building-both-commands-from-one-image)
for the source root settings. The build directory's own command link
then verifies the manifest against its own runtime layout, relocates the members and links them
with its runtime, using that source list for the foreign-call roots. `make install` copies that
command. The stage goals above, `julia-wasm-seed` and `julia-wasm-build` run in the producer
when requested from the compiler-free build. `WASI_IMAGE_MANIFEST` or `WASI_IMAGE_OBJECTS`
replaces the stages with an image built elsewhere. At wasm32 the default goal still requires
one of them. `make julia-wasm-image` builds the stages, and its manifest can be passed as
`WASI_IMAGE_MANIFEST`.

## Temporary directories and user lookup on WASI

`tempdir()` checks `TMPDIR`, `TMP`, `TEMP`, and `TEMPDIR` in that order. With no
override, it tries `/tmp` and then the guest's current working directory. Each
fallback must be writable and searchable. If neither is usable, `tempdir()` throws
an error (`UV_EACCES`).

WASI provides a single synthetic account named `wasi` with UID and GID 65534.
`Sys.username()` returns `"wasi"`. `homedir()` uses `HOME` and falls back to `/`
when it is unset. `expanduser("~")` uses that home directory. `homedir("wasi")`
returns the same directory, and `homedir(username)` returns `nothing` for all
other names.
