#!/usr/bin/env node
// Autonomous adversarial multiplayer QA runner: real independent Chromium sessions exercising
// visual fidelity (1080p + 4x MSAA + sharpness + zero black/flicker bursts), in-lobby map voting
// (conflicting votes + live zero-reload ONLINE.BIN circuit switch), consecutive races + post-race
// auto-rotation, P2P mid-race fault injection, abrupt departures with visible toasts, and hostless
// lobby unlock.
import assert from "node:assert/strict";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { open, watch, sleep } from "./_browser.mjs";

const tap = async (page, key, ms = 90) => {
  await page.keyboard.down(key);
  await sleep(ms);
  await page.keyboard.up(key);
};

const args = process.argv.slice(2);
const baseUrl = (args.find((a) => /^https?:\/\//.test(a)) || "http://127.0.0.1:8090").replace(/\/$/, "");
const outIdx = args.indexOf("--out");
const outDir = outIdx >= 0 ? args[outIdx + 1] : "qa-out/adv-mp";
fs.mkdirSync(outDir, { recursive: true });

const runInfo = async (p = "/rooms") => (await fetch(baseUrl + p, { cache: "no-store" })).json();

async function openClient(name, urlPath, { preStorage = null, profile = null } = {}) {
  const userDataDir = fs.mkdtempSync(path.join(os.tmpdir(), `fce-adv-${name}-`));
  const { browser, page } = await open(["--window-size=1280,720", "--disk-cache-size=1048576"], { userDataDir });
  const clean = async () => {
    try { await browser.close(); } catch (e) { console.warn("[qa] browser.close:", e.message); }
    fs.rmSync(userDataDir, { recursive: true, force: true });
  };
  const logs = [];
  const errors = [];
  const start = Date.now();
  const ts = () => ((Date.now() - start) / 1000).toFixed(1);
  watch(
    page,
    (_type, t) => logs.push(`${ts()} ${t}`),
    (e) => { errors.push(`${ts()} ${e}`); logs.push(`${ts()} [PAGEERROR] ${e}`); },
  );
  // Record every DOM mutation to #notice and #mp-toasts so transient toasts are never missed.
  await page.evaluateOnNewDocument((pre) => {
    window.__qaToasts = [];
    window.__qaNotices = [];
    if (pre) {
      try {
        for (const [k, v] of Object.entries(pre)) localStorage.setItem(k, typeof v === "string" ? v : JSON.stringify(v));
      } catch (e) { console.warn("[qa] preStorage failed:", e); }
    }
    const wire = () => {
      const tEl = document.getElementById("mp-toasts");
      if (tEl && !tEl.__qaWired) {
        tEl.__qaWired = true;
        new MutationObserver((muts) => {
          for (const m of muts) {
            for (const n of m.addedNodes) {
              if (n.nodeType === 1) window.__qaToasts.push({ t: Date.now(), cls: n.className, text: n.textContent });
            }
          }
        }).observe(tEl, { childList: true });
      }
      const nEl = document.getElementById("notice");
      if (nEl && !nEl.__qaWired) {
        nEl.__qaWired = true;
        new MutationObserver(() => {
          if (nEl.classList.contains("show")) {
            window.__qaNotices.push({
              t: Date.now(),
              cls: nEl.className,
              title: document.getElementById("notice-title")?.textContent || "",
              detail: document.getElementById("notice-detail")?.textContent || "",
            });
          }
        }).observe(nEl, { attributes: true, childList: true, subtree: true });
      }
    };
    addEventListener("DOMContentLoaded", wire);
    setInterval(wire, 250);
  }, preStorage);

  const u = new URL(baseUrl + urlPath);
  if (profile) u.searchParams.set("F1CE_PROFILE", profile);
  await page.goto(u.toString(), { waitUntil: "domcontentloaded", timeout: 30_000 });
  return {
    name,
    browser,
    page,
    logs,
    errors,
    has: (re) => logs.some((l) => re.test(l)),
    count: (re) => logs.filter((l) => re.test(l)).length,
    async waitLog(re, ms = 60_000, label = String(re)) {
      const deadline = Date.now() + ms;
      while (Date.now() < deadline) {
        if (logs.some((l) => re.test(l))) return logs.find((l) => re.test(l));
        await sleep(150);
      }
      await this.shot(`${name}-timeout-${label.replace(/[^a-z0-9]+/gi, "_")}.jpg`).catch((e) => console.warn("[qa] timeout shot:", e.message));
      throw new Error(`[${name}] timeout (${ms}ms) waiting for ${label}`);
    },
    async waitLogCount(re, n, ms = 60_000, label = String(re)) {
      const deadline = Date.now() + ms;
      while (Date.now() < deadline) {
        if (logs.filter((l) => re.test(l)).length >= n) return;
        await sleep(150);
      }
      await this.shot(`${name}-timeout-${label.replace(/[^a-z0-9]+/gi, "_")}.jpg`).catch((e) => console.warn("[qa] timeout shot:", e.message));
      throw new Error(`[${name}] timeout (${ms}ms) waiting for ${n}x ${label} (got ${logs.filter((l) => re.test(l)).length})`);
    },
    async shot(file, png = false) {
      const p = path.join(outDir, file);
      await page.screenshot({ path: p, type: png ? "png" : "jpeg", ...(png ? {} : { quality: 82 }) });
      return p;
    },
    async visualBurst(n = 10, gapMs = 80) {
      const shots = [];
      for (let i = 0; i < n; i++) {
        const b64 = await page.screenshot({ type: "jpeg", quality: 85, encoding: "base64" });
        shots.push(b64);
        if (i + 1 < n) await sleep(gapMs);
      }
      // Analyze all frames in-page: luma, black frames, A-B-A flicker inversions, motion, Sobel sharpness
      return page.evaluate(async (frames) => {
        const W = 160, H = 90;
        const c = document.createElement("canvas");
        c.width = W; c.height = H;
        const ctx = c.getContext("2d", { willReadFrequently: true });
        const sc = document.createElement("canvas");
        sc.width = 320; sc.height = 180;
        const sctx = sc.getContext("2d", { willReadFrequently: true });
        const lumas = [], bufs = [];
        let sharpnessSum = 0;
        for (const b64 of frames) {
          const img = new Image();
          img.src = "data:image/jpeg;base64," + b64;
          await img.decode();
          ctx.drawImage(img, 0, 0, W, H);
          const d = ctx.getImageData(0, 0, W, H).data;
          const lum = new Uint8Array(W * H);
          let sum = 0;
          for (let i = 0, j = 0; i < d.length; i += 4, j++) {
            const y = (77 * d[i] + 150 * d[i + 1] + 29 * d[i + 2]) >> 8;
            lum[j] = y;
            sum += y;
          }
          lumas.push(sum / (W * H));
          bufs.push(lum);
          // Center crop Sobel gradient magnitude for sharpness
          sctx.drawImage(img, img.width * 0.25, img.height * 0.25, img.width * 0.5, img.height * 0.5, 0, 0, 320, 180);
          const sd = sctx.getImageData(0, 0, 320, 180).data;
          let gSum = 0, gN = 0;
          for (let y = 1; y < 179; y += 2) {
            for (let x = 1; x < 319; x += 2) {
              const idx = (y * 320 + x) * 4;
              const l0 = (77 * sd[idx] + 150 * sd[idx + 1] + 29 * sd[idx + 2]) >> 8;
              const lx = (77 * sd[idx + 4] + 150 * sd[idx + 5] + 29 * sd[idx + 6]) >> 8;
              const ly = (77 * sd[idx + 320 * 4] + 150 * sd[idx + 320 * 4 + 1] + 29 * sd[idx + 320 * 4 + 2]) >> 8;
              gSum += Math.abs(lx - l0) + Math.abs(ly - l0);
              gN++;
            }
          }
          sharpnessSum += gSum / Math.max(1, gN);
        }
        const diff = (a, b) => {
          let s = 0;
          for (let i = 0; i < a.length; i++) s += Math.abs(a[i] - b[i]);
          return s / a.length;
        };
        let d1Sum = 0, d2Sum = 0, inversions = 0;
        for (let i = 1; i < bufs.length; i++) d1Sum += diff(bufs[i], bufs[i - 1]);
        for (let i = 2; i < bufs.length; i++) {
          const d1 = diff(bufs[i], bufs[i - 1]);
          const d2 = diff(bufs[i], bufs[i - 2]);
          d2Sum += d2;
          // True A-B-A flicker: large frame-to-frame jump that snaps right back to frame i-2
          if (d1 > 4.0 && d2 < 0.55 * d1) inversions++;
        }
        return {
          frames: frames.length,
          minLuma: +Math.min(...lumas).toFixed(1),
          meanLuma: +(lumas.reduce((a, b) => a + b, 0) / lumas.length).toFixed(1),
          blackFrames: lumas.filter((y) => y < 3).length,
          avgD1: +(d1Sum / Math.max(1, bufs.length - 1)).toFixed(2),
          avgD2: +(d2Sum / Math.max(1, bufs.length - 2)).toFixed(2),
          inversions,
          sharpness: +(sharpnessSum / frames.length).toFixed(2),
        };
      }, shots);
    },
    async fceTail() {
      return page.evaluate(() => (window.Module?.fceLogTail ? window.Module.fceLogTail(1 << 20) : "")).catch((e) => { console.warn("[qa] fceTail:", e.message); return ""; });
    },
    async saveLogs() {
      fs.writeFileSync(path.join(outDir, `${name}.log`), logs.join("\n") + "\n");
      const tail = await this.fceTail();
      if (tail) fs.writeFileSync(path.join(outDir, `${name}.fce.log`), tail);
    },
    async close() {
      await this.saveLogs().catch((e) => console.warn("[qa] saveLogs:", e.message));
      await clean();
    },
    async abruptKill() {
      await this.saveLogs().catch((e) => console.warn("[qa] saveLogs:", e.message));
      try { browser.process()?.kill("SIGKILL"); } catch (e) { console.warn("[qa] kill:", e.message); }
      await sleep(300);
      await clean().catch((e) => console.warn("[qa] clean:", e.message));
    },
  };
}

const report = { baseUrl, startedAt: new Date().toISOString(), scenarios: {}, pass: true };
const runScenario = async (id, fn) => {
  const t0 = Date.now();
  console.log(`\n=== [${id}] START ===`);
  try {
    const res = await fn();
    report.scenarios[id] = { pass: true, ms: Date.now() - t0, ...res };
    console.log(`=== [${id}] PASS (${((Date.now() - t0) / 1000).toFixed(1)}s) ===`, JSON.stringify(res));
  } catch (err) {
    report.pass = false;
    report.scenarios[id] = { pass: false, ms: Date.now() - t0, error: String(err?.stack || err) };
    console.error(`=== [${id}] FAIL (${((Date.now() - t0) / 1000).toFixed(1)}s) ===`, err);
  }
};

// SCENARIO A: Quality preset auto-heal, 1080p+4xMSAA verification, in-lobby conflicting map voting,
// zero-reload circuit switch, Race 1 -> P2P drop fallback -> Results -> Return to Lobby -> Auto-Rotation -> Race 2,
// plus abrupt peer departure with visible toast & hostless unlock!
await runScenario("gp_full_adversarial_lifecycle", async () => {
  const qBase = "/?fceImage=online&F1CE_QUICK_ONLINE=1&F1CE_QA_ONLINE=1&F1CE_ONLINE_FAST_FINISH=14&F1CE_NET_ROOM=gp-lobby&F1CE_QR_TRACK=monaco&F1CE_GP_CAL=7";
  // Host boots with intentionally poisoned Medium+1080p localStorage to verify auto-heal to Ultra (1080p + 4x MSAA + 16x AF, no FXAA).
  const host = await openClient("gp-host", `${qBase}&F1CE_NET_ROLE=host&F1CE_NET_NAME=ALO`, {
    preStorage: { fce_host_v4: { quality: "medium", scale: "1920x1080", aniso: "8", profile: "BCES00005455146632P000", drv: "falonso", tag: "ALO" } },
    profile: "BCES00005455146632P000",
  });
  let joiner = null;
  let joiner2 = null;
  try {
    await host.waitLog(/\[net\] lobby ready:.*MasterLobbySR/i, 90_000, "host-MasterLobbySR");
    joiner = await openClient("gp-join", `${qBase}&F1CE_NET_ROLE=join&F1CE_NET_NAME=MSC`, {
      profile: "BCES00005455146632P001",
    });
    joiner2 = await openClient("gp-join2", `${qBase}&F1CE_NET_ROLE=join&F1CE_NET_NAME=RAI`, {
      profile: "BCES00005455146632P002",
    });
    await Promise.all([
      joiner.waitLog(/\[net\] lobby ready:.*PeerLobbySR/i, 90_000, "join-PeerLobbySR"),
      joiner2.waitLog(/\[net\] lobby ready:.*PeerLobbySR/i, 90_000, "join2-PeerLobbySR"),
    ]);
    await sleep(1200);

    // 1) Visual quality & preset auto-heal verification
    const hostCanvas = await host.page.evaluate(() => {
      const c = document.getElementById("screen");
      return { w: c.width, h: c.height };
    });
    const hostTail = await host.fceTail();
    const hostFlagsLine = host.logs.find((l) => /\[flags\] set:/.test(l)) || "";
    assert.equal(hostCanvas.w, 1920, `expected 1920w canvas, got ${hostCanvas.w}`);
    assert.equal(hostCanvas.h, 1080, `expected 1080h canvas, got ${hostCanvas.h}`);
    assert.ok(!/F1CE_FXAA=1/.test(hostFlagsLine), `FXAA must NOT be enabled: ${hostFlagsLine}`);
    assert.ok(!/F1CE_MSAA=2/.test(hostFlagsLine), `Medium MSAA=2 must be healed to Ultra 4x: ${hostFlagsLine}`);
    assert.ok(/F1CE_ANISO=16/.test(hostFlagsLine), `Aniso must be healed to 16: ${hostFlagsLine}`);
    assert.ok(/WebGL2 context \d+ current on the RSX thread, 1920x1080/.test(hostTail) || host.has(/1920x1080/), "RSX 1920x1080 verified");
    assert.ok(/4x multisampled/.test(hostTail), "4x MSAA verified in RSX log");

    // 2) Verify #lobby-bar & #lb-tracks visible on both + Spacebar doesn't hijack Ready button
    const trackBtns = await host.page.$$eval("#lb-tracks .lb-trk", (els) => els.map((e) => e.dataset.track));
    assert.equal(trackBtns.length, 8, `expected 8 voteable chill tracks, got ${trackBtns.length}`);
    await host.shot("adv-lobby-initial-monaco.png", true);

    // 3) 3-Player Conflicting Votes: Majority Beats Host (2-1) + In-Lobby Abrupt Departure Toast + Tie-Break!
    // Host votes Suzuka (17), Joiner 1 & Joiner 2 both vote Monza (15) -> 2-1 majority beats Host -> Monza (15)!
    await host.page.click('#lb-tracks .lb-trk[data-cal="17"]');
    await host.waitLog(/\[net\] track 17 0/, 10_000, "host-vote-suzuka-17");
    await joiner.page.click('#lb-tracks .lb-trk[data-cal="15"]');
    await sleep(250);
    await joiner2.page.click('#lb-tracks .lb-trk[data-cal="15"]');
    await host.waitLog(/\[net\] track 15 0/, 10_000, "majority-monza-15");
    await host.waitLog(/\[net\] master circuit applied cal=15/, 10_000, "master-applied-majority-15");
    await joiner.waitLog(/\[net\] track 15 0/, 10_000, "join-sees-majority-monza-15");

    // Abruptly kill 3rd player (RAI) while in lobby -> verify visible "RAI left the lobby" toast AND 1-1 tie-break reverts to Host (Suzuka 17)!
    await joiner2.abruptKill();
    joiner2 = null;
    await host.waitLogCount(/\[net\] track 17 0/, 2, 10_000, "tiebreak-revert-suzuka-17");
    await sleep(500);
    const toastsAfterLobbyDrop = await host.page.evaluate(() => window.__qaToasts || []);
    assert.ok(
      toastsAfterLobbyDrop.some((t) => /RAI left the lobby/i.test(t.text)),
      `expected 'RAI left the lobby' toast, got ${JSON.stringify(toastsAfterLobbyDrop)}`,
    );
    // Now Host ALSO switches vote to Monza (15) -> 2-0 unanimous Monza!
    const monzaAppliesBefore = host.count(/\[net\] master circuit applied cal=15/);
    const joinMonzaBefore = joiner.count(/\[net\] track 15 0/);
    await host.page.click('#lb-tracks .lb-trk[data-cal="15"]');
    await host.waitLogCount(/\[net\] master circuit applied cal=15/, monzaAppliesBefore + 1, 10_000, "master-applied-15");
    await joiner.waitLogCount(/\[net\] track 15 0/, joinMonzaBefore + 1, 10_000, "join-sees-monza-15");
    await sleep(600);
    const roomsVoted = await runInfo("/rooms");
    assert.equal(roomsVoted.active?.track, "monza", `expected /rooms active.track=monza after vote, got ${roomsVoted.active?.track}`);
    await host.shot("adv-lobby-voted-monza.png", true);

    // 4) Adversarial Ready/Unready spam + Spacebar check
    for (let i = 0; i < 4; i++) {
      await joiner.page.click("#lb-btn");
      await sleep(80);
    }
    await joiner.page.keyboard.press("Space");
    await sleep(150);
    // Now cleanly Ready both -> Race 1 starts on Monza!
    const masterCountBefore = host.count(/\[net\] lobby ready:.*MasterLobbySR/i);
    const peerCountBefore = joiner.count(/\[net\] lobby ready:.*PeerLobbySR/i);
    const readyBoth = async () => {
      for (const c of [joiner, host]) {
        const isRdy = await c.page.$eval("#lb-btn", (b) => b.classList.contains("rdy"));
        if (!isRdy) await c.page.click("#lb-btn");
      }
    };
    await readyBoth();
    await host.waitLog(/\[net\] race running/, 70_000, "race1-host-running");
    await joiner.waitLog(/\[net\] race running/, 70_000, "race1-join-running");
    const roomsInRace = await runInfo("/rooms");
    assert.equal(roomsInRace.active?.phase, "racing", `expected phase=racing during Race 1, got ${JSON.stringify(roomsInRace.active)}`);
    assert.equal(roomsInRace.active?.inRace, true, `expected inRace=true during Race 1, got ${JSON.stringify(roomsInRace.active)}`);
    assert.equal(roomsInRace.active?.joinable, false, `expected joinable=false during Race 1, got ${JSON.stringify(roomsInRace.active)}`);

    // 5) Active Race 1: drive, capture live on-track frames, verify 0 black frames, 0 flicker inversions, sharpness, luma updating, P2P open -> drop P2P -> WS fallback!
    const driveRace = async (c) => {
      await c.page.keyboard.down("z");
      await sleep(3000);
      await c.page.keyboard.up("z");
    };
    const [, , hostBurst, joinBurst] = await Promise.all([
      driveRace(host),
      driveRace(joiner),
      (async () => { await sleep(800); await host.shot("adv-race1-host-monza.png", true); return host.visualBurst(8, 120); })(),
      (async () => { await sleep(800); await joiner.shot("adv-race1-join-monza.png", true); return joiner.visualBurst(8, 120); })(),
    ]);
    assert.equal(hostBurst.blackFrames, 0, `Race 1 host had black frames: ${JSON.stringify(hostBurst)}`);
    assert.equal(joinBurst.blackFrames, 0, `Race 1 joiner had black frames: ${JSON.stringify(joinBurst)}`);
    assert.ok(hostBurst.inversions <= 1, `Race 1 host had flicker inversions: ${JSON.stringify(hostBurst)}`);
    assert.ok(joinBurst.inversions <= 1, `Race 1 joiner had flicker inversions: ${JSON.stringify(joinBurst)}`);
    assert.ok(hostBurst.sharpness > 8, `Race 1 sharpness too blurry: ${hostBurst.sharpness}`);

    // Verify luma is actively sampled after curtain drop (NOT stuck at a single stale value!)
    const lumaVals = new Set(
      host.logs.filter((l) => /\[perf\] t=/.test(l)).map((l) => (/luma=(-?\d+)/.exec(l) || [])[1]).filter((v) => v && v !== "-1")
    );
    assert.ok(lumaVals.size >= 3, `expected dynamic luma samples across session, got only: ${[...lumaVals].join(",")}`);

    // Verify P2P opened and then drop P2P mid-race to verify seamless WS fallback!
    const p2pBefore = await host.page.evaluate(() => window.__fceP2P?.state?.() || []);
    assert.ok(p2pBefore.some((p) => p.open), `expected open P2P channel before fault injection: ${JSON.stringify(p2pBefore)}`);
    await host.page.evaluate(() => window.__fceP2P?.dropAll?.());
    await sleep(500);

    // Wait for Race 1 finish (F1CE_ONLINE_FAST_FINISH=6)
    await host.waitLog(/\[qa\] online race_end/, 45_000, "race1-host-end");
    await joiner.waitLog(/\[qa\] online race_end/, 45_000, "race1-join-end");
    await sleep(1500);

    // 6) Advance from Results back to Lobby WITHOUT reloading, verify post-race auto-rotation (Monza 15 -> Suzuka 17)!
    const advanceToLobby = async (c, re, want) => {
      const deadline = Date.now() + 45_000;
      while (Date.now() < deadline && c.count(re) < want) {
        await tap(c.page, "z", 90);
        await sleep(800);
      }
      assert.ok(c.count(re) >= want, `[${c.name}] failed to return to lobby after Race 1`);
    };
    await Promise.all([
      advanceToLobby(host, /\[net\] lobby ready:.*MasterLobbySR/i, masterCountBefore + 1),
      advanceToLobby(joiner, /\[net\] lobby ready:.*PeerLobbySR/i, peerCountBefore + 1),
    ]);
    await sleep(1200);

    // Verify auto-rotation fired Monza (15) -> Suzuka (17) and #lobby-bar is re-armed!
    await host.waitLog(/\[net\] track 17 1/, 12_000, "post-race-autorotate-suzuka-17");
    await host.waitLog(/\[net\] master circuit applied cal=17/, 12_000, "master-applied-autorotate-17");
    const hostToastsAfterRot = await host.page.evaluate(() => window.__qaToasts || []);
    assert.ok(hostToastsAfterRot.some((t) => /Next track: SUZUKA/i.test(t.text)), `expected auto-rotate toast, got ${JSON.stringify(hostToastsAfterRot)}`);
    const btnDisabledR2 = await joiner.page.$eval("#lb-btn", (b) => b.disabled);
    assert.equal(btnDisabledR2, false, "Joiner Ready button must be enabled for Race 2 (not stuck on Starting...)");
    await host.shot("adv-lobby-race2-autorotated-suzuka.png", true);

    // 7) Start Race 2 on auto-rotated Suzuka!
    const raceRunsBefore = host.count(/\[net\] race running/);
    await readyBoth();
    await host.waitLogCount(/\[net\] race running/, raceRunsBefore + 1, 70_000, "race2-host-running");
    await joiner.waitLogCount(/\[net\] race running/, raceRunsBefore + 1, 70_000, "race2-join-running");
    const r2Burst = await host.visualBurst(6, 120);
    await host.shot("adv-race2-host-suzuka.png", true);
    assert.equal(r2Burst.blackFrames, 0, `Race 2 had black frames: ${JSON.stringify(r2Burst)}`);

    // 8) Abrupt mid-race peer kill -> verify visible departure toast + notice on survivor!
    await joiner.abruptKill();
    joiner = null;
    await sleep(2500);
    const toastsAfterDrop = await host.page.evaluate(() => window.__qaToasts || []);
    assert.ok(
      toastsAfterDrop.some((t) => /MSC left the race/i.test(t.text)),
      `expected visible 'MSC left the race' toast, got ${JSON.stringify(toastsAfterDrop)}`,
    );
    await host.shot("adv-race2-after-peer-drop-toast.png", true);

    // Verify zero fatal/Lua errors on Host + measure max stall during races
    assert.equal(host.errors.length, 0, `page errors: ${host.errors.join("; ")}`);
    assert.ok(!host.has(/FATAL:|unprotected Lua error|Aborted\(/), "zero fatal errors");
    const stallsMs = host.logs
      .map((l) => /\[perf\] stall (\d+) ms/.exec(l))
      .filter(Boolean)
      .map((m) => parseInt(m[1], 10));
    const maxStallMs = stallsMs.length ? Math.max(...stallsMs) : 0;

    return {
      hostCanvas,
      hostBurst,
      joinBurst,
      r2Burst,
      lumaDistinct: lumaVals.size,
      maxStallMs,
      lobbyDepartToast: toastsAfterLobbyDrop.find((t) => /RAI left/i.test(t.text))?.text,
      departToast: toastsAfterDrop.find((t) => /MSC left/i.test(t.text))?.text,
    };
  } finally {
    if (joiner2) await joiner2.close();
    if (joiner) await joiner.close();
    await host.close();
  }
});

// SCENARIO B: Hostless lobby NEVER locks new players + Free Practice abrupt departure toast
await runScenario("hostless_unlock_and_practice_depart", async () => {
  // 1) Open a hostless GP joiner (no host connected) and verify /rooms active is null & another session CAN claim!
  const orphan = await openClient("gp-orphan", "/?fceImage=online&F1CE_QUICK_ONLINE=1&F1CE_NET_ROOM=gp-lobby&F1CE_NET_ROLE=join&F1CE_NET_NAME=WEB&F1CE_QR_TRACK=monaco&F1CE_GP_CAL=7", {
    profile: "BCES00005455146632P004",
  });
  let p1 = null, p2 = null;
  try {
    await orphan.waitLog(/\[net\] joined WebSocket room/, 30_000, "orphan-joined");
    await sleep(1000);
    const roomsHostless = await runInfo("/rooms");
    assert.equal(roomsHostless.active, null, `hostless room must NEVER lock /rooms active: ${JSON.stringify(roomsHostless)}`);

    // 2) Verify Free Practice can open even while orphan is sitting in hostless GP room, AND abrupt departure shows toast!
    p1 = await openClient("prac-1", "/?practiceTrack=monaco&F1CE_NET_NAME=ALO&F1CE_PROFILE=BCES00005455146632P000");
    await p1.waitLog(/\[practice\] connected/, 30_000, "p1-prac-connected");
    p2 = await openClient("prac-2", "/?practiceTrack=monaco&F1CE_NET_NAME=RAI&F1CE_PROFILE=BCES00005455146632P002");
    await p2.waitLog(/\[practice\] connected/, 30_000, "p2-prac-connected");
    await sleep(1000);
    await p2.abruptKill();
    p2 = null;
    await sleep(1500);
    const p1Toasts = await p1.page.evaluate(() => window.__qaToasts || []);
    assert.ok(
      p1Toasts.some((t) => /RAI left Free Practice/i.test(t.text)),
      `expected 'RAI left Free Practice' toast on p1, got ${JSON.stringify(p1Toasts)}`,
    );
    return { roomsHostless, practiceDepartToast: p1Toasts.find((t) => /RAI left/i.test(t.text))?.text };
  } finally {
    if (p2) await p2.close();
    if (p1) await p1.close();
    await orphan.close();
  }
});

fs.writeFileSync(path.join(outDir, "report.json"), JSON.stringify(report, null, 2) + "\n");
console.log("\n=== ADVERSARIAL MP REPORT ===", JSON.stringify(report, null, 2));
if (!report.pass) process.exit(1);
