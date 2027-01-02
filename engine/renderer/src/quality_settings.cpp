// source: own, manual 15 "Quality"
#include "jage/renderer/quality_settings.hpp"

#include <algorithm>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/core/file_format.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/renderer_settings.hpp"

namespace jage::renderer {
namespace {
using core::json::Value;
using core::json::Object;
using core::json::Type;
Value copy(const Value* value) { return value != nullptr ? *value : Value(Object{}); }
constexpr std::string_view kScaleKey = "render.scale", kModeKey = "render.upscaler_mode";

UpscalerMode mode_at_most(UpscalerBackend backend, double wanted) noexcept {
    auto best = UpscalerMode::NativeAa;
    for (const auto mode : {UpscalerMode::NativeAa, UpscalerMode::Quality, UpscalerMode::Balanced, UpscalerMode::Performance}) {
        const double scale = static_cast<double>(upscaler_scale(backend, mode));
        if (scale < 0.5) break;
        best = mode;
        if (scale <= wanted + 1e-6) break;
    }
    return best;
}

bool applies_live_change(ApplyClass apply) noexcept { return apply == ApplyClass::Variant || apply == ApplyClass::Resource; }
}  // namespace

double QualitySettings::picture_scale(const RenderSettings& settings) noexcept {
    return static_cast<double>(settings.upscaler == UpscalerBackend::None ? settings.render_scale : upscaler_scale(settings.upscaler, settings.upscaler_mode));
}

double QualitySettings::TierPicture::at_most(double wanted) const noexcept {
    if (fixed || wanted >= scale) return scale;
    if (upscaler == UpscalerBackend::None) return std::max(0.5, wanted);
    return static_cast<double>(upscaler_scale(upscaler, mode_at_most(upscaler, wanted)));
}

QualitySettings::TierPicture QualitySettings::tier_picture(std::string_view tier) const {
    const auto resolved = resolve_quality(base_request(tier));
    const auto backend = resolved.settings.upscaler;
    const bool native = backend == UpscalerBackend::None;
    const auto source = renderer_key_source(resolved, native ? "render_scale" : "upscaler_mode");
    const bool fixed = is_locked(native ? kScaleKey : kModeKey) || (source != QualitySource::Tier && source != QualitySource::Default);
    return {std::string(tier), picture_scale(resolved.settings), fixed, backend};
}

QualityRequest QualitySettings::base_request(std::string_view tier) const {
    QualityRequest q;
    q.project_settings = &project_; q.profile_settings = &profile_settings_;
    q.profile = profile_; q.family = family_; q.tier = tier; q.platform = platform_;
    q.game_keys = &game_; q.player_keys = &player_; q.command_keys = &command_; q.command_renderer = &command_renderer_;
    q.locked_keys = locks_;
    q.capabilities = has_capabilities_ ? &capabilities_ : nullptr;
    return q;
}

QualityRequest QualitySettings::request(std::string_view tier) const {
    auto q = base_request(tier);
    if (const double scale = run_scale_.value_or(advice_.render_scale); advised_ && scale > 0 && tier == advice_.tier) {
        const auto picture = tier_picture(tier);
        if (picture.fixed) return q;
        advised_keys_ = game_;
        if (picture.upscaler == UpscalerBackend::None) advised_keys_.set(kScaleKey, Value(scale));
        else advised_keys_.set(kModeKey, Value(upscaler_mode_name(mode_at_most(picture.upscaler, scale))));
        q.game_keys = &advised_keys_;
    }
    return q;
}

void QualitySettings::configure(const QualityRequest& q, std::string_view file, std::string_view adapter, bool use_recommendation) {
    project_ = copy(q.project_settings); profile_settings_ = copy(q.profile_settings);
    game_ = copy(q.game_keys); player_ = copy(q.player_keys); command_ = copy(q.command_keys); command_start_ = command_;
    command_renderer_ = copy(q.command_renderer);
    profile_ = q.profile; family_ = q.family; tier_ = q.tier; platform_ = q.platform;
    locks_.assign(q.locked_keys.begin(), q.locked_keys.end());
    file_ = file; adapter_ = adapter; adapter_changed_ = false; warnings_.clear();
    has_capabilities_ = q.capabilities != nullptr;
    if (has_capabilities_) capabilities_ = *q.capabilities;
    advice_ = {};
    kept_advice_ = Value(Object{});
    run_scale_.reset();
    advised_ = false;
    player_tier_.clear();
    saved_profile_ = profile_;
    forced_tier_ = q.tier;
    const QualityTier own = resolve_quality_tier(project_, q.profile_settings, profile_, family_, {});
    project_tier_ = own.name;
    tier_free_ = own.source != TierSource::Project && own.source != TierSource::Profile;
    read();
    if (advice_.pixels > 0 && !tier_free_ && advice_.tier != project_tier_) advice_ = {};  // the project names its tier since
    ended_advice_ = advice_;
    advised_ = use_recommendation && !advice_.tier.empty();
    if (advised_) tier_ = advice_.tier;
    host_tier_ = tier_;
    const bool selected = forced_tier_.empty() && !player_tier_.empty();
    if (selected) tier_ = player_tier_;
    requested_ = resolve_quality(request(tier_));
    if (advised_ || selected) requested_.tier_source = QualitySource::Player;
    asked_tier_.clear();
    live_in_flight_ = false;
    live_request_version_ = 0;
    tier_request_version_ = 0;
    in_flight_tier_version_ = 0;
    start_active();
}

void QualitySettings::start_active() {
    for (const std::string& issue : requested_.issues) warn_once(issue);
    name_unlisted(requested_);
    active_ = requested_;
    for (ResolvedFeature& f : requested_.features) f.active_state = f.state.state;
    published_ = requested_;
    pending_ = false;
    live_change_needed_ = false;
    ++generation_;
}

void QualitySettings::name_unlisted(const QualityResolution& r) const {
    for (const UnlistedFeature& u : settings_without_feature(r))
        warn_once(unlisted_feature_text(u) + (u.list == kProjectFeatureList ? "; the editor's Project Settings add it, as jage edit renderer_features.add type=" + std::string(u.type) + " does"
                                                                            : "; that list replaces the project's, so the entry goes there"),
                  u.chosen ? core::Severity::Warning : core::Severity::Info);
    const Value* list = r.renderer.type() == core::json::Type::Object ? r.renderer.find("features") : nullptr;
    if (list == nullptr || list->type() != core::json::Type::Array) return;
    const auto active = [&](std::string_view name) {
        return std::ranges::any_of(list->as_array(), [&](const Value& f) { const Value* t = f.find("type"); return t != nullptr && t->type() == core::json::Type::String && t->as_string() == name && feature_entry_active(f); });
    };
    for (const std::string& former : feature_types())
        if (const std::string_view name = feature_type_name(former); name != former && active(former) && active(name))
            warn_once(feature_list_path(r) + " lists " + std::string(name) + " and " + former + ", two names of one feature, so it runs twice: take the entry " + former + " out");
}

void QualitySettings::configure_host(const QualityRequest& q, std::string_view file, std::string_view adapter, bool use_recommendation) {
    const Value game = std::move(game_), player = std::move(player_);
    const std::vector<std::string> locks = std::move(locks_);
    const std::string asked = asked_tier_, chosen = player_tier_;
    configure(q, file, adapter, use_recommendation);
    const auto lay = [](const Value& asked_keys, Value& layer, bool live_only) {
        if (asked_keys.type() != Type::Object) return;
        for (const auto& [key, value] : asked_keys.as_object()) {
            const ApplyClass apply = find_render_feature_key(key)->apply;
            if (!live_only || apply == ApplyClass::Frame || applies_live_change(apply)) layer.set(key, value);
        }
    };
    const auto none = [](const Value& keys) { return keys.type() != Type::Object || keys.as_object().empty(); };
    if (none(game) && none(player) && locks.empty() && asked.empty() && chosen.empty()) return;
    for (const std::string& key : locks) if (std::find(locks_.begin(), locks_.end(), key) == locks_.end()) locks_.push_back(key);
    const std::vector<std::string> offered = tiers();
    const bool chooses = !chosen.empty() && std::find(offered.begin(), offered.end(), chosen) != offered.end();
    if (chooses) player_tier_ = chosen;
    if (chooses && forced_tier_.empty()) tier_ = chosen;
    if (!asked.empty() && std::find(offered.begin(), offered.end(), asked) != offered.end()) {
        asked_tier_ = tier_ = asked;
        ++tier_request_version_;
    }
    lay(game, game_, true);
    lay(player, player_, true);
    const QualitySource source = chooses && forced_tier_.empty() ? QualitySource::Player : requested_.tier_source;
    requested_ = resolve_quality(request(tier_));
    if (asked_tier_.empty()) requested_.tier_source = source;
    start_active();
    // a key that applies at a restart waits for one, as it does in the player
    lay(game, game_, false);
    lay(player, player_, false);
    resolve();
}

void QualitySettings::refresh_project(const Value& settings) {
    if (requested_.features.empty()) return;
    project_ = settings;
    const QualityTier own = resolve_quality_tier(project_, &profile_settings_, profile_, family_);
    project_tier_ = own.name;
    tier_free_ = own.source != TierSource::Project && own.source != TierSource::Profile;
    resolve();
}

void QualitySettings::begin_run() {
    run_opens_ = true;
    if (requested_.features.empty()) return;
    const bool ends_player = file_.empty() && (!player_.as_object().empty() || !player_tier_.empty());
    if (ends_player) {
        player_ = Value(Object{});
        player_tier_.clear();
    }
    const std::string own = forced_tier_.empty() && !player_tier_.empty() ? player_tier_ : host_tier_;
    if (!ends_player && tier_ == own && game_.as_object().empty() && locks_.empty() && asked_tier_.empty()) return;
    game_ = Value(Object{});
    locks_.clear();
    asked_tier_.clear();
    tier_ = own;
    tier_request_version_ = in_flight_tier_version_ = 0;
    resolve();
}

std::string QualitySettings::asked() const {
    std::vector<std::string> names = locks_;
    for (const Value* layer : {&game_, &player_})
        if (layer->type() == Type::Object) for (const auto& [key, value] : layer->as_object()) names.push_back(key);
    std::ranges::sort(names);
    names.erase(std::ranges::unique(names).begin(), names.end());
    if (const std::string& tier = asked_tier_.empty() ? player_tier_ : asked_tier_; !tier.empty()) names.push_back("tier " + tier);
    std::string out;
    for (const std::string& name : names) out += (out.empty() ? "" : ", ") + name;
    return out;
}

void QualitySettings::run_opened() {
    if (!std::exchange(run_opens_, false)) return;
    if (live_change_needed_) ++live_request_version_;
}

void QualitySettings::warn_once(std::string_view message, core::Severity severity) const {
    if (std::find(warnings_.begin(), warnings_.end(), message) != warnings_.end()) return;
    warnings_.emplace_back(message);
    core::emit(severity, "quality", message);
}

bool QualitySettings::refuse(std::string message) {
    warn_once(message);
    refusal_ = std::move(message);
    return false;
}

void QualitySettings::read() {
    if (file_.empty() || !platform::exists(file_)) return;
    platform::FileInfo info;
    if (!platform::stat(file_, info) || info.size > kMaxGraphicsFileBytes) {
        warn_once("graphics.json: ignored, larger than " + std::to_string(kMaxGraphicsFileBytes) + " bytes");
        return;
    }
    std::string text;
    Value doc;
    core::json::ParseError error;
    if (!platform::read_text(file_, text) || text.size() > kMaxGraphicsFileBytes || !core::json::parse(text, doc, error)) {
        warn_once("graphics.json: ignored, cannot read settings: " + error.message);
        return;
    }
    const Value* format = doc.find("format"), *version = doc.find("version"), *profile = doc.find("profile"), *adapter = doc.find("adapter");
    const Value* keys = doc.find("keys");
    if (std::string newer; core::newer_format(doc, "jage-graphics", newer)) { warn_once("graphics.json: " + newer); return; }
    if (format == nullptr || format->as_string() != "jage-graphics" || version == nullptr || version->type() != Type::Int || version->as_int() != 1 ||
        profile == nullptr || profile->type() != Type::String || adapter == nullptr || adapter->type() != Type::String || keys == nullptr || keys->type() != Type::Object) {
        warn_once("graphics.json: expected jage-graphics version 1 with profile, adapter and keys");
        return;
    }
    if (adapter_.empty()) adapter_ = adapter->as_string();
    if (profile_.empty() && !has_capabilities_) {
        saved_profile_ = profile->as_string();
        for (const auto& [key, value] : doc.as_object()) if (key.starts_with("recommended_")) kept_advice_.set(key, value);
    }
    if (const auto* selection = doc.find("tier")) {
        const auto offered = tiers();
        if (selection->type() == Type::String && std::find(offered.begin(), offered.end(), selection->as_string()) != offered.end())
            player_tier_ = selection->as_string();
        else warn_once("graphics.json: ignored an unavailable tier");
    }
    adapter_changed_ = !adapter_.empty() && adapter->as_string() != adapter_;
    // a choice made with an earlier measure of the GPU time is no choice: the start measures again
    const Value* measure = doc.find("recommended_measure");
    const bool measured = measure != nullptr && measure->type() == Type::Int && (measure->as_int() == kAdviceMeasure ||
        (measure->as_int() == 3 && !doc.find("recommended_pixels")));  // the manual hardware test
    if (const Value* tier = doc.find("recommended_tier"); tier != nullptr && measured && !adapter_changed_ && profile->as_string() == profile_ && tier->type() == Type::String) {
        const auto offered = tiers();
        if (std::find(offered.begin(), offered.end(), tier->as_string()) != offered.end()) advice_.tier = tier->as_string();
        const Value* scale = doc.find("recommended_scale"), *pixels = doc.find("recommended_pixels"), *lowered = doc.find("recommended_ms");
        if (!advice_.tier.empty() && scale != nullptr && scale->is_number() && scale->as_double() >= 0.5 && scale->as_double() < 1) advice_.render_scale = scale->as_double();
        if (!advice_.tier.empty() && pixels != nullptr && pixels->type() == Type::Int && pixels->as_int() > 0) advice_.pixels = pixels->as_uint();
        if (!advice_.tier.empty() && lowered != nullptr && lowered->is_number() && lowered->as_double() > 0) advice_.lowered_ms = lowered->as_double();
        if (const Value* size = doc.find("recommended_size"); !advice_.tier.empty() && size != nullptr && size->type() == Type::String)
            advice_.size = size->as_string() == "computed" ? Advice::Size::Computed : size->as_string() == "kept" ? Advice::Size::Kept : Advice::Size::Shown;
    }
    if (adapter_changed_) warn_once("graphics.json: graphics adapter changed; saved keys are checked against this device");
    std::size_t ignored = 0;
    std::string first;
    for (const auto& [key, value] : keys->as_object()) {
        std::string why;
        if (validate_quality_value(key, value, why)) {
            const std::string_view now = find_render_feature_key(key)->key;
            if (now != key) warn_once("graphics.json: " + former_render_feature_key_issue(key));
            if (now != key && keys->find(now) != nullptr) continue;  // the new name in the same file wins
            player_.set(now, value);
            continue;
        }
        if (ignored++ == 0) first = std::move(why);
    }
    if (ignored != 0) warn_once("graphics.json: ignored " + std::to_string(ignored) + (ignored == 1 ? " key, " : " keys, the first: ") + first);
}

const ResolvedFeature* QualitySettings::get(std::string_view key) const {
    if (const RenderFeatureKey* descriptor = find_render_feature_key(key); descriptor != nullptr && descriptor->key != key) {
        warn_once(former_render_feature_key_issue(key));
        key = descriptor->key;
    }
    for (const ResolvedFeature& f : requested_.features) if (f.key->key == key) return &f;
    return nullptr;
}

void QualitySettings::resolve() {
    QualityResolution next = resolve_quality(request(tier_));
    for (const std::string& issue : next.issues) warn_once(issue);
    name_unlisted(next);
    bool published_diff = next.tier != published_.tier;
    bool live_diff = next.tier != active_.tier;
    bool live_changed = next.tier != requested_.tier;
    for (std::size_t i = 0; i < next.features.size(); ++i) {
        ResolvedFeature& f = next.features[i];
        f.active_state = active_.features[i].state.state;
        const bool differs = f.state.state != f.active_state;
        const bool live = applies_live_change(f.key->apply);
        f.restart_required = f.key->apply != ApplyClass::Frame && !live && differs;
        if (f.restart_required) f.state.reason += "; applies at restart";
        else if (live && differs) f.state.reason += "; pending live change";
        if (live && differs) live_diff = true;
        const ResolvedFeature& old = requested_.features[i];
        if (live && f.state.state != old.state.state) live_changed = true;
        const ResolvedFeature& pub = published_.features[i];
        const bool explicit_diff = (next.keys.find(f.key->key) != nullptr) != (published_.keys.find(f.key->key) != nullptr);
        published_diff = published_diff || f.state.state != pub.state.state || f.state.source != pub.state.source ||
                         f.state.reason != pub.state.reason || f.restart_required != pub.restart_required || explicit_diff;
    }
    requested_ = std::move(next);
    live_change_needed_ = live_diff;
    if (live_changed) ++live_request_version_;
    pending_ = published_diff;
}

std::vector<std::string> QualitySettings::tiers() const {
    const Value* profile = profile_settings_.type() == Type::Object && !profile_settings_.as_object().empty() ? &profile_settings_ : nullptr;
    return quality_tier_names(project_, profile);
}

QualityResolution QualitySettings::player_defaults(std::string_view tier) const {
    auto q = request(tier.empty() ? std::string_view(tier_) : tier);
    q.player_keys = nullptr;
    return resolve_quality(q);
}

bool QualitySettings::set_player_tier(std::string_view tier) {
    const auto offered = tiers();
    if (std::find(offered.begin(), offered.end(), tier) == offered.end()) return refuse("quality: unavailable player tier");
    if (forced_tier_.empty()) {
        if (!set_tier(tier)) return false;
        asked_tier_.clear();
    }
    player_tier_ = tier;
    return file_.empty() || save();
}

bool QualitySettings::clear_player_tier() {
    if (forced_tier_.empty()) {
        if (!set_tier(default_tier())) return false;
        asked_tier_.clear();
    }
    player_tier_.clear();
    return file_.empty() || save();
}

bool QualitySettings::set_tier(std::string_view tier) {
    const std::vector<std::string> offered = tiers();
    if (std::find(offered.begin(), offered.end(), tier) == offered.end()) {
        std::string list;
        for (const std::string& name : offered) list += (list.empty() ? "" : ", ") + name;
        return refuse("quality: unknown tier '" + std::string(tier) + "', this profile offers: " + list);
    }
    ++tier_request_version_;
    asked_tier_ = std::string(tier);
    if (tier == requested_.tier) return true;
    tier_ = std::string(tier);
    resolve();
    return true;
}

bool QualitySettings::set(std::string_view key, std::string_view state, QualitySource source) {
    if (source != QualitySource::Game && source != QualitySource::Player) return false;
    Value value;
    std::string error;
    if (!quality_value(key, state, value, error)) return refuse(std::move(error));
    if (find_render_feature_key(key)->key != key) warn_once(former_render_feature_key_issue(key));
    key = find_render_feature_key(key)->key;
    Value& layer = source == QualitySource::Player ? player_ : game_;
    if (const Value* previous = layer.find(key); previous != nullptr && core::json::write_line(*previous) == core::json::write_line(value)) return true;
    layer.set(key, std::move(value));
    resolve();
    return source != QualitySource::Player || file_.empty() || save();
}

bool QualitySettings::lock(std::string_view key, bool locked) {
    const RenderFeatureKey* descriptor = find_render_feature_key(key);
    if (descriptor == nullptr || descriptor->sw == SwitchKind::None) return refuse("quality: cannot lock " + std::string(key));
    if (descriptor->key != key) warn_once(former_render_feature_key_issue(key));
    key = descriptor->key;
    const auto it = std::find(locks_.begin(), locks_.end(), key);
    if (locked == (it != locks_.end())) return true;
    if (locked && it == locks_.end()) locks_.emplace_back(key);
    else if (!locked && it != locks_.end()) locks_.erase(it);
    resolve();
    return true;
}

bool QualitySettings::save_recommendation(std::string_view tier) {
    const auto offered = tiers();
    if (std::find(offered.begin(), offered.end(), tier) == offered.end()) return refuse("graphics.json: unknown recommended tier");
    Advice previous = std::move(advice_), ended = std::move(ended_advice_);
    const std::optional<double> drawn = std::exchange(run_scale_, std::nullopt);
    const bool followed = std::exchange(advised_, true);
    ended_advice_ = advice_ = {std::string(tier)};
    if (save()) {
        ++advice_version_;
        return true;
    }
    advised_ = followed;
    advice_ = std::move(previous);
    ended_advice_ = std::move(ended);
    run_scale_ = drawn;
    return false;
}

bool QualitySettings::is_locked(std::string_view key) const noexcept {
    return std::find(locks_.begin(), locks_.end(), key) != locks_.end();
}

bool QualitySettings::save() {
    if (file_.empty()) {
        refusal_ = "graphics.json: no file to save the player's keys to";
        return false;
    }
    Value keys(Object{});
    for (const RenderFeatureKey& key : render_feature_keys()) {
        if (const Value* value = player_.find(key.key)) keys.set(key.key, *value);
    }
    Value doc(Object{{"format", Value("jage-graphics")}, {"version", Value(1)}, {"profile", Value(saved_profile_)},
                           {"adapter", Value(adapter_)}, {"keys", std::move(keys)}});
    // a tier the player picked where a check under way stood keeps the size on screen
    const Advice& ended = !player_tier_.empty() && player_tier_ == advice_.tier ? advice_ : ended_advice_;
    if (!ended.tier.empty()) {
        doc.set("recommended_tier", Value(ended.tier));
        doc.set("recommended_measure", Value(kAdviceMeasure));
    } else if (kept_advice_.type() == Type::Object) {
        for (const auto& [key, value] : kept_advice_.as_object()) doc.set(key, value);
    }
    if (ended.render_scale > 0) doc.set("recommended_scale", Value(ended.render_scale));
    if (ended.pixels > 0) doc.set("recommended_pixels", Value(static_cast<std::int64_t>(ended.pixels)));
    if (ended.lowered_ms > 0) doc.set("recommended_ms", Value(ended.lowered_ms));
    if (ended.size != Advice::Size::Shown) doc.set("recommended_size", Value(ended.size == Advice::Size::Kept ? "kept" : "computed"));
    if (!player_tier_.empty()) doc.set("tier", player_tier_);
    const std::string parent(platform::parent_path(file_));
    if ((!parent.empty() && !platform::create_directories(parent)) || !platform::write_text(file_, core::json::write(doc))) {
        return refuse("graphics.json: could not write " + file_);
    }
    return true;
}

namespace {
Value with_keys(const Value& base, const Value& keys) {
    Value out = base;
    if (keys.type() == Type::Object) for (const auto& [k, v] : keys.as_object()) out.set(k, v);
    return out;
}
}  // namespace

QualityResolution QualitySettings::resolve_change(std::string_view tier, const Value& keys) const {
    QualityRequest q = request(tier);
    const Value command = with_keys(command_start_, keys);
    q.command_keys = &command;
    return resolve_quality(q);
}

void QualitySettings::reconcile_after_commit(const QualityResolution& applied) {
    active_ = applied;
    for (ResolvedFeature& f : active_.features) f.active_state = f.state.state;
    live_in_flight_ = false;
    // what the layers asked since the change was built stays requested: frame keys at the next boundary, live keys in a follow-up change
    QualityResolution next = resolve_quality(request(tier_));
    for (const std::string& issue : next.issues) warn_once(issue);
    bool frame_differs = false;
    bool live_diff = next.tier != active_.tier;
    for (std::size_t i = 0; i < next.features.size(); ++i) {
        ResolvedFeature& f = next.features[i];
        const ResolvedFeature& now = active_.features[i];
        f.active_state = now.state.state;
        const bool differs = f.state.state != now.state.state || f.state.source != now.state.source;
        const bool state_differs = f.state.state != f.active_state;
        const bool live = applies_live_change(f.key->apply);
        f.restart_required = f.key->apply != ApplyClass::Frame && !live && state_differs;
        if (f.restart_required) f.state.reason += "; applies at restart";
        else if (live && state_differs) f.state.reason += "; pending live change";
        if (live && state_differs) live_diff = true;
        frame_differs = frame_differs || (differs && f.key->apply == ApplyClass::Frame);
    }
    requested_ = std::move(next);
    published_ = requested_;
    for (std::size_t i = 0; i < published_.features.size(); ++i) {
        if (published_.features[i].key->apply != ApplyClass::Frame) continue;
        published_.features[i] = active_.features[i];
        if (const Value* ak = active_.keys.find(published_.features[i].key->key)) published_.keys.set(published_.features[i].key->key, *ak);
        else (void)published_.keys.erase(published_.features[i].key->key);
    }
    pending_ = frame_differs;
    live_change_needed_ = live_diff;
    if (live_diff) ++live_request_version_;
    ++generation_;
}

void QualitySettings::commit_change(std::string_view tier, const Value& keys, const QualityResolution& applied) {
    host_tier_ = tier;
    if (!live_in_flight_ || tier_request_version_ == in_flight_tier_version_) {
        tier_ = tier;
        asked_tier_.clear();
    }
    command_ = with_keys(command_start_, keys);
    reconcile_after_commit(applied);
}

void QualitySettings::commit_live_change(const QualityResolution& applied) {
    reconcile_after_commit(applied);
}

bool QualitySettings::unset(std::string_view key, QualitySource source) {
    if (source != QualitySource::Game && source != QualitySource::Player) return false;
    if (const RenderFeatureKey* descriptor = find_render_feature_key(key); descriptor != nullptr && descriptor->key != key) {
        warn_once(former_render_feature_key_issue(key));
        key = descriptor->key;
    }
    Value& layer = source == QualitySource::Player ? player_ : game_;
    if (layer.find(key) == nullptr) return true;
    (void)layer.erase(key);
    resolve();
    return source != QualitySource::Player || file_.empty() || save();
}

namespace {
Value entries_of(const Value& renderer, std::string_view type) {
    core::json::Array out;
    const Value* list = renderer.find("features");
    if (list != nullptr && list->type() == Type::Array) for (const Value& f : list->as_array()) if (is_feature_entry(f, type)) out.push_back(f);
    return Value(std::move(out));
}
}  // namespace

bool QualitySettings::frame_boundary(Renderer* renderer, std::string_view folder) {
    if (!pending_ || run_opens_) return false;
    const Value before = active_.renderer;
    for (std::size_t i = 0; i < requested_.features.size(); ++i) {
        ResolvedFeature& f = requested_.features[i];
        if (f.key->apply != ApplyClass::Frame) continue;
        const bool explicit_key = requested_.keys.find(f.key->key) != nullptr;
        if (f.state.state != active_.features[i].state.state || f.state.source != active_.features[i].state.source ||
            explicit_key != (active_.keys.find(f.key->key) != nullptr)) {
            if (explicit_key || f.key->sw == SwitchKind::Settings || f.key->sw == SwitchKind::FeatureList) {
                Value value;
                std::string error;
                if (quality_value(f.key->key, f.state.state, value, error)) apply_quality_value(active_, *f.key, value, f.state.source);
            } else (void)apply_unnamed_value(active_.settings, f.key->key, nullptr);
            if (!explicit_key) (void)active_.keys.erase(f.key->key);
        }
        active_.features[i] = f;
        f.active_state = f.state.state;
    }
    if (renderer != nullptr) {
        for (const RenderFeatureKey& key : render_feature_keys()) {
            if (key.sw != SwitchKind::FeatureList || !key.feature_setting.empty()) continue;
            const Value old = entries_of(before, key.feature_type), now = entries_of(active_.renderer, key.feature_type);
            if (core::json::write(old) == core::json::write(now)) continue;
            std::string error;
            for (const Value& f : old.as_array())
                if (auto previous = make_feature(f, folder, error); previous != nullptr) (void)renderer->remove_feature(previous->name());
            for (const Value& f : now.as_array()) {
                if (auto next = make_feature(f, folder, error); next != nullptr) renderer->add_feature(std::move(next));
                else warn_once("quality: " + error);
            }
        }
    }
    published_ = requested_;
    pending_ = false;
    ++generation_;
    return true;
}
}  // namespace jage::renderer
