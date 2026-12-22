// Disc Range reader for browser builds: one IO Worker (fetch + persistent OPFS chunk cache + sliding-window
// prefetch + live IO telemetry) fed through a futex mailbox in wasm memory, sync XHR only as fallback, 192 MiB LRU
// cache, whole-file fetch for <=8 MiB assets but Bink movies (audio banks, mp3), and read-ahead that the reader earns: a cold
// read fetches 128 KiB, a contiguous run fetches 3x what it already read, a run past 1 MiB switches to whole 4 MiB grid
// chunks plus read-ahead one chunk deep, and the depth doubles (to 4) only when the reader catches the prefetch.
#include "data_range.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <emscripten.h>
#include <emscripten/threading.h>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

EM_JS_DEPS(f1ce_disc_range, "$UTF8ToString");

EM_JS(int, read_range, (const char* url, double size, double first, uint8_t* out, int length), {
    const path = UTF8ToString(url >>> 0);
    const outPtr = out >>> 0;
    const last = first + length - 1;
    const expected = 'bytes ' + first + '-' + last + '/' + size;
    const sleepSync = (ms) => {
        if (ms <= 0 || typeof SharedArrayBuffer === 'undefined' || typeof Atomics === 'undefined') return;
        Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, ms);
    };
    for (let attempt = 0; attempt < 4; ++attempt) {
        if (attempt > 0) sleepSync(attempt * 150);
        try {
            const xhr = new XMLHttpRequest();
            xhr.open('GET', path, false);
            xhr.responseType = 'arraybuffer';
            xhr.setRequestHeader('Range', 'bytes=' + first + '-' + last);
            xhr.send();
            if (xhr.status === 206 && xhr.getResponseHeader('Content-Range') === expected &&
                xhr.response?.byteLength === length) {
                HEAPU8.set(new Uint8Array(xhr.response), outPtr);
                return 1;
            }
            console.error('FCE disc (attempt ' + (attempt + 1) + '/4): expected ' + expected + ' from ' + path +
                          ', got HTTP ' + xhr.status + ' ' + xhr.getResponseHeader('Content-Range'));
        } catch (error) {
            console.error('FCE disc (attempt ' + (attempt + 1) + '/4): ' + path + ' ' + expected + ': ' + error);
        }
    }
    return 0;
});


// IO Worker: started once on the browser main thread (free under PROXY_TO_PTHREAD), shares wasmMemory, waits on the
// mailbox with Atomics.waitAsync. Requests check hotMap (prefetched RAM) -> inFlight (deduped) -> OPFS fce-disc-v1 ->
// streaming fetch() Range, copy bytes straight to caller buffer, persist to OPFS after waking caller, and emit live
// transfer telemetry (`io_status`) for the host UI.
static const char io_worker_src[] = R"JS(
const fnv = (s) => { let h = 0xcbf29ce484222325n; for (let i = 0; i < s.length; ++i) { h ^= BigInt(s.charCodeAt(i)); h = (h * 0x100000001b3n) & 0xffffffffffffffffn; } return h.toString(16).padStart(16, '0'); };
let mem = null, mbox = 0, dirP = null, base = '', capMb = 0;
const dir = () => (dirP = dirP || (navigator.storage?.getDirectory
  ? navigator.storage.getDirectory().then((root) => root.getDirectoryHandle('fce-disc-v1', { create: true }))
  : Promise.reject(new Error('OPFS unavailable')))
  .catch((e) => { dirP = null; throw e; }));
const chunkName = (url, size, first, length) => fnv(url + '|' + size) + '_' + first + '_' + length + '.bin';
// Coverage, not shape: a request is served from any chunk of the same file whose bytes contain it (prefetch grid,
// demand reads and OPFS copies use different shapes; exact names alone fetched 33 of online.wad's 203 MB twice).
const spanOf = (name) => { const m = /^([0-9a-f]{16})_(\d+)_(\d+)\.bin$/.exec(name); return m ? { key: m[1], first: +m[2], length: +m[3] } : null; };
const findCover = (map, key, first, length) => {
  if (!map) return null;
  for (const name of map.keys()) {
    if (!name.startsWith(key)) continue;
    const c = spanOf(name);
    if (c && c.key === key && c.first <= first && c.first + c.length >= first + length && (c.first !== first || c.length !== length)) return { name, off: first - c.first };
  }
  return null;
};
const shortFile = (u) => { try { return decodeURIComponent((u.split('?')[0].split('/').pop() || u)); } catch { return u; } };

// Budget + LRU: index = name -> { size, t }.
let indexP = null, idxMap = null, total = 0, budget = 0, writes = Promise.resolve();
const activeReads = new Set();
const inFlightWrites = new Map();
let inFlightWriteBytes = 0;
const IN_FLIGHT_WRITE_LIMIT = 64 * 1048576;
const inFlight = new Map();
const hotMap = new Map();
let hotBytes = 0;
const HOT_LIMIT = 80 * 1048576;

const hotPut = (name, bytes) => {
  if (!bytes || bytes.length > HOT_LIMIT) return;
  if (hotMap.has(name)) {
    const old = hotMap.get(name);
    hotMap.delete(name);
    hotBytes -= old.length;
  }
  while (hotBytes + bytes.length > HOT_LIMIT && hotMap.size > 0) {
    const first = hotMap.entries().next().value;
    hotMap.delete(first[0]);
    hotBytes -= first[1].length;
  }
  hotMap.set(name, bytes);
  hotBytes += bytes.length;
};
const hotTake = (name, length) => {
  if (!hotMap.has(name)) return null;
  const b = hotMap.get(name);
  hotMap.delete(name);
  hotBytes -= b.length;
  return b.length === length ? b : null;
};
const hotDrop = (name) => {
  const b = hotMap.get(name);
  if (!b) return;
  hotMap.delete(name);
  hotBytes -= b.length;
};

let ioTimer = 0, activeOps = new Map(), samples = [], totalNetBytes = 0, totalOpfsBytes = 0;
let burstNetBytes = 0, burstOpfsBytes = 0, lastProgressAt = 0, lastIdleAt = 0, nextOpId = 1, lastKind = 'opfs';
const noteBytes = (kind, n) => {
  const now = performance.now();
  lastProgressAt = now;
  lastKind = kind;
  if (kind === 'net') { totalNetBytes += n; burstNetBytes += n; }
  else { totalOpfsBytes += n; burstOpfsBytes += n; }
  samples.push({ t: now, n: kind === 'net' ? n : 0 });
  if (samples.length > 256) samples.splice(0, samples.length - 128);
};
const emitStatus = (force = false) => {
  const now = performance.now();
  while (samples.length && now - samples[0].t > 1200) samples.shift();
  let netWin = 0;
  for (const s of samples) netWin += s.n;
  const spanSec = samples.length ? Math.max(0.25, (now - samples[0].t) / 1000) : 1;
  const speedBps = activeOps.size > 0 ? Math.round(netWin / spanSec) : 0;
  let leadFile = '', minStart = Infinity;
  for (const op of activeOps.values()) {
    if (op.startedAt < minStart) { minStart = op.startedAt; leadFile = op.file; }
  }
  const stalledMs = activeOps.size > 0 && lastProgressAt > 0 ? Math.max(0, Math.round(now - Math.max(lastProgressAt, minStart))) : 0;
  if (activeOps.size > 0 || force) {
    postMessage({
      type: 'io_status', active: activeOps.size, netBytes: totalNetBytes, opfsBytes: totalOpfsBytes,
      burstNetBytes, burstOpfsBytes, lastKind, speedBps, file: leadFile, stalledMs,
    });
  }
  if (activeOps.size === 0 && ioTimer) { clearInterval(ioTimer); ioTimer = 0; }
};
const beginOp = (file) => {
  const id = nextOpId++;
  const now = performance.now();
  const wasIdle = activeOps.size === 0;
  if (wasIdle) {
    lastProgressAt = now;
    if (lastIdleAt > 0 && now - lastIdleAt > 2000) { burstNetBytes = 0; burstOpfsBytes = 0; }
  }
  activeOps.set(id, { file, startedAt: now });
  if (!ioTimer) ioTimer = setInterval(() => emitStatus(false), 150);
  if (wasIdle) emitStatus(true);
  return id;
};
const endOp = (id) => {
  activeOps.delete(id);
  if (activeOps.size === 0) { lastIdleAt = performance.now(); emitStatus(true); }
};

const index = () => (indexP = indexP || (async () => {
  const d = await dir(), idx = new Map();
  let scanned = 0;
  for await (const [name, h] of d.entries()) {
    if (h.kind !== 'file') continue;
    await withFileLock(name, async () => {
      try {
        const c = shCache.get(name);
        if (c) { const n = c.h.getSize(); idx.set(name, { size: n, t: Date.now() }); scanned += n; return; }
        const f = await h.getFile();
        idx.set(name, { size: f.size, t: f.lastModified });
        scanned += f.size;
      } catch (e) { console.warn('FCE opfs scan ' + name + ': ' + e); }
    });
  }
  total = scanned;
  if (capMb > 0) {
    budget = capMb * 1048576;
  } else {
    let est = null;
    try { est = await navigator.storage?.estimate?.(); } catch (e) { console.warn('FCE opfs estimate: ' + e); }
    budget = est?.quota ? Math.min(2 * 1073741824, Math.floor(est.quota * 0.25)) : 512 * 1048576;
  }
  await evict(idx, 0);
  idxMap = idx;
  return idx;
})().catch((e) => { indexP = null; throw e; }));
// Open SyncAccessHandles per chunk: a guest run through a 4 MiB grid chunk is many opfsReadAt calls, each of which
// paid getFileHandle + createSyncAccessHandle + close. A handle is exclusive per origin (another tab's open of the same
// chunk fails and that tab fetches it instead), so the cache stays small and short-lived: 32 handles, closed after
// 3 s unused, and closed before a write replaces or an eviction removes the file. Callers hold withFileLock(name).
const shCache = new Map();   // name -> { h, t } in use order
const SH_MAX = 32, SH_IDLE_MS = 3000;
let shTimer = 0;
const shClose = (name) => {
  const c = shCache.get(name);
  if (!c) return;
  shCache.delete(name);
  try { c.h.close(); } catch (e) { console.warn('FCE opfs close ' + name + ': ' + e); }
};
const shSweep = () => {
  const old = performance.now() - SH_IDLE_MS;
  for (const [name, c] of shCache) if (c.t < old && !fileLocks.has(name)) shClose(name);
  if (!shCache.size) { clearInterval(shTimer); shTimer = 0; }
};
const shKeep = (name, h) => {
  shCache.set(name, { h, t: performance.now() });
  for (const n of shCache.keys()) {
    if (shCache.size <= SH_MAX) break;
    if (n !== name && !fileLocks.has(n)) shClose(n);
  }
  if (!shTimer) shTimer = setInterval(shSweep, 1000);
};
async function shOpen(name) {
  const c = shCache.get(name);
  if (c) { shCache.delete(name); c.t = performance.now(); shCache.set(name, c); return c.h; }
  let fh;
  try { fh = await (await dir()).getFileHandle(name); }
  catch (e) { if (e.name !== 'NotFoundError') console.warn('FCE opfs open ' + name + ': ' + e); return null; }
  let h;
  try { h = await fh.createSyncAccessHandle(); }
  catch (e) { console.warn('FCE opfs lock ' + name + ': ' + e); return null; }
  shKeep(name, h);
  return h;
}
const fileLocks = new Map();
async function withFileLock(name, fn) {
  const prev = fileLocks.get(name) || Promise.resolve();
  const next = prev.then(fn, fn);
  fileLocks.set(name, next);
  try { return await next; }
  finally { if (fileLocks.get(name) === next) fileLocks.delete(name); }
}
async function evict(idx, need) {
  if (total + need <= budget) return;
  const d = await dir();
  for (const [name, e] of [...idx.entries()].sort((a, b) => a[1].t - b[1].t)) {
    if (total + need <= budget) break;
    if (activeReads.has(name) || inFlightWrites.has(name) || fileLocks.has(name)) continue;
    await withFileLock(name, async () => {
      if (activeReads.has(name) || inFlightWrites.has(name) || !idx.has(name)) return;
      shClose(name);
      idx.delete(name);
      total -= e.size;
      try { await d.removeEntry(name); }
      catch (err) { console.warn('FCE opfs evict ' + name + ': ' + err); }
    });
  }
}
async function opfsRead(name, length) {
  const pending = inFlightWrites.get(name);
  if (pending) {
    if (pending.length !== length) return null;
    const e = idxMap?.get(name);
    if (e) e.t = Date.now();
    return pending;
  }
  if (idxMap && !idxMap.has(name)) return null;
  return withFileLock(name, async () => {
    const p2 = inFlightWrites.get(name);
    if (p2) {
      if (p2.length !== length) return null;
      const e = idxMap?.get(name);
      if (e) e.t = Date.now();
      return p2;
    }
    if (idxMap && !idxMap.has(name)) return null;
    activeReads.add(name);
    try {
      const h = await shOpen(name);
      if (!h) return null;
      try {
        if (h.getSize() !== length) return null;
        const bytes = new Uint8Array(length);
        if (h.read(bytes, { at: 0 }) !== length) return null;
        const e = idxMap?.get(name);
        if (e) e.t = Date.now();
        return bytes;
      } catch (e) { shClose(name); throw e; }
    } finally { activeReads.delete(name); }
  });
}
async function opfsReadAt(name, off, length) {
  if (idxMap && !idxMap.has(name)) return null;
  return withFileLock(name, async () => {
    if (idxMap && !idxMap.has(name)) return null;
    activeReads.add(name);
    try {
      const h = await shOpen(name);
      if (!h) return null;
      try {
        if (h.getSize() < off + length) return null;
        const bytes = new Uint8Array(length);
        if (h.read(bytes, { at: off }) !== length) return null;
        const e = idxMap?.get(name);
        if (e) e.t = Date.now();
        return bytes;
      } catch (e) { shClose(name); throw e; }
    } finally { activeReads.delete(name); }
  });
}
// A held chunk (in flight, in RAM, being written, or in OPFS) that contains [first, first+length) of this file.
async function readCover(url, size, first, length) {
  const key = fnv(url + '|' + size);
  let c = findCover(inFlight, key, first, length);
  if (c) {
    const live = brcLive.get(c.name), b = live ? await brcUpTo(live, c.off + length) : await inFlight.get(c.name);
    if (b) return { bytes: b.subarray(c.off, c.off + length), src: 2 };
  }
  if ((c = findCover(hotMap, key, first, length))) {
    const b = hotMap.get(c.name);
    if (b) return { bytes: b.subarray(c.off, c.off + length), src: 1 };
  }
  if ((c = findCover(inFlightWrites, key, first, length))) {
    const b = inFlightWrites.get(c.name);
    if (b) return { bytes: b.subarray(c.off, c.off + length), src: 1 };
  }
  if ((c = findCover(idxMap, key, first, length))) { const b = await opfsReadAt(c.name, c.off, length); if (b) return { bytes: b, src: 1 }; }
  if (brc.has(url)) {
    const i0 = gridIndex(first), i1 = gridIndex(first + length - 1);
    if (i1 > i0) {
      const slices = [];
      let allLocal = true;
      for (let i = i0; i <= i1; ++i) {
        const [s, n] = gridSpan(i, size), cn = chunkName(url, size, s, n);
        const a = Math.max(first, s), b = Math.min(first + length, s + n);
        const held = hotMap.get(cn) || inFlightWrites.get(cn);
        if (held && held.length === n) { slices.push(held.subarray(a - s, b - s)); continue; }
        if (idxMap?.has(cn)) {
          const part = await opfsReadAt(cn, a - s, b - a);
          if (part) { slices.push(part); continue; }
        }
        allLocal = false;
        break;
      }
      if (allLocal) {
        const out = new Uint8Array(length);
        let off = 0;
        for (const s of slices) { out.set(s, off); off += s.length; }
        return { bytes: out, src: 1 };
      }
    }
  }
  return null;
}
// Writes run one at a time off the critical path; inFlightWrites bridges readers during queued/active writes.
const opfsWrite = (name, bytes) => {
  if (!bytes || bytes.length > IN_FLIGHT_WRITE_LIMIT || inFlightWriteBytes + bytes.length > IN_FLIGHT_WRITE_LIMIT) return Promise.resolve();
  const prevQueued = inFlightWrites.get(name);
  if (prevQueued) inFlightWriteBytes -= prevQueued.length;
  inFlightWrites.set(name, bytes);
  inFlightWriteBytes += bytes.length;
  writes = writes.then(async () => {
    let idx;
    try { idx = await index(); }
    catch (e) { console.warn('FCE opfs index, not caching ' + name + ': ' + e); return; }
    if (bytes.length > budget) return;
    const old = idx.get(name);
    if (old && old.size === bytes.length) { old.t = Date.now(); return; }
    const need = bytes.length - (old ? old.size : 0);
    await evict(idx, Math.max(0, need));
    if (total + need > budget) return;
    await withFileLock(name, async () => {
      if (activeReads.has(name) || total + need > budget) return;
      const d = await dir();
      shClose(name);
      try {
        const h = await (await d.getFileHandle(name, { create: true })).createSyncAccessHandle();
        try { h.truncate(0); h.write(bytes, { at: 0 }); h.flush(); } catch (e) { h.close(); throw e; }
        shKeep(name, h);   // the next read of this chunk reuses it
        if (old) total -= old.size;
        idx.set(name, { size: bytes.length, t: Date.now() });
        total += bytes.length;
      } catch (e) {
        console.warn('FCE opfs write ' + name + ' (' + (total >> 20) + '/' + (budget >> 20) + ' MiB): ' + e);
        if (old) { idx.delete(name); total -= old.size; }
        await d.removeEntry(name).catch((err) => console.warn('FCE opfs drop partial ' + name + ': ' + err));
      }
    });
  }).finally(() => {
    if (inFlightWrites.get(name) === bytes) { inFlightWrites.delete(name); inFlightWriteBytes -= bytes.length; }
  });
  return writes;
};
// prio: 'high' for guest reads, 'low' for prefetch and warm (browsers without fetch priority ignore it). sig: an outer
// abort (a warm fetch preempted by a guest read) cancels headers and body alike.
const prioOf = (isBg, silent) => (isBg || silent ? 'low' : 'high');
const isAbort = (sig) => Boolean(sig && sig.aborted);
async function fetchHeaders(url, init, headerMs, prio, sig) {
  const ac = new AbortController();
  if (sig) { if (sig.aborted) ac.abort(sig.reason); else sig.addEventListener('abort', () => ac.abort(sig.reason), { once: true }); }
  if (prio) init = { ...init, priority: prio };
  const timer = setTimeout(() => ac.abort(new Error('header timeout ' + headerMs + 'ms')), headerMs);
  try { return { r: await fetch(url, { ...init, signal: ac.signal }), ac }; }
  finally { clearTimeout(timer); }
}
async function readIdle(reader, ac, idleMs) {
  let timer;
  try {
    return await Promise.race([
      reader.read(),
      new Promise((_, reject) => {
        timer = setTimeout(() => { ac.abort(new Error('body idle ' + idleMs + 'ms')); reject(new Error('body idle ' + idleMs + 'ms')); }, idleMs);
      }),
    ]);
  } finally { clearTimeout(timer); }
}
async function netRead(url, size, first, length, prio, sig) {
  const last = first + length - 1, expected = 'bytes ' + first + '-' + last + '/' + size;
  for (let attempt = 0; attempt < 4; ++attempt) {
    if (isAbort(sig)) return null;
    if (attempt > 0) await new Promise((r) => setTimeout(r, attempt * 150));
    try {
      const { r, ac } = await fetchHeaders(new URL(url, base), { headers: { Range: 'bytes=' + first + '-' + last } }, 8000, prio, sig);
      if (r.status !== 206 || r.headers.get('Content-Range') !== expected) {
        r.body?.cancel?.().catch((e) => console.debug('FCE disc cancel:', e));
        console.error('FCE disc (attempt ' + (attempt + 1) + '/4): expected ' + expected + ' from ' + url + ', got HTTP ' + r.status + ' ' + r.headers.get('Content-Range'));
        continue;
      }
      let body;
      if (r.body && typeof r.body.getReader === 'function') {
        const reader = r.body.getReader();
        body = new Uint8Array(length);
        let off = 0;
        for (;;) {
          const { done, value } = await readIdle(reader, ac, 12000);
          if (done) break;
          if (off + value.byteLength > length) {
            reader.cancel().catch((e) => console.debug('FCE disc cancel:', e));
            off = -1;
            break;
          }
          body.set(value, off);
          off += value.byteLength;
          noteBytes('net', value.byteLength);
        }
        if (off !== length) {
          console.error('FCE disc (attempt ' + (attempt + 1) + '/4): body size ' + off + ' != ' + length + ' from ' + url);
          continue;
        }
      } else {
        body = new Uint8Array(await r.arrayBuffer());
        if (body.length !== length) {
          console.error('FCE disc (attempt ' + (attempt + 1) + '/4): expected ' + length + ' B from ' + url + ', got ' + body.length);
          continue;
        }
        noteBytes('net', body.length);
      }
      return body;
    } catch (e) {
      if (isAbort(sig)) return null;   // preempted warm fetch: requeued by preemptWarm, not a network failure
      console.error('FCE disc (attempt ' + (attempt + 1) + '/4): ' + url + ' ' + expected + ': ' + e);
    }
  }
  return null;
}
// Brotli grid chunks (tools/stage_brc.py, manifest "brc"): for a listed file the network unit is the reader grid chunk
// (grid_end_of below), fetched whole from <url>.brc/<i> and decoded by the browser (Content-Encoding: br) as it streams.
// A read inside the chunk is served as soon as the decoded prefix covers it (brcLive), not when the whole 4 MiB is in;
// the finished chunk is held like any chunk (inFlight, OPFS) so findCover serves every later read inside it. The decoded
// length must equal the grid chunk before it is cached, and a file whose chunk cannot be had goes back to Range reads.
let brc = new Set();
const GRID = 4194304, FIRST = 1048576;
const gridIndex = (pos) => (pos < FIRST ? 0 : Math.floor(pos / GRID) + 1);
const gridSpan = (i, size) => { const s = i === 0 ? 0 : i === 1 ? FIRST : (i - 1) * GRID; return [s, Math.min(size, i === 0 ? FIRST : i * GRID) - s]; };
// name -> { buf, got, waiters }: buf holds the decoded prefix [0, got) of a chunk in flight (the whole chunk once it is
// held), null when it cannot be had.
const brcLive = new Map();
const brcWake = (live) => {
  live.waiters = live.waiters.filter((w) => { if (live.buf === null || live.got >= w.end) { w.resolve(live.buf); return false; } return true; });
};
const brcUpTo = (live, end) => (live.buf === null || live.got >= end ? Promise.resolve(live.buf) : new Promise((resolve) => live.waiters.push({ end, resolve })));
async function brcFetch(url, length, live, prio, sig) {
  for (let attempt = 0; attempt < 3; ++attempt) {
    if (isAbort(sig)) return null;
    if (attempt > 0) await new Promise((r) => setTimeout(r, attempt * 150));
    try {
      const { r, ac } = await fetchHeaders(new URL(url, base), {}, 15000, prio, sig);
      if (r.status !== 200) {
        r.body?.cancel?.().catch((e) => console.debug('FCE brc cancel:', e));
        console.warn('FCE disc (attempt ' + (attempt + 1) + '/3): HTTP ' + r.status + ' for ' + url);
        if (r.status >= 500 || r.status === 408 || r.status === 429) continue;
        return null;
      }
      if (live.buf.length !== length) live.buf = new Uint8Array(length);
      const body = live.buf, reader = r.body.getReader();
      let off = 0;
      for (;;) {
        const { done, value } = await readIdle(reader, ac, 15000);
        if (done) break;
        if (off + value.byteLength > length) { reader.cancel().catch((e) => console.debug('FCE brc cancel:', e)); off = -1; break; }
        body.set(value, off);
        off += value.byteLength;
        noteBytes('net', value.byteLength);
        if (off > live.got) { live.got = off; brcWake(live); }   // a retry rewrites the same bytes, so the prefix stands
      }
      if (off === length) return body;
      console.error('FCE disc (attempt ' + (attempt + 1) + '/3): decoded ' + off + ' != ' + length + ' B from ' + url);
    } catch (e) {
      if (isAbort(sig)) return null;   // preempted warm fetch: requeued by preemptWarm, not a network failure
      console.error('FCE disc (attempt ' + (attempt + 1) + '/3): ' + url + ': ' + e);
    }
  }
  return null;
}
function brcChunk(url, size, i, isBg, silent = false, sig = null) {
  const [first, length] = gridSpan(i, size), name = chunkName(url, size, first, length);
  const known = brcLive.get(name);
  if (known) return known;
  const live = { buf: new Uint8Array(0), got: 0, waiters: [] };
  const p = (async () => {
    const held = hotMap.get(name) || inFlightWrites.get(name);
    if (held && held.length === length) return held;
    const cached = await opfsRead(name, length).catch(() => null);
    if (cached) { noteBytes('opfs', length); return cached; }
    const opId = silent ? 0 : beginOp(shortFile(url));
    try {
      const bytes = await brcFetch(url + '.brc/' + i, length, live, prioOf(isBg, silent), sig);
      if (bytes) {
        if (isBg) hotPut(name, bytes);
        opfsWrite(name, bytes).catch((e) => console.warn('FCE opfs write ' + name + ': ' + e));
      }
      return bytes;
    } finally { if (opId) endOp(opId); }
  })().catch((e) => { console.error('FCE disc brc ' + url + ': ' + e); return null; }).then((bytes) => {
    live.buf = bytes;
    live.got = bytes ? length : 0;
    brcWake(live);
    return bytes;
  }).finally(() => {
    if (inFlight.get(name) === p) inFlight.delete(name);
    if (brcLive.get(name) === live) brcLive.delete(name);
  });
  live.done = p;   // the warm queue waits on the whole chunk (pumpWarm); guest reads use the live prefix
  brcLive.set(name, live);
  inFlight.set(name, p);
  return live;
}
async function brcRead(url, size, first, length, isBg, silent = false) {
  const i0 = gridIndex(first), i1 = gridIndex(first + length - 1), parts = [];
  for (let i = i0; i <= i1; ++i) {
    const [s, n] = gridSpan(i, size);
    parts.push(brcUpTo(brcChunk(url, size, i, isBg, silent), Math.min(first + length, s + n) - s));
  }
  const got = await Promise.all(parts);
  if (got.some((b) => !b)) { brc.delete(url); console.warn('FCE disc: ' + url + ' back to Range reads'); return null; }
  const out = i0 === i1 ? null : new Uint8Array(length);
  for (let i = i0, off = 0; i <= i1; ++i) {
    const [s, n] = gridSpan(i, size), a = Math.max(first, s), b = Math.min(first + length, s + n);
    if (!out) return got[0].subarray(a - s, b - s);
    out.set(got[i - i0].subarray(a - s, b - s), off);
    off += b - a;
  }
  return out;
}
function fetchDedup(name, url, size, first, length, isBg, silent = false, sig = null) {
  if (inFlight.has(name)) return inFlight.get(name);
  if (brc.has(url)) return brcRead(url, size, first, length, isBg, silent).then((b) => b || fetchDedup(name, url, size, first, length, isBg, silent));
  const p = (async () => {
    const opId = silent ? 0 : beginOp(shortFile(url));
    try {
      const bytes = await netRead(url, size, first, length, prioOf(isBg, silent), sig);
      if (bytes) {
        if (isBg) hotPut(name, bytes);
        opfsWrite(name, bytes).catch((e) => console.warn('FCE opfs write ' + name + ': ' + e));
      }
      return bytes;
    } finally {
      if (inFlight.get(name) === p) inFlight.delete(name);
      if (opId) endOp(opId);
    }
  })();
  inFlight.set(name, p);
  return p;
}

const bgQueue = [], bgQueued = new Set();
let bgActive = 0;
const MAX_BG_NET = 8;
function pumpBg() {
  const lim = guestNet > 0 ? 2 : MAX_BG_NET;
  while (bgActive < lim && bgQueue.length > 0) {
    const item = bgQueue.shift();
    bgQueued.delete(item.name);
    if (hotMap.has(item.name) || inFlight.has(item.name) || inFlightWrites.has(item.name)) continue;
    bgActive++;
    (async () => {
      const idx = await index().catch(() => null);
      if (idx && idx.has(item.name)) return;
      await fetchDedup(item.name, item.url, item.size, item.first, item.length, true);
    })().catch((e) => console.warn('FCE prefetch ' + item.name + ': ' + e))
       .finally(() => { bgActive--; pumpBg(); });
  }
}
function enqueueBg(url, size, first, length) {
  if (length <= 0 || first < 0 || first >= size) return;
  if (brc.has(url)) {
    const i0 = gridIndex(first), i1 = gridIndex(Math.min(size, first + length) - 1);
    if (i1 > i0 || first !== gridSpan(i0, size)[0] || length !== gridSpan(i0, size)[1]) {
      for (let i = i0; i <= i1; ++i) {
        const [s, n] = gridSpan(i, size);
        enqueueBg(url, size, s, n);
      }
      return;
    }
  }
  const name = chunkName(url, size, first, length);
  if (hotMap.has(name) || inFlight.has(name) || inFlightWrites.has(name) || bgQueued.has(name)) return;
  if (idxMap && idxMap.has(name)) return;
  const key = name.slice(0, 16);
  if (findCover(inFlight, key, first, length) || findCover(hotMap, key, first, length) || findCover(idxMap, key, first, length)) return;
  bgQueued.add(name);
  bgQueue.push({ name, url, size, first, length });
  pumpBg();
}

// Track warm (index.html fceWarmTrack): the predicted circuit's race read set, as the chunks the reader will ask for,
// fetched into OPFS while the player is in the menus. Low priority: four chunks at a time (was two: the link sat
// idle between chunks on far WAN links), none started while a guest read waits on the network; a new target replaces the queue (chunks in flight finish), and the guest opening another
// track's .tbf (a race elsewhere, the attract demo) drops it, so those loads get the link alone. Silent (no IO pill).
let warmQ = [], warmActive = 0, guestNet = 0, warmTrack = '', warmT0 = 0, warmGot = 0, warmHad = 0;
// Warm fetches in flight (never guest reads): { ctrl, item, url, key, s, e, name, track, joined }. A guest read that must
// go to the network aborts every one it does not overlap, so a far WAN link carries the read alone; their items go back
// to the front of warmQ and run again once guestNet drops to 0. A warm fetch a guest already waits on is never cut.
const warmLive = new Set();
function preemptWarm(key, first, length) {
  const back = [];
  for (const w of warmLive) {
    if (w.joined || (w.key === key && w.s < first + length && first < w.e)) continue;
    if (w.live && w.live.waiters.length > 0) continue;
    warmLive.delete(w);
    if (w.live && brcLive.get(w.name) === w.live) brcLive.delete(w.name);
    if (inFlight.get(w.name) === (w.live ? w.live.done : w.promise)) inFlight.delete(w.name);
    w.ctrl.abort(new DOMException('preempted by a guest read', 'AbortError'));
    if (w.track === warmTrack) back.push(w.item);
  }
  if (back.length) warmQ = back.concat(warmQ);
}
const warmJoin = (name) => { for (const w of warmLive) if (w.name === name) w.joined = true; };
function pumpWarm() {
  while (warmActive < 4 && guestNet === 0 && warmQ.length > 0) {
    const it = warmQ.shift(), name = chunkName(it.url, it.size, it.first, it.length), key = name.slice(0, 16);
    if (idxMap?.has(name) || inFlight.has(name) || inFlightWrites.has(name) || hotMap.has(name) ||
        findCover(inFlight, key, it.first, it.length) || findCover(hotMap, key, it.first, it.length) ||
        findCover(idxMap, key, it.first, it.length) || findCover(inFlightWrites, key, it.first, it.length)) { warmHad += it.length; continue; }
    warmActive++;
    const track = warmTrack;
    const ctrl = new AbortController(), useBrc = brc.has(it.url);
    const [ws, wn] = useBrc ? gridSpan(gridIndex(it.first), it.size) : [it.first, it.length];
    const entry = { ctrl, item: it, url: it.url, key, s: ws, e: ws + wn, name: chunkName(it.url, it.size, ws, wn), track, joined: false, live: null, promise: null };
    warmLive.add(entry);
    let job;
    if (useBrc) {
      entry.live = brcChunk(it.url, it.size, gridIndex(it.first), false, true, ctrl.signal);
      job = entry.live.done.then((b) => {
        if (b || ctrl.signal.aborted) return b;
        brc.delete(it.url);
        return fetchDedup(name, it.url, it.size, it.first, it.length, false, true, ctrl.signal);
      });
    } else {
      job = fetchDedup(name, it.url, it.size, it.first, it.length, false, true, ctrl.signal);
      entry.promise = job;
    }
    job
      .then((b) => { if (b) warmGot += it.length; })
      .catch((e) => { if (!ctrl.signal.aborted) console.warn('FCE warm ' + name + ': ' + e); })
      .finally(() => {
        warmLive.delete(entry);
        warmActive--;
        if (warmActive === 0 && warmQ.length === 0 && track === warmTrack && warmT0)
          console.log('[warm] track ' + track + ' in OPFS: ' + (warmGot / 1048576).toFixed(1) + ' MB fetched, ' + (warmHad / 1048576).toFixed(1) + ' MB already held, ' + ((performance.now() - warmT0) / 1000).toFixed(1) + ' s');
        if (warmActive === 0 && warmQ.length === 0) warmT0 = 0;
        pumpWarm();
      });
  }
}
function warm(track, items) {
  warmQ = items; warmTrack = track; warmT0 = performance.now(); warmGot = 0; warmHad = 0;
  index().catch(() => null).then(pumpWarm);
}
const tbfRe = /\/tracks\/([^/]+)\/([^/]+)\.tbf$/;
async function serve(p) {
  let dv = new DataView(mem.buffer);
  const urlPtr = dv.getUint32(p + 8, true), out = dv.getUint32(p + 12, true), length = dv.getInt32(p + 16, true);
  const size = dv.getFloat64(p + 24, true), first = dv.getFloat64(p + 32, true);
  let end = urlPtr; const heap = new Uint8Array(mem.buffer); while (heap[end]) ++end;
  const url = new TextDecoder().decode(heap.slice(urlPtr, end));
  const name = chunkName(url, size, first, length);
  const file = shortFile(url);
  const tbf = tbfRe.exec(url);
  if (tbf && tbf[1] === tbf[2] && first === 0) {   // a race loads this circuit: the page keeps it as the next guess
    postMessage({ type: 'track', name: tbf[1] });
    if (tbf[1] !== warmTrack && warmQ.length) {   // the next Main Menu sends the guess again
      console.log('[warm] track ' + warmTrack + ' dropped: the guest loads ' + tbf[1]);
      warmQ = []; warmTrack = '';
      postMessage({ type: 'warm_dropped' });
    }
  }
  let bytes = hotTake(name, length), src = 0;
  if (bytes) {
    src = 1;
  } else if (inFlight.has(name)) {
    const opId = beginOp(file);
    warmJoin(name);
    guestNet++;
    try { bytes = await inFlight.get(name); }
    finally { guestNet--; if (guestNet === 0) { pumpBg(); pumpWarm(); } endOp(opId); }
    if (bytes && bytes.length === length) { hotDrop(name); src = 2; }
    else bytes = null;
  }
  if (!bytes) {
    const opId = beginOp(file);
    try {
      try { bytes = await opfsRead(name, length); if (bytes) { src = 1; noteBytes('opfs', bytes.length); } }
      catch (e) { console.warn('FCE opfs read ' + name + ': ' + e); }
      if (!bytes) {
        const cover = findCover(inFlight, name.slice(0, 16), first, length), netCover = Boolean(cover);
        if (netCover) { warmJoin(cover.name); guestNet++; }
        try { const r = await readCover(url, size, first, length); if (r) { bytes = r.bytes; src = r.src; if (src === 1) noteBytes('opfs', length); } }
        catch (e) { console.warn('FCE cover read ' + name + ': ' + e); }
        finally { if (netCover) { guestNet--; if (guestNet === 0) { pumpBg(); pumpWarm(); } } }
      }
    } finally { endOp(opId); }
  }
  if (!bytes) {
    const joined = inFlight.has(name);
    if (joined) warmJoin(name);
    else if (warmLive.size) preemptWarm(name.slice(0, 16), first, length);
    guestNet++;
    try { bytes = await fetchDedup(name, url, size, first, length, false); }
    finally { guestNet--; if (guestNet === 0) { pumpBg(); pumpWarm(); } }
    if (bytes) src = joined ? 2 : 3;
  }
  if (bytes) new Uint8Array(mem.buffer).set(bytes, out);
  dv = new DataView(mem.buffer);
  dv.setInt32(p + 4, src, true);
  const words = new Int32Array(mem.buffer);
  Atomics.store(words, p >>> 2, 1);
  Atomics.notify(words, p >>> 2);
}
async function loop() {
  for (;;) {
    const words = new Int32Array(mem.buffer);
    const req = Atomics.load(words, mbox);
    if (req === 0) {
      if (typeof Atomics.waitAsync === 'function') await Atomics.waitAsync(words, mbox, 0).value;
      else await new Promise((r) => setTimeout(r, 2));
      continue;
    }
    Atomics.store(words, mbox, 0);
    Atomics.notify(words, mbox);
    serve(req >>> 0).catch((e) => { console.error('FCE disc serve: ' + e); const p = req >>> 0, w = new Int32Array(mem.buffer); Atomics.store(w, (p >>> 2) + 1, 0); Atomics.store(w, p >>> 2, 1); Atomics.notify(w, p >>> 2); });
  }
}
onmessage = (e) => {
  if (e.data && e.data.cmd === 'prefetch') {
    enqueueBg(e.data.url, e.data.size, e.data.first, e.data.length);
    return;
  }
  if (e.data && e.data.cmd === 'warm') { warm(e.data.track, e.data.items); return; }
  mem = e.data.mem; mbox = e.data.mbox >>> 2; base = e.data.base; capMb = e.data.capMb; brc = new Set(e.data.brc);
  if (e.data.breakOpfs && navigator.storage) navigator.storage.getDirectory = () => Promise.reject(new Error('OPFS disabled by F1CE_OPFS=0'));
  if (navigator.storage?.getDirectory && !e.data.breakOpfs) index().catch((e) => console.warn('FCE opfs index: ' + e));
  loop();
};
)JS";

static int io_worker_start(int32_t* mailbox) {
    return MAIN_THREAD_EM_ASM_INT({
        if (typeof Worker === 'undefined') {
            console.warn('FCE disc: IO worker unavailable, sync XHR fallback');
            return 0;
        }
        const src = UTF8ToString($1);
        try {
            const w = new Worker(URL.createObjectURL(new Blob([src], { type: 'text/javascript' })));
            const dead = ($0 >>> 2) + 1;
            w.onmessage = (ev) => {
                if (ev.data && ev.data.type === 'io_status' && typeof globalThis.fceOnIoStatus === 'function') {
                    globalThis.fceOnIoStatus(ev.data);
                } else if (ev.data && ev.data.type === 'track') {
                    try { localStorage.setItem('fce.lastTrack', ev.data.name); } catch (e) { console.debug('[warm] lastTrack:', e?.name || e); }
                } else if (ev.data && ev.data.type === 'warm_dropped') {
                    globalThis.fceWarmDropped?.();
                }
            };
            w.onerror = (e) => {
                console.error('FCE disc IO worker failed: ' + (e.message || e));
                // Terminate BEFORE marking dead so no in-flight serve() can write into freed IoReq/out buffers.
                try { w.terminate(); } catch (err) { console.warn('FCE disc IO worker terminate:', err); }
                if (globalThis.__fceIoWorker === w) globalThis.__fceIoWorker = null;
                const words = new Int32Array(wasmMemory.buffer);
                Atomics.store(words, dead, 1);
                Atomics.notify(words, dead);
            };
            w.postMessage({ mem: wasmMemory, mbox: $0 >>> 0, base: location.href, brc: Module['f1ceBrc'] || [], breakOpfs: /[?&]F1CE_OPFS=0/.test(location.search),
                            capMb: +(/[?&]F1CE_OPFS_MB=([0-9]+)/.exec(location.search)?.[1] || 0) });
            globalThis.__fceIoWorker = w;
            globalThis.fceOnIoWorker?.(w);   // index.html: the online boot's prefetch plan
            return 1;
        } catch (e) {
            console.warn('FCE disc: IO worker start failed, sync XHR fallback: ' + e);
            return 0;
        }
    }, mailbox, io_worker_src);
}

namespace wasm_data {
namespace {
struct IoReq {
    int32_t state = 0;     // 0 pending, 1 done (IO worker notifies here)
    int32_t source = 0;    // 0 failed, 1 OPFS, 2 network
    uint32_t url = 0;
    uint32_t out = 0;
    int32_t length = 0;
    int32_t pad = 0;
    double size = 0;
    double first = 0;
};
static_assert(offsetof(IoReq, url) == 8 && offsetof(IoReq, out) == 12 && offsetof(IoReq, length) == 16 &&
              offsetof(IoReq, size) == 24 && offsetof(IoReq, first) == 32, "layout read by the IO worker");

alignas(8) int32_t io_words[2] = {0, 0};   // [0] mailbox (IoReq address), [1] worker died
std::once_flag io_once;
std::atomic<bool> io_up{false};
std::mutex io_submit_mutex;

const char* intern_url(const std::string& url) {
    static std::mutex m;
    static std::unordered_map<std::string, const char*> pool;
    static std::deque<std::string> storage;
    std::lock_guard lk(m);
    auto it = pool.find(url);
    if (it != pool.end()) return it->second;
    storage.push_back(url);
    const char* ptr = storage.back().c_str();
    pool.emplace(storage.back(), ptr);
    return ptr;
}

void ensure_io_started() {
    std::call_once(io_once, [] { io_up = io_worker_start(io_words) != 0; });
}

// 1 = OPFS/hot hit, 2 = network, 0 = IO worker missing or failed (caller falls back to sync XHR).
int io_read(const std::string& url, uint64_t size, uint64_t first, uint8_t* out, int length) {
    ensure_io_started();
    if (!io_up) return 0;
    auto* mailbox = reinterpret_cast<std::atomic<int32_t>*>(&io_words[0]);
    auto* dead = reinterpret_cast<std::atomic<int32_t>*>(&io_words[1]);
    IoReq req;
    req.url = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(url.c_str()));
    req.out = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(out));
    req.length = length;
    req.size = static_cast<double>(size);
    req.first = static_cast<double>(first);
    auto* state = reinterpret_cast<std::atomic<int32_t>*>(&req.state);
    {
        std::lock_guard submit(io_submit_mutex);
        for (int32_t cur; (cur = mailbox->load()) != 0 && !dead->load();)
            emscripten_futex_wait(mailbox, static_cast<uint32_t>(cur), 50);
        if (dead->load()) { io_up = false; return 0; }
        mailbox->store(static_cast<int32_t>(reinterpret_cast<uintptr_t>(&req)));
        emscripten_futex_wake(mailbox, 1);
    }
    // The IO worker owns req until state flips; it never times out on its own, so a dead worker is the only exit.
    while (!state->load()) {
        if (dead->load()) { io_up = false; return 0; }
        emscripten_futex_wait(state, 0, 1000);
    }
    return req.source;
}

constexpr uint64_t block_size = 1024 * 1024;
constexpr uint64_t request_limit = 4 * block_size;
constexpr uint64_t whole_file_limit = 8 * block_size;
// Small files come in whole, in one round trip, except Bink movies: the player consumes one in ~734 sequential reads and
// shows frame 1 after the first block, so the whole 5.7 MiB up front only delays the first frame by ~1 s on a real link.
// They take the streaming path (1 MiB first block, then the sequential read-ahead window).
bool fetch_whole(const std::string& url, uint64_t size) {
    if (size > whole_file_limit) return false;
    if (url.size() > 4) {
        std::string ext = url.substr(url.size() - 4);
        for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (ext == ".bik") return false;
    }
    return true;
}
size_t cache_limit() {
    static const size_t v = [] {
        const char* e = getenv("F1CE_CACHE_MB");
        const int mb = e ? std::clamp(atoi(e), 16, 256) : 192;
        return static_cast<size_t>(mb) * block_size;
    }();
    return v;
}   // one circuit's .wad + .pss set (95-130 MiB) stays resident on desktop; mobile lowers via F1CE_CACHE_MB
constexpr size_t max_prefetch_queue = 8;
// Cold reads and short runs (commentary clips: 24-64 KiB at random offsets, one per few seconds of racing) fetched
// 1 MiB each, 95% never read. 128 KiB costs one round trip like 1 MiB and covers every clip in the race trace.
constexpr uint64_t cold_unit = 128 * 1024;
constexpr int max_depth = 4;

struct Block {
    std::string url;
    uint64_t start = 0;
    uint64_t len = 0;
    std::vector<uint8_t> bytes;
    int source = 0;   // io_read source: 1 worker RAM/OPFS, 2 joined a worker fetch in flight, 3 network; 4 sync XHR
    bool ready = false;
    bool failed = false;

    uint64_t end() const { return start + len; }
};

// One contiguous run per file. A run grows its fetches with what it has read; past 1 MiB it is engaged (seq_active):
// whole grid chunks, the next one prefetched, `depth` chunks hinted to the IO worker. A boot run that reads 35 MiB at
// 1.4 MB/s never catches a 4 MiB chunk in flight and stays at depth 1; a track .sg read at 16 MB/s does and goes to 4.
struct SeqHint {
    std::string url;
    uint64_t next_start = 0;
    uint64_t run_start = 0;
    uint64_t prefetched_end = 0;
    int depth = 1;
    bool seq_active = false;
};

struct PrefetchJob {
    std::string url;
    uint64_t size = 0;
    uint64_t start = 0;
    uint64_t span = 0;
};

std::mutex cache_mutex;
std::condition_variable cache_cv;
std::list<std::shared_ptr<Block>> cache;   // most recently used first
size_t cached_bytes = 0;
std::deque<SeqHint> seq_hints;

std::mutex prefetch_mutex;
std::condition_variable prefetch_cv;
std::deque<PrefetchJob> prefetch_queue;
bool prefetch_started = false;

// Keep fetch samples together without making the RSX wait on a network request.
std::mutex fetch_perf_mutex;
struct FetchPerf {
    uint64_t count = 0, bytes = 0;
    double total_ms = 0, max_ms = 0;
} fetch_perf;
std::atomic<uint64_t> max_cache_wait_us{0};

// The canonical chunk grid (0..1M, 1M..4M, 4M..8M, ...) that fs.cpp's prefetch waves use: a fetch never crosses it, so
// the IO worker serves it from one prefetched chunk (a request spanning two chunks misses both and goes to the net).
uint64_t grid_end_of(uint64_t pos) { return pos < block_size ? block_size : (pos / request_limit + 1) * request_limit; }

void evict_lru_locked(size_t need) {
    const size_t lim = cache_limit();
    if (cached_bytes + need <= lim) return;
    for (auto it = cache.end(); it != cache.begin() && cached_bytes + need > lim; ) {
        --it;
        if (!(*it)->ready) continue;   // never evict an in-flight fetch
        cached_bytes -= (*it)->bytes.size();
        it = cache.erase(it);
    }
}

bool has_block_locked(const std::string& url, uint64_t pos) {
    for (const auto& b : cache) {
        if (b->url == url && b->start <= pos && pos < b->end()) return true;
    }
    return false;
}

// A cold fetch starts at the 128 KiB unit below the read, but never before the end of a cached block of the file that
// ends at or before the read (it would refetch those bytes, and a clamp against that block could leave the read out).
uint64_t clamp_start_locked(const std::string& url, uint64_t start, uint64_t position) {
    for (const auto& b : cache) {
        if (b->url == url && b->end() > start && b->end() <= position) start = b->end();
    }
    return start;
}

uint64_t clamp_end_locked(const std::string& url, uint64_t start, uint64_t end) {
    for (const auto& b : cache) {
        if (b->url == url && b->start > start) end = std::min(end, b->start);
    }
    return end;
}

std::shared_ptr<Block> start_and_fetch(std::unique_lock<std::mutex>& lock,
                                       const std::string& url, uint64_t size,
                                       uint64_t start, uint64_t span) {
    auto blk = std::make_shared<Block>();
    blk->url = url;
    blk->start = start;
    blk->len = span;
    cache.push_front(blk);

    lock.unlock();
    std::vector<uint8_t> buf(static_cast<size_t>(span));
    const double fetch_start = emscripten_get_now();
    const int source = io_read(url, size, start, buf.data(), static_cast<int>(span));
    const bool fetched = source != 0 || read_range(url.c_str(), size, start, buf.data(), static_cast<int>(span));
    const double fetch_ms = emscripten_get_now() - fetch_start;
    {
        std::lock_guard perf_lock(fetch_perf_mutex);
        ++fetch_perf.count;
        fetch_perf.total_ms += fetch_ms;
        fetch_perf.max_ms = std::max(fetch_perf.max_ms, fetch_ms);
        if (fetched) fetch_perf.bytes += span;
    }
    lock.lock();

    blk->source = source ? source : 4;
    if (fetched) {
        evict_lru_locked(buf.size());
        blk->bytes = std::move(buf);
        blk->ready = true;
        cached_bytes += blk->bytes.size();
    } else {
        blk->failed = true;
        blk->ready = true;
        for (auto it = cache.begin(); it != cache.end(); ++it) {
            if (*it == blk) { cache.erase(it); break; }
        }
    }
    cache_cv.notify_all();
    return blk;
}

void prefetch_worker_loop() {
    for (;;) {
        PrefetchJob job;
        {
            std::unique_lock plk(prefetch_mutex);
            prefetch_cv.wait(plk, [] { return !prefetch_queue.empty(); });
            job = std::move(prefetch_queue.front());
            prefetch_queue.pop_front();
        }
        std::unique_lock lock(cache_mutex);
        if (has_block_locked(job.url, job.start)) continue;
        uint64_t end = clamp_end_locked(job.url, job.start, std::min(job.size, job.start + job.span));
        if (end <= job.start) continue;
        start_and_fetch(lock, job.url, job.size, job.start, end - job.start);
    }
}

void enqueue_prefetch(const std::string& url, uint64_t size, uint64_t start, uint64_t span) {
    if (start >= size || !span) return;
    std::lock_guard plk(prefetch_mutex);
    if (!prefetch_started) {
        prefetch_started = true;
        for (int i = 0; i < 2; ++i) std::thread(prefetch_worker_loop).detach();
    }
    for (const auto& q : prefetch_queue) {
        if (q.url == url && q.start <= start && start < q.start + q.span) return;
    }
    if (prefetch_queue.size() >= max_prefetch_queue) prefetch_queue.pop_front();
    prefetch_queue.push_back({url, size, start, std::min(span, size - start)});
    prefetch_cv.notify_one();
}

SeqHint* find_seq_locked(const std::string& url) {
    for (auto& h : seq_hints) {
        if (h.url == url) return &h;
    }
    return nullptr;
}

// The reader waited on the read-ahead frontier: it consumes faster than one chunk ahead covers.
void note_stall_locked(const std::string& url) {
    auto* h = find_seq_locked(url);
    if (h && h->seq_active && h->depth < max_depth) h->depth *= 2;
}

void window_prefetch_locked(const std::string& url, uint64_t size, uint64_t from_pos) {
    if (fetch_whole(url, size) || from_pos >= size) return;
    auto* hint = find_seq_locked(url);
    if (!hint || !hint->seq_active) return;
    if (from_pos > hint->next_start) hint->next_start = from_pos;
    uint64_t pos = from_pos;
    for (int k = 0; k < hint->depth && pos < size; ++k) {
        const uint64_t p_end = std::min(size, grid_end_of(pos));
        if (p_end > hint->prefetched_end) {
            if (!has_block_locked(url, pos)) prefetch_hint(url, size, pos, p_end - pos);
            hint->prefetched_end = p_end;
        }
        pos = p_end;
    }
}
}  // namespace

void prefetch_hint(const std::string& url, uint64_t size, uint64_t offset, uint64_t length) {
    if (offset >= size || !length) return;
    ensure_io_started();
    if (!io_up.load(std::memory_order_relaxed)) return;
    const uint64_t span = std::min(length, size - offset);
    if (!span) return;
    const char* u = intern_url(url);
    MAIN_THREAD_ASYNC_EM_ASM({
        const w = globalThis.__fceIoWorker;
        if (w) w.postMessage({ cmd: 'prefetch', url: UTF8ToString($0 >>> 0), size: $1, first: $2, length: $3 });
    }, u, static_cast<double>(size), static_cast<double>(offset), static_cast<int>(span));
}

void take_range_perf(uint64_t& count, uint64_t& bytes, double& total_ms, double& max_ms, double& lock_ms) {
    std::lock_guard lock(fetch_perf_mutex);
    count = fetch_perf.count;
    bytes = fetch_perf.bytes;
    total_ms = fetch_perf.total_ms;
    max_ms = fetch_perf.max_ms;
    fetch_perf = {};
    lock_ms = max_cache_wait_us.exchange(0, std::memory_order_relaxed) / 1000.0;
}

ssize_t read(const std::string& url, uint64_t size, uint64_t offset, void* dest, size_t length) {
    if (offset >= size || !length) return 0;
    length = std::min<uint64_t>(length, size - offset);
    // Guest read set, to tell need from prefetch: `[io] r <url> <offset> <len> <ms the guest waited> <how> <epoch ms>`,
    // how = h ready in RAM, w waited on a C++ prefetch in flight, c fetched from the IO worker's RAM/OPFS (prefetched),
    // f joined a worker fetch in flight, n network, x sync XHR. Printed when the read returns.
    static const bool io_trace = getenv("F1CE_IO_TRACE") != nullptr;
    const double trace_t0 = io_trace ? emscripten_get_now() : 0;
    int how = 0;
    struct TraceOut {
        bool on; const std::string& url; uint64_t offset; size_t length; double t0; const int& how;
        ~TraceOut() {
            if (on) fprintf(stderr, "[io] r %s %llu %zu %.1f %c %.0f\n", url.c_str(), (unsigned long long)offset, length,
                            emscripten_get_now() - t0, "hwcfnx"[how], emscripten_date_now());
        }
    } trace_out{io_trace, url, offset, length, trace_t0, how};
    auto* out = static_cast<uint8_t*>(dest);

    const double lock_start = emscripten_get_now();
    std::unique_lock lock(cache_mutex);
    const auto wait_us = static_cast<uint64_t>((emscripten_get_now() - lock_start) * 1000.0);
    auto max_wait_us = max_cache_wait_us.load(std::memory_order_relaxed);
    while (wait_us > max_wait_us &&
           !max_cache_wait_us.compare_exchange_weak(max_wait_us, wait_us, std::memory_order_relaxed)) {}

    size_t done = 0;
    while (done < length) {
        const uint64_t position = offset + done;
        std::shared_ptr<Block> blk;
        for (auto it = cache.begin(); it != cache.end(); ++it) {
            if ((*it)->url == url && (*it)->start <= position && position < (*it)->end()) {
                blk = *it;
                cache.splice(cache.begin(), cache, it);
                break;
            }
        }

        if (blk) {
            if (!blk->ready) {
                how = std::max(how, 1);
                note_stall_locked(url);
            }
            while (!blk->ready) cache_cv.wait(lock);
            if (blk->failed) return -1;
            if (!fetch_whole(url, size)) {
                auto* hint = find_seq_locked(url);
                if (hint && hint->seq_active && blk->end() >= hint->next_start) {
                    const uint64_t next_pos = blk->end();
                    window_prefetch_locked(url, size, next_pos);
                    if (next_pos < size && !has_block_locked(url, next_pos)) {
                        const uint64_t p_end = clamp_end_locked(url, next_pos, std::min(size, grid_end_of(next_pos)));
                        if (p_end > next_pos) enqueue_prefetch(url, size, next_pos, p_end - next_pos);
                    }
                }
            }
        } else {
            uint64_t start = 0, end = size;
            bool want_prefetch = false, engaged_before = false;

            // Small assets (audio banks, mp3): fetch the entire file in 1 round trip.
            if (!fetch_whole(url, size)) {
                SeqHint* h = find_seq_locked(url);
                if (!h) {
                    if (seq_hints.size() >= 16) seq_hints.pop_front();
                    seq_hints.push_back({url});
                    h = &seq_hints.back();
                }
                const bool is_seq = position == h->next_start && h->run_start < position;
                const uint64_t run = position - h->run_start;
                engaged_before = is_seq && h->seq_active;
                if (!is_seq) {   // cold: just this read, in 128 KiB units
                    start = clamp_start_locked(url, position / cold_unit * cold_unit, position);
                    end = std::min((offset + length + cold_unit - 1) / cold_unit * cold_unit, start + request_limit);
                    *h = {url, 0, start, 0, 1, false};
                } else if (run >= block_size) {   // engaged: the rest of the grid chunk, read-ahead behind it
                    start = position;
                    end = grid_end_of(start);
                    want_prefetch = true;
                    h->seq_active = true;
                } else {   // a short run: fetch 3x what it read so far
                    start = position;
                    end = start + std::max(cold_unit, 3 * run);
                }
                end = clamp_end_locked(url, start, std::min({size, end, grid_end_of(start)}));
                h->next_start = end;
            }

            if (want_prefetch && end < size) {
                window_prefetch_locked(url, size, end);
                if (!has_block_locked(url, end)) {
                    const uint64_t p_end = clamp_end_locked(url, end, std::min(size, grid_end_of(end)));
                    if (p_end > end) enqueue_prefetch(url, size, end, p_end - end);
                }
            }

            blk = start_and_fetch(lock, url, size, start, end - start);
            if (blk->failed) return -1;
            how = std::max(how, blk->source + 1);
            if (engaged_before && blk->source >= 2) note_stall_locked(url);   // read-ahead never reached it
        }

        const size_t count = static_cast<size_t>(std::min<uint64_t>(length - done, blk->end() - position));
        std::memcpy(out + done, blk->bytes.data() + (position - blk->start), count);
        done += count;
    }
    return static_cast<ssize_t>(done);
}
}  // namespace wasm_data
