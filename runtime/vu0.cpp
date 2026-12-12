// VU0 macro-mode helpers (clip, divide unit, MAC/status flags).
#include "rt.h"

void vu_clipw(R5900 *c, int fs, int ft) {
    float w = fabsf(c->vf[ft].f[3]);
    const float *v = c->vf[fs].f;
    u32 b = 0;
    if (v[0] > w)
        b |= 0x01;
    if (v[0] < -w)
        b |= 0x02;
    if (v[1] > w)
        b |= 0x04;
    if (v[1] < -w)
        b |= 0x08;
    if (v[2] > w)
        b |= 0x10;
    if (v[2] < -w)
        b |= 0x20;
    c->vi[VI_CLIP] = ((c->vi[VI_CLIP] << 6) | b) & 0xffffff;
}
static void setQ(R5900 *c, float q) {
    memcpy(&c->vi[VI_Q], &q, 4);
}
void vu_div(R5900 *c, int fs, int fsf, int ft, int ftf) {
    float a = c->vf[fs].f[fsf], b = c->vf[ft].f[ftf];
    c->vi[VI_STATUS] &= ~0x30u;
    if (b == 0.0f)
        c->vi[VI_STATUS] |= (a == 0.0f) ? 0x410 : 0x820;
    setQ(c, fdiv(a, b));
}
void vu_sqrt(R5900 *c, int ft, int ftf) {
    float b = c->vf[ft].f[ftf];
    c->vi[VI_STATUS] &= ~0x30u;
    if (b < 0.0f)
        c->vi[VI_STATUS] |= 0x410;
    setQ(c, fsqrt_ps2(b));
}
void vu_rsqrt(R5900 *c, int fs, int fsf, int ft, int ftf) {
    float a = c->vf[fs].f[fsf], b = c->vf[ft].f[ftf];
    c->vi[VI_STATUS] &= ~0x30u;
    if (b == 0.0f)
        c->vi[VI_STATUS] |= 0x820;
    else if (b < 0.0f)
        c->vi[VI_STATUS] |= 0x410;
    setQ(c, fdiv(a, fsqrt_ps2(b)));
}
void vu_mac(R5900 *c, const VF &r, int dest) {
    u32 mac = 0;
    for (int k = 0; k < 4; k++) {
        if (!(dest & (8 >> k)))
            continue;
        u32 bit = 3 - k;   // x -> bit 3, w -> bit 0
        if ((r.u[k] & 0x7fffffffu) == 0)
            mac |= 1u << bit;
        if (r.u[k] & 0x80000000u)
            mac |= 0x10u << bit;
    }
    c->vi[VI_MAC] = mac;
    u32 st = c->vi[VI_STATUS] & ~0xfu;
    if (mac & 0x0f)
        st |= 0x1 | 0x40;
    if (mac & 0xf0)
        st |= 0x2 | 0x80;
    c->vi[VI_STATUS] = st;
}
