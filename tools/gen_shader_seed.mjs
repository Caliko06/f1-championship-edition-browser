#!/usr/bin/env node
// Generate build-wasm-web/site/shader_seed.bin by capturing Module.fceShaderDb() from Instant Races (EBOOT.BIN) on all
// 8 chill tracks plus a 2-player Online Grand Prix (ONLINE.BIN, host + joiner on Monaco), then merging them into the
// seed already there (unless --fresh), deduplicating ProgRecord entries by (vh * 31 + fh) and pipeline records by
// content. Also writes the brotli -q 11 sibling <out>.br that deploy/worker.mjs and web/serve.py hand to br clients.
//
// Usage:
//   node tools/gen_shader_seed.mjs [--site build-wasm-web/site] [--out build-wasm-web/site/shader_seed.bin] [--fresh]
import fs from "fs";
import os from "os";
import path from "path";
import net from "net";
import zlib from "zlib";
import { spawn } from "child_process";
import { launch, watch, sleep } from "./_browser.mjs";

const PROG_MAGIC = 0x46314442; // "F1DB"
const PIPE_MAGIC = 0x46315053; // a pipeline record (rsx_common.h PipeRecord): REC_BYTES, no body
const TAG_MAGIC = 0x46314754;  // a scene record (rsx_common.h TagRecord: a program drawn on a track or in the menus): REC_BYTES, no body
const REC_BYTES = 48;          // 8*u32 + 2*u64

function parseArgs(argv) {
  const opts = {
    site: "build-wasm-web/site",
    out: null,
    fresh: false,
  };
  for (let i = 2; i < argv.length; i++) {
    if (argv[i] === "--site" && argv[i + 1]) opts.site = argv[++i];
    else if (argv[i] === "--out" && argv[i + 1]) opts.out = argv[++i];
    else if (argv[i] === "--fresh") opts.fresh = true;
  }
  opts.site = path.resolve(opts.site);
  opts.out = path.resolve(opts.out || path.join(opts.site, "shader_seed.bin"));
  return opts;
}

function getFreePort() {
  return new Promise((resolve, reject) => {
    const s = net.createServer();
    s.listen(0, "127.0.0.1", () => {
      const port = s.address().port;
      s.close(() => resolve(port));
    });
    s.on("error", reject);
  });
}

function mergeProgramDbs(buffers) {
  const seen = new Set();
  const out = [];
  let totalIn = 0;
  for (const buf of buffers) {
    if (!buf || buf.length < REC_BYTES) continue;
    let off = 0;
    while (off + REC_BYTES <= buf.length) {
      const magic = buf.readUInt32LE(off);
      if (magic === PIPE_MAGIC || magic === TAG_MAGIC) {
        const key = (magic === PIPE_MAGIC ? "p" : "t") + buf.subarray(off + 4, off + REC_BYTES).toString("hex");
        totalIn++;
        if (!seen.has(key)) { seen.add(key); out.push(buf.subarray(off, off + REC_BYTES)); }
        off += REC_BYTES;
        continue;
      }
      const vpStart = buf.readUInt32LE(off + 4);
      const vpLen = buf.readUInt32LE(off + 8);
      const fpSize = buf.readUInt32LE(off + 16);
      if (magic !== PROG_MAGIC || vpStart + vpLen > 512 || fpSize > 65536) break;
      const bodyLen = vpLen * 16 + fpSize;
      if (off + REC_BYTES + bodyLen > buf.length) break;
      const vh = buf.readBigUInt64LE(off + 32);
      const fh = buf.readBigUInt64LE(off + 40);
      const key = ((vh * 31n + fh) & 0xffffffffffffffffn).toString(16);
      totalIn++;
      if (!seen.has(key)) {
        seen.add(key);
        out.push(buf.subarray(off, off + REC_BYTES + bodyLen));
      }
      off += REC_BYTES + bodyLen;
    }
  }
  return { merged: Buffer.concat(out), unique: seen.size, totalIn };
}

function captureDesktopRace(base, outDir, seedPath, profDir, track) {
  return new Promise((resolve, reject) => {
    const p = spawn(process.execPath, [
      path.resolve("tools/race_hitch.mjs"),
      `${base}/`,
      outDir,
      "desktop-seed",
      profDir,
    ], {
      env: { ...process.env, SEED_OUT: seedPath, XQ: "F1CE_NO_PRELINK=1", TRACK: track },
      stdio: ["ignore", "pipe", "pipe"],
    });
    let out = "", err = "";
    p.stdout.on("data", (d) => { out += d; });
    p.stderr.on("data", (d) => { err += d; });
    p.on("exit", (code) => {
      if (code !== 0) reject(new Error(`race_hitch exited ${code}: ${err.slice(-500)}`));
      else resolve({ out: out.trim(), buf: fs.existsSync(seedPath) ? fs.readFileSync(seedPath) : Buffer.alloc(0) });
    });
  });
}

// ONLINE.BIN programs: one 2-player Grand Prix on Monaco (F1CE_GP_CAL=7), host ALO + joiner MSC in isolated browsers,
// the handshake of tools/e2e_prod_gate.mjs gateGrandPrixMatch (MasterLobby/PeerLobby, both Ready, F_START, racing).
// Both databases are kept: the joiner's client path (CLSTATE_*) draws through programs the host never builds.
async function openSeedClient(name, tmp) {
  const profileDir = fs.mkdtempSync(path.join(tmp, `prof-gp-${name}-`));
  const browser = await launch(["--disk-cache-size=1048576"], { userDataDir: profileDir });
  const page = await browser.newPage();
  const st = { name, svml: [], grid: "", members: [], cars: {}, startFired: false, crash: null };
  watch(page, (_, t) => {
    let m;
    if ((m = /^\[qa\] svml (.*)/.exec(t))) st.svml.push(m[1]);
    else if ((m = /^\[qa\] online grid (.*)/.exec(t))) st.grid += " | " + m[1];
    else if ((m = /^\s+->->\s+(.*)/.exec(t))) st.grid += " ->-> " + m[1].trim();
    else if ((m = /^\[net\] room members: (.*)/.exec(t))) st.members = m[1].split(", ").filter(Boolean);
    else if (/^\[net\] (race start|start requested|auto-start: triggering START RACE)/.test(t)) st.startFired = true;
    else if ((m = /^\[qa\] online car (\w+) v=([\d.]+)/.exec(t))) st.cars[m[1]] = Math.max(st.cars[m[1]] || 0, +m[2]);
    else if (/FATAL:|Aborted\(|RuntimeError|memory access out of bounds|Lua patch failed/.test(t) && !st.crash) st.crash = t.slice(0, 260);
  }, (err) => { if (!st.crash) st.crash = err.message.slice(0, 260); });
  const waitUntil = async (fn, secs, label) => {
    for (const end = Date.now() + secs * 1000; Date.now() < end; await sleep(250)) {
      if (st.crash) throw new Error(`[seed gp ${name}] crashed waiting for ${label}: ${st.crash}`);
      if (await fn()) return;
    }
    throw new Error(`[seed gp ${name}] timed out (${secs}s) waiting for ${label}`);
  };
  const lobbyOn = () => page.evaluate(() => document.getElementById("lobby-bar")?.classList.contains("on") && !document.getElementById("lb-btn")?.disabled);
  const shaderDb = async () => {
    const db = await page.evaluate(() => { const d = globalThis.Module?.fceShaderDb?.(); return d ? Array.from(d) : null; });
    return db ? Buffer.from(db) : Buffer.alloc(0);
  };
  return { browser, page, st, waitUntil, lobbyOn, shaderDb };
}

async function captureOnlineGp(base, tmp) {
  const common = "fceImage=online&F1CE_NO_PRELINK=1&F1CE_SKIP_INTRO=1&F1CE_LANGUAGE=english&F1CE_QUICK_ONLINE=1&F1CE_QA_ONLINE=1&F1CE_NET_ROOM=gp-monaco&F1CE_GP_CAL=7";
  const host = await openSeedClient("host", tmp);
  let join = null;
  try {
    join = await openSeedClient("join", tmp);
    await host.page.goto(`${base}/?${common}&F1CE_NET_ROLE=host&F1CE_NET_NAME=ALO`, { waitUntil: "load", timeout: 60000 });
    await sleep(3000);
    await join.page.goto(`${base}/?${common}&F1CE_NET_ROLE=join&F1CE_NET_NAME=MSC`, { waitUntil: "load", timeout: 60000 });
    await host.waitUntil(() => host.st.svml.some((s) => /masterlobby/i.test(s)), 120, "MasterLobby");
    await join.waitUntil(() => join.st.svml.some((s) => /peerlobby/i.test(s)), 120, "PeerLobby");
    await host.waitUntil(() => host.st.members.length >= 2, 30, "room 2 members");
    await host.waitUntil(host.lobbyOn, 15, "host lobby bar");
    await join.waitUntil(join.lobbyOn, 15, "join lobby bar");
    await join.page.click("#lb-btn");
    await sleep(500);
    await host.page.click("#lb-btn");
    await host.waitUntil(() => host.st.startFired, 20, "F_START");
    await Promise.all([
      host.waitUntil(() => /RunningRace/.test(host.st.grid), 180, "RunningRace"),
      join.waitUntil(() => /CLSTATE_RACING/.test(join.st.grid), 180, "CLSTATE_RACING"),
    ]);
    await host.page.keyboard.down("z");
    await join.page.keyboard.down("z");
    await Promise.all([
      host.waitUntil(() => Object.values(host.st.cars).some((v) => v > 5), 45, "host car moving"),
      join.waitUntil(() => Object.values(join.st.cars).some((v) => v > 5), 45, "join car moving"),
    ]);
    await sleep(8000);   // racing past the grid (race_hitch waits 6 s after the drive mark) so cockpit and track-side programs get built
    const [hostDb, joinDb] = await Promise.all([host.shaderDb(), join.shaderDb()]);
    return { host: hostDb, join: joinDb };
  } finally {
    await host.browser.close().catch((e) => console.error(`[seed gp host] close: ${e.message}`));
    if (join) await join.browser.close().catch((e) => console.error(`[seed gp join] close: ${e.message}`));
  }
}

const opts = parseArgs(process.argv);
const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "fce-seed-"));
const port = await getFreePort();
const base = `http://127.0.0.1:${port}`;
const srv = spawn(process.execPath, [path.resolve("deploy/dev_server.mjs"), "--site", opts.site, "--port", String(port), "--quiet"], {
  stdio: ["ignore", "ignore", "pipe"],
});

try {
  // Wait for server ready
  let ready = false;
  for (let i = 0; i < 60; i++) {
    try {
      const r = await fetch(`${base}/rooms`);
      if (r.ok) { ready = true; break; }
    } catch (e) {
      if (i === 59) console.error("[gen_shader_seed] server wait:", e.message);
    }
    await sleep(250);
  }
  if (!ready) throw new Error("dev_server.mjs did not come up");

  // the seed already there goes in first (--fresh: start from nothing, e.g. after a shader or render-state change)
  const dbs = !opts.fresh && fs.existsSync(opts.out) ? [fs.readFileSync(opts.out)] : [];
  // pipelines differ by track (Melbourne and Canada share 135 of ~177): every chill track, ordered by overlap so the
  // log shows each new track's marginal programs; one browser at a time
  for (const track of ["melbourne", "silverstone", "monaco", "bahrain", "canada", "monza", "suzuka", "brazil"]) {
    console.log(`[seed] capturing EBOOT.BIN Instant Race (${track})...`);
    const desk = await captureDesktopRace(base, path.join(tmp, "out-" + track), path.join(tmp, track + "_seed.bin"), path.join(tmp, "prof-d-" + track), track);
    console.log(`[seed] desktop ${track} db: ${desk.buf.length} B (${desk.out})`);
    if (desk.buf.length < REC_BYTES) throw new Error(`${track}: empty shader db`);
    dbs.push(desk.buf);
  }
  console.log("[seed] capturing ONLINE.BIN 2-player Grand Prix (Monaco, host ALO + joiner MSC)...");
  const gp = await captureOnlineGp(base, tmp);
  console.log(`[seed] online gp db: host ${gp.host.length} B, join ${gp.join.length} B`);
  if (gp.host.length < REC_BYTES || gp.join.length < REC_BYTES) throw new Error("online gp: empty shader db");
  dbs.push(gp.host, gp.join);

  const { merged, unique, totalIn } = mergeProgramDbs(dbs);
  if (unique < 50) throw new Error(`merged seed too small: ${unique} programs`);
  const br = zlib.brotliCompressSync(merged, { params: {
    [zlib.constants.BROTLI_PARAM_QUALITY]: 11, [zlib.constants.BROTLI_PARAM_LGWIN]: 24,
    [zlib.constants.BROTLI_PARAM_SIZE_HINT]: merged.length } });
  const rawKiB = (merged.length / 1024).toFixed(1), brKiB = (br.length / 1024).toFixed(1);
  console.log(`[seed] merged: ${unique} unique programs (${totalIn} raw), ${rawKiB} KiB raw, ${brKiB} KiB brotli-11`);
  if (br.length > 150 * 1024) {   // the seed is on the boot path of every first visit: keep it a one-RTT-class download
    fs.writeFileSync(opts.out + ".rejected", merged);
    throw new Error(`brotli seed ${brKiB} KiB > 150 KiB budget; not written (raw kept at ${opts.out}.rejected)`);
  }
  for (const [file, body] of [[opts.out, merged], [opts.out + ".br", br]]) {   // .br last: its mtime >= the seed's
    fs.writeFileSync(file + ".tmp", body);
    fs.renameSync(file + ".tmp", file);
  }
  const trackedBr = path.resolve("src/wasm/shader_seed.bin.br");
  if (opts.out === path.resolve(opts.site, "shader_seed.bin")) {
    fs.writeFileSync(trackedBr + ".tmp", br);
    fs.renameSync(trackedBr + ".tmp", trackedBr);
    console.log(`[seed] updated tracked ${trackedBr} (${brKiB} KiB)`);
  }
  console.log(`[seed] wrote ${opts.out} (${rawKiB} KiB) + ${opts.out}.br (${brKiB} KiB)`);
} finally {
  srv.kill("SIGTERM");
  fs.rmSync(tmp, { recursive: true, force: true });
}
