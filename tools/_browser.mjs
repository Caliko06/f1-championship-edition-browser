// tools/_browser.mjs — shared headless Chromium launcher and guest-state driver for QA/E2E tools.
// Shared by tools/e2e_prod_gate.mjs, tools/qa.mjs, tools/qa_online.mjs, tools/shot.mjs, etc.
// Nothing is swallowed: every catch either records the line in the run's log or turns into a failure in its JSON.
import { spawn } from "child_process";
import { createRequire } from "module";
import fs from "fs";
import net from "net";
import path from "path";
import { fileURLToPath } from "url";
const require = createRequire(import.meta.url);

function loadPuppeteer() {
  const candidates = [
    process.env.PUPPETEER_MODULE,
    "puppeteer-core",
    "puppeteer",
    process.env.HOME ? path.join(process.env.HOME, ".local/lib/node_modules/puppeteer-core") : "",
  ].filter(Boolean);
  let lastErr = null;
  for (const mod of candidates) {
    try { return require(mod); } catch (err) { lastErr = err; }
  }
  throw new Error(`puppeteer-core not found (install puppeteer-core or set PUPPETEER_MODULE): ${lastErr?.message || lastErr}`);
}

function findBrowserExecutable() {
  const candidates = [
    process.env.CHROME_PATH,
    process.env.PUPPETEER_EXECUTABLE_PATH,
    process.env.HOME ? path.join(process.env.HOME, ".local/bin/chrome-bot") : "",
    "/Applications/Google Chrome for Testing.app/Contents/MacOS/Google Chrome for Testing",
    "/Applications/Chromium.app/Contents/MacOS/Chromium",
    "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
    "/usr/bin/chromium",
    "/usr/bin/chromium-browser",
    "/usr/bin/google-chrome",
  ].filter(Boolean);
  return candidates.find((p) => fs.existsSync(p));
}

export const puppeteer = loadPuppeteer();
export const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

// Headless Chromium with WebGL2 enabled, audio muted, 1280x720 viewport. PROFILE_DIR keeps IndexedDB (game saves).
const ARGS = [
  ...(process.platform === "darwin" ? ["--use-angle=metal"] : []),
  "--enable-gpu", "--ignore-gpu-blocklist",
  "--autoplay-policy=no-user-gesture-required", "--mute-audio", "--window-size=1280,720",
];
export const launch = (args = [], { userDataDir = process.env.PROFILE_DIR || undefined } = {}) => {
  const executablePath = findBrowserExecutable();
  return puppeteer.launch({
    ...(executablePath ? { executablePath } : {}),
    headless: true,
    args: [...ARGS, ...args],
    defaultViewport: { width: 1280, height: 720 },
    userDataDir,
  });
};
export async function open(args = [], opts) { const browser = await launch(args, opts); return { browser, page: await browser.newPage() }; }

// every console line (type, text) and every page error reaches the caller
export const watch = (page, onLine, onError) => {
  page.on("console", (m) => onLine(m.type(), m.text()));
  page.on("pageerror", onError);
};

// COOP/COEP + WebGL2. Threads need SharedArrayBuffer, so crossOriginIsolated is the gate for every page here.
export const facts = (page) => page.evaluate(() => {
  const c = document.createElement("canvas").getContext("webgl2");
  return {
    crossOriginIsolated: self.crossOriginIsolated,
    sab: typeof SharedArrayBuffer !== "undefined",
    webgl2: !!c,
    renderer: c ? c.getParameter(c.getExtension("WEBGL_debug_renderer_info")?.UNMASKED_RENDERER_WEBGL ?? c.RENDERER) : null,
    title: document.title,
  };
});

// "Enter,z,ArrowDown*4" -> ["Enter","z","ArrowDown","ArrowDown","ArrowDown","ArrowDown"]
export const steps = (s) => s.split(",").flatMap((x) => { const m = /^(.*)\*(\d+)$/.exec(x); return m ? Array(+m[2]).fill(m[1]) : [x]; });

// picture/log name of a run: readable head, plus a hash when a whole step list would not fit
const slug = (s) => { let h = 0x811c9dc5; for (let i = 0; i < s.length; i++) { h ^= s.charCodeAt(i); h = Math.imul(h, 0x01000193) >>> 0; } return h.toString(16).slice(0, 6); };
export const shotName = (which) => { const t = which.replace(/\W+/g, "_"); return t.length <= 40 ? t : t.slice(0, 34) + "_" + slug(which); };

// The guest's own state (hle_frontend.cpp H.qaMenu, host_web.cpp player_driving, index.html fps).
export const qaState = () => ({ log: [], screens: [], outcomes: [], startScreen: false, fps: [], worst: [], failure: null, t0: Date.now(), lastScreenAt: 0,
  lastKeyAt: 0, lastPicChange: 0, lastActivityAt: Date.now(), lastPic: "", keyN: 0, drive: 0, driveAt: 0, driveN: 0, raceEndN: 0, raceFps: null, inRace: false });
const pct = (a, p) => { const b = [...a].sort((x, y) => x - y); return b[Math.min(b.length - 1, Math.floor(p / 100 * b.length))]; };
export const now = (st) => +((Date.now() - st.t0) / 1000).toFixed(1);
export const makeFail = (st) => (reason, extra = {}) => { if (!st.failure) st.failure = { reason, t: now(st), ...extra }; };

// one console line: screens, pad, race end, fps, crash, a patch that did not run
export function qaConsole(st, t, fail) {
  st.log.push(`${now(st)} ${t}`);
  if (/^\[qa\] /.test(t)) st.lastActivityAt = Date.now();
  let r;
  if ((r = /^\[qa\] (menu|select) (.*)@(.*)/.exec(t))) { st.screens.push({ what: r[1], items: r[2].split("|"), cur: r[3] }); st.lastScreenAt = Date.now(); }
  else if ((r = /^\[qa\] outcome (\S+)/.exec(t))) {
    if (st.outcomes[st.outcomes.length - 1] !== r[1]) st.outcomes.push(r[1]);
    if (r[1] === "DoStartScreen") st.startScreen = true;
    else st.lastScreenAt = Date.now();
  }
  else if ((r = /^\[qa\] drive (\d)/.exec(t))) { st.drive = +r[1]; st.driveAt = Date.now(); if (st.drive) st.driveN++; }   // count events: the AI can retake the car within ms
  else if (/ai drive: F1CE_AI_DRIVE: the AI drives/.test(t)) { st.driveN++; st.lastActivityAt = Date.now(); }   // AI takes the car and the pad flag clears the same frame (career trial)
  else if (/^\[qa\] race_end/.test(t)) st.raceEndN++;
  else if ((r = /^\[perf\] t=\S+ fps=(\d+) worst=(\d+)/.exec(t))) {
    st.fps.push(+r[1]); st.worst.push(+r[2]);
    if (+r[1] > 0) { st.lastActivityAt = Date.now(); st.lastPicChange = Date.now(); }
  }
  else if (/FATAL|Aborted|RuntimeError|unreachable/.test(t)) fail("crash", { line: t.slice(0, 300) });
  else if (/Lua patch failed/.test(t)) fail("lua", { line: t.slice(0, 300) });   // kPatch did not compile or run
}

// press / quiet / until / frozen / pick / race over one page, all reading and writing st
export function driver(page, st, { outDir = "qa-out", name = "qa", stuckS = 45, say = (l) => st.log.push(l), snapMs = 1000, snap } = {}) {
  const fail = makeFail(st);
  const offers = () => [...st.screens].reverse().find((s) => s.what === "menu");
  const shoot = (path, opts = {}) => page.screenshot({ path, ...opts })
    .catch((e) => { say(`${now(st)} [shot] ${path}: ${e.message}`); return null; });
  let picErr = 0;
  const sample = setInterval(async () => {   // fallback freeze check: skip 1 Hz CDP GPU readback stalls while [perf]/[qa] logs are active
    if (st.inRace && process.env.PERF === "1") return;
    if (Date.now() - st.lastActivityAt < 5000) return;
    const b = await page.screenshot({ type: "jpeg", quality: 30, clip: { x: 0, y: 0, width: 1280, height: 720 }, captureBeyondViewport: false })
      .catch((e) => { if (!picErr++) say(`${now(st)} [sample] ${e.message}`); return null; });
    if (!b) return;
    const s = Buffer.from(b).toString("base64");
    if (s !== st.lastPic) { st.lastPic = s; st.lastPicChange = Date.now(); }
  }, 1000);
  const press = async (key, hold = 150) => {
    say(`${now(st)} [key] ${key}`); await page.keyboard.down(key); await sleep(hold); await page.keyboard.up(key);
    st.lastKeyAt = Date.now();
    if (process.env.SNAP) {   // a small picture after every key (<out>/<name>-k<n>.jpg), to see the screens of a new route
      const n = ++st.keyN;
      setTimeout(() => (snap ? snap(n, key) : shoot(`${outDir}/${name}-k${n}.jpg`, { type: "jpeg", quality: 40 })), snapMs);
    }
  };
  // quiet = QUIET_KEY_MS (default 600 ms) since last key and QUIET_SCR_MS (default 400 ms) since last screen change (6 s cap)
  const quietKeyMs = +(process.env.QUIET_KEY_MS || 600);
  const quietScrMs = +(process.env.QUIET_SCR_MS || 400);
  const quiet = async () => {
    for (const end = Date.now() + 6000; Date.now() < end && !st.failure;) {
      if (Date.now() - st.lastKeyAt > quietKeyMs && Date.now() - st.lastScreenAt > quietScrMs) return;
      await sleep(50);
    }
  };
  const until = async (cond, secs, what) => {
    for (const end = Date.now() + secs * 1000; Date.now() < end; await sleep(50)) { if (st.failure) return false; if (cond()) return true; }
    fail("stuck", { step: what }); return false;
  };
  const frozen = () => Date.now() - Math.max(st.lastPicChange, st.lastScreenAt) > stuckS * 1000;
  // pick: wait for a menu offering want, arrow to it (one menu line per press), press z. false (and a failure) if it never gets there
  const pick = async (want, secs, settle = true) => {
    if (!(await until(() => offers()?.items.includes(want), secs, "pick:" + want))) return false;
    if (settle) await quiet();   // a key sent while the previous menu still slides in is lost (session:1, 0.4 s after the last pick)
    for (let tries = 0; offers().cur !== want && tries < 30 && !st.failure; tries++) {
      const m = offers(), n = st.screens.length;
      await press(m.items.indexOf(want) > m.items.indexOf(m.cur) ? "ArrowDown" : "ArrowUp");
      for (const end = Date.now() + 3000; st.screens.length === n && Date.now() < end;) await sleep(50);
    }
    if (offers().cur !== want) { fail("stuck", { step: "pick:" + want, menu: offers() }); return false; }
    await sleep(150); await press("z");
    return true;
  };
  // hold w for secs; fps over the window minus its first 3 s; spikes = seconds whose worst frame exceeded 22.2 ms (< 45 fps).
  // every = ms between pictures while racing (0 = none); label is the step name a freeze names.
  const race = async (secs, every = 0, label = "race") => {
    const n0 = st.fps.length; st.inRace = true; st.lastPicChange = Date.now(); await page.keyboard.down("w");
    const t0 = Date.now(), end = t0 + secs * 1000;
    let nextPic = every ? t0 + every : 0;
    try {
      while (Date.now() < end && !st.failure) {
        if (frozen()) { fail("freeze", { step: label }); break; }
        if (every && Date.now() >= nextPic) {
          nextPic += every;
          fs.mkdirSync(`${outDir}/race`, { recursive: true });   // a subdirectory: qa_lane.sh shrinks only qa-out/*.jpg
          await shoot(`${outDir}/race/${Math.round((Date.now() - t0) / 1000)}s.jpg`, { type: "jpeg", quality: 70 });
        }
        await sleep(250);
      }
    } finally {
      st.inRace = false;
    }
    await page.keyboard.up("w").catch((e) => say(`${now(st)} [key] w up: ${e.message}`));   // the page can be gone (crash already recorded)
    const f = st.fps.slice(n0 + 3), w = st.worst.slice(n0 + 3);
    if (f.length) st.raceFps = { mean: +(f.reduce((a, b) => a + b, 0) / f.length).toFixed(1), min: Math.min(...f), n: f.length,
                                 fps_p50: pct(f, 50), fps_p5: pct(f, 5), worst_p50: pct(w, 50), worst_p95: pct(w, 95), worst_ms: Math.max(...w), spikes: w.filter((x) => x > 22.2).length };
    // no frames for half the race is a hang even when the picture check above saw changes (pc=05c88 geometry hang:
    // fps_p50 0 reported ok before)
    if (st.raceFps && st.raceFps.fps_p50 === 0 && !st.failure) fail("freeze", { step: label, fps_p50: 0 });
    return st.raceFps;
  };
  return { fail, offers, shoot, sample, press, quiet, until, frozen, pick, race };
}

// on failure: the last two watchdog dumps (every guest thread's fn/pc/lr, core.cpp start_watchdog), main thread last
export function watchdogTail(st) {
  const starts = st.log.map((l, i) => (/---- watchdog:/.test(l) ? i : -1)).filter((i) => i >= 0);
  const from = starts.length > 1 ? starts[starts.length - 2] : starts[0] ?? st.log.length;
  const tail = st.log.slice(from).filter((l) => /watchdog|fn=/.test(l)).map((l) => l.replace(/^\S+ /, "").slice(0, 220));
  return { tail, main: tail.filter((l) => / main /.test(l)).slice(-2) };
}
export const menusOf = (st) => st.screens.map((s) => `${s.what === "select" ? "> " : ""}${s.items.join("|")}@${s.cur}`)
  .filter((m, i, a) => m !== a[i - 1]).slice(-8);

// Spawn deploy/dev_server.mjs on a free loopback port, poll /rooms every 20 ms, and tear down cleanly.
// Call either `const srv = await withDevServer(siteDir, env)` (caller calls `await srv.close()`)
// or `await withDevServer(siteDir, env, async (srv) => { ... })` (auto-closes in finally).
export async function withDevServer(siteDir = process.env.SITE_DIR || "build-wasm-web/site", env = {}, fn = null) {
  if (typeof env === "function") { fn = env; env = {}; }
  const port = await new Promise((resolve, reject) => {
    const s = net.createServer();
    s.once("error", reject);
    s.listen(0, "127.0.0.1", () => {
      const p = s.address().port;
      s.close(() => resolve(p));
    });
  });
  const repoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
  const proc = spawn(process.execPath, [path.join(repoRoot, "deploy/dev_server.mjs"), "--site", siteDir, "--port", String(port), "--quiet"], {
    stdio: ["ignore", "ignore", "pipe"],
    env: { ...process.env, ...env },
  });
  let err = "";
  proc.stderr.on("data", (d) => { err += d; });
  const base = `http://127.0.0.1:${port}/`;
  const close = () => new Promise((resolve) => {
    if (proc.exitCode !== null || proc.signalCode) return resolve();
    proc.once("exit", () => resolve());
    proc.kill("SIGKILL");
  });
  let ready = false;
  let lastPollErr = "";
  for (let i = 0; i < 500; i++) {
    if (proc.exitCode !== null || proc.signalCode) break;
    const ok = await fetch(`${base}rooms`).then((r) => r.ok, (e) => { lastPollErr = e.message; return false; });
    if (ok) { ready = true; break; }
    await sleep(20);
  }
  if (!ready) {
    await close();
    throw new Error(`dev_server on ${port} not ready: ${(err || lastPollErr).slice(-400)}`);
  }
  const srv = { port, base, proc, close, get err() { return err; } };
  if (!fn) return srv;
  try { return await fn(srv); } finally { await close(); }
}
