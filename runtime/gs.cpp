// GS: GIF tag parsing, register file, local memory (swizzled), software rasterizer, display readout.
// Swizzle tables from Play! (Source/gs/GsPixelFormats.cpp), BSD-2, Copyright (c) 2006-2026
// Jean-Philip Desjardins - see THIRD_PARTY_NOTICES.txt.
#include "rt.h"
#include "gfx.h"
#include "gs_hw.h"
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <string>
#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <vector>
#include <immintrin.h>

static u8 *vram;                       // 4 MB local memory
static u64 R[0x80];                    // general registers by address
static u32 clut[512];                  // raw CLUT entries (32-bit or 16-bit values)
static u32 cbp0, cbp1;
static u64 g_drawn, g_pixels;
u64 g_perf[4];

enum {
    PSMCT32 = 0x00,
    PSMCT24 = 0x01,
    PSMCT16 = 0x02,
    PSMCT16S = 0x0a,
    PSMT8 = 0x13,
    PSMT4 = 0x14,
    PSMT8H = 0x1b,
    PSMT4HL = 0x24,
    PSMT4HH = 0x2c,
    PSMZ32 = 0x30,
    PSMZ24 = 0x31,
    PSMZ16 = 0x32,
    PSMZ16S = 0x3a
};

// ------------------------------------------------------------------ swizzle (Play! tables)
static const int bs32[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21},
                               {2, 3, 6, 7, 18, 19, 22, 23},
                               {8, 9, 12, 13, 24, 25, 28, 29},
                               {10, 11, 14, 15, 26, 27, 30, 31}};
static const int cs32[2][8] = {{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}};
static const int bsZ32[4][8] = {{24, 25, 28, 29, 8, 9, 12, 13},
                                {26, 27, 30, 31, 10, 11, 14, 15},
                                {16, 17, 20, 21, 0, 1, 4, 5},
                                {18, 19, 22, 23, 2, 3, 6, 7}};
static const int bs16[8][4] = {{0, 2, 8, 10},    {1, 3, 9, 11},    {4, 6, 12, 14},   {5, 7, 13, 15},
                               {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
static const int bs16S[8][4] = {{0, 2, 16, 18}, {1, 3, 17, 19}, {8, 10, 24, 26},  {9, 11, 25, 27},
                                {4, 6, 20, 22}, {5, 7, 21, 23}, {12, 14, 28, 30}, {13, 15, 29, 31}};
static const int bsZ16[8][4] = {{24, 26, 16, 18}, {25, 27, 17, 19}, {28, 30, 20, 22}, {29, 31, 21, 23},
                                {8, 10, 0, 2},    {9, 11, 1, 3},    {12, 14, 4, 6},   {13, 15, 5, 7}};
static const int bsZ16S[8][4] = {{24, 26, 8, 10},  {25, 27, 9, 11},  {16, 18, 0, 2}, {17, 19, 1, 3},
                                 {28, 30, 12, 14}, {29, 31, 13, 15}, {20, 22, 4, 6}, {21, 23, 5, 7}};
static const int cs16[2][16] = {{0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27},
                                {4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31}};
static const int bs8[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21},
                              {2, 3, 6, 7, 18, 19, 22, 23},
                              {8, 9, 12, 13, 24, 25, 28, 29},
                              {10, 11, 14, 15, 26, 27, 30, 31}};
static const int cw8[2][2][8] = {{{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}},
                                 {{8, 9, 12, 13, 0, 1, 4, 5}, {10, 11, 14, 15, 2, 3, 6, 7}}};
static const int bs4[8][4] = {{0, 2, 8, 10},    {1, 3, 9, 11},    {4, 6, 12, 14},   {5, 7, 13, 15},
                              {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};

static u32 off32[32][64], offZ32[32][64], off16[64][64], off16S[64][64], offZ16[64][64], offZ16S[64][64], off8[64][128],
    off4[128][128];

static void buildTables() {
    for (int y = 0; y < 32; y++)
        for (int x = 0; x < 64; x++) {
            u32 c = (y & 7) / 2 * 64 + 4 * cs32[y & 1][x & 7];
            off32[y][x] = bs32[y / 8][x / 8] * 256 + c;
            offZ32[y][x] = bsZ32[y / 8][x / 8] * 256 + c;
        }
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++) {
            u32 c = (y & 7) / 2 * 64 + 2 * cs16[y & 1][x & 15];
            off16[y][x] = bs16[y / 8][x / 16] * 256 + c;
            off16S[y][x] = bs16S[y / 8][x / 16] * 256 + c;
            offZ16[y][x] = bsZ16[y / 8][x / 16] * 256 + c;
            offZ16S[y][x] = bsZ16S[y / 8][x / 16] * 256 + c;
        }
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 128; x++) {
            int wx = x % 16, wy = y % 16, col = wy / 4;
            wy %= 4;
            u32 table = ((wy & 2) >> 1) ^ ((y / 4) & 1);
            u32 byte = ((wx & 8) >> 2) + ((wy & 2) >> 1);
            off8[y][x] = bs8[y / 16][x / 16] * 256 + col * 64 + cw8[table][wy & 1][wx & 7] * 4 + byte;
        }
    for (int y = 0; y < 128; y++)
        for (int x = 0; x < 128; x++) {
            int wx = x % 32, wy = y % 16, col = wy / 4;
            wy %= 4;
            u32 shift = (wx & 0x18) + ((wy & 2) << 1), nib = shift / 4;
            u32 sub = ((wy & 2) >> 1) ^ (col & 1);
            off4[y][x] =
                ((col * 64 + bs4[y / 16][x / 32] * 256 + cw8[sub][wy & 1][wx & 7] * 4) * 2) + nib;   // in nibbles
        }
}

// byte address (nibble address for T4) of pixel (x,y) in a buffer at block bp, width bw (x64 px)
static inline __attribute__((always_inline)) u32 pixAddr(u32 psm, u32 bp, u32 bw, u32 x, u32 y) {
    switch (psm) {
        case PSMCT32:
        case PSMCT24:
        case PSMT8H:
        case PSMT4HL:
        case PSMT4HH:
            return (bp * 256 + ((x >> 6) + (y >> 5) * bw) * 8192 + off32[y & 31][x & 63]) & 0x3fffff;
        case PSMZ32:
        case PSMZ24:
            return (bp * 256 + ((x >> 6) + (y >> 5) * bw) * 8192 + offZ32[y & 31][x & 63]) & 0x3fffff;
        case PSMCT16:
            return (bp * 256 + ((x >> 6) + (y >> 6) * bw) * 8192 + off16[y & 63][x & 63]) & 0x3fffff;
        case PSMCT16S:
            return (bp * 256 + ((x >> 6) + (y >> 6) * bw) * 8192 + off16S[y & 63][x & 63]) & 0x3fffff;
        case PSMZ16:
            return (bp * 256 + ((x >> 6) + (y >> 6) * bw) * 8192 + offZ16[y & 63][x & 63]) & 0x3fffff;
        case PSMZ16S:
            return (bp * 256 + ((x >> 6) + (y >> 6) * bw) * 8192 + offZ16S[y & 63][x & 63]) & 0x3fffff;
        case PSMT8:
            return (bp * 256 + ((x >> 7) + (y >> 6) * (bw >> 1)) * 8192 + off8[y & 63][x & 127]) & 0x3fffff;
        case PSMT4:
            return ((bp * 256 + ((x >> 7) + (y >> 7) * (bw >> 1)) * 8192) * 2 + off4[y & 127][x & 127]) & 0x7fffff;
    }
    return 0;
}

static inline __attribute__((always_inline)) u32 readPix(u32 psm, u32 bp, u32 bw, u32 x, u32 y) {
    u32 a = pixAddr(psm, bp, bw, x, y);
    switch (psm) {
        case PSMCT32:
        case PSMZ32:
            return *(u32 *)(vram + a);
        case PSMCT24:
        case PSMZ24:
            return *(u32 *)(vram + a) & 0xffffff;
        case PSMCT16:
        case PSMCT16S:
        case PSMZ16:
        case PSMZ16S:
            return *(u16 *)(vram + a);
        case PSMT8:
            return vram[a];
        case PSMT4:
            return (vram[a >> 1] >> ((a & 1) * 4)) & 15;
        case PSMT8H:
            return vram[a + 3];
        case PSMT4HL:
            return vram[a + 3] & 15;
        case PSMT4HH:
            return vram[a + 3] >> 4;
    }
    return 0;
}

static inline __attribute__((always_inline)) void writePix(u32 psm, u32 bp, u32 bw, u32 x, u32 y, u32 v) {
    u32 a = pixAddr(psm, bp, bw, x, y);
    switch (psm) {
        case PSMCT32:
        case PSMZ32:
            *(u32 *)(vram + a) = v;
            break;
        case PSMCT24:
        case PSMZ24:
            *(u16 *)(vram + a) = (u16)v;
            vram[a + 2] = (u8)(v >> 16);
            break;
        case PSMCT16:
        case PSMCT16S:
        case PSMZ16:
        case PSMZ16S:
            *(u16 *)(vram + a) = (u16)v;
            break;
        case PSMT8:
            vram[a] = (u8)v;
            break;
        case PSMT4: {
            u8 &b = vram[a >> 1];
            b = (a & 1) ? (b & 0x0f) | (v << 4) : (b & 0xf0) | (v & 15);
            break;
        }
        case PSMT8H:
            vram[a + 3] = (u8)v;
            break;
        case PSMT4HL:
            vram[a + 3] = (vram[a + 3] & 0xf0) | (v & 15);
            break;
        case PSMT4HH:
            vram[a + 3] = (vram[a + 3] & 0x0f) | (v << 4);
            break;
    }
}

static inline u32 bits(u64 v, int lo, int n) {
    return (u32)((v >> lo) & ((1ull << n) - 1));
}

// ------------------------------------------------------------------ batching
// Primitives are collected into a batch with immutable context snapshots and rasterized by a pool of
// threads, each owning 8-line screen bands (rows never share bytes, so bands cannot race).  Batches run
// strictly one after another, which is also how ordering barriers are made:
//   kick()   start the current batch (after the running one finishes); the parser keeps going
//   gsSync() additionally wait until all drawing has landed in local memory (before the CPU touches it)
struct Tex {
    u32 tbp, tbw, psm, tw, th, tcc, tfx, cpsm, csa, wms, wmt, minu, maxu, minv, maxv, ta0, ta1, aem;
    bool bilinear;
    const u32 *pal;   // resolved RGBA palette for indexed formats
};
struct Ctx;
// tex = (u|s, v|t, q, fog)
struct Span {
    __m128 col, dcol, tex, dtex;
    double z, dz;
    bool persp;
};
typedef void (*SpanFn)(const Ctx &, int y, int x0, int x1, const Span &);
struct Ctx {
    u32 fbp, fbw, fpsm, fbmsk, zbp, zpsm, zmsk;
    int scx0, scx1, scy0, scy1;
    u32 ate, atst, aref, afail, date, datm, zte, ztst;
    u32 abA, abB, abC, abD, fix, pabe, fba, colclamp;
    bool tme, abe, fge, fst, iip;
    Tex tex;
    u32 fogcol;
    const u32 *fOff, *zOff;
    bool z16;
    u32 zmax;
    SpanFn span;
};
struct Vtx {
    float x, y, z;
    float r, g, b, a;
    float s, t, q, u, v;
    float f;
};
struct Prim {
    const Ctx *c;
    u8 type, bands;
    Vtx v[3];
};
// 8 KB local-memory pages, split in two planes: 0-511 = low 24 bits of each word, 512-1023 = top byte.
// The game keeps 8H textures in the unused top byte of its 24-bit frame and Z buffers.
typedef std::bitset<1024> Pages;
static inline bool highPlane(u32 psm) {
    return psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH;
}
static inline bool lowPlane(u32 psm) {
    return psm == PSMCT24 || psm == PSMZ24;
}
struct Batch {
    std::vector<Prim> prims;
    std::deque<Ctx> ctxs;
    std::deque<std::array<u32, 256>> pals;
    Pages written, read;
    double pixels = 0;
    void clear() {
        prims.clear();
        ctxs.clear();
        pals.clear();
        written.reset();
        read.reset();
        pixels = 0;
    }
};
static Batch g_batch[2];
static Batch *cur = &g_batch[0], *g_running = &g_batch[1];
static Ctx *curCtx;                 // null: needs a new snapshot
static bool ctxFeedback;            // texture lies in the frame/Z buffer being drawn: barrier after every primitive
static bool palDirty = true;
static const u32 *lastPal;
static u64 lastPalKey;

static void rasterize(const Batch &b, u32 own);   // own: bitmask of the 8 interleaved bands

static std::atomic<int> g_nextBand{8}, g_doneBands{8}, g_sleepers{0};
static std::mutex g_poolMx;
static std::condition_variable g_poolCv;
static bool runBand() {
    if (g_nextBand.load(std::memory_order_relaxed) >= 8)
        return false;
    int b = g_nextBand.fetch_add(1);
    if (b >= 8)
        return false;
    rasterize(*g_running, 1u << b);
    g_doneBands.fetch_add(1);
    return true;
}
static void poolWorker() {
    for (;;) {
        bool got = false;
        for (int spin = 0; spin < 2000; spin++) {
            if (runBand()) {
                got = true;
                spin = 0;
            } else
                _mm_pause();
        }
        if (got)
            continue;
        std::unique_lock<std::mutex> lk(g_poolMx);
        g_sleepers++;
        g_poolCv.wait(lk, [] { return g_nextBand.load() < 8; });
        g_sleepers--;
    }
}
static void startPool() {
    int n = std::clamp((int)std::thread::hardware_concurrency() - 1, 1, 7);
    for (int k = 0; k < n; k++)
        std::thread(poolWorker).detach();
}
static bool poolIdle() {
    return g_doneBands.load() >= 8;
}
static void poolWait() {
    while (runBand()) {
    }
    while (!poolIdle())
        _mm_pause();
}
static u64 g_kicks, g_syncs, g_why[6];   // why: target change, texture-after-draw, feedback, full, upload, clut
static void kick() {
    if (cur->prims.empty())
        return;
    poolWait();
    std::swap(cur, g_running);
    cur->clear();
    curCtx = nullptr;
    palDirty = true;
    g_kicks++;
    // not worth waking anyone
    if (g_running->pixels < 3000) {
        rasterize(*g_running, 0xff);
        return;
    }
    g_doneBands.store(0);
    g_nextBand.store(0);
    if (g_sleepers.load()) {
        {
            std::lock_guard<std::mutex> lk(g_poolMx);
        }
        g_poolCv.notify_all();
    }
}
static void gsSync() {
    g_syncs++;
    kick();
    poolWait();
}
// pages touched by a buffer (bp in 256-byte blocks) from row y0 to y1
static Pages bufPages(u32 bp, u32 bw, u32 psm, u32 y0, u32 y1) {
    Pages p;
    u32 ph, perRow = std::max(bw, 1u);
    switch (psm) {
        case PSMT8:
            ph = 64;
            perRow = std::max(bw >> 1, 1u);
            break;
        case PSMT4:
            ph = 128;
            perRow = std::max(bw >> 1, 1u);
            break;
        case PSMCT16:
        case PSMCT16S:
        case PSMZ16:
        case PSMZ16S:
            ph = 64;
            break;
        default:
            ph = 32;
    }
    u32 a = (bp >> 5) + y0 / ph * perRow, e = ((bp + 31) >> 5) + (y1 / ph + 1) * perRow;
    if (e - a >= 512) {
        p.set();
        return p;
    }
    for (; a < e; a++) {
        if (!highPlane(psm))
            p.set(a & 511);
        if (!lowPlane(psm))
            p.set((a & 511) + 512);
    }
    return p;
}

// ------------------------------------------------------------------ CLUT
static void loadClut(u64 tex0) {
    u32 psm = bits(tex0, 20, 6), cbp = bits(tex0, 37, 14), cpsm = bits(tex0, 51, 4), csm = bits(tex0, 55, 1),
        csa = bits(tex0, 56, 5), cld = bits(tex0, 61, 3);
    bool t4 = psm == PSMT4 || psm == PSMT4HL || psm == PSMT4HH, t8 = psm == PSMT8 || psm == PSMT8H;
    if (!t4 && !t8)
        return;
    switch (cld) {
        case 0:
            return;
        case 1:
            break;
        case 2:
            cbp0 = cbp;
            break;
        case 3:
            cbp1 = cbp;
            break;
        case 4:
            if (cbp == cbp0)
                return;
            cbp0 = cbp;
            break;
        case 5:
            if (cbp == cbp1)
                return;
            cbp1 = cbp;
            break;
        default:
            return;
    }
    u32 page = (cbp >> 5) & 511;
    if (cur->written[page] || cur->written[page + 512] ||
        (!poolIdle() && (g_running->written[page] || g_running->written[page + 512]))) {
        g_why[5]++;
        gsSync();
    }
    u32 cfmt = (cpsm == 0) ? PSMCT32 : (cpsm == 2 ? PSMCT16 : PSMCT16S);
    u32 n = t4 ? 16 : 256, base = t4 ? (cfmt == PSMCT32 ? (csa & 15) * 16 : csa * 16) : 0;
    u64 texclut = R[0x1c];
    for (u32 i = 0; i < n; i++) {
        u32 x, y, bw = 1;
        if (csm) {
            x = bits(texclut, 6, 6) * 16 + i;
            y = bits(texclut, 12, 10);
            bw = bits(texclut, 0, 6);
        } else if (t4) {
            x = i & 7;
            y = i >> 3;
        } else {
            u32 j = (i & 0xe7) | ((i & 8) << 1) | ((i & 0x10) >> 1);
            x = j & 15;
            y = j >> 4;
        }
        u32 v = readPix(cfmt, cbp, bw, x, y), &e = clut[(base + i) & 511];
        if (e != v) {
            e = v;
            palDirty = true;
            curCtx = nullptr;
        }
    }
}

// ------------------------------------------------------------------ texture sampling
#define GAI static inline __attribute__((always_inline))
static inline u32 expand16(u32 c, const Tex &t) {
    u32 r = (c & 0x1f) << 3, g = ((c >> 5) & 0x1f) << 3, b = ((c >> 10) & 0x1f) << 3;
    u32 a = (c & 0x8000) ? t.ta1 : ((t.aem && !(c & 0x7fff)) ? 0 : t.ta0);
    return r | (g << 8) | (b << 16) | (a << 24);
}
GAI int wrapc(int c, u32 size, u32 mode, u32 mn, u32 mx) {
    switch (mode) {
        case 0:
            return c & (size - 1);
        case 1:
            return std::clamp(c, 0, (int)size - 1);
        case 2:
            return std::max(std::min(c, (int)mx), (int)mn);
        default:
            return (int)((c & mn) | mx);
    }
}
enum { TK_NONE, TK_T8, TK_T4, TK_32, TK_T8H, TK_ANY };
template <int TK> GAI u32 fetch(const Tex &t, int u, int v) {   // wrapped coordinates
    switch (TK) {
        case TK_T8:
            return t.pal[vram[pixAddr(PSMT8, t.tbp, t.tbw, u, v)]];
        case TK_T4: {
            u32 a = pixAddr(PSMT4, t.tbp, t.tbw, u, v);
            return t.pal[(vram[a >> 1] >> ((a & 1) * 4)) & 15];
        }
        case TK_T8H:
            return t.pal[vram[pixAddr(PSMCT32, t.tbp, t.tbw, u, v) + 3]];
        case TK_32:
            return *(u32 *)(vram + pixAddr(PSMCT32, t.tbp, t.tbw, u, v));
    }
    u32 raw = readPix(t.psm, t.tbp, t.tbw, u, v);
    switch (t.psm) {
        case PSMCT32:
        case PSMZ32:
            return raw;
        case PSMCT24:
        case PSMZ24:
            return raw | ((t.aem && !raw) ? 0 : t.ta0 << 24);
        case PSMCT16:
        case PSMCT16S:
        case PSMZ16:
        case PSMZ16S:
            return expand16(raw, t);
        default:
            return t.pal[raw & 255];
    }
}
template <int TK, bool BIL> GAI __m128i sampleTex(const Tex &t, __m128 uv) {   // -> 4 x 32-bit RGBA
    const u32 w = 1u << t.tw, h = 1u << t.th;
    auto WU = [&](int c) __attribute__((always_inline)) {
        return wrapc(c, w, t.wms, t.minu, t.maxu);
    };
    auto WV = [&](int c) __attribute__((always_inline)) {
        return wrapc(c, h, t.wmt, t.minv, t.maxv);
    };
    if (!BIL) {
        __m128i i = _mm_cvttps_epi32(_mm_floor_ps(uv));
        return _mm_cvtepu8_epi32(
            _mm_cvtsi32_si128((int)fetch<TK>(t, WU(_mm_cvtsi128_si32(i)), WV(_mm_extract_epi32(i, 1)))));
    }
    uv = _mm_sub_ps(uv, _mm_set1_ps(0.5f));
    __m128 fl = _mm_floor_ps(uv);
    __m128i i = _mm_cvttps_epi32(fl), fr = _mm_cvttps_epi32(_mm_mul_ps(_mm_sub_ps(uv, fl), _mm_set1_ps(128.0f)));
    int iu = _mm_cvtsi128_si32(i), iv = _mm_extract_epi32(i, 1);
    int u0 = WU(iu), u1 = WU(iu + 1), v0 = WV(iv), v1 = WV(iv + 1);
    __m128i a =
        _mm_cvtepu8_epi16(_mm_insert_epi32(_mm_cvtsi32_si128((int)fetch<TK>(t, u0, v0)), (int)fetch<TK>(t, u1, v0), 1));
    __m128i b =
        _mm_cvtepu8_epi16(_mm_insert_epi32(_mm_cvtsi32_si128((int)fetch<TK>(t, u0, v1)), (int)fetch<TK>(t, u1, v1), 1));
    a = _mm_add_epi16(
        a, _mm_srai_epi16(_mm_mullo_epi16(_mm_sub_epi16(b, a), _mm_set1_epi16((short)_mm_extract_epi32(fr, 1))), 7));
    b = _mm_unpackhi_epi64(a, a);
    a = _mm_add_epi16(
        a, _mm_srai_epi16(_mm_mullo_epi16(_mm_sub_epi16(b, a), _mm_set1_epi16((short)_mm_cvtsi128_si32(fr))), 7));
    return _mm_cvtepi16_epi32(a);
}

// ------------------------------------------------------------------ span: the pixel pipeline
template <int TK, bool BIL, bool F16> static void spanT(const Ctx &c, int y, int x0, int x1, const Span &s) {
    if (c.zte && c.ztst == 0)
        return;
    const Tex &t = c.tex;
    const u32 *fo = c.fOff + (F16 ? (y & 63) : (y & 31)) * 64, *zo = c.zOff + (c.z16 ? (y & 63) : (y & 31)) * 64;
    const u32 fbase = c.fbp * 256 + (F16 ? y >> 6 : y >> 5) * c.fbw * 8192,
              zbase = c.zbp * 256 + (c.z16 ? y >> 6 : y >> 5) * c.fbw * 8192;
    const bool zread = c.zte && c.ztst > 1, f24 = c.fpsm == PSMCT24 || c.fpsm == PSMZ24;
    const __m128i c255 = _mm_set1_epi32(255), zero = _mm_setzero_si128();
    const __m128i fogc = _mm_cvtepu8_epi32(_mm_cvtsi32_si128((int)c.fogcol));
    __m128 col = s.col;
    double z = s.z;
    for (int x = x0; x <= x1; x++, col = _mm_add_ps(col, s.dcol), z += s.dz) {
        // depth
        u32 zi = 0, za = 0;
        if (c.zte) {
            zi = z <= 0 ? 0 : z >= (double)c.zmax ? c.zmax : (u32)(s64)z;
            za = (zbase + (x >> 6) * 8192 + zo[x & 63]) & 0x3fffff;
            if (zread) {
                u32 dz = c.z16 ? *(u16 *)(vram + za) : *(u32 *)(vram + za) & c.zmax;
                if (c.ztst == 2 ? zi < dz : zi <= dz)
                    continue;
            }
        }
        // shade
        __m128i ci = _mm_min_epi32(_mm_max_epi32(_mm_cvttps_epi32(col), zero), c255);
        __m128 tx = _mm_add_ps(s.tex, _mm_mul_ps(s.dtex, _mm_set1_ps((float)(x - x0))));
        if (TK != TK_NONE) {
            __m128 uv = tx;
            if (s.persp) {
                float q = _mm_cvtss_f32(_mm_movehl_ps(tx, tx));
                if (q == 0)
                    q = 1e-10f;
                uv = _mm_mul_ps(tx, _mm_set1_ps(1.0f / q));
            }
            __m128i tc = sampleTex<TK, BIL>(t, uv), o, ca = _mm_shuffle_epi32(ci, 0xff);
            switch (t.tfx) {
                case 0:
                    o = _mm_srai_epi32(_mm_mullo_epi32(tc, ci), 7);
                    break;
                case 1:
                    o = tc;
                    break;
                case 2:
                    o = _mm_add_epi32(_mm_blend_epi16(_mm_srai_epi32(_mm_mullo_epi32(tc, ci), 7), tc, 0xc0), ca);
                    break;
                default:
                    o = _mm_blend_epi16(_mm_add_epi32(_mm_srai_epi32(_mm_mullo_epi32(tc, ci), 7), ca), tc, 0xc0);
                    break;
            }
            if (!t.tcc)
                o = _mm_blend_epi16(o, ci, 0xc0);
            ci = _mm_min_epi32(o, c255);
        }
        const int a = _mm_extract_epi32(ci, 3);
        // alpha test
        bool fbw = true, zbw = c.zte && !c.zmsk, aw = true;
        if (c.ate) {
            bool pass;
            const int ref = (int)c.aref;
            switch (c.atst) {
                case 0:
                    pass = false;
                    break;
                case 1:
                    pass = true;
                    break;
                case 2:
                    pass = a < ref;
                    break;
                case 3:
                    pass = a <= ref;
                    break;
                case 4:
                    pass = a == ref;
                    break;
                case 5:
                    pass = a >= ref;
                    break;
                case 6:
                    pass = a > ref;
                    break;
                default:
                    pass = a != ref;
                    break;
            }
            if (!pass)
                switch (c.afail) {
                    case 0:
                        continue;
                    case 1:
                        zbw = false;
                        break;
                    case 2:
                        fbw = false;
                        break;
                    case 3:
                        zbw = false;
                        aw = false;
                        break;
                }
        }
        u32 fa = (fbase + (x >> 6) * 8192 + fo[x & 63]) & 0x3fffff;
        u32 d = F16 ? *(u16 *)(vram + fa) : *(u32 *)(vram + fa);
        if (c.date && !f24 && ((F16 ? (d >> 15) : (d >> 31)) & 1) != c.datm)
            continue;
        if (fbw) {
            if (c.fge) {
                int f = (int)_mm_cvtss_f32(_mm_shuffle_ps(tx, tx, 0xff));
                f = f < 0 ? 0 : f > 255 ? 255 : f;
                __m128i m = _mm_srai_epi32(_mm_add_epi32(_mm_mullo_epi32(ci, _mm_set1_epi32(f)),
                                                         _mm_mullo_epi32(fogc, _mm_set1_epi32(255 - f))),
                                           8);
                ci = _mm_blend_epi16(m, ci, 0xc0);
            }
            if (c.abe && !(c.pabe && !(a & 0x80))) {
                __m128i dc;
                int da;
                if (F16) {
                    dc = _mm_setr_epi32((d & 0x1f) << 3, ((d >> 5) & 0x1f) << 3, ((d >> 10) & 0x1f) << 3, 0);
                    da = (d & 0x8000) ? 0x80 : 0;
                } else {
                    dc = _mm_cvtepu8_epi32(_mm_cvtsi32_si128((int)d));
                    da = f24 ? 0x80 : (int)(d >> 24);
                }
                const __m128i opt[4] = {ci, dc, zero, zero};
                int cc = c.abC == 0 ? a : c.abC == 1 ? da : (int)c.fix;
                __m128i m =
                    _mm_srai_epi32(_mm_mullo_epi32(_mm_sub_epi32(opt[c.abA], opt[c.abB]), _mm_set1_epi32(cc)), 7);
                ci = _mm_blend_epi16(_mm_add_epi32(m, opt[c.abD]), ci, 0xc0);
            }
            if (!c.colclamp)
                ci = _mm_and_si128(ci, c255);
            __m128i p = _mm_packs_epi32(ci, ci);
            u32 out = (u32)_mm_cvtsi128_si32(_mm_packus_epi16(p, p)), msk = c.fbmsk;
            if (c.fba)
                out |= 0x80000000u;
            if (!aw)
                msk |= F16 ? 0x80000000u : 0xff000000u;
            if (f24)
                msk |= 0xff000000u;
            if (F16) {
                out = ((out >> 3) & 0x1f) | ((out >> 6) & 0x3e0) | ((out >> 9) & 0x7c00) | ((out >> 16) & 0x8000);
                u32 m16 = ((msk >> 3) & 0x1f) | ((msk >> 6) & 0x3e0) | ((msk >> 9) & 0x7c00) | ((msk >> 16) & 0x8000);
                *(u16 *)(vram + fa) = (u16)((out & ~m16) | (d & m16));
            } else if (f24) {
                out = (out & ~msk) | (d & msk);
                *(u16 *)(vram + fa) = (u16)out;
                vram[fa + 2] = (u8)(out >> 16);
            } else
                *(u32 *)(vram + fa) = (out & ~msk) | (d & msk);
        }
        if (zbw) {
            if (c.z16)
                *(u16 *)(vram + za) = (u16)zi;
            else if (c.zmax == 0xffffff) {
                *(u16 *)(vram + za) = (u16)zi;
                vram[za + 2] = (u8)(zi >> 16);
            } else
                *(u32 *)(vram + za) = zi;
        }
    }
}
template <bool F16> static SpanFn pickSpan(int tk, bool bil) {
    switch (tk) {
        case TK_T8:
            return bil ? spanT<TK_T8, true, F16> : spanT<TK_T8, false, F16>;
        case TK_T4:
            return bil ? spanT<TK_T4, true, F16> : spanT<TK_T4, false, F16>;
        case TK_32:
            return bil ? spanT<TK_32, true, F16> : spanT<TK_32, false, F16>;
        case TK_T8H:
            return bil ? spanT<TK_T8H, true, F16> : spanT<TK_T8H, false, F16>;
        case TK_ANY:
            return bil ? spanT<TK_ANY, true, F16> : spanT<TK_ANY, false, F16>;
    }
    return spanT<TK_NONE, false, F16>;
}

// ------------------------------------------------------------------ graphics card backend (gs_hw.cpp)
static bool g_hw;
// What each 256-byte block of local memory holds, as a hash of the upload that filled it: textures are looked up by content
// without reading texels.  Two planes, like Pages: [0] = low 24 bits, [1] = top byte.
static u64 g_blk[2][16384];
static u64 mix(u64 h, u64 v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h *= 0xff51afd7ed558ccdull;
    return h ^ (h >> 32);
}
static u64 hashBytes(u64 h, const u8 *p, u32 n) {
    u64 v;
    for (; n >= 8; n -= 8, p += 8) {
        memcpy(&v, p, 8);
        h = (h ^ v) * 0x9fb21c651e98df25ull;
        h ^= h >> 29;
    }
    if (n) {
        v = 0;
        memcpy(&v, p, n);
        h = (h ^ v) * 0x9fb21c651e98df25ull;
        h ^= h >> 29;
    }
    return h;
}
static void blkSize(u32 psm, u32 &w, u32 &h) {
    switch (psm) {
        case PSMT8:
            w = 16;
            h = 16;
            break;
        case PSMT4:
            w = 32;
            h = 16;
            break;
        case PSMCT16:
        case PSMCT16S:
        case PSMZ16:
        case PSMZ16S:
            w = 16;
            h = 8;
            break;
        default:
            w = 8;
            h = 8;
    }
}
static inline u32 blkOf(u32 psm, u32 bp, u32 bw, u32 x, u32 y) {
    return (pixAddr(psm, bp, bw, x, y) >> (psm == PSMT4 ? 9 : 8)) & 16383;
}
static void hwBlocks(u32 psm, u32 bp, u32 bw, u32 x, u32 y, u32 w, u32 h, u64 hash) {   // an upload landed
    u32 sw, sh, lo = 16383, hi = 0;
    blkSize(psm, sw, sh);
    for (u32 yy = y & ~(sh - 1); yy < y + h; yy += sh)
        for (u32 xx = x & ~(sw - 1); xx < x + w; xx += sw) {
            u32 b = blkOf(psm, bp, bw, xx & 2047, yy & 2047);
            u64 v = mix(hash, (u64)yy << 32 | xx);
            if (x || y || highPlane(psm) || ((xx + sw > x + w) | (yy + sh > y + h)))
                v = mix(v, g_blk[highPlane(psm)][b]);   // maybe only part of the block
            if (!highPlane(psm))
                g_blk[0][b] = v;
            if (!lowPlane(psm))
                g_blk[1][b] = v;
            lo = std::min(lo, b);
            hi = std::max(hi, b);
        }
    hw_upload_range(lo, hi, highPlane(psm), bp, bw, psm);
}
void gs_decode_frame(u32 psm, u32 bp, u32 bw, int x0, int y0, int w, int h, u32 *out) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            u32 c = readPix(psm, bp, bw, x0 + x, y0 + y);
            if (psm == PSMCT16 || psm == PSMCT16S)
                c = (c & 0x1f) << 3 | (c >> 5 & 0x1f) << 11 | (c >> 10 & 0x1f) << 19;
            out[y * w + x] = c;
        }
}
template <u32 PSM> static void decodeIdx(const Tex &t, u32 *out) {
    const u32 w = 1u << t.tw, h = 1u << t.th;
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++)
            *out++ = t.pal[readPix(PSM, t.tbp, t.tbw, x, y)];
}
static HwTex *hwTexture(const Tex &t, u64 palHash) {
    const u32 w = 1u << t.tw, h = 1u << t.th;
    u32 sw, sh;
    blkSize(t.psm, sw, sh);
    u64 key = mix(mix((u64)t.psm | t.tw << 8 | t.th << 16 | (u64)t.tbw << 24, palHash),
                  (u64)t.ta0 | t.ta1 << 8 | t.aem << 16);
    const u64 *blk = g_blk[highPlane(t.psm)];
    for (u32 y = 0; y < h; y += sh)
        for (u32 x = 0; x < w; x += sw)
            key = mix(key, blk[blkOf(t.psm, t.tbp, t.tbw, x, y)]);
    if (HwTex *x = hw_tex_find(key))
        return x;
    static std::vector<u32> px;
    px.resize((size_t)w * h);
    u32 *o = px.data();
    switch (t.psm) {
        case PSMT8:
            decodeIdx<PSMT8>(t, o);
            break;
        case PSMT4:
            decodeIdx<PSMT4>(t, o);
            break;
        case PSMT8H:
            decodeIdx<PSMT8H>(t, o);
            break;
        default:
            for (u32 y = 0; y < h; y++)
                for (u32 x = 0; x < w; x++)
                    *o++ = fetch<TK_ANY>(t, x, y);
    }
    return hw_tex_make(key, px.data(), (int)w, (int)h);
}
static u64 g_xHash;
static bool g_xOpen;   // the upload in progress
static struct {
    u32 psm, bp, bw, x, y, w, h;
} g_xInfo;
static void hwUploadEnd() {
    if (!g_xOpen)
        return;
    g_xOpen = false;
    hwBlocks(g_xInfo.psm, g_xInfo.bp, g_xInfo.bw, g_xInfo.x, g_xInfo.y, g_xInfo.w, g_xInfo.h, g_xHash);
}

// ------------------------------------------------------------------ census (RK_GSCENSUS=1: what the game asks of the GS, gs_census.txt)
static const bool g_census = getenv("RK_GSCENSUS") != nullptr;
static std::map<std::string, u64> g_cen;
static void cen(const char *fmt, ...) {
    char b[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    g_cen[b]++;
}
static void cenWrite() {
    if (FILE *f = fopen("gs_census.txt", "w")) {
        for (auto &k : g_cen)
            fprintf(f, "%10llu %s\n", (unsigned long long)k.second, k.first.c_str());
        fclose(f);
    }
}

// ------------------------------------------------------------------ drawing context
static u64 curPrim;   // effective PRIM (PRIM or PRMODE per PRMODECONT)

static void newCtx() {
    const u64 prim = curPrim;
    Ctx C = {};
    int c = bits(prim, 9, 1);
    u64 frame = R[0x4c + c], zbuf = R[0x4e + c], test = R[0x47 + c], alpha = R[0x42 + c], sc = R[0x40 + c];
    u64 tex0 = R[0x06 + c], clamp = R[0x08 + c], tex1 = R[0x14 + c], texa = R[0x3b];
    C.fbp = bits(frame, 0, 9) * 32;
    C.fbw = bits(frame, 16, 6);
    C.fpsm = bits(frame, 24, 6);
    C.fbmsk = (u32)(frame >> 32);
    C.zbp = bits(zbuf, 0, 9) * 32;
    C.zpsm = bits(zbuf, 24, 4) | 0x30;
    C.zmsk = bits(zbuf, 32, 1);
    C.scx0 = bits(sc, 0, 11);
    C.scx1 = bits(sc, 16, 11);
    C.scy0 = bits(sc, 32, 11);
    C.scy1 = bits(sc, 48, 11);
    C.ate = bits(test, 0, 1);
    C.atst = bits(test, 1, 3);
    C.aref = bits(test, 4, 8);
    C.afail = bits(test, 12, 2);
    C.date = bits(test, 14, 1);
    C.datm = bits(test, 15, 1);
    C.zte = bits(test, 16, 1);
    C.ztst = bits(test, 17, 2);
    C.abA = bits(alpha, 0, 2);
    C.abB = bits(alpha, 2, 2);
    C.abC = bits(alpha, 4, 2);
    C.abD = bits(alpha, 6, 2);
    C.fix = bits(alpha, 32, 8);
    C.pabe = bits(R[0x49], 0, 1);
    C.fba = bits(R[0x4a + c], 0, 1);
    C.colclamp = bits(R[0x46], 0, 1);
    C.tme = bits(prim, 4, 1);
    C.fge = bits(prim, 5, 1);
    C.abe = bits(prim, 6, 1);
    C.fst = bits(prim, 8, 1);
    C.iip = bits(prim, 3, 1);
    Tex &t = C.tex;
    t.tbp = bits(tex0, 0, 14);
    t.tbw = bits(tex0, 14, 6);
    t.psm = bits(tex0, 20, 6);
    t.tw = std::min(bits(tex0, 26, 4), 10u);
    t.th = std::min(bits(tex0, 30, 4), 10u);
    t.tcc = bits(tex0, 34, 1);
    t.tfx = bits(tex0, 35, 2);
    t.cpsm = bits(tex0, 51, 4);
    t.csa = bits(tex0, 56, 5);
    t.wms = bits(clamp, 0, 2);
    t.wmt = bits(clamp, 2, 2);
    t.minu = bits(clamp, 4, 10);
    t.maxu = bits(clamp, 14, 10);
    t.minv = bits(clamp, 24, 10);
    t.maxv = bits(clamp, 34, 10);
    t.ta0 = bits(texa, 0, 8);
    t.aem = bits(texa, 15, 1);
    t.ta1 = bits(texa, 32, 8);
    t.bilinear = bits(tex1, 5, 1);
    C.fogcol = (u32)R[0x3d] & 0xffffff;

    bool f16 = false;
    switch (C.fpsm) {
        case PSMCT16:
            C.fOff = off16[0];
            f16 = true;
            break;
        case PSMCT16S:
            C.fOff = off16S[0];
            f16 = true;
            break;
        case PSMZ16:
            C.fOff = offZ16[0];
            f16 = true;
            break;
        case PSMZ16S:
            C.fOff = offZ16S[0];
            f16 = true;
            break;
        case PSMZ32:
        case PSMZ24:
            C.fOff = offZ32[0];
            break;
        default:
            C.fOff = off32[0];
    }
    switch (C.zpsm) {
        case PSMZ16:
            C.zOff = offZ16[0];
            C.z16 = true;
            C.zmax = 0xffff;
            break;
        case PSMZ16S:
            C.zOff = offZ16S[0];
            C.z16 = true;
            C.zmax = 0xffff;
            break;
        case PSMZ24:
            C.zOff = offZ32[0];
            C.zmax = 0xffffff;
            break;
        default:
            C.zOff = offZ32[0];
            C.zmax = 0xffffffffu;
    }
    int tk = TK_NONE;
    if (C.tme)
        tk = t.psm == PSMT8     ? TK_T8
             : t.psm == PSMT4   ? TK_T4
             : t.psm == PSMCT32 ? TK_32
             : t.psm == PSMT8H  ? TK_T8H
                                : TK_ANY;
    C.span = f16 ? pickSpan<true>(tk, t.bilinear) : pickSpan<false>(tk, t.bilinear);

    if (g_hw) {
        hwUploadEnd();
        HwDraw d = {};
        d.fbp = C.fbp;
        d.fbw = C.fbw;
        d.fpsm = C.fpsm;
        d.fbmsk = C.fbmsk;
        d.zbp = C.zbp;
        d.zpsm = C.zpsm;
        d.zmsk = C.zmsk || !C.zte;
        d.ztst = C.zte ? C.ztst : 1;
        d.ate = C.ate;
        d.atst = C.atst;
        d.aref = C.aref;
        d.abe = C.abe;
        d.abA = C.abA;
        d.abB = C.abB;
        d.abC = C.abC;
        d.abD = C.abD;
        d.fix = C.fix;
        d.fge = C.fge;
        d.fogcol = C.fogcol;
        d.scx0 = C.scx0;
        d.scx1 = C.scx1;
        d.scy0 = C.scy0;
        d.scy1 = C.scy1;
        if (C.tme) {
            d.tme = true;
            d.tfx = t.tfx;
            d.tcc = t.tcc;
            d.wms = t.wms;
            d.wmt = t.wmt;
            d.mip = bits(tex1, 6, 3) >= 2;
            d.tw = 1u << t.tw;
            d.th = 1u << t.th;
            d.u0 = (t.minu + 0.5f) / d.tw;
            d.u1 = (t.maxu + 0.5f) / d.tw;
            d.v0 = (t.minv + 0.5f) / d.th;
            d.v1 = (t.maxv + 0.5f) / d.th;
            if (t.wms == 3 || t.wmt == 3) {
                static int n = 0;
                if (n++ < 3)
                    rt_log("[gs] region repeat not supported on the graphics card\n");
            }
            if ((t.psm == PSMCT32 || t.psm == PSMCT24) && t.tbp != C.fbp && hw_rt_usable(t.tbp, t.tbw)) {
                d.fromRt = true;
                d.rtBp = t.tbp;
                d.rtTa = t.psm == PSMCT24 ? t.ta0 / 255.0f : -1.0f;
            } else {
                bool i4 = t.psm == PSMT4 || t.psm == PSMT4HL || t.psm == PSMT4HH,
                     i8 = t.psm == PSMT8 || t.psm == PSMT8H;
                static u32 pal[256];
                static u64 palHash = 0;
                u64 ph = 0;
                if (i4 || i8) {
                    u64 key = (u64)i4 | (u64)t.cpsm << 1 | (u64)t.csa << 8 | (u64)t.ta0 << 16 | (u64)t.ta1 << 24 |
                              (u64)t.aem << 32;
                    if (palDirty || key != lastPalKey) {
                        u32 base = i4 ? (t.cpsm == 0 ? (t.csa & 15) * 16 : t.csa * 16) : 0, n = i4 ? 16 : 256;
                        for (u32 k = 0; k < n; k++) {
                            u32 v = clut[(base + k) & 511];
                            pal[k] = t.cpsm == 0 ? v : expand16(v, t);
                        }
                        palHash = hashBytes(n, (const u8 *)pal, n * 4);
                        lastPalKey = key;
                        palDirty = false;
                    }
                    t.pal = pal;
                    ph = palHash;
                }
                d.tex = hwTexture(t, ph);
            }
        }
        static Ctx hwCtx;
        hwCtx = C;
        curCtx = &hwCtx;
        hw_set(d);
        return;
    }

    // ordering: a different target, or a texture drawn to earlier in this batch, needs a barrier
    const u32 y0 = std::min(C.scy0, C.scy1), y1 = std::max(C.scy0, C.scy1);
    Pages target = bufPages(C.fbp, C.fbw, C.fpsm, y0, y1), tex;
    if (C.zte)
        target |= bufPages(C.zbp, C.fbw, C.zpsm, y0, y1);
    static u64 lastFrame;
    u64 fk = C.fbp | (u64)C.fbw << 14 | (u64)C.fpsm << 20 | (u64)C.zbp << 26 | (u64)C.zpsm << 40;
    if (fk != lastFrame) {
        g_why[0]++;
        kick();
        lastFrame = fk;
    }
    ctxFeedback = false;
    if (C.tme) {
        tex = bufPages(t.tbp, t.tbw, t.psm, 0, (1u << t.th) - 1);
        if ((tex & cur->written).any()) {
            g_why[1]++;
            kick();
        }
        ctxFeedback = (!highPlane(t.psm) && target[(t.tbp >> 5) & 511]) ||
                      (!lowPlane(t.psm) && target[((t.tbp >> 5) & 511) + 512]);
    }
    bool t4 = t.psm == PSMT4 || t.psm == PSMT4HL || t.psm == PSMT4HH, t8 = t.psm == PSMT8 || t.psm == PSMT8H;
    if (C.tme && (t4 || t8)) {
        u64 key = (u64)t4 | (u64)t.cpsm << 1 | (u64)t.csa << 8 | (u64)t.ta0 << 16 | (u64)t.ta1 << 24 | (u64)t.aem << 32;
        if (palDirty || key != lastPalKey) {
            cur->pals.emplace_back();
            auto &p = cur->pals.back();
            u32 base = t4 ? (t.cpsm == 0 ? (t.csa & 15) * 16 : t.csa * 16) : 0;
            for (u32 k = 0; k < (t4 ? 16u : 256u); k++) {
                u32 v = clut[(base + k) & 511];
                p[k] = t.cpsm == 0 ? v : expand16(v, t);
            }
            lastPal = p.data();
            lastPalKey = key;
            palDirty = false;
        }
        t.pal = lastPal;
    }
    cur->written |= target;
    cur->read |= tex;
    if (g_census) {
        cen("target fbp %x w %u psm %x msk %08x | zbp %x psm %x zmsk %u | sc %d-%d,%d-%d", C.fbp, C.fbw, C.fpsm,
            C.fbmsk, C.zbp, C.zpsm, C.zmsk, C.scx0, C.scx1, C.scy0, C.scy1);
        if (C.abe)
            cen("blend A%u B%u C%u D%u fix %02x pabe %u clamp %u fpsm %x", C.abA, C.abB, C.abC, C.abD, C.fix, C.pabe,
                C.colclamp, C.fpsm);
        cen("test ate %u atst %u aref %02x afail %u date %u/%u zte %u ztst %u fba %u", C.ate, C.atst, C.aref, C.afail,
            C.date, C.datm, C.zte, C.ztst, C.fba);
        if (C.tme) {
            cen("tex psm %x tfx %u tcc %u wrap %u%u bil %u fst %u mmin %u mxl %u ta0 %02x ta1 %02x aem %u cpsm %x",
                t.psm, t.tfx, t.tcc, t.wms, t.wmt, t.bilinear, C.fst, bits(tex1, 6, 3), bits(tex1, 2, 3), t.ta0, t.ta1,
                t.aem, t.cpsm);
            if (ctxFeedback)
                cen("FEEDBACK tbp %x psm %x on fbp %x", t.tbp, t.psm, C.fbp);
            static std::map<u32, u32> targets;
            targets[C.fbp] = C.fpsm;
            targets[C.zbp] = C.zpsm;
            auto it = targets.find(t.tbp);
            if (it != targets.end())
                cen("TEX FROM TARGET tbp %x w %u psm %x size %ux%u (target psm %x) drawn to fbp %x abe %u", t.tbp,
                    t.tbw, t.psm, 1u << t.tw, 1u << t.th, it->second, C.fbp, C.abe);
        }
    }
    cur->ctxs.push_back(C);
    curCtx = &cur->ctxs.back();
}

// ------------------------------------------------------------------ primitives (run on the pool threads)
static void drawTriangle(const Ctx &C, const Vtx &a, const Vtx &b, const Vtx &c, u32 own) {
    double area = (double)(b.x - a.x) * (c.y - a.y) - (double)(b.y - a.y) * (c.x - a.x);
    int minx = std::max((int)ceilf(std::min({a.x, b.x, c.x})), C.scx0),
        maxx = std::min((int)floorf(std::max({a.x, b.x, c.x})), C.scx1);
    int miny = std::max((int)ceilf(std::min({a.y, b.y, c.y})), C.scy0),
        maxy = std::min((int)floorf(std::max({a.y, b.y, c.y})), C.scy1);
    const Vtx *V[3] = {&a, &b, &c};
    double ex[3], ey[3], ec[3];
    bool tl[3];   // edge i is opposite vertex i
    for (int i = 0; i < 3; i++) {
        const Vtx &p = *V[(i + 1) % 3], &q = *V[(i + 2) % 3];
        ex[i] = -(q.y - p.y);
        ey[i] = (q.x - p.x);
        ec[i] = -(ex[i] * p.x + ey[i] * p.y);
        if (area < 0) {
            ex[i] = -ex[i];
            ey[i] = -ey[i];
            ec[i] = -ec[i];
        }
        tl[i] = (ex[i] > 0) || (ex[i] == 0 && ey[i] > 0);
    }
    // attribute planes relative to vertex a
    const double inv = 1.0 / area;
    const __m128 bx = _mm_set1_ps((float)((c.y - a.y) * inv)), cx = _mm_set1_ps((float)(-(b.y - a.y) * inv));
    const __m128 by = _mm_set1_ps((float)(-(c.x - a.x) * inv)), cy = _mm_set1_ps((float)((b.x - a.x) * inv));
    auto grad = [&](__m128 va, __m128 vb, __m128 vc, __m128 &dx, __m128 &dy) {
        __m128 ab = _mm_sub_ps(vb, va), ac = _mm_sub_ps(vc, va);
        dx = _mm_add_ps(_mm_mul_ps(ab, bx), _mm_mul_ps(ac, cx));
        dy = _mm_add_ps(_mm_mul_ps(ab, by), _mm_mul_ps(ac, cy));
    };
    auto colOf = [](const Vtx &v) {
        return _mm_setr_ps(v.r, v.g, v.b, v.a);
    };
    const float W = (float)(1 << C.tex.tw), H = (float)(1 << C.tex.th);
    auto texOf = [&](const Vtx &v) {
        return C.fst ? _mm_setr_ps(v.u, v.v, 1.0f, v.f) : _mm_setr_ps(v.s * W, v.t * H, v.q, v.f);
    };
    Span s;
    __m128 ca = colOf(a), cdy = _mm_setzero_ps(), ta = texOf(a), tdy;
    s.dcol = _mm_setzero_ps();
    s.persp = !C.fst;
    if (C.iip)
        grad(ca, colOf(b), colOf(c), s.dcol, cdy);
    else
        ca = colOf(c);
    grad(ta, texOf(b), texOf(c), s.dtex, tdy);
    const double zb = (double)b.z - a.z, zc = (double)c.z - a.z;
    s.dz = (zb * (c.y - a.y) - zc * (b.y - a.y)) * inv;
    const double zdy = (zc * (b.x - a.x) - zb * (c.x - a.x)) * inv;

    for (int y = miny; y <= maxy; y++) {
        if (!((own >> ((y >> 3) & 7)) & 1)) {
            y |= 7;
            continue;
        }
        int lo = minx, hi = maxx;
        for (int i = 0; i < 3; i++) {
            const double k = ey[i] * y + ec[i];
            auto ok = [&](int x) {
                double v = ex[i] * x + k;
                return v > 0 || (v == 0 && tl[i]);
            };
            if (ex[i] == 0) {
                if (!(k > 0 || (k == 0 && tl[i])))
                    hi = lo - 1;
            } else if (ex[i] > 0) {
                double e = -k / ex[i];
                if (e > hi)
                    hi = lo - 1;
                else if (e >= lo) {
                    int x = (int)ceil(e);
                    if (ok(x - 1))
                        x--;
                    else if (!ok(x))
                        x++;
                    lo = std::max(lo, x);
                } else if (!ok(lo))
                    lo++;
            } else {
                double e = -k / ex[i];
                if (e < lo)
                    hi = lo - 1;
                else if (e <= hi) {
                    int x = (int)floor(e);
                    if (ok(x + 1))
                        x++;
                    else if (!ok(x))
                        x--;
                    hi = std::min(hi, x);
                } else if (!ok(hi))
                    hi--;
            }
            if (lo > hi)
                break;
        }
        if (lo > hi)
            continue;
        const __m128 fx = _mm_set1_ps(lo - a.x), fy = _mm_set1_ps(y - a.y);
        s.col = _mm_add_ps(ca, _mm_add_ps(_mm_mul_ps(s.dcol, fx), _mm_mul_ps(cdy, fy)));
        s.tex = _mm_add_ps(ta, _mm_add_ps(_mm_mul_ps(s.dtex, fx), _mm_mul_ps(tdy, fy)));
        s.z = a.z + (lo - (double)a.x) * s.dz + (y - (double)a.y) * zdy;
        C.span(C, y, lo, hi, s);
    }
}

static inline void texUV(const Ctx &C, const Vtx &v, float &tu, float &tv) {
    if (C.fst) {
        tu = v.u;
        tv = v.v;
    } else {
        float q = v.q == 0 ? 1e-10f : v.q;
        tu = v.s / q * (1 << C.tex.tw);
        tv = v.t / q * (1 << C.tex.th);
    }
}
static void drawSprite(const Ctx &C, const Vtx &a, const Vtx &b, u32 own) {
    float x0 = std::min(a.x, b.x), x1 = std::max(a.x, b.x), y0 = std::min(a.y, b.y), y1 = std::max(a.y, b.y);
    int ix0 = std::max((int)ceilf(x0), C.scx0), ix1 = std::min((int)ceilf(x1) - 1, C.scx1);
    int iy0 = std::max((int)ceilf(y0), C.scy0), iy1 = std::min((int)ceilf(y1) - 1, C.scy1);
    if (ix0 > ix1 || iy0 > iy1)
        return;
    float ua, va, ub, vb;
    texUV(C, a, ua, va);
    texUV(C, b, ub, vb);
    if (a.x > b.x)
        std::swap(ua, ub);
    if (a.y > b.y)
        std::swap(va, vb);
    float du = (x1 > x0) ? (ub - ua) / (x1 - x0) : 0, dv = (y1 > y0) ? (vb - va) / (y1 - y0) : 0;
    Span s;
    s.col = _mm_setr_ps(b.r, b.g, b.b, b.a);
    s.dcol = _mm_setzero_ps();
    s.dtex = _mm_setr_ps(du, 0, 0, 0);
    s.z = b.z;
    s.dz = 0;
    s.persp = false;
    for (int y = iy0; y <= iy1; y++) {
        if (!((own >> ((y >> 3) & 7)) & 1)) {
            y |= 7;
            continue;
        }
        s.tex = _mm_setr_ps(ua + (ix0 - x0) * du, va + (y - y0) * dv, 1.0f, b.f);
        C.span(C, y, ix0, ix1, s);
    }
}
static void drawPoint(const Ctx &C, int x, int y, double z, __m128 col, float tu, float tv, float f, u32 own) {
    if (x < C.scx0 || x > C.scx1 || y < C.scy0 || y > C.scy1 || !((own >> ((y >> 3) & 7)) & 1))
        return;
    Span s;
    s.col = col;
    s.dcol = s.dtex = _mm_setzero_ps();
    s.tex = _mm_setr_ps(tu, tv, 1.0f, f);
    s.z = z;
    s.dz = 0;
    s.persp = false;
    C.span(C, y, x, x, s);
}
static void drawLine(const Ctx &C, const Vtx &a, const Vtx &b, u32 own) {
    float dx = b.x - a.x, dy = b.y - a.y;
    int n = (int)std::max(std::fabs(dx), std::fabs(dy));
    for (int i = 0; i < n; i++) {
        float t = (float)i / n;
        auto L = [&](float Vtx::*m) {
            return a.*m + (b.*m - a.*m) * t;
        };
        Vtx p = {};
        p.s = L(&Vtx::s);
        p.t = L(&Vtx::t);
        p.q = L(&Vtx::q);
        p.u = L(&Vtx::u);
        p.v = L(&Vtx::v);
        float tu, tv;
        texUV(C, p, tu, tv);
        __m128 col =
            C.iip ? _mm_setr_ps(L(&Vtx::r), L(&Vtx::g), L(&Vtx::b), L(&Vtx::a)) : _mm_setr_ps(b.r, b.g, b.b, b.a);
        drawPoint(C, (int)roundf(a.x + dx * t), (int)roundf(a.y + dy * t), L(&Vtx::z), col, tu, tv, L(&Vtx::f), own);
    }
}
static void rasterize(const Batch &b, u32 own) {
    for (const Prim &p : b.prims) {
        if (!(p.bands & own))
            continue;
        const Ctx &C = *p.c;
        switch (p.type) {
            case 0: {
                float tu, tv;
                texUV(C, p.v[0], tu, tv);
                drawPoint(C, (int)p.v[0].x, (int)p.v[0].y, p.v[0].z,
                          _mm_setr_ps(p.v[0].r, p.v[0].g, p.v[0].b, p.v[0].a), tu, tv, p.v[0].f, own);
                break;
            }
            case 1:
            case 2:
                drawLine(C, p.v[0], p.v[1], own);
                break;
            case 6:
                drawSprite(C, p.v[0], p.v[1], own);
                break;
            default:
                drawTriangle(C, p.v[0], p.v[1], p.v[2], own);
                break;
        }
    }
}

// ------------------------------------------------------------------ vertex queue
static Vtx vq[3];
static int vn;
static void hwPrim(const Ctx &C, u32 type) {
    const float W = (float)(1u << C.tex.tw), H = (float)(1u << C.tex.th);
    auto conv = [&](const Vtx &v, const Vtx &col) {
        HwVtx o;
        o.x = v.x;
        o.y = v.y;
        o.z = v.z;
        o.f = v.f;
        o.rgba = (u32)col.r | (u32)col.g << 8 | (u32)col.b << 16 | (u32)col.a << 24;
        if (!C.tme) {
            o.s = o.t = 0;
            o.q = 1;
        } else if (C.fst) {
            o.s = v.u / W;
            o.t = v.v / H;
            o.q = 1;
        } else {
            o.s = v.s;
            o.t = v.t;
            o.q = v.q;
        }
        return o;
    };
    HwVtx p[4], q[3];
    auto quad = [&] {
        q[0] = p[0];
        q[1] = p[1];
        q[2] = p[2];
        hw_tri(q);
        q[0] = p[2];
        q[1] = p[1];
        q[2] = p[3];
        hw_tri(q);
    };
    switch (type) {
        case 6: {        // sprite: two corners; colour, depth and fog of the second
            HwVtx a = conv(vq[0], vq[1]), b = conv(vq[1], vq[1]);
            if (C.tme && !C.fst) {
                a.s /= a.q ? a.q : 1e-10f;
                a.t /= a.q ? a.q : 1e-10f;
                b.s /= b.q ? b.q : 1e-10f;
                b.t /= b.q ? b.q : 1e-10f;
                a.q = b.q = 1;
            }
            a.z = b.z;
            a.f = b.f;
            p[0] = a;
            p[3] = b;
            p[1] = a;
            p[1].x = b.x;
            p[1].s = b.s;
            p[2] = a;
            p[2].y = b.y;
            p[2].t = b.t;
            quad();
            return;
        }
        case 0:
        case 1:
        case 2: {    // point, line: a quad one GS pixel wide
            HwVtx a = conv(vq[0], vq[0]), b = type ? conv(vq[1], vq[1]) : a;
            if (type && !C.iip)
                a.rgba = b.rgba;
            bool steep = std::fabs(b.y - a.y) > std::fabs(b.x - a.x);
            if (!type)
                b.x += 1;
            p[0] = p[2] = a;
            p[1] = p[3] = b;
            if (steep) {
                p[2].x += 1;
                p[3].x += 1;
            } else {
                p[2].y += 1;
                p[3].y += 1;
            }
            quad();
            return;
        }
        default:
            for (int k = 0; k < 3; k++)
                q[k] = conv(vq[k], C.iip ? vq[k] : vq[2]);
            hw_tri(q);
    }
}
static float g_q = 1.0f;   // Q latched by PACKED ST

static void pushPrim(u32 type, int n) {
    if (!curCtx)
        newCtx();
    const Ctx &C = *curCtx;
    double px = 1;
    u8 bands = 0xff;
    g_drawn++;
    if (type >= 3) {   // cull and find the bands touched
        float x0 = vq[0].x, x1 = x0, y0 = vq[0].y, y1 = y0;
        for (int k = 1; k < n; k++) {
            x0 = std::min(x0, vq[k].x);
            x1 = std::max(x1, vq[k].x);
            y0 = std::min(y0, vq[k].y);
            y1 = std::max(y1, vq[k].y);
        }
        int ix0 = std::max((int)ceilf(x0), C.scx0), ix1 = std::min((int)floorf(x1), C.scx1),
            iy0 = std::max((int)ceilf(y0), C.scy0), iy1 = std::min((int)floorf(y1), C.scy1);
        if (ix0 > ix1 || iy0 > iy1)
            return;
        px = (double)(ix1 - ix0 + 1) * (iy1 - iy0 + 1);
        if (type < 6) {
            double area =
                (double)(vq[1].x - vq[0].x) * (vq[2].y - vq[0].y) - (double)(vq[1].y - vq[0].y) * (vq[2].x - vq[0].x);
            if (area == 0)
                return;
            px = std::min(px, std::fabs(area) * 0.5 + 1);
        }
        int b0 = iy0 >> 3, b1 = iy1 >> 3;
        if (b1 - b0 < 7) {
            bands = 0;
            for (int b = b0; b <= b1; b++)
                bands |= 1u << (b & 7);
        }
    }
    if (g_census) {
        cen("prim %u bp %x abe %u tme %u", type, C.fbp, C.abe, C.tme);
    }
    g_pixels += (u64)px;
    if (g_hw) {
        hwPrim(C, type);
        return;
    }
    cur->prims.emplace_back();
    Prim &p = cur->prims.back();
    p.c = &C;
    p.type = (u8)type;
    p.bands = bands;
    for (int k = 0; k < n; k++)
        p.v[k] = vq[k];
    cur->pixels += px;
    if (ctxFeedback) {
        g_why[2]++;
        kick();
    } else if (cur->prims.size() >= 8192 || (cur->pixels > 60000 && poolIdle())) {
        g_why[3]++;
        kick();
    }
}

static void vertexKick(u64 xyz, bool hasF, bool draw) {
    int ctx = bits(curPrim, 9, 1);
    u64 ofs = R[0x18 + ctx];
    Vtx &v = vq[vn++];
    v.x = ((int)bits(xyz, 0, 16) - (int)bits(ofs, 0, 16)) / 16.0f;
    v.y = ((int)bits(xyz, 16, 16) - (int)bits(ofs, 32, 16)) / 16.0f;
    v.z = hasF ? (float)bits(xyz, 32, 24) : (float)(u32)(xyz >> 32);
    v.f = hasF ? (float)bits(xyz, 56, 8) : (float)bits(R[0x0a], 56, 8);
    u64 rgbaq = R[0x01];
    v.r = bits(rgbaq, 0, 8);
    v.g = bits(rgbaq, 8, 8);
    v.b = bits(rgbaq, 16, 8);
    v.a = bits(rgbaq, 24, 8);
    u32 qb = (u32)(rgbaq >> 32);
    memcpy(&v.q, &qb, 4);
    u32 sb = (u32)R[0x02], tb = (u32)(R[0x02] >> 32);
    memcpy(&v.s, &sb, 4);
    memcpy(&v.t, &tb, 4);
    v.u = bits(R[0x03], 0, 14) / 16.0f;
    v.v = bits(R[0x03], 16, 14) / 16.0f;
    if (!std::isfinite(v.q))
        v.q = 1;
    if (!std::isfinite(v.s))
        v.s = 0;
    if (!std::isfinite(v.t))
        v.t = 0;

    u32 type = curPrim & 7;
    static const int need[8] = {1, 2, 2, 3, 3, 3, 2, 1};
    if (vn < need[type])
        return;
    if (draw && type != 7)
        pushPrim(type, need[type]);
    switch (type) {
        case 2:
            vq[0] = vq[1];
            vn = 1;
            break;                // line strip
        case 4:
            vq[0] = vq[1];
            vq[1] = vq[2];
            vn = 2;
            break; // triangle strip
        case 5:
            vq[1] = vq[2];
            vn = 2;
            break;                // triangle fan
        default:
            vn = 0;
    }
}

// ------------------------------------------------------------------ transfers
static struct {
    u32 x, y, w, h, dx, dy, psm, bp, bw;
    bool active;
    Pages pages;
} X;

static void startTransfer() {
    if (g_hw)
        hwUploadEnd();
    u64 bb = R[0x50], pos = R[0x51], reg = R[0x52];
    u32 dir = bits(R[0x53], 0, 2);
    if (dir == 2) {   // local -> local
        gsSync();
        u32 sbp = bits(bb, 0, 14), sbw = bits(bb, 16, 6), spsm = bits(bb, 24, 6), dbp = bits(bb, 32, 14),
            dbw = bits(bb, 48, 6), dpsm = bits(bb, 56, 6);
        u32 ssx = bits(pos, 0, 11), ssy = bits(pos, 16, 11), dsx = bits(pos, 32, 11), dsy = bits(pos, 48, 11),
            w = bits(reg, 0, 12), h = bits(reg, 32, 12);
        if (g_census)
            cen("LOCAL COPY %x/%u/%x %u,%u -> %x/%u/%x %u,%u size %ux%u", sbp, sbw, spsm, ssx, ssy, dbp, dbw, dpsm, dsx,
                dsy, w, h);
        for (u32 y = 0; y < h; y++)
            for (u32 x = 0; x < w; x++)
                writePix(dpsm, dbp, dbw, (dsx + x) & 2047, (dsy + y) & 2047,
                         readPix(spsm, sbp, sbw, (ssx + x) & 2047, (ssy + y) & 2047));
        if (g_hw) {
            static u64 serial = 0;
            hwBlocks(dpsm, dbp, dbw, dsx, dsy, w, h, mix(0x5ca1ab1e, ++serial));
            curCtx = nullptr;
        }
        X.active = false;
        return;
    }
    if (dir == 1) {
        static int w = 0;
        if (w++ < 3)
            rt_log("[gs] local->host transfer not supported\n");
        X.active = false;
        return;
    }
    if (dir == 3) {
        X.active = false;
        return;
    }
    X.bp = bits(bb, 32, 14);
    X.bw = bits(bb, 48, 6);
    X.psm = bits(bb, 56, 6);
    X.dx = bits(pos, 32, 11);
    X.dy = bits(pos, 48, 11);
    X.w = bits(reg, 0, 12);
    X.h = bits(reg, 32, 12);
    X.x = 0;
    X.y = 0;
    X.active = X.w && X.h;
    if (g_hw && X.active) {
        g_xOpen = true;
        g_xInfo = {X.psm, X.bp, X.bw, X.dx, X.dy, X.w, X.h};
        curCtx = nullptr;   // textures may change
        g_xHash = mix(mix(X.psm | X.bw << 8, X.w | (u64)X.h << 32), X.dx | (u64)X.dy << 32);
    }
    if (g_census)
        cen("upload psm %x bw %u size %ux%u at %u,%u%s", X.psm, X.bw, X.w, X.h, X.dx, X.dy,
            X.bp < 0x1600 || highPlane(X.psm) ? (std::string(" bp ") + std::to_string(X.bp)).c_str() : "");
    X.pages = bufPages(X.bp, X.bw, X.psm, X.dy, X.dy + std::max(X.h, 1u) - 1);
    if (X.dx + X.w > X.bw * 64)
        X.pages |= X.pages << 1;   // runs past the buffer width
}

template <u32 PSM, u32 BPP> static void xfer(const u8 *p, u32 bytes) {
    const u64 total = (u64)bytes * 8;
    u64 bit = 0;
    while (bit + BPP <= total && X.active) {
        u32 n = (u32)std::min<u64>(X.w - X.x, (total - bit) / BPP), y = (X.dy + X.y) & 2047;
        for (u32 k = 0; k < n; k++, bit += BPP) {
            u32 v = 0, o = (u32)(bit / 8);
            switch (BPP) {
                case 32:
                    memcpy(&v, p + o, 4);
                    break;
                case 24:
                    v = p[o] | (p[o + 1] << 8) | (p[o + 2] << 16);
                    break;
                case 16:
                    v = p[o] | (p[o + 1] << 8);
                    break;
                case 8:
                    v = p[o];
                    break;
                case 4:
                    v = (p[o] >> (bit & 4)) & 15;
                    break;
            }
            writePix(PSM, X.bp, X.bw, (X.dx + X.x + k) & 2047, y, v);
        }
        X.x += n;
        if (X.x == X.w) {
            X.x = 0;
            if (++X.y == X.h)
                X.active = false;
        }
    }
}
static void imageData(const u8 *p, u32 bytes) {
    if (!X.active)
        return;
    if (g_hw)
        g_xHash = hashBytes(g_xHash, p, bytes);
    // drawing that still uses this memory has to finish first
    if (((cur->written | cur->read) & X.pages).any()) {
        g_why[4]++;
        gsSync();
    } else if (!poolIdle() && ((g_running->written | g_running->read) & X.pages).any())
        poolWait();
    switch (X.psm) {
        case PSMCT32:
            xfer<PSMCT32, 32>(p, bytes);
            break;
        case PSMZ32:
            xfer<PSMZ32, 32>(p, bytes);
            break;
        case PSMCT24:
            xfer<PSMCT24, 24>(p, bytes);
            break;
        case PSMZ24:
            xfer<PSMZ24, 24>(p, bytes);
            break;
        case PSMCT16:
            xfer<PSMCT16, 16>(p, bytes);
            break;
        case PSMCT16S:
            xfer<PSMCT16S, 16>(p, bytes);
            break;
        case PSMZ16:
            xfer<PSMZ16, 16>(p, bytes);
            break;
        case PSMZ16S:
            xfer<PSMZ16S, 16>(p, bytes);
            break;
        case PSMT8:
            xfer<PSMT8, 8>(p, bytes);
            break;
        case PSMT8H:
            xfer<PSMT8H, 8>(p, bytes);
            break;
        case PSMT4:
            xfer<PSMT4, 4>(p, bytes);
            break;
        case PSMT4HL:
            xfer<PSMT4HL, 4>(p, bytes);
            break;
        case PSMT4HH:
            xfer<PSMT4HH, 4>(p, bytes);
            break;
    }
}

// ------------------------------------------------------------------ register writes
extern u64 g_gsPriv[];
static void setPrim(u64 p) {
    if ((p ^ curPrim) & ~7ull)
        curCtx = nullptr;   // anything but the primitive type
    curPrim = p;
}
static void writeReg(u32 addr, u64 v) {
    addr &= 0x7f;
    switch (addr) {
        case 0x00:
            R[0] = v;
            vn = 0;
            setPrim(bits(R[0x1a], 0, 1) ? v : ((v & 7) | (R[0x1b] & ~7ull)));
            return;
        case 0x01:
        case 0x02:
        case 0x03:
        case 0x0a:
            R[addr] = v;
            return;
        case 0x1b:
            R[0x1b] = v;
            if (!bits(R[0x1a], 0, 1))
                setPrim((R[0] & 7) | (v & ~7ull));
            return;
        case 0x04:
        case 0x0c:
            R[addr] = v;
            vertexKick(v, true, addr == 0x04);
            return;
        case 0x05:
        case 0x0d:
            R[addr] = v;
            vertexKick(v, false, addr == 0x05);
            return;
        case 0x06:
        case 0x07:
            if (R[addr] != v)
                curCtx = nullptr;
            R[addr] = v;
            loadClut(v);
            return;
        case 0x16:
        case 0x17: {   // TEX2: update PSM and CLUT fields of TEX0
            u64 m = (0x3full << 20) | (0x7ffffffull << 37);
            u64 &t = R[addr - 0x10];
            t = (t & ~m) | (v & m);
            R[addr] = v;
            curCtx = nullptr;
            loadClut(t);
            return;
        }
        case 0x53:
            R[addr] = v;
            startTransfer();
            return;
        case 0x54:
            imageData((const u8 *)&v, 8);
            return;     // HWREG
        case 0x60:
            __atomic_fetch_or(&g_gsPriv[0x1000 / 8], 1, __ATOMIC_SEQ_CST);
            return;   // SIGNAL
        case 0x61:
            __atomic_fetch_or(&g_gsPriv[0x1000 / 8], 2, __ATOMIC_SEQ_CST);
            return;   // FINISH
        case 0x18:
        case 0x19:
        case 0x50:
        case 0x51:
        case 0x52:
            R[addr] = v;
            return;   // no effect on the pixel pipeline
    }
    if (R[addr] != v) {
        R[addr] = v;
        curCtx = nullptr;
    }
}

static void gifExec(const u128 *qw, u32 n) {
    PerfScope perf{2};
    u32 i = 0;
    while (i < n) {
        u64 tag = (u64)qw[i];
        u64 regs = (u64)(qw[i] >> 64);
        i++;
        u32 nloop = tag & 0x7fff, flg = (tag >> 58) & 3, nreg = (tag >> 60) & 15;
        if (!nreg)
            nreg = 16;
        if ((tag >> 46) & 1)
            writeReg(0x00, (tag >> 47) & 0x7ff);
        if (flg == 0) {   // PACKED
            for (u32 l = 0; l < nloop; l++)
                for (u32 r = 0; r < nreg; r++) {
                    if (i >= n)
                        return;
                    u128 d = qw[i++];
                    u64 lo = (u64)d, hi = (u64)(d >> 64);
                    switch ((regs >> (r * 4)) & 15) {
                        case 0x0:
                            writeReg(0x00, lo & 0x7ff);
                            break;
                        case 0x1: {
                            u32 qb;
                            memcpy(&qb, &g_q, 4);
                            R[0x01] = bits(lo, 0, 8) | (u64)bits(lo, 32, 8) << 8 | (u64)bits(hi, 0, 8) << 16 |
                                      (u64)bits(hi, 32, 8) << 24 | (u64)qb << 32;
                            break;
                        }
                        case 0x2:
                            R[0x02] = lo;
                            {
                                u32 qb = (u32)hi;
                                memcpy(&g_q, &qb, 4);
                            }
                            break;
                        case 0x3:
                            R[0x03] = bits(lo, 0, 14) | (u64)bits(lo, 32, 14) << 16;
                            break;
                        case 0x4:
                            writeReg((hi >> 47) & 1 ? 0x0c : 0x04, bits(lo, 0, 16) | (u64)bits(lo, 32, 16) << 16 |
                                                                       (u64)bits(hi, 4, 24) << 32 |
                                                                       (u64)bits(hi, 36, 8) << 56);
                            break;
                        case 0x5:
                            writeReg((hi >> 47) & 1 ? 0x0d : 0x05,
                                     bits(lo, 0, 16) | (u64)bits(lo, 32, 16) << 16 | (u64)(u32)hi << 32);
                            break;
                        case 0xa:
                            R[0x0a] = (u64)bits(hi, 36, 8) << 56;
                            break;
                        case 0xe:
                            writeReg((u32)hi & 0x7f, lo);
                            break;
                        case 0xf:
                            break;
                        default:
                            writeReg((regs >> (r * 4)) & 15, lo);
                            break;
                    }
                }
        } else if (flg == 1) {   // REGLIST
            u32 total = nloop * nreg;
            for (u32 k = 0; k < total; k++) {
                u32 qi = i + k / 2;
                if (qi >= n)
                    return;
                u64 d = (k & 1) ? (u64)(qw[qi] >> 64) : (u64)qw[qi];
                u32 rg = (regs >> ((k % nreg) * 4)) & 15;
                if (rg != 0xe && rg != 0xf)
                    writeReg(rg, d);
            }
            i += (total + 1) / 2;
        } else {   // IMAGE
            u32 cnt = std::min(nloop, n - i);
            imageData((const u8 *)&qw[i], cnt * 16);
            i += cnt;
        }
    }
}

// ------------------------------------------------------------------ GS thread
// The EE/VU1 thread queues GIF packets and presents; this thread parses them and feeds the raster pool.
// Nothing reads GS memory back, so the only coupling is the queue size and the number of queued presents.
static void gsPresent(u64 pmode, u64 dispfb, u64 display);
enum { Q_GIF = 1, Q_PRESENT, Q_WRAP };
struct QHead {
    u32 type, n;
    u64 pad;
};
static constexpr u64 QSIZE = 1u << 20;   // quadwords (16 MB)
static u128 *g_q_ring;
static std::atomic<u64> g_qTail{0}, g_qHead{0};
static std::atomic<bool> g_qSleep{false};
static std::atomic<int> g_presents{0};
static std::mutex g_qMx;
static std::condition_variable g_qCv;

static u128 *qAlloc(u32 n) {   // contiguous space for n quadwords (producer side)
    u64 t = g_qTail.load(std::memory_order_relaxed), pos = t & (QSIZE - 1);
    u64 skip = pos + n > QSIZE ? QSIZE - pos : 0;
    while (t + skip + n - g_qHead.load(std::memory_order_acquire) > QSIZE)
        std::this_thread::yield();
    if (skip) {
        QHead h = {Q_WRAP, 0, 0};
        memcpy(&g_q_ring[pos], &h, 16);
        g_qTail.store(t + skip);
        pos = 0;
    }
    return &g_q_ring[pos];
}
static void qCommit(u32 n) {
    g_qTail.store(g_qTail.load(std::memory_order_relaxed) + n);
    if (g_qSleep.load()) {
        {
            std::lock_guard<std::mutex> lk(g_qMx);
        }
        g_qCv.notify_one();
    }
}
// Recorder: RK_GSDUMP="present,count[,present,count...]" saves everything the GS is fed to gsdump_<present>.bin, starting from a full
// copy of its state; RK_GSPLAY=<file> replays one instead of starting the game.
static FILE *g_rec;
static int g_recLeft, g_presentNo;
static void stateIo(FILE *f, bool wr) {
    auto io = [&](void *p, size_t n) {
        if (wr)
            fwrite(p, 1, n, f);
        else if (fread(p, 1, n, f) != n)
            rt_log("[gs] short dump\n");
    };
    io(vram, 4 << 20);
    io(R, sizeof R);
    io(clut, sizeof clut);
    io(&cbp0, 4);
    io(&cbp1, 4);
    io(&g_q, 4);
    io(&curPrim, 8);
    io(vq, sizeof vq);
    io(&vn, 4);
    io(&X, offsetof(decltype(X), pages));
    if (!wr)
        for (u32 b = 0; b < 16384; b++)
            g_blk[0][b] = g_blk[1][b] = hashBytes(1, vram + b * 256, 256);
    curCtx = nullptr;
    palDirty = true;
}
static void recPresent() {
    static std::vector<int> at;
    static bool init = false;
    if (!init) {
        init = true;
        if (const char *s = getenv("RK_GSDUMP"))
            for (std::string t = s; !t.empty();) {
                size_t k = t.find(',');
                at.push_back(atoi(t.c_str()));
                t = k == std::string::npos ? "" : t.substr(k + 1);
            }
    }
    g_presentNo++;
    if (g_rec && --g_recLeft <= 0) {
        fclose(g_rec);
        g_rec = nullptr;
        rt_log("[gs] dump done\n");
    }
    for (size_t k = 0; k + 1 < at.size(); k += 2)
        if (at[k] == g_presentNo && !g_rec) {
            char fn[64];
            snprintf(fn, sizeof fn, "gsdump_%05d.bin", g_presentNo);
            gsSync();
            if ((g_rec = fopen(fn, "wb"))) {
                g_recLeft = at[k + 1];
                stateIo(g_rec, true);
            }
        }
}
static void gsReplay(const char *fn) {
    FILE *f = fopen(fn, "rb");
    if (!f) {
        rt_log("[gs] no %s\n", fn);
        return;
    }
    stateIo(f, false);
    QHead q;
    std::vector<u128> buf;
    auto t0 = std::chrono::steady_clock::now();
    int np = 0;
    while (fread(&q, 1, 16, f) == 16) {
        buf.resize(q.n + 1);
        if (fread(buf.data(), 16, q.n, f) != q.n)
            break;
        if (q.type == Q_GIF)
            gifExec(buf.data(), q.n);
        else {
            u64 r[4];
            memcpy(r, buf.data(), 32);
            gsPresent(r[0], r[1], r[2]);
            np++;
        }
    }
    fclose(f);
    if (g_census)
        cenWrite();
    rt_log("[gs] replayed %d presents in %.1f ms\n", np, (std::chrono::steady_clock::now() - t0).count() / 1e6);
}
static void gsThread() {
    if (!getenv("RK_GS") || strcmp(getenv("RK_GS"), "sw")) {   // RK_GS=sw: the software renderer
        g_hw = gpu_init();
        if (!g_hw)
            rt_log("[gs] no Direct3D 11: using the software renderer\n");
    }
    for (;;) {
        u64 h = g_qHead.load(std::memory_order_relaxed);
        for (int spin = 0; g_qTail.load(std::memory_order_acquire) == h && spin < 4000; spin++)
            _mm_pause();
        if (g_qTail.load() == h) {
            kick();   // nothing else to do: get pending work drawn
            std::unique_lock<std::mutex> lk(g_qMx);
            g_qSleep.store(true);
            g_qCv.wait(lk, [&] { return g_qTail.load() != h; });
            g_qSleep.store(false);
        }
        QHead q;
        const u128 *p = &g_q_ring[h & (QSIZE - 1)];
        memcpy(&q, p, 16);
        u64 used = 1;
        if (g_rec && (q.type == Q_GIF || q.type == Q_PRESENT))
            fwrite(p, 16, 1 + q.n, g_rec);
        switch (q.type) {
            case Q_WRAP:
                used = QSIZE - (h & (QSIZE - 1));
                break;
            case Q_GIF:
                gifExec(p + 1, q.n);
                used = 1 + q.n;
                break;
            case Q_PRESENT: {
                u64 r[4];
                memcpy(r, p + 1, 32);
                gsPresent(r[0], r[1], r[2]);
                g_presents--;
                used = 3;
                recPresent();
                if (g_census && g_presentNo % 300 == 0)
                    cenWrite();
                break;
            }
        }
        g_qHead.store(h + used, std::memory_order_release);
    }
}
void gif_path(int path, const u128 *qw, u32 n) {
    (void)path;
    if (!n)
        return;
    u128 *p = qAlloc(n + 1);
    QHead h = {Q_GIF, n, 0};
    memcpy(p, &h, 16);
    memcpy(p + 1, qw, (size_t)n * 16);
    qCommit(n + 1);
}

// ------------------------------------------------------------------ display
static u32 g_disp[1024 * 1024];
void gs_init() {
    vram = (u8 *)calloc(4 * 1024 * 1024 + 16, 1);
    buildTables();
    startPool();
    if (const char *f = getenv("RK_GSPLAY")) {
        window_start();
        if (!getenv("RK_GS") || strcmp(getenv("RK_GS"), "sw"))
            g_hw = gpu_init();
        gsReplay(f);
        fflush(stdout);
        _Exit(0);
    }
    g_q_ring = (u128 *)_mm_malloc(QSIZE * 16, 64);
    window_start();
    std::thread(gsThread).detach();
}
void gs_priv_write(u32, u64) {}

void gs_vsync() {
    if (!vram)
        return;
    u64 pmode = g_gsPriv[0];
    if (!(pmode & 3))
        return;
    int circ = (pmode & 2) ? 1 : 0;   // prefer circuit 2
    while (g_presents.load() >= 3)
        std::this_thread::yield();   // do not run more than a few fields ahead
    g_presents++;
    u64 r[4] = {pmode, g_gsPriv[(0x70 + circ * 0x20) / 8], g_gsPriv[(0x80 + circ * 0x20) / 8], 0};
    u128 *p = qAlloc(3);
    QHead h = {Q_PRESENT, 2, 0};
    memcpy(p, &h, 16);
    memcpy(p + 1, r, 32);
    qCommit(3);
}
static void gsPresent(u64, u64 dispfb, u64 display) {
    u32 fbp = bits(dispfb, 0, 9) * 32, fbw = bits(dispfb, 9, 6), psm = bits(dispfb, 15, 5), dbx = bits(dispfb, 32, 11),
        dby = bits(dispfb, 43, 11);
    u32 magh = bits(display, 23, 4) + 1, magv = bits(display, 27, 2) + 1, dw = bits(display, 32, 12) + 1,
        dh = bits(display, 44, 11) + 1;
    int w = std::min(dw / magh, 1024u), h = std::min(dh / magv, 1024u);
    if (w <= 0 || h <= 0)
        return;
    if (g_hw) {
        hwUploadEnd();
        hw_present(fbp, fbw, psm, (int)dbx, (int)dby, w, h);
        return;
    }
    gsSync();
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            u32 c = readPix(psm, fbp, fbw, dbx + x, dby + y);
            u32 r, g, b;
            if (psm == PSMCT16 || psm == PSMCT16S) {
                r = (c & 0x1f) << 3;
                g = ((c >> 5) & 0x1f) << 3;
                b = ((c >> 10) & 0x1f) << 3;
            } else {
                r = c & 255;
                g = (c >> 8) & 255;
                b = (c >> 16) & 255;
            }
            g_disp[y * w + x] = b | (g << 8) | (r << 16);   // BGRX for GDI
        }
    window_present(g_disp, w, h);
    static int n = 0;
    if ((n + 1) % 600 == 0)
        rt_log("[gs] kicks by reason: target %llu tex %llu feedback %llu full %llu upload %llu clut %llu\n",
               (unsigned long long)g_why[0], (unsigned long long)g_why[1], (unsigned long long)g_why[2],
               (unsigned long long)g_why[3], (unsigned long long)g_why[4], (unsigned long long)g_why[5]);
    if (++n % 600 == 0)
        rt_log("[gs] kicks %llu syncs %llu; %llu prims, %llu pixels; display %dx%d psm %x fbp %x\n",
               (unsigned long long)g_kicks, (unsigned long long)g_syncs, (unsigned long long)g_drawn,
               (unsigned long long)g_pixels, w, h, psm, fbp);
}
