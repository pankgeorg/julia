// This file is a part of Julia. License is MIT: https://julialang.org/license

import { CODE_INSTALL_IO } from '../../code-install.mjs';

export function witness(boxes) {
  const traces = [];
  const stats = { traces, spawn: 0, installs: [], installMs: 0, lookups: 0 };
  const { instantiate, Instance } = WebAssembly;
  function observe(imports) {
    const host = Object.values(imports ?? {}).find(h => typeof h.io === 'function');
    if (!host) return;
    stats.observed = true;
    const io = host.io;
    host.io = (op, ...args) => {
      if ((op & 0x7fffffff) === 12) ++stats.spawn;
      if (op === 47) ++stats.lookups;
      if (op !== CODE_INSTALL_IO) return io(op, ...args);
      const start = performance.now();
      const status = io(op, ...args);
      stats.installMs += performance.now() - start;
      stats.installs.push(status);
      return status;
    };
  }
  WebAssembly.instantiate = (module, imports) => {
    observe(imports);
    return instantiate(module, imports);
  };
  WebAssembly.Instance = new Proxy(Instance, {
    construct(target, [module, imports]) {
      if (imports?.jit) {
        const index = boxes[traces.length];
        const box = imports.jit[index];
        const values = [];
        traces.push(values);
        imports.jit[index] = value => { values.push(Number(value)); return box(value); };
      } else {
        observe(imports);
      }
      return new target(module, imports);
    },
  });
  return expected => {
    WebAssembly.instantiate = instantiate;
    WebAssembly.Instance = Instance;
    if (!stats.observed || stats.spawn || JSON.stringify(expected) !== JSON.stringify(traces))
      throw new Error('unexpected guest activity ' + JSON.stringify(stats));
    return stats;
  };
}
