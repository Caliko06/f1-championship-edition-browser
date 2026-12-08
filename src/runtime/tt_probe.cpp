// Time Trial readout (F1CE_TT_LOG=1): once a second, what a Time Trial session holds about its timing and its ghost.
// Read only, nothing is written.
//   session   (*(*0x70AB54), the pointer hle_replay.cpp session() reads)   +0x24 state (4 = running)
//   ghost     *(session + 0x1510)   the ghost object (0x61E898 saves it), code 0x5F62E0 / 0x5F5030 / 0x5F4A7C:
//       +0x18 .. +0x34  the ring descriptors 0x5F4A7C swaps at a new best lap (two rings of 0x2A30 samples)
//       +0x28  the samples walked, +0x2C the samples of the recorded lap, +0x38 / +0x3C state words, +0x40
//   cars      the track logic's slots (tl + 0x1AC8, 11 teams x 2) keep each car's best lap: an s16 count of ticks at
//             car + 0xC8, the tick length the float at 0x10041BA8 (the fastest-lap overlay reads the same two)
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "kernel.h"

namespace {
constexpr u32 kSessionPtr = 0x70AB54;   // TOC (0x70F138) - 17892: the session pointer, as hle_replay.cpp reads it

u32 session() {
    const u32 p = ld32(kSessionPtr);
    return p ? ld32(p) : 0;
}

bool ok(u32 ea, u32 n) { return ea && mem::readable(ea, n); }
}  // namespace

void tt_probe_sample(u64 now) {
    static const bool on = getenv("F1CE_TT_LOG") != nullptr;
    if (!on) return;
    static u64 at = 0;
    if (at && now - at < 1000000) return;
    at = now;
    const u32 s = session();
    if (!ok(s, 0x1600)) return;   // menus: nothing to read
    const u32 g = ld32(s + 0x1510);
    char gs[192] = "none";
    if (ok(g, 0x50)) {
        snprintf(gs, sizeof(gs), "%08x walked %d of %d state %d/%d w40 %d | 18 %08x 1c %08x 20 %08x 24 %08x 30 %08x 34 %08x",
                 g, (s32)ld32(g + 0x28), (s32)ld32(g + 0x2C), (s32)ld32(g + 0x38), (s32)ld32(g + 0x3C), (s32)ld32(g + 0x40),
                 ld32(g + 0x18), ld32(g + 0x1C), ld32(g + 0x20), ld32(g + 0x24), ld32(g + 0x30), ld32(g + 0x34));
    }
    // the track logic's car slots: the lap times of the session, formatted as the game does
    char ls[192] = "";
    const u32 tl = ok(0x100DB3B8, 4) ? ld32(0x100DB3B8) : 0;
    if (ok(tl + 0x1AC8, 11 * 12) && ok(0x10041BA8, 4)) {
        const float dt = ldf32(0x10041BA8);
        for (u32 i = 0; i < 22 && strlen(ls) < 150; i++) {
            const u32 c = ld32(tl + 0x1AC8 + i * 4);
            if (!ok(c, 0xD8)) continue;
            const s32 best = (s16)ld16(c + 0xC8);
            char b[48];
            if (best > 0 && dt > 0.005f && dt < 0.05f) {
                const int ms = (int)(best * dt * 1000.0f + 0.5f);
                snprintf(b, sizeof(b), " slot%u %d:%02d.%03d @%04x", i, ms / 60000, ms / 1000 % 60, ms % 1000, c);
            } else {
                snprintf(b, sizeof(b), " slot%u - @%04x", i, c);
            }
            strncat(ls, b, sizeof(ls) - strlen(ls) - 1);
        }
    }
    LOG_I("tt: session %08x state %d | ghost %s | laps%s", s, (s32)ld32(s + 0x24), gs, ls[0] ? ls : " none");
}
