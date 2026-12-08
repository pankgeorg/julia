// This file is a part of Julia. License is MIT: https://julialang.org/license

// Name resolution of web.mjs against inet_pton's reading of numeric
// addresses (node:net isIP): a numeric address resolves to itself, anything
// else but "localhost" fails with EAI_FAIL, and nothing throws.
//   node dns-check.mjs
import { isIP } from 'node:net';
import { webSystem } from '../../web.mjs';
import { MemFS } from '../../memfs.mjs';

const EAI_FAIL = -1003;
const sys = webSystem({ fs: new MemFS({ uid: 0, gid: 0 }), stdout: () => {}, stderr: () => {} });
const resolve = (node) => new Promise((done, fail) => {
  try { sys.getaddrinfo({ node, service: null, flags: 0, family: 0, socktype: 1 }, done); } catch (e) { fail(e); }
});
const names = [
  '127.0.0.1', '0.0.0.0', '255.255.255.255', '256.1.1.1', '1.2.3.999', '1.2.3', '1.2.3.4.5', '01.2.3.4',
  '1.2.3.-4', ' 1.2.3.4', '1.2.3.4 ',
  '::', '::1', '1::', '1:2:3:4:5:6:7:8', '1:2:3:4:5:6:7::', '::2:3:4:5:6:7:8', '1:2:3:4:5:6:7:8:9',
  '1:2:3:4:5:6:7', '1:2:3', ':::', '1::2::3', ':1::2', '1::2:', 'g::1', '12345::1', '1:2:3:4:5:6:7:8::',
  '::ffff:1.2.3.4', '::ffff:1.2.3.256', '1.2.3.4::', '::1.2.3.4:5', '64:ff9b::192.0.2.33',
  '1:2:3:4:5:6:1.2.3.4', '1:2:3:4:5:6:7:1.2.3.4', 'fe80::1%eth0', 'fe80::1%', 'fe80::1%a b', 'FE80::ABCD',
  'example.org', 'a:b', 'localhost', '',
];
let bad = 0;
for (const name of names) {
  let r;
  try { r = await resolve(name); } catch (e) { r = `threw ${e}`; }
  const expect = name === 'localhost' || name === '' ? 'local' : isIP(name) ? 'numeric' : 'name';
  const got = typeof r === 'string' ? r : r === EAI_FAIL ? 'name'
    : r.entries?.length && r.entries.every((e) => e.addr.address === name) ? 'numeric' : r.entries?.length ? 'local' : `code ${r}`;
  const ok = got === expect;
  if (!ok) bad++;
  console.log(`${ok ? 'ok  ' : 'FAIL'} ${JSON.stringify(name).padEnd(26)} ${got}${ok ? '' : ` (expected ${expect})`}`);
}
sys.dispose();
console.log(bad === 0 ? 'dns check: ok' : `dns check: ${bad} FAILED`);
process.exitCode = bad === 0 ? 0 : 1;
