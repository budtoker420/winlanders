// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "image.h"

struct JumpTable {
    uint32_t table_addr = 0;
    std::vector<uint32_t> targets;
};

struct Function {
    uint32_t start = 0;
    uint32_t end = 0;  // exclusive
    std::string name;  // dtk name if any
    enum Origin { Dtk, CallTarget, DataPointer, GapSweep, Alias } origin = Dtk;
    std::set<uint32_t> labels;
    std::map<uint32_t, JumpTable> jumptables;  // keyed by bctr address
};

struct AnalysisStats {
    size_t dtk = 0, call_targets = 0, data_pointers = 0, gap_sweep = 0, aliases = 0;
    size_t rejected = 0;
    size_t jumptables_found = 0, bctr_unresolved = 0;
    size_t bad_branch_targets = 0;  // branch leaves function to a non-function address
    std::vector<std::string> notes;
};

struct Program {
    std::map<uint32_t, Function> funcs;
    AnalysisStats stats;
    const Function* func_containing(uint32_t a) const;
};

Program analyze(const Image& img, const SymbolDb& syms);
