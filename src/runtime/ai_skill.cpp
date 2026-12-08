// Debug: the AI drivers' skill objects (driver ratings -> six noise channels), for the season pack driver ratings.
//
// Pool of 0x144-byte skill objects (TOC 0x708f80 -> 0x100db4e8: +4 count, +0xC array). Per object: +0xA4 index into
// the race's 0x510-byte driver records (TOC 0x708fac -> +0xC; ratings 1-6 at +0x150..+0x164); +0x6C..+0x80 the ratings
// x 0.01 in the order 1 2 3 6 4 5 (0x104AD4); 0x1072A4 makes six terms 1 - (a + b) / 2 at +0x24..+0x38 (difficulty
// adds to them, clamped 0-1) and sets each noise channel's amplitude (+0xB4 + 0x18 i) = term x tunable
// (0x100db4b8, b4, b0, ac, a8, a4); 0x107A48 moves the outputs +0x88..+0x9C towards the channels' targets
// (+0xC0 + 0x18 i, random 0..amplitude, redrawn by 0x1057E0) at a limited rate. Terms 2-5 also get random "form"
// swings (0x106D58 -> 0x104F40, the direction decided by rating 4). Difficulty (*(*0x101108a4 + 0xD4)) 0 adds
// 0.5 0.2 0.4 0.3 0.15 0.15 to the terms, 1 a little less, 2 nothing. What reads the outputs (2026-11-29):
//  0 = ratings 1+4: braking point margin, 2.75 m x (1 + out) (0xDE268)
//  1 = ratings 1+3: room kept around other cars, 1.65 m x (1 + out) (0xE0064)
//  2 = ratings 2+4: corner target speeds (20-80 m/s) x (1 - out) (0xE4944 -> 0xE22B0): the pace lever
//  3 = ratings 3+4: lateral offset from the racing line, out x 0.9 within the lane (0xDDF80, 0xE433C)
//  4 = ratings 4+6: late reaction to the next speed-plan segment (corner entry): it counts as in range
//      (flag 0x800 in 0xE4944) only once start - position - out x 10 m is inside the look-ahead; no pace effect
//  5 = ratings 5+6: braking deceleration (-36 / -46 m/s2, controller +0x228) x (1 - out) (0xE4944)
// Measured (Silverstone, 90 s, field mean): every channel off +3.8 %; channel 2 x5 -15 %, 5 x20 -2.9 %; 0 x5, 1 x10,
// 3 x4, 4 x20 no change. The AI-driven player car has all terms 0 (no errors).
//  F1CE_AI_SKILL_LOG=<file>     every second of game time, each skill object: index, ratings, terms, amplitudes,
//                               targets, outputs; the setup calls; callers of 0xDDF10 (the same copy as 0xE4944's,
//                               never seen called)
//  F1CE_AI_SKILL_SCALE=a,b,c,d,e,f  multiplies the six channel amplitude tunables (0 = that error off)
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <unordered_map>

#include "kernel.h"

namespace {
constexpr u32 TUNABLES[6] = {0x100db4b8, 0x100db4b4, 0x100db4b0, 0x100db4ac, 0x100db4a8, 0x100db4a4};

FILE* log_file() {
    static FILE* f = [] {
        const char* p = getenv("F1CE_AI_SKILL_LOG");
        return p ? fopen(p, "w") : nullptr;
    }();
    return f;
}

float fl(u32 ea) { return std::bit_cast<float>(ld32(ea)); }
}  // namespace

// entry of 0xDDF10(controller r3, struct r4, r5): who calls it (reached through a pointer the game builds)
void ai_skill_ddf10_probe(PPUContext& c) {
    FILE* f = log_file();
    if (!f) return;
    static std::set<u64> seen;
    if (seen.size() < 32 && seen.insert(c.lr).second)
        fprintf(f, "ddf10 lr=%08llx r3=%08x r4=%08x r5=%llx flags70=%08x\n", (unsigned long long)c.lr, (u32)c.r[3],
                (u32)c.r[4], (unsigned long long)c.r[5], ld32((u32)c.r[4] + 0x70));
}

// entry of 0x1072A4(skill r3): the channel amplitudes are set from the tunables here
void ai_skill_setup_probe(PPUContext& c) {
    if (FILE* f = log_file()) {
        static u32 n = 0;
        if (n++ < 200) fprintf(f, "setup,%u,%08x,lr=%08llx\n", n, (u32)c.r[3], (unsigned long long)c.lr);
    }
    static const char* s = getenv("F1CE_AI_SKILL_SCALE");
    if (!s) return;
    static float orig[6];
    static bool have = false;
    if (!have) {
        for (int i = 0; i < 6; i++) orig[i] = fl(TUNABLES[i]);
        have = true;
    }
    float k[6] = {1, 1, 1, 1, 1, 1};
    sscanf(s, "%f,%f,%f,%f,%f,%f", &k[0], &k[1], &k[2], &k[3], &k[4], &k[5]);
    for (int i = 0; i < 6; i++) st32(TUNABLES[i], std::bit_cast<u32>(orig[i] * k[i]));
}

// entry of 0x107A48, once per tick: every skill object of the pool (+0 count in use, +0xC array)
void ai_skill_tick_probe(PPUContext&) {
    FILE* f = log_file();
    if (!f) return;
    static u32 ticks = 0;
    if (ticks++ % 60) return;
    const u32 pool = 0x100db4e8, n = ld32(pool), arr = ld32(pool + 0xC);
    for (u32 i = 0; i < n && i < 32; i++) {
        const u32 sk = arr + i * 0x144;
        fprintf(f, "s,%u,%u,%u,r", ticks / 60, i, ld32(sk + 0xA4));
        for (u32 o = 0x6C; o <= 0x80; o += 4) fprintf(f, ",%.2f", fl(sk + o));
        fprintf(f, ",t");
        for (u32 o = 0x24; o <= 0x38; o += 4) fprintf(f, ",%.3f", fl(sk + o));
        fprintf(f, ",a");
        for (u32 o = 0xB4; o <= 0x12C; o += 0x18) fprintf(f, ",%.3f", fl(sk + o));
        fprintf(f, ",g");
        for (u32 o = 0xC0; o <= 0x138; o += 0x18) fprintf(f, ",%.3f", fl(sk + o));
        fprintf(f, ",o");
        for (u32 o = 0x88; o <= 0x9C; o += 4) fprintf(f, ",%.3f", fl(sk + o));
        fprintf(f, "\n");
    }
    fflush(f);
}
