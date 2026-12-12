// EE kernel HLE: syscalls, interrupt/DMAC handler delivery, semaphores, thread stubs, COP0, dispatch, diagnostics.
#include "rt.h"
#include <map>
#include <vector>
#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdlib>
#include <thread>

R5900 g_ctx;
FILE *g_log;

struct FnEntry {
    u32 addr;
    GuestFn fn;
};
extern const FnEntry g_fntab[];
extern const int g_fntab_n;

// ------------------------------------------------------------------ logging / diagnostics
void rt_log(const char *f, ...) {
    va_list ap;
    va_start(ap, f);
    vfprintf(stdout, f, ap);
    va_end(ap);
    if (g_log) {
        va_start(ap, f);
        vfprintf(g_log, f, ap);
        va_end(ap);
        fflush(g_log);
    }
    fflush(stdout);
}
static const FnEntry *findFn(u32 a, bool exact) {
    int lo = 0, hi = g_fntab_n - 1, best = -1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (g_fntab[m].addr <= a) {
            best = m;
            lo = m + 1;
        } else
            hi = m - 1;
    }
    if (best < 0)
        return nullptr;
    if (exact && g_fntab[best].addr != a)
        return nullptr;
    return &g_fntab[best];
}
std::string rt_funcname(u32 a) {
    const FnEntry *e = findFn(a, false);
    char b[64];
    if (!e)
        snprintf(b, sizeof b, "%08x", a);
    else
        snprintf(b, sizeof b, "F_%08x+0x%x", e->addr, a - e->addr);
    return b;
}
static const char *RN[32] = {"zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2",
                             "t3",   "t4", "t5", "t6", "t7", "s0", "s1", "s2", "s3", "s4", "s5",
                             "s6",   "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};
[[noreturn]] void rt_fatal(R5900 *c, const char *f, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, f);
    vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    rt_log("\n*** FATAL: %s\n", buf);
    for (int k = 0; k < 32; k++)
        rt_log("  %-4s %016llx%s", RN[k], (unsigned long long)c->r[k].d[0], (k % 4 == 3) ? "\n" : "");
    rt_log("  ra -> %s\n", rt_funcname(c->r[31].w[0]).c_str());
    if (g_log)
        fclose(g_log);
    exit(1);
}

// ------------------------------------------------------------------ dispatch
GuestFn rt_lookup(u32 a) {
    const FnEntry *e = findFn(a, true);
    return e ? e->fn : nullptr;
}
void rt_call_indirect(R5900 *c, u32 t, u32 from) {
    const FnEntry *e = findFn(t, true);
    if (!e)
        rt_fatal(c, "indirect transfer to %08x (not a function entry; inside %s) from %s", t, rt_funcname(t).c_str(),
                 rt_funcname(from).c_str());
    c->pc = t;
    e->fn(c);
}
void rt_jump_out(R5900 *c, u32 t, u32 from) {
    rt_fatal(c, "jump to %08x (%s) from %s", t, rt_funcname(t).c_str(), rt_funcname(from).c_str());
}
void rt_unimpl(R5900 *c, u32 pc, const char *w) {
    rt_fatal(c, "unimplemented %s at %08x (%s)", w, pc, rt_funcname(pc).c_str());
}
void rt_break(R5900 *c, u32 pc) {
    // engine assert macro stores __FILE__/__LINE__ at 0x4cc174/0x4cc178 before calling the handler at 0x1aba80
    u32 file = rd32(0x4cc174), line = rd32(0x4cc178);
    if (file)
        rt_log("[assert] %s:%u\n", guest_str(file).c_str(), line);
    // the handler formats its message into a buffer on the stack; show printable strings near sp
    std::string best;
    for (u32 a = c->r[29].w[0]; a < c->r[29].w[0] + 0x400 && a < RAM_SIZE - 200; a++) {
        std::string s = guest_str(a, 200);
        bool ok = s.size() >= 12;
        for (char ch : s)
            if ((unsigned char)ch < 0x20 && ch != '\n') {
                ok = false;
                break;
            }
        if (ok && s.size() > best.size())
            best = s;
        if (!s.empty())
            a += (u32)s.size();
    }
    if (!best.empty())
        rt_log("[assert] message: %s\n", best.c_str());
    rt_fatal(c, "BREAK at %08x (%s)", pc, rt_funcname(pc).c_str());
}
void rt_vu0_callms(R5900 *c, u32 addr) {
    rt_fatal(c, "VCALLMS %x (VU0 micro mode not supported)", addr);
}

// ------------------------------------------------------------------ COP0
static auto g_t0 = std::chrono::steady_clock::now();
u32 rt_cop0_read(R5900 *c, int reg) {
    if (reg == 9) {   // Count: 294.912 MHz
        if (rt_sync())
            return (u32)rt_sync_clock();
        hw_poll_vblank();
        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - g_t0).count();
        return (u32)((u64)ns * 294912ull / 1000000ull);
    }
    return c->cop0[reg];
}
void rt_cop0_write(R5900 *c, int reg, u32 v) {
    c->cop0[reg] = v;
}

// ------------------------------------------------------------------ interrupts
static std::vector<Handler> g_intc[16], g_dmac[16];
static u32 g_intcEnabled = 0, g_dmacEnabled = 0;
static int g_nextHandler = 1;
static int g_inInterrupt = 0;

void guest_call(R5900 *c, u32 fn, u32 a0, u32 a1, u32 a2, u32 a3) {
    if (g_inInterrupt)
        return;   // no nesting
    g_inInterrupt++;
    R5900 saved = *c;
    c->r[4].sd[0] = (s32)a0;
    c->r[5].sd[0] = (s32)a1;
    c->r[6].sd[0] = (s32)a2;
    c->r[7].sd[0] = (s32)a3;
    c->r[29].sd[0] = (s32)((c->r[29].w[0] - 0x800) & ~15u);   // interrupt frame below current stack
    c->r[31].d[0] = 0;
    rt_call_indirect(c, fn, 0);
    *c = saved;
    g_inInterrupt--;
}
void intc_raise(int cause) {
    if (!(g_intcEnabled & (1u << cause)))
        return;
    for (auto h : g_intc[cause])
        if (h.enabled)
            guest_call(&g_ctx, h.fn, cause, h.arg, 0);
}
void kernel_dmac_handlers(int ch) {
    if (!(g_dmacEnabled & (1u << ch)))
        return;
    for (auto h : g_dmac[ch])
        if (h.enabled)
            guest_call(&g_ctx, h.fn, ch, h.arg, 0);
}

// ------------------------------------------------------------------ semaphores / threads
struct Sema {
    s32 count, max;
};
static std::map<int, Sema> g_sema;
static int g_nextSema = 1, g_nextThread = 2;
static u32 g_stackBase, g_heapEnd;
static u32 g_imr = 0xff00;

void kernel_init(u32 stackTop) {
    (void)stackTop;
}

void rt_syscall(R5900 *c, u32 pc) {
    s32 n = c->r[3].sw[0];
    int num = n < 0 ? -n : n;
    u32 a0 = arg(c, 0), a1 = arg(c, 1), a2 = arg(c, 2), a3 = arg(c, 3);
    switch (num) {
        case 0x01:
            ret(c, 0);
            return;                                       // ResetEE
        case 0x02:
            rt_log("[kernel] SetGsCrt(interlace=%d, mode=%d, field=%d)\n", a0, a1, a2);
            ret(c, 0);
            return;
        case 0x04:
            rt_log("[kernel] Exit(%d)\n", a0);
            if (g_log)
                fclose(g_log);
            exit((int)a0);
        case 0x06:
        case 0x07:
            rt_fatal(c, "LoadExecPS2/ExecPS2(%s)", guest_str(a0).c_str());
        case 0x10: {                                                        // AddIntcHandler(cause, fn, next, arg)
            int id = g_nextHandler++;
            g_intc[a0 & 15].push_back({id, a1, a3, true});
            rt_log("[kernel] AddIntcHandler(cause=%d, fn=%08x) -> %d\n", a0, a1, id);
            ret(c, id);
            return;
        }
        case 0x11: {
            auto &v = g_intc[a0 & 15];
            v.erase(std::remove_if(v.begin(), v.end(), [&](Handler &h) { return h.id == (int)a1; }), v.end());
            ret(c, 0);
            return;
        }
        case 0x12: {                                                        // AddDmacHandler(ch, fn, next, arg)
            int id = g_nextHandler++;
            g_dmac[a0 & 15].push_back({id, a1, a3, true});
            rt_log("[kernel] AddDmacHandler(ch=%d, fn=%08x) -> %d\n", a0, a1, id);
            ret(c, id);
            return;
        }
        case 0x13: {
            auto &v = g_dmac[a0 & 15];
            v.erase(std::remove_if(v.begin(), v.end(), [&](Handler &h) { return h.id == (int)a1; }), v.end());
            ret(c, 0);
            return;
        }
        case 0x14:
        case 0x1a: {
            u32 o = (g_intcEnabled >> a0) & 1;
            g_intcEnabled |= 1u << a0;
            ret(c, o);
            return;
        }
        case 0x15:
        case 0x1b: {
            u32 o = (g_intcEnabled >> a0) & 1;
            g_intcEnabled &= ~(1u << a0);
            ret(c, o);
            return;
        }
        case 0x16:
        case 0x1c: {
            u32 o = (g_dmacEnabled >> a0) & 1;
            g_dmacEnabled |= 1u << a0;
            ret(c, o);
            return;
        }
        case 0x17:
        case 0x1d: {
            u32 o = (g_dmacEnabled >> a0) & 1;
            g_dmacEnabled &= ~(1u << a0);
            ret(c, o);
            return;
        }
        case 0x18:
        case 0x1e: {
            static int id = 1;
            rt_log("[kernel] SetAlarm(%u, fn=%08x) (not delivered)\n", a0, a1);
            ret(c, id++);
            return;
        }
        case 0x19:
        case 0x1f:
            ret(c, 0);
            return;
        case 0x20: {
            int id = g_nextThread++;
            rt_log("[kernel] CreateThread(entry=%08x) -> %d\n", rd32(a0 + 4), id);
            ret(c, id);
            return;
        }
        case 0x21:
        case 0x23:
        case 0x24:
        case 0x25:
        case 0x26:
        case 0x27:
        case 0x28:
            ret(c, 0);
            return;
        case 0x22:
            rt_log("[kernel] StartThread(%d) (threads not run yet)\n", a0);
            ret(c, a0);
            return;
        case 0x29:
        case 0x2a:
            ret(c, 1);
            return;                            // ChangeThreadPriority -> old prio
        case 0x2b:
        case 0x2c:
        case 0x2d:
        case 0x2e:
            ret(c, 0);
            return;
        case 0x2f:
            ret(c, 1);
            return;                                       // GetThreadId
        case 0x30:
        case 0x31:
            for (int k = 0; k < 0x30; k += 4)
                wr32(a1 + k, 0);
            wr32(a1, 0x01);
            wr32(a1 + 0x14, 1);
            ret(c, a0);
            return;
        case 0x32: {
            static int n = 0;
            if (n++ < 5)
                rt_log("[kernel] SleepThread (single-threaded: returns)\n");
            ret(c, 0);
            return;
        }
        case 0x33:
        case 0x34:
        case 0x35:
        case 0x36:
        case 0x37:
        case 0x38:
        case 0x39:
        case 0x3a:
            ret(c, 0);
            return;
        case 0x3c: { // SetupThread(gp, stack, size, args, root)
            u32 size = a2 ? a2 : 0x10000;
            u32 base = (a1 == 0xffffffffu) ? RAM_SIZE - size : a1;
            g_stackBase = base;
            u32 top = base + size - 0x40;
            if (a3) { // argc/argv block
                const char *a = "cdrom0:\\SLUS_206.87;1";
                wr32(a3, 1);
                wr32(a3 + 4, a3 + 0x48);
                for (size_t k = 0; k <= strlen(a); k++)
                    wr8(a3 + 0x48 + k, a[k]);
            }
            rt_log("[kernel] SetupThread(gp=%08x, stack=%08x, size=%x) -> sp %08x\n", a0, a1, a2, top);
            ret(c, (s32)top);
            return;
        }
        case 0x3d:
            g_heapEnd = (a1 == 0xffffffffu) ? g_stackBase : a0 + a1;
            rt_log("[kernel] SetupHeap(%08x, %x) -> end %08x\n", a0, a1, g_heapEnd);
            ret(c, (s32)g_heapEnd);
            return;
        case 0x3e:
            ret(c, (s32)g_heapEnd);
            return; // EndOfHeap
        case 0x40: { // CreateSema(ee_sema_t*)
            int id = g_nextSema++;
            g_sema[id] = {(s32)rd32(a0 + 8), (s32)rd32(a0 + 4)};
            ret(c, id);
            return;
        }
        case 0x41:
            g_sema.erase(a0);
            ret(c, a0);
            return;
        case 0x42:
        case 0x43: {
            auto it = g_sema.find(a0);
            if (it == g_sema.end()) {
                ret(c, -1);
                return;
            }
            if (it->second.max <= 0 || it->second.count < it->second.max)
                it->second.count++;
            ret(c, a0);
            return;
        }
        case 0x44: {
            auto it = g_sema.find(a0);
            if (it == g_sema.end()) {
                ret(c, -1);
                return;
            }
            if (it->second.count <= 0 && rt_sync())
                hw_wait_vblank(); // sync mode: the same VBLANK the real-time wait would usually see
            else if (it->second.count <= 0) {
                for (int k = 0; k < 4 && it->second.count <= 0; k++) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(4));
                    hw_poll_vblank();
                }
            }
            if (it->second.count > 0)
                it->second.count--;
            else {
                static int n = 0;
                if (n++ < 10)
                    rt_log("[kernel] WaitSema(%d) would block (single-threaded; continuing) caller %s\n", a0,
                           rt_funcname(c->r[31].w[0]).c_str());
            }
            ret(c, a0);
            return;
        }
        case 0x45:
        case 0x46: {
            auto it = g_sema.find(a0);
            if (it == g_sema.end()) {
                ret(c, -1);
                return;
            }
            if (it->second.count > 0) {
                it->second.count--;
                ret(c, a0);
            } else
                ret(c, -419);
            return;
        }
        case 0x47:
        case 0x48: {
            auto it = g_sema.find(a0);
            if (it == g_sema.end()) {
                ret(c, -1);
                return;
            }
            wr32(a1, it->second.count);
            wr32(a1 + 4, it->second.max);
            wr32(a1 + 8, it->second.count);
            wr32(a1 + 12, 0);
            ret(c, a0);
            return;
        }
        case 0x64:
        case 0x68:
            ret(c, 0);
            return; // FlushCache
        case 0x70:
            ret(c, g_imr);
            return; // GsGetIMR
        case 0x71:
            g_imr = a0;
            ret(c, 0);
            return; // GsPutIMR
        case 0x73:
        case 0x74:
            ret(c, 0);
            return;
        case 0x76:
            ret(c, -1);
            return; // SifDmaStat: done
        // SifSetDma
        case 0x77: {
            static int id = 1;
            ret(c, id++);
            return;
        }
        case 0x78:
            ret(c, 0);
            return;
        case 0x79:
            ret(c, 0);
            return; // SifSetReg
        case 0x7a:
            ret(c, (a0 == 0x80000002u || a0 == 4) ? 0x10000 : 0);
            return; // SifGetReg (RPC init done)
        case 0x7c:
            ret(c, 0);
            return; // Deci2Call
        case 0x7e:
            ret(c, 0);
            return; // MachineType
        case 0x7f:
            ret(c, RAM_SIZE);
            return; // GetMemorySize
        case 0x4a:
            ret(c, 0);
            return; // SetOsdConfigParam
        case 0x4b: // GetOsdConfigParam(ConfigParam*): English, 4:3, OSD v1 (ps2sdk osd_config.h)
            wr32(a0, (1u << 4) | (1u << 13) | (1u << 16));
            ret(c, 0);
            return;
        case 0x6c:
        case 0x6d:
            ret(c, 0);
            return; // SetCPUTimerHandler / SetCPUTimer
        case 0x5a:
        case 0x5b:
        case 0x83:
            ret(c, 0);
            return; // kCopy / GetEntryAddress / FindAddress: kernel patching, no-op
    }
    static std::map<int, int> seen;
    if (seen[n]++ < 3)
        rt_log("[kernel] unhandled syscall %d (0x%x) a0=%08x a1=%08x at %s\n", n, num, a0, a1, rt_funcname(pc).c_str());
    ret(c, 0);
}
