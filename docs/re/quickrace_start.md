# Quick Race starting grid

**V** Quick Race has a second START RACE action after loading. The guest renders the 22-driver **Grid setup** screen over the live track scene and displays **✕ SELECT**. The Lua QA trace still shows the previous Quick Race form. In a replay of the soak keys on Silverstone, the grid is still open at 46 and 54 seconds, with different drivers selected and a changed grid order. After eight seconds, the bot uses the stale form to justify ArrowDown before every Z. That moves focus off START RACE and Z selects or swaps drivers on the live grid. The replay reaches slots 21 and 22 before entering the cockpit, with Button moved from 22nd to 21st. The disc Lua has an Offline/GridGenerator.lua that defines GridSetup. EBOOT references the separate `OVL_GPW_SGRI` and `Continue` names from `0x387424` and `0x387458` (TOC `0x70f138`, slots `0x70ff74` and `0x70ff78`).

**V** A Silverstone isolation run sent only synthetic pad frames through the browser host’s CellPad mapping after launching from the form. At page time 53.7 s the guest received Cross (`d1=00 d2=40 p6=255`), then `[qa] drive 1` at 53.9 s. The screen changed from Grid setup to the cockpit HUD. At 58.7 s START alone (`d1=08 d2=00`) opened PAUSED. In the browser, **Z** supplies Cross and **Enter** supplies both Cross and START before the player drives. That dual mapping explains why Enter also worked in the three timed runs.

The soak and reruns used the same WebAssembly SHA-256, `3efcb8845b7e53251f0702e3b42152dbf0069f355b26657521d42568b25bd416`, on the mini. Times are one run per track and route. The timed reruns used Enter in place of ArrowDown in the QA drive loop.

| Track | Page start to drive, soak → Enter | QA drive step to drive, soak → Enter |
|---|---:|---:|
| Canada | 101.8 → 41.3 s | 68.9 → 8.4 s |
| Silverstone | 101.9 → 41.2 s | 69.0 → 8.4 s |
| Suzuka | 106.8 → 41.3 s | 70.8 → 8.4 s |

Evidence lives under `qa-out/task-c/`. The isolated input run is in `pad/`, with `sample-48.jpg` showing Grid setup, `sample-55.jpg` showing the cockpit, and `sample-60.jpg` showing PAUSED. `baseline/sample-46.jpg` and `baseline/sample-54.jpg` show the stock route changing the grid. `baseline/quickrace-k81.jpg` and `baseline/quickrace-k85.jpg` capture the end of that traversal and the changed starting order. The three timed `quickrace.log` files record Enter and the drive event. The original soak is in `qa-out/night-b/soak/`. The local copy `qa-out/task-c/observe.mjs` initializes the screenshot name before its first use because the stock `SNAP=1` throws a ReferenceError. Set `SKIP_KEY=Enter SNAP=1 QA_HOST=local QUERY=F1CE_QR_TRACK=<track>` and run it with the local site URL, `quickrace`, and an output directory. Omit `SKIP_KEY` for the original key sequence.

**U** Physical PS3 timing and the behavior of START alone before launch were not sampled. The retail guest screen and its Cross action were verified in the browser.
