# Front end: menus, the Profile screens and save data

What the guest asks the host for on the Extras and Profile screens. **V** read in the script, the binary or a run;
**I** inferred; **U** open.

## Where the screens live

The front end is Lua, shipped as script chunks inside the disc's `USRDIR/offline.wad`. Each chunk carries its build
path (`d:/F106_StuartLovegrove/F1/F1Data_Frontend/Frontend/Scripts/...`) and the loader logs
`frontend: script <path> loaded` for every one (`src/runtime/hle_frontend.cpp:615`, probe at 0x7534C). **V**

| Menu (mMenuOutcomeItems) | Script | offline.wad chunk |
|---|---|---|
| Extras (`LearningTips\|F1TV\|Credits`) | `Offline/Extras.lua` | 0x1C3A594 |
| Learning & Tips rows | `LearningCentre/LearningCentre.lua`, `LearningCentre/DrawBook.lua` | 0x1C257AC, 0x1C21328 |
| Credits | `Offline/Credits.lua` | 0x1C372D4 |
| Profile (`Statistics\|LapRecords\|TrophyRoom\|ProfileManager\|PlayerDetails`) | below | |
| Statistics | `Records/Stats.lua` | 0x1C98D1C |
| Lap Records | `Records/OverallLaps.lua` | 0x1C97C30 |
| Trophy Room | `Records/Trophies.lua` | 0x1C99EA8 |
| Profile Manager (`LoadProfile\|SaveProfile\|CreateProfile\|DeleteProfile`) | `Profiles/ProfileManagerMenu.lua` | 0x1C95248 |
| Player Details | `Profiles/PlayerDetailsMenu.lua`, `Profiles/playerdetails.lua`, `Profiles/CreateName.lua` | 0x1C91C14, 0x1C8D620, 0x1C89AF0 |

Offsets are the chunk start (`\x1bLuaQ` header) in `offline.wad`, read with `src/tools/luadis.py`. **V**

## What each screen reads

- **Statistics**: one table for the loaded profile, from `game.stat_player()`: `name`, `totaltime`, `races`,
  `completed`, `podiums`, `wins`, `polepositions`, `dnf`, `totalpenalties`, `laps`, `topspeed` (N/A at 0) and the
  percentages derived from them (`Records/Stats.lua`, function 4). The screen reads no file. **V**
- **Lap Records**: `game.stat_overallrecords()` per circuit with `trackinfo`; the Target column is the profile's
  target, and `game.reward_circuit` decides the unlockable one (Jerez) (`Records/OverallLaps.lua`). **V**
- **Trophy Room**: `game.unlock_trophy()` (the list unlocked now) and `game.reward_trophy(n)` for n = 1..20; it also
  calls the profile save itself (`m_kSaveProfile` / `m_kAutoSaveProfile`). Its draw function returns before drawing
  anything while `mTransitionPercent <= 0`, so a screen whose transition never finishes is blank, not an empty room.
  **V**
- **Profile Manager**: the four rows go through the memory card portal
  (`g_MemoryCardPortal_GlobalData.m_kSaveProfile / m_kLoadProfile / m_kDeleteProfile`); create asks
  `MSG_CREATE_NEW` (yes/no) first, then the name and face dialogs (`Profiles/ProfileManagerMenu.lua`). **V**
- **Player Details**: name, nationality, head and helmet from `profileFirstName` / `playernationality` /
  `profileQuickName`, drawn over the 3D garage (`Profiles/playerdetails.lua`). **V**

## Save data, as the host answers it

- One directory per profile under `ps3_data/dev_hdd0/home/00000001/savedata/<DIRNAME>/`, `DIRNAME` =
  `BCES00005455146632P000`, `P001`, ... (`src/runtime/hle_savedata.cpp:45`): the game's files plus `_params.bin`, the
  system parameters block the game hands over. **V**
- Creating a profile at boot writes `USR-DATA` (146,632 B), `ICON0.PNG`, `PIC1.PNG` and `ICON1.PAM` into
  `BCES00005455146632P000` (`savedata: file op 1 'USR-DATA' offset 0 size 146632 -> 146632 bytes`, run log). **V**
- The list dialog was host UI (`up/runtime/overlay.cpp`, ImGui + SDL, removed in the browser fork). The browser stub
  returns `UNAVAILABLE` (`src/runtime/host_web.cpp:save_list`), so in the browser every save-data list is answered by the
  automatic choice in `run_list` (`src/runtime/hle_savedata.cpp`). **V**
- That choice follows the game's `focusPosition` first (5 new data, 3 latest, 4 oldest, 0 focusDirName), then its
  fixed list, then the first directory. Measured from Profile Manager (two profiles, boot made P000): **V**
  - Create: `save list ... 1 dirs -> no dialog: focus 5, 1 fixed, new '...P001' -> '...P001' (new)` — P001 is made.
    Before the change the fixed list came first, so this save would have gone into `fixed[0]`, the profile it points
    at. **I** (the branch order, not a run of the old code)
  - Save: `no dialog: focus 0, 2 fixed, new '...P002' -> '...P001'` — `focusDirName` names the current profile.
  - Load: `load list ... 2 dirs -> no dialog: focus 3, 2 fixed, new '' -> '...P001'`, then
    `file op 0 'USR-DATA' offset 0 size 146632 -> 146632 bytes`: the newest profile, as the game's sort asks.

## Open

- **V**: the Trophy Room's first entry is slow, not broken: it links ~40 new shader programs (one frame of 943 ms with
  `prog=18`, the next 425 ms with `prog=21`, `[perf] g` in the run log), the page's fps counter reads 1 and the screen
  is still white at +10 s (`web/shots/pr_trophies_blank.webp`), and at +60 s the penthouse room draws at 31 fps
  (`web/shots/pr_trophies_room.webp`). No trophy hangs on a fresh profile: they come from `game.reward_trophy`, i.e.
  championship rewards, **U** whether one race can unlock one.
- **U**: which entry LoadProfile takes in the browser when two profiles exist (the newest, from the game's sort,
  since the dialog is a stub). DeleteProfile deletes nothing there: `run_delete` needs the dialog
  (`savedata: delete needs the save data dialog; nothing deleted`).
- **U**: `Miles raced` stayed 0 while `Laps raced` counted 6 after one Silverstone race (`web/shots/pr_statistics_after_race.webp`);
  the guest's own mileage counter, not a host value.

## Pre-seeded PS3 profiles & native Lua menus (browser, 2026-12-03)

- **USR-DATA layout (146,632 B, V)**: `0x001C` u32 BE profile ID, `0x0368` first name (32 B), `0x0388` surname (32 B),
  `0x03A8` short code (9 B), `0x03B1` display first (32 B), `0x03D1` display surname (32 B), `0x03F1` display code (15 B),
  `0x0400` nationality (32 B). No header checksum; patching these fields + `_params.bin` (`0x080` subtitle, `0x100` detail)
  loads cleanly in `cellSaveDataListLoad`.
- **5 ready profiles (`src/wasm/seed_profiles.json`, 45 KB sparse)**: `pre_web.js` seeds `BCES00005455146632P000..P004`
  (Alonso, Schumacher, Raikkonen, Button, Webber) into IDBFS when empty (bypass with `F1CE_NO_SEED=1`).
- **First-menu profile picker & native Multiplayer (`src/runtime/hle_frontend.cpp`)**:
  - On `Manage Profiles` (`LoadProfile|CreateProfile|DeleteProfile`), Lua shows all 5 ready profiles immediately (`boot_profiles`);
    selecting one calls `os.getenv("F1CE_SET_PROFILE:<dir>:<drv>:<tag>")` -> `host::select_profile` (`setenv("F1CE_PROFILE", ...)`)
    and invokes `LoadProfile` in-place with zero page reload.
  - On `MainMenu -> MultiPlayer`, Lua opens the native Multiplayer panel (`GRAND PRIX ONLINE`, `FREE PRACTICE ONLINE`, live `/rooms`
    entries synced via `F1CE_ROOMS_FETCH` / `F1CE_ROOMS_SYNC`).
  - **Hard constraints (guarded by `tools/verify_invariants.py`)**: Lua 5.1-work fails at `> 24` locals per function; never allocate
    `sprite()` userdata inside `onRender`; never put `/[...\n...]/` regex literals inside `EM_JS(...)`.

## Lua 1 MiB Fixed Pool & Once-per-VM Patch (V, 2026-12-04)

- **V** Guest `sub_00074964` initializes Lua's custom allocator (`sub_0058595C`) with `TOC[-29096]` (`0x19000` = 100 KB) and
  `0x100000` (1 MiB, `census/names_loading_lua.tsv`). `lua_l_alloc` (`0x585830` -> `0x5865F0`) routes allocations `< 0x400`
  (1024 B) to the fixed slab pools and `>= 0x400` to `sub_0001A9BC` (PS3 Large heap), so `lua_gc(L, 3)` (`totalbytes >> 10`)
  can reach ~1825 KB cleanly while `< 1024 B` slab OOMs (`LUA_ERRMEM=4`) hit `ClassOverviewBorder.lua` whenever `kPatch`
  recompiles on every script (`sub_00074CC0` -> `attempt to call a string value` -> `sys_prx_exitspawn_with_level`, leaving
  `AsyncRender` painting `LOADING` while `main` exited).
- **V** `src/runtime/hle_frontend.cpp` compacts `kPatch` (`compact_lua`), installs `F1CEApply` once per `lua_State` (using a
  116-byte probe for subsequent scripts), and invokes `lua_gc` (`kLuaGC = 0x58949C`: `what=3` count KB, `what=2` collect)
  in `lua_script_loaded` and `lua_script_ran`, keeping `ClassOverviewBorder.lua` at ~566 KB and total Lua allocations (both `<1024 B` slab and `>=1024 B` PS3 heap) at ~1825 KB peak with 0 OOMs (verified by `tools/qa_loading.mjs`).
- **V** `lua_throw_hook` (`0x58DDA4`) and `sys_prx_exitspawn_with_level` (`src/runtime/hle_sys.cpp`) emit `FATAL:` lines matched
  by `src/wasm/index.html` (`watch`) so main-thread deaths surface an error banner immediately.

## START RACE to the grid: where the 7.5 s went

- **V** Quick Race START RACE -> first scene frame took ~7.5 s (Air, cold; mini lane, same split): 2.8 s before the first
  track file opens (no disc read), ~2 s of track reads, ~2 s after. Two timers are native, none is Lua:
  - The front-end graph (`0x7DC3C` update, screen phases `0x8A0D4`: `{id, float duration}` per phase, durations read from
    the graph data in offline.wad) plays the PreRace fade (MAIN_TRANSITION_OUT 0.52 s), a 1.5 s node with no
    `getPercentage` call, and the white screen's SIMPLE_TRANSITION_OUT (0.5 s) before `game.start_loading` opens the
    track. Measured with a wrapped `graph.getPercentage` (the Lua scripts never print in the gap).
  - The Loading screen fades for D = 2.0 s at both ends: `0x24FD00` (fade in) and `0x24FE6C`/`0x250200` (Stop_Loading,
    loop while elapsed < D, then 3 frames). D is the `.data` float `0x10009C80`, read only there.
- **V** After the loading screen the remaining ~1.8 s of white is the scene's first frames: 21-30 fps, 45-61 shader
  programs linked, 86 textures decoded in that second (`[perf] g` prog=/tex=), plus the 0.5 s in/out white fades. It is
  work, not a wait, and was left alone.
- Change: `shorten_loading_fade` (D = 0.3 s, `F1CE_LOAD_FADE`), and a faster guest clock (`sys_time_get_system_time`,
  `F1CE_HANDOFF_SPEED`, default 6) from a race-start graph outcome (`H.outcomeSent`: `Start`, `StartTestDriveWithGhost`,
  `TVMode`, sent through `graph.outcome` or a menu's `customOutcome`) until the track
  file opens (`frontend_file_opened`, fs.cpp), 4 s cap; the offset gained is kept so the clock never steps back.
  Result in the mini lane: START RACE -> scene reveal 7.5 s -> 4.5 s. A menu that activates before the track opens
  closes the window (`F1CE_RACE_HANDOFF_END`: Career's Start opens menus). Race outcome -> track file open, x1 -> x6
  (mini lane, 2026-12-05): Quick Race 2.79 -> 0.91 s, Race Weekend 2.73 -> 0.75 s, Time Trial 3.19 -> 0.70 s.
  ONLINE.BIN has no Lua probe (`lua_script_ran` is only in the EBOOT recomp), so the online GP keeps its transitions.
  The attract loop at Press Start sends `Attract` (a movie), not a race.
