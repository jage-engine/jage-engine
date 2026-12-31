#include "catalog.hpp"

#include "jage/core/command.hpp"

#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sequencer/registry.hpp"
#include "jage/sim/sim.hpp"

namespace jage::sequencer {
namespace {
namespace json = core::json;

int print_catalog(json::Array rows) {
    core::command_result(json::write_line(std::move(rows)));
    return 0;
}

int list_actions() {
    json::Array result;
    for (const auto& action : actions()) {
        json::Array parameters;
        for (const auto& p : action->parameters) {
            json::Array choices;
            for (const auto& choice : p.choices) choices.emplace_back(choice);
            parameters.emplace_back(json::Object{{"name", p.name}, {"kind", schema::kind_name(p.kind)}, {"default", p.fallback},
                                                 {"doc", p.doc}, {"choices", std::move(choices)}});
        }
        result.emplace_back(json::Object{{"name", action->name}, {"source", action->source},
            {"shape", action->shape == Shape::Instant ? "instant" : "span"},
            {"tier", action->tier == Tier::Simulation ? "simulation" : "presentation"},
            {"on_skip", action->on_skip ? "always" : "never"}, {"preview", action->preview}, {"parameters", std::move(parameters)}});
    }
    return print_catalog(std::move(result));
}

int project_actions(std::string_view folder) {
    const auto fail = [](std::string_view error) {
        core::emit(core::Severity::Error, "sequencer", error);
        return 1;
    };
    scene::Project project;
    scene::FileStepSnapshot file_step_snap;
    std::string error;
    if (!scene::begin_project_read(folder, file_step_snap, error) || !project.open(folder, error)) return fail(error);
    {
        std::vector<std::string> step_changed;
        if (!scene::end_project_read(file_step_snap, step_changed, error)) return fail(error);
    }
    std::vector<std::string> modules, assemblies;
    if (const auto* player = project.settings().find("player")) {
        for (std::string_view key : {"assemblies", "modules"}) {
            const auto* list = player->find(key);
            if (!list) continue;
            if (list->type() != json::Type::Array) return fail("expected a list of project code paths");
            for (const auto& path : list->as_array()) {
                std::string resolved;
                if (!project.resolved_root()->inside(path.as_string(), resolved, error)) return fail(error);
                (key == "assemblies" ? assemblies : modules).push_back(std::move(resolved));
            }
        }
    }
    if (assemblies.empty()) {
        std::string path;
        if (!scripting::project_code_assembly(folder, path, error)) return fail(error);
        if (!path.empty()) assemblies.push_back(std::move(path));
    }
    if (modules.empty() && assemblies.empty()) return list_actions();
    if (!scripting::bind_project(folder)) return fail("cannot bind the project's script services");
    struct Guard {
        bool started;
        ~Guard() {
            if (started) jobs::stop();
            (void)scripting::bind_project({});
        }
    } guard{!jobs::started()};
    if (guard.started) jobs::start(0);
    ecs::World world;
    sim::Simulation sim(world);
    scripting::ScriptHost host(world, sim);
    for (const auto& path : modules)
        if (!host.load_module(path, error)) return fail(error);
    for (const auto& path : assemblies)
        if (!host.load_assembly(path, error)) return fail(error);
    return list_actions();
}
}  // namespace

int catalog_command(std::span<const std::string_view> args) {
    if (args.size() == 1 && args[0] == "tracks") {
        json::Array result;
        for (const auto& type : track_types.all())
            result.emplace_back(json::Object{{"name", type.name}, {"description", type.description}});
        return print_catalog(std::move(result));
    }
    if (!args.empty() && args[0] == "actions") {
        if (args.size() == 1) return list_actions();
        if (args.size() == 3 && args[1] == "--project" && !args[2].empty()) return project_actions(args[2]);
    }
    core::emit(core::Severity::Error, "sequencer", "expected tracks or actions [--project <dir>]");
    return 2;
}

}  // namespace jage::sequencer
