// This file is a part of Julia. License is MIT: https://julialang.org/license

import { boot } from '../../web-run.mjs';
import { witness } from '../guest-pkgimage-browser/witness.mjs';

self.onmessage = async ({ data: { config, mode, old, boxes } }) => {
  try {
    let output = '', requests = 0;
    const decoder = new TextDecoder();
    const check = witness(boxes);
    const saved = mode !== 'rollback';
    config.packageService.offlineLoopback = mode !== 'offline';
    config.args.push(mode, 'WorldPkg', saved ? 'code' : 'source');
    const { run } = await boot(config, (_, bytes) => { output += decoder.decode(bytes, { stream: true }); }, {
      fetchAsset(url, options) {
        if (url.pathname?.startsWith('/julia-pkgimages/')) {
          ++requests;
          if (mode === 'offline') throw Error('offline transfer');
          if (mode === 'rollback' && url.pathname.includes('/index/'))
            return new Response(JSON.stringify(old), {
              headers: { 'content-type': 'application/vnd.julia.pkgimage-index.v1+json' },
            });
        }
        return fetch(url, options);
      },
    });
    const status = await run.done;
    if (status || !output.includes('PASS ' + mode) || (mode === 'offline') !== (requests === 0))
      throw Error('guest exit ' + status + ' requests=' + requests + '\n' + output);
    const stats = check(saved ? [[], [], [5, 15, 26]] : []);
    postMessage({ output: output.trim(), requests, stats });
  } catch (error) {
    postMessage({ error: String(error) + '\n' + error.stack });
  }
};
