// Save / replay proof runner: tools/qa.mjs's step language and page state, with two changes that a save cycle needs
// and the shared bot does not have: a 60 ms key hold (a 150 ms hold auto-repeats in this build and moves two menu rows,
// which makes pick: oscillate between the first and last item of a three-row menu) and the reload step walking back to
// the main menu through LoadProfile. Everything else is the shared machinery in tools/_browser.mjs.
//   node tools/saves_qa.mjs <base url> <steps> [out dir]
// Steps: Enter z ArrowDown*4  pick:Name  @regex  wait:S  drive  race:S  reload  sleep:S
// Evidence: <out>/<name>.png, .log (console), .fce.log (the guest's own f1ce_recomp.log, where "savedata:" lives).
// Proof of the plan row "Saves survive a visit and a saved replay plays back" (qa-out/saves/, rerun 2026-12-05). F1TV is
// hidden on a partial set (hle_frontend.cpp H.partial), so serve the whole disc: a copy of the site whose manifest is
// `python3 tools/make_manifest_web.py <dir>/data_manifest.json --manifest all` (PS3_GAME is a link, nothing is copied).
// Four runs, one PROFILE_DIR, each a new browser process; P = wait:12,Enter,@LoadProfile,wait:3,Enter,@SinglePlayer
//   s1  P,dumpfs:before,pick:Options,wait:4,z,wait:4,ArrowUp,wait:2,ArrowRight,wait:2,shot:manual,z,wait:3,Escape,wait:12,dumpfs:confirm
//       (GEARBOX -> MANUAL, CONFIRM, leaving Options runs the game's auto save: USR-DATA d4ac03e5 -> c4717012)
//   s2  P,pick:Options,wait:4,z,wait:4,shot:aids                       (13 files restored, GEARBOX reads MANUAL)
//   r1  QUERY='F1CE_QR_TRACK=silverstone&F1CE_AI_DRIVE=1'
//       P,pick:SinglePlayer,pick:InstantRace,drive,race:30,Enter,wait:3,pick:PAU_RPLYS,wait:6,Enter,wait:3,pick:PAU_SR,wait:25,dumpfs:replay
//       (BCES000054556656561R000, USR-DATA 665656 B)
//   r2  P,pick:Extras,pick:F1TV,wait:4,pick:MEN_F1TV_WR,wait:6,shot:list,z,wait:40,shot:playing   (loads R000, plays it)
import fs from "fs";
import { open, watch, sleep, steps as expand, shotName, qaState, now as clock, qaConsole, watchdogTail, menusOf } from "./_browser.mjs";

const [base, which, outDir = "qa-out"] = process.argv.slice(2);
if (!base || !which) { console.error("usage: node tools/saves_qa.mjs <base url> <steps> [out dir]"); process.exit(2); }
const STUCK_S = +(process.env.STUCK_S || 45), STEP_S = +(process.env.STEP_S || 120);
const query = ["F1CE_SKIP_INTRO=1", "F1CE_LANGUAGE=english", "F1CE_LUA_LOG=1", process.env.QUERY || ""].filter(Boolean).join("&");
fs.mkdirSync(outDir, { recursive: true });

const st = qaState();
const now = () => clock(st);
const say = (l) => st.log.push(l);
const fail = (reason, extra = {}) => { if (!st.failure) st.failure = { reason, t: now(), ...extra }; };
const { browser, page } = await open();
watch(page, (_, t) => qaConsole(st, t, fail), (e) => fail("crash", { line: e.message.slice(0, 300) }));

const offers = () => [...st.screens].reverse().find((s) => s.what === "menu");
// arrows: a 60 ms hold is sampled by two or three game frames and the menu steps two rows, which skips the row we want
// (the eight-row F1TV list); a 12 ms hold is usually one frame but can be missed, and pick: retries. Everything else (z,
// Enter, Escape) needs to be sampled for sure.
const ARROW_MS = +(process.env.ARROW_MS || 12);
const press = async (key, hold) => {
  if (hold === undefined) hold = (key === "ArrowUp" || key === "ArrowDown") ? ARROW_MS : +(process.env.HOLD_MS || 60);
  say(`${now()} [key] ${key}${hold === 60 ? "" : " (" + hold + " ms)"}`);
  await page.keyboard.down(key); await sleep(hold); await page.keyboard.up(key);
  st.lastKeyAt = Date.now();
  if (process.env.SNAP) {
    const n = ++st.keyN;
    setTimeout(() => page.screenshot({ path: `${outDir}/${shotName(which)}-k${n}.jpg`, type: "jpeg", quality: 40 }).catch((e) => say(`${now()} [snap] ${e.message}`)), 1000);
  }
};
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
const frozen = () => Date.now() - Math.max(st.lastPicChange, st.lastScreenAt) > STUCK_S * 1000;
let picErr = 0;
const sample = setInterval(async () => {
  if (Date.now() - st.lastActivityAt < 5000) return;   // logs active: skip periodic CDP GPU readback stalls
  const b = await page.screenshot({ type: "jpeg", quality: 30, clip: { x: 0, y: 0, width: 1280, height: 720 } })
    .catch((e) => { if (!picErr++) say(`${now()} [sample] ${e.message}`); return null; });
  if (!b) return;
  const s = Buffer.from(b).toString("base64");
  if (s !== st.lastPic) { st.lastPic = s; st.lastPicChange = Date.now(); }
}, 1000);
// pick: arrow one row at a time until the game says that row is the highlighted one, then z
const pick = async (want, secs) => {
  if (!(await until(() => offers()?.items.includes(want), secs, "pick:" + want))) return false;
  await quiet();
  const sig = offers().items.join("|");   // the menu we are picking from (it goes away when z is accepted)
  for (let tries = 0; tries < 60 && !st.failure; tries++) {
    const m = offers();
    if (!m || m.items.join("|") !== sig || m.cur === want) break;
    const n = st.screens.length;
    await press(m.items.indexOf(want) > m.items.indexOf(m.cur) ? "ArrowDown" : "ArrowUp");
    for (const end = Date.now() + 1200; st.screens.length === n && Date.now() < end;) await sleep(40);   // a missed 12 ms arrow: press again
    await sleep(150);
  }
  const here = offers();
  if (here && here.items.join("|") === sig && here.cur !== want) { fail("stuck", { step: "pick:" + want, menu: here }); return false; }
  await sleep(300); await press("z"); return true;
};
const race = async (secs) => {
  const n0 = st.fps.length; await page.keyboard.down("w");
  for (const end = Date.now() + secs * 1000; Date.now() < end && !st.failure;) {
    if (frozen()) { fail("freeze", { step: "race" }); break; }
    await sleep(250);
  }
  await page.keyboard.up("w");
  const f = st.fps.slice(n0 + 3);
  if (f.length) st.raceFps = { mean: +(f.reduce((a, b) => a + b, 0) / f.length).toFixed(1), n: f.length };
  return st.raceFps;
};
const shoot = (p) => page.screenshot({ path: p }).catch((e) => say(`${now()} [shot] ${e.message}`));
// every file the guest's file layer holds under /ps3_data/dev_hdd0, with size and a content hash (the virtual HDD)
const dumpfs = async (tag) => {
  const tree = await page.evaluate(() => {
    const out = [];
    const hash = (d) => { let h = 0x811c9dc5; for (let i = 0; i < d.length; i++) { h ^= d[i]; h = Math.imul(h, 0x01000193) >>> 0; } return h.toString(16).padStart(8, "0"); };
    const walk = (p) => {
      let names = []; try { names = FS.readdir(p); } catch (e) { console.warn("[fs] readdir failed", p, e); return; }
      for (const n of names) {
        if (n === "." || n === "..") continue;
        const q = p + "/" + n;
        let st; try { st = FS.stat(q); } catch (e) { console.warn("[fs] stat failed", q, e); continue; }
        if (FS.isDir(st.mode)) walk(q);
        else { let d = new Uint8Array(0); try { d = FS.readFile(q); } catch (e) { console.warn("[fs] read failed", q, e); } out.push(`${q} ${d.length} ${hash(d)}`); }
      }
    };
    walk("/ps3_data/dev_hdd0");
    return out.sort();
  }).catch((e) => [`evaluate failed: ${e.message}`]);
  fs.writeFileSync(`${outDir}/${shotName(which)}.fs-${tag}.txt`, tree.join("\n") + "\n");
  say(`${now()} [fs] ${tag}: ${tree.length} files -> .fs-${tag}.txt`);
  for (const l of tree) say(`${now()} [fs]   ${l}`);
};
// a second visit: the page starts again on what the first visit stored in IndexedDB
const reboot = async () => {
  shoot(`${outDir}/${shotName(which)}-before-reload.png`);
  await page.goto("about:blank").catch((e) => say(`${now()} [blank] ${e.message}`)); await sleep(3000);
  await page.goto(`${base}?${query}`, { waitUntil: "load", timeout: 60000 }).catch((e) => fail("load", { line: e.message }));
  const from = st.screens.length; st.drive = 0; st.lastPicChange = Date.now();
  await until(() => st.log.slice(-600).some((l) => /saves: \d+ files restored/.test(l)), 120, "reload:restore");
  await sleep(10000); await press("Enter");
  for (const end = Date.now() + STEP_S * 1000; !st.failure;) {
    const m = [...st.screens.slice(from)].reverse().find((s) => s.what === "menu"), it = m ? m.items : [];
    if (it.includes("SinglePlayer")) return true;
    if (Date.now() > end) { fail("stuck", { step: "reload:main menu" }); return false; }
    await quiet();
    if (it.includes("LoadProfile")) { if (!(await pick("LoadProfile", 60))) return false; }
    else if (it.includes("CreateProfile")) { if (!(await pick("CreateProfile", 60)) || !(await pick("MSC_CRE", 60))) return false; }
    else await press("z");
  }
  return false;
};

const name = shotName(`saves-${which}`);
const pic = `${outDir}/${name}.png`;
let fceLog = "";
try {
  await page.goto(`${base}?${query}`, { waitUntil: "load", timeout: 60000 }).catch((e) => fail("load", { line: e.message }));
  st.lastPicChange = Date.now();
  for (const step of expand(which)) {
    if (st.failure) break;
    say(`${now()} [step] ${step}`);
    if (step === "@DoStartScreen" || step === "start") {
      const end = Date.now() + (step === "@DoStartScreen" ? 12000 : STEP_S * 1000);
      while (!st.startScreen && !offers()?.items.includes("LoadProfile") && !st.failure && Date.now() < end) {
        if (frozen()) { fail("freeze", { step }); break; }
        await sleep(100);
      }
      if (st.startScreen) await sleep(200);
    }
    else if (step === "savewait") {
      const fromOut = st.outcomes.length;
      if (!(await until(() => st.outcomes.slice(fromOut).includes("success") && offers()?.items.includes("SinglePlayer"), STEP_S, "savewait"))) break;
      await sleep(800);
    }
    else if (step.startsWith("@")) {
      const re = new RegExp(step.slice(1)), from = Math.max(0, st.screens.length - 1), seen = () => st.screens.slice(from).some((s) => re.test(s.items.join("|")));
      for (const end = Date.now() + STEP_S * 1000; !seen() && !st.failure;) {
        if (Date.now() > end) { fail("stuck", { step }); break; }
        await quiet(); await sleep(200); if (!seen()) await press("z");
      }
    }
    else if (step.startsWith("pick:")) { if (!(await pick(step.slice(5), STEP_S))) break; }
    else if (step === "reload") { say(`${now()} [step] reload -> ${(await reboot()) ? "main menu" : "stuck"}`); if (st.failure) break; }
    else if (step.startsWith("shot:")) await shoot(`${outDir}/${shotName(which)}-${step.slice(5)}.png`);
    else if (step.startsWith("dumpfs:")) await dumpfs(step.slice(7));
    else if (step.startsWith("sleep:")) await sleep(+step.slice(6) * 1000);
    else if (step.startsWith("wait:")) { const end = Date.now() + +step.slice(5) * 1000; while (Date.now() < end && !st.failure) { if (frozen()) fail("freeze", { step }); await sleep(250); } }
    else if (step === "drive") {
      for (const n0 = st.driveN, t0 = Date.now(), end = Date.now() + STEP_S * 1000; st.driveN === n0 && !st.failure;) {
        if (Date.now() > end) { fail("stuck", { step }); break; }
        if (frozen()) { fail("freeze", { step }); break; }
        await quiet();
        if (st.driveN === n0) { if (Date.now() - t0 > 8000 && offers()) await press("ArrowDown"); await press("z"); }
      }
    }
    else if (step.startsWith("race:")) await race(+step.slice(5));
    else { await quiet(); if (frozen()) fail("freeze", { step }); else await press(step); }
  }
  await shoot(pic);
  fceLog = await page.evaluate((max) => (globalThis.Module && Module.fceLogTail ? Module.fceLogTail(max) : ""), 16 << 20)
    .catch((e) => { say(`${now()} [fceLog] ${e.message}`); return ""; });
} finally {
  clearInterval(sample);
  await browser.close().catch((e) => say(`${now()} [close] ${e.message}`));
}
fs.writeFileSync(pic.replace(/\.png$/, ".log"), st.log.join("\n") + "\n");
if (fceLog) fs.writeFileSync(pic.replace(/\.png$/, ".fce.log"), fceLog);
if (st.failure) st.failure.main = watchdogTail(st).main;
console.log(JSON.stringify({ steps: which, ok: !st.failure, ...(st.failure || {}), secs: now(), menus: menusOf(st),
                             race_fps: st.raceFps, pic }));
process.exit(st.failure ? 1 : 0);
