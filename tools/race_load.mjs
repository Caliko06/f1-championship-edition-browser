// Race load on a link: Instant Race START -> grid -> START RACE -> race, frames every ~200 ms + F1CE_IO_TRACE guest reads.
//   node tools/race_load.mjs <label> [extra query] [base url]    (MENUWAIT=ms on the Main Menu, default 20000)
//   node tools/race_load_ana.mjs <label>...                      (SELECT->grid, START RACE->race HUD, guest IO wait)
import { open, watch, sleep, qaState, now, qaConsole, driver } from "./_browser.mjs";
import fs from "fs";
const [label, extra, base = "http://127.0.0.1:8093/"] = process.argv.slice(2);
const out = `qa-out/race_load/${label}`; fs.rmSync(out, { recursive: true, force: true }); fs.mkdirSync(out, { recursive: true });
const st = qaState(); const { browser, page } = await open();
const { fail, offers, press, quiet, pick, until } = driver(page, st, { outDir: out, name: label });
let T0 = 0; const log = [];
watch(page, (_, t) => { qaConsole(st, t, fail); if (/^\[io\] r|warm|\[qa\]|FCE disc|track/i.test(t)) log.push(`${T0 ? ((Date.now() - T0) / 1000).toFixed(2) : "pre " + now(st)} ${t.slice(0, 220)}`); }, e => log.push("ERR " + e.message));
await page.goto(`${base}?F1CE_SKIP_INTRO=1&F1CE_LANGUAGE=english&F1CE_LUA_LOG=1&F1CE_QR_TRACK=silverstone&F1CE_AI_DRIVE=0&F1CE_IO_TRACE=1${extra || ""}`, { waitUntil: "load", timeout: 90000 });
await sleep(12000);
for (let i = 0; i < 40 && !offers()?.items.includes("LoadProfile"); i++) { if (i % 4 == 0) await press("Enter"); await sleep(1500); }
await pick("LoadProfile", 60); await sleep(2500); await press("z");
await until(() => offers()?.items.includes("SinglePlayer"), 120, "main");
await sleep(+(process.env.MENUWAIT ?? 20000));
await pick("SinglePlayer", 30); await pick("InstantRace", 30); await sleep(1500); await quiet();
const shots = async (phase, secs) => {
  const t0 = Date.now();
  for (let k = 0; Date.now() - t0 < secs * 1000; k++) {
    const t = (Date.now() - T0) / 1000;
    const b = await page.screenshot({ type: "jpeg", quality: 40 }).catch(() => null);
    if (b) fs.writeFileSync(`${out}/${phase}_${String(k).padStart(3, "0")}_${t.toFixed(2)}.jpg`, b);
    await sleep(150);
  }
};
T0 = Date.now(); log.push("0.00 SELECT"); await press("z");
await shots("g", 40);
await quiet(); const tS = (Date.now() - T0) / 1000; log.push(`${tS.toFixed(2)} START RACE`); await press("z");
await shots("r", 35);
fs.writeFileSync(`${out}/log.txt`, log.join("\n")); await browser.close(); process.exit(0);
