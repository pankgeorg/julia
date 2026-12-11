// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { mkdtempSync, readFileSync, readdirSync, renameSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { IMAGE_PREFIX_SIZE } from '../image-data.mjs';
import { nodeImageData } from '../image-data-node.mjs';
import { MemFS } from '../memfs.mjs';
import { instantiate } from '../run.mjs';
import { webSystem } from '../web.mjs';
import { boot, loadImage, start } from '../web-run.mjs';

const splitter = fileURLToPath(new URL('../../wasm-split-data.py', import.meta.url));
const runner = fileURLToPath(new URL('../run.mjs', import.meta.url));
const here = mkdtempSync(join(tmpdir(), 'split-image-'));
const header = [0, 97, 115, 109, 1, 0, 0, 0];
const section = (kind, bytes) => [kind, bytes.length, ...bytes];
const str = (text) => [text.length, ...Buffer.from(text)];
const types = section(1, [1, 0x60, 0, 0]);
const funcs = section(3, [1, 0]);
const exports = section(7, [2, ...str('memory'), 2, 0, ...str('_start'), 0, 0]);
const debug = section(0, str('.debug_info'));
const names = section(0, str('name'));
const split = (source, output, ...options) => spawnSync('python3', [splitter, source, output, ...options], { encoding: 'utf8' });
const run = (path, ...options) => spawnSync(process.execPath, [runner, ...options, '--', path], { encoding: 'utf8' });
const good = (result) => assert.equal(result.status, 0, result.stderr);
const bad = (result, message) => {
  assert.equal(result.status, 1, result.stderr);
  assert.match(result.stderr, message);
};

const requested = [];
let monolithManifest;
const fetchOriginal = globalThis.fetch;
globalThis.fetch = async (url, options) => {
  const name = decodeURIComponent(new URL(url).pathname).slice(1);
  requested.push(name);
  if (name === 'original.wasm.data.json' && monolithManifest) return monolithManifest(options.signal);
  if (!name || name.includes('/')) return new Response(null, { status: 404 });
  let bytes;
  try { bytes = readFileSync(join(here, name)); } catch { return new Response(null, { status: 404 }); }
  const wasm = name.endsWith('.wasm');
  let at = 0;
  const body = wasm ? new ReadableStream({
    pull(out) {
      if (at === bytes.length) out.close();
      else out.enqueue(bytes.subarray(at, ++at));
    },
  }) : bytes;
  return new Response(body, { headers: {
    'Content-Type': wasm ? 'application/wasm' : 'application/octet-stream',
  } });
};

try {
  const url = (name) => `http://127.0.0.1/${name}`;
  const webBoot = (name, config) => boot({ module: url(name), args: [name], ...config }, () => {});
  const webStart = (image) => start({ ...image, sys: webSystem({ fs: new MemFS() }), args: [], env: {} });
  for (const wide of [false, true]) {
    const constant = wide ? 0x42 : 0x41;
    const memory = section(5, [1, wide ? 4 : 0, 1]);
    const assertByte = (offset, value) =>
      [constant, offset, 0x2d, 0, 0, 0x41, value, 0x47, 0x04, 0x40, 0x00, 0x0b];
    const body = [0, ...assertByte(16, 1), ...assertByte(17, 9), ...assertByte(18, 8),
      ...assertByte(19, 0), ...assertByte(32, 7), 0x0b];
    const code = section(10, [1, body.length, ...body]);
    const active = (offset, bytes) => [0, constant, offset, 0x0b, bytes.length, ...bytes];
    const segments = [3, ...active(16, [1, 2, 3]), ...active(17, [9, 8]), 2, 0, constant, 32, 0x0b, 1, 7];
    const make = ({ mem = memory, before = [], data = segments } = {}) => Uint8Array.from(
      [...header, ...types, ...funcs, ...mem, ...exports, ...before, ...code, ...section(11, data), ...debug, ...names]);
    const source = join(here, 'original.wasm');
    const output = join(here, 'code.wasm');
    const manifestFile = output + '.data.json';
    writeFileSync(source, make());
    good(run(source));
    assert.equal(await (await webBoot('original.wasm')).run.done, 0);
    for (const response of [
      () => new Response('<html>fallback</html>', { headers: { 'Content-Type': 'text/html' } }),
      () => { throw new Error('manifest request rejected'); },
      () => new Response(null, { status: 403 }),
      (signal) => new Promise((resolve, reject) => signal.addEventListener('abort', () => reject(signal.reason))),
    ]) {
      monolithManifest = response;
      assert.equal(await (await webBoot('original.wasm')).run.done, 0);
    }
    monolithManifest = null;
    const options = ['--chunk-size', '2', '--separate-debug'];
    good(split(source, output, ...options));
    const text = readFileSync(manifestFile, 'utf8');
    const manifest = JSON.parse(text);
    assert.deepEqual(manifest.chunks.map(({ size }) => size), [2, 2, 2]);
    assert.deepEqual(readFileSync(output + '.debug.wasm'), Buffer.from([...header, ...debug, ...names]));
    const markedBytes = readFileSync(output);
    const module = new WebAssembly.Module(markedBytes);
    assert.equal(WebAssembly.Module.customSections(module, 'name').length, 0);
    good(split(source, output, ...options));
    assert.equal(readFileSync(manifestFile, 'utf8'), text);
    good(run(output));
    good(run(output, '--no-verify-image'));
    requested.length = 0;
    const web = await webBoot('code.wasm');
    assert.equal(await web.run.done, 0);
    assert.ok('placed 3 image data chunks' in web.times);
    for (const { name } of manifest.chunks) assert.ok(requested.includes(name));
    assert.equal(await (await webBoot('code.wasm', { verifyImage: false })).run.done, 0);

    await assert.rejects(webStart({ module, is64: wide }), /compiled split image must come from loadImage/);
    const reusable = await loadImage(url('code.wasm'));
    const first = await webStart(reusable);
    assert.equal(await first.done, 0);
    new Uint8Array(first.instance.exports.memory.buffer)[16] = 0;
    const second = await webStart(reusable);
    assert.equal(await second.done, 0);
    assert.equal(new Uint8Array(second.instance.exports.memory.buffer)[16], 1);

    const chunk = join(here, manifest.chunks.at(-1).name);
    const bytes = readFileSync(chunk);
    rmSync(chunk);
    bad(run(output), /ENOENT.*[.]bin/);
    await assert.rejects(webBoot('code.wasm'), /[.]bin: HTTP 404/);
    writeFileSync(chunk, bytes.subarray(1));
    bad(run(output), /expected 2 bytes, got 1/);
    await assert.rejects(webBoot('code.wasm'), /expected 2 bytes, got 1/);
    await assert.rejects(webBoot('code.wasm', { verifyImage: false }), /expected 2 bytes, got 1/);
    writeFileSync(chunk, Buffer.from([255, 255]));
    bad(run(output), /SHA-256 mismatch/);
    await assert.rejects(webBoot('code.wasm'), /[.]bin: SHA-256 mismatch/);
    writeFileSync(chunk, bytes);
    renameSync(manifestFile, manifestFile + '.saved');
    bad(run(output), /split image requires/);
    await assert.rejects(webBoot('code.wasm'), /split image requires/);
    renameSync(manifestFile + '.saved', manifestFile);
    const wrongIdentity = /manifest does not match the code module/;
    for (const changed of [
      { ...manifest, extents: manifest.extents.map((e, i) => i ? e : { ...e, offset: e.offset + 16 }) },
      { ...manifest, chunks: manifest.chunks.toReversed() },
    ]) {
      writeFileSync(manifestFile, JSON.stringify(changed));
      const imageData = nodeImageData(output, false);
      imageData.initialize = () => assert.fail('an invalid manifest reached data placement');
      assert.throws(() => instantiate(markedBytes, { imageData, args: [], env: {} }), wrongIdentity);
      requested.length = 0;
      await assert.rejects(webBoot('code.wasm', { verifyImage: false }), wrongIdentity);
      assert.ok(!requested.some((name) => name.endsWith('.bin')));
    }
    writeFileSync(manifestFile, JSON.stringify({ ...manifest, code: { ...manifest.code, sha256: '0'.repeat(64) } }));
    bad(run(output), /SHA-256 mismatch/);
    await assert.rejects(webBoot('code.wasm'), /code[.]wasm: SHA-256 mismatch/);
    good(run(output, '--no-verify-image'));
    assert.equal(await (await webBoot('code.wasm', { verifyImage: false })).run.done, 0);
    writeFileSync(manifestFile, text);
    for (const [invalid, error] of [
      [make().subarray(header.length), /split image contains a Wasm data section/],
      [Uint8Array.from([...types, ...funcs, ...memory, ...exports, ...section(8, [0]), ...code]),
        /split image contains a Wasm start section/],
    ]) {
      const prefix = markedBytes.subarray(0, IMAGE_PREFIX_SIZE + 32);
      writeFileSync(output, Buffer.concat([prefix, invalid]));
      bad(run(output), error);
      await assert.rejects(webBoot('code.wasm'), error);
      await assert.rejects(webBoot('code.wasm', { verifyImage: false }), error);
    }
    const prefixEnd = IMAGE_PREFIX_SIZE + 32;
    writeFileSync(output, Buffer.concat([
      markedBytes.subarray(0, header.length), markedBytes.subarray(prefixEnd),
      markedBytes.subarray(header.length, prefixEnd),
    ]));
    bad(run(output), /marker must be the first Wasm section/);
    await assert.rejects(webBoot('code.wasm'), /marker must be the first Wasm section/);
    good(split(source, output));
    assert.equal(JSON.parse(readFileSync(manifestFile)).chunks.length, 1);
    assert.equal(readdirSync(here).filter((name) => name.endsWith('.bin')).length, 1);
    good(run(output));
    assert.equal(await (await webBoot('code.wasm')).run.done, 0);

    for (const [changes, error] of [
      [{ data: [1, 1, 0] }, /passive data segments/],
      [{ data: [1, 0, 0x23, 0, 0x0b, 0] }, /data offset must be a constant/],
      [{ before: section(12, [3]) }, /data-count section/],
      [{ before: section(8, [0]) }, /start section/],
      [{ mem: section(5, [2, 0, 1, 0, 1]) }, /exactly one defined memory/],
    ]) {
      writeFileSync(source, make(changes));
      bad(split(source, join(here, 'rejected.wasm')), error);
      assert.ok(!readdirSync(here).includes('rejected.wasm'));
    }
  }
  console.log('split image checks passed for wasm32 and wasm64');
} finally {
  globalThis.fetch = fetchOriginal;
  rmSync(here, { recursive: true, force: true });
}
