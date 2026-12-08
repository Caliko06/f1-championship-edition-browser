// Independent browser check: node tools/shot.mjs <url> <out.png> [seconds]
// Opens the page in headless Chrome for Testing (chrome-bot), waits, prints isolation/WebGL2/console facts, saves a shot.
import { open, watch, sleep, facts } from "./_browser.mjs";

const [url, out = "shot.png", secs = "20"] = process.argv.slice(2);
if (!url) { console.error("usage: node tools/shot.mjs <url> <out.png> [seconds]"); process.exit(2); }

const { browser, page } = await open(process.env.RDP ? [`--remote-debugging-port=${process.env.RDP}`] : []);
const log = [];
watch(page, (type, text) => log.push(`[${type}] ${text}`), (e) => log.push(`[pageerror] ${e.message}`));
page.on("requestfailed", (r) => log.push(`[reqfail] ${r.url()} ${r.failure()?.errorText}`));
const t0 = Date.now();
const shot = (path, opts = {}) => page.screenshot({ path, ...opts }).catch((e) => log.push(`[shot] ${path}: ${e.message}`));
await page.goto(url, { waitUntil: "load", timeout: 60000 }).catch((e) => log.push(`[goto] ${e.message}`));
// KEYS="15:Enter,19:z,40:z:20000" presses key at t seconds (optional hold ms); SHOTS="20,30" saves <out>-<t>.png
const ev = [];
for (const k of (process.env.KEYS || "").split(",").filter(Boolean)) { const [t, key, hold] = k.split(":"); ev.push({ t: +t, key, hold: +(hold || 120) }); }
for (const t of (process.env.SHOTS || "").split(",").filter(Boolean)) ev.push({ t: +t, shot: true });
ev.sort((a, b) => a.t - b.t);
for (const e of ev) {
  const wait = t0 + e.t * 1000 - Date.now();
  if (wait > 0) await sleep(wait);
  if (e.shot) await shot(out.replace(/\.png$/, `-${e.t}.png`));
  // non-blocking: keys can overlap
  else { log.push(`[key] t=${e.t} ${e.key}`); await page.keyboard.down(e.key); setTimeout(() => page.keyboard.up(e.key).catch((err) => log.push(`[key] ${e.key} up: ${err.message}`)), e.hold); }
}
// ROUTE="Enter,z,ArrowDown": menu keys in order, each pressed once the picture has held still (or after 6 s), then
// z until the race (a game line with >= 800 draws per frame); RACE_SECS later the run ends, holding DRIVE ("w") all the
// way; RACE_SHOTS="20,60" saves <out>-r<s>.png that many seconds after the race starts. Timed KEYS drifted with load.
if (process.env.ROUTE) {
  const now = () => ((Date.now() - t0) / 1000).toFixed(1);
  let race = 0;
  page.on("console", (m) => {
    const g = /\[perf\] g .*?fl=(\d+) .*?draws=(\d+)/.exec(m.text());
    if (!race && g && +g[1] > 0 && +g[2] / +g[1] >= 800) { race = Date.now(); log.push(`[race] t=${now()}`); }
  });
  const settle = async () => {   // the same small picture 3 times 400 ms apart
    let prev = "", same = 0, err = 0;
    for (const end = Date.now() + 6000; Date.now() < end && same < 2 && !race;) {
      const b = await page.screenshot({ type: "jpeg", quality: 20, clip: { x: 0, y: 0, width: 1280, height: 640 } })
        .catch((e) => { if (!err++) log.push(`[settle] ${e.message}`); return null; });
      const s = b ? Buffer.from(b).toString("base64") : "";
      same = s && s === prev ? same + 1 : 0; prev = s;
      await sleep(400);
    }
  };
  const press = async (key, hold = 150) => { log.push(`[key] t=${now()} ${key}`); await page.keyboard.down(key); await sleep(hold); await page.keyboard.up(key); };
  // a profile already saved in PROFILE_DIR: the boot loads it, so only ROUTE_SAVED (default "Enter") before the z presses
  for (const end = Date.now() + 30000; Date.now() < end && !log.some((l) => /saves: \d+ files restored/.test(l));) await sleep(250);
  const saved = log.some((l) => /saves: [1-9]\d* files restored/.test(l));
  log.push(`[route] ${saved ? "saved profile" : "new profile"}`);
  for (const key of (saved ? process.env.ROUTE_SAVED || "Enter" : process.env.ROUTE).split(",")) { await settle(); if (race) break; await press(key); }
  for (const end = t0 + Number(secs) * 1000; !race && Date.now() < end;) { await settle(); if (!race) await press("z"); }
  if (!race) { log.push(`[race] none by t=${now()}`); }
  else {
    await page.keyboard.down(process.env.DRIVE || "w");
    for (const s of (process.env.RACE_SHOTS || "").split(",").filter(Boolean).map(Number)) { await sleep(race + s * 1000 - Date.now()); await shot(out.replace(/\.png$/, `-r${s}.png`)); }
    await sleep(race + Number(process.env.RACE_SECS || 60) * 1000 - Date.now());
  }
}
const rest = process.env.ROUTE ? 0 : t0 + Number(secs) * 1000 - Date.now();
if (rest > 0) await sleep(rest);
const got = await facts(page).catch((e) => ({ error: e.message }));
await shot(out);
// EVAL="<js expression>" runs in the page at the end and prints its JSON value
if (process.env.EVAL) console.log("eval: " + JSON.stringify(await page.evaluate(process.env.EVAL).catch((e) => "error " + e.message)));
await browser.close();
import("fs").then((fs) => fs.writeFileSync(out.replace(/\.png$/, ".log"), log.join("\n") + "\n"));   // full console
console.log(JSON.stringify({ url, secs: Number(secs), wall_s: (Date.now() - t0) / 1000, ...got }));
const errs = log.filter((l) => /error|abort|exception|reqfail/i.test(l));
console.log(`console: ${log.length} lines, ${errs.length} error-like`);
for (const l of [...errs.slice(0, 10), "--- last lines ---", ...log.slice(-15)]) console.log(l.slice(0, 300));
// GREP="audio" prints every console line matching it
if (process.env.GREP) for (const l of log.filter((l) => new RegExp(process.env.GREP).test(l))) console.log(l.slice(0, 300));
