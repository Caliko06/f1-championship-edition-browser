#!/usr/bin/env node
// Dedicated headless public lobby host for FCE Online (https://f1champs.cc/).
// Opens a multiplayer lobby with AI rivals and auto-starts AUTO_START_S seconds after a peer joins.
// Usage: node tools/online_lobby_host.mjs [base_url]  (env: HOST_NAME, AUTO_START_S, OUT_SHOT)

import fs from "fs";
import { open, sleep } from "./_browser.mjs";

const BASE_URL = (process.argv[2] || "https://f1champs.cc/").replace(/\/?$/, "/");
const HOST_NAME = process.env.HOST_NAME || "F1Champs";
const AUTO_START_S = Number(process.env.AUTO_START_S ?? 20);
const OUT_SHOT = process.env.OUT_SHOT || "";
const log = (...a) => console.log(`[${new Date().toISOString().slice(11, 19)}] [lobby-host]`, ...a);

const HOST_STATE = { BOOTING: "booting", LOBBY: "lobby", RACING: "racing", STOPPING: "stopping" };
let state = HOST_STATE.BOOTING;
let browser = null;

async function closeBrowser() {
  if (!browser) return;
  const b = browser;
  browser = null;
  try { await b.close(); } catch (err) { log("browser close error:", err?.message || err); }
}

async function cleanup() {
  if (state === HOST_STATE.STOPPING) return;
  state = HOST_STATE.STOPPING;
  log("shutting down...");
  await closeBrowser();
  process.exit(0);
}
process.on("SIGINT", cleanup);
process.on("SIGTERM", cleanup);

async function runHostLoop() {
  const opened = await open(["--disk-cache-size=1048576"]);
  browser = opened.browser;
  const page = opened.page;
  const screens = [], svmls = [];
  let members = [], startTimer = null;

  const press = async (key, hold = 150) => { await page.keyboard.down(key); await sleep(hold); await page.keyboard.up(key); };
  const pressN = async (key, n, gap = 250) => { for (let i = 0; i < n; i++) { await press(key); await sleep(gap); } };
  const waitUntil = async (fn, ms = 60000, label = "cond") => {
    const end = Date.now() + ms;
    while (Date.now() < end) {
      if (state === HOST_STATE.STOPPING) return false;
      if (fn()) return true;
      await sleep(200);
    }
    throw new Error(`timeout waiting for ${label}`);
  };
  const waitSvml = async (re, ms = 30000) => {
    await waitUntil(() => svmls.some((s) => re.test(s)), ms, String(re));
    await sleep(2000);
  };

  page.on("console", (m) => {
    const t = m.text();
    let r;
    if ((r = /^\[qa\] (menu|select) (.*)@(.*)/.exec(t))) {
      screens.push({ what: r[1], items: r[2].split("|"), cur: r[3] });
    } else if ((r = /^\[qa\] svml (.*)/.exec(t))) {
      svmls.push(r[1]);
      log("svml:", r[1]);
      if (/MasterLobby/i.test(r[1])) state = HOST_STATE.LOBBY;
      else if (/StartRace/i.test(r[1])) state = HOST_STATE.RACING;
    } else if ((r = /^\[net\] room members: (.*)/.exec(t))) {
      members = r[1].split(", ").filter(Boolean);
      log(`room members (${members.length}): ${members.join(", ")}`);
      if (state === HOST_STATE.LOBBY && AUTO_START_S > 0 && members.length >= 2 && !startTimer) {
        log(`peer connected! auto-starting race in ${AUTO_START_S}s...`);
        startTimer = setTimeout(async () => {
          startTimer = null;
          if (state !== HOST_STATE.LOBBY || members.length < 2) return;
          log("pressing START RACE (ArrowDown*5 + Enter)...");
          await pressN("ArrowDown", 5);
          await press("Enter");
        }, AUTO_START_S * 1000);
      } else if (members.length < 2 && startTimer) {
        clearTimeout(startTimer);
        startTimer = null;
      }
    } else if (t.includes("[net] redirected") || t.includes("[net] joined WebSocket room")) {
      log(t);
    } else if (/FATAL|Aborted|RuntimeError|lost the connection to the room/.test(t)) {
      log("ERROR:", t.slice(0, 200));
    }
  });

  const url = `${BASE_URL}?F1CE_SKIP_INTRO=1&F1CE_LANGUAGE=english&F1CE_LUA_LOG=1&F1CE_QA_ONLINE=1&F1CE_NET_NAME=${encodeURIComponent(HOST_NAME)}`;
  log("booting", url);
  await page.goto(url, { waitUntil: "load", timeout: 60000 });

  const pickMenu = async (want) => {
    const offers = () => [...screens].reverse().find((s) => s.what === "menu");
    await waitUntil(() => offers()?.items.includes(want), 45000, `menu:${want}`);
    for (let tries = 0; offers().cur !== want && tries < 30; tries++) {
      const m = offers(), n = screens.length;
      await press(m.items.indexOf(want) > m.items.indexOf(m.cur) ? "ArrowDown" : "ArrowUp");
      for (const end = Date.now() + 3000; screens.length === n && Date.now() < end;) await sleep(50);
    }
    await sleep(300);
    await press("Enter");
  };

  await sleep(10000);
  for (let i = 0; i < 25 && !screens.some((s) => s.items.includes("CreateProfile")); i++) { await press("Enter"); await sleep(2000); }
  await pickMenu("CreateProfile"); await sleep(2500);
  await pickMenu("MSC_CRE"); await sleep(2500);
  for (let i = 0; i < 20 && !screens.some((s) => s.items.includes("MultiPlayer")); i++) { await press("Enter"); await sleep(2000); }
  await pickMenu("MultiPlayer"); await sleep(2000);
  await press("Enter");

  await waitSvml(/start\.svml/i, 90000); await press("Enter");
  await waitSvml(/Home\.svml/i); await press("Enter");
  await waitSvml(/UsernameForm/i); await press("Enter"); await sleep(2000);
  await pressN("ArrowDown", 2, 200); await press("ArrowRight"); await sleep(200); await press("Enter"); await sleep(250);
  await pressN("ArrowDown", 2, 200); await pressN("ArrowRight", 6, 150); await press("Enter"); await sleep(2000); await press("Enter");

  await waitSvml(/unityLocalHome/i); await press("ArrowDown"); await sleep(350); await press("Enter");
  await waitSvml(/CreateGameForm/i);
  await pressN("ArrowDown", 3); await press("Enter"); await sleep(3000);
  await pressN("ArrowDown", 6); await press("Enter");

  await waitSvml(/MasterLobby/i);
  if (OUT_SHOT) {
    fs.mkdirSync(OUT_SHOT.replace(/\/[^/]+$/, ""), { recursive: true });
    await page.screenshot({ path: OUT_SHOT });
  }
  log(`LIVE LOBBY READY on ${BASE_URL} (host=${HOST_NAME}, autoStart=${AUTO_START_S}s)`);
  while (state !== HOST_STATE.STOPPING) await sleep(5000);
}

runHostLoop().catch(async (err) => {
  log("fatal:", err.message || err);
  await closeBrowser();
  process.exit(1);
});
