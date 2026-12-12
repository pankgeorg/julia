// This file is a part of Julia. License is MIT: https://julialang.org/license

import { Desc, E, FT, KIND, POLL } from './kernel.mjs';

// The result of a command is immediate. A descriptor reports readiness for
// operations that would otherwise block. Counts and descriptors are biased by
// two because the libuv transport reserves one for pending synchronous calls.
export const HTTP_IO = 44;
const CMD = { PROBE: 0, OPEN: 1, HEAD: 2, READ: 3, WRITE: 4, ABORT: 5 };
const HTTP_V1 = 0x485401;
const MAX_HEAD = 64 * 1024;
const CHUNK = 64 * 1024;
const IDLE_MS = 20_000;

// Strings are length-prefixed UTF-8. A header list fills the rest of the record.
const encoder = new TextEncoder(), decoder = new TextDecoder('utf-8', { fatal: true });
function fields(bytes, offset) {
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const strings = [];
  while (offset < bytes.length) {
    const len = view.getUint32(offset, true);
    offset += 4;
    if (len > bytes.length - offset) throw new RangeError('truncated HTTP field');
    strings.push(decoder.decode(bytes.subarray(offset, offset + len)));
    offset += len;
  }
  return strings;
}

function responseHead(response) {
  const encoded = [response.url, response.statusText, ...[...response.headers].flat()]
    .map((field) => encoder.encode(field));
  const length = encoded.reduce((n, field) => n + 4 + field.length, 8);
  if (length > MAX_HEAD) throw new RangeError('HTTP response headers too large');
  const bytes = new Uint8Array(length);
  const view = new DataView(bytes.buffer);
  view.setUint32(0, response.status, true);
  // Cross-origin filtering can hide a Content-Encoding that Fetch has decoded.
  const encoding = response.headers.get('content-encoding');
  const rawLength = encoding === 'identity' || (response.type === 'basic' && encoding === null);
  view.setUint32(4, Number(rawLength), true);
  let offset = 8;
  for (const field of encoded) {
    view.setUint32(offset, field.length, true);
    bytes.set(field, offset + 4);
    offset += 4 + field.length;
  }
  return bytes;
}

class HTTPRequest extends Desc {
  constructor(kernel, fetch, url, method, headers, upload, timeout) {
    super(KIND.PIPE, FT.STREAM);
    this.kernel = kernel;
    this.controller = new AbortController();
    this.reader = null;
    this.head = null;
    this.chunk = null;
    this.pull = null;
    this.uploadEnded = !upload;
    this.reading = false;
    this.done = false;
    this.error = 0;
    this.idle = null;
    this.timer = null;

    const init = { method, headers, credentials: 'omit', referrerPolicy: 'no-referrer', cache: 'no-store',
      signal: this.controller.signal };
    if (upload) {
      init.duplex = 'half';
      init.body = new ReadableStream({
        pull: (controller) => new Promise((resume) => {
          if (this.uploadEnded) {
            controller.close();
            return resume();
          }
          this.pull = { controller, resume };
          this.kernel.notify();
        }),
        cancel: () => this.endUpload(),
      }, { highWaterMark: 0 });
    }
    if (Number.isFinite(timeout)) this.deadline(performance.now() + timeout * 1000);
    this.receive(fetch, url, init);
  }

  deadline(when) {
    const left = when - performance.now();
    this.timer = setTimeout(() => {
      if (performance.now() >= when) this.fail(E.TIMEDOUT);
      else this.deadline(when);
    }, Math.min(0x7fffffff, Math.max(0, Math.ceil(left))));
  }

  async receive(fetch, url, init) {
    this.startIdle();
    try {
      const response = await fetch(url, init);
      if (this.error) return;
      this.head = responseHead(response);
      this.reader = response.body?.getReader() ?? null;
      this.pull?.controller.close();
      this.endUpload();
      if (this.reader === null) this.finish();
      this.kernel.notify();
    } catch (error) {
      this.fail(error instanceof RangeError ? E.OVERFLOW : E.CONNREFUSED);
    } finally {
      clearTimeout(this.idle);
    }
  }

  startIdle() {
    clearTimeout(this.idle);
    this.idle = setTimeout(() => this.fail(E.TIMEDOUT), IDLE_MS);
  }

  finish() {
    this.done = true;
    clearTimeout(this.timer);
  }

  completePull() {
    this.pull?.resume();
    this.pull = null;
  }

  endUpload() {
    this.uploadEnded = true;
    this.completePull();
    this.kernel.notify();
  }

  fail(error) {
    if (this.error || this.done) return;
    this.error = error;
    this.head = this.chunk = null;
    this.finish();
    clearTimeout(this.idle);
    this.controller.abort();
    if (this.pull) this.pull.controller.error(this.controller.signal.reason);
    this.endUpload();
  }

  release() { this.fail(E.CANCELED); }

  poll() {
    if (this.error) return POLL.IN | POLL.OUT;
    return (this.head || this.chunk || this.done ? POLL.IN : 0) |
      (this.pull || this.uploadEnded ? POLL.OUT : 0);
  }

  metadata(mem, res, cap) {
    if (this.error) return -this.error;
    if (this.head === null) return -E.AGAIN;
    const size = this.head.length;
    if (cap === 0) return size;
    if (cap < size) return -E.NOBUFS;
    mem.bytes(res, size).set(this.head);
    this.head = null;
    return size;
  }

  async readChunk() {
    this.reading = true;
    this.startIdle();
    try {
      let result;
      do { result = await this.reader.read(); } while (!result.done && result.value.length === 0 && !this.error);
      const { done, value } = result;
      if (this.error) return;
      if (done) this.finish();
      else this.chunk = value;
      this.kernel.notify();
    } catch {
      this.fail(E.IO);
    } finally {
      this.reading = false;
      clearTimeout(this.idle);
    }
  }

  body(mem, res, cap) {
    if (this.error) return -this.error;
    if (this.done) return 2;
    if (this.chunk === null) {
      if (this.reader !== null && !this.reading) this.readChunk();
      return -E.AGAIN;
    }
    const count = Math.min(cap, this.chunk.length, CHUNK);
    mem.bytes(res, count).set(this.chunk.subarray(0, count));
    this.chunk = count === this.chunk.length ? null : this.chunk.subarray(count);
    return count + 2;
  }

  upload(bytes) {
    if (this.error) return -this.error;
    if (this.uploadEnded) return -E.PIPE;
    if (this.pull === null) return -E.AGAIN;
    const { controller } = this.pull;
    this.startIdle();
    if (bytes.length === 0) {
      controller.close();
      this.endUpload();
    } else {
      controller.enqueue(bytes.slice());
      this.completePull();
    }
    return 0;
  }
}

export function httpHost(kernel, mem, fetch) {
  return (req, length, res, cap) => {
    if (length < 4) return -E.INVAL;
    try {
      const bytes = mem.bytes(req, length);
      const view = new DataView(bytes.buffer, bytes.byteOffset, length);
      const cmd = view.getUint32(0, true);
      if (cmd === CMD.PROBE) return HTTP_V1;
      if (cmd === CMD.OPEN) {
        if (length < 16 || length > MAX_HEAD) return -E.INVAL;
        const upload = view.getUint32(4, true) !== 0;
        const timeout = view.getFloat64(8, true);
        const [method, target, ...pairs] = fields(bytes, 16);
        const url = new URL(target);
        if (url.protocol !== 'http:' && url.protocol !== 'https:') return -E.PROTONOSUPPORT;
        if (!method || !(timeout >= 0) || pairs.length % 2 !== 0 || url.username || url.password) return -E.INVAL;
        const headers = new Headers();
        for (let i = 0; i < pairs.length; i += 2) headers.append(pairs[i], pairs[i + 1]);
        return kernel.alloc(new HTTPRequest(kernel, fetch, url, method, headers, upload, timeout)) + 2;
      }
      if (length < 8) return -E.INVAL;
      const request = kernel.get(view.getInt32(4, true));
      if (!(request instanceof HTTPRequest)) return -E.BADF;
      switch (cmd) {
        case CMD.HEAD: return request.metadata(mem, res, cap);
        case CMD.READ: return cap === 0 ? -E.INVAL : request.body(mem, res, cap);
        case CMD.WRITE: return length > 8 + CHUNK ? -E.INVAL : request.upload(bytes.subarray(8));
        case CMD.ABORT: request.fail(E.CANCELED); return 0;
        default: return -E.INVAL;
      }
    } catch {
      return -E.INVAL;
    }
  };
}
