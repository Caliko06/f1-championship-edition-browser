// Where the cores go: per-thread CPU self time from a Chrome trace (QA_TRACE=file node tools/qa.mjs ...).
//   node tools/trace_hot.mjs <trace.json> [top N] [function ...]     extra names: who calls them
// Wasm function names need a build linked with --profiling-funcs. Blocking waits are sampled like work, so they are
// counted as idle; task time is the union of each thread's RunTask intervals (covers GPU-process threads).
import fs from "node:fs";
const [file, topArg, ...asked] = process.argv.slice(2);
const ev = JSON.parse(fs.readFileSync(file, "utf8")).traceEvents;
const TOP = +(topArg || 25);
const idle = /^\((idle|program|root)\)$|futex_wait|nanosleep|^__timedwait_cp$|sched_yield/;
const names = new Map(), profiles = new Map(), tasks = new Map();
let t0 = Infinity, t1 = 0;
for (const e of ev) {
  if (e.ts > 0 && e.ph !== "M") { t0 = Math.min(t0, e.ts); t1 = Math.max(t1, e.ts); }
  if (e.ph === "M" && e.name === "thread_name") names.set(`${e.pid}:${e.tid}`, e.args.name);
  if (e.name === "Profile") profiles.set(`${e.pid}:${e.id}`, { key: `${e.pid}:${e.tid}`, nodes: new Map(), self: new Map(), callers: new Map() });
  if (e.name === "ProfileChunk") {
    const p = profiles.get(`${e.pid}:${e.id}`); if (!p) continue;
    const d = e.args.data, c = d.cpuProfile || {};
    for (const n of c.nodes || []) p.nodes.set(n.id, { f: n.callFrame.functionName || n.callFrame.url || "(anonymous)", parent: n.parent });
    (c.samples || []).forEach((id, i) => {
      const us = Math.max(0, d.timeDeltas?.[i] ?? 0), n = p.nodes.get(id) || { f: "?" };
      p.self.set(n.f, (p.self.get(n.f) || 0) + us);
      if (asked.some((a) => n.f.includes(a))) {
        const chain = [];
        for (let k = p.nodes.get(n.parent); k && chain.length < 4; k = p.nodes.get(k.parent)) chain.push(k.f.slice(0, 60));
        const key = `${n.f.slice(0, 40)} <- ${chain.join(" <- ")}`;
        p.callers.set(key, (p.callers.get(key) || 0) + us);
      }
    });
  }
  if (e.ph === "X" && /RunTask$/.test(e.name) && e.dur) {
    const k = `${e.pid}:${e.tid}`; if (!tasks.has(k)) tasks.set(k, []); tasks.get(k).push([e.ts, e.ts + e.dur]);
  }
}
const secs = (t1 - t0) / 1e6, pct = (us) => (100 * us / 1e6 / secs);
const rows = [...profiles.values()].map((p) => ({ ...p, active: [...p.self].filter(([f]) => !idle.test(f)).reduce((a, [, v]) => a + v, 0) }))
  .sort((a, b) => b.active - a.active);
console.log(`window ${secs.toFixed(1)} s; cores busy in wasm/JS: ${(rows.reduce((a, r) => a + pct(r.active), 0) / 100).toFixed(2)}`);
const sum = (maps) => { const m = new Map(); for (const x of maps) for (const [k, v] of x) m.set(k, (m.get(k) || 0) + v); return [...m].sort((a, b) => b[1] - a[1]); };
console.log("\nbusiest threads (percent of a core, top function):");
for (const r of rows.filter((r) => pct(r.active) > 3).slice(0, 14)) {
  const top = [...r.self].filter(([f]) => !idle.test(f)).sort((a, b) => b[1] - a[1]).slice(0, 3).map(([f, v]) => `${f.replace("(anonymous namespace)::", "").slice(0, 34)} ${pct(v).toFixed(0)}`);
  console.log(`  ${pct(r.active).toFixed(0).padStart(4)}%  ${top.join(" | ")}`);
}
console.log("\nhottest functions, all threads:");
for (const [f, v] of sum(rows.map((r) => r.self)).filter(([f]) => !idle.test(f)).slice(0, TOP)) console.log(`  ${pct(v).toFixed(1).padStart(6)}%  ${f.replaceAll("(anonymous namespace)::", "").slice(0, 110)}`);
if (asked.length) {
  console.log("\ncallers:");
  for (const [k, v] of sum(rows.map((r) => r.callers)).slice(0, 25)) console.log(`  ${pct(v).toFixed(1).padStart(6)}%  ${k.replaceAll("(anonymous namespace)::", "")}`);
}
console.log("\nthread task time (percent of a core):");
const union = (iv) => { iv.sort((a, b) => a[0] - b[0]); let s = 0, lo = -1, hi = -1; for (const [a, b] of iv) { if (a > hi) { s += hi - lo; lo = a; hi = b; } else hi = Math.max(hi, b); } return s + hi - lo; };
for (const [k, us] of [...tasks].map(([k, iv]) => [k, union(iv)]).sort((a, b) => b[1] - a[1]).slice(0, 6)) console.log(`  ${pct(us).toFixed(0).padStart(4)}%  ${names.get(k) || k} (${k})`);
