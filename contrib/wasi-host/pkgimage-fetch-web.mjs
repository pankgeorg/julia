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

export function webDemand(config, fs, options) {
  return demandImages(config, { ...options, state: { read: transaction, save: transaction },
    mount(caches, digest) {
      const path = '/wasi-package-' + digest;
      if (fs.walk(path, false, 'package depot').node) throw Error('package depot already occupied');
      for (const [file, bytes] of caches) fs.addFile(path + '/' + file, bytes);
      fs.protect(path);
      return path;
    },
  });
}
