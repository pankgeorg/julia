# Ahead of Time Compilation

This document describes the design and structure of the ahead-of-time (AOT) compilation system in Julia. This system is used when generating system images and package images. Much of the implementation described here is located in `aotcompile.cpp`, `staticdata.c`, and `processor.cpp`

## Introduction

Though Julia normally compiles code just-in-time (JIT), it is possible to compile code ahead of time and save the resulting code to a file. This can be useful for a number of reasons:
1. To reduce the time it takes to start a Julia process.
2. To reduce the time spent in the JIT compiler instead of executing code (time to first execution, TTFX).
3. To reduce the amount of memory used by the JIT compiler.

## High-Level Overview

The following descriptions are a snapshot of the current implementation details of the end-to-end pipeline that happens internally when the user compiles a new AOT module, such as occurs when they type `using Foo`. These details are likely to change over time as we implement better ways to handle them, so current implementations may not exactly match the dataflow and functions described below.

### Compiling Code Images

Firstly, the methods that need to be compiled to native code must be identified. This can only be done by actually executing the code to be compiled, as the set of methods that need to be compiled depends on the types of the arguments passed to the methods, and method invocations with certain combinations of types may not be known until runtime. During this process, the exact methods that the compiler sees are tracked for later compilation, producing a compilation trace.

!!! note

    Currently when compiling images, Julia runs the trace generation in a different process than the process performing the AOT compilation. This can have impacts when attempting to use a debugger during precompilation. The best way to debug precompilation with a debugger is to use the rr debugger, record the entire process tree, use `rr ps` to identify the relevant failing process, and then use `rr replay -p PID` to replay just the failing process.

The image is then written by the `jl_create_system_image` function. It first calls `jl_collect_and_infer_code`, which collects the methods to store in the image and infers them. When native code is requested, it then calls `jl_create_native` with the inferred code. `jl_create_native` runs codegen on it and produces one or more LLVM modules. `jl_create_system_image` then records some useful information about what codegen produced from the module(s).

The module(s) are then passed to `jl_dump_native`, along with the information recorded by `jl_create_system_image`. `jl_dump_native` contains the code necessary to serialize the module(s) to bitcode, object, or assembly files depending on the command-line options passed to Julia. The serialized code and information are then written to a file as an archive.

The final step is to run a system linker on the object files in the archive produced by `jl_dump_native`. Once this step is complete, a shared library containing the compiled code is produced.

### Loading Code Images

When loading a code image, the shared library produced by the linker is loaded into memory. The system image data is then loaded from the shared library. This data contains information about the types, methods, and code instances that were compiled into the shared library. This data is used to restore the state of the runtime to what it was when the code image was compiled.

If the code image was compiled with multiversioning, the loader will pick the appropriate version of each function to use based on the CPU features available on the current machine.

For system images, since no other code has been loaded, the state of the runtime is now the same as it was when the code image was compiled. For package images, the environment may have changed compared to when the code was compiled, so each method must be checked against the global method table to determine if it is still valid code.

## Compiling Methods

### Tracing Compiled Methods

Julia has a command-line flag to record all of the methods that are compiled by the JIT compiler, `--trace-compile=filename`. When a function is compiled and this flag has a filename, Julia will print out a precompile statement to that file with the method and argument types it was called with. This therefore generates a precompile script that can be used later in the AOT compilation process. The [PrecompileTools](https://julialang.github.io/PrecompileTools.jl/stable/) package has tooling that can make taking advantage of this functionality easier for package developers.

### `jl_create_system_image`

`jl_create_system_image` saves all of the Julia-specific metadata necessary to later restore the state of the runtime. This includes data such as code instances, method instances, method tables, and type information. This function also sets up the data structures necessary to serialize the native code to a file. The code to store is collected and inferred by `jl_collect_and_infer_code`, whether or not native code is emitted for it. When it is, `jl_create_native` creates one or more LLVM modules containing the native code for the inferred code passed to it.

### `jl_dump_native`

`jl_dump_native` is responsible for serializing the LLVM module containing the native code to a file. In addition to the module, the system image data produced by `jl_create_system_image` is compiled as a global variable. The output of this method is bitcode, object, and/or assembly archives containing the code and system image data.

`jl_dump_native` is typically one of the larger time sinks when emitting native code, with much of the time spent in optimizing LLVM IR and emitting machine code. Therefore, this function is capable of multithreading the optimization and machine code emission steps. This multithreading is parameterized on the size of the module, but can be explicitly overridden by setting the [`JULIA_IMAGE_THREADS`](@ref JULIA_IMAGE_THREADS) environment variable.

During parallel package precompilation, the orchestrating process instead shares a single CPU-thread budget across all worker subprocesses via a named-semaphore jobserver (whose name is passed to workers through the `JULIA_PRECOMPILE_JOBSERVER` environment variable, and whose size defaults to one more than the number of effective CPU threads but is overridable via [`JULIA_PRECOMPILE_THREADS`](@ref JULIA_PRECOMPILE_THREADS)). Each worker holds one baseline token while it is CPU-active, and during its imaging phase sizes its thread pool elastically against the shared budget: it starts with the baseline thread plus whatever extra tokens are immediately available, keeps polling for tokens freed by sibling workers while it still has uncompiled shards, and returns each token to the pool as soon as the thread holding it runs out of work. Because a worker's main thread sleeps while its imaging threads run, that baseline token doubles as the imaging phase's first codegen thread rather than being counted twice. A lone worker thus expands to all available cores, workers that start while the machine is busy grow into cores as they free up, and concurrent workers share the pool without oversubscribing the machine. An explicit `JULIA_IMAGE_THREADS` setting takes precedence over the jobserver, unless `JULIA_PRECOMPILE_THREADS` is also set, in which case the jobserver takes precedence instead and `JULIA_IMAGE_THREADS` is ignored.

`jl_dump_native` can also produce native code optimized for multiple architectures, when integrated with the Julia loader. This is triggered by setting the [`JULIA_CPU_TARGET`](@ref JULIA_CPU_TARGET) environment variable and mediated by the multiversioning pass in the optimization pipeline. To make this work with multithreading, an annotation step is added before the module is split into submodules that are emitted on their own threads, and this annotation step uses information available throughout the entire module to decide what functions are cloned for different architectures. Once the annotation has happened, individual threads can emit code for different architectures in parallel, knowing that a different submodule is guaranteed to produce the necessary functions that will be called by a cloned function.

Some other metadata about how the module was serialized is also stored in the archive, such as the number of threads used to serialize the module and the number of functions that were compiled.

### Static Linking

The final step in the AOT compilation process is to run a linker on the object files in the archive produced by `jl_dump_native`. This produces a shared library containing the compiled code. This shared library can then be loaded by Julia to restore the state of the runtime. When compiling a system image, the native linker used by a C compiler is used to produce the final shared library. For package images, the LLVM linker LLD is used to provide a more consistent linking interface.

## Loading Code Images

### Loading the Shared Library

The first step in loading a code image is to load the shared library produced by the linker. This is done by calling `jl_dlopen` on the path to the shared library. This function is responsible for loading the shared library and resolving all of the symbols in the library.

### Loading Native Code

The loader first needs to identify whether the native code that was compiled is valid for the architecture that the loader is running on. This is necessary to avoid executing instructions that older CPUs do not recognize. This is done by checking the CPU features available on the current machine against the CPU features that the code was compiled for. When multiversioning is enabled, the loader will pick the appropriate version of each function to use based on the CPU features available on the current machine. If none of the multiversioned feature sets match the current CPU, the loader will throw an error.

Part of the multiversioning pass creates a number of global arrays of all of the functions in the module. When this process is multithreaded, an array of arrays is created, which the loader reorganizes into one large array with all of the functions that were compiled for this architecture. A similar process occurs for the global variables in the module.

### Setting Up Julia State

The loader then uses the global variables and functions produced from loading native code to set up Julia runtime core data structures in the current process. This setup involves adding types and methods to the Julia runtime, and making the cached native code available for use by other Julia functions and the interpreter. For package images, each method must be validated, in that the global method table's state must match the state that the package image was compiled for. In particular, if a different set of methods exists at the load time compared to compile time of the package image, the method must be invalidated and recompiled on first use. This is necessary to ensure that execution semantics remain the same regardless of if a package was precompiled or if the code was directly executed. System images do not need to perform this validation, since the global method table is empty at load time. Thus, system images have faster load times than package images.

## Building the WASI Compiler seed

Build `julia-image` on the host with `make julia-image` in a separate native Julia build.
Configure a WASI build directory with `make O=/absolute/path/to/wasm-build configure` and
put these settings in that directory's `Make.user`:

```make
XC_HOST := wasm32-wasip1
JULIACODEGEN := LLVM
WASI_TOOLCHAIN_BINDIR := /path/to/llvm/bin
WASI_SYSROOT := /path/to/wasi-sysroot
LLVM_HOST_TABLEGEN := /path/to/host/llvm-tblgen
WASI_NODE := /path/to/node24
WASI_JULIA_IMAGE := /path/to/native-build/usr/bin/julia-image
```

Use a distinct build directory with `XC_HOST := wasm64-wasip1` for wasm64. The SDK
needs the target libc, C++ runtime, compiler-rt and WASI emulation archives. Use matching
LLVM tools, including native TableGen. The seed rules use GNU Make 4.3 or later.

Run `make -C /absolute/path/to/wasm-build julia-wasm-seed` to build the dependencies and
`usr/bin/julia-build.wasm`, interpret `Base_compiler.jl` without pre-inference, and emit the
seed. For a release build, `cli/wasm-release/stage0` contains the guest's `stage.a` and
`stage.ji`, the verified `emitted/manifest.json` and its members, and the linked `julia.wasm`.
The linked module carries the Compiler definitions and can produce the next stage.
`make check-wasm-seed` boots it and runs a small interpreted program.

`WASI_RUNNER` is the command prefix for running a module and its Julia arguments from
the source tree's `base` directory. By default it uses `WASI_NODE` with
`contrib/wasi-host/run.mjs`, 16 MiB engine and JSPI stacks, an identity preopen of `/`,
and `JULIA_NUM_THREADS=1`. Override the entire prefix to use other host flags or
mounts. Guest paths passed by Make are absolute and need corresponding preopens.
`WASI_IMAGE_FEATURES` selects features for the guest and host emission. The guest's
`native` CPU maps to LLVM's `generic` WASI target.
`WASI_IMAGE_GUEST_FLAGS` adds Julia options, such as a heap-size hint.
`WASI_IMAGE_OPTLEVEL` sets the host emission optimization level.

The seed is a bootstrap image with a partial Base. A full command installation
requires the final system image. The compiler-free WASI link and install rules
accept a manifest via `WASI_IMAGE_MANIFEST` in a separate `JULIACODEGEN=none` build.

## Emitting a code image on a host

`make julia-image` builds an opt-in tool in `usr/bin` with the host's LLVM-enabled Julia build.
It is excluded from `make install`. The tool uses the codegen library's AOT pipeline and backend
emission path. It initializes LLVM without starting Julia or creating a JIT. Native replay is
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
triples are wasm32 and wasm64 WASI preview 1. Use the same LLVM version, optimization level, debug level and resolved target profile as the
producer. WebAssembly emission uses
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
linked heap itself before restoring it: the header as `jl_read_verify_header` reads it, the split
flag, a payload that ends exactly at the linked size and starts, like the linked data, at the
alignment the serializer laid it out for, and the payload's CRC-32C recomputed over the linked
bytes against the checksum the code was compiled with.
