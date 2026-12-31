#include "jage/core/hash.hpp"

#include <bit>
#include <cstring>

static_assert(std::endian::native == std::endian::little, "xxh64 reads words in little-endian order: every JAGE target is little-endian");

namespace jage::core {
namespace {

constexpr std::uint64_t kP1 = 0x9E3779B185EBCA87ULL;
constexpr std::uint64_t kP2 = 0xC2B2AE3D27D4EB4FULL;
constexpr std::uint64_t kP3 = 0x165667B19E3779F9ULL;
constexpr std::uint64_t kP4 = 0x85EBCA77C2B2AE63ULL;
constexpr std::uint64_t kP5 = 0x27D4EB2F165667C5ULL;

std::uint64_t load64(const std::uint8_t* p) noexcept { std::uint64_t v; std::memcpy(&v, p, 8); return v; }
std::uint32_t load32(const std::uint8_t* p) noexcept { std::uint32_t v; std::memcpy(&v, p, 4); return v; }
std::uint64_t round(std::uint64_t acc, std::uint64_t input) noexcept { return std::rotl(acc + input * kP2, 31) * kP1; }
std::uint64_t merge(std::uint64_t acc, std::uint64_t lane) noexcept { return (acc ^ round(0, lane)) * kP1 + kP4; }

}  // namespace

std::uint64_t xxh64(const void* data, std::size_t size, std::uint64_t seed) noexcept {
    const auto* p = static_cast<const std::uint8_t*>(data);
    const std::uint8_t* const end = p + size;
    std::uint64_t h;
    if (size >= 32) {
        std::uint64_t v1 = seed + kP1 + kP2, v2 = seed + kP2, v3 = seed, v4 = seed - kP1;
        const std::uint8_t* const limit = end - 32;
        do {
            v1 = round(v1, load64(p));
            v2 = round(v2, load64(p + 8));
            v3 = round(v3, load64(p + 16));
            v4 = round(v4, load64(p + 24));
            p += 32;
        } while (p <= limit);
        h = std::rotl(v1, 1) + std::rotl(v2, 7) + std::rotl(v3, 12) + std::rotl(v4, 18);
        h = merge(h, v1);
        h = merge(h, v2);
        h = merge(h, v3);
        h = merge(h, v4);
    } else {
        h = seed + kP5;
    }
    h += static_cast<std::uint64_t>(size);
    // tail by remaining count: p + 8 on an empty input (null data) would be undefined
    std::size_t rem = static_cast<std::size_t>(end - p);
    for (; rem >= 8; p += 8, rem -= 8) h = std::rotl(h ^ round(0, load64(p)), 27) * kP1 + kP4;
    if (rem >= 4) { h = std::rotl(h ^ (static_cast<std::uint64_t>(load32(p)) * kP1), 23) * kP2 + kP3; p += 4; rem -= 4; }
    for (; rem > 0; ++p, --rem) h = std::rotl(h ^ (static_cast<std::uint64_t>(*p) * kP5), 11) * kP1;
    h ^= h >> 33;
    h *= kP2;
    h ^= h >> 29;
    h *= kP3;
    h ^= h >> 32;
    return h;
}

}  // namespace jage::core
