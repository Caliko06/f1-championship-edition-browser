// Shared host-side services for the LV2 kernel emulation and HLE modules.
#pragma once
#include "ppu_runtime.h"

#ifdef __EMSCRIPTEN__
#include "wasm_compat.h"  // wasm: no x86intrin
#else
#include <x86intrin.h>
#endif

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// Held only around 128-byte copies, about 1.5 million times per second: much cheaper than a mutex. It yields after a
// while because the holder may be preempted when threads outnumber cores.
struct SpinLock {
    std::atomic<bool> held{false};
    void lock() {
        while (held.exchange(true, std::memory_order_acquire))
            for (u32 n = 0; held.load(std::memory_order_relaxed); n++) {
                _mm_pause();
                if (n >= 256) { std::this_thread::yield(); n = 0; }
            }
    }
    void unlock() { held.store(false, std::memory_order_release); }
};
SpinLock& atomic_lock(u32 ea);   // per-line reservation lock (core.cpp)

// ------------------------------------------------------------------ error codes
enum : s32 {
    CELL_OK = 0,
    CELL_EAGAIN = (s32)0x80010001,
    CELL_EINVAL = (s32)0x80010002,
    CELL_ENOSYS = (s32)0x80010003,
    CELL_ENOMEM = (s32)0x80010004,
    CELL_ESRCH = (s32)0x80010005,
    CELL_ENOENT = (s32)0x80010006,
    CELL_EDEADLK = (s32)0x80010008,
    CELL_EPERM = (s32)0x80010009,
    CELL_EBUSY = (s32)0x8001000A,
    CELL_ETIMEDOUT = (s32)0x8001000B,
    CELL_EFAULT = (s32)0x8001000D,
    CELL_ESTAT = (s32)0x8001000F,
    CELL_EBADF = (s32)0x8001002A,
    CELL_ECANCELED = (s32)0x8001000C,
    CELL_EEXIST = (s32)0x80010014,
    CELL_EISDIR = (s32)0x80010012,
    CELL_ENOTDIR = (s32)0x80010013,
};

// ------------------------------------------------------------------ logging
enum class LogLevel { trace, info, warn, error };
void log_msg(LogLevel lv, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
#define LOG_T(...) log_msg(LogLevel::trace, __VA_ARGS__)
#define LOG_I(...) log_msg(LogLevel::info, __VA_ARGS__)
#define LOG_W(...) log_msg(LogLevel::warn, __VA_ARGS__)
#define LOG_E(...) log_msg(LogLevel::error, __VA_ARGS__)
extern bool g_log_trace;
[[noreturn]] void fatal(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
// HOST_GUARD (ppu_runtime.h) checks the address of a single store. A bulk host copy into guest memory (SPU DMA put,
// SPURS queue, HLE buffers) can instead start inside guest memory and run past its end into the host's part of linear
// memory, which no per-store check sees: guest_write_ok (core.cpp) checks the whole range at those sites, refuses the
// copy, and in the diagnostic build (F1CE_HOST_GUARD) makes it fatal.
bool guest_write_ok(u32 ea, u32 size, const char* what);
// the allocator state before a guest thread is created (pthread_create aborts if it cannot get the thread block);
// compiled in every wasm build, printed only with F1CE_ALLOC_LOG=1
void host_alloc_report_opt(const char* what);
#define HOST_ALLOC_REPORT_OPT(what) host_alloc_report_opt(what)
s32 rsx_refs_behind();   // hle_gcm.cpp: how far the PPU is ahead of the RSX (reference steps)
void rsx_ref_wait();     // hle_gcm.cpp: wait for the RSX to move its reference (or 1 ms)
extern std::atomic<bool> g_rsx_starting;   // rsx.cpp: the renderer runs its start-up phase on the RSX thread (OpenGL shaders)

// Lock-free tracker of SPURS dynamic geometry output ring EA spans (recorded by geom_op0.cpp:ring_alloc).
// Allows RSX to stream transient per-frame ring vertices/indices without creating tens of thousands of persistent VBOs/IBOs.
namespace geom {
struct RingSpan { std::atomic<u32> lo{~0u}, hi{0}; };
inline RingSpan g_ring_spans[4];
inline void note_ring_range(u32 wp, u32 end) {
    if (!wp || wp >= end) return;
    for (auto& s : g_ring_spans) {
        u32 h = s.hi.load(std::memory_order_relaxed);
        if (h == 0 && s.hi.compare_exchange_strong(h, end, std::memory_order_relaxed)) h = end;
        if (h == end) {
            for (u32 l = s.lo.load(std::memory_order_relaxed); wp < l && !s.lo.compare_exchange_weak(l, wp, std::memory_order_relaxed);) {}
            return;
        }
    }
}
inline bool is_dynamic_ring_ea(u32 ea) {
    for (const auto& s : g_ring_spans) {
        const u32 hi = s.hi.load(std::memory_order_relaxed);
        if (hi && ea >= s.lo.load(std::memory_order_relaxed) && ea < hi) return true;
    }
    return false;
}
}

// ------------------------------------------------------------------ memory
namespace mem {
constexpr u32 STACK_BASE = 0x12000000;  // PPU thread stacks: right above ELF data (peak measured use: 6.6 MiB)
constexpr u32 STACK_SIZE = 0x01000000;  // 16 MiB
constexpr u32 MAIN_HEAP = 0x13000000;   // runtime-owned guest structures (HLE heap, peak <4 MiB)
constexpr u32 MAIN_HEAP_SIZE = 0x02000000;  // 32 MiB
constexpr u32 USER_BASE = 0x15000000;   // sys_memory_allocate / mmapper (peak measured use: 186 MiB)
constexpr u32 USER_SIZE = 0x0E000000;   // 224 MiB
// wasm linear memory is this window (identity map, ppu_runtime.h gmem), host data/heap from HOST_BASE to HOST_END
// (CMakeLists.txt -sGLOBAL_BASE / -sINITIAL_MEMORY). The PS3's own numbers (RSX local 0xC0000000, stacks 0xD0000000)
// would need a 4 GiB buffer, which mobile browsers refuse; the game reads all four bases at run time
// (cellGcmGetConfiguration, sys_ppu_thread_create, sys_memory_allocate, HLE), and zero generated PPU instructions
// hardcode region top nibbles (the 0xF0000000 checks in generated code are car+0x68>>28 pits-state enum bits).
constexpr u32 RSX_LOCAL = 0x23000000;   // RSX local memory (256 MiB)
constexpr u32 RSX_LOCAL_SIZE = 0x10000000;
constexpr u32 HOST_BASE = 0x33000000;   // wasm: -sGLOBAL_BASE (816 MiB)
constexpr u32 HOST_END = 0x4B000000;    // wasm: -sINITIAL_MEMORY (1200 MiB = 1.17 GiB; -592 MiB vs 1.75 GiB, below iOS 26 Jetsam)

// whether [addr, addr+size) lies in the committed guest ranges (mem::init); for diagnostics that follow untrusted pointers
inline bool readable(u32 addr, u32 size) {
    u64 a = addr, e = a + size;
    auto in = [&](u64 b, u64 n) { return a >= b && e <= b + n; };
    return in(0x00010000, 0x10000000 - 0x10000) || in(0x10000000, 0x02000000) || in(MAIN_HEAP, MAIN_HEAP_SIZE) ||
           in(USER_BASE, USER_SIZE) || in(RSX_LOCAL, RSX_LOCAL_SIZE) || in(STACK_BASE, STACK_SIZE);
}
// Whether [addr, addr+size) is fully inside the guest's memory, adjacent guest ranges merged. The host's own data (static
// data, heap, thread stacks of the host runtime) lives right above the guest's ranges, in the same wasm linear memory:
// a guest write that leaves guest memory does not fault here as it would on hardware, it silently overwrites the host
// (2026-12-02: a race-weekend run aborted in pthread_create because its 4 MB thread block could not be allocated any
// more). Every path that writes guest memory from guest-controlled addresses must ask this first.
inline bool writable(u32 addr, u32 size) {
    const u64 a = addr, e = a + (u64)size;
    // ELF image, main memory, data segment, PPU stacks, HLE heap, game memory (sys_memory_allocate), RSX local memory
    return a >= 0x00010000ull && e <= (u64)RSX_LOCAL + RSX_LOCAL_SIZE;
}
static_assert(STACK_BASE == 0x12000000 && STACK_BASE + STACK_SIZE == MAIN_HEAP && MAIN_HEAP + MAIN_HEAP_SIZE == USER_BASE &&
              USER_BASE + USER_SIZE == RSX_LOCAL && RSX_LOCAL + RSX_LOCAL_SIZE == HOST_BASE,
              "writable() assumes the guest ranges are contiguous from 0x10000 up to the host");

void init();
u32 alloc(u32 size, u32 align = 16);           // HLE heap
u32 user_alloc(u32 size, u32 align = 0x10000);  // game memory (sys_memory_allocate)
void user_free(u32 addr);
u32 user_available();
u32 stack_alloc(u32 size);
void stack_free(u32 addr);
}  // namespace mem

// ------------------------------------------------------------------ guest strings
std::string gstr(u32 ea, size_t max = 4096);
void gstr_write(u32 ea, const std::string& s, size_t max);

using HleFnPtr = void (*)(PPUContext&);

// ------------------------------------------------------------------ threads
struct PPUThread {
    PPUContext ctx{};
    u32 id = 0;
    u32 stack_addr = 0, stack_size = 0;
    s32 priority = 1000;
    std::string name;
    std::thread host;
    std::atomic<bool> finished{false};
    u64 exit_status = 0;
    bool joinable = true;
    std::atomic<const char*> in_hle{nullptr};   // name of the HLE function/syscall being executed
    std::mutex m;
    std::condition_variable cv;
};
extern thread_local PPUThread* t_self;
// the main thread's last sys_timer_usleep calls (F1CE_PROFILE only; lv2.cpp)
struct MainSleep { u64 t; u32 lr, req, took; };
extern MainSleep g_main_sleeps[256];
extern std::atomic<u64> g_main_sleep_pos;
// the main thread's wait time by kind (0 job lists, 1 SPURS event flags, 2 RSX reference), per frame on the pacing line
struct MainWaits {
    std::atomic<u64> us[3]{}, n[3]{}, woken{0}, timeouts{0};
    void add(int k, u64 t) { us[k].fetch_add(t, std::memory_order_relaxed); n[k].fetch_add(1, std::memory_order_relaxed); }
};
extern MainWaits g_main_waits;
bool on_main_thread();   // core.cpp
PPUThread* thread_create(u32 entry_opd, u64 arg, s32 prio, u32 stack_size, bool joinable, const std::string& name,
                         u32* out_id);
PPUThread* thread_find(u32 id);
void thread_start(PPUThread* t);
[[noreturn]] void thread_exit(PPUContext& c, u64 status);
[[noreturn]] void process_exit(int code);   // flushes the logs and leaves at once (no static destructors)
void run_main_thread(u32 entry_opd, u32 stack_size, s32 prio, const std::vector<std::string>& args);
// loader.cpp: starts f1ce / f1ce_online (next to this executable) on the game folder, for sys_game_process_exitspawn
bool spawn_sibling(const char* stem, const std::string& game, const std::vector<std::string>& guest_args);

// Thrown to unwind a guest thread's host stack on sys_ppu_thread_exit.
struct ThreadExit { u64 status; };

// Calls a guest function through its OPD descriptor on the current thread's context.
u64 guest_call(PPUContext& c, u32 opd, std::initializer_list<u64> args);

// Exposes a host function to guest code: returns the guest address of an OPD descriptor
// whose entry point dispatches to fn when called indirectly.
u32 host_func_opd(HleFnPtr fn);

// Runs body on a new host thread that owns a guest context (stack + TLS), for
// interrupt-like callbacks (vblank/flip handlers, SPURS event threads...).
PPUThread* thread_create_host(const std::string& name, std::function<void(PPUContext&)> body);

// ------------------------------------------------------------------ IDs
template <typename T>
class IdMap {
public:
    u32 add(std::shared_ptr<T> obj) {
        std::lock_guard lk(m_);
        u32 id = next_++;
        objs_[id] = std::move(obj);
        return id;
    }
    std::shared_ptr<T> get(u32 id) {
        std::lock_guard lk(m_);
        auto it = objs_.find(id);
        return it == objs_.end() ? nullptr : it->second;
    }
    bool remove(u32 id) {
        std::lock_guard lk(m_);
        return objs_.erase(id) != 0;
    }
    explicit IdMap(u32 base) : next_(base) {}

private:
    std::mutex m_;
    u32 next_;
    std::unordered_map<u32, std::shared_ptr<T>> objs_;
};

// ------------------------------------------------------------------ events (used by LV2 and HLE)
struct EventQueue;
std::shared_ptr<EventQueue> event_queue_get(u32 id);
s32 event_queue_push(u32 queue_id, u64 source, u64 d1, u64 d2, u64 d3);
u32 event_queue_create_host(u64 key, u32 size);

// ------------------------------------------------------------------ filesystem
// UTF-8 std::string from a path (C++20 u8string() returns std::u8string).
#define PATH_STR(p) ([](const auto& _p) { auto _s = _p.u8string(); return std::string(_s.begin(), _s.end()); }(p))
std::string fs_host_path(const std::string& guest_path);
FILE* fopen_u8(const std::string& path, const char* mode);   // fopen of a UTF-8 path (plain fopen is ANSI on Windows)
extern std::string g_game_dir;   // .../PS3_GAME
extern std::string g_data_dir;   // writable emulated dev_hdd0 etc.

// ------------------------------------------------------------------ HLE registration
using HleFn = void (*)(PPUContext&);
struct HleRegistrar {
    HleRegistrar(const char* name, HleFn fn);
};
#define HLE_FUNC(name)                                         \
    static void hle_##name(PPUContext& c);                     \
    static HleRegistrar hle_reg_##name(#name, hle_##name);     \
    static void hle_##name(PPUContext& c)

// argument / return helpers
#define ARG(n) (c.r[3 + (n)])
#define RET(v) do { c.r[3] = (u64)(s64)(v); return; } while (0)

// time
u64 time_usec();          // monotonic microseconds since start
// Clock of the per-draw timers: TSC ticks in microseconds (time_usec costs ~40 ns, 6% of the render thread at some 15
// reads per draw). Its origin is not time_usec's: only differences of two prof_usec values mean anything.
extern const u64 g_tsc_scale;   // microseconds per tick, 32.32 fixed point
FORCE_INLINE u64 prof_usec() { return (u64)(((unsigned __int128)__rdtsc() * g_tsc_scale) >> 32); }
// In wasm a clock read is a call into JavaScript, not an instruction: hot paths time only what a log will show.
inline bool timing_stats() {
    static const bool on = getenv("F1CE_PROF") != nullptr || getenv("F1CE_LOG_CONSOLE") != nullptr;
    return on;
}
void sleep_usec(u64 us);
void sleep_until_precise(u64 t);   // core.cpp: until time_usec() == t, without the ~2 ms overshoot of sleep_for
void raise_thread_priority(bool highest = false);   // core.cpp: threads on the frame's critical path (F1CE_PRIO=0: off)
void lower_thread_priority(int nice);               // core.cpp: background threads, Linux only (F1CE_PRIO=0: off)
u64 process_cpu_usec();   // user + kernel time of all threads
std::string process_mem_report();   // core.cpp: resident / committed RAM, guest share, GPU memory (the "mem:" line)
// Wait of a polling thread with nothing to do: short waits (they spin, for latency) until it has been idle for 3 ms, then
// a real sleep. Under load the idle spells are shorter, so the 1 ms of latency only applies in menus and pauses.
inline void idle_wait(u64& idle_since, u64 short_us) {
    u64 now = time_usec();
    if (!idle_since) idle_since = now;
    sleep_usec(now - idle_since > 3000 ? 1000 : short_us);
}
