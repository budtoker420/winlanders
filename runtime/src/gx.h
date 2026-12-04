// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>

#include <vector>

namespace rt::gx {

struct Stats {
    uint64_t fifo_bytes = 0, draws = 0, vertices = 0, bp_writes = 0, display_lists = 0, efb_copies = 0;
    uint64_t bad_opcodes = 0, tokens = 0;
};

void fifo_write(uint32_t v, int size);  // write-gather pipe (0xCC008000)
void init_video();                       // create the window + renderer
const Stats& stats();

// GX record / replay (benchmarking). WL_FIFO_RECORD=seconds,frames records, starting at the first
// display copy after `seconds`, the console memory + GX state and every GX command for `frames`
// display copies, to fifo_record.bin. replay.cpp plays such a file back without the game.
void fifo_data(const uint8_t* p, size_t n);
void save_state(std::vector<uint8_t>& out);
void load_state(const uint8_t* p, size_t n);
uint32_t last_xfb();
// RecordReplay key (any thread): record the next 2 display frames to captures\replay_NNN.bin.
void record_request();
// Vertex worker: wait until every vertex job handed out so far is done (graphics thread).
void vertex_drain();

// Pixel engine sync (hw.cpp).
void pe_finish();
void pe_token(uint16_t token, bool interrupt);

}  // namespace rt::gx
