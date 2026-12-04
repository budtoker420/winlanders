// SPDX-License-Identifier: GPL-2.0-or-later
// Interrupt delivery.
//
// Recompiled code cannot be pre-empted at arbitrary instructions, so interrupts are
// delivered at safe points: whenever the guest (re-)enables MSR[EE]. That happens
// constantly (every OSRestoreInterrupts), which keeps latency low.
//
// Delivery mirrors the SDK's __OSDispatchInterrupt:
//   OSDisableScheduler(); handler(irq, ctx); OSEnableScheduler(); __OSReschedule();
// The interrupted register state is saved/restored around it, so it is transparent.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")

#include <algorithm>
#include <vector>

#include "ui/menu.h"
#include "game.h"
#include "gx.h"
#include "video/video.h"
#include "rt.h"
#include <bit>
#include "config.h"

namespace rt {
void bind_context_to_current(uint32_t guest_ctx);  // hle_thread.cpp
bool& irq_guard();                                 // hle_thread.cpp (per fiber)

namespace {

constexpr uint32_t kMsrEE = 0x8000;
constexpr uint32_t kCurrentContext = 0x800000D4;
constexpr uint32_t kCurrentThread = 0x800000E4;

uint64_t g_dec_deadline = 0;
bool g_dec_armed = false;
uint64_t g_next_vi = 0;
HANDLE g_wake = nullptr;    // signalled when another thread raises an interrupt line
uint64_t g_next_poll = 0;  // irq_safe_point: earliest time anything can be due (0 = check now)
uint64_t g_vi_count = 0;

// PI line -> OS interrupt number (__OS_INTERRUPT_*).
int os_irq_for(PiIrq pi) {
    switch (pi) {
    case PI_MEM: return 4;
    case PI_DSP: return 7;   // DSP_DSP (AI-DMA/ARAM refinement later)
    case PI_AI: return 8;
    case PI_EXI: return 9;   // EXI_0_EXI
    case PI_CP: return 17;
    case PI_PE_TOKEN: return 18;
    case PI_PE_FINISH: return 19;
    case PI_SI: return 20;
    case PI_DI: return 21;
    case PI_RSW: return 22;
    case PI_ERROR: return 23;
    case PI_VI: return 24;
    case PI_DEBUG: return 25;
    case PI_HSP: return 26;
    case PI_IPC: return 27;  // PI_ACR on Wii
    }
    return -1;
}

uint32_t handler_for(int os_irq) {
    uint32_t table = r32(rt::game::g_sym.InterruptHandlerTable);
    return table ? r32(table + os_irq * 4) : 0;
}

void poll_timers() {
    uint64_t now = timebase();
    uint64_t frame = vi_period();
    if (!g_next_vi) g_next_vi = now + frame;
    if (now >= g_next_vi && gpu::behind()) {
        // Rendering is behind: delay this retrace (like a busy Wii GPU delays the frame flip).
        // Re-check shortly; the game idles meanwhile and audio keeps running.
        g_next_vi = now + frame / 8;
    } else if (now >= g_next_vi) {
        g_next_vi += frame;
        if (now > g_next_vi + frame * 4) g_next_vi = now + frame;  // don't burst after a stall
        g_vi_count++;
        gpu::present(vi_xfb_addr());
        if (handler_for(24)) vi_retrace();
    }
    ios_poll();
    dsp_poll();
}

// Runs `body` as an interrupt: EE off, scheduler disabled, state restored afterwards.
template <class F>
void as_interrupt(PPCContext& ctx, F&& body) {
    PPCContext saved = ctx;
    irq_guard() = true;
    uint32_t c = r32(kCurrentContext);
    if (c) bind_context_to_current(c);
    ctx.msr &= ~kMsrEE;
    call(ctx, rt::game::g_sym.OSDisableScheduler);
    body(c);
    call(ctx, rt::game::g_sym.OSEnableScheduler);
    irq_guard() = false;
    call(ctx, rt::game::g_sym.OSReschedule);  // may switch fibers; we resume here later
    ctx = saved;
}

uint32_t g_irq_ctx = 0;
}  // namespace
struct GuestCall { uint32_t fn, a0, a1; uint64_t due; };
std::vector<GuestCall> g_guest_calls;
void queue_guest_call(uint32_t fn, uint32_t a0, uint32_t a1, uint32_t delay_ms) {
    g_guest_calls.push_back({fn, a0, a1, timebase() + (uint64_t)delay_ms * kTbHz / 1000});
    g_next_poll = 0;
}
uint32_t g_last_handler = 0; int g_last_irq = -1; bool g_in_handler = false;
namespace {
uint64_t g_stat_dec_writes = 0, g_stat_dec_fires = 0, g_stat_irq[32] = {}, g_stat_idle = 0;

}  // namespace

void irq_stats(FILE* o) {
    std::fprintf(o, "[irq-stats] dec writes %llu fires %llu (armed %d, in %lld ticks) | VI %llu | idle waits %llu | EE=%d\n",
                (unsigned long long)g_stat_dec_writes, (unsigned long long)g_stat_dec_fires, (int)g_dec_armed,
                (long long)((int64_t)g_dec_deadline - (int64_t)timebase()), (unsigned long long)g_vi_count,
                (unsigned long long)g_stat_idle, (int)((cur().msr & kMsrEE) != 0));
    for (int i = 0; i < 32; i++)
        if (g_stat_irq[i]) std::fprintf(o, "    OS irq %d delivered %llu\n", i, (unsigned long long)g_stat_irq[i]);
    auto& g = gx::stats();
    std::fprintf(o, "[gx-stats] fifo %llu bytes | draws %llu (%llu verts) | BP %llu | DL %llu | EFB copies %llu | tokens %llu | bad opcodes %llu | PE_CTRL %04X\n",
                (unsigned long long)g.fifo_bytes, (unsigned long long)g.draws, (unsigned long long)g.vertices,
                (unsigned long long)g.bp_writes, (unsigned long long)g.display_lists, (unsigned long long)g.efb_copies,
                (unsigned long long)g.tokens, (unsigned long long)g.bad_opcodes, hw_read(0xCC00100A, 2));
    std::fprintf(o, "[fifo] CP_CR %04X | PI base %08X end %08X wptr %08X | CP base %04X%04X rptr %04X%04X wptr %04X%04X\n",
                hw_read(0xCC000002, 2), hw_read(0xCC00300C, 4), hw_read(0xCC003010, 4), hw_read(0xCC003014, 4),
                hw_read(0xCC000022, 2), hw_read(0xCC000020, 2), hw_read(0xCC00003A, 2), hw_read(0xCC000038, 2),
                hw_read(0xCC000036, 2), hw_read(0xCC000034, 2));
}

bool in_irq() { return irq_guard(); }
uint32_t irq_context() { return g_irq_ctx; }

void dec_write(uint32_t v) {
    // DEC counts down at the timebase rate; the exception fires when it goes negative.
    g_stat_dec_writes++;
    int32_t ticks = (int32_t)v;
    g_dec_deadline = timebase() + (ticks > 0 ? (uint64_t)ticks : 0);
    g_next_poll = 0;
    g_dec_armed = true;
}

uint32_t dec_read() {
    int64_t left = (int64_t)g_dec_deadline - (int64_t)timebase();
    return (uint32_t)(int32_t)left;
}

void irq_init() {
    timeBeginPeriod(1);
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}
void irq_wake() {
    if (g_wake) SetEvent(g_wake);
}

// Safe points are extremely frequent; between timed events (decrementer, VI, audio DMA, IOS
// replies, queued guest calls) there is nothing to do unless an interrupt line is already up.
constexpr uint64_t kPollGranularity = kTbHz / 20000;  // 50 us

void irq_safe_point(PPCContext& ctx) {
    if (irq_guard() || !(ctx.msr & kMsrEE)) return;
    if (!pi_pending() && timebase() < g_next_poll) return;
    struct Rearm {
        ~Rearm() {
            uint64_t next = timebase() + kPollGranularity;
            if (g_dec_armed && g_dec_deadline < next) next = g_dec_deadline;
            if (g_next_vi && g_next_vi < next) next = g_next_vi;
            if (!g_guest_calls.empty() && g_guest_calls.front().due < next) next = g_guest_calls.front().due;
            if (uint64_t a = dsp_next_event(); a && a < next) next = a;
            g_next_poll = next;
        }
    } rearm;
    for (;;) {
        poll_timers();
        if (g_dec_armed && timebase() >= g_dec_deadline) {
            g_dec_armed = false;
            g_stat_dec_fires++;
            as_interrupt(ctx, [&](uint32_t c) {
                g_irq_ctx = c;
                g_last_handler = rt::game::g_sym.DecrementerExceptionCallback; g_in_handler = true;
                call(ctx, rt::game::g_sym.DecrementerExceptionCallback, 8 /* __OS_EXCEPTION_DECREMENTER */, c);
                g_in_handler = false;
                g_irq_ctx = 0;
            });
        }
        if (!g_guest_calls.empty() && timebase() >= g_guest_calls.front().due) {
            GuestCall gc = g_guest_calls.front();  // one per safe point, in order
            g_guest_calls.erase(g_guest_calls.begin());
            as_interrupt(ctx, [&](uint32_t) { call(ctx, gc.fn, gc.a0, gc.a1); });
        }
        for (int guard = 0; pi_pending() && guard < 32; guard++) {
            uint32_t bits = 0;
            for (int b = 0; b < 15; b++)
                if (hw_read(0xCC003000, 4) & hw_read(0xCC003004, 4) & (1u << b)) { bits = b; break; }
            PiIrq pi = (PiIrq)bits;
            int os = pi == PI_DSP ? dsp_os_irq() : os_irq_for(pi);
            uint32_t h = os >= 0 ? handler_for(os) : 0;
            if (!h) {  // nobody listening: drop the line so we don't spin
                log("irq", "PI irq %u (OS %d) has no handler; dropped", bits, os);
                pi_clear(pi);
                continue;
            }
            g_stat_irq[os]++;
            as_interrupt(ctx, [&](uint32_t c) {
                g_irq_ctx = c;
                g_last_handler = h; g_last_irq = os; g_in_handler = true;
                call(ctx, h, (uint32_t)os, c);
                g_in_handler = false;
                g_irq_ctx = 0;
            });
        }
        return;
    }
}

}  // namespace rt

// Inserted at SelectThread's idle spin (`while (RunQueueBits == 0) {}`, interrupts on):
// deliver what is due, then sleep on the host until the next timed event.
namespace rt {
uint64_t vi_period() {
#ifdef WL_HIGHFPS
    static const uint64_t p = kTbHz / (uint64_t)config::get().frame_rate;
    return p;
#else
    return kTbHz / 60;
#endif
}
}  // namespace rt

// Entry of the game's per-frame function (fn_8000B52C, r3 = the app object). The game paces
// itself to app+0x60 seconds per frame (1/60) and clamps gameplay dt to [0.5, 3.0] x that. The
// high-FPS build sets the target to 1/FrameRate each frame and scales the 3.0 so the game still
// only slows down below 20 fps. A no-op in the normal build.
void ppc_hook_frame_target(PPCContext& ctx, uint32_t) {
#ifdef WL_HIGHFPS
    using namespace rt;
    static const int rate = config::get().frame_rate;
    if (rate == 60) return;
    static bool patched = false;
    if (!patched && game::profile().dt_clamp_hi) {  // dt clamp upper factor: keep the cap at 1/20 s
        patched = true;
        w32(game::profile().dt_clamp_hi, std::bit_cast<uint32_t>((float)rate / 20.0f));
        log("fps", "frame-rate cap %d fps (game frame target 1/%d s, dt clamp 1/%d .. 1/20 s)", rate, rate, rate * 2);
    }
    uint32_t app = ctx.r[3];
    if (mem::is_ram(app + 0x60, 4)) w32(app + 0x60, std::bit_cast<uint32_t>(1.0f / (float)rate));
#else
    (void)ctx;
#endif
}

// The game's frame limiter (fn_8000B52C) busy-waits for a new retrace timestamp when a frame ran
// long. That loop has no other safe point, so without this the retrace interrupt it waits for
// could never be delivered (a freeze once the VI is held back while rendering catches up).
void ppc_hook_frame_wait(PPCContext& ctx, uint32_t) {
    rt::irq_safe_point(ctx);
    rt::menu::pause_point();  // in-game menu open: the game holds here, between frames
}

void ppc_hook_idle(PPCContext& ctx, uint32_t) {
    using namespace rt;
    irq_safe_point(ctx);
    menu::pause_point();
    if (r32(rt::game::g_sym.RunQueueBits) != 0) return;
    uint64_t now = timebase();
    uint64_t next = g_next_vi;
    if (g_dec_armed && g_dec_deadline < next) next = g_dec_deadline;
    if (uint64_t a = dsp_next_event(); a && a < next) next = a;  // audio DMA every 3 ms
    g_stat_idle++;
    if (next > now) {
        ProfScope prof(g_prof.idle);
        gpu::flush();  // the GPU may be what we are waiting for
        // Sleep until the next timed event, or until another thread raises an interrupt line.
        uint64_t q0 = qpc();
        WaitForSingleObject(g_wake, (DWORD)std::min<uint64_t>((next - now) * 1000 / kTbHz, 16));
        g_idle_qpc.fetch_add(qpc() - q0, std::memory_order_relaxed);
    }
}

namespace rt {
std::atomic<uint64_t> g_idle_qpc{0};
void irq_stats_unused() {}

}  // namespace rt
