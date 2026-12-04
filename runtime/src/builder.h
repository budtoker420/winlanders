// SPDX-License-Identifier: GPL-2.0-or-later
// Builds a game's DLL on the player's PC: main.dol from their disc -> ppcrecomp -> C++ -> clang-cl ->
// lld-link -> game\<key>.dll. Winlanders ships no game code; this is where it comes from.
#pragma once
#include <cstdint>
#include <string>

#include "game.h"

namespace rt::builder {

// Builds `out_dll` from `dol` with the recompiler inputs in `inputs`, showing a progress window.
// Work files go to cache\<key>\ and are removed afterwards (a failed build keeps cache\<key>\build.log).
bool build(const game::Profile& p, const std::string& dol, const std::string& inputs, const std::string& out_dll,
           std::string& error);

// Hash of the recompiler input files, as ppcrecomp stamps it into the DLL.
uint64_t inputs_hash(const std::string& symbols, const std::string& names, const std::string& hooks,
                     const std::string& overrides);

}  // namespace rt::builder
