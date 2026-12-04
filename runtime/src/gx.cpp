// SPDX-License-Identifier: GPL-2.0-or-later
// GX command processor: parses the command stream, keeps CP/BP/XF state, decodes and
// transforms vertices, and hands triangles + state to the host renderer.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <utility>
#include <array>
#include <emmintrin.h>
#include <memory>
#include <atomic>
#include <new>
#include <thread>
#include <bit>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>
#include <unordered_set>

#include "gx.h"
#include <cstdio>
#include <cstdlib>
#include "rt.h"
#include "config.h"
#include "video/video.h"
#include "video/texture.h"

#ifdef WL_PROF_FUNCS
#define WL_PROF_NOINLINE __declspec(noinline)
#else
#define WL_PROF_NOINLINE
#endif

namespace rt {
uint64_t g_vjob_issued = 0;
std::atomic<uint64_t> g_vjob_done{0};
}  // namespace rt

namespace rt::gx {
void vertex_drain();
namespace {

std::vector<uint8_t> g_buf;  // bytes not yet consumed
size_t g_pos = 0;
uint32_t g_cp[0x100];
uint32_t g_bp[0x100];
uint32_t g_xf[0x1100];
uint32_t g_bp_mask = 0xFFFFFF;
uint8_t g_tmem_tlut[0x80000];  // palette half of TMEM
float g_tev_reg[4][4];         // PREV, C0, C1, C2 (rgba, from BP 0xE0..0xE7)
float g_tev_konst[4][4];       // K0..K3
bool g_video = false;

// ---- GX recorder (see gx.h) ----
struct Recorder {
    bool armed = false, recording = false, write_pending = false;
    uint64_t start_tb = 0;
    int frames = 0, seen = 0;
    uint64_t min_draws = 0, last_draws = 0;  // start only after a frame with at least min_draws draws
    std::vector<uint8_t> state, mem1, mem2, fifo;
    // Memory the GX reads while recording, when it differs from what the replay's memory holds at that
    // point (`shadow`: the start snapshot + earlier patches): {fifo offset u64, va u32, len u32, bytes}.
    // The game writes vertex data and matrices (skinning) during a frame; a start snapshot alone
    // replays those characters with stale data.
    std::vector<uint8_t> shadow, patches;
    std::unordered_set<uint64_t> tex_seen;  // textures recorded this frame
    std::string path = "fifo_record.bin";
} g_rec;
bool g_rec_reads = false;  // recording: report GX memory reads (rec_read)
void rec_read(uint32_t va, uint32_t n) {
    uint32_t pa = va & 0x1FFFFFFFu;
    uint64_t off;
    if (pa < 0x01800000u) off = pa;
    else if (pa >= 0x10000000u && pa < 0x14000000u) off = 0x01800000u + (pa - 0x10000000u);
    else return;
    if (off >= g_rec.shadow.size()) return;
    n = (uint32_t)std::min<uint64_t>(n, g_rec.shadow.size() - off);
    const uint8_t* cur = ptr(pa | 0x80000000u);
    if (std::memcmp(&g_rec.shadow[off], cur, n) == 0) return;
    std::memcpy(&g_rec.shadow[off], cur, n);
    uint64_t at = g_rec.fifo.size();
    uint32_t hdr[2] = {pa | 0x80000000u, n};
    g_rec.patches.insert(g_rec.patches.end(), (const uint8_t*)&at, (const uint8_t*)&at + 8);
    g_rec.patches.insert(g_rec.patches.end(), (const uint8_t*)hdr, (const uint8_t*)hdr + 8);
    g_rec.patches.insert(g_rec.patches.end(), cur, cur + n);
}
std::atomic<bool> g_rec_request{false};  // RecordReplay key
uint32_t g_last_xfb = 0;
void rec_init() {
    static bool done = false;
    if (done) return;
    done = true;
    const char* e = std::getenv("WL_FIFO_RECORD");
    if (!e) return;
    double secs = std::atof(e);
    g_rec.frames = 2;
    if (const char* c = std::strchr(e, ',')) {
        g_rec.frames = std::max(1, std::atoi(c + 1));
        if (const char* d = std::strchr(c + 1, ',')) g_rec.min_draws = std::strtoull(d + 1, nullptr, 10);
    }
    g_rec.start_tb = (uint64_t)(secs * kTbHz);
    g_rec.armed = true;
}

Stats g_stats;

constexpr int kCompSize[8] = {1, 1, 2, 2, 4, 0, 0, 0};  // u8 s8 u16 s16 f32
constexpr int kColSize[8] = {2, 3, 4, 2, 3, 4, 0, 0};   // 565 888 888x 4444 6666 8888

int index_size(uint32_t type) { return type == 2 ? 1 : type == 3 ? 2 : 0; }
uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
float xf_f(uint32_t a) { return std::bit_cast<float>(g_xf[a]); }
// The render state depends only on BP registers and XF registers (0x1000+); set when either changes.
bool g_state_dirty = true;
// Lights (XF 0x600-0x67F) and material/ambient colours (0x100A-0x100D) are unpacked once and
// reused until the game writes them again.
bool g_lights_dirty = true;
// Projective texgens divided per pixel (WL_STQ_PER_VERTEX=1: the old per-vertex divide, for comparisons).
const bool g_per_pixel_stq = std::getenv("WL_STQ_PER_VERTEX") == nullptr;
bool env_allows(const char* env) {
    const char* e = std::getenv(env);
    return !e || *e != '0';
}
// Lighting = Enhanced parts; the setting can change at any time (in-game menu).
bool ppl_on() { static const bool env = env_allows("WL_PPL"); return env && config::get().lighting == 1; }
bool ao_on() { static const bool env = env_allows("WL_SSAO"); return env && config::get().lighting == 1; }
uint64_t g_light_gen = 1;  // bumped whenever the light registers are re-read

template <class T> void put_raw(std::vector<uint8_t>& o, const T& v) {
    const uint8_t* b = (const uint8_t*)&v;
    o.insert(o.end(), b, b + sizeof(T));
}
template <class T> void get_raw(const uint8_t*& p, T& v) { std::memcpy(&v, p, sizeof(T)); p += sizeof(T); }
void save_state_impl(std::vector<uint8_t>& o) {
    o.clear();
    put_raw(o, g_cp); put_raw(o, g_bp); put_raw(o, g_xf); put_raw(o, g_bp_mask);
    put_raw(o, g_tmem_tlut); put_raw(o, g_tev_reg); put_raw(o, g_tev_konst);
}
inline void xf_touched(uint32_t addr, uint32_t count) {
    if (addr + count > 0x1000) g_state_dirty = true;
    if ((addr < 0x680 && addr + count > 0x600) || (addr <= 0x100D && addr + count > 0x100A)) g_lights_dirty = true;
}

struct Vat {
    uint32_t pos_cnt, pos_fmt, pos_shift;
    uint32_t nrm_cnt, nrm_fmt, nrm_idx3;
    uint32_t col_fmt[2];
    uint32_t tex_cnt[8], tex_fmt[8], tex_shift[8];
};
Vat vat(int n) {
    uint32_t a = g_cp[0x70 + n], b = g_cp[0x80 + n], c = g_cp[0x90 + n];
    Vat v{};
    v.pos_cnt = a & 1; v.pos_fmt = (a >> 1) & 7; v.pos_shift = (a >> 4) & 31;
    v.nrm_cnt = (a >> 9) & 1; v.nrm_fmt = (a >> 10) & 7; v.nrm_idx3 = (a >> 31) & 1;
    v.col_fmt[0] = (a >> 14) & 7; v.col_fmt[1] = (a >> 18) & 7;
    v.tex_cnt[0] = (a >> 21) & 1; v.tex_fmt[0] = (a >> 22) & 7; v.tex_shift[0] = (a >> 25) & 31;
    v.tex_cnt[1] = b & 1; v.tex_fmt[1] = (b >> 1) & 7; v.tex_shift[1] = (b >> 4) & 31;
    v.tex_cnt[2] = (b >> 9) & 1; v.tex_fmt[2] = (b >> 10) & 7; v.tex_shift[2] = (b >> 13) & 31;
    v.tex_cnt[3] = (b >> 18) & 1; v.tex_fmt[3] = (b >> 19) & 7; v.tex_shift[3] = (b >> 22) & 31;
    v.tex_cnt[4] = (b >> 27) & 1; v.tex_fmt[4] = (b >> 28) & 7; v.tex_shift[4] = c & 31;
    v.tex_cnt[5] = (c >> 5) & 1; v.tex_fmt[5] = (c >> 6) & 7; v.tex_shift[5] = (c >> 9) & 31;
    v.tex_cnt[6] = (c >> 14) & 1; v.tex_fmt[6] = (c >> 15) & 7; v.tex_shift[6] = (c >> 18) & 31;
    v.tex_cnt[7] = (c >> 23) & 1; v.tex_fmt[7] = (c >> 24) & 7; v.tex_shift[7] = (c >> 27) & 31;
    return v;
}

int vertex_size(int n) {
    uint32_t lo = g_cp[0x50], hi = g_cp[0x60];
    Vat v = vat(n);
    int size = 0;
    for (int i = 0; i < 9; i++) size += (lo >> i) & 1;  // matrix indices
    auto attr = [&](uint32_t type, int direct) { size += type == 1 ? direct : index_size(type); };
    attr((lo >> 9) & 3, (v.pos_cnt ? 3 : 2) * kCompSize[v.pos_fmt]);
    {
        uint32_t t = (lo >> 11) & 3;
        if (t == 1) size += (v.nrm_cnt ? 9 : 3) * kCompSize[v.nrm_fmt];
        else if (t >= 2) size += index_size(t) * ((v.nrm_cnt && v.nrm_idx3) ? 3 : 1);
    }
    attr((lo >> 13) & 3, kColSize[v.col_fmt[0]]);
    attr((lo >> 15) & 3, kColSize[v.col_fmt[1]]);
    for (int i = 0; i < 8; i++) attr((hi >> (i * 2)) & 3, (v.tex_cnt[i] ? 2 : 1) * kCompSize[v.tex_fmt[i]]);
    return size;
}

// ---------------- vertex decode ----------------

constexpr std::array<float, 32> kShiftScale = [] {  // 2^-shift
    std::array<float, 32> t{};
    float v = 1.0f;
    for (int i = 0; i < 32; i++) { t[i] = v; v *= 0.5f; }
    return t;
}();
WL_PROF_NOINLINE float comp(const uint8_t*& p, uint32_t fmt, uint32_t shift) {
    float scale = kShiftScale[shift & 31];
    switch (fmt) {
    case 0: { float v = *p; p += 1; return v * scale; }
    case 1: { float v = (int8_t)*p; p += 1; return v * scale; }
    case 2: { float v = be16(p); p += 2; return v * scale; }
    case 3: { float v = (int16_t)be16(p); p += 2; return v * scale; }
    default: { float v = std::bit_cast<float>(be32(p)); p += 4; return v; }
    }
}

WL_PROF_NOINLINE inline uint32_t pack_rgba8(const float c[4]) {  // [0,1] floats -> RGBA8 (r in the low byte)
    __m128 v = _mm_loadu_ps(c);
    v = _mm_min_ps(_mm_max_ps(v, _mm_setzero_ps()), _mm_set1_ps(1.0f));
    v = _mm_add_ps(_mm_mul_ps(v, _mm_set1_ps(255.0f)), _mm_set1_ps(0.5f));
    __m128i i = _mm_cvttps_epi32(v);  // truncate (+0.5 above): same rounding as before
    i = _mm_packs_epi32(i, i);
    i = _mm_packus_epi16(i, i);
    return (uint32_t)_mm_cvtsi128_si32(i);
}
void color(const uint8_t* p, uint32_t fmt, float out[4]) {
    uint32_t r, g, b, a = 255;
    switch (fmt) {
    case 0: { uint32_t v = be16(p); r = (v >> 11) << 3; g = ((v >> 5) & 63) << 2; b = (v & 31) << 3; break; }
    case 1: case 2: r = p[0]; g = p[1]; b = p[2]; break;
    case 3: { uint32_t v = be16(p); r = (v >> 12) * 17; g = ((v >> 8) & 15) * 17; b = ((v >> 4) & 15) * 17; a = (v & 15) * 17; break; }
    case 4: {
        uint32_t v = (uint32_t)p[0] << 16 | p[1] << 8 | p[2];
        r = ((v >> 18) & 63) << 2; g = ((v >> 12) & 63) << 2; b = ((v >> 6) & 63) << 2; a = (v & 63) << 2;
        break;
    }
    default: r = p[0]; g = p[1]; b = p[2]; a = p[3]; break;
    }
    constexpr float k = 1.0f / 255.0f;
    out[0] = (float)r * k; out[1] = (float)g * k; out[2] = (float)b * k; out[3] = (float)a * k;
}

WL_PROF_NOINLINE const uint8_t* array_ptr(int attr, uint32_t index) {
    uint32_t base = g_cp[0xA0 + attr] & 0x3FFFFFFF, stride = g_cp[0xB0 + attr] & 0xFF;
    uint32_t va = (base + index * stride) | 0x80000000u;
    static const uint8_t zero[64] = {};
    // va is in 0x80000000..0xBFFFFFFF: RAM is MEM1 (24 MB) and MEM2 (64 MB) there
    bool ram = (va - 0x80000000u) <= mem::kMem1Size - 16 || (va - 0x90000000u) <= mem::kMem2Size - 16;
    if (ram && g_rec_reads) rec_read(va, stride ? std::min<uint32_t>(stride, 64) : 16);
    return ram ? ptr(va) : zero;
}

struct InVertex {  // fields the transform reads most come first (fewer cache lines across threads)
    float pos[3];
    uint32_t colp[2];  // colours as RGBA8 (r in the low byte)
    float tex[8][2];
    float nrm[3];
    bool has_nrm;
    bool has_col[2];
    float col[2][4];   // the same colours as floats (lighting)
    uint32_t pnmtx;
    uint32_t texmtx[8];
};

// Decodes one vertex at p (advances p).
void decode_vertex(const uint8_t*& p, const Vat& v, InVertex& o) {
    uint32_t lo = g_cp[0x50], hi = g_cp[0x60];
    uint32_t ma = g_cp[0x30], mb = g_cp[0x40];
    o.pnmtx = ma & 63;
    for (int i = 0; i < 4; i++) o.texmtx[i] = (ma >> (6 + 6 * i)) & 63;
    for (int i = 0; i < 4; i++) o.texmtx[4 + i] = (mb >> (6 * i)) & 63;
    if (lo & 1) o.pnmtx = *p++ & 63;
    for (int i = 0; i < 8; i++)
        if ((lo >> (1 + i)) & 1) o.texmtx[i] = *p++ & 63;

    auto source = [&](uint32_t type, int attr) -> const uint8_t* {
        if (type == 2) return array_ptr(attr, *p++);
        if (type == 3) { uint32_t i = be16(p); p += 2; return array_ptr(attr, i); }
        return nullptr;  // direct: read in place
    };
    // position
    {
        uint32_t t = (lo >> 9) & 3;
        const uint8_t* s = source(t, 0);
        const uint8_t*& q = s ? s : p;
        o.pos[0] = comp(q, v.pos_fmt, v.pos_shift);
        o.pos[1] = comp(q, v.pos_fmt, v.pos_shift);
        o.pos[2] = v.pos_cnt ? comp(q, v.pos_fmt, v.pos_shift) : 0.0f;
    }
    // normal (NBT: the first of the three vectors is the normal)
    {
        uint32_t t = (lo >> 11) & 3;
        uint32_t shift = v.nrm_fmt == 1 ? 6 : v.nrm_fmt == 3 ? 14 : 0;  // s8: 1.6, s16: 1.14
        o.has_nrm = t != 0;
        if (t == 1) {
            const uint8_t* q = p;
            for (int i = 0; i < 3; i++) o.nrm[i] = comp(q, v.nrm_fmt, shift);
            p += (v.nrm_cnt ? 9 : 3) * kCompSize[v.nrm_fmt];
        } else if (t >= 2) {
            uint32_t idx = t == 2 ? *p : be16(p);
            p += index_size(t) * ((v.nrm_cnt && v.nrm_idx3) ? 3 : 1);
            const uint8_t* q = array_ptr(1, idx);
            for (int i = 0; i < 3; i++) o.nrm[i] = comp(q, v.nrm_fmt, shift);
        }
    }
    for (int c = 0; c < 2; c++) {
        uint32_t t = (lo >> (13 + 2 * c)) & 3;
        o.has_col[c] = t != 0;
        if (!t) continue;
        const uint8_t* s = source(t, 2 + c);
        if (s) color(s, v.col_fmt[c], o.col[c]);
        else { color(p, v.col_fmt[c], o.col[c]); p += kColSize[v.col_fmt[c]]; }
    }
    for (int i = 0; i < 8; i++) {
        uint32_t t = (hi >> (2 * i)) & 3;
        o.tex[i][0] = o.tex[i][1] = 0;
        if (!t) continue;
        const uint8_t* s = source(t, 4 + i);
        const uint8_t*& q = s ? s : p;
        o.tex[i][0] = comp(q, v.tex_fmt[i], v.tex_shift[i]);
        o.tex[i][1] = v.tex_cnt[i] ? comp(q, v.tex_fmt[i], v.tex_shift[i]) : 0.0f;
    }
}

// The vertex format, decoded once per draw: which attributes are present, how each is sent
// (direct / 8-bit index / 16-bit index), and which matrix indices come per vertex. Decoding a
// vertex then touches only the attributes this draw uses (same results as decode_vertex).
struct DecodePlan {
    uint32_t pn_def, tm_def[8];
    bool pn_pv;
    uint8_t tm_pv_mask;  // bit n: texture matrix n index is sent per vertex
    uint32_t pos_t, nrm_t, nrm_shift, col_t[2];
    int ntex;
    uint8_t tex_i[8], tex_t[8];
};
void plan_decode(DecodePlan& d, const Vat& v) {
    uint32_t lo = g_cp[0x50], hi = g_cp[0x60], ma = g_cp[0x30], mb = g_cp[0x40];
    d.pn_def = ma & 63;
    for (int i = 0; i < 4; i++) d.tm_def[i] = (ma >> (6 + 6 * i)) & 63;
    for (int i = 0; i < 4; i++) d.tm_def[4 + i] = (mb >> (6 * i)) & 63;
    d.pn_pv = lo & 1;
    d.tm_pv_mask = (uint8_t)((lo >> 1) & 0xFF);
    d.pos_t = (lo >> 9) & 3;
    d.nrm_t = (lo >> 11) & 3;
    d.nrm_shift = v.nrm_fmt == 1 ? 6 : v.nrm_fmt == 3 ? 14 : 0;
    d.col_t[0] = (lo >> 13) & 3;
    d.col_t[1] = (lo >> 15) & 3;
    d.ntex = 0;
    for (int i = 0; i < 8; i++) {
        uint32_t t = (hi >> (2 * i)) & 3;
        if (t) { d.tex_i[d.ntex] = (uint8_t)i; d.tex_t[d.ntex] = (uint8_t)t; d.ntex++; }
    }
}
WL_PROF_NOINLINE void decode_planned(const uint8_t*& p, const Vat& v, const DecodePlan& d, InVertex& o) {
    o.pnmtx = d.pn_def;
    for (int i = 0; i < 8; i++) o.texmtx[i] = d.tm_def[i];
    if (d.pn_pv) o.pnmtx = *p++ & 63;
    if (d.tm_pv_mask)
        for (int i = 0; i < 8; i++)
            if ((d.tm_pv_mask >> i) & 1) o.texmtx[i] = *p++ & 63;
    auto source = [&](uint32_t type, int attr) -> const uint8_t* {
        if (type == 2) return array_ptr(attr, *p++);
        if (type == 3) { uint32_t i = be16(p); p += 2; return array_ptr(attr, i); }
        return nullptr;
    };
    {   // position
        const uint8_t* s = source(d.pos_t, 0);
        const uint8_t*& q = s ? s : p;
        o.pos[0] = comp(q, v.pos_fmt, v.pos_shift);
        o.pos[1] = comp(q, v.pos_fmt, v.pos_shift);
        o.pos[2] = v.pos_cnt ? comp(q, v.pos_fmt, v.pos_shift) : 0.0f;
    }
    o.has_nrm = d.nrm_t != 0;
    if (d.nrm_t == 1) {
        const uint8_t* q = p;
        for (int i = 0; i < 3; i++) o.nrm[i] = comp(q, v.nrm_fmt, d.nrm_shift);
        p += (v.nrm_cnt ? 9 : 3) * kCompSize[v.nrm_fmt];
    } else if (d.nrm_t >= 2) {
        uint32_t idx = d.nrm_t == 2 ? *p : be16(p);
        p += index_size(d.nrm_t) * ((v.nrm_cnt && v.nrm_idx3) ? 3 : 1);
        const uint8_t* q = array_ptr(1, idx);
        for (int i = 0; i < 3; i++) o.nrm[i] = comp(q, v.nrm_fmt, d.nrm_shift);
    }
    for (int c = 0; c < 2; c++) {
        uint32_t t = d.col_t[c];
        o.has_col[c] = t != 0;
        if (!t) continue;
        const uint8_t* s = source(t, 2 + c);
        if (s) color(s, v.col_fmt[c], o.col[c]);
        else { color(p, v.col_fmt[c], o.col[c]); p += kColSize[v.col_fmt[c]]; }
    }
    for (int k = 0; k < d.ntex; k++) {
        int i = d.tex_i[k];
        const uint8_t* s = source(d.tex_t[k], 4 + i);
        const uint8_t*& q = s ? s : p;
        o.tex[i][0] = comp(q, v.tex_fmt[i], v.tex_shift[i]);
        o.tex[i][1] = v.tex_cnt[i] ? comp(q, v.tex_fmt[i], v.tex_shift[i]) : 0.0f;
    }
}


// ---- specialised vertex decoder ----
// A draw's vertices all have the same size, so each attribute is decoded in its own loop over
// the draw's vertices, by a function instantiated for its exact encoding (direct / 8-bit /
// 16-bit index, component format, component count): no format branching per vertex.
struct DStep;
using DecFn = void (*)(const uint8_t* p, uint32_t vsize, uint32_t n, InVertex* o, const DStep& s);
struct DStep {
    DecFn fn;
    int slot;          // texcoord index / colour channel
    float scale;
    uint32_t off;      // byte offset of the attribute inside a vertex
    uint32_t size;     // bytes the attribute takes in a vertex
    uint32_t fmt;      // colour format
    bool floats;       // colours: also store as floats (lighting needs them)
    uint32_t base, stride;  // indexed: array base (guest virtual) and stride
};
template <int F> constexpr uint32_t kCsz = F < 2 ? 1 : F < 4 ? 2 : 4;
template <int F> inline float rdc(const uint8_t* q, float sc) {
    if constexpr (F == 0) return (float)q[0] * sc;
    else if constexpr (F == 1) return (float)(int8_t)q[0] * sc;
    else if constexpr (F == 2) return (float)be16(q) * sc;
    else if constexpr (F == 3) return (float)(int16_t)be16(q) * sc;
    else return std::bit_cast<float>(be32(q));
}
inline const uint8_t* array_at(const DStep& s, uint32_t idx) {
    static const uint8_t zero[64] = {};
    uint32_t va = s.base + idx * s.stride;
    bool ram = (va - 0x80000000u) <= mem::kMem1Size - 16 || (va - 0x90000000u) <= mem::kMem2Size - 16;
    if (ram && g_rec_reads) rec_read(va, s.stride ? std::min<uint32_t>(s.stride, 64) : 16);
    return ram ? ptr(va) : zero;
}
template <int T> inline const uint8_t* fetch(const uint8_t* p, const DStep& s) {
    if constexpr (T == 1) return p;
    else if constexpr (T == 2) return array_at(s, p[0]);
    else return array_at(s, be16(p));
}
template <int T, int F, int N> void dec_pos(const uint8_t* p, uint32_t vs, uint32_t n, InVertex* o, const DStep& s) {
    p += s.off;
    for (uint32_t i = 0; i < n; i++, p += vs) {
        const uint8_t* q = fetch<T>(p, s);
        o[i].pos[0] = rdc<F>(q, s.scale);
        o[i].pos[1] = rdc<F>(q + kCsz<F>, s.scale);
        o[i].pos[2] = N == 3 ? rdc<F>(q + 2 * kCsz<F>, s.scale) : 0.0f;
    }
}
template <int T, int F, int N> void dec_tex(const uint8_t* p, uint32_t vs, uint32_t n, InVertex* o, const DStep& s) {
    p += s.off;
    const int t = s.slot;
    for (uint32_t i = 0; i < n; i++, p += vs) {
        const uint8_t* q = fetch<T>(p, s);
        o[i].tex[t][0] = rdc<F>(q, s.scale);
        o[i].tex[t][1] = N == 2 ? rdc<F>(q + kCsz<F>, s.scale) : 0.0f;
    }
}
template <int T, int F> void dec_nrm(const uint8_t* p, uint32_t vs, uint32_t n, InVertex* o, const DStep& s) {
    p += s.off;
    for (uint32_t i = 0; i < n; i++, p += vs) {
        const uint8_t* q = fetch<T>(p, s);
        o[i].nrm[0] = rdc<F>(q, s.scale);
        o[i].nrm[1] = rdc<F>(q + kCsz<F>, s.scale);
        o[i].nrm[2] = rdc<F>(q + 2 * kCsz<F>, s.scale);
    }
}
// Packed RGBA8 straight from the integer channels (identical to pack_rgba8(color(...))).
inline uint32_t color_packed(const uint8_t* p, uint32_t fmt) {
    switch (fmt) {
    case 0: { uint32_t v = be16(p); return ((v >> 11) << 3) | (((v >> 5) & 63) << 2) << 8 | ((v & 31) << 3) << 16 | 0xFF000000u; }
    case 1: case 2: return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | 0xFF000000u;
    case 3: { uint32_t v = be16(p); return (v >> 12) * 17 | (((v >> 8) & 15) * 17) << 8 | (((v >> 4) & 15) * 17) << 16 | ((v & 15) * 17) << 24; }
    case 4: {
        uint32_t v = (uint32_t)p[0] << 16 | p[1] << 8 | p[2];
        return (((v >> 18) & 63) << 2) | (((v >> 12) & 63) << 2) << 8 | (((v >> 6) & 63) << 2) << 16 | ((v & 63) << 2) << 24;
    }
    default: { uint32_t v; std::memcpy(&v, p, 4); return v; }  // RGBA8: bytes r, g, b, a
    }
}
template <int T> void dec_col(const uint8_t* p, uint32_t vs, uint32_t n, InVertex* o, const DStep& s) {
    p += s.off;
    const int c = s.slot;
    if (!s.floats) {  // unlit: only the packed colour is used
        for (uint32_t i = 0; i < n; i++, p += vs) o[i].colp[c] = color_packed(fetch<T>(p, s), s.fmt);
        return;
    }
    for (uint32_t i = 0; i < n; i++, p += vs) {
        const uint8_t* q = fetch<T>(p, s);
        float f[4];
        color(q, s.fmt, f);
        o[i].colp[c] = color_packed(q, s.fmt);
        std::memcpy(o[i].col[c], f, sizeof f);
    }
}
template <size_t... I> constexpr std::array<DecFn, 30> make_pos(std::index_sequence<I...>) {
    return {&dec_pos<(int)(I / 10) + 1, (int)(I / 2 % 5), (int)(I % 2) + 2>...};
}
template <size_t... I> constexpr std::array<DecFn, 30> make_tex(std::index_sequence<I...>) {
    return {&dec_tex<(int)(I / 10) + 1, (int)(I / 2 % 5), (int)(I % 2) + 1>...};
}
template <size_t... I> constexpr std::array<DecFn, 15> make_nrm(std::index_sequence<I...>) {
    return {&dec_nrm<(int)(I / 5) + 1, (int)(I % 5)>...};
}
constexpr auto kDecPos = make_pos(std::make_index_sequence<30>{});
constexpr auto kDecTex = make_tex(std::make_index_sequence<30>{});
constexpr auto kDecNrm = make_nrm(std::make_index_sequence<15>{});
constexpr DecFn kDecCol[3] = {&dec_col<1>, &dec_col<2>, &dec_col<3>};

struct FastPlan {
    DStep steps[12];
    int n = 0;
    uint32_t vsize = 0;    // bytes per vertex
    uint32_t zero_tex = 0; // texcoord slots the vertex does not carry (texgen reads them as 0)
};
void plan_fast(FastPlan& f, const DecodePlan& d, const Vat& v, bool lit) {
    f.n = 0;
    uint32_t off = (d.pn_pv ? 1 : 0) + (uint32_t)std::popcount((unsigned)d.tm_pv_mask);
    auto add = [&](DecFn fn, int attr, uint32_t type, uint32_t direct, uint32_t nidx) -> DStep& {
        DStep& s = f.steps[f.n++];
        s = DStep{};
        s.fn = fn;
        s.off = off;
        s.size = type == 1 ? direct : type == 2 ? nidx : 2 * nidx;
        off += s.size;
        s.base = (g_cp[0xA0 + attr] & 0x3FFFFFFF) | 0x80000000u;
        s.stride = g_cp[0xB0 + attr] & 0xFF;
        return s;
    };
    auto fmt5 = [](uint32_t f) { return f > 4 ? 4u : f; };
    if (d.pos_t) {
        uint32_t F = fmt5(v.pos_fmt), N = v.pos_cnt ? 3 : 2;
        DStep& s = add(kDecPos[(d.pos_t - 1) * 10 + F * 2 + (N - 2)], 0, d.pos_t, N * kCompSize[v.pos_fmt], 1);
        s.scale = kShiftScale[v.pos_shift & 31];
    }
    if (d.nrm_t) {
        uint32_t F = fmt5(v.nrm_fmt);
        DStep& s = add(kDecNrm[(d.nrm_t - 1) * 5 + F], 1, d.nrm_t, (v.nrm_cnt ? 9 : 3) * kCompSize[v.nrm_fmt],
                       (v.nrm_cnt && v.nrm_idx3) ? 3 : 1);
        s.scale = kShiftScale[d.nrm_shift & 31];
    }
    for (int c = 0; c < 2; c++) {
        if (!d.col_t[c]) continue;
        DStep& s = add(kDecCol[d.col_t[c] - 1], 2 + c, d.col_t[c], kColSize[v.col_fmt[c]], 1);
        s.slot = c;
        s.fmt = v.col_fmt[c];
        s.floats = lit;
    }
    f.zero_tex = 0xFF;
    for (int k = 0; k < d.ntex; k++) {
        int i = d.tex_i[k];
        uint32_t F = fmt5(v.tex_fmt[i]), N = v.tex_cnt[i] ? 2 : 1;
        DStep& s = add(kDecTex[(d.tex_t[k] - 1) * 10 + F * 2 + (N - 1)], 4 + i, d.tex_t[k], N * kCompSize[v.tex_fmt[i]], 1);
        s.slot = i;
        s.scale = kShiftScale[v.tex_shift[i] & 31];
        f.zero_tex &= ~(1u << i);
    }
    f.vsize = off;
}
// Decodes `n` vertices at p into o.
void decode_fast(const uint8_t* p, uint32_t n, const DecodePlan& d, const FastPlan& f, InVertex* o, bool header) {
    bool has_col0 = d.col_t[0] != 0, has_col1 = d.col_t[1] != 0, has_nrm = d.nrm_t != 0;
    if (!header) {  // matrix indices / presence flags unused by this draw: only zero the texcoords texgen reads
        if (f.zero_tex)
            for (uint32_t i = 0; i < n; i++)
                for (uint32_t t = f.zero_tex; t; t &= t - 1) {
                    int k = std::countr_zero(t);
                    o[i].tex[k][0] = o[i].tex[k][1] = 0.0f;
                }
        for (int k = 0; k < f.n; k++) f.steps[k].fn(p, f.vsize, n, o, f.steps[k]);
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        InVertex& v = o[i];
        const uint8_t* q = p + i * f.vsize;
        v.pnmtx = d.pn_pv ? (*q++ & 63) : d.pn_def;
        for (int t = 0; t < 8; t++) v.texmtx[t] = ((d.tm_pv_mask >> t) & 1) ? (*q++ & 63) : d.tm_def[t];
        v.has_col[0] = has_col0; v.has_col[1] = has_col1; v.has_nrm = has_nrm;
        for (uint32_t t = f.zero_tex; t; t &= t - 1) {
            int k = std::countr_zero(t);
            v.tex[k][0] = v.tex[k][1] = 0.0f;
        }
    }
    for (int k = 0; k < f.n; k++) f.steps[k].fn(p, f.vsize, n, o, f.steps[k]);
}

// 3x4 (or 3x3 normal) matrices preloaded from XF memory once per draw.
inline void load_xf(uint32_t base, float* m, int n) { for (int i = 0; i < n; i++) m[i] = xf_f(base + i); }
inline void mul34m(const float* m, const float in[4], float out[3], int rows) {
    for (int r = 0; r < rows; r++)
        out[r] = m[r * 4] * in[0] + m[r * 4 + 1] * in[1] + m[r * 4 + 2] * in[2] + m[r * 4 + 3] * in[3];
}

// ---------------- transform ----------------

void mul34(uint32_t base, const float in[4], float out[3], int rows = 3) {
    for (int r = 0; r < rows; r++) {
        uint32_t a = base + r * 4;
        out[r] = xf_f(a) * in[0] + xf_f(a + 1) * in[1] + xf_f(a + 2) * in[2] + xf_f(a + 3) * in[3];
    }
}

void unpack_rgba(uint32_t c, float out[4]) {
    out[0] = (c >> 24) / 255.0f; out[1] = ((c >> 16) & 255) / 255.0f; out[2] = ((c >> 8) & 255) / 255.0f; out[3] = (c & 255) / 255.0f;
}

// Sum of lights selected by a channel control word, evaluated at view-space P with normal N.
// Channel control: bit0 material src, bit1 lighting on, bits2-5 lights 0-3, bit6 ambient src,
// bits7-8 diffuse fn (0 none, 1 sign, 2 clamp), bit9 attenuation on, bit10 spot (else specular),
// bits11-14 lights 4-7. Light i at XF 0x600+16i: +3 colour, +4..6 A0-2, +7..9 K0-2, +10 pos, +13 dir.
// Light and material registers, unpacked once per draw (they cannot change inside a primitive).
struct LightRegs {
    float col[8][4], pos[8][3], dir[8][3], spec_dir[8][3], a[8][3], k[8][3];
    float mat[2][4], amb[2][4];
} g_lr;
void prepare_lighting() {
    for (int i = 0; i < 8; i++) {
        uint32_t L = 0x600 + i * 16;
        unpack_rgba(g_xf[L + 3], g_lr.col[i]);
        for (int k = 0; k < 3; k++) {
            g_lr.a[i][k] = xf_f(L + 4 + k);
            g_lr.k[i][k] = xf_f(L + 7 + k);
            g_lr.pos[i][k] = xf_f(L + 10 + k);
            g_lr.dir[i][k] = xf_f(L + 13 + k);
        }
        const float* lp = g_lr.pos[i];
        float len = std::sqrt(lp[0] * lp[0] + lp[1] * lp[1] + lp[2] * lp[2]);
        for (int k = 0; k < 3; k++) g_lr.spec_dir[i][k] = len > 0 ? lp[k] / len : 0;
    }
    for (int ch = 0; ch < 2; ch++) {
        unpack_rgba(g_xf[0x100C + ch], g_lr.mat[ch]);
        unpack_rgba(g_xf[0x100A + ch], g_lr.amb[ch]);
    }
}

WL_PROF_NOINLINE void light_sum(uint32_t ctl, const float P[3], const float N[3], float acc[4]) {
    uint32_t mask = ((ctl >> 2) & 15) | ((ctl >> 7) & 0xF0);
    uint32_t dfn = (ctl >> 7) & 3;
    bool atten = (ctl >> 9) & 1, spot = (ctl >> 10) & 1;
    for (int i = 0; i < 8; i++) {
        if (!(mask & (1u << i))) continue;
        const float* lc = g_lr.col[i];
        const float* lp = g_lr.pos[i];
        const float* ld = g_lr.dir[i];
        float a0 = g_lr.a[i][0], a1 = g_lr.a[i][1], a2 = g_lr.a[i][2], k0 = g_lr.k[i][0], k1 = g_lr.k[i][1], k2 = g_lr.k[i][2];
        float dir[3], att = 1.0f;
        if (atten && !spot) {  // specular: light position holds the direction to the light
            for (int k = 0; k < 3; k++) dir[k] = g_lr.spec_dir[i][k];
            float nd = N[0] * dir[0] + N[1] * dir[1] + N[2] * dir[2];
            float h = nd >= 0 ? std::max(0.0f, N[0] * ld[0] + N[1] * ld[1] + N[2] * ld[2]) : 0.0f;
            att = std::max(0.0f, a0 + a1 * h + a2 * h * h) / std::max(1e-6f, k0 + k1 * h + k2 * h * h);
        } else {
            float d[3] = {lp[0] - P[0], lp[1] - P[1], lp[2] - P[2]};
            float d2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2], dist = std::sqrt(d2);
            for (int k = 0; k < 3; k++) dir[k] = dist > 0 ? d[k] / dist : 0;
            if (atten) {  // spot: angular falloff over distance falloff
                float c = std::max(0.0f, dir[0] * ld[0] + dir[1] * ld[1] + dir[2] * ld[2]);
                att = std::max(0.0f, a0 + a1 * c + a2 * c * c) / std::max(1e-6f, k0 + k1 * dist + k2 * d2);
            }
        }
        float diff = 1.0f;
        if (dfn) {
            float nd = N[0] * dir[0] + N[1] * dir[1] + N[2] * dir[2];
            diff = dfn == 2 ? std::max(0.0f, nd) : nd;
        }
        for (int k = 0; k < 4; k++) acc[k] += lc[k] * diff * att;
    }
}

// Vertex colour a channel reads (as color_channel): its own, else channel 0's, else none (-1).
inline int fp_has_col(const InVertex& iv, int ch) { return iv.has_col[ch] ? ch : iv.has_col[0] ? 0 : -1; }
// Colour channel output from its light sums (lc: colour, la: alpha; see color_channel).
void color_finish(const InVertex& iv, int ch, uint32_t cc, uint32_t ac, const LightRegs& L, const float lc[4], const float la[4],
                  float out[4]) {
    const float* matr = L.mat[ch];
    const float* ambr = L.amb[ch];
    const float* vc = iv.has_col[ch] ? iv.col[ch] : (iv.has_col[0] ? iv.col[0] : matr);
    const float* mat = (cc & 1) ? vc : matr;
    const float* amat = (ac & 1) ? vc : matr;
    bool clit = cc & 2, alit = ac & 2;
    if (clit) {
        const float* amb = ((cc >> 6) & 1) ? vc : ambr;
        for (int k = 0; k < 3; k++) out[k] = mat[k] * std::clamp(amb[k] + lc[k], 0.0f, 1.0f);
    } else {
        for (int k = 0; k < 3; k++) out[k] = mat[k];
    }
    if (alit) {
        const float* amb = ((ac >> 6) & 1) ? vc : ambr;
        out[3] = amat[3] * std::clamp(amb[3] + la[3], 0.0f, 1.0f);
    } else {
        out[3] = amat[3];
    }
}
// Lights bits (2-5, 11-14), diffuse fn, attenuation, spot: when colour and alpha use the same
// ones, the light sum is computed once for both.
constexpr uint32_t kLightBits = 0x7FBC;
WL_PROF_NOINLINE void color_channel(const InVertex& iv, int ch, const float P[3], const float N[3], float out[4]) {
    uint32_t cc = g_xf[0x100E + ch], ac = g_xf[0x1010 + ch];
    bool clit = cc & 2, alit = ac & 2;
    float lc[4] = {0, 0, 0, 0}, la[4] = {0, 0, 0, 0};
    if (clit) light_sum(cc, P, N, lc);
    if (alit) {
        if (clit && ((cc ^ ac) & kLightBits) == 0) { la[3] = lc[3]; }
        else light_sum(ac, P, N, la);
    }
    color_finish(iv, ch, cc, ac, g_lr, lc, la, out);
}

// light_sum for 4 vertices at once (SSE). Same IEEE operations in the same order as light_sum,
// so the results are bit-identical. P/N: x, y, z of the 4 vertices; acc: r, g, b, a sums (+=).
void light_sum4(uint32_t ctl, const __m128 P[3], const __m128 N[3], __m128 acc[4], const LightRegs& g_lr) {  // (shadows the global)
    uint32_t mask = ((ctl >> 2) & 15) | ((ctl >> 7) & 0xF0);
    uint32_t dfn = (ctl >> 7) & 3;
    bool atten = (ctl >> 9) & 1, spot = (ctl >> 10) & 1;
    const __m128 zero = _mm_setzero_ps(), eps = _mm_set1_ps(1e-6f);
    auto mx0 = [&](__m128 x) { return _mm_max_ps(x, zero); };  // std::max(0.0f, x)
    auto dot = [](const __m128 a[3], __m128 b0, __m128 b1, __m128 b2) {
        return _mm_add_ps(_mm_add_ps(_mm_mul_ps(a[0], b0), _mm_mul_ps(a[1], b1)), _mm_mul_ps(a[2], b2));
    };
    auto quad = [](__m128 c0, __m128 c1, __m128 c2, __m128 x, __m128 y) {  // c0 + c1 * x + c2 * y * y
        return _mm_add_ps(_mm_add_ps(c0, _mm_mul_ps(c1, x)), _mm_mul_ps(_mm_mul_ps(c2, y), y));
    };
    for (int i = 0; i < 8; i++) {
        if (!(mask & (1u << i))) continue;
        const float* ld = g_lr.dir[i];
        __m128 ldx = _mm_set1_ps(ld[0]), ldy = _mm_set1_ps(ld[1]), ldz = _mm_set1_ps(ld[2]);
        __m128 a0 = _mm_set1_ps(g_lr.a[i][0]), a1 = _mm_set1_ps(g_lr.a[i][1]), a2 = _mm_set1_ps(g_lr.a[i][2]);
        __m128 k0 = _mm_set1_ps(g_lr.k[i][0]), k1 = _mm_set1_ps(g_lr.k[i][1]), k2 = _mm_set1_ps(g_lr.k[i][2]);
        __m128 dir[3], att = _mm_set1_ps(1.0f);
        if (atten && !spot) {
            for (int k = 0; k < 3; k++) dir[k] = _mm_set1_ps(g_lr.spec_dir[i][k]);
            __m128 nd = dot(N, dir[0], dir[1], dir[2]);
            __m128 h = _mm_and_ps(_mm_cmpge_ps(nd, zero), mx0(dot(N, ldx, ldy, ldz)));
            att = _mm_div_ps(mx0(quad(a0, a1, a2, h, h)), _mm_max_ps(quad(k0, k1, k2, h, h), eps));
        } else {
            const float* lp = g_lr.pos[i];
            __m128 d[3] = {_mm_sub_ps(_mm_set1_ps(lp[0]), P[0]), _mm_sub_ps(_mm_set1_ps(lp[1]), P[1]), _mm_sub_ps(_mm_set1_ps(lp[2]), P[2])};
            __m128 d2 = dot(d, d[0], d[1], d[2]);
            __m128 dist = _mm_sqrt_ps(d2);
            __m128 pos = _mm_cmpgt_ps(dist, zero);
            for (int k = 0; k < 3; k++) dir[k] = _mm_and_ps(pos, _mm_div_ps(d[k], dist));
            if (atten) {  // spot: angular falloff over distance falloff
                __m128 c = mx0(dot(dir, ldx, ldy, ldz));
                __m128 den = _mm_add_ps(_mm_add_ps(k0, _mm_mul_ps(k1, dist)), _mm_mul_ps(k2, d2));
                att = _mm_div_ps(mx0(quad(a0, a1, a2, c, c)), _mm_max_ps(den, eps));
            }
        }
        __m128 diff = _mm_set1_ps(1.0f);
        if (dfn) {
            __m128 nd = dot(N, dir[0], dir[1], dir[2]);
            diff = dfn == 2 ? mx0(nd) : nd;
        }
        for (int k = 0; k < 4; k++)
            acc[k] = _mm_add_ps(acc[k], _mm_mul_ps(_mm_mul_ps(_mm_set1_ps(g_lr.col[i][k]), diff), att));
    }
}

// Texture-coordinate generation settings, decoded once per draw (they cannot change mid-draw).
struct TexGenSetup {
    bool stq, dual, from_pos;
    bool from_nrm;          // source row 1: the vertex normal (environment / shine maps)
    bool abc1;              // input form ABC1 (else AB11: the third component is 1)
    bool post_normalize;    // dual transform: normalize before the post matrix
    int src_tex;            // -1: none (0,0), else input texcoord index
    uint32_t post_base;     // dual transform matrix base in XF
    bool per_vertex_mtx;    // texture matrix index sent per vertex (else `mtx` is preloaded)
    float mtx[12], post[12];
};
void texgen_setup(int n, TexGenSetup& t) {
    uint32_t g = g_xf[0x1040 + n];
    t.stq = (g >> 1) & 1;
    uint32_t src = (g >> 7) & 31, type = (g >> 4) & 7;
    t.abc1 = (g >> 2) & 1;
    t.from_pos = (type == 0 || type == 1) && src == 0;
    t.from_nrm = (type == 0 || type == 1) && src == 1;
    t.src_tex = ((type == 0 || type == 1) && src >= 5 && src <= 12) ? (int)(src - 5) : -1;
    t.dual = (g_xf[0x1012] & 1) != 0;
    t.post_normalize = (g_xf[0x1050 + n] >> 8) & 1;
    t.post_base = 0x500 + (g_xf[0x1050 + n] & 63) * 4;
    if (t.dual) load_xf(t.post_base, t.post, 12);
}
WL_PROF_NOINLINE void texgen(const InVertex& iv, const TexGenSetup& t, int n, float uv[2], float* q_out = nullptr) {
    float in[4] = {0, 0, 1, 1};
    if (t.from_pos) { in[0] = iv.pos[0]; in[1] = iv.pos[1]; in[2] = t.abc1 ? iv.pos[2] : 1.0f; }
    else if (t.from_nrm) { in[0] = iv.nrm[0]; in[1] = iv.nrm[1]; in[2] = t.abc1 ? iv.nrm[2] : 1.0f; }
    else if (t.src_tex >= 0) { in[0] = iv.tex[t.src_tex][0]; in[1] = iv.tex[t.src_tex][1]; }
    float o[3] = {0, 0, 1};
    if (t.per_vertex_mtx) mul34(iv.texmtx[n] * 4, in, o, t.stq ? 3 : 2);
    else mul34m(t.mtx, in, o, t.stq ? 3 : 2);
    if (t.dual) {  // dual texture transform
        float in2[4] = {o[0], o[1], t.stq ? o[2] : 1.0f, 1.0f}, o2[3];
        if (t.post_normalize) {
            float l = std::sqrt(in2[0] * in2[0] + in2[1] * in2[1] + in2[2] * in2[2]);
            if (l > 1e-20f) { in2[0] /= l; in2[1] /= l; in2[2] /= l; }
        }
        mul34m(t.post, in2, o2, 3);
        o[0] = o2[0]; o[1] = o2[1]; o[2] = t.stq ? o2[2] : 1.0f;
    }
    if (t.stq && q_out) { uv[0] = o[0]; uv[1] = o[1]; *q_out = o[2]; return; }  // divided per pixel
    if (!t.stq || std::fabs(o[2]) <= 1e-6f) { uv[0] = o[0]; uv[1] = o[1]; return; }
    float rq = 1.0f / o[2];
    uv[0] = o[0] * rq;
    uv[1] = o[1] * rq;
}

struct ProjSetup { float p[6]; bool ortho; };
void project_setup(ProjSetup& ps) {
    for (int i = 0; i < 6; i++) ps.p[i] = xf_f(0x1020 + i);
    ps.ortho = g_xf[0x1026] != 0;
}
WL_PROF_NOINLINE void project(const ProjSetup& ps, const float view[3], float clip[4]) {
    const float* p = ps.p;
    if (!ps.ortho) {  // perspective
        clip[0] = p[0] * view[0] + p[1] * view[2];
        clip[1] = p[2] * view[1] + p[3] * view[2];
        clip[2] = p[4] * view[2] + p[5];
        clip[3] = -view[2];
    } else {  // orthographic
        clip[0] = p[0] * view[0] + p[1];
        clip[1] = p[2] * view[1] + p[3];
        clip[2] = p[4] * view[2] + p[5];
        clip[3] = 1.0f;
    }
    clip[2] += clip[3];  // GX depth range [-w, 0] -> D3D [0, w]
}

// ---------------- state ----------------

video::Texture texmap(int n) {
    video::Texture t;
    uint32_t mode0 = g_bp[(n < 4 ? 0x80 : 0xA0) + (n & 3)];
    uint32_t img0 = g_bp[(n < 4 ? 0x88 : 0xA8) + (n & 3)];
    uint32_t img3 = g_bp[(n < 4 ? 0x94 : 0xB4) + (n & 3)];
    uint32_t tlut = g_bp[(n < 4 ? 0x98 : 0xB8) + (n & 3)];
    t.enabled = true;
    t.width = (img0 & 0x3FF) + 1;
    t.height = ((img0 >> 10) & 0x3FF) + 1;
    t.format = (video::TexFormat)((img0 >> 20) & 0xF);
    t.addr = (img3 & 0xFFFFFF) << 5;
    t.wrap_s = mode0 & 3;
    t.wrap_t = (mode0 >> 2) & 3;
    t.linear = (mode0 >> 4) & 1;
    {   // minification / mipmaps (WL_MIPMAPS=0: off, the old single-level behaviour)
        static const bool mips_on = [] { const char* e = std::getenv("WL_MIPMAPS"); return !e || *e != '0'; }();
        uint32_t mode1 = g_bp[(n < 4 ? 0x84 : 0xA4) + (n & 3)];
        t.min_filter = (mode0 >> 5) & 7;
        t.lod_bias = (int32_t)(((mode0 >> 9) & 0xFF) ^ 0x80) - 0x80;  // signed, 1/32 steps
        t.min_lod = mode1 & 0xFF;
        t.max_lod = (mode1 >> 8) & 0xFF;
        const uint32_t mf = t.min_filter & 3;  // 1 / 2: a mip mode (with near or linear base)
        if (mips_on && (mf == 1 || mf == 2) && t.max_lod > 0) {
            uint32_t full = 1, w = t.width, h = t.height;
            while (w > 1 || h > 1) { w = std::max(1u, w >> 1); h = std::max(1u, h >> 1); full++; }
            t.levels = std::min(full, (t.max_lod + 15) / 16 + 1);
        } else {
            t.levels = 1;
        }
    }
    if (t.format == video::TexFormat::CI4 || t.format == video::TexFormat::CI8 || t.format == video::TexFormat::CI14X2) {
        uint32_t off = (tlut & 0x3FF) << 9;
        t.tlut = g_tmem_tlut + (off & (sizeof g_tmem_tlut - 1));
        t.tlut_format = (video::TlutFormat)((tlut >> 10) & 3);
        uint32_t h = 2166136261u;
        for (int i = 0; i < 512; i++) h = (h ^ t.tlut[i]) * 16777619u;
        t.tlut_key = h;
    }
    return t;
}

video::State current_state() {
    video::State s;
    uint32_t z = g_bp[0x40], cm = g_bp[0x41];
    s.z_enable = z & 1;
    s.z_func = (z >> 1) & 7;
    s.z_write = ((z >> 4) & 1) && s.z_enable;
    s.blend = cm & 1;
    s.color_write = (cm >> 3) & 1;
    s.alpha_write = (cm >> 4) & 1;
    s.dst = (cm >> 5) & 7;
    s.src = (cm >> 8) & 7;
    s.subtract = (cm >> 11) & 1;
    // Logic ops (bit 1, op in bits 12-15) apply when neither blending nor subtract is on.
    if (!s.blend && !s.subtract && ((cm >> 1) & 1)) s.logic_op = (int)((cm >> 12) & 15);
    // EFB pixel format (BP 0x43 bits 0-2): only RGBA6_Z24 (1) stores alpha. Otherwise the
    // hardware ignores alpha writes and reads destination alpha as 1.
    if ((g_bp[0x43] & 7) != 1) s.alpha_write = false;
    // viewport (XF) in EFB pixels
    float sx = xf_f(0x101A), sy = xf_f(0x101B), ox = xf_f(0x101D), oy = xf_f(0x101E);
    s.viewport[2] = std::fabs(2 * sx);
    s.viewport[3] = std::fabs(2 * sy);
    s.viewport[0] = ox - 342 - std::fabs(sx);
    s.viewport[1] = oy - 342 - std::fabs(sy);
    if (s.viewport[2] < 1 || s.viewport[3] < 1) { s.viewport[0] = s.viewport[1] = 0; s.viewport[2] = 640; s.viewport[3] = 528; }
    {   // GX depth = zfar + ndc_z * zrange, ndc_z in [-1, 0]; our clip z maps ndc to [0, 1].
        float zr = xf_f(0x101C) / 16777215.0f, zf = xf_f(0x101F) / 16777215.0f;
        float mn = zf - zr, mx = zf;
        if (!(mn >= 0 && mn <= 1 && mx >= 0 && mx <= 1) || mn == mx) { mn = 0; mx = 1; }
        s.depth_range[0] = mn;
        s.depth_range[1] = mx;
    }
    // scissor (BP 0x20/0x21, offset 342)
    uint32_t tl = g_bp[0x20], br = g_bp[0x21];
    s.scissor[0] = std::max(0, (int)(tl >> 12 & 0x7FF) - 342);
    s.scissor[1] = std::max(0, (int)(tl & 0x7FF) - 342);
    s.scissor[2] = std::min(640, (int)(br >> 12 & 0x7FF) - 342 + 1);
    s.scissor[3] = std::min(528, (int)(br & 0x7FF) - 342 + 1);
    if (s.scissor[2] <= s.scissor[0] || s.scissor[3] <= s.scissor[1]) { s.scissor[0] = s.scissor[1] = 0; s.scissor[2] = 640; s.scissor[3] = 528; }

    // TEV
    video::Tev& t = s.tev;
    int stages = (int)((g_bp[0x00] >> 10) & 15) + 1;
    t.misc[0] = stages;
    uint32_t ac = g_bp[0xF3];
    t.misc[1] = (int)(((ac >> 16) & 7) | ((ac >> 19) & 7) << 3 | ((ac >> 22) & 3) << 6);
    t.misc[2] = (int)(ac & 0xFFFF);
    t.misc[3] = (int)(g_bp[0x42] & 0x1FF);  // PE_CMODE1: bit 8 enables constant dst alpha (bits 0-7)
    bool used_map[8] = {};
    for (int i = 0; i < stages; i++) {
        uint32_t order = g_bp[0x28 + i / 2] >> ((i & 1) ? 12 : 0);
        uint32_t ksel = g_bp[0xF6 + i / 2];
        uint32_t kc = (ksel >> ((i & 1) ? 14 : 4)) & 31, ka = (ksel >> ((i & 1) ? 19 : 9)) & 31;
        t.stage[i][0] = (int32_t)g_bp[0xC0 + 2 * i];
        t.stage[i][1] = (int32_t)g_bp[0xC1 + 2 * i];
        t.stage[i][2] = (int32_t)(order & 0xFFF);
        t.stage[i][3] = (int32_t)(kc | ka << 5);
        if ((order >> 6) & 1) used_map[order & 7] = true;
    }
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) { t.reg[r][c] = g_tev_reg[r][c]; t.konst[r][c] = g_tev_konst[r][c]; }
    for (int i = 0; i < 4; i++) {
        uint32_t a = g_bp[0xF6 + 2 * i], b = g_bp[0xF7 + 2 * i];
        t.swap[i][0] = (int32_t)(a & 3); t.swap[i][1] = (int32_t)((a >> 2) & 3);
        t.swap[i][2] = (int32_t)(b & 3); t.swap[i][3] = (int32_t)((b >> 2) & 3);
    }
    // Indirect texturing: stages (GEN_MODE bits 16-18), their map/coord (RAS1_IREF), scales
    // (RAS1_SS0/1), the three matrices (IND_MTX, BP 0x06..0x0E) and per-stage commands.
    int nind = (int)((g_bp[0x00] >> 16) & 7);
    t.ind_misc[0] = std::min(nind, 4);
    t.ind_misc[1] = (int32_t)std::min<uint32_t>(g_xf[0x103F] & 15, 8);  // texgen count (shader: others read 0)
    {   // projective texgens: q in spare texcoord slots after the texgens (see video::Tev::qsrc)
        int ntg = t.ind_misc[1], nstq = 0;
        for (int n = 0; n < ntg; n++) nstq += (g_xf[0x1040 + n] >> 1) & 1;
        bool room = nstq > 0 && ntg + (nstq + 1) / 2 <= 8 && g_per_pixel_stq;
        int k = 0;
        for (int n = 0; n < 8; n++) {
            bool stq = n < ntg && ((g_xf[0x1040 + n] >> 1) & 1);
            t.qsrc[n] = room && stq ? (ntg + k / 2) * 2 + (k & 1) : -1;
            if (room && stq) k++;
        }
        t.uv_count[0] = room ? ntg + (nstq + 1) / 2 : ntg;
        t.uv_count[1] = t.uv_count[2] = t.uv_count[3] = 0;
    }
    uint32_t iref = g_bp[0x27];
    for (int k = 0; k < 4; k++) {
        uint32_t ss = g_bp[0x25 + k / 2] >> ((k & 1) * 8);
        t.ind_stage[k][0] = (int32_t)((iref >> (6 * k)) & 7);
        t.ind_stage[k][1] = (int32_t)((iref >> (6 * k + 3)) & 7);
        t.ind_stage[k][2] = (int32_t)(ss & 15);
        t.ind_stage[k][3] = (int32_t)((ss >> 4) & 15);
        if (k < nind) used_map[t.ind_stage[k][0]] = true;
    }
    auto s11 = [](uint32_t v) { return (int32_t)(v << 21) >> 21; };
    for (int m = 0; m < 3; m++) {
        uint32_t a = g_bp[0x06 + 3 * m], b = g_bp[0x07 + 3 * m], c = g_bp[0x08 + 3 * m];
        int32_t scale = (int32_t)(((a >> 22) & 3) | ((b >> 22) & 3) << 2 | ((c >> 22) & 3) << 4);
        int32_t* r0 = t.ind_mtx[2 * m];
        int32_t* r1 = t.ind_mtx[2 * m + 1];
        r0[0] = s11(a & 0x7FF); r1[0] = s11((a >> 11) & 0x7FF);  // ma, mb
        r0[1] = s11(b & 0x7FF); r1[1] = s11((b >> 11) & 0x7FF);  // mc, md
        r0[2] = s11(c & 0x7FF); r1[2] = s11((c >> 11) & 0x7FF);  // me, mf
        r0[3] = r1[3] = scale;
    }
    for (int i = 0; i < stages; i++) t.ind[i][0] = (int32_t)(g_bp[0x10 + i] & 0x1FFFFF);
    // Texel remap: every TEV stage that uses an indirect offset gets it through a static matrix whose
    // coefficients only produce whole texels (multiples of 128 in the shader's 1/128-texel units). Such
    // draws rearrange texels (video un-tiling) rather than distort; the shader keeps their two lookups consistent.
    t.ind_misc[2] = 0;
    static const bool remap_debug = std::getenv("WL_DEBUG_REMAP") != nullptr;  // red where the plain lookup was wrong
    t.ind_misc[3] = remap_debug ? 1 : 0;
    static const bool remap_on = [] { const char* e = std::getenv("WL_REMAP"); return !e || *e != '0'; }();  // WL_REMAP=0: off (A/B tests)
    if (nind > 0 && remap_on) {
        bool remap = false, other = false;
        for (int i = 0; i < stages && !other; i++) {
            uint32_t c = (uint32_t)t.ind[i][0];
            uint32_t mid = (c >> 9) & 15, sw = (c >> 13) & 7, tw = (c >> 16) & 7, fb = (c >> 20) & 1, bs = (c >> 7) & 3;
            if (!mid && !sw && !tw && !fb && !bs) continue;  // stage without indirect
            if (bs || mid > 3) { other = true; break; }      // bump alpha / dynamic matrix
            if (!mid) continue;                              // wrap / feedback only: whole texels
            const int32_t* r0 = t.ind_mtx[2 * (mid - 1)];
            const int32_t* r1 = t.ind_mtx[2 * (mid - 1) + 1];
            int sh = r0[3] - 17;
            for (int k = 0; k < 3 && !other; k++)
                for (int32_t m : {r0[k], r1[k]}) {
                    // shader: ((m * ic) >> 3) shifted by sh; whole texels when that is a multiple of 128 for every ic
                    int64_t v = (int64_t)m * (sh >= 0 ? (int64_t)1 << sh : 1);
                    int64_t need = sh >= 0 ? 1024 : (int64_t)1024 << -sh;
                    if (v % need) { other = true; break; }
                }
            remap = true;
        }
        t.ind_misc[2] = remap && !other ? 1 : 0;
    }
    for (int m = 0; m < 8; m++)
        if (used_map[m]) {
            s.tex[m] = texmap(m);
            if (g_rec_reads) {  // recording: each texture's memory once per frame
                const video::Texture& t = s.tex[m];
                uint64_t key = (uint64_t)t.addr << 24 ^ (uint64_t)t.width << 12 ^ t.height ^ (uint64_t)t.format << 56;
                if (g_rec.tex_seen.insert(key).second) rec_read(t.addr | 0x80000000u, video::texture_size(t.format, t.width, t.height));
            }
            // UIUpscaling: textures of overlay draws (HUD, menus: drawn over the scene with the depth
            // test off; this game draws its HUD with a perspective camera, so projection type says
            // nothing) without indirect texturing (video planes, screen effects) are upscaled when loaded.
            const bool ui_up = config::get().ui_upscaling;  // live (in-game menu)
            if (ui_up && !s.z_enable && nind == 0) s.tex[m].upscale = true;
            t.tex_size[m][0] = (float)std::max<uint32_t>(1, s.tex[m].width);
            t.tex_size[m][1] = (float)std::max<uint32_t>(1, s.tex[m].height);
        }
    if (ao_on()) {  // ambient occlusion needs the projection (perspective vs 2D, depth reconstruction)
        for (int k = 0; k < 6; k++) s.proj[k] = xf_f(0x1020 + k);
        s.proj[6] = g_xf[0x1026] != 0 ? 1.0f : 0.0f;
    }
    return s;
}

// ---------------- draws ----------------


// ---- vertex transform (graphics thread, or the render thread via video::work_begin) ----
struct Unlit { bool on; int src; uint32_t matp, vmask; };
struct XformJob {
    const InVertex* ivs;
    video::Vertex* out;
    uint32_t count, ntexgen;
    bool lit, pn_pv;  // pn_pv: per-vertex matrices (reads XF memory: graphics thread only)
    uint32_t ppl_mask;  // channels lit per pixel: write normal / view position / raw vertex colour instead
    uint8_t kind[8];  // texgen n: 1 = fixed 2x4 matrix on (s, t, 1, 1), 2 = on (x, y, z, 1), 0 = general
    int8_t qsrc[8];   // projective texgen n: q goes to uv[qsrc / 2][qsrc & 1] (-1: divide per vertex)
    Unlit uc[2];
    uint32_t cc[2], ac[2];
    ProjSetup ps;
    float posm[12], nrmm[9];
    const LightRegs* lr;  // g_lr, or `lr_copy` when deferred
    uint64_t iv_end;      // deferred: release the decoded vertices up to here when done
    TexGenSetup tgs[8];   // only [0, ntexgen) filled
    LightRegs lr_copy;    // only when lit and deferred (kept last: often not copied)
};
static_assert(sizeof(XformJob) <= video::kWorkBytes, "transform job too large for a video work command");

// Decoded vertices handed to the render thread (positions monotonic; contiguous per draw).
constexpr uint64_t kIvRing = 1u << 17;
std::unique_ptr<InVertex[]> g_iv_ring{new InVertex[kIvRing]};
uint64_t g_iv_head = 0;
std::atomic<uint64_t> g_iv_done{0};

void transform(const XformJob& j) {
    const uint32_t count = j.count, ntexgen = j.ntexgen;
    const InVertex* ivs = j.ivs;
    video::Vertex* out = j.out;
    const LightRegs& L = *j.lr;
    thread_local std::vector<std::array<float, 3>> views;  // view-space positions, kept for lighting
    if (j.lit && views.size() < count) views.resize(count);
    // One pass: position, unlit colour channels and texgens, so each output vertex is written while
    // it is in cache. Lit channels follow in their own loop.
    for (uint32_t i = 0; i < count; i++) {
        const InVertex& iv = ivs[i];
        video::Vertex& o = out[i];
        float in[4] = {iv.pos[0], iv.pos[1], iv.pos[2], 1.0f}, view[3];
        if (j.pn_pv) mul34(iv.pnmtx * 4, in, view);
        else mul34m(j.posm, in, view, 3);
        project(j.ps, view, o.pos);
        if (j.lit) { views[i][0] = view[0]; views[i][1] = view[1]; views[i][2] = view[2]; }
        for (int ch = 0; ch < 2; ch++) {
            const Unlit& u = j.uc[ch];
            if (!u.on) continue;
            uint32_t vc = u.src >= 0 ? iv.colp[u.src] : u.matp;
            uint32_t c = (vc & u.vmask) | (u.matp & ~u.vmask);
            if (ch == 0) o.color0 = c; else o.color1 = c;
        }
        for (uint32_t n = 0; n < ntexgen; n++) {
            const float* m = j.tgs[n].mtx;
            if (j.kind[n] == 1) {
                const float* q = iv.tex[j.tgs[n].src_tex];
                o.uv[n][0] = m[0] * q[0] + m[1] * q[1] + m[2] + m[3];  // same order as texgen()
                o.uv[n][1] = m[4] * q[0] + m[5] * q[1] + m[6] + m[7];
            } else if (j.kind[n] == 2) {
                const float* q = iv.pos;
                o.uv[n][0] = m[0] * q[0] + m[1] * q[1] + m[2] * q[2] + m[3];
                o.uv[n][1] = m[4] * q[0] + m[5] * q[1] + m[6] * q[2] + m[7];
            } else {
                int8_t qs = j.qsrc[n];
                texgen(iv, j.tgs[n], (int)n, o.uv[n], qs >= 0 ? &o.uv[qs >> 1][qs & 1] : nullptr);
            }
        }
    }
    if (j.lit)
        for (int ch = 0; ch < 2; ch++) {
            if (j.uc[ch].on) continue;
            uint32_t cc = j.cc[ch], ac = j.ac[ch];
            if ((j.ppl_mask >> ch) & 1) {  // per pixel: normal, view position and the raw vertex colour
                float m[4] = {L.mat[ch][0], L.mat[ch][1], L.mat[ch][2], L.mat[ch][3]};
                uint32_t matp = pack_rgba8(m);
                for (uint32_t i = 0; i < count; i++) {
                    const InVertex& iv = ivs[i];
                    float N[3] = {0, 0, 1};
                    if (iv.has_nrm) {
                        float pvn[9];
                        const float* nm = j.nrmm;
                        if (j.pn_pv) { load_xf(0x400 + (iv.pnmtx & 31) * 3, pvn, 9); nm = pvn; }
                        for (int r = 0; r < 3; r++)
                            N[r] = nm[r * 3] * iv.nrm[0] + nm[r * 3 + 1] * iv.nrm[1] + nm[r * 3 + 2] * iv.nrm[2];
                        float len = std::sqrt(N[0] * N[0] + N[1] * N[1] + N[2] * N[2]);
                        if (len > 1e-6f) { float r = 1.0f / len; for (int k = 0; k < 3; k++) N[k] *= r; }
                    }
                    video::Vertex& o = out[i];
                    for (int k = 0; k < 3; k++) { o.nrm[k] = N[k]; o.vpos[k] = views[i][k]; }
                    int src = iv.has_col[ch] ? ch : iv.has_col[0] ? 0 : -1;
                    uint32_t vc = src >= 0 ? iv.colp[src] : matp;
                    if (ch == 0) o.color0 = vc; else o.color1 = vc;
                }
                continue;
            }
            bool clit = cc & 2, alit = ac & 2, shared = clit && ((cc ^ ac) & kLightBits) == 0;
            for (uint32_t i0 = 0; i0 < count; i0 += 4) {  // 4 vertices per step (the last lanes repeat)
                float Nv[4][3];
                uint32_t idx[4];
                for (int l = 0; l < 4; l++) {
                    uint32_t i = idx[l] = std::min(i0 + l, count - 1);
                    const InVertex& iv = ivs[i];
                    float* N = Nv[l];
                    N[0] = 0; N[1] = 0; N[2] = 1;
                    if (iv.has_nrm) {  // normal matrix: 3x3 at XF 0x400 + (pnmtx & 31) * 3
                        float pvn[9];
                        const float* nm = j.nrmm;
                        if (j.pn_pv) { load_xf(0x400 + (iv.pnmtx & 31) * 3, pvn, 9); nm = pvn; }
                        for (int r = 0; r < 3; r++)
                            N[r] = nm[r * 3] * iv.nrm[0] + nm[r * 3 + 1] * iv.nrm[1] + nm[r * 3 + 2] * iv.nrm[2];
                        float len = std::sqrt(N[0] * N[0] + N[1] * N[1] + N[2] * N[2]);
                        if (len > 1e-6f) { float r = 1.0f / len; for (int k = 0; k < 3; k++) N[k] *= r; }
                    }
                }
                __m128 P4[3], N4[3];
                for (int k = 0; k < 3; k++) {
                    P4[k] = _mm_setr_ps(views[idx[0]][k], views[idx[1]][k], views[idx[2]][k], views[idx[3]][k]);
                    N4[k] = _mm_setr_ps(Nv[0][k], Nv[1][k], Nv[2][k], Nv[3][k]);
                }
                __m128 lc4[4], la4[4];
                for (int k = 0; k < 4; k++) lc4[k] = la4[k] = _mm_setzero_ps();
                if (clit) light_sum4(cc, P4, N4, lc4, L);
                if (alit && !shared) light_sum4(ac, P4, N4, la4, L);
                alignas(16) float lcs[4][4], las[4][4];  // [component][lane]
                for (int k = 0; k < 4; k++) { _mm_store_ps(lcs[k], lc4[k]); _mm_store_ps(las[k], la4[k]); }
                for (int l = 0; l < 4 && i0 + l < count; l++) {
                    uint32_t i = i0 + l;
                    float lc[4] = {lcs[0][l], lcs[1][l], lcs[2][l], lcs[3][l]};
                    float la[4] = {0, 0, 0, shared ? lcs[3][l] : las[3][l]};
                    float c[4];
                    color_finish(ivs[i], ch, cc, ac, L, lc, la, c);
                    if (ch == 0) out[i].color0 = pack_rgba8(c); else out[i].color1 = pack_rgba8(c);
                }
            }
        }
}
void transform_work(void* p) {  // render thread
    const XformJob& j = *(const XformJob*)p;
    transform(j);
    g_iv_done.store(j.iv_end, std::memory_order_release);
}

// ---------------- vertex worker ----------------
// Decoding and transforming vertices is half of the graphics thread's time in busy scenes. Draws whose
// vertices need nothing live from the graphics thread (no per-vertex matrices) are handed to one worker
// thread as jobs: the vertex bytes are copied, the decode plan already holds the array addresses, and
// the transform setup is a snapshot. The worker writes straight into the batch's vertex slots; the
// render thread waits for the jobs of a batch before uploading it. The graphics thread drains the
// worker before it reports progress to the game (PE token / finish, FIFO read position), because only
// then may the game reuse vertex arrays in RAM.
struct VJob {
    XformJob x;        // transform setup (x.ivs filled in by the worker)
    DecodePlan d;
    FastPlan f;
    bool header;
    uint64_t arena_pos, arena_end;
};
constexpr uint64_t kVJobs = 4096;
constexpr uint64_t kVArena = 32u << 20;
std::unique_ptr<VJob[]> g_vjobs;
std::unique_ptr<uint8_t[]> g_varena;
uint64_t g_varena_head = 0;
std::atomic<uint64_t> g_varena_done{0};
std::atomic<uint64_t> g_vjob_pub{0};
std::atomic<bool> g_vw_sleeping{false};
HANDLE g_vw_wake = nullptr;
bool g_vw_on = false;

void vworker_main() {
    SetThreadDescription(GetCurrentThread(), L"Winlanders vertices");
    std::vector<InVertex> ivs;
    uint64_t done = 0;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    const uint64_t spin = (uint64_t)f.QuadPart / 20000;  // ~50 us
    for (;;) {
        if (done == g_vjob_pub.load(std::memory_order_acquire)) {
            uint64_t until = qpc() + spin;
            while (done == g_vjob_pub.load(std::memory_order_acquire) && qpc() < until) YieldProcessor();
            if (done == g_vjob_pub.load(std::memory_order_acquire)) {
                g_vw_sleeping.store(true);
                if (done == g_vjob_pub.load()) WaitForSingleObject(g_vw_wake, 2);
                g_vw_sleeping.store(false);
            }
            continue;
        }
        VJob& j = g_vjobs[done % kVJobs];
        if (ivs.size() < j.x.count) ivs.resize(j.x.count);
        decode_fast(&g_varena[j.arena_pos % kVArena], j.x.count, j.d, j.f, ivs.data(), j.header);
        j.x.ivs = ivs.data();
        j.x.lr = &j.x.lr_copy;
        transform(j.x);
        done++;
        g_varena_done.store(j.arena_end, std::memory_order_release);
        g_vjob_done.store(done, std::memory_order_release);
    }
}

bool vworker_enabled() {
    static const bool on = [] {
        const char* e = std::getenv("WL_VERTEX_THREAD");
        bool want = e ? *e != '0' : config::get().vertex_thread;
        if (!want) return false;
        g_vjobs.reset(new VJob[kVJobs]);
        g_varena.reset(new uint8_t[kVArena]);
        g_vw_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        std::thread(vworker_main).detach();
        log("gx", "vertex worker thread on");
        return true;
    }();
    return on;
}

// A free job slot with `bytes` of contiguous arena room, or null (queue full: do the work here).
VJob* vjob_begin(uint32_t bytes, uint64_t& at) {
    if (g_vjob_issued - g_vjob_done.load(std::memory_order_acquire) >= kVJobs) return nullptr;
    if (bytes > kVArena / 8) return nullptr;
    uint64_t pos = g_varena_head;
    if (pos % kVArena + bytes > kVArena) pos += kVArena - pos % kVArena;  // contiguous: skip the tail
    if (pos + bytes - g_varena_done.load(std::memory_order_acquire) > kVArena) return nullptr;
    at = pos;
    return &g_vjobs[g_vjob_issued % kVJobs];
}
void vjob_commit(VJob& j, uint64_t at, uint32_t bytes) {
    j.arena_pos = at;
    j.arena_end = at + bytes;
    g_varena_head = at + bytes;
    g_vjob_issued++;
    g_vjob_pub.store(g_vjob_issued, std::memory_order_release);
    if (g_vw_sleeping.load()) SetEvent(g_vw_wake);
}

void draw(uint8_t op, const uint8_t* p, uint32_t count) {
    if (!g_video || !count) return;
    ProfScope prof(g_prof.gx);  // includes the D3D submit; that part is subtracted in the report
    g_prof.draws++;
    g_prof.verts += count;
    Vat v = vat(op & 7);
    uint32_t prim = op & 0xF8;
    if (prim == 0xA8 || prim == 0xB0 || prim == 0xB8) {  // lines / points: skip, but consume
        return;
    }
    static video::State st;
    static uint64_t state_id = 0;  // bumped whenever st is rebuilt (lets video skip comparing it)
    CycScope cyc_state(g_cyc[0]);
    static const bool debug = std::getenv("WL_DEBUG_DRAW") != nullptr;
    if (g_state_dirty || debug) {
        g_cyc[9]++;
        st = current_state();
        g_state_dirty = false;
        state_id++;
        if (debug) {  // flat colour per draw, no depth/blend/alpha test, single pass-through stage
            st.z_enable = st.z_write = false;
            st.blend = st.subtract = false;
            st.color_write = st.alpha_write = true;
            st.tev.misc[0] = 1;
            st.tev.misc[1] = 7 | 7 << 3;
            st.tev.stage[0][0] = 10;          // colour = rasterized
            st.tev.stage[0][1] = 5 << 4;      // alpha = rasterized
            st.tev.stage[0][2] = 0;
        }
    }
    cyc_state.~CycScope(); new (&cyc_state) CycScope(g_cyc[3]);
    uint32_t ntexgen = std::min<uint32_t>(g_xf[0x103F] & 15, 8);
    bool lit = ((g_xf[0x100E] | g_xf[0x100F] | g_xf[0x1010] | g_xf[0x1011]) & 2) != 0;
    if (g_lights_dirty) {
        prepare_lighting();
        g_lights_dirty = false;
        g_light_gen++;
    }
    // Per-pixel lighting (Lighting = Enhanced): lit channels get their colour in the pixel shader from
    // the light registers carried in the batch state.
    uint32_t ppl_mask = 0;
    if (lit && ppl_on() && !debug)
        for (int ch = 0; ch < 2; ch++)
            if ((g_xf[0x100E + ch] | g_xf[0x1010 + ch]) & 2) ppl_mask |= 1u << ch;
    {
        static uint64_t st_lit_gen = 0;
        static uint64_t st_lit_state = ~0ull;  // the state rebuild the light block belongs to
        if (ppl_mask) {
            if (st_lit_gen != g_light_gen || st_lit_state != state_id || (uint32_t)st.lit.ctl[0] != ppl_mask) {
                video::Lit& L = st.lit;
                L = video::Lit{};
                L.ctl[0] = (int32_t)ppl_mask;
                L.ctl[1] = (int32_t)g_xf[0x100E]; L.ctl[2] = (int32_t)g_xf[0x100F];
                L.actl[0] = (int32_t)g_xf[0x1010]; L.actl[1] = (int32_t)g_xf[0x1011];
                for (int ch = 0; ch < 2; ch++)
                    for (int k = 0; k < 4; k++) { L.mat[ch][k] = g_lr.mat[ch][k]; L.amb[ch][k] = g_lr.amb[ch][k]; }
                for (int i = 0; i < 8; i++)
                    for (int k = 0; k < 4; k++) {
                        L.col[i][k] = g_lr.col[i][k];
                        if (k < 3) {
                            L.pos[i][k] = g_lr.pos[i][k]; L.dir[i][k] = g_lr.dir[i][k]; L.spec[i][k] = g_lr.spec_dir[i][k];
                            L.a[i][k] = g_lr.a[i][k]; L.k[i][k] = g_lr.k[i][k];
                        }
                    }
                state_id++;
                st_lit_gen = g_light_gen;
                st_lit_state = state_id;
            }
        } else if (st.lit.ctl[0]) {
            st.lit = video::Lit{};
            state_id++;
            st_lit_state = ~0ull;
        }
    }
    video::Vertex* out;
    {
        ProfScope prof_d3d(g_prof.d3d);
        out = video::draw(st, state_id, prim, count);
    }
    if (!out) return;
    ProjSetup ps;
    project_setup(ps);
    DecodePlan dp;
    plan_decode(dp, v);
    TexGenSetup tgs[8];
    for (uint32_t n = 0; n < ntexgen; n++) {
        texgen_setup((int)n, tgs[n]);
        // Normal-sourced texgen needs normals in the vertex format (per-vertex presence flags are not
        // filled on the fast path); without them the input stays (0, 0, 1) for every vertex.
        if (!dp.nrm_t) tgs[n].from_nrm = false;
        tgs[n].per_vertex_mtx = (dp.tm_pv_mask >> n) & 1;
        if (!tgs[n].per_vertex_mtx) load_xf(dp.tm_def[n] * 4, tgs[n].mtx, 12);
    }
    float posm[12], nrmm[9];
    if (!dp.pn_pv) {
        load_xf(dp.pn_def * 4, posm, 12);
        if (lit) load_xf(0x400 + (dp.pn_def & 31) * 3, nrmm, 9);
    }
    cyc_state.~CycScope(); new (&cyc_state) CycScope(g_cyc[2]);
    // Hand the transform to the render thread unless it needs live XF memory (per-vertex matrices)
    // or the output is inspected right here (debug colours, frame trace / capture).
    static const uint64_t trace_frame = std::getenv("WL_TRACE_FRAME") ? std::stoull(std::getenv("WL_TRACE_FRAME")) : 0;
    bool inspect = debug || g_rec_reads || video::capturing() || (trace_frame && video::frames_presented() == trace_frame);
    // Adaptive split: defer only while the render thread keeps up (short queue); otherwise transform
    // here, so both threads stay busy whichever has more work in a scene.
    static const uint64_t kDeferBacklog = std::getenv("WL_DEFER_BACKLOG") ? std::strtoull(std::getenv("WL_DEFER_BACKLOG"), nullptr, 10) : 256;
    FastPlan fp;
    plan_fast(fp, dp, v, lit);
    {
        uint32_t tex_read = 0;  // texcoord slots texgen reads
        for (uint32_t n = 0; n < ntexgen; n++)
            if (tgs[n].src_tex >= 0) tex_read |= 1u << tgs[n].src_tex;
        fp.zero_tex &= tex_read;
    }
    const bool header = lit || dp.pn_pv || dp.tm_pv_mask;
    // Vertex worker: decode + transform there (see VJob).
    VJob* vj = nullptr;
    uint64_t varena_at = 0;
    const uint32_t vbytes = fp.vsize * count;
    if (!dp.pn_pv && !dp.tm_pv_mask && !inspect && vworker_enabled()) vj = vjob_begin(vbytes, varena_at);
    bool defer = !vj && video::render_threaded() && !dp.pn_pv && !dp.tm_pv_mask && !inspect && count <= kIvRing / 2 &&
                 video::render_backlog() < kDeferBacklog;
    static std::vector<InVertex> ivs_local;
    InVertex* ivs = nullptr;
    if (vj) {
        std::memcpy(&g_varena[varena_at % kVArena], p, vbytes);
    } else if (defer) {  // contiguous room in the decoded-vertex ring
        if (g_iv_head % kIvRing + count > kIvRing) g_iv_head += kIvRing - g_iv_head % kIvRing;
        while (g_iv_head + count - g_iv_done.load(std::memory_order_acquire) > kIvRing) std::this_thread::yield();
        ivs = &g_iv_ring[g_iv_head % kIvRing];
    } else {
        if (ivs_local.size() < count) ivs_local.resize(count);
        ivs = ivs_local.data();
    }
    if (!vj) decode_fast(p, count, dp, fp, ivs, header);
    cyc_state.~CycScope(); new (&cyc_state) CycScope(g_cyc[1]);
    XformJob local;
    XformJob& jb = vj ? vj->x : defer ? *(XformJob*)video::work_begin(&transform_work) : local;
    jb.ivs = ivs;
    jb.out = out;
    jb.count = count;
    jb.ntexgen = ntexgen;
    jb.lit = lit;
    jb.pn_pv = dp.pn_pv;
    jb.ppl_mask = ppl_mask;
    jb.ps = ps;
    std::memcpy(jb.posm, posm, sizeof posm);
    if (lit) std::memcpy(jb.nrmm, nrmm, sizeof nrmm);
    for (int ch = 0; ch < 2; ch++) {
        uint32_t cc = jb.cc[ch] = g_xf[0x100E + ch], ac = jb.ac[ch] = g_xf[0x1010 + ch];
        Unlit& u = jb.uc[ch];
        u.on = !((cc | ac) & 2);
        if (!u.on) continue;
        float m[4] = {g_lr.mat[ch][0], g_lr.mat[ch][1], g_lr.mat[ch][2], g_lr.mat[ch][3]};
        u.matp = pack_rgba8(m);
        u.src = dp.col_t[ch] ? ch : dp.col_t[0] ? 0 : -1;  // vertex colour read (as color_channel)
        u.vmask = ((cc & 1) ? 0x00FFFFFFu : 0) | ((ac & 1) ? 0xFF000000u : 0);
    }
    for (uint32_t n = 0; n < ntexgen; n++) {
        const TexGenSetup& t = tgs[n];
        bool simple = !t.per_vertex_mtx && !t.dual && !t.stq;
        jb.kind[n] = !simple ? 0 : t.src_tex >= 0 ? 1 : (t.from_pos && t.abc1) ? 2 : 0;
        jb.qsrc[n] = (int8_t)st.tev.qsrc[n];
        std::memcpy(&jb.tgs[n], &t, sizeof t);
    }
    if (vj) {
        if (lit) std::memcpy(&jb.lr_copy, &g_lr, sizeof g_lr);
        std::memcpy(&vj->d, &dp, sizeof dp);
        std::memcpy(&vj->f, &fp, sizeof fp);
        vj->header = header;
        vjob_commit(*vj, varena_at, vbytes);
    } else if (defer) {
        if (lit) { std::memcpy(&jb.lr_copy, &g_lr, sizeof g_lr); jb.lr = &jb.lr_copy; }
        else jb.lr = &g_lr;  // (not read)
        g_iv_head += count;
        jb.iv_end = g_iv_head;
        video::work_commit();
    } else {
        jb.lr = &g_lr;
        transform(jb);
    }
    if (debug) {
        uint32_t h = (uint32_t)((g_stats.draws * 2654435761u) >> 24);
        for (uint32_t i = 0; i < count; i++) out[i].color0 = h | (255 - h) << 8 | 128u << 16 | 255u << 24;
    }
    if ((trace_frame && video::frames_presented() == trace_frame) || video::capturing()) {
        const auto& t = st.tev;
        const auto& o = out[0];
        float c0[4] = {(o.color0 & 255) / 255.0f, ((o.color0 >> 8) & 255) / 255.0f, ((o.color0 >> 16) & 255) / 255.0f, (o.color0 >> 24) / 255.0f};
        log("draw", "#%llu prim %02X n=%u stages=%d z=%d/%d/%u blend=%d lop=%d src=%u dst=%u sub=%d cw=%d aw=%d dstA=%03X acmp=%03X ref=%04X "
            "pos0=(%.2f %.2f %.2f %.2f) c0=(%.2f %.2f %.2f %.2f) uv0=(%.3f %.3f)",
            (unsigned long long)g_stats.draws, prim, count, t.misc[0], st.z_enable, st.z_write, st.z_func, st.blend, st.logic_op, st.src,
            st.dst, st.subtract, st.color_write, st.alpha_write, t.misc[3], t.misc[1], t.misc[2], o.pos[0], o.pos[1], o.pos[2], o.pos[3],
            c0[0], c0[1], c0[2], c0[3], o.uv[0][0], o.uv[0][1]);
        log("draw", "    viewport (%.1f %.1f %.1f %.1f) depth %.4f..%.4f scissor (%d %d %d %d) xf vp sx=%.1f sy=%.1f ox=%.1f oy=%.1f",
            st.viewport[0], st.viewport[1], st.viewport[2], st.viewport[3], st.depth_range[0], st.depth_range[1],
            st.scissor[0], st.scissor[1], st.scissor[2], st.scissor[3], xf_f(0x101A), xf_f(0x101B), xf_f(0x101D), xf_f(0x101E));
        for (int i = 0; i < t.misc[0]; i++) {
            int m = t.stage[i][2] & 7;
            log("draw", "    st%d C=%06X A=%06X order=%03X k=%03X  tex%d %s addr=%08X %ux%u fmt=%u wrap=%u/%u min=%u lv=%u lod=%u..%u bias=%d", i, t.stage[i][0],
                t.stage[i][1], t.stage[i][2], t.stage[i][3], m, (t.stage[i][2] >> 6) & 1 ? "on" : "off", st.tex[m].addr,
                st.tex[m].width, st.tex[m].height, (unsigned)st.tex[m].format, st.tex[m].wrap_s, st.tex[m].wrap_t,
                st.tex[m].min_filter, st.tex[m].levels, st.tex[m].min_lod, st.tex[m].max_lod, st.tex[m].lod_bias);
        }
        log("draw", "    regs PREV(%.2f %.2f %.2f %.2f) C0(%.2f %.2f %.2f %.2f) K0(%.2f %.2f %.2f %.2f) K1(%.2f %.2f %.2f %.2f)",
            t.reg[0][0], t.reg[0][1], t.reg[0][2], t.reg[0][3], t.reg[1][0], t.reg[1][1], t.reg[1][2], t.reg[1][3],
            t.konst[0][0], t.konst[0][1], t.konst[0][2], t.konst[0][3], t.konst[1][0], t.konst[1][1], t.konst[1][2],
            t.konst[1][3]);
        if (t.ind_misc[0])
            log("draw", "    indirect: %d stages; ist0 map%d tc%d ss%d/%d ist1 map%d tc%d ss%d/%d | cmd0 %06X cmd1 %06X cmd2 %06X cmd3 %06X | mtx0 (%d %d %d / %d %d %d) e%d",
                t.ind_misc[0], t.ind_stage[0][0], t.ind_stage[0][1], t.ind_stage[0][2], t.ind_stage[0][3], t.ind_stage[1][0],
                t.ind_stage[1][1], t.ind_stage[1][2], t.ind_stage[1][3], t.ind[0][0], t.ind[1][0], t.ind[2][0], t.ind[3][0],
                t.ind_mtx[0][0], t.ind_mtx[0][1], t.ind_mtx[0][2], t.ind_mtx[1][0], t.ind_mtx[1][1], t.ind_mtx[1][2], t.ind_mtx[0][3]);
        for (uint32_t n = 0; n < ntexgen; n++) {  // texgen setup: XF TexMtxInfo / PostMtxInfo and the matrix rows
            const TexGenSetup& tg = tgs[n];
            log("draw", "    tg%u info=%05X post=%03X dual=%d pv=%d m0(%.3f %.3f %.3f %.3f) m1(%.3f %.3f %.3f %.3f) m2(%.3f %.3f %.3f %.3f)%s",
                n, g_xf[0x1040 + n] & 0x3FFFF, g_xf[0x1050 + n] & 0x1FF, tg.dual, tg.per_vertex_mtx, tg.mtx[0], tg.mtx[1],
                tg.mtx[2], tg.mtx[3], tg.mtx[4], tg.mtx[5], tg.mtx[6], tg.mtx[7], tg.mtx[8], tg.mtx[9], tg.mtx[10], tg.mtx[11],
                tg.dual ? " +post" : "");
            if (tg.dual)
                log("draw", "        post m0(%.3f %.3f %.3f %.3f) m1(%.3f %.3f %.3f %.3f) m2(%.3f %.3f %.3f %.3f)", tg.post[0],
                    tg.post[1], tg.post[2], tg.post[3], tg.post[4], tg.post[5], tg.post[6], tg.post[7], tg.post[8], tg.post[9],
                    tg.post[10], tg.post[11]);
        }
        static const bool dump_verts = std::getenv("WL_DUMP_VERTS") != nullptr;  // capture: every vertex
        if (dump_verts)
            for (uint32_t i = 0; i < count && i < 400; i++) {
                const auto& q = out[i];
                const InVertex* iv = ivs ? &ivs[i] : nullptr;
                log("draw", "    v%u pos(%.3f %.3f %.3f %.3f) uv0(%.4f %.4f) uv1(%.4f %.4f) uv2(%.4f %.4f) uv3(%.4f %.4f) nrm%s(%.3f %.3f %.3f) opos(%.3f %.3f %.3f) col0 %08X", i,
                    q.pos[0], q.pos[1], q.pos[2], q.pos[3], q.uv[0][0], q.uv[0][1], q.uv[1][0], q.uv[1][1], q.uv[2][0],
                    q.uv[2][1], q.uv[3][0], q.uv[3][1], dp.nrm_t ? "" : "(none)", iv ? iv->nrm[0] : 0.f,
                    iv ? iv->nrm[1] : 0.f, iv ? iv->nrm[2] : 0.f, iv ? iv->pos[0] : 0.f, iv ? iv->pos[1] : 0.f,
                    iv ? iv->pos[2] : 0.f, q.color0);
            }
    }
}

void rec_write();
void rec_on_display_copy() {
    if (!g_rec.recording && !g_rec.armed && g_rec_request.exchange(false)) {  // RecordReplay key: from this frame on
        char name[64];
        for (int n = 1; n < 1000; n++) {
            std::snprintf(name, sizeof name, "captures/replay_%03d.bin", n);
            if (FILE* f = std::fopen(name, "rb")) { std::fclose(f); continue; }
            break;
        }
        { std::error_code ec; std::filesystem::create_directories("captures", ec); }
        g_rec.path = name;
        g_rec.armed = true;
        g_rec.start_tb = 0;
        g_rec.frames = 2;
        g_rec.min_draws = 0;
    }
    if (g_rec.recording) {
        g_rec.tex_seen.clear();  // a new frame: its textures are recorded again (if changed)
        if (++g_rec.seen >= g_rec.frames) {
            g_rec.recording = false;
            g_rec_reads = false;
            g_rec.write_pending = true;  // written once this copy's bytes are appended
        }
        return;
    }
    uint64_t frame_draws = g_stats.draws - g_rec.last_draws;
    g_rec.last_draws = g_stats.draws;
    static int heavy_run = 0;  // consecutive frames over the threshold (skips one-off spikes such as loads)
    heavy_run = frame_draws >= g_rec.min_draws ? heavy_run + 1 : 0;
    if (!g_rec.armed || timebase() < g_rec.start_tb || (g_rec.min_draws && heavy_run < 30)) return;
    g_rec.armed = false;
    g_rec.recording = true;
    g_rec.seen = 0;
    save_state_impl(g_rec.state);
    g_rec.mem1.assign(mem::base() + 0x80000000u, mem::base() + 0x80000000u + 24u * 1024 * 1024);
    g_rec.mem2.assign(mem::base() + 0x90000000u, mem::base() + 0x90000000u + 64u * 1024 * 1024);
    g_rec.shadow = g_rec.mem1;
    g_rec.shadow.insert(g_rec.shadow.end(), g_rec.mem2.begin(), g_rec.mem2.end());
    g_rec.patches.clear();
    g_rec.tex_seen.clear();
    g_rec_reads = true;
    log("gx", "recording %d display frames of GX commands (previous frame: %llu draws)", g_rec.frames, (unsigned long long)frame_draws);
}
void rec_write() {
    FILE* f = std::fopen(g_rec.path.c_str(), "wb");
    if (!f) return;
    const char magic[8] = {'W', 'L', 'F', 'I', 'F', 'O', '1', 0};
    std::fwrite(magic, 1, 8, f);
    for (auto* v : {&g_rec.state, &g_rec.mem1, &g_rec.mem2, &g_rec.fifo, &g_rec.patches}) {
        uint64_t n = v->size();
        std::fwrite(&n, 8, 1, f);
        std::fwrite(v->data(), 1, v->size(), f);
    }
    std::fclose(f);
    log("gx", "recorded %zu bytes of GX commands -> %s", g_rec.fifo.size(), g_rec.path.c_str());
    log("gx", "  with %zu bytes of memory updates", g_rec.patches.size());
    g_rec.fifo.clear(); g_rec.mem1.clear(); g_rec.mem2.clear();
    g_rec.shadow.clear(); g_rec.shadow.shrink_to_fit(); g_rec.patches.clear();
}

void efb_copy(uint32_t v) {
    static const uint64_t trace_frame = std::getenv("WL_TRACE_FRAME") ? std::stoull(std::getenv("WL_TRACE_FRAME")) : 0;
    if ((trace_frame && video::frames_presented() == trace_frame) || video::capturing())
        log("draw", "EFB COPY %s to %08X clear=%d src=(%u,%u) size=%ux%u half=%u fmt=%u intensity=%u efbfmt=%u", ((v >> 14) & 1) ? "XFB" : "TEX", (g_bp[0x4B] & 0xFFFFFF) << 5, (v >> 11) & 1, g_bp[0x49] & 0x3FF, (g_bp[0x49] >> 10) & 0x3FF, (g_bp[0x4A] & 0x3FF) + 1, ((g_bp[0x4A] >> 10) & 0x3FF) + 1, (v >> 9) & 1, ((v >> 4) & 7) | ((v >> 3) & 1) << 3, (v >> 15) & 1, g_bp[0x43] & 7);
    g_stats.efb_copies++;
    if ((v >> 14) & 1) {  // display (XFB) copy: a frame boundary
        g_last_xfb = (g_bp[0x4B] & 0xFFFFFF) << 5;
        rec_on_display_copy();
    }
    if (!g_video) return;
    uint32_t src = g_bp[0x49], size = g_bp[0x4A];
    int x = src & 0x3FF, y = (src >> 10) & 0x3FF;
    int w = (size & 0x3FF) + 1, h = ((size >> 10) & 0x3FF) + 1;
    bool to_xfb = (v >> 14) & 1, clear = (v >> 11) & 1;
    static const bool trace = std::getenv("WL_TRACE_COPIES") != nullptr;
    static int traced = 0;
    if (trace && g_stats.efb_copies > 6000 && traced < 24) {
        traced++;
        log("copy", "%s x=%d y=%d w=%d h=%d clear=%d dst=%08X vi=%08X", to_xfb ? "XFB" : "TEX", x, y, w, h, clear,
            to_xfb ? (g_bp[0x4B] & 0xFFFFFF) << 5 : (g_bp[0x4B] & 0xFFFFFF) << 5, vi_xfb_addr());
    }
    uint32_t ar = g_bp[0x4F], gb = g_bp[0x50];
    uint32_t rgba = (ar & 0xFF) | ((gb >> 8) & 0xFF) << 8 | (gb & 0xFF) << 16 | ((ar >> 8) & 0xFF) << 24;
    // The clear only touches what the PE may write: colour/alpha update (BP 0x41 bits 3/4), z update (BP 0x40 bit 4).
    uint32_t mask = ((g_bp[0x41] >> 3) & 1) | ((g_bp[0x41] >> 4) & 1) << 1 | ((g_bp[0x40] >> 4) & 1) << 2;
    const uint32_t pixel_fmt = g_bp[0x43] & 7;
    if (pixel_fmt == 0 || pixel_fmt == 2) {  // RGB8 / RGB565: no alpha stored, it reads as 1 (keep it so)
        rgba |= 0xFF000000u;
        mask |= 2;
    } else if (pixel_fmt == 3) {  // Z24, set for depth copies: the clear leaves the colour buffer's alpha
        mask &= ~2u;              // alone (as Dolphin). Giants keeps its glow mask there: clearing it to 1
    }                             // made the whole screen glow (white-out after the Skylander Info menu).
    if (video::capturing() && clear) log("draw", "  copy clear mask=%u (c/a/z) rgba=%08X z=%06X", mask, rgba, g_bp[0x51] & 0xFFFFFF);
    video::efb_copy(to_xfb, (g_bp[0x4B] & 0xFFFFFF) << 5, x, y, w, h, (int)(g_bp[0x43] & 7), clear, mask, rgba, g_bp[0x51], v);
}

void load_tlut() {
    uint32_t src = (g_bp[0x64] & 0xFFFFFF) << 5;
    uint32_t v = g_bp[0x65];
    uint32_t tmem = (v & 0x3FF) << 9, count = ((v >> 10) & 0x7FF) * 32;
    uint32_t va = src | 0x80000000u;
    if (!mem::is_ram(va, count)) return;
    if (g_rec_reads) rec_read(va, count);
    for (uint32_t i = 0; i < count; i++) g_tmem_tlut[(tmem + i) & (sizeof g_tmem_tlut - 1)] = r8(va + i);
}

void bp_write(uint32_t v) {
    uint32_t reg = v >> 24, val = v & 0xFFFFFF;
    g_stats.bp_writes++;
    if (reg == 0xFE) { g_bp_mask = val; return; }
    g_bp[reg] = (g_bp[reg] & ~g_bp_mask) | (val & g_bp_mask);
    g_bp_mask = 0xFFFFFF;
    g_state_dirty = true;
    switch (reg) {
    case 0x45: vertex_drain(); pe_finish(); break;                                     // PE_DONE: draw done
    case 0x47: vertex_drain(); g_stats.tokens++; pe_token(val & 0xFFFF, true); break;  // PE_TOKEN_INT
    case 0x48: vertex_drain(); pe_token(val & 0xFFFF, false); break;                   // PE_TOKEN
    case 0x52: efb_copy(val); break;                                   // EFB copy execute
    case 0x65: load_tlut(); break;                                     // TX_LOADTLUT1
    case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xE4: case 0xE5: case 0xE6: case 0xE7: {
        // even: R (0-10) / A (12-22); odd: B (0-10) / G (12-22); bit 23: konst instead of register
        int idx = (reg - 0xE0) / 2;
        bool odd = reg & 1, konst = (val >> 23) & 1;
        auto s11 = [](uint32_t x) { return (float)((int32_t)(x << 21) >> 21) / 255.0f; };
        float lo = s11(val & 0x7FF), hi = s11((val >> 12) & 0x7FF);
        float (*dst)[4] = konst ? g_tev_konst : g_tev_reg;
        if (!odd) { dst[idx][0] = lo; dst[idx][3] = hi; }
        else { dst[idx][2] = lo; dst[idx][1] = hi; }
        break;
    }
    default: break;
    }
}

void load_indexed_xf(int n, uint32_t v) {  // LOAD_INDX_A..D: XF data from an array
    uint32_t index = v >> 16, len = ((v >> 12) & 15) + 1, xf = v & 0xFFF;
    uint32_t base = g_cp[0xAC + n] & 0x3FFFFFFF, stride = g_cp[0xBC + n] & 0xFFF;
    uint32_t va = (base + index * stride) | 0x80000000u;
    if (!mem::is_ram(va, len * 4)) return;
    if (g_rec_reads) rec_read(va, len * 4);
    for (uint32_t i = 0; i < len && xf + i < 0x1100; i++) g_xf[xf + i] = r32(va + i * 4);
    xf_touched(xf, len);
}

// Parses one command at p (n bytes available). Returns bytes consumed, 0 if incomplete.
size_t parse(const uint8_t* p, size_t n, int depth);

void run_display_list(uint32_t addr, uint32_t size, int depth) {
    if (depth > 4 || !mem::is_ram(addr | 0x80000000u, size)) return;
    if (g_rec_reads) rec_read(addr | 0x80000000u, size);
    const uint8_t* p = ptr(addr | 0x80000000u);
    size_t at = 0;
    g_stats.display_lists++;
    while (at < size) {
        size_t used = parse(p + at, size - at, depth + 1);
        if (!used) break;
        at += used;
    }
}

size_t parse(const uint8_t* p, size_t n, int depth) {
    uint8_t op = p[0];
    switch (op) {
    case 0x00: return 1;  // NOP
    case 0x08:            // LOAD_CP_REG
        if (n < 6) return 0;
        g_cp[p[1]] = be32(p + 2);
        return 6;
    case 0x10: {  // LOAD_XF_REG
        if (n < 5) return 0;
        uint32_t hdr = be32(p + 1);
        uint32_t count = (hdr >> 16) + 1, addr = hdr & 0xFFFF;
        if (n < 5 + count * 4) return 0;
        for (uint32_t i = 0; i < count && addr + i < 0x1100; i++) g_xf[addr + i] = be32(p + 5 + i * 4);
        xf_touched(addr, count);
        return 5 + count * 4;
    }
    case 0x20: case 0x28: case 0x30: case 0x38:  // LOAD_INDX_A..D
        if (n < 5) return 0;
        load_indexed_xf((op - 0x20) >> 3, be32(p + 1));
        return 5;
    case 0x40:  // CALL_DL
        if (n < 9) return 0;
        run_display_list(be32(p + 1), be32(p + 5), depth);
        return 9;
    case 0x44: case 0x48: return 1;  // unknown sync / invalidate vertex cache
    case 0x61:                       // LOAD_BP_REG
        if (n < 5) return 0;
        bp_write(be32(p + 1));
        return 5;
    default:
        if (op >= 0x80 && op < 0xC0) {  // draw
            if (n < 3) return 0;
            uint32_t count = be16(p + 1);
            size_t total = 3 + (size_t)count * vertex_size(op & 7);
            if (n < total) return 0;
            g_stats.draws++;
            g_stats.vertices += count;
            draw(op, p + 3, count);
            return total;
        }
        g_stats.bad_opcodes++;
        if (g_stats.bad_opcodes <= 8) log("gx", "unknown FIFO opcode %02X (stream desync?)", op);
        return 1;
    }
}

}  // namespace

void init_video() { g_video = video::init(); }

void fifo_write(uint32_t v, int size) {
    for (int i = size - 1; i >= 0; i--) g_buf.push_back((uint8_t)(v >> (i * 8)));
    g_stats.fifo_bytes += size;
    for (;;) {
        size_t used = parse(g_buf.data() + g_pos, g_buf.size() - g_pos, 0);
        if (!used) break;
        g_pos += used;
        if (g_pos == g_buf.size()) { g_buf.clear(); g_pos = 0; break; }
    }
    if (g_pos > (1u << 20)) {  // compact
        g_buf.erase(g_buf.begin(), g_buf.begin() + (ptrdiff_t)g_pos);
        g_pos = 0;
    }
}

// Bulk form of fifo_write (graphics thread): append a span of FIFO bytes and parse.
void fifo_data(const uint8_t* p, size_t n) {
    rec_init();
    g_buf.insert(g_buf.end(), p, p + n);
    g_stats.fifo_bytes += n;
    for (;;) {
        bool was_recording = g_rec.recording;
        size_t used = parse(g_buf.data() + g_pos, g_buf.size() - g_pos, 0);
        if (!used) break;
        if (was_recording) g_rec.fifo.insert(g_rec.fifo.end(), g_buf.data() + g_pos, g_buf.data() + g_pos + used);
        if (g_rec.write_pending) { g_rec.write_pending = false; rec_write(); }
        g_pos += used;
        if (g_pos == g_buf.size()) { g_buf.clear(); g_pos = 0; break; }
    }
    if (g_pos > (1u << 20)) {
        g_buf.erase(g_buf.begin(), g_buf.begin() + (ptrdiff_t)g_pos);
        g_pos = 0;
    }
}

const Stats& stats() { return g_stats; }

void save_state(std::vector<uint8_t>& out) { save_state_impl(out); }
void load_state(const uint8_t* p, size_t n) {
    (void)n;
    get_raw(p, g_cp); get_raw(p, g_bp); get_raw(p, g_xf); get_raw(p, g_bp_mask);
    get_raw(p, g_tmem_tlut); get_raw(p, g_tev_reg); get_raw(p, g_tev_konst);
    g_state_dirty = true;
    g_lights_dirty = true;
}
uint32_t last_xfb() { return g_last_xfb; }

void record_request() { g_rec_request = true; }

// Graphics thread: wait until the vertex worker has finished every job handed out so far.
void vertex_drain() {
    for (int spins = 0; g_vjob_done.load(std::memory_order_acquire) < g_vjob_issued; spins++) {
        if (spins < 256) YieldProcessor();
        else std::this_thread::yield();
    }
}

}  // namespace rt::gx
