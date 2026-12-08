// R2 emulation over a local directory, only for proving worker.mjs before anything is deployed.
//
// It implements the four things the Worker asks of a bucket, with R2's documented semantics:
//   head(key)                  -> {size, etag, httpEtag, httpMetadata} | null
//   get(key)                   -> same plus .body (ReadableStream)
//   get(key, {range})          -> .size is the FULL object size, .range describes the part, .body the part
//   missing key                -> null (not a throw)
//
// Keys are laid out like the bucket upload.py fills: "PS3_GAME/<path>" is the disc, everything else is the site dir.

import { createReadStream } from "node:fs";
import { stat } from "node:fs/promises";
import { Readable } from "node:stream";
import { extname, join, normalize, relative } from "node:path";

const TYPES = {
  ".html": "text/html; charset=utf-8",
  ".js": "text/javascript; charset=utf-8",
  ".mjs": "text/javascript; charset=utf-8",
  ".json": "application/json",
  ".wasm": "application/wasm",
  ".css": "text/css; charset=utf-8",
  ".png": "image/png",
  ".svg": "image/svg+xml",
  ".ico": "image/x-icon",
};

export function r2Local({ site, disc, discPrefix = "PS3_GAME/" }) {
  function pathFor(key) {
    // Brotli grid chunks (<disc path>.brc/<i>) are staged under <site>/brc/ (tools/stage_brc.py), as web/serve.py reads them.
    const root = /\.brc\/\d+$/.test(key) ? { dir: site && join(site, "brc"), rest: key }
      : key.startsWith(discPrefix) ? { dir: disc, rest: key.slice(discPrefix.length) } : { dir: site, rest: key };
    if (!root.dir) return null;
    const file = normalize(join(root.dir, root.rest));
    if (relative(root.dir, file).startsWith("..")) return null; // never leave the served root
    return file;
  }

  async function meta(key) {
    const file = pathFor(key);
    if (!file) return null;
    let st;
    try {
      st = await stat(file);
    } catch (err) {
      if (err?.code !== "ENOENT" && err?.code !== "ENOTDIR") console.warn(`[r2_local] stat ${file}: ${err.message}`);
      return null;
    }
    if (!st.isFile()) return null;
    // Same shape as an R2 object: httpEtag is the quoted form a browser caches against.
    const etag = `"${st.size.toString(16)}-${Math.floor(st.mtimeMs).toString(16)}"`;
    return { file, size: st.size, etag, httpEtag: etag, uploaded: st.mtime, httpMetadata: { contentType: TYPES[extname(file).toLowerCase()] } };
  }

  return {
    async head(key) {
      const m = await meta(key);
      if (!m) return null;
      const { file, ...object } = m;
      return object;
    },

    async get(key, options = {}) {
      const m = await meta(key);
      if (!m) return null;
      const { file, ...object } = m;
      const range = parseRange(options.range, object.size);
      if (!range) return { ...object, body: Readable.toWeb(createReadStream(file)) };
      return {
        ...object,
        range,
        body: Readable.toWeb(createReadStream(file, { start: range.offset, end: range.offset + range.length - 1 })),
        arrayBuffer: async () => (await readBytes(file, range.offset, range.length)).buffer,
      };
    },
  };
}

function parseRange(range, size) {
  if (!range) return null;
  if ("suffix" in range) {
    if (size === 0 || !(range.suffix > 0)) throw new Error("The requested range is not satisfiable (10039)");
    const length = Math.min(range.suffix, size);
    return { offset: size - length, length };
  }
  const offset = range.offset ?? 0;
  if (offset < 0 || offset >= size) throw new Error("The requested range is not satisfiable (10039)");
  const length = Math.min(range.length ?? size - offset, size - offset);
  if (length <= 0) throw new Error("The requested range is not satisfiable (10039)");
  return { offset, length };
}

function readBytes(file, offset, length) {
  return new Promise((resolve, reject) => {
    const chunks = [];
    createReadStream(file, { start: offset, end: offset + length - 1 })
      .on("data", (c) => chunks.push(c))
      .on("end", () => resolve(new Uint8Array(Buffer.concat(chunks))))
      .on("error", reject);
  });
}
