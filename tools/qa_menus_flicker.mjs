// tools/qa_menus_flicker.mjs — menu-by-menu flicker and frame-inversion audit of one browser build.
//   node tools/qa_menus_flicker.mjs <url> [outDir=qa-out/menu-audit]
//   env TICKER_FRAC (default 0.12): bottom share of the screen cut from the right-half metrics (the news ticker; assumed, not measured)
// Loads the first seeded profile and walks the front end: BootProfile -> MainMenu -> SinglePlayer -> QuickRace -> back ->
// RaceWeekend -> back -> Options -> back -> Multiplayer. On each menu it settles, then takes a 20-frame burst of page
// screenshots. Frames are decoded in the page itself, so the compositor's frame is measured whatever preserveDrawingBuffer
// says, and nothing needs a WebGL readback.
// Pacing: the burst aims at 33 ms, but one screenshot takes longer, so the real gap is reported as gapMsMean and every
// metric is per captured frame, not per vsync.
// Metrics (luma 0-255, full frame and right half above the ticker), per burst:
//   avgD1 = mean_i mean|f[i]-f[i-1]|     avgD2 = mean_i mean|f[i]-f[i-2]|
//   inversions = frames with d2 < 0.7*d1 and d1 > 1.5  (the frame matches the one two back, not the one before)
//   blackFrames = frames with mean luma < 3
//   transitionMs = from the navigation key to the second calm sample (mean|diff| < 1); settled=false at the 2.5 s cap
// Output: <outDir>/NN-<menu>.png (last burst frame per menu), <outDir>/sp-1..6.png (six consecutive SinglePlayer frames),
// <outDir>/report.json. Stdout: a markdown table, then the same report as one JSON line. Exit 0 only when all 7 menus were
// reached with no page error, Lua error or crash line.
import fs from "fs";
import os from "os";
import path from "path";
import { launch, watch, sleep, qaState, qaConsole, driver } from "./_browser.mjs";

const [url, outDir = "qa-out/menu-audit"] = process.argv.slice(2);
if (!url) { console.error("usage: node tools/qa_menus_flicker.mjs <url> [outDir]"); process.exit(2); }
const BURST = 20, GAP_MS = 33, TICKER = +(process.env.TICKER_FRAC ?? 0.12), SETTLE_CAP_MS = 2500, BOOT_CAP_MS = 25000;
const MENUS_EXPECTED = 7;
fs.mkdirSync(outDir, { recursive: true });
const profileDir = fs.mkdtempSync(path.join(os.tmpdir(), "fce-menus-qa-"));
let T0 = Date.now();
const ms = () => Date.now() - T0;

const B = {};   // boot timestamps, ms since the navigation started
const report = { url, outDir, burst: { frames: BURST, paceMs: GAP_MS, tickerFrac: TICKER }, boot: B,
  http: { requests: 0, byStatus: {}, failed: [] }, consoleErrors: [], pageErrors: [], luaErrors: [], menus: [],
  notReached: null, issues: [], ok: false };
const st = qaState();
const issues = [];   // crash-shaped console lines; recorded, not fatal to the walk

const diff = (a, b) => { let s = 0; for (let i = 0; i < a.length; i++) s += Math.abs(a[i] - b[i]); return s / a.length; };
const mean = (a) => a.reduce((s, x) => s + x, 0) / a.length;
const slug = (s) => s.replace(/\W+/g, "_").toLowerCase();

// Decodes one PNG/JPEG inside the page: full frame at 160x90 and the right half above the ticker at 80 px wide.
// Self-contained (serialized by puppeteer): every input comes in as an argument.
const decode = (b64, mime, ticker) => new Promise((ok, bad) => {
  const img = new Image();
  img.onerror = () => bad(new Error("decode failed"));
  img.onload = () => {
    const w = img.naturalWidth, h = img.naturalHeight;
    const lum = (cv) => {
      const d = cv.getContext("2d").getImageData(0, 0, cv.width, cv.height).data, o = new Array(cv.width * cv.height);
      for (let i = 0, j = 0; i < d.length; i += 4, j++) o[j] = (77 * d[i] + 150 * d[i + 1] + 29 * d[i + 2]) >> 8;
      return o;
    };
    const full = document.createElement("canvas"); full.width = 160; full.height = 90;
    full.getContext("2d").drawImage(img, 0, 0, 160, 90);
    const hh = Math.round(h * (1 - ticker)), rw = w / 2;
    const right = document.createElement("canvas"); right.width = 80; right.height = Math.max(1, Math.round(80 * hh / rw));
    right.getContext("2d").drawImage(img, w / 2, 0, rw, hh, 0, 0, 80, right.height);
    ok({ full: lum(full), right: lum(right) });
  };
  img.src = `data:${mime};base64,${b64}`;
});

const metricsOf = (frames) => {
  const d1 = [], d2 = [];
  for (let i = 1; i < frames.length; i++) d1[i] = diff(frames[i], frames[i - 1]);
  for (let i = 2; i < frames.length; i++) d2[i] = diff(frames[i], frames[i - 2]);
  let inversions = 0;
  for (let i = 2; i < frames.length; i++) if (d2[i] < 0.7 * d1[i] && d1[i] > 1.5) inversions++;
  return { avgD1: +mean(d1.slice(1)).toFixed(2), avgD2: +mean(d2.slice(2)).toFixed(2), inversions,
           blackFrames: frames.filter((f) => mean(f) < 3).length };
};

let browser = null, exitCode = 1;
try {
  browser = await launch([], { userDataDir: profileDir });
  const page = await browser.newPage();
  const drv = driver(page, st, { outDir, name: "menus", stuckS: 60 });
  clearInterval(drv.sample);   // its 1 s picture sampler would contend with the bursts; this audit does not use it
  const has = (item) => () => !!drv.offers()?.items.includes(item);
  const waitFor = async (cond, capMs) => { for (const end = Date.now() + capMs; Date.now() < end; await sleep(150)) if (cond()) return true; return false; };

  // console: the game's screen script lines feed the driver; boot markers and Lua errors go to the report
  watch(page, (type, t) => {
    qaConsole(st, t, (reason, x) => issues.push({ reason, t: ms(), ...x }));
    if (B.tFirstFrame == null && /\[perf\] t=\S+ fps=[1-9]/.test(t)) B.tFirstFrame = ms();
    if (B.tBootProfiles == null && /\[qa\] profiles_boot open|\[qa\] menu LoadProfile\|/.test(t)) B.tBootProfiles = ms();
    if (/Lua patch failed|unprotected Lua error/i.test(t)) report.luaErrors.push(t.slice(0, 300));
    if (type === "error") report.consoleErrors.push(t.slice(0, 300));
  }, (e) => report.pageErrors.push(e.message.slice(0, 300)));
  page.on("request", () => { report.http.requests++; });
  page.on("response", (r) => { const k = String(r.status()); report.http.byStatus[k] = (report.http.byStatus[k] || 0) + 1; });
  page.on("requestfailed", (r) => report.http.failed.push({ url: r.url().slice(0, 160), error: r.failure()?.errorText ?? "?" }));

  // settle: sample a small JPEG until two consecutive calm samples (mean |diff| < 1 luma), at least 600 ms after the key
  const settle = async (tNav) => {
    let prev = null, calm = 0;
    for (;;) {
      const elapsed = Date.now() - tNav;
      if (elapsed >= SETTLE_CAP_MS) return { settled: false, transitionMs: elapsed };
      const buf = await page.screenshot({ type: "jpeg", quality: 50 });
      const { full } = await page.evaluate(decode, Buffer.from(buf).toString("base64"), "image/jpeg", TICKER);
      if (prev && Date.now() - tNav >= 600) {
        calm = diff(full, prev) < 1 ? calm + 1 : 0;
        if (calm >= 2) return { settled: true, transitionMs: Date.now() - tNav };
      }
      prev = full;
    }
  };

  // burst: 20 PNG screenshots paced at GAP_MS, decoded in the page; SinglePlayer keeps six consecutive frames on disk
  const burst = async (name, idx) => {
    const full = [], right = [], stamps = [], t0 = Date.now();
    for (let i = 0; i < BURST; i++) {
      const wait = t0 + i * GAP_MS - Date.now(); if (wait > 0) await sleep(wait);
      const buf = Buffer.from(await page.screenshot({ type: "png" }));
      stamps.push(Date.now() - t0);
      const d = await page.evaluate(decode, buf.toString("base64"), "image/png", TICKER);
      full.push(d.full); right.push(d.right);
      if (name === "SinglePlayer" && i < 6) fs.writeFileSync(path.join(outDir, `sp-${i + 1}.png`), buf);
      if (i === BURST - 1) fs.writeFileSync(path.join(outDir, `${String(idx).padStart(2, "0")}-${slug(name)}.png`), buf);
    }
    const gaps = stamps.slice(1).map((s, i) => s - stamps[i]);
    const f = metricsOf(full), r = metricsOf(right);
    return { gapMsMean: +mean(gaps).toFixed(1), frames: BURST,
      full: f, right: r };
  };

  const audit = async (name, tNav) => {
    const s = await settle(tNav);
    const b = await burst(name, report.menus.length + 1);
    const m = { menu: name, screens: (drv.offers()?.items ?? []).slice(0, 10), ...s, ...b, atMs: ms() };
    report.menus.push(m);
    console.error(`[menus] ${name} settled=${s.settled} transition=${s.transitionMs}ms full(d1=${b.full.avgD1} inv=${b.full.inversions}) right(d1=${b.right.avgD1} inv=${b.right.inversions})`);
  };

  const walk = async () => {
    // title -> BootProfile (same markers as tools/qa_loading.mjs)
    T0 = Date.now();
    const bootUrl = new URL(url);
    bootUrl.searchParams.set("F1CE_LUA_LOG", "1");
    await page.goto(bootUrl.href, { waitUntil: "domcontentloaded", timeout: 60000 });
    for (; ms() < 60000;) {
      const gone = await page.evaluate(() => { const l = document.getElementById("loader"); return !l || l.classList.contains("gone"); }).catch(() => false);
      if (gone && B.tCurtain == null) B.tCurtain = ms();
      if (B.tCurtain != null && B.tFirstFrame != null) break;
      await sleep(100);
    }
    if (B.tCurtain == null) throw new Error("loader never gone (tCurtain)");
    await sleep(1200);
    let nav = Date.now();
    // the profile screen by its menu names only (LoadProfile|CreateProfile|DeleteProfile), whatever list it draws
    for (const end = Date.now() + BOOT_CAP_MS; !has("LoadProfile")() && Date.now() < end;) {
      await drv.press("Enter");
      await waitFor(has("LoadProfile"), 2500);
    }
    if (!has("LoadProfile")()) throw new Error("no BootProfile screen after 25 s");
    await audit("BootProfile", nav);

    // LoadProfile on the seeded saves: the first ready profile is preselected, z on any screen before the main menu
    nav = Date.now();
    if (!(await drv.pick("LoadProfile", 20))) throw new Error("LoadProfile pick failed");
    for (const end = Date.now() + BOOT_CAP_MS; !has("SinglePlayer")() && Date.now() < end;) {
      await drv.quiet(); await waitFor(has("SinglePlayer"), 1500);
      if (!has("SinglePlayer")()) await drv.press("z");
    }
    if (!has("SinglePlayer")()) throw new Error(`MainMenu not reached: ${JSON.stringify(drv.offers())}`);
    B.tMainMenu = ms();
    await audit("MainMenu", nav);

    if (!(await drv.pick("SinglePlayer", 25))) throw new Error("SinglePlayer pick failed");
    nav = Date.now(); await audit("SinglePlayer", nav);

    if (!(await drv.pick("InstantRace", 25))) throw new Error("InstantRace pick failed");
    nav = Date.now(); await audit("QuickRace", nav);
    await drv.quiet(); await drv.press("Escape"); nav = Date.now();
    if (!(await waitFor(has("RaceWeekend"), 15000))) throw new Error("no SinglePlayer menu after Escape from QuickRace");

    if (!(await drv.pick("RaceWeekend", 25))) throw new Error("RaceWeekend pick failed");
    nav = Date.now(); await audit("RaceWeekend", nav);
    await drv.quiet(); await drv.press("Escape"); nav = Date.now();
    if (!(await waitFor(has("InstantRace"), 15000))) throw new Error("no SinglePlayer menu after Escape from RaceWeekend");
    await drv.quiet(); await drv.press("Escape"); nav = Date.now();
    if (!(await waitFor(has("Options"), 15000))) throw new Error("no MainMenu after Escape from SinglePlayer");

    if (!(await drv.pick("Options", 25))) throw new Error("Options pick failed");
    nav = Date.now(); await audit("Options", nav);
    await drv.quiet(); await drv.press("Escape"); nav = Date.now();
    if (!(await waitFor(has("MultiPlayer"), 15000))) throw new Error("no MainMenu after Escape from Options");

    if (!(await drv.pick("MultiPlayer", 25))) throw new Error("MultiPlayer pick failed");
    nav = Date.now(); await audit("Multiplayer", nav);
  };

  try { await walk(); } catch (e) { report.notReached = e.message.slice(0, 300); }

  // the game's own info log: Lua patch errors live there, not on the console
  const fceLog = await page.evaluate(() => (window.Module?.fceLogTail ? window.Module.fceLogTail(2 << 20) : ""))
    .catch((e) => { issues.push(`fceLogTail failed: ${e.message}`); return ""; });
  for (const l of fceLog.split("\n")) if (/Lua patch failed|unprotected Lua error/i.test(l)) report.luaErrors.push(l.slice(0, 300));
  report.issues = issues.slice(0, 50);
  report.totalMs = ms();
  report.ok = !report.notReached && report.menus.length === MENUS_EXPECTED && report.pageErrors.length === 0
           && report.luaErrors.length === 0 && issues.length === 0;
  exitCode = report.ok ? 0 : 1;
} catch (e) {
  report.notReached = `harness: ${e.message.slice(0, 300)}`;
} finally {
  try { await browser?.close(); } catch (e) { console.error("[cleanup] browser:", e.message); }
  try { fs.rmSync(profileDir, { recursive: true, force: true }); } catch (e) { console.error("[cleanup] rm:", e.message); }
}

fs.writeFileSync(path.join(outDir, "report.json"), JSON.stringify(report, null, 2));
const row = (m) => `| ${m.menu} | ${m.settled} | ${m.transitionMs} | ${m.full.avgD1} | ${m.full.avgD2} | ${m.full.inversions} | ${m.full.blackFrames} | ${m.right.avgD1} | ${m.right.avgD2} | ${m.right.inversions} | ${m.right.blackFrames} | ${m.gapMsMean} |`;
console.log(["| menu | settled | transitionMs | full d1 | full d2 | full inv | full black | right d1 | right d2 | right inv | right black | gap ms |",
  "|---|---|---|---|---|---|---|---|---|---|---|---|", ...report.menus.map(row)].join("\n"));
console.log(`notReached=${report.notReached} ok=${report.ok} boot=${JSON.stringify(B)} http=${JSON.stringify(report.http.byStatus)} failed=${report.http.failed.length}`);
console.log(JSON.stringify(report));
process.exit(exitCode);
