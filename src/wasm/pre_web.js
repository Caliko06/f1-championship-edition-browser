// browser runs: F1CE_* settings from sessionStorage boot state (same-URL navigation) and page URL to the game's getenv
// (the game prints the effective set once at boot, secrets masked: '[flags] set:' in loader.cpp)
Module['preRun'] = (Module['preRun'] || []).concat([() => {
  if (Module['fceBootEnv'] && typeof Module['fceBootEnv'] === 'object') {
    for (const [k, v] of Object.entries(Module['fceBootEnv'])) {
      if (k.startsWith('F1CE_') && v != null && v !== '') ENV[k] = String(v);
    }
  }
  if (typeof location === 'object')
    for (const [k, v] of new URLSearchParams(location.search)) if (k.startsWith('F1CE_')) ENV[k] = v;
  // 1080p with native PS3 4x MSAA and motion blur by default (matches index.html cfg.scale)
  if (typeof location === 'object' && !('F1CE_SCALE' in ENV)) ENV['F1CE_SCALE'] = '1920x1080';
  if (typeof location === 'object' && !('F1CE_STEER_RESPONSE' in ENV)) ENV['F1CE_STEER_RESPONSE'] = '1';
  if (typeof location === 'object' && !('F1CE_KERBS' in ENV)) ENV['F1CE_KERBS'] = '2';
  if (typeof location === 'object' && !('F1CE_ANISO' in ENV)) ENV['F1CE_ANISO'] = '16';
}]);
// the player's profile and saves (ps3_data/dev_hdd0, runtime/hle_savedata.cpp) persist in IndexedDB across visits:
// loaded before main, written back every 5 s when a file under it changed (syncfs only stores files that changed, but
// still opens an IndexedDB transaction and lists the whole store each time)
// the game's info log (core.cpp, f1ce_recomp.log in the in-memory FS): its tail goes into the telemetry download
Module['fceLogTail'] = (max) => {
  for (const p of ['/f1ce_recomp.log', FS.cwd() + '/f1ce_recomp.log']) {
    try { const d = FS.readFile(p); return new TextDecoder().decode(d.subarray(Math.max(0, d.length - max))); }
    catch (e) { if (e && e.errno !== 44) console.warn('[log] read failed:', e); }
  }
  return '';
};
const fceLogKb = () => {
  try { return (FS.stat('/f1ce_recomp.log').size / 1024).toFixed(0); }
  catch (e) { if (e && e.errno !== 44) console.warn('[log] stat failed:', e); return '?'; }
};
// Serialize periodic saves with the final save requested by process replacement.
// Never flush before initial IndexedDB restore finishes (would overwrite saved files with empty MEMFS),
// and never let a rejected syncfs poison subsequent flushes.
let fceSavesReadyResolve;
const fceSavesReady = new Promise(resolve => { fceSavesReadyResolve = resolve; });
let fceSavePending = Promise.resolve();
Module['fceFlushSaves'] = () => {
  const run = () => fceSavesReady.then(() => new Promise(resolve => {
    try {
      FS.syncfs(false, err => {
        if (err) console.log('saves: store failed ' + err);
        resolve(!err);
      });
    } catch (e) {
      console.log('saves: store threw ' + (e && e.message || e));
      resolve(false);
    }
  }));
  fceSavePending = fceSavePending.then(run, run);
  return fceSavePending;
};
// path:size:mtime of every file under the IDBFS mount: equal to the last stored one = nothing for syncfs to write
const fceSavesSig = () => {
  let sig = '';
  const walk = (d) => {
    for (const e of FS.readdir(d)) {
      if (e === '.' || e === '..') continue;
      const p = d + '/' + e, st = FS.stat(p);
      if (FS.isDir(st.mode)) walk(p);
      else sig += p + ':' + st.size + ':' + (+st.mtime) + '|';
    }
  };
  walk('/ps3_data/dev_hdd0');
  return sig;
};
Module['preRun'].push(() => {
  FS.mkdirTree('/ps3_data/dev_hdd0');
  FS.mount(IDBFS, {}, '/ps3_data/dev_hdd0');
  addRunDependency('fce-saves');
  const unb64 = (s) => Uint8Array.from(atob(s), (c) => c.charCodeAt(0));
  const writeStr = (buf, off, maxLen, str) => {
    buf.fill(0, off, off + maxLen);
    const enc = new TextEncoder().encode(String(str || ''));
    buf.set(enc.subarray(0, maxLen - 1), off);
  };
  const seedProfiles = async () => {
    if (ENV['F1CE_NO_SEED'] === '1') return 0;
    const saveRoot = '/ps3_data/dev_hdd0/home/00000001/savedata';
    FS.mkdirTree(saveRoot);
    const existing = FS.readdir(saveRoot).filter((n) => n.startsWith('BCES00005'));
    if (existing.length > 0) return 0;
    const res = await fetch('seed_profiles.json');
    if (!res.ok) { console.warn('saves: seed_profiles.json HTTP ' + res.status); return 0; }
    const seed = await res.json();
    const baseUsr = new Uint8Array(seed.usr_size);
    for (const [off, b64] of seed.usr_chunks) baseUsr.set(unb64(b64), off);
    const basePar = unb64(seed.params_b64);
    let wrote = 0;
    for (let i = 0; i < seed.profiles.length; i++) {
      const p = seed.profiles[i];
      const dir = saveRoot + '/' + p.dir;
      FS.mkdirTree(dir);
      const usr = baseUsr.slice();
      const dv = new DataView(usr.buffer);
      dv.setUint32(0x1C, p.id >>> 0, false);
      writeStr(usr, 0x368, 32, p.first);
      writeStr(usr, 0x388, 32, p.last);
      writeStr(usr, 0x3A8, 9, p.code);
      writeStr(usr, 0x3B1, 32, p.first);
      writeStr(usr, 0x3D1, 32, p.last);
      writeStr(usr, 0x3F1, 15, p.code);
      writeStr(usr, 0x400, 32, p.nation);
      const par = basePar.slice();
      writeStr(par, 0x80, 128, `PROFILE 00${i}`);
      writeStr(par, 0x100, 1024, `${p.first} ${p.last}\nPLAY TIME: (00:00)\nID: ${p.id}`);
      FS.writeFile(dir + '/USR-DATA', usr);
      FS.writeFile(dir + '/_params.bin', par);
      wrote++;
    }
    return wrote;
  };
  // the program database (rsx_common.cpp db_record, replayed by rsx_gl.cpp prelink_step): a visit without one starts
  // from the site's shader_seed.bin when there is one, so a first visit links its race programs before the race too
  Module['fceShaderDb'] = () => {   // the database as it is now (tools/race_hitch.mjs SEED_OUT: a site's shader_seed.bin)
    try { return FS.readFile('/ps3_data/dev_hdd0/fce/shader_cache/programs.bin'); }
    catch (e) { if (e && e.errno !== 44) console.warn('[shaders] db read failed:', e); return null; }
  };
  // ProgRecord stream helpers shared by the seed merge and the pending-seed apply.
  const SHADER_DIR = '/ps3_data/dev_hdd0/fce/shader_cache', SHADER_DB = SHADER_DIR + '/programs.bin', SHADER_PENDING = SHADER_DIR + '/seed_pending.bin';
  const MAGIC = 0x46314442, PIPE = 0x46315053, TAG = 0x46314754, REC = 48;   // a program record + its microcode; a pipeline or scene record alone
  const scanKeys = (buf, onRec) => {
    const dv = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
    let off = 0;
    while (off + REC <= buf.byteLength) {
      const magic = dv.getUint32(off, true);
      if (magic === PIPE || magic === TAG) {
        onRec((magic === PIPE ? 'p' : 't') + Array.from(buf.subarray(off + 4, off + REC)).join(','), off, off + REC);
        off += REC;
        continue;
      }
      const vpStart = dv.getUint32(off + 4, true), vpLen = dv.getUint32(off + 8, true);
      const fpSize = dv.getUint32(off + 16, true);
      if (magic !== MAGIC || vpStart + vpLen > 512 || fpSize > 65536) break;
      const next = off + REC + vpLen * 16 + fpSize;
      if (next > buf.byteLength) break;
      const key = dv.getUint32(off + 32, true) + ':' + dv.getUint32(off + 36, true) + ':' +
                  dv.getUint32(off + 40, true) + ':' + dv.getUint32(off + 44, true);
      onRec(key, off, next);
      off = next;
    }
    return off;
  };
  // Records of `add` whose key is not in `base` (nor earlier in `add`): { validEnd of base, parts, bytes }.
  const missingRecs = (base, add) => {
    const seen = new Set();
    const validEnd = base ? scanKeys(base, (key) => seen.add(key)) : 0;
    const parts = [];
    let bytes = 0;
    scanKeys(add, (key, a, b) => {
      if (seen.has(key)) return;
      seen.add(key);
      parts.push(add.subarray(a, b));
      bytes += b - a;
    });
    return { validEnd, parts, bytes };
  };
  const concat = (head, parts, bytes) => {
    const out = new Uint8Array(head.byteLength + bytes);
    out.set(head, 0);
    let pos = head.byteLength;
    for (const part of parts) { out.set(part, pos); pos += part.byteLength; }
    return out;
  };
  // Runs before removeRunDependency('fce-saves'), so no db_record append can interleave: folds the seed extras a
  // previous visit's background merge parked in seed_pending.bin into programs.bin.
  const applyPendingSeed = () => {
    if (!FS.analyzePath(SHADER_PENDING).exists) return 0;
    const pending = FS.readFile(SHADER_PENDING);
    const existing = FS.analyzePath(SHADER_DB).exists ? FS.readFile(SHADER_DB) : new Uint8Array(0);
    const m = missingRecs(existing, pending);
    if (m.parts.length > 0) FS.writeFile(SHADER_DB, concat(existing.subarray(0, m.validEnd), m.parts, m.bytes));
    FS.unlink(SHADER_PENDING);
    console.log('shaders: applied ' + m.parts.length + ' pending seed programs');
    return 1;
  };
  // background = programs.bin exists and the game may already be running: rsx_common.cpp db_record appends to it at
  // any time, so the merge never rewrites it here; the extras go to seed_pending.bin for the next visit's preRun.
  const seedShaders = async (background) => {
    const dir = SHADER_DIR, db = SHADER_DB, tagFile = dir + '/seed.tag';
    if (ENV['F1CE_NO_PRELINK'] === '1') return 0;
    const hasDb = FS.analyzePath(db).exists;
    let oldTag = '';
    if (hasDb && FS.analyzePath(tagFile).exists) {
      try { oldTag = FS.readFile(tagFile, { encoding: 'utf8' }).trim(); }
      catch (e) { console.debug('shaders: tag read skipped:', e && e.message || e); }
    }
    const headers = oldTag && (oldTag.startsWith('"') || oldTag.startsWith('W/"')) ? { 'If-None-Match': oldTag } : {};
    const res = await fetch('shader_seed.bin', { headers });
    if (res.status === 304 || !res.ok) return 0;
    const seed = new Uint8Array(await res.arrayBuffer());
    if (seed.length < 48) return 0;
    const newTag = (res.headers.get('etag') || ('len:' + seed.length)).trim();
    FS.mkdirTree(dir);
    if (!hasDb) {
      FS.writeFile(db, seed);
      FS.writeFile(tagFile, newTag);
      console.log('shaders: program database seeded (' + (seed.length >> 10) + ' KiB)');
      return 1;
    }
    if (oldTag && oldTag === newTag) return 0;
    // Merge missing ProgRecord entries from shader_seed.bin into an existing IndexedDB programs.bin
    const existing = FS.readFile(db);
    const m = missingRecs(existing, seed);
    if (m.parts.length > 0 && background) {
      const prev = FS.analyzePath(SHADER_PENDING).exists ? FS.readFile(SHADER_PENDING) : new Uint8Array(0);
      const p = missingRecs(prev, concat(new Uint8Array(0), m.parts, m.bytes));
      FS.writeFile(SHADER_PENDING, concat(prev.subarray(0, p.validEnd), p.parts, p.bytes));
      console.log('shaders: ' + m.parts.length + ' programs from shader_seed.bin parked in seed_pending.bin for the next boot');
    } else if (m.parts.length > 0) {
      const merged = concat(existing.subarray(0, m.validEnd), m.parts, m.bytes);
      FS.writeFile(db, merged);
      console.log('shaders: merged ' + m.parts.length + ' programs from shader_seed.bin (' + (merged.length >> 10) + ' KiB total)');
    }
    FS.writeFile(tagFile, newTag);
    return m.parts.length;
  };
  FS.syncfs(true, (err) => {
    if (err) console.log('saves: load failed ' + err);
    const count = (d) => FS.readdir(d).filter((n) => n !== '.' && n !== '..')
      .reduce((n, e) => n + (FS.isDir(FS.stat(d + '/' + e).mode) ? count(d + '/' + e) : 1), 0);
    const restored = count('/ps3_data/dev_hdd0');
    console.log('saves: ' + restored + ' files restored from IndexedDB');
    fceSavesReadyResolve();
    let pendingApplied = 0;
    try { pendingApplied = applyPendingSeed(); }
    catch (e) { console.warn('shaders: pending seed apply failed', e); }
    const shaderSeed = (background) => seedShaders(background).catch((e) => { console.log('shaders: seed skipped ' + (e && e.message || e)); return 0; });
    // A programs.bin restored from IndexedDB (every warm visit, every EBOOT <-> ONLINE switch) already replays the
    // pipelines this browser built: the shader_seed.bin revalidation (1 RTT, a 304 almost always) no longer gates
    // boot and runs in the background; its extras land in seed_pending.bin (never a rewrite of programs.bin while
    // db_record may append) and fold in at the next preRun. A first visit has no database and still waits for the seed.
    let dbWarm = false;
    try { dbWarm = FS.stat('/ps3_data/dev_hdd0/fce/shader_cache/programs.bin').size > 0; }
    catch (e) { if (e && e.errno !== 44) console.warn('shaders: db stat failed', e); }
    if (dbWarm) shaderSeed(true).then((added) => { if (added > 0) Module['fceFlushSaves'](); })
      .catch((e) => console.warn('[seed] bg:', e));
    let initialFlush = Promise.resolve(true);
    Promise.all([seedProfiles(), dbWarm ? 0 : shaderSeed(false)]).then(([seeded, shadersAdded]) => {
      if (seeded > 0) console.log('saves: seeded ' + seeded + ' ready BCES00005 profiles');
      if (seeded > 0 || shadersAdded > 0 || pendingApplied > 0) initialFlush = Module['fceFlushSaves']();
    }).catch((e) => {
      console.log('saves: seed skipped ' + (e && e.message || e));
    }).finally(() => {
      removeRunDependency('fce-saves');
      // Non-stacking periodic sync: schedules next tick only after current IndexedDB sync completes; skipped while no
      // file changed since the last successful store (a failed store keeps the old signature, so the next tick retries).
      // While the player drives (hle_mfd.cpp player_driving: live car control, false once paused or in a menu) a store
      // waits: syncfs serializes every changed file on this thread mid-race (programs.bin grows with each pipeline a race
      // builds). It is checked again each second, so the store lands within ~1 s of a pause, a menu or the race's end;
      // pagehide and a hidden tab still store at once.
      let storedSig = null, deferredAt = 0;
      const readSig = () => {
        try { return fceSavesSig(); }
        catch (e) { console.warn('saves: scan failed, storing anyway', e); return null; }
      };
      // Capture baseline signature once the initial restore (+ optional seed flush) settles so warm boots skip a
      // redundant full IDB write 5 s after launch when nothing changed.
      initialFlush.then((ok) => { if (ok && storedSig === null) storedSig = readSig(); })
        .catch((e) => console.debug('saves: initial baseline skipped:', e && e.message || e));
      const driving = () => {
        try { return Module['_f1ce_player_driving']?.() === 1; }
        catch (e) { console.warn('saves: driving probe failed', e); return false; }
      };
      const flushIfDirty = (logPerf) => {
        const sig = readSig();
        if (sig !== null && sig === storedSig) return Promise.resolve(false);
        const t = performance.now();
        return Module['fceFlushSaves']().then((ok) => {
          if (ok && sig !== null) storedSig = sig;
          if (logPerf) console.log('[perf] syncfs ' + (performance.now() - t).toFixed(0) + ' ms t=' + (globalThis.fceT ? fceT() : '?') + ' logkb=' + fceLogKb());
          return ok;
        });
      };
      // Triggered immediately by hle_savedata.cpp on save/delete completion so closing the tab inside the 5 s window
      // never loses a fresh save (p50 store time 1 ms, p90 15 ms). Still defers if driving.
      Module['fceSaveNow'] = () => {
        if (!driving()) flushIfDirty(true);
        else if (!deferredAt) deferredAt = performance.now();
      };
      const scheduleSync = (ms = 5000) => setTimeout(() => {
        if (driving()) {
          if (!deferredAt) deferredAt = performance.now();
          scheduleSync(1000);
          return;
        }
        if (deferredAt) {
          console.log('[perf] syncfs waited ' + ((performance.now() - deferredAt) / 1000).toFixed(1) + ' s for the car to stop');
          deferredAt = 0;
        }
        flushIfDirty(true).finally(() => scheduleSync());
      }, ms);
      scheduleSync();
      // A save is only in the in-memory FS until syncfs runs, so a tab closed (or reloaded) inside the 5 s window lost it:
      // flush when the page goes away. Best effort: the browser runs the IndexedDB transaction after pagehide.
      addEventListener('pagehide', () => Module['fceFlushSaves']());
      addEventListener('visibilitychange', () => {
        if (document.visibilityState === 'hidden') flushIfDirty(false);
      });
    });
  });
});
