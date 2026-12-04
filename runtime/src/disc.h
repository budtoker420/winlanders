// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace rt::disc {
// game_dir must contain sys/{boot.bin,bi2.bin,fst.bin,main.dol}; wbfs/dtk enable lazy extraction.
bool init(const std::string& game_dir, const std::string& wbfs, const std::string& dtk);
// First run without game/sys: extract the system files from the disc image (dtk). Returns false
// with a message for the player in `error` when the disc image or dtk is missing or extraction fails.
bool setup_sys(const std::string& game_dir, const std::string& image, const std::string& dtk, std::string& error);
// Read `len` bytes at byte offset `off` of the data partition.
bool read(uint64_t off, uint32_t len, uint8_t* dst);
const std::vector<uint8_t>& fst();
int verify_image();  // --disc-verify: compare extracted files with the image
}  // namespace rt::disc
