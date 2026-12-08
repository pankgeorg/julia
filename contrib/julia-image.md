# Emitting a code image on a host

`make julia-image` builds an opt-in tool in `usr/bin` with the host's LLVM-enabled Julia build.
It is excluded from `make install`. The tool links the AOT pipeline and backend emission code into the executable. It initializes LLVM without starting Julia or creating a JIT. Native replay is
tested on AArch64 Linux with the default AOT compiler settings. WebAssembly emission requires
the WebAssembly backend in the host LLVM build.

```sh
contrib/wasm-runtime-layout.sh llvm-ar wasm-ld node wasm32 libjulia-internal.a > runtime-layout.txt
julia-image emit --runtime-layout runtime-layout.txt wasm32-wasip1 generic '+exception-handling,+tail-call' 2 1 input.a image object bitcode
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
IR DataLayout, runtime-layout record and matching CPU/features. WASI requires an embedded,
uncompressed heap in `sysimg`. It carries `jl_system_image_data`, a target-word-sized
`jl_system_image_size`, a 32-bit `jl_system_image_checksum`, and `jl_image_unpack` pointing to
`jl_image_unpack_uncomp`. For Julia's command line, use `--output-unopt-bc` with `--compress-sysimage=no` and omit
`--output-ji`. The
statically linked runtime passes a null handle to the unpacker, and the split unpackers depend
on a native library path derived from that handle.

The tool validates the full archive before generating outputs. It stages the results next to the
destination and publishes the directory with one rename after emission and verification succeed.
WASI object output includes `manifest.json`. Version 2 has a `header` with the normalized target
triple, pointer width in bits, a 16-digit hexadecimal runtime-layout fingerprint, codegen profile,
tool version, LLVM version, and lowercase `producer_input_sha256`. That digest covers the bytes
`julia-image-input-set-v1` followed by LF and, for each bitcode member in order, the member's
basename and contents. Each of those two fields is prefixed by its byte count as a little-endian
unsigned 64-bit integer. The `members` array holds the object basenames and lowercase SHA-256
digests in archive order. Each object carries a `julia.image.member` custom section containing
its zero-based index, total member count and the compact header JSON, joined by `:` and terminated
by LF. This puts the same producer digest in each object and the manifest.

The verifier checks the ordered filenames and hashes, the per-object header binding and the
priority-zero constructor's fingerprint. It also checks the sysimg data symbols, length and
unpacker relocation. On success it prints the verified basenames in linker order. The link
script also compares the manifest's architecture and fingerprint with the selected runtime.
It passes the verified members in order to `wasm-ld -r` and publishes the relocatable result
as an input to the final link with the runtime and imports.

Keep the image symbols and constructors reachable in the final link. Before restoring
Julia state, the loader must run WASI startup (or reactor initialization) so the constructors
compare the recorded layout against the linked runtime. Carry the producer input digest into
the trusted final-link record and associate it with the verified manifest and the digest of
the final wasm module. If a later loader supports a heap sidecar, bind its digest to that same
record and verify it before restoring state. Explicit-path split loading in a static runtime
would require a path supplied at startup, header and payload validation against the linked
image's checksum before restore, and a WASI file read and optional decompression path with
owned storage kept alive through restore.
