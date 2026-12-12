// Roadkill static recompilation runtime - shared header for generated code and runtime.
#pragma once
#include <cstdint>
#include <cstring>
#include <cmath>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;
typedef unsigned __int128 u128;
typedef __int128 s128;

union alignas(16) GPR {
    u128 q;
    u64 d[2];
    s64 sd[2];
    u32 w[4];
    s32 sw[4];
    u16 h[8];
    s16 sh[8];
    u8 b[16];
    s8 sb[16];
};
union alignas(16) VF {
    float f[4];
    u32 u[4];
    s32 s[4];
    u128 q;
};
union FPR {
    float f;
    u32 u;
    s32 s;
};

struct alignas(16) R5900 {
    GPR r[32];
    GPR hi, lo;              // d[0] = HI/LO, d[1] = HI1/LO1
    u32 sa;                  // shift amount in bytes (0-15)
    FPR f[32];
    FPR facc;
    u32 fcr31;
    VF vf[32];
    VF vacc;
    u32 vi[32];              // 0-15 integer regs, 16 status, 17 MAC, 18 clip, 20 R, 21 I, 22 Q, ...
    u32 cop0[32];
    u32 pc;                  // last indirect target / diagnostics
};

enum { VI_STATUS = 16, VI_MAC = 17, VI_CLIP = 18, VI_R = 20, VI_I = 21, VI_Q = 22, VI_P = 23 };

typedef void (*GuestFn)(R5900 *);

// ---- memory -------------------------------------------------------------------------------------
constexpr u32 RAM_SIZE = 32u << 20;
extern u8 *g_ram;    // 32 MB
extern u8 *g_spr;    // 16 KB scratchpad

u8 mem_rd8_slow(u32 a);
u16 mem_rd16_slow(u32 a);
u32 mem_rd32_slow(u32 a);
u64 mem_rd64_slow(u32 a);
u128 mem_rd128_slow(u32 a);
void mem_wr8_slow(u32 a, u8 v);
void mem_wr16_slow(u32 a, u16 v);
void mem_wr32_slow(u32 a, u32 v);
void mem_wr64_slow(u32 a, u64 v);
void mem_wr128_slow(u32 a, u128 v);

static inline u8 rd8(u32 a) {
    if (a < RAM_SIZE)
        return g_ram[a];
    return mem_rd8_slow(a);
}
static inline u16 rd16(u32 a) {
    if (a < RAM_SIZE) {
        u16 v;
        memcpy(&v, g_ram + a, 2);
        return v;
    }
    return mem_rd16_slow(a);
}
static inline u32 rd32(u32 a) {
    if (a < RAM_SIZE) {
        u32 v;
        memcpy(&v, g_ram + a, 4);
        return v;
    }
    return mem_rd32_slow(a);
}
static inline u64 rd64(u32 a) {
    if (a < RAM_SIZE) {
        u64 v;
        memcpy(&v, g_ram + a, 8);
        return v;
    }
    return mem_rd64_slow(a);
}
static inline u128 rd128(u32 a) {
    a &= ~15u;
    if (a < RAM_SIZE) {
        u128 v;
        memcpy(&v, g_ram + a, 16);
        return v;
    }
    return mem_rd128_slow(a);
}
static inline void wr8(u32 a, u8 v) {
    if (a < RAM_SIZE) {
        g_ram[a] = v;
        return;
    }
    mem_wr8_slow(a, v);
}
static inline void wr16(u32 a, u16 v) {
    if (a < RAM_SIZE) {
        memcpy(g_ram + a, &v, 2);
        return;
    }
    mem_wr16_slow(a, v);
}
static inline void wr32(u32 a, u32 v) {
    if (a < RAM_SIZE) {
        memcpy(g_ram + a, &v, 4);
        return;
    }
    mem_wr32_slow(a, v);
}
static inline void wr64(u32 a, u64 v) {
    if (a < RAM_SIZE) {
        memcpy(g_ram + a, &v, 8);
        return;
    }
    mem_wr64_slow(a, v);
}
static inline void wr128(u32 a, u128 v) {
    a &= ~15u;
    if (a < RAM_SIZE) {
        memcpy(g_ram + a, &v, 16);
        return;
    }
    mem_wr128_slow(a, v);
}

// unaligned left/right loads and stores (little-endian semantics)
static inline u32 op_lwl(u32 a, u32 rt) {
    u32 sh = a & 3;
    u32 m = rd32(a & ~3u);
    return (rt & (0x00ffffffu >> (sh * 8))) | (m << (24 - sh * 8));
}
static inline u32 op_lwr(u32 a, u32 rt) {
    u32 sh = a & 3;
    u32 m = rd32(a & ~3u);
    return sh == 0 ? m : ((rt & (0xffffff00u << (24 - sh * 8))) | (m >> (sh * 8)));
}
static inline void op_swl(u32 a, u32 rt) {
    u32 sh = a & 3;
    u32 m = rd32(a & ~3u);
    wr32(a & ~3u, (rt >> (24 - sh * 8)) | (sh == 3 ? 0 : (m & (0xffffff00u << (sh * 8)))));
}
static inline void op_swr(u32 a, u32 rt) {
    u32 sh = a & 3;
    u32 m = rd32(a & ~3u);
    wr32(a & ~3u, (rt << (sh * 8)) | (sh == 0 ? 0 : (m & (0x00ffffffu >> (24 - sh * 8)))));
}
static inline u64 op_ldl(u32 a, u64 rt) {
    u32 sh = a & 7;
    u64 m = rd64(a & ~7u);
    return sh == 7 ? m : ((rt & (0x00ffffffffffffffull >> (sh * 8))) | (m << (56 - sh * 8)));
}
static inline u64 op_ldr(u32 a, u64 rt) {
    u32 sh = a & 7;
    u64 m = rd64(a & ~7u);
    return sh == 0 ? m : ((rt & (0xffffffffffffff00ull << (56 - sh * 8))) | (m >> (sh * 8)));
}
static inline void op_sdl(u32 a, u64 rt) {
    u32 sh = a & 7;
    u64 m = rd64(a & ~7u);
    wr64(a & ~7u, (rt >> (56 - sh * 8)) | (sh == 7 ? 0 : (m & (0xffffffffffffff00ull << (sh * 8)))));
}
static inline void op_sdr(u32 a, u64 rt) {
    u32 sh = a & 7;
    u64 m = rd64(a & ~7u);
    wr64(a & ~7u, (rt << (sh * 8)) | (sh == 0 ? 0 : (m & (0x00ffffffffffffffull >> (56 - sh * 8)))));
}

// ---- PS2 float behaviour (no Inf/NaN/denormals) ---------------------------------------------------
static inline float ps2f(float x) {
    u32 u;
    memcpy(&u, &x, 4);
    u32 e = u & 0x7f800000u;
    if (e == 0x7f800000u)
        u = (u & 0x80000000u) | 0x7f7fffffu;   // Inf/NaN -> +-max
    else if (e == 0)
        u &= 0x80000000u;                            // denormal -> +-0
    memcpy(&x, &u, 4);
    return x;
}
static inline float fadd(float a, float b) {
    return ps2f(ps2f(a) + ps2f(b));
}
static inline float fsub(float a, float b) {
    return ps2f(ps2f(a) - ps2f(b));
}
static inline float fmul(float a, float b) {
    return ps2f(ps2f(a) * ps2f(b));
}
static inline float fdiv(float a, float b) {
    a = ps2f(a);
    b = ps2f(b);
    if (b == 0.0f) {
        u32 s = ((*(u32 *)&a) ^ (*(u32 *)&b)) & 0x80000000u;
        u32 r = s | 0x7f7fffffu;
        float f;
        memcpy(&f, &r, 4);
        return f;
    }
    return ps2f(a / b);
}
static inline float fsqrt_ps2(float a) {
    return ps2f(sqrtf(fabsf(ps2f(a))));
}
static inline s32 cvt_w_s(float f) {
    u32 u;
    memcpy(&u, &f, 4);
    if ((u & 0x7f800000u) >= 0x4f000000u)
        return (u & 0x80000000u) ? (s32)0x80000000 : 0x7fffffff;
    return (s32)f;
}

// ---- runtime entry points used by generated code ---------------------------------------------------
void rt_syscall(R5900 *c, u32 pc);
void rt_break(R5900 *c, u32 pc);
void rt_unimpl(R5900 *c, u32 pc, const char *what);
void rt_call_indirect(R5900 *c, u32 target, u32 from_pc);   // jalr / jr into a function entry
void rt_jump_out(R5900 *c, u32 target, u32 from_pc);        // jump to an address that is not a known entry
u32 rt_cop0_read(R5900 *c, int reg);
void rt_cop0_write(R5900 *c, int reg, u32 v);
void rt_vu0_callms(R5900 *c, u32 addr);
GuestFn rt_lookup(u32 addr);

// VU0 macro-mode helpers (runtime/vu0.cpp)
void vu_clipw(R5900 *c, int fs, int ft);
void vu_div(R5900 *c, int fs, int fsf, int ft, int ftf);
void vu_sqrt(R5900 *c, int ft, int ftf);
void vu_rsqrt(R5900 *c, int fs, int fsf, int ft, int ftf);
void vu_mac(R5900 *c, const VF &r, int dest);   // update MAC/status flags from a result
