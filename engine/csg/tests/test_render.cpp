// The CSG renderer glue (manual 34, "CsgBody"): a carved body's cut faces draw with the interior material.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"
#include "jage/csg/render.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/portal_scene.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace c = jage::csg;

// Acceptance: cut faces render with the interior material submesh.
JAGE_TEST(render, cut_faces_draw_with_the_interior_material) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("csg-render-test", false, "CSG interior material rendering");
    if (!dev) return;
    jage::renderer::Renderer rn(*dev);
    std::string error;
    JAGE_CHECK(rn.init(error));
    jage::ecs::World w;
    c::link_csg_components();
    const jage::ecs::Entity b = w.create<jage::scene::Transform, c::CsgBody>();
    c::CsgBody& body = *w.get<c::CsgBody>(b);
    body.source.kind = c::CsgShapeKind::Box;
    body.source.size = {2, 1, 1};
    body.material.id = 0xA1;
    body.interior_material.id = 0xB2;
    c::update(w, true);
    c::CsgShape tool;
    tool.kind = c::CsgShapeKind::Sphere;
    tool.size = {0.6f, 0.6f, 0.6f};
    (void)c::carve(w, b, c::CsgOp::Subtract, tool, c::Mat4d::translation({0, 0, 0.5}));
    c::update(w, true);
    c::sync_render(rn, w);
    const std::span<const jage::schema::EntityRef> children = jage::ecs::children_of(w, b);
    JAGE_CHECK(children.size() == 2);
    std::vector<std::uint64_t> materials;
    for (const jage::schema::EntityRef ch : children) {
        const auto* mr = w.get_read<jage::renderer::MeshRenderer>(jage::ecs::Entity::from_id(ch.id));
        JAGE_CHECK(mr != nullptr);
        if (mr == nullptr) continue;
        materials.push_back(mr->material.id);
        JAGE_CHECK(mr->mesh.id != 0);
    }
    JAGE_CHECK(materials == std::vector<std::uint64_t>({0xA1, 0xB2}));
    // bug (review): a render child removed by gameplay or the editor crashed the next sync; now it comes back
    w.destroy(jage::ecs::Entity::from_id(children[1].id));
    (void)c::carve(w, b, c::CsgOp::Subtract, tool, c::Mat4d::translation({0.6, 0, 0.5}));
    c::update(w, true);
    c::sync_render(rn, w);
    std::size_t drawn = 0;
    for (const jage::schema::EntityRef ch : jage::ecs::children_of(w, b)) drawn += w.get_read<jage::renderer::MeshRenderer>(jage::ecs::Entity::from_id(ch.id)) != nullptr ? 1 : 0;
    JAGE_CHECK(drawn == 2);
    // a frame renders the body with both children
    jage::renderer::RenderSettings rs = jage::renderer::test_scene_settings();
    rs.width = 64;
    rs.height = 64;
    std::vector<std::uint8_t> px;
    JAGE_CHECK(rn.render_to_image(w, rs, px, error));
    c::release(w);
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

// A body rebuilt with more and fewer submeshes and then destroyed, with awaiting on and the release test of a loading screen
// (await_world) between frames: its render children name run-time ids only, so nothing is awaited, read or failed (manual 15).
JAGE_TEST(render, a_body_rebuilt_and_destroyed_across_frames_awaits_no_run_time_id) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("csg-render-await", false, "CSG run-time ids with awaiting on");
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
        c::link_csg_components();
        jage::renderer::RenderSettings rs = jage::renderer::test_scene_settings();
        rs.width = rs.height = 32;
        std::vector<std::uint8_t> px;
        // what a frame's collect writes, the release test before the next frame, then the frame
        const auto step = [&] {
            c::update(w, true);
            c::sync_render(rn, w);
            rn.await_world(w);
            JAGE_CHECK(rn.render_to_image(w, rs, px, error));
        };
        const jage::ecs::Entity b = w.create<jage::scene::Transform, c::CsgBody>();
        w.get<c::CsgBody>(b)->source.kind = c::CsgShapeKind::Box;
        w.get<c::CsgBody>(b)->source.size = {2, 1, 1};
        step();
        c::CsgShape tool;
        tool.kind = c::CsgShapeKind::Sphere;
        tool.size = {0.6f, 0.6f, 0.6f};
        (void)c::carve(w, b, c::CsgOp::Subtract, tool, c::Mat4d::translation({0, 0, 0.5}));
        step();
        const std::size_t children = jage::ecs::children_of(w, b).size();
        // World.IsVisualReady of each render child, the one naming submesh 1 among them, as the gate passes them
        const auto ready_children = [&] {
            std::size_t ready = 0;
            for (const jage::schema::EntityRef ch : jage::ecs::children_of(w, b)) {
                const auto* mr = w.get_read<jage::renderer::MeshRenderer>(jage::ecs::Entity::from_id(ch.id));
                const std::uint64_t material = mr != nullptr ? mr->material.id : 0;
                ready += mr != nullptr && rn.assets_visual_ready(mr->mesh.id, std::span<const std::uint64_t>(&material, 1)) ? 1u : 0u;
            }
            return ready;
        };
        const std::size_t ready_after_carve = ready_children();
        (void)c::carve(w, b, c::CsgOp::Subtract, tool, c::Mat4d::translation({0.6, 0, 0.5}));
        c::update(w, true);
        c::sync_render(rn, w);
        rn.await_world(w);
        const std::size_t ready_before_frame = ready_children();
        JAGE_CHECK(rn.render_to_image(w, rs, px, error));
        w.destroy(b);
        step();
        step();
        for (const jage::test::HangDeadline deadline; streamer.assets_pending() != 0 && deadline.open();) JAGE_CHECK(rn.render_to_image(w, rs, px, error));
        JAGE_CHECK(rn.render_to_image(w, rs, px, error) && rn.render_to_image(w, rs, px, error));
        std::printf("    children after the carve %zu, IsVisualReady 1 for %zu of them, %zu after the next carve before its frame\n", children, ready_after_carve,
                    ready_before_frame);
        std::printf("    children after the carve %zu; wanted %zu, awaited %llu, streamer requested %llu, Errors %d\n", children, wanted.size(),
                    static_cast<unsigned long long>(rn.await_counts().awaited), static_cast<unsigned long long>(streamer.counters().requested), diag.errors.load());
        JAGE_CHECK(children == 2 && ready_after_carve == 2 && ready_before_frame == 2);
        JAGE_CHECK(wanted.empty() && rn.await_counts().awaited == 0 && streamer.counters().requested == 0 && diag.errors.load() == 0);
        rn.set_asset_awaiter({});
        c::release(w);
    }
    if (own_jobs) jage::jobs::stop();
}

// A run-time mesh whose submesh 1 has no indices never binds it: an entity naming it is drawn without it, never awaited, and
// World.IsVisualReady answers 1 for it, as for submesh 0 (manual 15, "Assets code names").
JAGE_TEST(render, an_empty_submesh_of_a_run_time_mesh_is_never_awaited_and_is_visually_ready) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("csg-render-await-empty", false, "an empty run-time submesh with awaiting on");
    if (!dev) return;
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start();
    {
        jage::renderer::Renderer rn(*dev);
        std::string error;
        JAGE_CHECK(rn.init(error));
        std::vector<std::uint64_t> wanted;
        rn.set_await_assets(true);
        rn.set_asset_awaiter([&](std::span<const std::uint64_t> ids) { wanted.insert(wanted.end(), ids.begin(), ids.end()); });
        const std::size_t guarded_before = rn.await_counts().guarded;
        const std::uint64_t mesh = rn.create_mesh("await-empty-part");
        jage::renderer::DynamicMesh* dm = rn.dynamic_mesh(mesh);
        JAGE_CHECK(dm != nullptr);
        if (dm == nullptr) return;
        const std::vector<jage::schema::Vec3> positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
        const std::vector<std::uint32_t> triangle = {0, 1, 2};
        (void)dm->set_positions(positions);
        dm->set_submesh_count(2);
        (void)dm->set_indices(triangle, 0);
        jage::ecs::World w;
        const jage::ecs::Entity e = w.create<jage::scene::Transform, jage::renderer::MeshRenderer>();
        const std::uint64_t part = jage::renderer::Renderer::submesh_id(mesh, 1);
        w.get<jage::renderer::MeshRenderer>(e)->mesh.id = part;
        const std::uint64_t none = 0;
        rn.await_world(w);
        const bool ready_before_frame = rn.assets_visual_ready(part, std::span<const std::uint64_t>(&none, 1));
        jage::renderer::RenderSettings rs = jage::renderer::test_scene_settings();
        rs.width = rs.height = 32;
        std::vector<std::uint8_t> px;
        for (int f = 0; f < 3; ++f) JAGE_CHECK(rn.render_to_image(w, rs, px, error));
        const bool ready = rn.assets_visual_ready(part, std::span<const std::uint64_t>(&none, 1));
        std::printf("    empty submesh 1: bound %d, IsVisualReady %d before the frame and %d after three, wanted %zu, awaited %llu\n", rn.bound_mesh(part) != 0 ? 1 : 0,
                    ready_before_frame ? 1 : 0, ready ? 1 : 0, wanted.size(), static_cast<unsigned long long>(rn.await_counts().awaited));
        JAGE_CHECK(rn.bound_mesh(part) == 0 && ready_before_frame && ready && wanted.empty() && rn.await_counts().awaited == 0);
        JAGE_CHECK(rn.destroy_mesh(mesh) && rn.await_counts().guarded == guarded_before);
        rn.set_asset_awaiter({});
    }
    if (own_jobs) jage::jobs::stop();
}

JAGE_TEST(render, a_second_renderer_sharing_a_world_binds_csg_meshes_before_awaiting_assets) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("csg-two-renderers", false, "two renderers sharing CSG world");
    if (!dev) return;
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start();
    {
        jage::renderer::Renderer r1(*dev), r2(*dev);
        std::string error;
        JAGE_CHECK(r1.init(error) && r2.init(error));
        jage::ecs::World w;
        c::link_csg_components();
        const jage::ecs::Entity root = w.create<jage::scene::Transform, c::CsgCombine>();
        const jage::ecs::Entity brush = w.create<jage::scene::Transform, c::CsgBrush>();
        w.get<c::CsgBrush>(brush)->size = {1.5f, 1.5f, 1.5f};
        (void)jage::ecs::set_parent(w, brush, root);
        (void)c::update_combines(w, true);
        // Renderer 1 (e.g. Scene view) creates CSG render children in the shared world first.
        c::sync_render(r1, w);
        // Renderer 2 (e.g. Game view) renders the same world with asset awaiting enabled.
        std::vector<std::uint64_t> wanted;
        r2.set_await_assets(true);
        r2.set_asset_awaiter([&](std::span<const std::uint64_t> ids) { wanted.insert(wanted.end(), ids.begin(), ids.end()); });
        jage::renderer::RenderSettings rs = jage::renderer::test_scene_settings();
        rs.width = rs.height = 32;
        std::vector<std::uint8_t> px;
        JAGE_CHECK(r2.render_to_image(w, rs, px, error));
        std::printf("    second renderer wanted %zu, awaited %llu\n", wanted.size(), static_cast<unsigned long long>(r2.await_counts().awaited));
        JAGE_CHECK(wanted.empty() && r2.await_counts().awaited == 0);
        r2.set_asset_awaiter({});
        c::release(w);
    }
    if (own_jobs) jage::jobs::stop();
}

JAGE_TEST(render, a_still_and_a_simulated_frame_draw_the_same_greybox_pixels) {
    auto dev = jage::test::create_native_device("csg-still", false, "CSG still and play");
    if (!dev) return;
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start();
    jage::scene::link_builtin_components();
    c::link_csg_components();
    c::link_csg_brushes();
    jage::renderer::link_renderer_components();
    const auto frame = [&](bool play, bool brush) {
        jage::renderer::Renderer renderer(*dev);
        std::string error;
        std::vector<std::uint8_t> pixels;
        const bool ready = renderer.init(error);
        JAGE_CHECK(ready);
        if (!ready) return pixels;
        jage::ecs::World world;
        const auto camera = world.create<jage::scene::Transform, jage::renderer::Camera>();
        world.get<jage::scene::Transform>(camera)->position = {0, 0, 5};
        const auto light = world.create<jage::scene::Transform, jage::renderer::Light>();
        world.get<jage::renderer::Light>(light)->kind = jage::renderer::LightKind::Directional;
        if (brush) {
            const auto root = world.create<jage::scene::Transform, c::CsgCombine>();
            const auto box = world.create<jage::scene::Transform, c::CsgBrush>();
            world.get<c::CsgBrush>(box)->size = {2, 2, 2};
            JAGE_CHECK(jage::ecs::set_parent(world, box, root));
        }
        std::unique_ptr<jage::sim::Simulation> simulation;
        if (play) {
            simulation = std::make_unique<jage::sim::Simulation>(world, 60);
            (void)simulation->step_once();
            (void)c::update_combines(world, true);
        }
        auto settings = jage::renderer::test_scene_settings();
        settings.width = settings.height = 64;
        settings.post = settings.auto_exposure = settings.shadows = false;
        JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
        return pixels;
    };
    const auto still = frame(false, true);
    JAGE_CHECK(!still.empty() && still != frame(false, false));
    JAGE_CHECK(still == frame(true, true));
    if (own_jobs) jage::jobs::stop();
}

// A render child created after the transform system ran keeps its parent's world matrix on the first frame and follows moves.
JAGE_TEST(render, a_render_child_created_after_the_transform_pass_keeps_its_parents_world_matrix) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("csg-render-ltw", false, "CSG render child world matrix");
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
        c::link_csg_components();
        jage::sim::Simulation sim(w, 60);
        const jage::ecs::Entity cam = w.create<jage::scene::Transform, jage::renderer::Camera>();
        w.get<jage::scene::Transform>(cam)->position = {0, 1.5f, 5.0f};
        const jage::ecs::Entity sun = w.create<jage::scene::Transform, jage::renderer::Light>();
        w.get<jage::renderer::Light>(sun)->kind = jage::renderer::LightKind::Directional;
        const jage::ecs::Entity cube = w.create<jage::scene::Transform, c::CsgCombine>();
        w.get<jage::scene::Transform>(cube)->position = {0, 0.75f, 0};
        const jage::ecs::Entity box = w.create<jage::scene::Transform, c::CsgBrush>();
        w.get<c::CsgBrush>(box)->size = {1.5f, 1.5f, 1.5f};
        JAGE_CHECK(jage::ecs::set_parent(w, box, cube));
        // step once so transform composes cube while no render child exists yet, then finish the async combine
        (void)sim.step_once();
        (void)c::update_combines(w, true);
        JAGE_CHECK(c::render_children(w, cube).empty());
        jage::renderer::RenderSettings rs = jage::renderer::test_scene_settings();
        rs.width = 64;
        rs.height = 64;
        std::vector<std::uint8_t> first, composed;
        JAGE_CHECK(rn.render_to_image(w, rs, first, error));
        const std::vector<jage::ecs::Entity>& children = c::render_children(w, cube);
        JAGE_CHECK(children.size() == 1);
        if (children.size() == 1) {
            const auto* ltw = w.get_read<jage::scene::LocalToWorld>(children[0]);
            const jage::scene::Mat4 want = jage::scene::world_matrix(w, cube);
            JAGE_CHECK(ltw != nullptr && std::memcmp(ltw->value.m, want.m, sizeof want.m) == 0);
            if (ltw != nullptr) std::printf("    first-frame child y = %.3f (want %.3f)\n", static_cast<double>(ltw->position().y), static_cast<double>(want.m[13]));
        }
        (void)jage::scene::compose_scheduled(w);
        JAGE_CHECK(rn.render_to_image(w, rs, composed, error));
        JAGE_CHECK(first == composed);
        // a later move of the combine still propagates through the transform system to the render child
        w.get<jage::scene::Transform>(cube)->position = {0, 2.0f, 0};
        (void)sim.step_once();
        if (children.size() == 1) {
            const auto* ltw = w.get_read<jage::scene::LocalToWorld>(children[0]);
            const jage::scene::Mat4 want = jage::scene::world_matrix(w, cube);
            JAGE_CHECK(ltw != nullptr && std::memcmp(ltw->value.m, want.m, sizeof want.m) == 0);
        }
        c::release(w);
    }
    if (own_jobs) jage::jobs::stop();
}

namespace {
struct Warnings {
    std::vector<std::string> said;
    jage::core::DiagnosticSink prev = nullptr;
    void* prev_user = nullptr;
    Warnings() {
        prev = jage::core::diagnostic_sink(&prev_user);
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
            if (d.message.find("has no material") == std::string_view::npos) return;
            static_cast<Warnings*>(user)->said.emplace_back(d.message);
            std::printf("    %.*s\n", static_cast<int>(d.message.size()), d.message.data());
        }, this);
    }
    ~Warnings() { jage::core::set_diagnostic_sink(prev, prev_user); }
    Warnings(const Warnings&) = delete;
    Warnings& operator=(const Warnings&) = delete;
};
}  // namespace

// Bug: a new block, which has no material list, warned of a missing material under the number of its drawn part
JAGE_TEST(render, a_block_without_a_material_list_is_no_warning_and_one_with_an_empty_entry_is_named) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("csg-render-bare", false, "a block without a material");
    if (!dev) return;
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start();
    {
        jage::renderer::Renderer rn(*dev);
        std::string error;
        JAGE_CHECK(rn.init(error));
        jage::ecs::World w;
        jage::scene::link_builtin_components();
        c::link_csg_components();
        const jage::ecs::Entity block = w.create<jage::scene::Transform, jage::scene::EntityName, c::CsgCombine>();
        w.get<jage::scene::EntityName>(block)->name = jage::schema::intern("Step");
        const jage::ecs::Entity box = w.create<jage::scene::Transform, c::CsgBrush>();
        JAGE_CHECK(jage::ecs::set_parent(w, box, block));
        jage::renderer::RenderSettings rs = jage::renderer::test_scene_settings();
        rs.width = rs.height = 32;
        std::vector<std::uint8_t> px;
        const auto drawn = [&] {
            (void)c::update_combines(w, true);
            const bool ok = rn.render_to_image(w, rs, px, error);
            return ok && c::render_children(w, block).size() == 1;
        };
        Warnings warnings;
        JAGE_CHECK(drawn() && warnings.said.empty());
        w.get<c::CsgCombine>(block)->materials.push_back({});
        JAGE_CHECK(drawn() && warnings.said.size() == 1 && warnings.said[0].starts_with("Step (entity " + std::to_string(block.id()) + ")"));
        c::release(w);
    }
    if (own_jobs) jage::jobs::stop();
}

// A scene's CsgCombine and CsgBody materials load through bind_project_assets without a MeshRenderer workaround (manual 34)
JAGE_TEST(render, csg_shape_materials_load_with_the_scene_and_render_their_colour) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("csg-scene-materials", false, "CSG scene material loading");
    if (!dev) return;
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start();
    {
        c::link_csg_components();
        c::link_csg_brushes();
        jage::renderer::link_renderer_components();
        const jage::test::TempDir dir("csg-scene-materials", false);
        std::string error;
        JAGE_CHECK(jage::scene::Project::create(dir.path(), "CsgMaterials", error));
        JAGE_CHECK(jage::platform::create_directories(jage::platform::join(dir.path(), "assets/materials")));
        JAGE_CHECK(jage::platform::write_text(
            jage::platform::join(dir.path(), "assets/materials/red.material.json"),
            R"({"format":"jage-material","version":2,"name":"Red","shader":"Lit","properties":{"_BaseColor":[0.95,0.05,0.05,1.0],"_Metallic":0.0,"_Smoothness":0.0},"textures":{}})"));
        JAGE_CHECK(jage::platform::write_text(
            jage::platform::join(dir.path(), "assets/materials/blue.material.json"),
            R"({"format":"jage-material","version":2,"name":"Blue","shader":"Lit","properties":{"_BaseColor":[0.05,0.1,0.95,1.0],"_Metallic":0.0,"_Smoothness":0.0},"textures":{}})"));

        std::string red_id, blue_id;
        {
            jage::assets::Database db(dir.path());
            JAGE_CHECK(db.open());
            db.scan();
            const auto r = db.find_path("materials/red.material.json");
            const auto b = db.find_path("materials/blue.material.json");
            JAGE_CHECK(r != nullptr && b != nullptr);
            if (r != nullptr) red_id = r->id.str();
            if (b != nullptr) blue_id = b->id.str();
            JAGE_CHECK(db.save());
        }
        JAGE_CHECK(!red_id.empty() && !blue_id.empty());

        jage::scene::Project project;
        JAGE_CHECK(project.open(dir.path(), error));
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.load(jage::platform::join(dir.path(), "scenes/main"), issues));

        auto parse = [](const std::string& text) {
            jage::core::json::Value v;
            jage::core::json::ParseError pe;
            JAGE_CHECK(jage::core::json::parse(text, v, pe));
            return v;
        };
        doc.singletons()["Environment"] = parse(R"({"skybox":"","ambient_mode":"Flat","ambient_sky_color":[1,1,1,1],"reflection_intensity":0})");

        jage::scene::Entity& cam = doc.create("Camera", {});
        cam.components["Transform"] = parse(R"({"position":[0,0,5],"rotation":[0,0,0,1],"scale":[1,1,1]})");
        cam.components["Camera"] = parse(R"({"fov":45,"clear_flags":"SolidColor","clear_color":[0,0,0,1],"post_processing":false,"exposure_mode":"Fixed","ev100":15,"main":true})");

        // Left: CsgCombine + CsgBrush with red material (no MeshRenderer anywhere in the scene)
        jage::scene::Entity& comb = doc.create("PierCombine", {});
        comb.components["Transform"] = parse(R"({"position":[-1.2,0,-1],"rotation":[0,0,0,1],"scale":[1,1,1]})");
        comb.components["CsgCombine"] = parse(std::string(R"({"materials":[")") + red_id + R"("]})");
        jage::scene::Entity& brush = doc.create("PierBox", comb.id);
        brush.components["Transform"] = parse(R"({"position":[0,0,0],"rotation":[0,0,0,1],"scale":[1,1,1]})");
        brush.components["CsgBrush"] = parse(R"({"shape":"Box","size":[1.6,1.6,1.6]})");

        // Right: CsgBody with blue exterior material and red interior material
        jage::scene::Entity& body = doc.create("TowerBody", {});
        body.components["Transform"] = parse(R"({"position":[1.2,0,-1],"rotation":[0,0,0,1],"scale":[1,1,1]})");
        body.components["CsgBody"] = parse(std::string(R"({"source":{"kind":"Box","size":[1.6,1.6,1.6]},"material":")") + blue_id + R"(","interior_material":")" + red_id + R"("})");
        JAGE_CHECK(doc.save());

        jage::renderer::Renderer rn(*dev);
        JAGE_CHECK(rn.init(error));
        jage::ecs::World w;
        const jage::scene::Instantiated inst = jage::scene::instantiate(doc, w);
        JAGE_CHECK(inst.issues.empty());
        jage::renderer::RenderSettings rs = jage::renderer::test_scene_settings();
        rs.width = 64;
        rs.height = 64;
        rs.post = false;
        rs.auto_exposure = false;
        rs.display_transform = jage::renderer::TonemappingMode::None;
        JAGE_CHECK(jage::renderer::bind_project_assets(rn, project, doc, error, &rs));

        std::vector<std::uint8_t> px;
        JAGE_CHECK(rn.render_to_image(w, rs, px, error));
        const auto sample = [&](std::uint32_t x, std::uint32_t y) -> std::array<int, 3> {
            const std::size_t o = (static_cast<std::size_t>(y) * 64u + x) * 4u;
            return {px[o], px[o + 1], px[o + 2]};
        };
        const auto left = sample(18, 32);
        const auto right = sample(46, 32);
        std::printf("    CsgCombine(red)=(%d,%d,%d) CsgBody(blue)=(%d,%d,%d)\n", left[0], left[1], left[2], right[0], right[1], right[2]);
        JAGE_CHECK(left[0] > left[1] + 80 && left[0] > left[2] + 80);
        JAGE_CHECK(right[2] > right[0] + 80 && right[2] > right[1] + 80);

        // Simulated play path (jage play): Simulation builds combines and bodies with the same bound materials
        jage::ecs::World play_world;
        jage::sim::Simulation sim(play_world);
        JAGE_CHECK(jage::scene::instantiate(doc, play_world).issues.empty());
        (void)sim.step_once();
        (void)c::update_combines(play_world, true);
        c::update(play_world, true);
        std::vector<std::uint8_t> play_px;
        JAGE_CHECK(rn.render_to_image(play_world, rs, play_px, error));
        const auto p_sample = [&](std::uint32_t x, std::uint32_t y) -> std::array<int, 3> {
            const std::size_t o = (static_cast<std::size_t>(y) * 64u + x) * 4u;
            return {play_px[o], play_px[o + 1], play_px[o + 2]};
        };
        const auto p_left = p_sample(18, 32);
        const auto p_right = p_sample(46, 32);
        JAGE_CHECK(p_left[0] > p_left[1] + 80 && p_left[0] > p_left[2] + 80);
        JAGE_CHECK(p_right[2] > p_right[0] + 80 && p_right[2] > p_right[1] + 80);

        c::release_combines(play_world);
        c::release(play_world);
        c::release_combines(w);
        c::release(w);
    }
    if (own_jobs) jage::jobs::stop();
}

JAGE_TEST(render, a_shot_through_a_wall_restores_sun_before_the_graph_is_repaired) {
    namespace rn = jage::renderer;
    auto dev = jage::test::create_native_device("cut-wall", false, "sun through a cut wall");
    if (!dev) return;
    const jage::jobs::ScopedStart pool;
    c::link_csg_components();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool ready = renderer.init(error);
    JAGE_CHECK(ready);
    if (!ready) return;
    jage::ecs::World w;
    rn::PortalScene hall;
    rn::build_sun_hall(renderer, w, hall);
    const auto source = w.get_read<rn::MeshRenderer>(hall.panels[1])->material.id;
    w.destroy(hall.panels[1]);
    const auto wall = w.create<jage::scene::Transform, c::CsgBody>();
    w.get<jage::scene::Transform>(wall)->position = {0, 2, 7.6f};
    auto* body = w.get<c::CsgBody>(wall);
    body->source.size = {9.8f, 5.8f, 0.5f};
    body->material.id = source;
    c::update(w, true);
    auto settings = rn::test_scene_settings();
    rn::sun_hall_settings(settings, "high");
    settings.width = 192;
    settings.height = 108;
    settings.contact_shadows_temporal = false;
    std::vector<std::uint8_t> closed, opened, reference;
    w.advance_tick();
    JAGE_CHECK(renderer.render_to_image(w, settings, closed, error));
    JAGE_CHECK(renderer.stats().portal_sun_skipped && renderer.stats().sun_shadow_draws == 0);
    c::CsgShape tool;
    tool.kind = c::CsgShapeKind::Box;
    tool.size = {1.6f, 1.6f, 2};
    JAGE_CHECK(c::carve(w, wall, c::CsgOp::Subtract, tool, c::Mat4d::translation({0, 1.5, 7.6})) != 0);
    c::update(w, true);
    w.advance_tick();
    JAGE_CHECK(renderer.render_to_image(w, settings, opened, error));
    const auto shot = renderer.stats();
    JAGE_CHECK(!shot.portal_sun_skipped && shot.sun_shadow_views_rendered > 0 && shot.sun_shadow_views_cached == 0);
    JAGE_CHECK(opened != closed);
    w.advance_tick();
    JAGE_CHECK(renderer.render_to_image(w, settings, reference, error) && !renderer.stats().portal_sun_skipped);
    settings.portals = rn::Portals::Off;
    settings.sun_shadow_cache = false;
    JAGE_CHECK(renderer.render_to_image(w, settings, reference, error));
    JAGE_CHECK(shot.sun_contact && shot.sun_contact == renderer.stats().sun_contact && shot.sun_visibility == renderer.stats().sun_visibility);
    JAGE_CHECK(!opened.empty() && opened.size() == reference.size());
    int largest = 0;
    for (std::size_t i = 0; i < std::min(opened.size(), reference.size()); ++i)
        largest = std::max(largest, std::abs(static_cast<int>(opened[i]) - static_cast<int>(reference[i])));
    JAGE_CHECK(largest <= 1);
}

namespace {

// A letter without a mirror line, one cell an eighth of the picture; rows from the top.
constexpr const char* kLetter[8] = {"........", ".#####..", ".#......", ".####...", ".#......", ".#......", ".#......", "........"};

// The letter a face of 64 pixels shows, read in the middle of each cell.
std::string read_letter(const std::vector<std::uint8_t>& px, std::uint32_t width, std::uint32_t left, std::uint32_t top) {
    std::string out;
    for (std::uint32_t row = 0; row < 8; ++row) {
        for (std::uint32_t column = 0; column < 8; ++column) out += px[((top + row * 8 + 4) * static_cast<std::size_t>(width) + left + column * 8 + 4) * 4] > 127 ? '#' : '.';
        out += '\n';
    }
    return out;
}

}  // namespace

// Acceptance: a letter stands on each side of a made cube of 1 m as on a board that was imported, and a normal map takes the light from the same side.
JAGE_TEST(render, a_letter_and_a_normal_map_lie_on_a_made_cube_as_on_an_imported_board) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("csg-letter", false, "a letter on a made cube");
    if (!dev) return;
    namespace rn = jage::renderer;
    const bool own_jobs = !jage::jobs::started();
    if (own_jobs) jage::jobs::start();
    {
        rn::Renderer renderer(*dev);
        std::string error;
        const bool ready = renderer.init(error);
        JAGE_CHECK(ready);
        jage::scene::link_builtin_components();
        c::link_csg_components();
        c::link_csg_brushes();
        rn::link_renderer_components();
        // the board goes through a glTF file, its picture's lower left corner at (0, 1)
        jage::assets::Model board;
        board.meshes.resize(1);
        jage::assets::MeshPrimitive& quad = board.meshes[0].primitives.emplace_back();
        quad.positions = {{-0.5f, -0.5f, 0}, {0.5f, -0.5f, 0}, {0.5f, 0.5f, 0}, {-0.5f, 0.5f, 0}};
        quad.normals = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
        quad.uv0 = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
        quad.indices = {0, 1, 2, 0, 2, 3};
        board.nodes.emplace_back().mesh = 0;
        board.roots = {0};
        jage::assets::Model imported;
        JAGE_CHECK(jage::assets::load_gltf(jage::assets::save_glb(board), {}, imported, error) && imported.meshes.size() == 1 && imported.meshes[0].primitives.size() == 1);
        if (ready && !imported.meshes.empty() && !imported.meshes[0].primitives.empty()) {
            constexpr std::uint64_t kBoard = 0xB0A2D;
            renderer.bind_mesh(kBoard, renderer.meshes().add_primitive("test/board", imported.meshes[0].primitives[0]));
            constexpr std::uint32_t kSide = 64, kWidth = 256, kHeight = 128;
            std::vector<jage::schema::Color> letter, bumps;
            for (std::uint32_t y = 0; y < kSide; ++y)
                for (std::uint32_t x = 0; x < kSide; ++x) {
                    const float ink = kLetter[y / 8][x / 8] == '#' ? 1.0f : 0.05f;
                    letter.push_back({ink, ink, ink, 1});
                    // a dome in the middle, the normal's y up the picture
                    const float dx = (static_cast<float>(x) + 0.5f) / 32 - 1, dy = 1 - (static_cast<float>(y) + 0.5f) / 32;
                    const bool dome = dx * dx + dy * dy < 0.6f;
                    bumps.push_back(dome ? jage::schema::Color{0.5f + 0.5f * dx, 0.5f + 0.5f * dy, 0.5f + 0.5f * std::sqrt(1 - dx * dx - dy * dy), 1} : jage::schema::Color{0.5f, 0.5f, 1, 1});
                }
            const std::uint64_t letter_id = renderer.create_texture("test/letter", kSide, kSide), bumps_id = renderer.create_texture("test/dome", kSide, kSide, rn::TextureFormat::RGBA8, true);
            JAGE_CHECK(renderer.runtime_texture(letter_id)->set_pixels(letter) && renderer.apply_texture(letter_id) && renderer.runtime_texture(bumps_id)->set_pixels(bumps) && renderer.apply_texture(bumps_id));
            rn::RuntimeMaterial flat("Unlit"), round("Lit");
            JAGE_CHECK(flat.set_texture("_BaseMap", rn::Renderer::texture_reference(letter_id)));
            JAGE_CHECK(round.set_texture("_BumpMap", rn::Renderer::texture_reference(bumps_id)) && round.set_float("_Smoothness", 0) && round.set_float("_Metallic", 0));
            const std::uint64_t letter_material = renderer.create_material("test/letter", flat), round_material = renderer.create_material("test/dome", round);

            rn::RenderSettings rs = rn::test_scene_settings();
            rs.width = kWidth;
            rs.height = kHeight;
            rs.post = rs.auto_exposure = rs.shadows = false;
            rs.display_transform = rn::TonemappingMode::None;
            // the cube fills x 32 to 96, the board 160 to 224, both y 32 to 96
            const auto frame = [&](std::uint64_t material, const jage::schema::Quat& turned) {
                jage::ecs::World w;
                const auto camera = w.create<jage::scene::Transform, rn::Camera>();
                w.get<jage::scene::Transform>(camera)->position = {0, 0, 5};
                w.get<rn::Camera>(camera)->orthographic = true;
                w.get<rn::Camera>(camera)->ortho_size = 1;
                const auto light = w.create<jage::scene::Transform, rn::Light>();
                w.get<jage::scene::Transform>(light)->rotation = {-0.2798f, 0.3647f, 0.1159f, 0.8805f};  // it shines from the upper right, before the faces
                w.get<rn::Light>(light)->kind = rn::LightKind::Directional;
                w.get<rn::Light>(light)->intensity = 40000;
                const auto cube = w.create<jage::scene::Transform, c::CsgCombine>();
                w.get<jage::scene::Transform>(cube)->position = {-1, 0, 0};
                w.get<jage::scene::Transform>(cube)->rotation = turned;
                w.get<c::CsgCombine>(cube)->materials.resize(1);
                w.get<c::CsgCombine>(cube)->materials[0].id = material;
                const auto brush = w.create<jage::scene::Transform, c::CsgBrush>();
                JAGE_CHECK(jage::ecs::set_parent(w, brush, cube));
                const auto panel = w.create<jage::scene::Transform, rn::MeshRenderer>();
                w.get<jage::scene::Transform>(panel)->position = {1, 0, 0.5f};
                w.get<rn::MeshRenderer>(panel)->mesh.id = kBoard;
                w.get<rn::MeshRenderer>(panel)->material.id = material;
                (void)c::update_combines(w, true);
                std::vector<std::uint8_t> px;
                JAGE_CHECK(renderer.render_to_image(w, rs, px, error));
                c::release_combines(w);
                c::release(w);
                return px;
            };
            std::string want;
            for (const char* row : kLetter) { want += row; want += '\n'; }
            struct Turn { const char* side; jage::schema::Quat q; };
            constexpr float kHalf = 0.70710678f;
            const Turn turns[6] = {{"front", {0, 0, 0, 1}}, {"left", {0, kHalf, 0, kHalf}}, {"back", {0, 1, 0, 0}}, {"right", {0, -kHalf, 0, kHalf}}, {"top", {kHalf, 0, 0, kHalf}}, {"bottom", {-kHalf, 0, 0, kHalf}}};
            std::string dump;
            (void)jage::platform::get_env("JAGE_REFERENCE_DUMP", dump);
            for (const Turn& t : turns) {
                const std::vector<std::uint8_t> px = frame(letter_material, t.q);
                if (px.size() != static_cast<std::size_t>(kWidth) * kHeight * 4) { jage::test::check(false, "no picture"); break; }
                if (!dump.empty()) (void)jage::test::dump_reference(dump, std::string("letter-") + t.side + ".rgba", px);
                const std::string cube = read_letter(px, kWidth, 32, 32), panel = read_letter(px, kWidth, 160, 32);
                if (cube != want) std::printf("    %s:\n%s", t.side, cube.c_str());
                JAGE_CHECK(panel == want);
                jage::test::check(cube == want, std::string("the letter on the cube's side ") + t.side + " stands as on the board");
            }
            const std::vector<std::uint8_t> px = frame(round_material, {0, 0, 0, 1});
            if (!dump.empty()) (void)jage::test::dump_reference(dump, "dome.rgba", px);
            const auto level = [&](std::uint32_t x, std::uint32_t y) { return px.empty() ? 0 : static_cast<int>(px[(static_cast<std::size_t>(y) * kWidth + x) * 4]); };
            for (const std::uint32_t left : {32u, 160u}) {
                const int lit_right = level(left + 50, 64), dark_left = level(left + 14, 64), lit_top = level(left + 32, 46), dark_bottom = level(left + 32, 82);
                std::printf("    the dome on the %s: right %d, left %d, top %d, bottom %d\n", left == 32 ? "cube" : "board", lit_right, dark_left, lit_top, dark_bottom);
                JAGE_CHECK(lit_right > dark_left + 20 && lit_top > dark_bottom + 20);
            }
            int off = 0;
            for (std::uint32_t y = 36; y < 92; ++y)
                for (std::uint32_t x = 36; x < 92; ++x) off = std::max(off, std::abs(level(x, y) - level(x + 128, y)));
            std::printf("    the dome on the cube and on the board: %d levels apart at most\n", off);
            JAGE_CHECK(off <= 2);
        }
    }
    if (own_jobs) jage::jobs::stop();
}
