// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <string>

#include "analysis.h"
#include "image.h"

struct EmitOptions {
    std::string out_dir;
    size_t insns_per_file = 20000;
    std::string module;  // C++ namespace of this game's code; also names the exported PPCModule_<module>
    std::map<uint32_t, std::string> overrides;  // functions the runtime replaces natively: address -> name
                                                // (the runtime implements hle_<name>; the original stays __imp__fn_)
    std::map<uint32_t, std::string> hooks;  // guest address -> runtime function called before that instruction
    std::map<uint32_t, std::string> symbols;  // named addresses exported in the module's symbol table
    uint64_t inputs_fnv1a = 0;  // hash of the recompiler input files, stamped into the game DLL
};

struct EmitStats {
    size_t functions = 0, instructions = 0, files = 0;
    size_t unimplemented = 0;
    size_t indirect_fallbacks = 0;  // direct branches to non-function addresses
    size_t op_counts[512] = {};
};

bool emit_program(const Image& img, const Program& prog, const EmitOptions& opt, EmitStats& stats);
