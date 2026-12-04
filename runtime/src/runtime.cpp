// SPDX-License-Identifier: GPL-2.0-or-later
#include <io.h>
#include <intrin.h>
#include <algorithm>
#include <mutex>
// Runtime core: CPU hooks for generated code, guest->host lookup, boot.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "disc.h"
#include "game.h"
#include "gx.h"
#include "video/video.h"
#include "portal.h"
#include "launcher.h"
#include "rt.h"
#include "config.h"
#include "version.h"
#include "game_dll.h"

namespace rt {
void dump_guest_stack(void* host_context);  // debug.cpp
extern uint32_t g_last_handler;  // irq.cpp
extern int g_last_irq;
extern bool g_in_handler;
namespace {

PPCFunc* g_lookup = nullptr;  // indexed by (addr - g_code_base) / 4
uint32_t g_code_base = 0, g_code_size = 0;  // the selected game's code range
PPCContext g_boot_ctx{};

struct MmioStats {
    uint32_t last_read = 0;
    uint64_t same_read_streak = 0;
    uint64_t reads = 0, writes = 0;
    std::unordered_map<uint32_t, uint64_t> by_addr;
} g_mmio;
bool g_trace_mmio = std::getenv("WL_TRACE_MMIO") != nullptr;
constexpr uint64_t kSpinLimit = 50'000'000;  // (the GPU now runs asynchronously: allow long polls)

const char* mmio_name(uint32_t ea) {
    if ((ea & 0xFFFFFF00u) == 0xCD000000u) return "IPC";
    if ((ea & 0xFFFF0000u) == 0xCD800000u) return "HW";
    switch (ea & 0x00FFFC00u) {
    case 0x000000u: return "CP";
    case 0x001000u: return "PE";
    case 0x002000u: return "VI";
    case 0x003000u: return "PI";
    case 0x004000u: return "MI";
    case 0x005000u: return "DSP";
    case 0x006000u: return "DI";
    case 0x006400u: return "SI";
    case 0x006800u: return "EXI";
    case 0x006C00u: return "AI";
    case 0x008000u: return "GX-FIFO";
    default: return "?";
    }
}

// Crash reporter: a thread with its own stack writes the report and a minidump (crash.dmp), so crashes that
// leave the faulting fiber no stack (a stack overflow) or no usable state are still recorded. The faulting
// thread only signals it and waits; the reporter ends the process.
HANDLE g_crash_go = nullptr;
EXCEPTION_POINTERS* g_crash_ep = nullptr;
DWORD g_crash_tid = 0;
DWORD WINAPI crash_reporter(void*) {
    WaitForSingleObject(g_crash_go, INFINITE);
    auto* r = g_crash_ep->ExceptionRecord;
    const char* what = r->ExceptionCode == EXCEPTION_STACK_OVERFLOW      ? "stack overflow (runaway guest recursion?)"
                       : r->ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION ? "illegal instruction"
                       : r->ExceptionCode == EXCEPTION_INT_DIVIDE_BY_ZERO  ? "integer divide by zero"
                       : r->ExceptionCode == EXCEPTION_INT_OVERFLOW        ? "integer overflow"
                       : r->ExceptionCode == EXCEPTION_PRIV_INSTRUCTION    ? "privileged instruction"
                                                                           : "exception";
    // The faulting thread may hold the stdio locks: write without them.
    _fflush_nolock(stdout);
    char line[256];
    int n = std::snprintf(line, sizeof line, "\n[crash] %s: code %08lX at exe+0x%llX, thread %lu\n", what,
                          r->ExceptionCode,
                          (unsigned long long)((uint8_t*)r->ExceptionAddress - (uint8_t*)GetModuleHandleW(nullptr)),
                          g_crash_tid);
    _write(2, line, n);
    dump_guest_stack(g_crash_ep->ContextRecord);
    HANDLE f = CreateFileW(L"crash.dmp", GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION mei{g_crash_tid, g_crash_ep, FALSE};
        BOOL ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f,
                                    (MINIDUMP_TYPE)(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory), &mei,
                                    nullptr, nullptr);
        CloseHandle(f);
        n = std::snprintf(line, sizeof line, "[crash] %s crash.dmp (send it with the log in a bug report)\n",
                          ok ? "details saved to" : "could not write");
        _write(2, line, n);
    }
    _fflush_nolock(stderr);
    _fflush_nolock(stdout);
    TerminateProcess(GetCurrentProcess(), 5);
    return 0;
}

LONG WINAPI on_crash(EXCEPTION_POINTERS* ep) {
    auto* r = ep->ExceptionRecord;
    switch (r->ExceptionCode) {
    case EXCEPTION_STACK_OVERFLOW:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW:
    case EXCEPTION_PRIV_INSTRUCTION:
        if (g_crash_go) {  // hand over to the reporter thread (needs almost no stack here)
            g_crash_ep = ep;
            g_crash_tid = GetCurrentThreadId();
            SetEvent(g_crash_go);
            Sleep(INFINITE);
        }
        break;
    default:
        break;
    }
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION && r->ExceptionCode != EXCEPTION_STACK_OVERFLOW)
        return EXCEPTION_CONTINUE_SEARCH;
    static std::atomic<int> depth{0};
    if (depth++) {  // the handler itself faulted: stop here
        std::fprintf(stderr, "[fatal] crash inside the crash handler\n");
        std::fflush(stderr);
        TerminateProcess(GetCurrentProcess(), 4);
    }
    std::fprintf(stderr, "[crash] code %08lX at exe+0x%llX, address %p, thread %lu\n", r->ExceptionCode,
                 (unsigned long long)((uint8_t*)r->ExceptionAddress - (uint8_t*)GetModuleHandleW(nullptr)),
                 (void*)r->ExceptionInformation[1], GetCurrentThreadId());
    std::fflush(stderr);
    dump_guest_stack(ep->ContextRecord);
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        auto host = (uint8_t*)r->ExceptionInformation[1];
        uint8_t* b = mem::base();
        if (host >= b && host < b + 0x100000000ull)
            fatal("guest %s of unmapped address %08X (host rip %p = exe+0x%llX)", r->ExceptionInformation[0] ? "write" : "read",
                  (uint32_t)(host - b), r->ExceptionAddress,
                  (unsigned long long)((uint8_t*)r->ExceptionAddress - (uint8_t*)GetModuleHandleW(nullptr)));
        fatal("host access violation at %p (rip %p = exe+0x%llX)", host, r->ExceptionAddress,
              (unsigned long long)((uint8_t*)r->ExceptionAddress - (uint8_t*)GetModuleHandleW(nullptr)));
    }
    if (r->ExceptionCode == EXCEPTION_STACK_OVERFLOW) fatal("host stack overflow (runaway guest recursion?)");
    return EXCEPTION_CONTINUE_SEARCH;
}

void build_lookup() {
    const PPCModule& mod = game::module();
    g_code_base = mod.code_base;
    g_code_size = mod.code_size;
    g_lookup = (PPCFunc*)std::calloc(g_code_size / 4, sizeof(PPCFunc));
    size_t n = 0;
    for (const PPCFuncMapping* m = mod.mappings; m->host; m++, n++)
        g_lookup[(m->guest - g_code_base) / 4] = m->host;
    log("rt", "%zu functions registered", n);
}

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

bool load_dol(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), {});
    uint8_t* b = mem::base();
    // The header's BSS range spans .bss..sbss2 and overlaps .sdata/.sdata2: zero it first.
    uint32_t bss = be32(&d[0xD8]), bss_size = be32(&d[0xDC]);
    if (mem::is_ram(bss, bss_size)) std::memset(b + bss, 0, bss_size);
    for (int i = 0; i < 18; i++) {
        uint32_t off = be32(&d[i * 4]), addr = be32(&d[0x48 + i * 4]), size = be32(&d[0x90 + i * 4]);
        if (!size) continue;
        if (!mem::is_ram(addr, size) || off + size > d.size()) return false;
        std::memcpy(b + addr, &d[off], size);
    }
    return true;
}

// Low-memory globals normally written by the apploader/IOS before a Wii disc boots.
// TODO: verify every value against hardware / take IOS version from the TMD.
void setup_lowmem(const std::string& game_dir) {
    if (std::ifstream f{game_dir + "/sys/boot.bin", std::ios::binary}) {
        char hdr[0x20];
        f.read(hdr, sizeof hdr);
        std::memcpy(mem::base() + 0x80000000u, hdr, sizeof hdr);  // game ID, disc no., version, Wii magic
    }
    w32(0x80000020, 0x0D15EA5E);  // boot magic
    w32(0x80000024, 0x00000001);
    w32(0x80000028, mem::kMem1Size);
    w32(0x8000002C, 0x00000023);  // console type: retail Wii
    w32(0x800000F8, 243000000);   // bus clock
    w32(0x800000FC, 729000000);   // CPU clock
    w32(0x80003100, mem::kMem1Size);
    w32(0x80003104, mem::kMem1Size);
    w32(0x80003118, mem::kMem2Size);
    w32(0x8000311C, mem::kMem2Size);
    w32(0x80003120, 0x93400000);
    w32(0x80003124, 0x90000800);
    w32(0x80003128, 0x933E0000);
    w32(0x80003130, 0x933E0000);
    w32(0x80003134, 0x93400000);
    w32(0x80003138, 0x00000011);  // Hollywood version
}

}  // namespace

void fatal(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::fflush(stdout);
    std::fputs("\n[fatal] ", stderr);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    auto& c = cur();
    std::fprintf(stderr, "\n  lr=%08X ctr=%08X msr=%08X r1=%08X r2=%08X r13=%08X\n", c.lr, c.ctr, c.msr, c.r[1], c.r[2],
                 c.r[13]);
    for (int i = 0; i < 32; i += 4)
        std::fprintf(stderr, "  r%-2d=%08X r%-2d=%08X r%-2d=%08X r%-2d=%08X\n", i, c.r[i], i + 1, c.r[i + 1], i + 2,
                     c.r[i + 2], i + 3, c.r[i + 3]);
    std::fprintf(stderr, "  mmio: %llu reads, %llu writes\n", (unsigned long long)g_mmio.reads,
                 (unsigned long long)g_mmio.writes);
    std::fprintf(stderr, "  arenas: MEM1 %08X-%08X  MEM2 %08X-%08X\n", r32(game::profile().mem1_lo),
                 r32(game::profile().mem1_hi), r32(game::profile().mem2_lo), r32(game::profile().mem2_hi));
    std::fprintf(stderr, "  interrupt handler %s: %08X (OS irq %d)\n", g_in_handler ? "RUNNING" : "last", g_last_handler,
                 g_last_irq);
    // WL_PEEK="addr:len,addr:len,*addr:len" dumps guest memory (a leading * dereferences once).
    if (const char* peek = std::getenv("WL_PEEK")) {
        std::string spec = peek;
        size_t at = 0;
        while (at < spec.size()) {
            size_t comma = spec.find(',', at);
            std::string item = spec.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
            at = comma == std::string::npos ? spec.size() : comma + 1;
            bool deref = !item.empty() && item[0] == '*';
            uint32_t a = (uint32_t)std::stoul(item.substr(deref ? 1 : 0), nullptr, 16);
            uint32_t len = item.find(':') != std::string::npos ? (uint32_t)std::stoul(item.substr(item.find(':') + 1), nullptr, 16) : 0x40;
            if (deref && mem::is_ram(a, 4)) a = r32(a);
            std::fprintf(stderr, "  peek %08X:", a);
            for (uint32_t i = 0; i < len; i += 4) {
                if (!mem::is_ram(a + i, 4)) { std::fprintf(stderr, " (unmapped)"); break; }
                if (i % 32 == 0) std::fprintf(stderr, "\n    %08X:", a + i);
                std::fprintf(stderr, " %08X", r32(a + i));
            }
            std::fputc('\n', stderr);
        }
    }
    std::fflush(stderr);
    std::exit(3);
}

extern std::atomic<uint64_t> g_log_progress;
Prof g_prof;
bool g_prof_on = std::getenv("WL_PROFILE") != nullptr;
uint64_t g_cyc[16] = {};
bool g_cyc_on = std::getenv("WL_CYC") != nullptr;
uint64_t qpc() {
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    return (uint64_t)v.QuadPart;
}
double qpc_ms(uint64_t ticks) {
    static const double f = [] { LARGE_INTEGER v; QueryPerformanceFrequency(&v); return (double)v.QuadPart; }();
    return ticks * 1000.0 / f;
}
constexpr size_t kRecent = 400;
std::string g_recent[kRecent];
size_t g_recent_pos = 0;
std::mutex g_recent_mu;
void log(const char* tag, const char* fmt, ...) {
    g_log_progress++;
    va_list ap;
    va_start(ap, fmt);
    if (video::capturing() && std::strcmp(tag, "draw") == 0) {  // frame capture: draw log to file only
        char line[1024];
        std::vsnprintf(line, sizeof line, fmt, ap);
        va_end(ap);
        video::capture_write(line);
        return;
    }
    char line[1024];
    std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    std::printf("[%s] %s\n", tag, line);
    if (std::strcmp(tag, "draw") != 0) {  // keep recent log lines for frame captures
        std::lock_guard<std::mutex> lk(g_recent_mu);
        g_recent[g_recent_pos++ % kRecent] = std::string("[") + tag + "] " + line;
    }
}

void recent_log(FILE* o) {
    std::lock_guard<std::mutex> lk(g_recent_mu);
    size_t n = std::min<size_t>(g_recent_pos, kRecent);
    for (size_t i = g_recent_pos - n; i < g_recent_pos; i++) std::fprintf(o, "%s\n", g_recent[i % kRecent].c_str());
}

uint32_t call(PPCContext& ctx, uint32_t addr, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    ctx.r[3] = a0; ctx.r[4] = a1; ctx.r[5] = a2; ctx.r[6] = a3;
    ctx.lr = 0;
    ppc_lookup(ctx, addr)(ctx, mem::base());
    return ctx.r[3];
}

std::atomic<uint64_t> g_tb_skipped{0};  // paused time, hidden from the guest
// Guest timebase from the CPU's invariant TSC (one instruction; QueryPerformanceCounter was ~10%
// of the game thread). Calibrated against QPC once, at the first call.
uint64_t timebase() {
    struct Cal { uint64_t tsc0; double mul; };
    static const Cal cal = [] {
        LARGE_INTEGER f, q0, q1;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&q0);
        uint64_t t0 = __rdtsc();
        Sleep(40);
        QueryPerformanceCounter(&q1);
        uint64_t t1 = __rdtsc();
        double tsc_hz = (double)(t1 - t0) * (double)f.QuadPart / (double)(q1.QuadPart - q0.QuadPart);
        return Cal{t0, (double)kTbHz / tsc_hz};
    }();
    return (uint64_t)((double)(__rdtsc() - cal.tsc0) * cal.mul) - g_tb_skipped.load(std::memory_order_relaxed);
}
void timebase_skip(uint64_t ticks) { g_tb_skipped.fetch_add(ticks, std::memory_order_relaxed); }

}  // namespace rt

using namespace rt;
namespace rt::replay { int run(const char* file, int passes); }

// ---------------- hooks called from generated code ----------------

PPCFunc ppc_lookup(PPCContext& ctx, uint32_t guest) {
    (void)ctx;
    if (guest - g_code_base < g_code_size && !(guest & 3))
        if (PPCFunc f = g_lookup[(guest - g_code_base) / 4]) return f;
    fatal("indirect branch to %08X: no recompiled function there", guest);
}

uint32_t ppc_mmio_read(PPCContext& ctx, uint32_t ea, int size) {
    g_mmio.reads++;
    // A register read may be the game checking on the GPU: publish what it has queued (no wait:
    // blocking here starves the game thread, and with it the 3 ms audio frames).
    gpu::flush();
    uint64_t n = g_trace_mmio ? ++g_mmio.by_addr[ea] : 0;  // per-address counts only when tracing
    if (ea == g_mmio.last_read) {
        if (++g_mmio.same_read_streak > kSpinLimit) fatal("guest is spinning on %s register %08X", mmio_name(ea), ea);
        if ((g_mmio.same_read_streak & 0xFFF) == 0) irq_safe_point(ctx);  // polling loops may wait on interrupts
    } else {
        g_mmio.last_read = ea;
        g_mmio.same_read_streak = 0;
    }
    uint32_t v = hw_read(ea, size);
    if (g_trace_mmio && n <= 3) log("mmio", "read%-2d %-7s %08X -> %08X", size * 8, mmio_name(ea), ea, v);
    return v;
}

void ppc_mmio_write(PPCContext& ctx, uint32_t ea, uint32_t v, int size) {
    (void)ctx;
    g_mmio.writes++;
    uint64_t n = g_trace_mmio ? ++g_mmio.by_addr[ea] : 0;
    if (g_trace_mmio && n <= 3) log("mmio", "write%-2d %-7s %08X = %08X", size * 8, mmio_name(ea), ea, v);
    hw_write(ea, v, size);
}

void ppc_unimplemented(PPCContext& ctx, uint32_t pc, uint32_t insn) {
    (void)ctx;
    fatal("unimplemented instruction %08X at %08X", insn, pc);
}

void ppc_fell_off(PPCContext& ctx, uint32_t pc) {
    (void)ctx;
    fatal("execution fell off the end of a function into %08X", pc);
}

void ppc_trap(PPCContext& ctx, uint32_t pc) {
    (void)ctx;
    fatal("guest trap (tw/twi) at %08X", pc);
}

void ppc_syscall(PPCContext& ctx, uint32_t pc) { (void)ctx; (void)pc; }

void ppc_rfi(PPCContext& ctx, uint32_t pc) {
    (void)ctx;
    fatal("rfi at %08X: guest exception return reached recompiled code", pc);
}

void ppc_mtmsr(PPCContext& ctx, uint32_t v) {
    ctx.msr = v;
    if (v & 0x8000) irq_safe_point(ctx);
}

uint32_t ppc_mfspr(PPCContext& ctx, uint32_t spr) {
    switch (spr) {
    case 22: return dec_read();
    case 268: return (uint32_t)timebase();          // TBL
    case 269: return (uint32_t)(timebase() >> 32);  // TBU
    case 287: return 0x00087102;                    // PVR: Broadway
    case 920: return ctx.spr[920] & ~0xF0u;         // HID2: DMA queue length always 0
    default: return ctx.spr[spr & 1023];
    }
}

// Locked-cache DMA. DMA_U (922): bits 5-31 memory address, bits 0-4 length (high).
// DMA_L (923): bits 5-31 locked-cache address, bit 4 direction (1 = memory -> cache),
// bits 2-3 length (low), bit 1 trigger, bit 0 flush. Length is in 32-byte blocks, 0 = 128.
// Transfers complete immediately, so the queue is always empty.
static void locked_cache_dma(PPCContext& ctx, uint32_t dmal) {
    uint32_t dmau = ctx.spr[922];
    uint32_t mem = dmau & ~31u, lc = dmal & ~31u;
    uint32_t blocks = ((dmau & 31) << 2) | ((dmal >> 2) & 3);
    if (!blocks) blocks = 128;
    uint32_t len = blocks * 32;
    if (mem < 0x80000000u) mem |= 0x80000000u;  // physical -> cached virtual
    if (lc < 0x80000000u) lc |= 0xE0000000u;
    if (!mem::is_ram(mem, len) || !mem::is_ram(lc, len)) {
        log("rt", "locked-cache DMA out of range: mem %08X lc %08X len %u", mem, lc, len);
        return;
    }
    uint8_t* b = mem::base();
    if (dmal & 0x10) std::memcpy(b + lc, b + mem, len);  // load: memory -> locked cache
    else std::memcpy(b + mem, b + lc, len);              // store: locked cache -> memory
}

void ppc_mtspr(PPCContext& ctx, uint32_t spr, uint32_t v) {
    if (spr == 923 && (v & 2)) {
        locked_cache_dma(ctx, v);
        v &= ~2u;  // trigger bit clears when the transfer is done
    }
    ctx.spr[spr & 1023] = v;
    if (spr == 22) dec_write(v);
}

void ppc_dcbz_l(PPCContext& ctx, uint8_t* base, uint32_t ea) {
    (void)ctx;
    std::memset(base + (ea & ~31u), 0, 32);
}

// ---------------- entry ----------------

// Run from the project folder no matter where the exe was launched from: walk up from the
// exe's directory to the first folder that holds a game folder or a disc image (else: the exe's folder).
static void find_project_root() {
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::filesystem::path dir = std::filesystem::path(buf).parent_path();
    std::error_code ec;
    std::filesystem::current_path(dir, ec);  // loader-only install: the exe's folder (game/ is created there)
    for (int i = 0; i < 6 && !dir.empty(); i++, dir = dir.parent_path()) {
        bool here = std::filesystem::is_directory(dir / "game", ec);
        for (auto& e : std::filesystem::directory_iterator(dir, ec)) {
            if (here) break;
            std::string ext = e.path().extension().string();
            for (auto& c : ext) c = (char)std::tolower((unsigned char)c);
            here = ext == ".wbfs" || ext == ".iso" || ext == ".rvz" || ext == ".wia" || ext == ".ciso";
        }
        if (here) {
            std::filesystem::current_path(dir, ec);
            return;
        }
        if (dir == dir.parent_path()) break;
    }
}

// The recompiled code is the exact main.dol of the profile's game (game.h).
static bool is_supported_dol(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::vector<char> d((std::istreambuf_iterator<char>(f)), {});
    uint64_t h = 1469598103934665603ull;
    for (char c : d) h = (h ^ (uint8_t)c) * 1099511628211ull;
    return d.size() == game::profile().dol_size && h == game::profile().dol_fnv1a;
}

static int startup_error(const std::string& msg) {
    log("rt", "startup error: %s", msg.c_str());
    std::fflush(stdout);
    int r = MessageBoxA(nullptr, msg.c_str(), "Winlanders", MB_ICONERROR | MB_OK);
    log("rt", "message box closed (%d, error %lu)", r, r ? 0ul : GetLastError());
    std::fflush(stdout);
    return 1;
}

// The exe is a Windows app: without a console, output goes to winlanders.log (unless the
// launcher already redirects it). winlanders.ini [Advanced] Console = true opens a console.
static void setup_output() {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    bool redirected = h && h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_UNKNOWN;
#ifdef WL_HIGHFPS
    const char* log_name = "winlanders-highfps.log";
#else
    const char* log_name = "winlanders.log";
#endif
    if (!redirected && std::freopen(log_name, "w", stdout)) _dup2(_fileno(stdout), _fileno(stderr));
    std::setvbuf(stdout, nullptr, _IOLBF, 1 << 16);
}
static void open_console() {
    if (!AllocConsole()) return;
    std::freopen("CONOUT$", "w", stdout);
    std::freopen("CONOUT$", "w", stderr);
    std::setvbuf(stdout, nullptr, _IOLBF, 1 << 16);
}

int main(int argc, char** argv) {
    find_project_root();
    setup_output();
    // winlanders.exe [game_dir] [--game ssa|giants|<ID>] [--disc-verify] | --replay file [passes]
    // --build-game: (re)build the game's code (game\<key>.dll) from the disc, then exit.
    std::string game_dir, forced;
    bool disc_verify = false, build_game = false;
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--game") == 0 && i + 1 < argc) forced = argv[++i];
        else if (std::strcmp(argv[i], "--disc-verify") == 0) disc_verify = true;
        else if (std::strcmp(argv[i], "--build-game") == 0) build_game = true;
        else if (argv[i][0] != '-' && i == 1) game_dir = argv[i];
    }
    log("rt", "Winlanders v%s", WL_VERSION);
    config::load();
    if (config::get().console) open_console();
    g_crash_go = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (HANDLE h = CreateThread(nullptr, 1 << 20, crash_reporter, nullptr, 0, nullptr)) CloseHandle(h);
    AddVectoredExceptionHandler(1, on_crash);
    ULONG guarantee = 64 * 1024;
    SetThreadStackGuarantee(&guarantee);
    if (const char* tc = std::getenv("WL_TEST_CRASH")) {  // test the crash reporter: stack overflow on a fiber
        log("rt", "WL_TEST_CRASH=%s: crashing on purpose", tc);
        static void* main_fiber = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
        void* f = CreateFiberEx(256 << 10, 8 << 20, FIBER_FLAG_FLOAT_SWITCH, [](void*) {
            ULONG g = 64 * 1024;
            SetThreadStackGuarantee(&g);
            struct R { static int go(volatile int d) { volatile char pad[4096]; pad[0] = (char)d; return go(d + 1) + pad[0]; } };
            R::go(0);
        }, nullptr);
        SwitchToFiber(f);
        (void)main_fiber;
    }

    uint8_t* base = mem::init();
    if (argc > 3 && std::strcmp(argv[1], "--audio-replay") == 0)  // AX recording -> WAV (audio.cpp), no game
        return audio_replay(argv[2], argv[3]);
    if (argc > 2 && std::strcmp(argv[1], "--replay") == 0) {  // GX benchmark (replay.cpp), no game
        gx::init_video();
        return replay::run(argv[2], argc > 3 ? std::atoi(argv[3]) : 10);
    }
    std::string err;
    launcher::scan();  // the list lives in the launcher: `chosen` points into it
    const launcher::Game* chosen = launcher::choose(launcher::available(), forced, err);
    if (!chosen) {
        if (err.empty()) { log("rt", "no game chosen"); return 0; }  // picker closed
        return startup_error(err);
    }
    game::select(*chosen->profile);
    if (game_dir.empty()) game_dir = chosen->dir;
    std::string wbfs = chosen->image;
    log("rt", "game data in %s, disc image %s", game_dir.c_str(), wbfs.empty() ? "(none: extracted files)" : wbfs.c_str());
    std::string dtk = std::getenv("WL_DTK") ? std::getenv("WL_DTK") : "decomp-toolkit/dtk-windows-x86_64.exe";
    if (!std::filesystem::exists(game_dir + "/sys/main.dol")) {  // first run of a loader-only install
        if (!disc::setup_sys(game_dir, wbfs, dtk, err)) return startup_error(err);
    }
    if (!is_supported_dol(game_dir + "/sys/main.dol"))
        return startup_error(std::string("This disc image is not supported.\n\nWinlanders runs ") + game::profile().name +
                             " for Wii, " + game::profile().release + ". Delete the folder " + game_dir +
                             " and put that disc image next to winlanders.exe.");
    {   // the game's code: game\<key>.dll, built here from this disc's main.dol when missing or stale
        const PPCModule* mod = game_dll::load(game::profile(), game_dir + "/sys/main.dol", build_game, err);
        if (!mod) return startup_error(err);
        if (build_game) { log("rt", "--build-game: done"); return 0; }
        if (!game::bind(*mod, err)) return startup_error(err);
    }
    if (!load_dol(game_dir + "/sys/main.dol")) return startup_error("Cannot load " + game_dir + "/sys/main.dol");
    setup_lowmem(game_dir);
    {
        // Disc + FST. Files missing under game/files are pulled from the WBFS with dtk on demand.
        if (!disc::init(game_dir, wbfs, dtk)) {
            std::fprintf(stderr, "disc init failed (need %s/sys/*.bin)\n", game_dir.c_str());
            return 1;
        }
        // The apploader leaves the FST at the top of MEM1 and lowers the arena below it.
        // The game sizes its MEM1 memory budget from the remaining arena, so this must match
        // a real boot closely (top of usable MEM1 ~0x817FE8C0).
        if (disc_verify) return disc::verify_image();
        const auto& f = disc::fst();
        uint32_t fst_addr = (0x817FE8C0u - (uint32_t)f.size()) & ~31u;
        std::memcpy(mem::base() + fst_addr, f.data(), f.size());
        w32(0x80000034, fst_addr);  // arena high
        w32(0x80000038, fst_addr);  // FST location
        w32(0x8000003C, (uint32_t)f.size());
    }
    {  // the game's save directory exists on a console where it is installed
        std::error_code ec;
        char save_dir[64];
        std::snprintf(save_dir, sizeof save_dir, "nand/title/%08x/%08x/data", (uint32_t)(game::profile().title_id >> 32),
                      (uint32_t)game::profile().title_id);
        std::filesystem::create_directories(save_dir, ec);
    }
    portal::init(game::profile().roster_file, game::profile().presets_file, "figures", game::profile().generation);
    gx::init_video();
    gpu::start();
    build_lookup();
    threads_init(&g_boot_ctx);
    irq_init();
    debug_init();

    g_boot_ctx.msr = 0x00002032;  // FP, IR, DR; EE off until the OS enables it
    log("rt", "jumping to __start (%08X)", game::module().entry);
    ppc_lookup(g_boot_ctx, game::module().entry)(g_boot_ctx, base);
    log("rt", "__start returned");
    return 0;
}
