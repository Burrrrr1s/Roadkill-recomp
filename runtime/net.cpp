// Online play (docs/16, docs/17): the host runs the match and sends its state; the client writes it into its own memory and
// sends its controller back.
// Every object of a match sits at the same address on every PC (pools; same binary, same arena), so state is sent as raw 32-bit words
// by address. Each VBLANK of a match the host sends the words of the state regions that changed since its last packet; every
// KEYFRAME VBLANKs it sends all of them, so a lost packet heals. The client applies what arrived at its next VBLANK, i.e. after it
// drew a frame and before it simulates the next one.
//   RK_NET=host:<port>               wait for a client on that UDP port, then send to it (host:127.0.0.1:<port> = this PC only)
//   RK_NET=client:<host>:<port>      e.g. client:127.0.0.1:27015
// Players find each other on the local network with an 8-digit code (Split-Screen / Online screens below). Up to 4 PCs: the host
// and 3 that join, one player each (the host's own split-screen players take free slots too). Not done: reliability beyond
// keyframes, compression, prediction/smoothing.
#include "rt.h"
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern int g_vblankCount;
bool net_match_active(); // netview.cpp: the match frame was drawn recently

namespace {
struct Range {
    u32 lo, hi;
};
// State regions (docs/16): vehicles, players, weapon / suspension pool.
const Range REGIONS[] = {{0x43f958, 0x455f58}, {0x46fe68, 0x4764b8}, {0xed0000, 0xee0000}};
// Words never sent, as offsets inside each vehicle / player slot:
//   +0x4c, +0x50: the object's quadtree cell and the next object in that cell (core/quadtree.cpp FUN_0022b370). They point into the
//                 quadtree, which is not copied; the host's values made the client's cell list loop forever.
//   the rest: written while drawing (view-dependent, docs/16).
const Range VEH_LOCAL[] = {{0x4c, 0x54},     {0x1ca8, 0x1cac}, {0x1d88, 0x1d8c}, {0x1e68, 0x1e6c},
                           {0x1f48, 0x1f4c}, {0x2840, 0x28ac}, {0x295c, 0x29a8}};
const Range PLAYER_LOCAL[] = {{0x4c, 0x54}, {0x1a18, 0x1a1c}};
const u32 VEH0 = 0x43f95c, VEH_SIZE = 0x2cc0, PLAYER0 = 0x46fe68, PLAYER_SIZE = 0x1994;
enum { KEYFRAME = 60, MAX_PACKET = 1200 }; // stay under a typical internet MTU
const u32 MAGIC = 0x524b4e31; // "RKN1"

// Weapon instances (C*Inst, 20 per vehicle, heap): never sent. Every PC runs every car's weapons from the shared controls (the host
// sends all slots' controls). Copying them made a client receive the host's after-firing state (cooldown, round used) together with
// the R2 press, so its own copy never fired and the client saw no rocket. Weapon type and ammo are in the player (+0x14d0, +0x1504),
// which is copied. Found by vtable (all CAbstractWepInst classes: 0x49cb00 + k*0x240 up to 0x4a0c40, at object +4); the object's
// size is in the heap block header before it (size | 1).
std::vector<std::pair<u32, u32>> g_inst; // sorted [from, to)
void findWeaponInstances() {
    g_inst.clear();
    for (u32 a = 0xed0000; a < 0xee0000; a += 4) {
        u32 w = rd32(a);
        if (w < 0x49cb00 || w > 0x4a0c40 || (w - 0x49cb00) % 0x240)
            continue;
        u32 o = a - 4, size = (rd32(o - 4) & ~3u) - 4;
        if (size >= 0x10 && size < 0x10000)
            g_inst.push_back({o, o + size});
    }
}
bool inWeaponInstance(u32 a) {
    auto it = std::upper_bound(g_inst.begin(), g_inst.end(), std::make_pair(a, ~0u));
    return it != g_inst.begin() && a < std::prev(it)->second;
}

bool isLocal(u32 a) {
    if (a >= 0xed0000 && a < 0xee0000 && inWeaponInstance(a))
        return true;
    if (a >= VEH0 && a < VEH0 + 8 * VEH_SIZE) {
        u32 o = (a - VEH0) % VEH_SIZE;
        for (auto &r : VEH_LOCAL)
            if (o >= r.lo && o < r.hi)
                return true;
    }
    if (a >= PLAYER0 && a < PLAYER0 + 4 * PLAYER_SIZE) {
        u32 o = (a - PLAYER0) % PLAYER_SIZE;
        for (auto &r : PLAYER_LOCAL)
            if (o >= r.lo && o < r.hi)
                return true;
    }
    return false;
}

enum Role { NONE, HOST, CLIENT } g_role = NONE;
SOCKET g_sock = INVALID_SOCKET;
sockaddr_in g_peer = {};
std::atomic<bool> g_havePeer{false};
std::mutex g_mx;
std::vector<std::vector<u8>> g_inbox; // client: packets waiting for the next VBLANK
std::vector<u32> g_sent; // host: what the client was last sent, per word of REGIONS
u32 g_seq = 0;
struct Stats {
    u64 packets = 0, bytes = 0, words = 0;
} g_stats;

// Step 4: client -> host controller, one small packet per VBLANK. The host keeps the newest per slot and uses it while it is fresh.
const u32 MAGIC_IN = 0x524b4931; // "RKI1"
struct InputPacket {
    u32 magic, frame;
    u8 slot, pad;
    u16 btn;
    u8 stick[4];
};
struct Remote {
    bool seen = false;
    u32 frame = 0;
    u16 btn = 0;
    u8 stick[4] = {0x80, 0x80, 0x80, 0x80};
    int at = 0;
} g_remote[4];
enum { REMOTE_STALE = 30 }; // VBLANKs without input before the slot is driven with nothing pressed

// Match setup packets (F_002b2428 below).
const u32 MAGIC_READY = 0x524b5231, MAGIC_SETUP = 0x524b5331; // "RKR1", "RKS1"
const u32 UI_PTR = 0x4cda70, ARENA = 0x48c8a0, TABLE = 0x48c8a4, KILLS = 0x4cda98, OPTION = 0x4cda9c;
enum { NAME_LEN = 16 }; // player names: up to 15 characters + 0
struct Ready {
    u32 magic;
    u32 row[7];
    char name[NAME_LEN];
};
struct Setup {
    u32 magic, match, slot, arena, kills, option;
    u32 table[28];
    u32 joins[8];
    char names[4][NAME_LEN];
};
std::string g_names[4]; // name of each slot in the current online match (game thread only)
// Lobby ("RKL1", client -> host, every 6 VBLANKs outside a match): the client's player 1 on the multiplayer screens: its join page
// (3 press START, 4 choosing, 5 finished, 6 arena screen), cursor, choices row and name. The host shows that player live in a
// slot of its own join screen.
const u32 MAGIC_LOBBY = 0x524b4c31;
struct Lobby {
    u32 magic, page, cursor, row[7], arena, kills, option;
    char name[NAME_LEN];
};
// Room ("RKM1", host -> each client, every 6 VBLANKs outside a match): every slot of the host's join screen (page, cursor,
// choices, name), the arena screen's values, and which slot is that client's own player ("you", ~0 before it has one). The
// client shows the other players in free slots of its own join screen, and its arena screen shows the host's arena choice.
const u32 MAGIC_ROOM = 0x524b4d31;
struct Room {
    u32 magic, you, arena, kills, option, page[4], cursor[4], row[4][7];
    char names[4][NAME_LEN];
};
Room g_roomIn = {}; // client: newest from the host
int g_roomAt = -1000; // and the VBLANK it came
int g_stand[4] = {-1, -1, -1, -1}; // client: the local slot showing the host's slot k
// The PCs that joined this host (at most 3). The receiver adds them and fills in what they send (under g_mx); the game thread
// gives each a player slot (slot) and drops the ones that went quiet.
const u32 MAGIC_FULL = 0x524b4631; // "RKF1": host -> a PC asking for its code when 3 have already joined
enum { MAX_PEERS = 3, PEER_TIMEOUT = 300 }; // VBLANKs without a packet before a PC counts as gone (outside a match)
struct Peer {
    bool used = false;
    sockaddr_in addr = {};
    int heardAt = 0;
    int slot = -1; // its player's slot on this host (game thread)
    bool readySeen = false;
    Ready ready = {};
    Lobby lobby = {};
    int lobbyAt = -1000;
    Setup setup = {}; // the match setup sent to it
};
Peer g_peers[MAX_PEERS];
int findPeer(const sockaddr_in &a) {
    for (int i = 0; i < MAX_PEERS; i++)
        if (g_peers[i].used && g_peers[i].addr.sin_addr.s_addr == a.sin_addr.s_addr &&
            g_peers[i].addr.sin_port == a.sin_port)
            return i;
    return -1;
}
int freePeer() {
    for (int i = 0; i < MAX_PEERS; i++)
        if (!g_peers[i].used)
            return i;
    return -1;
}
bool isPeerSlot(int p) { // game thread
    for (auto &pr : g_peers)
        if (pr.used && pr.slot == p)
            return true;
    return false;
}
std::atomic<bool> g_full{false}; // client: the game with this code is full
int g_setupUntil = -1; // host: resend the setup for a while (UDP)
bool g_setupPending = false;
Setup g_setupIn;
u32 g_lastMatch = 0; // client
const u32 MAGIC_HELLO = 0x524b4831; // "RKH1": host -> client, twice a second
std::atomic<bool> g_hostSeen{false}; // client: the host has answered
u32 g_clientSlots = 0; // client: bit per slot of the match it joined

// Every slot's controls, host -> client each VBLANK of a match ("RKP1", 32 bytes). The client presses them for the other cars, so it
// fires their weapons, drops their mines etc. itself, where the copied cars are. Health, ammo and kills still come from the host.
const u32 MAGIC_PADS = 0x524b5031;
struct PadsPacket {
    u32 magic, frame;
    u16 btn[4];
    u8 stick[4][4];
};
PadsPacket g_padsOut = {MAGIC_PADS, 0, {}, {}}; // host: this VBLANK's, filled by net_record_pad
PadsPacket g_padsIn = {0, 0, {}, {}}; // client: newest from the host

// Same-network games by code. The host makes an 8-digit code; the joining PC broadcasts "who has code X?" ("RKQ1" + code) on the
// local network, and only the host with that code answers ("RKA1" + code). The answer's sender address is the host.
const u32 MAGIC_QUERY = 0x524b5131, MAGIC_ANSWER = 0x524b4131; // "RKQ1", "RKA1"
std::atomic<u32> g_code{0}; // host: its code; client: the code it looks for (0: joined by address)
std::atomic<u64> g_findSince{0}; // client: when the search started (GetTickCount64)
std::atomic<u64> g_hostHeardAt{0}; // client: GetTickCount64 of the last packet from the host
std::string g_myAddress; // host: this PC's address on the local network, for the status line

void receiver(SOCKET sock) {
    std::vector<u8> buf(65536);
    for (;;) {
        sockaddr_in from = {};
        int fl = sizeof from;
        int n = recvfrom(sock, (char *)buf.data(), (int)buf.size(), 0, (sockaddr *)&from, &fl);
        if (sock != g_sock)
            return; // stopped (net_stop closed it), or replaced
        if (n <= 0) {
            if (WSAGetLastError() == WSAECONNRESET)
                continue;
            Sleep(1);
            continue;
        }
        if (n == 8 && !memcmp(buf.data(), &MAGIC_QUERY, 4)) { // someone looks for a code: answer only if it is ours
            u32 code;
            memcpy(&code, &buf[4], 4);
            if (g_role == HOST && g_code && code == g_code) {
                bool room;
                {
                    std::lock_guard<std::mutex> lk(g_mx);
                    room = findPeer(from) >= 0 || freePeer() >= 0;
                }
                u32 a[2] = {room ? MAGIC_ANSWER : MAGIC_FULL, code};
                sendto(sock, (const char *)a, 8, 0, (sockaddr *)&from, sizeof from);
            }
            continue;
        }
        if (n == 8 && !memcmp(buf.data(), &MAGIC_FULL, 4)) {
            u32 code;
            memcpy(&code, &buf[4], 4);
            if (g_role == CLIENT && !g_havePeer && g_code && code == g_code)
                g_full = true;
            continue;
        }
        if (n == 8 && !memcmp(buf.data(), &MAGIC_ANSWER, 4)) {
            u32 code;
            memcpy(&code, &buf[4], 4);
            if (g_role == CLIENT && !g_havePeer && g_code && code == g_code) {
                g_peer = from;
                g_full = false;
                g_havePeer = true;
                rt_log("[net] found the game %08u at %s:%d\n", code, inet_ntoa(from.sin_addr), ntohs(from.sin_port));
            }
            continue;
        }
        if (g_role == CLIENT && !g_havePeer)
            continue; // still looking: nothing else counts
        if (g_role == CLIENT)
            g_hostHeardAt = GetTickCount64();
        if (g_role == HOST) { // any packet from a new address = a PC joining ("send to me"), while there is room
            std::lock_guard<std::mutex> lk(g_mx);
            int i = findPeer(from);
            if (i < 0) {
                i = freePeer();
                if (i < 0)
                    continue; // full
                g_peers[i] = Peer();
                g_peers[i].used = true;
                g_peers[i].addr = from;
                g_havePeer = true;
                rt_log("[net] PC %s:%d joined\n", inet_ntoa(from.sin_addr), ntohs(from.sin_port));
            }
            Peer &pr = g_peers[i];
            pr.heardAt = g_vblankCount;
            if (n == (int)sizeof(Lobby) && !memcmp(buf.data(), &MAGIC_LOBBY, 4)) {
                memcpy(&pr.lobby, buf.data(), sizeof pr.lobby);
                pr.lobbyAt = g_vblankCount;
            }
            if (n == (int)sizeof(Ready) && !memcmp(buf.data(), &MAGIC_READY, 4)) {
                if (!pr.readySeen)
                    rt_log("[net] PC %d is ready on the arena screen\n", i + 1);
                memcpy(&pr.ready, buf.data(), sizeof pr.ready);
                pr.readySeen = true;
            }
            InputPacket ip;
            if (n == (int)sizeof ip && !memcmp(buf.data(), &MAGIC_IN, 4)) { // a client's controller for its slot
                memcpy(&ip, buf.data(), sizeof ip);
                if (ip.slot < 4) {
                    Remote &r = g_remote[ip.slot];
                    if (!r.seen || (s32)(ip.frame - r.frame) > 0) {
                        if (!r.seen)
                            rt_log("[net] client plays player %d\n", ip.slot + 1);
                        r.seen = true;
                        r.frame = ip.frame;
                        r.btn = ip.btn;
                        memcpy(r.stick, ip.stick, 4);
                        r.at = g_vblankCount;
                    }
                }
            }
        } else if (n == (int)sizeof(Room) && !memcmp(buf.data(), &MAGIC_ROOM, 4)) {
            std::lock_guard<std::mutex> lk(g_mx);
            memcpy(&g_roomIn, buf.data(), sizeof g_roomIn);
            g_roomAt = g_vblankCount;
        } else if (n == (int)sizeof(PadsPacket) && !memcmp(buf.data(), &MAGIC_PADS, 4)) {
            PadsPacket p;
            memcpy(&p, buf.data(), sizeof p);
            std::lock_guard<std::mutex> lk(g_mx);
            if (g_padsIn.magic != MAGIC_PADS || (s32)(p.frame - g_padsIn.frame) > 0)
                g_padsIn = p;
        } else if (n == 4 && !memcmp(buf.data(), &MAGIC_HELLO, 4)) {
            if (!g_hostSeen)
                rt_log("[net] connected to the host\n");
            g_hostSeen = true;
        } else if (n == (int)sizeof(Setup) && !memcmp(buf.data(), &MAGIC_SETUP, 4)) {
            std::lock_guard<std::mutex> lk(g_mx);
            Setup s;
            memcpy(&s, buf.data(), sizeof s);
            if (s.match != g_lastMatch && s.slot < 4) {
                g_lastMatch = s.match;
                g_setupIn = s;
                g_setupPending = true;
                rt_log("[net] the host started a match\n");
            }
        } else if (n >= 8 && !memcmp(buf.data(), &MAGIC, 4)) {
            std::lock_guard<std::mutex> lk(g_mx);
            g_inbox.emplace_back(buf.begin(), buf.begin() + n);
            if (g_inbox.size() > 4096)
                g_inbox.erase(g_inbox.begin(), g_inbox.begin() + 2048); // client far behind: drop old
        }
    }
}

enum { PORT = 27015 };
std::string g_problem; // why the last start failed, for the status line
} // namespace
std::string window_player_name();
std::string tr(const std::string &en);
std::string trf(const char *fmt, const std::string &a, const std::string &b = ""); // lang.cpp
static std::string myName() {
    std::string n = window_player_name();
    return n.empty() ? tr("Player") : n;
}
static void putName(char *dst, const std::string &s) {
    memset(dst, 0, NAME_LEN);
    memcpy(dst, s.data(), std::min(s.size(), (size_t)NAME_LEN - 1));
}
static std::string getName(const char *src) {
    std::string s(src, strnlen(src, NAME_LEN - 1));
    for (char &ch : s)
        if ((u8)ch < 0x20 || (u8)ch > 0x7e)
            ch = '?';
    return s;
}
namespace {

void stop() {
    SOCKET s = g_sock;
    g_sock = INVALID_SOCKET;
    if (s != INVALID_SOCKET)
        closesocket(s); // its receiver thread sees the change and ends
    g_role = NONE;
    g_havePeer = false;
    g_hostSeen = false;
    g_hostHeardAt = 0;
    g_code = 0;
    std::lock_guard<std::mutex> lk(g_mx);
    g_inbox.clear();
    g_sent.clear();
    for (auto &r : g_remote)
        r = Remote();
    for (auto &pr : g_peers)
        pr = Peer();
    for (int &s : g_stand)
        s = -1;
    g_roomAt = -1000;
    g_roomIn.magic = 0;
    g_full = false;
    g_setupUntil = -1;
    g_setupPending = false;
    g_clientSlots = 0;
    g_padsIn.magic = 0;
}

// "host:<port>" or "host:<address>:<port>" (listen on that address only; 127.0.0.1 for tests: no firewall prompt), "client:<host>:<port>"
bool start(const std::string &s) {
    stop();
    g_problem.clear();
    static bool wsa = [] {
        WSADATA wd;
        return WSAStartup(MAKEWORD(2, 2), &wd) == 0;
    }();
    if (!wsa) {
        g_problem = tr("network not available");
        return false;
    }
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    int big = 1 << 20;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, (char *)&big, sizeof big);
    if (s.rfind("host:", 0) == 0) {
        sockaddr_in a = {};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = INADDR_ANY;
        size_t c = s.rfind(':');
        a.sin_port = htons((u16)atoi(s.c_str() + c + 1));
        if (c > 4)
            inet_pton(AF_INET, s.substr(5, c - 5).c_str(), &a.sin_addr);
        if (bind(sock, (sockaddr *)&a, sizeof a)) {
            rt_log("[net] cannot use port %d (error %d)\n", ntohs(a.sin_port), WSAGetLastError());
            g_problem = trf("port %s is in use", std::to_string(ntohs(a.sin_port)));
            closesocket(sock);
            return false;
        }
        u32 words = 0;
        for (auto &r : REGIONS)
            words += (r.hi - r.lo) / 4;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            g_sent.assign(words, 0);
        }
        // This PC's address, to tell the other player: the one Windows would send from (connecting a UDP socket sends nothing;
        // it only picks the route), else the first ordinary one in the host name's list (which may be a virtual adapter).
        char name[256];
        addrinfo hint = {}, *res = nullptr;
        hint.ai_family = AF_INET;
        g_myAddress.clear();
        {
            SOCKET t = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            sockaddr_in to = {};
            to.sin_family = AF_INET;
            to.sin_port = htons(9);
            inet_pton(AF_INET, "8.8.8.8", &to.sin_addr);
            sockaddr_in me = {};
            int ml = sizeof me;
            if (!connect(t, (sockaddr *)&to, sizeof to) && !getsockname(t, (sockaddr *)&me, &ml)) {
                char a[32];
                inet_ntop(AF_INET, &me.sin_addr, a, sizeof a);
                if (strcmp(a, "0.0.0.0"))
                    g_myAddress = a;
            }
            closesocket(t);
        }
        if (g_myAddress.empty() && !gethostname(name, sizeof name) && !getaddrinfo(name, nullptr, &hint, &res)) {
            for (addrinfo *p = res; p; p = p->ai_next) {
                char t[32];
                inet_ntop(AF_INET, &((sockaddr_in *)p->ai_addr)->sin_addr, t, sizeof t);
                if (strncmp(t, "127.", 4) && strncmp(t, "169.254.", 8)) {
                    g_myAddress = t;
                    break;
                }
            }
            freeaddrinfo(res);
        }
        g_role = HOST;
        rt_log("[net] host on UDP port %d, %u state words\n", ntohs(a.sin_port), words);
    } else if (s.rfind("client:", 0) == 0) {
        size_t c = s.rfind(':');
        std::string host = s.substr(7, c - 7);
        addrinfo hint = {}, *res = nullptr;
        hint.ai_family = AF_INET;
        hint.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(host.c_str(), s.substr(c + 1).c_str(), &hint, &res) || !res) {
            rt_log("[net] cannot resolve %s\n", host.c_str());
            g_problem = trf("cannot find %s", host);
            closesocket(sock);
            return false;
        }
        memcpy(&g_peer, res->ai_addr, sizeof g_peer);
        freeaddrinfo(res);
        g_havePeer = true;
        g_role = CLIENT;
        rt_log("[net] client of %s:%d\n", host.c_str(), ntohs(g_peer.sin_port));
    } else if (s.rfind("find:", 0) == 0) { // "find:<8-digit code>": look for that game on this network
        sockaddr_in a = {};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = INADDR_ANY;
        BOOL yes = TRUE;
        setsockopt(sock, SOL_SOCKET, SO_BROADCAST, (char *)&yes, sizeof yes);
        if (bind(sock, (sockaddr *)&a, sizeof a)) {
            g_problem = tr("network not available");
            closesocket(sock);
            return false;
        }
        g_code = (u32)strtoul(s.c_str() + 5, nullptr, 10);
        g_findSince = GetTickCount64();
        g_havePeer = false;
        g_role = CLIENT;
        rt_log("[net] looking for game %08u on this network\n", (unsigned)g_code);
    } else {
        rt_log("[net] RK_NET must be host:<port> or client:<host>:<port>\n");
        closesocket(sock);
        return false;
    }
    g_sock = sock;
    std::thread(receiver, sock).detach();
    return true;
}

// Host: the addresses of the PCs that joined.
std::vector<sockaddr_in> peerAddrs() {
    std::vector<sockaddr_in> v;
    std::lock_guard<std::mutex> lk(g_mx);
    for (auto &pr : g_peers)
        if (pr.used)
            v.push_back(pr.addr);
    return v;
}
// To every PC that joined (host), or to the host (client).
void sendAll(const void *p, int n) {
    if (g_role == HOST) {
        for (auto &a : peerAddrs())
            sendto(g_sock, (const char *)p, n, 0, (const sockaddr *)&a, sizeof a);
    } else if (g_role == CLIENT && g_havePeer)
        sendto(g_sock, (const char *)p, n, 0, (const sockaddr *)&g_peer, sizeof g_peer);
}

// Host: one VBLANK of state as packets of runs {u32 addr, u16 count, u16 0, count words}, the same packets to every PC (a PC
// that joins later has all of it at the next keyframe).
void hostSend() {
    const std::vector<sockaddr_in> to = peerAddrs();
    if (to.empty())
        return;
    bool key = g_vblankCount % KEYFRAME == 0;
    std::vector<u8> pkt;
    u32 runs = 0;
    auto flush = [&] {
        if (!runs)
            return;
        memcpy(&pkt[8], &runs, 4);
        for (auto &a : to)
            sendto(g_sock, (const char *)pkt.data(), (int)pkt.size(), 0, (const sockaddr *)&a, sizeof a);
        g_stats.packets++;
        g_stats.bytes += pkt.size();
        pkt.clear();
        runs = 0;
    };
    auto begin = [&] {
        if (pkt.empty()) {
            pkt.resize(12);
            memcpy(&pkt[0], &MAGIC, 4);
            u32 s = g_seq++;
            memcpy(&pkt[4], &s, 4);
        }
    };
    size_t idx = 0;
    for (auto &r : REGIONS) {
        for (u32 a = r.lo; a < r.hi;) {
            u32 w = rd32(a);
            size_t i = idx + (a - r.lo) / 4;
            if ((!key && w == g_sent[i]) || isLocal(a)) {
                a += 4;
                continue;
            }
            // a run of words to send: changed (or keyframe), not local, packet not full
            begin();
            size_t head = pkt.size();
            pkt.resize(head + 8);
            u16 n = 0;
            while (a < r.hi && n < 255 && pkt.size() + 4 <= MAX_PACKET) {
                u32 v = rd32(a);
                size_t j = idx + (a - r.lo) / 4;
                if ((!key && v == g_sent[j]) || isLocal(a))
                    break;
                pkt.resize(pkt.size() + 4);
                memcpy(&pkt[pkt.size() - 4], &v, 4);
                g_sent[j] = v;
                a += 4;
                n++;
            }
            u32 start = a - n * 4;
            memcpy(&pkt[head], &start, 4);
            memcpy(&pkt[head + 4], &n, 2);
            runs++;
            g_stats.words += n;
            if (pkt.size() + 12 > MAX_PACKET)
                flush();
        }
        idx += (r.hi - r.lo) / 4;
    }
    flush();
}

// Client: write every run that arrived, in arrival order (later packets win).
void clientApply() {
    std::vector<std::vector<u8>> in;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        in.swap(g_inbox);
    }
    for (auto &p : in) {
        u32 runs;
        memcpy(&runs, &p[8], 4);
        size_t o = 12;
        for (u32 k = 0; k < runs && o + 8 <= p.size(); k++) {
            u32 a;
            u16 n;
            memcpy(&a, &p[o], 4);
            memcpy(&n, &p[o + 4], 2);
            o += 8;
            if (o + n * 4u > p.size())
                break;
            bool ok = false;
            for (auto &r : REGIONS)
                if (a >= r.lo && a + n * 4u <= r.hi)
                    ok = true; // only state regions, never code
            if (ok)
                for (u16 j = 0; j < n; j++) {
                    u32 v;
                    memcpy(&v, &p[o + j * 4], 4);
                    if (!isLocal(a + j * 4))
                        wr32(a + j * 4, v);
                }
            o += n * 4u;
        }
        g_stats.packets++;
        g_stats.bytes += p.size();
    }
}
} // namespace

extern int g_localPlayer; // netview.cpp, RK_VIEW

// --------------------------------------------------------------- match setup (docs/17, "Starting the same match")
// The multiplayer arena screen (core/ui.cpp FUN_002b2428, called with 2 every frame) starts the match on confirm (UI +0x720 byte):
// it counts the joined slots (UI +0x744 state, +0x754 joined), copies each slot's choices (car, team, flags, handicap) from the table
// at 0x48c8a4 (7 words per slot) into the players, and loads arena DAT_0048c8a0 with kill limit DAT_004cda98 and option DAT_004cda9c.
// The client waits on that screen (its confirm is held back) and tells the host its own slot-0 row ("ready"). On the host's
// confirm, the host adds the client in its first free slot and sends the whole setup; the client writes it in and confirms.
static void joinUi(R5900 *c, int op); // below: online controls and status on the join screen
static bool chooserUp();
static void chooser(R5900 *c, int op); // below: the Split-Screen / Online screens
void ui_text(R5900 *c, int x, int y, u32 color, const std::string &s, int line); // hle.cpp
void O_002b2428(R5900 *c);
void F_002b2428(R5900 *c) { // multiplayer arena screen
    if ((int)arg(c, 0) == 1 && g_role == CLIENT) {
        O_002b2428(c);
        ui_text(c, 0x20, (int)rd32(0x4cb3d0) - 0x30, 0xfff0c02d, tr("Online: the host is choosing the arena"), 0);
        return;
    }
    if ((int)arg(c, 0) != 2 || g_role == NONE) {
        O_002b2428(c);
        return;
    }
    u32 ui = rd32(UI_PTR);
    bool confirm = rd8(ui + 0x720) != 0;
    if (g_role == CLIENT) {
        Setup s;
        bool have = false;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            if (g_setupPending) {
                s = g_setupIn;
                g_setupPending = false;
                have = true;
            }
        }
        if (have) {
            wr32(ARENA, s.arena);
            wr32(KILLS, s.kills);
            wr32(OPTION, s.option);
            for (int k = 0; k < 28; k++)
                wr32(TABLE + k * 4, s.table[k]);
            for (int k = 0; k < 8; k++)
                wr32(ui + 0x744 + k * 4, s.joins[k]);
            g_localPlayer = (int)s.slot;
            wr8(ui + 0x720, 1);
            g_clientSlots = 0;
            for (int k = 0; k < 4; k++)
                if (s.joins[4 + k])
                    g_clientSlots |= 1u << k;
            for (int k = 0; k < 4; k++)
                g_names[k] = getName(s.names[k]);
            rt_log("[net] starting the host's match: arena %u, kill limit %u, you are player %u\n", s.arena, s.kills,
                   s.slot + 1);
        } else {
            { // the host's arena choice, live; this screen's own up/down/left/right do nothing
                Room in;
                bool live;
                {
                    std::lock_guard<std::mutex> lk(g_mx);
                    in = g_roomIn;
                    live = in.magic == MAGIC_ROOM && g_vblankCount - g_roomAt < 60;
                }
                if (live && in.page[0] == 6) {
                    for (u32 k = 0x721; k < 0x728; k++)
                        wr8(ui + k, 0);
                    wr32(ARENA, in.arena);
                    wr32(KILLS, in.kills);
                    wr32(OPTION, in.option);
                    wr32(ui + 0x734 + rd32(ui + 0x72c) * 4, in.cursor[0]);
                }
            }
            static bool told = false;
            if (confirm) {
                wr8(ui + 0x720, 0);
                if (!told) {
                    told = true;
                    rt_log("[net] waiting for the host to start\n");
                }
            }
            static int last = -1000;
            if (g_vblankCount - last >= 30) { // "ready", with this PC's player 1 choices
                last = g_vblankCount;
                Ready r = {MAGIC_READY, {}};
                for (int k = 0; k < 7; k++)
                    r.row[k] = rd32(TABLE + k * 4);
                putName(r.name, myName());
                sendto(g_sock, (const char *)&r, sizeof r, 0, (sockaddr *)&g_peer, sizeof g_peer);
            }
        }
        O_002b2428(c);
        return;
    }
    // host: each joined PC's player already has its slot from the join screen (F_002b1540); its latest choices go in
    Peer snap[MAX_PEERS];
    bool any = false;
    if (confirm) {
        {
            std::lock_guard<std::mutex> lk(g_mx);
            for (int i = 0; i < MAX_PEERS; i++)
                snap[i] = g_peers[i];
        }
        for (auto &pr : snap) {
            if (!pr.used || pr.slot < 0)
                continue;
            const u32 *row = pr.readySeen ? pr.ready.row : pr.lobby.row;
            for (int k = 0; k < 7; k++)
                wr32(TABLE + pr.slot * 0x1c + k * 4, row[k]);
            any = true;
        }
        if (any && g_localPlayer < 0)
            g_localPlayer = 0; // the host shows its own player 1
    }
    O_002b2428(c);
    if (confirm && any) {
        Setup s = {MAGIC_SETUP, (u32)GetTickCount(), 0, rd32(ARENA), rd32(KILLS), rd32(OPTION), {}, {}};
        for (int k = 0; k < 28; k++)
            s.table[k] = rd32(TABLE + k * 4);
        for (int k = 0; k < 8; k++)
            s.joins[k] = rd32(ui + 0x744 + k * 4);
        for (int k = 0; k < 4;
             k++) // this PC's player 1 = my name; each joined PC's slot = its name; other players here
            g_names[k] = k == 0 ? myName() : trf("Player %s", std::to_string(k + 1));
        for (auto &pr : snap)
            if (pr.used && pr.slot >= 0) {
                std::string n = getName(pr.readySeen ? pr.ready.name : pr.lobby.name);
                g_names[pr.slot] = n.empty() ? tr("Player") : n;
            }
        for (int k = 0; k < 4; k++)
            putName(s.names[k], g_names[k]);
        int pcs = 0;
        for (int i = 0; i < MAX_PEERS; i++)
            if (snap[i].used && snap[i].slot >= 0) {
                s.slot = (u32)snap[i].slot;
                g_peers[i].setup = s;
                pcs++;
                rt_log("[net] %s (PC %d) is player %d\n", g_names[snap[i].slot].c_str(), i + 1, snap[i].slot + 1);
            }
        g_setupUntil = g_vblankCount + 600;
        rt_log("[net] match started: arena %u, kill limit %u, %d other PC(s)\n", s.arena, s.kills, pcs);
    }
}
// A slot played on another PC counts as plugged in, or the game pauses with "Please reconnect the controller".
//   host: the joined PCs' slots. client: every slot of the host's match (the setup's joined flags, UI +0x754 = joins[4..7]),
//   and on the join screen the slots showing the other players.
bool net_remote_plugged(int p) {
    if (p < 0 || p >= 4)
        return false;
    if (g_role == HOST)
        return isPeerSlot(p);
    if (g_role != CLIENT)
        return false;
    if (g_clientSlots >> p & 1)
        return true;
    if (net_match_active())
        return false;
    for (int s : g_stand)
        if (s == p)
            return true;
    return false;
}

// Multiplayer join screen (core/ui.cpp FUN_002b1540, called with 2 every frame). Per slot, UI +0x744: 3 empty, 4 choosing, 5 finished
// ("Waiting..."). It moves on to the arena screen when no slot is choosing and at least 2 are finished. Each slot's choices are its row
// of the table at 0x48c8a4.
//   host:   once the client's player is finished, the first empty slot becomes the client's player (finished, with its row).
//   client: once its player 1 is finished, it tells the host (ready), and once the host has answered, the first empty slot stands in
//           for the host's player so the screen moves on; the arena screen then waits for the host's setup.
void O_002b1540(R5900 *c);
// The join screen is pages 3 (press START), 4 (choosing) and 5 (finished), one per slot (UI +0x744 = page; table at 0x48d570):
// the online controls and status lines run on whichever of them is up, once per frame.
static void lobbyStep(R5900 *c);
void O_002b0770(R5900 *c);
static void joinPage(R5900 *c, void (*orig)(R5900 *)) {
    const int op = (int)arg(c, 0);
    static int lastIn = -1, lastDraw = -1;
    if (chooserUp()) { // Split-Screen / Online first: the page's own panels wait
        if (op == 2 && lastIn != g_vblankCount) {
            lastIn = g_vblankCount;
            chooser(c, 2);
            c->r[4].sd[0] = 2;
        }
        if (op == 1) {
            if (lastDraw != g_vblankCount) {
                lastDraw = g_vblankCount;
                chooser(c, 1);
            }
            return;
        }
        orig(c);
        return;
    }
    if (op == 2 && lastIn != g_vblankCount) {
        lastIn = g_vblankCount;
        lobbyStep(c);
        joinUi(c, 2);
        c->r[4].sd[0] = 2;
    }
    orig(c);
    if (op == 1 && lastDraw != g_vblankCount) {
        lastDraw = g_vblankCount;
        joinUi(c, 1);
    }
}
void O_002afe68(R5900 *c);
void F_002afe68(R5900 *c) {
    joinPage(c, O_002afe68);
}
void F_002b0770(R5900 *c) {
    joinPage(c, O_002b0770);
}
void F_002b1540(R5900 *c) {
    joinPage(c, O_002b1540);
}
static void lobbyStep(R5900 *c) {
    if (g_role == NONE)
        return;
    u32 ui = rd32(UI_PTR);
    auto state = [&](int k) {
        return (int)rd32(ui + 0x744 + k * 4);
    };
    // a slot already showing another PC's player is not empty, even while that player is on "press START"
    auto taken = [&](int k) {
        if (g_role == HOST)
            return isPeerSlot(k);
        for (int s : g_stand)
            if (s == k)
                return true;
        return false;
    };
    auto firstEmpty = [&] {
        for (int k = 1; k < 4; k++)
            if (state(k) == 3 && !taken(k))
                return k;
        return -1;
    };
    // Another PC's player, live, in one of this screen's slots: its page (3 press START, 4 choosing, 5 finished; its arena screen
    // counts as finished), its cursor and its choices. Entering "choosing" runs the page's set-up (the option lines) as the game does.
    auto mirror = [&](int slot, u32 inPage, u32 cursor, const u32 *row) {
        int page = inPage == 6 ? 5 : (int)inPage;
        if (page < 3 || page > 5)
            return;
        if (page == 4 && state(slot) != 4 && state(0) != 4 && state(0) != 3) {
            c->r[4].sd[0] = 0;
            O_002b0770(c);
        }
        wr32(ui + 0x744 + slot * 4, (u32)page);
        wr32(ui + 0x734 + slot * 4, cursor);
        for (int k = 0; k < 7; k++)
            wr32(TABLE + slot * 0x1c + k * 4, row[k]);
    };
    // a slot that stops showing another PC's player is empty again
    auto release = [&](int slot) {
        if (state(slot) == 4 || state(slot) == 5)
            wr32(ui + 0x744 + slot * 4, 3);
    };
    if (g_role ==
        HOST) { // each joined PC's player in a slot of its own (the copy: the guest calls below must not hold g_mx)
        Peer snap[MAX_PEERS];
        {
            std::lock_guard<std::mutex> lk(g_mx);
            for (int i = 0; i < MAX_PEERS; i++)
                snap[i] = g_peers[i];
        }
        for (int i = 0; i < MAX_PEERS; i++) {
            Peer &pr = g_peers[i];
            if (!snap[i].used)
                continue;
            const Lobby &in = snap[i].lobby;
            bool live = in.magic == MAGIC_LOBBY && g_vblankCount - snap[i].lobbyAt < 60;
            if (!live) {
                if (pr.slot >= 0) {
                    release(pr.slot);
                    rt_log("[net] PC %d stopped answering: player %d is free\n", i + 1, pr.slot + 1);
                    pr.slot = -1;
                }
                continue;
            }
            if (in.page < 3 || in.page > 6)
                continue;
            if (pr.slot < 0 || state(pr.slot) < 3 || state(pr.slot) > 5) {
                pr.slot = -1;
                pr.slot = firstEmpty();
                if (pr.slot >= 0)
                    rt_log("[net] PC %d's player is player %d\n", i + 1, pr.slot + 1);
            }
            if (pr.slot >= 0)
                mirror(pr.slot, in.page, in.cursor, in.row);
        }
        return;
    }
    if (state(0) == 5) { // client, player 1 finished: "ready" for the host's arena screen
        static int last = -1000;
        if (g_vblankCount - last >= 30) {
            last = g_vblankCount;
            Ready r = {MAGIC_READY, {}};
            for (int k = 0; k < 7; k++)
                r.row[k] = rd32(TABLE + k * 4);
            putName(r.name, myName());
            sendto(g_sock, (const char *)&r, sizeof r, 0, (sockaddr *)&g_peer, sizeof g_peer);
        }
    }
    // client: every player of the host's join screen except this PC's own, each in a free slot here
    Room in;
    bool live;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        in = g_roomIn;
        live = in.magic == MAGIC_ROOM && g_vblankCount - g_roomAt < 60;
    }
    if (!live)
        return;
    for (int k = 0; k < 4; k++) {
        bool want = k != (int)in.you && in.page[k] >= 4 && in.page[k] <= 6;
        int &s = g_stand[k];
        if (want && (s < 0 || state(s) < 3 || state(s) > 5)) {
            s = -1;
            s = firstEmpty();
            if (s >= 0)
                rt_log("[net] the host's player %d is shown as player %d\n", k + 1, s + 1);
        }
        if (s < 0)
            continue;
        if (want)
            mirror(s, in.page[k], in.cursor[k], in.row[k]);
        else {
            release(s);
            s = -1;
        }
    }
}
// The lobby messages (net_vblank, every 6 VBLANKs outside a match). Client: this PC's player 1 on the multiplayer screens. Host:
// every slot of its join screen, to each joined PC with that PC's own slot.
static void sendLobby() {
    u32 ui = rd32(UI_PTR);
    const bool onJoin = ui && !chooserUp();
    if (g_role == CLIENT) {
        Lobby l = {MAGIC_LOBBY, 0, 0, {}, rd32(ARENA), rd32(KILLS), rd32(OPTION), {}};
        if (onJoin) {
            u32 page = rd32(ui + 0x744);
            if (page >= 3 && page <= 6) {
                l.page = page;
                l.cursor = rd32(ui + 0x734);
            }
        }
        for (int k = 0; k < 7; k++)
            l.row[k] = rd32(TABLE + k * 4);
        putName(l.name, myName());
        sendAll(&l, sizeof l);
        return;
    }
    Room r = {MAGIC_ROOM, ~0u, rd32(ARENA), rd32(KILLS), rd32(OPTION), {}, {}, {}, {}};
    for (int k = 0; k < 4; k++) {
        if (onJoin) {
            u32 page = rd32(ui + 0x744 + k * 4);
            if (page >= 3 && page <= 6) {
                r.page[k] = page;
                r.cursor[k] = rd32(ui + 0x734 + k * 4);
            }
        }
        for (int j = 0; j < 7; j++)
            r.row[k][j] = rd32(TABLE + k * 0x1c + j * 4);
    }
    putName(r.names[0], myName());
    std::vector<std::pair<sockaddr_in, int>> to;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        for (auto &pr : g_peers)
            if (pr.used) {
                to.push_back({pr.addr, pr.slot});
                if (pr.slot >= 0)
                    putName(r.names[pr.slot], getName(pr.lobby.name));
            }
    }
    for (auto &[addr, slot] : to) {
        r.you = slot >= 0 ? (u32)slot : ~0u;
        sendto(g_sock, (const char *)&r, sizeof r, 0, (const sockaddr *)&addr, sizeof addr);
    }
}

// pad.cpp, once per VBLANK on the game thread.
int net_client_slot() {
    return g_role == CLIENT && g_localPlayer >= 0 && net_match_active() ? g_localPlayer : -1;
}
void net_send_pad(u16 btn, const u8 stick[4]) {
    if (g_role != CLIENT)
        return;
    InputPacket ip = {MAGIC_IN, (u32)g_vblankCount, (u8)g_localPlayer, 0, btn, {}};
    memcpy(ip.stick, stick, 4);
    sendto(g_sock, (const char *)&ip, sizeof ip, 0, (sockaddr *)&g_peer, sizeof g_peer);
}
bool net_remote_pad(int p, u16 *btn, u8 stick[4]) {
    if (g_role != HOST || p < 0 || p >= 4 || !net_match_active())
        return false;
    std::lock_guard<std::mutex> lk(g_mx);
    Remote &r = g_remote[p];
    bool fresh = r.seen && g_vblankCount - r.at <= REMOTE_STALE;
    // a joined PC's slot, nothing heard yet: idle
    if (!fresh && isPeerSlot(p)) {
        *btn = 0;
        memset(stick, 0x80, 4);
        return true;
    }
    if (!fresh)
        return false;
    *btn = r.btn;
    memcpy(stick, r.stick, 4);
    return true;
}

// --------------------------------------------------------------- settings
// RK_NET (tests) fixes the role for the whole run. Otherwise the Split-Screen / Online screens (below) decide, each time Multiplayer
// is opened: online=0/1/2 in roadkill.cfg holds the last choice, host= the last code typed (an address there still works, for tests).
// The network is off until then.
int window_online();
void window_set_online(int m);
std::string window_host_addr();
void window_set_host_addr(const std::string &s);
static bool g_fixed = false; // RK_NET given
static u32 g_hostCode = 0; // the code of the game this PC hosts
static bool isCode(const std::string &s) {
    return s.size() == 8 && s.find_first_not_of("0123456789") == std::string::npos;
}
static void applySetting() {
    int mode = window_online();
    std::string addr = window_host_addr();
    static const char *bind = getenv("RK_NET_BIND"); // tests: listen on 127.0.0.1 only (no firewall prompt)
    if (mode == 1) {
        if (start("host:" + (bind ? std::string(bind) + ":" : std::string()) + std::to_string(PORT)))
            g_code = g_hostCode;
    } else if (mode == 2 && isCode(addr))
        start("find:" + addr);
    else if (mode == 2 && !addr.empty())
        start("client:" + addr + (addr.find(':') == std::string::npos ? ":" + std::to_string(PORT) : ""));
    else {
        stop();
        g_problem.clear();
    }
}
static std::string showCode(u32 code) {
    char b[16];
    snprintf(b, sizeof b, "%04u %04u", code / 10000, code % 10000);
    return b;
}

// Client looking for a code: ask every network this PC is on, twice a second (and this PC itself, for two copies on one PC).
// Home networks are /24, so each local address with .255 is its network's broadcast; 255.255.255.255 covers the main one.
static void sendQuery() {
    u32 q[2] = {MAGIC_QUERY, g_code};
    auto to = [&](u32 ip) {
        sockaddr_in a = {};
        a.sin_family = AF_INET;
        a.sin_port = htons(PORT);
        a.sin_addr.s_addr = ip;
        sendto(g_sock, (const char *)q, 8, 0, (sockaddr *)&a, sizeof a);
    };
    to(htonl(INADDR_BROADCAST));
    to(htonl(INADDR_LOOPBACK));
    char name[256];
    addrinfo hint = {}, *res = nullptr;
    hint.ai_family = AF_INET;
    if (!gethostname(name, sizeof name) && !getaddrinfo(name, nullptr, &hint, &res)) {
        for (addrinfo *p = res; p; p = p->ai_next) {
            u32 ip = ntohl(((sockaddr_in *)p->ai_addr)->sin_addr.s_addr);
            if ((ip >> 24) != 127)
                to(htonl(ip | 0xff));
        }
        freeaddrinfo(res);
    }
}

// --------------------------------------------------------------- Multiplayer: Split-Screen / Online, Host / Join, code
// Opening Multiplayer shows, on the first join page (page 3) and in place of its panels: Split-Screen / Online; Online leads to
// Host a game / Join a game; Join asks for the host's 8-digit code. Split-Screen goes on with the network off, Host makes a new
// code, Join looks for that code on this network. Then the game's own join and arena screens follow. While these screens are up
// the game sees no buttons (text entry, pad.cpp), except that Back on the first screen is let through to return to the title.
// Keyboard: arrows, Enter or X to choose, S (Triangle) or Esc back; digits typed for the code.
u16 pad_buttons(int p);
u16 pad_buttons_no_keyboard(int p);
void window_text_entry(bool on);
bool window_text_entry_on();
std::string window_take_typed();
void ui_text_big(R5900 *c, int x, int y, u32 color, const std::string &s, int slot, float scale);
enum : u16 {
    B_SELECT = 1,
    B_START = 8,
    B_UP = 0x10,
    B_RIGHT = 0x20,
    B_DOWN = 0x40,
    B_LEFT = 0x80,
    B_L1 = 0x400,
    B_R1 = 0x800,
    B_TRIANGLE = 0x1000,
    B_CIRCLE = 0x2000,
    B_CROSS = 0x4000
};
enum Screen { CH_MODE, CH_NAME, CH_ONLINE, CH_CODE, CH_DONE };
static Screen g_ch = CH_MODE;
static int g_chSel = 0;
static bool g_backOut = false; // Back pressed on the first screen: the game is returning to the title
static bool g_releaseWait = false; // input stays blocked until every button is let go
static std::string g_codeEdit;
static size_t g_codeCur = 0;
void net_on_title() { // hle.cpp, title screen: next time Multiplayer starts at the first screen
    if (g_ch != CH_MODE || g_backOut) {
        g_ch = CH_MODE;
        g_chSel = 0;
        g_backOut = false;
        window_text_entry(false);
    }
    if (!g_fixed && g_role != NONE) {
        stop();
        g_problem.clear();
    }
}
static bool chooserUp() {
    if (g_fixed || g_ch == CH_DONE)
        return false;
    u32 ui = rd32(UI_PTR);
    return ui && rd32(ui + 0x744) == 3;
}
// The player name editor (name= in roadkill.cfg): asked for the first time Online is picked, changed later in Options (hle.cpp).
// Keyboard: type, Backspace, Enter done, Esc cancel. Controller: left/right move, up/down change a character, Cross done, Circle cancel.
// While it is open the game sees nothing pressed (text entry, pad.cpp); the caller turns that off once every button is let go.
void window_set_player_name(const std::string &s);
static std::string g_edit;
static size_t g_cur = 0;
static bool g_editing = false;
static u16 g_editPrev = 0;
void name_edit_begin() {
    g_edit = window_player_name();
    g_cur = g_edit.size();
    g_editing = true;
    g_editPrev = pad_buttons_no_keyboard(0);
    window_text_entry(true);
}
bool name_editing() {
    return g_editing;
}
std::string name_edit_line() {
    return g_edit.substr(0, g_cur) + "_" + g_edit.substr(std::min(g_cur, g_edit.size()));
}
int name_edit_step() { // 0 still typing, 1 done (saved), 2 cancelled
    if (!g_editing)
        return 2;
    static const std::string chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789 -_.";
    const size_t maxLen = NAME_LEN - 1;
    u16 pad = pad_buttons_no_keyboard(0), padPress = pad & ~g_editPrev;
    g_editPrev = pad;
    bool done = false, cancel = false;
    for (char ch : window_take_typed()) {
        if (ch == '\r')
            done = true;
        else if (ch == 27)
            cancel = true;
        else if (ch == '\b') {
            if (g_cur)
                g_edit.erase(--g_cur, 1);
        } else if (g_edit.size() < maxLen && chars.find(ch) != std::string::npos)
            g_edit.insert(g_cur++, 1, ch);
    }
    if (padPress & B_LEFT && g_cur)
        g_cur--;
    if (padPress & B_RIGHT && g_cur < g_edit.size() && g_cur < maxLen)
        g_cur++;
    if (padPress & (B_UP | B_DOWN)) {
        if (g_cur >= g_edit.size()) {
            if (g_edit.size() < maxLen)
                g_edit += chars[0];
            g_cur = std::min(g_cur, g_edit.size() - 1);
        } else {
            size_t k = chars.find(g_edit[g_cur]);
            if (k == std::string::npos)
                k = 0;
            g_edit[g_cur] = chars[(k + (padPress & B_UP ? 1 : chars.size() - 1)) % chars.size()];
        }
    }
    if (padPress & (B_CROSS | B_START))
        done = true;
    if (padPress & B_CIRCLE)
        cancel = true;
    while (done && !g_edit.empty() && g_edit.back() == ' ')
        g_edit.pop_back();
    while (done && !g_edit.empty() && g_edit[0] == ' ')
        g_edit.erase(0, 1);
    if (done && g_edit.empty())
        done = false; // a name is needed
    if (!done && !cancel)
        return 0;
    g_editing = false;
    if (cancel)
        return 2;
    window_set_player_name(g_edit);
    rt_log("[net] player name set to %s\n", g_edit.c_str());
    return 1;
}
// the game gets buttons again once all are let go
static void finishChooser() {
    g_ch = CH_DONE;
    g_releaseWait = true;
}
static void chooser(R5900 *c, int op) {
    static u16 prevAll = 0xffff, prevPad = 0xffff;
    if (op == 2) {
        if (g_backOut)
            return;
        if (!window_text_entry_on())
            window_text_entry(true);
        u16 all = pad_buttons(0), pad = pad_buttons_no_keyboard(0), press = all & ~prevAll, padPress = pad & ~prevPad;
        prevAll = all;
        prevPad = pad;
        if (g_ch == CH_NAME) {
            if (!name_editing())
                name_edit_begin();
            int r = name_edit_step();
            if (r == 1) {
                g_ch = CH_ONLINE;
                g_chSel = 0;
            }
            if (r == 2) {
                g_ch = CH_MODE;
                g_chSel = 1;
            }
            if (!window_text_entry_on())
                window_text_entry(true);
            return;
        }
        if (g_ch == CH_CODE) { // typing: keyboard characters, controller buttons
            bool done = false, back = false;
            for (char ch : window_take_typed()) {
                if (ch == '\r')
                    done = true;
                else if (ch == 27)
                    back = true;
                else if (ch == '\b') {
                    if (g_codeCur)
                        g_codeEdit.erase(--g_codeCur, 1);
                } else if (ch >= '0' && ch <= '9' && g_codeEdit.size() < 8)
                    g_codeEdit.insert(g_codeCur++, 1, ch);
            }
            if (padPress & B_LEFT && g_codeCur)
                g_codeCur--;
            if (padPress & B_RIGHT && g_codeCur < g_codeEdit.size() && g_codeCur < 7)
                g_codeCur++;
            if (padPress & (B_UP | B_DOWN)) {
                if (g_codeCur >= g_codeEdit.size())
                    g_codeEdit += '0';
                char &d = g_codeEdit[g_codeCur];
                d = (char)('0' + ((d - '0') + (padPress & B_UP ? 1 : 9)) % 10);
            }
            if (padPress & (B_CROSS | B_START))
                done = true;
            if (padPress & (B_TRIANGLE | B_CIRCLE))
                back = true;
            if (back) {
                g_ch = CH_ONLINE;
                g_chSel = 1;
                return;
            }
            if (done && isCode(g_codeEdit)) {
                window_set_host_addr(g_codeEdit);
                window_set_online(2);
                applySetting();
                rt_log("[net] join: looking for code %s\n", g_codeEdit.c_str());
                finishChooser();
            }
            return;
        }
        window_take_typed(); // menus: typed characters are not used
        const int items = 2;
        if (press & B_UP)
            g_chSel = (g_chSel + items - 1) % items;
        if (press & B_DOWN)
            g_chSel = (g_chSel + 1) % items;
        bool ok = press & (B_CROSS | B_START), back = press & (B_TRIANGLE | B_CIRCLE);
        if (g_ch == CH_MODE) {
            // the game sees Back next frame: title
            if (back) {
                g_backOut = true;
                window_text_entry(false);
                return;
            }
            if (ok && g_chSel == 0) {
                window_set_online(0);
                applySetting();
                rt_log("[net] split screen\n");
                finishChooser();
            }
            if (ok && g_chSel == 1) { // online: a name first, the first time
                g_chSel = 0;
                if (window_player_name().empty()) {
                    g_ch = CH_NAME;
                    name_edit_begin();
                } else
                    g_ch = CH_ONLINE;
            }
        } else if (g_ch == CH_ONLINE) {
            if (back) {
                g_ch = CH_MODE;
                g_chSel = 1;
                return;
            }
            if (ok && g_chSel == 0) {
                g_hostCode =
                    10000000u +
                    (u32)((GetTickCount64() * 2654435761ull ^ (u64)GetCurrentProcessId() * 40503u) % 90000000u);
                if (const char *tc = getenv("RK_TESTCODE"))
                    g_hostCode = (u32)strtoul(tc, nullptr, 10); // test aid: a fixed code
                window_set_online(1);
                applySetting();
                rt_log("[net] hosting, code %08u\n", g_hostCode);
                finishChooser();
            }
            if (ok && g_chSel == 1) {
                g_ch = CH_CODE;
                g_codeEdit = isCode(window_host_addr()) ? window_host_addr() : "";
                g_codeCur = g_codeEdit.size() < 8 ? g_codeEdit.size() : 7;
            }
        }
        return;
    }
    // op 1: draw
    const int w = (int)rd32(0x4cb3cc), h = (int)rd32(0x4cb3d0), x = w / 4, top = h / 2 - 0x40;
    const u32 on = 0xfff0c02d, off = 0xffe1e1e1, dim = 0xff808080;
    if (g_ch == CH_NAME) {
        ui_text_big(c, x, top, dim, tr("Online"), 12, 1.3f);
        ui_text_big(c, x, top + 0x30, off, tr("Your name for online games:"), 13, 1.1f);
        ui_text_big(c, x, top + 0x58, on, name_edit_line(), 14, 1.6f);
        ui_text(c, 0x20, h - 0x38, 0xffe1e1e1, tr("Type a name, or Up/Down and Left/Right on the controller"), 0);
        ui_text(c, 0x20, h - 0x26, 0xfff0c02d, tr("Enter/X: OK    Esc/Circle: back    (change it later in Options)"),
                1);
        return;
    }
    if (g_ch == CH_CODE) {
        ui_text_big(c, x, top, dim, tr("Join a game"), 12, 1.3f);
        ui_text_big(c, x, top + 0x30, off, tr("Enter the host's code:"), 13, 1.1f);
        std::string shown;
        for (int k = 0; k < 8; k++) {
            if (k == 4)
                shown += ' ';
            char d = k < (int)g_codeEdit.size() ? g_codeEdit[k] : '-';
            if ((size_t)k == g_codeCur) {
                shown += '[';
                shown += d;
                shown += ']';
            } else
                shown += d;
        }
        ui_text_big(c, x, top + 0x58, on, shown, 14, 1.8f);
        ui_text(c, 0x20, h - 0x38, 0xffe1e1e1, tr("Type the 8 digits, or Up/Down and Left/Right on the controller"), 0);
        ui_text(c, 0x20, h - 0x26, 0xfff0c02d, tr("Enter/X: join    Esc/Triangle: back"), 1);
        return;
    }
    const std::string title = tr(g_ch == CH_MODE ? "Multiplayer" : "Online (same network)");
    const std::string item[2] = {tr(g_ch == CH_MODE ? "Split-Screen" : "Host a game"),
                                 tr(g_ch == CH_MODE ? "Online" : "Join a game")};
    ui_text_big(c, x, top, dim, title, 12, 1.3f);
    for (int k = 0; k < 2; k++)
        ui_text_big(c, x + 0x10, top + 0x38 + k * 0x2c, k == g_chSel ? on : off, item[k], 13 + k, 1.6f);
    if (g_ch == CH_ONLINE) {
        ui_text(c, 0x20, h - 0x38, 0xffe1e1e1, tr("Host: get a code for the other players.  Join: type their code."),
                0);
        ui_text(c, 0x20, h - 0x26, 0xfff0c02d, tr("All PCs must be on the same home network (up to 4)."), 1);
    }
}

// --------------------------------------------------------------- join screen: name and status
static void joinUi(R5900 *c, int op) {
    if (op == 2) { // after the Split-Screen / Online screens: buttons for the game again once all are let go
        if (g_releaseWait && !pad_buttons(0)) {
            g_releaseWait = false;
            window_text_entry(false);
        }
        return;
    }
    // op 1: three lines at the bottom left
    const int mode = g_role == HOST ? 1 : g_role == CLIENT ? 2 : 0;
    std::string l0, l1, l2;
    bool heard = GetTickCount64() - g_hostHeardAt.load() < 3000;
    // host: the joined PCs' players, "Name (player)", and whether one is connected without a slot yet
    std::string joined;
    bool connected = false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        for (auto &pr : g_peers) {
            if (!pr.used)
                continue;
            connected = true;
            if (pr.slot < 0)
                continue;
            std::string n = getName(pr.readySeen ? pr.ready.name : pr.lobby.name);
            if (n.empty())
                n = tr("Online player");
            joined += (joined.empty() ? "" : ", ") + n + " (" + std::to_string(pr.slot + 1) + ")";
        }
    }
    l0 = trf("Name: %s   (change it in Options)", myName());
    if (mode == 0) {
        return; // split screen: nothing to add
    } else if (mode == 1) {
        l1 = trf("Online: Host   Your code: %s", g_code ? showCode(g_code) : std::string("-"));
        l2 = !g_problem.empty() ? trf("Problem: %s", g_problem)
             : !joined.empty()  ? trf("Joined: %s", joined)
                                : tr(connected ? "Online player connected, choosing a car"
                                               : "Waiting for a player: give them the code");
    } else {
        bool searching = !g_havePeer, long_ = GetTickCount64() - g_findSince.load() > 8000;
        l1 = g_code ? trf("Online: Join   Code: %s", showCode(g_code)) : tr("Online: Join");
        l2 = !g_problem.empty() ? trf("Problem: %s", g_problem)
             : g_full           ? trf("Problem: %s", tr("that game is full (4 players)"))
                                : tr(searching ? (long_ ? "No game with this code on this network yet. Still looking..."
                                                        : "Looking for the game on this network...")
                                     : heard   ? "Connected: press START and choose a car"
                                               : "Connecting...");
    }
    int h = (int)rd32(0x4cb3d0);
    if (mode == 1 && g_code && !g_fixed)
        ui_text_big(c, 0x20, 0x0c, 0xfff0c02d, trf("Code: %s", showCode(g_code)), 15, 1.4f); // large, for reading out
    if (!l0.empty())
        ui_text(c, 0x20, h - 0x4a, 0xffe1e1e1, l0, 2);
    if (!l1.empty())
        ui_text(c, 0x20, h - 0x38, 0xffe1e1e1, l1, 0);
    if (!l2.empty())
        ui_text(c, 0x20, h - 0x26, 0xfff0c02d, l2, 1);
}

// --------------------------------------------------------------- in the match: names and kills
// FUN_001de6c8(hud, x, y) draws this player's "Kills %d" at the top left of its screen region, in the player's colour (player +0x14b0),
// with FUN_0018b548(font, x, y, colour, shadow, text). In an online deathmatch (game mode +0x54dc == 2) it draws instead one line per
// player of the match: name and kills, each in that player's colour.
void O_001de6c8(R5900 *c);
void F_0018b548(R5900 *c);
void F_001de6c8(R5900 *c) {
    u32 game = rd32(0x4cb850), world = rd32(0x4ccf8c);
    if (g_role == NONE || !net_match_active() || !game || !world || rd32(game + 0x54dc) != 2) {
        O_001de6c8(c);
        return;
    }
    const u32 hud = arg(c, 0);
    const int x = (int)rd32(hud + 0x720) + (int)arg(c, 1), y0 = (int)rd32(hud + 0x728) + (int)arg(c, 2);
    const int players = std::min(4, (int)rd32(world + 0x372d4));
    const u32 fontp = rd32(0x4cc588), font = rd32(fontp);
    const u32 scale = rd32(font + 0x248c);
    wr32(font + 0x248c, rd32(0x4c8b44)); // the HUD text size, as the original sets it
    const u64 sp = c->r[29].d[0];
    c->r[29].d[0] = sp - 0x100; // room for the text on the guest stack
    const u32 buf = (u32)(sp - 0x100) + 0x40;
    // leader first: sorted by kills, ties keep player order
    int order[4];
    float kl[4];
    for (int p = 0; p < players; p++) {
        order[p] = p;
        u32 w = rd32(world + 0x372d8 + p * 0x1994 + 0x14a8);
        memcpy(&kl[p], &w, 4);
    }
    std::stable_sort(order, order + players, [&](int a, int b) { return kl[a] > kl[b]; });
    for (int row = 0; row < players; row++) {
        const int p = order[row];
        u32 pl = world + 0x372d8 + p * 0x1994;
        float kills = kl[p];
        std::string name = g_names[p].empty() ? trf("Player %s", std::to_string(p + 1)) : g_names[p];
        std::string s = name + "   " + std::to_string((int)kills);
        for (size_t i = 0; i <= s.size() && i < 0x60; i++)
            wr8(buf + (u32)i, i < s.size() ? (u8)s[i] : 0);
        c->r[4].sd[0] = (s32)font;
        c->r[5].sd[0] = x;
        c->r[6].sd[0] = y0 + row * 0x12;
        c->r[7].sd[0] = (s32)rd32(pl + 0x14b0);
        c->r[8].sd[0] = (s64)(s32)0xff000000;
        c->r[9].sd[0] = (s32)buf;
        F_0018b548(c);
    }
    c->r[29].d[0] = sp;
    wr32(font + 0x248c, scale);
}

// Kill feed (CMessageKill::vf1, 0x1d3c00(msg, &x, &y)): draws "killer [weapon] victim" at (x + 8, y + 0x20) with the names at
// player +0x8c ("Player1"...), then moves y down for the next message. Online it starts at half the screen height instead, so it
// does not cover the name/kills list at the top left.
void O_001d3c00(R5900 *c);
void F_001d3c00(R5900 *c) {
    if (g_role == NONE || !net_match_active()) {
        O_001d3c00(c);
        return;
    }
    const u32 py = arg(c, 2);
    const s32 shift = (s32)rd32(0x4cb3d0) / 2 - 0x20;
    wr32(py, rd32(py) + shift);
    O_001d3c00(c);
    wr32(py, rd32(py) - shift);
}
// The game's own player names (player +0x8c, 16 bytes, used by the kill feed) become the online names, on host and client.
static void writeNames() {
    u32 world = rd32(0x4ccf8c);
    if (!world)
        return;
    for (int p = 0; p < 4; p++) {
        if (g_names[p].empty())
            continue;
        u32 a = world + 0x372d8 + p * 0x1994 + 0x8c;
        char cur[NAME_LEN];
        for (int i = 0; i < NAME_LEN; i++)
            cur[i] = (char)rd8(a + i);
        char want[NAME_LEN];
        putName(want, g_names[p]);
        if (memcmp(cur, want, NAME_LEN))
            for (int i = 0; i < NAME_LEN; i++)
                wr8(a + i, (u8)want[i]);
    }
}

void net_record_pad(int p, u16 btn, const u8 stick[4]) {
    if (g_role != HOST || p < 0 || p >= 4)
        return;
    g_padsOut.btn[p] = btn;
    memcpy(g_padsOut.stick[p], stick, 4);
}
void net_host_pad(int p, u16 *btn, u8 stick[4]) {
    if (g_role != CLIENT || p < 0 || p >= 4)
        return;
    std::lock_guard<std::mutex> lk(g_mx);
    if (g_padsIn.magic != MAGIC_PADS)
        return;
    *btn = g_padsIn.btn[p];
    memcpy(stick, g_padsIn.stick[p], 4);
    static const bool trace = getenv("RK_NETTRACE") != nullptr;
    static u16 last[4];
    if (trace && *btn != last[p]) {
        last[p] = *btn;
        rt_log("[net] %d: host's player %d presses %04x\n", g_vblankCount, p + 1, *btn);
    }
}

// Test aid: RK_TELEPORT=<vblank>:<slot>:<n>[,...] puts car <slot> on pickup n (the n-th CPickUpItem in memory; object base = vtable
// word - 0xc, position at +0, as for vehicles). Not on a client (its cars come from the host).
static void testTeleport() {
    static std::vector<std::array<int, 3>> list = [] {
        std::vector<std::array<int, 3>> l;
        for (const char *p = getenv("RK_TELEPORT"); p && *p;) {
            int v, s, n;
            if (sscanf(p, "%d:%d:%d", &v, &s, &n) == 3)
                l.push_back({v, s, n});
            else if (sscanf(p, "%d:%d:c%d", &v, &s, &n) == 3)
                l.push_back({v, s, 1000 + n}); // next to car n (12 units along x)
            else if (sscanf(p, "%d:%d:f%d", &v, &s, &n) == 3)
                l.push_back({v, s, 2000 + n}); // in front of car n (its rotation row RK_TELEROW)
            p = strchr(p, ',');
            if (p)
                p++;
        }
        return l;
    }();
    if (list.empty() || g_role == CLIENT)
        return;
    for (auto &t : list) {
        if (t[0] != g_vblankCount)
            continue;
        int k = 0;
        u32 obj = 0;
        u32 car = 0x43f95c + t[1] * 0x2cc0, m = rd32(car + 0x44);
        if (t[2] >= 2000) { // 25 units ahead of car n, along the way it moved since the first such entry
            u32 o = 0x43f95c + (t[2] - 2000) * 0x2cc0;
            float pos[3];
            for (int k = 0; k < 3; k++) {
                u32 w = rd32(o + k * 4);
                memcpy(&pos[k], &w, 4);
            }
            static float start[3], dir[3];
            static bool haveStart = false, haveDir = false;
            if (!haveStart) {
                memcpy(start, pos, sizeof pos);
                haveStart = true;
                rt_log("[test] car %d at %.1f %.1f %.1f\n", t[2] - 2000, pos[0], pos[1], pos[2]);
                continue;
            }
            if (!haveDir) {
                float dx = pos[0] - start[0], dz = pos[2] - start[2], l = sqrtf(dx * dx + dz * dz);
                if (l < 1) {
                    rt_log("[test] car %d has not moved\n", t[2] - 2000);
                    continue;
                }
                dir[0] = dx / l;
                dir[1] = 0;
                dir[2] = dz / l;
                haveDir = true;
            }
            for (int k = 0; k < 3; k++) {
                float f = pos[k] + 25 * dir[k] + (k == 1 ? 1.5f : 0);
                u32 w;
                memcpy(&w, &f, 4);
                wr32(car + k * 4, w);
                if (m)
                    wr32(m + k * 4, w);
            }
            rt_log("[test] car %d moved in front of car %d (direction %.2f %.2f)\n", t[1], t[2] - 2000, dir[0], dir[2]);
            continue;
        }
        if (t[2] >= 1000) {
            u32 o = 0x43f95c + (t[2] - 1000) * 0x2cc0;
            float x;
            u32 w = rd32(o);
            memcpy(&x, &w, 4);
            x += 12;
            memcpy(&w, &x, 4);
            wr32(car, w);
            wr32(car + 4, rd32(o + 4));
            wr32(car + 8, rd32(o + 8));
            if (m) {
                wr32(m, w);
                wr32(m + 4, rd32(o + 4));
                wr32(m + 8, rd32(o + 8));
            }
            rt_log("[test] car %d moved next to car %d\n", t[1], t[2] - 1000);
            continue;
        }
        for (u32 a = 0xec0000; a < 0xed0000 && !obj; a += 4)
            if (rd32(a) == 0x497e40 && k++ == t[2])
                obj = a - 0xc;
        if (!obj) {
            rt_log("[test] pickup %d not found\n", t[2]);
            continue;
        }
        u32 x = rd32(obj), y = rd32(obj + 4), z = rd32(obj + 8);
        wr32(car, x);
        wr32(car + 4, y);
        wr32(car + 8, z);
        if (m) {
            wr32(m, x);
            wr32(m + 4, y);
            wr32(m + 8, z);
        }
        rt_log("[test] car %d moved onto pickup %d (type %u) at %08x\n", t[1], t[2], rd32(obj + 0xd0), obj);
    }
}

// Called at every VBLANK (hw.cpp), on the game thread.
void net_vblank() {
    testTeleport();
    static bool init = [] {
        // otherwise off until Multiplayer -> Online
        if (const char *e = getenv("RK_NET")) {
            g_fixed = true;
            start(e);
        }
        return true;
    }();
    (void)init;
    if (g_role == NONE)
        return;
    if (net_match_active())
        writeNames();
    if (g_havePeer && !net_match_active() && g_vblankCount % 6 == 0)
        sendLobby(); // the multiplayer screens, live
    { // weapon instances: located when a match comes up, and again now and then (they are made when the match loads)
        static bool was = false;
        bool act = net_match_active();
        if (act && (!was || g_vblankCount % KEYFRAME == 0)) {
            size_t n = g_inst.size();
            findWeaponInstances();
            if (g_inst.size() != n)
                rt_log("[net] %zu weapon instances kept local\n", g_inst.size());
        }
        was = act;
    }
    if (g_role == CLIENT) {
        // looking for the code
        if (!g_havePeer) {
            if (g_vblankCount % 30 == 0)
                sendQuery();
            return;
        }
        static int hello = 0; // tell the host where to send, once a second
        if (hello++ % 60 == 0)
            sendAll("hi", 2);
        if (net_match_active())
            clientApply();
        else {
            std::lock_guard<std::mutex> lk(g_mx);
            g_inbox.clear();
        }
    } else {
        if (!net_match_active()) { // PCs that went quiet (left, closed the game) make room for others
            std::lock_guard<std::mutex> lk(g_mx);
            bool any = false;
            for (int i = 0; i < MAX_PEERS; i++) {
                Peer &pr = g_peers[i];
                if (pr.used && g_vblankCount - pr.heardAt > PEER_TIMEOUT && pr.slot < 0) {
                    rt_log("[net] PC %d left\n", i + 1);
                    pr = Peer();
                }
                any |= pr.used;
            }
            g_havePeer = any;
        }
        if (g_havePeer && g_vblankCount % 30 == 0)
            sendAll(&MAGIC_HELLO, 4);
        if (g_setupUntil >= g_vblankCount && g_vblankCount % 10 == 0) { // the match setup, repeated (UDP may lose one)
            std::vector<std::pair<sockaddr_in, Setup>> to;
            {
                std::lock_guard<std::mutex> lk(g_mx);
                for (auto &pr : g_peers)
                    if (pr.used && pr.slot >= 0 && pr.setup.magic == MAGIC_SETUP)
                        to.push_back({pr.addr, pr.setup});
            }
            for (auto &[addr, s] : to)
                sendto(g_sock, (const char *)&s, sizeof s, 0, (const sockaddr *)&addr, sizeof addr);
        }
        if (net_match_active()) {
            hostSend();
            g_padsOut.frame = (u32)g_vblankCount;
            sendAll(&g_padsOut, sizeof g_padsOut);
        }
    }
    if (g_vblankCount % 300 == 0 && net_match_active()) { // scoreboard: Kills is the float at player +0x14a8 (docs/16)
        float k[4];
        for (int p = 0; p < 4; p++) {
            u32 w = rd32(PLAYER0 + p * PLAYER_SIZE + 0x14a8);
            memcpy(&k[p], &w, 4);
        }
        rt_log("[net] %d kills %g %g %g %g\n", g_vblankCount, k[0], k[1], k[2], k[3]);
    }
    if (g_vblankCount % 600 == 0 && g_stats.packets)
        rt_log("[net] %s: %llu packets, %llu KB, %llu words%s\n", g_role == HOST ? "sent" : "applied",
               (unsigned long long)g_stats.packets, (unsigned long long)(g_stats.bytes >> 10),
               (unsigned long long)g_stats.words, g_role == HOST ? "" : "");
}
