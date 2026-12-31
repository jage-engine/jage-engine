// The registered bench scene player/play and the player's thermal override (manual 26, "Bench record").
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "bench_host.hpp"
#include "jage/ar/ar.hpp"
#include "jage/core/bench.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/preview.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/host.hpp"

namespace jage::player {
namespace {

using core::BenchOutcome;
using core::BenchParameter;
using core::BenchSession;

constexpr BenchParameter kPlayerParams[] = {
    {"project", "", "project folder (location; omitted from the record)"},
    {"scene", "", "scene name instead of the project's boot scenes"},
    {"input", "", "input script JSON path (recorded as its SHA-256)"},
    {"assembly", "", "C# game assembly path (location; omitted from the record)"},
    {"fixed_hz", "60", "fixed simulation rate in steps per second"},
    {"view_work", "off", "per-frame draw lists (off, on or overdraw)"},
    {"test_scene", "off", "run the renderer's test scene in place of project scenes (on or off)"},
};

BenchOutcome run_player_bench(BenchSession& session, const void*, std::string& error) {
    const std::string_view project_arg = session.text("project");
    const std::string_view scene_arg = session.text("scene");
    const std::string_view input_arg = session.text("input");
    const std::string_view assembly_arg = session.text("assembly");
    const std::string_view test_scene_arg = session.text("test_scene");
    if (test_scene_arg != "on" && test_scene_arg != "off") {
        error = "test_scene takes on or off";
        return BenchOutcome::BadInput;
    }
    const auto work = session.text("view_work");
    if (work != "off" && work != "on" && work != "overdraw") {
        error = "view_work must be off, on or overdraw";
        return BenchOutcome::BadInput;
    }
    const bool test_scene = test_scene_arg == "on";
    if (test_scene && !renderer::preview_stages.find("reference")) {
        error = "this benchmark requires a project";
        return BenchOutcome::BadInput;
    }
    std::int64_t hz = 60;
    if (!session.integer("fixed_hz", 1, 1000, hz, error)) return BenchOutcome::BadInput;
    if (!test_scene && project_arg.empty()) {
        error = "project is required unless test_scene is on";
        return BenchOutcome::BadInput;
    }

    // probe for a native GPU backend before starting the host so a device-less run answers Unsupported (code 4)
    {
        rhi::DeviceDesc dd;
        dd.name = "bench";
        const std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
        if (!dev || dev->capabilities().backend == rhi::Backend::Null) {
            error = "no native GPU backend";
            return BenchOutcome::Unsupported;
        }
    }

    std::optional<platform::ScopedTempDir> temp_project;
    std::string project_dir(project_arg);
    if (project_dir.empty()) {
        temp_project.emplace("player-bench-ts");
        project_dir = temp_project->path();
        if (!scene::Project::create(project_dir, "TestScene", error)) return BenchOutcome::Failed;
    }

    Options o;
    if (work != "off") {
        o.json = true;
        o.pass_times = "-";
        o.opaque_overdraw = work == "overdraw";
    }
    o.development = true;
    o.long_frames = session.setup().long_frames;
    o.project = project_dir;
    o.scene = std::string(scene_arg);
    o.input = std::string(input_arg);
    o.test_scene = test_scene;
    o.window = false;
    o.high_dpi = false;
    o.width = session.setup().width;
    o.height = session.setup().height;
    o.tier = session.setup().tier;
    o.frames = static_cast<std::uint64_t>(session.setup().warmup) + session.setup().steps;
    o.fixed_hz = static_cast<std::uint32_t>(hz);
    if (!assembly_arg.empty()) {
        o.assemblies.emplace_back(assembly_arg);
    } else if (!test_scene) {
        std::string own;
        if (!scripting::project_code_assembly(o.project, own, error, false)) return BenchOutcome::Failed;
        if (!own.empty()) o.assemblies.push_back(std::move(own));
    }

    Report r;
    std::string run_error;
    const int code = detail::run_with_bench(o, &session, &r, run_error);
    if (code != 0) {
        error = !run_error.empty() ? run_error : (!r.failure.empty() ? r.failure : "player exited with code " + std::to_string(code));
        return BenchOutcome::Failed;
    }
    return BenchOutcome::Ran;
}

}  // namespace

core::ThermalState detail::player_thermal_state() noexcept {
    switch (ar::platform_thermal().status) {
        case ar::ThermalStatus::None: return core::ThermalState::Nominal;
        case ar::ThermalStatus::Light: return core::ThermalState::Light;
        case ar::ThermalStatus::Moderate: return core::ThermalState::Moderate;
        case ar::ThermalStatus::Severe: return core::ThermalState::Severe;
        case ar::ThermalStatus::Critical:
        case ar::ThermalStatus::Emergency:
        case ar::ThermalStatus::Shutdown: return core::ThermalState::Critical;
        case ar::ThermalStatus::Unknown: break;
    }
    const core::MachineSource* source = core::machine_source();
    return source != nullptr && source->thermal != nullptr ? source->thermal() : core::ThermalState::Unknown;
}

}  // namespace jage::player

JAGE_BENCH_SCENE({
    .name = "player/play",
    .subsystem = "player",
    .product = "engine",
    .summary = "a project or the renderer test scene played offscreen through player::Host",
    .steps = 600,
    .warmup = 30,
    .width = 1920,
    .height = 1080,
    .tiers = jage::renderer::kQualityTiers,
    .default_tier = "high",
    .parameters = jage::player::kPlayerParams,
    .run = &jage::player::run_player_bench,
});
