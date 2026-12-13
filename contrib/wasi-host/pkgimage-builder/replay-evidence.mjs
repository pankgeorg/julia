// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';

export function replayBinding(recipe, bundle, image, child) {
  const contents = ({ expectedManifest, ji, chunks }) => ({ manifest: expectedManifest, ji, chunks });
  return { version: 1, recipe, bundle, image: contents(image), child: child ? contents(child) : null };
}

export function requireReplay(replay, binding) {
  const message = 'missing or mismatched clean replay evidence';
  assert(replay?.witness?.observed === true && replay.witness.spawn === 0, message);
  assert.deepEqual(replay.binding, binding, message);
}
