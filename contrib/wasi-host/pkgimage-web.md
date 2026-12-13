# Pinned package images on the web

A browser worker or page can boot with a pinned package bundle. It uses the WASI
package image installer and the same binary records as the Node loader.
Version 1 accepts one system-only leaf. Version 2 accepts one parent and
one direct dependency with only system requirements. Both formats target
the same compiler-enabled monolith used by the producer. The .ji stays a
standalone cache. Julia checks its freshness, preferences and compatibility
and makes the final cache and code selection.
Use `--pkgimages=existing` and leave compiled modules enabled to use the
saved code.

Set `config.packageBundle` on `boot()` or on the worker's `start` message.
The config is provided by the trusted embedder. Set `base` to a same-origin
blob directory with a trailing slash, `runtime` to the SHA-256 of the N5
runtime descriptor and `manifest` to the pinned bundle reference. A reference
is a record with `length` in decoded bytes and `sha256` in lowercase hex.
Keep the pin in the boot distribution or another authenticated source.
The pin authorizes executable code sharing the guest's memory and table.

```js
config.packageBundle = {
  base: '/package-images/v1/sha256/',
  runtime: runtimeDescriptorSHA256,
  manifest: { length: bundleManifestLength, sha256: bundleManifestSHA256 },
};
```

Serve each blob at `base + sha256` with HTTP 200 and
`application/octet-stream`. A bundle manifest is UTF-8 JSON with
`version: 1` and these members.

| Member | Value |
|---|---|
| `runtime` | Reference to N5 `runtime.bin`. Its digest is also in the boot config. |
| `request` | Reference to N5 `request.bin`. |
| `image` | Reference to N5 `manifest.bin`. This record binds the .ji and the ordered chunks by length and hash. |
| `ji` | Relative depot path of the original .ji, including its package and filename under `compiled/vMAJOR.MINOR/`. |
| `sources` | An array of blob references with an additional `path` field, one per regular file under `packages/PackageName/treeSlug/`. |

For version 2, add a `dependency` object with its own `request`, `image`,
`ji` and `sources` in the same format. Both entries share the top-level
`runtime` and the bundle and depot size limits. The parent manifest must
bind the child's manifest, build ID and cache bytes. Verification covers
the complete pair of entries before either becomes visible. Only the
parent gets code from this lookup, after Julia restores the child's exact
cache in the same instance.

The embedder hashes the bytes used to compile the runtime. The reader checks
the bundle pin before decoding JSON, checks lengths and digests before using
any blob and verifies the N5 pair before mounting its files. The session
depot is `/wasi-package-depot`. It is read-only and follows the existing depots.
The project's regular package resolution still locates sources, including
the bundled package tree when the active manifest calls for it. An explicit
empty `JULIA_DEPOT_PATH` disables the projection. A rejected bundle leaves
ordinary project and depot loading available. An existing file, directory,
mount or symlink at the depot path takes precedence over the projection.

`loadImage(url, { identify: true })` exposes the monolithic `bootIdentity`
or a `bootIdentityError` when optional identification fails.
The same `readPackageBundle(config, { boot, signal, fetchAsset })` reader can
consume a pin obtained from an authenticated service response. Its result has
`mount(fs)` and the synchronous N5 `lookup` to pass as `packageImage` to
`start()`. The caller supplies the identity of the boot actually in use and
owns the service trust policy and graph selection. Pass an AbortSignal to the
reader or to `boot()` to cancel startup. Workers accept `{type: 'cancel-start'}`
during boot.

Verified blobs and receipt records live in their own Cache Storage namespace
for the origin and runtime digest. The writer publishes the receipt after all
blobs are present. An interrupted or failed write can leave blobs without a
receipt. A missing receipt is a cache miss. Cache hits read, size-check and
hash every blob again. Per-runtime Web Locks serialize admission, eviction and
reset. Denied storage or a quota failure allows a verified in-memory bundle
to start the guest. The decoded bundle and depot each have a 128 MiB limit.
The cache keeps up to 16 receipts under a 256 MiB budget that counts shared
blob bytes against each bundle. Older receipts and unreferenced blobs are
removed when a new one is published. A running session uses its in-memory
projection through eviction and reset.

On the page, `browserStorage().packageCacheUsage(runtime)` reports
`{bytes, bundles}` for this cache, including orphaned blob bytes.
`clearPackageCache(runtime)` clears the selected package cache. System
carriers keep their existing cache. Home remains in its existing IndexedDB
mount and uses the existing export, flush and clear operations.

The loopback fixture in `test/guest-pkgimage-web/check.sh` takes the
compiler-enabled prefix, matching WASI build directory and a fresh output
directory. Set `NODE` to Node 24, `PLAYWRIGHT` to playwright-core's
`index.mjs`, and `BROWSER` to Chromium. The fixture emits a pair with the
N5 producer, consumes it in Node, and boots it in two fresh browser workers.
Its service worker keeps the test shell available during offline reload.

For the integrated gate, run `test/guest-pkgimage-browser/check.sh` with
the compiler-enabled prefix, matching build directory, lean prefix and a
fresh directory. Set `NODE` to Node 24 and `BROWSER` to Chromium. To replay
the same generation in Firefox, change to the output directory, set
`BROWSER` to Firefox and run `test/guest-pkgimage-browser/browser.sh` from
the source tree with the two prefixes. The loopback server uses a fresh
profile. The warm worker forbids package downloads and still loads the
runtime and standard library from the server.

See [demand package images](pkgimage-fetch.md) for opt-in loopback lookup on first require.
