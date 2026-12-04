// SPDX-License-Identifier: GPL-2.0-or-later
#include "game_dll.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cstring>
#include <filesystem>
#include <fstream>

#include <ppc/module.h>

#include "builder.h"
#include "rt.h"

// Runtime functions game code calls by name (games\<key>\overrides.txt and hooks.txt). A name missing
// here makes wl_game_init fail, and the log names it.
#define WL_HLE_FUNCS(X)                                                                                    \
    X(__OSInitAudioSystem) X(__OSStopAudioSystem) X(OSSaveContext) X(OSLoadContext) X(OSInitContext)      \
    X(__OSSetInterruptHandler) X(RealMode) X(OSSleepThread) X(KPADRead) X(KPADSetConnectCallback)         \
    X(WPADGetStatus) X(WPADProbe) X(WPADSetExtensionCallback) X(WUDInit) X(SCGetAspectRatio)         \
    X(WPADControlMotor)
#define WL_HOOK_FUNCS(X) X(ppc_hook_idle) X(ppc_hook_frame_target) X(ppc_hook_frame_wait) X(ppc_hook_trace)

#define WL_DECLARE_HLE(n) PPC_EXTERN_FUNC(hle_##n);
#define WL_DECLARE_HOOK(n) void n(PPCContext& ctx, uint32_t pc);
WL_HLE_FUNCS(WL_DECLARE_HLE)
WL_HOOK_FUNCS(WL_DECLARE_HOOK)

namespace rt::game_dll {
namespace {

namespace fs = std::filesystem;

void* resolve(const char* name) {
    struct Entry {
        const char* name;
        void* fn;
    };
#define WL_ENTRY_HLE(n) {"hle_" #n, (void*)&hle_##n},
#define WL_ENTRY_HOOK(n) {#n, (void*)static_cast<void (*)(PPCContext&, uint32_t)>(&n)},
    static const Entry kEntries[] = {WL_HLE_FUNCS(WL_ENTRY_HLE) WL_HOOK_FUNCS(WL_ENTRY_HOOK)};
    for (const Entry& e : kEntries)
        if (std::strcmp(e.name, name) == 0) return e.fn;
    log("game", "the game code needs %s, which this runtime does not have", name);
    return nullptr;
}

[[noreturn]] void lookup_miss(PPCContext& ctx, uint32_t guest) {
    (void)ctx;
    fatal("indirect branch to %08X: no recompiled function there", guest);
}

const WLRuntimeApi kApi = {
    WL_GAME_ABI,
    sizeof(WLRuntimeApi),
    ppc_mmio_read,
    ppc_mmio_write,
    lookup_miss,
    ppc_unimplemented,
    ppc_fell_off,
    ppc_trap,
    ppc_syscall,
    ppc_rfi,
    ppc_mtmsr,
    ppc_mfspr,
    ppc_mtspr,
    ppc_dcbz_l,
    resolve,
};

std::wstring wide(const std::string& s) { return fs::path(s).wstring(); }

// Why `stamp` does not fit this profile and runtime ("" if it does).
std::string stale_reason(const game::Profile& p, const WLGameStamp* s) {
    if (!s) return "it has no build stamp";
    if (s->abi != WL_GAME_ABI) return "it was built for another runtime version";
    if (s->recomp_version != WL_RECOMP_VERSION) return "it was built by another recompiler version";
    if (s->dol_size != p.dol_size || s->dol_fnv1a != p.dol_fnv1a) return "it was built from another main.dol";
    if (s->inputs_fnv1a != inputs_hash(p)) return "the recompiler inputs changed";
    return "";
}

}  // namespace

std::string dll_path(const game::Profile& p) { return std::string("game/") + p.key + ".dll"; }

std::string exe_dir() {
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return fs::path(buf).parent_path().string();
}

std::string inputs_dir(const game::Profile& p) {
    std::error_code ec;
    for (const fs::path& base : {fs::path(exe_dir()), fs::current_path(ec)})
        for (const char* sub : {"data", "games"}) {
            fs::path d = base / sub / p.key;
            if (fs::exists(d / "symbols.txt", ec)) return d.string();
        }
    return "";
}

uint64_t inputs_hash(const game::Profile& p) {
    std::string d = inputs_dir(p);
    if (d.empty()) return 0;
    fs::path b(d);
    return builder::inputs_hash((b / "symbols.txt").string(), (b / "names.txt").string(), (b / "hooks.txt").string(),
                                (b / "overrides.txt").string());
}

const PPCModule* load(const game::Profile& p, const std::string& dol, bool rebuild, std::string& error) {
    std::string path = dll_path(p);
    std::error_code ec;
    for (int attempt = 0; attempt < 2; attempt++) {
        std::string why = rebuild && attempt == 0 ? "a rebuild was requested" : "";
        if (why.empty() && !fs::exists(path, ec)) why = "it is not built yet";
        HMODULE h = nullptr;
        if (why.empty()) {
            std::wstring full = fs::absolute(path, ec).wstring();
            h = LoadLibraryExW(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (!h) why = "it could not be loaded (error " + std::to_string(GetLastError()) + ")";
        }
        if (h) {
            auto stamp_fn = (WLGameStampFn)(void*)GetProcAddress(h, "wl_game_stamp");
            auto init_fn = (WLGameInitFn)(void*)GetProcAddress(h, "wl_game_init");
            why = stale_reason(p, stamp_fn ? stamp_fn() : nullptr);
            if (why.empty() && !init_fn) why = "it has no entry point";
            if (why.empty()) {
                if (const PPCModule* m = init_fn(&kApi)) {
                    log("game", "%s loaded", path.c_str());
                    return m;  // stays loaded for the rest of the run
                }
                FreeLibrary(h);
                error = "The recompiled " + std::string(p.name) +
                        " code does not fit this version of Winlanders (see winlanders.log).";
                return nullptr;
            }
            FreeLibrary(h);
        }
        if (attempt == 1) {
            error = "The freshly built " + path + " cannot be used: " + why + ".";
            return nullptr;
        }
        log("game", "building %s: %s", path.c_str(), why.c_str());
        if (!builder::build(p, dol, inputs_dir(p), path, error)) return nullptr;
    }
    return nullptr;
}

}  // namespace rt::game_dll
