// The byte ranges of its packs that a build's start reads, as the signed manifest lists them (manual 28, "Read ahead").
#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "jage/build/build.hpp"
#include "jage/core/json.hpp"

namespace jage::build::detail {

// Gaps up to this between two ranges are read with them: a page fault's own read-ahead brings as much.
inline constexpr std::uint64_t kStartReadGap = std::uint64_t{64} << 10;

// Sorted by pack and offset, overlapping and near ranges joined, at most kStartReadsMax of them and kReadAheadBytes in all.
[[nodiscard]] std::vector<StartRead> join_start_reads(std::vector<StartRead> reads);
[[nodiscard]] core::json::Value start_reads_json(std::span<const StartRead> reads);
// The entries of a manifest's list a player may ask for: inside their pack, in order, none over another, within both limits. `skipped` counts the rest.
[[nodiscard]] std::vector<StartRead> read_start_reads(const core::json::Value* list, std::span<const std::uint64_t> pack_sizes, std::size_t& skipped);

}  // namespace jage::build::detail
