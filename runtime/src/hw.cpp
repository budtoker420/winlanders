// SPDX-License-Identifier: GPL-2.0-or-later
#include <mutex>
#include <atomic>
#include <cstdlib>
// Memory-mapped hardware registers.
//
// Every register is backed by plain storage (reads return what was last written), with
// device logic layered on top only where the guest needs a reaction: interrupt status,
// self-clearing "busy" bits, counters, and the IPC mailbox to IOS.
#include <cstring>
#include <deque>

#include "gx.h"
#include "rt.h"

namespace rt {
namespace {

// Two 64 KB register spaces:
//   gc[]  : 0xCC00xxxx legacy devices; 0xCD006000-0xCD006FFF (DI/SI/EXI/AI) mirror into it.
//   hlw[] : Hollywood block 0xCD000000/0xCD800000 (IPC, IRQ, GPIO, clocks, ...).
uint8_t gc[0x10000];
uint8_t hlw[0x10000];

uint8_t* reg_ptr(uint32_t ea, uint32_t& off, bool& hollywood) {
    off = ea & 0xFFFF;
    hollywood = (ea >> 24) == 0xCD && off < 0x6000;
    return hollywood ? hlw : gc;
}
// Registers are stored big-endian, as the guest sees them: one byte-swapped load / store each.
inline uint32_t get(uint8_t* s, uint32_t off, int size) {
    switch (size) {
    case 1: return s[off];
    case 2: { uint16_t x; std::memcpy(&x, s + off, 2); return _byteswap_ushort(x); }
    default: { uint32_t x; std::memcpy(&x, s + off, 4); return _byteswap_ulong(x); }
    }
}
inline void put(uint8_t* s, uint32_t off, uint32_t v, int size) {
    switch (size) {
    case 1: s[off] = (uint8_t)v; return;
    case 2: { uint16_t x = _byteswap_ushort((uint16_t)v); std::memcpy(s + off, &x, 2); return; }
    default: { uint32_t x = _byteswap_ulong(v); std::memcpy(s + off, &x, 4); return; }
    }
}
uint32_t g32(uint8_t* s, uint32_t off) { return get(s, off, 4); }
void p32(uint8_t* s, uint32_t off, uint32_t v) { put(s, off, v, 4); }

// ---- PI ----
std::atomic<uint32_t> pi_cause{0};  // raised from the graphics thread too (PE finish / token)
std::mutex g_pe_mu;                   // PE_CTRL is updated by both threads
uint32_t pi_mask() { return g32(gc, 0x3004); }

// ---- IPC ----
struct Ipc {
    uint32_t ppcmsg = 0, armmsg = 0;
    bool ack = false, reply = false, iy1 = false, iy2 = false;
    uint32_t irq_flags = 0, irq_mask = 0;
    std::deque<uint32_t> replies;  // physical request addresses with a finished reply
} ipc;
constexpr uint32_t kIpcIrqBit = 1u << 30;

uint32_t ipc_ctrl() { return (ipc.ack ? 2u : 0u) | (ipc.reply ? 4u : 0u) | (ipc.iy1 ? 0x10u : 0u) | (ipc.iy2 ? 0x20u : 0u); }

// ---- VI ----
uint64_t vi_frame_tb() { return vi_period(); }

// ---- CPU FIFO (PI) and GP FIFO (CP) ----
// The write-gather pipe stores into RAM at PI_FIFO_WPTR (wrapping between PI base/end).
// The GP consumes that data only when its FIFO is read-enabled:
//   linked (CP_CR bit4): the GP follows the CPU immediately;
//   unlinked: the GP reads [CP_RPTR, CP_WPTR) of its own FIFO when software kicks it.
// While a display list is recorded the GP is not linked, so commands just land in RAM.
constexpr uint32_t kPiBase = 0x300C, kPiEnd = 0x3010, kPiWptr = 0x3014, kPiWrap = 0x20000000;
constexpr uint32_t kCpCr = 0x0002, kCpBase = 0x20, kCpEnd = 0x24, kCpWptr = 0x34, kCpRptr = 0x38;
uint32_t cp32(uint32_t lo) { return get(gc, lo + 2, 2) << 16 | get(gc, lo, 2); }  // HI half at +2
void cp32_set(uint32_t lo, uint32_t v) { put(gc, lo, v & 0xFFFF, 2); put(gc, lo + 2, v >> 16, 2); }

// CP_CR: bit0 GP read enable, bit1 breakpoint enable, bit4 link, bit5 breakpoint interrupt enable.
// CP_SR bit4: breakpoint reached. The GX library uses this to learn how far the GPU has got.
bool g_cp_bp_hit = false;
constexpr uint32_t kCpBp = 0x3C;
void cp_bp_update_irq() {
    uint32_t cr = get(gc, kCpCr, 2);
    if (!(cr & 0x2)) g_cp_bp_hit = false;
    if (g_cp_bp_hit && (cr & 0x20)) pi_raise(PI_CP);
    else pi_clear(PI_CP);
}
void cp_check_breakpoint(uint32_t from, uint32_t to) {  // GP read pointer moved (from, to]
    uint32_t cr = get(gc, kCpCr, 2);
    if (!(cr & 0x2) || g_cp_bp_hit) return;
    uint32_t bp = cp32(kCpBp) & 0x03FFFFE0;
    bool crossed = from <= to ? (bp > from && bp <= to) : (bp > from || bp <= to);
    if (crossed || (to & ~31u) == bp) {
        g_cp_bp_hit = true;
        cp_bp_update_irq();
    }
}

// One burst of write-gather data: into RAM at PI_FIFO_WPTR (wrapping), and to the GP when linked.
void wgp_write_block(const uint8_t* data, uint32_t n) {
    uint32_t base = g32(gc, kPiBase) & 0x03FFFFE0, end = g32(gc, kPiEnd) & 0x03FFFFE0;
    uint32_t w = g32(gc, kPiWptr), wp = w & 0x03FFFFFF, wrap = w & kPiWrap;
    for (uint32_t i = 0; i < n;) {
        uint32_t room = (end > base && wp < end) ? end - wp : n - i;  // bytes before the wrap point
        uint32_t k = std::min(n - i, room);
        uint32_t va = p2v(wp);
        if (mem::is_ram(va, k)) std::memcpy(mem::base() + va, data + i, k);
        else for (uint32_t j = 0; j < k; j++) if (mem::is_ram(va + j)) w8(va + j, data[i + j]);
        wp += k;
        i += k;
        if (end > base && wp >= end) { wp = base; wrap = kPiWrap; }
    }
    p32(gc, kPiWptr, wp | wrap);
    uint32_t cr = get(gc, kCpCr, 2);
    if ((cr & 0x11) == 0x11) {  // GP linked and reading: consume right away
        uint32_t old = cp32(kCpRptr) & 0x03FFFFFF;
        if (gpu::enabled()) gpu::push_block(data, n);
        else for (uint32_t j = 0; j < n; j++) gx::fifo_write(data[j], 1);
        cp32_set(kCpWptr, wp);
        cp32_set(kCpRptr, wp);
        cp_check_breakpoint(old, wp);
    }
}

// The write-gather pipe collects 32 bytes and sends them as a burst, like the hardware. Everything
// that can observe the FIFO (other MMIO accesses, GPU sync / present, idle waits) flushes first.
struct Gather { uint8_t buf[64]; uint32_t n = 0; } g_wg;
void wgp_gather(uint32_t v, int size) {
    uint8_t* q = g_wg.buf + g_wg.n;
    if (size == 4) { uint32_t x = _byteswap_ulong(v); std::memcpy(q, &x, 4); }
    else if (size == 2) { uint16_t x = _byteswap_ushort((uint16_t)v); std::memcpy(q, &x, 2); }
    else *q = (uint8_t)v;
    g_wg.n += size;
    if (g_wg.n >= 32) { uint32_t n = g_wg.n; g_wg.n = 0; wgp_write_block(g_wg.buf, n); }
}

void wgp_write(uint32_t v, int size) {
    uint32_t base = g32(gc, kPiBase) & 0x03FFFFE0, end = g32(gc, kPiEnd) & 0x03FFFFE0;
    uint32_t w = g32(gc, kPiWptr), wp = w & 0x03FFFFFF, wrap = w & kPiWrap;
    uint32_t va = p2v(wp);
    if ((wp + size < end || end <= base) && mem::is_ram(va, size)) {  // usual case: no wrap, one store
        uint8_t* p = mem::base() + va;
        if (size == 4) { uint32_t x = _byteswap_ulong(v); std::memcpy(p, &x, 4); }
        else if (size == 2) { uint16_t x = _byteswap_ushort((uint16_t)v); std::memcpy(p, &x, 2); }
        else *p = (uint8_t)v;
        wp += size;
    } else {
        for (int i = size - 1; i >= 0; i--) {
            va = p2v(wp);
            if (mem::is_ram(va)) w8(va, (v >> (i * 8)) & 0xFF);
            if (++wp >= end && end > base) { wp = base; wrap = kPiWrap; }
        }
    }
    p32(gc, kPiWptr, wp | wrap);
    uint32_t cr = get(gc, kCpCr, 2);
    if ((cr & 0x11) == 0x11) {  // GP linked and reading: consume right away
        uint32_t old = cp32(kCpRptr) & 0x03FFFFFF;
        if (gpu::enabled()) gpu::push(v, size);
        else gx::fifo_write(v, size);
        cp32_set(kCpWptr, wp);
        cp32_set(kCpRptr, wp);
        cp_check_breakpoint(old, wp);
    }
}

void gp_kick() {  // unlinked GP FIFO: process [rptr, wptr) from RAM
    uint32_t cr = get(gc, kCpCr, 2);
    if ((cr & 0x11) != 0x01) return;
    uint32_t base = cp32(kCpBase) & 0x03FFFFE0, end = cp32(kCpEnd) & 0x03FFFFE0;
    uint32_t rp = cp32(kCpRptr) & 0x03FFFFE0, wp = cp32(kCpWptr) & 0x03FFFFE0;
    for (uint32_t guard = 0; rp != wp && guard < (64u << 20); guard++) {
        uint32_t va = p2v(rp);
        if (mem::is_ram(va)) {
            if (gpu::enabled()) gpu::push(r8(va), 1);
            else gx::fifo_write(r8(va), 1);
        }
        if (++rp >= end && end > base) rp = base;
    }
    cp32_set(kCpRptr, rp);
}

}  // namespace

void pi_raise(PiIrq irq) {
    pi_cause.fetch_or(1u << irq);
    irq_wake();
}
void pi_clear(PiIrq irq) { pi_cause.fetch_and(~(1u << irq)); }
bool pi_pending() { return (pi_cause & pi_mask()) != 0; }

void ipc_update_irq() {
    // Deliver the next reply only once the previous one and the ack are consumed.
    if (!ipc.reply && !ipc.ack && !ipc.replies.empty()) {
        ipc.armmsg = ipc.replies.front();
        ipc.replies.pop_front();
        ipc.reply = true;
    }
    if ((ipc.ack && ipc.iy2) || (ipc.reply && ipc.iy1)) ipc.irq_flags |= kIpcIrqBit;
    if (ipc.irq_flags & ipc.irq_mask) pi_raise(PI_IPC);
    else pi_clear(PI_IPC);
}

void ios_reply(uint32_t request_pa) {
    ipc.replies.push_back(request_pa);
    ipc_update_irq();
}

// ---- DSP mailboxes (the DSP itself is never run; audio is mixed natively).
// CSR 0x500A: bit0 RES, bit3 AIDINT, bit5 ARINT, bit7 DSPINT (status, write-1-clear), bit8 DSPINTMSK.
namespace {
struct Dsp {
    uint32_t to_hi = 0;               // CPU->DSP mailbox high half (bit 15 = unread)
    // OS init normally resets the DSP (skipped here), leaving the boot ROM idle with its hello mail.
    std::deque<uint32_t> from{0x8071FEED};  // DSP->CPU mails
    bool booting = true;              // ROM is receiving a task's boot parameters
    bool await_start = false;         // next word is the task start address
    bool next_is_cmdlist = false;     // AX: the next mail is a command list address
    uint32_t cmdlist_size = 0;
    uint64_t mails = 0;
} dsp;

void dsp_update_irq() {
    // Any enabled source (AI DMA, ARAM DMA, DSP mail) drives the one PI line.
    uint32_t csr = get(gc, 0x500A, 2);
    bool pending = ((csr & 0x8) && (csr & 0x10)) || ((csr & 0x20) && (csr & 0x40)) || ((csr & 0x80) && (csr & 0x100));
    if (pending) pi_raise(PI_DSP);
    else pi_clear(PI_DSP);
}
void dsp_send(uint32_t mail, bool interrupt) {
    dsp.from.push_back(mail);
    if (interrupt) put(gc, 0x500A, get(gc, 0x500A, 2) | 0x80, 2);
    dsp_update_irq();
}
// Audio DMA (0x5030/32 start, 0x5036 bit15 enable + length in 32-byte blocks): repeats the
// buffer at 32 kHz stereo s16, raising AIDINT each time it finishes. AX runs a frame per interrupt.
struct AiDma {
    bool on = false;
    uint64_t next = 0, period = 0;
    uint32_t playing = 0, bytes = 0;  // block latched at the last period start (being "played")
} aid;

void dsp_mail_from_cpu(uint32_t m) {
    dsp.mails++;
    static const bool trace = std::getenv("WL_TRACE_DSP") != nullptr;
    if (trace && dsp.mails < 400) log("dsp", "CPU->DSP %08X%s", m, dsp.booting ? " (boot)" : "");
    if (dsp.await_start) {  // task entry point: the microcode starts and reports in
        dsp.await_start = false;
        dsp.booting = false;
        log("dsp", "task started at %04X: reporting DSP_INIT", m & 0xFFFF);
        dsp_send(0xDCD10000, true);
        return;
    }
    if (m == 0x80F3D001) { dsp.await_start = true; return; }  // boot: "start task at <next word>"
    if (dsp.booting) return;                                   // other boot parameters
    // Running task: the AX microcode, emulated at the mail level. Each audio frame the CPU sends
    // BABEnnnn (command list size) + the list address; the list is executed natively and the
    // microcode yields back to the CPU, whose DSP handler then lets AX start the next frame.
    if (dsp.next_is_cmdlist) {
        dsp.next_is_cmdlist = false;
        ax_command_list(m, dsp.cmdlist_size);
        dsp_send(0xDCD10002, true);  // DSP_YIELD
        return;
    }
    if ((m & 0xFFFF0000u) == 0xBABE0000u) { dsp.next_is_cmdlist = true; dsp.cmdlist_size = m & 0xFFFF; return; }
    switch (m) {
    case 0xCDD10000: dsp_send(0xDCD10001, true); return;  // MAIL_RESUME -> DSP_RESUME
    case 0xCDD10001:                                       // MAIL_NEW_UCODE: boot parameters follow
    case 0xCDD10002: dsp.booting = true; return;           // MAIL_RESET: back to the ROM
    case 0xCDD10003: return;                               // MAIL_CONTINUE: the next command list follows
    default: break;
    }
    if (dsp.mails < 64) log("dsp", "mail %08X (ignored)", m);
}
}  // namespace

void wgp_flush() {
    if (!g_wg.n) return;
    uint32_t n = g_wg.n;
    g_wg.n = 0;
    wgp_write_block(g_wg.buf, n);
}

// Next audio DMA period boundary (0 when the AI DMA is idle): the idle hook must wake for it.
uint64_t dsp_next_event() { return aid.on && aid.period ? aid.next : 0; }

void dsp_poll() {
    if (!aid.on || !aid.period) return;
    uint64_t now = timebase();
    if (now < aid.next) return;
    // Elastic DMA: on the Wii the DSP interrupt preempts the game at once; here it waits for a safe
    // point, which in a busy frame can be several ms away. Rather than latch a block AX has not mixed
    // yet (heard as a repeated block: choppy sound), hold the period boundary for up to 40 ms until the
    // game's AX frame has run. The host keeps playing from its jitter buffer meanwhile.
    uint32_t next_addr = ((uint32_t)(get(gc, 0x5030, 2) & 0x1FFF) << 16) | (get(gc, 0x5032, 2) & 0xFFE0);
    static const bool elastic = std::getenv("WL_AUDIO_RIGID") == nullptr;
    if (elastic && now - aid.next < kTbHz / 25 && !audio_block_fresh(next_addr)) return;  // up to 40 ms (host buffer ~60 ms)
    audio_note_dma_late(now - aid.next);
    aid.next += aid.period;
    // Catch up after short stalls (each period still gets its own AX frame); only a long stall
    // (~200 ms, e.g. loading) is skipped rather than replayed in a burst.
    if (now > aid.next + aid.period * 64) aid.next = now + aid.period;
    // The block that just finished goes to the host; the DMA latches the next one (whatever
    // address AX has programmed by now) and interrupts so AX can prepare the one after.
    if (aid.playing) audio_push(aid.playing, aid.bytes);
    aid.playing = next_addr;
    audio_note_latch(next_addr);
    aid.bytes = (get(gc, 0x5036, 2) & 0x7FFF) * 32;
    put(gc, 0x500A, get(gc, 0x500A, 2) | 0x8, 2);  // AIDINT
    dsp_update_irq();
}

// OS interrupt number for the DSP line, from the CSR status bits (AI DMA / ARAM / DSP).
int dsp_os_irq() {
    uint32_t csr = get(gc, 0x500A, 2);
    if ((csr & 0x8) && (csr & 0x10)) return 5;    // DSP_AI
    if ((csr & 0x20) && (csr & 0x40)) return 6;   // DSP_ARAM
    return 7;                                     // DSP_DSP
}

// ---- Pixel engine: PE_CTRL at 0x100A: bit0 token-int enable, bit1 finish-int enable,
//      bit2 token status, bit3 finish status (write 1 to clear). Token at 0x100E.
}  // namespace rt
namespace rt::gx {
void pe_finish() {
    std::lock_guard<std::mutex> lk(g_pe_mu);
    uint32_t c = get(gc, 0x100A, 2) | 0x8;
    put(gc, 0x100A, c, 2);
    if (c & 0x2) pi_raise(PI_PE_FINISH);
}
void pe_token(uint16_t token, bool interrupt) {
    std::lock_guard<std::mutex> lk(g_pe_mu);
    put(gc, 0x100E, token, 2);
    if (!interrupt) return;
    uint32_t c = get(gc, 0x100A, 2) | 0x4;
    put(gc, 0x100A, c, 2);
    if (c & 0x1) pi_raise(PI_PE_TOKEN);
}
}  // namespace rt::gx
namespace rt {

uint32_t vi_xfb_addr() {  // VI_TFBL: bit 28 set -> address stored >> 5
    uint32_t v = g32(gc, 0x201C);
    return (v & (1u << 28)) ? (v & 0xFFFFFF) << 5 : (v & 0xFFFFFF);
}

void vi_retrace() {
    // Display interrupt 0 status (bit 31 of VI_DI0 at 0x2030).
    p32(gc, 0x2030, g32(gc, 0x2030) | 0x80000000u);
    pi_raise(PI_VI);
}

uint32_t hw_read(uint32_t ea, int size) {
    wgp_flush();  // gathered FIFO data first: the read may observe it
    uint32_t off;
    bool hollywood;
    uint8_t* s = reg_ptr(ea, off, hollywood);
    if (hollywood) {
        switch (off & ~3u) {
        case 0x00: return ipc.ppcmsg;
        case 0x04: return ipc_ctrl();
        case 0x08: return ipc.armmsg;
        case 0x30: return ipc.irq_flags;
        case 0x34: return ipc.irq_mask;
        default: return get(s, off, size);
        }
    }
    switch (off & ~3u) {
    case 0x0000:  // CP status: read/command idle, no over/underflow, breakpoint flag
        if (off == 0x0000) return 0x000C | (g_cp_bp_hit ? 0x10u : 0u);
        break;
    case 0x2000 + 0x2C: {  // VI current vertical/horizontal count, derived from time
        uint64_t f = vi_frame_tb();
        uint32_t line = (uint32_t)((timebase() % f) * 525 / f) + 1;
        if (off == 0x202C) return line;
        if (off == 0x202E) return 1;
        break;
    }
    case 0x3000: return pi_cause | 0x10000;  // bit 16: reset switch not pressed
    case 0x5000:  // DSP mailboxes: 0x5000/2 CPU->DSP (always already read), 0x5004/6 DSP->CPU
        if (off == 0x5000) return dsp.to_hi & 0x7FFF;
        if (off == 0x5002) return 0;
        break;
    case 0x5004:
        if (off == 0x5004) return dsp.from.empty() ? 0 : (0x8000 | (dsp.from.front() >> 16));
        if (off == 0x5006) {
            if (dsp.from.empty()) return 0;
            uint32_t lo = dsp.from.front() & 0xFFFF;
            static const bool trace = std::getenv("WL_TRACE_DSP") != nullptr;
            if (trace) log("dsp", "DSP->CPU %08X read", dsp.from.front());
            dsp.from.pop_front();
            return lo;
        }
        break;
    case 0x5008:  // CSR with reset/busy bits already clear
        if (off == 0x500A) return get(s, off, 2) & ~0x201u;
        break;
    case 0x6434: return get(s, off, size) & ~1u;  // SI COMCSR: transfer start completes immediately
    case 0x680C: case 0x6820: case 0x6834: return get(s, off, size) & ~1u;  // EXI CR: TSTART done
    case 0x6C08: {  // AI sample counter (48 kHz) while running
        if (g32(gc, 0x6C00) & 1) return (uint32_t)(timebase() * 48000 / kTbHz);
        break;
    }
    default: break;
    }
    return get(s, off, size);
}

void hw_write(uint32_t ea, uint32_t v, int size) {
    if ((ea & 0xFFFFF000u) == 0xCC008000u) { wgp_gather(v, size); return; }  // write-gather pipe (hot)
    wgp_flush();
    uint32_t off;
    bool hollywood;
    uint8_t* s = reg_ptr(ea, off, hollywood);
    if (hollywood) {
        switch (off & ~3u) {
        case 0x00: ipc.ppcmsg = v; return;
        case 0x04:
            if (v & 2) ipc.ack = false;
            if (v & 4) ipc.reply = false;
            ipc.iy1 = v & 0x10;
            ipc.iy2 = v & 0x20;
            if (v & 1) {  // execute
                ipc.ack = true;
                ios_execute(ipc.ppcmsg);
            }
            ipc_update_irq();
            return;
        case 0x30:
            ipc.irq_flags &= ~v;
            ipc_update_irq();
            return;
        case 0x34:
            ipc.irq_mask = v;
            ipc_update_irq();
            return;
        default: put(s, off, v, size); return;
        }
    }
    if (off >= 0x8000 && off < 0x9000) {  // write-gather pipe
        wgp_gather(v, size);
        return;
    }
    if (off == 0x5036 && size == 2) {
        put(gc, off, v, 2);
        uint32_t blocks = v & 0x7FFF;
        bool on = (v & 0x8000) && blocks;
        if (on && !aid.on) aid.next = timebase();
        aid.on = on;
        aid.period = (uint64_t)blocks * 32 * kTbHz / (32000 * 4);
        return;
    }
    if (off == 0x5000 && size == 2) { dsp.to_hi = v & 0xFFFF; return; }  // bit 15 (set by the CPU) is part of the mail
    if (off == 0x5000 && size == 4) { dsp_mail_from_cpu(v); return; }
    if (off == 0x5002 && size == 2) { dsp_mail_from_cpu((dsp.to_hi & 0xFFFF) << 16 | (v & 0xFFFF)); dsp.to_hi = 0; return; }
    if (off == 0x500A && size == 2) {  // CSR: interrupt status bits are write-1-to-clear
        uint32_t old = get(gc, 0x500A, 2);
        uint32_t status = (old & 0xA8) & ~(v & 0xA8);
        put(gc, 0x500A, (v & ~0xA8u) | status, 2);
        if (v & 1) {  // reset: the boot ROM comes up and says hello
            dsp.from.clear();
            dsp.booting = true;
            dsp_send(0x8071FEED, false);
        }
        dsp_update_irq();
        return;
    }
    if (off == 0x100A && size == 2) {  // PE_CTRL: enables stored, status bits write-1-to-clear
        std::lock_guard<std::mutex> lk(g_pe_mu);
        uint32_t old = get(gc, 0x100A, 2);
        uint32_t status = (old & 0xC) & ~(v & 0xC);
        put(gc, 0x100A, (v & 0x3) | status | (v & ~0xFu), 2);
        if (!(status & 0x4)) pi_clear(PI_PE_TOKEN);
        if (!(status & 0x8)) pi_clear(PI_PE_FINISH);
        return;
    }
    put(s, off, v, size);
    // CP FIFO control / write pointer updated by software: let an unlinked GP catch up.
    if (off == kCpCr || off == kCpWptr || off == kCpWptr + 2) gp_kick();
    if (off == kCpCr) {
        cp_bp_update_irq();
        // Enabling a breakpoint the (instant) GP has already passed fires it immediately.
        // Compare around the ring: a breakpoint set to an earlier pointer may be numerically
        // above the read pointer if the FIFO wrapped in between.
        uint32_t cr = get(gc, kCpCr, 2);
        if ((cr & 0x2) && !g_cp_bp_hit) {
            uint32_t bp = cp32(kCpBp) & 0x03FFFFE0, rp = cp32(kCpRptr) & 0x03FFFFE0;
            uint32_t base = cp32(kCpBase) & 0x03FFFFE0, end = cp32(kCpEnd) & 0x03FFFFE0;
            uint32_t size = end > base ? end - base : 0;
            uint32_t behind = size ? (rp - bp + size) % size : (rp >= bp ? 0u : ~0u);
            if (bp == rp || behind <= size / 2) { g_cp_bp_hit = true; cp_bp_update_irq(); }
        }
    }
    // VI: once all display-interrupt status bits are clear, drop the PI line.
    if (off >= 0x2030 && off < 0x2040) {
        bool any = false;
        for (uint32_t r = 0x2030; r < 0x2040; r += 4) any |= (g32(gc, r) & 0x80000000u) != 0;
        if (!any) pi_clear(PI_VI);
    }
    // EXI: start of a transfer completes instantly; flag TCINT, interrupt if unmasked.
    if (off == 0x680C || off == 0x6820 || off == 0x6834) {
        if (v & 1) {
            uint32_t csr = 0x6800 + (off - 0x680C);
            uint32_t c = g32(gc, csr) | 0x8;  // TCINT
            p32(gc, csr, c);
            if (c & 0x4) pi_raise(PI_EXI);
        }
    }
}

}  // namespace rt
