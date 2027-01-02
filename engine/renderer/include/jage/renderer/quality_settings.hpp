#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/renderer/quality.hpp"

namespace jage::renderer {

inline constexpr std::uint64_t kMaxGraphicsFileBytes = 64 * 1024;  // a larger graphics.json is ignored unread

// One player's requested and active settings; the host serializes access with its services lock.
class QualitySettings {
public:
    void configure(const QualityRequest& request, std::string_view file, std::string_view adapter, bool use_recommendation = false);
    // configure() for the next host of a run that goes on: what the game and the player asked stays, and what changes live is active at once.
    void configure_host(const QualityRequest& request, std::string_view file, std::string_view adapter, bool use_recommendation = false);
    // A new run starts on the project's values: the last one's game keys, locks and tier go, and the player's choices that no file holds.
    // No change starts before run_opened().
    void begin_run();
    // Refresh the project under the current profile, game, player and command line during Play.
    void refresh_project(const core::json::Value& settings);
    void run_opened();
    // Player keys are saved to the file at once; false when that write fails, the key kept in memory (refusal()).
    [[nodiscard]] bool set(std::string_view key, std::string_view state, QualitySource source = QualitySource::Game);
    [[nodiscard]] bool unset(std::string_view key, QualitySource source = QualitySource::Game);
    [[nodiscard]] bool lock(std::string_view key, bool locked = true);
    [[nodiscard]] bool is_locked(std::string_view key) const noexcept;
    [[nodiscard]] bool set_tier(std::string_view tier);
    [[nodiscard]] bool set_player_tier(std::string_view tier);  // the player's pick, saved whichever tier it is
    [[nodiscard]] bool clear_player_tier();                     // no pick: the run draws with default_tier() or its --tier, the next start chooses by itself
    [[nodiscard]] QualityResolution player_defaults(std::string_view tier = {}) const;
    // What nobody's choice gives this run: the tier of its advice, else the project's.
    [[nodiscard]] const std::string& default_tier() const { return advised_ ? advice_.tier : project_tier_; }
    [[nodiscard]] const std::string& project_tier() const { return project_tier_; }
    [[nodiscard]] std::vector<std::string> tiers() const;
    // What this machine runs well, measured, above the tier and below every key of the game and the player: 0 is the tier's own scale, pixels 0 the
    // hardware test, which holds for every size, and lowered_ms the GPU time where the game's own quality was too slow.
    struct Advice {
        // Shown: drawn and measured. Computed: larger than what was drawn, from its measured time, or where a check stood when the player picked its tier. Kept: the start that began at a computed size
        // had to lower it, so no later start computes a larger one for this tier.
        enum class Size : std::uint8_t { Shown, Computed, Kept };
        std::string tier;
        double render_scale = 0;
        std::uint64_t pixels = 0;
        double lowered_ms = 0;
        Size size = Size::Shown;
    };
    // How the GPU time behind a saved advice was measured: a file with another number holds no advice, so the machine is measured again.
    static constexpr int kAdviceMeasure = 4;
    // No command line, player or game code chose the tier: the project's or the engine's default, or an advice.
    [[nodiscard]] bool tier_is_default() const noexcept { return forced_tier_.empty() && player_tier_.empty() && tier_request_version_ == 0; }
    [[nodiscard]] const Advice& advice() const noexcept { return ended_advice_; }  // of the last check that has ended
    // Takes the advice of an ended check for the next resolve_change of its tier. `run_scale`: what this run draws at instead, 0 the tier's own.
    void advise(Advice advice, std::optional<double> run_scale = {}) { ended_advice_ = advice; advice_ = std::move(advice); run_scale_ = run_scale; advised_ = true; ++advice_version_; }
    // The choice of a check still under way: this run draws with it, and advice() stays.
    void advise_meanwhile(Advice advice) { advice_ = std::move(advice); run_scale_.reset(); advised_ = true; ++advice_version_; }
    [[nodiscard]] bool save_recommendation(std::string_view tier);
    struct TierPicture {
        std::string tier;
        double scale = 1;
        bool fixed = false;
        UpscalerBackend upscaler = UpscalerBackend::None;
        [[nodiscard]] double at_most(double wanted) const noexcept;
    };
    [[nodiscard]] static double picture_scale(const RenderSettings& settings) noexcept;
    [[nodiscard]] TierPicture tier_picture(std::string_view tier) const;  // without a recommendation
    [[nodiscard]] double tier_scale(std::string_view tier) const { return tier_picture(tier).scale; }
    [[nodiscard]] bool scale_is_free(std::string_view tier) const { return !tier_picture(tier).fixed; }
    [[nodiscard]] bool tier_is_free() const noexcept { return tier_free_; }  // the project names no default tier
    [[nodiscard]] bool save();
    [[nodiscard]] bool frame_boundary(Renderer* renderer = nullptr, std::string_view project_folder = {});
    // A run-time tier or key change (QualityChange): CLI target over the same layers, or a live request from game/player code.
    [[nodiscard]] QualityResolution resolve_change(std::string_view tier, const core::json::Value& keys) const;
    void commit_change(std::string_view tier, const core::json::Value& keys, const QualityResolution& applied);
    void commit_live_change(const QualityResolution& applied);
    void set_live_in_flight(bool active) noexcept {
        live_in_flight_ = active;
        if (active) in_flight_tier_version_ = tier_request_version_;
    }
    [[nodiscard]] bool live_change_needed() const noexcept { return live_change_needed_ && !run_opens_; }
    [[nodiscard]] bool live_change_pending() const noexcept { return live_change_needed_ || live_in_flight_; }
    [[nodiscard]] bool change_pending() const noexcept { return pending_ || live_change_pending(); }  // what is requested is not all active yet
    [[nodiscard]] std::string asked() const;  // the keys and the tier the run's game and player asked for, "aa.msaa, tier low"; empty: none
    [[nodiscard]] std::uint64_t live_request_version() const noexcept { return live_request_version_; }
    [[nodiscard]] const QualityResolution& requested() const noexcept { return requested_; }
    [[nodiscard]] const QualityResolution& active() const noexcept { return active_; }
    [[nodiscard]] const ResolvedFeature* get(std::string_view key) const;
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
    [[nodiscard]] std::uint64_t advice_version() const noexcept { return advice_version_; }  // each advice taken, whether or not its tier is another
    [[nodiscard]] bool adapter_changed() const noexcept { return adapter_changed_; }
    [[nodiscard]] const std::string& refusal() const noexcept { return refusal_; }  // why the last set, lock, set_tier or save answered false

private:
    [[nodiscard]] QualityRequest base_request(std::string_view tier) const;
    [[nodiscard]] QualityRequest request(std::string_view tier) const;
    void resolve();
    void start_active();
    void reconcile_after_commit(const QualityResolution& applied);
    void read();
    void warn_once(std::string_view message, core::Severity severity = core::Severity::Warning) const;
    void name_unlisted(const QualityResolution& r) const;  // each setting that is on without its renderer feature
    [[nodiscard]] bool refuse(std::string message);
    core::json::Value project_, profile_settings_, game_, player_, command_, command_start_, command_renderer_;
    rhi::Capabilities capabilities_;
    bool has_capabilities_ = false, pending_ = false, adapter_changed_ = false, live_change_needed_ = false, live_in_flight_ = false;
    bool run_opens_ = false;               // between begin_run and run_opened
    std::string asked_tier_, host_tier_;   // the running game's SetTier, and the tier without the game's and the player's
    std::string player_tier_, project_tier_, forced_tier_, saved_profile_;
    std::string profile_, family_, tier_, platform_, file_, adapter_, refusal_;
    Advice advice_, ended_advice_;     // advice_: what this run draws with, also of a check under way
    core::json::Value kept_advice_;    // the file's recommended_* members where no game runs: no advice of this run, save() writes them back
    std::optional<double> run_scale_;  // of this run, where the saved advice holds another size for the next start
    bool advised_ = false;  // this run follows the advice
    bool tier_free_ = true;
    mutable core::json::Value advised_keys_;
    std::vector<std::string> locks_;
    mutable std::vector<std::string> warnings_;
    QualityResolution requested_, active_, published_;
    std::uint64_t generation_ = 0, advice_version_ = 0, live_request_version_ = 0, tier_request_version_ = 0, in_flight_tier_version_ = 0;
};

// What `jage quality report` resolves, shared with the Python surface (manual 20, "Render settings").
struct QualityReportOptions {
    std::string project, profile, family, platform, settings_file, device_class, limit_profile;
    std::optional<std::string> tier;
    core::json::Value keys = core::json::Value(core::json::Object{});  // --set: the command line's keys
};
// Opens the project, checks the keys and the options and configures `settings`; 0, else 1 (the project) or 2 (an option) with the refusal.
[[nodiscard]] int configure_quality_report(const QualityReportOptions& options, QualitySettings& settings, std::vector<std::string>& notes, std::string& error);
// The report's request over `options`; its pointers are unset, the report reads only the names.
[[nodiscard]] QualityRequest quality_report_request(const QualityReportOptions& options) noexcept;
}  // namespace jage::renderer
