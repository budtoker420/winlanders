// SPDX-License-Identifier: GPL-2.0-or-later
// The selected game's recompiled code, game\<key>.dll: built on the player's PC from their own disc
// (builder.cpp), never shipped. Loading checks that the DLL was built from this game's main.dol, by
// this runtime's ABI and recompiler version, from the current recompiler inputs; otherwise it is rebuilt.
#pragma once
#include <string>

#include "game.h"

namespace rt::game_dll {

// game\<key>.dll (relative to the project root, the current directory).
std::string dll_path(const game::Profile& p);
// The recompiler inputs (symbols, names, hooks, overrides): data\<key> in a release, games\<key> in the
// source tree. Empty if neither exists.
std::string inputs_dir(const game::Profile& p);
uint64_t inputs_hash(const game::Profile& p);
// Folder of winlanders.exe (toolchain\ and sdk\ of a release live there).
std::string exe_dir();

// Loads the game's DLL, building it first (with a progress window) when it is missing or stale, or
// always when `rebuild`. `dol` is the verified main.dol extracted from the disc.
// Returns the module, or nullptr with `error` set.
const PPCModule* load(const game::Profile& p, const std::string& dol, bool rebuild, std::string& error);

}  // namespace rt::game_dll
