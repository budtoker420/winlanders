// SPDX-License-Identifier: GPL-2.0-or-later
// The Wii common key, which decrypts disc images. Winlanders does not ship it: the player provides it once,
// from their own console (a BootMii keys.bin or otp.bin dump, or a 16-byte key file), and it is kept in
// keys\common-key.bin. Only a SHA-256 of the key is in the source, to recognise it inside any dump file.
#pragma once
#include <cstdint>
#include <string>

namespace rt::keys {

// Loads the common key (keys\common-key.bin, or a keys.bin / otp.bin next to winlanders.exe). If there is
// none, asks the player to pick their dump file and saves the key from it. False (with `error`) if no key.
bool common_key(uint8_t out[16], std::string& error);

}  // namespace rt::keys
