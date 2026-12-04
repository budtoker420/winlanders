// SPDX-License-Identifier: GPL-2.0-or-later
#include "launcher.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>

#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "config.h"
#include "rt.h"
#include "wiidisc.h"

// Task dialogs need Common Controls 6 (also gives message boxes the current look).
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' " \
                        "processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace fs = std::filesystem;

namespace rt::launcher {
namespace {

std::vector<Game> g_available;

std::string lower(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// main.dol of an older single-game install (game\sys): which game it is, by exact size + hash.
const game::Profile* legacy_dol_game(const fs::path& dol) {
    std::error_code ec;
    auto size = fs::file_size(dol, ec);
    if (ec) return nullptr;
    for (auto& p : game::profiles()) {
        if (size != p.dol_size) continue;
        std::ifstream f(dol, std::ios::binary);
        uint64_t h = 1469598103934665603ull;
        char buf[1 << 16];
        while (f.read(buf, sizeof buf) || f.gcount())
            for (std::streamsize i = 0; i < f.gcount(); i++) h = (h ^ (uint8_t)buf[i]) * 1099511628211ull;
        if (h == p.dol_fnv1a) return &p;
    }
    return nullptr;
}

std::string data_dir(const game::Profile& p) {
    static const game::Profile* legacy = legacy_dol_game("game/sys/main.dol");
    return legacy == &p ? "game" : std::string("game/") + p.id;
}

std::wstring widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }

// Start-up picker: one button per game, "remember" saves the choice in winlanders.ini.
const Game* picker(const std::vector<Game>& games) {
    std::vector<std::wstring> texts;
    for (auto& g : games) {
        std::string file = g.image.empty() ? g.dir : fs::path(g.image).filename().string();
        texts.push_back(widen(g.profile->name) + L"\n" + widen(file));
    }
    std::vector<TASKDIALOG_BUTTON> buttons;
    for (size_t i = 0; i < games.size(); i++) buttons.push_back({100 + (int)i, texts[i].c_str()});
    TASKDIALOGCONFIG tc{};
    tc.cbSize = sizeof tc;
    tc.hInstance = GetModuleHandleW(nullptr);
    tc.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW | TDF_USE_HICON_MAIN;
    tc.hMainIcon = (HICON)LoadImageW(tc.hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, 32, 32, 0);
    tc.pszWindowTitle = L"Winlanders";
    tc.pszMainInstruction = L"Which game do you want to play?";
    tc.pszContent = L"Winlanders found more than one Skylanders disc image in its folder. "
                    L"You can switch games later in the F2 menu (System page).";
    tc.cButtons = (UINT)buttons.size();
    tc.pButtons = buttons.data();
    tc.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    tc.pszVerificationText = L"Remember my choice (change it with [General] Game in winlanders.ini)";
    int button = 0;
    BOOL remember = FALSE;
    if (FAILED(TaskDialogIndirect(&tc, &button, nullptr, &remember)) || button < 100 ||
        button >= 100 + (int)games.size())
        return nullptr;
    const Game* g = &games[button - 100];
    if (remember) {
        config::edit().game = g->profile->id;
        config::save();
        log("launcher", "remembered: %s", g->profile->id);
    }
    return g;
}

}  // namespace

std::vector<Game> scan() {
    std::vector<Game> found;
    auto add = [&](const game::Profile* p, const std::string& image) {
        if (!p) return;
        for (auto& g : found)
            if (g.profile == p) return;  // first image of a game wins
        found.push_back({p, image, data_dir(*p)});
    };
    std::vector<std::string> images;
    if (const char* e = std::getenv("WL_WBFS")) images.push_back(e);
    else {
        std::error_code ec;
        for (auto& e : fs::directory_iterator(".", ec)) {
            std::string ext = lower(e.path().extension().string());
            if (e.is_regular_file(ec) && (ext == ".wbfs" || ext == ".iso" || ext == ".rvz" || ext == ".wia" || ext == ".ciso"))
                images.push_back(e.path().filename().string());
        }
    }
    for (auto& img : images) {
        std::string ext = lower(fs::path(img).extension().string());
        const game::Profile* p = nullptr;
        if (ext == ".wbfs" || ext == ".iso") {
            std::string id = wiidisc::peek_game_id(img);
            p = game::find(id);
            log("launcher", "%s: %s", img.c_str(), id.empty() ? "not a Wii disc image" : p ? p->name : ("unsupported game " + id).c_str());
        } else {
            // Compressed containers are read through dtk; their header is not plain, so go by the file name.
            p = lower(img).find("giant") != std::string::npos ? game::find("giants") : game::find("ssa");
            log("launcher", "%s: assumed %s (by file name)", img.c_str(), p->name);
        }
        add(p, img);
    }
    // An older full install without its disc image: game\sys + game\files.
    if (const game::Profile* p = legacy_dol_game("game/sys/main.dol"); p && fs::exists("game/files")) add(p, "");
    std::sort(found.begin(), found.end(), [](const Game& a, const Game& b) { return a.profile < b.profile; });
    g_available = found;
    return found;
}

const Game* choose(const std::vector<Game>& games, const std::string& forced, std::string& error) {
    error.clear();
    if (games.empty()) {
        error = "No disc image found.\n\nPut your Skylanders: Spyro's Adventure or Skylanders: Giants disc image "
                "(.wbfs or .iso) in the Winlanders folder, next to winlanders.exe, then start Winlanders again.";
        return nullptr;
    }
    auto by = [&](const std::string& s) -> const Game* {
        const game::Profile* p = game::find(s);
        for (auto& g : games)
            if (g.profile == p) return &g;
        return nullptr;
    };
    if (!forced.empty()) {
        if (const Game* g = by(forced)) return g;
        log("launcher", "--game %s: not found here", forced.c_str());
    }
    if (games.size() == 1) return &games[0];
    if (const std::string& want = config::get().game; !want.empty()) {
        if (const Game* g = by(want)) return g;
        log("launcher", "[General] Game = %s: no such disc image here, asking", want.c_str());
    }
    return picker(games);
}

const std::vector<Game>& available() { return g_available; }

bool restart_with(const game::Profile& p) {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --game " + widen(p.key);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        log("launcher", "could not restart (error %lu)", GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    log("launcher", "switching to %s", p.name);
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 0);  // as closing the window: no static destructors while threads run
    return true;
}

}  // namespace rt::launcher
