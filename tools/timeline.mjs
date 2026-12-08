// Where the seconds go: N pages, each logs every console line with seconds since its own goto; prints milestones.
//   node tools/timeline.mjs <base url> <out dir> <name>=<query> [<name>=<query> ...]   (pages start 3 s apart)
import fs from "fs";
import os from "os";
import path from "path";
import { launch, watch, sleep } from "./_browser.mjs";
const [base, out, ...specs] = process.argv.slice(2);
fs.mkdirSync(out, { recursive: true });
const MARKS = [
  ["firstFrame", /\[perf\] first frame|first frame/i], ["curtain", /curtain (down|hidden)|hideCurtain/i],
  ["bootImg", /\[fce\] boot (EBOOT|ONLINE)/], ["wasmReady", /\[wasm\] (cached|instantiated)|Compiling engine/],
  ["menu", /\[qa\] menu /], ["svmlStart", /svml .*\/start\.svml/i], ["user", /auto-login: submitting/],
  ["home", /ready at unityLocalHome/], ["create1", /svml .*createGameForm\.svml/i], ["create2", /svml .*CreateGameFormG/i],
  ["joinList", /svml .*(ListGames|GameList)/i], ["lobby", /\[net\] lobby ready|svml .*(Master|Peer)Lobby/i],
  ["members2", /\[net\] room members: .*\(10.13.37.2\)/], ["joinNotice", /\[perf\] notice net .* joined the lobby/],
];
const run = async (spec, i) => {
  const [name, q] = spec.split(/=(.*)/s);
  await sleep(i * 3000);
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), `fce-tl-${name}-`));
  process.env.PROFILE_DIR = dir;
  const browser = await launch(["--disk-cache-size=1048576"]);
  const page = await browser.newPage();
  const t0 = Date.now(), got = {}, lines = [], bytes = { n: 0, b: 0 }, urls = {};
  const ranges = [];
  page.on("request", (r) => { const h = r.headers().range; if (h && /\.wad/.test(r.url())) ranges.push(`${((Date.now() - t0) / 1000).toFixed(1)} ${r.url().split("/").pop()} ${h}`); });
  page.on("response", async (r) => { const u = r.url().replace(base, ""); const len = +r.headers()["content-length"] || 0; bytes.n++; bytes.b += len; urls[u.split("?")[0]] = (urls[u.split("?")[0]] || 0) + len; });
  watch(page, (_, t) => {
    const s = ((Date.now() - t0) / 1000).toFixed(1); lines.push(`${s} ${t}`);
    for (const [k, re] of MARKS) if (!(k in got) && re.test(t)) got[k] = +s;
  }, (e) => lines.push(`ERR ${e.message}`));
  await page.goto(`${base}?${q}&F1CE_NET_NAME=${name}`, { waitUntil: "load", timeout: 60000 });
  const until = +(process.env.SECS || 120) * 1000;
  while (Date.now() - t0 < until && !got.lobby && !(process.env.STOP && lines.some((l) => new RegExp(process.env.STOP).test(l)))) await sleep(500);
  await sleep(+(process.env.HOLD || 4) * 1000);
  await page.screenshot({ path: `${out}/${name}.jpg`, type: "jpeg", quality: 50 });
  fs.writeFileSync(`${out}/${name}.log`, lines.join("\n"));
  fs.writeFileSync(`${out}/${name}.ranges`, ranges.join("\n"));
  await browser.close(); fs.rmSync(dir, { recursive: true, force: true });
  const top = Object.entries(urls).sort((a, b) => b[1] - a[1]).slice(0, 8).map(([u, b]) => `${u}:${(b / 1048576).toFixed(1)}`);
  const notices = lines.filter((l) => /\[perf\] notice net|auto-login: submitting/.test(l)).map((l) => l.slice(0, 140));
  return { name, marks: got, notices, httpMB: +(bytes.b / 1048576).toFixed(1), reqs: bytes.n, top };
};
const res = await Promise.all(specs.map(run));
for (const r of res) console.log(JSON.stringify(r));
