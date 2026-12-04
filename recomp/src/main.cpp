// SPDX-License-Identifier: GPL-2.0-or-later
// ppcrecomp: Broadway DOL -> C++ static recompiler. The CLI (cli.cpp) and the runtime's game builder
// (runtime/src/builder.cpp) both call ppcrecomp_main.
//
//   ppcrecomp --module ssa --dol games/ssa/main.dol --symbols games/ssa/symbols.txt --out generated/ssa
//             [--names N] [--hooks H] [--overrides O] [--insns-per-file N] [--report report.txt]
// The game's code goes into namespace <module> and is exported as PPCModule_<module>.
#include <algorithm>
#include <cctype>
#include <chrono>
#include <set>
#include <cstdio>
#include <format>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "analysis.h"
#include "driver.h"
#include "emit.h"
#include "image.h"
#include "ppc.h"

static std::vector<std::vector<std::string>> read_table(const std::string& path, bool& ok) {
    std::vector<std::vector<std::string>> rows;
    std::ifstream f(path);
    ok = (bool)f;
    std::string line;
    while (std::getline(f, line)) {
        if (auto hash = line.find('#'); hash != std::string::npos) line.resize(hash);
        std::vector<std::string> cols;
        size_t i = 0;
        while (true) {
            i = line.find_first_not_of(" \t\r", i);
            if (i == std::string::npos) break;
            size_t j = line.find_first_of(" \t\r", i);
            cols.push_back(line.substr(i, j - i));
            if (j == std::string::npos) break;
            i = j;
        }
        if (!cols.empty()) rows.push_back(std::move(cols));
    }
    return rows;
}

static bool c_ident(const std::string& s) {
    if (s.empty() || std::isdigit((unsigned char)s[0])) return false;
    for (char c : s)
        if (!std::isalnum((unsigned char)c) && c != '_') return false;
    return true;
}

uint64_t ppcrecomp_inputs_hash(const std::string& symbols, const std::string& names, const std::string& hooks,
                               const std::string& overrides) {
    uint64_t h = 1469598103934665603ull;
    for (const std::string* path : {&symbols, &names, &hooks, &overrides}) {
        std::ifstream f(*path, std::ios::binary);
        std::string data((std::istreambuf_iterator<char>(f)), {});
        for (unsigned char c : data) h = (h ^ c) * 1099511628211ull;
        h = (h ^ 0xFF) * 1099511628211ull;  // separator: moving bytes between files changes the hash
    }
    return h;
}

int ppcrecomp_main(int argc, char** argv) {
    std::string dol, syms, out = "generated", overrides, report, names, hooks;
    EmitOptions opt;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--dol") dol = next();
        else if (a == "--module") opt.module = next();
        else if (a == "--symbols") syms = next();
        else if (a == "--out") out = next();
        else if (a == "--overrides") overrides = next();
        else if (a == "--names") names = next();
        else if (a == "--hooks") hooks = next();
        else if (a == "--report") report = next();
        else if (a == "--insns-per-file") opt.insns_per_file = std::stoul(next());
        else { std::fprintf(stderr, "unknown argument: %s\n", a.c_str()); return 2; }
    }
    if (dol.empty() || syms.empty() || !c_ident(opt.module)) {
        std::fprintf(stderr, "usage: ppcrecomp --module <name> --dol <main.dol> --symbols <symbols.txt> [--out dir]\n");
        return 2;
    }
    auto t0 = std::chrono::steady_clock::now();

    Image img;
    if (!img.load_dol(dol)) { std::fprintf(stderr, "failed to load %s\n", dol.c_str()); return 1; }
    SymbolDb db;
    if (!db.load_dtk(syms)) { std::fprintf(stderr, "failed to load %s\n", syms.c_str()); return 1; }
    if (!names.empty()) {
        bool ok;
        for (auto& row : read_table(names, ok))
            if (row.size() >= 2) db.names[(uint32_t)std::stoul(row[0], nullptr, 16)] = row[1];
        if (!ok) { std::fprintf(stderr, "failed to load %s\n", names.c_str()); return 1; }
    }
    if (!hooks.empty()) {
        bool ok;
        for (auto& row : read_table(hooks, ok))
            if (row.size() >= 2) opt.hooks[(uint32_t)std::stoul(row[0], nullptr, 16)] = row[1];
        if (!ok) { std::fprintf(stderr, "failed to load %s\n", hooks.c_str()); return 1; }
    }
    std::map<std::string, uint32_t> by_name;
    for (auto& [addr, n] : db.names) by_name.emplace(n, addr);
    std::vector<std::pair<std::string, uint32_t>> hle;  // name -> address
    if (!overrides.empty()) {
        bool ok;
        for (auto& row : read_table(overrides, ok)) {
            auto it = by_name.find(row[0]);
            if (it == by_name.end()) { std::fprintf(stderr, "override: unknown symbol %s\n", row[0].c_str()); return 1; }
            hle.push_back({row[0], it->second});
            opt.overrides[it->second] = row[0];
        }
        if (!ok) { std::fprintf(stderr, "failed to load %s\n", overrides.c_str()); return 1; }
    }
    std::printf("DOL: %zu sections, entry %08X | dtk: %zu functions, %zu jump tables\n", img.sections.size(),
                img.entry, db.functions.size(), db.jumptables.size());

    Program prog = analyze(img, db);
    auto& s = prog.stats;
    for (auto& [addr, f] : prog.funcs)
        if (auto it = db.names.find(addr); it != db.names.end() && f.name.empty()) f.name = it->second;

    opt.out_dir = out;
    opt.inputs_fnv1a = ppcrecomp_inputs_hash(syms, names, hooks, overrides);
    EmitStats es;
    for (auto& [name, addr] : hle)
        if (!prog.funcs.count(addr)) { std::fprintf(stderr, "override %s: no function at %08X\n", name.c_str(), addr); return 1; }
    {
        std::set<std::string> seen;  // first address of each name, as the old SYM_ header had it
        for (auto& [addr, n] : db.names)
            if (c_ident(n) && seen.insert(n).second) opt.symbols[addr] = n;
    }
    if (!emit_program(img, prog, opt, es)) { std::fprintf(stderr, "failed writing output\n"); return 1; }
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    // Coverage of code sections.
    uint64_t code_bytes = 0, covered = 0;
    for (auto& sec : img.sections)
        if (sec.code) code_bytes += sec.size;
    std::vector<std::pair<uint32_t, uint32_t>> gaps;  // uncovered code ranges
    {
        uint32_t cursor = 0;
        const Section* cur = nullptr;
        for (auto& [_, f] : prog.funcs) {
            if (f.origin == Function::Alias) continue;
            covered += f.end - f.start;
            const Section* sec = img.section_at(f.start);
            if (sec != cur) {
                if (cur && cursor < cur->addr + cur->size) gaps.push_back({cursor, cur->addr + cur->size});
                cur = sec;
                cursor = sec->addr;
            }
            if (f.start > cursor) gaps.push_back({cursor, f.start});
            cursor = std::max(cursor, f.end);
        }
        if (cur && cursor < cur->addr + cur->size) gaps.push_back({cursor, cur->addr + cur->size});
    }

    std::string r;
    r += std::format("functions: {} (dtk {}, +call targets {}, +data pointers {}, +gap sweep {}, +secondary entries {}; "
                     "rejected candidates {})\n",
                     prog.funcs.size(), s.dtk, s.call_targets, s.data_pointers, s.gap_sweep, s.aliases, s.rejected);
    r += std::format("code coverage: {} / {} bytes ({:.2f}%)\n", covered, code_bytes, 100.0 * covered / code_bytes);
    r += std::format("jump tables: {} resolved, {} bctr treated as indirect tail calls\n", s.jumptables_found,
                     s.bctr_unresolved);
    r += std::format("branches leaving a function to a non-function address: {}\n", s.bad_branch_targets);
    r += std::format("emitted: {} functions, {} instructions, {} files\n", es.functions, es.instructions, es.files);
    r += std::format("unimplemented sites: {} | indirect fallbacks: {}\n", es.unimplemented, es.indirect_fallbacks);
    r += std::format("time: {:.1f}s\n", secs);
    for (auto& n : s.notes) r += "note: " + n + "\n";
    r += "\nopcode histogram:\n";
    std::vector<std::pair<size_t, int>> hist;
    for (int i = 0; i < (int)ppc::Op::count; i++)
        if (es.op_counts[i]) hist.push_back({es.op_counts[i], i});
    std::sort(hist.rbegin(), hist.rend());
    for (auto& [n, i] : hist) r += std::format("  {:<12} {}\n", ppc::op_name((ppc::Op)i), n);
    std::sort(gaps.begin(), gaps.end(), [](auto& x, auto& y) { return x.second - x.first > y.second - y.first; });
    r += std::format("\nuncovered code ranges ({}), largest first:\n", gaps.size());
    for (auto& [lo, hi] : gaps) r += std::format("  {:08X}-{:08X} {:6} bytes\n", lo, hi, hi - lo);

    std::fputs(r.substr(0, r.find("\nopcode")).c_str(), stdout);
    std::fputs("\n", stdout);
    if (!report.empty()) std::ofstream(report) << r;
    return 0;
}
