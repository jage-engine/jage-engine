#include "jage/core/rng.hpp"

#include <cmath>

#include "jage/core/detmath.hpp"

// No fused multiply-adds, as in detmath.cpp
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::core {
namespace {

constexpr std::uint64_t kM0 = 0xD2E7470EE14C6C93ULL, kM1 = 0xCA5A826395121157ULL;
constexpr std::uint64_t kW0 = 0x9E3779B97F4A7C15ULL, kW1 = 0xBB67AE8584CAA73BULL;
constexpr double kTwoPi = 6.283185307179586476925286766559;
constexpr double kTwoM53 = 1.0 / 9007199254740992.0;  // 2^-53, exact

}  // namespace

std::array<std::uint64_t, 4> philox4x64_10(const std::array<std::uint64_t, 4>& counter, const std::array<std::uint64_t, 2>& key) noexcept {
    std::array<std::uint64_t, 4> c = counter;
    std::uint64_t k0 = key[0], k1 = key[1];
    for (int round = 0; round < 10; ++round) {
        const Mul128 p0 = mul128(kM0, c[0]), p1 = mul128(kM1, c[2]);
        c = {p1.hi ^ c[1] ^ k0, p1.lo, p0.hi ^ c[3] ^ k1, p0.lo};
        k0 += kW0;
        k1 += kW1;
    }
    return c;
}

Rng Rng::stream(std::uint64_t seed, std::uint64_t subsystem_hash, std::uint64_t entity, std::uint64_t index) noexcept {
    Rng r;
    r.s_ = RngState{seed, subsystem_hash, entity, index, 0, 0};
    return r;
}

Rng Rng::from_state(const RngState& state) noexcept {
    Rng r;
    r.s_ = state;
    r.s_.position &= 3U;
    return r;
}

void Rng::refill() noexcept {
    buf_ = philox4x64_10({s_.block, s_.entity, s_.index, 0}, {s_.key0, s_.key1});
    valid_ = true;
}

void Rng::jump(std::uint64_t count) noexcept {
    const std::uint64_t pos = static_cast<std::uint64_t>(s_.position) + (count & 3U);
    s_.block += (count >> 2) + (pos >> 2);
    s_.position = static_cast<std::uint32_t>(pos & 3U);
    valid_ = false;
}

std::uint64_t Rng::below(std::uint64_t n) noexcept {
    if (n == 0) return 0;
    Mul128 m = mul128(next_u64(), n);
    if (m.lo < n) {
        const std::uint64_t threshold = (0 - n) % n;
        while (m.lo < threshold) m = mul128(next_u64(), n);
    }
    return m.hi;
}

std::int64_t Rng::range(std::int64_t lo, std::int64_t hi) noexcept {
    if (hi < lo) return lo;
    const std::uint64_t span = static_cast<std::uint64_t>(hi) - static_cast<std::uint64_t>(lo) + 1U;  // 0: the full 64-bit range
    const std::uint64_t offset = span == 0 ? next_u64() : below(span);
    return static_cast<std::int64_t>(static_cast<std::uint64_t>(lo) + offset);
}

double Rng::uniform() noexcept { return static_cast<double>(next_u64() >> 11) * kTwoM53; }

double Rng::open_closed() noexcept { return static_cast<double>((next_u64() >> 11) + 1U) * kTwoM53; }

bool Rng::chance(double p) noexcept { return uniform() < p; }

double Rng::uniform(double lo, double hi) noexcept { return lo + (hi - lo) * uniform(); }

double Rng::normal() noexcept {
    const double u1 = open_closed();
    const double u2 = uniform();
    return std::sqrt(-2.0 * detmath::log(u1)) * detmath::cos(kTwoPi * u2);
}

double Rng::normal(double mean, double stddev) noexcept { return mean + stddev * normal(); }

double Rng::exponential(double rate) noexcept {
    if (!(rate > 0.0)) return 0.0;
    return -detmath::log(open_closed()) / rate;
}

}  // namespace jage::core
