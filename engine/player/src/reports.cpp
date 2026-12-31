#include "jage/player/reports.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "report_delivery.hpp"
#include "report_session.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/base64.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/scripting.hpp"

namespace jage::telemetry {
namespace {

struct State {
    std::mutex control, gate;
    std::unique_ptr<Delivery> delivery;
    std::deque<std::string> tail;
    bool player = false, server = false;
};

State& state();

// Ends the delivery's thread when game code ends the process itself; a zone's marker stays, so the next start reports it.
void stop_at_exit() noexcept {
    State& s = state();
    std::unique_ptr<Delivery> left;
    {
        const std::lock_guard lock(s.gate);
        left = std::move(s.delivery);
    }
}

// never destroyed: a thread of the .NET runtime may emit a diagnostic while the process ends
State& state() {
    static State& s = *[] {
        (void)std::atexit(&stop_at_exit);
        return new State;
    }();
    return s;
}

void stop(State& s) {
    std::unique_ptr<Delivery> retired;
    {
        const std::lock_guard lock(s.gate);
        retired = std::move(s.delivery);
        s.tail.clear();
    }
    if (retired) retired->finish();
}

std::string bounded(std::string_view text, std::size_t limit) {
    auto result = scrub(text);
    result.resize(core::utf8_prefix(result, limit));
    return result;
}

bool category(std::string_view text) {
    return text == "Gameplay" || text == "Graphics" || text == "Audio" || text == "Interface" || text == "Other";
}

std::string picture(const BugReport& report) {
    const auto w = report.width, h = report.height;
    if (w == 0 || h == 0 || w > 16384 || h > 16384 || report.rgba.size() != std::size_t{4} * w * h) return {};
    const std::uint32_t step = (std::max(w, h) + 1279) / 1280;
    assets::Image image;
    image.width = (w + step - 1) / step;
    image.height = (h + step - 1) / step;
    image.pixels.resize(image.width * image.height * 4);
    for (std::uint32_t y = 0; y < image.height; ++y)
        for (std::uint32_t x = 0; x < image.width; ++x)
            std::memcpy(&image.pixels[4 * (y * image.width + x)], &report.rgba[4 * step * (y * w + x)], 4);
    const auto jpeg = assets::encode_jpeg(image, 75);
    return jpeg.size() > (2u << 20) ? std::string{} : core::base64_encode(jpeg);
}

std::int32_t configure(const char* url, std::uint32_t length, std::int32_t eu, std::int32_t consent) {
    return configure_reports(url == nullptr ? std::string_view{} : std::string_view(url, length), eu == 1, consent == 1) ? 1 : 0;
}

std::int32_t send_report(const char* name, const char* text, std::uint32_t size, const char* scene, std::uint32_t length,
                         const float* pos, const std::uint8_t* pixels, std::uint32_t bytes, std::uint32_t width,
                         std::uint32_t height, std::int32_t confirmed, char* id) {
    if (!name || !text || (!scene && length) || !pos || (!pixels && bytes) || !id) return 0;
    const auto result = submit({name, {text, size}, {scene ? scene : "", length}, {pos[0], pos[1], pos[2]},
                                {pixels, bytes}, width, height, confirmed == 1});
    if (result.empty()) return 0;
    std::memcpy(id, result.data(), result.size());
    return 1;
}

void provide(JageApi& api) {
    api.report_configure = &configure;
    api.report_submit = &send_report;
    api.report_enabled = []() -> std::int32_t {
        State& s = state();
        const std::lock_guard lock(s.gate);
        return s.player && s.delivery ? 1 : 0;
    };
    api.report_pending = &pending_reports;
}

[[maybe_unused]] const bool installed = (scripting::provide(&provide), true);

}  // namespace

Session::Session(bool server, std::string_view build, std::string_view crash, std::string_view crash_build) {
    State& s = state();
    const std::lock_guard control(s.control);
    std::unique_ptr<Delivery> zone;
    std::string url, label, token, eu;
    const platform::WipeOnExit clear_token(token);
    if (server && platform::get_env("JAGE_ZONE_REPORT_URL", url) && !url.empty()) {
        if (valid_endpoint(url) && platform::get_env("JAGE_REPORT_EU", eu) && eu == "1" &&
            platform::get_env("JAGE_ZONE_REPORT_TOKEN", token) && !token.empty() &&
            platform::get_env("JAGE_REPORT_ZONE", label) && !label.empty()) {
            zone = std::make_unique<Delivery>(url, bounded(label, 128), token);
            if (!zone->start(build, crash, crash_build)) zone.reset();
        }
        if (!zone) core::emit(core::Severity::Warning, "report", "zone reports disabled: check the endpoint, EU setting, token, zone and data directory");
    }
    const std::lock_guard lock(s.gate);
    s.server = server;
    s.player = !server;
    s.delivery = std::move(zone);
}

Session::~Session() {
    State& s = state();
    const std::lock_guard control(s.control);
    stop(s);
    const std::lock_guard lock(s.gate);
    s.server = s.player = false;
}

bool configure_reports(std::string_view endpoint, bool self_hosted_eu, bool consent) {
    State& s = state();
    const std::lock_guard control(s.control);
    if (!s.player) return false;
    stop(s);
    if (!consent) return forget_reports();
    if (!self_hosted_eu || !valid_endpoint(endpoint)) return false;
    auto delivery = std::make_unique<Delivery>(std::string(endpoint), "", "");
    if (!delivery->start()) return false;
    const std::lock_guard lock(s.gate);
    s.delivery = std::move(delivery);
    return true;
}

void record(const core::Diagnostic& diagnostic) {
    if (diagnostic.subsystem == "report") return;
    State& s = state();
    const std::lock_guard lock(s.gate);
    if (!s.delivery || (s.server && diagnostic.severity < core::Severity::Error)) return;
    constexpr std::string_view levels[] = {"trace", "info", "warning", "error", "fatal"};
    auto line = std::string(levels[static_cast<unsigned>(diagnostic.severity)]) + " " +
                bounded(diagnostic.subsystem, 64) + ": " + bounded(diagnostic.message, 940);
    if (s.server) {
        s.delivery->issue(diagnostic.severity == core::Severity::Fatal ? "crash" : "error", std::move(line));
        return;
    }
    if (s.tail.size() == 200) s.tail.pop_front();
    s.tail.push_back(std::move(line));
}

void heartbeat() {
    State& s = state();
    const std::lock_guard lock(s.gate);
    if (s.server && s.delivery) s.delivery->heartbeat();
}

std::string submit(const BugReport& report) {
    JAGE_PROFILE_ZONE("report.submit", "player");
    State& s = state();
    const std::lock_guard control(s.control);
    if (!report.confirmed || !s.player || !s.delivery || !category(report.category) ||
        report.text.size() > 8192 || report.text.find_first_not_of(" \r\n\t") == report.text.npos ||
        !std::all_of(report.position.begin(), report.position.end(), [](float v) { return std::isfinite(v); })) return {};
    const auto jpeg = picture(report);
    if (jpeg.empty() && (!report.rgba.empty() || report.width || report.height)) return {};
    core::json::Array log;
    {
        const std::lock_guard lock(s.gate);
        for (const auto& line : s.tail) log.emplace_back(line);
    }
    const std::string id = receipt();
    const auto build = core::game_identity().build;
    const auto& p = report.position;
    core::json::Object machine{{"platform", core::build_platform()}, {"threads", static_cast<int>(platform::hardware_threads())},
                               {"memoryMiB", platform::physical_memory_bytes() >> 20}};
    const auto body = core::json::write_line(core::json::Object{
        {"version", 1}, {"id", id}, {"kind", "bug"}, {"build", build.empty() ? core::version_string() : build},
        {"text", scrub(report.text)}, {"category", report.category}, {"scene", bounded(report.scene, 512)},
        {"position", core::json::Array{static_cast<double>(p[0]), static_cast<double>(p[1]), static_cast<double>(p[2])}}, {"machine", std::move(machine)}, {"jpeg", jpeg}, {"log", std::move(log)}});
    return s.delivery->enqueue(body) ? id : std::string{};
}

std::uint32_t pending_reports() {
    State& s = state();
    const std::lock_guard lock(s.gate);
    return s.delivery ? s.delivery->pending() : 0;
}

}  // namespace jage::telemetry
