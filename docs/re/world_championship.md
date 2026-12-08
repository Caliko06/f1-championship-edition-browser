# World Championship (Single Player > WORLD CHAMPIONSHIP)

Labels: **V** read in the cited source, run or log; **I** inferred from those facts; **U** not established.
Run evidence (Air, 2026-12-02, build `6940b65` with `F1CE_CAR_COUNT=1`): `bash tools/qa.sh championship` ->
`ok:true` at 92.4 s, `[qa] drive 1` at 71.7 s, page log `cars: 22 simulated, 22 moving, max 38.9 m/s`;
`bash tools/qa.sh championship_weekend` -> `ok:true` at 103.3 s, `[qa] drive 1` at 82.7 s. Pictures kept in
`web/shots/champ_weekend_race.webp` (gear 5, lap 0:01.2) and `web/shots/champ_race_after_end_practice.webp` (gear 5,
lap 0:01.0, 19th from 22nd). `qa-out/` is gitignored and pruned; both commands regenerate their logs.

## 1. Menu to the grid

- **V** The config screen is `MEN_CONT|MEN_COM_SNC|MEN_COM_SD|MEN_COM_ST|MEN_COM_DIF|MEN_COM_ROPT` with
  `MEN_COM_SNC` (START NEW CHAMPIONSHIP) highlighted. `Offline/PreRace.lua` (function 16 `customActivate`) inserts
  `MEN_CONT` only when `playerdatamanager.hasSimSeasonSave`, then start, driver, team, difficulty and race options;
  the mode is `mode_raceweekend_season`, so the CIRCUIT row is absent (offline.wad).
- **V** START NEW CHAMPIONSHIP calls `playerdatamanager.makeGameReadyToRunSimSeasonSave()` (same script, function 24),
  shows the loading screens, and lands on the weekend garage
  `MEN_GPW_CST|MEN_WC_PT|MEN_WC_SR|SAVE PROFILE|MSC_DEL|MEN_QUIT`.
- **V** `z` on `MEN_GPW_CST` opens START GRAND PRIX, `MEN_WN_RCE|MEN_GPW_MS` = RACE CAR EVOLUTION | CHOOSE SESSION
  (`PauseMenu/RaceWeekend/RCESelect.lua`: `rce` sets `game.race_car_evolution(true)` and `event_practice_f1`,
  `manual` sets it false and reports the outcome).
- **V** CHOOSE SESSION lists `MEN_GPW_FP1|MEN_GPW_FP2|MEN_GPW_SP|CAR_QUAL|MEN_GPW_R|SAVE PROFILE|MSC_DEL|MEN_QUIT`.
  `MEN_GPW_R` is the race: it opens the fuel/tyre screen `MEN_CSU_F_NPS|MEN_CSU_F_PS1|MSC_RFUEL`, then the grid.
- **V** A blind `drive` never leaves the garage. After a setup is chosen the hub highlights `MEN_GPW_WS`
  (WATCH SESSION), grey while no session is on screen, and every `z` re-activates the same menu. The bot must pick
  the row: `tools/qa.mjs` `championship` (CHOOSE SESSION, then `MEN_GPW_R`).

## 2. The weekend

- **V** Hub rows after a setup: `MEN_GPW_WS|MEN_WC_VS|MEN_GPW_SE|MEN_GPW_QS` =
  WATCH SESSION | VIEW STANDINGS | START EVOLUTION | END SESSION, over the header `FRIDAY PRACTICE 1 - 59:55`
  (session time left). START EVOLUTION (or the practice row) loads the session and the pad reaches the car
  (`[qa] drive 1`).
- **V** END SESSION asks `Are you sure you want to quit?` (NO/YES, YES is one RIGHT from NO) and the garage then lists
  `MEN_GPW_SP|CAR_QUAL|MEN_GPW_R|SAVE PROFILE|MSC_DEL|MEN_QUIT`: Practice 1 is gone, the rest of the schedule stays.
- **V** The race started from that list runs: `championship_weekend` ends Practice 1 first, and the car is at gear 5
  on lap 0:01.2 with the field around it (`web/shots/champ_weekend_race.webp`).
- **I** Sessions are consumed in schedule order and the list is what is left, so the race is reachable both from the
  full list at the top of the weekend and after ending sessions.
- **V** The 22-car field is the game's, not the host's: with `F1CE_CAR_COUNT=1` (src/runtime/car_log.cpp) the page log
  reads `cars: 22 simulated, 22 moving, max 38.9 m/s` in both Quick Race and the championship race.

## 3. Open

- **U** One direct race entry at the top of the weekend (2026-12-02 base) held on the grid for 45 s: start lights on
  screen, gear N, `Current --:--`, keys and pause/CONTINUE changed nothing. The same route raced in three later runs,
  so the root cause is unknown and no workaround is claimed.
- **U** Whether Practice 2 (`MEN_GPW_FP2`) is ever listed after Practice 1 ends was not sampled; the garage showed
  SP next.
