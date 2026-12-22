// One protocol, two servers: web/serve.py (local + the Air) and deploy/worker.mjs (production, run here through
// deploy/dev_server.mjs). Both start on a temporary fixture, every scenario runs against each over real HTTP and
// WebSocket, and the normalized observations must be identical. The Worker is the reference: it is what players hit.
//
//   node tools/protocol_conformance.mjs            # exit 1 on any divergence, one line per scenario
//
// Covers: static + Range, brotli grid chunks (.brc), precompressed .br siblings + immutable f1ce*.wasm?v=, methods, /rooms, /rooms/claim (+release, renew, TTL token), /__admit lock (409),
// /room binary relay (HELLO/WELCOME/MEMBERS/PACKET/SYNACK/REJECT, info), F_SIGNAL relay + caps, F_PRESENCE Ready gating
// (+ trailing presence bytes), F_PING/F_PONG, /rooms/stream (+players), /names/claim + /names/check (via the serve.py proxy), /practice ghost relay (t/seq/pitch/roll, token bucket).

import { spawn } from "node:child_process";
import { createHash } from "node:crypto";
import { brotliCompressSync } from "node:zlib";
import { mkdtemp, mkdir, rm, writeFile } from "node:fs/promises";
import { request } from "node:http";
import { createServer } from "node:net";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { isDeepStrictEqual, parseArgs } from "node:util";

const suiteStart = performance.now();
const { values: cli, positionals } = parseArgs({
  options: {
    quiet: { type: "boolean", short: "q", default: false },
  },
  allowPositionals: true,
});
const quiet = cli.quiet;

const ROOT = new URL("..", import.meta.url).pathname;
const ROOM_MAGIC = 0x45433146, F_HELLO = 1, F_WELCOME = 2, F_REJECT = 3, F_MEMBERS = 4, F_PACKET = 5, F_READY = 6, F_START = 7;
const F_SIGNAL = 8, F_PRESENCE = 9, F_PING = 10, F_PONG = 11;
// Both servers run with a short Ready countdown (F1CE_READY_*), so the Ready -> F_START flow takes well under a second.
const COUNTDOWN_MS = 120, ALL_READY_MS = 35;

const freePort = () => new Promise((ok, fail) => {
  const s = createServer().listen(0, "127.0.0.1", () => { const { port } = s.address(); s.close(() => ok(port)); });
  s.on("error", fail);
});
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

async function waitUp(base, child, label) {
  for (let i = 0; i < 300; i++) {
    if (child.exitCode !== null) throw new Error(`${label} exited ${child.exitCode}`);
    try { await fetch(base + "/rooms"); return; } catch { await sleep(15); }
  }
  throw new Error(`${label} did not start`);
}

// ---- HTTP helpers: raw node:http so 101/409/426 on an upgrade request are observable as plain statuses.
function http(base, path, { method = "GET", headers = {}, body } = {}) {
  return new Promise((ok, fail) => {
    const len = body === undefined ? {} : { "content-length": String(Buffer.byteLength(body)) }; // browsers never chunk
    const req = request(base + path, { method, agent: false, headers: { connection: "close", ...len, ...headers } }, (res) => {
      const chunks = [];
      res.on("data", (c) => chunks.push(c));
      res.on("end", () => ok({ status: res.statusCode, headers: res.headers, body: Buffer.concat(chunks) }));
    });
    req.on("upgrade", (res, socket) => { socket.destroy(); ok({ status: res.statusCode, headers: res.headers, body: Buffer.alloc(0) }); });
    req.on("error", fail);
    if (body !== undefined) req.write(body);
    req.end();
  });
}
const upgradeStatus = async (base, path) => (await http(base, path, {
  headers: { connection: "Upgrade", upgrade: "websocket", "sec-websocket-version": "13", "sec-websocket-key": "dGhlIHNhbXBsZSBub25jZQ==" },
})).status;
const json = async (base, path, init) => {
  const r = await http(base, path, init);
  let parsed = null;
  try { parsed = JSON.parse(r.body.toString()); } catch { /* text body: status is the observation */ }
  return { status: r.status, json: parsed };
};
const post = (base, path, obj, method = "POST") => json(base, path, {
  method, headers: { "content-type": "application/json" }, body: typeof obj === "string" ? obj : JSON.stringify(obj),
});

// ---- WebSocket client with an awaitable inbox.
async function ws(base, path) {
  const sock = new WebSocket(base.replace("http", "ws") + path);
  sock.binaryType = "arraybuffer";
  const inbox = [], waiters = [];
  sock.onmessage = (ev) => {
    const msg = typeof ev.data === "string" ? ev.data : new Uint8Array(ev.data);
    const w = waiters.shift();
    if (w) w(msg); else inbox.push(msg);
  };
  let closed = false;
  sock.onclose = () => { closed = true; for (const w of waiters.splice(0)) w(null); };
  await new Promise((ok, fail) => { sock.onopen = ok; sock.onerror = () => fail(new Error(`ws ${path} failed`)); });
  return {
    send: (m) => sock.send(m),
    next: (ms = 1500) => inbox.length ? Promise.resolve(inbox.shift())
      : closed ? Promise.resolve(null)
      : new Promise((ok) => { const t = setTimeout(() => { waiters.splice(waiters.indexOf(f), 1); ok("timeout"); }, ms); const f = (m) => { clearTimeout(t); ok(m); }; waiters.push(f); }),
    // Drain up to a total window `ms` from call start (never extending the window on each received frame).
    drain: async (ms = 25) => {
      const got = [], deadline = Date.now() + ms;
      for (;;) {
        if (inbox.length) { got.push(inbox.shift()); continue; }
        if (closed) return got;
        const rem = deadline - Date.now();
        if (rem <= 0) return got;
        const m = await new Promise((ok) => {
          const f = (x) => { clearTimeout(t); ok(x); };
          const t = setTimeout(() => { const i = waiters.indexOf(f); if (i >= 0) waiters.splice(i, 1); ok(undefined); }, rem);
          waiters.push(f);
        });
        if (m === undefined || m === null) return got;
        got.push(m);
      }
    },
    get closed() { return closed; },
    closeNow: () => sock.close(),
    close: () => { sock.close(); return sleep(10); },
  };
}

// ---- Room frames (runtime/hle_net.cpp wire format).
const frame = (type, body = new Uint8Array(0)) => {
  const out = new Uint8Array(5 + body.length);
  new DataView(out.buffer).setUint32(0, body.length + 1, true);
  out[4] = type; out.set(body, 5);
  return out;
};
// Legacy 56-byte HELLO, or the 65-byte one (u64 nonce at 56, flags at 64: bit 0 = host) when opts are given.
const hello = (name, version = 1, opts = null) => {
  const b = new Uint8Array(opts ? 65 : 56), v = new DataView(b.buffer);
  v.setUint32(0, ROOM_MAGIC, true); v.setUint32(4, version, true);
  b.set(new TextEncoder().encode(name).subarray(0, 16), 8);
  if (opts) { v.setBigUint64(56, BigInt(opts.nonce || 0), true); b[64] = opts.host ? 1 : 0; }
  return frame(F_HELLO, b);
};
const packet = (dst, kind, extra = [1, 2, 3, 4]) => {
  const b = new Uint8Array(9 + extra.length), v = new DataView(b.buffer);
  v.setUint32(0, 0xdeadbeef, true); v.setUint32(4, dst >>> 0, true); b[8] = kind; b.set(extra, 9);
  return frame(F_PACKET, b);
};
const decode = (m) => {
  if (!(m instanceof Uint8Array)) return m;
  const v = new DataView(m.buffer, m.byteOffset), type = m[4], body = m.subarray(5);
  const bv = new DataView(body.buffer, body.byteOffset, body.length);
  if (type === F_WELCOME) return { type: "welcome", addr: bv.getUint32(0, true).toString(16) };
  if (type === F_REJECT) return { type: "reject", why: new TextDecoder().decode(body).replace(/\0+$/, "") };
  if (type === F_MEMBERS) {
    const n = bv.getUint32(0, true), names = [], addrs = [];
    for (let i = 0; i < n; i++) {
      addrs.push(bv.getUint32(4 + 20 * i, true) & 255);
      names.push(new TextDecoder().decode(body.subarray(8 + 20 * i, 24 + 20 * i)).replace(/\0+$/, ""));
    }
    return { type: "members", n, names, addrs };
  }
  if (type === F_READY) {
    const rem = bv.getUint32(0, true), n = bv.getUint32(4, true), ready = [];
    for (let i = 0; i < n; i++) ready.push(body[8 + 5 * i + 4]);
    const presence = [...body.subarray(8 + 5 * n)];   // trailing, one byte per member
    const phase = rem === 0 ? "idle" : rem <= ALL_READY_MS ? "all" : rem <= COUNTDOWN_MS ? "countdown" : rem <= 20_000 ? "held" : `?${rem}`;
    return { type: "ready", phase, ready, presence };
  }
  if (type === F_START) return { type: "start" };
  if (type === F_SIGNAL) return { type: "signal", src: bv.getUint32(0, true) & 255, kind: body[4], len: body.length - 5, head: Buffer.from(body.subarray(5, 9)).toString("hex") };
  if (type === F_PONG) return { type: "pong", hex: Buffer.from(body).toString("hex") };
  if (type === F_PACKET) return { type: "packet", hex: Buffer.from(body).toString("hex") };
  return { type: `?${type}`, len: v.getUint32(0, true) };
};
const pickActive = (a) => a && { id: a.id, kind: a.kind, track: a.track, online: a.online, max: a.max, pending: a.pending, locked: a.locked };
const stream = (m) => { const o = JSON.parse(m); return { type: o.type, locked: o.locked, active: pickActive(o.active), rooms: o.rooms }; };

// ---- Scenarios. Each returns a plain observation; servers must agree on every one.
const S = {};

S.static_whole = async (b) => {
  const r = await http(b, "/blob.bin");
  return { status: r.status, len: r.body.length, coop: r.headers["cross-origin-opener-policy"], coep: r.headers["cross-origin-embedder-policy"], nosniff: r.headers["x-content-type-options"], ranges: r.headers["accept-ranges"] };
};
S.head_ignores_range = async (b) => {
  const r = await http(b, "/blob.bin", { method: "HEAD", headers: { range: "bytes=0-9" } });
  return { status: r.status, len: r.headers["content-length"], cr: r.headers["content-range"] || null, body: r.body.length };
};
S.zero_suffix_416 = async (b) => {
  const r = await http(b, "/empty.bin", { headers: { range: "bytes=-5" } });
  return { status: r.status, cr: r.headers["content-range"] || null, body: r.body.length };
};
for (const [name, range] of Object.entries({ first10: "bytes=0-9", suffix5: "bytes=-5", open: "bytes=1000-", past_end: "bytes=4096-", garbage: "bytes=abc", reversed: "bytes=9-2", clamp: "bytes=4090-99999" })) {
  S[`range_${name}`] = async (b) => {
    const r = await http(b, "/blob.bin", { headers: { range } });
    return { status: r.status, len: r.body.length, cr: r.headers["content-range"] || null, head: r.body.subarray(0, 4).toString("hex"), coep: r.headers["cross-origin-embedder-policy"] };
  };
}
// Brotli grid chunk (tools/stage_brc.py): the stored bytes, whole, Content-Encoding br, a Range ignored; 404 when absent.
for (const [name, range] of Object.entries({ get: null, ranged: "bytes=0-9" })) {
  S[`brc_${name}`] = async (b) => {
    const r = await http(b, "/PS3_GAME/USRDIR/x.bin.brc/0", { headers: range ? { range } : {} });
    return { status: r.status, enc: r.headers["content-encoding"] || null, type: r.headers["content-type"], len: r.body.length,
      sha: createHash("sha256").update(r.body).digest("hex").slice(0, 16), cr: r.headers["content-range"] || null,
      coep: r.headers["cross-origin-embedder-policy"] };
  };
}
// f1ce*.wasm?v=<hex stamp>: immutable (V8 wasm code cache), the brotli sibling to a br client, COOP/COEP; the bare URL,
// a "+dirty" stamp and other files with ?v= keep revalidating (worker no-cache, serve.py no-store: never immutable).
const cacheOf = (r) => { const cc = r.headers["cache-control"] || ""; return /immutable/.test(cc) ? cc : { immutable: false, revalidates: /no-cache|no-store/.test(cc) }; };
S.wasm_versioned = async (b) => {
  const look = async (path, headers = {}) => {
    const r = await http(b, path, { headers });
    return { status: r.status, cache: cacheOf(r), enc: r.headers["content-encoding"] || null, type: r.headers["content-type"],
      vary: r.headers.vary || null, coop: r.headers["cross-origin-opener-policy"], coep: r.headers["cross-origin-embedder-policy"],
      cr: r.headers["content-range"] || null, sha: createHash("sha256").update(r.body).digest("hex").slice(0, 16) };
  };
  const br = { "accept-encoding": "gzip, deflate, br, zstd" };
  return {
    versionedBr: await look("/f1ce.wasm?v=0123456789ab", br),
    versionedPlain: await look("/f1ce.wasm?v=0123456789ab"),
    versionedRange: await look("/f1ce.wasm?v=0123456789ab", { ...br, range: "bytes=0-99" }),
    bare: await look("/f1ce.wasm", br),
    dirty: await look("/f1ce.wasm?v=0123456789ab%2Bdirty", br),
    short: await look("/f1ce.wasm?v=abc", br),
    notWasm: await look("/blob.bin?v=0123456789ab"),
    seedBr: await look("/shader_seed.bin", br),
  };
};
S.brc_missing = async (b) => ({ chunk: (await http(b, "/PS3_GAME/USRDIR/x.bin.brc/1")).status, file: (await http(b, "/PS3_GAME/USRDIR/nope.brc/0")).status });
S.static_missing = async (b) => ({ status: (await http(b, "/nope.bin")).status });
S.options = async (b) => { const r = await http(b, "/", { method: "OPTIONS" }); return { status: r.status, allow: r.headers.allow }; };
S.put_refused = async (b) => ({ status: (await http(b, "/blob.bin", { method: "PUT", body: "x" })).status });
S.rooms_empty = async (b) => (await json(b, "/rooms")).json;
S.non_ws = async (b) => ({
  stream: (await http(b, "/rooms/stream")).status, room: (await http(b, "/room")).status,
  roomNamed: (await http(b, "/room/gp-monza")).status, practice: (await http(b, "/practice/monza")).status,
});
S.bad_ids = async (b) => ({
  roomUpper: await upgradeStatus(b, "/room/Monza"), roomLong: await upgradeStatus(b, `/room/${"a".repeat(33)}`),
  roomDot: await upgradeStatus(b, "/room/a.b"), roomInfoBad: (await http(b, "/room/A!/info")).status,
  pracUpper: await upgradeStatus(b, "/practice/Monza"), pracInfoBad: (await http(b, "/practice/a.b/info")).status,
});

S.claim_lifecycle = async (b) => {
  const out = {};
  const a = await post(b, "/rooms/claim", { track: "monza" });
  out.first = { status: a.status, claimed: a.json.claimed, hasToken: typeof a.json.token === "string" && a.json.token.length > 0, active: pickActive(a.json.active) };
  const second = await post(b, "/rooms/claim", { kind: "prac", track: "suzuka" });
  out.second = { claimed: second.json.claimed, token: second.json.token ?? null, active: pickActive(second.json.active) };
  const renew = await post(b, "/rooms/claim", { track: "monza", renew: true, token: a.json.token });
  out.renew = { claimed: renew.json.claimed, renewed: renew.json.renewed ?? false, sameToken: renew.json.token === a.json.token };
  const stolen = await post(b, "/rooms/claim", { track: "monza", renew: true, token: "nope" });
  out.stolenRenew = { claimed: stolen.json.claimed, renewed: stolen.json.renewed ?? false };
  const wrong = await post(b, "/rooms/claim/release", { token: "nope" });
  out.wrongRelease = { status: wrong.status, active: pickActive(wrong.json.active) };
  out.bareRelease = pickActive((await post(b, "/rooms/claim/release", {})).json.active);
  out.byIdRelease = pickActive((await post(b, "/rooms/claim/release", { id: "gp-monza" })).json.active);
  out.bareDelete = pickActive((await json(b, "/rooms/claim", { method: "DELETE" })).json.active);
  const admitOther = await upgradeStatus(b, "/room/gp-suzuka");
  out.admitOther = admitOther;
  const locked = await json(b, "/room/gp-suzuka", { headers: { connection: "Upgrade", upgrade: "websocket", "sec-websocket-version": "13", "sec-websocket-key": "dGhlIHNhbXBsZSBub25jZQ==" } });
  out.lockedBody = locked.json && { admitted: locked.json.admitted, error: locked.json.error, active: pickActive(locked.json.active) };
  const rel = await post(b, "/rooms/claim/release", { token: a.json.token });
  out.release = { status: rel.status, ok: rel.json.ok, active: rel.json.active };
  const renewExpired = await post(b, "/rooms/claim", { track: "monza", renew: true, token: a.json.token });
  out.renewExpired = { claimed: renewExpired.json.claimed, expired: renewExpired.json.expired ?? false, active: renewExpired.json.active };
  const del = await post(b, "/rooms/claim?track=x", "", "DELETE");
  out.deleteNone = { status: del.status, active: del.json.active };
  out.badJson = (await post(b, "/rooms/claim", "{nope")).status;
  out.badClaim = (await post(b, "/rooms/claim", { track: "Bad Track!" })).status;
  out.badKind = (await post(b, "/rooms/claim", { kind: "career", track: "monza" })).status;
  const fp = await post(b, "/rooms/claim", { id: "fp:monaco" });
  out.fpInferred = pickActive(fp.json.active);
  await post(b, "/rooms/claim/release", { token: fp.json.token });
  out.after = (await json(b, "/rooms")).json;
  return out;
};

S.room_relay = async (b) => {
  const out = {};
  const a = await ws(b, "/room/conf");
  a.send(hello("alice"));
  out.aJoin = [decode(await a.next()), decode(await a.next())];
  const c = await ws(b, "/room/conf");
  c.send(hello("bob"));
  out.cJoin = [decode(await c.next()), decode(await c.next())];
  out.aSeesBob = decode(await a.next());
  out.info = (await json(b, "/room/conf/info")).json;
  out.info = { online: out.info.online, members: out.info.members };
  out.rooms = (await json(b, "/rooms")).json;
  out.rooms.active = pickActive(out.rooms.active);
  a.send(packet(0x0a0d2502, 7));
  out.unicast = decode(await c.next());
  c.send(packet(0xffffffff, 7, [9]));
  out.broadcast = decode(await a.next());
  a.send(packet(0x0a0d2509, 2, [5, 6, 7, 8]));
  out.synToNobody = decode(await a.next());
  a.send(packet(0x0a0d2509, 7));
  out.packetToNobody = (await a.drain()).map(decode);
  a.send(frame(F_PACKET, new Uint8Array(3)));
  out.shortPacket = (await c.drain()).map(decode);
  const bad = await ws(b, "/room/conf");
  bad.send(hello("eve", 2));
  out.badVersion = [decode(await bad.next()), await bad.next()];
  await bad.close();
  await c.close();
  out.aSeesLeave = decode(await a.next());
  await a.close();
  await sleep(25);
  out.roomsAfter = (await json(b, "/rooms")).json;
  return out;
};

S.room_garbage_first = async (b) => {
  const a = await ws(b, "/room/junk");
  a.send(new Uint8Array([1, 2, 3]));
  const got = await a.next();
  await sleep(25);
  return { got: got === null ? "closed" : got, rooms: (await json(b, "/rooms")).json };
};

S.stream = async (b) => {
  const out = {};
  const s = await ws(b, "/rooms/stream");
  out.hello = stream(await s.next());
  s.send(JSON.stringify({ type: "ping" }));
  out.pong = JSON.parse(await s.next()).type;
  const claim = await post(b, "/rooms/claim", { track: "brazil" });
  out.onClaim = stream(await s.next());
  s.send(JSON.stringify({ type: "refresh" }));
  out.refresh = stream(await s.next());
  s.send("not json");
  await post(b, "/rooms/claim/release", { token: claim.json.token });
  out.onRelease = stream(await s.next());
  out.quiet = (await s.drain()).length;
  await s.close();
  return out;
};

S.practice = async (b) => {
  const out = {};
  const p = await ws(b, "/practice/monza?name=Ana");
  const s1 = JSON.parse(await p.next());
  out.firstSession = { ...s1, endsAt: typeof s1.endsAt };
  const q = await ws(b, "/practice/monza?name=Ben");
  const s2 = JSON.parse(await q.next());
  out.secondSession = { ...s2, endsAt: typeof s2.endsAt };
  await p.drain();
  out.info = (await json(b, "/practice/monza/info")).json;
  out.info = { ...out.info, endsAt: typeof out.info.endsAt };
  out.rooms = (await json(b, "/rooms")).json;
  out.rooms.active = pickActive(out.rooms.active);
  p.send(JSON.stringify({ type: "pose", x: 1, y: 2, z: 3, yaw: 0.5, speed: 40, lap: 2, junk: "drop me" }));
  out.pose = JSON.parse(await q.next());
  p.send(JSON.stringify({ type: "pose", x: "nan", y: 2, z: 3 }));
  p.send(JSON.stringify({ type: "chat", text: "hi" }));
  p.send("not json");
  out.filtered = (await q.drain()).length;
  out.lockedRoom = await upgradeStatus(b, "/room/gp-monza");
  await q.close();
  await p.close();
  await sleep(25);
  out.roomsAfter = (await json(b, "/rooms")).json;
  return out;
};

// The default /practice room rotates its env-configured circuit list on a clock and ignores query overrides.
S.practice_rotation = async (b) => {
  const out = {};
  out.infoIdle = (await json(b, "/practice/info?tracks=monaco&rotationMs=1")).json;
  const p = await ws(b, "/practice?tracks=monaco&rotationMs=1");
  const s1 = JSON.parse(await p.next());
  out.first = { ...s1, endsAt: typeof s1.endsAt };
  out.active = pickActive((await json(b, "/rooms")).json.active);
  const s2 = JSON.parse(await p.next(2000));
  out.rotated = { ...s2, endsAt: typeof s2.endsAt };
  const q = await ws(b, "/practice?name=Late");
  JSON.parse(await q.next());
  // Token bucket (30 burst, 25/s): a same-instant flood of 50 relays the burst plus at most a token or two of refill.
  for (let i = 0; i < 50; i++) p.send(JSON.stringify({ type: "pose", x: i, y: 0, z: 0 }));
  const relayed = (await q.drain(80)).filter((m) => JSON.parse(m).type === "pose").length;
  out.rateLimited = relayed >= 30 && relayed <= 33;
  await q.close();
  await p.close();
  await sleep(25);
  out.infoAfter = { ...(await json(b, "/practice/info")).json, endsAt: null };
  return out;
};

// Optional pose fields t/seq/pitch/roll are relayed only when valid; legacy poses stay compact.
S.practice_pose_fields = async (b) => {
  const p = await ws(b, "/practice/spa?name=Ana"), q = await ws(b, "/practice/spa?name=Ben");
  await p.next(); await q.next(); await p.drain();
  const out = {};
  p.send(JSON.stringify({ type: "pose", x: 1, y: 2, z: 3, t: 1733450000123.5, seq: 42, pitch: -0.125, roll: 0.5 }));
  out.full = JSON.parse(await q.next());
  p.send(JSON.stringify({ type: "pose", x: 1, y: 2, z: 3, t: "now", seq: -1, pitch: null, roll: "0.5" }));
  out.invalid = JSON.parse(await q.next());
  p.send(JSON.stringify({ type: "pose", x: 1, y: 2, z: 3, seq: 2.5, t: 0 }));
  out.fractionalSeq = JSON.parse(await q.next());
  p.send(JSON.stringify({ type: "pose", x: 1, y: 2, z: 3 }));
  out.legacyKeys = Object.keys(JSON.parse(await q.next()));
  for (const o of [out.full, out.invalid, out.fractionalSeq]) delete o.id;
  await q.close(); await p.close(); await sleep(25);
  return out;
};

// Joins with no reads; returns the client after its WELCOME + MEMBERS (and what it saw).
const joinRoom = async (b, path, name, opts = null) => {
  const c = await ws(b, path);
  c.send(hello(name, 1, opts));
  c.seen = [decode(await c.next()), decode(await c.next())];
  return c;
};
const closeAll = async (list) => { for (const c of list) c.closeNow(); await sleep(20); };

// Ready -> countdown -> all ready -> F_START -> reset; a leave mid-countdown cancels it; a second race starts again.
S.ready_start = async (b) => {
  const out = {};
  const a = await joinRoom(b, "/room/rdy", "alice"), c = await joinRoom(b, "/room/rdy", "bob");
  await a.drain();
  c.send(frame(F_READY, Uint8Array.of(1)));
  out.oneReady = [decode(await a.next()), decode(await c.next())];
  a.send(frame(F_READY, Uint8Array.of(1)));
  out.allReady = [decode(await a.next()), decode(await c.next())];
  out.fireA = [decode(await a.next()), decode(await a.next())];
  out.fireC = [decode(await c.next()), decode(await c.next())];
  out.quietAfterStart = (await a.drain(ALL_READY_MS + 40)).map(decode);
  a.send(frame(F_READY, Uint8Array.of(1)));
  c.send(frame(F_READY, Uint8Array.of(1)));
  await a.next(); await a.next();
  out.secondRace = (await a.drain(ALL_READY_MS + 60)).map(decode);
  await c.drain();
  c.send(frame(F_READY, Uint8Array.of(1)));
  out.countdownAgain = decode(await a.next());
  await a.close();
  out.leaveCancels = (await c.drain(COUNTDOWN_MS + 60)).map(decode);
  await closeAll([c]);
  return out;
};

const signal = (dst, kind, payload = [1, 2, 3, 4]) => {
  const b = new Uint8Array(5 + payload.length);
  new DataView(b.buffer).setUint32(0, dst >>> 0, true); b[4] = kind; b.set(payload, 5);
  return frame(F_SIGNAL, b);
};

// F_SIGNAL goes only to its dst with the sender's address stamped in; bad kind/size, self and unknown dst drop;
// at most 64 per member per 10 s, and the flood never closes the socket.
S.signal_relay = async (b) => {
  const a = await joinRoom(b, "/room/sig", "alice"), c = await joinRoom(b, "/room/sig", "bob"), d = await joinRoom(b, "/room/sig", "carol");
  await a.drain(); await c.drain();
  const out = {};
  a.send(signal(0x0a0d2502, 1, [0xde, 0xad, 0xbe, 0xef, 5]));
  out.offer = decode(await c.next());
  out.notBroadcast = (await d.drain()).map(decode);
  a.send(signal(0x0a0d2502, 0)); a.send(signal(0x0a0d2502, 5));
  a.send(signal(0x0a0d2501, 2));
  a.send(signal(0x0a0d2509, 2));
  a.send(signal(0x0a0d2502, 3, new Uint8Array(8193)));
  a.send(frame(F_SIGNAL, new Uint8Array(4)));
  a.send(signal(0x0a0d2502, 4, new Uint8Array(8192).fill(7)));
  out.afterDrops = (await c.drain()).map(decode);
  out.senderQuiet = (await a.drain()).map(decode);
  for (let i = 0; i < 70; i++) d.send(signal(0x0a0d2501, 3, [i]));
  out.flood = (await a.drain(80)).length;
  out.floodOpen = !d.closed;
  d.send(packet(0x0a0d2501, 7));
  out.stillRelays = decode(await a.next());
  await closeAll([a, c, d]);
  return out;
};

// F_PING echoes its 8-byte body as F_PONG to the sender only.
S.ping_pong = async (b) => {
  const a = await joinRoom(b, "/room/png", "alice"), c = await joinRoom(b, "/room/png", "bob");
  await a.drain();
  const ping = new Uint8Array(8); new DataView(ping.buffer).setUint32(0, 0xcafe, true); new DataView(ping.buffer).setUint32(4, 123456, true);
  a.send(frame(F_PING, ping));
  const out = { pong: decode(await a.next()) };
  a.send(frame(F_PING, new Uint8Array(7))); a.send(frame(F_PING, new Uint8Array(9)));
  out.badLength = (await a.drain()).map(decode);
  out.peerQuiet = (await c.drain()).map(decode);
  await closeAll([a, c]);
  return out;
};

// F_PRESENCE: trailing presence bytes, booting clears ready and blocks the fast countdown, a booting host holds F_START
// until it reaches the lobby (then the countdown starts over).
S.presence_ready = async (b) => {
  const out = {};
  const host = await joinRoom(b, "/room/pres", "host", { nonce: 11, host: true });
  const g = await joinRoom(b, "/room/pres", "guest", { nonce: 12, host: false });
  const h = await joinRoom(b, "/room/pres", "late", { nonce: 13, host: false });
  await host.drain(); await g.drain();
  const pres = (c, st) => c.send(frame(F_PRESENCE, Uint8Array.of(st)));
  const rdy = (c) => c.send(frame(F_READY, Uint8Array.of(1)));
  h.send(frame(F_PRESENCE, Uint8Array.of(3))); h.send(frame(F_PRESENCE, Uint8Array.of(1, 1)));
  out.invalidIgnored = (await host.drain()).map(decode);
  pres(h, 0);
  out.booting = decode(await host.next());
  rdy(h);
  out.readyWhileBooting = decode(await host.next());
  rdy(g);
  const rdy1 = decode(await host.next());
  rdy(host);
  out.lobbyReady = [rdy1, decode(await host.next())];
  pres(h, 1); rdy(h);
  out.allReady = [decode(await host.next()), decode(await host.next())];
  out.start = (await host.drain(ALL_READY_MS + 60)).map(decode);
  await g.drain(); await h.drain();
  pres(host, 0);
  out.hostBooting = decode(await g.next());
  rdy(g);
  out.countdown = decode(await g.next());
  out.held = (await g.drain(COUNTDOWN_MS + 60)).map(decode);
  pres(host, 1);
  out.hostArrives = decode(await g.next());
  out.startAfterHost = (await g.drain(COUNTDOWN_MS + 60)).map(decode);
  pres(g, 2);
  out.racing = decode(await host.drain().then((f) => f.at(-1)));
  await closeAll([host, g, h]);
  return out;
};

// ROOM_MAX = 11: the 12th member is refused "room full" and closed.
S.room_full = async (b) => {
  const members = [];
  for (let i = 0; i < 11; i++) members.push(await joinRoom(b, "/room/full", `p${i}`));
  const last = members.at(-1).seen[1];
  const extra = await ws(b, "/room/full");
  extra.send(hello("p11"));
  const out = { eleventh: last, twelfth: [decode(await extra.next()), await extra.next()] };
  await closeAll([extra, ...members]);
  return out;
};

// Same nonce = same tab reconnecting: the ghost is closed and replaced, never counted twice. Addresses round-robin.
S.nonce_ghost = async (b) => {
  const out = {};
  const a = await joinRoom(b, "/room/ghost", "alice", { nonce: 0x1122334455667788n, host: true });
  const c = await joinRoom(b, "/room/ghost", "bob", { nonce: 7, host: false });
  await a.drain();
  const a2 = await joinRoom(b, "/room/ghost", "alice2", { nonce: 0x1122334455667788n, host: true });
  out.a2 = a2.seen;
  out.ghostClosed = { frames: (await a.drain()).map(decode), closed: a.closed };
  out.bobSees = (await c.drain()).map(decode);
  out.info = (await json(b, "/room/ghost/info")).json;
  await c.close();
  const d = await joinRoom(b, "/room/ghost", "dave");
  out.dave = d.seen;   // round-robin: .4, not bob's freed .2
  out.members_order = (await a2.drain()).map(decode);
  await closeAll([a2, d]);
  return out;
};

// A room with only non-hosts never locks the site, and a non-host never steals the host's pending claim.
S.hostless = async (b) => {
  const out = {};
  const claim = await post(b, "/rooms/claim", { track: "imola" });
  const guest = await joinRoom(b, "/room/gp-imola", "guest", { nonce: 1, host: false });
  await sleep(25);
  out.claimKept = pickActive((await json(b, "/rooms")).json.active);
  const host = await joinRoom(b, "/room/gp-imola", "host", { nonce: 2, host: true });
  await sleep(25);
  out.hosted = pickActive((await json(b, "/rooms")).json.active);
  await guest.drain();
  await host.close();
  out.guestSeesLeave = (await guest.drain()).map(decode);
  await sleep(25);
  out.hostlessRooms = (await json(b, "/rooms")).json;
  out.hostlessRooms.active = pickActive(out.hostlessRooms.active);
  const other = await post(b, "/rooms/claim", { track: "suzuka" });
  out.otherClaim = { claimed: other.json.claimed, active: pickActive(other.json.active) };
  out.guestOpen = (await guest.drain()).map(decode);
  await post(b, "/rooms/claim/release", { token: other.json.token });
  await post(b, "/rooms/claim/release", { token: claim.json.token });
  await closeAll([guest]);
  out.after = (await json(b, "/rooms")).json;
  return out;
};

// /room is binary only: a text frame closes the socket before HELLO.
S.room_text_frame = async (b) => {
  const a = await ws(b, "/room/txt");
  a.send("hello");
  const got = await a.next();
  await sleep(25);
  return { got: got === null ? "closed" : got, rooms: (await json(b, "/rooms")).json };
};

// /info answers the same on both, and reading it allocates or locks nothing.
S.info_parity = async (b) => ({
  gp: (await json(b, "/room/gp-monza/info")).json,
  hinted: (await json(b, "/room/info-x/info?track=suzuka")).json,
  solo: (await json(b, "/room/info")).json,
  prac: { ...(await json(b, "/practice/spa/info")).json, endsAt: null },
  rooms: (await json(b, "/rooms")).json,
});

// /names goes through serve.py's proxy to the same Worker code: statuses, bodies and methods must be identical. Tokens are
// random, so they are compared by shape and by who they open.
S.names = async (b) => {
  const out = {}, shape = (j) => ({ ...j, ...(j?.token ? { token: /^[0-9a-f]{32}$/.test(j.token) ? "<128-bit>" : j.token } : {}) });
  const a = await post(b, "/names/claim", { name: "Alo_1" });
  out.claim = { status: a.status, body: shape(a.json) };
  out.check = [(await json(b, "/names/check?name=alo_1")).json, (await json(b, "/names/check?name=Free_2")).json];
  out.same = { status: (await post(b, "/names/claim", { name: "ALO_1", token: a.json.token })).status };
  out.taken = await post(b, "/names/claim", { name: "alo_1" });
  out.rename = (await post(b, "/names/claim", { name: "Bravo", token: a.json.token })).json.name;
  out.released = (await json(b, "/names/check?name=alo_1")).json.available;
  out.invalid = [(await post(b, "/names/claim", { name: "no" })).status, (await post(b, "/names/claim", "{nope")).status,
    (await json(b, "/names/check?name=a%20b")).status, (await json(b, "/names/check")).status];
  out.tooBig = (await post(b, "/names/claim", { name: "Big_one", pad: "x".repeat(600) })).status;
  out.methods = [(await http(b, "/names/claim")).status, (await http(b, "/names/check", { method: "POST", body: "{}" })).status];
  const raw = await http(b, "/names/check?name=Free_2");
  out.headers = { cc: raw.headers["cache-control"], ct: raw.headers["content-type"], coop: raw.headers["cross-origin-opener-policy"] };
  return out;
};

// ---- Run.
const root = await mkdtemp(join(tmpdir(), "fce-proto-"));
const site = join(root, "site"), disc = join(root, "disc");
await mkdir(site, { recursive: true });
await mkdir(disc, { recursive: true });
const blob = Buffer.alloc(4096);
for (let i = 0; i < blob.length; i++) blob[i] = (i * 7 + 3) & 255;
await writeFile(join(site, "blob.bin"), blob);
await writeFile(join(site, "empty.bin"), Buffer.alloc(0));
await writeFile(join(site, "f1ce.wasm"), Buffer.concat([blob, blob.subarray(0, 1000)]));
await writeFile(join(site, "f1ce.wasm.br"), brotliCompressSync(Buffer.concat([blob, blob.subarray(0, 1000)])));
await writeFile(join(site, "shader_seed.bin"), blob.subarray(0, 2048));
await writeFile(join(site, "shader_seed.bin.br"), brotliCompressSync(blob.subarray(0, 2048)));
await writeFile(join(site, "index.html"), "<!doctype html><title>fce</title>\n");
await mkdir(join(site, "brc/PS3_GAME/USRDIR/x.bin.brc"), { recursive: true });
await writeFile(join(site, "brc/PS3_GAME/USRDIR/x.bin.brc/0"), brotliCompressSync(blob));

const env = { ...process.env, F1CE_NET_PASSWORD: "", F1CE_READY_COUNTDOWN_MS: String(COUNTDOWN_MS), F1CE_READY_ALL_MS: String(ALL_READY_MS),
  F1CE_PRACTICE_TRACKS: "monza,suzuka", F1CE_PRACTICE_ROTATION_MS: "80" };

// Partition stateful scenarios into independent (serve.py, worker.mjs) shards so timer-heavy suites overlap cleanly
// without sharing single-lobby lock state or saturating ThreadingHTTPServer's listen backlog.
const SHARD_OF = {
  presence_ready: 0,
  ready_start: 1, room_full: 1, nonce_ghost: 1,
  signal_relay: 2, ping_pong: 2, hostless: 2, practice_rotation: 2, practice_pose_fields: 2,
};

async function runShard(entries) {
  const [pPy, pJs] = await Promise.all([freePort(), freePort()]);
  const servers = {
    "serve.py": { base: `http://127.0.0.1:${pPy}`, child: spawn("python3", [join(ROOT, "web/serve.py"), site, String(pPy)], { env, stdio: ["ignore", "ignore", "pipe"] }) },
    "worker.mjs": { base: `http://127.0.0.1:${pJs}`, child: spawn(process.execPath, [join(ROOT, "deploy/dev_server.mjs"), "--site", site, "--disc", disc, "--port", String(pJs), "--quiet"], { env, stdio: ["ignore", "ignore", "pipe"] }) },
  };
  for (const s of Object.values(servers)) { s.err = ""; s.child.stderr.on("data", (d) => { s.err += d; }); }
  const results = new Map();
  try {
    await Promise.all(Object.entries(servers).map(async ([label, s]) => {
      try { await waitUp(s.base, s.child, label); } catch (error) { await sleep(100); throw new Error(`${error.message}\n${s.err}`); }
    }));
    for (const [name, run] of entries) {
      const pairs = await Promise.all(Object.entries(servers).map(async ([label, s]) => {
        try { return [label, await run(s.base)]; } catch (error) { return [label, { threw: String(error.message || error) }]; }
      }));
      results.set(name, Object.fromEntries(pairs));
    }
  } finally {
    for (const s of Object.values(servers)) s.child.kill();
  }
  return results;
}

let failed = 0, ran = 0;
try {
  const only = positionals[0];
  const entries = Object.entries(S).filter(([name]) => !only || name.includes(only));
  const buckets = new Map();
  for (const entry of entries) {
    const id = SHARD_OF[entry[0]] ?? 3;
    if (!buckets.has(id)) buckets.set(id, []);
    buckets.get(id).push(entry);
  }
  const shardMaps = await Promise.all([...buckets.values()].map(runShard));
  const allSeen = new Map();
  for (const m of shardMaps) for (const [k, v] of m) allSeen.set(k, v);
  for (const [name] of entries) {
    const seen = allSeen.get(name);
    const [ref, other] = [seen["worker.mjs"], seen["serve.py"]];
    ran++;
    if (process.env.SHOW) console.log(JSON.stringify(ref));
    const threw = (ref && typeof ref === "object" && "threw" in ref) || (other && typeof other === "object" && "threw" in other);
    if (!threw && isDeepStrictEqual(ref, other)) {
      if (!quiet) console.log(`PASS ${name}`);
    } else {
      failed++;
      console.log(`FAIL ${name}`);
      if (threw) {
        console.log(`  threw\n    worker:   ${JSON.stringify(ref?.threw ?? null)}\n    serve.py: ${JSON.stringify(other?.threw ?? null)}`);
      }
      for (const k of new Set([...Object.keys(ref || {}), ...Object.keys(other || {})])) {
        if (!isDeepStrictEqual(ref?.[k], other?.[k])) console.log(`  ${k}\n    worker:   ${JSON.stringify(ref?.[k])}\n    serve.py: ${JSON.stringify(other?.[k])}`);
      }
    }
  }
} finally {
  await rm(root, { recursive: true, force: true });
}
const elapsedMs = Math.round(performance.now() - suiteStart);
if (quiet) {
  console.log(`${failed || !ran ? "FAIL" : "PASS"} protocol_conformance: ${ran - failed}/${ran} scenarios (${elapsedMs}ms)`);
} else {
  console.log(`${failed || !ran ? "FAIL" : "PASS"} protocol conformance: ${ran - failed}/${ran} scenarios identical (serve.py vs worker.mjs) (${elapsedMs}ms)`);
}
process.exit(failed || !ran ? 1 : 0);
