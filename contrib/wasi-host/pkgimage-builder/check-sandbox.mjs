// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { once } from 'node:events';
import { mkdirSync, readFileSync, readdirSync, rmSync, writeFileSync } from 'node:fs';
import { createServer } from 'node:net';
import { join, resolve } from 'node:path';
import { sandbox } from './sandbox.mjs';
import { worker } from './process.mjs';

function probe() {
  const assert = require('node:assert/strict');
  const fs = require('node:fs');
  const [outside, port] = process.argv.slice(1);
  assert.equal(process.permission.has('fs.read', outside), true);
  assert.equal(process.permission.has('fs.write', outside), true);
  assert.throws(() => fs.readFileSync(outside), { code: 'ENOENT' });
  assert.throws(() => fs.writeFileSync(outside, 'unexpected'), { code: 'ENOENT' });
  assert.throws(() => fs.openSync('/host/instance.mjs', 'r+'), { code: 'EROFS' });
  assert.throws(() => fs.readFileSync('/host/pkgimage-builder/builder.mjs'), { code: 'ENOENT' });
  fs.writeFileSync('/stage/result', 'ok');
  fs.writeFileSync('/tmp/private', 'ok', { flag: 'wx' });
  const socket = require('node:net').connect(Number(port), '127.0.0.1');
  socket.on('connect', () => assert.fail('host listener reached'));
  socket.on('error', error => {
    assert.equal(error.code, 'ECONNREFUSED');
    console.log('host TCP', error.code, 'outside read/write ENOENT, input EROFS');
  });
}

const [prefix, scratch] = process.argv.slice(2).map(p => resolve(p));
const stage = join(scratch, 'stage');
const outside = join(scratch, 'outside');
mkdirSync(scratch, { mode: 0o700 });
mkdirSync(stage);
writeFileSync(outside, 'original');
const server = createServer(socket => socket.destroy());
try {
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  const child = sandbox(stage, join(prefix, 'bin/julia.wasm'), [
    '--allow-fs-read=' + outside, '--allow-fs-write=' + outside,
    '--allow-fs-write=/host/instance.mjs', '--allow-fs-write=/stage', '--allow-fs-write=/tmp',
    '-e', '(' + probe.toString() + ')()', outside, String(server.address().port),
  ]);
  child.stdout.pipe(process.stdout);
  child.stderr.pipe(process.stderr);
  child.stdin.end();
  assert.equal((await once(child, 'close'))[0], 0);
  assert.equal(readFileSync(outside, 'utf8'), 'original');
  assert.equal(readFileSync(join(stage, 'result'), 'utf8'), 'ok');
  await assert.rejects(worker({ scratch, wasm: join(scratch, 'absent') }, {}), /bwrap:/);
  assert.deepEqual(readdirSync(scratch).sort(), ['outside', 'stage']);
  console.log('missing mount failed closed, scratch clean');
} finally {
  server.close();
  rmSync(scratch, { recursive: true });
}
