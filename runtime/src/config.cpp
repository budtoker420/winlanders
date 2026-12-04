// SPDX-License-Identifier: GPL-2.0-or-later
#include "config.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>

#include <ppc/context.h>

#include "game.h"
#include "rt.h"

namespace rt::config {
namespace {

Config g_cfg;
// lower-case action -> virtual keys. Copy-on-write: the menu publishes a new map and old ones are kept
// alive (a few KB per edit), so keys() can hand out references without locking.
using KeyMap = std::map<std::string, std::vector<int>>;
std::atomic<const KeyMap*> g_keys{new KeyMap};
KeyMap* g_keys_building = nullptr;  // load(): the map being parsed into

const char* kDefaultIni = R"(; Winlanders settings. Delete this file to restore the defaults.

[General]
; Which game starts when the folder holds more than one disc image: Ask (a picker at start),
; SSPP52 (Skylanders: Spyro's Adventure) or SKYP52 (Skylanders: Giants). With one image, that game starts.
Game = Ask

[Video]
; Internal rendering resolution as a multiple of the Wii's 640x528 (1 = original, 2 = 1280x1056,
; 3 = 1920x1584, 4 = 2560x2112). Higher is sharper and costs more GPU time.
ResolutionScale = 2
; 16:9 widescreen. The game itself switches to its widescreen mode (wider field of view), exactly
; like a Wii set to 16:9. Off = original 4:3.
Widescreen = false
; Start in borderless fullscreen. F11 or Alt+Enter toggles at any time.
Fullscreen = false
; Wait for the monitor's refresh when presenting (removes tearing, may add a little latency).
VSync = false
; Smooth jagged edges: Off or FXAA (a light filter on the final picture, almost free). For the
; cleanest result combine it with ResolutionScale 3 or more.
AntiAliasing = Off
; Lighting: Vanilla (as on the Wii) or Enhanced (the game's lights computed per pixel for smoother
; shading on characters and objects, plus ambient occlusion: soft shadows in corners and contact areas).
Lighting = Vanilla
; Sharpen the HUD and menus: their small original textures are upscaled with AMD FSR 1 when loaded,
; so text, icons and portraits stay crisp at high ResolutionScale. On or Off.
UIUpscaling = Off
; Initial window size (client area). 0 = automatic (1280 wide, height from the aspect ratio).
WindowWidth = 0
WindowHeight = 0

[Audio]
; Master volume, 0.0 to 1.0.
Volume = 1.0
Mute = false
; Sounds the game plays on the Wii Remote's own speaker, played through your PC speakers instead.
RemoteSpeaker = true

[Motion]
; Motion controls (Wii Remote movement) from the mouse and the controller. They work alongside the motion
; keys in [Input]. Mouse: flick the mouse quickly to swing the Wii Remote that way (wiggle it to shake),
; and turn the mouse wheel to twist the remote; it levels out again when you stop.
MouseMotion = false
; Controller: the triggers twist the remote as far as they are pressed (left = twist left), and flicking the
; right stick swings the remote that way (wiggle it to shake).
ControllerMotion = false
; How easily a flick counts as a swing, 1 (only very fast flicks) to 10 (gentle flicks).
MotionSensitivity = 5

[Gamepad]
; Rumble: when the game makes the Wii Remote vibrate, the controller (Xbox-style, XInput) vibrates too.
Rumble = true

[Advanced]
; Run graphics on a separate CPU thread (much faster in busy scenes).
GpuThread = true
; Run Direct3D on one more thread, in parallel with the graphics thread (faster in busy scenes).
RenderThread = true
; Decode and position the game's vertices on one more thread (faster in busy scenes and close-ups).
VertexThread = true
; Show a console window with the log next to the game (troubleshooting). Off: the log is
; written to winlanders.log instead.
Console = false
; Which GPU runs the game: Auto (the fastest, e.g. the graphics card rather than integrated graphics)
; or part of a GPU's name as listed at the top of winlanders.log.
GPU = Auto

[Input]
; Keys for each Wii Remote / Nunchuk control, comma separated. Key names: A-Z, 0-9, F1-F24,
; Enter, Space, Tab, Esc, Backspace, Shift, Ctrl, Alt (or LShift, RCtrl, ...), Up, Down, Left,
; Right, Insert, Delete, Home, End, PageUp, PageDown, Numpad0-Numpad9, LMB, RMB, MMB, Mouse4,
; Mouse5, Minus, Equals, Comma, Period, Slash, Semicolon, Quote, LBracket, RBracket, Backslash,
; Grave. The mouse cursor is the Wii Remote pointer.
A = LMB, Enter, Space
B = RMB, Shift, Backspace
1 = 1
2 = 2
Plus = Tab
Minus = Esc
Home = F1
Z = Q
C = E
DpadUp = Up
DpadDown = Down
DpadLeft = Left
DpadRight = Right
; Nunchuk stick
StickUp = W
StickDown = S
StickLeft = A
StickRight = D
; Motion (Wii Remote gestures)
TwistLeft = Z
TwistRight = X
TiltUp = R
TiltDown = F
Shake = G, MMB
NunchukShake = H
TwistBackAndForth = V
PushPull = T
; Portal: swap the Skylander on the portal for the next / previous one listed in portal.txt
NextSkylander = RBracket
PreviousSkylander = LBracket
; Runtime
; Record the next two frames to captures\replay_NNN.bin (for graphics / performance bug reports)
RecordReplay = F9
; Open the in-game menu (settings, controls and the portal; the game pauses while it is open)
Menu = F2
Capture = F12
; Record a 10-second performance profile to hostprof.txt (for slowdown reports)
Profile = F10
FullscreenToggle = F11

[Controller]
; Gamepad (Xbox-style, XInput) buttons for the same controls, comma separated. Names: PadA, PadB, PadX,
; PadY, PadLB, PadRB, PadLT, PadRT, PadBack, PadStart, PadL3, PadR3, PadUp, PadDown, PadLeft, PadRight,
; PadLStickUp/Down/Left/Right, PadRStickUp/Down/Left/Right. The left stick also moves the Nunchuk stick
; smoothly and the right stick moves the Wii Remote pointer. Start + Back together open the in-game menu.
A = PadA
B = PadB
1 =
2 =
Plus = PadStart
Minus = PadBack
Home =
Z = PadX
C = PadY
DpadUp = PadUp
DpadDown = PadDown
DpadLeft = PadLeft
DpadRight = PadRight
StickUp = PadLStickUp
StickDown = PadLStickDown
StickLeft = PadLStickLeft
StickRight = PadLStickRight
TwistLeft = PadLT
TwistRight = PadRT
TiltUp =
TiltDown =
Shake = PadR3
NunchukShake = PadL3
TwistBackAndForth =
PushPull =
NextSkylander = PadRB
PreviousSkylander = PadLB
RecordReplay =
Menu =
Capture =
Profile =
FullscreenToggle =
)";

std::string lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}
std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}
bool parse_bool(const std::string& v) {
    std::string l = lower(v);
    return l == "1" || l == "true" || l == "yes" || l == "on";
}

int key_code(std::string name) {
    std::string n = lower(name);
    if (n.size() == 1 && std::isalpha((unsigned char)n[0])) return std::toupper((unsigned char)n[0]);
    if (n.size() == 1 && std::isdigit((unsigned char)n[0])) return n[0];
    if (n.size() >= 2 && n[0] == 'f' && std::all_of(n.begin() + 1, n.end(), ::isdigit)) {
        int f = std::stoi(n.substr(1));
        if (f >= 1 && f <= 24) return VK_F1 + f - 1;
    }
    if (n.rfind("numpad", 0) == 0 && n.size() == 7 && std::isdigit((unsigned char)n[6])) return VK_NUMPAD0 + (n[6] - '0');
    for (int c = kPadFirst; c < PadEnd; c++)
        if (lower(key_name(c)) == n) return c;
    static const std::map<std::string, int> names = {
        {"enter", VK_RETURN}, {"return", VK_RETURN}, {"space", VK_SPACE}, {"tab", VK_TAB}, {"esc", VK_ESCAPE},
        {"escape", VK_ESCAPE}, {"backspace", VK_BACK}, {"shift", VK_SHIFT}, {"lshift", VK_LSHIFT}, {"rshift", VK_RSHIFT},
        {"ctrl", VK_CONTROL}, {"control", VK_CONTROL}, {"lctrl", VK_LCONTROL}, {"rctrl", VK_RCONTROL}, {"alt", VK_MENU},
        {"lalt", VK_LMENU}, {"ralt", VK_RMENU}, {"up", VK_UP}, {"down", VK_DOWN}, {"left", VK_LEFT}, {"right", VK_RIGHT},
        {"insert", VK_INSERT}, {"delete", VK_DELETE}, {"home", VK_HOME}, {"end", VK_END}, {"pageup", VK_PRIOR},
        {"pagedown", VK_NEXT}, {"lmb", VK_LBUTTON}, {"mouseleft", VK_LBUTTON}, {"rmb", VK_RBUTTON}, {"mouseright", VK_RBUTTON},
        {"mmb", VK_MBUTTON}, {"mousemiddle", VK_MBUTTON}, {"mouse4", VK_XBUTTON1}, {"mouse5", VK_XBUTTON2},
        {"minus", VK_OEM_MINUS}, {"equals", VK_OEM_PLUS}, {"comma", VK_OEM_COMMA}, {"period", VK_OEM_PERIOD},
        {"slash", VK_OEM_2}, {"semicolon", VK_OEM_1}, {"quote", VK_OEM_7}, {"lbracket", VK_OEM_4}, {"rbracket", VK_OEM_6},
        {"backslash", VK_OEM_5}, {"grave", VK_OEM_3}, {"capslock", VK_CAPITAL},
    };
    auto it = names.find(n);
    return it != names.end() ? it->second : 0;
}

void apply(const std::string& section, const std::string& key, const std::string& value) {
    std::string s = lower(section), k = lower(key);
    if (s == "general") {
        if (k == "game") g_cfg.game = lower(value) == "ask" ? "" : value;
    } else if (s == "video") {
        if (k == "resolutionscale") g_cfg.resolution_scale = std::clamp(std::atoi(value.c_str()), 1, 8);
        else if (k == "widescreen") g_cfg.widescreen = parse_bool(value);
        else if (k == "fullscreen") g_cfg.fullscreen = parse_bool(value);
        else if (k == "vsync") g_cfg.vsync = parse_bool(value);
        else if (k == "uiupscaling") g_cfg.ui_upscaling = parse_bool(value);
        else if (k == "lighting") g_cfg.lighting = lower(value).rfind("enh", 0) == 0 ? 1 : 0;
        else if (k == "antialiasing") {
            std::string v = lower(value);
            g_cfg.anti_aliasing = (v.rfind("fxaa", 0) == 0 || v == "on" || v == "true" || v == "1") ? 1 : 0;
        }
        else if (k == "windowwidth") g_cfg.window_width = std::max(0, std::atoi(value.c_str()));
        else if (k == "windowheight") g_cfg.window_height = std::max(0, std::atoi(value.c_str()));
#ifdef WL_HIGHFPS
        else if (k == "framerate") g_cfg.frame_rate = std::clamp(std::atoi(value.c_str()), 30, 240);
#endif
    } else if (s == "audio") {
        if (k == "volume") g_cfg.volume = std::clamp((float)std::atof(value.c_str()), 0.0f, 1.0f);
        else if (k == "mute") g_cfg.mute = parse_bool(value);
        else if (k == "remotespeaker") g_cfg.remote_speaker = parse_bool(value);
    } else if (s == "motion") {
        if (k == "mousemotion") g_cfg.mouse_motion = parse_bool(value);
        else if (k == "controllermotion") g_cfg.controller_motion = parse_bool(value);
        else if (k == "motionsensitivity") g_cfg.motion_sensitivity = std::clamp(std::atoi(value.c_str()), 1, 10);
    } else if (s == "gamepad") {
        if (k == "rumble") g_cfg.rumble = parse_bool(value);
    } else if (s == "advanced") {
        if (k == "gputhread") g_cfg.gpu_thread = parse_bool(value);
        else if (k == "renderthread") g_cfg.render_thread = parse_bool(value);
        else if (k == "vertexthread") g_cfg.vertex_thread = parse_bool(value);
        else if (k == "console") g_cfg.console = parse_bool(value);
        else if (k == "gpu") g_cfg.gpu = value;
    } else if (s == "input" || s == "controller") {
        std::vector<int> codes;
        std::stringstream ss(value);
        std::string item;
        while (std::getline(ss, item, ',')) {
            item = trim(item);
            if (item.empty()) continue;
            if (int c = key_code(item)) codes.push_back(c);
            else log("config", "[%s] %s: unknown key name \"%s\"", section.c_str(), key.c_str(), item.c_str());
        }
        if (g_keys_building) (*g_keys_building)[s == "controller" ? "@" + k : k] = codes;
    }
}

void parse(const std::string& text) {
    std::stringstream in(text);
    std::string line, section;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line[0] == '[') {
            section = trim(line.substr(1, line.find(']') - 1));
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string value = trim(line.substr(eq + 1));
        if (size_t c = value.find(';'); c != std::string::npos) value = trim(value.substr(0, c));
        apply(section, trim(line.substr(0, eq)), value);
    }
}

}  // namespace

const Config& get() { return g_cfg; }
Config& edit() { return g_cfg; }

void load() {
    auto* km = new KeyMap;
    g_keys_building = km;
    struct Publish { KeyMap* m; ~Publish() { g_keys.store(m); g_keys_building = nullptr; } } publish{km};
    parse(kDefaultIni);
#ifdef WL_HIGHFPS
    g_cfg.frame_rate = 120;  // this build's default when the ini has no FrameRate line
#endif  // defaults first (also fills any action missing from the user's file)
    std::ifstream f("winlanders.ini");
    if (!f) {
        std::ofstream o("winlanders.ini");
        o << kDefaultIni;
#ifdef WL_HIGHFPS
        o << "\n[Video]\n; High-FPS build: frame-rate cap, 30-240 (120/144 need a high-refresh monitor;\n"
             "; with VSync on, a 60 Hz monitor still shows 60).\nFrameRate = 120\n";
#endif
        log("config", "wrote default settings to winlanders.ini");
        return;
    }
    std::stringstream ss;
    ss << f.rdbuf();
    parse(ss.str());
    log("config", "winlanders.ini: scale %dx, widescreen %s, fullscreen %s, vsync %s, anti-aliasing %s, lighting %s, UI upscaling %s, volume %.2f%s, gpu thread %s",
        g_cfg.resolution_scale, g_cfg.widescreen ? "on" : "off", g_cfg.fullscreen ? "on" : "off", g_cfg.vsync ? "on" : "off",
        g_cfg.anti_aliasing ? "FXAA" : "off", g_cfg.lighting ? "enhanced" : "vanilla", g_cfg.ui_upscaling ? "on" : "off",
        g_cfg.volume, g_cfg.mute ? " (muted)" : "", g_cfg.gpu_thread ? "on" : "off");
}

const std::vector<int>& keys(const std::string& action) {
    static const std::vector<int> none;
    const KeyMap* m = g_keys.load(std::memory_order_acquire);
    auto it = m->find(lower(action));
    return it != m->end() ? it->second : none;
}

const std::vector<int>& pad_keys(const std::string& action) { return keys("@" + action); }

void set_keys(const std::string& action, const std::vector<int>& codes) {
    static std::mutex mu;  // writers only (the menu)
    std::lock_guard<std::mutex> lk(mu);
    auto* m = new KeyMap(*g_keys.load());
    (*m)[lower(action)] = codes;
    g_keys.store(m, std::memory_order_release);  // the previous map stays allocated: readers may hold references
}

namespace {
// Calls fn(section, key, value) for each setting line of the default file.
template <class F>
void each_default(F&& fn) {
    std::stringstream in(kDefaultIni);
    std::string line, section;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == ';') continue;
        if (line[0] == '[') { section = trim(line.substr(1, line.find(']') - 1)); continue; }
        size_t eq = line.find('=');
        if (eq != std::string::npos) fn(section, trim(line.substr(0, eq)), trim(line.substr(eq + 1)));
    }
}
}  // namespace

std::vector<std::string> actions() {
    std::vector<std::string> out;
    each_default([&](const std::string& sec, const std::string& key, const std::string&) {
        if (lower(sec) == "input") out.push_back(key);
    });
    return out;
}

std::vector<int> default_keys(const std::string& action) {
    std::vector<int> codes;
    each_default([&](const std::string& sec, const std::string& key, const std::string& value) {
        if (lower(sec) != "input" || lower(key) != lower(action)) return;
        std::stringstream ss(value);
        std::string item;
        while (std::getline(ss, item, ','))
            if (int c = key_code(trim(item))) codes.push_back(c);
    });
    return codes;
}

std::string key_name(int vk) {
    if (vk >= kPadFirst && vk < PadEnd) {
        static const char* const pad[] = {"PadA", "PadB", "PadX", "PadY", "PadLB", "PadRB", "PadLT", "PadRT", "PadBack",
            "PadStart", "PadL3", "PadR3", "PadUp", "PadDown", "PadLeft", "PadRight", "PadLStickUp", "PadLStickDown",
            "PadLStickLeft", "PadLStickRight", "PadRStickUp", "PadRStickDown", "PadRStickLeft", "PadRStickRight"};
        return pad[vk - kPadFirst];
    }
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::string(1, (char)vk);
    if (vk >= VK_F1 && vk <= VK_F24) return "F" + std::to_string(vk - VK_F1 + 1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return "Numpad" + std::to_string(vk - VK_NUMPAD0);
    static const std::pair<int, const char*> names[] = {
        {VK_RETURN, "Enter"}, {VK_SPACE, "Space"}, {VK_TAB, "Tab"}, {VK_ESCAPE, "Esc"}, {VK_BACK, "Backspace"},
        {VK_SHIFT, "Shift"}, {VK_LSHIFT, "LShift"}, {VK_RSHIFT, "RShift"}, {VK_CONTROL, "Ctrl"}, {VK_LCONTROL, "LCtrl"},
        {VK_RCONTROL, "RCtrl"}, {VK_MENU, "Alt"}, {VK_LMENU, "LAlt"}, {VK_RMENU, "RAlt"}, {VK_UP, "Up"}, {VK_DOWN, "Down"},
        {VK_LEFT, "Left"}, {VK_RIGHT, "Right"}, {VK_INSERT, "Insert"}, {VK_DELETE, "Delete"}, {VK_HOME, "Home"},
        {VK_END, "End"}, {VK_PRIOR, "PageUp"}, {VK_NEXT, "PageDown"}, {VK_LBUTTON, "LMB"}, {VK_RBUTTON, "RMB"},
        {VK_MBUTTON, "MMB"}, {VK_XBUTTON1, "Mouse4"}, {VK_XBUTTON2, "Mouse5"}, {VK_OEM_MINUS, "Minus"},
        {VK_OEM_PLUS, "Equals"}, {VK_OEM_COMMA, "Comma"}, {VK_OEM_PERIOD, "Period"}, {VK_OEM_2, "Slash"},
        {VK_OEM_1, "Semicolon"}, {VK_OEM_7, "Quote"}, {VK_OEM_4, "LBracket"}, {VK_OEM_6, "RBracket"},
        {VK_OEM_5, "Backslash"}, {VK_OEM_3, "Grave"}, {VK_CAPITAL, "CapsLock"},
    };
    for (auto& [code, name] : names)
        if (code == vk) return name;
    return std::string();
}

namespace {
std::string fmt_bool(bool b) { return b ? "true" : "false"; }

// Every setting as written to the file: (section, key, value).
std::vector<std::array<std::string, 3>> entries() {
    const Config& c = g_cfg;
    char vol[16];
    std::snprintf(vol, sizeof vol, "%.2f", c.volume);
    std::vector<std::array<std::string, 3>> e = {
        {"General", "Game", c.game.empty() ? "Ask" : c.game},
        {"Video", "ResolutionScale", std::to_string(c.resolution_scale)},
        {"Video", "Widescreen", fmt_bool(c.widescreen)},
        {"Video", "Fullscreen", fmt_bool(c.fullscreen)},
        {"Video", "VSync", fmt_bool(c.vsync)},
        {"Video", "AntiAliasing", c.anti_aliasing ? "FXAA" : "Off"},
        {"Video", "Lighting", c.lighting ? "Enhanced" : "Vanilla"},
        {"Video", "UIUpscaling", c.ui_upscaling ? "On" : "Off"},
        {"Video", "WindowWidth", std::to_string(c.window_width)},
        {"Video", "WindowHeight", std::to_string(c.window_height)},
#ifdef WL_HIGHFPS
        {"Video", "FrameRate", std::to_string(c.frame_rate)},
#endif
        {"Audio", "Volume", vol},
        {"Audio", "Mute", fmt_bool(c.mute)},
        {"Audio", "RemoteSpeaker", fmt_bool(c.remote_speaker)},
        {"Motion", "MouseMotion", fmt_bool(c.mouse_motion)},
        {"Motion", "ControllerMotion", fmt_bool(c.controller_motion)},
        {"Motion", "MotionSensitivity", std::to_string(c.motion_sensitivity)},
        {"Gamepad", "Rumble", fmt_bool(c.rumble)},
        {"Advanced", "GpuThread", fmt_bool(c.gpu_thread)},
        {"Advanced", "RenderThread", fmt_bool(c.render_thread)},
        {"Advanced", "VertexThread", fmt_bool(c.vertex_thread)},
        {"Advanced", "Console", fmt_bool(c.console)},
        {"Advanced", "GPU", c.gpu.empty() ? "Auto" : c.gpu},
    };
    for (const auto& a : actions()) {
        std::string v;
        for (int vk : keys(a)) {
            std::string n = key_name(vk);
            if (n.empty()) continue;
            if (!v.empty()) v += ", ";
            v += n;
        }
        e.push_back({"Input", a, v});
    }
    for (const auto& a : actions()) {
        std::string v;
        for (int c : pad_keys(a)) {
            std::string n = key_name(c);
            if (n.empty()) continue;
            if (!v.empty()) v += ", ";
            v += n;
        }
        e.push_back({"Controller", a, v});
    }
    return e;
}

// The explanation lines directly above `key` in the default file (added along with a missing setting).
std::vector<std::string> default_comment(const std::string& section, const std::string& key) {
    std::stringstream in(kDefaultIni);
    std::string line, sec;
    std::vector<std::string> block;
    while (std::getline(in, line)) {
        std::string t = trim(line);
        if (t.empty()) { block.clear(); continue; }
        if (t[0] == '[') { sec = lower(trim(t.substr(1, t.find(']') - 1))); block.clear(); continue; }
        if (t[0] == ';') { block.push_back(t); continue; }
        size_t eq = t.find('=');
        if (eq != std::string::npos && sec == lower(section) && lower(trim(t.substr(0, eq))) == lower(key)) return block;
        block.clear();
    }
    return {};
}
}  // namespace

bool save() {
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    std::vector<std::string> lines;
    {
        std::ifstream f("winlanders.ini");
        std::stringstream src;
        if (f) src << f.rdbuf(); else src << kDefaultIni;
        std::string line;
        while (std::getline(src, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
        }
    }
    auto e = entries();
    std::vector<bool> done(e.size(), false);
    std::string section;
    for (auto& line : lines) {
        std::string t = trim(line);
        if (t.empty() || t[0] == ';' || t[0] == '#') continue;
        if (t[0] == '[') { section = trim(t.substr(1, t.find(']') - 1)); continue; }
        size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(t.substr(0, eq));
        for (size_t i = 0; i < e.size(); i++) {
            if (lower(e[i][0]) != lower(section) || lower(e[i][1]) != lower(key)) continue;
            std::string rest = t.substr(eq + 1), comment;
            if (size_t c = rest.find(';'); c != std::string::npos) comment = "  " + trim(rest.substr(c));
            line = key + " = " + e[i][2] + comment;
            done[i] = true;
        }
    }
    // Settings the file doesn't have yet: add them at the end of their section (or in a new section).
    for (size_t i = 0; i < e.size(); i++) {
        if (done[i]) continue;
        std::vector<std::string> add;
        if (lower(e[i][0]) != "input" || lower(e[i][1]) == "menu") add = default_comment(e[i][0], e[i][1]);
        add.push_back(e[i][1] + " = " + e[i][2]);
        size_t at = std::string::npos;  // after the last non-empty line of the section's last occurrence
        std::string sec;
        for (size_t k = 0; k < lines.size(); k++) {
            std::string t = trim(lines[k]);
            if (!t.empty() && t[0] == '[') { sec = trim(t.substr(1, t.find(']') - 1)); continue; }
            if (!t.empty() && lower(sec) == lower(e[i][0])) at = k + 1;
        }
        if (at == std::string::npos) {
            lines.push_back("");
            lines.push_back("[" + e[i][0] + "]");
            at = lines.size();
        }
        lines.insert(lines.begin() + (std::ptrdiff_t)at, add.begin(), add.end());
    }
    std::string out;
    for (auto& l : lines) out += l + "\n";
    {
        std::ofstream o("winlanders.ini.tmp", std::ios::binary);
        if (!(o << out)) return false;
    }
    if (!MoveFileExW(L"winlanders.ini.tmp", L"winlanders.ini", MOVEFILE_REPLACE_EXISTING)) {
        log("config", "could not write winlanders.ini (error %lu)", GetLastError());
        return false;
    }
    return true;
}

}  // namespace rt::config

// SCGetAspectRatio(): the console's TV aspect setting (0 = 4:3, 1 = 16:9). The game picks its
// projection and HUD layout from it, so widescreen is the game's own 16:9 mode.
PPC_FUNC(hle_SCGetAspectRatio) {
    (void)base;
    ctx.r[3] = rt::config::get().widescreen ? 1 : 0;
}
