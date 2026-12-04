// SPDX-License-Identifier: GPL-2.0-or-later
// One recompiled game, as exported by ppcrecomp (generated/<module>/ppc_module.cpp).
#pragma once
#include "context.h"

struct PPCSymbol {
    const char* name;
    uint32_t addr;
};
struct PPCImport {  // original guest version of a function the runtime overrides (hle_<name>)
    const char* name;
    PPCFunc func;
};

struct PPCModule {
    const char* name;  // namespace of the generated code, e.g. "ssa"
    uint32_t code_base, code_size, entry, func_count;
    const PPCFuncMapping* mappings;  // terminated by host == nullptr
    const PPCFuncName* names;        // terminated by name == nullptr
    const PPCSymbol* symbols;        // terminated by name == nullptr
    const PPCImport* imports;        // terminated by name == nullptr
};

// Games are not linked into the runtime. ppcrecomp's output is compiled into game\<module>.dll, on the
// player's PC from their own disc (runtime/src/builder.cpp), and loaded at start-up (game_dll.cpp).
// The DLL exports two functions:
//   const WLGameStamp* wl_game_stamp()                     what it was built from (read before init)
//   const PPCModule* wl_game_init(const WLRuntimeApi* api) nullptr if api->resolve lacks a function
// Bump WL_GAME_ABI when PPCContext, WLRuntimeApi, PPCModule or these exports change, and
// WL_RECOMP_VERSION when ppcrecomp's output changes: existing game DLLs are then rebuilt.
#define WL_GAME_ABI 1u
#define WL_RECOMP_VERSION 1u

struct WLGameStamp {
    uint32_t abi, recomp_version;
    uint32_t dol_size;
    uint64_t dol_fnv1a;    // FNV-1a of main.dol, as game::Profile::dol_fnv1a
    uint64_t inputs_fnv1a;  // FNV-1a of the recompiler inputs (wl_inputs_fnv1a)
};

using WLGameStampFn = const WLGameStamp* (*)();
using WLGameInitFn = const PPCModule* (*)(const WLRuntimeApi* api);

// FNV-1a over bytes, continued from h. Hashes main.dol and the recompiler input files.
inline uint64_t wl_fnv1a(const void* data, size_t n, uint64_t h = 1469598103934665603ull) {
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
