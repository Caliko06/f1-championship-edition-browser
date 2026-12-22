// PS3 path mapping and file I/O on the host file system.
#include "lv2_fs.h"

#ifdef F1CE_BROWSER_DATA
#include "../wasm/data_index.h"
#include "../wasm/data_range.h"
#include <unordered_set>
#include <condition_variable>
#include <thread>
#endif

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

namespace stdfs = std::filesystem;

void frontend_file_opened(const std::string& path);   // hle_frontend.cpp: the track file's open ends the race start fast clock

namespace {
enum : s32 {
    O_WRONLY = 1, O_RDWR = 2, O_ACCMODE = 3, O_CREAT = 0x40, O_EXCL = 0x80, O_TRUNC = 0x200, O_APPEND = 0x400,
};
#ifdef F1CE_BROWSER_DATA
constexpr s32 CELL_EIO = static_cast<s32>(0x8001002b);
#endif

struct File {
    FILE* f = nullptr;
    std::string path;
    u64 vpos = 0;
#ifdef F1CE_BROWSER_DATA
    const wasm_data::Entry* disc = nullptr;
    u32 lazy = 0;   // 1 + lazy bank id: reads return the placeholder (lazy_read)
#endif
};
struct Dir {
    std::vector<std::pair<std::string, bool>> entries;   // name, is_dir
    size_t pos = 0;
};
std::mutex g_fs_mutex;
std::unordered_map<u32, File> g_files;
std::unordered_map<u32, Dir> g_dirs;
u32 g_next_fd = 3;

// Case-insensitive lookup of each path component (the game was authored for a case-insensitive FS).
stdfs::path resolve_case(const stdfs::path& p) {
    if (stdfs::exists(p)) return p;
    stdfs::path cur = p.root_path();
    for (const auto& part : p.relative_path()) {
        stdfs::path next = cur / part;
        if (!stdfs::exists(next) && stdfs::is_directory(cur)) {
            std::string want = PATH_STR(part);
            for (auto& ch : want) ch = (char)tolower((unsigned char)ch);
            for (const auto& e : stdfs::directory_iterator(cur)) {
                std::string n = PATH_STR(e.path().filename());
                for (auto& ch : n) ch = (char)tolower((unsigned char)ch);
                if (n == want) { next = e.path(); break; }
            }
        }
        cur = next;
    }
    return cur;
}

void write_stat(u32 out, bool dir, u64 size) {
    st32(out + 0, dir ? (0040000 | 0777) : (0100000 | 0666));
    st32(out + 4, 0);
    st32(out + 8, 0);
    u64 t = 1199145600;   // 2008-01-01
    st64(out + 12, t);
    st64(out + 20, t);
    st64(out + 28, t);
    st64(out + 36, size);
    st64(out + 44, 0x10000);
}

#ifdef F1CE_BROWSER_DATA
std::mutex g_prefetch_wave_mutex;
std::unordered_set<std::string> g_prefetch_waves;

bool claim_prefetch_wave(const std::string& key) {
    std::lock_guard lk(g_prefetch_wave_mutex);
    return g_prefetch_waves.insert(key).second;
}

void prefetch_entry_full(const wasm_data::Entry* e) {
    if (!e || e->is_dir() || !e->size) return;
    constexpr u64 kBlock = 1024 * 1024;
    constexpr u64 kChunk = 4 * kBlock;
    constexpr u64 kWhole = 8 * kBlock;
    if (e->size <= kWhole) {
        wasm_data::prefetch_hint(e->url, e->size, 0, e->size);
        return;
    }
    // Match wasm_data::read()'s canonical chunk grid (0..1M, 1M..4M, 4M..8M, ...).
    wasm_data::prefetch_hint(e->url, e->size, 0, std::min(e->size, kBlock));
    if (e->size > kBlock) wasm_data::prefetch_hint(e->url, e->size, kBlock, std::min(e->size, kChunk) - kBlock);
    for (u64 pos = kChunk; pos < e->size; pos += kChunk) {
        wasm_data::prefetch_hint(e->url, e->size, pos, std::min(kChunk, e->size - pos));
    }
}

void prefetch_entry_head(const wasm_data::Entry* e, u64 bytes) {
    if (!e || e->is_dir() || !e->size) return;
    constexpr u64 kBlock = 1024 * 1024;
    constexpr u64 kChunk = 4 * kBlock;
    const u64 limit = std::min(e->size, bytes);
    if (!limit) return;
    wasm_data::prefetch_hint(e->url, e->size, 0, std::min(limit, kBlock));
    if (limit > kBlock) wasm_data::prefetch_hint(e->url, e->size, kBlock, std::min(limit, kChunk) - kBlock);
    for (u64 pos = kChunk; pos < limit; pos += kChunk) {
        wasm_data::prefetch_hint(e->url, e->size, pos, std::min(kChunk, limit - pos));
    }
}

// Whole small files by name, a byte range on the 4 MiB grid, the 2006 grid's engine banks: the pieces waves are made of.
void prefetch_file(const std::string& guest, u64 max_size = 8 * 1024 * 1024) {
    const auto* e = wasm_data::lookup(fs_host_path(guest), g_game_dir);
    if (e && !e->is_dir() && e->size <= max_size) prefetch_entry_full(e);
}
void prefetch_grid(const wasm_data::Entry* e, u64 from, u64 to) {   // [from, to) on read()'s chunk grid, from >= 4 MiB
    constexpr u64 kChunk = 4 * 1024 * 1024;
    if (!e || e->is_dir()) return;
    for (u64 pos = from; pos < std::min(to, e->size); pos += kChunk)
        wasm_data::prefetch_hint(e->url, e->size, pos, std::min(kChunk, e->size - pos));
}
void prefetch_engines(bool wads = true) {   // the offline image opens only the 2006 grid's engines (13 dirs); the six classic cars on demand
    const auto* root = wasm_data::lookup(fs_host_path("/app_home/audio/grainengine"), g_game_dir);
    if (!root || !root->is_dir()) return;
    for (const char* side : {"_onboard", "_external"}) {   // the guest reads every onboard bank, then the externals
        for (const auto& [sub, is_dir] : root->children) {
            if (!is_dir || sub.size() < strlen(side) || sub.compare(sub.size() - strlen(side), strlen(side), side) != 0) continue;
            if (sub == "alfa158_onboard" || sub == "fw06_onboard" || sub == "fw18_onboard" ||
                sub == "ra272_onboard" || sub == "rs01_onboard" || sub == "t51_onboard")
                continue;
            const auto* dir_e = wasm_data::lookup(fs_host_path("/app_home/audio/grainengine/" + sub), g_game_dir);
            if (!dir_e || !dir_e->is_dir()) continue;
            for (const auto& [fn, fn_dir] : dir_e->children)
                if (!fn_dir && (wads || fn.size() < 4 || fn.compare(fn.size() - 4, 4, ".wad") != 0))
                    prefetch_file("/app_home/audio/grainengine/" + sub + "/" + fn);
        }
    }
}

std::atomic<bool> g_singlmov_pending{false};

// Engine banks off the boot's critical path. Before the title the guest reads the 2006 grid's 13 grainengine banks
// (18.2 MB of raw PCM) whole, in 8 KB reads, into one buffer per bank that keeps its address and its bytes until the race,
// where the SPU first DMAs from it (zero-fill bench 2026-12-17: SHA-256 13/13 title -> race, first SPU GET after the
// green light). Before the picture those reads return zeros and a 16-byte tag at kLazyTagAt instead of fetching; after
// it a thread fetches every bank, finds the one buffer that holds its tag and is otherwise still the untouched
// placeholder, and copies the real bytes in. A track open waits for that. F1CE_LAZY_BANKS=0 reads them at boot again.
constexpr u64 kLazyTagAt = 0x62000;
std::mutex g_lazy_mutex;
std::condition_variable g_lazy_cv;
std::vector<const wasm_data::Entry*> g_lazy_banks;   // by id; all guarded by g_lazy_mutex
u32 g_lazy_open = 0;                                 // lazy fds the guest has not closed yet
bool g_lazy_filling = false;

bool lazy_banks_on() {
    static const bool on = [] { const char* v = getenv("F1CE_LAZY_BANKS"); return !(v && atoi(v) == 0); }();
    return on && !g_online_image;
}
bool is_lazy_bank(const std::string& low) {
    if (low.rfind("/app_home/audio/grainengine/", 0) != 0 || low.size() < 4 || low.compare(low.size() - 4, 4, ".wad") != 0)
        return false;
    for (const char* classic : {"/alfa158_onboard/", "/fw06_onboard/", "/fw18_onboard/", "/ra272_onboard/", "/rs01_onboard/", "/t51_onboard/"})
        if (low.find(classic) != std::string::npos) return false;
    return true;
}
void lazy_tag(u32 id, u64 size, u8 out[16]) {
    memcpy(out, "F1CELAZY", 8);
    const u32 v[2] = {id, static_cast<u32>(size)};
    memcpy(out + 8, v, 8);
}
void lazy_read(u32 id, const wasm_data::Entry* e, u64 pos, u8* dst, u64 n) {
    memset(dst, 0, n);
    u8 tag[16];
    lazy_tag(id, e->size, tag);
    const u64 a = std::max(pos, kLazyTagAt), b = std::min(pos + n, kLazyTagAt + 16);
    if (a < b) memcpy(dst + (a - pos), tag + (a - kLazyTagAt), b - a);
}
bool all_zero(const u8* p, u64 n) {
    for (; n && (reinterpret_cast<uintptr_t>(p) & 7); --n) if (*p++) return false;
    for (; n >= 8; n -= 8, p += 8) { u64 w; memcpy(&w, p, 8); if (w) return false; }
    for (; n; --n) if (*p++) return false;
    return true;
}
void lazy_fill() {
    std::vector<const wasm_data::Entry*> banks;
    {
        std::unique_lock lk(g_lazy_mutex);
        g_lazy_cv.wait_for(lk, std::chrono::seconds(30), [] { return g_lazy_open == 0; });
        banks = g_lazy_banks;
    }
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::vector<u8>> raw(banks.size());
    u64 bytes = 0;
    for (size_t i = 0; i < banks.size(); i++) {
        raw[i].resize(banks[i]->size);
        if (wasm_data::read(banks[i]->url, banks[i]->size, 0, raw[i].data(), raw[i].size()) != (ssize_t)raw[i].size())
            raw[i].clear();
        bytes += raw[i].size();
    }
    const double fetch_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    // One pass over the guest's allocation window for every tag (the buffers are 4-aligned; 2026-12-17 bench: 13/13 found
    // between 0x30000000 and 0x40000000).
    const u64 mem = static_cast<u64>(__builtin_wasm_memory_size(0)) * 65536;
    const u32 lo = 0x30000000, hi = static_cast<u32>(std::min<u64>(0x40000000, mem));
    std::vector<std::vector<u32>> hits(banks.size());
    u32 magic;
    memcpy(&magic, "F1CE", 4);
    for (u32 a = lo; a + 16 <= hi; a += 4) {
        u32 w;
        memcpy(&w, gmem(a), 4);
        if (w != magic || memcmp(gmem(a), "F1CELAZY", 8) != 0) continue;
        u32 id;
        memcpy(&id, gmem(a + 8), 4);
        if (id < banks.size() && a >= kLazyTagAt) hits[id].push_back(a - static_cast<u32>(kLazyTagAt));
    }
    u32 filled = 0;
    for (size_t i = 0; i < banks.size(); i++) {
        u8 tag[16];
        lazy_tag(static_cast<u32>(i), banks[i]->size, tag);
        std::vector<u32> ok;
        for (u32 base : hits[i]) {
            const u64 n = banks[i]->size;
            if (base + n > hi || memcmp(gmem(base + static_cast<u32>(kLazyTagAt)), tag, 16) != 0) continue;
            if (all_zero(gmem(base), kLazyTagAt) && all_zero(gmem(base + static_cast<u32>(kLazyTagAt) + 16), n - kLazyTagAt - 16))
                ok.push_back(base);
        }
        if (ok.size() == 1 && !raw[i].empty()) {
            memcpy(gmem(ok[0]), raw[i].data(), raw[i].size());
            filled++;
        } else {
            LOG_W("fs: lazy bank %s not filled: %zu tagged buffers, %zu untouched, %s", banks[i]->url.c_str(), hits[i].size(),
                  ok.size(), raw[i].empty() ? "fetch failed" : "fetched");
        }
    }
    const double all_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    printf("[perf] lazy banks: %u/%zu filled, %.1f MB fetched in %.2f s, done %.2f s after the picture\n", filled,
           banks.size(), bytes / 1e6, fetch_s, all_s);
    std::lock_guard lk(g_lazy_mutex);
    g_lazy_filling = false;
    g_lazy_cv.notify_all();
}
}   // namespace (reopened below)
extern std::atomic<bool> g_boot_visible;   // hle_frontend.cpp: the page lifted its curtain
// hle_gcm.cpp vblank thread, once the first picture is up: the prefetches the boot deferred
// offline.wad's car-model region the boot wave left out (maybe_prefetch_wave): fetched once the picture is up, so the
// menus' idle link carries it instead of the first race load waiting for it (+10 s to drive at 20 Mbit/s without this)
std::atomic<const wasm_data::Entry*> g_cars_wad{nullptr};
u64 g_cars_from = 0, g_cars_to = 0;
void fs_boot_visible() {
    if (g_singlmov_pending.exchange(false, std::memory_order_acq_rel)) prefetch_file("/app_home/movies/720p/singlmov.bik");
    bool fill = false;
    {
        std::lock_guard lk(g_lazy_mutex);
        if (!g_lazy_banks.empty() && !g_lazy_filling) fill = g_lazy_filling = true;
    }
    if (fill) {
        prefetch_engines();
        std::thread(lazy_fill).detach();
    }
    if (const auto* cars = g_cars_wad.exchange(nullptr)) prefetch_grid(cars, g_cars_from, g_cars_to);
}
namespace {
void maybe_prefetch_wave(const std::string& path) {
    std::string low = path;
    for (char& ch : low) ch = (char)tolower((unsigned char)ch);
    constexpr u64 kWhole = 8 * 1024 * 1024;
    constexpr u64 kMiB = 1024 * 1024;

    // 0. Boot wave when offline.wad / online.wad opens. The IO worker fetches prefetches first in, first out (8 at a time),
    // so the wave is the guest's own read order up to the title screen (F1CE_IO_TRACE=1, 2026-12-05, 40 Mbit/s 60 ms):
    // offline.wad 0..4 MiB (4.0 s), the menu/crowds/common banks (4.1..13.2 s), offline.wad 4..28 MiB (15.7..17.8 s),
    // the 26 engine banks (19.9..22.1 s), offline.wad 28..36 MiB (22.1..22.6 s), frontend22_0.mp3 (23.0 s). Before, the
    // banks came in on demand behind 36 MiB of wad (the guest blocked 5.1 s on crowds.awb, 3.0 s on common.awb), the
    // engine wave started only at the first engine open (the link sat idle 15.7..18.0 s), and singlmov.bik (6 MB, first
    // read at the Single Player menu) took bandwidth from the title; it now starts when the title's music opens.
    // online.wad slice = the grid chunks ONLINE.BIN reads from boot to the Grand Prix lobby inside its first 56 MiB:
    // 0..12, 36..48 and 52..56 MiB (F1CE_IO_TRACE=1, 2026-12-05); ONLINE.BIN never reads frontend22_0.mp3 pre-lobby.
    if ((low.size() >= 11 && low.compare(low.size() - 11, 11, "offline.wad") == 0 && claim_prefetch_wave("boot:offline")) ||
        (low.size() >= 10 && low.compare(low.size() - 10, 10, "online.wad") == 0 && claim_prefetch_wave("boot:online"))) {
        const bool online = low.compare(low.size() - 10, 10, "online.wad") == 0;
        const auto* wad = wasm_data::lookup(fs_host_path(path), g_game_dir);
        if (!wad || wad->is_dir()) return;
        // S4 design C (tools/stage_unpacked_disc.py) stores every entry decoded, which moves the boot reads further
        // into the file: retail offline.wad = 382,099,456 B and online.wad = 238,279,936 B, unpacked ~854 MB and
        // ~627 MB. The size alone tells the two layouts apart, so the retail offsets below stay exactly as traced.
        const bool unpacked = wad->size > (online ? 400 : 600) * kMiB;
        if (online) {
            if (unpacked) {
                prefetch_entry_head(wad, 24 * kMiB);
                prefetch_grid(wad, 64 * kMiB, 108 * kMiB);
                prefetch_grid(wad, 112 * kMiB, 136 * kMiB);
                return;
            }
            prefetch_entry_head(wad, 12 * kMiB);
            for (u64 pos : {36 * kMiB, 40 * kMiB, 44 * kMiB, 52 * kMiB})   // whole 4 MiB grid chunks
                if (pos < wad->size) wasm_data::prefetch_hint(wad->url, wad->size, pos, std::min(4 * kMiB, wad->size - pos));
            return;
        }
        const u64 head = unpacked ? 8 * kMiB : 4 * kMiB, split = unpacked ? 80 * kMiB : 28 * kMiB,
                  end = unpacked ? 112 * kMiB : 36 * kMiB;
        prefetch_entry_head(wad, head);
        for (const char* f : {"f1_2006.dgd", "menu.awt", "menu.awb", "crowds.awt", "crowds.awb", "common.awt", "common.awb"})
            prefetch_file(std::string("/app_home/audio/") + f);
        // EBOOT defers the teams' car models (hle_frontend.cpp boot_car_models_hook): their region waits for the race
        // load / garage instead of taking the boot's link (first picture 31.0 -> 22.9 s at 20 Mbit/s 150 ms, 2 runs each)
        if (g_online_image) prefetch_grid(wad, head, split);
        else {
            prefetch_grid(wad, head, (unpacked ? 16 : 8) * kMiB);
            prefetch_grid(wad, (unpacked ? 68 : 24) * kMiB, split);
            g_cars_from = (unpacked ? 16 : 8) * kMiB;
            g_cars_to = (unpacked ? 68 : 24) * kMiB;
            g_cars_wad.store(wad);
            if (g_boot_visible.load(std::memory_order_acquire)) fs_boot_visible();
        }
        if (claim_prefetch_wave("grainengine")) prefetch_engines(!lazy_banks_on());
        prefetch_grid(wad, split, end);
        prefetch_file("/app_home/audio/frontend22_0.mp3");
        return;
    }
    // The title's music opens before the curtain lifts: singlmov.bik (6 MB, first read at the Single Player menu)
    // waits for the first picture (fs_boot_visible), so it no longer shares the link with the boot's last reads.
    if (!g_online_image && low == "/app_home/audio/frontend22_0.mp3" && claim_prefetch_wave("singlmov")) {
        g_singlmov_pending.store(true, std::memory_order_release);
        if (g_boot_visible.load(std::memory_order_acquire)) fs_boot_visible();
        return;
    }

    // 1. Sibling .awt -> .awb audio bank
    if (low.size() > 4 && low.compare(low.size() - 4, 4, ".awt") == 0) {
        std::string awb = path.substr(0, path.size() - 4) + ".awb";
        if (claim_prefetch_wave("file:" + low)) {
            const auto* e = wasm_data::lookup(fs_host_path(awb), g_game_dir);
            if (e && !e->is_dir() && e->size <= kWhole) prefetch_entry_full(e);
        }
        return;
    }

    // 2. Sibling commentary .bin -> .idx
    if (low.find("/audio/com/") != std::string::npos && low.size() > 4 && low.compare(low.size() - 4, 4, ".bin") == 0) {
        std::string idx = path.substr(0, path.size() - 4) + ".idx";
        if (claim_prefetch_wave("file:" + low)) {
            const auto* e = wasm_data::lookup(fs_host_path(idx), g_game_dir);
            if (e && !e->is_dir() && e->size <= kWhole) prefetch_entry_full(e);
        }
        return;
    }

    // 3. Engine audio directory wave, when the boot wave did not already queue it. Not for ONLINE.BIN: it opens five teams'
    // external/onboard banks on the way to the lobby, and the wave pulled every team's (26.5 MB on a 40 Mbit/s link, 2026-12-05);
    // each opened bank is still fetched whole on open (data_range.cpp, <= 8 MiB).
    if (low.find("/audio/grainengine/") != std::string::npos) {
        if (!g_online_image && claim_prefetch_wave("grainengine")) prefetch_engines(!lazy_banks_on());
        return;
    }

    // 4. Track load wave (/app_home/tracks/<track>/...)
    const std::string tprefix = "/app_home/tracks/";
    if (low.rfind(tprefix, 0) == 0) {
        const size_t rest = tprefix.size();
        const size_t slash = low.find('/', rest);
        if (slash != std::string::npos && slash > rest) {
            const std::string track = low.substr(rest, slash - rest);
            if (track != "crowds") {
                const bool is_tt = low.find("timetest") != std::string::npos;
                if (claim_prefetch_wave("track:" + track + (is_tt ? ":tt" : ""))) {
                    const auto* dir_e = wasm_data::lookup(fs_host_path("/app_home/tracks/" + track), g_game_dir);
                    if (dir_e && dir_e->is_dir()) {
                        for (const auto& [fn, is_dir] : dir_e->children) {
                            if (is_dir) continue;
                            std::string fl = fn;
                            for (char& ch : fl) ch = (char)tolower((unsigned char)ch);
                            if (fl.rfind("pod_", 0) == 0 || fl.rfind("tt_", 0) == 0) continue;
                            if (!is_tt && fl.find("timetest") != std::string::npos) continue;
                            if (fl.find("qualifying_crowd") != std::string::npos) continue;
                            const auto* fe = wasm_data::lookup(fs_host_path("/app_home/tracks/" + track + "/" + fn), g_game_dir);
                            if (fe && !fe->is_dir() && fe->size <= kWhole) prefetch_entry_full(fe);
                        }
                    }
                    const auto* skies_e = wasm_data::lookup(fs_host_path("/app_home/tracks/" + track + "/skies"), g_game_dir);
                    if (skies_e && skies_e->is_dir()) {
                        for (const auto& [fn, is_dir] : skies_e->children) {
                            if (is_dir) continue;
                            std::string fl = fn;
                            for (char& ch : fl) ch = (char)tolower((unsigned char)ch);
                            if (fl == "dawn.ddsn") continue;
                            const auto* fe = wasm_data::lookup(fs_host_path("/app_home/tracks/" + track + "/skies/" + fn), g_game_dir);
                            if (fe && !fe->is_dir() && fe->size <= kWhole) prefetch_entry_full(fe);
                        }
                    }
                    if (claim_prefetch_wave("tracks:crowds")) {
                        const auto* cr_e = wasm_data::lookup(fs_host_path("/app_home/tracks/crowds"), g_game_dir);
                        if (cr_e && cr_e->is_dir()) {
                            for (const auto& [fn, is_dir] : cr_e->children) {
                                if (is_dir) continue;
                                const auto* fe = wasm_data::lookup(fs_host_path("/app_home/tracks/crowds/" + fn), g_game_dir);
                                if (fe && !fe->is_dir()) prefetch_entry_full(fe);
                            }
                        }
                    }
                    const std::string sg_name = track + (is_tt ? "_timetest.sg" : "_normal.sg");
                    const auto* sg_e = wasm_data::lookup(fs_host_path("/app_home/tracks/" + track + "/" + sg_name), g_game_dir);
                    if (sg_e && !sg_e->is_dir()) prefetch_entry_head(sg_e, 16 * 1024 * 1024);
                }
            }
        }
    }
}
#endif
}  // namespace
#ifndef F1CE_BROWSER_DATA
void fs_boot_visible() {}
#endif

FILE* fopen_u8(const std::string& path, const char* mode) {
#ifdef _WIN32
    return _wfopen(stdfs::u8path(path).wstring().c_str(), std::wstring(mode, mode + strlen(mode)).c_str());
#else
    return fopen(path.c_str(), mode);
#endif
}

std::string fs_host_path(const std::string& g) {
    auto starts = [&](const char* p) { return g.rfind(p, 0) == 0; };
    stdfs::path game = stdfs::u8path(g_game_dir);
#ifdef F1CE_BROWSER_DATA
    if (g == "/app_home" || g == "/host_root") return PATH_STR(game / "USRDIR");
#endif
    stdfs::path out;
    if (starts("/app_home/")) out = game / "USRDIR" / stdfs::u8path(g.substr(10));
    else if (starts("/dev_bdvd/PS3_GAME/")) out = game / stdfs::u8path(g.substr(19));
    else if (starts("/dev_bdvd/")) out = game.parent_path() / stdfs::u8path(g.substr(10));
    else if (starts("/host_root/")) out = game / "USRDIR" / stdfs::u8path(g.substr(11));
    else if (starts("/dev_hdd0/") || starts("/dev_hdd1/") || starts("/dev_usb000/"))
        out = stdfs::u8path(g_data_dir) / stdfs::u8path(g.substr(1));
    else out = game / "USRDIR" / stdfs::u8path(g[0] == '/' ? g.substr(1) : g);
    out = out.lexically_normal();
#ifdef F1CE_BROWSER_DATA
    std::string host = PATH_STR(out);
    if (wasm_data::contains(host, g_game_dir)) return host;
#endif
    return PATH_STR(resolve_case(out));
}

namespace rsx { extern std::atomic<u32> g_scene_tag; }   // rsx_common.cpp: the scene the renderer tags programs with
namespace fs {

// a track starts loading: the scene becomes the track (the prelink links its programs during the loading screen). EBOOT
// opens /app_home/tracks/<track>/<track>.tbf, ONLINE.BIN /app_home/tracks/<track>.wad (from OPFS or the network): both
// <track>, FNV-1a, never 0 (the menus). Other files under tracks/ (crowds, previews) leave the scene as it is.
static void note_scene(const std::string& path) {
    const size_t t = path.find("/tracks/");
    if (t == std::string::npos) return;
    const size_t a = t + 8, slash = path.find('/', a);
    size_t b;
    if (slash != std::string::npos && path.find(".tbf", slash) != std::string::npos) b = slash;
    else if (slash == std::string::npos && path.size() > a + 4 && path.compare(path.size() - 4, 4, ".wad") == 0) b = path.size() - 4;
    else return;
    u32 h = 2166136261u;
    for (size_t i = a; i < b; i++) h = (h ^ (u8)std::tolower((unsigned char)path[i])) * 16777619u;
    rsx::g_scene_tag.store(h | 1, std::memory_order_release);
}

s32 open(const std::string& path, s32 flags, u32 fd_out) {
    note_scene(path);
    std::string host = fs_host_path(path);
#ifdef F1CE_BROWSER_DATA
    if (wasm_data::contains(host, g_game_dir)) {
        const auto* entry = wasm_data::lookup(host, g_game_dir);
        // Any unserved .bik movie (intro.bik on attract-mode timeout, circuit flyovers, 4:3 duplicates) makes the Bink
        // player retry forever at 60/s on a black screen: the already-served Single Player menu loop stands in.
        if (!entry && path.size() >= 4) {
            std::string ext = path.substr(path.size() - 4);
            for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (ext.compare(0, 4, ".bik") == 0)
                entry = wasm_data::lookup(fs_host_path("/app_home/movies/720p/singlmov.bik"), g_game_dir);
        }
        if (!entry) {   // a disc file left out of the served set (census/manifest_min.tsv) must show in the log
            LOG_W("fs open: %s -> not in the served set", path.c_str());
            return flags & O_CREAT ? CELL_EPERM : CELL_ENOENT;
        }
        if (entry->is_dir()) return CELL_EISDIR;
        if ((flags & O_CREAT) && (flags & O_EXCL)) return CELL_EEXIST;
        if (flags & (O_ACCMODE | O_TRUNC | O_APPEND)) return CELL_EPERM;
        std::string low = path;
        for (char& ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        u32 lazy = 0;
        if (!g_boot_visible.load(std::memory_order_acquire) && lazy_banks_on() && is_lazy_bank(low)) {
            std::lock_guard lk(g_lazy_mutex);
            if (!g_lazy_filling) {
                g_lazy_banks.push_back(entry);
                lazy = static_cast<u32>(g_lazy_banks.size());
                g_lazy_open++;
            }
        }
        if (low.rfind("/app_home/tracks/", 0) == 0) {   // the race reads the engine banks: they must be in by now
            std::unique_lock lk(g_lazy_mutex);
            if (g_lazy_filling) {
                const auto t = std::chrono::steady_clock::now();
                g_lazy_cv.wait(lk, [] { return !g_lazy_filling; });
                printf("[perf] lazy banks: track open waited %.2f s\n",
                       std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count());
            }
        }
        u32 fd = 0;
        {
            std::lock_guard lk(g_fs_mutex);
            fd = g_next_fd++;
            g_files.emplace(fd, File{.disc = entry, .lazy = lazy});
        }
        st32(fd_out, fd);
        LOG_I("fs open: %s flags=%x -> fd %u (HTTP disc)", path.c_str(), flags, fd);
        frontend_file_opened(path);
        maybe_prefetch_wave(path);
        return CELL_OK;
    }
#endif
    stdfs::path hp = stdfs::u8path(host);
    bool exists = stdfs::exists(hp);
    if (exists && stdfs::is_directory(hp)) return CELL_EISDIR;
    if (!exists && !(flags & O_CREAT)) {
        LOG_W("fs open: %s -> not found (%s)", path.c_str(), host.c_str());
        return CELL_ENOENT;
    }
    if (exists && (flags & O_CREAT) && (flags & O_EXCL)) return CELL_EEXIST;
    const char* mode = "rb";
    int acc = flags & O_ACCMODE;
    if (acc != 0) {
        if (!exists || (flags & O_TRUNC)) mode = acc == O_WRONLY ? "wb" : "w+b";
        else mode = (flags & O_APPEND) ? "a+b" : "r+b";
        stdfs::create_directories(hp.parent_path());
    }
#ifdef _WIN32
    FILE* f = _wfopen(hp.wstring().c_str(), std::wstring(mode, mode + strlen(mode)).c_str());
#else
    FILE* f = fopen(host.c_str(), mode);
#endif
    if (!f) return CELL_ENOENT;
    std::lock_guard lk(g_fs_mutex);
    u32 fd = g_next_fd++;
    g_files[fd] = {f, path};
    st32(fd_out, fd);
    LOG_I("fs open: %s flags=%x -> fd %u", path.c_str(), flags, fd);
    return CELL_OK;
}

s32 read(u32 fd, u32 buf, u64 size, u32 nread_out) {
#ifdef F1CE_BROWSER_DATA
    // Release g_fs_mutex across HTTP disc reads so one thread's Range fetch never stalls other threads.
    const wasm_data::Entry* disc = nullptr;
    u64 disc_pos = 0;
    u32 lazy = 0;
    {
        std::lock_guard lk(g_fs_mutex);
        auto it = g_files.find(fd);
        if (it == g_files.end()) return CELL_EBADF;
        if (it->second.disc) {
            disc = it->second.disc;
            disc_pos = it->second.vpos;
            lazy = it->second.lazy;
        }
    }
    if (disc) {
        ssize_t count;
        if (lazy) {
            count = disc_pos >= disc->size ? 0 : static_cast<ssize_t>(std::min(size, disc->size - disc_pos));
            lazy_read(lazy - 1, disc, disc_pos, gmem(buf), static_cast<u64>(count));
        } else {
            count = wasm_data::read(disc->url, disc->size, disc_pos, gmem(buf), std::min(size, disc->size));
        }
        if (count < 0) {
            if (nread_out) st64(nread_out, 0);
            return CELL_EIO;
        }
        {
            std::lock_guard lk(g_fs_mutex);
            auto it = g_files.find(fd);
            if (it != g_files.end() && it->second.disc == disc && it->second.vpos == disc_pos)
                it->second.vpos = disc_pos + static_cast<u64>(count);
        }
        if (nread_out) st64(nread_out, count);
        return CELL_OK;
    }
#endif
    std::lock_guard lk(g_fs_mutex);
    auto it = g_files.find(fd);
    if (it == g_files.end()) return CELL_EBADF;
    File& fl = it->second;
    size_t n = fread(gmem(buf), 1, (size_t)size, fl.f);
    if (nread_out) st64(nread_out, n);
    return CELL_OK;
}

s32 write(u32 fd, u32 buf, u64 size, u32 nwrite_out) {
    std::lock_guard lk(g_fs_mutex);
    auto it = g_files.find(fd);
    if (it == g_files.end()) return CELL_EBADF;
#ifdef F1CE_BROWSER_DATA
    if (it->second.disc) return CELL_EBADF;
#endif
    size_t n = fwrite(gmem(buf), 1, (size_t)size, it->second.f);
    if (nwrite_out) st64(nwrite_out, n);
    return CELL_OK;
}

s32 close(u32 fd) {
    std::lock_guard lk(g_fs_mutex);
    auto it = g_files.find(fd);
    if (it == g_files.end()) return CELL_EBADF;
    if (it->second.f) fclose(it->second.f);
#ifdef F1CE_BROWSER_DATA
    if (it->second.lazy) {
        std::lock_guard lz(g_lazy_mutex);
        if (g_lazy_open && --g_lazy_open == 0) g_lazy_cv.notify_all();
    }
#endif
    g_files.erase(it);
    return CELL_OK;
}

s32 lseek(u32 fd, s64 offset, u32 whence, u32 pos_out) {
    std::lock_guard lk(g_fs_mutex);
    auto it = g_files.find(fd);
    if (it == g_files.end()) return CELL_EBADF;
#ifdef F1CE_BROWSER_DATA
    if (File& fl = it->second; fl.disc) {
        const u64 base = whence == 0 ? 0 : whence == 1 ? fl.vpos : fl.disc->size;
        s64 pos;
        if (whence > 2 || __builtin_add_overflow(static_cast<s64>(base), offset, &pos) || pos < 0)
            return CELL_EINVAL;
        fl.vpos = pos;
        if (pos_out) st64(pos_out, pos);
        return CELL_OK;
    }
#endif
    int w = whence == 0 ? SEEK_SET : whence == 1 ? SEEK_CUR : SEEK_END;
#ifdef _WIN32
    if (_fseeki64(it->second.f, offset, w)) return CELL_EINVAL;
    s64 pos = _ftelli64(it->second.f);
#else
    if (fseeko(it->second.f, offset, w)) return CELL_EINVAL;
    s64 pos = ftello(it->second.f);
#endif
    if (pos_out) st64(pos_out, (u64)pos);
    return CELL_OK;
}

s32 stat(const std::string& path, u32 out) {
    std::string host = fs_host_path(path);
#ifdef F1CE_BROWSER_DATA
    if (wasm_data::contains(host, g_game_dir)) {
        const auto* entry = wasm_data::lookup(host, g_game_dir);
        if (!entry) { LOG_W("fs stat: %s -> not in the served set", path.c_str()); return CELL_ENOENT; }
        write_stat(out, entry->is_dir(), entry->size);
        return CELL_OK;
    }
#endif
    stdfs::path hp = stdfs::u8path(host);
    std::error_code ec;
    if (!stdfs::exists(hp, ec)) return CELL_ENOENT;
    bool dir = stdfs::is_directory(hp, ec);
    write_stat(out, dir, dir ? 0 : (u64)stdfs::file_size(hp, ec));
    return CELL_OK;
}

bool exists(const std::string& path) {
    std::string host = fs_host_path(path);
#ifdef F1CE_BROWSER_DATA
    if (wasm_data::contains(host, g_game_dir))
        return wasm_data::lookup(host, g_game_dir) != nullptr;
#endif
    std::error_code ec;
    return stdfs::exists(stdfs::u8path(host), ec);
}

s32 fstat(u32 fd, u32 out) {
    std::string path;
    {
        std::lock_guard lk(g_fs_mutex);
        auto it = g_files.find(fd);
        if (it == g_files.end()) return CELL_EBADF;
#ifdef F1CE_BROWSER_DATA
        if (it->second.disc) {
            write_stat(out, false, it->second.disc->size);
            return CELL_OK;
        }
#endif
        fflush(it->second.f);
        path = it->second.path;
    }
    return stat(path, out);
}

s32 opendir(const std::string& path, u32 fd_out) {
    stdfs::path hp = stdfs::u8path(fs_host_path(path));
    Dir d;
    d.entries.push_back({".", true});
    d.entries.push_back({"..", true});
#ifdef F1CE_BROWSER_DATA
    std::string host = PATH_STR(hp);
    if (wasm_data::contains(host, g_game_dir)) {
        const auto* entry = wasm_data::lookup(host, g_game_dir);
        if (!entry) return CELL_ENOENT;
        if (!entry->is_dir()) return CELL_ENOTDIR;
        d.entries.insert(d.entries.end(), entry->children.begin(), entry->children.end());
    } else
#endif
    {
        std::error_code ec;
        if (!stdfs::is_directory(hp, ec)) return CELL_ENOENT;
        for (const auto& e : stdfs::directory_iterator(hp, ec))
            d.entries.emplace_back(PATH_STR(e.path().filename()), e.is_directory());
    }
    std::lock_guard lk(g_fs_mutex);
    u32 fd = g_next_fd++;
    g_dirs[fd] = std::move(d);
    st32(fd_out, fd);
    return CELL_OK;
}

// CellFsDirent { u8 d_type; u8 d_namlen; char d_name[256]; }
s32 readdir(u32 fd, u32 out, u32 nread_out) {
    std::lock_guard lk(g_fs_mutex);
    auto it = g_dirs.find(fd);
    if (it == g_dirs.end()) return CELL_EBADF;
    Dir& d = it->second;
    if (d.pos >= d.entries.size()) {
        st64(nread_out, 0);
        return CELL_OK;
    }
    auto& [name, isdir] = d.entries[d.pos++];
    st8(out, isdir ? 1 : 2);
    st8(out + 1, (u8)std::min<size_t>(name.size(), 255));
    gstr_write(out + 2, name, 256);
    st64(nread_out, 258);
    return CELL_OK;
}

s32 closedir(u32 fd) {
    std::lock_guard lk(g_fs_mutex);
    return g_dirs.erase(fd) ? CELL_OK : CELL_EBADF;
}

s32 mkdir(const std::string& path) {
    std::error_code ec;
    stdfs::path hp = stdfs::u8path(fs_host_path(path));
#ifdef F1CE_BROWSER_DATA
    if (wasm_data::contains(PATH_STR(hp), g_game_dir))
        return wasm_data::lookup(PATH_STR(hp), g_game_dir) ? CELL_EEXIST : CELL_EPERM;
#endif
    if (stdfs::exists(hp, ec)) return CELL_EEXIST;
    stdfs::create_directories(hp, ec);
    return ec ? CELL_EPERM : CELL_OK;
}
s32 rename(const std::string& from, const std::string& to) {
    std::error_code ec;
    const auto old_path = fs_host_path(from);
    const auto new_path = fs_host_path(to);
#ifdef F1CE_BROWSER_DATA
    if (wasm_data::contains(old_path, g_game_dir) || wasm_data::contains(new_path, g_game_dir))
        return CELL_EPERM;
#endif
    stdfs::rename(stdfs::u8path(old_path), stdfs::u8path(new_path), ec);
    return ec ? CELL_ENOENT : CELL_OK;
}
s32 rmdir(const std::string& path) {
    std::error_code ec;
    const auto host = fs_host_path(path);
#ifdef F1CE_BROWSER_DATA
    if (wasm_data::contains(host, g_game_dir)) return CELL_EPERM;
#endif
    stdfs::remove(stdfs::u8path(host), ec);
    return ec ? CELL_ENOENT : CELL_OK;
}
s32 unlink(const std::string& path) { return rmdir(path); }
s32 truncate(const std::string& path, u64 size) {
    std::error_code ec;
    const auto host = fs_host_path(path);
#ifdef F1CE_BROWSER_DATA
    if (wasm_data::contains(host, g_game_dir)) return CELL_EPERM;
#endif
    stdfs::resize_file(stdfs::u8path(host), size, ec);
    return ec ? CELL_ENOENT : CELL_OK;
}
s32 ftruncate(u32 fd, u64 size) {
    std::string path;
    {
        std::lock_guard lk(g_fs_mutex);
        auto it = g_files.find(fd);
        if (it == g_files.end()) return CELL_EBADF;
#ifdef F1CE_BROWSER_DATA
        if (it->second.disc) return CELL_EPERM;
#endif
        fflush(it->second.f);
        path = it->second.path;
    }
    return truncate(path, size);
}

}  // namespace fs
