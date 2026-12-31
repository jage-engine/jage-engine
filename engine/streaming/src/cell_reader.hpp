#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>

namespace jage::streaming::detail {

struct CellReader {
    std::span<const std::uint8_t> b;
    std::size_t at = 0;
    bool ok = true;
    bool take(void* p, std::size_t n) {
        if (!ok || at > b.size() || n > b.size() - at) { ok = false; return false; }
        if (n == 0) return true;
        std::memcpy(p, b.data() + at, n);
        at += n;
        return true;
    }
    std::uint8_t u8() { std::uint8_t v = 0; take(&v, 1); return v; }
    std::uint32_t u32() { std::uint32_t v = 0; take(&v, 4); return v; }
    std::uint64_t u64() { std::uint64_t v = 0; take(&v, 8); return v; }
    double f64() { double v = 0; take(&v, 8); return v; }
    std::string str() { const std::uint32_t n = u32(); if (!ok || b.size() - at < n) { ok = false; return {}; } std::string s(reinterpret_cast<const char*>(b.data() + at), n); at += n; return s; }
};

}  // namespace jage::streaming::detail
