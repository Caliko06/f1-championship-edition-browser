// PS3 path mapping and file I/O on the host file system.
#include "lv2_fs.h"

#ifdef F1CE_BROWSER_DATA
#include "../wasm/data_index.h"
#include "../wasm/data_range.h"
#include <unordered_set>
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

bool g_online_image = false;   // online.wad opened: ONLINE.BIN is the running image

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
void prefetch_engines() {   // the offline image opens only the 2006 grid's engines (13 dirs); the six classic cars on demand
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
                if (!fn_dir) prefetch_file("/app_home/audio/grainengine/" + sub + "/" + fn);
        }
    }
}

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
        if (online) g_online_image = true;
        const auto* wad = wasm_data::lookup(fs_host_path(path), g_game_dir);
        if (!wad || wad->is_dir()) return;
        if (online) {
            prefetch_entry_head(wad, 12 * kMiB);
            for (u64 pos : {36 * kMiB, 40 * kMiB, 44 * kMiB, 52 * kMiB})   // whole 4 MiB grid chunks
                if (pos < wad->size) wasm_data::prefetch_hint(wad->url, wad->size, pos, std::min(4 * kMiB, wad->size - pos));
            return;
        }
        prefetch_entry_head(wad, 4 * kMiB);
        for (const char* f : {"f1_2006.dgd", "menu.awt", "menu.awb", "crowds.awt", "crowds.awb", "common.awt", "common.awb"})
            prefetch_file(std::string("/app_home/audio/") + f);
        prefetch_grid(wad, 4 * kMiB, 28 * kMiB);
        if (claim_prefetch_wave("grainengine")) prefetch_engines();
        prefetch_grid(wad, 28 * kMiB, 36 * kMiB);
        prefetch_file("/app_home/audio/frontend22_0.mp3");
        return;
    }
    if (!g_online_image && low == "/app_home/audio/frontend22_0.mp3" && claim_prefetch_wave("singlmov")) {
        prefetch_file("/app_home/movies/720p/singlmov.bik");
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
        if (!g_online_image && claim_prefetch_wave("grainengine")) prefetch_engines();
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

namespace fs {

s32 open(const std::string& path, s32 flags, u32 fd_out) {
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
        u32 fd = 0;
        {
            std::lock_guard lk(g_fs_mutex);
            fd = g_next_fd++;
            g_files.emplace(fd, File{.disc = entry});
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
    {
        std::lock_guard lk(g_fs_mutex);
        auto it = g_files.find(fd);
        if (it == g_files.end()) return CELL_EBADF;
        if (it->second.disc) {
            disc = it->second.disc;
            disc_pos = it->second.vpos;
        }
    }
    if (disc) {
        const auto count = wasm_data::read(disc->url, disc->size, disc_pos,
                                           gmem(buf), std::min(size, disc->size));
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
