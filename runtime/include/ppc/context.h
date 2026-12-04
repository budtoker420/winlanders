// SPDX-License-Identifier: GPL-2.0-or-later
// Guest CPU state and the inline helpers used by recompiled code.
#pragma once
#ifdef WL_FREESTANDING  // game DLL, built on the player's PC (freestanding.h)
#include "freestanding.h"
#else
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#endif

#if defined(__clang__) || defined(__GNUC__)
#define PPC_LIKELY(x) __builtin_expect(!!(x), 1)
#define PPC_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define PPC_RESTRICT __restrict
#define PPC_INLINE inline __attribute__((always_inline))
#else
#define PPC_LIKELY(x) (x)
#define PPC_UNLIKELY(x) (x)
#define PPC_RESTRICT __restrict
#define PPC_INLINE __forceinline
#endif

struct PPCContext {
    uint32_t r[32];
    double f[32];    // FPR / paired-single slot 0
    double ps1[32];  // paired-single slot 1
    uint8_t cr[32];  // one byte (0/1) per CR bit: field*4 + {0 lt, 1 gt, 2 eq, 3 so}
    uint32_t lr, ctr;
    uint8_t so, ov, ca, xer_bc;
    uint32_t fpscr;
    uint32_t gqr[8];
    uint32_t msr;
    uint32_t sr[16];
    uint32_t reserve_addr;
    uint32_t spr[1024];  // everything else (HIDs, SRRs, DMA, WPAR, ...)
};

#define PPC_FUNC(name) void name(PPCContext& PPC_RESTRICT ctx, uint8_t* PPC_RESTRICT base)
#define PPC_FUNC_IMPL(name) PPC_FUNC(name)
#define PPC_EXTERN_FUNC(name) extern PPC_FUNC(name)
#define PPC_FUNC_PROLOGUE() \
    uint32_t ea;            \
    (void)ea
using PPCFunc = void (*)(PPCContext&, uint8_t*);

struct PPCFuncMapping {
    uint32_t guest;
    PPCFunc host;
};
struct PPCFuncName {
    uint32_t guest;
    const char* name;
};

// ---- Hooks implemented by the runtime ----
// The runtime hands a game DLL this table when it loads it (module.h: wl_game_init). Bump WL_GAME_ABI
// (module.h) whenever it or PPCContext changes: game DLLs built for another ABI are rebuilt.
struct WLRuntimeApi {
    uint32_t abi, size;  // WL_GAME_ABI, sizeof(WLRuntimeApi)
    uint32_t (*mmio_read)(PPCContext& ctx, uint32_t ea, int size);
    void (*mmio_write)(PPCContext& ctx, uint32_t ea, uint32_t v, int size);
    void (*lookup_miss)(PPCContext& ctx, uint32_t guest);  // does not return
    void (*unimplemented)(PPCContext& ctx, uint32_t pc, uint32_t insn);  // does not return
    void (*fell_off)(PPCContext& ctx, uint32_t pc);  // does not return
    void (*trap)(PPCContext& ctx, uint32_t pc);
    void (*syscall)(PPCContext& ctx, uint32_t pc);
    void (*rfi)(PPCContext& ctx, uint32_t pc);
    void (*mtmsr)(PPCContext& ctx, uint32_t v);
    uint32_t (*mfspr)(PPCContext& ctx, uint32_t spr);
    void (*mtspr)(PPCContext& ctx, uint32_t spr, uint32_t v);
    void (*dcbz_l)(PPCContext& ctx, uint8_t* base, uint32_t ea);
    void* (*resolve)(const char* name);  // hle_<name> overrides and ppc_hook_* functions, nullptr if unknown
};

#ifdef WL_GAME_DLL
// Inside a game DLL: forward to the runtime. Indirect branches resolve through the DLL's own table
// (filled by wl_game_init), so the hot path stays as fast as in a statically linked build.
extern const WLRuntimeApi* wl_api;
extern PPCFunc wl_lookup_table[];
extern const uint32_t wl_code_base, wl_code_size;
PPC_INLINE uint32_t ppc_mmio_read(PPCContext& ctx, uint32_t ea, int size) { return wl_api->mmio_read(ctx, ea, size); }
PPC_INLINE void ppc_mmio_write(PPCContext& ctx, uint32_t ea, uint32_t v, int size) { wl_api->mmio_write(ctx, ea, v, size); }
PPC_INLINE PPCFunc ppc_lookup(PPCContext& ctx, uint32_t guest) {
    if (PPC_LIKELY(guest - wl_code_base < wl_code_size && !(guest & 3)))
        if (PPCFunc f = wl_lookup_table[(guest - wl_code_base) / 4]) return f;
    wl_api->lookup_miss(ctx, guest);
    __builtin_unreachable();
}
[[noreturn]] PPC_INLINE void ppc_unimplemented(PPCContext& ctx, uint32_t pc, uint32_t insn) {
    wl_api->unimplemented(ctx, pc, insn);
    __builtin_unreachable();
}
[[noreturn]] PPC_INLINE void ppc_fell_off(PPCContext& ctx, uint32_t pc) {
    wl_api->fell_off(ctx, pc);
    __builtin_unreachable();
}
PPC_INLINE void ppc_trap(PPCContext& ctx, uint32_t pc) { wl_api->trap(ctx, pc); }
PPC_INLINE void ppc_syscall(PPCContext& ctx, uint32_t pc) { wl_api->syscall(ctx, pc); }
PPC_INLINE void ppc_rfi(PPCContext& ctx, uint32_t pc) { wl_api->rfi(ctx, pc); }
PPC_INLINE void ppc_mtmsr(PPCContext& ctx, uint32_t v) { wl_api->mtmsr(ctx, v); }
PPC_INLINE uint32_t ppc_mfspr(PPCContext& ctx, uint32_t spr) { return wl_api->mfspr(ctx, spr); }
PPC_INLINE void ppc_mtspr(PPCContext& ctx, uint32_t spr, uint32_t v) { wl_api->mtspr(ctx, spr, v); }
PPC_INLINE void ppc_dcbz_l(PPCContext& ctx, uint8_t* base, uint32_t ea) { wl_api->dcbz_l(ctx, base, ea); }
#else
uint32_t ppc_mmio_read(PPCContext& ctx, uint32_t ea, int size);
void ppc_mmio_write(PPCContext& ctx, uint32_t ea, uint32_t v, int size);
PPCFunc ppc_lookup(PPCContext& ctx, uint32_t guest);
[[noreturn]] void ppc_unimplemented(PPCContext& ctx, uint32_t pc, uint32_t insn);
[[noreturn]] void ppc_fell_off(PPCContext& ctx, uint32_t pc);
void ppc_trap(PPCContext& ctx, uint32_t pc);
void ppc_syscall(PPCContext& ctx, uint32_t pc);
void ppc_rfi(PPCContext& ctx, uint32_t pc);
void ppc_mtmsr(PPCContext& ctx, uint32_t v);
uint32_t ppc_mfspr(PPCContext& ctx, uint32_t spr);
void ppc_mtspr(PPCContext& ctx, uint32_t spr, uint32_t v);
void ppc_dcbz_l(PPCContext& ctx, uint8_t* base, uint32_t ea);
#endif

#define PPC_CALL_INDIRECT(addr) ppc_lookup(ctx, (addr))(ctx, base)

namespace ppc {

PPC_INLINE uint32_t bswap32(uint32_t v) { return __builtin_bswap32(v); }
PPC_INLINE uint32_t bswap16(uint32_t v) { return __builtin_bswap16((uint16_t)v); }
PPC_INLINE uint64_t bswap64(uint64_t v) { return __builtin_bswap64(v); }
PPC_INLINE double from_bits(uint64_t v) { return std::bit_cast<double>(v); }
PPC_INLINE uint64_t to_bits(double d) { return std::bit_cast<uint64_t>(d); }
PPC_INLINE uint32_t flo32(double d) { return (uint32_t)to_bits(d); }

// Hardware registers: 0xCC000000-0xCDFFFFFF (GC-legacy + Hollywood). Includes the GX FIFO at 0xCC008000.
PPC_INLINE bool is_mmio(uint32_t ea) { return (ea & 0xFE000000u) == 0xCC000000u; }

// ---- Raw big-endian memory ----
PPC_INLINE uint32_t raw_ld8(uint8_t* base, uint32_t ea) { return base[ea]; }
PPC_INLINE uint32_t raw_ld16(uint8_t* base, uint32_t ea) { uint16_t v; std::memcpy(&v, base + ea, 2); return bswap16(v); }
PPC_INLINE uint32_t raw_ld32(uint8_t* base, uint32_t ea) { uint32_t v; std::memcpy(&v, base + ea, 4); return bswap32(v); }
PPC_INLINE uint64_t raw_ld64(uint8_t* base, uint32_t ea) { uint64_t v; std::memcpy(&v, base + ea, 8); return bswap64(v); }
PPC_INLINE void raw_st8(uint8_t* base, uint32_t ea, uint32_t v) { base[ea] = (uint8_t)v; }
PPC_INLINE void raw_st16(uint8_t* base, uint32_t ea, uint32_t v) { uint16_t x = (uint16_t)bswap16(v); std::memcpy(base + ea, &x, 2); }
PPC_INLINE void raw_st32(uint8_t* base, uint32_t ea, uint32_t v) { uint32_t x = bswap32(v); std::memcpy(base + ea, &x, 4); }
PPC_INLINE void raw_st64(uint8_t* base, uint32_t ea, uint64_t v) { uint64_t x = bswap64(v); std::memcpy(base + ea, &x, 8); }

// ---- Checked accessors (may hit MMIO) ----
PPC_INLINE uint32_t ld8(PPCContext& ctx, uint8_t* base, uint32_t ea) {
    if (PPC_UNLIKELY(is_mmio(ea))) return ppc_mmio_read(ctx, ea, 1);
    return raw_ld8(base, ea);
}
PPC_INLINE uint32_t ld16(PPCContext& ctx, uint8_t* base, uint32_t ea) {
    if (PPC_UNLIKELY(is_mmio(ea))) return ppc_mmio_read(ctx, ea, 2);
    return raw_ld16(base, ea);
}
PPC_INLINE uint32_t ld32(PPCContext& ctx, uint8_t* base, uint32_t ea) {
    if (PPC_UNLIKELY(is_mmio(ea))) return ppc_mmio_read(ctx, ea, 4);
    return raw_ld32(base, ea);
}
PPC_INLINE uint64_t ld64(PPCContext& ctx, uint8_t* base, uint32_t ea) {
    if (PPC_UNLIKELY(is_mmio(ea)))
        return (uint64_t)ppc_mmio_read(ctx, ea, 4) << 32 | ppc_mmio_read(ctx, ea + 4, 4);
    return raw_ld64(base, ea);
}
PPC_INLINE void st8(PPCContext& ctx, uint8_t* base, uint32_t ea, uint32_t v) {
    if (PPC_UNLIKELY(is_mmio(ea))) return ppc_mmio_write(ctx, ea, v & 0xFF, 1);
    raw_st8(base, ea, v);
}
PPC_INLINE void st16(PPCContext& ctx, uint8_t* base, uint32_t ea, uint32_t v) {
    if (PPC_UNLIKELY(is_mmio(ea))) return ppc_mmio_write(ctx, ea, v & 0xFFFF, 2);
    raw_st16(base, ea, v);
}
PPC_INLINE void st32(PPCContext& ctx, uint8_t* base, uint32_t ea, uint32_t v) {
    if (PPC_UNLIKELY(is_mmio(ea))) return ppc_mmio_write(ctx, ea, v, 4);
    raw_st32(base, ea, v);
}
PPC_INLINE void st64(PPCContext& ctx, uint8_t* base, uint32_t ea, uint64_t v) {
    if (PPC_UNLIKELY(is_mmio(ea))) {
        ppc_mmio_write(ctx, ea, (uint32_t)(v >> 32), 4);
        ppc_mmio_write(ctx, ea + 4, (uint32_t)v, 4);
        return;
    }
    raw_st64(base, ea, v);
}

PPC_INLINE double ldf32(PPCContext& ctx, uint8_t* base, uint32_t ea) { return (double)std::bit_cast<float>(ld32(ctx, base, ea)); }
PPC_INLINE double ldf64(PPCContext& ctx, uint8_t* base, uint32_t ea) { return from_bits(ld64(ctx, base, ea)); }
PPC_INLINE void stf32(PPCContext& ctx, uint8_t* base, uint32_t ea, double v) { st32(ctx, base, ea, std::bit_cast<uint32_t>((float)v)); }
PPC_INLINE void stf64(PPCContext& ctx, uint8_t* base, uint32_t ea, double v) { st64(ctx, base, ea, to_bits(v)); }

PPC_INLINE double raw_ldf32(uint8_t* base, uint32_t ea) { return (double)std::bit_cast<float>(raw_ld32(base, ea)); }
PPC_INLINE double raw_ldf64(uint8_t* base, uint32_t ea) { return from_bits(raw_ld64(base, ea)); }
PPC_INLINE void raw_stf32(uint8_t* base, uint32_t ea, double v) { raw_st32(base, ea, std::bit_cast<uint32_t>((float)v)); }
PPC_INLINE void raw_stf64(uint8_t* base, uint32_t ea, double v) { raw_st64(base, ea, to_bits(v)); }

// ---- Integer helpers ----
PPC_INLINE void cmps(PPCContext& ctx, int crf, int32_t a, int32_t b) {
    uint8_t* c = ctx.cr + crf * 4;
    c[0] = a < b; c[1] = a > b; c[2] = a == b; c[3] = ctx.so;
}
PPC_INLINE void cmpu(PPCContext& ctx, int crf, uint32_t a, uint32_t b) {
    uint8_t* c = ctx.cr + crf * 4;
    c[0] = a < b; c[1] = a > b; c[2] = a == b; c[3] = ctx.so;
}
PPC_INLINE void rec(PPCContext& ctx, uint32_t v) { cmps(ctx, 0, (int32_t)v, 0); }

PPC_INLINE uint32_t addc(PPCContext& ctx, uint32_t a, uint32_t b, uint32_t c) {
    uint64_t t = (uint64_t)a + b + c;
    ctx.ca = (uint8_t)(t >> 32);
    return (uint32_t)t;
}
PPC_INLINE void set_ov_add(PPCContext& ctx, uint32_t a, uint32_t b, uint32_t c) {
    uint32_t r = a + b + c;
    ctx.ov = (uint8_t)((((a ^ r) & (b ^ r)) >> 31) & 1);
    ctx.so |= ctx.ov;
}
PPC_INLINE void set_ov_mul(PPCContext& ctx, uint32_t a, uint32_t b) {
    int64_t r = (int64_t)(int32_t)a * (int32_t)b;
    ctx.ov = r != (int64_t)(int32_t)r;
    ctx.so |= ctx.ov;
}
PPC_INLINE void set_ov_divw(PPCContext& ctx, uint32_t a, uint32_t b) {
    ctx.ov = b == 0 || (a == 0x80000000u && b == 0xFFFFFFFFu);
    ctx.so |= ctx.ov;
}
// TODO(accuracy): verify Broadway's undefined divide results against hardware.
PPC_INLINE uint32_t divw(uint32_t a, uint32_t b) {
    if (PPC_UNLIKELY(b == 0 || (a == 0x80000000u && b == 0xFFFFFFFFu)))
        return ((int32_t)a < 0) ? 0xFFFFFFFFu : 0;
    return (uint32_t)((int32_t)a / (int32_t)b);
}
PPC_INLINE uint32_t divwu(uint32_t a, uint32_t b) { return b ? a / b : 0; }
PPC_INLINE uint32_t slw(uint32_t s, uint32_t b) { return (b & 0x20) ? 0 : s << (b & 31); }
PPC_INLINE uint32_t srw(uint32_t s, uint32_t b) { return (b & 0x20) ? 0 : s >> (b & 31); }
PPC_INLINE uint32_t sraw(PPCContext& ctx, uint32_t s, uint32_t b) {
    int32_t v = (int32_t)s;
    uint32_t n = b & 0x3F;
    if (n > 31) {
        ctx.ca = v < 0;
        return (uint32_t)(v >> 31);
    }
    ctx.ca = v < 0 && n && (s & ((1u << n) - 1));
    return (uint32_t)(v >> n);
}
PPC_INLINE uint32_t srawi(PPCContext& ctx, uint32_t s, uint32_t n) {
    int32_t v = (int32_t)s;
    ctx.ca = v < 0 && n && (s & ((1u << n) - 1));
    return (uint32_t)(v >> n);
}
PPC_INLINE bool trap_cond(uint32_t to, uint32_t a, uint32_t b) {
    int32_t sa = (int32_t)a, sb = (int32_t)b;
    return ((to & 16) && sa < sb) || ((to & 8) && sa > sb) || ((to & 4) && a == b) ||
           ((to & 2) && a < b) || ((to & 1) && a > b);
}

// ---- CR / XER ----
PPC_INLINE uint32_t mfcr(PPCContext& ctx) {
    uint32_t v = 0;
    for (int i = 0; i < 32; i++) v |= (uint32_t)ctx.cr[i] << (31 - i);
    return v;
}
PPC_INLINE void mtcrf(PPCContext& ctx, uint32_t crm, uint32_t v) {
    for (int f = 0; f < 8; f++)
        if (crm & (0x80u >> f))
            for (int i = 0; i < 4; i++) ctx.cr[f * 4 + i] = (v >> (31 - (f * 4 + i))) & 1;
}
PPC_INLINE uint32_t get_xer(PPCContext& ctx) {
    return (uint32_t)ctx.so << 31 | (uint32_t)ctx.ov << 30 | (uint32_t)ctx.ca << 29 | ctx.xer_bc;
}
PPC_INLINE void set_xer(PPCContext& ctx, uint32_t v) {
    ctx.so = (v >> 31) & 1; ctx.ov = (v >> 30) & 1; ctx.ca = (v >> 29) & 1; ctx.xer_bc = v & 0x7F;
}
PPC_INLINE void mcrxr(PPCContext& ctx, int crf) {
    uint8_t* c = ctx.cr + crf * 4;
    c[0] = ctx.so; c[1] = ctx.ov; c[2] = ctx.ca; c[3] = 0;
    ctx.so = ctx.ov = ctx.ca = 0;
}

// ---- Floating point ----
PPC_INLINE double sgl(double x) { return (double)(float)x; }
// Gekko rounds the frC operand of single-precision multiplies to 25 bits of mantissa.
PPC_INLINE double force25(double d) {
    uint64_t i = to_bits(d);
    i = (i & 0xFFFFFFFFF8000000ull) + (i & 0x8000000ull);
    return from_bits(i);
}
// TODO(accuracy): replace with Broadway's estimate tables (results differ in the low bits).
PPC_INLINE double fres(double x) { return sgl(1.0 / x); }
PPC_INLINE double frsqrte(double x) { return 1.0 / std::sqrt(x); }
PPC_INLINE double frsqrte_ps(double x) { return sgl(1.0 / std::sqrt(x)); }
PPC_INLINE double fctiw_sat(double r) {
    int32_t v;
    if (std::isnan(r)) v = INT32_MIN;
    else if (r >= 2147483648.0) v = INT32_MAX;
    else if (r < -2147483648.0) v = INT32_MIN;
    else v = (int32_t)r;
    return from_bits(0xFFF8000000000000ull | (uint32_t)v);
}
PPC_INLINE double fctiwz(double x) { return fctiw_sat(std::trunc(x)); }
PPC_INLINE double fctiw(double x) { return fctiw_sat(std::nearbyint(x)); }  // TODO: honour FPSCR[RN]
PPC_INLINE void fcmp(PPCContext& ctx, int crf, double a, double b) {
    uint8_t* c = ctx.cr + crf * 4;
    if (std::isnan(a) || std::isnan(b)) { c[0] = c[1] = c[2] = 0; c[3] = 1; }
    else { c[0] = a < b; c[1] = a > b; c[2] = a == b; c[3] = 0; }
    ctx.fpscr = (ctx.fpscr & ~0xF000u) | (uint32_t)(c[0] << 15 | c[1] << 14 | c[2] << 13 | c[3] << 12);
}
PPC_INLINE void frec(PPCContext& ctx) {  // Rc=1 on FP ops: CR1 <- FPSCR[FX,FEX,VX,OX]
    for (int i = 0; i < 4; i++) ctx.cr[4 + i] = (ctx.fpscr >> (31 - i)) & 1;
}
PPC_INLINE void mtfsf(PPCContext& ctx, uint32_t fm, double v) {
    uint32_t bits = flo32(v), mask = 0;
    for (int i = 0; i < 8; i++)
        if (fm & (0x80u >> i)) mask |= 0xF0000000u >> (i * 4);
    ctx.fpscr = (ctx.fpscr & ~mask) | (bits & mask);
}
PPC_INLINE void mtfsfi(PPCContext& ctx, uint32_t crf, uint32_t imm) {
    uint32_t sh = 28 - crf * 4;
    ctx.fpscr = (ctx.fpscr & ~(0xFu << sh)) | (imm << sh);
}
PPC_INLINE void mcrfs(PPCContext& ctx, uint32_t crfd, uint32_t crfs) {
    uint32_t sh = 28 - crfs * 4;
    for (int i = 0; i < 4; i++) ctx.cr[crfd * 4 + i] = (ctx.fpscr >> (sh + 3 - i)) & 1;
}

// ---- Paired-single quantized load/store ----
// 2^s for s in [-32, 31]: built directly from the exponent bits (exact; std::ldexp is a slow libcall
// and quantized loads/stores are hot in the game's skinning code).
PPC_INLINE float ldexp_scale(int s) { return std::bit_cast<float>((uint32_t)(127 + s) << 23); }
PPC_INLINE int sext6(uint32_t v) { return (int)((v ^ 0x20) - 0x20); }
PPC_INLINE uint32_t psq_size(uint32_t type) { return type == 4 || type == 6 ? 1 : type == 5 || type == 7 ? 2 : 4; }

PPC_INLINE double psq_ld1(PPCContext& ctx, uint8_t* base, uint32_t ea, uint32_t type, float scale) {
    switch (type) {
    case 4: return (double)((float)(uint8_t)ld8(ctx, base, ea) * scale);
    case 5: return (double)((float)(uint16_t)ld16(ctx, base, ea) * scale);
    case 6: return (double)((float)(int8_t)ld8(ctx, base, ea) * scale);
    case 7: return (double)((float)(int16_t)ld16(ctx, base, ea) * scale);
    default: return (double)std::bit_cast<float>(ld32(ctx, base, ea));
    }
}
PPC_INLINE void psq_load(PPCContext& ctx, uint8_t* base, int frd, uint32_t ea, uint32_t w, uint32_t i) {
    uint32_t g = ctx.gqr[i];
    uint32_t type = (g >> 16) & 7;
    float scale = ldexp_scale(-sext6((g >> 24) & 0x3F));
    double p0 = psq_ld1(ctx, base, ea, type, scale);
    double p1 = w ? 1.0 : psq_ld1(ctx, base, ea + psq_size(type), type, scale);
    ctx.f[frd] = p0;
    ctx.ps1[frd] = p1;
}
template <class T>
PPC_INLINE uint32_t quantize(double v, float scale) {
    float x = (float)v * scale;
    constexpr bool is_signed = (T)-1 < (T)0;  // T: an 8- or 16-bit integer
    constexpr float lo = is_signed ? -(float)(1u << (sizeof(T) * 8 - 1)) : 0.0f;
    constexpr float hi = is_signed ? (float)((1u << (sizeof(T) * 8 - 1)) - 1) : (float)((1u << (sizeof(T) * 8)) - 1);
    if (!(x > lo)) x = lo;  // also catches NaN
    if (x > hi) x = hi;
    return (uint32_t)(T)x;
}
PPC_INLINE void psq_st1(PPCContext& ctx, uint8_t* base, uint32_t ea, uint32_t type, float scale, double v) {
    switch (type) {
    case 4: st8(ctx, base, ea, quantize<uint8_t>(v, scale)); break;
    case 5: st16(ctx, base, ea, quantize<uint16_t>(v, scale)); break;
    case 6: st8(ctx, base, ea, quantize<int8_t>(v, scale)); break;
    case 7: st16(ctx, base, ea, quantize<int16_t>(v, scale)); break;
    default: stf32(ctx, base, ea, v); break;
    }
}
PPC_INLINE void psq_store(PPCContext& ctx, uint8_t* base, int frs, uint32_t ea, uint32_t w, uint32_t i) {
    uint32_t g = ctx.gqr[i];
    uint32_t type = g & 7;
    float scale = ldexp_scale(sext6((g >> 8) & 0x3F));
    psq_st1(ctx, base, ea, type, scale, ctx.f[frs]);
    if (!w) psq_st1(ctx, base, ea + psq_size(type), type, scale, ctx.ps1[frs]);
}

// ---- Cache / string ops ----
PPC_INLINE void dcbz(PPCContext& ctx, uint8_t* base, uint32_t ea) {
    (void)ctx;
    std::memset(base + (ea & ~31u), 0, 32);
}
inline void lswi(PPCContext& ctx, uint8_t* base, uint32_t rd, uint32_t ea, uint32_t nb) {
    uint32_t r = rd - 1;
    for (uint32_t i = 0; i < nb; i++) {
        if ((i & 3) == 0) { r = (r + 1) & 31; ctx.r[r] = 0; }
        ctx.r[r] |= ld8(ctx, base, ea + i) << (24 - 8 * (i & 3));
    }
}
inline void stswi(PPCContext& ctx, uint8_t* base, uint32_t rs, uint32_t ea, uint32_t nb) {
    uint32_t r = rs - 1;
    for (uint32_t i = 0; i < nb; i++) {
        if ((i & 3) == 0) r = (r + 1) & 31;
        st8(ctx, base, ea + i, (ctx.r[r] >> (24 - 8 * (i & 3))) & 0xFF);
    }
}
inline void lswx(PPCContext& ctx, uint8_t* base, uint32_t rd, uint32_t ea) { lswi(ctx, base, rd, ea, ctx.xer_bc); }
inline void stswx(PPCContext& ctx, uint8_t* base, uint32_t rs, uint32_t ea) { stswi(ctx, base, rs, ea, ctx.xer_bc); }

}  // namespace ppc

// Accessor macros used by generated code. *_FAST skips the MMIO check (stack/small-data bases).
#define PPC_LD8(ea) ppc::ld8(ctx, base, (ea))
#define PPC_LD16(ea) ppc::ld16(ctx, base, (ea))
#define PPC_LD32(ea) ppc::ld32(ctx, base, (ea))
#define PPC_LDF32(ea) ppc::ldf32(ctx, base, (ea))
#define PPC_LDF64(ea) ppc::ldf64(ctx, base, (ea))
#define PPC_ST8(ea, v) ppc::st8(ctx, base, (ea), (v))
#define PPC_ST16(ea, v) ppc::st16(ctx, base, (ea), (v))
#define PPC_ST32(ea, v) ppc::st32(ctx, base, (ea), (v))
#define PPC_STF32(ea, v) ppc::stf32(ctx, base, (ea), (v))
#define PPC_STF64(ea, v) ppc::stf64(ctx, base, (ea), (v))
#define PPC_LD8_FAST(ea) ppc::raw_ld8(base, (ea))
#define PPC_LD16_FAST(ea) ppc::raw_ld16(base, (ea))
#define PPC_LD32_FAST(ea) ppc::raw_ld32(base, (ea))
#define PPC_LDF32_FAST(ea) ppc::raw_ldf32(base, (ea))
#define PPC_LDF64_FAST(ea) ppc::raw_ldf64(base, (ea))
#define PPC_ST8_FAST(ea, v) ppc::raw_st8(base, (ea), (v))
#define PPC_ST16_FAST(ea, v) ppc::raw_st16(base, (ea), (v))
#define PPC_ST32_FAST(ea, v) ppc::raw_st32(base, (ea), (v))
#define PPC_STF32_FAST(ea, v) ppc::raw_stf32(base, (ea), (v))
#define PPC_STF64_FAST(ea, v) ppc::raw_stf64(base, (ea), (v))
