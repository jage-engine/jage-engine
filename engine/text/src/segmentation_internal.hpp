#pragma once
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

// Working memory of the Thai word breaker, shared by thai.cpp and the line breaker's scratch.
namespace jage::text::detail {

inline constexpr std::uint32_t kThaiInvalid = std::numeric_limits<std::uint32_t>::max() / 2;
struct ThaiCost {
    std::uint32_t unknown = kThaiInvalid, words = 0;
    bool operator<(const ThaiCost& o) const noexcept { return unknown != o.unknown ? unknown < o.unknown : words < o.words; }
};
struct ThaiWork {
    std::vector<std::uint8_t> encoded;
    std::vector<bool> thai, known;
    std::vector<ThaiCost> best;
    std::vector<std::uint32_t> next;
};
void thai_word_boundaries(std::span<const char32_t> code_points, std::vector<std::uint8_t>& boundaries, ThaiWork& work);

}  // namespace jage::text::detail
