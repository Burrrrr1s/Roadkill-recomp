// High-level replacements (addresses listed in overrides.txt): Sony library entry points (CD and file I/O on the disc image,
// IOP modules; the steering wheel is a stub), and game functions this port changes: the menus (Options rows, Quit/Exit Game),
// saving from the pause menu. Elsewhere: sound spu.cpp, movies mpeg.cpp, saves savefile.cpp, online net.cpp, languages lang.cpp.
#include "rt.h"
#include <map>
#include <ctime>
#include <vector>
#include <algorithm>

#define HLE(addr) void F_##addr(R5900 *c)
#define A(n) arg(c, n)
// args beyond t3 (EABI)
static u32 stackArg(R5900 *c, int n) {
    return rd32(c->r[29].w[0] + n * 4);
}
template <class... T> static void logN(int &n, int max, const char *f, T... a) {
    if (n++ < max)
        rt_log(f, a...);
}

static void toGuest(u32 dst, const u8 *src, u32 n) {
    if (dst < RAM_SIZE && dst + n <= RAM_SIZE)
        memcpy(g_ram + dst, src, n);
    else
        for (u32 k = 0; k < n; k++)
            wr8(dst + k, src[k]);
}
static void bcdClock(u32 p) {
    time_t t = time(nullptr);
    tm lt = *localtime(&t);
    // sync mode: every PC reads the same clock
    if (rt_sync()) {
        lt = tm();
        lt.tm_year = 103;
        lt.tm_mon = 5;
        lt.tm_mday = 1;
        lt.tm_hour = 12;
    }
    auto bcd = [](int v) {
        return (u8)(((v / 10) << 4) | (v % 10));
    };
    wr8(p + 0, 0);
    wr8(p + 1, bcd(lt.tm_sec));
    wr8(p + 2, bcd(lt.tm_min));
    wr8(p + 3, bcd(lt.tm_hour));
    wr8(p + 4, 0);
    wr8(p + 5, bcd(lt.tm_mday));
    wr8(p + 6, bcd(lt.tm_mon + 1));
    wr8(p + 7, bcd(lt.tm_year % 100));
}

// =============================================================== libcdvd
int lang_current(); // lang.cpp: 0 English, 1 French, 2 Spanish, 3 Italian
// The Europe disc has each movie again under VIDEO\FR, VIDEO\ES and VIDEO\IT: in those languages, that copy plays when the disc
// has it (\VIDEO\1\M1.PSS -> \VIDEO\FR\1\M1.PSS).
HLE(003169b0) { // sceCdSearchFile(sceCdlFILE *fp, const char *name)
    std::string n = guest_str(A(1));
    u32 lsn, size;
    bool ok = false;
    static const char *const langDir[] = {nullptr, "FR", "ES", "IT"};
    const int lang = lang_current();
    if (lang > 0 && lang < 4 && n.size() > 7 && !_strnicmp(n.c_str(), "\\VIDEO\\", 7)) {
        std::string local = "\\VIDEO\\" + std::string(langDir[lang]) + n.substr(6);
        if ((ok = iso_find(local, lsn, size)))
            n = local;
    }
    if (!ok)
        ok = iso_find(n, lsn, size);
    rt_log("[cd] SearchFile(\"%s\") -> %s lsn=%u size=%u\n", n.c_str(), ok ? "ok" : "NOT FOUND", ok ? lsn : 0,
           ok ? size : 0);
    if (ok) {
        wr32(A(0), lsn);
        wr32(A(0) + 4, size);
    }
    ret(c, ok ? 1 : 0);
}
// sceCdSync: complete
HLE(00316eb8) {
    ret(c, 0);
}
HLE(00317138) {
    rt_log("[cd] sceCdInit(%d)\n", A(0));
    ret(c, 1);
}
// sceCdDiskReady: SCECdComplete
HLE(00317418) {
    ret(c, 2);
}
// sceCdMmode
HLE(00317610) {
    ret(c, 1);
}
HLE(003176d8) { // sceCdRead(lsn, sectors, buf, mode)
    static int n = 0;
    static u8 buf[2048 * 64];
    u32 lsn = A(0), cnt = A(1), dst = A(2);
    logN(n, 20, "[cd] Read lsn=%u n=%u -> %08x\n", lsn, cnt, dst);
    for (u32 done = 0; done < cnt;) {
        u32 k = std::min<u32>(cnt - done, 64);
        if (!iso_read(lsn + done, k, buf))
            rt_fatal(c, "ISO read failed lsn=%u", lsn + done);
        toGuest(dst + done * 2048, buf, k * 2048);
        done += k;
    }
    ret(c, 1);
}
// sceCdGetDiskType: SCECdPS2DVD
HLE(003178b8) {
    ret(c, 0x14);
}
// sceCdGetError: none
HLE(00317950) {
    ret(c, 0);
}
// sceCdReadClock
HLE(003179e8) {
    bcdClock(A(0));
    ret(c, 1);
}
static u32 g_stPos;
// sceCdStInit
HLE(00317ae0) {
    ret(c, 1);
}
HLE(00317b10) {
    g_stPos = A(0);
    rt_log("[cd] StStart lsn=%u\n", g_stPos);
    ret(c, 1);
}
// sceCdStStop
HLE(00317ba8) {
    ret(c, 1);
}
HLE(00317be0) { // sceCdStRead(sectors, buf, mode, err*)
    static u8 buf[2048 * 64];
    u32 cnt = std::min<u32>(A(0), 64);
    if (!iso_read(g_stPos, cnt, buf))
        cnt = 0;
    toGuest(A(1), buf, cnt * 2048);
    g_stPos += cnt;
    if (A(3))
        wr32(A(3), 0);
    ret(c, cnt);
}

// =============================================================== SIF / IOP
HLE(0033dbd0) {} // sceSifInitRpc
HLE(0033e240) { // sceSifBindRpc(client, rpc_id, mode)
    rt_log("[sif] BindRpc(client=%08x, id=0x%x)\n", A(0), A(1));
    wr32(A(0) + 0x24, 0x00001000); // client->server != 0: bound
    ret(c, 0);
}
HLE(0033e410) { // sceSifCallRpc(client, fno, mode, send, ssize, recv, rsize, endfunc, endparam)
    static std::map<u32, int> n;
    u32 recv = A(5), rsize = A(6);
    if (n[A(0)]++ < 5)
        rt_log("[sif] CallRpc(client=%08x, fno=%d, ssize=%u, rsize=%u) (stub)\n", A(0), A(1), A(4), rsize);
    if (recv && rsize && rsize < 0x10000)
        for (u32 k = 0; k < rsize; k++)
            wr8(recv + k, 0);
    ret(c, 0);
}
// sceSifDmaStat: finished
HLE(0033b800) {
    ret(c, -1);
}
void iop_dma_in(u32 dst, u32 src, u32 n); // spu.cpp
HLE(0033b820) { // sceSifSetDma({src, dst, size, attr} *, count): copy now
    for (u32 k = 0; k < A(1); k++) {
        u32 p = A(0) + k * 16;
        iop_dma_in(rd32(p + 4), rd32(p), rd32(p + 8));
    }
    ret(c, 1);
}
HLE(0033f3f0) {} // sceFsReset
static u32 g_iopHeap = 0x00100000;
static std::map<u32, bool> g_iopBlocks; // address -> in use; the heap end moves back over freed blocks
// sceSifInitIopHeap
HLE(003421c8) {
    ret(c, 0);
}
// sceSifAllocIopHeap
HLE(00342250) {
    u32 p = g_iopHeap;
    g_iopBlocks[p] = true;
    g_iopHeap += (A(0) + 255) & ~255u;
    ret(c, p);
}
HLE(003423b8) { // sceSifFreeIopHeap
    auto it = g_iopBlocks.find(A(0));
    if (it != g_iopBlocks.end())
        it->second = false;
    while (!g_iopBlocks.empty() && !g_iopBlocks.rbegin()->second) {
        g_iopHeap = g_iopBlocks.rbegin()->first;
        g_iopBlocks.erase(g_iopHeap);
    }
    ret(c, 0);
}
HLE(00342ec8) {
    static int id = 1;
    rt_log("[iop] LoadModule(\"%s\")\n", guest_str(A(0)).c_str());
    ret(c, id++);
}
// sceSifSyncIop
HLE(00343390) {
    ret(c, 1);
}
HLE(003433c8) {
    rt_log("[iop] RebootIop(\"%s\")\n", guest_str(A(0)).c_str());
    ret(c, 1);
}

// =============================================================== file I/O (sceOpen & co): cdrom0: from the ISO, host0: from a directory
struct OpenFile {
    bool iso;
    u32 lsn, size, pos;
    FILE *f;
};
static std::map<int, OpenFile> g_files;
static int g_nextFd = 3;
std::string g_hostDir;
HLE(0033f428) { // sceOpen(name, flags)
    std::string n = guest_str(A(0));
    u32 flags = A(1);
    OpenFile of{};
    if (n.rfind("cdrom0:", 0) == 0 || n.rfind("cdrom:", 0) == 0) {
        if (!iso_find(n, of.lsn, of.size)) {
            rt_log("[io] open(\"%s\") -> not found\n", n.c_str());
            ret(c, -1);
            return;
        }
        of.iso = true;
    } else {
        std::string p = n;
        auto col = p.find(':');
        if (col != std::string::npos)
            p = p.substr(col + 1);
        for (auto &ch : p)
            if (ch == '\\')
                ch = '/';
        while (!p.empty() && p[0] == '/')
            p.erase(0, 1);
        p = g_hostDir + "/" + p;
        const char *mode = (flags & 0x200) ? ((flags & 0x100) ? "ab" : "wb") : ((flags & 3) == 3 ? "r+b" : "rb");
        of.f = fopen(p.c_str(), mode);
        if (!of.f) {
            rt_log("[io] open(\"%s\") host %s -> fail\n", n.c_str(), p.c_str());
            ret(c, -1);
            return;
        }
    }
    int fd = g_nextFd++;
    g_files[fd] = of;
    rt_log("[io] open(\"%s\", %x) -> %d\n", n.c_str(), flags, fd);
    ret(c, fd);
}
HLE(0033f6b0) {
    auto it = g_files.find(A(0));
    if (it != g_files.end()) {
        if (it->second.f)
            fclose(it->second.f);
        g_files.erase(it);
    }
    ret(c, 0);
}
HLE(0033f830) { // sceLseek(fd, off, whence)
    auto it = g_files.find(A(0));
    if (it == g_files.end()) {
        ret(c, -1);
        return;
    }
    auto &f = it->second;
    s32 off = (s32)A(1);
    int wh = A(2);
    if (f.iso) {
        u32 base = wh == 0 ? 0 : wh == 1 ? f.pos : f.size;
        f.pos = base + off;
        ret(c, f.pos);
    } else {
        fseek(f.f, off, wh);
        ret(c, ftell(f.f));
    }
}
HLE(0033fa68) { // sceRead(fd, buf, n)
    auto it = g_files.find(A(0));
    if (it == g_files.end()) {
        ret(c, -1);
        return;
    }
    auto &f = it->second;
    u32 n = A(2), dst = A(1);
    std::vector<u8> tmp(n);
    if (f.iso) {
        if (f.pos >= f.size) {
            ret(c, 0);
            return;
        }
        n = std::min(n, f.size - f.pos);
        u32 s0 = f.pos / 2048, s1 = (f.pos + n + 2047) / 2048;
        std::vector<u8> sec((s1 - s0) * 2048);
        iso_read(f.lsn + s0, s1 - s0, sec.data());
        memcpy(tmp.data(), sec.data() + (f.pos % 2048), n);
        f.pos += n;
    } else
        n = (u32)fread(tmp.data(), 1, n, f.f);
    toGuest(dst, tmp.data(), n);
    ret(c, n);
}
HLE(0033fcd8) { // sceWrite(fd, buf, n)
    u32 fd = A(0), src = A(1), n = A(2);
    std::string s;
    s.resize(n);
    for (u32 k = 0; k < n; k++)
        s[k] = (char)rd8(src + k);
    if (fd == 1 || fd == 2) {
        rt_log("%s", s.c_str());
        ret(c, n);
        return;
    }
    auto it = g_files.find(fd);
    if (it == g_files.end() || !it->second.f) {
        ret(c, -1);
        return;
    }
    ret(c, (s32)fwrite(s.data(), 1, n, it->second.f));
}
// sceIoctl
HLE(0033ff98) {
    ret(c, 0);
}
HLE(0033c830) { // sceTtyWrite(buf, len): debug console -> log
    u32 n = A(1);
    std::string s;
    for (u32 k = 0; k < n; k++)
        s += (char)rd8(A(0) + k);
    rt_log("[tty] %s", s.c_str());
    if (!s.empty() && s.back() != '\n')
        rt_log("\n");
    ret(c, n);
}

// =============================================================== sound (libsdr -> sdrdrv.irx)
// sceScfGetLocalTimefromRTC(clock*): converts JST in place; our clock and save dates are local already
HLE(0031b068) {
    ret(c, 0);
}

// memory card: memcard.cpp    pads: pad.cpp
#define STUB0(addr)                                                                                                    \
    HLE(addr) {                                                                                                        \
        ret(c, 0);                                                                                                     \
    }

// =============================================================== Logitech wheel (lgdev): no device
#define STUBM1(addr)                                                                                                   \
    HLE(addr) {                                                                                                        \
        ret(c, -1);                                                                                                    \
    }
STUBM1(00323a68)
STUBM1(00323ac0)
STUBM1(00323bd0)
STUBM1(00323cb8)
STUBM1(00323d68)
STUBM1(00323e58)
STUBM1(00324200)
STUBM1(003248b8) STUBM1(00324968) STUBM1(00324ad0) STUBM1(00324c80) STUBM1(00324d28) STUBM1(00324f68) STUBM1(003250b8)
    STUBM1(00325268) STUBM1(003236a0)

    // Chooses the physics step of this frame (two sub-steps).  The original always simulates 1/30 s, or 1/60 s when the unused
    // flag at +0x10 is set.  Here: as much as really passed, 1 or 2 VBLANKs, so the game speed is right at 60 fps and at 30.
    extern int g_vblankCount;
bool rt_fps60();
HLE(002825d8) {
    u32 p = A(0);
    static int last = 0, owed = 0;
    int n = 2, passed = g_vblankCount - last;
    last = g_vblankCount;
    if (rt_fps60() && rd32(0x4cbc9c) == 1) {
        owed += std::min(passed, 2);
        n = owed >= 2 ? 2 : 1;
        owed = std::max(-1, std::min(owed - n, 1));
        wr32(p + 0x10, n == 1);
    } else {
        owed = 0;
        n = rd32(p + 0x10) ? 1 : 2;
    }
    float step = n / 120.0f, frame = n / 60.0f;
    u32 s, f;
    memcpy(&s, &step, 4);
    memcpy(&f, &frame, 4);
    wr32(p + 4, s);
    wr32(p + 8, 2);
    // "1/30 s" literals of per-frame code: vehicle steering (0x298b88), cloth/rag doll steps (0x267f60, 0x26f380)
    for (u32 a : {0x4c99acu, 0x4c99bcu, 0x4c99c0u, 0x4c99ccu, 0x4c99d0u, 0x4c92f8u, 0x4c93a4u})
        wr32(a, f);
    static const bool log = getenv("RK_STEPLOG") != nullptr;
    static int cnt[3], tot;
    if (log) {
        cnt[n]++;
        if (++tot % 300 == 0) {
            rt_log("[step] 1/60: %d  1/30: %d\n", cnt[1], cnt[2]);
            cnt[1] = cnt[2] = 0;
        }
    }
}
// Menu additions: "Game Volume", "Resolution" and "Audio" rows on the Options page of the pause screen, and an "Options" entry on the title
// screen that opens a page the game contains but never links to. A page function gets 0 = fill, 1 = draw, 2 = input.
// Both menu objects hold items of 0x4c bytes (64 of text, then 3 words: page to open, page to go back to, enabled) and
// the pressed buttons as bytes at +0x720: 0 confirm, 1 back, 4 right, 5 left, 6 up, 7 down.
void O_002b8950(R5900 *c);
void O_002adce8(R5900 *c);
void O_002b3490(R5900 *c);
void F_001df8d0(R5900 *c);
void F_001dfad0(R5900 *c);
void F_001dfae0(R5900 *c);
void F_001dfb78(R5900 *c);
void F_0025f788(R5900 *c);
void F_0025f5b8(R5900 *c);
void F_00258cb0(R5900 *c);
void F_0025f8d8(R5900 *c);
void window_res_step(int d);
int window_res_current();
void window_audio_step(int d);
int window_audio_mode();
void window_volume_step(int d);
int window_volume();
void F_001d6898(R5900 *c);
enum { EXTRA = 5 }; // extra rows, below the original ones
std::string tr(const std::string &en);
std::string lang_retranslate(const std::string &shown);
const char *lang_name(int l);
int lang_current();
void lang_step(R5900 *c, int d);
static void menuSound(R5900 *c);
static bool g_langChanged; // the Language row changed: the page's texts are put in the new language
// "Online Name" (net.cpp name editor): confirm, left or right opens it; while typing, and until every button is let go, the page
// gets no input.
void name_edit_begin();
bool name_editing();
std::string name_edit_line();
int name_edit_step();
std::string window_player_name();
u16 pad_buttons(int p);
void window_text_entry(bool on);
static bool g_nameRelease = false;
static bool nameRowBusy() { // true: the name row has the input this frame
    if (name_editing()) {
        if (name_edit_step())
            g_nameRelease = true;
        return true;
    }
    if (g_nameRelease) {
        if (!pad_buttons(0)) {
            g_nameRelease = false;
            window_text_entry(false);
        }
        return true;
    }
    return false;
}
static void guest_puts(u32 a, const char *s) {
    do
        wr8(a++, (u8)*s);
    while (*s++);
}
// a menu row: 64 bytes, then its page fields
static void putRow(u32 a, const std::string &s) {
    guest_puts(a, s.substr(0, 63).c_str());
}
// Texts the game already put in the rows of a page (and the pause screen's tab names): into the language now in use.
static void retranslate(u32 m, u32 count, bool tabs) {
    for (u32 i = 0, n = std::min(rd32(m + count), 24u); i < n; i++) {
        std::string s = guest_str(m + i * 0x4c, 64), t = lang_retranslate(s);
        if (t != s)
            putRow(m + i * 0x4c, t);
    }
    if (tabs)
        for (u32 k = 0; k < 6; k++) {
            u32 a = m + 0x72a + k * 0x40;
            std::string s = guest_str(a, 64), t = lang_retranslate(s);
            if (t != s)
                putRow(a, t);
        }
}
static void menuText(R5900 *c, int x, int y, u32 color, u32 str) {
    c->r[4].sd[0] = (s32)rd32(0x4cc588);
    c->r[5].sd[0] = x;
    c->r[6].sd[0] = y;
    c->r[7].d[0] = color;
    c->r[8].sd[0] = (s32)0xff000001;
    c->r[9].sd[0] = (s32)str;
    F_001df8d0(c);
}
// A line of text on the current title-screen page (net.cpp: online status on the multiplayer screens), in the options' small size.
// The text goes into one of the last item slots of the title menu object (20..23; pages use far fewer items).
void ui_text(R5900 *c, int x, int y, u32 color, const std::string &s, int line) {
    u32 buf = rd32(0x4cda70) + (20 + (line & 3)) * 0x4c;
    guest_puts(buf, s.substr(0, 75).c_str()); // the slots up to the buttons (+0x720) are free: 76 bytes each
    c->r[4].sd[0] = (s32)rd32(0x4cc588);
    F_001dfae0(c);
    FPR old = c->f[0];
    c->f[12].u = rd32(0x4c9d08);
    c->r[4].sd[0] = (s32)rd32(0x4cc588);
    F_001dfad0(c);
    menuText(c, x, y, color, buf);
    c->f[12] = old;
    c->r[4].sd[0] = (s32)rd32(0x4cc588);
    F_001dfad0(c);
}
// The same at the menus' normal size (net.cpp: the Split-Screen / Online screens), in item slot `slot` (12..23). Every line drawn in
// one frame needs its own slot: the text is read when the frame is drawn.
void ui_text_big(R5900 *c, int x, int y, u32 color, const std::string &s, int slot, float scale) {
    u32 buf = rd32(0x4cda70) + (12 + ((slot - 12) % 12 + 12) % 12) * 0x4c;
    guest_puts(buf, s.substr(0, 75).c_str());
    c->r[4].sd[0] = (s32)rd32(0x4cc588);
    F_001dfae0(c);
    FPR old = c->f[0];
    memcpy(&c->f[12].u, &scale, 4);
    c->r[4].sd[0] = (s32)rd32(0x4cc588);
    F_001dfad0(c);
    menuText(c, x, y, color, buf);
    c->f[12] = old;
    c->r[4].sd[0] = (s32)rd32(0x4cc588);
    F_001dfad0(c);
}
static void menuBar(R5900 *c, int x, int y, int w, int h, u32 color) {
    c->r[4].sd[0] = (s32)rd32(0x4cc57c);
    c->r[5].sd[0] = x;
    c->r[6].sd[0] = y;
    c->r[7].sd[0] = w;
    c->r[8].sd[0] = h;
    c->r[9].sd[0] = (s32)color;
    c->r[10].sd[0] = 0x78ffffff;
    F_001d6898(c);
}
static int lineHeight(R5900 *c) {
    c->r[4].sd[0] = (s32)rd32(0x4cc588);
    F_001dfb78(c);
    return c->r[2].sw[0];
}
static void addItem(u32 m, u32 count, const char *text, u32 page, u32 back) {
    u32 n = rd32(m + count), item = m + n * 0x4c;
    putRow(item, tr(text));
    wr32(item + 0x40, page);
    wr32(item + 0x44, back);
    wr32(item + 0x48, 1);
    wr32(m + count, n + 1);
}
static void addExtra(u32 m, u32 count) {
    addItem(m, count, "Game Volume", ~0u, ~0u);
    addItem(m, count, "Resolution", ~0u, ~0u);
    addItem(m, count, "Audio", ~0u, ~0u);
    addItem(m, count, "Language", ~0u, ~0u);
    addItem(m, count, "Online Name", ~0u, ~0u);
}
// Game Volume is the first row on screen, though it comes after the original items in the list (the original code knows
// those by number). While the original draws its rows, everything between these lines is moved down by one row.
static int g_rowTop, g_rowEnd, g_rowShift;
static float g_rowScale = 1; // scale: rows closer together (the title Options page, 11 rows)
static int g_upFrom = 1 << 30, g_upBy = 0; // rows from this y up by one (the pause screen's Exit row is removed)
void O_001df8d0(R5900 *c);
void O_001d6898(R5900 *c);
static inline void shiftRow(R5900 *c) {
    int y = c->r[6].sw[0], o = y;
    if (g_rowShift && o >= g_rowTop && o < g_rowEnd)
        y = g_rowTop + (int)((o + g_rowShift - g_rowTop) * g_rowScale);
    if (g_upBy && o >= g_upFrom)
        y -= g_upBy;
    c->r[6].sd[0] = y;
}
// text
HLE(001df8d0) {
    shiftRow(c);
    O_001df8d0(c);
}
// bar
HLE(001d6898) {
    shiftRow(c);
    O_001d6898(c);
}
// the original moved the selection by one list item; the one that comes next on screen instead. order[n]: list numbers from the top
static int nextOnScreen(const int *order, int n, int sel, int d) {
    for (int k = 0; k < n; k++)
        if (order[k] == sel)
            return order[(k + d + n) % n];
    return sel;
}
static void drawExtra(R5900 *c, u32 m, int row, int sel, int x, int xv, int top, int y, int step, u32 on, u32 off,
                      bool title) {
    static const char *res[] = {"Original", "720p", "1080p", "1440p", "4K"}, *audio[] = {"Mono", "Stereo", "5.1"};
    static const char *label[EXTRA] = {"Game Volume", "Resolution", "Audio", "Language", "Online Name"};
    for (int k = 0; k < EXTRA; k++) {
        int r = window_res_current();
        putRow(m + (row + k) * 0x4c, tr(label[k]));
        if (k == 0) { // a slider, drawn like the others
            u32 color = sel == row ? on : off, fill = title ? color : 0xfff0c02d;
            const int y = top;
            menuText(c, x, y, color, m + row * 0x4c);
            if (title)
                menuBar(c, xv, y + 7, 0x60, 8, 0xff333333);
            menuBar(c, xv + 1, y + 8, window_volume() * 96 / 100, 7, fill);
            if (!title)
                menuBar(c, xv, y + 7, 0x60, 8, 0x80000000);
            continue;
        }
        u32 item = m + (row + k) * 0x4c,
            value = m + (row + EXTRA + 2 + k) * 0x4c; // unused item slots hold the value texts (after Exit/Quit Game)
        std::string name = name_editing()                 ? name_edit_line()
                           : window_player_name().empty() ? std::string("-")
                                                          : window_player_name();
        putRow(value, k == 4   ? name.substr(0, 40)
                      : k == 3 ? std::string(lang_name(lang_current()))
                               : tr(k == 2            ? audio[window_audio_mode()]
                                    : r >= 0 && r < 5 ? res[r]
                                                      : "Original"));
        u32 color = sel == row + k ? on : off;
        menuText(c, x, y + k * step, color, item);
        menuText(c, xv, y + k * step, color, value);
    }
}
// true if left/right changed one of the extra rows
static bool extraInput(R5900 *c, u64 b, int k) {
    bool left = (b >> 40) & 255, right = (b >> 32) & 255, confirm = b & 255;
    if (k == 4 && !(b >> 48) && (left || right || confirm)) {
        name_edit_begin();
        return true;
    }
    if (k == 3 && !(b >> 48) && (left || right || confirm)) {
        lang_step(c, left ? -1 : 1);
        g_langChanged = true;
        menuSound(c);
        return true;
    }
    if (k < 0 || k >= EXTRA || b >> 48 || !(left || right))
        return false;
    if (k == 0)
        window_volume_step(left ? -1 : 1);
    else if (k == 1)
        window_res_step(left ? -1 : 1);
    else
        window_audio_step(left ? -1 : 1);
    F_0025f788(c);
    c->r[4].sd[0] = 1;
    F_0025f5b8(c); // the sound of the other rows
    c->r[4].sd[0] = 0x4bf810;
    F_00258cb0(c);
    F_0025f8d8(c);
    return true;
}
// "Quit Game": the last item of the title menu (closes at once) and the last row of the pause Options page. Above it there, "Exit Game"
// (back to the title; moved here from the Save/Load tab). Both ask for a second press: unsaved progress is lost. Items 11 and 12.
static void quitGame() {
    rt_log("[menu] Quit Game\n");
    if (g_log)
        fflush(g_log);
    std::_Exit(0);
}
static void menuSound(R5900 *c) {
    F_0025f788(c);
    c->r[4].sd[0] = 1;
    F_0025f5b8(c);
    c->r[4].sd[0] = 0x4bf810;
    F_00258cb0(c);
    F_0025f8d8(c);
}
static int g_armed = -1; // the Exit/Quit row pressed once
HLE(002b8950) { // pause screen: Options
    const int op = (int)A(0), ROW = 7, EXIT = ROW + EXTRA, QUIT = EXIT + 1;
    u32 m = rd32(0x4cda74);
    if (op == 2 && !name_editing()) {
        u64 b = rd64(m + 0x720);
        int sel = (int)rd32(m + 0xa30);
        bool row = rd32(m + 0xa2c) > (u32)QUIT && (sel == EXIT || sel == QUIT);
        if (!row || sel != g_armed)
            g_armed = -1;
        if (row && (b & 255) && !(b >> 48)) {
            if (g_armed == sel) {
                if (sel == QUIT)
                    quitGame();
                rt_log("[menu] Exit Game\n");
                wr32(rd32(0x4cb850) + 0x54c0, 1);
                g_armed = -1; // what the game's own Exit did after "yes"
                return;
            }
            g_armed = sel;
            menuSound(c);
            return;
        }
    }
    if (op == 2 && nameRowBusy())
        return;
    if (op == 2 && rd32(m + 0xa2c) > (u32)ROW && extraInput(c, rd64(m + 0x720), (int)rd32(m + 0xa30) - ROW)) {
        if (g_langChanged) {
            g_langChanged = false;
            retranslate(m, 0xa2c, true);
        }
        return;
    }
    int sel0 = (int)rd32(m + 0xa30);
    u64 keys = op == 2 ? rd64(m + 0x720) >> 48 : 0;
    bool full = rd32(m + 0xa2c) > (u32)ROW;
    if (op == 1 && full) {
        c->r[4].sd[0] = (s32)rd32(0x4cc588);
        F_001dfae0(c);
        FPR old = c->f[0];
        c->f[12].u = rd32(0x4c9d08);
        c->r[4].sd[0] = (s32)rd32(0x4cc588);
        F_001dfad0(c);
        g_rowShift = 15 + lineHeight(c);
        g_rowTop = 0x50;
        g_rowEnd = 0x50 + (ROW - 1) * g_rowShift;
        c->f[12] = old;
        c->r[4].sd[0] = (s32)rd32(0x4cc588);
        F_001dfad0(c);
    }
    c->r[4].sd[0] = op;
    O_002b8950(c);
    g_rowShift = 0;
    m = rd32(0x4cda74);
    if (keys && full && (int)rd32(m + 0xa30) != sel0) {
        static const int order[] = {0, 7, 1, 2, 3, 4, 5, 6, 8, 9, 10, 11, 12, 13};
        wr32(m + 0xa30, nextOnScreen(order, 14, sel0, keys & 255 ? -1 : 1));
    }
    if (op == 0 && rd32(m + 0xa2c) == (u32)ROW) {
        addExtra(m, 0xa2c);
        addItem(m, 0xa2c, "Exit Game", ~0u, ~0u);
        addItem(m, 0xa2c, "Quit Game", ~0u, ~0u);
        g_armed = -1;
    } else if (op == 1 && rd32(m + 0xa2c) > (u32)ROW) {
        c->r[4].sd[0] = (s32)rd32(0x4cc588);
        F_001dfae0(c);
        FPR old = c->f[0]; // text scale
        c->f[12].u = rd32(0x4c9d08);
        c->r[4].sd[0] = (s32)rd32(0x4cc588);
        F_001dfad0(c);
        int step = 15 + lineHeight(c);
        drawExtra(c, m, ROW, (int)rd32(m + 0xa30), 0x30, 0xf0, 0x50, 0x50 + (ROW - 1) * step, step,
                  (u32)rd8(m + 0xa38) << 24 | 0xf0c02d, 0xffe1e1e1, false);
        if (rd32(m + 0xa2c) > (u32)QUIT)
            for (int k = EXIT; k <= QUIT; k++) {
                u32 item = m + k * 0x4c;
                bool sel = (int)rd32(m + 0xa30) == k;
                putRow(item, tr(!(sel && g_armed == k) ? (k == EXIT ? "Exit Game" : "Quit Game")
                                : k == EXIT            ? "Press again to go to the title (unsaved progress is lost)"
                                                       : "Press again to quit (unsaved progress is lost)"));
                menuText(c, 0x30, 0x50 + (ROW - 1 + k - ROW) * step,
                         sel ? (u32)rd8(m + 0xa38) << 24 | 0xf0c02d : 0xffe1e1e1, item);
            }
        c->f[12] = old;
        c->r[4].sd[0] = (s32)rd32(0x4cc588);
        F_001dfad0(c);
    }
}
static u32 titleSel(u32 m) {
    return rd32(m + rd32(m + 0x72c) * 4 + 0x734);
}
HLE(002adce8) { // title screen: Single Player, Multiplayer, Trailers, Credits
    const int op = (int)A(0);
    void net_on_title();
    net_on_title(); // net.cpp: Multiplayer starts again at Split-Screen / Online
    u32 m = rd32(0x4cda70);
    if (op == 2 && rd32(m + 0x730) == 6 && titleSel(m) == 5 && (rd64(m + 0x720) & 255) && !(rd64(m + 0x720) >> 48))
        quitGame();
    O_002adce8(c);
    m = rd32(0x4cda70);
    if (op == 2 && rd32(m + 0x744) == 7)
        for (u32 k = 0; k < 4; k++)
            wr32(m + 0x734 + k * 4, 6); // Options picked: start on its top row
    if (op != 0 || rd32(m + 0x730) != 4)
        return;
    for (u32 n = 4; n > 2; n--)
        for (u32 k = 0; k < 0x4c; k += 4)
            wr32(m + n * 0x4c + k, rd32(m + (n - 1) * 0x4c + k));
    wr32(m + 0x730, 2);
    addItem(m, 0x730, "Options", 7, 0);
    wr32(m + 0x730, 5);
    addItem(m, 0x730, "Quit Game", 1, 0); // handled above, before the game sees the confirm
}
HLE(002b3490) { // title screen, page 7: the options page
    const int op = (int)A(0), ROW = 6;
    u32 m = rd32(0x4cda70);
    if (op == 2 && nameRowBusy())
        return;
    if (op == 2) {
        u64 b = rd64(m + 0x720);
        // confirm started a game: now the same as right
        if (b & 255) {
            b = (b & ~255ull) | 1ull << 32;
            wr64(m + 0x720, b);
        }
        if (rd32(m + 0x730) > (u32)ROW && extraInput(c, b, (int)titleSel(m) - ROW)) {
            if (g_langChanged) {
                g_langChanged = false;
                retranslate(m, 0x730, false);
            }
            return;
        }
    }
    int sel0 = (int)titleSel(m);
    u64 keys = op == 2 ? rd64(m + 0x720) >> 48 : 0;
    bool full = rd32(m + 0x730) > (u32)ROW;
    const float SCALE = 0.9f;
    if (op == 1 && full) {
        g_rowShift = 15 + lineHeight(c);
        g_rowTop = (s32)rd32(0x4cb3d0) / 2 - 0x30;
        g_rowEnd = g_rowTop + ROW * g_rowShift;
        g_rowScale = SCALE;
    }
    u32 keep = rd32(m + 0xa30), word[4]; // the original fill writes past the object (a pause-menu field)
    const u32 START = 0x4beb80; // "Start Game", the hint next to the confirm button
    for (int k = 0; k < 4; k++)
        word[k] = rd32(START + k * 4);
    if (op == 1)
        putRow(START, tr("Change").substr(0, 15));
    c->r[4].sd[0] = op;
    O_002b3490(c);
    g_rowShift = 0;
    g_rowScale = 1;
    for (int k = 0; k < 4; k++)
        wr32(START + k * 4, word[k]);
    m = rd32(0x4cda70);
    if (keys && full && rd32(m + 0x744) == 7 && (int)titleSel(m) != sel0) {
        static const int order[] = {6, 0, 1, 2, 3, 4, 5, 7, 8, 9, 10};
        int s = nextOnScreen(order, 11, sel0, keys & 255 ? -1 : 1);
        for (int k = 0; k < 4; k++)
            wr32(m + 0x734 + k * 4, s);
    }
    if (op == 0) {
        wr32(m + 0xa30, keep);
        if (rd32(m + 0x730) == (u32)ROW)
            addExtra(m, 0x730);
    } else if (op == 1 && rd32(m + 0x730) > (u32)ROW) {
        int x = (s32)rd32(0x4cb3cc) / 4, step = (int)((15 + lineHeight(c)) * SCALE);
        drawExtra(c, m, ROW, (int)titleSel(m), x, x + 0xc0, (s32)rd32(0x4cb3d0) / 2 - 0x30,
                  (s32)rd32(0x4cb3d0) / 2 - 0x30 + ROW * step, step, (u32)rd8(m + 0x774) << 24 | 0xe1e1e1, 0xff808080,
                  true);
    }
}
// Saving from the pause menu. Its "Load" page gets a "Save Game" row, which opens the slot list of "Delete Game" in another role.
void O_002b78b0(R5900 *c);
void O_002b9d10(R5900 *c);
void O_002baac8(R5900 *c);
void O_002bb3d8(R5900 *c);
void O_002be288(R5900 *c);
void O_0027bf50(R5900 *c);
void O_0027c1b8(R5900 *c);
void O_002b6a48(R5900 *c);
void O_00199290(R5900 *c);
void O_001999a0(R5900 *c);
void F_002b78b0(R5900 *c);
void F_002bb3d8(R5900 *c);
void F_0027b5a0(R5900 *c);
void F_0027a690(R5900 *c);
void F_002be830(R5900 *c);
bool g_saving; // the slot list is saving, not deleting
static bool g_saveStep; // ... and is handling input right now
static bool canSave() { // the rules of the garage: no mission, one player
    static const bool test = getenv("RK_NOMISSION") != nullptr; // test aid
    if (test)
        wr32(rd32(0x4cc208) + 0x88, 0);
    s32 mission = (s32)rd32(rd32(0x4cc208) + 0x88);
    return mission <= 0 && mission != -1 && rd32(rd32(0x4ccf8c) + 0x372d4) == 1;
}
static void useFile() {
    u32 s = rd32(0x4cd578);
    wr32(s + 0x530, 0);
    wr32(s + 0x4f0, 0x800000);
}
static void openPage(R5900 *c, u32 page) {
    wr32(rd32(0x4cda74) + 0xa34, page);
    c->r[4].sd[0] = 0;
    if (page == 3)
        F_002b78b0(c);
    else
        F_002bb3d8(c);
}
HLE(002b78b0) { // pause screen, page 3: Load, Delete, New, Exit, Suicide
    const int op = (int)A(0), ROW = 6;
    u32 m = rd32(0x4cda74);
    bool full = rd32(m + 0xa2c) > (u32)ROW;
    int sel0 = (int)rd32(m + 0xa30);
    u64 b = op == 2 ? rd64(m + 0x720) : 0;
    bool box = rd32(m + 0xa3c) != 0;
    if (op == 2 && full && sel0 == ROW && !box && (b & 255) && !(b >> 48)) {
        if (canSave()) {
            g_saving = true;
            openPage(c, 8);
        }
        return;
    }
    if (op == 1 && full) {
        c->r[4].sd[0] = (s32)rd32(0x4cc588);
        F_001dfae0(c);
        FPR old = c->f[0];
        c->f[12].u = rd32(0x4c9d00);
        c->r[4].sd[0] = (s32)rd32(0x4cc588);
        F_001dfad0(c);
        const int step = 0x10 + lineHeight(c);
        bool can = canSave();
        u32 item = m + ROW * 0x4c;
        putRow(item, tr(can ? "Save Game" : "Save Game (not during a mission)"));
        menuText(c, 0x30, 0x50,
                 sel0 == ROW ? (u32)rd8(m + 0xa38) << 24 | (can ? 0xf0c02d : 0x808080)
                 : can       ? 0xffe1e1e1
                             : 0xff808080,
                 item);
        c->f[12] = old;
        c->r[4].sd[0] = (s32)rd32(0x4cc588);
        F_001dfad0(c);
        g_rowShift = step;
        g_rowTop = 0x50;
        g_rowEnd = 0x50 + (ROW - 1) * step;
        g_upFrom = 0x80 + 3 * (step - 0x10) + 1;
        g_upBy = step; // Exit (item 4) is drawn blank at 0x80 + 3 lines; Suicide moves up into its place
    }
    c->r[4].sd[0] = op;
    O_002b78b0(c);
    g_rowShift = 0;
    g_upBy = 0;
    m = rd32(0x4cda74);
    if (op == 2 && !box && rd32(m + 0xa3c) == 1 && rd32(m + 0xa30) == 5)
        wr32(m + 0xa40, 1); // Suicide's question starts on Yes
    if (op == 0) {
        g_saving = false;
        if (rd32(m + 0xa2c) == (u32)ROW) {
            wr32(m + 0x4c + 0x40, 7);
            wr32(m + 2 * 0x4c + 0x40, 8); // skip the choice of memory card
            addItem(m, 0xa2c, "Save Game", ~0u, ~0u);
            wr8(m + 4 * 0x4c, 0); // Exit: now on the Options tab (blank here, skipped below)
        }
    } else if (op == 2 && full && !box && (b >> 48) && rd32(m + 0xa34) == 3 && (int)rd32(m + 0xa30) != sel0) {
        static const int order[] = {0, 6, 1, 2, 3, 5};
        wr32(m + 0xa30, nextOnScreen(order, 6, sel0, (b >> 56) ? 1 : -1));
    }
}
// the yes/no box stays where it is
HLE(002b6a48) {
    int s = g_rowShift, u = g_upBy;
    g_rowShift = 0;
    g_upBy = 0;
    O_002b6a48(c);
    g_rowShift = s;
    g_upBy = u;
}
HLE(002b9d10) { // page 6, choice of memory card: straight back to page 3
    bool s = g_saving;
    openPage(c, 3);
    if (s)
        wr32(rd32(0x4cda74) + 0xa30, 6);
}
// page 7: load
HLE(002baac8) {
    if ((int)A(0) == 0)
        useFile();
    O_002baac8(c);
}
HLE(002bb3d8) { // page 8: delete, or save
    const int op = (int)A(0);
    const u32 TEXT = 0x4befe8;
    u32 m = rd32(0x4cda74), word[12];
    if (op == 0)
        useFile();
    if (!g_saving) {
        O_002bb3d8(c);
        return;
    }
    if (op == 2 && nameRowBusy())
        return;
    if (op == 2) {
        u64 b = rd64(m + 0x720);
        int sel = (int)rd32(m + 0xa30);
        if ((b & 255) && rd32(m + 0xa3c) == 0 && sel >= 1 && sel <= 6 &&
            guest_str(0x47da64 + (sel - 1) * 0x40).find("Save Game") != std::string::npos) {
            wr32(m + 0xa3c, 2);
            wr32(m + 0xa40, 1); // an empty slot needs no question
        }
    }
    for (int k = 0; k < 12; k++)
        word[k] = rd32(TEXT + k * 4);
    if (op == 1)
        guest_puts(TEXT, "Are you sure you want\nto replace this save?");
    const u32 HEAD = 0x4bee70; // "Delete Game"
    u32 head[3];
    for (int k = 0; k < 3; k++)
        head[k] = rd32(HEAD + k * 4);
    if (op == 1)
        guest_puts(HEAD, "Save Game");
    g_saveStep = op == 2;
    c->r[4].sd[0] = op;
    O_002bb3d8(c);
    g_saveStep = false;
    for (int k = 0; k < 12; k++)
        wr32(TEXT + k * 4, word[k]);
    for (int k = 0; k < 3; k++)
        wr32(HEAD + k * 4, head[k]);
    if (op == 2) {
        u32 p = rd32(m + 0xa34);
        if (p != 8 && p != 3 && p != 6)
            g_saving = false;
    }
}
// is the slot empty? When saving, any will do
HLE(0027c1b8) {
    if (g_saveStep)
        ret(c, 0);
    else
        O_0027c1b8(c);
}
HLE(0027bf50) { // delete a slot
    if (!g_saveStep) {
        O_0027bf50(c);
        return;
    }
    F_0027b5a0(c); // save to it
    bool ok = c->r[2].w[0] != 0;
    rt_log("[save] slot: %s\n", ok ? "saved" : "failed");
    if (!ok) {
        c->r[4].sd[0] = (s32)rd32(0x4cda78);
        c->r[5].sd[0] = 0x12;
        c->r[6].sd[0] = -1;
        F_002be830(c);
    }
    ret(c, 1);
}
// name of the tab
HLE(002be288) {
    putRow(rd32(0x4cda74) + 0x72a + 3 * 0x40, tr("Save/Load"));
    O_002be288(c);
}
// The garage no longer saves: it already hides that during a mission, so it is told there is one.
template <class F> static void inMission(R5900 *c, F f) {
    u32 a = rd32(0x4cc208) + 0x88, old = rd32(a);
    wr32(a, ~0u);
    f(c);
    wr32(a, old);
}
HLE(00199290) {
    inMission(c, O_00199290);
}
HLE(001999a0) {
    inMission(c, O_001999a0);
}
