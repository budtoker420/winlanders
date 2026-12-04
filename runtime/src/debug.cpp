// SPDX-License-Identifier: GPL-2.0-or-later
// Hang diagnosis: when the guest stops producing log output, sample the game thread's
// host stack and translate each frame back to the guest function it belongs to.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "ui/menu.h"
#include "video/video.h"
#include "rt.h"
#include "game.h"

namespace rt {
void irq_stats(FILE* o);
void thread_stats(FILE* o);
std::atomic<uint64_t> g_log_progress{0};
HANDLE g_graphics_thread = nullptr;  // set by the graphics thread (profiler, stall reports)

namespace {

struct HostFn {
    uintptr_t host;
    uint32_t guest;
};
std::vector<HostFn> g_host_fns;  // sorted by host address
std::map<uint32_t, const char*> g_names;
HANDLE g_game_thread = nullptr;

std::string describe(uintptr_t rip) {
    auto it = std::upper_bound(g_host_fns.begin(), g_host_fns.end(), rip,
                               [](uintptr_t v, const HostFn& f) { return v < f.host; });
    if (it == g_host_fns.begin()) return "?";
    --it;
    if (rip - it->host > 0x40000) return "(runtime)";
    char buf[128];
    auto n = g_names.find(it->guest);
    std::snprintf(buf, sizeof buf, "%08X %s", it->guest, n != g_names.end() ? n->second : "");
    return buf;
}

std::vector<uintptr_t> unwind(CONTEXT c) {
    std::vector<uintptr_t> frames;
    for (int i = 0; i < 40 && c.Rip; i++) {
        frames.push_back(c.Rip);
        DWORD64 image = 0;
        auto* fe = RtlLookupFunctionEntry(c.Rip, &image, nullptr);
        if (!fe) {
            c.Rip = *(DWORD64*)c.Rsp;
            c.Rsp += 8;
            continue;
        }
        void* handler_data;
        DWORD64 establisher;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, c.Rip, fe, &c, &handler_data, &establisher, nullptr);
    }
    return frames;
}

std::vector<uintptr_t> sample_stack(HANDLE thread);
std::vector<uintptr_t> sample_stack() { return sample_stack(g_game_thread); }
std::vector<uintptr_t> sample_stack(HANDLE g_game_thread) {  // (parameter shadows: any thread)
    // Allocate BEFORE suspending: if the target thread holds the heap lock while suspended, any
    // allocation here would deadlock both threads (the game appears frozen).
    std::vector<uintptr_t> frames;
    if (!g_game_thread || SuspendThread(g_game_thread) == (DWORD)-1) return frames;
    // While the thread is suspended: no allocations (fixed buffer only).
    uintptr_t buf[40];
    int n = 0;
    CONTEXT c{};
    c.ContextFlags = CONTEXT_FULL;
    if (GetThreadContext(g_game_thread, &c)) {
        for (; n < 40 && c.Rip; n++) {
            buf[n] = c.Rip;
            DWORD64 image = 0;
            auto* fe = RtlLookupFunctionEntry(c.Rip, &image, nullptr);
            if (!fe) {  // leaf
                c.Rip = *(DWORD64*)c.Rsp;
                c.Rsp += 8;
                continue;
            }
            void* handler_data;
            DWORD64 establisher;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, c.Rip, fe, &c, &handler_data, &establisher, nullptr);
        }
    }
    ResumeThread(g_game_thread);
    frames.assign(buf, buf + n);
    return frames;
}

// Graphics thread state for stall reports: its host call stack (symbol names from the PDB) and
// the FIFO / present queue between the threads.
std::string host_symbol(uintptr_t a) {
    static bool init = false;
    HANDLE proc = GetCurrentProcess();
    if (!init) {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        SymInitialize(proc, nullptr, TRUE);
        init = true;
    }
    char buf[sizeof(SYMBOL_INFO) + 256];
    auto* si = (SYMBOL_INFO*)buf;
    si->SizeOfStruct = sizeof(SYMBOL_INFO);
    si->MaxNameLen = 255;
    DWORD64 disp = 0;
    if (SymFromAddr(proc, a, &disp, si)) return si->Name;
    char b[32];
    std::snprintf(b, sizeof b, "%p", (void*)a);
    return b;
}
void graphics_report() {
    if (!g_graphics_thread) return;
    std::printf("[watchdog] graphics thread: %s\n", gpu::debug_state().c_str());
    auto f = sample_stack(g_graphics_thread);
    std::printf("[watchdog] graphics thread stack (innermost first):\n");
    std::string prev;
    for (size_t i = 0; i < f.size() && i < 24; i++) {
        std::string d = host_symbol(f[i] - (i ? 1 : 0));
        if (d != prev) std::printf("    %s\n", d.c_str());
        prev = d;
    }
}

void watchdog() {
    uint64_t last = 0;
    int quiet = 0;
    for (;;) {
        Sleep(1000);
        uint64_t now = g_log_progress.load() + video::frames_presented();  // log lines or shown frames
        if (now != last || rt::menu::is_open()) { last = now; quiet = 0; continue; }  // paused in the menu: not a hang
        if (++quiet != 4) continue;  // report once per stall
        std::map<std::string, int> hist;
        std::vector<uintptr_t> stack;
        for (int s = 0; s < 20; s++) {
            auto f = sample_stack();
            if (f.empty()) continue;
            if (s == 0) stack = f;
            hist[describe(f[0])]++;
            Sleep(20);
        }
        std::printf("[watchdog] no output for 4s. Innermost frames over 20 samples:\n");
        for (auto& [k, v] : hist) std::printf("    %2d  %s\n", v, k.c_str());
        std::printf("[watchdog] guest call stack (innermost first):\n");
        std::string prev;
        for (size_t i = 0; i < stack.size(); i++) {
            std::string d = describe(stack[i] - (i ? 1 : 0));  // return addresses: look up the call site
            if (d != prev && d != "?") std::printf("    %s\n", d.c_str());
            prev = d;
        }
        graphics_report();
        irq_stats(stdout);
        thread_stats(stdout);
        std::fflush(stdout);
    }
}

}  // namespace

void recent_log(FILE* o);

void capture_diagnostics(const char* dir) {
    std::string path = std::string(dir) + "/state.txt";
    FILE* o = std::fopen(path.c_str(), "w");
    if (!o) return;
    std::fprintf(o, "== guest threads (at capture end)\n");
    thread_stats(o);
    std::fprintf(o, "\n== audio\n%s\n", audio_health().c_str());
    std::fprintf(o, "\n== interrupts / GX\n");
    irq_stats(o);
    std::fprintf(o, "\n== recent log (oldest first)\n");
    recent_log(o);
    std::fclose(o);
    // Profile the game thread for ~2 s: inclusive counts per guest function, plus the hottest stacks.
    std::thread([path] {
        std::map<std::string, int> incl, self, stacks;
        const int kSamples = 400;
        for (int s = 0; s < kSamples; s++) {
            auto f = sample_stack();
            Sleep(5);
            if (f.empty()) continue;
            std::vector<std::string> names;
            std::string prev, key;
            for (size_t i = 0; i < f.size(); i++) {
                std::string d = describe(f[i] - (i ? 1 : 0));
                if (d == prev || d == "?") continue;
                prev = d;
                names.push_back(d);
            }
            if (names.empty()) continue;
            self[names[0]]++;
            std::set<std::string> seen;
            for (auto& n : names)
                if (seen.insert(n).second) incl[n]++;
            for (size_t i = 0; i < names.size() && i < 14; i++) key += "    " + names[i] + "\n";
            stacks[key]++;
        }
        FILE* o = std::fopen(path.c_str(), "a");
        if (!o) return;
        auto sorted = [](std::map<std::string, int>& m) {
            std::vector<std::pair<int, std::string>> v;
            for (auto& [k, c] : m) v.push_back({c, k});
            std::sort(v.rbegin(), v.rend());
            return v;
        };
        auto top = [&](std::map<std::string, int>& m, size_t n, const char* title) {
            auto v = sorted(m);
            std::fprintf(o, "\n== %s (%d samples)\n", title, kSamples);
            for (size_t i = 0; i < v.size() && i < n; i++) std::fprintf(o, "%4d  %s\n", v[i].first, v[i].second.c_str());
        };
        top(incl, 100, "game thread profile, inclusive");
        top(self, 30, "game thread profile, innermost");
        auto v = sorted(stacks);
        std::fprintf(o, "\n== hottest stacks (innermost first)\n");
        for (size_t i = 0; i < v.size() && i < 8; i++) std::fprintf(o, "-- %d samples\n%s", v[i].first, v[i].second.c_str());
        std::fclose(o);
    }).detach();
}

void dump_guest_stack(void* host_context) {
    std::fprintf(stderr, "  guest call stack (innermost first):\n");
    std::string prev;
    auto frames = unwind(*(CONTEXT*)host_context);
    for (size_t i = 0; i < frames.size(); i++) {
        std::string d = describe(frames[i] - (i ? 1 : 0));
        if (d != prev && d != "?") std::fprintf(stderr, "    %s\n", d.c_str());
        prev = d;
    }
}

void hostprof_start();
void watch_start();
void debug_init() {
    for (const PPCFuncMapping* m = game::module().mappings; m->host; m++) g_host_fns.push_back({(uintptr_t)m->host, m->guest});
    std::sort(g_host_fns.begin(), g_host_fns.end(), [](auto& a, auto& b) { return a.host < b.host; });
    for (const PPCFuncName* n = game::module().names; n->name; n++) g_names[n->guest] = n->name;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_game_thread, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);
    std::thread(watchdog).detach();
    hostprof_start();
    watch_start();
}

}  // namespace rt

// Generic trace point (recomp/hooks.txt: "ADDR ppc_hook_trace"): logs the first hits of each address
// with the argument registers and the return address.
void ppc_hook_trace(PPCContext& ctx, uint32_t pc) {
    static std::map<uint32_t, int> hits;
    int n = ++hits[pc];
    if (n <= 6 || n == 100 || n == 10000)
        rt::log("trace", "%08X hit %d: r3=%08X r4=%08X r5=%08X r6=%08X lr=%08X", pc, n, ctx.r[3], ctx.r[4], ctx.r[5],
                ctx.r[6], ctx.lr);
}

// ---- host-level sampling profiler: WL_HOSTPROF=start_s,duration_s ----
// Samples the game thread every ~1 ms and writes hostprof.txt with the hottest host functions
// (resolved through the PDB), so time spent in the runtime itself can be attributed.
namespace rt {
std::atomic<bool> g_hostprof_busy{false};
void set_graphics_thread() {
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_graphics_thread, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);
}

// Samples the game thread and the graphics thread for `dur` seconds after `start` seconds.
void hostprof_run(double start, double dur) {
    if (g_hostprof_busy.exchange(true)) return;  // one profile at a time
    log("prof", "host profile: recording %.0f s -> hostprof.txt", dur);
    std::thread([start, dur] {
        Sleep((DWORD)(start * 1000));
        HANDLE proc = GetCurrentProcess();
        static bool sym = false;
        if (!sym) {
            SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
            SymInitialize(proc, nullptr, TRUE);
            sym = true;
        }
        struct Prof { std::map<uintptr_t, int> self, incl; int total = 0; } game, gfx;
        auto func_of = [&](uintptr_t a) -> uintptr_t {
            char buf[sizeof(SYMBOL_INFO) + 256];
            auto* si = (SYMBOL_INFO*)buf;
            si->SizeOfStruct = sizeof(SYMBOL_INFO);
            si->MaxNameLen = 255;
            DWORD64 disp = 0;
            return SymFromAddr(proc, a, &disp, si) ? (uintptr_t)si->Address : a;
        };
        std::map<uintptr_t, uintptr_t> cache;
        auto fn = [&](uintptr_t a) { auto it = cache.find(a); if (it != cache.end()) return it->second; return cache[a] = func_of(a); };
        auto take = [&](Prof& p, HANDLE t) {
            auto f = sample_stack(t);
            if (f.empty()) return;
            p.total++;
            p.self[fn(f[0])]++;
            std::set<uintptr_t> seen;
            for (size_t i = 0; i < f.size() && i < 12; i++) {
                uintptr_t x = fn(f[i] - (i ? 1 : 0));
                if (seen.insert(x).second) p.incl[x]++;
            }
        };
        uint64_t end = GetTickCount64() + (uint64_t)(dur * 1000);
        while (GetTickCount64() < end) {
            take(game, g_game_thread);
            take(gfx, g_graphics_thread);
            Sleep(1);
        }
        FILE* o = std::fopen("hostprof.txt", "w");
        if (!o) { g_hostprof_busy = false; return; }
        auto name = [&](uintptr_t a) {
            char buf[sizeof(SYMBOL_INFO) + 256];
            auto* si = (SYMBOL_INFO*)buf;
            si->SizeOfStruct = sizeof(SYMBOL_INFO);
            si->MaxNameLen = 255;
            DWORD64 disp = 0;
            if (SymFromAddr(proc, a, &disp, si)) return std::string(si->Name);
            char b[32];
            std::snprintf(b, sizeof b, "%p", (void*)a);
            return std::string(b);
        };
        auto dump = [&](Prof& p, std::map<uintptr_t, int>& m, const char* title, int n) {
            std::vector<std::pair<int, uintptr_t>> v;
            for (auto& [k, c] : m) v.push_back({c, k});
            std::sort(v.rbegin(), v.rend());
            std::fprintf(o, "== %s (%d samples)\n", title, p.total);
            for (int i = 0; i < n && i < (int)v.size(); i++)
                std::fprintf(o, "%6.1f%%  %s\n", 100.0 * v[i].first / std::max(1, p.total), name(v[i].second).c_str());
            std::fprintf(o, "\n");
        };
        dump(gfx, gfx.self, "GRAPHICS thread, self time", 40);
        dump(gfx, gfx.incl, "GRAPHICS thread, inclusive (12 frames deep)", 40);
        dump(game, game.self, "GAME thread, self time", 30);
        dump(game, game.incl, "GAME thread, inclusive (12 frames deep)", 30);
        std::fclose(o);
        log("prof", "host profile written to hostprof.txt (%d game / %d graphics samples)", game.total, gfx.total);
        g_hostprof_busy = false;
    }).detach();
}

void hostprof_start() {  // WL_HOSTPROF=start_s,duration_s
    const char* e = std::getenv("WL_HOSTPROF");
    if (!e) return;
    double start = std::atof(e), dur = 20;
    if (const char* c = std::strchr(e, ',')) dur = std::atof(c + 1);
    hostprof_run(start, dur);
}
}  // namespace rt

// ---- memory write-watch: WL_WATCH=addr,len[,start_s[,dur_s]] (hex addr/len, guest virtual) ----
// Write-protects the guest range (both cached and uncached aliases), and for every write that
// faults records the writer (guest function + call stack, or host symbol) before letting the
// write through with a single-step. Report: watch.txt.
namespace rt {
namespace {
struct WatchState {
    uintptr_t lo[2] = {}, hi[2] = {};
    std::atomic<bool> on{false};
    std::map<std::string, uint64_t> writers;   // innermost function -> writes
    std::map<std::string, std::string> stacks;  // innermost function -> first call stack
    std::mutex mu;
    uint64_t hits = 0;
} g_watch;
thread_local uintptr_t t_rearm = 0;

void watch_protect(bool ro) {
    for (int i = 0; i < 2; i++) {
        if (!g_watch.lo[i]) continue;
        DWORD old;
        VirtualProtect((void*)g_watch.lo[i], g_watch.hi[i] - g_watch.lo[i], ro ? PAGE_READONLY : PAGE_READWRITE, &old);
    }
}

LONG CALLBACK watch_handler(EXCEPTION_POINTERS* ep) {
    auto* r = ep->ExceptionRecord;
    if (r->ExceptionCode == EXCEPTION_SINGLE_STEP && t_rearm) {
        DWORD old;
        if (g_watch.on) VirtualProtect((void*)t_rearm, 4096, PAGE_READONLY, &old);
        t_rearm = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->ExceptionInformation[0] != 1) return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t a = (uintptr_t)r->ExceptionInformation[1];
    bool ours = false;
    for (int i = 0; i < 2; i++) ours |= g_watch.lo[i] && a >= g_watch.lo[i] && a < g_watch.hi[i];
    if (!ours) return EXCEPTION_CONTINUE_SEARCH;
    {
        std::lock_guard<std::mutex> lk(g_watch.mu);
        g_watch.hits++;
        std::string inner = describe((uintptr_t)ep->ContextRecord->Rip);
        uint64_t& n_inner = g_watch.writers[inner];
        if (n_inner++ == 0) {  // first write by this function: keep one full call stack
            auto frames = unwind(*ep->ContextRecord);
            std::string key, prev;
            int n = 0;
            for (size_t i = 0; i < frames.size() && n < 9; i++) {
                std::string d = describe(frames[i] - (i ? 1 : 0));
                if (d == prev || d == "?") continue;
                prev = d;
                key += (n++ ? " <- " : "") + d;
            }
            g_watch.stacks[inner] = key;
        }
    }
    uintptr_t page = a & ~(uintptr_t)4095;
    DWORD old;
    VirtualProtect((void*)page, 4096, PAGE_READWRITE, &old);
    t_rearm = page;
    ep->ContextRecord->EFlags |= 0x100;  // trap flag: re-protect after this one instruction
    return EXCEPTION_CONTINUE_EXECUTION;
}
}  // namespace

void watch_start() {
    const char* e = std::getenv("WL_WATCH");
    if (!e) return;
    uint32_t addr = (uint32_t)std::strtoul(e, nullptr, 16), len = 0x1000;
    double start = 0, dur = 20;
    if (const char* c = std::strchr(e, ',')) {
        len = (uint32_t)std::strtoul(c + 1, nullptr, 16);
        if ((c = std::strchr(c + 1, ','))) {
            start = std::atof(c + 1);
            if ((c = std::strchr(c + 1, ','))) dur = std::atof(c + 1);
        }
    }
    uint32_t phys = addr & 0x1FFFFFFFu;
    uint32_t views[2] = {phys | 0x80000000u, phys | 0xC0000000u};  // cached / uncached aliases
    for (int i = 0; i < 2; i++) {
        g_watch.lo[i] = ((uintptr_t)mem::base() + views[i]) & ~(uintptr_t)4095;
        g_watch.hi[i] = ((uintptr_t)mem::base() + views[i] + len + 4095) & ~(uintptr_t)4095;
    }
    AddVectoredExceptionHandler(1, watch_handler);
    std::thread([start, dur, addr, len] {
        Sleep((DWORD)(start * 1000));
        log("watch", "watching writes to %08X..%08X for %.0f s", addr, addr + len, dur);
        g_watch.on = true;
        watch_protect(true);
        Sleep((DWORD)(dur * 1000));
        g_watch.on = false;
        watch_protect(false);
        std::lock_guard<std::mutex> lk(g_watch.mu);
        std::vector<std::pair<uint64_t, std::string>> v;
        for (auto& [k, n] : g_watch.writers) v.push_back({n, k});
        std::sort(v.rbegin(), v.rend());
        if (FILE* o = std::fopen("watch.txt", "w")) {
            std::fprintf(o, "writes to %08X..%08X: %llu writes\n", addr, addr + len,
                         (unsigned long long)g_watch.hits);
            for (auto& [n, k] : v)
                std::fprintf(o, "%10llu  %s\n            stack: %s\n", (unsigned long long)n, k.c_str(), g_watch.stacks[k].c_str());
            std::fclose(o);
        }
        log("watch", "write-watch report: watch.txt (%llu writes)", (unsigned long long)g_watch.hits);
    }).detach();
}
}  // namespace rt
