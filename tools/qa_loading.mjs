// Bounded, CDP-throttled loading & Weekend GP verifier (cold boot -> warm OPFS boot -> seeded Alonso Canada Weekend GP).
// Usage: node tools/qa_loading.mjs [local|https://url/] [outDir]
import { spawn } from "node:child_process";
import fs from "node:fs";
import net from "node:net";
import os from "node:os";
import path from "node:path";
import { launch, watch, sleep, qaState, qaConsole, driver } from "./_browser.mjs";

const freePort = () => new Promise((resolve, reject) => {
  const s = net.createServer();
  s.once("error", reject);
  s.listen(0, "127.0.0.1", () => { const p = s.address().port; s.close(() => resolve(p)); });
});

const HARD_TIMEOUT_MS = 165_000;
const [targetArg = "local", outDir = "qa-out/loading-audit"] = process.argv.slice(2);
fs.mkdirSync(outDir, { recursive: true });

let srv = null;
let browser = null;
const profileDir = fs.mkdtempSync(path.join(os.tmpdir(), "fce-loading-qa-"));

const cleanup = async (code) => {
  try { await browser?.close(); } catch (e) { console.error("[cleanup] browser:", e.message); }
  try { srv?.kill("SIGTERM"); } catch (e) { console.error("[cleanup] srv:", e.message); }
  try { fs.rmSync(profileDir, { recursive: true, force: true }); } catch (e) { console.error("[cleanup] rm:", e.message); }
  process.exit(code);
};

const hardTimer = setTimeout(() => {
  console.error(JSON.stringify({ ok: false, reason: "hard-timeout", timeoutMs: HARD_TIMEOUT_MS }));
  void cleanup(2);
}, HARD_TIMEOUT_MS);
hardTimer.unref();

const THROTTLE = {
  offline: false,
  latency: 80,
  downloadThroughput: 10 * 1024 * 1024,
  uploadThroughput: 5 * 1024 * 1024,
};

let exitCode = 1;
try {
  let baseUrl = targetArg;
  if (targetArg === "local") {
    const port = await freePort();
    let srvExited = null;
    srv = spawn("python3", ["web/serve.py", "build-wasm-web/site", String(port)], { stdio: ["ignore", "ignore", "pipe"] });
    let srvErr = "";
    srv.stderr.on("data", (d) => { srvErr += String(d); });
    srv.on("exit", (code) => { srvExited = code; });
    baseUrl = `http://127.0.0.1:${port}/`;
    for (let i = 0; i < 100; i++) {
      if (srvExited !== null) throw new Error(`serve.py exited ${srvExited}: ${srvErr.trim()}`);
      try { const r = await fetch(`${baseUrl}rooms`); if (r.ok) break; } catch (e) { if (i === 99) throw new Error(`serve.py not ready on :${port}: ${e.message}`); }
      await sleep(50);
    }
  }
  const qUrl = `${baseUrl.replace(/\/?$/, "/")}?F1CE_SKIP_INTRO=1&F1CE_LANGUAGE=english&F1CE_LUA_LOG=1&F1CE_QR_TRACK=canada&F1CE_AI_DRIVE=0`;

  browser = await launch([], { userDataDir: profileDir });
  const page = await browser.newPage();
  const cdp = await page.createCDPSession();
  await cdp.send("Network.enable");
  await cdp.send("Network.emulateNetworkConditions", THROTTLE);

  // 1. Cold boot (throttled 10 MB/s, 80 ms RTT)
  let coldFirstFrameMs = null;
  const coldLoaderMsgs = [];
  const coldReqUrls = [];
  const onColdReq = (req) => coldReqUrls.push(req.url());
  page.on("request", onColdReq);
  {
    const st = qaState();
    const t0 = Date.now();
    watch(page, (_, t) => {
      qaConsole(st, t, (r, x) => { if (!st.failure) st.failure = { reason: r, ...x }; });
      if (!coldFirstFrameMs && /\[perf\] t=\S+ fps=(\d+)/.test(t) && !/fps=0\b/.test(t)) {
        coldFirstFrameMs = Date.now() - t0;
      }
    }, (e) => { if (!st.failure) st.failure = { reason: "pageerror", line: e.message }; });
    const poller = setInterval(async () => {
      const ui = await page.evaluate(() => ({
        gone: document.getElementById("loader")?.classList.contains("gone"),
        msg: document.getElementById("load-msg")?.textContent || "",
        pct: document.getElementById("load-fill")?.style.width || "",
      })).catch((e) => { st.log.push(`poll: ${e.message}`); return null; });
      if (ui && !ui.gone && ui.msg && coldLoaderMsgs.at(-1)?.msg !== ui.msg) {
        coldLoaderMsgs.push({ t: Date.now() - t0, pct: ui.pct, msg: ui.msg });
      }
    }, 100);
    await page.goto(qUrl, { waitUntil: "domcontentloaded", timeout: 45_000 });
    for (let i = 0; i < 160 && !st.failure; i++) {
      const gone = await page.evaluate(() => document.getElementById("loader")?.classList.contains("gone")).catch((e) => {
        st.log.push(`loader: ${e.message}`);
        return false;
      });
      if (gone && coldFirstFrameMs) break;
      await sleep(250);
    }
    clearInterval(poller);
    await sleep(600);
    if (st.failure) throw new Error(`cold boot failed: ${JSON.stringify(st.failure)}`);
  }
  page.off("request", onColdReq);
  const bootOpfsCount = await page.evaluate(async () => {
    const d = await (await navigator.storage.getDirectory()).getDirectoryHandle("fce-boot-v1");
    let n = 0;
    for await (const _ of d.entries()) n++;
    return n;
  }).catch((e) => ({ error: e.message }));

  // 2. Warm reload + Pre-seeded Alonso Weekend Grand Prix Canada
  await page.goto("about:blank");
  await sleep(1000);

  const warmReqUrls = [];
  page.on("request", (req) => warmReqUrls.push(req.url()));

  const st = qaState();
  const pillMsgs = [];
  let warmFirstFrameMs = null;
  let bootProfilesOpened = false;
  const tWarm = Date.now();
  watch(page, (_, t) => {
    qaConsole(st, t, (r, x) => { if (!st.failure) st.failure = { reason: r, ...x }; });
    if (!warmFirstFrameMs && /\[perf\] t=\S+ fps=(\d+)/.test(t) && !/fps=0\b/.test(t)) {
      warmFirstFrameMs = Date.now() - tWarm;
    }
    if (/\[qa\] profiles_boot open|\[qa\] menu LoadProfile\|/.test(t)) bootProfilesOpened = true;
  }, (e) => { if (!st.failure) st.failure = { reason: "pageerror", line: e.message }; });

  const drv = driver(page, st, { outDir, name: "loading", stuckS: 50 });
  const pillPoller = setInterval(async () => {
    const ui = await page.evaluate(() => ({
      on: document.getElementById("io-pill")?.classList.contains("on") || false,
      text: document.getElementById("io-text")?.textContent || "",
    })).catch((e) => { st.log.push(`pill: ${e.message}`); return null; });
    if (ui?.on && ui.text && pillMsgs.at(-1)?.text !== ui.text) {
      pillMsgs.push({ t: Date.now() - tWarm, text: ui.text });
    }
  }, 150);

  await page.goto(qUrl, { waitUntil: "domcontentloaded", timeout: 45_000 });
  for (let i = 0; i < 160 && !st.failure; i++) {
    const gone = await page.evaluate(() => document.getElementById("loader")?.classList.contains("gone")).catch((e) => {
      st.log.push(`warm-loader: ${e.message}`);
      return false;
    });
    if (gone && warmFirstFrameMs) break;
    await sleep(250);
  }
  await sleep(1200);
  await drv.press("Enter");
  for (let i = 0; i < 40 && !st.failure; i++) {
    if (drv.offers()?.items.includes("SinglePlayer")) break;
    if (bootProfilesOpened) {
      await sleep(700);
      await drv.press("Enter");
      bootProfilesOpened = false;
    } else if (drv.offers()?.items.includes("CreateProfile")) {
      await drv.pick("CreateProfile", 20);
      await drv.pick("MSC_CRE", 20);
    } else {
      await drv.quiet();
      if (!drv.offers()?.items.includes("SinglePlayer")) await drv.press("z");
    }
    await sleep(400);
  }
  if (!drv.offers()?.items.includes("SinglePlayer")) {
    throw new Error(`failed to reach MainMenu: ${JSON.stringify(drv.offers())}`);
  }
  if (!(await drv.pick("SinglePlayer", 25))) throw new Error("SinglePlayer pick failed");
  if (!(await drv.pick("RaceWeekend", 25))) throw new Error("RaceWeekend pick failed");

  const tWgp0 = Date.now();
  while (Date.now() - tWgp0 < 55_000 && !st.failure) {
    const cur = drv.offers();
    if (cur?.items.includes("MEN_GPW_WS")) break;
    await drv.quiet();
    if (!drv.offers()?.items.includes("MEN_GPW_WS")) await drv.press("z");
    await sleep(400);
  }
  if (!drv.offers()?.items.includes("MEN_GPW_WS")) {
    throw new Error(`failed to reach MEN_GPW_WS: ${JSON.stringify(drv.offers())}`);
  }
  if (!(await drv.pick("MEN_GPW_SE", 25))) throw new Error("MEN_GPW_SE pick failed");
  for (let i = 0; i < 60 && st.driveN === 0 && !st.failure; i++) {
    await drv.quiet();
    if (st.driveN === 0) await drv.press("z");
    await sleep(300);
  }
  const canadaTotalMs = Date.now() - tWgp0;
  if (st.driveN === 0) throw new Error(`never reached track drive: ${JSON.stringify(st.failure || drv.offers())}`);

  await sleep(2500);
  await drv.shoot(`${outDir}/weekend_gp_canada_seeded.png`);
  await sleep(1500);
  clearInterval(pillPoller);
  clearInterval(drv.sample);

  const pillIdleHidden = await page.evaluate(() => !document.getElementById("io-pill")?.classList.contains("on"));
  const beforeLogIdx = st.log.length;
  const pillShownDuringBurst = await page.evaluate(() => {
    window.fceOnIoStatus?.({ active: 1, netBytes: 1e12, opfsBytes: 0, burstNetBytes: 4096, burstOpfsBytes: 0, kind: "qa-timer" });
    const shown = !!document.getElementById("io-pill")?.classList.contains("on");
    window.fceOnIoStatus?.({ active: 0, netBytes: 1e12, opfsBytes: 0, burstNetBytes: 0, burstOpfsBytes: 0, kind: "qa-timer" });
    return shown;
  });
  await sleep(1500);
  const pillAutoHidUnderFrames = await page.evaluate(() => !document.getElementById("io-pill")?.classList.contains("on"));
  const livePerfDuringPillCheck = st.log.slice(beforeLogIdx).some((l) => /\[perf\] t=\S+ fps=[1-9]\d*/.test(l));
  const fileLog = await page.evaluate(() => (window.Module?.fceLogTail ? window.Module.fceLogTail(2 << 20) : ""));
  const combinedLog = st.log.join("\n") + "\n" + fileLog;

  const luaGcMatches = [...combinedLog.matchAll(/lua_gc=(\d+) KB/g)].map((m) => Number(m[1]));
  const maxLuaGcKb = luaGcMatches.length ? Math.max(...luaGcMatches) : null;
  const coMatch = /ClassOverviewBorder\.lua.*lua_gc=(\d+) KB/.exec(combinedLog);
  const classOverviewGcKb = coMatch ? Number(coMatch[1]) : null;
  const hasClassOverviewBorder = /ClassOverviewBorder\.lua.*status 0/.test(combinedLog);
  const oomHits = (combinedLog.match(/not enough memory/gi) || []).length;
  const luaErrHits = (combinedLog.match(/Lua patch failed|unprotected Lua error/gi) || []).length;
  const fatalHits = (combinedLog.match(/FATAL:|sys_prx_exitspawn_with_level/gi) || []).length;
  const warmEbootHttpCount = warmReqUrls.filter((u) => /\/EBOOT\.BIN(?:$|\?)/.test(u)).length;
  const coldEbootHttpCount = coldReqUrls.filter((u) => /\/EBOOT\.BIN(?:$|\?)/.test(u)).length;

  const ok =
    !st.failure &&
    coldFirstFrameMs !== null &&
    warmFirstFrameMs !== null &&
    bootOpfsCount >= 2 &&
    warmEbootHttpCount === 0 &&
    hasClassOverviewBorder &&
    maxLuaGcKb !== null &&
    maxLuaGcKb < 2560 &&
    oomHits === 0 &&
    luaErrHits === 0 &&
    fatalHits === 0 &&
    pillMsgs.length > 0 &&
    pillIdleHidden === true &&
    pillShownDuringBurst === true &&
    pillAutoHidUnderFrames === true &&
    livePerfDuringPillCheck === true;

  const report = {
    ok,
    throttle: THROTTLE,
    coldFirstFrameMs,
    warmFirstFrameMs,
    bootSpeedupPct: coldFirstFrameMs ? +(((coldFirstFrameMs - warmFirstFrameMs) / coldFirstFrameMs) * 100).toFixed(1) : 0,
    coldEbootHttpCount,
    warmEbootHttpCount,
    bootOpfsCount,
    coldLoaderMsgs: coldLoaderMsgs.slice(0, 6),
    canadaTotalMs,
    hasClassOverviewBorder,
    classOverviewGcKb,
    maxLuaGcKb,
    oomHits,
    luaErrHits,
    fatalHits,
    pillEvents: pillMsgs.length,
    pillSample: pillMsgs.slice(0, 5),
    pillIdleHidden,
    pillShownDuringBurst,
    pillAutoHidUnderFrames,
    livePerfDuringPillCheck,
    screenshot: `${outDir}/weekend_gp_canada_seeded.png`,
    failure: st.failure,
  };
  fs.writeFileSync(`${outDir}/report.json`, JSON.stringify(report, null, 2));
  console.log(JSON.stringify(report));
  exitCode = ok ? 0 : 1;
} catch (err) {
  console.error(JSON.stringify({ ok: false, error: err.message || String(err) }));
  exitCode = 1;
} finally {
  clearTimeout(hardTimer);
  await cleanup(exitCode);
}
