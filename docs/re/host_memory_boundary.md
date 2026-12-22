# host memory boundary (wasm linear memory)

Claims: **V** read in this repo / measured, **I** inferred, **U** open.

## Layout (V)
`src/CMakeLists.txt` links with `-sGLOBAL_BASE=855638016` (0x33000000) and `-sINITIAL_MEMORY=1258291200`
(0x4B000000, 1200 MiB; until 2026-12-21: 1.25 / 1.75 GiB; until 2026-12-05: 1 GiB / 4 GiB - 64 KiB, with RSX local
at 0xC0000000 and stacks at 0xD0000000), so wasm linear memory *is* the guest's address space and the host runtime lives in the same buffer.
`kernel.h mem::HOST_BASE / HOST_END` name the two link numbers; `mem::init` is fatal when they disagree.

| range | owner | source |
|---|---|---|
| 0x00010000-0x12000000 | guest: ELF image, main memory, data segment | `core.cpp mem::init` (V) |
| 0x12000000-0x13000000 | guest: PPU thread stacks (16 MiB; 6.6 MiB used at most in every qa-out log) | `kernel.h mem::` (V) |
| 0x13000000-0x23000000 | guest: HLE heap (32 MiB), `sys_memory_allocate` memory (224 MiB) | same (V) |
| 0x23000000-0x33000000 | guest: RSX local memory (the game reads the base from `cellGcmGetConfiguration`) | same (V) |
| 0x33000000-0x4B000000 | **host**: static data, host heap (break), host thread stacks (384 MiB) | `CMakeLists.txt`, `sbrk(0)` in the `[perf] g` line (V) |

The recompiled PPU code was searched for the old bases (`lis` 0xC000/0xD000, `addis` range tests, `>> 28`
compares): the six `0xC0000000` constants are flag masks (`& 0xC0000000` compares), a -2.0f store and a tag value
passed to `sub_0052CAA8` (with `0xA0000000`), none an address.

## Consequence (V, measured)
A guest store or DMA that leaves guest memory does not fault as it would on the PS3: it silently overwrites host
data. `-DF1CE_HOST_GUARD=ON` makes a single store (`HOST_GUARD`, `ppu_runtime.h`) or a guest-controlled bulk copy
(`guest_write_ok`) fatal. Measured thread blocks: 4 MiB each, `break` rose from 1155 MB to 1255 MB over 48 SPURS task
threads in one race-weekend run (`host alloc for` lines, `F1CE_ALLOC_LOG=1`), so the host heap sits directly above
1 GiB and grows 4 MiB per guest thread.

## Rule (V)
Every path that writes guest memory from a guest-controlled address must ask `mem::writable(ea, size)`
(`kernel.h`) and refuse the write when it leaves guest memory (`guest_write_ok`, `core.cpp`): SPU DMA put /
putlluc / list put, SPURS queue push/pop, savedata read, socket recv, quickrace string, USB read, RSX NV0039 copy.
The diagnostic build turns the refusal into a fatal with the address, size and thread.

## Open (U)
Which write clobbered host state in the one recorded race-weekend abort (2026-12-02 06:55, product build, main lane,
`Assertion failed: thread` in `thread_profiler.c`): not reproduced since (see plan row Block 7), and no guarded path
fired in the runs of this branch. The abort itself is an allocator NULL inside `pthread_create`
(`__pthread_create` takes the thread block with `emscripten_builtin_malloc` and does not check it), while the measured
break (1.15-1.35 GB of the then-4 GiB buffer) rules out exhaustion: the request or the allocator state was corrupted.
