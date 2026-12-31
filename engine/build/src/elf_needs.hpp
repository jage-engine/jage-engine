#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace jage::build::detail {

// What a 64-bit little-endian ELF image asks of the system's C and C++ runtime (manual 28, "Linux clients").
struct ElfNeeds {
    std::vector<std::string> libraries;  // DT_NEEDED, in file order
    std::uint32_t glibc = 0;             // the highest GLIBC_<major>.<minor> a symbol asks for, major * 1000 + minor; 0 without one
};
// False when the bytes are no such image.
[[nodiscard]] bool read_elf_needs(std::span<const std::uint8_t> bytes, ElfNeeds& out);

// The C library of Steam Runtime 3 "sniper", which the Steam Deck and Steam on Linux give a game: what a client has to run on.
inline constexpr std::uint32_t kSteamRuntimeGlibc = 2031;
[[nodiscard]] std::string glibc_text(std::uint32_t version);  // "2.31"

}  // namespace jage::build::detail
