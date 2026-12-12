// Runtime-internal declarations (not used by generated code).
#pragma once
#include "ps2rt.h"
#include <string>
#include <cstdio>

extern R5900 g_ctx;
extern FILE *g_log;
void rt_log(const char *fmt, ...) __attribute__((format(gnu_printf, 1, 2)));
[[noreturn]] void rt_fatal(R5900 *c, const char *fmt, ...) __attribute__((format(gnu_printf, 2, 3)));
std::string rt_funcname(u32 addr);          // "F_xxxxxxxx+off" for diagnostics

// guest helpers
// a0-a3, t0-t3
static inline u32 arg(R5900 *c, int n) {
    return c->r[4 + n].w[0];
}
static inline void ret(R5900 *c, s64 v) {
    c->r[2].sd[0] = v;
}
std::string guest_str(u32 addr, size_t max = 512);
void guest_call(R5900 *c, u32 fn, u32 a0 = 0, u32 a1 = 0, u32 a2 = 0,
                u32 a3 = 0);  // run a guest function as an interrupt

// hardware
void hw_init();
u32 hw_read32(u32 a);
void hw_write32(u32 a, u32 v);
u64 hw_read64(u32 a);
void hw_write64(u32 a, u64 v);
void intc_raise(int cause);
void hw_poll_vblank();
void hw_wait_vblank();                      // sleep until the next VBLANK is due, then deliver it
void dmac_complete(int ch);

// Sync mode (RK_SYNC=1, needed for lockstep multiplayer): game time advances only by VBLANKs, and a VBLANK is delivered only where
// the game waits for one, so two PCs given the same input run the same frames. Timers, sound state and the clock follow game time.
bool rt_sync();
u64 rt_sync_clock(); // virtual Count (294.912 MHz ticks); each read moves it on and may deliver a VBLANK
void spu_vblank(); // sync mode: advance the sound chip by one VBLANK of samples

// kernel state shared with HLE
struct Handler {
    int id;
    u32 fn, arg;
    bool enabled;
};
void kernel_init(u32 stackTop);

// ISO
bool iso_open(const std::string &path);
bool iso_find(const std::string &name, u32 &lsn, u32 &size);
bool iso_read(u32 lsn, u32 sectors, u8 *dst);

extern std::string g_hostDir;
