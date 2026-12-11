// This file is a part of Julia. License is MIT: https://julialang.org/license

import assert from 'node:assert/strict';
import { E, PipeEnd } from '../kernel.mjs';

let notifications = 0;
const kernel = { notify() { notifications++; } };
const [reader, writer] = PipeEnd.pair(kernel, false);
const empty = new Uint8Array();
assert.equal(writer.write(empty), 0);
assert.equal(writer.write(empty, true), 0);
assert.equal(reader.nread(), 0);
assert.equal(notifications, 0);

const data = Uint8Array.of(42);
assert.equal(writer.write(data), 1);
assert.equal(reader.read(data), 1);
assert.equal(data[0], 42);
assert.equal(writer.write(new Uint8Array(1024 * 1024)), reader.nread());
assert.ok(reader.nread() > 0);
assert.equal(writer.write(data), -E.AGAIN);
assert.equal(writer.write(empty), 0);
