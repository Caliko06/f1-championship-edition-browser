// Direct ONLINE.BIN boot probe: opens <url> headless (chrome-bot via _browser.mjs, muted), logs console lines with
// seconds since start, stops ~5 s after "[net] lobby ready", writes <out>/direct.log and <out>/direct-end.jpg.
//   node tools/qa_direct_online.mjs <out dir> <url> [max seconds, default 60]
import fs from "fs";
import { open, watch, sleep } from "./_browser.mjs";
const out = process.argv[2], url = process.argv[3], wait = +(process.argv[4] || 60);
fs.mkdirSync(out, { recursive: true });
const T0 = Date.now(), L = [];
const { browser, page } = await open(["--disk-cache-size=1048576"]);
watch(page, (_, t) => L.push(`${((Date.now() - T0) / 1000).toFixed(1)} ${t.slice(0, 300)}`), (e) => L.push(`${((Date.now() - T0) / 1000).toFixed(1)} PAGEERROR ${e.message.slice(0, 300)}`));
await page.goto(url, { waitUntil: "load", timeout: 60000 });
L.push(`${((Date.now() - T0) / 1000).toFixed(1)} [harness] load event`);
for (let i = 0; i < wait; i++) { await sleep(1000); if (L.some((l) => /\[net\] lobby ready/.test(l)) && i > 5) { await sleep(5000); break; } }
await page.screenshot({ path: `${out}/direct-end.jpg`, type: "jpeg", quality: 50 });
fs.writeFileSync(`${out}/direct.log`, L.join("\n"));
await browser.close();
