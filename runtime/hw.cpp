// EE hardware registers: the DMA controller (every transfer completes at once; VIF1/GIF chains are processed by vif1.cpp and
// gs.cpp), GS privileged registers with 60 Hz VBLANK pacing, and VIF/GIF/IPU status registers, which read idle because nothing
// is ever still in flight.
#include "rt.h"
#include "gfx.h"
#include <chrono>
#include <thread>
#include <map>
#include <vector>
#include <algorithm>
#include <cstring>

static u32 g_eeRegs[0x10000 / 4]; // 0x10000000-0x1000ffff
u64 g_gsPriv[0x2000 / 8]; // 0x12000000-0x12001fff
static std::map<u32, int> g_dmaKicks;
static auto g_t0 = std::chrono::steady_clock::now();
int g_vblankCount = 0;

static u32 &ee(u32 a) {
    return g_eeRegs[(a & 0xffff) / 4];
}

static const u32 CHCR[10] = {0x10008000, 0x10009000, 0x1000a000, 0x1000b000, 0x1000b400,
                             0x1000c000, 0x1000c400, 0x1000c800, 0x1000d000, 0x1000d400};
static const char *CHNAME[10] = {"VIF0", "VIF1", "GIF", "fromIPU", "toIPU", "SIF0", "SIF1", "SIF2", "fromSPR", "toSPR"};

void hw_init() {
    memset(g_eeRegs, 0, sizeof g_eeRegs);
    memset(g_gsPriv, 0, sizeof g_gsPriv);
    g_gsPriv[0x1000 / 8] = 0x551b0000ull; // GS CSR: revision/id bits
}

// --- VBLANK: delivered when the game polls GS CSR (or waits), paced to 59.94 Hz
static std::chrono::steady_clock::time_point g_nextVblank = std::chrono::steady_clock::now();
extern "C" __declspec(dllimport) unsigned __stdcall timeBeginPeriod(unsigned ms);
static void vblankNow();
static void vblank();
// RK_FPS=30: the original rate
bool rt_fps60() {
    static const bool on = !(getenv("RK_FPS") && atoi(getenv("RK_FPS")) == 30);
    return on;
}
bool rt_sync() {
    static const bool on = getenv("RK_SYNC") && atoi(getenv("RK_SYNC")) != 0;
    return on;
}
// Sync mode clock, in Count ticks (294.912 MHz). Every timer read moves it 2000 ticks (6.8 us); crossing into the next VBLANK delivers it,
// as a real-time Count read would. A VBLANK delivered by a wait moves the clock to its start.
static const u64 TICKS_PER_VBLANK = 4920115; // 294.912 MHz / 59.94 Hz
static u64 g_vclock;
u64 rt_sync_clock() {
    g_vclock += 2000;
    if (g_vclock >= (u64)(g_vblankCount + 1) * TICKS_PER_VBLANK)
        vblank();
    return g_vclock;
}

// Deliver VBLANK if it is due (no waiting). Called from Count reads, semaphore waits, DMA kicks. Never in sync mode: the moment would
// depend on the PC's speed.
void hw_poll_vblank() {
    if (rt_sync())
        return;
    if (std::chrono::steady_clock::now() >= g_nextVblank)
        vblankNow();
}

// Sync test: RK_SYNCLOG=<file> writes, at every VBLANK, a hash of EE memory and scratchpad and one per MB of memory
// (RK_SYNCLOG_EVERY=n: every n-th VBLANK). RK_SYNCDUMP=<vblank> saves memory at that VBLANK as syncdump_<vblank>.bin.
static u64 hashBytes(const u8 *p, size_t n) {
    u64 h[4] = {0x9e3779b97f4a7c15ull, 0xc2b2ae3d27d4eb4full, 0x165667b19e3779f9ull, 0x27d4eb2f165667c5ull};
    const u64 *w = (const u64 *)p;
    for (size_t i = 0; i + 4 <= n / 8; i += 4)
        for (int k = 0; k < 4; k++)
            h[k] = (h[k] ^ w[i + k]) * 0x100000001b3ull;
    return h[0] ^ (h[1] << 1 | h[1] >> 63) ^ (h[2] << 2 | h[2] >> 62) ^ (h[3] << 3 | h[3] >> 61);
}
static void syncLog() {
    static FILE *f = getenv("RK_SYNCLOG") ? fopen(getenv("RK_SYNCLOG"), "w") : nullptr;
    static const int every = getenv("RK_SYNCLOG_EVERY") ? std::max(1, atoi(getenv("RK_SYNCLOG_EVERY"))) : 1;
    static std::vector<int> dumpAt; // RK_SYNCDUMP=v1,v2,...
    static bool parsed = false;
    if (!parsed) {
        parsed = true;
        for (const char *p = getenv("RK_SYNCDUMP"); p && *p;) {
            dumpAt.push_back(atoi(p));
            p = strchr(p, ',');
            if (p)
                p++;
        }
    }
    if (std::find(dumpAt.begin(), dumpAt.end(), g_vblankCount) != dumpAt.end()) {
        char name[64];
        snprintf(name, sizeof name, "syncdump_%d.bin", g_vblankCount);
        if (FILE *d = fopen(name, "wb")) {
            fwrite(g_ram, 1, RAM_SIZE, d);
            fwrite(g_spr, 1, 0x4000, d);
            fclose(d);
            rt_log("[sync] memory saved to %s\n", name);
        }
    }
    if (!f || g_vblankCount % every)
        return;
    static std::vector<std::pair<u32, u32>>
        ranges; // RK_SYNCLOG_RANGES="a-b,c-d" (hex): hash only these, one column each
    static bool rp = false;
    if (!rp) {
        rp = true;
        for (const char *p = getenv("RK_SYNCLOG_RANGES"); p && *p;) {
            u32 a = strtoul(p, (char **)&p, 16), b = *p == '-' ? strtoul(p + 1, (char **)&p, 16) : a;
            if (b > a && b <= RAM_SIZE)
                ranges.push_back({a & ~7u, b & ~7u});
            p = strchr(p, ',');
            if (p)
                p++;
        }
    }
    if (!ranges.empty()) {
        u64 all = 0;
        std::string cols;
        for (auto &r : ranges) {
            u64 h = hashBytes(g_ram + r.first, r.second - r.first);
            all = all * 31 + h;
            char b[12];
            snprintf(b, sizeof b, " %08x", (u32)h);
            cols += b;
        }
        fprintf(f, "%d %016llx%s\n", g_vblankCount, (unsigned long long)all, cols.c_str());
        if (g_vblankCount % 60 == 0)
            fflush(f);
        return;
    }
    fprintf(f, "%d %016llx", g_vblankCount,
            (unsigned long long)(hashBytes(g_ram, RAM_SIZE) ^ hashBytes(g_spr, 0x4000) * 3));
    for (u32 mb = 0; mb < RAM_SIZE >> 20; mb++)
        fprintf(f, " %08x", (u32)hashBytes(g_ram + (mb << 20), 1 << 20));
    fprintf(f, " %08x\n", (u32)hashBytes(g_spr, 0x4000));
    if (g_vblankCount % 60 == 0)
        fflush(f);
}
void hw_wait_vblank() {
    vblank();
}
static void vblank() { // CSR polling: wait for the next VBLANK
    // Windows sleeps overshoot by up to 15.6 ms unless 1 ms timers are asked for; spin through the last part
    static const bool fine = timeBeginPeriod(1) == 0;
    (void)fine;
    auto early = g_nextVblank - std::chrono::milliseconds(2);
    if (std::chrono::steady_clock::now() < early)
        std::this_thread::sleep_until(early);
    while (std::chrono::steady_clock::now() < g_nextVblank)
        std::this_thread::yield();
    vblankNow();
}
static void vblankNow() {
    using namespace std::chrono;
    auto now = steady_clock::now();
    g_nextVblank = std::max(g_nextVblank + nanoseconds(16683333), now - milliseconds(50));
    syncLog(); // the state as the game reaches the wait
    if (rt_sync())
        spu_vblank(); // then the sound of this VBLANK
    extern void net_vblank();
    net_vblank(); // online: host sends the match state, client applies it
    static const int jitter =
        getenv("RK_JITTER") ? atoi(getenv("RK_JITTER")) : 0; // test aid: up to n ms of random delay, like a slower PC
    if (jitter > 0)
        std::this_thread::sleep_for(std::chrono::microseconds(rand() % (jitter * 1000)));
    g_vblankCount++;
    g_vclock = std::max(g_vclock, (u64)g_vblankCount * TICKS_PER_VBLANK);
    ee(0x1000f000) |= 4; // INTC_STAT.VBLANK_S
    // 60 fps driving: the flip (0x2f22e0) waits until 4ce29c (VBLANKs) - 4ce304 (last flip) >= 2; count the first one twice
    if (rt_fps60() && rd32(0x4cbc9c) == 1 && rd32(0x4ce29c) == rd32(0x4ce304))
        wr32(0x4ce304, rd32(0x4ce304) - 1);
    wr32(0x4cc1d8, 1); // always 16:9: the game's own unused widescreen camera mode (0x1aeff8)
    __atomic_fetch_or(&g_gsPriv[0x1000 / 8], 0x8, __ATOMIC_SEQ_CST); // CSR.VSINT
    __atomic_fetch_xor(&g_gsPriv[0x1000 / 8], 0x2000, __ATOMIC_SEQ_CST); // CSR.FIELD toggles
    intc_raise(2); // INTC_VBLANK_S
    intc_raise(3); // INTC_VBLANK_E
    if ((g_vblankCount % 600) == 0) {
        rt_log("[hw] vblank %d\n", g_vblankCount);
        vif1_stats_dump();
    }
    gs_vsync();
}

void dmac_complete(int ch) {
    ee(0x1000e010) |= 1u << ch; // D_STAT.CIS
    if (ee(0x1000e010) & (1u << (16 + ch)))
        intc_raise(1); // INTC_DMAC (CIM set)
    extern void kernel_dmac_handlers(int ch);
    kernel_dmac_handlers(ch);
}

static void dmaKick(int ch, u32 chcr) {
    u32 base = CHCR[ch];
    u32 madr = ee(base + 0x10), qwc = ee(base + 0x20), tadr = ee(base + 0x30);
    int n = ++g_dmaKicks[ch];
    if (n <= 5 || (n % 1000) == 0)
        rt_log("[dma] %s kick #%d chcr=%08x madr=%08x qwc=%x tadr=%08x\n", CHNAME[ch], n, chcr, madr, qwc, tadr);
    if (ch == 1)
        dma_vif1(chcr, madr, qwc, tadr);
    else if (ch == 2)
        dma_gif(chcr, madr, qwc, tadr);
    // toIPU, normal mode (all the game uses)
    else if (ch == 4) {
        extern void ipu_dma_in(u32, u32);
        ipu_dma_in(madr, qwc);
    }
    if (ch == 8 || ch == 9) { // scratchpad DMA: copy now (normal mode)
        u32 sadr = ee(base + 0x80) & 0x3ff0;
        for (u32 k = 0; k < qwc; k++) {
            u32 m = (madr & 0x7fffffff) + k * 16, s = (sadr + k * 16) & 0x3ff0;
            if (ch == 8)
                wr128(m, *(u128 *)(g_spr + s));
            else
                *(u128 *)(g_spr + s) = rd128(m);
        }
    }
    ee(base) = chcr & ~0x100u; // STR cleared: done
    ee(base + 0x20) = 0;
    dmac_complete(ch);
}

// RCNT0 counting HBLANKs (15.734 kHz), started from the value last written to COUNT
static std::chrono::steady_clock::time_point g_rcnt0Start;
static u32 hblankCount() {
    u64 ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - g_rcnt0Start).count();
    return (u32)((ee(0x10000000) + ns * 15734 / 1000000000ull) & 0xffff);
}

u32 hw_read32(u32 a) {
    if (a >= 0x12000000u)
        return (u32)(hw_read64(a & ~7u) >> ((a & 4) * 8));
    switch (a) {
        case 0x10003020:
            return 0; // GIF_STAT: idle
        case 0x10003c00:
            return 0; // VIF1_STAT: idle
        case 0x10003800:
            return 0; // VIF0_STAT
        case 0x10000000:
            if ((ee(0x10000010) & 3) == 3) { // movie player: paces on HBLANKs
                if (rt_sync())
                    return (u32)((ee(0x10000000) + rt_sync_clock() * 15734 / 294912000) & 0xffff);
                hw_poll_vblank();
                return hblankCount();
            }
        // fallthrough
        case 0x10000800:
        case 0x10001000:
        case 0x10001800: { // RCNTn_COUNT
            using namespace std::chrono;
            if (rt_sync())
                return (u32)((rt_sync_clock() / 2) & 0xffff);
            u64 ns = duration_cast<nanoseconds>(steady_clock::now() - g_t0).count();
            return (u32)((ns * 147456ull / 1000000ull) &
                         0xffff); // BUSCLK/2 ~ 73.7 MHz /... approximate HBLANK/bus ticks
        }
        case 0x1000f000: { // INTC_STAT: sceGsSyncV clears bit 2 and polls it. wait for a real one, or the game runs too fast
            if (!(ee(a) & 4))
                vblank();
            return ee(a);
        }
    }
    return ee(a);
}

void hw_write32(u32 a, u32 v) {
    if (a >= 0x12000000u) {
        hw_write64(a & ~7u, (a & 4) ? ((hw_read64(a & ~7u) & 0xffffffffull) | ((u64)v << 32)) : v);
        return;
    }
    for (int ch = 0; ch < 10; ch++) {
        if (a == CHCR[ch]) {
            ee(a) = v;
            if (v & 0x100)
                dmaKick(ch, v);
            return;
        }
    }
    switch (a) {
        case 0x1000e010: { // D_STAT: low bits write-1-clear, high bits toggle
            u32 s = ee(a);
            s &= ~(v & 0xffff);
            s ^= (v & 0xffff0000u);
            ee(a) = s;
            return;
        }
        case 0x1000f000:
            ee(a) &= ~v;
            return; // INTC_STAT write-1-clear
        case 0x1000f010:
            ee(a) ^= v;
            return; // INTC_MASK toggles
        case 0x10000000: { // the movie player restarts this right after a VBLANK: count from the VBLANK itself, so that the host time
            auto now = std::chrono::steady_clock::now(),
                 vb = g_nextVblank - std::chrono::nanoseconds(16683333); // spent on DMA is not charged
            g_rcnt0Start = now > vb && now - vb < std::chrono::milliseconds(8) ? vb : now;
            break;
        }
        case 0x10003c10:
        case 0x10003810:
            return; // VIF FBRST
        case 0x10003000:
            ee(a) = v & ~1u;
            return; // GIF_CTRL reset bit self-clears
    }
    ee(a) = v;
}

u64 hw_read64(u32 a) {
    if (a >= 0x12000000u) {
        u32 r = (a - 0x12000000u) / 8;
        if (a == 0x12001000u) { // CSR: polling for VSINT drives VBLANK
            if (!(g_gsPriv[r] & 8))
                vblank();
            return g_gsPriv[r];
        }
        return g_gsPriv[r];
    }
    return (u64)hw_read32(a) | ((u64)hw_read32(a + 4) << 32);
}

void hw_write64(u32 a, u64 v) {
    if (a >= 0x12000000u) {
        u32 r = (a - 0x12000000u) / 8;
        if (a == 0x12001000u) { // CSR: write-1-clear for interrupt bits, RESET bit (0x200) ignored
            __atomic_fetch_and(&g_gsPriv[r], ~(v & 0x1f), __ATOMIC_SEQ_CST);
            return;
        }
        static int logged = 0;
        if (logged++ < 40)
            rt_log("[gs] priv %08x = %016llx\n", a, (unsigned long long)v);
        g_gsPriv[r] = v;
        return;
    }
    hw_write32(a, (u32)v);
    hw_write32(a + 4, (u32)(v >> 32));
}
