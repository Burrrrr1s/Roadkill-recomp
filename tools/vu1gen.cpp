// VU1 microcode -> C++ translator.
// usage: vu1gen <outdir> <entries.txt> <prog.bin | game ELF>...
// Given the game's ELF (SLUS_206.87), the programs are taken from it: the game uploads each one with a run of VIF "MPG"
// commands (256 instructions each, from micro address 0) stored in its data. So no copy of the game's microcode is needed.
// Each program image (loaded at micro address 0) becomes one function; see runtime/vu1_core.h (Vu1Prog).
#include "../runtime/vu1_core.h"
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

struct Pair {
    u32 lo, up;
};
static std::vector<u8> readAll(const char *p) {
    FILE *f = fopen(p, "rb");
    if (!f) {
        fprintf(stderr, "cannot read %s\n", p);
        exit(1);
    }
    std::vector<u8> v;
    u8 b[4096];
    size_t n;
    while ((n = fread(b, 1, sizeof b, f)) > 0)
        v.insert(v.end(), b, b + n);
    fclose(f);
    return v;
}
// VF registers an instruction pair may write (superset)
static std::set<int> writes(const Pair &p) {
    std::set<int> s;
    int fn = p.up & 63, op2 = ((p.up >> 4) & 0x7c) | (p.up & 3);
    if (!(fn >= 0x3c && op2 == 0x2f)) {
        s.insert((p.up >> 6) & 31);
        s.insert((p.up >> 16) & 31);
    }
    if (!(p.up & 0x80000000u)) {
        u32 op = p.lo >> 25;
        if (op == 0 || (op == 0x40 && (p.lo & 63) >= 0x3c))
            s.insert((p.lo >> 16) & 31);
    }
    s.erase(0);
    return s;
}
static std::set<int> reads(const Pair &p) {
    std::set<int> s;
    VuSrc a = vuUpperSrc(p.up), b = {{0, 0}, {0, 0}};
    if (!(p.up & 0x80000000u))
        b = vuLowerSrc(p.lo);
    for (int k = 0; k < 2; k++) {
        if (a.m[k])
            s.insert(a.r[k]);
        if (b.m[k])
            s.insert(b.r[k]);
    }
    s.erase(0);
    return s;
}

// Every program in an ELF: a chain of VIF codes starting with MPG to address 0, made of MPG (0x4a) and NOP (0x00) codes.
static std::vector<std::vector<u8>> programsInElf(const std::vector<u8> &elf) {
    std::vector<std::vector<u8>> out;
    auto code = [&](size_t p) {
        u32 v;
        memcpy(&v, &elf[p], 4);
        return v;
    };
    for (size_t p = 0; p + 8 <= elf.size(); p += 4) {
        u32 v = code(p);
        if (v != 0x4a000000u) // MPG, 256 instructions, to address 0
            continue;
        std::vector<u8> img;
        size_t q = p;
        while (q + 4 <= elf.size()) {
            u32 c = code(q), cmd = (c >> 24) & 0x7f;
            if (cmd == 0x00) { // NOP between the packets
                q += 4;
                continue;
            }
            if (cmd != 0x4a)
                break;
            u32 num = (c >> 16) & 0xff, addr = (c & 0xffff) * 8;
            if (!num)
                num = 256;
            if (q + 4 + num * 8 > elf.size() || addr + num * 8 > 16384)
                break;
            if (img.size() < addr + num * 8)
                img.resize(addr + num * 8);
            memcpy(&img[addr], &elf[q + 4], num * 8);
            q += 4 + num * 8;
        }
        if (img.size() >= 4096) { // a whole program, not a stray word
            out.push_back(img);
            p = q - 4;
        }
    }
    return out;
}

int main(int argc, char **argv) {
    if (argc < 4)
        return 1;
    std::vector<std::vector<u8>> images;
    for (int k = 3; k < argc; k++) {
        auto data = readAll(argv[k]);
        if (data.size() > 4 && !memcmp(data.data(),
                                       "\x7f"
                                       "ELF",
                                       4)) {
            auto progs = programsInElf(data);
            printf("%s: %zu VU1 programs\n", argv[k], progs.size());
            images.insert(images.end(), progs.begin(), progs.end());
        } else
            images.push_back(data);
    }
    std::string out = argv[1];
    std::vector<u32> seeds;
    if (FILE *f = fopen(argv[2], "r")) {
        u32 x;
        while (fscanf(f, "%x", &x) == 1)
            seeds.push_back(x);
        fclose(f);
    }
    int nprog = (int)images.size();
    for (int n = 0; n < nprog; n++) {
        const auto &img = images[n];
        u32 np = (u32)img.size() / 8;
        std::vector<Pair> c(np);
        memcpy(c.data(), img.data(), np * 8);
        std::set<u32> lab; // pair indices
        bool needMac = false;
        for (u32 e : seeds)
            if (e / 8 < np)
                lab.insert(e / 8);
        for (u32 k = 0; k < np; k++) {
            u32 op = c[k].lo >> 25;
            if (!(c[k].up & 0x80000000u) && op >= 0x14 && op <= 0x1b)
                needMac = true;
            if (c[k].up & 0x40000000u)
                lab.insert(k + 2);
            if (vuIsBranch(c[k].lo, c[k].up)) {
                if (op != 0x24 && op != 0x25)
                    lab.insert(((k * 8 + 8 + vuImm11(c[k].lo) * 8) & 0x3fff) / 8);
                if (op == 0x21 || op == 0x25)
                    lab.insert(k + 2);
            }
        }
        for (u32 k = 0; k < np; k++)
            if (vuIsBranch(c[k].lo, c[k].up) && lab.count(k + 1))
                lab.insert(k + 2);
        for (auto it = lab.begin(); it != lab.end();)
            if (*it >= np)
                it = lab.erase(it);
            else
                ++it;

        char fn[512];
        snprintf(fn, sizeof fn, "%s/prog_%d.cpp", out.c_str(), n);
        FILE *o = fopen(fn, "w");
        if (!o)
            return 1;
        fprintf(o, "// Generated by tools/vu1gen.cpp - do not edit.\n#include \"../runtime/vu1_core.h\"\n");
        fprintf(o, "extern const u8 vu1_image_%d[%u] = {", n, (u32)img.size());
        for (size_t k = 0; k < img.size(); k++)
            fprintf(o, "%s%u,", k % 32 ? "" : "\n", img[k]);
        fprintf(o, "\n};\nextern const u8 vu1_label_%d[2048] = {", n);
        for (u32 k = 0; k < 2048; k++)
            fprintf(o, "%s%d,", k % 64 ? "" : "\n", lab.count(k) ? 1 : 0);
        fprintf(o, "\n};\n#define P(pc, lo, up, chk) vuPair(V, lo, up, pc, chk, %s)\n", needMac ? "true" : "false");
        fprintf(o, "int vu1_run_%d(u32 pc) {\n    VU1State &V = g_vu1;\ndispatch:\n    switch (pc) {\n", n);
        for (u32 l : lab)
            fprintf(o, "    case 0x%04x: goto L_%04x;\n", l * 8, l * 8);
        fprintf(o, "    default: return (int)pc;\n    }\n");

        std::vector<u32> hist;
        bool dead = true; // pairs executed since the last label
        auto emitPair = [&](u32 k, const char *pre, const char *post) {
            bool chk = false;
            auto r = reads(c[k]);
            if (hist.size() < 3)
                chk = !r.empty();
            else
                for (size_t h = hist.size() - 3; h < hist.size(); h++)
                    for (int w : writes(c[hist[h]]))
                        if (r.count(w))
                            chk = true;
            fprintf(o, "%sP(0x%04x, 0x%08xu, 0x%08xu, %s)%s", pre, k * 8, c[k].lo, c[k].up, chk ? "true" : "false",
                    post);
            hist.push_back(k);
        };
        auto gotoLabel = [&](u32 l) {
            if (lab.count(l))
                fprintf(o, "goto L_%04x;", l * 8);
            else
                fprintf(o, "return 0x%04x;", (l * 8) & 0x3fff);
        };
        for (u32 k = 0; k < np; k++) {
            if (lab.count(k)) {
                fprintf(o, "L_%04x:\n", k * 8);
                hist.clear();
                dead = false;
            }
            if (dead)
                continue;
            bool br = vuIsBranch(c[k].lo, c[k].up), e = c[k].up & 0x40000000u;
            if (k + 1 >= np && (br || e)) {
                fprintf(o, "    return 0x%04x;\n", k * 8);
                dead = true;
                continue;
            }
            if (e) {
                emitPair(k, "    ", ";\n");
                emitPair(k + 1, "    ", ";\n");
                fprintf(o, "    return ~0x%04x;\n", ((k + 2) * 8) & 0x3fff);
                dead = true;
                continue;
            }
            if (!br) {
                emitPair(k, "    ", ";\n");
                continue;
            }
            const Pair &d = c[k + 1];
            if (vuIsBranch(d.lo, d.up) || (d.up & 0x40000000u)) {
                fprintf(o, "    return 0x%04x;\n", k * 8);
                dead = true;
                continue;
            }
            u32 op = c[k].lo >> 25, tgt = ((k * 8 + 8 + vuImm11(c[k].lo) * 8) & 0x3fff) / 8;
            if (op == 0x24 || op == 0x25) {
                emitPair(k, "    ", ";");
                emitPair(k + 1, " pc = V.target; ", "; goto dispatch;\n");
                dead = true;
                k++;
            } else if (op == 0x20 || op == 0x21) {
                emitPair(k, "    ", ";");
                emitPair(k + 1, " ", "; ");
                gotoLabel(tgt);
                fprintf(o, "\n");
                dead = true;
                k++;
            } else {
                emitPair(k, "    { bool t = ", "; ");
                emitPair(k + 1, "", "; if (t) ");
                gotoLabel(tgt);
                fprintf(o, " }\n");
                if (lab.count(k + 1)) {
                    fprintf(o, "    ");
                    gotoLabel(k + 2);
                    fprintf(o, "\n");
                    dead = true;
                } else {
                    k++;
                    continue;
                }
                k++;
            }
            // k is now the delay slot; emit it again if something jumps straight to it
            if (lab.count(k)) {
                fprintf(o, "L_%04x:\n", k * 8);
                hist.clear();
                dead = false;
                emitPair(k, "    ", ";\n");
            }
        }
        if (!dead)
            fprintf(o, "    return 0x%04x;\n", (np * 8) & 0x3fff);
        fprintf(o, "}\n");
        fclose(o);
        printf("prog %d: %u pairs, %zu labels, mac flags %s\n", n, np, lab.size(), needMac ? "used" : "unused");
    }
    FILE *o = fopen((out + "/table.cpp").c_str(), "w");
    if (!o)
        return 1;
    fprintf(o, "// Generated by tools/vu1gen.cpp - do not edit.\n#include \"../runtime/vu1_core.h\"\n");
    for (int n = 0; n < nprog; n++)
        fprintf(o, "extern const u8 vu1_image_%d[], vu1_label_%d[]; int vu1_run_%d(u32);\n", n, n, n);
    fprintf(o, "extern const Vu1Prog g_vu1Progs[] = {\n");
    for (int n = 0; n < nprog; n++)
        fprintf(o, "    {\"prog_%d\", vu1_image_%d, %u, vu1_label_%d, vu1_run_%d},\n", n, n, (u32)images[n].size(), n,
                n);
    fprintf(o, "};\nextern const int g_vu1ProgCount = %d;\n", nprog);
    fclose(o);
    return 0;
}
// the generator never executes microcode, but the shared header references these
u8 *g_vu1Data, *g_vu1Micro;
u32 g_vu1Top, g_vu1Itop;
VU1State g_vu1;
u64 g_perf[4];
void vu1_xgkick(u32) {}
