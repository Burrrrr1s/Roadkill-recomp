// Texture folder beside the exe (docs/14): made on every start if missing, and filled once from the disc image:
//   textures\README.txt              how to make replacements
//   textures\extracted\solid         every game texture without transparency, and the loading screens (screen_*), as PNG
//   textures\extracted\see-through   textures with transparency
//   textures\replacements            the player's pictures, same name as in extracted (texpack.cpp loads them)
//   textures\index.txt               hash of the decoded pixels -> name (texpack.cpp matches the game's textures with it)
// The same decoding, names and hashes as the former tools\export_textures.ps1: .TEX from PS2ART.POD, 1tex chunks of the level
// packages in PS2PKG.POD (byte-identical to .TEX files), loading-screen TIFs from DATA.POD ART\ (cut by the game into 256x256 tiles).
// Runs on a low-priority thread; index.txt is written last, so an interrupted run starts again next time.
#include "rt.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincodec.h>
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
namespace fs = std::filesystem;

std::string window_exe_dir();
static std::atomic<bool> g_busy{false};
bool texextract_busy() {
    return g_busy;
}

static u32 U(const std::vector<u8> &b, size_t p) {
    u32 v = 0;
    if (p + 4 <= b.size())
        memcpy(&v, &b[p], 4);
    return v;
}
static bool readBytes(u64 off, u32 len, std::vector<u8> &out) { // any byte range of the disc image
    u32 first = (u32)(off / 2048), last = (u32)((off + len + 2047) / 2048);
    std::vector<u8> s((size_t)(last - first) * 2048);
    if (len && !iso_read(first, last - first, s.data()))
        return false;
    out.assign(s.begin() + (off % 2048), s.begin() + (off % 2048) + len);
    return true;
}

// ------------------------------------------------------------------ POD3 archive (docs/04)
struct PodEntry {
    std::string name;
    u32 size, offset;
};
static bool podList(const char *file, u64 &base, std::vector<PodEntry> &out) {
    u32 lsn, size;
    if (!iso_find(file, lsn, size))
        return false;
    base = (u64)lsn * 2048;
    std::vector<u8> h;
    if (!readBytes(base, 0x120, h) || memcmp(h.data(), "POD3", 4))
        return false;
    u32 n = U(h, 0x58), idx = U(h, 0x108), names = U(h, 0x110);
    std::vector<u8> d;
    if (!readBytes(base + idx, n * 20 + names, d))
        return false;
    for (u32 k = 0; k < n; k++) {
        u32 no = U(d, k * 20);
        PodEntry e;
        e.size = U(d, k * 20 + 4);
        e.offset = U(d, k * 20 + 8);
        for (size_t p = n * 20 + no; p < d.size() && d[p]; p++)
            e.name += (char)d[p];
        out.push_back(e);
    }
    return true;
}
static std::string lower(std::string s) {
    for (auto &c : s)
        c = (char)tolower((unsigned char)c);
    return s;
}
static std::vector<std::string> parts(const std::string &p) {
    std::vector<std::string> v;
    std::string cur;
    for (char c : p) {
        if (c == '\\' || c == '/') {
            if (!cur.empty() && cur != ".")
                v.push_back(cur);
            cur.clear();
        } else
            cur += c;
    }
    if (!cur.empty())
        v.push_back(cur);
    return v;
}
// the order of a recursive directory listing: a folder's files first, then its subfolders, each by name
static bool listOrder(const std::string &a, const std::string &b) {
    auto pa = parts(a), pb = parts(b);
    for (size_t i = 0; i < pa.size() && i < pb.size(); i++) {
        bool fa = i + 1 == pa.size(), fb = i + 1 == pb.size();
        if (fa != fb)
            return fa;
        std::string la = lower(pa[i]), lb = lower(pb[i]);
        if (la != lb)
            return la < lb;
    }
    return pa.size() < pb.size();
}

// ------------------------------------------------------------------ .TEX decoding (swizzle tables: Play!, BSD-2)
static const int BS32[] = {0, 1, 4,  5,  16, 17, 20, 21, 2,  3,  6,  7,  18, 19, 22, 23,
                           8, 9, 12, 13, 24, 25, 28, 29, 10, 11, 14, 15, 26, 27, 30, 31},
                 CS32[] = {0, 1, 4, 5, 8, 9, 12, 13, 2, 3, 6, 7, 10, 11, 14, 15};
static const int BS4[] = {0,  2,  8,  10, 1,  3,  9,  11, 4,  6,  12, 14, 5,  7,  13, 15,
                          16, 18, 24, 26, 17, 19, 25, 27, 20, 22, 28, 30, 21, 23, 29, 31};
static const int CW[] = {0, 1, 4,  5,  8, 9, 12, 13, 2,  3,  6,  7,  10, 11, 14, 15,
                         8, 9, 12, 13, 0, 1, 4,  5,  10, 11, 14, 15, 2,  3,  6,  7};
static void upload32(const std::vector<u8> &b, size_t p, int w2, int h2, int pages,
                     std::vector<u8> &v) { // as a PSMCT32 upload
    for (int y = 0; y < h2; y++)
        for (int x = 0; x < w2; x++) {
            size_t a = (size_t)(x / 64 + y / 32 * pages) * 8192 + BS32[(y % 32) / 8 * 8 + (x % 64) / 8] * 256 +
                       (y % 8) / 2 * 64 + 4 * CS32[(y % 2) * 8 + x % 8];
            size_t s = p + ((size_t)y * w2 + x) * 4;
            if (a + 4 <= v.size() && s + 4 <= b.size())
                memcpy(&v[a], &b[s], 4);
        }
}
static std::vector<u8> unswizzle4(const std::vector<u8> &b, size_t p, int w, int h) {
    int pages = std::max(1, w / 128);
    std::vector<u8> v((size_t)pages * std::max(1, (h + 127) / 128) * 8192);
    upload32(b, p, w / 2, h / 4, pages, v);
    std::vector<u8> o((size_t)w * h / 2);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int yy = y % 128, xx = x % 128, wx = xx % 32, wy = yy % 16, col = wy / 4;
            wy %= 4;
            int nib = ((wx & 0x18) + ((wy & 2) << 1)) / 4, sub = ((wy & 2) >> 1) ^ (col & 1);
            size_t a = ((size_t)(x / 128 + y / 128 * pages) * 8192 + col * 64 + BS4[yy / 16 * 4 + xx / 32] * 256 +
                        CW[sub * 16 + (wy & 1) * 8 + (wx & 7)] * 4) *
                           2 +
                       nib;
            int n = a / 2 < v.size() ? (v[a / 2] >> ((a & 1) * 4)) & 15 : 0;
            size_t k = (size_t)y * w + x;
            o[k / 2] |= (u8)(n << ((k & 1) * 4));
        }
    return o;
}
static std::vector<u8> unswizzle8(const std::vector<u8> &b, size_t p, int w, int h) {
    int pages = std::max(1, w / 128);
    std::vector<u8> v((size_t)pages * std::max(1, (h + 63) / 64) * 8192);
    upload32(b, p, w / 2, h / 2, pages, v);
    std::vector<u8> o((size_t)w * h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int yy = y % 64, xx = x % 128, wx = xx % 16, wy = yy % 16, col = wy / 4;
            wy %= 4;
            int tb = ((wy & 2) >> 1) ^ ((yy / 4) & 1), by = ((wx & 8) >> 2) + ((wy & 2) >> 1);
            size_t a = (size_t)(x / 128 + y / 64 * pages) * 8192 + BS32[yy / 16 * 8 + xx / 16] * 256 + col * 64 +
                       CW[tb * 16 + (wy & 1) * 8 + (wx & 7)] * 4 + by;
            o[(size_t)y * w + x] = a < v.size() ? v[a] : 0;
        }
    return o;
}
static bool decodeTex(std::vector<u8> b, std::vector<u32> &o, int &w, int &h) {
    if (b.size() < 0x40)
        return false;
    w = (int)U(b, 8);
    h = (int)U(b, 12);
    u32 fmt = U(b, 4);
    if (U(b, 0) != 3 || (fmt != 6 && fmt != 9 && fmt != 10) || w <= 0 || h <= 0 || w > 4096 || h > 4096)
        return false;
    int n = fmt == 10 ? 16 : 256;
    size_t pal = 0x3c, p = pal + n * 4;
    p = 0x28 + ((p - 0x28 + 15) & ~(size_t)15);
    if (U(b, 0x28) != 0x50000001u + (u32)n / 4 || (U(b, p) >> 24) != 0x50)
        return false;
    p += 20;
    size_t need = fmt == 10 ? (size_t)w * h / 2 : (size_t)w * h;
    if (p + need > b.size())
        return false;
    if (fmt == 6) {
        auto u8s = unswizzle8(b, p, w, h);
        memcpy(&b[p], u8s.data(), u8s.size());
    }
    std::vector<u8> px4;
    if (fmt == 10)
        px4 = unswizzle4(b, p, w, h);
    o.resize((size_t)w * h);
    for (size_t i = 0; i < o.size(); i++) {
        int x = fmt == 10 ? (px4[i / 2] >> ((i & 1) * 4)) & 15 : b[p + i];
        if (fmt != 10)
            x = (x & 0xe7) | ((x & 8) << 1) | ((x & 0x10) >> 1);
        o[i] = U(b, pal + x * 4);
    }
    return true;
}
static u64 hashPixels(const std::vector<u32> &o, int w, int h) { // the same as texpack.cpp
    u64 r = (u64)w << 32 | (u32)h;
    for (u32 v : o) {
        r = (r ^ v) * 0x100000001b3ull;
        r ^= r >> 32;
    }
    return r;
}
static std::string fileName(std::string n) {
    n = lower(n);
    for (const char *ext : {".tif", ".tex", ".tga"})
        for (size_t k; (k = n.find(ext)) != std::string::npos;)
            n.erase(k, 4);
    for (auto &c : n)
        if (strchr("<>:\"/\\|?*", c) || (unsigned char)c < 32)
            c = '_';
    return n;
}

// ------------------------------------------------------------------ PNG through WIC
static bool savePng(IWICImagingFactory *f, const fs::path &path, const std::vector<u32> &bgra, int w, int h,
                    bool alpha) {
    IWICStream *s = nullptr;
    IWICBitmapEncoder *e = nullptr;
    IWICBitmapFrameEncode *fr = nullptr;
    bool ok = false;
    std::vector<u8> rgb;
    const u8 *src = (const u8 *)bgra.data();
    UINT stride = w * 4;
    if (!alpha) {
        rgb.resize((size_t)w * h * 3);
        for (size_t i = 0; i < bgra.size(); i++)
            memcpy(&rgb[i * 3], &bgra[i], 3);
        src = rgb.data();
        stride = w * 3;
    }
    WICPixelFormatGUID pf = alpha ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR;
    if (SUCCEEDED(f->CreateStream(&s)) && SUCCEEDED(s->InitializeFromFilename(path.wstring().c_str(), GENERIC_WRITE)) &&
        SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &e)) &&
        SUCCEEDED(e->Initialize(s, WICBitmapEncoderNoCache)) && SUCCEEDED(e->CreateNewFrame(&fr, nullptr)) &&
        SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->SetSize(w, h)) && SUCCEEDED(fr->SetPixelFormat(&pf)) &&
        IsEqualGUID(pf, alpha ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR) &&
        SUCCEEDED(fr->WritePixels(h, stride, stride * h, (BYTE *)src)) && SUCCEEDED(fr->Commit()) &&
        SUCCEEDED(e->Commit()))
        ok = true;
    if (fr)
        fr->Release();
    if (e)
        e->Release();
    if (s)
        s->Release();
    return ok;
}
static bool loadPicture(IWICImagingFactory *f, std::vector<u8> &data, std::vector<u32> &bgra, int &w, int &h) {
    IWICStream *s = nullptr;
    IWICBitmapDecoder *d = nullptr;
    IWICBitmapFrameDecode *fr = nullptr;
    IWICFormatConverter *cv = nullptr;
    bool ok = false;
    UINT W = 0, H = 0;
    if (SUCCEEDED(f->CreateStream(&s)) && SUCCEEDED(s->InitializeFromMemory(data.data(), (DWORD)data.size())) &&
        SUCCEEDED(f->CreateDecoderFromStream(s, nullptr, WICDecodeMetadataCacheOnDemand, &d)) &&
        SUCCEEDED(d->GetFrame(0, &fr)) && SUCCEEDED(fr->GetSize(&W, &H)) && SUCCEEDED(f->CreateFormatConverter(&cv)) &&
        SUCCEEDED(cv->Initialize(fr, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                 WICBitmapPaletteTypeCustom))) {
        bgra.resize((size_t)W * H);
        w = (int)W;
        h = (int)H;
        ok = SUCCEEDED(cv->CopyPixels(nullptr, W * 4, W * H * 4, (BYTE *)bgra.data()));
    }
    if (cv)
        cv->Release();
    if (fr)
        fr->Release();
    if (d)
        d->Release();
    if (s)
        s->Release();
    return ok;
}

static const char *README =
    "ROADKILL RECOMP - TEXTURES\r\n\r\n"
    "extracted\\solid         the game's textures with no transparency, and the loading screens (screen_*)\r\n"
    "extracted\\see-through   textures with transparency (glass, fences, smoke, fonts, icons)\r\n"
    "replacements            put your finished pictures here\r\n"
    "index.txt               tells the game which picture is which: do not edit\r\n\r\n"
    "The game fills \"extracted\" from your disc image the first time it starts (it takes a minute, in the "
    "background).\r\n"
    "To extract again, delete index.txt and start the game.\r\n\r\n"
    "HOW TO\r\n"
    "1. Upscale or repaint the pictures in \"extracted\". Leave the originals where they are.\r\n"
    "2. Save the results in \"replacements\" under the SAME NAME (brick1.png stays brick1.png). Subfolders are "
    "fine.\r\n"
    "   PNG, JPG, TIF and BMP all work. You do not need to do them all.\r\n"
    "3. Start the game. To go back, take a file out of \"replacements\" and restart.\r\n\r\n"
    "TIPS\r\n"
    "- 4x is a good place to start. Largest accepted size: 8192 x 8192.\r\n"
    "- Keep the picture's shape (square stays square).\r\n"
    "- If your upscaler adds something to the name, such as _4x, remove it or the game will not find the file.\r\n"
    "- If your upscaler loses transparency, the game uses the original's, which is softer.\r\n"
    "- Many pictures repeat across walls and roads: if your upscaler has a \"seamless\" or \"tile\" option, use "
    "it.\r\n";

static void extractAll(fs::path root) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    IWICImagingFactory *f = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) {
        rt_log("[tex] extract: no WIC\n");
        g_busy = false;
        return;
    }
    const auto t0 = GetTickCount64();
    fs::path solid = root / "extracted" / "solid", see = root / "extracted" / "see-through";
    std::error_code ec;
    fs::create_directories(solid, ec);
    fs::create_directories(see, ec);
    // the texture files, in the order the tool listed them (names that repeat get -2, -3 in that order)
    struct Src {
        std::string name;
        u64 off;
        u32 size;
    };
    std::vector<Src> files;
    u64 base;
    std::vector<PodEntry> art, pkgs, data;
    if (podList("PS2ART.POD", base, art)) {
        std::vector<PodEntry> tex;
        for (auto &e : art)
            if (lower(e.name).size() > 4 && lower(e.name).substr(lower(e.name).size() - 4) == ".tex")
                tex.push_back(e);
        std::sort(tex.begin(), tex.end(),
                  [](const PodEntry &a, const PodEntry &b) { return listOrder(a.name, b.name); });
        for (auto &e : tex)
            files.push_back({parts(e.name).back(), base + e.offset, e.size});
    }
    if (podList("PS2PKG.POD", base, pkgs)) {
        std::sort(pkgs.begin(), pkgs.end(), [](const PodEntry &a, const PodEntry &b) {
            return lower(parts(a.name).back()) < lower(parts(b.name).back());
        });
        for (auto &p : pkgs) {
            std::vector<u8> b;
            if (!readBytes(base + p.offset, p.size, b))
                continue;
            for (size_t o = 0; o + 0x4c <= b.size();) {
                if (U(b, o) != 0x596f6461)
                    break;
                u32 tag = U(b, o + 4), size = U(b, o + 8);
                if (tag == 0x4e6f4d6f)
                    break; // 'NoMo'
                std::string name;
                for (size_t k = o + 12; k < o + 0x4c && b[k]; k++)
                    name += (char)b[k];
                if (tag == 0x31746578)
                    files.push_back({name, base + p.offset + o + 0x4c, size}); // '1tex'
                o += 0x4c + (size_t)size;
            }
        }
    }
    std::unordered_map<u64, std::string> byHash;
    std::unordered_set<std::string> names;
    std::vector<std::string> idx;
    int bad = 0, solidN = 0, seeN = 0;
    for (auto &s : files) {
        std::vector<u8> b;
        std::vector<u32> o;
        int w, h;
        if (!readBytes(s.off, s.size, b) || !decodeTex(b, o, w, h)) {
            bad++;
            continue;
        }
        u64 hv = hashPixels(o, w, h);
        if (byHash.count(hv))
            continue;
        std::string nm = fileName(s.name), u = nm;
        for (int k = 2; !names.insert(lower(u)).second; k++)
            u = nm + "-" + std::to_string(k);
        byHash[hv] = u;
        bool alpha = false;
        std::vector<u32> px(o.size());
        for (size_t i = 0; i < o.size(); i++) {
            u32 v = o[i], a = v >> 24;
            if (a < 128)
                alpha = true;
            u32 A = std::min(255u, (a * 255 + 64) / 128);
            px[i] = A << 24 | (v & 255) << 16 | (v & 0xff00) | (v >> 16 & 255);
        }
        (alpha ? seeN : solidN)++;
        savePng(f, (alpha ? see : solid) / (u + ".png"), px, w, h, alpha);
        char line[300];
        snprintf(line, sizeof line, "%016llx\t%s\t%dx%d", (unsigned long long)hv, u.c_str(), w, h);
        idx.push_back(line);
    }
    // loading screens: DATA.POD ART\*.TIF, cut by the game into 256x256 tiles (alpha 0x7f)
    int screens = 0;
    if (podList("DATA.POD", base, data))
        for (auto &e : data) {
            auto pp = parts(e.name);
            std::string ln = lower(e.name);
            if (pp.size() != 2 || lower(pp[0]) != "art" || ln.size() < 4 || ln.substr(ln.size() - 4) != ".tif")
                continue;
            std::vector<u8> b;
            std::vector<u32> im;
            int W, H;
            if (!readBytes(base + e.offset, e.size, b) || !loadPicture(f, b, im, W, H) || W < 256 || H < 256)
                continue;
            std::string u = "screen_" + lower(pp[1].substr(0, pp[1].size() - 4));
            for (auto &v : im)
                v |= 0xff000000u;
            savePng(f, solid / (u + ".png"), im, W, H, false);
            for (int ty = 0; ty < H; ty += 256)
                for (int tx = 0; tx < W; tx += 256) {
                    std::vector<u32> o(65536);
                    for (int y = 0; y < 256; y++)
                        for (int x = 0; x < 256; x++) {
                            u32 c = im[(size_t)std::min(H - 1, ty + y) * W +
                                       std::min(W - 1, tx + x)]; // BGRA -> R | G<<8 | B<<16 | 0x7f<<24
                            o[y * 256 + x] = (c >> 16 & 255) | (c & 0xff00) | (c & 255) << 16 | 0x7fu << 24;
                        }
                    char line[300];
                    snprintf(line, sizeof line, "%016llx\t%s\t%dx%d\t%d\t%d\t256\t256",
                             (unsigned long long)hashPixels(o, 256, 256), u.c_str(), W, H, tx, ty);
                    idx.push_back(line);
                }
            screens++;
        }
    if (FILE *fi = _wfopen((root / "index.txt.tmp").wstring().c_str(), L"w")) {
        for (auto &l : idx)
            fprintf(fi, "%s\n", l.c_str());
        fclose(fi);
        fs::rename(root / "index.txt.tmp", root / "index.txt", ec);
    }
    rt_log("[tex] extracted %d textures (%d solid, %d see-through) and %d loading screens in %.1f s, %d unreadable\n",
           solidN + seeN, solidN, seeN, screens, (GetTickCount64() - t0) / 1000.0, bad);
    f->Release();
    CoUninitialize();
    g_busy = false;
}

fs::path texture_root() {
    if (const char *e = getenv("RK_TEXTURES"))
        return fs::path(e);
    return fs::path(window_exe_dir()) / "textures";
}
// main.cpp, once the disc image is open: the folders and README always, the extraction when index.txt is missing.
// Scripted tests skip the extraction unless RK_TEXEXTRACT is set.
void texextract_start() {
    fs::path root = texture_root();
    std::error_code ec;
    fs::create_directories(root / "replacements", ec);
    fs::create_directories(root / "extracted", ec);
    if (!fs::exists(root / "README.txt"))
        if (FILE *f = _wfopen((root / "README.txt").wstring().c_str(), L"wb")) {
            fputs(README, f);
            fclose(f);
        }
    if (fs::exists(root / "index.txt"))
        return;
    if (getenv("RK_INPUT") && !getenv("RK_TEXEXTRACT"))
        return;
    g_busy = true;
    std::thread(extractAll, root).detach();
}
