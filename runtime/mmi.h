// R5900 MMI (128-bit multimedia) and multiply/divide helpers for generated code.
#pragma once
#include "ps2rt.h"

#define MMI(name) static inline void mmi_##name(GPR &d, GPR s, GPR t, int sa)
#define LANES(n, expr)                                                                                                 \
    {                                                                                                                  \
        GPR r;                                                                                                         \
        for (int k = 0; k < n; k++) {                                                                                  \
            expr;                                                                                                      \
        }                                                                                                              \
        d = r;                                                                                                         \
    }
template <class T> static inline T sat(s64 v, s64 lo, s64 hi) {
    return (T)(v < lo ? lo : v > hi ? hi : v);
}

// ---- arithmetic
MMI(paddw)
LANES(4, r.w[k] = s.w[k] + t.w[k])
MMI(psubw)
LANES(4, r.w[k] = s.w[k] - t.w[k])
MMI(paddh) LANES(8, r.h[k] = s.h[k] + t.h[k]) MMI(psubh) LANES(8, r.h[k] = s.h[k] - t.h[k]) MMI(paddb)
    LANES(16, r.b[k] = s.b[k] + t.b[k]) MMI(psubb) LANES(16, r.b[k] = s.b[k] - t.b[k]) MMI(paddsw)
        LANES(4, r.sw[k] = sat<s32>((s64)s.sw[k] + t.sw[k], INT32_MIN, INT32_MAX)) MMI(psubsw)
            LANES(4, r.sw[k] = sat<s32>((s64)s.sw[k] - t.sw[k], INT32_MIN, INT32_MAX)) MMI(paddsh)
                LANES(8, r.sh[k] = sat<s16>((s64)s.sh[k] + t.sh[k], -32768, 32767)) MMI(psubsh)
                    LANES(8, r.sh[k] = sat<s16>((s64)s.sh[k] - t.sh[k], -32768, 32767)) MMI(paddsb)
                        LANES(16, r.sb[k] = sat<s8>((s64)s.sb[k] + t.sb[k], -128, 127)) MMI(psubsb)
                            LANES(16, r.sb[k] = sat<s8>((s64)s.sb[k] - t.sb[k], -128, 127)) MMI(padduw)
                                LANES(4, r.w[k] = sat<u32>((s64)s.w[k] + t.w[k], 0, UINT32_MAX)) MMI(psubuw)
                                    LANES(4, r.w[k] = sat<u32>((s64)s.w[k] - t.w[k], 0, UINT32_MAX)) MMI(padduh)
                                        LANES(8, r.h[k] = sat<u16>((s64)s.h[k] + t.h[k], 0, 65535)) MMI(psubuh)
                                            LANES(8, r.h[k] = sat<u16>((s64)s.h[k] - t.h[k], 0, 65535)) MMI(paddub)
                                                LANES(16, r.b[k] = sat<u8>((s64)s.b[k] + t.b[k], 0, 255)) MMI(psubub)
                                                    LANES(16, r.b[k] = sat<u8>((s64)s.b[k] - t.b[k], 0, 255)) MMI(pabsw)
                                                        LANES(4, r.sw[k] = t.sw[k] == INT32_MIN
                                                                               ? INT32_MAX
                                                                               : (t.sw[k] < 0 ? -t.sw[k] : t.sw[k]))
                                                            MMI(pabsh) LANES(8, r.sh[k] = t.sh[k] == -32768
                                                                                              ? 32767
                                                                                              : (t.sh[k] < 0 ? -t.sh[k]
                                                                                                             : t.sh[k]))

    // ---- compare / min / max
    MMI(pcgtw) LANES(4, r.w[k] = s.sw[k] > t.sw[k] ? 0xffffffffu : 0) MMI(pcgth)
        LANES(8, r.h[k] = s.sh[k] > t.sh[k] ? 0xffff : 0) MMI(pcgtb) LANES(16, r.b[k] = s.sb[k] > t.sb[k] ? 0xff : 0)
            MMI(pceqw) LANES(4, r.w[k] = s.w[k] == t.w[k] ? 0xffffffffu : 0) MMI(pceqh)
                LANES(8, r.h[k] = s.h[k] == t.h[k] ? 0xffff : 0) MMI(pceqb)
                    LANES(16, r.b[k] = s.b[k] == t.b[k] ? 0xff : 0) MMI(pmaxw)
                        LANES(4, r.sw[k] = s.sw[k] > t.sw[k] ? s.sw[k] : t.sw[k]) MMI(pminw)
                            LANES(4, r.sw[k] = s.sw[k] < t.sw[k] ? s.sw[k] : t.sw[k]) MMI(pmaxh)
                                LANES(8, r.sh[k] = s.sh[k] > t.sh[k] ? s.sh[k] : t.sh[k]) MMI(pminh)
                                    LANES(8, r.sh[k] = s.sh[k] < t.sh[k] ? s.sh[k] : t.sh[k])

    // ---- logic
    MMI(pand) {
    d.q = s.q & t.q;
}
MMI(por) {
    d.q = s.q | t.q;
}
MMI(pxor) {
    d.q = s.q ^ t.q;
}
MMI(pnor) {
    d.q = ~(s.q | t.q);
}

// ---- shifts (rt, sa)
MMI(psllh)
LANES(8, r.h[k] = (u16)(t.h[k] << (sa & 15)))
MMI(psrlh)
LANES(8, r.h[k] = (u16)(t.h[k] >> (sa & 15)))
MMI(psrah) LANES(8, r.sh[k] = (s16)(t.sh[k] >> (sa & 15))) MMI(psllw) LANES(4, r.w[k] = t.w[k] << (sa & 31)) MMI(psrlw)
    LANES(4, r.w[k] = t.w[k] >> (sa & 31)) MMI(psraw) LANES(4, r.sw[k] = t.sw[k] >> (sa & 31))

    // ---- pack / extend / copy
    MMI(pextlw) {
    GPR r;
    r.w[0] = t.w[0];
    r.w[1] = s.w[0];
    r.w[2] = t.w[1];
    r.w[3] = s.w[1];
    d = r;
}
MMI(pextuw) {
    GPR r;
    r.w[0] = t.w[2];
    r.w[1] = s.w[2];
    r.w[2] = t.w[3];
    r.w[3] = s.w[3];
    d = r;
}
MMI(pextlh)
LANES(4, (r.h[2 * k] = t.h[k], r.h[2 * k + 1] = s.h[k]))
MMI(pextuh)
LANES(4, (r.h[2 * k] = t.h[4 + k], r.h[2 * k + 1] = s.h[4 + k]))
MMI(pextlb) LANES(8, (r.b[2 * k] = t.b[k], r.b[2 * k + 1] = s.b[k])) MMI(pextub)
    LANES(8, (r.b[2 * k] = t.b[8 + k], r.b[2 * k + 1] = s.b[8 + k])) MMI(ppacw) {
    GPR r;
    r.w[0] = t.w[0];
    r.w[1] = t.w[2];
    r.w[2] = s.w[0];
    r.w[3] = s.w[2];
    d = r;
}
MMI(ppach)
LANES(4, (r.h[k] = t.h[2 * k], r.h[4 + k] = s.h[2 * k]))
MMI(ppacb) LANES(8, (r.b[k] = t.b[2 * k], r.b[8 + k] = s.b[2 * k])) MMI(pcpyld) {
    GPR r;
    r.d[0] = t.d[0];
    r.d[1] = s.d[0];
    d = r;
}
MMI(pcpyud) {
    GPR r;
    r.d[0] = s.d[1];
    r.d[1] = t.d[1];
    d = r;
}
MMI(pcpyh) {
    GPR r;
    for (int k = 0; k < 4; k++) {
        r.h[k] = t.h[0];
        r.h[4 + k] = t.h[4];
    }
    d = r;
}
MMI(pinth)
LANES(4, (r.h[2 * k] = t.h[k], r.h[2 * k + 1] = s.h[4 + k]))
MMI(pinteh) LANES(4, (r.h[2 * k] = t.h[2 * k], r.h[2 * k + 1] = s.h[2 * k])) MMI(pexeh) {
    GPR r = t;
    r.h[0] = t.h[2];
    r.h[2] = t.h[0];
    r.h[4] = t.h[6];
    r.h[6] = t.h[4];
    d = r;
}
MMI(prevh) {
    GPR r;
    for (int k = 0; k < 4; k++) {
        r.h[k] = t.h[3 - k];
        r.h[4 + k] = t.h[7 - k];
    }
    d = r;
}
MMI(pexew) {
    GPR r = t;
    r.w[0] = t.w[2];
    r.w[2] = t.w[0];
    d = r;
}
MMI(prot3w) {
    GPR r = t;
    r.w[0] = t.w[1];
    r.w[1] = t.w[2];
    r.w[2] = t.w[0];
    d = r;
}
MMI(pexch) {
    GPR r = t;
    r.h[1] = t.h[2];
    r.h[2] = t.h[1];
    r.h[5] = t.h[6];
    r.h[6] = t.h[5];
    d = r;
}
MMI(pexcw) {
    GPR r = t;
    r.w[1] = t.w[2];
    r.w[2] = t.w[1];
    d = r;
}
MMI(plzcw) {
    GPR r = d;
    for (int k = 0; k < 2; k++) {
        u32 v = s.w[k];
        if (v & 0x80000000u)
            v = ~v;
        r.w[k] = (v == 0 ? 32 : __builtin_clz(v)) - 1;
    }
    d.d[0] = r.d[0];
}

// ---- multiply / divide
static inline void mmi_div(R5900 *c, int rs, int rt, int p) {
    s32 a = c->r[rs].sw[0], b = c->r[rt].sw[0];
    s32 q, r;
    if (b == 0) {
        q = a >= 0 ? -1 : 1;
        r = a;
    } else if (a == INT32_MIN && b == -1) {
        q = INT32_MIN;
        r = 0;
    } else {
        q = a / b;
        r = a % b;
    }
    c->lo.sd[p] = q;
    c->hi.sd[p] = r;
}
static inline void mmi_divu(R5900 *c, int rs, int rt, int p) {
    u32 a = c->r[rs].w[0], b = c->r[rt].w[0];
    if (b == 0) {
        c->lo.sd[p] = -1;
        c->hi.sd[p] = (s32)a;
        return;
    }
    c->lo.sd[p] = (s32)(a / b);
    c->hi.sd[p] = (s32)(a % b);
}
static inline void mmi_pmultw(R5900 *c, int rd, int rs, int rt) {
    for (int k = 0; k < 2; k++) {
        s64 p = (s64)c->r[rs].sw[2 * k] * c->r[rt].sw[2 * k];
        c->lo.sd[k] = (s32)p;
        c->hi.sd[k] = (s32)(p >> 32);
        if (rd)
            c->r[rd].sd[k] = p;
    }
}
static inline void mmi_pmultuw(R5900 *c, int rd, int rs, int rt) {
    for (int k = 0; k < 2; k++) {
        u64 p = (u64)c->r[rs].w[2 * k] * c->r[rt].w[2 * k];
        c->lo.sd[k] = (s32)(u32)p;
        c->hi.sd[k] = (s32)(u32)(p >> 32);
        if (rd)
            c->r[rd].d[k] = p;
    }
}
static inline void mmi_qfsrv(R5900 *c, int rd, int rs, int rt) {
    u32 sh = (c->sa & 15) * 8;
    u128 lo = c->r[rt].q, hi = c->r[rs].q;
    c->r[rd].q = sh == 0 ? lo : ((lo >> sh) | (hi << (128 - sh)));
}
static inline void mmi_pmfhl(R5900 *c, int rd, int sa) {
    GPR r, &hi = c->hi, &lo = c->lo;
    switch (sa) {
        case 0:
            r.w[0] = lo.w[0];
            r.w[1] = hi.w[0];
            r.w[2] = lo.w[2];
            r.w[3] = hi.w[2];
            break;   // LW
        case 1:
            r.w[0] = lo.w[1];
            r.w[1] = hi.w[1];
            r.w[2] = lo.w[3];
            r.w[3] = hi.w[3];
            break;   // UW
        case 3:
            r.h[0] = lo.h[0];
            r.h[1] = lo.h[2];
            r.h[2] = hi.h[0];
            r.h[3] = hi.h[2];
            r.h[4] = lo.h[4];
            r.h[5] = lo.h[6];
            r.h[6] = hi.h[4];
            r.h[7] = hi.h[6];
            break;       // LH
        default:
            rt_unimpl(c, 0, "pmfhl variant");
            return;
    }
    c->r[rd] = r;
}
