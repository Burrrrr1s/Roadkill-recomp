// VU1 instruction-pair semantics, shared by the interpreter (runtime words) and the recompiled microcode
// (tools/vu1gen.cpp emits calls with constant words, which the compiler folds down to straight-line code).
// Timing model: one pair per cycle, FMAC/load results ready after 4 cycles (per component), MAC/status/clip
// flags visible 4 cycles after the producer, Q/P latencies, and branches reading the pre-update VI when the
// previous cycle's integer-ALU op wrote it.  Runs with FTZ+DAZ set (PS2 floats have no denormals).
#pragma once
#include "rt.h"
#include "gfx.h"
#include <immintrin.h>
#include <algorithm>

#define VAI static inline __attribute__((always_inline))

struct VU1State {
    __m128 vf[32];
    __m128 acc;
    __m128i rdy[32];   // rdy: cycle at which each component is readable
    u32 vi[16];
    float I, Q, P, pendQ, pendP;
    u32 R;
    u32 mac, status, clip;
    u32 cycle, qReady, pReady;
    bool qPend, pPend;
    u32 viOldReg, viOldVal, viOldCycle;           // last integer-ALU write, for the branch delay rule
    struct {
        u32 ready, mac, stat;
    } fq[16];
    u32 fqH, fqT;
    struct {
        u32 ready, clip;
    } cq[16];
    u32 cqH, cqT;
    u32 target;                                   // branch target of the last taken branch
    u64 unk;
};
extern VU1State g_vu1;
void vu1_xgkick(u32 addr);

alignas(16) static const u32 vuMask[16][4] = {
    {0, 0, 0, 0},     {0, 0, 0, ~0u},     {0, 0, ~0u, 0},     {0, 0, ~0u, ~0u},    {0, ~0u, 0, 0},   {0, ~0u, 0, ~0u},
    {0, ~0u, ~0u, 0}, {0, ~0u, ~0u, ~0u}, {~0u, 0, 0, 0},     {~0u, 0, 0, ~0u},    {~0u, 0, ~0u, 0}, {~0u, 0, ~0u, ~0u},
    {~0u, ~0u, 0, 0}, {~0u, ~0u, 0, ~0u}, {~0u, ~0u, ~0u, 0}, {~0u, ~0u, ~0u, ~0u}};
static const u8 vuRev[16] = {0, 8, 4, 12, 2, 10, 6, 14,
                             1, 9, 5, 13, 3, 11, 7, 15};   // x-first movemask <-> x=8 field mask
static const u8 vuSpread[8] = {0x00, 0x01, 0x04, 0x05, 0x10, 0x11, 0x14, 0x15};

VAI __m128 vuSel(__m128 oldv, __m128 newv, int dest) {
    if (dest == 15)
        return newv;
    return _mm_blendv_ps(oldv, newv, _mm_load_ps((const float *)vuMask[dest]));
}
VAI __m128 vuCl(__m128 x) {   // Inf/NaN -> +-max
    __m128i i = _mm_castps_si128(x);
    i = _mm_min_epi32(i, _mm_set1_epi32(0x7f7fffff));
    i = _mm_min_epu32(i, _mm_set1_epi32((int)0xff7fffff));
    return _mm_castsi128_ps(i);
}
VAI __m128 vuBc(__m128 x, int b) {
    switch (b) {
        case 0:
            return _mm_shuffle_ps(x, x, 0x00);
        case 1:
            return _mm_shuffle_ps(x, x, 0x55);
        case 2:
            return _mm_shuffle_ps(x, x, 0xaa);
        default:
            return _mm_shuffle_ps(x, x, 0xff);
    }
}

// ---- static decode helpers (also used by the generator) ------------------------------------------
// source registers and component masks (8 = x ... 1 = w)
struct VuSrc {
    int r[2];
    int m[2];
};
VAI VuSrc vuUpperSrc(u32 i) {
    int fn = i & 63, dest = (i >> 21) & 15;
    VuSrc s = {{(int)(i >> 11) & 31, (int)(i >> 16) & 31}, {dest, dest}};
    if (fn < 0x3c) {
        if (fn < 0x1c)
            s.m[1] = 8 >> (fn & 3);
        else if (fn <= 0x27)
            s.m[1] = 0;
        else if (fn == 0x2e)
            s.m[0] = s.m[1] = 0xe;
        return s;
    }
    int op2 = ((i >> 4) & 0x7c) | (i & 3);
    if (op2 < 0x10 || (op2 >= 0x18 && op2 < 0x1c))
        s.m[1] = 8 >> (op2 & 3);
    else if (op2 < 0x18 || op2 == 0x1c || op2 == 0x1d || op2 == 0x1e || (op2 >= 0x20 && op2 <= 0x27))
        s.m[1] = 0;
    else if (op2 == 0x1f) {
        s.m[0] = 0xe;
        s.m[1] = 1;
    } else if (op2 == 0x2e)
        s.m[0] = s.m[1] = 0xe;
    else if (op2 == 0x2f)
        s.m[0] = s.m[1] = 0;
    return s;
}
VAI VuSrc vuLowerSrc(u32 i) {
    VuSrc s = {{0, 0}, {0, 0}};
    u32 op = i >> 25;
    int it = (i >> 16) & 31, is = (i >> 11) & 31, dest = (i >> 21) & 15;
    if (op == 0x01) {
        s.r[0] = is;
        s.m[0] = dest;
        return s;
    }
    if (op != 0x40 || (i & 63) < 0x3c)
        return s;
    int op2 = ((i >> 4) & 0x7c) | (i & 3), fsf = 8 >> ((i >> 21) & 3), ftf = 8 >> ((i >> 23) & 3);
    switch (op2) {
        case 0x30:
        case 0x35:
        case 0x37:
            s.r[0] = is;
            s.m[0] = dest;
            return s;
        case 0x31:
            s.r[0] = is;
            s.m[0] = ((dest >> 1) | (dest << 3)) & 15;
            return s;
        case 0x3c:
        case 0x42:
        case 0x43:
            s.r[0] = is;
            s.m[0] = fsf;
            return s;
        case 0x38:
        case 0x3a:
            s.r[0] = is;
            s.m[0] = fsf;
            s.r[1] = it;
            s.m[1] = ftf;
            return s;
        case 0x39:
            s.r[1] = it;
            s.m[1] = ftf;
            return s;
    }
    if (op2 >= 0x70 && op2 <= 0x77) {
        s.r[0] = is;
        s.m[0] = op2 == 0x76 ? 0xf : 0xe;
    } else if (op2 >= 0x78 && op2 <= 0x7e && op2 != 0x7b) {
        s.r[0] = is;
        s.m[0] = fsf;
    }
    return s;
}
VAI int vuPipe(u32 i) {   // 1: pair waits for a pending Q, 2: for a pending P
    if ((i >> 25) != 0x40 || (i & 63) < 0x3c)
        return 0;
    int op2 = ((i >> 4) & 0x7c) | (i & 3);
    if (op2 >= 0x38 && op2 <= 0x3b)
        return 1;
    if (op2 >= 0x70 && op2 <= 0x7e)
        return 2;
    return 0;
}
VAI s32 vuImm11(u32 i) {
    return (s32)(i << 21) >> 21;
}
VAI bool vuIsBranch(u32 lo, u32 up) {
    u32 op = lo >> 25;
    return !(up & 0x80000000u) && op >= 0x20 && op <= 0x2f;
}

// ---- flags and pipelines ---------------------------------------------------------------------------
static inline void vuDrain(VU1State &V) {
    while (V.fqH != V.fqT && V.fq[V.fqH & 15].ready <= V.cycle) {
        auto &f = V.fq[V.fqH++ & 15];
        V.mac = f.mac;
        V.status = (V.status & ~0xfu) | f.stat | ((f.stat & 0xf) << 6);
    }
    while (V.cqH != V.cqT && V.cq[V.cqH & 15].ready <= V.cycle)
        V.clip = V.cq[V.cqH++ & 15].clip;
}
VAI float vuReadQ(VU1State &V) {
    if (V.qPend && V.cycle >= V.qReady) {
        V.Q = V.pendQ;
        V.qPend = false;
    }
    return V.Q;
}
VAI void vuStartQ(VU1State &V, float v, u32 lat) {
    vuReadQ(V);
    V.pendQ = v;
    V.qReady = V.cycle + lat;
    V.qPend = true;
}
VAI float vuReadP(VU1State &V) {
    if (V.pPend && V.cycle >= V.pReady) {
        V.P = V.pendP;
        V.pPend = false;
    }
    return V.P;
}
VAI void vuStartP(VU1State &V, float v, u32 lat) {
    vuReadP(V);
    V.pendP = v;
    V.pReady = V.cycle + lat;
    V.pPend = true;
}
static inline void vuPushFlags(VU1State &V, u32 z, u32 s, u32 o) {
    if (V.fqT - V.fqH >= 8)
        vuDrain(V);
    u32 mac = z | (s << 4) | (o << 12);
    V.fq[V.fqT++ & 15] = {V.cycle + 4, mac, (u32)((z ? 1 : 0) | (s ? 2 : 0) | (o ? 8 : 0))};
}

VAI void vuHazard(VU1State &V, u32 lo, u32 up) {
    VuSrc a = vuUpperSrc(up), b = {{0, 0}, {0, 0}};
    if (!(up & 0x80000000u))
        b = vuLowerSrc(lo);
    __m128i m = _mm_setzero_si128();
    bool any = false;
    auto add = [&](int r, int mask) __attribute__((always_inline)) {
        if (!r || !mask)
            return;
        any = true;
        m = _mm_max_epi32(m, _mm_and_si128(V.rdy[r], _mm_load_si128((const __m128i *)vuMask[mask])));
    };
    add(a.r[0], a.m[0]);
    add(a.r[1], a.m[1]);
    add(b.r[0], b.m[0]);
    add(b.r[1], b.m[1]);
    if (!any)
        return;
    if (_mm_movemask_epi8(_mm_cmpgt_epi32(m, _mm_set1_epi32((int)V.cycle)))) {
        m = _mm_max_epi32(m, _mm_shuffle_epi32(m, 0x4e));
        m = _mm_max_epi32(m, _mm_shuffle_epi32(m, 0xb1));
        V.cycle = (u32)_mm_cvtsi128_si32(m);
    }
}

// ---- upper -------------------------------------------------------------------------------------------
// target: -1 none, 0..31 VF, 32 ACC
struct VuUp {
    __m128 val;
    int target, dest;
    bool clip;
    u32 clipv;
};

VAI VuUp vuUpper(VU1State &V, u32 i, bool needMac) {
    enum { ADD, SUB, MUL, MADD, MSUB, MAX, MIN, OPMULA, OPMSUB, BAD };
    int dest = (i >> 21) & 15, ft = (i >> 16) & 31, fs = (i >> 11) & 31, fd = (i >> 6) & 31, fn = i & 63;
    VuUp u;
    u.val = _mm_setzero_ps();
    u.target = -1;
    u.dest = dest;
    u.clip = false;
    u.clipv = 0;
    int kind = BAD, dst = fd, rhs = -1;   // rhs: 0-3 broadcast, 4 vector, 5 Q, 6 I
    if (fn < 0x3c) {
        if (fn < 0x1c) {
            static const u8 k[7] = {ADD, SUB, MADD, MSUB, MAX, MIN, MUL};
            kind = k[fn >> 2];
            rhs = fn & 3;
        } else
            switch (fn) {
                case 0x1c:
                    kind = MUL;
                    rhs = 5;
                    break;
                case 0x1d:
                    kind = MAX;
                    rhs = 6;
                    break;
                case 0x1e:
                    kind = MUL;
                    rhs = 6;
                    break;
                case 0x1f:
                    kind = MIN;
                    rhs = 6;
                    break;
                case 0x20:
                    kind = ADD;
                    rhs = 5;
                    break;
                case 0x21:
                    kind = MADD;
                    rhs = 5;
                    break;
                case 0x22:
                    kind = ADD;
                    rhs = 6;
                    break;
                case 0x23:
                    kind = MADD;
                    rhs = 6;
                    break;
                case 0x24:
                    kind = SUB;
                    rhs = 5;
                    break;
                case 0x25:
                    kind = MSUB;
                    rhs = 5;
                    break;
                case 0x26:
                    kind = SUB;
                    rhs = 6;
                    break;
                case 0x27:
                    kind = MSUB;
                    rhs = 6;
                    break;
                case 0x28:
                    kind = ADD;
                    rhs = 4;
                    break;
                case 0x29:
                    kind = MADD;
                    rhs = 4;
                    break;
                case 0x2a:
                    kind = MUL;
                    rhs = 4;
                    break;
                case 0x2b:
                    kind = MAX;
                    rhs = 4;
                    break;
                case 0x2c:
                    kind = SUB;
                    rhs = 4;
                    break;
                case 0x2d:
                    kind = MSUB;
                    rhs = 4;
                    break;
                case 0x2e:
                    kind = OPMSUB;
                    rhs = 4;
                    break;
                case 0x2f:
                    kind = MIN;
                    rhs = 4;
                    break;
            }
    } else {
        int op2 = ((i >> 4) & 0x7c) | (i & 3);
        dst = 32;
        if (op2 < 0x10) {
            static const u8 k[4] = {ADD, SUB, MADD, MSUB};
            kind = k[op2 >> 2];
            rhs = op2 & 3;
        } else if (op2 >= 0x18 && op2 < 0x1c) {
            kind = MUL;
            rhs = op2 & 3;
        } else
            switch (op2) {
                case 0x10:
                case 0x11:
                case 0x12:
                case 0x13: {   // ITOF
                    static const float sc[4] = {1.0f, 1.0f / 16, 1.0f / 4096, 1.0f / 32768};
                    u.val = _mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128(V.vf[fs])), _mm_set1_ps(sc[op2 & 3]));
                    u.target = ft;
                    return u;
                }
                case 0x14:
                case 0x15:
                case 0x16:
                case 0x17: {   // FTOI (saturating)
                    static const float sc[4] = {1.0f, 16.0f, 4096.0f, 32768.0f};
                    __m128 x = _mm_mul_ps(vuCl(V.vf[fs]), _mm_set1_ps(sc[op2 & 3]));
                    __m128i r = _mm_cvttps_epi32(x);
                    r = _mm_xor_si128(r, _mm_castps_si128(_mm_cmpge_ps(x, _mm_set1_ps(2147483648.0f))));
                    u.val = _mm_castsi128_ps(r);
                    u.target = ft;
                    return u;
                }
                case 0x1c:
                    kind = MUL;
                    rhs = 5;
                    break;
                case 0x1d:
                    u.val = _mm_and_ps(vuCl(V.vf[fs]), _mm_castsi128_ps(_mm_set1_epi32(0x7fffffff)));
                    u.target = ft;
                    return u;   // ABS
                case 0x1e:
                    kind = MUL;
                    rhs = 6;
                    break;
                case 0x1f: {   // CLIP
                    __m128 w = vuCl(vuBc(V.vf[ft], 3)), v = vuCl(V.vf[fs]);
                    __m128 sign = _mm_castsi128_ps(_mm_set1_epi32((int)0x80000000));
                    w = _mm_andnot_ps(sign, w);
                    u.clip = true;
                    u.clipv = vuSpread[_mm_movemask_ps(_mm_cmpgt_ps(v, w)) & 7] |
                              (vuSpread[_mm_movemask_ps(_mm_cmplt_ps(v, _mm_or_ps(w, sign))) & 7] << 1);
                    return u;
                }
                case 0x20:
                    kind = ADD;
                    rhs = 5;
                    break;
                case 0x21:
                    kind = MADD;
                    rhs = 5;
                    break;
                case 0x22:
                    kind = ADD;
                    rhs = 6;
                    break;
                case 0x23:
                    kind = MADD;
                    rhs = 6;
                    break;
                case 0x24:
                    kind = SUB;
                    rhs = 5;
                    break;
                case 0x25:
                    kind = MSUB;
                    rhs = 5;
                    break;
                case 0x26:
                    kind = SUB;
                    rhs = 6;
                    break;
                case 0x27:
                    kind = MSUB;
                    rhs = 6;
                    break;
                case 0x28:
                    kind = ADD;
                    rhs = 4;
                    break;
                case 0x29:
                    kind = MADD;
                    rhs = 4;
                    break;
                case 0x2a:
                    kind = MUL;
                    rhs = 4;
                    break;
                case 0x2c:
                    kind = SUB;
                    rhs = 4;
                    break;
                case 0x2d:
                    kind = MSUB;
                    rhs = 4;
                    break;
                case 0x2e:
                    kind = OPMULA;
                    rhs = 4;
                    break;
                case 0x2f:
                    return u;   // NOP
            }
    }
    if (kind == BAD) {
        V.unk++;
        return u;
    }
    __m128 a = V.vf[fs], b;
    if (rhs < 4)
        b = vuBc(V.vf[ft], rhs);
    else if (rhs == 4)
        b = V.vf[ft];
    else
        b = _mm_set1_ps(rhs == 5 ? vuReadQ(V) : V.I);
    u.target = dst;
    if (kind == MAX || kind == MIN) {   // sign-magnitude integer compare on the raw bits
        __m128i ia = _mm_castps_si128(a), ib = _mm_castps_si128(b);
        __m128i ka = _mm_xor_si128(ia, _mm_srli_epi32(_mm_srai_epi32(ia, 31), 1)),
                kb = _mm_xor_si128(ib, _mm_srli_epi32(_mm_srai_epi32(ib, 31), 1));
        __m128 gt = _mm_castsi128_ps(_mm_cmpgt_epi32(ka, kb));
        u.val = kind == MAX ? _mm_blendv_ps(b, a, gt) : _mm_blendv_ps(a, b, gt);
        return u;
    }
    a = vuCl(a);
    b = vuCl(b);
    __m128 r;
    if (kind == OPMULA || kind == OPMSUB) {
        a = _mm_shuffle_ps(a, a, 0xc9);
        b = _mm_shuffle_ps(b, b, 0xd2);   // yzx * zxy
        r = _mm_mul_ps(a, b);
        if (kind == OPMSUB)
            r = _mm_sub_ps(vuCl(V.acc), vuCl(r));
        u.dest = dest & 0xe;
    } else
        switch (kind) {
            case ADD:
                r = _mm_add_ps(a, b);
                break;
            case SUB:
                r = _mm_sub_ps(a, b);
                break;
            case MUL:
                r = _mm_mul_ps(a, b);
                break;
            case MADD:
                r = _mm_add_ps(vuCl(V.acc), vuCl(_mm_mul_ps(a, b)));
                break;
            default:
                r = _mm_sub_ps(vuCl(V.acc), vuCl(_mm_mul_ps(a, b)));
                break;
        }
    u.val = vuCl(r);
    if (needMac) {
        u32 z = vuRev[_mm_movemask_ps(_mm_cmpeq_ps(r, _mm_setzero_ps()))] & u.dest,
            s = vuRev[_mm_movemask_ps(r)] & u.dest;
        __m128i e =
            _mm_cmpgt_epi32(_mm_and_si128(_mm_castps_si128(r), _mm_set1_epi32(0x7fffffff)), _mm_set1_epi32(0x7f7fffff));
        u32 o = vuRev[_mm_movemask_ps(_mm_castsi128_ps(e))] & u.dest;
        vuPushFlags(V, z, s, o);
    }
    return u;
}

// ---- lower -------------------------------------------------------------------------------------------
VAI void vuSetVI(VU1State &V, int r, u32 v) {
    if (r & 15)
        V.vi[r & 15] = v & 0xffff;
}
VAI void vuSetVIAlu(VU1State &V, int r, u32 v) {   // a branch in the next cycle still sees the old value
    r &= 15;
    if (!r)
        return;
    if (!(V.viOldReg == (u32)r && V.viOldCycle + 1 == V.cycle))
        V.viOldVal = V.vi[r];
    V.viOldReg = r;
    V.viOldCycle = V.cycle;
    V.vi[r] = v & 0xffff;
}
VAI u32 vuBranchVI(VU1State &V, int r) {
    r &= 15;
    return (r && V.viOldReg == (u32)r && V.viOldCycle + 1 == V.cycle) ? V.viOldVal : V.vi[r];
}
VAI void vuSetVF(VU1State &V, int r, __m128 v, int dest) {
    if (!r)
        return;
    V.vf[r] = vuSel(V.vf[r], v, dest);
    V.rdy[r] =
        _mm_castps_si128(vuSel(_mm_castsi128_ps(V.rdy[r]), _mm_castsi128_ps(_mm_set1_epi32((int)V.cycle + 4)), dest));
}
VAI float vuF(VU1State &V, int r, int k) {
    return ps2f(((const float *)&V.vf[r])[k]);
}
VAI u32 vuU(VU1State &V, int r, int k) {
    u32 u;
    memcpy(&u, (const u8 *)&V.vf[r] + k * 4, 4);
    return u;
}
VAI float *vuMem(u32 a) {
    return (float *)(g_vu1Data + (a & 0x3ff) * 16);
}
VAI int vuFirst(int dest) {
    return dest & 8 ? 0 : dest & 4 ? 1 : dest & 2 ? 2 : 3;
}

VAI bool vuLower(VU1State &V, u32 pc, u32 i) {   // returns true for a taken branch (V.target set)
    u32 op = i >> 25;
    int it = (i >> 16) & 31, is = (i >> 11) & 31, id = (i >> 6) & 31, dest = (i >> 21) & 15;
    u32 imm15 = ((i >> 10) & 0x7800) | (i & 0x7ff), imm12 = ((i >> 10) & 0x800) | (i & 0x7ff), imm24 = i & 0xffffff;
    u32 tgt = (u32)(pc + 8 + vuImm11(i) * 8) & 0x3fff;
    auto VI = [&](int r) __attribute__((always_inline)) -> u32 {
        return V.vi[r & 15];
    };
    auto store = [&](u32 a, __m128 v) __attribute__((always_inline)) {
        float *m = vuMem(a);
        _mm_store_ps(m, vuSel(_mm_load_ps(m), v, dest));
    };
    auto loadI = [&](u32 a) __attribute__((always_inline)) -> u32 {
        u32 w;
        memcpy(&w, vuMem(a) + vuFirst(dest), 4);
        return w;
    };
    auto storeI = [&](u32 a) __attribute__((always_inline)) {
        float *m = vuMem(a);
        _mm_store_ps(m, vuSel(_mm_load_ps(m), _mm_castsi128_ps(_mm_set1_epi32((int)VI(it))), dest));
    };
    auto br = [&](bool c, u32 t) __attribute__((always_inline)) -> bool {
        if (c)
            V.target = t;
        return c;
    };
    switch (op) {
        case 0x00:
            vuSetVF(V, it, _mm_load_ps(vuMem(VI(is) + vuImm11(i))), dest);
            return false;   // LQ
        case 0x01:
            store(VI(it) + vuImm11(i), V.vf[is]);
            return false;                             // SQ
        case 0x04:
            if (dest)
                vuSetVI(V, it, loadI(VI(is) + vuImm11(i)));
            return false;             // ILW
        case 0x05:
            storeI(VI(is) + vuImm11(i));
            return false;                                      // ISW
        case 0x08:
            vuSetVIAlu(V, it, VI(is) + imm15);
            return false;                                // IADDIU
        case 0x09:
            vuSetVIAlu(V, it, VI(is) - imm15);
            return false;                                // ISUBIU
        case 0x10:
            vuDrain(V);
            vuSetVI(V, 1, (V.clip & 0xffffff) == imm24);
            return false;          // FCEQ
        case 0x11:
            V.cqH = V.cqT;
            V.clip = imm24;
            return false;                                     // FCSET
        case 0x12:
            vuDrain(V);
            vuSetVI(V, 1, (V.clip & imm24) != 0);
            return false;                 // FCAND
        case 0x13:
            vuDrain(V);
            vuSetVI(V, 1, ((V.clip | imm24) & 0xffffff) == 0xffffff);
            return false;   // FCOR
        case 0x14:
            vuDrain(V);
            vuSetVI(V, it, (V.status & 0xfff) == imm12);
            return false;          // FSEQ
        case 0x15:
            vuDrain(V);
            V.status = (V.status & 0x3f) | (imm12 & 0xfc0);
            return false;       // FSSET
        case 0x16:
            vuDrain(V);
            vuSetVI(V, it, V.status & imm12);
            return false;                     // FSAND
        case 0x17:
            vuDrain(V);
            vuSetVI(V, it, (V.status | imm12) & 0xfff);
            return false;           // FSOR
        case 0x18:
            vuDrain(V);
            vuSetVI(V, it, (V.mac & 0xffff) == VI(is));
            return false;           // FMEQ
        case 0x1a:
            vuDrain(V);
            vuSetVI(V, it, V.mac & VI(is));
            return false;                       // FMAND
        case 0x1b:
            vuDrain(V);
            vuSetVI(V, it, (V.mac | VI(is)) & 0xffff);
            return false;            // FMOR
        case 0x1c:
            vuDrain(V);
            vuSetVI(V, it, V.clip & 0xfff);
            return false;                       // FCGET
        case 0x20:
            return br(true, tgt);                                                            // B
        case 0x21:
            vuSetVI(V, it, (pc + 16) / 8);
            return br(true, tgt);                            // BAL
        case 0x24:
            return br(true, (vuBranchVI(V, is) * 8) & 0x3fff);                              // JR
        // JALR
        case 0x25: {
            u32 t = (vuBranchVI(V, is) * 8) & 0x3fff;
            vuSetVI(V, it, (pc + 16) / 8);
            return br(true, t);
        }
        case 0x28:
            return br(vuBranchVI(V, it) == vuBranchVI(V, is), tgt);                         // IBEQ
        case 0x29:
            return br(vuBranchVI(V, it) != vuBranchVI(V, is), tgt);                         // IBNE
        case 0x2c:
            return br((s16)vuBranchVI(V, is) < 0, tgt);                                     // IBLTZ
        case 0x2d:
            return br((s16)vuBranchVI(V, is) > 0, tgt);                                     // IBGTZ
        case 0x2e:
            return br((s16)vuBranchVI(V, is) <= 0, tgt);                                    // IBLEZ
        case 0x2f:
            return br((s16)vuBranchVI(V, is) >= 0, tgt);                                    // IBGEZ
        case 0x40:
            break;
        default:
            V.unk++;
            return false;
    }
    switch (i & 63) {
        case 0x30:
            vuSetVIAlu(V, id, VI(is) + VI(it));
            return false;   // IADD
        case 0x31:
            vuSetVIAlu(V, id, VI(is) - VI(it));
            return false;   // ISUB
        case 0x32:
            vuSetVIAlu(V, it, VI(is) + ((s32)(i << 21) >> 27));
            return false;   // IADDI
        case 0x34:
            vuSetVIAlu(V, id, VI(is) & VI(it));
            return false;   // IAND
        case 0x35:
            vuSetVIAlu(V, id, VI(is) | VI(it));
            return false;   // IOR
    }
    if ((i & 63) < 0x3c) {
        V.unk++;
        return false;
    }
    int op2 = ((i >> 4) & 0x7c) | (i & 3), fsf = (i >> 21) & 3, ftf = (i >> 23) & 3;
    switch (op2) {
        case 0x30:
            vuSetVF(V, it, V.vf[is], dest);
            return false;                                            // MOVE
        case 0x31:
            vuSetVF(V, it, _mm_shuffle_ps(V.vf[is], V.vf[is], 0x39), dest);
            return false;            // MR32
        case 0x34:
            vuSetVF(V, it, _mm_load_ps(vuMem(VI(is))), dest);
            vuSetVIAlu(V, is, VI(is) + 1);
            return false;   // LQI
        case 0x35:
            store(VI(it), V.vf[is]);
            vuSetVIAlu(V, it, VI(it) + 1);
            return false;                    // SQI
        case 0x36:
            vuSetVIAlu(V, is, VI(is) - 1);
            vuSetVF(V, it, _mm_load_ps(vuMem(VI(is))), dest);
            return false;   // LQD
        case 0x37:
            vuSetVIAlu(V, it, VI(it) - 1);
            store(VI(it), V.vf[is]);
            return false;                    // SQD
        case 0x38: {   // DIV
            float a = vuF(V, is, fsf), b = vuF(V, it, ftf);
            V.status &= ~0x30u;
            if (b == 0.0f)
                V.status |= (a == 0.0f) ? 0x410 : 0x820;
            vuStartQ(V, fdiv(a, b), 7);
            return false;
        }
        case 0x39: {
            float b = vuF(V, it, ftf);
            V.status &= ~0x30u;
            if (b < 0)
                V.status |= 0x410;
            vuStartQ(V, fsqrt_ps2(b), 7);
            return false;
        }
        case 0x3a: {   // RSQRT
            float a = vuF(V, is, fsf), b = vuF(V, it, ftf);
            V.status &= ~0x30u;
            if (b == 0.0f)
                V.status |= 0x820;
            else if (b < 0.0f)
                V.status |= 0x410;
            vuStartQ(V, fdiv(a, fsqrt_ps2(b)), 13);
            return false;
        }
        case 0x3b:
            return false; // WAITQ (stall done at issue)
        case 0x3c:
            vuSetVIAlu(V, it, vuU(V, is, fsf));
            return false; // MTIR
        case 0x3d:
            vuSetVF(V, it, _mm_castsi128_ps(_mm_set1_epi32((s16)VI(is))), dest);
            return false; // MFIR
        case 0x3e:
            if (dest)
                vuSetVI(V, it, loadI(VI(is)));
            return false; // ILWR
        case 0x3f:
            storeI(VI(is));
            return false; // ISWR
        // RNEXT
        case 0x40: {
            u32 r = V.R, x = (r >> 4) & 1, y = (r >> 22) & 1;
            V.R = (((r << 1) ^ x ^ y) & 0x7fffff) | 0x3f800000;
        }
        // fallthrough
        case 0x41:
            vuSetVF(V, it, _mm_castsi128_ps(_mm_set1_epi32((int)V.R)), dest);
            return false; // RGET
        case 0x42:
            V.R = 0x3f800000u | (vuU(V, is, fsf) & 0x7fffffu);
            return false; // RINIT
        case 0x43:
            V.R = 0x3f800000u | ((V.R ^ vuU(V, is, fsf)) & 0x7fffffu);
            return false; // RXOR
        case 0x64:
            vuSetVF(V, it, _mm_set1_ps(vuReadP(V)), dest);
            return false; // MFP
        // XTOP
        case 0x68: {
            extern u32 g_vu1Top;
            vuSetVI(V, it, g_vu1Top);
            return false;
        }
        // XITOP
        case 0x69: {
            extern u32 g_vu1Itop;
            vuSetVI(V, it, g_vu1Itop);
            return false;
        }
        case 0x6c:
            vu1_xgkick(VI(is));
            return false; // XGKICK
        case 0x7b:
            return false; // WAITP
    }
    if (op2 >= 0x70 && op2 <= 0x7e) { // EFU
        float x = vuF(V, is, 0), y = vuF(V, is, 1), z = vuF(V, is, 2), w = vuF(V, is, 3), f = vuF(V, is, fsf);
        switch (op2) {
            case 0x70:
                vuStartP(V, ps2f(x * x + y * y + z * z), 11);
                return false;
            case 0x71:
                vuStartP(V, fdiv(1.0f, x * x + y * y + z * z), 18);
                return false;
            case 0x72:
                vuStartP(V, fsqrt_ps2(x * x + y * y + z * z), 18);
                return false;
            case 0x73:
                vuStartP(V, fdiv(1.0f, fsqrt_ps2(x * x + y * y + z * z)), 24);
                return false;
            case 0x74:
                vuStartP(V, ps2f(atan2f(y, x)), 54);
                return false;
            case 0x75:
                vuStartP(V, ps2f(atan2f(z, x)), 54);
                return false;
            case 0x76:
                vuStartP(V, ps2f(x + y + z + w), 12);
                return false;
            case 0x78:
                vuStartP(V, fsqrt_ps2(f), 12);
                return false;
            case 0x79:
                vuStartP(V, fdiv(1.0f, fsqrt_ps2(f)), 18);
                return false;
            case 0x7a:
                vuStartP(V, fdiv(1.0f, f), 12);
                return false;
            case 0x7c:
                vuStartP(V, ps2f(sinf(f)), 29);
                return false;
            case 0x7d:
                vuStartP(V, ps2f(atanf(f)), 54);
                return false;
            case 0x7e:
                vuStartP(V, ps2f(expf(-f)), 44);
                return false;
        }
    }
    V.unk++;
    return false;
}

// Execute one instruction pair. chk = check VF hazards (the generator proves when it can be skipped).
VAI bool vuPair(VU1State &V, u32 lo, u32 up, u32 pc, bool chk, bool needMac) {
    const bool ibit = up & 0x80000000u;
    if (chk)
        vuHazard(V, lo, up);
    if (!ibit) {
        int w = vuPipe(lo);
        if (w == 1 && V.qPend) {
            if (V.qReady > V.cycle)
                V.cycle = V.qReady;
            vuReadQ(V);
        }
        if (w == 2 && V.pPend) {
            if (V.pReady > V.cycle)
                V.cycle = V.pReady;
            vuReadP(V);
        }
    }
    VuUp u = vuUpper(V, up, needMac);
    bool taken = false;
    if (ibit)
        memcpy(&V.I, &lo, 4);
    else
        taken = vuLower(V, pc, lo);
    if (u.target == 32)
        V.acc = vuSel(V.acc, u.val, u.dest);
    else if (u.target > 0)
        vuSetVF(V, u.target, u.val, u.dest);
    if (u.clip) {
        if (V.cqT - V.cqH >= 8)
            vuDrain(V);
        u32 prev = V.cqH == V.cqT ? V.clip : V.cq[(V.cqT - 1) & 15].clip;
        V.cq[V.cqT++ & 15] = {V.cycle + 4, ((prev << 6) | u.clipv) & 0xffffff};
    }
    V.cycle++;
    return taken;
}

// ---- recompiled programs (gen_vu1/) ---------------------------------------------------------------
struct Vu1Prog {
    const char *name;
    const u8 *image;
    u32 size;
    const u8 *label; // one byte per pair: 1 if run() can be entered there
    int (*run)(u32 pc); // >= 0: continue in the interpreter at this pc;  < 0: program ended, ~result = next pc
};
extern const Vu1Prog g_vu1Progs[];
extern const int g_vu1ProgCount;
