// This file is a part of Julia. License is MIT: https://julialang.org/license

import { readPackageBundle } from '../../pkgimage-web.mjs';

const put = Cache.prototype.put;
let writes = 0;
Cache.prototype.put = function (...args) {
  if (++writes === 2) {
    postMessage('publication paused');
    return new Promise(() => {});
  }
  return put.apply(this, args);
};

self.onmessage = async ({ data: { bundle, boot } }) => {
  try {
    await readPackageBundle(bundle, { boot });
    postMessage('publication completed');
  } catch (error) {
    postMessage(String(error));
  }
};
