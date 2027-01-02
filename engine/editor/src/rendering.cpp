#include "rendering.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <iterator>
#include <limits>
#include <string_view>
#include <utility>
#include <vector>

#include "edit_step.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/quality_settings.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/upscaler.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/ui/choices.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
using Key = renderer::RenderFeatureKey;
using Resolution = renderer::QualityResolution;

constexpr std::array<std::string_view, 7> groups{"Light", "Shadows", "Reflections", "Edges", "Sharpness and scale", "Post", "Limits"};

bool editable(const Key& key) { return key.sw == renderer::SwitchKind::Settings || !key.feature_setting.empty(); }

const Value* member(const Value* v, std::string_view name) {
    return v != nullptr && v->type() == Type::Object ? v->find(name) : nullptr;
}

const Value* layer(const Value& settings, std::string_view tier) {
    if (tier.empty()) return member(&settings, "renderer");
    return member(member(member(&settings, "quality"), "tiers"), tier);
}

Value* object(Value* parent, std::string_view name) {
    if (parent == nullptr || parent->type() != Type::Object) return nullptr;
    Value* v = parent->find(name);
    if (v == nullptr) return &parent->set(name, Value(Object{}));
    return v->type() == Type::Object ? v : nullptr;
}

Value* writable_layer(Value& settings, std::string_view tier) {
    return tier.empty() ? object(&settings, "renderer") : object(object(object(&settings, "quality"), "tiers"), tier);
}

std::string text(const Value& v) {
    if (v.type() == Type::String) return v.as_string();
    std::string out = core::json::write_line(v);
    if (out.ends_with('\n')) out.pop_back();
    return out;
}

std::string display(std::string_view key, std::string_view state) {
    if (state == "true") return "On";
    if (state == "false") return "Off";
    if (key == "gi.bounce" && state == "vertex") return "Soft (per vertex)";
    if (key == "gi.bounce" && state == "pixel") return "Fine (per pixel)";
    if (state == "fsr") return "FSR";
    if (state == "xess") return "XeSS";
    if (state == "fxaa") return "FXAA";
    if (state == "native_aa") return "Native AA";
    if (state == "hdr10") return "HDR10";
    if (state == "scrgb") return "scRGB";
    if (state == "aces") return "ACES";
    if (state == "hdr" || state == "ldr" || state == "sdr" || state == "cpu" || state == "gpu") {
        std::string out(state);
        for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        return out;
    }
    if (state.starts_with('{')) return std::string(state);
    double number = 0;
    if (state.size() > 9 && state.find('.') != std::string_view::npos && core::json::read_number(state, number) &&
        number >= -static_cast<double>(std::numeric_limits<float>::max()) && number <= static_cast<double>(std::numeric_limits<float>::max()))
        return core::json::shortest_number(static_cast<float>(number));
    std::string out(state);
    std::replace(out.begin(), out.end(), '_', ' ');
    if (!out.empty()) out.front() = static_cast<char>(std::toupper(static_cast<unsigned char>(out.front())));
    return out;
}

std::vector<std::string> split(std::string_view names, char separator) {
    std::vector<std::string> result;
    while (!names.empty()) {
        const auto at = names.find(separator);
        result.emplace_back(names.substr(0, at));
        if (at == std::string_view::npos) break;
        names.remove_prefix(at + 1);
    }
    return result;
}

const renderer::ResolvedFeature* feature(const Resolution& r, std::string_view name) {
    const auto it = std::lower_bound(r.features.begin(), r.features.end(), name, [](const auto& f, std::string_view k) { return f.key->key < k; });
    return it != r.features.end() && it->key->key == name ? &*it : nullptr;
}

struct Need {
    const Key* key;
    std::string state;
    std::string action;
};

// A tier floor is a usable setting, even when the registry calls it the off-state for a cost comparison.
std::string turn_on(const Key& parent, std::string_view state, std::string_view child) {
    if (parent.key == "aa.method") return child != "render.mip_bias" && state != "temporal" ? "temporal" : "";
    if (parent.key == "render.scale") return child == "render.scale_filter" && state == "1" ? "0.75" : "";
    if (parent.key == "render.upscaler") return child == "render.upscaler_mode" && state == "none" ? "fsr" : "";
    if (parent.key == "shadows.filter") return state == "0" || state == "1" ? "2" : "";
    if (parent.key == "shadows.levels") return state == "1" ? "2" : "";
    if (parent.key == "shadows.distance") return state == "0" ? "100" : "";
    if (parent.key == "lights.additional") return state == "disabled" ? "per_pixel" : "";
    if (state == "false") return "true";
    if (state == "0") return "1";
    if (state != "off") return {};
    if (parent.key == "ao.form") return "half";
    if (parent.key == "gi.bounce") return "pixel";
    if (parent.key == "reflections.traced") return "half";
    if (parent.key == "culling.occlusion") return "on";
    return "medium";
}

void requirements(const Key& key, const Resolution& r, std::vector<Need>& needs, std::vector<const Key*>& seen) {
    if (std::find(seen.begin(), seen.end(), &key) != seen.end()) return;
    seen.push_back(&key);
    for (const std::string& name : split(key.depends, ',')) {
        const auto* f = feature(r, name);
        if (f == nullptr || std::find(seen.begin(), seen.end(), f->key) != seen.end()) continue;
        const Key& parent = *f->key;
        if (parent.sw == renderer::SwitchKind::FeatureList) {
            if (f->state.state != "present")
                needs.push_back({&parent, "present", std::string(f->state.state == "absent" ? "Add " : "Enable ") + std::string(parent.feature_type)});
        } else if (parent.sw == renderer::SwitchKind::Settings) {
            std::string value = turn_on(parent, f->state.state, key.key);
            if (!value.empty()) needs.push_back({&parent, value, std::string(parent.label) + " = " + display(parent.key, value)});
            requirements(parent, r, needs, seen);
        }
    }
}

std::vector<Need> requirements(const Key& key, const Resolution& r) {
    std::vector<Need> needs;
    std::vector<const Key*> seen;
    requirements(key, r, needs, seen);
    return needs;
}

std::string_view stored_name(const Key& k, const Value* block) {
    return member(block, k.key) != nullptr ? k.key : k.setting;
}

const Value* entry_value(const Value* block, const Key& k) {
    if (block == nullptr) return nullptr;
    if (k.feature_setting.empty()) return member(block, stored_name(k, block));
    return member(member(renderer::listed_feature(*block, k.feature_type), "settings"), k.feature_setting);
}

std::string value_of(const Value& fields, const Key& k) {
    if (k.key == "aa.fxaa") return fields.find("aa_method")->as_string() == "fxaa" ? "true" : "false";
    if (const Value* v = fields.find(k.setting)) return text(*v);
    return {};
}

std::string tier_label(std::string_view tier) {
    return std::ranges::find(renderer::kQualityTiers, tier) != std::end(renderer::kQualityTiers) ? display({}, tier) : std::string(tier);
}

Resolution resolve(const Value& settings, std::string_view tier) {
    renderer::QualityRequest q;
    q.project_settings = &settings;
    q.tier = tier;
    return renderer::resolve_quality(q);
}

Value inherited(const Value& settings, std::string_view tier, std::string_view selected) {
    std::vector<std::string> issues;
    renderer::RenderSettings base;
    for (const auto& l : renderer::renderer_layers(settings, nullptr, selected)) {
        if (l.layer != renderer::RendererLayer::Tier && (tier.empty() || l.layer != renderer::RendererLayer::Project)) break;
        renderer::render_settings_from_json(l.keys, base, issues);
    }
    return renderer::render_settings_to_json(base);
}

std::string target(const Value& settings, const Resolution& r, std::string_view tier, const Key& key) {
    if (key.sw == renderer::SwitchKind::FeatureList)
        return renderer::feature_list_path(r) == renderer::kProjectFeatureList ? std::string() : r.tier;
    if (tier.empty() && entry_value(layer(settings, r.tier), key) != nullptr) return r.tier;
    return std::string(tier);
}

Value page(const Value& settings, std::string_view tier) {
    const auto names = renderer::quality_tier_names(settings, nullptr);
    const std::string active = renderer::resolve_quality_tier(settings, nullptr, {}, {}).name;
    const std::string selected = tier.empty() ? active : std::string(tier);
    Array tiers, rows;
    std::vector<Resolution> resolved;
    std::size_t current = 0;
    for (const std::string& name : names) {
        if (name == selected) current = resolved.size();
        tiers.emplace_back(name);
        resolved.push_back(resolve(settings, name));
    }
    const Resolution& now = resolved[current];
    const Value* block = layer(settings, tier);
    const Value* project = layer(settings, {});
    const Value defaults = inherited(settings, tier, selected);
    const Value preset = inherited(settings, {}, selected);
    for (std::size_t i = 0; i < now.features.size(); ++i) {
        const auto& f = now.features[i];
        const Key& key = *f.key;
        if (!editable(key)) continue;
        const bool nested = !key.feature_setting.empty();
        const std::string owner = nested ? target(settings, now, tier, key) : std::string(tier);
        const Value* own = entry_value(nested ? layer(settings, owner) : block, key);
        const bool from_project = own != nullptr ? owner.empty() : !nested && !tier.empty() &&
                                  (entry_value(project, key) != nullptr || f.state.source == renderer::QualitySource::Project);
        const std::string_view source = from_project ? "project" : own != nullptr ? "tier" : "engine";
        const std::string source_label = from_project ? "Set in this project" : own != nullptr ? "Set for " + tier_label(owner) : "Engine default";
        const std::string fallback = nested ? "Automatic" : value_of(defaults, key);
        const std::string value = own != nullptr ? text(*own) : nested && f.state.state != "-" ? f.state.state : fallback;
        Object values;
        for (const auto& r : resolved) values.emplace_back(r.tier, Value(r.features[i].state.state));
        Array actions;
        for (const Need& need : requirements(key, now)) {
            const std::string dest = target(settings, now, tier, *need.key);
            actions.emplace_back(need.action + (dest == tier ? "" : " (" + (dest.empty() ? std::string("Project") : tier_label(dest)) + ")"));
        }
        Array choices;
        if (key.states.find('|') != std::string_view::npos && key.states.find("..") == std::string_view::npos)
            for (const std::string& choice : split(key.states, '|')) {
                if (!tier.empty() && renderer::render_feature_state_under_floor(key, choice)) continue;
                choices.emplace_back(Object{{"value", Value(choice)}, {"label", Value(display(key.key, choice))}});
            }
        rows.emplace_back(Object{{"key", Value(key.key)}, {"group", Value(key.group)}, {"label", Value(key.label)}, {"description", Value(key.description)},
                                 {"states", Value(key.states)}, {"choices", Value(std::move(choices))}, {"range", Value(key.range.empty() ? key.states : key.range)},
                                 {"apply", Value(renderer::apply_class_name(key.apply))}, {"note", Value(key.apply_note)}, {"value", Value(value)}, {"default", Value(fallback)},
                                 {"source", Value(source)}, {"source_label", Value(source_label)}, {"preset", Value(nested ? "Automatic" : value_of(preset, key))},
                                 {"owner", Value(owner)}, {"overridden", Value(own != nullptr)}, {"tiers", Value(std::move(values))}, {"needs", Value(std::move(actions))}});
    }
    const auto priority = [](const Value& row) {
        static constexpr std::string_view first[] = {"ao.form", "gi.bounce", "gi.scene_clipmap", "gi.final_gather", "shadows.contact", "shadows.contact_length",
                                                     "shadows.contact_thickness", "aa.method", "render.upscaler", "render.upscaler_mode", "render.scale"};
        return std::find(std::begin(first), std::end(first), row.find("key")->as_string()) - std::begin(first);
    };
    std::stable_sort(rows.begin(), rows.end(), [&](const Value& a, const Value& b) { return priority(a) < priority(b); });
    const Value* chosen = member(member(&settings, "quality"), "default");
    return Value(Object{{"active", Value(active)}, {"default", chosen != nullptr ? *chosen : Value("auto")}, {"tier", Value(tier)}, {"tiers", Value(std::move(tiers))},
                        {"rows", Value(std::move(rows))}});
}

bool known(const Value& settings, std::string_view tier) {
    if (tier.empty()) return true;
    const auto tiers = renderer::quality_tier_names(settings, nullptr);
    return std::find(tiers.begin(), tiers.end(), tier) != tiers.end();
}

void follow_play(Session& s) {
    if (!s.playing() || !s.has_project()) return;
    const auto lock = scripting::bindings::lock_services();
    s.game_quality().refresh_project(s.project()->settings());
}

std::string change_field(Value& settings, std::string_view tier, const Key& key, const Value& value) {
    const Value* before = layer(settings, tier);
    const Value* previous = entry_value(before, key);
    if (previous == nullptr && value.is_null()) return {};
    if (previous != nullptr && text(*previous) == text(value)) return {};
    if (!value.is_null()) {
        std::string error;
        if (!renderer::validate_quality_value(key.key, value, error)) return error;
        if (!tier.empty() && renderer::render_feature_state_under_floor(key, text(value))) return std::string(key.label) + " is below the tier minimum";
    }
    Value* block = writable_layer(settings, tier);
    if (block == nullptr) return "The selected settings must be an object";
    if (!key.feature_setting.empty()) {
        Value* list = block->find("features");
        if (list == nullptr || list->type() != Type::Array) return "Choose the layer that lists " + std::string(key.feature_type);
        const Value* drawn = renderer::listed_feature(*block, key.feature_type);
        if (drawn == nullptr) return "Add " + std::string(key.feature_type) + " first";
        for (Value& entry : list->as_array()) if (&entry == drawn) {
            Value* fields = object(&entry, "settings");
            if (fields == nullptr) return "Feature settings must be an object";
            if (value.is_null()) fields->erase(key.feature_setting);
            else fields->set(key.feature_setting, value);
        }
        return {};
    }
    const std::string_view name = stored_name(key, block);
    if (value.is_null()) { block->erase(name); return {}; }
    if (key.key == "aa.fxaa" && (block->find("aa_method") != nullptr || block->find("aa.method") != nullptr)) return "Choose Anti-aliasing instead of its FXAA alias";
    std::vector<std::string> issues;
    renderer::RenderSettings check;
    renderer::render_settings_from_json(Value(Object{{std::string(key.setting), value}}), check, issues);
    if (!issues.empty()) return issues.front();
    const Value fields = renderer::render_settings_to_json(check);
    if (const Value* stored = fields.find(key.setting); stored != nullptr && stored->is_number() && value.is_number() &&
        static_cast<float>(stored->as_double()) != static_cast<float>(value.as_double())) return std::string(key.label) + " is outside its range";
    block->set(name, value);
    return {};
}

std::string enable_feature(Value& settings, const Resolution& r, const Key& key) {
    const std::string tier = target(settings, r, {}, key);
    Value* block = writable_layer(settings, tier);
    if (block == nullptr) return "The selected settings must be an object";
    Value* list = block->find("features");
    if (list == nullptr) list = &block->set("features", Value(Array{}));
    if (list->type() != Type::Array) return "Renderer features must be a list";
    for (Value& entry : list->as_array()) if (renderer::is_feature_entry(entry, key.feature_type)) {
        entry.set("active", Value(true));
        return {};
    }
    Value entry(Object{{"type", Value(key.feature_type)}});
    std::string error;
    if (renderer::make_feature(entry, {}, error) == nullptr) return error.empty() ? "Feature needs settings" : error;
    list->as_array().push_back(std::move(entry));
    return {};
}

CommandResult rendering_set(Session& s, const CommandArgs& a) {
    const std::string name = a.str("key"), tier = a.str("tier");
    const bool reset = a.flag("reset"), enable = a.flag("enable");
    const Value* input = a.get("value");
    if (reset ? enable || input != nullptr : !enable && input == nullptr) return CommandResult::fail("Supply a value, enable prerequisites, or reset the setting");
    EditStep step(s, "Set " + name);
    Value& settings = step.project();
    if (!known(settings, tier)) return CommandResult::fail("Unknown quality tier " + tier);
    const Value before = settings;
    if (settings.is_null()) settings = Value(Object{});
    if (name == "quality.default") {
        const std::string choice = a.str("value");
        if (enable || !tier.empty() || (!reset && (choice.empty() || (choice != "auto" && !known(settings, choice))))) return CommandResult::fail("Choose a project quality tier or auto");
        Value* quality = object(&settings, "quality");
        if (quality == nullptr) return CommandResult::fail("Project quality must be an object");
        if (reset || choice == "auto") {
            if (member(member(&before, "quality"), "default") == nullptr) settings = before;
            else quality->erase("default");
        } else quality->set("default", Value(choice));
    } else {
        const Key* key = renderer::find_render_feature_key(name);
        if (key == nullptr || !editable(*key) || key->key != name) return CommandResult::fail("Unknown rendering setting " + name);
        if (input != nullptr || reset) {
            Value value;
            std::string error;
            if (input != nullptr) {
                if (input->type() == Type::String) {
                    if (!renderer::quality_value(name, input->as_string(), value, error)) return CommandResult::fail(error);
                } else if (input->is_null()) return CommandResult::fail("Use reset to remove a setting");
                else value = *input;
            }
            if (!reset && entry_value(layer(settings, tier), *key) == nullptr && key->feature_setting.empty()) {
                const std::string selected = tier.empty() ? renderer::resolve_quality_tier(settings, nullptr, {}, {}).name : tier;
                const Value base = inherited(settings, tier, selected);
                if (const Value* v = base.find(key->setting); v != nullptr && v->type() == value.type() && text(*v) == text(value)) value = {};
            }
            if (const std::string why = change_field(settings, tier, *key, value); !why.empty()) return CommandResult::fail(why);
        }
        if (enable) {
            const Resolution now = resolve(settings, tier);
            for (const Need& need : requirements(*key, now)) {
                if (need.key->sw == renderer::SwitchKind::FeatureList) {
                    if (const std::string why = enable_feature(settings, now, *need.key); !why.empty()) return CommandResult::fail(why);
                } else {
                    Value value;
                    std::string error;
                    if (!renderer::quality_value(need.key->key, need.state, value, error)) return CommandResult::fail(error);
                    const std::string owner = target(settings, now, tier, *need.key);
                    if (const std::string why = change_field(settings, owner, *need.key, value); !why.empty()) return CommandResult::fail(why);
                }
            }
        }
    }
    const bool changed = core::json::write(before) != core::json::write(settings);
    if (changed) {
        const auto old = renderer::quality_issues(before, nullptr);
        for (const auto& issue : renderer::quality_issues(settings, nullptr)) if (std::find(old.begin(), old.end(), issue) == old.end()) return CommandResult::fail(issue);
        step.follow([](Session& in, bool) { follow_play(in); });
        std::string error;
        if (!step.done(error)) return CommandResult::fail(error);
        s.renderer_features_changed();
        follow_play(s);
        s.touch("project");
    }
    CommandResult result = CommandResult::success(Value(Object{{"changed", Value(changed)}, {"key", Value(name)}, {"tier", Value(tier)}}));
    result.no_step = !changed;
    if (changed) result.value.set("save", s.project_save_result());
    return result;
}

Value upscaler(Session& s) {
    if (!s.game_hosted) return {};
    player::Host* host = game_view(s).host();
    if (host == nullptr || host->renderer() == nullptr) return {};
    const renderer::UpscalerStatus& status = host->renderer()->upscaler_status();
    std::string reason = status.reason;
    const auto lock = scripting::bindings::lock_services();
    for (const auto& [name, why] : s.game_quality().active().lacking)
        if (name == "render.upscaler" && !why.empty() && reason.find(why) == std::string::npos) reason = why + (reason.empty() ? "" : ". " + reason);
    return Value(Object{{"active", Value(renderer::upscaler_name(status.active))}, {"requested", Value(renderer::upscaler_name(status.requested))},
                        {"reason", Value(reason)}, {"preparing", Value(status.preparing)}});
}

CommandResult rendering_list(Session& s, const CommandArgs& a) {
    const Value& settings = s.project()->settings();
    if (!known(settings, a.str("tier"))) return CommandResult::fail("Unknown quality tier");
    Value answer = page(settings, a.str("tier"));
    answer.set("upscaler", upscaler(s));
    if (s.playing()) {
        const auto lock = scripting::bindings::lock_services();
        const Resolution& active = s.game_quality().active();
        for (Value& row : answer.find("rows")->as_array())
            if (const auto* f = feature(active, row.find("key")->as_string())) row.set("running", Value(f->state.state));
    }
    return CommandResult::success(std::move(answer));
}

constexpr CommandParam kList[] = {{"tier", "string", "inspect this tier's overrides instead of the project layer", false}};
constexpr CommandParam kSet[] = {
    {"key", "string", "a key from rendering.list or quality.default", true},
    {"tier", "string", "edit this tier only, otherwise edit the project", false},
    {"value", "any", "one of the listed states, a number in range, or the sun level boundaries", false},
    {"reset", "bool", "remove the selected override and inherit the default", false},
    {"enable", "bool", "turn on missing prerequisites, with an optional value in the same undo step", false},
};

std::string status_line(Session& s) {
    const Value state = upscaler(s);
    if (state.is_null()) return "Open the Game view to see which upscaler runs.";
    std::string out = "Game view uses " + display({}, state.find("active")->as_string()) + ".";
    if (state.find("preparing")->as_bool()) out += " Preparing the upscaler.";
    if (const std::string& reason = state.find("reason")->as_string(); !reason.empty()) out += " " + reason;
    return out;
}

ui::Element& selector(ui::Element& parent, std::string_view id, std::string_view label, const std::string& choices, std::size_t selected) {
    auto& line = add_child(parent, "VisualElement", "", "jage-row");
    add_child(line, "Label", "", "jage-dim jage-rendering__name", label);
    auto& field = add_child(line, "Dropdown", id, "jage-grow");
    field.set_attribute("choices", choices);
    field.set_selected_index(selected);
    return field;
}

void live_rows(Session& s, ui::Element& root, const Value& data, std::size_t group, std::uint64_t& generation, bool& playing, bool force) {
    if (ui::Element* status = root.find("rendering-status")) {
        const std::string line = status_line(s);
        if (line != status->text()) status->set_text(line);
    }
    if (!force && !playing && !s.playing()) return;
    const auto lock = scripting::bindings::lock_services();
    if (!force && playing && s.playing() && generation == s.game_quality().generation()) return;
    playing = s.playing();
    const Resolution* active = playing ? &s.game_quality().active() : nullptr;
    generation = playing ? s.game_quality().generation() : 0;
    for (const Value& row : data.find("rows")->as_array()) {
        if (row.find("group")->as_string() != groups[group]) continue;
        const std::string& key = row.find("key")->as_string();
        ui::Element* line = root.find("rendering-live-" + key);
        if (line == nullptr) continue;
        const auto* f = active != nullptr ? feature(*active, key) : nullptr;
        const std::string value = f != nullptr ? display(key, f->state.state) : "";
        const bool different = f != nullptr && value != display(key, row.find("value")->as_string());
        line->toggle_class("jage-bar-hidden", !different);
        if (different) line->set_text("The running game uses " + value + ".");
    }
}
}  // namespace

void RenderingPage::submit(Session& s, Panel& panel, Object args) {
    const CommandResult r = s.run("rendering.set", Value(std::move(args)));
    error_ = r.ok ? "" : r.error;
    panel.dirty = true;
}

void RenderingPage::tick(Session& s, ui::Element& root) {
    if (!data_.is_null() && s.has_project()) live_rows(s, root, data_, group_, generation_, playing_, false);
}

void RenderingPage::build(Session& s, ui::Element& root, Panel& panel) {
    const Value& settings = s.project()->settings();
    if (folder_ != s.project_folder()) {
        folder_ = s.project_folder();
        tier_.clear();
        error_.clear();
        data_ = {};
    }
    if (data_.is_null() || revision_ != s.renderer_features_revision() || data_.find("tier")->as_string() != tier_) {
        if (!known(settings, tier_)) tier_.clear();
        data_ = page(settings, tier_);
        revision_ = s.renderer_features_revision();
    }

    const std::string& active = data_.find("active")->as_string();
    std::string defaults, layers;
    ui::append_choice(defaults, "Auto (" + tier_label(active) + ")");
    ui::append_choice(layers, "Project");
    std::vector<std::string> names{""};
    std::size_t chosen = 0, editing = 0;
    for (const Value& t : data_.find("tiers")->as_array()) {
        const std::string& name = t.as_string();
        if (name == data_.find("default")->as_string()) chosen = names.size();
        if (name == tier_) editing = names.size();
        names.push_back(name);
        ui::append_choice(defaults, tier_label(name));
        ui::append_choice(layers, tier_label(name) + (name == active ? " (active)" : ""));
    }
    selector(root, "rendering-default", "Quality tier", defaults, chosen).on_change = [this, &s, &panel, names](ui::Element& e) {
        const auto index = e.selected_index();
        if (index < names.size()) submit(s, panel, {{"key", Value("quality.default")}, {"value", Value(index == 0 ? "auto" : names[index])}});
    };
    selector(root, "rendering-layer", "Edit", layers, editing).on_change = [this, &panel, names](ui::Element& e) {
        if (e.selected_index() < names.size()) tier_ = names[e.selected_index()];
        error_.clear();
        panel.dirty = true;
    };
    std::string sections;
    for (const auto name : groups) ui::append_choice(sections, name);
    selector(root, "rendering-group", "Group", sections, group_).on_change = [this, &panel](ui::Element& e) {
        if (e.selected_index() < groups.size()) group_ = e.selected_index();
        error_.clear();
        panel.dirty = true;
    };
    add_child(root, "Label", "rendering-scale-note", "jage-dim jage-rendering__text jage-rendering__note", "The Scene view uses its own scale. Check scale and upscaling in the Game view.");
    if (!error_.empty()) add_child(root, "Label", "rendering-error", "jage-console--warning jage-rendering__text", error_);
    auto& scroll = add_child(root, "ScrollView", "rendering-scroll-" + std::to_string(group_), "jage-rendering__scroll");
    for (const Value& row : data_.find("rows")->as_array()) {
        if (row.find("group")->as_string() != groups[group_]) continue;
        const std::string& key = row.find("key")->as_string();
        const std::string& value = row.find("value")->as_string();
        const std::string& label = row.find("label")->as_string();
        const std::string& apply = row.find("apply")->as_string();
        auto& card = add_child(scroll, "VisualElement", "rendering-row-" + key, "jage-rendering__row");
        auto& title = add_child(card, "Label", "", "jage-title jage-rendering__text", label);
        title.set_attribute("tooltip", key);
        add_child(card, "Label", "", "jage-rendering__text", row.find("description")->as_string());
        const std::string& owner = row.find("owner")->as_string();
        if (owner != tier_) add_child(card, "Label", "", "jage-dim jage-rendering__text", "Edit the feature list in " + (owner.empty() ? std::string("Project") : tier_label(owner)) + ".");
        const auto commit = [this, &s, &panel, key, tier = tier_, owner](std::string_view action, Value v) {
            submit(s, panel, {{"key", Value(key)}, {"tier", Value(action == "enable" ? tier : owner)}, {std::string(action), std::move(v)}});
        };
        auto& controls = add_child(card, "VisualElement", "", "jage-toolbar");
        const auto& options = row.find("choices")->as_array();
        auto& field = add_child(controls, options.empty() ? "TextField" : "Dropdown", "rendering-field-" + key, "jage-grow");
        field.set_attribute("tooltip", key + " = " + value + " (" + row.find("range")->as_string() + ")");
        if (options.empty()) {
            field.set_attribute("is-delayed", "true");
            field.set_text(value == "auto" ? value : display(key, value));
            field.on_change = [commit](ui::Element& e) { commit("value", Value(e.text())); };
        } else {
            std::string choices;
            std::vector<std::string> values;
            std::size_t selected = options.size();
            for (const auto& option : options) {
                if (option.find("value")->as_string() == value) selected = values.size();
                values.push_back(option.find("value")->as_string());
                ui::append_choice(choices, option.find("label")->as_string());
            }
            if (selected == options.size()) ui::append_choice(choices, display(key, value));
            field.set_attribute("choices", choices);
            field.set_selected_index(selected);
            field.on_change = [commit, values](ui::Element& e) {
                if (e.selected_index() < values.size()) commit("value", Value(values[e.selected_index()]));
            };
        }
        auto& reset = add_child(controls, "Button", "rendering-reset-" + key, "jage-row__button", "Back to default");
        reset.set_enabled(row.find("overridden")->as_bool());
        reset.on_click = [commit](ui::Element&) { commit("reset", Value(true)); };
        std::string info = row.find("source_label")->as_string();
        if (row.find("source")->as_string() != "engine")
            info += owner.empty() ? ". Engine default" : ". Inherited value";
        info += ": ";
        info += display(key, row.find(owner.empty() ? "preset" : "default")->as_string());
        if (options.empty()) {
            std::string range = row.find("range")->as_string();
            if (const auto dots = range.find(".."); dots != std::string::npos) range.replace(dots, 2, " to ");
            info += ". Range: " + range;
        }
        add_child(card, "Label", "rendering-source-" + key, "jage-dim jage-rendering__text", info);
        auto& tiers = add_child(card, "VisualElement", "rendering-tiers-" + key, "jage-rendering__tiers");
        for (const auto& [tier, v] : row.find("tiers")->as_object()) {
            auto& pair = add_child(tiers, "VisualElement", "", "jage-rendering__pair");
            const bool current = tier == active;
            add_child(pair, "Label", "", current ? "jage-rendering__active" : "jage-dim", tier_label(tier) + (current ? " (active)" : ""));
            add_child(pair, "Label", "", "jage-rendering__text", display(key, v.as_string()));
        }
        if (apply == "bake" || apply == "start" || apply == "restart")
            add_child(card, "Label", "rendering-apply-" + key, "jage-console--warning jage-rendering__text",
                      std::string(apply == "bake" ? "Bake again. " : "Restart required. ") + row.find("note")->as_string());
        if (key == "gi.bounce" || key == "gi.scene_clipmap" || key == "gi.final_gather")
            add_child(card, "Label", "", "jage-dim jage-rendering__text", "Requires dynamic GI on the scene's Environment.");
        if (key == "render.upscaler") add_child(card, "Label", "rendering-status", "jage-rendering__text");
        add_child(card, "Label", "rendering-live-" + key, "jage-console--warning jage-rendering__text jage-bar-hidden");
        const auto& needs = row.find("needs")->as_array();
        if (!needs.empty()) {
            std::string list;
            for (const Value& need : needs) list += (list.empty() ? "" : ", ") + need.as_string();
            const bool single = needs.size() == 1 && (list.starts_with("Add ") || list.starts_with("Enable "));
            const std::string requirement = single ? list.substr(list.find(' ') + 1) : list;
            add_child(card, "Label", "rendering-need-" + key, "jage-console--warning jage-rendering__text", "Needs " + requirement + ".");
            auto& fix = add_child(card, "Button", "rendering-enable-" + key, "", single ? list : "Turn on required settings");
            fix.on_click = [commit](ui::Element&) { commit("enable", Value(true)); };
        }
    }
    live_rows(s, root, data_, group_, generation_, playing_, true);
}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("rendering.list", "Rendering", "Project", "", "show the project's rendering settings, defaults, tier values, choices, requirements, running overrides and Game view upscaler", kList, &rendering_list, true, false, false, None);
JAGE_EDITOR_COMMAND("rendering.set", "Set Rendering", "Project", "", "edit or reset one project or tier rendering setting, optionally enabling its prerequisites, and save in one undo step", kSet, &rendering_set, true, false, true, None);
