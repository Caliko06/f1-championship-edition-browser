// HLE: sys_net (BSD sockets), cellNetCtl and the bits of sceNp that ONLINE.BIN imports, on a virtual LAN.
//
// Multiplayer is the separate executable ONLINE.BIN (f1ce_online, started by the front end's exitspawn). Its online
// framework is SCE-RT "Unity" (Medius lobby + DME peer networking, SVML menu pages in online.wad); the Medius servers
// are gone, but the same front end has a LAN mode (Multiplayer > Play LAN: UNITY CHANGEMODE forwardmode="LAN") that
// finds and plays games over the local network with plain sockets. All of its socket traffic goes through one thin
// platform layer (0x56D364..0x56F4D0), so the sockets here only need BSD semantics.
//
// As in Yuzu/Eden's multiplayer rooms, the LAN is virtual: each game gets an address on 10.13.37.0/24 and every packet
// to another member (datagrams, broadcasts and TCP-like streams) is relayed through a room server over one TCP
// connection per member. The host runs the room inside its game (port forwarding needed only there) and is a member
// like the others; f1ce_online --room runs a room alone. Without a room the game is alone on its LAN (loopback only).
//
//   F1CE_NET_MODE=host|join   host: run a room and join it; join: join the room at F1CE_NET_ADDR
//   F1CE_NET_ADDR=<host>[:port]  (join) the room's address
//   F1CE_NET_PORT=<port>      the room's TCP port (default 51015)
//   F1CE_NET_NAME=<nickname>  shown to the other members (default: player)
//   F1CE_NET_PASSWORD=<text>  optional; a room with one admits only members giving the same
//   F1CE_NET_LOG=1            logs every socket call (discovery and protocol debugging)
//   Browser: ONLINE.BIN joins the same-origin /room WebSocket unless F1CE_NET_MODE=off.
//
// Room protocol (between hosts only, little endian): frames {u32 length, u8 type, body}. HELLO {u32 magic, u32
// version, char name[16], char password[32]} -> WELCOME {u32 address} or REJECT {text}; MEMBERS {u32 n, n x {u32
// address, char name[16]}} on every join and leave; PACKET {u32 source, u32 destination, u8 kind, ...} in both
// directions: the room sets the source to the sender's address and forwards by destination (a broadcast address: to
// everyone else). Kinds: DGRAM {u16 sport, u16 dport, data}, SYN {u32 cid, u16 sport, u16 dport}, SYNACK {u32 cid,
// u8 ok}, DATA {u32 initiator, u32 cid, data}, FIN {u32 initiator, u32 cid}. A stream is named by its initiator's
// address and the initiator's connection id.
//
// Browser room extras (deploy/room.mjs, web/serve.py): SIGNAL {u32 peer, u8 kind (1 offer, 2 answer, 3 candidate,
// 4 bye), utf8 payload <= 8192} relays WebRTC signalling (sent with the destination, received with the source);
// PRESENCE {u8 state: 0 booting, 1 in lobby, 2 racing}; READY may carry n x u8 presence after its n x 5 entries;
// PING/PONG {u32 token, u32 t_ms} (the room echoes PONG) measure the WebSocket round trip.
// Browser datagrams (K_DGRAM, unicast) take a direct WebRTC data channel (unordered, no retransmits: UDP semantics)
// to a member when one is open (index.html window.__fceP2P), else the room; streams (SYN/SYNACK/DATA/FIN) always go
// through the room so they never reorder. F1CE_NO_P2P=1 keeps every packet on the room (A/B and debugging).
#include "host.h"
#include "kernel.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <vector>

#ifdef F1CE_WEB_ROOM
#include <emscripten/threading.h>
#include <emscripten/websocket.h>
using hsock = EMSCRIPTEN_WEBSOCKET_T;
constexpr hsock INVALID_SOCKET = -1;
static void hclose_main(void* arg) {
    const hsock s = (hsock)(intptr_t)arg;
    if (s <= 0) return;
    emscripten_websocket_close(s, 1000, nullptr);
    emscripten_websocket_delete(s);
}
static void hclose(hsock s) {
    if (s <= 0) return;
    if (emscripten_is_main_runtime_thread()) hclose_main((void*)(intptr_t)s);
    else emscripten_async_run_in_main_runtime_thread(EM_FUNC_SIG_VI, (void*)hclose_main, (void*)(intptr_t)s);
}
#elif defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
using hsock = SOCKET;
static void hclose(hsock s) { closesocket(s); }
#else
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
using hsock = int;
#define INVALID_SOCKET (-1)
static void hclose(hsock s) { close(s); }
#endif

void sysutil_post_event(u32 status, u32 param);   // hle_misc.cpp
void online_trigger_start_race();                 // hle_online_qa.cpp
void online_set_pending_track(int cal);           // hle_online_qa.cpp
void online_notify_host_activity(bool host_in_race, bool authoritative = true);
extern std::atomic<bool> g_host_racing;   // hle_online_qa.cpp   // hle_online_qa.cpp: joinlist presses JOIN at once
bool online_is_racing();                          // hle_online_qa.cpp
void net_send_presence(u8 state);                 // below; hle_online_qa.cpp drives it
void net_send_role(bool is_host);                 // below; hle_online_qa.cpp drives it
int net_send_vote(u8 cal_id);                     // below; lobby map vote / track sync

namespace {
// ------------------------------------------------------------------ constants
constexpr u32 kSubnet = 0x0A0D2500;   // 10.13.37.0/24
constexpr u32 kBroadcast = kSubnet | 0xFF;
constexpr u32 kLoopback = 0x7F000001;
constexpr u32 kMagic = 0x45433146;    // "F1CE"
constexpr u32 kVersion = 1;
constexpr u16 kDefaultPort = 51015;

enum : u8 { F_HELLO = 1, F_WELCOME, F_REJECT, F_MEMBERS, F_PACKET, F_READY, F_START, F_SIGNAL, F_PRESENCE, F_PING, F_PONG, F_VOTE, F_TRACK, F_ROLE };
constexpr u8 F_P2P_RX = 0xF0;   // internal (never on the wire): a datagram that came over a WebRTC data channel
constexpr u8 F_TICK = 0xF1;     // internal: recv_frame waited 5 s with nothing to read (room_reader's ping clock)
enum : u8 { K_DGRAM = 1, K_SYN, K_SYNACK, K_DATA, K_FIN };

// sys_net errno values (BSD)
enum : s32 {
    E_BADF = 9, E_INVAL = 22, E_PIPE = 32, E_WOULDBLOCK = 35, E_INPROGRESS = 36, E_ALREADY = 37, E_NOTSOCK = 38,
    E_DESTADDRREQ = 39, E_MSGSIZE = 40, E_PROTOTYPE = 41, E_NOPROTOOPT = 42, E_AFNOSUPPORT = 47, E_ADDRINUSE = 48,
    E_NETUNREACH = 51, E_CONNRESET = 54, E_ISCONN = 56, E_NOTCONN = 57, E_TIMEDOUT = 60, E_CONNREFUSED = 61,
};

const bool g_log = getenv("F1CE_NET_LOG") && atoi(getenv("F1CE_NET_LOG")) != 0;
#define NLOG(...) do { if (g_log) LOG_I("net: " __VA_ARGS__); } while (0)

std::string ip_str(u32 a) {
    char b[20];
    snprintf(b, sizeof(b), "%u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255);
    return b;
}
bool is_broadcast(u32 a) { return a == 0xFFFFFFFF || a == kBroadcast; }

// ------------------------------------------------------------------ room transport
#ifndef F1CE_WEB_ROOM
void net_startup() {
#ifdef _WIN32
    static bool done = [] { WSADATA d; return WSAStartup(MAKEWORD(2, 2), &d) == 0; }();
    (void)done;
#endif
}
bool send_all(hsock s, const u8* p, size_t n) {
    while (n) {
        const int k = ::send(s, (const char*)p, (int)std::min<size_t>(n, 1 << 20), 0);
        if (k <= 0) return false;
        p += k, n -= (size_t)k;
    }
    return true;
}
bool recv_all(hsock s, u8* p, size_t n) {
    while (n) {
        const int k = ::recv(s, (char*)p, (int)n, 0);
        if (k <= 0) return false;
        p += k, n -= (size_t)k;
    }
    return true;
}
#endif
void put_le32(std::vector<u8>& v, u32 x) { for (int i = 0; i < 4; i++) v.push_back((u8)(x >> (8 * i))); }
void put_le16(std::vector<u8>& v, u16 x) { v.push_back((u8)x); v.push_back((u8)(x >> 8)); }
u32 get_le32(const u8* p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
u16 get_le16(const u8* p) { return (u16)(p[0] | p[1] << 8); }
void put_str(std::vector<u8>& v, const std::string& s, size_t n) {
    for (size_t i = 0; i < n; i++) v.push_back(i < s.size() && i + 1 < n ? (u8)s[i] : 0);
}
std::string get_str(const u8* p, size_t n) { return std::string((const char*)p, strnlen((const char*)p, n)); }
// a frame: u32 length (type + body), u8 type, body
std::vector<u8> frame(u8 type) { return {0, 0, 0, 0, type}; }
#ifdef F1CE_WEB_ROOM
std::atomic<int> g_presence{-1}, g_presence_sent{-1};   // F_PRESENCE wanted / last sent on this room socket
std::atomic<int> g_role_sent{-1};                       // F_ROLE last sent (0=peer, 1=host)
std::string g_web_name, g_web_password;
#endif
std::vector<u8> room_hello(const std::string& name, const std::string& password) {
    std::vector<u8> f = frame(F_HELLO);
    put_le32(f, kMagic), put_le32(f, kVersion), put_str(f, name, 16), put_str(f, password, 32);
    // bytes 56..63: the tab's session nonce (F1CE_NET_NONCE, 16 hex chars; the server replaces a stale socket of the
    // same tab instead of counting a ghost member), byte 64: bit 0 host role, bit 1 CAP_TRACK
    u64 nonce = 0;
    if (const char* e = getenv("F1CE_NET_NONCE"); e && strlen(e) == 16) {
        for (const char* p = e; *p; ++p) {
            const char ch = *p;
            const int d = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
            if (d < 0) { nonce = 0; break; }
            nonce = nonce << 4 | (u64)d;
        }
    }
    for (int i = 0; i < 8; i++) f.push_back((u8)(nonce >> (8 * i)));
    const char* role = getenv("F1CE_NET_ROLE");
    bool is_host = role && strcmp(role, "host") == 0;
#ifdef F1CE_WEB_ROOM
    const int live_role = g_role_sent.load(std::memory_order_acquire);
    if (live_role >= 0) is_host = (live_role == 1);
#endif
    // bit 0: host role; bit 1: client understands F_TRACK / F_VOTE / F_ROLE
    f.push_back((u8)((is_host ? 1 : 0) | 2));
    return f;
}
u32 now_ms32() {
    return (u32)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
#ifdef F1CE_WEB_ROOM
// Transport counters ([net] transport): datagrams over WebRTC vs the room, stream bytes frames over the room.
std::atomic<u64> g_p2p_tx_dgrams{0}, g_p2p_rx_dgrams{0}, g_ws_tx_dgrams{0}, g_ws_rx_dgrams{0}, g_ws_tx_data{0},
    g_ws_rx_data{0}, g_p2p_rx_dropped{0};
std::atomic<u8> g_p2p_open[256];                 // [addr & 0xFF]: a data channel to that member is open
std::atomic<u8> g_room_peer[256];                // [addr & 0xFF]: another live member in the room (from F_MEMBERS)
std::atomic<u32> g_p2p_rtt_ms[256];              // its round trip (index.html getStats), 0: unknown
std::atomic<u32> g_ws_rtt_ms{0};                 // the room's round trip (F_PING / F_PONG)
bool p2p_enabled() {
    static const bool on = [] {
        const char* e = getenv("F1CE_NO_P2P");
        return !(e && *e && *e != '0');
    }();
    return on;
}

// Non-blocking room send: emscripten_websocket_send_binary is a synchronous proxy to the browser thread, so a guest
// thread that called it waited for the page (holding g.room_send_m). Frames go into one FIFO instead, drained in order
// on the browser thread by a single scheduled task. A datagram for a member with an open data channel (p2p_dst) is
// tried there first and falls back to the room when the channel is closed or congested.
struct TxItem { hsock s; std::vector<u8> f; u32 p2p_dst; bool reliable; };
struct WebTx {
    std::mutex m;
    std::deque<TxItem> q;
    size_t bytes = 0;
    std::atomic<bool> scheduled{false};
} g_tx;
void web_room_closed();
hsock web_current_sock();
}  // namespace
// index.html window.__fceP2P.send: 1 when the data channel to dst took the datagram (body: u16 sport, u16 dport, data)
// reliable=1 during lobby/countdown/results (ordered reliable channel); reliable=0 during active race (ordered partial-reliability).
EM_JS(int, web_p2p_send, (unsigned dst, const unsigned char* p, unsigned n, int reliable), {
    const P = typeof window !== 'undefined' ? window.__fceP2P : null;
    if (!P || !P.send) return 0;
    const at = p >>> 0;
    return P.send(dst >>> 0, HEAPU8.slice(at, at + n), !!reliable) ? 1 : 0;
});
namespace {
void web_flush_tx() {
    g_tx.scheduled.store(false, std::memory_order_release);
    std::deque<TxItem> batch;
    {
        std::lock_guard lk(g_tx.m);
        batch.swap(g_tx.q);
        g_tx.bytes = 0;
    }
    for (TxItem& it : batch) {
        // F_PACKET frame: u32 len, u8 type, u32 src, u32 dst, u8 kind, body
        const bool pkt = it.f.size() >= 14 && it.f[4] == F_PACKET;
        const u8 kind = pkt ? it.f[13] : 0;
        if (it.p2p_dst && pkt && kind == K_DGRAM &&
            web_p2p_send(it.p2p_dst, it.f.data() + 14, (unsigned)(it.f.size() - 14), it.reliable ? 1 : 0)) {
            g_p2p_tx_dgrams.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (kind == K_DGRAM) g_ws_tx_dgrams.fetch_add(1, std::memory_order_relaxed);
        else if (kind == K_DATA) g_ws_tx_data.fetch_add(1, std::memory_order_relaxed);
        if (emscripten_websocket_send_binary(it.s, it.f.data(), (u32)it.f.size()) != EMSCRIPTEN_RESULT_SUCCESS) {
            if (it.s == web_current_sock()) web_room_closed();
            return;   // the rest of the batch belonged to the same (now closed) socket
        }
    }
}
bool web_queue(hsock s, std::vector<u8> f, u32 p2p_dst, bool reliable = false) {
    bool overflow = false;
    {
        std::lock_guard lk(g_tx.m);
        g_tx.bytes += f.size();
        overflow = g_tx.bytes > (32u << 20);   // the page has not run for a long time: end the room like the inbox
        if (overflow) { g_tx.q.clear(); g_tx.bytes = 0; }
        else g_tx.q.push_back({s, std::move(f), p2p_dst, reliable});
    }
    if (overflow) {   // (callers may hold g.room_send_m: close from the browser thread, never wait for it here)
        fprintf(stderr, "[net] room send backlog overflow (32 MB)\n");
        if (emscripten_is_main_runtime_thread()) web_room_closed();
        else emscripten_async_run_in_main_runtime_thread(EM_FUNC_SIG_V, (void*)web_room_closed);
        return false;
    }
    if (emscripten_is_main_runtime_thread()) web_flush_tx();   // (the WebSocket open callback, signalling from JS)
    else if (!g_tx.scheduled.exchange(true, std::memory_order_acq_rel))
        emscripten_async_run_in_main_runtime_thread(EM_FUNC_SIG_V, (void*)web_flush_tx);
    return true;
}
#endif
bool send_frame(hsock s, std::vector<u8>& f, u32 p2p_dst = 0, bool reliable = false) {
    const u32 n = (u32)f.size() - 4;
    for (int i = 0; i < 4; i++) f[i] = (u8)(n >> (8 * i));
#ifdef F1CE_WEB_ROOM
    return web_queue(s, f, p2p_dst, reliable);
#else
    (void)p2p_dst; (void)reliable;
    return send_all(s, f.data(), f.size());
#endif
}
#ifdef F1CE_WEB_ROOM
// Leave guest socket delivery on the room reader pthread so WebSocket callbacks never take guest locks.
struct WebRoom {
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::vector<u8>> inbox;
    std::deque<std::vector<u8>> p2p_rx;   // {u32 src, K_DGRAM body}: bounded apart, a full queue drops datagrams only
    bool closed = false;
    hsock sock = INVALID_SOCKET;
    std::vector<u8> hello;   // owned by the browser thread
} g_web;

hsock web_current_sock() {
    std::lock_guard lk(g_web.m);
    return g_web.sock;
}
void web_room_closed() {
    hsock to_close = INVALID_SOCKET;
    {
        std::lock_guard lk(g_web.m);
        if (!g_web.closed) fprintf(stderr, "[net] room connection lost\n");   // the page shows it (index.html watch)
        g_web.closed = true;
        to_close = g_web.sock;
        g_web.sock = INVALID_SOCKET;
    }
    for (int i = 0; i < 256; i++) g_room_peer[i].store(0, std::memory_order_relaxed);
    g_web.cv.notify_one();
    if (to_close != INVALID_SOCKET) emscripten_websocket_close(to_close, 1000, "closed");
}

struct WebConnect { std::vector<u8> hello; hsock socket = INVALID_SOCKET; };
static std::string web_room_path() {
    const char* r = getenv("F1CE_NET_ROOM");
    if (!r || !*r) return "/room";
    std::string id;
    // The server grammar (worker.mjs / serve.py ROOM_ID_RE): [a-z0-9_-]{1,32}; anything else is a 400 there.
    for (const char* p = r; *p && id.size() < 32; ++p) {
        if (*p >= 'A' && *p <= 'Z') id.push_back((char)(*p - 'A' + 'a'));
        else if ((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '_') id.push_back(*p);
    }
    if (id == "info") id.clear(); // "/room/info" is the lobby's info page, not a room
    std::string path = id.empty() ? "/room" : ("/room/" + id);
    if (const char* tr = getenv("F1CE_QR_TRACK"); tr && *tr) {
        std::string clean_tr;
        for (const char* p = tr; *p && clean_tr.size() < 24; ++p) {
            if (*p >= 'A' && *p <= 'Z') clean_tr.push_back((char)(*p - 'A' + 'a'));
            else if ((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '_') clean_tr.push_back(*p);
        }
        if (!clean_tr.empty()) path += "?track=" + clean_tr;
    }
    return path;
}
void open_web_room(void* opaque) {
    static std::string s_path;
    s_path = web_room_path();
    EmscriptenWebSocketCreateAttributes attrs{s_path.c_str(), nullptr, true};
    const hsock s = emscripten_websocket_new(&attrs);
    if (s <= 0) return;
    auto& request = *static_cast<WebConnect*>(opaque);
    {
        std::lock_guard lk(g_web.m);
        g_web.sock = s;
        g_web.closed = false;
    }
    g_web.hello = std::move(request.hello);
    emscripten_websocket_set_onmessage_callback(s, nullptr, [](int, const EmscriptenWebSocketMessageEvent* e, void*) {
        if (e->isText || e->numBytes < 5 || e->numBytes > ((16u << 20) + 4) || get_le32(e->data) != e->numBytes - 4) {
            web_room_closed();
            return true;
        }
        std::vector<u8> packet(e->data + 4, e->data + e->numBytes);
        bool overflow = false;
        {
            std::lock_guard lk(g_web.m);
            if (g_web.closed) return true;
            // dropping a frame would lose a reliable K_DATA chunk and desync a stream silently: end the room instead
            overflow = g_web.inbox.size() >= 1024;
            if (!overflow) g_web.inbox.push_back(std::move(packet));
        }
        if (overflow) {
            fprintf(stderr, "[net] room inbox overflow (1024 frames)\n");
            web_room_closed();
            return true;
        }
        g_web.cv.notify_one();
        return true;
    });
    emscripten_websocket_set_onerror_callback(s, nullptr, [](int, const EmscriptenWebSocketErrorEvent*, void*) {
        web_room_closed();
        return true;
    });
    emscripten_websocket_set_onclose_callback(s, nullptr, [](int, const EmscriptenWebSocketCloseEvent*, void*) {
        web_room_closed();
        return true;
    });
    emscripten_websocket_set_onopen_callback(s, nullptr, [](int, const EmscriptenWebSocketOpenEvent* e, void*) {
        if (!send_frame(e->socket, g_web.hello)) web_room_closed();
        g_web.hello.clear();
        return true;
    });
    request.socket = s;
}

bool recv_frame(hsock, u8& type, std::vector<u8>& body, bool handshake = false) {
    std::unique_lock lk(g_web.m);
    auto ready = [handshake] { return g_web.closed || !g_web.inbox.empty() || (!handshake && !g_web.p2p_rx.empty()); };
    if (!g_web.cv.wait_for(lk, std::chrono::seconds(5), ready) && !handshake) {
        type = F_TICK;
        body.clear();
        return true;
    }
    if (g_web.closed && g_web.inbox.empty()) return false;
    if (g_web.inbox.empty()) {
        if (handshake || g_web.p2p_rx.empty()) return false;
        body = std::move(g_web.p2p_rx.front());   // room frames first: the inbox is the one that must never fill
        g_web.p2p_rx.pop_front();
        type = F_P2P_RX;
        return true;
    }
    std::vector<u8> packet = std::move(g_web.inbox.front());
    g_web.inbox.pop_front();
    lk.unlock();
    type = packet.front();
    body.assign(packet.begin() + 1, packet.end());
    return true;
}
#else
bool recv_frame(hsock s, u8& type, std::vector<u8>& body) {
    u8 h[5];
    if (!recv_all(s, h, 5)) return false;
    const u32 n = get_le32(h);
    if (n < 1 || n > (16u << 20)) return false;
    type = h[4];
    body.resize(n - 1);
    return body.empty() || recv_all(s, body.data(), body.size());
}
hsock tcp_connect(const std::string& host, u16 port) {
    net_startup();
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) || !res) return INVALID_SOCKET;
    hsock s = INVALID_SOCKET;
    for (addrinfo* a = res; a; a = a->ai_next) {
        s = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (s == INVALID_SOCKET) continue;
        if (::connect(s, a->ai_addr, (int)a->ai_addrlen) == 0) break;
        hclose(s);
        s = INVALID_SOCKET;
    }
    freeaddrinfo(res);
    if (s != INVALID_SOCKET) {
        int one = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));
    }
    return s;
}

// ------------------------------------------------------------------ room server
struct RoomMember {
    hsock s;
    u32 addr = 0;
    std::string name;
    std::mutex send_m;
};
struct Room {
    std::mutex m;
    std::vector<std::shared_ptr<RoomMember>> members;
    std::string password;
} g_room;

void room_send(RoomMember& to, std::vector<u8> f) {
    std::lock_guard lk(to.send_m);
    send_frame(to.s, f);
}
void room_members_changed() {   // (g_room.m held)
    std::vector<u8> f = frame(F_MEMBERS);
    put_le32(f, (u32)g_room.members.size());
    for (auto& m : g_room.members) put_le32(f, m->addr), put_str(f, m->name, 16);
    for (auto& m : g_room.members) room_send(*m, f);
}
void room_member(hsock s) {
    auto me = std::make_shared<RoomMember>();
    me->s = s;
    u8 type;
    std::vector<u8> body;
    if (!recv_frame(s, type, body) || type != F_HELLO || body.size() < 56 || get_le32(&body[0]) != kMagic) {
        hclose(s);
        return;
    }
    auto reject = [&](const char* why) {
        std::vector<u8> f = frame(F_REJECT);
        put_str(f, why, 64);
        send_frame(s, f);
        hclose(s);
    };
    if (get_le32(&body[4]) != kVersion) return reject("different f1ce version");
    me->name = get_str(&body[8], 16);
    if (!g_room.password.empty() && get_str(&body[24], 32) != g_room.password) return reject("wrong password");
    {
        std::lock_guard lk(g_room.m);
        for (u32 a = 1; a < 255 && !me->addr; a++)
            if (std::none_of(g_room.members.begin(), g_room.members.end(), [&](auto& m) { return m->addr == (kSubnet | a); }))
                me->addr = kSubnet | a;
        if (!me->addr) return reject("room full");
        std::vector<u8> f = frame(F_WELCOME);
        put_le32(f, me->addr);
        room_send(*me, f);
        g_room.members.push_back(me);
        LOG_I("room: %s joined as %s (%zu members)", me->name.c_str(), ip_str(me->addr).c_str(), g_room.members.size());
        room_members_changed();
    }
    while (recv_frame(s, type, body)) {
        if (type == F_PING && body.size() == 8) {
            std::vector<u8> f = frame(F_PONG);
            f.insert(f.end(), body.begin(), body.end());
            room_send(*me, f);
            continue;
        }
        if (type != F_PACKET || body.size() < 9) continue;
        const u32 dst = get_le32(&body[4]);
        body[0] = (u8)me->addr, body[1] = (u8)(me->addr >> 8), body[2] = (u8)(me->addr >> 16), body[3] = (u8)(me->addr >> 24);
        std::vector<u8> f = frame(F_PACKET);
        f.insert(f.end(), body.begin(), body.end());
        std::vector<std::shared_ptr<RoomMember>> to;
        {
            std::lock_guard lk(g_room.m);
            for (auto& m : g_room.members)
                if (m != me && (is_broadcast(dst) || m->addr == dst)) to.push_back(m);
        }
        if (to.empty() && body[8] == K_SYN && body.size() >= 13) {   // nobody there: refuse the connection
            std::vector<u8> r = frame(F_PACKET);
            put_le32(r, dst), put_le32(r, me->addr), r.push_back(K_SYNACK);
            r.insert(r.end(), body.begin() + 9, body.begin() + 13);
            r.push_back(0);
            room_send(*me, r);
        }
        for (auto& m : to) room_send(*m, f);
    }
    std::lock_guard lk(g_room.m);
    g_room.members.erase(std::remove(g_room.members.begin(), g_room.members.end(), me), g_room.members.end());
    LOG_I("room: %s (%s) left (%zu members)", me->name.c_str(), ip_str(me->addr).c_str(), g_room.members.size());
    room_members_changed();
    hclose(s);
}
bool room_start(u16 port, const std::string& password) {
    net_startup();
    g_room.password = password;
    hsock ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) return false;
    int one = 1;
#ifndef _WIN32
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof(one));
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (::bind(ls, (sockaddr*)&a, sizeof(a)) || ::listen(ls, 16)) {
        LOG_E("room: cannot listen on TCP port %u (in use?)", port);
        hclose(ls);
        return false;
    }
    LOG_I("room: listening on TCP port %u%s", port, password.empty() ? "" : " (password)");
    std::thread([ls] {
        for (;;) {
            hsock s = ::accept(ls, nullptr, nullptr);
            if (s == INVALID_SOCKET) continue;
            int one = 1;
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));
            std::thread(room_member, s).detach();
        }
    }).detach();
    return true;
}
#endif

// ------------------------------------------------------------------ virtual sockets
struct Datagram { u32 src; u16 sport; std::vector<u8> data; };
struct VSock {
    int type = 2;                 // 1 stream, 2 datagram
    u16 port = 0;                 // bound port (0: none)
    bool nbio = false, broadcast = false;
    s32 so_error = 0;
    u64 rcvtimeo = 0, sndtimeo = 0;   // microseconds, 0: none
    // datagram
    std::deque<Datagram> rxq;
    u32 def_addr = 0;             // connect()ed datagram peer
    u16 def_port = 0;
    // stream
    enum State { IDLE, LISTENING, CONNECTING, CONNECTED, REFUSED } state = IDLE;
    std::deque<int> backlog;      // accepted, not yet taken
    u32 init_addr = 0, cid = 0;   // stream name
    u32 peer = 0;
    u16 peer_port = 0;
    std::deque<u8> rx;
    bool peer_fin = false, shut_wr = false;
};
struct Net {
    std::mutex m;
    std::condition_variable cv;
    std::map<int, std::shared_ptr<VSock>> socks;
    std::map<std::pair<u32, u32>, int> streams;   // (initiator, cid) -> fd
    int next_fd = 3;
    u16 next_port = 49152;
    u32 next_cid = 1;
    std::atomic<u32> addr{kSubnet | 1};    // this game's address
    bool in_room = false;
    std::string members;       // for the log
    hsock room = INVALID_SOCKET;
    std::mutex room_send_m;
} g;

std::shared_ptr<VSock> sock(int fd) {   // (g.m held)
    auto it = g.socks.find(fd);
    return it == g.socks.end() ? nullptr : it->second;
}
bool port_used(int type, u16 port) {   // (g.m held)
    for (auto& [fd, s] : g.socks)
        if (s->type == type && s->port == port) return true;
    return false;
}
u16 ephemeral(int type) {   // (g.m held)
    for (int i = 0; i < 16384; i++) {
        const u16 p = g.next_port;
        g.next_port = g.next_port == 65535 ? 49152 : g.next_port + 1;
        if (!port_used(type, p)) return p;
    }
    return 0;
}

// a packet arriving for this game (from the room, or sent to itself); src/dst: virtual addresses
void deliver(u32 src, u32 dst, u8 kind, const u8* p, size_t n);
// F1CE_NET_FLOWS=1: one line per distinct flow (kind, source, first 8 body bytes = ports or connection id), so a
// handshake that stopped half way shows which side and which flow, without logging every packet.
void trace_flow(const char* way, u32 src, u32 dst, u8 kind, const u8* p, size_t n) {
    static const bool on = getenv("F1CE_NET_FLOWS") && atoi(getenv("F1CE_NET_FLOWS")) != 0;
    if (!on) return;
    static std::set<std::string> seen;
    static std::mutex m;
    char key[96];
    snprintf(key, sizeof key, "%s kind=%u %s->%s %08x %08x", way, kind, ip_str(src).c_str(), ip_str(dst).c_str(),
             n >= 4 ? get_le32(p) : 0, n >= 8 ? get_le32(p + 4) : 0);
    std::lock_guard lk(m);
    if (!seen.insert(key).second) return;
    fprintf(stderr, "[net] flow %s n=%zu\n", key, n);
#ifdef F1CE_WEB_ROOM
    LOG_I("net: flow %s n=%zu", key, n);
#endif
}
void send_packet(u32 dst, u8 kind, const std::vector<u8>& body) {
    const bool local = dst == g.addr || dst == kLoopback;
    if (local || is_broadcast(dst)) deliver(g.addr, dst, kind, body.data(), body.size());
    if (local) return;
    trace_flow("tx", g.addr, dst, kind, body.data(), body.size());
    bool send_ok = true;
    {
        std::lock_guard lk(g.room_send_m);
        if (g.room == INVALID_SOCKET) {
            if (kind == K_SYN && body.size() >= 4) {   // no LAN: refused
                std::vector<u8> r(body.begin(), body.begin() + 4);
                r.push_back(0);
                deliver(dst, g.addr, K_SYNACK, r.data(), r.size());
            }
            return;
        }
#ifdef F1CE_WEB_ROOM
        // Broadcast UDP datagrams (including ONLINE.BIN's 30 Hz LAN race physics updates to 10.13.37.255):
        // fan out directly over each peer's unreliable WebRTC DataChannel when open (zero TCP HoL blocking,
        // zero room-server relay traffic), falling back to unicast WS only for peers without an open channel.
        if (kind == K_DGRAM && is_broadcast(dst) && body.size() <= 16384 && p2p_enabled()) {
            u32 peers[256];
            int n_peers = 0, n_open = 0;
            for (int i = 1; i < 255; i++) {
                if (!g_room_peer[i].load(std::memory_order_relaxed)) continue;
                peers[n_peers++] = kSubnet | (u32)i;
                if (g_p2p_open[i].load(std::memory_order_relaxed)) n_open++;
            }
            if (n_peers > 0 && n_open > 0) {
                for (int i = 0; i < n_peers && send_ok; i++) {
                    const u32 peer = peers[i];
                    std::vector<u8> fp = frame(F_PACKET);
                    put_le32(fp, g.addr), put_le32(fp, peer), fp.push_back(kind);
                    fp.insert(fp.end(), body.begin(), body.end());
                    const u32 p2p_dst = g_p2p_open[peer & 0xFF].load(std::memory_order_relaxed) ? peer : 0;
                    send_ok = send_frame(g.room, fp, p2p_dst, !online_is_racing());
                }
                goto sent_packet;
            }
        }
#endif
        {
            std::vector<u8> f = frame(F_PACKET);
            put_le32(f, g.addr), put_le32(f, dst), f.push_back(kind);
            f.insert(f.end(), body.begin(), body.end());
            u32 p2p_dst = 0;
#ifdef F1CE_WEB_ROOM
            // unicast datagrams: streams stay on the room (ordered)
            if (kind == K_DGRAM && !is_broadcast(dst) && (dst & 0xFFFFFF00) == kSubnet && body.size() <= 16384 &&
                g_p2p_open[dst & 0xFF].load(std::memory_order_relaxed))
                p2p_dst = dst;
#endif
            send_ok = send_frame(g.room, f, p2p_dst, kind == K_DGRAM && !online_is_racing());
        }
#ifdef F1CE_WEB_ROOM
        sent_packet:;
#endif
    }
#ifdef F1CE_WEB_ROOM
    if (!send_ok) web_room_closed();
#else
    (void)send_ok;
#endif
}

void deliver(u32 src, u32 dst, u8 kind, const u8* p, size_t n) {
    trace_flow("rx", src, dst, kind, p, n);
    if (kind == K_DGRAM && src != g.addr) online_notify_host_activity(false, false);   // a peer's LAN beacon: hint only
    std::vector<std::pair<u32, std::vector<u8>>> replies;   // sent after the lock
    {
        std::lock_guard lk(g.m);
        switch (kind) {
        case K_DGRAM: {
            if (n < 4) break;
            const u16 sport = get_le16(p), dport = get_le16(p + 2);
            for (auto& [fd, s] : g.socks)
                if (s->type == 2 && s->port == dport) {
                    s->rxq.push_back({src, sport, std::vector<u8>(p + 4, p + n)});
                    if (s->rxq.size() > 256) s->rxq.pop_front();
                    if (!is_broadcast(dst)) break;
                }
            break;
        }
        case K_SYN: {
            if (n < 8) break;
            const u32 cid = get_le32(p);
            const u16 sport = get_le16(p + 4), dport = get_le16(p + 6);
            if (g.streams.count({src, cid})) break;   // duplicate SYN for active stream: do not overwrite live socket
            std::shared_ptr<VSock> l;
            for (auto& [fd, s] : g.socks)
                if (s->type == 1 && s->state == VSock::LISTENING && s->port == dport) l = s;
            int fd = -1;
            if (l && l->backlog.size() < 32) {
                for (int cand = 3; cand < 1024; ++cand)
                    if (g.socks.find(cand) == g.socks.end()) { fd = cand; break; }
            }
            std::vector<u8> r;
            put_le32(r, cid);
            r.push_back(fd >= 0);
            if (fd >= 0) {
                auto c = std::make_shared<VSock>();
                c->type = 1, c->port = dport, c->state = VSock::CONNECTED;
                c->init_addr = src, c->cid = cid, c->peer = src, c->peer_port = sport;
                g.socks[fd] = c;
                g.streams[{src, cid}] = fd;
                l->backlog.push_back(fd);
                NLOG("connection from %s:%u to port %u (fd %d)", ip_str(src).c_str(), sport, dport, fd);
            }
            replies.push_back({src, r});
            break;
        }
        case K_SYNACK: {
            if (n < 5) break;
            auto it = g.streams.find({g.addr.load(), get_le32(p)});
            if (it == g.streams.end()) break;
            if (auto s = sock(it->second); s && s->state == VSock::CONNECTING && s->peer == src) {
                s->state = p[4] ? VSock::CONNECTED : VSock::REFUSED;
                if (!p[4]) s->so_error = E_CONNREFUSED;
                NLOG("fd %d %s", it->second, p[4] ? "connected" : "refused");
            }
            break;
        }
        case K_DATA:
        case K_FIN: {
            if (n < 8) break;
            auto it = g.streams.find({get_le32(p), get_le32(p + 4)});
            if (it == g.streams.end()) break;
            if (auto s = sock(it->second); s && s->peer == src) {
                if (kind == K_DATA) {
                    constexpr size_t kMaxRx = 4u << 20;
                    if (s->rx.size() < kMaxRx) {
                        const size_t avail = std::min<size_t>(n - 8, kMaxRx - s->rx.size());
                        s->rx.insert(s->rx.end(), p + 8, p + 8 + avail);
                    }
                } else s->peer_fin = true;
            }
            break;
        }
        }
    }
    g.cv.notify_all();
    for (auto& [to, body] : replies) send_packet(to, K_SYNACK, body);
}

// ------------------------------------------------------------------ WebRTC side channel (browser)
#ifdef F1CE_WEB_ROOM
// Statics touched only on the browser thread: index.html writes a datagram / a signal payload here, then calls in.
alignas(16) u8 g_p2p_rx_buf[65536];
alignas(16) u8 g_sig_buf[8192 + 1];
void print_transport(const char* why) {
    u32 rtt_sum = 0, rtt_n = 0, open_n = 0;
    for (int i = 0; i < 256; i++) {
        if (!g_p2p_open[i].load(std::memory_order_relaxed)) continue;
        open_n++;
        if (const u32 r = g_p2p_rtt_ms[i].load(std::memory_order_relaxed)) rtt_sum += r, rtt_n++;
    }
    const u32 ws_rtt = g_ws_rtt_ms.load(std::memory_order_relaxed);
    char ws_s[16] = "-", p2p_s[16] = "-";
    if (ws_rtt) snprintf(ws_s, sizeof ws_s, "%u", ws_rtt);
    if (rtt_n) snprintf(p2p_s, sizeof p2p_s, "%u", rtt_sum / rtt_n);
    fprintf(stderr,
            "[net] transport p2p_tx=%llu p2p_rx=%llu ws_dgram_tx=%llu ws_dgram_rx=%llu ws_data_tx=%llu ws_data_rx=%llu "
            "ws_rtt_ms=%s p2p_rtt_ms=%s p2p_open=%u p2p_rx_drop=%llu (%s)\n",
            (unsigned long long)g_p2p_tx_dgrams.load(), (unsigned long long)g_p2p_rx_dgrams.load(),
            (unsigned long long)g_ws_tx_dgrams.load(), (unsigned long long)g_ws_rx_dgrams.load(),
            (unsigned long long)g_ws_tx_data.load(), (unsigned long long)g_ws_rx_data.load(), ws_s, p2p_s, open_n,
            (unsigned long long)g_p2p_rx_dropped.load(), why);
}
}  // namespace

// The page side of the data channels (index.html window.__fceP2P): Module.fceNet carries datagrams, signals and
// channel state back in through the static buffers above.
EM_JS(void, web_p2p_install, (void* rx_buf, int rx_cap, void* sig_buf, int sig_cap), {
    const rxAt = rx_buf >>> 0, sigAt = sig_buf >>> 0;
    const enc = new TextEncoder();
    Module['fceNet'] = {
        rx(addr, u8) {
            if (!u8 || u8.length < 4 || u8.length > rx_cap || !Module['_f1ce_p2p_rx']) return;
            HEAPU8.set(u8, rxAt);
            Module['_f1ce_p2p_rx'](addr >>> 0, u8.length);
        },
        signal(dst, kind, text) {
            const b = enc.encode(String(text));
            if (b.length > sig_cap || !Module['_f1ce_net_send_signal']) return 0;
            HEAPU8.set(b, sigAt);
            return Module['_f1ce_net_send_signal'](dst >>> 0, kind | 0, b.length);
        },
        state(addr, open) { if (Module['_f1ce_p2p_state']) Module['_f1ce_p2p_state'](addr >>> 0, open ? 1 : 0); },
        rtt(addr, ms) { if (Module['_f1ce_p2p_rtt']) Module['_f1ce_p2p_rtt'](addr >>> 0, Math.max(0, Math.round(ms)) | 0); }
    };
});
// blob: u32 n, u32 me, n x u32 member address (malloc'd here, freed by the page task)
EM_JS(void, web_p2p_members, (void* blob), {
    const at = blob >>> 0;
    const n = HEAPU32[at >>> 2], me = HEAPU32[(at >>> 2) + 1] >>> 0;
    const list = [];
    for (let i = 0; i < n; i++) list.push(HEAPU32[(at >>> 2) + 2 + i] >>> 0);
    _free(at);
    if (typeof window !== 'undefined' && window.__fceP2P) window.__fceP2P.setPeers(me, list);
});
// blob: u32 src, u32 kind, utf8 payload, 0
EM_JS(void, web_p2p_signal, (void* blob), {
    const at = blob >>> 0;
    const src = HEAPU32[at >>> 2] >>> 0, kind = HEAPU32[(at >>> 2) + 1] | 0;
    const text = UTF8ToString(at + 8);
    _free(at);
    if (typeof window !== 'undefined' && window.__fceP2P) window.__fceP2P.onSignal(src, kind, text);
});
void net_send_presence(u8 state);
void net_send_role(bool is_host);
namespace {
void p2p_notify_members(u32 me, const std::vector<u32>& members) {
    if (!p2p_enabled()) return;
    u32* blob = (u32*)malloc(4 * (members.size() + 2));
    if (!blob) return;
    blob[0] = 0, blob[1] = me;
    for (u32 a : members)
        if (a != me && (a & 0xFFFFFF00) == kSubnet) blob[2 + blob[0]++] = a;
    emscripten_async_run_in_main_runtime_thread(EM_FUNC_SIG_VI, (void*)web_p2p_members, (void*)blob);
}
#endif

// ------------------------------------------------------------------ joining a room
void room_reader(hsock s) {
    u8 type;
    std::vector<u8> body;
#ifdef F1CE_WEB_ROOM
    u32 ping_token = 0, last_ping_ms = now_ms32();
    bool rejected = false;
    for (;;) {
#endif
    while (recv_frame(s, type, body)) {
#ifdef F1CE_WEB_ROOM
        // F_PING every 5 s (the room echoes F_PONG: ws_rtt_ms); the transport line every 5 s of racing
        if (const u32 now = now_ms32(); now - last_ping_ms >= 5000) {
            last_ping_ms = now;
            {
                std::lock_guard lk(g.room_send_m);
                if (g.room != INVALID_SOCKET) {
                    std::vector<u8> f = frame(F_PING);
                    put_le32(f, ++ping_token), put_le32(f, now);
                    send_frame(g.room, f);
                }
            }
            if (g_presence.load(std::memory_order_relaxed) == 2) print_transport("racing");
        }
#endif
        if (type == F_PACKET && body.size() >= 9) {
#ifdef F1CE_WEB_ROOM
            if (body[8] == K_DGRAM) g_ws_rx_dgrams.fetch_add(1, std::memory_order_relaxed);
            else if (body[8] == K_DATA) g_ws_rx_data.fetch_add(1, std::memory_order_relaxed);
#endif
            deliver(get_le32(&body[0]), get_le32(&body[4]), body[8], body.data() + 9, body.size() - 9);
#ifdef F1CE_WEB_ROOM
        } else if (type == F_P2P_RX && body.size() >= 8) {
            // the source is the member bound to that RTCPeerConnection (index.html), never a field of the datagram
            deliver(get_le32(&body[0]), g.addr, K_DGRAM, body.data() + 4, body.size() - 4);
        } else if (type == F_SIGNAL && body.size() >= 5) {
            if (!p2p_enabled()) continue;
            const size_t n = std::min<size_t>(body.size() - 5, 8192);
            u8* blob = (u8*)malloc(8 + n + 1);
            if (!blob) continue;
            const u32 src = get_le32(&body[0]), kind = body[4];
            memcpy(blob, &src, 4), memcpy(blob + 4, &kind, 4);
            memcpy(blob + 8, body.data() + 5, n);
            blob[8 + n] = 0;
            emscripten_async_run_in_main_runtime_thread(EM_FUNC_SIG_VI, (void*)web_p2p_signal, (void*)blob);
        } else if (type == F_PONG && body.size() >= 8) {
            const u32 rtt = now_ms32() - get_le32(&body[4]);
            if (rtt < 60000) g_ws_rtt_ms.store(rtt ? rtt : 1, std::memory_order_relaxed);
#endif
        } else if (type == F_MEMBERS && body.size() >= 4) {
            std::string list;
            std::set<u32> live_peers;
            const u32 n = get_le32(&body[0]);
            for (u32 i = 0; i < n && 4 + 20 * (i + 1) <= body.size(); i++) {
                const u32 mip = get_le32(&body[4 + 20 * i]);
                live_peers.insert(mip);
                list += (i ? ", " : "") + get_str(&body[4 + 20 * i + 4], 16) + " (" + ip_str(mip) + ")";
            }
            LOG_I("net: room members: %s", list.c_str());
#ifdef F1CE_WEB_ROOM
            fprintf(stderr, "[net] room members: %s\n", list.c_str());   // the page console is the browser's only log view
#endif
#ifdef F1CE_WEB_ROOM
            for (int i = 0; i < 256; i++) g_room_peer[i].store(0, std::memory_order_relaxed);
            for (u32 mip : live_peers)
                if (mip != g.addr && (mip & 0xFFFFFF00) == kSubnet)
                    g_room_peer[mip & 0xFF].store(1, std::memory_order_relaxed);
            p2p_notify_members(g.addr, std::vector<u32>(live_peers.begin(), live_peers.end()));
#endif
            std::lock_guard lk(g.m);
            g.members = list;
            bool peer_dropped = false;
            for (auto& [fd, v] : g.socks) {
                if (v->type == 1 && v->peer && v->peer != g.addr && v->peer != kLoopback &&
                    (v->state == VSock::CONNECTED || v->state == VSock::CONNECTING) &&
                    live_peers.find(v->peer) == live_peers.end()) {
                    if (v->state == VSock::CONNECTING) v->state = VSock::REFUSED;
                    v->peer_fin = true;
                    v->so_error = E_CONNRESET;
                    peer_dropped = true;
                }
            }
            if (peer_dropped) g.cv.notify_all();
        } else if (type == F_READY && body.size() >= 8) {
            const u32 rem_ms = get_le32(&body[0]);
            const u32 n = std::min<u32>(get_le32(&body[4]), 255);
            // optional n x u8 presence after the n x 5 entries (0 booting, 1 lobby, 2 racing): "ip:ready[:presence]"
            const bool has_presence = 8 + (size_t)n * 6 <= body.size();
            std::string st;
            for (u32 i = 0; i < n && 8 + 5 * (i + 1) <= body.size(); i++) {
                const u32 mip = get_le32(&body[8 + 5 * i]);
                const u8 rdy = body[8 + 5 * i + 4];
                if (i) st += ',';
                st += ip_str(mip) + (rdy ? ":1" : ":0");
                if (has_presence) st += ":" + std::to_string(std::min<u8>(body[8 + 5 * n + i], 9));
            }
            if (has_presence) {
                bool lobby = false, racing = false;
                for (u32 i = 0; i < n; i++) {
                    const u8 pr = body[8 + 5 * n + i];
                    lobby |= pr == 1;
                    racing |= pr == 2;
                }
                if (lobby) online_notify_host_activity(false);
                else if (racing) online_notify_host_activity(true);
                // racing host left (nobody lobby or racing): clear g_host_racing only, without scheduling a
                // joinlist CROSS on every F_READY (notify(false) with was == false brings the press forward)
                else if (g_host_racing.load(std::memory_order_acquire)) online_notify_host_activity(false);
            }
#ifdef F1CE_WEB_ROOM
            fprintf(stderr, "[net] ready %u %s\n", rem_ms, st.c_str());
#endif
        } else if (type == F_REJECT) {
            fprintf(stderr, "[net] room rejected: %s\n", body.empty() ? "unknown" : get_str(body.data(), body.size()).c_str());
#ifdef F1CE_WEB_ROOM
            rejected = true;
#endif
            break;
        } else if (type == F_START) {
            LOG_I("net: ready countdown finished -> starting race");
#ifdef F1CE_WEB_ROOM
            fprintf(stderr, "[net] race start\n");
#endif
            online_trigger_start_race();
        } else if (type == F_TRACK && body.size() >= 3) {
            const u8 cal = body[0], mode = body[1], n = body[2];
            static const char* const kCal[19] = {"", "bahrain", "", "melbourne", "", "", "", "monaco", "silverstone", "canada",
                                                 "", "", "", "", "", "monza", "", "suzuka", "brazil"};
            std::string votes;
            for (u32 i = 0; i < n && 3 + 5 * (i + 1) <= body.size(); i++) {
                const u32 vip = get_le32(&body[3 + 5 * i]);
                const u8 vcal = body[3 + 5 * i + 4];
                if (i) votes += ',';
                votes += ip_str(vip) + ":" + std::to_string(vcal);
            }
            if (cal >= 1 && cal <= 18 && kCal[cal][0]) {
                host::track_warm((std::string(kCal[cal]) + ".wad").c_str());
                online_set_pending_track((int)cal);
            }
#ifdef F1CE_WEB_ROOM
            fprintf(stderr, "[net] track %u %u %s\n", (unsigned)cal, (unsigned)mode, votes.c_str());
#endif
        }
    }
    LOG_W("net: lost the connection to the room");
#ifdef F1CE_WEB_ROOM
    {
        hsock old_s = INVALID_SOCKET;
        {
            std::lock_guard lk(g.room_send_m);
            old_s = g.room;
            g.room = INVALID_SOCKET;
        }
        hclose(old_s);
        // Transient Cloudflare DO eviction / Wi-Fi blip recovery: retry up to 5 times with backoff using the same
        // session nonce so room.mjs restores our virtual IP via recentNonces before tearing down active P2P/TCP.
        bool reconnected = false;
        if (!rejected && !g_web_name.empty()) {
            static const int kDelaysMs[5] = {500, 1000, 2000, 4000, 8000};
            for (int attempt = 0; attempt < 5; attempt++) {
                fprintf(stderr, "[net] room reconnecting (%d/5)...\n", attempt + 1);
                std::this_thread::sleep_for(std::chrono::milliseconds(kDelaysMs[attempt]));
                {
                    std::lock_guard lk(g_web.m);
                    g_web.closed = false;
                    g_web.inbox.clear();
                }
                WebConnect req{room_hello(g_web_name, g_web_password)};
                emscripten_sync_run_in_main_runtime_thread(EM_FUNC_SIG_VI, open_web_room, &req);
                if (req.socket == INVALID_SOCKET) { web_room_closed(); continue; }
                u8 rtype = 0;
                std::vector<u8> rbody;
                if (recv_frame(req.socket, rtype, rbody, true) && rtype == F_WELCOME && rbody.size() >= 4) {
                    const u32 addr = get_le32(rbody.data());
                    {
                        std::lock_guard lk(g.m);
                        g.addr = addr;
                        g.in_room = true;
                    }
                    {
                        std::lock_guard lk(g.room_send_m);
                        g.room = req.socket;
                    }
                    s = req.socket;
                    const int want_p = g_presence.load(std::memory_order_acquire);
                    g_presence_sent.store(-1, std::memory_order_release);
                    net_send_presence((u8)(want_p < 0 ? 0 : want_p));
                    const int want_r = g_role_sent.load(std::memory_order_acquire);
                    if (want_r >= 0) {
                        g_role_sent.store(-1, std::memory_order_release);
                        net_send_role(want_r == 1);
                    }
                    fprintf(stderr, "[net] room reconnected as %s\n", ip_str(addr).c_str());
                    reconnected = true;
                    break;
                }
                if (rtype == F_REJECT) {
                    fprintf(stderr, "[net] room rejected: %s\n", rbody.empty() ? "unknown" : get_str(rbody.data(), rbody.size()).c_str());
                    rejected = true;
                    web_room_closed();
                    hclose(req.socket);
                    break;
                }
                web_room_closed();
                hclose(req.socket);
            }
        }
        if (reconnected) continue;
    }
    fprintf(stderr, "[net] room connection lost\n");
    p2p_notify_members(g.addr, {});
    print_transport("disconnect");
    break;
    }
#else
    hsock to_close = INVALID_SOCKET;
    {
        std::lock_guard lk(g.room_send_m);
        to_close = g.room;
        g.room = INVALID_SOCKET;
    }
    hclose(to_close);
#endif
    std::lock_guard lk(g.m);
    g.in_room = false;
    for (auto& [fd, v] : g.socks)   // streams to other members end
        if (v->type == 1 && v->peer && v->peer != g.addr && v->peer != kLoopback && v->state == VSock::CONNECTED)
            v->peer_fin = true, v->so_error = E_CONNRESET;
    g.cv.notify_all();
}
#ifdef F1CE_WEB_ROOM
void join_web_room(const std::string& name, const std::string& password) {
    g_web_name = name;
    g_web_password = password;
    {
        std::lock_guard lk(g_web.m);
        g_web.closed = false;
        g_web.inbox.clear();
    }
    WebConnect request{room_hello(name, password)};
    // Register every callback in one browser task, before the socket can emit its open event.
    emscripten_sync_run_in_main_runtime_thread(EM_FUNC_SIG_VI, open_web_room, &request);
    if (request.socket == INVALID_SOCKET) {
        LOG_W("net: cannot open the WebSocket room at /room");
        web_room_closed();
        return;
    }
    u8 type = 0;
    std::vector<u8> body;
    if (!recv_frame(request.socket, type, body, true) || type != F_WELCOME || body.size() < 4) {
        LOG_W("net: could not join WebSocket room at /room%s%s", type == F_REJECT ? ": " : "",
              type == F_REJECT && !body.empty() ? get_str(body.data(), body.size()).c_str() : "");
        if (type == F_REJECT)   // the page shows the reason (index.html watch)
            fprintf(stderr, "[net] room rejected: %s\n", body.empty() ? "unknown" : get_str(body.data(), body.size()).c_str());
        web_room_closed();
        hclose(request.socket);
        return;
    }
    const u32 address = get_le32(body.data());
    {
        std::lock_guard lk(g.m);
        g.addr = address;
        g.in_room = true;
    }
    {
        std::lock_guard lk(g.room_send_m);
        g.room = request.socket;
    }
    LOG_I("net: joined WebSocket room at /room as %s (%s)", ip_str(address).c_str(), name.c_str());
    fprintf(stderr, "[net] joined WebSocket room as %s (%s)\n", ip_str(address).c_str(), name.c_str());   // page console
    if (p2p_enabled())   // runs before any member list reaches the page (one FIFO of browser-thread tasks)
        emscripten_async_run_in_main_runtime_thread(EM_FUNC_SIG_VIIII, (void*)web_p2p_install, (void*)g_p2p_rx_buf,
                                                    (int)sizeof(g_p2p_rx_buf), (void*)g_sig_buf, (int)sizeof(g_sig_buf) - 1);
    else
        fprintf(stderr, "[net] p2p off (F1CE_NO_P2P): every packet goes through the room\n");
    {   // this socket has had no presence yet: booting unless the game already reached a lobby or a race
        const int want = g_presence.load(std::memory_order_acquire);
        g_presence_sent.store(-1, std::memory_order_release);
        g_role_sent.store(-1, std::memory_order_release);
        net_send_presence((u8)(want < 0 ? 0 : want));
    }
    std::thread(room_reader, request.socket).detach();
}
#else
void join_room(const std::string& host, u16 port, const std::string& name, const std::string& password) {
    hsock s = tcp_connect(host, port);
    if (s == INVALID_SOCKET) {
        LOG_E("net: cannot reach the room at %s:%u", host.c_str(), port);
        return;
    }
    std::vector<u8> f = room_hello(name, password);
    u8 type = 0;
    std::vector<u8> body;
    if (!send_frame(s, f) || !recv_frame(s, type, body) || type != F_WELCOME || body.size() < 4) {
        LOG_E("net: the room at %s:%u refused us%s%s", host.c_str(), port, type == F_REJECT ? ": " : "",
              type == F_REJECT ? get_str(body.data(), body.size()).c_str() : "");
        hclose(s);
        return;
    }
    {
        std::lock_guard lk(g.m);
        g.addr = get_le32(&body[0]);
        g.in_room = true;
    }
    g.room = s;
    LOG_I("net: joined the room at %s:%u as %s (%s)", host.c_str(), port, ip_str(g.addr).c_str(), name.c_str());
    std::thread(room_reader, s).detach();
}
#endif

std::string env_or(const char* name, const char* def) {
    if (strcmp(name, "F1CE_NET_NAME") == 0) {
        const host::ProfileChoice prof = host::profile_choice();
        if (prof.overridden) return prof.tag.empty() ? def : prof.tag;
    }
    const char* e = getenv(name);
    return e && *e ? e : def;
}
void net_init_once() {
    static std::once_flag once;
    std::call_once(once, [] {
        const std::string mode = env_or("F1CE_NET_MODE", "");
        const std::string name = env_or("F1CE_NET_NAME", "player"), password = env_or("F1CE_NET_PASSWORD", "");
#ifdef F1CE_WEB_ROOM
        if (g_online_image && mode != "off") join_web_room(name, password);
#else
        const u16 port = (u16)atoi(env_or("F1CE_NET_PORT", "51015").c_str());
        if (mode == "host") {
            if (room_start(port, password)) join_room("127.0.0.1", port, name, password);
        } else if (mode == "join") {
            std::string host = env_or("F1CE_NET_ADDR", "");
            u16 p = port;
            if (const size_t c = host.rfind(':'); c != std::string::npos) p = (u16)atoi(host.c_str() + c + 1), host.resize(c);
            if (host.empty()) LOG_E("net: F1CE_NET_MODE=join needs F1CE_NET_ADDR=<host>[:port]");
            else join_room(host, p, name, password);
        } else {
            LOG_I("net: no room (F1CE_NET_MODE unset): the LAN has only this game");
        }
#endif
    });
}

// ------------------------------------------------------------------ guest side helpers
thread_local u32 t_errno_ea = 0;
u32 errno_ea() {
    if (!t_errno_ea) t_errno_ea = mem::alloc(4, 4);
    return t_errno_ea;
}
s32 fail(s32 e) {
    st32(errno_ea(), (u32)e);
    return -1;
}
// sockaddr_in {u8 len, u8 family, u16 port, u32 addr, u8 zero[8]}; port and address in network order = guest order
bool read_addr(u32 ea, u32 len, u32& addr, u16& port) {
    if (!ea || len < 8) return false;
    port = ld16(ea + 2);
    addr = ld32(ea + 4);
    return true;
}
void write_addr(u32 ea, u32 len_ea, u32 addr, u16 port) {
    if (!ea) return;
    if (len_ea && ld32(len_ea) < 16) return;
    st8(ea, 16), st8(ea + 1, 2), st16(ea + 2, port), st32(ea + 4, addr);
    st32(ea + 8, 0), st32(ea + 12, 0);
    if (len_ea) st32(len_ea, 16);
}
u32 to_local(u32 a) { return a == 0 || a == kLoopback ? g.addr.load() : a; }   // INADDR_ANY / loopback as a destination

// waits (g.m held via lk) until ready() or the timeout (0: none; nbio callers do not wait at all)
template <class F> bool wait_until(std::unique_lock<std::mutex>& lk, u64 timeout_us, F ready) {
    if (!timeout_us) {
        g.cv.wait(lk, ready);
        return true;
    }
    return g.cv.wait_for(lk, std::chrono::microseconds(timeout_us), ready);
}
bool readable(const VSock& s) {
    if (s.type == 2) return !s.rxq.empty();
    if (s.state == VSock::LISTENING) return !s.backlog.empty();
    return !s.rx.empty() || s.peer_fin || s.state == VSock::REFUSED;
}
bool writable(const VSock& s) { return s.type == 2 || s.state == VSock::CONNECTED || s.state == VSock::REFUSED; }
}  // namespace

// ------------------------------------------------------------------ sys_net
// sys_net_initialize_network_ex(param {memory, memory_size, flags})
HLE_FUNC(sys_net_initialize_network_ex) {
    net_init_once();
    RET(CELL_OK);
}
HLE_FUNC(sys_net_finalize_network) { RET(CELL_OK); }
HLE_FUNC(sys_net_free_thread_context) { RET(CELL_OK); }
HLE_FUNC(_sys_net_errno_loc) { RET(errno_ea()); }

// socket(family, type, protocol): SOCK_STREAM 1, SOCK_DGRAM 2 (SOCK_DGRAM_P2P 6 as datagrams)
HLE_FUNC(socket) {
    const s32 family = (s32)ARG(0), type = (s32)ARG(1);
    if (family != 2) RET(fail(E_AFNOSUPPORT));
    if (type != 1 && type != 2 && type != 6) RET(fail(E_PROTOTYPE));
    std::lock_guard lk(g.m);
    auto s = std::make_shared<VSock>();
    s->type = type == 1 ? 1 : 2;
    int fd = -1;
    for (int cand = 3; cand < 1024; ++cand) {
        if (g.socks.find(cand) == g.socks.end()) { fd = cand; break; }
    }
    if (fd < 0) RET(fail(24));   // SYS_NET_EMFILE: fd_set holds 0..1023; never overwrite a live socket
    g.socks[fd] = s;
    NLOG("socket(%d) -> %d", type, fd);
    RET(fd);
}
HLE_FUNC(socketclose) {
    const int fd = (int)ARG(0);
    std::vector<std::pair<u32, std::vector<u8>>> fins;
    {
        std::lock_guard lk(g.m);
        auto s = sock(fd);
        if (!s) RET(fail(E_BADF));
        g.socks.erase(fd);
        for (int b : s->backlog) {
            if (auto bs = sock(b)) {
                if (bs->cid) g.streams.erase({bs->init_addr, bs->cid});
                if (bs->type == 1 && (bs->state == VSock::CONNECTED || bs->state == VSock::CONNECTING) && !bs->shut_wr) {
                    std::vector<u8> pkt;
                    put_le32(pkt, bs->init_addr), put_le32(pkt, bs->cid);
                    fins.push_back({bs->peer, std::move(pkt)});
                }
            }
            g.socks.erase(b);
        }
        if (s->cid) g.streams.erase({s->init_addr, s->cid});
        // a CONNECTING stream may already be accepted on the peer (its SYNACK still in flight): FIN it too, or the
        // peer keeps a half-open socket
        if (s->type == 1 && (s->state == VSock::CONNECTED || s->state == VSock::CONNECTING) && !s->shut_wr) {
            std::vector<u8> b;
            put_le32(b, s->init_addr), put_le32(b, s->cid);
            fins.push_back({s->peer, std::move(b)});
        }
    }
    NLOG("socketclose(%d)", fd);
    for (auto& [peer, pkt] : fins) send_packet(peer, K_FIN, pkt);
    g.cv.notify_all();
    RET(0);
}
// bind(fd, addr, len)
HLE_FUNC(bind) {
    u32 addr;
    u16 port;
    if (!read_addr((u32)ARG(1), (u32)ARG(2), addr, port)) RET(fail(E_INVAL));
    std::lock_guard lk(g.m);
    auto s = sock((int)ARG(0));
    if (!s) RET(fail(E_BADF));
    if (s->port) RET(fail(E_INVAL));
    if (!port) port = ephemeral(s->type);
    else if (port_used(s->type, port)) RET(fail(E_ADDRINUSE));
    s->port = port;
    NLOG("bind(%d, %s:%u)", (int)ARG(0), ip_str(addr).c_str(), port);
    RET(0);
}
HLE_FUNC(listen) {
    std::lock_guard lk(g.m);
    auto s = sock((int)ARG(0));
    if (!s) RET(fail(E_BADF));
    if (s->type != 1) RET(fail(E_INVAL));
    if (!s->port) s->port = ephemeral(1);
    s->state = VSock::LISTENING;
    NLOG("listen(%d) port %u", (int)ARG(0), s->port);
    RET(0);
}
// accept(fd, addr, len*)
HLE_FUNC(accept) {
    std::unique_lock lk(g.m);
    auto s = sock((int)ARG(0));
    if (!s) RET(fail(E_BADF));
    if (s->state != VSock::LISTENING) RET(fail(E_INVAL));
    if (s->backlog.empty()) {
        if (s->nbio) RET(fail(E_WOULDBLOCK));
        if (!wait_until(lk, s->rcvtimeo, [&] { return !s->backlog.empty() || !sock((int)ARG(0)); }) || s->backlog.empty())
            RET(fail(E_WOULDBLOCK));
    }
    const int fd = s->backlog.front();
    s->backlog.pop_front();
    if (auto a = sock(fd)) write_addr((u32)ARG(1), (u32)ARG(2), a->peer, a->peer_port);
    NLOG("accept(%d) -> %d", (int)ARG(0), fd);
    RET(fd);
}
// connect(fd, addr, len)
HLE_FUNC(connect) {
    u32 addr;
    u16 port;
    if (!read_addr((u32)ARG(1), (u32)ARG(2), addr, port)) RET(fail(E_INVAL));
    addr = to_local(addr);
    const int fd = (int)ARG(0);
    std::unique_lock lk(g.m);
    auto s = sock(fd);
    if (!s) RET(fail(E_BADF));
    NLOG("connect(%d, %s:%u)", fd, ip_str(addr).c_str(), port);
    if (s->type == 2) {
        s->def_addr = addr, s->def_port = port;
        if (!s->port) s->port = ephemeral(2);
        RET(0);
    }
    if (s->state == VSock::CONNECTED) RET(fail(E_ISCONN));
    if (s->state == VSock::CONNECTING) RET(fail(E_ALREADY));
    if (s->state == VSock::REFUSED) { s->state = VSock::IDLE; RET(fail(E_CONNREFUSED)); }
    if (addr != g.addr && (addr & 0xFFFFFF00) != kSubnet) RET(fail(E_NETUNREACH));   // (no internet on the LAN)
    if (!s->port) s->port = ephemeral(1);
    s->state = VSock::CONNECTING;
    s->init_addr = g.addr, s->cid = g.next_cid++, s->peer = addr, s->peer_port = port;
    g.streams[{s->init_addr, s->cid}] = fd;
    std::vector<u8> b;
    put_le32(b, s->cid), put_le16(b, s->port), put_le16(b, port);
    lk.unlock();
    send_packet(addr, K_SYN, b);
    lk.lock();
    if (s->nbio) {
        if (s->state == VSock::CONNECTED) RET(0);
        RET(fail(E_INPROGRESS));
    }
    wait_until(lk, 5000000, [&] { return s->state != VSock::CONNECTING; });
    if (s->state == VSock::CONNECTED) RET(0);
    if (s->state == VSock::CONNECTING) RET(fail(E_TIMEDOUT));
    s->so_error = 0;
    RET(fail(E_CONNREFUSED));
}
HLE_FUNC(shutdown) {
    std::unique_lock lk(g.m);
    auto s = sock((int)ARG(0));
    if (!s) RET(fail(E_BADF));
    const s32 how = (s32)ARG(1);   // 0 read, 1 write, 2 both
    if (s->type == 1 && s->state == VSock::CONNECTED && how != 0 && !s->shut_wr) {
        s->shut_wr = true;
        std::vector<u8> b;
        put_le32(b, s->init_addr), put_le32(b, s->cid);
        const u32 peer = s->peer;
        lk.unlock();
        send_packet(peer, K_FIN, b);
    }
    RET(0);
}

namespace {
// sendto/send: data to (addr, port), or the stream's peer
s32 do_send(PPUContext& c, int fd, u32 buf, u32 len, s32 flags, bool to, u32 addr, u16 port) {
    std::unique_lock lk(g.m);
    auto s = sock(fd);
    if (!s) return fail(E_BADF);
    std::vector<u8> data(len);
    if (len) memcpy(data.data(), gmem(buf), len);
    if (s->type == 2) {
        if (!to) {
            if (!s->def_port) return fail(E_DESTADDRREQ);
            addr = s->def_addr, port = s->def_port;
        }
        addr = to_local(addr);
        if (!s->port) s->port = ephemeral(2);
        if (addr == 0xFFFFFFFF) addr = kBroadcast;
        std::vector<u8> b;
        put_le16(b, s->port), put_le16(b, port);
        b.insert(b.end(), data.begin(), data.end());
        NLOG("sendto(%d, %u bytes, %s:%u) from port %u", fd, len, ip_str(addr).c_str(), port, s->port);
        lk.unlock();
        if (addr == kBroadcast || addr == g.addr || (addr & 0xFFFFFF00) == kSubnet) send_packet(addr, K_DGRAM, b);
        return (s32)len;
    }
    if (s->state != VSock::CONNECTED) return fail(s->state == VSock::REFUSED ? E_CONNREFUSED : E_NOTCONN);
    if (s->shut_wr) return fail(E_PIPE);
    const u32 peer = s->peer, init = s->init_addr, cid = s->cid;
    lk.unlock();
    for (u32 off = 0; off < len || len == 0; off += 16384) {
        std::vector<u8> b;
        put_le32(b, init), put_le32(b, cid);
        b.insert(b.end(), data.begin() + off, data.begin() + std::min(len, off + 16384));
        send_packet(peer, K_DATA, b);
        if (!len) break;
    }
    (void)flags;
    return (s32)len;
}
// recvfrom/recv; flags: MSG_PEEK 2, MSG_DONTWAIT 0x80
s32 do_recv(PPUContext& c, int fd, u32 buf, u32 len, s32 flags, u32 addr_ea, u32 len_ea) {
    std::unique_lock lk(g.m);
    auto s = sock(fd);
    if (!s) return fail(E_BADF);
    if (!readable(*s)) {
        if (s->nbio || (flags & 0x80)) return fail(E_WOULDBLOCK);
        if (!wait_until(lk, s->rcvtimeo, [&] { return readable(*s) || !sock(fd); }) || !sock(fd)) return fail(E_WOULDBLOCK);
    }
    if (s->type == 2) {
        Datagram& d = s->rxq.front();
        const u32 n = std::min<u32>(len, (u32)d.data.size());
        if (n) {
            if (!guest_write_ok(buf, n, "net recvfrom")) return fail(E_INVAL);
            memcpy(gmem(buf), d.data.data(), n);
        }
        write_addr(addr_ea, len_ea, d.src, d.sport);
        NLOG("recvfrom(%d) %zu bytes from %s:%u", fd, d.data.size(), ip_str(d.src).c_str(), d.sport);
        if (!(flags & 2)) s->rxq.pop_front();
        return (s32)n;
    }
    if (s->state == VSock::REFUSED) { s->so_error = 0; return fail(E_CONNREFUSED); }
    const u32 n = std::min<u32>(len, (u32)s->rx.size());
    if (n) {
        if (!guest_write_ok(buf, n, "net recv")) return fail(E_INVAL);
        std::copy(s->rx.begin(), s->rx.begin() + n, gmem(buf));
    }
    if (!(flags & 2)) s->rx.erase(s->rx.begin(), s->rx.begin() + n);
    write_addr(addr_ea, len_ea, s->peer, s->peer_port);
    if (!n && s->so_error) return fail(s->so_error);
    return (s32)n;   // 0: the peer closed
}
}  // namespace

// sendto(fd, buf, len, flags, addr, addrlen)
HLE_FUNC(sendto) {
    u32 addr = 0;
    u16 port = 0;
    const bool to = read_addr((u32)ARG(4), (u32)ARG(5), addr, port);
    RET(do_send(c, (int)ARG(0), (u32)ARG(1), (u32)ARG(2), (s32)ARG(3), to, addr, port));
}
HLE_FUNC(send) { RET(do_send(c, (int)ARG(0), (u32)ARG(1), (u32)ARG(2), (s32)ARG(3), false, 0, 0)); }
// recvfrom(fd, buf, len, flags, addr, addrlen*)
HLE_FUNC(recvfrom) { RET(do_recv(c, (int)ARG(0), (u32)ARG(1), (u32)ARG(2), (s32)ARG(3), (u32)ARG(4), (u32)ARG(5))); }
HLE_FUNC(recv) { RET(do_recv(c, (int)ARG(0), (u32)ARG(1), (u32)ARG(2), (s32)ARG(3), 0, 0)); }

// getsockname(fd, addr, len*)
HLE_FUNC(getsockname) {
    std::lock_guard lk(g.m);
    auto s = sock((int)ARG(0));
    if (!s) RET(fail(E_BADF));
    write_addr((u32)ARG(1), (u32)ARG(2), g.addr, s->port);
    RET(0);
}
// setsockopt(fd, level, name, value, len): SOL_SOCKET 0xFFFF
HLE_FUNC(setsockopt) {
    std::lock_guard lk(g.m);
    auto s = sock((int)ARG(0));
    if (!s) RET(fail(E_BADF));
    const s32 level = (s32)ARG(1), name = (s32)ARG(2);
    const u32 v = (u32)ARG(3), len = (u32)ARG(4);
    const s32 val = v && len >= 4 ? (s32)ld32(v) : 0;
    NLOG("setsockopt(%d, %x, %x, %d)", (int)ARG(0), level, name, val);
    if (level == 0xFFFF) {
        if (name == 0x1100) s->nbio = val != 0;                    // SO_NBIO
        else if (name == 0x20) s->broadcast = val != 0;            // SO_BROADCAST
        else if (name == 0x1006 && v && len >= 16) s->rcvtimeo = ld64(v) * 1000000 + ld64(v + 8);   // SO_RCVTIMEO
        else if (name == 0x1005 && v && len >= 16) s->sndtimeo = ld64(v) * 1000000 + ld64(v + 8);   // SO_SNDTIMEO
    }
    RET(0);   // others (buffers, reuse, keepalive, TCP_NODELAY, IP options): accepted
}
// getsockopt(fd, level, name, value, len*)
HLE_FUNC(getsockopt) {
    std::lock_guard lk(g.m);
    auto s = sock((int)ARG(0));
    if (!s) RET(fail(E_BADF));
    const s32 level = (s32)ARG(1), name = (s32)ARG(2);
    const u32 v = (u32)ARG(3), len_ea = (u32)ARG(4);
    s32 out = 0;
    if (level == 0xFFFF) {
        if (name == 0x1007) out = s->so_error, s->so_error = 0;   // SO_ERROR
        else if (name == 0x1008) out = s->type;                   // SO_TYPE
        else if (name == 0x1001 || name == 0x1002) out = 65536;   // SO_SNDBUF / SO_RCVBUF
        else if (name == 0x1100) out = s->nbio;
        else if (name == 0x20) out = s->broadcast;
    }
    if (v) st32(v, (u32)out);
    if (len_ea) st32(len_ea, 4);
    RET(0);
}

// socketpoll(fds {s32 fd, s16 events, s16 revents}[], nfds, timeout ms (-1: forever))
HLE_FUNC(socketpoll) {
    const u32 fds = (u32)ARG(0), n = (u32)ARG(1);
    const s32 timeout = (s32)ARG(2);
    std::unique_lock lk(g.m);
    auto scan = [&] {
        s32 ready = 0;
        for (u32 i = 0; i < n; i++) {
            const u32 e = fds + 8 * i;
            const s32 fd = (s32)ld32(e);
            const u16 ev = ld16(e + 4);
            u16 rev = 0;
            if (fd >= 0) {
                auto s = sock(fd);
                if (!s) rev = 0x20;   // POLLNVAL
                else {
                    if ((ev & (0x01 | 0x40)) && readable(*s)) rev |= ev & (0x01 | 0x40);   // POLLIN / POLLRDNORM
                    if ((ev & 0x04) && writable(*s)) rev |= 0x04;                          // POLLOUT
                    if (s->state == VSock::REFUSED || s->so_error) rev |= 0x08;           // POLLERR
                    if (s->type == 1 && s->peer_fin) rev |= 0x10;                         // POLLHUP
                }
            }
            st16(e + 6, rev);
            ready += rev != 0;
        }
        return ready;
    };
    s32 r = scan();
    if (!r && timeout != 0) {
        auto pred = [&] { return scan() != 0; };
        if (timeout < 0) g.cv.wait(lk, pred);
        else g.cv.wait_for(lk, std::chrono::milliseconds(timeout), pred);
        r = scan();
    }
    RET(r);
}
// socketselect(nfds, read, write, except, timeout {s64 sec, s64 usec} or 0: forever); fd_set: 32 words, bit fd&31
// of word fd>>5
HLE_FUNC(socketselect) {
    const s32 nfds = std::min<s32>((s32)ARG(0), 1024);
    const u32 sets[3] = {(u32)ARG(1), (u32)ARG(2), (u32)ARG(3)}, tv = (u32)ARG(4);
    std::vector<u32> in[3];
    for (int k = 0; k < 3; k++)
        if (sets[k]) for (int w = 0; w < 32; w++) in[k].push_back(ld32(sets[k] + 4 * w));
    std::unique_lock lk(g.m);
    u32 out[3][32];
    auto scan = [&] {
        s32 ready = 0;
        memset(out, 0, sizeof(out));
        for (s32 fd = 0; fd < nfds; fd++) {
            const u32 bit = 1u << (fd & 31);
            auto s = sock(fd);
            for (int k = 0; k < 3; k++) {
                if (!sets[k] || !(in[k][fd >> 5] & bit)) continue;
                const bool r = !s || (k == 0 ? readable(*s) : k == 1 ? writable(*s) : s->state == VSock::REFUSED);
                if (r) out[k][fd >> 5] |= bit, ready++;
            }
        }
        return ready;
    };
    s32 r = scan();
    const u64 us = tv ? ld64(tv) * 1000000 + ld64(tv + 8) : ~0ull;
    if (!r && us) {
        auto pred = [&] { return scan() != 0; };
        if (us == ~0ull) g.cv.wait(lk, pred);
        else g.cv.wait_for(lk, std::chrono::microseconds(us), pred);
        r = scan();
    }
    for (int k = 0; k < 3; k++)
        if (sets[k]) for (int w = 0; w < 32; w++) st32(sets[k] + 4 * w, out[k][w]);
    RET(r);
}

// inet_aton(text, in_addr*) -> 1 valid, 0 not
HLE_FUNC(inet_aton) {
    const std::string s = gstr((u32)ARG(0), 64);
    unsigned a, b, c2, d;
    char tail;
    if (sscanf(s.c_str(), "%u.%u.%u.%u%c", &a, &b, &c2, &d, &tail) != 4 || a > 255 || b > 255 || c2 > 255 || d > 255) RET(0);
    if (ARG(1)) st32((u32)ARG(1), a << 24 | b << 16 | c2 << 8 | d);
    RET(1);
}
// gethostbyname(name) -> hostent {u32 h_name, s32 h_addrtype, s32 h_length, u32 h_aliases, u32 h_addr_list}: only
// dotted addresses resolve (the LAN has no name server; the Medius servers the online mode looks up are gone)
HLE_FUNC(gethostbyname) {
    const std::string s = gstr((u32)ARG(0), 256);
    LOG_I("net: gethostbyname(%s)", s.c_str());
    unsigned a, b, c2, d;
    char tail;
    if (sscanf(s.c_str(), "%u.%u.%u.%u%c", &a, &b, &c2, &d, &tail) != 4) RET(0);
    static u32 h = 0;
    if (!h) h = mem::alloc(64, 16);
    st32(h + 32, a << 24 | b << 16 | c2 << 8 | d);   // the address
    st32(h + 40, h + 32), st32(h + 44, 0);           // h_addr_list
    st32(h + 48, 0);                                 // h_aliases
    gstr_write(h + 52, "", 4);
    st32(h, h + 52), st32(h + 4, 2), st32(h + 8, 4), st32(h + 12, h + 48), st32(h + 16, h + 40);
    RET(h);
}

// ------------------------------------------------------------------ cellNetCtl
// Wired and connected, with this game's LAN address.
HLE_FUNC(cellNetCtlInit) { net_init_once(); RET(CELL_OK); }
HLE_FUNC(cellNetCtlTerm) { RET(CELL_OK); }
HLE_FUNC(cellNetCtlAddHandler) {   // (handler, arg, hid*): the state never changes, so it is never called
    if (ARG(2)) st32((u32)ARG(2), 1);
    RET(CELL_OK);
}
HLE_FUNC(cellNetCtlDelHandler) { RET(CELL_OK); }
// cellNetCtlGetInfo(code, info*): CellNetCtlInfo union
HLE_FUNC(cellNetCtlGetInfo) {
    net_init_once();
    const u32 code = (u32)ARG(0), info = (u32)ARG(1);
    u32 addr;
    {
        std::lock_guard lk(g.m);
        addr = g.addr;
    }
    static std::set<u32> logged;   // (LINK is polled every frame)
    if (logged.insert(code).second) NLOG("cellNetCtlGetInfo(%u)", code);
    switch (code) {
    case 1: st32(info, 0); break;                                           // DEVICE: wired
    case 2: {                                                               // ETHER_ADDR
        const u8 mac[8] = {0x02, 0xF1, 0xCE, 0x13, 0x37, (u8)addr, 0, 0};
        memcpy(gmem(info), mac, 8);
        break;
    }
    case 3: st32(info, 1500); break;                                        // MTU
    case 4: st32(info, 1); break;                                           // LINK: connected
    case 5: st32(info, 1); break;                                           // LINK_TYPE: auto
    case 13: st32(info, 2); break;                                          // IP_CONFIG: static
    case 16: gstr_write(info, ip_str(addr), 16); break;                     // IP_ADDRESS
    case 17: gstr_write(info, "255.255.255.0", 16); break;                  // NETMASK
    case 18: gstr_write(info, ip_str(kSubnet | 254), 16); break;           // DEFAULT_ROUTE
    case 19: case 20: gstr_write(info, "0.0.0.0", 16); break;               // DNS
    case 21: case 24: st32(info, 0); break;                                 // HTTP proxy, UPnP: off
    default: memset(gmem(info), 0, 16); break;
    }
    RET(CELL_OK);
}
// The network start dialog: nothing to show, the connection is up. LOADED and FINISHED at once, UNLOADED on unload
// (CELL_SYSUTIL_NET_CTL_NETSTART_LOADED 0x801, FINISHED 0x802, UNLOADED 0x803).
HLE_FUNC(cellNetCtlNetStartDialogLoadAsync) {
    net_init_once();
    sysutil_post_event(0x801, 0);
    sysutil_post_event(0x802, 0);
    RET(CELL_OK);
}
// (result {u32 size, s32 result}*)
HLE_FUNC(cellNetCtlNetStartDialogUnloadAsync) {
    if (ARG(0)) st32((u32)ARG(0) + 4, 0);
    sysutil_post_event(0x803, 0);
    RET(CELL_OK);
}

// ------------------------------------------------------------------ sceNp
// Never signed in to PSN: Play Online fails at sign-in (its servers are gone), LAN does not use NP.
namespace {
constexpr s32 kNpNotSignedIn = (s32)0x8002AA0A;   // SCE_NP_ERROR_INVALID_STATE family: no NP id while offline
}
HLE_FUNC(sceNpInit) { RET(CELL_OK); }
HLE_FUNC(sceNpTerm) { RET(CELL_OK); }
HLE_FUNC(sceNpManagerGetStatus) {   // (status*): SCE_NP_MANAGER_STATUS_OFFLINE
    if (ARG(0)) st32((u32)ARG(0), (u32)-1);
    RET(CELL_OK);
}
HLE_FUNC(sceNpManagerRegisterCallback) { RET(CELL_OK); }
HLE_FUNC(sceNpManagerGetNpId) { RET(kNpNotSignedIn); }
HLE_FUNC(sceNpManagerGetNetworkTime) { RET(kNpNotSignedIn); }
HLE_FUNC(sceNpManagerRequestTicket) { RET(kNpNotSignedIn); }
HLE_FUNC(sceNpManagerGetTicket) { RET(kNpNotSignedIn); }
HLE_FUNC(sceNpManagerGetTicketParam) { RET(kNpNotSignedIn); }
HLE_FUNC(sceNpManagerGetEntitlementIdList) { RET(0); }   // (count of entitlements)
HLE_FUNC(sceNpManagerGetEntitlementById) { RET(kNpNotSignedIn); }
HLE_FUNC(sceNpManagerGetContentRatingFlag) {   // (flag*, age*): no restriction
    if (ARG(0)) st32((u32)ARG(0), 0);
    if (ARG(1)) st32((u32)ARG(1), 99);
    RET(CELL_OK);
}
HLE_FUNC(sceNpManagerGetChatRestrictionFlag) {
    if (ARG(0)) st32((u32)ARG(0), 0);
    RET(CELL_OK);
}
HLE_FUNC(sceNpBasicRegisterHandler) { RET(CELL_OK); }
HLE_FUNC(sceNpBasicUnregisterHandler) { RET(CELL_OK); }
HLE_FUNC(sceNpBasicSetPresence) { RET(CELL_OK); }
HLE_FUNC(sceNpBasicAddPlayersHistory) { RET(CELL_OK); }
HLE_FUNC(sceNpBasicAddFriend) { RET(kNpNotSignedIn); }
HLE_FUNC(sceNpBasicGetEvent) { RET((s32)0x8002A61C); }   // SCE_NP_BASIC_ERROR_NO_EVENT
HLE_FUNC(sceNpBasicGetBlockListEntryCount) {
    if (ARG(0)) st32((u32)ARG(0), 0);
    RET(CELL_OK);
}
HLE_FUNC(sceNpBasicGetBlockListEntry) { RET(kNpNotSignedIn); }
HLE_FUNC(sceNpUtilCmpNpId) {   // (id1*, id2*): 0 equal (the 16-byte handle decides)
    RET(memcmp(gmem((u32)ARG(0)), gmem((u32)ARG(1)), 16) ? (s32)0x8002AA0B : 0);
}

// Name typed into ONLINE.BIN's CREATE USER NAME form (hle_online_qa.cpp): F1CE_NET_NAME as A-Z/0-9, max 12, with the
// room address' last number appended when another member already uses it, so the lobby never shows two equal names.
std::string net_lobby_name() {
    std::string base;
    for (char ch : env_or("F1CE_NET_NAME", "player")) {
        if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
        if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) base += ch;
        if (base.size() == 12) break;
    }
    if (base.empty()) base = "DRIVER";
    std::lock_guard lk(g.m);
    // g.members is "<name> (<ip>), ...": compare names case-insensitively ("alo" and "ALO" read the same in the lobby)
    // (anchored on ", " so "XALO" never counts as "ALO")
    std::string members = ", " + g.members;
    for (char& ch : members) if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
    const std::string tag = ", " + base + " (";
    const auto first = members.find(tag), last = members.rfind(tag);
    if (g.addr && first != std::string::npos &&
        (members.find(tag + ip_str(g.addr) + ")") == std::string::npos || first != last))
        base = base.substr(0, 10) + std::to_string(g.addr & 0xFF);
    return base;
}

// f1ce_online --room: a room without a game (loader.cpp)
[[noreturn]] void net_room_main() {
#ifdef F1CE_WEB_ROOM
    LOG_E("net: run the room server alongside the browser build");
    process_exit(1);
#else
    const u16 port = (u16)atoi(env_or("F1CE_NET_PORT", "51015").c_str());
    if (!room_start(port, env_or("F1CE_NET_PASSWORD", ""))) process_exit(1);
    for (;;) std::this_thread::sleep_for(std::chrono::hours(1));
#endif
}

// F_READY {u8 ready}: the page's Ready button (f1ce_net_set_ready) and online_wad_probe (hle_online_qa.cpp) on leaving
// the lobby, so the room never keeps a stale Ready that would start a countdown without this player.
int net_send_ready(u8 ready) {
    std::lock_guard lk(g.room_send_m);
    if (g.room == INVALID_SOCKET) return 0;
    std::vector<u8> f = frame(F_READY);
    f.push_back(ready ? 1 : 0);
    return send_frame(g.room, f) ? 1 : 0;
}
int net_send_vote(u8 cal_id) {
#ifdef F1CE_WEB_ROOM
    std::lock_guard lk(g.room_send_m);
    if (g.room == INVALID_SOCKET) return 0;
    std::vector<u8> f = frame(F_VOTE);
    f.push_back(cal_id);
    return send_frame(g.room, f) ? 1 : 0;
#else
    (void)cal_id;
    return 0;
#endif
}
void net_send_role(bool is_host) {
#ifdef F1CE_WEB_ROOM
    const int want = is_host ? 1 : 0;
    std::lock_guard lk(g.room_send_m);
    if (g.room == INVALID_SOCKET || g_role_sent.load(std::memory_order_acquire) == want) return;
    std::vector<u8> f = frame(F_ROLE);
    f.push_back((u8)want);
    if (send_frame(g.room, f)) g_role_sent.store(want, std::memory_order_release);
#else
    (void)is_host;
#endif
}
#ifdef F1CE_WEB_ROOM
extern "C" EMSCRIPTEN_KEEPALIVE int f1ce_net_set_ready(int ready) { return net_send_ready(ready ? 1 : 0); }
extern "C" EMSCRIPTEN_KEEPALIVE int f1ce_net_vote_track(int cal_id) {
    if (cal_id < 0 || cal_id > 18) return 0;
    return net_send_vote((u8)cal_id);
}
#endif

// F_PRESENCE {u8 state}: 0 booting, 1 in a GP lobby, 2 racing (hle_online_qa.cpp). Sent once per change; a socket
// that joins later gets the current one right after F_WELCOME (join_web_room).
void net_send_presence(u8 state) {
#ifdef F1CE_WEB_ROOM
    const int prev = g_presence.exchange(state, std::memory_order_acq_rel);
    std::lock_guard lk(g.room_send_m);
    if (g.room == INVALID_SOCKET || g_presence_sent.load(std::memory_order_acquire) == state) return;
    std::vector<u8> f = frame(F_PRESENCE);
    f.push_back(state);
    if (send_frame(g.room, f)) g_presence_sent.store(state, std::memory_order_release);
    if (prev == 2 && state != 2) print_transport("race end");
#else
    (void)state;   // the native room server has no presence
#endif
}

#ifdef F1CE_WEB_ROOM
// index.html (Module.fceNet), on the browser thread
extern "C" EMSCRIPTEN_KEEPALIVE int f1ce_net_send_signal(unsigned dst, int kind, int len) {
    if (kind < 1 || kind > 4 || len < 0 || len > 8192 || (dst & 0xFFFFFF00) != kSubnet || dst == g.addr) return 0;
    std::lock_guard lk(g.room_send_m);
    if (g.room == INVALID_SOCKET) return 0;
    std::vector<u8> f = frame(F_SIGNAL);
    put_le32(f, dst), f.push_back((u8)kind);
    f.insert(f.end(), g_sig_buf, g_sig_buf + len);
    return send_frame(g.room, f) ? 1 : 0;
}
extern "C" EMSCRIPTEN_KEEPALIVE void f1ce_p2p_state(unsigned addr, int open) {
    if ((addr & 0xFFFFFF00) != kSubnet) return;
    g_p2p_open[addr & 0xFF].store(open ? 1 : 0, std::memory_order_release);
    if (!open) g_p2p_rtt_ms[addr & 0xFF].store(0, std::memory_order_relaxed);
}
extern "C" EMSCRIPTEN_KEEPALIVE void f1ce_p2p_rtt(unsigned addr, int ms) {
    if ((addr & 0xFFFFFF00) == kSubnet && ms >= 0) g_p2p_rtt_ms[addr & 0xFF].store(ms ? (u32)ms : 1, std::memory_order_relaxed);
}
// a datagram body (u16 sport, u16 dport, data) from the data channel bound to addr, in g_p2p_rx_buf
extern "C" EMSCRIPTEN_KEEPALIVE void f1ce_p2p_rx(unsigned addr, int len) {
    if (len < 4 || len > (int)sizeof(g_p2p_rx_buf) || (addr & 0xFFFFFF00) != kSubnet || addr == g.addr) return;
    std::vector<u8> item;
    item.reserve(4 + (size_t)len);
    put_le32(item, addr);
    item.insert(item.end(), g_p2p_rx_buf, g_p2p_rx_buf + len);
    {
        std::lock_guard lk(g_web.m);
        if (g_web.closed) return;
        if (g_web.p2p_rx.size() >= 512) {   // UDP: drop the oldest, never the room (the inbox closes it when full)
            g_web.p2p_rx.pop_front();
            g_p2p_rx_dropped.fetch_add(1, std::memory_order_relaxed);
        }
        g_web.p2p_rx.push_back(std::move(item));
    }
    g_p2p_rx_dgrams.fetch_add(1, std::memory_order_relaxed);
    g_web.cv.notify_one();
}
#endif
