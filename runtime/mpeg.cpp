// Movies: the sceMpeg calls that touch the IPU, on top of FFmpeg's MPEG-2 decoder (LGPL build in ../ffmpeg, linked as DLLs).
// The rest of libmpeg (PSS demultiplexer, callbacks, sceMpegCreate) is plain guest code and runs recompiled.
// RK_NOMOVIE=1 skips every movie.
#include "rt.h"
#include <algorithm>
#include <chrono>
#include <deque>
#include <vector>
extern "C" {
#include <libavcodec/avcodec.h>
}

#define HLE(addr) void F_##addr(R5900 *c)
#define A(n) arg(c, n)

static std::vector<u8> g_es; // elementary stream handed to the "IPU", not parsed yet
static std::deque<AVFrame *> g_pics; // decoded pictures in display order
static AVCodecContext *g_dec;
static AVCodecParserContext *g_par;
static AVPacket *g_pkt;
static bool g_ended;
static u32 g_scan = ~0u;
static u32 g_count;

static void codecOpen() {
    if (g_dec)
        return;
    const AVCodec *cd = avcodec_find_decoder(AV_CODEC_ID_MPEG2VIDEO);
    g_dec = avcodec_alloc_context3(cd);
    g_dec->thread_count = 1;
    if (avcodec_open2(g_dec, cd, nullptr) < 0) {
        rt_log("[mpeg] decoder did not open\n");
        g_dec = nullptr;
    }
    g_pkt = av_packet_alloc();
}
static void mpegReset() {
    codecOpen();
    for (AVFrame *f : g_pics)
        av_frame_free(&f);
    g_pics.clear();
    g_es.clear();
    g_ended = false;
    g_scan = ~0u;
    g_count = 0;
    if (g_dec)
        avcodec_flush_buffers(g_dec);
    if (g_par)
        av_parser_close(g_par);
    g_par = av_parser_init(AV_CODEC_ID_MPEG2VIDEO);
}
static void receive() {
    for (;;) {
        AVFrame *f = av_frame_alloc();
        if (avcodec_receive_frame(g_dec, f) < 0) {
            av_frame_free(&f);
            return;
        }
        g_pics.push_back(f);
    }
}
static void feed(const u8 *p, int n) { // n = 0: end of input
    u8 *out;
    int outn;
    do {
        int used = av_parser_parse2(g_par, g_dec, &out, &outn, p, n, AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
        if (outn) {
            g_pkt->data = out;
            g_pkt->size = outn;
            avcodec_send_packet(g_dec, g_pkt);
            receive();
        }
        p += used;
        n -= used;
    } while (n > 0);
}
static void pump() { // parse what has arrived, up to the sequence end code (00 00 01 b7)
    std::vector<u8> d;
    d.swap(g_es);
    size_t n = 0;
    bool end = false;
    while (n < d.size() && !end) {
        g_scan = (g_scan << 8) | d[n++];
        end = g_scan == 0x1b7;
    }
    d.resize(n + AV_INPUT_BUFFER_PADDING_SIZE);
    if (n)
        feed(d.data(), (int)n);
    if (end) {
        feed(d.data() + n, 0);
        avcodec_send_packet(g_dec, nullptr);
        receive();
        g_ended = true;
    }
}

// guest callback in the middle of an HLE call (not an interrupt)
static u32 callback(R5900 *c, u32 fn, u32 a0, u32 a1, u32 a2) {
    R5900 saved = *c;
    c->r[4].sd[0] = (s32)a0;
    c->r[5].sd[0] = (s32)a1;
    c->r[6].sd[0] = (s32)a2;
    c->r[31].d[0] = 0;
    rt_call_indirect(c, fn, 0);
    u32 r = c->r[2].w[0];
    *c = saved;
    return r;
}
void ipu_dma_in(u32 madr, u32 qwc) { // toIPU DMA
    size_t at = g_es.size();
    g_es.resize(at + qwc * 16);
    for (u32 k = 0; k < qwc * 4; k++) {
        u32 w = rd32((madr & 0x1ffffff) + k * 4);
        memcpy(&g_es[at + k * 4], &w, 4);
    }
}

// Picture -> RGB32 in 16x16 macroblocks, column by column (what the IPU's CSC delivers), with the IPU's integer colour conversion
static void convert(const AVFrame *f, u32 dst, u32 maxMb) {
    static std::vector<u32> buf;
    u32 mbw = f->width / 16, mbh = f->height / 16, n = std::min(mbw * mbh, maxMb);
    buf.resize(n * 256);
    auto cl = [](int v) {
        return (u32)(v < 0 ? 0 : v > 255 ? 255 : v);
    };
    for (u32 m = 0; m < n; m++) {
        u32 mx = m / mbh * 16, my = m % mbh * 16;
        u32 *o = &buf[m * 256];
        for (u32 y = my; y < my + 16; y++)
            for (u32 x = mx; x < mx + 16; x++) {
                int Y = std::max(0, f->data[0][y * f->linesize[0] + x] - 16), l = (Y * 0x95) >> 6;
                int cb = f->data[1][y / 2 * f->linesize[1] + x / 2] - 128,
                    cr = f->data[2][y / 2 * f->linesize[2] + x / 2] - 128;
                int r = (cr * 0xcc) >> 6, g = -((cr * 0x68) >> 6) - ((cb * 0x32) >> 6), b = (cb * 0x102) >> 6;
                *o++ = cl((l + r + 1) >> 1) | cl((l + g + 1) >> 1) << 8 | cl((l + b + 1) >> 1) << 16 | 0x80000000u;
            }
    }
    dst &= 0x1ffffff;
    if (dst + n * 1024 <= RAM_SIZE)
        memcpy(g_ram + dst, buf.data(), n * 1024);
}

// sceMpegInit
HLE(0031c408) {
    mpegReset();
    ret(c, 0);
}
HLE(0031c818) { // sceMpegReset(mp)
    u32 mp = A(0), sys = rd32(mp + 0x40);
    wr32(sys, 0);
    wr32(sys + 4, 0);
    wr32(sys + 8, 0);
    wr32(mp + 8, 0);
    wr32(sys + 0x80, ~0u);
    wr32(sys + 0xac, 0);
    mpegReset();
}
HLE(0031c6b8) { // sceMpegAddBs(mp, buf, size)
    ipu_dma_in(A(1), (A(2) + 15) / 16);
    ret(c, 0);
}
HLE(0031c7f8) { // sceMpegIsEnd(mp)
    static const bool skip = getenv("RK_NOMOVIE") != nullptr;
    ret(c, skip ? 1 : rd32(rd32(A(0) + 0x40)));
}
HLE(0031c6e0) { // sceMpegGetPicture(mp, rgb, macroblocks)
    u32 mp = A(0), dst = A(1), mbs = A(2), sys = rd32(mp + 0x40);
    ret(c, 0);
    if (!g_dec || !g_par) {
        wr32(sys, 1);
        return;
    }
    while (g_pics.empty() && !g_ended) {
        if (g_es.empty()) {
            u32 fn = rd32(sys + 0x14); // sceMpegCbNodata: the game starts another toIPU DMA
            if (!fn || !callback(c, fn, mp, 0, rd32(sys + 0x18)) || g_es.empty()) {
                rt_log("[mpeg] stream ran dry\n");
                wr32(sys, 1);
                return;
            }
        }
        pump();
    }
    if (!g_pics.empty()) {
        AVFrame *f = g_pics.front();
        g_pics.pop_front();
        static std::chrono::steady_clock::time_point t0;
        if (g_count == 0)
            t0 = std::chrono::steady_clock::now();
        else if (g_count % 300 == 0)
            rt_log("[mpeg] picture %u at %.2f pictures/s\n", g_count,
                   g_count / std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
        if (g_count == 0)
            rt_log("[mpeg] first picture: %dx%d\n", f->width, f->height);
        wr32(mp, f->width);
        wr32(mp + 4, f->height);
        wr32(mp + 8, g_count++);
        convert(f, dst, mbs);
        av_frame_free(&f);
    }
    if (g_ended && g_pics.empty()) {
        wr32(sys, 1);
        rt_log("[mpeg] sequence end after %u pictures\n", g_count);
    }
}
