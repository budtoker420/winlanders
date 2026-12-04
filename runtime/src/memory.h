// SPDX-License-Identifier: GPL-2.0-or-later
// Guest physical memory and its virtual mirrors inside one 4 GB host reservation.
#pragma once
#include <cstdint>

namespace mem {

constexpr uint32_t kMem1Size = 24u << 20;  // 24 MB
constexpr uint32_t kMem2Size = 64u << 20;  // 64 MB
constexpr uint32_t kLockedCacheAddr = 0xE0000000u;
constexpr uint32_t kLockedCacheSize = 16u << 10;

// Reserves the guest address space and maps:
//   MEM1 at 0x80000000 (cached) and 0xC0000000 (uncached) -- same backing
//   MEM2 at 0x90000000 (cached) and 0xD0000000 (uncached) -- same backing
//   locked L1 cache scratch at 0xE0000000
// Returns the host base pointer; guest address `ea` lives at base + ea.
uint8_t* init();
uint8_t* base();

// True if [ea, ea+size) is backed by guest RAM.
bool is_ram(uint32_t ea, uint32_t size = 1);

}  // namespace mem
