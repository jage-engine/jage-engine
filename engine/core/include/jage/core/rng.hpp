#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

#include "jage/core/hash.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::core {

// Philox4x64-10 (Salmon et al., SC11, doi 10.1145/2063384.2063405), Random123 constants.
struct RngState {
    std::uint64_t key0 = 0;      // scenario seed
    std::uint64_t key1 = 0;      // subsystem hash
    std::uint64_t entity = 0;    // entity or stream key
    std::uint64_t index = 0;     // sub-stream index of that entity
    std::uint64_t block = 0;     // Philox block (counter word 0) holding the next value
    std::uint32_t position = 0;  // 0..3: next 64-bit word inside that block
    friend bool operator==(const RngState&, const RngState&) = default;
};

[[nodiscard]] std::array<std::uint64_t, 4> philox4x64_10(const std::array<std::uint64_t, 4>& counter, const std::array<std::uint64_t, 2>& key) noexcept;

// 64 x 64 -> 128 bit multiplication without compiler extensions (MSVC has no __int128).
struct Mul128 { std::uint64_t hi, lo; };
[[nodiscard]] constexpr Mul128 mul128(std::uint64_t a, std::uint64_t b) noexcept {
    const std::uint64_t a0 = a & 0xffffffffULL, a1 = a >> 32, b0 = b & 0xffffffffULL, b1 = b >> 32;
    const std::uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    const std::uint64_t mid = (p00 >> 32) + (p01 & 0xffffffffULL) + (p10 & 0xffffffffULL);
    return {p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32), (mid << 32) | (p00 & 0xffffffffULL)};
}

// A word's top 24 bits times 2^-24: exact, in [0, 1), the same float on every compiler and library.
[[nodiscard]] constexpr float unit_f32(std::uint64_t word) noexcept { return static_cast<float>(word >> 40) * 0x1.0p-24f; }
static_assert(unit_f32(0x8f5b7c0000000000ULL) == 0x8f5b7cp-24f);
static_assert(unit_f32(~std::uint64_t{0}) < 1.0f);

class Rng {
public:
    Rng() noexcept = default;  // the stream (seed 0, subsystem hash 0, entity 0, index 0)

    [[nodiscard]] static Rng stream(std::uint64_t seed, std::uint64_t subsystem_hash, std::uint64_t entity = 0, std::uint64_t index = 0) noexcept;
    [[nodiscard]] static Rng stream(std::uint64_t seed, std::string_view subsystem, std::uint64_t entity = 0, std::uint64_t index = 0) noexcept {
        return stream(seed, fnv1a64(subsystem), entity, index);
    }
    [[nodiscard]] static Rng from_state(const RngState& state) noexcept;
    [[nodiscard]] const RngState& state() const noexcept JAGE_LIFETIMEBOUND { return s_; }

    [[nodiscard]] std::uint64_t next_u64() noexcept {
        if (!valid_) refill();
        const std::uint64_t w = buf_[s_.position];
        if (++s_.position == 4) { s_.position = 0; ++s_.block; valid_ = false; }
        return w;
    }
    [[nodiscard]] std::uint32_t next_u32() noexcept { return static_cast<std::uint32_t>(next_u64() >> 32); }

    void jump(std::uint64_t count) noexcept;

    // below(n): Lemire's multiply-shift with rejection, no modulo bias; 0 for n == 0.
    [[nodiscard]] std::uint64_t below(std::uint64_t n) noexcept;
    [[nodiscard]] std::int64_t range(std::int64_t lo, std::int64_t hi) noexcept;
    [[nodiscard]] bool chance(double p) noexcept;

    // normal() is Box-Muller over detmath, two outputs per call; uniform() is k * 2^-53.
    [[nodiscard]] double uniform() noexcept;
    [[nodiscard]] float uniform_f32() noexcept { return unit_f32(next_u64()); }  // k * 2^-24 over the top 24 bits
    [[nodiscard]] double uniform(double lo, double hi) noexcept;
    [[nodiscard]] double normal() noexcept;
    [[nodiscard]] double normal(double mean, double stddev) noexcept;
    [[nodiscard]] double exponential(double rate) noexcept;

    friend bool operator==(const Rng& a, const Rng& b) noexcept { return a.s_ == b.s_; }

private:
    void refill() noexcept;
    [[nodiscard]] double open_closed() noexcept;  // (0, 1]

    RngState s_{};
    std::array<std::uint64_t, 4> buf_{};
    bool valid_ = false;
};

// Fisher-Yates from the back, one below(i) per step: the same order on every platform.
template <typename T> void shuffle(std::span<T> items, Rng& rng) noexcept {
    for (std::size_t i = items.size(); i > 1; --i) std::swap(items[i - 1], items[static_cast<std::size_t>(rng.below(i))]);
}

}  // namespace jage::core

JAGE_FP_STRICT_END
