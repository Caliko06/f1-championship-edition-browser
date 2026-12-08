// The game's streaming LZSS decoder, run natively (EBOOT 0x41208, ONLINE.BIN 0x41D60: the same code, other TOC slots).
// read(state r3, dest r4, len r5) fills len bytes: one flag bit per token (set = 8-bit literal, clear = 13-bit offset and
// 4-bit length into an 8 KiB ring, length + 3 bytes), the bits MSB first from a 4 KiB input buffer that it refills
// through the stream's first virtual method. Recompiled, it ran byte by byte through the state struct and took 4.0 of
// the 7.1 s from page to menu (CPU profile of the main guest thread, 2026-12-07); here the state lives in locals.
// The state struct: +20 stream, +24 bytes left in the entry, +32 ring position, +36 bit mask (0x80 = fetch a flag byte),
// +40 flag byte, +44 copying, +48 bytes copied, +52 copy length - 1, +56 copy offset, +60 input position, +64 input left.
// F1CE_LZSS=0 runs the recompiled code; F1CE_LZSS_HASH=1 prints a running hash of every call's state and output
// (compare the lines of both to check this file against the game's code).
#include <cstdio>
#include <cstdlib>

#include "kernel.h"

namespace {

struct LzssSlots { s32 inbuf, ring; u32 call_lr; };

struct LzssHash {
    u64 h = 0xcbf29ce484222325ull, bytes = 0;
    u32 calls = 0, prev_dest = 0, prev_len = 0;
    void add(u8 b) { h = (h ^ b) * 0x100000001b3ull; }
    void add32(u32 v) { for (int i = 0; i < 4; i++) add((u8)(v >> (8 * i))); }
};
thread_local LzssHash t_hash;

// At entry: hash the last call's output as it stands now and this call's state, so the recompiled code and this file
// print the same lines when they agree.
void lzss_hash_entry(PPUContext& c) {
    LzssHash& z = t_hash;
    for (u32 i = 0; i < z.prev_len; i++) z.add(ld8(z.prev_dest + i));
    z.bytes += z.prev_len;
    const u32 S = (u32)c.r[3];
    for (u32 off = 24; off <= 64; off += 4) z.add32(ld32(S + off));
    z.prev_dest = (u32)c.r[4];
    z.prev_len = (u32)c.r[5];
    if (++z.calls % 512 == 0)
        fprintf(stderr, "[lzss] %s calls=%u bytes=%llu hash=%016llx\n", t_self ? t_self->name.c_str() : "?", z.calls,
                (unsigned long long)z.bytes, (unsigned long long)z.h);
}

bool lzss_run(PPUContext& c, const LzssSlots& k) {
    static const bool off = [] { const char* v = getenv("F1CE_LZSS"); return v && v[0] == '0'; }();
    static const bool hash = getenv("F1CE_LZSS_HASH") != nullptr;
    if (hash) lzss_hash_entry(c);
    if (off) return false;

    const u32 S = (u32)c.r[3];
    const u32 toc = (u32)c.r[2];
    u32 dest = (u32)c.r[4];
    s64 len = (s64)c.r[5];
    st32(S + 24, ld32(S + 24) - (u32)c.r[5]);
    if (len == 0) return true;

    u32 ring_pos = ld32(S + 32), flags = ld32(S + 40), copied = ld32(S + 48), copy_len = ld32(S + 52),
        copy_off = ld32(S + 56), pos = ld32(S + 60), left = ld32(S + 64);
    u8 mask = ld8(S + 36), copying = ld8(S + 44);
    u32 inbuf = ld32(ld32(toc + k.inbuf)), ring = ld32(ld32(toc + k.ring));
    u64 ret_r3 = c.r[3];
    const u64 entry_lr = c.lr;

    auto store = [&] {
        st32(S + 32, ring_pos); st8(S + 36, mask); st32(S + 40, flags); st8(S + 44, copying); st32(S + 48, copied);
        st32(S + 52, copy_len); st32(S + 56, copy_off); st32(S + 60, pos); st32(S + 64, left);
    };
    auto load = [&] {
        ring_pos = ld32(S + 32); flags = ld32(S + 40); copied = ld32(S + 48); copy_len = ld32(S + 52);
        copy_off = ld32(S + 56); pos = ld32(S + 60); left = ld32(S + 64); mask = ld8(S + 36); copying = ld8(S + 44);
        inbuf = ld32(ld32(toc + k.inbuf)); ring = ld32(ld32(toc + k.ring));
    };
    // The input buffer is spent (position 0x1000): read min(0x1000, left) bytes to its end, through the game's frame.
    auto refill = [&] {
        store();
        const s32 n = (s32)left < (s32)pos ? (s32)left : (s32)pos;
        const u32 stream = ld32(S + 20);
        const u32 sp = (u32)c.r[1];
        c.r[1] = sp - 0xB0;
        st64((u32)c.r[1], sp);
        c.lr = k.call_lr;
        ret_r3 = guest_call(c, ld32(ld32(stream)), {stream, (u32)(inbuf - (u32)n + 0x1000), (u64)(s64)n});
        c.r[1] = sp;
        load();
        pos = 0x1000 - (u32)n;
        left -= (u32)n;
    };
    // n bits MSB first, as the game's bit loop takes them one at a time: mask 0x80 = fetch a byte, then use bit 7;
    // mask m < 0x80 = bits log2(m)..0 of the flag byte are left.
    auto bits = [&](int n) -> u32 {
        u32 v = 0;
        while (n) {
            int avail;
            if (mask == 0) {
                v <<= 1;   // the game's loop on a zero mask: a 0 bit, then a fresh byte
                n--;
                mask = 0x80;
                continue;
            }
            if (mask != 0x80 && (mask & (mask - 1))) {   // not one bit: the game's own step, bit = any of them
                v = (v << 1) | ((flags & mask) != 0);
                n--;
                mask = (mask >> 1) ? (u8)(mask >> 1) : (u8)0x80;
                continue;
            }
            if (mask == 0x80) {
                if ((s32)pos == 0x1000) refill();
                flags = ld8(inbuf + pos);
                pos++;
                avail = 8;
            } else {
                avail = 32 - __builtin_clz((u32)mask);   // mask = 1 << (avail - 1)
            }
            const int t = n < avail ? n : avail;
            v = (v << t) | ((flags >> (avail - t)) & ((1u << t) - 1));
            n -= t;
            mask = avail - t ? (u8)(1u << (avail - t - 1)) : (u8)0x80;
        }
        return v;
    };
    auto emit = [&](u8 b) {
        st8(dest++, b);
        st8(ring + ring_pos, b);
        ring_pos = (ring_pos + 1) & 0x1FFF;
        len = (s64)(s32)(len - 1);
    };

    while (len != 0) {
        if (copying) {
            const u8 b = ld8(ring + ((copied + copy_off) & 0x1FFF));
            emit(b);
            copied++;
            copying = (s32)copy_len >= (s32)copied;
            continue;
        }
        if (bits(1)) {
            emit((u8)bits(8));
            continue;
        }
        copy_off = bits(13);
        copy_len = bits(4) + 2;
        copied = 0;
        copying = 1;
    }
    store();
    c.r[3] = ret_r3;
    c.lr = entry_lr;
    return true;
}

}  // namespace

bool lzss_hook(PPUContext& c) { return lzss_run(c, {-31072, -31064, 0x4162C}); }
bool lzss_online_hook(PPUContext& c) { return lzss_run(c, {-31148, -31140, 0x42184}); }
