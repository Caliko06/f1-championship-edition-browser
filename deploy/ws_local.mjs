// What workerd gives worker.mjs's room and Node does not: WebSocketPair, a Response with status 101, and a Durable
// Object namespace. deploy/dev_server.mjs installs these so an HTTP upgrade to /room runs through worker.mjs's own
// routing and its RoomObject class, then carries the frames over the real TCP socket (RFC 6455, server side).

import { createHash } from "node:crypto";

class Side {
  constructor() { this.listeners = { message: [], close: [], error: [] }; this.peer = null; this.out = null; this.pending = []; this.pendingClose = null; }
  accept() {}
  addEventListener(type, fn) { this.listeners[type]?.push(fn); }
  emit(type, event) { for (const fn of this.listeners[type] || []) fn(event); }
  send(data) {
    if (this.out) this.out.send(data);
    else this.pending.push(data);
  }
  close(code, reason) {
    if (this.out) this.out.close(code, reason);
    else this.pendingClose = { code, reason };
  }
}

export function installWorkerdShims() {
  globalThis.WebSocketPair = class {
    constructor() {
      const client = new Side(), server = new Side();
      client.server = server;
      this[0] = client;
      this[1] = server;
    }
  };
  const NodeResponse = globalThis.Response;
  globalThis.Response = class extends NodeResponse {
    constructor(body, init = {}) {
      if (init.status !== 101) { super(body, init); return; }
      super(null, { status: 200 });
      Object.defineProperty(this, "status", { value: 101 });
      this.webSocket = init.webSocket;
    }
  };
}

// state.storage for dev: the get/put/delete subset worker.mjs uses (put takes an entries object, delete a key list),
// in memory, so /names works locally exactly as on Cloudflare but a dev-server restart forgets every name.
function memoryStorage() {
  const rows = new Map();
  return {
    get: async (key) => rows.get(key),
    put: async (entries) => { for (const [key, value] of Object.entries(entries)) rows.set(key, structuredClone(value)); },
    delete: async (keys) => keys.reduce((n, key) => n + rows.delete(key), 0),
  };
}

// env.ROOM for dev: one instance per name, as Durable Objects are.
export function durableNamespace(Class, env) {
  const live = new Map();
  return {
    idFromName: (name) => name,
    get: (id) => {
      if (!live.has(id)) live.set(id, new Class({ id, storage: memoryStorage() }, env));
      return live.get(id);
    },
  };
}

// Finish an upgrade the Worker answered with 101: handshake, then frames both ways between the socket and the pair.
export function bridge(req, socket, head, client) {
  const key = req.headers["sec-websocket-key"] || "";
  const accept = createHash("sha1").update(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").digest("base64");
  socket.setNoDelay(true);
  socket.write(`HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ${accept}\r\n\r\n`);
  const server = client.server;
  let closed = false;
  const write = (opcode, payload) => {
    if (closed) return;
    const n = payload.length;
    const head = n < 126 ? Buffer.from([0x80 | opcode, n])
      : n < 65536 ? Buffer.from([0x80 | opcode, 126, n >> 8, n & 255])
      : Buffer.concat([Buffer.from([0x80 | opcode, 127]), (() => { const b = Buffer.alloc(8); b.writeBigUInt64BE(BigInt(n)); return b; })()]);
    socket.write(Buffer.concat([head, Buffer.from(payload)]));
  };
  const finish = () => { if (closed) return; closed = true; socket.destroy(); server.emit("close", {}); };
  server.out = {
    send: (data) => {
      if (closed) throw new Error("WebSocket is closed");
      write(typeof data === "string" ? 1 : 2, typeof data === "string" ? Buffer.from(data) : new Uint8Array(data));
    },
    close: () => { write(8, Buffer.alloc(0)); finish(); },
  };
  while (server.pending.length) server.out.send(server.pending.shift());
  if (server.pendingClose) server.out.close(server.pendingClose.code, server.pendingClose.reason);
  let buf = head && head.length ? Buffer.from(head) : Buffer.alloc(0), message = [], msgOpcode = 0, msgBytes = 0;
  socket.on("data", (chunk) => {
    buf = Buffer.concat([buf, chunk]);
    for (;;) {
      if (buf.length < 2) return;
      const fin = buf[0] & 0x80, opcode = buf[0] & 15, masked = buf[1] & 0x80;
      let n = buf[1] & 127, at = 2;
      if (n === 126) { if (buf.length < 4) return; n = buf.readUInt16BE(2); at = 4; }
      else if (n === 127) { if (buf.length < 10) return; n = Number(buf.readBigUInt64BE(2)); at = 10; }
      if (n > 16 << 20) return finish();
      if (buf.length < at + (masked ? 4 : 0) + n) return;
      const mask = masked ? buf.subarray(at, at + 4) : null;
      at += masked ? 4 : 0;
      const data = Buffer.from(buf.subarray(at, at + n));
      if (mask) for (let i = 0; i < n; i++) data[i] ^= mask[i & 3];
      buf = buf.subarray(at + n);
      if (opcode === 8) return finish();
      if (opcode === 9) { write(10, data); continue; }
      if (opcode === 10) continue;
      if (opcode === 0) {
        if (!msgOpcode) return finish();
      } else if (opcode === 1 || opcode === 2) {
        if (msgOpcode) return finish();
        msgOpcode = opcode;
      } else {
        return finish();
      }
      msgBytes += data.length;
      if (msgBytes > 16 << 20) return finish();
      message.push(data);
      if (!fin) continue;
      const whole = Buffer.concat(message);
      const finalOp = msgOpcode;
      message = [];
      msgOpcode = 0;
      msgBytes = 0;
      const ab = whole.buffer.slice(whole.byteOffset, whole.byteOffset + whole.length);
      server.emit("message", { data: finalOp === 1 ? whole.toString() : ab });
    }
  });
  socket.on("end", finish);
  socket.on("close", finish);
  socket.on("error", () => { server.emit("error", {}); finish(); });
}
