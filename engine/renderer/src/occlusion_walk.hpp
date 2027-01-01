// How occlusion.slang's kernels walk the lists: the words they share with the renderer, the steps and the dispatches.
// source: own, manual 15 "The walk of the lists"
#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

#include "jage/rhi/rhi.hpp"

namespace jage::renderer::occ {

inline constexpr std::uint32_t kNone = 0xFFFFFFFFu;
// occlusion.slang's frame words, bucket words and counts
enum FrameWord : std::uint32_t {
    kFMatrix = 0, kFWidth = 16, kFHeight = 17, kFFlags = 18, kFWork = 19, kFRecordStep = 20, kFStamp = 21, kFLastStamp = 22, kFMargin = 23,
    kFHistory = 24, kFListA = 25, kFListB = 26, kFListC = 27, kFArgsB = 28, kFCounts = 29, kFNear = 30, kFFar = 31, kFPyramid = 32, kFOccluderPixels = 32 + 68,
    kFOrigin = 105, kFTileX = 108, kFTileY = 109, kFMaxLevel = 110, kFSliceZ = 112, kFWords = 140,
};
inline constexpr std::uint32_t kFlagCut = 1, kFlagCulledList = 2, kFlagOrtho = 4, kFlagReversed = 8;
inline constexpr std::uint32_t kBucketWords = 8, kFromArgs = 0x80000000u, kBucketOccluder = 1, kBucketTested = 2, kCountWords = 4, kArgWords = 5;
inline constexpr std::uint32_t kStepEntries = 128, kBlock = 128, kGroupRow = 16384;
inline constexpr std::uint32_t kMostBuffers = 8;  // a kernel binds no more: the least a browser gives a stage
enum Kernel : std::uint32_t { kSelect, kTest, kSums, kPlace, kRuns, kFroxelsKernel, kKernelCount };
inline constexpr const char* kKernels[kKernelCount] = {"csSelect", "csTest", "csSums", "csPlace", "csRuns", "csFroxels"};

// Lists cut into steps of 128 entries, a group each. A step of a list of several has a slot of work behind the counts.
struct ListWalk {
    std::uint32_t at = 0;              // the first pair behind the lists' table: {list, step} per group, then per slot
    std::vector<std::uint32_t> first;  // per list its first group, then the groups' count
    std::uint32_t slots = 0;
    [[nodiscard]] std::uint32_t groups() const noexcept { return first.empty() ? 0u : first.back(); }
};
// `places` holds each list's first entry of `total`; a list's first slot goes into the last word of its table row, the pairs behind the rows
inline void cut_steps(ListWalk& w, std::vector<std::uint32_t>& table, std::span<const std::uint32_t> places, std::uint64_t total) {
    table.resize(places.size() * kBucketWords);
    w.at = static_cast<std::uint32_t>(table.size() / 2);
    w.first.clear();
    w.slots = 0;
    std::uint32_t groups = 0;
    for (std::size_t k = 0; k <= places.size(); ++k) {
        w.first.push_back(groups);
        if (k == places.size()) break;
        const std::uint64_t entries = (k + 1 < places.size() ? places[k + 1] : total) - places[k];
        const auto steps = static_cast<std::uint32_t>((entries + kStepEntries - 1) / kStepEntries);
        for (std::uint32_t s = 0; s < steps; ++s) table.insert(table.end(), {static_cast<std::uint32_t>(k), s});
        table[k * kBucketWords + 7] = steps > 1 ? w.slots : kNone;
        groups += steps;
        if (steps > 1) w.slots += steps;
    }
    for (std::size_t k = 0; k < places.size(); ++k) {
        const std::uint32_t steps = w.first[k + 1] - w.first[k];
        if (steps > 1) for (std::uint32_t s = 0; s < steps; ++s) table.insert(table.end(), {static_cast<std::uint32_t>(k), s});
    }
}
// four words of bits a slot, then the sums' levels: a pair of words a slot and one more, a pair a block of 128 of them, and so on
inline std::uint64_t walk_bytes(std::uint32_t slots) noexcept {
    std::uint64_t words = static_cast<std::uint64_t>(slots) * 4;
    for (std::uint64_t n = static_cast<std::uint64_t>(slots) + 1; n > 1; n = (n + kBlock - 1) / kBlock) words += n * 2;
    return words * 4;
}

struct WalkPush { std::uint32_t first = 0, groups = 0, slots = 0, which = 0; };
// The dispatches behind a walk's steps: the sums of the counts, one level after the other, then the entries. `run(kernel, push)` records one.
template <class Run>
void place_steps(const ListWalk& w, bool test, Run&& run) {
    if (w.slots == 0) return;
    std::uint32_t level = 0;
    for (std::uint32_t n = w.slots + 1; n > 1; n = (n + kBlock - 1) / kBlock) run(kSums, WalkPush{0, (n + kBlock - 1) / kBlock, w.slots, level++});
    run(kPlace, WalkPush{w.at + w.groups(), w.slots, w.slots, test ? 1u : 0u});
}
// groups in rows, as no device takes more than 65535 along one side
inline void dispatch_rows(rhi::CommandList& list, const WalkPush& push) {
    list.push_constants({reinterpret_cast<const std::uint8_t*>(&push), sizeof push});
    list.dispatch(std::min(push.groups, kGroupRow), (push.groups + kGroupRow - 1) / kGroupRow, 1);
}

}  // namespace jage::renderer::occ
