// Direct3D 11 backend of the GS (see gs_hw.h).
//
// Render targets live on the graphics card only, at g_sx x g_sy times the PS2 size.  The game never reads drawn pixels back
// with the CPU; it only textures from its own targets (glow effect), which is handled by binding the target itself.
#include "rt.h"
#include "gs_hw.h"
#include "texpack.h"
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <algorithm>
#include <cstring>
#include <map>
#include <unordered_map>
#include <vector>

static ID3D11Device *dev;
static ID3D11DeviceContext *dc;
static IDXGISwapChain1 *swap;
static ID3D11RenderTargetView *backRtv;
static int backW, backH;
static int g_sx = 1, g_sy = 1;
static u64 g_frame;

template <class T> static void rel(T *&p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}
static bool bad(HRESULT hr, const char *what) {
    if (SUCCEEDED(hr))
        return false;
    static int n = 0;
    if (n++ < 20)
        rt_log("[d3d] %s failed: %08x\n", what, (unsigned)hr);
    return true;
}

// ------------------------------------------------------------------ shaders
static const char *g_hlsl = R"(
cbuffer C : register(b0) {
    float4 posScale;    // xy: pixels -> clip scale, zw: offset
    float4 uvScale;     // xy: uv scale, z: depth scale, w: fixed texture alpha (<0: none)
    float4 uvClamp;     // u0,u1,v0,v1
    float4 fogCol;
    int4 m0;            // tme, tfx, tcc, fge
    int4 m1;            // ate, atst, aref, blend mode
    float4 m2;          // x: FIX alpha (<0: source alpha), y: clamp u, z: clamp v
};
Texture2D tex : register(t0);
SamplerState smp : register(s0);
struct VI { float2 p : P; float z : Z; float4 c : C; float3 stq : T; float f : F; };
struct VO { float4 p : SV_Position; linear float4 c : C; linear float3 stq : T; linear float f : F; };
VO vs(VI i) {
    VO o;
    o.p = float4(i.p * posScale.xy + posScale.zw, i.z * uvScale.z, 1);
    o.c = i.c; o.stq = i.stq; o.f = i.f;
    return o;
}
struct PO { float4 c : SV_Target0; float4 a : SV_Target1; };
PO ps(VO i) {
    float4 c = i.c;
    if (m0.x) {
        float q = i.stq.z; if (q == 0) q = 1e-10;
        float2 uv = i.stq.xy / q;
        if (m2.y) uv.x = clamp(uv.x, uvClamp.x, uvClamp.y);
        if (m2.z) uv.y = clamp(uv.y, uvClamp.z, uvClamp.w);
        float4 t = tex.Sample(smp, uv * uvScale.xy);
        if (uvScale.w >= 0) t.a = uvScale.w;
        float4 o;
        const float k = 255.0 / 128.0;
        if (m0.y == 0) o = t * c * k;
        else if (m0.y == 1) o = t;
        else if (m0.y == 2) o = float4(t.rgb * c.rgb * k + c.a, t.a + c.a);
        else o = float4(t.rgb * c.rgb * k + c.a, t.a);
        if (!m0.z) o.a = c.a;
        c = saturate(o);
    }
    if (m1.x) {
        int a = (int)(c.a * 255.0 + 0.5), r = m1.z; bool ok = true;
        switch (m1.y) {
        case 0: ok = false; break; case 2: ok = a < r; break; case 3: ok = a <= r; break; case 4: ok = a == r; break;
        case 5: ok = a >= r; break; case 6: ok = a > r; break; case 7: ok = a != r; break;
        }
        if (!ok) discard;
    }
    if (m0.w) c.rgb = lerp(fogCol.rgb, c.rgb, saturate(i.f / 255.0));
    float as = m2.x >= 0 ? m2.x : c.a * 255.0 / 128.0;
    PO o;
    o.a = saturate(as).xxxx;
    if (m1.w == 1) o.c = float4(saturate(c.rgb * as), c.a);
    else if (m1.w == 2) o.c = float4(saturate(as).xxx, c.a);
    else o.c = c;
    return o;
}
// whole-target copies
cbuffer B : register(b1) { float4 src; float4 px; };   // src: uv origin, uv size; px: output pixel in uv
struct BO { float4 p : SV_Position; float2 uv : T; };
BO vsb(uint id : SV_VertexID) {
    BO o; float2 t = float2((id & 1) * 2, (id & 2));
    o.p = float4(t.x * 2 - 1, 1 - t.y * 2, 0, 1); o.uv = src.xy + t * src.zw;
    return o;
}
float4 psb(BO i) : SV_Target {
    float2 d = px.xy * 0.25;
    return float4((tex.Sample(smp, i.uv + d).rgb + tex.Sample(smp, i.uv - d).rgb
        + tex.Sample(smp, i.uv + float2(d.x, -d.y)).rgb + tex.Sample(smp, i.uv + float2(-d.x, d.y)).rgb) * 0.25, 1);
}
float4 psc(BO i) : SV_Target { return tex.Sample(smp, i.uv); }
)";

struct CB {
    float posScale[4], uvScale[4], uvClamp[4], fogCol[4];
    int m0[4], m1[4];
    float m2[4];
};

static ID3D11VertexShader *g_vs, *g_vsb;
static ID3D11PixelShader *g_ps, *g_psb, *g_psc;
static ID3D11InputLayout *g_il;
static ID3D11Buffer *g_vb, *g_cb, *g_cbb;
static ID3D11RasterizerState *g_rs, *g_rsNoSc;
static ID3D11SamplerState *g_smp[2][2][2]; // [wrap u][wrap v][mip]
static const u32 VB_VERTS = 1u << 20;

static ID3DBlob *compile(const char *entry, const char *target) {
    ID3DBlob *b = nullptr, *e = nullptr;
    HRESULT hr = D3DCompile(g_hlsl, strlen(g_hlsl), "gs", nullptr, nullptr, entry, target,
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b, &e);
    if (FAILED(hr))
        rt_log("[d3d] shader %s: %s\n", entry, e ? (const char *)e->GetBufferPointer() : "?");
    rel(e);
    return b;
}

// ------------------------------------------------------------------ resolution
struct Res {
    const char *name;
    int sx, sy;
};
static const Res g_res[] = {
    {"Original (512x448)", 1, 1}, {"720p", 3, 2}, {"1080p", 4, 3}, {"1440p", 5, 4}, {"4K", 8, 5}};
static const int NRES = sizeof g_res / sizeof g_res[0];
static int g_mode = -1;
static int defaultMode() {
    int h = GetSystemMetrics(SM_CYSCREEN);
    return h <= 720 ? 1 : h <= 1080 ? 2 : h <= 1440 ? 3 : 4;
}

// ------------------------------------------------------------------ targets
struct Rt {
    u32 bp, bw, psm;
    int w, h; // real size in pixels
    ID3D11Texture2D *t;
    ID3D11RenderTargetView *rtv;
    ID3D11ShaderResourceView *srv;
    int rows; // GS rows drawn so far (extent in memory)
    bool valid, stale; // stale: the CPU wrote the same buffer; reload before use
};
struct Zb {
    u32 bp, bw;
    ID3D11Texture2D *t;
    ID3D11DepthStencilView *dsv;
};
static std::map<u32, Rt> g_rt; // by bp
static std::map<u64, Zb> g_zb; // by bp, bw

static void freeTargets() {
    for (auto &k : g_rt) {
        rel(k.second.t);
        rel(k.second.rtv);
        rel(k.second.srv);
    }
    for (auto &k : g_zb) {
        rel(k.second.t);
        rel(k.second.dsv);
    }
    g_rt.clear();
    g_zb.clear();
}
static void blit(ID3D11ShaderResourceView *srv, ID3D11RenderTargetView *rtv, float x, float y, float w, float h,
                 float u, float v, float uw, float vh, ID3D11PixelShader *ps) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (bad(dc->Map(g_cbb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m), "map"))
        return;
    float b[8] = {u, v, uw, vh, w > 0 ? uw / w : 0, h > 0 ? vh / h : 0, 0, 0};
    memcpy(m.pData, b, sizeof b);
    dc->Unmap(g_cbb, 0);
    ID3D11ShaderResourceView *none = nullptr;
    dc->PSSetShaderResources(0, 1, &none);
    dc->OMSetRenderTargets(1, &rtv, nullptr);
    dc->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    dc->OMSetDepthStencilState(nullptr, 0);
    D3D11_VIEWPORT vp = {x, y, w, h, 0, 1};
    dc->RSSetViewports(1, &vp);
    dc->RSSetState(g_rsNoSc);
    dc->IASetInputLayout(nullptr);
    dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    dc->VSSetShader(g_vsb, nullptr, 0);
    dc->PSSetShader(ps, nullptr, 0);
    dc->VSSetConstantBuffers(1, 1, &g_cbb);
    dc->PSSetConstantBuffers(1, 1, &g_cbb);
    dc->PSSetShaderResources(0, 1, &srv);
    dc->PSSetSamplers(0, 1, &g_smp[1][1][0]);
    dc->Draw(3, 0);
    dc->PSSetShaderResources(0, 1, &none);
}
static ID3D11ShaderResourceView *tempTex(const u32 *rgba, int w, int h) {
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_IMMUTABLE;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA s = {rgba, (UINT)w * 4, 0};
    ID3D11Texture2D *t = nullptr;
    ID3D11ShaderResourceView *v = nullptr;
    if (bad(dev->CreateTexture2D(&d, &s, &t), "temp texture"))
        return nullptr;
    bad(dev->CreateShaderResourceView(t, nullptr, &v), "temp view");
    rel(t);
    return v;
}
// bring a target up to date with what the CPU put into local memory
static void loadFromMemory(Rt &r) {
    r.stale = false;
    int w = (int)r.bw * 64, h = 448;
    std::vector<u32> px((size_t)w * h);
    gs_decode_frame(r.psm, r.bp, r.bw, 0, 0, w, h, px.data());
    if (ID3D11ShaderResourceView *v = tempTex(px.data(), w, h)) {
        blit(v, r.rtv, 0, 0, (float)w * g_sx, (float)h * g_sy, 0, 0, 1, 1, g_psc);
        v->Release();
    }
}
static Rt *getRt(u32 bp, u32 bw, u32 psm) {
    if (!bw)
        bw = 1;
    auto it = g_rt.find(bp);
    if (it != g_rt.end() && it->second.bw != bw) {
        rel(it->second.t);
        rel(it->second.rtv);
        rel(it->second.srv);
        g_rt.erase(it);
        it = g_rt.end();
    }
    if (it == g_rt.end()) {
        Rt r = {};
        r.bp = bp;
        r.bw = bw;
        r.psm = psm;
        r.w = (int)bw * 64 * g_sx;
        r.h = 512 * g_sy;
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = r.w;
        d.Height = r.h;
        d.MipLevels = d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (bad(dev->CreateTexture2D(&d, nullptr, &r.t), "target") ||
            bad(dev->CreateRenderTargetView(r.t, nullptr, &r.rtv), "rtv") ||
            bad(dev->CreateShaderResourceView(r.t, nullptr, &r.srv), "srv"))
            return nullptr;
        float black[4] = {0, 0, 0, 0};
        dc->ClearRenderTargetView(r.rtv, black);
        rt_log("[d3d] target %x: %dx%d\n", bp, r.w, r.h);
        it = g_rt.emplace(bp, r).first;
        it->second.stale = bw == 8; // a screen: start from what memory holds
    }
    Rt &r = it->second;
    r.psm = psm;
    r.valid = true;
    if (r.stale)
        loadFromMemory(r);
    return &r;
}
static Zb *getZb(u32 bp, u32 bw) {
    if (!bw)
        bw = 1;
    u64 k = (u64)bp << 32 | bw;
    auto it = g_zb.find(k);
    if (it == g_zb.end()) {
        Zb z = {};
        z.bp = bp;
        z.bw = bw;
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = bw * 64 * g_sx;
        d.Height = 512 * g_sy;
        d.MipLevels = d.ArraySize = 1;
        d.Format = DXGI_FORMAT_D32_FLOAT;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        if (bad(dev->CreateTexture2D(&d, nullptr, &z.t), "depth") ||
            bad(dev->CreateDepthStencilView(z.t, nullptr, &z.dsv), "dsv"))
            return nullptr;
        dc->ClearDepthStencilView(z.dsv, D3D11_CLEAR_DEPTH, 0.0f, 0);
        it = g_zb.emplace(k, z).first;
    }
    return &it->second;
}

// ------------------------------------------------------------------ textures
struct HwTex {
    ID3D11Texture2D *t;
    ID3D11ShaderResourceView *v;
    u64 used;
    u32 bytes;
};
static std::unordered_map<u64, HwTex> g_tex;
static u64 g_texBytes, g_texMade;

HwTex *hw_tex_find(u64 key) {
    auto it = g_tex.find(key);
    if (it == g_tex.end())
        return nullptr;
    it->second.used = g_frame;
    return &it->second;
}
static void takeReplacements() {
    std::vector<TexDone> done;
    if (texpack_take(done))
        for (TexDone &r : done) { // replacements that finished loading
            auto it = g_tex.find(r.key);
            ID3D11ShaderResourceView *v = nullptr;
            if (it == g_tex.end() || FAILED(dev->CreateShaderResourceView(r.tex, nullptr, &v))) {
                r.tex->Release();
                continue;
            }
            HwTex &x = it->second;
            rel(x.v);
            rel(x.t);
            x.v = v;
            x.t = r.tex;
            g_texBytes += r.bytes;
            g_texBytes -= x.bytes;
            x.bytes = r.bytes;
        }
}
HwTex *hw_tex_make(u64 key, const u32 *rgba, int w, int h) {
    HwTex x = {};
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 0;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    d.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (bad(dev->CreateTexture2D(&d, nullptr, &x.t), "texture") ||
        bad(dev->CreateShaderResourceView(x.t, nullptr, &x.v), "texture view")) {
        rel(x.t);
        return nullptr;
    }
    dc->UpdateSubresource(x.t, 0, nullptr, rgba, w * 4, 0);
    dc->GenerateMips(x.v);
    x.used = g_frame;
    x.bytes = w * h * 16 / 3;
    g_texBytes += x.bytes;
    g_texMade++;
    g_tex[key] = x;
    texpack_request(key, rgba, w, h);
    takeReplacements();
    return &g_tex[key];
}
static void trimTextures() { // only between frames: no draw is pending
    takeReplacements();
    if (g_texBytes < (4ull << 30))
        return;
    for (auto it = g_tex.begin(); it != g_tex.end();) {
        if (g_frame - it->second.used > 120) {
            g_texBytes -= it->second.bytes;
            rel(it->second.v);
            rel(it->second.t);
            it = g_tex.erase(it);
        } else
            ++it;
    }
}

// ------------------------------------------------------------------ drawing
static std::vector<HwVtx> g_verts;
static HwDraw g_d;
static bool g_haveState;
static u32 g_vbPos;
static u64 g_draws, g_tris;
static std::map<u32, ID3D11BlendState *> g_bs;
static std::map<u32, ID3D11DepthStencilState *> g_ds;

// B_MIX: Cs*As + Cd*(1-As); B_DSTADD: Cd + Cd*As (first half of Cd*(1+As) - Cs*As)
enum { B_NONE, B_MIX, B_ADD, B_SUB, B_DSTADD };
static ID3D11BlendState *blendState(int kind, u32 mask) {
    u32 k = kind | mask << 4;
    auto &s = g_bs[k];
    if (!s) {
        D3D11_BLEND_DESC d = {};
        auto &t = d.RenderTarget[0];
        t.RenderTargetWriteMask = (UINT8)mask;
        t.BlendEnable = kind != B_NONE;
        t.SrcBlend = kind == B_DSTADD ? D3D11_BLEND_DEST_COLOR : D3D11_BLEND_ONE;
        t.DestBlend = kind == B_MIX ? D3D11_BLEND_INV_SRC1_ALPHA : D3D11_BLEND_ONE;
        t.BlendOp = kind == B_SUB ? D3D11_BLEND_OP_REV_SUBTRACT : D3D11_BLEND_OP_ADD;
        t.SrcBlendAlpha = D3D11_BLEND_ONE;
        t.DestBlendAlpha = D3D11_BLEND_ZERO;
        t.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bad(dev->CreateBlendState(&d, &s), "blend state");
    }
    return s;
}
static ID3D11DepthStencilState *depthState(u32 ztst, bool write) {
    auto &s = g_ds[ztst | write << 4];
    if (!s) {
        D3D11_DEPTH_STENCIL_DESC d = {};
        d.DepthEnable = TRUE;
        d.DepthWriteMask = write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
        d.DepthFunc = ztst == 0   ? D3D11_COMPARISON_NEVER
                      : ztst == 1 ? D3D11_COMPARISON_ALWAYS
                      : ztst == 2 ? D3D11_COMPARISON_GREATER_EQUAL
                                  : D3D11_COMPARISON_GREATER;
        bad(dev->CreateDepthStencilState(&d, &s), "depth state");
    }
    return s;
}

static void flush() {
    if (g_verts.empty())
        return;
    const HwDraw &d = g_d;
    Rt *rt = getRt(d.fbp, d.fbw, d.fpsm);
    Rt *src = nullptr;
    if (d.tme && d.fromRt) {
        auto it = g_rt.find(d.rtBp);
        if (it != g_rt.end()) {
            src = &it->second;
            if (src->stale)
                loadFromMemory(*src);
        }
    }
    if (!rt || src == rt) {
        g_verts.clear();
        return;
    }
    float maxY = 0;
    for (auto &v : g_verts)
        maxY = std::max(maxY, v.y);
    rt->rows = std::max(rt->rows, std::min({(int)maxY + 1, d.scy1 + 1, 512}));

    // depth: not bound when it has no effect (the effect targets are smaller than the Z buffer)
    const bool useZ = !(d.zmsk && d.ztst == 1);
    Zb *z = useZ ? getZb(d.zbp, d.fbw) : nullptr;
    ID3D11ShaderResourceView *none = nullptr;
    dc->PSSetShaderResources(0, 1, &none);
    dc->OMSetRenderTargets(1, &rt->rtv, z ? z->dsv : nullptr);
    dc->OMSetDepthStencilState(z ? depthState(d.ztst, !d.zmsk) : nullptr, 0);

    CB c = {};
    c.posScale[0] = 2.0f * g_sx / rt->w;
    c.posScale[1] = -2.0f * g_sy / rt->h; // GS samples at pixel corners, D3D at centres: + half a real pixel
    c.posScale[2] = -1.0f + 1.0f / rt->w;
    c.posScale[3] = 1.0f - 1.0f / rt->h;
    c.uvScale[0] = c.uvScale[1] = 1;
    c.uvScale[3] = -1;
    c.uvScale[2] = d.zpsm == 0x30 ? 1.0f / 4294967296.0f : d.zpsm == 0x31 ? 1.0f / 16777216.0f : 1.0f / 65536.0f;
    if (src) {
        c.uvScale[0] = (float)d.tw / (src->bw * 64);
        c.uvScale[1] = (float)d.th / 512;
        c.uvScale[3] = d.rtTa;
    }
    c.uvClamp[0] = d.u0;
    c.uvClamp[1] = d.u1;
    c.uvClamp[2] = d.v0;
    c.uvClamp[3] = d.v1;
    for (int k = 0; k < 3; k++)
        c.fogCol[k] = ((d.fogcol >> (k * 8)) & 255) / 255.0f;
    c.m0[0] = d.tme && (src || d.tex);
    c.m0[1] = d.tfx;
    c.m0[2] = d.tcc;
    c.m0[3] = d.fge;
    c.m1[0] = d.ate;
    c.m1[1] = d.atst;
    c.m1[2] = d.aref;
    c.m2[0] = d.abC == 2 ? d.fix / 128.0f : d.abC == 1 ? 1.0f : -1.0f;
    c.m2[1] = d.wms == 2;
    c.m2[2] = d.wmt == 2;

    // blending: (A - B) * C + D
    int kind = B_NONE, second = -1, ps1 = 0, ps2 = 0;
    if (d.abe) {
        u32 f = d.abA | d.abB << 4 | d.abD << 8;
        // Cs*As + Cd*(1-As)
        if (f == 0x110) {
            kind = B_MIX;
            ps1 = 1;
        }
        // Cd + Cs*As
        else if (f == 0x120) {
            kind = B_ADD;
            ps1 = 1;
        }
        // Cd - Cs*As
        else if (f == 0x102) {
            kind = B_SUB;
            ps1 = 1;
        }
        // Cd*(1+As) - Cs*As
        else if (f == 0x101) {
            kind = B_DSTADD;
            ps1 = 2;
            second = B_SUB;
            ps2 = 1;
        }
        // Cs*As
        else if (f == 0x220) {
            kind = B_NONE;
            ps1 = 1;
        } else {
            static std::map<u32, int> seen;
            if (!seen[f]++)
                rt_log("[d3d] blend A%u B%u D%u not supported\n", d.abA, d.abB, d.abD);
            kind = B_MIX;
            ps1 = 1;
        }
    }
    u32 mask = 0;
    for (int k = 0; k < 4; k++)
        if (((d.fbmsk >> (k * 8)) & 255) != 255)
            mask |= 1u << k;
    if (d.fpsm == 1 || d.fpsm == 0x31)
        mask &= 7;

    // vertices
    const u32 n = (u32)g_verts.size();
    if (g_vbPos + n > VB_VERTS)
        g_vbPos = 0;
    D3D11_MAPPED_SUBRESOURCE m;
    if (bad(dc->Map(g_vb, 0, g_vbPos ? D3D11_MAP_WRITE_NO_OVERWRITE : D3D11_MAP_WRITE_DISCARD, 0, &m), "map vb")) {
        g_verts.clear();
        return;
    }
    memcpy((HwVtx *)m.pData + g_vbPos, g_verts.data(), n * sizeof(HwVtx));
    dc->Unmap(g_vb, 0);

    UINT stride = sizeof(HwVtx), off = 0;
    dc->IASetInputLayout(g_il);
    dc->IASetVertexBuffers(0, 1, &g_vb, &stride, &off);
    dc->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    dc->VSSetShader(g_vs, nullptr, 0);
    dc->PSSetShader(g_ps, nullptr, 0);
    dc->VSSetConstantBuffers(0, 1, &g_cb);
    dc->PSSetConstantBuffers(0, 1, &g_cb);
    D3D11_VIEWPORT vp = {0, 0, (float)rt->w, (float)rt->h, 0, 1};
    dc->RSSetViewports(1, &vp);
    D3D11_RECT sc = {d.scx0 * g_sx, d.scy0 * g_sy, (d.scx1 + 1) * g_sx, (d.scy1 + 1) * g_sy};
    dc->RSSetScissorRects(1, &sc);
    dc->RSSetState(g_rs);
    if (c.m0[0]) {
        ID3D11ShaderResourceView *v = src ? src->srv : d.tex->v;
        dc->PSSetShaderResources(0, 1, &v);
        dc->PSSetSamplers(0, 1, &g_smp[src || d.wms != 0][src || d.wmt != 0][!src && d.mip]);
    }
    for (int pass = 0; pass < (second >= 0 ? 2 : 1); pass++) {
        c.m1[3] = pass ? ps2 : ps1;
        D3D11_MAPPED_SUBRESOURCE mc;
        if (bad(dc->Map(g_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mc), "map cb"))
            break;
        memcpy(mc.pData, &c, sizeof c);
        dc->Unmap(g_cb, 0);
        dc->OMSetBlendState(blendState(pass ? second : kind, mask), nullptr, 0xffffffff);
        dc->Draw(n, g_vbPos);
    }
    g_vbPos += n;
    g_draws++;
    g_tris += n / 3;
    g_verts.clear();
}

void hw_set(const HwDraw &d) {
    flush();
    g_d = d;
    g_haveState = true;
}
void hw_tri(const HwVtx *v) {
    if (!g_haveState)
        return;
    g_verts.insert(g_verts.end(), v, v + 3);
    if (g_verts.size() >= 300000)
        flush();
}

bool hw_rt_usable(u32 bp, u32 bw) {
    if (g_haveState && g_d.fbp == bp && !g_verts.empty())
        return g_d.fbw == bw; // about to exist
    auto it = g_rt.find(bp);
    return it != g_rt.end() && it->second.valid && it->second.bw == bw;
}
void hw_upload_range(u32 b0, u32 b1, bool high, u32 bp, u32 bw, u32 psm) {
    for (auto &k : g_rt) {
        Rt &r = k.second;
        if (!r.valid)
            continue;
        if (high && r.psm == 1)
            continue; // the unused top byte of a 24-bit buffer
        u32 e = r.bp + r.bw * 32 * ((std::max(r.rows, 1) + 31) / 32);
        if (b1 < r.bp || b0 >= e)
            continue;
        flush();
        if (bp == r.bp && bw == r.bw && (psm == 0 || psm == 1)) {
            r.stale = true;
            r.psm = psm;
        } else
            r.valid = false, r.rows = 0;
    }
}

// ------------------------------------------------------------------ present
static void resizeBack(HWND h) {
    RECT rc;
    GetClientRect(h, &rc);
    int w = std::max<int>(rc.right, 8), hh = std::max<int>(rc.bottom, 8);
    if (backRtv && w == backW && hh == backH)
        return;
    dc->OMSetRenderTargets(0, nullptr, nullptr);
    rel(backRtv);
    dc->Flush();
    if (bad(swap->ResizeBuffers(0, w, hh, DXGI_FORMAT_UNKNOWN, 0), "ResizeBuffers"))
        return;
    ID3D11Texture2D *t = nullptr;
    if (!bad(swap->GetBuffer(0, IID_PPV_ARGS(&t)), "GetBuffer")) {
        bad(dev->CreateRenderTargetView(t, nullptr, &backRtv), "back rtv");
        rel(t);
    }
    backW = w;
    backH = hh;
}
static void shot(Rt &r, int w, int h) {
    D3D11_TEXTURE2D_DESC d;
    r.t->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ID3D11Texture2D *s = nullptr;
    if (bad(dev->CreateTexture2D(&d, nullptr, &s), "staging"))
        return;
    dc->CopyResource(s, r.t);
    D3D11_MAPPED_SUBRESOURCE m;
    if (!bad(dc->Map(s, 0, D3D11_MAP_READ, 0, &m), "map staging")) {
        std::vector<u32> px((size_t)w * h);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                u32 c = ((u32 *)((u8 *)m.pData + y * m.RowPitch))[x];
                px[(size_t)y * w + x] = ((c & 255) << 16) | (c & 0xff00) | ((c >> 16) & 255);
            }
        dc->Unmap(s, 0);
        window_save_shot(px.data(), w, h);
    }
    rel(s);
}
void hw_present(u32 fbp, u32 fbw, u32 psm, int dbx, int dby, int w, int h) {
    flush();
    HWND hwnd = (HWND)window_handle();
    const bool want = window_want_shot();
    resizeBack(hwnd);
    auto it = g_rt.find(fbp);
    ID3D11ShaderResourceView *tmp = nullptr, *v;
    float u, vv, uw, vh;
    if (it != g_rt.end() && it->second.valid) {
        Rt &r = it->second;
        if (r.stale)
            loadFromMemory(r);
        v = r.srv;
        u = (float)dbx / (r.bw * 64);
        vv = dby / 512.0f;
        uw = (float)w / (r.bw * 64);
        vh = h / 512.0f;
        if (want)
            shot(r, std::min(w * g_sx, r.w), std::min(h * g_sy, r.h));
    } else { // not drawn by us: straight from memory
        std::vector<u32> px((size_t)w * h);
        gs_decode_frame(psm, fbp, fbw, dbx, dby, w, h, px.data());
        v = tmp = tempTex(px.data(), w, h);
        u = vv = 0;
        uw = vh = 1;
        if (want) {
            for (auto &c : px)
                c = ((c & 255) << 16) | (c & 0xff00) | ((c >> 16) & 255);
            window_save_shot(px.data(), w, h);
        }
    }
    if (backRtv && v) {
        float black[4] = {0, 0, 0, 1};
        dc->ClearRenderTargetView(backRtv, black);
        int pw = std::min(backW, backH * 16 / 9), ph = std::min(backH, backW * 9 / 16); // always 16:9
        blit(v, backRtv, (float)((backW - pw) / 2), (float)((backH - ph) / 2), (float)pw, (float)ph, u, vv, uw, vh,
             g_psb);
        ID3D11RenderTargetView *no = nullptr;
        dc->OMSetRenderTargets(1, &no, nullptr);
    }
    rel(tmp);
    HRESULT hr = swap->Present(0, 0);
    if (FAILED(hr)) {
        static int n = 0;
        if (n++ < 5)
            rt_log("[d3d] Present: %08x (removed: %08x)\n", (unsigned)hr, (unsigned)dev->GetDeviceRemovedReason());
    }
    g_frame++;
    trimTextures();
    if (g_frame % 600 == 0) {
        u64 k, u;
        texpack_stats(k, u);
        unsigned long long tk = k, tu = u;
        rt_log("[d3d] %llu draws, %llu triangles per present; %zu textures (%llu MB), %llu made, %llu known %llu not\n",
               (unsigned long long)g_draws / 600, (unsigned long long)g_tris / 600, g_tex.size(),
               (unsigned long long)g_texBytes >> 20, (unsigned long long)g_texMade, tk, tu);
        g_draws = g_tris = 0;
    }

    int mode = window_res_mode(NRES, defaultMode());
    if (mode != g_mode) { // resolution changed: start over with new targets (the next frame fills them)
        g_mode = mode;
        g_sx = g_res[mode].sx;
        g_sy = g_res[mode].sy;
        freeTargets();
        window_set_res_name(g_res[mode].name);
        rt_log("[d3d] resolution: %s (%dx%d)\n", g_res[mode].name, 512 * g_sx, 448 * g_sy);
    }
}

// ------------------------------------------------------------------ start
bool gpu_init() {
    HWND hwnd = (HWND)window_handle();
    IDXGIFactory2 *fac = nullptr;
    IDXGIFactory6 *f6 = nullptr;
    IDXGIAdapter1 *ad = nullptr;
    if (bad(CreateDXGIFactory1(IID_PPV_ARGS(&fac)), "CreateDXGIFactory1"))
        return false;
    if (SUCCEEDED(fac->QueryInterface(IID_PPV_ARGS(&f6)))) {
        f6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad));
        rel(f6);
    }
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    if (bad(D3D11CreateDevice(ad, ad ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1,
                              D3D11_SDK_VERSION, &dev, nullptr, &dc),
            "D3D11CreateDevice"))
        return false;
    texpack_init(dev);
    if (ad) {
        DXGI_ADAPTER_DESC1 ds;
        ad->GetDesc1(&ds);
        rt_log("[d3d] Direct3D 11 on %ls\n", ds.Description);
        rel(ad);
    }
    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 3;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Scaling = DXGI_SCALING_STRETCH;
    if (bad(fac->CreateSwapChainForHwnd(dev, hwnd, &sd, nullptr, nullptr, &swap), "CreateSwapChainForHwnd"))
        return false;
    fac->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
    rel(fac);

    ID3DBlob *vs = compile("vs", "vs_5_0"), *ps = compile("ps", "ps_5_0"), *vsb = compile("vsb", "vs_5_0"),
             *psb = compile("psb", "ps_5_0"), *psc = compile("psc", "ps_5_0");
    if (!vs || !ps || !vsb || !psb || !psc)
        return false;
    dev->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &g_vs);
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g_vsb);
    dev->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &g_ps);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &g_psb);
    dev->CreatePixelShader(psc->GetBufferPointer(), psc->GetBufferSize(), nullptr, &g_psc);
    D3D11_INPUT_ELEMENT_DESC il[] = {{"P", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                     {"Z", 0, DXGI_FORMAT_R32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                     {"C", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                     {"T", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
                                     {"F", 0, DXGI_FORMAT_R32_FLOAT, 0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0}};
    if (bad(dev->CreateInputLayout(il, 5, vs->GetBufferPointer(), vs->GetBufferSize(), &g_il), "input layout"))
        return false;
    D3D11_BUFFER_DESC bd = {};
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.ByteWidth = VB_VERTS * sizeof(HwVtx);
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    if (bad(dev->CreateBuffer(&bd, nullptr, &g_vb), "vb"))
        return false;
    bd.ByteWidth = sizeof(CB);
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (bad(dev->CreateBuffer(&bd, nullptr, &g_cb), "cb"))
        return false;
    bd.ByteWidth = 32;
    if (bad(dev->CreateBuffer(&bd, nullptr, &g_cbb), "cbb"))
        return false;
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = FALSE;
    rd.ScissorEnable = TRUE;
    dev->CreateRasterizerState(&rd, &g_rs);
    rd.ScissorEnable = FALSE;
    dev->CreateRasterizerState(&rd, &g_rsNoSc);
    for (int a = 0; a < 2; a++)
        for (int b = 0; b < 2; b++)
            for (int mp = 0; mp < 2; mp++) {
                D3D11_SAMPLER_DESC s = {};
                s.Filter = mp ? D3D11_FILTER_ANISOTROPIC : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
                s.MaxAnisotropy = 16;
                s.AddressU = a ? D3D11_TEXTURE_ADDRESS_CLAMP : D3D11_TEXTURE_ADDRESS_WRAP;
                s.AddressV = b ? D3D11_TEXTURE_ADDRESS_CLAMP : D3D11_TEXTURE_ADDRESS_WRAP;
                s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
                s.ComparisonFunc = D3D11_COMPARISON_NEVER;
                s.MaxLOD = mp ? D3D11_FLOAT32_MAX : 0;
                bad(dev->CreateSamplerState(&s, &g_smp[a][b][mp]), "sampler");
            }
    g_mode = window_res_mode(NRES, defaultMode());
    g_sx = g_res[g_mode].sx;
    g_sy = g_res[g_mode].sy;
    window_set_res_name(g_res[g_mode].name);
    rt_log("[d3d] resolution: %s (%dx%d)\n", g_res[g_mode].name, 512 * g_sx, 448 * g_sy);
    g_verts.reserve(400000);
    return true;
}
