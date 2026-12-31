#include <optional>
#include <string>
#include <vector>

#include "jage/renderer/quality_settings.hpp"
#include "state.hpp"

namespace jage::python {
namespace {

struct PyQuality {
    renderer::QualityReportOptions options;
    renderer::QualitySettings settings;
    std::vector<std::string> notes;
};

// A state as `--set key=value` takes it: text through the CLI's parse, any other value as its JSON form.
core::json::Value checked_value(std::string_view key, nb::handle value) {
    core::json::Value state;
    std::string error;
    bool ok = false;
    if (nb::isinstance<nb::str>(value)) ok = renderer::quality_value(key, nb::cast<std::string>(value), state, error);
    else {
        state = python_to_json(value);
        ok = renderer::validate_quality_value(key, state, error);
    }
    if (!ok) {
        (void)flush_diagnostics();
        raise_value(error);
    }
    return state;
}

std::string state_text(const core::json::Value& state) {
    if (state.type() == core::json::Type::String) return state.as_string();
    std::string text = core::json::write_line(state);
    while (!text.empty() && text.back() == '\n') text.pop_back();
    return text;
}

renderer::QualitySource layer_of(bool player) { return player ? renderer::QualitySource::Player : renderer::QualitySource::Game; }

[[noreturn]] void refused(const PyQuality& q) {
    (void)flush_diagnostics();
    raise_value(q.settings.refusal());
}

// The player's layer changed in memory but graphics.json was not written.
[[noreturn]] void not_saved(const PyQuality& q) {
    (void)flush_diagnostics();
    PyErr_SetString(PyExc_OSError, q.settings.refusal().c_str());
    throw nb::python_error();
}

core::json::Value report_of(const PyQuality& q) {
    renderer::QualityResolution r = q.settings.requested();
    r.issues.insert(r.issues.end(), q.notes.begin(), q.notes.end());
    return renderer::quality_report_json(r, renderer::quality_report_request(q.options));
}

}  // namespace

void bind_render(nb::module_& m) {
    using namespace nb::literals;
    nb::module_ rd = m.def_submodule("render", "The project's render settings: the quality keys resolved as jage quality report resolves them (manual chapter 20).");
    nb::class_<PyQuality>(rd, "Quality", "A project's render settings over the quality layers, set and checked as the CLI and Quality in C# do.")
        .def("__init__", [](PyQuality* self, std::optional<std::string> project, std::optional<std::string> profile, std::optional<std::string> platform_family,
                            std::optional<std::string> tier, std::optional<std::string> platform, std::optional<std::string> settings,
                            std::optional<std::string> device_class, std::optional<std::string> limit_profile, std::optional<nb::dict> keys) {
            enter_engine();
            renderer::QualityReportOptions o;
            o.project = project.value_or("");
            o.profile = profile.value_or("");
            o.family = platform_family.value_or("");
            o.tier = tier;
            o.platform = platform.value_or("");
            o.settings_file = settings.value_or("");
            o.device_class = device_class.value_or("");
            o.limit_profile = limit_profile.value_or("");
            if (keys) for (auto [k, v] : *keys) {
                const std::string key = nb::cast<std::string>(nb::str(k));
                o.keys.set(key, checked_value(key, v));
            }
            PyQuality made;
            made.options = std::move(o);
            std::string error;
            const int code = renderer::configure_quality_report(made.options, made.settings, made.notes, error);
            (void)flush_diagnostics();
            if (code == 1) raise_error(error);
            if (code != 0) raise_value(error);
            new (self) PyQuality(std::move(made));
        }, "project"_a = nb::none(), nb::kw_only(), "profile"_a = nb::none(), "platform_family"_a = nb::none(), "tier"_a = nb::none(), "platform"_a = nb::none(),
           "settings"_a = nb::none(), "device_class"_a = nb::none(), "limit_profile"_a = nb::none(), "keys"_a = nb::none())
        .def_prop_ro("tier", [](const PyQuality& q) { return q.settings.requested().tier; }, "The quality tier the layers resolve to.")
        .def_prop_ro("tier_source", [](const PyQuality& q) { return std::string(renderer::quality_source_name(q.settings.requested().tier_source)); },
                     "The layer the tier comes from.")
        .def_prop_ro("tiers", [](const PyQuality& q) { return q.settings.tiers(); }, "The quality tiers the project and profile offer.")
        .def_prop_ro("issues", [](const PyQuality& q) {
            std::vector<std::string> out = q.settings.requested().issues;
            out.insert(out.end(), q.notes.begin(), q.notes.end());
            return out;
        }, "What the resolution reports about the project's keys.")
        .def_prop_ro("renderer", [](const PyQuality& q) { return json_to_python(q.settings.requested().renderer); },
                     "The project.json renderer object with the resolved keys over it.")
        .def("get", [](const PyQuality& q, std::string_view key) -> std::optional<std::string> {
            enter_engine();
            const renderer::ResolvedFeature* f = q.settings.get(key);
            (void)flush_diagnostics();
            if (f == nullptr) return std::nullopt;
            return f->state.state;
        }, "key"_a, "A key's resolved state as text, None for a name the registry does not know.")
        .def("set", [](PyQuality& q, std::string_view key, nb::handle value, bool player) {
            enter_engine();
            const std::string state = state_text(checked_value(key, value));
            if (!q.settings.set(key, state, layer_of(player))) not_saved(q);
            (void)flush_diagnostics();
        }, "key"_a, "value"_a, nb::kw_only(), "player"_a = false,
           "Sets a key in the game layer, or the player's (saved to the settings file when one is given); a refused state raises ValueError, a failed save OSError.")
        .def("unset", [](PyQuality& q, std::string_view key, bool player) {
            enter_engine();
            std::string error;
            if (renderer::find_render_feature_key(key) == nullptr && !renderer::validate_quality_value(key, core::json::Value(), error)) {
                (void)flush_diagnostics();
                raise_value(error);
            }
            if (!q.settings.unset(key, layer_of(player))) not_saved(q);
            (void)flush_diagnostics();
        }, "key"_a, nb::kw_only(), "player"_a = false, "Takes a key out of the game layer, or the player's; an unknown key raises ValueError, a failed save OSError.")
        .def("lock", [](PyQuality& q, std::string_view key, bool locked) {
            enter_engine();
            if (!q.settings.lock(key, locked)) refused(q);
            (void)flush_diagnostics();
        }, "key"_a, "locked"_a = true, "Locks a key against the player's layer, as the game's Quality.Lock does.")
        .def("set_tier", [](PyQuality& q, std::string_view tier) {
            enter_engine();
            if (!q.settings.set_tier(tier)) refused(q);
            q.options.tier = std::string(tier);
            (void)flush_diagnostics();
        }, "tier"_a, "Resolves the layers at another tier of `tiers`.")
        .def("save", [](PyQuality& q) {
            enter_engine();
            if (!q.settings.save()) {
                (void)flush_diagnostics();
                raise_error(q.settings.refusal());
            }
            (void)flush_diagnostics();
        }, "Writes the player's keys to the settings file (graphics.json).")
        .def("report", [](const PyQuality& q) { return json_to_python(report_of(q)); },
             "The report as `jage quality report --json` prints it: the tier, every key with its state, source and reason, the gaps and issues.");
}

}  // namespace jage::python
