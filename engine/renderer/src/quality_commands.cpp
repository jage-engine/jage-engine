#include "jage/core/command_part.hpp"
// source: own, manual 15 "Quality"
#include <cstdio>
#include <span>
#include <string>
#include <string_view>

#include "jage/rhi/device_class.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/quality_settings.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/scene/project.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::renderer {
namespace {

bool flag(std::span<const std::string_view> args, std::string_view name) {
    for (const std::string_view a : args) if (a == name) return true;
    return false;
}

int quality_report(std::span<const std::string_view> args) {
    QualityReportOptions o;
    bool have_project = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--profile" || args[i] == "--platform-family" || args[i] == "--tier" || args[i] == "--platform" || args[i] == "--settings" || args[i] == "--set" ||
            args[i] == "--device-class" || args[i] == "--limit-profile") {
            if (i + 1 >= args.size() || args[i + 1].starts_with("--")) { core::emit(core::Severity::Error, "renderer", "quality report: " + std::string(args[i]) + " needs a value"); return 2; }
            const std::string_view arg = args[i], value = args[++i];
            if (arg == "--profile" && o.profile.empty()) o.profile = value;
            else if (arg == "--platform-family" && o.family.empty()) o.family = value;
            else if (arg == "--tier" && !o.tier.has_value()) o.tier = std::string(value);
            else if (arg == "--platform" && o.platform.empty()) o.platform = value;
            else if (arg == "--settings" && o.settings_file.empty()) o.settings_file = value;
            else if (arg == "--device-class" && o.device_class.empty()) o.device_class = value;
            else if (arg == "--limit-profile" && o.limit_profile.empty()) o.limit_profile = value;
            if (arg != "--set") continue;
            const std::size_t equal = value.find('=');
            core::json::Value state;
            std::string error;
            if (equal == std::string_view::npos || equal == 0 || equal + 1 == value.size()) error = "quality report: --set takes key=value";
            else if (quality_value(value.substr(0, equal), value.substr(equal + 1), state, error)) o.keys.set(value.substr(0, equal), std::move(state));
            if (!error.empty()) { core::emit(core::Severity::Error, "renderer", error); return 2; }
            continue;
        }
        if (args[i] == "--json") continue;
        if (args[i].starts_with("--")) { core::emit(core::Severity::Error, "renderer", "quality report: unknown option " + std::string(args[i])); return 2; }
        if (have_project) { core::emit(core::Severity::Error, "renderer", "quality report: one project folder"); return 2; }
        have_project = true;
        o.project = args[i];
    }
    QualitySettings settings;
    std::vector<std::string> notes;
    std::string error;
    if (const int code = configure_quality_report(o, settings, notes, error); code != 0) {
        core::emit(core::Severity::Error, "renderer", error);
        return code;
    }
    QualityResolution r = settings.requested();
    r.issues.insert(r.issues.end(), notes.begin(), notes.end());
    const QualityRequest q = quality_report_request(o);
    const std::string out = flag(args, "--json") ? core::json::write(quality_report_json(r, q)) : quality_report_text(r, q);
    std::fwrite(out.data(), 1, out.size(), stdout);
    return 0;
}

// A ground whose layers have a depth and lies flat all the same: the key that says so (manual 42, "Relief").
void name_flat_ground(const scene::Project& project, const core::json::Value* profile, const QualityResolution& r, std::vector<std::string>& notes) {
    const RenderSettings& s = r.settings;
    bool mobile = false;
    for (const ResolvedFeature& f : r.features) mobile |= f.key->key == "shaders.profile" && shaders::profile_rules(f.state.state).low_variant;
    const char* why = !s.terrain_layers ? "terrain.layers is false" : !s.terrain_lod ? "terrain.lod is false" : mobile ? "the mobile shaders (shaders.profile) draw no relief"
        : !s.terrain_relief && s.terrain_relief_detail == 0 ? "terrain.relief is false and terrain.relief_detail is 0; one of them is enough" : nullptr;
    if (why == nullptr || !project.resolved_root()) return;
    const core::json::Value* table = nullptr;
    for (const core::json::Value* settings : {&project.settings(), profile}) {
        const core::json::Value* v = settings;
        for (const char* key : {"streaming", "client", "terrain_layers"}) v = v != nullptr && v->type() == core::json::Type::Object ? v->find(key) : nullptr;
        if (v != nullptr && v->type() == core::json::Type::String) table = v;
    }
    std::string path, text, error;
    core::json::Value doc;
    core::json::ParseError parse_error;
    if (table == nullptr || !project.resolved_root()->inside(table->as_string(), path, error) || !platform::read_text(path, text) || !core::json::parse(text, doc, parse_error)) return;
    const core::json::Value* layers = doc.type() == core::json::Type::Object ? doc.find("layers") : nullptr;
    int deep = 0;
    if (layers != nullptr && layers->type() == core::json::Type::Array) for (const core::json::Value& l : layers->as_array()) {
        const core::json::Value* d = l.type() == core::json::Type::Object ? l.find("depth") : nullptr;
        deep += d != nullptr && d->is_number() && d->as_double() > 0 ? 1 : 0;
    }
    if (deep > 0) notes.push_back(table->as_string() + ": layers with a depth: " + std::to_string(deep) + ", and they lie flat: " + why);
}

int cmd_quality(std::span<const std::string_view> args) {
    if (!args.empty() && args[0] == "report") return quality_report(args.subspan(1));
    if (const auto part = core::command_part("quality", args)) return part(args);
    core::emit(core::Severity::Error, "renderer", "quality: report expected");
    return 2;
}


}  // namespace

QualityRequest quality_report_request(const QualityReportOptions& o) noexcept {
    QualityRequest q;
    q.profile = o.profile;
    q.family = o.family;
    q.tier = o.tier.has_value() ? std::string_view(*o.tier) : std::string_view();
    q.platform = o.platform;
    return q;
}

int configure_quality_report(const QualityReportOptions& o, QualitySettings& settings, std::vector<std::string>& notes, std::string& error) {
    if (o.keys.type() != core::json::Type::Object) { error = "quality report: the keys are an object of key and state"; return 2; }
    for (const auto& [key, value] : o.keys.as_object()) if (!validate_quality_value(key, value, error)) return 2;
    scene::Project project;
    if (!o.project.empty() && !project.open(o.project, error)) { error = "quality report: " + error; return 1; }
    if (o.tier.has_value() && (o.tier->empty() || *o.tier == "auto")) { error = "quality report: --tier takes a quality tier: low, deck, medium, high or one of the project's"; return 2; }
    // the capabilities a device class leaves of a device that has every capability: what each key's state is forced to there, and why
    rhi::Capabilities class_caps;
    const bool gated = !o.device_class.empty() || !o.limit_profile.empty();
    if (gated) {
        rhi::DeviceClass cls = rhi::DeviceClass::Heap;
        if (!o.device_class.empty() && (!rhi::parse_device_class(o.device_class, cls) || cls == rhi::DeviceClass::None)) {
            error = "quality report: --device-class takes vk13-heap, vk13-bounded, vk11, gl32, gl31 or gl30";
            return 2;
        }
        const rhi::LimitProfile* limits = o.limit_profile.empty() ? nullptr : rhi::find_limit_profile(o.limit_profile);
        if (!o.limit_profile.empty() && limits == nullptr) { error = "quality report: no limit profile " + o.limit_profile; return 2; }
        class_caps = rhi::full_class_capabilities(cls, limits);
    }
    QualityRequest q = quality_report_request(o);
    const core::json::Value empty(core::json::Object{});
    q.project_settings = o.project.empty() ? &empty : &project.settings();
    for (const scene::Profile& p : project.profiles()) if (p.name == q.profile) q.profile_settings = &p.settings;
    q.command_keys = &o.keys;
    if (gated) q.capabilities = &class_caps;
    if (o.tier.has_value()) {
        const std::vector<std::string> names = quality_tier_names(*q.project_settings, q.profile_settings);
        if (core::named_choice(names, *o.tier).empty()) {
            error = "quality report: --tier " + *o.tier + " is not a tier of this profile:";
            for (const std::string& n : names) error += " " + n;
            return 2;
        }
    }
    settings.configure(q, o.settings_file, {});
    if (!o.project.empty() && !q.profile.empty() && q.profile_settings == nullptr) notes.push_back("the project has no profile " + o.profile + ": the engine's keys of the name alone");
    if (!o.project.empty()) name_flat_ground(project, q.profile_settings, settings.requested(), notes);
    return 0;
}

}  // namespace jage::renderer

JAGE_COMMAND("quality", "renderer",
             "the render feature registry: every quality key with its state, the layer it comes from and why (with --device-class, the states that class's capabilities force), its off-state and the gaps (keys without a switch, with a broken off-state or a wrong rule)",
             "report [<project>] [--profile <name>] [--platform-family <name>] [--tier low|deck|medium|high|<one of the project's>] [--platform <name>] [--settings <graphics.json>] [--set key=value]... [--device-class <class>] [--limit-profile <name>] [--json]",
             &jage::renderer::cmd_quality, None,
             {.values = "profile platform-family tier platform set device-class limit-profile",
              .paths = "settings",
              .flags = "json"});
