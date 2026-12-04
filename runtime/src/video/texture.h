// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>

namespace rt::video {

enum class TexFormat : uint32_t { I4 = 0, I8 = 1, IA4 = 2, IA8 = 3, RGB565 = 4, RGB5A3 = 5, RGBA8 = 6, CI4 = 8, CI8 = 9, CI14X2 = 10, CMPR = 14 };
enum class TlutFormat : uint32_t { IA8 = 0, RGB565 = 1, RGB5A3 = 2 };

uint32_t texture_size(TexFormat fmt, uint32_t w, uint32_t h);  // bytes of the level-0 image
// Decodes level 0 into RGBA8 (R in the lowest byte). tlut: big-endian palette (CI formats).
void decode_texture(TexFormat fmt, uint32_t w, uint32_t h, const uint8_t* src, const uint8_t* tlut, TlutFormat tf,
                    uint32_t* dst);

}  // namespace rt::video
