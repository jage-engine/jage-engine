#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace jage::assets::impostor {

inline bool get(std::span<const std::uint8_t> b, std::size_t& p, void* dst, std::size_t n) {
    if (p > b.size() || n > b.size() - p) return false;
    if (n == 0) return true;
    std::memcpy(dst, b.data() + p, n);
    p += n;
    return true;
}

}  // namespace jage::assets::impostor
