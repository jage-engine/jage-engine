#pragma once
// A stand-in player with the slot for a game's own release key (manual 28, "A game's own release key"): an ELF file on every host.
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

namespace player_key_fixture {

// `slots` notes of owner JAGE and type 2 in one note segment, then `padding` bytes
inline std::vector<std::uint8_t> elf_player(std::size_t slots = 1, std::size_t padding = 0) {
    std::vector<std::uint8_t> f(120);
    const auto put = [&f](std::size_t at, auto value) {
        if (f.size() < at + sizeof value) f.resize(at + sizeof value);
        std::memcpy(f.data() + at, &value, sizeof value);
    };
    std::memcpy(f.data(), "\x7F" "ELF\x02\x01", 6);
    put(32, std::uint64_t{64});
    put(54, std::uint16_t{56});
    put(56, std::uint16_t{1});
    put(64, std::uint32_t{4});
    put(72, std::uint64_t{120});
    put(96, static_cast<std::uint64_t>(slots * 68));
    put(112, std::uint64_t{4});
    constexpr std::string_view kMark = "JAGE release key";
    for (std::size_t i = 0; i < slots; ++i) {
        const std::size_t at = 120 + i * 68;
        put(at, std::uint32_t{5});
        put(at + 4, std::uint32_t{48});
        put(at + 8, std::uint32_t{2});
        f.resize(at + 68);
        std::memcpy(f.data() + at + 12, "JAGE", 4);
        std::memcpy(f.data() + at + 20, kMark.data(), kMark.size());
    }
    f.insert(f.end(), padding, std::uint8_t{0x5a});
    return f;
}

}  // namespace player_key_fixture
