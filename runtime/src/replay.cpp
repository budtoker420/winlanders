// SPDX-License-Identifier: GPL-2.0-or-later
// GX replay benchmark: `winlanders.exe --replay fifo_record.bin [passes]`.
// Loads a recording made with WL_FIFO_RECORD (console memory + GX state + GX commands) and feeds
// the commands through the renderer repeatedly, without the game, printing the time per pass.
// The same frames every time, so optimisations can be compared exactly.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <xmmintrin.h>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <timeapi.h>
#pragma comment(lib, "winmm.lib")

#include "gx.h"
#include "rt.h"
#include "video/video.h"

namespace rt::replay {

int run(const char* file, int passes) {
    FILE* f = std::fopen(file, "rb");
    if (!f) {
        log("replay", "cannot open %s", file);
        return 1;
    }
    char magic[8];
    std::vector<uint8_t> parts[5];  // GX state, MEM1, MEM2, GX commands, memory updates (newer recordings)
    bool ok = std::fread(magic, 1, 8, f) == 8 && std::memcmp(magic, "WLFIFO1", 7) == 0;
    for (int i = 0; i < 5 && ok; i++) {
        uint64_t n = 0;
        if (std::fread(&n, 8, 1, f) != 1) { ok = i == 4; break; }  // older recordings end after the commands
        parts[i].resize((size_t)n);
        ok = std::fread(parts[i].data(), 1, parts[i].size(), f) == parts[i].size();
    }
    std::fclose(f);
    // Memory updates: applied in front of the command at their offset (the game wrote vertex data and
    // matrices there during the recorded frames).
    struct Patch { uint64_t at; uint32_t va, n; size_t data; };
    std::vector<Patch> patches;
    for (size_t i = 0; i + 16 <= parts[4].size();) {
        Patch pt;
        std::memcpy(&pt.at, &parts[4][i], 8);
        std::memcpy(&pt.va, &parts[4][i + 8], 4);
        std::memcpy(&pt.n, &parts[4][i + 12], 4);
        pt.data = i + 16;
        if (pt.data + pt.n > parts[4].size()) break;
        patches.push_back(pt);
        i = pt.data + pt.n;
    }
    if (!ok) {
        log("replay", "%s is not a GX recording", file);
        return 1;
    }
    std::memcpy(mem::base() + 0x80000000u, parts[1].data(), std::min<size_t>(parts[1].size(), 24u << 20));
    std::memcpy(mem::base() + 0x90000000u, parts[2].data(), std::min<size_t>(parts[2].size(), 64u << 20));
    const auto& fifo = parts[3];
    log("replay", "%s: %zu bytes of GX commands, %zu memory updates, %d passes", file, fifo.size(), patches.size(), passes);
    g_prof_on = std::getenv("WL_PROFILE") != nullptr;  // per-pass GX/D3D split (the timers cost a little)
    if (const char* e = std::getenv("WL_HOSTPROF")) {  // sample this thread as the "graphics thread"
        timeBeginPeriod(1);  // 1 ms sampling
        set_graphics_thread();
        double start = std::atof(e), dur = 20;
        if (const char* c = std::strchr(e, ',')) dur = std::atof(c + 1);
        hostprof_run(start, dur);
    }
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    if (std::getenv("WL_FTZ")) _mm_setcsr(_mm_getcsr() | 0x8040);  // flush denormals to zero (experiment)
    std::vector<double> times;
    uint64_t tsc0 = __rdtsc(), wall0 = qpc();
    for (auto& c : g_cyc) c = 0;
    for (int pass = 0; pass < passes; pass++) {
        gx::load_state(parts[0].data(), parts[0].size());
        uint64_t draws0 = gx::stats().draws;
        g_prof = Prof{};
        LARGE_INTEGER t0, t1;
        QueryPerformanceCounter(&t0);
        if (patches.empty()) {
            gx::fifo_data(fifo.data(), fifo.size());
        } else {
            if (pass > 0) {  // each pass starts from the recorded memory again
                std::memcpy(mem::base() + 0x80000000u, parts[1].data(), std::min<size_t>(parts[1].size(), 24u << 20));
                std::memcpy(mem::base() + 0x90000000u, parts[2].data(), std::min<size_t>(parts[2].size(), 64u << 20));
            }
            size_t pos = 0;
            for (const Patch& pt : patches) {
                if (pt.at > pos && pt.at <= fifo.size()) {
                    gx::fifo_data(fifo.data() + pos, (size_t)pt.at - pos);
                    pos = (size_t)pt.at;
                    video::finish();  // earlier draws read their textures before the memory changes
                }
                if (mem::is_ram(pt.va, pt.n)) std::memcpy(mem::base() + pt.va, &parts[4][pt.data], pt.n);
            }
            if (pos < fifo.size()) gx::fifo_data(fifo.data() + pos, fifo.size() - pos);
        }
        video::vi_present(gx::last_xfb());
        static const bool pipelined = std::getenv("WL_REPLAY_PIPELINE") != nullptr;  // steady state: no drain per pass
        if (!pipelined) video::finish();
        QueryPerformanceCounter(&t1);
        double ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
        times.push_back(ms);
        uint64_t draws = gx::stats().draws - draws0;
        if (pass == 0) log("replay", "%llu vertices", (unsigned long long)(gx::stats().vertices));
        if (passes <= 20 || pass % 50 == 0) log("replay", "pass %2d: %7.2f ms | %llu draws, %.3f us/draw | GX %.2f ms, D3D %.2f ms, copies %.2f ms, present %.2f ms | render thread busy %.2f ms",
            pass, ms, (unsigned long long)draws, draws ? ms * 1000.0 / (double)draws : 0.0, qpc_ms(g_prof.gx - g_prof.d3d),
            qpc_ms(g_prof.d3d), qpc_ms(g_prof.copy), qpc_ms(g_prof.present), qpc_ms(g_prof.render));
    }
    if (g_cyc_on) {  // cycle sections, per pass
        double tsc_per_ms = (double)(__rdtsc() - tsc0) / qpc_ms(qpc() - wall0);
        const char* names[] = {"state build", "vertex transform", "vertex decode", "batch (video::draw)", "submit (incl. textures)", "  textures"};
        for (int i = 0; i < 6; i++) log("replay", "  %-24s %6.2f ms", names[i], g_cyc[i] / tsc_per_ms / passes);
        if (false) log("replay", "  lighting loop            %6.2f ms | light evaluations %llu, separate alpha sums %llu, attenuated %llu per pass", g_cyc[10] / tsc_per_ms / passes,
            (unsigned long long)(g_cyc[11] / passes), (unsigned long long)(g_cyc[12] / passes), (unsigned long long)(g_cyc[13] / passes));
        log("replay", "  submit: map+copy %.2f ms, tev cbuffer %.2f ms, DrawIndexed %.2f ms", g_cyc[10] / tsc_per_ms / passes, g_cyc[11] / tsc_per_ms / passes, g_cyc[12] / tsc_per_ms / passes);
        log("replay", "  state rebuilds %llu, D3D submits %llu per pass", (unsigned long long)(g_cyc[9] / passes), (unsigned long long)(g_cyc[8] / passes));
    }
    video::finish();
    if (std::getenv("WL_REPLAY_PIPELINE"))
        log("replay", "pipelined: %.2f ms per pass on average", qpc_ms(qpc() - wall0) / passes);
    std::sort(times.begin(), times.end());
    if (std::getenv("WL_HOSTPROF")) Sleep(3000);  // let the profiler write hostprof.txt
    log("replay", "median %.2f ms per pass (best %.2f, worst %.2f)", times[times.size() / 2], times.front(), times.back());
    std::fflush(stdout);
    return 0;
}

}  // namespace rt::replay
