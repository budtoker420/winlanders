// SPDX-License-Identifier: GPL-2.0-or-later
#include "game.h"

#include <cstring>

#include "rt.h"

namespace rt::game {
namespace {

const std::vector<Profile> kProfiles = {
    // Skylanders: Spyro's Adventure, Europe (SSPP52), revision 3.
    {"SSPP52", "ssa", 0x0001000053535050ull, "Skylanders: Spyro's Adventure",
     "European release (game ID SSPP52), revision 3", 5835200, 0x408b9859f4e3101eull,
     0x80667668, 0x8066E278, 0x8066766C, 0x8066E27C, 0x80672C80, 0, "portal.txt", "portal_presets.txt",
     false},
    // Skylanders: Giants, Europe (SKYP52), revision 0. Addresses: games/giants/PHASE0_REPORT.md;
    // dt clamp factor 3.0 at 8065E328 is read only by the clamp in fn at 800AD160 (as SSA 8009FE30).
    {"SKYP52", "giants", 0x00010000534B5950ull, "Skylanders: Giants",
     "European release (game ID SKYP52), revision 0", 5678944, 0x5e5e6247aa427b0full,
     0x80653610, 0x80659C78, 0x80653614, 0x80659C7C, 0x8065E328, 1, "portal_giants.txt", "portal_presets_giants.txt",
     true},
};
const Profile* g_profile = nullptr;
const PPCModule* g_module = nullptr;

}  // namespace

Symbols g_sym{};
Imports g_imp{};

const std::vector<Profile>& profiles() { return kProfiles; }

const Profile* find(const std::string& s) {
    for (auto& p : kProfiles)
        if (_stricmp(s.c_str(), p.id) == 0 || _stricmp(s.c_str(), p.key) == 0) return &p;
    return nullptr;
}

void select(const Profile& p) { g_profile = &p; }

bool bind(const PPCModule& m, std::string& error) {
    const Profile& p = *g_profile;
    auto sym = [&](const char* name, uint32_t& out) {
        for (const PPCSymbol* s = m.symbols; s->name; s++)
            if (std::strcmp(s->name, name) == 0) { out = s->addr; return true; }
        error += std::string(error.empty() ? "" : ", ") + name;
        return false;
    };
    auto imp = [&](const char* name, PPCFunc& out) {
        for (const PPCImport* i = m.imports; i->name; i++)
            if (std::strcmp(i->name, name) == 0) { out = i->func; return true; }
        error += std::string(error.empty() ? "" : ", ") + name;
        return false;
    };
    error.clear();
    bool ok = sym("RunQueueBits", g_sym.RunQueueBits) & sym("InterruptHandlerTable", g_sym.InterruptHandlerTable) &
              sym("OSDisableScheduler", g_sym.OSDisableScheduler) & sym("OSEnableScheduler", g_sym.OSEnableScheduler) &
              sym("__OSReschedule", g_sym.OSReschedule) &
              sym("DecrementerExceptionCallback", g_sym.DecrementerExceptionCallback) &
              imp("OSSleepThread", g_imp.OSSleepThread) & imp("OSInitContext", g_imp.OSInitContext) &
              imp("__OSSetInterruptHandler", g_imp.__OSSetInterruptHandler) &
              imp("KPADSetConnectCallback", g_imp.KPADSetConnectCallback) &
              imp("WPADSetExtensionCallback", g_imp.WPADSetExtensionCallback);
    if (!ok) {
        error = std::string("the recompiled ") + p.name + " code lacks: " + error;
        return false;
    }
    g_module = &m;
    log("game", "%s (%s), module %s: %u functions, code %08X-%08X", p.name, p.id, m.name, m.func_count, m.code_base,
        m.code_base + m.code_size);
    return true;
}

const Profile& profile() { return *g_profile; }
const PPCModule& module() { return *g_module; }
bool selected() { return g_profile != nullptr; }

}  // namespace rt::game
