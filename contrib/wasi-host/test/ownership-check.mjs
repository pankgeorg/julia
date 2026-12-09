// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { Kernel, Memory } from '../kernel.mjs';
import { MemFS } from '../memfs.mjs';
import { nodeSystem } from '../node.mjs';
import { uvHost } from '../uv.mjs';
import { webSystem } from '../web.mjs';

const STAT = 31, CHOWN = 33, PATH_EMPTY = 2;
const synthetic = 65534;
const unchanged = 0xffffffff;
const is64 = process.argv[2] === '64';

function check(sys, desc, setOwner, getOwner) {
  const { uid, gid } = sys.identity();
  const kernel = new Kernel();
  const fd = kernel.alloc(desc);
  const memory = new WebAssembly.Memory({ initial: 1 });
  const mem = new Memory(is64, () => memory);
  const host = uvHost({ mem, kernel, sys, is64 });
  const pathSize = 8 + 2 * mem.S;
  const res = 128;
  mem.setI32(0, fd);
  mem.setU32(4, PATH_EMPTY);
  function guestOwner() {
    assert.equal(host.imports.io(STAT, 0, pathSize, res, 96, 0n), 0);
    return [mem.u32(res + 60), mem.u32(res + 64)];
  }
  function chown([user, group]) {
    mem.setU32(pathSize, user);
    mem.setU32(pathSize + 4, group);
    assert.equal(host.imports.io(CHOWN, 0, pathSize + 8, 0, 0, 0n), 0);
  }
  try {
    setOwner(uid, gid);
    const own = guestOwner();
    assert.deepEqual(own, [synthetic, synthetic]);
    setOwner(synthetic, synthetic);
    const foreign = guestOwner();
    assert.deepEqual(foreign, [uid, gid]);
    chown(own);
    assert.deepEqual(getOwner(), [uid, gid]);
    chown([foreign[0], unchanged]);
    assert.deepEqual(getOwner(), [synthetic, gid]);
    chown(foreign);
    assert.deepEqual(getOwner(), [synthetic, synthetic]);
    assert.deepEqual(guestOwner(), foreign);
  } finally {
    host.dispose();
    kernel.close(fd);
    sys.dispose();
  }
}

// Supplying foreign metadata and recording fchown avoids requiring root.
{
  const sys = nodeSystem();
  const desc = sys.preopen(new Kernel(), process.cwd());
  const stat = desc.stat();
  let owner;
  const setOwner = (uid, gid) => { owner = [uid, gid]; };
  sys.identity = () => ({ uid: 1000, gid: 1001 });
  desc.stat = () => ({ ...stat, uid: BigInt(owner[0]), gid: BigInt(owner[1]) });
  sys.fs = { ...sys.fs, fchownSync(fd, uid, gid) {
    assert.equal(fd, desc.nfd);
    setOwner(uid === -1 ? owner[0] : uid, gid === -1 ? owner[1] : gid);
  } };
  check(sys, desc, setOwner, () => owner);
  console.log('ok system owner and foreign owner round-trip separately');
}

{
  const fs = new MemFS();
  const sys = webSystem({ fs });
  const desc = sys.preopen(new Kernel(), '/');
  check(sys, desc, (uid, gid) => fs.fchownSync(desc.nfd, uid, gid), () => {
    const { uid, gid } = fs.fstatSync(desc.nfd);
    return [uid, gid];
  });
  console.log('ok browser owner and foreign owner round-trip separately');
}
