#include "host.h"
#include "kernel.h"
#include "ppu_runtime.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

std::atomic<bool> g_host_racing{false};     // online_notify_host_activity: the host's room is mid-race

namespace {
// One button press of the auto-login / auto-start, run in order and counted in pad reads (pad_state_first calls), not
// wall-clock windows: a [t0, t1) window that fell inside a frame hitch was never seen by the game and the press
// vanished. The front step waits delay_us (anchored when it becomes the front, and when wait_kb also once the typed
// keys are consumed), holds its button for >= min_reads reads AND >= min_dur_us, releases for >= gap_reads reads AND
// >= gap_us, then pops. page_gen != 0 ties it to the .svml page it was queued on: a page change drops it, so a retry
// CROSS can never land on the next page.
struct AutoPadStep {
    u64 delay_us, min_dur_us, gap_us;
    u16 d1, d2;
    s8 idx;
    u8 min_reads, gap_reads;
    u32 page_gen;
    bool wait_kb, arm_kb;   // wait_kb: start only after g_auto_kb drained; arm_kb: on pop, start the typed keys
    u8 phase = 0;           // 0 delay, 1 held, 2 release gap
    u32 reads = 0;
    u64 anchor_us = 0, phase_us = 0;
};
std::mutex g_auto_pad_mtx;
std::deque<AutoPadStep> g_auto_pad;
u32 g_page_gen = 1;                      // ++ on every .svml load (g_auto_pad_mtx)
std::atomic<bool> g_page_is_master{false};
u64 g_start_req_us = 0, g_start_next_us = 0;   // F_START auto-start request (g_auto_pad_mtx)
int g_start_tries = 0;
std::atomic<bool> g_race_announced{false};
std::atomic<bool> g_in_joinlist{false};
std::atomic<u64> g_joinlist_next_us{0};
std::atomic<int> g_joinlist_tries{0};
std::atomic<u64> g_joinlist_last_us{0};     // last joinlist CROSS (online_notify_host_activity rate limit)
std::atomic<bool> g_in_any_lobby{false};
std::atomic<bool> g_ever_entered_lobby{false};
std::atomic<bool> g_online_racing{false};
std::atomic<u64> g_race_running_us{0};
std::atomic<bool> g_any_car_moved{false};
std::atomic<bool> g_fast_finish_fired{false};
std::atomic<int> g_pending_track_cal{0};
std::atomic<u64> g_edit_settings_until_us{0};

bool is_served_chill_cal(int cal) {
    switch (cal) {
    case 1: case 3: case 7: case 8: case 9: case 15: case 17: case 18: return true;
    default: return false;
    }
}
int clamp_served_chill_cal(int cal) {
    if (is_served_chill_cal(cal)) return cal;
    static const int kServed[8] = {1, 3, 7, 8, 9, 15, 17, 18};
    int best = 1, best_d = 999;
    for (int s : kServed) {
        const int d = std::abs(s - cal);
        if (d < best_d) { best_d = d; best = s; }
    }
    return best;
}

// USB keyboard events typed into ONLINE.BIN by the auto-login (cellKbRead takes these before the browser's ring).
// t is the offset from g_auto_kb_base_us, set when the CROSS that opens the game's keyboard has been seen (arm_kb).
struct AutoKb { u64 t; u16 raw, mkey; };
std::deque<AutoKb> g_auto_kb;
u64 g_auto_kb_base_us = 0;

// (g_auto_pad_mtx held) page_gen: 0 = survives page changes (pad macros), else the page it belongs to
void queue_step(double delay_s, double dur_s, u16 d1, u16 d2, s8 idx, u32 page_gen, bool wait_kb = false,
                bool arm_kb = false, int min_reads = 2) {
    AutoPadStep st{};
    st.delay_us = (u64)(delay_s * 1e6);
    st.min_dur_us = (u64)(dur_s * 1e6);
    st.gap_us = 45000ull;   // min_reads/gap_reads 2 still keep consecutive presses on separate frames
    st.d1 = d1, st.d2 = d2, st.idx = idx;
    st.min_reads = min_reads, st.gap_reads = 2;
    st.page_gen = page_gen;
    st.wait_kb = wait_kb, st.arm_kb = arm_kb;
    g_auto_pad.push_back(st);
}
void queue_page_step(double delay_s, double dur_s, u16 d1, u16 d2, s8 idx) {
    queue_step(delay_s, dur_s, d1, d2, idx, g_page_gen);
}

bool online_qa_enabled() {
    static const bool enabled = getenv("F1CE_QA_ONLINE") != nullptr;
    return enabled;
}

bool quick_online_enabled() {
    static const bool enabled = []() {
        const char* v = getenv("F1CE_QUICK_ONLINE");
#ifdef __EMSCRIPTEN__
        // On web, PSN/MUIS never exists: default ON so ONLINE.BIN always enters our live /room LAN branch.
        return !v || (v[0] && v[0] != '0');
#else
        return v && v[0] && v[0] != '0';
#endif
    }();
    return enabled;
}

bool has_saved_profile() {
    namespace fs = std::filesystem;
    if (g_data_dir.empty()) return false;
    std::error_code ec;
    const fs::path root = fs::path(g_data_dir) / "dev_hdd0" / "home" / "00000001" / "savedata";
    if (!fs::is_directory(root, ec)) return false;
    for (const auto& e : fs::directory_iterator(root, ec)) {
        if (!e.is_directory(ec)) continue;
        const std::string n = e.path().filename().string();
        if (n.rfind("BCES00005", 0) == 0) return true;
    }
    return false;
}

// Allocate once in guest memory so sub_0001E578 can hash our redirected SVML path cleanly.
u64 alloc_packed_svml(u32& slot, const char* target) {
    const u32 len = (u32)strlen(target);
    if (!slot) {
        slot = mem::alloc(len + 1, 16);
        memcpy(gptr<char>(slot), target, len + 1);
    }
    return (u64(len) << 32) | u64(slot);
}

u64 lan_branch_packed_string() {
    static u32 s_ea = 0;
    return alloc_packed_svml(s_ea, "HOST_SVML/LanBuildBranch.svml");
}

u64 create_profile_packed_string() {
    static u32 s_ea = 0;
    return alloc_packed_svml(s_ea, "HOST_SVML/CreateProfile.svml");
}

u64 quit_game_packed_string() {
    static u32 s_ea = 0;
    return alloc_packed_svml(s_ea, "HOST_SVML/QuitGame.svml");
}


bool is_dead_psn_svml(const std::string& name) {
    return name.find("OnlineProfile.svml") != std::string::npos ||
           name.find("OnlineBuildBranch.svml") != std::string::npos ||
           name.find("preMuis.svml") != std::string::npos ||
           name.find("unityInit.svml") != std::string::npos ||
           name.find("unityMuis") != std::string::npos ||
           name.find("NP_") != std::string::npos ||
           name.find("PSN") != std::string::npos;
}

// ---- S2 direct create / join (F1CE_ONLINE_DIRECT, default 1; 0 = the pad macros below) ----
// The host's unityLocalHome -> CreateGameForm -> Blank -> CreateGameFormG walk (3.3 s at 1x, measured 2026-12-08) and
// the joiner's unityLocalHome + ListGames CROSS waits are replaced by the calls those pages end in, made from the game
// loop (online_ticks_probe, 0x342214) once the page navigator is idle. ONLINE.BIN addresses (TOC 0x7558C0, OPDs read
// from the ELF): g_pUnity = ld32(0x11027580) -> 0x1100D290 (vt+40 = 0x5488B4 SetGameDesc, state +180, 5 = idle),
// g_SVMLApp = ld32(0x11018128), pageNav = ld32(app + 68) (vt+12 = 0x5FFCB0 IsPageLoaded, vt+20 = 0x600F3C NavigateTo),
// g_FormCallbackObj 0x10489FA0 (vt+8 = 0x3440A0 OnFormPairs), OnlineGameOptions 0x104898E8, CREATEGAME_PAGE 0x1048BE20.
constexpr u32 kOnlineToc = 0x007558C0;
constexpr u32 kUnityPtr = 0x11027580, kUnityLocal = 0x1100D290, kSvmlAppPtr = 0x11018128, kGameListPtr = 0x1100CBA4;
constexpr u32 kFormCallback = 0x10489FA0, kGameOptions = 0x104898E8, kCreatePageNum = 0x1048BE20;

bool online_direct_enabled() {
    static const bool v = [] {
        const char* e = getenv("F1CE_ONLINE_DIRECT");
        return !e || (e[0] && e[0] != '0');
    }();
    return v;
}

std::atomic<bool> g_s2_host_armed{false};
std::atomic<bool> g_s2_host_nav_pending{false};   // CREATE_GAME is dispatched: the next page from Home is NewGameInit
std::atomic<u64> g_s2_host_armed_us{0};
std::atomic<bool> g_s2_join_armed{false};
std::atomic<u64> g_s2_join_armed_us{0};
std::atomic<int> g_s2_join_submits{0};

// Calls ONLINE.BIN code at pc (not an OPD) on a fresh frame below the probe's and leaves every register as it was.
u64 online_call(PPUContext& c, u32 pc, std::initializer_list<u64> args) {
    const PPUContext saved = c;
    int i = 0;
    for (u64 a : args) c.r[3 + i++] = a;
    c.r[1] = (saved.r[1] - 0x400) & ~0xFull;   // past the 288-byte red zone of the probed function
    st64((u32)c.r[1], saved.r[1]);
    c.r[2] = kOnlineToc;
    call_indirect(c, pc);
    const u64 r = c.r[3];
    c = saved;
    return r;
}

u32 s2_guest_string(const char* s) {
    const u32 n = (u32)strlen(s);
    const u32 ea = mem::alloc(n + 1, 16);
    memcpy(gmem(ea), s, n + 1);
    return ea;
}

// (g_auto_pad_mtx held) the host's legacy CREATE GAME presses on unityLocalHome
void queue_host_create_macro() {
    queue_page_step(0.38, 0.08, 0x40, 0, 3);  // DOWN -> CREATE GAME (earlier presses drop into JOIN GAME)
    queue_page_step(0.05, 0.10, 0, 0x40, 6);  // CROSS
    // backup if a loaded machine dropped the first DOWN (dropped on page change once CREATE GAME opens)
    queue_page_step(0.70, 0.08, 0x40, 0, 3);
    queue_page_step(0.05, 0.10, 0, 0x40, 6);
}

u64 new_game_init_packed_string() {
    static u32 s_ea = 0;
    return alloc_packed_svml(s_ea, "HOST_SVML/Local/unityLocalNewGameInit.svml");
}

u64 list_games_packed_string() {
    static u32 s_ea = 0;
    return alloc_packed_svml(s_ea, "HOST_SVML/Local/unityLocalListGames.svml");
}
}

bool contains_ci(const std::string& hay, const char* needle) {
    const size_t n = strlen(needle);
    if (hay.size() < n) return false;
    for (size_t i = 0; i + n <= hay.size(); i++) {
        size_t j = 0;
        for (; j < n; j++) {
            char a = hay[i + j], b = needle[j];
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (a != b) break;
        }
        if (j == n) return true;
    }
    return false;
}

bool ends_with_ci(const std::string& s, const char* suf) {
    const size_t n = strlen(suf);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; i++) {
        char a = s[s.size() - n + i], b = suf[i];
        if (a >= 'A' && a <= 'Z') a += 32;
        if (b >= 'A' && b <= 'Z') b += 32;
        if (a != b) return false;
    }
    return true;
}

// Before Wad::open hashes its packed string argument (saved at r1+232 in sub_0004B010), observe SVML navigation and
// redirect dead PSN/MUIS "PLAY ONLINE" pages straight into our live Cloudflare /room lobby branch (LanBuildBranch.svml).
void online_wad_probe(PPUContext& c) {
    const u32 addr = (u32)c.r[4], len = (u32)(c.r[4] >> 32);
    if (len < 5 || len > 256 || !mem::readable(addr, len)) return;
    std::string name = gstr(addr, len);
    const auto redirect = [&](u64 packed, const char* target) {
        c.r[4] = packed;
        st64((u32)(c.r[1] + 232), packed);   // sub_0004B010 @ 0x4B048 already spilled r4 here; sub_0001E578 reads r1+0xE8
        fprintf(stderr, "[net] redirected %s -> %s\n", name.c_str(), target);
    };
    // GP track warm (index.html fceWarmTrack): the room's circuit is fixed once a player is in a lobby (the master's
    // unityLocalMasterLobbySR / the peer's unityLocalPeerLobbySR, then unityLocalLobbyStartCountdown), and nothing
    // reads the network from there until StartRace.svml (net_gp_race_ana.py: 0 bytes in the 10 s countdown). The page
    // fetches that circuit's <track>.wad and online.wad's race chunks into OPFS meanwhile (measured 55 MB, 8-9 s guest
    // IO wait per player on 40 Mbit/s). The circuit: F1CE_QR_TRACK (the page's room launch), else F1CE_GP_CAL.
    // unityLocalHome starts it too: ~5 s before the lobby on the measured host flow (Home 10.9 s -> MasterLobby 17.0 s).
    const bool is_svml = ends_with_ci(name, ".svml");
    const bool is_boot_page = ends_with_ci(name, "/prestartnolanguage.svml") || ends_with_ci(name, "/start.svml");
    if (is_svml && (is_boot_page || contains_ci(name, "lobby") || ends_with_ci(name, "/unitylocalhome.svml"))) {
        static const char* const kCal[19] = {"", "bahrain", "", "melbourne", "", "", "", "monaco", "silverstone", "canada",
                                             "", "", "", "", "", "monza", "", "suzuka", "brazil"};
        const int pend = g_pending_track_cal.load(std::memory_order_acquire);
        const char* qr = getenv("F1CE_QR_TRACK");
        const int cal = getenv("F1CE_GP_CAL") ? atoi(getenv("F1CE_GP_CAL")) : 1;
        const std::string track = (pend >= 1 && pend <= 18 && kCal[pend][0]) ? kCal[pend]
                                  : (qr && *qr ? qr : (cal >= 1 && cal <= 18 ? kCal[cal] : ""));
        if (!track.empty()) host::track_warm((track + ".wad").c_str());   // the page skips a repeat
    }
    // S2 joiner: the first unityLocalHome (only AMIWING=false + menu buttons) is skipped straight to ListGames, whose
    // BrowserData starts the LAN FindGames query; online_s2_tick joins the first record. Everything below sees ListGames.
    static bool did_home_join = false;   // the joiner's first unityLocalHome was handled (pad retry or S2 redirect)
    const bool s2_auto = is_svml && quick_online_enabled() && online_direct_enabled() && !getenv("F1CE_ONLINE_MANUAL") &&
                         !g_ever_entered_lobby.load(std::memory_order_acquire);
    if (is_svml &&
        (ends_with_ci(name, "/unitylocallistgames.svml") || ends_with_ci(name, "/unitylocalcreategameform.svml")) &&
        g_s2_host_nav_pending.exchange(false, std::memory_order_acq_rel)) {
        redirect(new_game_init_packed_string(), "HOST_SVML/Local/unityLocalNewGameInit.svml (s2)");
        name = "HOST_SVML/Local/unityLocalNewGameInit.svml";
    }
    if (s2_auto && !did_home_join && ends_with_ci(name, "/unitylocalhome.svml")) {
        const char* role_env = getenv("F1CE_NET_ROLE");
        if (role_env && std::string(role_env) == "join") {
            did_home_join = true;
            if (online_qa_enabled()) fprintf(stderr, "[qa] svml %s\n", name.c_str());
            redirect(list_games_packed_string(), "HOST_SVML/Local/unityLocalListGames.svml (s2)");
            name = "HOST_SVML/Local/unityLocalListGames.svml";
        }
    }
    const bool is_master_sr = ends_with_ci(name, "/unitylocalmasterlobbysr.svml") || ends_with_ci(name, "/unitylocalmasterlobby.svml");
    const bool is_peer_sr = ends_with_ci(name, "/unitylocalpeerlobbysr.svml") || ends_with_ci(name, "/unitylocalpeerlobby.svml");
    const bool is_lobby_leave = contains_ci(name, "leavemasterlobby") || contains_ci(name, "leavepeerlobby") ||
                                contains_ci(name, "kicked") || contains_ci(name, "jointimeout") ||
                                contains_ci(name, "errorresolve") || contains_ci(name, "discon") ||
                                contains_ci(name, "resetallconnections") || contains_ci(name, "conlostexitrace") ||
                                contains_ci(name, "joingamefailed") || contains_ci(name, "fullgame");
    const bool is_start_phase = contains_ci(name, "startcountdown") || contains_ci(name, "startrace") ||
                                contains_ci(name, "latejoin");
    if (is_svml) {
        // every .svml is a page (EDIT SETTINGS / SELECT TEAM / CHAT are pages too): drop the old page's presses
        std::lock_guard lk(g_auto_pad_mtx);
        const u32 gen = ++g_page_gen;
        std::erase_if(g_auto_pad, [gen](const AutoPadStep& st) { return st.page_gen && st.page_gen != gen; });
        g_page_is_master.store(is_master_sr, std::memory_order_release);
        if (g_start_req_us && is_start_phase) g_start_req_us = 0;
    }
    if (is_svml) {
        // F_PRESENCE & F_ROLE (hle_net.cpp):
        // - 1 in GP lobby ONLY on exact MasterLobby(SR) / PeerLobby(SR) (subpages keep it)
        // - 2 during countdown / track load / latejoin (prevents premature F_START during load)
        // - 0 + host=false on leaving lobby / Home / ListGames / CreateGameForm / kicked / disconnect (frees site lock cleanly!)
        extern void net_send_presence(u8 state);
        extern void net_send_role(bool is_host);
        if (is_master_sr) {
            net_send_presence(1);
            net_send_role(true);
        } else if (is_peer_sr) {
            net_send_presence(1);
            net_send_role(false);
        } else if (is_start_phase) {
            net_send_presence(2);
        } else if (contains_ci(name, "editsettings")) {
            g_edit_settings_until_us.store(time_usec() + 2'000'000ull, std::memory_order_release);
        } else if (is_lobby_leave || ends_with_ci(name, "/unitylocalhome.svml") ||
                   ends_with_ci(name, "/unitylocallistgames.svml") || ends_with_ci(name, "/unitylocalgamelist.svml") ||
                   ends_with_ci(name, "/unitylocalcreategameform.svml")) {
            net_send_presence(0);
            if (is_lobby_leave || g_ever_entered_lobby.load(std::memory_order_acquire))
                net_send_role(false);
        }
    }
    static bool did_home_redirect = false;
    if (is_dead_psn_svml(name)) {
        redirect(lan_branch_packed_string(), "HOST_SVML/LanBuildBranch.svml");
    } else if (contains_ci(name, "loadprofile.svml") && !has_saved_profile()) {
        // Fresh browser IndexedDB: avoid start.svml <-> LoadProfile.svml ERROR_NODATA loop by auto-creating profile.
        redirect(create_profile_packed_string(), "HOST_SVML/CreateProfile.svml");
    } else if (quick_online_enabled() && ends_with_ci(name, "/home.svml")) {
        // start.svml (Manage Profiles) stays: ProfileFinished.svml only moves on to Home.svml after start.svml's own
        // LOAD PROFILE. Redirect Home.svml -> LanBuildBranch once on boot; backing out to Home.svml later exits cleanly
        // via QuitGame.svml back to EBOOT.BIN instead of trapping the player in an infinite LAN loop.
        if (!did_home_redirect) {
            did_home_redirect = true;
            redirect(lan_branch_packed_string(), "HOST_SVML/LanBuildBranch.svml");
        } else {
            redirect(quit_game_packed_string(), "HOST_SVML/QuitGame.svml");
        }
    }
    if (quick_online_enabled() && !getenv("F1CE_ONLINE_MANUAL")) {
        static bool did_start = false, did_user = false, did_home = false, did_form1 = false, did_form2 = false;
        const char* role_env = getenv("F1CE_NET_ROLE");
        const std::string role = role_env ? role_env : "";
        const int gp_cal = getenv("F1CE_GP_CAL") ? std::max(1, std::min(18, atoi(getenv("F1CE_GP_CAL")))) : 1;
        // fast menu clock (hle_frontend.cpp) only across the boot fades; closed on any lobby / countdown / race page so
        // network timestamps there are never scaled
        extern void frontend_handoff_begin();
        extern void frontend_handoff_end();
        if (is_boot_page) frontend_handoff_begin();
        if (is_master_sr || is_peer_sr || ends_with_ci(name, "/unitylocalhome.svml") ||
            ends_with_ci(name, "/unitylocallistgames.svml") ||
            ends_with_ci(name, "/unitylocalgamelist.svml") || contains_ci(name, "unitylocalnewgameinit") ||
            contains_ci(name, "unitylocaljoingamepopup") || contains_ci(name, "startcountdown") ||
            contains_ci(name, "startrace") || is_lobby_leave)
            frontend_handoff_end();
        if (ends_with_ci(name, ".svml") && !ends_with_ci(name, "/unitylocalgamelist.svml")) {
            g_in_joinlist.store(false, std::memory_order_release);
        }
        // S2 arms are tied to the page they were armed on: any other page drops them
        if (is_svml && !ends_with_ci(name, "/unitylocalhome.svml")) g_s2_host_armed.store(false, std::memory_order_release);
        if (is_svml && !ends_with_ci(name, "/unitylocallistgames.svml")) g_s2_join_armed.store(false, std::memory_order_release);
        if (!did_start && ends_with_ci(name, "/start.svml")) {
            did_start = true;
            std::lock_guard lk(g_auto_pad_mtx);
            queue_page_step(0.18, 0.08, 0, 0x40, 6);   // CROSS: Load Profile
            queue_page_step(0.55, 0.10, 0, 0x40, 6);   // retry if start.svml was still fading in (dropped on page change)
            fprintf(stderr, "[net] auto-login: loading profile from start.svml\n");
        } else if (!did_user && ends_with_ci(name, "/unitylocalusernameform.svml")) {
            did_user = true;
            // CROSS opens the game's keyboard, which also reads the USB keyboard (cellKb): clear the field, type the
            // player's tag, ENTER closes it on CREATE USER NAME, CROSS submits. 2026-12-04: "alo" typed this way.
            // The keys start 0.25 s after that CROSS was seen (arm_kb) and the submit CROSS waits until the game has
            // read every key (wait_kb): no wall-clock guess that a hitch can break.
            extern std::string net_lobby_name();
            const std::string nick = net_lobby_name();
            std::lock_guard lk(g_auto_pad_mtx);
            g_auto_pad.clear();
            g_auto_kb.clear();
            g_auto_kb_base_us = 0;
            queue_step(0.10, 0.10, 0, 0x40, 6, g_page_gen, false, true);
            u64 t = 0;
            for (int i = 0; i < 10; i++, t += 16000ull) g_auto_kb.push_back({t, 0x2A, 0});   // BACKSPACE
            for (char ch : nick) {
                const u16 raw = ch >= 'A' && ch <= 'Z' ? (u16)(0x04 + ch - 'A') : ch == '0' ? (u16)0x27 : (u16)(0x1E + ch - '1');
                g_auto_kb.push_back({t, raw, (u16)(ch >= 'A' && ch <= 'Z' ? 0x02 : 0)});   // L_SHIFT: upper case
                t += 22000ull;
            }
            g_auto_kb.push_back({t + 35000ull, 0x28, 0});              // ENTER
            queue_step(0.12, 0.10, 0, 0x40, 6, g_page_gen, true);      // CROSS on CREATE USER NAME
            fprintf(stderr, "[net] auto-login: submitting username '%s' -> unityLocalHome\n", nick.c_str());
        } else if (ends_with_ci(name, "/unitylocalhome.svml")) {
            fprintf(stderr, "[net] auto-login: ready at unityLocalHome\n");
            if (!did_home && (role == "host" || role == "join")) {
                did_home = true;
                std::lock_guard lk(g_auto_pad_mtx);
                g_auto_pad.clear();
                if (role == "host") {
                    if (s2_auto) {   // online_s2_tick creates the game; it falls back to the presses on failure
                        g_s2_host_armed_us.store(time_usec(), std::memory_order_release);
                        g_s2_host_armed.store(true, std::memory_order_release);
                        fprintf(stderr, "[net] s2: host direct create armed\n");
                    } else {
                        queue_host_create_macro();
                    }
                }
                // join: the joinlist retry below presses JOIN GAME (a single CROSS was dropped on a busy machine)
            }
        } else if (!did_form1 && role == "host" && ends_with_ci(name, "/unitylocalcreategameform.svml")) {
            did_form1 = true;
            std::lock_guard lk(g_auto_pad_mtx);
            g_auto_pad.clear();
            // Row 0 is maxPlayers (options 2..8, default 3): RIGHT*5 raises room cap from 3 -> 8 real players,
            // then DOWN*3 -> CONTINUE (decoy), CROSS.
            for (int i = 0; i < 5; i++) queue_page_step(i ? 0.0 : 0.32, 0.05, 0x20, 0, 0);
            for (int i = 0; i < 3; i++) queue_page_step(i ? 0.0 : 0.05, 0.05, 0x40, 0, 3);
            queue_page_step(0.05, 0.10, 0, 0x40, 6);                              // CROSS
        } else if (!did_form2 && role == "host" && ends_with_ci(name, "/creategameformg.svml")) {
            did_form2 = true;
            std::lock_guard lk(g_auto_pad_mtx);
            g_auto_pad.clear();
            // a served circuit is written straight into OnlineGameOptions by online_options_probe (0x2DEA70) once
            // MasterLobbySR opens: no RIGHT scrolling here. Unserved: scroll to it as before.
            // room.mjs sends F_TRACK(1) on HELLO when no F1CE_QR_TRACK is set: a pending 1 is then the room default,
            // not an explicit pick, and must not override F1CE_GP_CAL (else the host silently lands on Bahrain)
            const int cur_pend = g_pending_track_cal.load(std::memory_order_acquire);
            if (is_served_chill_cal(gp_cal) && !g_ever_entered_lobby.load(std::memory_order_acquire) &&
                (cur_pend == 0 || (cur_pend == 1 && gp_cal != 1))) {
                g_pending_track_cal.store(gp_cal, std::memory_order_release);
                fprintf(stderr, "[net] auto-login: circuit %d via options probe (no scroll)\n", gp_cal);
            }
            const bool via_probe = is_served_chill_cal(gp_cal) && g_pending_track_cal.load(std::memory_order_acquire) == gp_cal;
            const int rights = via_probe ? 0 : gp_cal - 1;
            for (int i = 0; i < rights; i++) queue_page_step(i ? 0.0 : 0.32, 0.05, 0x20, 0, 0);   // RIGHT*(cal-1) -> circuit
            for (int i = 0; i < 6; i++) queue_page_step(i ? 0.0 : rights ? 0.05 : 0.32, 0.05, 0x40, 0, 3);   // DOWN*6
            queue_page_step(0.05, 0.10, 0, 0x40, 6);                                                  // CROSS -> MasterLobby
        }
        const bool is_joinlist = ends_with_ci(name, "/unitylocallistgames.svml") || ends_with_ci(name, "/unitylocalgamelist.svml");
        // the joiner's single CROSS on unityLocalHome (JOIN GAME) is dropped on a loaded machine and the page then sits
        // forever: keep re-pressing CROSS until another page opens, like the ListGames retry.
        // Only arm on the initial auto-login pass so returning to unityLocalHome after a race never mashes CROSS.
        const bool is_home_join = role == "join" && !did_home_join && ends_with_ci(name, "/unitylocalhome.svml");
        const bool is_lobby_page = is_master_sr || is_peer_sr;
        const bool is_lobby_exit = ends_with_ci(name, "/unitylocalhome.svml") || is_joinlist || is_lobby_leave ||
                                   is_start_phase || contains_ci(name, "hosttransition");
        bool left_lobby = false;
        {
            std::lock_guard lk(g_auto_pad_mtx);
            if (is_lobby_page) {
                g_in_any_lobby.store(true, std::memory_order_release);
                g_ever_entered_lobby.store(true, std::memory_order_release);
                g_online_racing.store(false, std::memory_order_release);
                g_race_announced.store(false, std::memory_order_release);
            } else if (is_lobby_exit) {
                left_lobby = g_in_any_lobby.exchange(false, std::memory_order_acq_rel);
            }
            if (!is_joinlist && !is_home_join && is_svml) g_in_joinlist.store(false, std::memory_order_release);
            if (is_home_join) {   // first JOIN GAME CROSS at 0.22 s; the retries cover a press dropped in the fade
                did_home_join = true;
                g_in_joinlist.store(true, std::memory_order_release);
                g_joinlist_tries.store(0, std::memory_order_release);
                g_joinlist_next_us.store(time_usec() + 220000ull, std::memory_order_release);
            }
            // Only auto-join from ListGames on initial entry: if the player intentionally left the lobby later,
            // never drag them back into the lobby by mashing CROSS.
            if (role == "join" && is_joinlist && !g_ever_entered_lobby.load(std::memory_order_acquire)) {
                // S2: online_s2_tick joins the first LAN record; the CROSS retries only start if it has not within 3 s
                const bool s2_join = s2_auto && ends_with_ci(name, "/unitylocallistgames.svml") &&
                                     g_s2_join_submits.load(std::memory_order_acquire) < 5;
                if (s2_join) {
                    g_s2_join_armed_us.store(time_usec(), std::memory_order_release);
                    g_s2_join_armed.store(true, std::memory_order_release);
                }
                g_in_joinlist.store(true, std::memory_order_release);
                g_joinlist_tries.store(0, std::memory_order_release);
                g_joinlist_next_us.store(time_usec() + (s2_join ? 3'000'000ull : 120000ull), std::memory_order_release);
            }
            if (is_lobby_page) {
                g_in_joinlist.store(false, std::memory_order_release);
                g_auto_pad.clear();
            }
        }
        if (left_lobby) {
            extern int net_send_ready(u8 ready);   // hle_net.cpp: the room drops this player's Ready
            net_send_ready(0);
            fprintf(stderr, "[net] lobby left\n");
        }
        if (is_lobby_page || is_joinlist) {
            fprintf(stderr, "[net] lobby ready: %s\n", name.c_str());
        }
    }
    if (online_qa_enabled() && is_svml)
        fprintf(stderr, "[qa] svml %s\n", name.c_str());
}

namespace {
// Host: what CreateGameFormG.svml's GameCreateForm submit does (UnityBrowser::OnFormSubmit 0x52D22C), without walking
// Home -> CreateGameForm -> Blank -> CreateGameFormG. The CREATE_GAME command then opens its success_href
// (unityLocalNewGameInit) itself, 0.2 s later (2026-12-08). Returns false when a check fails.
bool s2_host_create(PPUContext& c, u32 nav) {
    static u32 req = 0, pairs = 0, cmd = 0, err = 0, has_err = 0, url = 0, cal_val = 0;
    if (!req) {
        req = mem::alloc(0x1C0, 16);
        pairs = mem::alloc(11 * 8, 16);
        cmd = mem::alloc(0x180, 16);
        err = mem::alloc(16, 16);
        has_err = mem::alloc(16, 16);
        url = s2_guest_string("file://:0/HOST_SVML/Local/unityLocalNewGameInit.svml");
        cal_val = mem::alloc(8, 16);
        // the POST of CreateGameFormG as left by a real submit (OnlineGameOptions at NewGameInit, measured 2026-12-08:
        // 8 1 <cal> 0 3 1 0 1 0 0, GameStats bytes 02 00 00 00 00 01 00..): 8 players, GP, collisions on
        static const char* const kKeys[11] = {"MAXPLAYERS", "NUMPLAYERS", "GAMELEVEL", "RULESET", "GENERICFIELD1",
                                              "GENERICFIELD2", "GENERICFIELD3", "GENERICFIELD4", "GENERICFIELD5",
                                              "GENERICFIELD6", "GAMESTATS"};
        static const char* const kVals[11] = {"8", "1", "", "0", "3", "1", "0", "1", "0", "0", "200001000000000000000"};
        for (int i = 0; i < 11; i++) {
            st32(pairs + i * 8, s2_guest_string(kKeys[i]));
            st32(pairs + i * 8 + 4, i == 2 ? cal_val : s2_guest_string(kVals[i]));
        }
    }
    // circuit: the room's pick (F_TRACK) unless it is the HELLO default 1 while F1CE_GP_CAL names another (as did_form2)
    const int gp_cal = getenv("F1CE_GP_CAL") ? std::max(1, std::min(18, atoi(getenv("F1CE_GP_CAL")))) : 1;
    const int pend = g_pending_track_cal.load(std::memory_order_acquire);
    if (is_served_chill_cal(gp_cal) && (pend == 0 || (pend == 1 && gp_cal != 1)))
        g_pending_track_cal.store(gp_cal, std::memory_order_release);
    const int p2 = g_pending_track_cal.load(std::memory_order_acquire);
    const int cal = p2 >= 1 && p2 <= 18 ? p2 : gp_cal;
    snprintf((char*)gmem(cal_val), 8, "%d", cal);

    st32(kCreatePageNum, 1);   // CREATEGAME_PAGE pagenum=1, else F1CGREDIRECT (0x393354) leaves to LeaveMasterLobby
    // PLAYERSKILLLEVEL (+12) has no pair handler in 0x3440A0 and is -1 until the form pages run: 0x2F784C rejects < 0
    if ((s32)ld32(kGameOptions + 12) < 0) st32(kGameOptions + 12, 0);
    const u32 core = (u32)online_call(c, 0x00541CE0, {});
    const u32 tmpl = core ? (u32)online_call(c, 0x00542B3C, {core}) : 0;
    if (tmpl && mem::readable(tmpl, 0x1C0)) memcpy(gmem(req), gmem(tmpl), 0x1C0);
    else memset(gmem(req), 0, 0x1C0);
    const u64 ok_pairs = online_call(c, 0x003440A0, {kFormCallback, pairs, 11, req});   // options + packs req
    const u64 ok_opts = online_call(c, 0x002F784C, {kGameOptions});
    if ((u32)ok_pairs != 1 || (u32)ok_opts != 1) {
        fprintf(stderr, "[net] s2: host create rejected (pairs=%u options=%u):", (u32)ok_pairs, (u32)ok_opts);
        for (int k = 0; k < 10; k++) fprintf(stderr, " %d", (s32)ld32(kGameOptions + k * 4));
        fprintf(stderr, ", pad fallback\n");
        return false;
    }
    online_call(c, 0x005488B4, {kUnityLocal, req, 0});
    // UnityLocal CREATE_GAME (0x0F): cmdParams {u32 pageNav; CmdObj (success_href[0x101], linkOption @+260); +268; +272}
    memset(gmem(cmd), 0, 0x180);
    st32(cmd, nav);
    const u32 obj = cmd + 4;
    online_call(c, 0x0053083C, {obj});
    online_call(c, 0x005308CC, {obj, url});
    online_call(c, 0x00530900, {obj, 0});
    st32(err, 0), st32(err + 4, 0), st32(err + 8, 0xFFFFFFFFu);   // as sub_00010400 (0x6ABEE8)
    st32(has_err, 0);
    const u32 mgr = (u32)online_call(c, 0x00530BF4, {});
    if (mgr) online_call(c, 0x005314C0, {mgr, 0x0F, 0, cmd, err, has_err});
    online_call(c, 0x00530788, {obj});
    if (!mgr || (ld32(has_err) >> 24)) {
        fprintf(stderr, "[net] s2: host CREATE_GAME failed (mgr=%08x err=%u)\n", mgr, ld32(has_err) >> 24);
        return false;
    }
    fprintf(stderr, "[net] s2: host direct create cal=%d (%.2f s after Home)\n", cal,
            (time_usec() - g_s2_host_armed_us.load(std::memory_order_acquire)) / 1e6);
    return true;
}

// Joiner: the first LAN record in g_GameListCache (ld32(0x1100CBA4) + 4: records +28, count +32, 492 bytes each, +300
// = 0 for LAN; 0x538F9C) with a free slot. ListGames' own CROSS then joins it (SetGameDesc + JoinGamePopUp, 0x539508).
bool s2_join_record_ready() {
    const u32 cache = ld32(kGameListPtr);
    if (!cache || !mem::readable(cache, 64)) return false;
    const u32 records = ld32(cache + 4 + 28), count = ld32(cache + 4 + 32);
    if (!records || !count || count > 64 || !mem::readable(records, count * 492)) return false;
    for (u32 i = 0; i < count; i++) {
        const u32 rec = records + i * 492;
        const s32 maxp = (s32)ld32(rec + 0), nump = (s32)ld32(rec + 4);
        if (ld8(rec + 300) == 0 && (maxp <= 0 || nump < maxp)) {
            fprintf(stderr, "[net] s2: joiner record %u/%u ready (max=%d cur=%d cal=%u) -> CROSS\n", i, count, maxp,
                    nump, ld32(rec + 8));
            return true;
        }
    }
    return false;
}
}  // namespace

// cellSysutilCheckCallback (hle_misc.cpp, every frame on the main guest thread, also in the SVML menus where
// online_ticks_probe does not run): the only place S2 calls guest code. online_wad_probe runs inside the SVML loader and
// only arms and redirects.
void online_s2_tick(PPUContext& c) {
    const bool host = g_s2_host_armed.load(std::memory_order_acquire);
    const bool join = g_s2_join_armed.load(std::memory_order_acquire);
    if (!host && !join) return;
    if (g_ever_entered_lobby.load(std::memory_order_acquire)) {
        g_s2_host_armed.store(false, std::memory_order_release);
        g_s2_join_armed.store(false, std::memory_order_release);
        return;
    }
    if (join) {
        if (g_host_racing.load(std::memory_order_acquire) || !s2_join_record_ready()) return;
        g_s2_join_armed.store(false, std::memory_order_release);
        g_s2_join_submits.fetch_add(1, std::memory_order_acq_rel);
        g_joinlist_next_us.store(time_usec(), std::memory_order_release);   // the joinlist CROSS, now
        return;
    }
    if (time_usec() - g_s2_host_armed_us.load(std::memory_order_acquire) > 4'000'000ull) {
        g_s2_host_armed.store(false, std::memory_order_release);
        fprintf(stderr, "[net] s2: host never idle in 4 s, pad fallback\n");
        std::lock_guard lk(g_auto_pad_mtx);
        queue_host_create_macro();
        return;
    }
    if (ld32(kUnityPtr) != kUnityLocal || ld32(kUnityLocal + 180) != 5) return;
    const u32 app = ld32(kSvmlAppPtr);
    const u32 nav = app ? ld32(app + 68) : 0;
    if (!nav || !online_call(c, 0x005FFCB0, {nav})) return;   // IsPageLoaded
    g_s2_host_armed.store(false, std::memory_order_release);
    const bool ok = s2_host_create(c, nav);
    std::lock_guard lk(g_auto_pad_mtx);
    if (!ok) {
        queue_host_create_macro();
        return;
    }
    // Backup only if the command has not changed page in 0.6 s: CROSS opens JOIN GAME (the focused row) and
    // online_wad_probe sends that page load to unityLocalNewGameInit. The presses die with Home.
    g_s2_host_nav_pending.store(true, std::memory_order_release);
    for (int i = 0; i < 6; i++) queue_page_step(i ? 0.35 : 0.6, 0.10, 0, 0x40, 6);
}

// F_START (the room's Ready countdown ended): every member gets it; the master presses START RACE once its MasterLobby
// page is up (it may be on EDIT SETTINGS / SELECT TEAM / CHAT right now). Up to 3 tries 3 s apart, given up after 20 s;
// StartCountdown / StartRace (or the race itself) ends the request. A peer never presses: its page is never the master's.
void online_trigger_start_race() {
    if (!g_in_any_lobby.load(std::memory_order_acquire)) return;
    {
        std::lock_guard lk(g_auto_pad_mtx);
        g_start_req_us = time_usec();
        g_start_tries = 0;
        g_start_next_us = 0;
    }
    fprintf(stderr, "[net] start requested\n");
}

void online_auto_pad(u16& digital1, u16& digital2, u16 pressure[12]) {
    const u64 now = time_usec();
    std::lock_guard lk(g_auto_pad_mtx);
    if (g_start_req_us) {
        if (now - g_start_req_us > 20'000'000ull) {
            g_start_req_us = 0;
            fprintf(stderr, "[net] auto-start failed\n");
        } else if (g_page_is_master.load(std::memory_order_acquire) && g_auto_pad.empty() && g_start_tries < 3 &&
                   now >= g_start_next_us) {
            g_start_tries++;
            g_start_next_us = now + 3'000'000ull;
            // MasterLobbySR row 1 (EDIT SETTINGS) has up="host_startRace" (row 6): UP*1 + CROSS hits START RACE
            // directly on try 1 without risking a dropped press across 5 DOWN steps; retries step DOWN*1 + CROSS.
            if (g_start_tries == 1) {
                queue_page_step(0.05, 0.06, 0x10, 0, 2);   // UP -> host_startRace
            } else {
                queue_page_step(0.05, 0.06, 0x40, 0, 3);   // DOWN
            }
            queue_page_step(0.06, 0.10, 0, 0x40, 6);       // CROSS
            fprintf(stderr, "[net] auto-start: triggering START RACE (try %d)\n", g_start_tries);
        }
    }
    if (g_in_joinlist.load(std::memory_order_acquire)) {
        const u64 next_us = g_joinlist_next_us.load(std::memory_order_acquire);
        const int tries = g_joinlist_tries.load(std::memory_order_acquire);
        // Fast ~33 s burst (110 x 300 ms) for a host still booting, then gentle 2 s retries (up to ~3.5 min)
        // so a late joiner arriving mid-race enters automatically once the lobby reopens after the race.
        const bool host_racing = g_host_racing.load(std::memory_order_acquire);
        // S2 joins on its own while armed: its first 3 s keep the CROSS retries (pulled early by
        // online_notify_host_activity) from racing it into a second JoinGamePopUp
        const bool s2_owns = g_s2_join_armed.load(std::memory_order_acquire) &&
                             now - g_s2_join_armed_us.load(std::memory_order_acquire) < 3'000'000ull;
        if (!s2_owns && (tries < 200 || host_racing) && next_us && now >= next_us && g_auto_pad.empty()) {
            const u64 interval_us = tries < 110 && !host_racing ? 300000ull : 2000000ull;
            g_joinlist_tries.store(tries + 1, std::memory_order_release);
            g_joinlist_next_us.store(now + interval_us, std::memory_order_release);
            g_joinlist_last_us.store(now, std::memory_order_release);
            queue_page_step(0.0, 0.10, 0, 0x40, 6);   // retry CROSS until the host's MasterLobby broadcast arrives
            if (tries < 3 || (tries + 1) % 10 == 0) fprintf(stderr, "[net] joinlist try %d\n", tries + 1);
        }
    }
    while (!g_auto_pad.empty()) {
        AutoPadStep& st = g_auto_pad.front();
        if (st.page_gen && st.page_gen != g_page_gen) {
            g_auto_pad.pop_front();
            continue;
        }
        if (st.phase == 0) {
            if (st.wait_kb && !g_auto_kb.empty()) return;
            if (!st.anchor_us) st.anchor_us = now;
            if (now - st.anchor_us < st.delay_us) return;
            st.phase = 1, st.phase_us = now, st.reads = 0;
        }
        if (st.phase == 1) {
            if (st.reads < st.min_reads || now - st.phase_us < st.min_dur_us) {
                digital1 |= st.d1;
                digital2 |= st.d2;
                if (st.idx >= 0 && st.idx < 12) pressure[st.idx] = 255;
                st.reads++;
                return;
            }
            st.phase = 2, st.phase_us = now, st.reads = 0;
        }
        if (st.reads < st.gap_reads || now - st.phase_us < st.gap_us) {
            st.reads++;
            return;
        }
        if (st.arm_kb) g_auto_kb_base_us = now + 120000ull;   // the game's keyboard is opening: type into it
        g_auto_pad.pop_front();
    }
}

// hle_net.cpp: a host is visible (LAN datagram / READY presence 1) or mid-race (presence 2). A joiner on the game
// list presses JOIN at once instead of waiting out the retry interval; while the host races it keeps 2 s retries
// without the 200-try cap so it enters the next lobby.
// authoritative: READY presence (sets the racing state); else a datagram hint that only pulls the press forward. At most
// one press per 300 ms either way, so a stream of in-race datagrams never turns into CROSS mashing.
void online_notify_host_activity(bool host_in_race, bool authoritative) {
    const bool was = authoritative ? g_host_racing.exchange(host_in_race, std::memory_order_acq_rel)
                                   : g_host_racing.load(std::memory_order_acquire);
    if (!g_in_joinlist.load(std::memory_order_acquire)) return;
    if (host_in_race || was) {
        if (host_in_race && !was) fprintf(stderr, "[net] host race in progress; waiting for next lobby\n");
        return;
    }
    const u64 now = time_usec();
    const u64 soonest = g_joinlist_last_us.load(std::memory_order_acquire) + 300000ull;
    const u64 want = now > soonest ? now : soonest;
    if (g_joinlist_next_us.load(std::memory_order_acquire) > want) g_joinlist_next_us.store(want, std::memory_order_release);
}

bool online_kb_pop(u16& raw, u16& mkey) {
    const u64 now = time_usec();
    std::lock_guard lk(g_auto_pad_mtx);
    if (g_auto_kb.empty() || !g_auto_kb_base_us || now < g_auto_kb_base_us + g_auto_kb.front().t) return false;
    raw = g_auto_kb.front().raw;
    mkey = g_auto_kb.front().mkey;
    g_auto_kb.pop_front();
    return true;
}

void queue_pad_macro(const std::string& macro) {
    std::lock_guard lk(g_auto_pad_mtx);
    g_auto_pad.clear();
    // page_gen 0: these presses deliberately span the screens they move through
    if (macro == "down_cross") {
        // Under 6x F1CE_RACE_HANDOFF fast clock, holding DOWN >= 0.035s real exceeds the 0.20s game-clock auto-repeat
        // threshold and overshoots TestDrive -> RaceWeekend; use a single-read 15ms tap instead.
        queue_step(0.22, 0.015, 0x40, 0, 3, 0, false, false, 1);   // DOWN -> TestDrive (single tap)
        queue_step(0.16, 0.08, 0, 0x40, 6, 0);   // CROSS
        for (int k = 0; k < 6; k++) queue_step(0.45, 0.08, 0, 0x40, 6, 0);   // retry CROSS until cls.userSelect clears
    } else if (macro == "cross" || macro == "leave_garage") {
        queue_step(0.24, 0.08, 0, 0x40, 6, 0);
        for (int k = 0; k < 6; k++) queue_step(0.45, 0.08, 0, 0x40, 6, 0);   // retry CROSS across slow transitions
    }
}

// Entry of the net state logger 0x2CB68C (r3 = message): the master's "MASTER <state> ->-> <next>" and the client's
// "CLIENT <state>\n  ->->  <next>" for every transition, from the lobby to the race and back (master switch 0x2F2FC0:
// SetRaceStartTime 0x2F3B80 -> EvilE3Hack143 once predicate 0x2E9EF8 has stored a start time).
void online_grid_probe(PPUContext& c) {
    const u32 at = (u32)c.r[3];
    if (!mem::readable(at, 1)) return;
    std::string state;
    state.reserve(128);
    for (u32 i = 0; i < 128 && mem::readable(at + i, 1); ++i) {
        char ch = (char)ld8(at + i);
        if (!ch) break;
        state.push_back(ch);
    }
    const size_t arrow = state.find("->->");
    if (arrow == std::string::npos) return;
    // Only the client machine's CLSTATE_RACING: every machine (the host too) runs the client state machine, and the
    // master's "->-> RunningRace" comes ~12 s earlier, during the start overlay (the host's keys switched to driving).
    const size_t racing_at = state.rfind("CLSTATE_RACING");
    const bool entering_race = racing_at != std::string::npos && racing_at > arrow;
    if (entering_race) {
        extern void net_send_presence(u8 state);   // hle_net.cpp: F_PRESENCE racing
        net_send_presence(2);
        if (!g_race_announced.exchange(true, std::memory_order_acq_rel)) {
            fprintf(stderr, "[net] race running\n");
            std::lock_guard lk(g_auto_pad_mtx);
            g_start_req_us = 0;
        }
        g_online_racing.store(true, std::memory_order_release);
        g_race_running_us.store(time_usec(), std::memory_order_release);
        g_any_car_moved.store(false, std::memory_order_release);
        g_fast_finish_fired.store(false, std::memory_order_release);
    }
    if (online_qa_enabled()) fprintf(stderr, "[qa] online grid %s\n", state.c_str());
    if (state.find("MainRaceDisplayResults") != std::string::npos || state.find("CLSTATE_RACEOVER") != std::string::npos) {
        g_online_racing.store(false, std::memory_order_release);
        g_race_running_us.store(0, std::memory_order_release);
        g_any_car_moved.store(false, std::memory_order_release);
        g_fast_finish_fired.store(false, std::memory_order_release);
        if (g_race_announced.exchange(false, std::memory_order_acq_rel)) {
            fprintf(stderr, "[net] race over\n");
            // Keep F_PRESENCE at 2 (not-in-lobby) while on the Results screen so room.mjs never fires F_START
            // prematurely before players actually return to MasterLobbySR / PeerLobbySR (which sends F_PRESENCE(1)).
        }
        fprintf(stderr, "[qa] online race_end %s\n", state.c_str());
    }
}

bool online_is_racing() {
    return g_online_racing.load(std::memory_order_relaxed);
}

void online_set_pending_track(int cal) {
    if (is_served_chill_cal(cal)) g_pending_track_cal.store(cal, std::memory_order_release);
}

// Probe at ONLINE.BIN 0x2DEA70 (sub_002DE95C, right before sub_002F57C0(OnlineGameOptions*) checks dirty byte +784):
// 1. Applies room-voted / auto-rotated circuit directly to OnlineGameOptions (+8) on the active Master (initial OR
//    post-migration!), calls sub_002F8458(opt, 1) to repack GameStats, and sets dirty +784=1 so sub_002DE95C broadcasts
//    the updated circuit over LAN to all peers and updates userfeedBackCircuit with zero reload.
// 2. Clamps manual EDIT SETTINGS picks to served chill circuits (prevents hanging on an unserved .wad) and echoes
//    manual host circuit changes back to room.mjs.
void online_options_probe(PPUContext& c) {
    if (!g_in_any_lobby.load(std::memory_order_acquire) || !g_page_is_master.load(std::memory_order_acquire)) return;
    const u32 opt = (u32)c.r[3];
    if (!opt || !mem::readable(opt, 788)) return;
    const int cur = (int)ld32(opt + 8);
    int want = g_pending_track_cal.load(std::memory_order_acquire);

    // Only treat a local circuit difference as a manual EDIT SETTINGS change within 2 s of visiting EditSettings
    // (otherwise transient GameStats state before LAN broadcast completes would bounce votes back to the old track).
    const u64 edit_until = g_edit_settings_until_us.load(std::memory_order_acquire);
    if (edit_until && time_usec() <= edit_until && cur > 0 && cur != want) {
        g_edit_settings_until_us.store(0, std::memory_order_release);
        const int clamped = clamp_served_chill_cal(cur);
        if (clamped != cur) {
            want = clamped;
            g_pending_track_cal.store(clamped, std::memory_order_release);
        } else {
            g_pending_track_cal.store(cur, std::memory_order_release);
            extern int net_send_vote(u8 cal_id);
            net_send_vote((u8)cur);
            return;
        }
    }

    if (want <= 0 || !is_served_chill_cal(want)) {
        if (cur > 0 && !is_served_chill_cal(cur)) {
            want = clamp_served_chill_cal(cur);
        } else {
            return;
        }
    }
    // one apply per target: the LAN GameStats round-trip takes a while to settle, during which cur != want on every
    // call; re-applying then re-packs GameStats ~20x in 0.4 s. Retry once only if still unsettled after 1.5 s.
    static int s_applied_want = 0;
    static u64 s_applied_us = 0;
    if (cur == want) {
        s_applied_want = 0;
        return;
    }
    const u64 now_us = time_usec();
    if (want == s_applied_want && now_us - s_applied_us < 1'500'000ull) return;
    s_applied_want = want;
    s_applied_us = now_us;

    // Apply winning circuit directly into OnlineGameOptions and trigger LAN GameStats broadcast + UI refresh.
    st32(opt + 8, (u32)want);
    {
        const PPUContext saved = c;
        c.r[3] = opt;
        c.r[4] = 1;
        call_indirect(c, 0x2F8458u);
        c = saved;
    }
    st8(opt + 784, 1);
    fprintf(stderr, "[net] master circuit applied cal=%d (was %d)\n", want, cur);
}

// Opt-in deterministic E2E hooks on ONLINE.BIN 0x2CB938 & 0x31D0A8 (called from sub_002E9D60):
// completely inert unless F1CE_ONLINE_FAST_FINISH=<secs> is set. Signals leader finish at 0x2E9D84
// so sub_002E9D60 runs its real end-time setup + network broadcast, with the 110s FIA timer shortened to 2s.
bool online_race_done_hook(PPUContext& c) {
    static const double fast_s = getenv("F1CE_ONLINE_FAST_FINISH") ? atof(getenv("F1CE_ONLINE_FAST_FINISH")) : 0.0;
    if (fast_s <= 0.0 || (u32)c.lr != 0x2E9D84u) return false;
    const u64 start_us = g_race_running_us.load(std::memory_order_acquire);
    if (!start_us || !g_any_car_moved.load(std::memory_order_acquire)) return false;
    if ((time_usec() - start_us) / 1e6 < fast_s) return false;
    if (!g_fast_finish_fired.exchange(true, std::memory_order_acq_rel)) {
        fprintf(stderr, "[qa] online fast_finish triggered after %.1fs\n", fast_s);
    }
    c.r[3] = 0;   // 0 = leader has finished all laps -> enters L_2E9DC0 / L_2E9DF4
    return true;
}

bool online_end_timer_hook(PPUContext& c) {
    static const double fast_s = getenv("F1CE_ONLINE_FAST_FINISH") ? atof(getenv("F1CE_ONLINE_FAST_FINISH")) : 0.0;
    if (fast_s > 0.0 && (u32)c.lr == 0x2E9E20u) {
        c.r[4] = (c.r[4] - 0x1ADB0ull + 2000ull) & 0xFFFFFFFFull;   // 2s post-finish window instead of 110s
    }
    return false;
}

// sub_002F1808(r3 = obj), case 7 e_kNeS_CountingDownToLoad (0x2F3460 -> 0x2F3498): gates the load countdown on
// elapsed ms against three thresholds that sub_002EAC80 initialises to obj+8 = 6000, obj+12 = 8000, obj+16 = 10000.
// Scale all three to F1CE_ONLINE_LOAD_COUNTDOWN_MS (default 1200, clamp 0..10000), keeping the retail 6:8:10 ratio.
// Patched only while the untouched retail values are present, so it writes once per countdown object.
void online_load_countdown_probe(PPUContext& c) {
    const u32 obj = (u32)c.r[3];
    if (!obj || !mem::readable(obj, 24)) return;
    if (ld32(obj + 8) != 6000u || ld32(obj + 12) != 8000u || ld32(obj + 16) != 10000u) return;
    static const int cd_ms = [] {
        const char* v = getenv("F1CE_ONLINE_LOAD_COUNTDOWN_MS");
        return std::max(0, std::min(10000, v && *v ? atoi(v) : 1200));
    }();
    if (cd_ms >= 10000) return;
    st32(obj + 8, (u32)(cd_ms * 6 / 10));
    st32(obj + 12, (u32)(cd_ms * 8 / 10));
    st32(obj + 16, (u32)cd_ms);
    static bool logged = false;
    if (!logged) { logged = true; fprintf(stderr, "[net] load countdown %d ms (retail 10000)\n", cd_ms); }
}

// Each car's speed (+0x3C0, m/s, as EBOOT's car_log.cpp; in ONLINE.BIN 0 on the grid and 45-68 m/s after lights
// out, 2026-12-02), every 2 s per car while it moves or once when it stops. Which car is the AI's is not known here:
// EBOOT's entity offsets (+0x115C, +0x138 vs +0x28) read 0 for the AI car too.
void mfd_controller_tick(bool driving);   // hle_mfd.cpp
void online_car_probe(PPUContext& c) {
    if (g_online_racing.load(std::memory_order_acquire)) mfd_controller_tick(true);
    static const bool fast_on = getenv("F1CE_ONLINE_FAST_FINISH") != nullptr;
    if (!online_qa_enabled() && !fast_on) return;
    const u32 car = (u32)c.r[3];
    if (!mem::readable(car + 0x3C0, 4)) return;
    const u32 bits = ld32(car + 0x3C0);
    float v;
    memcpy(&v, &bits, 4);
    struct Seen { u32 car; double t; bool moving; };
    static Seen seen[32];
    static int n = 0;
    Seen* s = nullptr;
    for (int i = 0; i < n; i++) if (seen[i].car == car) s = &seen[i];
    if (!s) { if (n == 32) return; s = &seen[n++]; *s = {car, -1e9, false}; }
    const double t = time_usec() / 1e6;
    const bool moving = v > 1.0f;
    if (v > 2.0f) g_any_car_moved.store(true, std::memory_order_release);
    if (!online_qa_enabled()) return;
    if (t - s->t < 2.0 && moving == s->moving) return;
    if (!moving && !s->moving && s->t > -1e9) return;
    s->t = t;
    s->moving = moving;
    fprintf(stderr, "[qa] online car %08x v=%.1f\n", car, v);
}

// Keep ONLINE.BIN's GhostAlphaFader (NetCarEntry + 0x1718) permanently SOLID (state=0, alpha=1.0f, blinkTimer=0).
// Hooked on 0x67B2F0 (SnapToGhost) and 0x67B4DC (SetTarget): eliminates all semi-transparent, 4 Hz blinking,
// stopped-grid, spline-snap, and AI-proximity (< 6.56 m) car ghosting while leaving Qualifying hidden cars and
// Time Trial ghost0 completely untouched.
bool online_ghost_solid_hook(PPUContext& c) {
    const u32 fader = (u32)c.r[3];
    if (!fader || !mem::readable(fader, 20)) return false;
    st32(fader + 0x00, 0);          // state = 0 (SOLID)
    st8 (fader + 0x04, 0);          // wantGhost = 0
    st32(fader + 0x08, 0x3F800000); // curAlpha = 1.0f
    st32(fader + 0x0C, 0x3F800000); // prevAlpha = 1.0f
    st32(fader + 0x10, 0);          // blinkTimer = 0
    return true;
}

// Runs right before 0x670C3C: st32(c.r[18] + 32, (u32)c.r[0]) in sub_00670A5C (NetCarManager::UpdateGhostStates).
// Keeps carPhys + 0x20 = 0 (SOLID car-to-car collision) in Race mode for active cars unless another active car is
// literally interpenetrating (< 2.0 m center-to-center), preventing both phasing and lag-teleport physics explosions.
void online_coll_solid_probe(PPUContext& c) {
    if (c.r[16] != 0) return;  // keep Qualifying non-colliding
    const u32 phys = (u32)c.r[18];
    if (!phys || !mem::readable(phys + 0x5F4, 4)) return;
    if ((ld32(phys + 0x5F0) & 0x8u) == 0) return;  // physics not active yet (spawning)
    const u32 mgr_slot = (u32)(c.r[2] + 32368);
    if (!mem::readable(mgr_slot, 4)) return;
    const u32 mgr_ptr_ea = ld32(mgr_slot); // 0x102865E8
    if (!mgr_ptr_ea || !mem::readable(mgr_ptr_ea, 16)) return;
    const u32 car_arr = ld32(mgr_ptr_ea + 12);
    const u32 bitmask_ptr = ld32(mgr_ptr_ea + 8);
    const u32 n_cars = ld32(mgr_ptr_ea + 0);
    const u32 me_idx = (u32)c.r[29];
    const float mx = ldf32(phys + 0xE0), my = ldf32(phys + 0xE4), mz = ldf32(phys + 0xE8);
    if (car_arr && bitmask_ptr && mem::readable(bitmask_ptr, 4)) {
        const u32 mask = ld32(bitmask_ptr);
        for (u32 j = 0; j < 22 && j < n_cars; j++) {
            if (j == me_idx || !(mask & (1u << j))) continue;
            const u32 ent_ec = car_arr + j * 0x2A0u + 0xECu;
            if (!mem::readable(ent_ec, 4)) continue;
            const u32 op = ld32(ent_ec);
            if (!op || !mem::readable(op + 0xECu, 4)) continue;
            const float dx = ldf32(op + 0xE0) - mx;
            const float dy = ldf32(op + 0xE4) - my;
            const float dz = ldf32(op + 0xE8) - mz;
            if (dx * dx + dy * dy + dz * dz < 4.0f) return; // truly overlapping -> keep collMode=3
        }
    }
    c.r[0] = 0;  // write carPhys + 0x20 = 0 (SOLID)
}
