// DMAC source-chain walker and VIF1 command processor.
#include "rt.h"
#include "gfx.h"
#include <vector>
#include <map>
#include <tuple>

u128 *dma_ptr(u32 a) {
    if (a & 0x80000000u)
        return (u128 *)(g_spr + (a & 0x3ff0));
    return (u128 *)(g_ram + (a & (RAM_SIZE - 1) & ~15u));
}

// ------------------------------------------------------------------ DMAC chain mode (VIF1, GIF)
template <class Sink> static void walkChain(const char *name, u32 chcr, u32 tadr, Sink sink) {
    u32 stack[2];
    int sp = 0;
    bool tte = chcr & 0x40, tie = chcr & 0x80;
    for (int guard = 0; guard < 200000; guard++) {
        u64 tag = *(u64 *)dma_ptr(tadr);
        u32 qwc = tag & 0xffff, id = (tag >> 28) & 7, irq = (tag >> 31) & 1;
        u32 addr = (u32)(tag >> 32) & 0x7ffffff0u;
        if (tag >> 63)
            addr |= 0x80000000u;
        if (tte) {
            u32 w[2];
            memcpy(w, (u8 *)dma_ptr(tadr) + 8, 8);
            sink(nullptr, 0, w);
        }
        u32 next = 0;
        bool end = false;
        switch (id) {
            case 0:
                sink(dma_ptr(addr), qwc, nullptr);
                end = true;
                break;                               // refe
            case 1:
                sink(dma_ptr(tadr + 16), qwc, nullptr);
                next = tadr + 16 + qwc * 16;
                break;          // cnt
            case 2:
                sink(dma_ptr(tadr + 16), qwc, nullptr);
                next = addr;
                break;                          // next
            case 3:
            case 4:
                sink(dma_ptr(addr), qwc, nullptr);
                next = tadr + 16;
                break;                  // ref / refs
            case 5:
                sink(dma_ptr(tadr + 16), qwc, nullptr);                                              // call
                if (sp >= 2) {
                    rt_log("[dma] %s call stack overflow\n", name);
                    return;
                }
                stack[sp++] = tadr + 16 + qwc * 16;
                next = addr;
                break;
            case 6:
                sink(dma_ptr(tadr + 16), qwc, nullptr);                                              // ret
                if (sp == 0)
                    end = true;
                else
                    next = stack[--sp];
                break;
            case 7:
                sink(dma_ptr(tadr + 16), qwc, nullptr);
                end = true;
                break;                          // end
        }
        if (end || (irq && tie))
            return;
        tadr = (next & 0xfffffff0u) | (next & 0x80000000u);
    }
    rt_log("[dma] %s chain did not terminate\n", name);
}

void dma_vif1(u32 chcr, u32 madr, u32 qwc, u32 tadr) {
    PerfScope perf{0};
    if (((chcr >> 2) & 3) == 1) {   // chain
        if (qwc)
            vif1_process((const u32 *)dma_ptr(madr), qwc * 4);
        walkChain("VIF1", chcr, tadr, [](const u128 *p, u32 n, const u32 *tagw) {
            if (tagw)
                vif1_process(tagw, 2);
            else if (n)
                vif1_process((const u32 *)p, n * 4);
        });
    } else
        vif1_process((const u32 *)dma_ptr(madr), qwc * 4);
}
void dma_gif(u32 chcr, u32 madr, u32 qwc, u32 tadr) {
    if (((chcr >> 2) & 3) == 1) {
        // a GIF packet may span the blocks of a chain (image tag in one, pixels in the next): join them
        static std::vector<u128> pk;
        pk.clear();
        if (qwc)
            pk.insert(pk.end(), dma_ptr(madr), dma_ptr(madr) + qwc);
        walkChain("GIF", chcr & ~0x40u, tadr, [](const u128 *p, u32 n, const u32 *) {
            if (n)
                pk.insert(pk.end(), p, p + n);
        });
        gif_path(3, pk.data(), (u32)pk.size());
    } else
        gif_path(3, dma_ptr(madr), qwc);
}

// ------------------------------------------------------------------ VIF1
static struct {
    u32 cl = 1, wl = 1, mode = 0, mask = 0, row[4] = {}, col[4] = {};
    u32 base = 0, ofst = 0, tops = 0, top = 0, itops = 0, itop = 0, dbf = 0;
    // in-progress command
    u32 cmd = 0, need = 0;
    std::vector<u32> buf;
} V;
static std::map<int, u64> g_cmdCount;
static std::map<u32, u64> g_mscal;
static u64 g_unpackWords = 0, g_directQw = 0, g_mpgWords = 0;
static std::map<std::tuple<u32, u32, u32>, bool> g_mpgSeen;   // (addr, size, checksum) already dumped

void vif1_reset() {
    V = {};
    V.cl = V.wl = 1;
}

static u32 unpackWords(u32 code) {
    u32 vn = (code >> 26) & 3, vl = (code >> 24) & 3, num = (code >> 16) & 0xff;
    if (!num)
        num = 256;
    u32 bits = (vn == 3 && vl == 3) ? 16 : (vn + 1) * (32 >> vl);
    u32 n = (V.wl <= V.cl) ? num : (num / V.wl) * V.cl + std::min(num % V.wl, V.cl);
    return (n * bits + 31) / 32;
}

static void doUnpack(u32 code, const u32 *data) {
    u32 vn = (code >> 26) & 3, vl = (code >> 24) & 3, num = (code >> 16) & 0xff;
    if (!num)
        num = 256;
    bool usn = code & 0x4000, flg = code & 0x8000, msk = code & 0x10000000;
    u32 addr = code & 0x3ff;
    if (flg)
        addr += V.tops;
    const u8 *bytes = (const u8 *)data;
    u32 bitPos = 0;
    auto take = [&](u32 bits) -> u32 {
        u32 v = 0;
        if (bits == 32)
            memcpy(&v, bytes + bitPos / 8, 4);
        else if (bits == 16) {
            u16 h;
            memcpy(&h, bytes + bitPos / 8, 2);
            v = usn ? h : (u32)(s32)(s16)h;
        } else {
            u8 b = bytes[bitPos / 8];
            v = usn ? b : (u32)(s32)(s8)b;
        }
        bitPos += bits;
        return v;
    };
    u32 cycle = 0;
    for (u32 i = 0; i < num; i++) {
        u32 *dst = (u32 *)(g_vu1Data + ((addr & 0x3ff) * 16));
        bool fill = V.wl > V.cl && cycle >= V.cl;   // filling write: no data consumed
        u32 val[4] = {0, 0, 0, 0};
        if (!fill) {
            if (vn == 3 && vl == 3) {   // V4-5 (RGBA 5551)
                u16 c;
                memcpy(&c, bytes + bitPos / 8, 2);
                bitPos += 16;
                val[0] = (c & 0x1f) << 3;
                val[1] = ((c >> 5) & 0x1f) << 3;
                val[2] = ((c >> 10) & 0x1f) << 3;
                val[3] = (c >> 15) << 7;
            } else {
                u32 bits = 32 >> vl;
                if (vn == 0) {
                    u32 x = take(bits);
                    val[0] = val[1] = val[2] = val[3] = x;
                } else {
                    for (u32 k = 0; k <= vn; k++)
                        val[k] = take(bits);
                    if (vn == 1) {
                        val[2] = val[0];
                        val[3] = val[1];
                    }
                    if (vn == 2)
                        val[3] = dst[3];   // V3: w undefined -> keep
                }
            }
        }
        u32 cyc = std::min(cycle, 3u);
        for (int k = 0; k < 4; k++) {
            u32 m = msk ? (V.mask >> (cyc * 8 + k * 2)) & 3 : 0;
            if (fill && !msk)
                m = 1;   // filling without mask: undefined, use row
            u32 v;
            switch (m) {
                case 0:
                    v = val[k];
                    if (V.mode == 1)
                        v += V.row[k];
                    else if (V.mode == 2) {
                        V.row[k] += v;
                        v = V.row[k];
                    }
                    break;
                case 1:
                    v = V.row[k];
                    break;
                case 2:
                    v = V.col[cyc];
                    break;
                default:
                    continue;   // write protect
            }
            dst[k] = v;
        }
        addr++;
        cycle++;
        if (V.wl <= V.cl) {
            if (cycle == V.wl) {
                addr += V.cl - V.wl;
                cycle = 0;
            }
        } else if (cycle == V.wl)
            cycle = 0;
    }
    g_unpackWords += unpackWords(code);
}

static void startVU(u32 pc) {
    V.top = V.tops;
    V.itop = V.itops;
    V.dbf ^= 1;
    V.tops = V.base + (V.dbf ? V.ofst : 0);
    g_mscal[pc]++;
    extern u32 g_vu1Top, g_vu1Itop;
    g_vu1Top = V.top;
    g_vu1Itop = V.itop;
    vu1_exec(pc);
}

static void execCmd(u32 code, const u32 *d) {
    u32 c = (code >> 24) & 0x7f, imm = code & 0xffff, num = (code >> 16) & 0xff;
    g_cmdCount[c >= 0x60 ? 0x60 : c]++;
    if (c >= 0x60) {
        doUnpack(code, d);
        return;
    }
    switch (c) {
        case 0x00:
        case 0x06:
        case 0x07:
        case 0x10:
        case 0x11:
        case 0x13:
            break;   // NOP, MSKPATH3, MARK, FLUSH*
        case 0x01:
            V.cl = imm & 0xff;
            V.wl = imm >> 8;
            if (!V.wl)
                V.wl = 256;
            if (!V.cl)
                V.cl = 256;
            break;
        case 0x02:
            V.ofst = imm & 0x3ff;
            V.dbf = 0;
            V.tops = V.base;
            break;
        case 0x03:
            V.base = imm & 0x3ff;
            break;
        case 0x04:
            V.itops = imm & 0x3ff;
            break;
        case 0x05:
            V.mode = imm & 3;
            break;
        case 0x14:
        case 0x15:
            startVU(imm * 8);
            break;     // MSCAL / MSCALF
        case 0x17:
            startVU(g_vu1Pc);
            break;                // MSCNT
        case 0x20:
            V.mask = d[0];
            break;
        case 0x30:
            memcpy(V.row, d, 16);
            break;
        case 0x31:
            memcpy(V.col, d, 16);
            break;
        case 0x4a: {                                       // MPG
            u32 n = num ? num : 256, at = imm * 8;
            extern bool g_vu1MicroDirty;
            if (at + n * 8 <= 0x4000 && !memcmp(g_vu1Micro + at, d, n * 8))
                break;   // already loaded
            g_vu1MicroDirty = true;
            for (u32 k = 0; k < n * 2; k++)
                memcpy(g_vu1Micro + ((at + k * 4) & 0x3fff), &d[k], 4);
            g_mpgWords += n * 2;
            u32 sum = 0;
            for (u32 k = 0; k < n * 2; k++)
                sum = sum * 31 + d[k];
            auto key = std::make_tuple(at, n * 8, sum);
            if (!g_mpgSeen.count(key)) {
                g_mpgSeen[key] = true;
                char fn[64];
                snprintf(fn, sizeof fn, "vu1_mpg_%04x_%04x_%08x.bin", at, n * 8, sum);
                static const bool dump = getenv("RK_VU1DUMP") != nullptr; // development: new microcode for tools/vu1gen
                if (dump)
                    if (FILE *f = fopen(fn, "wb")) {
                        fwrite(d, 4, n * 2, f);
                        fclose(f);
                    }
                rt_log("[vif1] MPG addr=%04x size=%x (new program, dumped %s)\n", at, n * 8, fn);
            }
            break;
        }
        case 0x50:
        case 0x51: {
            u32 n = imm ? imm : 65536;
            gif_path(2, (const u128 *)d, n);
            g_directQw += n;
            break;
        }
        default: {
            static int warn = 0;
            if (warn++ < 10)
                rt_log("[vif1] unknown VIF command %02x (code %08x)\n", c, code);
        }
    }
}

static u32 cmdWords(u32 code) {
    u32 c = (code >> 24) & 0x7f, imm = code & 0xffff, num = (code >> 16) & 0xff;
    if (c >= 0x60)
        return unpackWords(code);
    switch (c) {
        case 0x20:
            return 1;
        case 0x30:
        case 0x31:
            return 4;
        case 0x4a:
            return (num ? num : 256) * 2;
        case 0x50:
        case 0x51:
            return (imm ? imm : 65536) * 4;
    }
    return 0;
}

void vif1_process(const u32 *w, u32 n) {
    for (u32 i = 0; i < n;) {
        if (V.need) { // collecting data for the pending command
            u32 take = std::min(V.need, n - i);
            V.buf.insert(V.buf.end(), w + i, w + i + take);
            i += take;
            V.need -= take;
            if (!V.need)
                execCmd(V.cmd, V.buf.data());
            continue;
        }
        u32 code = w[i++];
        u32 need = cmdWords(code);
        if (need == 0) {
            execCmd(code, nullptr);
            continue;
        }
        // fast path: whole payload here
        if (n - i >= need) {
            execCmd(code, w + i);
            i += need;
            continue;
        }
        V.cmd = code;
        V.need = need;
        V.buf.assign(w + i, w + n);
        V.need -= (n - i);
        i = n;
    }
}

void vu1_stats(u64 &calls, u64 &pairs, u64 &unk);
void vif1_stats_dump() {
    {
        static u64 last[4];
        static auto lt = std::chrono::steady_clock::now();
        auto nt = std::chrono::steady_clock::now();
        rt_log("[perf] over %.1f s: VIF1 total %.2f s, VU1+kick %.2f s, GS %.2f s\n", (nt - lt).count() / 1e9,
               (g_perf[0] - last[0]) / 1e9, (g_perf[1] - last[1]) / 1e9, (g_perf[2] - last[2]) / 1e9);
        lt = nt;
        memcpy(last, g_perf, sizeof last);
    }
    {
        u64 a, b, c;
        vu1_stats(a, b, c);
        rt_log("[vu1] %llu programs, %llu cycles, %llu unknown opcodes\n", (unsigned long long)a, (unsigned long long)b,
               (unsigned long long)c);
    }
    std::string s;
    for (auto &kv : g_cmdCount) {
        char b[32];
        snprintf(b, sizeof b, " %02x:%llu", kv.first, (unsigned long long)kv.second);
        s += b;
    }
    rt_log("[vif1] commands%s | unpack words %llu, DIRECT qw %llu, MPG words %llu\n", s.c_str(),
           (unsigned long long)g_unpackWords, (unsigned long long)g_directQw, (unsigned long long)g_mpgWords);
    s.clear();
    for (auto &kv : g_mscal) {
        char b[32];
        snprintf(b, sizeof b, " %04x:%llu", kv.first, (unsigned long long)kv.second);
        s += b;
    }
    rt_log("[vif1] MSCAL entry points%s\n", s.c_str());
}
