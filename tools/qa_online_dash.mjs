#!/usr/bin/env node
// Online presence in the game's own menus (hle_frontend.cpp H.ol* / H.mp*), as players use it:
//   node tools/qa_online_dash.mjs <url> [outDir]
// Two isolated browsers boot to the Main Menu (title -> LoadProfile -> seeded profile) and must print "[ui] main 1".
// A highlights MULTIPLAYER: the ONLINE NOW table slides in ("[qa] online panel 1"). B opens MULTIPLAYER, walks to the
// DRIVER NAME row (B carries a scripted standard gamepad: its D-pad moves the rows, proof the pad reaches the menu),
// selects it ("[ui] name edit"), types a fresh name on the real keyboard while D-pad, Cross and Circle must change
// nothing, Enter claims it (POST /names/claim), then backs out to the Main Menu on MULTIPLAYER. A opens MULTIPLAYER,
// GRAND PRIX ONLINE, MONACO (the page's launch is held 2.5 s so the GRID row's start lights are shot); B's Main Menu
// must flag A's challenge ("[qa] online challenge <id>:<host>:monaco") and its MULTIPLAYER help sentence; B then opens
// OPTIONS for the title-bar ticker and the nav bar's keycaps. CLIENTS=1: boot + shots only. Exit 0 = every check
// passed; shots + logs land in outDir.
import fs from "fs";
import os from "os";
import path from "path";
import { launch, watch, sleep, withDevServer } from "./_browser.mjs";

const [argUrl, outDir = "qa-out/online-dash"] = process.argv.slice(2);
const N = +(process.env.CLIENTS || 2);
fs.mkdirSync(outDir, { recursive: true });
const fails = [];
const browsers = [];
const profileDirs = [];
let srv = null;
let base = argUrl;
if (!base) {
  srv = await withDevServer(process.env.SITE_DIR || "build-wasm-web/site");
  base = srv.base;
} else if (!base.endsWith("/")) {
  base += "/";
}
const done = async (code) => {
  for (const b of browsers) await b.close().catch((e) => console.error(`[qa] close: ${e.message}`));
  for (const d of profileDirs) fs.rmSync(d, { recursive: true, force: true });
  if (srv) await srv.close().catch((e) => console.error(`[qa] server close: ${e.message}`));
  process.exit(code);
};
setTimeout(() => { console.error("[qa] timeout"); done(2); }, 360_000).unref();

async function client(name, pad = false) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), `fce-dash-${name}-`));
  profileDirs.push(dir);
  const browser = await launch([], { userDataDir: dir });
  browsers.push(browser);
  const page = await browser.newPage();
  // a standard-mapping pad the page's own poll (host_web.cpp web_pad) reads every frame; window.__qaPad(i, on) holds button i
  if (pad) await page.evaluateOnNewDocument(() => {
    const up = () => ({ pressed: false, touched: false, value: 0 });
    const gp = { id: "qa-pad (STANDARD GAMEPAD)", index: 0, connected: true, mapping: "standard", timestamp: 0, axes: [0, 0, 0, 0],
      buttons: Array.from({ length: 17 }, up), vibrationActuator: null };
    window.__qaPad = (i, on) => { gp.buttons[i] = { pressed: on, touched: on, value: on ? 1 : 0 }; gp.timestamp = performance.now(); };
    Object.defineProperty(Navigator.prototype, "getGamepads", { configurable: true, value: () => [gp, null, null, null] });
  });
  const st = { name, t0: Date.now(), lines: [], menus: [], startScreen: false };
  const log = fs.createWriteStream(path.join(outDir, `${name}.log`));
  watch(page, (_, t) => {
    st.lines.push(t);
    log.write(`${((Date.now() - st.t0) / 1000).toFixed(1)} ${t}\n`);
    const m = /^\[qa\] menu (.*)@(.*)/.exec(t);
    if (m) st.menus.push({ items: m[1].split("|"), cur: m[2] });
    else if (/^\[qa\] outcome DoStartScreen\b/.test(t)) st.startScreen = true;
  }, (e) => st.lines.push(`[pageerror] ${e.message}`));
  const until = async (fn, s, what) => {
    for (const end = Date.now() + s * 1000; Date.now() < end; await sleep(120)) if (await fn()) return true;
    throw new Error(`${name}: timeout waiting for ${what}`);
  };
  const press = async (k, ms = 80) => { await page.keyboard.down(k); await sleep(ms); await page.keyboard.up(k); };
  const last = () => st.menus[st.menus.length - 1];
  const seen = (re, from = 0) => st.lines.slice(from).some((l) => re.test(l));
  // press k until a new log line matches re (the game drops presses during its own transitions)
  const pressFor = async (k, re, what, tries = 6) => {
    const from = st.lines.length;
    for (let i = 0; i < tries; i++) {
      await press(k, k.startsWith("Arrow") ? 40 : 90);
      for (const end = Date.now() + 900; Date.now() < end; await sleep(60)) if (seen(re, from)) return;
    }
    throw new Error(`${name}: ${k} never gave ${what}`);
  };
  // highlight a row by its outcome name (from the "[qa] menu" lines), then (pick) select it until the menu changes
  const goTo = async (want) => {
    await until(() => last()?.items.includes(want), 25, want);
    await sleep(1100);
    for (let i = 0; i < 12 && last().cur !== want; i++) {
      await press(last().items.indexOf(want) > last().items.indexOf(last().cur) ? "ArrowDown" : "ArrowUp", 40);
      await sleep(350);
    }
    if (last().cur !== want) throw new Error(`${name}: could not highlight ${want}`);
  };
  const pick = async (want) => {
    await goTo(want);
    const n = st.menus.length;
    for (let i = 0; i < 4 && st.menus.length === n; i++) { await press("z"); await sleep(1200); }
  };
  await page.goto(`${base}?F1CE_SKIP_INTRO=1&F1CE_LANGUAGE=english&F1CE_LUA_LOG=1&F1CE_AI_DRIVE=0`, { waitUntil: "load", timeout: 60000 });
  await sleep(1500);
  await page.screenshot({ path: path.join(outDir, `${name}-loader.png`) });
  let lastEnter = 0;
  await until(async () => {
    if (last()?.items.includes("LoadProfile")) return true;
    if ((st.startScreen || Date.now() - st.t0 > 8000) && Date.now() - lastEnter > 1200) { lastEnter = Date.now(); await press("Enter"); }
    return false;
  }, 90, "profile menu");
  await pick("LoadProfile");
  await until(() => last()?.items.some((x) => /^BCES00005/.test(x)), 20, "profile list");
  await pick(last().items.find((x) => /^BCES00005/.test(x)));
  await until(() => last()?.items.includes("MultiPlayer"), 60, "Main Menu");
  await until(() => seen(/^\[ui\] main 1/), 20, "[ui] main 1");
  const padPress = async (i, ms = 70) => { await page.evaluate((b) => window.__qaPad(b, true), i); await sleep(ms); await page.evaluate((b) => window.__qaPad(b, false), i); };
  const lastUi = () => [...st.lines].reverse().find((l) => /^\[ui\] main [01]/.test(l)) || "";
  return { name, browser, page, st, until, press, pressFor, seen, goTo, pick, padPress, last, lastUi };
}

const shot = (c, f) => c.page.screenshot({ path: path.join(outDir, f) }).catch((e) => fails.push(`${f}: ${e.message}`));
try {
  const cs = await Promise.all(Array.from({ length: N }, (_, i) => client(String.fromCharCode(97 + i), i === 1)));
  const [a, b] = cs;
  await sleep(2500);
  const players = await a.page.evaluate(() => fetch("/rooms", { cache: "no-store" }).then((r) => r.json()).then((j) => j.players).catch(() => -1));
  console.log(`[qa] server players=${players}`);
  await shot(a, "a-main.png");
  // A: MULTIPLAYER highlighted -> the ONLINE NOW table (no race yet)
  await a.goTo("MultiPlayer");
  await a.until(() => a.seen(/^\[qa\] online panel 1/), 6, "ONLINE NOW on MULTIPLAYER");
  await sleep(800);
  await shot(a, "a-main-mp.png");
  if (N >= 2) {
    if (players < 2) fails.push(`/rooms counts ${players} drivers online, want >= 2`);
    // B: MULTIPLAYER -> DRIVER NAME, claim a fresh name
    const nick = `Qa${Date.now() % 100000}`;
    await b.pick("MultiPlayer");
    await b.until(() => b.seen(/^\[qa\] multiplayer open/) && b.last()?.items.includes("mpName"), 20, "Multiplayer screen with DRIVER NAME");
    await b.until(() => b.lastUi() === "[ui] main 1", 6, "[ui] main 1 on the Multiplayer screen");
    await sleep(900);
    await shot(b, "b-mp.png");
    // Main Menu -> Multiplayer is one screen for the page: no "[ui] main 0" in between (it would end a name edit)
    const opened = b.st.lines.findIndex((l) => /^\[qa\] multiplayer open/.test(l));
    if (b.seen(/^\[ui\] main 0/, opened)) fails.push("[ui] main 0 flickered while the Multiplayer screen opened");
    // the pad reaches the rows: D-pad Down / Up move them
    let from = b.st.lines.length;
    await b.padPress(13);
    await b.until(() => b.seen(/^\[qa\] menu .*@mpGP/, from), 4, "pad D-pad Down -> GRAND PRIX ONLINE");
    from = b.st.lines.length;
    await b.padPress(12);
    await b.until(() => b.seen(/^\[qa\] menu .*@mpPrac/, from), 4, "pad D-pad Up -> FREE PRACTICE ONLINE");
    await b.goTo("mpName");
    await b.pressFor("z", /^\[ui\] name edit/, "[ui] name edit");
    await sleep(400);
    for (const ch of nick) { await b.press(ch, 30); await sleep(60); }
    // while the field is open the pad changes nothing
    from = b.st.lines.length;
    for (const btn of [12, 13, 0, 13, 1]) { await b.padPress(btn); await sleep(350); }
    await sleep(600);
    const moved = b.st.lines.slice(from).filter((l) => /^\[qa\] (menu|select|multiplayer|online launch)|^\[ui\] (main 0|name edit)/.test(l));
    if (moved.length) fails.push(`pad input leaked while editing the name: ${moved.slice(0, 3).join(" | ")}`);
    console.log(`[qa] pad during edit: ${moved.length ? "LEAKED" : "ignored"} (D-pad Up/Down, Cross, Circle)`);
    await shot(b, "b-edit.png");
    await b.press("Enter");
    await b.until(() => b.page.evaluate(() => { try { return JSON.parse(localStorage.getItem("fce_name_v1") || "null")?.name || ""; } catch { return ""; } })
      .then((n) => n === nick), 12, `claimed name ${nick}`);
    await sleep(900);
    await shot(b, "b-claimed.png");
    const leaked = b.st.lines.some((l) => /F1CE_KB_ON|keyboard typing mode ON/.test(l));
    if (leaked) fails.push("the game's own keyboard opened during the name edit");
    // B: back to the Main Menu, MULTIPLAYER highlighted
    from = b.st.lines.length;
    await b.pressFor("Escape", /^\[qa\] menu SinglePlayer\|/, "back on the Main Menu");
    await b.goTo("MultiPlayer");
    await b.until(() => b.seen(/^\[qa\] online panel 1/, from), 6, "B's ONLINE NOW");
    await sleep(800);
    await shot(b, "b-main-idle.png");
    // A: MULTIPLAYER -> GRAND PRIX ONLINE -> MONACO (launch held 2.5 s, QA only)
    await a.pick("MultiPlayer");
    await a.until(() => a.last()?.items.includes("mpGP"), 20, "Multiplayer screen");
    await a.pick("mpGP");
    await a.goTo("mpT3");
    await a.page.evaluate(() => { const f = window.fceNativeLaunch; window.fceNativeLaunch = (s) => { setTimeout(() => f(s), 2500); }; });
    await a.pressFor("z", /^\[qa\] online launch gp:monaco:gp-lobby:host:7/, "challenge launch");
    await sleep(150);
    await shot(a, "a-lights.png");
    await a.until(() => a.seen(/^\[qa\] online lights out/), 3, "lights out");
    await shot(a, "a-lightsout.png");
    // B: the challenge lands on its Main Menu
    await b.until(() => b.seen(/^\[qa\] online challenge /), 25, "challenge on B's Main Menu");
    await shot(b, "b-challenge-in.png");   // the badge flashing as it lands
    await sleep(900);
    await shot(b, "b-main-chal.png");
    const line = b.st.lines.find((l) => /^\[qa\] online challenge /.test(l));
    console.log(`[qa] b ${line}`);
    if (!/monaco/i.test(line)) fails.push(`B's challenge is not A's Monaco GP: ${line}`);
    const help = [...b.st.lines].reverse().find((l) => /^\[qa\] online help /.test(l)) || "";
    console.log(`[qa] b ${help}`);
    if (!/CHALLENGES YOU - GRAND PRIX MONACO .* - SELECT MULTIPLAYER TO JOIN/.test(help)) fails.push(`B's MULTIPLAYER help is not the challenge: ${help}`);
    // A is now reloading into ONLINE.BIN as the host: its page must still count as online (index.html's early
    // /rooms/stream presence socket), or B reads "1 ONLINE" next to "ALO CHALLENGES YOU".
    let during = 0;
    for (const end = Date.now() + 8000; Date.now() < end && during < 2; await sleep(400)) {
      during = await b.page.evaluate(() => fetch("/rooms", { cache: "no-store" }).then((r) => r.json()).then((d) => d.players | 0));
    }
    console.log(`[qa] players while A boots the online image: ${during}`);
    if (during < 2) fails.push(`/rooms counts ${during} drivers while A hosts the challenge, want >= 2`);
    // B: another menu (OPTIONS): the title-bar ticker and the nav bar's keycaps
    await b.pick("Options");
    await b.until(() => b.lastUi() === "[ui] main 0", 6, "[ui] main 0 on OPTIONS");
    await sleep(1500);
    await shot(b, "b-ticker.png");
  }
  for (const c of cs) {
    const bad = c.st.lines.filter((l) => /FATAL|Aborted\(|unprotected Lua error|pageerror|Lua patch failed|Quit Game error/.test(l));
    if (bad.length) fails.push(`${c.name}: ${bad[0].slice(0, 220)}`);
    console.log(`[qa] ${c.name}: ${c.st.lines.filter((l) => /^\[qa\] online (init|art)/.test(l)).join(" | ")}`);
  }
} catch (e) {
  fails.push(e.message);
}
console.log(fails.length ? `[qa] FAIL\n  ${fails.join("\n  ")}` : "[qa] PASS");
await done(fails.length ? 1 : 0);
