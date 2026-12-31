#include "jage/player/protocol.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/application.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::player {
namespace {

constexpr std::string_view kHeader = "time_s,kind,frames,fps,median_ms,p95_ms,max_ms,thermal_status,headroom,tracking,name,value\n";
constexpr std::array<std::string_view, 7> kThermal = {"none", "light", "moderate", "severe", "critical", "emergency", "shutdown"};
constexpr std::array<std::string_view, 3> kTracking = {"tracking", "paused", "stopped"};
std::mutex g_mutex;
RunProtocol* g_protocol = nullptr;

std::string decimal(double value) {
    char buffer[64];
    const auto result = std::to_chars(buffer, buffer + sizeof buffer, value, std::chars_format::fixed, 9);
    return result.ec == std::errc() ? std::string(buffer, result.ptr) : std::string();
}

std::string quoted(std::string_view text) {
    std::string out = "\"";
    for (char c : text) { out += c; if (c == '"') out += '"'; }
    return out + '"';
}

std::string_view thermal_name(ar::ThermalStatus status) {
    const auto index = static_cast<std::size_t>(status);
    return index < kThermal.size() ? kThermal[index] : std::string_view();
}

std::string named_row(std::int64_t ns, std::string_view kind, std::string_view name, std::string_view value) {
    return decimal(static_cast<double>(ns) / 1e9) + "," + std::string(kind) + ",,,,,,,,," + quoted(name) + "," + quoted(value) + "\n";
}

bool refuse(std::string_view message) {
    core::emit(core::Severity::Error, "player", message);
    return false;
}

std::int32_t abi_start(const char* path, std::uint32_t length, double seconds) {
    return path != nullptr && start_protocol(std::string_view(path, length), seconds) ? 1 : 0;
}
std::int32_t abi_stop() { return stop_protocol() ? 1 : 0; }
std::int32_t abi_mark(const char* name, std::uint32_t length, const char* value, std::uint32_t value_length) {
    if ((name == nullptr && length != 0) || (value == nullptr && value_length != 0)) return 0;
    return mark_protocol(name != nullptr ? std::string_view(name, length) : std::string_view(), value != nullptr ? std::string_view(value, value_length) : std::string_view()) ? 1 : 0;
}
void fill(JageApi& api) {
    api.player_protocol_start = &abi_start;
    api.player_protocol_stop = &abi_stop;
    api.player_protocol_mark = &abi_mark;
}
const schema::Registration g_abi{[] { scripting::provide(&fill); }};

}  // namespace

RunProtocol::~RunProtocol() { (void)stop(); }

bool RunProtocol::start(std::string_view path, double interval_seconds) {
    const std::lock_guard lock(mutex_);
    if (file_.is_open()) return refuse("a run protocol is already active; stop it before starting another");
    if (path.empty() || path.find('\0') != std::string_view::npos || !std::isfinite(interval_seconds) || interval_seconds < 0.001 || interval_seconds > 3600)
        return refuse("a run protocol needs a path and an interval from 0.001 to 3600 seconds");
    std::string destination(path);
#if defined(__ANDROID__)
    if (!destination.starts_with("/")) destination = platform::join(platform::persistent_data_path(), destination);
#endif
    if (!platform::create_exclusive(destination, {})) return refuse("cannot create run protocol " + destination + "; use a new file path");
    if (!file_.open(destination)) return refuse("cannot open run protocol " + destination);
    elapsed_ = interval_start_ = 0;
    interval_ns_ = static_cast<std::int64_t>(interval_seconds * 1e9);
    frames_ = 0;
    lowest_fps_ = 0;
    have_interval_ = failed_ = false;
    worst_ = ar::ThermalStatus::Unknown;
    thermal_ = {ar::ThermalStatus::Unknown, std::numeric_limits<float>::quiet_NaN()};
    lowest_headroom_.reset();
    highest_headroom_.reset();
    tracking_.reset();
    tracking_counts_ = {};
    marks_.clear();
    samples_.clear();
    samples_.reserve(65536);
    return write(kHeader);
}

bool RunProtocol::active() const { const std::lock_guard lock(mutex_); return file_.is_open(); }

bool RunProtocol::write(std::string_view rows) {
    if (file_.write(rows) && file_.sync()) return true;
    failed_ = true;
    file_.close();
    return refuse("the run protocol could not write and flush its rows");
}

bool RunProtocol::mark(std::string_view name, std::string_view value) {
    const std::lock_guard lock(mutex_);
    if (!file_.is_open()) return false;
    marks_.push_back({elapsed_, std::string(name), std::string(value)});
    return true;
}

void RunProtocol::frame(std::int64_t duration_ns, bool counted, const ar::Thermal& thermal, std::optional<ar::TrackingState> tracking) {
    const std::lock_guard lock(mutex_);
    if (!file_.is_open() || duration_ns < 0) return;
    elapsed_ += duration_ns;
    thermal_ = thermal;
    tracking_ = tracking;
    if (counted) {
        samples_.push_back(duration_ns);
        ++frames_;
        if (tracking && static_cast<std::size_t>(*tracking) < tracking_counts_.size()) ++tracking_counts_[static_cast<std::size_t>(*tracking)];
    }
    if (thermal.status != ar::ThermalStatus::Unknown && (worst_ == ar::ThermalStatus::Unknown || thermal.status > worst_)) worst_ = thermal.status;
    if (std::isfinite(thermal.headroom)) {
        lowest_headroom_ = lowest_headroom_ ? std::min(*lowest_headroom_, thermal.headroom) : thermal.headroom;
        highest_headroom_ = highest_headroom_ ? std::max(*highest_headroom_, thermal.headroom) : thermal.headroom;
    }
    if (elapsed_ - interval_start_ >= interval_ns_) (void)flush_interval();
}

bool RunProtocol::flush_interval() {
    std::string rows;
    for (const Mark& mark : marks_) rows += named_row(mark.ns, "mark", mark.name, mark.value);
    marks_.clear();
    if (elapsed_ > interval_start_ || !samples_.empty()) {
        const double seconds = static_cast<double>(elapsed_ - interval_start_) / 1e9;
        const double fps = seconds > 0 ? static_cast<double>(samples_.size()) / seconds : 0;
        lowest_fps_ = have_interval_ ? std::min(lowest_fps_, fps) : fps;
        have_interval_ = true;
        std::sort(samples_.begin(), samples_.end());
        rows += decimal(static_cast<double>(elapsed_) / 1e9) + ",interval," + std::to_string(samples_.size()) + "," + decimal(fps) + ",";
        if (samples_.empty()) rows += ",,";
        else {
            const std::size_t count = samples_.size(), middle = count / 2;
            const double median = count % 2 != 0 ? static_cast<double>(samples_[middle]) : (static_cast<double>(samples_[middle - 1]) + static_cast<double>(samples_[middle])) / 2;
            rows += decimal(median / 1e6) + "," + decimal(static_cast<double>(samples_[(count * 95 + 99) / 100 - 1]) / 1e6) + "," + decimal(static_cast<double>(samples_.back()) / 1e6);
        }
        rows += "," + std::string(thermal_name(thermal_.status)) + "," + (std::isfinite(thermal_.headroom) ? decimal(static_cast<double>(thermal_.headroom)) : std::string()) + ",";
        if (tracking_ && static_cast<std::size_t>(*tracking_) < kTracking.size()) rows += kTracking[static_cast<std::size_t>(*tracking_)];
        rows += ",,\n";
        samples_.clear();
        interval_start_ = elapsed_;
    }
    return rows.empty() || write(rows);
}

bool RunProtocol::stop_locked() {
    if (!file_.is_open()) return !failed_;
    if (!flush_interval()) return false;
    const double seconds = static_cast<double>(elapsed_) / 1e9;
    std::string rows;
    const auto add = [&](std::string_view name, std::string_view value) { rows += named_row(elapsed_, "summary", name, value); };
    add("duration_s", decimal(seconds));
    add("frames", std::to_string(frames_));
    add("mean_fps", decimal(seconds > 0 ? static_cast<double>(frames_) / seconds : 0));
    add("lowest_interval_fps", have_interval_ ? decimal(lowest_fps_) : std::string());
    add("lowest_headroom", lowest_headroom_ ? decimal(static_cast<double>(*lowest_headroom_)) : std::string());
    add("highest_headroom", highest_headroom_ ? decimal(static_cast<double>(*highest_headroom_)) : std::string());
    add("worst_thermal_status", thermal_name(worst_));
    for (std::size_t i = 0; i < kTracking.size(); ++i) add("tracking_" + std::string(kTracking[i]), std::to_string(tracking_counts_[i]));
    const bool ok = write(rows);
    file_.close();
    return ok;
}

bool RunProtocol::stop() { const std::lock_guard lock(mutex_); return stop_locked(); }

bool start_protocol(std::string_view path, double interval_seconds) {
    const std::lock_guard lock(g_mutex);
    return g_protocol != nullptr && g_protocol->start(path, interval_seconds);
}
bool stop_protocol() { const std::lock_guard lock(g_mutex); return g_protocol != nullptr && g_protocol->stop(); }
bool mark_protocol(std::string_view name, std::string_view value) {
    const std::lock_guard lock(g_mutex);
    return g_protocol != nullptr && g_protocol->mark(name, value);
}
namespace detail {
void bind_protocol(RunProtocol* protocol) { const std::lock_guard lock(g_mutex); g_protocol = protocol; }
void unbind_protocol(RunProtocol* protocol) { const std::lock_guard lock(g_mutex); if (g_protocol == protocol) g_protocol = nullptr; }
}

}  // namespace jage::player
