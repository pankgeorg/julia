// This file is a part of Julia. License is MIT: https://julialang.org/license

// MemFS answers synchronous calls. IndexedDB holds the last committed
// snapshot of the mount. One writer, one transaction in flight: if it
// aborts no subsequent delta can commit without its dependencies.
// Rename publishes all changed directories and inodes together. As on
// disk, writers that require atomic publication must rename into place.
//
// nodes[ino] includes the directory's [name, ino] pairs or symlink target.
// chunks[[ino, index]] contains up to 1 MiB. Missing bytes are zeros.
// meta['super'] holds the format, inode allocator and session counter.

const CHUNK = 1 << 20;
const FORMAT = 1;
const S_IFMT = 0o170000, S_IFREG = 0o100000, S_IFDIR = 0o040000, S_IFLNK = 0o120000;
const ROOT = 1;
const MARGIN = 64 << 20;

const fail = (code, call) => {
  const e = new Error(`${code}: ${call}`);
  e.code = code;
  e.syscall = call;
  return e;
};
const request = (r) => new Promise((resolve, reject) => {
  r.onsuccess = () => resolve(r.result);
  r.onerror = () => reject(r.error);
});
const chunkRange = (ino, from = 0) => IDBKeyRange.bound([ino, from], [ino, Infinity]);
const allZero = (u8) => {
  for (let i = 0; i < u8.length; i++) if (u8[i] !== 0) return false;
  return true;
};

function openDatabase(name) {
  return new Promise((resolve, reject) => {
    const r = indexedDB.open(name, FORMAT);
    r.onupgradeneeded = () => {
      const db = r.result;
      for (const s of ['nodes', 'chunks', 'meta']) if (!db.objectStoreNames.contains(s)) db.createObjectStore(s);
    };
    r.onsuccess = () => resolve(r.result);
    r.onerror = () => reject(r.error);
    r.onblocked = () => reject(new Error(`the store ${name} is held open by an older version of this page`));
  });
}

// Takes the Web Lock `name` if no one holds it. Resolves to a function that
// releases it, or null.
function takeLock(name) {
  const locks = globalThis.navigator?.locks;
  if (!locks) return Promise.resolve(undefined);
  return new Promise((resolve) => {
    const released = locks.request(name, { ifAvailable: true }, (lock) => {
      if (lock === null) { resolve(null); return undefined; }
      return new Promise((release) => resolve(() => { release(); return released; }));
    }).catch(() => resolve(null));
  });
}

// Keep one read transaction across metadata and content, even for
// read-only sessions mounted while another tab is writing.
async function readAll(db, metadata, chunk) {
  const tx = db.transaction(['meta', 'nodes', 'chunks'], 'readonly');
  const finished = new Promise((resolve) => {
    tx.oncomplete = () => resolve();
    tx.onabort = () => resolve(tx.error ?? new DOMException('IndexedDB read aborted', 'AbortError'));
  });
  try {
    const [meta, records] = await Promise.all([request(tx.objectStore('meta').get('super')),
      request(tx.objectStore('nodes').getAll())]);
    if (meta === undefined && (records.length || await request(tx.objectStore('chunks').count()) ||
        await request(tx.objectStore('meta').count())))
      throw new Error('missing superblock in populated store');
    metadata(meta, records);
    const ranges = [];
    let start, end, size = 0;
    for (const r of records) {
      for (let i = 0; i < r.chunks; i++) {
        const n = Math.min(CHUNK, r.size - i * CHUNK);
        if (size + n > 16 * CHUNK) {
          ranges.push(IDBKeyRange.bound(start, end));
          size = 0;
        }
        end = [r.ino, i];
        if (!size) start = end;
        size += n;
      }
    }
    if (size) ranges.push(IDBKeyRange.bound(start, end));
    const store = tx.objectStore('chunks');
    let next = 0;
    async function lane() {
      while (next < ranges.length) {
        for (const v of await request(store.getAll(ranges[next++]))) chunk(v.ino, v.i, v.b);
      }
    }
    await Promise.all([lane(), lane()]);
    return records;
  } finally {
    const error = await finished;
    if (error) throw error;
  }
}

// Guest fsync requests a write and returns before IndexedDB commits.
// Await mount.flush() for durable completion. It rejects on private mounts
// and on commit failure, leaving changes available for export or retry.
export async function mountPersistent(fs, path, options = {}) {
  const m = new PersistentMount(fs, path, options);
  await m.open();
  return m;
}

// Deletes the store `name` (no mount of it may be open).
export function deleteStore(name) {
  return new Promise((resolve, reject) => {
    const r = indexedDB.deleteDatabase(name);
    r.onsuccess = () => resolve();
    r.onerror = () => reject(r.error);
    r.onblocked = () => reject(new Error(`the store ${name} is open`));
  });
}

export class PersistentMount {
  constructor(fs, path, { name = 'julia-files', dev = 2, temporary = null, quota = null, durability = 'strict', idleMs = 100,
    maxDelayMs = 1000, maxBatchBytes = 8 << 20, onEvent = () => {} } = {}) {
    Object.assign(this, { fs, path, name, dev, temporary, durability, idleMs, maxDelayMs, maxBatchBytes, onEvent });
    this.quota = quota;
    this.persistent = false;
    this.reason = null;
    this.db = null;
    this.release = null;
    this.root = null;
    this.nextIno = ROOT + 1;
    this.session = 0;
    this.stored = new Map();    // inode -> chunk slots it has in the store
    this.dirty = new Map();     // node -> {chunks: Set of indices, low: least length since stored}
    this.dirtyBytes = 0;
    this.dirtySince = 0;
    this.timer = null;
    this.used = 0;              // bytes of file contents in the mount
    this.full = false;
    this.replacements = 0;
    this.pending = null;
    this.again = false;
    this.lastError = null;
    this.counts = { batches: 0, written: 0, records: 0, failed: 0 };
    this.times = {};
    this.closed = false;
    this.onHide = () => this.checkpoint(true);
    this.onHidden = () => { if (document.hidden) this.onHide(); };
  }

  replacing(delta) { this.replacements += delta; }
  allocIno() { return this.nextIno++; }
  entry(node) {
    let e = this.dirty.get(node);
    if (e === undefined) {
      if (this.dirty.size === 0) this.dirtySince = performance.now();
      e = { chunks: new Set(), low: Infinity };
      this.dirty.set(node, e);
    }
    return e;
  }
  changed(node) {
    if (!this.persistent) return;
    this.entry(node);
    if (this.timer === null) this.timer = setTimeout(() => { this.timer = null; this.checkpoint(true); }, this.idleMs);
  }
  wrote(node, from, to) {
    if (!this.persistent) return;
    const e = this.entry(node);
    for (let i = Math.floor(from / CHUNK); i * CHUNK < to; i++) e.chunks.add(i);
    this.dirtyBytes += to - from;
  }
  resized(node, from, to) {
    this.used += to - from;
    if (!this.persistent || to >= from) return;
    const e = this.entry(node);
    e.low = Math.min(e.low, to);
    if (to % CHUNK !== 0) e.chunks.add(Math.floor(to / CHUNK));
  }
  reserve(node, from, to) {
    if (this.full || (this.quota !== null && this.used + (to - from) > this.quota)) throw fail('ENOSPC', 'write');
  }
  sync() {
    if (this.full) throw fail('ENOSPC', 'fsync');
    if (this.persistent) this.flush('strict').catch(() => {});
  }
  statfs() {
    const total = this.quota ?? Math.max(this.used * 2, 1 << 30);
    return { total, free: Math.max(0, total - this.used), files: 1 << 24, ffree: (1 << 24) - this.stored.size };
  }

  // Never checkpoint halfway through rename. Background saves also wait
  // for replacement writers (open with O_TRUNC) to close. An explicit
  // flush, like fsync, publishes the bytes written so far.
  checkpoint(idle = false) {
    if (!this.dirty.size || this.replacements) return;
    if (idle || this.timer === null ||
        (!this.pending && (this.dirtyBytes >= this.maxBatchBytes || performance.now() - this.dirtySince >= this.maxDelayMs)))
      this.flush(this.durability, true).catch(() => {});
  }

  async open() {
    const t0 = performance.now();
    const mark = (what) => { this.times[what] = Math.round(performance.now() - t0); };
    const fs = this.fs;
    const fresh = () => fs.newNode(S_IFDIR | 0o755, this.dev, ROOT);
    let root = null;
    try {
      if (typeof indexedDB === 'undefined') throw new Error('this realm has no IndexedDB');
      this.release = await takeLock(this.name);
      if (this.release === null) this.reason = 'another tab or worker holds this store: changes are kept in memory only';
      else if (this.release === undefined) this.reason = 'Web Locks unavailable: changes are kept in memory only';
      mark('locked');
      this.db = await openDatabase(this.name);
      this.db.onversionchange = () => this.db?.close();
      mark('opened');
      root = await this.hydrate();
      mark('read');
      if (this.reason === null) {
        if (this.quota === null) {
          const est = await globalThis.navigator?.storage?.estimate?.().catch(() => null);
          if (Number.isFinite(est?.quota)) this.quota = this.used + Math.max(0, est.quota - (est.usage ?? 0) - MARGIN);
        }
        const tx = this.db.transaction(['meta'], 'readwrite', { durability: 'strict' });
        this.session++;
        tx.objectStore('meta').put({ format: FORMAT, nextIno: this.nextIno, sessions: this.session }, 'super');
        await new Promise((resolve, reject) => { tx.oncomplete = resolve; tx.onabort = () => reject(tx.error); });
        this.persistent = true;
      }
    } catch (e) {
      this.reason = `the store cannot be used (${e?.message ?? e}): changes are kept in memory only`;
      this.db?.close();
      this.db = null;
      await this.release?.();
      this.release = null;
    }
    if (root === null) {
      root = fresh();
      this.stored.clear();
      this.used = 0;
      this.nextIno = ROOT + 1;
    }
    try {
      this.root = fs.mount(this.path, root, this);
      if (this.temporary) {
        const tmp = fs.makeDir(0o1777, this.dev);
        tmp.temporaryLinks = 1;
        fs.mount(this.temporary, tmp, this);
      }
    } catch (e) { this.db?.close(); await this.release?.(); throw e; }
    if (this.persistent && !this.stored.has(ROOT)) this.changed(root);
    if (!this.persistent) this.onEvent({ type: 'readonly', message: this.reason });
    if (typeof document !== 'undefined' && this.persistent) {
      document.addEventListener('visibilitychange', this.onHidden);
      globalThis.addEventListener?.('pagehide', this.onHide);
    }
    mark('mounted');
  }

  // Builds the stored tree as MemFS nodes; returns its root, or null for an
  // empty store.
  async hydrate() {
    const fs = this.fs;
    const nodes = new Map();
    const records = await readAll(this.db, (meta, rows) => {
      if (meta !== undefined && meta?.format !== FORMAT) throw new Error('unknown store format');
      this.nextIno = meta?.nextIno ?? ROOT + 1;
      this.session = meta?.sessions ?? 0;
      for (const r of rows) {
        const n = fs.newNode(r.mode, this.dev, r.ino);
        n.uid = r.uid; n.gid = r.gid;
        n.atime = r.atime; n.mtime = r.mtime; n.ctime = r.ctime; n.birth = r.birth;
        if (n.type === S_IFLNK) n.target = r.target;
        else if (n.type === S_IFREG) {
          n.length = r.size;
          if (r.size > CHUNK) n.data = new Uint8Array(r.size);
          this.used += r.size;
        }
        nodes.set(r.ino, n);
        this.stored.set(r.ino, r.chunks);
      }
    }, (ino, i, b) => {
      const n = nodes.get(ino);
      if (i === 0 && b.length === n.length) n.data = b;
      else {
        n.data ??= new Uint8Array(n.length);
        n.data.set(b, i * CHUNK);
      }
    });
    if (!records.length) return null;
    for (const n of nodes.values()) if (n.type === S_IFREG && n.data === null) n.data = new Uint8Array(n.length);
    for (const r of records) {
      if ((r.mode & S_IFMT) !== S_IFDIR) continue;
      const dir = nodes.get(r.ino);
      for (const [name, ino] of r.entries) {
        const child = nodes.get(ino);
        if (child === undefined || child === dir || (child.type === S_IFDIR && child.parent !== null))
          throw new Error('invalid directory entry');
        dir.entries.set(name, child);
        child.nlink++;
        if (child.type === S_IFDIR) { child.parent = dir; child.nlink++; dir.nlink++; }
      }
    }
    const root = nodes.get(ROOT);
    if (root === undefined || root.type !== S_IFDIR) throw new Error('the stored tree has no root directory');
    return root;
  }

  record(node) {
    const r = { ino: node.ino, mode: node.mode, uid: node.uid, gid: node.gid,
      atime: node.atime, mtime: node.mtime, ctime: node.ctime, birth: node.birth, size: 0, chunks: 0 };
    if (node.type === S_IFREG) { r.size = node.length; r.chunks = Math.ceil(node.length / CHUNK); }
    else if (node.type === S_IFLNK) r.target = node.target;
    else if (node.type === S_IFDIR) r.entries = [...node.entries].map(([name, child]) => [name, child.ino]);
    return r;
  }

  requireWriter() {
    if (!this.persistent || !this.db) throw new Error(this.reason ?? 'store closed');
  }

  // Wait for earlier changes too. A failed batch stays dirty for retry.
  async flush(durability = this.durability, automatic = false) {
    this.requireWriter();
    if (this.timer !== null) { clearTimeout(this.timer); this.timer = null; }
    if (this.pending) {
      if (this.dirty.size) {
        this.again = true;
        if (!automatic) this.explicit = true;
      }
      if (durability === 'strict') this.strict = true;
      return this.pending;
    }
    if (this.dirty.size === 0) return;
    this.pending = this.drain(durability);
    return this.pending;
  }

  async drain(durability) {
    try {
      do {
        this.again = this.strict = this.explicit = false;
        const batch = this.dirty;
        this.dirty = new Map();
        this.dirtyBytes = 0;
        try {
          const tx = this.db.transaction(['nodes', 'chunks', 'meta'], 'readwrite', { durability });
          const done = new Promise((resolve, reject) => {
            tx.oncomplete = resolve;
            tx.onabort = () => reject(tx.error ?? new Error('transaction aborted'));
          });
          let result;
          try {
            result = this.writeBatch(tx, batch);
            tx.commit?.();
          } catch (e) {
            try { tx.abort(); } catch {}
            await done.catch(() => {});
            throw e;
          }
          await done;
          for (const [ino, count] of result.sizes) {
            if (count === null) this.stored.delete(ino);
            else this.stored.set(ino, count);
          }
          this.counts.batches++;
          this.counts.written += result.bytes;
          this.counts.records += result.records;
          this.lastError = null;
          this.full = false;
        } catch (error) {
          for (const [node, old] of batch) {
            const e = this.entry(node);
            e.low = Math.min(e.low, old.low);
            for (const i of old.chunks) e.chunks.add(i);
          }
          this.counts.failed++;
          this.lastError = String(error);
          this.full = error.name === 'QuotaExceededError';
          this.onEvent({ type: this.full ? 'full' : 'error', message: `changes could not be stored: ${error}` });
          // Even synchronous transaction creation failures must settle after
          // the caller has installed the pending promise.
          await Promise.resolve();
          throw error;
        }
        durability = this.strict ? 'strict' : this.durability;
      } while (this.again && this.dirty.size && (this.explicit || !this.replacements));
    } finally { this.pending = null; }
  }

  writeBatch(tx, batch) {
    const sizes = new Map();
    const nodes = tx.objectStore('nodes'), chunks = tx.objectStore('chunks');
    let bytes = 0, records = 0;
    for (const [node, e] of batch) {
      const ino = node.ino;
      const had = this.stored.get(ino);
      if (node.temporary || (node.nlink === 0 && !node.mountRoot)) {
        if (had !== undefined) {
          nodes.delete(ino);
          chunks.delete(chunkRange(ino));
          sizes.set(ino, null);
          records++;
        }
        continue;
      }
      const r = this.record(node);
      nodes.put(r, ino);
      records++;
      const stored = had ?? 0;
      if (stored > r.chunks) chunks.delete(chunkRange(ino, r.chunks));
      if (node.type === S_IFREG) {
        const top = Math.min(stored, r.chunks);
        for (let i = Math.ceil(e.low / CHUNK); i < top; i++) if (!e.chunks.has(i)) chunks.delete([ino, i]);
        if (had === undefined) for (let i = 0; i < r.chunks; i++) e.chunks.add(i);
        for (const i of e.chunks) {
          if (i >= r.chunks) continue;
          const piece = node.data.subarray(i * CHUNK, Math.min((i + 1) * CHUNK, node.length));
          if (allZero(piece)) chunks.delete([ino, i]);
          else { chunks.put({ ino, i, b: piece.slice() }, [ino, i]); bytes += piece.length; }
          records++;
        }
      }
      sizes.set(ino, r.chunks);
    }
    tx.objectStore('meta').put({ format: FORMAT, nextIno: this.nextIno, sessions: this.session }, 'super');
    return { sizes, bytes, records };
  }

  stats() {
    let files = 0, dirs = 0, links = 0;
    const walk = (d) => {
      for (const n of d.entries.values()) {
        if (n.type === S_IFDIR) { dirs++; walk(n); } else if (n.type === S_IFLNK) links++; else files++;
      }
    };
    walk(this.root);
    return { persistent: this.persistent, reason: this.reason, files, dirs, links, bytes: this.used,
      pendingChanges: this.dirty.size, pendingBatches: Number(!!this.pending), quota: this.quota, full: this.full,
      lastError: this.lastError, session: this.session, times: this.times, ...this.counts };
  }

  // Removes everything below the mount's root, in memory and in the store.
  async clear() {
    this.requireWriter();
    const fs = this.fs;
    const rm = (dir) => {
      for (const [name, n] of [...dir.entries]) {
        if (n.type === S_IFDIR) rm(n);
        fs.unlinkEntry(dir, name, n);
      }
    };
    rm(this.root);
    await this.flush('strict');
  }

  // The mount's tree as a tar archive (ustar, GNU long names and links;
  // hard links as links to the first name), as it is in memory now.
  exportTar() {
    const out = [];
    let size = 0;
    const enc = (s) => Uint8Array.from(s, (c) => c.charCodeAt(0));
    const header = (name, mode, type, length, mtime, link = '') => {
      const h = new Uint8Array(512);
      const put = (o, n, s) => h.set(enc(s).subarray(0, n), o);
      const oct = (o, n, v) => put(o, n, `${v.toString(8).padStart(n - 1, '0')}\0`);
      put(0, 100, name); oct(100, 8, mode & 0o7777); oct(108, 8, 0); oct(116, 8, 0);
      oct(124, 12, length); oct(136, 12, Math.max(0, Math.floor(mtime)));
      h.fill(32, 148, 156); put(156, 1, type); put(157, 100, link);
      put(257, 6, 'ustar '); put(263, 2, ' \0');
      let sum = 0;
      for (const b of h) sum += b;
      put(148, 8, `${sum.toString(8).padStart(6, '0')}\0 `);
      return h;
    };
    const push = (u8) => { out.push(u8); size += u8.length; };
    const body = (u8) => { push(u8); if (u8.length % 512) push(new Uint8Array(512 - (u8.length % 512))); };
    const entry = (name, mode, type, data, mtime, link = '') => {
      if (name.length > 100) { push(header('././@LongLink', 0, 'L', name.length + 1, 0)); body(enc(`${name}\0`)); }
      if (link.length > 100) { push(header('././@LongLink', 0, 'K', link.length + 1, 0)); body(enc(`${link}\0`)); }
      push(header(name, mode, type, data?.length ?? 0, mtime, link));
      if (data) body(data);
    };
    const seen = new Map();
    const walk = (dir, prefix) => {
      for (const [name, n] of dir.entries) {
        const p = `${prefix}${name}`;
        const mtime = Number(n.mtime / 1000000000n);
        if (n.type === S_IFDIR) { entry(`${p}/`, n.mode, '5', null, mtime); walk(n, `${p}/`); }
        else if (n.type === S_IFLNK) entry(p, n.mode, '2', null, mtime, n.target);
        else if (seen.has(n)) entry(p, n.mode, '1', null, mtime, seen.get(n));
        else { seen.set(n, p); entry(p, n.mode, '0', n.bytes(), mtime); }
      }
    };
    walk(this.root, '');
    push(new Uint8Array(1024));
    const tar = new Uint8Array(size);
    let o = 0;
    for (const u8 of out) { tar.set(u8, o); o += u8.length; }
    return tar;
  }

  // Writes what is pending, then releases the store. The mount stays in
  // the MemFS, in memory only.
  async close() {
    if (this.closed) return;
    try { if (this.persistent) await this.flush('strict'); } finally { await this.detach(); }
  }

  detach() {
    this.closed = true;
    this.persistent = false;
    if (typeof document !== 'undefined') {
      document.removeEventListener('visibilitychange', this.onHidden);
      globalThis.removeEventListener?.('pagehide', this.onHide);
    }
    this.db?.close();
    this.db = null;
    const released = this.release?.();
    this.release = null;
    return released;
  }
}
