#!/usr/bin/env node
// Generate build-wasm-web/site/shader_seed.bin by capturing Module.fceShaderDb() from
// Instant Races (EBOOT.BIN) on several tracks, then merging them into the seed already there,
// deduplicating ProgRecord entries by (vh * 31 + fh) and pipeline records by content.
//
// Usage:
//   node tools/gen_shader_seed.mjs [--site build-wasm-web/site] [--out build-wasm-web/site/shader_seed.bin]
import fs from "fs";
import os from "os";
import path from "path";
import net from "net";
import { spawn } from "child_process";
import { sleep } from "./_browser.mjs";

const PROG_MAGIC = 0x46314442; // "F1DB"
const PIPE_MAGIC = 0x46315053; // a pipeline record (rsx_common.h PipeRecord): REC_BYTES, no body
const REC_BYTES = 48;          // 8*u32 + 2*u64

function parseArgs(argv) {
  const opts = {
    site: "build-wasm-web/site",
    out: null,
  };
  for (let i = 2; i < argv.length; i++) {
    if (argv[i] === "--site" && argv[i + 1]) opts.site = argv[++i];
    else if (argv[i] === "--out" && argv[i + 1]) opts.out = argv[++i];
  }
  opts.site = path.resolve(opts.site);
  opts.out = path.resolve(opts.out || path.join(opts.site, "shader_seed.bin"));
  return opts;
}

function getFreePort() {
  return new Promise((resolve, reject) => {
    const s = net.createServer();
    s.listen(0, "127.0.0.1", () => {
      const port = s.address().port;
      s.close(() => resolve(port));
    });
    s.on("error", reject);
  });
}

function mergeProgramDbs(buffers) {
  const seen = new Set();
  const out = [];
  let totalIn = 0;
  for (const buf of buffers) {
    if (!buf || buf.length < REC_BYTES) continue;
    let off = 0;
    while (off + REC_BYTES <= buf.length) {
      const magic = buf.readUInt32LE(off);
      if (magic === PIPE_MAGIC) {
        const key = "p" + buf.subarray(off + 4, off + REC_BYTES).toString("hex");
        totalIn++;
        if (!seen.has(key)) { seen.add(key); out.push(buf.subarray(off, off + REC_BYTES)); }
        off += REC_BYTES;
        continue;
      }
      const vpStart = buf.readUInt32LE(off + 4);
      const vpLen = buf.readUInt32LE(off + 8);
      const fpSize = buf.readUInt32LE(off + 16);
      if (magic !== PROG_MAGIC || vpStart + vpLen > 512 || fpSize > 65536) break;
      const bodyLen = vpLen * 16 + fpSize;
      if (off + REC_BYTES + bodyLen > buf.length) break;
      const vh = buf.readBigUInt64LE(off + 32);
      const fh = buf.readBigUInt64LE(off + 40);
      const key = ((vh * 31n + fh) & 0xffffffffffffffffn).toString(16);
      totalIn++;
      if (!seen.has(key)) {
        seen.add(key);
        out.push(buf.subarray(off, off + REC_BYTES + bodyLen));
      }
      off += REC_BYTES + bodyLen;
    }
  }
  return { merged: Buffer.concat(out), unique: seen.size, totalIn };
}

function captureDesktopRace(base, outDir, seedPath, profDir, track) {
  return new Promise((resolve, reject) => {
    const p = spawn(process.execPath, [
      path.resolve("tools/race_hitch.mjs"),
      `${base}/`,
      outDir,
      "desktop-seed",
      profDir,
    ], {
      env: { ...process.env, SEED_OUT: seedPath, XQ: "F1CE_NO_PRELINK=1", TRACK: track },
      stdio: ["ignore", "pipe", "pipe"],
    });
    let out = "", err = "";
    p.stdout.on("data", (d) => { out += d; });
    p.stderr.on("data", (d) => { err += d; });
    p.on("exit", (code) => {
      if (code !== 0) reject(new Error(`race_hitch exited ${code}: ${err.slice(-500)}`));
      else resolve({ out: out.trim(), buf: fs.existsSync(seedPath) ? fs.readFileSync(seedPath) : Buffer.alloc(0) });
    });
  });
}

const opts = parseArgs(process.argv);
const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "fce-seed-"));
const port = await getFreePort();
const base = `http://127.0.0.1:${port}`;
const srv = spawn(process.execPath, [path.resolve("deploy/dev_server.mjs"), "--site", opts.site, "--port", String(port), "--quiet"], {
  stdio: ["ignore", "ignore", "pipe"],
});

try {
  // Wait for server ready
  let ready = false;
  for (let i = 0; i < 60; i++) {
    try {
      const r = await fetch(`${base}/rooms`);
      if (r.ok) { ready = true; break; }
    } catch (e) {
      if (i === 59) console.error("[gen_shader_seed] server wait:", e.message);
    }
    await sleep(250);
  }
  if (!ready) throw new Error("dev_server.mjs did not come up");

  // the seed already there goes in first: its ONLINE.BIN programs came from the mobile page, which is paused now, and no
  // desktop capture of an online race exists yet (a one-player Grand Prix room never started its race here, 2026-12-07)
  const dbs = fs.existsSync(opts.out) ? [fs.readFileSync(opts.out)] : [];
  // pipelines differ by track (Melbourne and Canada share 135 of ~177): the more tracks, the fewer first-race compiles
  for (const track of ["melbourne", "silverstone", "monaco"]) {
    console.log(`[seed] capturing EBOOT.BIN Instant Race (${track})...`);
    const desk = await captureDesktopRace(base, path.join(tmp, "out-" + track), path.join(tmp, track + "_seed.bin"), path.join(tmp, "prof-d-" + track), track);
    console.log(`[seed] desktop ${track} db: ${desk.buf.length} B (${desk.out})`);
    dbs.push(desk.buf);
  }

  const { merged, unique, totalIn } = mergeProgramDbs(dbs);
  if (unique < 50) throw new Error(`merged seed too small: ${unique} programs`);
  const tmpOut = opts.out + ".tmp";
  fs.writeFileSync(tmpOut, merged);
  fs.renameSync(tmpOut, opts.out);
  console.log(`[seed] wrote ${opts.out}: ${unique} unique programs (${totalIn} raw), ${(merged.length / 1024).toFixed(1)} KiB`);
} finally {
  srv.kill("SIGTERM");
  fs.rmSync(tmp, { recursive: true, force: true });
}
