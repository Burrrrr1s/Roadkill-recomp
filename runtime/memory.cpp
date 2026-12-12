// Guest memory: RAM mirrors, scratchpad, VU memory, hardware registers.
#include "rt.h"
#include <set>

u8 *g_ram, *g_spr;
alignas(64) static u8 g_vumem[0x10000];        // 0x11000000-0x1100ffff (VU0/VU1 micro + data)
u8 *g_vu1Micro = g_vumem + 0x8000, *g_vu1Data = g_vumem + 0xc000;
static std::set<u32> g_warned;

enum Kind { K_PTR, K_HW, K_NONE };
static inline Kind resolve(u32 &a, u8 *&p) {   // a is rewritten to the physical address for K_HW
    if (a >= 0x70000000u && a < 0x70004000u) {
        p = g_spr + (a - 0x70000000u);
        return K_PTR;
    }
    u32 phys;
    if (a >= 0x80000000u)
        phys = a & 0x1fffffffu;
    else if (a >= 0x20000000u && a < 0x40000000u)
        phys = a & 0x0fffffffu;
    else
        phys = a;
    if (phys < RAM_SIZE) {
        p = g_ram + phys;
        return K_PTR;
    }
    if (phys >= 0x11000000u && phys < 0x11010000u) {
        p = g_vumem + (phys - 0x11000000u);
        return K_PTR;
    }
    if ((phys >= 0x10000000u && phys < 0x10010000u) || (phys >= 0x12000000u && phys < 0x12002000u)) {
        a = phys;
        return K_HW;
    }
    return K_NONE;
}
static void warnOnce(u32 a, const char *what) {
    if (g_warned.insert(a & ~15u).second)
        rt_log("[mem] %s unmapped address %08x (pc func %s)\n", what, a, rt_funcname(g_ctx.pc).c_str());
}

template <class T> static T rdT(u32 a) {
    u32 orig = a;
    (void)orig;
    u8 *p;
    switch (resolve(a, p)) {
        case K_PTR: {
            T v;
            memcpy(&v, p, sizeof(T));
            return v;
        }
        case K_HW:
            if (sizeof(T) == 8)
                return (T)hw_read64(a);
            if (sizeof(T) == 16) {
                u128 lo = hw_read64(a), hi = hw_read64(a + 8);
                return (T)(lo | (hi << 64));
            }
            return (T)(hw_read32(a & ~3u) >> ((a & 3) * 8));
        default:
            warnOnce(orig, "read");
            return 0;
    }
}
template <class T> static void wrT(u32 a, T v) {
    u8 *p;
    switch (resolve(a, p)) {
        case K_PTR:
            memcpy(p, &v, sizeof(T));
            return;
        case K_HW:
            if (sizeof(T) == 8) {
                hw_write64(a, (u64)v);
                return;
            }
            if (sizeof(T) == 16) {
                hw_write64(a, (u64)v);
                hw_write64(a + 8, (u64)((u128)v >> 64));
                return;
            }
            hw_write32(a & ~3u, (u32)v);   // narrow HW writes are treated as 32-bit
            return;
        default:
            warnOnce(a, "write");
    }
}

u8 mem_rd8_slow(u32 a) {
    return rdT<u8>(a);
}
u16 mem_rd16_slow(u32 a) {
    return rdT<u16>(a);
}
u32 mem_rd32_slow(u32 a) {
    return rdT<u32>(a);
}
u64 mem_rd64_slow(u32 a) {
    return rdT<u64>(a);
}
u128 mem_rd128_slow(u32 a) {
    return rdT<u128>(a);
}
void mem_wr8_slow(u32 a, u8 v) {
    wrT(a, v);
}
void mem_wr16_slow(u32 a, u16 v) {
    wrT(a, v);
}
void mem_wr32_slow(u32 a, u32 v) {
    wrT(a, v);
}
void mem_wr64_slow(u32 a, u64 v) {
    wrT(a, v);
}
void mem_wr128_slow(u32 a, u128 v) {
    wrT(a, v);
}

std::string guest_str(u32 a, size_t max) {
    std::string s;
    for (size_t k = 0; k < max; k++) {
        char ch = (char)rd8(a + k);
        if (!ch)
            break;
        s += ch;
    }
    return s;
}
