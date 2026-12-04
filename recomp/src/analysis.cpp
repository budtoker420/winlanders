// SPDX-License-Identifier: GPL-2.0-or-later
#include "analysis.h"

#include <algorithm>
#include <cstdio>
#include <deque>
#include <format>
#include <optional>
#include <unordered_set>

#include "ppc.h"

using namespace ppc;

const Function* Program::func_containing(uint32_t a) const {
    auto it = funcs.upper_bound(a);
    if (it == funcs.begin()) return nullptr;
    --it;
    return (a >= it->second.start && a < it->second.end) ? &it->second : nullptr;
}

namespace {

constexpr uint32_t kSprLR = 8, kSprCTR = 9;

bool bo_always(uint32_t bo) { return (bo & 0x14) == 0x14; }

uint32_t branch_target(uint32_t pc, uint32_t u, Op op) {
    if (op == Op::b) return AA(u) ? (uint32_t)LI(u) : pc + LI(u);
    return AA(u) ? (uint32_t)BD(u) : pc + BD(u);  // bc
}

bool is_prologue(uint32_t w) {
    return (w >> 16) == 0x9421       // stwu r1,-N(r1)
           || w == 0x542B073E;       // clrlwi r11,r1,28 : aligned-frame prologue
}

class Analyzer {
public:
    Analyzer(const Image& img, const SymbolDb& syms) : img_(img), syms_(syms) {}

    Program run();

private:
    const Image& img_;
    const SymbolDb& syms_;
    Program prog_;

    std::optional<uint32_t> word(uint32_t a) const { return img_.read32(a); }

    uint32_t next_func_start(uint32_t a) const {
        auto it = prog_.funcs.upper_bound(a);
        uint32_t limit = it == prog_.funcs.end() ? 0xFFFFFFFF : it->first;
        auto* s = img_.section_at(a);
        if (s) limit = std::min(limit, s->addr + s->size);
        return limit;
    }

    std::optional<JumpTable> detect_jumptable(uint32_t bctr, uint32_t fstart, uint32_t limit) const;
    uint32_t flow_extent(uint32_t start, uint32_t limit, bool& ok) const;
    bool add_function(uint32_t start, Function::Origin origin);
    void finalize(Function& f);
};

// Recognise the CodeWarrior switch idiom ending in bctr:
//   lis rB,tbl@ha ; addi rB,rB,tbl@l ; ... ; lwzx rT,rB,rI ; mtctr rT ; bctr
std::optional<JumpTable> Analyzer::detect_jumptable(uint32_t bctr, uint32_t fstart, uint32_t limit) const {
    int ctr_reg = -1;
    int want_a = -1, want_b = -1;  // candidate base registers from lwzx
    int addi_reg = -1, addi_src = -1;
    uint32_t addi_at = 0;
    int32_t lo = 0;
    // The switch bound (`cmplwi rX, N` + bgt) sits just before the dispatch; it is more
    // reliable than dtk's table size, which is occasionally truncated.
    uint32_t bound = 0;
    for (uint32_t a = bctr - 4; a >= fstart && a + 24 * 4 > bctr; a -= 4) {
        auto w = word(a);
        if (!w) break;
        if (decode(*w) == Op::cmpli) { bound = UIMM(*w) + 1; break; }
    }

    auto build = [&](uint32_t table_addr, bool require_dtk) -> std::optional<JumpTable> {
        JumpTable jt;
        jt.table_addr = table_addr;
        uint32_t count = 0;
        if (auto it = syms_.jumptables.find(jt.table_addr); it != syms_.jumptables.end()) count = it->second / 4;
        if (bound && bound <= 4096) count = bound;
        for (uint32_t i = 0; i < (count ? count : 4096u); i++) {
            auto t = word(jt.table_addr + i * 4);
            if (!t || (*t & 3) || *t < fstart || *t >= limit || !img_.is_code(*t)) {
                if (count) return std::nullopt;  // dtk said N entries but one is bad
                break;
            }
            jt.targets.push_back(*t);
        }
        // Without dtk's size, a prologue-loaded base is only trusted if it yields a real table
        // (several entries, all landing inside this function).
        if (jt.targets.empty() || (require_dtk && !count && jt.targets.size() < 2)) return std::nullopt;
        return jt;
    };

    for (uint32_t a = bctr - 4; a >= fstart && a + 48 * 4 > bctr; a -= 4) {
        auto w = word(a);
        if (!w) break;
        Op op = decode(*w);
        if (op == Op::bclr || op == Op::bcctr || op == Op::rfi) break;
        if (op == Op::b && !LK(*w)) break;
        if (ctr_reg < 0) {
            if (op == Op::mtspr && SPR(*w) == kSprCTR) ctr_reg = (int)RD(*w);
            continue;
        }
        if (want_a < 0) {
            if (op == Op::lwzx && (int)RD(*w) == ctr_reg) {
                want_a = (int)RA(*w);
                want_b = (int)RB(*w);
            }
            continue;
        }
        if (addi_reg < 0) {
            if (op == Op::addi && RA(*w) != 0 && ((int)RD(*w) == want_a || (int)RD(*w) == want_b)) {
                addi_reg = (int)RD(*w);
                addi_src = (int)RA(*w);
                addi_at = a;
                lo = SIMM(*w);
            }
            continue;
        }
        if (op == Op::addis && RA(*w) == 0 && (int)RD(*w) == addi_src)
            return build((UIMM(*w) << 16) + (uint32_t)lo, false);
    }
    // The high half is often loaded once in the prologue into a callee-saved register
    // (lis r31,tbl@ha ... addi r3,r31,tbl@l). Take the last such lis before the addi,
    // but only trust it when dtk independently knows a table at that address.
    if (addi_src > 0 && addi_at) {
        std::optional<uint32_t> hi;
        for (uint32_t a = fstart; a < addi_at; a += 4) {
            auto w = word(a);
            if (w && decode(*w) == Op::addis && RA(*w) == 0 && (int)RD(*w) == addi_src) hi = UIMM(*w);
        }
        if (hi) return build((*hi << 16) + (uint32_t)lo, true);
    }
    return std::nullopt;
}

// Follow control flow from `start`, never past `limit`. Returns exclusive end.
uint32_t Analyzer::flow_extent(uint32_t start, uint32_t limit, bool& ok) const {
    ok = true;
    std::deque<uint32_t> work{start};
    std::unordered_set<uint32_t> seen;
    uint32_t end = start;
    while (!work.empty()) {
        uint32_t a = work.front();
        work.pop_front();
        while (a < limit) {
            if (!seen.insert(a).second) break;
            auto w = word(a);
            if (!w || !img_.is_code(a)) { ok = false; return 0; }
            Op op = decode(*w);
            if (op == Op::invalid) { ok = false; return 0; }
            end = std::max(end, a + 4);
            bool stop = false;
            // Data misread as code tends to branch to nonsense: reject the whole candidate.
            if ((op == Op::b || op == Op::bc) && !img_.is_code(branch_target(a, *w, op))) {
                ok = false;
                return 0;
            }
            switch (op) {
            case Op::b:
                if (!LK(*w)) {
                    uint32_t t = branch_target(a, *w, op);
                    if (t >= start && t < limit) work.push_back(t);
                    stop = true;
                }
                break;
            case Op::bc:
                if (!LK(*w)) {
                    uint32_t t = branch_target(a, *w, op);
                    if (t >= start && t < limit) work.push_back(t);
                    if (bo_always(RD(*w))) stop = true;
                }
                break;
            case Op::bclr:
                if (bo_always(RD(*w)) && !LK(*w)) stop = true;
                break;
            case Op::bcctr:
                if (bo_always(RD(*w)) && !LK(*w)) {
                    if (auto jt = detect_jumptable(a, start, limit))
                        for (uint32_t t : jt->targets) work.push_back(t);
                    stop = true;
                }
                break;
            case Op::rfi:
                stop = true;
                break;
            default:
                break;
            }
            if (stop) break;
            a += 4;
        }
    }
    return end;
}

bool Analyzer::add_function(uint32_t start, Function::Origin origin) {
    if (prog_.funcs.count(start) || !img_.is_code(start) || (start & 3)) return false;
    if (prog_.func_containing(start)) return false;
    bool ok = false;
    uint32_t end = flow_extent(start, next_func_start(start), ok);
    if (!ok || end <= start) {
        prog_.stats.rejected++;
        return false;
    }
    Function f;
    f.start = start;
    f.end = end;
    f.origin = origin;
    prog_.funcs.emplace(start, std::move(f));
    switch (origin) {
    case Function::CallTarget: prog_.stats.call_targets++; break;
    case Function::DataPointer: prog_.stats.data_pointers++; break;
    case Function::GapSweep: prog_.stats.gap_sweep++; break;
    default: break;
    }
    return true;
}

// Collect labels and jump tables for an established function.
void Analyzer::finalize(Function& f) {
    for (uint32_t a = f.start; a < f.end; a += 4) {
        auto w = word(a);
        if (!w) break;
        Op op = decode(*w);
        if ((op == Op::b || op == Op::bc) && !LK(*w)) {
            uint32_t t = branch_target(a, *w, op);
            if (t >= f.start && t < f.end) f.labels.insert(t);
            else if (!prog_.funcs.count(t)) prog_.stats.bad_branch_targets++;
        } else if (op == Op::bcctr && !LK(*w)) {
            if (auto jt = detect_jumptable(a, f.start, f.end)) {
                for (uint32_t t : jt->targets) f.labels.insert(t);
                f.jumptables.emplace(a, std::move(*jt));
                prog_.stats.jumptables_found++;
            } else {
                prog_.stats.bctr_unresolved++;
            }
        }
    }
}

Program Analyzer::run() {
    // 1) dtk functions.
    for (auto& [addr, s] : syms_.functions) {
        if (!s.size || !img_.is_code(addr)) continue;
        Function f;
        f.start = addr;
        f.end = addr + s.size;
        f.name = s.name.rfind("fn_", 0) == 0 ? "" : s.name;
        f.origin = Function::Dtk;
        prog_.funcs.emplace(addr, std::move(f));
    }
    // dtk occasionally runs a function into embedded data; trim those to their real flow.
    for (auto it = prog_.funcs.begin(); it != prog_.funcs.end();) {
        Function& f = it->second;
        bool has_invalid = false;
        for (uint32_t a = f.start; a < f.end && !has_invalid; a += 4) {
            auto w = word(a);
            has_invalid = !w || decode(*w) == Op::invalid;
        }
        if (f.end - f.start == 4) {  // one-word "function" that branches into nowhere is data
            uint32_t w = *word(f.start);
            Op op = decode(w);
            if ((op == Op::b || op == Op::bc) && !img_.is_code(branch_target(f.start, w, op))) has_invalid = true;
        }
        if (has_invalid) {
            bool ok = false;
            uint32_t end = flow_extent(f.start, f.end, ok);
            prog_.stats.notes.push_back(std::format("dtk function {:08X}-{:08X} contains invalid words: {}", f.start,
                                                    f.end, ok ? std::format("trimmed to {:08X}", end) : "dropped"));
            if (!ok) { it = prog_.funcs.erase(it); continue; }
            f.end = end;
        }
        ++it;
    }
    prog_.stats.dtk = prog_.funcs.size();

    // Jump tables are pointer arrays into the middle of functions; their words must not seed functions.
    std::unordered_set<uint32_t> jt_words;
    for (auto& [addr, size] : syms_.jumptables)
        for (uint32_t o = 0; o < size; o += 4) jt_words.insert(addr + o);
    for (auto& s : img_.sections) {
        if (!s.code) continue;
        for (uint32_t a = s.addr; a < s.addr + s.size; a += 4) {
            auto w = word(a);
            if (!w || decode(*w) != Op::bcctr || !bo_always(RD(*w)) || LK(*w)) continue;
            if (auto jt = detect_jumptable(a, s.addr, s.addr + s.size))
                for (size_t i = 0; i < jt->targets.size(); i++) jt_words.insert(jt->table_addr + (uint32_t)i * 4);
        }
    }

    for (int pass = 0; pass < 8; pass++) {
        size_t before = prog_.funcs.size();

        // 2) bl targets.
        std::vector<uint32_t> calls;
        for (auto& [_, f] : prog_.funcs)
            for (uint32_t a = f.start; a < f.end; a += 4) {
                auto w = word(a);
                if (!w) continue;
                Op op = decode(*w);
                if (op == Op::b) {  // bl targets, and b out of the function (tail calls)
                    uint32_t t = branch_target(a, *w, op);
                    if (LK(*w) || t < f.start || t >= f.end) calls.push_back(t);
                }
            }
        for (uint32_t t : calls) add_function(t, Function::CallTarget);

        // 3) pointers anywhere in the image that land on a plausible function start.
        for (auto& s : img_.sections) {
            for (uint32_t off = 0; off + 4 <= s.size; off += 4) {
                uint32_t v = *word(s.addr + off);
                if ((v & 3) || !img_.is_code(v) || prog_.funcs.count(v)) continue;
                if (jt_words.count(s.addr + off)) continue;
                // Inside code sections only trust words that are not themselves reachable code.
                if (s.code && prog_.func_containing(s.addr + off)) continue;
                auto pw = word(v - 4);
                auto tw = word(v);
                bool plausible = (tw && is_prologue(*tw)) ||
                                 (pw && (*pw == 0x4E800020 || *pw == 0 || (decode(*pw) == Op::b && !LK(*pw))));
                if (plausible) add_function(v, Function::DataPointer);
            }
        }

        // 3b) code addresses materialised with lis/addi (function pointers passed as arguments,
        //     stored into vtables at runtime, ...).
        for (auto& [_, f] : std::map<uint32_t, Function>(prog_.funcs)) {
            uint32_t hi_val[32] = {};
            bool hi_ok[32] = {};
            for (uint32_t a = f.start; a < f.end; a += 4) {
                auto w = word(a);
                if (!w) break;
                Op op = decode(*w);
                if (op == Op::addis && RA(*w) == 0) {
                    hi_val[RD(*w)] = UIMM(*w) << 16;
                    hi_ok[RD(*w)] = true;
                    continue;
                }
                if ((op == Op::addi || op == Op::ori) && hi_ok[RA(*w)]) {
                    uint32_t v = hi_val[RA(*w)] + (op == Op::addi ? (uint32_t)SIMM(*w) : UIMM(*w));
                    if (!(v & 3) && img_.is_code(v) && !prog_.funcs.count(v) && !jt_words.count(v)) {
                        auto tw = word(v);
                        auto pw = word(v - 4);
                        bool plausible = (tw && is_prologue(*tw)) ||
                                         (pw && (*pw == 0x4E800020 || *pw == 0 || (decode(*pw) == Op::b && !LK(*pw))));
                        if (plausible) add_function(v, Function::DataPointer);
                    }
                }
                // Any other write to a register invalidates its tracked high half.
                if (op != Op::stw && op != Op::stb && op != Op::sth && op != Op::cmpli && op != Op::cmpi &&
                    op != Op::b && op != Op::bc && op != Op::bclr && op != Op::bcctr)
                    hi_ok[RD(*w)] = false;
            }
        }

        // 4) sweep uncovered code. A start is only plausible right after a terminator,
        //    zero padding, the section start, or the end of an established function;
        //    otherwise we would carve "functions" out of data blobs.
        for (auto& s : img_.sections) {
            if (!s.code) continue;
            uint32_t a = s.addr;
            bool after_func = true;
            while (a < s.addr + s.size) {
                if (auto* f = prog_.func_containing(a)) { a = f->end; after_func = true; continue; }
                auto w = word(a);
                if (!w || *w == 0 || decode(*w) == Op::invalid) { a += 4; after_func = false; continue; }
                bool plausible = after_func || a == s.addr || is_prologue(*w);
                if (!plausible) {
                    auto pw = word(a - 4);
                    Op pop = pw ? decode(*pw) : Op::invalid;
                    plausible = pw && (*pw == 0 || *pw == 0x4E800020 || (pop == Op::b && !LK(*pw)) ||
                                       (pop == Op::bcctr && bo_always(RD(*pw)) && !LK(*pw)) || pop == Op::rfi);
                }
                if (plausible && add_function(a, Function::GapSweep)) {
                    a = prog_.funcs.at(a).end;
                    after_func = true;
                } else {
                    a += 4;
                    after_func = false;
                }
            }
        }

        if (prog_.funcs.size() == before) break;
    }

    // 5) Secondary entry points: calls into the middle of a function (e.g. CodeWarrior's
    //    _savegpr_N / _restgpr_N inside __save_gpr). Emit each as its own function running
    //    from the entry to the end of the containing function.
    std::map<uint32_t, uint32_t> aliases;
    for (auto& [_, f] : prog_.funcs)
        for (uint32_t a = f.start; a < f.end; a += 4) {
            auto w = word(a);
            if (!w || decode(*w) != Op::b) continue;
            uint32_t t = branch_target(a, *w, Op::b);
            if (!LK(*w) && t >= f.start && t < f.end) continue;  // local branch
            if (prog_.funcs.count(t)) continue;
            if (auto* host = prog_.func_containing(t)) aliases.emplace(t, host->end);
        }
    for (auto& [t, end] : aliases) {
        Function f;
        f.start = t;
        f.end = end;
        f.origin = Function::Alias;
        prog_.funcs.emplace(t, std::move(f));
    }
    prog_.stats.aliases = aliases.size();

    for (auto& [_, f] : prog_.funcs) finalize(f);

    std::set<uint32_t> used;
    for (auto& [_, f] : prog_.funcs)
        for (auto& [__, jt] : f.jumptables) used.insert(jt.table_addr);
    for (auto& [addr, size] : syms_.jumptables)
        if (!used.count(addr)) {
            auto first = word(addr);
            auto* owner = first ? prog_.func_containing(*first) : nullptr;
            prog_.stats.notes.push_back(std::format("dtk jump table {:08X} ({} entries) unused; first target {:08X} in {}",
                                                    addr, size / 4, first.value_or(0),
                                                    owner ? std::format("fn {:08X}-{:08X}", owner->start, owner->end)
                                                          : std::string("no function")));
        }
    return std::move(prog_);
}

}  // namespace

Program analyze(const Image& img, const SymbolDb& syms) {
    return Analyzer(img, syms).run();
}
