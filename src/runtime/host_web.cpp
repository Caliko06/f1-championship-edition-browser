// Two players on one keyboard: F1CE_PAD2=1 (URL query) makes cellPadGetInfo report and cellPadGetData serve a second
// pad, driven by the numpad (8 throttle, 5 brake, 4/6 steer, 0 start, 1 back), so both pads have their own keys.
// Browser host (emscripten): keyboard and Gamepad API from the page, WebGL2 on the RSX thread's own OffscreenCanvas,
// each frame handed to the page's canvas as a transferred ImageBitmap (the RSX thread never yields to its event loop, so
// a transferred canvas would never present). Audio: the HLE mixer thread fills a ring in shared memory that an
// AudioWorklet on the page drains (48 kHz stereo float). No system dialogs.
#include "host.h"
#include "input_config.h"
#include "kernel.h"
#include "overlay.h"
#include "practice_ghost.h"
#include "rsx.h"

#include <emscripten.h>
#include <emscripten/html5.h>
#include <emscripten/html5_webgl.h>
#include <emscripten/threading.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <cerrno>
#include <ctime>

// clock_gettime without BigInts. Emscripten's own goes through the WASI import clock_time_get, whose i64 argument and
// HEAP64 store make two BigInts per call; at ~450k calls/s (the spin waits on time_usec, timed waits) Safari's JSC
// never caught up with them: its WebContent process grew ~20 MB/s at the title screen and past 6 GB in a race (Chrome
// collects them). Same clocks and values as Emscripten's (Date.now() for REALTIME, performance-based otherwise), read
// as doubles. Defining __clock_gettime too keeps musl's clock_gettime.o (timed waits, time()) out of the link.
extern "C" int __clock_gettime(clockid_t clk, struct timespec* ts) {
    if (clk < CLOCK_REALTIME || clk > CLOCK_THREAD_CPUTIME_ID) {
        errno = EINVAL;
        return -1;
    }
    const double ns = std::round((clk == CLOCK_REALTIME ? emscripten_date_now() : emscripten_get_now()) * 1e6);
    const long long n = (long long)ns;
    ts->tv_sec = (time_t)(n / 1000000000);
    ts->tv_nsec = (long)(n % 1000000000);
    return 0;
}
extern "C" int clock_gettime(clockid_t clk, struct timespec* ts) { return __clock_gettime(clk, ts); }

bool player_driving();   // hle_mfd.cpp
float player_speed();    // hle_mfd.cpp: the player's car speed, for the pad log's read-out
void online_auto_pad(u16& digital1, u16& digital2, u16 pressure[12]);   // hle_online_qa.cpp
void mfd_key_tyre(int delta);   // hle_mfd.cpp: F5 / Shift+F5 next pit tyre
void mfd_key_tc();              // hle_mfd.cpp: F6 live traction control cycle
void mfd_key_abs();             // hle_mfd.cpp: F7 live ABS toggle

namespace {
// key state written by the page's listeners on the main browser thread (shared memory), read by pad_state
std::atomic<u8> g_keys[64];
enum Key { K_UP, K_DOWN, K_LEFT, K_RIGHT, K_W, K_A, K_S, K_D, K_SPACE, K_Z, K_ENTER, K_ESC, K_X, K_BACK, K_Q, K_E,
           K_C, K_F, K_SHIFT, K_CTRL, K_1, K_2, K_TAB,
           K_I, K_J, K_K, K_L, K_B,   // chase-cam orbit (I/J/K/L) and look-back (B) while driving: camMap in web_listen_keys
           K2_UP, K2_DOWN, K2_LEFT, K2_RIGHT, K2_START, K2_BACK,   // second player, numpad (F1CE_PAD2)
           K_COUNT };
// F1CE_PAD2=1: a second controller on the numpad (8/5 pedals, 4/6 steer, 0 start, 1 back)
bool pad2_enabled() {
    static const bool v = [] {
        const char* e = getenv("F1CE_PAD2");
        return e && *e && *e != '0';
    }();
    return v;
}
// g_keys[40..44]: press counters the page bumps on non-repeat F3 / F5 / Shift+F5 / F6 / F7, drained by pad_state
enum FKey { F_FPS = 40, F_TYRE_NEXT, F_TYRE_PREV, F_TC, F_ABS };
// gamepad rumble for the page's poller: large u8 | small u8 << 8 | seq << 16 (host::pad_rumble writes, tick() reads)
std::atomic<u32> g_rumble{0};
// CellPad bits, digital1 / digital2 (CELL_PAD_CTRL_*, as host_sdl.cpp)
enum : u16 { D1_SELECT = 0x01, D1_L3 = 0x02, D1_R3 = 0x04, D1_START = 0x08, D1_UP = 0x10, D1_RIGHT = 0x20,
             D1_DOWN = 0x40, D1_LEFT = 0x80, D2_L2 = 0x01, D2_R2 = 0x02, D2_L1 = 0x04, D2_R1 = 0x08,
             D2_TRIANGLE = 0x10, D2_CIRCLE = 0x20, D2_CROSS = 0x40, D2_SQUARE = 0x80 };
// pressure[] slots: CELL_PAD_CTRL order (right, left, up, down, triangle, circle, cross, square, L1, R1, L2, R2)
constexpr int P_CROSS = 6, P_SQUARE = 7;

// A raw gamepad frame. The page's Gamepad API poller (web_listen_pads, main browser thread) is the only writer and a
// seqlock keeps every frame whole; pad_apply below turns a frame into the guest's pad. F1CE_PAD_TEST writes the same
// record from the guest side, so a run without hardware exercises the same mapping.
struct RawPad {
    std::atomic<u32> seq{0};                 // odd while the page writes
    std::atomic<u32> stamp{0};               // frames published by the page: 0 = no Gamepad API sample yet
    float lx = 0, ly = 0, rx = 0, ry = 0;    // sticks, -1 left/up .. 1 right/down (W3C standard mapping)
    float lt = 0, rt = 0;                    // triggers, 0 released .. 1 fully pressed
    u32 buttons = 0;                         // bit i = button i of the W3C standard mapping
};
RawPad g_raw_pad;
constexpr int PAD_DEADZONE = 12;   // % of a stick's travel that never steers (drift and thumb rest)
constexpr int PAD_TRIGGER = 25;    // % of a trigger's travel at which it presses its digital button

// the pad's buttons: W3C standard index -> CellPad word / bit / pressure slot
struct PadButton { u8 w3c, word; u16 bit; s8 idx; };
constexpr PadButton kPadButtons[] = {
    {0, 2, D2_CROSS, P_CROSS}, {1, 2, D2_CIRCLE, 5}, {2, 2, D2_SQUARE, P_SQUARE}, {3, 2, D2_TRIANGLE, 4},
    {4, 2, D2_L1, 8}, {5, 2, D2_R1, 9}, {6, 2, D2_L2, 10}, {7, 2, D2_R2, 11},
    {8, 1, D1_SELECT, -1}, {9, 1, D1_START, -1}, {10, 1, D1_L3, -1}, {11, 1, D1_R3, -1},
    {12, 1, D1_UP, 2}, {13, 1, D1_DOWN, 3}, {14, 1, D1_LEFT, 1}, {15, 1, D1_RIGHT, 0},
};
u16 axis8(float v) { return (u16)std::clamp((int)std::floor(128 + v * 128), 0, 255); }   // as host_sdl.cpp

// the page's last whole frame (false: no Gamepad API sample yet)
bool raw_pad_read(RawPad& out) {
    for (int i = 0; i < 16; i++) {
        const u32 a = g_raw_pad.seq.load(std::memory_order_acquire);
        if (a & 1u) continue;
        out.lx = g_raw_pad.lx; out.ly = g_raw_pad.ly; out.rx = g_raw_pad.rx; out.ry = g_raw_pad.ry;
        out.lt = g_raw_pad.lt; out.rt = g_raw_pad.rt; out.buttons = g_raw_pad.buttons;
        out.stamp.store(g_raw_pad.stamp.load(std::memory_order_relaxed), std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (g_raw_pad.seq.load(std::memory_order_relaxed) == a) return out.stamp.load(std::memory_order_relaxed) != 0;
    }
    return false;
}

// F1CE_PAD_TEST="3:rt=1,8:rt=1;lx=0.7" (seconds on F1CE_INPUT's clock): one synthetic pad frame per item, held until the
// next. Fields: lx ly rx ry (-1..1), lt rt (0..1), b (button bits, W3C standard indices: b=1 is cross).
struct PadStep { double t = 0; float lx = 0, ly = 0, rx = 0, ry = 0, lt = 0, rt = 0; u32 buttons = 0; };
const std::vector<PadStep>& pad_test() {
    static const std::vector<PadStep> v = [] {
        std::vector<PadStep> v;
        const char* env = getenv("F1CE_PAD_TEST");
        if (!env) return v;
        PadStep cur;
        const std::string s = env;
        for (size_t pos = 0; pos < s.size();) {
            const size_t end = s.find(',', pos);
            const std::string item = s.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
            if (const size_t colon = item.find(':'); colon != std::string::npos) {
                PadStep step = cur;   // a field left out keeps its previous value
                step.t = atof(item.substr(0, colon).c_str());
                for (size_t p = colon + 1; p < item.size();) {
                    const size_t sep = item.find(';', p);
                    const std::string kv = item.substr(p, sep == std::string::npos ? std::string::npos : sep - p);
                    const size_t eq = kv.find('=');
                    if (eq != std::string::npos) {
                        const std::string k = kv.substr(0, eq), val = kv.substr(eq + 1);
                        const float x = (float)atof(val.c_str());
                        if (k == "lx") step.lx = x; else if (k == "ly") step.ly = x;
                        else if (k == "rx") step.rx = x; else if (k == "ry") step.ry = x;
                        else if (k == "lt") step.lt = x; else if (k == "rt") step.rt = x;
                        else if (k == "b") step.buttons = (u32)strtoul(val.c_str(), nullptr, 0);
                        else LOG_W("host: F1CE_PAD_TEST field '%s' is not one of lx ly rx ry lt rt b", k.c_str());
                    }
                    if (sep == std::string::npos) break;
                    p = sep + 1;
                }
                v.push_back(step);
                cur = step;
            }
            if (end == std::string::npos) break;
            pos = end + 1;
        }
        LOG_I("host: F1CE_PAD_TEST, %zu synthetic pad frames", v.size());
        return v;
    }();
    return v;
}
bool pad_test_read(double now, RawPad& out) {
    const std::vector<PadStep>& v = pad_test();
    const PadStep* hit = nullptr;
    for (const PadStep& s : v) if (now >= s.t) hit = &s;
    if (!hit) return false;
    out.lx = hit->lx; out.ly = hit->ly; out.rx = hit->rx; out.ry = hit->ry;
    out.lt = hit->lt; out.rt = hit->rt; out.buttons = hit->buttons;
    out.stamp.store(1);
    return true;
}

// One pad frame into the guest's pad. The guest takes the steering from the left stick as an analog axis and the
// throttle from the pressure of cross (input_config.h, host_sdl.cpp's mapping); sticks win over the keys when deflected,
// buttons and pressures merge, so the keyboard keeps working next to a pad.
void pad_apply(const RawPad& r, host::PadState& p, bool drive) {
    auto trigger = [](float v) { return (u16)std::lround(std::clamp(v, 0.0f, 1.0f) * 255); };
    const u16 on_at = (u16)(PAD_TRIGGER * 255 / 100);
    for (const PadButton& b : kPadButtons) {
        const bool analog = b.w3c == 6 || b.w3c == 7;   // the triggers report a travel, not a press
        const u16 v = analog ? trigger(b.w3c == 6 ? r.lt : r.rt) : (((r.buttons >> b.w3c) & 1u) ? 255 : 0);
        if (v > (analog ? on_at : 0)) {
            (b.word == 1 ? p.digital1 : p.digital2) |= b.bit;
            if (b.word == 1 && (b.bit & 0xF0u)) p.gp_dpad |= (u8)b.bit;   // hle_mfd.cpp: the pad's d-pad picks tyres
        }
        if (b.idx >= 0 && v > p.pressure[b.idx]) p.pressure[b.idx] = v;
    }
    if (drive) {   // while the player drives the triggers also press cross and square: the throttle and the brake, analog,
                   // whatever the pad's control layout is (the keys switch meaning the same way, see pad_state)
        const u16 rt = trigger(r.rt), lt = trigger(r.lt);
        if (rt > p.pressure[P_CROSS]) p.pressure[P_CROSS] = rt;
        if (lt > p.pressure[P_SQUARE]) p.pressure[P_SQUARE] = lt;
        if (rt > on_at) p.digital2 |= D2_CROSS;
        if (lt > on_at) p.digital2 |= D2_SQUARE;
    }
    const float lx = inputcfg::shape(r.lx, PAD_DEADZONE, 100), ly = inputcfg::shape(r.ly, PAD_DEADZONE, 100);
    const float rx = inputcfg::shape(r.rx, PAD_DEADZONE, 100), ry = inputcfg::shape(r.ry, PAD_DEADZONE, 100);
    if (lx != 0) p.lx = axis8(lx);
    if (ly != 0) p.ly = axis8(ly);
    if (rx != 0) p.rx = axis8(rx);
    if (ry != 0) p.ry = axis8(ry);
}
// one line a second while the pad is off centre: the path's own evidence in a run's log (tools/qa.mjs ignores it)
void pad_log(const RawPad& r, const host::PadState& p) {
    const bool neutral = r.buttons == 0 && std::fabs(r.lx) < 0.02f && std::fabs(r.ly) < 0.02f && r.lt < 0.02f && r.rt < 0.02f;
    static double next = 0;
    const double t = emscripten_get_now();
    if (neutral || t < next) return;
    next = t + 1000;
    std::fprintf(stderr, "[qa] pad lx=%d ly=%d rx=%d ry=%d lt=%d rt=%d b=%02x d1=%02x d2=%02x p6=%d p7=%d speed=%.1f\n",
                 p.lx, p.ly, p.rx, p.ry, (int)std::lround(r.lt * 100), (int)std::lround(r.rt * 100), r.buttons, p.digital1,
                 p.digital2, p.pressure[P_CROSS], p.pressure[P_SQUARE], player_speed());
}
EMSCRIPTEN_WEBGL_CONTEXT_HANDLE g_ctx = 0;
// audio ring: written by the HLE 'audio out' thread (audio_push), read by the page's AudioWorklet through the shared
// wasm memory; layout read by web_audio_start: wr @0, rd @4, frames @8, interleaved stereo floats @16
constexpr u32 RING_FRAMES = 16384;   // power of two, 341 ms
struct AudioRing { std::atomic<u32> wr{0}, rd{0}; u32 frames = RING_FRAMES, pad = 0; float data[RING_FRAMES * 2]; };
// Physical USB keyboard ring (written by web_listen_keys on the main browser thread, drained by cellKbRead on the PPU
// thread). Layout read by JS: wr @0, rd @4, typing @8, pad @12, rawcode[64] @16, mkey[64] @144, led[64] @272.
constexpr u32 KB_RING_SIZE = 64;   // power of two
struct KbRing {
    std::atomic<u32> wr{0}, rd{0};
    std::atomic<u32> typing{0};    // 1 while Typing Mode is active (suppresses pad emulation on WASD/Z/X/Backspace)
    u32 pad = 0;
    u16 rawcode[KB_RING_SIZE] = {};
    u16 mkey[KB_RING_SIZE] = {};
    u16 led[KB_RING_SIZE] = {};
};
static_assert(offsetof(KbRing, rawcode) == 16 && offsetof(KbRing, mkey) == 144 && offsetof(KbRing, led) == 272);
KbRing g_kb_ring;
AudioRing g_audio;
}  // namespace

EM_JS_DEPS(host_web, "$GL");
EM_JS(void, web_listen_keys, (void* keys, void* kbRing), {
    // physical keys -> PS3 pad (WASD scheme; gamepad added on top by web_listen_pads) AND PS3 USB keyboard (cellKb*)
    const padMap = { ArrowUp: 0, ArrowDown: 1, ArrowLeft: 2, ArrowRight: 3, KeyW: 4, KeyA: 5, KeyS: 6, KeyD: 7, Space: 8,
                     KeyZ: 9, Enter: 10, NumpadEnter: 10, Escape: 11, KeyX: 12, Backspace: 13, Delete: 13, KeyQ: 14, KeyE: 15, KeyC: 16, KeyF: 17,
                     ShiftLeft: 18, ShiftRight: 18, ControlLeft: 19, ControlRight: 19, Digit1: 20, Digit2: 21, Tab: 22,
                     Numpad8: 28, Numpad5: 29, Numpad4: 30, Numpad6: 31, Numpad0: 32, Numpad1: 33 };
    // chase-cam keys: held state for pad_state, and they still reach cellKb (not pad keys, so menus can type them)
    const camMap = { KeyI: 23, KeyJ: 24, KeyK: 25, KeyL: 26, KeyB: 27 };
    // non-repeat function keys -> press counters at keys + 40.. (FKey in host_web.cpp)
    const fnMap = { F3: 40, F5: 41, F6: 43, F7: 44 };
    // KeyboardEvent.code -> USB HID Usage Page 0x07 scancode (CELL_KB_CODETYPE_RAW)
    const hidMap = {
        KeyA: 0x04, KeyB: 0x05, KeyC: 0x06, KeyD: 0x07, KeyE: 0x08, KeyF: 0x09, KeyG: 0x0A, KeyH: 0x0B,
        KeyI: 0x0C, KeyJ: 0x0D, KeyK: 0x0E, KeyL: 0x0F, KeyM: 0x10, KeyN: 0x11, KeyO: 0x12, KeyP: 0x13,
        KeyQ: 0x14, KeyR: 0x15, KeyS: 0x16, KeyT: 0x17, KeyU: 0x18, KeyV: 0x19, KeyW: 0x1A, KeyX: 0x1B,
        KeyY: 0x1C, KeyZ: 0x1D,
        Digit1: 0x1E, Digit2: 0x1F, Digit3: 0x20, Digit4: 0x21, Digit5: 0x22,
        Digit6: 0x23, Digit7: 0x24, Digit8: 0x25, Digit9: 0x26, Digit0: 0x27,
        Enter: 0x28, Escape: 0x29, Backspace: 0x2A, Tab: 0x2B, Space: 0x2C,
        Minus: 0x2D, Equal: 0x2E, BracketLeft: 0x2F, BracketRight: 0x30, Backslash: 0x31,
        Semicolon: 0x33, Quote: 0x34, Backquote: 0x35, Comma: 0x36, Period: 0x37, Slash: 0x38,
        Home: 0x4A, Delete: 0x4C, End: 0x4D,
        ArrowRight: 0x4F, ArrowLeft: 0x50, ArrowDown: 0x51, ArrowUp: 0x52,
        NumpadDivide: 0x54, NumpadMultiply: 0x55, NumpadSubtract: 0x56, NumpadAdd: 0x57, NumpadEnter: 0x58,
        Numpad1: 0x59, Numpad2: 0x5A, Numpad3: 0x5B, Numpad4: 0x5C, Numpad5: 0x5D,
        Numpad6: 0x5E, Numpad7: 0x5F, Numpad8: 0x60, Numpad9: 0x61, Numpad0: 0x62, NumpadDecimal: 0x63,
    };
    keys = keys >>> 0;
    kbRing = kbRing >>> 0;
    const kbI = new Uint32Array(HEAPU8.buffer, kbRing, 4);
    const kbU16 = new Uint16Array(HEAPU8.buffer, kbRing, 200);
    const setTyping = (on) => {
        const v = on ? 1 : 0;
        Atomics.store(kbI, 2, v);
        if (v) HEAPU8.fill(0, keys, keys + 34);
        window.dispatchEvent(new CustomEvent('fce-typing', { detail: !!v }));
    };
    Module['fceSetTyping'] = setTyping;
    Module['fceGetTyping'] = () => Atomics.load(kbI, 2) !== 0;
    Module['fceToggleFps'] = () => Atomics.add(HEAPU8, keys + 40, 1);
    Module['fcePulseKey'] = (code, ms = 140) => {
        const i = padMap[code];
        if (i === undefined) return false;
        HEAPU8[keys + i] = 1;
        setTimeout(() => { HEAPU8[keys + i] = 0; }, ms);
        return true;
    };
    const pushHid = (e) => {
        if (e.ctrlKey || e.metaKey || e.altKey) return false;   // keep browser shortcuts (Cmd+R, Cmd+L, etc.)
        // Both Backspace (macOS "delete") and forward Delete erase characters in F1CE's VirtualKeyBoard
        const raw = e.code === 'Delete' ? 0x2A : hidMap[e.code];
        if (!raw) return false;
        const wr = Atomics.load(kbI, 0), rd = Atomics.load(kbI, 1);
        if (((wr - rd) >>> 0) >= 64) return true;
        const slot = wr & 63;
        let mkey = 0;
        if (e.shiftKey) mkey |= 0x02;   // CELL_KB_MKEY_L_SHIFT
        let led = 0;
        if (e.getModifierState) {
            if (e.getModifierState('NumLock')) led |= 0x01;
            if (e.getModifierState('CapsLock')) led |= 0x02;
            if (e.getModifierState('ScrollLock')) led |= 0x04;
        }
        kbU16[8 + slot] = raw;
        kbU16[72 + slot] = mkey;
        kbU16[136 + slot] = led;
        Atomics.store(kbI, 0, (wr + 1) >>> 0);
        return true;
    };
    window.addEventListener('keydown', e => {
        if (window.fceLobbyOpen || (document.activeElement && document.activeElement.tagName === 'INPUT')) return;
        if (e.code === 'F2' && !e.repeat) {
            setTyping(Atomics.load(kbI, 2) === 0);
            e.preventDefault();
            return;
        }
        const fn = fnMap[e.code];
        if (fn !== undefined) {
            if (!e.repeat && !e.ctrlKey && !e.metaKey && !e.altKey)
                Atomics.add(HEAPU8, keys + (e.code === 'F5' && e.shiftKey ? 42 : fn), 1);
            e.preventDefault();
            return;
        }
        const typing = Atomics.load(kbI, 2) !== 0;
        if (typing) {
            if (pushHid(e)) e.preventDefault();
            return;
        }
        if (e.ctrlKey || e.metaKey || e.altKey) return;
        const c = camMap[e.code];
        if (c !== undefined) HEAPU8[keys + c] = 1;
        const i = padMap[e.code];
        if (i !== undefined) { HEAPU8[keys + i] = 1; e.preventDefault(); }
        else if (pushHid(e)) e.preventDefault();   // non-pad keys still type into cellKb without double-firing pad keys
    });
    window.addEventListener('keyup', e => {
        const c = camMap[e.code];
        if (c !== undefined) HEAPU8[keys + c] = 0;
        const i = padMap[e.code];
        if (i !== undefined) {
            HEAPU8[keys + i] = 0;
            const inOverlay = window.fceLobbyOpen || (document.activeElement && document.activeElement.tagName === 'INPUT');
            if (!inOverlay && Atomics.load(kbI, 2) === 0 && !e.ctrlKey && !e.metaKey && !e.altKey) e.preventDefault();
        }
    });
    window.addEventListener('blur', () => HEAPU8.fill(0, keys, keys + 34));
    Module['fceClearKeys'] = () => HEAPU8.fill(0, keys, keys + 34);
    // the page's online-name state for the Main Menu dash (index.html; f1ce_publish_ui_raw, F1CE_UI_SYNC)
    Module['fcePublishUi'] = (txt) => {
        const bytes = new TextEncoder().encode(String(txt || ""));
        const ptr = _malloc(bytes.length + 1) >>> 0;
        if (!ptr) return;
        HEAPU8.set(bytes, ptr);
        HEAPU8[ptr + bytes.length] = 0;
        Module["_f1ce_publish_ui_raw"](ptr);
        _free(ptr);
    };
});
EM_JS(void, web_listen_pads, (void* raw, void* rumble), {
    // Gamepad API (W3C "standard" mapping): the page thread publishes one raw frame per animation frame into the shared
    // record and pad_state (C++) maps it: dead zones, response curve, sticks to the analog axes, triggers to the throttle
    // and the brake. A frame with no pad attached (or a hidden tab) is all zeros, so unplugging a pad never leaves the car
    // on full lock. Layout, 32-bit words: 0 seq, 1 stamp, 2..7 lx ly rx ry lt rt, 8 buttons.
    raw = raw >>> 0;
    rumble = rumble >>> 0;
    const I = new Int32Array(HEAPU8.buffer, raw, 10), F = new Float32Array(HEAPU8.buffer, raw, 10);
    // dual-motor rumble (hle_rumble.cpp physics -> host::pad_rumble -> g_rumble): 100 ms pulses re-armed every 45 ms
    // while a motor runs, one zero pulse when both stop
    const R = new Uint32Array(HEAPU8.buffer, rumble, 1);
    let rumbleAt = 0, rumbleOn = false, rumbleWarned = false;
    const rumbleErr = (err) => {
        if (rumbleWarned) return;
        rumbleWarned = true;
        console.log('[pad] rumble rejected: ' + err);
    };
    const rumbleTick = (gp) => {
        const act = gp && gp.vibrationActuator;
        if (!act || !act.playEffect) return;
        const v = Atomics.load(R, 0);
        const strong = (v & 255) / 255, weak = ((v >>> 8) & 255) / 255;
        const want = (strong > 0 || weak > 0) && !globalThis.fceMuted;
        const now = performance.now();
        if (want && now - rumbleAt >= 45) {
            rumbleAt = now;
            rumbleOn = true;
            act.playEffect('dual-rumble', { startDelay: 0, duration: 100, strongMagnitude: strong, weakMagnitude: weak }).catch(rumbleErr);
        } else if (!want && rumbleOn) {
            rumbleOn = false;
            act.playEffect('dual-rumble', { startDelay: 0, duration: 1, strongMagnitude: 0, weakMagnitude: 0 }).catch(rumbleErr);
        }
    };
    let lastAt = 0, lastId = null;
    const write = (gp, live) => {
        let lx = 0, ly = 0, rx = 0, ry = 0, lt = 0, rt = 0, b = 0;
        if (gp) {
            const ax = gp.axes || [], bt = gp.buttons || [];
            lx = ax[0] || 0; ly = ax[1] || 0; rx = ax[2] || 0; ry = ax[3] || 0;
            // a pad with a standard mapping reports the triggers as buttons 6 / 7 with a travel; some report axes 4 / 5
            lt = (bt[6] && bt[6].value) || ax[4] || 0;
            rt = (bt[7] && bt[7].value) || ax[5] || 0;
            for (let i = 0; i < bt.length && i < 32; i++)
                if (bt[i] && (bt[i].pressed || (bt[i].value || 0) > 0.5)) b |= 1 << i;
        }
        // on-screen touch pads (index.html) publish globalThis.fceTouch = {lx, lt, rt, b} in the same units; it only adds to a pad
        const t = globalThis.fceTouch;
        if (live && t && !document.hidden) {
            if (t.lx) lx = t.lx;
            if (t.lt > lt) lt = t.lt;
            if (t.rt > rt) rt = t.rt;
            b |= t.b | 0;
        }
        Atomics.add(I, 0, 1);   // odd: writing
        F[2] = lx; F[3] = ly; F[4] = rx; F[5] = ry; F[6] = lt; F[7] = rt;
        I[8] = b | 0;
        I[1] = (I[1] + 1) | 0;
        Atomics.add(I, 0, 1);   // even: whole
    };
    const pick = () => {
        if (!navigator.getGamepads) return null;
        const all = navigator.getGamepads();
        for (const p of all) if (p && p.connected && p.mapping === 'standard') return p;   // Xbox, DualShock, DualSense
        for (const p of all) if (p && p.connected) return p;                               // any other pad, as the browser maps it
        return null;
    };
    const tick = () => {
        requestAnimationFrame(tick);
        const gp = pick();
        lastAt = performance.now();
        write(gp, true);
        rumbleTick(gp);
        if (gp && gp.id !== lastId) {
            lastId = gp.id;
            console.log('[pad] ' + gp.id + ' mapping=' + gp.mapping + ' axes=' + gp.axes.length + ' buttons=' + gp.buttons.length);
        } else if (!gp && lastId) {
            lastId = null;
            console.log('[pad] no gamepad connected');
        }
    };
    requestAnimationFrame(tick);
    // if the page's own animation frames stop (window occluded) the interval blanks the record instead of holding the
    // last frame; a hidden tab blanks it at once so the car cannot sit with a stick held
    setInterval(() => { if (performance.now() - lastAt > 400) write(null); }, 250);
    document.addEventListener('visibilitychange', () => write(null));
    addEventListener('gamepadconnected', e => console.log('[pad] connected ' + e.gamepad.id));
    addEventListener('gamepaddisconnected', e => console.log('[pad] disconnected ' + e.gamepad.id));
    write(null);
});
EM_JS(void, web_audio_start, (void* ring), {
    // the worklet reads the ring straight from the shared wasm memory; it drops backlog over 200 ms (a tab that
    // slept, or the queue filled before the first key press) down to the mixer's 30 ms target
    function worklet() {
        class FceOut extends AudioWorkletProcessor {
            constructor(o) {
                super();
                const d = o.processorOptions;
                this.idx = new Uint32Array(d.buf, d.ring, 3);
                this.pcm = new Float32Array(d.buf, d.ring + 16, d.frames * 2);
                this.mask = d.frames - 1; this.t = 0; this.sum = 0; this.n = 0; this.under = 0; this.primed = false;
            }
            process(inputs, outputs) {
                const L = outputs[0][0], R = outputs[0][1], wr = Atomics.load(this.idx, 0);
                let rd = Atomics.load(this.idx, 1);
                if (((wr - rd) >>> 0) > 9600) rd = (wr - 1440) >>> 0;
                const n = Math.min((wr - rd) >>> 0, L.length);
                for (let i = 0; i < n; i++) {
                    const j = ((rd + i) & this.mask) * 2, l = this.pcm[j], r = this.pcm[j + 1];
                    L[i] = l; if (R) R[i] = r; this.sum += l * l + r * r;
                }
                for (let i = n; i < L.length; i++) { L[i] = 0; if (R) R[i] = 0; }
                if (n > 0) this.primed = true;   // an empty ring before Audio_Thread's first block is boot, not an underrun
                if (n < L.length && this.primed) this.under++;
                Atomics.store(this.idx, 1, (rd + n) >>> 0);
                this.n += n; this.t += L.length;
                if (this.t >= 48000) {
                    this.port.postMessage({ rms: Math.sqrt(this.sum / Math.max(1, 2 * this.n)), frames: this.n, under: this.under });
                    this.t = 0; this.sum = 0; this.n = 0; this.under = 0;
                }
                return true;
            }
        }
        registerProcessor('fce-out', FceOut);
    }
    ring = ring >>> 0;
    const ctx = new AudioContext({ sampleRate: 48000, latencyHint: 'interactive' });
    const url = URL.createObjectURL(new Blob(['(' + worklet.toString() + ')()'], { type: 'text/javascript' }));
    const frames = HEAPU32[(ring >>> 2) + 2];
    let k = 0;
    ctx.audioWorklet.addModule(url).then(() => {
        const node = new AudioWorkletNode(ctx, 'fce-out', { numberOfInputs: 0, outputChannelCount: [2],
            processorOptions: { buf: HEAPU8.buffer, ring: ring, frames: frames } });
        node.connect(ctx.destination);
        node.port.onmessage = e => {
            globalThis.fceUnder = (globalThis.fceUnder || 0) + e.data.under;   // page telemetry, per second
            if (k++ % 5 == 0) console.log('audio: rms ' + e.data.rms.toFixed(4) + ' frames/s ' + e.data.frames +
                                          ' underruns ' + e.data.under + ' ' + ctx.state);
        };
    }).catch(e => console.error('audio worklet failed: ' + e));
    const resume = () => {
        if (globalThis.fceMuted) return;
        if (ctx.state !== 'running') ctx.resume().catch(e => console.warn('[audio] resume:', e));
    };
    window.addEventListener('keydown', resume);
    window.addEventListener('pointerdown', resume);
    window.addEventListener('click', resume);
    window.addEventListener('touchend', resume);
    globalThis.fceAudio = ctx;
});
EM_JS(void, web_init_practice, (void* local_buf, void* ghost_buf), {
    local_buf = local_buf >>> 0;
    ghost_buf = ghost_buf >>> 0;
    const api = {
        localPtr: local_buf,
        ghostPtr: ghost_buf,
        maxGhosts: 16,
        setActive(on) {
            if (Module['_f1ce_practice_set_active']) Module['_f1ce_practice_set_active'](on ? 1 : 0);
        },
        getLocalPose() {
            const fn = Module['_f1ce_practice_local_pose8'];
            if (!fn || !fn(local_buf)) return null;
            const f = new Float32Array(HEAPU8.buffer, local_buf, 8);
            return { active: 1, x: f[0], y: f[1], z: f[2], yaw: f[3], speed: f[4], lap: f[5] | 0,
                     pitch: f[6], roll: f[7] };
        },
        pushSnapshot(id, senderT, recvMs, x, y, z, yaw, pitch, roll, speed, lap, seq) {
            const fn = Module['_f1ce_practice_push_snapshot'];
            if (!fn) return false;
            fn(id | 0, +senderT, +recvMs, +x, +y, +z, +yaw || 0, +pitch || 0, +roll || 0, +speed || 0, lap | 0, seq | 0);
            return true;
        },
        removeGhost(id) {
            if (Module['_f1ce_practice_remove_ghost']) Module['_f1ce_practice_remove_ghost'](id | 0);
        },
        setGhosts(ghosts) {
            if (!Module['_f1ce_practice_set_ghosts']) return;
            if (!ghosts || !ghosts.length) {
                Module['_f1ce_practice_set_ghosts'](0, 0);
                return;
            }
            const n = Math.min(ghosts.length, 16);
            const f = new Float32Array(HEAPU8.buffer, ghost_buf, n * 6);
            for (let i = 0; i < n; i++) {
                const g = ghosts[i];
                const o = i * 6;
                if (Array.isArray(g) || ArrayBuffer.isView(g)) {
                    f[o] = g[0] || 0; f[o + 1] = g[1] || 0; f[o + 2] = g[2] || 0;
                    f[o + 3] = g[3] || 0; f[o + 4] = g[4] || 0; f[o + 5] = g[5] || 0;
                } else if (g) {
                    f[o] = g.x || 0; f[o + 1] = g.y || 0; f[o + 2] = g.z || 0;
                    f[o + 3] = g.yaw || 0; f[o + 4] = g.speed || 0; f[o + 5] = g.colorIdx ?? g.color_idx ?? 0;
                }
            }
            Module['_f1ce_practice_set_ghosts'](n, ghost_buf);
        },
        clearGhosts() {
            if (Module['_f1ce_practice_set_ghosts']) Module['_f1ce_practice_set_ghosts'](0, 0);
        }
    };
    window['fcePractice'] = api;
    Module['fcePractice'] = api;
});
EM_JS(int, web_gl_create, (int w, int h), {
    if (typeof OffscreenCanvas === 'undefined') {
        console.error('FATAL: OffscreenCanvas unavailable in this browser');
        return 0;
    }
    const canvas = new OffscreenCanvas(w, h);
    const handle = GL.createContext(canvas, { majorVersion: 2, minorVersion: 0, antialias: false, depth: true,
                                              stencil: true, alpha: false, preserveDrawingBuffer: false,
                                              powerPreference: 'high-performance' });
    if (!handle) {
        console.error('FATAL: WebGL2 OffscreenCanvas context creation failed');
        return 0;
    }
    canvas.addEventListener('webglcontextlost', (e) => {
        e.preventDefault();
        console.error('FATAL: WebGL2 context lost (GPU reset or memory pressure)');
    });
    globalThis.fceCanvas = canvas;
    return handle;
});
EM_JS(void, web_gl_present, (), {
    if (!globalThis.fceCanvas) return;
    try {
        const bmp = globalThis.fceCanvas.transferToImageBitmap();
        if (bmp) postMessage({ cmd: 9, handler: 'fcePresent', args: [bmp] }, [bmp]);
    } catch (e) {
        console.warn('[gl] transferToImageBitmap skipped:', e);
    }
});

static std::mutex g_rooms_mtx;
static std::string g_rooms_str;
static std::atomic<u32> g_rooms_gen{0};
static std::atomic<int> g_practice_launch_cal{0};
extern "C" EMSCRIPTEN_KEEPALIVE void f1ce_publish_rooms_raw(const char* s) {
    {
        std::lock_guard lk(g_rooms_mtx);
        g_rooms_str = s ? s : "";
    }
    g_rooms_gen.fetch_add(1, std::memory_order_release);
}
// The page's online-name state for the Main Menu dash (hle_frontend.cpp F1CE_UI_SYNC): key=value lines, see index.html.
static std::mutex g_ui_mtx;
static std::string g_ui_str;
static std::atomic<u32> g_ui_gen{0};
extern "C" EMSCRIPTEN_KEEPALIVE void f1ce_publish_ui_raw(const char* s) {
    {
        std::lock_guard lk(g_ui_mtx);
        g_ui_str = s ? s : "";
    }
    g_ui_gen.fetch_add(1, std::memory_order_release);
}
extern std::atomic<bool> g_boot_visible;   // hle_frontend.cpp
// the page lifted its curtain (index.html hideCurtain): closes the boot turbo (hle_gcm.cpp vblank_thread)
extern "C" EMSCRIPTEN_KEEPALIVE void f1ce_boot_visible() { g_boot_visible.store(true, std::memory_order_relaxed); }
extern "C" EMSCRIPTEN_KEEPALIVE void f1ce_confirm_practice_launch(int cal) {
    g_practice_launch_cal.store(cal, std::memory_order_release);
}

EM_JS(void, web_rooms_stream_start, (), {
    if (typeof window === "undefined") return;
    if (window.fceRooms && window.fceRooms.started) {
        window.fceRooms.refresh();
        return;
    }
    const LF = String.fromCharCode(10), CR = String.fromCharCode(13);
    const clean = (v) => String(v || "").split("|").join("").split(LF).join("").split(CR).join("").split(":").join("-");
    const cleanId = (v) => String(v || "").split("|").join("").split(LF).join("").split(CR).join("");
    const pushRaw = (txt) => {
        const bytes = new TextEncoder().encode(txt);
        const ptr = _malloc(bytes.length + 1) >>> 0;
        if (ptr) {
            HEAPU8.set(bytes, ptr);
            HEAPU8[ptr + bytes.length] = 0;
            Module["_f1ce_publish_rooms_raw"](ptr);
            _free(ptr);
        }
    };
    const state = { ws: null, connected: false, closed: false, retries: 0, retryTimer: 0, fallbackTimer: 0, pingTimer: 0, lastRxAt: 0, seq: 0, started: true };
    const publish = (data) => {
        if (!data || typeof data !== "object") return;
        const lines = ["READY"];
        // P|<players>: open /rooms/stream sockets = drivers in the game right now (deploy/worker.mjs presence)
        if (typeof data.players === "number") lines.push("P|" + (data.players | 0));
        const list = data.active ? [data.active] : [];
        for (const r of list) {
            const rawId = cleanId(r.id || "lobby");
            const n = (r.online ?? r.players ?? 0) | 0;
            if (n <= 0) continue;
            const pend = r.pending ? "1" : "0";
            const phase = clean(r.phase || (r.inRace ? "racing" : "lobby"));
            const host = clean(r.host).slice(0, 15);
            const isPrac = r.kind === "prac" || rawId.startsWith("fp:");
            if (isPrac) {
                const tr = clean(r.track || (rawId.startsWith("fp:") ? rawId.slice(3) : rawId) || "bahrain");
                lines.push("prac|" + tr + "|" + n + "|" + ((r.max | 0) || 16) + "|" + tr + "|" + pend + "|" + phase + "|" + host);
            } else {
                const tr = clean(r.track || ((rawId.startsWith("gp-") && rawId !== "gp-lobby") ? rawId.slice(3) : "bahrain"));
                const roomId = clean(rawId.startsWith("gp-") || rawId === "lobby" ? rawId : ("gp-" + tr));
                lines.push("gp|" + tr + "|" + n + "|" + ((r.max | 0) || 11) + "|" + roomId + "|" + pend + "|" + phase + "|" + host);
            }
            break; // Single-active-lobby hierarchy: at most 1 live lobby is joinable at a time
        }
        if (typeof data.seq === "number") state.seq = data.seq;
        window.fceActiveLobby = data.active || null;
        window.dispatchEvent(new CustomEvent("fce-rooms", { detail: data.active || null }));
        window.fceRoomsStreamState = { connected: state.connected, seq: state.seq, locked: Boolean(data.active), lastAt: Date.now() };
        pushRaw(lines.join(LF));
    };
    const fetchSnapshot = () => {
        if (typeof fetch !== "function" || state.closed) return;
        fetch("/rooms", { cache: "no-store" }).then(r => r.ok ? r.json() : null).then(publish)
            .catch(e => console.warn("[rooms] refresh failed:", e));
    };
    const connect = () => {
        if (state.closed || typeof WebSocket !== "function") { fetchSnapshot(); return; }
        if (state.ws && (state.ws.readyState === 0 || state.ws.readyState === 1)) return;
        clearTimeout(state.retryTimer); state.retryTimer = 0;
        const proto = location.protocol === "https:" ? "wss://" : "ws://";
        let ws;
        try { ws = new WebSocket(proto + location.host + "/rooms/stream"); }
        catch (e) { console.warn("[rooms] stream open failed:", e); fetchSnapshot(); return; }
        state.ws = ws;
        clearTimeout(state.fallbackTimer);
        state.fallbackTimer = setTimeout(() => { if (!state.connected) fetchSnapshot(); }, 600);
        ws.onopen = () => {
            if (state.ws !== ws) return;
            state.connected = true;
            state.retries = 0;
            state.lastRxAt = Date.now();
            clearTimeout(state.fallbackTimer); state.fallbackTimer = 0;
            clearInterval(state.pingTimer);
            state.pingTimer = setInterval(() => {
                if (state.ws !== ws || ws.readyState !== 1) return;
                if (state.lastRxAt && Date.now() - state.lastRxAt > 45000) {
                    try { ws.close(4001, "stale"); } catch (e) { console.debug("[rooms] stale close:", e); }
                    return;
                }
                try { ws.send(JSON.stringify({ type: "ping" })); } catch (e) { console.debug("[rooms] ping:", e); }
            }, 20000);
            window.fceRoomsStreamState = { connected: true, seq: state.seq, locked: Boolean(window.fceActiveLobby), lastAt: Date.now() };
        };
        ws.onmessage = (ev) => {
            if (state.ws !== ws) return;
            state.lastRxAt = Date.now();
            try {
                const msg = JSON.parse(ev.data);
                if (msg && msg.type === "rooms") publish(msg);
            } catch (e) { console.warn("[rooms] stream parse failed:", e); }
        };
        const onDrop = () => {
            if (state.ws !== ws) return;
            state.ws = null;
            state.connected = false;
            clearInterval(state.pingTimer); state.pingTimer = 0;
            window.fceRoomsStreamState = { connected: false, seq: state.seq, locked: Boolean(window.fceActiveLobby), lastAt: Date.now() };
            if (state.closed) return;
            fetchSnapshot();
            const delay = Math.min(4000, 400 * Math.pow(2, Math.min(state.retries++, 4)));
            state.retryTimer = setTimeout(connect, delay);
        };
        ws.onclose = onDrop;
        ws.onerror = onDrop;
    };
    window.fceRooms = {
        started: true,
        refresh: () => {
            if (state.closed) return;
            connect();
            if (state.ws && state.ws.readyState === 1) {
                try { state.ws.send(JSON.stringify({ type: "refresh" })); return; }
                catch (e) { console.debug("[rooms] stream send:", e); }
            }
            fetchSnapshot();
        },
        close: () => {
            state.closed = true;
            clearTimeout(state.retryTimer); state.retryTimer = 0;
            clearTimeout(state.fallbackTimer); state.fallbackTimer = 0;
            clearInterval(state.pingTimer); state.pingTimer = 0;
            if (state.ws) {
                try { state.ws.close(1000, "bye"); }
                catch (e) { console.debug("[rooms] stream close:", e); }
                state.ws = null;
            }
        },
        state: () => ({ connected: state.connected, seq: state.seq, active: window.fceActiveLobby || null }),
    };
    window.addEventListener("pagehide", () => window.fceRooms?.close?.());
    connect();
});

EM_JS(void, web_rooms_refresh, (), {
    if (typeof window !== "undefined" && window.fceRooms) window.fceRooms.refresh();
});

EM_JS(void, web_online_warm, (), {
    if (typeof window !== "undefined") window.fceWarmOnline?.();
});

EM_JS(void, web_track_warm, (char* track), {
    const p = track >>> 0;
    const s = UTF8ToString(p);
    _free(p);
    if (typeof window !== "undefined") window.fceWarmTrack?.(s);
});

// The build stamp (tools/build_stamp.py, "fce-build=<sha12>[+dirty]") to the page: the engine that actually runs, which a
// stale cached wasm can make differ from the page's own <meta name="fce-build"> (index.html [perf] start build=).
extern "C" const char f1ce_build_stamp[];
EM_JS(void, web_engine_build, (const char* stamp), {
    const s = UTF8ToString(stamp >>> 0).replace(/^fce-build=/, "");
    if (typeof window !== "undefined" && window.fceEngineBuild) window.fceEngineBuild(s);
    else console.log("[fce] engine " + s);
});

EM_JS(void, web_practice_stop, (), {
    if (typeof window !== "undefined") window.fcePracticeWs?.stop?.();
});

EM_JS(void, web_native_launch, (char* spec), {
    const p = spec >>> 0;
    const s = UTF8ToString(p);
    _free(p);
    if (typeof window !== 'undefined' && typeof window.fceNativeLaunch === 'function') window.fceNativeLaunch(s);
});

EM_JS(void, web_save_profile_pref, (char* dir, char* drv, char* tag), {
    const p1 = dir >>> 0, p2 = drv >>> 0, p3 = tag >>> 0;
    const s1 = UTF8ToString(p1), s2 = UTF8ToString(p2), s3 = UTF8ToString(p3);
    _free(p1); _free(p2); _free(p3);
    if (typeof window !== 'undefined' && typeof window.fceSaveProfilePref === 'function')
        window.fceSaveProfilePref(s1, s2, s3);
});

// A fresh document releases the old guest memory and workers once its saves reach IndexedDB.
EM_JS(void, web_spawn_sibling, (const char* stem, const char* const* args, int count), {
    args = args >>> 0;
    const guestArgs = [];
    for (let i = 0; i < count; ++i) guestArgs.push(UTF8ToString(HEAPU32[(args >>> 2) + i] >>> 0));
    const image = UTF8ToString(stem >>> 0);
    Module['fceFlushSaves']().then(() => Module['fceExitspawn'](image, guestArgs));
});

bool spawn_sibling(const char* stem, const std::string&, const std::vector<std::string>& guest_args) {
    std::vector<const char*> args;
    for (const std::string& arg : guest_args) args.push_back(arg.c_str());
    std::fflush(nullptr);
    emscripten_sync_run_in_main_runtime_thread(EM_FUNC_SIG_VIII, web_spawn_sibling, stem, args.data(), (int)args.size());
    // The page reloads into the other image; exiting here would tear the runtime down before the saves are stored.
    for (;;) std::this_thread::sleep_for(std::chrono::hours(1));
}

void tt_probe_sample(u64 now);   // tt_probe.cpp: F1CE_TT_LOG readout
bool frontend_turbo_fast();      // hle_frontend.cpp: the boot turbo's fast phase

// the page side of host::init, on the main browser thread in one hand-off (6 synchronous ones cost a main-thread
// round trip each while the page is busy starting the runtime)
static void web_init_page() {
    // the listeners live on the page, writing straight into g_keys / g_kb_ring / g_raw_pad
    web_listen_keys(g_keys, &g_kb_ring);
    web_listen_pads(&g_raw_pad, &g_rumble);
    web_audio_start(&g_audio);
    web_init_practice(practice_ghost::local_pose_buffer(), practice_ghost::ghost_input_buffer());
    web_rooms_stream_start();
    web_engine_build(f1ce_build_stamp);
}

namespace host {
void init() {
    if (const char* e = getenv("F1CE_SHOW_FPS"); e && *e == '1') overlay::toggle_fps();
    const double t0 = emscripten_get_now();
    emscripten_sync_run_in_main_runtime_thread(EM_FUNC_SIG_V, (void*)web_init_page);
    printf("[perf] host init: page hand-off %.1f ms\n", emscripten_get_now() - t0);
    LOG_I("host: browser backend (keyboard + USB cellKb + Gamepad API, WebGL2 via ImageBitmap, Web Audio worklet)");
}
bool kb_connected() { return true; }
bool kb_pop(KbEvent& out) {
    const u32 rd = g_kb_ring.rd.load(std::memory_order_relaxed);
    const u32 wr = g_kb_ring.wr.load(std::memory_order_acquire);
    if (rd == wr) return false;
    const u32 slot = rd & (KB_RING_SIZE - 1);
    out.rawcode = g_kb_ring.rawcode[slot];
    out.mkey = g_kb_ring.mkey[slot];
    out.led = g_kb_ring.led[slot];
    g_kb_ring.rd.store(rd + 1, std::memory_order_release);
    return true;
}
void kb_clear() {
    g_kb_ring.rd.store(g_kb_ring.wr.load(std::memory_order_acquire), std::memory_order_release);
}
void kb_set_typing(bool on) {
    const u32 prev = g_kb_ring.typing.exchange(on ? 1u : 0u, std::memory_order_acq_rel);
    if (prev == (on ? 1u : 0u)) return;
    // Clear held pad keys (0..K_COUNT, preserving FKey counters 40..44) so keys never bleed across OSK open/close.
    for (int i = 0; i < K_COUNT; ++i) g_keys[i].store(0, std::memory_order_relaxed);
    kb_clear();
    LOG_I("host: keyboard typing mode %s", on ? "ON (OSK active)" : "OFF");
}
bool kb_typing() { return g_kb_ring.typing.load(std::memory_order_acquire) != 0; }
void online_warm() {
    emscripten_async_run_in_main_runtime_thread(EM_FUNC_SIG_V, (void*)web_online_warm);
}
void track_warm(const char* track) {
    char* copy = strdup(track);
    if (copy) emscripten_async_run_in_main_runtime_thread(EM_FUNC_SIG_VI, (void*)web_track_warm, (void*)copy);
}
void rooms_refresh() {
    emscripten_async_run_in_main_runtime_thread(EM_FUNC_SIG_V, (void*)web_rooms_refresh);
}
std::string rooms_data() {
    std::lock_guard lk(g_rooms_mtx);
    return g_rooms_str;
}
u32 rooms_gen() { return g_rooms_gen.load(std::memory_order_acquire); }
std::string ui_data() {
    std::lock_guard lk(g_ui_mtx);
    return g_ui_str;
}
u32 ui_gen() { return g_ui_gen.load(std::memory_order_acquire); }
int take_practice_launch_cal() { return g_practice_launch_cal.exchange(0, std::memory_order_acq_rel); }
void practice_stop() { emscripten_async_run_in_main_runtime_thread(EM_FUNC_SIG_V, (void*)web_practice_stop); }
void native_launch(const std::string& spec) {
    for (int i = 0; i < K_COUNT; ++i) g_keys[i].store(0, std::memory_order_relaxed);
    char* copy = strdup(spec.c_str());
    if (copy) emscripten_async_run_in_main_runtime_thread(EM_FUNC_SIG_VI, (void*)web_native_launch, (void*)copy);
}
static std::mutex g_profile_mtx;
static ProfileChoice g_profile_choice;
void select_profile(const std::string& dir, const std::string& drv, const std::string& tag) {
    // Synchronized runtime profile state: never mutate POSIX environ via setenv/unsetenv after threads start.
    {
        std::lock_guard lk(g_profile_mtx);
        g_profile_choice.dir = dir;
        g_profile_choice.drv = drv;
        g_profile_choice.tag = tag;
        g_profile_choice.overridden = true;
        g_profile_choice.gen++;
    }
    char* c1 = strdup(dir.c_str());
    char* c2 = strdup(drv.c_str());
    char* c3 = strdup(tag.c_str());
    if (c1 && c2 && c3) {
        emscripten_async_run_in_main_runtime_thread(EM_FUNC_SIG_VIII, (void*)web_save_profile_pref, (void*)c1, (void*)c2, (void*)c3);
    } else {
        free(c1); free(c2); free(c3);
    }
}
ProfileChoice profile_choice() {
    std::lock_guard lk(g_profile_mtx);
    return g_profile_choice;
}
static std::atomic<double> g_input_t0{0.0};
void input_clock_reset() { g_input_t0.store(emscripten_get_now(), std::memory_order_release); }
double input_time() { return (emscripten_get_now() - g_input_t0.load(std::memory_order_acquire)) / 1000.0; }
// Scripted input for automated runs (as host_sdl.cpp): F1CE_INPUT="9:start,13:cross,47:cross:900" presses a button at an
// input time (seconds) for 0.2 s or the given duration
struct ScriptedPress { double t; int word; u16 bit; int idx; double dur; int port; };
static const std::vector<ScriptedPress>& script() {
    static const std::vector<ScriptedPress> v = [] {
        std::vector<ScriptedPress> v;
        const char* env = getenv("F1CE_INPUT");
        if (!env) return v;
        static const struct { const char* n; int word; u16 bit; int idx; } names[] = {
            {"left", 1, 0x80, 1}, {"right", 1, 0x20, 0}, {"up", 1, 0x10, 2}, {"down", 1, 0x40, 3}, {"start", 1, 0x08, -1},
            {"select", 1, 0x01, -1}, {"cross", 2, 0x40, 6}, {"circle", 2, 0x20, 5}, {"square", 2, 0x80, 7},
            {"triangle", 2, 0x10, 4}, {"l1", 2, 0x04, 8}, {"r1", 2, 0x08, 9}, {"l2", 2, 0x01, 10}, {"r2", 2, 0x02, 11},
        };
        std::string s = env;
        for (size_t pos = 0; pos < s.size();) {
            size_t end = s.find(',', pos);
            std::string item = s.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
            if (size_t colon = item.find(':'); colon != std::string::npos) {
                double t = atof(item.substr(0, colon).c_str()), dur = 0.2;
                std::string b = item.substr(colon + 1);
                if (size_t c2 = b.find(':'); c2 != std::string::npos) { dur = atof(b.substr(c2 + 1).c_str()); b = b.substr(0, c2); }
                for (auto& n : names) {
                    const size_t len = strlen(n.n);
                    if (b == n.n) v.push_back({t, n.word, n.bit, n.idx, dur, 0});
                    else if (b.size() == len + 1 && b[len] == '2' && b.compare(0, len, n.n) == 0)
                        v.push_back({t, n.word, n.bit, n.idx, dur, 1});
                }
            }
            if (end == std::string::npos) break;
            pos = end + 1;
        }
        LOG_I("host: %zu scripted button presses", v.size());
        return v;
    }();
    return v;
}
static PadState pad_state_first() {
    // WASD: while the player drives (hle_mfd.cpp player_driving) W throttle (cross), S brake (square), A/D steer (left
    // stick, ramped), Esc pause; elsewhere WASD and the arrows move, Enter accept, Delete/Backspace/Esc back (no Space)
    auto k = [](int i) { return g_keys[i].load(std::memory_order_relaxed) != 0; };
    const bool drive = player_driving();
    static bool was_driving = false;   // tools/qa.mjs: race start / end from the console
    if (drive != was_driving) {
        was_driving = drive;
        if (drive) g_kb_ring.typing.store(0, std::memory_order_relaxed);   // never stay stuck in typing mode on track
        fprintf(stderr, "[qa] drive %d\n", (int)drive);
    }
    PadState p;
    auto press = [&](bool on, int word, u16 bit, int idx) {
        if (!on) return;
        (word == 1 ? p.digital1 : p.digital2) |= bit;
        if (idx >= 0) p.pressure[idx] = 255;
    };
    // one clock for every ramp below (pad_state also runs from hle_camera.cpp, so dt is per call, not per frame)
    static double last_ms = emscripten_get_now();
    const double t_ms = emscripten_get_now();
    const float dt = (float)std::min(t_ms - last_ms, 100.0); last_ms = t_ms;
    // F3 / F5 / Shift+F5 / F6 / F7 from the page (non-repeat counters), into the overlay and hle_mfd.cpp's MFD queue
    auto take = [](int i) { return (int)g_keys[i].exchange(0, std::memory_order_relaxed); };
    if (take(F_FPS) & 1) overlay::toggle_fps();
    for (int n = take(F_TYRE_NEXT); n > 0; n--) mfd_key_tyre(1);
    for (int n = take(F_TYRE_PREV); n > 0; n--) mfd_key_tyre(-1);
    for (int n = take(F_TC); n > 0; n--) mfd_key_tc();
    for (int n = take(F_ABS); n > 0; n--) mfd_key_abs();
    // while driving the arrows steer through the analog ramp below (no digital full-lock snap); menus keep both
    const bool up = k(K_UP) || (!drive && k(K_W)), down = k(K_DOWN) || (!drive && k(K_S));
    const bool left = !drive && (k(K_LEFT) || k(K_A)), right = !drive && (k(K_RIGHT) || k(K_D));
    press(up, 1, D1_UP, 2); press(down, 1, D1_DOWN, 3); press(left, 1, D1_LEFT, 1); press(right, 1, D1_RIGHT, 0);
    p.kb_dpad = (up ? D1_UP : 0) | (down ? D1_DOWN : 0) | (left ? D1_LEFT : 0) | (right ? D1_RIGHT : 0);
    press((!drive && k(K_ENTER)) || k(K_Z) || (drive && k(K_W)), 2, D2_CROSS, P_CROSS);
    press((!drive && k(K_ESC)) || k(K_X) || k(K_BACK), 2, D2_CIRCLE, 5);
    press(k(K_F) || (drive && k(K_S)), 2, D2_SQUARE, P_SQUARE);
    press(k(K_C), 2, D2_TRIANGLE, 4);
    press(k(K_Q), 2, D2_L1, 8); press(k(K_E), 2, D2_R1, 9);
    press(k(K_CTRL) || k(K_1), 2, D2_L2, 10); press(k(K_SHIFT) || k(K_2), 2, D2_R2, 11);
    press(k(K_ENTER) || (drive && k(K_ESC)), 1, D1_START, -1); press(k(K_TAB), 1, D1_SELECT, -1);
    auto env_ms = [](const char* name, float def) {
        const char* e = getenv(name);
        return e && *e ? std::max(0.0f, (float)atof(e)) : def;
    };
    {   // progressive pedals: W / S pressure ramps 0 -> 255 (55 ms throttle, 45 ms brake), the digital bit is immediate
        static const float pedal_ms = env_ms("F1CE_KB_PEDAL_MS", -1);
        static float thr = 0, brk = 0;
        auto ramp = [&](float& v, bool held, float ms) {
            if (!held) { v = 0; return; }
            const float m = pedal_ms >= 0 ? pedal_ms : ms;
            v = m <= 0 ? 1.0f : std::min(1.0f, v + dt / m);
        };
        const bool w = drive && k(K_W) && !k(K_Z), b = drive && k(K_S) && !k(K_F);
        ramp(thr, w, 55); ramp(brk, b, 45);
        if (w) p.pressure[P_CROSS] = (u16)std::clamp((int)std::lround(thr * 255), 1, 255);
        if (b) p.pressure[P_SQUARE] = (u16)std::clamp((int)std::lround(brk * 255), 1, 255);
    }
    {   // keyboard steering on the left stick (A/D or the arrows): 75 ms counter-steer snap, 85 ms back to the centre,
        // outward 130 ms at rest .. 215 ms at 80 m/s, then a 0.35 a + 0.65 a^2 curve for fine corrections near centre
        static float steer = 0;
        static const float steer_ms = env_ms("F1CE_KB_STEER_MS", -1), centre_ms = env_ms("F1CE_KB_CENTRE_MS", 85);
        static const bool curve = [] { const char* e = getenv("F1CE_KB_STEER_CURVE"); return !(e && *e == '0'); }();
        static float speed = 0;
        static double speed_at = 0;
        const float target = drive ? (float)(k(K_D) || k(K_RIGHT)) - (float)(k(K_A) || k(K_LEFT)) : 0.0f;
        if (drive && (target != 0 || steer != 0) && t_ms - speed_at >= 50) {   // the speed walk, at most 20 Hz
            speed_at = t_ms;
            speed = std::max(0.0f, player_speed());
        }
        float ms;
        if (target != 0 && target * steer < 0) ms = 75;
        else if (target == 0) ms = centre_ms;
        else ms = steer_ms >= 0 ? steer_ms : 130 + 85 * std::min(speed / 80.0f, 1.0f);
        const float step = ms <= 0 ? 2.0f : std::min(dt / ms, 2.0f);
        steer = steer < target ? std::min(steer + step, target) : std::max(steer - step, target);
        const float a = std::fabs(steer);
        const float out = curve ? std::copysign(0.35f * a + 0.65f * a * a, steer) : steer;
        p.lx = (u16)std::clamp((int)std::floor(128 + out * 128), 0, 255);
    }
    {   // chase-cam orbit on the right stick (hle_camera.cpp: x = (rx-128)/127, x=+1 -> yaw +pi; y<0 -> higher view):
        // I/K up/down, J/L left/right, B looks back (yaw 180 degrees); 180 ms full travel
        static float ox = 0, oy = 0;
        float tx = drive ? (float)k(K_L) - (float)k(K_J) : 0.0f, ty = drive ? (float)k(K_K) - (float)k(K_I) : 0.0f;
        if (drive && k(K_B)) { tx = 1; ty = 0; }
        const float st = std::min(dt / 180.0f, 2.0f);
        ox = ox < tx ? std::min(ox + st, tx) : std::max(ox - st, tx);
        oy = oy < ty ? std::min(oy + st, ty) : std::max(oy - st, ty);
        if (ox != 0) p.rx = (u16)std::clamp((int)std::lround(128 + ox * 127), 0, 255);
        if (oy != 0) p.ry = (u16)std::clamp((int)std::lround(128 + oy * 127), 0, 255);
    }
    const double now = input_time();
    for (const auto& e : script())
        if (e.port == 0 && now >= e.t && now < e.t + e.dur) {
            (e.word == 1 ? p.digital1 : p.digital2) |= e.bit;
            if (e.idx >= 0) p.pressure[e.idx] = 255;
        }
    online_auto_pad(p.digital1, p.digital2, p.pressure);
    // the pad on top of the keys: the page's Gamepad API frame, or F1CE_PAD_TEST's synthetic frame (same record, same map)
    RawPad raw;
    if (pad_test_read(now, raw) || raw_pad_read(raw)) {
        pad_apply(raw, p, drive);
        pad_log(raw, p);
    }
    return p;
}
// The second player: the numpad cluster, its own steering ramp, and F1CE_INPUT presses whose name ends in 2 ("cross2")
static PadState pad_state_second() {
    auto k = [](int i) { return g_keys[i].load(std::memory_order_relaxed) != 0; };
    PadState p;
    auto press = [&](bool on, int word, u16 bit, int idx) {
        if (!on) return;
        (word == 1 ? p.digital1 : p.digital2) |= bit;
        if (idx >= 0) p.pressure[idx] = 255;
    };
    const bool up = k(K2_UP), down = k(K2_DOWN), left = k(K2_LEFT), right = k(K2_RIGHT);
    press(up, 1, D1_UP, 2); press(down, 1, D1_DOWN, 3); press(left, 1, D1_LEFT, 1); press(right, 1, D1_RIGHT, 0);
    p.kb_dpad = (up ? D1_UP : 0) | (down ? D1_DOWN : 0) | (left ? D1_LEFT : 0) | (right ? D1_RIGHT : 0);
    press(up, 2, D2_CROSS, P_CROSS);      // throttle
    press(down, 2, D2_SQUARE, P_SQUARE);  // brake
    press(k(K2_START), 1, D1_START, -1);  // start / pause
    press(k(K2_BACK), 2, D2_CIRCLE, 5);   // back
    {   // steering on the left stick: full lock in 150 ms, back to the centre in 100 ms
        static float steer = 0;
        static double last = emscripten_get_now();
        const double t = emscripten_get_now();
        const float dt = (float)std::min(t - last, 100.0); last = t;
        const float target = (float)k(K2_RIGHT) - (float)k(K2_LEFT);
        const bool out = target != 0 && (steer == 0 || (target > 0) == (steer > 0));
        const float step = std::min(dt / (out ? 150.0f : 100.0f), 2.0f);
        steer = steer < target ? std::min(steer + step, target) : std::max(steer - step, target);
        p.lx = (u16)std::clamp((int)std::floor(128 + steer * 128), 0, 255);
    }
    const double now = input_time();
    for (const auto& e : script())
        if (e.port == 1 && now >= e.t && now < e.t + e.dur) {
            (e.word == 1 ? p.digital1 : p.digital2) |= e.bit;
            if (e.idx >= 0) p.pressure[e.idx] = 255;
        }
    return p;
}
PadState pad_state(int port) { return port == 1 ? pad_state_second() : pad_state_first(); }
int pad_count() { return pad2_enabled() ? 2 : 1; }
u32 debug_keys() { return 0; }
void pad_rumble(float large, float small) {   // hle_rumble.cpp physics -> the page's vibrationActuator (web_listen_pads)
    static std::atomic<u32> seq{0};
    const u32 l = (u32)std::clamp((int)std::lround(large * 255), 0, 255), s = (u32)std::clamp((int)std::lround(small * 255), 0, 255);
    g_rumble.store(l | s << 8 | (seq.fetch_add(1, std::memory_order_relaxed) & 0xFFFF) << 16, std::memory_order_relaxed);
}
const char* const WHEEL_BUTTON_KEYS[WHEEL_BUTTONS] = {};
WheelInput wheel_input() { return {}; }
void wheel_forces(const WheelForces&) {}
void wheel_lock_deg(int) {}
bool wheel_constant_ratio() { return false; }
bool wheel_ffb() { return false; }
bool quit_requested() { return false; }
void request_quit() {}
bool audio_push(const float* stereo, u32 frames) {
    // single producer (the HLE 'audio out' thread); the 250 ms cap matches host_sdl.cpp
    const u32 wr = g_audio.wr.load(std::memory_order_relaxed), rd = g_audio.rd.load(std::memory_order_acquire);
    if (wr - rd + frames > 12000) return false;
    for (u32 i = 0; i < frames; i++) {
        const u32 j = ((wr + i) & (RING_FRAMES - 1)) * 2;
        g_audio.data[j] = stereo[i * 2];
        g_audio.data[j + 1] = stereo[i * 2 + 1];
    }
    g_audio.wr.store(wr + frames, std::memory_order_release);
    return true;
}
int audio_queued_ms() { return (int)((g_audio.wr.load(std::memory_order_relaxed) - g_audio.rd.load(std::memory_order_relaxed)) / 48); }
void present(u32, u32, u32, u32) {}
// the drawable follows the internal resolution (F1CE_SCALE=1920x1080 or 1.5: the game's 720p targets rendered at
// 1080p; 576p/480p keep their smaller 16:9 backing buffer instead of wasting a 1280x720 OffscreenCanvas on mobile)
int drawable_w() {
    u8 id = 2, aspect = 2;
    rsx::video_mode(&id, &aspect);
    if (id == 5) return aspect == 1 ? 768 : 1024;
    if (id == 4) return aspect == 1 ? 640 : 854;
    return (int)std::lround(1280 * rsx::res_scale_x());
}
int drawable_h() {
    u8 id = 2, aspect = 2;
    rsx::video_mode(&id, &aspect);
    if (id == 5) return 576;
    if (id == 4) return 480;
    return (int)std::lround(720 * rsx::res_scale_y());
}
bool gl_begin() {
    g_ctx = (EMSCRIPTEN_WEBGL_CONTEXT_HANDLE)web_gl_create(drawable_w(), drawable_h());
    if (g_ctx <= 0 || emscripten_webgl_make_context_current(g_ctx) != EMSCRIPTEN_RESULT_SUCCESS) {
        LOG_E("WebGL2 context on the RSX thread failed (%d)", (int)g_ctx);
        return false;
    }
    LOG_W("WebGL2 context %d current on the RSX thread, %dx%d", (int)g_ctx, drawable_w(), drawable_h());
    return true;
}
bool gl_context_lost() {
    return g_ctx > 0 && emscripten_is_webgl_context_lost(g_ctx);
}
void gl_swap() {
    ::tt_probe_sample(time_usec());   // F1CE_TT_LOG (tt_probe.cpp): this build has no overlay.cpp, which is SDL only
    // swaps per second and the cost of handing a frame to the page, to compare with the page's own fps counter
    static u32 n = 0;
    static double t0 = emscripten_get_now(), busy = 0;
    const double a = emscripten_get_now();
    // boot turbo's fast phase (6x vblanks, hle_frontend.cpp): at most 30 hand-offs per second; the frame not handed
    // off is drawn over by the next (every flip draws the whole picture)
    static double last = 0;
    if (frontend_turbo_fast() && a - last < 33.0) return;
    last = a;
    web_gl_present();
    busy += emscripten_get_now() - a;
    n++;
    if (a - t0 >= 5000) {
        LOG_I("web present: %.1f swaps/s, %.2f ms per hand-off", n * 1000.0 / (a - t0), busy / n);
        n = 0; busy = 0; t0 = a;
    }
}
void gl_drawable_size(int* w, int* h) { *w = drawable_w(); *h = drawable_h(); }
}  // namespace host

// Broadcast OSD drawn by rsx_gl.cpp overlay_pass: FPS pill, on-track MFD (pit tyre card, TC/ABS toast), steward banner
// and short notes. overlay_pass texelFetches the image pixel for pixel over the window, so the image is win_w x win_h.
// It is only re-rasterized (and its serial bumped, i.e. re-uploaded) when what it shows changes; with nothing shown
// frame() returns false and the pass costs nothing.
namespace {
struct Glyph { char c; u8 col[5]; };   // 5x7, column-major, bit 0 = top row
constexpr Glyph kFont[] = {
    {'0', {0x3E, 0x51, 0x49, 0x45, 0x3E}}, {'1', {0x00, 0x42, 0x7F, 0x40, 0x00}}, {'2', {0x42, 0x61, 0x51, 0x49, 0x46}},
    {'3', {0x21, 0x41, 0x45, 0x4B, 0x31}}, {'4', {0x18, 0x14, 0x12, 0x7F, 0x10}}, {'5', {0x27, 0x45, 0x45, 0x45, 0x39}},
    {'6', {0x3C, 0x4A, 0x49, 0x49, 0x30}}, {'7', {0x01, 0x71, 0x09, 0x05, 0x03}}, {'8', {0x36, 0x49, 0x49, 0x49, 0x36}},
    {'9', {0x06, 0x49, 0x49, 0x29, 0x1E}}, {'A', {0x7E, 0x11, 0x11, 0x11, 0x7E}}, {'B', {0x7F, 0x49, 0x49, 0x49, 0x36}},
    {'C', {0x3E, 0x41, 0x41, 0x41, 0x22}}, {'D', {0x7F, 0x41, 0x41, 0x22, 0x1C}}, {'E', {0x7F, 0x49, 0x49, 0x49, 0x41}},
    {'F', {0x7F, 0x09, 0x09, 0x09, 0x01}}, {'G', {0x3E, 0x41, 0x49, 0x49, 0x7A}}, {'H', {0x7F, 0x08, 0x08, 0x08, 0x7F}},
    {'I', {0x00, 0x41, 0x7F, 0x41, 0x00}}, {'J', {0x20, 0x40, 0x41, 0x3F, 0x01}}, {'K', {0x7F, 0x08, 0x14, 0x22, 0x41}},
    {'L', {0x7F, 0x40, 0x40, 0x40, 0x40}}, {'M', {0x7F, 0x02, 0x0C, 0x02, 0x7F}}, {'N', {0x7F, 0x04, 0x08, 0x10, 0x7F}},
    {'O', {0x3E, 0x41, 0x41, 0x41, 0x3E}}, {'P', {0x7F, 0x09, 0x09, 0x09, 0x06}}, {'Q', {0x3E, 0x41, 0x51, 0x21, 0x5E}},
    {'R', {0x7F, 0x09, 0x19, 0x29, 0x46}}, {'S', {0x46, 0x49, 0x49, 0x49, 0x31}}, {'T', {0x01, 0x01, 0x7F, 0x01, 0x01}},
    {'U', {0x3F, 0x40, 0x40, 0x40, 0x3F}}, {'V', {0x1F, 0x20, 0x40, 0x20, 0x1F}}, {'W', {0x3F, 0x40, 0x38, 0x40, 0x3F}},
    {'X', {0x63, 0x14, 0x08, 0x14, 0x63}}, {'Y', {0x07, 0x08, 0x70, 0x08, 0x07}}, {'Z', {0x61, 0x51, 0x49, 0x45, 0x43}},
    {':', {0x00, 0x36, 0x36, 0x00, 0x00}}, {'.', {0x00, 0x60, 0x60, 0x00, 0x00}}, {'-', {0x08, 0x08, 0x08, 0x08, 0x08}},
    {'(', {0x00, 0x1C, 0x22, 0x41, 0x00}}, {')', {0x00, 0x41, 0x22, 0x1C, 0x00}}, {'%', {0x23, 0x13, 0x08, 0x64, 0x62}},
    {'/', {0x20, 0x10, 0x08, 0x04, 0x02}}, {'+', {0x08, 0x08, 0x3E, 0x08, 0x08}}, {'!', {0x00, 0x00, 0x5F, 0x00, 0x00}},
    {',', {0x00, 0x50, 0x30, 0x00, 0x00}}, {'=', {0x14, 0x14, 0x14, 0x14, 0x14}}, {'<', {0x08, 0x14, 0x22, 0x41, 0x00}},
    {'>', {0x00, 0x41, 0x22, 0x14, 0x08}}, {'#', {0x14, 0x7F, 0x14, 0x7F, 0x14}}, {'\'', {0x00, 0x05, 0x03, 0x00, 0x00}},
    {'?', {0x02, 0x01, 0x51, 0x09, 0x06}},
};
const u8* glyph(char c) {
    if (c >= 'a' && c <= 'z') c = (char)(c - 32);
    for (const Glyph& g : kFont) if (g.c == c) return g.col;
    return kFont[sizeof(kFont) / sizeof(kFont[0]) - 1].col;   // '?'
}
constexpr u32 rgba(u32 r, u32 g, u32 b, u32 a = 255) {   // premultiplied, bytes R G B A
    return (r * a / 255) | (g * a / 255) << 8 | (b * a / 255) << 16 | a << 24;
}
constexpr u32 C_PANEL = rgba(12, 14, 19, 215), C_ACCENT = rgba(0xE1, 0x06, 0x00), C_WHITE = rgba(245, 246, 248),
              C_DIM = rgba(150, 156, 168), C_SOFT = rgba(0xE8, 0x2A, 0x2A), C_INTER = rgba(0x2E, 0xC4, 0x4B),
              C_WET = rgba(0x2D, 0x8C, 0xF0), C_SILVER = rgba(180, 186, 196), C_GREEN = rgba(0x3B, 0xD6, 0x5C),
              C_YELLOW = rgba(0xF5, 0xC8, 0x1E), C_ORANGE = rgba(0xF5, 0x83, 0x1E);
u32 compound_color(int code) {
    switch (code) { case 1: return C_WHITE; case 2: return C_SOFT; case 3: return C_INTER; case 4: return C_WET; }
    return C_SILVER;   // AUTO
}
u32 severity_color(overlay::PenaltySeverity s) {
    using S = overlay::PenaltySeverity;
    switch (s) {
        case S::Info: return C_WHITE;
        case S::Warning: case S::Serving: return C_YELLOW;
        case S::FinalWarning: return C_ORANGE;
        case S::Served: return C_GREEN;
        default: return C_SOFT;   // drive-through, black flag
    }
}
struct Rect { int x, y, w, h; };
struct Osd {
    std::mutex mtx;   // the setters run on any thread, frame() on the RSX thread
    overlay::MfdState mfd;
    overlay::PenaltyBanner pen;
    std::string note;
    u64 note_until = 0;
};
Osd g_osd;
std::atomic<bool> g_fps_on{false};
struct Canvas {
    std::vector<u32> px;
    u32 w = 0, h = 0;
    std::vector<Rect> drawn;   // what the last raster touched: the only pixels the next one clears
    std::string sig;
    u64 serial = 0;
    void fill(int x, int y, int rw, int rh, u32 c) {
        const int x0 = std::max(x, 0), y0 = std::max(y, 0), x1 = std::min(x + rw, (int)w), y1 = std::min(y + rh, (int)h);
        for (int j = y0; j < y1; j++) std::fill(px.begin() + (size_t)j * w + x0, px.begin() + (size_t)j * w + x1, c);
    }
    void panel(int x, int y, int rw, int rh, u32 c) { fill(x, y, rw, rh, c); drawn.push_back({x, y, rw, rh}); }
    static int text_w(const std::string& t, int sc) { return t.empty() ? 0 : (int)t.size() * 6 * sc - sc; }
    void text(int x, int y, const std::string& t, int sc, u32 c) {
        for (char ch : t) {
            const u8* g = glyph(ch);
            for (int cx = 0; cx < 5; cx++)
                for (int cy = 0; cy < 7; cy++)
                    if (g[cx] >> cy & 1) fill(x + cx * sc, y + cy * sc, sc, sc, c);
            x += 6 * sc;
        }
    }
};
Canvas g_canvas;
}  // namespace

namespace overlay {
bool frame(u32 win_w, u32 win_h, Image* out) {
    const u64 now = time_usec();
    const bool fps_on = g_fps_on.load(std::memory_order_relaxed);
    static u64 fps_t0 = 0;
    static u32 fps_n = 0;
    static int fps = -1;
    if (fps_on) {   // whole-second average of presented frames (this runs once per presented frame)
        if (!fps_t0) { fps_t0 = now; fps_n = 0; }
        fps_n++;
        if (now - fps_t0 >= 1000000) { fps = (int)std::lround(fps_n * 1e6 / (double)(now - fps_t0)); fps_t0 = now; fps_n = 0; }
    } else { fps_t0 = 0; fps = -1; }
    MfdState mfd;
    PenaltyBanner pen;
    std::string note;
    {
        std::lock_guard lk(g_osd.mtx);
        if (g_osd.mfd.visible) mfd = g_osd.mfd;
        if (g_osd.pen.active && (!g_osd.pen.expires_at_us || now < g_osd.pen.expires_at_us)) pen = g_osd.pen;
        if (!g_osd.note.empty() && now < g_osd.note_until) note = g_osd.note;
    }
    const bool card = mfd.visible && now < mfd.popup_until_us;
    const bool badge = mfd.visible && !card && mfd.tyre_code != 0;
    const bool aid = mfd.visible && !mfd.aid_tag.empty() && now < mfd.aid_until_us;
    if (!fps_on && !card && !badge && !aid && !pen.active && note.empty()) return false;

    Canvas& cv = g_canvas;
    std::string sig = std::to_string(win_w) + 'x' + std::to_string(win_h) + '|';
    if (fps_on) sig += "F" + std::to_string(fps) + '|';
    if (card) sig += "C" + std::to_string(mfd.tyre_code) + mfd.tyre_label + '/' + mfd.note + '|';
    if (badge) sig += "B" + std::to_string(mfd.tyre_code) + mfd.tyre_label + '|';
    if (aid) sig += "A" + mfd.aid_tag + '/' + mfd.aid_val + (mfd.aid_green ? "g|" : "w|");
    if (pen.active) sig += "P" + std::to_string((int)pen.severity) + pen.title + '/' + pen.subtitle + '|';
    if (!note.empty()) sig += "N" + note;
    if (sig != cv.sig || cv.w != win_w || cv.h != win_h) {
        if (cv.w != win_w || cv.h != win_h) {
            cv.w = win_w; cv.h = win_h;
            cv.px.assign((size_t)win_w * win_h, 0);
        } else {
            for (const Rect& r : cv.drawn) cv.fill(r.x, r.y, r.w, r.h, 0);
        }
        cv.drawn.clear();
        cv.sig = std::move(sig);
        const int u = std::max(2, (int)win_h / 360), big = u + 1, pad = 3 * u, lh = 7 * u;   // 1080p: 3x / 4x text
        if (fps_on) {   // top-left pill (the page's #ov-btn sits top-right)
            const std::string v = fps < 0 ? "--" : std::to_string(fps);
            const int w = Canvas::text_w("FPS " + v, u) + 2 * pad + u;
            cv.panel(12, 12, w, lh + 2 * pad, C_PANEL);
            cv.fill(12, 12, u, lh + 2 * pad, C_ACCENT);
            cv.text(12 + pad + u, 12 + pad, "FPS", u, C_DIM);
            cv.text(12 + pad + u + Canvas::text_w("FPS ", u), 12 + pad, v, u, fps >= 55 ? C_GREEN : fps >= 30 ? C_WHITE : C_SOFT);
        }
        const int mx = 16, my = (int)win_h * 58 / 100;   // MFD column, left edge below the game's timing tower
        int y = my;
        if (card) {
            const std::string head = "PIT TYRE";
            const int w = std::max({Canvas::text_w(head, u), Canvas::text_w(mfd.tyre_label, big * 2 - u),
                                    Canvas::text_w(mfd.note, u)}) + 2 * pad + 2 * u;
            const int h = pad + lh + pad + 7 * (big * 2 - u) + pad + (mfd.note.empty() ? 0 : lh + pad);
            cv.panel(mx, y, w, h, C_PANEL);
            cv.fill(mx, y, 2 * u, h, C_ACCENT);
            int ty = y + pad;
            cv.text(mx + 2 * u + pad, ty, head, u, C_DIM); ty += lh + pad;
            cv.text(mx + 2 * u + pad, ty, mfd.tyre_label, big * 2 - u, compound_color(mfd.tyre_code)); ty += 7 * (big * 2 - u) + pad;
            if (!mfd.note.empty()) cv.text(mx + 2 * u + pad, ty, mfd.note, u, C_WHITE);
            y += h + 2 * u;
        } else if (badge) {
            const int w = Canvas::text_w("PIT " + mfd.tyre_label, u) + 2 * pad + 2 * u;
            cv.panel(mx, y, w, lh + 2 * pad, C_PANEL);
            cv.fill(mx, y, 2 * u, lh + 2 * pad, compound_color(mfd.tyre_code));
            cv.text(mx + 2 * u + pad, y + pad, "PIT", u, C_DIM);
            cv.text(mx + 2 * u + pad + Canvas::text_w("PIT ", u), y + pad, mfd.tyre_label, u, compound_color(mfd.tyre_code));
            y += lh + 2 * pad + 2 * u;
        }
        if (aid) {   // TC / ABS toast
            const int w = Canvas::text_w(mfd.aid_tag + "  " + mfd.aid_val, big) + 2 * pad + 2 * u;
            cv.panel(mx, y, w, 7 * big + 2 * pad, C_PANEL);
            cv.fill(mx, y, 2 * u, 7 * big + 2 * pad, C_ACCENT);
            cv.text(mx + 2 * u + pad, y + pad, mfd.aid_tag, big, C_DIM);
            cv.text(mx + 2 * u + pad + Canvas::text_w(mfd.aid_tag + "  ", big), y + pad, mfd.aid_val, big,
                    mfd.aid_green ? C_GREEN : C_WHITE);
        }
        int top = 12;
        if (pen.active) {   // FIA steward banner, top centre
            const u32 col = severity_color(pen.severity);
            const int w = std::max(Canvas::text_w(pen.title, big), Canvas::text_w(pen.subtitle, u)) + 4 * pad;
            const int h = u + pad + 7 * big + (pen.subtitle.empty() ? 0 : pad + lh) + pad;
            const int x = ((int)win_w - w) / 2;
            cv.panel(x, top, w, h, C_PANEL);
            cv.fill(x, top, w, u, col);
            cv.text(x + (w - Canvas::text_w(pen.title, big)) / 2, top + u + pad, pen.title, big, col);
            if (!pen.subtitle.empty())
                cv.text(x + (w - Canvas::text_w(pen.subtitle, u)) / 2, top + u + 2 * pad + 7 * big, pen.subtitle, u, C_WHITE);
            top += h + 2 * u;
        }
        if (!note.empty()) {
            const int w = Canvas::text_w(note, u) + 4 * pad, x = ((int)win_w - w) / 2;
            cv.panel(x, top, w, lh + 2 * pad, C_PANEL);
            cv.text(x + 2 * pad, top + pad, note, u, C_WHITE);
        }
        cv.serial++;
    }
    out->w = cv.w;
    out->h = cv.h;
    out->px = cv.px.data();
    out->serial = cv.serial;
    return true;
}
bool input_captured() { return false; }
void toggle_fps() { g_fps_on.store(!g_fps_on.load(std::memory_order_relaxed), std::memory_order_relaxed); }
void toggle_laptimes() {}
void show_note(const std::string& text, u64 duration_us) {
    std::lock_guard lk(g_osd.mtx);
    g_osd.note = text;
    g_osd.note_until = time_usec() + duration_us;
}
void set_penalty_banner(const PenaltyBanner& b) { std::lock_guard lk(g_osd.mtx); g_osd.pen = b; }
void set_mfd_state(const MfdState& s) { std::lock_guard lk(g_osd.mtx); g_osd.mfd = s; }
void set_replay_bar(const ReplayBar&) {}
ReplayBarInput take_replay_input() { return {}; }
int save_list(SaveMode, const std::vector<SaveEntry>&, int) { return UNAVAILABLE; }
bool message(const std::string&) { return false; }
}  // namespace overlay
