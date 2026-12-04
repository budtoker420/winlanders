// SPDX-License-Identifier: GPL-2.0-or-later
// Broadway (PowerPC 750CL + Gekko paired-single extensions) instruction decoding.
#pragma once
#include <cstdint>
#include <string_view>

namespace ppc {

// ---- Field extractors (big-endian bit numbering in comments) ----
inline uint32_t OPCD(uint32_t u) { return u >> 26; }
inline uint32_t RD(uint32_t u) { return (u >> 21) & 31; }   // also rS, frD, frS, BO, TO
inline uint32_t RA(uint32_t u) { return (u >> 16) & 31; }   // also BI, frA
inline uint32_t RB(uint32_t u) { return (u >> 11) & 31; }   // also SH, NB, frB
inline uint32_t RC(uint32_t u) { return (u >> 6) & 31; }    // frC, MB
inline uint32_t MB(uint32_t u) { return (u >> 6) & 31; }
inline uint32_t ME(uint32_t u) { return (u >> 1) & 31; }
inline int32_t SIMM(uint32_t u) { return (int16_t)(u & 0xFFFF); }
inline uint32_t UIMM(uint32_t u) { return u & 0xFFFF; }
inline uint32_t XO10(uint32_t u) { return (u >> 1) & 0x3FF; }
inline uint32_t XO9(uint32_t u) { return (u >> 1) & 0x1FF; }
inline uint32_t XO6(uint32_t u) { return (u >> 1) & 0x3F; }
inline uint32_t XO5(uint32_t u) { return (u >> 1) & 0x1F; }
inline bool Rc(uint32_t u) { return u & 1; }
inline bool LK(uint32_t u) { return u & 1; }
inline bool AA(uint32_t u) { return (u >> 1) & 1; }
inline bool OE(uint32_t u) { return (u >> 10) & 1; }
inline uint32_t CRFD(uint32_t u) { return (u >> 23) & 7; }
inline uint32_t CRFS(uint32_t u) { return (u >> 18) & 7; }
inline uint32_t CMP_L(uint32_t u) { return (u >> 21) & 1; }
inline uint32_t CRM(uint32_t u) { return (u >> 12) & 0xFF; }
inline uint32_t FM(uint32_t u) { return (u >> 17) & 0xFF; }
inline uint32_t SPR(uint32_t u) { return ((u >> 16) & 31) | (((u >> 11) & 31) << 5); }
inline uint32_t SR(uint32_t u) { return (u >> 16) & 15; }
inline uint32_t FPSCR_IMM(uint32_t u) { return (u >> 12) & 15; }
inline int32_t BD(uint32_t u) { return (int16_t)(u & 0xFFFC); }
inline int32_t LI(uint32_t u) {
    int32_t v = (int32_t)(u & 0x03FFFFFC);
    return (v << 6) >> 6;  // sign-extend 26 bits
}
// Paired-single quantized load/store (D-form: psq_l/psq_st)
inline uint32_t PSQ_W(uint32_t u) { return (u >> 15) & 1; }
inline uint32_t PSQ_I(uint32_t u) { return (u >> 12) & 7; }
inline int32_t PSQ_D(uint32_t u) { return ((int32_t)(u << 20)) >> 20; }  // sign-extend 12 bits
// Paired-single quantized load/store (X-form: psq_lx/psq_stx)
inline uint32_t PSQX_W(uint32_t u) { return (u >> 10) & 1; }
inline uint32_t PSQX_I(uint32_t u) { return (u >> 7) & 7; }

// Rotate mask for rlw* (big-endian bit numbering).
inline uint32_t rot_mask(uint32_t mb, uint32_t me) {
    uint32_t a = 0xFFFFFFFFu >> mb;
    uint32_t b = 0xFFFFFFFFu << (31 - me);
    return mb <= me ? (a & b) : (a | b);
}

#define PPC_OPS(X) \
    X(invalid) \
    /* integer arithmetic */ \
    X(twi) X(mulli) X(subfic) X(cmpli) X(cmpi) X(addic) X(addic_rc) X(addi) X(addis) \
    X(rlwimi) X(rlwinm) X(rlwnm) X(ori) X(oris) X(xori) X(xoris) X(andi_rc) X(andis_rc) \
    X(cmp) X(tw) X(subfc) X(addc) X(mulhwu) X(mfcr) X(lwarx) X(lwzx) X(slw) X(cntlzw) X(and_) \
    X(cmpl) X(subf) X(dcbst) X(lwzux) X(andc) X(mulhw) X(mfmsr) X(dcbf) X(lbzx) X(neg) \
    X(lbzux) X(nor) X(subfe) X(adde) X(mtcrf) X(mtmsr) X(stwcx) X(stwx) X(stwux) X(subfze) \
    X(addze) X(mtsr) X(stbx) X(subfme) X(addme) X(mullw) X(mtsrin) X(dcbtst) X(stbux) X(add) \
    X(dcbt) X(lhzx) X(eqv) X(tlbie) X(eciwx) X(lhzux) X(xor_) X(mfspr) X(lhax) X(mftb) X(lhaux) \
    X(sthx) X(orc) X(ecowx) X(sthux) X(or_) X(divwu) X(mtspr) X(dcbi) X(nand) X(divw) X(mcrxr) \
    X(lswx) X(lwbrx) X(lfsx) X(srw) X(tlbsync) X(lfsux) X(mfsr) X(lswi) X(sync) X(lfdx) X(lfdux) \
    X(mfsrin) X(stswx) X(stwbrx) X(stfsx) X(stfsux) X(stswi) X(stfdx) X(stfdux) X(lhbrx) X(sraw) \
    X(srawi) X(eieio) X(sthbrx) X(extsh) X(extsb) X(icbi) X(stfiwx) X(dcbz) \
    /* branches / CR / system */ \
    X(bc) X(sc) X(b) X(mcrf) X(bclr) X(crnor) X(rfi) X(crandc) X(isync) X(crxor) X(crnand) \
    X(crand) X(creqv) X(crorc) X(cror) X(bcctr) \
    /* D-form loads/stores */ \
    X(lwz) X(lwzu) X(lbz) X(lbzu) X(stw) X(stwu) X(stb) X(stbu) X(lhz) X(lhzu) X(lha) X(lhau) \
    X(sth) X(sthu) X(lmw) X(stmw) X(lfs) X(lfsu) X(lfd) X(lfdu) X(stfs) X(stfsu) X(stfd) X(stfdu) \
    X(psq_l) X(psq_lu) X(psq_st) X(psq_stu) \
    /* op 59: single-precision FP */ \
    X(fdivs) X(fsubs) X(fadds) X(fres) X(fmuls) X(fmsubs) X(fmadds) X(fnmsubs) X(fnmadds) \
    /* op 63: double-precision FP */ \
    X(fcmpu) X(frsp) X(fctiw) X(fctiwz) X(fdiv) X(fsub) X(fadd) X(fsel) X(fmul) X(frsqrte) \
    X(fmsub) X(fmadd) X(fnmsub) X(fnmadd) X(fcmpo) X(mtfsb1) X(fneg) X(mcrfs) X(mtfsb0) X(fmr) \
    X(mtfsfi) X(fnabs) X(fabs) X(mffs) X(mtfsf) \
    /* op 4: paired singles */ \
    X(ps_cmpu0) X(ps_cmpo0) X(ps_cmpu1) X(ps_cmpo1) X(ps_neg) X(ps_mr) X(ps_nabs) X(ps_abs) \
    X(ps_merge00) X(ps_merge01) X(ps_merge10) X(ps_merge11) X(dcbz_l) \
    X(psq_lx) X(psq_stx) X(psq_lux) X(psq_stux) \
    X(ps_sum0) X(ps_sum1) X(ps_muls0) X(ps_muls1) X(ps_madds0) X(ps_madds1) X(ps_div) X(ps_sub) \
    X(ps_add) X(ps_sel) X(ps_res) X(ps_mul) X(ps_rsqrte) X(ps_msub) X(ps_madd) X(ps_nmsub) X(ps_nmadd)

enum class Op : uint16_t {
#define X(n) n,
    PPC_OPS(X)
#undef X
    count
};

inline std::string_view op_name(Op op) {
    static constexpr std::string_view names[] = {
#define X(n) #n,
        PPC_OPS(X)
#undef X
    };
    return names[(int)op];
}

Op decode(uint32_t u);

}  // namespace ppc
