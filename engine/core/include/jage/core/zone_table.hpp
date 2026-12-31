#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::core {

// Sample the calling thread only, for the lifetime of a live report.
struct ZoneCpuSamples;
class ZoneCpuScope {
public:
    using Clock = Nanoseconds (*)() noexcept;
    explicit ZoneCpuScope(Clock clock);
    ~ZoneCpuScope();
    ZoneCpuScope(const ZoneCpuScope&) = delete;
    ZoneCpuScope& operator=(const ZoneCpuScope&) = delete;
private:
    std::unique_ptr<ZoneCpuSamples> samples_;
};

// Per-frame totals of profiler zones by path ("frame/render/build-frame"), the zone tables of reports (manual 02, "Zone tables").
struct ZoneRow {
    std::string path;
    std::string subsystem;
    std::uint32_t depth = 0;  // the number of zones above it
    double mean_ns = 0, p50_ns = 0, p99_ns = 0;  // of the per-frame total; a frame without the zone counts 0
    double self_ns = 0;                          // the mean less its children's means
    double calls_per_frame = 0;
    bool leaf = true;
};

class ZoneTable {
public:
    // Frames [first, end) of a capture; a zone belongs to the frame its outermost zone began in. False when a thread's ring had dropped zones of them.
    bool add(const Capture& capture, std::uint64_t first, std::uint64_t end);
    // Sample one run after each frame, with a fixed first frame and a growing exclusive end. Use a fresh table per run.
    bool collect(std::uint64_t first, std::uint64_t end, ZoneTable* thread_cpu = nullptr);
    [[nodiscard]] std::uint64_t frames() const noexcept { return frames_; }
    [[nodiscard]] std::vector<ZoneRow> rows() const;  // in path order
    [[nodiscard]] json::Value to_json() const;        // the rows, times in milliseconds
    // Positive inclusive totals by path in [first, end), relative to the first recorded frame.
    [[nodiscard]] json::Value totals_ms(std::uint64_t first, std::uint64_t end) const;
private:
    bool accumulate(const Capture& capture, std::uint64_t first, std::uint64_t end, bool incremental);
    std::vector<std::uint64_t> next_;
    std::vector<Zone> batch_;
    struct Entry {
        std::string subsystem;
        std::uint32_t depth = 0;
        std::vector<std::int64_t> totals;
        std::uint64_t calls = 0;
    };
    std::map<std::string, Entry> entries_;
    std::uint64_t frames_ = 0;
};

}  // namespace jage::core

JAGE_FP_STRICT_END
