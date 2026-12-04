// SPDX-License-Identifier: GPL-2.0-or-later
#include "memory.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cstdio>
#include <cstdlib>

namespace mem {
namespace {

uint8_t* g_base = nullptr;

using VirtualAlloc2_t = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using MapViewOfFile3_t = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG,
                                       MEM_EXTENDED_PARAMETER*, ULONG);

[[noreturn]] void die(const char* what) {
    std::fprintf(stderr, "[mem] %s failed (error %lu)\n", what, GetLastError());
    std::exit(1);
}

struct Region {
    uint32_t addr, size;
    HANDLE section;  // backing
};

}  // namespace

uint8_t* init() {
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    auto pVirtualAlloc2 = (VirtualAlloc2_t)GetProcAddress(kb, "VirtualAlloc2");
    auto pMapViewOfFile3 = (MapViewOfFile3_t)GetProcAddress(kb, "MapViewOfFile3");
    if (!pVirtualAlloc2 || !pMapViewOfFile3) die("resolving VirtualAlloc2/MapViewOfFile3");

    constexpr SIZE_T kSpace = 0x100000000ull;
    g_base = (uint8_t*)pVirtualAlloc2(GetCurrentProcess(), nullptr, kSpace, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                      PAGE_NOACCESS, nullptr, 0);
    if (!g_base) die("reserving 4 GB guest space");

    HANDLE mem1 = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kMem1Size, nullptr);
    HANDLE mem2 = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kMem2Size, nullptr);
    HANDLE lc = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 64u << 10, nullptr);
    if (!mem1 || !mem2 || !lc) die("CreateFileMapping");

    // Ascending order; each region is carved out of the remaining placeholder.
    const Region regions[] = {
        {0x80000000u, kMem1Size, mem1},
        {0x90000000u, kMem2Size, mem2},
        {0xC0000000u, kMem1Size, mem1},
        {0xD0000000u, kMem2Size, mem2},
        {kLockedCacheAddr, 64u << 10, lc},  // 64 KB: allocation granularity
    };
    for (const Region& r : regions) {
        uint8_t* p = g_base + r.addr;
        // Split the placeholder so [p, p+size) is a placeholder of exactly that size.
        if (!VirtualFree(p, r.size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) die("splitting placeholder");
        if (!pMapViewOfFile3(r.section, GetCurrentProcess(), p, 0, r.size, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE,
                             nullptr, 0))
            die("mapping guest region");
    }
    return g_base;
}

uint8_t* base() { return g_base; }

bool is_ram(uint32_t ea, uint32_t size) {
    auto in = [&](uint32_t lo, uint32_t len) {
        return ea >= lo && (uint64_t)ea + size <= (uint64_t)lo + len;  // 64-bit: no wrap near 0xFFFFFFFF
    };
    return in(0x80000000u, kMem1Size) || in(0xC0000000u, kMem1Size) || in(0x90000000u, kMem2Size) ||
           in(0xD0000000u, kMem2Size) || in(kLockedCacheAddr, kLockedCacheSize);
}

}  // namespace mem
