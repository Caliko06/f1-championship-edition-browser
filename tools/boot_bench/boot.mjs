// cold boot to first picture through shaped.py; prints per-file wire bytes before the picture. node boot.mjs <site> <port> <rateBps> <rttMs> <label>
import { spawn } from "node:child_process";
import fs from "node:fs"; import os from "node:os"; import path from "node:path";
import { launch, watch, sleep } from "../_browser.mjs";
const [site, port, rate, rtt, label] = process.argv.slice(2);
const srv = spawn("python3", [path.join(path.dirname(new URL(import.meta.url).pathname), "shaped.py"), site, port, rate], { stdio: ["ignore", "pipe", "pipe"] });
const bodies = []; let buf = "";
srv.stdout.on("data", d => { buf += d; let i; while ((i = buf.indexOf("\n")) >= 0) { const l = buf.slice(0, i); buf = buf.slice(i + 1); if (l.startsWith("BODY ")) { const f = l.split(" "); bodies.push({ s: +f[1], e: +f[2], n: +f[3], p: f[4] }); } } });
const base = `http://127.0.0.1:${port}/`;
for (let i = 0; i < 100; i++) { if (await fetch(base, { method: "HEAD" }).then(r => r.ok, () => false)) break; await sleep(50); }
await fetch(`${base}__shape?rate=${rate}&rtt=${rtt}`);
const prof = fs.mkdtempSync(path.join(os.tmpdir(), "fce-boot-"));
const b = await launch([], { userDataDir: prof });
let pic = null, crash = null; const t0 = Date.now() / 1000;
try {
  const p = await b.newPage();
  watch(p, (_, l) => { if (process.env.LOG) fs.appendFileSync(process.env.LOG, l + "\n"); const m = /^\[perf\] first_picture t=([0-9.]+)/.exec(l); if (m && pic === null) pic = { page: +m[1], wall: Date.now() / 1000 }; if (/FATAL|abort|notice crash/i.test(l) && !crash) crash = l.slice(0, 200); }, e => { crash = crash || e.message; });
  await p.goto(`${base}?F1CE_SKIP_INTRO=1&F1CE_LANGUAGE=english`);
  for (let i = 0; i < 480 && pic === null && !crash; i++) await sleep(250);
  await sleep(500);
} finally { await b.close(); srv.kill(); fs.rmSync(prof, { recursive: true, force: true }); }
if (process.env.BODIES) fs.writeFileSync(process.env.BODIES, JSON.stringify({ t0, pic, bodies }));
const cut = pic ? pic.wall : Infinity, per = new Map(); let tot = 0;
for (const x of bodies) if (x.s < cut) { const k = x.p.replace(/\?.*$/, "").replace(/\.brc\/\d+$/, ".brc").replace(/^\/PS3_GAME\/USRDIR\//, ""); per.set(k, (per.get(k) || 0) + x.n); tot += x.n; }
const top = [...per].sort((a, b) => b[1] - a[1]).slice(0, 12).map(([k, n]) => `${(n / 1e6).toFixed(1)} ${k}`);
console.log(JSON.stringify({ label, first_picture_s: pic?.page ?? null, crash, wire_mb_before_picture: +(tot / 1e6).toFixed(1), top }));
