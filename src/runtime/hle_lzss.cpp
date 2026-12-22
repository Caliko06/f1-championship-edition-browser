// The game's streaming LZSS decoder, run natively (EBOOT 0x41208, ONLINE.BIN 0x41D60: the same code, other TOC slots).
// read(state r3, dest r4, len r5) fills len bytes: one flag bit per token (set = 8-bit literal, clear = 13-bit offset and
// 4-bit length into an 8 KiB ring, length + 3 bytes), the bits MSB first from a 4 KiB input buffer that it refills
// through the stream's first virtual method. Recompiled, it ran byte by byte through the state struct and took 4.0 of
// the 7.1 s from page to menu (CPU profile of the main guest thread, 2026-12-07); here the state lives in locals, the
// flag bits come 32 at a time through a 64-bit buffer and the bytes go through host pointers.
// The state struct: +20 stream, +24 bytes left in the entry, +32 ring position, +36 bit mask (0x80 = fetch a flag byte),
// +40 flag byte, +44 copying, +48 bytes copied, +52 copy length - 1, +56 copy offset, +60 input position, +64 input left.
// F1CE_LZSS=0 runs the recompiled code; F1CE_LZSS_HASH=1 prints a running hash of every call's state and output
// (compare the lines of both to check this file against the game's code).
#include <cstdio>
#include <cstdlib>
#include <cstring>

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
    // len counts down as the game's s32 (a zero low word with a nonzero high word is 2^32 bytes)
    u64 todo = (u32)len ? (u32)len : (1ull << 32);
    HOST_GUARD(dest, (u32)todo);
    u8* d = gmem(dest);
    const u8* in = gmem(inbuf);
    u8* R = gmem(ring);
    HOST_GUARD(ring, 0x2000);
    // Bits read ahead of the game's state: nb bits of bb, MSB first, from input bytes up to pos; fetched = bytes taken
    // since the last sync. Only while mask == 0x80 (the game is between flag bytes); sync() folds it back.
    u64 bb = 0;
    int nb = 0;
    u32 fetched = 0;

    auto store = [&] {
        st32(S + 32, ring_pos); st8(S + 36, mask); st32(S + 40, flags); st8(S + 44, copying); st32(S + 48, copied);
        st32(S + 52, copy_len); st32(S + 56, copy_off); st32(S + 60, pos); st32(S + 64, left);
    };
    auto load = [&] {
        ring_pos = ld32(S + 32); flags = ld32(S + 40); copied = ld32(S + 48); copy_len = ld32(S + 52);
        copy_off = ld32(S + 56); pos = ld32(S + 60); left = ld32(S + 64); mask = ld8(S + 36); copying = ld8(S + 44);
        inbuf = ld32(ld32(toc + k.inbuf)); ring = ld32(ld32(toc + k.ring));
        in = gmem(inbuf);
        R = gmem(ring);
    };
    // The game's state from the read-ahead: whole unread bytes go back to the buffer, the last byte taken is the flag
    // byte and its unused low bits set the mask (none left = 0x80).
    auto sync = [&] {
        if (mask != 0x80) return;
        pos -= (u32)(nb >> 3);
        fetched -= (u32)(nb >> 3);
        if (fetched) flags = in[pos - 1];
        mask = (nb & 7) ? (u8)(1u << ((nb & 7) - 1)) : (u8)0x80;
        bb = 0;
        nb = 0;
        fetched = 0;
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
    // n <= 13 bits MSB first, as the game's bit loop takes them one at a time: mask 0x80 = fetch a byte, then use bit 7;
    // mask m < 0x80 = bit (flags & m) != 0, then m >> 1 (0 = fetch); mask 0 = a 0 bit, then fetch.
    auto bits = [&](int n) -> u32 {
        u32 v = 0;
        while (mask != 0x80) {   // left in the game's own state (call entry, a refill): its step, one bit at a time
            if (!n) return v;
            if (mask == 0) {
                v <<= 1;
                mask = 0x80;
            } else {
                v = (v << 1) | ((flags & mask) != 0);
                mask = (mask >> 1) ? (u8)(mask >> 1) : (u8)0x80;
            }
            n--;
        }
        if (!n) return v;
        if (nb < n) {
            if (pos <= 0x1000 - 4) {
                u32 w;
                memcpy(&w, in + pos, 4);
                bb |= (u64)__builtin_bswap32(w) << (32 - nb);
                nb += 32;
                pos += 4;
                fetched += 4;
            } else {
                while (nb < n) {
                    if (pos == 0x1000) {   // the game refills only with every bit of the flag byte used
                        if (nb) {
                            v = (v << nb) | (u32)(bb >> (64 - nb));
                            n -= nb;
                            bb = 0;
                            nb = 0;
                        }
                        sync();
                        refill();
                        if (pos >= 0x1000) {   // truncated/0-byte EOF: pad remaining bits with 0 without reading in[0x1000]
                            nb = n;
                            break;
                        }
                    }
                    bb |= (u64)in[pos] << (56 - nb);
                    nb += 8;
                    pos++;
                    fetched++;
                }
            }
        }
        v = (v << n) | (u32)(bb >> (64 - n));
        bb <<= n;
        nb -= n;
        return v;
    };
    auto emit = [&](u8 b) {
        *d++ = b;
        R[ring_pos] = b;
        ring_pos = (ring_pos + 1) & 0x1FFF;
        todo--;
    };

    while (todo) {
        if (copying) {   // the game emits one byte per pass, then checks copied against the length
            do {
                emit(R[(copied + copy_off) & 0x1FFF]);
                copied++;
            } while (todo && (s32)copy_len >= (s32)copied);
            copying = (s32)copy_len >= (s32)copied;
            continue;
        }
        if (mask == 0x80) {   // a whole token (at most 1 + 13 + 4 bits) straight from the read-ahead
            if (nb < 18 && pos <= 0x1000 - 4) {
                u32 w;
                memcpy(&w, in + pos, 4);
                bb |= (u64)__builtin_bswap32(w) << (32 - nb);
                nb += 32;
                pos += 4;
                fetched += 4;
            }
            if (nb >= 18) {
                if ((s64)bb < 0) {
                    emit((u8)(bb >> 55));
                    bb <<= 9;
                    nb -= 9;
                } else {
                    copy_off = (u32)(bb >> 50) & 0x1FFF;
                    copy_len = ((u32)(bb >> 46) & 0xF) + 2;
                    bb <<= 18;
                    nb -= 18;
                    copied = 0;
                    copying = 1;
                }
                continue;
            }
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
    sync();
    store();
    c.r[3] = ret_r3;
    c.lr = entry_lr;
    return true;
}

}  // namespace

bool lzss_hook(PPUContext& c) { return lzss_run(c, {-31072, -31064, 0x4162C}); }
bool lzss_online_hook(PPUContext& c) { return lzss_run(c, {-31148, -31140, 0x42184}); }
