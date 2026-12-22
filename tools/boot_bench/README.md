Cold-boot bench on a shaped link (prod-like: f1ce.js answers 304 by ETag, wasm served as .wasm.br).
- `node boot.mjs <site> <port> 2500000 150 <label>`: first_picture_s + wire MB per file before the picture (BODIES=f.json, LOG=f.log).
- `python3 tl.py f.json`: per-file timeline (start/end) and totals; idle link gaps.
- `node race.mjs <site> <port> 2500000 150 <label> [query]`: boot, straight into an Instant Race (fast player), 12 s race, race audio RMS.
- `<site>`: a staged site (index.html, data_manifest.json with alias/brc, brc/, PS3_GAME, f1ce.js, f1ce.wasm + f1ce.wasm.br). After a rebuild regenerate f1ce.wasm.br (brotli -q 5) or the js and wasm mismatch ("func is not a function").
- Free bandwidth (rate 1000000000 rtt 0) gives the CPU floor: 2.45 s on an M4 (2026-12-17).
