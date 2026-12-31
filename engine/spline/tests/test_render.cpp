// The spline renderer glue (manual 36, "Rendering"): a sweep and an array draw through one render child each with their own material.
#include <atomic>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/spline/ground_patch.hpp"
#include "jage/spline/render.hpp"
#include "jage/spline/spline.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace sp = jage::spline;

// Acceptance: a SplineSweep and a SplineArray on one entity draw as one render child each with their materials, an edit of the spline rebuilds them, and a frame renders.
JAGE_TEST(render, sweeps_and_arrays_draw_through_render_children_with_their_materials) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("spline-render-test", false, "spline rendering");
    if (!dev) return;
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    jage::ecs::World w;
    sp::link_spline_components();
    const jage::ecs::Entity e = w.create<jage::scene::Transform, sp::Spline, sp::SplineSweep, sp::SplineArray>();
    sp::Spline& s = *w.get<sp::Spline>(e);
    const sp::Curve reference = sp::reference_s_curve();
    for (const sp::Vec3d& p : reference.points()) s.points.push_back({static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z) - 20.0f});
    sp::SplineSweep& sweep = *w.get<sp::SplineSweep>(e);
    sweep.material.id = 0xA1;
    sp::SplineArray& array = *w.get<sp::SplineArray>(e);
    array.mesh.id = 0xB2;
    array.material.id = 0xC3;
    array.interval = 10;
    // the array's module: a unit triangle
    jage::assets::MeshPrimitive module;
    module.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    module.normals = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
    module.uv0 = {{0, 0}, {1, 0}, {0, 1}};
    module.indices = {0, 1, 2};
    sp::bind_module(0xB2, module);
    sp::sync_render(rn, w);
    auto children = [&] {
        std::vector<std::uint64_t> materials;
        for (const jage::schema::EntityRef ch : jage::ecs::children_of(w, e)) {
            // a destroyed child may stay listed until the hierarchy is cleaned up
            if (!w.alive(jage::ecs::Entity::from_id(ch.id))) continue;
            const auto* mr = w.get_read<jage::renderer::MeshRenderer>(jage::ecs::Entity::from_id(ch.id));
            JAGE_CHECK(mr != nullptr && mr->mesh.id != 0);
            if (mr != nullptr) materials.push_back(mr->material.id);
        }
        return materials;
    };
    JAGE_CHECK(children() == std::vector<std::uint64_t>({0xA1, 0xC3}));
    // moving a control point rebuilds without adding children; a child removed by gameplay comes back
    w.get<sp::Spline>(e)->points[3].y += 1;
    sp::sync_render(rn, w);
    JAGE_CHECK(children().size() == 2);
    const std::span<const jage::schema::EntityRef> before = jage::ecs::children_of(w, e);
    w.destroy(jage::ecs::Entity::from_id(before[0].id));
    sp::sync_render(rn, w);
    JAGE_CHECK(children().size() == 2);
    jage::renderer::RenderSettings rs = jage::renderer::test_scene_settings();
    rs.width = 64;
    rs.height = 64;
    std::vector<std::uint8_t> px;
    JAGE_CHECK(rn.render_to_image(w, rs, px, error));
    sp::release(w);
}

// Ground patches reach the terrain from their entities: in the world's places, the higher order last, and they leave with them (manual 42, "Ground patches").
JAGE_TEST(render, ground_patches_reach_the_drawn_terrain_in_their_order_and_leave_with_their_entities) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("spline-ground-patch", false, "ground patches");
    if (!dev) return;
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    jage::renderer::GpuMaterial m;
    const std::uint32_t mud = rn.materials().add("patch-mud", m, "lit.slang", false, false), roots = rn.materials().add("patch-roots", m, "lit.slang", false, false);
    rn.bind_material(0xA1, mud);
    rn.bind_material(0xA2, roots);
    jage::ecs::World w;
    sp::link_spline_components();
    const jage::ecs::Entity place = w.create<jage::scene::Transform, jage::scene::LocalToWorld, sp::GroundPatch>();
    sp::GroundPatch& over = *w.get<sp::GroundPatch>(place);
    over.material.id = 0xA2; over.width = 2; over.length = 4; over.order = 1;
    w.get<jage::scene::LocalToWorld>(place)->value = jage::scene::Mat4::translation(30, 1, 40);
    const jage::ecs::Entity trail = w.create<jage::scene::Transform, sp::Spline, sp::GroundPatch>();
    for (int k = 0; k < 4; ++k) w.get<sp::Spline>(trail)->points.push_back({static_cast<float>(k) * 5, 0, 0});
    sp::GroundPatch& under = *w.get<sp::GroundPatch>(trail);
    under.material.id = 0xA1; under.width = 3; under.water = 0.5f;
    sp::sync_render(rn, w);
    const auto& laid = rn.ground_patches();
    JAGE_CHECK(laid.size() == 2);
    if (laid.size() != 2) return;
    JAGE_CHECK(laid[0].material == mud && laid[0].water == 0.5f && laid[0].cuts.size() == 31 && std::fabs(laid[0].cuts.back().middle.x - 15) < 1e-4);
    JAGE_CHECK(laid[1].material == roots && laid[1].cuts.size() == 2 && laid[1].cuts[0].middle.x == 30 && laid[1].cuts[0].middle.z == 42 && laid[1].cuts[1].middle.z == 38 && laid[1].cuts[0].side.x == 1);
    const std::uint64_t version = rn.ground_patches_version();
    sp::sync_render(rn, w);
    JAGE_CHECK(rn.ground_patches_version() == version);
    w.destroy(trail);
    sp::sync_render(rn, w);
    JAGE_CHECK(rn.ground_patches().size() == 1 && rn.ground_patches()[0].material == roots);
    sp::release(w);
}

// Bug: in a Flat world a patch was handed over at its place in the scene's frame, so it lay elsewhere on the terrain and jumped with the origin.
JAGE_TEST(render, a_ground_patch_keeps_its_place_in_a_flat_world_when_the_origin_moves) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("spline-patch-origin", false, "a patch in a Flat world");
    if (!dev) return;
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    rn.bind_material(0xA1, rn.materials().add("patch-mud", jage::renderer::GpuMaterial{}, "lit.slang", false, false));
    jage::ecs::World w;
    sp::link_spline_components();
    const jage::ecs::Entity frame = w.create<jage::scene::SceneOrigin>();
    w.get<jage::scene::SceneOrigin>(frame)->space = jage::scene::WorldSpace::Flat;
    const jage::ecs::Entity place = w.create<jage::scene::Transform, jage::scene::LocalToWorld, sp::GroundPatch>();
    sp::GroundPatch& patch = *w.get<sp::GroundPatch>(place);
    patch.material.id = 0xA1; patch.width = 2; patch.length = 4;
    for (const float moved : {0.0f, 1000.0f}) {
        w.get<jage::scene::SceneOrigin>(frame)->ecef = {701000 + static_cast<double>(moved), 35, 399000};
        w.get<jage::scene::LocalToWorld>(place)->value = jage::scene::Mat4::translation(30 - moved, 1, 40);
        sp::sync_render(rn, w);
        const auto& laid = rn.ground_patches();
        JAGE_CHECK(laid.size() == 1 && laid[0].cuts.size() == 2);
        if (laid.size() != 1 || laid[0].cuts.size() != 2) return;
        const auto& at = laid[0].cuts[0].middle;
        std::printf("    the origin moved by %.0f m: the patch begins at %.3f, %.3f, %.3f\n", static_cast<double>(moved), at.x, at.y, at.z);
        JAGE_CHECK(std::fabs(at.x - 701030) < 1e-3 && std::fabs(at.y - 36) < 1e-3 && std::fabs(at.z - 399042) < 1e-3);
    }
    sp::release(w);
}

// Bug: a patch whose material nothing had bound lay on the ground without one, and nobody was asked for it.
JAGE_TEST(render, a_ground_patch_asks_for_the_material_nothing_bound_and_lies_down_with_it) {
    namespace p = jage::platform;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("spline-patch-material", false, "a patch's late material");
    if (!dev) return;
    sp::link_spline_components();
    std::string error;
    const jage::renderer::RenderSettings rs = [] { jage::renderer::RenderSettings s = jage::renderer::test_scene_settings(); s.width = s.height = 32; return s; }();
    {
        jage::renderer::Renderer rn(*dev);
        JAGE_CHECK(rn.init(error));
        std::vector<std::uint64_t> asked;
        rn.set_asset_binder([&](std::uint64_t id, jage::renderer::Renderer::MissedAsset) {
            asked.push_back(id);
            rn.bind_material(id, rn.materials().add("patch-late", jage::renderer::GpuMaterial{}, "lit.slang", false, false));
            return true;
        });
        jage::ecs::World w;
        sp::GroundPatch& g = *w.get<sp::GroundPatch>(w.create<jage::scene::Transform, sp::GroundPatch>());
        g.material.id = 0xA7; g.width = g.length = 2;
        std::vector<std::uint8_t> px;
        sp::sync_render(rn, w);
        JAGE_CHECK(rn.ground_patches().empty() && asked.empty());
        JAGE_CHECK(rn.render_to_image(w, rs, px, error));
        sp::sync_render(rn, w);
        JAGE_CHECK(asked == std::vector<std::uint64_t>{0xA7} && rn.ground_patches().size() == 1 && rn.ground_patches()[0].material == rn.bound_material(0xA7));
        sp::release(w);
    }
    // what a scene's document names is bound with the scene
    const jage::test::TempDir folder("spline-patch-project", false);
    JAGE_CHECK(jage::scene::Project::create(folder.path(), "GroundPatch", error) && p::create_directories(p::join(folder.path(), "assets/materials")));
    JAGE_CHECK(p::write_text(p::join(folder.path(), "assets/materials/mud.material.json"), R"({"format": "jage-material", "version": 2, "name": "mud", "shader": "Lit"})"));
    std::uint64_t mud = 0;
    {
        jage::assets::Database db(folder.path());
        JAGE_CHECK(db.open());
        db.scan();
        const auto rec = db.find_path("materials/mud.material.json");
        JAGE_CHECK(rec != nullptr && db.save());
        if (rec != nullptr) mud = rec->id.value;
    }
    jage::scene::Project project;
    JAGE_CHECK(project.open(folder.path(), error));
    jage::renderer::Renderer rn(*dev);
    JAGE_CHECK(rn.init(error));
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(mud));
    jage::scene::Document doc;
    doc.create("trail", jage::scene::LocalId{}).components["GroundPatch"] = jage::core::json::Value(jage::core::json::Object{{"material", jage::core::json::Value(std::string(hex))}});
    JAGE_CHECK(jage::renderer::bind_project_assets(rn, project, doc, error) && mud != 0 && rn.bound_material(mud) != 0xFFFFFFFFu);
}

// Bug: a sweep drew its render child while its entity was disabled.
JAGE_TEST(render, a_disabled_sweep_draws_no_render_child_until_it_is_enabled_again) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("spline-render-test", false, "spline rendering");
    if (!dev) return;
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    jage::ecs::World w;
    sp::link_spline_components();
    const jage::ecs::Entity e = w.create<jage::scene::Transform, sp::Spline, sp::SplineSweep>();
    const sp::Curve reference = sp::reference_s_curve();
    for (const sp::Vec3d& p : reference.points()) w.get<sp::Spline>(e)->points.push_back({static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z) - 20.0f});
    w.get<sp::SplineSweep>(e)->material.id = 0xA1;
    auto live_children = [&] {
        std::size_t n = 0;
        for (const jage::schema::EntityRef ch : jage::ecs::children_of(w, e)) n += w.alive(jage::ecs::Entity::from_id(ch.id)) ? 1 : 0;
        return n;
    };
    w.set_enabled(e, false);
    sp::sync_render(rn, w);
    JAGE_CHECK(live_children() == 0);
    w.set_enabled(e, true);
    sp::sync_render(rn, w);
    JAGE_CHECK(live_children() == 1);
    w.set_enabled(e, false);
    sp::sync_render(rn, w);
    JAGE_CHECK(live_children() == 0);
    sp::release(w);
}

namespace {
struct ErrorCount {
    std::atomic<int> errors{0};
    jage::core::DiagnosticSink prev = nullptr;
    void* prev_user = nullptr;
    ErrorCount() {
        prev = jage::core::diagnostic_sink(&prev_user);
        jage::core::set_diagnostic_sink(&ErrorCount::sink, this);
    }
    ~ErrorCount() { jage::core::set_diagnostic_sink(prev, prev_user); }
    ErrorCount(const ErrorCount&) = delete;
    ErrorCount& operator=(const ErrorCount&) = delete;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Error) {
            static_cast<ErrorCount*>(user)->errors.fetch_add(1, std::memory_order_relaxed);
            std::printf("    Error: %.*s\n", static_cast<int>(d.message.size()), d.message.data());
        }
    }
};
}  // namespace

// A sweep and an array rebuilt, emptied and destroyed, with awaiting on and the release test of a loading screen (await_world)
// between frames: their render children name run-time ids only, so nothing is awaited, read or failed (manual 15).
JAGE_TEST(render, sweeps_and_arrays_rebuilt_and_destroyed_across_frames_await_no_run_time_id) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("spline-render-await", false, "spline run-time ids with awaiting on");
    if (!dev) return;
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start();
    {
        jage::renderer::Renderer rn(*dev);
        std::string error;
        JAGE_CHECK(rn.init(error));
        ErrorCount diag;
        jage::scene::Project none;
        jage::renderer::StreamedAssets streamer(rn, none);
        JAGE_CHECK(streamer.start(error));
        std::vector<std::uint64_t> wanted;
        rn.set_asset_binder([](std::uint64_t, jage::renderer::Renderer::MissedAsset) { return false; });
        rn.set_await_assets(true);
        rn.set_asset_awaiter([&](std::span<const std::uint64_t> ids) { wanted.insert(wanted.end(), ids.begin(), ids.end()); streamer.want_assets(ids); });
        jage::ecs::World w;
        sp::link_spline_components();
        jage::assets::MeshPrimitive module;
        module.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
        module.normals = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
        module.uv0 = {{0, 0}, {1, 0}, {0, 1}};
        module.indices = {0, 1, 2};
        sp::bind_module(0x1609, module);
        jage::renderer::RenderSettings rs = jage::renderer::test_scene_settings();
        rs.width = rs.height = 32;
        std::vector<std::uint8_t> px;
        const auto step = [&] {
            sp::sync_render(rn, w);
            rn.await_world(w);
            JAGE_CHECK(rn.render_to_image(w, rs, px, error));
        };
        const jage::ecs::Entity e = w.create<jage::scene::Transform, sp::Spline, sp::SplineSweep, sp::SplineArray>();
        const sp::Curve curve = sp::reference_s_curve();
        for (const sp::Vec3d& p : curve.points()) w.get<sp::Spline>(e)->points.push_back({static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z) - 20.0f});
        w.get<sp::SplineArray>(e)->mesh.id = 0x1609;
        w.get<sp::SplineArray>(e)->interval = 10;
        step();
        w.get<sp::Spline>(e)->points[3].y += 1;
        step();
        w.get<sp::SplineArray>(e)->mesh.id = 0;
        step();
        w.get<sp::SplineArray>(e)->mesh.id = 0x1609;
        step();
        w.destroy(e);
        step();
        step();
        for (const jage::test::HangDeadline deadline; streamer.assets_pending() != 0 && deadline.open();) JAGE_CHECK(rn.render_to_image(w, rs, px, error));
        JAGE_CHECK(rn.render_to_image(w, rs, px, error) && rn.render_to_image(w, rs, px, error));
        std::printf("    wanted %zu, awaited %llu, streamer requested %llu, Errors %d\n", wanted.size(), static_cast<unsigned long long>(rn.await_counts().awaited),
                    static_cast<unsigned long long>(streamer.counters().requested), diag.errors.load());
        JAGE_CHECK(wanted.empty() && rn.await_counts().awaited == 0 && streamer.counters().requested == 0 && diag.errors.load() == 0);
        rn.set_asset_awaiter({});
        sp::release(w);
    }
    if (own_jobs) jage::jobs::stop();
}

// A spline render child created after the transform pass carries its parent's world matrix at once and follows later moves.
JAGE_TEST(render, a_spline_render_child_created_after_the_transform_pass_keeps_its_parents_world_matrix) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("spline-render-ltw", false, "spline render child world matrix");
    if (!dev) return;
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start();
    {
        jage::renderer::Renderer rn(*dev);
        std::string error;
        const bool inited = rn.init(error);
        JAGE_CHECK(inited);
        if (!inited) { if (own_jobs) jage::jobs::stop(); return; }
        jage::ecs::World w;
        jage::scene::link_builtin_components();
        sp::link_spline_components();
        jage::assets::MeshPrimitive module;
        module.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
        module.normals = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
        module.uv0 = {{0, 0}, {1, 0}, {0, 1}};
        module.indices = {0, 1, 2};
        sp::bind_module(0x160A, module);
        jage::sim::Simulation sim(w, 60);
        const jage::ecs::Entity e = w.create<jage::scene::Transform, sp::Spline, sp::SplineSweep, sp::SplineArray>();
        w.get<jage::scene::Transform>(e)->position = {2.0f, 3.5f, -1.0f};
        const sp::Curve curve = sp::reference_s_curve();
        for (const sp::Vec3d& pt : curve.points()) w.get<sp::Spline>(e)->points.push_back({static_cast<float>(pt.x), static_cast<float>(pt.y), static_cast<float>(pt.z)});
        w.get<sp::SplineArray>(e)->mesh.id = 0x160A;
        w.get<sp::SplineArray>(e)->interval = 10;
        (void)sim.step_once();
        sp::sync_render(rn, w);
        const std::span<const jage::schema::EntityRef> child_span = jage::ecs::children_of(w, e);
        const std::vector<jage::schema::EntityRef> children(child_span.begin(), child_span.end());
        JAGE_CHECK(children.size() == 2);
        const jage::scene::Mat4 want = jage::scene::world_matrix(w, e);
        for (const jage::schema::EntityRef ch : children) {
            const auto* ltw = w.get_read<jage::scene::LocalToWorld>(jage::ecs::Entity::from_id(ch.id));
            JAGE_CHECK(ltw != nullptr && std::memcmp(ltw->value.m, want.m, sizeof want.m) == 0);
            if (ltw != nullptr) std::printf("    spline child pos = (%.2f, %.2f, %.2f)\n", static_cast<double>(ltw->position().x), static_cast<double>(ltw->position().y), static_cast<double>(ltw->position().z));
        }
        w.get<jage::scene::Transform>(e)->position = {5.0f, 1.0f, 0.0f};
        (void)sim.step_once();
        const jage::scene::Mat4 moved = jage::scene::world_matrix(w, e);
        for (const jage::schema::EntityRef ch : children) {
            const auto* ltw = w.get_read<jage::scene::LocalToWorld>(jage::ecs::Entity::from_id(ch.id));
            JAGE_CHECK(ltw != nullptr && std::memcmp(ltw->value.m, moved.m, sizeof moved.m) == 0);
        }
        sp::release(w);
    }
    if (own_jobs) jage::jobs::stop();
}
