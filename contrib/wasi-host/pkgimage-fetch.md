# Demand package images on loopback

The opt-in client uses the [service](pkgimage-service/README.md) with a
compiler-enabled monolith. It supports the reviewed PCLeaf and WorldPkg
graphs, including WorldDep and the PCWeak trigger. Install package sources
and resolve the active project normally. Start with
`--pkgimages=existing --compiled-modules=existing`. Automatic precompilation
may be off. The default launcher makes no image service requests.

Provide the following values in trusted boot configuration. Keep the public
key and release catalog independent of the endpoint and any writable
package depot. The key authorizes executable code and serialized objects.
Use the same checkout for both ends. Changes to worker inputs change K.

```js
const packageService = {
  catalog,           // public JSON from pkgimage-builder/cli.mjs catalog
  publicKeySpki,     // base64 DER Ed25519 public key
  build: true,
  wait: true,
  timeout: 120000,   // total host budget in milliseconds
  minimumGeneration: 1,
};
```

* On the web set `config.packageService` for `boot()` or the worker start
  message. Serve the host modules and proxy the image routes on the same
  HTTP origin at 127.0.0.1. The ordinary package proxy remains independent.
* In Node 24 add `origin` (for example `http://127.0.0.1:9086`) and
  `directory` (an absolute, private, persistent host directory). Save the
  object as JSON. Use `WASM_HOST_OPTIONS=--pkgimage-service=/absolute/file`
  with the unrestricted launcher. An embedder can pass
  `nodeDemand(config, code)` from pkgimage-fetch-node.mjs as
  `packageImage` to `instantiate` with the same bytes and host paths.
  The host uses Node's built-in SQLite. Use a fresh lookup per instance.
* An explicit startup bundle or local receipt takes priority. Absent
  storage for the generation floor, unsupported configurations, failed
  verification and network errors leave ordinary loading available.
  Existing local depots keep precedence. Julia still checks the cache,
  restores dependencies, registers modules and runs their initializers.

The default request is one index GET with a 3000 ms budget. Set `build`
to permit one POST on a miss and `wait` to poll pending jobs according
to Retry-After within the same budget (1 to 300000 ms). A completed build
can serve a future session. A loaded module always keeps its identity.
The client treats `JULIA_PKG_OFFLINE`, Pkg's offline flag or `offline: true`
as cache-only. The fixture explicitly permits the separate loopback service
with `offlineLoopback: true` while keeping the package manager offline.
The client only accepts HTTP on 127.0.0.1, and `offline: true` always wins.

The installed Pkg needs no changes. For optional warmup after `Pkg.add`,
once the sources and manifest are available, call
`Base.warmup_pkgimage(Base.identify_package("PCLeaf"))` in the WASI guest.
This bounded call populates the cache without loading a module. First
require independently resolves and authenticates the active graph.

## Guest and host boundary

A guest request requires a direct dependency in the active project, a
manifest with installed registry trees, the default preference and code
profile, and no loaded or loading package in the requested graph. The guest
checks declared edges, computes Git-style SHA-256 source identities and
submits version 1 on io operation 48. The host checks its registry before
deriving K. Only the canonical public UUIDs, tree IDs, runtime and default
profile can enter the POST. Local paths, manifests, sources and preferences
stay local.

The first two bytes are version and command. Command 0 probes support.
Command 1 supplies an offline byte then NUL-terminated UTF-8 name, UUID,
tree, version and source digest per package in dependency order, root
last. The synchronous result is the descriptor plus two. It becomes readable
through the regular event queue. Command 2 takes the little-endian u32
descriptor and returns a UTF-8 session depot path, with byte count plus two.
A result of two means wait for readability once more and repeat command 2.
One is reserved by libuv. Nonpositive results are misses. Closing the last
descriptor cancels pending work. No guest memory view survives suspension.

Base releases the loading lock at each wait and resolves again before
collecting the projection. A direct load can borrow a cache from another
task, so revalidation runs uncached. The private read-only directory supplies only the verified
standalone caches during this task's candidate search. No global depot or
project changes are needed. The companion follows the restored bytes on
io(47). Neither io(47) nor the installer on io(41) performs network I/O.

## Recovery

The signed envelope establishes a monotonic floor per R and K before any
blob transfer. The browser uses a separate IndexedDB transaction and the
existing package Cache Storage. Node commits blobs and their receipt in a
single transaction. A higher floor survives failed or interrupted transfers.
Offline use requires a still-valid signed index and a complete receipt.
Every reuse checks the closure, boot, K, lengths and digests. A different
manifest at the same generation is rejected.

Collection rechecks the persisted floor under writer exclusion through
projection. Node uses an immediate SQLite transaction. On the web, writers
and collectors take the same Web Lock per R and K. The second descriptor
wait covers lock acquisition and the IndexedDB read within the remaining
request budget. Collection, timeout or descriptor close releases the lock.
No floor lock covers a download. Use matching host versions for all clients
sharing an origin.

Keep the state directory or browser origin data trusted and preserve the
latest floors on restore. Clearing browser package blobs leaves the floors.
Clearing all origin data or replacing the Node database loses this history.
Use a trusted minimum generation after such a reset. A new key requires new
trusted configuration. The Node cache caps stored asset bytes at 256 MiB.

## Check

Set NODE to Node 24 and BROWSER to Chromium. Run
`test/guest-pkgimage-fetch/check.sh PREFIX BUILD NEW_DIRECTORY [VECTORS]`
under the resource gate. Use the same compiler-enabled build for the
prefix and link inventory. The optional directory holds the service's
verification.json and three public index vectors. The fixture generates a
short-lived signer in memory and uses fresh private stores. It exercises
the installed Node launcher and separate browser workers on loopback.
