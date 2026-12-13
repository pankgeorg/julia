# Loopback WASI package image service

This service uses the [offline package image builder](../pkgimage-builder/README.md)
and binds to IPv4 loopback. Run one coordinator with private worker and object
stores. Keep the release and checkout fixed for the life of that coordinator.
Run the worker store under this service or under the builder CLI by itself.
The launcher takes exclusive advisory locks for both stores. Use Node 24,
bubblewrap and the existing outer resource scope for the worker subprocesses.

## Run locally

Set `NODE` to Node 24, `PREFIX` to the matching compiler-enabled install and
`RELEASE` to the builder's prepared release JSON. `WORKERS` is the builder
store, `OBJECTS` is a separate private writable directory and `KEY` is an
operator-owned file outside both stores. `REQUEST` is a file containing one job
from the builder's catalog, such as the object at `presets.original`. Use a
fresh key and private stores for tests. Apply the project's offline network
guard and run this shell under the outer resource scope.

```sh
umask 077
ulimit -S -s 24576
openssl genpkey -algorithm ED25519 -out "$KEY"
./run.sh publish "$PREFIX" "$RELEASE" "$WORKERS" "$OBJECTS" "$KEY" "$REQUEST"
./run.sh serve "$PREFIX" "$RELEASE" "$WORKERS" "$OBJECTS" "$KEY" 9086
```

`publish` verifies and reuses a complete S1 receipt or builds and replays the
requested graph. The signer requires the builder's clean replay evidence for
the exact bundle, child artifacts and recipe. Missing or mismatched evidence
fails publication. Prepare fresh receipts with the current builder in a new
worker store and copy only from trusted operator-owned stores. To replace a
graph generation with independently prepared bytes, stop the listener and
use `publish` with that independent builder store
and the existing object store and key. Restart `serve` afterward. The command
prints the selected signed index. Repeating publication with the same bundle
preserves the generation. The demand route advances an absent entry to
generation 1.

[same-origin.nginx.conf.example](same-origin.nginx.conf.example) is a local
server-block example. It forwards only the package image namespace and keeps
responses out of application fallback routes. The existing `/julia-pkg/`
registry, package and artifact locations continue to run independently.
Use Fetch with `credentials: 'omit'` and `redirect: 'error'`.

## HTTP contract

All routes start with `/julia-pkgimages/v1/`. The request target is literal and
the digest fields are 64 lowercase hex characters. JSON bodies are UTF-8.
Every handler response carries `X-Content-Type-Options: nosniff`. Error and
status bodies use `application/json` and `Cache-Control: no-store`.

| Request | Successful response | Other protocol responses |
|---|---|---|
| `GET index/<R>/<K>` | `200 application/vnd.julia.pkgimage-index.v1+json`, `no-store` | `404 miss`, `202 pending`, `503 retry` |
| `POST build` | `202 pending`, or the signed `200` index for an existing hit | `404 unsupported`, `429 queue-full` or `rate-limited`, `503 retry` |
| `GET sha256/<digest>` | `200 application/octet-stream` with exact `Content-Length` and `Cache-Control: public, max-age=31536000, immutable` | `404 miss`, or `503 unavailable` for a failed object check |

Status bodies carry a `status` string. Pending, retry and admission limits
also include `runtime`, `request` and an integer `Retry-After` header in
seconds. Unsupported inputs are terminal for the submitted coordinates.
Build and publication failures are transient. A request accepted for work
survives the client's disconnect. Pending jobs and temporary caches live in
memory until restart. A failed store read returns `503 unavailable`.

Send `Content-Type: application/json` and at most 4,096 bytes. The exact body
schema is the [builder's public input](../pkgimage-builder/README.md).
The service computes K from its trusted release and registry, including
the resolved graph and profile. PCLeaf and WorldPkg are the code-bearing
roots. WorldDep can be a dependency. Paths, URLs, preferences, private or
unknown trees and extra fields receive `404 unsupported`. Malformed JSON
receives `400`. Oversized bodies and unsupported media types receive `413`
and `415`. A valid path with the wrong method receives `405` and `Allow`.

The service admits up to four outstanding graph jobs and four distinct
starts per rolling ten seconds. Duplicate K requests join the pending job.
Worker failures get a 30-second delay. The negative cache has 64 entries
and remembers the digest of each rejected request body for 60 seconds.
The object store allows 128 MiB and 4,096 blobs, with a 16 MiB closure limit
and 4 MiB individual blob limit. It retains referenced and orphaned objects
until operator cleanup. Use a new private store for a fresh test and retain
the old store as long as readers need its digests.

## Signed index

The index response contains `version` (1), `runtime` (R), `request` (K),
`generation`, `expires`, `keyId`, `manifest` and `signature`. Generation
starts at 1 per (R, K), and increments when the bundle changes. Expiry is
an integer Unix time in seconds, exclusive, issued for 300 seconds. A read
refreshes expiry for the selected generation. Pin the Ed25519 public key
out of band. The key ID is the lowercase SHA-256 of its DER SPKI. The
signature is 64 bytes encoded as lowercase hex.

To verify, concatenate the UTF-8 prefix `julia-wasi-package-image-index-v1`
and one LF with the compact JSON serialization of this exact ordered array.

```js
[1, runtime, request, generation, expires, keyId, manifest.sha256, manifest.length]
```

Use safe positive JSON integers for generation, expiry and manifest length.
Check the requested R and K, pinned key and key ID, signature, expiry, and
generation against the client's trusted floor for (R, K). Authenticate
before passing the digest and exact length to the existing bundle reader
([pkgimage-web.mjs](../pkgimage-web.mjs)). The graph manifest is the builder's
version 1 or 2 bundle serialized as JSON and transferred as octet-stream.
Its bound image records carry the ordered required build IDs, data and
companion digests, exact lengths, and child manifest. Run the existing
bundle verification on every admission. For eligible extensions verify
the source-only trigger through ordinary package resolution. S3 owns
client pin selection and rollback policy.

The publisher checks the S1 result and reads only objects referenced by the
graph. Store files become visible at their digest by exclusive link.
It syncs all blobs, saves and syncs the latest signed generation under
`generations/`, then atomically replaces and syncs the active pointer under
`index/`. An in-flight reader may keep using the old bundle by digest.

On restart the service authenticates the saved generation and verifies the
complete active closure. It repairs a missing or older signed pointer from
the trusted generation. A missing or corrupt active blob prevents startup.
Retain the latest `generations/` and corresponding blobs and use the same key
when restoring a store. Restoring an older copy of the trusted generation
files also restores the older floor. Prewarm stores created before replay
evidence and generation records in a fresh object store.

The worker's sandbox mounts and environment come from S1. The coordinator
holds the signing key and uses it for index envelopes.

## Protocol fixture

Run `check.mjs PREFIX S1_RESUME SCRATCH [VECTORS]` under Node 24 in the same
resource scope and offline guard. Use new scratch, with `S1_RESUME` containing
the matching builder's staged `release.json`, `catalog.json` (from
`cli.mjs catalog`) and `check/` (from the builder's `check.mjs`). The test copies
the two prebuilt generations and builds a cold leaf in the S1 sandbox.
The optional vectors directory receives a good, expired and wrong-key
envelope and public verification metadata. Use `verifyAt` from
`verification.json` as the test clock.
