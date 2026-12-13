// This file is a part of Julia. License is MIT: https://julialang.org/license

import { createHash } from 'node:crypto';
import { lstatSync, readFileSync, readdirSync } from 'node:fs';
import { join } from 'node:path';

function object(algorithm, type, bytes) {
  return createHash(algorithm).update(type + ' ' + bytes.length + '\0').update(bytes).digest();
}

export function snapshot(dir) {
  const files = [];
  let size = 0;
  function walk(path, prefix) {
    if (!lstatSync(path).isDirectory()) throw Error('expected package directory');
    const entries = readdirSync(path).map(name => {
      if (!/^[A-Za-z0-9_][A-Za-z0-9_.+-]*$/.test(name)) throw Error('unsupported path');
      const file = join(path, name);
      const stat = lstatSync(file);
      if (stat.isDirectory()) return { name: name + '/', mode: '40000', ids: walk(file, prefix + name + '/') };
      if (!stat.isFile() || (stat.mode & 0o111) || (size += stat.size) > 1 << 20)
        throw Error('unsupported source file');
      const bytes = readFileSync(file);
      files.push({ name: prefix + name, bytes });
      return { name, mode: '100644', ids: algorithms.map(a => object(a, 'blob', bytes)) };
    });
    entries.sort((a, b) => a.name < b.name ? -1 : 1);
    return algorithms.map((a, i) => object(a, 'tree', Buffer.concat(entries.flatMap(e =>
      [Buffer.from(e.mode + ' ' + e.name.replace(/\/$/, '') + '\0'), e.ids[i]]))));
  }
  const algorithms = ['sha1', 'sha256'];
  const [tree, source] = walk(dir, '').map(id => id.toString('hex'));
  files.sort((a, b) => a.name < b.name ? -1 : 1);
  return { tree, source, files };
}

export function crc32c(bytes) {
  let crc = -1;
  for (const byte of bytes) {
    crc ^= byte;
    for (let i = 0; i < 8; ++i) crc = (crc >>> 1) ^ ((crc & 1) ? 0x82f63b78 : 0);
  }
  return ~crc >>> 0;
}

function slug(uuid, tree = '') {
  const id = Buffer.from(uuid, 'hex').reverse();
  let n = crc32c(Buffer.concat([id, Buffer.from(tree, 'hex')]));
  let s = '';
  for (let i = 0; i < 5; i++) {
    s += 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789'[n % 62];
    n = Math.floor(n / 62);
  }
  return s;
}

export const cachePath = ({ name, uuid }, key) => 'compiled/v1.14/' + name + '/' + slug(uuid) + '_' + key + '.ji';
export const dashed = id => id.replace(/^(.{8})(.{4})(.{4})(.{4})(.*)$/, '$1-$2-$3-$4-$5');

export function project(graph, names) {
  let project = '[deps]\n', manifest = 'manifest_format = "2.0"\n';
  for (const node of graph) {
    const { name, uuid, tree, version, deps, weakDeps, extensions } = node;
    project += name + ' = "' + dashed(uuid) + '"\n';
    manifest += '\n[[deps.' + name + ']]\ngit-tree-sha1 = "' + tree + '"\nuuid = "' + dashed(uuid) +
      '"\nversion = "' + version + '"\n';
    if (deps.length) manifest += 'deps = ' + JSON.stringify(deps.map(id => names[id])) + '\n';
    if (weakDeps.length) {
      manifest += '[deps.' + name + '.weakdeps]\n';
      for (const id of weakDeps) manifest += names[id] + ' = "' + dashed(id) + '"\n';
    }
    if (extensions.length) {
      manifest += '[deps.' + name + '.extensions]\n';
      for (const ext of extensions)
        manifest += ext.name + ' = ' + JSON.stringify(ext.triggers.map(id => names[id])) + '\n';
    }
  }
  return { 'Project.toml': project, 'Manifest.toml': manifest };
}

export function verifiedSources(node, dir) {
  const { tree, source, files } = snapshot(dir);
  if (node.tree !== tree || node.source !== source) throw Error('unreviewed source tree');
  const base = 'packages/' + node.name + '/' + slug(node.uuid, tree) + '/';
  return files.map(({ name, bytes }) => ({ path: base + name, bytes }));
}
