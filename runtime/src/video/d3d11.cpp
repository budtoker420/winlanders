// SPDX-License-Identifier: GPL-2.0-or-later
// Direct3D 11 backend: window, EFB render target, state/texture caches, XFB present.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <dxgi1_6.h>  // adapter choice by GPU preference (also brings dxgi1_5 for the high-FPS build)
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

#include <atomic>
#include "../config.h"
#include "../version.h"
#define WL_WSTR2(x) L##x
#define WL_WSTR(x) WL_WSTR2(x)
#define WL_WVERSION WL_WSTR(WL_VERSION)
#include "../portal.h"
#include "../game.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <set>
#include <cctype>
#include <string>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <bit>
#include <memory>
#include <vector>

#include "../rt.h"
#include "../input.h"
#include "ui/menu.h"
#include "png.h"
#include "video.h"

// Hybrid-graphics laptops: ask the NVIDIA / AMD driver for the dedicated GPU.
extern "C" {
__declspec(dllexport) unsigned long NvOptimusEnablement = 1;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}

namespace rt::video {
namespace {

// Window title: the running game (none in --replay).
std::wstring game_name() {
    if (!rt::game::selected()) return L"replay";
    std::string n = rt::game::profile().name;
    return std::wstring(n.begin(), n.end());
}

template <class T>
void release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

// Internal resolution multiplier (winlanders.ini ResolutionScale), fixed at start-up.
int kScale = 2;
int kRtW = kEfbWidth * 2, kRtH = kEfbHeight * 2;
float g_aspect = 4.0f / 3.0f;  // presented picture aspect (16:9 in widescreen mode)
// "Toggle fullscreen", posted to the window (a registered message: no other component can send it by accident).
const UINT WM_APP_FULLSCREEN = RegisterWindowMessageW(L"Winlanders.ToggleFullscreen");

HWND g_hwnd = nullptr;
std::atomic<int> g_client_w{1280}, g_client_h{960};
ID3D11Device* g_dev = nullptr;
ID3D11DeviceContext* g_ctx = nullptr;
IDXGISwapChain1* g_swap = nullptr;
#ifdef WL_HIGHFPS
// High-FPS presentation: presents must never block the graphics thread. Tearing-allowed presents
// when VSync is off, a frame-latency waitable swap chain (a retrace whose present the display is
// not ready for is skipped), and no re-presenting a frame buffer that has not changed.
UINT g_swap_flags = 0;
bool g_tearing = false;
HANDLE g_latency_wait = nullptr;
#else
constexpr UINT g_swap_flags = 0;
#endif
ID3D11RenderTargetView* g_back_rtv = nullptr;
int g_back_w = 0, g_back_h = 0;

ID3D11Texture2D* g_efb = nullptr;
ID3D11RenderTargetView* g_efb_rtv = nullptr;
ID3D11ShaderResourceView* g_efb_srv = nullptr;
ID3D11Texture2D* g_depth = nullptr;
ID3D11ShaderResourceView* g_depth_srv = nullptr;
ID3D11DepthStencilView* g_dsv = nullptr;

ID3D11VertexShader* g_vs = nullptr;
ID3D11PixelShader* g_ps = nullptr;
ID3D11InputLayout* g_layouts[9] = {};
ID3D11InputLayout* g_layout_ppl = nullptr;  // full vertex incl. normal / view position (per-pixel lighting)
ID3D11Buffer* g_lit_cb = nullptr;           // pixel-shader b4: per-pixel lighting registers
// ambient occlusion
bool g_ao = false;
ID3D11Texture2D* g_ao_tex[2] = {};
ID3D11RenderTargetView* g_ao_rtv[2] = {};
ID3D11ShaderResourceView* g_ao_srv[2] = {};
ID3D11PixelShader *g_ao_ps = nullptr, *g_ao_blur_ps = nullptr, *g_ao_apply_ps = nullptr;
ID3D11Buffer* g_ao_cb = nullptr;
ID3D11BlendState* g_ao_blend = nullptr;  // EFB colour *= AO
// UIUpscaling (FSR 1)
ID3D11PixelShader *g_easu_ps = nullptr, *g_rcas_ps = nullptr;
ID3D11Buffer* g_fsr_cb = nullptr;
uint64_t g_tex_upscaled = 0;  // by texgen count n: the vertex carries texcoords 0..n-1
ID3D11Buffer* g_zero_vb = nullptr;      // texcoords >= n read from here (stride 0: always 0, 0)
ID3D11VertexShader* g_blit_vs = nullptr;
ID3D11PixelShader* g_blit_ps = nullptr;
ID3D11PixelShader* g_fxaa_ps = nullptr;  // [Video] AntiAliasing = FXAA: present through this instead
ID3D11PixelShader* g_conv_ps = nullptr;
ID3D11Buffer* g_conv_cb = nullptr;
ID3D11Buffer* g_clear_cb = nullptr;
ID3D11PixelShader* g_clear_ps = nullptr;
ID3D11BlendState* g_clear_blend[4] = {};
ID3D11DepthStencilState* g_clear_depth = nullptr;
ID3D11Buffer* g_vb = nullptr;
ID3D11Buffer* g_ib = nullptr;
constexpr UINT kIbIdx = 1 << 20;
UINT g_ib_pos = 0;
ID3D11Buffer* g_cb = nullptr;
std::string g_gpu_name;  // the adapter Direct3D runs on (log, menu)
// Texture lookups: generation of the texture / EFB-copy caches (bumped on every change to them), for the
// per-slot memo in submit().
uint64_t g_tex_gen = 1;
ID3D11Buffer* g_blit_cb = nullptr;
ID3D11SamplerState* g_blit_sampler = nullptr;
ID3D11ShaderResourceView* g_white = nullptr;
constexpr UINT kVbVerts = 1 << 18;
UINT g_vb_bytes = 0;  // write position in g_vb (bytes)
UINT g_vb_stride = 0; // stride g_vb is bound with
// Uploaded vertex size: position + 2 colours + the texcoords the draw generates.
constexpr UINT vertex_bytes(int ntex) { return 24 + 8 * (UINT)ntex; }

std::unordered_map<uint32_t, ID3D11BlendState*> g_blend;
std::unordered_map<uint32_t, ID3D11DepthStencilState*> g_depthst;
std::unordered_map<uint32_t, ID3D11RasterizerState*> g_raster;
std::unordered_map<uint64_t, ID3D11SamplerState*> g_samplers;
struct CachedTex {
    ID3D11ShaderResourceView* srv;
    uint64_t hash;
    uint64_t last_frame;
    uint64_t checked = 0;  // qpc() of the last content check
};
std::unordered_map<uint64_t, CachedTex> g_tex;
// Texture cache statistics (logged every 5 s) and eviction: textures not used for kTexIdleFrames
// game frames are released, so palette-animated / streamed textures can't pile up forever.
constexpr uint64_t kTexIdleFrames = 600;
uint64_t g_tex_created = 0, g_tex_evicted = 0, g_efb_stale = 0;
uint64_t g_frames = 0;
uint64_t g_game_frame = 1;  // advances on every XFB copy (one per game frame)
std::atomic<int> g_capture{0};  // 0 idle, 1 requested (starts at next frame), 2 recording
int g_capture_id = 0, g_capture_seq = 0;
int g_capture_more = 0;  // further consecutive frames to capture
FILE* g_capture_file = nullptr;
uint32_t g_last_vi_addr = 0;
std::set<uint64_t> g_shots;

const char* kShader = R"(
// ---- TEV ubershader: interprets the game's TEV configuration per draw ----
cbuffer Tev : register(b0) {
    int4 stg[16]; float4 treg[4]; float4 kon[4]; int4 swp[4]; int4 misc;
    int4 ind[16]; int4 indm[6]; int4 inds[4]; int4 indmisc; float4 tsize[8];
    int4 qsrc[2]; int4 uvc;
};
Texture2D t0 : register(t0); Texture2D t1 : register(t1); Texture2D t2 : register(t2); Texture2D t3 : register(t3);
Texture2D t4 : register(t4); Texture2D t5 : register(t5); Texture2D t6 : register(t6); Texture2D t7 : register(t7);
SamplerState s0 : register(s0); SamplerState s1 : register(s1); SamplerState s2 : register(s2); SamplerState s3 : register(s3);
SamplerState s4 : register(s4); SamplerState s5 : register(s5); SamplerState s6 : register(s6); SamplerState s7 : register(s7);
struct V {
    float4 p : POSITION; float4 c0 : COLOR0; float4 c1 : COLOR1;
    float2 u0 : TEXCOORD0; float2 u1 : TEXCOORD1; float2 u2 : TEXCOORD2; float2 u3 : TEXCOORD3;
    float2 u4 : TEXCOORD4; float2 u5 : TEXCOORD5; float2 u6 : TEXCOORD6; float2 u7 : TEXCOORD7;
    float3 n : NORMAL; float3 vp : VIEWPOS;
};
struct P {
    float4 p : SV_Position; float4 c0 : COLOR0; float4 c1 : COLOR1;
    float2 u0 : TEXCOORD0; float2 u1 : TEXCOORD1; float2 u2 : TEXCOORD2; float2 u3 : TEXCOORD3;
    float2 u4 : TEXCOORD4; float2 u5 : TEXCOORD5; float2 u6 : TEXCOORD6; float2 u7 : TEXCOORD7;
    float3 n : NORMAL; float3 vp : VIEWPOS;
};
P vs(V v) {
    P o; o.p = v.p; o.c0 = v.c0; o.c1 = v.c1;
    o.u0 = v.u0; o.u1 = v.u1; o.u2 = v.u2; o.u3 = v.u3; o.u4 = v.u4; o.u5 = v.u5; o.u6 = v.u6; o.u7 = v.u7;
    o.n = v.n; o.vp = v.vp;
    return o;
}
// ---- per-pixel lighting (Lighting = Enhanced): the GX light model of gx.cpp (light_sum, color_finish) ----
cbuffer Lit : register(b4) {
    int4 lctl; int4 lactl; float4 lmat[2]; float4 lamb[2];
    float4 lcol[8]; float4 lpos[8]; float4 ldir[8]; float4 lspec[8]; float4 la[8]; float4 lk[8];
};
float4 light_sum(int ctl, float3 P, float3 N) {
    int mask = ((ctl >> 2) & 15) | ((ctl >> 7) & 0xF0);
    int dfn = (ctl >> 7) & 3;
    bool atten = (ctl >> 9) & 1, spot = (ctl >> 10) & 1;
    float4 acc = float4(0, 0, 0, 0);
    [loop] for (int i = 0; i < 8; i++) {
        if (!(mask & (1 << i))) continue;
        float3 dir;
        float att = 1;
        if (atten && !spot) {  // specular
            dir = lspec[i].xyz;
            float h = dot(N, dir) >= 0 ? max(0, dot(N, ldir[i].xyz)) : 0;
            att = max(0, la[i].x + la[i].y * h + la[i].z * h * h) / max(1e-6, lk[i].x + lk[i].y * h + lk[i].z * h * h);
        } else {
            float3 d = lpos[i].xyz - P;
            float d2 = dot(d, d), dist = sqrt(d2);
            dir = dist > 0 ? d / dist : float3(0, 0, 0);
            if (atten) {  // spot: angular falloff over distance falloff
                float c = max(0, dot(dir, ldir[i].xyz));
                att = max(0, la[i].x + la[i].y * c + la[i].z * c * c) / max(1e-6, lk[i].x + lk[i].y * dist + lk[i].z * d2);
            }
        }
        float diff = 1;
        if (dfn) { float nd = dot(N, dir); diff = dfn == 2 ? max(0, nd) : nd; }
        acc += lcol[i] * diff * att;
    }
    return acc;
}
float4 ppl_channel(int ch, float4 vc, float3 P, float3 N) {
    int cc = ch ? lctl.z : lctl.y, ac = ch ? lactl.y : lactl.x;
    float4 matr = lmat[ch], ambr = lamb[ch];
    float4 mat = (cc & 1) ? vc : matr, amat = (ac & 1) ? vc : matr;
    float4 o;
    float4 lc = float4(0, 0, 0, 0);
    if (cc & 2) {
        lc = light_sum(cc, P, N);
        float4 amb = ((cc >> 6) & 1) ? vc : ambr;
        o.rgb = mat.rgb * saturate(amb.rgb + lc.rgb);
    } else {
        o.rgb = mat.rgb;
    }
    if (ac & 2) {
        float l = ((cc & 2) && ((cc ^ ac) & 0x7FBC) == 0) ? lc.a : light_sum(ac, P, N).a;
        float4 amb = ((ac >> 6) & 1) ? vc : ambr;
        o.a = amat.a * saturate(amb.a + l);
    } else {
        o.a = amat.a;
    }
    return o;
}
float4 sample_map(int m, float2 uv) {
    switch (m) {
    case 0: return t0.Sample(s0, uv); case 1: return t1.Sample(s1, uv); case 2: return t2.Sample(s2, uv);
    case 3: return t3.Sample(s3, uv); case 4: return t4.Sample(s4, uv); case 5: return t5.Sample(s5, uv);
    case 6: return t6.Sample(s6, uv); default: return t7.Sample(s7, uv);
    }
}
float4 sample_map_lod0(int m, float2 uv) {  // for lookups in varying control flow (no implicit derivatives)
    switch (m) {
    case 0: return t0.SampleLevel(s0, uv, 0); case 1: return t1.SampleLevel(s1, uv, 0); case 2: return t2.SampleLevel(s2, uv, 0);
    case 3: return t3.SampleLevel(s3, uv, 0); case 4: return t4.SampleLevel(s4, uv, 0); case 5: return t5.SampleLevel(s5, uv, 0);
    case 6: return t6.SampleLevel(s6, uv, 0); default: return t7.SampleLevel(s7, uv, 0);
    }
}
float2 raw_coord(P i, int c) {
    switch (c) {
    case 0: return i.u0; case 1: return i.u1; case 2: return i.u2; case 3: return i.u3;
    case 4: return i.u4; case 5: return i.u5; case 6: return i.u6; default: return i.u7;
    }
}
float2 coord(P i, int c) {
    if (c >= indmisc.y) return float2(0, 0);  // texcoords beyond the texgen count are 0 (vertex data unset)
    float2 uv = raw_coord(i, c);
    int q = qsrc[c >> 2][c & 3];
    if (q >= 0) {  // projective texgen: divide by q per pixel
        float2 qq = raw_coord(i, q >> 1);
        float w = (q & 1) ? qq.y : qq.x;
        if (abs(w) > 1e-6) uv /= w;
    }
    return uv;
}
float4 swz(float4 v, int t) { int4 s = swp[t]; return float4(v[s.x], v[s.y], v[s.z], v[s.w]); }
float frac8(int s) { return s == 0 ? 1.0 : (8 - s) / 8.0; }
float3 konst_c(int s) {
    if (s < 8) return frac8(s).xxx;
    if (s < 12) return float3(0, 0, 0);
    if (s < 16) return kon[s - 12].rgb;
    int k = s & 3, ch = (s - 16) >> 2;
    return kon[k][ch].xxx;
}
float konst_a(int s) {
    if (s < 8) return frac8(s);
    if (s < 16) return 0;
    return kon[s & 3][(s - 16) >> 2];
}
float3 cin(int s, float4 r0, float4 r1, float4 r2, float4 r3, float4 tex, float4 ras, float3 k) {
    switch (s) {
    case 0: return r0.rgb; case 1: return r0.aaa; case 2: return r1.rgb; case 3: return r1.aaa;
    case 4: return r2.rgb; case 5: return r2.aaa; case 6: return r3.rgb; case 7: return r3.aaa;
    case 8: return tex.rgb; case 9: return tex.aaa; case 10: return ras.rgb; case 11: return ras.aaa;
    case 12: return float3(1, 1, 1); case 13: return float3(0.5, 0.5, 0.5); case 14: return k; default: return float3(0, 0, 0);
    }
}
float ain(int s, float4 r0, float4 r1, float4 r2, float4 r3, float4 tex, float4 ras, float k) {
    switch (s) {
    case 0: return r0.a; case 1: return r1.a; case 2: return r2.a; case 3: return r3.a;
    case 4: return tex.a; case 5: return ras.a; case 6: return k; default: return 0;
    }
}
uint3 q8(float3 v) { return (uint3)round(saturate(v) * 255); }
float3 tev_compare_c(int mode, float3 a, float3 b, float3 c) {
    uint3 A = q8(a), B = q8(b);
    uint ar = A.r, br = B.r, ag = A.g * 256 + A.r, bg = B.g * 256 + B.r;
    uint ab = A.b * 65536 + ag, bb = B.b * 65536 + bg;
    switch (mode) {
    case 0: return ar > br ? c : float3(0, 0, 0);  case 1: return ar == br ? c : float3(0, 0, 0);
    case 2: return ag > bg ? c : float3(0, 0, 0);  case 3: return ag == bg ? c : float3(0, 0, 0);
    case 4: return ab > bb ? c : float3(0, 0, 0);  case 5: return ab == bb ? c : float3(0, 0, 0);
    case 6: return float3(A.r > B.r ? c.r : 0, A.g > B.g ? c.g : 0, A.b > B.b ? c.b : 0);
    default: return float3(A.r == B.r ? c.r : 0, A.g == B.g ? c.g : 0, A.b == B.b ? c.b : 0);
    }
}
float tev_compare_a(int mode, float3 ca, float3 cb, float a, float b, float c) {
    uint A = (uint)round(saturate(a) * 255), B = (uint)round(saturate(b) * 255);
    if (mode >= 6) return mode == 6 ? (A > B ? c : 0) : (A == B ? c : 0);
    return tev_compare_c(mode, ca, cb, float3(c, c, c)).x;  // packed compares use the colour inputs
}
float bias_of(int b) { return b == 1 ? 0.5 : b == 2 ? -0.5 : 0; }
float scale_of(int s) { return s == 1 ? 2 : s == 2 ? 4 : s == 3 ? 0.5 : 1; }
bool acmp(int f, float a, float r) {
    switch (f) {
    case 0: return false; case 1: return a < r; case 2: return abs(a - r) < 0.002; case 3: return a <= r + 0.001;
    case 4: return a > r; case 5: return abs(a - r) >= 0.002; case 6: return a + 0.001 >= r; default: return true;
    }
}
// Dual-source output: o0 is stored in the EFB (alpha may be the GXSetDstAlpha constant),
// o1.a carries the TEV alpha that blending uses as the source-alpha factor.
struct PO { float4 o0 : SV_Target0; float4 o1 : SV_Target1; };
// Indirect wrap sizes in texels (IND_CMD sw/tw): 0 off, 256, 128, 64, 32, 16, 6 = zero.
int ind_wrap(int c, int w) {
    if (w == 0) return c;
    if (w >= 6) return 0;
    int m = (256 >> (w - 1)) * 128;
    return ((c % m) + m) % m;
}
PO ps(P i) {
    float4 r0 = treg[0], r1 = treg[1], r2 = treg[2], r3 = treg[3];
    float4 rc0 = i.c0, rc1 = i.c1;  // rasterized colour channels
    if (lctl.x) {  // per-pixel lighting
        float3 N = length(i.n) > 1e-6 ? normalize(i.n) : float3(0, 0, 1);
        if (lctl.x & 1) rc0 = ppl_channel(0, i.c0, i.vp, N);
        if (lctl.x & 2) rc1 = ppl_channel(1, i.c1, i.vp, N);
    }
    int stages = misc.x;
    // Texel remap (e.g. the game un-tiling Bink video planes): the indirect map and the direct texture are
    // addressed by separate texcoords whose tile boundaries differ by a sliver; a sample in it took the
    // neighbouring tile's offset (dashed lines). Remap stages look the indirect map up at the point where the
    // direct coordinate is the centre of its texel, so both always refer to the same texel. Screen-space
    // derivatives of every texcoord, taken here in uniform control flow:
    float2 dU[8], dV[8];
    if (indmisc.z) {
        [unroll] for (int t = 0; t < 8; t++) { float2 c = coord(i, t); dU[t] = ddx(c); dV[t] = ddy(c); }
    } else {
        [unroll] for (int t = 0; t < 8; t++) { dU[t] = float2(0, 0); dV[t] = float2(0, 0); }
    }
    // Indirect lookups: each indirect stage samples its map; A, B, G (0-255) form the offset vector.
    int3 itex[4] = {int3(0, 0, 0), int3(0, 0, 0), int3(0, 0, 0), int3(0, 0, 0)};
    [loop] for (int k = 0; k < indmisc.x; k++) {
        int4 is = inds[k];
        float2 iuv = coord(i, is.y) / float2(1 << is.z, 1 << is.w);
        float4 it = sample_map(is.x, iuv);
        itex[k] = int3(round(it.a * 255), round(it.b * 255), round(it.g * 255));
    }
    int2 tevcoord = int2(0, 0);  // fixed point, 1/128 texel (carried for "add previous")
    [loop] for (int s = 0; s < stages; s++) {
        int ce = stg[s].x, ae = stg[s].y, ord = stg[s].z, ks = stg[s].w;
        float4 tex = float4(1, 1, 1, 1);
        float2 suv = coord(i, (ord >> 3) & 7);
        int icmd = ind[s].x;
        int mid = (icmd >> 9) & 15, sw = (icmd >> 13) & 7, tw = (icmd >> 16) & 7, fb = (icmd >> 20) & 1, bs = (icmd >> 7) & 3;
        float2 dim = tsize[ord & 7].xy;
        if (mid != 0 || sw != 0 || tw != 0 || fb != 0 || bs != 0) {
            int fmt = (icmd >> 2) & 3;
            int3 raw = itex[icmd & 3];
            if (indmisc.z) {  // texel remap: indirect lookup at the centre of the direct texel (see above)
                int dc = (ord >> 3) & 7;
                int4 is = inds[icmd & 3];
                float2 d = suv, c = (floor(d * dim) + 0.5) / dim, a = dU[dc], b = dV[dc];
                float det = a.x * b.y - a.y * b.x;
                if (abs(det) > 1e-30) {
                    float2 delta = c - d;
                    float2 o = float2(delta.x * b.y - delta.y * b.x, a.x * delta.y - a.y * delta.x) / det;  // screen offset
                    float2 iuv = (coord(i, is.y) + dU[is.y] * o.x + dV[is.y] * o.y) / float2(1 << is.z, 1 << is.w);
                    float4 it = sample_map_lod0(is.x, iuv);
                    int3 fixed_ = int3(round(it.a * 255), round(it.b * 255), round(it.g * 255));
                    if (indmisc.w && any(fixed_ != raw)) {  // WL_DEBUG_REMAP: show where the plain lookup was wrong
                        PO dbg; dbg.o0 = float4(1, 0, 0, 1); dbg.o1 = float4(0, 0, 0, 1);
                        return dbg;
                    }
                    raw = fixed_;
                }
            }
            int3 ic = raw & (fmt == 0 ? 255 : fmt == 1 ? 31 : fmt == 2 ? 15 : 7);
            int bias = (icmd >> 4) & 7, bv = fmt == 0 ? -128 : 1;
            if (bias & 1) ic.x += bv;
            if (bias & 2) ic.y += bv;
            if (bias & 4) ic.z += bv;
            int2 trans = int2(0, 0);
            if (mid >= 1 && mid <= 3) {  // static matrix: S0.10 x offsets -> S17.7, then 2^(scale-17)
                int4 m0 = indm[(mid - 1) * 2], m1 = indm[(mid - 1) * 2 + 1];
                trans = int2(m0.x * ic.x + m0.y * ic.y + m0.z * ic.z, m1.x * ic.x + m1.y * ic.y + m1.z * ic.z) >> 3;
                int sh = m0.w - 17;
                trans = sh >= 0 ? (trans << sh) : (trans >> (-sh));
            }
            int2 fp = int2(floor(suv * dim * 128));
            int2 wrapped = int2(ind_wrap(fp.x, sw), ind_wrap(fp.y, tw));
            tevcoord = (fb ? tevcoord : int2(0, 0)) + wrapped + trans;
            suv = (float2(tevcoord)) / (dim * 128);
        } else {
            tevcoord = int2(floor(suv * dim * 128));
        }
        if ((ord >> 6) & 1) tex = swz(sample_map(ord & 7, suv), (ae >> 2) & 3);
        int chan = (ord >> 7) & 7;
        float4 ras = chan == 0 ? rc0 : chan == 1 ? rc1 : float4(0, 0, 0, 0);
        ras = swz(saturate(ras), ae & 3);
        float3 kc = konst_c(ks & 31);
        float ka = konst_a((ks >> 5) & 31);
        // colour combiner
        float3 a = saturate(cin((ce >> 12) & 15, r0, r1, r2, r3, tex, ras, kc));
        float3 b = saturate(cin((ce >> 8) & 15, r0, r1, r2, r3, tex, ras, kc));
        float3 c = saturate(cin((ce >> 4) & 15, r0, r1, r2, r3, tex, ras, kc));
        float3 d = cin(ce & 15, r0, r1, r2, r3, tex, ras, kc);
        int cb = (ce >> 16) & 3, cop = (ce >> 18) & 1, ccl = (ce >> 19) & 1, csc = (ce >> 20) & 3, cdst = (ce >> 22) & 3;
        float3 cres;
        if (cb == 3) cres = d + tev_compare_c((csc << 1) | cop, a, b, c);
        else {
            float3 l = a * (1 - c) + b * c;
            cres = ((cop ? d - l : d + l) + bias_of(cb)) * scale_of(csc);
        }
        cres = ccl ? saturate(cres) : clamp(cres, -4, 4);
        // alpha combiner
        float aa = saturate(ain((ae >> 13) & 7, r0, r1, r2, r3, tex, ras, ka));
        float ab = saturate(ain((ae >> 10) & 7, r0, r1, r2, r3, tex, ras, ka));
        float ac = saturate(ain((ae >> 7) & 7, r0, r1, r2, r3, tex, ras, ka));
        float ad = ain((ae >> 4) & 7, r0, r1, r2, r3, tex, ras, ka);
        int abias = (ae >> 16) & 3, aop = (ae >> 18) & 1, acl = (ae >> 19) & 1, asc = (ae >> 20) & 3, adst = (ae >> 22) & 3;
        float ares;
        if (abias == 3) ares = ad + tev_compare_a((asc << 1) | aop, a, b, aa, ab, ac);
        else {
            float l = aa * (1 - ac) + ab * ac;
            ares = ((aop ? ad - l : ad + l) + bias_of(abias)) * scale_of(asc);
        }
        ares = acl ? saturate(ares) : clamp(ares, -4, 4);
        if (cdst == 0) r0.rgb = cres; else if (cdst == 1) r1.rgb = cres; else if (cdst == 2) r2.rgb = cres; else r3.rgb = cres;
        if (adst == 0) r0.a = ares; else if (adst == 1) r1.a = ares; else if (adst == 2) r2.a = ares; else r3.a = ares;
    }
    float4 o = saturate(r0);
    int comp0 = misc.y & 7, comp1 = (misc.y >> 3) & 7, logic = (misc.y >> 6) & 3;
    float ref0 = (misc.z & 255) / 255.0, ref1 = ((misc.z >> 8) & 255) / 255.0;
    bool a0 = acmp(comp0, o.a, ref0), a1 = acmp(comp1, o.a, ref1), ok;
    if (logic == 0) ok = a0 && a1; else if (logic == 1) ok = a0 || a1; else if (logic == 2) ok = a0 != a1; else ok = a0 == a1;
    if (!ok) discard;
    PO r;
    r.o1 = float4(0, 0, 0, o.a);
    if (misc.w & 0x100) o.a = (misc.w & 255) / 255.0;  // GXSetDstAlpha: EFB stores a constant alpha
    r.o0 = o;
    return r;
}
// ---- blit ----
cbuffer B : register(b1) { float4 rect; };
struct Q { float4 p : SV_Position; float2 uv : TEXCOORD; };
Q blit_vs(uint id : SV_VertexID) {
    Q o; float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = rect.xy + t * rect.zw;
    return o;
}
float4 blit_ps(Q i) : SV_Target { return float4(t0.Sample(s0, i.uv).rgb, 1); }
// ---- UIUpscaling: AMD FidelityFX Super Resolution 1 (EASU + RCAS), applied once to HUD textures ----
// Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved. MIT licence (see THIRD_PARTY_NOTICES.md).
// Ported from ffx_fsr1.h (32-bit float paths), extended to RGBA: colour is premultiplied by alpha and
// alpha is filtered with the same weights, so transparent edges get no dark fringes.
cbuffer Fsr : register(b6) { uint4 fc0; uint4 fc1; uint4 fc2; uint4 fc3; uint4 rcon; };
float aprx_lo_rcp(float a) { return asfloat(0x7ef07ebbu - asuint(a)); }
float aprx_lo_rsq(float a) { return asfloat(0x5f347d74u - (asuint(a) >> 1)); }
float aprx_med_rcp(float a) { float b = asfloat(0x7ef19fffu - asuint(a)); return b * (-b * a + 2.0); }
void easu_tap(inout float4 aC, inout float aW, float2 off, float2 dir, float2 len, float lob, float clp, float4 c) {
    float2 v;
    v.x = (off.x * (dir.x)) + (off.y * dir.y);
    v.y = (off.x * (-dir.y)) + (off.y * dir.x);
    v *= len;
    float d2 = min(v.x * v.x + v.y * v.y, clp);
    float wB = (2.0 / 5.0) * d2 + -1.0;
    float wA = lob * d2 + -1.0;
    wB *= wB;
    wA *= wA;
    wB = (25.0 / 16.0) * wB + -(25.0 / 16.0 - 1.0);
    float w = wB * wA;
    aC += c * w;
    aW += w;
}
void easu_set(inout float2 dir, inout float len, float w, float lA, float lB, float lC, float lD, float lE) {
    float dc = lD - lC, cb = lC - lB;
    float lenX = aprx_lo_rcp(max(abs(dc), abs(cb)));
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = saturate(abs(dirX) * lenX);
    lenX *= lenX;
    len += lenX * w;
    float ec = lE - lC, ca = lC - lA;
    float lenY = aprx_lo_rcp(max(abs(ec), abs(ca)));
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = saturate(abs(dirY) * lenY);
    lenY *= lenY;
    len += lenY * w;
}
float4 easu_ps(Q q) : SV_Target {  // input t0 (RGBA8, straight alpha), output premultiplied RGBA16F
    float2 pp = float2(uint2(q.p.xy)) * asfloat(fc0.xy) + asfloat(fc0.zw);
    float2 fp = floor(pp);
    pp -= fp;
    float2 p0 = fp * asfloat(fc1.xy) + asfloat(fc1.zw);
    float2 p1 = p0 + asfloat(fc2.xy), p2 = p0 + asfloat(fc2.zw), p3 = p0 + asfloat(fc3.xy);
    float4 bczzA = t0.GatherAlpha(s0, p0), ijfeA = t0.GatherAlpha(s0, p1), klhgA = t0.GatherAlpha(s0, p2), zzonA = t0.GatherAlpha(s0, p3);
    float4 bczzR = t0.GatherRed(s0, p0) * bczzA, bczzG = t0.GatherGreen(s0, p0) * bczzA, bczzB = t0.GatherBlue(s0, p0) * bczzA;
    float4 ijfeR = t0.GatherRed(s0, p1) * ijfeA, ijfeG = t0.GatherGreen(s0, p1) * ijfeA, ijfeB = t0.GatherBlue(s0, p1) * ijfeA;
    float4 klhgR = t0.GatherRed(s0, p2) * klhgA, klhgG = t0.GatherGreen(s0, p2) * klhgA, klhgB = t0.GatherBlue(s0, p2) * klhgA;
    float4 zzonR = t0.GatherRed(s0, p3) * zzonA, zzonG = t0.GatherGreen(s0, p3) * zzonA, zzonB = t0.GatherBlue(s0, p3) * zzonA;
    float4 bczzL = bczzB * 0.5 + (bczzR * 0.5 + bczzG);
    float4 ijfeL = ijfeB * 0.5 + (ijfeR * 0.5 + ijfeG);
    float4 klhgL = klhgB * 0.5 + (klhgR * 0.5 + klhgG);
    float4 zzonL = zzonB * 0.5 + (zzonR * 0.5 + zzonG);
    float bL = bczzL.x, cL = bczzL.y, iL = ijfeL.x, jL = ijfeL.y, fL = ijfeL.z, eL = ijfeL.w;
    float kL = klhgL.x, lL = klhgL.y, hL = klhgL.z, gL = klhgL.w, oL = zzonL.z, nL = zzonL.w;
    float2 dir = float2(0, 0);
    float len = 0;
    easu_set(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);
    easu_set(dir, len, pp.x * (1.0 - pp.y), cL, fL, gL, hL, kL);
    easu_set(dir, len, (1.0 - pp.x) * pp.y, fL, iL, jL, kL, nL);
    easu_set(dir, len, pp.x * pp.y, gL, jL, kL, lL, oL);
    float2 dir2 = dir * dir;
    float dirR = dir2.x + dir2.y;
    bool zro = dirR < (1.0 / 32768.0);
    dirR = aprx_lo_rsq(dirR);
    dirR = zro ? 1.0 : dirR;
    dir.x = zro ? 1.0 : dir.x;
    dir *= dirR;
    len = len * 0.5;
    len *= len;
    float stretch = (dir.x * dir.x + dir.y * dir.y) * aprx_lo_rcp(max(abs(dir.x), abs(dir.y)));
    float2 len2 = float2(1.0 + (stretch - 1.0) * len, 1.0 + -0.5 * len);
    float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
    float clp = aprx_lo_rcp(lob);
    float4 cf = float4(ijfeR.z, ijfeG.z, ijfeB.z, ijfeA.z), cg = float4(klhgR.w, klhgG.w, klhgB.w, klhgA.w);
    float4 cj = float4(ijfeR.y, ijfeG.y, ijfeB.y, ijfeA.y), ck = float4(klhgR.x, klhgG.x, klhgB.x, klhgA.x);
    float4 min4 = min(min(cf, min(cg, cj)), ck), max4 = max(max(cf, max(cg, cj)), ck);
    float4 aC = float4(0, 0, 0, 0);
    float aW = 0;
    easu_tap(aC, aW, float2( 0.0, -1.0) - pp, dir, len2, lob, clp, float4(bczzR.x, bczzG.x, bczzB.x, bczzA.x));  // b
    easu_tap(aC, aW, float2( 1.0, -1.0) - pp, dir, len2, lob, clp, float4(bczzR.y, bczzG.y, bczzB.y, bczzA.y));  // c
    easu_tap(aC, aW, float2(-1.0,  1.0) - pp, dir, len2, lob, clp, float4(ijfeR.x, ijfeG.x, ijfeB.x, ijfeA.x));  // i
    easu_tap(aC, aW, float2( 0.0,  1.0) - pp, dir, len2, lob, clp, cj);                                          // j
    easu_tap(aC, aW, float2( 0.0,  0.0) - pp, dir, len2, lob, clp, cf);                                          // f
    easu_tap(aC, aW, float2(-1.0,  0.0) - pp, dir, len2, lob, clp, float4(ijfeR.w, ijfeG.w, ijfeB.w, ijfeA.w));  // e
    easu_tap(aC, aW, float2( 1.0,  1.0) - pp, dir, len2, lob, clp, ck);                                          // k
    easu_tap(aC, aW, float2( 2.0,  1.0) - pp, dir, len2, lob, clp, float4(klhgR.y, klhgG.y, klhgB.y, klhgA.y));  // l
    easu_tap(aC, aW, float2( 2.0,  0.0) - pp, dir, len2, lob, clp, float4(klhgR.z, klhgG.z, klhgB.z, klhgA.z));  // h
    easu_tap(aC, aW, float2( 1.0,  0.0) - pp, dir, len2, lob, clp, cg);                                          // g
    easu_tap(aC, aW, float2( 1.0,  2.0) - pp, dir, len2, lob, clp, float4(zzonR.z, zzonG.z, zzonB.z, zzonA.z));  // o
    easu_tap(aC, aW, float2( 0.0,  2.0) - pp, dir, len2, lob, clp, float4(zzonR.w, zzonG.w, zzonB.w, zzonA.w));  // n
    return min(max4, max(min4, aC * (1.0 / aW)));
}
float4 rcas_ps(Q q) : SV_Target {  // input t0: premultiplied EASU output; output straight-alpha RGBA8
    int2 sp = int2(q.p.xy);
    float4 ee = t0.Load(int3(sp, 0));
    float3 b = t0.Load(int3(sp + int2(0, -1), 0)).rgb, d = t0.Load(int3(sp + int2(-1, 0), 0)).rgb, e = ee.rgb;
    float3 f = t0.Load(int3(sp + int2(1, 0), 0)).rgb, h = t0.Load(int3(sp + int2(0, 1), 0)).rgb;
    float3 mn4 = min(min(b, min(d, f)), h), mx4 = max(max(b, max(d, f)), h);
    float2 peakC = float2(1.0, -1.0 * 4.0);
    float3 hitMin = min(mn4, e) * (1.0 / (4.0 * mx4));
    float3 hitMax = (peakC.x - max(mx4, e)) * (1.0 / (4.0 * mn4 + peakC.y));
    float3 lobeRGB = max(-hitMin, hitMax);
    float lobe = max(-(0.25 - (1.0 / 16.0)), min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * asfloat(rcon.x);
    float rcpL = aprx_med_rcp(4.0 * lobe + 1.0);
    float3 pix = (lobe * b + lobe * d + lobe * h + lobe * f + e) * rcpL;
    float a = saturate(ee.a);
    return a > (0.5 / 255.0) ? float4(saturate(pix / a), a) : float4(0, 0, 0, 0);
}
// ---- ambient occlusion (Lighting = Enhanced): from the EFB depth, at half resolution ----
cbuffer AOc : register(b5) { float4 aop0; float4 aop1; float4 aodim; float4 aodir; };
// aop0 = p0..p3, aop1 = p4, p5, depth min, depth max (perspective projection of the scene);
// aodim = EFB size (pixels), sample radius (pixels), strength; aodir = blur step, half-res size
Texture2D<float> aoz : register(t8);
Texture2D<float> aot : register(t9);
float3 ao_view(int2 c) {  // view-space position of EFB pixel c (inverse of gx.cpp project())
    float d = aoz.Load(int3(c, 0));
    float ndc = (d - aop1.z) / (aop1.w - aop1.z);
    float vz = aop1.y / (1 - ndc - aop1.x);
    float2 n = float2((c.x + 0.5) / aodim.x * 2 - 1, 1 - (c.y + 0.5) / aodim.y * 2);
    return float3((n.x * -vz - aop0.y * vz) / aop0.x, (n.y * -vz - aop0.w * vz) / aop0.z, vz);
}
float ao_ps(Q q) : SV_Target {
    int2 fc = int2(q.p.xy) * 2;
    float d = aoz.Load(int3(fc, 0));
    if (d >= 0.99999 || d <= 0.00001) return 1;  // sky / nothing drawn
    float3 P = ao_view(fc);
    int2 lim = int2(aodim.xy) - 1;
    float3 n = normalize(cross(ao_view(min(fc + int2(0, 2), lim)) - P, ao_view(min(fc + int2(2, 0), lim)) - P));
    if (dot(n, -P) < 0) n = -n;
    float rot = frac(52.9829189 * frac(dot(q.p.xy, float2(0.06711056, 0.00583715)))) * 6.2831853;
    float R = 0.04 * abs(P.z), occ = 0;
    [unroll] for (int k = 0; k < 12; k++) {
        float a = rot + k * 2.3999632, r = aodim.z * sqrt((k + 0.5) / 12.0);
        int2 sc = clamp(fc + int2(cos(a) * r, sin(a) * r), int2(0, 0), lim);
        float3 v = ao_view(sc) - P;
        float vv = dot(v, v);
        occ += max(0, dot(v, n) * rsqrt(vv + 1e-6) - 0.1) * saturate(1 - vv / (R * R));
    }
    return saturate(1 - aodim.w * occ / 12.0);
}
float ao_blur_ps(Q q) : SV_Target {  // depth-aware 7-tap blur along aodir.xy
    int2 hp = int2(q.p.xy), hlim = int2(aodir.zw) - 1;
    float zc = ao_view(hp * 2).z, sum = 0, wsum = 0;
    [unroll] for (int k = -3; k <= 3; k++) {
        int2 h = clamp(hp + k * int2(aodir.xy), int2(0, 0), hlim);
        float z = ao_view(h * 2).z;
        float w = exp(-k * k / 8.0) * saturate(1 - abs(z - zc) / (0.05 * abs(zc) + 1e-3));
        sum += aot.Load(int3(h, 0)) * w;
        wsum += w;
    }
    return wsum > 1e-4 ? sum / wsum : 1;
}
float4 ao_apply_ps(Q q) : SV_Target { float a = aot.SampleLevel(s0, q.uv, 0); return float4(a, a, a, 1); }
// FXAA (Lottes' FXAA 2 style): find the local edge direction from luma, blend along it. Works in
// the XFB's own texel units; samples stay inside the copied picture (rect).
float fxaa_luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }
float3 fxaa_tap(float2 uv) { return t0.SampleLevel(s0, clamp(uv, rect.xy, rect.xy + rect.zw), 0).rgb; }
float4 fxaa_ps(Q i) : SV_Target {
    float2 dim; t0.GetDimensions(dim.x, dim.y);
    float2 px = 1.0 / dim, uv = i.uv;
    float3 rgbM = fxaa_tap(uv);
    float lNW = fxaa_luma(fxaa_tap(uv + float2(-1, -1) * px)), lNE = fxaa_luma(fxaa_tap(uv + float2(1, -1) * px));
    float lSW = fxaa_luma(fxaa_tap(uv + float2(-1, 1) * px)), lSE = fxaa_luma(fxaa_tap(uv + float2(1, 1) * px));
    float lM = fxaa_luma(rgbM);
    float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE)));
    float lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));
    if (lMax - lMin < max(0.0312, lMax * 0.125)) return float4(rgbM, 1);  // no edge here
    float2 dir = float2(-((lNW + lNE) - (lSW + lSE)), (lNW + lSW) - (lNE + lSE));
    float reduce = max((lNW + lNE + lSW + lSE) * (0.25 / 8.0), 1.0 / 128.0);
    float rcp_min = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduce);
    dir = clamp(dir * rcp_min, -8.0, 8.0) * px;
    float3 a = 0.5 * (fxaa_tap(uv + dir * (1.0 / 3.0 - 0.5)) + fxaa_tap(uv + dir * (2.0 / 3.0 - 0.5)));
    float3 b = a * 0.5 + 0.25 * (fxaa_tap(uv - dir * 0.5) + fxaa_tap(uv + dir * 0.5));
    float lB = fxaa_luma(b);
    return float4((lB < lMin || lB > lMax) ? a : b, 1);
}
// ---- EFB copy clear: constant colour + depth over the copy rectangle, masked by the PE write enables ----
cbuffer Cl : register(b3) { float4 clear_col; float4 clear_z; };
struct CLO { float4 c : SV_Target0; float d : SV_Depth; };
CLO clear_ps(Q i) { CLO o; o.c = clear_col; o.d = clear_z.x; return o; }
// ---- EFB copy to texture: convert to the target format, as the texture unit will see it ----
cbuffer Cv : register(b2) { int4 cmode; };  // x = copy format (0-15), y = intensity (RGB->Y) flag, z = depth source,
                                            // w = box size: >1 = native-resolution copy, average w x w EFB pixels per texel
float4 conv_ps(Q i) : SV_Target {
    float4 c;
    if (cmode.w > 1) {
        uint W, H;
        t0.GetDimensions(W, H);
        int2 o = int2(floor(i.uv * float2(W, H) - cmode.w * 0.5 + 0.5));
        float4 sum = 0;
        for (int yy = 0; yy < cmode.w; yy++)
            for (int xx = 0; xx < cmode.w; xx++)
                sum += t0.Load(int3(clamp(o + int2(xx, yy), int2(0, 0), int2(W - 1, H - 1)), 0));
        c = sum / (cmode.w * cmode.w);
    } else {
        c = t0.Sample(s0, i.uv);
    }
    if (cmode.z) {  // Z24 copy: the 24-bit depth split into bytes, then the usual channel selection
        uint z = (uint)round(saturate(c.r) * 16777215.0);
        c = float4((z >> 16) & 255, (z >> 8) & 255, z & 255, 255) / 255.0;
        switch (cmode.x) {
        case 0: return ((z >> 20) & 15) / 15.0;                  // Z4
        case 3: return float4(c.ggg, c.r);                       // Z16 (as IA8: hi byte in alpha)
        case 12: return float4(c.bbb, c.g);                      // Z16L
        default: break;
        }
        int f0 = cmode.x;
        if (f0 == 1 || f0 == 8) return c.rrrr;                   // Z8 / Z8H
        if (f0 == 9) return c.gggg;                              // Z8M
        if (f0 == 10) return c.bbbb;                             // Z8L
        return c;                                                // Z24X8
    }
    float y = dot(c.rgb, float3(0.257, 0.504, 0.098)) + 16.0 / 255.0;
    int f = cmode.x;
    if (cmode.y) {
        if (f == 0 || f == 1) return float4(y, y, y, y);    // I4 / I8
        if (f == 2 || f == 3) return float4(y, y, y, c.a);  // IA4 / IA8
    }
    switch (f) {
    case 0: case 1: case 8: return c.rrrr;               // R4 / R8
    case 2: case 3: return float4(c.rrr, c.a);           // RA4 / RA8
    case 4: return float4(c.rgb, 1);                     // RGB565
    case 7: return c.aaaa;                               // A8
    case 9: return c.gggg;                               // G8
    case 10: return c.bbbb;                              // B8
    case 11: return float4(c.ggg, c.r);                  // RG8
    case 12: return float4(c.bbb, c.g);                  // GB8
    default: return c;                                   // RGB5A3 / RGBA8
    }
}
)";


std::atomic<bool> g_fullscreen{false};

// Borderless fullscreen on the window's monitor, or back to the window (window thread).
void toggle_fullscreen_now(HWND h) {
    static bool full = false;
    static RECT saved{};
    if (!full) {
        GetWindowRect(h, &saved);
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongW(h, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        SetWindowLongW(h, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowPos(h, nullptr, saved.left, saved.top, saved.right - saved.left, saved.bottom - saved.top,
                     SWP_FRAMECHANGED | SWP_NOZORDER | SWP_SHOWWINDOW);
    }
    full = !full;
    g_fullscreen = full;
}

LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (rt::menu::handle_message(h, m, w, l)) return 0;
    if (m == WM_APP_FULLSCREEN) {
        toggle_fullscreen_now(h);
        return 0;
    }
    switch (m) {
    case WM_SETCURSOR:  // no Windows cursor over the game (the game draws its own pointer); shown in the menu
        if (LOWORD(l) == HTCLIENT && !rt::menu::is_open()) {
            SetCursor(nullptr);
            return TRUE;
        }
        return DefWindowProcW(h, m, w, l);
    case WM_MOUSEWHEEL:  // mouse motion: the wheel twists the Wii Remote
        rt::input::on_wheel(GET_WHEEL_DELTA_WPARAM(w));
        return 0;
    case WM_SIZE:
        g_client_w = LOWORD(l) ? LOWORD(l) : 1;
        g_client_h = HIWORD(l) ? HIWORD(l) : 1;
        return 0;
    case WM_SYSKEYDOWN:
        if (w == VK_RETURN && (l & (1 << 29))) {  // Alt+Enter
            PostMessageW(h, WM_APP_FULLSCREEN, 0, 0);
            return 0;
        }
        // Every other Alt+key (and Alt alone) goes to Windows. This must return: a `break` here once fell off
        // the end of the function, which is undefined behaviour, and the build turned it into "toggle fullscreen".
        return DefWindowProcW(h, m, w, l);
    case WM_SYSCOMMAND:
        // Alt on its own would open the window menu: the next key then picks from it (X = Maximize, which is
        // also Twist Right), and the menu holds the keyboard meanwhile. The game window has no use for it.
        // Alt+F4, Alt+Enter and F11 are not affected.
        if ((w & 0xFFF0) == SC_KEYMENU) return 0;
        return DefWindowProcW(h, m, w, l);
    case WM_CLOSE:  // end immediately: running static destructors while the game thread draws would crash
        rt::input::stop_rumble();  // a controller left vibrating would keep going after the process ends
        std::fflush(stdout);
        TerminateProcess(GetCurrentProcess(), 0);
        return 0;
    case WM_TIMER: {
        wchar_t title[256];
        std::string who = rt::portal::current();
        std::wstring wwho(who.begin(), who.end());
        std::swprintf(title, 256, L"Winlanders v" WL_WVERSION L" - %ls   |   Portal: %ls   |   game %u fps   |   display %u Hz",
                      game_name().c_str(),
                      wwho.empty() ? L"(empty)" : wwho.c_str(), fps_game(), fps_vi());
        SetWindowTextW(h, title);
        return 0;
    }
    default: return DefWindowProcW(h, m, w, l);
    }
}

void window_thread(std::atomic<bool>* ready) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
    wc.lpszClassName = L"Winlanders";
    RegisterClassW(&wc);
    const auto& cfg = rt::config::get();
    int ww = cfg.window_width ? cfg.window_width : 1280;
    int wh = cfg.window_height ? cfg.window_height : (int)(ww / g_aspect + 0.5f);
    RECT r{0, 0, ww, wh};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    std::wstring caption = L"Winlanders v" WL_WVERSION L" - " + game_name();
    g_hwnd = CreateWindowW(L"Winlanders", caption.c_str(), WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                           CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr,
                           wc.hInstance, nullptr);
    SetTimer(g_hwnd, 1, 500, nullptr);
    if (cfg.fullscreen) PostMessageW(g_hwnd, WM_APP_FULLSCREEN, 0, 0);
    *ready = true;
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

ID3DBlob* compile(const char* entry, const char* target) {
    ID3DBlob *code = nullptr, *err = nullptr;
    if (FAILED(D3DCompile(kShader, std::strlen(kShader), "gx", nullptr, nullptr, entry, target, 0, 0, &code, &err))) {
        log("video", "shader %s failed: %s", entry, err ? (const char*)err->GetBufferPointer() : "?");
        return nullptr;
    }
    release(err);
    return code;
}

void ensure_backbuffer() {
    int w = g_client_w, h = g_client_h;
    if (g_back_rtv && w == g_back_w && h == g_back_h) return;
    release(g_back_rtv);
    g_swap->ResizeBuffers(0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, g_swap_flags);
    ID3D11Texture2D* bb = nullptr;
    g_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
    g_dev->CreateRenderTargetView(bb, nullptr, &g_back_rtv);
    release(bb);
    g_back_w = w;
    g_back_h = h;
}

const D3D11_BLEND kSrcBlend[8] = {D3D11_BLEND_ZERO,      D3D11_BLEND_ONE,       D3D11_BLEND_DEST_COLOR,
                                  D3D11_BLEND_INV_DEST_COLOR, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA,
                                  D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA};
const D3D11_BLEND kDstBlend[8] = {D3D11_BLEND_ZERO,      D3D11_BLEND_ONE,       D3D11_BLEND_SRC_COLOR,
                                  D3D11_BLEND_INV_SRC_COLOR, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA,
                                  D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA};
D3D11_BLEND alpha_of(D3D11_BLEND b) {  // colour factors are not valid for the alpha channel
    switch (b) {
    case D3D11_BLEND_SRC_COLOR: return D3D11_BLEND_SRC_ALPHA;
    case D3D11_BLEND_INV_SRC_COLOR: return D3D11_BLEND_INV_SRC_ALPHA;
    case D3D11_BLEND_DEST_COLOR: return D3D11_BLEND_DEST_ALPHA;
    case D3D11_BLEND_INV_DEST_COLOR: return D3D11_BLEND_INV_DEST_ALPHA;
    default: return b;
    }
}

ID3D11BlendState* blend_state(const State& s) {
    bool dst_alpha = (s.tev.misc[3] & 0x100) != 0;
    uint32_t key = (s.blend ? 1 : 0) | (s.subtract ? 2 : 0) | s.src << 2 | s.dst << 5 | (s.color_write ? 1 << 8 : 0) |
                   (s.alpha_write ? 1 << 9 : 0) | (dst_alpha ? 1 << 10 : 0) | (uint32_t)(s.logic_op + 1) << 11;
    auto& b = g_blend[key];
    if (b) return b;
    D3D11_BLEND_DESC d{};
    auto& rt = d.RenderTarget[0];
    rt.BlendEnable = s.blend || s.subtract;
    rt.SrcBlend = s.subtract ? D3D11_BLEND_ONE : kSrcBlend[s.src & 7];
    rt.DestBlend = s.subtract ? D3D11_BLEND_ONE : kDstBlend[s.dst & 7];
    rt.BlendOp = s.subtract ? D3D11_BLEND_OP_REV_SUBTRACT : D3D11_BLEND_OP_ADD;
    rt.SrcBlendAlpha = alpha_of(rt.SrcBlend);
    rt.DestBlendAlpha = alpha_of(rt.DestBlend);
    rt.BlendOpAlpha = rt.BlendOp;
    if (s.logic_op >= 0 && s.logic_op != 3) {
        // GX logic ops on a UNORM target: approximate with blending (the same table Dolphin uses
        // when the host has no logic ops). {reverse subtract, src factor, dst factor}
        using B = D3D11_BLEND;
        struct L { bool sub; B src, dst; };
        static const L kLogic[16] = {
            {false, D3D11_BLEND_ZERO, D3D11_BLEND_ZERO},                    // CLEAR
            {false, D3D11_BLEND_DEST_COLOR, D3D11_BLEND_ZERO},              // AND
            {true, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_COLOR},             // AND_REVERSE
            {false, D3D11_BLEND_ONE, D3D11_BLEND_ZERO},                     // COPY
            {true, D3D11_BLEND_DEST_COLOR, D3D11_BLEND_ONE},                // AND_INVERTED
            {false, D3D11_BLEND_ZERO, D3D11_BLEND_ONE},                     // NOOP
            {false, D3D11_BLEND_INV_DEST_COLOR, D3D11_BLEND_INV_SRC_COLOR}, // XOR
            {false, D3D11_BLEND_INV_DEST_COLOR, D3D11_BLEND_ONE},           // OR
            {false, D3D11_BLEND_INV_DEST_COLOR, D3D11_BLEND_INV_SRC_COLOR}, // NOR
            {false, D3D11_BLEND_INV_DEST_COLOR, D3D11_BLEND_ZERO},          // EQUIV
            {false, D3D11_BLEND_INV_DEST_COLOR, D3D11_BLEND_INV_DEST_COLOR},// INVERT
            {false, D3D11_BLEND_ONE, D3D11_BLEND_INV_DEST_ALPHA},           // OR_REVERSE
            {false, D3D11_BLEND_INV_SRC_COLOR, D3D11_BLEND_INV_SRC_COLOR},  // COPY_INVERTED
            {false, D3D11_BLEND_INV_SRC_COLOR, D3D11_BLEND_ONE},            // OR_INVERTED
            {false, D3D11_BLEND_INV_DEST_COLOR, D3D11_BLEND_INV_SRC_COLOR}, // NAND
            {false, D3D11_BLEND_ONE, D3D11_BLEND_ONE},                      // SET
        };
        const L& l = kLogic[s.logic_op & 15];
        rt.BlendEnable = TRUE;
        rt.SrcBlend = l.src;
        rt.DestBlend = l.dst;
        rt.BlendOp = l.sub ? D3D11_BLEND_OP_REV_SUBTRACT : D3D11_BLEND_OP_ADD;
        rt.SrcBlendAlpha = alpha_of(rt.SrcBlend);
        rt.DestBlendAlpha = alpha_of(rt.DestBlend);
        rt.BlendOpAlpha = rt.BlendOp;
    }
    // Source-alpha factors come from the TEV alpha (second output), not the stored alpha.
    auto src1 = [](D3D11_BLEND b) {
        return b == D3D11_BLEND_SRC_ALPHA ? D3D11_BLEND_SRC1_ALPHA
             : b == D3D11_BLEND_INV_SRC_ALPHA ? D3D11_BLEND_INV_SRC1_ALPHA : b;
    };
    rt.SrcBlend = src1(rt.SrcBlend);
    rt.DestBlend = src1(rt.DestBlend);
    rt.SrcBlendAlpha = src1(rt.SrcBlendAlpha);
    rt.DestBlendAlpha = src1(rt.DestBlendAlpha);
    if (dst_alpha) {  // constant destination alpha replaces, it is not blended
        rt.SrcBlendAlpha = D3D11_BLEND_ONE;
        rt.DestBlendAlpha = D3D11_BLEND_ZERO;
        rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    }
    rt.RenderTargetWriteMask = (s.color_write ? 7 : 0) | (s.alpha_write ? 8 : 0);
    g_dev->CreateBlendState(&d, &b);
    return b;
}

ID3D11DepthStencilState* depth_state(const State& s) {
    uint32_t key = (s.z_enable ? 1 : 0) | (s.z_write ? 2 : 0) | s.z_func << 2;
    auto& p = g_depthst[key];
    if (p) return p;
    D3D11_DEPTH_STENCIL_DESC d{};
    d.DepthEnable = s.z_enable || s.z_write;
    d.DepthWriteMask = s.z_write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    d.DepthFunc = s.z_enable ? (D3D11_COMPARISON_FUNC)(D3D11_COMPARISON_NEVER + (s.z_func & 7)) : D3D11_COMPARISON_ALWAYS;
    g_dev->CreateDepthStencilState(&d, &p);
    return p;
}

ID3D11RasterizerState* raster_state(const State& s) {
    auto& p = g_raster[(uint32_t)s.cull];
    if (p) return p;
    D3D11_RASTERIZER_DESC d{};
    d.FillMode = D3D11_FILL_SOLID;
    d.CullMode = s.cull == 1 ? D3D11_CULL_BACK : s.cull == 2 ? D3D11_CULL_FRONT : D3D11_CULL_NONE;
    d.DepthClipEnable = TRUE;
    d.ScissorEnable = TRUE;
    g_dev->CreateRasterizerState(&d, &p);
    return p;
}

ID3D11SamplerState* sampler(const Texture& t) {
    const bool mip = t.levels > 1;
    uint64_t key = t.wrap_s | t.wrap_t << 2 | (t.linear ? 16 : 0);
    if (mip) key |= 32 | (uint64_t)t.min_filter << 6 | (uint64_t)(t.lod_bias & 0xFF) << 9 | (uint64_t)t.min_lod << 17 |
                    (uint64_t)t.max_lod << 25;
    auto& p = g_samplers[key];
    if (p) return p;
    auto mode = [](uint32_t w) {
        return w == 1 ? D3D11_TEXTURE_ADDRESS_WRAP : w == 2 ? D3D11_TEXTURE_ADDRESS_MIRROR : D3D11_TEXTURE_ADDRESS_CLAMP;
    };
    D3D11_SAMPLER_DESC d{};
    if (!mip) {
        d.Filter = t.linear ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT;
        d.MaxLOD = D3D11_FLOAT32_MAX;
    } else {  // GX min filter: base filter (bit 2: linear) and mip filter (2: linear between levels)
        const bool min_lin = (t.min_filter & 4) != 0, mip_lin = (t.min_filter & 3) == 2;
        int f = (min_lin ? 0x10 : 0) | (t.linear ? 0x4 : 0) | (mip_lin ? 0x1 : 0);  // D3D11 filter bits: min, mag, mip
        d.Filter = (D3D11_FILTER)f;
        d.MinLOD = t.min_lod / 16.0f;
        d.MaxLOD = t.max_lod / 16.0f;
        d.MipLODBias = t.lod_bias / 32.0f;
    }
    d.AddressU = mode(t.wrap_s);
    d.AddressV = mode(t.wrap_t);
    d.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    g_dev->CreateSamplerState(&d, &p);
    return p;
}

// Content hash of guest texture / RAM data: four independent 64-bit lanes (xxHash64-style rounds),
// ~8 bytes per cycle, every byte included.
uint64_t hash_bytes(const uint8_t* p, size_t n) {
    constexpr uint64_t k1 = 0x9E3779B185EBCA87ull, k2 = 0xC2B2AE3D27D4EB4Full;
    auto round = [](uint64_t h, uint64_t w) { return std::rotl(h + w * k2, 31) * k1; };
    uint64_t h0 = k1 + k2, h1 = k2, h2 = 0, h3 = 0 - k1;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t w[4];
        std::memcpy(w, p + i, 32);
        h0 = round(h0, w[0]); h1 = round(h1, w[1]); h2 = round(h2, w[2]); h3 = round(h3, w[3]);
    }
    uint64_t h = std::rotl(h0, 1) + std::rotl(h1, 7) + std::rotl(h2, 12) + std::rotl(h3, 18) + n;
    for (; i < n; i++) h = (h ^ p[i]) * k1;
    h ^= h >> 33; h *= k2; h ^= h >> 29;
    return h;
}

// EFB copies to texture: host render-to-texture results, keyed by their RAM address.
struct EfbCopy {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    int w = 0, h = 0;  // host pixels allocated
    // We don't write copies to RAM, so the RAM under a copy keeps whatever was there. If the game
    // later loads an ordinary texture at that address, the RAM changes: the copy is then stale.
    uint32_t ram_bytes = 0;
    uint64_t ram_hash = 0, checked_frame = 0;
    uint64_t version = 0;  // bumped by every copy into it
    // Blur-kernel draws (see blur_source): the copy smoothed over one Wii texel, made on first use per version.
    ID3D11Texture2D* pf_tex = nullptr;
    ID3D11ShaderResourceView* pf_srv = nullptr;
    ID3D11RenderTargetView* pf_rtv = nullptr;
    uint64_t pf_version = ~0ull;
};
std::unordered_map<uint32_t, EfbCopy> g_efb_copies;

// RAM footprint of an EFB copy (texture copy formats: 4/8/16/32 bits per texel).
uint32_t efb_copy_bytes(int fmt, int w, int h) {
    int bits = (fmt == 0) ? 4 : (fmt == 1 || fmt == 7 || fmt == 8 || fmt == 9 || fmt == 10) ? 8 : (fmt == 6) ? 32 : 16;
    return (uint32_t)(((uint64_t)w * h * bits + 7) / 8);
}
uint64_t ram_hash(uint32_t addr, uint32_t bytes) {
    uint32_t va = addr | 0x80000000u;
    if (!bytes || !mem::is_ram(va, bytes)) return 0;
    return hash_bytes(ptr(va), bytes);
}

}  // namespace
void invalidate_bindings();
namespace {
// UIUpscaling: FSR 1 EASU (to a premultiplied RGBA16F target) then RCAS (to the final RGBA8 texture).
// Factor: min(ResolutionScale, 4), reduced until the result is at most 2048 px (fonts: 1024 -> 2048). Called while a
// draw is being submitted; it changes pipeline state, so the bindings are invalidated afterwards.
ID3D11ShaderResourceView* upscale_texture(ID3D11ShaderResourceView* src, UINT w, UINT h) {
    UINT m = std::max(w, h);
    UINT f = (UINT)std::min(kScale, 4);
    while (f > 1 && m * f > 2048) f--;
    if (f < 2) return nullptr;
    UINT ow = w * f, oh = h * f;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = ow;
    td.Height = oh;
    td.MipLevels = td.ArraySize = 1;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    ID3D11Texture2D *mid = nullptr, *out = nullptr;
    ID3D11RenderTargetView *mid_rtv = nullptr, *out_rtv = nullptr;
    ID3D11ShaderResourceView *mid_srv = nullptr, *out_srv = nullptr;
    g_dev->CreateTexture2D(&td, nullptr, &mid);
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    g_dev->CreateTexture2D(&td, nullptr, &out);
    if (!mid || !out) { release(mid); release(out); return nullptr; }
    g_dev->CreateRenderTargetView(mid, nullptr, &mid_rtv);
    g_dev->CreateShaderResourceView(mid, nullptr, &mid_srv);
    g_dev->CreateRenderTargetView(out, nullptr, &out_rtv);
    g_dev->CreateShaderResourceView(out, nullptr, &out_srv);
    // FsrEasuCon (viewport = whole input) and FsrRcasCon (sharpness 0.25 stops)
    auto bits = [](float v) { uint32_t u; std::memcpy(&u, &v, 4); return u; };
    float iw = (float)w, ih = (float)h;
    uint32_t cb[20] = {
        bits(iw / ow), bits(ih / oh), bits(0.5f * iw / ow - 0.5f), bits(0.5f * ih / oh - 0.5f),
        bits(1.0f / iw), bits(1.0f / ih), bits(1.0f / iw), bits(-1.0f / ih),
        bits(-1.0f / iw), bits(2.0f / ih), bits(1.0f / iw), bits(2.0f / ih),
        bits(0.0f), bits(4.0f / ih), 0, 0,
        bits(std::exp2(-0.25f)), 0, 0, 0};
    g_ctx->UpdateSubresource(g_fsr_cb, 0, nullptr, cb, 0, 0);
    float rect[4] = {0, 0, 1, 1};
    g_ctx->UpdateSubresource(g_blit_cb, 0, nullptr, rect, 0, 0);
    ID3D11ShaderResourceView* none = nullptr;
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_ctx->VSSetShader(g_blit_vs, nullptr, 0);
    g_ctx->VSSetConstantBuffers(1, 1, &g_blit_cb);
    g_ctx->PSSetConstantBuffers(6, 1, &g_fsr_cb);
    g_ctx->RSSetState(nullptr);
    g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    g_ctx->OMSetDepthStencilState(nullptr, 0);
    D3D11_VIEWPORT vp{0, 0, (float)ow, (float)oh, 0, 1};
    g_ctx->RSSetViewports(1, &vp);
    g_ctx->PSSetSamplers(0, 1, &g_blit_sampler);
    g_ctx->PSSetShaderResources(0, 1, &none);
    g_ctx->OMSetRenderTargets(1, &mid_rtv, nullptr);
    g_ctx->PSSetShaderResources(0, 1, &src);
    g_ctx->PSSetShader(g_easu_ps, nullptr, 0);
    g_ctx->Draw(3, 0);
    g_ctx->PSSetShaderResources(0, 1, &none);
    g_ctx->OMSetRenderTargets(1, &out_rtv, nullptr);
    g_ctx->PSSetShaderResources(0, 1, &mid_srv);
    g_ctx->PSSetShader(g_rcas_ps, nullptr, 0);
    g_ctx->Draw(3, 0);
    g_ctx->PSSetShaderResources(0, 1, &none);
    release(mid_rtv); release(mid_srv); release(mid);
    release(out_rtv); release(out);
    invalidate_bindings();
    g_tex_upscaled++;
    return out_srv;
}

// Blur kernels: games blur effect buffers (glow) by sampling one EFB copy at several offsets in one
// draw. On the Wii the copy has the Wii's resolution, so those taps blend into a soft halo; our copy has
// the internal resolution and the taps land on a sharp image, showing as separate ghost copies. For such
// draws the copy is bound smoothed over one Wii texel (kScale x kScale texels), which is what each Wii
// tap sees. Made once per copy, on first use.
ID3D11ShaderResourceView* blur_source(EfbCopy& ec) {
    if (ec.pf_version == ec.version && ec.pf_srv) return ec.pf_srv;
    if (!ec.pf_tex) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = ec.w;
        td.Height = ec.h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        g_dev->CreateTexture2D(&td, nullptr, &ec.pf_tex);
        if (!ec.pf_tex) return ec.srv;
        g_dev->CreateShaderResourceView(ec.pf_tex, nullptr, &ec.pf_srv);
        g_dev->CreateRenderTargetView(ec.pf_tex, nullptr, &ec.pf_rtv);
    }
    int cm[4] = {6, 0, 0, kScale};  // RGBA8 pass-through, box of kScale x kScale texels
    g_ctx->UpdateSubresource(g_conv_cb, 0, nullptr, cm, 0, 0);
    float rect[4] = {0, 0, 1, 1};
    g_ctx->UpdateSubresource(g_blit_cb, 0, nullptr, rect, 0, 0);
    ID3D11ShaderResourceView* none = nullptr;
    g_ctx->PSSetShaderResources(0, 1, &none);
    g_ctx->OMSetRenderTargets(1, &ec.pf_rtv, nullptr);
    D3D11_VIEWPORT vp{0, 0, (float)ec.w, (float)ec.h, 0, 1};
    g_ctx->RSSetViewports(1, &vp);
    g_ctx->RSSetState(nullptr);
    g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    g_ctx->OMSetDepthStencilState(nullptr, 0);
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_ctx->VSSetShader(g_blit_vs, nullptr, 0);
    g_ctx->VSSetConstantBuffers(1, 1, &g_blit_cb);
    g_ctx->PSSetShader(g_conv_ps, nullptr, 0);
    g_ctx->PSSetConstantBuffers(2, 1, &g_conv_cb);
    g_ctx->PSSetShaderResources(0, 1, &ec.srv);
    g_ctx->PSSetSamplers(0, 1, &g_blit_sampler);
    g_ctx->Draw(3, 0);
    g_ctx->PSSetShaderResources(0, 1, &none);
    invalidate_bindings();
    ec.pf_version = ec.version;
    return ec.pf_srv;
}

ID3D11ShaderResourceView* texture(const Texture& t) {
    if (auto c = g_efb_copies.find(t.addr); c != g_efb_copies.end()) {
        EfbCopy& ec = c->second;
        if (ec.checked_frame == g_game_frame) return ec.srv;
        ec.checked_frame = g_game_frame;
        if (ram_hash(t.addr, ec.ram_bytes) == ec.ram_hash) return ec.srv;
        // The game wrote something else there since the copy: forget the copy.
        release(ec.srv);
        release(ec.rtv);
        release(ec.tex);
        release(ec.pf_srv);
        release(ec.pf_rtv);
        release(ec.pf_tex);
        g_efb_copies.erase(c);
        g_efb_stale++;
        g_tex_gen++;
    }
    if (!t.width || !t.height || t.width > 1024 || t.height > 1024) return nullptr;
    // UIUpscaling: small 2D textures are kept in a separately keyed, upscaled copy.
    // (fonts are 1024 px atlases; screen-sized images are full-screen pictures, not HUD art)
    const bool up = t.upscale && g_easu_ps && g_rcas_ps && std::max(t.width, t.height) <= 1024 &&
                    !(t.width >= 600 && t.height >= 400);
    // Mip levels follow level 0 in memory, each half the size (block padded like level 0).
    uint32_t levels = up ? 1 : std::max(1u, t.levels);
    uint32_t bytes = 0;
    for (uint32_t l = 0; l < levels; l++)
        bytes += texture_size(t.format, std::max(1u, t.width >> l), std::max(1u, t.height >> l));
    uint32_t va = t.addr | 0x80000000u;
    if (!mem::is_ram(va, bytes)) {  // levels beyond the end of RAM: fall back to level 0 only
        levels = 1;
        bytes = texture_size(t.format, t.width, t.height);
        if (!mem::is_ram(va, bytes)) return nullptr;
    }
    const uint8_t* src = ptr(va);
    uint64_t key = (uint64_t)t.addr << 32 ^ (uint64_t)t.width << 20 ^ (uint64_t)t.height << 8 ^ (uint64_t)t.format ^
                   (uint64_t)t.tlut_key << 40 ^ (up ? 1ull << 63 : 0) ^ (uint64_t)levels << 4;
    // Validate a cached texture against guest memory at most once per game frame: hashing
    // the full texture on every draw was the main cost in 3D scenes.
    auto it = g_tex.find(key);
    // ...and at most every 15 ms: at high frame rates checking every frame would double the work for
    // nothing (at 60 fps frames are 16.7 ms apart, so every frame is still checked).
    static const uint64_t kRecheck = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return (uint64_t)(f.QuadPart * 15 / 1000); }();
    uint64_t now = rt::qpc();
    if (it != g_tex.end() && (it->second.last_frame == g_game_frame || now - it->second.checked < kRecheck)) {
        it->second.last_frame = g_game_frame;
        return it->second.srv;
    }
    uint64_t h = hash_bytes(src, bytes) ^ t.tlut_key;
    if (it != g_tex.end() && it->second.hash == h) {
        it->second.last_frame = g_game_frame;
        it->second.checked = now;
        return it->second.srv;
    }
    std::vector<uint32_t> rgba((size_t)t.width * t.height);
    decode_texture(t.format, t.width, t.height, src, t.tlut, t.tlut_format, rgba.data());
    if (const char* e = std::getenv("WL_DUMP_TEX"); e && std::strtoul(e, nullptr, 16) == t.addr) {  // debug: save as PNG
        std::vector<uint8_t> rgb((size_t)t.width * t.height * 3), al((size_t)t.width * t.height * 3);
        for (size_t i = 0; i < rgba.size(); i++) {
            for (int c = 0; c < 3; c++) rgb[i * 3 + c] = (uint8_t)(rgba[i] >> (8 * c));
            al[i * 3] = al[i * 3 + 1] = al[i * 3 + 2] = (uint8_t)(rgba[i] >> 24);
        }
        char name[96];
        std::snprintf(name, sizeof name, "build/tex_%08X.png", t.addr);
        write_png(name, t.width, t.height, rgb.data());
        std::snprintf(name, sizeof name, "build/tex_%08X_alpha.png", t.addr);
        write_png(name, t.width, t.height, al.data());
    }
    D3D11_TEXTURE2D_DESC d{};
    d.Width = t.width;
    d.Height = t.height;
    d.MipLevels = levels;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_IMMUTABLE;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<std::vector<uint32_t>> mips(levels > 1 ? levels - 1 : 0);
    D3D11_SUBRESOURCE_DATA init[11]{};
    init[0] = {rgba.data(), t.width * 4, 0};
    {
        const uint8_t* p = src + texture_size(t.format, t.width, t.height);
        for (uint32_t l = 1; l < levels && l < 11; l++) {
            uint32_t w = std::max(1u, t.width >> l), h = std::max(1u, t.height >> l);
            mips[l - 1].resize((size_t)w * h);
            decode_texture(t.format, w, h, p, t.tlut, t.tlut_format, mips[l - 1].data());
            init[l] = {mips[l - 1].data(), w * 4, 0};
            p += texture_size(t.format, w, h);
        }
    }
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&d, init, &tex))) return nullptr;
    g_dev->CreateShaderResourceView(tex, nullptr, &srv);
    release(tex);
    if (up)
        if (ID3D11ShaderResourceView* big = upscale_texture(srv, t.width, t.height)) {
            release(srv);
            srv = big;
        }
    if (it != g_tex.end()) release(it->second.srv);
    g_tex[key] = {srv, h, g_game_frame, now};
    g_tex_gen++;
    g_tex_created++;
    static uint64_t last_sweep = 0;
    if (g_game_frame - last_sweep >= 300) {  // evict textures idle for ~10 s
        last_sweep = g_game_frame;
        for (auto e = g_tex.begin(); e != g_tex.end();) {
            if (g_game_frame - e->second.last_frame > kTexIdleFrames) {
                release(e->second.srv);
                e = g_tex.erase(e);
                g_tex_evicted++;
                g_tex_gen++;
            } else {
                ++e;
            }
        }
    }
    return srv;
}

// Saves any 2D texture (RGBA8 or BGRA8) as PNG.
// Capture helper: the EFB depth buffer as a greyscale PNG (depth 0.9..1.0 stretched to black..white).
void save_depth(const char* name) {
    D3D11_TEXTURE2D_DESC d{};
    g_depth->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &st))) return;
    g_ctx->CopyResource(st, g_depth);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(g_ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        std::vector<uint8_t> rgb((size_t)d.Width * d.Height * 3);
        for (UINT y = 0; y < d.Height; y++)
            for (UINT x = 0; x < d.Width; x++) {
                uint32_t v = *(const uint32_t*)((const uint8_t*)m.pData + y * m.RowPitch + x * 4) & 0xFFFFFF;
                float z = v / 16777215.0f;
                uint8_t g = (uint8_t)std::clamp((z - 0.9f) / 0.1f * 255.0f, 0.0f, 255.0f);
                size_t i = ((size_t)y * d.Width + x) * 3;
                rgb[i] = rgb[i + 1] = rgb[i + 2] = g;
            }
        g_ctx->Unmap(st, 0);
        write_png(name, d.Width, d.Height, rgb.data());
    }
    release(st);
}

void save_texture(ID3D11Texture2D* src, const char* name) {
    D3D11_TEXTURE2D_DESC d{};
    src->GetDesc(&d);
    bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &st))) return;
    g_ctx->CopyResource(st, src);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(g_ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        std::vector<uint8_t> rgb((size_t)d.Width * d.Height * 3), alpha((size_t)d.Width * d.Height * 3);
        for (UINT y = 0; y < d.Height; y++)
            for (UINT x = 0; x < d.Width; x++) {
                const uint8_t* p = (const uint8_t*)m.pData + y * m.RowPitch + x * 4;
                size_t i = ((size_t)y * d.Width + x) * 3;
                rgb[i] = p[bgra ? 2 : 0]; rgb[i + 1] = p[1]; rgb[i + 2] = p[bgra ? 0 : 2];
                alpha[i] = alpha[i + 1] = alpha[i + 2] = p[3];
            }
        g_ctx->Unmap(st, 0);
        write_png(name, d.Width, d.Height, rgb.data());
        if (!bgra) {  // EFB/texture captures: alpha channel as a greyscale image next to it
            std::string an = name;
            an.insert(an.size() - 4, "_alpha");
            write_png(an.c_str(), d.Width, d.Height, alpha.data());
        }
        log("video", "saved %s", name);
    }
    release(st);
}

void save_screenshot() {
    ID3D11Texture2D* bb = nullptr;
    g_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
    D3D11_TEXTURE2D_DESC d{};
    bb->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    g_dev->CreateTexture2D(&d, nullptr, &st);
    g_ctx->CopyResource(st, bb);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(g_ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        std::vector<uint8_t> rgb((size_t)d.Width * d.Height * 3);
        for (UINT y = 0; y < d.Height; y++)
            for (UINT x = 0; x < d.Width; x++) {
                const uint8_t* p = (const uint8_t*)m.pData + y * m.RowPitch + x * 4;  // B8G8R8A8
                uint8_t* q = &rgb[((size_t)y * d.Width + x) * 3];
                q[0] = p[2]; q[1] = p[1]; q[2] = p[0];
            }
        g_ctx->Unmap(st, 0);
        char name[64];
        std::snprintf(name, sizeof name, "build/shot_%05llu.png", (unsigned long long)g_frames);
        write_png(name, d.Width, d.Height, rgb.data());
        log("video", "saved %s", name);
    }
    release(st);
    release(bb);
}

}  // namespace

void start_render_thread();
bool init() {
    {
        const auto& cfg = rt::config::get();
        kScale = cfg.resolution_scale;
        kRtW = kEfbWidth * kScale;
        kRtH = kEfbHeight * kScale;
        g_aspect = cfg.widescreen ? 16.0f / 9.0f : 4.0f / 3.0f;
        log("video", "internal resolution %dx%d (%dx), %s", kRtW, kRtH, kScale, cfg.widescreen ? "16:9" : "4:3");
    }
    std::atomic<bool> ready{false};
    std::thread(window_thread, &ready).detach();
    while (!ready) Sleep(1);

    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    // The GPU: the high-performance one (the dedicated card on PCs that also have integrated graphics),
    // or the adapter whose name contains [Advanced] GPU. Falls back to Windows' default adapter.
    {
        IDXGIAdapter1* pick = nullptr;
        IDXGIFactory6* f6 = nullptr;
        if (SUCCEEDED(CreateDXGIFactory2(0, __uuidof(IDXGIFactory6), (void**)&f6))) {
            std::string want = rt::config::get().gpu;
            for (char& c : want) c = (char)std::tolower((unsigned char)c);
            bool any = want.empty() || want == "auto";
            IDXGIAdapter1* a = nullptr;
            for (UINT i = 0; f6->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, __uuidof(IDXGIAdapter1), (void**)&a) == S_OK; i++) {
                DXGI_ADAPTER_DESC1 d{};
                a->GetDesc1(&d);
                char name[128];
                std::snprintf(name, sizeof name, "%ls", d.Description);
                std::string lname = name;
                for (char& c : lname) c = (char)std::tolower((unsigned char)c);
                log("video", "GPU %u: %s, %llu MB%s", i, name, (unsigned long long)(d.DedicatedVideoMemory >> 20),
                    (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? " (software)" : "");
                if (!pick && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && (any || lname.find(want) != std::string::npos)) {
                    pick = a;
                    a->AddRef();
                }
                a->Release();
            }
            if (!pick && !any) log("video", "[Advanced] GPU = %s: no such GPU, using the fastest one", rt::config::get().gpu.c_str());
            if (!pick && !any)
                if (f6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, __uuidof(IDXGIAdapter1), (void**)&pick) != S_OK) pick = nullptr;
            f6->Release();
        }
        HRESULT hr = pick ? D3D11CreateDevice(pick, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &g_dev, nullptr, &g_ctx)
                          : E_FAIL;
        if (FAILED(hr) && FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &g_dev,
                                                   nullptr, &g_ctx))) {
            log("video", "D3D11CreateDevice failed");
            if (pick) pick->Release();
            return false;
        }
        if (pick) pick->Release();
    }
    IDXGIDevice* xdev = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIFactory2* factory = nullptr;
    g_dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xdev);
    xdev->GetAdapter(&adapter);
    {
        DXGI_ADAPTER_DESC d{};
        adapter->GetDesc(&d);
        char name[128];
        std::snprintf(name, sizeof name, "%ls", d.Description);
        g_gpu_name = name;
        log("video", "running on GPU: %s (%llu MB)", name, (unsigned long long)(d.DedicatedVideoMemory >> 20));
    }
    adapter->GetParent(__uuidof(IDXGIFactory2), (void**)&factory);
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
#ifdef WL_HIGHFPS
    {
        IDXGIFactory5* f5 = nullptr;
        BOOL allow = FALSE;
        if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory5), (void**)&f5))) {
            f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof allow);
            f5->Release();
        }
        g_tearing = allow;  // VSync can be switched in the menu: allow tearing whenever the system can
        sd.BufferCount = 3;
        g_swap_flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (g_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
        sd.Flags = g_swap_flags;
    }
#endif
    factory->CreateSwapChainForHwnd(g_dev, g_hwnd, &sd, nullptr, nullptr, &g_swap);
    // Fullscreen is ours (borderless, WM_APP_FULLSCREEN): DXGI must not also act on Alt+Enter.
    factory->MakeWindowAssociation(g_hwnd, DXGI_MWA_NO_ALT_ENTER);
#ifdef WL_HIGHFPS
    if (g_swap) {
        IDXGISwapChain2* sc2 = nullptr;
        if (SUCCEEDED(g_swap->QueryInterface(__uuidof(IDXGISwapChain2), (void**)&sc2))) {
            sc2->SetMaximumFrameLatency(2);
            g_latency_wait = sc2->GetFrameLatencyWaitableObject();
            sc2->Release();
        }
        log("video", "high-FPS presentation: %s, frame-latency waitable %s", g_tearing ? "tearing allowed (VSync off)" : "VSync",
            g_latency_wait ? "on" : "off");
    }
#endif
    release(factory);
    release(adapter);
    release(xdev);
    if (!g_swap) { log("video", "swap chain creation failed"); return false; }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = kRtW;
    td.Height = kRtH;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    g_dev->CreateTexture2D(&td, nullptr, &g_efb);
    g_dev->CreateRenderTargetView(g_efb, nullptr, &g_efb_rtv);
    g_dev->CreateShaderResourceView(g_efb, nullptr, &g_efb_srv);
    td.Format = DXGI_FORMAT_R24G8_TYPELESS;  // depth target that copies can also sample (Z24 copies)
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    g_dev->CreateTexture2D(&td, nullptr, &g_depth);
    {
        D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
        dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        g_dev->CreateDepthStencilView(g_depth, &dd, &g_dsv);
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        g_dev->CreateShaderResourceView(g_depth, &sd, &g_depth_srv);
    }

    ID3DBlob* vs = compile("vs", "vs_5_0");
    ID3DBlob* ps = compile("ps", "ps_5_0");
    ID3DBlob* bvs = compile("blit_vs", "vs_5_0");
    ID3DBlob* bps = compile("blit_ps", "ps_5_0");
    ID3DBlob* cps = compile("conv_ps", "ps_5_0");
    if (cps) { g_dev->CreatePixelShader(cps->GetBufferPointer(), cps->GetBufferSize(), nullptr, &g_conv_ps); release(cps); }
    if (ID3DBlob* clp = compile("clear_ps", "ps_5_0")) {
        g_dev->CreatePixelShader(clp->GetBufferPointer(), clp->GetBufferSize(), nullptr, &g_clear_ps);
        release(clp);
    }
    if (!vs || !ps || !bvs || !bps) return false;
    g_dev->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &g_vs);
    g_dev->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &g_ps);
    g_dev->CreateVertexShader(bvs->GetBufferPointer(), bvs->GetBufferSize(), nullptr, &g_blit_vs);
    g_dev->CreatePixelShader(bps->GetBufferPointer(), bps->GetBufferSize(), nullptr, &g_blit_ps);
    D3D11_INPUT_ELEMENT_DESC layout[11] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 1, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    for (UINT i = 0; i < 8; i++)
        layout[3 + i] = {"TEXCOORD", i, DXGI_FORMAT_R32G32_FLOAT, 0, 24 + i * 8, D3D11_INPUT_PER_VERTEX_DATA, 0};
    for (int n = 0; n <= 9; n++) {  // texcoords n..7 (and normal / view position) from the zero buffer in slot 1
        D3D11_INPUT_ELEMENT_DESC l[13];
        std::memcpy(l, layout, sizeof(D3D11_INPUT_ELEMENT_DESC) * 11);
        l[11] = {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 88, D3D11_INPUT_PER_VERTEX_DATA, 0};
        l[12] = {"VIEWPOS", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 100, D3D11_INPUT_PER_VERTEX_DATA, 0};
        if (n <= 8) {
            for (int i = n; i < 8; i++) { l[3 + i].InputSlot = 1; l[3 + i].AlignedByteOffset = 0; }
            for (int i = 11; i < 13; i++) { l[i].InputSlot = 1; l[i].AlignedByteOffset = 0; }
        }
        g_dev->CreateInputLayout(l, 13, vs->GetBufferPointer(), vs->GetBufferSize(), n <= 8 ? &g_layouts[n] : &g_layout_ppl);
    }
    {   // ambient occlusion (Lighting = Enhanced)
        const char* e = std::getenv("WL_SSAO");
        g_ao = !e || *e != '0';  // set up even with Lighting = Vanilla: the menu can switch it on
        if (g_ao) {
            auto mk = [&](const char* entry, ID3D11PixelShader** out) {
                if (ID3DBlob* b = compile(entry, "ps_5_0")) { g_dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, out); release(b); }
            };
            mk("ao_ps", &g_ao_ps);
            mk("ao_blur_ps", &g_ao_blur_ps);
            mk("ao_apply_ps", &g_ao_apply_ps);
            D3D11_TEXTURE2D_DESC ad{};
            ad.Width = (UINT)kRtW / 2;
            ad.Height = (UINT)kRtH / 2;
            ad.MipLevels = ad.ArraySize = 1;
            ad.Format = DXGI_FORMAT_R8_UNORM;
            ad.SampleDesc.Count = 1;
            ad.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            for (int k = 0; k < 2; k++) {
                g_dev->CreateTexture2D(&ad, nullptr, &g_ao_tex[k]);
                g_dev->CreateRenderTargetView(g_ao_tex[k], nullptr, &g_ao_rtv[k]);
                g_dev->CreateShaderResourceView(g_ao_tex[k], nullptr, &g_ao_srv[k]);
            }
            D3D11_BLEND_DESC b{};
            b.RenderTarget[0].BlendEnable = TRUE;
            b.RenderTarget[0].SrcBlend = D3D11_BLEND_ZERO;
            b.RenderTarget[0].DestBlend = D3D11_BLEND_SRC_COLOR;
            b.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
            b.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
            b.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
            b.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
            b.RenderTarget[0].RenderTargetWriteMask = 7;  // colour only
            g_dev->CreateBlendState(&b, &g_ao_blend);
            g_ao = g_ao_ps && g_ao_blur_ps && g_ao_apply_ps && g_ao_tex[1] && g_ao_blend;
            if (rt::config::get().lighting == 1) log("video", "lighting: enhanced (ambient occlusion %s)", g_ao ? "on" : "failed to set up");
        }
    }
    if (rt::config::get().ui_upscaling) {
        if (ID3DBlob* b = compile("easu_ps", "ps_5_0")) { g_dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_easu_ps); release(b); }
        if (ID3DBlob* b = compile("rcas_ps", "ps_5_0")) { g_dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &g_rcas_ps); release(b); }
        D3D11_BUFFER_DESC fb{};
        fb.ByteWidth = 80;
        fb.Usage = D3D11_USAGE_DEFAULT;
        fb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        g_dev->CreateBuffer(&fb, nullptr, &g_fsr_cb);
        log("video", "UI upscaling: %s", g_easu_ps && g_rcas_ps && g_fsr_cb ? "on (AMD FSR 1)" : "failed to set up");
    }
    if (ID3DBlob* fps = compile("fxaa_ps", "ps_5_0")) {
        g_dev->CreatePixelShader(fps->GetBufferPointer(), fps->GetBufferSize(), nullptr, &g_fxaa_ps);
        release(fps);
    }
    release(vs); release(ps); release(bvs); release(bps);

    D3D11_BUFFER_DESC bd{};
    {
        D3D11_BUFFER_DESC zd{};
        zd.ByteWidth = 16;
        zd.Usage = D3D11_USAGE_IMMUTABLE;
        zd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        float zeros[4] = {};
        D3D11_SUBRESOURCE_DATA zi{zeros, 0, 0};
        g_dev->CreateBuffer(&zd, &zi, &g_zero_vb);
    }
    bd.ByteWidth = kVbVerts * sizeof(Vertex);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    g_dev->CreateBuffer(&bd, nullptr, &g_vb);
    bd.ByteWidth = kIbIdx * 4;
    bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
    g_dev->CreateBuffer(&bd, nullptr, &g_ib);
    bd.ByteWidth = sizeof(Tev);
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.Usage = D3D11_USAGE_DEFAULT;  // updated with UpdateSubresource
    bd.CPUAccessFlags = 0;
    g_dev->CreateBuffer(&bd, nullptr, &g_cb);
    bd.ByteWidth = sizeof(Lit);
    g_dev->CreateBuffer(&bd, nullptr, &g_lit_cb);  // zero: per-pixel lighting off
    bd.ByteWidth = 64;
    g_dev->CreateBuffer(&bd, nullptr, &g_ao_cb);
    bd.ByteWidth = 16;
    g_dev->CreateBuffer(&bd, nullptr, &g_blit_cb);
    g_dev->CreateBuffer(&bd, nullptr, &g_conv_cb);
    bd.ByteWidth = 32;
    g_dev->CreateBuffer(&bd, nullptr, &g_clear_cb);
    for (int m = 0; m < 4; m++) {
        D3D11_BLEND_DESC d{};
        d.RenderTarget[0].RenderTargetWriteMask = (m & 1 ? 7 : 0) | (m & 2 ? 8 : 0);
        g_dev->CreateBlendState(&d, &g_clear_blend[m]);
    }
    {
        D3D11_DEPTH_STENCIL_DESC d{};
        d.DepthEnable = TRUE;
        d.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        d.DepthFunc = D3D11_COMPARISON_ALWAYS;
        g_dev->CreateDepthStencilState(&d, &g_clear_depth);
    }
    D3D11_SAMPLER_DESC sm{};
    sm.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sm.AddressU = sm.AddressV = sm.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sm.MaxLOD = D3D11_FLOAT32_MAX;
    g_dev->CreateSamplerState(&sm, &g_blit_sampler);
    {
        uint32_t white = 0xFFFFFFFFu;
        D3D11_TEXTURE2D_DESC wd{};
        wd.Width = wd.Height = 1;
        wd.MipLevels = wd.ArraySize = 1;
        wd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        wd.SampleDesc.Count = 1;
        wd.Usage = D3D11_USAGE_IMMUTABLE;
        wd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA wi{&white, 4, 0};
        ID3D11Texture2D* wt = nullptr;
        g_dev->CreateTexture2D(&wd, &wi, &wt);
        g_dev->CreateShaderResourceView(wt, nullptr, &g_white);
        release(wt);
    }

    if (const char* s = std::getenv("WL_SHOT")) {
        std::string spec = s;
        for (size_t a = 0; a < spec.size();) {
            size_t c = spec.find(',', a);
            g_shots.insert(std::stoull(spec.substr(a, c - a)));
            a = c == std::string::npos ? spec.size() : c + 1;
        }
    }
    float black[4] = {0, 0, 0, 1};
    g_ctx->ClearRenderTargetView(g_efb_rtv, black);
    g_ctx->ClearDepthStencilView(g_dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
    log("video", "Direct3D 11 ready (EFB %dx%d at %dx)", kEfbWidth, kEfbHeight, kScale);
    start_render_thread();
    return true;
}

// WL_XFB_LUMA=1: measure each XFB copy; when one is (nearly) black, print what the frame did.
const bool g_luma = std::getenv("WL_XFB_LUMA") != nullptr;
std::string g_frame_events;
uint32_t g_frame_draws = 0, g_frame_tex_draws = 0;

void note(const char* fmt, ...) {
    if (!g_luma) return;
    char b[200];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (g_frame_draws) {
        char d[64];
        std::snprintf(d, sizeof d, "    %u draws (%u textured)\n", g_frame_draws, g_frame_tex_draws);
        g_frame_events += d;
        g_frame_draws = g_frame_tex_draws = 0;
    }
    g_frame_events += "    ";
    g_frame_events += b;
    g_frame_events += "\n";
}

float efb_luma(int x, int y, int w, int h) {
    D3D11_TEXTURE2D_DESC d{};
    g_efb->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &st))) return -1;
    g_ctx->CopyResource(st, g_efb);
    D3D11_MAPPED_SUBRESOURCE m{};
    double sum = 0;
    int n = 0;
    if (SUCCEEDED(g_ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        for (int yy = y * kScale; yy < (y + h) * kScale && yy < (int)d.Height; yy += 16)
            for (int xx = x * kScale; xx < (x + w) * kScale && xx < (int)d.Width; xx += 16) {
                const uint8_t* px = (const uint8_t*)m.pData + yy * m.RowPitch + xx * 4;
                sum += (px[0] + px[1] + px[2]) / (3 * 255.0);
                n++;
            }
        g_ctx->Unmap(st, 0);
    }
    release(st);
    return n ? (float)(sum / n) : -1;
}

// Bindings last sent to the context by submit(); anything else that binds state resets them.
struct Bound {
    bool valid = false;
    Tev tev;
    Lit lit{};  // what g_lit_cb holds (starts zero, as the buffer)
    ID3D11BlendState* blend = nullptr;
    ID3D11DepthStencilState* depth = nullptr;
    ID3D11RasterizerState* raster = nullptr;
    D3D11_VIEWPORT vp{};
    D3D11_RECT sc{};
    ID3D11ShaderResourceView* srvs[8] = {};
    ID3D11SamplerState* smps[8] = {};
} g_bound;
void invalidate_bindings() { g_bound.valid = false; }
ID3D11InputLayout* g_bound_layout = nullptr;

// ---- ambient occlusion (Lighting = Enhanced) ----
// Applied once per frame to the main 3D scene: after a run of perspective draws over the whole EFB,
// at the first 2D draw (the game's HUD and screen effects) or EFB copy, whichever comes first.
struct AoTrack {
    uint32_t scene_draws = 0;  // perspective draws over the full EFB since the last reset
    bool done = false;         // already applied this frame
    float proj[6] = {}, zmin = 0, zmax = 1;
} g_aot;
void ao_run() {
    if (!g_aot.scene_draws || g_aot.done) return;
    g_aot.done = true;
    const UINT hw = (UINT)kRtW / 2, hh = (UINT)kRtH / 2;
    float cb[16] = {g_aot.proj[0], g_aot.proj[1], g_aot.proj[2], g_aot.proj[3],
                    g_aot.proj[4], g_aot.proj[5], g_aot.zmin, g_aot.zmax,
                    (float)kRtW, (float)kRtH, 0.02f * (float)kRtW, 1.6f,
                    1, 0, (float)hw, (float)hh};
    g_ctx->UpdateSubresource(g_ao_cb, 0, nullptr, cb, 0, 0);
    float rect[4] = {0, 0, 1, 1};
    g_ctx->UpdateSubresource(g_blit_cb, 0, nullptr, rect, 0, 0);
    ID3D11ShaderResourceView* none[2] = {};
    g_ctx->PSSetShaderResources(8, 2, none);
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_ctx->VSSetShader(g_blit_vs, nullptr, 0);
    g_ctx->VSSetConstantBuffers(1, 1, &g_blit_cb);
    g_ctx->PSSetConstantBuffers(5, 1, &g_ao_cb);
    g_ctx->RSSetState(nullptr);
    g_ctx->OMSetDepthStencilState(nullptr, 0);
    g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    D3D11_VIEWPORT hv{0, 0, (float)hw, (float)hh, 0, 1};
    g_ctx->RSSetViewports(1, &hv);
    // 1. occlusion from depth
    g_ctx->OMSetRenderTargets(1, &g_ao_rtv[0], nullptr);
    g_ctx->PSSetShaderResources(8, 1, &g_depth_srv);
    g_ctx->PSSetShader(g_ao_ps, nullptr, 0);
    g_ctx->Draw(3, 0);
    // 2./3. depth-aware blur, horizontal then vertical
    for (int pass = 0; pass < 2; pass++) {
        cb[12] = pass == 0 ? 1.0f : 0.0f;
        cb[13] = pass == 0 ? 0.0f : 1.0f;
        g_ctx->UpdateSubresource(g_ao_cb, 0, nullptr, cb, 0, 0);
        g_ctx->PSSetShaderResources(9, 1, &none[0]);
        g_ctx->OMSetRenderTargets(1, &g_ao_rtv[pass == 0 ? 1 : 0], nullptr);
        g_ctx->PSSetShaderResources(9, 1, &g_ao_srv[pass == 0 ? 0 : 1]);
        g_ctx->PSSetShader(g_ao_blur_ps, nullptr, 0);
        g_ctx->Draw(3, 0);
    }
    // 4. EFB colour *= occlusion
    g_ctx->PSSetShaderResources(9, 1, &none[0]);
    g_ctx->OMSetRenderTargets(1, &g_efb_rtv, nullptr);
    D3D11_VIEWPORT fv{0, 0, (float)kRtW, (float)kRtH, 0, 1};
    g_ctx->RSSetViewports(1, &fv);
    g_ctx->OMSetBlendState(g_ao_blend, nullptr, 0xFFFFFFFF);
    g_ctx->PSSetShaderResources(9, 1, &g_ao_srv[0]);
    g_ctx->PSSetSamplers(0, 1, &g_blit_sampler);
    g_ctx->PSSetShader(g_ao_apply_ps, nullptr, 0);
    g_ctx->Draw(3, 0);
    g_ctx->PSSetShaderResources(8, 2, none);
    invalidate_bindings();
}
bool full_efb_viewport(const State& s) { return s.viewport[2] >= 600 && s.viewport[3] >= 440; }
void ao_before_draw(const State& s) {
    if (!g_ao || rt::config::get().lighting != 1) return;
    bool ortho = s.proj[6] != 0;
    if (!ortho) {
        if (full_efb_viewport(s) && s.z_enable && !g_aot.done) {
            g_aot.scene_draws++;
            for (int k = 0; k < 6; k++) g_aot.proj[k] = s.proj[k];
            g_aot.zmin = s.depth_range[0];
            g_aot.zmax = s.depth_range[1];
        }
    } else if (g_aot.scene_draws >= 64) {
        ao_run();
    }
}
void ao_before_copy(bool to_xfb, bool clear) {
    if (!g_ao || rt::config::get().lighting != 1) return;
    if (!to_xfb && clear) { g_aot.scene_draws = 0; return; }  // a render-to-texture pass ended: not the scene
    if (g_aot.scene_draws >= 64) ao_run();
    if (to_xfb) g_aot = AoTrack{};  // new frame
}

void submit(const State& s, const Vertex* v, size_t count, const uint32_t* idx, size_t nidx) {
    if (count > kVbVerts || nidx > kIbIdx) return;  // (draw() flushes long before this)
    rt::CycScope cyc_submit(rt::g_cyc[4]);
    rt::g_cyc[8]++;
    uint64_t ts0 = rt::g_cyc_on ? __rdtsc() : 0;
    // Upload only position, colours and the texcoords this batch generates (the shader reads the
    // others as 0): about half the bytes of the full vertex on average.
    ao_before_draw(s);  // ambient occlusion: runs at the end of the 3D scene (see ao_before_draw)
    const bool ppl = s.lit.ctl[0] != 0;  // per-pixel lighting: full vertex (normal, view position)
    const int ntex = ppl ? 9 : std::clamp(s.tev.uv_count[0], 0, 8);  // 9: whole vertex
    const UINT stride = ppl ? (UINT)sizeof(Vertex) : vertex_bytes(ntex);
    ID3D11InputLayout* const layout = ppl ? g_layout_ppl : g_layouts[ntex];
    D3D11_MAP mode = D3D11_MAP_WRITE_NO_OVERWRITE;
    UINT first = (g_vb_bytes + stride - 1) / stride;  // first vertex index at this stride
    if ((first + count) * stride > kVbVerts * sizeof(Vertex)) { first = 0; mode = D3D11_MAP_WRITE_DISCARD; }
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(g_ctx->Map(g_vb, 0, mode, 0, &m))) return;
    {
        uint8_t* dst = (uint8_t*)m.pData + (size_t)first * stride;
        auto copy = [&](auto n) {  // fixed-size copy per texgen count
            constexpr UINT sz = vertex_bytes(decltype(n)::value);
            for (size_t i = 0; i < count; i++, dst += sz) std::memcpy(dst, &v[i], sz);
        };
        switch (ntex) {
        case 0: copy(std::integral_constant<int, 0>{}); break;
        case 1: copy(std::integral_constant<int, 1>{}); break;
        case 2: copy(std::integral_constant<int, 2>{}); break;
        case 3: copy(std::integral_constant<int, 3>{}); break;
        case 4: copy(std::integral_constant<int, 4>{}); break;
        case 5: copy(std::integral_constant<int, 5>{}); break;
        case 6: copy(std::integral_constant<int, 6>{}); break;
        case 7: copy(std::integral_constant<int, 7>{}); break;
        case 8: copy(std::integral_constant<int, 8>{}); break;
        default: std::memcpy(dst, v, count * sizeof(Vertex)); break;  // per-pixel lighting: whole vertices
        }
    }
    g_ctx->Unmap(g_vb, 0);
    mode = D3D11_MAP_WRITE_NO_OVERWRITE;
    if (g_ib_pos + nidx > kIbIdx) { g_ib_pos = 0; mode = D3D11_MAP_WRITE_DISCARD; }
    if (FAILED(g_ctx->Map(g_ib, 0, mode, 0, &m))) return;
    std::memcpy((uint32_t*)m.pData + g_ib_pos, idx, nidx * 4);
    g_ctx->Unmap(g_ib, 0);

    uint64_t ts1 = rt::g_cyc_on ? __rdtsc() : 0;
    if (rt::g_cyc_on) rt::g_cyc[10] += ts1 - ts0;
    ID3D11ShaderResourceView* srvs[8] = {};
    ID3D11SamplerState* smps[8] = {};
    // Per-slot memo: the same texture again in the same game frame with no cache change in between
    // returns the same view (texture() validates at most once per frame anyway).
    struct Memo { uint32_t addr, w, h, fmt, tlut, flags; uint64_t frame, gen; ID3D11ShaderResourceView* srv; ID3D11SamplerState* smp; };
    static Memo memo[8] = {};
    for (int i = 0; i < 8; i++) {
        rt::CycScope cyc_tex(rt::g_cyc[5]);
        const Texture& t = s.tex[i];
        if (t.enabled) {
            uint32_t flags = (t.upscale ? 1u : 0u) | t.wrap_s << 1 | t.wrap_t << 3 | (t.linear ? 32u : 0u) | t.levels << 6 |
                             t.min_filter << 10 | (uint32_t)(t.lod_bias & 0xFF) << 13 | t.max_lod << 21 | (t.min_lod ? 1u << 29 : 0u);
            Memo& m = memo[i];
            if (m.frame == g_game_frame && m.gen == g_tex_gen && m.addr == t.addr && m.w == t.width && m.h == t.height &&
                m.fmt == (uint32_t)t.format && m.tlut == t.tlut_key && m.flags == flags) {
                srvs[i] = m.srv;
                smps[i] = m.smp;
            } else {
                srvs[i] = texture(t);
                smps[i] = srvs[i] ? sampler(t) : g_blit_sampler;
                m = {t.addr, t.width, t.height, (uint32_t)t.format, t.tlut_key, flags, g_game_frame, g_tex_gen, srvs[i], smps[i]};
            }
        } else {
            smps[i] = g_blit_sampler;
        }
        if (!srvs[i]) srvs[i] = g_white;  // missing texture: neutral white
    }
    // Glow (blur_source): an EFB copy sampled by 6+ TEV stages of one draw (Giants' glow blur: 8 taps
    // weighted 1/8), or added onto the picture (blend ONE + ONE: the glow composite, a small copy stretched
    // over the screen). Other uses keep the plain copy: the depth-of-field blend (4 taps, no blending) and
    // the character shading (1 tap). WL_BLUR_PREFILTER=0: off.
    static const bool blur_pf = [] { const char* e = std::getenv("WL_BLUR_PREFILTER"); return !e || *e != '0'; }();
    if (blur_pf && kScale > 1) {
        int taps[8] = {};
        for (int i = 0; i < s.tev.misc[0] && i < 16; i++) {
            int ord = s.tev.stage[i][2];
            if ((ord >> 6) & 1) taps[ord & 7]++;
        }
        bool additive = s.blend && !s.subtract && s.logic_op < 0 && s.src == 1 && s.dst == 1;
        for (int m = 0; m < 8; m++)
            if ((taps[m] >= 6 || (additive && taps[m] > 0)) && s.tex[m].enabled)
                if (auto c = g_efb_copies.find(s.tex[m].addr); c != g_efb_copies.end() && srvs[m] == c->second.srv)
                    srvs[m] = blur_source(c->second);
    }
    bool fresh = !g_bound.valid;
    if (fresh || std::memcmp(&g_bound.tev, &s.tev, sizeof s.tev) != 0) {
        g_ctx->UpdateSubresource(g_cb, 0, nullptr, &s.tev, 0, 0);
        std::memcpy(&g_bound.tev, &s.tev, sizeof s.tev);
    }
    if (std::memcmp(&g_bound.lit, &s.lit, sizeof s.lit) != 0) {
        g_ctx->UpdateSubresource(g_lit_cb, 0, nullptr, &s.lit, 0, 0);
        std::memcpy(&g_bound.lit, &s.lit, sizeof s.lit);
    }
    uint64_t ts2 = rt::g_cyc_on ? __rdtsc() : 0;
    if (rt::g_cyc_on) rt::g_cyc[11] += ts2 - ts1;

    D3D11_VIEWPORT vp{s.viewport[0] * kScale, s.viewport[1] * kScale, s.viewport[2] * kScale, s.viewport[3] * kScale,
                      s.depth_range[0], s.depth_range[1]};  // min > max is valid (reversed depth)
    D3D11_RECT sc{s.scissor[0] * kScale, s.scissor[1] * kScale, s.scissor[2] * kScale, s.scissor[3] * kScale};
    ID3D11RasterizerState* rs = raster_state(s);
    ID3D11BlendState* bs = blend_state(s);
    ID3D11DepthStencilState* ds = depth_state(s);
    if (fresh) {  // after copies / presents: rebind the fixed pipeline
        g_ctx->OMSetRenderTargets(1, &g_efb_rtv, g_dsv);
        UINT zstride = 0, off = 0;
        g_ctx->IASetVertexBuffers(1, 1, &g_zero_vb, &zstride, &off);
        g_ctx->IASetIndexBuffer(g_ib, DXGI_FORMAT_R32_UINT, 0);
        g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g_ctx->VSSetShader(g_vs, nullptr, 0);
        g_ctx->PSSetShader(g_ps, nullptr, 0);
        g_ctx->PSSetConstantBuffers(0, 1, &g_cb);
        g_ctx->PSSetConstantBuffers(4, 1, &g_lit_cb);
    }
    if (fresh || stride != g_vb_stride || layout != g_bound_layout) {
        UINT off = 0;
        g_ctx->IASetVertexBuffers(0, 1, &g_vb, &stride, &off);
        g_ctx->IASetInputLayout(layout);
        g_vb_stride = stride;
        g_bound_layout = layout;
    }
    if (fresh || std::memcmp(&vp, &g_bound.vp, sizeof vp) != 0) { g_ctx->RSSetViewports(1, &vp); g_bound.vp = vp; }
    if (fresh || std::memcmp(&sc, &g_bound.sc, sizeof sc) != 0) { g_ctx->RSSetScissorRects(1, &sc); g_bound.sc = sc; }
    if (fresh || rs != g_bound.raster) { g_ctx->RSSetState(rs); g_bound.raster = rs; }
    if (fresh || bs != g_bound.blend) {
        float bf[4] = {};
        g_ctx->OMSetBlendState(bs, bf, 0xFFFFFFFF);
        g_bound.blend = bs;
    }
    if (fresh || ds != g_bound.depth) { g_ctx->OMSetDepthStencilState(ds, 0); g_bound.depth = ds; }
    if (fresh || std::memcmp(srvs, g_bound.srvs, sizeof srvs) != 0) {
        g_ctx->PSSetShaderResources(0, 8, srvs);
        std::memcpy(g_bound.srvs, srvs, sizeof srvs);
    }
    if (fresh || std::memcmp(smps, g_bound.smps, sizeof smps) != 0) {
        g_ctx->PSSetSamplers(0, 8, smps);
        std::memcpy(g_bound.smps, smps, sizeof smps);
    }
    g_bound.valid = true;
    uint64_t ts3 = rt::g_cyc_on ? __rdtsc() : 0;
    g_ctx->DrawIndexed((UINT)nidx, g_ib_pos, (INT)first);
    if (rt::g_cyc_on) rt::g_cyc[12] += __rdtsc() - ts3;
    g_vb_bytes = (first + (UINT)count) * stride;
    g_ib_pos += (UINT)nidx;
}

// Consecutive draws with byte-identical state are merged into one D3D draw; the batch is flushed
// on a state change, when it fills, and before anything that reads or replaces the EFB.
// The batch: vertices as the game sent them plus triangle-list indices (relative to the batch).
// ---- render thread ----
// The graphics (GX) thread builds batches and queues commands; the render thread runs all Direct3D
// work (uploads, textures, state, draws, EFB copies, presents) in parallel. Batch vertices and
// indices live in rings the render thread reads in place; palettes are copied (the GX thread's
// palette memory may be reloaded before the render thread gets to the draw).
constexpr uint64_t kVRing = 1u << 19;   // vertices
constexpr uint64_t kIRing = 1u << 21;   // indices
constexpr uint64_t kPRing = 4u << 20;   // palette bytes
constexpr uint64_t kCmds = 4096;        // command slots
std::unique_ptr<Vertex[]> g_vring{new Vertex[kVRing]};
std::unique_ptr<uint32_t[]> g_iring{new uint32_t[kIRing]};
std::unique_ptr<uint8_t[]> g_pring{new uint8_t[kPRing]};
enum CmdType : uint32_t { CMD_SUBMIT, CMD_COPY, CMD_PRESENT, CMD_WORK };
struct Cmd {
    CmdType type;
    // submit: ring positions (monotonic; the data is contiguous) and ends to release afterwards
    uint64_t v0, n, i0, ni, pend;
    uint64_t vjob;  // vertex-worker jobs this batch needs (rt::g_vjob_done must reach it)
    State st;
    // copy
    bool to_xfb, clear;
    uint32_t addr, clear_mask, clear_rgba, clear_z, copy_cmd;
    int x, y, w, h, efb_fmt;
    // present
    bool counted;
    // work
    void (*fn)(void*);
    alignas(16) uint8_t work[kWorkBytes];
};
std::unique_ptr<Cmd[]> g_cmds{new Cmd[kCmds]};
// Producer (GX thread) positions, and what the render thread has finished with.
uint64_t g_vhead = 0, g_ihead = 0, g_phead = 0, g_chead_local = 0;
std::atomic<uint64_t> g_chead{0}, g_cdone{0}, g_vdone{0}, g_idone{0}, g_pdone{0};
std::atomic<bool> g_render_idle{false}, g_producer_waiting{false};
HANDLE g_render_wake = nullptr, g_space_wake = nullptr;
bool g_threaded = false;

void execute(Cmd& c);
void run_pending() {  // without a render thread: execute queued commands right here
    while (g_cdone.load(std::memory_order_relaxed) < g_chead_local) {
        Cmd& c = g_cmds[g_cdone.load(std::memory_order_relaxed) % kCmds];
        execute(c);
        g_cdone.fetch_add(1, std::memory_order_release);
    }
}
// Producer: wait until the render thread has released enough of a ring.
template <class F> void wait_space(F&& ok) {
    if (ok()) return;
    if (!g_threaded) { run_pending(); return; }
    while (!ok()) {
        g_producer_waiting = true;
        if (!ok()) WaitForSingleObject(g_space_wake, 1);
        g_producer_waiting = false;
    }
}
Cmd& cmd_slot() {
    // Full: wait until a quarter is free again (not one slot at a time: a thread wake per command).
    if (g_chead_local - g_cdone.load(std::memory_order_acquire) >= kCmds)
        wait_space([] { return g_chead_local - g_cdone.load(std::memory_order_acquire) <= kCmds * 3 / 4; });
    return g_cmds[g_chead_local % kCmds];
}
void cmd_commit() {
    g_chead_local++;
    g_chead.store(g_chead_local, std::memory_order_release);
    if (!g_threaded) { run_pending(); return; }
    if (g_render_idle.load(std::memory_order_acquire)) SetEvent(g_render_wake);
}
// Reserve `n` contiguous elements in a ring (positions are monotonic; wraps skip the tail).
uint64_t ring_reserve(uint64_t& head, uint64_t cap, uint64_t n, std::atomic<uint64_t>& done) {
    if (head % cap + n > cap) head += cap - head % cap;
    wait_space([&] { return head + n - done.load(std::memory_order_acquire) <= cap; });
    return head;
}

State g_batch_state;
uint64_t g_batch_state_id = ~0ull;
uint64_t g_bv0 = 0, g_bi0 = 0;   // ring positions of the open batch
uint32_t g_batch_n = 0, g_batch_ni = 0;
uint32_t g_batch_vcap = 0, g_batch_icap = 0;  // contiguous room reserved for the open batch

void flush_batch() {
    if (!g_batch_ni) {
        g_batch_n = 0;
        return;
    }
    Cmd& c = cmd_slot();
    c.type = CMD_SUBMIT;
    std::memcpy((void*)&c.st, &g_batch_state, sizeof(State));
    c.v0 = g_bv0; c.n = g_batch_n; c.i0 = g_bi0; c.ni = g_batch_ni;
    for (auto& t : c.st.tex)  // palettes: copy them with the command
        if (t.enabled && t.tlut) {
            uint64_t bytes = t.format == TexFormat::CI4 ? 32 : t.format == TexFormat::CI8 ? 512 : 32768;
            uint64_t at = ring_reserve(g_phead, kPRing, bytes, g_pdone);
            std::memcpy(&g_pring[at % kPRing], t.tlut, bytes);
            t.tlut = &g_pring[at % kPRing];
            g_phead = at + bytes;
        }
    c.pend = g_phead;
    c.vjob = rt::g_vjob_issued;
    g_vhead = g_bv0 + g_batch_n;
    g_ihead = g_bi0 + g_batch_ni;
    cmd_commit();
    g_batch_n = g_batch_ni = 0;
}

Vertex* draw(const State& s, uint64_t state_id, uint32_t prim, uint32_t n) {
    uint32_t ni;
    switch (prim) {
    case 0x80: case 0x88: ni = n / 4 * 6; break;
    case 0x90: ni = n / 3 * 3; break;
    case 0x98: case 0xA0: ni = n >= 3 ? (n - 2) * 3 : 0; break;
    default: ni = 0; break;
    }
    if (!g_dev || !ni || n > kVbVerts / 2 || ni > kIbIdx / 2) return nullptr;
    if (g_luma) {
        g_frame_draws++;
        for (auto& t : s.tex)
            if (t.enabled) { g_frame_tex_draws++; break; }
    }
    if (g_batch_ni && (g_batch_n + n > g_batch_vcap || g_batch_ni + ni > g_batch_icap ||
                       (state_id != g_batch_state_id && std::memcmp(&s, &g_batch_state, sizeof(State)) != 0)))
        flush_batch();
    if (!g_batch_ni) {  // new batch: reserve contiguous ring room (up to the GPU buffer sizes)
        std::memcpy((void*)&g_batch_state, &s, sizeof(State));  // bytes, padding included
        uint64_t vroom = std::max<uint64_t>(n, std::min<uint64_t>(kVbVerts / 2, 4096));
        uint64_t iroom = std::max<uint64_t>(ni, std::min<uint64_t>(kIbIdx / 2, 12288));
        g_bv0 = ring_reserve(g_vhead, kVRing, vroom, g_vdone);
        g_bi0 = ring_reserve(g_ihead, kIRing, iroom, g_idone);
        g_batch_vcap = (uint32_t)std::min<uint64_t>(kVRing - g_bv0 % kVRing, kVbVerts / 2);
        g_batch_icap = (uint32_t)std::min<uint64_t>(kIRing - g_bi0 % kIRing, kIbIdx / 2);
        g_batch_n = 0;
    }
    if (g_batch_n + n > g_batch_vcap || g_batch_ni + ni > g_batch_icap) return nullptr;  // (cannot happen)
    // grow the reservation as the batch grows
    {
        uint64_t vend = g_bv0 + g_batch_n + n, iend = g_bi0 + g_batch_ni + ni;
        wait_space([&] { return vend - g_vdone.load(std::memory_order_acquire) <= kVRing; });
        wait_space([&] { return iend - g_idone.load(std::memory_order_acquire) <= kIRing; });
    }
    g_batch_state_id = state_id;
    uint32_t b = g_batch_n;
    uint32_t* o = &g_iring[(g_bi0 + g_batch_ni) % kIRing];
    switch (prim) {
    case 0x80: case 0x88:  // quads
        for (uint32_t i = 0; i + 3 < n; i += 4) {
            o[0] = b + i; o[1] = b + i + 1; o[2] = b + i + 2;
            o[3] = b + i; o[4] = b + i + 2; o[5] = b + i + 3;
            o += 6;
        }
        break;
    case 0x90:
        for (uint32_t i = 0; i < ni; i++) o[i] = b + i;
        break;
    case 0x98:  // strip: keep every triangle's winding
        for (uint32_t i = 2; i < n; i++, o += 3) {
            if (i & 1) { o[0] = b + i - 1; o[1] = b + i - 2; }
            else { o[0] = b + i - 2; o[1] = b + i - 1; }
            o[2] = b + i;
        }
        break;
    case 0xA0:  // fan
        for (uint32_t i = 2; i < n; i++, o += 3) { o[0] = b; o[1] = b + i - 1; o[2] = b + i; }
        break;
    }
    g_batch_n += n;
    g_batch_ni += ni;
    return &g_vring[(g_bv0 + b) % kVRing];
}

// XFBs: each EFB->XFB copy lands in a host texture keyed by its RAM address. VI scans out
// whichever XFB its framebuffer register points at; presenting only that (once per
// retrace) avoids showing intermediate copies.
struct Xfb {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    int w = 0, h = 0;  // EFB pixels
    bool shown = false;
    uint64_t version = 0;  // bumped on every copy into it (high-FPS: skip unchanged presents)
};
std::unordered_map<uint32_t, Xfb> g_xfbs;
uint32_t g_skip_same = 0, g_skip_busy = 0;  // high-FPS: retraces skipped (nothing new / display not ready)
uint64_t g_last_present_qpc = 0;  // render thread
uint32_t g_shown_addr = 0;        // XFB on screen
uint64_t g_repeats = 0;           // presents of the same picture (statistics)
bool g_last_was_repeat = false;   // the last present was a repeat: the next real one keeps the slot
std::atomic<uint32_t> g_fps_game{0}, g_fps_vi{0};
uint32_t g_copies_this_sec = 0, g_presents_this_sec = 0;
uint64_t g_sec_start = 0;

void efb_copy_impl(bool to_xfb, uint32_t xfb_addr, int x, int y, int w, int h, int efb_fmt, bool clear, uint32_t clear_mask,
                   uint32_t clear_rgba, uint32_t clear_z, uint32_t copy_cmd) {
    if (!g_dev) return;
    ao_before_copy(to_xfb, clear);
    invalidate_bindings();
    rt::ProfScope prof(rt::g_prof.copy);
    // Frame capture (F12): save the EFB at every copy of one whole game frame.
    if (g_capture == 2) {
        char name[128];
        std::snprintf(name, sizeof name, "captures/%03d/copy_%02d_%s_%08X.png", g_capture_id, g_capture_seq++,
                      to_xfb ? "xfb" : "tex", xfb_addr);
        save_texture(g_efb, name);
        std::string dn = name;
        dn.insert(dn.size() - 4, "_depth");
        save_depth(dn.c_str());
    }
    // A game frame ends with the copy into a displayed XFB (the game also makes a copy to a
    // buffer VI never shows; that one must not end the capture).
    bool frame_end = to_xfb && g_xfbs.count(xfb_addr) && g_xfbs[xfb_addr].shown;
    if (frame_end) {
        if (g_capture == 2) {
            g_capture = 0;
            if (g_capture_file) { std::fclose(g_capture_file); g_capture_file = nullptr; }
            log("capture", "frame capture %03d done: captures\\%03d (draws.txt + %d images, state.txt in ~2 s)",
                g_capture_id, g_capture_id, g_capture_seq);
            char dir[64];
            std::snprintf(dir, sizeof dir, "captures/%03d", g_capture_id);
            rt::capture_diagnostics(dir);
            if (g_capture_more > 0) {  // consecutive frames: the next capture starts right here
                g_capture_more--;
                g_capture = 1;
            }
        }
        if (g_capture == 1) {
            if (g_capture_id == 0) {  // continue numbering after existing captures
                std::error_code ec;
                for (auto& e : std::filesystem::directory_iterator("captures", ec))
                    g_capture_id = std::max(g_capture_id, std::atoi(e.path().filename().string().c_str()));
            }
            g_capture_id++;
            g_capture_seq = 0;
            char dir[64];
            std::snprintf(dir, sizeof dir, "captures/%03d", g_capture_id);
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            g_capture_file = std::fopen((std::string(dir) + "/draws.txt").c_str(), "w");
            g_capture = 2;
            log("capture", "frame capture %03d started", g_capture_id);
        }
    }
    if (!to_xfb && w > 0 && h > 0) {  // render-to-texture: keep the result on the GPU
        bool half = (copy_cmd >> 9) & 1;
        int hw = std::min(w * kScale, kRtW) >> (half ? 1 : 0), hh = std::min(h * kScale, kRtH) >> (half ? 1 : 0);
        EfbCopy& ec = g_efb_copies[xfb_addr];
        g_tex_gen++;  // a (new) copy at this address: lookups must see it
        ec.version++;
        if (!ec.tex || ec.w != hw || ec.h != hh) {
            release(ec.srv);
            release(ec.rtv);
            release(ec.tex);
            release(ec.pf_srv);
            release(ec.pf_rtv);
            release(ec.pf_tex);
            D3D11_TEXTURE2D_DESC td{};
            td.Width = hw;
            td.Height = hh;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            g_dev->CreateTexture2D(&td, nullptr, &ec.tex);
            g_dev->CreateShaderResourceView(ec.tex, nullptr, &ec.srv);
            g_dev->CreateRenderTargetView(ec.tex, nullptr, &ec.rtv);
            ec.w = hw;
            ec.h = hh;
        }
        // Convert: target format (bits 4-6 + bit 3 -> 0..15), intensity flag (bit 15), half scale (bit 9).
        int fmt = (int)(((copy_cmd >> 4) & 7) | ((copy_cmd >> 3) & 1) << 3);
        {
            int gw = half ? w / 2 : w, gh = half ? h / 2 : h;
            ec.ram_bytes = efb_copy_bytes(fmt, gw, gh);
            ec.ram_hash = ram_hash(xfb_addr, ec.ram_bytes);
            ec.checked_frame = g_game_frame;
        }
        bool depth = efb_fmt == 3;
        int cm[4] = {fmt, depth ? 0 : (int)((copy_cmd >> 15) & 1), depth ? 1 : 0, 0};
        g_ctx->UpdateSubresource(g_conv_cb, 0, nullptr, cm, 0, 0);
        float rect[4] = {(float)x / kEfbWidth, (float)y / kEfbHeight, (float)w / kEfbWidth, (float)h / kEfbHeight};
        g_ctx->UpdateSubresource(g_blit_cb, 0, nullptr, rect, 0, 0);
        ID3D11ShaderResourceView* none = nullptr;
        g_ctx->PSSetShaderResources(0, 1, &none);
        g_ctx->OMSetRenderTargets(1, &ec.rtv, nullptr);
        D3D11_VIEWPORT vp{0, 0, (float)hw, (float)hh, 0, 1};
        g_ctx->RSSetViewports(1, &vp);
        g_ctx->RSSetState(nullptr);
        g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
        g_ctx->OMSetDepthStencilState(nullptr, 0);
        g_ctx->IASetInputLayout(nullptr);
        g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g_ctx->VSSetShader(g_blit_vs, nullptr, 0);
        g_ctx->VSSetConstantBuffers(1, 1, &g_blit_cb);
        g_ctx->PSSetShader(g_conv_ps, nullptr, 0);
        g_ctx->PSSetConstantBuffers(2, 1, &g_conv_cb);
        g_ctx->PSSetShaderResources(0, 1, depth && g_depth_srv ? &g_depth_srv : &g_efb_srv);
        g_ctx->PSSetSamplers(0, 1, &g_blit_sampler);
        g_ctx->Draw(3, 0);
        g_ctx->PSSetShaderResources(0, 1, &none);
    }
    note("copy %s -> %08X (%dx%d) clear=%d%s", to_xfb ? "XFB" : "TEX", xfb_addr, w, h, (int)clear,
         !to_xfb && g_efb_copies.count(xfb_addr) ? "" : "");
    if (to_xfb && g_luma && (xfb_addr == 0x10299D80u || xfb_addr == 0x103285A0u)) {
        static uint64_t n = 0, black = 0;
        float l = efb_luma(x, y, w, h);
        n++;
        static const double luma_after = std::atof(std::getenv("WL_XFB_LUMA"));
        bool late = timebase() > (uint64_t)(luma_after * kTbHz);
        if (!late) black = 0;
        if (late && l >= 0 && l < 0.02f) {
            black++;
            if (black <= 6)
                log("luma", "BLACK display copy #%llu (luma %.3f) to %08X. Frame events:\n%s", (unsigned long long)n, l,
                    xfb_addr, g_frame_events.c_str());
        } else if (n % 120 == 0 || (black && black <= 6 && n < 3)) {
            log("luma", "display copy #%llu luma %.3f (black so far %llu)", (unsigned long long)n, l, (unsigned long long)black);
        }
        static bool shown_good = false;
        if (late && !shown_good && l > 0.1f && black) {
            shown_good = true;
            log("luma", "GOOD display copy #%llu (luma %.3f). Frame events:\n%s", (unsigned long long)n, l, g_frame_events.c_str());
        }
        g_frame_events.clear();
    }
    if (to_xfb && w > 0 && h > 0) {
        Xfb& xb = g_xfbs[xfb_addr];
        if (!xb.tex) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = kRtW;
            td.Height = kRtH;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            g_dev->CreateTexture2D(&td, nullptr, &xb.tex);
            g_dev->CreateShaderResourceView(xb.tex, nullptr, &xb.srv);
        }
        D3D11_BOX box{(UINT)(x * kScale), (UINT)(y * kScale), 0, (UINT)std::min((x + w) * kScale, kRtW),
                      (UINT)std::min((y + h) * kScale, kRtH), 1};
        g_ctx->CopySubresourceRegion(xb.tex, 0, 0, 0, 0, g_efb, 0, &box);
        xb.version++;
        xb.w = w;
        xb.h = h;
        if (xb.shown) g_copies_this_sec++;  // only buffers VI actually scans out count as frames
        g_game_frame++;
    }
    if (clear) {
        static const bool debug = std::getenv("WL_DEBUG_DRAW") != nullptr;
        if (debug) clear_rgba = 0xFF800000u;  // dark blue
        float c[4] = {(clear_rgba & 0xFF) / 255.0f, ((clear_rgba >> 8) & 0xFF) / 255.0f, ((clear_rgba >> 16) & 0xFF) / 255.0f,
                      (clear_rgba >> 24) / 255.0f};
        float zc = (float)(clear_z & 0xFFFFFF) / 16777215.0f;
        // A clear of the whole picture (the EFB rows below it are never shown) uses the native
        // clears; only masked or smaller rectangles need the quad. Depth in particular must be
        // reset natively: games draw later passes (e.g. the Skylander Info model) against it.
        bool full = x == 0 && y == 0 && w * kScale >= kRtW && h >= 456;
        if (debug) clear_mask = 7;
        if (full && (clear_mask & 4)) {
            g_ctx->ClearDepthStencilView(g_dsv, D3D11_CLEAR_DEPTH, zc, 0);
            clear_mask &= ~4u;
        }
        if (full && (clear_mask & 3) == 3) {
            g_ctx->ClearRenderTargetView(g_efb_rtv, c);
        } else if (clear_mask && g_clear_ps) {
            // Partial clear (rectangle and/or masked channels): draw a quad over the copy source rectangle.
            float cb[8] = {c[0], c[1], c[2], c[3], zc, 0, 0, 0};
            g_ctx->UpdateSubresource(g_clear_cb, 0, nullptr, cb, 0, 0);
            float rect[4] = {0, 0, 1, 1};
            g_ctx->UpdateSubresource(g_blit_cb, 0, nullptr, rect, 0, 0);
            ID3D11ShaderResourceView* none = nullptr;
            g_ctx->PSSetShaderResources(0, 1, &none);
            g_ctx->OMSetRenderTargets(1, &g_efb_rtv, (clear_mask & 4) ? g_dsv : nullptr);
            D3D11_VIEWPORT vp{(float)(x * kScale), (float)(y * kScale), (float)(w * kScale), (float)(h * kScale), 0, 1};
            g_ctx->RSSetViewports(1, &vp);
            g_ctx->RSSetState(nullptr);  // no scissor: the viewport bounds the quad
            g_ctx->OMSetBlendState(g_clear_blend[clear_mask & 3], nullptr, 0xFFFFFFFF);
            g_ctx->OMSetDepthStencilState(g_clear_depth, 0);
            g_ctx->IASetInputLayout(nullptr);
            g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g_ctx->VSSetShader(g_blit_vs, nullptr, 0);
            g_ctx->VSSetConstantBuffers(1, 1, &g_blit_cb);
            g_ctx->PSSetShader(g_clear_ps, nullptr, 0);
            g_ctx->PSSetConstantBuffers(3, 1, &g_clear_cb);
            g_ctx->Draw(3, 0);
        }
    }
}

void request_capture() {  // F12: two consecutive frames (flicker shows up as a difference)
    if (g_capture == 0) {
        static const int frames = std::getenv("WL_CAPTURE_FRAMES") ? std::atoi(std::getenv("WL_CAPTURE_FRAMES")) : 2;
        g_capture_more = std::max(0, frames - 1);
        g_capture = 1;
    }
}
// The GX thread logs draws from the moment a capture is requested. Its lines travel through the
// render command queue, so the render thread writes exactly the lines that belong to the frame it
// captures (it decides start and end at the display copies, and runs a frame or two behind the GX thread).
bool capturing() { return g_capture != 0; }
std::recursive_mutex g_capture_mu;  // capture file: opened/closed and written by the render thread
void capture_line(void* p) {
    std::string* s = *(std::string**)p;
    {
        std::lock_guard<std::recursive_mutex> lk(g_capture_mu);
        if (g_capture == 2 && g_capture_file) { std::fputs(s->c_str(), g_capture_file); std::fputc('\n', g_capture_file); }
    }
    delete s;
}
void capture_write(const char* line) {  // GX thread
    if (!g_dev) return;
    void* w = work_begin(capture_line);
    *(std::string**)w = new std::string(line);
    work_commit();
}

// Steady presentation: one present per display slot (60 Hz, or the high-FPS FrameRate). A late game
// frame no longer means a late present: the current picture is shown again on time (steady_tick), so a
// variable-refresh (FreeSync / G-Sync) display keeps a constant refresh and does not flicker in busy
// scenes, whatever VSync / fullscreen / frame-rate settings are used. WL_STEADY=0: off.
// Draw an XFB to the window and present it. `counted`: a new game frame (false: the same picture again
// to keep the display cadence steady, see steady_tick).
void present_xfb(Xfb& xb, uint32_t xfb_addr, bool counted) {
    ensure_backbuffer();
    ID3D11ShaderResourceView* none = nullptr;
    g_ctx->PSSetShaderResources(0, 1, &none);
    g_ctx->OMSetRenderTargets(1, &g_back_rtv, nullptr);
    // Letterbox into the window, keeping 4:3.
    float cw = (float)g_back_w, ch = (float)g_back_h, aspect = g_aspect;
    float vw = cw, vh = cw / aspect;
    if (vh > ch) { vh = ch; vw = ch * aspect; }
    float black[4] = {0, 0, 0, 1};
    g_ctx->ClearRenderTargetView(g_back_rtv, black);
    D3D11_VIEWPORT vp{(cw - vw) / 2, (ch - vh) / 2, vw, vh, 0, 1};
    g_ctx->RSSetViewports(1, &vp);
    g_ctx->RSSetState(nullptr);
    g_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    g_ctx->OMSetDepthStencilState(nullptr, 0);
    float rect[4] = {0, 0, (float)xb.w / kEfbWidth, (float)xb.h / kEfbHeight};
    g_ctx->UpdateSubresource(g_blit_cb, 0, nullptr, rect, 0, 0);
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_ctx->VSSetShader(g_blit_vs, nullptr, 0);
    g_ctx->VSSetConstantBuffers(1, 1, &g_blit_cb);
    const bool fxaa = rt::config::get().anti_aliasing == 1;  // live (in-game menu)
    g_ctx->PSSetShader(fxaa && g_fxaa_ps ? g_fxaa_ps : g_blit_ps, nullptr, 0);
    g_ctx->PSSetConstantBuffers(1, 1, &g_blit_cb);  // FXAA keeps its taps inside the picture (rect)
    g_ctx->PSSetShaderResources(0, 1, &xb.srv);
    g_ctx->PSSetSamplers(0, 1, &g_blit_sampler);
    g_ctx->Draw(3, 0);
    g_ctx->PSSetShaderResources(0, 1, &none);
    if (counted) g_frames++;
    g_presents_this_sec++;
    static const bool shot_menu = std::getenv("WL_MENU") != nullptr;  // dev: screenshots of the menu itself
    if (counted && g_shots.count(g_frames) && !shot_menu) save_screenshot();
    if (rt::menu::is_open()) {  // in-game menu over the picture (not in screenshots / captures)
        D3D11_VIEWPORT full{0, 0, cw, ch, 0, 1};
        g_ctx->RSSetViewports(1, &full);
        rt::menu::draw(g_dev, g_ctx, g_hwnd);
    }
    if (counted && g_shots.count(g_frames) && shot_menu) save_screenshot();
    {
        rt::ProfScope prof(rt::g_prof.present);
        const UINT sync = rt::config::get().vsync ? 1 : 0;  // live (in-game menu)
        static const bool pstats = std::getenv("WL_PRESENT_STATS") != nullptr;
        if (pstats) {  // spacing of presents: buckets <8, 8-12, 12-15, 15-18.5, 18.5-22, 22-30, >=30 ms
            static uint64_t last = 0, tick = 0;
            static uint32_t b[7];
            uint64_t t = rt::qpc();
            if (last) {
                double ms = rt::qpc_ms(t - last);
                b[ms < 8 ? 0 : ms < 12 ? 1 : ms < 15 ? 2 : ms < 18.5 ? 3 : ms < 22 ? 4 : ms < 30 ? 5 : 6]++;
            }
            last = t;
            if (++tick % 300 == 0) {
                log("present", "intervals: <8 %u | 8-12 %u | 12-15 %u | 15-18.5 %u | 18.5-22 %u | 22-30 %u | >=30 %u", b[0], b[1], b[2],
                    b[3], b[4], b[5], b[6]);
                for (auto& x : b) x = 0;
            }
        }
#ifdef WL_HIGHFPS
        bool tear = g_tearing && !sync;  // the swap chain allows tearing; used while VSync is off
        g_swap->Present(sync, tear ? DXGI_PRESENT_ALLOW_TEARING : 0);
#else
        g_swap->Present(sync, 0);
#endif
    }
    g_last_present_qpc = rt::qpc();
    g_shown_addr = xfb_addr;
    g_last_was_repeat = !counted;
}

void vi_present_impl(uint32_t xfb_addr) {
    invalidate_bindings();
    if (!g_dev) return;
    g_last_vi_addr = xfb_addr;
    uint64_t now = timebase();
    {   // WL_CAPTURE_AT="72,73.5,75": request frame captures at these times (seconds)
        static std::vector<double> at = [] {
            std::vector<double> v;
            if (const char* e = std::getenv("WL_CAPTURE_AT"))
                for (const char* p = e; *p;) { v.push_back(std::atof(p)); while (*p && *p != 0x2C) p++; if (*p) p++; }
            return v;
        }();
        for (double& t : at)
            if (t > 0 && now >= (uint64_t)(t * kTbHz)) { request_capture(); t = -1; break; }
    }
    if (now - g_sec_start >= kTbHz) {
        {   // where the last second went (game thread)
            auto& p = rt::g_prof;
            static uint64_t wall0 = rt::qpc();
            uint64_t wall = rt::qpc() - wall0;
            wall0 = rt::qpc();
            double w = rt::qpc_ms(wall), gx = rt::qpc_ms(p.gx - p.d3d), d3d = rt::qpc_ms(p.d3d), cp = rt::qpc_ms(p.copy),
                   pr = rt::qpc_ms(p.present), idle = rt::qpc_ms(p.idle);
            static const bool show = std::getenv("WL_PROFILE") != nullptr;
            if (show && rt::gpu::enabled())
                log("prof", "%u fps | game thread idle %.0f ms/s, GPU sync waits %.0f ms/s (%llu) | graphics thread busy %.0f ms/s (GX decode/transform %.0f, batching %.0f) | render thread busy %.0f ms/s (copies %.0f, present %.0f) | %llu draws, %llu verts",
                    (unsigned)g_copies_this_sec, idle, rt::qpc_ms(p.sync), (unsigned long long)p.syncs, gx + d3d, gx, d3d, rt::qpc_ms(p.render), cp, pr,
                    (unsigned long long)p.draws, (unsigned long long)p.verts);
            else if (show)
                log("prof", "%u fps | per second: guest+other %.0f ms, GX decode/transform %.0f ms, D3D draw %.0f ms, copies %.0f ms, present %.0f ms, idle %.0f ms | %llu draws, %llu verts",
                    (unsigned)g_copies_this_sec, w - gx - d3d - cp - pr - idle, gx, d3d, cp, pr, idle,
                    (unsigned long long)p.draws, (unsigned long long)p.verts);
            p = rt::Prof{};
        }
        g_fps_game = g_copies_this_sec;
        g_fps_vi = g_presents_this_sec;
#ifdef WL_HIGHFPS
        if (g_skip_busy > 30 || g_presents_this_sec < g_copies_this_sec / 2)
            log("video", "high-FPS: %u game frames, %u presents | skipped: %u unchanged | waited for display: %u",
                (unsigned)g_copies_this_sec, (unsigned)g_presents_this_sec, g_skip_same, g_skip_busy);
        g_skip_same = g_skip_busy = 0;
#endif
        g_copies_this_sec = g_presents_this_sec = 0;
        g_sec_start = now;
        static int n = 0;
        if (++n % 5 == 0) {
            std::string seen;
            for (auto& [a, x] : g_xfbs) { char b[48]; std::snprintf(b, sizeof b, " %08X%s", a, x.shown ? "*" : ""); seen += b; }
            log("video", "game %u fps, display %u Hz (%llu steady repeats) | VI shows %08X | XFBs:%s | textures %zu cached, +%llu new (%llu upscaled), -%llu evicted | copies %zu (%llu stale)",
                (unsigned)g_fps_game, (unsigned)g_fps_vi, (unsigned long long)g_repeats, xfb_addr, seen.c_str(), g_tex.size(), (unsigned long long)g_tex_created,
                (unsigned long long)g_tex_upscaled, (unsigned long long)g_tex_evicted, g_efb_copies.size(), (unsigned long long)g_efb_stale);
            g_repeats = 0;
            g_tex_created = g_tex_evicted = g_tex_upscaled = 0;
        }
    }
    auto it = g_xfbs.find(xfb_addr);
    if (it == g_xfbs.end() || !it->second.srv) return;  // nothing copied there yet: keep the last image
    Xfb& xb = it->second;
    xb.shown = true;
#ifdef WL_HIGHFPS
    {   // nothing new to show, or the display can't take another frame yet: skip this retrace
        static uint32_t last_addr = 0;
        static uint64_t last_version = 0;
        static int last_w = 0, last_h = 0;
        bool resized = g_client_w != last_w || g_client_h != last_h;
        if (!resized && xfb_addr == last_addr && xb.version == last_version && !rt::menu::is_open()) { g_skip_same++; return; }
        // Display busy (the GPU is behind): wait for it rather than skipping. Skipping let the game keep
        // rendering frames nobody saw, which kept the GPU saturated and the display at 5-10 Hz. Waiting
        // holds the render thread, and through the frame-lag limit the game, to what the GPU can show.
        if (g_latency_wait && WaitForSingleObject(g_latency_wait, 0) != WAIT_OBJECT_0) {
            g_skip_busy++;  // (counted as "waited" in the log)
            if (WaitForSingleObject(g_latency_wait, 100) != WAIT_OBJECT_0) return;  // occluded / minimized
        }
        last_addr = xfb_addr;
        last_version = xb.version;
        last_w = g_client_w;
        last_h = g_client_h;
    }
#endif
    present_xfb(xb, xfb_addr, true);
}

uint32_t fps_game() { return g_fps_game; }
uint32_t fps_vi() { return g_fps_vi; }
void* window() { return g_hwnd; }
int scale() { return kScale; }
bool is_fullscreen() { return g_fullscreen; }
std::string gpu_name() { return g_gpu_name; }
void toggle_fullscreen() {
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_FULLSCREEN, 0, 0);
}

uint64_t frames_presented() { return g_frames; }

// Frame pacing (render thread): VI presents arrive unevenly when a busy frame delays them; in
// fullscreen with FreeSync the display refresh follows them and flickers. An early present waits for
// its slot, but only while no further work is queued, so pacing never costs frame rate.
void pace_present() {
#ifndef WL_HIGHFPS
    static const bool on = std::getenv("WL_NO_PACING") == nullptr;
    static const uint64_t period = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return (uint64_t)(f.QuadPart / 60.0 * 0.985); }();
    static const double tick_ms = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return 1000.0 / (double)f.QuadPart; }();
    uint64_t next = g_last_present_qpc ? g_last_present_qpc + period : 0;
    uint64_t now = rt::qpc();
    if (on && g_threaded && next > now) {
        for (;;) {
            // more queued: don't hold the render thread (unless a repeat just filled the last slot)
            if (!g_last_was_repeat && g_chead.load(std::memory_order_acquire) > g_cdone.load(std::memory_order_relaxed) + 1) break;
            now = rt::qpc();
            if (now >= next) break;
            double ms = (double)(next - now) * tick_ms;
            if (ms > 1.5) {  // marked idle, so the graphics thread wakes us as soon as it queues work
                g_render_idle.store(true, std::memory_order_release);
                if (g_chead.load(std::memory_order_acquire) <= g_cdone.load(std::memory_order_relaxed) + 1)
                    WaitForSingleObject(g_render_wake, (DWORD)(ms - 1.0));
                else
                    Sleep(1);  // work queued, but the slot after a repeat is held
                g_render_idle.store(false, std::memory_order_relaxed);
            } else {
                YieldProcessor();
            }
        }
    }
#endif
}

// Steady presentation (see g_last_present_qpc): when a whole slot (+25%) has passed without a new game
// frame, show the current picture again. Called by the render thread between commands and while idle.
void steady_tick() {
    static const bool on = [] { const char* e = std::getenv("WL_STEADY"); return !e || *e != '0'; }();
    static const uint64_t freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return (uint64_t)f.QuadPart; }();
#ifdef WL_HIGHFPS
    static const uint64_t period = freq / (uint64_t)std::max(30, rt::config::get().frame_rate);
#else
    static const uint64_t period = freq / 60;
#endif
    if (!on || !g_threaded || !g_shown_addr || !g_last_present_qpc) return;
    if (rt::qpc() - g_last_present_qpc < period + period / 4) return;
    auto it = g_xfbs.find(g_shown_addr);
    if (it == g_xfbs.end() || !it->second.srv) return;
#ifdef WL_HIGHFPS
    if (g_latency_wait && WaitForSingleObject(g_latency_wait, 0) != WAIT_OBJECT_0) return;  // display busy: no extra work
#endif
    invalidate_bindings();
    present_xfb(it->second, g_shown_addr, false);
    g_repeats++;
}

void execute(Cmd& c) {
    switch (c.type) {
    case CMD_SUBMIT:
        for (int spins = 0; rt::g_vjob_done.load(std::memory_order_acquire) < c.vjob; spins++) {  // its vertices
            if (spins < 256) YieldProcessor();
            else std::this_thread::yield();
        }
        submit(c.st, &g_vring[c.v0 % kVRing], c.n, &g_iring[c.i0 % kIRing], c.ni);
        g_vdone.store(c.v0 + c.n, std::memory_order_release);
        g_idone.store(c.i0 + c.ni, std::memory_order_release);
        g_pdone.store(c.pend, std::memory_order_release);
        break;
    case CMD_COPY: {
        std::lock_guard<std::recursive_mutex> lk(g_capture_mu);
        efb_copy_impl(c.to_xfb, c.addr, c.x, c.y, c.w, c.h, c.efb_fmt, c.clear, c.clear_mask, c.clear_rgba, c.clear_z, c.copy_cmd);
        break;
    }
    case CMD_WORK:
        c.fn(c.work);
        break;
    case CMD_PRESENT:
        pace_present();
        vi_present_impl(c.addr);
        if (c.counted) rt::gpu::present_done();
        break;
    }
}

uint64_t g_spin_ticks = 0;  // ~50 us
void render_main() {
    { LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_spin_ticks = (uint64_t)f.QuadPart / 20000; }
    SetThreadDescription(GetCurrentThread(), L"Winlanders render");
    for (;;) {
        steady_tick();
        uint64_t done = g_cdone.load(std::memory_order_relaxed);
        if (done == g_chead.load(std::memory_order_acquire)) {
            // Briefly wait for more work before sleeping (the graphics thread usually has some soon).
            uint64_t spin_until = rt::qpc() + g_spin_ticks;
            while (done == g_chead.load(std::memory_order_acquire) && rt::qpc() < spin_until) YieldProcessor();
            if (done != g_chead.load(std::memory_order_acquire)) continue;
            g_render_idle.store(true, std::memory_order_release);
            if (done == g_chead.load(std::memory_order_acquire)) WaitForSingleObject(g_render_wake, 2);
            g_render_idle.store(false, std::memory_order_relaxed);
            continue;
        }
        uint64_t t0 = rt::g_prof_on ? rt::qpc() : 0;
        execute(g_cmds[done % kCmds]);
        if (rt::g_prof_on) rt::g_prof.render += rt::qpc() - t0;
        g_cdone.store(done + 1, std::memory_order_release);
        if ((done & 63) == 0 && g_producer_waiting.load(std::memory_order_acquire)) SetEvent(g_space_wake);
    }
}

// ---- public entry points (GX thread) ----
void efb_copy(bool to_xfb, uint32_t xfb_addr, int x, int y, int w, int h, int efb_fmt, bool clear, uint32_t clear_mask, uint32_t clear_rgba,
              uint32_t clear_z, uint32_t copy_cmd) {
    if (!g_dev) return;
    flush_batch();
    Cmd& c = cmd_slot();
    c.type = CMD_COPY;
    c.to_xfb = to_xfb; c.addr = xfb_addr; c.x = x; c.y = y; c.w = w; c.h = h; c.efb_fmt = efb_fmt;
    c.clear = clear; c.clear_mask = clear_mask; c.clear_rgba = clear_rgba; c.clear_z = clear_z; c.copy_cmd = copy_cmd;
    c.pend = g_phead;
    cmd_commit();
}

void vi_present(uint32_t xfb_addr, bool counted) {
    if (!g_dev) {
        if (counted) rt::gpu::present_done();
        return;
    }
    flush_batch();
    Cmd& c = cmd_slot();
    c.type = CMD_PRESENT;
    c.addr = xfb_addr;
    c.counted = counted;
    cmd_commit();
}

void* work_begin(void (*fn)(void*)) {
    Cmd& c = cmd_slot();
    c.type = CMD_WORK;
    c.fn = fn;
    return c.work;
}
void work_commit() { cmd_commit(); }
bool render_threaded() { return g_threaded; }
uint64_t render_backlog() { return g_chead_local - g_cdone.load(std::memory_order_relaxed); }

void finish() {
    if (!g_threaded) return;
    while (g_cdone.load(std::memory_order_acquire) < g_chead_local) Sleep(0);
}

void start_render_thread() {
    const char* e = std::getenv("WL_RENDER_THREAD");
    bool on = e ? *e != '0' : rt::config::get().render_thread;
    if (!on) {
        log("video", "Direct3D on the graphics thread (RenderThread = false)");
        return;
    }
    g_render_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_space_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_threaded = true;
    std::thread(render_main).detach();
    log("video", "Direct3D running on its own render thread");
}

}  // namespace rt::video
