// Roadkill static recompiler: PS2 EE (R5900) ELF -> C++.
// Usage: recomp <elf> <infoDir> <overrides.txt> <outDir> [nFiles]
//   infoDir: functions.tsv, jumptables.tsv (from scripts/ExportRecompInfo.java)
//   overrides.txt: "<hexaddr> <name>" per line: functions implemented by the runtime (HLE); no body is emitted.
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <cstdarg>
#include <functional>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int16_t s16;
typedef int32_t s32;
typedef uint64_t u64;

// ------------------------------------------------------------------------------------------------ ELF
struct Image {
    u32 base = 0, end = 0;
    std::vector<u8> bytes;
};
static Image g_img;          // executable bytes, [base, end)
static u32 g_entry;
struct DataWord {
    std::string sec;
    u32 addr, val;
};
static std::vector<DataWord> g_dataWords;
static u32 g_execEnd;        // end of recompilable code (start of .vutext)

static std::vector<u8> readFile(const std::string &p) {
    FILE *f = fopen(p.c_str(), "rb");
    if (!f)
        throw std::runtime_error("cannot open " + p);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<u8> v(n);
    if (fread(v.data(), 1, n, f) != (size_t)n)
        throw std::runtime_error("read " + p);
    fclose(f);
    return v;
}
template <class T> static T get(const std::vector<u8> &v, size_t o) {
    T x;
    memcpy(&x, &v[o], sizeof(T));
    return x;
}

static void loadElf(const std::string &path) {
    auto e = readFile(path);
    if (get<u32>(e, 0) != 0x464c457f)
        throw std::runtime_error("not ELF");
    g_entry = get<u32>(e, 0x18);
    u32 shoff = get<u32>(e, 0x20);
    u16 shnum = get<u16>(e, 0x30), shstr = get<u16>(e, 0x32);
    u32 strOff = get<u32>(e, shoff + shstr * 40 + 16);
    // executable range: all SHF_EXECINSTR PROGBITS sections with addr != 0, except .vutext
    u32 lo = 0xffffffff, hi = 0;
    g_execEnd = 0xffffffff;
    struct S {
        u32 addr, off, size;
    };
    std::vector<S> secs;
    for (int i = 0; i < shnum; i++) {
        u32 b = shoff + i * 40;
        std::string name((const char *)&e[strOff + get<u32>(e, b)]);
        u32 type = get<u32>(e, b + 4), flags = get<u32>(e, b + 8), addr = get<u32>(e, b + 12),
            off = get<u32>(e, b + 16), size = get<u32>(e, b + 20);
        if (name == ".vutext") {
            g_execEnd = addr;
            continue;
        }
        if (type != 1 || !(flags & 4) || addr == 0 || size == 0)
            continue;
        secs.push_back({addr, off, size});
        lo = std::min(lo, addr);
        hi = std::max(hi, addr + size);
    }
    if (g_execEnd > hi)
        g_execEnd = hi;
    // remember data sections for code-pointer discovery
    for (int i = 0; i < shnum; i++) {
        u32 b = shoff + i * 40;
        std::string name((const char *)&e[strOff + get<u32>(e, b)]);
        u32 type = get<u32>(e, b + 4), flags = get<u32>(e, b + 8), addr = get<u32>(e, b + 12),
            off = get<u32>(e, b + 16), size = get<u32>(e, b + 20);
        if (type != 1 || (flags & 4) || addr == 0 || size < 4 || !(flags & 2))
            continue;
        for (u32 o = (4 - (addr & 3)) & 3; o + 4 <= size; o += 4)
            g_dataWords.push_back({name, addr + o, get<u32>(e, off + o)});
    }
    g_img.base = lo;
    g_img.end = hi;
    g_img.bytes.assign(hi - lo, 0);
    for (auto &s : secs)
        memcpy(&g_img.bytes[s.addr - lo], &e[s.off], s.size);
    fprintf(stderr, "code %08x-%08x, recompile up to %08x, entry %08x\n", lo, hi, g_execEnd, g_entry);
}
static bool inCode(u32 a) {
    return a >= g_img.base && a < g_execEnd;
}
static u32 word(u32 a) {
    u32 v;
    memcpy(&v, &g_img.bytes[a - g_img.base], 4);
    return v;
}

// ------------------------------------------------------------------------------------------------ info
struct Func {
    u32 entry, end;
    std::string name, src;
    bool override_ = false;
    std::string ovName;
};
static std::map<u32, Func> g_funcs;
static std::unordered_map<u32, std::vector<u32>> g_jumpTables;   // jr addr -> targets
static std::map<u32, std::string> g_overrides;
static std::map<u32, std::string>
    g_wraps;   // "<addr> wrap:<name>": the runtime implements F_addr, the original body is emitted as O_addr

static std::vector<std::string> split(const std::string &s, char d) {
    std::vector<std::string> r;
    std::string cur;
    for (char ch : s) {
        if (ch == d) {
            r.push_back(cur);
            cur.clear();
        } else if (ch != '\r')
            cur += ch;
    }
    r.push_back(cur);
    return r;
}
static void loadInfo(const std::string &dir, const std::string &ovPath) {
    std::ifstream f(dir + "/functions.tsv");
    std::string line;
    std::getline(f, line);
    while (std::getline(f, line)) {
        auto c = split(line, '\t');
        if (c.size() < 3)
            continue;
        u32 e = (u32)strtoul(c[0].c_str(), 0, 16);
        if (!inCode(e))
            continue;
        g_funcs[e] = Func{e, 0, c[2], c.size() > 3 ? c[3] : ""};
    }
    std::ifstream j(dir + "/jumptables.tsv");
    std::getline(j, line);
    while (std::getline(j, line)) {
        auto c = split(line, '\t');
        if (c.size() < 3 || c[2].empty())
            continue;
        std::vector<u32> t;
        for (auto &x : split(c[2], ','))
            t.push_back((u32)strtoul(x.c_str(), 0, 16));
        g_jumpTables[(u32)strtoul(c[0].c_str(), 0, 16)] = t;
    }
    std::ifstream o(ovPath);
    while (std::getline(o, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        std::istringstream ss(line);
        std::string a, n;
        ss >> a >> n;
        (n.rfind("wrap:", 0) == 0 ? g_wraps : g_overrides)[(u32)strtoul(a.c_str(), 0, 16)] = n;
    }
}

// ------------------------------------------------------------------------------------------------ decode helpers
#define RS(i) (((i) >> 21) & 31)
#define RT(i) (((i) >> 16) & 31)
#define RD(i) (((i) >> 11) & 31)
#define SA(i) (((i) >> 6) & 31)
#define FN(i) ((i) & 63)
#define IMM(i) ((s32)(s16)((i) & 0xffff))
#define UIMM(i) ((i) & 0xffff)

static std::string fmt(const char *f, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, f);
    vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}
static std::string D(int r) {
    return fmt("c->r[%d].d[0]", r);
}
static std::string SD(int r) {
    return fmt("c->r[%d].sd[0]", r);
}
static std::string W(int r) {
    return fmt("c->r[%d].w[0]", r);
}
static std::string SW(int r) {
    return fmt("c->r[%d].sw[0]", r);
}
static std::string Q(int r) {
    return fmt("c->r[%d].q", r);
}
static std::string ADDR(u32 i) {
    return fmt("(u32)(c->r[%d].w[0] + 0x%xu)", RS(i), (u32)IMM(i));
}
static std::string set32(int rd, const std::string &e) {
    return rd ? fmt("c->r[%d].sd[0] = (s32)(u32)(%s);", rd, e.c_str()) : "";
}
static std::string set64(int rd, const std::string &e) {
    return rd ? fmt("c->r[%d].d[0] = (u64)(%s);", rd, e.c_str()) : "";
}

static std::map<std::string, int> g_unimpl;
static std::string unimpl(u32 pc, const std::string &what) {
    g_unimpl[what]++;
    return fmt("rt_unimpl(c, 0x%08x, \"%s\");", pc, what.c_str());
}

// ------------------------------------------------------------------------------------------------ branch classification
enum BKind { B_NONE, B_COND, B_J, B_JR, B_JALR };
struct BInfo {
    BKind k = B_NONE;
    bool likely = false, link = false;
    u32 target = 0;
    std::string cond;
    int rs = 0, rd = 0;
};

static BInfo classify(u32 pc, u32 i) {
    BInfo b;
    u32 op = i >> 26;
    u32 bt = pc + 4 + ((u32)IMM(i) << 2);
    auto cond = [&](const std::string &c, bool likely, bool link = false) {
        b.k = B_COND;
        b.cond = c;
        b.likely = likely;
        b.link = link;
        b.target = bt;
    };
    switch (op) {
        case 0x00:
            if (FN(i) == 0x08) {
                b.k = B_JR;
                b.rs = RS(i);
            } else if (FN(i) == 0x09) {
                b.k = B_JALR;
                b.rs = RS(i);
                b.rd = RD(i);
            }
            break;
        case 0x01: {
            int rt = RT(i);
            std::string s = SD(RS(i));
            switch (rt) {
                case 0x00:
                    cond(s + " < 0", false);
                    break;
                case 0x01:
                    cond(s + " >= 0", false);
                    break;
                case 0x02:
                    cond(s + " < 0", true);
                    break;
                case 0x03:
                    cond(s + " >= 0", true);
                    break;
                case 0x10:
                    cond(s + " < 0", false, true);
                    break;
                case 0x11:
                    cond(s + " >= 0", false, true);
                    break;
                case 0x12:
                    cond(s + " < 0", true, true);
                    break;
                case 0x13:
                    cond(s + " >= 0", true, true);
                    break;
            }
            break;
        }
        case 0x02:
        case 0x03:
            b.k = B_J;
            b.link = op == 3;
            b.target = ((pc + 4) & 0xf0000000u) | ((i & 0x3ffffff) << 2);
            break;
        case 0x04:
        case 0x14:
            cond(D(RS(i)) + " == " + D(RT(i)), op == 0x14);
            break;
        case 0x05:
        case 0x15:
            cond(D(RS(i)) + " != " + D(RT(i)), op == 0x15);
            break;
        case 0x06:
        case 0x16:
            cond(SD(RS(i)) + " <= 0", op == 0x16);
            break;
        case 0x07:
        case 0x17:
            cond(SD(RS(i)) + " > 0", op == 0x17);
            break;
        case 0x11:
            if (RS(i) == 0x08) {
                int t = RT(i) & 3;
                cond(t & 1 ? "(c->fcr31 & 0x800000u)" : "!(c->fcr31 & 0x800000u)", t >= 2);
            }
            break;
    }
    return b;
}

// ------------------------------------------------------------------------------------------------ VU0 macro ops
static const char *CMP = "xyzw";
static std::string vuDestLoop(int dest, const std::function<std::string(int)> &f) {
    std::string s;
    for (int k = 0; k < 4; k++)
        if (dest & (8 >> k))
            s += f(k);
    return s;
}
static std::string emitVU(u32 pc, u32 i) {
    int dest = (i >> 21) & 15, ft = RT(i), fs = RD(i), fd = SA(i), fn = FN(i);
    auto VFr = [](int r, int k) {
        return fmt("c->vf[%d].f[%d]", r, k);
    };
    auto Qf = std::string("(*(float*)&c->vi[22])"), If = std::string("(*(float*)&c->vi[21])");
    // generic 3-operand FMAC with optional accumulator source/dest
    enum Kind { ADD, SUB, MUL, MADD, MSUB, MAX, MIN };
    auto fmac = [&](Kind k, int dst /* -1 = ACC */, const std::function<std::string(int)> &rhs) {
        std::string s = "{ VF t = " + (dst < 0 ? std::string("c->vacc") : fmt("c->vf[%d]", dst)) + "; ";
        s += vuDestLoop(dest, [&](int c_) {
            std::string a = VFr(fs, c_), b = rhs(c_), acc = fmt("c->vacc.f[%d]", c_), e;
            switch (k) {
                case ADD:
                    e = "fadd(" + a + ", " + b + ")";
                    break;
                case SUB:
                    e = "fsub(" + a + ", " + b + ")";
                    break;
                case MUL:
                    e = "fmul(" + a + ", " + b + ")";
                    break;
                case MADD:
                    e = "fadd(" + acc + ", fmul(" + a + ", " + b + "))";
                    break;
                case MSUB:
                    e = "fsub(" + acc + ", fmul(" + a + ", " + b + "))";
                    break;
                case MAX:
                    e = "fmaxf(" + a + ", " + b + ")";
                    break;
                case MIN:
                    e = "fminf(" + a + ", " + b + ")";
                    break;
            }
            return fmt("t.f[%d] = %s; ", c_, e.c_str());
        });
        if (dst < 0)
            s += "c->vacc = t; ";
        else if (dst != 0)
            s += fmt("c->vf[%d] = t; ", dst);
        if (k != MAX && k != MIN)
            s += fmt("vu_mac(c, t, %d); ", dest);
        return s + "}";
    };
    auto bc = [&](int b) {
        return [=](int) {
            return fmt("c->vf[%d].f[%d]", ft, b);
        };
    };
    auto vec = [&]() {
        return [=](int k) {
            return fmt("c->vf[%d].f[%d]", ft, k);
        };
    };
    auto q = [&]() {
        return [=](int) {
            return Qf;
        };
    };
    auto ii = [&]() {
        return [=](int) {
            return If;
        };
    };

    if (fn < 0x3c) {
        int b = fn & 3;
        switch (fn & ~3) {
            case 0x00:
                return fmac(ADD, fd, bc(b));
            case 0x04:
                return fmac(SUB, fd, bc(b));
            case 0x08:
                return fmac(MADD, fd, bc(b));
            case 0x0c:
                return fmac(MSUB, fd, bc(b));
            case 0x10:
                return fmac(MAX, fd, bc(b));
            case 0x14:
                return fmac(MIN, fd, bc(b));
            case 0x18:
                return fmac(MUL, fd, bc(b));
        }
        switch (fn) {
            case 0x1c:
                return fmac(MUL, fd, q());
            case 0x1d:
                return fmac(MAX, fd, ii());
            case 0x1e:
                return fmac(MUL, fd, ii());
            case 0x1f:
                return fmac(MIN, fd, ii());
            case 0x20:
                return fmac(ADD, fd, q());
            case 0x21:
                return fmac(MADD, fd, q());
            case 0x22:
                return fmac(ADD, fd, ii());
            case 0x23:
                return fmac(MADD, fd, ii());
            case 0x24:
                return fmac(SUB, fd, q());
            case 0x25:
                return fmac(MSUB, fd, q());
            case 0x26:
                return fmac(SUB, fd, ii());
            case 0x27:
                return fmac(MSUB, fd, ii());
            case 0x28:
                return fmac(ADD, fd, vec());
            case 0x29:
                return fmac(MADD, fd, vec());
            case 0x2a:
                return fmac(MUL, fd, vec());
            case 0x2b:
                return fmac(MAX, fd, vec());
            case 0x2c:
                return fmac(SUB, fd, vec());
            case 0x2d:
                return fmac(MSUB, fd, vec());
            case 0x2f:
                return fmac(MIN, fd, vec());
            case 0x2e: { // VOPMSUB: fd.xyz = ACC.xyz - fs.yzx * ft.zxy
                std::string s = fmt("{ VF t = c->vf[%d]; ", fd);
                const int a1[3] = {1, 2, 0}, a2[3] = {2, 0, 1};
                for (int k = 0; k < 3; k++)
                    if (dest & (8 >> k))
                        s += fmt("t.f[%d] = fsub(c->vacc.f[%d], fmul(c->vf[%d].f[%d], c->vf[%d].f[%d])); ", k, k, fs,
                                 a1[k], ft, a2[k]);
                if (fd)
                    s += fmt("c->vf[%d] = t; ", fd);
                return s + fmt("vu_mac(c, t, %d); }", dest);
            }
            case 0x30:
            case 0x31:
            case 0x34:
            case 0x35: {   // VIADD VISUB VIAND VIOR: id=fd, is=fs, it=ft
                const char *o = fn == 0x30 ? "+" : fn == 0x31 ? "-" : fn == 0x34 ? "&" : "|";
                return fd ? fmt("c->vi[%d] = (c->vi[%d] %s c->vi[%d]) & 0xffff;", fd & 15, fs & 15, o, ft & 15) : "";
            }
            case 0x32: {
                int imm = (s32)((fd & 0x10) ? (fd | ~0x1f) : fd);
                return ft ? fmt("c->vi[%d] = (c->vi[%d] + %d) & 0xffff;", ft & 15, fs & 15, imm) : "";
            }
            case 0x38:
                return fmt("rt_vu0_callms(c, 0x%x);", ((i >> 6) & 0x7fff) * 8);
            case 0x39:
                return "rt_vu0_callms(c, c->vi[27] * 8);";
        }
        return unimpl(pc, fmt("vu.sp1.%02x", fn));
    }
    int op2 = ((i >> 4) & 0x7c) | (i & 3);
    int fsf = (i >> 21) & 3, ftf = (i >> 23) & 3;
    if (op2 < 0x10) {
        int b = op2 & 3;
        switch (op2 & ~3) {
            case 0x00:
                return fmac(ADD, -1, bc(b));
            case 0x04:
                return fmac(SUB, -1, bc(b));
            case 0x08:
                return fmac(MADD, -1, bc(b));
            case 0x0c:
                return fmac(MSUB, -1, bc(b));
        }
    }
    if (op2 >= 0x18 && op2 < 0x1c)
        return fmac(MUL, -1, bc(op2 & 3));
    auto destCopy = [&](const std::function<std::string(int)> &f) {
        if (!ft)
            return std::string();
        std::string s = fmt("{ VF t = c->vf[%d]; ", ft) + vuDestLoop(dest, f);
        return s + fmt("c->vf[%d] = t; }", ft);
    };
    switch (op2) {
        case 0x10:
        case 0x11:
        case 0x12:
        case 0x13: {   // VITOF0/4/12/15: ft = fs as float / scale
            static const int sh[4] = {0, 4, 12, 15};
            int s = sh[op2 & 3];
            return destCopy([&](int k) {
                return fmt("t.f[%d] = (float)c->vf[%d].s[%d] * (float)%.10g; ", k, fs, k, 1.0 / (1 << s));
            });
        }
        case 0x14:
        case 0x15:
        case 0x16:
        case 0x17: {   // VFTOI0/4/12/15
            static const int sh[4] = {0, 4, 12, 15};
            int s = sh[op2 & 3];
            return destCopy(
                [&](int k) { return fmt("t.s[%d] = cvt_w_s(c->vf[%d].f[%d] * %d.0f); ", k, fs, k, 1 << s); });
        }
        case 0x1c:
            return fmac(MUL, -1, q());
        case 0x1d:
            return destCopy([&](int k) { return fmt("t.f[%d] = fabsf(c->vf[%d].f[%d]); ", k, fs, k); });
        case 0x1e:
            return fmac(MUL, -1, ii());
        case 0x1f:
            return fmt("vu_clipw(c, %d, %d);", fs, ft);
        case 0x20:
            return fmac(ADD, -1, q());
        case 0x21:
            return fmac(MADD, -1, q());
        case 0x22:
            return fmac(ADD, -1, ii());
        case 0x23:
            return fmac(MADD, -1, ii());
        case 0x24:
            return fmac(SUB, -1, q());
        case 0x25:
            return fmac(MSUB, -1, q());
        case 0x26:
            return fmac(SUB, -1, ii());
        case 0x27:
            return fmac(MSUB, -1, ii());
        case 0x28:
            return fmac(ADD, -1, vec());
        case 0x29:
            return fmac(MADD, -1, vec());
        case 0x2a:
            return fmac(MUL, -1, vec());
        case 0x2c:
            return fmac(SUB, -1, vec());
        case 0x2d:
            return fmac(MSUB, -1, vec());
        case 0x2e: { // VOPMULA: ACC.xyz = fs.yzx * ft.zxy
            std::string s = "{ VF t = c->vacc; ";
            const int a1[3] = {1, 2, 0}, a2[3] = {2, 0, 1};
            for (int k = 0; k < 3; k++)
                if (dest & (8 >> k))
                    s += fmt("t.f[%d] = fmul(c->vf[%d].f[%d], c->vf[%d].f[%d]); ", k, fs, a1[k], ft, a2[k]);
            return s + fmt("c->vacc = t; vu_mac(c, t, %d); }", dest);
        }
        case 0x2f:
            return "";   // VNOP
        case 0x30:
            return destCopy([&](int k) { return fmt("t.u[%d] = c->vf[%d].u[%d]; ", k, fs, k); });
        case 0x31:
            return destCopy([&](int k) { return fmt("t.u[%d] = c->vf[%d].u[%d]; ", k, fs, (k + 1) & 3); });
        case 0x38:
            return fmt("vu_div(c, %d, %d, %d, %d);", fs, fsf, ft, ftf);
        case 0x39:
            return fmt("vu_sqrt(c, %d, %d);", ft, ftf);
        case 0x3a:
            return fmt("vu_rsqrt(c, %d, %d, %d, %d);", fs, fsf, ft, ftf);
        case 0x3b:
            return "";   // VWAITQ
        case 0x3c:
            return (ft & 15) ? fmt("c->vi[%d] = c->vf[%d].u[%d] & 0xffff;", ft & 15, fs, fsf) : ""; // VMTIR it, fs.fsf
        case 0x3d:
            return destCopy([&](int k) { return fmt("t.s[%d] = (s16)c->vi[%d]; ", k, fs & 15); }); // VMFIR ft, is
        case 0x40:
            return "{ u32 r = c->vi[20]; u32 x = (r >> 4) & 1, y = (r >> 22) & 1; r = (r << 1) ^ x ^ y; c->vi[20] = (r "
                   "& 0x7fffff) | 0x3f800000; }" +
                   destCopy([&](int k) { return fmt("t.u[%d] = c->vi[20]; ", k); }); // VRNEXT
        case 0x41:
            return destCopy([&](int k) { return fmt("t.u[%d] = c->vi[20]; ", k); }); // VRGET
        case 0x42:
            return fmt("c->vi[20] = 0x3f800000u | (c->vf[%d].u[%d] & 0x7fffffu);", fs, fsf); // VRINIT
        case 0x43:
            return fmt("c->vi[20] = 0x3f800000u | ((c->vi[20] ^ c->vf[%d].u[%d]) & 0x7fffffu);", fs, fsf); // VRXOR
    }
    return unimpl(pc, fmt("vu.sp2.%02x", op2));
}

// ------------------------------------------------------------------------------------------------ MMI
static std::string mmi(const char *name, u32 i) {
    int rd = RD(i);
    if (!rd)
        return "";
    return fmt("mmi_%s(c->r[%d], c->r[%d], c->r[%d], %d);", name, rd, RS(i), RT(i), SA(i));
}
static std::string emitMMI(u32 pc, u32 i) {
    int rs = RS(i), rt = RT(i), rd = RD(i), sa = SA(i), fn = FN(i);
    switch (fn) {
        case 0x00:
        case 0x01:
        case 0x20:
        case 0x21: { // MADD/MADDU (pipe 0/1)
            int p = fn >= 0x20 ? 1 : 0;
            bool u = fn & 1;
            std::string s = fmt("{ s64 acc = (s64)(((u64)c->hi.w[%d] << 32) | c->lo.w[%d]); ", p * 2, p * 2);
            s += u ? fmt("acc += (s64)((u64)%s * (u64)%s); ", W(rs).c_str(), W(rt).c_str())
                   : fmt("acc += (s64)%s * (s64)%s; ", SW(rs).c_str(), SW(rt).c_str());
            s += fmt("c->lo.sd[%d] = (s32)acc; c->hi.sd[%d] = (s32)(acc >> 32); ", p, p);
            if (rd)
                s += fmt("c->r[%d].sd[0] = c->lo.sd[%d]; ", rd, p);
            return s + "}";
        }
        case 0x04:
            return mmi("plzcw", i);
        case 0x10:
            return rd ? fmt("c->r[%d].d[0] = c->hi.d[1];", rd) : "";
        case 0x11:
            return fmt("c->hi.d[1] = %s;", D(rs).c_str());
        case 0x12:
            return rd ? fmt("c->r[%d].d[0] = c->lo.d[1];", rd) : "";
        case 0x13:
            return fmt("c->lo.d[1] = %s;", D(rs).c_str());
        case 0x18:
        case 0x19: {
            std::string s = fn == 0x18 ? fmt("{ s64 p = (s64)%s * (s64)%s; ", SW(rs).c_str(), SW(rt).c_str())
                                       : fmt("{ u64 p = (u64)%s * (u64)%s; ", W(rs).c_str(), W(rt).c_str());
            s += "c->lo.sd[1] = (s32)(u32)p; c->hi.sd[1] = (s32)(u32)(p >> 32); ";
            if (rd)
                s += fmt("c->r[%d].sd[0] = c->lo.sd[1]; ", rd);
            return s + "}";
        }
        case 0x1a:
            return fmt("mmi_div(c, %d, %d, 1);", rs, rt);
        case 0x1b:
            return fmt("mmi_divu(c, %d, %d, 1);", rs, rt);
        case 0x34:
            return mmi("psllh", i);
        case 0x36:
            return mmi("psrlh", i);
        case 0x37:
            return mmi("psrah", i);
        case 0x3c:
            return mmi("psllw", i);
        case 0x3e:
            return mmi("psrlw", i);
        case 0x3f:
            return mmi("psraw", i);
        case 0x30:
            return rd ? fmt("mmi_pmfhl(c, %d, %d);", rd, sa) : "";
        case 0x08: {
            static const char *t[32] = {"paddw",  "psubw",  "pcgtw",  "pmaxw", "paddh",  "psubh",  "pcgth",  "pmaxh",
                                        "paddb",  "psubb",  "pcgtb",  0,       0,        0,        0,        0,
                                        "paddsw", "psubsw", "pextlw", "ppacw", "paddsh", "psubsh", "pextlh", "ppach",
                                        "paddsb", "psubsb", "pextlb", "ppacb", 0,        0,        0,        0};
            if (t[sa])
                return mmi(t[sa], i);
            break;
        }
        case 0x28: {
            static const char *t[32] = {0,        "pabsw",  "pceqw",  "pminw", 0,        "pabsh",  "pceqh",  "pminh",
                                        0,        0,        "pceqb",  0,       0,        0,        0,        0,
                                        "padduw", "psubuw", "pextuw", 0,       "padduh", "psubuh", "pextuh", 0,
                                        "paddub", "psubub", "pextub", 0,       0,        0,        0,        0};
            if (sa == 0x1b)
                return rd ? fmt("mmi_qfsrv(c, %d, %d, %d);", rd, rs, rt) : "";
            if (t[sa])
                return mmi(t[sa], i);
            break;
        }
        case 0x09: {
            switch (sa) {
                case 0x08:
                    return rd ? fmt("c->r[%d].q = c->hi.q;", rd) : ""; // PMFHI
                case 0x09:
                    return rd ? fmt("c->r[%d].q = c->lo.q;", rd) : ""; // PMFLO
                case 0x0a:
                    return mmi("pinth", i);
                case 0x0e:
                    return mmi("pcpyld", i);
                case 0x12:
                    return mmi("pand", i);
                case 0x13:
                    return mmi("pxor", i);
                case 0x1a:
                    return mmi("pexeh", i);
                case 0x1b:
                    return mmi("prevh", i);
                case 0x1e:
                    return mmi("pexew", i);
                case 0x1f:
                    return mmi("prot3w", i);
                case 0x0c:
                    return fmt("mmi_pmultw(c, %d, %d, %d);", rd, rs, rt);
            }
            break;
        }
        case 0x29: {
            switch (sa) {
                case 0x08:
                    return fmt("c->hi.q = %s;", Q(rs).c_str()); // PMTHI
                case 0x09:
                    return fmt("c->lo.q = %s;", Q(rs).c_str()); // PMTLO
                case 0x0a:
                    return mmi("pinteh", i);
                case 0x0e:
                    return mmi("pcpyud", i);
                case 0x12:
                    return mmi("por", i);
                case 0x13:
                    return mmi("pnor", i);
                case 0x1a:
                    return mmi("pexch", i);
                case 0x1b:
                    return mmi("pcpyh", i);
                case 0x1e:
                    return mmi("pexcw", i);
                case 0x0c:
                    return fmt("mmi_pmultuw(c, %d, %d, %d);", rd, rs, rt);
            }
            break;
        }
    }
    return unimpl(pc, fmt("mmi.%02x.%02x", fn, sa));
}

// ------------------------------------------------------------------------------------------------ non-branch instructions
static std::string emitInsn(u32 pc, u32 i) {
    u32 op = i >> 26;
    int rs = RS(i), rt = RT(i), rd = RD(i), sa = SA(i), fn = FN(i);
    switch (op) {
        case 0x00:
            switch (fn) {
                case 0x00:
                    return i == 0 ? "" : set32(rd, fmt("%s << %d", W(rt).c_str(), sa));
                case 0x02:
                    return set32(rd, fmt("%s >> %d", W(rt).c_str(), sa));
                case 0x03:
                    return set32(rd, fmt("%s >> %d", SW(rt).c_str(), sa));
                case 0x04:
                    return set32(rd, fmt("%s << (%s & 31)", W(rt).c_str(), W(rs).c_str()));
                case 0x06:
                    return set32(rd, fmt("%s >> (%s & 31)", W(rt).c_str(), W(rs).c_str()));
                case 0x07:
                    return set32(rd, fmt("%s >> (%s & 31)", SW(rt).c_str(), W(rs).c_str()));
                case 0x0a:
                    return rd ? fmt("if (%s == 0) %s = %s;", D(rt).c_str(), D(rd).c_str(), D(rs).c_str()) : "";
                case 0x0b:
                    return rd ? fmt("if (%s != 0) %s = %s;", D(rt).c_str(), D(rd).c_str(), D(rs).c_str()) : "";
                case 0x0c:
                    return fmt("rt_syscall(c, 0x%08x);", pc);
                case 0x0d:
                    return fmt("rt_break(c, 0x%08x);", pc);
                case 0x0f:
                    return ""; // SYNC
                case 0x10:
                    return set64(rd, "c->hi.d[0]");
                case 0x11:
                    return fmt("c->hi.d[0] = %s;", D(rs).c_str());
                case 0x12:
                    return set64(rd, "c->lo.d[0]");
                case 0x13:
                    return fmt("c->lo.d[0] = %s;", D(rs).c_str());
                case 0x14:
                    return set64(rd, fmt("%s << (%s & 63)", D(rt).c_str(), W(rs).c_str()));
                case 0x16:
                    return set64(rd, fmt("%s >> (%s & 63)", D(rt).c_str(), W(rs).c_str()));
                case 0x17:
                    return set64(rd, fmt("%s >> (%s & 63)", SD(rt).c_str(), W(rs).c_str()));
                case 0x18:
                case 0x19: {
                    std::string s = fn == 0x18 ? fmt("{ s64 p = (s64)%s * (s64)%s; ", SW(rs).c_str(), SW(rt).c_str())
                                               : fmt("{ u64 p = (u64)%s * (u64)%s; ", W(rs).c_str(), W(rt).c_str());
                    s += "c->lo.sd[0] = (s32)(u32)p; c->hi.sd[0] = (s32)(u32)((u64)p >> 32); ";
                    if (rd)
                        s += fmt("c->r[%d].sd[0] = c->lo.sd[0]; ", rd);
                    return s + "}";
                }
                case 0x1a:
                    return fmt("mmi_div(c, %d, %d, 0);", rs, rt);
                case 0x1b:
                    return fmt("mmi_divu(c, %d, %d, 0);", rs, rt);
                case 0x20:
                case 0x21:
                    return set32(rd, fmt("%s + %s", W(rs).c_str(), W(rt).c_str()));
                case 0x22:
                case 0x23:
                    return set32(rd, fmt("%s - %s", W(rs).c_str(), W(rt).c_str()));
                case 0x24:
                    return set64(rd, D(rs) + " & " + D(rt));
                case 0x25:
                    return set64(rd, D(rs) + " | " + D(rt));
                case 0x26:
                    return set64(rd, D(rs) + " ^ " + D(rt));
                case 0x27:
                    return set64(rd, "~(" + D(rs) + " | " + D(rt) + ")");
                case 0x28:
                    return set64(rd, "c->sa");
                case 0x29:
                    return fmt("c->sa = %s & 15;", W(rs).c_str());
                case 0x2a:
                    return set64(rd, SD(rs) + " < " + SD(rt));
                case 0x2b:
                    return set64(rd, D(rs) + " < " + D(rt));
                case 0x2c:
                case 0x2d:
                    return set64(rd, D(rs) + " + " + D(rt));
                case 0x2e:
                case 0x2f:
                    return set64(rd, D(rs) + " - " + D(rt));
                case 0x30:
                case 0x31:
                case 0x32:
                case 0x33:
                case 0x34:
                case 0x36:
                    return ""; // traps: ignored
                case 0x38:
                    return set64(rd, fmt("%s << %d", D(rt).c_str(), sa));
                case 0x3a:
                    return set64(rd, fmt("%s >> %d", D(rt).c_str(), sa));
                case 0x3b:
                    return set64(rd, fmt("%s >> %d", SD(rt).c_str(), sa));
                case 0x3c:
                    return set64(rd, fmt("%s << %d", D(rt).c_str(), sa + 32));
                case 0x3e:
                    return set64(rd, fmt("%s >> %d", D(rt).c_str(), sa + 32));
                case 0x3f:
                    return set64(rd, fmt("%s >> %d", SD(rt).c_str(), sa + 32));
            }
            break;
        case 0x01:
            if (rt == 0x18)
                return fmt("c->sa = (%s ^ 0x%x) & 15;", W(rs).c_str(), UIMM(i));
            if (rt == 0x19)
                return fmt("c->sa = ((%s ^ 0x%x) & 7) * 2;", W(rs).c_str(), UIMM(i));
            if (rt >= 0x08 && rt <= 0x0e)
                return ""; // trap immediates
            break;
        case 0x08:
        case 0x09:
            return set32(rt, fmt("%s + 0x%xu", W(rs).c_str(), (u32)IMM(i)));
        case 0x0a:
            return set64(rt, fmt("%s < %dLL", SD(rs).c_str(), IMM(i)));
        case 0x0b:
            return set64(rt, fmt("%s < 0x%llxull", D(rs).c_str(), (unsigned long long)(long long)IMM(i)));
        case 0x0c:
            return set64(rt, fmt("%s & 0x%x", D(rs).c_str(), UIMM(i)));
        case 0x0d:
            return set64(rt, fmt("%s | 0x%x", D(rs).c_str(), UIMM(i)));
        case 0x0e:
            return set64(rt, fmt("%s ^ 0x%x", D(rs).c_str(), UIMM(i)));
        case 0x0f:
            return rt ? fmt("c->r[%d].sd[0] = %d;", rt, (s32)(UIMM(i) << 16)) : "";
        case 0x10: // COP0
            if (rs == 0x00)
                return rt ? fmt("c->r[%d].sd[0] = (s32)rt_cop0_read(c, %d);", rt, rd) : "";
            if (rs == 0x04)
                return fmt("rt_cop0_write(c, %d, %s);", rd, W(rt).c_str());
            if (rs == 0x10 && fn == 0x38)
                return "c->cop0[12] |= 0x10000u;"; // EI
            if (rs == 0x10 && fn == 0x39)
                return "c->cop0[12] &= ~0x10000u;"; // DI
            return unimpl(pc, fmt("cop0.%02x.%02x", rs, fn));
        case 0x11: { // COP1
            int ft = rt, fs = rd, fd = sa;
            auto F = [](int r) {
                return fmt("c->f[%d].f", r);
            };
            switch (rs) {
                case 0x00:
                    return rt ? fmt("c->r[%d].sd[0] = c->f[%d].s;", rt, fs) : "";
                case 0x02:
                    return rt ? fmt("c->r[%d].sd[0] = (s32)%s;", rt,
                                    fs == 31  ? "c->fcr31"
                                    : fs == 0 ? "0x2e00"
                                              : "0")
                              : "";
                case 0x04:
                    return fmt("c->f[%d].u = %s;", fs, W(rt).c_str());
                case 0x06:
                    return fs == 31 ? fmt("c->fcr31 = %s;", W(rt).c_str()) : "";
                case 0x10:
                    switch (fn) {
                        case 0x00:
                            return fmt("%s = fadd(%s, %s);", F(fd).c_str(), F(fs).c_str(), F(ft).c_str());
                        case 0x01:
                            return fmt("%s = fsub(%s, %s);", F(fd).c_str(), F(fs).c_str(), F(ft).c_str());
                        case 0x02:
                            return fmt("%s = fmul(%s, %s);", F(fd).c_str(), F(fs).c_str(), F(ft).c_str());
                        case 0x03:
                            return fmt("%s = fdiv(%s, %s);", F(fd).c_str(), F(fs).c_str(), F(ft).c_str());
                        case 0x04:
                            return fmt("%s = fsqrt_ps2(%s);", F(fd).c_str(), F(ft).c_str());
                        case 0x05:
                            return fmt("c->f[%d].u = c->f[%d].u & 0x7fffffffu;", fd, fs);
                        case 0x06:
                            return fmt("c->f[%d].u = c->f[%d].u;", fd, fs);
                        case 0x07:
                            return fmt("c->f[%d].u = c->f[%d].u ^ 0x80000000u;", fd, fs);
                        case 0x16:
                            return fmt("%s = fdiv(%s, fsqrt_ps2(%s));", F(fd).c_str(), F(fs).c_str(), F(ft).c_str());
                        case 0x18:
                            return fmt("c->facc.f = fadd(%s, %s);", F(fs).c_str(), F(ft).c_str());
                        case 0x19:
                            return fmt("c->facc.f = fsub(%s, %s);", F(fs).c_str(), F(ft).c_str());
                        case 0x1a:
                            return fmt("c->facc.f = fmul(%s, %s);", F(fs).c_str(), F(ft).c_str());
                        case 0x1c:
                            return fmt("%s = fadd(c->facc.f, fmul(%s, %s));", F(fd).c_str(), F(fs).c_str(),
                                       F(ft).c_str());
                        case 0x1d:
                            return fmt("%s = fsub(c->facc.f, fmul(%s, %s));", F(fd).c_str(), F(fs).c_str(),
                                       F(ft).c_str());
                        case 0x1e:
                            return fmt("c->facc.f = fadd(c->facc.f, fmul(%s, %s));", F(fs).c_str(), F(ft).c_str());
                        case 0x1f:
                            return fmt("c->facc.f = fsub(c->facc.f, fmul(%s, %s));", F(fs).c_str(), F(ft).c_str());
                        case 0x24:
                            return fmt("c->f[%d].s = cvt_w_s(%s);", fd, F(fs).c_str());
                        case 0x28:
                            return fmt("%s = fmaxf(%s, %s);", F(fd).c_str(), F(fs).c_str(), F(ft).c_str());
                        case 0x29:
                            return fmt("%s = fminf(%s, %s);", F(fd).c_str(), F(fs).c_str(), F(ft).c_str());
                        case 0x30:
                            return "c->fcr31 &= ~0x800000u;";
                        case 0x32:
                            return fmt("if (%s == %s) c->fcr31 |= 0x800000u; else c->fcr31 &= ~0x800000u;",
                                       F(fs).c_str(), F(ft).c_str());
                        case 0x34:
                            return fmt("if (%s < %s) c->fcr31 |= 0x800000u; else c->fcr31 &= ~0x800000u;",
                                       F(fs).c_str(), F(ft).c_str());
                        case 0x36:
                            return fmt("if (%s <= %s) c->fcr31 |= 0x800000u; else c->fcr31 &= ~0x800000u;",
                                       F(fs).c_str(), F(ft).c_str());
                    }
                    break;
                case 0x14:
                    if (fn == 0x20)
                        return fmt("c->f[%d].f = (float)c->f[%d].s;", fd, fs);
                    break;
            }
            return unimpl(pc, fmt("cop1.%02x.%02x", rs, fn));
        }
        case 0x12: // COP2
            if (rs & 0x10)
                return emitVU(pc, i);
            switch (rs) {
                case 0x01:
                    return rt ? fmt("c->r[%d].q = c->vf[%d].q;", rt, rd) : "";
                case 0x02:
                    return rt ? fmt("c->r[%d].sd[0] = (s32)c->vi[%d];", rt, rd) : "";
                case 0x05:
                    return rd ? fmt("c->vf[%d].q = %s;", rd, Q(rt).c_str()) : "";
                case 0x06:
                    if (rd == 0)
                        return "";
                    if (rd < 16)
                        return fmt("c->vi[%d] = %s & 0xffff;", rd, W(rt).c_str());
                    if (rd == 28)
                        return ""; // FBRST
                    return fmt("c->vi[%d] = %s;", rd, W(rt).c_str());
            }
            return unimpl(pc, fmt("cop2.%02x", rs));
        case 0x18:
        case 0x19:
            return set64(rt, fmt("%s + (u64)(s64)%d", D(rs).c_str(), IMM(i)));
        case 0x1a:
            return rt ? fmt("c->r[%d].d[0] = op_ldl(%s, %s);", rt, ADDR(i).c_str(), D(rt).c_str()) : "";
        case 0x1b:
            return rt ? fmt("c->r[%d].d[0] = op_ldr(%s, %s);", rt, ADDR(i).c_str(), D(rt).c_str()) : "";
        case 0x1c:
            return emitMMI(pc, i);
        case 0x1e:
            return rt ? fmt("c->r[%d].q = rd128(%s);", rt, ADDR(i).c_str()) : "";
        case 0x1f:
            return fmt("wr128(%s, %s);", ADDR(i).c_str(), Q(rt).c_str());
        case 0x20:
            return rt ? fmt("c->r[%d].sd[0] = (s8)rd8(%s);", rt, ADDR(i).c_str()) : "";
        case 0x21:
            return rt ? fmt("c->r[%d].sd[0] = (s16)rd16(%s);", rt, ADDR(i).c_str()) : "";
        case 0x22:
            return rt ? fmt("c->r[%d].sd[0] = (s32)op_lwl(%s, %s);", rt, ADDR(i).c_str(), W(rt).c_str()) : "";
        case 0x23:
            return rt ? fmt("c->r[%d].sd[0] = (s32)rd32(%s);", rt, ADDR(i).c_str())
                      : fmt("(void)rd32(%s);", ADDR(i).c_str());
        case 0x24:
            return rt ? fmt("c->r[%d].d[0] = rd8(%s);", rt, ADDR(i).c_str()) : "";
        case 0x25:
            return rt ? fmt("c->r[%d].d[0] = rd16(%s);", rt, ADDR(i).c_str()) : "";
        case 0x26:
            return rt ? fmt("{ u32 a = %s; u32 v = op_lwr(a, %s); if ((a & 3) == 0) c->r[%d].sd[0] = (s32)v; else "
                            "c->r[%d].w[0] = v; }",
                            ADDR(i).c_str(), W(rt).c_str(), rt, rt)
                      : "";
        case 0x27:
            return rt ? fmt("c->r[%d].d[0] = rd32(%s);", rt, ADDR(i).c_str()) : "";
        case 0x28:
            return fmt("wr8(%s, (u8)%s);", ADDR(i).c_str(), W(rt).c_str());
        case 0x29:
            return fmt("wr16(%s, (u16)%s);", ADDR(i).c_str(), W(rt).c_str());
        case 0x2a:
            return fmt("op_swl(%s, %s);", ADDR(i).c_str(), W(rt).c_str());
        case 0x2b:
            return fmt("wr32(%s, %s);", ADDR(i).c_str(), W(rt).c_str());
        case 0x2c:
            return fmt("op_sdl(%s, %s);", ADDR(i).c_str(), D(rt).c_str());
        case 0x2d:
            return fmt("op_sdr(%s, %s);", ADDR(i).c_str(), D(rt).c_str());
        case 0x2e:
            return fmt("op_swr(%s, %s);", ADDR(i).c_str(), W(rt).c_str());
        case 0x2f:
        case 0x33:
            return ""; // CACHE, PREF
        case 0x31:
            return fmt("c->f[%d].u = rd32(%s);", rt, ADDR(i).c_str());
        case 0x36:
            return rt ? fmt("c->vf[%d].q = rd128(%s);", rt, ADDR(i).c_str()) : "";
        case 0x37:
            return rt ? fmt("c->r[%d].d[0] = rd64(%s);", rt, ADDR(i).c_str()) : "";
        case 0x39:
            return fmt("wr32(%s, c->f[%d].u);", ADDR(i).c_str(), rt);
        case 0x3e:
            return fmt("wr128(%s, c->vf[%d].q);", ADDR(i).c_str(), rt);
        case 0x3f:
            return fmt("wr64(%s, %s);", ADDR(i).c_str(), D(rt).c_str());
    }
    return unimpl(pc, fmt("op.%02x.%02x.%02x", op, rs, fn));
}

// ------------------------------------------------------------------------------------------------ function emission
static std::vector<u32> g_entries; // sorted
static std::unordered_set<u32> g_entrySet;
static std::map<u32, std::string> g_addedWhy;

static u32 funcEnd(u32 entry) {
    auto it = std::upper_bound(g_entries.begin(), g_entries.end(), entry);
    u32 e = it == g_entries.end() ? g_execEnd : *it;
    return std::min(e, g_execEnd);
}
static bool isBranch(u32 pc) {
    return classify(pc, word(pc)).k != B_NONE;
}

// Is v plausibly the start of a function? (prologue, or preceded by the end of another function)
// jr ra, j, b
static bool endsFlow(u32 w) {
    return w == 0x03e00008 || (w >> 26) == 0x02 || (w & 0xffff0000u) == 0x10000000u;
}
static std::unordered_set<u32> g_caseTargets;
static bool looksLikeFuncStart(u32 v, bool strict = false) {
    if (g_caseTargets.count(v))
        return false;
    if (!inCode(v) || (v & 3))
        return false;
    u32 w0 = word(v);
    if ((w0 >> 16) == 0x27bd && (s16)(w0 & 0xffff) < 0)
        return true;
    u32 a = v - 4;
    int pad = 0;
    while (a >= g_img.base && word(a) == 0 && pad < 4) {
        a -= 4;
        pad++;
    }
    if (a < g_img.base + 4)
        return false;
    auto ends = [&](u32 w) {
        return strict ? w == 0x03e00008 : endsFlow(w);
    };
    if (ends(word(a)))
        return pad >= 1; // jr ra / j / b with a nop delay slot
    return ends(word(a - 4)); // last real insn is the delay slot
}
static std::string fname(u32 a);
// Fixpoint: every call/jump target outside its containing function becomes an entry.
static void discoverEntries() {
    for (auto &kv : g_funcs)
        g_entrySet.insert(kv.first);
    g_entrySet.insert(g_entry);
    for (auto &kv : g_overrides)
        g_entrySet.insert(kv.first);
    for (auto &kv : g_jumpTables)
        for (u32 x : kv.second)
            g_caseTargets.insert(x);
    { // code pointers stored in data
        int nCtor = 0, nLike = 0, nTable = 0;
        for (size_t k = 0; k < g_dataWords.size(); k++) {
            auto &dw = g_dataWords[k];
            u32 t = dw.val;
            // adjacent words that are code pointers close together = a switch jump table, not function pointers
            auto near = [&](size_t j) {
                return j < g_dataWords.size() && g_dataWords[j].addr == dw.addr + (j > k ? 4 : -4) &&
                       inCode(g_dataWords[j].val) &&
                       (g_dataWords[j].val > t ? g_dataWords[j].val - t : t - g_dataWords[j].val) < 0x1000;
            };
            if (dw.sec != ".ctors" && dw.sec != ".dtors" && inCode(t) && (near(k + 1) || (k > 0 && near(k - 1)))) {
                g_caseTargets.insert(t);
                nTable++;
                continue;
            }
            if (!inCode(t) || (t & 3) || g_entrySet.count(t))
                continue;
            bool ctor = dw.sec == ".ctors" || dw.sec == ".dtors";
            if (ctor || looksLikeFuncStart(t, true)) {
                g_entrySet.insert(t);
                g_addedWhy[t] = fmt("data pointer at %08x (%s)", dw.addr, dw.sec.c_str());
                (ctor ? nCtor : nLike)++;
            }
        }
        fprintf(stderr, "entries from data pointers: %d ctor/dtor, %d function-like (%d jump-table words skipped)\n",
                nCtor, nLike, nTable);
        // code pointers materialised with lui + addiu/ori (callbacks passed as arguments)
        int nCode = 0, nReject = 0;
        FILE *rej = fopen("gen/rejected_code_ptrs.txt", "w");
        u32 luiVal[32] = {0};
        bool luiOk[32] = {false};
        bool clearAfter = false;
        for (u32 pc = g_img.base; pc < g_execEnd; pc += 4) {
            u32 i = word(pc), op = i >> 26;
            if (op == 0x0f) {
                if (clearAfter) {
                    for (auto &b : luiOk)
                        b = false;
                    clearAfter = false;
                }
                luiVal[RT(i)] = UIMM(i) << 16;
                luiOk[RT(i)] = true;
                continue;
            }
            if ((op == 0x09 || op == 0x0d) && luiOk[RS(i)]) {
                u32 v = op == 0x09 ? luiVal[RS(i)] + (u32)IMM(i) : (luiVal[RS(i)] | UIMM(i));
                if (inCode(v) && !(v & 3) && !g_entrySet.count(v)) {
                    if (looksLikeFuncStart(v)) {
                        g_entrySet.insert(v);
                        g_addedWhy[v] = fmt("code pointer built at %08x", pc);
                        nCode++;
                    } else {
                        if (rej)
                            fprintf(rej, "%08x built at %08x\n", v, pc);
                        nReject++;
                    }
                }
            }
            // any other write to a tracked register invalidates it (approximation: rt/rd of common forms)
            // move
            if (op == 0x00 && (FN(i) == 0x2d || FN(i) == 0x21 || FN(i) == 0x25) && RT(i) == 0 && RD(i)) {
                luiVal[RD(i)] = luiVal[RS(i)];
                luiOk[RD(i)] = luiOk[RS(i)];
            } else if (op == 0x00)
                luiOk[RD(i)] = false;
            else if (op != 0x2b && op != 0x29 && op != 0x28 && op != 0x3f && op != 0x1f)
                luiOk[RT(i)] = false;
            if (clearAfter) {
                for (auto &b : luiOk)
                    b = false;
                clearAfter = false;
            }
            if (g_entrySet.count(pc + 4))
                clearAfter = true; // reset at function boundaries only (candidates are filtered anyway)
        }
        if (rej)
            fclose(rej);
        fprintf(stderr, "entries from code-built pointers: %d (rejected %d non-function-like)\n", nCode, nReject);
    }
    for (int round = 0; round < 20; round++) {
        g_entries.assign(g_entrySet.begin(), g_entrySet.end());
        std::sort(g_entries.begin(), g_entries.end());
        std::vector<std::pair<u32, std::string>> add;
        for (size_t k = 0; k < g_entries.size(); k++) {
            u32 s = g_entries[k], e = funcEnd(s);
            if (g_overrides.count(s))
                continue;
            for (u32 pc = s; pc < e; pc += 4) {
                BInfo b = classify(pc, word(pc));
                std::vector<u32> tg;
                if (b.k == B_COND || b.k == B_J)
                    tg.push_back(b.target);
                if (b.k == B_JR) {
                    auto it = g_jumpTables.find(pc);
                    if (it != g_jumpTables.end())
                        tg = it->second;
                }
                for (u32 t : tg) {
                    if (!inCode(t) || g_entrySet.count(t))
                        continue;
                    bool call = b.k == B_J && b.link;
                    if (call || t < s || t >= e)
                        add.push_back({t, fmt("%s from %08x (func %08x)", call ? "call" : "jump", pc, s)});
                }
            }
        }
        if (add.empty())
            break;
        for (auto &a : add)
            if (g_entrySet.insert(a.first).second)
                g_addedWhy[a.first] = a.second;
    }
    g_entries.assign(g_entrySet.begin(), g_entrySet.end());
    std::sort(g_entries.begin(), g_entries.end());
}

static std::string fname(u32 a) {
    return fmt("F_%08x", a);
}

// emit a control transfer to target t from inside function [s,e)
static std::string transfer(u32 t, u32 s, u32 e, u32 pc) {
    if (t >= s && t < e)
        return fmt("goto L_%08x;", t);
    if (g_entrySet.count(t))
        return fmt("{ %s(c); return; }", fname(t).c_str());
    return fmt("{ rt_jump_out(c, 0x%08x, 0x%08x); return; }", t, pc);
}

static std::string emitFunction(u32 s) {
    u32 e = funcEnd(s);
    std::set<u32> labels;
    bool dispatchAll = false;
    for (u32 pc = s; pc < e; pc += 4) {
        BInfo b = classify(pc, word(pc));
        if (b.k == B_COND && b.target >= s && b.target < e)
            labels.insert(b.target);
        if (b.k == B_J && !b.link && b.target >= s && b.target < e)
            labels.insert(b.target);
        if (b.k == B_JR && b.rs != 31) {
            auto it = g_jumpTables.find(pc);
            if (it != g_jumpTables.end()) {
                for (u32 t : it->second)
                    if (t >= s && t < e)
                        labels.insert(t);
            } else
                dispatchAll = true;
        }
    }
    if (dispatchAll)
        for (u32 pc = s; pc < e; pc += 4)
            labels.insert(pc);
    // delay-slot labels need stubs
    std::vector<u32> stubs;
    for (u32 pc = s; pc + 4 < e; pc += 4)
        if (isBranch(pc) && labels.count(pc + 4)) {
            stubs.push_back(pc + 4);
        }
    for (u32 st : stubs)
        if (st + 4 < e)
            labels.insert(st + 4);

    std::string o;
    auto fi = g_funcs.find(s);
    o += fmt("// %s %s%s\n", fi != g_funcs.end() ? fi->second.name.c_str() : "(added)",
             fi != g_funcs.end() ? fi->second.src.c_str() : "",
             g_addedWhy.count(s) ? (" [" + g_addedWhy[s] + "]").c_str() : "");
    o += fmt("void %s(R5900 *c) {\n  c->pc = 0x%08x;\n", fname(s).c_str(), s);
    std::set<u32> stubSet(stubs.begin(), stubs.end());
    for (u32 pc = s; pc < e;) {
        u32 i = word(pc);
        if (labels.count(pc) && !stubSet.count(pc))
            o += fmt("L_%08x:;\n", pc);
        BInfo b = classify(pc, i);
        if (b.k == B_NONE) {
            std::string x = emitInsn(pc, i);
            if (!x.empty())
                o += "  " + x + "\n";
            pc += 4;
            continue;
        }
        u32 ds = pc + 4;
        std::string delay = ds < g_img.end ? emitInsn(ds, word(ds)) : "";
        if (ds < g_img.end && isBranch(ds))
            delay = unimpl(ds, "branch-in-delay-slot");
        u32 link = pc + 8;
        switch (b.k) {
            case B_COND:
                if (b.likely) {
                    o += fmt("  if (%s) {%s %s %s }\n", b.cond.c_str(),
                             b.link ? fmt(" c->r[31].d[0] = 0x%x;", link).c_str() : "", delay.c_str(),
                             b.link ? fmt("%s(c);", fname(b.target).c_str()).c_str()
                                    : transfer(b.target, s, e, pc).c_str());
                } else {
                    o +=
                        fmt("  { bool t = %s;%s %s if (t) %s }\n", b.cond.c_str(),
                            b.link ? fmt(" c->r[31].d[0] = 0x%x;", link).c_str() : "", delay.c_str(),
                            b.link ? (g_entrySet.count(b.target) ? fmt("%s(c);", fname(b.target).c_str())
                                                                 : fmt("rt_jump_out(c, 0x%08x, 0x%08x);", b.target, pc))
                                         .c_str()
                                   : transfer(b.target, s, e, pc).c_str());
                }
                break;
            case B_J:
                if (b.link) {
                    o += fmt("  c->r[31].d[0] = 0x%x; %s ", link, delay.c_str());
                    if (g_entrySet.count(b.target))
                        o += fmt("%s(c);\n", fname(b.target).c_str());
                    else
                        o += fmt("rt_call_indirect(c, 0x%08x, 0x%08x);\n", b.target, pc);
                } else {
                    o += fmt("  %s %s\n", delay.c_str(), transfer(b.target, s, e, pc).c_str());
                }
                break;
            case B_JR:
                if (b.rs == 31) {
                    o += fmt("  %s return;\n", delay.c_str());
                    break;
                }
                {
                    o += fmt("  { u32 t = c->r[%d].w[0]; %s switch (t) {", b.rs, delay.c_str());
                    auto it = g_jumpTables.find(pc);
                    std::set<u32> cases;
                    if (it != g_jumpTables.end())
                        for (u32 t : it->second) {
                            if (t >= s && t < e)
                                cases.insert(t);
                        }
                    else
                        cases = labels;
                    for (u32 t : cases)
                        o += fmt(" case 0x%08x: goto L_%08x;", t, t);
                    o += fmt(" default: rt_call_indirect(c, t, 0x%08x); return; } }\n", pc);
                }
                break;
            case B_JALR:
                o += fmt("  { u32 t = c->r[%d].w[0];%s %s rt_call_indirect(c, t, 0x%08x); }\n", b.rs,
                         b.rd ? fmt(" c->r[%d].d[0] = 0x%x;", b.rd, link).c_str() : "", delay.c_str(), pc);
                break;
            default:
                break;
        }
        pc += 8;
    }
    // falling off the end
    if (e < g_execEnd && g_entrySet.count(e))
        o += fmt("  %s(c); return;\n", fname(e).c_str());
    else
        o += fmt("  rt_jump_out(c, 0x%08x, 0x%08x); return;\n", e, e - 4);
    for (u32 st : stubs) {
        o += fmt("L_%08x:;\n  %s\n  %s\n", st, emitInsn(st, word(st)).c_str(), transfer(st + 4, s, e, st).c_str());
    }
    o += "}\n\n";
    return o;
}

// Recover jump tables from the code pattern  sltiu rT,rI,N ... lui rB,hi ... lw rX,lo(rB) ... jr rX
// and merge them with Ghidra's (which can be incomplete).
static void recoverJumpTables() {
    int tables = 0, added = 0;
    for (u32 pc = g_img.base; pc + 4 < g_execEnd; pc += 4) {
        u32 w = word(pc);
        if ((w & 0xfc1fffffu) != 0x00000008u || RS(w) == 31)
            continue; // jr rs
        u32 r = RS(w);
        bool haveLw = false, haveLui = false;
        u32 lwReg = 0, hi = 0, bound = 0;
        s32 lo = 0;
        for (int k = 1; k <= 16 && pc >= g_img.base + 4u * k; k++) {
            u32 i = word(pc - 4 * k), op = i >> 26;
            if (!haveLw && op == 0x23 && RT(i) == r) {
                haveLw = true;
                lwReg = RS(i);
                lo = IMM(i);
                continue;
            }
            if (haveLw && !haveLui && op == 0x0f && RT(i) == lwReg) {
                haveLui = true;
                hi = UIMM(i) << 16;
            }
            if (!bound && op == 0x0b)
                bound = UIMM(i);
            if (haveLui && bound)
                break;
        }
        if (!haveLw || !haveLui || bound == 0 || bound > 1024)
            continue;
        u32 tbl = hi + (u32)lo;
        static std::unordered_map<u32, u32> dw;
        if (dw.empty())
            for (auto &d : g_dataWords)
                dw[d.addr] = d.val;
        std::vector<u32> t;
        bool ok = true;
        for (u32 n = 0; n < bound; n++) {
            auto it = dw.find(tbl + n * 4);
            if (it == dw.end() || !inCode(it->second) || (it->second & 3)) {
                ok = false;
                break;
            }
            t.push_back(it->second);
        }
        if (!ok)
            continue;
        auto &dst = g_jumpTables[pc];
        std::set<u32> have(dst.begin(), dst.end());
        int before = (int)dst.size();
        for (u32 x : t)
            if (!have.count(x)) {
                dst.push_back(x);
                have.insert(x);
                added++;
            }
        if ((int)dst.size() != before)
            tables++;
    }
    fprintf(stderr, "jump tables recovered from code: %d tables gained %d targets\n", tables, added);
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "usage: recomp <elf> <infoDir> <overrides.txt> <outDir> [nFiles]\n");
        return 1;
    }
    try {
        loadElf(argv[1]);
        loadInfo(argv[2], argv[3]);
        std::string out = argv[4];
        int nFiles = argc > 5 ? atoi(argv[5]) : 64;
        recoverJumpTables();
        discoverEntries();
        fprintf(stderr, "functions: %zu from Ghidra, %zu total entries, %zu added by control-flow\n", g_funcs.size(),
                g_entries.size(), g_addedWhy.size());
        {
            FILE *f = fopen((out + "/added_entries.txt").c_str(), "w");
            for (auto &kv : g_addedWhy)
                fprintf(f, "%08x %s\n", kv.first, kv.second.c_str());
            fclose(f);
        }
        // declarations
        {
            FILE *f = fopen((out + "/funcs.h").c_str(), "w");
            fprintf(f, "#pragma once\n#include \"ps2rt.h\"\n#include \"mmi.h\"\n");
            for (u32 a : g_entries)
                fprintf(f, "void %s(R5900 *c);\n", fname(a).c_str());
            fclose(f);
        }
        // bodies, balanced by size
        std::vector<std::string> files(nFiles);
        size_t total = 0;
        std::vector<std::pair<u32, std::string>> bodies;
        for (u32 a : g_entries) {
            if (g_overrides.count(a))
                continue;
            bodies.push_back({a, emitFunction(a)});
            if (g_wraps.count(a)) {
                auto &b = bodies.back().second;
                std::string h = "void " + fname(a) + "(";
                size_t k = b.find(h);
                if (k != std::string::npos)
                    b.replace(k, h.size(), fmt("void O_%08x(", a));
            }
            total += bodies.back().second.size();
        }
        size_t per = total / nFiles + 1, cur = 0;
        int fi = 0;
        for (auto &b : bodies) {
            files[fi] += b.second;
            cur += b.second.size();
            if (cur >= per && fi < nFiles - 1) {
                fi++;
                cur = 0;
            }
        }
        for (int k = 0; k < nFiles; k++) {
            FILE *f = fopen((out + fmt("/f_%03d.cpp", k)).c_str(), "w");
            fprintf(f, "#include \"funcs.h\"\n\n%s", files[k].c_str());
            fclose(f);
        }
        // function table
        {
            FILE *f = fopen((out + "/functable.cpp").c_str(), "w");
            fprintf(f, "#include \"funcs.h\"\nstruct FnEntry { u32 addr; GuestFn fn; };\nextern const FnEntry "
                       "g_fntab[] = {\n");
            for (u32 a : g_entries)
                fprintf(f, "  {0x%08x, %s},\n", a, fname(a).c_str());
            fprintf(f, "};\nextern const int g_fntab_n = %zu;\nextern const u32 g_elf_entry = 0x%08x;\n",
                    g_entries.size(), g_entry);
            fclose(f);
        }
        fprintf(stderr, "emitted %zu functions (%zu overridden), %.1f MB of C++ in %d files\n", bodies.size(),
                g_overrides.size(), total / 1048576.0, nFiles);
        if (!g_unimpl.empty()) {
            fprintf(stderr, "unimplemented encodings (static occurrences):\n");
            for (auto &kv : g_unimpl)
                fprintf(stderr, "  %-28s %d\n", kv.first.c_str(), kv.second);
        }
    } catch (std::exception &ex) {
        fprintf(stderr, "error: %s\n", ex.what());
        return 1;
    }
    return 0;
}
