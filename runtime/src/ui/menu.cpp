// SPDX-License-Identifier: GPL-2.0-or-later
// In-game menu: a Dear ImGui overlay drawn over the game picture, opened with the Menu key (F2).
//
// Threads: window messages arrive on the window thread, the menu is drawn on the thread that presents
// (render thread, or the graphics / game thread when those are turned off). Every ImGui call runs
// under g_mu. Portal changes go through rt::portal, which hands them to the game thread; settings are
// written to rt::config (read live by the renderer and audio) and saved to winlanders.ini.
//
// Look: game-styled. Most of it is drawn by hand on ImGui draw lists (cards, element symbols,
// switches, selectors) with ImGui providing layout, input and text.
//
// Dev: WL_MENU=portal|video|sound|controls|system opens the menu at start on that page (with
// `--replay` and WL_SHOT the screenshot then includes the menu).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "ui/menu.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"
#include "backends/imgui_impl_dx11.h"
#include "backends/imgui_impl_win32.h"

#include "config.h"
#include "game.h"
#include "input.h"
#include "launcher.h"
#include "portal.h"
#include "rt.h"
#include "version.h"
#include "video/video.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace rt::menu {
namespace {

std::atomic<bool> g_open{false};
std::atomic<bool> g_hold_input{false};  // after closing: ignore game keys until they are released
HANDLE g_resume = CreateEventW(nullptr, FALSE, FALSE, nullptr);
std::recursive_mutex g_mu;  // ImGui context and everything below (recursive: menu buttons call toggle())
bool g_ctx_ready = false, g_dx_ready = false;
HWND g_hwnd = nullptr;
float g_scale = 0;  // UI scale (1 at 720p)
ImGuiStyle g_base_style;
ImFont* g_font = nullptr;   // Segoe UI
ImFont* g_bold = nullptr;   // Segoe UI Bold
ImFont* g_black = nullptr;  // Segoe UI Black (titles)

enum Page { PAGE_PORTAL, PAGE_VIDEO, PAGE_SOUND, PAGE_CONTROLS, PAGE_SYSTEM, PAGE_COUNT };
int g_page = PAGE_PORTAL;

// Settings changed since the last save (saved at most twice a second, and when the menu closes).
std::atomic<bool> g_dirty{false};
uint64_t g_last_save = 0;

// Key rebinding: the next key or mouse button pressed is bound to this action.
std::string g_capture_action;
bool g_capture_add = false;  // add to the existing keys instead of replacing them
uint64_t g_capture_until = 0;

// Portal page state
char g_team_name[48] = {};
std::string g_team_menu;  // team whose options popup is open
bool g_confirm_quit = false;

// ---------------------------------------------------------------- palette
namespace pal {
const ImVec4 gold(1.00f, 0.76f, 0.20f, 1), gold_dim(0.78f, 0.56f, 0.12f, 1);
const ImVec4 panel_top(0.10f, 0.13f, 0.28f, 0.97f), panel_bottom(0.05f, 0.06f, 0.15f, 0.97f);
const ImVec4 card(0.13f, 0.16f, 0.30f, 1), card_hi(0.18f, 0.22f, 0.40f, 1);
const ImVec4 text(0.97f, 0.95f, 0.90f, 1), text_dim(0.66f, 0.70f, 0.82f, 1), text_faint(0.46f, 0.50f, 0.64f, 1);
const ImVec4 green(0.40f, 0.92f, 0.52f, 1), red(0.92f, 0.30f, 0.28f, 1);
}  // namespace pal

ImU32 col(ImVec4 c, float a = -1) { return ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, a < 0 ? c.w : a)); }
ImVec4 shade(ImVec4 c, float k) { return ImVec4(std::min(1.0f, c.x * k), std::min(1.0f, c.y * k), std::min(1.0f, c.z * k), c.w); }
ImVec4 mix(ImVec4 a, ImVec4 b, float t) { return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t); }
float S(float v) { return v * g_scale; }  // design units (720p) -> pixels

ImVec4 element_colour(const std::string& e) {
    if (e == "Air") return ImVec4(0.40f, 0.80f, 1.00f, 1);
    if (e == "Earth") return ImVec4(0.80f, 0.56f, 0.28f, 1);
    if (e == "Fire") return ImVec4(1.00f, 0.42f, 0.16f, 1);
    if (e == "Water") return ImVec4(0.22f, 0.56f, 1.00f, 1);
    if (e == "Magic") return ImVec4(0.76f, 0.40f, 1.00f, 1);
    if (e == "Tech") return ImVec4(1.00f, 0.72f, 0.12f, 1);
    if (e == "Life") return ImVec4(0.36f, 0.86f, 0.30f, 1);
    if (e == "Undead") return ImVec4(0.70f, 0.70f, 0.82f, 1);
    return pal::gold;
}

// ---------------------------------------------------------------- drawing helpers
// Rounded rectangle with a vertical gradient.
void gradient_rect(ImDrawList* dl, ImVec2 a, ImVec2 b, ImVec4 top, ImVec4 bottom, float rounding) {
    int v0 = dl->VtxBuffer.Size;
    dl->AddRectFilled(a, b, IM_COL32_WHITE, rounding);
    ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, v0, dl->VtxBuffer.Size, a, ImVec2(a.x, b.y), col(top), col(bottom));
    // KeepAlpha keeps the white's alpha: apply the colours' alpha by scaling the vertices
    float alpha = top.w;
    if (alpha < 1)
        for (int i = v0; i < dl->VtxBuffer.Size; i++) {
            ImU32& c = dl->VtxBuffer[i].col;
            c = (c & 0x00FFFFFF) | ((ImU32)(alpha * 255) << 24);
        }
}

void glow(ImDrawList* dl, ImVec2 a, ImVec2 b, ImVec4 c, float rounding, float strength) {
    for (int i = 4; i >= 1; i--) {
        float g = S(2.5f) * i;
        dl->AddRect(ImVec2(a.x - g, a.y - g), ImVec2(b.x + g, b.y + g), col(c, strength * 0.16f / i), rounding + g, 0, S(2.5f));
    }
}

// Bahnschrift is one variable font and ImGui only loads its regular weight: bold and title text get
// weight from extra passes drawn a pixel apart, titles also a little letter spacing.
bool g_bahn = false;
float g_size_k = 1.0f;  // Bahnschrift reads smaller than Segoe UI at the same pixel size
int passes(ImFont* f) { return !g_bahn ? 1 : f == g_black ? 3 : f == g_bold ? 2 : 1; }
float pass_step() { return std::max(1.0f, std::round(S(0.7f))); }
float tracking(ImFont* f, float px) { return g_bahn && f == g_black ? px * 0.05f : 0.0f; }

void text_at(ImDrawList* dl, ImFont* f, float size, ImVec2 p, ImVec4 c, const char* t) {
    float px = S(size) * g_size_k, track = tracking(f, px), step = pass_step();
    ImU32 cc = col(c);
    p.x = std::round(p.x);
    p.y = std::round(p.y);
    for (int k = 0; k < passes(f); k++) {
        if (track == 0) {
            dl->AddText(f, px, ImVec2(p.x + k * step, p.y), cc, t);
            continue;
        }
        float x = p.x + k * step;
        for (const char* q = t; *q; q++) {  // ASCII titles: glyph by glyph with extra spacing
            char one[2] = {*q, 0};
            dl->AddText(f, px, ImVec2(x, p.y), cc, one);
            x += f->CalcTextSizeA(px, FLT_MAX, 0, one).x + track;
        }
    }
}
ImVec2 text_size(ImFont* f, float size, const char* t) {
    float px = S(size) * g_size_k;
    ImVec2 sz = f->CalcTextSizeA(px, FLT_MAX, 0, t);
    size_t n = std::strlen(t);
    sz.x += (passes(f) - 1) * pass_step() + (n > 1 ? (n - 1) * tracking(f, px) : 0);
    return sz;
}

// Element symbols, drawn in a circle of radius r around c.
void element_symbol(ImDrawList* dl, ImVec2 c, float r, const std::string& e, ImU32 fg) {
    const float pi = 3.14159265f;
    if (e == "Fire" || e == "Water") {  // flame / drop: round bottom, point on top
        float rb = r * 0.55f;
        ImVec2 base(c.x, c.y + r * 0.22f);
        dl->PathArcTo(base, rb, 0, pi, 20);
        if (e == "Fire") {
            dl->PathBezierCubicCurveTo(ImVec2(c.x - rb * 1.1f, c.y - r * 0.35f), ImVec2(c.x - r * 0.05f, c.y - r * 0.5f),
                                       ImVec2(c.x + r * 0.1f, c.y - r * 0.92f));
            dl->PathBezierCubicCurveTo(ImVec2(c.x + r * 0.35f, c.y - r * 0.45f), ImVec2(c.x + rb * 1.15f, c.y - r * 0.2f),
                                       ImVec2(base.x + rb, base.y));
        } else {
            dl->PathLineTo(ImVec2(c.x, c.y - r * 0.85f));
            dl->PathLineTo(ImVec2(base.x + rb, base.y));
        }
        dl->PathFillConvex(fg);
        if (e == "Fire") dl->AddCircleFilled(ImVec2(c.x, c.y + r * 0.3f), rb * 0.45f, IM_COL32(0, 0, 0, 90));
        else dl->AddCircleFilled(ImVec2(c.x - rb * 0.35f, c.y + r * 0.15f), rb * 0.22f, IM_COL32(255, 255, 255, 150));
    } else if (e == "Air") {  // spiral
        ImVec2 pts[48];
        for (int i = 0; i < 48; i++) {
            float t = i / 47.0f, a = t * 2.6f * pi, rr = r * (0.12f + 0.72f * t);
            pts[i] = ImVec2(c.x + std::cos(a) * rr, c.y + std::sin(a) * rr);
        }
        dl->AddPolyline(pts, 48, fg, 0, r * 0.2f);
    } else if (e == "Earth") {  // mountains
        dl->AddTriangleFilled(ImVec2(c.x - r * 0.85f, c.y + r * 0.6f), ImVec2(c.x - r * 0.15f, c.y - r * 0.7f), ImVec2(c.x + r * 0.55f, c.y + r * 0.6f), fg);
        dl->AddTriangleFilled(ImVec2(c.x, c.y + r * 0.6f), ImVec2(c.x + r * 0.45f, c.y - r * 0.2f), ImVec2(c.x + r * 0.9f, c.y + r * 0.6f), fg);
        dl->AddTriangleFilled(ImVec2(c.x - r * 0.37f, c.y - r * 0.3f), ImVec2(c.x - r * 0.15f, c.y - r * 0.7f), ImVec2(c.x + r * 0.07f, c.y - r * 0.3f),
                              IM_COL32(255, 255, 255, 170));
    } else if (e == "Life") {  // leaf
        ImVec2 a(c.x - r * 0.6f, c.y + r * 0.6f), b(c.x + r * 0.65f, c.y - r * 0.65f);
        dl->PathLineTo(a);
        dl->PathBezierCubicCurveTo(ImVec2(c.x - r * 0.9f, c.y - r * 0.4f), ImVec2(c.x - r * 0.1f, c.y - r * 0.8f), b);
        dl->PathBezierCubicCurveTo(ImVec2(c.x + r * 0.8f, c.y + r * 0.1f), ImVec2(c.x + r * 0.3f, c.y + r * 0.9f), a);
        dl->PathFillConcave(fg);
        dl->AddLine(a, ImVec2(c.x + r * 0.3f, c.y - r * 0.3f), IM_COL32(0, 0, 0, 90), r * 0.1f);
    } else if (e == "Undead") {  // skull
        dl->AddCircleFilled(ImVec2(c.x, c.y - r * 0.12f), r * 0.62f, fg);
        dl->AddRectFilled(ImVec2(c.x - r * 0.36f, c.y + r * 0.2f), ImVec2(c.x + r * 0.36f, c.y + r * 0.72f), fg, r * 0.12f);
        dl->AddCircleFilled(ImVec2(c.x - r * 0.25f, c.y - r * 0.1f), r * 0.16f, IM_COL32(10, 10, 25, 230));
        dl->AddCircleFilled(ImVec2(c.x + r * 0.25f, c.y - r * 0.1f), r * 0.16f, IM_COL32(10, 10, 25, 230));
        for (int i = -1; i <= 1; i += 2)
            dl->AddLine(ImVec2(c.x + i * r * 0.12f, c.y + r * 0.42f), ImVec2(c.x + i * r * 0.12f, c.y + r * 0.72f), IM_COL32(10, 10, 25, 200), r * 0.07f);
    } else if (e == "Magic") {  // star
        ImVec2 p[10];
        for (int i = 0; i < 10; i++) {
            float a = -pi / 2 + i * pi / 5, rr = (i & 1) ? r * 0.36f : r * 0.85f;
            p[i] = ImVec2(c.x + std::cos(a) * rr, c.y + std::sin(a) * rr);
        }
        dl->AddConcavePolyFilled(p, 10, fg);
    } else if (e == "Tech") {  // gear
        for (int i = 0; i < 8; i++) {
            float a = i * pi / 4, ca = std::cos(a), sa = std::sin(a), w = r * 0.17f, r0 = r * 0.45f, r1 = r * 0.86f;
            ImVec2 q[4] = {ImVec2(c.x + ca * r0 - sa * w, c.y + sa * r0 + ca * w), ImVec2(c.x + ca * r1 - sa * w, c.y + sa * r1 + ca * w),
                           ImVec2(c.x + ca * r1 + sa * w, c.y + sa * r1 - ca * w), ImVec2(c.x + ca * r0 + sa * w, c.y + sa * r0 - ca * w)};
            dl->AddQuadFilled(q[0], q[1], q[2], q[3], fg);
        }
        dl->AddCircleFilled(c, r * 0.62f, fg);
        dl->AddCircleFilled(c, r * 0.26f, IM_COL32(10, 10, 25, 230));
    } else {
        dl->AddCircleFilled(c, r * 0.5f, fg);
    }
}

// Round badge with an element symbol.
void element_badge(ImDrawList* dl, ImVec2 c, float r, const std::string& e, bool lit) {
    ImVec4 ec = element_colour(e);
    dl->AddCircleFilled(c, r, col(lit ? shade(ec, 0.35f) : ImVec4(0.08f, 0.09f, 0.18f, 1)));
    dl->AddCircle(c, r, col(lit ? ec : shade(ec, 0.55f)), 0, S(2));
    element_symbol(dl, c, r * 0.68f, e, col(lit ? ImVec4(1, 1, 1, 1) : shade(ec, 0.8f)));
}

// A large rounded button with a gradient; returns true when clicked.
bool fancy_button(const char* id, const char* label, ImVec2 size, ImVec4 base, bool enabled = true, float text_size_ = 17) {
    ImGui::PushID(id);
    ImVec2 p = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::InvisibleButton("##b", size) && enabled;
    bool hov = enabled && ImGui::IsItemHovered(), act = enabled && ImGui::IsItemActive();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec4 c = enabled ? base : ImVec4(0.25f, 0.27f, 0.36f, 1);
    float k = act ? 0.85f : hov ? 1.18f : 1.0f;
    ImVec2 b(p.x + size.x, p.y + size.y);
    gradient_rect(dl, p, b, shade(c, 1.15f * k), shade(c, 0.72f * k), S(10));
    dl->AddRect(p, b, col(shade(c, 1.4f), 0.6f), S(10), 0, S(1.5f));
    ImVec2 ts = text_size(g_bold, text_size_, label);
    ImVec4 tc = enabled ? (base.x + base.y + base.z > 2.0f ? ImVec4(0.12f, 0.08f, 0.02f, 1) : pal::text) : pal::text_faint;
    text_at(dl, g_bold, text_size_, ImVec2(p.x + (size.x - ts.x) / 2, p.y + (size.y - ts.y) / 2), tc, label);
    ImGui::PopID();
    return clicked;
}

// Small square icon button (play, up, down, remove, ...).
enum Icon { ICON_PLAY, ICON_UP, ICON_DOWN, ICON_X, ICON_PLUS, ICON_RESET };
bool icon_button(const char* id, Icon icon, float sz, bool enabled = true, const char* tip = nullptr) {
    ImGui::PushID(id);
    ImVec2 p = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::InvisibleButton("##i", ImVec2(sz, sz)) && enabled;
    bool hov = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec4 base = pal::card_hi;
    if (hov && enabled) base = icon == ICON_X ? ImVec4(0.70f, 0.20f, 0.22f, 1) : icon == ICON_PLAY ? ImVec4(0.22f, 0.62f, 0.34f, 1) : shade(pal::card_hi, 1.5f);
    if (!enabled) base = ImVec4(0.12f, 0.14f, 0.24f, 1);
    ImVec2 b(p.x + sz, p.y + sz);
    gradient_rect(dl, p, b, shade(base, 1.15f), shade(base, 0.8f), S(7));
    ImU32 fg = col(enabled ? (icon == ICON_PLAY && !hov ? pal::green : pal::text) : ImVec4(0.32f, 0.35f, 0.48f, 1));
    ImVec2 c(p.x + sz / 2, p.y + sz / 2);
    float r = sz * 0.22f;
    switch (icon) {
    case ICON_PLAY: dl->AddTriangleFilled(ImVec2(c.x - r * 0.8f, c.y - r), ImVec2(c.x - r * 0.8f, c.y + r), ImVec2(c.x + r * 1.1f, c.y), fg); break;
    case ICON_UP: dl->AddTriangleFilled(ImVec2(c.x - r, c.y + r * 0.55f), ImVec2(c.x + r, c.y + r * 0.55f), ImVec2(c.x, c.y - r * 0.7f), fg); break;
    case ICON_DOWN: dl->AddTriangleFilled(ImVec2(c.x - r, c.y - r * 0.55f), ImVec2(c.x + r, c.y - r * 0.55f), ImVec2(c.x, c.y + r * 0.7f), fg); break;
    case ICON_X:
        dl->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), fg, S(2.5f));
        dl->AddLine(ImVec2(c.x - r, c.y + r), ImVec2(c.x + r, c.y - r), fg, S(2.5f));
        break;
    case ICON_PLUS:
        dl->AddLine(ImVec2(c.x - r, c.y), ImVec2(c.x + r, c.y), fg, S(2.5f));
        dl->AddLine(ImVec2(c.x, c.y - r), ImVec2(c.x, c.y + r), fg, S(2.5f));
        break;
    case ICON_RESET: {  // circular arrow
        float a0 = -2.4f, a1 = 2.1f;
        dl->PathArcTo(c, r * 1.05f, a0, a1, 16);
        dl->PathStroke(fg, 0, S(2.3f));
        ImVec2 e(c.x + std::cos(a0) * r * 1.05f, c.y + std::sin(a0) * r * 1.05f);
        dl->AddTriangleFilled(ImVec2(e.x - r * 0.55f, e.y - r * 0.15f), ImVec2(e.x + r * 0.45f, e.y - r * 0.55f), ImVec2(e.x + r * 0.2f, e.y + r * 0.5f), fg);
        break;
    }
    }
    if (tip && hov) ImGui::SetTooltip("%s", tip);
    ImGui::PopID();
    return clicked;
}

void heading(const char* t, ImVec4 c = pal::gold) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImVec2 ts = text_size(g_black, 20, t);
    text_at(dl, g_black, 20, p, c, t);
    float x = p.x + ts.x + S(12), y = p.y + ts.y * 0.55f, w = ImGui::GetContentRegionAvail().x;
    if (p.x + w > x) dl->AddRectFilledMultiColor(ImVec2(x, y), ImVec2(p.x + w, y + S(2)), col(c, 0.7f), col(c, 0), col(c, 0), col(c, 0.7f));
    ImGui::Dummy(ImVec2(w, ts.y + S(6)));
}

void small_text(const char* t, ImVec4 c = pal::text_dim, float size = 14) {
    ImGui::PushFont(g_font, size);
    ImGui::PushStyleColor(ImGuiCol_Text, c);
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(t);
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

void ensure_context(HWND hwnd) {
    if (g_ctx_ready) return;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // nothing to remember between runs
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_NoMouseCursorChange;
    wchar_t windir[MAX_PATH];
    GetWindowsDirectoryW(windir, MAX_PATH);
    auto load = [&](const char* file) -> ImFont* {
        char path[MAX_PATH * 2];
        std::snprintf(path, sizeof path, "%ls\\Fonts\\%s", windir, file);
        if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) return nullptr;
        return io.Fonts->AddFontFromFileTTF(path, 18.0f);
    };
    // Bahnschrift (Windows 10/11); three separate font objects of the same file so text_at can tell
    // regular, bold and title text apart. Segoe UI if it is missing.
    g_font = load("bahnschrift.ttf");
    if (g_font) {
        g_bahn = true;
        g_size_k = 1.08f;
        g_bold = load("bahnschrift.ttf");
        g_black = load("bahnschrift.ttf");
    } else {
        g_font = load("segoeui.ttf");
        if (!g_font) g_font = io.Fonts->AddFontDefault();
        g_bold = load("segoeuib.ttf");
        if (!g_bold) g_bold = g_font;
        g_black = load("seguibl.ttf");
        if (!g_black) g_black = g_bold;
    }
    io.FontDefault = g_font;
    ImGui::StyleColorsDark();
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 18;
    st.FrameRounding = 8;
    st.GrabRounding = 8;
    st.ChildRounding = 12;
    st.PopupRounding = 12;
    st.ScrollbarRounding = 8;
    st.ScrollbarSize = 10;
    st.WindowPadding = ImVec2(22, 18);
    st.FramePadding = ImVec2(12, 7);
    st.ItemSpacing = ImVec2(10, 10);
    st.WindowBorderSize = 0;
    st.PopupBorderSize = 1.5f;
    st.FontSizeBase = g_bahn ? 18.5f : 17.0f;
    ImVec4* c = st.Colors;
    c[ImGuiCol_Text] = pal::text;
    c[ImGuiCol_TextDisabled] = pal::text_faint;
    c[ImGuiCol_WindowBg] = ImVec4(0, 0, 0, 0);  // the panel is drawn by hand
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = ImVec4(0.08f, 0.10f, 0.22f, 0.98f);
    c[ImGuiCol_Border] = pal::gold_dim;
    c[ImGuiCol_FrameBg] = ImVec4(0.06f, 0.07f, 0.16f, 1);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.10f, 0.12f, 0.26f, 1);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.12f, 0.15f, 0.32f, 1);
    c[ImGuiCol_SliderGrab] = pal::gold;
    c[ImGuiCol_SliderGrabActive] = ImVec4(1, 0.88f, 0.5f, 1);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0.15f);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(0.30f, 0.34f, 0.55f, 1);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.40f, 0.45f, 0.70f, 1);
    c[ImGuiCol_ScrollbarGrabActive] = pal::gold_dim;
    c[ImGuiCol_Button] = pal::card_hi;
    c[ImGuiCol_ButtonHovered] = shade(pal::card_hi, 1.3f);
    c[ImGuiCol_ButtonActive] = pal::gold_dim;
    c[ImGuiCol_NavCursor] = pal::gold;
    c[ImGuiCol_TextSelectedBg] = ImVec4(1, 0.76f, 0.2f, 0.35f);
    g_base_style = st;
    ImGui_ImplWin32_Init(hwnd);
    g_hwnd = hwnd;
    g_ctx_ready = true;
}

void mark_dirty() { g_dirty = true; }
void save_if_due(bool force) {
    if (!g_dirty) return;
    uint64_t now = GetTickCount64();
    if (!force && now - g_last_save < 500) return;
    g_dirty = false;
    g_last_save = now;
    config::save();
}

// ---------------------------------------------------------------- Portal
bool same(const std::string& a, const std::string& b) { return _stricmp(a.c_str(), b.c_str()) == 0; }
bool contains(const std::vector<std::string>& v, const std::string& s) {
    return std::find_if(v.begin(), v.end(), [&](const std::string& x) { return same(x, s); }) != v.end();
}

// A Skylander card in the collection (or, with `item`, a magic item / Adventure Pack: lit while it is on
// the portal). Returns true when clicked.
bool figure_card(const portal::Figure& f, ImVec2 size, bool in_team, bool on_portal, bool item = false) {
    ImGui::PushID(f.name.c_str());
    ImVec2 p = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::InvisibleButton("##card", size);
    bool hov = ImGui::IsItemHovered(), act = ImGui::IsItemActive();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec4 ec = element_colour(f.element);
    ImVec2 b(p.x + size.x, p.y + size.y);
    float rnd = S(12);
    if (on_portal) glow(dl, p, b, pal::gold, rnd, 0.75f + 0.25f * std::sin((float)ImGui::GetTime() * 4));
    ImVec4 top = in_team ? shade(ec, 0.95f) : mix(pal::card, ec, 0.12f);
    ImVec4 bottom = in_team ? shade(ec, 0.42f) : mix(pal::panel_bottom, ec, 0.06f);
    if (hov) { top = shade(top, 1.22f); bottom = shade(bottom, 1.22f); }
    if (act) { top = shade(top, 0.85f); bottom = shade(bottom, 0.85f); }
    gradient_rect(dl, p, b, top, bottom, rnd);
    dl->AddRect(p, b, on_portal ? col(pal::gold) : in_team ? col(shade(ec, 1.35f), 0.9f) : col(ec, hov ? 0.55f : 0.22f), rnd, 0,
                on_portal ? S(3) : S(1.5f));
    float r = size.y * 0.30f;
    element_badge(dl, ImVec2(p.x + S(10) + r, p.y + size.y / 2), r, f.element, in_team);
    float tx = p.x + S(18) + 2 * r;
    std::string name = f.name;
    float maxw = b.x - tx - S(8), fs = 16;
    while (fs > 11 && text_size(g_bold, fs, name.c_str()).x > maxw) fs -= 0.5f;
    if (text_size(g_bold, fs, name.c_str()).x > maxw) {  // still too long at the smallest size: shorten with "..."
        while (name.size() > 4 && text_size(g_bold, fs, (name + "...").c_str()).x > maxw) name.pop_back();
        while (!name.empty() && name.back() == ' ') name.pop_back();
        name += "...";
    }
    ImVec2 ns = text_size(g_bold, fs, name.c_str());
    const char* sub = on_portal ? "ON THE PORTAL" : in_team && !item ? "IN YOUR TEAM" : "";
    float y = p.y + (size.y - ns.y - (sub[0] ? S(15) : 0)) / 2;
    text_at(dl, g_bold, fs, ImVec2(tx, y), in_team ? pal::text : pal::text_dim, name.c_str());
    if (sub[0])
        text_at(dl, g_bold, 11.5f, ImVec2(tx, y + ns.y), on_portal ? pal::gold : in_team ? ImVec4(1, 1, 1, 0.8f) : pal::text_faint, sub);
    if (hov && item)
        ImGui::SetTooltip("%s  -  %s\n%s", f.name.c_str(), f.group.c_str(),
                          on_portal ? "Click to take it off the portal." : "Click to put it on the portal, next to your Skylander (it replaces the item there).");
    else if (hov)
        ImGui::SetTooltip("%s  -  %s\n%s\n%s", f.name.c_str(), f.element.c_str(),
                          f.saved ? "Saved progress: level, gold and upgrades are kept." : "New figure: starts at level 1.",
                          in_team ? "Click to take out of your team." : "Click to add to your team.");
    ImGui::PopID();
    return clicked;
}

void page_portal() {
    auto figs = portal::figures();
    auto team = portal::roster();
    std::string on = portal::on_portal();
    bool busy = portal::swap_pending();
    auto fig_of = [&](const std::string& n) -> const portal::Figure* {
        for (auto& f : figs) if (same(f.name, n)) return &f;
        return nullptr;
    };
    ImGuiStyle& st = ImGui::GetStyle();
    float avail = ImGui::GetContentRegionAvail().x;
    float left_w = std::floor(avail * 0.60f);

    // ---- collection
    ImGui::BeginChild("collection", ImVec2(left_w, 0), ImGuiChildFlags_None);
    heading("COLLECTION");
    const int per_row = 4;
    float cw = (ImGui::GetContentRegionAvail().x - st.ItemSpacing.x * (per_row - 1) - S(4)) / per_row;
    float ch = S(58);
    std::string group;
    int n_in_row = 0;
    for (auto& f : figs) {
        if (f.group != group) {
            group = f.group;
            ImGui::Dummy(ImVec2(0, S(2)));
            ImDrawList* dl = ImGui::GetWindowDrawList();
            ImVec2 p = ImGui::GetCursorScreenPos();
            // element groups get their symbol; LightCore / Series 2 / Specials a gold dot
            bool element = group == "Air" || group == "Earth" || group == "Fire" || group == "Water" ||
                           group == "Magic" || group == "Tech" || group == "Life" || group == "Undead";
            ImVec4 gc = element ? element_colour(group) : pal::gold;
            float r = S(9);
            if (element) element_symbol(dl, ImVec2(p.x + r, p.y + S(10)), r, group, col(gc));
            else dl->AddCircleFilled(ImVec2(p.x + r, p.y + S(10)), r * 0.45f, col(gc));
            std::string up = group;
            for (auto& ch_ : up) ch_ = (char)std::toupper((unsigned char)ch_);
            text_at(dl, g_black, 15, ImVec2(p.x + 2 * r + S(8), p.y), gc, up.c_str());
            ImGui::Dummy(ImVec2(0, S(22)));
            n_in_row = 0;
        }
        if (n_in_row == per_row) n_in_row = 0;
        else if (n_in_row > 0) ImGui::SameLine();
        bool in = contains(team, f.name), is_on = same(on, f.name);
        if (figure_card(f, ImVec2(cw, ch), in, is_on)) {
            std::vector<std::string> r = team;
            if (in) std::erase_if(r, [&](const std::string& x) { return same(x, f.name); });
            else r.push_back(f.name);
            portal::set_roster(r);
            team = portal::roster();
        }
        n_in_row++;
    }
    // ---- magic items and Adventure Packs: on / off the portal, next to the Skylander
    ImGui::Dummy(ImVec2(0, S(10)));
    heading("MAGIC ITEMS & ADVENTURE PACKS");
    small_text("One at a time next to your Skylander: click to put one on (it replaces the last) or take it off. Place an Adventure Pack to unlock its level.", pal::text_dim, 13);
    group.clear();
    n_in_row = 0;
    for (auto& it : portal::items()) {
        if (it.group != group) {
            group = it.group;
            ImGui::Dummy(ImVec2(0, S(2)));
            std::string up = group;
            for (auto& ch_ : up) ch_ = (char)std::toupper((unsigned char)ch_);
            ImVec2 p = ImGui::GetCursorScreenPos();
            text_at(ImGui::GetWindowDrawList(), g_black, 15, ImVec2(p.x + S(4), p.y), pal::gold, up.c_str());
            ImGui::Dummy(ImVec2(0, S(22)));
            n_in_row = 0;
        }
        if (n_in_row == per_row) n_in_row = 0;
        else if (n_in_row > 0) ImGui::SameLine();
        portal::Figure card{it.name, it.group, "", true};
        if (figure_card(card, ImVec2(cw, ch), it.on, it.on, true)) portal::set_item(it.name, !it.on);
        n_in_row++;
    }
    ImGui::Dummy(ImVec2(0, S(8)));
    ImGui::EndChild();

    ImGui::SameLine(0, S(22));

    // ---- team + saved teams
    ImGui::BeginChild("team", ImVec2(0, 0), ImGuiChildFlags_None);
    heading("YOUR TEAM");
    if (team.empty()) small_text("Pick Skylanders from the collection to build your team.");
    int move_from = -1, move_to = -1, remove = -1;
    std::string play;
    float row_h = S(50), ib = S(30);
    for (int i = 0; i < (int)team.size(); i++) {
        const portal::Figure* f = fig_of(team[i]);
        std::string el = f ? f->element : "";
        bool is_on = same(on, team[i]);
        ImGui::PushID(i);
        ImVec2 p = ImGui::GetCursorScreenPos();
        float w = ImGui::GetContentRegionAvail().x;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 b(p.x + w, p.y + row_h);
        ImVec4 ec = element_colour(el);
        if (is_on) glow(dl, p, b, pal::gold, S(10), 0.8f);
        gradient_rect(dl, p, b, mix(pal::card_hi, ec, is_on ? 0.35f : 0.18f), mix(pal::card, ec, 0.08f), S(10));
        dl->AddRectFilled(p, ImVec2(p.x + S(5), b.y), col(ec), S(10), ImDrawFlags_RoundCornersLeft);
        if (is_on) dl->AddRect(p, b, col(pal::gold), S(10), 0, S(2));
        float r = S(15);
        element_badge(dl, ImVec2(p.x + S(16) + r, p.y + row_h / 2), r, el, true);
        float tx = p.x + S(24) + 2 * r;
        ImVec2 ns = text_size(g_bold, 16, team[i].c_str());
        bool sub = is_on || (f && !f->saved);
        float ty = p.y + (row_h - ns.y - (sub ? S(14) : 0)) / 2;
        text_at(dl, g_bold, 16, ImVec2(tx, ty), pal::text, team[i].c_str());
        if (is_on) text_at(dl, g_bold, 11.5f, ImVec2(tx, ty + ns.y), pal::gold, busy ? "ARRIVING..." : "ON THE PORTAL");
        else if (f && !f->saved) text_at(dl, g_bold, 11.5f, ImVec2(tx, ty + ns.y), pal::text_faint, "NEW");
        // buttons, right-aligned
        float bx = b.x - S(8) - 4 * ib - 3 * S(6);
        ImGui::SetCursorScreenPos(ImVec2(bx, p.y + (row_h - ib) / 2));
        if (icon_button("play", ICON_PLAY, ib, !is_on, "Put on the portal now")) play = team[i];
        ImGui::SameLine(0, S(6));
        if (icon_button("up", ICON_UP, ib, i > 0, "Move up")) { move_from = i; move_to = i - 1; }
        ImGui::SameLine(0, S(6));
        if (icon_button("down", ICON_DOWN, ib, i + 1 < (int)team.size(), "Move down")) { move_from = i; move_to = i + 1; }
        ImGui::SameLine(0, S(6));
        if (icon_button("x", ICON_X, ib, true, "Take out of the team")) remove = i;
        ImGui::SetCursorScreenPos(ImVec2(p.x, b.y + S(8)));
        ImGui::Dummy(ImVec2(0, 0));
        ImGui::PopID();
    }
    if (move_from >= 0) { std::swap(team[move_from], team[move_to]); portal::set_roster(team); }
    else if (remove >= 0) { team.erase(team.begin() + remove); portal::set_roster(team); }
    else if (!play.empty()) portal::put_on_portal(play);
    if (!team.empty()) small_text("In the game, [ and ] switch between your team.", pal::text_faint, 13);

    // ---- saved teams (presets)
    ImGui::Dummy(ImVec2(0, S(10)));
    heading("SAVED TEAMS");
    auto presets = portal::presets();
    float tw = (ImGui::GetContentRegionAvail().x - st.ItemSpacing.x) / 2, th = S(64);
    int k = 0;
    for (auto& pr : presets) {
        if (k++ % 2) ImGui::SameLine();
        ImGui::PushID(pr.name.c_str());
        bool active = pr.roster.size() == team.size() && std::equal(pr.roster.begin(), pr.roster.end(), team.begin(), same);
        ImVec2 p = ImGui::GetCursorScreenPos();
        bool clicked = ImGui::InvisibleButton("##t", ImVec2(tw, th));
        bool hov = ImGui::IsItemHovered();
        if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) { g_team_menu = pr.name; ImGui::OpenPopup("team_opts"); }
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 b(p.x + tw, p.y + th);
        if (active) glow(dl, p, b, pal::gold, S(12), 0.6f);
        gradient_rect(dl, p, b, shade(active ? ImVec4(0.30f, 0.26f, 0.12f, 1) : pal::card_hi, hov ? 1.25f : 1.0f),
                      active ? ImVec4(0.14f, 0.11f, 0.04f, 1) : pal::card, S(12));
        dl->AddRect(p, b, active ? col(pal::gold) : col(pal::gold_dim, hov ? 0.8f : 0.3f), S(12), 0, active ? S(2) : S(1.5f));
        float fs = 16;
        while (fs > 12 && text_size(g_bold, fs, pr.name.c_str()).x > tw - S(46)) fs -= 1;
        text_at(dl, g_bold, fs, ImVec2(p.x + S(12), p.y + S(8)), active ? pal::gold : pal::text, pr.name.c_str());
        float r = S(10), x = p.x + S(12) + r;  // members as element badges
        for (size_t m = 0; m < pr.roster.size() && x + r < b.x - S(8); m++, x += 2 * r + S(4)) {
            const portal::Figure* f = fig_of(pr.roster[m]);
            element_badge(dl, ImVec2(x, p.y + th - S(12) - r), r, f ? f->element : "", true);
        }
        // options button (also right-click)
        ImGui::SetCursorScreenPos(ImVec2(b.x - S(32), p.y + S(6)));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
        ImGui::PushFont(g_black, 15);
        if (ImGui::Button("...", ImVec2(S(26), S(22)))) { g_team_menu = pr.name; ImGui::OpenPopup("team_opts"); }
        ImGui::PopFont();
        ImGui::PopStyleColor();
        ImGui::SetCursorScreenPos(ImVec2(p.x, b.y));
        ImGui::Dummy(ImVec2(0, 0));
        if (clicked) portal::apply_preset(pr.name);
        if (hov && !ImGui::IsPopupOpen("team_opts")) {
            std::string list;
            for (auto& n : pr.roster) list += (list.empty() ? "" : ", ") + n;
            ImGui::SetTooltip("Click to play with this team:\n%s", list.c_str());
        }
        if (ImGui::BeginPopup("team_opts")) {
            ImGui::PushFont(g_bold, 16);
            ImGui::TextColored(pal::gold, "%s", g_team_menu.c_str());
            ImGui::PopFont();
            ImGui::Separator();
            if (ImGui::Selectable("Save current team into it", false, team.empty() ? ImGuiSelectableFlags_Disabled : 0)) portal::save_preset(g_team_menu, team);
            ImGui::SetNextItemWidth(S(200));
            static char rename[48];
            if (ImGui::IsWindowAppearing()) std::snprintf(rename, sizeof rename, "%s", g_team_menu.c_str());
            if (ImGui::InputText("##rename", rename, sizeof rename, ImGuiInputTextFlags_EnterReturnsTrue) && rename[0]) {
                portal::rename_preset(g_team_menu, rename);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Rename") && rename[0]) { portal::rename_preset(g_team_menu, rename); ImGui::CloseCurrentPopup(); }
            ImGui::PushStyleColor(ImGuiCol_Text, pal::red);
            if (ImGui::Selectable("Delete this team")) { portal::delete_preset(g_team_menu); ImGui::CloseCurrentPopup(); }
            ImGui::PopStyleColor();
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }
    // "save team" tile
    if (k++ % 2) ImGui::SameLine();
    {
        ImVec2 p = ImGui::GetCursorScreenPos();
        bool clicked = ImGui::InvisibleButton("##save_team", ImVec2(tw, th)) && !team.empty();
        bool hov = ImGui::IsItemHovered() && !team.empty();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 b(p.x + tw, p.y + th);
        dl->AddRect(p, b, col(team.empty() ? pal::text_faint : pal::gold, hov ? 0.9f : 0.45f), S(12), 0, S(2));
        const char* t = "+  SAVE THIS TEAM";
        ImVec2 ts = text_size(g_bold, 14, t);
        text_at(dl, g_bold, 14, ImVec2(p.x + (tw - ts.x) / 2, p.y + (th - ts.y) / 2), team.empty() ? pal::text_faint : pal::gold, t);
        if (clicked) {
            std::snprintf(g_team_name, sizeof g_team_name, "Team %zu", presets.size() + 1);
            ImGui::OpenPopup("save_team");
        }
    }
    if (ImGui::BeginPopup("save_team")) {
        ImGui::PushFont(g_bold, 16);
        ImGui::TextColored(pal::gold, "Name your team");
        ImGui::PopFont();
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(S(240));
        bool enter = ImGui::InputText("##name", g_team_name, sizeof g_team_name, ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        if ((ImGui::Button("Save") || enter) && g_team_name[0]) {
            portal::save_preset(g_team_name, team);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (presets.empty()) small_text("Save your team to switch between whole teams with one click.", pal::text_faint, 13);
    ImGui::EndChild();
}

// ---------------------------------------------------------------- settings widgets
// One setting: title and a one-line hint on the left, its control on the right.
void setting_row(const char* title, const char* hint, bool restart, const std::function<void(float)>& control) {
    ImGui::PushID(title);
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x, h = S(hint && hint[0] ? 62 : 46);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 b(p.x + w, p.y + h);
    bool hov = ImGui::IsMouseHoveringRect(p, b);
    gradient_rect(dl, p, b, hov ? pal::card_hi : pal::card, mix(pal::card, pal::panel_bottom, 0.5f), S(12));
    float th_ = text_size(g_bold, 17, title).y, hh = hint && hint[0] ? text_size(g_font, 13.5f, hint).y + S(2) : 0;
    float ty = p.y + (h - th_ - hh) / 2;
    text_at(dl, g_bold, 17, ImVec2(p.x + S(18), ty), pal::text, title);
    if (restart) {
        ImVec2 ts = text_size(g_bold, 17, title);
        const char* tag = "RESTART";
        ImVec2 gs = text_size(g_bold, 10.5f, tag);
        ImVec2 a(p.x + S(30) + ts.x, ty + (ts.y - gs.y) / 2 - S(2));
        dl->AddRectFilled(a, ImVec2(a.x + gs.x + S(10), a.y + gs.y + S(4)), col(pal::gold_dim, 0.35f), S(5));
        text_at(dl, g_bold, 10.5f, ImVec2(a.x + S(5), a.y + S(2)), pal::gold, tag);
        if (ImGui::IsMouseHoveringRect(a, ImVec2(a.x + gs.x + S(10), a.y + gs.y + S(4))))
            ImGui::SetTooltip("Takes effect the next time Winlanders starts.");
    }
    if (hint && hint[0]) text_at(dl, g_font, 13.5f, ImVec2(p.x + S(18), ty + th_ + S(2)), pal::text_dim, hint);
    float cw = std::min(S(300), w * 0.42f);
    ImGui::SetCursorScreenPos(ImVec2(b.x - cw - S(16), p.y));
    ImGui::BeginGroup();
    control(cw);
    ImGui::EndGroup();
    ImGui::SetCursorScreenPos(ImVec2(p.x, b.y + S(8)));
    ImGui::Dummy(ImVec2(0, 0));
    ImGui::PopID();
}

// On/off switch, right-aligned in width w of a row of height h.
bool toggle_switch(bool* v, float w, float h) {
    float sw = S(58), sh = S(30);
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(ImVec2(p.x + w - sw, p.y + (h - sh) / 2));
    ImVec2 a = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::InvisibleButton("##sw", ImVec2(sw, sh));
    if (clicked) *v = !*v;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    bool hov = ImGui::IsItemHovered();
    ImVec2 b(a.x + sw, a.y + sh);
    if (*v) gradient_rect(dl, a, b, shade(pal::gold, hov ? 1.1f : 1.0f), pal::gold_dim, sh / 2);
    else dl->AddRectFilled(a, b, col(ImVec4(0.06f, 0.07f, 0.16f, 1)), sh / 2);
    dl->AddRect(a, b, col(*v ? pal::gold : pal::text_faint, 0.8f), sh / 2, 0, S(1.5f));
    float r = sh / 2 - S(4);
    ImVec2 kc(*v ? b.x - sh / 2 : a.x + sh / 2, a.y + sh / 2);
    dl->AddCircleFilled(ImVec2(kc.x, kc.y + S(1.5f)), r, IM_COL32(0, 0, 0, 80));
    dl->AddCircleFilled(kc, r, col(*v ? ImVec4(1, 1, 1, 1) : pal::text_dim));
    const char* t = *v ? "ON" : "OFF";
    ImVec2 ts = text_size(g_bold, 13, t);
    text_at(dl, g_bold, 13, ImVec2(a.x - ts.x - S(10), a.y + (sh - ts.y) / 2), *v ? pal::gold : pal::text_faint, t);
    return clicked;
}

// "<  value  >" selector over `items`.
bool selector(int* v, const char* const* items, int n, float w, float h) {
    float bh = S(32), ab = S(32);
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImVec2 a(p.x, p.y + (h - bh) / 2), b(p.x + w, a.y + bh);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, b, col(ImVec4(0.06f, 0.07f, 0.16f, 1)), S(8));
    dl->AddRect(a, b, col(pal::gold_dim, 0.5f), S(8), 0, S(1.5f));
    bool changed = false;
    for (int side = 0; side < 2; side++) {
        ImVec2 q(side ? b.x - ab : a.x, a.y);
        ImGui::SetCursorScreenPos(q);
        ImGui::PushID(side);
        bool can = side ? *v < n - 1 : *v > 0;
        if (ImGui::InvisibleButton("##arrow", ImVec2(ab, bh)) && can) { *v += side ? 1 : -1; changed = true; }
        bool hov = ImGui::IsItemHovered() && can;
        ImGui::PopID();
        ImVec2 c(q.x + ab / 2, q.y + bh / 2);
        float r = S(6);
        ImU32 fc = col(can ? (hov ? ImVec4(1, 0.9f, 0.6f, 1) : pal::gold) : pal::text_faint, can ? 1 : 0.4f);
        if (side) dl->AddTriangleFilled(ImVec2(c.x - r * 0.6f, c.y - r), ImVec2(c.x - r * 0.6f, c.y + r), ImVec2(c.x + r * 0.8f, c.y), fc);
        else dl->AddTriangleFilled(ImVec2(c.x + r * 0.6f, c.y - r), ImVec2(c.x + r * 0.6f, c.y + r), ImVec2(c.x - r * 0.8f, c.y), fc);
    }
    ImVec2 ts = text_size(g_bold, 15, items[*v]);
    text_at(dl, g_bold, 15, ImVec2(a.x + (w - ts.x) / 2, a.y + (bh - ts.y) / 2), pal::text, items[*v]);
    return changed;
}

// Slider drawn to the theme: gold fill, round knob, value on the right.
bool fancy_slider_int(int* v, int lo, int hi, const char* fmt, float w, float h) {
    char val[32];
    std::snprintf(val, sizeof val, fmt, *v);
    float vw = S(64), tw = w - vw, th = S(10);
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImVec2 a(p.x, p.y + (h - S(28)) / 2);
    ImGui::SetCursorScreenPos(a);
    ImGui::InvisibleButton("##slider", ImVec2(tw, S(28)));
    bool hov = ImGui::IsItemHovered(), act = ImGui::IsItemActive();
    int old = *v;
    float knob_r = S(11);
    float x0 = a.x + knob_r, x1 = a.x + tw - knob_r;
    if (act) {
        float t = std::clamp((ImGui::GetIO().MousePos.x - x0) / (x1 - x0), 0.0f, 1.0f);
        *v = lo + (int)std::lround(t * (hi - lo));
    }
    float t = hi > lo ? (float)(*v - lo) / (float)(hi - lo) : 0;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float cy = a.y + S(14);
    dl->AddRectFilled(ImVec2(x0 - S(4), cy - th / 2), ImVec2(x1 + S(4), cy + th / 2), col(ImVec4(0.05f, 0.06f, 0.14f, 1)), th / 2);
    float kx = x0 + (x1 - x0) * t;
    gradient_rect(dl, ImVec2(x0 - S(4), cy - th / 2), ImVec2(kx, cy + th / 2), pal::gold, pal::gold_dim, th / 2);
    if (hov || act) dl->AddCircleFilled(ImVec2(kx, cy), knob_r + S(5), col(pal::gold, 0.25f));
    dl->AddCircleFilled(ImVec2(kx, cy + S(1.5f)), knob_r, IM_COL32(0, 0, 0, 90));
    dl->AddCircleFilled(ImVec2(kx, cy), knob_r, col(ImVec4(1, 1, 1, 1)));
    dl->AddCircle(ImVec2(kx, cy), knob_r, col(pal::gold), 0, S(2.5f));
    ImVec2 ts = text_size(g_bold, 16, val);
    text_at(dl, g_bold, 16, ImVec2(a.x + w - ts.x, cy - ts.y / 2), pal::gold, val);
    return *v != old;
}

// ---------------------------------------------------------------- settings pages
void page_video() {
    auto& c = config::edit();
    static std::string res_names[8];
    static const char* res_items[8];
    for (int i = 0; i < 8; i++) {
        char b[48];
        std::snprintf(b, sizeof b, "%dx   %d x %d", i + 1, 640 * (i + 1), 528 * (i + 1));
        res_names[i] = b;
        res_items[i] = res_names[i].c_str();
    }
    setting_row("Resolution", "Higher is sharper and needs a faster graphics card. 1x = the Wii.", true, [&](float w) {
        int i = c.resolution_scale - 1;
        if (selector(&i, res_items, 8, w, S(62))) { c.resolution_scale = i + 1; mark_dirty(); }
    });
    setting_row("Widescreen 16:9", "The game's own widescreen mode, like a Wii set to 16:9.", true, [&](float w) {
        if (toggle_switch(&c.widescreen, w, S(62))) mark_dirty();
    });
    setting_row("Fullscreen", "F11 or Alt+Enter also switch.", false, [&](float w) {
        bool full = video::is_fullscreen();
        if (toggle_switch(&full, w, S(62))) { video::toggle_fullscreen(); c.fullscreen = full; mark_dirty(); }
    });
    setting_row("VSync", "No tearing, a little more latency.", false, [&](float w) {
        if (toggle_switch(&c.vsync, w, S(62))) mark_dirty();
    });
    static const char* const aa[] = {"Off", "FXAA"};
    setting_row("Anti-aliasing", "Smooths jagged edges.", false, [&](float w) {
        if (selector(&c.anti_aliasing, aa, 2, w, S(62))) mark_dirty();
    });
    static const char* const lit[] = {"Vanilla", "Enhanced"};
    setting_row("Lighting", "Enhanced: smoother per-pixel light and soft shadows in corners.", false, [&](float w) {
        if (selector(&c.lighting, lit, 2, w, S(62))) mark_dirty();
    });
    setting_row("Sharp interface", "Upscales the HUD and menus so text stays crisp.", false, [&](float w) {
        if (toggle_switch(&c.ui_upscaling, w, S(62))) mark_dirty();
    });
#ifdef WL_HIGHFPS
    setting_row("Frame-rate cap", "120 / 144 need a high-refresh monitor.", true, [&](float w) {
        if (fancy_slider_int(&c.frame_rate, 30, 240, "%d fps", w, S(62))) mark_dirty();
    });
#endif
}

void page_sound() {
    auto& c = config::edit();
    setting_row("Volume", "", false, [&](float w) {
        int v = (int)std::lround(c.volume * 100);
        if (fancy_slider_int(&v, 0, 100, "%d%%", w, S(46))) { c.volume = v / 100.0f; mark_dirty(); }
    });
    setting_row("Mute", "", false, [&](float w) {
        if (toggle_switch(&c.mute, w, S(46))) mark_dirty();
    });
    setting_row("Wii Remote speaker", "Sounds the game plays on the Wii Remote, played through your PC.", false, [&](float w) {
        if (toggle_switch(&c.remote_speaker, w, S(46))) mark_dirty();
    });
    small_text("Changes are heard as soon as you resume.", pal::text_faint, 13);
}

const char* action_label(const std::string& a) {
    static const std::pair<const char*, const char*> labels[] = {
        {"A", "A button"}, {"B", "B button (trigger)"}, {"1", "1 button"}, {"2", "2 button"}, {"Plus", "+ button"},
        {"Minus", "- button"}, {"Home", "Home button"}, {"Z", "Z button"}, {"C", "C button"},
        {"DpadUp", "D-pad up"}, {"DpadDown", "D-pad down"}, {"DpadLeft", "D-pad left"}, {"DpadRight", "D-pad right"},
        {"StickUp", "Move up"}, {"StickDown", "Move down"}, {"StickLeft", "Move left"}, {"StickRight", "Move right"},
        {"TwistLeft", "Twist left"}, {"TwistRight", "Twist right"}, {"TiltUp", "Tilt up"},
        {"TiltDown", "Tilt down"}, {"Shake", "Shake remote"}, {"NunchukShake", "Shake Nunchuk"},
        {"TwistBackAndForth", "Twist back and forth"}, {"PushPull", "Push and pull"},
        {"NextSkylander", "Next Skylander"}, {"PreviousSkylander", "Previous Skylander"}, {"Menu", "Open this menu"},
        {"Capture", "Frame capture (debug)"}, {"RecordReplay", "Record replay (debug)"}, {"Profile", "Performance profile (debug)"}, {"FullscreenToggle", "Fullscreen"},
    };
    for (auto& [k, v] : labels)
        if (_stricmp(k, a.c_str()) == 0) return v;
    return a.c_str();
}
const char* action_group(const std::string& a) {
    std::string l = a;
    for (auto& ch : l) ch = (char)std::tolower((unsigned char)ch);
    if (l.rfind("stick", 0) == 0 || l == "z" || l == "c") return "NUNCHUK";
    if (l.rfind("twist", 0) == 0 || l.rfind("tilt", 0) == 0 || l.find("shake") != std::string::npos || l == "pushpull") return "MOTION";
    if (l.find("skylander") != std::string::npos) return "PORTAL";
    if (l == "menu" || l == "capture" || l == "profile" || l == "fullscreentoggle" || l == "recordreplay") return "WINLANDERS";
    return "WII REMOTE";
}

// Key chip: a rounded label with the key's name.
void key_chip(ImDrawList* dl, ImVec2& at, const char* name, bool pending) {
    ImVec2 ts = text_size(g_bold, 14, name);
    ImVec2 a = at, b(at.x + ts.x + S(18), at.y + S(28));
    ImVec4 c = pending ? mix(pal::gold_dim, pal::gold, 0.5f + 0.5f * std::sin((float)ImGui::GetTime() * 6)) : ImVec4(0.20f, 0.24f, 0.42f, 1);
    gradient_rect(dl, a, b, shade(c, 1.15f), shade(c, 0.8f), S(7));
    dl->AddLine(ImVec2(a.x + S(3), b.y - S(1)), ImVec2(b.x - S(3), b.y - S(1)), IM_COL32(0, 0, 0, 120), S(2));
    text_at(dl, g_bold, 14, ImVec2(a.x + S(9), a.y + (S(28) - ts.y) / 2), pending ? ImVec4(0.12f, 0.08f, 0.02f, 1) : pal::text, name);
    at.x = b.x + S(6);
}

void page_controls() {
    uint64_t now = GetTickCount64();
    if (!g_capture_action.empty() && now > g_capture_until) g_capture_action.clear();
    auto& c = config::edit();
    heading("MOTION CONTROLS");
    setting_row("Mouse motion", "Flick the mouse to swing the Wii Remote, wiggle it to shake. The wheel twists the remote.", false, [&](float w) {
        if (toggle_switch(&c.mouse_motion, w, S(62))) mark_dirty();
    });
    setting_row("Controller motion", "Triggers twist the remote as far as you press them. Flick the right stick to swing.", false, [&](float w) {
        if (toggle_switch(&c.controller_motion, w, S(62))) mark_dirty();
    });
    if (c.mouse_motion || c.controller_motion)
        setting_row("Flick sensitivity", "Higher: gentler flicks count as a swing.", false, [&](float w) {
            if (fancy_slider_int(&c.motion_sensitivity, 1, 10, "%d", w, S(62))) mark_dirty();
        });
    setting_row("Controller rumble", "The controller vibrates when the game makes the Wii Remote rumble.", false, [&](float w) {
        if (toggle_switch(&c.rumble, w, S(62))) mark_dirty();
    });
    ImGui::Dummy(ImVec2(0, S(6)));
    small_text("Click a control to change its key, then press the new key or mouse button. The mouse pointer is the Wii Remote pointer.",
               pal::text_dim, 14);
    ImGui::Dummy(ImVec2(0, S(4)));
    std::string group;
    float row_h = S(40);
    for (const auto& a : config::actions()) {
        if (action_group(a) != group) {
            group = action_group(a);
            ImGui::Dummy(ImVec2(0, S(4)));
            heading(group.c_str());
        }
        ImGui::PushID(a.c_str());
        ImVec2 p = ImGui::GetCursorScreenPos();
        float w = ImGui::GetContentRegionAvail().x;
        ImVec2 b(p.x + w, p.y + row_h);
        bool capturing = same(g_capture_action, a);
        bool clicked = ImGui::InvisibleButton("##row", ImVec2(w - S(130), row_h));
        bool hov = ImGui::IsItemHovered();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        gradient_rect(dl, p, b, hov || capturing ? pal::card_hi : pal::card, mix(pal::card, pal::panel_bottom, 0.5f), S(9));
        if (capturing) dl->AddRect(p, b, col(pal::gold), S(9), 0, S(2));
        text_at(dl, g_bold, 15, ImVec2(p.x + S(16), p.y + (row_h - text_size(g_bold, 15, "A").y) / 2), pal::text, action_label(a));
        ImVec2 at(p.x + std::min(S(260), w * 0.36f), p.y + (row_h - S(28)) / 2);
        if (capturing) {
            key_chip(dl, at, g_capture_add ? "Press a key to add..." : "Press a key...", true);
        } else {
            bool any = false;
            for (int vk : config::keys(a)) {
                std::string n = config::key_name(vk);
                if (n.empty()) continue;
                key_chip(dl, at, n.c_str(), false);
                any = true;
            }
            if (!any) text_at(dl, g_font, 14, ImVec2(at.x, at.y + S(4)), pal::text_faint, "not set");
        }
        if (clicked) { g_capture_action = a; g_capture_add = false; g_capture_until = now + 6000; }
        if (hov && !capturing) ImGui::SetTooltip("Click, then press the new key or mouse button");
        float ib = S(28);
        ImGui::SetCursorScreenPos(ImVec2(b.x - S(8) - 3 * ib - 2 * S(6), p.y + (row_h - ib) / 2));
        if (icon_button("add", ICON_PLUS, ib, true, "Add another key")) { g_capture_action = a; g_capture_add = true; g_capture_until = now + 6000; }
        ImGui::SameLine(0, S(6));
        if (icon_button("clear", ICON_X, ib, !config::keys(a).empty(), "Remove all keys")) { config::set_keys(a, {}); mark_dirty(); }
        ImGui::SameLine(0, S(6));
        if (icon_button("def", ICON_RESET, ib, config::keys(a) != config::default_keys(a), "Back to the default key")) {
            config::set_keys(a, config::default_keys(a));
            mark_dirty();
        }
        ImGui::SetCursorScreenPos(ImVec2(p.x, b.y + S(6)));
        ImGui::Dummy(ImVec2(0, 0));
        ImGui::PopID();
    }
}

void page_system() {
    auto& c = config::edit();
    setting_row("Graphics thread", "Process graphics on a separate CPU thread. Much faster in busy scenes.", true, [&](float w) {
        if (toggle_switch(&c.gpu_thread, w, S(62))) mark_dirty();
    });
    setting_row("Render thread", "Run Direct3D on one more thread, in parallel.", true, [&](float w) {
        if (toggle_switch(&c.render_thread, w, S(62))) mark_dirty();
    });
    setting_row("Vertex thread", "Decode and position the game's vertices on one more thread.", true, [&](float w) {
        if (toggle_switch(&c.vertex_thread, w, S(62))) mark_dirty();
    });
    setting_row("Console window", "Show the log in a window (troubleshooting).", true, [&](float w) {
        if (toggle_switch(&c.console, w, S(62))) mark_dirty();
    });
    std::string gpu = "Running on: " + video::gpu_name() + "   (change with GPU = ... in winlanders.ini)";
    small_text(gpu.c_str(), pal::text_dim, 14);
    small_text("Settings are saved to winlanders.ini as you change them.", pal::text_faint, 13);
    // Game switch: only when another supported disc image is in the folder. Restarts Winlanders.
    for (const launcher::Game& g : launcher::available()) {
        if (!game::selected() || g.profile == &game::profile()) continue;
        ImGui::Dummy(ImVec2(0, S(10)));
        std::string now = std::string("Playing: ") + game::profile().name;
        small_text(now.c_str(), pal::text_dim, 14);
        std::string label = std::string("Switch to ") + g.profile->name;
        if (fancy_button("switch_game", label.c_str(), ImVec2(S(420), S(40)), pal::gold_dim)) {
            save_if_due(true);
            launcher::restart_with(*g.profile);
        }
        small_text("Winlanders restarts with the other game. Progress is saved by the game itself, as on a Wii.",
                   pal::text_faint, 13);
    }
}

// ---------------------------------------------------------------- frame
void build_ui() {
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* bg = ImGui::GetBackgroundDrawList();
    bg->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(4, 6, 20, 170));
    ImVec2 size(std::min(io.DisplaySize.x - S(40), S(1180)), std::min(io.DisplaySize.y - S(40), S(690)));
    ImVec2 pos((io.DisplaySize.x - size.x) / 2, (io.DisplaySize.y - size.y) / 2);
    ImVec2 end(pos.x + size.x, pos.y + size.y);
    // panel: gradient, gold rim, header band
    for (int i = 6; i >= 1; i--)
        bg->AddRectFilled(ImVec2(pos.x - i * S(3), pos.y - i * S(3) + S(6)), ImVec2(end.x + i * S(3), end.y + i * S(3) + S(6)),
                          IM_COL32(0, 0, 0, 22), S(18) + i * S(3));
    gradient_rect(bg, pos, end, pal::panel_top, pal::panel_bottom, S(18));
    float header_h = S(76);
    gradient_rect(bg, pos, ImVec2(end.x, pos.y + header_h), ImVec4(0.16f, 0.20f, 0.42f, 1), ImVec4(0.10f, 0.12f, 0.28f, 1), S(18));
    bg->AddRectFilled(ImVec2(pos.x, pos.y + header_h - S(18)), ImVec2(end.x, pos.y + header_h), col(ImVec4(0.10f, 0.12f, 0.28f, 1)));
    bg->AddRectFilledMultiColor(ImVec2(pos.x + S(18), pos.y + header_h - S(1)), ImVec2(end.x - S(18), pos.y + header_h + S(1)),
                                col(pal::gold, 0), col(pal::gold, 0.9f), col(pal::gold, 0.9f), col(pal::gold, 0));
    bg->AddRect(pos, end, col(pal::gold_dim, 0.85f), S(18), 0, S(2));

    ImGui::SetNextWindowPos(pos);
    ImGui::SetNextWindowSize(size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(26), S(14)));
    ImGui::Begin("Winlanders", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                                            ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                                            ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleVar();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    // ---- header: title, page tabs, resume / quit
    ImVec2 hp = ImGui::GetCursorScreenPos();
    float hy = pos.y + header_h / 2;
    ImVec2 title_size = text_size(g_black, 27, "WINLANDERS");
    ImVec2 sub_size = text_size(g_bold, 11, "GAME PAUSED");
    float ty0 = hy - (title_size.y * 0.97f + sub_size.y) / 2;
    text_at(dl, g_black, 27, ImVec2(hp.x + S(1), ty0 + S(2)), ImVec4(0, 0, 0, 0.5f), "WINLANDERS");
    text_at(dl, g_black, 27, ImVec2(hp.x, ty0), pal::gold, "WINLANDERS");
    text_at(dl, g_bold, 11, ImVec2(hp.x + S(2), ty0 + title_size.y * 0.97f), pal::text_dim, "GAME PAUSED   \xC2\xB7   v" WL_VERSION);

    static const char* const pages[PAGE_COUNT] = {"PORTAL", "VIDEO", "SOUND", "CONTROLS", "SYSTEM"};
    float tab_h = S(38), tab_pad = S(22), tabs_w = 0;
    for (auto t : pages) tabs_w += text_size(g_black, 15, t).x + tab_pad * 2 + S(6);
    float tx = pos.x + (size.x - tabs_w) / 2;
    tx = std::max(tx, hp.x + title_size.x + S(30));
    for (int i = 0; i < PAGE_COUNT; i++) {
        ImVec2 ts = text_size(g_black, 15, pages[i]);
        float w = ts.x + tab_pad * 2;
        ImGui::SetCursorScreenPos(ImVec2(tx, hy - tab_h / 2));
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("##tab", ImVec2(w, tab_h))) g_page = i;
        bool hov = ImGui::IsItemHovered(), sel = g_page == i;
        ImGui::PopID();
        ImVec2 a(tx, hy - tab_h / 2), b(tx + w, hy + tab_h / 2);
        if (sel) {
            glow(dl, a, b, pal::gold, tab_h / 2, 0.6f);
            gradient_rect(dl, a, b, ImVec4(1.0f, 0.84f, 0.36f, 1), ImVec4(0.86f, 0.56f, 0.08f, 1), tab_h / 2);
        } else if (hov) {
            dl->AddRectFilled(a, b, col(ImVec4(1, 1, 1, 0.08f)), tab_h / 2);
        }
        text_at(dl, g_black, 15, ImVec2(tx + tab_pad, hy - ts.y / 2), sel ? ImVec4(0.16f, 0.09f, 0.0f, 1) : hov ? pal::text : pal::text_dim, pages[i]);
        tx += w + S(6);
    }
    std::string key;
    for (int vk : config::keys("Menu")) { key = config::key_name(vk); break; }
    std::string resume = "RESUME" + (key.empty() ? std::string() : "  " + key);
    float rw = text_size(g_bold, 16, resume.c_str()).x + S(40), rh = S(40);
    float qx = end.x - S(26) - rw;
    ImGui::SetCursorScreenPos(ImVec2(qx, hy - rh / 2));
    if (fancy_button("resume", resume.c_str(), ImVec2(rw, rh), pal::gold, true, 16)) toggle();
    // quit: a small icon button left of resume, with confirmation
    ImGui::SetCursorScreenPos(ImVec2(qx - S(46), hy - S(18)));
    if (icon_button("quit", ICON_X, S(36), true, g_confirm_quit ? "Click again to quit Winlanders" : "Quit Winlanders")) {
        if (g_confirm_quit) { save_if_due(true); PostMessageW(g_hwnd, WM_CLOSE, 0, 0); }
        g_confirm_quit = !g_confirm_quit;
    }
    if (g_confirm_quit) {
        const char* t = "Quit? Click X again";
        ImVec2 ts = text_size(g_bold, 13, t);
        text_at(dl, g_bold, 13, ImVec2(qx - S(56) - ts.x, hy - ts.y / 2), pal::red, t);
    }

    // ---- page
    ImGui::SetCursorScreenPos(ImVec2(pos.x + S(26), pos.y + header_h + S(16)));
    ImGui::BeginChild("page", ImVec2(size.x - S(52), size.y - header_h - S(30)), ImGuiChildFlags_None,
                      g_page == PAGE_PORTAL ? ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse : 0);
    switch (g_page) {
    case PAGE_PORTAL: page_portal(); break;
    case PAGE_VIDEO: page_video(); break;
    case PAGE_SOUND: page_sound(); break;
    case PAGE_CONTROLS: page_controls(); break;
    case PAGE_SYSTEM: page_system(); break;
    }
    ImGui::EndChild();
    ImGui::End();
}

// WL_MENU=<page>: open the menu at start on that page (screenshots of the menu with --replay).
bool dev_open() {
    static const bool on = [] {
        const char* e = std::getenv("WL_MENU");
        if (!e) return false;
        static const char* const names[PAGE_COUNT] = {"portal", "video", "sound", "controls", "system"};
        for (int i = 0; i < PAGE_COUNT; i++)
            if (_stricmp(e, names[i]) == 0) g_page = i;
        g_open = true;
        if (portal::roster().empty())  // replay: no game, load a roster for the preview
            portal::init("portal_giants.txt", "portal_presets_giants.txt", "figures", 1);
        return true;
    }();
    return on;
}

}  // namespace

bool is_open() {
    dev_open();
    return g_open.load(std::memory_order_relaxed);
}

void toggle() {
    bool open = !g_open.load();
    if (open) {
        std::lock_guard<std::recursive_mutex> lk(g_mu);
        if (g_ctx_ready) {
            ImGui::GetIO().ClearEventsQueue();
            ImGui::GetIO().ClearInputKeys();
        }
        g_confirm_quit = false;
        g_capture_action.clear();
        input::stop_rumble();  // the game pauses: no rumble left running under the menu
    }
    g_open = open;
    // Show / hide the Windows cursor right away (the window procedure decides on WM_SETCURSOR).
    if (HWND hw = (HWND)video::window()) PostMessageW(hw, WM_SETCURSOR, (WPARAM)hw, MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
    if (!open) {
        g_hold_input = true;
        SetEvent(g_resume);
        save_if_due(true);
    }
    log("menu", open ? "opened (game paused)" : "closed");
}

bool handle_message(void* hwnd_, unsigned msg, uintptr_t w, intptr_t l) {
    HWND hwnd = (HWND)hwnd_;
    int vk = 0;
    switch (msg) {
    case WM_KEYDOWN: case WM_SYSKEYDOWN:
        if (!(l & (1 << 30))) vk = (int)w;  // not auto-repeat
        break;
    case WM_LBUTTONDOWN: vk = VK_LBUTTON; break;
    case WM_RBUTTONDOWN: vk = VK_RBUTTON; break;
    case WM_MBUTTONDOWN: vk = VK_MBUTTON; break;
    case WM_XBUTTONDOWN: vk = GET_XBUTTON_WPARAM(w) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2; break;
    default: break;
    }
    if (g_open && vk) {  // rebinding a key: this press is the new binding
        std::lock_guard<std::recursive_mutex> lk(g_mu);
        if (!g_capture_action.empty() && GetTickCount64() <= g_capture_until && !config::key_name(vk).empty()) {
            std::vector<int> codes = g_capture_add ? config::keys(g_capture_action) : std::vector<int>{};
            if (std::find(codes.begin(), codes.end(), vk) == codes.end()) codes.push_back(vk);
            config::set_keys(g_capture_action, codes);
            log("menu", "%s bound to %s", g_capture_action.c_str(), config::key_name(vk).c_str());
            g_capture_action.clear();
            mark_dirty();
            return true;
        }
    }
    if (vk && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN)) {
        const auto& keys = config::keys("Menu");
        if (std::find(keys.begin(), keys.end(), vk) != keys.end()) {
            toggle();
            return true;
        }
    }
    if (!g_open) return false;
    std::lock_guard<std::recursive_mutex> lk(g_mu);
    ensure_context(hwnd);
    ImGui_ImplWin32_WndProcHandler(hwnd, msg, (WPARAM)w, (LPARAM)l);
    return false;
}

void draw(ID3D11Device* dev, ID3D11DeviceContext* ctx, void* hwnd) {
    std::lock_guard<std::recursive_mutex> lk(g_mu);
    ensure_context((HWND)hwnd);
    if (!g_dx_ready) {
        ImGui_ImplDX11_Init(dev, ctx);
        g_dx_ready = true;
    }
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    // Size everything for the window: 1.0 at 720p, more on bigger screens.
    ImGuiIO& io = ImGui::GetIO();
    float s = std::clamp(std::min(io.DisplaySize.x / 1280.0f, io.DisplaySize.y / 740.0f), 0.75f, 3.0f);
    s = std::round(s * 16) / 16;
    if (s != g_scale) {
        g_scale = s;
        ImGuiStyle& st = ImGui::GetStyle();
        st = g_base_style;
        st.ScaleAllSizes(s);
        st.FontScaleMain = s;
    }
    ImGui::NewFrame();
    build_ui();
    ImGui::Render();
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    save_if_due(false);
}

void pause_point() {
    if (!g_open.load(std::memory_order_relaxed)) return;
    uint64_t t0 = timebase();
    audio_pause();
    log("menu", "game paused");
    while (g_open.load()) {
        // Keep presenting the current picture so the menu over it stays live.
        if (!gpu::behind()) gpu::present(vi_xfb_addr());
        WaitForSingleObject(g_resume, 16);
    }
    uint64_t paused = timebase() - t0;
    timebase_skip(paused);
    log("menu", "game resumed after %.1f s", (double)paused / (double)kTbHz);
}

bool input_blocked(bool any_game_key_held) {
    if (g_open.load(std::memory_order_relaxed)) return true;
    if (!g_hold_input.load(std::memory_order_relaxed)) return false;
    if (any_game_key_held) return true;
    g_hold_input = false;
    return false;
}

}  // namespace rt::menu
