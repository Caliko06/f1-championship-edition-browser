// Self-running QA bot: plays one scenario of the browser build and prints one JSON line (ok, or the failure + evidence).
//   node tools/qa.mjs <base url, e.g. http://127.0.0.1:8090/> <scenario|steps> <out dir>
// No inference, no timed keys: it reads the game's own state from the console and acts on it.
//   [qa] menu A|B|C@B    a front-end menu shown or moved; "[qa] select" when one is chosen (hle_frontend.cpp kPatch H.qaMenu)
//   [qa] drive 1|0       the player's car takes / leaves the pad (host_web.cpp player_driving)
//   [qa] race_end        the human car finished or retired (hle_mfd.cpp)
//   [perf] t= / g        page fps and per-second draws (index.html, rsx_gl.cpp)
// Steps (comma separated):
//   Enter z ArrowDown x  press the key once the screen is quiet (KEY*3 = three times)
//   pick:Name            on the next menu that offers Name: arrow to it and press z (the menu's own item names)
//   @regex               until a menu whose outcome list matches regex shows, press z on each quiet screen (notices)
//   wait:S               wait S seconds
//   drive                press z every quiet screen until the player drives (race start)
//   race:S               hold w S seconds, measure fps
//   crawl[:depth]        depth-first walk of the menu tree from the main menu (default depth 4): picks every item, records
//                        child menu / session / spawn / none, backs out with Escape (else reload + replay the picks),
//                        writes <out>/menu_graph.json. Never picks the DENY items; option rows (MEN_*, numbers) are read only
//   finish               wait until the host says '[qa] race_end' (F1CE_AI_DRIVE + F1CE_LAST_LAP in the query drive it home)
//   session:n|all        replay the n-th (1-based) or every session path of census/menu_graph.json, race:20 each
//   light                the grid picture's lighting: lit receivers (asphalt either side, own car) against the sky, which no
//                        sun light or shadow map touches. Fails (reason light) outside LIGHT_BAND; scenario lighting
// Fails on: page error / FATAL / abort (crash), a step timing out (stuck: which screen, picture, watchdog saved),
// the picture and the screen list frozen for STUCK_S seconds while keys go in (freeze).
import fs from "fs";
import { execFileSync } from "node:child_process";
import { open, watch, sleep, steps as expand, shotName, qaState, now as clock, qaConsole, driver, watchdogTail, menusOf } from "./_browser.mjs";

// A fresh browser gets seeded saves. The picker opens on the first ready profile under LoadProfile.
const BOOT = "@DoStartScreen,Enter,@LoadProfile,pick:LoadProfile,@SinglePlayer";
// Menu names are the game's own outcome names (main: SinglePlayer|MultiPlayer|Options|Profile|Extras; single player:
// InstantRace|TestDrive|RaceWeekend|WorldChampionship|Career). Races hand the car to the game's AI so the measured
// scene is a real race in traffic, not a car parked in the grass.
const AI = "F1CE_AI_DRIVE=0";
const SP = `${BOOT},pick:SinglePlayer`;
const SCENARIOS = {
  menus: { q: "", steps: `${BOOT},wait:10` },
  quickrace: { q: `F1CE_QR_TRACK=silverstone&${AI}`, steps: `${SP},pick:InstantRace,drive,race:30` },
  quickrace_finish: { q: `F1CE_QR_TRACK=silverstone&${AI}&F1CE_LAST_LAP=5`, steps: `${SP},pick:InstantRace,drive,finish,wait:15` },
  quickrace_results: { q: `F1CE_QR_TRACK=silverstone&${AI}&F1CE_LAST_LAP=5`, steps: `${SP},pick:InstantRace,drive,finish,wait:8,z,wait:10` },   // CONTINUE to the standings
  // Time Trial is the row the engine calls TestDrive: START RACE opens a garage, LEAVE GARAGE puts the car on track
  timetrial: { q: `${AI}&F1CE_TT_LOG=1&F1CE_QA_SNAP=10`, steps: `${SP},pick:TestDrive,pick:MEN_COM_SR,@MEN_TTR_LG,pick:MEN_TTR_LG,drive,race:140` },
  testdrive: { q: AI, steps: `${SP},pick:TestDrive,drive,race:20` },
  raceweekend: { q: AI, steps: `${SP},pick:RaceWeekend,@MEN_GPW_WS,pick:MEN_GPW_SE,drive,race:20` },  // Friday menu: START SESSION, not WATCH
  // championship: START NEW CHAMPIONSHIP opens the weekend garage (PauseMenu/RaceWeekend/MainMenu.lua) on MEN_GPW_CST;
  // z there asks START GRAND PRIX: RACE CAR EVOLUTION or CHOOSE SESSION, whose list names the race row MEN_GPW_R. The
  // hub's own highlighted row is WATCH SESSION, so a blind drive re-activates the same menu and the car never comes.
  championship: { q: AI, steps: `${SP},pick:WorldChampionship,@MEN_GPW_CST,pick:MEN_GPW_CST,pick:MEN_GPW_MS,pick:MEN_GPW_R,drive,race:20` },
  // championship_weekend: the weekend itself. END SESSION on the hub (MEN_GPW_QS, then YES) closes Practice 1 and the
  // garage lists what is left (MEN_GPW_SP|CAR_QUAL|MEN_GPW_R); the race row then starts a race that runs (gear 5, lap 1,
  // 19th in the picture) where entering it at the top of the weekend is the variant that once held on the grid.
  championship_weekend: { q: AI, steps: `${SP},pick:WorldChampionship,@MEN_GPW_CST,pick:MEN_GPW_CST,pick:MEN_WN_RCE,wait:4,pick:MEN_GPW_QS,wait:2,ArrowRight,z,wait:8,pick:MEN_GPW_R,drive,race:20` },
  career: { q: AI, steps: `${SP},pick:Career,drive,race:20` },
  multiplayer: { q: "", steps: `${BOOT},pick:MultiPlayer,wait:20` },
  crawl: { q: `F1CE_QR_TRACK=silverstone&${AI}`, steps: `${BOOT},crawl` },
  sessions: { q: `F1CE_QR_TRACK=silverstone&${AI}`, steps: `${BOOT},session:all` },
  options: { q: "", steps: `${BOOT},pick:Options,wait:5` },
  // the picture gate (tools/e2e_prod_gate.mjs gatePicture): Melbourne grid in sun (the default weather is variable: the
  // forecast picks it), no throttle so the camera stays on the pad
  lighting: { q: "F1CE_QR_TRACK=melbourne&F1CE_QR_WEATHER=sunny", steps: `${SP},pick:InstantRace,drive,wait:2,light` },
};

const [base, which, outDir = "qa-out"] = process.argv.slice(2);
if (!base || !which) { console.error("usage: node tools/qa.mjs <base url> <scenario|steps> <out dir>\nscenarios: " + Object.keys(SCENARIOS).join(" ")); process.exit(2); }
const sm = /^session:(\d+)$/.exec(which);
const sc = SCENARIOS[which] || (sm ? { q: SCENARIOS.sessions.q, steps: `${BOOT},${which}` } : { q: "", steps: which });
const extraQuery = new URLSearchParams(process.env.QUERY);
const requireQuietAir = extraQuery.get("QA_QUIET_AIR") === "1";
extraQuery.delete("QA_QUIET_AIR");
// phone proxy, carried in QUERY= like QA_QUIET_AIR (qa.sh forwards only QUERY): QA_CPU=<n> CDP CPU throttle n x;
// QA_VIEW=<w>x<h>x<dpr> mobile viewport + touch; QA_DPR=<n> desktop 1280x720 at n x and no page chrome over the canvas
// (1.5 = clean 1920x1080 pictures for src/wasm/public). All are removed before the game sees the query.
const qaCpu = +(extraQuery.get("QA_CPU") || 1), qaView = extraQuery.get("QA_VIEW"), qaDpr = +(extraQuery.get("QA_DPR") || 0);
extraQuery.delete("QA_CPU"); extraQuery.delete("QA_VIEW"); extraQuery.delete("QA_DPR");
const query = ["F1CE_SKIP_INTRO=1", "F1CE_LANGUAGE=english", "F1CE_LUA_LOG=1", sc.q, extraQuery.toString()].filter(Boolean).join("&");
const STUCK_S = +(process.env.STUCK_S || 45), STEP_S = +(process.env.STEP_S || 120), FINISH_S = +(process.env.FINISH_S || 600);
fs.mkdirSync(outDir, { recursive: true });

const st = qaState();
const now = () => clock(st);
if (requireQuietAir) {
  const uptime = execFileSync("/usr/bin/uptime", { encoding: "utf8", env: { ...process.env, LC_ALL: "C" } }).trim();
  fs.writeFileSync(`${outDir}/air-uptime.txt`, uptime + "\n");
  const load = Number(uptime.match(/load averages?:\s*([0-9.]+)/)?.[1]);
  if (!(load < 1.5)) {
    console.log(JSON.stringify({ ok: false, reason: "load", uptime }));
    process.exit(1);
  }
  st.log.push(`0 [qa] air uptime ${uptime}`);
}
const { browser, page } = await open();
if (process.env.THROTTLE) {   // THROTTLE=<bytes/s>,<rtt ms>: CDP network emulation, so a loopback run shows what a real link costs
  const [bps, rtt] = process.env.THROTTLE.split(",").map(Number);
  const cdp = await page.createCDPSession();
  await cdp.send("Network.enable");
  await cdp.send("Network.emulateNetworkConditions", { offline: false, latency: rtt || 0, downloadThroughput: bps, uploadThroughput: bps });
}
if (qaView) { const [w, h, d] = qaView.split("x").map(Number); await page.setViewport({ width: w, height: h, deviceScaleFactor: d || 1, isMobile: true, hasTouch: true }); }
else if (qaDpr) await page.setViewport({ width: 1280, height: 720, deviceScaleFactor: qaDpr });
if (qaDpr) await page.evaluateOnNewDocument(() => addEventListener("DOMContentLoaded", () =>
  document.head.append(Object.assign(document.createElement("style"), { textContent: "#ov-btn,#io-pill,#mp-toasts{display:none!important}" }))));
let workerProbe = null;
if (qaCpu > 1) {
  const cdp = await page.createCDPSession(); await cdp.send("Emulation.setCPUThrottlingRate", { rate: qaCpu });
  // does the throttle reach workers (the game runs in pthread workers)? time the same busy loop on main and in a Worker
  await page.goto("about:blank");
  workerProbe = await page.evaluate(async () => {
    const loop = "(()=>{let t=performance.now(),x=0;for(let i=0;i<4e7;i++)x+=i%7;return performance.now()-t})()";
    const main = eval(loop);
    const w = new Worker(URL.createObjectURL(new Blob([`postMessage(${loop})`])));
    return { main_ms: Math.round(main), worker_ms: Math.round(await new Promise((r) => (w.onmessage = (e) => r(e.data)))) };
  });
}
const { fail, offers, shoot, sample, press, quiet, until, frozen, pick, race } = driver(page, st, { outDir, name: shotName(which), stuckS: STUCK_S });
watch(page, (_, t) => qaConsole(st, t, fail), (e) => fail("crash", { line: e.message.slice(0, 300) }));

// crawl: the game's own menu tree. graph[sig] = {first_seen_path, items: {name: child:<sig>|session|spawn|none|skipped|unreachable|froze}}
const DENY = /DeleteProfile|Quit|Delete|Exit|Overwrite/i;   // destroy or leave
const SPAWN = /^MultiPlayer$/;                              // launches a separate executable
const optionRow = (n) => /^(MEN_\w*|\d+)$/.test(n);         // no outcome name: a config row, read only
const CRAWL_MAX_S = +(process.env.CRAWL_MAX_S || 1500);
const graph = {};
const cur = (from = 0) => [...st.screens.slice(from)].reverse().find((s) => s.what === "menu");
const sigOf = (m) => m.items.join("|");
const reboot = async () => {   // reload the page and walk the title / profile screens to the main menu
  // about:blank first: the old wasm instance (threads, 4 GB window) must be gone before the next one starts; a plain reload left
  // the mini under memory pressure and the Quick Race menu never came (crawl runs 5-7)
  await page.goto("about:blank").catch((e) => st.log.push(`${now()} [goto] about:blank: ${e.message}`)); await sleep(3000);
  st.startScreen = false;
  await page.goto(`${base}?${query}`, { waitUntil: "load", timeout: 60000 }).catch((e) => fail("load", { line: e.message }));
  const from = st.screens.length; st.drive = 0; st.lastPicChange = Date.now();
  for (const end = Date.now() + 12000; !st.startScreen && !cur(from)?.items.includes("LoadProfile") && !st.failure && Date.now() < end;) await sleep(100);
  await sleep(200); await press("Enter");
  for (let loaded = false, end = Date.now() + STEP_S * 1000; !st.failure;) {
    const m = cur(from), it = m ? m.items : [];
    if (it.includes("SinglePlayer")) return true;
    if (Date.now() > end) { fail("stuck", { step: "reboot" }); return false; }
    await quiet();
    if (!loaded && it.includes("LoadProfile")) {   // same route as BOOT: LoadProfile once, then z on whatever comes
      if (!(await pick("LoadProfile", 30))) return false;
      loaded = true;
    } else if (cur(from) === m) { await press("z"); }
  }
  return false;
};
const replay = async (path, want) => {   // want = the item list the last pick must lead to (waited for, so the caller does not mistake the old menu for a mismatch)
  if (!(await reboot())) return false;
  for (const n of path) if (!(await pick(n, 120))) return false;   // after a reload a menu can take 40 s or more (seen on the mini)
  for (const end = Date.now() + 120000; want && Date.now() < end && sigOf(cur()) !== want && !st.failure;) await sleep(200);
  return true;
};
let crawlRes = null; const crashes = [], sessionPaths = [];
const crawl = async (maxDepth) => {
  const tEnd = Date.now() + CRAWL_MAX_S * 1000;
  const visit = async (path) => {
    const sig = sigOf(cur()), node = graph[sig] = { first_seen_path: path, items: {} };
    for (const name of cur().items) {
      if (st.failure || Date.now() > tEnd) { node.items[name] = "skipped"; continue; }
      const mode = path[0] === "SinglePlayer" && path.length === 2;   // the menu under a game mode: its rows start races, z only (no value change)
      if (DENY.test(name) || (optionRow(name) && !mode)) { node.items[name] = "skipped"; continue; }
      if (SPAWN.test(name)) { node.items[name] = "spawn"; continue; }
      if (sigOf(cur()) !== sig && !(await replay(path, sig))) { node.items[name] = "unreachable"; continue; }
      const n = st.screens.length, d0 = st.driveN; st.log.push(`${now()} [crawl] ${path.concat(name).join(">")}`);
      let ok = await pick(name, 120);   // a stuck pick (a screen that is not a menu is in the way): reload, replay, once more
      if (!ok && st.failure?.reason === "stuck") { st.failure = null; ok = (await replay(path, sig)) && (await pick(name, 120)); }
      if (!ok) { node.items[name] = "unreachable"; continue; }
      const t0 = Date.now(), t = t0 + (mode ? 45000 : 6000); let child = null, session = false;
      while (Date.now() < t && !st.failure && !child && !session) {
        await sleep(200);
        if (mode && Date.now() - t0 > 8000 && Date.now() - st.lastKeyAt > 3000 && Date.now() - st.lastScreenAt > 1000) { await press("z"); }   // notices on the way to the start, as the drive step
        session = st.driveN > d0; child = st.screens.slice(n).filter((s) => s.what === "menu" && sigOf(s) !== sig).pop();
        if (frozen()) fail("freeze", { step: "crawl", path: path.concat(name) });
      }
      if (st.failure?.reason === "crash") {   // record it, reload, go on; the run still ends ok=false
        node.items[name] = "crash"; crashes.push({ path: path.concat(name), line: st.failure.line }); st.failure = null;
        if (!(await replay(path, sig))) break; continue;
      }
      if (st.failure) { node.items[name] = st.failure.reason === "freeze" ? "froze" : "unreachable"; continue; }
      if (session) { node.items[name] = "session"; sessionPaths.push(path.concat(name)); await replay(path, sig); continue; }
      if (!child) {   // a page or dialog: leave it (after the z presses of a mode row it can be anywhere: reload instead)
        node.items[name] = "none"; if (mode) await replay(path, sig); else { await press("Escape"); await quiet(); }
        continue;
      }
      await sleep(1000); const csig = sigOf(cur()); node.items[name] = "child:" + csig;   // settle on the child's final item list
      if (!graph[csig] && path.length + 1 < maxDepth && !st.failure) await visit(path.concat(name));
      for (let i = 0; i < 3 && sigOf(cur()) !== sig && !st.failure; i++) { await press("Escape"); await quiet(); await sleep(1000); }
    }
  };
  await visit([]);
  const all = Object.values(graph).flatMap((m) => Object.values(m.items));
  crawlRes = { menus: Object.keys(graph).length, items: all.length, sessions: sessionPaths.length, spawns: all.filter((v) => v === "spawn").length, crashes: crashes.length };
  if (crashes.length) fail("crash", { crashes });
  fs.writeFileSync(`${outDir}/menu_graph.json`, JSON.stringify({ menus: graph, sessions: sessionPaths }, null, 1));
};

// a picture every s seconds while racing (SNAP_RACE, or F1CE_QA_SNAP= in the query so QUERY= carries it through qa.sh)
const picEvery = +(process.env.SNAP_RACE || new URLSearchParams(query).get("F1CE_QA_SNAP") || 0) * 1000;
// session paths of the crawl (census/menu_graph.json next to tools/, or MENU_GRAPH): each is a way into a race
const sessionRuns = [];
const runSessions = async (which) => {
  const gp = process.env.MENU_GRAPH || new URL("../census/menu_graph.json", import.meta.url).pathname;
  const list = JSON.parse(fs.readFileSync(gp, "utf8")).sessions || [];
  const sel = which === "all" ? list.map((p, i) => [p, i]) : [[list[+which - 1], +which - 1]];
  if (!sel.length || !sel[0][0]) { fail("stuck", { step: "session:" + which, line: `no such session (graph has ${list.length})` }); return; }
  for (const [path, i] of sel) {
    const d0 = st.driveN; st.raceFps = null;
    const ok = sessionRuns.length ? await replay(path) : (await (async () => { for (const n of path) if (!(await pick(n, 60))) return false; return true; })());
    for (const t0 = Date.now(); ok && st.driveN === d0 && !st.failure;) {   // notices on the way to the start: z on quiet screens
      if (Date.now() - t0 > 90000) { fail("stuck", { step: "session:" + path.join(">") }); break; }
      await sleep(500);
      if (Date.now() - t0 > 8000 && Date.now() - st.lastKeyAt > 3000 && Date.now() - st.lastScreenAt > 1000) { await press("z"); }
    }
    const r = st.failure ? null : await race(20, picEvery);
    sessionRuns.push({ n: i + 1, path: path.join(">"), ok: !st.failure, race_fps: r });
    if (st.failure) return;
  }
};

// light: mean luma (0-255, Rec.709) of fixed regions of the game canvas (#screen), as fractions of the frame, median of 5
// frames 0.4 s apart. The verdict is a ratio, lit receivers / sky, so the GPU, the canvas size and the exposure cancel out.
// Grid frame of Instant Race, 1280x720 headless (asphalt_L, asphalt_R, car / sky):
//   Melbourne good 77.9 88.0 167.1 / 164.1 = 0.677   9488e44 shadow maps empty 38.3 43.0 120.8 / 164.1 = 0.411
//   Canada    good 107.8 107.3 172.1 / 188.7 = 0.684                           57.5 53.8 125.7 / 188.7 = 0.419
const LIGHT_REG = { sky: [0.40, 0.02, 0.55, 0.10], asphalt_L: [0.25, 0.56, 0.31, 0.62], asphalt_R: [0.70, 0.56, 0.78, 0.62], car: [0.44, 0.62, 0.56, 0.72] };
// LIGHT_BAND: measured good 0.677 (Melbourne) - 0.684 (Canada), e2e 1080p 0.673; broken shadow maps 0.41. Env LIGHT_BAND=lo,hi.
const LIGHT_BAND = (process.env.LIGHT_BAND || "0.62,0.75").split(",").map(Number), SKY_BAND = [100, 240];   // sky outside its band: not the grid picture (black, menu, loading)
let light = null;
const measureLight = async () => {
  const runs = [];
  for (let i = 0; i < 5 && !st.failure; i++) {
    if (i) await sleep(200);
    runs.push(await page.evaluate((R) => {
      const c = document.getElementById("screen"), W = c.width, H = c.height;
      const g = Object.assign(document.createElement("canvas"), { width: W, height: H }).getContext("2d", { willReadFrequently: true });
      g.drawImage(c, 0, 0);
      const o = {};
      for (const [k, [x0, y0, x1, y1]] of Object.entries(R)) {
        const x = Math.floor(x0 * W), y = Math.floor(y0 * H), w = Math.floor(x1 * W) - x, h = Math.floor(y1 * H) - y;
        const d = g.getImageData(x, y, w, h).data;
        let s = 0; for (let j = 0; j < d.length; j += 4) s += 0.2126 * d[j] + 0.7152 * d[j + 1] + 0.0722 * d[j + 2];
        o[k] = s / (w * h);
      }
      return { ...o, W, H };
    }, LIGHT_REG).catch((e) => { st.log.push(`${now()} [light] ${e.message}`); return null; }));
  }
  const ok = runs.filter(Boolean);
  if (!ok.length) { fail("light", { line: "no canvas readback" }); return; }
  const med = (k) => { const v = ok.map((r) => r[k]).sort((a, b) => a - b); return +v[v.length >> 1].toFixed(1); };
  const reg = Object.fromEntries(Object.keys(LIGHT_REG).map((k) => [k, med(k)]));
  const ratio = +((reg.asphalt_L + reg.asphalt_R + reg.car) / 3 / reg.sky).toFixed(3);
  const skyOk = reg.sky >= SKY_BAND[0] && reg.sky <= SKY_BAND[1], ratioOk = ratio >= LIGHT_BAND[0] && ratio <= LIGHT_BAND[1];
  light = { ok: skyOk && ratioOk, ratio, band: LIGHT_BAND, ...reg, canvas: `${ok[0].W}x${ok[0].H}`, frames: ok.length };
  st.log.push(`${now()} [light] ${JSON.stringify(light)}`);
  if (!light.ok) fail("light", { line: skyOk ? `lit/sky ${ratio} outside ${LIGHT_BAND.join("-")}: scene lighting broken` : `sky ${reg.sky} outside ${SKY_BAND.join("-")}: not the grid picture` });
};

// the wasm linear memory the page created (f1ce.js keeps it private): its byteLength goes into the JSON as wasm_mem_mib,
// the number mobile browsers accept or refuse (kernel.h mem::HOST_END)
await page.evaluateOnNewDocument(() => {
  WebAssembly.Memory = new Proxy(WebAssembly.Memory, { construct(t, a) { const m = Reflect.construct(t, a); globalThis.__fceMem = m; return m; } });
}).catch((e) => st.log.push(`${now()} [mem] ${e.message}`));
// QA_INJECT=<file.js>: a diagnostic script run in the page before the game (e.g. a WebGL call recorder)
if (process.env.QA_INJECT) await page.evaluateOnNewDocument(fs.readFileSync(process.env.QA_INJECT, "utf8"));
if (process.env.QA_WORKER_INJECT) { const src = fs.readFileSync(process.env.QA_WORKER_INJECT, "utf8"); page.on("workercreated", (w) => w.evaluate(src).catch((e) => st.log.push(`${now()} [worker-inject] ${e.message}`))); }
// QA_PACE=1: frame cadence as the player sees it: display refreshes between two frames handed to the canvas during race
// steps (one bucket = smooth: 1 at 60 fps, 2 at 30), plus the cost of picture readbacks on the page thread
if (process.env.QA_PACE) await page.evaluateOnNewDocument(() => {
  const P = globalThis.__pace = { on: false, r: 0, last: null, hist: {}, probes: [] };
  const tr = ImageBitmapRenderingContext.prototype.transferFromImageBitmap;
  ImageBitmapRenderingContext.prototype.transferFromImageBitmap = function (bmp) {
    if (P.on) { if (P.last !== null) P.hist[P.r - P.last] = (P.hist[P.r - P.last] || 0) + 1; P.last = P.r; }
    return tr.call(this, bmp);
  };
  for (const C of [CanvasRenderingContext2D, OffscreenCanvasRenderingContext2D]) {
    const gd = C.prototype.getImageData;
    C.prototype.getImageData = function (...a) {
      const t = performance.now(), r = gd.apply(this, a);
      if (P.on) P.probes.push(performance.now() - t);
      return r;
    };
  }
  const tick = () => { P.r++; requestAnimationFrame(tick); };
  requestAnimationFrame(tick);
});
await page.goto(`${base}?${query}`, { waitUntil: "load", timeout: 60000 }).catch((e) => fail("load", { line: e.message }));
st.lastPicChange = Date.now();
for (const step of expand(sc.steps)) {
  if (st.failure) break;
  st.log.push(`${now()} [step] ${step}`);
  if (step === "@DoStartScreen" || step === "start") {
    const end = Date.now() + (step === "@DoStartScreen" ? 12000 : STEP_S * 1000);
    while (!st.startScreen && !offers()?.items.includes("LoadProfile") && !st.failure && Date.now() < end) {
      if (frozen()) { fail("freeze", { step }); break; }
      await sleep(100);
    }
    if (st.startScreen) await sleep(200);
  }
  else if (step.startsWith("@")) {
    const re = new RegExp(step.slice(1)), from = Math.max(0, st.screens.length - 1), seen = () => st.screens.slice(from).some((s) => re.test(s.items.join("|")));
    for (const end = Date.now() + STEP_S * 1000; !seen() && !st.failure;) {
      if (Date.now() > end) { fail("stuck", { step }); break; }
      await quiet(); await sleep(200); if (!seen()) await press("z");
    }
  }
  else if (step.startsWith("pick:")) { if (!(await pick(step.slice(5), STEP_S))) break; }
  else if (step.startsWith("crawl")) await crawl(+step.slice(6) || 4);
  else if (step === "reload") {   // a second visit: the page starts again on the saves the first visit left in IndexedDB
    st.log.push(`${now()} [step] reload: ${await reboot() ? "main menu" : "stuck"}`);
    if (st.failure) break;
  }
  else if (step.startsWith("wait:")) { const end = Date.now() + +step.slice(5) * 1000; while (Date.now() < end && !st.failure) { if (frozen()) fail("freeze", { step }); await sleep(250); } }
  else if (step === "drive") {
    // the start row is not always where the cursor is, and a key sent while the menu slides is lost: after 8 s with no
    // start, move the cursor one row before pressing again (a wrong row toggles a value and looks exactly like a lost key)
    for (const n0 = st.driveN, t0 = Date.now(), end = Date.now() + STEP_S * 1000; st.driveN === n0 && !st.failure;) {
      if (Date.now() > end) { fail("stuck", { step }); break; }
      if (frozen()) { fail("freeze", { step }); break; }
      await quiet();
      if (st.driveN === n0) {
        if (Date.now() - t0 > 8000 && offers()) await press("ArrowDown");
        await press("z");
      }
    }
  }
  else if (step.startsWith("race:")) {
    const paced = (on) => process.env.QA_PACE && page.evaluate((v) => { if (globalThis.__pace) __pace.on = v; }, on).catch((e) => st.log.push(`${now()} [pace] ${e.message}`));
    // QA_TRACE=<file>: 6 s of the race as a Chrome trace with every thread's CPU samples (read with tools/trace_hot.mjs)
    const trace = process.env.QA_TRACE && (async () => {
      await sleep(10000);
      await page.tracing.start({ path: process.env.QA_TRACE, categories: ["toplevel", "v8", "disabled-by-default-v8.cpu_profiler", "disabled-by-default-devtools.timeline", ...(process.env.QA_TRACE_CATS ? process.env.QA_TRACE_CATS.split(",") : [])] });   // QA_TRACE_CATS=gpu,gpu.angle,...: more
      await sleep(6000); await page.tracing.stop();
    })().catch((e) => st.log.push(`${now()} [trace] ${e.message}`));
    await sleep(process.env.QA_PACE ? 3000 : 0); await paced(true); await race(+step.slice(5), picEvery); await paced(false); await trace;
  }
  else if (step === "finish") { const n0 = st.raceEndN; await until(() => st.raceEndN > n0, FINISH_S, step); }
  else if (step.startsWith("session:")) await runSessions(step.slice(8));
  else if (step === "light") await measureLight();
  else { await quiet(); if (frozen()) fail("freeze", { step }); else await press(step); }
}
clearInterval(sample);

// evidence: last picture always (a step list is long and several start the same way, so the readable head carries a
// hash of the whole list: two runs never overwrite each other's picture and log); on failure, the watchdog and console tail
const pic = `${outDir}/${shotName(which)}.png`;
await shoot(pic);
// the game's own info log (f1ce_recomp.log in the page's FS, index.html Module.fceLogTail): info lines never reach the
// console, so "savedata: ..." and the rest of the HLE's facts live only here. <pic>.fce.log
const fceLog = await page.evaluate((max) => (globalThis.Module && Module.fceLogTail ? Module.fceLogTail(max) : ""), 8 << 20)
  .catch((e) => { st.log.push(`${now()} [fceLog] ${e.message}`); return ""; });
const wasmMem = await page.evaluate(() => globalThis.__fceMem ? globalThis.__fceMem.buffer.byteLength : null)
  .catch((e) => { st.log.push(`${now()} [mem] ${e.message}`); return null; });
// how much of that window the game writes: MiB of 64 KiB pages holding any non-zero word, per region (kernel.h mem::)
const memUsed = await page.evaluate(() => {
  if (!globalThis.__fceMem) return null;
  const a = new Int32Array(globalThis.__fceMem.buffer), P = 16384, out = {};
  const at = [["main", 0], ["data", 0x10000000], ["stacks", 0x12000000], ["hle", 0x13000000], ["user", 0x15000000],
    ["rsx", 0x23000000], ["host", 0x33000000], ["", a.byteLength]];
  for (let r = 0; r + 1 < at.length; r++) {
    let n = 0;
    for (let w = at[r][1] / 4; w < at[r + 1][1] / 4; w += P)
      for (let i = w; i < w + P; i++) if (a[i]) { n++; break; }
    out[at[r][0]] = Math.round(n / 16);
  }
  return out;
}).catch((e) => { st.log.push(`${now()} [mem] ${e.message}`); return null; });
if (process.env.SEED_OUT) {
  const db = await page.evaluate(() => { const d = globalThis.Module?.fceShaderDb?.(); return d ? Array.from(d) : null; })
    .catch((e) => { st.log.push(`${now()} [seed] ${e.message}`); return null; });
  if (db) fs.writeFileSync(process.env.SEED_OUT, Buffer.from(db));
}
const pace = process.env.QA_PACE ? await page.evaluate(() => {
  const p = globalThis.__pace, s = [...p.probes].sort((a, b) => a - b);
  return { refreshes_per_frame: p.hist, probe_n: s.length, probe_ms_p50: s[s.length >> 1], probe_ms_max: s[s.length - 1] };
}).catch((e) => { st.log.push(`${now()} [pace] ${e.message}`); return null; }) : null;
await browser.close();
fs.writeFileSync(pic.replace(/\.png$/, ".log"), st.log.join("\n") + "\n");
if (fceLog) fs.writeFileSync(pic.replace(/\.png$/, ".fce.log"), fceLog);
if (st.failure) st.failure.main = watchdogTail(st).main;
const res = { scenario: which, ok: !st.failure, ...(st.failure || {}), secs: now(), menus: menusOf(st),
              race_fps: st.raceFps, ...(pace ? { pace } : {}), wasm_mem_mib: wasmMem == null ? null : wasmMem / 1048576, mem_used_mib: memUsed,...(workerProbe ? { cpu_throttle: qaCpu, worker_probe: workerProbe } : {}), ...(qaView ? { view: qaView } : {}), ...(sessionRuns.length ? { session_runs: sessionRuns } : {}), ...(crawlRes ? { crawl: crawlRes } : {}), ...(light ? { light } : {}),
              fps_mean: st.fps.length ? +(st.fps.reduce((a, b) => a + b, 0) / st.fps.length).toFixed(1) : null, pic };
console.log(JSON.stringify(res));
process.exit(st.failure ? 1 : 0);
