// SPDX-License-Identifier: GPL-2.0-or-later
#include "keys.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#include <commdlg.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <vector>

#include "rt.h"

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "comdlg32.lib")

namespace rt::keys {
namespace {

namespace fs = std::filesystem;

// SHA-256 of the Wii common key (not the key itself).
constexpr uint8_t kKeySha256[32] = {0xde, 0x38, 0xae, 0xab, 0x4f, 0xe0, 0xc3, 0x6d, 0x82, 0x8a, 0x47, 0xe6, 0xfd, 0x31, 0x51, 0x00,
                                    0xe7, 0xce, 0x23, 0x4d, 0x3b, 0x00, 0xaa, 0x25, 0xe6, 0xad, 0x6f, 0x5f, 0xf2, 0x82, 0x4a, 0xf8};
constexpr const char* kKeyFile = "keys/common-key.bin";

bool sha256(const uint8_t* data, ULONG len, uint8_t out[32]) {
    static BCRYPT_ALG_HANDLE alg = [] {
        BCRYPT_ALG_HANDLE a = nullptr;
        BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
        return a;
    }();
    return alg && BCryptHash(alg, nullptr, 0, (PUCHAR)data, len, out, 32) == 0;
}

bool is_key(const uint8_t* p) {
    uint8_t h[32];
    return sha256(p, 16, h) && std::memcmp(h, kKeySha256, 32) == 0;
}

// The key inside a file: a 16-byte key file, a BootMii keys.bin (key at 0x114), an otp.bin (key at 0x14),
// or anywhere in any other dump of up to 4 MB.
bool find_in(const fs::path& path, uint8_t out[16]) {
    std::error_code ec;
    auto size = fs::file_size(path, ec);
    if (ec || size < 16 || size > (4u << 20)) return false;
    std::ifstream f(path, std::ios::binary);
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), {});
    for (size_t off : {size_t(0), size_t(0x114), size_t(0x14)})
        if (off + 16 <= d.size() && is_key(&d[off])) { std::memcpy(out, &d[off], 16); return true; }
    for (size_t off = 0; off + 16 <= d.size(); off++)
        if (is_key(&d[off])) { std::memcpy(out, &d[off], 16); return true; }
    return false;
}

void save(const uint8_t key[16]) {
    std::error_code ec;
    fs::create_directories(fs::path(kKeyFile).parent_path(), ec);
    std::ofstream(kKeyFile, std::ios::binary).write((const char*)key, 16);
    log("keys", "common key saved to %s", kKeyFile);
}

bool ask(uint8_t out[16]) {
    MessageBoxA(nullptr,
                "Winlanders needs the Wii common key to read your disc image, and it does not include it.\n\n"
                "Dump it from your own Wii with BootMii (keys.bin or otp.bin on the SD card). Choose that file next; "
                "Winlanders keeps the key in keys\\common-key.bin and does not ask again.",
                "Winlanders", MB_ICONINFORMATION | MB_OK);
    for (;;) {
        wchar_t file[MAX_PATH] = L"";
        OPENFILENAMEW ofn{sizeof ofn};
        ofn.lpstrFilter = L"Key dumps (keys.bin, otp.bin, *.bin)\0*.bin\0All files\0*.*\0";
        ofn.lpstrFile = file;
        ofn.nMaxFile = MAX_PATH;
        ofn.lpstrTitle = L"Winlanders: choose your keys.bin or otp.bin";
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (!GetOpenFileNameW(&ofn)) return false;
        if (find_in(file, out)) {
            save(out);
            return true;
        }
        if (MessageBoxA(nullptr, "That file does not contain the Wii common key. Choose another file?", "Winlanders",
                        MB_ICONWARNING | MB_RETRYCANCEL) != IDRETRY)
            return false;
    }
}

}  // namespace

bool common_key(uint8_t out[16], std::string& error) {
    static std::mutex mu;
    static bool have = false;
    static uint8_t key[16];
    std::lock_guard lock(mu);
    if (!have) {
        std::error_code ec;
        if (find_in(kKeyFile, key)) have = true;
        for (const char* f : {"keys/keys.bin", "keys/otp.bin", "keys.bin", "otp.bin"})
            if (!have && fs::exists(f, ec) && find_in(f, key)) {
                save(key);
                have = true;
            }
        if (!have) have = ask(key);
    }
    if (!have) {
        error = "No Wii common key: Winlanders cannot read the disc image without it.\n\nPut your console's BootMii "
                "keys.bin (or otp.bin) next to winlanders.exe and start it again.";
        return false;
    }
    std::memcpy(out, key, 16);
    return true;
}

}  // namespace rt::keys
