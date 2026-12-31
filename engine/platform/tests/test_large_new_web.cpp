// The C++ heap of the web players (manual 04, "Large blocks"), in an executable of its own: it links their operator new.
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

#include "jage/test/test.hpp"

namespace {
bool on_16(const void* p) { return reinterpret_cast<std::uintptr_t>(p) % 16 == 0; }
}  // namespace

JAGE_TEST(large_blocks, a_block_that_can_hold_a_chunk_image_starts_on_16_bytes) {
    std::vector<std::vector<std::uint8_t>> kept;
    std::vector<std::unique_ptr<std::uint8_t[]>> small;
    bool on = true, whole = true;
    // small blocks between them: malloc's next free address moves by 8
    for (std::size_t i = 0; i < 200; ++i) {
        small.push_back(std::make_unique<std::uint8_t[]>(1 + i % 24));
        kept.emplace_back(16 * 1024 + i % 7, static_cast<std::uint8_t>(i));
        on = on && on_16(kept.back().data());
    }
    for (std::size_t i = 0; i < kept.size(); i += 2) kept[i] = {};
    for (std::size_t i = 0; i < kept.size(); i += 2) {
        auto* p = new (std::nothrow) std::uint8_t[40 * 1024 + i];
        on = on && p != nullptr && on_16(p);
        if (p != nullptr) std::memset(p, 7, 40 * 1024 + i);
        delete[] p;
    }
    for (std::size_t i = 1; i < kept.size(); i += 2) for (const std::uint8_t b : kept[i]) whole = whole && b == static_cast<std::uint8_t>(i);
    JAGE_CHECK(on && whole);
}
