// SPDX-License-Identifier: GPL-2.0-or-later
// Virtual Portal of Power.
//
// Protocol (commands arrive as HID SET_REPORT; replies/status are read by interrupt IN polls):
//   'A' activate   'C' colour   'J' fade colour   'L' side light   'M' speaker
//   'Q' query block 'R' ready   'S' status        'V' ?            'W' write block
// Status reply: 'S', u32 LE of 16 two-bit slot states (slot 0 = low bits), counter, active flag.
// Slot states: 0 removed, 1 present, 2 removing, 3 just added.
//
// Figures are 1 KB MIFARE-style images (64 blocks x 16 bytes). New figures are generated
// here: random serial + BCC, character ID/variant + CRC16 in block 1, per-sector keys in
// the trailers, and an empty data area -- the state of a toy fresh out of the package,
// which the game then sets up itself.
#include "portal.h"

#include <array>
#include <cctype>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <fstream>
#include <random>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "rt.h"

namespace fs = std::filesystem;

namespace rt::portal {
namespace {

constexpr int kSlots = 16;
constexpr size_t kFigureSize = 1024;

struct FigureInfo {
    const char* name;
    uint16_t id, variant;
    const char* group;    // menu grouping: element, or "Specials"
    const char* element;
};
// Line-up, in the menu's order: by element (Spyro's Adventure core, Giants core, Giant), then
// LightCore, Series 2 re-releases and the specials. IDs / variants as on the real toys (block 1).
// Spyro's Adventure names are unchanged, so figure files are shared with that game.
constexpr FigureInfo kFigures[] = {
    {"Whirlwind", 0, 0x0000, "Air", "Air"},
    {"Sonic Boom", 1, 0x0000, "Air", "Air"},
    {"Warnado", 2, 0x0000, "Air", "Air"},
    {"Lightning Rod", 3, 0x0000, "Air", "Air"},
    {"Jet-Vac", 100, 0x1000, "Air", "Air"},
    {"Swarm", 101, 0x1206, "Air", "Air"},
    {"Bash", 4, 0x0000, "Earth", "Earth"},
    {"Terrafin", 5, 0x0000, "Earth", "Earth"},
    {"Dino-Rang", 6, 0x0000, "Earth", "Earth"},
    {"Prism Break", 7, 0x0000, "Earth", "Earth"},
    {"Flashwing", 103, 0x1000, "Earth", "Earth"},
    {"Crusher", 102, 0x1206, "Earth", "Earth"},
    {"Sunburn", 8, 0x0000, "Fire", "Fire"},
    {"Eruptor", 9, 0x0000, "Fire", "Fire"},
    {"Ignitor", 10, 0x0000, "Fire", "Fire"},
    {"Flameslinger", 11, 0x0000, "Fire", "Fire"},
    {"Hot Dog", 105, 0x1000, "Fire", "Fire"},
    {"Hot Head", 104, 0x1206, "Fire", "Fire"},
    {"Zap", 12, 0x0000, "Water", "Water"},
    {"Wham-Shell", 13, 0x0000, "Water", "Water"},
    {"Gill Grunt", 14, 0x0000, "Water", "Water"},
    {"Slam Bam", 15, 0x0000, "Water", "Water"},
    {"Chill", 106, 0x1000, "Water", "Water"},
    {"Thumpback", 107, 0x1206, "Water", "Water"},
    {"Spyro", 16, 0x0000, "Magic", "Magic"},
    {"Voodood", 17, 0x0000, "Magic", "Magic"},
    {"Double Trouble", 18, 0x0000, "Magic", "Magic"},
    {"Wrecking Ball", 23, 0x0000, "Magic", "Magic"},
    {"Pop Fizz", 108, 0x1000, "Magic", "Magic"},
    {"Ninjini", 109, 0x1206, "Magic", "Magic"},
    {"Trigger Happy", 19, 0x0000, "Tech", "Tech"},
    {"Drobot", 20, 0x0000, "Tech", "Tech"},
    {"Drill Sergeant", 21, 0x0000, "Tech", "Tech"},
    {"Boomer", 22, 0x0000, "Tech", "Tech"},
    {"Sprocket", 111, 0x1000, "Tech", "Tech"},
    {"Bouncer", 110, 0x1206, "Tech", "Tech"},
    {"Camo", 24, 0x0000, "Life", "Life"},
    {"Zook", 25, 0x0000, "Life", "Life"},
    {"Stealth Elf", 26, 0x0000, "Life", "Life"},
    {"Stump Smash", 27, 0x0000, "Life", "Life"},
    {"Shroomboom", 113, 0x1000, "Life", "Life"},
    {"Tree Rex", 112, 0x1206, "Life", "Life"},
    {"Hex", 29, 0x0000, "Undead", "Undead"},
    {"Chop Chop", 30, 0x0000, "Undead", "Undead"},
    {"Ghost Roaster", 31, 0x0000, "Undead", "Undead"},
    {"Cynder", 32, 0x0000, "Undead", "Undead"},
    {"Fright Rider", 115, 0x1000, "Undead", "Undead"},
    {"Eye-Brawl", 114, 0x1206, "Undead", "Undead"},
    {"LightCore Jet-Vac", 100, 0x1206, "LightCore", "Air"},
    {"LightCore Prism Break", 7, 0x1206, "LightCore", "Earth"},
    {"LightCore Eruptor", 9, 0x1206, "LightCore", "Fire"},
    {"LightCore Chill", 106, 0x1206, "LightCore", "Water"},
    {"LightCore Pop Fizz", 108, 0x1206, "LightCore", "Magic"},
    {"LightCore Drobot", 20, 0x1206, "LightCore", "Tech"},
    {"LightCore Shroomboom", 113, 0x1206, "LightCore", "Life"},
    {"LightCore Hex", 29, 0x1206, "LightCore", "Undead"},
    {"Whirlwind (Series 2)", 0, 0x1801, "Series 2", "Air"},
    {"Sonic Boom (Series 2)", 1, 0x1801, "Series 2", "Air"},
    {"Lightning Rod (Series 2)", 3, 0x1801, "Series 2", "Air"},
    {"Bash (Series 2)", 4, 0x1801, "Series 2", "Earth"},
    {"Terrafin (Series 2)", 5, 0x1801, "Series 2", "Earth"},
    {"Prism Break (Series 2)", 7, 0x1801, "Series 2", "Earth"},
    {"Eruptor (Series 2)", 9, 0x1801, "Series 2", "Fire"},
    {"Ignitor (Series 2)", 10, 0x1801, "Series 2", "Fire"},
    {"Flameslinger (Series 2)", 11, 0x1801, "Series 2", "Fire"},
    {"Zap (Series 2)", 12, 0x1801, "Series 2", "Water"},
    {"Gill Grunt (Series 2)", 14, 0x1801, "Series 2", "Water"},
    {"Slam Bam (Series 2)", 15, 0x1801, "Series 2", "Water"},
    {"Spyro (Series 2)", 16, 0x1801, "Series 2", "Magic"},
    {"Double Trouble (Series 2)", 18, 0x1801, "Series 2", "Magic"},
    {"Wrecking Ball (Series 2)", 23, 0x1801, "Series 2", "Magic"},
    {"Trigger Happy (Series 2)", 19, 0x1801, "Series 2", "Tech"},
    {"Drobot (Series 2)", 20, 0x1801, "Series 2", "Tech"},
    {"Drill Sergeant (Series 2)", 21, 0x1801, "Series 2", "Tech"},
    {"Zook (Series 2)", 25, 0x1801, "Series 2", "Life"},
    {"Stealth Elf (Series 2)", 26, 0x1801, "Series 2", "Life"},
    {"Stump Smash (Series 2)", 27, 0x1801, "Series 2", "Life"},
    {"Hex (Series 2)", 29, 0x1801, "Series 2", "Undead"},
    {"Chop Chop (Series 2)", 30, 0x1801, "Series 2", "Undead"},
    {"Cynder (Series 2)", 32, 0x1801, "Series 2", "Undead"},
    {"Dark Spyro", 28, 0x0000, "Specials", "Magic"},
    {"Legendary Bash", 404, 0x0000, "Specials", "Earth"},
    {"Legendary Spyro", 416, 0x0000, "Specials", "Magic"},
    {"Legendary Trigger Happy", 419, 0x0000, "Specials", "Tech"},
    {"Legendary Chop Chop", 430, 0x0000, "Specials", "Undead"},
    {"Legendary Jet-Vac", 100, 0x1403, "Specials", "Air"},
    {"Legendary Ignitor", 10, 0x1C03, "Specials", "Fire"},
    {"Legendary Slam Bam", 15, 0x1C03, "Specials", "Water"},
    {"Legendary Stealth Elf", 26, 0x1C03, "Specials", "Life"},
    {"Legendary Bouncer", 110, 0x1603, "Specials", "Tech"},
    {"Legendary Chill", 106, 0x1603, "Specials", "Water"},
};

int g_generation = 1;  // figures the running game knows: 0 Spyro's Adventure, 1 Giants (game.h)

// Magic items and Adventure Packs: toys that stand on the portal next to the Skylander. IDs / variants as
// on the real toys (the same list as Dolphin's). Adventure Packs unlock their level when first placed.
struct ItemInfo {
    const char* name;
    uint16_t id, variant;
    const char* group;  // "Magic Items" or "Adventure Packs"
    int generation;     // 0 Spyro's Adventure (works in Giants too), 1 Giants only
};
constexpr ItemInfo kItems[] = {
    {"Anvil Rain", 200, 0x0000, "Magic Items", 0},
    {"Hidden Treasure", 201, 0x0000, "Magic Items", 0},
    {"Healing Elixir", 202, 0x0000, "Magic Items", 0},
    {"Ghost Pirate Swords", 203, 0x0000, "Magic Items", 0},
    {"Time Twister Hourglass", 204, 0x0000, "Magic Items", 0},
    {"Sky-Iron Shield", 205, 0x0000, "Magic Items", 0},
    {"Winged Boots", 206, 0x0000, "Magic Items", 0},
    {"Sparx Dragonfly", 207, 0x0000, "Magic Items", 0},
    {"Platinum Hidden Treasure", 201, 0x0002, "Magic Items", 1},
    {"Dragonfire Cannon", 208, 0x1206, "Magic Items", 1},
    {"Golden Dragonfire Cannon", 208, 0x1602, "Magic Items", 1},
    {"Scorpion Striker Catapult", 209, 0x1206, "Magic Items", 1},
    {"Dragon's Peak", 300, 0x0000, "Adventure Packs", 0},
    {"Empire of Ice", 301, 0x0000, "Adventure Packs", 0},
    {"Pirate Seas", 302, 0x0000, "Adventure Packs", 0},
    {"Darklight Crypt", 303, 0x0000, "Adventure Packs", 0},
    {"Volcanic Vault", 304, 0x0000, "Adventure Packs", 0},
};

// Spyro's Adventure toys have variant 0 and IDs below 100 (or the 400s legendaries); everything else
// (Giants core / Giants, LightCore, Series 2, new legendaries) came with Giants.
int figure_generation(const FigureInfo& fi) { return fi.variant != 0 || (fi.id >= 100 && fi.id < 400) ? 1 : 0; }
bool known(const FigureInfo& fi) { return figure_generation(fi) <= g_generation; }

// Help text at the top of the roster file, listing the Skylanders this game knows.
std::string roster_header() {
    std::string h =
        "# Your Skylanders, one per line. The first is on the portal when the game starts;\n"
        "# switch while playing with ] (next) and [ (previous) - rebind in winlanders.ini.\n"
        "# Easier: press F2 in the game and pick them on the Portal page (also saves presets).\n"
        "# A figure is created in figures\\ the first time it is used and keeps its level,\n"
        "# gold and upgrades there. Copy names from the list below (capitals don't matter).\n"
        "#\n"
        "# Available Skylanders:\n";
    std::string group, line;
    auto flush = [&] { if (!line.empty()) h += line + "\n"; line.clear(); };
    for (auto& fi : kFigures) {
        if (!known(fi)) continue;
        if (fi.group != group) {
            flush();
            group = fi.group;
            line = "#   " + group + ":";
            line.append(line.size() < 14 ? 14 - line.size() : 1, ' ');
        } else {
            line += ", ";
        }
        if (line.size() + std::strlen(fi.name) > 96) {
            line.pop_back();  // keep the comma, wrap
            flush();
            line = "#" + std::string(13, ' ');
        }
        line += fi.name;
    }
    flush();
    return h + "#\n# Your roster:\n";
}

struct Slot {
    bool present = false;
    uint8_t state = 0;            // current two-bit state
    std::deque<uint8_t> pending;  // states still to report, one per status poll
    std::array<uint8_t, kFigureSize> data{};
    fs::path file;
};

std::array<Slot, kSlots> g_slots;

// Roster from portal.txt and the Skylander currently standing on the portal.
std::vector<std::string> g_roster;
int g_roster_index = -1;     // roster entry on the portal (-1 none)
int g_current_slot = -1;     // portal slot it occupies
std::string g_pending_name;  // next Skylander, placed once the removal has been seen
uint64_t g_pending_at = 0;   // timebase when it goes on
std::mutex g_roster_mu;      // roster, presets and requests: read and changed by the window / menu threads
constexpr int kNoRequest = -2;
int g_request = kNoRequest;  // menu: roster index to put on the portal (-1: none), applied by poll()
// The portal holds the Skylander and at most one item (magic item or Adventure Pack), as the game expects:
// only one magic item is active at a time. Another item replaces it, off first and on half a second later.
std::string g_item;                    // item on the portal ("" none)
int g_item_slot = -1;                  // portal slot it occupies
bool g_item_requested = false;         // menu: g_item_request is waiting for poll()
std::string g_item_request;            // item the menu wants on the portal ("" none)
std::string g_item_pending;            // next item, placed once the previous one's removal has been seen
uint64_t g_item_pending_at = 0;        // timebase when it goes on
// The item on the portal or about to be (g_roster_mu held): what the menu shows.
const std::string& item_shown() {
    return g_item_requested ? g_item_request : !g_item_pending.empty() ? g_item_pending : g_item;
}
std::string g_config_path = "portal.txt", g_presets_path = "portal_presets.txt";
struct PresetEntry {
    std::string name;
    std::vector<std::string> roster;
};
std::vector<PresetEntry> g_presets;
std::deque<std::array<uint8_t, 32>> g_replies;
bool g_active = true;
uint8_t g_counter = 0;
fs::path g_dir = "figures";

// ---- checksums / keys ----
uint16_t crc16(const uint8_t* p, size_t n) {  // poly 0x1021, init 0xFFFF, MSB first
    uint16_t c = 0xFFFF;
    for (size_t i = 0; i < n; i++) {
        c ^= (uint16_t)p[i] << 8;
        for (int b = 0; b < 8; b++) c = (c & 0x8000) ? (uint16_t)((c << 1) ^ 0x1021) : (uint16_t)(c << 1);
    }
    return c;
}

uint64_t crc48(const uint8_t* p, size_t n) {  // MIFARE-style CRC-48 used for the sector keys
    constexpr uint64_t kPoly = 0x42F0E1EBA9EA3693ull & 0xFFFFFFFFFFFFull;
    constexpr uint64_t kTop = 1ull << 47, kMask = 0xFFFFFFFFFFFFull;
    uint64_t c = 2ull * 2 * 3 * 1103 * 12868356821ull;
    for (size_t i = 0; i < n; i++) {
        c ^= (uint64_t)p[i] << 40;
        for (int b = 0; b < 8; b++) c = (c & kTop) ? ((c << 1) ^ kPoly) : (c << 1);
        c &= kMask;
    }
    return c;
}

std::array<uint8_t, kFigureSize> create_figure(uint16_t id, uint16_t variant) {
    std::array<uint8_t, kFigureSize> f{};
    std::random_device rd;
    for (int i = 0; i < 4; i++) f[i] = (uint8_t)rd();
    f[4] = f[0] ^ f[1] ^ f[2] ^ f[3];  // BCC
    f[5] = 0x81; f[6] = 0x01;          // ATQA
    f[7] = 0x0F;                       // SAK
    f[0x10] = (uint8_t)id; f[0x11] = (uint8_t)(id >> 8);
    f[0x1C] = (uint8_t)variant; f[0x1D] = (uint8_t)(variant >> 8);
    uint16_t c = crc16(f.data(), 0x1E);
    f[0x1E] = (uint8_t)c; f[0x1F] = (uint8_t)(c >> 8);
    for (int s = 0; s < 16; s++) {
        uint8_t* t = &f[s * 0x40 + 0x30];
        uint64_t key;
        if (s == 0) {
            key = 73ull * 2017 * 560381651ull;
            for (int i = 0; i < 6; i++) t[i] = (uint8_t)(key >> (40 - 8 * i));  // big-endian
            const uint8_t acc[4] = {0x0F, 0x0F, 0x0F, 0x69};
            std::memcpy(t + 6, acc, 4);
        } else {
            uint8_t in[5] = {f[0], f[1], f[2], f[3], (uint8_t)s};
            key = crc48(in, 5);
            for (int i = 0; i < 6; i++) t[i] = (uint8_t)(key >> (8 * i));  // little-endian
            const uint8_t acc[4] = {0x7F, 0x0F, 0x08, 0x69};
            std::memcpy(t + 6, acc, 4);
        }
    }
    return f;
}

const ItemInfo* find_item(const std::string& name) {
    for (auto& it : kItems)
        if (it.generation <= g_generation && _stricmp(it.name, name.c_str()) == 0) return &it;
    return nullptr;
}

const FigureInfo* find_figure(const std::string& name) {
    for (auto& fi : kFigures)
        if (known(fi))
        if (_stricmp(fi.name, name.c_str()) == 0) return &fi;
    return nullptr;
}

std::string file_name(const std::string& name) {
    std::string s;
    for (char c : name) s += (std::isalnum((unsigned char)c) ? c : '_');
    return s + ".sky";
}

void save(const Slot& s) {
    if (s.file.empty()) return;
    std::ofstream(s.file, std::ios::binary).write((const char*)s.data.data(), kFigureSize);
}

void queue_reply(std::initializer_list<uint8_t> bytes) {
    std::array<uint8_t, 32> r{};
    size_t i = 0;
    for (uint8_t b : bytes) r[i++] = b;
    g_replies.push_back(r);
}

int load_into_free_slot(const fs::path& file, const std::string& label);
}  // namespace

bool place(const std::string& name);

namespace {
int load_into_free_slot(const fs::path& file, const std::string& label) {
    std::ifstream in(file, std::ios::binary);
    std::array<uint8_t, kFigureSize> d{};
    if (!in.read((char*)d.data(), kFigureSize)) {
        log("portal", "%s: not a 1 KB figure file", file.string().c_str());
        return -1;
    }
    for (int i = 0; i < kSlots; i++) {
        Slot& s = g_slots[i];
        if (s.present || !s.pending.empty()) continue;  // still reporting a removal: use another slot
        s.present = true;
        s.data = d;
        s.file = file;
        s.state = 3;
        s.pending = {3, 1};  // "just added", then "present"
        log("portal", "placed %s in slot %d (%s)", label.c_str(), i, file.string().c_str());
        return i;
    }
    log("portal", "no free slot for %s", label.c_str());
    return -1;
}

int place_slot(const std::string& name);

}  // namespace

namespace {
int place_slot(const std::string& name) {
    fs::path file = g_dir / file_name(name);
    if (!fs::exists(file)) {
        const FigureInfo* fi = find_figure(name);
        const ItemInfo* item = fi ? nullptr : find_item(name);
        if (!fi && !item) {
            // Allow a raw path to an existing figure file as well.
            if (fs::exists(name)) return load_into_free_slot(name, name);
            log("portal", "unknown figure \"%s\"", name.c_str());
            return -1;
        }
        std::error_code ec;
        fs::create_directories(g_dir, ec);
        uint16_t id = fi ? fi->id : item->id, variant = fi ? fi->variant : item->variant;
        auto f = create_figure(id, variant);
        std::ofstream(file, std::ios::binary).write((const char*)f.data(), kFigureSize);
        log("portal", "created new figure %s (id %u) -> %s", fi ? fi->name : item->name, id, file.string().c_str());
    }
    return load_into_free_slot(file, name);
}
}  // namespace

bool place(const std::string& name) { return place_slot(name) >= 0; }

namespace {
// Game thread, g_roster_mu held: lift the current Skylander off (saving its progress) and put roster
// entry `next` on half a second later, so the game sees the removal first. -1: leave the portal empty.
void switch_to(int next) {
    if (next >= (int)g_roster.size()) next = g_roster.empty() ? -1 : 0;
    if (next >= 0 && next == g_roster_index && g_current_slot >= 0 && g_pending_name.empty()) return;  // already on
    if (g_current_slot >= 0) remove_slot(g_current_slot);
    g_current_slot = -1;
    g_roster_index = next;
    g_pending_name = next >= 0 ? g_roster[next] : std::string();
    g_pending_at = timebase() + kTbHz / 2;
    if (next >= 0) log("portal", "switching to %s", g_pending_name.c_str());
    else log("portal", "portal emptied");
}

int roster_find(const std::string& name) {
    for (size_t i = 0; i < g_roster.size(); i++)
        if (_stricmp(g_roster[i].c_str(), name.c_str()) == 0) return (int)i;
    return -1;
}

void write_roster() {
    std::ofstream o(g_config_path);
    o << roster_header();
    for (auto& n : g_roster) o << n << "\n";
}

void write_presets() {
    std::ofstream o(g_presets_path);
    o << "# Roster presets for the in-game menu (F2 -> Portal): a [name] line, then its Skylanders.\n";
    for (auto& p : g_presets) {
        o << "\n[" << p.name << "]\n";
        for (auto& n : p.roster) o << n << "\n";
    }
}

void load_presets() {
    g_presets.clear();
    std::ifstream in(g_presets_path);
    std::string line;
    while (std::getline(in, line)) {
        if (auto h = line.find('#'); h != std::string::npos) line.resize(h);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\r' || line.back() == '\t')) line.pop_back();
        size_t a = line.find_first_not_of(" \t");
        if (a == std::string::npos) continue;
        line = line.substr(a);
        if (line[0] == '[' && line.back() == ']') {
            g_presets.push_back({line.substr(1, line.size() - 2), {}});
        } else if (!g_presets.empty() && find_figure(line)) {
            g_presets.back().roster.push_back(find_figure(line)->name);
        }
    }
}
}  // namespace

void cycle(int direction) {
    std::lock_guard<std::mutex> lk(g_roster_mu);
    if (g_roster.size() < 2 || !g_pending_name.empty() || g_request != kNoRequest) return;  // nothing to switch to / busy
    int n = (int)g_roster.size();
    switch_to(((g_roster_index < 0 ? 0 : g_roster_index) + direction % n + n) % n);
}

std::vector<Figure> figures() {
    static std::vector<Figure> cache;
    static uint64_t at = 0;
    std::lock_guard<std::mutex> lk(g_roster_mu);
    uint64_t now = GetTickCount64();
    if (cache.empty() || now - at > 1000) {  // the menu asks every frame: look at the files once a second
        cache.clear();
        for (auto& fi : kFigures) {
            if (!known(fi)) continue;
            std::error_code ec;
            cache.push_back({fi.name, fi.group, fi.element, fs::exists(g_dir / file_name(fi.name), ec)});
        }
        at = now;
    }
    return cache;
}

std::vector<Item> items() {
    std::lock_guard<std::mutex> lk(g_roster_mu);
    std::vector<Item> out;
    for (auto& it : kItems) {
        if (it.generation > g_generation) continue;
        out.push_back({it.name, it.group, item_shown() == it.name});  // a change not yet applied shows already
    }
    return out;
}

void set_item(const std::string& name, bool on) {
    std::lock_guard<std::mutex> lk(g_roster_mu);
    const ItemInfo* it = find_item(name);
    if (!it) return;
    if (!on && item_shown() != it->name) return;  // not on the portal: nothing to take off
    g_item_request = on ? it->name : std::string();  // on: replaces the item there
    g_item_requested = true;
    log("portal", "%s %s the portal", it->name, on ? "onto" : "off");
}

std::vector<std::string> roster() {
    std::lock_guard<std::mutex> lk(g_roster_mu);
    return g_roster;
}

std::string on_portal() {
    std::lock_guard<std::mutex> lk(g_roster_mu);
    if (g_request != kNoRequest) return g_request >= 0 && g_request < (int)g_roster.size() ? g_roster[g_request] : std::string();
    if (!g_pending_name.empty()) return g_pending_name;
    return g_roster_index >= 0 && g_current_slot >= 0 && g_roster_index < (int)g_roster.size() ? g_roster[g_roster_index] : std::string();
}

bool swap_pending() {
    std::lock_guard<std::mutex> lk(g_roster_mu);
    return g_request != kNoRequest || !g_pending_name.empty();
}

namespace {
void set_roster_locked(const std::vector<std::string>& names, bool first_on) {
    // Who is on (or about to be) before the change.
    std::string cur;
    if (g_request != kNoRequest) cur = g_request >= 0 && g_request < (int)g_roster.size() ? g_roster[g_request] : "";
    else if (!g_pending_name.empty()) cur = g_pending_name;
    else if (g_roster_index >= 0 && g_current_slot >= 0 && g_roster_index < (int)g_roster.size()) cur = g_roster[g_roster_index];
    g_roster.clear();
    for (auto& n : names) {
        const FigureInfo* fi = find_figure(n);
        std::string name = fi ? fi->name : n;
        if (roster_find(name) < 0) g_roster.push_back(name);
    }
    write_roster();
    int keep = cur.empty() ? -1 : roster_find(cur);
    if (first_on && !g_roster.empty() && keep != 0) {
        g_request = 0;
    } else if (keep >= 0) {
        if (g_request != kNoRequest) g_request = keep;
        else g_roster_index = keep;  // still on (or arriving): nothing changes on the portal
    } else {
        g_request = g_roster.empty() ? -1 : 0;
    }
    log("portal", "roster: %zu Skylander(s)", g_roster.size());
}
}  // namespace

void set_roster(const std::vector<std::string>& names) {
    std::lock_guard<std::mutex> lk(g_roster_mu);
    set_roster_locked(names, false);
}

void put_on_portal(const std::string& name) {
    std::lock_guard<std::mutex> lk(g_roster_mu);
    if (int i = roster_find(name); i >= 0) g_request = i;
}

std::vector<Preset> presets() {
    std::lock_guard<std::mutex> lk(g_roster_mu);
    std::vector<Preset> out;
    for (auto& p : g_presets) out.push_back({p.name, p.roster});
    return out;
}

void save_preset(const std::string& name, const std::vector<std::string>& r) {
    std::lock_guard<std::mutex> lk(g_roster_mu);
    for (auto& p : g_presets)
        if (_stricmp(p.name.c_str(), name.c_str()) == 0) { p.roster = r; write_presets(); return; }
    g_presets.push_back({name, r});
    write_presets();
}

void delete_preset(const std::string& name) {
    std::lock_guard<std::mutex> lk(g_roster_mu);
    std::erase_if(g_presets, [&](const PresetEntry& p) { return _stricmp(p.name.c_str(), name.c_str()) == 0; });
    write_presets();
}

bool rename_preset(const std::string& from, const std::string& to) {
    std::lock_guard<std::mutex> lk(g_roster_mu);
    for (auto& p : g_presets)
        if (_stricmp(p.name.c_str(), to.c_str()) == 0 && _stricmp(from.c_str(), to.c_str()) != 0) return false;  // taken
    for (auto& p : g_presets)
        if (_stricmp(p.name.c_str(), from.c_str()) == 0) { p.name = to; write_presets(); return true; }
    return false;
}

void apply_preset(const std::string& name) {
    std::lock_guard<std::mutex> lk(g_roster_mu);
    for (auto& p : g_presets)
        if (_stricmp(p.name.c_str(), name.c_str()) == 0) {
            log("portal", "preset \"%s\"", p.name.c_str());
            set_roster_locked(p.roster, true);
            return;
        }
}

std::string current() {
    std::lock_guard<std::mutex> lk(g_roster_mu);
    if (!g_pending_name.empty()) return g_pending_name + " (arriving)";
    return g_roster_index >= 0 && g_current_slot >= 0 ? g_roster[g_roster_index] : std::string();
}

void remove_slot(int slot) {
    if (slot < 0 || slot >= kSlots || !g_slots[slot].present) return;
    Slot& s = g_slots[slot];
    save(s);
    s.present = false;
    s.state = 2;
    s.pending = {2, 0};  // "removing", then "removed"
    log("portal", "removed slot %d", slot);
}

void init(const std::string& config_path, const std::string& presets_path, const std::string& figure_dir,
          int generation) {
    g_generation = generation;
    g_dir = figure_dir;
    g_config_path = config_path;
    g_presets_path = presets_path;
    load_presets();
    if (!fs::exists(config_path)) {
        std::ofstream(config_path) << roster_header() << "Spyro\n";
    }
    std::ifstream in(config_path);
    std::string line;
    while (std::getline(in, line)) {
        if (auto h = line.find('#'); h != std::string::npos) line.resize(h);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\r' || line.back() == '\t')) line.pop_back();
        size_t a = line.find_first_not_of(" \t");
        if (a == std::string::npos) continue;
        std::string name = line.substr(a);
        if (!find_figure(name) && !fs::exists(g_dir / file_name(name)) && !fs::exists(name)) {
            log("portal", "%s: unknown Skylander \"%s\" (skipped)", config_path.c_str(), name.c_str());
            continue;
        }
        const FigureInfo* fi = find_figure(name);
        g_roster.push_back(fi ? fi->name : name);
    }
    log("portal", "roster: %zu Skylander(s); switch with the NextSkylander / PreviousSkylander keys", g_roster.size());
    if (!g_roster.empty()) {  // the first one starts on the portal
        g_roster_index = 0;
        g_current_slot = place_slot(g_roster[0]);
    }
    // WL_ITEM="Winged Boots": an item on the portal from the start (testing without a person).
    if (const char* e = std::getenv("WL_ITEM")) {
        if (const ItemInfo* it = find_item(e)) {
            g_item_request = it->name;
            g_item_requested = true;
        } else {
            log("portal", "WL_ITEM: unknown item \"%s\"", e);
        }
    }
}

bool command(const uint8_t* b, uint32_t len) {
    if (!len) return false;
    static int logged = 0;
    static uint64_t reads = 0;
    if (b[0] == 'Q' && (++reads % 64) == 1) log("portal", "%llu block reads so far", (unsigned long long)reads);
    if (b[0] != 'C' && b[0] != 'Q' && logged++ < 200)
        log("portal", "cmd '%c' len %u: %02X %02X %02X", b[0] >= 0x20 && b[0] < 0x7F ? b[0] : '?', len, b[0],
            len > 1 ? b[1] : 0, len > 2 ? b[2] : 0);
    switch (b[0]) {
    case 'A':  // activate
        if (len < 2) return false;
        if (!g_active)
            for (auto& s : g_slots)
                if (s.present) s.pending = {3, 1};
        g_active = true;
        queue_reply({'A', b[1], 0xFF, 0x77});
        return true;
    case 'C': case 'J': case 'L': case 'V':  // lights / misc: nothing to emulate
        if (b[0] == 'J') queue_reply({'J'});
        return true;
    case 'M':  // speaker
        if (len < 2) return false;
        queue_reply({'M', b[1], 0x00, 0x19});
        return true;
    case 'Q': {  // query block
        if (len < 3) return false;
        int slot = b[1] & 0x0F, block = b[2];
        std::array<uint8_t, 32> r{};
        r[0] = 'Q';
        r[2] = (uint8_t)block;
        if (g_slots[slot].present && block < 64) {
            r[1] = 0x10 | slot;
            std::memcpy(&r[3], &g_slots[slot].data[block * 16], 16);
        } else {
            r[1] = 0x01;
        }
        g_replies.push_back(r);
        return true;
    }
    case 'R':  // ready / reset
        queue_reply({'R', 0x02, 0x1B});
        return true;
    case 'S':  // status: answered by the next poll
        return true;
    case 'W': {  // write block
        if (len < 19) return false;
        int slot = b[1] & 0x0F, block = b[2];
        std::array<uint8_t, 32> r{};
        r[0] = 'W';
        r[2] = (uint8_t)block;
        if (g_slots[slot].present && block < 64) {
            r[1] = 0x10 | slot;
            std::memcpy(&g_slots[slot].data[block * 16], b + 3, 16);
            save(g_slots[slot]);
        } else {
            r[1] = 0x01;
        }
        g_replies.push_back(r);
        return true;
    }
    default:
        log("portal", "unknown command '%c' (%02X)", b[0] >= 0x20 && b[0] < 0x7F ? b[0] : '?', b[0]);
        return false;
    }
}

uint32_t poll(uint8_t out[32]) {
    std::memset(out, 0, 32);
    std::lock_guard<std::mutex> lk(g_roster_mu);
    if (g_request != kNoRequest) {  // the menu changed what should stand on the portal
        switch_to(g_request);
        g_request = kNoRequest;
    }
    if (g_item_requested) {  // the menu put an item on, swapped it or took it off
        g_item_requested = false;
        bool removed = false;
        if (g_item_slot >= 0 && g_item_request != g_item) {
            remove_slot(g_item_slot);  // saves the item's file
            g_item_slot = -1;
            g_item.clear();
            removed = true;
        }
        g_item_pending = g_item_slot >= 0 ? std::string() : g_item_request;  // already on: nothing to place
        g_item_pending_at = timebase() + (removed ? kTbHz / 2 : 0);   // a swap: the game sees the removal first
    }
    if (!g_item_pending.empty() && timebase() >= g_item_pending_at) {
        if (int slot = place_slot(g_item_pending); slot >= 0) {
            g_item_slot = slot;
            g_item = g_item_pending;
        }
        g_item_pending.clear();
    }
    if (!g_pending_name.empty() && timebase() >= g_pending_at) {  // a switch: the next one goes on now
        g_current_slot = place_slot(g_pending_name);
        g_pending_name.clear();
    }
    static uint64_t polls = 0;
    if (++polls == 1 || polls % 5000 == 0) log("portal", "%llu status polls", (unsigned long long)polls);
    if (!g_replies.empty()) {
        std::memcpy(out, g_replies.front().data(), 32);
        g_replies.pop_front();
        return 22000;
    }
    uint32_t bits = 0;
    for (int i = kSlots - 1; i >= 0; i--) {
        Slot& s = g_slots[i];
        if (!s.pending.empty()) {
            s.state = s.pending.front();
            s.pending.pop_front();
        } else {
            s.state = s.present ? 1 : 0;
        }
        bits = (bits << 2) | s.state;
    }
    out[0] = 'S';
    out[1] = (uint8_t)bits; out[2] = (uint8_t)(bits >> 8); out[3] = (uint8_t)(bits >> 16); out[4] = (uint8_t)(bits >> 24);
    out[5] = g_counter++;
    out[6] = g_active ? 1 : 0;
    return 2000;
}

}  // namespace rt::portal
