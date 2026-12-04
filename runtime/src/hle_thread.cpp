// SPDX-License-Identifier: GPL-2.0-or-later
// Guest OS threads on host fibers.
//
// The SDK scheduler (SelectThread & co.) runs unmodified as recompiled code. Only its
// setjmp/longjmp-style primitives are native:
//   OSSaveContext(c) : remember that context c belongs to the running fiber; returns 0.
//   OSLoadContext(c) : switch to the fiber owning c (it resumes where it suspended),
//                      or start a new fiber for a freshly initialised context.
//   OSInitContext(c) : (original) + forget any fiber previously bound to c.
// Each fiber owns its PPCContext, so registers and the guest stack stay consistent.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <unordered_map>
#include <vector>

#include <ppc/context.h>

#include "game.h"
#include "rt.h"

namespace rt {
namespace {

struct Fiber {
    void* handle = nullptr;
    PPCContext* ctx = nullptr;
    bool irq_guard = false;
    uint32_t entry_pc = 0, exit_lr = 0;
    uint32_t id = 0;
    uint32_t wait_queue = 0, wait_caller = 0;  // last OSSleepThread
    uint64_t sleeps = 0;
};

Fiber g_boot;
Fiber* g_cur = &g_boot;
std::vector<Fiber*> g_all{&g_boot};
std::unordered_map<uint32_t, Fiber*> g_bind;  // guest OSContext address -> fiber
uint32_t g_next_id = 1;

void switch_to(Fiber* t) {
    if (t == g_cur) return;
    g_cur = t;
    SwitchToFiber(t->handle);
}

void WINAPI fiber_main(void* p) {
    Fiber* t = (Fiber*)p;
    PPCContext& c = *t->ctx;
    {   // room for a stack-overflow exception to be raised and handed to the crash reporter
        ULONG guarantee = 64 * 1024;
        SetThreadStackGuarantee(&guarantee);
    }
    log("thread", "fiber %u starts at %08X (r1=%08X)", t->id, t->entry_pc, c.r[1]);
    ppc_lookup(c, t->entry_pc)(c, mem::base());
    // The thread function returned through LR, which OSCreateThread pointed at OSExitThread.
    ppc_lookup(c, t->exit_lr)(c, mem::base());
    fatal("guest thread %u returned past its exit routine", t->id);
}

}  // namespace

PPCContext& cur() { return *g_cur->ctx; }
bool& irq_guard() { return g_cur->irq_guard; }
void bind_context_to_current(uint32_t guest_ctx) { g_bind[guest_ctx] = g_cur; }

void thread_stats(FILE* o) {
    for (Fiber* f : g_all) {
        std::fprintf(o, "    fiber %u%s entry %08X: %llu sleeps, %s queue %08X from %08X\n", f->id, f == g_cur ? "*" : " ",
                    f->entry_pc, (unsigned long long)f->sleeps, f->wait_queue ? "waiting on" : "last", f->wait_queue,
                    f->wait_caller);
        // Guest back-chain: *(sp) = caller's sp, saved LR at caller_sp + 4.
        std::fprintf(o, "      guest stack:");
        uint32_t sp = f->ctx->r[1];
        for (int i = 0; i < 14 && mem::is_ram(sp, 8); i++) {
            uint32_t next = r32(sp);
            if (!mem::is_ram(next, 8) || next <= sp) break;
            std::fprintf(o, " %08X", r32(next + 4));
            sp = next;
        }
        std::fprintf(o, "\n");
    }
}

void threads_init(PPCContext* boot_ctx) {
    g_boot.ctx = boot_ctx;
    g_boot.handle = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
    if (!g_boot.handle) fatal("ConvertThreadToFiberEx failed (%lu)", GetLastError());
}

}  // namespace rt

using namespace rt;

PPC_FUNC(hle_OSSaveContext) {
    uint32_t c = ctx.r[3];
    for (int i = 13; i < 32; i++) w32(c + i * 4, ctx.r[i]);
    for (int i = 1; i < 8; i++) w32(c + 0x1A4 + i * 4, ctx.gqr[i]);
    w32(c + 0x80, ppc::mfcr(ctx));
    w32(c + 0x84, ctx.lr);
    w32(c + 0x198, ctx.lr);
    w32(c + 0x19C, ctx.msr);
    w32(c + 0x88, ctx.ctr);
    w32(c + 0x8C, ppc::get_xer(ctx));
    w32(c + 0x04, ctx.r[1]);
    w32(c + 0x08, ctx.r[2]);
    w32(c + 0x0C, 1);  // r3 as seen when this context is loaded again
    bind_context_to_current(c);
    ctx.r[3] = 0;
    (void)base;
}

PPC_FUNC(hle_OSLoadContext) {
    (void)base;
    uint32_t c = ctx.r[3];
    if (c == irq_context()) return;  // exception return to the interrupted thread == just continue
    auto it = g_bind.find(c);
    if (it != g_bind.end()) {
        if (it->second == g_cur) return;
        switch_to(it->second);
        return;  // someone loaded our context again: resume
    }
    // Fresh context (from OSInitContext): start a new fiber.
    auto* t = new Fiber;
    t->id = g_next_id++;
    t->ctx = new PPCContext{};
    PPCContext& n = *t->ctx;
    for (int i = 0; i < 32; i++) n.r[i] = r32(c + i * 4);
    ppc::mtcrf(n, 0xFF, r32(c + 0x80));
    n.lr = r32(c + 0x84);
    n.ctr = r32(c + 0x88);
    ppc::set_xer(n, r32(c + 0x8C));
    for (int i = 0; i < 32; i++) {
        n.f[i] = ppc::from_bits((uint64_t)r32(c + 0x90 + i * 8) << 32 | r32(c + 0x94 + i * 8));
        n.ps1[i] = ppc::from_bits((uint64_t)r32(c + 0x1C8 + i * 8) << 32 | r32(c + 0x1CC + i * 8));
    }
    for (int i = 0; i < 8; i++) n.gqr[i] = r32(c + 0x1A4 + i * 4);
    n.msr = r32(c + 0x19C);
    t->entry_pc = r32(c + 0x198);
    t->exit_lr = n.lr;
    t->handle = CreateFiberEx(256 << 10, 8 << 20, FIBER_FLAG_FLOAT_SWITCH, fiber_main, t);
    if (!t->handle) fatal("CreateFiberEx failed (%lu)", GetLastError());
    g_all.push_back(t);
    g_bind[c] = t;
    switch_to(t);
}

PPC_FUNC(hle_OSSleepThread) {
    Fiber* me = g_cur;
    me->wait_queue = ctx.r[3];
    me->wait_caller = ctx.lr;
    me->sleeps++;
    rt::game::g_imp.OSSleepThread(ctx, base);
    me->wait_queue = 0;
}

PPC_FUNC(hle_OSInitContext) {
    uint32_t c = ctx.r[3];
    rt::game::g_imp.OSInitContext(ctx, base);
    g_bind.erase(c);
}
