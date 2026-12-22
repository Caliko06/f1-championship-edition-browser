// GPU-process throughput of three ways to issue the same draws (per-draw VAO, vertex pulling, multi-draw) in the qa browser.
//   (cd tools/webgl_bench && python3 -m http.server 8197 --bind 127.0.0.1) & node tools/webgl_bench/run.mjs "http://127.0.0.1:8197/index.html?n=2500&r=3"

import { launch } from "../_browser.mjs";
const url = process.argv[2];
const b = await launch(); const p = await b.newPage();
p.on("console", m => console.log("console:", m.text())); p.on("pageerror", e => console.log("pageerror:", e.message));
await p.goto(url); console.log(JSON.stringify(await p.evaluate(() => window.bench())));
await b.close();
