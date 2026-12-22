// shaped cold boot -> straight to an Instant Race (fast player) -> 12 s of race; logs first picture, lazy-bank lines,
// race audio RMS (AnalyserNode on everything that reaches the destination). node race.mjs <site> <port> <rate> <rtt> <label> [query]
import { spawn } from "node:child_process";
import fs from "node:fs"; import os from "node:os"; import path from "node:path";
import { launch, watch, sleep, driver, qaState, qaConsole, makeFail } from "../_browser.mjs";
const [site, port, rate, rtt, label, extra = ""] = process.argv.slice(2);
const srv = spawn("python3", [path.join(path.dirname(new URL(import.meta.url).pathname), "shaped.py"), site, port, rate], { stdio: ["ignore", "ignore", "ignore"] });
const base = `http://127.0.0.1:${port}/`;
for (let i = 0; i < 100; i++) { if (await fetch(base, { method: "HEAD" }).then(r => r.ok, () => false)) break; await sleep(50); }
await fetch(`${base}__shape?rate=${rate}&rtt=${rtt}`);
const prof = fs.mkdtempSync(path.join(os.tmpdir(), "fce-race-"));
const b = await launch([], { userDataDir: prof });
let pic = null; const lines = []; const out = { label };
try {
  const p = await b.newPage(); const st = qaState();
  await p.evaluateOnNewDocument(() => {
    const C = AudioNode.prototype.connect; window.__rms = [];
    AudioNode.prototype.connect = function (dst, ...a) {
      if (dst instanceof AudioDestinationNode && !this.context.__an) {
        const an = this.context.createAnalyser(); an.fftSize = 4096; this.context.__an = an; C.call(this, an);
        const buf = new Float32Array(an.fftSize);
        setInterval(() => { an.getFloatTimeDomainData(buf); let s = 0; for (const v of buf) s += v * v; window.__rms.push([performance.now() / 1000, Math.sqrt(s / buf.length)]); }, 250);
      }
      return C.call(this, dst, ...a);
    };
  });
  watch(p, (_, l) => { qaConsole(st, l, makeFail(st)); fs.appendFileSync(label + ".log", l + "\n"); if (/lazy banks|not filled|frozen|FATAL/.test(l)) lines.push(l.slice(0, 200)); const m = /^\[perf\] first_picture t=([0-9.]+)/.exec(l); if (m && pic === null) pic = +m[1]; }, e => lines.push("pageerror " + String(e.message || e).slice(0, 160)));
  await p.goto(`${base}?F1CE_SKIP_INTRO=1&F1CE_LANGUAGE=english&F1CE_QR_TRACK=silverstone&F1CE_AI_DRIVE=0&F1CE_LUA_LOG=1&F1CE_LOG_CONSOLE=1&${extra}`);
  for (let i = 0; i < 400 && pic === null && !st.failure; i++) await sleep(250);
  out.first_picture_s = pic;
  await sleep(8000); out.title_rms_mean = await p.evaluate(() => { const r = window.__rms.slice(-24).map(x => x[1]); return r.length ? +(r.reduce((a, c) => a + c, 0) / r.length).toFixed(4) : null; });
  const d = driver(p, st); const tNav = Date.now();
  await d.press("Enter");
  for (const key of ["LoadProfile", "SinglePlayer", "InstantRace"]) { for (let k = 0; k < 12 && !d.offers()?.items.includes(key) && !st.failure; k++) { await d.quiet(); await sleep(200); if (!d.offers()?.items.includes(key)) await d.press("z") } if (!await d.pick(key, 5)) break; }
  for (let k = 0; k < 120 && !st.driveN && !st.failure; k++) { await d.quiet(); if (k > 10 && d.offers()) await d.press("ArrowDown"); await d.press("z") }
  out.to_drive_s = (Date.now() - tNav) / 1000; out.drive = st.driveN || null; out.failure = st.failure || null;
  const t0 = await p.evaluate(() => performance.now() / 1000);
  if (st.driveN) await d.race(12);
  await p.screenshot({ path: label + ".race.png", clip: { x: 0, y: 0, width: 1280, height: 720, scale: 0.6 } });
  const rms = (await p.evaluate(() => window.__rms)).filter(([t]) => t > t0 + 2).map(([, r]) => r);
  out.race_rms_mean = rms.length ? +(rms.reduce((a, c) => a + c, 0) / rms.length).toFixed(4) : null; out.rms_n = rms.length;
  clearInterval(d.sample);
} finally { await b.close().catch((e) => console.warn("[race] close:", e?.message || e)); srv.kill(); fs.rmSync(prof, { recursive: true, force: true }); }
out.lines = lines; console.log(JSON.stringify(out)); process.exit(0);
