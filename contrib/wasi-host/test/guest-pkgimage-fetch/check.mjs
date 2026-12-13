// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { generateKeyPairSync } from 'node:crypto';
import { mkdirSync, readFileSync as read, writeFileSync } from 'node:fs';
import { createServer, request } from 'node:http';
import { dirname, join, resolve } from 'node:path';
import { setTimeout as sleep } from 'node:timers/promises';
import { builder } from '../../pkgimage-builder/builder.mjs';
import { inputs } from '../../pkgimage-builder/inputs.mjs';
import { releaseFor } from '../../pkgimage-builder/release.mjs';
import { dashed } from '../../pkgimage-builder/sources.mjs';
import { offline } from '../../pkgimage-builder/sandbox.mjs';
import { decodeChunk, decodeRecord } from '../../pkgimage-format.mjs';
import { indexType, signer } from '../../pkgimage-service/index.mjs';
import { packageImageService, route } from '../../pkgimage-service/service.mjs';
import { objectStore } from '../../pkgimage-service/store.mjs';
import { protocol, readyNode, vectors } from './protocol.mjs';

const [prefix, out, vectorDir] = process.argv.slice(2);
const here = import.meta.dirname;
const host = resolve(here, '../..');
const exe = join(prefix, 'bin/julia');
const releaseFile = join(out, 'release.json');
const catalog = JSON.parse(read(join(out, 'catalog.json')));
const release = releaseFor(releaseFile);
const runtime = decodeRecord('runtime', release.runtimeRecord);
const { original, leaf, extension, changed } = catalog.presets;
assert.equal(catalog.recipe, release.recipe);
if (vectorDir) await vectors(vectorDir);
const signing = signer(generateKeyPairSync('ed25519').privateKey);
const publicKeySpki = signing.spki.toString('base64');
const store = objectStore(join(out, 'objects'), signing);
const queue = builder({ prefix, releaseFile, scratch: join(out, 'workers') });
const service = packageImageService({ queue, release, store, reportFailure: console.error });
const upstream = await service.listen(0);
let mode, old;
const events = [];
const proxy = createServer(async (req, res) => {
  const index = req.url.startsWith(route + 'index/');
  const event = { url: req.url, method: req.method };
  events.push(event);
  if (index && ['concurrent', 'changed', 'timeout', 'race', 'initializing'].includes(mode)) await sleep(600);
  if (res.destroyed) return;
  if (index && ['rollback', 'bad-signature'].includes(mode)) {
    res.writeHead(200, { 'content-type': indexType });
    res.end(JSON.stringify(mode === 'rollback' ? old : { ...old, signature: '00'.repeat(64) }));
    return;
  }
  const headers = req.method === 'POST' ? { 'content-type': req.headers['content-type'] } : {};
  const forward = request(upstream + req.url, { method: req.method, headers }, response => {
    event.status = response.statusCode;
    res.writeHead(event.status, response.headers);
    response.pipe(res);
  });
  forward.on('error', () => { res.writeHead(503); res.end(); });
  if (req.method === 'POST') {
    const chunks = [];
    for await (const chunk of req) chunks.push(chunk);
    event.body = JSON.parse(Buffer.concat(chunks));
    forward.end(Buffer.concat(chunks));
  } else forward.end();
});
await new Promise(resolve => proxy.listen(0, '127.0.0.1', resolve));
const origin = 'http://127.0.0.1:' + proxy.address().port;
const config = { catalog, publicKeySpki, origin, offlineLoopback: true, timeout: 10000 };
const env = { ...offline, JULIA_PKG_PRECOMPILE_AUTO: '0', JULIA_NUM_THREADS: '1' };

function write(path, data) {
  mkdirSync(dirname(path), { recursive: true });
  writeFileSync(path, data);
}

async function run(command, args, extra, cwd) {
  const child = spawn(command, args, { cwd, env: { ...env, ...extra }, timeout: 300000 });
  child.stdin.end();
  let output = '';
  child.stdout.on('data', chunk => { output += chunk; });
  child.stderr.on('data', chunk => process.stderr.write(chunk));
  const status = await new Promise((resolve, reject) => {
    child.on('error', reject);
    child.on('close', resolve);
  });
  process.stdout.write(output);
  assert.equal(status, 0);
  return output;
}

async function guest(test, input, expected, options = {}, state = test) {
  mode = test;
  events.length = 0;
  const dir = join(out, test);
  const depot = join(dir, 'depot');
  const project = join(dir, 'project');
  const resolved = queue.plan(input);
  const { root, sources, project: files } = inputs(resolved);
  for (const { path, bytes } of sources) write(join(depot, path), bytes);
  if (test === 'warmup') {
    const registry = join(depot, 'registries', 'Local');
    const id = dashed(root.uuid);
    write(join(registry, 'Registry.toml'),
      'name = "Local"\nuuid = "786f7a94-9f98-4266-8c36-175ff1853001"\n[packages]\n' +
      `"${id}" = { name = "PCLeaf", path = "P/PCLeaf" }\n`);
    write(join(registry, 'P/PCLeaf/Package.toml'),
      `name = "PCLeaf"\nuuid = "${id}"\nrepo = "http://127.0.0.1:9/PCLeaf.git"\n`);
    write(join(registry, 'P/PCLeaf/Versions.toml'), `["${root.version}"]\ngit-tree-sha1 = "${root.tree}"\n`);
    delete files['Manifest.toml'];
    files['Project.toml'] = '[deps]\n';
  }
  if (test === 'path') {
    const path = dirname(join(depot, sources.find(s => s.path.endsWith('/PCLeaf/Project.toml') ||
      s.path.endsWith('Project.toml')).path));
    files['Manifest.toml'] = files['Manifest.toml'].replace(/git-tree-sha1 = ".*"/, 'path = "' + path + '"');
  }
  if (test === 'private') files['LocalPreferences.toml'] = '[PCLeaf]\nlocal = true\n';
  if (test === 'changed') {
    const next = inputs(queue.plan(changed));
    files.replacement = next.project['Manifest.toml'];
    for (const { path, bytes } of next.sources) write(join(depot, path), bytes);
  }
  if (test === 'modified') write(join(depot, sources[0].path), Buffer.concat([sources[0].bytes, Buffer.from('\n')]));
  for (const [file, text] of Object.entries(files)) write(join(project, file), text);
  const file = join(dir, 'client.json');
  write(file, JSON.stringify({ ...config, directory: join(out, 'state', state), ...options }));
  const flags = ['--startup-file=no', '--compile=no',
    test === 'background' ? '--compiled-modules=yes' : '--compiled-modules=existing',
    test === 'disabled' ? '--pkgimages=no' : '--pkgimages=existing'];
  const output = await run(exe, [...flags, join(here, 'probe.jl'), test, root.name, expected], {
    NODE: process.execPath, HOME: dir, TMPDIR: dir, JULIA_DEPOT_PATH: depot, JULIA_LOAD_PATH: project + ':@stdlib',
    WASM_HOST_OPTIONS: '--pkgimage-service=' + file,
  }, dir);
  assert(output.includes('PASS ' + test));
  const lookups = events.filter(e => e.url.startsWith(route + 'index/'));
  const builds = events.filter(e => e.method === 'POST');
  for (const event of lookups) assert.equal(event.url, route + 'index/' + release.runtime + '/' + resolved.key);
  for (const event of builds) {
    assert.equal(event.url, route + 'build');
    assert.equal(queue.plan(event.body).key, resolved.key);
  }
  if (['path', 'private', 'modified', 'incompatible', 'offline', 'disabled', 'empty',
    'borrow-miss', 'borrow-interrupt'].includes(test))
    assert.equal(events.length, 0);
  else if (test === 'bad-signature') assert(events.length === 1 && lookups.length === 1);
  else if (test === 'wait') assert(lookups.length >= 2 && builds.length === 1 && builds[0].status === 202);
  else if (test === 'cold') assert(lookups.length === 1 && builds.length === 1 && builds[0].status === 202);
  else if (test === 'warmup') assert.equal(lookups.length, 2);
  else assert.equal(lookups.length, 1);
  console.log('events', test, resolved.key, 'GET index', lookups.length, 'POST', builds.length,
    'blobs', events.length - lookups.length - builds.length);
}

async function browser(current) {
  mode = 'web';
  const { sources, project } = inputs(queue.plan(original));
  const files = Object.entries(project).map(([name, text]) => ({ path: '/project/' + name, text }));
  for (const { path, bytes } of sources) files.push({ path: '/depot/' + path, text: bytes.toString() });
  for (const path of ['guest-pkgimage-fetch/probe.jl', 'guest-jit-repl/jitstats.jl'])
    files.push({ path: '/test/' + path, url: '/h/test/' + path });
  const image = decodeRecord('manifest', store.read(JSON.parse(store.read(current.manifest.sha256)).image.sha256));
  const boxes = image.chunks.map(ref => decodeChunk(store.read(ref.sha256)).imports.findIndex(b =>
    b.kind === 0 && runtime.symbols[b.symbol].name === 'ijl_box_int' + runtime.target.pointerBits));
  assert(boxes.every(i => i >= 0));
  const file = join(out, 'browser.json');
  write(file, JSON.stringify({ boxes, old, current, boot: runtime.code, config: { module: '/jit.wasm', packageService: config,
    bundles: [{ url: '/stdlib.tar', at: '/' }], files, dirs: ['/home', '/tmp'],
    args: ['julia', '--startup-file=no', '--compile=no', '--compiled-modules=existing',
      '--pkgimages=existing', '/test/guest-pkgimage-fetch/probe.jl'],
    env: { ...env, HOME: '/home', TMPDIR: '/tmp', JULIA_DEPOT_PATH: '/depot', JULIA_LOAD_PATH: '/project:@stdlib' },
  } }));
  await run(process.execPath, [join(here, '../web/serve.mjs'), '--browser=' + process.env.BROWSER,
    '--timeout=120', '--browser-flag=--host-resolver-rules=MAP * ~NOTFOUND, EXCLUDE localhost, EXCLUDE 127.0.0.1',
    '--profile=' + join(out, 'profile'), '--isolate', '--map=h=' + host, '--file=/config.json=' + file,
    '--file=/jit.wasm=' + exe + '.wasm', '--file=/stdlib.tar=' + join(out, 'stdlib.tar'),
    '--handler=' + join(here, 'proxy.mjs'), '/h/test/guest-pkgimage-fetch/check.html'],
  { HOME: out, TMPDIR: out, XDG_RUNTIME_DIR: out, IMAGE_ORIGIN: upstream }, out);
}

try {
  old = await service.prewarm(original);
  console.log('generation 1', old.runtime, old.request, old.manifest);
  await protocol(join(out, 'protocol'), config, runtime.code, old, signing);
  await guest('hit', original, 'code');
  await guest('cold', leaf, 'source', { build: true });
  await guest('wait', extension, 'code', { build: true, wait: true, timeout: 240000 });
  assert.equal(service.stats.submitted, 2);
  assert.equal(service.stats.failed, 0);
  await guest('concurrent', original, 'code');
  await guest('race', original, 'source');
  await guest('initializing', original, 'source');
  await guest('bad-signature', original, 'source');
  await guest('changed', original, 'source');
  await guest('timeout', original, 'source', { timeout: 150 });
  await guest('incompatible', original, 'source');
  await guest('warmup', leaf, 'code');
  await guest('background', leaf, 'code');
  await guest('borrow-hit', leaf, 'code');
  for (const test of ['borrow-miss', 'borrow-interrupt'])
    await guest(test, leaf, 'source', { offlineLoopback: false });
  for (const test of ['path', 'private', 'modified', 'disabled']) await guest(test, leaf, 'source');
  await guest('empty', leaf, 'source', { offlineLoopback: false });
  const fresh = builder({ prefix, releaseFile, scratch: join(out, 'independent') });
  const next = store.publish(release.runtime, old.request, await fresh.submit(original), { advance: true });
  assert.equal(next.generation, 2);
  console.log('generation 2', next.request, next.manifest);
  old = signing.issue(old);
  await readyNode(join(out, 'ready'), config, runtime.code, old, next);
  await guest('higher', original, 'code', {}, 'persist');
  await guest('rollback', original, 'source', {}, 'persist');
  assert(old.expires > Date.now() / 1000);
  await guest('offline', original, 'code', { offlineLoopback: false }, 'persist');
  await browser(next);
  console.log('PASS demand', service.stats, queue.stats);
} finally {
  await new Promise(resolve => proxy.close(resolve));
  await service.close();
}
