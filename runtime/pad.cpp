// Pads (libpad + libmtap): a multitap in port 1 with up to four DualShock 2s, one per player.
// Player 1 is the keyboard plus the first gamepad found; each further gamepad (XInput or PS5, dualsense.cpp) gets the next free player
// and keeps it until it is unplugged. Keyboard and gamepads only count while the game window is in front; RK_INPUT scripts always do.
//   dpad = arrows   left stick: A/D left/right, mouse up/down   right stick: mouse left/right, W/S up/down
//   Cross X  Circle E  Square Z  Triangle C   L1 Shift  R1 left click  L2 Q  R2 right click  L3 middle click  R3 V   Start Enter  Select Backspace
// Test switches: RK_INPUT / RK_INPUT2..4 = scripts for players 1-4, RK_PADS=n = players 1..n count as plugged in.
#include "rt.h"
#include "dualsense.h"
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <xinput.h>
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#define HLE(addr) void F_##addr(R5900 *c)
#define A(n) arg(c, n)

enum : u16 {
    SELECT = 1,
    L3 = 2,
    R3 = 4,
    START = 8,
    UP = 0x10,
    RIGHT = 0x20,
    DOWN = 0x40,
    LEFT = 0x80,
    L2 = 0x100,
    R2 = 0x200,
    L1 = 0x400,
    R1 = 0x800,
    TRI = 0x1000,
    CIRC = 0x2000,
    CROSS = 0x4000,
    SQUARE = 0x8000
};
// pressed = 1; RX RY LX LY, 0 = left/up
struct PadState {
    u16 btn = 0;
    u8 stick[4] = {0x80, 0x80, 0x80, 0x80};
};
enum { PLAYERS = 4 };
extern int g_vblankCount;
int net_client_slot(); // net.cpp
bool net_remote_pad(int p, u16 *btn, u8 stick[4]);
void net_send_pad(u16 btn, const u8 stick[4]);
bool net_remote_plugged(int p);
void net_host_pad(int p, u16 *btn, u8 stick[4]);
void net_record_pad(int p, u16 btn, const u8 stick[4]);

// --------------------------------------------------------------- devices
// A device id is kind * 4 + index: XInput users 0-3 are 0-3, PS5 controllers 0-3 are 4-7.
enum { DEV_X = 0, DEV_DS = 4, DEVS = 8 };
static PadState g_dev[DEVS];
static bool g_devOn[DEVS];
static int g_owner[PLAYERS] = {-1, -1, -1, -1}; // device of each player, -1 = none

// XInput is loaded at run time, so it stays optional
static DWORD(WINAPI *xGet)(DWORD, XINPUT_STATE *);
static DWORD(WINAPI *xSet)(DWORD, XINPUT_VIBRATION *);

static u8 axis(int v, bool invert) { // -32768..32767 -> 0..255
    int r = (v + 32768) >> 8;
    return (u8)(invert ? 255 - r : r);
}
static void readXInput() {
    static bool loaded = false;
    static ULONGLONG nextScan = 0;
    if (!loaded) {
        loaded = true;
        HMODULE m = LoadLibraryA("xinput1_4.dll");
        if (!m)
            m = LoadLibraryA("xinput9_1_0.dll");
        if (m) {
            xGet = (decltype(xGet))(void *)GetProcAddress(m, "XInputGetState");
            xSet = (decltype(xSet))(void *)GetProcAddress(m, "XInputSetState");
        } else
            rt_log("[pad] XInput not available\n");
    }
    if (!xGet)
        return;
    ULONGLONG now = GetTickCount64();
    bool scan = now >= nextScan; // probing empty users is slow: every 2 s
    if (scan)
        nextScan = now + 2000;
    for (int u = 0; u < 4; u++) {
        bool &on = g_devOn[DEV_X + u];
        if (!on && !scan)
            continue;
        XINPUT_STATE st = {};
        bool ok = xGet(u, &st) == ERROR_SUCCESS;
        if (ok != on)
            rt_log("[pad] XInput controller %d %s\n", u, ok ? "connected" : "disconnected");
        on = ok;
        PadState &s = g_dev[DEV_X + u];
        s = PadState();
        if (!ok)
            continue;
        const XINPUT_GAMEPAD &g = st.Gamepad;
        static const struct {
            WORD x;
            u16 bit;
        } map[] = {
            {XINPUT_GAMEPAD_A, CROSS},        {XINPUT_GAMEPAD_B, CIRC},           {XINPUT_GAMEPAD_X, SQUARE},
            {XINPUT_GAMEPAD_Y, TRI},          {XINPUT_GAMEPAD_LEFT_SHOULDER, L1}, {XINPUT_GAMEPAD_RIGHT_SHOULDER, R1},
            {XINPUT_GAMEPAD_LEFT_THUMB, L3},  {XINPUT_GAMEPAD_RIGHT_THUMB, R3},   {XINPUT_GAMEPAD_BACK, SELECT},
            {XINPUT_GAMEPAD_START, START},    {XINPUT_GAMEPAD_DPAD_UP, UP},       {XINPUT_GAMEPAD_DPAD_DOWN, DOWN},
            {XINPUT_GAMEPAD_DPAD_LEFT, LEFT}, {XINPUT_GAMEPAD_DPAD_RIGHT, RIGHT}};
        for (auto &m : map)
            if (g.wButtons & m.x)
                s.btn |= m.bit;
        if (g.bLeftTrigger > 40)
            s.btn |= L2;
        if (g.bRightTrigger > 40)
            s.btn |= R2;
        s.stick[0] = axis(g.sThumbRX, false);
        s.stick[1] = axis(g.sThumbRY, true); // the game applies its own dead zone
        s.stick[2] = axis(g.sThumbLX, false);
        s.stick[3] = axis(g.sThumbLY, true);
    }
}
static void readDualSense() {
    for (int i = 0; i < DUALSENSE_MAX; i++) {
        DualSense ds;
        bool ok = dualsense_read(i, ds);
        g_devOn[DEV_DS + i] = ok;
        PadState &s = g_dev[DEV_DS + i];
        s = PadState();
        if (!ok)
            continue;
        static const u16 hat[16] = {UP,          UP | RIGHT, RIGHT,    RIGHT | DOWN, DOWN,
                                    DOWN | LEFT, LEFT,       LEFT | UP}; // same buttons and stick ranges as the PS2 pad
        static const u16 face[4] = {SQUARE, CROSS, CIRC, TRI}, more[8] = {L1, R1, L2, R2, SELECT, START, L3, R3};
        s.btn |= hat[ds.hat & 15];
        for (int k = 0; k < 4; k++)
            if (ds.face >> k & 1)
                s.btn |= face[k];
        for (int k = 0; k < 8; k++)
            if (ds.more >> k & 1)
                s.btn |= more[k];
        if (ds.touch)
            s.btn |= SELECT;
        s.stick[0] = ds.rx;
        s.stick[1] = ds.ry;
        s.stick[2] = ds.lx;
        s.stick[3] = ds.ly;
    }
}
// Unplugged devices free their player; new ones take the lowest free player.
static void assignPlayers() {
    for (int p = 0; p < PLAYERS; p++)
        if (g_owner[p] >= 0 && !g_devOn[g_owner[p]]) {
            rt_log("[pad] player %d: controller unplugged\n", p + 1);
            g_owner[p] = -1;
        }
    for (int d = 0; d < DEVS; d++) {
        if (!g_devOn[d] || std::find(g_owner, g_owner + PLAYERS, d) != g_owner + PLAYERS)
            continue;
        for (int p = 0; p < PLAYERS; p++)
            if (g_owner[p] < 0) {
                g_owner[p] = d;
                rt_log("[pad] player %d: %s controller %d\n", p + 1, d < DEV_DS ? "XInput" : "PS5", d & 3);
                break;
            }
    }
}

// --------------------------------------------------------------- scripted input for unattended tests
// RK_INPUT="600-606:start,900-904:cross,1000-1100:lx-" (VBLANK ranges; sticks: lx- lx+ ly- ly+ rx- rx+ ry- ry+, '-' = left/up)
// RK_INPUT2, RK_INPUT3, RK_INPUT4: the same for players 2-4.
struct Script {
    int from, to;
    u16 btn;
    int axis;
    u8 val;
};
static std::vector<Script> g_script[PLAYERS];
static bool g_scripted[PLAYERS];
static void parseScripts() {
    static const struct {
        const char *n;
        u16 bit;
    } names[] = {{"select", SELECT}, {"l3", L3},       {"r3", R3},       {"start", START},
                 {"up", UP},         {"right", RIGHT}, {"down", DOWN},   {"left", LEFT},
                 {"l2", L2},         {"r2", R2},       {"l1", L1},       {"r1", R1},
                 {"triangle", TRI},  {"circle", CIRC}, {"cross", CROSS}, {"square", SQUARE}};
    static const char *axes[] = {"rx", "ry", "lx", "ly"};
    for (int pl = 0; pl < PLAYERS; pl++) {
        char var[16];
        snprintf(var, sizeof var, pl ? "RK_INPUT%d" : "RK_INPUT", pl + 1);
        const char *env = getenv(var);
        if (!env)
            continue;
        g_scripted[pl] = true;
        std::string all = env;
        for (size_t p = 0; p < all.size();) {
            size_t q = all.find(',', p);
            if (q == std::string::npos)
                q = all.size();
            std::string item = all.substr(p, q - p);
            p = q + 1;
            Script e{0, 0, 0, -1, 0};
            char nm[32] = {};
            bool ok = false;
            if (sscanf(item.c_str(), "%d-%d:%31s", &e.from, &e.to, nm) == 3) {
                for (auto &n : names)
                    if (!strcmp(n.n, nm)) {
                        e.btn = n.bit;
                        ok = true;
                    }
                for (int k = 0; k < 4; k++)
                    if (strlen(nm) == 3 && !strncmp(nm, axes[k], 2)) {
                        e.axis = k;
                        e.val = nm[2] == '-' ? 0 : 255;
                        ok = true;
                    }
            }
            if (ok)
                g_script[pl].push_back(e);
            else
                rt_log("[pad] bad %s item \"%s\"\n", var, item.c_str());
        }
        rt_log("[pad] player %d scripted input: %zu entries\n", pl + 1, g_script[pl].size());
    }
}
static void applyScript(int pl, PadState &s) {
    for (auto &e : g_script[pl])
        if (g_vblankCount >= e.from && g_vblankCount <= e.to) {
            s.btn |= e.btn;
            if (e.axis >= 0)
                s.stick[e.axis] = e.val;
        }
}
static u16 scriptButtons(int pl) {
    PadState s;
    applyScript(pl, s);
    return s.btn;
}
static u16 g_padAll[4], g_padNoKeys[4]; // per slot, for pad_buttons*() below
bool window_text_entry_on();

float window_mouse_full();
static bool windowFocused() {
    static const bool script = getenv("RK_INPUT") != nullptr; // scripted tests ignore the real controls
    if (script)
        return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

// --------------------------------------------------------------- per-frame update
static PadState g_player[PLAYERS];
static bool g_plugged[PLAYERS];
static void silenceAll() { // no rumble in the background
    static ULONGLONG next = 0;
    ULONGLONG now = GetTickCount64();
    if (now < next)
        return;
    next = now + 500;
    for (int i = 0; i < DUALSENSE_MAX; i++)
        dualsense_rumble(i, 0, 0);
    if (xSet)
        for (int u = 0; u < 4; u++)
            if (g_devOn[DEV_X + u]) {
                XINPUT_VIBRATION v = {};
                xSet(u, &v);
            }
}
static void update() { // once per VBLANK, however many players read
    static int last = -1;
    if (last == g_vblankCount)
        return;
    last = g_vblankCount;
    static int forced = -1;
    if (forced < 0) {
        parseScripts();
        forced = getenv("RK_PADS") ? std::clamp(atoi(getenv("RK_PADS")), 1, (int)PLAYERS) : 1;
    }
    readXInput();
    readDualSense();
    assignPlayers();
    static const bool trace =
        getenv("RK_PADTRACE") != nullptr; // test aid: the game's controller table (ps2cont.cpp, 0x394c30), on change
    if (trace) {
        static u32 seen[PLAYERS][3];
        for (int p = 0; p < PLAYERS; p++) {
            u32 r = 0x394c30 + p * 0x1e8, now[3] = {rd32(r), rd32(r + 0x1e0), rd32(r + 0x1e4)};
            if (memcmp(now, seen[p], sizeof now)) {
                memcpy(seen[p], now, sizeof now);
                rt_log("[pad] %d: game controller %d state %u port %d slot %d\n", g_vblankCount, p, now[0], (s32)now[1],
                       (s32)now[2]);
            }
        }
    }
    bool focused = windowFocused();
    if (!focused)
        silenceAll();
    // Online (net.cpp): on a client in a match, this PC's player 1 controls (keyboard + first pad) drive the client's own player slot;
    // on the host, a slot played from a client takes that client's controller instead of anything here.
    int local = net_client_slot(); // -1 unless client in a match
    for (int p = 0; p < PLAYERS; p++) {
        PadState &s = g_player[p];
        s = PadState();
        int src = local < 0    ? p
                  : p == local ? 0
                  : p == 0     ? -1
                               : p; // client: slot `local` <- player 1 controls; slot 0 gets nothing
        if (focused && src >= 0 && g_owner[src] >= 0)
            s = g_dev[g_owner[src]];
        g_padNoKeys[p] = s.btn | (src >= 0 ? scriptButtons(src) : 0);
        if (src == 0 && focused) {
            auto down = [](int vk) {
                return (GetAsyncKeyState(vk) & 0x8000) != 0;
            };
            static const struct {
                int vk;
                u16 bit;
            } keys[] = {{VK_BACK, SELECT}, {VK_RETURN, START}, {VK_UP, UP},      {VK_RIGHT, RIGHT},
                        {VK_DOWN, DOWN},   {VK_LEFT, LEFT},    {'Q', L2},        {VK_RBUTTON, R2},
                        {VK_SHIFT, L1},    {VK_LBUTTON, R1},   {VK_MBUTTON, L3}, {'V', R3},
                        {'C', TRI},        {'E', CIRC},        {'X', CROSS},     {'Z', SQUARE}};
            for (auto &k : keys)
                if (down(k.vk))
                    s.btn |= k.bit;
            auto keyAxis = [&](int neg, int pos, int k) {
                bool n = down(neg), q = down(pos);
                if (n != q)
                    s.stick[k] = n ? 0 : 255;
            };
            // left stick: mouse movement, as speed: the average of the last 3 frames, MOUSE_FULL counts a frame = full tilt
            int dx, dy;
            void window_mouse_take(int &, int &);
            window_mouse_take(dx, dy);
            static int hx[3], hy[3], hi = 0;
            hx[hi] = dx;
            hy[hi] = dy;
            hi = (hi + 1) % 3;
            const float full = window_mouse_full();
            float ax = (hx[0] + hx[1] + hx[2]) / 3.0f, ay = (hy[0] + hy[1] + hy[2]) / 3.0f;
            if (ax || ay) {
                s.stick[0] = (u8)std::clamp(128.0f + ax * 127.0f / full, 0.0f, 255.0f); // mouse left/right: right stick
                s.stick[3] = (u8)std::clamp(128.0f + ay * 127.0f / full, 0.0f, 255.0f); // mouse up/down: left stick
            }
            keyAxis('W', 'S', 1); // right stick up/down: W forward, S back
            keyAxis('A', 'D', 2); // left stick left/right
        }
        if (src >= 0)
            applyScript(src, s); // test scripts follow the controls they stand for
        bool remote = net_remote_pad(p, &s.btn, s.stick); // host: this slot is played on a client
        if (p == local)
            net_send_pad(s.btn, s.stick); // client: send our own slot to the host
        else if (local >= 0)
            net_host_pad(p, &s.btn, s.stick); // client: the other slots press what they pressed on the host
        net_record_pad(p, s.btn, s.stick); // host: every slot's controls go to the clients
        bool plugged = p < forced || g_owner[p] >= 0 || g_scripted[p] || remote ||
                       net_remote_plugged(p); // player 1 is always plugged in (keyboard)
        if (plugged != g_plugged[p])
            rt_log("[pad] port 1-%c %s\n", 'A' + p, plugged ? "plugged in" : "empty");
        g_plugged[p] = plugged;
        g_padAll[p] = s.btn;
        if (window_text_entry_on())
            s = PadState(); // typing an address (net.cpp): the game sees nothing pressed
    }
}
// as the game saw them (before text entry blanked them)
u16 pad_buttons(int p) {
    return p >= 0 && p < PLAYERS ? g_padAll[p] : 0;
}
// controllers and test scripts only
u16 pad_buttons_no_keyboard(int p) {
    return p >= 0 && p < PLAYERS ? g_padNoKeys[p] : 0;
}

// Test aid: RK_GARAGE=<vblank> puts the player's car in the garage trigger box once (as CGarage does when leaving: FUN_00239b08).
static void testGarage() {
    static int at = getenv("RK_GARAGE") ? atoi(getenv("RK_GARAGE")) : -1;
    static int trace = getenv("RK_CARTRACE") ? atoi(getenv("RK_CARTRACE")) : -1,
               last = 0; // test aid: log the car position from this VBLANK on
    if (trace >= 0 && g_vblankCount >= trace && g_vblankCount >= last + 15) {
        last = g_vblankCount;
        u32 gm = rd32(0x4ccf8c), cr = gm ? rd32(gm + 0x38524) : 0;
        float p[3];
        if (cr) {
            for (int k = 0; k < 3; k++) {
                u32 w = rd32(cr + k * 4);
                memcpy(&p[k], &w, 4);
            }
            rt_log("[car] %d %.3f %.3f %.3f\n", g_vblankCount, p[0], p[1], p[2]);
        }
    }
    if (at < 0 || g_vblankCount < at)
        return;
    u32 garage = rd32(0x4cb9a0), game = rd32(0x4ccf8c), box = garage ? rd32(garage) : 0,
        car = game ? rd32(game + 0x38524) : 0;
    if (!box || !car)
        return;
    at = -1;
    u32 x = rd32(box), y = rd32(car + 4), z = rd32(box + 8), m = rd32(car + 0x44);
    wr32(car, x);
    wr32(car + 4, y);
    wr32(car + 8, z);
    if (m) {
        wr32(m, x);
        wr32(m + 4, y);
        wr32(m + 8, z);
    }
    u32 mission = rd32(0x4cc208); // +0x88: mission in progress, which hides "Save Game"
    rt_log("[test] car moved to the garage box; mission %d cleared\n", mission ? (int)rd32(mission + 0x88) : 0);
    if (mission)
        wr32(mission + 0x88, 0);
}

// --------------------------------------------------------------- libpad / libmtap
// Port 0 has a multitap (4 slots, one per player); port 1 is empty.
static int player(u32 port, u32 slot) {
    return port == 0 && slot < PLAYERS ? (int)slot : -1;
}
static bool plugged(u32 port, u32 slot) {
    update();
    int p = player(port, slot);
    return p >= 0 && g_plugged[p];
}

HLE(00315140) {
    rt_log("[pad] scePadInit\n");
    ret(c, 1);
}
// scePadEnd
HLE(00315320) {
    ret(c, 1);
}
HLE(003153a0) {
    rt_log("[pad] PortOpen(%d,%d)\n", A(0), A(1));
    ret(c, 1);
}
// scePadPortClose
HLE(00315588) {
    ret(c, 1);
}
HLE(003156f0) { // scePadRead(port, slot, u8 rdata[32])
    u32 p = A(2);
    for (int k = 0; k < 32; k++)
        wr8(p + k, 0);
    if (!plugged(A(0), A(1))) {
        ret(c, 0);
        return;
    }
    if (A(1) == 0)
        testGarage();
    const PadState &s = g_player[player(A(0), A(1))];
    u16 b = (u16)~s.btn; // active low
    wr8(p + 1, 0x73);
    wr8(p + 2, b & 0xff);
    wr8(p + 3, b >> 8);
    for (int k = 0; k < 4; k++)
        wr8(p + 4 + k, s.stick[k]); // the game never enables pressure mode: bytes 8+ stay 0
    ret(c, 32);
}
// scePadGetState: stable / disconnected
HLE(00315770) {
    ret(c, plugged(A(0), A(1)) ? 6 : 0);
}
// scePadInfoAct(port, slot, -1 -> count)
HLE(00315910) {
    ret(c, A(2) == 0xffffffffu ? 2 : 0);
}
HLE(00315b50) { // scePadInfoMode(port, slot, term, offs)
    switch ((s32)A(2)) {
        case 1:
            ret(c, 7);
            return; /* CURID: DualShock */
        case 2:
            ret(c, 0);
            return;
        case 3:
            ret(c, 1);
            return;
        case 4:
            ret(c, (s32)A(3) == -1 ? 2 : ((s32)A(3) == 0 ? 4 : 7));
            return;
    }
    ret(c, 0);
}
// scePadSetMainMode
HLE(00315c88) {
    ret(c, 1);
}
HLE(00315d40) { // scePadSetActDirect(port, slot, u8 data[6]): [0] small motor on/off, [1] big motor 0-255
    int pl = player(A(0), A(1));
    if (pl >= 0) {
        u8 small = rd8(A(2)), big = rd8(A(2) + 1);
        static int n = 0;
        if (n++ < 5)
            rt_log("[pad] player %d rumble small=%u big=%u\n", pl + 1, small, big);
        int d = g_owner[pl];
        if (d >= DEV_DS) {
            if (windowFocused())
                dualsense_rumble(d - DEV_DS, small ? 255 : 0, big);
        } else if (d >= 0 && xSet && windowFocused()) {
            XINPUT_VIBRATION v = {(WORD)(big * 257), (WORD)(small ? 0xffff : 0)};
            xSet(d, &v);
        }
    }
    ret(c, 1);
}
// scePadSetActAlign
HLE(00315e00) {
    ret(c, 1);
}
// scePadGetSlotMax: the multitap has 4 slots
HLE(00316288) {
    ret(c, A(0) == 0 ? PLAYERS : 1);
}
// sceMtapInit
HLE(003197a0) {
    ret(c, 1);
}
// sceMtapPortOpen: multitap in port 0 only
HLE(00319a20) {
    ret(c, A(0) == 0 ? 1 : 0);
}
// sceMtapPortClose
HLE(00319a90) {
    ret(c, 1);
}
