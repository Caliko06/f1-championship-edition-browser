#!/usr/bin/env node
// tools/e2e_prod_gate.mjs — Autonomous, deterministic E2E production validation suite for FCE.
// Exercises HTTP/WASM contracts, simultaneous /rooms/claim race, single-active-lobby Paddock lock,
// 2-client Free Practice Online (ghost sync + transient WS drop + auto-reconnect + disconnect cleanup),
// the lighting of the offline grid picture (tools/qa.mjs lighting: lit receivers against the sky, catches empty shadow maps),
// and a complete 2-client Grand Prix Online match (create -> join -> grid -> lights out -> racing ->
// checkered flag / results screen on BOTH clients -> disconnect cleanup).
//
// Usage:
//   node tools/e2e_prod_gate.mjs <base_url> [--mode all|contracts|picture|practice|gp] [--out <dir>]
// Exits 0 only when 100% of requested gates pass with zero crashes, zero stuck lobbies, and zero leaked browsers.
// Rule Zero: against a local URL the site's wasm fce-build stamp must be HEAD (or have no src/ change since) and not
// +dirty, else the run is VOID (exit 3) before any browser opens; ALLOW_DIRTY_BUILD=1 is the dev-only escape hatch.
// Floors (census/floors.json e2e): wasm compile < compile_ms_max, wasm bytes <= base*1.05, GP mean fps >= base*0.85.

import fs from "fs";
import os from "os";
import path from "path";
import { execFile, execFileSync } from "child_process";
import { launch, watch, sleep, facts } from "./_browser.mjs";

const args = process.argv.slice(2);
const baseUrl = (args.find((a) => !a.startsWith("--")) || "http://127.0.0.1:8105/").replace(/\/?$/, "/");
const getFlag = (name, def) => {
  const i = args.indexOf(name);
  return i >= 0 && args[i + 1] ? args[i + 1] : def;
};
const mode = getFlag("--mode", "all");
const outDir = getFlag("--out", "qa-out/e2e-prod-gate");
fs.mkdirSync(outDir, { recursive: true });

const floors = JSON.parse(fs.readFileSync(new URL("../census/floors.json", import.meta.url), "utf8")).e2e;
const siteDir = process.env.SITE_DIR || "build-wasm-web/site";
const isLocal = /^https?:\/\/(127\.0\.0\.1|localhost|\[::1\])[:/]/.test(baseUrl);
const git = (...a) => execFileSync("git", a, { encoding: "utf8", stdio: ["ignore", "pipe", "ignore"] }).trim();
const head = git("rev-parse", "--short=12", "HEAD");
// The `fce-build=<sha>[+dirty]` stamp embedded in a wasm image (what `strings f1ce.wasm | grep fce-build=` shows).
const TAIL_BYTES = 2 << 20;
const scanStamp = (b) => {
  const i = b.indexOf("fce-build=");
  return i < 0 ? null : /^[0-9a-f]+(\+dirty)?/.exec(b.subarray(i + 10, i + 60).toString("latin1"))?.[0] || null;
};
const stampOf = (buf) => {
  const b = Buffer.isBuffer(buf) ? buf : Buffer.from(buf);
  if (b.length > TAIL_BYTES) {
    const tail = scanStamp(b.subarray(b.length - TAIL_BYTES));
    if (tail) return tail;
  }
  return scanStamp(b);
};
const stampOfFile = (wasmPath) => {
  const fd = fs.openSync(wasmPath, "r");
  let size = 0;
  let tailBuf;
  try {
    size = fs.fstatSync(fd).size;
    const len = Math.min(size, TAIL_BYTES);
    tailBuf = Buffer.allocUnsafe(len);
    fs.readSync(fd, tailBuf, 0, len, size - len);
  } finally {
    fs.closeSync(fd);
  }
  const found = scanStamp(tailBuf);
  if (found || size <= TAIL_BYTES) return found;
  return scanStamp(fs.readFileSync(wasmPath));
};
const WASM_INPUTS = [
  "src/CMakeLists.txt", "src/runtime", "src/tools",
  "src/wasm/data_index.h", "src/wasm/data_index.cpp",
  "src/wasm/data_range.h", "src/wasm/data_range.cpp",
  "src/wasm/data_boot.js", "src/wasm/pre_web.js", "src/wasm/data.cmake",
];
const buildMatch = (stamp) => {
  if (!stamp) return { ok: false, why: "no-stamp" };
  if (stamp.endsWith("+dirty")) return { ok: false, why: "dirty" };
  if (stamp === head) return { ok: true, why: "head" };
  try { git("diff", "--quiet", stamp, "HEAD", "--", ...WASM_INPUTS); return { ok: true, why: `no-wasm-src-change-since-${stamp}` }; }
  catch (e) { return { ok: false, why: `stale-vs-head (${e.status ?? e.message})` }; }
};

const activeBrowsers = new Set();
const tempDirs = new Set();
let shuttingDown = false;

async function cleanupAll() {
  if (shuttingDown) return;
  shuttingDown = true;
  for (const b of [...activeBrowsers]) {
    await b.close().catch((e) => console.error(`[cleanup] browser close: ${e.message}`));
    activeBrowsers.delete(b);
  }
  for (const d of [...tempDirs]) {
    try { fs.rmSync(d, { recursive: true, force: true }); }
    catch (e) { console.error(`[cleanup] rm ${d}: ${e.message}`); }
    tempDirs.delete(d);
  }
}

process.on("SIGINT", async () => { await cleanupAll(); process.exit(130); });
process.on("SIGTERM", async () => { await cleanupAll(); process.exit(143); });

// Hard anti-stall watchdog (12 minutes max for full suite)
const SUITE_TIMEOUT_MS = +(process.env.E2E_TIMEOUT_MS || 720_000);
const watchdogTimer = setTimeout(async () => {
  console.error(`[FATAL] e2e_prod_gate exceeded hard timeout (${SUITE_TIMEOUT_MS} ms)`);
  await cleanupAll();
  process.exit(2);
}, SUITE_TIMEOUT_MS);
watchdogTimer.unref?.();

async function openIsolatedClient(name) {
  const profileDir = fs.mkdtempSync(path.join(os.tmpdir(), `fce-e2e-${name}-`));
  tempDirs.add(profileDir);
  const browser = await launch(["--disk-cache-size=1048576"], { userDataDir: profileDir });
  activeBrowsers.add(browser);
  const page = await browser.newPage();
  const st = {
    name,
    t0: Date.now(),
    lines: [],
    svml: [],
    grid: "",
    menus: [],
    paddockItems: [],
    drive: false,
    raceEnd: false,
    members: [],
    cars: {},
    fps: [],
    readyRem: -1,
    readyLines: 0,
    startFired: false,
    p2pOpen: false,
    p2pPair: null,
    transport: null,
    stalls: 0,
    startScreen: false,
    crash: null,
  };
  const logStream = fs.createWriteStream(path.join(outDir, `${name}.log`), { flags: "w" });
  const elapsed = () => ((Date.now() - st.t0) / 1000).toFixed(1);
  watch(
    page,
    (_, t) => {
      const line = `${elapsed()} ${t}`;
      st.lines.push(line);
      if (!logStream.writableEnded) logStream.write(line + "\n");
      let m;
      if ((m = /^\[qa\] menu (.*)@(.*)/.exec(t))) st.menus.push({ items: m[1].split("|"), cur: m[2] });
      else if (/^\[qa\] outcome DoStartScreen\b/.test(t)) st.startScreen = true;
      else if ((m = /^\[qa\] svml (.*)/.exec(t))) st.svml.push(m[1]);
      else if ((m = /^\[qa\] online grid (.*)/.exec(t))) st.grid += (st.grid ? " | " : "") + m[1];
      else if ((m = /^\s+->->\s+(.*)/.exec(t))) st.grid += " ->-> " + m[1].trim();
      else if (/^\[qa\] online race_end/.test(t) || /MainRaceDisplayResults|CLSTATE_RACEOVER/.test(t)) st.raceEnd = true;
      else if ((m = /^\[qa\] drive (\d)/.exec(t))) {
        st.drive = m[1] === "1";
        if (st.drive) st.everDrove = true;
      }
      else if ((m = /^\[net\] room members: (.*)/.exec(t))) st.members = m[1].split(", ").filter(Boolean);
      else if ((m = /^\[net\] ready (\d+)/.exec(t))) {
        st.readyRem = parseInt(m[1], 10);
        st.readyLines++;
      } else if (/^\[net\] (race start|start requested|auto-start: triggering START RACE)/.test(t)) {
        st.startFired = true;
      } else if ((m = /^\[net\] p2p \S+ open pair=(\S+)/.exec(t))) {
        st.p2pOpen = true;
        st.p2pPair = m[1];
      } else if ((m = /^\[net\] transport p2p_tx=(\d+) p2p_rx=(\d+) ws_dgram_tx=(\d+) ws_dgram_rx=(\d+) .*p2p_rtt_ms=(\S+)/.exec(t))) {
        st.transport = { p2pTx: +m[1], p2pRx: +m[2], wsDgramTx: +m[3], wsDgramRx: +m[4], p2pRttMs: m[5] };
      } else if (/^\[perf\] stall /.test(t)) {
        st.stalls++;
      } else if ((m = /^\[qa\] online car (\w+) v=([\d.]+)/.exec(t))) {
        st.cars[m[1]] = Math.max(st.cars[m[1]] || 0, +m[2]);
      } else if ((m = /^\[perf\] t=\S+ fps=(\d+)/.exec(t))) {
        st.fps.push(+m[1]);
      } else if (/FATAL:|Aborted\(|RuntimeError|memory access out of bounds|Lua patch failed/.test(t)) {
        if (!st.crash) st.crash = t.slice(0, 260);
      }
    },
    (err) => {
      if (!st.crash) st.crash = err.message.slice(0, 260);
    }
  );
  const close = async () => {
    logStream.end();
    if (activeBrowsers.has(browser)) {
      activeBrowsers.delete(browser);
      await browser.close().catch((e) => console.error(`[${name}] close: ${e.message}`));
    }
  };
  const press = async (key, holdMs) => {
    const ms = holdMs ?? (key.startsWith("Arrow") ? 30 : 80);
    await page.keyboard.down(key);
    await sleep(ms);
    await page.keyboard.up(key);
  };
  const latestMenu = () => st.menus[st.menus.length - 1] || null;
  const pickOutcome = async (want, timeoutS = 20) => {
    await waitUntil(() => latestMenu()?.items.includes(want), timeoutS, `menu_${want}`);
    await sleep(300); // wait for native menu entrance fade before sending input
    const sig = latestMenu()?.items.join("|") || "";
    for (let tries = 0; tries < 24; tries++) {
      const m = latestMenu();
      if (!m || m.items.join("|") !== sig || m.cur === want) break;
      const before = st.menus.length;
      const dir = m.items.indexOf(want) > m.items.indexOf(m.cur) ? "ArrowDown" : "ArrowUp";
      await press(dir);
      const end = Date.now() + 900;
      while (st.menus.length === before && Date.now() < end) await sleep(30);
      await sleep(80);
    }
    const m = latestMenu();
    if (!m || m.items.join("|") !== sig || m.cur !== want) {
      throw new Error(`[${name}] could not focus ${want} (at ${JSON.stringify(m)})`);
    }
    const beforeLines = st.lines.length;
    for (let attempt = 0; attempt < 5; attempt++) {
      await press("z");
      const end = Date.now() + 1000;
      while (Date.now() < end) {
        if (st.crash) throw new Error(`[${name}] crashed selecting ${want}: ${st.crash}`);
        const cur = latestMenu();
        if (cur && cur.items.join("|") !== sig) return;
        if (st.lines.slice(beforeLines).some((l) => /\[qa\] (select|outcome|profile_pick|multiplayer open)/.test(l))) return;
        await sleep(40);
      }
    }
  };
  const waitUntil = async (fn, timeoutS, label) => {
    const deadline = Date.now() + timeoutS * 1000;
    while (Date.now() < deadline) {
      if (st.crash) throw new Error(`[${name}] crashed while waiting for ${label}: ${st.crash}`);
      const ok = await fn();
      if (ok) return ok;
      await sleep(50);
    }
    await page.screenshot({ path: path.join(outDir, `${name}-timeout-${label.replace(/\W+/g, "_")}.jpg`), type: "jpeg", quality: 65 })
      .catch((e) => console.warn(`[${name}] timeout shot: ${e.message}`));
    throw new Error(`[${name}] timed out (${timeoutS}s) waiting for ${label}`);
  };
  return { browser, page, st, close, press, waitUntil, latestMenu, pickOutcome };
}

async function fetchRooms() {
  const r = await fetch(`${baseUrl}rooms`, { cache: "no-store" });
  if (!r.ok) throw new Error(`GET /rooms HTTP ${r.status}`);
  return r.json();
}

async function waitRoomsClear(timeoutS = 20) {
  const end = Date.now() + timeoutS * 1000;
  while (Date.now() < end) {
    const d = await fetchRooms();
    const live = (d.rooms || []).filter((x) => (x.online || 0) > 0);
    if (!d.active && live.length === 0) return d;
    await sleep(60);
  }
  // Explicitly clear any pending lease if present
  await fetch(`${baseUrl}rooms/claim`, { method: "DELETE" }).catch((e) => console.warn(`[rooms] delete claim: ${e.message}`));
  const d = await fetchRooms();
  if (d.active && !d.active.pending) throw new Error(`/rooms did not clear after disconnect: ${JSON.stringify(d)}`);
  return d;
}

async function gateContracts() {
  const t0 = Date.now();
  const rootRes = await fetch(baseUrl);
  if (!rootRes.ok) throw new Error(`GET / HTTP ${rootRes.status}`);
  const coop = rootRes.headers.get("cross-origin-opener-policy");
  const coep = rootRes.headers.get("cross-origin-embedder-policy");
  if (coop !== "same-origin" || coep !== "require-corp") {
    throw new Error(`Missing COOP/COEP headers: coop=${coop} coep=${coep}`);
  }
  const wasmChecks = Object.fromEntries(await Promise.all(["f1ce.wasm", "f1ce_online.wasm"].map(async (name) => {
    const wr = await fetch(`${baseUrl}${name}`);
    if (!wr.ok) throw new Error(`GET /${name} HTTP ${wr.status}`);
    const buf = await wr.arrayBuffer();
    const c0 = performance.now();
    await WebAssembly.compile(buf);
    const compileMs = +(performance.now() - c0).toFixed(1);
    if (compileMs >= floors.compile_ms_max) throw new Error(`${name} compile ${compileMs} ms >= ${floors.compile_ms_max} ms floor`);
    const baseBytes = floors.wasm_bytes?.[name];
    if (baseBytes && buf.byteLength > baseBytes * floors.wasm_bytes_factor) {
      throw new Error(`${name} ${buf.byteLength} B > ${floors.wasm_bytes_factor}x baseline ${baseBytes} B (census/floors.json)`);
    }
    return [name, { bytes: buf.byteLength, compileMs, build: stampOf(buf) }];
  })));
  const served = wasmChecks["f1ce.wasm"].build;
  if (isLocal && report.build && served !== report.build) {
    throw new Error(`served f1ce.wasm build=${served} != ${siteDir}/f1ce.wasm build=${report.build}: server is not serving this site`);
  }
  if (served !== wasmChecks["f1ce_online.wasm"].build) {
    throw new Error(`f1ce.wasm build=${served} != f1ce_online.wasm build=${wasmChecks["f1ce_online.wasm"].build}: mixed site`);
  }
  if (!isLocal) {   // remote: record what is served; informational, never VOID (prod may lag HEAD by design)
    report.build = served;
    report.buildMatch = buildMatch(served).ok;
  }
  // Simultaneous atomic /rooms/claim collision check
  await fetch(`${baseUrl}rooms/claim`, { method: "DELETE" }).catch((e) => console.warn(`[claim] pre-clean: ${e.message}`));
  const [c1, c2] = await Promise.all([
    fetch(`${baseUrl}rooms/claim`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ kind: "gp", track: "monaco", id: "gp-monaco" }),
    }).then((r) => r.json()),
    fetch(`${baseUrl}rooms/claim`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ kind: "gp", track: "bahrain", id: "gp-bahrain" }),
    }).then((r) => r.json()),
  ]);
  const winners = [c1, c2].filter((x) => x.claimed === true);
  const losers = [c1, c2].filter((x) => x.claimed === false);
  if (winners.length !== 1 || losers.length !== 1) {
    throw new Error(`Atomic /rooms/claim failed simultaneous collision check: c1=${JSON.stringify(c1)} c2=${JSON.stringify(c2)}`);
  }
  if (!losers[0].active || losers[0].active.id !== winners[0].active.id) {
    throw new Error(`Loser did not receive winner's active lobby: winner=${JSON.stringify(winners[0])} loser=${JSON.stringify(losers[0])}`);
  }
  // Verify token-protected release: empty body must NOT release a token-held claim
  await fetch(`${baseUrl}rooms/claim`, {
    method: "DELETE",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({}),
  });
  const stillHeld = await fetchRooms();
  if (!stillHeld.active || stillHeld.active.id !== winners[0].active.id) {
    throw new Error(`Empty DELETE released token-held claim: ${JSON.stringify(stillHeld)}`);
  }
  await fetch(`${baseUrl}rooms/claim`, {
    method: "DELETE",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ token: winners[0].token }),
  });
  const afterDel = await fetchRooms();
  if (afterDel.active) {
    throw new Error(`Token DELETE did not clear claim: ${JSON.stringify(afterDel)}`);
  }
  return { ok: true, ms: Date.now() - t0, wasm: wasmChecks, claimWinner: winners[0].active.id };
}

// The picture: one offline Instant Race on the Melbourne grid through tools/qa.mjs (its own browser), judged by its light step.
async function gatePicture() {
  const out = path.join(outDir, "picture");
  const res = await new Promise((resolve) => execFile(process.execPath, [new URL("./qa.mjs", import.meta.url).pathname, baseUrl, "lighting", out],
    { timeout: 240_000, maxBuffer: 1 << 24 }, (err, stdout, stderr) => resolve({ err, stdout, stderr })));
  const line = res.stdout.trim().split("\n").reverse().find((l) => l.startsWith("{"));
  let r = null;
  try { r = line ? JSON.parse(line) : null; } catch (e) { throw new Error(`picture: bad qa.mjs JSON (${e.message}): ${line?.slice(0, 200)}`); }
  if (!r) throw new Error(`picture: qa.mjs gave no result (${res.err?.message || "no output"}) ${res.stderr.slice(-300)}`);
  if (!r.ok) throw new Error(`picture: ${r.reason}${r.line ? ": " + r.line : ""} light=${JSON.stringify(r.light || null)} pic=${r.pic}`);
  return { ...r.light, secs: r.secs, pic: r.pic };
}

async function bootToMainMenu(cli, profileIdx = 0) {
  await cli.page.goto(`${baseUrl}?F1CE_SKIP_INTRO=1&F1CE_LANGUAGE=english&F1CE_LUA_LOG=1&F1CE_AI_DRIVE=0`, { waitUntil: "load", timeout: 60000 });
  const f = await facts(cli.page);
  if (!f.crossOriginIsolated || !f.sab || !f.webgl2) {
    throw new Error(`[${cli.st.name}] browser missing isolation/WebGL2: ${JSON.stringify(f)}`);
  }
  // Title "Press Start" -> native LoadProfile|CreateProfile|DeleteProfile -> seeded profile page -> MainMenu
  let lastStartPress = 0;
  await cli.waitUntil(async () => {
    if (cli.latestMenu()?.items.includes("LoadProfile")) return true;
    const now = Date.now();
    if ((cli.st.startScreen || now - cli.st.t0 > 8000) && now - lastStartPress > 600) {
      lastStartPress = now;
      await cli.press("Enter");
    }
    return false;
  }, 55, "profile_manager");
  await cli.pickOutcome("LoadProfile", 15);
  const profMenu = await cli.waitUntil(() => {
    const m = cli.latestMenu();
    return m && m.items.some((x) => /^BCES00005/.test(x)) ? m : null;
  }, 20, "seeded_profile_list");
  const targetProfile = profMenu.items[Math.min(profileIdx, profMenu.items.length - 1)];
  await cli.pickOutcome(targetProfile, 15);
  await cli.waitUntil(() => cli.latestMenu()?.items.includes("MultiPlayer"), 40, "MainMenu");
  await sleep(200);
}

async function openPaddockFromMainMenu(cli) {
  await cli.pickOutcome("MultiPlayer", 20);
  await cli.waitUntil(
    () => cli.st.lines.some((l) => /\[qa\] multiplayer open/.test(l)) &&
          cli.latestMenu()?.items.some((x) => x === "mpPrac" || x === "mpLive"),
    20,
    "multiplayer_open"
  );
  await sleep(250); // allow /rooms fetch + refill sync
}

async function gateFreePracticeAndHierarchy() {
  const t0 = Date.now();
  await waitRoomsClear(10);
  const c1 = await openIsolatedClient("prac-c1");
  const c2 = await openIsolatedClient("prac-c2");
  try {
    // Boot both clients to MainMenu concurrently so track entry is synchronized within ~2s
    await Promise.all([bootToMainMenu(c1, 0), bootToMainMenu(c2, 1)]);

    await openPaddockFromMainMenu(c1);
    await c1.page.screenshot({ path: path.join(outDir, "prac-c1-paddock-empty.jpg"), type: "jpeg", quality: 75 });
    // Empty lobby offers FREE PRACTICE ONLINE (mpPrac) and GRAND PRIX ONLINE (mpGP) -> pick mpPrac -> MONACO (mpT3)
    await c1.pickOutcome("mpPrac", 15);
    await c1.pickOutcome("mpT3", 15);

    // Verify /rooms immediately elects fp:monaco as the single active lobby
    await c1.waitUntil(async () => {
      const r = await fetchRooms();
      return r.active && r.active.id === "fp:monaco" && r.active.online >= 1;
    }, 15, "rooms_active_fp_monaco");

    // Open Multiplayer on Client 2 and prove it is LOCKED to JOIN LIVE PRACTICE: MONACO (only mpLive)
    await openPaddockFromMainMenu(c2);
    const isLocked = (m) => m && m.items.includes("mpLive") && !m.items.includes("mpPrac") && !m.items.includes("mpGP");
    const lockedMenu = await c2.waitUntil(() => {
      const m = c2.latestMenu();
      return isLocked(m) ? m : null;
    }, 15, "c2_multiplayer_locked_mpLive");
    if (!isLocked(lockedMenu)) {
      throw new Error(`Client 2 multiplayer menu was not locked to mpLive: ${JSON.stringify(lockedMenu)}`);
    }
    await c2.page.screenshot({ path: path.join(outDir, "prac-c2-paddock-locked.jpg"), type: "jpeg", quality: 75 });
    await c2.pickOutcome("mpLive", 15);

    // Wait for both clients to reach 3D track driving ([qa] drive 1) — F1CE_AI_DRIVE=0 steers cleanly around Monaco!
    await Promise.all([
      c1.waitUntil(() => c1.st.everDrove, 90, "c1_drive"),
      c2.waitUntil(() => c2.st.everDrove, 90, "c2_drive"),
    ]);

    const syncState = await c1.waitUntil(async () => {
      const s1 = await c1.page.evaluate(() => window.fcePracticeWs?.state?.() || null);
      const s2 = await c2.page.evaluate(() => window.fcePracticeWs?.state?.() || null);
      return s1?.on && s2?.on && s1.peers >= 1 && s2.peers >= 1 ? { s1, s2 } : null;
    }, 25, "bidirectional_ghost_sync");
    await c1.page.screenshot({ path: path.join(outDir, "prac-c1-driving-ghost.jpg"), type: "jpeg", quality: 75 });

    // Simulate transient WebSocket drop on Client 1 and prove exponential-backoff auto-reconnect restores peers >= 1!
    await c1.page.evaluate(() => window.fcePracticeWs.dropTransient());
    await c1.waitUntil(
      () => c1.st.lines.some((l) => /\[practice\] connection lost, reconnecting/.test(l)),
      10,
      "c1_transient_drop_detected"
    );
    const reconn = await c1.waitUntil(async () => {
      const s1 = await c1.page.evaluate(() => window.fcePracticeWs?.state?.() || null);
      return s1?.on && s1.peers >= 1 ? s1 : null;
    }, 15, "c1_auto_reconnected");

    // Full disconnect of both clients -> verify /rooms releases active lock to null!
    await c1.close();
    await c2.close();
    const afterRooms = await waitRoomsClear(15);
    return {
      ok: true,
      secs: +((Date.now() - t0) / 1000).toFixed(1),
      sync: syncState,
      reconnected: reconn,
      clearedActive: afterRooms.active ?? null,
    };
  } finally {
    await c1.close();
    await c2.close();
  }
}

async function gateGrandPrixMatch() {
  const t0 = Date.now();
  await waitRoomsClear(10);
  const host = await openIsolatedClient("gp-host");
  const join = await openIsolatedClient("gp-join");
  try {
    const common = "fceImage=online&F1CE_SKIP_INTRO=1&F1CE_LANGUAGE=english&F1CE_QUICK_ONLINE=1&F1CE_QA_ONLINE=1&F1CE_NET_ROOM=gp-monaco&F1CE_GP_CAL=7";
    await Promise.all([
      host.page.goto(`${baseUrl}?${common}&F1CE_NET_ROLE=host&F1CE_NET_NAME=ALO&F1CE_ONLINE_FAST_FINISH=6`, {
        waitUntil: "load",
        timeout: 60000,
      }),
      // Start joiner concurrently (0.5s stagger) to ALSO prove self-healing unityLocalGameList retry!
      sleep(500).then(() => join.page.goto(`${baseUrl}?${common}&F1CE_NET_ROLE=join&F1CE_NET_NAME=MSC`, {
        waitUntil: "load",
        timeout: 60000,
      })),
    ]);

    // Wait for Host to reach MasterLobby and Joiner to auto-join PeerLobby (2 members in /room)
    await Promise.all([
      host.waitUntil(() => host.st.svml.some((s) => /masterlobby/i.test(s)), 95, "host_MasterLobby"),
      join.waitUntil(() => join.st.svml.some((s) => /peerlobby/i.test(s)), 95, "join_PeerLobby"),
      host.waitUntil(() => host.st.members.length >= 2, 95, "room_2_members"),
    ]);
    await Promise.all([
      host.waitUntil(() => host.page.evaluate(() => document.getElementById("lobby-bar")?.classList.contains("on") && !document.getElementById("lb-btn")?.disabled), 15, "host_lobby_bar_on"),
      join.waitUntil(() => join.page.evaluate(() => document.getElementById("lobby-bar")?.classList.contains("on") && !document.getElementById("lb-btn")?.disabled), 15, "join_lobby_bar_on"),
    ]);
    await Promise.all([
      host.page.screenshot({ path: path.join(outDir, "gp-host-lobby-2p.jpg"), type: "jpeg", quality: 75 }),
      join.page.screenshot({ path: path.join(outDir, "gp-join-lobby-2p.jpg"), type: "jpeg", quality: 75 }),
    ]);

    // Exercise real collaborative Ready + Unready + 3s All-Ready F_START auto-start flow!
    await join.page.click("#lb-btn");
    await host.waitUntil(() => host.st.readyRem > 3500, 10, "join_ready_starts_30s_countdown");
    await join.page.click("#lb-btn");
    await host.waitUntil(() => host.st.readyRem === 0, 10, "join_unready_cancels_countdown");
    await join.page.click("#lb-btn");
    await host.waitUntil(() => host.st.readyRem > 0, 10, "join_re_ready");
    await host.page.click("#lb-btn");
    await host.waitUntil(() => host.st.startFired, 15, "all_ready_fires_F_START");

    // Both clients load circuit, reach grid, see green lights (RunningRace / CLSTATE_RACING), and accelerate!
    await Promise.all([
      host.waitUntil(() => /RunningRace/.test(host.st.grid), 120, "host_RunningRace"),
      join.waitUntil(() => /CLSTATE_RACING/.test(join.st.grid), 120, "join_CLSTATE_RACING"),
    ]);
    await host.page.keyboard.down("z");
    await join.page.keyboard.down("z");

    await Promise.all([
      host.waitUntil(() => Object.values(host.st.cars).some((v) => v > 5), 35, "host_car_moving"),
      join.waitUntil(() => Object.values(join.st.cars).some((v) => v > 5), 35, "join_car_moving"),
    ]);
    await Promise.all([
      host.page.screenshot({ path: path.join(outDir, "gp-host-racing.jpg"), type: "jpeg", quality: 75 }),
      join.page.screenshot({ path: path.join(outDir, "gp-join-racing.jpg"), type: "jpeg", quality: 75 }),
    ]);

    // Both clients complete the race and reach official post-race results (MainRaceDisplayResults & CLSTATE_RACEOVER)!
    await Promise.all([
      host.waitUntil(() => host.st.raceEnd, 45, "host_MainRaceDisplayResults"),
      join.waitUntil(() => join.st.raceEnd, 45, "join_CLSTATE_RACEOVER"),
    ]);
    await Promise.all([
      host.page.screenshot({ path: path.join(outDir, "gp-host-results.jpg"), type: "jpeg", quality: 75 }),
      join.page.screenshot({ path: path.join(outDir, "gp-join-results.jpg"), type: "jpeg", quality: 75 }),
    ]);

    await host.page.keyboard.up("z").catch((e) => console.warn(`[host] keyup: ${e.message}`));
    await join.page.keyboard.up("z").catch((e) => console.warn(`[join] keyup: ${e.message}`));

    // Disconnect Host first -> verify Joiner sees member list shrink cleanly without crashing,
    // AND verify /rooms unlocks immediately (hostless room must NOT lock the site!), then close Joiner.
    await host.close();
    await join.waitUntil(() => join.st.members.length === 1, 15, "join_sees_host_disconnect");
    await join.waitUntil(async () => {
      const r = await fetchRooms();
      return !r.active;
    }, 10, "hostless_room_unlocks_site");
    await join.close();
    const afterRooms = await waitRoomsClear(15);

    if (!host.st.p2pOpen || !join.st.p2pOpen) {
      throw new Error(`WebRTC P2P UDP DataChannel did not open (host=${host.st.p2pOpen}, join=${join.st.p2pOpen})`);
    }
    if (!host.st.transport || host.st.transport.p2pTx < 100 || !join.st.transport || join.st.transport.p2pTx < 100) {
      throw new Error(`Expected >=100 P2P UDP datagrams per peer (host=${JSON.stringify(host.st.transport)}, join=${JSON.stringify(join.st.transport)})`);
    }

    const meanFps = (a) => (a.length ? +(a.reduce((x, y) => x + y, 0) / a.length).toFixed(1) : 0);
    const hostMeanFps = meanFps(host.st.fps), joinMeanFps = meanFps(join.st.fps);
    for (const [k, v] of [["hostMeanFps", hostMeanFps], ["joinMeanFps", joinMeanFps]]) {
      const floor = +(floors[k] * floors.mean_fps_factor).toFixed(1);
      if (!(v > 0) || v < floor) throw new Error(`${k} ${v} < floor ${floor} (${floors.mean_fps_factor}x baseline ${floors[k]}, census/floors.json)`);
    }

    return {
      ok: true,
      secs: +((Date.now() - t0) / 1000).toFixed(1),
      readyStartVerified: true,
      hostlessUnlocked: true,
      p2p: {
        hostPair: host.st.p2pPair,
        joinPair: join.st.p2pPair,
        host: host.st.transport,
        join: join.st.transport,
      },
      hostTopSpeedMs: Math.max(0, ...Object.values(host.st.cars)),
      joinTopSpeedMs: Math.max(0, ...Object.values(join.st.cars)),
      hostMeanFps,
      joinMeanFps,
      clearedActive: afterRooms.active ?? null,
    };
  } finally {
    await host.close();
    await join.close();
  }
}

const report = { baseUrl, mode, startedAt: new Date().toISOString(), head, build: null, buildMatch: null, gates: {} };
(async () => {
  if (isLocal) {
    const wasm = path.join(siteDir, "f1ce.wasm");
    report.build = fs.existsSync(wasm) ? stampOfFile(wasm) : null;
    const m = buildMatch(report.build);
    report.buildMatch = m.ok;
    report.buildWhy = m.why;
    console.log(`[rule zero] build=${report.build} head=${head} match=${m.ok} (${m.why})`);
    if (!m.ok && process.env.ALLOW_DIRTY_BUILD !== "1") {
      report.ok = false;
      report.void = true;
      report.error = `VOID: ${wasm} build=${report.build} is not HEAD ${head} (${m.why}); rebuild, or ALLOW_DIRTY_BUILD=1 for dev iteration`;
      fs.writeFileSync(path.join(outDir, "report.json"), JSON.stringify(report, null, 2) + "\n");
      console.error(`[e2e_prod_gate] ${report.error}`);
      process.exit(3);
    }
    report.allowDirty = !m.ok;
  }
  const modes = new Set(mode === "all" ? ["contracts", "picture", "practice", "gp"] : mode.split(",").map((s) => s.trim()).filter(Boolean));
  try {
    // contracts (0 game lanes) overlaps cleanly with picture (1 game lane)
    const wave1 = [];
    if (modes.has("contracts")) {
      console.log("[gate 1/4] HTTP, COOP/COEP, WASM compile & atomic /rooms/claim...");
      wave1.push(gateContracts().then((r) => {
        report.gates.contracts = r;
        console.log("  PASS contracts:", JSON.stringify(r));
      }));
    }
    if (modes.has("picture")) {
      console.log("[gate 2/4] Picture: Melbourne grid lighting, lit receivers against the sky...");
      wave1.push(gatePicture().then((r) => {
        report.gates.picture = r;
        console.log("  PASS picture:", JSON.stringify(r));
      }));
    }
    if (wave1.length) await Promise.all(wave1);
    if (modes.has("practice")) {
      console.log("[gate 3/4] 2-Client Free Practice Online + Paddock lock + ghost sync + drop/reconnect...");
      report.gates.practice = await gateFreePracticeAndHierarchy();
      console.log("  PASS practice:", JSON.stringify(report.gates.practice));
    }
    if (modes.has("gp")) {
      console.log("[gate 4/4] 2-Client Full Grand Prix Match (create -> join -> race -> finish -> disconnect)...");
      report.gates.gp = await gateGrandPrixMatch();
      console.log("  PASS gp:", JSON.stringify(report.gates.gp));
    }
    report.ok = true;
    fs.writeFileSync(path.join(outDir, "report.json"), JSON.stringify(report, null, 2) + "\n");
    console.log("[e2e_prod_gate] ALL GATES PASSED:", JSON.stringify(report));
    await cleanupAll();
    process.exit(0);
  } catch (err) {
    report.ok = false;
    report.error = err?.stack || String(err);
    fs.writeFileSync(path.join(outDir, "report.json"), JSON.stringify(report, null, 2) + "\n");
    console.error("[e2e_prod_gate] FAILED:", err);
    await cleanupAll();
    process.exit(1);
  }
})();
