> **Frozen `2026-11-30` feasibility baseline:** Sections 1–4 and 7–8 are initial port-scoping notes superseded by [`docs/ARCHITECTURE.md`](ARCHITECTURE.md) and [`web/plan/plan.json`](../web/plan/plan.json).

# Blueprint: F1 Championship Edition (PS3) in the browser

Brief by design. Everything below was read in a command this session; numbers are measured, not estimated.

## 1. Target

| | |
|---|---|
| Game | Formula 1 Championship Edition (Europe), PS3, 2007-02-27 |
| Source | User-supplied retail PS3 Europe disc (BCES-00005) |
| Executable | `PS3_GAME/USRDIR/EBOOT.BIN`, retail SELF, version 01.00 (checked by `self_decrypt`) |
| Second exe | `USRDIR/ONLINE.BIN` (multiplayer), exitspawn |
| Disc key | not needed: the runtime decrypts the SELF in memory |

There is no x86 lift here. The code is PowerPC64/Cell. The port is: PPU -> C++ -> WebAssembly.

## 2. What the community already solved (this is the whole trick)

`mauricristiano95-hub/F1_CE_PS3` @ `ec02474` (2026-11-30), 110 stars, releases weekly, 0.6.1 on 2026-11-29.

- `tools/recomp.py` + `ppc.py` + `ps3elf.py`: PPU/AltiVec -> C++ with jump-table resolution.
- Runtime with LV2 syscalls, 9 HLE libraries, SPU interpreter + AOT blocks, SPURS kernel, RSX FIFO front end.
- Two renderers: OpenGL 3.3 core and Vulkan. SDL3 window/input/audio.
- Measured on their hardware: **45-47 fps, 1080p, Silverstone grid, RX 6600, OpenGL**.

Sizes: runtime 34k lines, generated guest code 177k lines, tools 11k, launcher 6k.

So we inherit the hard half (kernel, SPU, RSX command decoding, shader translation to GLSL). What is missing is the
browser half.

## 3. Path A (chosen): compile the recomp to wasm

| # | Block | Exit criterion | Measured blocker |
|---|---|---|---|
| 1 | Emscripten build of runtime + generated code, headless (`host_null`) | binary boots, loads EBOOT, reaches main loop | 505 SSE intrinsic sites (~65 distinct ops, incl. SSE4.1 and FMA), 13 `syscall(SYS_futex)` sites |
| 2 | Threads | PPU + SPU threads run | 29 `std::thread` uses; needs pthreads + SharedArrayBuffer + COOP/COEP headers |
| 3 | Guest memory | game reads its own memory | the runtime reserves a flat 4 GiB + guard window (`core.cpp:615`); wasm32 has 4 GiB total. Real commit is 288 MB + heap |
| 4 | Renderer | one track renders | `rsx_gl.cpp` 3,218 lines on GL 3.3 core -> GLSL ES 3.00 |
| 5 | Game data | a race loads from the network | 9.7 GB of assets |
| 6 | Publish | a link plays | needs COOP/COEP hosting, not GitHub Pages |

Path B (RPCS3 compiled to wasm) was checked and dropped: `rtmtree/rpcs3-wasm` is a one-day repo, 1 star,
last push 2026-07-22, no JIT-less performance story.

## 4. Renderer gap, measured

GL entry points used that WebGL2 does not have, with site counts:

```
glProgramBinary/glGetProgramBinary   7 / 4   (shader cache: skip, recompile)
glBufferStorage                      6      -> glBufferData
glTexBuffer                          6      -> texture2D sampling
glBindImageTexture + glDispatchCompute + glMemoryBarrier  3 / 3 / 2
glVertexAttribBinding/glBindVertexBuffers  2 / 3   -> classic attrib pointers
glGetTexImage                        3      -> FBO readback
glDrawElementsBaseVertex             2      -> index offset
glGetTexLevelParameteriv             4      -> track sizes ourselves
glBeginQuery                         3      -> limited targets in WebGL2
glClearDepth                         3      -> glClearDepthf
```

Good news: the compute path is the texel swizzle/decompress, and it already has a CPU fallback
(`F1CE_TEX_CPU`, `rsx_gl.cpp:1120`). So WebGL2 is viable without compute shaders.

## 5. The number that decides the project

Draw calls per frame are **2,538 to 3,696** (Silverstone, from upstream PROGRESS.md). Native GL eats that; WebGL2
pays JS-bound overhead per call. This, not the wasm compile, is the real risk. Levers already in the code:
`F1CE_CROWD=0`, `F1CE_CAR_LOD=0`, plus `WEBGL_multi_draw` and merge passes.

## 6. Order of work

1. Block 1 and 3 first: if the guest cannot boot headless in wasm with its memory window, nothing else matters.
2. Block 4 on the smallest route: front end -> one car -> one track.
3. Block 2 before any race (SPU work is threaded).
4. Block 5 with a hard scope decision (one track + a few cars, or the full disc).
5. Publish last.

## 7. Honest distance

Native PC port: done by the community. Browser: 0% today.

The inherited work is the expensive half (LV2, HLE, SPU, RSX translation, shader compiler). What remains is a host
layer, a GL 3.3 -> ES 3.0 renderer port, a memory window change, a data path and a host with COOP/COEP. Call the
total distance to a playable link roughly 45% done, of which 0% is browser-specific.

Not evidence yet, must be measured: guest peak memory in wasm, wasm binary size, draw-call ceiling in WebGL2,
whether 30 fps at 720p is reachable on a laptop GPU.

## 8. Hosting scope decision (resolved)

- Resolved by manifest profiles (`chill` / `lean` / `all`) in `tools/make_manifest_web.py` and Cloudflare R2 streaming (see [`docs/SELF_HOSTING.md`](SELF_HOSTING.md)).
