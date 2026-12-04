// SPDX-License-Identifier: GPL-2.0-or-later
// Which game to run: the disc images next to winlanders.exe, the start-up picker when there are
// several, and restarting into another game (F2 menu, System page).
#pragma once
#include <string>
#include <vector>

#include "game.h"

namespace rt::launcher {

struct Game {
    const game::Profile* profile;
    std::string image;  // disc image ("" for an old full install that has game\sys + files only)
    std::string dir;    // game data folder: game\<GAMEID>, or game for an older single-game install
};

// Supported games in the current folder (the project root), Spyro's Adventure first.
std::vector<Game> scan();

// Picks the game to run: `forced` (--game) > the only one found > [General] Game > the picker.
// nullptr if there is none (error set) or the picker was closed (error empty).
const Game* choose(const std::vector<Game>& games, const std::string& forced, std::string& error);

// Games found at startup (for the menu's game switch).
const std::vector<Game>& available();

// Starts winlanders.exe again with `--game <key>` and ends this process (as closing the window does).
bool restart_with(const game::Profile& p);

}  // namespace rt::launcher
