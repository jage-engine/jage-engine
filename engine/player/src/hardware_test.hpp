#pragma once
#include <cmath>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/quality_settings.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/spline/spline.hpp"

namespace jage::player::hardware {

struct Station {
    spline::JageHardwareStation timing;
    core::Vec3d point;
    schema::Quat rotation;
};

struct Route {
    std::vector<Station> stations;
    spline::Curve curve;
    bool prepare(std::string& error);
    [[nodiscard]] scene::Mat4 pose(std::size_t destination, double share) const;
};

struct Samples {
    std::vector<double> cpu, gpu;
    std::uint64_t peak = 0;
    int hitches = 0, travel_frames = 0;
    double load_ms = 0;
    core::json::Array stops;
    [[nodiscard]] double cost() const;
    [[nodiscard]] core::json::Value report(std::string_view tier, double budget_ms);
};

[[nodiscard]] double percentile(std::span<const double> sorted, unsigned rank);
[[nodiscard]] std::string fact(std::string_view text);
[[nodiscard]] std::size_t recommend(std::span<const double> costs, double budget_ms);
[[nodiscard]] std::string endpoint(const core::json::Value& settings);
[[nodiscard]] bool send(const core::json::Value& settings, const core::json::Value& report);

class Flight {
public:
    bool start(ecs::World& world, std::uint32_t scene_id, std::vector<std::string> tiers, const core::json::Value& settings, std::string& error);
    [[nodiscard]] const std::string& target() const { return tiers_[index_]; }
    [[nodiscard]] bool complete() const { return index_ == tiers_.size(); }
    [[nodiscard]] const renderer::ExtractedCamera& view() const { return camera_; }
    [[nodiscard]] core::json::Value result(const rhi::Capabilities& caps, std::uint32_t width, std::uint32_t height,
                                            double refresh_hz, double startup_ms);
    void submitted(std::int64_t start, std::int64_t cpu);
    bool next(std::int64_t now, const rendergraph::FrameData& frame,
              bool active, bool loaded, std::string& error, std::uint64_t made = 0);  // `made` grows with each step of what the station still makes

private:
    enum class Phase { Change, Travel, Settle, Measure, Drain };
    void arrive();
    void advance();
    void read_frame(std::int64_t now, const rendergraph::FrameData& frame, bool loaded);

    Route route_;
    renderer::ExtractedCamera camera_;
    std::vector<std::string> tiers_;
    core::json::Array reports_;
    std::vector<double> costs_;
    double budget_ms_ = 1000.0 / 60;
    std::size_t index_ = 0, station_ = 0, first_sample_ = 0;
    Phase phase_ = Phase::Change;
    double elapsed_ = 0, waiting_ = 0, stuck_ = 0;  // stuck_: of waiting_, since the last thing made
    std::uint64_t made_ = 0;
    std::int64_t start_ = 0, cpu_ = 0;
    Samples samples_;
    std::vector<std::uint64_t> measured_;
};

// The first start's own choice of the size and the tier: the median GPU time of a few loaded frames, then the next smaller choice while it
// misses the budget. The picture grows only into a tier whose size somebody fixed (manual 26, "The first start's tier").
class FirstStart {
public:
    enum class Step { Measure, Lower, Done, Unknown };
    // A quality tier with the render scale it draws at; `fixed`: somebody chose that scale.
    using Choice = renderer::QualitySettings::TierPicture;
    // `tiers` it may use in increasing order of quality with each one's own scale, `current` what the game draws with now
    FirstStart(std::vector<Choice> tiers, const Choice& current, double budget_ms);
    // Once a frame; Lower and Done answer once each and choice() is what to draw with from there on. Unknown: nothing could be measured.
    // `calm`: nothing was made or loaded for the last frame and its window stood; a frame far over the budget is judged by a few of those.
    [[nodiscard]] Step next(const rendergraph::FrameData& frame, bool active, bool loaded, bool calm = false);
    [[nodiscard]] Choice choice() const { return {tiers_[index_].tier, scale_}; }
    [[nodiscard]] bool matches(const Choice& own, double drawn) const {
        const Choice& c = tiers_[index_];
        return c.tier == own.tier && c.upscaler == own.upscaler && c.fixed == own.fixed && std::abs(drawn - scale_) < kSame;
    }
    [[nodiscard]] bool possible() const { return index_ < tiers_.size() && (index_ > 0 || (!tiers_[index_].fixed && scale_ > kLowestScale)); }
    // the tier a next lowering can come to; empty where choice() has the lowest
    [[nodiscard]] std::string_view below() const { return index_ > 0 && index_ < tiers_.size() ? std::string_view(tiers_[index_ - 1].tier) : std::string_view(); }
    // whether choice() draws at another scale than its tier does by itself
    [[nodiscard]] bool scaled() const { return std::abs(scale_ - tiers_[index_].scale) > kSame; }
    [[nodiscard]] double first_ms() const { return first_ms_; }  // with what the game started with
    [[nodiscard]] double last_ms() const { return last_ms_; }
    [[nodiscard]] bool lowered() const { return lowered_ != 0; }
    [[nodiscard]] double own_scale() const { return tiers_[index_].scale; }  // of the choice's tier
    // The largest size of that tier the last measure says would fit, for a later start; choice()'s own where none larger does.
    [[nodiscard]] double fitting() const;
    [[nodiscard]] bool blind() const { return !timed_; }  // the device gave no GPU time at all
    // whether this machine draws the same picture so much faster than `before` that something else held it back then
    [[nodiscard]] bool recovered(double before) const { return last_ms_ > 0 && last_ms_ < 0.6 * before; }

private:
    static constexpr double kLowestScale = 0.5, kSmall = 0.6;  // below kSmall the next lower tier looks better
    static constexpr double kSame = 1e-4;  // the settings hold a scale as a float
    [[nodiscard]] Step lower();
    [[nodiscard]] double fits() const;  // the size whose cost would fit if a frame were all pixels, in steps of five hundredths
    std::vector<Choice> tiers_;
    std::size_t index_ = 0;
    double scale_ = 1, budget_ms_ = 0, first_ms_ = 0, last_ms_ = 0;
    std::vector<double> gpu_, few_;  // few_: those of gpu_ whose frame was calm
    std::uint32_t warm_ = 0, waited_ = 0, calm_ = 0, lowered_ = 0;
    std::uint64_t last_frame_ = 0, first_sample_ = 0;
    bool timed_ = false, misses_ = false;  // misses_: the size just taken cannot be enough, so the tier follows without a measure
};

// What the check leaves for the next start. `began`: the advice this one began with; `own_tier`: the game's own; `before`: an earlier check of
// this run lowered the picture already.
[[nodiscard]] renderer::QualitySettings::Advice advice_after(const FirstStart& check, const renderer::QualitySettings::Advice& began, std::string_view own_tier, std::uint64_t pixels, bool before = false);

}  // namespace jage::player::hardware
