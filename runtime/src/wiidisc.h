// SPDX-License-Identifier: GPL-2.0-or-later
// Reads the game's data partition straight from the user's Wii disc image (.wbfs or .iso),
// decrypting it in-process. Offsets are data-partition offsets, as the game's DVD reads use.
#pragma once
#include <cstdint>
#include <string>

namespace rt::wiidisc {

// Opens the image; false (with a reason in `error`) if it is not a readable Wii disc image.
bool open(const std::string& path, std::string& error);
bool is_open();
std::string game_id();  // 6 characters from the disc header, e.g. "SSPP52"
// Game ID of any .wbfs / .iso image without opening it for reading ("" if not a Wii disc image).
std::string peek_game_id(const std::string& path);
// Read `len` bytes at data-partition offset `off`. Thread-safe.
bool read(uint64_t off, uint64_t len, uint8_t* dst);

}  // namespace rt::wiidisc
