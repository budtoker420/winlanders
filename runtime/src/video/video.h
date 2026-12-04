// SPDX-License-Identifier: GPL-2.0-or-later
// Host renderer interface (Direct3D 11 backend in d3d11.cpp).
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

#include "texture.h"

namespace rt::video {

constexpr int kEfbWidth = 640, kEfbHeight = 528;

struct Vertex {
    float pos[4];     // clip space (D3D depth convention)
    uint32_t color0;  // colour channel 0, RGBA8 (r in the low byte)
    uint32_t color1;  // colour channel 1
    float uv[8][2];   // texgen outputs (normalised)
    float nrm[3];     // Lighting = Enhanced, per-pixel lit draws only: view-space normal
    float vpos[3];    // ... and view-space position
};

struct Texture {
    bool enabled = false;
    uint32_t addr = 0;  // physical
    uint32_t width = 0, height = 0;
    TexFormat format = TexFormat::RGBA8;
    uint32_t wrap_s = 0, wrap_t = 0;  // 0 clamp, 1 repeat, 2 mirror
    bool linear = true;    // magnification filter
    // Minification and mipmaps (TX_SETMODE0/1): GX min filter (0 near, 1 near/mip near, 2 near/mip linear,
    // 4 linear, 5 linear/mip near, 6 linear/mip linear), stored mip levels (1 = none), LOD bias in 1/32,
    // LOD clamp in 1/16.
    uint32_t min_filter = 4, levels = 1;
    int32_t lod_bias = 0;
    uint32_t min_lod = 0, max_lod = 0;
    bool upscale = false;  // UIUpscaling: a HUD / menu (2D) texture, upscaled when loaded
    const uint8_t* tlut = nullptr;
    TlutFormat tlut_format = TlutFormat::RGB5A3;
    uint32_t tlut_key = 0;
};

// TEV configuration in the layout the pixel shader reads (see d3d11.cpp).
struct Tev {
    int32_t stage[16][4];  // color env, alpha env, order (map | coord<<3 | enable<<6 | chan<<7), kc | ka<<5
    float reg[4][4];       // PREV, C0, C1, C2 initial values (rgba)
    float konst[4][4];     // K0..K3
    int32_t swap[4][4];    // swap tables: source channel for r, g, b, a
    int32_t misc[4];       // stages, alpha compare (c0 | c1<<3 | logic<<6), refs (r0 | r1<<8), dst alpha (bit8 on | value)
    // Indirect texturing
    int32_t ind[16][4];        // per TEV stage: x = IND_CMD (BP 0x10+n)
    int32_t ind_mtx[6][4];     // matrix m rows 2m, 2m+1: (s11 x3, scale exponent field)
    int32_t ind_stage[4][4];   // indirect stage: texmap, texcoord, scale_s, scale_t (divide by 2^n)
    int32_t ind_misc[4];       // x = number of indirect stages, y = texgen count, z = texel remap (consistent indirect lookups), w = remap debug view
    float tex_size[8][4];      // per texmap: width, height
    // Projective texgens (stq): s, t stay undivided in their texcoord and q travels in a spare texcoord
    // slot, so the pixel shader divides per pixel like the Wii. qsrc[n] = slot * 2 + component, or -1.
    int32_t qsrc[8];
    int32_t uv_count[4];       // x = texcoords uploaded per vertex (texgens + q slots)
};

// Per-pixel lighting (Lighting = Enhanced): the GX lighting registers a draw uses, evaluated in the
// pixel shader. All zero (ctl[0] == 0) for every other draw. Layout = pixel-shader cbuffer b4.
struct Lit {
    int32_t ctl[4];   // x: channels lit per pixel (bit 0: channel 0, bit 1: channel 1), y/z: colour control ch0/ch1
    int32_t actl[4];  // x/y: alpha control ch0/ch1
    float mat[2][4], amb[2][4];  // material / ambient registers
    float col[8][4], pos[8][4], dir[8][4], spec[8][4], a[8][4], k[8][4];  // lights 0-7
};

struct State {
    bool z_enable = true, z_write = true;
    uint32_t z_func = 3;
    bool blend = false, subtract = false;
    int logic_op = -1;  // GX logic op (0-15) when logic ops replace blending, else -1
    uint32_t src = 1, dst = 0;
    bool color_write = true, alpha_write = true;
    float viewport[4] = {0, 0, kEfbWidth, kEfbHeight};  // EFB pixels: x, y, w, h
    int scissor[4] = {0, 0, kEfbWidth, kEfbHeight};      // x0, y0, x1, y1
    int cull = 0;  // 0 none, 1 back, 2 front, 3 all (host winding)
    float depth_range[2] = {0, 1};  // viewport min/max depth (GX zfar - zrange .. zfar)
    Texture tex[8];
    Tev tev{};
    Lit lit{};
    float proj[8] = {};  // Lighting = Enhanced: projection p0-p5, [6] = 1 if orthographic (ambient occlusion)
};

bool init();
// Adds one GX primitive (opcode & 0xF8: quads 0x80/0x88, triangles 0x90, strip 0x98, fan 0xA0)
// of `nverts` vertices to the current batch; consecutive draws with identical state become one
// indexed D3D draw. `state_id` must change whenever `s` may have changed (equal ids skip the state
// comparison). Returns where the caller writes the vertices, or nullptr if nothing is drawn.
Vertex* draw(const State& s, uint64_t state_id, uint32_t prim, uint32_t nverts);
// EFB copy. to_xfb: store into the XFB at xfb_addr (physical). clear: then clear the EFB.
// clear_mask: 1 colour, 2 alpha, 4 depth (the PE write enables at copy time; a copy-clear honours them)
// efb_fmt: BP 0x43 pixel format; 3 (Z24) means the copy reads the depth buffer.
void efb_copy(bool to_xfb, uint32_t xfb_addr, int x, int y, int w, int h, int efb_fmt, bool clear, uint32_t clear_mask, uint32_t clear_rgba,
              uint32_t clear_z, uint32_t copy_cmd);
// Once per VI retrace: present the XFB the video interface currently scans out. counted: the
// graphics thread's present (gpu::present_done() once it is on screen).
void vi_present(uint32_t xfb_addr, bool counted = false);
// Wait until the render thread has executed everything queued so far (replay benchmark).
void finish();
// Run fn(data) on the render thread, in order with the other video commands (e.g. vertex transform
// into a slot draw() returned, before that batch is submitted). Fill the returned buffer (up to
// kWorkBytes) between work_begin and work_commit. Without a render thread it runs at work_commit.
constexpr size_t kWorkBytes = 2048;
void* work_begin(void (*fn)(void*));
void work_commit();
bool render_threaded();
uint64_t render_backlog();  // commands queued but not yet executed by the render thread
uint32_t fps_game();  // frames per second the game produces
uint32_t fps_vi();    // presents per second
uint64_t frames_presented();
void* window();  // HWND of the game window
int scale();     // ResolutionScale: render-target pixels per Wii pixel
bool is_fullscreen();
std::string gpu_name();  // the GPU Direct3D runs on
void toggle_fullscreen();  // borderless fullscreen <-> window (any thread)
void request_capture();  // F12: record the next game frame (draw log + EFB at every copy)
bool capturing();
void capture_write(const char* line);  // append a line to the current capture's draws.txt

}  // namespace rt::video
