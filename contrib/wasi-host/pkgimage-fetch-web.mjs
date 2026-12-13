// This file is a part of Julia. License is MIT: https://julialang.org/license

import { advance, demandImages } from './pkgimage-fetch.mjs';

function transaction(name, index) {
  return new Promise((resolve, reject) => {
    const open = indexedDB.open('julia-wasi-package-image-generations-v1', 1);
    open.onerror = () => reject(open.error);
    open.onupgradeneeded = () => open.result.createObjectStore('indices');
    open.onsuccess = () => {
      const db = open.result;
      try {
        const tx = db.transaction('indices', index ? 'readwrite' : 'readonly', { durability: 'strict' });
        const store = tx.objectStore('indices');
        const get = store.get(name);
        tx.oncomplete = () => resolve(get.result);
        tx.onabort = () => reject(tx.error);
        if (index) get.onsuccess = () => {
          try {
            store.put(advance(get.result, index), name);
          } catch (error) {
            tx.abort();
            reject(error);
          }
        };
      } catch (error) {
        reject(error);
      } finally {
        db.close();
      }
    };
  });
}

const floorLock = name => 'julia-wasi-package-image-floor:' + name;

const state = {
  read: transaction,
  save(name, index, signal) {
    return navigator.locks.request(floorLock(name), { signal }, () => transaction(name, index));
  },
  acquire(name, index, signal) {
    return new Promise((resolve, reject) => {
      navigator.locks.request(floorLock(name), { signal }, async () => {
        advance(await transaction(name), index);
        signal.throwIfAborted();
        // Keep writers excluded until the synchronous projection or descriptor close.
        await new Promise(release => resolve(release));
      }).catch(reject);
    });
  },
};

export function webDemand(config, fs, options) {
  return demandImages(config, { ...options, state,
    mount(caches, digest) {
      const path = '/wasi-package-' + digest;
      if (fs.walk(path, false, 'package depot').node) throw Error('package depot already occupied');
      for (const [file, bytes] of caches) fs.addFile(path + '/' + file, bytes);
      fs.protect(path);
      return path;
    },
  });
}
