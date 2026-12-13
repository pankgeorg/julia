// This file is a part of Julia. License is MIT: https://julialang.org/license

import { createHash } from 'node:crypto';
import { chmodSync, mkdirSync, mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { dirname, isAbsolute, join } from 'node:path';
import { DatabaseSync } from 'node:sqlite';
import { advance, demandImages } from './pkgimage-fetch.mjs';

export function nodeImageStore(directory) {
  if (!isAbsolute(directory)) throw Error('expected absolute package image state directory');
  mkdirSync(directory, { recursive: true, mode: 0o700 });
  const db = new DatabaseSync(join(directory, 'images.sqlite'));
  db.exec(`PRAGMA synchronous=FULL;
    CREATE TABLE IF NOT EXISTS indices (name TEXT PRIMARY KEY, envelope TEXT NOT NULL);
    CREATE TABLE IF NOT EXISTS assets (name TEXT PRIMARY KEY, data BLOB NOT NULL);`);
  function transaction(action) {
    db.exec('BEGIN IMMEDIATE');
    try {
      action();
      db.exec('COMMIT');
    } catch (error) {
      db.exec('ROLLBACK');
      throw error;
    }
  }
  function read(name) {
    const row = db.prepare('SELECT envelope FROM indices WHERE name=?').get(name);
    return row && JSON.parse(row.envelope);
  }
  const state = {
    read,
    acquire(name, index) {
      db.exec('BEGIN IMMEDIATE');
      const release = () => db.exec('ROLLBACK');
      try {
        advance(read(name), index);
        return release;
      } catch (error) {
        release();
        throw error;
      }
    },
    save(name, index) {
      transaction(() => {
        const record = advance(read(name), index);
        db.prepare('INSERT OR REPLACE INTO indices VALUES (?,?)').run(name, JSON.stringify(record));
      });
    },
  };
  const storage = {
    receipt: pin => 'receipt/' + pin,
    blob: digest => digest,
    use(signal, action) {
      signal.throwIfAborted();
      return action(storage);
    },
    match(key) {
      const row = db.prepare('SELECT data FROM assets WHERE name=?').get(key);
      return row && new Response(row.data);
    },
    delete(key) { db.prepare('DELETE FROM assets WHERE name=?').run(key); },
    publish(cache, pin, assets, signal, stored) {
      if (stored) return;
      signal.throwIfAborted();
      transaction(() => {
        const put = db.prepare('INSERT OR REPLACE INTO assets VALUES (?,?)');
        for (const [digest, bytes] of assets) put.run(digest, bytes);
        put.run(cache.receipt(pin), new Uint8Array([1]));
        if (db.prepare('SELECT sum(length(data)) AS n FROM assets').get().n > 256 << 20)
          throw Error('package image storage full');
      });
    },
  };
  return { state, storage, close: () => db.close() };
}

export function nodeDemand(config, code, options = {}) {
  const boot = { length: code.length, sha256: createHash('sha256').update(code).digest('hex') };
  const sessions = new Map();
  const store = nodeImageStore(config.directory);
  function close() {
    store.close();
    for (const [path, dirs] of sessions) {
      for (const dir of dirs) chmodSync(dir, 0o700);
      rmSync(path, { recursive: true, force: true });
    }
  }
  try {
    const lookup = demandImages(config, { ...options, ...store, boot,
      mount(caches) {
        const path = mkdtempSync(join(config.directory, 'session-'));
        const dirs = new Set([path]);
        sessions.set(path, dirs);
        for (const [file, bytes] of caches) {
          const target = join(path, file);
          mkdirSync(dirname(target), { recursive: true, mode: 0o700 });
          for (let dir = dirname(target); dir !== path; dir = dirname(dir)) dirs.add(dir);
          writeFileSync(target, bytes, { flag: 'wx', mode: 0o400 });
        }
        for (const dir of dirs) chmodSync(dir, 0o500);
        return path;
      },
    });
    lookup.dispose = close;
    return lookup;
  } catch (error) {
    close();
    throw error;
  }
}
