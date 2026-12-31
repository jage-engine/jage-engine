#include <string>
#include <vector>

#include "jage/core/chunk_store.hpp"
#include "jage/test/test.hpp"

namespace core = jage::core;

namespace {

// bytes without a period, from a seed
std::vector<std::uint8_t> noise(std::size_t n, std::uint32_t seed) {
    std::vector<std::uint8_t> out(n);
    for (std::uint8_t& b : out) {
        seed = seed * 1664525u + 1013904223u;
        b = static_cast<std::uint8_t>(seed >> 24);
    }
    return out;
}
std::uint64_t named(const std::vector<core::ChunkRange>& ranges) {
    std::uint64_t n = 0;
    for (const core::ChunkRange& r : ranges) n += r.size;
    return n;
}

}  // namespace

JAGE_TEST(chunk_store, the_cut_depends_on_the_content_alone_and_keeps_its_bounds) {
    const std::vector<std::uint8_t> bytes = noise(200000, 1);
    const std::vector<std::uint32_t> cut = core::content_chunks(bytes);
    JAGE_CHECK(cut == core::content_chunks(bytes));
    std::size_t total = 0;
    for (std::size_t i = 0; i < cut.size(); ++i) {
        JAGE_CHECK(cut[i] <= core::kChunkMost && (cut[i] >= core::kChunkLeast || i + 1 == cut.size()));
        total += cut[i];
    }
    JAGE_CHECK(total == bytes.size());
    // 256 bytes on average past the least length
    JAGE_CHECK(cut.size() > 400 && cut.size() < 900);
    // the same bytes behind another start are cut at the same places once the cut has found them
    std::vector<std::uint8_t> shifted = noise(777, 9);
    shifted.insert(shifted.end(), bytes.begin(), bytes.end());
    const std::vector<std::uint32_t> other = core::content_chunks(shifted);
    JAGE_CHECK(other.size() > 3 && cut.size() > 3 && std::vector<std::uint32_t>(other.end() - 3, other.end()) == std::vector<std::uint32_t>(cut.end() - 3, cut.end()));
    JAGE_CHECK(core::content_chunks({}).empty());
    // bytes that never end a chunk are cut at the longest length
    const std::vector<std::uint8_t> flat(10000, 0);
    for (const std::uint32_t n : core::content_chunks(flat)) JAGE_CHECK(n <= core::kChunkMost);
}

JAGE_TEST(chunk_store, what_two_byte_strings_share_is_stored_once_and_both_come_back) {
    const std::vector<std::uint8_t> shared = noise(60000, 2);
    std::vector<std::uint8_t> a = noise(3000, 3), b = noise(5000, 4);
    a.insert(a.end(), shared.begin(), shared.end());
    b.insert(b.end(), shared.begin(), shared.end());
    core::ChunkStore store, again;
    const std::vector<core::ChunkRange> ra = store.add(a), rb = store.add(b);
    JAGE_CHECK(named(ra) == a.size() && named(rb) == b.size());
    JAGE_CHECK(store.bytes().size() < a.size() + b.size() - 50000);
    // neighbours in the store are one range
    JAGE_CHECK(ra.size() == 1 && rb.size() < 8);
    std::vector<std::uint8_t> out;
    std::string error;
    JAGE_CHECK(core::restore_chunks(store.bytes(), ra, core::sha256(a), out, error) && out == a);
    JAGE_CHECK(core::restore_chunks(store.bytes(), rb, core::sha256(b), out, error) && out == b);
    // two runs give the same store
    JAGE_CHECK(again.add(a) == ra && again.add(b) == rb && again.bytes() == store.bytes());
    JAGE_CHECK(store.add(a) == ra && store.bytes() == again.bytes());
    const std::vector<core::ChunkRange> none = store.add({});
    JAGE_CHECK(none.empty() && core::restore_chunks(store.bytes(), none, core::sha256(std::span<const std::uint8_t>{}), out, error) && out.empty());
}

JAGE_TEST(chunk_store, a_damaged_store_or_range_list_is_an_error_and_never_other_bytes) {
    const std::vector<std::uint8_t> a = noise(40000, 5);
    core::ChunkStore store;
    const std::vector<core::ChunkRange> ranges = store.add(a);
    const core::Sha256 hash = core::sha256(a);
    std::vector<std::uint8_t> out{1, 2, 3};
    std::string error;
    // one flipped bit
    std::vector<std::uint8_t> flipped = store.bytes();
    flipped[flipped.size() / 2] ^= 0x10;
    JAGE_CHECK(!core::restore_chunks(flipped, ranges, hash, out, error) && out.empty() && error.find("hash to") != std::string::npos);
    // a cut store
    const std::span<const std::uint8_t> cut(store.bytes().data(), store.bytes().size() - 1);
    error.clear();
    JAGE_CHECK(!core::restore_chunks(cut, ranges, hash, out, error) && error.find("of a store of 39999 bytes") != std::string::npos);
    // ranges outside the store, one whose end wraps, and a list that names too much
    for (const core::ChunkRange bad : {core::ChunkRange{40000, 1}, core::ChunkRange{40001, 0}, core::ChunkRange{1, ~std::uint64_t{0}}, core::ChunkRange{~std::uint64_t{0}, 2}}) {
        const std::vector<core::ChunkRange> list{bad};
        JAGE_CHECK(!core::restore_chunks(store.bytes(), list, hash, out, error) && out.empty());
    }
    const std::vector<core::ChunkRange> much(static_cast<std::size_t>(core::kChunkRestoreMost / 40000 + 1), core::ChunkRange{0, 40000});
    error.clear();
    JAGE_CHECK(!core::restore_chunks(store.bytes(), much, hash, out, error) && error.find("more than") != std::string::npos);
    // a range list in another order is other bytes, which the hash refuses
    if (ranges.size() == 1) {
        const std::vector<core::ChunkRange> swapped{core::ChunkRange{20000, 20000}, core::ChunkRange{0, 20000}};
        JAGE_CHECK(!core::restore_chunks(store.bytes(), swapped, hash, out, error));
    }
    JAGE_CHECK(core::restore_chunks(store.bytes(), ranges, hash, out, error) && out == a);
}
