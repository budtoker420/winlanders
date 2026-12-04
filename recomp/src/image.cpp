// SPDX-License-Identifier: GPL-2.0-or-later
#include "image.h"

#include <cstdio>
#include <fstream>
#include <regex>
#include <sstream>

static uint32_t be32(const uint8_t* p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

bool Image::load_dol(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    file.assign(std::istreambuf_iterator<char>(f), {});
    if (file.size() < 0x100) return false;
    const uint8_t* h = file.data();
    for (int i = 0; i < 18; i++) {
        Section s;
        s.file_off = be32(h + i * 4);
        s.addr = be32(h + 0x48 + i * 4);
        s.size = be32(h + 0x90 + i * 4);
        s.code = i < 7;
        s.name = (s.code ? "T" : "D") + std::to_string(s.code ? i : i - 7);
        if (s.size && s.file_off + s.size <= file.size()) sections.push_back(s);
    }
    bss_addr = be32(h + 0xD8);
    bss_size = be32(h + 0xDC);
    entry = be32(h + 0xE0);
    return true;
}

const Section* Image::section_at(uint32_t a) const {
    for (auto& s : sections)
        if (s.contains(a)) return &s;
    return nullptr;
}

std::optional<uint32_t> Image::read32(uint32_t a) const {
    auto* s = section_at(a);
    if (!s || a + 4 > s->addr + s->size) return std::nullopt;
    return be32(file.data() + s->file_off + (a - s->addr));
}

bool SymbolDb::load_dtk(const std::string& path) {
    std::ifstream f(path);
    if (!f) return false;
    // name = .section:0xADDR; // type:function size:0x10 scope:global
    static const std::regex re(R"(^(\S+)\s*=\s*[^:]+:0x([0-9A-Fa-f]+);\s*//(.*)$)");
    static const std::regex re_type(R"(type:(\w+))");
    static const std::regex re_size(R"(size:0x([0-9A-Fa-f]+))");
    std::string line;
    std::smatch m, mt, ms;
    while (std::getline(f, line)) {
        if (!std::regex_match(line, m, re)) continue;
        Symbol s;
        s.name = m[1];
        s.addr = (uint32_t)std::stoul(m[2], nullptr, 16);
        std::string attrs = m[3];
        if (std::regex_search(attrs, ms, re_size)) s.size = (uint32_t)std::stoul(ms[1], nullptr, 16);
        std::string type = std::regex_search(attrs, mt, re_type) ? mt[1].str() : "";
        if (type == "function") s.kind = Symbol::Function;
        else if (type == "object") s.kind = Symbol::Object;
        else s.kind = Symbol::Label;

        if (s.kind == Symbol::Function) functions[s.addr] = s;
        if (s.name.rfind("jumptable_", 0) == 0 && s.size) jumptables[s.addr] = s.size;
        if (s.name.rfind("fn_", 0) != 0 && s.name.rfind("lbl_", 0) != 0) names[s.addr] = s.name;
    }
    return true;
}
