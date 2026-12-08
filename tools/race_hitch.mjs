// Frame pacing where a race begins: Instant Race (Silverstone, or TRACK=) from page load to 5 s after the car is driven, one browser
// per visit on a given profile dir (cold = empty dir, warm = the same dir again). Every presented frame is timed in the
// page; two windows are scored: "grid" = 5 s from the first program burst after the track loaded (the Grid setup scene,
// rsx_gl.cpp 'rsx: program burst') and "race" = 5 s from '[qa] drive 1' (the cockpit start).
//   node tools/race_hitch.mjs <base url> <out dir> <visit name> <profile dir>     (TRACE=1: Chrome trace of both windows)
// Prints one JSON line: per window frames, worst ms, frames over 33.4 ms (< 30 fps) and over 50 ms.
import fs from "fs";
import { launch, watch, sleep } from "./_browser.mjs";
const [base, out, name, prof] = process.argv.slice(2);
fs.mkdirSync(out, { recursive: true });
process.env.PROFILE_DIR = prof;
const q = (process.env.XQ ? process.env.XQ + "&" : "") + "F1CE_SKIP_INTRO=1&F1CE_LANGUAGE=english&F1CE_LUA_LOG=1&F1CE_QR_TRACK=" + (process.env.TRACK || "silverstone") + "&F1CE_AI_DRIVE=0";
const browser = await launch();
const page = await browser.newPage();
const t0 = Date.now(), T = () => (Date.now() - t0) / 1000;
const lines = [], marks = {}, mark = (k) => { if (!(k in marks)) { marks[k] = +T().toFixed(2); lines.push(`${T().toFixed(2)} [rh] ${k}`); } };
await page.evaluateOnNewDocument(() => {   // every presented frame (index.html present(): bitmap to the page canvas)
  globalThis.__rhFrames = [];
  const rec = (f) => function (b, ...a) { if (b instanceof ImageBitmap) globalThis.__rhFrames.push(performance.now()); return f.call(this, b, ...a); };
  ImageBitmapRenderingContext.prototype.transferFromImageBitmap = rec(ImageBitmapRenderingContext.prototype.transferFromImageBitmap);
  CanvasRenderingContext2D.prototype.drawImage = rec(CanvasRenderingContext2D.prototype.drawImage);
});
const screens = []; let lastScreen = 0, drive = 0, lastKey = 0, tracing = false;
const trace = async (on) => {
  if (!process.env.TRACE || on === tracing) return;
  tracing = on;
  if (on) await page.tracing.start({ path: `${out}/${name}.trace.json`, categories: ["-*", "gpu", "gpu.angle", "gpu.service", "toplevel", "disabled-by-default-gpu.service", "disabled-by-default-gpu.angle"] });
  else await page.tracing.stop();
};
watch(page, (_, t) => {
  lines.push(`${T().toFixed(2)} ${t}`);
  if (process.env.VERBOSE && /^\[qa\]|program burst|prelink/.test(t)) console.error(`${T().toFixed(2)} ${t.slice(0, 160)}`);
  let r;
  if ((r = /^\[qa\] (menu|select) (.*)@(.*)/.exec(t))) { screens.push({ what: r[1], items: r[2].split("|"), cur: r[3] }); lastScreen = Date.now(); }
  if (/^\[qa\] drive 1|ai drive: F1CE_AI_DRIVE/.test(t)) { drive = 1; mark("drive"); }
  if (/rsx: program burst/.test(t) && "instantRacePressed" in marks) mark(("grid" in marks) ? "burst" + Object.keys(marks).length : "grid");
}, (e) => lines.push(`${T().toFixed(2)} ERR ${e.message}`));
const press = async (k) => { lines.push(`${T().toFixed(2)} [key] ${k}`); if (process.env.VERBOSE) console.error(`${T().toFixed(2)} [key] ${k}`); await page.keyboard.down(k); await sleep(120); await page.keyboard.up(k); lastKey = Date.now(); };
const menu = () => [...screens].reverse().find((s) => s.what === "menu");
const waitFor = async (cond, secs, what, every) => {
  for (const end = Date.now() + secs * 1000; Date.now() < end; await sleep(100)) { if (cond()) return true; if (every) await every(); }
  lines.push(`${T().toFixed(2)} [rh] STUCK ${what}`); return false;
};
const pick = async (want) => {
  if (!(await waitFor(() => menu()?.items.includes(want), 120, "pick:" + want))) return false;
  await waitFor(() => Date.now() - lastScreen > 500, 5);
  for (let i = 0; menu().cur !== want && i < 20; i++) {
    const m = menu(), n = screens.length; await press(m.items.indexOf(want) > m.items.indexOf(m.cur) ? "ArrowDown" : "ArrowUp");
    await waitFor(() => screens.length > n, 3);
  }
  const n = screens.length; await press("z");
  for (let i = 0; i < 4 && !(await waitFor(() => screens.length > n || drive, 2.5)); i++) await press("z");
  return true;
};
await page.goto(`${base}?${q}`, { waitUntil: "load", timeout: 120000 });
await waitFor(() => screens.length > 0, 180, "profile menu", async () => { if (Date.now() - lastKey > 700) await press("Enter"); });
await pick("LoadProfile");
// the seeded profiles' page (falonso first): z once; after '[qa] profile_pick' the game loads the profile, keys there
// reopen the picker, so none until the main menu (then z on quiet screens, for notices)
let picked = 0;
await waitFor(() => menu()?.items.includes("SinglePlayer"), 120, "main menu", async () => {
  if (lines.some((l) => / \[qa\] profile_pick/.test(l))) { if (!picked++) lastKey = Date.now() + 15000; }
  if (Date.now() - lastKey > 1200 && Date.now() - lastScreen > 1000) await press("z");
});
await pick("SinglePlayer");
await pick("InstantRace");
mark("instantRacePressed");
await trace(true);
// START RACE, then the Grid setup scene: z on quiet screens until the car is driven. The grid window gets 5 s without keys.
await waitFor(() => drive, 240, "drive", async () => {
  if ("grid" in marks && T() - marks.grid < 6) return;
  if (Date.now() - lastKey > 2500 && Date.now() - lastScreen > 1500) await press("z");
});
await sleep(6000);
await trace(false);
const { frames, origin } = await page.evaluate(() => ({ frames: globalThis.__rhFrames, origin: performance.timeOrigin }));
if (process.env.SEED_OUT) {   // the program database this visit ends with (serve it as <site>/shader_seed.bin)
  const db = await page.evaluate(() => { const d = globalThis.Module?.fceShaderDb?.(); return d ? Array.from(d) : null; });
  if (db) fs.writeFileSync(process.env.SEED_OUT, Buffer.from(db));
  lines.push(`${T().toFixed(2)} [rh] seed ${db ? db.length : 0} bytes`);
}
fs.writeFileSync(`${out}/${name}.log`, lines.join("\n") + "\n");
await browser.close();
const ft = frames.map((f) => (origin + f - t0) / 1000);   // seconds on T()'s clock
fs.writeFileSync(`${out}/${name}.frames.json`, JSON.stringify(ft.map((x) => +x.toFixed(4))));
const score = (from) => {
  if (from == null) return null;
  const gaps = [];
  for (let i = 1; i < ft.length; i++) if (ft[i] > from && ft[i] <= from + 5) gaps.push((ft[i] - ft[i - 1]) * 1000);
  return { at: from, frames: gaps.length, worst_ms: +Math.max(0, ...gaps).toFixed(1), over33: gaps.filter((g) => g > 33.4).length,
           over50: gaps.filter((g) => g > 50).length, sum_over50_ms: +gaps.filter((g) => g > 50).reduce((a, b) => a + b, 0).toFixed(0) };
};
// the grid mark is a console line (arrives after the frame that issued the burst): the window opens 0.5 s earlier
console.log(JSON.stringify({ name, marks, grid: score(marks.grid != null ? marks.grid - 0.5 : null), race: score(marks.drive != null ? marks.drive - 0.5 : null) }));
