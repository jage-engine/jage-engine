#pragma once
// A store of byte strings that hold much in common: each is cut by its content, and a chunk is kept once (manual 02, "Chunk stores").
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "jage/core/sha256.hpp"

namespace jage::core {

// A stretch of a store; neighbours in the store are one range.
struct ChunkRange {
    std::uint64_t offset = 0, size = 0;
    [[nodiscard]] bool operator==(const ChunkRange&) const noexcept = default;
};

// A chunk ends where the rolling hash of its last bytes has kChunkBits zero bits, so 256 bytes on average, never under kChunkLeast or over kChunkMost.
inline constexpr std::uint32_t kChunkBits = 8;
inline constexpr std::size_t kChunkLeast = 64, kChunkMost = 4096;
// What a restore builds at most: a range list that asks for more is refused before anything is allocated.
inline constexpr std::uint64_t kChunkRestoreMost = std::uint64_t{1} << 30;

// The lengths of the chunks of `bytes`, in order; they depend on the bytes alone.
[[nodiscard]] std::vector<std::uint32_t> content_chunks(std::span<const std::uint8_t> bytes);

class ChunkStore {
public:
    // Adds `bytes` and answers with where they stand; a chunk the store holds is not added again.
    [[nodiscard]] std::vector<ChunkRange> add(std::span<const std::uint8_t> bytes);
    [[nodiscard]] const std::vector<std::uint8_t>& bytes() const noexcept { return bytes_; }
    [[nodiscard]] std::size_t chunks() const noexcept { return held_.size(); }

private:
    std::vector<std::uint8_t> bytes_;
    std::map<std::array<std::uint8_t, 32>, ChunkRange> held_;
};

// The bytes `ranges` name in `store`, which must hash to `hash`: false with `error` for a range outside the store, a size over kChunkRestoreMost or another hash.
[[nodiscard]] bool restore_chunks(std::span<const std::uint8_t> store, std::span<const ChunkRange> ranges, const Sha256& hash, std::vector<std::uint8_t>& out, std::string& error);

}  // namespace jage::core
