// The marks that let a stage visit the slots of the instance store that changed, and no other.
// source: own, manual 15 "What a standing scene costs"
#pragma once
#include <algorithm>
#include <bit>
#include <cstdint>
#include <vector>

namespace jage::renderer {

// A bit per slot (manual 15, "What a standing scene costs").
struct SlotMarks {
    std::vector<std::uint64_t> words;
    void set(std::uint32_t slot) {
        if (words.size() <= slot / 64) words.resize(slot / 64 + 1, 0);
        words[slot / 64] |= 1ull << (slot % 64);
    }
    void clear(std::uint32_t slot) noexcept { if (slot / 64 < words.size()) words[slot / 64] &= ~(1ull << (slot % 64)); }
    void put(std::uint32_t slot, bool on) { if (on) set(slot); else clear(slot); }
    [[nodiscard]] bool has(std::uint32_t slot) const noexcept { return slot / 64 < words.size() && ((words[slot / 64] >> (slot % 64)) & 1ull) != 0; }
    void fill(std::uint32_t slots) { words.assign((slots + 63) / 64, ~0ull); if (slots % 64 != 0) words.back() = (1ull << (slots % 64)) - 1; }
    void none() noexcept { std::fill(words.begin(), words.end(), 0ull); }
    // in slot order; a bit `fn` sets in a word already read waits for the next walk
    template <class Fn>
    void each(Fn&& fn) const {
        for (std::size_t w = 0; w < words.size(); ++w)
            for (std::uint64_t bits = words[w]; bits != 0; bits &= bits - 1) fn(static_cast<std::uint32_t>(w * 64 + static_cast<std::size_t>(std::countr_zero(bits))));
    }
};

}  // namespace jage::renderer
