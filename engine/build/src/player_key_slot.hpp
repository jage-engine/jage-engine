#pragma once
#include <cstdint>

// The bytes of a player's key slot, as keys.cpp compiles them in and player_key.cpp finds them in the file.
namespace jage::build::detail {

struct PlayerKeySlot {
    char mark[16];
    std::uint8_t key[32];
};
inline constexpr PlayerKeySlot kUnfilledSlot{{'J', 'A', 'G', 'E', ' ', 'r', 'e', 'l', 'e', 'a', 's', 'e', ' ', 'k', 'e', 'y'}, {}};
inline constexpr std::uint32_t kPlayerKeyNote = 2;  // the type of its ELF note

}  // namespace jage::build::detail
