# Architecture

This document is the current system map for FCE in the browser. For the original 2026-11-30 feasibility study, see [`docs/BLUEPRINT.md`](BLUEPRINT.md). For reverse-engineering deep dives with guest addresses, see [`docs/re/`](re/).

---

## 1. Static Recompilation Pipeline

`FCE` compiles two PS3 retail executables from a user-supplied `BCES-00005` disc into two WebAssembly modules that share one C++ host runtime:

| Guest executable | Generated C++ | WASM output | Role |
|---|---|---|---|
| `USRDIR/EBOOT.BIN` | `src/generated/` | `f1ce.wasm` + `f1ce.js` | Offline modes (Quick Race, Time Trial, Race Weekend, World Championship) + Free Practice Online ghosts |
| `USRDIR/ONLINE.BIN` | `src/generated_online/` | `f1ce_online.wasm` + `f1ce_online.js` | Grand Prix Online lobbies and synchronized multiplayer races |

`make bootstrap` runs:
1. `tools/dump_elf.cpp` + `src/runtime/self_decrypt.cpp`: decrypts retail SELF images in memory and verifies their expected image hashes (`census/eboot.json`).
2. `src/tools/recomp.py` (offline + `online`): lifts PowerPC64/AltiVec PPU functions and jump tables to C++ chunks.
3. `src/tools/spu_native_fn.py`: lifts hot SPU kernels (geometry/skinning/audio) into native C++ functions.

`make build` invokes Emscripten + Ninja (`src/CMakeLists.txt` + `src/wasm/data.cmake`) and stages a self-contained site under `build-wasm-web/site/` (`index.html`, `f1ce.{js,wasm}`, `f1ce_online.{js,wasm}`, `seed_profiles.json`, `online_warm.json`, `data_manifest.json`, and a local `PS3_GAME` symlink).

---

## 2. Guest Memory & Threading

- **Flat 1200 MiB identity-mapped WASM linear memory:** Linked with `-sGLOBAL_BASE=855638016` (816 MiB) and `-sINITIAL_MEMORY=1258291200` (1200 MiB) so guest 32-bit addresses map directly (`gmem(ea) = (u8*)ea`) with zero software address translation on hot loads/stores.
- **Host/guest boundary guards:** Because the C++ host heap lives inside the same 1200 MiB linear memory above guest ranges (`0x33000000..0x4B000000`), guest-controlled write paths validate `mem::writable` / `guest_write_ok` (see [`docs/re/host_memory_boundary.md`](re/host_memory_boundary.md)).
- **Emscripten pthreads:** PS3 LV2 PPU threads and SPURS SPU task workers run on real Web Workers backed by `SharedArrayBuffer`. Therefore, every server **must** send:
  - `Cross-Origin-Opener-Policy: same-origin`
  - `Cross-Origin-Embedder-Policy: require-corp`
  - HTTPS on any non-localhost origin (browsers disable `crossOriginIsolated` over plain HTTP).

---

## 3. RSX -> WebGL2 Renderer & Audio

- **Default visual quality:** `1920x1080` internal resolution, native PS3 4x MSAA, Motion Blur enabled, 16x anisotropic filtering, and trilinear mipmap promotion (`src/runtime/rsx_gl.cpp`, `src/runtime/rsx_common.cpp`).
- **WebGL2 translation:**
  - GLSL 3.30 shaders translated to GLSL ES 3.00 with `KHR_parallel_shader_compile`.
  - 2-way associative WebGL2 VAO cache (`g_web_vaos`, excluding streamed `g_ring.buf` draws and reclaiming VAOs on buffer eviction).
  - O(1) texture sampler state cache (`TexParamSlot` in `g_tex_params`) and 12-bit Morton LUT (`kSpread12`) for `F1CE_TEX_CPU` swizzle/decode fallback.
  - Zero-drop frame handoff via `transferFromImageBitmap` (`src/wasm/index.html`).
  - Throttled 1-row LUT readback drained at start of next frame to avoid mid-frame WebGL command buffer flushes.
- **Audio:** Guest `Audio_Thread` mixes 48 kHz stereo floats into a lock-free shared-memory ring read by a Web Audio `AudioWorklet` (`src/runtime/host_web.cpp`; see [`docs/re/audio.md`](re/audio.md)).
- **Saves:** `/ps3_data/dev_hdd0` persists in browser IndexedDB (`IDBFS`) with an automatic flush on `pagehide` (`src/wasm/pre_web.js`) and 5 pre-seeded `BCES00005*` profiles (`src/wasm/seed_profiles.json`).

---

## 4. Disc Streaming, OPFS & Brotli Grid Chunks (`.brc`)

The page never bundles disc assets into WASM:
1. **Manifest (`data_manifest.json`):** Built by `tools/make_manifest_web.py` in three profiles (`chill`: 8 circuits / ~3 GiB, `lean`: 19 circuits / ~5.2 GiB, `all`: full disc / ~11.3 GiB). `src/runtime/hle_frontend.cpp` trims menus to served tracks so unserved rows never hang.
2. **OPFS Boot Cache (`fce-boot-v1` / `fce-wasm-v1`):** `src/wasm/index.html` downloads and compiles `f1ce.wasm` in parallel with `EBOOT.BIN`/`PARAM.SFO`, caching them in Origin Private File System (OPFS; warm OPFS Liftoff compiles complete in ~38–287 ms). On desktop idle after EBOOT's curtain hides, `fceWarmOnline()` warms `f1ce_online.wasm`, `ONLINE.BIN`, and `online_warm.json` in parallel (`Promise.allSettled`, resilient to concurrent tabs), while `/rooms/stream` proactively warms the active lobby's circuit into OPFS before the player clicks Join. On warm visits (`programs.bin` already present in IDBFS), `src/wasm/pre_web.js` unblocks boot immediately after `syncfs(true)` and stages any background `shader_seed.bin` additions into `seed_pending.bin` (merged synchronously on the next `preRun` before boot so `rsx_common.cpp` `db_record` never races `programs.bin`).
3. **Range LRU & IO Worker (`src/wasm/data_range.cpp`):** Dedicated Web Worker with a 192 MiB C++ LRU, 1 MiB minimum reads, 4 MiB aligned coalescing, sliding prefetch window, foreground `priority:'high'` vs background/warm `priority:'low'` hints, foreground preemption of non-covering in-flight warm fetches back into `warmQ`, retry with backoff, and idle timeouts.
4. **Brotli Grid Chunks (`.brc/`):** `tools/stage_brc.py` slices compressible tracks/audio WADs on a deterministic grid (`[0, 1 MiB)`, `[1, 4 MiB)`, then 4 MiB steps) and compresses each slice with Brotli. Progressive streaming decodes chunks on the fly so reads complete as soon as the prefix arrives. Grid math parity across Python, uploader, and browser JS is mechanically verified by `tools/verify_invariants.py`.

---

## 5. Multiplayer (Single Source of Truth)

All multiplayer routes (`/rooms`, `/rooms/*`, `/room`, `/room/*`, `/practice`, `/practice/*`) are implemented once in [`deploy/worker.mjs`](../deploy/worker.mjs) + Durable Objects [`deploy/room.mjs`](../deploy/room.mjs) and [`deploy/practice.mjs`](../deploy/practice.mjs):
- **Production:** Cloudflare Worker + Durable Objects (`deploy/worker.mjs`)
- **Local:** [`deploy/dev_server.mjs`](../deploy/dev_server.mjs) runs `deploy/worker.mjs` directly (`make serve`, `make e2e`); [`web/serve.py`](../web/serve.py) serves static/Range/`.brc`/`/perf` (and link-shaping via `tools/shaped.py`) while proxying all online routes to `dev_server.mjs`.

`node tools/protocol_conformance.mjs` verifies HTTP/WebSocket parity across `web/serve.py` and `deploy/dev_server.mjs`.

### Endpoints

| Route | Protocol | Purpose |
|---|---|---|
| `/`, `/f1ce*.wasm` (`.br`), `/PS3_GAME/*`, `*.brc/*` | HTTP GET/HEAD | Static shell, precompressed WASM, byte-range disc assets (`206`/`416`) |
| `/rooms` | HTTP GET | Active lobby summary (`{ active, rooms, pendingHost }`) with live `phase` (`booting`/`lobby`/`countdown`/`racing`/`hostless`), `inRace`, `hostReady`, and `joinable` |
| `/rooms/claim`, `/rooms/claim/release` | HTTP POST | Atomic 20 s single-active-lobby lease (`renew: true` never mints after expiry) |
| `/rooms/stream` | WebSocket | Real-time push notifications of lobby state and phase changes (with client 20 s ping keepalive, coalesced registry publishing, and automatic stale-room expiry pushes) |
| `/room` | WebSocket | Virtual LAN (`10.13.37.0/24`) relay for `f1ce_online.wasm` Grand Prix sessions (caches host LAN discovery beacons for 1-RTT joiner replay and pushes initial `F_READY` presence snapshots to `capTrack` joiners) |
| `/practice/<track>` | WebSocket | Zero-reload Free Practice live ghost pose relay (`practice_ghost.cpp`, replays fresh peer poses immediately on join and skips 10 min rotation on fixed single-track rooms) |

---

## 6. Verification & Mechanical Contracts

Run `make test` after any change. It executes:
1. `python3 tools/verify_invariants.py` — architectural, concurrency, RSX, JS syntax, BRC grid parity, and OpSec invariants.
2. `python3 tools/flags.py --check` — ensures `census/flags.tsv` and `src/runtime/flags_known.inc` match code.
3. `python3 tools/patches.py --check` — ensures `census/patches.tsv` matches `git diff 73d1527.. src/`.
4. `node deploy/test_worker.mjs` — hermetic Worker + Durable Object unit tests.
5. `node tools/protocol_conformance.mjs` — black-box parity suite running identical requests against `web/serve.py` and `deploy/worker.mjs`.
6. `python3 deploy/deploy.py --dry-run` — validates staging artifacts and upload plan offline.

Run `make e2e` for the full browser end-to-end suite (contracts + 2-client Free Practice with reconnect + 2-client Grand Prix race to finish).

---

## 7. Deep-Dive RE Notes (`docs/re/`)

| Document | Topic |
|---|---|
| [`docs/re/host_memory_boundary.md`](re/host_memory_boundary.md) | 1200 MiB linear memory map and guest write guards |
| [`docs/re/data.md`](re/data.md) | Disc manifest profiles, HTTP Range streaming, per-track transfer profiles |
| [`docs/re/online_e2e_map.md`](re/online_e2e_map.md) | Multiplayer Free Practice & Grand Prix Online internals + falsified approaches |
| [`docs/re/frontend.md`](re/frontend.md) | Lua menu scripts, profile manager, save data layout, loading screen pacing |
| [`docs/re/input.md`](re/input.md) | `cellPadGetData`, keyboard/gamepad merge, dual-port support |
| [`docs/re/audio.md`](re/audio.md) | `cellAudio`, engine sound hooks, `AudioWorklet` pipeline |
| [`docs/re/video.md`](re/video.md) | Guest Bink (`.bik`) decode and missing-movie fallback (`singlmov.bik`) |
| [`docs/re/settings.md`](re/settings.md) | Options forms (`DrivingAids`, `ScreenLayout`, `DisplaySettings`) -> `game.*` bindings |
| [`docs/re/timetrial.md`](re/timetrial.md) | Time Trial timing fields and ghost save/load roundtrip |
| [`docs/re/quickrace_start.md`](re/quickrace_start.md) | Grid setup screen transition behavior |
| [`docs/re/world_championship.md`](re/world_championship.md) | World Championship weekend flow |
| [`docs/re/no_progress_dq.md`](re/no_progress_dq.md) | Circuit Violation (no-progress DQ) guest rule disassembly |
