# Input: keyboard and gamepad into the guest's pad

Marks: **V** read in the code or the disc this session, **I** inferred, **U** open.

## The guest's pad structure

- **V** The guest imports `cellPadGetData` (`census/imports_eboot.tsv:51`, stub at `0x6de854`); that is the only pad
  data import (`cellPadGetInfo` / `cellPadInfoPressMode` / `cellPadSetPressMode` carry no state).
- **V** The HLE answers it in `src/runtime/hle_misc.cpp:36-52`: `s32 len = 24` and 24 `u16` after it, so a
  `CellPadData { len, button[24] }` with `button[0] = 0`, `button[1] = (7<<4)|2`, then

  | word | meaning | range |
  |---|---|---|
  | `button[2]` | digital1: select, L3, R3, start, up, right, down, left | bit mask |
  | `button[3]` | digital2: L2, R2, L1, R1, triangle, circle, cross, square | bit mask |
  | `button[4]` `button[5]` | right stick X, Y | 0..255, `0x80` centred |
  | `button[6]` `button[7]` | left stick X, Y: **analog steering** | 0..255, `0x80` centred |
  | `button[8..19]` | pressure: right, left, up, down, triangle, circle, **cross**, **square**, L1, R1, L2, R2 | 0..255 |

- **V** The guest already receives an analog left stick and an analog pressure per button from the keyboard path
  (`host_web.cpp` ramps `lx`, matching the historical `up/runtime/host_sdl.cpp` SDL mapping).
- **I** The throttle is the pressure of cross and the brake the pressure of square (`src/runtime/input_config.h:31`,
  `33`): the keyboard drives only by pressing those bits today.
- **V** The right stick turns the chase cameras (`hle_camera.cpp:218-219` reads `rx`/`ry`).

## Host path (browser)

```
page thread                         guest threads
----------                          -------------
Gamepad API poller (rAF) --raw frame-->  pad_state()  --CellPadData-->  cellPadGetData HLE
keydown/keyup listeners   --g_keys---->      |                             (hle_misc.cpp:36)
                                             `-- pad_apply(): dead zone, curve, bits, pressures
F1CE_PAD_TEST (env) -----raw frame-----------^
```

- **V** `host_web.cpp` `web_listen_pads` writes one raw frame per animation frame into `g_raw_pad` (seqlock, all zeros
  when no pad is attached or the tab is hidden); `pad_state` reads it and `pad_apply` builds the pad.
- **V** The keyboard mapping is unchanged and merged: sticks win when deflected, buttons and pressures take the max.

## Mapping (W3C standard mapping)

| pad | guest |
|---|---|
| left stick X/Y | `lx`/`ly`, analog, 12 % dead zone, linear |
| right stick X/Y | `rx`/`ry` (chase camera look) |
| A (south) | cross, pressure 255 |
| B (east) | circle |
| X (west) | square, pressure 255 |
| Y (north) | triangle |
| LB / RB | L1 / R1 |
| LT / RT | L2 / R2 with their travel as pressure; **while the player drives they also press cross (throttle) and square (brake)**, analog |
| d-pad | `digital1` up/right/down/left (+ `gp_dpad`, so `hle_mfd.cpp:405` can use it for pit tyres) |
| Back / Start | select / start |
| stick clicks | L3 / R3 |

## Flags

- `F1CE_PAD_TEST="t:field=v[;field=v],..."`: synthetic pad frames on `F1CE_INPUT`'s clock (seconds), fields `lx ly rx ry`
  (-1..1), `lt rt` (0..1), `b` (W3C button bits). Held until the next item; they go through `pad_apply` exactly as a
  real frame does, and win over a physically attached pad.
- The `[qa] pad` log line (once a second while the pad is off centre) prints the mapped pad and the player car's speed
  (`m/s`, `hle_mfd.cpp player_speed`): an input run's read-out.

## Open

- **U** A physical pad has not been run against this build (no hardware in this session). The code path it would take is
  the one the injection tests: `web_listen_pads` -> `g_raw_pad` -> `pad_state` -> `pad_apply`.
- **U** Whether the guest's in-race control settings read cross/square pressure or L2/R2 for throttle and brake; the
  triggers feed both while driving for that reason.
- **U** Rumble back to the pad (`host::pad_rumble` is empty in the browser) and the pad object's `vibrationActuator`.

## Two pads, and why there is no local two-player here

- **V** `cellPadGetInfo` now reports `now_connect = host::pad_count()` with vendor/product/status per port, and
  `cellPadGetData` serves ports `0 .. pad_count()-1` (length 0 above), instead of answering port 0 only
  (`src/runtime/hle_misc.cpp:18-54`). The guest polls ports 0..6 once at boot (`[qa] pad N polled`, `F1CE_PAD_LOG=1`).
- **V** `F1CE_PAD2=1` (URL query or env) adds a second browser pad on the numpad: 8 throttle, 5 brake, 4/6 steer,
  0 start, 1 back, with its own steering ramp (`src/runtime/host_web.cpp:45-53, 827-863`); `F1CE_INPUT` names ending in
  `2` (`cross2`) press it (`src/runtime/host_web.cpp:688-716`). Nothing in the default build changes: `pad_count()` is 1.
- **V** The PS3 front end has no local two-player entry. The game's own `MultiPlayer` item shows the `MSG_MP_PS3`
  confirm ("Are you sure you want to go to the Multiplayer feature? You will lose any unsaved progress.") and then
  takes `GoMultiPlayer`, which exitspawns `$USRDIR/ONLINE.BIN` (`src/runtime/hle_sys.cpp:69-86`). This build replaces
  that item with the host paddock, "MULTIPLAYER / NO ACTIVE LOBBY - CREATE SESSION / FREE PRACTICE ONLINE / GRAND PRIX
  ONLINE / BACK" (`src/runtime/hle_frontend.cpp:1085-1125`; picture `qa-out/2p/wait_12_Enter_CreateProfile_z_wait_5b7930.png`,
  run 2026-12-04). Both are online. The 2-player path (`game.gamemode(mode_custom_race_2p)`, `PreRace2P.lua`, text
  ids `MEN_2P`) sits inside `platform.IsPS2()` in `Scripts/Offline/MainMenu.lua` onSelect; no script sets that gamemode
  on PS3 except `PreRace2P` itself.
- **V** Forcing it from the host Lua patch (gamemode 7, then `menu:customOutcome("MultiPlayer")`) moves the graph but
  the game dies in `Common/NavigationBars.lua` (unprotected Lua error, "attempt to compare two nil values"): the PS3
  graph node for that outcome is the online handover. Box back cover: "1 Jogador"; manual p12: MULTIJOGADORES =
  online/LAN only.
- **U** Two cars under two inputs: no guest path on this disc reads pad 1 outside the dormant PS2 mode, so the second
  pad is served but unexercised in a race. The split-screen cameras `0xb..0xd` stay dormant with it
  (`census/names_2p.tsv`).
