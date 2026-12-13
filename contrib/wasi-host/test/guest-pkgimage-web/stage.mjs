// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { createReadStream, mkdirSync, readFileSync, statSync, writeFileSync } from 'node:fs';
import { basename, join } from 'node:path';
import { decodeRecord } from '../../pkgimage-format.mjs';

const [wasm, cache, source, ji, tree] = process.argv.slice(2);
const content = bytes => createHash('sha256').update(bytes).digest('hex');
mkdirSync('blobs');
function blob(bytes) {
  const sha256 = content(bytes);
  writeFileSync(join('blobs', sha256), bytes);
  return { sha256, length: bytes.length };
}

const image = blob(readFileSync(cache + '.wasm/manifest.bin'));
const manifest = decodeRecord('manifest', readFileSync(join('blobs', image.sha256)));
const request = blob(readFileSync(cache + '.wasm/request.bin'));
assert.equal(decodeRecord('request', readFileSync(join('blobs', request.sha256))).graph[0].tree, tree);
const runtime = blob(readFileSync(cache + '.wasm/runtime.bin'));
assert.equal(runtime.sha256, manifest.runtime);
const data = blob(readFileSync(cache));
assert.equal(data.sha256, manifest.ji.sha256);
const chunks = manifest.chunks.map((ref, i) => {
  const chunk = blob(readFileSync(cache + '.wasm/chunk-' + i + '.bin'));
  assert.equal(ref.sha256, chunk.sha256);
  return chunk;
});
const sources = ['Project.toml', 'src/PCLeaf.jl'].map(file => ({
  path: 'packages/PCLeaf/' + basename(source) + '/' + file,
  ...blob(readFileSync(join(source, file))),
}));
const pin = blob(JSON.stringify({ version: 1, image, request, runtime, ji, sources }));
const boot = decodeRecord('runtime', readFileSync(join('blobs', runtime.sha256))).code;
writeFileSync('bundle.json', JSON.stringify({
  bundle: { base: '/blobs/', runtime: runtime.sha256, manifest: pin },
  boot, ji, chunk: chunks[0], source: sources[1],
}));
console.log(`bundle=${pin.sha256} runtime=${runtime.sha256} ji=${data.sha256} chunk=${chunks[0].sha256}`);

const code = { size: statSync(wasm).size, pieces: [] };
const carriers = {};
const pieceSize = 32 * 1024 * 1024;
for (let offset = 0; offset < code.size; offset += pieceSize) {
  const file = 'code-' + code.pieces.length + '.wasm';
  const size = Math.min(pieceSize, code.size - offset);
  const digest = createHash('sha256');
  for await (const bytes of createReadStream(wasm, { start: offset, end: offset + size - 1 })) digest.update(bytes);
  carriers[file] = { sha256: digest.digest('hex'), size };
  code.pieces.push({ file, offset: 0, length: size });
}
const file = 'carrier-refresh.wasm';
const bytes = Buffer.from('retired carrier');
carriers[file] = { sha256: content(bytes), size: bytes.length };
writeFileSync(file, bytes);
writeFileSync('packaging.json', JSON.stringify({ module: 'guest.wasm', code, carriers, chunks: {}, fs: { parts: [], files: [] } }));
