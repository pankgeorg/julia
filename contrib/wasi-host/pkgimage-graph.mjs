// This file is a part of Julia. License is MIT: https://julialang.org/license

import { encodeRecord, sha256 } from './pkgimage-format.mjs';
import { leafProfile } from './pkgimage-load.mjs';
import { registry } from './pkgimage-registry.mjs';

export const names = Object.fromEntries(registry.map(p => [p.uuid, p.name]));

function fields(value, expected) {
  if (!value || typeof value !== 'object' || Array.isArray(value) ||
      Object.keys(value).sort().join(' ') !== expected || !expected.split(' ').every(k => Object.hasOwn(value, k)))
    throw Error('unsupported public inputs');
}

export function resolve(release, input) {
  fields(input, 'package packages profile runtime');
  if (input.runtime !== release.runtime) throw Error('unsupported runtime');
  if (input.profile !== 'default') throw Error('unsupported preference profile');
  if (!Array.isArray(input.packages) || input.packages.length > registry.length) throw Error('invalid coordinates');
  const selected = new Map();
  for (const coord of input.packages) {
    fields(coord, 'tree uuid');
    const entry = registry.find(p => p.uuid === coord.uuid && p.tree === coord.tree);
    if (!entry || selected.has(coord.uuid)) throw Error('unknown or duplicate registry tree');
    if (entry.library) throw Error('unavailable library ' + entry.library);
    selected.set(coord.uuid, entry);
  }
  const visiting = new Set(), ordered = new Map();
  function visit(uuid) {
    if (ordered.has(uuid)) return;
    if (visiting.has(uuid)) throw Error('dependency cycle');
    visiting.add(uuid);
    const entry = selected.get(uuid);
    if (!entry) throw Error('missing coordinate');
    const { name, version, tree, source, deps = [], weakDeps = [], extensions = [] } = entry;
    for (const id of deps) visit(id);
    for (const id of weakDeps) if (selected.has(id)) visit(id);
    ordered.set(uuid, { uuid, name, kind: 'package', version, tree, source, deps: [...deps].sort(),
      weakDeps: [...weakDeps].sort(), extensions: extensions.map(({ name, triggers }) =>
        ({ name, triggers: [...triggers].sort(), eligible: triggers.every(id => selected.has(id)) })) });
    visiting.delete(uuid);
  }
  visit(input.package);
  if (ordered.size !== selected.size) throw Error('unreachable coordinate');
  const root = ordered.get(input.package);
  if (root.name === 'PCWeak') throw Error('source-only trigger');
  const graph = [...ordered.values()].sort((a, b) => a.uuid < b.uuid ? -1 : 1);
  const { runtime, compiler, llvm, recipe } = release;
  const requestRecord = encodeRecord('request', { runtime, compiler, llvm, recipe,
    package: root.uuid, profile: leafProfile, workload: selected.get(root.uuid).workload, graph });
  return { root, graph, requestRecord };
}

export async function canonical(release, input) {
  const resolved = resolve(release, input);
  return { ...resolved, key: await sha256(resolved.requestRecord) };
}
