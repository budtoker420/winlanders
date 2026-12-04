// SPDX-License-Identifier: GPL-2.0-or-later
// Graphics on its own thread ("dual core").
//
// The game thread only appends GX FIFO bytes to a large ring; the graphics thread parses them
// (vertex decode, transform, D3D11) in order. VI presents are queued as events tagged with the
// ring position they follow, so each present shows exactly what had been submitted before it.
//
// Synchronisation with the game happens the way it does on hardware: the game waits for the GPU
// through PE "draw done" / token interrupts, which the graphics thread raises when it actually
// reaches those commands (pi_raise is atomic and wakes the idle game thread).
//
// WL_GPU_THREAD=0 runs everything on the game thread as before.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include "rt.h"
#include "config.h"
#include "gx.h"
#include "video/video.h"

namespace rt::gx {
void fifo_data(const uint8_t* p, size_t n);
}

namespace rt::gpu {
namespace {

constexpr uint64_t kRing = 64ull << 20;  // bytes of FIFO data in flight (power of two)
constexpr uint64_t kPublishEvery = 4096;
// VI presents the game may queue before it waits (~33 ms, whatever the VI rate).
// How far (in VI frames) the graphics thread may lag the game. Counted in frames, not time: the game
// rebuilds display lists and vertex data in RAM per frame (double-buffered), and the graphics thread
// reads them from RAM when it gets there. A lag of more than 2 frames lets the game overwrite them
// first (seen at 120 fps on the save-load screen: FIFO desync, then a hang).
int max_frames_ahead() { return 2; }

bool g_enabled = false;
uint8_t* g_ring = nullptr;
std::atomic<uint64_t> g_head{0};  // consumed by the graphics thread
std::atomic<uint64_t> g_tail{0};  // published by the game thread
std::atomic<bool> g_gx_waiting{false};  // graphics thread is (about to be) asleep: publish must wake it
uint64_t g_head_seen = 0;               // game thread: last g_head read (free space without touching its cache line)
uint64_t g_wpos = 0;              // game thread: written, maybe not yet published
HANDLE g_work = nullptr;          // graphics thread wake-up

struct Present { uint64_t pos; uint32_t addr; };
std::mutex g_ev_mu;
std::deque<Present> g_presents;
std::atomic<int> g_presents_pending{0};

void graphics_main() {
    set_graphics_thread();
    uint64_t head = 0;
    for (;;) {
        uint64_t tail = g_tail.load(std::memory_order_acquire);
        Present ev{};
        bool has_ev = false;
        {
            std::lock_guard<std::mutex> lk(g_ev_mu);
            if (!g_presents.empty()) { ev = g_presents.front(); has_ev = true; }
        }
        uint64_t limit = has_ev ? std::min(tail, ev.pos) : tail;
        if (head < limit) {
            while (head < limit) {  // at most two spans (ring wrap)
                uint64_t off = head & (kRing - 1);
                uint64_t n = std::min(limit - head, kRing - off);
                n = std::min<uint64_t>(n, 1u << 20);  // bounded chunks keep presents responsive
                gx::fifo_data(g_ring + off, (size_t)n);
                head += n;
                gx::vertex_drain();  // vertex arrays read by queued jobs stay untouched until the game sees this
                g_head.store(head, std::memory_order_release);
            }
            continue;
        }
        if (has_ev && head >= ev.pos) {
            {
                std::lock_guard<std::mutex> lk(g_ev_mu);
                g_presents.pop_front();
            }
            video::vi_present(ev.addr, true);  // counted: present_done() when it is shown
            continue;
        }
        g_gx_waiting.store(true);
        if (g_tail.load() == tail) WaitForSingleObject(g_work, 2);  // nothing new published meanwhile
        g_gx_waiting.store(false);
    }
}

void publish() {
    if (g_wpos == g_tail.load(std::memory_order_relaxed)) return;
    g_tail.store(g_wpos);
    if (g_gx_waiting.load()) SetEvent(g_work);  // only when the graphics thread sleeps
}

}  // namespace

bool enabled() { return g_enabled; }

std::string debug_state() {
    char b[200];
    std::snprintf(b, sizeof b, "presents pending %d, FIFO written %llu published %llu consumed %llu",
                  g_presents_pending.load(), (unsigned long long)g_wpos, (unsigned long long)g_tail.load(),
                  (unsigned long long)g_head.load());
    return b;
}

void start() {
    const char* e = std::getenv("WL_GPU_THREAD");
    bool on = e ? *e != '0' : config::get().gpu_thread;
    if (!on) {
        log("gpu", "graphics on the game thread (GpuThread = false)");
        return;
    }
    g_ring = (uint8_t*)VirtualAlloc(nullptr, kRing, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    g_work = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_ring || !g_work) {
        log("gpu", "graphics thread unavailable: running graphics on the game thread");
        return;
    }
    g_enabled = true;
    std::thread(graphics_main).detach();
    log("gpu", "graphics running on its own thread");
}

// Game thread: append FIFO bytes (big-endian value, `size` bytes).
void push_block(const uint8_t* p, size_t n) {
    if (g_wpos + n - g_head_seen > kRing) {  // maybe full: look at the real consumer position
        g_head_seen = g_head.load(std::memory_order_acquire);
        if (g_wpos + n - g_head_seen > kRing) {  // ring full: let the GPU drain
            publish();
            while (g_wpos + n - (g_head_seen = g_head.load(std::memory_order_acquire)) > kRing) Sleep(0);
        }
    }
    size_t at = g_wpos & (kRing - 1), first = std::min<size_t>(n, kRing - at);
    std::memcpy(&g_ring[at], p, first);
    if (first < n) std::memcpy(&g_ring[0], p + first, n - first);
    g_wpos += n;
    if (g_wpos - g_tail.load(std::memory_order_relaxed) >= kPublishEvery) publish();
}

void push(uint32_t v, int size) {
    if (g_wpos + 4 - g_head_seen > kRing) {  // maybe full: look at the real consumer position
        g_head_seen = g_head.load(std::memory_order_acquire);
        if (g_wpos + 4 - g_head_seen > kRing) {  // ring full: let the GPU drain
            publish();
            while (g_wpos + 4 - (g_head_seen = g_head.load(std::memory_order_acquire)) > kRing) Sleep(0);
        }
    }
    size_t at = g_wpos & (kRing - 1);
    if (at + (size_t)size <= kRing) {  // usual case: one big-endian store
        if (size == 4) { uint32_t x = _byteswap_ulong(v); std::memcpy(&g_ring[at], &x, 4); }
        else if (size == 2) { uint16_t x = _byteswap_ushort((uint16_t)v); std::memcpy(&g_ring[at], &x, 2); }
        else g_ring[at] = (uint8_t)v;
        g_wpos += size;
    } else {
        for (int i = size - 1; i >= 0; i--) g_ring[(g_wpos++) & (kRing - 1)] = (uint8_t)(v >> (i * 8));
    }
    if (g_wpos - g_tail.load(std::memory_order_relaxed) >= kPublishEvery) publish();
}

// Game thread: make everything written so far visible to the graphics thread.
void flush() {
    wgp_flush();
    if (g_enabled) publish();
}

// Game thread: wait until the graphics thread has processed everything submitted so far. Used
// when the game reads GPU progress (PE draw-sync token, PE status, CP status): on hardware those
// reflect commands the GPU has long finished, and the game may skip work (e.g. a render-to-texture
// result) if the GPU looks behind.
void sync() {
    wgp_flush();
    if (!g_enabled) return;
    publish();
    ProfScope prof(g_prof.sync);
    g_prof.syncs++;
    for (int spins = 0; g_head.load(std::memory_order_acquire) < g_wpos; spins++) {
        if (spins < 64) YieldProcessor();
        else Sleep(0);
    }
}

// Game thread, at each VI retrace: present `xfb_addr` once the GPU has caught up to this point.
void present(uint32_t xfb_addr) {
    wgp_flush();
    if (!g_enabled) {
        video::vi_present(xfb_addr);
        return;
    }
    publish();
    {
        std::lock_guard<std::mutex> lk(g_ev_mu);
        g_presents.push_back({g_wpos, xfb_addr});
    }
    g_presents_pending.fetch_add(1);
    SetEvent(g_work);
}

// The graphics thread is more than ~2 frames behind. The VI then holds back the next retrace (the
// game waits for it in its idle loop, where audio and other interrupts keep being serviced) rather
// than blocking the game thread here, which starved the 3 ms audio frames whenever rendering lagged.
void present_done() { g_presents_pending.fetch_sub(1); }

bool behind() {
    static const int ahead = max_frames_ahead();
    return g_enabled && g_presents_pending.load() >= ahead;
}

}  // namespace rt::gpu
