// SPDX-License-Identifier: GPL-2.0-or-later
// Wii Remote + Nunchuk from keyboard, mouse and controller (input.cpp).
#pragma once

namespace rt::input {

// Window thread: the mouse wheel turned over the game window (WM_MOUSEWHEEL delta, 120 per notch).
// With mouse motion on, it twists the Wii Remote.
void on_wheel(int delta);

// Any thread: switch the controller's vibration off now (menu opening, window closing). While the game
// runs, rumble follows the game's own calls again at its next input read.
void stop_rumble();

}  // namespace rt::input
