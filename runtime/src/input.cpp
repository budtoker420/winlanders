// SPDX-License-Identifier: GPL-2.0-or-later
// Keyboard & mouse, or an Xbox-style gamepad (XInput), -> Wii Remote + Nunchuk, injected at the KPAD level.
//
// The game polls WPADProbe(chan, &type) and then KPADRead(chan, buf, max). Both are
// replaced natively: channel 0 is a Wii Remote with a Nunchuk attached, other channels
// are empty. KPADStatus (this SDK, 0xF0 bytes per sample):
//   +0x00 hold  +0x04 trig  +0x08 release
//   +0x0C acc (Vec) +0x18 acc_value +0x1C acc_speed
//   +0x20 pos (Vec2) +0x28 vec +0x30 speed
//   +0x34 horizon (Vec2) +0x3C hori_vec +0x44 hori_speed
//   +0x48 dist +0x4C dist_vec +0x50 dist_speed +0x54 acc_vertical (Vec2)
//   +0x5C dev_type +0x5D wpad_err +0x5E dpd_valid_fg +0x5F data_format
//   +0x60 extension status (Nunchuk: stick Vec2, acc Vec, acc_value, acc_speed)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <xinput.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include <ppc/context.h>

#include "game.h"
#include "rt.h"
#include "config.h"
#include "input.h"
#include "portal.h"
#include "video/video.h"
#include "ui/menu.h"
#include "gx.h"

namespace rt::input {
namespace {

enum : uint32_t {
    BTN_LEFT = 0x0001, BTN_RIGHT = 0x0002, BTN_DOWN = 0x0004, BTN_UP = 0x0008, BTN_PLUS = 0x0010,
    BTN_2 = 0x0100, BTN_1 = 0x0200, BTN_B = 0x0400, BTN_A = 0x0800, BTN_MINUS = 0x1000,
    BTN_Z = 0x2000, BTN_C = 0x4000, BTN_HOME = 0x8000,
};

// Wii Remote buttons and the winlanders.ini [Input] actions that press them.
struct ButtonAction {
    const char* action;
    uint32_t button;
};
constexpr ButtonAction kButtons[] = {
    {"A", BTN_A},           {"B", BTN_B},           {"1", BTN_1},          {"2", BTN_2},
    {"Plus", BTN_PLUS},     {"Minus", BTN_MINUS},   {"Home", BTN_HOME},    {"Z", BTN_Z},
    {"C", BTN_C},           {"DpadUp", BTN_UP},     {"DpadDown", BTN_DOWN}, {"DpadLeft", BTN_LEFT},
    {"DpadRight", BTN_RIGHT},
};

uint32_t g_prev = 0;  // buttons held at the previous KPADRead

#pragma comment(lib, "xinput.lib")
// Gamepad: the first connected XInput controller. Empty slots are slow to poll, so while none is
// connected the slots are only checked every 2 seconds.
struct Pad {
    int slot = -1;
    uint64_t next_scan = 0;
    XINPUT_GAMEPAD g{};
    bool connected = false;
    bool rumbling = false;  // vibration currently switched on
} g_pad;

// ---- rumble: the game's WPADControlMotor (Wii Remote motor) -> the controller's vibration
std::atomic<bool> g_motor{false};  // the game wants the Wii Remote's motor running
std::mutex g_rumble_mu;            // XInputSetState from the game thread and the window thread
// Switches the controller's vibration on or off (only when it changes). Strong low motor, lighter high
// motor: close to the Wii Remote's single buzz.
void set_vibration(bool on) {
    std::lock_guard<std::mutex> lk(g_rumble_mu);
    if (on == g_pad.rumbling || g_pad.slot < 0) { if (g_pad.slot < 0) g_pad.rumbling = false; return; }
    XINPUT_VIBRATION v{};
    v.wLeftMotorSpeed = on ? 0x9000 : 0;
    v.wRightMotorSpeed = on ? 0x4000 : 0;
    if (XInputSetState((DWORD)g_pad.slot, &v) == ERROR_SUCCESS) g_pad.rumbling = on;
}
void pad_poll() {
    uint64_t now = GetTickCount64();
    g_pad.connected = false;
    if (g_pad.slot >= 0) {
        XINPUT_STATE st{};
        if (XInputGetState((DWORD)g_pad.slot, &st) == ERROR_SUCCESS) {
            g_pad.g = st.Gamepad;
            g_pad.connected = true;
            return;
        }
        log("input", "controller %d disconnected", g_pad.slot);
        g_pad.slot = -1;
        g_pad.rumbling = false;
    }
    if (now < g_pad.next_scan) return;
    g_pad.next_scan = now + 2000;
    for (int i = 0; i < 4; i++) {
        XINPUT_STATE st{};
        if (XInputGetState((DWORD)i, &st) == ERROR_SUCCESS) {
            g_pad.slot = i;
            g_pad.g = st.Gamepad;
            g_pad.connected = true;
            log("input", "controller %d connected (XInput)", i);
            return;
        }
    }
}
float stick_axis(SHORT v) { return std::clamp((float)v / 32767.0f, -1.0f, 1.0f); }
// A stick with a radial dead zone, rescaled so the edge of the dead zone is 0.
void stick(SHORT x, SHORT y, float out[2]) {
    float fx = stick_axis(x), fy = stick_axis(y), m = std::sqrt(fx * fx + fy * fy);
    constexpr float dz = 0.24f;
    if (m < dz) { out[0] = out[1] = 0; return; }
    float k = std::min(1.0f, (m - dz) / (1.0f - dz)) / m;
    out[0] = fx * k;
    out[1] = fy * k;
}
bool pad_down(int code) {
    if (!g_pad.connected) return false;
    const XINPUT_GAMEPAD& g = g_pad.g;
    float l[2], r[2];
    stick(g.sThumbLX, g.sThumbLY, l);
    stick(g.sThumbRX, g.sThumbRY, r);
    switch (code) {
    case config::PadA: return g.wButtons & XINPUT_GAMEPAD_A;
    case config::PadB: return g.wButtons & XINPUT_GAMEPAD_B;
    case config::PadX: return g.wButtons & XINPUT_GAMEPAD_X;
    case config::PadY: return g.wButtons & XINPUT_GAMEPAD_Y;
    case config::PadLB: return g.wButtons & XINPUT_GAMEPAD_LEFT_SHOULDER;
    case config::PadRB: return g.wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER;
    case config::PadLT: return g.bLeftTrigger > 100;
    case config::PadRT: return g.bRightTrigger > 100;
    case config::PadBack: return g.wButtons & XINPUT_GAMEPAD_BACK;
    case config::PadStart: return g.wButtons & XINPUT_GAMEPAD_START;
    case config::PadL3: return g.wButtons & XINPUT_GAMEPAD_LEFT_THUMB;
    case config::PadR3: return g.wButtons & XINPUT_GAMEPAD_RIGHT_THUMB;
    case config::PadUp: return g.wButtons & XINPUT_GAMEPAD_DPAD_UP;
    case config::PadDown: return g.wButtons & XINPUT_GAMEPAD_DPAD_DOWN;
    case config::PadLeft: return g.wButtons & XINPUT_GAMEPAD_DPAD_LEFT;
    case config::PadRight: return g.wButtons & XINPUT_GAMEPAD_DPAD_RIGHT;
    case config::PadLStickUp: return l[1] > 0.5f;
    case config::PadLStickDown: return l[1] < -0.5f;
    case config::PadLStickLeft: return l[0] < -0.5f;
    case config::PadLStickRight: return l[0] > 0.5f;
    case config::PadRStickUp: return r[1] > 0.5f;
    case config::PadRStickDown: return r[1] < -0.5f;
    case config::PadRStickLeft: return r[0] < -0.5f;
    case config::PadRStickRight: return r[0] > 0.5f;
    default: return false;
    }
}

bool down(int vk) { return vk >= config::kPadFirst ? pad_down(vk) : (GetAsyncKeyState(vk) & 0x8000) != 0; }
bool held(const char* action) {
    for (int vk : config::keys(action))
        if (down(vk)) return true;
    for (int c : config::pad_keys(action))
        if (pad_down(c)) return true;
    return false;
}
// The left stick drives the Nunchuk stick smoothly when the Stick actions are bound to it.
bool pad_bound(const char* action, int code) {
    for (int c : config::pad_keys(action))
        if (c == code) return true;
    return false;
}
void wf(uint32_t ea, float v) { w32(ea, std::bit_cast<uint32_t>(v)); }

struct Sample {
    uint32_t buttons = 0;
    float stick[2] = {0, 0};
    float pointer[2] = {0, 0};
    bool pointer_valid = false;
    // Motion targets from the motion keys: roll/pitch in radians, shake on/off.
    float roll = 0, pitch = 0;
    bool shake_remote = false, shake_nunchuk = false;
    bool jiggle = false, thrust = false;
    // Motion controls: a flick of the mouse or the right stick swings the remote (dir: screen x right,
    // y up, length 1); amp is its strength in g.
    bool swing = false;
    float swing_dir[2] = {0, 0}, swing_amp = 0;
};

// Motion keys (Wii Remote gestures):
//   Z / X  twist the remote left / right (roll, up to 90 degrees, like turning a key)
//   R / F  tilt the remote up / down (pitch)
//   G or middle mouse  shake the remote     H  shake the Nunchuk
//   V  twist back and forth repeatedly      T  push towards the screen and pull back repeatedly
constexpr float kQuarter = 1.5707963f;

// Smoothed motion state, advanced at each KPADRead.
struct Motion {
    float roll = 0, pitch = 0;
    float acc[3] = {0, -1, 0}, nacc[3] = {0, -1, 0};
    float hori[2] = {1, 0};
    uint64_t last = 0;
    float phase = 0;
    // The swing in progress: two ~7 Hz cycles of acceleration along dir (the pattern of the Shake key,
    // so whatever the game recognises as a shake recognises a swing).
    float swing_dir[2] = {0, 0}, swing_amp = 0;
    float swing_t = 0, swing_end = 0;  // seconds into the swing; it lasts while swing_t < swing_end
} g_motion;

// ---- motion controls (MouseMotion / ControllerMotion in winlanders.ini, F2 > Controls)
constexpr float kSwingTime = 0.28f;  // seconds per swing
std::atomic<int> g_wheel{0};         // wheel delta not yet read by the game thread

double seconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}
// Flick speed (screen heights per second for the mouse, stick travel per second for the stick) that counts
// as a swing: sensitivity 1 = 6.0, 5 = 4.2, 10 = 1.95.
float flick_threshold() { return 6.0f - 0.45f * (float)(config::get().motion_sensitivity - 1); }
// A swing's strength from how far past the threshold the flick was: 2.5 g (as the Shake key) up to 3.4 g,
// about the most a Wii Remote measures.
float swing_amp(float speed) { return std::min(3.4f, 2.0f + 0.5f * speed / flick_threshold()); }
void set_swing(Sample& s, float dx, float dy, float speed) {
    float len = std::hypot(dx, dy);
    if (len <= 0) return;
    s.swing = true;
    s.swing_dir[0] = dx / len;
    s.swing_dir[1] = dy / len;
    s.swing_amp = swing_amp(speed);
}

// Mouse: the cursor's speed between two reads; fast enough = a flick in that direction. Repeated flicks
// (wiggling the mouse) keep restarting the swing, which shakes the remote.
void mouse_motion(Sample& s, HWND hwnd) {
    static POINT last{};
    static double last_t = 0;
    static bool have = false;
    POINT p;
    RECT rc;
    double now = seconds();
    if (!GetCursorPos(&p) || !GetClientRect(hwnd, &rc) || rc.bottom <= 0) { have = false; return; }
    double dt = now - last_t;
    bool fresh = have && dt > 0.002 && dt < 0.1;  // after a pause (menu, focus lost) only take a new start
    float dx = (float)(p.x - last.x), dy = (float)(p.y - last.y);
    last = p;
    last_t = now;
    have = true;
    if (!fresh) return;
    float speed = std::hypot(dx, dy) / (float)rc.bottom / (float)dt;  // screen heights per second
    if (speed >= flick_threshold()) set_swing(s, dx, -dy, speed);
}
// Mouse wheel: each notch twists the remote 30 degrees (wheel down = clockwise), up to 90; with no
// scrolling for 0.6 s it levels out again.
float wheel_roll() {
    static float roll = 0;
    static double last = 0;
    int d = g_wheel.exchange(0);
    double now = seconds();
    if (d) {
        roll = std::clamp(roll - (float)d / 120.0f * (kQuarter / 3), -kQuarter, kQuarter);
        last = now;
    } else if (now - last > 0.6) {
        roll = 0;
    }
    return roll;
}
// Right stick: a flick goes from the centre to the edge within 0.12 s (less at low sensitivity); one swing
// per flick, the next once the stick has come back towards the centre.
void stick_motion(Sample& s) {
    static double centred_at = 0;
    static bool fired = false;
    float r[2];
    stick(g_pad.g.sThumbRX, g_pad.g.sThumbRY, r);
    float m = std::hypot(r[0], r[1]);
    double now = seconds();
    if (m < 0.25f) centred_at = now;
    if (m < 0.5f) fired = false;
    if (m > 0.9f && !fired) {
        // Time allowed from centre to edge: 0.12 s at the default sensitivity, 0.08 s at 1, 0.2 s at 10.
        float window = std::clamp(0.12f * 4.2f / flick_threshold(), 0.05f, 0.2f);
        float took = std::max((float)(now - centred_at), 0.016f);
        if (took <= window) {
            fired = true;
            // As fast as the window allows = the threshold speed (2.5 g); faster flicks swing harder.
            set_swing(s, r[0], r[1], flick_threshold() * window / took);
        }
    }
}
// Triggers: how far each is pressed twists the remote that far (left trigger = left), 0 when both are released.
float trigger_roll() {
    auto t = [](BYTE v) { return v <= 20 ? 0.0f : (float)(v - 20) / 235.0f; };
    return (t(g_pad.g.bRightTrigger) - t(g_pad.g.bLeftTrigger)) * kQuarter;
}

// WL_AUTOPRESS="600:A,700:A" presses a button at the given time in TENTHS of a second (testing without a person).
uint32_t scripted() {
    static std::vector<std::pair<uint64_t, uint32_t>> script = [] {
        std::vector<std::pair<uint64_t, uint32_t>> v;
        const char* e = std::getenv("WL_AUTOPRESS");
        if (!e) return v;
        std::string s = e;
        for (size_t a = 0; a < s.size();) {
            size_t c = s.find(',', a), colon = s.find(':', a);
            std::string name = s.substr(colon + 1, (c == std::string::npos ? s.size() : c) - colon - 1);
            uint32_t b = name == "A" ? BTN_A : name == "B" ? BTN_B : name == "PLUS" ? BTN_PLUS : name == "MINUS" ? BTN_MINUS
                       : name == "HOME" ? BTN_HOME : name == "1" ? BTN_1 : name == "2" ? BTN_2 : name == "UP" ? BTN_UP
                       : name == "DOWN" ? BTN_DOWN : name == "LEFT" ? BTN_LEFT : name == "RIGHT" ? BTN_RIGHT : 0;
            v.push_back({std::stoull(s.substr(a, colon - a)), b});
            a = c == std::string::npos ? s.size() : c + 1;
        }
        return v;
    }();
    uint64_t f = timebase() * 10 / kTbHz;  // tenths of a second since start
    uint32_t b = 0;
    for (auto& [at, btn] : script)
        if (f >= at && f < at + 2) b |= btn;  // held for 0.2 s
    return b;
}

Sample poll() {
    Sample s;
    s.buttons = scripted();
    // Rumble follows the game only while it is being played: not without focus, nor with the menu open
    // (every early return below leaves `live` false, which switches it off).
    bool live = false;
    struct RumbleUpdate {
        bool& live;
        ~RumbleUpdate() { set_vibration(live && g_motor && config::get().rumble && g_pad.connected); }
    } rumble_update{live};
    HWND hwnd = (HWND)video::window();
    if (!hwnd || GetForegroundWindow() != hwnd) return s;  // only when the game window has focus
    pad_poll();
    {   // Start + Back together: open / close the in-game menu
        static bool combo_prev = false;
        bool combo = g_pad.connected && (g_pad.g.wButtons & XINPUT_GAMEPAD_START) && (g_pad.g.wButtons & XINPUT_GAMEPAD_BACK);
        if (combo && !combo_prev) menu::toggle();
        combo_prev = combo;
        if (combo) return s;  // neither Plus nor Minus reaches the game while opening the menu
    }
    {   // in-game menu open, or keys from it still held after closing: the game sees nothing
        bool any = false;
        static const std::vector<std::string> actions = config::actions();
        for (const auto& a : actions)
            if (_stricmp(a.c_str(), "Menu") != 0 && held(a.c_str())) { any = true; break; }
        for (int vk : config::keys("Menu")) any |= down(vk);
        if (menu::input_blocked(any)) return s;
    }
    live = true;
    static bool capture_prev = false, fullscreen_prev = false;
    bool cap = held("Capture"), fs = held("FullscreenToggle");
    if (cap && !capture_prev) video::request_capture();
    if (fs && !fullscreen_prev) video::toggle_fullscreen();
    capture_prev = cap;
    fullscreen_prev = fs;
    {   // WL_AUTOSWAP="1100,1300": scripted NextSkylander presses (tenths of a second; testing)
        static std::vector<uint64_t> swaps = [] {
            std::vector<uint64_t> v;
            if (const char* e = std::getenv("WL_AUTOSWAP"))
                for (const char* q = e; *q;) { v.push_back(std::strtoull(q, nullptr, 10)); while (*q && *q != ',') q++; if (*q) q++; }
            return v;
        }();
        uint64_t t = timebase() * 10 / kTbHz;
        for (auto& at : swaps)
            if (at && t >= at) { log("input", "scripted swap at %llu", (unsigned long long)t); portal::cycle(+1); at = 0; }
    }
    static bool record_prev = false;
    bool rec = held("RecordReplay");
    if (rec && !record_prev) { log("input", "RecordReplay key"); gx::record_request(); }
    record_prev = rec;
    static bool profile_prev = false;
    bool pr = held("Profile");
    if (pr && !profile_prev) hostprof_run(0, 10);
    profile_prev = pr;
    static bool next_prev = false, prev_prev = false;
    bool nx = held("NextSkylander"), pv = held("PreviousSkylander");
    if (nx && !next_prev) { log("input", "NextSkylander key"); portal::cycle(+1); }
    if (pv && !prev_prev) { log("input", "PreviousSkylander key"); portal::cycle(-1); }
    next_prev = nx;
    prev_prev = pv;
    for (auto& b : kButtons)
        if (held(b.action)) s.buttons |= b.button;
    s.roll = (held("TwistRight") ? kQuarter : 0.0f) - (held("TwistLeft") ? kQuarter : 0.0f);
    s.pitch = (held("TiltUp") ? kQuarter * 0.8f : 0.0f) - (held("TiltDown") ? kQuarter * 0.8f : 0.0f);
    s.shake_remote = held("Shake");
    s.shake_nunchuk = held("NunchukShake");
    s.jiggle = held("TwistBackAndForth");
    s.thrust = held("PushPull");
    const config::Config& cfg = config::get();
    if (cfg.mouse_motion) {
        mouse_motion(s, hwnd);
        if (!s.roll) s.roll = wheel_roll();  // twist keys win over the wheel
    } else {
        g_wheel = 0;
    }
    if (cfg.controller_motion && g_pad.connected) {
        stick_motion(s);
        if (float t = trigger_roll()) s.roll = t;  // analog: replaces the triggers' all-or-nothing twist
    }
    s.stick[0] = (held("StickRight") ? 1.0f : 0.0f) - (held("StickLeft") ? 1.0f : 0.0f);
    s.stick[1] = (held("StickUp") ? 1.0f : 0.0f) - (held("StickDown") ? 1.0f : 0.0f);
    if (s.stick[0] && s.stick[1]) { s.stick[0] *= 0.7071f; s.stick[1] *= 0.7071f; }
    if (g_pad.connected && pad_bound("StickUp", config::PadLStickUp)) {  // analog left stick (overrides the keys)
        float l[2];
        stick(g_pad.g.sThumbLX, g_pad.g.sThumbLY, l);
        if (l[0] || l[1]) { s.stick[0] = l[0]; s.stick[1] = l[1]; }
    }
    // Pointer: cursor position inside the picture (4:3, or 16:9 in widescreen) -> [-1, 1] (x right, y down).
    // The right stick moves it too; whichever of mouse and stick moved last is the pointer.
    static float pad_ptr[2] = {0, 0};
    static bool pad_ptr_active = false;
    static POINT last_mouse{-1, -1};
    static uint64_t last_tick = 0;
    POINT p;
    RECT rc;
    if (GetCursorPos(&p) && (p.x != last_mouse.x || p.y != last_mouse.y)) {
        if (last_mouse.x != -1) pad_ptr_active = false;
        last_mouse = p;
    }
    if (g_pad.connected) {
        float r[2];
        stick(g_pad.g.sThumbRX, g_pad.g.sThumbRY, r);
        uint64_t now = GetTickCount64();
        float dt = last_tick ? std::min(0.1f, (float)(now - last_tick) / 1000.0f) : 0.016f;
        last_tick = now;
        if (r[0] || r[1]) {
            pad_ptr_active = true;
            pad_ptr[0] = std::clamp(pad_ptr[0] + r[0] * 1.6f * dt, -1.0f, 1.0f);
            pad_ptr[1] = std::clamp(pad_ptr[1] - r[1] * 1.6f * dt, -1.0f, 1.0f);
        }
    }
    if (pad_ptr_active) {
        s.pointer[0] = pad_ptr[0];
        s.pointer[1] = pad_ptr[1];
        s.pointer_valid = true;
    } else if (GetCursorPos(&p) && ScreenToClient(hwnd, &p) && GetClientRect(hwnd, &rc)) {
        float aspect = config::get().widescreen ? 16.0f / 9.0f : 4.0f / 3.0f;
        float cw = (float)rc.right, ch = (float)rc.bottom, vw = cw, vh = cw / aspect;
        if (vh > ch) { vh = ch; vw = ch * aspect; }
        float x = ((float)p.x - (cw - vw) / 2) / vw * 2 - 1, y = ((float)p.y - (ch - vh) / 2) / vh * 2 - 1;
        if (x >= -1 && x <= 1 && y >= -1 && y <= 1) {
            s.pointer[0] = x;
            s.pointer[1] = y;
            s.pointer_valid = true;
        }
    }
    return s;
}

}  // namespace
}  // namespace rt::input

void rt::input::on_wheel(int delta) { g_wheel += delta; }
void rt::input::stop_rumble() { set_vibration(false); }

using namespace rt;

// s32 WPADProbe(s32 chan, u32* type): channel 0 has a Wii Remote + Nunchuk.
PPC_FUNC(hle_WPADProbe) {
    (void)base;
    uint32_t chan = ctx.r[3], type = ctx.r[4];
    static uint64_t calls = 0;
    if ((calls++ % 3000) == 0) log("input", "WPADProbe(%u) called %llu times", chan, (unsigned long long)calls);
    if (chan == 0) {
        if (type && mem::is_ram(type, 4)) w32(type, 1);  // WPAD_DEV_FREESTYLE (Nunchuk)
        ctx.r[3] = 0;                                     // WPAD_ERR_NONE
    } else {
        ctx.r[3] = (uint32_t)-1;  // WPAD_ERR_NO_CONTROLLER
    }
}

// s32 KPADRead(s32 chan, KPADStatus* buf, u32 max): one fresh sample per call.
PPC_FUNC(hle_KPADRead) {
    (void)base;
    uint32_t chan = ctx.r[3], buf = ctx.r[4], max = ctx.r[5];
    static uint64_t calls = 0;
    if ((calls++ % 3000) == 0) log("input", "KPADRead(%u, max %u) called %llu times", chan, max, (unsigned long long)calls);
    if (chan != 0 || !max || !mem::is_ram(buf, 0xF0)) { ctx.r[3] = 0; return; }
    input::Sample s = input::poll();
    std::memset(ptr(buf), 0, 0xF0);
    uint32_t held = s.buttons;
    w32(buf + 0x00, held);
    w32(buf + 0x04, held & ~input::g_prev);   // newly pressed
    w32(buf + 0x08, input::g_prev & ~held);   // released
    if (held & ~input::g_prev) log("input", "pressed %04X", held & ~input::g_prev);
    input::g_prev = held;
    // Motion: ease the remote towards the requested roll/pitch (~0.15 s), then derive the
    // accelerometer (gravity in the remote's frame; level = (0, -1, 0)) and the horizon.
    auto& m = input::g_motion;
    uint64_t now = timebase();
    float dt = m.last ? std::min(0.1f, (float)(now - m.last) / (float)kTbHz) : 1.0f / 60;
    m.last = now;
    float k = std::min(1.0f, dt / 0.15f);
    float roll_target = s.roll;
    if (s.jiggle) roll_target = 1.0f * std::sin(m.phase * 0.43f);  // ~3 Hz, +-57 degrees
    m.roll += (roll_target - m.roll) * (s.jiggle ? std::min(1.0f, dt / 0.03f) : k);
    m.pitch += (s.pitch - m.pitch) * k;
    float prev[3] = {m.acc[0], m.acc[1], m.acc[2]};
    float cr = std::cos(m.roll), sr = std::sin(m.roll), cp = std::cos(m.pitch), sp = std::sin(m.pitch);
    m.acc[0] = sr * cp;
    m.acc[1] = -cr * cp;
    m.acc[2] = sp;
    m.phase += dt * 2 * 3.14159265f * 7;  // ~7 Hz shakes
    if (s.shake_remote) {
        float a = 2.5f * std::sin(m.phase);
        m.acc[0] += 0.4f * a;
        m.acc[1] += a;
        m.acc[2] += 0.6f * a;
    }
    // Swing (mouse / right-stick flick): a fresh one starts at the beginning of its cycle; a flick during a
    // swing only extends it, so a flick seen over several frames, or a wiggle, keeps one smooth shake going.
    if (s.swing) {
        if (m.swing_t >= m.swing_end) m.swing_t = 0;
        m.swing_end = m.swing_t + input::kSwingTime;
        m.swing_dir[0] = s.swing_dir[0];
        m.swing_dir[1] = s.swing_dir[1];
        m.swing_amp = s.swing_amp;
    }
    if (m.swing_t < m.swing_end) {
        float a = m.swing_amp * std::sin(m.swing_t * 2 * 3.14159265f * 7);
        m.acc[0] += m.swing_dir[0] * a;          // sideways
        m.acc[1] += m.swing_dir[1] * a;          // up / down
        m.acc[2] += 0.3f * a;                    // and a little along the remote, as a real swing has
        m.swing_t += dt;
    }
    float dist = 1.0f;
    if (s.thrust) {  // forward/back along the pointing axis, ~3 Hz
        float a = 2.0f * std::sin(m.phase * 0.43f);
        m.acc[2] += a;
        dist = 1.0f - 0.25f * std::sin(m.phase * 0.43f - 1.5708f);
    }
    float nprev[3] = {m.nacc[0], m.nacc[1], m.nacc[2]};
    m.nacc[0] = 0;
    m.nacc[1] = -1;
    m.nacc[2] = 0;
    if (s.shake_nunchuk) {
        float a = 2.5f * std::sin(m.phase + 1.0f);
        m.nacc[0] += 0.4f * a;
        m.nacc[1] += a;
        m.nacc[2] += 0.6f * a;
    }
    auto len3 = [](const float* v) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); };
    float d[3] = {m.acc[0] - prev[0], m.acc[1] - prev[1], m.acc[2] - prev[2]};
    float nd[3] = {m.nacc[0] - nprev[0], m.nacc[1] - nprev[1], m.nacc[2] - nprev[2]};
    input::wf(buf + 0x0C, m.acc[0]);
    input::wf(buf + 0x10, m.acc[1]);
    input::wf(buf + 0x14, m.acc[2]);
    input::wf(buf + 0x18, len3(m.acc));      // acc_value
    input::wf(buf + 0x1C, len3(d));          // acc_speed
    float hprev[2] = {m.hori[0], m.hori[1]};
    m.hori[0] = cr;
    m.hori[1] = sr;
    if (s.pointer_valid) {
        input::wf(buf + 0x20, s.pointer[0]);
        input::wf(buf + 0x24, s.pointer[1]);
    }
    input::wf(buf + 0x34, m.hori[0]);         // horizon: (cos roll, sin roll)
    input::wf(buf + 0x38, m.hori[1]);
    input::wf(buf + 0x3C, m.hori[0] - hprev[0]);  // hori_vec
    input::wf(buf + 0x40, m.hori[1] - hprev[1]);
    input::wf(buf + 0x44, std::hypot(m.hori[0] - hprev[0], m.hori[1] - hprev[1]));  // hori_speed
    input::wf(buf + 0x54, cp);                // acc_vertical: (cos pitch, sin pitch)
    input::wf(buf + 0x58, sp);
    static float prev_dist = 1.0f;
    input::wf(buf + 0x48, dist);              // distance to the sensor bar (metres)
    input::wf(buf + 0x4C, dist - prev_dist);  // dist_vec
    input::wf(buf + 0x50, std::fabs(dist - prev_dist));  // dist_speed
    prev_dist = dist;
    w8(buf + 0x5C, 1);                        // dev_type: Nunchuk attached
    w8(buf + 0x5D, 0);                        // wpad_err: none
    w8(buf + 0x5E, s.pointer_valid ? 2 : 0);  // pointer valid (both sensor-bar points seen)
    w8(buf + 0x5F, 5);                        // data format: Nunchuk + acc + pointer
    input::wf(buf + 0x60, s.stick[0]);        // Nunchuk stick
    input::wf(buf + 0x64, s.stick[1]);
    input::wf(buf + 0x68, m.nacc[0]);         // Nunchuk acc
    input::wf(buf + 0x6C, m.nacc[1]);
    input::wf(buf + 0x70, m.nacc[2]);
    input::wf(buf + 0x74, len3(m.nacc));      // acc_value
    input::wf(buf + 0x78, len3(nd));          // acc_speed
    ctx.r[3] = 1;
}

// void WPADControlMotor(s32 chan, u32 command): 1 = rumble, 0 = stop. Channel 0 drives the controller's
// vibration (input::poll applies it). The SDK version would do nothing: no Wii Remote is connected at that level.
PPC_FUNC(hle_WPADControlMotor) {
    (void)base;
    uint32_t chan = ctx.r[3], cmd = ctx.r[4];
    if (chan != 0) return;
    bool on = cmd == 1;
    static const bool trace = std::getenv("WL_RUMBLE_LOG") != nullptr;  // testing without a controller
    if (trace && on != input::g_motor) log("input", "rumble %s", on ? "on" : "off");
    input::g_motor = on;
}

// Controllers never connect over Bluetooth here, so tell the game channel 0 did:
// capture the callbacks it registers and report "connected" / "Nunchuk attached".
PPC_FUNC(hle_KPADSetConnectCallback) {
    uint32_t chan = ctx.r[3], cb = ctx.r[4];
    rt::game::g_imp.KPADSetConnectCallback(ctx, base);
    if (chan == 0 && cb) {
        queue_guest_call(cb, 0, 0, 1000);  // (chan 0, WPAD_ERR_NONE): connected, ~1 s after start-up
        log("input", "Wii Remote 1 reported connected (keyboard & mouse)");
    }
}

PPC_FUNC(hle_WPADSetExtensionCallback) {
    uint32_t chan = ctx.r[3], cb = ctx.r[4];
    rt::game::g_imp.WPADSetExtensionCallback(ctx, base);
    if (chan == 0 && cb) queue_guest_call(cb, 0, 1, 1200);  // (chan 0, WPAD_DEV_FREESTYLE): Nunchuk attached
}
