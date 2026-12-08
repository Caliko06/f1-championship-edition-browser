// Page -> menu boot pace: which disc reads the guest makes before the first picture, and how far apart.
// Serves build-wasm-web/site, opens it with F1CE_IO_TRACE, prints per-file reads/MB, the gap between sequential
// offline.wad reads and the first second with luma > 5 (the funnel's "run" moment).
// Usage: node tools/boot_io_pace.mjs [seconds=14]
import { spawn } from "node:child_process";
import { launch, watch, sleep } from "./_browser.mjs";

const secs = +(process.argv[2] || 14);
const port = 8900 + Math.floor(Math.random() * 90);
const srv = spawn("python3", ["web/serve.py", "build-wasm-web/site", String(port)], { stdio: "ignore" });
await sleep(1500);
const lines = [];
const b = await launch();
try {
  const p = await b.newPage();
  const t0 = Date.now();
  watch(p, (_, l) => lines.push([(Date.now() - t0) / 1000, l]), () => {});
  await p.goto(`http://127.0.0.1:${port}/?F1CE_SKIP_INTRO=1&F1CE_LANGUAGE=english&F1CE_IO_TRACE=1`);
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
const lit = lines.find(([, l]) => /^\[perf\] t=.* luma=(\d+)/.test(l) && +/luma=(\d+)/.exec(l)[1] > 5);
console.log(`first picture (luma > 5): ${lit ? lit[0].toFixed(1) + " s" : "not within " + secs + " s"}`);
