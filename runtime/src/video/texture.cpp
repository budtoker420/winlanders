// SPDX-License-Identifier: GPL-2.0-or-later
// GX texture formats -> RGBA8.
#include "texture.h"

#include <algorithm>
#include <cstring>

namespace rt::video {
namespace {

uint32_t rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a) { return r | g << 8 | b << 16 | a << 24; }  // R first in memory
uint32_t be16(const uint8_t* p) { return (uint32_t)p[0] << 8 | p[1]; }

uint32_t from565(uint32_t v, uint32_t a = 255) {
    uint32_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    return rgba(r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2, a);
}
uint32_t from5a3(uint32_t v) {
    if (v & 0x8000) {
        uint32_t r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
        return rgba(r << 3 | r >> 2, g << 3 | g >> 2, b << 3 | b >> 2, 255);
    }
    uint32_t a = (v >> 12) & 7, r = (v >> 8) & 15, g = (v >> 4) & 15, b = v & 15;
    return rgba(r * 17, g * 17, b * 17, a << 5 | a << 2 | a >> 1);
}
uint32_t fromIA8(uint32_t v) {  // high byte alpha, low byte intensity
    uint32_t a = v >> 8, i = v & 0xFF;
    return rgba(i, i, i, a);
}
uint32_t palette(const uint8_t* tlut, TlutFormat f, uint32_t idx) {
    if (!tlut) return rgba(idx, idx, idx, 255);
    uint32_t v = be16(tlut + idx * 2);
    switch (f) {
    case TlutFormat::IA8: return fromIA8(v);
    case TlutFormat::RGB565: return from565(v);
    default: return from5a3(v);
    }
}

// Iterate texels of a tiled image: tile size bw x bh, bytes per tile, callback(x, y, tile_ptr, index_in_tile).
template <class F>
void tiles(uint32_t w, uint32_t h, uint32_t bw, uint32_t bh, uint32_t tile_bytes, const uint8_t* src, F&& f) {
    uint32_t tw = (w + bw - 1) / bw, th = (h + bh - 1) / bh;
    for (uint32_t ty = 0; ty < th; ty++)
        for (uint32_t tx = 0; tx < tw; tx++) {
            const uint8_t* t = src + (ty * tw + tx) * tile_bytes;
            for (uint32_t y = 0; y < bh; y++)
                for (uint32_t x = 0; x < bw; x++) f(tx * bw + x, ty * bh + y, t, y * bw + x);
        }
}

}  // namespace

uint32_t texture_size(TexFormat fmt, uint32_t w, uint32_t h) {
    auto tiled = [&](uint32_t bw, uint32_t bh, uint32_t bytes) { return ((w + bw - 1) / bw) * ((h + bh - 1) / bh) * bytes; };
    switch (fmt) {
    case TexFormat::I4: case TexFormat::CI4: case TexFormat::CMPR: return tiled(8, 8, 32);
    case TexFormat::I8: case TexFormat::IA4: case TexFormat::CI8: return tiled(8, 4, 32);
    case TexFormat::IA8: case TexFormat::RGB565: case TexFormat::RGB5A3: case TexFormat::CI14X2: return tiled(4, 4, 32);
    case TexFormat::RGBA8: return tiled(4, 4, 64);
    default: return tiled(4, 4, 32);
    }
}

void decode_texture(TexFormat fmt, uint32_t w, uint32_t h, const uint8_t* src, const uint8_t* tlut, TlutFormat tf,
                    uint32_t* dst) {
    std::memset(dst, 0, (size_t)w * h * 4);
    auto put = [&](uint32_t x, uint32_t y, uint32_t c) {
        if (x < w && y < h) dst[y * w + x] = c;
    };
    switch (fmt) {
    case TexFormat::I4:
        tiles(w, h, 8, 8, 32, src, [&](uint32_t x, uint32_t y, const uint8_t* t, uint32_t i) {
            uint32_t v = (t[i / 2] >> ((i & 1) ? 0 : 4)) & 15;
            put(x, y, rgba(v * 17, v * 17, v * 17, v * 17));
        });
        break;
    case TexFormat::I8:
        tiles(w, h, 8, 4, 32, src, [&](uint32_t x, uint32_t y, const uint8_t* t, uint32_t i) {
            put(x, y, rgba(t[i], t[i], t[i], t[i]));
        });
        break;
    case TexFormat::IA4:
        tiles(w, h, 8, 4, 32, src, [&](uint32_t x, uint32_t y, const uint8_t* t, uint32_t i) {
            uint32_t a = (t[i] >> 4) * 17, v = (t[i] & 15) * 17;
            put(x, y, rgba(v, v, v, a));
        });
        break;
    case TexFormat::IA8:
        tiles(w, h, 4, 4, 32, src, [&](uint32_t x, uint32_t y, const uint8_t* t, uint32_t i) {
            put(x, y, fromIA8(be16(t + i * 2)));
        });
        break;
    case TexFormat::RGB565:
        tiles(w, h, 4, 4, 32, src, [&](uint32_t x, uint32_t y, const uint8_t* t, uint32_t i) {
            put(x, y, from565(be16(t + i * 2)));
        });
        break;
    case TexFormat::RGB5A3:
        tiles(w, h, 4, 4, 32, src, [&](uint32_t x, uint32_t y, const uint8_t* t, uint32_t i) {
            put(x, y, from5a3(be16(t + i * 2)));
        });
        break;
    case TexFormat::RGBA8:  // 64-byte tiles: 16 x (A,R) then 16 x (G,B)
        tiles(w, h, 4, 4, 64, src, [&](uint32_t x, uint32_t y, const uint8_t* t, uint32_t i) {
            put(x, y, rgba(t[i * 2 + 1], t[32 + i * 2], t[32 + i * 2 + 1], t[i * 2]));
        });
        break;
    case TexFormat::CI4:
        tiles(w, h, 8, 8, 32, src, [&](uint32_t x, uint32_t y, const uint8_t* t, uint32_t i) {
            put(x, y, palette(tlut, tf, (t[i / 2] >> ((i & 1) ? 0 : 4)) & 15));
        });
        break;
    case TexFormat::CI8:
        tiles(w, h, 8, 4, 32, src, [&](uint32_t x, uint32_t y, const uint8_t* t, uint32_t i) {
            put(x, y, palette(tlut, tf, t[i]));
        });
        break;
    case TexFormat::CI14X2:
        tiles(w, h, 4, 4, 32, src, [&](uint32_t x, uint32_t y, const uint8_t* t, uint32_t i) {
            put(x, y, palette(tlut, tf, be16(t + i * 2) & 0x3FFF));
        });
        break;
    case TexFormat::CMPR: {  // 8x8 tiles of four big-endian DXT1 blocks
        uint32_t tw = (w + 7) / 8, th = (h + 7) / 8;
        for (uint32_t ty = 0; ty < th; ty++)
            for (uint32_t tx = 0; tx < tw; tx++)
                for (uint32_t sb = 0; sb < 4; sb++) {
                    const uint8_t* b = src + ((ty * tw + tx) * 4 + sb) * 8;
                    uint32_t c0 = be16(b), c1 = be16(b + 2);
                    uint32_t p0 = from565(c0), p1 = from565(c1), pal[4] = {p0, p1, 0, 0};
                    auto ch = [](uint32_t c, int s) { return (c >> s) & 0xFF; };
                    auto mix = [&](uint32_t wa, uint32_t wb, uint32_t d) {
                        return rgba((ch(p0, 0) * wa + ch(p1, 0) * wb) / d, (ch(p0, 8) * wa + ch(p1, 8) * wb) / d,
                                    (ch(p0, 16) * wa + ch(p1, 16) * wb) / d, 255);
                    };
                    if (c0 > c1) { pal[2] = mix(2, 1, 3); pal[3] = mix(1, 2, 3); }
                    else { pal[2] = mix(1, 1, 2); pal[3] = 0; }  // transparent black
                    uint32_t bx = tx * 8 + (sb & 1) * 4, by = ty * 8 + (sb >> 1) * 4;
                    for (uint32_t y = 0; y < 4; y++)
                        for (uint32_t x = 0; x < 4; x++) put(bx + x, by + y, pal[(b[4 + y] >> (6 - 2 * x)) & 3]);
                }
        break;
    }
    default: std::fill(dst, dst + (size_t)w * h, rgba(255, 0, 255, 255)); break;  // magenta: unsupported
    }
}

}  // namespace rt::video
