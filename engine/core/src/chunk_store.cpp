// Content-defined chunks kept once (manual 02, "Chunk stores").
// source: xia2016, own, manual 02 "Chunk stores"
#include "jage/core/chunk_store.hpp"

#include <algorithm>

namespace jage::core {
namespace {

// one fixed word per byte value: splitmix64 from a constant seed
constexpr std::array<std::uint32_t, 256> kGear = [] {
    std::array<std::uint32_t, 256> g{};
    std::uint64_t s = 0x4a41474543484e4bull;
    for (std::uint32_t& v : g) {
        s += 0x9e3779b97f4a7c15ull;
        std::uint64_t z = s;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        v = static_cast<std::uint32_t>((z ^ (z >> 31)) >> 16);
    }
    return g;
}();
constexpr std::uint32_t kMask = (std::uint32_t{1} << kChunkBits) - 1u;

}  // namespace

std::vector<std::uint32_t> content_chunks(std::span<const std::uint8_t> bytes) {
    std::vector<std::uint32_t> out;
    std::uint32_t hash = 0;
    std::size_t start = 0;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        hash = (hash << 1) + kGear[bytes[i]];
        const std::size_t length = i + 1 - start;
        if (length < kChunkLeast || ((hash & kMask) != 0 && length < kChunkMost)) continue;
        out.push_back(static_cast<std::uint32_t>(length));
        start = i + 1;
        hash = 0;
    }
    if (start < bytes.size()) out.push_back(static_cast<std::uint32_t>(bytes.size() - start));
    return out;
}

std::vector<ChunkRange> ChunkStore::add(std::span<const std::uint8_t> bytes) {
    std::vector<ChunkRange> ranges;
    std::size_t at = 0;
    for (const std::uint32_t length : content_chunks(bytes)) {
        const std::span<const std::uint8_t> chunk = bytes.subspan(at, length);
        at += length;
        const auto [held, fresh] = held_.try_emplace(sha256(chunk).bytes, ChunkRange{bytes_.size(), length});
        if (fresh) bytes_.insert(bytes_.end(), chunk.begin(), chunk.end());
        const ChunkRange& range = held->second;
        if (!ranges.empty() && ranges.back().offset + ranges.back().size == range.offset) ranges.back().size += range.size;
        else ranges.push_back(range);
    }
    return ranges;
}

bool restore_chunks(std::span<const std::uint8_t> store, std::span<const ChunkRange> ranges, const Sha256& hash, std::vector<std::uint8_t>& out, std::string& error) {
    out.clear();
    std::uint64_t total = 0;
    for (const ChunkRange& r : ranges) {
        if (r.offset > store.size() || r.size > store.size() - r.offset) { error = "a chunk range ends at byte " + std::to_string(r.offset) + " + " + std::to_string(r.size) + " of a store of " + std::to_string(store.size()) + " bytes"; return false; }
        if (r.size > kChunkRestoreMost - total) { error = "the chunk ranges name more than " + std::to_string(kChunkRestoreMost) + " bytes"; return false; }
        total += r.size;
    }
    out.reserve(static_cast<std::size_t>(total));
    for (const ChunkRange& r : ranges) {
        const std::span<const std::uint8_t> part = store.subspan(static_cast<std::size_t>(r.offset), static_cast<std::size_t>(r.size));
        out.insert(out.end(), part.begin(), part.end());
    }
    if (sha256(out) != hash) {
        error = "the restored bytes hash to " + sha256(out).hex() + ", not to " + hash.hex();
        out.clear();
        return false;
    }
    return true;
}

}  // namespace jage::core
