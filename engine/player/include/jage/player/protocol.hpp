#pragma once
#include <array>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ar/ar.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"

namespace jage::player {

// The player feeds its frame clock; callers can supply the same clock and sources in host tests.
class RunProtocol {
public:
    ~RunProtocol();
    [[nodiscard]] bool start(std::string_view path, double interval_seconds = 1);
    [[nodiscard]] bool stop();
    [[nodiscard]] bool mark(std::string_view name, std::string_view value);
    void frame(std::int64_t duration_ns, bool counted, const ar::Thermal& thermal, std::optional<ar::TrackingState> tracking = {});
    [[nodiscard]] bool active() const;

private:
    bool write(std::string_view rows);
    bool flush_interval();
    bool stop_locked();
    mutable std::mutex mutex_;
    platform::AppendFile file_;
    struct Mark { std::int64_t ns; std::string name, value; };
    std::vector<Mark> marks_;
    std::vector<std::int64_t> samples_;
    std::int64_t elapsed_ = 0, interval_start_ = 0, interval_ns_ = 0;
    std::uint64_t frames_ = 0;
    double lowest_fps_ = 0;
    bool have_interval_ = false, failed_ = false;
    ar::Thermal thermal_{};
    ar::ThermalStatus worst_ = ar::ThermalStatus::Unknown;
    std::optional<float> lowest_headroom_, highest_headroom_;
    std::optional<ar::TrackingState> tracking_;
    std::array<std::uint64_t, 3> tracking_counts_{};
};

// Calls target the running standalone player, including a headless player; false reports a refused call.
[[nodiscard]] bool start_protocol(std::string_view path, double interval_seconds = 1);
[[nodiscard]] bool stop_protocol();
[[nodiscard]] bool mark_protocol(std::string_view name, std::string_view value);
[[nodiscard]] bool read_protocol_summary(std::string_view path, core::json::Value& summary, std::string& error);

namespace detail {
void bind_protocol(RunProtocol* protocol);
void unbind_protocol(RunProtocol* protocol);
}

}  // namespace jage::player
