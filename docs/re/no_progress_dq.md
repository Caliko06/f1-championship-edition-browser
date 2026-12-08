# No-progress disqualification ("Circuit Violation")

Verdict: **the game's own rule, not a host defect.** A car that makes no progress gets disqualified by guest
code, computed from guest data only. The host contributes ticks and the pad; it has no input to the decision.

## The rule

`0x00130864` (0x648 bytes) is the circuit-violation tick, tail-called at the end of the per-car rules tick
`0x00130EAC` (`src/generated/ppu_006.cpp:49562`). It reads, in this order:

| what | where | instruction |
|---|---|---|
| race clock (ticks) | `0x100DB35C` (TOC slot `0x7096BC`) | `0x130A3C` `lwz r9,0(r11)` |
| last progress tick, per car | `car+0xFC` | `0x130A38` `lwz r0,0(r24)` |
| elapsed = clock - last | | `0x130A40` `subf r9,r0,r9` |
| threshold in ticks | `int((A*0.5 + B) * C)` | `0x130A10`–`0x130A50` |
| fire when elapsed > threshold | | `0x130A54` `cmpw` / `0x130A58` |

* `A = f32(0x10041BA8)` (`0x130A10`, TOC -23200), `0.5` = `0x3F000000`, `B` = a duration in seconds,
  `C = f32(0x10041BA4)` (`0x130A34`, TOC -23196). `A` and `C` are a reciprocal pair: at run time in the browser
  they read **0.01660** and **60.241** (`A*C = 1.0000`), so the threshold is `int(15*60.241 + 0.5)` = **904 ticks**
  for `B = 15.0`. The 904 in the plan row comes from here; it is 15 s of the guest's own clock, not 62 ticks/s.
* Three call sites use three durations: `B = 15.0` (`0x41700000`, `0x130A24`), `B = 10.0` (`0x41200000` at
  `0x130B2C`, compare `0x130C08`) and `B = 20.0` (`0x41A00000` at `0x130D90`, compare `0x130D38`).
* Guards before the compare (`0x130998`–`0x1309EC`, then `0x130A00`): `car+0xF8` bit `0x01000000`, `car+0xEC`
  bit 0, `car+0xEC` bit `0x20000` clear, `car+0x68>>28` (pit state, 0 = on track) == 0, `ld32(world+0x1AC0) != 0`,
  and `r31 = 0x000C181C(car)` == 0 (no other car pending). The car constructor zeroes `car+0xFC` (`0xC1B4C`) and
  `0x000C050C` zeroes the clock (`0x100DB35C`, TOC -26928) when the session starts, so elapsed is session time.
* After the compare: `0x000C246C(car, (s16)car+0x60)` must be non-zero (`0x130A64`), the `car+0x1A58` session bits
  must not be `0x04000000`/`0x08000000`, and the four wheels are scanned for surface ids **39..41 (0x27..0x29)**
  (`0x130C4C`–`0x130CAC`, `addi r0,-39` / `cmplwi r0,2`).
* Disqualification: `0x130CD0` calls `0x0012BBE0(car, 17)`, `0x130EA4` calls `0x0012BBE0(car, 5)` (reason 5 is the
  no-wheel-on-39..41 branch, reason 17 the other). `0x12BBE0` stores the reason at `car+0xF6` (`0x12BCD0`
  `stb r4,246`), sets `car+0xF0 |= 8` (`0x12BC44`/`0x12BC4C`) and `car+0x68 |= 0x0C000000` (`0x12BCC4`–`0x12BCCC`),
  which is what takes the car out of the race and moves it to its pit box.

The same rule is visible from the other side: `car+0xF0` bit `0x8000` and `car+0x68` bits `0x0C000000` are what
`hle_mfd.cpp`/`hle_penalties.cpp` already test as "finished / retired / disqualified".

## What was observed (own copy, browser build, Silverstone Quick Race)

* Car driven with W until it crashes and stops: last frame with the HUD reads **Current 0:14.3** with the car
  stopped against the barrier, and the next frame is the DQ screen. `web/shots/m6_noprogress_timer_14s.jpg`.
* Car left standing from the grid (gear R/N, no progress): same banner, and the game has moved the car to the pit
  box. `web/shots/m6_dq_circuit_violation.jpg`, and the older `web/shots/m4_dq_circuit_violation_orq.webp`.
* No capture shows the DQ while the car is crossing checkpoints; the rule resets `car+0xFC` on progress.

## Why it cannot be ours

The clock (`0x100DB35C`), the per-car mark (`car+0xFC`) and every guard are guest memory written by guest code
(`0xC050C`, `0xC1B4C`, `0x130864` itself). The host supplies ticks and the pad only; there is no host position,
distance or frame value in the comparison. A lost frame or a stale host position can delay ticks, but it cannot
advance the guest clock or move the car's mark, so it cannot make this rule fire. Under load the DQ arrives later
in wall time because the guest ticks slower; it still fires at the same point of the guest's own clock.

## UNKNOWN

* Reason byte 5 vs 17 at each capture (not read at the DQ moment; the on-screen string lives in the front-end data,
  not in EBOOT).
* Exact elapsed ticks at the DQ: the physics-car object was not reachable from the page (the driver list points at
  an entity whose fields do not match the rules car), so only the HUD clock bounds it (14.3 s just before the DQ).
* The 10 s branch needs `ld32(0x100DB368) == 0` (`0x130A04`); the writer of that global was not found, so which
  duration applies to the human car is inferred from the ~15 s observation, not proven.
