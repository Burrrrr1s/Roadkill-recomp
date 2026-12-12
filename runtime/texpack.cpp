// Replacement textures.  textures/index.txt maps a hash of a texture's pixels to its name; a PNG of that name anywhere under
// textures/replacements (or the older name textures/upscaled) is decoded on a background thread (Windows' own decoder) and swapped in when ready.
// RK_TEXTURES=<folder> overrides the location, RK_TEXDUMP=1 writes textures the index does not know to textures/unknown as TGA.
#include "rt.h"
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <wincodec.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "texpack.h"
namespace fs = std::filesystem;

// w > 0: a tile cut from a W x H picture
struct Entry {
    std::string name;
    int W = 0, H = 0, x = 0, y = 0, w = 0, h = 0;
};
struct Job {
    u64 key;
    std::wstring path;
    std::vector<u32> px;
    int w, h;
    Entry e;
};
static std::unordered_map<u64, Entry> g_index;
static std::unordered_map<std::string, std::wstring> g_files;
static std::deque<Job> g_jobs;
static std::vector<TexDone> g_done;
static std::mutex g_mx;
static std::condition_variable g_cv, g_doneCv;
static ID3D11Device *g_dev;
static bool g_dump;
static fs::path g_root;
static u64 g_known, g_unknown;

static std::string lower(std::string s) {
    for (char &c : s)
        c = (char)tolower((unsigned char)c);
    return s;
}
static u64 hashPixels(const u32 *p, int w, int h) { // same as tools/export_textures.ps1
    u64 r = (u64)w << 32 | (u32)h;
    for (size_t k = 0; k < (size_t)w * h; k++) {
        r = (r ^ p[k]) * 0x100000001b3ull;
        r ^= r >> 32;
    }
    return r;
}
template <class T> struct Com {
    T *p = nullptr;
    ~Com() {
        if (p)
            p->Release();
    }
    T **operator&() {
        return &p;
    }
    T *operator->() {
        return p;
    }
};
// decode to RGBA; alpha = does the file carry an alpha channel with anything in it?
static bool decode(IWICImagingFactory *fac, const std::wstring &path, std::vector<u32> &out, UINT &w, UINT &h,
                   bool &alpha) {
    Com<IWICBitmapDecoder> dec;
    Com<IWICBitmapFrameDecode> fr;
    Com<IWICFormatConverter> cv;
    if (FAILED(fac->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
                                              &dec)) ||
        FAILED(dec->GetFrame(0, &fr)) || FAILED(fr->GetSize(&w, &h)) || !w || !h || w > 8192 || h > 8192 ||
        FAILED(fac->CreateFormatConverter(&cv)) ||
        FAILED(cv->Initialize(fr.p, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0,
                              WICBitmapPaletteTypeCustom)))
        return false;
    out.resize((size_t)w * h);
    if (FAILED(cv->CopyPixels(nullptr, w * 4, w * h * 4, (BYTE *)out.data())))
        return false;
    alpha = false;
    for (u32 v : out)
        if (v >> 24 != 255) {
            alpha = true;
            break;
        }
    return true;
}
static ID3D11Texture2D *upload(std::vector<u32> &px, UINT w, UINT h, u32 &bytes) {
    std::vector<std::vector<u32>> mips;
    mips.push_back(std::move(px));
    for (UINT mw = w, mh = h; mw > 1 || mh > 1;) {
        UINT nw = std::max(1u, mw / 2), nh = std::max(1u, mh / 2);
        const auto &s = mips.back();
        std::vector<u32> d((size_t)nw * nh);
        for (UINT y = 0; y < nh; y++)
            for (UINT x = 0; x < nw; x++) {
                UINT x0 = std::min(x * 2, mw - 1), x1 = std::min(x * 2 + 1, mw - 1), y0 = std::min(y * 2, mh - 1),
                     y1 = std::min(y * 2 + 1, mh - 1);
                u32 a = s[y0 * mw + x0], b = s[y0 * mw + x1], c = s[y1 * mw + x0], e = s[y1 * mw + x1], v = 0;
                for (int k = 0; k < 32; k += 8)
                    v |= (((a >> k & 255) + (b >> k & 255) + (c >> k & 255) + (e >> k & 255) + 2) / 4) << k;
                d[y * nw + x] = v;
            }
        mips.push_back(std::move(d));
        mw = nw;
        mh = nh;
    }
    std::vector<D3D11_SUBRESOURCE_DATA> sub;
    bytes = 0;
    UINT mw = w;
    for (auto &m : mips) {
        sub.push_back({m.data(), mw * 4, 0});
        bytes += (u32)m.size() * 4;
        mw = std::max(1u, mw / 2);
    }
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w;
    d.Height = h;
    d.MipLevels = (UINT)mips.size();
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_IMMUTABLE;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *t = nullptr;
    return SUCCEEDED(g_dev->CreateTexture2D(&d, sub.data(), &t)) ? t : nullptr;
}
static void worker() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory *fac = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory,
                                (void **)&fac))) {
        rt_log("[tex] no image decoder\n");
        return;
    }
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        Job j;
        {
            std::unique_lock<std::mutex> lk(g_mx);
            g_cv.wait(lk, [] { return !g_jobs.empty(); });
            j = std::move(g_jobs.front());
            g_jobs.pop_front();
        }
        std::vector<u32> px;
        UINT w = 0, h = 0;
        bool alpha = false;
        if (!decode(fac, j.path, px, w, h, alpha)) {
            rt_log("[tex] cannot read %s\n", fs::path(j.path).filename().string().c_str());
            continue;
        }
        if (j.e.w > 0) { // cut the tile out
            UINT x0 = (UINT)((u64)w * j.e.x / j.e.W), y0 = (UINT)((u64)h * j.e.y / j.e.H),
                 cw = (UINT)((u64)w * j.e.w / j.e.W), ch = (UINT)((u64)h * j.e.h / j.e.H);
            if (!cw || !ch || x0 + cw > w || y0 + ch > h)
                continue;
            std::vector<u32> cut((size_t)cw * ch);
            for (UINT y = 0; y < ch; y++)
                std::copy_n(&px[(size_t)(y0 + y) * w + x0], cw, &cut[(size_t)y * cw]);
            px.swap(cut);
            w = cw;
            h = ch;
        }
        if (alpha) {
            for (u32 &v : px)
                v = (v & 0xffffff) | ((v >> 24) * 128 + 127) / 255 << 24;
        } else { // no alpha in the file: stretch the original's
            for (UINT y = 0; y < h; y++)
                for (UINT x = 0; x < w; x++) {
                    float fx = std::clamp((x + 0.5f) * j.w / w - 0.5f, 0.f, j.w - 1.f),
                          fy = std::clamp((y + 0.5f) * j.h / h - 0.5f, 0.f, j.h - 1.f);
                    int x0 = (int)fx, y0 = (int)fy, x1 = std::min(x0 + 1, j.w - 1), y1 = std::min(y0 + 1, j.h - 1);
                    fx -= x0;
                    fy -= y0;
                    auto A = [&](int X, int Y) {
                        return (float)(j.px[(size_t)Y * j.w + X] >> 24);
                    };
                    float a = (A(x0, y0) * (1 - fx) + A(x1, y0) * fx) * (1 - fy) +
                              (A(x0, y1) * (1 - fx) + A(x1, y1) * fx) * fy;
                    u32 &v = px[(size_t)y * w + x];
                    v = (v & 0xffffff) | (u32)(a + 0.5f) << 24;
                }
        }
        TexDone r;
        r.key = j.key;
        r.tex = upload(px, w, h, r.bytes);
        if (!r.tex) {
            rt_log("[tex] cannot upload %s\n", fs::path(j.path).filename().string().c_str());
            continue;
        }
        std::lock_guard<std::mutex> lk(g_mx);
        g_done.push_back(r);
        g_doneCv.notify_all();
    }
}
fs::path texture_root(); // texextract.cpp: textures\ beside the exe, or RK_TEXTURES
void texpack_init(ID3D11Device *dev) {
    g_dev = dev;
    g_dump = getenv("RK_TEXDUMP") != nullptr;
    g_root = texture_root();
    std::error_code ec;
    if (FILE *f = fopen((g_root / "index.txt").string().c_str(), "r")) {
        char line[512], name[400];
        unsigned long long h;
        while (fgets(line, sizeof line, f))
            if (sscanf(line, "%llx\t%399[^\t\r\n]", &h, name) == 2) {
                Entry e;
                e.name = name;
                sscanf(line, "%*x\t%*[^\t\r\n]\t%dx%d\t%d\t%d\t%d\t%d", &e.W, &e.H, &e.x, &e.y, &e.w, &e.h);
                g_index[h] = e;
            }
        fclose(f);
    }
    for (const char *dir : {"replacements", "upscaled"}) // "upscaled": the folder's earlier name
        for (fs::recursive_directory_iterator it(g_root / dir, ec), end; !ec && it != end; it.increment(ec)) {
            std::string e = lower(it->path().extension().string());
            if (e == ".png" || e == ".jpg" || e == ".jpeg" || e == ".tif" || e == ".tiff" || e == ".bmp")
                g_files[lower(it->path().stem().string())] = it->path().wstring();
        }
    std::unordered_set<std::string> names;
    for (auto &kv : g_index)
        names.insert(lower(kv.second.name));
    size_t use = 0;
    for (auto &kv : g_files) {
        if (names.count(kv.first))
            use++;
        else {
            static int n = 0;
            if (n++ < 10)
                rt_log("[tex] upscaled/%s: no game texture has this name\n", kv.first.c_str());
        }
    }
    rt_log("[tex] %zu known textures, %zu replacements\n", g_index.size(), use);
    if (use)
        for (int k = 0; k < 4; k++)
            std::thread(worker).detach();
    else
        g_files.clear();
}
void texpack_request(u64 key, const u32 *px, int w, int h) {
    if (g_files.empty() && !g_dump)
        return;
    u64 hv = hashPixels(px, w, h);
    auto it = g_index.find(hv);
    if (it == g_index.end()) {
        static std::unordered_set<u64> seen;
        if (g_dump && seen.insert(hv).second) {
            std::error_code ec;
            fs::create_directories(g_root / "unknown", ec);
            char n[64];
            snprintf(n, sizeof n, "%016llx_%dx%d.tga", (unsigned long long)hv, w, h);
            if (FILE *f = fopen((g_root / "unknown" / n).string().c_str(), "wb")) {
                u8 hd[18] = {};
                hd[2] = 2;
                hd[12] = (u8)w;
                hd[13] = (u8)(w >> 8);
                hd[14] = (u8)h;
                hd[15] = (u8)(h >> 8);
                hd[16] = 32;
                hd[17] = 0x28;
                fwrite(hd, 18, 1, f);
                std::vector<u32> o(px, px + (size_t)w * h);
                for (u32 &v : o)
                    v = (v & 0xff00) | (v & 255) << 16 | (v >> 16 & 255) | std::min(255u, (v >> 24) * 2) << 24;
                fwrite(o.data(), 4, o.size(), f);
                fclose(f);
            }
        }
        g_unknown++;
        return;
    }
    g_known++;
    auto f = g_files.find(lower(it->second.name));
    if (f == g_files.end())
        return;
    Job j{key, f->second, std::vector<u32>(px, px + (size_t)w * h), w, h, it->second};
    bool tile = j.e.w > 0;
    std::unique_lock<std::mutex> lk(g_mx);
    if (tile)
        g_jobs.push_front(std::move(j));
    else
        g_jobs.push_back(std::move(j));
    g_cv.notify_one();
    if (tile)
        g_doneCv.wait_for(lk, std::chrono::seconds(2), [&] {
            for (auto &r : g_done)
                if (r.key == key)
                    return true;
            return false;
        }); // loading screens are gone too soon to wait for the next frame
}
bool texpack_take(std::vector<TexDone> &out) {
    std::lock_guard<std::mutex> lk(g_mx);
    out.swap(g_done);
    g_done.clear();
    return !out.empty();
}
void texpack_stats(u64 &known, u64 &unknown) {
    known = g_known;
    unknown = g_unknown;
}
