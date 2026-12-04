// SPDX-License-Identifier: GPL-2.0-or-later
// Wii disc image reader (see wiidisc.h).
//
// Containers: plain .iso, and WBFS (a disc stored in "WBFS sectors": a table maps each sector-sized
// block of the disc to its place in the file; unused blocks are not stored and read as zeros).
// Wii discs keep each partition's data in 0x8000-byte clusters: a 0x400-byte hash block, then
// 0x7C00 bytes of data, AES-128-CBC encrypted with the partition's title key. The IV of a cluster's
// data is bytes 0x3D0-0x3DF of its (encrypted) hash block. The title key, stored in the partition's
// ticket, is itself encrypted with the console's common key (IV = title ID followed by zeros), which the
// player provides from their own console (keys.cpp).
// Decryption uses Windows CNG (bcrypt). Hash blocks are not verified.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <string>
#include <list>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "keys.h"
#include "rt.h"
#include "wiidisc.h"

#pragma comment(lib, "bcrypt.lib")

namespace rt::wiidisc {
namespace {

constexpr uint64_t kCluster = 0x8000, kHash = 0x400, kData = 0x7C00;
constexpr size_t kCacheClusters = 256;  // ~8 MB of decrypted data

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }

std::mutex g_mu;
HANDLE g_file = INVALID_HANDLE_VALUE;
bool g_wbfs = false;
uint32_t g_wbfs_shift = 0;          // log2 of the WBFS sector size
std::vector<uint16_t> g_wlba;       // WBFS: disc block -> file block (0: not stored)
uint64_t g_part_data = 0;           // disc offset of the data partition's first cluster
uint64_t g_part_size = 0;           // data partition size (bytes of clusters)
uint8_t g_title_key[16] = {};
std::string g_game_id;
BCRYPT_ALG_HANDLE g_aes = nullptr;
BCRYPT_KEY_HANDLE g_key = nullptr;

// Decrypted clusters, least recently used last.
std::list<std::pair<uint64_t, std::vector<uint8_t>>> g_lru;
std::unordered_map<uint64_t, decltype(g_lru)::iterator> g_cache;

bool file_read(uint64_t off, void* dst, uint32_t len) {
    OVERLAPPED ov{};
    ov.Offset = (DWORD)off;
    ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    return ReadFile(g_file, dst, len, &got, &ov) && got == len;
}

// Raw (still encrypted) disc bytes.
bool disc_read(uint64_t off, uint8_t* dst, uint64_t len) {
    if (!g_wbfs) return file_read(off, dst, (uint32_t)len);
    const uint64_t bs = 1ull << g_wbfs_shift;
    while (len) {
        uint64_t blk = off >> g_wbfs_shift, in = off & (bs - 1);
        uint64_t n = std::min(len, bs - in);
        uint16_t phys = blk < g_wlba.size() ? g_wlba[blk] : 0;
        if (!phys) std::memset(dst, 0, (size_t)n);
        else if (!file_read(((uint64_t)phys << g_wbfs_shift) + in, dst, (uint32_t)n)) return false;
        off += n; dst += n; len -= n;
    }
    return true;
}

bool aes_cbc_decrypt(const uint8_t* key, const uint8_t iv_in[16], const uint8_t* src, uint8_t* dst, ULONG len) {
    BCRYPT_KEY_HANDLE k = nullptr;
    if (key) {
        if (BCryptGenerateSymmetricKey(g_aes, &k, nullptr, 0, (PUCHAR)key, 16, 0) != 0) return false;
    }
    uint8_t iv[16];
    std::memcpy(iv, iv_in, 16);
    ULONG out = 0;
    NTSTATUS st = BCryptDecrypt(key ? k : g_key, (PUCHAR)src, len, nullptr, iv, 16, dst, len, &out, 0);
    if (k) BCryptDestroyKey(k);
    return st == 0 && out == len;
}

// Decrypted data (0x7C00 bytes) of data-partition cluster `c`, cached.
const uint8_t* cluster(uint64_t c) {
    auto it = g_cache.find(c);
    if (it != g_cache.end()) {
        g_lru.splice(g_lru.begin(), g_lru, it->second);
        return it->second->second.data();
    }
    std::vector<uint8_t> raw(kCluster), data(kData);
    if (!disc_read(g_part_data + c * kCluster, raw.data(), kCluster)) return nullptr;
    if (!aes_cbc_decrypt(nullptr, &raw[0x3D0], &raw[kHash], data.data(), (ULONG)kData)) return nullptr;
    if (g_lru.size() >= kCacheClusters) {
        g_cache.erase(g_lru.back().first);
        g_lru.pop_back();
    }
    g_lru.emplace_front(c, std::move(data));
    g_cache[c] = g_lru.begin();
    return g_lru.front().second.data();
}

}  // namespace

bool open(const std::string& path, std::string& error) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_file = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (g_file == INVALID_HANDLE_VALUE) { error = "cannot open " + path; return false; }
    auto fail = [&](const char* why) {
        error = why;
        CloseHandle(g_file);
        g_file = INVALID_HANDLE_VALUE;
        return false;
    };
    uint8_t h[0x100];
    if (!file_read(0, h, sizeof h)) return fail("cannot read the disc image");
    if (std::memcmp(h, "WBFS", 4) == 0) {
        uint32_t hd_shift = h[8], wbfs_shift = h[9];
        if (hd_shift < 9 || hd_shift > 16 || wbfs_shift < 15 || wbfs_shift > 30) return fail("unsupported WBFS layout");
        g_wbfs = true;
        g_wbfs_shift = wbfs_shift;
        uint64_t n_blocks = (143432ull * 2 * kCluster) >> wbfs_shift;  // dual-layer disc in WBFS blocks
        std::vector<uint8_t> info(0x100 + n_blocks * 2);
        if (!file_read(1ull << hd_shift, info.data(), (uint32_t)info.size())) return fail("cannot read the WBFS disc table");
        g_wlba.resize(n_blocks);
        for (uint64_t i = 0; i < n_blocks; i++) g_wlba[i] = be16(&info[0x100 + i * 2]);
    }
    uint8_t disc[0x20];
    if (!disc_read(0, disc, sizeof disc)) return fail("cannot read the disc header");
    if (be32(disc + 0x18) != 0x5D1C9EA3) return fail("not a Wii disc image");
    g_game_id.assign((const char*)disc, 6);
    // Partition table: 4 groups of (count, table offset >> 2); entries (offset >> 2, type).
    uint8_t groups[32];
    if (!disc_read(0x40000, groups, sizeof groups)) return fail("cannot read the partition table");
    uint64_t part = 0;
    for (int g = 0; g < 4 && !part; g++) {
        uint32_t count = be32(groups + g * 8);
        uint64_t table = (uint64_t)be32(groups + g * 8 + 4) << 2;
        for (uint32_t e = 0; e < count && e < 16 && !part; e++) {
            uint8_t ent[8];
            if (!disc_read(table + e * 8, ent, 8)) break;
            if (be32(ent + 4) == 0) part = (uint64_t)be32(ent) << 2;  // type 0: game data
        }
    }
    if (!part) return fail("no game data partition on the disc");
    uint8_t ph[0x2C0];
    if (!disc_read(part, ph, sizeof ph)) return fail("cannot read the partition header");
    if (ph[0x1F1] != 0) return fail("unsupported disc (Korean common key)");
    if (BCryptOpenAlgorithmProvider(&g_aes, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0 ||
        BCryptSetProperty(g_aes, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_CBC, sizeof(BCRYPT_CHAIN_MODE_CBC), 0) != 0)
        return fail("AES is not available");
    uint8_t iv[16] = {};
    std::memcpy(iv, ph + 0x1DC, 8);  // title ID
    uint8_t common[16];  // the player's own (keys.cpp): Winlanders does not ship it
    {
        std::string why;
        if (!keys::common_key(common, why)) return fail(why.c_str());
    }
    if (!aes_cbc_decrypt(common, iv, ph + 0x1BF, g_title_key, 16)) return fail("cannot decrypt the title key");
    if (BCryptGenerateSymmetricKey(g_aes, &g_key, nullptr, 0, g_title_key, 16, 0) != 0) return fail("cannot set up decryption");
    g_part_data = part + ((uint64_t)be32(ph + 0x2B8) << 2);
    g_part_size = (uint64_t)be32(ph + 0x2BC) << 2;
    log("disc", "reading the disc image directly: %s (%s, game %s)", path.c_str(), g_wbfs ? "WBFS" : "ISO", g_game_id.c_str());
    return true;
}

bool is_open() { return g_file != INVALID_HANDLE_VALUE; }
std::string game_id() { return g_game_id; }

std::string peek_game_id(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    uint8_t h[0x100] = {};
    if (!f.read((char*)h, sizeof h)) return {};
    uint64_t at = 0;  // where the disc header starts in the file
    if (std::memcmp(h, "WBFS", 4) == 0) {
        if (h[8] < 9 || h[8] > 16) return {};
        at = 1ull << h[8];  // first disc slot: a copy of the disc header, then the block table
    }
    uint8_t d[0x20] = {};
    f.seekg((std::streamoff)at);
    if (!f.read((char*)d, sizeof d) || be32(d + 0x18) != 0x5D1C9EA3) return {};
    return std::string((const char*)d, 6);
}

bool read(uint64_t off, uint64_t len, uint8_t* dst) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_file == INVALID_HANDLE_VALUE) return false;
    while (len) {
        uint64_t c = off / kData, in = off % kData;
        uint64_t n = std::min(len, kData - in);
        if (c * kCluster >= g_part_size) {  // past the end of the partition: zeros
            std::memset(dst, 0, (size_t)len);
            return true;
        }
        const uint8_t* d = cluster(c);
        if (!d) return false;
        std::memcpy(dst, d + in, (size_t)n);
        off += n; dst += n; len -= n;
    }
    return true;
}

}  // namespace rt::wiidisc
