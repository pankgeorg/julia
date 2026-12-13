// This file is a part of Julia. License is MIT: https://julialang.org/license

import { join } from 'node:path';
import { cachePath, project, verifiedSources } from './sources.mjs';
import { names } from './graph.mjs';

export function directory({ name, version }) {
  if (version === '0.1.1' || name === 'MissingLib') return join(import.meta.dirname, 'fixtures', name);
  return join(import.meta.dirname, '../test',
    name.startsWith('PC') ? 'guest-jit-precompile' : 'guest-pkgimage-worlds', 'packages', name);
}

export function inputs({ graph, root, key, requestRecord }, runtimeRecord) {
  const dep = graph.find(p => p.name === 'WorldDep');
  return { root, runtimeRecord, requestRecord, path: cachePath(root, key),
    project: project(graph, names), sources: graph.flatMap(p => verifiedSources(p, directory(p))),
    delta: dep?.version === '0.1.1' ? 11 : 10, weak: graph.some(p => p.name === 'PCWeak') };
}
