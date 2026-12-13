// This file is a part of Julia. License is MIT: https://julialang.org/license

import { Kernel, Memory } from '../../kernel.mjs';
import { indexType } from '../../pkgimage-index.mjs';
import { registry } from '../../pkgimage-registry.mjs';

export function requestBytes(input) {
  const fields = input.packages.toReversed().flatMap(({ uuid, tree }) => {
    const p = registry.find(p => p.uuid === uuid && p.tree === tree);
    const id = uuid.replace(/^(.{8})(.{4})(.{4})(.{4})(.*)$/, '$1-$2-$3-$4-$5');
    return [p.name, id, tree, p.version, p.source];
  });
  const data = new TextEncoder().encode(fields.join('\0') + '\0');
  return new Uint8Array([1, 1, 0, ...data]);
}

export async function readyRace(input, old, higher, client) {
  const request = requestBytes(input);
  let downloads = 0;
  async function ready(index) {
    const kernel = new Kernel();
    const memory = new WebAssembly.Memory({ initial: 1 });
    const mem = new Memory(false, () => memory);
    const errors = [];
    const lookup = client({
      report: error => errors.push(error.message),
      fetchAsset(url, options) {
        if (url.pathname.includes('/index/'))
          return new Response(JSON.stringify(index), { headers: { 'content-type': indexType } });
        if (index === old) return fetch(url, options);
        ++downloads;
        throw Error('interrupted higher generation');
      },
    });
    mem.bytes(0, request.length).set(request);
    const fd = lookup.io(kernel, mem, 0, request.length, 0, 0) - 2;
    if (fd < 0) throw Error('failed to submit');
    const pending = kernel.get(fd);
    while (!pending.poll()) await kernel.changed();
    return { errors, close: () => kernel.close(fd), async collect(abandon = false) {
      mem.bytes(0, 2).set([1, 2]);
      new DataView(memory.buffer).setUint32(2, fd, true);
      let result = lookup.io(kernel, mem, 0, 6, 8, 4096);
      if (result === 2) {
        while (!pending.poll()) await kernel.changed();
        if (abandon) return result;
        result = lookup.io(kernel, mem, 0, 6, 8, 4096);
      }
      return result;
    } };
  }
  const first = await ready(old);
  try {
    if (first.errors.length) throw Error(first.errors.join());
    if (globalThis.location) {
      const abandoned = await ready(old);
      try {
        if (await abandoned.collect(true) !== 2 || abandoned.errors.length)
          throw Error('failed to reserve browser floor');
      } finally { abandoned.close(); }
    }
    const second = await ready(higher);
    second.close();
    if (downloads !== 1 || second.errors[0] !== 'interrupted higher generation')
      throw Error('higher generation did not reach download: ' + second.errors);
    if (await first.collect() > 0) throw Error('collected below the persisted floor');
    if (first.errors[0] !== 'generation rollback') throw Error('unexpected rejection: ' + first.errors);
  } finally { first.close(); }
}
