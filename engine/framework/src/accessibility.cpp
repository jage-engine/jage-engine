#include "jage/framework/accessibility.hpp"
#include "jage/framework/standard_settings.hpp"
#include "jage/audio/audio.hpp"
#include "jage/core/saturate.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace jage::framework {
namespace {
using namespace jage::core::json;
std::string field(const Value& item, std::string_view name) {
    const auto* v = item.find(name);
    return v && v->type() == Type::String ? v->as_string() : std::string{};
}
bool flag(const Value& item, std::string_view name) {
    const auto* v = item.find(name);
    return v && v->type() == Type::Bool && v->as_bool();
}
template<typename T>
T read(const Settings& s, std::string_view key, T fallback) {
    const auto* row = s.find(key);
    if (row && row->visible) if (auto* value = std::get_if<T>(&row->value)) return *value;
    return fallback;
}
std::string_view selected(const Setting& row) {
    return row.desc.choices[static_cast<std::size_t>(std::get<std::int64_t>(row.value))].value;
}
bool mode(const Settings& s, std::string_view prefix, std::string_view action) {
    const auto* override_row = s.find(std::string(prefix) + "." + std::string(action));
    if (!override_row || !override_row->visible || override_row->desc.kind != SettingKind::Choice) return false;
    const auto choice = selected(*override_row);
    return choice == "global" ? read(s, prefix, false) : choice == "on";
}
}  // namespace

bool StandardSettings::add_accessibility(Settings& registry, const Value& config, std::string& error) {
    int order = 100;
    auto row = [&](std::string key, SettingValue initial) {
        SettingDesc d;
        d.key = std::move(key);
        d.group = d.key.substr(0, d.key.find('.'));
        d.order = ++order;
        d.initial = std::move(initial);
        return d;
    };
    auto toggle = [&](std::string key, bool initial) { return add(registry, row(std::move(key), initial), error); };
    auto percent = [&](std::string key, double initial, double lo, double hi, double step) {
        auto d = row(std::move(key), initial);
        d.kind = SettingKind::Range;
        d.min = lo;
        d.max = hi;
        d.step = step;
        d.unit = "%";
        return add(registry, std::move(d), error);
    };
    auto choice = [&](std::string key, std::initializer_list<std::string> values) {
        auto d = row(std::move(key), std::int64_t{0});
        d.kind = SettingKind::Choice;
        for (const auto& value : values) d.choices.push_back({value, d.key + "." + value});
        return d;
    };
    auto mono = row("audio.mono", false);
    mono.on_apply = [this](const SettingValue& value) { mono_ = std::get<bool>(value); };
    if (!add(registry, std::move(mono), error)) return false;
    const auto channels = options_.mixer ? options_.mixer->mix_channels() : 0u;
    if (channels >= 6) {
        auto speakers = choice("audio.speakers", {"stereo", "5.1"});
        if (channels >= 8) speakers.choices.push_back({"7.1", "audio.speakers.7.1"});
        speakers.initial = static_cast<std::int64_t>(speakers.choices.size() - 1);
        speakers.enabled = [this] { return !mono_; };
        if (!add(registry, std::move(speakers), error)) return false;
    }
    if (!percent("accessibility.text_size", 100, 100, 175, 25) ||
        !add(registry, choice("accessibility.contrast", {"standard", "high", "maximum"}), error) ||
        !add(registry, choice("accessibility.focus", {"off", "marker", "underline"}), error) ||
        !toggle("accessibility.opaque", false) ||
        !percent("display.shake", 100, 0, 100, 5) || !percent("display.bob", 100, 0, 100, 5) ||
        !toggle("display.blur", true) || !percent("display.camera_speed", 100, 10, 200, 5) || !toggle("display.auto_camera", true) ||
        !toggle("subtitles.enabled", true) || !toggle("subtitles.speaker", true) ||
        !percent("subtitles.size", 100, 50, 200, 5) || !percent("subtitles.opacity", 75, 0, 100, 5) ||
        !add(registry, choice("subtitles.color", {"white", "yellow", "cyan", "green", "contrast"}), error) ||
        !add(registry, choice("controls.listen_time", {"unlimited", "5", "10", "30"}), error) ||
        !toggle("subtitles.captions", false) || !toggle("controls.hold_mash", false) || !toggle("controls.toggle_hold", false)) return false;

    auto invalid = [&](std::string_view name) { error = "invalid " + std::string(name) + " declaration"; return false; };
    for (const auto* key : {"difficulty", "signals", "timing"})
        if (const auto* list = config.find(key); list && list->type() != Type::Array) return invalid(key);
    if (const auto* levels = config.find("difficulty")) {
        auto difficulty = choice("game.difficulty", {});
        difficulty.affects_simulation = true;
        for (const auto& level : levels->as_array()) {
            const auto id = field(level, "id"), hint = field(level, "description");
            if (hint.empty()) return invalid("difficulty");
            difficulty.choices.push_back({id, field(level, "label")});
            difficulty.descriptions[id] = hint;
        }
        if (difficulty.choices.size() < 2) return invalid("difficulty");
        if (!add(registry, std::move(difficulty), error)) return false;
    }
    if (const auto* signals = config.find("signals")) {
        for (const auto& signal : signals->as_array()) {
            const auto id = field(signal, "id"), color = field(signal, "color");
            auto d = choice("accessibility.signal." + id, {});
            d.label = field(signal, "label");
            if (id.empty() || d.label.empty() || color.size() != 7 || color.front() != '#' ||
                color.find_first_not_of("0123456789abcdefABCDEF", 1) != color.npos) return invalid("signal");
            d.hint = "jage.signal.hint";
            d.colors = {{"default", color}, {"orange", "#e69f00"}, {"sky", "#56b4e9"}, {"green", "#009e73"},
                {"yellow", "#f0e442"}, {"blue", "#0072b2"}, {"red", "#d55e00"}, {"purple", "#cc79a7"}, {"black", "#000000"}};
            for (const auto* name : {"default", "orange", "sky", "green", "yellow", "blue", "red", "purple", "black"})
                d.choices.push_back({name, std::string("jage.signal.") + name});
            if (!add(registry, std::move(d), error)) return false;
        }
    }
    if (const auto* actions = config.find("timing")) {
        for (const auto& action : actions->as_array()) {
            const auto id = field(action, "id"), label = field(action, "label");
            if (id.empty() || label.empty() || (!flag(action, "mash") && !flag(action, "hold"))) return invalid("timing");
            for (const bool mash : {true, false}) {
                if (!flag(action, mash ? "mash" : "hold")) continue;
                const std::string key = mash ? "controls.hold_mash" : "controls.toggle_hold";
                auto d = choice(key + "." + id, {});
                d.label = label;
                d.hint = key + ".hint";
                d.choices = {{"global", "jage.global"}, {"on", "jage.settings.on"}, {"off", "jage.settings.off"}};
                if (!add(registry, std::move(d), error)) return false;
            }
        }
    }
    return true;
}

std::string_view setting_hint(const Setting& row) {
    if (!row.desc.descriptions.empty()) {
        const auto it = row.desc.descriptions.find(selected(row));
        if (it != row.desc.descriptions.end()) return it->second;
    }
    return row.desc.hint;
}

std::string_view signal_color(const Settings& s, std::string_view id) {
    const auto* row = s.find("accessibility.signal." + std::string(id));
    if (!row || row->desc.colors.empty()) return {};
    const auto it = row->desc.colors.find(row->visible ? selected(*row) : "default");
    return it == row->desc.colors.end() ? std::string_view{} : std::string_view(it->second);
}

Comfort comfort(const Settings& s) {
    return {read(s, "display.shake", 100.0) / 100, read(s, "display.bob", 100.0) / 100,
            read(s, "display.camera_speed", 100.0) / 100, read(s, "display.blur", true),
            read(s, "display.auto_camera", true), read(s, "accessibility.reduced_motion", false)};
}

SubtitleStyle subtitle_style(const Settings& s) {
    constexpr std::string_view colors[] = {"#ffffff", "#ffff00", "#00ffff", "#00ff00", "#ffffff"};
    const auto index = read(s, "subtitles.color", std::int64_t{0});
    return {read(s, "subtitles.enabled", true), read(s, "subtitles.speaker", true), read(s, "subtitles.captions", false),
            read(s, "subtitles.size", 100.0) / 100, index == 4 ? 100 : static_cast<int>(read(s, "subtitles.opacity", 75.0)),
            colors[index >= 0 && index < 5 ? index : 0]};
}

void InputTiming::reset() { *this = {}; }

void InputTiming::sample(const Settings& s, std::string_view action, bool down, bool pressed, double seconds, bool paused) {
    if (paused) {
        held_ = down_ = false;
        fraction_ = 0;
        blocked_ = down;
        return;
    }
    if (blocked_ && !down) blocked_ = false;
    const bool edge = !blocked_ && (pressed || (down && !down_));
    const bool toggle = mode(s, "controls.toggle_hold", action);
    if (toggle != toggle_) held_ = false;
    toggle_ = toggle;
    if (!toggle) held_ = down && !blocked_;
    else if (edge) held_ = !held_;
    const double dt = std::isfinite(seconds) ? std::clamp(seconds, 0.0, 86400.0) : 0;
    time_ += dt;
    while (!history_.empty() && history_.front() < time_ - 10) history_.pop_front();
    if (down_ && down && mode(s, "controls.hold_mash", action)) {
        const double count = fraction_ + dt * 10;
        const int repeats = jage::core::saturate_cast<int>(std::floor(count + 1e-9));
        fraction_ = count - repeats;
        total_ += std::min(repeats, std::numeric_limits<int>::max() - total_);
        for (int i = std::min(repeats, 101); i > 0; --i) history_.push_back(time_ - (i - 1 + fraction_) / 10);
    } else fraction_ = 0;
    if (edge) {
        if (total_ < std::numeric_limits<int>::max()) ++total_;
        history_.push_back(time_);
    }
    down_ = down && !blocked_;
}

int InputTiming::presses(double window) const {
    if (window <= 0) return total_;
    return static_cast<int>(std::ranges::count_if(history_, [&](double stamp) { return stamp >= time_ - std::min(window, 10.0); }));
}
}  // namespace jage::framework
