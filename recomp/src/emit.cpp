// SPDX-License-Identifier: GPL-2.0-or-later
// PowerPC -> C++ code generator.
#include "emit.h"

#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>

#include "ppc.h"

using namespace ppc;
namespace fs = std::filesystem;

namespace {

constexpr uint32_t kSprXER = 1, kSprLR = 8, kSprCTR = 9, kSprGQR0 = 912;

std::string fn_name(uint32_t a) { return std::format("fn_{:08X}", a); }
std::string hex(uint32_t v) { return std::format("0x{:X}u", v); }

std::string R(uint32_t n) { return std::format("ctx.r[{}]", n); }
std::string F(uint32_t n) { return std::format("ctx.f[{}]", n); }
std::string P(uint32_t n) { return std::format("ctx.ps1[{}]", n); }
std::string CR(uint32_t bit) { return std::format("ctx.cr[{}]", bit); }

// "expr + 0x10" / "expr - 0x10"
std::string add_imm(const std::string& e, int32_t v) {
    if (v == 0) return e;
    if (v < 0) return std::format("{} - 0x{:X}u", e, (uint32_t)(-(int64_t)v));
    return std::format("{} + 0x{:X}u", e, (uint32_t)v);
}

class FuncEmitter {
public:
    FuncEmitter(const Image& img, const Program& prog, const Function& f, const EmitOptions& opt, EmitStats& st,
                std::string& out)
        : img_(img), prog_(prog), f_(f), opt_(opt), st_(st), o_(out) {}

    void emit();

private:
    const Image& img_;
    const Program& prog_;
    const Function& f_;
    const EmitOptions& opt_;
    EmitStats& st_;
    std::string& o_;
    uint32_t pc_ = 0, u_ = 0;

    template <class... A>
    void line(std::format_string<A...> fmt, A&&... a) {
        o_ += '\t';
        o_ += std::format(fmt, std::forward<A>(a)...);
        o_ += '\n';
    }

    // Memory access macro selection: r1/r2/r13 based accesses never hit MMIO.
    static bool fast_base(uint32_t ra) { return ra == 1 || ra == 2 || ra == 13; }
    std::string mem(const char* m, uint32_t ra) const { return std::format("PPC_{}{}", m, fast_base(ra) ? "_FAST" : ""); }

    std::string ea_d(uint32_t ra, int32_t d) const {
        return ra == 0 ? hex((uint32_t)d) : add_imm(R(ra), d);
    }
    std::string ea_x(uint32_t ra, uint32_t rb) const {
        return ra == 0 ? R(rb) : std::format("{} + {}", R(ra), R(rb));
    }

    void rec(const std::string& v) { line("ppc::rec(ctx, {});", v); }
    void unimpl() {
        line("ppc_unimplemented(ctx, {}, {});", hex(pc_), hex(u_));
        st_.unimplemented++;
    }

    std::string call_target(uint32_t t) {
        if (prog_.funcs.count(t)) return std::format("{}(ctx, base);", fn_name(t));
        st_.indirect_fallbacks++;
        return std::format("PPC_CALL_INDIRECT({});", hex(t));
    }
    // Branch to absolute address t (no link): local goto or tail call.
    std::string jump_to(uint32_t t) {
        if (t >= f_.start && t < f_.end) return std::format("goto loc_{:08X};", t);
        return std::format("{{ {} return; }}", call_target(t));
    }

    std::string bc_cond(uint32_t bo, uint32_t bi, bool& dec_ctr) const;

    void emit_insn(Op op);
    void emit_load(Op op);
    void emit_store(Op op);
    void emit_float(Op op);
    void emit_ps(Op op);
    void emit_branch(Op op);
};

std::string FuncEmitter::bc_cond(uint32_t bo, uint32_t bi, bool& dec_ctr) const {
    dec_ctr = !(bo & 4);
    std::string c;
    if (dec_ctr) c = (bo & 2) ? "ctx.ctr == 0" : "ctx.ctr != 0";
    if (!(bo & 0x10)) {
        std::string t = (bo & 8) ? CR(bi) : "!" + CR(bi);
        c = c.empty() ? t : c + " && " + t;
    }
    return c;
}

void FuncEmitter::emit_branch(Op op) {
    const uint32_t u = u_, pc = pc_;
    switch (op) {
    case Op::b: {
        uint32_t t = AA(u) ? (uint32_t)LI(u) : pc + LI(u);
        if (LK(u)) {
            line("ctx.lr = {};", hex(pc + 4));
            line("{}", call_target(t));
        } else {
            line("{}", jump_to(t));
        }
        break;
    }
    case Op::bc: {
        uint32_t t = AA(u) ? (uint32_t)BD(u) : pc + BD(u);
        bool dec = false;
        std::string c = bc_cond(RD(u), RA(u), dec);
        if (dec) line("ctx.ctr--;");
        if (LK(u)) {
            if (t == pc + 4) {  // bcl 20,31,$+4 : "get PC" idiom
                line("ctx.lr = {};", hex(pc + 4));
                break;
            }
            std::string body = std::format("{{ ctx.lr = {}; {} }}", hex(pc + 4), call_target(t));
            if (c.empty()) line("{}", body);
            else line("if ({}) {}", c, body);
        } else {
            if (c.empty()) line("{}", jump_to(t));
            else line("if ({}) {}", c, jump_to(t));
        }
        break;
    }
    case Op::bclr: {
        bool dec = false;
        std::string c = bc_cond(RD(u), RA(u), dec);
        if (dec) line("ctx.ctr--;");
        std::string body = LK(u) ? std::format("{{ uint32_t t = ctx.lr; ctx.lr = {}; PPC_CALL_INDIRECT(t); }}", hex(pc + 4))
                                 : std::string("return;");
        if (c.empty()) line("{}", body);
        else line("if ({}) {}", c, body);
        break;
    }
    case Op::bcctr: {
        bool dec = false;
        std::string c = bc_cond(RD(u), RA(u), dec);
        std::string body;
        if (LK(u)) {
            body = std::format("{{ ctx.lr = {}; PPC_CALL_INDIRECT(ctx.ctr); }}", hex(pc + 4));
        } else if (auto it = f_.jumptables.find(pc); it != f_.jumptables.end()) {
            body = "switch (ctx.ctr) {";
            std::set<uint32_t> uniq(it->second.targets.begin(), it->second.targets.end());
            for (uint32_t t : uniq) body += std::format(" case {}: goto loc_{:08X};", hex(t), t);
            body += " default: break; } PPC_CALL_INDIRECT(ctx.ctr); return;";
            body = "{ " + body + " }";
        } else {
            body = "{ PPC_CALL_INDIRECT(ctx.ctr); return; }";
        }
        if (c.empty()) line("{}", body);
        else line("if ({}) {}", c, body);
        break;
    }
    default: break;
    }
}

void FuncEmitter::emit_load(Op op) {
    const uint32_t u = u_;
    const uint32_t d = RD(u), a = RA(u), b = RB(u);
    const int32_t imm = SIMM(u);
    struct L { const char* fn; const char* conv; };
    auto int_load = [&](const char* m, const char* conv, bool update, bool indexed) {
        std::string ea = indexed ? ea_x(a, b) : ea_d(a, imm);
        if (update) {
            ea = indexed ? std::format("{} + {}", R(a), R(b)) : add_imm(R(a), imm);
            line("ea = {};", ea);
            line("{} = {}{}(ea);", R(d), conv, mem(m, a));
            line("{} = ea;", R(a));
        } else {
            line("{} = {}{}({});", R(d), conv, mem(m, a), ea);
        }
    };
    const char* sx16 = "(uint32_t)(int32_t)(int16_t)";
    switch (op) {
    case Op::lbz: int_load("LD8", "", false, false); break;
    case Op::lbzu: int_load("LD8", "", true, false); break;
    case Op::lbzx: int_load("LD8", "", false, true); break;
    case Op::lbzux: int_load("LD8", "", true, true); break;
    case Op::lhz: int_load("LD16", "", false, false); break;
    case Op::lhzu: int_load("LD16", "", true, false); break;
    case Op::lhzx: int_load("LD16", "", false, true); break;
    case Op::lhzux: int_load("LD16", "", true, true); break;
    case Op::lha: int_load("LD16", sx16, false, false); break;
    case Op::lhau: int_load("LD16", sx16, true, false); break;
    case Op::lhax: int_load("LD16", sx16, false, true); break;
    case Op::lhaux: int_load("LD16", sx16, true, true); break;
    case Op::lwz: int_load("LD32", "", false, false); break;
    case Op::lwzu: int_load("LD32", "", true, false); break;
    case Op::lwzx: int_load("LD32", "", false, true); break;
    case Op::lwzux: int_load("LD32", "", true, true); break;
    case Op::lwbrx: line("{} = ppc::bswap32({}({}));", R(d), mem("LD32", a), ea_x(a, b)); break;
    case Op::lhbrx: line("{} = ppc::bswap16({}({}));", R(d), mem("LD16", a), ea_x(a, b)); break;
    case Op::lwarx:
        line("ea = {};", ea_x(a, b));
        line("ctx.reserve_addr = ea;");
        line("{} = {}(ea);", R(d), mem("LD32", a));
        break;
    case Op::lmw:
        line("ea = {};", ea_d(a, imm));
        for (uint32_t i = d; i < 32; i++) line("{} = {}(ea + {});", R(i), mem("LD32", a), (i - d) * 4);
        break;
    case Op::lswi:
        line("ppc::lswi(ctx, base, {}, {}, {});", d, a == 0 ? "0u" : R(a), b == 0 ? 32 : b);
        break;
    case Op::lswx:
        line("ppc::lswx(ctx, base, {}, {});", d, ea_x(a, b));
        break;
    // Float loads. lfs fills both paired-single slots (Gekko PSE behaviour).
    case Op::lfs: case Op::lfsu: case Op::lfsx: case Op::lfsux: {
        bool upd = op == Op::lfsu || op == Op::lfsux, idx = op == Op::lfsx || op == Op::lfsux;
        std::string ea = upd ? (idx ? std::format("{} + {}", R(a), R(b)) : add_imm(R(a), imm))
                             : (idx ? ea_x(a, b) : ea_d(a, imm));
        line("ea = {};", ea);
        line("{} = {} = {}(ea);", F(d), P(d), mem("LDF32", a));
        if (upd) line("{} = ea;", R(a));
        break;
    }
    case Op::lfd: case Op::lfdu: case Op::lfdx: case Op::lfdux: {
        bool upd = op == Op::lfdu || op == Op::lfdux, idx = op == Op::lfdx || op == Op::lfdux;
        std::string ea = upd ? (idx ? std::format("{} + {}", R(a), R(b)) : add_imm(R(a), imm))
                             : (idx ? ea_x(a, b) : ea_d(a, imm));
        line("ea = {};", ea);
        line("{} = {}(ea);", F(d), mem("LDF64", a));
        if (upd) line("{} = ea;", R(a));
        break;
    }
    default: unimpl(); break;
    }
}

void FuncEmitter::emit_store(Op op) {
    const uint32_t u = u_;
    const uint32_t s = RD(u), a = RA(u), b = RB(u);
    const int32_t imm = SIMM(u);
    auto st = [&](const char* m, const std::string& val, bool update, bool indexed) {
        if (update) {
            line("ea = {};", indexed ? std::format("{} + {}", R(a), R(b)) : add_imm(R(a), imm));
            line("{}(ea, {});", mem(m, a), val);
            line("{} = ea;", R(a));
        } else {
            line("{}({}, {});", mem(m, a), indexed ? ea_x(a, b) : ea_d(a, imm), val);
        }
    };
    switch (op) {
    case Op::stb: st("ST8", R(s), false, false); break;
    case Op::stbu: st("ST8", R(s), true, false); break;
    case Op::stbx: st("ST8", R(s), false, true); break;
    case Op::stbux: st("ST8", R(s), true, true); break;
    case Op::sth: st("ST16", R(s), false, false); break;
    case Op::sthu: st("ST16", R(s), true, false); break;
    case Op::sthx: st("ST16", R(s), false, true); break;
    case Op::sthux: st("ST16", R(s), true, true); break;
    case Op::stw: st("ST32", R(s), false, false); break;
    case Op::stwu: st("ST32", R(s), true, false); break;
    case Op::stwx: st("ST32", R(s), false, true); break;
    case Op::stwux: st("ST32", R(s), true, true); break;
    case Op::stwbrx: st("ST32", std::format("ppc::bswap32({})", R(s)), false, true); break;
    case Op::sthbrx: st("ST16", std::format("ppc::bswap16({})", R(s)), false, true); break;
    case Op::stwcx:
        // Single core: the reservation always holds.
        st("ST32", R(s), false, true);
        line("ctx.cr[0] = 0; ctx.cr[1] = 0; ctx.cr[2] = 1; ctx.cr[3] = ctx.so;");
        break;
    case Op::stmw:
        line("ea = {};", ea_d(a, imm));
        for (uint32_t i = s; i < 32; i++) line("{}(ea + {}, {});", mem("ST32", a), (i - s) * 4, R(i));
        break;
    case Op::stswi:
        line("ppc::stswi(ctx, base, {}, {}, {});", s, a == 0 ? "0u" : R(a), b == 0 ? 32 : b);
        break;
    case Op::stswx:
        line("ppc::stswx(ctx, base, {}, {});", s, ea_x(a, b));
        break;
    case Op::stfs: st("STF32", F(s), false, false); break;
    case Op::stfsu: st("STF32", F(s), true, false); break;
    case Op::stfsx: st("STF32", F(s), false, true); break;
    case Op::stfsux: st("STF32", F(s), true, true); break;
    case Op::stfd: st("STF64", F(s), false, false); break;
    case Op::stfdu: st("STF64", F(s), true, false); break;
    case Op::stfdx: st("STF64", F(s), false, true); break;
    case Op::stfdux: st("STF64", F(s), true, true); break;
    case Op::stfiwx: st("ST32", std::format("ppc::flo32({})", F(s)), false, true); break;
    default: unimpl(); break;
    }
}

void FuncEmitter::emit_float(Op op) {
    const uint32_t u = u_;
    const uint32_t d = RD(u), a = RA(u), b = RB(u), c = RC(u);
    auto dbl = [&](const std::string& e) { line("{} = {};", F(d), e); };
    auto sgl = [&](const std::string& e) { line("{} = {} = ppc::sgl({});", F(d), P(d), e); };
    switch (op) {
    case Op::fadd: dbl(std::format("{} + {}", F(a), F(b))); break;
    case Op::fsub: dbl(std::format("{} - {}", F(a), F(b))); break;
    case Op::fmul: dbl(std::format("{} * {}", F(a), F(c))); break;
    case Op::fdiv: dbl(std::format("{} / {}", F(a), F(b))); break;
    case Op::fmadd: dbl(std::format("std::fma({}, {}, {})", F(a), F(c), F(b))); break;
    case Op::fmsub: dbl(std::format("std::fma({}, {}, -{})", F(a), F(c), F(b))); break;
    case Op::fnmadd: dbl(std::format("-std::fma({}, {}, {})", F(a), F(c), F(b))); break;
    case Op::fnmsub: dbl(std::format("-std::fma({}, {}, -{})", F(a), F(c), F(b))); break;
    case Op::fadds: sgl(std::format("{} + {}", F(a), F(b))); break;
    case Op::fsubs: sgl(std::format("{} - {}", F(a), F(b))); break;
    case Op::fmuls: sgl(std::format("{} * ppc::force25({})", F(a), F(c))); break;
    case Op::fdivs: sgl(std::format("{} / {}", F(a), F(b))); break;
    case Op::fmadds: sgl(std::format("std::fma({}, ppc::force25({}), {})", F(a), F(c), F(b))); break;
    case Op::fmsubs: sgl(std::format("std::fma({}, ppc::force25({}), -{})", F(a), F(c), F(b))); break;
    case Op::fnmadds: sgl(std::format("-std::fma({}, ppc::force25({}), {})", F(a), F(c), F(b))); break;
    case Op::fnmsubs: sgl(std::format("-std::fma({}, ppc::force25({}), -{})", F(a), F(c), F(b))); break;
    case Op::fres: sgl(std::format("ppc::fres({})", F(b))); break;
    case Op::frsqrte: dbl(std::format("ppc::frsqrte({})", F(b))); break;
    case Op::frsp: sgl(F(b)); break;
    case Op::fsel: dbl(std::format("({} >= 0.0) ? {} : {}", F(a), F(c), F(b))); break;
    case Op::fmr: dbl(F(b)); break;
    case Op::fneg: dbl("-" + F(b)); break;
    case Op::fabs: dbl(std::format("std::fabs({})", F(b))); break;
    case Op::fnabs: dbl(std::format("-std::fabs({})", F(b))); break;
    case Op::fctiw: dbl(std::format("ppc::fctiw({})", F(b))); break;
    case Op::fctiwz: dbl(std::format("ppc::fctiwz({})", F(b))); break;
    case Op::fcmpu: case Op::fcmpo:
        line("ppc::fcmp(ctx, {}, {}, {});", CRFD(u), F(a), F(b));
        return;
    case Op::mffs: line("{} = ppc::from_bits(0xFFF8000000000000ull | ctx.fpscr);", F(d)); break;
    case Op::mtfsf: line("ppc::mtfsf(ctx, {}, {});", hex(FM(u)), F(b)); break;
    case Op::mtfsfi: line("ppc::mtfsfi(ctx, {}, {});", CRFD(u), FPSCR_IMM(u)); break;
    case Op::mtfsb0: line("ctx.fpscr &= ~(0x80000000u >> {});", d); break;
    case Op::mtfsb1: line("ctx.fpscr |= (0x80000000u >> {});", d); break;
    case Op::mcrfs: line("ppc::mcrfs(ctx, {}, {});", CRFD(u), CRFS(u)); return;
    default: unimpl(); return;
    }
    if (Rc(u)) line("ppc::frec(ctx);");
}

void FuncEmitter::emit_ps(Op op) {
    const uint32_t u = u_;
    const uint32_t d = RD(u), a = RA(u), b = RB(u), c = RC(u);
    auto both = [&](const std::string& e0, const std::string& e1) {
        line("{{ double t0 = {}; double t1 = {}; {} = t0; {} = t1; }}", e0, e1, F(d), P(d));
    };
    auto sg = [](const std::string& e) { return "ppc::sgl(" + e + ")"; };
    auto f25 = [](const std::string& e) { return "ppc::force25(" + e + ")"; };
    auto fma3 = [](const std::string& x, const std::string& y, const std::string& z) {
        return std::format("std::fma({}, {}, {})", x, y, z);
    };
    switch (op) {
    case Op::ps_add: both(sg(F(a) + " + " + F(b)), sg(P(a) + " + " + P(b))); break;
    case Op::ps_sub: both(sg(F(a) + " - " + F(b)), sg(P(a) + " - " + P(b))); break;
    case Op::ps_mul: both(sg(F(a) + " * " + f25(F(c))), sg(P(a) + " * " + f25(P(c)))); break;
    case Op::ps_div: both(sg(F(a) + " / " + F(b)), sg(P(a) + " / " + P(b))); break;
    case Op::ps_madd: both(sg(fma3(F(a), f25(F(c)), F(b))), sg(fma3(P(a), f25(P(c)), P(b)))); break;
    case Op::ps_msub: both(sg(fma3(F(a), f25(F(c)), "-" + F(b))), sg(fma3(P(a), f25(P(c)), "-" + P(b)))); break;
    case Op::ps_nmadd: both(sg("-" + fma3(F(a), f25(F(c)), F(b))), sg("-" + fma3(P(a), f25(P(c)), P(b)))); break;
    case Op::ps_nmsub:
        both(sg("-" + fma3(F(a), f25(F(c)), "-" + F(b))), sg("-" + fma3(P(a), f25(P(c)), "-" + P(b))));
        break;
    case Op::ps_sum0: both(sg(F(a) + " + " + P(b)), sg(P(c))); break;
    case Op::ps_sum1: both(sg(F(c)), sg(F(a) + " + " + P(b))); break;
    case Op::ps_muls0: both(sg(F(a) + " * " + f25(F(c))), sg(P(a) + " * " + f25(F(c)))); break;
    case Op::ps_muls1: both(sg(F(a) + " * " + f25(P(c))), sg(P(a) + " * " + f25(P(c)))); break;
    case Op::ps_madds0: both(sg(fma3(F(a), f25(F(c)), F(b))), sg(fma3(P(a), f25(F(c)), P(b)))); break;
    case Op::ps_madds1: both(sg(fma3(F(a), f25(P(c)), F(b))), sg(fma3(P(a), f25(P(c)), P(b)))); break;
    case Op::ps_sel:
        both(std::format("({} >= 0.0) ? {} : {}", F(a), F(c), F(b)), std::format("({} >= 0.0) ? {} : {}", P(a), P(c), P(b)));
        break;
    case Op::ps_res: both(std::format("ppc::fres({})", F(b)), std::format("ppc::fres({})", P(b))); break;
    case Op::ps_rsqrte: both(std::format("ppc::frsqrte_ps({})", F(b)), std::format("ppc::frsqrte_ps({})", P(b))); break;
    case Op::ps_neg: both("-" + F(b), "-" + P(b)); break;
    case Op::ps_abs: both("std::fabs(" + F(b) + ")", "std::fabs(" + P(b) + ")"); break;
    case Op::ps_nabs: both("-std::fabs(" + F(b) + ")", "-std::fabs(" + P(b) + ")"); break;
    case Op::ps_mr: both(F(b), P(b)); break;
    case Op::ps_merge00: both(F(a), F(b)); break;
    case Op::ps_merge01: both(F(a), P(b)); break;
    case Op::ps_merge10: both(P(a), F(b)); break;
    case Op::ps_merge11: both(P(a), P(b)); break;
    case Op::ps_cmpu0: case Op::ps_cmpo0: line("ppc::fcmp(ctx, {}, {}, {});", CRFD(u), F(a), F(b)); return;
    case Op::ps_cmpu1: case Op::ps_cmpo1: line("ppc::fcmp(ctx, {}, {}, {});", CRFD(u), P(a), P(b)); return;
    case Op::psq_l: line("ppc::psq_load(ctx, base, {}, {}, {}, {});", d, ea_d(a, PSQ_D(u)), PSQ_W(u), PSQ_I(u)); return;
    case Op::psq_lu:
        line("ea = {};", add_imm(R(a), PSQ_D(u)));
        line("ppc::psq_load(ctx, base, {}, ea, {}, {});", d, PSQ_W(u), PSQ_I(u));
        line("{} = ea;", R(a));
        return;
    case Op::psq_lx: line("ppc::psq_load(ctx, base, {}, {}, {}, {});", d, ea_x(a, b), PSQX_W(u), PSQX_I(u)); return;
    case Op::psq_lux:
        line("ea = {} + {};", R(a), R(b));
        line("ppc::psq_load(ctx, base, {}, ea, {}, {});", d, PSQX_W(u), PSQX_I(u));
        line("{} = ea;", R(a));
        return;
    case Op::psq_st: line("ppc::psq_store(ctx, base, {}, {}, {}, {});", d, ea_d(a, PSQ_D(u)), PSQ_W(u), PSQ_I(u)); return;
    case Op::psq_stu:
        line("ea = {};", add_imm(R(a), PSQ_D(u)));
        line("ppc::psq_store(ctx, base, {}, ea, {}, {});", d, PSQ_W(u), PSQ_I(u));
        line("{} = ea;", R(a));
        return;
    case Op::psq_stx: line("ppc::psq_store(ctx, base, {}, {}, {}, {});", d, ea_x(a, b), PSQX_W(u), PSQX_I(u)); return;
    case Op::psq_stux:
        line("ea = {} + {};", R(a), R(b));
        line("ppc::psq_store(ctx, base, {}, ea, {}, {});", d, PSQX_W(u), PSQX_I(u));
        line("{} = ea;", R(a));
        return;
    case Op::dcbz_l: line("ppc_dcbz_l(ctx, base, {});", ea_x(a, b)); return;
    default: unimpl(); return;
    }
    if (Rc(u)) line("ppc::frec(ctx);");
}

void FuncEmitter::emit_insn(Op op) {
    const uint32_t u = u_;
    const uint32_t d = RD(u), a = RA(u), b = RB(u);
    const int32_t simm = SIMM(u);
    const uint32_t uimm = UIMM(u);
    // X-form logical ops: rS = RD field, rA = destination.
    const uint32_t s = RD(u);

    auto arith = [&](const std::string& expr, uint32_t dst, bool rc) {
        line("{} = {};", R(dst), expr);
        if (rc) rec(R(dst));
    };
    // Carrying arithmetic via ppc::addc(ctx, x, y, carry_in).
    auto carry = [&](const std::string& x, const std::string& y, const std::string& cin) {
        if (OE(u)) line("ppc::set_ov_add(ctx, {}, {}, {});", x, y, cin);
        line("{} = ppc::addc(ctx, {}, {}, {});", R(d), x, y, cin);
        if (Rc(u)) rec(R(d));
    };

    switch (op) {
    // ---- integer arithmetic ----
    case Op::addi: line("{} = {};", R(d), a == 0 ? hex((uint32_t)simm) : add_imm(R(a), simm)); break;
    case Op::addis:
        line("{} = {};", R(d), a == 0 ? hex(uimm << 16) : std::format("{} + {}", R(a), hex(uimm << 16)));
        break;
    case Op::addic: line("{} = ppc::addc(ctx, {}, {}, 0);", R(d), R(a), hex((uint32_t)simm)); break;
    case Op::addic_rc:
        line("{} = ppc::addc(ctx, {}, {}, 0);", R(d), R(a), hex((uint32_t)simm));
        rec(R(d));
        break;
    case Op::subfic: line("{} = ppc::addc(ctx, ~{}, {}, 1);", R(d), R(a), hex((uint32_t)simm)); break;
    case Op::mulli: line("{} = {} * {};", R(d), R(a), hex((uint32_t)simm)); break;
    case Op::add:
        if (OE(u)) line("ppc::set_ov_add(ctx, {}, {}, 0);", R(a), R(b));
        arith(std::format("{} + {}", R(a), R(b)), d, Rc(u));
        break;
    case Op::subf:
        if (OE(u)) line("ppc::set_ov_add(ctx, ~{}, {}, 1);", R(a), R(b));
        arith(std::format("{} - {}", R(b), R(a)), d, Rc(u));
        break;
    case Op::neg:
        if (OE(u)) line("ctx.ov = {} == 0x80000000u; ctx.so |= ctx.ov;", R(a));
        arith(std::format("0u - {}", R(a)), d, Rc(u));
        break;
    case Op::addc: carry(R(a), R(b), "0"); break;
    case Op::adde: carry(R(a), R(b), "ctx.ca"); break;
    case Op::addze: carry(R(a), "0u", "ctx.ca"); break;
    case Op::addme: carry(R(a), "0xFFFFFFFFu", "ctx.ca"); break;
    case Op::subfc: carry("~" + R(a), R(b), "1"); break;
    case Op::subfe: carry("~" + R(a), R(b), "ctx.ca"); break;
    case Op::subfze: carry("~" + R(a), "0u", "ctx.ca"); break;
    case Op::subfme: carry("~" + R(a), "0xFFFFFFFFu", "ctx.ca"); break;
    case Op::mullw:
        if (OE(u)) line("ppc::set_ov_mul(ctx, {}, {});", R(a), R(b));
        arith(std::format("{} * {}", R(a), R(b)), d, Rc(u));
        break;
    case Op::mulhw:
        arith(std::format("(uint32_t)(((int64_t)(int32_t){} * (int32_t){}) >> 32)", R(a), R(b)), d, Rc(u));
        break;
    case Op::mulhwu:
        arith(std::format("(uint32_t)(((uint64_t){} * {}) >> 32)", R(a), R(b)), d, Rc(u));
        break;
    case Op::divw:
        if (OE(u)) line("ppc::set_ov_divw(ctx, {}, {});", R(a), R(b));
        arith(std::format("ppc::divw({}, {})", R(a), R(b)), d, Rc(u));
        break;
    case Op::divwu:
        if (OE(u)) line("ctx.ov = {} == 0; ctx.so |= ctx.ov;", R(b));
        arith(std::format("ppc::divwu({}, {})", R(a), R(b)), d, Rc(u));
        break;

    // ---- logical (rA = op(rS, ...)) ----
    case Op::ori: line("{} = {} | {};", R(a), R(s), hex(uimm)); break;
    case Op::oris: line("{} = {} | {};", R(a), R(s), hex(uimm << 16)); break;
    case Op::xori: line("{} = {} ^ {};", R(a), R(s), hex(uimm)); break;
    case Op::xoris: line("{} = {} ^ {};", R(a), R(s), hex(uimm << 16)); break;
    case Op::andi_rc: arith(std::format("{} & {}", R(s), hex(uimm)), a, true); break;
    case Op::andis_rc: arith(std::format("{} & {}", R(s), hex(uimm << 16)), a, true); break;
    case Op::and_: arith(std::format("{} & {}", R(s), R(b)), a, Rc(u)); break;
    case Op::or_: arith(s == b ? R(s) : std::format("{} | {}", R(s), R(b)), a, Rc(u)); break;
    case Op::xor_: arith(std::format("{} ^ {}", R(s), R(b)), a, Rc(u)); break;
    case Op::nand: arith(std::format("~({} & {})", R(s), R(b)), a, Rc(u)); break;
    case Op::nor: arith(std::format("~({} | {})", R(s), R(b)), a, Rc(u)); break;
    case Op::eqv: arith(std::format("~({} ^ {})", R(s), R(b)), a, Rc(u)); break;
    case Op::andc: arith(std::format("{} & ~{}", R(s), R(b)), a, Rc(u)); break;
    case Op::orc: arith(std::format("{} | ~{}", R(s), R(b)), a, Rc(u)); break;
    case Op::extsb: arith(std::format("(uint32_t)(int32_t)(int8_t){}", R(s)), a, Rc(u)); break;
    case Op::extsh: arith(std::format("(uint32_t)(int32_t)(int16_t){}", R(s)), a, Rc(u)); break;
    case Op::cntlzw: arith(std::format("(uint32_t)std::countl_zero({})", R(s)), a, Rc(u)); break;
    case Op::slw: arith(std::format("ppc::slw({}, {})", R(s), R(b)), a, Rc(u)); break;
    case Op::srw: arith(std::format("ppc::srw({}, {})", R(s), R(b)), a, Rc(u)); break;
    case Op::sraw: arith(std::format("ppc::sraw(ctx, {}, {})", R(s), R(b)), a, Rc(u)); break;
    case Op::srawi: arith(std::format("ppc::srawi(ctx, {}, {})", R(s), b), a, Rc(u)); break;

    // ---- rotates ----
    case Op::rlwinm: {
        uint32_t m = rot_mask(MB(u), ME(u)), sh = b;
        std::string rot = sh ? std::format("std::rotl({}, {})", R(s), sh) : R(s);
        arith(m == 0xFFFFFFFF ? rot : std::format("{} & {}", rot, hex(m)), a, Rc(u));
        break;
    }
    case Op::rlwnm: {
        uint32_t m = rot_mask(MB(u), ME(u));
        std::string rot = std::format("std::rotl({}, (int)({} & 31))", R(s), R(b));
        arith(m == 0xFFFFFFFF ? rot : std::format("{} & {}", rot, hex(m)), a, Rc(u));
        break;
    }
    case Op::rlwimi: {
        uint32_t m = rot_mask(MB(u), ME(u)), sh = b;
        std::string rot = sh ? std::format("std::rotl({}, {})", R(s), sh) : R(s);
        arith(std::format("({} & {}) | ({} & {})", rot, hex(m), R(a), hex(~m)), a, Rc(u));
        break;
    }

    // ---- compares ----
    case Op::cmp: line("ppc::cmps(ctx, {}, (int32_t){}, (int32_t){});", CRFD(u), R(a), R(b)); break;
    case Op::cmpl: line("ppc::cmpu(ctx, {}, {}, {});", CRFD(u), R(a), R(b)); break;
    case Op::cmpi: line("ppc::cmps(ctx, {}, (int32_t){}, {});", CRFD(u), R(a), simm); break;
    case Op::cmpli: line("ppc::cmpu(ctx, {}, {}, {});", CRFD(u), R(a), hex(uimm)); break;

    // ---- traps ----
    case Op::tw:
        if (d == 31) line("ppc_trap(ctx, {});", hex(pc_));
        else line("if (ppc::trap_cond({}, {}, {})) ppc_trap(ctx, {});", d, R(a), R(b), hex(pc_));
        break;
    case Op::twi:
        if (d == 31) line("ppc_trap(ctx, {});", hex(pc_));
        else line("if (ppc::trap_cond({}, {}, {})) ppc_trap(ctx, {});", d, R(a), hex((uint32_t)simm), hex(pc_));
        break;

    // ---- CR ops ----
    case Op::crand: line("{} = {} & {};", CR(d), CR(a), CR(b)); break;
    case Op::cror: line("{} = {} | {};", CR(d), CR(a), CR(b)); break;
    case Op::crxor: line("{} = {} ^ {};", CR(d), CR(a), CR(b)); break;
    case Op::crnand: line("{} = ({} & {}) ^ 1;", CR(d), CR(a), CR(b)); break;
    case Op::crnor: line("{} = ({} | {}) ^ 1;", CR(d), CR(a), CR(b)); break;
    case Op::creqv: line("{} = ({} ^ {}) ^ 1;", CR(d), CR(a), CR(b)); break;
    case Op::crandc: line("{} = {} & ({} ^ 1);", CR(d), CR(a), CR(b)); break;
    case Op::crorc: line("{} = {} | ({} ^ 1);", CR(d), CR(a), CR(b)); break;
    case Op::mcrf: line("std::memcpy(&ctx.cr[{}], &ctx.cr[{}], 4);", CRFD(u) * 4, CRFS(u) * 4); break;
    case Op::mfcr: line("{} = ppc::mfcr(ctx);", R(d)); break;
    case Op::mtcrf: line("ppc::mtcrf(ctx, {}, {});", hex(CRM(u)), R(s)); break;
    case Op::mcrxr: line("ppc::mcrxr(ctx, {});", CRFD(u)); break;

    // ---- SPRs / system ----
    case Op::mfspr: {
        uint32_t spr = SPR(u);
        if (spr == kSprLR) line("{} = ctx.lr;", R(d));
        else if (spr == kSprCTR) line("{} = ctx.ctr;", R(d));
        else if (spr == kSprXER) line("{} = ppc::get_xer(ctx);", R(d));
        else if (spr >= kSprGQR0 && spr < kSprGQR0 + 8) line("{} = ctx.gqr[{}];", R(d), spr - kSprGQR0);
        else line("{} = ppc_mfspr(ctx, {});", R(d), spr);
        break;
    }
    case Op::mtspr: {
        uint32_t spr = SPR(u);
        if (spr == kSprLR) line("ctx.lr = {};", R(s));
        else if (spr == kSprCTR) line("ctx.ctr = {};", R(s));
        else if (spr == kSprXER) line("ppc::set_xer(ctx, {});", R(s));
        else if (spr >= kSprGQR0 && spr < kSprGQR0 + 8) line("ctx.gqr[{}] = {};", spr - kSprGQR0, R(s));
        else line("ppc_mtspr(ctx, {}, {});", spr, R(s));
        break;
    }
    case Op::mftb: line("{} = ppc_mfspr(ctx, {});", R(d), SPR(u)); break;  // 268 TBL / 269 TBU
    case Op::mfmsr: line("{} = ctx.msr;", R(d)); break;
    case Op::mtmsr: line("ppc_mtmsr(ctx, {});", R(s)); break;
    case Op::mfsr: line("{} = ctx.sr[{}];", R(d), SR(u)); break;
    case Op::mtsr: line("ctx.sr[{}] = {};", SR(u), R(s)); break;
    case Op::mfsrin: line("{} = ctx.sr[{} >> 28];", R(d), R(b)); break;
    case Op::mtsrin: line("ctx.sr[{} >> 28] = {};", R(b), R(s)); break;
    case Op::sc: line("ppc_syscall(ctx, {});", hex(pc_)); break;
    case Op::rfi: line("ppc_rfi(ctx, {}); return;", hex(pc_)); break;
    case Op::dcbz: line("ppc::dcbz(ctx, base, {});", ea_x(a, b)); break;
    case Op::dcbst: case Op::dcbf: case Op::dcbi: case Op::dcbt: case Op::dcbtst: case Op::icbi:
    case Op::sync: case Op::isync: case Op::eieio: case Op::tlbie: case Op::tlbsync:
        line("// {}", op_name(op));
        break;

    case Op::b: case Op::bc: case Op::bclr: case Op::bcctr: emit_branch(op); break;

    // ---- loads / stores ----
    case Op::lbz: case Op::lbzu: case Op::lbzx: case Op::lbzux: case Op::lhz: case Op::lhzu: case Op::lhzx:
    case Op::lhzux: case Op::lha: case Op::lhau: case Op::lhax: case Op::lhaux: case Op::lwz: case Op::lwzu:
    case Op::lwzx: case Op::lwzux: case Op::lwbrx: case Op::lhbrx: case Op::lwarx: case Op::lmw: case Op::lswi:
    case Op::lswx: case Op::lfs: case Op::lfsu: case Op::lfsx: case Op::lfsux: case Op::lfd: case Op::lfdu:
    case Op::lfdx: case Op::lfdux:
        emit_load(op);
        break;
    case Op::stb: case Op::stbu: case Op::stbx: case Op::stbux: case Op::sth: case Op::sthu: case Op::sthx:
    case Op::sthux: case Op::stw: case Op::stwu: case Op::stwx: case Op::stwux: case Op::stwbrx: case Op::sthbrx:
    case Op::stwcx: case Op::stmw: case Op::stswi: case Op::stswx: case Op::stfs: case Op::stfsu: case Op::stfsx:
    case Op::stfsux: case Op::stfd: case Op::stfdu: case Op::stfdx: case Op::stfdux: case Op::stfiwx:
        emit_store(op);
        break;

    default:
        if (op >= Op::fdivs && op <= Op::mtfsf) emit_float(op);
        else if (op >= Op::ps_cmpu0 && op <= Op::ps_nmadd) emit_ps(op);
        else if (op >= Op::psq_l && op <= Op::psq_stu) emit_ps(op);
        else unimpl();
        break;
    }
}

void FuncEmitter::emit() {
    bool overridden = opt_.overrides.count(f_.start) != 0;
    std::string name = overridden ? "__imp__" + fn_name(f_.start) : fn_name(f_.start);
    o_ += std::format("// {:08X}-{:08X}{}{}\n", f_.start, f_.end, f_.name.empty() ? "" : " ", f_.name);
    o_ += std::format("PPC_FUNC_IMPL({}) {{\n", name);
    o_ += "\tPPC_FUNC_PROLOGUE();\n";
    for (pc_ = f_.start; pc_ < f_.end; pc_ += 4) {
        u_ = *img_.read32(pc_);
        Op op = decode(u_);
        st_.instructions++;
        st_.op_counts[(int)op]++;
        if (f_.labels.count(pc_)) o_ += std::format("loc_{:08X}:\n", pc_);
        if (auto h = opt_.hooks.find(pc_); h != opt_.hooks.end()) o_ += std::format("\t{}(ctx, 0x{:08X}u);\n", h->second, pc_);
        o_ += std::format("\t// {:08X} {:08X} {}\n", pc_, u_, op_name(op));
        if (op == Op::invalid) unimpl();
        else emit_insn(op);
    }
    // Falling off the end continues into whatever follows.
    if (prog_.funcs.count(f_.end)) o_ += std::format("\t{}(ctx, base);\n", fn_name(f_.end));
    else o_ += std::format("\tppc_fell_off(ctx, {});\n", hex(f_.end));
    o_ += "}\n\n";
    if (overridden)  // the game's calls land in the runtime's native version
        o_ += std::format("PPC_FUNC_IMPL({}) {{ ::hle_{}(ctx, base); }}\n\n", fn_name(f_.start),
                          opt_.overrides.at(f_.start));
    st_.functions++;
}

bool write_file(const fs::path& p, const std::string& s) {
    std::ofstream f(p, std::ios::binary);
    if (!f) return false;
    f.write(s.data(), (std::streamsize)s.size());
    return (bool)f;
}

}  // namespace

bool emit_program(const Image& img, const Program& prog, const EmitOptions& opt, EmitStats& st) {
    fs::path out = opt.out_dir;
    fs::create_directories(out);
    for (auto& e : fs::directory_iterator(out))
        if (e.path().extension() == ".cpp" && e.path().filename().string().rfind("ppc_recomp.", 0) == 0)
            fs::remove(e.path());

    // Shared declarations. Runtime hooks and native overrides are global; the game's own code lives in
    // namespace <module>, so several games link into one exe.
    const std::string& ns = opt.module;
    std::string h = "// Generated by ppcrecomp. Do not edit.\n#pragma once\n#include <ppc/context.h>\n\n";
    std::set<std::string> hook_names;
    for (auto& [_, n] : opt.hooks) hook_names.insert(n);
    for (auto& n : hook_names) h += std::format("void {}(PPCContext& ctx, uint32_t pc);\n", n);
    for (auto& [_, n] : opt.overrides) h += std::format("PPC_EXTERN_FUNC(hle_{});\n", n);
    h += std::format("\nnamespace {} {{\n", ns);
    for (auto& [addr, f] : prog.funcs) {
        h += std::format("PPC_EXTERN_FUNC({});\n", fn_name(addr));
        if (opt.overrides.count(addr)) h += std::format("PPC_EXTERN_FUNC(__imp__{});\n", fn_name(addr));
    }
    h += std::format("}}  // namespace {}\n", ns);
    if (!write_file(out / "ppc_recomp_shared.h", h)) return false;

    // Function bodies, split across files.
    std::string body;
    size_t file_insns = 0;
    auto flush = [&]() -> bool {
        if (body.empty()) return true;
        std::string s = std::format("// Generated by ppcrecomp. Do not edit.\n#include \"ppc_recomp_shared.h\"\n\n"
                                    "namespace {} {{\n\n{}}}  // namespace {}\n", ns, body, ns);
        bool ok = write_file(out / std::format("ppc_recomp.{}.cpp", st.files), s);
        st.files++;
        body.clear();
        file_insns = 0;
        return ok;
    };
    for (auto& [addr, f] : prog.funcs) {
        FuncEmitter(img, prog, f, opt, st, body).emit();
        file_insns += (f.end - f.start) / 4;
        if (file_insns >= opt.insns_per_file && !flush()) return false;
    }
    if (!flush()) return false;

    // Module descriptor: code range, address -> function table, names, symbols, the originals of
    // overridden functions. It is the game DLL's entry point (runtime/include/ppc/module.h): the runtime
    // checks wl_game_stamp(), then wl_game_init() connects the runtime functions the code calls.
    uint32_t lo = 0xFFFFFFFF, hi = 0;
    for (auto& s : img.sections)
        if (s.code) { lo = std::min(lo, s.addr); hi = std::max(hi, s.addr + s.size); }
    uint64_t dol_hash = 1469598103934665603ull;
    for (uint8_t c : img.file) dol_hash = (dol_hash ^ c) * 1099511628211ull;
    std::string m = "// Generated by ppcrecomp. Do not edit.\n#include \"ppc_recomp_shared.h\"\n#include <ppc/module.h>\n\n";
    m += std::format("const WLRuntimeApi* wl_api;\nextern const uint32_t wl_code_base = 0x{:08X}u, wl_code_size = 0x{:X}u;\n"
                     "PPCFunc wl_lookup_table[0x{:X}];\n\n", lo, hi - lo, (hi - lo) / 4);
    // Runtime functions the code calls by name: forwarders, connected by wl_game_init.
    std::set<std::string> hook_fns;
    for (auto& [_, n] : opt.hooks) hook_fns.insert(n);
    std::string resolve;
    for (auto& n : hook_fns) {
        m += std::format("static void (*s_{0})(PPCContext&, uint32_t);\n"
                         "void {0}(PPCContext& ctx, uint32_t pc) {{ s_{0}(ctx, pc); }}\n", n);
        resolve += std::format("\tok &= (s_{0} = (void (*)(PPCContext&, uint32_t))api->resolve(\"{0}\")) != nullptr;\n", n);
    }
    for (auto& [_, n] : opt.overrides) {
        m += std::format("static PPCFunc s_hle_{0};\nPPC_FUNC(hle_{0}) {{ s_hle_{0}(ctx, base); }}\n", n);
        resolve += std::format("\tok &= (s_hle_{0} = (PPCFunc)api->resolve(\"hle_{0}\")) != nullptr;\n", n);
    }
    m += std::format("\nnamespace {} {{\n\nstatic const PPCFuncMapping kMappings[] = {{\n", ns);
    for (auto& [addr, f] : prog.funcs) m += std::format("\t{{ 0x{:08X}u, {} }},\n", addr, fn_name(addr));
    m += "\t{ 0, nullptr }\n};\n\nstatic const PPCFuncName kNames[] = {\n";
    for (auto& [addr, f] : prog.funcs)
        if (!f.name.empty()) m += std::format("\t{{ 0x{:08X}u, \"{}\" }},\n", addr, f.name);
    m += "\t{ 0, nullptr }\n};\n\nstatic const PPCSymbol kSymbols[] = {\n";
    for (auto& [addr, n] : opt.symbols) m += std::format("\t{{ \"{}\", 0x{:08X}u }},\n", n, addr);
    m += "\t{ nullptr, 0 }\n};\n\nstatic const PPCImport kImports[] = {\n";
    for (auto& [addr, n] : opt.overrides) m += std::format("\t{{ \"{}\", __imp__{} }},\n", n, fn_name(addr));
    m += "\t{ nullptr, nullptr }\n};\n\n";
    m += std::format("}}  // namespace {0}\n\nstatic const PPCModule kModule = {{\n"
                     "\t\"{0}\", 0x{1:08X}u, 0x{2:X}u, 0x{3:08X}u, {4}u,\n"
                     "\t{0}::kMappings, {0}::kNames, {0}::kSymbols, {0}::kImports,\n}};\n\n",
                     ns, lo, hi - lo, img.entry, prog.funcs.size());
    m += std::format("static const WLGameStamp kStamp = {{ WL_GAME_ABI, WL_RECOMP_VERSION, {}u, 0x{:016X}ull, 0x{:016X}ull }};\n\n",
                     img.file.size(), dol_hash, opt.inputs_fnv1a);
    m += "extern \"C\" __declspec(dllexport) const WLGameStamp* wl_game_stamp() { return &kStamp; }\n\n";
    m += "extern \"C\" __declspec(dllexport) const PPCModule* wl_game_init(const WLRuntimeApi* api) {\n"
         "\tif (!api || api->abi != WL_GAME_ABI || api->size != sizeof(WLRuntimeApi)) return nullptr;\n"
         "\tbool ok = true;\n" + resolve +
         "\tif (!ok) return nullptr;\n\twl_api = api;\n";
    m += std::format("\tfor (const PPCFuncMapping* f = {}::kMappings; f->host; f++) wl_lookup_table[(f->guest - wl_code_base) / 4] = f->host;\n"
                     "\treturn &kModule;\n}}\n", ns);
    return write_file(out / "ppc_module.cpp", m);
}
