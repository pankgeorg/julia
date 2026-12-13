# WASI package-image companion format, version 1

A package result pairs an ordinary standalone Julia `.ji` with zero or more
relocatable Wasm chunks. The pair is specific to one verified runtime and one
resolved package request. Julia still verifies, restores and activates the
`.ji`. The companion can supply code after verification of restored backedges
and before registration and initialization.

## Restore identity interface

A chunk names the exact `.ji` by SHA-256. An entry names its CodeInstance by
the **original one-based index** in restore's `internal_methods` vector, before
any filtering or deduplication. Use the same ordinal when capturing, resolving
after backedge verification, and reporting omissions. A CI may appear at most
once across the result's installed entries. If several ordinals resolve to the
same live CI, the publication transaction also rejects the alias.

The v1 code installer requires R's `identityAbi` to equal the SHA-256 of
the 16 ASCII bytes `julia-wasm-ci-v1`
(`25dce955cda10a1887a1403eefafa7eccde283337752fceb6466e9805a963daa`).
Check this after authenticating R, before interpreting witnesses, resolving
roots or reserving slots. Reject any other digest as `IDENTITY`. An
independently valid data cache can still restore. The 32-byte witness is
SHA-256 of this 127-byte concatenation, without terminators or padding.

| Bytes | Field |
| ---: | --- |
| 16 | ASCII `julia-wasm-ci-v1` |
| 32 | Raw `.ji` SHA-256 |
| 32 | Provider UUID high and low words, then build ID high and low words, all little-endian `u64` |
| 12 | Original CI ordinal, original method ordinal and verified edge count, little-endian `u32` |
| 3 | Pointer width in bits, return ABI, invoke API, each `u8` |
| 32 | SHA-256 of the CI's exact saved compressed IR bytes |

`jl_wasm_pkg_describe` and `jl_wasm_pkg_identify` supply this key. To call
`jl_wasm_pkg_lookup` or `jl_wasm_pkg_frame`, take digest and width from the
verified chunk, UUID and build ID from the primary provider in the verified
manifest, and ordinal, ABI, invoke API and witness from the entry. The
resolver checks image and method identity, native owner, cache membership,
selected method and validity in the live world, and unchanged IR and edges
after verification. Reject missing or ambiguous ordinals, unverifiable
identities and mismatched witnesses. Addresses, worlds and depot paths have
no field in the witness. The first resolver accepts one restored module, at
most 65,536 fixup ordinals and the register/SPECSIG subset with spec
`(word,word,word)->word` and invoke `(word,word,i32,word)->word`.
`jl_wasm_pkg_entry_abi` and `jl_wasm_pkg_helper` provide the live type checks.

A root refers to a pointer-width cell resolved after uniquing. Installer
storage and GC scanning keep its referent alive for the lifetime of the
instance. A root ordinal is a one-based index from 1 through 65,536.
The kind determines the vector and the object stored in the cell.

| Kind | Ordinal | Referent |
| --- | --- | --- |
| 1 CI_FRAME_CELL | Original CI ordinal among this chunk's entries | The verified CI for stack walking |
| 2 METHOD_LITERAL | Index in the defining method's roots | A unique mutable object in the same image, with one ordinary mutable Int field |
| 3 EDGE_MI | Index in the CI's verified edges | The MethodInstance of the target CodeInstance |
| 4 EDGE_FUNCTION | Index in the CI's verified edges | The singleton function from the target MethodInstance's dispatch tuple |

Kinds 2 through 4 require a single entry and its frame cell in the chunk.
The exact image and local method identity fix the original method roots.
An edge must name an ordinary Julia-owned CI in range in the live world,
with a singleton function, one Int argument and an Int result. The producer
requires the invoke target and function to match the same verified edge.
It uses the runtime invoke adapter even if the build instance already has
code for the callee. No direct package slot survives capture. Generated
methods use the same checks on their saved compressed IR.

Resolve the cells again before publication. If the restored CI is already
out of world or a root cannot be resolved during initial selection, omit
that chunk before reserving any slots. Stage the remaining chunks at the
actual suffix and commit them together. A change during installation
invalidates the transaction.

## Runtime, request and result records

The file envelope is 16 bytes. It starts with ASCII `JLPIMETA`, followed by
version `u16=1`, kind `u8`, flags `u8=0`, and total file length `u32`.
Kinds are 1 for the runtime descriptor, 2 for the build request and 3 for the
result manifest. Integers and lengths are unsigned little-endian unless
specified otherwise. The body is a single typed map. Every value starts with a
one-byte type.

| Type | Payload |
| --- | --- |
| 0, 1, 2 | null, false, true respectively, with no payload |
| 3 | `u32` |
| 4 | `u32` byte length and strict UTF-8 bytes |
| 5 | `u32` count and that many values in array order |
| 6 | `u32` count and that many key/value pairs. Each key is a type-4 value with an ASCII alphanumeric name starting with a letter. |

Maps sort keys in ascending ASCII order, with exactly one occurrence of every
schema field. Readers reject unknown or omitted fields. A nullable field
explicitly uses type 0. Strings contain Unicode scalars and are compared
literally without Unicode normalization. Sets sort by the key specified below
and reject duplicates. A writer must supply ordered arrays in protocol order
and pre-sort sets. An empty array contains its count. The record ends exactly
at the end of the body.

Use lowercase hex at fixed width for identifiers in record values and JSON
transcripts. SHA-256 takes 64 digits. UUIDs and build IDs take 32 digits in
most-significant-word-first order without hyphens. Julia and tree Git IDs take
40 digits. These identifiers never pass through floating-point or JavaScript
`Number`. A blob reference is `{length, sha256}`, with length in bytes and
SHA-256 of exactly those bytes.

`R = SHA256(runtime record bytes)`. `K = SHA256(request record bytes)`.
The manifest digest is `SHA256(manifest record bytes)`. The kind and version
in the hashed envelope provide domain separation. Binary blob hashes refer to
the bytes on disk, including the chunk envelope for chunks. K contains no
result digest, build ID, generated cache name, timestamp or local path. Several
distinct manifests can validly result from one K.

### Runtime descriptor

| Field | Value |
| --- | --- |
| `variant` | `lean` or `jit`. Each release uses its own R. |
| `code`, `imageData` | Blob references for the final boot Wasm and the concatenation of the original active data initializer bytes in initialization order. Hash final code bytes even for a monolith. |
| `split` | Null for monolith. For split boot, `{layout,chunks}` with the exact existing v2 split-layout digest and the ordered `{name,length,sha256}` inventory in split-file order. The layout digest binds page count, names, lengths, hashes and ordered extents. |
| `systemModules` | Exact boot-supplied module IDs, sorted by UUID followed by name in UTF-8 byte order. A module ID is `{uuid,name,buildId}`. Use the nil UUID for Julia's anonymous package UUID, preserving the name. |
| `julia`, `jiAbi` | Julia source pin and the exact serializer tuple `{version,os,arch,juliaVersion,gc,branch,commit}` from the incremental header. |
| `target`, `triple`, `cpu`, `features` | `{pointerBits,tableBits}`, target triple, CPU and ascending ASCII feature tokens. Both widths are 32 or both are 64. Use explicit feature tokens for SIMD, tail calls and other enabled Wasm backend features. |
| `eh`, `sjlj` | `none`, `legacy` or `exnref`, and a boolean. SjLj requires EH. |
| `layout`, `frameAbi`, `identityAbi` | Digest of the target layout record, digest of the stack and frame ABI record, and digest identifying the restore witness ABI. Producers and consumers use the same release definitions. |
| `symbols` | Stable, typed final-link symbol map, sorted by ASCII name. A function is `{kind:"function",name,params,results}`. A static data symbol is `{kind:"data",name,size,align}`. The runtime resolver binds map indices to the current session's verified static table slots or data addresses. |
| `libraries` | Sorted by ASCII name, with `{name,product,adapter}` per static JLL product. The last two fields are digests of the product bytes and matching ABI adapter inventory. |
| `installerVersion`, `formatVersion`, `symbolMapVersion` | All 1. |

Verify the trusted R and exact boot bytes and source of system data. For split
boot, run the split loader's layout/extent validation and compare its layout
digest and ordered chunk hashes to R. The codec's `verifyRuntime` takes the
combined logical data bytes, verifies the boot pair against R, checks the
opening split marker and checks each split chunk range in order. The split
loader still verifies that its manifest and mapped extents describe the actual
boot. A nonfatal comparison of the live layout, system modules and symbol map
is required before an optional attachment. The release step supplies the
canonically extracted layout, frame ABI and symbol map.

### Request

The fields are `runtime` (R), `package` (root UUID), `graph`, `profile`,
`workload`, `compiler`, `llvm` and `recipe`. The last four are digests of
the precompile workload, compiler revision record, LLVM revision record and
builder recipe record, respectively.

`graph` is the reachable resolved graph in ascending UUID order, with one
node `{uuid,name,kind,version,tree,source,deps,weakDeps,extensions}` per
package. The UUID is nonzero. `kind` is `package` or `stdlib`. `version` and
the registry Git tree ID `tree` are mandatory for packages. Each uses null
for a stdlib that has no separate version or registry tree. `source` is the
verified immutable source digest. `deps` and `weakDeps` are sorted UUID sets.
Resolve all hard dependencies. A weak dependency without a node is declared
but absent from the resolved graph. `extensions` is a UTF-8-name-sorted set
of `{name,triggers,eligible}`. Triggers are a nonempty sorted UUID set drawn
from the declared hard and weak edges. An eligible extension has all its
triggers in the resolved graph. Retain the resolver's eligibility decision
even if all triggers are present. Include selected transitive dependencies
and stdlibs. An unmodeled compiler input or unsupported preference profile
makes this request ineligible for a shared result.

A `profile` is `{ji,codeFlags,codegen,preferenceProfile,syntaxEdition}`.
`ji={cacheFlags,coverage,syntax}` are the three exact bytes in the `.ji`
incremental header. `syntaxEdition={major,minor}` records the selected
edition. In v1, major is 1 and the header syntax byte is minor minus 13
clamped to 0 through 255. `codeFlags` is the exact Julia flags byte for compiled
code, with the low bit (native object presence) clear in both flags bytes.
Higher flag bits encode Julia debug level, bounds policy, inline and
optimization. Bounds encoding 3 is unsupported. `codegen` is a sorted set
of ASCII policy tokens covering all additional emission settings, including
instrumentation and any compiler flag not represented by the flag byte.
`preferenceProfile` is an allowlisted ASCII identifier for the supported
preference configuration. The producer chooses a profile that describes both
the exact serialized input and generated code. The consumer supplies its
live profile for exact comparison. Julia's looser plain-cache flags match
does not apply to saved code.

### Result manifest and pairing

| Field | Value |
| --- | --- |
| `runtime`, `request` | Exact R and K. |
| `target`, `profile` | Exact request profile and runtime widths as above. |
| `providers` | `{uuid,name,buildId}` entries in `.ji` worklist order. Index 0 is the requested package. Reconstruct the high build-ID word by zero-extending the `.ji` header checksum. The worklist stores the low word. |
| `required` | Ordered `{id,cache}` entries in the sequence read by Julia's required module check. Each `id` is a full module ID with the two recorded build-ID words. A null `cache` refers exclusively to the matching boot-supplied module in R. Otherwise `cache={manifest,ji}` names the exact upstream manifest digest and its `.ji` blob reference. |
| `preferences`, `ji` | SHA-256 of the raw preferences blob inside the cache header and the full `.ji` blob reference. The payload is an ordinary standalone incremental cache. |
| `chunks` | Ordered blob references. Chunk ordinal equals array index. An empty list means no native code was emitted. |
| `omissions` | `{ordinal,reason}` records sorted by original ordinal. An omission and an emitted entry cannot share an ordinal. Reasons are `NO_IR`, `OWNER`, `IDENTITY`, `ABI`, `ROOT`, `EDGE`, `UNSUPPORTED`, `PROFILE`, `LIMIT`, and `REINFERRED`. |

For module lists use the exact name and UUID. Never alphabetize provider or
required entries or derive required order from the resolved source graph.
Record every module in Julia's required list, including transitive modules.
Each cache-backed required ID must have an exact UUID and name match in K's
graph. Its authenticated child manifest must bind the same R, the selected
manifest digest and `.ji` reference, and the exact required ID as its primary
provider. Hash the child request bytes and match that digest to the child
manifest. Its root UUID must be the required UUID, and its R and profile
must agree with its own manifest.

The child request's graph must equal the UUID-sorted subgraph reachable from
that UUID in the parent request. Follow hard edges and weak edges with
selected nodes. Compare every node, including UUID, name, kind, version,
tree, source digest, edges and extension eligibility. Extension declarations
describe eligibility and triggers of the declaring node. V1 cache-backed
requirements use primary package/stdlib identities only. An extension alias
or secondary provider alone cannot satisfy one. An extension supplied by the
boot image may satisfy a null-cache requirement through an exact R module
ID. Unmodeled requirements or mismatched sources, resolutions or generations
fail with `DEPENDENCY`.

Verify every child `.ji` and every cache-backed edge recursively before
admitting the selected closure, then compare already-loaded modules with the
same required identities before attachment. A different generation is
ineligible even if package versions match.

Compare exact trusted metadata, lengths and hashes before exposing files.
`readJiHeader` checks the bounded incremental prefix, the standalone marker
and absence of clone targets. It extracts provider and required IDs, the
preference bytes and profile flags. The existing Julia header validation,
checksums, staleness and loader checks remain authoritative, including for
preferences and dependency files. A corrupt or untrusted `.ji` is rejected
before deserialization. If only companion code is unsuitable, continue with
the valid data cache. Release/index signature and generation policy is
outside the record envelope. An authenticated release/index binds R, K and the
manifest digest. A pinned digest from a trusted local bundle is sufficient
for local admission. SHA-256 and structural parsing alone establish neither
authorship nor Wasm semantics.

## Binary chunk

The 128-byte header layout is below. Width fields are in bits. All offsets are
byte offsets.

| Offset | Type | Field |
| ---: | --- | --- |
| 0 | 8 bytes | ASCII `JLPICHNK` |
| 8 | `u16` | Version 1 |
| 10 | `u16` | Header length 128 |
| 12 | `u8` | Pointer width |
| 13 | `u8` | Table width |
| 14 | `u16` | Directory count 7 |
| 16 | `u32` | Exact file length |
| 20 | `u32` | Zero-based ordinal in manifest |
| 24 | `u32` | Table slots for all defined functions, including wrappers and helpers |
| 28 | `u32` | Flags, zero |
| 32 | 32 bytes | R |
| 64 | 32 bytes | K |
| 96 | 32 bytes | `.ji` SHA-256 |

Seven 16-byte directory records follow. Each is `u16 section, u16 flags=0,
u32 offset, u32 byte_length, u32 record_count`. Sections start immediately
after the directory in ascending ID order. They are contiguous, with no gaps,
alignment padding, overlap, unknown sections or duplicate sections. End the
last section at the file end. Read with bounds checks before allocation or
conversion. All offsets are zero-based. Missing binary indices are exactly
`0xffffffff`. Zero remains a valid index.

| Section | Contents |
| --- | --- |
| 1 WASM | Count 1, the Wasm template. |
| 2 IMPORTS | Count times 12 bytes. Each is `u32 kind, u32 symbol, u32 type`. |
| 3 DATA | `u32 align, u32 length, length bytes` for one private allocation. The payload includes zero-fill, if any. Alignment is a power of two up to 65,536. Empty data is explicitly count 0, alignment 1 and length 0. Otherwise count is 1. |
| 4 FIXUPS | Count times 24 bytes, as specified below. |
| 5 ROOTS | Count times 8 bytes. Each is `u32 kind, u32 ordinal`. Sort strictly by kind, then ordinal. Each root is used by at least one fixup. Empty list is allowed. |
| 6 ENTRIES | Count times 48 bytes. Each is `u32 ordinal, u8 returnAbi, u8 invokeApi, u16 flags=0, u32 spec, u32 invoke, 32 bytes witness`. Strictly increasing CI ordinals, at least one entry. |
| 7 STEPS | Count 1, `u32 step, u32 stepOut` in bytes. Zero means no contribution. Copy both maxima from frame sizing. `step` bounds growth between checks ending in this object. `stepOut` bounds growth on outgoing dispatch paths from unrecorded frames, including the runtime dispatch allowance. Register maxima and refresh the live task stack bound before publication. |

The template is a Wasm binary v1 with type, import, function, optional global,
element and code sections in that order. No other sections are allowed. The
type section contains ordinary function types with scalar numeric, v128,
funcref or externref values. Defined globals have scalar const initializers.
There is exactly one active element segment with segment flags 0, an
`i32.const` or `i64.const` matching the table width, a full-width padded
signed LEB zero and an end opcode. Its contiguous element vector contains all
defined function indices in order. Function indices inside the template
include the function imports. Chunk-local slot indices and entry indices
exclude the imports. The element immediate carries the one required
`ELEMENT_BASE` fixup. With no start function or data section, instantiation
can only initialize the already-reserved table suffix.

The IMPORTS vector matches the Wasm import declarations in exact order. The
module name is `jit` and each field name is the unsigned decimal vector
index without leading zeroes. Type indices are zero-based into the template's
type section.

| Kind | Symbol and type | Wasm declaration / resolution |
| ---: | --- | --- |
| 0 | R function symbol index and type index | Static verified table slot. Compare the template type to the exact parameter and result vectors in R. |
| 1 | absent, absent | One mandatory live funcref table, correct width with minimum 0 and no maximum declaration. |
| 2 | absent, absent | One mandatory live memory, correct width with minimum 0 and no maximum declaration, shared flag clear. |
| 3 | absent, absent | Optional mutable live stack global of pointer word type. |
| 4 | absent, type index | Optional live `__c_longjmp` tag, attribute 0, exact type `(word) -> ()`. Requires the matching EH/SjLj runtime. |

Non-function kinds occur at most once each. Type tags are the Wasm bytes
`i32=0x7f`, `i64=0x7e`, `f32=0x7d`, `f64=0x7c`, `v128=0x7b`,
`funcref=0x70`, and `externref=0x6f`. A word is i32 or i64 according to
pointer width. The engine validates full Wasm and its live imports after
patching. The codec checks shape and declared types and recognizes relocation
ranges in bodies and constant global initializers. The producer must prove
the provenance of every address-bearing operand and mark the correct operand
positions before resolving any live values. Administrative section fields,
code sizes and local declarations cannot be relocated. The codec does not
verify instruction semantics or relocation provenance. Unsupported initializer
expressions, fixup kinds or reference roots are omissions.

Entry `returnAbi` values are boxed (1), register (2), SRet (3), union (4), and
ghost (5). For invoke API 1 (Julia `ARGS`), require boxed
`(word,word,i32)->word` at `spec`. For 3 (`SPARAM`), require boxed
`(word,word,i32,word)->word` at `spec`. These APIs have absent `invoke` and
use the corresponding runtime adapter. For 5 (`SPECSIG`), require a separate
`invoke` slot with `(word,word,i32,word)->word`. Julia's resolver verifies
the specialized slot's appropriate ABI against the live CI. An installer may
reject ABI cases outside its supported subset. Spec and invoke indices must
name distinct defined functions in the same chunk, with no slot shared by
entries.

### Fixups

Each record is `u16 area, u8 encoding, u8 width, u32 offset, u32 target,
u32 index, i64 addend`. The width is the number of bits in the live target
domain, pointer width for addresses and table width for slots. Order by
increasing area and offset. Area is WASM (1) or DATA (3). Offsets are relative
to the start of the Wasm module or the start of private initializer bytes
after the DATA section's 8-byte prefix, respectively.

| Encoding | Bytes | Rule |
| ---: | --- | --- |
| 1 FIXED | 4 or 8 | Data only, little-endian unsigned word. |
| 2 SLEB | 5 or 10 | Wasm only, full-width padded signed LEB of the word's bit pattern. |
| 3 ULEB | 5 or 10 | Wasm only, full-width padded unsigned LEB. Use this for the unsigned offset operand of a memory instruction's memarg, with width from its memory (32 or 64). Place the fixup at the first byte of that offset, after alignment and any memory index. Map `R_WASM_MEMORY_ADDR_LEB` and `R_WASM_MEMORY_ADDR_LEB64` to this encoding. Signed `i32.const` and `i64.const` address operands use SLEB. |
| 4 PCREL | 4 or 8 | Data addresses in private data only. Subtract the live address of the fixup from the live target address after adding the addend. Require a signed result of target width and store its little-endian two's complement. |

| Target | Index meaning | Address or slot before addend |
| ---: | --- | --- |
| 1 ELEMENT_BASE | Exactly 0 | Current table suffix start. Exactly one, at the element base's SLEB offset. |
| 2 CHUNK_SLOT | Chunk-local slot index | Current table suffix start plus the specified slot offset. |
| 3 IMPORT_SLOT | IMPORTS vector index of a function | Verified static function slot. |
| 4 DATA_ADDRESS | Offset in initializer allocation | Private data allocation base plus index. |
| 5 ROOT_CELL | ROOTS vector index | Address of the live root cell. |
| 6 STATIC_DATA | R symbol index of static data | Address of the type-checked live static data symbol. |

The signed addend must fit the specified width before resolution. Slot and
root addends are zero. Data address index and effective displacement must
lie in the allocation, with one-past-end allowed. For static data the addend
is in the closed interval from zero to the declared size. All absolute
results must fit the unsigned target width. Reject underflow, overflow and
wrapping arithmetic, including a one-past address that exceeds target width.
Compute ranges without overflowing first. For Wasm i32 signed immediates
above 2 GiB and i64 immediates above the signed limit, convert the already
checked **unsigned** word to its signed bit pattern before encoding. Don't
truncate addresses with a host cast or a JavaScript bitwise operation.

Each fixup replaces the canonical placeholder for zero in that exact encoding
and width. Fixups cannot overlap, including two that begin at the same offset.
A template is patched on private copies, only after all syntax and bounds are
checked. The installer allocates owned aligned private data and rooted cells
and resolves the verified static symbols against the live runtime. Table
bases, root addresses, scratch memory, worlds and producer heap values never
appear as file payload values. Live placement must be disjoint where runtime
allocations require it. The guest uses the existing installer request and
bindings, serializing with online JIT. Install each chunk at the then-current
table suffix. Stage the selected group without changing CIs, recheck world,
ABI, roots and ownership at commit, and publish only as a group. Roll back
before publication by clearing and permanently retiring grown slots and
freeing staged storage. After publication the runtime retains code and roots
for as long as old worlds can execute it.

## Limits and failure reasons

Version 1 rejects unknown versions, types, bits or section IDs. Use caps
before allocation, including when a declared count is inconsistent with
available bytes. Byte limits are binary units.

| Item | Limit |
| --- | --- |
| Metadata record, string, nesting, container | 1 MiB, 1024 UTF-8 bytes, depth 16 (root depth 0), 8192 items |
| Named identifier, package/file name | ASCII letters, digits, dot, underscore, plus or hyphen up to 128 bytes for a token. Package/file names up to 256 UTF-8 bytes. Exclude dot and dot-dot names, path separators, colon, ASCII space and controls. |
| Boot blob reference | `u32` lengths. The loader can apply a lower operational cap. |
| `.ji` / header / files | 64 MiB / 16 MiB / 65,536 file dependency entries |
| Chunk / Wasm / private data | 4 MiB / 1 MiB / 1 MiB |
| Group | 256 chunks, 64 MiB total chunk bytes, 65,536 total slots. The runtime also enforces its cumulative 65,536-slot JIT and package budget. |
| Imports / fixups / roots / entries | 4096 / 65,536 / 4096 / 4096 per chunk. Original CI ordinals are 1 through 65,536. |
| Wasm types, globals and local declaration groups | 8192 each. 64 parameters and 8 results per function type. |
| Stack steps | 1 MiB per field, plus live runtime budget checks. |

Stable names can be carried across layers independent of a host error string.
The JS reference uses `PackageImageError.code`. These names are intentionally
distinct from the numeric status of `io(41)`.

| Code | Failure |
| --- | --- |
| `MAGIC`, `VERSION`, `TYPE`, `SCHEMA` | Bad envelope, unsupported version, unknown discriminator, or invalid field shape or UTF-8. |
| `FLAGS`, `WIDTH`, `RANGE`, `LIMIT` | Incorrect profile or nonzero reserved bits, incompatible widths, invalid scalar/index or configured resource limit. |
| `LENGTH`, `ORDER`, `DUPLICATE` | Truncation/trailing bytes or invalid section length, noncanonical order, duplicate object. |
| `RUNTIME`, `REQUEST`, `HASH`, `JI` | Mixed R, mixed K, integrity mismatch or wrong/unsupported Julia cache pairing. |
| `PROVIDER`, `DEPENDENCY`, `IDENTITY` | Provider order or ID mismatch, required module order or graph/generation mismatch, or unsupported witness ABI or failed live CI identity. |
| `WASM`, `SIGNATURE`, `UNRESOLVED` | Template shape, incompatible function/tag type or missing verified static slot/data symbol. |
| `FIXUP`, `OVERLAP`, `OVERFLOW`, `ROOT` | Invalid target or placeholder/range, overlapping fixups, target arithmetic overflow, or missing/unsupported root provenance. |
| `UNAVAILABLE`, `BUSY`, `TABLE_FULL`, `STACK` | Installer unavailable or active, or insufficient live slot or stack budget. |
| `COMPILE`, `INSTANTIATE`, `PROTOCOL`, `OUT_OF_MEMORY`, `WORLD` | Engine compile/instantiate error, malformed live install protocol, allocation failure or changed world/publication ownership. |

The first rejected condition supplies the diagnostic. An installer should
distinguish failures before Julia restores data from failures of optional code
attachment. A bad companion cannot publish any entry. An authenticated,
independently valid data cache can still restore normally.

## Reference implementation and vectors

`pkgimage-format.mjs` exposes `encodeRecord`, `decodeRecord`,
`recordDigest`, `verifyRuntime`, `readJiHeader`, `verifyDataPair`,
`verifyDependency` and `verifyPair`. `verifyDataPair` authenticates R, K
and the manifest, verifies the exact `.ji`, and returns
`{runtime,request,manifest}` before any optional code checks. `verifyPair`
also validates the live profile and optional chunks. Call
`verifyDependency(parent, index, childManifestBytes, childRequestBytes)`
with that verified parent receipt and the ordered required index. It checks
one link and returns the decoded child manifest. Run `verifyDataPair` on
each child's data and walk its required links before admitting the closure.
`encodeChunk`, `decodeChunk`, and `prepareChunk` are also
exported there. The latter takes `{first,dataBase,rootCells,symbolValues}`.
Live addresses and slots are JS BigInt at both widths. These arrays are
indexed by ROOTS and R symbol indices. An unused symbol can be null.
`prepareChunk` returns the patched `{module,data,bindings}` without side
effects. The reference uses immutable input byte views throughout an admission
operation and Web Crypto for SHA-256.

`test/pkgimage-format/vectors/wasm32` and `wasm64` each hold a `golden.hex`
file and a `vectors.json` receipt. Each hex line contains a filename, one
space and the exact bytes in lowercase hex. The group has two register
SPECSIG entries with invoke wrappers. The entries load their frame-cell value
through a ULEB memarg fixup. The separate `chunk-args.bin` vector
exercises a wire-level ARGS entry with an absent invoke index. The
`package-ji.bin` and `dependency-ji.bin` files carry synthetic header and
payload bytes solely for pairing tests. They cannot be deserialized as Julia
heaps. `boot.wasm` exports a tiny memory, table and typed identity function
for execution through `io(41)`. Golden placement Wasm and data files include
two live base ranges and a signed-boundary vector for each width. The
`first`, `dataBase`, `rootCells` and `symbolValues` fields of the JSON
receipt are fixed-width lowercase hex words or null.
The `dependency-request.bin` file supplies the child's authenticated request.
The receipt's `rejections` entries name the replacement records and chunks
for an unknown identity ABI, a missing graph member and an exact dependency
generation built for the wrong tree. Use the main receipt and files for
inputs that a rejection entry does not override.

Run the fixture with Node 24 from the Julia tree.

```sh
node contrib/wasi-host/test/pkgimage-format/check.mjs
node contrib/wasi-host/test/pkgimage-format/check.mjs --emit /path/to/vectors
```

The first invocation reproduces and compares all golden files byte for byte.
The second writes them for another reader, such as a guest installation test.
