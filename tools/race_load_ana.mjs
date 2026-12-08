// per run: grid visible (first g frame from which every frame matches the last g frame), race picture (first r frame
// from which every frame differs from both the grid and the loading picture: see diffs), guest IO wait per phase.
import fs from "fs"; import { execFileSync } from "child_process";
const W = 32, H = 18;
const frames = (dir, ph) => {
  const names = fs.readdirSync(dir).filter(n => n.startsWith(ph + "_") && n.endsWith(".jpg")).sort();
  const raw = execFileSync("ffmpeg", ["-loglevel", "error", "-pattern_type", "glob", "-i", `${dir}/${ph}_*.jpg`, "-vf", `scale=${W}:${H},format=gray`, "-f", "rawvideo", "-"], { maxBuffer: 1 << 28 });
  return names.map((n, i) => ({ t: +n.split("_")[2].replace(".jpg", ""), px: raw.subarray(i * W * H, (i + 1) * W * H) }));
};
const d = (a, b, x0 = 0, x1 = W, y0 = 0, y1 = H) => { let s = 0, n = 0; for (let y = y0; y < y1; y++) for (let x = x0; x < x1; x++, n++) s += Math.abs(a[y * W + x] - b[y * W + x]); return s / n; };
const GRID = [0, 12, 4, 17], COCKPIT = [10, 22, 12, 18];   // grid setup menu panel; the in-car cockpit + HUD dials
for (const run of process.argv.slice(2)) {
  const dir = `qa-out/race_load/${run}`, g = frames(dir, "g"), r = frames(dir, "r");
  const lastG = g[g.length - 1].px; let gi = g.length - 1; gi = g.findIndex(f => d(f.px, lastG, ...GRID) < 8);
  // race: the race picture is not static; it starts at the first r frame after the last frame that matches a loading
  // picture (a frame that stays the same for >= 1 s and differs from the grid)
  const seq = r.map((f, i) => ({ t: f.t, dg: d(f.px, lastG), dp: i ? d(f.px, r[i - 1].px) : 0 }));
  const log = fs.existsSync(`${dir}/log.txt`) ? fs.readFileSync(`${dir}/log.txt`, "utf8").split("\n") : [];
  const tStart = +(log.find(l => /START RACE/.test(l)) || "0").split(" ")[0];
  const io = (a, b) => { const by = {}; let n = 0, w = 0;
    for (const l of log) { const m = /^([\d.]+) \[io\] r (\S+) (\d+) (\d+) ([\d.]+) (\w)/.exec(l); if (!m || +m[1] < a || +m[1] > b) continue;
      const f = m[2].split("/").pop(), ms = +m[5]; n++; w += ms; const e = by[f] ||= { n: 0, ms: 0, net: 0 }; e.n++; e.ms += ms; if (/[nfx]/.test(m[6])) e.net++; }
    return `${n} reads, wait ${(w / 1000).toFixed(1)} s: ` + Object.entries(by).sort((x, y) => y[1].ms - x[1].ms).slice(0, 5).map(([f, e]) => `${f} ${e.n}r/${e.net}net ${(e.ms / 1000).toFixed(1)}s`).join(", "); };
  const mean = (p) => p.reduce((a, b) => a + b, 0) / p.length, lastR = r[r.length - 1].px;
  if (process.env.TRACE) console.log('  r0..: ' + r.slice(0, 14).map(f => `${(f.t - tStart).toFixed(1)}:g${d(f.px, lastG, ...GRID).toFixed(0)}/c${d(f.px, lastR, ...COCKPIT).toFixed(0)}/m${mean(f.px).toFixed(0)}`).join(' '));
  const ri = r.findIndex(f => d(f.px, lastR, ...COCKPIT) < 30 && d(f.px, lastG, ...GRID) > 30);
  console.log(`${run}: SELECT->grid ${g[gi].t.toFixed(2)} s; START RACE->race HUD ${(r[ri].t - tStart).toFixed(2)} s (prev frame ${(r[Math.max(0, ri - 1)].t - tStart).toFixed(2)})`);
  if (process.env.TRACE) console.log("  r trace t:dg/dp " + seq.filter((_, i) => i % 3 == 0).map(s => `${(s.t - tStart).toFixed(1)}:${s.dg.toFixed(0)}/${s.dp.toFixed(0)}`).join(" "));
  console.log("  io select->grid: " + io(0, g[gi].t)); console.log("  io race: " + io(tStart, 1e9));
}
