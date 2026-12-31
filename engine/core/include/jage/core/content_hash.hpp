#pragma once
#include <compare>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "jage/core/sha256.hpp"

namespace jage::core {

struct ContentHash {
    std::uint64_t high = 0;
    std::uint64_t low = 0;
    [[nodiscard]] constexpr bool valid() const noexcept { return high != 0 || low != 0; }
    [[nodiscard]] constexpr auto operator<=>(const ContentHash&) const noexcept = default;

    [[nodiscard]] static constexpr ContentHash from_sha256(const Sha256& digest) noexcept {
        ContentHash out;
        for (std::size_t i = 0; i < 8; ++i) {
            out.high = (out.high << 8) | digest.bytes[i];
            out.low = (out.low << 8) | digest.bytes[i + 8];
        }
        return out;
    }
};

[[nodiscard]] inline ContentHash content_hash(std::span<const std::uint8_t> data) noexcept {
    return ContentHash::from_sha256(sha256(data));
}

[[nodiscard]] inline ContentHash content_hash(std::string_view text) noexcept {
    return ContentHash::from_sha256(sha256(text));
}

}  // namespace jage::core
