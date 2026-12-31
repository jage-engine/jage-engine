#include "bench.hpp"

#include <algorithm>
#include <array>
#include <cmath>

#include "jage/animation/override.hpp"
#include "jage/animation/system.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/sequencer/camera.hpp"
#include "jage/sequencer/player.hpp"
#include "jage/spline/spline.hpp"

namespace jage::sequencer::detail {
namespace {
namespace json = core::json;
constexpr unsigned kActors = 5, kBones = 48, kWarmup = 32, kFrames = 600;
constexpr std::int64_t kStep = 16666667;
constexpr std::uint64_t kTake = 0x4a4147455351454e;
constexpr std::array<std::string_view, 5> kKinds{"animation", "transform", "property", "activation", "camera"};

std::string joint(unsigned b) { return "joint" + std::to_string(b); }

void prepare_take(ecs::World& world) {
    animation::ClipSource source;
    source.name = "stride";
    source.duration = 1;
    source.settings.loop = true;
    source.root_bone = joint(0);
    for (unsigned b = 0; b < kBones; ++b) {
        auto& curve = source.bones.emplace_back();
        curve.bone = joint(b);
        curve.has_t = true;
        const float reach = b % 2 == 0 ? 0.1f : -0.1f;
        curve.t[0].keys = {{0, 0}, {0.5f, reach}, {1, 0}};
        curve.t[1].keys = {{0, 0.1f}};
        curve.t[2].keys = {{0, 0}};
    }
    animation::bind_pose_clip(world, kTake, animation::compress(source));
}

struct Workload {
    ecs::World world;
    Stage& stage = Stage::of(world);
    std::array<ecs::Entity, kActors> actors{};
    std::array<ecs::Entity, kActors> tips{};
    renderer::ExtractedCamera base;
    Settings settings;
    std::string tracks, bindings;
    unsigned count = 0;
    Handle handle{};
    std::string_view kind;

    void bind(const std::string& name, ecs::Entity e) {
        if (!bindings.empty()) bindings += ',';
        bindings += R"({"kind":"runtime","name":")" + name + R"("})";
        settings.bindings.push_back({name, e});
    }
    void add(std::string_view type, const std::string& body) {
        if (kind != "mix" && kind != type) return;
        if (!tracks.empty()) tracks += ',';
        tracks += R"({"id":)" + std::to_string(++count) + R"(,"type":")" + std::string(type) + R"(",)" + body + "}";
    }
    bool actor(unsigned i) {
        auto& root = actors[i];
        root = world.create<scene::Transform, renderer::SkinnedMesh, renderer::MeshRenderer, renderer::Light>();
        std::array<ecs::Entity, kBones> bones{};
        for (unsigned b = 0; b < kBones; ++b) {
            bones[b] = world.create<scene::Transform, scene::EntityName>();
            world.get<scene::EntityName>(bones[b])->name = schema::intern(joint(b));
            if (!ecs::set_parent(world, bones[b], b == 0 ? root : bones[(b - 1) / 2])) return false;
        }
        auto& skin = *world.get<renderer::SkinnedMesh>(root);
        skin.root_bone.id = bones.front().id();
        for (auto e : bones) skin.bones.push_back({e.id()});
        tips[i] = bones.back();
        const auto name = "actor" + std::to_string(i);
        bind(name, root);
        const auto target = R"("target":")" + name + R"(",)";
        add("animation", target + R"("clips":[{"clip":"4a4147455351454e","start_ns":0,"end_ns":20000000000}])");
        const auto x = std::to_string(i);
        add("transform", target + R"("position":[{"t":0,"v":[)" + x + R"(,0,0]},{"t":20000000000,"v":[)" + x + ",0,-4]}]");
        add("property", target + R"("path":"Light.intensity","keys":[{"t":0,"v":20},{"t":20000000000,"v":250}])");
        if (i != 0) add("activation", target + R"("mode":"visible","clips":[{"start_ns":0,"end_ns":18000000000}])");
        return true;
    }
    bool open(std::string_view selection) {
        kind = selection;
        if (kind == "mix" || kind == "animation") prepare_take(world);
        for (unsigned i = 0; i < kActors; ++i) if (!actor(i)) return false;
        if (kind == "mix" || kind == "camera") {
            const auto rail = world.create<scene::Transform, spline::Spline>();
            world.get<spline::Spline>(rail)->points = {{0, 1, 5}, {2, 2, 4}, {5, 1, 3}};
            const auto rig = world.create<scene::Transform, VirtualCamera, CameraDolly, CameraLookAt>();
            auto& dolly = *world.get<CameraDolly>(rig);
            dolly.spline.id = rail.id();
            dolly.distance = 1.5;
            world.get<CameraLookAt>(rig)->target.id = tips[2].id();
            bind("rig", rig);
            add("camera", R"("clips":[{"camera":"rig","start_ns":0,"end_ns":20000000000,
                "fov":[{"t":0,"v":50},{"t":20000000000,"v":65}]}])");
        }
        (void)scene::TransformSystem{}.update(world);
        base.valid = true;
        const auto bytes = R"({"format":"jage-sequence","version":1,"duration_ns":20000000000,"frame_rate":60,"bindings":[)" +
                           bindings + R"(],"tracks":[)" + tracks + "]}";
        Document document;
        std::string error;
        if (!load_document(bytes, "bench.sequence.json", document, error) || !document.issues.empty() || !count) return false;
        handle = stage.play(document, std::move(settings));
        return handle.valid() && stage.state(handle) == State::Playing;
    }
    renderer::ViewOverride frame() {
        stage.advance(kStep, kStep);
        return stage.view(base);
    }
    bool check(const renderer::ViewOverride& view, unsigned frames) const {
        if (stage.time(handle) != kStep * (kWarmup + frames)) return false;
        if ((kind == "mix" || kind == "camera") && (!view.active || !(view.fov > 50 && view.fov < 65))) return false;
        for (unsigned i = 0; i < kActors; ++i) {
            if (stage.hidden(actors[i])) return false;
            if ((kind == "mix" || kind == "property") && world.get_read<renderer::Light>(actors[i])->intensity >= 250) return false;
            if ((kind == "mix" || kind == "transform") && stage.world_matrix(actors[i]).m[14] >= 0) return false;
            if ((kind == "mix" || kind == "animation") && !(stage.world_matrix(tips[i]).m[13] > 0.4f)) return false;
        }
        return true;
    }
};

int command(std::span<const std::string_view> args) {
    if (!args.empty() && (args.size() != 2 || args[0] != "--profile" || args[1] != "deck")) {
        core::emit(core::Severity::Error, "sequencer", "expected bench [--profile deck]");
        return 2;
    }
    const auto tier = renderer::resolve_quality_tier({}, nullptr, "deck", {});
    const auto mix = measure_sequence("mix", kFrames);
    if (!mix.valid) {
        core::emit(core::Severity::Error, "sequencer", "deck sequence did not animate the expected actors and camera");
        return 3;
    }
    json::Array rows;
    for (auto kind : kKinds) {
        const auto part = measure_sequence(kind, kFrames);
        if (!part.valid) {
            core::emit(core::Severity::Error, "sequencer", "cannot measure sequence track " + std::string(kind));
            return 3;
        }
        rows.emplace_back(json::Object{{"kind", std::string(kind)}, {"tracks", static_cast<std::uint64_t>(part.tracks)},
            {"ns_per_track", part.mean_ns / static_cast<std::uint64_t>(part.tracks)}});
    }
    core::command_result(json::write_line(json::Object{{"profile","deck"}, {"tier",tier.name}, {"skinned",static_cast<std::uint64_t>(kActors)},
        {"bones_per_actor",static_cast<std::uint64_t>(kBones)}, {"cameras",1}, {"tracks",static_cast<std::uint64_t>(mix.tracks)}, {"frames",static_cast<std::uint64_t>(kFrames)}, {"warmup",static_cast<std::uint64_t>(kWarmup)},
        {"mean_ns",mix.mean_ns}, {"p95_ns",mix.p95_ns}, {"budget_ns",300000}, {"breakdown",std::move(rows)}}));
    return 0;
}
const bool registered = [] { set_bench(&command); return true; }();
}  // namespace

BenchResult measure_sequence(std::string_view kind, unsigned frames, BenchWatch watch) {
    if (!frames || frames > kFrames) return {};
    Workload workload;
    if (!workload.open(kind)) return {};
    for (unsigned i = 0; i < kWarmup; ++i) (void)workload.frame();
    std::array<core::Nanoseconds, kFrames> samples{};
    renderer::ViewOverride view;
    core::Nanoseconds total = 0;
    if (watch.start) watch.start();
    for (unsigned i = 0; i < frames; ++i) {
        const auto start = core::now();
        view = workload.frame();
        samples[i] = core::now() - start;
        total += samples[i];
    }
    if (watch.stop) watch.stop();
    std::sort(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(frames));
    const auto p95 = (frames * 95 + 99) / 100 - 1;
    return {workload.count, static_cast<double>(total) / frames, static_cast<double>(samples[p95]), workload.check(view, frames)};
}
}  // namespace jage::sequencer::detail
