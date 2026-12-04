// SPDX-License-Identifier: GPL-2.0-or-later
// In-game menu (Dear ImGui overlay, F2 by default): settings, controls and the portal roster.
// The game pauses while it is open.
#pragma once
#include <cstdint>

struct ID3D11Device;
struct ID3D11DeviceContext;

namespace rt::menu {

bool is_open();
void toggle();  // any thread

// Window thread, first thing in the window procedure. Opens/closes the menu on its key, feeds
// mouse and keyboard to it while open, and captures a key while one is being rebound.
// Returns true when the message was used up.
bool handle_message(void* hwnd, unsigned msg, uintptr_t wparam, intptr_t lparam);

// Present thread: draws the menu over the picture in the bound back buffer (only call while open).
void draw(ID3D11Device* dev, ID3D11DeviceContext* ctx, void* hwnd);

// Game thread, between frames: holds the game here while the menu is open. The guest clock is
// stopped for that time and the picture keeps being presented so the menu stays live.
void pause_point();

// Game input is ignored: the menu is open, or keys pressed while it was open are still held.
bool input_blocked(bool any_game_key_held);

}  // namespace rt::menu
