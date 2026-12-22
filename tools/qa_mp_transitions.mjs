#!/usr/bin/env node
// tools/qa_mp_transitions.mjs — Autonomous 2-browser (<=2 lanes) E2E proof for fast multiplayer transitions:
//   Gate 1: Rapid Practice track switching (4x consecutive switches + 20 ms double-switch + Paddock fceNativeLaunch switch)
//           with zero 409 lobby_locked errors and clean disconnect unlock.
//   Gate 2: Idle fceWarmOnline -> In-Progress GP queued join inside EBOOT (zero reload, persistent queued toast) ->
//           Race ends -> automatic warm OPFS relaunch into ONLINE.BIN (compiled in X ms) -> PeerLobbySR (2 members) ->
//           Return to EBOOT from OPFS (compiled in X ms).
//   Gate 3: 2-client GP all-ready -> ONLINE.BIN load countdown, measured on the host's MASTER grid lines
//           (CountingDownToLoad -> WaitForControllerToStartLoad) and asserted <= census/floors.json
//           mp_transitions.load_countdown_ms_max (1500 ms; retail 10000 ms, F1CE_ONLINE_LOAD_COUNTDOWN_MS default 1200).
import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import fs from "node:fs";
import net from "node:net";
import os from "node:os";
import path from "node:path";
import { launch, watch, sleep } from "./_browser.mjs";
import { frame, ROOM_MAGIC, ROOM_VERSION, F_HELLO, F_PRESENCE } from "../deploy/room.mjs";

const SITE = process.env.SITE_DIR || "build-wasm-web/site";
const OUT = process.env.OUT || "qa-out/mp-transitions";
const FLOORS = JSON.parse(fs.readFileSync(new URL("../census/floors.json", import.meta.url), "utf8")).mp_transitions;
fs.mkdirSync(OUT, { recursive: true });

const freePort = () => new Promise((resolve) => {
  const s = net.createServer();
  s.listen(0, "127.0.0.1", () => {
    const p = s.address().port;
    s.close(() => resolve(p));
  });
});

async function startServer() {
  const port = await freePort();
  const proc = spawn("node", ["deploy/dev_server.mjs", "--site", SITE, "--port", String(port), "--quiet"], {
    stdio: ["ignore", "ignore", "pipe"],
  });
  let err = "";
  proc.stderr.on("data", (d) => { err += d; });
  const base = `http://127.0.0.1:${port}`;
  for (let i = 0; i < 150; i++) {
    const ok = await fetch(`${base}/rooms`).then((r) => r.ok, () => false);
    if (ok) return { port, base, proc };
    await sleep(50);
  }
  proc.kill("SIGKILL");
  throw new Error(`dev_server did not start on ${port}: ${err.slice(-300)}`);
}

async function openClient(name, profileDir) {
  const dir = profileDir || fs.mkdtempSync(path.join(os.tmpdir(), `fce-trans-${name}-`));
  const browser = await launch(["--disk-cache-size=1048576"], { userDataDir: dir });
  const page = await browser.newPage();
  const logs = [];
  const errors = [];
  const t0 = Date.now();
  let navs = 0;
  page.on("framenavigated", (f) => { if (f === page.mainFrame()) navs++; });
  watch(
    page,
    (_ty, l) => logs.push(`${((Date.now() - t0) / 1000).toFixed(2)} ${l}`),
    (e) => { errors.push(String(e)); logs.push(`PAGEERROR ${e}`); },
  );
  const waitLog = async (re, ms = 45_000, label = String(re), afterIdx = 0) => {
    const end = Date.now() + ms;
    while (Date.now() < end) {
      for (let i = afterIdx; i < logs.length; i++) {
        if (re.test(logs[i])) return logs[i];
      }
      await sleep(100);
    }
    throw new Error(`[${name}] timeout (${ms}ms) waiting for ${label}; tail:\n${logs.slice(-12).join("\n")}`);
  };
  const close = async () => {
    await browser.close().catch((e) => console.warn(`[${name}] close: ${e.message}`));
    if (!profileDir) fs.rmSync(dir, { recursive: true, force: true });
  };
  return { browser, page, logs, errors, waitLog, getNavs: () => navs, close };
}

async function getRooms(base) {
  const r = await fetch(`${base}/rooms`, { cache: "no-store" });
  assert.equal(r.status, 200);
  return r.json();
}

async function waitRooms(base, pred, ms = 15_000, label = "rooms") {
  const end = Date.now() + ms;
  let last = null;
  while (Date.now() < end) {
    last = await getRooms(base);
    if (pred(last)) return last;
    await sleep(150);
  }
  throw new Error(`timeout waiting for ${label}: last=${JSON.stringify(last)}`);
}

// Binary frames for synthetic GP racing peer on /room/<id> (imported directly from deploy/room.mjs)
function makeHello(name = "SIM") {
  const b = new Uint8Array(65);
  const v = new DataView(b.buffer);
  v.setUint32(0, ROOM_MAGIC, true);
  v.setUint32(4, ROOM_VERSION, true);
  b.set(new TextEncoder().encode(name).subarray(0, 15), 8);
  v.setBigUint64(56, 0x123456789abcdef0n, true);
  b[64] = 2; // isHost=0, capTrack=1
  return frame(F_HELLO, b);
}
function makePresence(state) {
  return frame(F_PRESENCE, new Uint8Array([state]));
}

async function runGate1PracticeSwitch(base) {
  const t0 = Date.now();
  const c = await openClient("prac-switch");
  try {
    await c.page.goto(`${base}/?F1CE_SKIP_INTRO=1&F1CE_LANGUAGE=english&F1CE_NO_WARM=1&F1CE_NET_NAME=ALO`, {
      waitUntil: "domcontentloaded",
      timeout: 30_000,
    });
    await c.waitLog(/\[fce\] boot EBOOT\.BIN/, 30_000, "eboot_boot");
    // Wait until window.fcePracticeWs is wired
    for (let i = 0; i < 100; i++) {
      const ready = await c.page.evaluate(() => Boolean(window.fcePracticeWs?.start && window.fceNativeLaunch));
      if (ready) break;
      await sleep(100);
    }

    const seq = ["monaco", "monza", "suzuka", "silverstone", "monaco"];
    for (const tr of seq) {
      const idx = c.logs.length;
      await c.page.evaluate((t) => window.fcePracticeWs.start(t, "ALO", t), tr);
      await c.waitLog(new RegExp(`\\[practice\\] connected to /practice/${tr}`), 8_000, `practice_${tr}`, idx);
    }
    // Back-to-back 20ms double-switch to exercise prevWs close wait + 409 retry
    const dblIdx = c.logs.length;
    await c.page.evaluate(() => {
      window.fcePracticeWs.start("brazil", "ALO", "brazil");
      setTimeout(() => window.fcePracticeWs.start("canada", "ALO", "canada"), 20);
    });
    await c.waitLog(/\[practice\] connected to \/practice\/canada/, 8_000, "practice_double_canada", dblIdx);

    // Paddock fceNativeLaunch switch while already connected to fp:canada (tests anti-boomerang fix!)
    const padIdx = c.logs.length;
    await c.page.evaluate(() => window.fceNativeLaunch("prac:monza"));
    await c.waitLog(/\[practice\] connected to \/practice\/monza/, 8_000, "paddock_switch_monza", padIdx);
    const roomsMonza = await waitRooms(base, (r) => r.active?.id === "fp:monza" && r.active?.online === 1, 8_000, "active_fp_monza");

    const badNotice = await c.page.evaluate(() => {
      const n = document.getElementById("notice");
      if (!n || !n.classList.contains("show")) return "";
      const title = document.getElementById("notice-title")?.textContent || "";
      const detail = document.getElementById("notice-detail")?.textContent || "";
      return /warn|error|crash/.test(n.className) || /locked|error|failed/i.test(title + " " + detail) ? `${title}: ${detail}` : "";
    });
    assert.equal(badNotice, "", `unexpected error/lock notice during Practice switches: ${badNotice}`);
    assert.equal(c.errors.length, 0, `pageerrors: ${c.errors.join("; ")}`);
    await c.close();
    await waitRooms(base, (r) => !r.active, 8_000, "practice_unlock");
    return { ok: true, secs: +((Date.now() - t0) / 1000).toFixed(1), finalRoom: roomsMonza.active.id };
  } finally {
    await c.close();
  }
}

async function runGate2QueuedInRaceAndWarmSwitch(base) {
  const t0 = Date.now();
  const host = await openClient("gp-host");
  const joinProf = fs.mkdtempSync(path.join(os.tmpdir(), "fce-trans-join-"));
  const join = await openClient("eboot-join", joinProf);
  let simWs = null;
  try {
    // 1) Boot GP host + EBOOT client concurrently (2 browsers total, <= 2 lanes)
    const hostUrl = `${base}/?fceImage=online&F1CE_SKIP_INTRO=1&F1CE_LANGUAGE=english&F1CE_QUICK_ONLINE=1&F1CE_QA_ONLINE=1&F1CE_NET_ROOM=gp-monaco&F1CE_QR_TRACK=monaco&F1CE_GP_CAL=7&F1CE_NET_ROLE=host&F1CE_NET_NAME=ALO`;
    const joinUrl = `${base}/?F1CE_SKIP_INTRO=1&F1CE_LANGUAGE=english&F1CE_LUA_LOG=1&F1CE_QA_ONLINE=1&F1CE_NET_NAME=MSC`;
    await Promise.all([
      host.page.goto(hostUrl, { waitUntil: "domcontentloaded", timeout: 30_000 }),
      join.page.goto(joinUrl, { waitUntil: "domcontentloaded", timeout: 30_000 }),
    ]);

    // Wait for Host MasterLobbySR + EBOOT idle online pre-warm + live /rooms/stream
    await Promise.all([
      host.waitLog(/\[net\] lobby ready:.*MasterLobbySR/i, 60_000, "host_MasterLobbySR"),
      join.waitLog(/\[warm\] online image:/, 45_000, "join_idle_online_warm"),
    ]);
    await waitRooms(base, (r) => r.active?.id === "gp-monaco" && r.active?.phase === "lobby", 15_000, "gp_lobby_phase");

    // Verify master circuit applied cal=7 (via S2 direct create or legacy options probe) was NOT spammed 20x!
    const applyCount = host.logs.filter((l) => /(\[net\] master circuit applied cal=7|s2: host direct create cal=7)/.test(l)).length;
    assert.ok(applyCount >= 1 && applyCount <= 3, `expected 1..3 master circuit applies, got ${applyCount}`);

    // 2) Flip room into phase="racing" via synthetic peer WebSocket (simulating race in progress)
    const wsUrl = base.replace(/^http/, "ws") + "/room/gp-monaco?track=monaco";
    simWs = new WebSocket(wsUrl);
    await new Promise((resolve, reject) => {
      simWs.addEventListener("open", resolve, { once: true });
      simWs.addEventListener("error", reject, { once: true });
    });
    simWs.send(makeHello("SIM"));
    await sleep(150);
    simWs.send(makePresence(2)); // PRESENCE_RACING

    await waitRooms(base, (r) => r.active?.phase === "racing" && r.active?.inRace === true && r.active?.joinable === false, 10_000, "gp_inRace_true");
    // Wait for EBOOT's /rooms/stream to receive inRace === true
    for (let i = 0; i < 80; i++) {
      const inRace = await join.page.evaluate(() => Boolean(window.fceActiveLobby?.inRace));
      if (inRace) break;
      await sleep(100);
    }

    // 3) Click Join in EBOOT while GP is in progress -> MUST NOT RELOAD, MUST SHOW QUEUED CHIP!
    const navsBefore = join.getNavs();
    await join.page.evaluate(() => window.fceNativeLaunch("gp:monaco:gp-monaco:join:0"));
    await join.waitLog(/in progress: join queued for its next lobby/i, 10_000, "queued_join_log");
    const chipText = await join.page.evaluate(() => document.querySelector(".mp-toast.queued")?.textContent || "");
    assert.match(chipText, /GP in progress/i, `missing queued toast text: ${chipText}`);
    await sleep(1500);
    assert.equal(join.getNavs(), navsBefore, "EBOOT must NOT reload while GP is in progress!");

    // 4) End the race -> room flips back to lobby -> EBOOT auto-relaunches into ONLINE.BIN from OPFS!
    const relaunchIdx = join.logs.length;
    const hostRelaunchIdx = host.logs.length;
    simWs.close(1000, "race-over");
    simWs = null;
    await waitRooms(base, (r) => r.active?.phase === "lobby" && r.active?.inRace === false && r.active?.joinable === true, 10_000, "gp_back_to_lobby");

    const onlineCompileLine = await join.waitLog(/\[perf\] wasm (?:opfs|http) (?:hit|stream) .* compiled in (\d+) ms/, 45_000, "online_warm_compile", relaunchIdx);
    const onlineCompileMs = +( /compiled in (\d+) ms/.exec(onlineCompileLine)?.[1] || -1 );
    assert.ok(onlineCompileMs >= 0 && onlineCompileMs < FLOORS.warm_compile_ms_max, `unexpected online warm compile ms: ${onlineCompileMs}`);
    await join.waitLog(/\[net\] lobby ready:.*PeerLobbySR/i, 45_000, "join_auto_PeerLobbySR", relaunchIdx);
    await host.waitLog(/\[net\] room members:.*,/, 20_000, "host_sees_2_members", hostRelaunchIdx);

    // Gate 3 (inline on the already-live 2-player GP lobby, saving 2 redundant cold ONLINE.BIN boots):
    // Both clients ready via #lb-btn -> measure CountingDownToLoad -> WaitForControllerToStartLoad <= floor.
    console.log("[qa_mp_transitions] Gate 3: GP online load countdown <= floor (inline in live lobby)...");
    const t3 = Date.now();
    const barOn = (c) => c.page.evaluate(() => document.getElementById("lobby-bar")?.classList.contains("on") && !document.getElementById("lb-btn")?.disabled);
    for (const c of [host, join]) {
      const end = Date.now() + 15_000;
      while (!(await barOn(c))) { if (Date.now() > end) throw new Error("lobby bar never enabled"); await sleep(100); }
    }
    const readyIdx = host.logs.length;
    await join.page.click("#lb-btn");
    await host.waitLog(/\[net\] ready [1-9]/, 10_000, "join_ready_countdown", readyIdx);
    await host.page.click("#lb-btn");
    await host.waitLog(/\[net\] (race start|start requested|auto-start: triggering START RACE)/, 15_000, "all_ready_start", readyIdx);
    const tsOf = (l) => +l.split(" ", 1)[0];
    const startLine = await host.waitLog(/online grid MASTER\s+e_kNeS_\w+\s+->->\s+e_kNeS_CountingDownToLoad/, 20_000, "countdown_start", readyIdx);
    const endLine = await host.waitLog(/online grid MASTER\s+e_kNeS_CountingDownToLoad\s+->->/, 15_000, "countdown_end", readyIdx);
    const measuredMs = Math.round((tsOf(endLine) - tsOf(startLine)) * 1000);
    const cfgLine = host.logs.find((l) => /\[net\] load countdown \d+ ms/.test(l));
    const configuredMs = cfgLine ? +/load countdown (\d+) ms/.exec(cfgLine)[1] : null;
    const max = FLOORS.load_countdown_ms_max;
    assert.ok(configuredMs !== null && configuredMs <= max, `load countdown configured ${configuredMs} ms (expected <= ${max}; probe log missing = retail 10 s)`);
    assert.ok(measuredMs >= 0 && measuredMs <= max, `load countdown measured ${measuredMs} ms > ${max} ms`);
    const g3 = { ok: true, secs: +((Date.now() - t3) / 1000).toFixed(1), loadCountdownMs: measuredMs, loadCountdownConfiguredMs: configuredMs, maxMs: max };

    // 5) Return trip ONLINE -> EBOOT from OPFS
    const retIdx = join.logs.length;
    await join.page.evaluate(() => window.Module?.fceExitspawn?.("f1ce", []) || document.getElementById("ov-menu")?.click());
    const offlineCompileLine = await join.waitLog(/\[perf\] wasm (?:opfs|http) (?:hit|stream) .* compiled in (\d+) ms/, 45_000, "offline_warm_compile", retIdx);
    const offlineCompileMs = +( /compiled in (\d+) ms/.exec(offlineCompileLine)?.[1] || -1 );
    assert.ok(offlineCompileMs >= 0 && offlineCompileMs < FLOORS.warm_compile_ms_max, `unexpected offline warm compile ms: ${offlineCompileMs}`);

    assert.equal(host.errors.length, 0, `host pageerrors: ${host.errors.join("; ")}`);
    assert.equal(join.errors.length, 0, `join pageerrors: ${join.errors.join("; ")}`);
    const g2 = {
      ok: true,
      secs: +((Date.now() - t0) / 1000).toFixed(1),
      masterCircuitApplies: applyCount,
      onlineWarmCompileMs: onlineCompileMs,
      offlineWarmCompileMs: offlineCompileMs,
    };
    return { gate2: g2, gate3: g3 };
  } finally {
    if (simWs) try { simWs.close(); } catch (e) { console.warn("[simWs] close:", e.message); }
    await host.close();
    await join.close();
    fs.rmSync(joinProf, { recursive: true, force: true });
  }
}

const srv = await startServer();
try {
  console.log("[qa_mp_transitions] Gate 1: Rapid Practice track switching...");
  const g1 = await runGate1PracticeSwitch(srv.base);
  console.log("  PASS Gate 1:", JSON.stringify(g1));

  console.log("[qa_mp_transitions] Gate 2+3: Idle pre-warm + In-Progress GP queued join + Load countdown + Warm OPFS switch...");
  const { gate2: g2, gate3: g3 } = await runGate2QueuedInRaceAndWarmSwitch(srv.base);
  console.log("  PASS Gate 2:", JSON.stringify(g2));
  console.log("  PASS Gate 3:", JSON.stringify(g3));

  const out = { ok: true, gate1: g1, gate2: g2, gate3: g3 };
  fs.writeFileSync(path.join(OUT, "report.json"), JSON.stringify(out, null, 2) + "\n");
  console.log("[qa_mp_transitions] ALL PASSED:", JSON.stringify(out));
} finally {
  srv.proc.kill("SIGKILL");
}
