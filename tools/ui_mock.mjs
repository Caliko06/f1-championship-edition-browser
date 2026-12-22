#!/usr/bin/env node
// Composition mockups over a real game frame, rendered in seconds, to pick a layout BEFORE any Lua is written:
//   node tools/ui_mock.mjs <mock.html> [outDir=qa-out/ui-mock] [variants=A,B,C]
// mock.html is a 1280x720 page: a real frame as background (a shot from tools/qa_online_dash.mjs or tools/shot.mjs),
// the game's own art from qa-out/textures (python3 tools/disc_textures.py) and one <div id="V"> per variant, shown by
// location.hash. Each variant lands at <outDir>/mock-<V>.png. Text uses a system font: say "mockup" when showing it.
// Why: on 2026-12-10 two Lua passes of the online dash were rejected for composition; three mocks over the real menu
// frame settled it in one question (composition A, qa-out/dash-mocks/).
import fs from "fs";
import path from "path";
import { launch } from "./_browser.mjs";

const [html, outDir = "qa-out/ui-mock", list = ""] = process.argv.slice(2);
if (!html || !fs.existsSync(html)) {
  console.error("usage: node tools/ui_mock.mjs <mock.html> [outDir] [A,B,C]");
  process.exit(2);
}
const abs = path.resolve(html);
const src = fs.readFileSync(abs, "utf8");
const variants = list ? list.split(",") : [...src.matchAll(/<div id="([A-Za-z0-9_-]+)"[^>]*display:\s*none/g)].map((m) => m[1]);
const listToRun = variants.length ? variants : [""];
fs.mkdirSync(outDir, { recursive: true });
const browser = await launch(["--allow-file-access-from-files"]);
try {
  const page = await browser.newPage();
  await page.goto(`file://${abs}${listToRun[0] ? `#${listToRun[0]}` : ""}`, { waitUntil: "load" });
  for (const v of listToRun) {
    await page.evaluate(async (all, target) => {
      if (target) {
        location.hash = `#${target}`;
        for (const id of all) {
          const el = document.getElementById(id);
          if (el) el.style.display = id === target ? "block" : "none";
        }
      }
      await Promise.all(Array.from(document.images, (img) => img.complete ? null : img.decode().catch((e) => console.warn("[ui_mock] img decode:", e?.message || e))));
      await new Promise((r) => requestAnimationFrame(() => requestAnimationFrame(r)));
    }, variants, v);
    const out = path.join(outDir, `mock-${v || "page"}.png`);
    await page.screenshot({ path: out });
    console.log(out);
  }
} finally {
  await browser.close();
}
