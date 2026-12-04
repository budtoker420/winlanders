// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// The supported games and the one this run plays. Everything the runtime needs that differs between
// Skylanders titles lives in a Profile; its recompiled code is a PPCModule in game\<key>.dll, built on the
// player's PC from their own disc (builder.cpp) and loaded by game_dll.cpp.
// select() picks the game at startup; bind() attaches its loaded module before any guest code runs.
#include <cstdint>
#include <string>
#include <vector>

#include <ppc/module.h>

namespace rt::game {

struct Profile {
    const char* id;          // disc game ID
    const char* key;         // short name: module namespace, --game argument, file suffixes
    uint64_t title_id;       // ES title ID (00010000 + game code)
    const char* name;        // shown in window title and messages
    const char* release;     // human-readable release, for "unsupported disc" messages
    uint32_t dol_size;       // exact main.dol the code was recompiled from
    uint64_t dol_fnv1a;
    // OS arena variables (debug output on fatal errors only)
    uint32_t mem1_lo, mem1_hi, mem2_lo, mem2_hi;
    // High-FPS build: float read by the game's dt clamp as the upper factor (x frame target).
    // 0 = not located yet (the clamp then stays at 3 frames).
    uint32_t dt_clamp_hi;
    int generation;          // 0 = Spyro's Adventure, 1 = Giants: which figures the game knows
    const char* roster_file;   // portal roster / presets (Spyro's Adventure keeps the original names)
    const char* presets_file;
    // /dev/net/kd/request NWC24iStartupSocket: true = reply like an offline console (request handled,
    // NWC24 error); false = fail the IOS request. Giants needs the first (otherwise its SOCleanup polls
    // "busy" forever at boot); Spyro's Adventure the second (it retries the socket startup constantly,
    // and only the IOS failure turns those retries into instant "busy" returns).
    bool net_offline_reply;
};

// All supported games, Spyro's Adventure first.
const std::vector<Profile>& profiles();
const Profile* find(const std::string& id_or_key);  // game ID ("SKYP52") or key ("giants"), any case

// Selects the game (profile() is valid after).
void select(const Profile& p);
// Attaches the selected game's recompiled code: resolves the symbols and overridden originals the
// runtime uses. Returns false (with a reason) if the module lacks one of them.
bool bind(const PPCModule& m, std::string& error);
const Profile& profile();
const PPCModule& module();
bool selected();

// Guest addresses the runtime needs, from the module's symbol table.
struct Symbols {
    uint32_t RunQueueBits, InterruptHandlerTable, OSDisableScheduler, OSEnableScheduler, OSReschedule,
        DecrementerExceptionCallback;
};
extern Symbols g_sym;

// The game's own versions of functions the runtime overrides (hle_<name> in hle_*.cpp, input.cpp,
// config.cpp), for overrides that call through to the original.
struct Imports {
    PPCFunc OSSleepThread, OSInitContext, __OSSetInterruptHandler, KPADSetConnectCallback,
        WPADSetExtensionCallback;
};
extern Imports g_imp;

}  // namespace rt::game
