#include "ride.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "bench_host.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"

namespace jage::player::detail {
namespace {

using core::json::Object;
using core::json::Array;
using core::json::Value;

std::string section(unsigned index) { return "section-" + std::to_string(index); }

struct Parts {
    std::string block, crown, stone, wood, leaf, probe;
};

// Six square faces in +X, -X, +Y, -Y, +Z, -Z order, with a bright sky over dark ground.
std::vector<std::uint8_t> probe_strip(unsigned index) {
    constexpr unsigned side = 32;
    assets::Image image;
    image.width = 6 * side;
    image.height = side;
    image.format = assets::PixelFormat::RGBA8;
    image.pixels.resize(image.width * image.height * 4);
    for (unsigned y = 0; y < side; ++y) {
        for (unsigned x = 0; x < image.width; ++x) {
            const unsigned face = x / side;
            const bool sky = face == 2 || (face != 3 && y < side / 2);
            const auto offset = (y * image.width + x) * 4;
            image.pixels[offset] = static_cast<std::uint8_t>((sky ? 135 : 51) + index);
            image.pixels[offset + 1] = static_cast<std::uint8_t>((sky ? 178 : 69) + face);
            image.pixels[offset + 2] = static_cast<std::uint8_t>(sky ? 215 : 43);
            image.pixels[offset + 3] = 255;
        }
    }
    return assets::encode_png(image);
}

bool sources(const std::string& root, unsigned index, std::string& error) {
    const auto base = section(index);
    const auto file = [&](const std::string& suffix) { return platform::join(root, base + suffix); };
    assets::Model model;
    for (int i = 0; i < 2; ++i) {
        auto mesh = i == 0 ? renderer::make_cube(1) : renderer::make_sphere(0.5f, 8, 4);
        mesh.name = i == 0 ? "block" : "crown";
        model.nodes.push_back(assets::NodeData{mesh.name, -1, {}, {}, {0, 0, 0, 1}, {1, 1, 1}, i, -1});
        model.meshes.push_back({mesh.name, {mesh}});
        model.roots.push_back(i);
    }
    const auto graph = shadergraph::new_graph("Leaf", shadergraph::TargetMaterial::Unlit);
    if (index < Ride::kSections && !platform::write_file(file("-probe.png"), probe_strip(index))) return false;
    return platform::write_file(file(".glb"), assets::save_glb(model)) &&
           platform::write_text(file("-stone.material.json"), R"({"format":"jage-material","version":2,"name":"Stone","shader":"Lit","textures":{}})") &&
           platform::write_text(file("-wood.material.json"), R"({"format":"jage-material","version":2,"name":"Wood","shader":"Lit","textures":{}})") &&
           shadergraph::save_graph(file(".shadergraph.json"), graph, error) &&
           platform::write_text(file("-leaf.material.json"), core::json::write(shadergraph::default_material(graph, base + ".shadergraph.json", "Leaf")));
}

bool parts(const assets::Database& db, unsigned index, Parts& out) {
    const auto base = section(index);
    const auto model = db.find_path(base + ".glb");
    const auto stone = db.find_path(base + "-stone.material.json");
    const auto wood = db.find_path(base + "-wood.material.json");
    const auto leaf = db.find_path(base + "-leaf.material.json");
    if (!model || !stone || !wood || !leaf) return false;
    for (const auto& sub : model->subassets) {
        if (sub.name == "mesh:block") out.block = sub.id.str();
        if (sub.name == "mesh:crown") out.crown = sub.id.str();
    }
    if (index < Ride::kSections) {
        const auto probe = db.find_path(base + "-probe.png");
        if (!probe) return false;
        out.probe = probe->id.str();
    }
    out.stone = stone->id.str();
    out.wood = wood->id.str();
    out.leaf = leaf->id.str();
    return !out.block.empty() && !out.crown.empty();
}

scene::Entity& placed(scene::Document& doc, const char* name, double x, double y, double z, scene::LocalId parent = {}) {
    auto& e = doc.create(name, parent);
    e.components["Transform"] = Object{{"position", Array{x, y, z}}};
    return e;
}

void surface(scene::Entity& e, const std::string& mesh, const std::string& material, Array scale) {
    e.components["Transform"].as_object().emplace_back("scale", Value(std::move(scale)));
    e.components["MeshRenderer"] = Object{{"mesh", mesh}, {"material", material}};
}

void landscape(scene::Document& doc, unsigned index, const Parts& a) {
    const double z = -100.0 * index;
    auto& track = placed(doc, "Path", 0, -0.15, z - 50);
    surface(track, a.block, a.stone, {12, 0.3, 100});
    track.components["Collider"] = Object{};
    placed(doc, "Probe", 0, 2, z - 50).components["ReflectionProbe"] = Object{
        {"type", "Baked"}, {"resolution", 32}, {"box_size", Array{24, 10, 100}}, {"box_projection", true}, {"baked_texture", a.probe}};
    for (int i = 0; i < 4; ++i) {
        auto& light = placed(doc, "Lamp", i % 2 == 0 ? 4 : -4, 4, z - 12 - i * 25);
        light.components["Light"] = Object{{"range", 14}};
    }
    for (int i = 0; i < 20; ++i) {
        const double x = i % 2 == 0 ? -5 : 5;
        auto& tree = placed(doc, "Tree", x, 0, z - 2 - 5 * i);
        tree.components["LodGroup"] = Object{{"size", 5}, {"reference_point", Array{0, 2, 0}},
            {"levels", Array{Object{{"screen_height", 0.08}}, Object{{"screen_height", 0.005}}}}};
        const auto group = tree.id;
        auto& trunk = placed(doc, "Trunk", 0, 1.5, 0, group);
        surface(trunk, a.block, a.wood, {0.4, 3, 0.4});
        trunk.components["Collider"] = Object{};
        for (int level = 0; level < 2; ++level) {
            auto& crown = placed(doc, "Crown", 0, 3.5, 0, group);
            surface(crown, level == 0 ? a.crown : a.block, a.leaf, {2.5, 3, 2.5});
            crown.components["LodMember"] = Object{{"group", group.str()}, {"level", level}};
        }
    }
}

bool generate(const std::string& root, std::string& error) {
    scene::Project project;
    if (!scene::Project::create(root, "Ride", error) || !project.open(root, error)) return false;
    const auto assets_dir = platform::join(root, "assets");
    for (unsigned i = 0; i <= Ride::kSections; ++i) if (!sources(assets_dir, i, error)) return false;
    assets::Database db(root);
    if (!db.open()) return false;
    db.scan();
    if (!db.save()) return false;
    for (unsigned i = 0; i <= Ride::kSections; ++i) {
        Parts a;
        if (!parts(db, i, a)) { error = "the generated meshes or materials are missing for " + section(i); return false; }
        scene::Document doc;
        const std::string name = i < Ride::kSections ? section(i) : "main";
        doc.set_name(name);
        if (i < Ride::kSections) {
            if (!project.add_document(name, "scene", false, false, &error)) return false;
            landscape(doc, i, a);
        } else {
            placed(doc, "Camera", 0, 2, 0).components["Camera"] = Object{{"main", true}, {"far_plane", 250}};
            surface(placed(doc, "Column", -12, 2, -1), a.block, a.stone, {1, 4, 1});
        }
        std::string path;
        std::vector<scene::Issue> issues;
        if (!project.scene_path(name, "", path, error) || !doc.save(path, issues)) {
            if (!issues.empty()) error = issues.front().text();
            return false;
        }
    }
    return project.save(error);
}

core::BenchOutcome run_ride(core::BenchSession& session, const void*, std::string& error) {
    using core::BenchOutcome;
    {
        rhi::DeviceDesc desc;
        desc.name = "ride";
        auto device = rhi::create_device(desc);
        if (!device || device->capabilities().backend == rhi::Backend::Null) {
            error = "no native GPU backend";
            return BenchOutcome::Unsupported;
        }
    }
    const platform::ScopedTempDir dir("scene-ride");
    if (!generate(dir.path(), error)) {
        if (error.empty()) error = "could not write the ride project";
        return BenchOutcome::Failed;
    }
    Options o;
    o.development = true;
    o.project = dir.path();
    o.window = false;
    o.high_dpi = false;
    o.width = session.setup().width;
    o.height = session.setup().height;
    o.tier = session.setup().tier;
    o.frames = static_cast<std::uint64_t>(session.setup().warmup) + session.setup().steps;
    o.splash = SplashMode::Off;
    o.audio_device = "none";
    o.max_speed = true;
    o.pipelined = false;
    o.long_frames = session.setup().long_frames;
    Report result;
    core::reset_frame_load_waits();
    if (run_with_bench(o, &session, &result, error) != 0) {
        if (error.empty()) error = result.failure;
        return BenchOutcome::Failed;
    }
    session.fact("frame_load_waits", Value(core::frame_load_waits().count));
    return BenchOutcome::Ran;
}

}  // namespace

void Ride::start(ecs::World& world) {
    camera_ = renderer::main_camera(world);
    renderer::MeshRenderer column;
    {
        ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<renderer::MeshRenderer>()}, {}, {}, {}, false});
        for (auto& v : q.chunks()) if (v.count != 0) column = v.get_read<renderer::MeshRenderer>()[0];
    }
    if (!camera_.valid() || !column.mesh.id || !column.material.id) { failed_ = true; return; }
    const auto sun = world.create<scene::Transform, scene::LocalToWorld, renderer::Light>();
    world.get<scene::Transform>(sun)->rotation = {-0.38268343f, 0, 0, 0.92387953f};
    auto& light = *world.get<renderer::Light>(sun);
    light.kind = renderer::LightKind::Directional;
    light.intensity = 3;
    for (unsigned i = 1; i < kStanding; ++i) {
        const auto e = world.create<scene::Transform, scene::LocalToWorld, renderer::MeshRenderer, renderer::LodGroup, renderer::LodMember>();
        auto& group = *world.get<renderer::LodGroup>(e);
        group.size = 4;
        group.levels.push_back({0.005f, 0});
        *world.get<renderer::LodMember>(e) = renderer::LodMember{schema::EntityRef{e.id()}, 0};
        const float side = (i % 2 == 0 ? -1.0f : 1.0f) * (12.0f + 3.0f * static_cast<float>((i / 2) % 10));
        auto& t = *world.get<scene::Transform>(e);
        t.position = {side, 2, -1.0f - static_cast<float>(i / 20) * 2.75f};
        t.scale = {1, 4, 1};
        *world.get<renderer::MeshRenderer>(e) = column;
    }
}

void Ride::step(ecs::World& world, std::uint64_t frame, std::uint32_t warmup) {
    if (failed_ || frame < warmup) return;
    const auto sample = std::min<std::uint64_t>(frame - warmup + 1, 6000);
    world.get<scene::Transform>(camera_)->position.z = -static_cast<float>(sample) / 3.0f;
    const auto& api = scripting::api();
    auto* w = scripting::handle(world);
    while (next_ < kSections && next_ * 300 <= sample + 600) {
        const auto name = section(next_);
        scenes_[next_] = api.scene_load(w, name.data(), static_cast<std::uint32_t>(name.size()), 0, 1);
        if (!scenes_[next_]) failed_ = true;
        ++next_;
    }
    for (unsigned i = gone_; i < next_; ++i) if (!seen_[i]) {
        const auto state = api.scene_state(w, scenes_[i]);
        if (state == JAGE_SCENE_LOADED) { seen_[i] = true; ++loaded_; }
        if (state == JAGE_SCENE_FAILED) failed_ = true;
    }
    while (gone_ < next_ && (gone_ + 2) * 300 <= sample) {
        if (!seen_[gone_] || !api.scene_unload_async(w, scenes_[gone_])) failed_ = true;
        ++gone_;
    }
}

void Ride::observe_probes(ecs::World& world, const renderer::Renderer& view) {
    if (captured_.size() == loaded_) return;
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<renderer::ReflectionProbe>()}, {}, {}, {}, false});
    for (auto& chunk : q.chunks()) {
        const auto probes = chunk.get_read<renderer::ReflectionProbe>();
        for (std::uint32_t i = 0; i < chunk.count; ++i) {
            const auto& p = probes[i];
            const auto id = p.baked_texture.id;
            if (p.type != renderer::ReflectionProbeType::Baked || id == 0 || !p.box_projection ||
                p.box_size.x != 24 || p.box_size.y != 10 || p.box_size.z != 100 || !view.reflection_probe_bound(id)) continue;
            bound_.insert(id);
            if (view.reflection_probe_captured(chunk.entities()[i].id())) captured_.insert(id);
        }
    }
}

void Ride::finish(core::BenchSession& session) const {
    session.result("sections_requested", std::to_string(next_));
    session.result("sections_unloaded", std::to_string(gone_));
    session.fact("ride", Value(Object{{"standing", static_cast<std::int64_t>(kStanding)}, {"requested", static_cast<std::int64_t>(next_)},
        {"bound_probes", static_cast<std::int64_t>(bound_.size())}, {"captured_probes", static_cast<std::int64_t>(captured_.size())},
        {"binding", kBinding}, {"loaded", static_cast<std::int64_t>(loaded_)}, {"unloaded", static_cast<std::int64_t>(gone_)}, {"failed", failed_}}));
}

}  // namespace jage::player::detail

JAGE_BENCH_SCENE({
    .name = "scene/ride",
    .subsystem = "player",
    .product = "engine",
    .summary = "a 2 km camera ride through twenty streamed scenes beside 14500 standing renderers",
    .steps = 6000,
    .warmup = 30,
    .width = 1280,
    .height = 720,
    .tiers = jage::renderer::kQualityTiers,
    .default_tier = "medium",
    .run = &jage::player::detail::run_ride,
});
