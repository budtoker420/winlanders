// SPDX-License-Identifier: GPL-2.0-or-later
// ppcrecomp as a library: the command line (cli.cpp) and the runtime's game builder use the same entry.
#pragma once
#include <cstdint>
#include <string>

// Arguments as on the command line (argv[0] is ignored). Returns 0 on success; progress goes to stdout.
int ppcrecomp_main(int argc, char** argv);

// Hash of the recompiler input files (a missing file counts as empty). Stamped into each game DLL, so the
// runtime rebuilds the DLL when an update ships different inputs.
uint64_t ppcrecomp_inputs_hash(const std::string& symbols, const std::string& names, const std::string& hooks,
                               const std::string& overrides);
