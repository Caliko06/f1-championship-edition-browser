// tools/test_opfs_range.mjs: proves the disc reader in src/wasm/data_range.cpp end to end in headless chrome-bot.
// Builds a tiny wasm harness around wasm_data::read, serves a random 13 MiB "disc" with COOP/COEP + Range, and checks:
//   cold   : reads through the IO worker (fetch), CRC matches, chunks land in OPFS
//   warm   : page reload, CRC matches with 0 HTTP 206 answers (everything from OPFS)
//   budget : ?F1CE_OPFS_MB=6 shrinks fce-disc-v1 to <= 6 MiB (LRU eviction), CRC still matches
//   no-opfs: ?F1CE_OPFS=0 makes getDirectory throw; CRC still matches over the network
//   no-io  : Atomics.waitAsync removed, so no IO worker; CRC still matches over sync XHR
// Usage: node tools/test_opfs_range.mjs   (exit 0 = all pass)
import { execFileSync } from "child_process";
import crypto from "crypto";
import fs from "fs";
import http from "http";
import os from "os";
import path from "path";
import { fileURLToPath } from "url";
import { launch } from "./_browser.mjs";

const repo = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const dir = fs.mkdtempSync(path.join(os.tmpdir(), "fce-opfs-"));
const SIZE = 13 * 1024 * 1024 + 4321;
const disc = crypto.randomBytes(SIZE);
fs.writeFileSync(path.join(dir, "disc.bin"), disc);

const crcTable = Array.from({ length: 256 }, (_, n) => { let c = n; for (let k = 0; k < 8; ++k) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1; return c >>> 0; });
const crc32 = (b) => { let c = 0xffffffff; for (const x of b) c = crcTable[(c ^ x) & 0xff] ^ (c >>> 8); return ((c ^ 0xffffffff) >>> 0).toString(16).padStart(8, "0"); };
const want = crc32(disc);

const mainCpp = `
#include "data_range.h"
#include <cstdio>
#include <emscripten.h>
#include <vector>
static unsigned table[256];
int main() {
  for (unsigned n = 0; n < 256; ++n) { unsigned c = n; for (int k = 0; k < 8; ++k) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1; table[n] = c; }
  const unsigned long long size = ${SIZE};
  std::vector<unsigned char> buf(size);
  const double t0 = emscripten_get_now();
  for (unsigned long long off = 0; off < size;) {
    const ssize_t n = wasm_data::read("/disc.bin", size, off, buf.data() + off, 700 * 1024);
    if (n <= 0) { printf("RESULT fail at %llu\\n", off); return 1; }
    off += n;
  }
  const double ms = emscripten_get_now() - t0;
  unsigned c = 0xffffffffu;
  for (unsigned char x : buf) c = table[(c ^ x) & 0xff] ^ (c >> 8);
  printf("RESULT crc=%08x ms=%.2f\\n", c ^ 0xffffffffu, ms);
  return 0;
}
`;
const srcCpp = path.join(repo, "src/wasm/data_range.cpp");
const srcH = path.join(repo, "src/wasm/data_range.h");
const compileFlags = [
  "-std=c++20", "-O2", "-pthread",
  "-sPROXY_TO_PTHREAD", "-sINITIAL_MEMORY=2560MB", "-sGLOBAL_BASE=2147483648",   // statics + stacks above 2^31, like the game's 4 GiB heap
  "-sPTHREAD_POOL_SIZE=4", "-sEXIT_RUNTIME=1",
];
const buildKey = crypto.createHash("sha256")
  .update(fs.readFileSync(srcCpp))
  .update("\0")
  .update(fs.readFileSync(srcH))
  .update("\0")
  .update(mainCpp)
  .update("\0")
  .update(compileFlags.join("\0"))
  .digest("hex")
  .slice(0, 16);
const cacheRoot = path.join(repo, process.env.BUILD_DIR || "build-wasm-web", "opfs-test");
const cacheDir = path.join(cacheRoot, buildKey);
const cacheReady = fs.existsSync(path.join(cacheDir, ".ok"))
  && fs.existsSync(path.join(cacheDir, "index.html"))
  && fs.existsSync(path.join(cacheDir, "index.js"))
  && fs.existsSync(path.join(cacheDir, "index.wasm"));

if (!cacheReady) {
  fs.mkdirSync(cacheRoot, { recursive: true });
  const stageDir = fs.mkdtempSync(path.join(cacheRoot, ".build-"));
  try {
    const tmpMain = path.join(stageDir, "main.cpp");
    fs.writeFileSync(tmpMain, mainCpp);
    execFileSync("em++", [
      ...compileFlags,
      "-I" + path.join(repo, "src/wasm"),
      tmpMain,
      srcCpp,
      "-o", path.join(stageDir, "index.html"),
    ], { stdio: "inherit" });
    fs.writeFileSync(path.join(stageDir, ".ok"), buildKey + "\n");
    try {
      fs.renameSync(stageDir, cacheDir);
    } catch (renameErr) {
      if (!fs.existsSync(path.join(cacheDir, ".ok"))) {
        fs.rmSync(cacheDir, { recursive: true, force: true });
        fs.renameSync(stageDir, cacheDir);
      } else {
        fs.rmSync(stageDir, { recursive: true, force: true });
        console.warn(`[opfs-test] cache populated concurrently (${renameErr.code || renameErr.message})`);
      }
    }
  } catch (err) {
    fs.rmSync(stageDir, { recursive: true, force: true });
    throw err;
  }
}

let ranged = 0;
const server = http.createServer((req, res) => {
  res.setHeader("Cross-Origin-Opener-Policy", "same-origin");
  res.setHeader("Cross-Origin-Embedder-Policy", "require-corp");
  const reqPath = decodeURIComponent(new URL(req.url, "http://x").pathname).replace(/^\/$/, "/index.html");
  let data, type;
  if (reqPath === "/disc.bin") {
    data = disc;
    type = "application/octet-stream";
  } else {
    const file = path.resolve(cacheDir, reqPath.replace(/^\/+/, ""));
    if (!file.startsWith(cacheDir + path.sep) || !fs.existsSync(file)) { res.writeHead(404); res.end(); return; }
    type = { ".html": "text/html", ".js": "text/javascript", ".wasm": "application/wasm" }[path.extname(file)] || "application/octet-stream";
    data = fs.readFileSync(file);
  }
  const m = /bytes=(\d+)-(\d+)/.exec(req.headers.range || "");
  if (m) {
    ++ranged;
    const a = +m[1], b = Math.min(+m[2], data.length - 1);
    res.writeHead(206, { "Content-Type": type, "Content-Range": `bytes ${a}-${b}/${data.length}`, "Content-Length": b - a + 1 });
    res.end(data.subarray(a, b + 1));
  } else {
    res.writeHead(200, { "Content-Type": type, "Content-Length": data.length });
    res.end(data);
  }
});
await new Promise((r) => server.listen(0, "127.0.0.1", r));
const base = `http://127.0.0.1:${server.address().port}/`;

const profile = fs.mkdtempSync(path.join(os.tmpdir(), "fce-opfs-profile-"));
let browser = null;
let checks;
let cold, warm;
try {
  browser = await launch([], { userDataDir: profile });
  const page = await browser.newPage();
  const logs = [];
  page.on("console", (m) => logs.push(m.text()));
  page.on("pageerror", (e) => logs.push("pageerror " + e.message));

  async function run(name, url, { noWaitAsync = false, flushMs = 0 } = {}) {
    ranged = 0; logs.length = 0;
    const hook = noWaitAsync ? await page.evaluateOnNewDocument(() => { delete Atomics.waitAsync; }) : null;
    await page.goto(url);
    const deadline = Date.now() + 60000;
    let line;
    while (!(line = logs.find((l) => l.startsWith("RESULT"))) && Date.now() < deadline) await new Promise((r) => setTimeout(r, 25));
    if (hook) await page.removeScriptToEvaluateOnNewDocument(hook.identifier);
    if (flushMs) await new Promise((r) => setTimeout(r, flushMs));   // let the IO worker finish its OPFS writes
    const m = /crc=(\w+) ms=([\d.]+)/.exec(line || "");
    const r = { name, crc: m?.[1], ms: m ? +m[2] : null, http206: ranged, crcOk: m?.[1] === want,
                warnings: logs.filter((l) => /FCE (opfs|disc)/.test(l)).slice(0, 3) };
    console.log(JSON.stringify(r));
    return r;
  }

  cold = await run("cold", base, { flushMs: 250 });
  const opfsUsage = () => page.evaluate(async () => {
    const d = await (await navigator.storage.getDirectory()).getDirectoryHandle("fce-disc-v1");
    let files = 0, bytes = 0; for await (const h of d.values()) { ++files; bytes += (await h.getFile()).size; } return { files, bytes };
  });
  const opfsFiles = (await opfsUsage()).files;
  console.log(JSON.stringify({ opfsFiles }));
  warm = await run("warm", base);
  const capped = await run("budget", base + "?F1CE_OPFS_MB=6", { flushMs: 250 });
  const cappedUsage = await opfsUsage();
  console.log(JSON.stringify({ cappedUsage }));
  const noOpfs = await run("no-opfs", base + "?F1CE_OPFS=0");
  const noIo = await run("no-io", base, { noWaitAsync: true });

  checks = {
    cold: cold.crcOk && cold.http206 > 0 && opfsFiles > 0,
    warm: warm.crcOk && warm.http206 === 0,
    budget: capped.crcOk && cappedUsage.files > 0 && cappedUsage.bytes <= 6 * 1048576,
    noOpfs: noOpfs.crcOk && noOpfs.http206 > 0,
    noIo: noIo.crcOk && noIo.http206 > 0,
  };
} finally {
  if (browser) await browser.close().catch((e) => console.error("[cleanup] browser:", e.message));
  server.close();
  fs.rmSync(profile, { recursive: true, force: true });
  fs.rmSync(dir, { recursive: true, force: true });
}
console.log(JSON.stringify({ want, checks, coldMs: cold.ms, warmMs: warm.ms }));
process.exit(Object.values(checks).every(Boolean) ? 0 : 1);
