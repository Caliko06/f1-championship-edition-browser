#!/usr/bin/env node
// tools/qa_break.mjs — how players (and pranksters) break f1champs.cc, each one run for real against the local Worker
// (deploy/dev_server.mjs on the staged site) in headless chrome-bot, fresh profile per scenario.
// Browser (13): two tabs, reload storm, browser killed mid-load, network down 30 s mid race load, flaky network (12 % of disc reads fail),
// disk quota 20 MB, storage blocked, tab frozen 20 s (phone in the pocket), key/click/resize mashing, no WebGL, iPhone,
// and the crash beacon end to end on a f1champs.cc origin (TLS proxy, so the page's own beaconOn gate is true).
// Server (34): /crash flood, 10 MB and chunked bodies, typed-garbage beacons, Range and path fuzz, methods, claim garbage,
// WebSocket garbage/flood on /room/<id>; the server must answer every one below 500 and stay up.
// Usage: node tools/qa_break.mjs [scenario regex]   ->  qa-out/break/{summary.json,<name>.png}   exit 1 if any FAIL
import { launch, sleep, puppeteer, driver, qaState, qaConsole, watch } from "./_browser.mjs";
import { spawn, execFile, execFileSync } from "child_process";
import { promisify } from "util";
import fs from "fs";
import os from "os";
import path from "path";
import net from "net";
import http from "http";
import https from "https";

const execFileAsync = promisify(execFile);

const SITE = process.env.SITE_DIR || "build-wasm-web/site", OUT = "qa-out/break", BOOT_S = +(process.env.BOOT_S || 120);
const only = process.argv[2] ? new RegExp(process.argv[2]) : null;
fs.rmSync(OUT, { recursive: true, force: true });
fs.mkdirSync(OUT, { recursive: true });
const freePort = () => new Promise((r) => { const s = net.createServer(); s.listen(0, "127.0.0.1", () => { const p = s.address().port; s.close(() => r(p)); }); });

async function devServer(port) {
  port ||= await freePort();
  const p = spawn("node", ["deploy/dev_server.mjs", "--site", SITE, "--port", String(port), "--quiet"], { stdio: ["ignore", "ignore", "pipe"] });
  const s = { port, p, err: "", base: `http://127.0.0.1:${port}/` };
  p.stderr.on("data", (d) => { s.err += d; });
  for (let i = 0; i < 200; i++) {
    const ok = await fetch(s.base + "rooms").then((r) => r.ok, () => false);
    if (ok) return s;
    await sleep(50);
  }
  throw new Error(`dev_server on ${port} not ready: ${s.err.slice(-400)}`);
}
const stopServer = (s) => new Promise((r) => { if (s.p.exitCode !== null || s.p.signalCode) return r(); s.p.once("exit", r); s.p.kill("SIGKILL"); });

let cachedTls = null;
function getTlsCert() {
  if (!cachedTls) {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), "fce-tls-"));
    execFileSync("openssl", ["req", "-x509", "-newkey", "rsa:2048", "-nodes", "-subj", "/CN=f1champs.cc", "-days", "1",
      "-keyout", `${dir}/k.pem`, "-out", `${dir}/c.pem`], { stdio: "ignore" });
    cachedTls = { key: fs.readFileSync(`${dir}/k.pem`), cert: fs.readFileSync(`${dir}/c.pem`) };
    fs.rmSync(dir, { recursive: true, force: true });
  }
  return cachedTls;
}
// half by 503, half by cutting the body mid-stream). Logs every POST /crash body it forwards.
async function proxy(target, { tls = false, flaky = 0 } = {}) {
  const port = await freePort(), beacons = [], stat = { fail: 0, disc: 0 };
  const handler = (req, res) => {
    const disc = /\/(PS3_GAME|brc)\//.test(req.url);
    if (disc) stat.disc++;
    if (disc && Math.random() < flaky) {
      stat.fail++;
      if (Math.random() < 0.5) { res.writeHead(503, { "content-type": "text/plain" }); return res.end("flaky\n"); }
      const up = http.request({ host: "127.0.0.1", port: target.port, path: req.url, method: req.method, headers: { ...req.headers, host: `127.0.0.1:${target.port}` } }, (u) => {
        res.writeHead(u.statusCode, u.headers);
        u.once("data", (c) => { res.write(c.subarray(0, Math.max(1, c.length >> 1))); res.socket?.destroy(); u.destroy(); });
      });
      up.on("error", (e) => { stat.err = String(e); res.destroy(); });
      return req.pipe(up);
    }
    const chunks = [];
    req.on("data", (c) => chunks.push(c));
    req.on("end", () => {
      const body = Buffer.concat(chunks);
      if (req.method === "POST" && req.url.startsWith("/crash")) beacons.push(body.toString());
      const up = http.request({ host: "127.0.0.1", port: target.port, path: req.url, method: req.method, headers: { ...req.headers, host: `127.0.0.1:${target.port}` } }, (u) => {
        res.writeHead(u.statusCode, u.headers);
        u.pipe(res);
      });
      up.on("error", (e) => { stat.err = String(e); res.destroy(); });
      up.end(body);
    });
  };
  let server;
  if (tls) {
    server = https.createServer(getTlsCert(), handler);
  } else server = http.createServer(handler);
  await new Promise((r) => server.listen(port, "127.0.0.1", r));
  return { port, beacons, stat, close: () => server.close() };
}

// ---- page observation ----
const state = (page) => page.evaluate(() => {
  const n = document.getElementById("notice"), m = document.getElementById("load-msg");
  return { run: !!document.getElementById("loader")?.classList.contains("gone"), notice: n?.className || "",
    title: /show/.test(n?.className || "") ? document.getElementById("notice-title")?.textContent || "" : "", detail: (document.getElementById("notice-detail")?.textContent || "").slice(0, 200),
    msg: (m?.textContent || "").slice(0, 200), t: +(globalThis.fceT?.() || 0) };
});
const bad = (s) => /show (crash|error)/.test(s.notice) || /crash/i.test(s.notice);
async function until(page, pred, s = BOOT_S) {
  const t = Date.now();
  let st = null;
  while (Date.now() - t < s * 1000) {
    st = await state(page).catch((e) => ({ err: String(e.message || e) }));
    if (!st.err && pred(st)) return { ...st, waited: +((Date.now() - t) / 1000).toFixed(1) };
    await sleep(500);
  }
  return { ...st, timeout: true, waited: s };
}
const booted = (page, s) => until(page, (x) => x.run || bad(x), s);
function track(page, rec, tag = "") {
  page.on("pageerror", (e) => rec.errors.push(`${tag}${String(e.message || e).slice(0, 200)}`));
  page.on("console", (m) => { if (m.type() === "error") rec.console.push(`${tag}${m.text().slice(0, 200)}`); });
}
async function shot(page, name) {
  const f = `${OUT}/${name}.png`;
  try {
    await page.screenshot({ path: f });
    await execFileAsync("sips", ["-Z", "1000", f]);
  } catch (e) {
    console.log(`  [${name}] shot: ${e.message}`);
  }
}
async function browser(rec, args = [], dir) {
  dir ||= fs.mkdtempSync(path.join(os.tmpdir(), "fce-break-"));
  rec.dirs.push(dir);
  const b = await launch(args, { userDataDir: dir });
  rec.browsers.push(b);
  return b;
}
const ranOk = (s) => s.run && !bad(s);

// ---- browser scenarios: each returns { ok, note } ----
const S = {};
S.baseline = async (rec, srv) => {
  const p = await (await browser(rec)).newPage(); track(p, rec);
  await p.goto(srv.base);
  const s = await booted(p); await shot(p, "baseline");
  return { ok: ranOk(s), note: `run=${s.run} in ${s.waited}s ${s.title}` };
};
S.two_tabs = async (rec, srv) => {
  const b = await browser(rec);
  const a = await b.newPage(); track(a, rec, "A:");
  await a.goto(srv.base); await sleep(3000);
  const c = await b.newPage(); track(c, rec, "B:");
  await c.goto(srv.base);
  const [sa, sc] = await Promise.all([booted(a), booted(c)]);
  await sleep(8000);
  const [la, lc] = await Promise.all([state(a), state(c)]);
  await shot(a, "two_tabs_A"); await shot(c, "two_tabs_B");
  return { ok: ranOk(sa) && ranOk(sc) && !bad(la) && !bad(lc), note: `A run=${sa.run} ${la.title} | B run=${sc.run} ${lc.title}` };
};
S.reload_storm = async (rec, srv) => {
  const b = await browser(rec);
  const p = await b.newPage(); track(p, rec);
  await p.goto(srv.base);
  for (const ms of [1500, 2500, 4000, 6000]) { await sleep(ms); await p.reload({ waitUntil: "domcontentloaded" }); }
  const s = await booted(p);
  await p.close();
  const q = await b.newPage(); track(q, rec, "warm:");
  await q.goto(srv.base);
  const w = await booted(q); await shot(q, "reload_storm");
  return { ok: ranOk(s) && ranOk(w), note: `after storm run=${s.run} ${s.waited}s ${s.title} | warm run=${w.run} ${w.waited}s ${w.title}` };
};
S.kill_midload = async (rec, srv) => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "fce-break-"));
  const b = await browser(rec, [], dir);
  const p = await b.newPage();
  await p.goto(srv.base);
  await until(p, (x) => x.t > 4 || x.run, 30);
  b.process().kill("SIGKILL");
  await sleep(1000);
  const b2 = await browser(rec, [], dir);
  const q = await b2.newPage(); track(q, rec, "relaunch:");
  await q.goto(srv.base);
  const s = await booted(q); await shot(q, "kill_midload");
  return { ok: ranOk(s), note: `relaunch run=${s.run} ${s.waited}s ${s.title}` };
};
// The network dies right as a race loads (the read set is ~115 MB of track the menus never touched): Instant Race menu
// reached online, server killed, SELECT pressed, 30 s down, server back on the same port. The guest must not get a
// failed disc read it cannot survive; once the network is back the race must load.
S.race_outage = async (rec) => {
  const srv = await devServer();
  rec.servers.push(srv);
  const page = await (await browser(rec)).newPage(); track(page, rec);
  const st = qaState(), disc = [];
  const { offers, press, quiet, pick, until: til, sample } = driver(page, st, { outDir: OUT, name: "race_outage" });
  rec.closers.push(() => clearInterval(sample));
  watch(page, (_, t) => { qaConsole(st, t, (r, ex) => rec.console.push(`qa:${r} ${ex?.line || ""}`)); if (/FCE disc|EIO/.test(t)) disc.push(t.slice(0, 200)); }, (e) => rec.errors.push(String(e.message)));
  await page.goto(`${srv.base}?F1CE_QR_TRACK=silverstone&F1CE_TRACK_WARM=0&F1CE_LUA_LOG=1`);
  for (const end = Date.now() + 12000; Date.now() < end && !st.startScreen && !offers()?.items.includes("LoadProfile");) await sleep(100);
  await sleep(200);
  for (let i = 0; i < 40 && !offers()?.items.includes("LoadProfile"); i++) { if (i % 2 == 0) await press("Enter"); await sleep(500); }
  await pick("LoadProfile", 60); await quiet(); await press("z");
  await til(() => offers()?.items.includes("SinglePlayer"), 120, "main");
  await pick("SinglePlayer", 30); await pick("InstantRace", 30); await quiet();
  await stopServer(srv);
  const cdp = await page.createCDPSession();   // the browser's own view of it too: navigator.onLine false, 'offline' fires
  await cdp.send("Network.emulateNetworkConditions", { offline: true, latency: 0, downloadThroughput: -1, uploadThroughput: -1 });
  await press("z");
  await sleep(30000);
  const pill = await page.evaluate(() => document.querySelector(".on .io-text, #io-pill.on")?.textContent || [...document.querySelectorAll("[id*=io]")].map((e) => e.textContent).join("|"));
  await cdp.send("Network.emulateNetworkConditions", { offline: false, latency: 0, downloadThroughput: -1, uploadThroughput: -1 });
  const down = await state(page); await shot(page, "race_outage_down");
  const dDown = disc.length;
  rec.servers.push(await devServer(srv.port));
  // Event-driven recovery: wait for drive or up to 60 s (pressing z once #io-pill clears and screens settle) instead of blind 45 s + 15 s sleep
  let lastZ = 0;
  for (const end = Date.now() + 60000; Date.now() < end && !st.driveN;) {
    const cur = await state(page).catch((e) => ({ err: String(e.message || e) }));
    if (!cur.err && bad(cur)) break;
    const ioOn = await page.evaluate(() => !!document.querySelector("#io-pill.on")).catch(() => false);
    if (!ioOn && !st.driveN && Date.now() - lastZ > 3000 && Date.now() - st.lastScreenAt > 1000) {
      lastZ = Date.now();
      await press("z");
    }
    await sleep(250);
  }
  await sleep(300);
  const back = await state(page); await shot(page, "race_outage_back");
  fs.writeFileSync(`${OUT}/race_outage_disc.log`, disc.join("\n"));
  const menus = st.screens.slice(-3).map((x) => x.items.join("|")).join(" / ");
  return { ok: !bad(down) && !bad(back) && /No connection/.test(pill) && st.driveN > 0, note: `down 30s pill '${(pill || '').slice(0, 70)}' '${down.title}' ${disc.slice(0, dDown).length} disc errors | back: '${back.title}' driveN=${st.driveN} +${disc.length - dDown} | last menus: ${menus.slice(0, 160)}` };
};
S.flaky_net = async (rec, srv) => {
  const px = await proxy(srv, { flaky: 0.12 });
  rec.closers.push(px.close);
  const p = await (await browser(rec)).newPage(); track(p, rec);
  await p.goto(`http://127.0.0.1:${px.port}/`);
  const s = await booted(p); await shot(p, "flaky_net");
  return { ok: ranOk(s), note: `run=${s.run} ${s.waited}s ${s.title} ${s.detail} | ${px.stat.fail}/${px.stat.disc} disc reads failed` };
};
S.quota_20mb = async (rec, srv) => {
  const p = await (await browser(rec)).newPage(); track(p, rec);
  const cdp = await p.createCDPSession();
  await cdp.send("Storage.overrideQuotaForOrigin", { origin: srv.base.replace(/\/$/, ""), quotaSize: 20 * 1024 * 1024 });
  await p.goto(srv.base);
  const s = await booted(p); await shot(p, "quota_20mb");
  return { ok: ranOk(s), note: `run=${s.run} ${s.waited}s ${s.title} ${s.detail}` };
};
S.storage_blocked = async (rec, srv) => {
  const p = await (await browser(rec)).newPage(); track(p, rec);
  await p.evaluateOnNewDocument(() => {
    const deny = () => { throw new DOMException("blocked", "SecurityError"); };
    Object.defineProperty(window, "localStorage", { get: deny });
    Object.defineProperty(window, "sessionStorage", { get: deny });
    if (navigator.storage) navigator.storage.getDirectory = () => Promise.reject(new DOMException("blocked", "SecurityError"));
  });
  await p.goto(srv.base);
  const s = await booted(p); await shot(p, "storage_blocked");
  return { ok: ranOk(s), note: `run=${s.run} ${s.waited}s ${s.title} ${s.detail} ${s.run ? "" : s.msg}` };
};
S.frozen_tab = async (rec, srv) => {
  const p = await (await browser(rec)).newPage(); track(p, rec);
  const cdp = await p.createCDPSession();
  await p.goto(srv.base);
  await until(p, (x) => x.t > 2 || x.run, 30);
  await cdp.send("Page.setWebLifecycleState", { state: "frozen" });
  await sleep(20000);
  await cdp.send("Page.setWebLifecycleState", { state: "active" });
  const s = await booted(p); await shot(p, "frozen_tab");
  return { ok: ranOk(s), note: `run=${s.run} ${s.waited}s after thaw ${s.title}` };
};
S.mash = async (rec, srv) => {
  const p = await (await browser(rec)).newPage(); track(p, rec);
  await p.goto(srv.base);
  const keys = ["Enter", "Escape", "ArrowUp", "ArrowDown", "ArrowLeft", "ArrowRight", "z", "x", "Space", "Tab", "Backspace", "F5x"];
  const sizes = [[1280, 720], [360, 640], [1920, 1080], [200, 120], [800, 600], [640, 360]];
  let n = 0, stop = false;
  const t = Date.now();
  const loop = (async () => {
    while (!stop) {
      const k = keys[n % keys.length];
      if (k !== "F5x") await p.keyboard.press(k, { delay: 60 }).catch((e) => rec.console.push(`press ${k}: ${e.message}`));
      if (n % 5 === 0) await p.mouse.click(Math.random() * 600, Math.random() * 400).catch((e) => rec.console.push(`click: ${e.message}`));
      if (n % 18 === 0) { const [w, h] = sizes[(n / 18) % sizes.length]; await p.setViewport({ width: w, height: h }).catch((e) => rec.console.push(`resize: ${e.message}`)); }
      n++;
      await sleep(40);
    }
  })();
  const s = await booted(p);
  await sleep(15000);
  stop = true; await loop;
  await p.setViewport({ width: 1280, height: 720 });
  await sleep(1500);
  const end = await state(p); await shot(p, "mash");
  return { ok: ranOk(s) && !bad(end), note: `${n} inputs in ${((Date.now() - t) / 1000) | 0}s, run=${s.run} ${s.waited}s, end '${end.title}'` };
};
S.no_webgl = async (rec, srv) => {
  const p = await (await browser(rec)).newPage(); track(p, rec);
  await p.evaluateOnNewDocument(() => {   // a browser without WebGL2 (old iOS, GPU blocklisted): getContext answers null
    for (const C of [HTMLCanvasElement, globalThis.OffscreenCanvas].filter(Boolean)) {
      const get = C.prototype.getContext;
      C.prototype.getContext = function (kind, ...a) { return /webgl/i.test(kind) ? null : get.call(this, kind, ...a); };
    }
  });
  await p.goto(srv.base);
  const s = await until(p, (x) => x.run || /show/.test(x.notice), 60); await shot(p, "no_webgl");
  const said = /show/.test(s.notice) && /webgl|gpu|graphics/i.test(`${s.title} ${s.detail}`);
  return { ok: said, note: `notice=${s.notice} '${s.title}' ${s.detail} msg='${s.msg}'` };
};
// Phones are paused on purpose (AGENTS.md): the gate must show, nothing heavy may load, and the funnel counts the visit.
S.iphone = async (rec, srv) => {
  const px = await proxy(srv, { tls: true });
  rec.closers.push(px.close);
  const b = await browser(rec, [`--host-resolver-rules=MAP f1champs.cc 127.0.0.1:${px.port}`, "--ignore-certificate-errors"]);
  const p = await b.newPage(); track(p, rec);
  let heavy = 0;
  p.on("request", (r) => { if (/\.wasm|PS3_GAME|brc\//.test(r.url())) heavy++; });
  await p.emulate(puppeteer.KnownDevices["iPhone 13"]);
  await p.goto("https://f1champs.cc/");
  let gate = false;
  for (const end = Date.now() + 10000; Date.now() < end;) {
    gate = await p.evaluate(() => !!document.querySelector("#mob-gate.on")).catch(() => false);
    if (gate && px.beacons.length >= 1) break;
    await sleep(100);
  }
  await shot(p, "iphone");
  const got = px.beacons.map((x) => JSON.parse(x));
  return { ok: gate && heavy === 0 && got.length === 1 && got[0].ev === "gate" && got[0].os === "iOS",
    note: `gate=${gate}, heavy requests=${heavy}, beacons: ${got.map((j) => `${j.ev}(${j.os}/${j.br})`).join(",")}` };
};
// The crash beacon, end to end: https://f1champs.cc (TLS proxy, cert ignored) so the page's own beaconOn gate is true,
// boot to a picture, then the same window 'error' event a wasm trap raises. The proxy keeps what the server received.
S.crash_beacon = async (rec, srv) => {
  const px = await proxy(srv, { tls: true });
  rec.closers.push(px.close);
  const b = await browser(rec, [`--host-resolver-rules=MAP f1champs.cc 127.0.0.1:${px.port}`, "--ignore-certificate-errors"]);
  const p = await b.newPage(); track(p, rec);
  await p.goto("https://f1champs.cc/");
  const s = await booted(p);
  await p.evaluate(() => window.dispatchEvent(new ErrorEvent("error", { message: "RuntimeError: memory access out of bounds (qa_break)" })));
  let c = await state(p);
  for (const end = Date.now() + 10000; Date.now() < end;) {
    c = await state(p);
    if (/crashed/i.test(c.title) && px.beacons.some((x) => x.includes("fce-crash-1"))) break;
    await sleep(100);
  }
  await shot(p, "crash_beacon");
  await p.close(); await sleep(200);
  const got = px.beacons.map((x) => { try { return JSON.parse(x); } catch (e) { return { bad: x.slice(0, 80) }; } });
  const kinds = got.map((j) => j.format === "fce-crash-1" ? `crash(${j.state},${(j.tail || []).length} lines,${JSON.stringify(j).length}B)` : j.ev || "bad");
  fs.writeFileSync(`${OUT}/crash_beacon.json`, JSON.stringify(got, null, 1));
  const crash = got.find((j) => j.format === "fce-crash-1");
  return { ok: ranOk(s) && /crashed/i.test(c.title) && !!crash && /qa_break/.test(crash.stop) && kinds.join() === ["open", "run", kinds[2]].join() && got.every((j) => j.sid === got[0].sid),
    note: `beacons: ${kinds.join(" > ")} | notice '${c.title}'` };
};

// ---- server abuse: every answer < 500, server alive after ----
async function serverAbuse(srv) {
  const B = srv.base, out = [];
  const hit = async (name, url, init = {}, want = null) => {
    const r = await fetch(B + url, init).then(async (x) => ({ s: x.status, n: (await x.arrayBuffer()).byteLength }), (e) => ({ s: 0, e: String(e.cause?.code || e.message) }));
    const ok = r.s > 0 && r.s < 500 && (!want || want.includes(r.s));
    out.push({ name, ok, note: `${r.s}${r.e ? " " + r.e : ""}${want ? " want " + want.join("|") : ""}` });
    return r;
  };
  const beacon = (j) => ({ method: "POST", headers: { "content-type": "application/json" }, body: JSON.stringify(j) });
  const fun = { format: "fce-funnel-1", ev: "open", sid: "qa", v: "x", os: "macOS", image: "offline" };
  // Independent telemetry, range, path, no-leak, method, and room HTTP checks run concurrently.
  const ranges = [["bytes=0-0", [206]], ["bytes=-1", [206]], ["bytes=999999999999-", [416]], ["bytes=5-1", [200, 416]], ["bytes=0-1,4-5", [200, 206, 416]],
    ["bytes=abc", [200, 416]], ["bytes=-0", [200, 416]], ["bytes=99999999999999999999-", [200, 416]], ["bytes=0-99999999999999999999", [200, 206, 416]], ["items=0-1", [200, 416]]];
  const fuzzPaths = ["%2e%2e/%2e%2e/etc/passwd", "..%2f..%2fwrangler.jsonc", "PS3_GAME/..%2f..%2f..%2fdeploy/worker.mjs", "%00", "a".repeat(8000), "%ff%fe", "PS3_GAME/USRDIR/%2e%2e/%2e%2e/%2e%2e/index.html", "index.html%00.png", ".git/config", "deploy/wrangler.jsonc"];
  const leakPaths = ["..%2f..%2fwrangler.jsonc", ".git/config", "deploy/wrangler.jsonc", "%2e%2e/%2e%2e/etc/passwd"];
  const methods = ["PUT", "DELETE", "PATCH", "PROPFIND"];
  await Promise.all([
    hit("crash: 10 MB body", "crash", { method: "POST", body: "x".repeat(10 << 20) }, [413]),
    hit("crash: chunked 1 MB no length", "crash", { method: "POST", body: new ReadableStream({ start(c) { for (let i = 0; i < 16; i++) c.enqueue(new Uint8Array(65536).fill(65)); c.close(); } }), duplex: "half" }, [411, 413]),
    hit("crash: not json", "crash", { method: "POST", body: "{" }, [400]),
    hit("crash: json null", "crash", { method: "POST", body: "null" }, [400]),
    hit("crash: array", "crash", { method: "POST", body: "[1,2]" }, [400]),
    hit("crash: typed garbage", "crash", beacon({ ...fun, os: { $gt: 1 }, image: 7, load_ms: "NaN", n: [1], sid: { a: 1 } }), [204, 400]),
    hit("crash: __proto__", "crash", { method: "POST", body: '{"format":"fce-funnel-1","ev":"open","__proto__":{"x":1}}' }, [204, 400]),
    hit("crash: unknown ev", "crash", beacon({ ...fun, ev: "pwn" }), [400]),
    hit("crash: GET", "crash", {}, [404, 405]),
    ...ranges.map(([rg, want]) => hit(`range ${rg}`, "data_manifest.json", { headers: { range: rg } }, want)),
    ...fuzzPaths.map((u) => hit(`path /${u.slice(0, 40)}`, u, {}, null)),
    ...leakPaths.map(async (u) => {
      const r = await fetch(B + u).then((x) => x.status);
      out.push({ name: `no leak /${u}`, ok: r === 404 || r === 400, note: String(r) });
    }),
    ...methods.map((m) => hit(`method ${m} /`, "", { method: m }, null)),
    hit("claim: garbage", "rooms/claim", { method: "POST", body: "{{{{" }, null),
    hit("claim: 1 MB", "rooms/claim", { method: "POST", headers: { "content-type": "application/json" }, body: JSON.stringify({ kind: "gp", track: "x".repeat(1 << 20) }) }, null),
    hit("claim: types", "rooms/claim", beacon({ kind: { a: 1 }, track: [1], id: 5, token: null }), null),
    hit("room info: odd id", "room/%00%ff/info", {}, null),
    hit("room: plain GET", "room/fuzz", {}, [426]),
  ]);
  const [flood, ws] = await Promise.all([
    Promise.all(Array.from({ length: 300 }, () => fetch(B + "crash", beacon(fun)).then((x) => x.status, () => 0))),
    new Promise((res) => {
      const w = new WebSocket(B.replace("http", "ws") + "room/fuzzroom");
      w.binaryType = "arraybuffer";
      let closed = null, sent = false, done = false;
      let postSendTimer = null;
      const finish = () => {
        if (done) return;
        done = true;
        clearTimeout(timer);
        if (postSendTimer) clearTimeout(postSendTimer);
        if (w.readyState === 0 || w.readyState === 1) w.close();
        res({ sent, closed });
      };
      w.onclose = (e) => { closed = `${e.code}`; finish(); };
      w.onerror = () => { closed ||= "error"; };
      w.onopen = () => {
        for (let i = 0; i < 3000; i++) {
          const n = [0, 1, 4, 5, 64, 65, 9000, 70000][i % 8];
          const a = new Uint8Array(n); for (let j = 0; j < n; j += 97) a[j] = (i * 31 + j) & 255;
          if (w.readyState !== 1) break;
          w.send(i % 11 === 0 ? "not binary " + i : a);
        }
        sent = true;
        if (closed) finish();
        else postSendTimer = setTimeout(finish, 1500);
      };
      const timer = setTimeout(finish, 15000);
    }),
  ]);
  const fc = flood.reduce((m, s) => (m[s] = (m[s] || 0) + 1, m), {});
  out.push({ name: "crash: 300-beacon flood", ok: flood.every((s) => s > 0 && s < 500), note: JSON.stringify(fc) });
  out.push({ name: "ws: 3000 garbage frames /room/fuzzroom", ok: ws.sent || !!ws.closed, note: JSON.stringify(ws) });
  const alive = await fetch(B + "rooms").then((x) => x.status, (e) => String(e));
  const info = await fetch(B + "room/fuzzroom/info").then(async (x) => `${x.status} ${(await x.text()).slice(0, 80)}`, (e) => String(e));
  out.push({ name: "server alive after abuse", ok: alive === 200 && srv.p.exitCode === null, note: `rooms ${alive}, room info ${info}` });
  const fives = (srv.err.match(/\[dev\] 500 .*/g) || []);
  out.push({ name: "no worker 500s logged", ok: fives.length === 0, note: fives.slice(0, 3).join(" | ") || "none" });
  return out;
}

// ---- run ----
const shared = await devServer();
const results = [];
// Longest-Processing-Time-First (LPT) order so multi-minute scenarios start immediately instead of trailing the queue.
const LPT = ["race_outage", "reload_storm", "mash", "frozen_tab", "two_tabs", "kill_midload", "flaky_net", "quota_20mb", "storage_blocked", "crash_beacon", "baseline", "no_webgl", "iphone"];
const names = Object.keys(S).filter((n) => !only || only.test(n))
  .sort((a, b) => (LPT.indexOf(a) + 1 || 99) - (LPT.indexOf(b) + 1 || 99));
const LANES = +(process.env.LANES || 2);
async function runOne(name) {
  const rec = { errors: [], console: [], browsers: [], servers: [], closers: [], dirs: [] }, t = Date.now();
  let r;
  try { r = await S[name](rec, shared); }
  catch (e) { r = { ok: false, note: `threw: ${String(e.stack || e).slice(0, 300)}` }; }
  for (const b of rec.browsers) await b.close().catch((e) => rec.console.push(`close: ${e.message}`));
  for (const s of rec.servers) await stopServer(s);
  rec.closers.forEach((c) => c());
  rec.dirs.forEach((d) => fs.rmSync(d, { recursive: true, force: true }));
  const errs = rec.errors.filter((e) => !/qa_break/.test(e));
  const row = { name, ok: r.ok && errs.length === 0, s: ((Date.now() - t) / 1000) | 0, note: r.note, pageerrors: errs.slice(0, 5), consoleErrors: rec.console.slice(0, 5) };
  results.push(row);
  console.log(`${row.ok ? "PASS" : "FAIL"} ${name} (${row.s}s) ${row.note}${errs.length ? " | pageerror: " + errs[0] : ""}`);
}
const abuse = (!only || only.test("server")) ? serverAbuse(shared) : Promise.resolve([]);
const queue = [...names];
await Promise.all(Array.from({ length: LANES }, async () => { while (queue.length) await runOne(queue.shift()); }));
const ab = await abuse;
for (const a of ab) console.log(`${a.ok ? "PASS" : "FAIL"} server: ${a.name} -> ${a.note}`);
await stopServer(shared);
fs.writeFileSync(`${OUT}/summary.json`, JSON.stringify({ browser: results, server: ab }, null, 1));
const fails = results.filter((r) => !r.ok).length + ab.filter((a) => !a.ok).length;
console.log(`\n${results.length + ab.length - fails}/${results.length + ab.length} PASS  (${OUT}/summary.json, screenshots in ${OUT}/)`);
process.exit(fails ? 1 : 0);
