// One Worker serves the page shell and the disc, both read from R2.
//   / -> index.html; /f1ce.js /f1ce.wasm /data_manifest.json -> shell objects at the bucket root; /PS3_GAME/<path> -> disc
//   objects; /room* /rooms /practice* -> Durable Objects; POST /perf -> dropped; POST /crash -> private R2 TELEMETRY.
// Threads need COOP/COEP on every answer or SharedArrayBuffer is undefined and the game never starts. Big files need
// exact 206s: the game reads the disc in 1 MiB blocks and rejects anything else (src/wasm/data_range.cpp read_range),
// so a Range answer is never widened or merged. No game data lives in this file or this directory.
import { PracticeCore } from "./practice.mjs";
import { RoomCore, ipStr } from "./room.mjs";
import { HOW_IT_WORKS_HTML, HOW_IT_WORKS_MD, FAQ_HTML, FAQ_MD } from "./seo_pages.mjs";
const ISOLATION = { "cross-origin-opener-policy": "same-origin", "cross-origin-embedder-policy": "require-corp",
  "cross-origin-resource-policy": "same-origin", "x-content-type-options": "nosniff" };
const TYPES = {
  ".html": "text/html; charset=utf-8", ".js": "text/javascript; charset=utf-8",
  ".mjs": "text/javascript; charset=utf-8", ".json": "application/json", ".wasm": "application/wasm",
  ".css": "text/css; charset=utf-8", ".png": "image/png", ".svg": "image/svg+xml", ".ico": "image/x-icon",
  ".jpg": "image/jpeg", ".webp": "image/webp", ".txt": "text/plain; charset=utf-8", ".xml": "application/xml",
  ".webmanifest": "application/manifest+json",
};
// src/wasm/public/*: what crawlers, link previews and other sites fetch. Cross-origin readable (an <img> of og.jpg on
// another page is a no-cors load that CORP same-origin would block) and cached for an hour.
const PUBLIC = new Set(["robots.txt", "sitemap.xml", "llms.txt", "site.webmanifest", "og.jpg", "load.webp", "favicon.ico",
  "favicon-48.png", "favicon-96.png", "icon-180.png", "icon-192.png", "icon-512.png"]);
const NO_STORE = { "cache-control": "no-store" };
const warn = (what, error) => console.warn(`[fce] ${what}: ${error?.message || error}`);
// Cloudflare rewrites our ETag to W/"..." on compressed answers and browsers replay that weak validator, so exact
// equality against R2's strong httpEtag always missed and forced full 52 MB wasm re-downloads on reload (RFC 9110 §8.8.3.2).
const tagOf = (v) => String(v ?? "").trim().replace(/^W\//i, "");
const isStale = (noneMatch, etag) => {
  if (!noneMatch || !etag) return false;
  if (noneMatch.trim() === "*") return true;
  const want = tagOf(etag);
  return noneMatch.split(",").some((tag) => tagOf(tag) === want);
};
// The extension decides, not rclone's metadata MIME guess; metadata is only a fallback for an unknown extension.
function typeFor(key, metadata) {
  const dot = key.lastIndexOf(".");
  const known = dot > key.lastIndexOf("/") && TYPES[key.slice(dot).toLowerCase()];
  return known || metadata?.contentType || "application/octet-stream";
}
// Mirrors web/serve.py: the shell and the manifest stay fresh after a rebuild, the disc never changes.
const cacheFor = (key) => {
  if (key.startsWith("PS3_GAME/")) return "public, max-age=86400, immutable";
  if (PUBLIC.has(key)) return "public, max-age=3600";
  return "no-cache";
};
// f1ce*.wasm?v=<build stamp>: a URL that names one build, so it may be cached for good. V8 only keeps a wasm module's
// compiled code (its code cache) for a cacheable answer, which no-cache is not. The bare URL keeps revalidating; a
// "+dirty" or malformed stamp is not a version (two dirty builds share one stamp) and stays no-cache too.
const IMMUTABLE = "public, max-age=31536000, immutable";
const VERSIONED = new Set(["f1ce.wasm", "f1ce_online.wasm"]);
const isVersioned = (key, url) => VERSIONED.has(key) && /^[0-9a-f]{8,64}$/i.test(url.searchParams.get("v") || "");
// "/" -> "index.html"; anything else -> the path without its slash. Traversal and empty segments are refused here.
function keyFor(pathname) {
  let path;
  try { path = decodeURIComponent(pathname); } catch { return null; } // malformed escape: 400
  if (path === "/") return "index.html";
  if (!path.startsWith("/") || path.includes("\\") || /[\u0000-\u001f]/.test(path)) return null;
  const parts = path.slice(1).split("/");
  return parts.every((part) => part && part !== "." && part !== "..") ? path.slice(1) : null;
}
// "bytes=0-1023" -> {start, end}; "bytes=-500" -> {suffix}; "bytes=1000-" -> {start, end: null}; null = not a single
// range we understand -> whole object (RFC 9110). Parsed before the size is known: one R2 get({ range }), no head().
function parseRange(value) {
  const m = /^bytes=(\d*)-(\d*)$/.exec(String(value ?? "").trim());
  if (!m) return null;
  const [, first, last] = m;
  if (first === "") {
    const n = Number(last);
    return Number.isSafeInteger(n) && n > 0 ? { suffix: n } : null;
  }
  const start = Number(first);
  if (!Number.isSafeInteger(start)) return null;
  if (last === "") return { start, end: null };
  const end = Number(last);
  return Number.isSafeInteger(end) && end >= start ? { start, end } : null;
}

function reply(status, body, extra = {}) {
  return new Response(body, { status, headers: { ...ISOLATION, "content-type": "text/plain; charset=utf-8", ...extra } });
}
// Anonymous crash (fce-crash-1) and funnel (fce-funnel-1) beacons from the page (src/wasm/index.html beacon) -> private R2
// optional TELEMETRY R2 bucket, one object per beacon, YYYY-MM-DD/ and funnel/YYYY-MM-DD/ (UTC). No IP and no headers are kept,
// only the country Cloudflare gives. Without the TELEMETRY binding (local dev, self-hosts) a valid beacon is accepted and dropped.
// Hardened against abuse (tools/qa_break.mjs): the body is read with a 32 KiB cap (a 100 MB POST never reaches memory),
// only the fields the page sends are kept, each with its own type and length (a typed-garbage beacon cannot break
// deploy/read_telemetry.sh), and BEACON_LIMIT (Workers rate limit, keyed by the connecting address, never stored) caps one
// address at 30 beacons a minute: a real visit sends at most 5, a flood would be one R2 write per POST.
const FUNNEL_EVENTS = ["open", "run", "stop", "left", "gate", "perf"];   // gate: a phone the mobile pause turned away; perf: smoothness after the curtain
const BEACON_STR = { format: 16, v: 40, build: 40, engine: 40, sid: 64, image: 16, quality: 16, os: 16, br: 16, ev: 8, reason: 120, stop: 400,
  state: 8, at: 16, ua: 300, screen: 40, ref: 80, arm: 4 };   // arm: the page canary arm (rd | c)
// m_* = boot phases in ms since the page started (index.html bootMarks), frames = frames presented by the funnel's end,
// p_* = smoothness after the curtain (ev perf: seconds, median and 10th pct fps, seconds under 25 fps, seconds with a
// frame >= 100 ms, longest frame ms, its second, the second the track file opened (-1 none), hitch seconds before
// it), pc = KHR_parallel_shader_compile; gpu (BEACON_LIST) = the WebGL renderer, on crashes and on funnel ends
const BEACON_NUM = ["t", "tr", "load_ms", "n", "cores", "mem", "m_wasm", "m_host", "m_flip", "m_start", "m_prel", "m_pipe", "frames",
  "p_secs", "p_fps", "p_fps10", "p_low", "p_hitch", "p_worst", "p_wat", "p_track", "p_mhitch"],
  BEACON_BOOL = ["mobile", "had", "coi", "coarse", "framed", "sw", "pc"];
const BEACON_LIST = { gpu: 4, tail: 40 };
function cleanBeacon(j) {
  const o = {};
  for (const [k, n] of Object.entries(BEACON_STR)) if (typeof j[k] === "string") o[k] = j[k].slice(0, n);
  for (const k of BEACON_NUM) if (Number.isFinite(j[k])) o[k] = j[k];
  for (const k of BEACON_BOOL) if (typeof j[k] === "boolean") o[k] = j[k];
  for (const [k, n] of Object.entries(BEACON_LIST)) if (Array.isArray(j[k])) o[k] = j[k].filter((x) => typeof x === "string").slice(-n).map((x) => x.slice(0, 400));
  return o;
}
async function readCapped(request, cap) {
  if (Number(request.headers.get("content-length")) > cap) return null;
  if (!request.body) return "";
  const reader = request.body.getReader(), parts = [];
  let n = 0;
  for (;;) {
    const { done, value } = await reader.read();
    if (done) break;
    n += value.byteLength;
    if (n > cap) { await reader.cancel(); return null; }
    parts.push(value);
  }
  const all = new Uint8Array(n);
  let at = 0;
  for (const p of parts) { all.set(p, at); at += p.byteLength; }
  return new TextDecoder().decode(all);
}
// Player feedback (fce-feedback-1): the player types only words, the rest is what the page already knows. Unknown fields
// are never stored, a known field with the wrong type or text outside 1..600 is a 400. On top of BEACON_LIMIT, one
// address gets 5 messages a minute per isolate (best effort, in memory only, the address is never stored).
const FEEDBACK_STR = { v: 40, build: 40, engine: 40, sid: 64, state: 32, ua: 300 };
const FEEDBACK_PER_MIN = 5, feedbackHits = new Map();
const oneLine = (s) => s.replace(/[\t\n\r\u2028\u2029]+/g, " ").replace(/[\u0000-\u001f\u007f-\u009f\u200e\u200f\u202a-\u202e\u2066-\u2069]/g, "").trim();
function cleanFeedback(j) {
  if (typeof j.text !== "string") return null;
  const text = oneLine(j.text);
  if (!text.length || text.length > 600) return null;
  if (!["menu", "race", "crash"].includes(j.where)) return null;
  const o = { format: "fce-feedback-1", text, where: j.where };
  for (const [k, n] of Object.entries(FEEDBACK_STR)) {
    if (j[k] == null) continue;
    if (typeof j[k] !== "string") return null;
    o[k] = oneLine(j[k]).slice(0, n);
  }
  if (j.t != null) { if (!Number.isFinite(j.t)) return null; o.t = j.t; }
  return o;
}
function feedbackAllowed(ip, now = Date.now()) {
  if (feedbackHits.size >= 4096) feedbackHits.clear();
  const recent = (feedbackHits.get(ip) || []).filter((t) => now - t < 60000);
  const ok = recent.length < FEEDBACK_PER_MIN;
  if (ok) recent.push(now);
  feedbackHits.set(ip, recent);
  return ok;
}
async function storeBeacon(request, env) {
  const body = await readCapped(request, 32768);
  if (body === null) return reply(413, null, NO_STORE);
  let j;
  try { j = JSON.parse(body); } catch { return reply(400, null, NO_STORE); }
  if (!j || typeof j !== "object" || Array.isArray(j)) return reply(400, null, NO_STORE);
  const funnel = j?.format === "fce-funnel-1", feedback = j?.format === "fce-feedback-1";
  if (!funnel && !feedback && j?.format !== "fce-crash-1") return reply(400, null, NO_STORE);
  const message = feedback ? cleanFeedback(j) : null;
  if (feedback && !message) return reply(400, null, NO_STORE);
  if (funnel && body.length > 2048) return reply(413, null, NO_STORE);
  if (funnel && !FUNNEL_EVENTS.includes(j.ev)) return reply(400, null, NO_STORE);
  // Feedback counts under its own key, so messages never use up the crash and funnel allowance of an address.
  const ip = request.headers.get("cf-connecting-ip") || "?";
  if (env.BEACON_LIMIT && !(await env.BEACON_LIMIT.limit({ key: feedback ? `fb:${ip}` : ip })).success) return reply(429, null, NO_STORE);
  if (feedback && !feedbackAllowed(ip)) return reply(429, null, NO_STORE);
  if (!env.TELEMETRY) return reply(204, null, NO_STORE);
  j = { ...(message || cleanBeacon(j)), country: typeof request.cf?.country === "string" ? request.cf.country.slice(0, 4) : "" };
  const d = new Date().toISOString();
  const key = `${funnel ? "funnel/" : feedback ? "feedback/" : ""}${d.slice(0, 10)}/${d.slice(11, 19).replace(/:/g, "")}-${crypto.randomUUID().slice(0, 8)}.json`;
  try {
    await env.TELEMETRY.put(key, JSON.stringify(j) + "\n");
  } catch (error) {
    warn("telemetry put", error);
    return reply(503, null, NO_STORE);
  }
  return reply(204, null, NO_STORE);
}
function jsonReply(data, status = 200, extra = {}) {
  const headers = { ...ISOLATION, "content-type": "application/json; charset=utf-8", "cache-control": "no-store", ...extra };
  return new Response(JSON.stringify(data), { status, headers });
}
const notFound = () => reply(404, "not found\n", NO_STORE);
const badMethod = () => reply(405, "method not allowed\n", { allow: "GET, HEAD, POST, DELETE, OPTIONS" });
const websocketOnly = () => reply(426, "websocket only\n", { upgrade: "websocket", ...NO_STORE });
const unsupportedRoom = (label) => reply(503, `${label} not configured\n`, NO_STORE);
// Every asset answer: isolation, range capability, the freshness of that key, exact length, optional etag.
function assetHeaders(key, contentType, length, extra = {}, etag = null) {
  const headers = { ...ISOLATION, "accept-ranges": "bytes", "cache-control": cacheFor(key),
    "content-type": contentType, "content-length": String(length), ...extra };
  if (etag) headers.etag = etag;
  if (PUBLIC.has(key)) headers["cross-origin-resource-policy"] = "cross-origin";
  return headers;
}
// 416 carries the real size (bytes */size). It comes from the ranged get, else head(): R2 throws on a start past the end.
async function rangeRefused(env, key, size) {
  const total = size ?? (await env.BUCKET.head(key))?.size;
  if (total === undefined) return notFound();
  return reply(416, "", { "accept-ranges": "bytes", "cache-control": cacheFor(key), "content-range": `bytes */${total}` });
}
// A body the answer will not read is cancelled so R2 frees the stream; a socket that is already gone is normal. Both
// log anything unexpected instead of swallowing it, and neither replaces the answer the client is about to get.
async function safeCancel(body, why) {
  try { await body?.cancel?.(); } catch (error) { warn(`cancel after ${why}`, error); }
}
const storageUnavailable = () => reply(503, "storage temporarily unavailable\n", { ...NO_STORE, "retry-after": "1" });
async function r2Call(fn, label) {
  try {
    return await fn();
  } catch (error) {
    warn(`${label} (retrying)`, error);
    return await fn();
  }
}
function safeClose(socket, code, reason) {
  try { socket.close(code, reason); } catch (error) { warn(`close ${code} ${reason}`, error); }
}
// f1ce*.wasm: deploy.py stores a brotli -q 11 sibling (<key>.br), 5.0 MB on the wire where the edge's own on-the-fly
// brotli sends 8.5 MB. Served as-is (encodeBody "manual") to a GET that accepts br; no sibling or no br: plain wasm.
// shader_seed.bin likewise: 385 KB octet-stream the edge never compresses, 32 KB as brotli -q 11.
const PRECOMPRESSED = { "f1ce.wasm": "application/wasm", "f1ce_online.wasm": "application/wasm", "shader_seed.bin": "application/octet-stream" };
const acceptsBr = (request) => (request.headers.get("accept-encoding") || "").split(",").some((part) => {
  const [coding, ...params] = part.trim().toLowerCase().split(";").map((x) => x.trim());
  const q = params.find((x) => x.startsWith("q="));
  return coding === "br" && (!q || Number(q.slice(2)) > 0);
});
// PS3_GAME/<path>.brc/<i>: brotli of reader grid chunk i of a compressible disc file (tools/stage_brc.py). Always the
// whole stored object with Content-Encoding: br (the browser decodes it), whatever Range or Accept-Encoding says.
const BRC = /^PS3_GAME\/.+\.brc\/\d+$/;
async function serveAsset(request, env, ctx, key, stored = false) {
  if (!stored && BRC.test(key) && (request.method === "GET" || request.method === "HEAD")) {
    const plain = new Headers(request.headers);
    plain.delete("range");
    const res = await serveAsset(new Request(request, { headers: plain }), env, ctx, key, true);
    if (res.status !== 200 && res.status !== 304) return res;
    const headers = new Headers(res.headers);
    headers.set("content-type", "application/octet-stream");
    headers.set("content-encoding", "br");
    headers.delete("accept-ranges");
    return new Response(res.body, { status: res.status, headers, encodeBody: "manual" });
  }
  if (request.method === "GET" && PRECOMPRESSED[key] && !request.headers.get("range") && acceptsBr(request)) {
    const res = await serveAsset(request, env, ctx, key + ".br");
    if (res.status === 200 || res.status === 304) {
      const headers = new Headers(res.headers);
      headers.set("content-type", PRECOMPRESSED[key]);
      headers.set("content-encoding", "br");
      headers.set("vary", "accept-encoding");
      headers.delete("accept-ranges");
      return new Response(res.body, { status: res.status, headers, encodeBody: "manual" });
    }
    await safeCancel(res.body, `no ${key}.br`);
  }
  const rangeHeader = request.method === "HEAD" ? null : request.headers.get("range"), spec = rangeHeader && parseRange(rangeHeader);
  if (!spec) { // no Range, multiple ranges or bad syntax: the whole object, never merged, 304 on If-None-Match
    if (request.method === "HEAD") {
      let head;
      try {
        head = await r2Call(() => env.BUCKET.head(key), `head ${key}`);
      } catch (error) {
        warn(`head ${key}`, error);
        return storageUnavailable();
      }
      if (!head) return notFound();
      const headers = assetHeaders(key, typeFor(key, head.httpMetadata), head.size, {}, head.httpEtag);
      return new Response(null, { status: 200, headers });
    }
    const edgeCache = typeof caches !== "undefined" ? caches.default : null;
    const noneMatch = request.headers.get("if-none-match")?.trim();
    let wholeCacheKey = null;
    if (edgeCache && key.startsWith("PS3_GAME/")) {
      wholeCacheKey = new Request(`${new URL(request.url).origin}/__r2_whole/${encodeURIComponent(key)}`);
      const hit = await edgeCache.match(wholeCacheKey);
      if (hit) {
        const etag = hit.headers.get("etag");
        const size = hit.headers.get("content-length") || "0";
        const contentType = hit.headers.get("content-type") || "application/octet-stream";
        const headers = assetHeaders(key, contentType, size, { "x-f1ce-edge": "HIT" }, etag);
        if (isStale(noneMatch, etag)) {
          await safeCancel(hit.body, "304 cache hit");
          return new Response(null, { status: 304, headers });
        }
        return new Response(hit.body, { status: 200, headers });
      }
    }
    // Check head() before opening a multi-megabyte R2 body stream when the client already has an ETag.
    if (noneMatch) {
      let head;
      try {
        head = await r2Call(() => env.BUCKET.head(key), `reval head ${key}`);
      } catch (error) {
        warn(`reval head ${key}`, error);
        return storageUnavailable();
      }
      if (!head) return notFound();
      if (isStale(noneMatch, head.httpEtag)) {
        const headers = assetHeaders(key, typeFor(key, head.httpMetadata), head.size, {}, head.httpEtag);
        return new Response(null, { status: 304, headers });
      }
    }
    let whole;
    try {
      whole = await r2Call(() => env.BUCKET.get(key), `get ${key}`);
    } catch (error) {
      warn(`get ${key}`, error);
      return storageUnavailable();
    }
    if (!whole) return notFound();
    const contentType = typeFor(key, whole.httpMetadata);
    const headers = assetHeaders(key, contentType, whole.size, {}, whole.httpEtag);
    if (isStale(noneMatch, whole.httpEtag)) {
      await safeCancel(whole.body, "304");
      return new Response(null, { status: 304, headers });
    }
    let body = whole.body;
    if (wholeCacheKey && whole.size <= 32 * 1024 * 1024 && typeof body?.tee === "function") {
      const [toClient, toCache] = body.tee();
      body = toClient;
      headers["x-f1ce-edge"] = "MISS";
      const cacheHeaders = assetHeaders(key, contentType, whole.size,
        { "cache-control": "public, max-age=31536000, immutable" }, whole.httpEtag);
      const stored = edgeCache.put(wholeCacheKey, new Response(toCache, { status: 200, headers: cacheHeaders }))
        .catch((error) => warn(`edge cache put ${key}`, error));
      if (typeof ctx?.waitUntil === "function") ctx.waitUntil(stored);
    }
    return new Response(body, { status: 200, headers });
  }

  // Immutable disc chunks are edge-cached as a synthetic 200 (the Cache API cannot store a 206) and re-wrapped here
  // with the exact 206 + Content-Range + COOP/COEP. Only ranges with both ends known are cacheable.
  const edgeCache = typeof caches !== "undefined" ? caches.default : null;
  let cacheKey = null;
  if (edgeCache && key.startsWith("PS3_GAME/") && typeof spec.end === "number") {
    cacheKey = new Request(`${new URL(request.url).origin}/__r2/${encodeURIComponent(key)}?r=${spec.start}-${spec.end}`);
    const hit = await edgeCache.match(cacheKey);
    const names = ["x-f1ce-size", "x-f1ce-start", "x-f1ce-end", "content-length"];
    const [size, start, end, length] = hit ? names.map((name) => hit.headers.get(name)) : [];
    if (size && start && end && length) {
      const headers = assetHeaders(key, hit.headers.get("content-type") || "application/octet-stream", length,
        { "content-range": `bytes ${start}-${end}/${size}`, "x-f1ce-edge": "HIT" }, hit.headers.get("etag"));
      return new Response(hit.body, { status: 206, headers });
    }
    if (hit) await safeCancel(hit.body, "incomplete cache hit");
  }
  // Single R2 call: get(key, { range }) returns the full object.size alongside the ranged body.
  const r2Range = spec.suffix !== undefined ? { suffix: spec.suffix }
    : spec.end === null ? { offset: spec.start } : { offset: spec.start, length: spec.end - spec.start + 1 };
  let object;
  try {
    object = await env.BUCKET.get(key, { range: r2Range });
  } catch (error) {
    warn(`ranged get ${key} (${rangeHeader})`, error);
    let head;
    try {
      head = await r2Call(() => env.BUCKET.head(key), `range head ${key}`);
    } catch (headErr) {
      warn(`range head ${key}`, headErr);
      return storageUnavailable();
    }
    if (!head) return notFound();
    if (head.size === 0 || (spec.suffix === undefined && spec.start >= head.size)) return rangeRefused(env, key, head.size);
    try {
      object = await env.BUCKET.get(key, { range: r2Range });
    } catch (retryErr) {
      warn(`ranged retry ${key} (${rangeHeader})`, retryErr);
      return storageUnavailable();
    }
  }
  if (!object) return notFound();
  const size = object.size;
  const span = size === 0 ? { unsatisfiable: true }
    : spec.suffix !== undefined ? { start: Math.max(size - spec.suffix, 0), end: size - 1 }
      : spec.start >= size ? { unsatisfiable: true }
        : { start: spec.start, end: Math.min(spec.end ?? size - 1, size - 1) };
  if (span.unsatisfiable) { await safeCancel(object.body, "416"); return rangeRefused(env, key, size); }
  const length = span.end - span.start + 1;
  const contentType = typeFor(key, object.httpMetadata);
  const headers = assetHeaders(key, contentType, length,
    { "content-range": `bytes ${span.start}-${span.end}/${size}` }, object.httpEtag);
  let body = object.body;
  if (cacheKey && typeof body?.tee === "function") {
    const [toClient, toCache] = body.tee();
    body = toClient;
    headers["x-f1ce-edge"] = "MISS";
    const cacheHeaders = assetHeaders(key, contentType, length, {
      "cache-control": "public, max-age=31536000, immutable", "x-f1ce-size": String(size),
      "x-f1ce-start": String(span.start), "x-f1ce-end": String(span.end),
    }, object.httpEtag);
    const stored = edgeCache.put(cacheKey, new Response(toCache, { status: 200, headers: cacheHeaders }))
      .catch((error) => warn(`edge cache put ${key}`, error));
    if (typeof ctx?.waitUntil === "function") ctx.waitUntil(stored);
  }
  return new Response(body, { status: 206, headers });
}

// Private site mode: with F1CE_PRIVATE set (wrangler.jsonc), every path, /room included, needs the key.
// /?key=<F1CE_SITE_KEY> stores a cookie and redirects without it; page, Range reads and WebSocket then carry it.
// No key configured = closed, never open.
const KEY_COOKIE = "f1ce_key";
// "0" is truthy in JS: `if (!env.F1CE_PRIVATE)` kept the gate closed after it was flipped to "0" for the public launch
// (measured live 2026-12-02). Only absent or explicitly off is public.
const OFF = new Set(["", "0", "false", "no", "off"]);

async function gate(request, env, url) {
  if (OFF.has(String(env.F1CE_PRIVATE ?? "").trim().toLowerCase())) return null;
  const secret = env.F1CE_SITE_KEY;
  if (!secret) return reply(503, "site key not configured\n", NO_STORE); // no key configured: closed, never open
  const digest = await crypto.subtle.digest("SHA-256", new TextEncoder().encode("f1ce:" + secret));
  const token = [...new Uint8Array(digest)].map((b) => b.toString(16).padStart(2, "0")).join(""); // cookie token
  const given = url.searchParams.get("key");
  if (given !== null) {
    if (given !== secret) return reply(403, "wrong key\n", NO_STORE);
    url.searchParams.delete("key");
    const cookie = `${KEY_COOKIE}=${token}; Path=/; Max-Age=31536000; HttpOnly; Secure; SameSite=Lax`;
    const location = url.pathname.replace(/^\/+/, "/") + url.search;
    return new Response(null, { status: 302, headers: { ...ISOLATION, ...NO_STORE, location, "set-cookie": cookie } });
  }
  if ((request.headers.get("cookie") || "").split(/;\s*/).includes(`${KEY_COOKIE}=${token}`)) return null;
  return reply(403, "private site: open the link with its key\n", NO_STORE);
}

const ROOM_ID_RE = /^[a-z0-9_-]{1,32}$/;
// "/room", "/room/info", "/room/<id>", "/room/<id>/info" and the same under /practice/<track>.
function parseRoute(path, base, solo, prefix) {
  if (path === base) return { id: solo, info: false };
  if (path === `${base}/info`) return { id: solo, info: true };
  if (!path.startsWith(`${base}/`)) return null;
  const rest = path.slice(base.length + 1);
  const info = rest.endsWith("/info");
  const name = info ? rest.slice(0, -"/info".length) : rest;
  return ROOM_ID_RE.test(name) && name !== "info" ? { id: prefix + name, name, info } : { error: true };
}
const parseRoomRoute = (path) => parseRoute(path, "/room", "lobby", "");
const parsePracticeRoute = (path) => parseRoute(path, "/practice", "practice", "fp:");
const routePath = (url) => url.pathname.replace(/\/+$/, "") || "/";

function parseTracks(raw) {
  const list = raw ? String(raw).split(",").map((s) => s.trim()).filter(Boolean) : [];
  return list.length ? list : undefined;
}
// Milliseconds as given, else seconds scaled. Absent, non-numeric or not positive means "not configured".
function parseDurationMs(msRaw, secRaw) {
  const positive = (raw) => (Number.isFinite(Number(raw)) && Number(raw) > 0 ? Number(raw) : undefined);
  const ms = positive(msRaw), sec = positive(secRaw);
  return ms ?? (sec === undefined ? undefined : sec * 1000);
}

const CLAIM_TTL_MS = 20_000;
// A live room republishes every HEARTBEAT_MS; $rooms forgets an entry not heard from in REGISTRY_STALE_MS, so a room
// whose Durable Object was evicted without its online=0 publish cannot lock the site forever.
const HEARTBEAT_MS = 10_000, REGISTRY_STALE_MS = 25_000;
const VALID_PHASES = new Set(["hostless", "booting", "lobby", "countdown", "racing"]);
// A driver tag shown to every player (the dash's "ALO challenges you"): printable, short, never markup.
const cleanTag = (raw) => String(raw || "").replace(/[^\w .\-]/g, "").trim().slice(0, 15).trim();
// Players online = open /rooms/stream sockets (every game page holds one, host_web.cpp); joins and leaves are pushed
// at most once per PRESENCE_MS so a crowd arriving at once costs one frame per listener, not one per arrival.
const PRESENCE_MS = 1000;
// Usernames (POST /names/claim, GET /names/check): one global namespace, so exactly one Durable Object ("$names" in the
// ROOM namespace, which has the storage binding already and no second class/migration to ship) owns every row and the
// per-IP buckets. Single-threaded + a promise chain makes "is it free, then take it" atomic; a Worker isolate could not.
// Rows: n:<lowercase name> -> {name, h} and t:<sha256(token)> -> <lowercase name>. Only the hash of a token is stored.
const NAME_RE = /^[A-Za-z0-9_.\-]{3,15}$/, TOKEN_RE = /^[0-9a-f]{32}$/;
const NAMES_BODY_CAP = 512, NAME_RATE = { claim: 10, check: 60 }, BUCKETS_MAX = 4096; // per IP per minute
const hex = (buf) => [...new Uint8Array(buf)].map((b) => b.toString(16).padStart(2, "0")).join("");
const sha256Hex = async (text) => hex(await crypto.subtle.digest("SHA-256", new TextEncoder().encode(text)));
const makeEpoch = () => `${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 10)}`;

function roomPhaseMeta(r) {
  const max = r.max ?? (r.kind === "prac" ? 16 : 11);
  const phase = VALID_PHASES.has(r.phase) ? r.phase : (r.kind === "prac" ? "lobby" : r.hasHost === false ? "hostless" : "lobby");
  const inRace = phase === "racing";
  const hostReady = Boolean(r.hostReady);
  const joinable = r.kind === "prac" ? (r.online < max) : (phase !== "racing" && phase !== "hostless" && r.online < max);
  return { phase, inRace, hostReady, joinable };
}

function parseClaimSpec(body) {
  if (!body || typeof body !== "object") return null;
  const rawId = String(body.id || "").trim();
  const rawKind = String(body.kind || "").trim().toLowerCase();
  const kind = rawKind === "prac" || (!rawKind && rawId.startsWith("fp:")) ? "prac"
    : rawKind === "gp" || !rawKind ? "gp" : "";
  if (!kind) return null;
  const inferredTrack = rawId.startsWith("fp:") ? rawId.slice(3) : (rawId.startsWith("gp-") && rawId !== "gp-lobby") ? rawId.slice(3) : "";
  const track = String(body.track || inferredTrack || "").trim().toLowerCase();
  if (!ROOM_ID_RE.test(track)) return null;
  let id = kind === "prac" ? `fp:${track}` : `gp-${track}`;
  if (rawId) {
    if (kind === "prac" && rawId.startsWith("fp:") && ROOM_ID_RE.test(rawId.slice(3))) id = rawId;
    else if (ROOM_ID_RE.test(rawId)) id = kind === "prac" ? `fp:${rawId}` : rawId;
    else return null;
  }
  return { id, kind, track };
}

// Both Durable Objects publish their live state to the "$rooms" coordinator, which elects the single active lobby.
// Coalesced drain loop: rapid state changes overwrite regPending so only the latest state is pushed behind an in-flight POST.
function publishRegistry(host, online, meta = {}) {
  if (!host.env?.ROOM || !host.roomId || host.roomId === "$rooms") return Promise.resolve();
  const seq = ++host.regSeq;
  const ts = Date.now();
  const kind = meta.kind || (host.roomId.startsWith("fp:") ? "prac" : "gp");
  const hasHost = meta.hasHost !== false;
  const phase = VALID_PHASES.has(meta.phase) ? meta.phase : (kind === "prac" ? "lobby" : hasHost ? "lobby" : "hostless");
  const hostReady = meta.hostReady !== undefined ? Boolean(meta.hostReady) : (kind === "prac" || (hasHost && phase !== "booting" && phase !== "racing"));
  const qs = new URLSearchParams({
    id: host.roomId,
    online: String(online),
    kind,
    track: meta.track || "",
    hasHost: hasHost ? "1" : "0",
    phase,
    hostReady: hostReady ? "1" : "0",
    host: cleanTag(meta.host),
    epoch: host.epoch || "",
    seq: String(seq),
    ts: String(ts),
  });
  if (meta.admitOnly) qs.set("admitOnly", "1");
  host.regPending = `https://internal/__registry?${qs.toString()}`;
  keepAlive(host, online);
  if (!host.regDraining) {
    host.regDraining = true;
    const drain = (async () => {
      try {
        while (host.regPending) {
          const url = host.regPending;
          host.regPending = null;
          try {
            const reqInit = {
              method: "POST",
              ...(typeof AbortSignal !== "undefined" && typeof AbortSignal.timeout === "function"
                ? { signal: AbortSignal.timeout(5000) }
                : {}),
            };
            await host.env.ROOM.get(host.env.ROOM.idFromName("$rooms"))
              .fetch(new Request(url, reqInit));
          } catch (error) {
            warn(`registry ${host.roomId}`, error);
          }
        }
      } finally {
        host.regDraining = false;
      }
    })();
    host.regChain = drain;
    host.state?.waitUntil?.(drain);
  }
  return host.regChain;
}
// While anyone is online the room republishes its status, which refreshes seenAt in $rooms.
function keepAlive(host, online) {
  if (online > 0 && !host.heartbeat && typeof setInterval === "function" && host.republish) {
    host.heartbeat = setInterval(() => host.republish(), HEARTBEAT_MS);
    host.heartbeat?.unref?.();
  } else if (online <= 0 && host.heartbeat) {
    clearInterval(host.heartbeat);
    host.heartbeat = null;
  }
}

// One accepted server socket per client, wired for binary frames the same way by both relays.
function acceptSocket() {
  const [client, server] = Object.values(new WebSocketPair());
  server.accept();
  server.binaryType = "arraybuffer"; // workerd's default is "blob" (seen live: the HELLO arrived as a Blob)
  return { server, response: new Response(null, { status: 101, webSocket: client }) };
}
const wireRelay = (server, onLeave, onFrame) => {
  let left = false;
  const onceLeave = () => {
    if (left) return;
    left = true;
    onLeave();
  };
  server.addEventListener("message", onFrame);
  server.addEventListener("close", onceLeave);
  server.addEventListener("error", onceLeave);
  return onceLeave;
};

// Multiplayer rooms: one Durable Object per room id (default "lobby"), plus "$rooms" for the active room index.
export class RoomObject {
  constructor(state, env) {
    Object.assign(this, {
      state,
      env,
      roomId: null,
      track: "bahrain",
      epoch: makeEpoch(),
      regSeq: 0,
      regChain: Promise.resolve(),
      regPending: null,
      regDraining: false,
      registry: new Map(),
      lastSeq: new Map(),
      claim: null,
      nextOrder: 0,
      subscribers: new Set(),
      streamSeq: 0,
      lastStreamSig: "",
      claimTimer: null,
      staleTimer: null,
      presenceTimer: null,
      buckets: new Map(),
      namesChain: Promise.resolve(),
    });
    this.core = new RoomCore(env?.F1CE_NET_PASSWORD || "", console.log, () => this.republish(),
      { countdownMs: env?.F1CE_READY_COUNTDOWN_MS, allReadyMs: env?.F1CE_READY_ALL_MS });
  }

  // Empty room: hasHost reports whether a host was in it, so a non-host leaving never frees the host's claim.
  republish() {
    const n = this.core.members.length;
    if (this.core.members.some((m) => m.capTrack) || this.core.trackMode !== 0) this.track = this.core.trackName;
    return publishRegistry(this, n, {
      kind: "gp",
      track: this.track,
      hasHost: n ? this.core.hasHost : this.core.hadHost,
      phase: this.core.phase,
      hostReady: this.core.hostReady,
      host: this.core.members.find((m) => m.isHost !== false)?.name,
    });
  }

  clearStaleTimer() {
    if (this.staleTimer) {
      clearTimeout(this.staleTimer);
      this.staleTimer = null;
    }
  }

  // Prune stale registry entries on a timer so /rooms/stream clients see unlocks without polling.
  armStaleTimer(now = Date.now()) {
    this.clearStaleTimer();
    if (!this.registry.size || typeof setTimeout !== "function") return;
    let earliest = Infinity;
    for (const [id, r] of [...this.registry.entries()]) {
      if (!this.isLive(r, now)) {
        this.registry.delete(id);
        continue;
      }
      const exp = r.seenAt + REGISTRY_STALE_MS + 50;
      if (exp < earliest) earliest = exp;
    }
    if (!Number.isFinite(earliest)) return;
    const delay = Math.max(100, earliest - now);
    this.staleTimer = setTimeout(() => {
      this.staleTimer = null;
      const t = Date.now();
      let pruned = false;
      for (const [id, r] of [...this.registry.entries()]) {
        if (!this.isLive(r, t)) {
          this.registry.delete(id);
          pruned = true;
        }
      }
      if (pruned) this.broadcastRooms(t);
      this.armStaleTimer(t);
    }, delay);
    this.staleTimer?.unref?.();
  }

  clearClaimTimer() {
    if (this.claimTimer) {
      clearTimeout(this.claimTimer);
      this.claimTimer = null;
    }
  }

  // A pending claim expires on its own after CLAIM_TTL_MS, so stream listeners see the unlock without a poll.
  armClaimTimer() {
    this.clearClaimTimer();
    if (!this.claim || typeof setTimeout !== "function") return;
    const delay = Math.max(10, CLAIM_TTL_MS - (Date.now() - this.claim.ts));
    this.claimTimer = setTimeout(() => {
      this.claimTimer = null;
      const now = Date.now();
      if (this.claim && now - this.claim.ts >= CLAIM_TTL_MS) {
        this.claim = null;
        this.broadcastRooms(now);
      }
    }, delay);
    this.claimTimer?.unref?.(); // Node: a pending lease timer never keeps the process alive
  }

  // The single active lobby: the oldest live room, else the pending claim (its token never leaves this object).
  pickActive(now = Date.now()) {
    if (this.claim && now - this.claim.ts >= CLAIM_TTL_MS) {
      this.claim = null;
      this.clearClaimTimer();
    }
    let best = null;
    for (const r of this.registry.values()) {
      if (!this.isLive(r, now) || !r.hasHost) continue; // a hostless room keeps its sockets but never locks the site
      if (!best || r.createdAt < best.createdAt || (r.createdAt === best.createdAt && r.order < best.order)) best = r;
    }
    if (best) {
      const { order, seenAt, ...pub } = best;
      return { ...pub, ...roomPhaseMeta(best), pending: false, locked: true };
    }
    if (this.claim) {
      const { token, ...pub } = this.claim;
      return { ...pub, phase: "booting", inRace: false, hostReady: false, joinable: true, pending: true, locked: true };
    }
    return null;
  }

  isLive(r, now = Date.now()) { return r.online > 0 && now - r.seenAt <= REGISTRY_STALE_MS; }

  roomsSnapshot(now = Date.now()) {
    const active = this.pickActive(now);
    const rooms = [...this.registry.values()]
      .filter((r) => this.isLive(r, now))
      .map((r) => ({ id: r.id, online: r.online, ...roomPhaseMeta(r) }))
      .sort((a, b) => a.id.localeCompare(b.id));
    return { active, rooms, players: this.subscribers.size };
  }

  streamFrame(now = Date.now()) {
    const { active, rooms, players } = this.roomsSnapshot(now);
    return JSON.stringify({ type: "rooms", seq: this.streamSeq, ts: now, locked: Boolean(active), active, rooms, players });
  }

  presenceChanged() {
    if (this.presenceTimer || typeof setTimeout !== "function") return;
    const raw = Number(this.env?.F1CE_PRESENCE_MS);
    const ms = Number.isFinite(raw) && raw > 0 ? Math.max(1, raw) : PRESENCE_MS;
    this.presenceTimer = setTimeout(() => {
      this.presenceTimer = null;
      this.broadcastRooms(Date.now());
    }, ms);
    this.presenceTimer?.unref?.();
  }

  // Push the lobby state to every /rooms/stream listener, only when what a client sees has changed.
  broadcastRooms(now = Date.now()) {
    const { active, rooms, players } = this.roomsSnapshot(now);
    const sig = JSON.stringify({
      active: active ? [
        active.id, active.kind, active.track, active.online, active.max, !!active.pending,
        active.phase, !!active.inRace, !!active.hostReady, !!active.joinable, active.host || "",
      ] : null,
      rooms,
      players,
    });
    if (sig === this.lastStreamSig) return;
    this.lastStreamSig = sig;
    this.streamSeq++;
    const msg = JSON.stringify({ type: "rooms", seq: this.streamSeq, ts: now, locked: Boolean(active), active, rooms, players });
    for (const sub of [...this.subscribers]) {
      try {
        sub.send(msg);
      } catch (error) {
        warn("rooms stream send", error);
        this.subscribers.delete(sub);
        safeClose(sub, 1011, "stream");
        this.presenceChanged(); // a dropped listener is one player fewer; closing from our side fires no close event
      }
    }
  }

  // Token bucket per (action, IP), refilled continuously; the Map is an LRU capped at BUCKETS_MAX, so a spray of
  // addresses costs bounded memory and an evicted bucket is just a fresh full one.
  takeToken(kind, ip, perMin, now = Date.now()) {
    const key = `${kind}:${ip}`, b = this.buckets.get(key) || { n: perMin, ts: now };
    b.n = Math.min(perMin, b.n + ((now - b.ts) * perMin) / 60_000);
    b.ts = now;
    const ok = b.n >= 1;
    if (ok) b.n -= 1;
    this.buckets.delete(key);
    this.buckets.set(key, b);
    if (this.buckets.size > BUCKETS_MAX) this.buckets.delete(this.buckets.keys().next().value);
    return ok;
  }

  namesAtomic(fn) {
    const run = this.namesChain.then(fn, fn); // the next claim runs whether or not the last one threw; its caller sees the error
    this.namesChain = run;
    return run;
  }

  // Input is already validated by the Worker (NAME_RE, token shape); this object only decides and stores.
  async namesFetch(request, path) {
    const claim = path === "/__names/claim";
    const ip = request.headers.get("cf-connecting-ip") || "?";
    if (!this.takeToken(claim ? "claim" : "check", ip, claim ? NAME_RATE.claim : NAME_RATE.check)) {
      return jsonReply({ ok: false, error: "slow_down" }, 429, { "retry-after": claim ? "6" : "1" });
    }
    const storage = this.state?.storage;
    if (!storage) return jsonReply({ ok: false, error: "unavailable" }, 503, { "retry-after": "1" });
    if (!claim) {
      const name = new URL(request.url).searchParams.get("name") || "";
      return jsonReply({ ok: true, name, available: !(await storage.get(`n:${name.toLowerCase()}`)) });
    }
    const { name, token } = await request.json();
    const key = name.toLowerCase();
    const given = token ? await sha256Hex(token) : "";
    return this.namesAtomic(async () => {
      const row = await storage.get(`n:${key}`);
      const owned = given ? await storage.get(`t:${given}`) : undefined; // the name this token holds now, if it is one of ours
      const known = owned !== undefined;
      if (row && !(known && row.h === given)) return jsonReply({ ok: false, error: "taken" }, 409);
      // An unknown or absent token is never adopted: the server mints every token, so a client cannot pick its own.
      const minted = known ? "" : hex(crypto.getRandomValues(new Uint8Array(16)));
      const h = known ? given : await sha256Hex(minted);
      const release = known && owned !== key ? [`n:${owned}`] : []; // one name per token: renaming frees the old one
      // Same tick: the runtime commits these writes together, so a crash cannot leave a name without its owner.
      await Promise.all([storage.put({ [`n:${key}`]: { name, h }, [`t:${h}`]: key }), release.length ? storage.delete(release) : null]);
      return jsonReply({ ok: true, name, token: known ? token : minted });
    });
  }

  async fetch(request) {
    const url = new URL(request.url), path = routePath(url);
    if (path === "/__names/claim" || path === "/__names/check") return this.namesFetch(request, path);
    if (path === "/rooms/stream") {
      const { server, response } = acceptSocket();
      this.subscribers.add(server);
      this.presenceChanged();
      try {
        server.send(this.streamFrame(Date.now()));
      } catch (error) {
        warn("rooms stream hello", error);
        this.subscribers.delete(server);
        safeClose(server, 1011, "stream");
        this.presenceChanged();
      }
      wireRelay(server, () => { this.subscribers.delete(server); this.presenceChanged(); }, (event) => {
        if (typeof event.data !== "string") return;
        try {
          const m = JSON.parse(event.data);
          if (m?.type === "ping") server.send(JSON.stringify({ type: "pong", ts: Date.now() }));
          else if (m?.type === "refresh") server.send(this.streamFrame(Date.now()));
        } catch (error) {
          warn("rooms stream frame", error);
        }
      });
      return response;
    }
    if (path === "/rooms/claim" || path === "/rooms/claim/release") {
      if (request.method === "DELETE" || path === "/rooms/claim/release") {
        let filterId = url.searchParams.get("id") || "", filterTrack = url.searchParams.get("track") || "";
        let filterToken = url.searchParams.get("token") || "";
        const raw = await readCapped(request, 1024);
        if (raw === null) return reply(413, "payload too large\n", NO_STORE);
        if (raw) {
          try {
            const parsed = JSON.parse(raw);
            if (parsed && typeof parsed === "object") {
              filterId = filterId || String(parsed.id || "");
              filterTrack = filterTrack || String(parsed.track || "");
              filterToken = filterToken || String(parsed.token || "");
            }
          } catch (error) {
            warn("rooms/claim release json", error);
          }
        }
        const now = Date.now();
        // A token-held claim is released only by its token; an anonymous /__admit claim by id, track or a bare release.
        const all = !filterId && !filterTrack && !filterToken;
        const byRoom = !filterToken && ((filterId && this.claim?.id === filterId) || (filterTrack && this.claim?.track === filterTrack));
        const hit = this.claim?.token ? filterToken === this.claim.token : (all || byRoom);
        if (this.claim && hit) {
          this.claim = null;
          this.clearClaimTimer();
          this.broadcastRooms(now);
        }
        return jsonReply({ ok: true, active: this.pickActive(now) });
      }
      const rawBody = await readCapped(request, 1024);
      if (rawBody === null) return reply(413, "payload too large\n", NO_STORE);
      let body;
      try {
        body = JSON.parse(rawBody);
      } catch (error) {
        warn("rooms/claim post json", error);
        return reply(400, "invalid json\n", NO_STORE);
      }
      const spec = parseClaimSpec(body);
      if (!spec) return reply(400, "invalid claim\n", NO_STORE);
      const now = Date.now();
      // Renewal: the holder of a pending claim keeps it alive while its page is still loading.
      // Never fall through to mint a fresh claim with a different token if the original lease expired.
      if (body.renew === true) {
        if (this.claim && this.claim.id === spec.id && (!this.claim.token || body.token === this.claim.token)) {
          this.claim.ts = now;
          this.armClaimTimer();
          return jsonReply({ claimed: true, renewed: true, token: this.claim.token, active: this.pickActive(now) });
        }
        return jsonReply({ claimed: false, expired: true, active: this.pickActive(now) });
      }
      const currentActive = this.pickActive(now);
      if (currentActive) return jsonReply({ claimed: false, active: currentActive });
      const token = makeEpoch();
      this.claim = {
        id: spec.id,
        kind: spec.kind,
        track: spec.track,
        online: 1,
        max: spec.kind === "prac" ? 16 : 11,
        pending: true,
        locked: true,
        createdAt: now,
        ts: now,
        token,
        host: cleanTag(body.tag),
      };
      this.armClaimTimer();
      this.broadcastRooms(now);
      return jsonReply({ claimed: true, token, active: this.pickActive(now) });
    }
    // Server-side lock: a socket may open only the active lobby; with none active it reserves the lobby for itself.
    if (path === "/__admit") {
      const id = url.searchParams.get("id") || "";
      const kind = url.searchParams.get("kind") || (id.startsWith("fp:") ? "prac" : "gp");
      const rawTrack = url.searchParams.get("track") || "";
      const track = ROOM_ID_RE.test(rawTrack) ? rawTrack : "bahrain";
      const now = Date.now();
      const current = this.pickActive(now);
      if (current && current.id !== id) return jsonReply({ admitted: false, error: "lobby_locked", active: current }, 409);
      const live = this.registry.get(id);
      if (!current && !(live && this.isLive(live, now))) {
        this.claim = { id, kind, track, online: 1, max: kind === "prac" ? 16 : 11, pending: true, locked: true,
          createdAt: now, ts: now, token: "" };
        this.armClaimTimer();
        this.broadcastRooms(now);
      }
      return jsonReply({ admitted: true, id });
    }
    if (path === "/__registry") {
      const now = Date.now();
      if (request.method === "POST") {
        const id = url.searchParams.get("id") || "", online = Number(url.searchParams.get("online") || "0");
        const kind = url.searchParams.get("kind") || (id.startsWith("fp:") ? "prac" : "gp");
        const rawTrack = url.searchParams.get("track") || (id.startsWith("fp:") ? id.slice(3) : (id.startsWith("gp-") && id !== "gp-lobby") ? id.slice(3) : "");
        const epoch = url.searchParams.get("epoch") || "";
        const seqRaw = url.searchParams.get("seq");
        const seq = seqRaw !== null && seqRaw !== "" ? Number(seqRaw) : null;
        const tsRaw = Number(url.searchParams.get("ts") || "0");
        const updatedAt = Number.isFinite(tsRaw) && tsRaw > 0 ? tsRaw : now;
        if (!id) return jsonReply({ ok: false }, 400);
        const hasHost = url.searchParams.get("hasHost") !== "0";
        const rawPhase = url.searchParams.get("phase") || "";
        const phase = VALID_PHASES.has(rawPhase) ? rawPhase : (kind === "prac" ? "lobby" : hasHost ? "lobby" : "hostless");
        const rawHostReady = url.searchParams.get("hostReady");
        const hostReady = rawHostReady !== null ? rawHostReady === "1" : (kind === "prac" || (hasHost && phase !== "booting" && phase !== "racing"));
        const prev = this.registry.get(id);
        const last = this.lastSeq.get(id);
        if (epoch && seq !== null && Number.isFinite(seq)) {
          if ((prev && prev.epoch === epoch && seq < prev.seq) || (last && last.epoch === epoch && seq < last.seq)) {
            return jsonReply({ ok: true, ignored: true });
          }
          if (this.lastSeq.size >= 256 && !this.lastSeq.has(id)) {
            this.lastSeq.delete(this.lastSeq.keys().next().value);
          }
          this.lastSeq.set(id, { epoch, seq });
        }
        if (online > 0) {
          const track = rawTrack || prev?.track || "bahrain";
          // Only the room the claim was for takes it over; an unrelated room never wipes someone else's claim.
          // A non-host joining first never takes over a token-held host claim, but DOES clear an anonymous /__admit claim
          // so a joiner hitting a dead/empty room never leaves a 20 s anonymous lock behind.
          const claimMatch = Boolean(this.claim && this.claim.id === id && (hasHost || !this.claim.token));
          const claimCreatedAt = claimMatch ? this.claim.createdAt : now;
          const claimHost = claimMatch ? this.claim.host : "";
          if (claimMatch) {
            this.claim = null;
            this.clearClaimTimer();
          }
          const createdAt = prev?.createdAt ?? claimCreatedAt;
          this.registry.set(id, {
            id,
            online,
            kind,
            track,
            max: kind === "prac" ? 16 : 11,
            epoch,
            seq: seq ?? (prev?.seq ?? 0),
            updatedAt,
            seenAt: now,
            hasHost,
            phase,
            hostReady,
            // The publisher is authoritative once the room exists (a new unnamed host must not inherit the last one's tag);
            // the claim's tag only covers the very first publish.
            host: cleanTag(url.searchParams.get("host")) || (prev ? "" : claimHost || ""),
            createdAt,
            order: prev?.order ?? ++this.nextOrder,
          });
        } else {
          this.registry.delete(id);
          const admitOnly = url.searchParams.get("admitOnly") === "1";
          if (this.claim && this.claim.id === id && (!this.claim.token || (!admitOnly && hasHost))) {
            this.claim = null;
            this.clearClaimTimer();
          }
        }
        this.armStaleTimer(now);
        this.broadcastRooms(now);
        return jsonReply({ ok: true });
      }
      if (this.claim && !this.pickActive()) this.broadcastRooms(now); // a lease that lapsed between timers
      return jsonReply(this.roomsSnapshot());
    }
    const route = parseRoomRoute(path);
    if (!this.roomId) this.roomId = route && !route.error ? route.id : "lobby"; // first socket names the shard
    const rawTrack = url.searchParams.get("track") || (this.roomId.startsWith("gp-") && this.roomId !== "gp-lobby" ? this.roomId.slice(3) : "");
    const qTrack = ROOM_ID_RE.test(rawTrack) ? rawTrack : "";
    if (route?.info || path.endsWith("/info")) {
      const members = this.core.members.map((m) => ({ name: m.name, ip: ipStr(m.addr) }));
      return jsonReply({ online: members.length, track: (!this.core.hasHost && qTrack) ? qTrack : this.track, members });
    }
    if (qTrack && !this.core.hasHost) {
      this.track = qTrack;
      this.core.setTrack(qTrack);
    }
    const { server, response } = acceptSocket();
    const core = this.core;
    let leave = null;
    const me = core.connect((frame) => server.send(frame), () => { leave?.(); safeClose(server, 1000, "room"); },
      request.headers.get("cf-connecting-ip") || "websocket");
    leave = wireRelay(server, () => {
      const wasJoined = me.joined;
      core.leave(me);
      // Left before HELLO: no member change to publish, but an unowned /__admit claim for this room must go now.
      if (!wasJoined && core.members.length === 0) publishRegistry(this, 0, { kind: "gp", track: this.track, admitOnly: true });
    }, (event) => {
      if (typeof event.data === "string" || !core.message(me, new Uint8Array(event.data))) {
        leave();
        safeClose(server, 1000, "room");
      }
    });
    return response;
  }
}

// Free Practice ghost relay: one shared session with an automatic chill-circuit rotation clock.
export class PracticeObject {
  constructor(state, env) {
    Object.assign(this, { state, env, roomId: null, epoch: makeEpoch(), regSeq: 0, regChain: Promise.resolve(),
      regPending: null, regDraining: false, republish: () => this.syncRegistry() });
    this.core = new PracticeCore({
      tracks: parseTracks(env?.F1CE_PRACTICE_TRACKS),
      durationMs: parseDurationMs(env?.F1CE_PRACTICE_ROTATION_MS ?? env?.F1CE_PRACTICE_DURATION_MS,
        env?.F1CE_PRACTICE_ROTATION_SEC),
      onChange: () => this.syncRegistry(),
    });
  }

  syncRegistry() {
    return publishRegistry(this, this.core.players.size, {
      kind: "prac",
      track: this.core.track,
      phase: "lobby",
      hostReady: true,
      host: this.core.players.values().next().value?.name,
    });
  }

  async fetch(request) {
    const url = new URL(request.url), path = routePath(url);
    const route = parsePracticeRoute(path);
    if (!this.roomId) this.roomId = route?.name ? route.id : "fp:practice";
    if (this.core.players.size === 0 && route?.name) {
      this.core.configure({ tracks: [route.name], track: route.name });
    }
    if (route?.info || path.endsWith("/info")) return jsonReply(this.core.info());
    const { server, response } = acceptSocket();
    const core = this.core;
    let onLeave = null;
    const me = core.connect((msg) => server.send(msg), () => { onLeave?.(); safeClose(server, 1000, "practice"); },
      { name: url.searchParams.get("name") || "" });
    onLeave = wireRelay(server, () => core.leave(me), (event) => {
      if (!core.message(me, event.data)) {
        onLeave();
        safeClose(server, 1000, "practice");
      }
    });
    return response;
  }
}

// One lobby at a time, enforced by the "$rooms" coordinator before any game socket opens.
function admitLobby(env, id, kind, track) {
  const qs = `id=${encodeURIComponent(id)}&kind=${kind}&track=${encodeURIComponent(track)}`;
  return env.ROOM.get(env.ROOM.idFromName("$rooms")).fetch(new Request(`https://internal/__admit?${qs}`, { method: "POST" }));
}

// Shared dispatch for both families: sockets only unless /info, a configured namespace or 503.
function toObject(namespace, route, request, label) {
  if (!route.info && (request.headers.get("upgrade") || "").toLowerCase() !== "websocket") return websocketOnly();
  return namespace ? namespace.get(namespace.idFromName(route.id)).fetch(request) : unsupportedRoom(label);
}

async function namesRoute(request, env, url, path, method) {
  const claim = path === "/names/claim";
  if (claim ? method !== "POST" : method !== "GET" && method !== "HEAD") {
    return reply(405, "method not allowed\n", { allow: claim ? "POST" : "GET, HEAD", ...NO_STORE });
  }
  if (!env.ROOM) return unsupportedRoom("names");
  const invalid = () => jsonReply({ ok: false, error: "invalid" }, 400);
  const ask = (target, init = {}) => env.ROOM.get(env.ROOM.idFromName("$names")).fetch(new Request(target, {
    ...init, headers: { "cf-connecting-ip": request.headers.get("cf-connecting-ip") || "" } }));
  if (!claim) {
    const name = url.searchParams.get("name") || "";
    return NAME_RE.test(name) ? ask(`https://internal/__names/check?name=${encodeURIComponent(name)}`) : invalid();
  }
  const raw = await readCapped(request, NAMES_BODY_CAP);
  if (raw === null) return jsonReply({ ok: false, error: "too_big" }, 413);
  let body;
  try { body = JSON.parse(raw); } catch { return invalid(); }
  if (!body || typeof body.name !== "string" || !NAME_RE.test(body.name)) return invalid();
  const token = typeof body.token === "string" && TOKEN_RE.test(body.token) ? body.token : "";
  return ask("https://internal/__names/claim", { method: "POST", body: JSON.stringify({ name: body.name, token }) });
}

export default {
  async fetch(request, env, ctx) {
    const url = new URL(request.url), method = request.method;

    // Plain http is not a secure context: COOP/COEP are ignored, crossOriginIsolated is false and the page prints
    // "Needs COOP/COEP" (src/wasm/index.html:129). Custom domains enforce https via the zone, whereas *.workers.dev does not
    // (measured 2026-12-03); 308 keeps method and body. localhost is a secure context already, so it is exempt.
    const LOCAL = ["localhost", "127.0.0.1", "::1", "[::1]"].includes(url.hostname) || url.hostname.endsWith(".localhost");
    if (url.protocol === "http:" && !LOCAL) {
      url.protocol = "https:"; // 308 keeps the method and body, unlike 301/302
      return new Response(null, { status: 308, headers: { ...ISOLATION, location: url.toString(), ...NO_STORE } });
    }

    const closed = await gate(request, env, url);
    if (closed) return closed; // private site: every path, /room included
    if (method === "OPTIONS") return reply(204, null, { allow: "GET, HEAD, POST, DELETE, OPTIONS", ...NO_STORE });
    const path = routePath(url);
    if (path === "/rooms/claim") {
      if (method !== "POST" && method !== "DELETE") return badMethod();
      if (!env.ROOM) return unsupportedRoom("room");
      return env.ROOM.get(env.ROOM.idFromName("$rooms")).fetch(request);
    }
    if (path === "/rooms/claim/release") {
      if (method !== "POST") return badMethod();
      if (!env.ROOM) return unsupportedRoom("room");
      return env.ROOM.get(env.ROOM.idFromName("$rooms")).fetch(request);
    }
    // Live lobby state pushed over a WebSocket: one text frame per change, no polling.
    if (path === "/rooms/stream") {
      if (method !== "GET" && method !== "HEAD") return badMethod();

    // Static SEO/GEO documentation pages (+ Markdown mirrors with noindex/canonical).
    if (url.pathname === "/how-it-works" || url.pathname === "/faq") {
      return new Response(null, { status: 301, headers: { ...ISOLATION, location: `${url.origin}${url.pathname}/` } });
    }
    const SEO = {
      "/how-it-works/": ["text/html; charset=utf-8", HOW_IT_WORKS_HTML, null],
      "/how-it-works.md": ["text/markdown; charset=utf-8", HOW_IT_WORKS_MD, "https://f1champs.cc/how-it-works/"],
      "/faq/": ["text/html; charset=utf-8", FAQ_HTML, null],
      "/faq.md": ["text/markdown; charset=utf-8", FAQ_MD, "https://f1champs.cc/faq/"],
    };
    if (SEO[url.pathname]) {
      const [ct, body, canon] = SEO[url.pathname];
      const h = { ...ISOLATION, "cross-origin-resource-policy": "cross-origin", "content-type": ct, "cache-control": "public, max-age=3600" };
      if (canon) { h["x-robots-tag"] = "noindex"; h["link"] = `<${canon}>; rel="canonical"`; }
      return new Response(method === "HEAD" ? null : body, { status: 200, headers: h });
    }
      if ((request.headers.get("upgrade") || "").toLowerCase() !== "websocket") return websocketOnly();
      if (!env.ROOM) return unsupportedRoom("room");
      return env.ROOM.get(env.ROOM.idFromName("$rooms")).fetch(request);
    }
    // Usernames the dash lets a player claim and keep in their browser. The Worker only shapes the request (method, 512 B
    // cap, name/token syntax, so junk never reaches the single "$names" object) and forwards the client address, which the
    // object rate-limits (10 claims, 60 checks a minute). Same gate and no-store as /rooms; the token is minted there.
    if (path === "/names/claim" || path === "/names/check") return namesRoute(request, env, url, path, method);
    // The page posts telemetry here every 5 s (web/serve.py appends it to perf.log); stored nowhere, so counters stay honest.
    if (method === "POST" && path === "/crash") return storeBeacon(request, env);
    if (method === "POST") return path.endsWith("/perf") ? reply(204, null, NO_STORE) : badMethod();
    if (method !== "GET" && method !== "HEAD") return badMethod();

    // Static SEO/GEO documentation pages (+ Markdown mirrors with noindex/canonical).
    if (url.pathname === "/how-it-works" || url.pathname === "/faq") {
      return new Response(null, { status: 301, headers: { ...ISOLATION, location: `${url.origin}${url.pathname}/` } });
    }
    const SEO = {
      "/how-it-works/": ["text/html; charset=utf-8", HOW_IT_WORKS_HTML, null],
      "/how-it-works.md": ["text/markdown; charset=utf-8", HOW_IT_WORKS_MD, "https://f1champs.cc/how-it-works/"],
      "/faq/": ["text/html; charset=utf-8", FAQ_HTML, null],
      "/faq.md": ["text/markdown; charset=utf-8", FAQ_MD, "https://f1champs.cc/faq/"],
    };
    if (SEO[url.pathname]) {
      const [ct, body, canon] = SEO[url.pathname];
      const h = { ...ISOLATION, "cross-origin-resource-policy": "cross-origin", "content-type": ct, "cache-control": "public, max-age=3600" };
      if (canon) { h["x-robots-tag"] = "noindex"; h["link"] = `<${canon}>; rel="canonical"`; }
      return new Response(method === "HEAD" ? null : body, { status: 200, headers: h });
    }

    // /room and /room/info map to "lobby"; /room/<id> shards into named RoomObjects; /rooms reads the "$rooms" index.
    if (path === "/rooms") {
      if (!env.ROOM) return jsonReply({ active: null, rooms: [], players: 0 });
      return env.ROOM.get(env.ROOM.idFromName("$rooms")).fetch(new Request("https://internal/__registry"));
    }
    const roomRoute = parseRoomRoute(path);
    if (roomRoute?.error) return reply(400, "invalid room id\n", NO_STORE);
    if (roomRoute) {
      if (!roomRoute.info) {
        if ((request.headers.get("upgrade") || "").toLowerCase() !== "websocket") return websocketOnly();
        if (!env.ROOM) return unsupportedRoom("room");
        const qTrack = url.searchParams.get("track") || "";
        const fallbackTrack = (roomRoute.id.startsWith("gp-") && roomRoute.id !== "gp-lobby") ? roomRoute.id.slice(3) : "bahrain";
        const track = ROOM_ID_RE.test(qTrack) ? qTrack : fallbackTrack;
        const admit = await admitLobby(env, roomRoute.id, "gp", track);
        if (!admit.ok) return admit; // 409 lobby_locked, JSON with COOP/COEP
      }
      return toObject(env.ROOM, roomRoute, request, "room");
    }

    // Free Practice ghost relay: /practice (default) and /practice/<track> (on-demand per-track rooms).
    const practiceRoute = parsePracticeRoute(path);
    if (practiceRoute?.error) return reply(400, "invalid practice room\n", NO_STORE);
    if (practiceRoute) {
      if (!practiceRoute.info) {
        if ((request.headers.get("upgrade") || "").toLowerCase() !== "websocket") return websocketOnly();
        if (!env.PRACTICE) return unsupportedRoom("practice");
        if (env.ROOM) {
          const qTrack = url.searchParams.get("track") || "";
          const track = practiceRoute.name || (ROOM_ID_RE.test(qTrack) ? qTrack : "bahrain");
          const id = practiceRoute.name ? practiceRoute.id : "fp:practice";
          const admit = await admitLobby(env, id, "prac", track);
          if (!admit.ok) return admit;
        }
      }
      return toObject(env.PRACTICE, practiceRoute, request, "practice");
    }
    const key = keyFor(url.pathname);
    if (!key) return reply(400, "bad path\n", NO_STORE);
    const res = await serveAsset(request, env, ctx, key);
    if (isVersioned(key, url) && (res.status === 200 || res.status === 206 || res.status === 304)) res.headers.set("cache-control", IMMUTABLE);
    return res;
  },
};
