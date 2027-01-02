#include "jage/framework/standard_settings.hpp"
#include "settings_internal.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <set>
#include <utility>
#include <vector>
#include "jage/platform/display_rate.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/voice.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/renderer/quality_settings.hpp"
#include "jage/text/localization.hpp"

namespace jage::framework {
namespace {
namespace p = jage::platform;
namespace r = jage::renderer;
using namespace jage::core::json;
using p::PlatformId;
using p::WindowMode;

SettingDesc row(std::string key, int order, SettingValue initial) {
    SettingDesc d;
    d.key = std::move(key);
    d.group = d.key.substr(0, d.key.find('.'));
    d.order = order;
    d.initial = std::move(initial);
    return d;
}

SettingDesc range(std::string key, int order, double initial, double lo, double hi, double step) {
    auto d = row(std::move(key), order, initial);
    d.kind = SettingKind::Range;
    d.min = lo;
    d.max = hi;
    d.step = step;
    return d;
}

SettingDesc choice(std::string key, int order, const std::vector<std::string>& values, std::string_view initial) {
    auto d = row(std::move(key), order, std::int64_t{0});
    d.kind = SettingKind::Choice;
    for (const auto& value : values) {
        if (value == initial) d.initial = static_cast<std::int64_t>(d.choices.size());
        d.choices.push_back({value, d.key + "." + value});
    }
    return d;
}

std::string selected(const Setting& setting) { return setting_text(setting.desc, setting.applied); }

bool desktop(PlatformId id) {
    return id == PlatformId::Windows || id == PlatformId::Linux || id == PlatformId::MacOS;
}

void read_languages(std::string_view project, jage::text::LocalizationManager& manager) {
    p::ResolvedRoot root{std::string(project)};
    std::vector<p::FileInfo> children;
    std::string folder, error;
    if (!root.inside("localization", folder, error)) return;
    if (!p::list_if_there(folder, children)) jage::core::emit(jage::core::Severity::Warning, "framework", folder + " cannot be read to its end: a language of the settings may be missing");
    std::vector<std::string> folders{folder};
    for (const auto& child : children)
        if (child.directory && !child.link) folders.push_back(p::join(folder, child.name));
    std::sort(folders.begin(), folders.end());
    for (const auto& path : folders) {
        if (!p::exists(p::join(path, "source.json"))) continue;
        auto source = std::make_shared<jage::text::LocalizationSource>();
        if (source->load(path, error)) manager.add_source(std::move(source));
        else jage::core::emit(jage::core::Severity::Warning, "framework", error);
    }
    manager.select_initial_language();
}

bool decode_value(const SettingDesc& d, const Value& value, SettingValue& result, std::string& error) {
    auto text = value.type() == Type::String ? value.as_string() : write_line(value);
    if (value.type() != Type::String) text.pop_back();  // the writer ends its line
    return settings_detail::parse(d, text, result, error);
}
}  // namespace

StandardSettings::StandardSettings(StandardOptions options)
    : options_(std::move(options)), baseline_rate_(p::target_frame_rate()), baseline_sync_(p::vsync_count()) {}
StandardSettings::~StandardSettings() = default;

bool StandardSettings::configure(std::string_view json, Value& config, std::string& error) {
    ParseError issue;
    if (!options_.project.empty()) {
        p::ResolvedRoot root(options_.project);
        Value project;
        std::string path, file;
        if (!root.inside("project.json", path, error) || !p::read_text(path, file) || !parse(file, project, issue)) {
            error = "cannot read project.json";
            return false;
        }
        if (const auto* settings = project.find("settings")) project_settings_ = *settings;
        if (const auto* player = project_settings_.find("player")) {
            auto dimension = [player](const char* name, std::uint32_t& result) {
                const auto* v = player->find(name);
                if (v && v->type() == Type::Int && v->as_int() > 0 && std::in_range<std::uint32_t>(v->as_int()))
                    result = static_cast<std::uint32_t>(v->as_int());
            };
            dimension("default_width", options_.width);
            dimension("default_height", options_.height);
        }
        if (options_.offline) {
            if (const auto* quality = project_settings_.find("quality")) {
                const auto* levels = quality->find("levels");
                const auto* defaults = quality->find("platform_default");
                const auto* index = defaults ? defaults->find("Standalone") : nullptr;
                if (!index) index = quality->find("current");
                const auto level = index ? index->as_uint() : 0;
                if (levels && levels->type() == Type::Array && level < levels->as_array().size()) {
                    const auto* count = levels->as_array()[static_cast<std::size_t>(level)].find("vsync_count");
                    if (count && count->type() == Type::Int && count->as_uint() <= 4) baseline_sync_ = static_cast<int>(count->as_uint());
                }
            }
        }
    }
    if (!json.empty() && !parse(json, config, issue)) { error = "invalid settings JSON: " + issue.message; return false; }
    if (const auto* overrides = config.find("standard")) {
        if (overrides->type() != Type::Object) { error = "expected standard settings by key"; return false; }
        overrides_ = *overrides;
    }
    return true;
}

bool StandardSettings::add(Settings& registry, SettingDesc d, std::string& error) {
    if (const auto* change = overrides_.find(d.key)) {
        if (change->find("default") || (change->find("defaults") && change->find("defaults")->find(registry.profile_)))
            d.restore = {};
        auto invalid = [&] { error = "invalid standard override for " + d.key + (error.empty() ? "" : ": " + error); return false; };
        if (change->type() != Type::Object) return invalid();
        for (const auto& [field, value] : change->as_object()) {
            if (field == "hidden" && value.type() == Type::Bool) d.hidden = value.as_bool();
            else if (field == "order" && value.type() == Type::Int && std::in_range<int>(value.as_int()))
                d.order = static_cast<int>(value.as_int());
            else if (field == "default" && d.quality_key.empty()) {
                if (!decode_value(d, value, d.initial, error)) return invalid();
            } else if (field == "defaults" && d.quality_key.empty() && value.type() == Type::Object) {
                for (const auto& [profile, initial] : value.as_object())
                    if (!decode_value(d, initial, d.defaults[profile], error)) return invalid();
            } else return invalid();
        }
    }
    return registry.add(std::move(d), "standard", error);
}

bool StandardSettings::add_display(Settings& registry, std::string& error) {
    const auto id = options_.platform;
    if (!desktop(id) || registry.profile_ != "desktop") return true;
    std::vector<std::string> modes{"windowed", "fullscreen"};
    if (id != PlatformId::Linux) modes.push_back("maximized");
    if (id == PlatformId::Windows) modes.push_back("exclusive");
    auto mode = choice("display.mode", 10, modes, "windowed");
    mode.apply = Apply::OnConfirm;
    if (!add(registry, std::move(mode), error)) return false;
    auto size = [](std::uint32_t w, std::uint32_t h) { return std::to_string(w) + "x" + std::to_string(h); };
    const auto baseline = size(options_.width, options_.height);
    std::vector<std::string> sizes;
    if (options_.window)
        for (const auto& item : p::display_resolutions(options_.window)) {
            const auto value = size(item.width, item.height);
            if (std::ranges::find(sizes, value) == sizes.end()) sizes.push_back(value);
        }
    if (sizes.empty()) sizes = {"1280x720", "1600x900", "1920x1080", "2560x1440", "3840x2160"};
    if (std::ranges::find(sizes, baseline) == sizes.end()) sizes.push_back(baseline);
    auto resolution = choice("display.resolution", 20, sizes, baseline);
    resolution.apply = Apply::OnConfirm;
    return add(registry, std::move(resolution), error);
}

bool StandardSettings::open_window(std::string_view json, std::string& error) {
    Value config;
    Settings early;
    if (!configure(json, config, error) || !add_display(early, error)) return false;
    for (auto& item : early.entries_) early.read(item.second, false);
    present(early, true);
    return true;
}

void StandardSettings::present(const Settings& registry, bool startup) {
    if (options_.offline) return;
    const auto* mode = registry.find("display.mode");
    const auto* size = registry.find("display.resolution");
    const bool has_mode = mode && mode->visible;
    const bool has_size = size && size->visible;
    if (!has_mode && !has_size) return;
    DisplayChoice next;
    const auto name = has_mode ? selected(*mode) : "";
    if (!has_mode) next.mode = options_.window ? p::window_mode(options_.window) : current_.mode;
    else if (name == "exclusive") next.mode = WindowMode::ExclusiveFullScreen;
    else if (name == "fullscreen") next.mode = WindowMode::FullScreenWindow;
    else if (name == "maximized") next.mode = WindowMode::Maximized;
    if (has_size && (next.mode == WindowMode::Windowed || next.mode == WindowMode::ExclusiveFullScreen)) {
        const auto text = selected(*size);
        const auto* end = text.data() + text.size();
        const auto result = std::from_chars(text.data(), end, next.width);
        if (result.ptr != end) std::from_chars(result.ptr + 1, end, next.height);
    }
    current_ = next;
    if (startup && (options_.opened || (next.mode == WindowMode::Windowed &&
        (!has_size || (next.width == options_.width && next.height == options_.height))))) return;
    if (options_.editor) return;
    if (options_.window && next.mode == WindowMode::Windowed) {
        const auto monitors = p::displays();
        if (!monitors.empty()) {
            const auto& screen = monitors.front();
            const auto width = static_cast<double>(screen.width) * static_cast<double>(screen.scale);
            const auto height = static_cast<double>(screen.height) * static_cast<double>(screen.scale);
            if (width > 0 && height > 0 && (next.width >= width || next.height >= height)) {
                next.width = jage::core::saturate_cast<std::uint32_t>(width * 0.75);
                next.height = jage::core::saturate_cast<std::uint32_t>(height * 0.75);
            }
        }
    }
    if (options_.display) options_.display(next);
    else if (options_.window) p::set_window_mode(options_.window, next.mode, next.width, next.height);
}

int StandardSettings::hz() const {
    const double rate = options_.refresh ? options_.refresh() : p::display_refresh_hz(options_.window);
    return rate > 0 && rate < 10000 ? jage::core::saturate_cast<int>(std::round(rate)) : 0;
}

void StandardSettings::refresh_rate() {
    if (!follows_display_) return;
    const int value = hz();
    if (value > 0 && value != p::target_frame_rate()) p::set_target_frame_rate(value);
}

void StandardSettings::frame(Settings& registry, double seconds) {
    if (options_.quality && (quality_generation_ != options_.quality->generation() ||
        quality_request_ != options_.quality->live_request_version() || quality_advice_ != options_.quality->advice_version())) sync_quality(registry);
    if (!follows_display_) return;
    elapsed_ += seconds;
    if (elapsed_ >= 1) {
        elapsed_ = 0;
        refresh_rate();
    }
}

bool StandardSettings::install(Settings& registry, std::string_view json, std::string& error) {
    Value config;
    if (!configure(json, config, error) || !add_display(registry, error)) return false;
    const auto id = options_.platform;
    const bool phone = registry.profile_ == "phone" || id == PlatformId::IOS || id == PlatformId::Android;
    const bool web = id == PlatformId::Web && !phone;
    const bool pc = desktop(id) && !phone && registry.profile_ != "console";
    const bool runtime = !options_.offline;
    if (pc || web) {
        auto sync = choice("display.vsync", 30, {"off", "on", "half"}, baseline_sync_ == 0 ? "off" : baseline_sync_ == 1 ? "on" : "half");
        preview_sync_ = baseline_sync_;
        sync.restore = [this, runtime] {
            preview_sync_ = baseline_sync_;
            if (runtime) p::set_vsync_count(baseline_sync_);
        };
        sync.on_apply = [this, runtime](const SettingValue& v) {
            const auto count = static_cast<int>(std::get<std::int64_t>(v));
            preview_sync_ = count;
            if (!runtime) return;
            p::set_vsync_count(count);
        };
        if (!add(registry, std::move(sync), error)) return false;
    }
    if (pc || phone || web) {
        const auto rate = hz();
        std::vector<int> fixed;
        for (int cap : {30, 60, 120, 144})
            if (pc || rate <= 0 || cap <= rate) fixed.push_back(cap);
        auto nearest = [fixed](int target) {
            int best = 0;
            for (int cap : fixed)
                if (!best || std::abs(cap - target) <= std::abs(best - target)) best = cap;
            return best ? std::to_string(best) : std::string("display");
        };
        std::vector<std::string> caps;
        for (int cap : fixed) caps.push_back(std::to_string(cap));
        if (rate > 0) caps.emplace_back("display");
        if (pc) caps.emplace_back("unlimited");
        std::string baseline = pc ? "unlimited" : phone ? "30" : "display";
        if (baseline_rate_ > 0) baseline = nearest(baseline_rate_);
        if (!caps.empty()) {
            auto cap = choice("display.frame_rate", 40, caps, baseline);
            cap.restore = [this, runtime, phone] {
                if (!runtime) return;
                follows_display_ = false;
                if (phone) p::set_vsync_count(baseline_sync_);
                p::set_target_frame_rate(baseline_rate_);
            };
            cap.adapt_saved = [nearest, rate, pc](std::string_view saved) {
                if (saved == "unlimited" && !pc) return rate > 0 ? std::string("display") : nearest(144);
                if (saved == "display" && rate <= 0) return pc ? std::string("unlimited") : nearest(60);
                int fps = 0;
                const auto* end = saved.data() + saved.size();
                const auto parsed = std::from_chars(saved.data(), end, fps);
                if (parsed.ec == std::errc{} && parsed.ptr == end && fps > 0) return nearest(fps);
                return std::string(saved);
            };
            cap.enabled = [phone, this] { return phone || (options_.offline ? preview_sync_ : p::vsync_count()) == 0; };
            cap.on_apply = [this, caps, runtime, phone](const SettingValue& v) {
                if (!runtime) return;
                const auto& text = caps[static_cast<std::size_t>(std::get<std::int64_t>(v))];
                follows_display_ = text == "display";
                if (phone) p::set_vsync_count(0);
                if (follows_display_) refresh_rate();
                else {
                    int value = -1;
                    if (text != "unlimited") std::from_chars(text.data(), text.data() + text.size(), value);
                    p::set_target_frame_rate(value);
                }
            };
            if (!add(registry, std::move(cap), error)) return false;
        }
    }
    auto sensitivity = range("controls.sensitivity", 10, 1, 0.1, 5, 0.1);
    sensitivity.on_apply = [this](const SettingValue& v) { controls_.sensitivity = std::get<double>(v); };
    if (!add(registry, std::move(sensitivity), error)) return false;
    auto toggle = [&](std::string key, int order, bool& sink) {
        auto d = row(std::move(key), order, sink);
        d.on_apply = [&sink](const SettingValue& v) { sink = std::get<bool>(v); };
        return add(registry, std::move(d), error);
    };
    if (!toggle("controls.invert_y", 20, controls_.invert_y) || !toggle("controls.vibration", 30, controls_.vibration) ||
        !toggle("controls.reduce_vibration", 40, controls_.reduce_vibration) ||
        !toggle("accessibility.reduced_motion", 10, reduced_)) return false;

    std::set<std::string> available{"master"};
    if (options_.mixer)
        for (const auto& bus : options_.mixer->buses()) available.insert(bus.id);
    if (!options_.project.empty() && (options_.offline || available.size() == 1))
        for (const auto& bus : jage::audio::project_bus_names(options_.project)) available.insert(bus);
    if (const auto* list = config.find("buses")) {
        if (list->type() != Type::Array) { error = "expected a buses array"; return false; }
        for (const auto& item : list->as_array()) {
            if (!available.erase(item.as_string())) { error = "unknown or duplicate mixer bus " + item.as_string(); return false; }
            buses_.push_back(item.as_string());
        }
    } else {
        for (const auto* id_name : {"master", "music", "effects", "ambience", "voice", "narration", "interface"})
            if (available.contains(id_name)) buses_.emplace_back(id_name);
    }
    int order = 0;
    for (const auto& bus : buses_) {
        auto volume = range("audio.volume." + bus, ++order, 100, 0, 100, 5);
        volume.unit = "%";
        if (!add(registry, std::move(volume), error) || !add(registry, row("audio.mute." + bus, ++order, false), error)) return false;
    }

    if (const auto* chat = config.find("voice_chat")) {
        if (chat->type() != Type::Bool) { error = "expected voice_chat to be a boolean"; return false; }
        if (chat->as_bool() && pc) {
            auto device = choice("audio.chat.device", ++order, {"default"}, "default");
            if (!options_.offline) {
                for (auto& mic : jage::audio::microphones()) {
                    if (mic.id.empty() || mic.id == "default" || std::ranges::find(device.choices, mic.id, &SettingChoice::value) != device.choices.end()) continue;
                    std::replace(mic.name.begin(), mic.name.end(), ',', ' ');
                    device.choices.push_back({mic.id, mic.name.empty() ? mic.id : mic.name});
                }
            }
            if (!add(registry, std::move(device), error) ||
                !add(registry, choice("audio.chat.input", ++order, {"push", "activity"}, "push"), error) ||
                !add(registry, range("audio.chat.threshold", ++order, 2, 0, 100, 1), error) ||
                !add(registry, row("audio.chat.mute", ++order, false), error)) return false;
            for (int i = 1; i <= 4; ++i) {
                auto gain = range("audio.chat.player" + std::to_string(i), ++order, 100, 0, 100, 5);
                gain.unit = "%";
                if (!add(registry, std::move(gain), error) ||
                    !add(registry, row("audio.chat.mute" + std::to_string(i), ++order, false), error)) return false;
            }
        }
    }

    if (!options_.languages && !options_.project.empty()) {
        local_languages_ = std::make_unique<jage::text::LocalizationManager>();
        read_languages(options_.project, *local_languages_);
        options_.languages = local_languages_.get();
    }
    if (auto* manager = options_.languages) {
        std::vector<std::string> codes, names;
        for (const auto& source : manager->sources())
            for (const auto& lang : source->languages) {
                if (!lang.enabled || std::ranges::find(codes, lang.code) != codes.end()) continue;
                codes.push_back(lang.code);
                names.push_back(lang.native_name.empty() ? lang.name : lang.native_name);
            }
        if (!codes.empty()) {
            auto language = choice("language.code", 0, codes, manager->current_language());
            for (std::size_t i = 0; i < names.size(); ++i)
                if (!names[i].empty()) language.choices[i].term = names[i];
            language.on_apply = [manager, codes](const SettingValue& v) {
                const auto& code = codes[static_cast<std::size_t>(std::get<std::int64_t>(v))];
                if (manager->current_language() != code) (void)manager->set_language(code);
            };
            if (!add(registry, std::move(language), error)) return false;
        }
    }
    return add_accessibility(registry, config, error) && add_quality(registry, config, error);
}

void StandardSettings::apply_audio(const Settings& registry) {
    if (!options_.mixer || options_.offline) return;
    if (registry.find("audio.chat.input")) {
        jage::audio::VoiceSettings voice;
        auto get = [&](std::string_view key) {
            const auto* item = registry.find(key);
            return item && item->visible ? item : nullptr;
        };
        if (const auto* item = get("audio.chat.device"); item && selected(*item) != "default") voice.device = selected(*item);
        if (const auto* item = get("audio.chat.input")) voice.activity = selected(*item) == "activity";
        if (const auto* item = get("audio.chat.threshold")) voice.threshold = static_cast<float>(std::get<double>(item->applied) / 100);
        if (const auto* item = get("audio.chat.mute")) voice.mute = std::get<bool>(item->applied);
        for (std::size_t i = 0; i < voice.volume.size(); ++i) {
            const auto seat = std::to_string(i + 1);
            if (const auto* item = get("audio.chat.player" + seat)) voice.volume[i] = static_cast<float>(std::get<double>(item->applied) / 100);
            if (const auto* item = get("audio.chat.mute" + seat)) voice.muted[i] = std::get<bool>(item->applied);
        }
        jage::audio::set_voice_settings(voice);
    }
    const auto* mono = registry.find("audio.mono");
    const auto* speakers = registry.find("audio.speakers");
    if (mono && mono->visible && std::get<bool>(mono->applied)) options_.mixer->set_speaker_channels(1);
    else if (speakers && speakers->visible) {
        const auto mode = selected(*speakers);
        options_.mixer->set_speaker_channels(mode == "7.1" ? 8u : mode == "5.1" ? 6u : 2u);
    } else options_.mixer->set_speaker_channels(0);
    for (const auto& bus : buses_) {
        const auto* volume = registry.find("audio.volume." + bus);
        const auto* mute = registry.find("audio.mute." + bus);
        if (!volume->visible && !mute->visible) continue;
        const bool quiet = mute->visible && std::get<bool>(mute->applied);
        const auto gain = volume->visible ? static_cast<float>(std::get<double>(volume->applied) / 100) : 1.0f;
        const float applied = quiet ? 0.0f : gain;
        if (options_.mixer->user_volume(bus) != applied) options_.mixer->set_user_volume(bus, applied);
    }
}
}  // namespace jage::framework

namespace jage::framework {
namespace {
std::string state_of(const r::QualityResolution& resolution, std::string_view key) {
    for (const auto& feature : resolution.features)
        if (feature.key->key == key) return feature.state.state;
    return {};
}

// a number as a resolved state shows it
std::string state_text(double value) {
    std::string text = write_line(Value(value));
    while (!text.empty() && text.back() == '\n') text.pop_back();
    return text;
}

void add_thickness(SettingDesc& d, float metres) {
    const auto value = state_text(static_cast<double>(metres));
    if (std::ranges::find(d.choices, value, &SettingChoice::value) == d.choices.end())
        d.choices.push_back({value, shortest_number(metres) + " m"});
}

void add_level_ends(SettingDesc& d, const r::QualityResolution& resolution) {
    const auto value = state_of(resolution, d.quality_key);
    if (value.empty() || std::ranges::find(d.choices, value, &SettingChoice::value) != d.choices.end()) return;
    const auto& ends = resolution.settings.shadow_level_ends;
    std::string label;
    for (const double end : ends.inner) {
        if (end == 0) break;
        if (!label.empty()) label += " / ";
        label += shortest_number(end);
    }
    label += ends.shares ? " shares" : " m";
    d.choices.push_back({value, label});
}

// a range shows the step nearest to what the renderer holds
bool state_value(const SettingDesc& d, std::string_view text, SettingValue& out, std::string& error) {
    double n = 0;
    if (d.kind != SettingKind::Range || !read_number(text, n) || !(n >= d.min && n <= d.max)) return settings_detail::parse(d, text, out, error);
    out = std::clamp(d.min + std::round((n - d.min) / d.step) * d.step, d.min, d.max);
    return true;
}

bool quality_desc(const r::RenderFeatureKey& key, const std::string& baseline, int order, SettingDesc& d) {
    const auto name = "graphics." + std::string(key.key);
    const auto bar = key.states.find('|'), dots = key.states.find("..", bar);
    if (key.states == "false|true") d = row(name, order, baseline == "true");
    else if (dots != key.states.npos) {
        // a name and one range behind it, "auto|-2..0": the name, then the range in quarters and the project's own number
        double lo = 0, hi = 0, own = 0;
        if (!read_number(key.states.substr(bar + 1, dots - bar - 1), lo) || !read_number(key.states.substr(dots + 2), hi)) return false;
        std::vector<double> steps;
        for (int i = 0; i <= 4; ++i) steps.push_back(lo + (hi - lo) * i / 4);
        if (read_number(baseline, own) && std::ranges::find(steps, own) == steps.end()) steps.push_back(own);
        std::ranges::sort(steps);
        std::vector<std::string> values{std::string(key.states.substr(0, bar))};
        for (const double step : steps) values.push_back(state_text(step));
        if (std::ranges::find(values, baseline) == values.end()) return false;
        d = choice(name, order, values, baseline);
    } else if (key.states.contains("..")) {
        const auto text = key.states;
        const auto split = text.find("..");
        double lo = 0, hi = 0, initial = 0;
        if (!read_number(text.substr(0, split), lo) || !read_number(text.substr(split + 2), hi) ||
            !read_number(baseline, initial)) return false;
        const bool decimal = text.substr(split + 2).contains('.') || text.substr(0, split).contains('.');
        const double step = key.key == "render.scale" ? 0.05 : decimal ? 0.01 : 1;
        d = range(key.key == "render.scale" ? "display.render_scale" : name, order, initial, lo, hi, step);
        std::string error;
        if (!state_value(d, baseline, d.initial, error)) return false;
    } else {
        std::vector<std::string> values;
        auto rest = key.states;
        while (!rest.empty()) {
            const auto delim = rest.find('|');
            const auto option = rest.substr(0, delim);
            Value parsed;
            std::string error;
            if (r::quality_value(key.key, option, parsed, error)) values.emplace_back(option);
            if (delim == rest.npos) break;
            rest.remove_prefix(delim + 1);
        }
        if (values.empty() || std::ranges::find(values, baseline) == values.end()) return false;
        d = choice(name, order, values, baseline);
    }
    d.quality_key = key.key;
    if (key.apply == r::ApplyClass::Restart || key.apply == r::ApplyClass::Start || key.apply == r::ApplyClass::Bake)
        d.apply = Apply::AtRestart;
    return true;
}
}  // namespace

bool StandardSettings::add_quality(Settings& registry, const Value& config, std::string& error) {
    if (!options_.quality) {
        local_quality_ = std::make_unique<r::QualitySettings>();
        r::QualityRequest q;
        if (project_settings_.type() == Type::Object) q.project_settings = &project_settings_;
        std::string file;
        if (!options_.product.empty()) file = p::join(p::role_data_directory(options_.product), "graphics.json");
        else if (!options_.project.empty() && !options_.editor) file = p::join(p::persistent_data_path(), "graphics.json");
        local_quality_->configure(q, file, {});
        options_.quality = local_quality_.get();
    }
    auto& quality = *options_.quality;
    const auto tiers = quality.tiers();
    auto tier = choice("graphics.tier", 0, tiers, quality.default_tier());
    for (auto& item : tier.choices) item.term = item.value;
    tier.quality_key = "tier";
    if (!add(registry, std::move(tier), error)) return false;
    std::vector<std::string> keys{"render.scale"};
    if (const auto* selected_keys = config.find("quality_keys")) {
        if (selected_keys->type() != Type::Array) { error = "expected a quality_keys array"; return false; }
        for (const auto& key : selected_keys->as_array())
            if (key.as_string() != "render.scale") keys.push_back(key.as_string());
    }
    const auto baseline = quality.player_defaults();
    int order = 50;
    for (const auto& name : keys) {
        const auto* key = r::find_render_feature_key(name);
        SettingDesc d;
        if (name == "ao.thickness" && key) {
            d = choice("graphics." + name, order++, {}, {});
            d.quality_key = name;
            for (float metres : {0.08f, r::kAoThickness, 0.24f}) add_thickness(d, metres);
            for (const auto& t : tiers) add_thickness(d, quality.player_defaults(t).settings.ao_thickness);
            add_thickness(d, baseline.settings.ao_thickness);
            add_thickness(d, quality.requested().settings.ao_thickness);
            if (!settings_detail::parse(d, state_of(baseline, name), d.initial, error)) return false;
        } else if (name == "shadows.level_ends" && key) {
            d = choice("graphics." + name, order++, {"auto"}, "auto");
            d.quality_key = name;
            for (const auto& t : tiers) add_level_ends(d, quality.player_defaults(t));
            add_level_ends(d, baseline);
            add_level_ends(d, quality.requested());
            if (!settings_detail::parse(d, state_of(baseline, name), d.initial, error)) return false;
        } else if (!key || key->key != name || !quality_desc(*key, state_of(baseline, name), order++, d)) {
            error = "unknown or unsupported player quality key " + name;
            return false;
        }
        if (!add(registry, std::move(d), error)) return false;
    }
    return true;
}

bool StandardSettings::write_quality(const Setting& setting, const SettingValue& value, bool picked, std::string& error) {
    auto& quality = *options_.quality;
    const auto& d = setting.desc;
    const auto text = setting_text(d, value);
    const bool ok = d.quality_key == "tier" ? (picked ? quality.set_player_tier(text) : quality.clear_player_tier()) :
        value == d.initial ? quality.unset(d.quality_key, r::QualitySource::Player) :
        quality.set(d.quality_key, text, r::QualitySource::Player);
    if (!ok) error = quality.refusal();
    return ok;
}

void StandardSettings::sync_quality(Settings& registry) {
    quality_generation_ = options_.quality->generation();
    quality_request_ = options_.quality->live_request_version();
    quality_advice_ = options_.quality->advice_version();
    const auto& resolution = options_.quality->requested();
    const auto baseline = options_.quality->player_defaults();
    std::vector<std::string_view> defaulted;
    for (auto& [key, item] : registry.entries_) {
        auto& d = item.desc;
        if (d.quality_key.empty() || !item.visible) continue;
        if (d.quality_key == "ao.thickness") {
            add_thickness(d, baseline.settings.ao_thickness);
            add_thickness(d, resolution.settings.ao_thickness);
        }
        if (d.quality_key == "shadows.level_ends") {
            add_level_ends(d, baseline);
            add_level_ends(d, resolution);
        }
        std::string error;
        SettingValue value;
        if (!state_value(d, d.quality_key == "tier" ? options_.quality->default_tier() : state_of(baseline, d.quality_key), value, error) || d.initial == value) continue;
        d.initial = std::move(value);
        defaulted.push_back(key);
    }
    // a listener may set a row, which comes back in here: every default stands before the first one is called
    for (const std::string_view key : defaulted)
        if (registry.defaulted_) registry.defaulted_(key);
    for (auto& [key, item] : registry.entries_) {
        const auto& d = item.desc;
        if (d.quality_key.empty() || !item.visible) continue;
        std::string error;
        SettingValue value;
        if (!state_value(d, d.quality_key == "tier" ? resolution.tier : state_of(resolution, d.quality_key), value, error)) continue;
        registry.change(item, std::move(value));
        item.dirty = false;
    }
}
}  // namespace jage::framework
