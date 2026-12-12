// VU1 execution: recompiled microcode (gen_vu1/) with an interpreter fallback. Semantics live in vu1_core.h.
// RK_VU1=interp forces the interpreter (for comparing against the recompiled programs).
#include "vu1_core.h"
#include <map>
#include <cstdlib>

u32 g_vu1Pc, g_vu1Top, g_vu1Itop;
bool g_vu1MicroDirty = true;      // set by MPG when micro memory changes
VU1State g_vu1;

static inline u32 mword(u32 a) {
    u32 w;
    memcpy(&w, g_vu1Micro + (a & 0x3fff), 4);
    return w;
}

static bool g_noKick;             // RK_VU1=check: dry run
static u64 g_checked, g_mismatch;
void vu1_xgkick(u32 addr) {
    if (g_noKick)
        return;
    static u128 buf[0x400 * 4];
    u32 a = addr & 0x3ff, n = 0;
    bool eop = false;
    while (!eop && n < 0x400) {
        u64 t;
        memcpy(&t, g_vu1Data + ((a + n) & 0x3ff) * 16, 8);
        u32 nloop = t & 0x7fff, flg = (t >> 58) & 3, nreg = (t >> 60) & 15;
        if (!nreg)
            nreg = 16;
        n += 1 + (flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop);
        eop = (t >> 15) & 1;
    }
    if (n > 0x400)
        n = 0x400;
    if (a + n <= 0x400) {
        gif_path(1, (const u128 *)(g_vu1Data + a * 16), n);
        return;
    }
    for (u32 k = 0; k < n; k++)
        memcpy(&buf[k], g_vu1Data + ((a + k) & 0x3ff) * 16, 16);
    gif_path(1, buf, n);
}

static std::map<u32, std::pair<u64, u64>> g_prof;   // start pc -> calls, cycles
static u64 g_calls, g_cycles, g_interpPairs;
static const Vu1Prog *g_prog;
static __attribute__((noinline)) bool interpPair(u32 lo, u32 up, u32 pc) {
    return vuPair(g_vu1, lo, up, pc, true, true);
}

static void selectProgram() {
    g_vu1MicroDirty = false;
    g_prog = nullptr;
    static const bool off = [] {
        const char *e = getenv("RK_VU1");
        return e && !strcmp(e, "interp");
    }();
    if (off)
        return;
    for (int k = 0; k < g_vu1ProgCount; k++)
        if (!memcmp(g_vu1Micro, g_vu1Progs[k].image, g_vu1Progs[k].size)) {
            g_prog = &g_vu1Progs[k];
            return;
        }
    static int warn = 0;
    if (warn++ < 5)
        rt_log("[vu1] microcode not recompiled; using the interpreter\n");
}

// RK_VU1=interp: interpreter only.  RK_VU1=check: also run every compiled call through the interpreter first
// (without kicks) and compare registers, data memory and cycle count bit for bit.
void vu1_run(u32 startPc);
void vu1_exec(u32 startPc) {
    static bool init = false;
    if (!init) {
        init = true;
        g_vu1.vf[0] = _mm_set_ps(1.0f, 0, 0, 0);
        g_vu1.R = 0x3f800000;
    }
    static const bool check = [] {
        const char *e = getenv("RK_VU1");
        return e && !strcmp(e, "check");
    }();
    if (!check) {
        vu1_run(startPc);
        return;
    }
    if (g_vu1MicroDirty)
        selectProgram();
    if (!g_prog) {
        vu1_run(startPc);
        return;
    }
    static u8 mem0[0x4000], mem1[0x4000];
    static VU1State s0, s1;
    const Vu1Prog *prog = g_prog;
    const u32 pc0 = g_vu1Pc;
    memcpy(mem0, g_vu1Data, 0x4000);
    s0 = g_vu1;
    g_prog = nullptr;
    g_noKick = true;
    vu1_run(startPc);
    g_noKick = false;
    g_prog = prog;
    memcpy(mem1, g_vu1Data, 0x4000);
    s1 = g_vu1;
    const u32 pc1 = g_vu1Pc;
    memcpy(g_vu1Data, mem0, 0x4000);
    g_vu1 = s0;
    g_vu1Pc = pc0;
    vu1_run(startPc);
    g_checked++;
    const VU1State &V = g_vu1;
    bool same = !memcmp(mem1, g_vu1Data, 0x4000) && !memcmp(s1.vf, V.vf, sizeof V.vf) &&
                !memcmp(s1.vi, V.vi, sizeof V.vi) && !memcmp(&s1.acc, &V.acc, 16) && s1.cycle == V.cycle &&
                pc1 == g_vu1Pc && s1.mac == V.mac && s1.status == V.status && s1.clip == V.clip &&
                !memcmp(&s1.Q, &V.Q, 4);
    if (!same && g_mismatch++ < 10)
        rt_log("[vu1] MISMATCH %s entry %04x: cycles %u/%u\n", prog->name, startPc, s1.cycle, V.cycle);
}
void vu1_run(u32 startPc) {
    PerfScope perf{1};
    VU1State &V = g_vu1;
    const u32 csr = _mm_getcsr();
    _mm_setcsr(csr | 0x8040);   // flush-to-zero, denormals-are-zero
    if (g_vu1MicroDirty)
        selectProgram();
    V.cycle = 64;
    V.viOldReg = 0;
    memset(V.rdy, 0, sizeof V.rdy);
    g_calls++;

    u32 pc = startPc & 0x3ff8;
    for (bool done = false; !done;) {
        if (g_prog) {
            int r = g_prog->run(pc);
            if (r < 0) {
                g_vu1Pc = (u32)~r;
                break;
            }
            pc = (u32)r & 0x3ff8;
            static std::map<u32, int> seen;   // add these to vu1/entries.txt and run make vu1
            if (seen.size() < 64 && !seen[pc + (u32)(g_prog - g_vu1Progs) * 0x10000]++)
                rt_log("[vu1] %s: no entry at %04x (from %04x)\n", g_prog->name, pc, startPc);
        }
        bool ending = false, branch = false;
        u32 target = 0;
        for (u64 guard = 0;; guard++) {
            u32 lo = mword(pc), up = mword(pc + 4);
            bool taken = interpPair(lo, up, pc);
            g_interpPairs++;
            u32 next = (pc + 8) & 0x3fff;
            if (ending) {
                g_vu1Pc = next;
                done = true;
                break;
            }
            if (up & 0x40000000u)
                ending = true;
            pc = branch ? target : next;
            branch = taken;
            if (taken)
                target = V.target;
            if (g_prog && !branch && !ending && g_prog->label[pc >> 3])
                break;
            if (guard > 4000000) {
                static int warn = 0;
                if (warn++ < 5)
                    rt_log("[vu1] program at %04x did not end (pc %04x)\n", startPc, pc);
                g_vu1Pc = pc;
                done = true;
                break;
            }
        }
    }
    g_cycles += V.cycle - 64;
    auto &e = g_prof[startPc];
    e.first++;
    e.second += V.cycle - 64;
    V.cycle += 64;
    vuDrain(V);
    vuReadQ(V);
    vuReadP(V);
    _mm_setcsr(csr);
}

void vu1_stats(u64 &calls, u64 &pairs, u64 &unk) {
    calls = g_calls;
    pairs = g_cycles;
    unk = g_vu1.unk;
    rt_log("[vu1] interpreted pairs: %llu; checked calls %llu, mismatches %llu\n", (unsigned long long)g_interpPairs,
           (unsigned long long)g_checked, (unsigned long long)g_mismatch);
    for (auto &kv : g_prof)
        rt_log("[vu1]   entry %04x: %llu calls, avg %llu cycles\n", kv.first, (unsigned long long)kv.second.first,
               (unsigned long long)(kv.second.second / std::max<u64>(1, kv.second.first)));
}
