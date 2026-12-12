// Graphics pipeline: DMAC chains -> VIF1 -> VU1 -> GIF -> GS.
#pragma once
#include "ps2rt.h"

// VU1 memory lives inside the 0x11000000 window (memory.cpp)
extern u8 *g_vu1Micro;   // 16 KB at 0x11008000
extern u8 *g_vu1Data;    // 16 KB at 0x1100c000

// DMA
void dma_vif1(u32 chcr, u32 madr, u32 qwc, u32 tadr);
void dma_gif(u32 chcr, u32 madr, u32 qwc, u32 tadr);
u128 *dma_ptr(u32 addr);   // physical DMA address (bit 31 = scratchpad) -> host pointer

#include <chrono>
// coarse wall-clock accounting (ns): 0 = VIF1 DMA total, 1 = VU1 incl. XGKICK, 2 = GIF/GS
extern u64 g_perf[4];
struct PerfScope {
    int k;
    std::chrono::steady_clock::time_point t = std::chrono::steady_clock::now();
    ~PerfScope() {
        g_perf[k] += (std::chrono::steady_clock::now() - t).count();
    }
};

// VIF1
void vif1_process(const u32 *words, u32 nwords);
void vif1_reset();
void vif1_stats_dump();

// VU1
void vu1_exec(u32 startPc);          // run until E-bit
extern u32 g_vu1Pc;

// GIF / GS
void gif_path(int path, const u128 *qw, u32 n);   // returns when the qwords are consumed
void gs_init();
void gs_vsync();                                    // called each VBLANK: present the display buffer
void gs_priv_write(u32 reg, u64 v);                 // privileged regs (DISPFB etc.), mirrored from hw.cpp

// window
void window_start();
void window_present(const u32 *rgba, int w, int h);
