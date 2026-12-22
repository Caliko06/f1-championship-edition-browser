// Hermetic checks for deploy/worker.mjs: no disc, no network, no wrangler. The Worker runs in Node against a local
// R2 emulation over a temporary fixture, so every claim about status codes, isolation headers and Range bytes is
// measured against the code that will be deployed.
//
//   node deploy/test_worker.mjs
//
// The browser proof (the real build booting through this Worker) is deploy/proof.mjs.

import assert from "node:assert/strict";
import { AsyncLocalStorage } from "node:async_hooks";
import { mkdtemp, mkdir, rm, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { parseArgs } from "node:util";
import { brotliCompressSync, brotliDecompressSync, constants as zlibConstants } from "node:zlib";
import { createServer } from "node:net";
import { r2Local } from "./r2_local.mjs";
import { CHILL_TRACKS, PracticeCore } from "./practice.mjs";
import { F_HELLO, F_PRESENCE, F_READY, PRESENCE_LOBBY, PRESENCE_RACING, ROOM_MAGIC, ROOM_VERSION, RoomCore, frame } from "./room.mjs";
import { durableNamespace, installWorkerdShims } from "./ws_local.mjs";
import worker, { PracticeObject, RoomObject } from "./worker.mjs";

const suiteStart = performance.now();
const realDateNow = Date.now.bind(Date);
const { values: cli } = parseArgs({
  options: {
    quiet: { type: "boolean", short: "q", default: false },
    filter: { type: "string" },
  },
  allowPositionals: true,
});
const quiet = cli.quiet;
const filterRe = cli.filter ? new RegExp(cli.filter, "i") : null;

const logStore = new AsyncLocalStorage();
const realLog = console.log.bind(console);
const realError = console.error.bind(console);
const realWarn = console.warn.bind(console);
if (quiet) {
  const capture = (kind, orig) => (...args) => {
    const buf = logStore.getStore();
    if (buf) buf.push([kind, args]);
    else orig(...args);
  };
  console.log = capture("log", realLog);
  console.error = capture("error", realError);
  console.warn = capture("warn", realWarn);
}

const MiB = 1 << 20;
const root = await mkdtemp(join(tmpdir(), "fce-worker-"));
const site = join(root, "site");
const disc = join(root, "disc");
await mkdir(join(disc, "USRDIR"), { recursive: true });
await mkdir(site, { recursive: true });

// Deterministic bytes so a wrong offset is a value mismatch and not just a length mismatch.
function bytes(length, seed) {
  const out = new Uint8Array(length);
  let x = seed >>> 0;
  for (let i = 0; i < length; i++) {
    x ^= x << 13; x >>>= 0;
    x ^= x >>> 17;
    x ^= x << 5; x >>>= 0;
    out[i] = x & 0xff;
  }
  return out;
}

const shell = { "index.html": Buffer.from("<!doctype html><title>fce</title>\n") };
const wasm = bytes(2 * MiB + 37, 0x1234567);
const data = bytes(3 * MiB + 5, 0x89abcdef);
const empty = new Uint8Array(0);
for (const [name, body] of Object.entries(shell)) await writeFile(join(site, name), body);
await writeFile(join(site, "f1ce.wasm"), wasm);
await writeFile(join(site, "og.jpg"), Buffer.from([0xff, 0xd8, 0xff, 0xd9]));
await writeFile(join(site, "site.webmanifest"), "{}");
const fastBr = { params: { [zlibConstants.BROTLI_PARAM_QUALITY]: 1 } };
const wasmBr = brotliCompressSync(wasm, fastBr);
await writeFile(join(site, "f1ce.wasm.br"), wasmBr);
const seed = bytes(385 * 1024, 0x5eed);
await writeFile(join(site, "shader_seed.bin"), seed);
await writeFile(join(site, "shader_seed.bin.br"), brotliCompressSync(seed, fastBr));
await writeFile(join(site, "data_manifest.json"), JSON.stringify({ files: { "PARAM.SFO": 976, "USRDIR/x.bin": data.length } }));
await writeFile(join(disc, "PARAM.SFO"), Buffer.alloc(976, 0x5a));
await writeFile(join(disc, "USRDIR/x.bin"), data);
await writeFile(join(disc, "USRDIR/empty.bin"), empty);

installWorkerdShims();
const env = { BUCKET: r2Local({ site, disc }) };
env.ROOM = durableNamespace(RoomObject, env);
env.PRACTICE = durableNamespace(PracticeObject, env);
const base = "https://fce.test";
const call = (path, init) => worker.fetch(new Request(base + path, init), env);
const bodyOf = async (res) => new Uint8Array(await res.arrayBuffer());

let passed = 0;
const failures = [];
async function check(name, fn) {
  if (filterRe && !filterRe.test(name)) return;
  const buf = quiet ? [] : null;
  const run = async () => {
    try {
      await fn();
      passed++;
      if (!quiet) console.log(`PASS ${name}`);
    } catch (error) {
      failures.push(name);
      if (buf?.length) {
        for (const [kind, args] of buf) (kind === "error" ? realError : kind === "warn" ? realWarn : realLog)(...args);
      }
      realLog(`FAIL ${name}: ${error.message}`);
    }
  };
  return buf ? logStore.run(buf, run) : run();
}

function fakeClock(startMs = 1_000_000) {
  let nowMs = startMs, nextId = 1;
  const timers = new Map();
  const advance = (ms) => {
    const target = nowMs + ms;
    for (;;) {
      let pick = null;
      for (const [id, t] of timers) {
        if (t.at <= target && (!pick || t.at < pick.at)) pick = { id, ...t };
      }
      if (!pick) break;
      timers.delete(pick.id);
      nowMs = pick.at;
      pick.fn();
    }
    nowMs = target;
  };
  return {
    now: () => nowMs,
    setTimer: (fn, ms) => { const id = nextId++; timers.set(id, { fn, at: nowMs + ms }); return id; },
    clearTimer: (id) => { timers.delete(id); },
    timers,
    advance,
  };
}

async function waitUntil(pred, timeoutMs = 2000, stepMs = 5) {
  const end = performance.now() + timeoutMs;
  for (;;) {
    const val = await pred();
    if (val) return val;
    if (performance.now() >= end) return val;
    await new Promise((r) => setTimeout(r, stepMs));
  }
}

await check("GET / serves the shell with COOP/COEP", async () => {
  const res = await call("/");
  assert.equal(res.status, 200);
  assert.equal(res.headers.get("cross-origin-opener-policy"), "same-origin");
  assert.equal(res.headers.get("cross-origin-embedder-policy"), "require-corp");
  assert.equal(res.headers.get("cross-origin-resource-policy"), "same-origin");
  assert.equal(res.headers.get("content-type"), "text/html; charset=utf-8");
  assert.equal(res.headers.get("cache-control"), "no-cache");
  assert.equal(Buffer.from(await bodyOf(res)).toString(), shell["index.html"].toString());
});

await check("public files (og.jpg, manifest) are cross-origin readable, typed and cached; the shell stays same-origin", async () => {
  for (const [path, type] of [["/og.jpg", "image/jpeg"], ["/site.webmanifest", "application/manifest+json"]]) {
    const res = await call(path);
    assert.equal(res.status, 200);
    assert.equal(res.headers.get("content-type"), type);
    assert.equal(res.headers.get("cross-origin-resource-policy"), "cross-origin");
    assert.equal(res.headers.get("cache-control"), "public, max-age=3600");
    await bodyOf(res);
  }
});
await check("GET /f1ce.wasm is application/wasm with the exact length", async () => {
  const res = await call("/f1ce.wasm");
  assert.equal(res.status, 200);
  assert.equal(res.headers.get("content-type"), "application/wasm");
  assert.equal(res.headers.get("content-length"), String(wasm.length));
  assert.equal(res.headers.get("accept-ranges"), "bytes");
  const body = await bodyOf(res);
  assert.equal(body.length, wasm.length);
  assert.deepEqual(body.slice(-64), wasm.slice(-64));
});

await check("HEAD reports size without a body", async () => {
  const res = await call("/f1ce.wasm", { method: "HEAD" });
  assert.equal(res.status, 200);
  assert.equal(res.headers.get("content-length"), String(wasm.length));
  assert.equal(res.body, null);
});

await check("Range bytes=0-1048575 answers 206 with the exact span", async () => {
  const res = await call("/f1ce.wasm", { headers: { range: "bytes=0-1048575" } });
  assert.equal(res.status, 206);
  assert.equal(res.headers.get("content-range"), `bytes 0-1048575/${wasm.length}`);
  assert.equal(res.headers.get("content-length"), String(MiB));
  assert.ok(res.headers.get("etag"));
  const body = await bodyOf(res);
  assert.equal(body.length, MiB);
  assert.deepEqual(body.slice(0, 64), wasm.slice(0, 64));
  assert.deepEqual(body.slice(-64), wasm.slice(MiB - 64, MiB));
});

await check("Range bytes=1000000-3000000 (disc) is byte exact", async () => {
  const res = await call("/PS3_GAME/USRDIR/x.bin", { headers: { range: "bytes=1000000-3000000" } });
  assert.equal(res.status, 206);
  assert.equal(res.headers.get("content-range"), `bytes 1000000-3000000/${data.length}`);
  assert.equal(res.headers.get("cache-control"), "public, max-age=86400, immutable");
  const body = await bodyOf(res);
  assert.equal(body.length, 2000001);
  assert.deepEqual(body, data.slice(1000000, 3000001));
});

await check("open-ended range runs to the last byte", async () => {
  const start = data.length - 10;
  const res = await call("/PS3_GAME/USRDIR/x.bin", { headers: { range: `bytes=${start}-` } });
  assert.equal(res.status, 206);
  assert.equal(res.headers.get("content-range"), `bytes ${start}-${data.length - 1}/${data.length}`);
  assert.deepEqual(await bodyOf(res), data.slice(start));
});

await check("suffix range returns the tail", async () => {
  const res = await call("/PS3_GAME/USRDIR/x.bin", { headers: { range: "bytes=-64" } });
  assert.equal(res.status, 206);
  assert.equal(res.headers.get("content-range"), `bytes ${data.length - 64}-${data.length - 1}/${data.length}`);
  assert.deepEqual(await bodyOf(res), data.slice(-64));
});

await check("range longer than the object is clamped, never widened", async () => {
  const res = await call("/PS3_GAME/USRDIR/x.bin", { headers: { range: "bytes=100-999999999" } });
  assert.equal(res.status, 206);
  assert.equal(res.headers.get("content-range"), `bytes 100-${data.length - 1}/${data.length}`);
});

await check("range starting past the end answers 416 with the size", async () => {
  const res = await call("/PS3_GAME/USRDIR/x.bin", { headers: { range: `bytes=${data.length}-` } });
  assert.equal(res.status, 416);
  assert.equal(res.headers.get("content-range"), `bytes */${data.length}`);
});

await check("multiple ranges fall back to the whole object", async () => {
  const res = await call("/PS3_GAME/USRDIR/x.bin", { headers: { range: "bytes=0-9,20-29" } });
  assert.equal(res.status, 200);
  assert.equal((await bodyOf(res)).length, data.length);
});

await check("a zero-length object is a valid empty 200", async () => {
  const res = await call("/PS3_GAME/USRDIR/empty.bin");
  assert.equal(res.status, 200);
  assert.equal(res.headers.get("content-length"), "0");
  assert.equal((await bodyOf(res)).length, 0);
});

await check("If-None-Match revalidates with 304 and keeps the isolation headers", async () => {
  const first = await call("/f1ce.wasm", { method: "HEAD" });
  const res = await call("/f1ce.wasm", { headers: { "if-none-match": first.headers.get("etag") } });
  assert.equal(res.status, 304);
  assert.equal(res.headers.get("cross-origin-embedder-policy"), "require-corp");
  assert.equal((await bodyOf(res)).length, 0);
});

await check("wasm: a br client gets the stored .br as-is, decoding to the exact wasm", async () => {
  const res = await call("/f1ce.wasm", { headers: { "accept-encoding": "gzip, deflate, br, zstd" } });
  assert.equal(res.status, 200);
  assert.equal(res.headers.get("content-encoding"), "br");
  assert.equal(res.headers.get("content-type"), "application/wasm");
  assert.equal(res.headers.get("content-length"), String(wasmBr.length));
  assert.equal(res.headers.get("vary"), "accept-encoding");
  assert.equal(res.headers.get("accept-ranges"), null);
  assert.equal(res.headers.get("cross-origin-embedder-policy"), "require-corp");
  assert.deepEqual(new Uint8Array(brotliDecompressSync(await bodyOf(res))), wasm);
});

await check("shader_seed.bin: a br client gets the stored .br (octet-stream), others the plain seed", async () => {
  const res = await call("/shader_seed.bin", { headers: { "accept-encoding": "gzip, br" } });
  assert.equal(res.status, 200);
  assert.equal(res.headers.get("content-encoding"), "br");
  assert.equal(res.headers.get("content-type"), "application/octet-stream");
  assert.deepEqual(new Uint8Array(brotliDecompressSync(await bodyOf(res))), seed);
  const plain = await call("/shader_seed.bin", { headers: { "accept-encoding": "gzip" } });
  assert.equal(plain.headers.get("content-encoding"), null);
  assert.equal((await bodyOf(plain)).length, seed.length);
});

await check("wasm: br revalidation is a 304 on the .br etag; no br, br;q=0, HEAD and Range stay plain", async () => {
  const first = await call("/f1ce.wasm", { headers: { "accept-encoding": "br" } });
  await bodyOf(first);
  const again = await call("/f1ce.wasm", { headers: { "accept-encoding": "br", "if-none-match": first.headers.get("etag") } });
  assert.equal(again.status, 304);
  assert.equal(again.headers.get("content-encoding"), "br");
  for (const ae of ["gzip", "br;q=0", ""]) {
    const res = await call("/f1ce.wasm", { headers: ae ? { "accept-encoding": ae } : {} });
    assert.equal(res.headers.get("content-encoding"), null, ae);
    assert.equal((await bodyOf(res)).length, wasm.length, ae);
  }
  const head = await call("/f1ce.wasm", { method: "HEAD", headers: { "accept-encoding": "br" } });
  assert.equal(head.headers.get("content-length"), String(wasm.length));
  const part = await call("/f1ce.wasm", { headers: { "accept-encoding": "br", range: "bytes=0-99" } });
  assert.equal(part.status, 206);
  assert.deepEqual(await bodyOf(part), wasm.slice(0, 100));
});

await check("wasm: no .br sibling falls back to the plain wasm for a br client", async () => {
  await writeFile(join(site, "f1ce_online.wasm"), wasm.slice(0, 1000));
  const res = await call("/f1ce_online.wasm", { headers: { "accept-encoding": "br" } });
  assert.equal(res.status, 200);
  assert.equal(res.headers.get("content-encoding"), null);
  assert.equal((await bodyOf(res)).length, 1000);
});

await check("missing key is a 404", async () => {
  const res = await call("/missing.bin");
  assert.equal(res.status, 404);
  assert.equal(res.headers.get("cross-origin-opener-policy"), "same-origin");
});

await check("path traversal is refused", async () => {
  for (const path of ["/%2e%2e/%2e%2e/etc/passwd", "/PS3_GAME/../../etc/passwd", "/PS3_GAME//x", "/PS3_GAME/%5cx"]) {
    const res = await call(path);
    assert.ok([400, 404].includes(res.status), `${path} -> ${res.status}`);
  }
});

await check("telemetry POST is accepted and dropped", async () => {
  const res = await call("/perf", { method: "POST", body: "[perf] t=1 fps=60\n" });
  assert.equal(res.status, 204);
  assert.equal((await bodyOf(res)).length, 0);
});

await check("feedback: stored clean under feedback/, bad input 400, limits 429, inbox escapes it", async () => {
  const puts = [];
  const e = { ...env, TELEMETRY: { put: async (k, v) => puts.push([k, v]) } };
  const msg = { format: "fce-feedback-1", build: "abc", sid: "s1", t: 1, text: "hola", where: "race", state: "run", ua: "UA" };
  let ip = 0;
  const post = (patch, en = e, from = `10.0.0.${++ip}`) => worker.fetch(new Request(base + "/crash", { method: "POST",
    headers: { "cf-connecting-ip": from }, body: JSON.stringify({ ...msg, ...patch }) }), en);
  assert.equal((await post({ extra: "x", email: "a@b", text: "  a\u0000b\nc\u202e " })).status, 204);
  const [key, value] = puts[0];
  assert.match(key, /^feedback\/\d{4}-\d\d-\d\d\/\d{6}-[0-9a-f]{8}\.json$/);
  const kept = JSON.parse(value);
  assert.equal(kept.text, "ab c");
  assert.deepEqual(Object.keys(kept).sort(), ["build", "country", "format", "sid", "state", "t", "text", "ua", "where"]);
  assert.ok(!value.includes("10.0.0."), "no address stored");
  assert.equal((await post({ text: "x".repeat(600) })).status, 204);
  for (const bad of [{ text: "x".repeat(601) }, { text: "" }, { text: " \n\u0001 " }, { text: 7 }, { text: undefined },
    { where: "moon" }, { sid: {} }, { t: "now" }]) {
    assert.equal((await post(bad)).status, 400, JSON.stringify(bad));
  }
  assert.equal(puts.length, 2, "nothing bad was stored");
  for (let i = 0; i < 5; i++) assert.equal((await post({}, e, "10.9.9.9")).status, 204);
  assert.equal((await post({}, e, "10.9.9.9")).status, 429, "sixth message in a minute");
  assert.equal((await post({}, { ...e, BEACON_LIMIT: { limit: async () => ({ success: false }) } })).status, 429);
  const keys = [], spy = { ...e, BEACON_LIMIT: { limit: async ({ key: k }) => { keys.push(k); return { success: true }; } } };
  assert.equal((await post({}, spy, "10.8.8.8")).status, 204);
  assert.equal((await post({ format: "fce-crash-1" }, spy, "10.8.8.8")).status, 204);
  assert.deepEqual(keys, ["fb:10.8.8.8", "10.8.8.8"], "feedback never spends the crash allowance");
  const { render } = await import("../tools/feedback_inbox.mjs");
  const box = join(root, "inbox"), day = join(box, "feedback", "2026-01-01");
  await mkdir(day, { recursive: true });
  await writeFile(join(day, "000000-aaaaaaaa.json"), JSON.stringify({ ...msg, text: "<script>alert(1)</script> see https://evil.example/x and evil.com" }));
  const html = render(box);
  assert.ok(html.includes("&#60;script&#62;"), "markup is shown as text");
  assert.ok(!/<script|evil\.|href=|https:/i.test(html), "no script, no links");
});

await check("beacons: valid ones stored under the day, bad ones refused", async () => {
  const put = [];
  const e = { ...env, TELEMETRY: { put: async (k, v) => put.push([k, JSON.parse(v)]) } };
  const post = (j, en = e) => worker.fetch(new Request(base + "/crash", { method: "POST", body: typeof j === "string" ? j : JSON.stringify(j) }), en);
  assert.equal((await post({ format: "fce-crash-1", stop: "RuntimeError: unreachable" })).status, 204);
  assert.equal((await post({ format: "fce-funnel-1", ev: "run", build: "6cd0e64dfdc3+dirty", engine: "6cd0e64dfdc3+dirty" })).status, 204);
  assert.match(put[0][0], /^\d{4}-\d{2}-\d{2}\/\d{6}-[0-9a-f]{8}\.json$/);
  assert.match(put[1][0], /^funnel\/\d{4}-\d{2}-\d{2}\//);
  assert.equal(put[0][1].stop, "RuntimeError: unreachable");
  assert.equal(put[1][1].build, "6cd0e64dfdc3+dirty");   // the build stamp (tools/build_stamp.py) is kept
  assert.equal(put[1][1].engine, "6cd0e64dfdc3+dirty");
  for (const bad of ["x", { format: "other" }, { format: "fce-funnel-1", ev: "nope" }]) assert.equal((await post(bad)).status, 400);
  assert.equal((await post({ format: "fce-crash-1", pad: "x".repeat(40000) })).status, 413);
  assert.equal(put.length, 2);
  assert.equal((await post({ format: "fce-crash-1" }, env)).status, 204);   // no bucket bound: accepted and dropped
  // abuse (tools/qa_break.mjs): typed garbage is kept only where the type fits, unknown keys dropped, arrays bounded
  await post({ format: "fce-funnel-1", ev: "open", os: { $gt: 1 }, image: 7, load_ms: "NaN", n: 3, had: "yes", pwn: "x", tail: [1, "a"] });
  assert.deepEqual(put[2][1], { format: "fce-funnel-1", ev: "open", n: 3, tail: ["a"], country: "" });
  for (const bad of ["null", "[1]", "7"]) assert.equal((await post(bad)).status, 400);
  const chunked = new ReadableStream({ start(c) { for (let i = 0; i < 9; i++) c.enqueue(new Uint8Array(4096).fill(65)); c.close(); } });
  assert.equal((await worker.fetch(new Request(base + "/crash", { method: "POST", body: chunked, duplex: "half" }), e)).status, 413);
  let left = 2;
  const lim = { ...e, BEACON_LIMIT: { limit: async ({ key }) => ({ success: key === "?" && left-- > 0 }) } };
  const codes = [];
  for (let i = 0; i < 4; i++) codes.push((await post({ format: "fce-funnel-1", ev: "run" }, lim)).status);
  assert.deepEqual(codes, [204, 204, 429, 429]);
  assert.equal(put.length, 5);
});

await check("other methods are refused", async () => {
  assert.equal((await call("/f1ce.wasm", { method: "PUT", body: "x" })).status, 405);
  assert.equal((await call("/perf2", { method: "POST", body: "x" })).status, 405);
  assert.equal((await call("/", { method: "OPTIONS" })).status, 204);
});

await check("the room endpoint wants a WebSocket", async () => {
  const res = await call("/room");
  assert.equal(res.status, 426);
});

// The room over real sockets: the same scripted members against web/serve.py /room (the reference) and against
// worker.mjs's RoomObject through dev_server.mjs. Every frame each member receives must match byte for byte, in the
// order that member sees them (two sockets in the same tick may land in either order in the shared log).
const { spawn } = await import("node:child_process");
const repo = new URL("..", import.meta.url).pathname;
const HELLO = (name, version = 1, password = "") => {
  const b = new Uint8Array(56), v = new DataView(b.buffer);
  v.setUint32(0, 0x45433146, true); v.setUint32(4, version, true);
  b.set(new TextEncoder().encode(name), 8); b.set(new TextEncoder().encode(password), 24);
  return b;
};
const FRAME = (type, body) => {
  const out = new Uint8Array(5 + body.length); new DataView(out.buffer).setUint32(0, body.length + 1, true);
  out[4] = type; out.set(body, 5); return out;
};
const PACKET = (dst, kind, extra = []) => {   // body: u32 src (ignored by the room), u32 dst, kind byte, payload
  const b = new Uint8Array(13 + extra.length), v = new DataView(b.buffer);
  v.setUint32(4, dst, true); b[8] = kind; b.set([0xaa, 0xbb, 0xcc, 0xdd], 9); b.set(extra, 13); return b;
};
const freePort = () => new Promise((ok, fail) => {
  const s = createServer().listen(0, "127.0.0.1", () => { const { port } = s.address(); s.close(() => ok(port)); });
  s.on("error", fail);
});
async function transcript(port) {
  const log = [], waiters = [];
  const notify = () => { for (let i = waiters.length - 1; i >= 0; i--) if (waiters[i].pred()) waiters.splice(i, 1)[0].resolve(); };
  const until = (pred, ms = 3000) => pred() ? Promise.resolve() : new Promise((resolve, reject) => {
    const t = setTimeout(() => reject(new Error(`transcript ${port} timeout`)), ms);
    t.unref?.();
    waiters.push({ pred, resolve: () => { clearTimeout(t); resolve(); } });
  });
  const count = (who) => log.filter((l) => l.startsWith(who + " ")).length;
  const open = (name) => new Promise((resolve, reject) => {
    const ws = new WebSocket(`ws://127.0.0.1:${port}/room`);
    ws.binaryType = "arraybuffer";
    ws.onmessage = (e) => { log.push(`${name} ${Buffer.from(e.data).toString("hex")}`); notify(); };
    ws.onclose = () => { log.push(`${name} closed`); notify(); };
    ws.onopen = () => resolve(ws);
    ws.onerror = reject;
  });
  const a = await open("a"); a.send(FRAME(1, HELLO("alice"))); await until(() => count("a") >= 2);
  const b = await open("b"); b.send(FRAME(1, HELLO("bob"))); await until(() => count("a") >= 3 && count("b") >= 2);
  a.send(FRAME(5, PACKET(0xffffffff, 1, [1, 2, 3]))); await until(() => count("b") >= 3);    // broadcast
  b.send(FRAME(5, PACKET(0x0a0d2501, 1, [4]))); await until(() => count("a") >= 4);           // unicast to alice
  a.send(FRAME(5, PACKET(0x0a0d2563, 2))); await until(() => count("a") >= 5);                // SYN to nobody: refused
  const c = await open("c"); c.send(FRAME(1, HELLO("carol", 2))); await until(() => count("c") >= 2);   // wrong version
  b.close(); await until(() => count("a") >= 6 && count("b") >= 4);
  a.close(); await until(() => count("a") >= 7);
  return log;
}
async function serverOn(cmd, args, ready, extraEnv = {}) {
  const child = spawn(cmd, args, { cwd: repo, env: { ...process.env, ...extraEnv }, stdio: ["ignore", "pipe", "pipe"] });
  await new Promise((resolve, reject) => {
    const done = (fn, arg) => { clearTimeout(timer); fn(arg); };
    const timer = setTimeout(() => done(reject, new Error(`${cmd} not ready`)), 8000);
    timer.unref?.();
    child.stdout.on("data", (d) => { if (String(d).includes(ready)) done(resolve); });
    child.on("exit", (code) => done(reject, new Error(`${cmd} exited ${code}`)));
  });
  return child;
}
const parallelChecks = [];
parallelChecks.push(check("the Worker's room relays exactly like web/serve.py /room", async () => {
  const [pRef, pDev] = await Promise.all([freePort(), freePort()]);
  const [ref, dev] = await Promise.all([
    serverOn("python3", ["web/serve.py", site, String(pRef)], "serving"),
    serverOn("node", ["deploy/dev_server.mjs", "--site", site, "--disc", disc, "--port", String(pDev), "--quiet"], "[dev]"),
  ]);
  try {
    const byMember = (log) => Object.fromEntries(["a", "b", "c"].map((m) => [m, log.filter((l) => l.startsWith(m + " "))]));
    const [rawWant, rawGot] = await Promise.all([transcript(pRef), transcript(pDev)]);
    const want = byMember(rawWant), got = byMember(rawGot);
    assert.ok(want.a.length >= 6 && want.b.length >= 3 && want.c.length === 2, `reference transcript too short`);
    assert.deepEqual(got, want);
  } finally { ref.kill(); dev.kill(); }
}));

await check("http is a 308 to https, before any asset or gate is served", async () => {
  const r = await worker.fetch(new Request("http://fce.test/PS3_GAME/PARAM.SFO", { headers: { Range: "bytes=0-9" } }), env);
  assert.equal(r.status, 308);
  assert.equal(r.headers.get("location"), "https://fce.test/PS3_GAME/PARAM.SFO");
  const page = await worker.fetch(new Request("http://fce.test/", {}), env);
  assert.equal(page.headers.get("location"), "https://fce.test/");
});

await check("private: no key 403, wrong key 403, right key 302 + cookie, cookie 200, room gated, unset key 503, F1CE_PRIVATE=0 public", async () => {
  const priv = { ...env, F1CE_PRIVATE: "1", F1CE_SITE_KEY: "s3cret" };
  const get = (path, headers = {}) => worker.fetch(new Request(base + path, { headers }), priv);
  assert.equal((await get("/")).status, 403);
  assert.equal((await get("/PS3_GAME/PARAM.SFO")).status, 403);
  assert.equal((await get("/room", { upgrade: "websocket" })).status, 403);
  assert.equal((await get("/rooms")).status, 403);
  assert.equal((await get("/room/monaco", { upgrade: "websocket" })).status, 403);
  assert.equal((await get("/room/monaco/info")).status, 403);
  assert.equal((await get("/practice", { upgrade: "websocket" })).status, 403);
  assert.equal((await get("/practice/info")).status, 403);
  assert.equal((await get("/?key=nope")).status, 403);
  const ok = await get("/?key=s3cret&F1CE_QR_TRACK=bahrain");
  assert.equal(ok.status, 302);
  assert.equal(ok.headers.get("location"), "/?F1CE_QR_TRACK=bahrain");
  const cookie = ok.headers.get("set-cookie").split(";")[0];
  assert.match(ok.headers.get("set-cookie"), /HttpOnly; Secure; SameSite=Lax/);
  assert.equal(ok.headers.get("cross-origin-embedder-policy"), "require-corp");
  const page = await get("/", { cookie: `other=1; ${cookie}` });
  assert.equal(page.status, 200);
  assert.equal((await get("/PS3_GAME/USRDIR/x.bin", { cookie, range: "bytes=0-9" })).status, 206);
  assert.equal((await get("/", { cookie: cookie + "0" })).status, 403);
  const unset = await worker.fetch(new Request(base + "/", {}), { ...env, F1CE_PRIVATE: "1" });
  assert.equal(unset.status, 503);
  // "0" is the off value wrangler.jsonc writes for a public site; a string is truthy, so this used to stay gated.
  for (const off of ["0", "false", "OFF", ""]) {
    const open = await worker.fetch(new Request(base + "/", {}), { ...env, F1CE_PRIVATE: off, F1CE_SITE_KEY: "s3cret" });
    assert.equal(open.status, 200);
  }
});

await check("multi-room validation: invalid ids 400, valid /room/:id 426, /room/:id/info & /rooms 200 JSON with COOP/COEP", async () => {
  for (const bad of ["/room/Monaco", "/room/bad!id", `/room/${"a".repeat(33)}`, "/room/a/b", "/room/info/info"]) {
    assert.equal((await call(bad)).status, 400, bad);
    assert.equal((await call(`${bad}/info`)).status, 400, `${bad}/info`);
  }
  assert.equal((await call("/room/monaco")).status, 426);
  const info = await call("/room/monaco/info");
  assert.equal(info.status, 200);
  assert.equal(info.headers.get("cross-origin-opener-policy"), "same-origin");
  assert.equal(info.headers.get("cross-origin-embedder-policy"), "require-corp");
  assert.deepEqual(await info.json(), { online: 0, track: "bahrain", members: [] });
  const rooms = await call("/rooms");
  assert.equal(rooms.status, 200);
  assert.deepEqual(await rooms.json(), { active: null, rooms: [], players: 0 });
});

// Upgrade request over a raw HTTP client (fetch refuses the Upgrade header): the status a refused socket gets, and
// the body when the server sends one (deploy/dev_server.mjs answers a refused upgrade with a bare status line).
const httpMod = await import("node:http");
function upgradeReply(port, path) {
  return new Promise((resolve, reject) => {
    const req = httpMod.request({ host: "127.0.0.1", port, path, agent: false, headers: {
      Connection: "Upgrade", Upgrade: "websocket", "Sec-WebSocket-Version": "13", "Sec-WebSocket-Key": "dGhlIHNhbXBsZSBub25jZQ==",
    } });
    req.on("upgrade", (res, socket) => { socket.destroy(); resolve({ status: 101, headers: res.headers, body: "" }); });
    req.on("response", (res) => {
      let body = "";
      res.setEncoding("utf8");
      res.on("data", (d) => { body += d; });
      res.on("end", () => { res.socket?.destroy(); resolve({ status: res.statusCode, headers: res.headers, body }); });
      res.on("error", reject);
    });
    req.on("error", reject);
    req.end();
  });
}

parallelChecks.push(check("single lobby on /room/:id: a second room is refused 409 while the first is live, then opens and updates /rooms and /info", async () => {
  const port = await freePort();
  const dev = await serverOn("node", ["deploy/dev_server.mjs", "--site", site, "--disc", disc, "--port", String(port), "--quiet"], "[dev]");
  const wait = (ms) => new Promise((r) => setTimeout(r, ms));
  const openRoom = (path, name) => new Promise((resolve, reject) => {
    const ws = new WebSocket(`ws://127.0.0.1:${port}${path}`);
    ws.binaryType = "arraybuffer";
    ws.onopen = () => { ws.send(FRAME(1, HELLO(name))); resolve(ws); };
    ws.onerror = reject;
  });
  try {
    const a = await openRoom("/room", "alice");
    const live = await waitUntil(async () => {
      const r = await (await fetch(`http://127.0.0.1:${port}/rooms`)).json();
      return r.active?.id === "lobby" ? r : null;
    });
    const lobbyInfo = await (await fetch(`http://127.0.0.1:${port}/room/info`)).json();
    assert.equal(lobbyInfo.online, 1);
    assert.deepEqual(lobbyInfo.members.map((m) => m.name), ["alice"]);
    assert.equal(live.active?.id, "lobby");
    assert.deepEqual(live.rooms, [{ id: "lobby", online: 1, phase: "lobby", inRace: false, hostReady: true, joinable: true }]);

    const refused = await upgradeReply(port, "/room/monaco");
    assert.equal(refused.status, 409);
    assert.equal((await (await fetch(`http://127.0.0.1:${port}/room/monaco/info`)).json()).online, 0);

    a.close();
    const afterA = await waitUntil(async () => {
      const r = await (await fetch(`http://127.0.0.1:${port}/rooms`)).json();
      return r.active === null ? r : null;
    });
    assert.deepEqual(afterA, { active: null, rooms: [], players: 0 });

    const b = await openRoom("/room/monaco", "bob");
    const c = await openRoom("/room/monaco", "carol");
    const monacoInfo = await waitUntil(async () => {
      const r = await (await fetch(`http://127.0.0.1:${port}/room/monaco/info`)).json();
      return r.online === 2 ? r : null;
    });
    assert.equal(monacoInfo.online, 2);
    assert.deepEqual(monacoInfo.members.map((m) => m.name), ["bob", "carol"]);
    const active = await waitUntil(async () => {
      const r = await (await fetch(`http://127.0.0.1:${port}/rooms`)).json();
      return r.active?.online === 2 ? r : null;
    });
    assert.equal(active.active?.id, "monaco");
    assert.equal(active.active?.pending, false);
    assert.deepEqual(active.rooms, [{ id: "monaco", online: 2, phase: "lobby", inRace: false, hostReady: true, joinable: true }]);

    b.close(); c.close();
    const afterBC = await waitUntil(async () => {
      const r = await (await fetch(`http://127.0.0.1:${port}/rooms`)).json();
      return r.active === null ? r : null;
    });
    assert.deepEqual(afterBC, { active: null, rooms: [], players: 0 });
  } finally { dev.kill(); }
}));

await check("PracticeCore: join, peer pose relay, token-bucket cap, 8-track rotation, and idle timer stop", async () => {
  let nowMs = 1_000_000;
  let nextTimerId = 1;
  const timers = new Map();
  const core = new PracticeCore({
    durationMs: 600_000,
    now: () => nowMs,
    setTimer: (fn, ms) => { const id = nextTimerId++; timers.set(id, { fn, at: nowMs + ms }); return id; },
    clearTimer: (id) => { timers.delete(id); },
  });

  const sentA = [], sentB = [];
  const a = core.connect((m) => sentA.push(JSON.parse(m)), () => {}, { name: "Alice" });
  assert.equal(sentA.length, 1);
  assert.equal(sentA[0].type, "session");
  assert.equal(sentA[0].track, "bahrain");
  assert.equal(sentA[0].trackIndex, 0);
  assert.equal(sentA[0].endsAt, 1_600_000);
  assert.equal(timers.size, 1);

  nowMs += 5_000;
  const b = core.connect((m) => sentB.push(JSON.parse(m)), () => {}, { name: "Bob" });
  assert.equal(sentB[0].endsAt, 1_600_000); // joining does not reset active clock
  assert.equal(sentB[0].players.length, 2);

  // Pose relay goes to peers only, never echoed back to sender; a same-instant flood stops at the 30-pose burst
  for (let i = 0; i < 35; i++) {
    core.message(a, JSON.stringify({ type: "pose", x: i, y: 1, z: 2, yaw: 0.25, speed: 200, lap: 1, name: "Alice1" }));
  }
  assert.equal(sentA.length, 1); // no self-echo
  assert.equal(sentB.length, 31); // 1 initial session + 30 relayed poses
  assert.equal(sentB[1].type, "pose");
  assert.equal(sentB[1].id, a.id);
  assert.equal(sentB[1].name, "Alice1");
  assert.equal(core.info().players[0].lap, 1);

  nowMs += 1_000;   // refills 25 tokens: 25 more go through, the 26th is dropped
  for (let i = 0; i < 26; i++) core.message(a, JSON.stringify({ type: "pose", x: 99, y: 1, z: 2, yaw: 0.5, speed: 250, lap: 2 }));
  assert.equal(sentB.length, 56);
  assert.equal(sentB[55].x, 99);

  // Cycle through all 8 chill tracks and wrap back to bahrain
  for (let step = 1; step <= CHILL_TRACKS.length; step++) {
    const [[id, t]] = [...timers.entries()];
    timers.delete(id);
    nowMs = t.at;
    t.fn();
    const expected = CHILL_TRACKS[step % CHILL_TRACKS.length];
    const lastA = sentA.at(-1), lastB = sentB.at(-1);
    assert.equal(lastA.type, "session");
    assert.equal(lastA.track, expected);
    assert.equal(lastA.trackIndex, step % CHILL_TRACKS.length);
    assert.equal(lastA.endsAt, nowMs + 600_000);
    assert.equal(lastB.track, expected);
    assert.equal(core.info().players[0].lap, 0); // lap resets on circuit change
  }

  core.leave(a);
  assert.equal(timers.size, 1);
  core.leave(b);
  assert.equal(timers.size, 0);
  assert.deepEqual(core.info(), { online: 0, track: "bahrain", endsAt: null, players: [] });
});

parallelChecks.push(check("/practice & /practice/info over WebSocket: 426, headers, pose relay, automatic track rotation", async () => {
  assert.equal((await call("/practice")).status, 426);
  const info0 = await call("/practice/info");
  assert.equal(info0.status, 200);
  assert.equal(info0.headers.get("cross-origin-opener-policy"), "same-origin");
  assert.equal(info0.headers.get("cross-origin-embedder-policy"), "require-corp");
  assert.deepEqual(await info0.json(), { online: 0, track: "bahrain", endsAt: null, players: [] });

  // Public query strings must not hijack or reconfigure the shared Practice room's rotation or playlist.
  const hijacked = await call("/practice/info?rotationMs=1&tracks=monaco&track=monaco");
  assert.equal(hijacked.status, 200);
  assert.deepEqual(await hijacked.json(), { online: 0, track: "bahrain", endsAt: null, players: [] });

  // Event-driven waits finish the bahrain checks in ~5 ms, so 200 ms gives ~40x headroom even under parallel load.
  const ROTATION_MS = 200;
  const port = await freePort();
  const dev = await serverOn("node", ["deploy/dev_server.mjs", "--site", site, "--disc", disc, "--port", String(port), "--quiet"], "[dev]",
    { F1CE_PRACTICE_ROTATION_MS: String(ROTATION_MS) });
  const wait = (ms) => new Promise((r) => setTimeout(r, ms));
  const openPractice = (query) => new Promise((resolve, reject) => {
    const msgs = [];
    const ws = new WebSocket(`ws://127.0.0.1:${port}/practice${query}`);
    ws.onmessage = (e) => msgs.push(JSON.parse(String(e.data)));
    ws.onopen = () => resolve({ ws, msgs });
    ws.onerror = reject;
  });
  try {
    const p1 = await openPractice("?name=Alice");
    await waitUntil(() => p1.msgs.length >= 1);
    const p2 = await openPractice("?name=Bob");
    await waitUntil(() => p2.msgs.length >= 1);

    assert.equal(p1.msgs[0].type, "session");
    assert.equal(p1.msgs[0].track, "bahrain");
    assert.equal(p2.msgs[0].type, "session");
    assert.equal(p2.msgs[0].players.length, 2);

    p1.ws.send(JSON.stringify({ type: "pose", x: 12.5, y: 0.5, z: -40, yaw: 1.2, speed: 245, lap: 3, name: "AliceR" }));
    await waitUntil(() => p2.msgs.some((m) => m.type === "pose"));

    const posesOnP2 = p2.msgs.filter((m) => m.type === "pose");
    assert.equal(posesOnP2.length, 1);
    assert.equal(posesOnP2[0].x, 12.5);
    assert.equal(posesOnP2[0].name, "AliceR");
    assert.equal(p1.msgs.filter((m) => m.type === "pose").length, 0);

    const infoLive = await (await fetch(`http://127.0.0.1:${port}/practice/info`)).json();
    assert.equal(infoLive.online, 2);
    assert.equal(infoLive.track, "bahrain");
    assert.ok(infoLive.endsAt > realDateNow() - 1000);
    assert.deepEqual(infoLive.players.map((p) => ({ name: p.name, lap: p.lap })), [
      { name: "AliceR", lap: 3 },
      { name: "Bob", lap: 0 },
    ]);

    const rotated = (c) => c.msgs.filter((m) => m.type === "session" && m.trackIndex === 1);
    for (const end = performance.now() + ROTATION_MS + 5000; performance.now() < end && !(rotated(p1).length && rotated(p2).length);) await wait(10);
    const rotP1 = rotated(p1), rotP2 = rotated(p2);
    assert.ok(rotP1.length >= 1 && rotP2.length >= 1, "expected track rotation session message");
    assert.equal(rotP1[0].track, "silverstone");

    p1.ws.close(); p2.ws.close();
    const infoEnd = await waitUntil(async () => {
      const r = await (await fetch(`http://127.0.0.1:${port}/practice/info`)).json();
      return r.online === 0 ? r : null;
    });
    assert.equal(infoEnd.online, 0);
    assert.equal(infoEnd.endsAt, null);
    assert.deepEqual(infoEnd.players, []);
  } finally { dev.kill(); }
}));

function freshEnv(extra = {}) {
  const e = { BUCKET: env.BUCKET, ...extra };
  e.ROOM = durableNamespace(RoomObject, e);
  e.PRACTICE = durableNamespace(PracticeObject, e);
  return e;
}

await check("out-of-order publishRegistry: seq=2 online=0 before seq=1 online=1 of same epoch never resurrects dead lobby", async () => {
  const e = freshEnv();
  const regObj = e.ROOM.get(e.ROOM.idFromName("$rooms"));
  const postReg = (qs) => regObj.fetch(new Request(`https://internal/__registry?${qs}`, { method: "POST" }));

  // seq=2 (online=0) arrives BEFORE seq=1 (online=1) from the same DO boot epoch
  await postReg("id=gp-monaco&online=0&kind=gp&track=monaco&epoch=boot-a&seq=2&ts=2000");
  const r1 = await (await postReg("id=gp-monaco&online=1&kind=gp&track=monaco&epoch=boot-a&seq=1&ts=1000")).json();
  assert.equal(r1.ignored, true);

  const afterOutOfOrder = await (await worker.fetch(new Request(base + "/rooms"), e)).json();
  assert.equal(afterOutOfOrder.active, null);
  assert.deepEqual(afterOutOfOrder.rooms, []);

  // Newer seq=3 from same epoch is accepted; stale seq=2 update is ignored; new DO boot epoch resets seq tracking
  await postReg("id=gp-monaco&online=2&kind=gp&track=monaco&epoch=boot-a&seq=3&ts=3000");
  await postReg("id=gp-monaco&online=9&kind=gp&track=monaco&epoch=boot-a&seq=2&ts=2500");
  const live = await (await worker.fetch(new Request(base + "/rooms"), e)).json();
  assert.equal(live.active?.id, "gp-monaco");
  assert.equal(live.active?.online, 2);
  assert.equal(live.active?.seq, 3);

  await postReg("id=gp-monaco&online=1&kind=gp&track=monaco&epoch=boot-b&seq=1&ts=4000");
  const rebooted = await (await worker.fetch(new Request(base + "/rooms"), e)).json();
  assert.equal(rebooted.active?.online, 1);
  assert.equal(rebooted.active?.epoch, "boot-b");

  // Promise-chain serialization: delaying seq=1 fetch still delivers seq=1 before seq=2
  const delayedEnv = { BUCKET: env.BUCKET };
  const realRoomNs = durableNamespace(RoomObject, delayedEnv);
  let releaseFirst;
  const firstGate = new Promise((r) => { releaseFirst = r; });
  let regCalls = 0;
  delayedEnv.ROOM = {
    idFromName: (n) => realRoomNs.idFromName(n),
    get: (id) => {
      const obj = realRoomNs.get(id);
      if (id !== "$rooms") return obj;
      return {
        fetch: async (req) => {
          if (req.method === "POST" && new URL(req.url).pathname === "/__registry" && ++regCalls === 1) await firstGate;
          return obj.fetch(req);
        },
      };
    },
  };
  const wsRes = await worker.fetch(new Request(base + "/room/gp-suzuka", { headers: { upgrade: "websocket" } }), delayedEnv);
  const srv = wsRes.webSocket.server;
  srv.out = { send: () => {}, close: () => {} };
  const h = FRAME(1, HELLO("alice"));
  srv.emit("message", { data: h.buffer.slice(h.byteOffset, h.byteOffset + h.byteLength) });
  srv.emit("close", {});
  releaseFirst();
  await realRoomNs.get("gp-suzuka").regChain;

  const settled = await (await worker.fetch(new Request(base + "/rooms"), delayedEnv)).json();
  assert.equal(settled.active, null);
  assert.deepEqual(settled.rooms, []);
});

await check("simultaneous POST /rooms/claim: atomic winner, COOP/COEP, 20s expiry, online=0 release, and DELETE", async () => {
  const e = freshEnv();
  const realNow = Date.now;
  let fakeNow = 10_000_000;
  Date.now = () => fakeNow;
  try {
    const claimReq = (body) => worker.fetch(new Request(base + "/rooms/claim", {
      method: "POST",
      headers: { "content-type": "application/json" },
      body: JSON.stringify(body),
    }), e);

    const [res1, res2] = await Promise.all([
      claimReq({ kind: "gp", track: "monaco", id: "gp-monaco" }),
      claimReq({ kind: "prac", track: "suzuka", id: "fp:suzuka" }),
    ]);
    assert.equal(res1.status, 200);
    assert.equal(res2.status, 200);
    assert.equal(res1.headers.get("cross-origin-opener-policy"), "same-origin");
    assert.equal(res1.headers.get("cross-origin-embedder-policy"), "require-corp");

    const d1 = await res1.json(), d2 = await res2.json();
    assert.equal(d1.claimed, true);
    assert.equal(d1.active.id, "gp-monaco");
    assert.equal(d1.active.track, "monaco");
    assert.equal(d1.active.pending, true);
    assert.equal(d2.claimed, false);
    assert.equal(d2.active.id, "gp-monaco");
    assert.equal(d2.active.track, "monaco");

    const mid = await (await worker.fetch(new Request(base + "/rooms"), e)).json();
    assert.equal(mid.active?.id, "gp-monaco");
    assert.equal(mid.active?.pending, true);

    // At 19,999 ms the claim still holds; at 20,000 ms it expires and a new track can be claimed
    fakeNow += 19_999;
    const stillLocked = await (await claimReq({ kind: "prac", track: "suzuka", id: "fp:suzuka" })).json();
    assert.equal(stillLocked.claimed, false);
    assert.equal(stillLocked.active.track, "monaco");

    fakeNow += 1;
    const afterExpiry = await (await worker.fetch(new Request(base + "/rooms"), e)).json();
    assert.equal(afterExpiry.active, null);

    const nextClaim = await (await claimReq({ kind: "prac", track: "suzuka", id: "fp:suzuka" })).json();
    assert.equal(nextClaim.claimed, true);
    assert.equal(nextClaim.active.id, "fp:suzuka");
    assert.equal(nextClaim.active.track, "suzuka");

    // online=0 for that room clears the claim before 20s so the next client can claim a new track immediately
    fakeNow += 1_000;
    await e.ROOM.get("$rooms").fetch(new Request("https://internal/__registry?id=fp:suzuka&online=0&kind=prac&track=suzuka", { method: "POST" }));
    const afterZero = await (await claimReq({ kind: "gp", track: "monza", id: "gp-monza" })).json();
    assert.equal(afterZero.claimed, true);
    assert.equal(afterZero.active.track, "monza");

    // A token-held claim survives a bare or wrong-token DELETE; its own token releases it immediately
    for (const body of [undefined, "{}", JSON.stringify({ token: "nope" }), JSON.stringify({ id: "gp-monza" })]) {
      const kept = await worker.fetch(new Request(base + "/rooms/claim", { method: "DELETE", body }), e);
      assert.equal((await kept.json()).active?.id, "gp-monza", `DELETE ${body} must keep the token claim`);
    }
    const del = await worker.fetch(new Request(base + "/rooms/claim", { method: "DELETE", body: JSON.stringify({ token: afterZero.token }) }), e);
    assert.equal(del.status, 200);
    assert.equal(del.headers.get("cross-origin-opener-policy"), "same-origin");
    assert.equal((await del.json()).active, null);
    const afterDel = await (await claimReq({ kind: "gp", track: "canada", id: "gp-canada" })).json();
    assert.equal(afterDel.claimed, true);
    assert.equal(afterDel.active.track, "canada");
  } finally {
    Date.now = realNow;
  }
});

await check("PracticeCore: jittery 20 Hz never drops; t/seq/pitch/roll relayed only when valid", async () => {
  let nowMs = 5_000;
  const core = new PracticeCore({ now: () => nowMs, setTimer: () => 1, clearTimer: () => {} });
  const rx = [];
  const a = core.connect(() => {}, () => {}, { name: "A" });
  core.connect((m) => rx.push(JSON.parse(m)), () => {}, { name: "B" });
  rx.length = 0;
  // 20 Hz setInterval with +-20 ms jitter and bunching for 10 s: the old 1 s window cliff dropped ~1 pose/s here.
  let sent = 0;
  for (let i = 0; i < 200; i++) {
    nowMs = 5_000 + i * 50 + (i % 3 === 0 ? 20 : i % 3 === 1 ? -20 : 0);
    core.message(a, JSON.stringify({ type: "pose", x: i, y: 0, z: 0 }));
    sent++;
  }
  assert.equal(rx.length, sent, "every jittered 20 Hz pose relayed");
  // Sustained 40 Hz flood: capped near 25/s after the burst drains.
  rx.length = 0;
  nowMs += 2_000;
  const t0 = nowMs;
  for (let i = 0; i < 400; i++) { nowMs = t0 + i * 25; core.message(a, JSON.stringify({ type: "pose", x: 1, y: 0, z: 0 })); }
  assert.ok(rx.length >= 30 + 25 * 9 && rx.length <= 30 + 25 * 10 + 1, `flood capped, got ${rx.length}`);
  // Optional fields.
  rx.length = 0;
  nowMs += 5_000;
  core.message(a, JSON.stringify({ type: "pose", x: 1, y: 2, z: 3, t: 123456.5, seq: 7, pitch: -0.1, roll: 0.25 }));
  core.message(a, JSON.stringify({ type: "pose", x: 1, y: 2, z: 3, t: "x", seq: -1, pitch: null, roll: "0" }));
  core.message(a, JSON.stringify({ type: "pose", x: 1, y: 2, z: 3, seq: 1.5 }));
  assert.deepEqual(rx[0], { type: "pose", id: a.id, x: 1, y: 2, z: 3, yaw: 0, speed: 0, lap: 0, name: "A", t: 123456.5, seq: 7, pitch: -0.1, roll: 0.25 });
  assert.deepEqual(Object.keys(rx[1]), ["type", "id", "x", "y", "z", "yaw", "speed", "lap", "name"], "invalid extras omitted");
  assert.ok(!("seq" in rx[2]), "non-integer seq omitted");
});

await check("send() failure evicts dead socket from RoomCore & PracticeCore, deduplicates onLeave, and sets /rooms active to null", async () => {
  const e = freshEnv();

  // 1. RoomObject / RoomCore dead socket eviction + error/close deduplication
  const roomRes = await worker.fetch(new Request(base + "/room/gp-monza", { headers: { upgrade: "websocket" } }), e);
  const roomSrv = roomRes.webSocket.server;
  let roomShouldThrow = false, roomClosed = 0;
  roomSrv.out = {
    send: () => { if (roomShouldThrow) throw new Error("broken pipe"); },
    close: () => { roomClosed++; },
  };
  const helloBuf = FRAME(1, HELLO("alice"));
  roomSrv.emit("message", { data: helloBuf.buffer.slice(helloBuf.byteOffset, helloBuf.byteOffset + helloBuf.byteLength) });
  const roomObj = e.ROOM.get("gp-monza");
  await roomObj.regChain;
  assert.equal((await (await worker.fetch(new Request(base + "/rooms"), e)).json()).active?.id, "gp-monza");

  // Break send() and trigger K_SYNACK reply -> immediate eviction + close() + /rooms active: null
  roomShouldThrow = true;
  const synBuf = FRAME(5, PACKET(0x0a0d2563, 2));
  roomSrv.emit("message", { data: synBuf.buffer.slice(synBuf.byteOffset, synBuf.byteOffset + synBuf.byteLength) });
  const seqAfterEvict = roomObj.regSeq;
  // Emitting both error and close afterwards must NOT trigger extra registry publishes
  roomSrv.emit("error", {});
  roomSrv.emit("close", {});
  assert.equal(roomObj.regSeq, seqAfterEvict);
  assert.ok(roomClosed >= 1);
  await roomObj.regChain;
  assert.equal(roomObj.core.members.length, 0);
  assert.deepEqual(await (await worker.fetch(new Request(base + "/rooms"), e)).json(), { active: null, rooms: [], players: 0 });

  // 2. PracticeObject / PracticeCore dead socket eviction + error/close deduplication
  const pracRes = await worker.fetch(new Request(base + "/practice/silverstone?name=Bob", { headers: { upgrade: "websocket" } }), e);
  const pracSrv = pracRes.webSocket.server;
  let pracShouldThrow = false, pracClosed = 0;
  pracSrv.out = {
    send: () => { if (pracShouldThrow) throw new Error("reset by peer"); },
    close: () => { pracClosed++; },
  };
  const pracObj = e.PRACTICE.get("fp:silverstone");
  await pracObj.regChain;
  assert.equal((await (await worker.fetch(new Request(base + "/rooms"), e)).json()).active?.id, "fp:silverstone");

  // Break send() and rotate track -> immediate eviction + timer stop + /rooms active: null
  pracShouldThrow = true;
  pracObj.core.rotate();
  const pracSeqAfterEvict = pracObj.regSeq;
  pracSrv.emit("error", {});
  pracSrv.emit("close", {});
  assert.equal(pracObj.regSeq, pracSeqAfterEvict);
  assert.ok(pracClosed >= 1);
  await pracObj.regChain;
  assert.equal(pracObj.core.players.size, 0);
  assert.equal(pracObj.core.timer, null);
  assert.deepEqual(await (await worker.fetch(new Request(base + "/rooms"), e)).json(), { active: null, rooms: [], players: 0 });
});

await check("single-lobby server lock enforcement: second lobby rejected with 409 while first has a real player, unlocks when empty", async () => {
  const e = freshEnv();
  const openGp = async (id, name) => {
    const res = await worker.fetch(new Request(`${base}/room/${id}`, { headers: { upgrade: "websocket" } }), e);
    assert.equal(res.status, 101);
    const srv = res.webSocket.server;
    srv.out = { send: () => {}, close: () => {} };
    const h = FRAME(1, HELLO(name));
    srv.emit("message", { data: h.buffer.slice(h.byteOffset, h.byteOffset + h.byteLength) });
    await e.ROOM.get(id).regChain;
    return srv;
  };
  const tryPrac = (track, name) =>
    worker.fetch(new Request(`${base}/practice/${track}?name=${name}`, { headers: { upgrade: "websocket" } }), e);
  const rooms = async () => (await worker.fetch(new Request(base + "/rooms"), e)).json();

  const lobbyA = await openGp("gp-bahrain", "alice");
  const refused = await tryPrac("monaco", "bob");
  assert.equal(refused.status, 409);
  assert.equal(refused.headers.get("cross-origin-opener-policy"), "same-origin");
  assert.equal(refused.headers.get("cross-origin-embedder-policy"), "require-corp");
  const body = await refused.json();
  assert.equal(body.admitted, false);
  assert.equal(body.error, "lobby_locked");
  assert.equal(body.active?.id, "gp-bahrain");
  assert.equal(body.active?.pending, false);
  assert.equal(e.PRACTICE.get("fp:monaco").core.players.size, 0);

  const one = await rooms();
  assert.equal(one.active?.id, "gp-bahrain");
  assert.deepEqual(one.rooms, [{ id: "gp-bahrain", online: 1, phase: "lobby", inRace: false, hostReady: true, joinable: true }]);

  lobbyA.emit("close", {});
  await e.ROOM.get("gp-bahrain").regChain;
  assert.deepEqual(await rooms(), { active: null, rooms: [], players: 0 });

  const opened = await tryPrac("monaco", "bob");
  assert.equal(opened.status, 101);
  const lobbyB = opened.webSocket.server;
  lobbyB.out = { send: () => {}, close: () => {} };
  await e.PRACTICE.get("fp:monaco").regChain;
  const second = await rooms();
  assert.equal(second.active?.id, "fp:monaco");
  assert.equal(second.active?.track, "monaco");
  assert.deepEqual(second.rooms, [{ id: "fp:monaco", online: 1, phase: "lobby", inRace: false, hostReady: true, joinable: true }]);

  lobbyB.emit("close", {});
  await e.PRACTICE.get("fp:monaco").regChain;
  assert.deepEqual(await rooms(), { active: null, rooms: [], players: 0 });
});

await check("/rooms/stream: 403 behind the key, 426 without Upgrade, 405 on POST; release is POST only", async () => {
  const priv = { ...env, F1CE_PRIVATE: "1", F1CE_SITE_KEY: "s3cret" };
  const r403 = await worker.fetch(new Request(base + "/rooms/stream", { headers: { upgrade: "websocket" } }), priv);
  assert.equal(r403.status, 403);
  const r426 = await call("/rooms/stream");
  assert.equal(r426.status, 426);
  assert.equal(r426.headers.get("upgrade"), "websocket");
  assert.equal(r426.headers.get("cross-origin-embedder-policy"), "require-corp");
  assert.equal((await call("/rooms/stream", { method: "POST", body: "x" })).status, 405);
  assert.equal((await call("/rooms/claim/release")).status, 405);
  assert.equal((await worker.fetch(new Request(base + "/rooms/claim/release", { method: "POST" }), priv)).status, 403);
});

await check("unrelated /__registry never wipes a claim; a pre-HELLO disconnect frees the /__admit claim at once", async () => {
  const e = freshEnv();
  const reg = e.ROOM.get("$rooms");
  const rooms = async () => (await worker.fetch(new Request(base + "/rooms"), e)).json();
  const post = (path, body) => worker.fetch(new Request(base + path, {
    method: "POST", headers: { "content-type": "application/json" }, body: JSON.stringify(body) }), e);

  const c = await (await post("/rooms/claim", { kind: "gp", track: "monaco", id: "gp-monaco" })).json();
  assert.equal(c.claimed, true);
  assert.ok(c.token);
  assert.equal(c.active.token, undefined);
  await reg.fetch(new Request("https://internal/__registry?id=fp:suzuka&online=1&kind=prac&track=suzuka", { method: "POST" }));
  assert.equal(reg.claim?.id, "gp-monaco");
  assert.equal((await rooms()).active?.id, "fp:suzuka"); // a live room outranks a pending claim
  await reg.fetch(new Request("https://internal/__registry?id=fp:suzuka&online=0&kind=prac&track=suzuka", { method: "POST" }));
  const back = await rooms();
  assert.equal(back.active?.id, "gp-monaco");
  assert.equal(back.active?.pending, true);
  assert.equal(back.active?.token, undefined);

  // A release with the wrong token keeps the claim; the right token drops it.
  assert.equal((await (await post("/rooms/claim/release", { id: "gp-monaco", token: "nope" })).json()).active?.id, "gp-monaco");
  assert.equal((await (await post("/rooms/claim/release", { id: "gp-monaco", token: c.token })).json()).active, null);

  // /__admit reserves gp-imola for the socket; leaving before HELLO frees it without waiting 20 s.
  const ws = await worker.fetch(new Request(base + "/room/gp-imola", { headers: { upgrade: "websocket" } }), e);
  assert.equal(ws.status, 101);
  const pending = await rooms();
  assert.equal(pending.active?.id, "gp-imola");
  assert.equal(pending.active?.pending, true);
  assert.equal((await worker.fetch(new Request(base + "/practice/suzuka", { headers: { upgrade: "websocket" } }), e)).status, 409);
  ws.webSocket.server.emit("close", {});
  await e.ROOM.get("gp-imola").regChain;
  assert.deepEqual(await rooms(), { active: null, rooms: [], players: 0 });
  assert.equal(reg.claim, null);
});

// The same lobby story over real sockets against both servers: two /rooms/stream listeners must see every lock change.
async function streamScenario(port) {
  const origin = `http://127.0.0.1:${port}`;
  const wait = (ms) => new Promise((r) => setTimeout(r, ms));
  const listen = () => new Promise((resolve, reject) => {
    const c = { msgs: [], at: 0 };
    c.ws = new WebSocket(`ws://127.0.0.1:${port}/rooms/stream`);
    c.ws.onmessage = (ev) => c.msgs.push(JSON.parse(String(ev.data)));
    c.ws.onopen = () => resolve(c);
    c.ws.onerror = reject;
    c.until = (pred, what, ms = 2000) => new Promise((res, rej) => {
      const t0 = performance.now();
      const tick = () => {
        while (c.at < c.msgs.length) { const m = c.msgs[c.at++]; if (pred(m)) return res({ m, ms: Math.round(performance.now() - t0) }); }
        if (performance.now() - t0 > ms) return rej(new Error(`stream ${port}: no ${what} in ${ms} ms, last ${JSON.stringify(c.msgs.at(-1))}`));
        setTimeout(tick, 5);
      };
      tick();
    });
  });
  const both = async (pred, what) => {
    const hits = await Promise.all([s1.until(pred, what), s2.until(pred, what)]);
    for (const h of hits) assert.ok(h.ms < 1000, `${what} took ${h.ms} ms`);
    return hits.map((h) => h.m);
  };
  const post = async (path, body) => (await fetch(origin + path, {
    method: "POST", headers: { "content-type": "application/json" }, body: JSON.stringify(body) })).json();
  const rooms = async () => (await fetch(origin + "/rooms")).json();
  const openRoom = (path, name) => new Promise((resolve, reject) => {
    const ws = new WebSocket(`ws://127.0.0.1:${port}${path}`);
    ws.binaryType = "arraybuffer";
    ws.onopen = () => { ws.send(FRAME(1, HELLO(name))); resolve(ws); };
    ws.onerror = reject;
  });
  const unlocked = (m) => m.type === "rooms" && m.locked === false && m.active === null;

  const s1 = await listen(), s2 = await listen();
  const [first, firstB] = await both(unlocked, "initial unlocked snapshot");
  // The hello already counts the socket itself (and s1 for s2); the coalesced push then tells both "2" within PRESENCE_MS.
  assert.deepEqual({ ...first, seq: 0, ts: 0 }, { type: "rooms", seq: 0, ts: 0, locked: false, active: null, rooms: [], players: 1 });
  assert.equal(firstB.players, 2);
  await Promise.all([s1, s2].map((c) => c.until((m) => m.players === 2 && m.seq > first.seq, "players 2 push", 2500)));
  assert.equal((await rooms()).players, 2);
  s1.ws.send(JSON.stringify({ type: "ping" }));
  await s1.until((m) => m.type === "pong", "pong");

  // Player 1 claims gp-monaco: both listeners see the pending lock.
  const c1 = await post("/rooms/claim", { kind: "gp", track: "monaco", id: "gp-monaco" });
  assert.equal(c1.claimed, true);
  assert.ok(c1.token);
  assert.equal(c1.active.token, undefined);
  const [lock] = await both((m) => m.locked === true && m.active?.id === "gp-monaco" && m.active?.pending === true, "pending gp-monaco");
  assert.equal(lock.active.token, undefined);
  assert.ok(lock.seq > first.seq);

  // Player 2 loses the claim race and cannot sneak a socket into another lobby.
  const c2 = await post("/rooms/claim", { kind: "prac", track: "suzuka", id: "fp:suzuka" });
  assert.equal(c2.claimed, false);
  assert.equal(c2.active.id, "gp-monaco");
  const sneak = await upgradeReply(port, "/practice/suzuka");
  assert.equal(sneak.status, 409);
  if (sneak.body) {
    const j = JSON.parse(sneak.body);
    assert.equal(j.admitted, false);
    assert.equal(j.error, "lobby_locked");
    assert.equal(j.active.id, "gp-monaco");
  }

  // Renewal needs the token; release with the token unlocks both listeners.
  const bad = await post("/rooms/claim", { kind: "gp", track: "monaco", id: "gp-monaco", renew: true, token: "nope" });
  assert.equal(bad.claimed, false);
  const renew = await post("/rooms/claim", { kind: "gp", track: "monaco", id: "gp-monaco", renew: true, token: c1.token });
  assert.equal(renew.claimed, true);
  assert.equal(renew.renewed, true);
  assert.equal(renew.token, c1.token);
  const rel = await post("/rooms/claim/release", { id: "gp-monaco", token: c1.token });
  assert.equal(rel.ok, true);
  assert.equal(rel.active, null);
  await both(unlocked, "unlock after release");

  // Real players: pending -> live (online 1, pending false) -> online 2 -> empty.
  const alice = await openRoom("/room/gp-monaco", "alice");
  await both((m) => m.active?.id === "gp-monaco" && m.active?.online === 1 && m.active?.pending === false, "alice live");
  const bob = await openRoom("/room/gp-monaco", "bob");
  const [two] = await both((m) => m.active?.id === "gp-monaco" && m.active?.online === 2, "bob live");
  assert.deepEqual(two.rooms, [{ id: "gp-monaco", online: 2, phase: "lobby", inRace: false, hostReady: true, joinable: true }]);
  assert.equal((await rooms()).active?.online, 2);
  alice.close(); bob.close();
  await both(unlocked, "unlock after both leave");
  assert.deepEqual(await rooms(), { active: null, rooms: [], players: 2 });
  s1.ws.close();
  await s2.until((m) => m.players === 1, "players 1 push after a listener leaves", 2500);
  assert.equal((await rooms()).players, 1);
  s2.ws.close();
  await wait(15);
}

parallelChecks.push(check("/rooms/stream real time over deploy/dev_server.mjs: claim, refuse, renew, release, live players, empty", async () => {
  const port = await freePort();
  const dev = await serverOn("node", ["deploy/dev_server.mjs", "--site", site, "--disc", disc, "--port", String(port), "--quiet"], "[dev]",
    { F1CE_PRESENCE_MS: "35" });
  try { await streamScenario(port); } finally { dev.kill(); }
}));

parallelChecks.push(check("/rooms/stream real time over web/serve.py: same story, 409 JSON body, 426 without Upgrade", async () => {
  const port = await freePort();
  const ref = await serverOn("python3", ["web/serve.py", site, String(port)], "serving", { F1CE_PRESENCE_MS: "35" });
  try {
    const r426 = await fetch(`http://127.0.0.1:${port}/rooms/stream`);
    assert.equal(r426.status, 426);
    assert.equal(r426.headers.get("upgrade"), "websocket");
    await streamScenario(port);
  } finally { ref.kill(); }
}));

parallelChecks.push(check("web/serve.py: atomic /rooms/claim and truncated WebSocket frame handling", async () => {
  const port = await freePort();
  const ref = await serverOn("python3", ["web/serve.py", site, String(port)], "serving");
  const net = await import("node:net");
  try {
    const claim = (body) => fetch(`http://127.0.0.1:${port}/rooms/claim`, {
      method: "POST",
      headers: { "content-type": "application/json" },
      body: JSON.stringify(body),
    });
    const [r1, r2] = await Promise.all([
      claim({ kind: "gp", track: "monaco", id: "gp-monaco" }),
      claim({ kind: "prac", track: "suzuka", id: "fp:suzuka" }),
    ]);
    assert.equal(r1.headers.get("cross-origin-opener-policy"), "same-origin");
    assert.equal(r1.headers.get("cross-origin-embedder-policy"), "require-corp");
    const [j1, j2] = await Promise.all([r1.json(), r2.json()]);
    assert.equal(Number(j1.claimed) + Number(j2.claimed), 1);
    const winner = j1.claimed ? j1.active : j2.active;
    const loser = j1.claimed ? j2.active : j1.active;
    assert.equal(loser.id, winner.id);
    assert.equal(loser.track, winner.track);

    const bare = await fetch(`http://127.0.0.1:${port}/rooms/claim`, { method: "DELETE" });
    assert.equal((await bare.json()).active?.id, winner.id, "bare DELETE keeps a token claim");
    const token = j1.claimed ? j1.token : j2.token;
    const del = await fetch(`http://127.0.0.1:${port}/rooms/claim`, { method: "DELETE", body: JSON.stringify({ token }) });
    assert.equal((await del.json()).active, null);

    // Truncated 16-bit extended length WS frame must exit cleanly without poisoning /rooms
    await new Promise((resolve, reject) => {
      const sock = net.createConnection({ host: "127.0.0.1", port }, () => {
        sock.write(
          `GET /room HTTP/1.1\r\nHost: 127.0.0.1:${port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n` +
          "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n"
        );
      });
      sock.once("data", () => {
        sock.write(Buffer.from([0x82, 0x7e, 0x00])); // truncated 2-byte extended length (only 1 byte sent)
        sock.end();
      });
      sock.on("close", resolve);
      sock.on("error", reject);
    });

    const roomsAfter = await (await fetch(`http://127.0.0.1:${port}/rooms`)).json();
    assert.equal(roomsAfter.active, null);
  } finally {
    ref.kill();
  }
}));

await check("HEAD and conditional 304 skip R2 body stream via head(), and f1ce.js allows short worker cache", async () => {
  await writeFile(join(site, "f1ce.js"), "// js\n");
  let gets = 0;
  const wrappedBucket = {
    head: (k) => env.BUCKET.head(k),
    async get(k, opts) {
      gets++;
      return env.BUCKET.get(k, opts);
    },
  };
  const callW = (path, init) => worker.fetch(new Request(base + path, init), { ...env, BUCKET: wrappedBucket });
  const h = await callW("/f1ce.wasm", { method: "HEAD" });
  assert.equal(h.status, 200);
  assert.equal(gets, 0);
  const g1 = await callW("/f1ce.js");
  assert.equal(g1.status, 200);
  assert.equal(g1.headers.get("cache-control"), "no-cache");   // glue revalidates like its wasm: no 60 s old-js/new-wasm window after a deploy
  const etag = g1.headers.get("etag");
  await bodyOf(g1);
  assert.equal(gets, 1);
  const g304 = await callW("/f1ce.js", { headers: { "if-none-match": etag } });
  assert.equal(g304.status, 304);
  assert.equal(gets, 1);
  const weak304 = await callW("/f1ce.js", { headers: { "if-none-match": `"other", W/${etag}` } });
  assert.equal(weak304.status, 304);
  assert.equal(await weak304.text(), "");
  assert.equal(gets, 1);
});

await check("transient R2 failures retry once, return 503 on in-bounds failure, and keep 416 for OOB ranges", async () => {
  const chunk = new Uint8Array([10, 11, 12, 13, 14, 15]);
  await writeFile(join(disc, "USRDIR/retry.bin"), chunk);
  let attempt = 0;
  const flakyRetryBucket = {
    head: (k) => env.BUCKET.head(k),
    async get(k, opts) {
      attempt++;
      if (attempt === 1) throw new Error("transient R2 read failure");
      return env.BUCKET.get(k, opts);
    },
  };
  const ok = await worker.fetch(
    new Request(`${base}/PS3_GAME/USRDIR/retry.bin`, { headers: { range: "bytes=0-3" } }),
    { ...env, BUCKET: flakyRetryBucket },
  );
  assert.equal(ok.status, 206);
  assert.equal(ok.headers.get("content-range"), "bytes 0-3/6");
  assert.deepEqual([...await ok.bytes()], [10, 11, 12, 13]);

  const downBucket = {
    head: (k) => env.BUCKET.head(k),
    async get() { throw new Error("R2 down"); },
  };
  const err503 = await worker.fetch(
    new Request(`${base}/PS3_GAME/USRDIR/retry.bin`, { headers: { range: "bytes=0-3" } }),
    { ...env, BUCKET: downBucket },
  );
  assert.equal(err503.status, 503);
  assert.equal(err503.headers.get("retry-after"), "1");

  const oob416 = await worker.fetch(
    new Request(`${base}/PS3_GAME/USRDIR/retry.bin`, { headers: { range: "bytes=100-103" } }),
    { ...env, BUCKET: downBucket },
  );
  assert.equal(oob416.status, 416);
  assert.equal(oob416.headers.get("content-range"), "bytes */6");
});

await check("shell objects live at fixed URLs, so they always revalidate and are never immutable", async () => {
  // Ablation 2026-12-04: an agent fixing the weak-ETag 304 also made f1ce.wasm "max-age=31536000, immutable";
  // every deploy would then leave returning players on stale wasm. 304 revalidation is the cache, not max-age.
  for (const path of ["/", "/f1ce.wasm", "/f1ce.js", "/data_manifest.json"]) {
    const res = await call(path, { method: "HEAD" });
    const cc = res.headers.get("cache-control") || "";
    assert.ok(!/immutable/.test(cc), `${path}: ${cc}`);
    assert.ok(/no-cache|must-revalidate/.test(cc), `${path} must revalidate: ${cc}`);
  }
});

await check("f1ce*.wasm?v=<hex stamp> is immutable (V8 code cache) with br + COOP/COEP; bare, dirty and non-wasm stay no-cache", async () => {
  const IMM = "public, max-age=31536000, immutable";
  const br = { "accept-encoding": "gzip, deflate, br, zstd" };
  const res = await call("/f1ce.wasm?v=0123456789ab", { headers: br });
  assert.equal(res.status, 200);
  assert.equal(res.headers.get("cache-control"), IMM);
  assert.equal(res.headers.get("content-encoding"), "br");
  assert.equal(res.headers.get("content-type"), "application/wasm");
  assert.equal(res.headers.get("cross-origin-opener-policy"), "same-origin");
  assert.equal(res.headers.get("cross-origin-embedder-policy"), "require-corp");
  assert.deepEqual(new Uint8Array(brotliDecompressSync(await bodyOf(res))), wasm);
  const again = await call("/f1ce.wasm?v=0123456789ab", { headers: { ...br, "if-none-match": res.headers.get("etag") } });
  assert.equal(again.status, 304);
  assert.equal(again.headers.get("cache-control"), IMM);
  const plain = await call("/f1ce.wasm?v=0123456789ab");
  assert.equal(plain.headers.get("cache-control"), IMM);
  assert.equal(plain.headers.get("content-encoding"), null);
  assert.equal((await bodyOf(plain)).length, wasm.length);
  const part = await call("/f1ce.wasm?v=0123456789ab", { headers: { range: "bytes=0-99" } });
  assert.equal(part.status, 206);
  assert.equal(part.headers.get("cache-control"), IMM);
  await bodyOf(part);
  const head = await call("/f1ce.wasm?v=0123456789ab", { method: "HEAD" });
  assert.equal(head.headers.get("cache-control"), IMM);
  for (const path of ["/f1ce.wasm", "/f1ce.wasm?v=0123456789ab%2Bdirty", "/f1ce.wasm?v=abc", "/f1ce.wasm?v=zz23456789ab",
    "/f1ce.js?v=0123456789ab", "/shader_seed.bin?v=0123456789ab"]) {
    const r = await call(path, { headers: br });
    assert.equal(r.headers.get("cache-control"), "no-cache", path);
    await bodyOf(r);
  }
});

await check("zero-length object rejects suffix range with 416 bytes */0 (never 206 bytes 0--1/0 or 503)", async () => {
  await writeFile(join(site, "zero-suffix.bin"), Buffer.alloc(0));
  const res = await call("/zero-suffix.bin", { headers: { range: "bytes=-5" } });
  assert.equal(res.status, 416);
  assert.equal(res.headers.get("content-range"), "bytes */0");

  // Real Cloudflare R2 throws on ranged get() for 0-byte objects; catch path must consult head.size === 0 -> 416
  const throwingZeroBucket = {
    head: (k) => env.BUCKET.head(k),
    get: async (k, opts) => {
      if (opts?.range) throw new Error("R2 invalid range on 0-byte object");
      return env.BUCKET.get(k, opts);
    },
  };
  const res2 = await worker.fetch(
    new Request(`${base}/zero-suffix.bin`, { headers: { range: "bytes=-5" } }),
    { ...env, BUCKET: throwingZeroBucket },
  );
  assert.equal(res2.status, 416);
  assert.equal(res2.headers.get("content-range"), "bytes */0");
});

await check("renew:true on expired or missing claim never mints a fresh claim; pre-HELLO disconnect preserves token claim", async () => {
  const e = freshEnv();
  const post = (path, body) => worker.fetch(new Request(base + path, {
    method: "POST", headers: { "content-type": "application/json" }, body: JSON.stringify(body),
  }), e);
  const rooms = async () => (await worker.fetch(new Request(base + "/rooms"), e)).json();

  // Renew against empty server must fail with expired:true and leave /rooms unlocked
  const rEmpty = await (await post("/rooms/claim", { kind: "gp", track: "monaco", id: "gp-monaco", token: "stale", renew: true })).json();
  assert.equal(rEmpty.claimed, false);
  assert.equal(rEmpty.expired, true);
  assert.equal((await rooms()).active, null);

  // Token-protected claim must survive an unrelated/anonymous pre-HELLO socket disconnect on the same room
  const c = await (await post("/rooms/claim", { kind: "gp", track: "monaco", id: "gp-monaco" })).json();
  assert.equal(c.claimed, true);
  const ws = await worker.fetch(new Request(base + "/room/gp-monaco", { headers: { upgrade: "websocket" } }), e);
  assert.equal(ws.status, 101);
  ws.webSocket.server.emit("close", {});
  await e.ROOM.get("gp-monaco").regChain;
  assert.equal((await rooms()).active?.id, "gp-monaco");
  assert.equal((await rooms()).active?.pending, true);
});

parallelChecks.push(check("ws_local preserves text opcode across fragmented WebSocket continuation frames", async () => {
  const port = await freePort();
  const dev = await serverOn("node", ["deploy/dev_server.mjs", "--site", site, "--disc", disc, "--port", String(port), "--quiet"], "[dev]");
  const net = await import("node:net");
  try {
    const got = await new Promise((resolve, reject) => {
      const sock = net.connect(port, "127.0.0.1", () => {
        sock.write(`GET /rooms/stream HTTP/1.1\r\nHost: 127.0.0.1:${port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n`);
      });
      const mkFrame = (fin, op, str) => {
        const p = Buffer.from(str), mask = Buffer.from([1, 2, 3, 4]);
        const out = Buffer.alloc(6 + p.length);
        out[0] = (fin ? 0x80 : 0) | op; out[1] = 0x80 | p.length;
        mask.copy(out, 2);
        for (let i = 0; i < p.length; i++) out[6 + i] = p[i] ^ mask[i & 3];
        return out;
      };
      const done = (fn, arg) => { clearTimeout(timer); fn(arg); };
      const timer = setTimeout(() => { sock.destroy(); done(reject, new Error("no pong for fragmented text frame")); }, 2000);
      timer.unref?.();
      let buf = Buffer.alloc(0), upgraded = false;
      sock.on("data", (c) => {
        buf = Buffer.concat([buf, c]);
        if (!upgraded) {
          const i = buf.indexOf("\r\n\r\n");
          if (i < 0) return;
          upgraded = true;
          buf = buf.subarray(i + 4);
          // Fragmented text frame: {"type": + "ping"} across op=1 (fin=0) and op=0 (fin=1)
          sock.write(Buffer.concat([mkFrame(false, 1, '{"type":'), mkFrame(true, 0, '"ping"}')]));
        }
        if (buf.toString("utf8").includes('"pong"')) { sock.destroy(); done(resolve, true); }
      });
      sock.on("error", (err) => done(reject, err));
    });
    assert.equal(got, true);
  } finally { dev.kill(); }
}));

await check("F_READY starts 30s countdown on first ready, accelerates to 3s when all ready, and broadcasts F_START", async () => {
  const { RoomCore, frame, F_HELLO, F_READY, F_START, ROOM_MAGIC, ROOM_VERSION } = await import("./room.mjs");
  const clock = fakeClock();
  const room = new RoomCore("", () => {}, null, clock);
  room.countdownMs = 30_000;
  room.allReadyMs = 80;
  const rxA = [], rxB = [];
  const a = room.connect((f) => rxA.push(new Uint8Array(f)), () => {}, "a");
  const b = room.connect((f) => rxB.push(new Uint8Array(f)), () => {}, "b");
  const mkHello = (name) => {
    const body = new Uint8Array(56);
    const dv = new DataView(body.buffer);
    dv.setUint32(0, ROOM_MAGIC, true);
    dv.setUint32(4, ROOM_VERSION, true);
    body.set(new TextEncoder().encode(name), 8);
    return frame(F_HELLO, body);
  };
  assert.equal(room.message(a, mkHello("Alonso")), true);
  assert.equal(room.message(b, mkHello("ALO")), true);
  rxA.length = 0; rxB.length = 0;
  // First player presses Ready -> 30s countdown begins (~30000ms remaining)
  assert.equal(room.message(b, frame(F_READY, Uint8Array.of(1))), true);
  assert.equal(rxA.length, 1);
  assert.equal(rxA[0][4], F_READY);
  const rem1 = new DataView(rxA[0].buffer, rxA[0].byteOffset + 5).getUint32(0, true);
  assert.ok(rem1 > 25_000 && rem1 <= 30_000, `expected ~30s countdown, got ${rem1}`);
  // Second player also presses Ready -> accelerates to allReadyMs (80ms)
  rxA.length = 0; rxB.length = 0;
  assert.equal(room.message(a, frame(F_READY, Uint8Array.of(1))), true);
  const rem2 = new DataView(rxA[0].buffer, rxA[0].byteOffset + 5).getUint32(0, true);
  assert.ok(rem2 > 0 && rem2 <= 80, `expected accelerated countdown <= 80ms, got ${rem2}`);
  // Unreadying extends countdown back to 30s; re-readying accelerates and fires F_START
  rxA.length = 0;
  assert.equal(room.message(a, frame(F_READY, Uint8Array.of(0))), true);
  const rem3 = new DataView(rxA[0].buffer, rxA[0].byteOffset + 5).getUint32(0, true);
  assert.ok(rem3 > 25_000 && rem3 <= 30_000, `expected extended ~30s countdown on unready, got ${rem3}`);
  rxA.length = 0; rxB.length = 0;
  assert.equal(room.message(a, frame(F_READY, Uint8Array.of(1))), true);
  clock.advance(80);
  assert.ok(rxA.some((f) => f[4] === F_START), "host received F_START");
  assert.ok(rxB.some((f) => f[4] === F_START), "peer received F_START");
});

await check("RoomCore: round-robin addresses, ROOM_MAX=11, nonce ghost eviction, host flag, 10s HELLO timeout", async () => {
  const { RoomCore, frame, F_HELLO, F_WELCOME, F_REJECT, F_MEMBERS, ROOM_MAGIC, ROOM_VERSION } = await import("./room.mjs");
  const clock = fakeClock();
  const room = new RoomCore("", () => {}, null, { ...clock, helloTimeoutMs: 40 });
  const mk = (name, nonce = null, host = false) => {
    const body = new Uint8Array(nonce === null ? 56 : 65), dv = new DataView(body.buffer);
    dv.setUint32(0, ROOM_MAGIC, true); dv.setUint32(4, ROOM_VERSION, true);
    body.set(new TextEncoder().encode(name), 8);
    if (nonce !== null) { dv.setBigUint64(56, BigInt(nonce), true); body[64] = host ? 1 : 0; }
    return frame(F_HELLO, body);
  };
  const peer = (name) => {
    const p = { rx: [], closed: 0 };
    p.me = room.connect((f) => p.rx.push(new Uint8Array(f)), () => { p.closed++; room.leave(p.me); }, name);
    return p;
  };
  const addr = (p) => new DataView(p.rx.find((f) => f[4] === F_WELCOME).buffer, 5).getUint32(0, true) & 255;
  const ps = [];
  for (let i = 0; i < 11; i++) { const p = peer(`p${i}`); assert.equal(room.message(p.me, mk(`p${i}`)), true); ps.push(p); }
  assert.deepEqual(ps.map(addr), [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11]);
  const full = peer("p11");
  assert.equal(room.message(full.me, mk("p11")), false);
  assert.equal(full.rx[0][4], F_REJECT);
  assert.equal(new TextDecoder().decode(full.rx[0].subarray(5)).replace(/\0+$/, ""), "room full");
  room.leave(ps[1].me);   // frees .2; the next joiner gets .12 (round-robin), not .2
  const next = peer("next");
  assert.equal(room.message(next.me, mk("next", 0xabc, false)), true);
  assert.equal(addr(next), 12);
  assert.equal(room.hasHost, true, "legacy members count as hosts");
  // Same nonce: the ghost is closed and replaced, the member count does not grow, the others get one new list.
  ps[0].rx.length = 0;
  const again = peer("again");
  assert.equal(room.message(again.me, mk("again", 0xabc, false)), true);
  assert.equal(next.closed, 1);
  assert.equal(room.members.length, 11);
  assert.ok(!room.members.includes(next.me));
  assert.equal(ps[0].rx.filter((f) => f[4] === F_MEMBERS).length, 1);
  for (const p of [...ps, again]) room.leave(p.me);
  assert.equal(room.members.length, 0);
  const guest = peer("guest");
  assert.equal(room.message(guest.me, mk("guest", 5, false)), true);
  assert.equal(room.hasHost, false);
  room.leave(guest.me);
  // No HELLO within helloTimeoutMs: closed.
  const mute = peer("mute");
  clock.advance(39);
  assert.equal(mute.closed, 0);
  clock.advance(1);
  assert.equal(mute.closed, 1);
  assert.equal(mute.me.dead, true);
});

await check("Ready: a leave mid-countdown cancels it, and a second race starts again", async () => {
  const { RoomCore, frame, F_HELLO, F_READY, F_START, ROOM_MAGIC, ROOM_VERSION } = await import("./room.mjs");
  const clock = fakeClock();
  const room = new RoomCore("", () => {}, null, { ...clock, countdownMs: 60, allReadyMs: 20 });
  const mk = (name) => {
    const body = new Uint8Array(56), dv = new DataView(body.buffer);
    dv.setUint32(0, ROOM_MAGIC, true); dv.setUint32(4, ROOM_VERSION, true); body.set(new TextEncoder().encode(name), 8);
    return frame(F_HELLO, body);
  };
  const rx = { a: [], b: [] };
  const a = room.connect((f) => rx.a.push(f[4]), () => {}, "a"), b = room.connect((f) => rx.b.push(f[4]), () => {}, "b");
  room.message(a, mk("a")); room.message(b, mk("b"));
  room.message(b, frame(F_READY, Uint8Array.of(1)));
  room.leave(a);
  assert.equal(room.countdownEnd, 0);
  clock.advance(100);
  assert.ok(!rx.b.includes(F_START), "no F_START after the countdown was cancelled");
  const c = room.connect((f) => rx.a.push(f[4]), () => {}, "c");
  room.message(c, mk("c"));
  for (let race = 0; race < 2; race++) {
    rx.b.length = 0;
    room.message(b, frame(F_READY, Uint8Array.of(1)));
    room.message(c, frame(F_READY, Uint8Array.of(1)));
    clock.advance(60);
    assert.equal(rx.b.filter((t) => t === F_START).length, 1, `race ${race + 1} starts once`);
    assert.ok(room.members.every((m) => !m.ready), "ready flags reset after F_START");
  }
});

const roomKit = async (opts = {}) => {
  const mod = await import("./room.mjs");
  const room = new mod.RoomCore("", () => {}, null, opts);
  const mk = (name, nonce = null, host = false) => {
    const body = new Uint8Array(nonce === null ? 56 : 65), dv = new DataView(body.buffer);
    dv.setUint32(0, mod.ROOM_MAGIC, true); dv.setUint32(4, mod.ROOM_VERSION, true);
    body.set(new TextEncoder().encode(name), 8);
    if (nonce !== null) { dv.setBigUint64(56, BigInt(nonce), true); body[64] = host ? 1 : 0; }
    return mod.frame(mod.F_HELLO, body);
  };
  const join = (name, nonce = null, host = false) => {
    const p = { rx: [] };
    p.me = room.connect((f) => p.rx.push(new Uint8Array(f)), () => room.leave(p.me), name);
    assert.equal(room.message(p.me, mk(name, nonce, host)), true);
    p.rx.length = 0;
    return p;
  };
  // F_READY body: u32 remaining ms, u32 n, n * {u32 addr, u8 ready}, then n trailing presence bytes.
  const ready = (f) => {
    const b = f.subarray(5), v = new DataView(b.buffer, b.byteOffset, b.length), n = v.getUint32(4, true);
    return { rem: v.getUint32(0, true), ready: [...Array(n)].map((_, i) => b[8 + 5 * i + 4]), presence: [...b.subarray(8 + 5 * n)] };
  };
  return { ...mod, room, join, ready };
};

await check("F_SIGNAL: relays only to dst with src stamped; size, kind, self, unknown dst dropped; 64 per 10 s cap", async () => {
  const { room, join, frame, F_SIGNAL, SUBNET } = await roomKit();
  const a = join("a"), b = join("b"), c = join("c");
  a.rx.length = 0; b.rx.length = 0;
  const sig = (dst, kind, payload = [1, 2, 3]) => {
    const body = new Uint8Array(5 + payload.length);
    new DataView(body.buffer).setUint32(0, dst >>> 0, true); body[4] = kind; body.set(payload, 5);
    return frame(F_SIGNAL, body);
  };
  const B = (SUBNET | 2) >>> 0, A = (SUBNET | 1) >>> 0;
  assert.equal(room.message(a.me, sig(B, 1, [7, 8, 9])), true);
  assert.equal(b.rx.length, 1);
  assert.equal(c.rx.length, 0, "never broadcast");
  const got = b.rx[0];
  assert.equal(got[4], F_SIGNAL);
  assert.equal(new DataView(got.buffer, 5).getUint32(0, true), A, "src stamped from sender");
  assert.deepEqual([...got.subarray(9)], [1, 7, 8, 9]);
  b.rx.length = 0;
  room.message(a.me, sig(B, 0)); room.message(a.me, sig(B, 5));             // bad kind
  room.message(a.me, sig(A, 2));                                          // self
  room.message(a.me, sig((SUBNET | 9) >>> 0, 2));                         // nobody there
  room.message(a.me, sig(B, 3, new Uint8Array(8193)));                     // payload > 8192
  room.message(a.me, frame(F_SIGNAL, new Uint8Array(4)));                  // short
  assert.equal(b.rx.length + c.rx.length + a.rx.length, 0);
  room.message(a.me, sig(B, 3, new Uint8Array(8192)));
  assert.equal(b.rx.length, 1, "8192-byte payload relayed");
  assert.equal(b.rx[0].length, 5 + 5 + 8192);
  // Rate cap: 64 per 10 s window per member (the 8 above, valid or not, count); never closes the socket.
  b.rx.length = 0;
  const C = (SUBNET | 3) >>> 0;
  c.me.sigWindowStart = 0;
  for (let i = 0; i < 70; i++) assert.equal(room.message(c.me, sig(B, 3)), true);
  assert.equal(b.rx.length, 64);
  assert.equal(c.me.dead, false);
  c.me.sigWindowStart -= 10_000;   // window elapsed
  room.message(c.me, sig(B, 4));
  assert.equal(b.rx.length, 65);
  assert.equal(new DataView(b.rx[64].buffer, 5).getUint32(0, true), C);
});

await check("F_PING echoes the 8-byte body as F_PONG to the sender only; other lengths ignored", async () => {
  const { room, join, frame, F_PING, F_PONG } = await roomKit();
  const a = join("a"), b = join("b");
  a.rx.length = 0;
  const body = Uint8Array.of(1, 2, 3, 4, 0xaa, 0xbb, 0xcc, 0xdd);
  assert.equal(room.message(a.me, frame(F_PING, body)), true);
  assert.equal(a.rx.length, 1);
  assert.deepEqual([...a.rx[0]], [9, 0, 0, 0, F_PONG, ...body]);
  assert.equal(b.rx.length, 0);
  room.message(a.me, frame(F_PING, new Uint8Array(7)));
  room.message(a.me, frame(F_PING, new Uint8Array(9)));
  assert.equal(a.rx.length, 1);
});

await check("F_PRESENCE: trailing presence bytes, booting clears ready and blocks the fast countdown, booting host holds F_START", async () => {
  const clock = fakeClock();
  const { room, join, ready, frame, F_READY, F_PRESENCE, F_START, BOOT_CAP_MS } = await roomKit({ ...clock, countdownMs: 120, allReadyMs: 30 });
  const host = join("host", 1, true), g = join("guest", 2, false), h = join("late", 3, false);
  const pres = (p, st) => room.message(p.me, frame(F_PRESENCE, Uint8Array.of(st)));
  const rdy = (p, on = 1) => room.message(p.me, frame(F_READY, Uint8Array.of(on)));
  // Defaults: everyone in lobby (1); trailing bytes follow the member order.
  rdy(g);
  assert.deepEqual(ready(host.rx.at(-1)).presence, [1, 1, 1]);
  // Invalid presence frames are ignored.
  const before = host.rx.length;
  room.message(h.me, frame(F_PRESENCE, Uint8Array.of(3)));
  room.message(h.me, frame(F_PRESENCE, Uint8Array.of(1, 1)));
  assert.equal(host.rx.length, before);
  // A booting member is not ready and blocks "all ready".
  rdy(h);
  pres(h, 0);
  let r = ready(host.rx.at(-1));
  assert.deepEqual(r.presence, [1, 1, 0]);
  assert.deepEqual(r.ready, [0, 1, 0]);
  rdy(h);   // F_READY while booting does not stick
  assert.deepEqual(ready(host.rx.at(-1)).ready, [0, 1, 0]);
  rdy(host);
  r = ready(host.rx.at(-1));
  assert.ok(r.rem > 30, `fresh booter keeps the long countdown, got ${r.rem}`);
  // Booter reaches lobby and readies: fast countdown -> F_START.
  pres(h, 1); rdy(h);
  r = ready(host.rx.at(-1));
  assert.ok(r.rem > 0 && r.rem <= 30, `all lobby ready -> fast, got ${r.rem}`);
  clock.advance(80);
  assert.equal(host.rx.filter((f) => f[4] === F_START).length, 1);
  // Booting host: the countdown expires but F_START is held until the host reaches the lobby.
  for (const p of [host, g, h]) p.rx.length = 0;
  pres(host, 0);
  rdy(g);
  clock.advance(180);
  assert.equal(g.rx.filter((f) => f[4] === F_START).length, 0, "held while host boots");
  r = ready(g.rx.at(-1));
  assert.ok(r.rem > 15_000 && r.rem <= BOOT_CAP_MS, `held until the boot cap, got ${r.rem}`);
  pres(host, 1);
  r = ready(g.rx.at(-1));
  assert.ok(r.rem > 30 && r.rem <= 120, `host in lobby -> the countdown starts over, got ${r.rem}`);
  clock.advance(180);
  assert.equal(g.rx.filter((f) => f[4] === F_START).length, 1, "starts once the host is in the lobby");
  // Racing clears ready too.
  rdy(g); pres(g, 2);
  r = ready(g.rx.at(-1));
  assert.deepEqual(r.presence, [1, 2, 1]);
  assert.deepEqual(r.ready, [0, 0, 0]);
  assert.equal(room.countdownEnd, 0);
  for (const p of [host, g, h]) room.leave(p.me);
});

await check("$rooms: hostless rooms never lock, keep the host's claim; stale entries expire at 45s; live rooms heartbeat", async () => {
  const e = freshEnv();
  const reg = e.ROOM.get("$rooms");
  const postReg = (qs) => reg.fetch(new Request(`https://internal/__registry?${qs}`, { method: "POST" }));
  const rooms = async () => (await worker.fetch(new Request(base + "/rooms"), e)).json();
  const claim = await (await worker.fetch(new Request(base + "/rooms/claim", { method: "POST", body: JSON.stringify({ track: "imola" }) }), e)).json();
  await postReg("id=gp-imola&online=1&kind=gp&track=imola&hasHost=0");
  assert.equal(reg.claim?.token, claim.token, "a non-host join keeps the host's claim");
  assert.equal((await rooms()).active?.pending, true);
  await postReg("id=gp-imola&online=0&kind=gp&track=imola&hasHost=0");
  assert.equal(reg.claim?.token, claim.token, "a lone non-host leaving keeps the host's claim");
  await worker.fetch(new Request(base + "/rooms/claim", { method: "DELETE", body: JSON.stringify({ token: claim.token }) }), e);
  await postReg("id=gp-monza&online=2&kind=gp&track=monza&hasHost=0");
  const hostless = await rooms();
  assert.equal(hostless.active, null);
  assert.deepEqual(hostless.rooms, [{ id: "gp-monza", online: 2, phase: "hostless", inRace: false, hostReady: false, joinable: false }]);
  // Joining the hostless room is admitted without a claim; another lobby can be claimed.
  const admit = await reg.fetch(new Request("https://internal/__admit?id=gp-monza&kind=gp&track=monza", { method: "POST" }));
  assert.equal((await admit.json()).admitted, true);
  assert.equal(reg.claim, null);
  await postReg("id=gp-spa&online=1&kind=gp&track=spa");
  assert.equal((await rooms()).active?.id, "gp-spa");
  const realNow = Date.now;
  try {
    const t0 = realNow();
    Date.now = () => t0 + 25_001;
    const stale = await rooms();
    assert.equal(stale.active, null, "an entry not heard from in 25s no longer locks");
    assert.deepEqual(stale.rooms, []);
  } finally { Date.now = realNow; }
  // A live RoomObject arms a 15s heartbeat while online and clears it when empty.
  const roomObj = e.ROOM.get("gp-hb");
  roomObj.roomId = "gp-hb";
  roomObj.core.members.push({ isHost: true });
  roomObj.republish();
  assert.ok(roomObj.heartbeat, "heartbeat armed while online");
  roomObj.core.members.length = 0;
  roomObj.republish();
  assert.equal(roomObj.heartbeat, null, "heartbeat cleared at online=0");
  await roomObj.regChain;
});

await check("Worker /room/<id>/info carries track; Ready countdown reads F1CE_READY_* env", async () => {
  const e = freshEnv();
  e.F1CE_READY_COUNTDOWN_MS = "1234"; e.F1CE_READY_ALL_MS = "56";
  const info = await (await worker.fetch(new Request(base + "/room/gp-spa/info"), e)).json();
  assert.deepEqual(info, { online: 0, track: "spa", members: [] });
  const obj = e.ROOM.get("gp-spa");
  assert.equal(obj.core.countdownMs, 1234);
  assert.equal(obj.core.allReadyMs, 56);
});

await check("RoomCore: F_VOTE / F_TRACK voting, conflicting tie-break, post-race auto-rotation, F_ROLE migration, and racing/hostless F_START guards", async () => {
  const { RoomCore, frame, F_HELLO, F_READY, F_PRESENCE, F_START, F_VOTE, F_TRACK, F_ROLE, ROOM_MAGIC, ROOM_VERSION } = await import("./room.mjs");
  const room = new RoomCore("", () => {}, null, { countdownMs: 120, allReadyMs: 30, track: "monaco" });
  const mkCap = (name, nonce, host) => {
    const body = new Uint8Array(65), dv = new DataView(body.buffer);
    dv.setUint32(0, ROOM_MAGIC, true); dv.setUint32(4, ROOM_VERSION, true);
    body.set(new TextEncoder().encode(name), 8);
    dv.setBigUint64(56, BigInt(nonce), true);
    body[64] = (host ? 1 : 0) | 2;
    return frame(F_HELLO, body);
  };
  const join = (name, nonce, host) => {
    const p = { rx: [] };
    p.me = room.connect((f) => p.rx.push(new Uint8Array(f)), () => room.leave(p.me), name);
    assert.equal(room.message(p.me, mkCap(name, nonce, host)), true);
    return p;
  };
  const parseTrack = (f) => ({ cal: f[5], mode: f[6], voters: f[7] });
  const a = join("ALO", 1, true), b = join("MSC", 2, false), c = join("RAI", 3, false);
  // Joiners with capTrack receive initial F_TRACK (Monaco = 7)
  assert.equal(parseTrack(a.rx.find((f) => f[4] === F_TRACK)).cal, 7);
  // Conflicting votes: B votes Monza (15), A (host) votes Suzuka (17) -> host tie-break picks 17
  a.rx.length = 0; b.rx.length = 0; c.rx.length = 0;
  room.message(b.me, frame(F_VOTE, Uint8Array.of(15)));
  assert.equal(room.trackCal, 15);
  room.message(a.me, frame(F_VOTE, Uint8Array.of(17)));
  assert.equal(room.trackCal, 17, "host tie-break wins 1-1 tie");
  // C votes Monza (15) -> 2-1 majority picks Monza (15)
  room.message(c.me, frame(F_VOTE, Uint8Array.of(15)));
  assert.equal(room.trackCal, 15, "2-1 majority overrides host vote");
  assert.equal(room.trackName, "monza");
  assert.equal(parseTrack(a.rx.at(-1)).voters, 3);
  // While anyone is racing (presence=2), Ready in lobby must NOT start a race
  room.message(b.me, frame(F_PRESENCE, Uint8Array.of(2)));
  room.message(a.me, frame(F_READY, Uint8Array.of(1)));
  room.message(c.me, frame(F_READY, Uint8Array.of(1)));
  assert.equal(room.countdownEnd, 0, "no countdown while another driver is still racing");
  // Once B finishes and returns to lobby, post-race auto-rotation advances Monza (15) -> Suzuka (17)
  a.rx.length = 0;
  room.message(b.me, frame(F_PRESENCE, Uint8Array.of(1)));
  assert.equal(room.trackCal, 17, "post-race auto-rotation advanced monza -> suzuka");
  assert.equal(parseTrack(a.rx.find((f) => f[4] === F_TRACK)).mode, 1);
  // Host leaves -> room becomes hostless -> F_START blocked; B sends F_ROLE(1) on migration -> hasHost restored!
  room.leave(a.me);
  assert.equal(room.hasHost, false);
  room.message(b.me, frame(F_READY, Uint8Array.of(1)));
  room.message(c.me, frame(F_READY, Uint8Array.of(1)));
  assert.equal(room.countdownEnd, 0, "hostless room must never start countdown");
  room.message(b.me, frame(F_ROLE, Uint8Array.of(1)));
  assert.equal(room.hasHost, true, "F_ROLE(1) promotes migrated host");
  assert.ok(room.countdownEnd > 0, "migrated host re-enables countdown");
  room.leave(b.me); room.leave(c.me);
});

await check("PracticeCore: leave broadcasts immediate leave frame with name to remaining peers", async () => {
  const { PracticeCore } = await import("./practice.mjs");
  const core = new PracticeCore({ durationMs: 60_000, setTimer: () => 1, clearTimer: () => {} });
  const rxA = [], rxB = [];
  const a = core.connect((m) => rxA.push(JSON.parse(m)), () => {}, { name: "ALO" });
  const b = core.connect((m) => rxB.push(JSON.parse(m)), () => {}, { name: "MSC" });
  rxA.length = 0;
  core.leave(b);
  assert.deepEqual(rxA, [{ type: "leave", id: b.id, name: "MSC" }]);
  core.leave(a);
});

await check("GP phase / inRace / hostReady / joinable propagate through /rooms and /rooms/stream; capTrack joins get initial F_READY", async () => {
  const { frame, F_HELLO, F_READY, F_PRESENCE, F_TRACK, ROOM_MAGIC, ROOM_VERSION } = await import("./room.mjs");
  const e = freshEnv();
  const rooms = async () => (await worker.fetch(new Request(base + "/rooms"), e)).json();
  const streamMsgs = [];
  const streamRes = await worker.fetch(new Request(base + "/rooms/stream", { headers: { upgrade: "websocket" } }), e);
  const streamSrv = streamRes.webSocket.server;
  streamSrv.out = { send: (m) => streamMsgs.push(JSON.parse(m)), close: () => {} };

  // Pending claim exposes booting / not inRace / hostReady:false / joinable:true
  const claim = await (await worker.fetch(new Request(base + "/rooms/claim", {
    method: "POST", headers: { "content-type": "application/json" }, body: JSON.stringify({ kind: "gp", track: "monza", id: "gp-monza" }),
  }), e)).json();
  assert.equal(claim.active.phase, "booting");
  assert.equal(claim.active.inRace, false);
  assert.equal(claim.active.hostReady, false);
  assert.equal(claim.active.joinable, true);

  const mkCap = (name, nonce, host) => {
    const body = new Uint8Array(65), dv = new DataView(body.buffer);
    dv.setUint32(0, ROOM_MAGIC, true); dv.setUint32(4, ROOM_VERSION, true);
    body.set(new TextEncoder().encode(name), 8);
    dv.setBigUint64(56, BigInt(nonce), true);
    body[64] = (host ? 1 : 0) | 2;
    return frame(F_HELLO, body);
  };
  const sendFrame = (srv, buf) => srv.emit("message", { data: buf.buffer.slice(buf.byteOffset, buf.byteOffset + buf.byteLength) });

  // Host joins and enters booting -> lobby -> countdown -> racing -> lobby
  const hRes = await worker.fetch(new Request(base + "/room/gp-monza", { headers: { upgrade: "websocket" } }), e);
  const hSrv = hRes.webSocket.server;
  const hRx = [];
  hSrv.out = { send: (f) => hRx.push(new Uint8Array(f)), close: () => {} };
  sendFrame(hSrv, mkCap("Host", 101, true));
  const roomObj = e.ROOM.get("gp-monza");
  await roomObj.regChain;
  assert.ok(hRx.some((f) => f[4] === F_TRACK), "capTrack host got F_TRACK");
  assert.ok(hRx.some((f) => f[4] === F_READY), "capTrack host got initial F_READY");
  assert.equal((await rooms()).active.phase, "lobby");
  assert.equal((await rooms()).active.hostReady, true);

  sendFrame(hSrv, frame(F_PRESENCE, Uint8Array.of(0)));
  await roomObj.regChain;
  assert.equal((await rooms()).active.phase, "booting");
  assert.equal((await rooms()).active.hostReady, false);
  assert.equal(streamMsgs.at(-1).active.phase, "booting");

  // Guest with capTrack joins while host is booting -> immediately sees host presence=0 in initial F_READY
  const gRes = await worker.fetch(new Request(base + "/room/gp-monza", { headers: { upgrade: "websocket" } }), e);
  const gSrv = gRes.webSocket.server;
  const gRx = [];
  gSrv.out = { send: (f) => gRx.push(new Uint8Array(f)), close: () => {} };
  sendFrame(gSrv, mkCap("Guest", 102, false));
  await roomObj.regChain;
  const initReady = gRx.find((f) => f[4] === F_READY);
  assert.ok(initReady, "capTrack guest received initial F_READY on join");
  const initBody = initReady.subarray(5);
  const initN = new DataView(initBody.buffer, initBody.byteOffset).getUint32(4, true);
  assert.deepEqual([...initBody.subarray(8 + 5 * initN)], [0, 1], "guest sees [host=booting, guest=lobby]");

  // Host reaches lobby -> phase becomes lobby, hostReady true
  sendFrame(hSrv, frame(F_PRESENCE, Uint8Array.of(1)));
  await roomObj.regChain;
  assert.equal((await rooms()).active.phase, "lobby");
  assert.equal((await rooms()).active.hostReady, true);
  assert.equal(streamMsgs.at(-1).active.phase, "lobby");

  // Guest presses Ready -> phase becomes countdown
  sendFrame(gSrv, frame(F_READY, Uint8Array.of(1)));
  await roomObj.regChain;
  assert.equal((await rooms()).active.phase, "countdown");
  assert.equal((await rooms()).active.joinable, true);
  assert.equal(streamMsgs.at(-1).active.phase, "countdown");

  // Host enters racing -> phase becomes racing, inRace true, joinable false
  sendFrame(hSrv, frame(F_PRESENCE, Uint8Array.of(2)));
  await roomObj.regChain;
  const racingSnap = await rooms();
  assert.equal(racingSnap.active.phase, "racing");
  assert.equal(racingSnap.active.inRace, true);
  assert.equal(racingSnap.active.joinable, false);
  assert.equal(streamMsgs.at(-1).active.inRace, true);
  assert.equal(streamMsgs.at(-1).active.joinable, false);

  // Host returns to lobby -> phase back to lobby, inRace false, joinable true
  sendFrame(hSrv, frame(F_PRESENCE, Uint8Array.of(1)));
  await roomObj.regChain;
  const backSnap = await rooms();
  assert.equal(backSnap.active.phase, "lobby");
  assert.equal(backSnap.active.inRace, false);
  assert.equal(backSnap.active.joinable, true);
  assert.equal(streamMsgs.at(-1).active.phase, "lobby");

  hSrv.emit("close", {});
  gSrv.emit("close", {});
  await roomObj.regChain;
  streamSrv.emit("close", {});
});

await check("RoomCore: host LAN beacon cache & instant replay on non-host broadcast K_DGRAM, TTL, cap, and clear", async () => {
  const { RoomCore, frame, F_HELLO, F_PACKET, F_PRESENCE, ROOM_MAGIC, ROOM_VERSION, SUBNET } = await import("./room.mjs");
  const room = new RoomCore("", () => {});
  const mk = (name, nonce, host) => {
    const body = new Uint8Array(65), dv = new DataView(body.buffer);
    dv.setUint32(0, ROOM_MAGIC, true); dv.setUint32(4, ROOM_VERSION, true);
    body.set(new TextEncoder().encode(name), 8);
    dv.setBigUint64(56, BigInt(nonce), true);
    body[64] = (host ? 1 : 0) | 2;
    return frame(F_HELLO, body);
  };
  const dgram = (dst, sport, dport, payload = [0x42, 0x43]) => {
    const b = new Uint8Array(13 + payload.length), dv = new DataView(b.buffer);
    dv.setUint32(4, dst >>> 0, true);
    b[8] = 1; // K_DGRAM
    dv.setUint16(9, sport, true);
    dv.setUint16(11, dport, true);
    b.set(payload, 13);
    return frame(F_PACKET, b);
  };
  const rxH = [], rxG = [];
  const host = room.connect((f) => rxH.push(new Uint8Array(f)), () => {}, "host");
  assert.equal(room.message(host, mk("Host", 1, true)), true);
  // Host broadcasts 10 distinct sport:dport beacons before guest joins -> capped at 8
  for (let i = 0; i < 10; i++) room.message(host, dgram(0xffffffff, 4000 + i, 5000 + i, [i]));
  assert.equal(room.hostBeacons.size, 8);
  assert.ok(!room.hostBeacons.has("4000:5000") && !room.hostBeacons.has("4001:5001"), "oldest 2 evicted");

  // Guest joins and sends a discovery broadcast K_DGRAM -> immediately receives all 8 cached beacons with host addr stamped
  const guest = room.connect((f) => rxG.push(new Uint8Array(f)), () => {}, "guest");
  assert.equal(room.message(guest, mk("Guest", 2, false)), true);
  rxG.length = 0; rxH.length = 0;
  room.message(guest, dgram((SUBNET | 255) >>> 0, 6000, 5002, [0x99]));
  assert.equal(rxH.filter((f) => f[4] === F_PACKET).length, 1, "guest probe still forwarded to host");
  const replayed = rxG.filter((f) => f[4] === F_PACKET);
  assert.equal(replayed.length, 8, "all 8 cached host beacons replayed immediately");
  const stampedSrc = new DataView(replayed[0].buffer, replayed[0].byteOffset + 5).getUint32(0, true);
  assert.equal(stampedSrc, host.addr, "replayed beacon carries host virtual IP");

  // Entering racing clears cached beacons
  room.message(host, frame(F_PRESENCE, Uint8Array.of(2)));
  assert.equal(room.hostBeacons.size, 0, "raceInProgress clears host beacons");
  // Back to lobby, host advertises again, then leaves -> beacons cleared
  room.message(host, frame(F_PRESENCE, Uint8Array.of(1)));
  room.message(host, dgram(0xffffffff, 4100, 5100, [7]));
  assert.equal(room.hostBeacons.size, 1);
  room.leave(host);
  assert.equal(room.hostBeacons.size, 0, "host leave clears host beacons");
  room.leave(guest);
});

await check("PracticeCore: single-track room skips rotation clock; connect() replays fresh (<5s) peer poses immediately", async () => {
  let nowMs = 2_000_000;
  const timers = new Map();
  let nextId = 1;
  const core = new PracticeCore({
    tracks: ["monza"],
    durationMs: 600_000,
    now: () => nowMs,
    setTimer: (fn, ms) => { const id = nextId++; timers.set(id, { fn, at: nowMs + ms }); return id; },
    clearTimer: (id) => { timers.delete(id); },
  });
  const rxA = [], rxB = [], rxC = [];
  const a = core.connect((m) => rxA.push(JSON.parse(m)), () => {}, { name: "A" });
  assert.equal(timers.size, 0, "single-track practice room never arms rotation timer");
  assert.equal(rxA[0].endsAt, null);
  core.message(a, JSON.stringify({ type: "pose", x: 10, y: 1, z: -20, yaw: 0.5, speed: 210, lap: 2 }));

  nowMs += 2_000; // 2s old (< 5s): fresh pose replayed right after session
  const b = core.connect((m) => rxB.push(JSON.parse(m)), () => {}, { name: "B" });
  assert.equal(rxB.length, 2);
  assert.equal(rxB[0].type, "session");
  assert.equal(rxB[1].type, "pose");
  assert.equal(rxB[1].id, a.id);
  assert.equal(rxB[1].x, 10);

  nowMs += 4_000; // A's pose is now 6s old (>= 5s): stale, not replayed
  const c = core.connect((m) => rxC.push(JSON.parse(m)), () => {}, { name: "C" });
  assert.equal(rxC.length, 1);
  assert.equal(rxC[0].type, "session");
  core.leave(a); core.leave(b); core.leave(c);
});

await check("publishRegistry coalesces rapid updates behind an in-flight POST and staleTimer prunes expired entries", async () => {
  const delayedEnv = { BUCKET: env.BUCKET };
  const realRoomNs = durableNamespace(RoomObject, delayedEnv);
  let releaseFirst;
  const firstGate = new Promise((r) => { releaseFirst = r; });
  const sentSeqs = [];
  delayedEnv.ROOM = {
    idFromName: (n) => realRoomNs.idFromName(n),
    get: (id) => {
      const obj = realRoomNs.get(id);
      if (id !== "$rooms") return obj;
      return {
        fetch: async (req) => {
          if (req.method === "POST" && new URL(req.url).pathname === "/__registry") {
            const seq = Number(new URL(req.url).searchParams.get("seq"));
            sentSeqs.push(seq);
            if (sentSeqs.length === 1) await firstGate;
          }
          return obj.fetch(req);
        },
      };
    },
  };
  const roomObj = realRoomNs.get("gp-coalesce");
  roomObj.roomId = "gp-coalesce";
  roomObj.core.members.push({ isHost: true, presence: 1 });
  roomObj.republish(); // seq 1 in flight
  roomObj.republish(); // seq 2 queued
  roomObj.republish(); // seq 3 overwrites seq 2
  roomObj.republish(); // seq 4 overwrites seq 3
  releaseFirst();
  await roomObj.regChain;
  assert.deepEqual(sentSeqs, [1, 4], "middle updates coalesced, only first + latest delivered");
  roomObj.core.members.length = 0;
  roomObj.republish();
  await roomObj.regChain;
});

await check("Straggler peer still in PRESENCE_RACING does not lock GP phase when host returns to PRESENCE_LOBBY", async () => {
  const { frame, F_HELLO, F_PRESENCE, ROOM_MAGIC, ROOM_VERSION } = await import("./room.mjs");
  const e = freshEnv();
  const rooms = async () => (await worker.fetch(new Request(base + "/rooms"), e)).json();
  const streamMsgs = [];
  const streamRes = await worker.fetch(new Request(base + "/rooms/stream", { headers: { upgrade: "websocket" } }), e);
  const streamSrv = streamRes.webSocket.server;
  streamSrv.out = { send: (m) => streamMsgs.push(JSON.parse(m)), close: () => {} };

  const mkCap = (name, nonce, host) => {
    const body = new Uint8Array(65), dv = new DataView(body.buffer);
    dv.setUint32(0, ROOM_MAGIC, true); dv.setUint32(4, ROOM_VERSION, true);
    body.set(new TextEncoder().encode(name), 8);
    dv.setBigUint64(56, BigInt(nonce), true);
    body[64] = (host ? 1 : 0) | 2;
    return frame(F_HELLO, body);
  };
  const sendFrame = (srv, buf) => srv.emit("message", { data: buf.buffer.slice(buf.byteOffset, buf.byteOffset + buf.byteLength) });

  const hSrv = (await worker.fetch(new Request(base + "/room/gp-monaco", { headers: { upgrade: "websocket" } }), e)).webSocket.server;
  const gSrv = (await worker.fetch(new Request(base + "/room/gp-monaco", { headers: { upgrade: "websocket" } }), e)).webSocket.server;
  hSrv.out = { send: () => {}, close: () => {} };
  gSrv.out = { send: () => {}, close: () => {} };
  sendFrame(hSrv, mkCap("Host", 201, true));
  sendFrame(gSrv, mkCap("Peer", 202, false));
  const roomObj = e.ROOM.get("gp-monaco");
  await roomObj.regChain;

  // Both enter race
  sendFrame(hSrv, frame(F_PRESENCE, Uint8Array.of(2)));
  sendFrame(gSrv, frame(F_PRESENCE, Uint8Array.of(2)));
  await roomObj.regChain;
  assert.equal(roomObj.core.raceInProgress, true);
  assert.equal((await rooms()).active.phase, "racing");
  assert.equal((await rooms()).active.joinable, false);

  // Host returns to MasterLobby while straggler peer stays on Results (PRESENCE_RACING)
  streamMsgs.length = 0;
  sendFrame(hSrv, frame(F_PRESENCE, Uint8Array.of(1)));
  await roomObj.regChain;
  assert.equal(roomObj.core.raceInProgress, false, "raceInProgress cleared as soon as host returns to lobby");
  const snap = await rooms();
  assert.equal(snap.active.phase, "lobby");
  assert.equal(snap.active.inRace, false);
  assert.equal(snap.active.joinable, true);
  assert.equal(streamMsgs.at(-1)?.active?.phase, "lobby");
  assert.equal(streamMsgs.at(-1)?.active?.inRace, false);
  assert.equal(streamMsgs.at(-1)?.active?.joinable, true);

  hSrv.emit("close", {});
  gSrv.emit("close", {});
  await roomObj.regChain;
  streamSrv.emit("close", {});
});

await check("Host F_PRESENCE(0) clears cached hostBeacons so joiners never get stale LAN beacons", async () => {
  const { RoomCore, frame, F_HELLO, F_PACKET, F_PRESENCE, ROOM_MAGIC, ROOM_VERSION, SUBNET } = await import("./room.mjs");
  const room = new RoomCore("", () => {});
  const mk = (name, nonce, host) => {
    const body = new Uint8Array(65), dv = new DataView(body.buffer);
    dv.setUint32(0, ROOM_MAGIC, true); dv.setUint32(4, ROOM_VERSION, true);
    body.set(new TextEncoder().encode(name), 8);
    dv.setBigUint64(56, BigInt(nonce), true);
    body[64] = (host ? 1 : 0) | 2;
    return frame(F_HELLO, body);
  };
  const dgram = (dst, sport, dport, payload = [0x42]) => {
    const b = new Uint8Array(13 + payload.length), dv = new DataView(b.buffer);
    dv.setUint32(4, dst >>> 0, true);
    b[8] = 1;
    dv.setUint16(9, sport, true);
    dv.setUint16(11, dport, true);
    b.set(payload, 13);
    return frame(F_PACKET, b);
  };
  const rxG = [];
  const host = room.connect(() => {}, () => {}, "host");
  const guest = room.connect((f) => rxG.push(new Uint8Array(f)), () => {}, "guest");
  assert.equal(room.message(host, mk("Host", 1, true)), true);
  room.message(host, dgram(0xffffffff, 4200, 5200, [1, 2]));
  assert.equal(room.hostBeacons.size, 1);

  // Host backs out of MasterLobby to Home (F_PRESENCE(0)) -> beacons cleared immediately
  room.message(host, frame(F_PRESENCE, Uint8Array.of(0)));
  assert.equal(room.hostBeacons.size, 0);

  // Guest joins and sends a broadcast probe -> receives no stale cached beacons
  assert.equal(room.message(guest, mk("Guest", 2, false)), true);
  rxG.length = 0;
  room.message(guest, dgram((SUBNET | 255) >>> 0, 6200, 5200, [9]));
  assert.equal(rxG.filter((f) => f[4] === F_PACKET).length, 0, "no stale beacons replayed after host backed out");
  room.leave(host);
  room.leave(guest);
});

await check("GET /room/<id>/info?track= never mutates room state and rejects invalid track strings", async () => {
  const e = { ...env, ROOM: durableNamespace(RoomObject, env) };
  const r1 = await worker.fetch(new Request(base + "/room/info-safe/info?track=suzuka"), e);
  assert.equal(r1.status, 200);
  assert.equal((await r1.json()).track, "suzuka");
  const r2 = await worker.fetch(new Request(base + "/room/info-safe/info"), e);
  assert.equal((await r2.json()).track, "bahrain", "GET /info did not persist ?track=");
  const r3 = await worker.fetch(new Request(base + "/room/info-safe/info?track=../../evil%20x"), e);
  assert.equal((await r3.json()).track, "bahrain", "invalid track query rejected");
});

await check("private gate normalizes //evil.com/?key= redirect to same-origin path", async () => {
  const pe = { ...env, F1CE_PRIVATE: "1", F1CE_SITE_KEY: "s3cr3t" };
  const r = await worker.fetch(new Request("https://f1champs.cc//evil.com/?key=s3cr3t"), pe);
  assert.equal(r.status, 302);
  assert.equal(r.headers.get("location"), "/evil.com/");
});

await check("storeBeacon returns 503 on transient TELEMETRY R2 put failure", async () => {
  const te = { ...env, TELEMETRY: { put: async () => { throw new Error("r2 unavailable"); } } };
  const r = await worker.fetch(new Request(base + "/crash", {
    method: "POST",
    headers: { "content-type": "application/json" },
    body: JSON.stringify({ format: "fce-funnel-1", ev: "open" }),
  }), te);
  assert.equal(r.status, 503);
});

await check("RoomCore ghost eviction cleans stale votes and failed F_WELCOME resets empty room state", async () => {
  const { RoomCore, frame, F_HELLO, F_PRESENCE, F_VOTE, ROOM_MAGIC, ROOM_VERSION } = await import("./room.mjs");
  const room = new RoomCore("", () => {});
  const mk = (name, nonce, host) => {
    const body = new Uint8Array(65), dv = new DataView(body.buffer);
    dv.setUint32(0, ROOM_MAGIC, true); dv.setUint32(4, ROOM_VERSION, true);
    body.set(new TextEncoder().encode(name), 8);
    dv.setBigUint64(56, BigInt(nonce), true);
    body[64] = (host ? 1 : 0) | 2;
    return frame(F_HELLO, body);
  };
  const h1 = room.connect(() => {}, () => {}, "h1");
  assert.equal(room.message(h1, mk("Host", 77, true)), true);
  room.message(h1, frame(F_VOTE, Uint8Array.of(9))); // vote Canada
  room.message(h1, frame(F_PRESENCE, Uint8Array.of(2))); // raceInProgress = true
  assert.equal(room.raceInProgress, true);
  // Same nonce reconnects, evicts h1, then F_WELCOME send fails -> room becomes empty and raceInProgress resets
  const h2 = room.connect(() => { throw new Error("broken pipe"); }, () => {}, "h2");
  assert.equal(room.message(h2, mk("Host", 77, true)), false);
  assert.equal(room.members.length, 0);
  assert.equal(room.raceInProgress, false, "raceInProgress cleared after ghost eviction + failed welcome");
});

// ---- Presence (players = open /rooms/stream sockets) and the host tag shown in active.host.
const streamOpen = async (e) => {
  const res = await worker.fetch(new Request(base + "/rooms/stream", { headers: { upgrade: "websocket" } }), e);
  const srv = res.webSocket.server, msgs = [];
  srv.out = { send: (m) => msgs.push(JSON.parse(m)), close: () => {} };
  for (const m of srv.pending.splice(0)) msgs.push(JSON.parse(m)); // the hello went out before the test attached
  return { srv, msgs };
};
const roomsOf = async (e) => (await worker.fetch(new Request(base + "/rooms"), e)).json();
const sleepMs = (ms) => new Promise((r) => setTimeout(r, ms));

await check("players = open /rooms/stream sockets: in GET /rooms, the hello and every frame; joins and leaves coalesce into one push", async () => {
  const e = freshEnv({ F1CE_PRESENCE_MS: "25" });
  assert.equal((await roomsOf(e)).players, 0);
  const a = await streamOpen(e);
  assert.equal(a.msgs[0].type, "rooms");
  assert.equal(a.msgs[0].players, 1, "hello counts the new socket");
  assert.equal((await roomsOf(e)).players, 1);

  // Three listeners arrive in the same instant: GET /rooms is exact at once, the stream pushes ONE frame after PRESENCE_MS.
  const [b, c, d] = [await streamOpen(e), await streamOpen(e), await streamOpen(e)];
  assert.equal((await roomsOf(e)).players, 4);
  assert.equal(d.msgs[0].players, 4);
  assert.equal(a.msgs.length, 1, "no per-arrival frame");
  await sleepMs(45);
  assert.equal(a.msgs.length, 2, "exactly one coalesced push for three arrivals");
  assert.equal(a.msgs[1].players, 4);
  assert.ok(a.msgs[1].seq > a.msgs[0].seq);
  assert.equal(b.msgs.at(-1).players, 4);

  // A leave is pushed the same way; error + close on one socket counts once.
  c.srv.emit("error", {});
  c.srv.emit("close", {});
  assert.equal((await roomsOf(e)).players, 3);
  await sleepMs(45);
  assert.equal(a.msgs.at(-1).players, 3);
  assert.equal(a.msgs.length, 3);
  assert.equal(c.msgs.at(-1).players, 4, "a closed listener gets nothing further");

  // A "refresh" reply carries it too; a listener whose send throws is dropped from the count.
  a.srv.emit("message", { data: JSON.stringify({ type: "refresh" }) });
  assert.equal(a.msgs.at(-1).players, 3);
  b.srv.out = { send: () => { throw new Error("reset by peer"); }, close: () => {} };
  await worker.fetch(new Request(base + "/rooms/claim", { method: "POST", body: JSON.stringify({ kind: "gp", track: "monza", id: "gp-monza" }) }), e);
  assert.equal((await roomsOf(e)).players, 2, "dead listener evicted by the failed push");
  await sleepMs(45);
  assert.equal(a.msgs.at(-1).players, 2);
  for (const x of [a, d]) x.srv.emit("close", {});
  assert.equal((await roomsOf(e)).players, 0);
});

await check("active.host: claim tag first, then the room's own host name; sanitized, never sticky on an unnamed successor", async () => {
  const e = freshEnv();
  const stream = await streamOpen(e);
  const reg = e.ROOM.get("$rooms");
  const postReg = (qs) => reg.fetch(new Request(`https://internal/__registry?${qs}`, { method: "POST" }));
  const claim = await (await worker.fetch(new Request(base + "/rooms/claim", { method: "POST",
    body: JSON.stringify({ kind: "gp", track: "monza", id: "gp-monza", tag: "  ALO<b>%$ " }) }), e)).json();
  assert.equal(claim.active.host, "ALOb", "claim tag is cleaned (markup and symbols out)");
  assert.equal((await roomsOf(e)).active.host, "ALOb");
  assert.equal(stream.msgs.at(-1).active.host, "ALOb", "stream frames carry it");
  const longTag = await (await worker.fetch(new Request(base + "/rooms/claim", { method: "POST",
    body: JSON.stringify({ kind: "gp", track: "monza", id: "gp-monza", renew: true, token: claim.token, tag: "x".repeat(40) }) }), e)).json();
  assert.equal(longTag.active.host, "ALOb", "a renewal never rewrites the tag");

  // The room's first publish without a name keeps the claim's tag; once it names its host, that name wins.
  await postReg("id=gp-monza&online=1&kind=gp&track=monza&hasHost=1&phase=lobby");
  assert.equal((await roomsOf(e)).active.host, "ALOb");
  await postReg("id=gp-monza&online=1&kind=gp&track=monza&hasHost=1&phase=lobby&host=Max%20Verstappen%20the%20Great");
  const named = (await roomsOf(e)).active;
  assert.equal(named.host, "Max Verstappen");   // 15 chars
  assert.equal(stream.msgs.at(-1).active.host, "Max Verstappen");
  // A new host with no name must not inherit the previous one's tag.
  await postReg("id=gp-monza&online=1&kind=gp&track=monza&hasHost=1&phase=lobby&host=");
  assert.equal((await roomsOf(e)).active.host, "");
  await postReg("id=gp-monza&online=0&kind=gp&track=monza");

  // End to end through the real objects: a GP host's HELLO name, a Free Practice player's ?name=.
  const ws = await worker.fetch(new Request(base + "/room/gp-spa", { headers: { upgrade: "websocket" } }), e);
  ws.webSocket.server.out = { send: () => {}, close: () => {} };
  const h = FRAME(1, HELLO("Ayrton"));
  ws.webSocket.server.emit("message", { data: h.buffer.slice(h.byteOffset, h.byteOffset + h.byteLength) });
  await e.ROOM.get("gp-spa").regChain;
  assert.equal((await roomsOf(e)).active.host, "Ayrton");
  ws.webSocket.server.emit("close", {});
  await e.ROOM.get("gp-spa").regChain;
  assert.equal((await roomsOf(e)).active, null);
  const prac = await worker.fetch(new Request(base + "/practice/suzuka?name=Bob", { headers: { upgrade: "websocket" } }), e);
  prac.webSocket.server.out = { send: () => {}, close: () => {} };
  await e.PRACTICE.get("fp:suzuka").regChain;
  assert.equal((await roomsOf(e)).active.host, "Bob");
  prac.webSocket.server.emit("close", {});
});

// ---- Usernames: POST /names/claim, GET /names/check (one "$names" Durable Object, SHA-256 of the token at rest).
await check("/names: claim, idempotent reclaim, case-insensitive taken, invalid, rename releases, check, tokens never leak", async () => {
  const e = freshEnv();
  let n = 0;
  const ipOf = () => `10.1.0.${++n}`; // each client its own address: this check is not about the rate limit
  const claim = (body, ip = ipOf(), env2 = e) => worker.fetch(new Request(base + "/names/claim", { method: "POST",
    headers: { "content-type": "application/json", "cf-connecting-ip": ip }, body: typeof body === "string" ? body : JSON.stringify(body) }), env2);
  const chk = (name, ip = ipOf(), env2 = e) => worker.fetch(new Request(base + "/names/check?name=" + encodeURIComponent(name), { headers: { "cf-connecting-ip": ip } }), env2);
  const J = async (res) => ({ status: res.status, ...(await res.json()) });

  const a = await claim({ name: "Alo_1" });
  assert.equal(a.status, 200);
  assert.equal(a.headers.get("cross-origin-opener-policy"), "same-origin");
  assert.equal(a.headers.get("cache-control"), "no-store");
  assert.match(a.headers.get("content-type"), /^application\/json/);
  const A = await a.json();
  assert.equal(A.ok, true);
  assert.equal(A.name, "Alo_1");
  assert.match(A.token, /^[0-9a-f]{32}$/, "128-bit token");

  // Check: lowercase key, display case kept elsewhere; free names are available.
  assert.deepEqual(await J(await chk("alo_1")), { status: 200, ok: true, name: "alo_1", available: false });
  assert.deepEqual(await J(await chk("ALO_1")), { status: 200, ok: true, name: "ALO_1", available: false });
  assert.deepEqual(await J(await chk("Other.9")), { status: 200, ok: true, name: "Other.9", available: true });
  assert.equal((await chk("ab")).status, 400);
  assert.deepEqual(await J(await chk("bad name!")), { status: 400, ok: false, error: "invalid" });
  assert.equal((await chk("x".repeat(16))).status, 400);
  assert.equal((await chk("")).status, 400);
  assert.equal((await chk("Álo_9")).status, 400);
  assert.equal((await worker.fetch(new Request(base + "/names/check"), e)).status, 400);
  assert.equal((await worker.fetch(new Request(base + "/names/check?name=free_one", { method: "HEAD" }), e)).status, 200);

  // At rest: the lowercase key holds the display name and the token's SHA-256, never the token.
  const store = e.ROOM.get("$names").state.storage;
  const row = await store.get("n:alo_1");
  const sha = async (t) => [...new Uint8Array(await crypto.subtle.digest("SHA-256", new TextEncoder().encode(t)))].map((b) => b.toString(16).padStart(2, "0")).join("");
  assert.deepEqual(row, { name: "Alo_1", h: await sha(A.token) });
  assert.notEqual(row.h, A.token);
  assert.equal(await store.get(`t:${A.token}`), undefined);

  // Same token, same name: 200 and the same token; a case change is allowed and shows.
  assert.deepEqual(await J(await claim({ name: "Alo_1", token: A.token })), { status: 200, ok: true, name: "Alo_1", token: A.token });
  assert.deepEqual(await J(await claim({ name: "ALO_1", token: A.token })), { status: 200, ok: true, name: "ALO_1", token: A.token });
  assert.equal((await store.get("n:alo_1")).name, "ALO_1");

  // Taken for anyone else, whatever the case, with no token, a forged token or another player's token; nothing leaks.
  const B = await (await claim({ name: "Bravo9" })).json();
  const forged = "0".repeat(32);
  for (const body of [{ name: "alo_1" }, { name: "ALO_1", token: forged }, { name: "aLo_1", token: B.token }]) {
    const t = await claim(body);
    assert.equal(t.status, 409);
    const text = await t.text();
    assert.deepEqual(JSON.parse(text), { ok: false, error: "taken" });
    assert.ok(!text.includes(A.token) && !text.includes(B.token));
  }
  assert.equal((await store.get("n:bravo9")).name, "Bravo9", "a failed claim changes nothing");
  assert.equal(await store.get("n:alo_1").then((r) => r.h), await sha(A.token));

  // Rename: one name per token. The old one is free at once, the new one is taken, the token stays.
  assert.deepEqual(await J(await claim({ name: "Charlie", token: A.token })), { status: 200, ok: true, name: "Charlie", token: A.token });
  assert.equal((await (await chk("alo_1")).json()).available, true);
  assert.equal((await (await chk("charlie")).json()).available, false);
  assert.equal(await store.get("n:alo_1"), undefined);
  const reuse = await J(await claim({ name: "Alo_1" }));
  assert.equal(reuse.status, 200);
  assert.notEqual(reuse.token, A.token, "a free name goes to whoever asks next, with a new token");
  // The renamed token still owns Charlie, and the previous owner cannot walk back into Alo_1.
  assert.equal((await claim({ name: "Alo_1", token: A.token })).status, 409);

  // An unknown but well-formed token is never adopted: the server mints its own.
  const stranger = await J(await claim({ name: "Delta_4", token: forged }));
  assert.equal(stranger.status, 200);
  assert.match(stranger.token, /^[0-9a-f]{32}$/);
  assert.notEqual(stranger.token, forged);
  // A malformed token is ignored like an absent one.
  assert.equal((await J(await claim({ name: "Echo_5", token: "not-a-token" }))).status, 200);

  // Invalid: syntax, types, bad JSON, empty body, over the 512-byte cap.
  for (const body of [{ name: "ab" }, { name: "a b c" }, { name: "x".repeat(16) }, { name: 12345 }, { name: "Álo_9" }, { name: "n@me" }, {}, [], "null", "{nope", ""]) {
    const bad = await J(await claim(body));
    assert.deepEqual([bad.status, bad.ok, bad.error], [400, false, "invalid"], JSON.stringify(body));
  }
  assert.deepEqual(await J(await claim({ name: "Foxtrot", pad: "x".repeat(600) })), { status: 413, ok: false, error: "too_big" });
  for (const ok of ["abc", "A".repeat(15), "a.b-c_d", "123"]) assert.equal((await claim({ name: ok })).status, 200, ok);

  // Methods, the private gate, no storage binding.
  const wrong = [["GET", "/names/claim", "POST"], ["DELETE", "/names/claim", "POST"], ["POST", "/names/check", "GET, HEAD"], ["PUT", "/names/check", "GET, HEAD"]];
  for (const [method, path, allow] of wrong) {
    const r = await worker.fetch(new Request(base + path, { method, body: method === "GET" ? undefined : "{}" }), e);
    assert.equal(r.status, 405, `${method} ${path}`);
    assert.equal(r.headers.get("allow"), allow);
    assert.equal(r.headers.get("cache-control"), "no-store");
  }
  const priv = { ...e, F1CE_PRIVATE: "1", F1CE_SITE_KEY: "s3cret" };
  assert.equal((await claim({ name: "Golf_7" }, ipOf(), priv)).status, 403);
  assert.equal((await chk("Golf_7", ipOf(), priv)).status, 403);
  assert.equal((await chk("Golf_7")).status, 200);
  assert.equal((await chk("Golf_7", ipOf(), { BUCKET: env.BUCKET })).status, 503);
});

await check("/names: simultaneous claims of one name have exactly one winner; names survive the object being evicted", async () => {
  const e = freshEnv();
  const claim = (name, i) => worker.fetch(new Request(base + "/names/claim", { method: "POST",
    headers: { "cf-connecting-ip": `10.2.0.${i}` }, body: JSON.stringify({ name }) }), e);
  const res = await Promise.all([0, 1, 2, 3, 4, 5].map((i) => claim(["Race_1", "race_1", "RACE_1"][i % 3], i)));
  const codes = res.map((r) => r.status).sort();
  assert.deepEqual(codes, [200, 409, 409, 409, 409, 409]);
  const winner = await res.find((r) => r.status === 200).json();

  // Eviction: a brand-new object over the same storage still knows the name and recognises the token.
  const old = e.ROOM.get("$names");
  const reborn = new RoomObject(old.state, e);
  const again = await reborn.fetch(new Request("https://internal/__names/claim", { method: "POST",
    headers: { "cf-connecting-ip": "10.2.1.1" }, body: JSON.stringify({ name: "race_1", token: winner.token }) }));
  assert.deepEqual(await again.json(), { ok: true, name: "race_1", token: winner.token });
  const other = await reborn.fetch(new Request("https://internal/__names/check?name=RACE_1", { headers: { "cf-connecting-ip": "10.2.1.2" } }));
  assert.equal((await other.json()).available, false);
});

await check("/names: per-IP token buckets (10 claims, 60 checks a minute) answer 429 slow_down, refill, and never mix addresses", async () => {
  const e = freshEnv();
  const realNow = Date.now;
  let fakeNow = 50_000_000;
  Date.now = () => fakeNow;
  try {
    const claim = (ip, name = "Rate_1", token) => worker.fetch(new Request(base + "/names/claim", { method: "POST",
      headers: { "cf-connecting-ip": ip }, body: JSON.stringify({ name, token }) }), e);
    const chk = (ip) => worker.fetch(new Request(base + "/names/check?name=Rate_1", { headers: { "cf-connecting-ip": ip } }), e);
    const first = await (await claim("7.7.7.7")).json();
    for (let i = 1; i < 10; i++) assert.equal((await claim("7.7.7.7", "Rate_1", first.token)).status, 200, `claim ${i + 1}`);
    const slow = await claim("7.7.7.7", "Rate_1", first.token);
    assert.equal(slow.status, 429);
    assert.deepEqual(await slow.json(), { ok: false, error: "slow_down" });
    assert.ok(Number(slow.headers.get("retry-after")) >= 1);
    assert.equal(slow.headers.get("cross-origin-embedder-policy"), "require-corp");
    assert.equal((await claim("8.8.8.8", "Rate_2")).status, 200, "another address has its own bucket");
    assert.equal((await chk("7.7.7.7")).status, 200, "checks have their own bucket");
    fakeNow += 5_900;
    assert.equal((await claim("7.7.7.7", "Rate_1", first.token)).status, 429, "not yet one token back");
    fakeNow += 200; // 6.1 s of a 10/min bucket = one claim
    assert.equal((await claim("7.7.7.7", "Rate_1", first.token)).status, 200);
    assert.equal((await claim("7.7.7.7", "Rate_1", first.token)).status, 429);

    for (let i = 0; i < 60; i++) assert.equal((await chk("9.9.9.9")).status, 200, `check ${i + 1}`);
    assert.equal((await chk("9.9.9.9")).status, 429);
    fakeNow += 60_000;
    assert.equal((await chk("9.9.9.9")).status, 200, "a minute later the bucket is full again");
    // Junk the Worker rejects before the object (bad syntax) costs the object nothing: no bucket spent.
    for (let i = 0; i < 80; i++) assert.equal((await worker.fetch(new Request(base + "/names/check?name=x", { headers: { "cf-connecting-ip": "6.6.6.6" } }), e)).status, 400);
    assert.equal((await worker.fetch(new Request(base + "/names/check?name=fine_one", { headers: { "cf-connecting-ip": "6.6.6.6" } }), e)).status, 200);
  } finally { Date.now = realNow; }
});

await check("audit regressions: ready-countdown anti-stall, host-reconnect race unlock, claim 413/track validation, PracticeCore cap+rate-limit", async () => {
  // 1. Ready-countdown cannot be stalled past baseCountdownEnd by F_READY(0) in the last allReadyMs window.
  const realNow = Date.now;
  let fakeNow = 90_000_000;
  Date.now = () => fakeNow;
  try {
    const core = new RoomCore("", () => {}, null, { countdownMs: 30_000, allReadyMs: 3_000 });
    const h = core.connect(() => {}, () => {}, "h"), g = core.connect(() => {}, () => {}, "g");
    const mkHello = (name, nonce, host) => {
      const b = new Uint8Array(65), dv = new DataView(b.buffer);
      dv.setUint32(0, ROOM_MAGIC, true); dv.setUint32(4, ROOM_VERSION, true);
      b.set(new TextEncoder().encode(name), 8);
      dv.setBigUint64(56, BigInt(nonce), true);
      b[64] = host ? 3 : 2;
      return frame(F_HELLO, b);
    };
    assert.equal(core.message(h, mkHello("HOST", 1, true)), true);
    assert.equal(core.message(g, mkHello("GUEST", 2, false)), true);
    core.message(h, frame(F_READY, Uint8Array.of(1)));
    const baseEnd = core.countdownEnd;
    assert.equal(baseEnd, fakeNow + 30_000);
    fakeNow += 28_000; // 2s left (<= allReadyMs=3s)
    core.message(g, frame(F_READY, Uint8Array.of(0)));
    assert.equal(core.countdownEnd, baseEnd, "no-op F_READY(0) must not push countdownEnd past baseCountdownEnd");
    fakeNow += 2_001;
    core.message(g, frame(F_READY, Uint8Array.of(0)));
    assert.equal(core.countdownEnd, baseEnd, "cannot reset baseCountdownEnd while countdown active");

    // 2. Host WS reconnect with same nonce followed by F_PRESENCE(LOBBY) unlocks raceInProgress.
    core.message(h, frame(F_PRESENCE, Uint8Array.of(PRESENCE_RACING)));
    assert.equal(core.raceInProgress, true);
    const h2 = core.connect(() => {}, () => {}, "h2");
    assert.equal(core.message(h2, mkHello("HOST", 1, true)), true);
    assert.equal(core.raceInProgress, true, "reconnect alone does not prematurely end race");
    core.message(h2, frame(F_PRESENCE, Uint8Array.of(PRESENCE_LOBBY)));
    assert.equal(core.raceInProgress, false, "host reporting LOBBY after reconnect unlocks raceInProgress");
    core.clearCountdown();
  } finally { Date.now = realNow; }

  // 3. /rooms/claim & release cap oversized bodies (413) and /room upgrade sanitizes invalid ?track=.
  const e = freshEnv();
  const big = "x".repeat(2048);
  const rClaim = await worker.fetch(new Request(base + "/rooms/claim", { method: "POST", body: big }), e);
  assert.equal(rClaim.status, 413);
  assert.equal(rClaim.headers.get("cross-origin-embedder-policy"), "require-corp");
  const rRel = await worker.fetch(new Request(base + "/rooms/claim/release", { method: "POST", body: big }), e);
  assert.equal(rRel.status, 413);
  const wsBadTrack = await worker.fetch(new Request(base + "/room/gp-monaco?track=" + encodeURIComponent("BAD TRACK <script>"), { headers: { upgrade: "websocket" } }), e);
  assert.equal(wsBadTrack.status, 101);
  const snap = await (await worker.fetch(new Request(base + "/rooms"), e)).json();
  assert.equal(snap.active.track, "monaco", "invalid ?track= falls back cleanly");

  // 4. PracticeCore enforces max 16 players and caps oversized/spam frames before JSON.parse.
  const pc = new PracticeCore({ tracks: ["bahrain"], durationMs: 60_000, now: () => 1000 });
  const peers = [];
  for (let i = 0; i < 16; i++) peers.push(pc.connect(() => {}, () => {}, { name: "P" + i }));
  assert.equal(pc.players.size, 16);
  let closed17 = false;
  const p17 = pc.connect(() => {}, () => { closed17 = true; }, { name: "P17" });
  assert.equal(p17.dead, true);
  assert.equal(closed17, true);
  assert.equal(pc.players.size, 16);
  let relayed = 0;
  const pc2 = new PracticeCore({ tracks: ["bahrain"], durationMs: 60_000, poseBurst: 2, poseRatePerSec: 1, now: () => 1000 });
  const a = pc2.connect(() => {}, () => {}, { name: "A" });
  pc2.connect((m) => { if (m.includes('"pose"')) relayed++; }, () => {}, { name: "B" });
  pc2.message(a, "x".repeat(3000)); // oversized ignored
  pc2.message(a, "not-json-1");     // spends token 1
  pc2.message(a, "not-json-2");     // spends token 2
  pc2.message(a, JSON.stringify({ type: "pose", x: 1, y: 2, z: 3 })); // bucket empty -> dropped
  assert.equal(relayed, 0, "non-pose spam consumes tokens before JSON.parse");
});

await Promise.all(parallelChecks);
await rm(root, { recursive: true, force: true });

const total = passed + failures.length;
const ms = Math.round(performance.now() - suiteStart);
const ok = failures.length === 0 && total > 0;
if (quiet) {
  console.log(`${ok ? "PASS" : "FAIL"} test_worker: ${passed}/${total} checks (${ms}ms)`);
} else {
  console.log(`\n${passed} passed, ${failures.length} failed (${ms}ms)`);
}
if (!ok) process.exitCode = 1;
