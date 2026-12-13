# Local WASI package images in Node

Use an already trusted local depot with the compiler-enabled monolithic
command. The Node host accepts one optional receipt pin per launch.
The package still has to pass Julia's ordinary cache selection, dependency,
preference and freshness checks. Its standalone cache remains usable without
the companion. The loader leaves cache ordering and cache creation to Julia.

For an offline queue restricted to reviewed fixture coordinates, see the
[package image builder](pkgimage-builder/README.md) in the source checkout.

## Building the pair

Run the target Julia with `--pkgimages=no --compiled-modules=yes` to create
the standalone cache. With the same executable, depot and load path, use
`pkgimage-emit.mjs` with trusted binary runtime and request records
(see [the format](pkgimage-format.md)). For example, with `exe` naming
the launcher, `cache` its selected absolute .ji path and `NODE` naming
Node 24, run from this directory with a process stack of at least 24 MiB.

```sh
"$NODE" --stack-size=20480 --wasm-stack-switching-stack-size=20480 \
    pkgimage-emit.mjs "$exe" "$cache" runtime.bin request.bin "$cache.wasm"
cp runtime.bin request.bin "$cache.wasm/"
sha256sum "$cache.wasm/receipt.json"
```

Record the receipt digest in the trusted launch configuration, independently
of the writable cache. Keep the .ji and its adjacent .ji.wasm directory
together when moving the depot. The directory holds runtime.bin, request.bin,
receipt.json, manifest.bin and chunk-0.bin through the last emitted chunk.

## Loading

Use the previously recorded digest and the current cache path. The
launcher's WASM_HOST_OPTIONS accepts whitespace-free arguments.

```sh
WASM_HOST_OPTIONS="--pkgimage=$pin:$cache" "$exe" --startup-file=no \
    --compiled-modules=existing --pkgimages=existing -e 'using PCLeaf; println(PCLeaf.sumsq(1000))'
```

Reading the digest from the consumer's cache would let anyone replacing
the code replace its trust anchor too. Pinning only authorizes the optional
code. The underlying depot, source and .ji have the usual local Julia trust
requirements. Never put unverified downloads into a depot.

Julia's parsed options govern access. The host opens no sidecar until
Julia requests code for a restored cache. This requires effective
`--pkgimages=existing` with compiled modules enabled. The host checks
the pin before parsing receipt.json. Only expectedRuntime,
expectedRequest and expectedManifest supply digests. The hash of the actual
boot module binds the monolithic code and data. The reader accepts one
provider, dependencies supplied by that runtime, the producer's leaf profile
and no recorded preferences. Unsupported code and verification failures are
cache misses. Use the host's `--trace` to diagnose admission errors. The
guest checks live flags, identity and world validity again before publication.

## Embedding

Call `const admit = localPackageImages(code)` from pkgimage-node.mjs
once at boot. It hashes the exact monolith, including its data segments.
Use the same immutable bytes for instantiation. Reuse `admit` for that
boot only. Each `admit(pin + ':' + cache)` verifies the files afresh and
returns a synchronous lookup to pass as `packageImage` to
`instantiate(code, options)`. The CLI computes the boot digest only when
configured with a receipt pin. This fixed cost remains even if Julia
subsequently disables package images.

The portable `packageImage(input)` in pkgimage-load.mjs
accepts the binary records, pinned digests, ji and chunks of `verifyPair`.
Its caller must authenticate the boot bytes against the pinned runtime,
validate the graph and provide immutable inputs. Pass the lookup to
`link(module, { ...options, packageImage, installCode: true })` before
attaching the instance. This only enables code lookup. It never mounts
or deserializes a cache. Disable code installation with `installCode: false`.

For a parent with one direct dependency supplied by a standalone cache,
pass `input.dependency` to the asynchronous API. It contains the child's
`requestRecord`, `manifestRecord`, `ji` and `chunks`. The parent pins the
child manifest, request graph and cache generation. The child itself must
use only system dependencies and the same profile. A child without saved
code can supply an empty chunks array. The lookup must observe the child's
actual digest in the same instance before releasing the parent's code.
The synchronous CLI path remains limited to system dependencies.

To produce this pair, call the exported `emit` on the child first. Supply
the same dependency object plus the child's `cache` path to the parent
emission. See `test/guest-pkgimage-worlds/check.sh PREFIX BUILD NEW_DIRECTORY`
for a package with a weak extension trigger, a changed callee, an old task
and a separate JIT run.

The guest enables lookup with the pkgimage_enable export before startup.
After successful backedge verification, synchronous io operation 47 takes
the 32-byte SHA-256 of the .ji buffer restored by Julia and token zero.
A zero-capacity query returns the receipt size or zero on miss. A second
call with exactly that capacity copies the receipt and returns the same
size. The CLI admits its local pair synchronously on the first query,
caching either a verified lookup or a miss for this launch. Subsequent
queries use memory only. Embedders can admit ahead of time. Neither path
suspends or calls back into Julia during lookup.

The projection contains version 1, pointer bits, code flags and SjLj as
four bytes, then symbol and chunk counts as little-endian u16, R, K and
identity ABI as three 32-byte digests, and provider UUID and build ID as
high then low little-endian u64 words. Each runtime symbol contributes its
NUL-terminated name and static signature (empty for unsupported symbols).
Each chunk contributes its little-endian u32 length, 32-byte SHA-256 and
bytes. Only the authenticated in-memory lookup uses this projection.
The on-disk format and the installer's io operation 41 are unchanged.

Run `test/guest-pkgimage-node/check.sh PREFIX BUILD NEW_DIRECTORY` for the
single-package example. It creates release inputs, moves the depot, measures
fresh consumers and checks fallback paths.

See [demand package images](pkgimage-fetch.md) for opt-in loopback lookup on first require.
