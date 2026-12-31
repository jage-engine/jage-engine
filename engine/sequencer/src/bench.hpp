#pragma once
#include <span>
#include <string_view>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::sequencer::detail {
using BenchCommand = int (*)(std::span<const std::string_view>);
void set_bench(BenchCommand command) noexcept;
struct BenchWatch {
    void (*start)() = nullptr;
    void (*stop)() = nullptr;
};
struct BenchResult {
    unsigned tracks = 0;
    double mean_ns = 0;
    double p95_ns = 0;
    bool valid = false;
};
BenchResult measure_sequence(std::string_view kind, unsigned frames, BenchWatch watch = {});
}  // namespace jage::sequencer::detail
JAGE_FP_STRICT_END
