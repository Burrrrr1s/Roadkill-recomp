// Direct3D 11 backend of the GS.  gs.cpp parses GIF packets and keeps local memory; this draws.
// All calls come from the GS thread.
#pragma once
#include "ps2rt.h"

// x,y in GS pixels; s/q, t/q = 0..1 over the texture
struct HwVtx {
    float x, y, z;
    u32 rgba;
    float s, t, q, f;
};
struct HwTex;

struct HwDraw {
    u32 fbp, fbw, fpsm, fbmsk, zbp, zpsm;
    bool zmsk, ate, abe, fge, tme;
    u32 ztst;                          // 1 always, 2 >=, 3 >
    int scx0, scy0, scx1, scy1;        // inclusive
    u32 atst, aref;
    u32 abA, abB, abC, abD, fix;
    u32 tfx, tcc, wms, wmt, fogcol;
    float u0, u1, v0, v1;              // region clamp (0..1), wms/wmt == 2
    bool mip;
    HwTex *tex;                        // from memory, or
    u32 rtBp;
    bool fromRt;
    float rtTa; // from a render target (rtTa >= 0: fixed alpha, 24-bit)
    u32 tw, th;                        // texture size in GS pixels
};

bool gpu_init();
bool hw_rt_usable(u32 bp, u32 bw);             // does this buffer hold something we have drawn?
void hw_upload_range(u32 b0, u32 b1, bool high, u32 bp, u32 bw, u32 psm);   // blocks overwritten by the CPU
HwTex *hw_tex_find(u64 key);
HwTex *hw_tex_make(u64 key, const u32 *rgba, int w, int h);
void hw_set(const HwDraw &d);                  // state for the triangles that follow
void hw_tri(const HwVtx *v);                   // 3 vertices
void hw_present(u32 fbp, u32 fbw, u32 psm, int dbx, int dby, int w, int h);

// provided by gs.cpp: decode w x h pixels of local memory to RGBA
void gs_decode_frame(u32 psm, u32 bp, u32 bw, int x0, int y0, int w, int h, u32 *out);
// provided by window.cpp
void *window_handle();                         // HWND (waits until it exists)
bool window_want_shot();
void window_save_shot(const u32 *bgrx, int w, int h);
int window_res_mode(int count, int dflt);      // resolution picked with F8
void window_res_step(int d);
int window_res_current();                      // -1: software renderer
void window_set_res_name(const char *name);
