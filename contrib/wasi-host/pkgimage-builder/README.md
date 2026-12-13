# Offline WASI package image builder

Run from this directory in a matching source checkout on Linux with Node 24,
Python 3, /usr/bin/ldd, /usr/bin/bwrap with unprivileged user namespaces
and a trusted compiler-enabled monolithic WASI build. Use an operator-owned
private scratch directory outside the installation and the source tree.
Keep it separate from downloads, writable guest depots and signing keys.
Use one coordinator per store. The queue is in-process.

Set NODE to the Node 24 executable, PREFIX to the install prefix, BUILD to
the matching build tree and STORE to a fresh scratch directory. Prepare the
release once, before accepting jobs. The preparation step uses the matching
link inventory and a target guest probe. No native compiler runs for a job.

```sh
ulimit -S -s 24576
mkdir -m 700 "$STORE"
"$NODE" prepare.mjs "$PREFIX" "$BUILD" "$STORE"
release=$STORE/release.json
"$NODE" cli.mjs catalog "$PREFIX" "$release" "$STORE" > "$STORE/catalog.json"
"$NODE" cli.mjs prewarm "$PREFIX" "$release" "$STORE" original original changed
job=$("$NODE" -p 'JSON.stringify(JSON.parse(require("node:fs").readFileSync(process.argv[1])).presets.original)' "$STORE/catalog.json")
"$NODE" cli.mjs demand "$PREFIX" "$release" "$STORE" "$job"
"$NODE" check-sandbox.mjs "$PREFIX" "$STORE/probe"
"$NODE" check-recovery.mjs "$PREFIX" "$release" "$STORE/recovery"
"$NODE" check-recipe.mjs "$PREFIX" "$release" "$STORE/recipe"
"$NODE" check.mjs "$PREFIX" "$release" "$STORE/check"
```

The catalog lists the release inputs and accepted example coordinates.
The four presets are `leaf` (PCLeaf), `original` (WorldPkg with WorldDep
0.1.0), `changed` (WorldDep 0.1.1) and `extension` (original plus PCWeak).
The public input is exactly an object with `runtime`, `profile` ("default"),
`package` (root UUID) and `packages` (an array of objects with `uuid` and
`tree`). Use lowercase hex without separators. Include the resolved hard
dependencies and present weak dependencies. Missing, duplicate, unrelated
and unreviewed coordinates fail. No paths, preferences, manifests, workload
code or URLs are request fields.

For a service, construct `builder({ prefix, releaseFile, scratch })` once.
Use `queue.plan(input).key` before lookup and `await queue.submit(input)`
for a build or reuse. Validation may throw synchronously. Duplicate pending
keys share a promise, including when coordinates arrive in another order.
A single queue serializes at most 16 distinct outstanding jobs. The result
contains a local directory and receipt. Keep local paths and worker errors
private. Only the public catalog fields runtime, compiler, llvm and recipe
are needed by the portable `await canonical(catalog, input)` in graph.mjs.
Its key is SHA-256 of the existing binary request record. The registry
pins the Git tree, the same tree hashed recursively with SHA-256, the
entry point digest and the reviewed dependency and extension declarations.
Only regular non-executable files are supported.

The recipe covers the Node version, stdlib metadata and sorted relative
paths and SHA-256 digests of the coordinator, preparation and sandbox
inputs. Keep the checkout immutable for the life of a coordinator. Restart
it and refresh the public catalog when changing code. Add worker imports
to workerFiles in sandbox.mjs, which also includes them in the recipe.
Add coordinator-only dependencies to recipeFiles in release.mjs.

Preparation, production and replay run Node in separate bubblewrap
sandboxes. The launcher mounts only the Node executable and its shared
libraries, the boot file and the listed worker inputs read-only. Each
launch gets its own network and PID namespaces, a private staging
directory and a fresh 4 MiB /tmp. Node permissions additionally deny
filesystem writes and child processes. Isolation failure stops the job.
The sandbox check grants its probe extra Node file permissions to test
the underlying mounts and attempts to reach a host loopback listener.

A fresh worker generates a standalone incremental cache and captures
companion chunks in a new instance. A separate process restores the pair
under a different depot path, checks cache origins, initialization, results,
compiled boxing traces, GC and zero Julia backend requests. The guest sees
protected in-memory inputs, no host mounts, no Fetch, no host sockets,
no subprocesses and a fixed environment. The coordinator limits each
worker to 120 seconds and 4 MiB of returned bytes by default. Each
in-memory filesystem has the same cumulative growth budget. Use an outer
CPU and memory scope for the processes, including Wasm and engine memory.

Bubblewrap uses --die-with-parent. Worker and publication directories
use separate random names containing the request key and coordinator PID.
On startup, a coordinator removes abandoned stages whose PID no longer
exists. PID reuse may postpone cleanup. Only a fresh publication stage
can be renamed into place. Resubmit interrupted jobs after restart.

Each completed key directory contains `receipt.json` and `blobs/<sha256>`.
The private receipt is the local authority for reuse. Every hit rechecks
sources, records, closure and blobs. The coordinator records `receipt.replay`
only after clean sandboxed replay succeeds. Its versioned binding identifies
the recipe, exact bundle pin, and the root and child image manifest, data and
companion references. Hits with absent or mismatched evidence fail the job.
Generate fresh receipts with the current builder in a new private store.
Preserve the trust boundary when copying receipts from operator-owned stores.
New directories appear by rename only after replay. A successful child remains independently reusable if a parent
fails. A rebuilt leaf with another tree gets another key. To regenerate
the same keys independently, use another private store. Never replace one
member of a published graph.

Only forward successful code-bearing results to the separate publisher.
`receipt.image` carries R, K, the image manifest digest, build ID, byte
references and omissions. `receipt.bundle` pins the version 1 or 2 bundle
for the existing browser reader. WorldDep has data only and a null bundle
pin. The parent embeds its exact entry and records its receipt in
`receipt.dependency`. The current reader supports one cache-backed child.
PCWeak and WorldExt run from source when triggered. The consumer must
already have the selected PCWeak tree listed in `receipt.sourceTriggers`
through ordinary package installation. The parent bundle supplies its own
extension source. Signing, HTTP, generation selection and key management
are outside this builder. Both the serialized heap and companion carry
execution authority.
