#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/rhi/rhi.hpp"

namespace jage::rhi {

// While a start records, give each pipeline to the first of boot and replay to ask. Ends after the replay joins.
struct BootReplay {
    BootReplay();
    ~BootReplay();
    BootReplay(const BootReplay&) = delete;
    BootReplay& operator=(const BootReplay&) = delete;
    std::function<void()> first_made;
    [[nodiscard]] std::size_t replay(Device& device, std::span<const std::uint8_t> list, const std::atomic<bool>* cancel = nullptr, const ParallelFor& parallel = {});
    // At the join, count also what boot made after the replay missed a stage, and report only the remaining misses.
    [[nodiscard]] std::size_t finish();
    std::size_t skipped = 0;  // made by boot after the snapshot
    std::vector<std::pair<std::vector<std::uint8_t>, std::string>> missed;
};

// Skip compute programs only when both the entry and the binding match.
[[nodiscard]] std::vector<std::uint8_t> merge_pipeline_lists_without(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b,
                                                                    std::span<const std::string_view> entries, std::string_view binding);

// The open editor project's recording, independent of a census or a player in the same process.
class PipelineRecording {
public:
    PipelineRecording();
    ~PipelineRecording();
    PipelineRecording(const PipelineRecording&) = delete;
    PipelineRecording& operator=(const PipelineRecording&) = delete;

    void playing(bool on) noexcept { playing_.store(on, std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t asked() const noexcept { return asked_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t finished() const noexcept { return finished_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_.load(std::memory_order_acquire); }
    [[nodiscard]] std::vector<std::uint8_t> list();  // the single writer takes new records and merges them off the frame
    void stop();

private:
    friend struct CompiledObject;
    static bool begin(const CompiledObject* object);
    struct Data;
    std::unique_ptr<Data> data_;
    std::atomic<bool> playing_{false};
    std::atomic<std::uint64_t> asked_{0}, finished_{0}, revision_{0};
};

}  // namespace jage::rhi
