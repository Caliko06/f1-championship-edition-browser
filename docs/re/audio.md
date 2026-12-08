# Audio path for the browser build

Labels: **V** read directly in the cited source/inventory; **I** inferred from those facts; **U** not established by the current tree/evidence.

## 1. Guest to host

- **V** The EBOOT imports `cellAudioInit`, `cellAudioPortOpen`, `cellAudioGetPortConfig`, `cellAudioPortStart/Stop/Close`, `cellAudioGetPortBlockTag`, plus audio-out state/config calls (`census/imports_eboot.tsv:93-114`). The HLE supports up to eight ports, allocates each guest ring, and advertises channel count, block count, byte size and base address (`src/runtime/hle_misc.cpp:229-243,504-549`).
- **V** The guest game owns the primary mix: its PPU `Audio_Thread` (`fn 0xAA4E8`) periodically drives the game's SPU audio jobs and writes port blocks. The HLE's `audio_loop` reads those finished guest blocks, applies each port's level, folds mono to stereo, and sums all started ports (`src/runtime/hle_misc.cpp:279-288,309-338`; the host scheduler's audio-thread priority is described at `src/runtime/core.cpp:906-908`). Thus there are two stages: game/SPU mix into guest port rings, then host-side port summing into the device stream.
- **V** `cellAudioInit` starts a detached native `std::thread` named `audio out`; this thread pulls guest rings and calls `host::audio_push` (`src/runtime/hle_misc.cpp`). It emits 256 frames per port per period at 48,000 Hz: 5.333 ms, or 2,048 bytes for stereo float (`src/runtime/hle_misc.cpp`; `src/runtime/host.h`). Period correction follows the queued device audio, targeting 30 ms.
- **V** Browser output (`src/runtime/host_web.cpp`): `host::audio_push` writes 48 kHz stereo floats into a shared-memory lock-free `AudioRing g_audio` (with a 250 ms / 12,000-frame queue cap matching the historical `up/runtime/host_sdl.cpp` SDL3 stream guard). `web_audio_start` starts a 48,000 Hz `AudioContext` (`latencyHint: 'interactive'`) and loads an inline `AudioWorkletProcessor` (`FceOut`) that reads `g_audio` directly from shared wasm memory (clamping >200 ms / 9,600-frame backlog down to 30 ms / 1,440 frames).

## 2. Engine sound and disc data

- **V** `engine_snd_hook` is a PPU recomp hook at guest `0x4C6280`, mapped by `src/tools/recomp.py`. It updates car grain-engine inputs/state (`+0x7C..+0x8C`, grain engine objects at `+0x74/+0x78`) and per-call filters (`src/runtime/hle_misc.cpp`). It is a CPU-side hook, not itself an SPU job; the actual audio workload still executes through the emulated SPU job system (`src/runtime/spu.cpp`, `src/runtime/hle_spurs.cpp`).
- **V** The frozen disc inventory records these audio `.wad` files and byte sizes (`census/files.tsv`, same relative paths under `game/[BCES-00005]-Formula 1 Championship Edition/PS3_GAME/USRDIR/`):

| Audio WAD | Bytes |
|---|---:|
| `audio/com/esp06.wad` | 457,945,088 |
| `audio/com/fin06.wad` | 453,685,248 |
| `audio/com/fre06.wad` | 390,332,416 |
| `audio/com/gbr06.wad` | 393,639,936 |
| `audio/com/ger06.wad` | 447,203,328 |
| `audio/com/ita06.wad` | 447,225,856 |
| `audio/com/por06.wad` | 482,347,008 |
| `audio/com_ts/ts_esp06.wad` | 32,069,632 |
| `audio/com_ts/ts_fin06.wad` | 32,825,344 |
| `audio/com_ts/ts_fre06.wad` | 25,147,392 |
| `audio/com_ts/ts_gbr06.wad` | 22,769,664 |
| `audio/com_ts/ts_ger06.wad` | 28,897,280 |
| `audio/com_ts/ts_ita06.wad` | 29,865,984 |
| `audio/com_ts/ts_por06.wad` | 34,940,928 |
| `audio/grainengine/alfa158_onboard/250f_ps3.wad` | 1,190,912 |
| `audio/grainengine/ferrari_external/ferrari_ps3.wad` | 1,681,024 |
| `audio/grainengine/ferrari_onboard/ferrari_ps3.wad` | 1,454,464 |
| `audio/grainengine/fw06_onboard/008_ps3.wad` | 992,256 |
| `audio/grainengine/fw18_onboard/1999_ps3.wad` | 1,438,848 |
| `audio/grainengine/honda_external/honda_ps3.wad` | 1,294,208 |
| `audio/grainengine/honda_onboard/honda_ps3.wad` | 1,496,192 |
| `audio/grainengine/mclaren_external/mclaren_ps3.wad` | 1,478,272 |
| `audio/grainengine/mclaren_onboard/mclaren_ps3.wad` | 1,273,984 |
| `audio/grainengine/ra272_onboard/ra272_ps3.wad` | 1,200,128 |
| `audio/grainengine/renault_external/renault_ps3.wad` | 1,545,088 |
| `audio/grainengine/renault_onboard/renault_ps3.wad` | 1,508,352 |
| `audio/grainengine/rs01_onboard/re60_ps3.wad` | 1,262,976 |
| `audio/grainengine/t51_onboard/t51_ps3.wad` | 2,190,208 |
| `audio/grainengine/torrorosso_onboard/torrorosso_ps3.wad` | 1,414,016 |
| `audio/grainengine/toyota_external/toyota_ps3.wad` | 1,302,784 |
| `audio/grainengine/toyota_onboard/toyota_ps3.wad` | 1,377,792 |
| `audio/grainengine/williams_external/williams_ps3.wad` | 1,046,144 |
| `audio/grainengine/williams_onboard/williams_ps3.wad` | 1,289,216 |

- **V** Grain-engine `.bin` companion files exist alongside each listed engine WAD in the inventory (`census/files.tsv:57-94`). The inventory also has shared sound banks (`common`, `crowds`, `incar`, `menu`, `menu_online`, `tvcars` `.awb/.awt` pairs), language-independent music and frontend/garage MP3s (`census/files.tsv:46-56,95-125`).
- **I** For a one-language package, a candidate language slice is the matching `audio/com/<locale>06.{bin,idx,wad}` and `audio/com_ts/ts_<locale>06.{bin,idx,wad}`, plus shared banks and the engine WAD/bin data for cars that package supports. Those paired files are grouped per locale in the inventory (`census/files.tsv:4-45`).
- **U** The true minimum for one language is not proven: no source call sites or runtime file-open trace in this tree establish which banks, music, commentary (`com` vs `com_ts`), engine variants or companion indexes are loaded for a defined gameplay path. Do not treat the candidate slice above as a verified shipping manifest. The files remain in the local `game/` disc tree and are never committed.

## 3. Browser AudioWorklet & gesture gate

- **V** `src/runtime/host_web.cpp` replaces the historical `up/runtime/host_sdl.cpp` SDL3 stream with `AudioRing g_audio` + `web_audio_start` (`FceOut` `AudioWorkletProcessor`). Under `-pthread` + COOP/COEP (`SharedArrayBuffer`), `audio_loop` remains the producer thread and `FceOut::process` drains `g_audio` directly from shared wasm memory at 48 kHz.
- **V** Browser autoplay policy keeps `AudioContext` suspended before user interaction; `web_audio_start` attaches `keydown` and `pointerdown` listeners that call `ctx.resume()`, and `#ov` provides a `Sound: On / Muted` toggle (`src/wasm/index.html`).
- **V** Verified live in the browser (`web/plan/plan.json` Block 9): audio RMS `0.07–0.2`, `48000 frames/s`, `0` underruns.
