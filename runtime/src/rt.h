// SPDX-License-Identifier: GPL-2.0-or-later
// Shared runtime internals.
#pragma once
#include <intrin.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <atomic>
#include <string>

#include <ppc/context.h>
#include "memory.h"

namespace rt {

[[noreturn]] void fatal(const char* fmt, ...);
void log(const char* tag, const char* fmt, ...);
// Host sampling profiler (debug.cpp): profile game + graphics threads for `dur` s -> hostprof.txt.
void hostprof_run(double start, double dur);
void set_graphics_thread();  // called once by the graphics thread

// Graphics thread (gpu_thread.cpp). When enabled, GX FIFO data and VI presents go through push()
// / present(); the game thread never touches GX state or Direct3D itself.
namespace gpu {
bool enabled();
void start();
void push(uint32_t v, int size);
void push_block(const uint8_t* p, size_t n);  // n bytes of FIFO data, in order
void flush();                    // publish pending FIFO data (before the game waits on the GPU)
void sync();                     // wait until the graphics thread has consumed everything submitted
void present(uint32_t xfb_addr); // queue a VI present after everything submitted so far
bool behind();                   // graphics thread too far behind: hold the next VI retrace
void present_done();             // a counted VI present was shown (render thread)
std::string debug_state();       // queue state for stall reports
}  // namespace gpu
void irq_wake();
// Write-gather pipe: send the bytes gathered so far (any MMIO access, GPU sync / present, idle).
void wgp_flush();
// Vertex worker (gx.cpp): jobs handed out by the graphics thread (plain counter, graphics thread only)
// and jobs finished by the worker. A batch submit needs every job issued before it was flushed.
extern uint64_t g_vjob_issued;
extern std::atomic<uint64_t> g_vjob_done;  // an interrupt line was raised from another thread: wake the idle game thread

// Frame-time breakdown (game thread), in QPC ticks; reported once per second by the video log.
struct Prof {
    uint64_t gx = 0, d3d = 0, copy = 0, present = 0, idle = 0, sync = 0, syncs = 0, draws = 0, verts = 0;
    uint64_t render = 0;  // render thread busy (Direct3D work)
};
extern Prof g_prof;
extern bool g_prof_on;  // WL_PROFILE: the timers cost real time, so they only run when asked for
uint64_t qpc();
double qpc_ms(uint64_t ticks);
struct ProfScope {
    uint64_t& acc;
    uint64_t t0;
    explicit ProfScope(uint64_t& a) : acc(a), t0(g_prof_on ? qpc() : 0) {}
    ~ProfScope() { if (g_prof_on) acc += qpc() - t0; }
};
// Fine-grained cycle counters (replay benchmark only: WL_CYC=1). Sections: see replay.cpp.
extern uint64_t g_cyc[16];
extern bool g_cyc_on;
struct CycScope {
    uint64_t& acc;
    uint64_t t0;
    explicit CycScope(uint64_t& a) : acc(a), t0(g_cyc_on ? __rdtsc() : 0) {}
    ~CycScope() { if (g_cyc_on) acc += __rdtsc() - t0; }
};
// AX microcode (audio.cpp): execute one command list (`size` bytes at guest address `addr`).
void ax_command_list(uint32_t addr, uint32_t size);
int audio_replay(const char* recording, const char* wav_out);  // --audio-replay (audio.cpp)
// Host audio: one AI DMA block (guest physical address, bytes of big-endian R/L s16) was played.
void audio_push(uint32_t guest_addr, uint32_t bytes);
void audio_pause();
// Audio health (always on): AX OUTPUT wrote a block (guest address); the DMA serviced a period `late`
// timebase ticks after its deadline. Summaries are logged every 5 s when something was off.
void audio_note_output(uint32_t lr_addr);
void audio_note_dma_late(uint64_t late_ticks);
std::string audio_health();  // last summary (F12 state.txt)
// Elastic AI DMA: the block at `addr` was mixed by AX since the DMA last latched it (or AX is not
// mixing at all right now); audio_note_latch records that the DMA latched it.
bool audio_block_fresh(uint32_t addr);
void audio_note_latch(uint32_t addr);
extern std::atomic<uint64_t> g_idle_qpc;  // game thread: host time spent idle-waiting (QPC ticks)  // game thread: stop host playback while the game is paused (resumes on the next blocks)
uint64_t dsp_next_event();  // hw.cpp: next AI DMA period boundary (timebase), 0 if idle
// Frame capture: write state.txt (game-thread profile, guest threads, recent log) into `dir`.
// Must be called on the game thread; the stack sampling runs on a helper thread.
void capture_diagnostics(const char* dir);

PPCContext& cur();  // context of the running guest thread (fiber)

// Guest memory helpers (big-endian).
inline uint32_t r32(uint32_t ea) { return ppc::raw_ld32(mem::base(), ea); }
inline uint16_t r16(uint32_t ea) { return (uint16_t)ppc::raw_ld16(mem::base(), ea); }
inline uint8_t r8(uint32_t ea) { return mem::base()[ea]; }
inline void w32(uint32_t ea, uint32_t v) { ppc::raw_st32(mem::base(), ea, v); }
inline void w16(uint32_t ea, uint32_t v) { ppc::raw_st16(mem::base(), ea, v); }
inline void w8(uint32_t ea, uint32_t v) { mem::base()[ea] = (uint8_t)v; }
inline uint8_t* ptr(uint32_t ea) { return mem::base() + ea; }
// Physical (as handed to hardware) -> cached virtual.
inline uint32_t p2v(uint32_t pa) { return pa | 0x80000000u; }

// Call a guest function at `addr` with up to 8 integer args; returns r3. Clobbers volatile regs like a real call.
uint32_t call(PPCContext& ctx, uint32_t addr, uint32_t a0 = 0, uint32_t a1 = 0, uint32_t a2 = 0, uint32_t a3 = 0);

// Timebase (60.75 MHz) since boot. Time spent paused (in-game menu) is excluded.
uint64_t timebase();
void timebase_skip(uint64_t ticks);  // hide `ticks` of wall time from the guest (after a pause)
// Emulated VI retrace period in timebase ticks (60 Hz; FrameRate in the high-FPS build).
uint64_t vi_period();
constexpr uint64_t kTbHz = 60750000;

// ---- hardware (hw.cpp) ----
uint32_t hw_read(uint32_t ea, int size);
void hw_write(uint32_t ea, uint32_t v, int size);

// PI interrupt sources (bit numbers in PI INTSR/INTMR).
enum PiIrq : uint32_t {
    PI_ERROR = 0, PI_RSW = 1, PI_DI = 2, PI_SI = 3, PI_EXI = 4, PI_AI = 5, PI_DSP = 6, PI_MEM = 7,
    PI_VI = 8, PI_PE_TOKEN = 9, PI_PE_FINISH = 10, PI_CP = 11, PI_DEBUG = 12, PI_HSP = 13, PI_IPC = 14,
};
void pi_raise(PiIrq irq);
void pi_clear(PiIrq irq);
bool pi_pending();  // any (cause & mask)
void vi_retrace();  // VI display interrupt 0 fired
uint32_t vi_xfb_addr();  // physical address of the XFB VI scans out
void dsp_poll();    // audio DMA timing
int dsp_os_irq();   // OS interrupt number for a pending DSP line
void ipc_update_irq();

// ---- interrupts (irq.cpp) ----
void irq_safe_point(PPCContext& ctx);  // deliver pending interrupts if MSR[EE]
void dec_write(uint32_t v);
uint32_t dec_read();
bool in_irq();
uint32_t irq_context();  // OSContext passed to the running handler (0 if none)
// Call a guest function (e.g. an SDK callback) from interrupt context at the next safe point.
void queue_guest_call(uint32_t fn, uint32_t a0, uint32_t a1, uint32_t delay_ms = 0);
void irq_init();

// ---- threads (hle_thread.cpp) ----
void threads_init(PPCContext* boot_ctx);
void debug_init();  // debug.cpp: hang watchdog

// ---- IOS (ios.cpp) ----
void ios_execute(uint32_t request_pa);
void ios_reply(uint32_t request_pa);  // hw.cpp: queue a finished request for the PPC
void ios_poll();  // deliver queued replies

}  // namespace rt
