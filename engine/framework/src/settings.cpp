#include "settings_internal.hpp"
#include "jage/framework/standard_settings.hpp"

#include <algorithm>
#include <cmath>
#include <set>
#include <utility>
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/process.hpp"

namespace jage::framework {
constinit jage::core::Registry<const SettingDesc*> setting_registry{
    "game settings", "framework", [](const SettingDesc* const& d) noexcept -> std::string_view { return d->key; }};

namespace {
bool matches(const std::vector<std::string>& values, std::string_view value) {
    return values.empty() || std::ranges::find(values, value) != values.end();
}

bool available(std::string_view name) {
    using jage::platform::Capability;
    for (unsigned i = 0; i < static_cast<unsigned>(Capability::Count); ++i) {
        const auto cap = static_cast<Capability>(i);
        if (jage::platform::capability_name(cap) == name) return jage::platform::has(cap);
    }
    return false;
}

bool identifier(std::string_view key) {
    return !key.empty() && key.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") == key.npos;
}

bool validate(const SettingDesc& d, std::string& error) {
    if (!identifier(d.key) || !identifier(d.group) || d.key == "controls.bindings") {
        error = "invalid key or group";
        return false;
    }
    if (d.kind == SettingKind::Range && (!std::isfinite(d.min) || !std::isfinite(d.max) || d.min > d.max ||
        !std::isfinite(d.step) || d.step <= 0 || !std::isfinite((d.max - d.min) / d.step))) {
        error = "invalid range or step";
        return false;
    }
    std::set<std::string_view> ids;
    for (const auto& c : d.choices) {
        if (c.value.empty() || c.term.empty() || !ids.insert(c.value).second) {
            error = "each choice needs a unique value and a term";
            return false;
        }
    }
    if (d.kind == SettingKind::Binding && (d.map.empty() || d.action.empty() || d.device.empty() || d.slot < 0)) {
        error = "expected a map, action, device and non-negative slot";
        return false;
    }
    if (d.max_length < 0) { error = "expected a max_length of zero or more"; return false; }
    for (const auto& [profile, value] : d.defaults)
        if (!settings_detail::valid(d, value, error)) return false;
    return settings_detail::valid(d, d.initial, error);
}
}  // namespace

std::string settings_profile() {
    const auto& a = jage::platform::adapter();
    std::string deck;
    if (a.handheld_mode || (jage::platform::get_env("SteamDeck", deck) && deck == "1")) return "handheld";
    if (a.console) return "console";
    if (a.platform == jage::platform::PlatformId::IOS || a.platform == jage::platform::PlatformId::Android) return "phone";
    return "desktop";
}

bool settings_detail::valid(const SettingDesc& d, const SettingValue& v, std::string& error) {
    switch (d.kind) {
    case SettingKind::Bool:
        if (std::holds_alternative<bool>(v)) return true;
        error = "expected true or false";
        break;
    case SettingKind::Choice:
        if (const auto* i = std::get_if<std::int64_t>(&v); i && *i >= 0 && static_cast<std::size_t>(*i) < d.choices.size()) return true;
        error = "unknown choice";
        break;
    case SettingKind::Range:
        if (const auto* n = std::get_if<double>(&v); n && std::isfinite(*n) && *n >= d.min && *n <= d.max) {
            const double index = (*n - d.min) / d.step;
            if (std::abs(index - std::round(index)) <= 1e-8) return true;
            error = "value is off the step grid";
        } else error = "value outside range";
        break;
    case SettingKind::Binding:
        if (const auto* text = std::get_if<std::string>(&v); text && control(d.device, *text)) return true;
        error = "unknown control for " + d.device;
        break;
    case SettingKind::Text:
        if (const auto* text = std::get_if<std::string>(&v); text && std::ranges::none_of(*text, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; })) return true;
        error = "expected one line of text";
        break;
    }
    return false;
}

bool settings_detail::parse(const SettingDesc& d, std::string_view text, SettingValue& out, std::string& error) {
    switch (d.kind) {
    case SettingKind::Bool:
        if (text != "true" && text != "false") { error = "expected true or false"; return false; }
        out = text == "true";
        break;
    case SettingKind::Choice:
        out = static_cast<std::int64_t>(std::ranges::find(d.choices, text, &SettingChoice::value) - d.choices.begin());
        break;
    case SettingKind::Range: {
        double n = 0;
        if (!jage::core::json::read_number(text, n)) { error = "expected a finite number"; return false; }
        out = n;
        break;
    }
    case SettingKind::Binding: case SettingKind::Text: out = std::string(text); break;
    }
    return valid(d, out, error);
}

std::string setting_text(const SettingDesc& d, const SettingValue& v) {
    if (const auto* b = std::get_if<bool>(&v)) return *b ? "true" : "false";
    if (const auto* i = std::get_if<std::int64_t>(&v)) return d.choices[static_cast<std::size_t>(*i)].value;
    if (const auto* n = std::get_if<double>(&v)) return jage::core::json::shortest_number(*n);
    return std::get<std::string>(v);
}

Settings::Settings(std::string profile, std::string product)
    : profile_(std::move(profile)), product_(std::move(product)) {}

bool Settings::add(SettingDesc d, std::string source, std::string& error) {
    if (const auto* existing = find(d.key)) {
        error = "duplicate setting " + d.key + " in " + existing->source + " and " + source;
        return false;
    }
    if (!validate(d, error)) { error = source + ": " + d.key + ": " + error; return false; }
    if (d.kind == SettingKind::Binding) {
        for (const auto& [key, r] : entries_) {
            const auto& b = r.desc;
            if (b.kind == SettingKind::Binding && b.map == d.map && b.action == d.action && b.slot == d.slot) {
                error = "duplicate binding slot in " + key + " and " + d.key;
                return false;
            }
        }
    }
    if (d.label.empty()) d.label = d.key;
    if (d.hint.empty()) d.hint = d.key + ".hint";
    if (auto it = d.defaults.find(profile_); it != d.defaults.end()) d.initial = it->second;
    auto& row = entries_[d.key];
    row.source = std::move(source);
    row.visible = !d.hidden && matches(d.profiles, profile_) && matches(d.platforms, jage::platform::platform_name(jage::platform::adapter().platform))
                  && std::ranges::all_of(d.capabilities, available);
    row.value = row.applied = d.initial;
    row.desc = std::move(d);
    if (loaded_) {
        if (product_.empty()) read(row);
        else jage::platform::with_preferences(product_, [&] { read(row); return 0; });
    }
    return true;
}

const Setting* Settings::find(std::string_view key) const {
    const auto it = entries_.find(key);
    return it == entries_.end() ? nullptr : &it->second;
}

const SettingValue* Settings::get(std::string_view key) const {
    const auto* row = find(key);
    return row ? &row->value : nullptr;
}

bool Settings::visible(std::string_view key) const {
    const auto* row = find(key);
    return row && row->visible;
}

std::vector<const Setting*> Settings::rows(bool include_hidden) const {
    std::vector<const Setting*> out;
    for (const auto& [key, row] : entries_)
        if (include_hidden || row.visible) out.push_back(&row);
    std::ranges::sort(out, {}, [](const Setting* r) { return std::tie(r->desc.group, r->desc.order, r->desc.key); });
    return out;
}

void Settings::commit(Setting& row) {
    row.applied = row.value;
    if (row.desc.affects_simulation) simulation_[row.desc.key] = setting_text(row.desc, row.applied);
    if (row.desc.restore && !row.chosen) row.desc.restore();
    else if (row.desc.on_apply) row.desc.on_apply(row.applied);
    if (applied_) applied_(row.desc.key);
}

bool Settings::replayed(const Setting& row) const { return replay_ && row.desc.affects_simulation; }

void Settings::read(Setting& row, bool report) {
    if (!row.visible || !row.desc.quality_key.empty()) return;
    const auto& d = row.desc;
    std::optional<std::string> text;
    if (replayed(row)) {
        if (auto it = replay_->find(d.key); it != replay_->end()) text = it->second;
    } else if (d.kind == SettingKind::Binding) text = settings_detail::binding(d);
    else text = jage::platform::preference("settings/" + d.key);
    row.value = d.initial;
    const bool had_choice = row.chosen;
    row.chosen = row.dirty = false;
    if (text) {
        std::string error;
        const auto saved = d.adapt_saved ? d.adapt_saved(*text) : *text;
        if (settings_detail::parse(d, saved, row.value, error)) {
            row.chosen = static_cast<bool>(d.restore);
        } else {
            if (report) jage::core::emit(jage::core::Severity::Warning, "framework", d.key + ": " + error + ", using default");
            row.value = d.initial;
        }
        row.dirty = row.value == d.initial && !replayed(row) && !row.chosen;
    }
    if (d.restore && !row.chosen && !had_choice) row.applied = row.value;
    else commit(row);
}

void Settings::load(const SettingTexts* replay) {
    JAGE_PROFILE_ZONE("framework.settings", "framework");
    simulation_.clear();
    if (replay) replay_ = *replay;
    else replay_.reset();
    loaded_ = true;
    auto all = [&] {
        for (auto& [key, row] : entries_) read(row);
        return 0;
    };
    if (product_.empty()) all();
    else jage::platform::with_preferences(product_, all);
    if (standard_) {
        standard_->sync_quality(*this);
        standard_->present(*this, true);
        standard_->apply_audio(*this);
    }
}

bool Settings::save() {
    if (product_.empty()) return write_preferences();
    return jage::platform::with_preferences(product_, [&] { return write_preferences() ? 1 : 0; }) == 1;
}

bool Settings::write_preferences() {
    bool write = false;
    for (const auto& [key, row] : entries_) {
        if (!row.dirty || replayed(row) || previous_.contains(key) || !row.desc.quality_key.empty()) continue;
        write = true;
        if (row.desc.kind == SettingKind::Binding) {
            if (!settings_detail::store_binding(row)) return false;
            continue;
        }
        const auto& v = row.desc.apply == Apply::OnConfirm ? row.applied : row.value;
        if (v == row.desc.initial && !row.chosen) jage::platform::delete_preference("settings/" + key);
        else jage::platform::set_preference("settings/" + key, setting_text(row.desc, v));
    }
    if (write && !jage::platform::save_preferences()) return false;
    for (auto& [key, row] : entries_) row.dirty = false;
    return true;
}

void Settings::change(Setting& row, SettingValue value) {
    if (value == row.value) return;
    row.value = std::move(value);
    if (row.desc.apply != Apply::OnConfirm) row.dirty = true;
    if (row.desc.apply == Apply::Live) commit(row);
    if (standard_ && row.desc.group == "audio") standard_->apply_audio(*this);
    notify(row.desc);
}

void Settings::notify(const SettingDesc& d) {
    const auto listeners = listeners_;
    for (const auto& [filter, fn] : listeners)
        if (filter.empty() || filter == d.key || filter == d.group) fn(d.key);
}

bool Settings::set_value(std::string_view key, SettingValue value, std::string& error) {
    return assign(key, std::move(value), error);
}

bool Settings::reset_value(std::string_view key, std::string& error) {
    return assign(key, std::nullopt, error);
}

bool Settings::assign(std::string_view key, std::optional<SettingValue> input, std::string& error) {
    auto it = entries_.find(key);
    if (it == entries_.end()) { error = "unknown setting"; return false; }
    auto& row = it->second;
    if (!row.visible) { error = "hidden on this profile"; return false; }
    if (replayed(row)) { error = "recorded simulation setting"; return false; }
    auto value = input ? std::move(*input) : row.desc.initial;
    if (!settings_detail::valid(row.desc, value, error)) return false;
    if (row.desc.restore && row.chosen != input.has_value()) {
        row.chosen = input.has_value();
        if (row.value == value) {
            row.dirty = true;
            commit(row);
            notify(row.desc);
            return true;
        }
    }
    if (standard_ && !row.desc.quality_key.empty()) {
        if (!standard_->write_quality(row, value, input.has_value(), error)) return false;
        standard_->sync_quality(*this);
        return true;
    }
    change(row, std::move(value));
    return true;
}

bool Settings::set(std::string_view key, std::string_view text, std::string& error) {
    const auto* row = find(key);
    if (!row) { error = "unknown setting"; return false; }
    SettingValue v;
    return settings_detail::parse(row->desc, text, v, error) && set_value(key, std::move(v), error);
}

bool Settings::pending() const {
    return std::ranges::any_of(entries_, [](const auto& pair) {
        const auto& row = pair.second;
        return row.desc.apply == Apply::OnConfirm && row.applied != row.value;
    });
}

int Settings::display_seconds() const { return jage::core::saturate_cast<int>(std::ceil(remaining_)); }

void Settings::frame(double seconds) {
    if (standard_) standard_->frame(*this, seconds);
    if (remaining_ <= 0 || !std::isfinite(seconds) || seconds <= 0) return;
    remaining_ = std::max(0.0, remaining_ - seconds);
    if (remaining_ <= 1e-8) undo_display();
}

bool Settings::keep_display() {
    if (previous_.empty()) return false;
    for (const auto& change : previous_) entries_.find(change.first)->second.dirty = true;
    previous_.clear();
    remaining_ = 0;
    return save();
}

void Settings::undo_display() {
    if (previous_.empty()) return;
    remaining_ = 0;
    auto previous = std::exchange(previous_, {});
    for (auto& [key, value] : previous) {
        auto& row = entries_.find(key)->second;
        row.value = std::move(value);
        commit(row);
        notify(row.desc);
    }
    standard_->present(*this, false);
}

bool Settings::apply(std::string_view only) {
    bool display = false;
    for (auto& [key, row] : entries_) {
        if (!only.empty() && key != only) continue;
        if (row.desc.apply != Apply::OnConfirm || row.value == row.applied) continue;
        if (standard_ && (key == "display.mode" || key == "display.resolution")) {
            display = true;
            if (standard_->confirm_display()) {
                previous_.try_emplace(key, row.applied);
                remaining_ = 15;
            }
        }
        row.dirty = true;
        commit(row);
    }
    if (display) standard_->present(*this, false);
    return save();
}

void Settings::revert() {
    undo_display();
    for (auto& [key, row] : entries_)
        if (row.desc.apply == Apply::OnConfirm) change(row, row.applied);
}

void Settings::reset(std::string_view filter) {
    for (auto& [key, row] : entries_)
        if (row.visible && !replayed(row) && (filter.empty() || filter == key || filter == row.desc.group)) {
            std::string error;
            if (!reset_value(key, error)) jage::core::emit(jage::core::Severity::Warning, "framework", error);
        }
}

void Settings::on_changed(std::string filter, Listener listener) { listeners_.emplace_back(std::move(filter), std::move(listener)); }
void Settings::on_applied(Listener listener) { applied_ = std::move(listener); }
void Settings::on_default(Listener listener) { defaulted_ = std::move(listener); }

void Settings::restore_simulation(const SettingTexts* replay) {
    if (replay) replay_ = *replay;
    else replay_.reset();
    for (auto& [key, row] : entries_) {
        if (!row.visible || !row.desc.affects_simulation) continue;
        const auto previous = row.value;
        if (replay) {
            saved_.try_emplace(key, row);
            read(row);
        } else if (auto it = saved_.find(key); it != saved_.end()) {
            row = std::move(it->second);
            simulation_[key] = setting_text(row.desc, row.applied);
            if (row.desc.on_apply) row.desc.on_apply(row.applied);
            if (applied_) applied_(key);
        }
        if (previous != row.value) notify(row.desc);
    }
    if (!replay) saved_.clear();
}
}  // namespace jage::framework
