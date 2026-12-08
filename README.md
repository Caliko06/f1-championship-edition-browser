# Formula 1 Championship Edition (PS3) in the Browser — Static Recompilation to WebAssembly & WebGL2

**FCE** is a browser port and host runtime for *Formula 1 Championship Edition* (PlayStation 3, `BCES-00005`, 2007), running natively in Chrome, Edge, and Safari via **PS3 static recompilation** (Cell Broadband Engine PowerPC64 PPU & SPU lifted to C++ and compiled with Emscripten to **WebAssembly** with pthreads + SIMD), a **WebGL2 RSX graphics backend**, **Web Audio (`AudioWorklet`)**, on-demand **HTTP Range / OPFS** disc streaming, and **Cloudflare Workers + R2 + Durable Objects** multiplayer.

This repository does **not** distribute copyrighted game assets (`EBOOT.BIN`, `ONLINE.BIN`, tracks, textures, audio, or movies). It compiles and runs against a user-supplied unpacked retail `BCES-00005` (Europe, `01.00`) disc. A reference deployment built from this codebase runs at [f1champs.cc](https://f1champs.cc).

| Silverstone — Formula 1 Championship Edition PS3 in WebGL2 (1080p, 4x MSAA, 16x AF) | Monza — RSX-to-WebGL2 rendering with motion blur in the browser |
|---|---|
| ![Formula 1 Championship Edition PS3 Silverstone running in WebAssembly and WebGL2](web/shots/m5_driver_alonso_renault.webp) | ![Formula 1 Championship Edition PS3 Monza main straight rendered in WebGL2](web/shots/m5_drive_monza.webp) |

---

## PS3-to-WebAssembly Architecture

Instead of emulating PowerPC64 or Cell SPU instructions dynamically at runtime, this port lifts both retail PS3 executables (`EBOOT.BIN` for offline/Free Practice and `ONLINE.BIN` for Grand Prix multiplayer) into C++ ahead of time and compiles them to WebAssembly (`f1ce.wasm` and `f1ce_online.wasm`) using Emscripten pthreads and WASM SIMD.

```text
Retail PS3_GAME (BCES-00005, user-supplied)
   │
   ├─► tools/dump_elf.cpp + src/runtime/self_decrypt.cpp   Decrypt EBOOT.BIN & ONLINE.BIN -> ELF64
   ├─► src/tools/recomp.py + spu_native_fn.py              Static PPU (PPC64) & SPU lifting -> C++
   │
   ▼  Emscripten (-pthread, WASM SIMD, flat linear memory)
f1ce.wasm + f1ce_online.wasm                               Precompressed Brotli-11 (~5 MB each)
   │
   ├─► src/runtime/rsx_gl.cpp                              RSX FIFO command stream -> WebGL2 (1080p, 4x MSAA, 16x AF)
   ├─► src/runtime/host_web.cpp                            AudioWorklet (48 kHz), input/rumble, frame pacing
   ├─► src/wasm/data_range.cpp                             HTTP Range LRU + OPFS boot cache + Brotli grid (.brc)
   ├─► src/runtime/hle_*.cpp                               LV2/SPURS/SaveData/PSN/MUIS HLE + native LZSS/Bink paths
   │
   ▼  COOP/COEP (SharedArrayBuffer) + Range + WebSocket
web/serve.py (local)  === protocol parity ===  deploy/{worker,room,practice}.mjs (Cloudflare Workers + R2 + DOs)
```

### Core Engineering Behind the Port

- **RSX FIFO to WebGL2 at full visual fidelity (`src/runtime/rsx_gl.cpp`):** Translates PS3 RSX command buffers directly to WebGL2 at native 1920x1080 with 4x MSAA, 16x anisotropic filtering, cubemap reflections, shadow passes, and motion blur. Cold-browser first-frame stalls from WebGL shader/pipeline compilation are eliminated by recording used pipelines (`programs.bin`) and warming them in the menus (`pipe_warm_step`, seeded via `tools/gen_shader_seed.mjs`).
- **On-demand PS3 disc streaming over HTTP Range + OPFS (`src/wasm/data_range.cpp`, `tools/stage_brc.py`):** A PS3 disc is multi-gigabyte and cannot be downloaded upfront. Disc files are sliced into a deterministic Brotli chunk grid (`.brc`), fetched on demand via HTTP Range requests on a dedicated I/O worker backed by an LRU cache and OPFS persistence, with priority preemption so live guest reads override background track/image warming.
- **Dual-image PPU/SPU lifting & native fast paths (`src/tools/recomp.py`, `src/runtime/hle_*.cpp`):** `EBOOT.BIN` and `ONLINE.BIN` are lifted independently with separate hook tables. Streaming LZSS decompression runs natively (`EBOOT 0x41208`, `ONLINE.BIN 0x41D60`), and Bink video decoding runs through the guest decoder.
- **PS3 LAN/PSN/MUIS multiplayer over WebSockets & Durable Objects (`deploy/room.mjs`, `deploy/practice.mjs`):** Emulates the PS3 lobby and packet layer over Cloudflare Durable Objects (with 1:1 local parity via `deploy/dev_server.mjs` proxied by `web/serve.py`, verified by `tools/protocol_conformance.mjs`).
- **Mechanical drift & OpSec verification (`census/`, `tools/verify_invariants.py`):** Every file changed relative to upstream is mechanically tracked in [`census/patches.tsv`](census/patches.tsv) (`python3 tools/patches.py`), every runtime `F1CE_*` flag is generated into [`census/flags.tsv`](census/flags.tsv) and `src/runtime/flags_known.inc` (`python3 tools/flags.py`), and architectural/OpSec invariants run in under a second via `make test`.

### Known Constraints

- Requires **Cross-Origin Isolation** (`COOP`/`COEP`) for `SharedArrayBuffer` (Emscripten pthreads), so any remote host must serve over HTTPS.
- Online multiplayer is **desktop-only** (mobile browsers are gated in `src/wasm/index.html`).
- Retail disc decryption and symbol hooks target **BCES-00005 (Europe, `01.00`)** specifically; other regions/revisions are untested.

---

## Build & Run Locally

### Prerequisites

| Tool | Minimum version | Purpose |
|---|---:|---|
| [Emscripten (`emcc`, `emcmake`)](https://emscripten.org/) | `3.1.50` | Compile runtime + lifted PPU/SPU C++ to WebAssembly |
| CMake + Ninja | `3.20` / `1.10` | Configure and build `f1ce` + `f1ce_online` |
| Python 3 + C++20 compiler (`clang++`/`g++`, `zlib`) | `3.10` | `bootstrap` ELF decryption, lifting, `web/serve.py`, verification |
| Node.js + npm | `20.0` / `10.0` | Worker unit tests, protocol conformance, pinned `wrangler` |
| `brotli`, `rclone` *(optional)* | any | `make brc` chunk compression and Cloudflare R2 uploads |

### Steps

1. **Clone and check the toolchain:**
   ```sh
   git clone https://github.com/Caliko06/f1-championship-edition-browser.git fce && cd fce
   make install-deploy   # installs pinned wrangler in deploy/
   make doctor           # checks toolchain, disc, generated sources, and staged site
   ```

2. **Supply your own unpacked `BCES-00005` disc under `game/`:**
   ```text
   game/PS3_GAME/
     PARAM.SFO
     USRDIR/EBOOT.BIN
     USRDIR/ONLINE.BIN
     USRDIR/...
   ```
   *(The path `game/[BCES-00005]-Formula 1 Championship Edition/PS3_GAME` is also auto-detected.)*

3. **Decrypt, lift, build, verify, and serve:**
   ```sh
   make bootstrap   # once per disc: decrypts ELFs into src/input/ and generates PPU/SPU C++
   make build       # builds f1ce + f1ce_online and stages build-wasm-web/site/
   make test        # invariants, flag/patch registries, Worker tests, protocol conformance, deploy dry-run
   make serve       # serves http://127.0.0.1:8090/ with COOP/COEP, Range, and /room + /practice WS
   ```
   Open `http://127.0.0.1:8090/?F1CE_SKIP_INTRO=1` in Chrome, Edge, or Safari.

4. **Manifest profiles and Brotli chunks (optional):**
   - Default manifest profile is `chill` (8 circuits, English, ~3 GiB). Pass `-DF1CE_DATA_MANIFEST=lean` (19 circuits, ~5.2 GiB) or `all` (full disc, ~11.3 GiB) to `make configure`.
   - Run `make brc` to stage Brotli grid chunks under `build-wasm-web/site/brc/`.

---

## Runtime Flags & Controls

Runtime options are passed as URL query parameters (e.g. `/?F1CE_SKIP_INTRO=1&F1CE_60FPS=1`):

| Flag | Example | Effect |
|---|---|---|
| `F1CE_SKIP_INTRO` | `1` | Skip boot splash and intro movie |
| `F1CE_60FPS` | `1` | 60 Hz race tick + 3+3 split cubemap updates |
| `F1CE_SCALE` | `1920x1080` | Internal render resolution (default `1920x1080` + 4x MSAA) |
| `F1CE_LANGUAGE` | `english` | Front-end / commentary language |
| `F1CE_QR_TRACK` | `monaco` | Pre-select Quick Race circuit |
| `F1CE_QR_DRIVER` | `alonso` | Pre-select Quick Race driver |
| `F1CE_NET_NAME` | `ALO` | Multiplayer lobby callsign |
| `F1CE_NO_SEED` | `1` | Start with empty save slots (disable pre-seeded profiles) |

Full machine-generated registry: [`census/flags.tsv`](census/flags.tsv).

Controls: `W`/`S` or `↑`/`↓` (throttle/brake), `A`/`D` or `←`/`→` (steer), `Z`/`Space` (confirm), `X`/`Esc` (back), `Enter` (start/pause), `Q`/`E` (shift), `I`/`J`/`K`/`L`/`B` (chase-cam look), `F3` (FPS), `F5`/`F6`/`F7` (MFD), `F2` (typing mode). Standard W3C Gamepads (including rumble) are supported natively.

---

## Repository Layout & Documentation

| Path | Role |
|---|---|
| [`src/`](src/) | Forked PPU/SPU recompilation tools, LV2/HLE/SPURS runtime, WebGL2 RSX renderer (`rsx_gl.cpp`), and browser shell (`src/wasm/`) |
| [`web/serve.py`](web/serve.py) | Local HTTP/WebSocket dev server (COOP/COEP, Range, `.brc`, `/room`, `/practice`) |
| [`deploy/`](deploy/) | Cloudflare Worker (`worker.mjs`), Durable Objects (`room.mjs`, `practice.mjs`), R2 uploader (`upload.py`), and `deploy.py` |
| [`tools/`](tools/) | Invariant checks (`verify_invariants.py`), protocol conformance (`protocol_conformance.mjs`), E2E/QA harnesses, BRC/manifest builders |
| [`census/`](census/) | Machine-checked registries (`flags.tsv`, `patches.tsv`, `files.tsv`, `eboot.json`, `imports_eboot.tsv`, `names_*.tsv`) |
| [`docs/`](docs/) | [`ARCHITECTURE.md`](docs/ARCHITECTURE.md), [`SELF_HOSTING.md`](docs/SELF_HOSTING.md), [`BLUEPRINT.md`](docs/BLUEPRINT.md), and RE notes in [`docs/re/`](docs/re/) |

- **[Architecture](docs/ARCHITECTURE.md)** — WASM memory map, WebGL2 RSX translation, Range/OPFS streaming, and multiplayer protocol.
- **[Self-Hosting](docs/SELF_HOSTING.md)** — Deploying a fork to Cloudflare Workers + R2 + Durable Objects.
- **[Contributing](CONTRIBUTING.md)** — Patch/flag registries, dual-server parity, and test gates.
- **[Security & OpSec](SECURITY.md)** — Secret handling, private-gate configuration, and automated OpSec checks.

---

## Engineering Credits & Attribution

- **Browser Port, WebGL2 RSX Backend, Streaming Runtime & Multiplayer Engineering:** Designed and built by **Caliko06** — covering the Emscripten WebAssembly runtime (`EBOOT.BIN` + `ONLINE.BIN`), WebGL2 RSX FIFO renderer and shader-seed pipeline warming, AudioWorklet + W3C Gamepad/rumble host, HTTP Range + OPFS + Brotli `.brc` streaming layer, PS3 LAN/PSN/MUIS HLE and Cloudflare Workers + R2 + Durable Objects multiplayer servers, and the automated conformance/invariant test suite.
- **Upstream Static Recompilation Base:** Built on top of [`mauricristiano95-hub/F1_CE_PS3`](https://github.com/mauricristiano95-hub/F1_CE_PS3) (`ec02474`; no upstream license file present). Every modified, added, and unchanged file relative to upstream is tracked in [`census/patches.tsv`](census/patches.tsv).
- **Legal Note:** *Formula 1 Championship Edition* is © Sony Computer Entertainment Europe / Studio Liverpool. This repository contains no Sony or FOM copyrighted assets.
