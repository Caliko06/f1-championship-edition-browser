#!/usr/bin/env node
// Player feedback on the real engine, as a player sends it: node tools/qa_feedback.mjs <url> [outDir]
// Boots to the Main Menu, picks the native FEEDBACK row, types (the game must see no key), sends, reads the confirmation,
// checks the menu still answers. <url> must be a local server: it stores one message that says TEST. Exit 0 = all passed.
import fs from "fs";
import path from "path";
import { open, watch, sleep, qaState, qaConsole, driver } from "./_browser.mjs";

const [base, outDir = "qa-out/feedback"] = process.argv.slice(2);
if (!base || !/^http:\/\/(127\.0\.0\.1|localhost)[:/]/.test(base)) { console.error("usage: node tools/qa_feedback.mjs <http://127.0.0.1:port/> [outDir]"); process.exit(2); }
fs.mkdirSync(outDir, { recursive: true });
const fails = [], lines = [], st = qaState(), t0 = Date.now();
const { browser, page } = await open();
const log = fs.createWriteStream(path.join(outDir, "log.txt"));
watch(page, (_, t) => { lines.push(t); log.write(`${((Date.now() - t0) / 1000).toFixed(1)} ${t}\n`); qaConsole(st, t, () => {}); }, (e) => fails.push(`page error: ${e.message}`));
let closing = false;
const done = async (code) => {   // always closes its browser: a killed run used to leave one behind
  if (closing) return;
  closing = true;
  console.log(JSON.stringify({ ok: !fails.length && code === 0, fails, secs: Math.round((Date.now() - t0) / 1000) }));
  await browser.close().catch((e) => console.error(`[qa] close: ${e.message}`));
  process.exit(fails.length ? 1 : code);
};
setTimeout(() => { fails.push("timeout"); done(2); }, 75_000).unref();
process.on("SIGTERM", () => done(2));
const d = driver(page, st, { outDir, name: "feedback" });
const shot = (f) => page.screenshot({ path: path.join(outDir, f) }).catch((e) => fails.push(`${f}: ${e.message}`));
const until = async (fn, s) => { for (const end = Date.now() + s * 1000; Date.now() < end; await sleep(100)) if (await fn()) return true; return false; };
const menu = async (re) => { for (const end = Date.now() + 45000; Date.now() < end;) { if (re.test(d.offers()?.items.join("|") || "")) return true; await d.quiet(); await d.press("z"); } throw new Error(`no menu ${re}`); };
try {
  await page.goto(`${base}?F1CE_SKIP_INTRO=1&F1CE_LANGUAGE=english&F1CE_LUA_LOG=1`, { waitUntil: "load", timeout: 60000 });
  await until(() => st.startScreen || d.offers()?.items.includes("LoadProfile"), 20); await sleep(300); await d.press("Enter");
  await menu(/LoadProfile/); await d.pick("LoadProfile", 20); await menu(/SinglePlayer/);
  if (!(await d.pick("fbFeedback", 20))) throw new Error("no FEEDBACK row in the Main Menu");
  const boxOpen = () => page.evaluate(() => !document.getElementById("fb").hidden);
  if (!(await until(boxOpen, 5))) throw new Error("the FEEDBACK row opened no text box");
  await shot("1-menu.png");
  const n = st.screens.length;
  await page.keyboard.type("TEST wasd zx: the menu froze once", { delay: 15 });
  if (st.screens.length !== n) fails.push("typing reached the game's menu");
  await shot("2-box.png");
  await page.click("#fb-send");
  if (!(await until(() => page.evaluate(() => /thanks/i.test(document.getElementById("fb-msg").textContent)), 6))) fails.push("not confirmed as sent");
  await shot("3-sent.png");
  if (!(await until(async () => !(await boxOpen()), 4))) fails.push("the box did not close");
  await sleep(300); await d.press("ArrowUp");
  if (!(await until(() => st.screens.length > n, 4))) fails.push("the menu no longer answers after sending");
} catch (e) { fails.push(e.message); await shot("x-stuck.png"); }
await done(0);
