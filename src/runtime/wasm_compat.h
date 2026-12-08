// x86-only intrinsics the runtime uses, for the wasm32 (emscripten) build. SSE/AVX come from emscripten's
// <immintrin.h> (SIMD128 emulation); this covers what that header lacks.
#pragma once
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <cstdint>
// rdtsc stand-in: monotonic nanoseconds (only ratios and calibrations use it)
static inline uint64_t __rdtsc() { return (uint64_t)(emscripten_get_now() * 1e6); }
#endif
#ifdef __EMSCRIPTEN__
// wasm floats have no FTZ/DAZ control: SPU flush-to-zero is not reproduced (denormals stay denormal)
static inline void _mm_setcsr(unsigned) {}
#endif
