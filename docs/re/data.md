# Disc data path for the browser build

Labels: **V** read directly in the cited source or measured by the command shown; **I** inferred from those facts;
**U** not established by the current tree/evidence.

The page never copies the disc into the build. It reads `USRDIR/` over HTTP from your local or hosted disc copy, driven by an
index the build writes next to the page. This note covers that index, the range reads, and what one race pulls.

## 1. What the page fetches

- **V** `src/wasm/data_boot.js:17` fetches `data_manifest.json` (`Module.f1ceManifestUrl`), builds every URL under
  `PS3_GAME/` (`:18`, `Module.f1ceDataUrl`), and aborts the module with `FCE disc: <error>` on a non-OK response
  (`:20-21`, `:34-38`).
- **V** Before the guest starts it preloads two files into the Emscripten FS (`src/wasm/data_boot.js:5`):
  `USRDIR/<boot image>.BIN` (the translated EBOOT/ONLINE binary) and `PARAM.SFO`. `src/wasm/index.html` preloads them
  in parallel with `f1ce.wasm` streaming compilation (`Module.instantiateWasm`) and caches them in an isolated OPFS
  directory (`fce-boot-v1`) so warm boots hit 0 network fetches for the boot image.
- **V** Every other open goes through the index: `path` is lower-cased on both sides before comparison
  (`src/wasm/data_index.cpp:14-22`), so the guest's own casing never has to match the disc's.
- **V** Reads go through an async IO Worker (`src/wasm/data_range.cpp`, futex mailbox, OPFS `fce-disc-v1` persistent LRU
  cache + `hotMap` 48 MiB RAM buffer + `inFlight` deduplication + 6 concurrent background streams, with sync XHR fallback):
  `1 MiB` minimum block, `4 MiB` aligned sequential coalescing, `<= 8 MiB` whole-file fetch, `192 MiB` C++ LRU cache
  (`cache_limit`), `16 MiB` (`4 x 4 MiB`) sliding-window prefetch updated on both cache hits and misses, and directory/track
  wave prefetch in `src/runtime/fs.cpp:maybe_prefetch_wave` (tracks, skies excluding `dawn.ddsn`, `tracks/crowds`,
  `audio/grainengine`, and first 16 MiB of `*_normal.sg`). Real-time burst metrics (`io_status`) drive `#io-pill` and
  `#loader` progress in `src/wasm/index.html`.
- **V** `web/serve.py` answers a single range with 206 and a bounded reader (`web/serve.py:36-61,346-367`) and 416
  when the span is unsatisfiable (`:349-356`). That is the contract above; a server without Range support would
  break every read.

## 2. Building the index

- **V** `tools/make_manifest_web.py` writes the index from the disc in place; it validates each row against the real
  file size and rejects path/case collisions (`:31-53`).
- **V** `src/wasm/data.cmake` defaults `F1CE_DATA_MANIFEST` to `"chill"` (8 iconic tracks, English commentary/UI, 5 x 16:9 menu movies: 337 files / 2.97 GiB = 3,189,082,997 B). When `tools/make_manifest_web.py` is run standalone without `--manifest`, its fallback default is `census/manifest_min.tsv` (5 tracks, English: 256 files / 2.42 GiB); `--manifest all` walks the whole `USRDIR` (707 files / 11.32 GiB). `PARAM.SFO` is always added. Nothing reads a file list by hand.
- **V** Commands (measured 2026-12-02, mini M4, `game/[BCES-00005]-Formula 1 Championship Edition/PS3_GAME`):

```
python3 tools/make_manifest_web.py build-wasm-web/site/data_manifest.json --manifest all
ln -sfn "$PWD/game/[BCES-00005]-Formula 1 Championship Edition/PS3_GAME" build-wasm-web/site/PS3_GAME
python3 web/serve.py build-wasm-web/site 8090
```

  In a worktree without `game/`, pass `--disc <path-to-repo>/game/PS3_GAME`.

- **V** Size of the two sets, from the tool and the disc:

| Index | Files | Bytes | GiB |
|---|---:|---:|---:|
| `--manifest chill` (`data.cmake` default: 8 tracks, English) | 337 | 3,189,082,997 | 2.97 |
| `census/manifest_min.tsv` (5 tracks, English) | 256 | 2,598,310,974 | 2.42 |
| `--manifest all` (whole disc) | 707 | 12,150,865,403 | 11.32 |

  The full set is 706 `USRDIR` files (12,150,864,427 B) plus the 976 B `PARAM.SFO`; the difference is 450 files and
  9,552,553,453 B (8.90 GiB) over the minimum.

- **V** Where that 8.90 GiB goes:

| Group | Files | Bytes | MiB |
|---|---:|---:|---:|
| `movies/ntsc/track/*.bik` (19 circuit intros) | 19 | 3,585,474,620 | 3,419.4 |
| `audio/com/*` (6 other languages' commentary) | 18 | 2,679,640,424 | 2,555.5 |
| `tracks/*` (13 circuits beyond the five, plus `jerez`) | 382 | 2,282,933,229 | 2,177.2 |
| 13 circuit `.wad` | 13 | 820,690,052 | 782.7 |
| `audio/com_ts/*` (6 other languages) | 18 | 183,815,128 | 175.3 |

- **I** `jerez` is the 19th circuit and the only one without a `.wad` in `USRDIR`; its assets are in
  `tracks/jerez/*` and probably in `spain.wad` (no evidence either way in this tree).

## 3. One race outside the original five (measured)

- **V** 2026-12-02, mini M4, `--manifest all` (`7bc294cc7fc3adef106e4a3b0e48194b`), `F1CE_QR_TRACK=france` (Magny-Cours, index 10 of the 18 Quick Race circuits; `census/content.tsv`):
  `ok` after 75.4 s (`[qa] drive 1` at t=53.3 s, 27.7 fps mean over 17 samples; repeat with `favicon.ico` logged 0 x 404 and 250 disc requests in 83.4 s).
- **V** It pulled 63 `USRDIR` files, 1,068.7 MiB: `audio/*` 37 files 402.9 MiB, `offline.wad` 364.4 MiB,
  `stream.wad` 146.2 MiB, `france.wad` 55.3 MiB, `tracks/*` 21 files 86.2 MiB, `movies/720p/singlmov.bik` 5.7 MiB,
  `EBOOT.BIN` 7.9 MiB, `PARAM.SFO`.
- **V** 17 of those 63 files (137,316,754 B) are not in the 5-track index: `france.wad` plus
  `tracks/france/{environmentsettings,france.baudio,france.bcam,france.tbf,france_lod.*,france_normal.*,
  france_racingline.sg,posteffects}.txt/.sg/.pvs/.crowd` and 5 `tracks/france/skies/*.ddsn`. That is the exact cost of
  one extra circuit over the minimum.
- **V** A Quick Race asks for neither the `timetest`/`qualifying` track variants nor the `dawn` sky, so a race costs
  less than the whole `tracks/france` directory.

## 4. What the served set does not include

- **V** Outside `USRDIR` the disc has only `PARAM.SFO` (served, 976 B) and six dashboard files the game never asked
  for in any run so far: `SND0.AT3`, `ICON0.PNG`, `ICON1.PAM`, `PIC0.PNG`, `PIC1.PNG`, `PIC2.PNG` (plus the disc's
  own `PS3_DISC.SFB`). The index does not list them.
- **V** All 30 movie files are in the full index (11 `movies/720p`, 19 `movies/ntsc/track`); the disc has no
  Career-only `.bik`, so Career's video is these. All 21 `audio/music/*.mp3` are in both indexes.
- **U** `jerez` (Time Trial, unlocked) was not run in the browser.
- **V** `USRDIR/ONLINE.BIN` (10,179,192 B) is in the index, and `f1ce_online.{js,wasm}` IS built and staged into
  `build-wasm-web/site/` by `src/CMakeLists.txt` (`f1ce_game(f1ce_online ...)`) and `src/wasm/data.cmake` whenever
  `src/generated_online/` exists (`python3 src/tools/recomp.py online`).
