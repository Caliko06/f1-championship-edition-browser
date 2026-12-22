// Run the deployed Worker locally, against a local R2 emulation, without wrangler.
//
// The request path is the real one: every HTTP request becomes a Request, is handed to worker.mjs's fetch(), and
// its Response (status, headers, streamed body) is written back unchanged. Only the bucket is local.
//
//   node deploy/dev_server.mjs --site build-wasm-web/site --disc "game/[BCES-00005]-.../PS3_GAME" --port 8090
//
// It prints one line per request (status, Range, bytes) and a summary on Ctrl-C, which is the evidence that the game
// booted through the Worker: the disc loads show up as 206 answers.

import { existsSync } from "node:fs";
import { mkdir, writeFile } from "node:fs/promises";
import { createServer, STATUS_CODES } from "node:http";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import { parseArgs } from "node:util";
import { r2Local } from "./r2_local.mjs";
import { bridge, durableNamespace, installWorkerdShims } from "./ws_local.mjs";
import worker, { PracticeObject, RoomObject } from "./worker.mjs";

const { values } = parseArgs({
  options: {
    site: { type: "string" },
    disc: { type: "string" },
    port: { type: "string", default: "8090" },
    host: { type: "string", default: "127.0.0.1" },
    quiet: { type: "boolean", default: false },
    inbox: { type: "string", default: fileURLToPath(new URL("../qa-out-inbox", import.meta.url)) },
  },
});
if (!values.site) {
  console.error("usage: node deploy/dev_server.mjs --site <dir> [--disc <PS3_GAME dir>] [--port 8090] [--inbox <dir>] [--quiet]");
  process.exit(2);
}
const discDir = values.disc || (existsSync(join(values.site, "PS3_GAME")) ? join(values.site, "PS3_GAME") : "");

installWorkerdShims();
const env = { BUCKET: r2Local({ site: values.site, disc: discDir }), F1CE_NET_PASSWORD: process.env.F1CE_NET_PASSWORD || "" };
// Ready & Practice overrides (fast tests): the same names web/serve.py reads; unset keeps production defaults.
for (const k of ["F1CE_READY_COUNTDOWN_MS", "F1CE_READY_ALL_MS", "F1CE_PRESENCE_MS",
  "F1CE_PRACTICE_TRACKS", "F1CE_PRACTICE_ROTATION_MS", "F1CE_PRACTICE_DURATION_MS", "F1CE_PRACTICE_ROTATION_SEC"]) {
  if (process.env[k]) env[k] = process.env[k];
}
// There is no TELEMETRY bucket here: beacons and feedback are kept as files under --inbox (default qa-out-inbox/,
// git-ignored), in the bucket's own layout, for tools/feedback_inbox.mjs.
env.TELEMETRY = {
  async put(key, value) {
    const file = join(values.inbox, key);
    await mkdir(dirname(file), { recursive: true });
    await writeFile(file, value);
  },
};
env.ROOM = durableNamespace(RoomObject, env);
env.PRACTICE = durableNamespace(PracticeObject, env);
const stats = { requests: 0, status: new Map(), bytes: 0, ranges: 0, started: Date.now() };

const server = createServer(async (req, res) => {
  const chunks = [];
  for await (const chunk of req) chunks.push(chunk);
  const body = chunks.length && req.method !== "GET" && req.method !== "HEAD" ? Buffer.concat(chunks) : undefined;
  let request;
  try {
    request = new Request(`http://${req.headers.host || `${values.host}:${values.port}`}${req.url}`, {
      method: req.method,
      headers: req.headers,
      body,
    });
  } catch (error) {
    console.error(`[dev] 400 ${req.method} ${req.url}: ${error.message}`);
    res.writeHead(400, { "content-type": "text/plain; charset=utf-8" });
    res.end("bad request\n");
    return;
  }

  let response;
  try {
    response = await worker.fetch(request, env);
  } catch (error) {
    console.error(`[dev] 500 ${req.method} ${req.url}: ${error.stack || error}`);
    response = new Response("worker error\n", { status: 500 });
  }

  const headers = Object.fromEntries(response.headers);
  res.writeHead(response.status, headers);

  let sent = 0;
  const range = req.headers.range || "";
  if (response.body) {
    const reader = response.body.getReader();
    const onClose = () => { reader.cancel().catch((err) => console.debug(`[dev] cancel ${req.url}: ${err?.message || err}`)); };
    res.once("close", onClose);
    try {
      for (;;) {
        const { done, value } = await reader.read();
        if (done || res.destroyed) break;
        sent += value.byteLength;
        const chunk = ArrayBuffer.isView(value)
          ? Buffer.from(value.buffer, value.byteOffset, value.byteLength)
          : Buffer.from(value);
        if (!res.write(chunk)) {
          await new Promise((done) => {
            const fin = () => { res.off("drain", fin); res.off("close", fin); done(); };
            res.once("drain", fin);
            res.once("close", fin);
          });
          if (res.destroyed) break;
        }
      }
    } catch (error) {
      if (!res.destroyed) console.error(`[dev] body ${req.method} ${req.url}: ${error.message}`);
    } finally {
      res.off("close", onClose);
      if (res.destroyed) reader.cancel().catch((err) => console.debug(`[dev] cancel ${req.url}: ${err?.message || err}`));
    }
  }
  res.end();

  stats.requests++;
  stats.bytes += sent;
  stats.status.set(response.status, (stats.status.get(response.status) || 0) + 1);
  if (response.status === 206) stats.ranges++;
  if (!values.quiet) {
    console.log(`[dev] ${response.status} ${req.method} ${req.url.slice(0, 110)}${range ? ` range=${range} ${sent}B` : ""}`);
  }
});

// /room: the upgrade goes through worker.mjs like any request; a 101 answer is bridged onto this socket.
server.on("upgrade", async (req, socket, head) => {
  const request = new Request(`http://${req.headers.host}${req.url}`, { headers: req.headers });
  const response = await worker.fetch(request, env).catch((error) => new Response(`${error.stack}\n`, { status: 500 }));
  console.log(`[dev] ${response.status} UPGRADE ${req.url}`);
  if (response.status === 101 && response.webSocket) return bridge(req, socket, head, response.webSocket);
  // Refused upgrade (409 lobby_locked, 426, 400): the same status, headers and body workerd would send.
  const body = Buffer.from(await response.arrayBuffer());
  const fields = [...response.headers].map(([k, v]) => `${k}: ${v}\r\n`).join("");
  socket.end(Buffer.concat([Buffer.from(`HTTP/1.1 ${response.status} ${STATUS_CODES[response.status] || ""}\r\n${fields}content-length: ${body.length}\r\nconnection: close\r\n\r\n`), body]));
});

server.listen(Number(values.port), values.host, () => {
  const bound = server.address();
  const actualPort = typeof bound === "object" && bound ? bound.port : values.port;
  console.log(`[dev] worker.mjs on http://${values.host}:${actualPort}/ site=${values.site} disc=${discDir || "(none)"}`);
});

let summarised = false;
function summary() {
  if (summarised) return;
  summarised = true;
  const statuses = [...stats.status].map(([s, n]) => `${s}:${n}`).join(" ");
  console.log(`[dev] summary requests=${stats.requests} status={${statuses}} ranges_206=${stats.ranges} body_bytes=${stats.bytes} wall_s=${((Date.now() - stats.started) / 1000).toFixed(0)}`);
}

for (const signal of ["SIGINT", "SIGTERM"]) {
  process.on(signal, () => {
    summary();
    server.close(() => process.exit(0));
    setTimeout(() => process.exit(0), 500);
  });
}
process.on("exit", summary);
