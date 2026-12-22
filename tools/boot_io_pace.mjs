// Page -> menu boot pace: which disc reads the guest makes before the first picture, and how far apart.
// Serves build-wasm-web/site, opens it with F1CE_IO_TRACE, prints per-file reads/MB, the gap between sequential
// offline.wad reads and the first picture: the page's "[perf] first_picture" line (logged as the curtain lifts, the
// funnel's "run" moment), else the first 1 s "[perf] t=... luma=" tick above 5 (pages before that line, up to 1 s late).
// Gate: exits 1 when the first picture misses BOOT_BUDGET_S (default census/floors.json boot.budget_s) or never appears.
// Last line is a JSON summary.
// Usage: node tools/boot_io_pace.mjs [seconds=14]   env: BOOT_BUDGET_S=<s>  SITE_DIR=<dir>
import fs from "node:fs";
import net from "node:net";
import { spawn } from "node:child_process";
import { launch, watch, sleep } from "./_browser.mjs";

const secs = +(process.argv[2] || 14);
const site = process.env.SITE_DIR || "build-wasm-web/site";
const floors = JSON.parse(fs.readFileSync(new URL("../census/floors.json", import.meta.url), "utf8"));
const budget = +(process.env.BOOT_BUDGET_S || floors.boot?.budget_s || 4.0);
const port = await new Promise((resolve) => {
  const s = net.createServer();
  s.listen(0, "127.0.0.1", () => { const p = s.address().port; s.close(() => resolve(p)); });
});
const srv = spawn("python3", ["web/serve.py", site, String(port), "127.0.0.1"], { stdio: "ignore" });
const base = `http://127.0.0.1:${port}/`;
let up = false;
for (let i = 0; i < 200 && !up; i++) {
  if (srv.exitCode !== null) break;
  up = await fetch(base, { method: "HEAD" }).then((r) => r.ok, () => false);
  if (!up) await sleep(25);
}
if (!up) {
  srv.kill();
  console.log(JSON.stringify({ ok: false, reason: "serve", port }));
  process.exit(2);
}
const lines = [];
const b = await launch();
try {
  const p = await b.newPage();
  const t0 = Date.now();
  watch(p, (_, l) => lines.push([(Date.now() - t0) / 1000, l]), () => {});
  await p.goto(`${base}?F1CE_SKIP_INTRO=1&F1CE_LANGUAGE=english&F1CE_IO_TRACE=1`);
  await sleep(secs * 1000);
} finally { await b.close(); srv.kill(); }

const io = lines.filter(([, l]) => l.startsWith("[io] r ")).map(([t, l]) => { const f = l.split(" "); return { t, url: f[2].replace(/^.*PS3_GAME\//, ""), len: +f[4], wait: +f[5], at: +f[7] }; });
const per = new Map();
for (const r of io) { const e = per.get(r.url) || { n: 0, b: 0, wait: 0, t0: r.t, t1: r.t }; e.n++; e.b += r.len; e.wait += r.wait; e.t1 = r.t; per.set(r.url, e); }
for (const [u, e] of [...per].sort((a, b) => b[1].b - a[1].b).slice(0, 6))
  console.log(`${u}: ${e.n} reads ${(e.b / 1048576).toFixed(1)} MB, guest waited ${e.wait.toFixed(0)} ms in reads, ${e.t0.toFixed(1)}-${e.t1.toFixed(1)} s`);
const wad = io.filter((r) => r.url === "USRDIR/offline.wad");
const gaps = new Map();
for (let i = 1; i < wad.length; i++) { const g = wad[i].at - wad[i - 1].at; gaps.set(g, (gaps.get(g) || 0) + 1); }
console.log("offline.wad gap between reads (ms: count):", [...gaps].sort((a, b) => b[1] - a[1]).slice(0, 5).map(([g, n]) => `${g}:${n}`).join(" "));
const lit = lines.find(([, l]) => /^\[perf\] first_picture t=([0-9.]+)/.test(l)) ||
  lines.find(([, l]) => /^\[perf\] t=.* luma=(\d+)/.test(l) && +/luma=(\d+)/.exec(l)[1] > 5);
const pageT = lit && (/^\[perf\] first_picture t=([0-9.]+)/.exec(lit[1]) || [])[1];
const build = (lines.find(([, l]) => / build=\S+/.test(l))?.[1].match(/ build=(\S+)/) || [])[1] || null;
const firstPictureS = lit ? +lit[0].toFixed(2) : null;
const ok = firstPictureS !== null && firstPictureS <= budget;
console.log(`first picture (${pageT ? "curtain lift" : "luma > 5 tick"}): ${lit ? lit[0].toFixed(2) + " s" : "not within " + secs + " s"}` +
  `${pageT ? ` (page t=${pageT} s)` : ""} (budget ${budget} s)`);
console.log(JSON.stringify({ ok, firstPictureS, pageFirstPictureS: pageT ? +pageT : null, budgetS: budget, build, ioReads: io.length, reason: ok ? null : firstPictureS === null ? "no_picture" : "over_budget" }));
process.exit(ok ? 0 : 1);
