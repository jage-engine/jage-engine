// The byte ranges of its packs that a build's start reads (manual 28, "Read ahead").
#include "start_reads.hpp"

#include <algorithm>
#include <utility>

namespace jage::build::detail {
namespace {

std::vector<StartRead> joined(std::span<const StartRead> sorted, std::uint64_t gap) {
    std::vector<StartRead> out;
    for (const StartRead& r : sorted) {
        if (!out.empty() && out.back().pack == r.pack && r.offset <= out.back().offset + out.back().size + gap)
            out.back().size = std::max(out.back().offset + out.back().size, r.offset + r.size) - out.back().offset;
        else
            out.push_back(r);
    }
    return out;
}

bool count_of(const core::json::Value& v, std::uint64_t& out) noexcept {
    if (v.type() != core::json::Type::Int || v.as_int() < 0) return false;
    out = static_cast<std::uint64_t>(v.as_int());
    return true;
}

}  // namespace

std::vector<StartRead> join_start_reads(std::vector<StartRead> reads) {
    std::erase_if(reads, [](const StartRead& r) { return r.size == 0; });
    std::sort(reads.begin(), reads.end(), [](const StartRead& a, const StartRead& b) { return a.pack != b.pack ? a.pack < b.pack : a.offset != b.offset ? a.offset < b.offset : a.size < b.size; });
    std::uint64_t gap = kStartReadGap;
    std::vector<StartRead> out = joined(reads, gap);
    // more packs than ranges allowed: no gap joins those, the first ones stay
    for (int i = 0; i < 24 && out.size() > kStartReadsMax; ++i) out = joined(reads, gap *= 2);
    if (out.size() > kStartReadsMax) out.resize(kStartReadsMax);
    std::uint64_t left = kReadAheadBytes;
    for (StartRead& r : out) {
        r.size = std::min(r.size, left);
        left -= r.size;
    }
    std::erase_if(out, [](const StartRead& r) { return r.size == 0; });
    return out;
}

core::json::Value start_reads_json(std::span<const StartRead> reads) {
    using core::json::Value;
    core::json::Array list;
    for (const StartRead& r : reads) list.emplace_back(core::json::Array{Value(r.pack), Value(r.offset), Value(r.size)});
    return Value(std::move(list));
}

std::vector<StartRead> read_start_reads(const core::json::Value* list, std::span<const std::uint64_t> pack_sizes, std::size_t& skipped) {
    skipped = 0;
    std::vector<StartRead> out;
    if (list == nullptr) return out;
    if (list->type() != core::json::Type::Array) { skipped = 1; return out; }
    std::uint64_t left = kReadAheadBytes;
    for (const core::json::Value& v : list->as_array()) {
        StartRead r;
        const bool good = out.size() < kStartReadsMax && v.type() == core::json::Type::Array && v.as_array().size() == 3 && count_of(v.as_array()[0], r.pack) && count_of(v.as_array()[1], r.offset) &&
                          count_of(v.as_array()[2], r.size) && r.pack < pack_sizes.size() && r.size != 0 && r.size <= left && r.offset < pack_sizes[static_cast<std::size_t>(r.pack)] &&
                          r.size <= pack_sizes[static_cast<std::size_t>(r.pack)] - r.offset &&
                          (out.empty() || r.pack > out.back().pack || (r.pack == out.back().pack && r.offset >= out.back().offset + out.back().size));
        if (!good) { ++skipped; continue; }
        left -= r.size;
        out.push_back(r);
    }
    return out;
}

}  // namespace jage::build::detail
