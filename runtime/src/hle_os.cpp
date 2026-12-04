// SPDX-License-Identifier: GPL-2.0-or-later
// Small OS-level replacements.
#include <bit>
#include <map>

#include <ppc/context.h>

#include "game.h"
#include "rt.h"

using namespace rt;

// The real DSP is never run: audio is mixed natively, so skip its bring-up handshake.
PPC_FUNC(hle___OSInitAudioSystem) { (void)ctx; (void)base; }
PPC_FUNC(hle___OSStopAudioSystem) { (void)ctx; (void)base; }

// Log interrupt handler registrations (confirms the OS interrupt numbering).
PPC_FUNC(hle___OSSetInterruptHandler) {
    uint32_t irq = ctx.r[3], handler = ctx.r[4];
    rt::game::g_imp.__OSSetInterruptHandler(ctx, base);
    log("irq", "OS interrupt %u -> handler %08X", irq, handler);
}

// WUDInit brings up the Bluetooth stack and waits for the radio. KPAD/WPAD still initialise
// normally; controllers come from keyboard & mouse, injected at the KPAD level.
PPC_FUNC(hle_WUDInit) {
    (void)ctx; (void)base;
    log("input", "WUDInit: Bluetooth stack skipped (keyboard & mouse input is injected natively)");
}

// The game spins until WPAD reports WPAD_STATE_SETUP (3).
PPC_FUNC(hle_WPADGetStatus) {
    (void)base;
    ctx.r[3] = 3;
}

// RealMode(fn): would run fn with address translation off to program BATs. No-op.
PPC_FUNC(hle_RealMode) { (void)ctx; (void)base; }

// Generic argument tracer for temporary hooks (recomp/hooks.txt).
void ppc_hook_trace(PPCContext& ctx) {
    static int n = 0;
    if (n++ < 40)
        rt::log("trace", "lr=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X", ctx.lr, ctx.r[3], ctx.r[4], ctx.r[5],
                ctx.r[6], ctx.r[7], ctx.r[8]);
}


// Temporary: frame limiter state (object in r31: +0x60 target frame time, +0x64 last measured dt).
void ppc_hook_frametime(PPCContext& ctx) {
    static uint64_t n = 0;
    if ((n++ % 600) == 0) {
        uint32_t o = ctx.r[3];
        rt::log("frame", "FIXED-step frame (obj %08X): dt = target %.5f s (measured field %.5f)", o,
                std::bit_cast<float>(rt::r32(o + 0x60)), std::bit_cast<float>(rt::r32(o + 0x64)));
    }
}

void ppc_hook_frametime2(PPCContext& ctx) {
    static uint64_t n = 0;
    if ((n++ % 600) == 0) {
        uint32_t o = ctx.r[31];
        rt::log("frame", "VARIABLE-step wait (obj %08X target %.5f s)", o, std::bit_cast<float>(rt::r32(o + 0x60)));
    }
}
