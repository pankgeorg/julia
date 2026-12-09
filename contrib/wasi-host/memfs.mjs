// This file is a part of Julia. License is MIT: https://julialang.org/license

// A file system in memory with the synchronous functions of Node's `fs` that
// wasi.mjs and uv.mjs call (portable-check.mjs lists them): paths are
// absolute, symbolic links are followed as a kernel does, errors carry a
// POSIX `code`, and stat results have Node's fields (BigInt with
// {bigint: true}). It has one owner (`uid`, `gid`) and checks only the
// owner's permission bits, in accessSync. Nothing here uses a platform API.

import { byteString, byteText, stringBytes } from './kernel.mjs';

const S_IFMT = 0o170000, S_IFREG = 0o100000, S_IFDIR = 0o040000, S_IFLNK = 0o120000;
const S_IFCHR = 0o020000, S_IFIFO = 0o010000, S_IFSOCK = 0o140000, S_IFBLK = 0o060000;

export const constants = {
  O_RDONLY: 0, O_WRONLY: 1, O_RDWR: 2, O_CREAT: 0o100, O_EXCL: 0o200, O_NOCTTY: 0o400,
  O_TRUNC: 0o1000, O_APPEND: 0o2000, O_DIRECTORY: 0o200000, O_NOFOLLOW: 0o400000,
  O_SYNC: 0o4010000, O_DSYNC: 0o10000, O_NONBLOCK: 0o4000,
  S_IFMT, S_IFREG, S_IFDIR, S_IFLNK, S_IFCHR, S_IFIFO, S_IFSOCK, S_IFBLK,
  F_OK: 0, R_OK: 4, W_OK: 2, X_OK: 1,
};
const C = constants;
const MAX_LINKS = 40;
const BLOCK = 4096;

const fail = (code, call, path) => {
  const e = new Error(`${code}: ${call}${path === undefined ? '' : ` '${path}'`}`);
  e.code = code;
  e.syscall = call;
  if (path !== undefined) e.path = path;
  return e;
};

const nowNs = () => BigInt(Date.now()) * 1000000n;
const toNs = (t) => {
  if (typeof t === 'bigint') return t;
  if (t instanceof Date) return BigInt(t.getTime()) * 1000000n;
  const s = Number(t);
  const whole = Math.floor(s);
  return BigInt(whole) * 1000000000n + BigInt(Math.round((s - whole) * 1e9));
};

class Stats {
  constructor(node, dev, bigint) {
    const v = (x) => (bigint ? BigInt(x) : Number(x));
    this.dev = v(dev);
    this.ino = v(node.ino);
    this.mode = v(node.mode);
    this.nlink = v(node.nlink);
    this.uid = v(node.uid);
    this.gid = v(node.gid);
    this.rdev = v(0);
    const size = node.size();
    this.size = v(size);
    this.blksize = v(BLOCK);
    this.blocks = v(Math.ceil(size / 512));
    if (bigint) {
      this.atimeNs = node.atime; this.mtimeNs = node.mtime; this.ctimeNs = node.ctime; this.birthtimeNs = node.birth;
    }
    const ms = (ns) => Number(ns / 1000000n);
    this.atimeMs = v(ms(node.atime)); this.mtimeMs = v(ms(node.mtime));
    this.ctimeMs = v(ms(node.ctime)); this.birthtimeMs = v(ms(node.birth));
  }
  get type() { return Number(this.mode) & S_IFMT; }
  isFile() { return this.type === S_IFREG; }
  isDirectory() { return this.type === S_IFDIR; }
  isSymbolicLink() { return this.type === S_IFLNK; }
  isCharacterDevice() { return this.type === S_IFCHR; }
  isBlockDevice() { return this.type === S_IFBLK; }
  isFIFO() { return this.type === S_IFIFO; }
  isSocket() { return this.type === S_IFSOCK; }
}

class Dirent {
  constructor(name, mode) { this.name = name; this.mode = mode; }
  isFile() { return (this.mode & S_IFMT) === S_IFREG; }
  isDirectory() { return (this.mode & S_IFMT) === S_IFDIR; }
  isSymbolicLink() { return (this.mode & S_IFMT) === S_IFLNK; }
  isCharacterDevice() { return (this.mode & S_IFMT) === S_IFCHR; }
  isBlockDevice() { return (this.mode & S_IFMT) === S_IFBLK; }
  isFIFO() { return (this.mode & S_IFMT) === S_IFIFO; }
  isSocket() { return (this.mode & S_IFMT) === S_IFSOCK; }
}

class Node {
  constructor(fs, mode) {
    this.ino = fs.nextIno++;
    this.mode = mode;
    this.nlink = 0;
    this.uid = fs.uid;
    this.gid = fs.gid;
    const t = nowNs();
    this.atime = t; this.mtime = t; this.ctime = t; this.birth = t;
    this.data = null;        // file: Uint8Array of capacity >= length
    this.length = 0;
    this.entries = null;     // directory: Map name -> Node
    this.parent = null;      // directory: its parent
    this.target = null;      // symbolic link: its target
  }
  get type() { return this.mode & S_IFMT; }
  size() {
    if (this.type === S_IFREG) return this.length;
    if (this.type === S_IFLNK) return this.target.length;
    if (this.type === S_IFDIR) return BLOCK;
    return 0;
  }
  touch() { this.mtime = this.ctime = nowNs(); }
  // The file's bytes as a view of its contents.
  bytes() { return this.data === null ? new Uint8Array(0) : this.data.subarray(0, this.length); }
  resize(n) {
    if (n > (this.data?.length ?? 0)) {
      const grown = new Uint8Array(Math.max(n, Math.min(2 * (this.data?.length ?? 0), n + (64 << 20))));
      if (this.data !== null) grown.set(this.data.subarray(0, this.length));
      this.data = grown;
    } else if (n < this.length) this.data.fill(0, n, this.length);
    this.length = n;
  }
}

export class MemFS {
  // `uid`, `gid`: the owner of every file; `umask` applies to created modes.
  constructor({ uid = 0, gid = 0, umask = 0o022, dev = 1 } = {}) {
    this.uid = uid;
    this.gid = gid;
    this.umask = umask;
    this.dev = dev;
    this.nextIno = 1;
    this.files = new Map();   // descriptor -> {node, flags, pos}
    this.nextFd = 3;
    this.root = this.makeDir(0o755);
    this.root.parent = this.root;
    this.root.nlink = 2;
    this.constants = constants;
    // Bound, so that they can be passed around as Node's functions are.
    for (const name of Object.getOwnPropertyNames(MemFS.prototype)) {
      if (name.endsWith('Sync')) this[name] = this[name].bind(this);
    }
  }
  makeDir(mode) {
    const d = new Node(this, S_IFDIR | (mode & 0o7777));
    d.entries = new Map();
    return d;
  }

  // Components of an absolute path.
  static split(path, call) {
    path = typeof path === 'string' ? byteText(path) : byteString(path);
    if (!path.startsWith('/')) throw fail('ENOENT', call, path);
    if (path.includes('\0')) throw fail('EINVAL', call, path);
    return path.split('/').filter((c) => c !== '' && c !== '.');
  }

  // {dir, name, node}: the directory holding the last component, its name
  // and its node (null if missing). Links in inner components are followed;
  // the last one only with `follow`. For the root, name is null.
  walk(path, follow, call) {
    let queue = MemFS.split(path, call);
    let dir = this.root;
    let links = 0;
    if (queue.length === 0) return { dir: this.root, name: null, node: this.root };
    for (;;) {
      const c = queue.shift();
      const last = queue.length === 0;
      if (dir.type !== S_IFDIR) throw fail('ENOTDIR', call, path);
      if (c === '..') {
        dir = dir.parent;
        if (last) return { dir: dir.parent, name: null, node: dir };
        continue;
      }
      const node = dir.entries.get(c) ?? null;
      if (node !== null && node.type === S_IFLNK && (!last || follow)) {
        if (++links > MAX_LINKS) throw fail('ELOOP', call, path);
        const t = node.target;
        if (t.startsWith('/')) dir = this.root;
        queue = MemFS.split(stringBytes(`/${t}`), call).concat(queue);
        if (queue.length === 0) return { dir: dir.parent, name: null, node: dir };
        continue;
      }
      if (last) return { dir, name: c, node };
      if (node === null) throw fail('ENOENT', call, path);
      if (node.type !== S_IFDIR) throw fail('ENOTDIR', call, path);
      dir = node;
    }
  }
  node(path, follow, call) {
    const { node } = this.walk(path, follow, call);
    if (node === null) throw fail('ENOENT', call, path);
    return node;
  }
  file(fd, call) {
    const f = this.files.get(fd);
    if (f === undefined) throw fail('EBADF', call);
    return f;
  }
  link(dir, name, node) {
    dir.entries.set(name, node);
    node.nlink++;
    if (node.type === S_IFDIR) { node.parent = dir; node.nlink++; dir.nlink++; }
    dir.touch();
  }
  unlinkEntry(dir, name, node) {
    dir.entries.delete(name);
    node.nlink--;
    if (node.type === S_IFDIR) { node.nlink--; dir.nlink--; }
    node.ctime = nowNs();
    dir.touch();
  }

  // Files.
  openSync(path, flags = 0, mode = 0o666) {
    if (typeof flags === 'string') flags = { r: C.O_RDONLY, 'r+': C.O_RDWR, w: C.O_WRONLY | C.O_CREAT | C.O_TRUNC, a: C.O_WRONLY | C.O_CREAT | C.O_APPEND }[flags];
    const { dir, name, node: found } = this.walk(path, (flags & C.O_NOFOLLOW) === 0, 'open');
    let node = found;
    if (node === null) {
      if (!(flags & C.O_CREAT)) throw fail('ENOENT', 'open', path);
      if (flags & C.O_DIRECTORY) throw fail('EINVAL', 'open', path);
      if (name === null) throw fail('EISDIR', 'open', path);
      node = new Node(this, S_IFREG | (mode & 0o7777 & ~this.umask));
      this.link(dir, name, node);
    } else {
      if ((flags & C.O_CREAT) && (flags & C.O_EXCL)) throw fail('EEXIST', 'open', path);
      if (node.type === S_IFLNK) throw fail('ELOOP', 'open', path);
      if ((flags & C.O_DIRECTORY) && node.type !== S_IFDIR) throw fail('ENOTDIR', 'open', path);
      const writes = (flags & 3) !== C.O_RDONLY;
      if (node.type === S_IFDIR && (writes || (flags & C.O_CREAT))) throw fail('EISDIR', 'open', path);
      if ((flags & C.O_TRUNC) && writes && node.type === S_IFREG) { node.resize(0); node.touch(); }
    }
    const fd = this.nextFd++;
    this.files.set(fd, { node, flags, pos: 0 });
    return fd;
  }
  closeSync(fd) {
    this.file(fd, 'close');
    this.files.delete(fd);
  }
  readSync(fd, buf, off = 0, len = buf.length - off, pos = null) {
    if (typeof off === 'object' && off !== null) ({ offset: off = 0, length: len = buf.length - off, position: pos = null } = off);
    const f = this.file(fd, 'read');
    if ((f.flags & 3) === C.O_WRONLY) throw fail('EBADF', 'read');
    if (f.node.type === S_IFDIR) throw fail('EISDIR', 'read');
    const at = pos === null || pos === undefined || pos < 0 ? f.pos : Number(pos);
    const src = f.node.bytes();
    const n = Math.max(0, Math.min(len, src.length - at));
    if (n > 0) buf.set(src.subarray(at, at + n), off);
    if (pos === null || pos === undefined || pos < 0) f.pos += n;
    f.node.atime = nowNs();
    return n;
  }
  writeSync(fd, buf, off = 0, len = buf.length - off, pos = null) {
    if (typeof buf === 'string') buf = new TextEncoder().encode(buf);
    const f = this.file(fd, 'write');
    if ((f.flags & 3) === C.O_RDONLY) throw fail('EBADF', 'write');
    const node = f.node;
    let at;
    if (f.flags & C.O_APPEND) at = node.length;
    else at = pos === null || pos === undefined ? f.pos : Number(pos);
    if (at + len > node.length) node.resize(at + len);
    node.data.set(buf.subarray(off, off + len), at);
    if (pos === null || pos === undefined || (f.flags & C.O_APPEND)) f.pos = at + len;
    node.touch();
    return len;
  }
  ftruncateSync(fd, len = 0) {
    const f = this.file(fd, 'ftruncate');
    if (f.node.type !== S_IFREG || (f.flags & 3) === C.O_RDONLY) throw fail('EINVAL', 'ftruncate');
    f.node.resize(Number(len));
    f.node.touch();
  }
  fsyncSync(fd) { this.file(fd, 'fsync'); }
  fdatasyncSync(fd) { this.file(fd, 'fdatasync'); }

  // Status.
  statSync(path, o = {}) { return new Stats(this.node(path, true, 'stat'), this.dev, o.bigint); }
  lstatSync(path, o = {}) { return new Stats(this.node(path, false, 'lstat'), this.dev, o.bigint); }
  fstatSync(fd, o = {}) { return new Stats(this.file(fd, 'fstat').node, this.dev, o.bigint); }
  statfsSync(path, o = {}) {
    this.node(path, true, 'statfs');
    const v = (x) => (o.bigint ? BigInt(x) : x);
    let used = 0;
    const count = (d) => { for (const n of d.entries.values()) { used += Math.ceil(n.size() / BLOCK); if (n.type === S_IFDIR) count(n); } };
    count(this.root);
    const blocks = Math.max(used * 2, 1 << 18);
    return { type: v(0x01021994), bsize: v(BLOCK), blocks: v(blocks), bfree: v(blocks - used),
      bavail: v(blocks - used), files: v(1 << 20), ffree: v((1 << 20) - this.nextIno) };
  }
  accessSync(path, mode = C.F_OK) {
    const node = this.node(path, true, 'access');
    if (this.uid === 0) {
      if ((mode & C.X_OK) && node.type !== S_IFDIR && !(node.mode & 0o111)) throw fail('EACCES', 'access', path);
      return;
    }
    const bits = (node.uid === this.uid ? node.mode >> 6 : node.mode) & 7;
    if ((mode & bits) !== mode) throw fail('EACCES', 'access', path);
  }

  // Modes, owners and times.
  chmodSync(path, mode) { const n = this.node(path, true, 'chmod'); n.mode = (n.mode & S_IFMT) | (mode & 0o7777); n.ctime = nowNs(); }
  lchmodSync(path, mode) { const n = this.node(path, false, 'lchmod'); n.mode = (n.mode & S_IFMT) | (mode & 0o7777); n.ctime = nowNs(); }
  fchmodSync(fd, mode) { const n = this.file(fd, 'fchmod').node; n.mode = (n.mode & S_IFMT) | (mode & 0o7777); n.ctime = nowNs(); }
  chown(n, uid, gid, call, path) {
    if (this.uid !== 0 && ((uid !== -1 && uid !== this.uid) || (gid !== -1 && gid !== this.gid))) throw fail('EPERM', call, path);
    if (uid !== -1) n.uid = uid;
    if (gid !== -1) n.gid = gid;
    n.ctime = nowNs();
  }
  chownSync(path, uid, gid) { this.chown(this.node(path, true, 'chown'), uid, gid, 'chown', path); }
  lchownSync(path, uid, gid) { this.chown(this.node(path, false, 'lchown'), uid, gid, 'lchown', path); }
  fchownSync(fd, uid, gid) { this.chown(this.file(fd, 'fchown').node, uid, gid, 'fchown'); }
  utimes(n, atime, mtime) { n.atime = toNs(atime); n.mtime = toNs(mtime); n.ctime = nowNs(); }
  utimesSync(path, atime, mtime) { this.utimes(this.node(path, true, 'utime'), atime, mtime); }
  lutimesSync(path, atime, mtime) { this.utimes(this.node(path, false, 'lutime'), atime, mtime); }
  futimesSync(fd, atime, mtime) { this.utimes(this.file(fd, 'futime').node, atime, mtime); }

  // Directories and names.
  readdirSync(path, o = {}) {
    const node = this.node(path, true, 'scandir');
    if (node.type !== S_IFDIR) throw fail('ENOTDIR', 'scandir', path);
    node.atime = nowNs();
    const nameValue = o.encoding === 'buffer' ? stringBytes
      : (name) => new TextDecoder().decode(stringBytes(name));
    const names = [...node.entries].map(([name, entry]) => o.withFileTypes
      ? new Dirent(nameValue(name), entry.mode) : nameValue(name));
    return names;
  }
  mkdirSync(path, o = {}) {
    const mode = typeof o === 'number' ? o : o.mode ?? 0o777;
    if (typeof o === 'object' && o.recursive) {
      let p = '';
      for (const c of MemFS.split(path, 'mkdir')) {
        p += `/${c}`;
        const { node } = this.walk(stringBytes(p), true, 'mkdir');
        if (node === null) this.mkdirSync(stringBytes(p), { mode });
        else if (node.type !== S_IFDIR) throw fail('ENOTDIR', 'mkdir', path);
      }
      return undefined;
    }
    const { dir, name, node } = this.walk(path, false, 'mkdir');
    if (node !== null || name === null) throw fail('EEXIST', 'mkdir', path);
    this.link(dir, name, this.makeDir(mode & ~this.umask));
    return undefined;
  }
  rmdirSync(path) {
    const { dir, name, node } = this.walk(path, false, 'rmdir');
    if (node === null) throw fail('ENOENT', 'rmdir', path);
    if (name === null) throw fail('EBUSY', 'rmdir', path);
    if (node.type !== S_IFDIR) throw fail('ENOTDIR', 'rmdir', path);
    if (node.entries.size > 0) throw fail('ENOTEMPTY', 'rmdir', path);
    this.unlinkEntry(dir, name, node);
  }
  unlinkSync(path) {
    const { dir, name, node } = this.walk(path, false, 'unlink');
    if (node === null) throw fail('ENOENT', 'unlink', path);
    if (node.type === S_IFDIR) throw fail('EISDIR', 'unlink', path);
    this.unlinkEntry(dir, name, node);
  }
  linkSync(from, to) {
    const node = this.node(from, false, 'link');
    if (node.type === S_IFDIR) throw fail('EPERM', 'link', from);
    const { dir, name, node: there } = this.walk(to, false, 'link');
    if (there !== null || name === null) throw fail('EEXIST', 'link', to);
    this.link(dir, name, node);
    node.ctime = nowNs();
  }
  symlinkSync(target, path) {
    const { dir, name, node } = this.walk(path, false, 'symlink');
    if (node !== null || name === null) throw fail('EEXIST', 'symlink', path);
    const l = new Node(this, S_IFLNK | 0o777);
    l.target = typeof target === 'string' ? byteText(target) : byteString(target);
    this.link(dir, name, l);
  }
  readlinkSync(path, o = {}) {
    const node = this.node(path, false, 'readlink');
    if (node.type !== S_IFLNK) throw fail('EINVAL', 'readlink', path);
    const target = stringBytes(node.target);
    return o.encoding === 'buffer' ? target : new TextDecoder().decode(target);
  }
  renameSync(from, to) {
    const a = this.walk(from, false, 'rename');
    if (a.node === null) throw fail('ENOENT', 'rename', from);
    if (a.name === null) throw fail('EBUSY', 'rename', from);
    const b = this.walk(to, false, 'rename');
    if (b.name === null) throw fail('EBUSY', 'rename', to);
    if (a.node === b.node) return;
    if (a.node.type === S_IFDIR) {
      for (let d = b.dir; ; d = d.parent) { if (d === a.node) throw fail('EINVAL', 'rename', to); if (d === this.root) break; }
    }
    if (b.node !== null) {
      if (b.node.type === S_IFDIR) {
        if (a.node.type !== S_IFDIR) throw fail('EISDIR', 'rename', to);
        if (b.node.entries.size > 0) throw fail('ENOTEMPTY', 'rename', to);
      } else if (a.node.type === S_IFDIR) throw fail('ENOTDIR', 'rename', to);
      this.unlinkEntry(b.dir, b.name, b.node);
    }
    this.unlinkEntry(a.dir, a.name, a.node);
    this.link(b.dir, b.name, a.node);
  }

  // Not Node's: adds a file with `bytes` (kept, not copied) at `path`,
  // creating its directories.
  addFile(path, bytes, mode = 0o644) {
    const parts = MemFS.split(path, 'add');
    const name = parts.pop();
    let dir = this.root;
    for (const c of parts) {
      let next = dir.entries.get(c);
      if (next === undefined) { next = this.makeDir(0o755); this.link(dir, c, next); }
      dir = next;
    }
    const node = new Node(this, S_IFREG | mode);
    node.data = bytes;
    node.length = bytes.length;
    if (dir.entries.has(name)) this.unlinkEntry(dir, name, dir.entries.get(name));
    this.link(dir, name, node);
    return node;
  }
}

// Adds the members of a tar archive (ustar, with GNU long names and pax
// paths) to `fs` below the directory `at`. Returns {files, bytes}. File
// contents are views of `tar`, not copies.
export function addTar(fs, tar, at = '/') {
  const field = (o, n) => {
    const bytes = tar.subarray(o, o + n);
    const zero = bytes.indexOf(0);
    return byteString(zero < 0 ? bytes : bytes.subarray(0, zero));
  };
  const octal = (o, n) => parseInt(field(o, n).trim() || '0', 8);
  const base = byteText(at.endsWith('/') ? at : `${at}/`);
  let p = 0, files = 0, bytes = 0;
  let longName = null, longLink = null;
  while (p + 512 <= tar.length) {
    if (tar[p] === 0) break;
    let name = field(p, 100);
    const mode = octal(p + 100, 8);
    const size = octal(p + 124, 12);
    const type = String.fromCharCode(tar[p + 156] || 48);
    let link = field(p + 157, 100);
    const prefix = field(p + 345, 155);
    if (prefix && field(p + 257, 6) === 'ustar') name = `${prefix}/${name}`;
    const data = p + 512;
    const next = data + Math.ceil(size / 512) * 512;
    if (type === 'L') { longName = field(data, size); p = next; continue; }
    if (type === 'K') { longLink = field(data, size); p = next; continue; }
    if (type === 'x') {
      for (const rec of byteString(tar.subarray(data, data + size)).split('\n')) {
        const m = /^\d+ (path|linkpath)=(.*)$/s.exec(rec);
        if (m && m[1] === 'path') longName = m[2];
        if (m && m[1] === 'linkpath') longLink = m[2];
      }
      p = next;
      continue;
    }
    if (longName !== null) { name = longName; longName = null; }
    if (longLink !== null) { link = longLink; longLink = null; }
    const path = base + name.replace(/^\.?\/+/, '').replace(/\/$/, '');
    if (type === '5') { if (path !== base) fs.mkdirSync(stringBytes(path), { recursive: true, mode: mode || 0o755 }); }
    else if (type === '2') {
      const dir = path.slice(0, path.lastIndexOf('/')) || '/';
      fs.mkdirSync(stringBytes(dir), { recursive: true });
      try { fs.unlinkSync(stringBytes(path)); } catch {}
      fs.symlinkSync(stringBytes(link), stringBytes(path));
    } else if (type === '0' || type === '7') {
      fs.addFile(stringBytes(path), tar.subarray(data, data + size), mode & 0o7777);
      files++;
      bytes += size;
    } else if (type === '1') {
      fs.linkSync(stringBytes(base + link.replace(/^\.?\/+/, '')), stringBytes(path));
    }
    p = next;
  }
  return { files, bytes };
}
