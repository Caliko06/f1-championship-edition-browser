# Time Trial (Single Player > TIME TRIAL)

Labels: **V** read directly in the cited source, inventory or log; **I** inferred from those facts; **U** not established.

Run evidence: `qa-out/tt/tt9/` and `web/shots/tt_lap2_hud.webp` (Monaco, `F1CE_AI_DRIVE=0`), plus `qa-out/night-b/ghost-roundtrip/` (IDBFS ghost roundtrip).

## 1. Which menu row it is

- **V** The Single Player menu is built from two parallel tables in `FrontEnd/Graph/Offline.luc` inside `USRDIR/offline.wad`: `mMenuTextItems` = `MEN_QR|MEN_TTR|MEN_GPW|MEN_WCH|MEN_CAR` and `mMenuOutcomeItems` =
  `InstantRace|TestDrive|RaceWeekend|WorldChampionship|Career`, in that order (string table at offset 415003 of the
  extracted script; the two lists sit in the same constant pool, five entries each).
- **V** `MEN_TTR` = "TIME TRIAL" and the second row's help text `SCH_SP_TT` = "Race to improve your lap times!" in
  `Frontend/Localised/MainGame/English.blf` (keys hashed with CRC-32 over the lower-cased key, as `src/tools/wad.py` does
  for archive names; values printed by `up/tools/ptbr_blf.py parse_blf`).
- **I** So the row the engine reports as `TestDrive` **is** Time Trial; `census/menu_graph.json` already stores that
  outcome list, which is why `pick:TestDrive` is the right name for the bot.
- **V** The row opens the common race screen (`MEN_COM_SR START RACE`, `MEN_COM_SD DRIVER`, `MEN_COM_ST TEAM`,
  `MEN_COM_SC CIRCUIT`, `MEN_COM_DIF DIFFICULTY`, `MEN_COM_ROPT RACE OPTIONS`), and START RACE opens a **garage**, not a
  grid: `MEN_TTR_LG|MEN_TTR_CS|MEN_TTR_VT|MEN_TTR_QS` = `LEAVE GARAGE|CAR SETUP|VIEW TIMES|QUIT SESSION`
  (localisation keys, same file).

## 2. Reaching the track in the browser

- **V** `bash tools/qa.sh testdrive` did **not** reach the track when it pressed `z` on `LEAVE GARAGE` only
  after bumping the cursor onto `MEN_TTR_CS` and into `CAR SETUP`. Use `bash tools/qa.sh timetrial`.
- **V** The working step list (four clean runs, `ok:true`):
  `wait:12,Enter,@CreateProfile,pick:CreateProfile,wait:3,Enter,wait:2,Enter,wait:2,ArrowDown*4,z,@SinglePlayer,pick:SinglePlayer,pick:TestDrive,pick:MEN_COM_SR,@MEN_TTR_LG,pick:MEN_TTR_LG,drive,race:140`
  with `QUERY='F1CE_AI_DRIVE=0&F1CE_TT_LOG=1&F1CE_QA_SNAP=25'`. `drive` then sees the session start (the AI hand-over
  prints `[qa] drive 1`), the loading screen gives way to the garage exit, and the car laps.

## 3. Timing

- **V** The lap is timed by the game and shown: `web/shots/tt_lap2_hud.webp` (130 s into the run, lane run-tt, Air) has
  **Fastest Lap 1:27.299 / Last Lap 1:27.299**, lap counter 2, `Current 0:09.0`, and the Monaco medal rows
  1:21.559 / 1:25.370 / 1:32.239.
- **V** The same number in the log, read from the guest: `laps slot16 1:27.299 @367540c0` — the best lap is an `s16`
  count of ticks at `car + 0xC8`, the tick length the float at `0x10041BA8`, matching the fields the historical
  SDL overlay read (`up/runtime/overlay.cpp`). The readout is `F1CE_TT_LOG` (`src/runtime/tt_probe.cpp`).
- **V** A second, independent count agrees: the recorded ghost lap is **5258 samples** at 60 Hz = 1:27.63, 0.34 s off
  the timed lap (`ghost ... walked 17 of 5258`, `qa-out/tt/tt9/*.fce.log`).
- **V** `F1CE_SHOW_LAPTIMES` cannot produce this in a browser build: `up/runtime/overlay.cpp` (and its
  `sample_laptimes`) was removed in the browser fork (`src/CMakeLists.txt`). That is why the browser readout lives in `tt_probe.cpp` and is called from
  `host::gl_swap` (`src/runtime/host_web.cpp`).

## 4. Ghost

- **V** The ghost object is `*(session + 0x1510)` (session = `*(*0x70AB54)`, `src/runtime/hle_replay.cpp:54-57`); the
  session save calls it at `0x61E898`, the tick checks `+0x2C` at `0x61E8C8` (generated `ppu_043.cpp:19032-19048`).
- **V** `walked` (`+0x28`) counts the samples of a lap and stops at `+0x2C`; `+0x38` is 1 once a lap is recorded; the
  ring descriptor at `+0x18` moves by `0x10A0` when a new best lap swaps the two rings (`383e9c90 -> 383ead30`), which
  is `0x5F4A7C` (generated `ppu_042.cpp:12816`).
- **I** With `+0x3C == 0` and `+0x40 == 0` the tick walks the recorded ring (`0x5F62E0`, generated `ppu_042.cpp:14488`),
  so the ghost lap is live in the session right after it is set; the ghost car takes its inputs from the ring at
  `car + 0x134` (`up/PROGRESS.md` 2026-11-15). The walk path is the same one that ends the ghost
  (`0x121360` / `0x11E94C` on `*(ghost+8)` once `+0x28` reaches `+0x2C`), which is why the state words are read as the
  ghost's, not a recorder's — the recorder is `0x5F5030`, reached only while `+0x3C != 0`.
- **I, and why AI-only captures overlap**: when the player's lap 2 is driven by the same AI as the recorded lap and comes out
  slightly faster (timed 1:27.299 vs the 5258 recorded samples = 1:27.63, and the HUD's live sector delta reads
  -0:01.477), the ghost sits metres behind the player car on the same line.
- **V (IDBFS ghost persistence verified across visits)**: manual save/load works end-to-end on `src/runtime/hle_savedata.cpp` + IDBFS (`qa-out/night-b/ghost-roundtrip/`, WEB build `1a62425`, 2026-12-03):
  - `Time Trial -> Pause -> Ghost Cars (PAU_GC) -> Save Ghost Car (PAU_SGC)` wrote `BCES0000545511171368640G000/USR-DATA` (`368,640` bytes) for a `1:27.316` lap.
  - After reloading in a fresh page instance on the same origin, IDBFS restored 10 files and `Pause -> Ghost Cars -> Load Ghost Car (PAU_LGC)` read `368,640` bytes from the same slot, repopulating the guest ghost with `5,259` samples before a new timed lap.
  - Note: auto-save/NumDirs probes whose list callback returns `CBRESULT_OK_LAST` (`1`) early-return `CELL_OK` in `hle_savedata.cpp:run_list` by design; explicit `Save Ghost Car` / `Load Ghost Car` invokes the full stat/file callbacks.

## 5. Open

- **U** Whether a slower player lap separates visually from the recorded ghost in the same way under manual keyboard/pad driving without debug hand-over keys.
- **U** Whether an automatic (non-pause-menu) ghost save could be triggered if `CBRESULT_OK_LAST` in `hle_savedata.cpp:run_list` were bypassed, though manual `PAU_SGC` / `PAU_LGC` already persists ghosts across visits.

## 6. Browser host gaps this row walked into

- **V** The browser host has no debug keys: `debug_keys()` returns 0 (`src/runtime/host_web.cpp`), so F8 (AI hand-over,
  `F1CE_AI_DRIVE=key`), F3 (FPS) and F4 (fastest lap, historical SDL-only) do nothing in a page. A test that hands the car
  back after the timed lap, to let the ghost pull away from an overlapping player car, cannot be triggered by F8 in the browser yet.
- **V** `F1CE_AI_DRIVE=<s>` (timed) and `F1CE_LAST_LAP` do work in the browser: the hand-over is the `[qa] drive 1` the
  bot waits on (`src/runtime/hle_aidrive.cpp:65-95`).
