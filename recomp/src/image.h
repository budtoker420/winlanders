// SPDX-License-Identifier: GPL-2.0-or-later
// DOL image + dtk symbol loading.
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

struct Section {
    uint32_t addr = 0;
    uint32_t size = 0;
    uint32_t file_off = 0;
    bool code = false;
    std::string name;
    bool contains(uint32_t a) const { return a >= addr && a < addr + size; }
};

struct Image {
    std::vector<uint8_t> file;
    std::vector<Section> sections;  // DOL text/data sections
    uint32_t entry = 0;
    uint32_t bss_addr = 0, bss_size = 0;

    bool load_dol(const std::string& path);
    const Section* section_at(uint32_t a) const;
    bool is_code(uint32_t a) const {
        auto* s = section_at(a);
        return s && s->code;
    }
    std::optional<uint32_t> read32(uint32_t a) const;
};

struct Symbol {
    std::string name;
    uint32_t addr = 0;
    uint32_t size = 0;
    enum Kind { Function, Object, Label } kind = Label;
};

struct SymbolDb {
    std::map<uint32_t, Symbol> functions;   // dtk-known functions
    std::map<uint32_t, uint32_t> jumptables;  // table address -> byte size
    std::map<uint32_t, std::string> names;  // every named symbol

    bool load_dtk(const std::string& path);
};
