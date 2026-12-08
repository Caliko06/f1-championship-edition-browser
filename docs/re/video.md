# Video playback (Bink) in the browser build

Labels: **V** read in the cited source or measured by the command shown; **I** inferred from those facts; **U** not
established by the current tree/evidence.

The movies on the disc are Bink (`.bik`). Nothing in `src/` decodes Bink: the guest's own player does, and the host's
only job is to hand it the bytes. This note records that path, what the served set does with a movie it does not have,
and the measured cost of the two ways to get a movie on screen.

## 1. Who decodes

- **V** No host decoder exists: `rg -i 'bink|fdec' src/runtime src/wasm` returns only comments (`fs.cpp:111`,
  `hle_boot.cpp` notes). The frames on screen are RSX draws, so the guest decodes each frame into guest memory and
  presents it through its normal graphics path.
- **V** The guest asks for the file through `cellFsOpen`: `src/runtime/fs.cpp:110` (`fs open: <path> -> fd (HTTP disc)`),
  then 1 MiB range reads with 4 MiB coalescing and a 64 MiB LRU (`src/wasm/data_range.cpp`, summarized in
  [data.md](data.md) §1).
- **V** `movies/720p/intro.bik` = 49,826,608 B; `ffprobe` says binkvideo 1280x720, 29.97 fps, 31.06 s, 12.8 Mb/s,
  4 `binkaudio_dct` stereo streams (`ffprobe -hide_banner USRDIR/movies/720p/intro.bik`).
- **V** It plays at the movie's own rate in the browser. Measured 2026-12-04 on the `lean` set with `intro.bik` served
  (`F1CE_SKIP_INTRO=1`, sit at Press Start; the attract loop opens `intro.bik`): 30 fps sustained from t=40 s to t=78 s,
  then 60 fps back at Press Start; 13 HTTP range requests for the 49.8 MB. Evidence: `web/shots/video_intro_42.webp`,
  `web/shots/video_intro_62.webp`, `web/shots/video_after_85.webp` (same run, from `tools/shot.mjs` with
  `SHOTS=30,42,52,62,72,85`), its `[perf] t= fps=` lines, and the server log's
  `GET /PS3_GAME/USRDIR/movies/720p/intro.bik` range requests.
- **V** Same page with the 2026-12-04 deployed manifest (no `intro.bik`): Press Start shows no movie at 45/55/65 s and
  the only movie request is one whole-file `singlmov.bik`. The attract asks for a movie it cannot get.
- **I** The 30 fps is the movie's frame rate, not a cap: the same run returns to 60 fps the moment Press Start is back.

## 2. What a missing `.bik` does

- **V** `src/runtime/fs.cpp:110-114`: any `.bik` absent from the served index is replaced by
  `movies/720p/singlmov.bik`, so the guest keeps decoding a 6,007,012 B menu loop instead of failing. That is why the
  Extras/F1TV and circuit-intro screens show the Single Player background instead of their movie, and why they no longer
  spin on a missing file (a missing `.bik` alone made the Bink player retry at 60/s on black, `fs.cpp:111-112`).
- **V** `src/runtime/hle_boot.cpp:76-88`: when `intro.bik` is not in the served set, `game.attract` is set and the intro
  after the profile load is skipped. That is the deployed behaviour.

## 3. Cost of each path

| path | intro (31 s) | 19 circuit intros |
|---|---|---|
| serve the `.bik` as is (guest decodes) | +49.8 MB, 0 host code, measured 30 fps | +3,585.5 MB (177-227 MB each) |
| transcode to H.264 CRF 20 and play in an HTML5 overlay | 2.79 s wall -> 21,118,059 B (2.4x smaller) | 10.57 s for monza (198,450,424 B -> 70,929,414 B); 19 files ~2.5 min, ~1.28 GB |

- **V** ffmpeg here decodes both streams of a `.bik` (`binkvideo`, `binkaudio_dct`); transcode commands and sizes above
  are from this machine, 2026-12-04.
- **V** File sizes: menu loops 5 x 6.0 MB = 30.04 MB; 4:3 duplicates 5 = 30.04 MB; `intro.bik` 49.83 MB; 19 track intros
  3,585.5 MB (`census/files.tsv`).
- **I** The overlay path is not free: it needs a host seam that (a) stops the guest from decoding its own copy and
  (b) holds the guest's screen until the overlay ends. Today the only hooks are `fs::open` and the Lua front end, so an
  overlay would play over a guest that is still decoding or has already moved on. Serving the `.bik` needs neither.

## 4. Where the served set is decided

- **V** `tools/make_manifest_web.py:lean_rows` now keeps `movies/720p/intro.bik` (2026-12-04). `lean` goes from 30.04 MB
  to 79.87 MB of movies, 5,622.0 MB to 5,671.9 MB total. `chill` inherits the row (+49.8 MB).
- **V** The 19 circuit intros stay out (`movies/ntsc/`): 3,585.5 MB is not deliverable and they would be the slowest
  guest decode on the disc (15 Mb/s, 9 audio streams); serving them is a manifest/hosting choice, not a code change.

## 5. Open

- **U** `F1TV` screen: which `.bik` each show plays. The screen is behind the front end, blocked in the current tree by
  the boot profile screen (see [frontend.md](frontend.md)); serving the intro does not change it.
- **U** Circuit intro decode rate in wasm (15 Mb/s vs the intro's 12.8 Mb/s). Not measured: reaching a race needs the
  same profile screen.
- **U** Which of the 4 (intro) / 9 (circuit) audio streams the guest selects; playback was verified by ear-level RMS
  only (`audio: rms 0.18` during the movie), not by identifying the language.
