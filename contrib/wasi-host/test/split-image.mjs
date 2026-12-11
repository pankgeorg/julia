// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { once } from 'node:events';
import { mkdtempSync, readFileSync, readdirSync, renameSync, rmSync, writeFileSync } from 'node:fs';
import { createServer } from 'node:http';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { boot } from '../web-run.mjs';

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
const server = createServer((req, res) => {
  res.setHeader('Connection', 'close');
  const name = decodeURIComponent(new URL(req.url, 'http://127.0.0.1').pathname).slice(1);
  requested.push(name);
  if (!name || name.includes('/')) return res.writeHead(404).end();
  let bytes;
  try { bytes = readFileSync(join(here, name)); } catch { return res.writeHead(404).end(); }
  res.setHeader('Content-Type', name.endsWith('.wasm') ? 'application/wasm' : 'application/octet-stream');
  res.end(bytes);
});

try {
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  const origin = `http://127.0.0.1:${server.address().port}`;
  const webBoot = (name, verifyImage = false) => boot({ module: `${origin}/${name}`, args: [name], verifyImage }, () => {});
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
    const options = ['--chunk-size', '2', '--separate-debug'];
    good(split(source, output, ...options));
    const text = readFileSync(manifestFile, 'utf8');
    const manifest = JSON.parse(text);
    assert.deepEqual(manifest.chunks.map(({ size }) => size), [2, 2, 2]);
    assert.deepEqual(readFileSync(output + '.debug.wasm'), Buffer.from([...header, ...debug, ...names]));
    const module = new WebAssembly.Module(readFileSync(output));
    assert.equal(WebAssembly.Module.customSections(module, 'name').length, 0);
    good(split(source, output, ...options));
    assert.equal(readFileSync(manifestFile, 'utf8'), text);
    good(run(output));
    good(run(output, '--verify-image'));
    requested.length = 0;
    const web = await webBoot('code.wasm');
    assert.equal(await web.run.done, 0);
    assert.ok('placed 3 image data chunks' in web.times);
    for (const { name } of manifest.chunks) assert.ok(requested.includes(name));
    assert.equal(await (await webBoot('code.wasm', true)).run.done, 0);

    const chunk = join(here, manifest.chunks.at(-1).name);
    const bytes = readFileSync(chunk);
    rmSync(chunk);
    bad(run(output), /ENOENT.*[.]bin/);
    await assert.rejects(webBoot('code.wasm'), /[.]bin: HTTP 404/);
    writeFileSync(chunk, bytes.subarray(1));
    bad(run(output), /expected 2 bytes, got 1/);
    await assert.rejects(webBoot('code.wasm'), /expected 2 bytes, got 1/);
    writeFileSync(chunk, Buffer.from([255, 255]));
    bad(run(output, '--verify-image'), /SHA-256 mismatch/);
    await assert.rejects(webBoot('code.wasm', true), /SHA-256 mismatch/);
    renameSync(manifestFile, manifestFile + '.saved');
    bad(run(output), /split image requires/);
    await assert.rejects(webBoot('code.wasm'), /split image requires/);
    renameSync(manifestFile + '.saved', manifestFile);
    writeFileSync(manifestFile, JSON.stringify({ ...manifest, id: '0'.repeat(64) }));
    bad(run(output), /manifest does not match the code module/);
    await assert.rejects(webBoot('code.wasm'), /manifest does not match the code module/);
    good(split(source, output));
    assert.equal(JSON.parse(readFileSync(manifestFile)).chunks.length, 1);
    assert.equal(readdirSync(here).filter((name) => name.endsWith('.bin')).length, 1);
    good(run(output, '--verify-image'));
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
  await new Promise((resolve) => {
    server.close(resolve);
    server.closeAllConnections();
  });
  rmSync(here, { recursive: true, force: true });
}
