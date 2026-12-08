# Settings: which options reach the guest, and what proves it

Labels: **V** read in the cited source or in a run of this tree; **I** inferred; **U** open.

The Options screens are Lua from `offline.wad`, and every row is a getter/setter on the guest's `game`
object: the menu does not keep the value itself, it writes it into the game and asks the game for what it displays. So
"does the setting work" is two questions: does the menu reach the guest, and does the guest's value change what the
game draws or does. Row-by-row names: [`census/names_settings.tsv`](../../census/names_settings.tsv).

Build under test: this branch, `f1ce.wasm` md5 `e16fd4756c911c2c3687112ec0a6e63c` (lane built 2026-12-02 14:10).
Runs: `bash tools/qa.sh <steps>` (functional, `F1CE_AI_DRIVE` only where stated), pictures in `web/shots/opts_*`.

## 1. How a row reaches the game

- **V** `MEN_SL_D` (Screen Layout: DASHBOARD) is `Menu.mDashboard`, its `setGetFunction` is `game.huddashboard`, and the
  three values map to `game.huddashboardnone`, `game.huddashboardassists`, `game.huddashboardfull`
  (`python3 src/tools/luadis.py <disc>/offline.wad Options/ScreenLayout.lua`).
- **V** Driving Aids rows are the same shape: `game.stabilitycontrol`, `game.steeringassistance`,
  `game.brakingassistance`, `game.spinrecovery`, `game.antilockbrakes`, `game.gearboxmode`, and the visual aid is
  `game.virtualracingline` + `game.braketurnapexmarkers` (`Options/DrivingAids.lua`).
- **V** `MEN_DS_SU` (Display Settings: speed units) is `game.hudspeedunits`, values `game.hudspeedkmh` / `game.hudspeedmph`
  (`Options/DisplaySettings.lua`); the help-bar row next to it (`MEN_DS_HT`) has no game call, it is the front end's own.
- **V** These screens are **forms**: the bar draws **CONFIRM on cross and REVERT on circle** and the screen calls
  `gNavigationButtons.setConfirmRevert()` in its init (`web/shots/opts_screenlayout.jpg`). Cross applies the rows and
  leaves; circle (or `Escape`, or the QA bot's usual "back out") throws them away. A setting that "does nothing" is
  usually a screen that was left with REVERT.
- **V** Confirm marks the profile dirty: `game.add_savedata_changes(Menu:getNumChanged())` before leaving
  (`Options/ScreenLayout.lua`, function [17]). The write itself belongs to the game's next profile save.

## 2. Language

- **V** `F1CE_LANGUAGE` is the guest's *system* language: the hook at `0x48F88` returns the code the game maps to its own
  language (`src/runtime/hle_boot.cpp:46-58`).
- **V** Same build, `F1CE_LANGUAGE=german`, one functional run to Options: OPTIONEN / FAHRHILFEN / BILDSCHIRMLAYOUT /
  STEUERUNG / ANZEIGEN-EINSTELLUNGEN / AUDIO-EINSTELLUNGEN, ZURÜCK / WÄHLEN, and the help line "Fahrhilfen unterstützen
  Sie hier…" (`opts_de_options.webp`). The front end's own row identifiers stay `MEN_*`, so `tools/qa.mjs` `pick:` works
  in every language.
- **V** English control on the same route: OPTIONS / DRIVING AIDS / SCREEN LAYOUT / CONTROLS.

## 3. Settings that change what the race draws or does

| Setting | How it was observed | Result |
|---|---|---|
| Screen Layout > DASHBOARD = OFF vs FULL | same route, same 15 s of race, only the two arrow presses differ | **works**: FULL draws the gear / throttle / brake cluster and the rev counter, OFF removes exactly that and leaves the rows that were not touched (position list, circuit map, fuel and tyre panel): `opts_hud_full.webp` vs `opts_hud_none.webp` |
| Display Settings > speed units Mph -> Km/h | one press of left on `MEN_DS_SU`, confirm, then a race | **works**: the race HUD's speedometer label changes from `0 Mph` to `Km/h` (`opts_units_kmh.webp`) |
| Driving Aids > GEARBOX AUTOMATIC -> MANUAL | one press of left on `MEN_DA_G`, confirm, then 40 s of the same race with throttle held | **works**: AUTOMATIC leaves the pit box and reaches 5th (`opts_gearbox_auto.webp`); MANUAL never moves, stays in N/1 and the game disqualifies the car for a circuit violation (`opts_gearbox_manual.webp`). The screen shows MANUAL in the same run (`opts_driving_aids_manual.jpg`) |
| Driving Aids > STABILITY CONTROL STRONG -> OFF | same route and window with `F1CE_AI_DRIVE=0` | **U**: the two pictures differ (lap clock 0:14.3 vs 0:09.1, different point of the lap) but the machines were at 20-23 fps with the load shared, so the difference cannot be attributed to the setting. Needs a quiet box and the `laptimes:`/speed lines, both of which stayed silent here |

- **V** The values the screen shows are the guest's: the default screen reads steering ON, braking ON, stability STRONG,
  visual aids VIRTUAL RACING LINE, spin recovery ON, anti-lock brakes ON, gearbox AUTOMATIC
  (`opts_driving_aids_sc_off.webp` shows the same screen after one key on the stability row).

## 4. What the host does not touch

- **V** No host code writes any of these values: the only settings the runtime writes are the host runtime's `F1CE_QR_*`
  overrides (`src/runtime/hle_quickrace.cpp:quick_race_overrides`), and those stop as soon as the player moves the cursor in the
  game's own menu (the `Kept` rule, same file), so the menu wins.
- **U** Persistence of a settings-only session: the guest marks the profile dirty at confirm, but no `cellSaveData` call
  appears in any of these sessions (Profile > Profile Manager > Save Profile included), so whether the row reaches
  `USR-DATA` was not observed. Profile saving itself is already verified to work in the browser (plan.json row
  "Saves persist across visits", commit 8c764c1) and belongs to the saves lane.

## 5. Check by hand

1. Options > Screen Layout: change DASHBOARD, press **cross** (CONFIRM), start a race: the cluster is there or not.
2. Options > Driving Aids: press **circle** (REVERT) on purpose: the values come back, the screen is a form.
3. Language: `F1CE_LANGUAGE=german` on the page URL and look at the same menus.
