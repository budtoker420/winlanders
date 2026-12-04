// SPDX-License-Identifier: GPL-2.0-or-later
// Disc access for /dev/di, served from the game's file tree instead of a raw image.
//
// The data partition is presented exactly as the game expects (byte offsets into the
// decrypted partition), and each read is mapped through the FST to a host file:
//   [0x0000, 0x0440)  boot.bin       [0x0440, 0x2440) bi2.bin
//   [0x2440, ...)     apploader.img  dol / fst at the offsets in the header
//   anything else     files/<path> by FST entry
// Files missing from game/files are extracted from the user's WBFS on first use (dtk).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "disc.h"
#include "game.h"
#include "rt.h"
#include "wiidisc.h"

namespace fs = std::filesystem;

namespace rt::disc {
namespace {

struct Region {
    uint64_t off, size;
    std::string path;  // relative to game dir ("sys/boot.bin", "files/level/x.arc")
};

std::string g_game_dir, g_wbfs, g_dtk;
bool g_image = false;  // reads served straight from the disc image (wiidisc), no extracted files needed
std::string want_id() { return game::profile().id; }

// Opens the disc image for direct reads if it is this game.
bool open_image(const std::string& image, std::string& why) {
    if (wiidisc::is_open()) return wiidisc::game_id() == want_id();
    if (image.empty()) { why = "no disc image"; return false; }
    if (!wiidisc::open(image, why)) return false;
    if (wiidisc::game_id() != want_id()) { why = "the disc image is " + wiidisc::game_id() + ", not " + want_id(); return false; }
    return true;
}
std::vector<Region> g_regions;  // sorted by offset
std::vector<uint8_t> g_fst;
uint32_t g_fst_off = 0;
std::map<std::string, std::unique_ptr<std::ifstream>> g_open;

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

std::vector<uint8_t> slurp(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), {});
}

bool extract(const std::string& rel) {
    if (g_wbfs.empty() || g_dtk.empty()) return false;
    std::error_code ec;
    fs::path dst = fs::path(g_game_dir) / rel;
    fs::create_directories(dst.parent_path(), ec);
    std::string cmd = "\"" + g_dtk + "\" -L warn vfs cp \"" + g_wbfs + ":" + rel + "\" \"" + dst.string() + "\"";
    log("disc", "extracting %s from the disc image...", rel.c_str());
    STARTUPINFOA si{sizeof si};
    PROCESS_INFORMATION pi{};
    std::vector<char> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    if (!CreateProcessA(nullptr, buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        log("disc", "could not start dtk (error %lu): %s", GetLastError(), cmd.c_str());
        return false;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (code != 0 || !fs::exists(dst)) log("disc", "dtk exited with %lu: %s", code, cmd.c_str());
    return code == 0 && fs::exists(dst);
}

std::ifstream* open_region(const Region& r) {
    auto it = g_open.find(r.path);
    if (it != g_open.end()) return it->second.get();
    std::string host = (fs::path(g_game_dir) / r.path).string();
    if (!fs::exists(host) && !extract(r.path)) {
        log("disc", "cannot provide %s", r.path.c_str());
        return nullptr;
    }
    auto f = std::make_unique<std::ifstream>(host, std::ios::binary);
    if (!*f) return nullptr;
    return (g_open[r.path] = std::move(f)).get();
}

void walk_fst() {
    const uint8_t* f = g_fst.data();
    uint32_t n = be32(f + 8);
    const char* strings = (const char*)f + n * 12;
    std::vector<std::pair<uint32_t, std::string>> dirs{{n, ""}};  // end index, path prefix
    for (uint32_t i = 1; i < n; i++) {
        while (dirs.size() > 1 && i >= dirs.back().first) dirs.pop_back();
        const uint8_t* e = f + i * 12;
        bool is_dir = e[0] != 0;
        std::string name = strings + (be32(e) & 0xFFFFFF);
        std::string path = dirs.back().second + name;
        if (is_dir) dirs.push_back({be32(e + 8), path + "/"});
        else g_regions.push_back({(uint64_t)be32(e + 4) << 2, be32(e + 8), "files/" + path});
    }
}

}  // namespace

bool setup_sys(const std::string& game_dir, const std::string& image, const std::string& dtk, std::string& error) {
    std::error_code ec;
    if (image.empty()) {
        error = "No disc image found.\n\nPut your " + std::string(game::profile().name) + " disc image (.wbfs or .iso) in the "
                "Winlanders folder, next to winlanders.exe, then start Winlanders again.";
        return false;
    }
    std::string why;
    if (open_image(image, why)) {  // write the system files from the image itself
        log("disc", "first run: reading the system files from %s", image.c_str());
        std::vector<uint8_t> boot(0x440);
        if (!wiidisc::read(0, boot.size(), boot.data())) { error = "Could not read the disc image:\n" + image; return false; }
        uint8_t app[0x20], dolh[0x100];
        wiidisc::read(0x2440, sizeof app, app);
        uint64_t dol = (uint64_t)be32(&boot[0x420]) << 2;
        wiidisc::read(dol, sizeof dolh, dolh);
        uint64_t dol_size = 0x100;
        for (int i = 0; i < 18; i++)  // sections: file offsets at 0x00, sizes at 0x90
            dol_size = std::max<uint64_t>(dol_size, (uint64_t)be32(dolh + i * 4) + be32(dolh + 0x90 + i * 4));
        struct F { const char* name; uint64_t off, size; } files[] = {
            {"sys/boot.bin", 0, 0x440},
            {"sys/bi2.bin", 0x440, 0x2000},
            {"sys/apploader.img", 0x2440, 0x20ull + be32(app + 0x14) + be32(app + 0x18)},
            {"sys/main.dol", dol, dol_size},
            {"sys/fst.bin", (uint64_t)be32(&boot[0x424]) << 2, (uint64_t)be32(&boot[0x428]) << 2},
        };
        fs::create_directories(fs::path(game_dir) / "sys", ec);
        for (const F& f : files) {
            fs::path dst = fs::path(game_dir) / f.name;
            if (fs::exists(dst)) continue;
            std::vector<uint8_t> data((size_t)f.size);
            std::ofstream out(dst, std::ios::binary);
            if (!wiidisc::read(f.off, f.size, data.data()) || !out.write((const char*)data.data(), (std::streamsize)data.size())) {
                error = "Could not write " + dst.string();
                return false;
            }
        }
        return true;
    }
    if (dtk.empty() || !fs::exists(dtk)) {
        error = "Could not read the disc image:\n" + image + "\n(" + why +
                ")\n\nWinlanders needs " + game::profile().name + " for Wii, " + game::profile().release + ", as a .wbfs or .iso image.";
        return false;
    }
    g_game_dir = game_dir;
    g_wbfs = fs::absolute(image, ec).make_preferred().string();
    g_dtk = fs::absolute(dtk, ec).make_preferred().string();
    log("disc", "first run: reading the system files from %s", image.c_str());
    for (const char* f : {"sys/boot.bin", "sys/bi2.bin", "sys/apploader.img", "sys/fst.bin", "sys/main.dol"}) {
        if (fs::exists(fs::path(game_dir) / f)) continue;
        if (!extract(f)) {
            error = "Could not read " + std::string(f) + " from the disc image:\n" + image +
                    "\n\nCheck that it is a working " + game::profile().name + " Wii disc image. See winlanders.log for details.";
            return false;
        }
    }
    return true;
}

bool init(const std::string& game_dir, const std::string& wbfs, const std::string& dtk) {
    g_game_dir = game_dir;
    std::error_code ec;
    g_wbfs = wbfs.empty() ? "" : fs::absolute(wbfs, ec).make_preferred().string();
    g_dtk = dtk.empty() ? "" : fs::absolute(dtk, ec).make_preferred().string();  // CreateProcess wants a real path
    auto boot = slurp(game_dir + "/sys/boot.bin");
    g_fst = slurp(game_dir + "/sys/fst.bin");
    if (boot.size() < 0x440 || g_fst.size() < 12) return false;
    uint64_t dol = (uint64_t)be32(&boot[0x420]) << 2;
    g_fst_off = be32(&boot[0x424]);
    uint64_t fst = (uint64_t)g_fst_off << 2;
    uint64_t dol_size = fs::file_size(game_dir + "/sys/main.dol");
    g_regions = {{0, 0x440, "sys/boot.bin"},
                 {0x440, 0x2000, "sys/bi2.bin"},
                 {0x2440, fs::exists(game_dir + "/sys/apploader.img") ? fs::file_size(game_dir + "/sys/apploader.img") : 0,
                  "sys/apploader.img"},
                 {dol, dol_size, "sys/main.dol"},
                 {fst, g_fst.size(), "sys/fst.bin"}};
    walk_fst();
    std::sort(g_regions.begin(), g_regions.end(), [](auto& a, auto& b) { return a.off < b.off; });
    std::string why;
    static const bool force_files = std::getenv("WL_DISC_FILES") != nullptr;  // testing: the old extracted-files path
    g_image = !force_files && open_image(g_wbfs, why);
    if (g_image)
        log("disc", "%zu FST entries; all reads come straight from the disc image", g_regions.size());
    else
        log("disc", "%zu regions (FST %zu bytes); extracted files%s%s", g_regions.size(), g_fst.size(),
            wbfs.empty() ? "" : ", disc image not used: ", wbfs.empty() ? "" : why.c_str());
    return true;
}

// --disc-verify: every file already extracted under game/ must match the image byte for byte.
int verify_image() {
    std::string why;
    if (!open_image(g_wbfs, why)) { log("disc", "verify: %s", why.c_str()); return 1; }
    uint64_t files = 0, bytes = 0, bad = 0;
    std::vector<uint8_t> a, b;
    for (const Region& r : g_regions) {
        fs::path host = fs::path(g_game_dir) / r.path;
        std::error_code ec;
        if (!fs::exists(host, ec)) continue;
        a = slurp(host.string());
        if (a.size() != r.size) { log("disc", "verify: %s has %zu bytes, FST says %llu", r.path.c_str(), a.size(), (unsigned long long)r.size); bad++; continue; }
        b.resize(a.size());
        wiidisc::read(r.off, b.size(), b.data());
        if (a != b) { log("disc", "verify: %s DIFFERS", r.path.c_str()); bad++; }
        files++;
        bytes += a.size();
    }
    log("disc", "verify: %llu files (%.1f MB) compared, %llu mismatches", (unsigned long long)files, bytes / 1048576.0, (unsigned long long)bad);
    return bad ? 1 : 0;
}

const std::vector<uint8_t>& fst() { return g_fst; }

bool read(uint64_t off, uint32_t len, uint8_t* dst) {
    if (g_image) {  // straight from the image; slow reads (a stall for the game) are logged
        uint64_t t0 = qpc();
        bool ok = wiidisc::read(off, len, dst);
        static uint64_t reads = 0, bytes = 0;
        static double worst = 0;
        double ms = qpc_ms(qpc() - t0);
        reads++; bytes += len; worst = std::max(worst, ms);
        if (ms > 50) log("disc", "slow read: %u bytes at %llX took %.0f ms", len, (unsigned long long)off, ms);
        if (reads % 2000 == 0) log("disc", "%llu reads, %.1f MB, slowest %.1f ms", (unsigned long long)reads, bytes / 1048576.0, worst);
        return ok;
    }
    std::memset(dst, 0, len);
    bool ok = true;
    while (len) {
        auto it = std::upper_bound(g_regions.begin(), g_regions.end(), off,
                                   [](uint64_t v, const Region& r) { return v < r.off; });
        if (it == g_regions.begin()) return false;
        const Region& r = *--it;
        if (off >= r.off + r.size) {  // gap between files: zeros
            auto next = it + 1;
            uint64_t skip = next == g_regions.end() ? len : std::min<uint64_t>(len, next->off - off);
            off += skip; dst += skip; len -= (uint32_t)skip;
            continue;
        }
        uint32_t n = (uint32_t)std::min<uint64_t>(len, r.off + r.size - off);
        if (auto* f = open_region(r)) {
            f->clear();
            f->seekg((std::streamoff)(off - r.off));
            f->read((char*)dst, n);
        } else {
            ok = false;
        }
        off += n; dst += n; len -= n;
    }
    return ok;
}

}  // namespace rt::disc
