// Sound: the libsdr (sceSdRemote) API on top of a small SPU2 voice mixer (2 x 24 ADPCM voices, 48 kHz) -> waveOut, in mono, stereo or 5.1.
// Covers what Roadkill uses: voice volume/pitch/envelope, key on/off, ENDX/ENVX/NAX queries, sample uploads, batches.
// Not here: reverb, noise, pitch modulation, volume sweeps (the game never uses them).
// RK_MUTE=1 silences the speakers, RK_WAV=<file> also writes everything mixed to a WAV file.
#include "rt.h"
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>
#include <mmreg.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

#define HLE(addr) void F_##addr(R5900 *c)
#define A(n) arg(c, n)

static const u32 SPU_SIZE = 0x200000, IOP_SIZE = 0x200000;
static u8 g_spu[SPU_SIZE], g_iop[IOP_SIZE];
static std::mutex g_mx; // everything below, shared with the audio thread

enum { OFF, ATTACK, DECAY, SUSTAIN, RELEASE };
struct Voice {
    s16 volL = 0, volR = 0;
    u16 pitch = 0, adsr1 = 0, adsr2 = 0;
    u32 ssa = 0, lsa = 0, nax = 0;
    int phase = OFF, env = 0, envWait = 0;
    s16 pcm[28] = {};
    int idx = 28;
    u8 flags = 0;
    s16 h[4] = {};
    int s1 = 0, s2 = 0;
    u32 frac = 0;
};
struct Core {
    Voice v[24];
    u16 mvolL = 0, mvolR = 0;
    u32 endx = 0;
    std::map<u16, u32> other;
};
static Core g_core[2];
// Block transfer (movie sound): core 0 plays a looping IOP buffer of 1 KB blocks, 256 left then 256 right 16-bit samples, 48 kHz
static struct {
    bool on = false;
    u32 addr = 0, size = 0, pos = 0;
    int frame = 0;
} g_blk;
static u32 blockPos() {
    return g_blk.addr + g_blk.pos;
}
static u32 g_statKon, g_statUpload;
static int g_statPeak;

static u64 g_frame; // 48 kHz frames mixed so far
// RK_SNDTRACE=<file>: 32-byte records of every key-on/key-off and every ADPCM block played (checked offline against the VAG files)
static void trace(u8 kind, const Voice &v, const u8 *blk = nullptr) {
    static FILE *f = getenv("RK_SNDTRACE") ? fopen(getenv("RK_SNDTRACE"), "wb") : nullptr;
    if (!f)
        return;
    int n = (int)(((const u8 *)&v - (const u8 *)g_core) / sizeof(Core) * 24 +
                  ((const u8 *)&v - (const u8 *)g_core) % sizeof(Core) / sizeof(Voice));
    struct {
        u32 t;
        u8 kind, voice;
        u16 pitch;
        u32 nax;
        s16 vl, vr;
        u8 b[16];
    } r = {(u32)g_frame, kind, (u8)n, v.pitch, v.nax, v.volL, v.volR, {}};
    if (blk)
        memcpy(r.b, blk, 16);
    fwrite(&r, 32, 1, f);
    static u32 cnt = 0;
    if (++cnt % 256 == 0)
        fflush(f);
}
static void decodeBlock(Voice &v) {
    static const int F0[5] = {0, 60, 115, 98, 122}, F1[5] = {0, 0, -52, -55, -60};
    const u8 *b = g_spu + (v.nax & (SPU_SIZE - 16));
    trace('B', v, b);
    int shift = b[0] & 15, f = std::min(b[0] >> 4, 4);
    if (shift > 12)
        shift = 9;
    v.flags = b[1];
    if (v.flags & 4)
        v.lsa = v.nax;
    for (int k = 0; k < 28; k++) {
        int n = (b[2 + k / 2] >> ((k & 1) * 4)) & 15;
        int s = ((s16)(n << 12) >> shift) + ((v.s1 * F0[f] + v.s2 * F1[f] + 32) >> 6);
        s = std::max(-32768, std::min(32767, s));
        v.s2 = v.s1;
        v.s1 = s;
        v.pcm[k] = (s16)s;
    }
    v.idx = 0;
}
static void nextSample(Core &co, int n, Voice &v) {
    if (v.idx >= 28) { // block used up: follow its flags
        if (v.flags & 1) {
            co.endx |= 1u << n;
            v.nax = v.lsa;
            if (!(v.flags & 2)) {
                v.phase = OFF;
                v.env = 0;
                return;
            }
        } else
            v.nax = (v.nax + 16) & (SPU_SIZE - 16);
        decodeBlock(v);
    }
    v.h[0] = v.h[1];
    v.h[1] = v.h[2];
    v.h[2] = v.h[3];
    v.h[3] = v.pcm[v.idx++];
}
static void keyOn(Core &co, int n) {
    Voice &v = co.v[n];
    v.nax = v.lsa = v.ssa;
    v.s1 = v.s2 = 0;
    v.frac = 0;
    memset(v.h, 0, sizeof v.h);
    v.phase = ATTACK;
    v.env = 0;
    v.envWait = 0;
    co.endx &= ~(1u << n);
    trace('K', v);
    decodeBlock(v);
    g_statKon++;
}

// One 48 kHz step of the ADSR envelope. rate 0..127: the step shrinks, then the interval grows, by 2 every 4 rates.
static void envStep(Voice &v, int rate, bool expo, bool down) {
    if (rate >= 0x7f)
        return;
    if (expo && !down && v.env > 0x6000)
        rate = std::min(rate + 8, 0x7f);
    int sh = rate >> 2, st = down ? -8 + (rate & 3) : 7 - (rate & 3);
    int step = st * (1 << std::max(0, 11 - sh)), wait = 1 << std::max(0, sh - 11);
    if (expo && down)
        step = (step * v.env) >> 15;
    if (++v.envWait < wait)
        return;
    v.envWait = 0;
    v.env = std::max(0, std::min(0x7fff, v.env + step));
}
static void envelope(Voice &v) {
    switch (v.phase) {
        case ATTACK:
            envStep(v, (v.adsr1 >> 8) & 0x7f, v.adsr1 & 0x8000, false);
            if (v.env >= 0x7fff)
                v.phase = DECAY;
            break;
        case DECAY: {
            int target = std::min(((v.adsr1 & 15) + 1) << 11, 0x7fff);
            if (v.env > target)
                envStep(v, ((v.adsr1 >> 4) & 15) << 2, true, true);
            if (v.env <= target)
                v.phase = SUSTAIN;
            break;
        }
        case SUSTAIN:
            envStep(v, (v.adsr2 >> 6) & 0x7f, v.adsr2 & 0x8000, v.adsr2 & 0x4000);
            break;
        case RELEASE:
            envStep(v, (v.adsr2 & 31) << 2, v.adsr2 & 0x20, true);
            if (v.env == 0)
                v.phase = OFF;
            break;
    }
}
// fixed-volume mode only (bit 15 = sweep)
static s16 vol(u32 x) {
    return (x & 0x8000) ? 0 : (s16)(x << 1);
}

// ---- 5.1: the game keeps a 3D position for every sound; place the voice playing it around the listener.
// Sounds: 64 x 0x10c bytes at 5c0af8: +4 position, +0x40 bit 0 = not positioned, +0x5c voice + 1, +0x60 in use.
// Listeners (count at 4cd158): tables of 4 floats (x, y, z at +0, +0x10, +0x20): 5d28d8 position, 5d2938 right, 5d2998 forward.
static struct Place {
    bool on;
    float to[5], at[5], pow;
} g_place[48]; // gains of FL FR FC BL BR
static float guestf(u32 a) {
    float f;
    u32 u = rd32(a);
    memcpy(&f, &u, 4);
    return std::isfinite(f) ? f : 0;
}
static void guestv(u32 a, u32 stride, float *v) {
    for (u32 k = 0; k < 3; k++)
        v[k] = guestf(a + k * stride);
}
static float dot(const float *a, const float *b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}
static void panTo(float x, float z, float focus,
                  float *g) { // x right, z ahead; focus 0 = everywhere, 1 = one direction
    static const float ANG[5] = {-110, -30, 0, 30, 110};
    static const int SPK[5] = {3, 0, 2, 1, 4};
    float a = atan2f(x, z) * 57.29578f, d[5] = {};
    int k = 4;
    for (int j = 0; j < 4; j++)
        if (a >= ANG[j] && a < ANG[j + 1])
            k = j;
    float lo = ANG[k], width = k == 4 ? 140 : ANG[k + 1] - lo,
          t = (a < lo ? a + 360 - lo : a - lo) / width * 1.5707963f;
    d[SPK[k]] = cosf(t);
    d[SPK[(k + 1) % 5]] = sinf(t);
    float n = 0;
    for (int j = 0; j < 5; j++) {
        g[j] = focus * d[j] + (1 - focus) * 0.447f;
        n += g[j] * g[j];
    }
    for (int j = 0; j < 5; j++)
        g[j] /= sqrtf(n);
}
static void placeVoices() {
    static int tick = 0;
    bool log = getenv("RK_SNDPOS") && ++tick % 100 == 0;
    bool was[48];
    for (int k = 0; k < 48; k++) {
        was[k] = g_place[k].on;
        g_place[k].on = false;
    }
    int nl = std::max(1, std::min(4, (int)rd32(0x4cd158)));
    for (u32 s = 0x5c0af8; s < 0x5c0af8 + 64 * 0x10c; s += 0x10c) {
        u32 dev = rd32(s + 0x5c) - 1;
        if (!rd32(s + 0x60) || dev >= 48 || rd32(s + 0x40) & 1)
            continue;
        float p[3], rel[3] = {}, r[3], f[3], best = 1e30f;
        int bl = 0;
        guestv(s + 4, 4, p);
        for (int l = 0; l < nl; l++) { // split screen: the nearest player hears it
            float q[3];
            guestv(0x5d28d8 + l * 4, 16, q);
            float v[3] = {p[0] - q[0], p[1] - q[1], p[2] - q[2]}, d = dot(v, v);
            if (d < best) {
                best = d;
                bl = l;
                memcpy(rel, v, sizeof v);
            }
        }
        guestv(0x5d2938 + bl * 4, 16, r);
        guestv(0x5d2998 + bl * 4, 16, f);
        float x = dot(rel, r), z = dot(rel, f), dist = sqrtf(best);
        Place &pl = g_place[dev];
        Voice &v = g_core[dev / 24].v[dev % 24];
        panTo(x, z, dist > 0.01f ? std::min(1.f, sqrtf(x * x + z * z) / dist) : 0, pl.to);
        pl.on = true;
        pl.pow = sqrtf((float)v.volL * v.volL + (float)v.volR * v.volR);
        if (!was[dev])
            memcpy(pl.at, pl.to, sizeof pl.at);
        if (log && v.phase != OFF && pl.pow > 0)
            rt_log("[pos] voice %u: right %.1f ahead %.1f dist %.1f  L %d R %d  gains %.2f %.2f %.2f %.2f %.2f\n", dev,
                   x, z, dist, v.volL, v.volR, pl.to[0], pl.to[1], pl.to[2], pl.to[3], pl.to[4]);
    }
}
static void mix6(s16 *out, int frames);
int window_volume();
static float g_gain = 1; // the Game Volume setting, ramped so a change does not click
static float gainStep(int frames) {
    float v = window_volume() / 100.f;
    return (v * v - g_gain) / frames;
}
static bool voiceSample(Core &co, int n, int &e) {
    Voice &v = co.v[n];
    if (v.phase == OFF)
        return false;
    v.frac += std::min<u32>(v.pitch, 0x3fff);
    while (v.frac >= 0x1000 && v.phase != OFF) {
        v.frac -= 0x1000;
        nextSample(co, n, v);
    }
    if (v.phase == OFF)
        return false;
    envelope(v);
    // 4-point cubic (Catmull-Rom) interpolation between h[1] and h[2]
    float t = v.frac / 4096.f, a = v.h[0], b = v.h[1], cc = v.h[2], d = v.h[3];
    float s = b + 0.5f * t * (cc - a + t * (2 * a - 5 * b + 4 * cc - d + t * (3 * (b - cc) + d - a)));
    e = (int)(s * v.env) >> 15;
    return true;
}
static void blockSample(int &l, int &r) {
    const u8 *p = g_iop + blockPos() + g_blk.frame * 2;
    s16 a, b;
    Core &co = g_core[0];
    memcpy(&a, p, 2);
    memcpy(&b, p + 512, 2);
    l += (a * (s16)co.other[0xf80]) >> 15;
    r += (b * (s16)co.other[0x1080]) >> 15;
    if (++g_blk.frame == 256) {
        g_blk.frame = 0;
        if ((g_blk.pos += 1024) >= g_blk.size)
            g_blk.pos = 0;
    }
}
static void mix(s16 *out, int frames, int mode) { // mode: 0 mono, 1 stereo, 2 5.1
    if (mode == 2) {
        mix6(out, frames);
        return;
    }
    const float gs = gainStep(frames);
    for (int i = 0; i < frames; i++, g_frame++) {
        s64 L = 0, R = 0;
        for (Core &co : g_core) {
            int l = 0, r = 0;
            for (int n = 0; n < 24; n++) {
                Voice &v = co.v[n];
                int e;
                if (!voiceSample(co, n, e))
                    continue;
                l += (e * v.volL) >> 15;
                r += (e * v.volR) >> 15;
            }
            if (&co == g_core && g_blk.on)
                blockSample(l, r);
            L += ((s64)l * vol(co.mvolL)) >> 15;
            R += ((s64)r * vol(co.mvolR)) >> 15;
        }
        if (mode == 0)
            L = R = (L + R) / 2;
        g_gain += gs;
        L = (s64)(L * g_gain);
        R = (s64)(R * g_gain);
        out[i * 2] = (s16)std::max<s64>(-32768, std::min<s64>(32767, L));
        out[i * 2 + 1] = (s16)std::max<s64>(-32768, std::min<s64>(32767, R));
        g_statPeak = std::max(g_statPeak, std::max(abs(out[i * 2]), abs(out[i * 2 + 1])));
    }
}

// 5.1, in the order FL FR FC LFE BL BR. Sounds with no position (music, speech, menus, movies) stay in the front left and right.
static void mix6(s16 *out, int frames) {
    static const int CH[5] = {0, 1, 2, 4, 5};
    static float low1 = 0, low2 = 0; // subwoofer: everything below about 100 Hz
    placeVoices();
    const float gs = gainStep(frames);
    float step[48][5];
    for (int k = 0; k < 48; k++)
        for (int j = 0; j < 5; j++)
            step[k][j] = (g_place[k].to[j] - g_place[k].at[j]) / frames;
    for (int i = 0; i < frames; i++, g_frame++, out += 6) {
        float sum[6] = {};
        for (int q = 0; q < 2; q++) {
            Core &co = g_core[q];
            float ch[6] = {};
            for (int n = 0; n < 24; n++) {
                Place &pl = g_place[q * 24 + n];
                Voice &v = co.v[n];
                int e;
                for (int j = 0; j < 5; j++)
                    pl.at[j] += step[q * 24 + n][j];
                if (!voiceSample(co, n, e))
                    continue;
                if (pl.on) {
                    float a = e * pl.pow / 32768;
                    for (int j = 0; j < 5; j++)
                        ch[CH[j]] += a * pl.at[j];
                } else {
                    ch[0] += (float)e * v.volL / 32768;
                    ch[1] += (float)e * v.volR / 32768;
                }
            }
            if (q == 0 && g_blk.on) {
                int l = 0, r = 0;
                blockSample(l, r);
                ch[0] += l;
                ch[1] += r;
            }
            float vl = vol(co.mvolL) / 32768.f, vr = vol(co.mvolR) / 32768.f;
            sum[0] += ch[0] * vl;
            sum[4] += ch[4] * vl;
            sum[1] += ch[1] * vr;
            sum[5] += ch[5] * vr;
            sum[2] += ch[2] * (vl + vr) / 2;
        }
        float all = sum[0] + sum[1] + sum[2] + sum[4] + sum[5];
        low1 += (all - low1) * 0.013f;
        low2 += (low1 - low2) * 0.013f;
        sum[3] = low2 * 0.3f;
        g_gain += gs;
        for (int j = 0; j < 6; j++) {
            out[j] = (s16)std::max(-32768.f, std::min(32767.f, sum[j] * g_gain));
            g_statPeak = std::max(g_statPeak, abs(out[j]));
        }
    }
}

// --------------------------------------------------------------- sync mode: mixed on the game thread, one VBLANK at a time
// so voice positions, ENDX and envelopes follow game time. The output thread plays the queue; frames are stored 6 shorts apart.
enum { QCAP = 16384, QMAX = 6000 }; // queue size; above QMAX frames (125 ms) the oldest are dropped
static s16 g_q[QCAP][6];
static u32 g_qHead, g_qLen; // g_mx held
static int g_qMode = 1; // output mode the queue is mixed for, set by the output thread
void spu_vblank() {
    static u32 acc = 0;
    acc += 8008;
    int n = acc / 10;
    acc %= 10; // 48000 Hz / 59.94 = 800.8 frames
    static s16 tmp[1024 * 6];
    std::lock_guard<std::mutex> lk(g_mx);
    int ch = g_qMode == 2 ? 6 : 2;
    mix(tmp, n, g_qMode);
    for (int i = 0; i < n; i++) {
        if (g_qLen == QMAX) {
            g_qHead = (g_qHead + 1) % QCAP;
            g_qLen--;
        }
        memcpy(g_q[(g_qHead + g_qLen++) % QCAP], tmp + i * ch, ch * 2);
    }
}
static void takeQueued(s16 *out, int frames, int ch, int mode) { // g_mx held; silence when the game is behind
    // the queue holds the old layout
    if (g_qMode != mode) {
        g_qMode = mode;
        g_qLen = 0;
    }
    for (int i = 0; i < frames; i++) {
        if (g_qLen) {
            memcpy(out + i * ch, g_q[g_qHead], ch * 2);
            g_qHead = (g_qHead + 1) % QCAP;
            g_qLen--;
        } else
            memset(out + i * ch, 0, ch * 2);
    }
}

// --------------------------------------------------------------- output thread
int window_audio_mode(); // the setting: 0 mono, 1 stereo, 2 5.1
static void audioThread() {
    enum { FRAMES = 480, NBUF = 6 }; // 10 ms each, 60 ms queued
    static s16 pcm[NBUF][FRAMES * 6];
    static WAVEHDR hdr[NBUF];
    int mode = window_audio_mode(), nch = mode == 2 ? 6 : 2;
    const int wavCh = nch;
    FILE *wav = getenv("RK_WAV") ? fopen(getenv("RK_WAV"), "wb") : nullptr;
    if (wav) {
        struct {
            char r[4];
            u32 n;
            char w[8];
            u32 fn;
            u16 fmt, ch;
            u32 hz, bps;
            u16 al, bits;
            char d[4];
            u32 dn;
        } h = {{'R', 'I', 'F', 'F'},
               0x7fffff00,
               {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '},
               16,
               1,
               (u16)nch,
               48000,
               96000u * nch,
               (u16)(2 * nch),
               16,
               {'d', 'a', 't', 'a'},
               0x7ffffe00};
        fwrite(&h, 44, 1, wav);
    }
    bool mute = getenv("RK_MUTE") != nullptr;
    HWAVEOUT wo = nullptr;
    HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    auto open = [&](int want) { // 2 or 6 channels; 6 falls back to 2
        if (wo) {
            waveOutReset(wo);
            for (auto &h : hdr)
                waveOutUnprepareHeader(wo, &h, sizeof h);
            waveOutClose(wo);
            wo = nullptr;
        }
        nch = want;
        if (mute)
            return;
        WAVEFORMATEXTENSIBLE wf = {};
        wf.Format = {WAVE_FORMAT_PCM, (WORD)nch, 48000, 96000u * nch, (WORD)(2 * nch), 16, 0};
        if (nch == 6) {
            static const GUID PCM = {1, 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
            wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            wf.Format.cbSize = 22;
            wf.Samples.wValidBitsPerSample = 16;
            wf.dwChannelMask = 0x3f;
            wf.SubFormat = PCM;
        }
        MMRESULT r = waveOutOpen(&wo, WAVE_MAPPER, &wf.Format, (DWORD_PTR)ev, 0, CALLBACK_EVENT);
        if (r != MMSYSERR_NOERROR) {
            wo = nullptr;
            rt_log("[snd] no %d-channel audio output (error %u)\n", nch, (unsigned)r);
            return;
        }
        memset(hdr, 0, sizeof hdr);
        for (int k = 0; k < NBUF; k++) {
            hdr[k].lpData = (LPSTR)pcm[k];
            hdr[k].dwBufferLength = FRAMES * nch * 2;
            waveOutPrepareHeader(wo, &hdr[k], sizeof hdr[k]);
            hdr[k].dwFlags |= WHDR_DONE;
        }
        rt_log("[snd] output: %d channels\n", nch);
    };
    open(nch);
    if (!wo && nch == 6 && !mute)
        open(2);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    rt_log("[snd] audio thread running%s\n", wo ? "" : " (silent)");
    auto next = std::chrono::steady_clock::now();
    u64 total = 0;
    for (int k = 0;; k = (k + 1) % NBUF) {
        if (int now = window_audio_mode(); now != mode) { // changed in the menu
            int want = now == 2 ? 6 : 2;
            mode = now;
            if (want != nch) {
                open(want);
                if (!wo && want == 6 && !mute)
                    open(2);
            }
        }
        if (wo)
            while (!(*(volatile DWORD *)&hdr[k].dwFlags & WHDR_DONE))
                WaitForSingleObject(ev, 100);
        else {
            next += std::chrono::milliseconds(10);
            std::this_thread::sleep_until(next);
        }
        {
            std::lock_guard<std::mutex> lk(g_mx);
            int m = nch == 6 ? 2 : mode == 0 ? 0 : 1;
            if (rt_sync())
                takeQueued(pcm[k], FRAMES, nch, m);
            else
                mix(pcm[k], FRAMES, m);
        }
        if (wav && nch == wavCh) {
            fwrite(pcm[k], FRAMES * nch * 2, 1, wav);
            if (total % 48000 == 0)
                fflush(wav);
        }
        if (wo) {
            hdr[k].dwFlags &= ~WHDR_DONE;
            waveOutWrite(wo, &hdr[k], sizeof hdr[k]);
        }
        total += FRAMES;
        if (total % 480000 == 0) {
            std::lock_guard<std::mutex> lk(g_mx);
            int on = 0;
            for (Core &co : g_core)
                for (Voice &v : co.v)
                    on += v.phase != OFF;
            rt_log("[snd] 10 s: %u key-ons, %u KB uploaded, %d voices playing, peak %d\n", g_statKon,
                   g_statUpload >> 10, on, g_statPeak);
            g_statKon = g_statUpload = 0;
            g_statPeak = 0;
        }
    }
}

// --------------------------------------------------------------- libsd registers (g_mx held)
static void setParam(u32 e, u32 val) {
    Core &co = g_core[e & 1];
    u32 reg = e >> 8;
    Voice &v = co.v[std::min<u32>((e >> 1) & 31, 23)];
    if (reg <= 7 && val & 0x8000 && reg <= 1) {
        static int n = 0;
        if (n++ < 5)
            rt_log("[snd] volume sweep %04x not supported\n", val);
    }
    switch (reg) {
        case 0:
            v.volL = vol(val);
            return;
        case 1:
            v.volR = vol(val);
            return;
        case 2:
            v.pitch = (u16)val;
            return;
        case 3:
            v.adsr1 = (u16)val;
            return;
        case 4:
            v.adsr2 = (u16)val;
            return;
    }
    switch (e & ~1u) {
        case 0x980:
            co.mvolL = (u16)val;
            return;
        case 0xa80:
            co.mvolR = (u16)val;
            return;
    }
    co.other[(u16)e] = val;
}
static u32 getParam(u32 e) {
    Core &co = g_core[e & 1];
    Voice &v = co.v[std::min<u32>((e >> 1) & 31, 23)];
    switch (e >> 8) {
        case 0:
            return (u16)v.volL >> 1;
        case 1:
            return (u16)v.volR >> 1;
        case 2:
            return v.pitch;
        case 3:
            return v.adsr1;
        case 4:
            return v.adsr2;
        case 5:
            return v.env;
    }
    switch (e & ~1u) {
        case 0x980:
            return co.mvolL;
        case 0xa80:
            return co.mvolR;
    }
    return co.other[(u16)e];
}
static void setSwitch(u32 e, u32 val) {
    Core &co = g_core[e & 1];
    switch (e >> 8) {
        case 0x15:
            for (int n = 0; n < 24; n++)
                if (val >> n & 1)
                    keyOn(co, n);
            return;
        case 0x16:
            for (int n = 0; n < 24; n++)
                if (val >> n & 1 && co.v[n].phase != OFF) {
                    trace('O', co.v[n]);
                    co.v[n].phase = RELEASE;
                    co.v[n].envWait = 0;
                }
            return;
        case 0x17:
            co.endx = 0;
            return;
    }
    co.other[(u16)e] = val;
}
static u32 getSwitch(u32 e) {
    Core &co = g_core[e & 1];
    return (e >> 8) == 0x17 ? co.endx : co.other[(u16)e];
}
static void setAddr(u32 e, u32 val) {
    Core &co = g_core[e & 1];
    Voice &v = co.v[std::min<u32>((e >> 1) & 31, 23)];
    val &= SPU_SIZE - 16;
    switch (e & 0xff40) {
        case 0x2040:
            v.ssa = val;
            return;
        case 0x2140:
            v.lsa = val;
            return;
    }
    co.other[(u16)e] = val;
}
static u32 getAddr(u32 e) {
    Core &co = g_core[e & 1];
    Voice &v = co.v[std::min<u32>((e >> 1) & 31, 23)];
    switch (e & 0xff40) {
        case 0x2040:
            return v.ssa;
        case 0x2140:
            return v.lsa;
        case 0x2240:
            return v.nax;
    }
    return co.other[(u16)e];
}

// --------------------------------------------------------------- libsdr
HLE(0031b0b0) { // sceSdRemoteInit
    static bool started = false;
    if (!started) {
        started = true;
        std::thread(audioThread).detach();
    }
    ret(c, 0);
}
HLE(0031b158) { // sceSdTransToIOP(void *ee, u32 iop, u32 size, int wait)
    u32 src = A(0), dst = A(1), n = A(2);
    if (dst >= IOP_SIZE || n > IOP_SIZE - dst) {
        rt_log("[snd] TransToIOP out of range: %08x + %x\n", dst, n);
        ret(c, -1);
        return;
    }
    std::lock_guard<std::mutex> lk(g_mx);
    for (u32 k = 0; k < n; k++)
        g_iop[dst + k] = rd8(src + k);
    ret(c, 0);
}
void iop_dma_in(u32 dst, u32 src, u32 n) { // sceSifSetDma
    if (dst >= IOP_SIZE || n > IOP_SIZE - dst) {
        static int w = 0;
        if (w++ < 10)
            rt_log("[sif] DMA to %08x + %x ignored\n", dst, n);
        return;
    }
    std::lock_guard<std::mutex> lk(g_mx);
    for (u32 k = 0; k < n; k++)
        g_iop[dst + k] = rd8(src + k);
}
HLE(0031b1f0) { // sceSdRemote(int mode, int cmd, ...): arguments from a2 on
    u32 cmd = A(1);
    std::lock_guard<std::mutex> lk(g_mx);
    switch (cmd) {
        case 0x8000:
            for (Core &co : g_core)
                co = Core();
            ret(c, 0);
            return; // Init
        case 0x8010:
            setParam(A(2), A(3));
            ret(c, 0);
            return;
        case 0x8020:
            ret(c, getParam(A(2)));
            return;
        case 0x8030:
            setSwitch(A(2), A(3));
            ret(c, 0);
            return;
        case 0x8040:
            ret(c, (s32)getSwitch(A(2)));
            return;
        case 0x8050:
            setAddr(A(2), A(3));
            ret(c, 0);
            return;
        case 0x8060:
            ret(c, (s32)getAddr(A(2)));
            return;
        case 0x80b0: { // ProcBatch(iop list, returns, count)
            u32 p = A(2), n = A(4);
            for (u32 k = 0; k < n && p + 8 <= IOP_SIZE; k++, p += 8) {
                u16 func, entry;
                u32 val;
                memcpy(&func, g_iop + p, 2);
                memcpy(&entry, g_iop + p + 2, 2);
                memcpy(&val, g_iop + p + 4, 4);
                switch (func) {
                    case 1:
                        setParam(entry, val);
                        break;
                    case 2:
                        setSwitch(entry, val);
                        break;
                    case 3:
                        setAddr(entry, val);
                        break;
                    case 6:
                        wr32(val, entry);
                        break; // write to EE memory
                    default: {
                        static int w = 0;
                        if (w++ < 10)
                            rt_log("[snd] batch function %u not supported\n", func);
                    }
                }
            }
            ret(c, 0);
            return;
        }
        case 0x80d0: { // VoiceTrans(channel, mode, iop, spu, size)
            u32 mode = A(3), src = A(4), dst = A(5), n = A(6);
            if (mode != 0 || src >= IOP_SIZE || n > IOP_SIZE - src || dst >= SPU_SIZE || n > SPU_SIZE - dst) {
                static int w = 0;
                if (w++ < 10)
                    rt_log("[snd] VoiceTrans(%u, %08x -> %08x, %x) ignored\n", mode, src, dst, n);
                ret(c, 0);
                return;
            }
            memcpy(g_spu + dst, g_iop + src, n);
            g_statUpload += n;
            ret(c, n);
            return;
        }
        case 0x80e0: { // BlockTrans(channel, mode, iop, size, start)
            u32 mode = A(3) & 15, addr = A(4), n = A(5) & ~1023u, at = A(6);
            ret(c, (s32)blockPos());
            // stop: returns the position
            if (mode == 2) {
                g_blk.on = false;
                return;
            }
            if ((mode != 0 && mode != 3) || addr >= IOP_SIZE || !n || n > IOP_SIZE - addr) {
                rt_log("[snd] BlockTrans(mode %x, %08x, %x) ignored\n", A(3), addr, n);
                return;
            }
            g_blk.on = true;
            g_blk.addr = addr;
            g_blk.size = n;
            g_blk.frame = 0;
            g_blk.pos = mode == 3 ? ((at - addr) & ~1023u) % n : 0;
            rt_log("[snd] block stream: iop %08x + %x from %x\n", addr, n, g_blk.pos);
            return;
        }
        case 0x80f0:
            ret(c, 1);
            return; // VoiceTrans status: complete
        case 0x8100:
            ret(c, g_blk.on ? (s32)blockPos() : 1);
            return; // BlockTrans status: play position
    }
    static int w = 0;
    if (w++ < 20)
        rt_log("[snd] sceSdRemote(0x%04x, %08x, %08x) not supported\n", cmd, A(2), A(3));
    ret(c, 0);
}
