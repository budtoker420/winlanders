// SPDX-License-Identifier: GPL-2.0-or-later
// User settings from winlanders.ini (project root). A commented default file is written on
// first run; environment variables used for debugging still override where they exist.
#pragma once
#include <string>
#include <vector>

namespace rt::config {

struct Config {
    // [General]
    std::string game;          // "" = Ask (picker when several games are present), else a game ID (SSPP52 / SKYP52)
    // [Video]
    int resolution_scale = 2;  // internal resolution = 640x528 * scale (1 = original Wii)
    bool widescreen = false;   // game renders 16:9 (Wii widescreen mode), shown as 16:9
    bool fullscreen = false;   // borderless fullscreen at start (F11 / Alt+Enter toggles)
    bool vsync = false;        // wait for the monitor's refresh when presenting
    int anti_aliasing = 0;     // 0 off, 1 FXAA (edge smoothing on the final picture)
    int lighting = 0;          // 0 vanilla, 1 enhanced (per-pixel lighting + ambient occlusion)
    bool ui_upscaling = false; // upscale HUD / menu textures (FSR 1 EASU + RCAS) for a sharp interface
    int window_width = 0, window_height = 0;  // initial window client size (0 = automatic)
    int frame_rate = 60;  // frame-rate cap (high-FPS build only; the normal build is fixed at 60)
    // [Audio]
    float volume = 1.0f;  // 0.0 - 1.0
    bool mute = false;
    bool remote_speaker = true;  // play the Wii Remote speaker sounds through the PC
    // [Motion]
    bool mouse_motion = false;       // mouse flicks swing the Wii Remote, the wheel twists it
    bool controller_motion = false;  // triggers twist the remote by how far they are pressed, right-stick flicks swing it
    int motion_sensitivity = 5;      // 1-10: how easily a flick counts as a swing
    // [Gamepad]
    bool rumble = true;  // the game's Wii Remote rumble -> the controller's vibration
    // [Advanced]
    bool gpu_thread = true;  // graphics on its own CPU thread
    bool render_thread = true;  // Direct3D work on a further thread (pipelined with GX)
    bool vertex_thread = true;  // vertex decode + transform on one more thread
    bool console = false;    // show a console window with the log (else winlanders.log)
    std::string gpu;         // "" / Auto: the high-performance GPU; else part of the adapter name
};

const Config& get();
Config& edit();  // in-game menu: change settings live (call save() afterwards)
void load();  // reads winlanders.ini, writing the default file if it does not exist
// Writes the current settings into winlanders.ini: each value is replaced on its own line, comments and
// unknown lines are kept, and settings missing from an older file are added with their explanation.
bool save();

// [Input] keys bound to an action ("A", "StickUp", "TwistLeft", ...), as Windows virtual-key codes.
// Lock-free: safe to call from any thread while the menu rebinds keys.
const std::vector<int>& keys(const std::string& action);
// [Controller]: gamepad buttons bound to the same actions (codes kPadFirst.., see key_name: PadA, PadLB, ...).
const std::vector<int>& pad_keys(const std::string& action);
constexpr int kPadFirst = 0x1000;  // gamepad "keys", above all Windows virtual-key codes
enum PadCode : int {
    PadA = kPadFirst, PadB, PadX, PadY, PadLB, PadRB, PadLT, PadRT, PadBack, PadStart, PadL3, PadR3,
    PadUp, PadDown, PadLeft, PadRight,
    PadLStickUp, PadLStickDown, PadLStickLeft, PadLStickRight,
    PadRStickUp, PadRStickDown, PadRStickLeft, PadRStickRight,
    PadEnd
};
void set_keys(const std::string& action, const std::vector<int>& codes);
std::vector<int> default_keys(const std::string& action);
std::vector<std::string> actions();  // every [Input] action, in the order of the default file
std::string key_name(int vk);        // "F2", "LMB", "Space", ...: the names winlanders.ini uses

}  // namespace rt::config
