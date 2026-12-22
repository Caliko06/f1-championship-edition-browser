#!/usr/bin/env node
// Player feedback inbox: one local HTML page, newest first, each message joined by sid with that session's crash and
// funnel beacons. Player text and beacon fields are untrusted: links are stripped, everything is escaped, no scripts.
//   node tools/feedback_inbox.mjs [--inbox qa-out-inbox] [--out <file.html>]     local folder (deploy/dev_server.mjs)
//   node tools/feedback_inbox.mjs --r2 [YYYY-MM-DD]                              one UTC day of R2, via read_telemetry.sh
import { execFileSync } from "node:child_process";
import { existsSync, readdirSync, readFileSync, writeFileSync } from "node:fs";
import { homedir } from "node:os";
import { join, resolve } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";
import { parseArgs } from "node:util";

const here = (p) => fileURLToPath(new URL(p, import.meta.url));
const stripLinks = (s) => s.replace(/(?:\b[a-z][a-z0-9+.-]*:\/\/|\b(?:javascript|data|mailto|file):|\bwww\.)\S*/gi, "[link removed]")
  .replace(/\b(?:[a-z0-9-]+\.)+(?:com|net|org|io|cc|ru|cn|xyz|info|gg|ly|me|app|dev|tk|top)\b(?:\/\S*)?/gi, "[link removed]");
export const clean = (v) => stripLinks(String(v ?? "")).replace(/[&<>"']/g, (c) => `&#${c.charCodeAt(0)};`);

function load(dir) {
  const out = [];
  if (!existsSync(dir)) return out;
  for (const name of readdirSync(dir, { recursive: true })) {
    if (!name.endsWith(".json")) continue;
    let o;
    try { o = JSON.parse(readFileSync(join(dir, name), "utf8")); } catch (error) { console.error(`[inbox] skipped ${name}: ${error.message}`); continue; }
    if (!o || typeof o !== "object") continue;
    // <area>/YYYY-MM-DD/HHMMSS-xxxx.json is the arrival time the Worker gave it; the client's t is not trusted for order.
    const m = /(\d{4}-\d\d-\d\d)\/(\d\d)(\d\d)(\d\d)-/.exec(`${dir}/${name}`.replace(/\\/g, "/"));
    out.push({ ...o, _at: m ? `${m[1]} ${m[2]}:${m[3]}:${m[4]}` : "" });
  }
  return out;
}

export function render(root) {
  const all = load(root), of = (f) => all.filter((o) => o.format === f);
  const feedback = of("fce-feedback-1").sort((a, b) => b._at.localeCompare(a._at));
  const crashes = of("fce-crash-1"), funnel = of("fce-funnel-1");
  const rows = feedback.map((f) => {
    const mine = (list) => (f.sid ? list.filter((o) => o.sid === f.sid).sort((a, b) => a._at.localeCompare(b._at)) : []);
    const c = mine(crashes), u = mine(funnel);
    const stop = c.at(-1)?.stop || u.findLast((e) => e.ev === "stop")?.reason || "";
    return { f, c, u, build: f.build || c.at(-1)?.build || u.at(-1)?.build || "?", place: stop ? String(stop).slice(0, 90) : `no crash (${f.where})` };
  });
  const counts = (title, key) => {
    const n = new Map();
    for (const r of rows) n.set(r[key], (n.get(r[key]) || 0) + 1);
    return `<table><tr><th>${title}</th><th>messages</th></tr>${[...n].sort((a, b) => b[1] - a[1])
      .map(([k, v]) => `<tr><td>${clean(k)}</td><td>${v}</td></tr>`).join("")}</table>`;
  };
  const item = ({ f, c, u, build, place }) => {
    const last = c.at(-1), any = last || u.at(-1) || {};
    const browser = [any.os, any.br].filter(Boolean).join(" / ") || f.ua || "unknown browser";
    const facts = [f._at && `${f._at} UTC`, `build ${build}`, `where ${f.where}`, f.state && `state ${f.state}`,
      browser, f.country, `session ${f.sid || "?"}`].filter(Boolean);
    const trail = u.map((e) => e.ev + (e.reason ? ` (${e.reason})` : "")).join(" > ");
    const detail = c.map((x) => `<p class="crash">crash [${clean(x.state)}] ${clean(x.stop)}</p>` +
      (Array.isArray(x.tail) && x.tail.length ? `<details><summary>last log lines</summary><pre>${x.tail.slice(-8).map(clean).join("\n")}</pre></details>` : "")).join("");
    return `<article><p class="text">${clean(f.text)}</p><p class="facts">${facts.map(clean).join(" · ")}</p>` +
      `<p class="facts">stopped: ${clean(place)} · funnel: ${clean(trail || "none")}</p>${detail}</article>`;
  };
  return `<!doctype html><meta charset="utf-8"><meta http-equiv="Content-Security-Policy" content="default-src 'none'; style-src 'unsafe-inline'">
<meta name="viewport" content="width=device-width"><title>FCE feedback inbox</title>
<style>body{font:14px/1.45 system-ui;max-width:920px;margin:20px auto;padding:0 16px;color:#111;background:#fff}
article{border:1px solid #ccc;border-radius:8px;padding:8px 14px;margin:10px 0}.text{font-size:17px;margin:4px 0;overflow-wrap:anywhere}
.facts{color:#555;margin:3px 0;font-size:12px}.crash{color:#a00;margin:4px 0}pre{white-space:pre-wrap;font-size:11px}
table{border-collapse:collapse;margin:8px 16px 8px 0;display:inline-table;vertical-align:top}td,th{border:1px solid #ccc;padding:3px 8px;text-align:left}</style>
<h1>FCE feedback inbox</h1><p>${feedback.length} messages · ${crashes.length} crash reports · ${funnel.length} funnel beacons</p>
${counts("build", "build")}${counts("crash place", "place")}
${rows.map(item).join("\n") || "<p>No feedback yet.</p>"}
`;
}

if (import.meta.url === pathToFileURL(process.argv[1] || "").href) {
  const { values, positionals } = parseArgs({ allowPositionals: true,
    options: { inbox: { type: "string" }, out: { type: "string" }, r2: { type: "boolean", default: false } } });
  let root = values.inbox || here("../qa-out-inbox");
  if (values.r2) {
    const day = positionals[0] || new Date().toISOString().slice(0, 10);
    if (!/^\d{4}-\d\d-\d\d$/.test(day)) throw new Error("day must be YYYY-MM-DD");
    root = values.inbox || join(homedir(), ".cache/fce-telemetry/inbox");
    execFileSync("sh", [here("../deploy/read_telemetry.sh"), day, "--pull", root], { stdio: "inherit" });
  }
  const out = resolve(values.out || join(root, "inbox.html"));
  if (!existsSync(root)) { console.error(`[inbox] no folder ${root}`); process.exit(1); }
  writeFileSync(out, render(root));
  console.log(out);
}
