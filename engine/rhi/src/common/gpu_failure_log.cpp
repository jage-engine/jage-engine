#include "gpu_failure_log.hpp"

#include <algorithm>

#include "jage/platform/time.hpp"

namespace jage::rhi {

namespace {

bool names_hang(std::string_view text) noexcept {
    return text.find("kIOGPUCommandBufferCallbackErrorHang") != std::string_view::npos;
}

bool names_hang_or_timeout(std::string_view text) noexcept {
    static constexpr std::string_view kHangNames[] = {
        "kIOGPUCommandBufferCallbackErrorHang",
        "kIOGPUCommandBufferCallbackErrorTimeout",
        "kIOGPUCommandBufferCallbackErrorImpactingInteractivity",
    };
    for (const std::string_view name : kHangNames)
        if (text.find(name) != std::string_view::npos) return true;
    return false;
}

bool text_names_hung_encoder(std::string_view text) noexcept {
    if (text.find("ran too long without a point to switch away") != std::string_view::npos) return true;
    const bool allow_affected = names_hang(text);
    std::size_t pos = 0;
    while ((pos = text.find("; encoder ", pos)) != std::string_view::npos) {
        pos += 10;
        const std::size_t end = text.find(';', pos);
        const std::string_view entry = end == std::string_view::npos ? text.substr(pos) : text.substr(pos, end - pos);
        if (entry.ends_with(" faulted") || (allow_affected && entry.ends_with(" affected"))) return true;
        if (end == std::string_view::npos) break;
        pos = end;
    }
    return false;
}

std::string hung_encoder_names(const CommandBufferFailure& failure) {
    std::string faulted, affected;
    for (const CommandBufferFailure::Encoder& e : failure.encoders) {
        if (e.state == "faulted") {
            if (!faulted.empty()) faulted += ", ";
            faulted += e.label.empty() ? "(unnamed)" : e.label;
        } else if (e.state == "affected") {
            if (!affected.empty()) affected += ", ";
            affected += e.label.empty() ? "(unnamed)" : e.label;
        }
    }
    return !faulted.empty() ? faulted : affected;
}

}  // namespace

std::string time_of_day(std::int64_t wall_ns) {
    char at[21];
    platform::format_utc(wall_ns, at);
    const std::string ms = std::to_string(1000 + wall_ns / 1'000'000 % 1000);
    return std::string(at + 11, 8) + "." + ms.substr(1) + " UTC";
}

bool is_own_encoder_hang(const CommandBufferFailure& failure) noexcept {
    if (!names_hang_or_timeout(failure.description)) return false;
    const bool allow_affected = names_hang(failure.description);
    for (const CommandBufferFailure::Encoder& e : failure.encoders)
        if (e.state == "faulted" || (allow_affected && e.state == "affected")) return true;
    return false;
}

bool is_gpu_recovery(const CommandBufferFailure& failure) noexcept {
    if (failure.description.find("kIOGPUCommandBufferCallbackErrorInnocentVictim") != std::string_view::npos) return true;
    return !is_own_encoder_hang(failure) && names_hang_or_timeout(failure.description);
}

std::string describe_failure(const CommandBufferFailure& failure) {
    std::string text = "command buffer " + failure.label + " failed: ";
    if (is_own_encoder_hang(failure)) {
        // with no faulted encoder Metal's report is the same for another process's hang
        const auto count = [&](std::string_view state) { return std::count_if(failure.encoders.begin(), failure.encoders.end(), [&](const CommandBufferFailure::Encoder& e) { return e.state == state; }); };
        const auto faulted = count("faulted");
        const bool many = (faulted != 0 ? faulted : count("affected")) > 1;
        text += (many ? "encoders " : "encoder ") + hung_encoder_names(failure);
        if (faulted != 0) text += " ran too long without a point to switch away in a tile or thread group; split its work across passes or thread groups: ";
        else text += std::string(many ? " were" : " was") + " on the GPU when it hung: a tile or thread group there ran too long without a point to switch away, or another process hung the GPU (an own hang repeats alone on an idle GPU and names its encoder faulted): ";
    }
    text += "code " + std::to_string(failure.code);
    if (!failure.description.empty()) text += ", " + failure.description;
    if (failure.gpu_ms > 0) text += " after " + std::to_string(static_cast<long long>(failure.gpu_ms)) + " ms on the GPU";
    for (const CommandBufferFailure::Encoder& e : failure.encoders) text += "; encoder " + (e.label.empty() ? std::string("(unnamed)") : e.label) + " " + e.state;
    if (failure.wall_ns != 0) text += "; at " + time_of_day(failure.wall_ns);
    return text;
}

double failed_gpu_ms(double start_s, double end_s) noexcept {
    constexpr double kLongest = 3600.0;  // far past every limit a GPU has for one buffer
    return start_s > 0 && end_s > start_s && end_s - start_s < kLongest ? (end_s - start_s) * 1000.0 : 0.0;
}

bool names_gpu_recovery(std::string_view text) noexcept {
    if (text.find("kIOGPUCommandBufferCallbackErrorInnocentVictim") != std::string_view::npos) return true;
    if (!names_hang_or_timeout(text)) return false;
    return !text_names_hung_encoder(text);
}

namespace {
void atomic_max(std::atomic<std::uint64_t>& target, std::uint64_t value) noexcept {
    std::uint64_t cur = target.load(std::memory_order_acquire);
    while (cur < value && !target.compare_exchange_weak(cur, value, std::memory_order_acq_rel, std::memory_order_acquire)) {}
}
}  // namespace

void GpuFailureLog::record_completion(std::uint64_t seq) noexcept {
    atomic_max(last_clean_seq_, seq);
}

std::string GpuFailureLog::record(const CommandBufferFailure& failure) {
    if (failure.wall_ns != 0) {
        std::int64_t none = 0;
        first_ns_.compare_exchange_strong(none, failure.wall_ns, std::memory_order_acq_rel);
        last_ns_.store(failure.wall_ns, std::memory_order_release);
    }
    if (is_gpu_recovery(failure)) {
        recovery_failures_.fetch_add(1, std::memory_order_acq_rel);
    } else {
        non_recovery_failures_.fetch_add(1, std::memory_order_acq_rel);
        atomic_max(last_non_recovery_seq_, next_seq());
    }
    const std::uint64_t n = failures_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (n <= kDescribed) return describe_failure(failure);
    if (n == kDescribed + 1) return "further command buffers failed: they are counted in Device::gpu_errors, not described";
    return {};
}

std::string GpuFailureLog::summary() const {
    const std::uint64_t n = failures(), others = recovery_failures();
    if (n == 0) return {};
    std::string text = std::to_string(n) + (n == 1 ? " command buffer" : " command buffers") + " of this device failed on the GPU, " + std::to_string(others) + " of them discarded for other work";
    const std::int64_t first = first_ns_.load(std::memory_order_acquire);
    if (first != 0) text += "; the first at " + time_of_day(first) + ", the last at " + time_of_day(last_ns_.load(std::memory_order_acquire));
    return text;
}

namespace {

GpuFailureLog orphan_log;
std::atomic<std::uint64_t> orphan_completions{0};

}  // namespace

void count_orphaned_completion() noexcept { orphan_completions.fetch_add(1, std::memory_order_acq_rel); }
std::string record_orphaned_failure(const CommandBufferFailure& failure) { return orphan_log.record(failure); }
std::uint64_t orphaned_completions() noexcept { return orphan_completions.load(std::memory_order_acquire); }
std::uint64_t orphaned_failures() noexcept { return orphan_log.failures(); }

}  // namespace jage::rhi
