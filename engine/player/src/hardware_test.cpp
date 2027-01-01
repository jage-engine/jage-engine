#include "hardware_test.hpp"
#include "options.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <utility>

#include "jage/assets/http.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/stall_clock.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/camera.hpp"

namespace jage::player::hardware {
namespace {
using core::json::Object;
using core::json::Value;

bool identifier(std::string_view text) {
    return !text.empty() && text.size() <= 64 && text.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == std::string_view::npos;
}

Value distribution(std::vector<double>& values) {
    std::sort(values.begin(), values.end());
    const auto at = [&](unsigned rank) { return values.empty() ? Value{} : Value(percentile(values, rank)); };
    return Object{{"frames", static_cast<std::int64_t>(values.size())}, {"p50_ms", at(50)}, {"p95_ms", at(95)}, {"p99_ms", at(99)}};
}

schema::Quat interpolate(schema::Quat a, schema::Quat b, float t) {
    const float u = 1 - t;
    if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0) t = -t;
    const schema::Quat q{a.x * u + b.x * t, a.y * u + b.y * t, a.z * u + b.z * t, a.w * u + b.w * t};
    const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return {q.x / n, q.y / n, q.z / n, q.w / n};
}
}  // namespace

bool Route::prepare(std::string& error) {
    if (stations.size() < 2 || stations.size() > 128) {
        error = "hardware test needs 2 to 128 enabled JageHardwareStation poses in the scene";
        return false;
    }
    std::sort(stations.begin(), stations.end(), [](const Station& a, const Station& b) { return a.timing.order < b.timing.order; });
    std::vector<core::Vec3d> points;
    bool holds = false;
    for (const Station& s : stations) {
        const auto& t = s.timing;
        if (!points.empty() && stations[points.size() - 1].timing.order == t.order) {
            error = "duplicate JageHardwareStation order " + std::to_string(t.order);
            return false;
        }
        if (!(t.travel_seconds >= 0.01f && t.travel_seconds <= 120 && t.hold_seconds >= 0 && t.hold_seconds <= 120 &&
              t.settle_seconds >= 0 && t.settle_seconds <= 120)) {
            error = "JageHardwareStation times must be in range";
            return false;
        }
        if (!points.empty() && points.back().x == s.point.x && points.back().y == s.point.y && points.back().z == s.point.z) {
            error = "adjacent JageHardwareStation poses need distinct positions";
            return false;
        }
        points.push_back(s.point);
        holds = holds || t.hold_seconds > 0;
    }
    curve = spline::Curve::build(points, false);
    if (!holds || curve.empty()) {
        error = "JageHardwareStation needs distinct points and a positive hold";
        return false;
    }
    return true;
}

scene::Mat4 Route::pose(std::size_t destination, double share) const {
    const std::size_t from = destination == 0 ? 0 : destination - 1;
    const double t = std::clamp(share, 0.0, 1.0);
    const double a = curve.distance_at_segment(from), b = curve.distance_at_segment(destination);
    const core::Vec3d p = curve.evaluate(a + t * (b - a)).position;
    const schema::Quat q = interpolate(stations[from].rotation, stations[destination].rotation, static_cast<float>(t));
    return scene::Mat4::trs({static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)}, q, {1, 1, 1});
}

double percentile(std::span<const double> sorted, unsigned rank) {
    return sorted.empty() ? 0 : sorted[(sorted.size() * rank - 1) / 100];
}

double Samples::cost() const {
    return std::max(percentile(cpu, 95), percentile(gpu, 95));
}

Value Samples::report(std::string_view tier, double budget_ms) {
    Value c = distribution(cpu), g = distribution(gpu);
    return Object{{"tier", tier}, {"cpu", std::move(c)}, {"gpu", std::move(g)}, {"hitches", hitches},
                  {"load_ms", load_ms}, {"peak_bytes", peak}, {"travel_frames", travel_frames}, {"stations", std::move(stops)},
                  {"verdict", cost() <= budget_ms ? "pass" : "slow"}};
}

std::size_t recommend(std::span<const double> costs, double budget_ms) {
    std::size_t choice = 0;
    for (std::size_t i = 1; i < costs.size(); ++i)
        if (costs[i] <= budget_ms || costs[i] < costs[choice]) choice = i;
    return choice;
}

static bool address(std::string_view text) {
    for (int i = 0; i < 4; ++i) {
        unsigned n = 0;
        const auto end = text.data() + text.size();
        const auto [p, ec] = std::from_chars(text.data(), end, n);
        if (ec != std::errc{} || n > 255) return false;
        if (i == 3) return p == end;
        if (p == end || *p != '.') return false;
        text.remove_prefix(static_cast<std::size_t>(p - text.data()) + 1);
    }
    return false;
}

std::string fact(std::string_view text) {
    constexpr std::string_view allowed = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ._()-+,";
    if (text.empty() || text.size() > 120 || text.find_first_not_of(allowed) != std::string_view::npos) return "unknown";
    for (std::size_t pos = 0; pos < text.size();) {
        const auto last = text.find_first_not_of("0123456789.", pos);
        if (address(text.substr(pos, last - pos))) return "unknown";
        if (last == std::string_view::npos) break;
        pos = last + 1;
    }
    unsigned digits = 0;
    for (char c : text) {
        digits = c >= '0' && c <= '9' ? digits + 1 : 0;
        if (digits >= 12) return "unknown";
    }
    return std::string(text);
}

std::string endpoint(const Value& settings) {
    const Value* player = settings.find("player");
    const Value* url = player ? player->find("hardware_test_endpoint") : nullptr;
    if (url == nullptr || url->type() != core::json::Type::String) return {};
    const std::string& text = url->as_string();
    assets::http::Url parsed;
    if (text.size() > 2048 || text.find_first_of("@#") != std::string::npos || !assets::http::parse_url(text, parsed) ||
        (!parsed.secure && !assets::http::is_loopback_host(parsed.host))) return {};
    return text;
}

bool send(const Value& settings, const Value& report) {
    const auto url = endpoint(settings);
    if (url.empty() || report.is_null()) return false;
    assets::http::Options options;
    options.timeout_ms = 3000;
    options.deadline_ns = platform::monotonic_ns() + 5'000'000'000LL;
    options.max_response_bytes = 4096;
    options.headers.push_back({"content-type", "application/json"});
    assets::http::Response response;
    const std::string body = core::json::write(report);
    return assets::http::request("POST", url, {reinterpret_cast<const std::uint8_t*>(body.data()), body.size()}, response, options) &&
           response.status >= 200 && response.status < 300;
}

bool Flight::start(ecs::World& world, std::uint32_t scene_id, std::vector<std::string> tiers, const Value& settings, std::string& error) {
    if (tiers.empty() || tiers.size() > 32 || !std::all_of(tiers.begin(), tiers.end(), identifier)) {
        error = "hardware test needs 1 to 32 tier identifiers of at most 64 letters, digits, underscores or hyphens";
        return false;
    }
    tiers_ = std::move(tiers);
    if (const Value* player = settings.find("player")) {
        if (const Value* fps = player->find("hardware_test_target_fps")) {
            if (!fps->is_number() || !(fps->as_double() >= 1 && fps->as_double() <= 1000)) {
                error = "hardware_test_target_fps must be between 1 and 1000";
                return false;
            }
            budget_ms_ = 1000.0 / fps->as_double();
        }
    }
    ecs::Query query(world, ecs::QueryDesc{{ecs::type_id<spline::JageHardwareStation>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
    for (ecs::ChunkView& chunk : query.chunks()) {
        const auto stops = chunk.get_read<spline::JageHardwareStation>();
        for (std::uint32_t r = 0; r < chunk.count; ++r) {
            if (!chunk.enabled(r)) continue;
            const ecs::Entity entity = chunk.entities()[r];
            const auto* owner = world.get_read<scene::SceneOwner>(entity);
            if (owner && owner->scene != scene_id) continue;
            const scene::Mat4 m = scene::world_matrix(world, entity);
            route_.stations.push_back({stops[r], {static_cast<double>(m.m[12]), static_cast<double>(m.m[13]), static_cast<double>(m.m[14])}, renderer::rotation_of(m)});
            if (route_.stations.size() > 128) return route_.prepare(error);
        }
    }
    if (!route_.prepare(error)) return false;
    const auto cameras = renderer::cameras_in_render_order(world);
    const auto selected = std::find_if(cameras.rbegin(), cameras.rend(), [&](const renderer::CameraEntry& entry) {
        const auto* owner = world.get_read<scene::SceneOwner>(entry.entity);
        return entry.camera.target_texture.id == 0 && (!owner || owner->scene == scene_id);
    });
    if (selected == cameras.rend() && (cameras.empty() || cameras.back().camera.target_texture.id != 0)) {
        error = "hardware test needs a screen camera";
        return false;
    }
    const auto& camera = selected == cameras.rend() ? cameras.back() : *selected;
    camera_ = {camera.camera, route_.pose(0, 1), true, camera.entity.id()};
    return true;
}

void Flight::arrive() {
    elapsed_ = 0;
    waiting_ = stuck_ = 0;
    phase_ = Phase::Settle;
    if (route_.stations[station_].timing.hold_seconds == 0) advance();
}

void Flight::advance() {
    elapsed_ = 0;
    if (station_ + 1 == route_.stations.size()) {
        phase_ = Phase::Drain;
    } else {
        ++station_;
        phase_ = Phase::Travel;
    }
}

void Flight::submitted(std::int64_t start, std::int64_t cpu) {
    start_ = start;
    cpu_ = cpu;
}

void Flight::read_frame(std::int64_t now, const rendergraph::FrameData& frame, bool loaded) {
    const std::int64_t gap = std::max<std::int64_t>(0, now - start_);
    const double seconds = static_cast<double>(gap) / 1e9;
    const double watched = static_cast<double>(platform::StallClock::gap_ns(gap, platform::StallClock::kFramePollNs)) / 1e9;
    start_ = 0;
    samples_.peak = std::max(samples_.peak, platform::resident_bytes());
    if (frame.gpu_frame_ns && std::find(measured_.begin(), measured_.end(), frame.gpu_frame) != measured_.end())
        samples_.gpu.push_back(static_cast<double>(frame.gpu_frame_ns) / 1e6);
    std::erase_if(measured_, [&](auto f) { return f < frame.gpu_pending_from; });
    const auto& t = route_.stations[station_].timing;
    elapsed_ += phase_ == Phase::Change || phase_ == Phase::Settle ? watched : seconds;
    switch (phase_) {
        case Phase::Change:
            samples_.load_ms += seconds * 1000;
            break;
        case Phase::Travel:
            ++samples_.travel_frames;
            if (elapsed_ >= static_cast<double>(t.travel_seconds)) arrive();
            break;
        case Phase::Settle:
            waiting_ += seconds;
            stuck_ += watched;
            samples_.load_ms += seconds * 1000;
            if (!loaded) elapsed_ = 0;
            else if (elapsed_ >= static_cast<double>(t.settle_seconds)) {
                phase_ = Phase::Measure;
                elapsed_ = 0;
                first_sample_ = samples_.cpu.size();
            }
            break;
        case Phase::Measure:
            samples_.cpu.push_back(static_cast<double>(cpu_) / 1e6);
            if (frame.frame >= frame.gpu_pending_from) measured_.push_back(frame.frame);
            if (seconds * 1000 > std::max(50.0, budget_ms_ * 2)) ++samples_.hitches;
            if (elapsed_ >= static_cast<double>(t.hold_seconds)) {
                samples_.stops.emplace_back(Object{{"order", static_cast<std::int64_t>(t.order)}, {"load_ms", waiting_ * 1000},
                                                   {"frames", static_cast<std::int64_t>(samples_.cpu.size() - first_sample_)}});
                advance();
            }
            break;
        case Phase::Drain:
            if (measured_.empty()) {
                reports_.push_back(samples_.report(target(), budget_ms_));
                costs_.push_back(samples_.cost());
                samples_ = {};
                ++index_;
                phase_ = Phase::Change;
                elapsed_ = waiting_ = 0;
                station_ = 0;
            }
            break;
    }
}

bool Flight::next(std::int64_t now, const rendergraph::FrameData& frame,
                  bool active, bool loaded, std::string& error, std::uint64_t made) {
    JAGE_PROFILE_ZONE("player.hardware_test", "player");
    if (phase_ != Phase::Change && !active) {
        error = "hardware test tier changed during the flight";
        return false;
    }
    const auto previous = index_;
    if (start_ != 0) read_frame(now, frame, loaded);
    if (std::exchange(made_, made) != made) stuck_ = 0;
    if (complete()) return true;
    if (phase_ == Phase::Change && active && previous == index_) arrive();
    if ((phase_ == Phase::Change && elapsed_ > 120) || (phase_ == Phase::Settle && stuck_ > 120 + static_cast<double>(route_.stations[station_].timing.settle_seconds))) {
        error = "hardware test timed out waiting for the tier or the station to load";
        return false;
    }
    const auto& timing = route_.stations[station_].timing;
    camera_.world = route_.pose(station_, phase_ == Phase::Travel ? elapsed_ / static_cast<double>(timing.travel_seconds) : 1);
    return true;
}

Value Flight::result(const rhi::Capabilities& caps, std::uint32_t width, std::uint32_t height, double refresh_hz, double startup_ms) {
    std::string cpu = platform::processor_name();
    if (const auto frequency = cpu.find(" @ "); frequency != std::string::npos) cpu.resize(frequency);
    std::string driver = caps.driver_version;
    if (const auto raw = driver.rfind(" ["); raw != std::string::npos) driver.resize(raw);
    Object machine{{"cpu", fact(cpu)}, {"cores", static_cast<int>(platform::hardware_threads())},
                   {"gpu", fact(caps.device_name)}, {"driver", fact(driver)}, {"ram_bytes", platform::physical_memory_bytes()},
                   {"os", fact(platform::os_version())}, {"width", static_cast<int>(width)}, {"height", static_cast<int>(height)}, {"refresh_hz", refresh_hz}};
    return Object{{"format", "jage-hardware-test"}, {"version", 1}, {"machine", std::move(machine)}, {"startup_ms", startup_ms},
                  {"budget_ms", budget_ms_}, {"tiers", std::move(reports_)}, {"recommended", tiers_[recommend(costs_, budget_ms_)]}};
}

double budget_ms(const core::json::Value& settings) noexcept {
    const core::json::Value* player = settings.find("player");
    const core::json::Value* fps = player != nullptr ? player->find("hardware_test_target_fps") : nullptr;
    const double wanted = fps != nullptr && fps->is_number() ? fps->as_double() : 0;
    return 1000.0 / (wanted >= 1 && wanted <= 1000 ? wanted : 60);
}

FirstStart::FirstStart(std::vector<Choice> tiers, const Choice& current, double budget_ms)
    : tiers_(std::move(tiers)), scale_(current.scale), budget_ms_(budget_ms) {
    index_ = static_cast<std::size_t>(std::find_if(tiers_.begin(), tiers_.end(), [&](const Choice& c) { return c.tier == current.tier; }) - tiers_.begin());
}

namespace {
double median_of(std::vector<double>& ms) {
    const auto middle = ms.begin() + static_cast<std::ptrdiff_t>(ms.size() / 2);
    std::nth_element(ms.begin(), middle, ms.end());
    return *middle;
}
}  // namespace

FirstStart::Step FirstStart::next(const rendergraph::FrameData& frame, bool active, bool loaded, bool calm) {
    constexpr std::uint32_t kWarm = 10, kFrames = 31, kFew = 9, kGiveUp = 3600, kBlind = 300;
    constexpr double kFar = 2;  // times the budget
    const auto ns = detail::first_start_gpu_ns(frame.gpu_frame_ns);
    if (loaded && ++waited_ > kGiveUp) return Step::Unknown;
    if (active && loaded && warm_ && last_frame_ == frame.frame) return Step::Measure;
    last_frame_ = frame.frame;
    calm_ = calm ? calm_ + 1 : 0;
    if (!active || !loaded) { warm_ = 0; gpu_.clear(); few_.clear(); return Step::Measure; }
    if (misses_) return lower();
    if (++warm_ <= kWarm) {
        first_sample_ = frame.frame + 1;
        return Step::Measure;
    }
    const auto source = frame.gpu_frame_ns ? frame.gpu_frame : frame.frame;
    if (ns && source >= first_sample_ && source <= frame.frame) {
        timed_ = true;
        gpu_.push_back(static_cast<double>(ns) / 1e6);
        if (calm_ > frame.frame - source) few_.push_back(gpu_.back());
    }
    if (!timed_ && warm_ > kBlind) return Step::Unknown;
    const bool all = gpu_.size() >= kFrames;
    if (!all && few_.size() < kFew) return Step::Measure;
    const double median = median_of(all ? gpu_ : few_);
    if (!all && median <= kFar * budget_ms_) return Step::Measure;
    last_ms_ = median;
    if (first_ms_ == 0) first_ms_ = last_ms_;
    gpu_.clear();
    few_.clear();
    warm_ = 0;
    return last_ms_ <= budget_ms_ ? Step::Done : lower();
}

double FirstStart::fits() const { return std::floor(scale_ * std::sqrt(0.92 * budget_ms_ / last_ms_) * 20 + 1e-6) / 20; }

double FirstStart::fitting() const {
    if (tiers_[index_].fixed || last_ms_ <= 0 || last_ms_ > budget_ms_) return scale_;
    const double larger = std::min(tiers_[index_].scale, fits());
    return larger > scale_ + kSame ? larger : scale_;
}

FirstStart::Step FirstStart::lower() {
    const bool scalable = !tiers_[index_].fixed, misses = std::exchange(misses_, false);
    const double smaller = std::min(std::floor((scale_ - 0.05) * 20 + 1e-6) / 20, fits());
    // not under a size somebody fixed for a tier still to come, which would show a larger picture again
    double least = kSmall;
    for (std::size_t i = 0; i < index_; ++i) if (tiers_[i].fixed) least = std::max(least, tiers_[i].scale);
    // fewer pixels keep the tier's look and need no new shader
    if (scalable && !misses && smaller >= kSmall) scale_ = smaller;
    else if (scalable && !misses && index_ > 0 && scale_ > least + kSame) {
        // the size is quicker there than a tier, also where a frame that is all pixels would still be too slow at it
        misses_ = last_ms_ * (least * least) / (scale_ * scale_) > budget_ms_;
        scale_ = least;
    } else if (index_ > 0) {
        const Choice& below = tiers_[--index_];
        scale_ = below.fixed ? below.scale : std::min(scale_, below.scale);
    } else if (scalable && scale_ > kLowestScale) scale_ = std::max(kLowestScale, smaller);
    else return Step::Done;
    ++lowered_;
    return Step::Lower;
}

renderer::QualitySettings::Advice advice_after(const FirstStart& check, const renderer::QualitySettings::Advice& began, std::string_view own_tier, std::uint64_t pixels, bool before) {
    using Size = renderer::QualitySettings::Advice::Size;
    const FirstStart::Choice shown = check.choice();
    renderer::QualitySettings::Advice advice{shown.tier, check.scaled() ? shown.scale : 0.0, pixels};
    const bool kept = began.size == Size::Kept && began.tier == shown.tier, lowered = check.lowered() || before;
    if (!lowered && shown.tier == own_tier && !check.scaled()) return advice;  // the game as it is
    advice.lowered_ms = check.last_ms();
    if (kept || (lowered && began.size == Size::Computed)) advice.size = Size::Kept;
    else if (const double larger = check.fitting(); lowered && larger > shown.scale) {
        advice.render_scale = larger < check.own_scale() ? larger : 0.0;
        advice.size = Size::Computed;
    }
    return advice;
}
}  // namespace jage::player::hardware
