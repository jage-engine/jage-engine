// Which renderers cast a shadow: one the camera does not draw casts nothing, unless it is ShadowsOnly (manual 15, "Who casts").
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/hlod.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace rn = jage::renderer;

namespace {
struct Device {
    std::unique_ptr<jage::rhi::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    Device() {
        device = jage::test::try_create_native_device("shadow-caster-tests", true);
        if (!device) return;
        if (!jage::jobs::started()) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*device);
        std::string error;
        if (!renderer->init(error)) { std::printf("    %s\n", error.c_str()); renderer.reset(); }
    }
};
Device& device() { static Device d; return d; }

// A floor under a sun 40 degrees up, the camera above it looking in; `post` casts a long shadow onto the floor in view.
struct Yard {
    jage::ecs::World world;
    jage::ecs::Entity camera, sun, floor;
    std::uint64_t next_id = 581001;
    std::uint32_t cube = 0, grey = 0;
    explicit Yard(rn::Renderer& renderer) {
        cube = renderer.meshes().add_primitive("test/shadow-casters-cube", rn::make_cube(1));
        grey = material(renderer, "test/shadow-casters-grey", "Lit");
        floor = box(renderer, {0, -0.1f, -8}, {40, 0.2f, 40});
        const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        sun = world.create(light_types);
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-40, 30, 0);
        rn::Light* l = world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 1.5f); l->shadows = true;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        camera = world.create(cam_types);
        jage::scene::Transform* eye = world.get<jage::scene::Transform>(camera);
        eye->position = {0, 6, 6};
        eye->rotation = rn::quat_from_euler_degrees(-30, 0, 0);
        world.advance_tick();
    }
    std::uint32_t material(rn::Renderer& renderer, const char* key, const char* shader) {
        rn::GpuMaterial m;
        m.sampler = renderer.textures().sampler();
        m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.6f;
        return renderer.materials().add(key, m, shader, false, false);
    }
    jage::ecs::Entity box(rn::Renderer& renderer, const jage::schema::Vec3& position, const jage::schema::Vec3& scale, std::uint32_t with = ~0u, bool bound = true) {
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e = world.create(types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = position; t->scale = scale;
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = bound ? next_id : 0x5ad0000000000000ull + next_id;  // an id no test binds
        mr->material.id = next_id + 1;
        next_id += 2;
        if (bound) renderer.bind_mesh(mr->mesh.id, cube);
        renderer.bind_material(mr->material.id, with != ~0u ? with : grey);
        world.advance_tick();
        return e;
    }
    // a tall post in view whose shadow falls across the floor before it
    jage::ecs::Entity post(rn::Renderer& renderer, std::uint32_t with = ~0u, bool bound = true) { return box(renderer, {1, 2, -4}, {0.8f, 4, 0.8f}, with, bound); }
};

// `cached`: the sun and local shadow caches on, as in play
rn::RenderSettings yard_settings(rn::CullStage stage, bool cached = false) {
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 320; s.height = 180;
    s.sun_shadow_cache = cached;
    s.local_shadow_cache = cached;
    s.cull_stage = stage;
    return s;
}
// the bytes of two images more than a few levels apart (every byte when their sizes differ)
std::size_t apart(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    if (a.size() != b.size()) return std::max(a.size(), b.size());
    std::size_t n = 0;
    for (std::size_t i = 0; i < a.size(); ++i) n += std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])) > 6 ? 1u : 0u;
    return n;
}
bool frames(rn::Renderer& r, Yard& yard, rn::CullStage stage, std::vector<std::uint8_t>& image, bool cached = false, int count = 3) {
    std::string error;
    yard.world.advance_tick();
    for (int f = 0; f < count; ++f) if (!r.render_to_image(yard.world, yard_settings(stage, cached), image, error)) { std::printf("    %s\n", error.c_str()); return false; }
    return true;
}
const char* stage_name(rn::CullStage stage) { return stage == rn::CullStage::Gpu ? "GPU" : "CPU"; }
// Counts the Warnings that hold `text` while it lives.
struct Warnings {
    std::string text;
    std::size_t count = 0;
    jage::core::DiagnosticSink previous = nullptr;
    void* previous_user = nullptr;
    explicit Warnings(std::string t) : text(std::move(t)) { previous = jage::core::diagnostic_sink(&previous_user); jage::core::set_diagnostic_sink(&Warnings::sink, this); }
    ~Warnings() { jage::core::set_diagnostic_sink(previous, previous_user); }
    Warnings(const Warnings&) = delete;
    Warnings& operator=(const Warnings&) = delete;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        auto* self = static_cast<Warnings*>(user);
        if (d.severity == jage::core::Severity::Warning && d.message.find(self->text) != std::string_view::npos) ++self->count;
        if (self->previous != nullptr) self->previous(d, self->previous_user);
    }
};
// Renders until the pipeline worker has nothing left, then `after` frames more.
bool until_made(rn::Renderer& r, Yard& yard, rn::CullStage stage, std::vector<std::uint8_t>& image, int after = 3) {
    std::string error;
    for (const jage::test::HangDeadline deadline; r.threaded_jobs_unfinished() > 0 && deadline.open();) {
        jage::platform::sleep_ns(10'000'000);
        if (!r.render_to_image(yard.world, yard_settings(stage, true), image, error)) return false;
    }
    return frames(r, yard, stage, image, true, after);
}
std::vector<rn::CullStage> stages(const Device& d) {
    std::vector<rn::CullStage> out{rn::CullStage::Cpu};
    if (rn::gpu_cull_capable(d.device->capabilities())) out.push_back(rn::CullStage::Gpu);
    else std::printf("    the device has no GPU cull stage: its half skipped\n");
    return out;
}
// The yard with `made` against the yard without the entities it returns: the bytes apart, per cull stage.
void compare(const char* what, const std::function<std::vector<jage::ecs::Entity>(rn::Renderer&, Yard&)>& made, const std::function<void(std::size_t)>& check) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    for (const rn::CullStage stage : stages(d)) {
        Yard yard(renderer);
        const std::vector<jage::ecs::Entity> made_entities = made(renderer, yard);
        std::vector<std::uint8_t> with, without;
        JAGE_CHECK(frames(renderer, yard, stage, with));
        for (const jage::ecs::Entity e : made_entities) yard.world.destroy(e);
        renderer.draw_all_entities();
        JAGE_CHECK(frames(renderer, yard, stage, without));
        const std::size_t n = apart(with, without);
        std::printf("    %s, %s stage: %zu bytes apart from the yard without it\n", what, stage == rn::CullStage::Gpu ? "GPU" : "CPU", n);
        check(n);
    }
}
void casts_nothing(const char* what, const std::function<std::vector<jage::ecs::Entity>(rn::Renderer&, Yard&)>& made) { compare(what, made, [](std::size_t n) { JAGE_CHECK(n == 0); }); }
void casts(const char* what, const std::function<std::vector<jage::ecs::Entity>(rn::Renderer&, Yard&)>& made) { compare(what, made, [](std::size_t n) { JAGE_CHECK(n > 300); }); }
}  // namespace

// The reference: a drawn post casts.
JAGE_TEST(shadows, a_drawn_post_casts_across_the_floor) {
    casts("a drawn post", [](rn::Renderer& r, Yard& y) { return std::vector<jage::ecs::Entity>{y.post(r)}; });
}

// A renderer on no layer is drawn by no camera and casts nothing (the game's way to switch a renderer off).
JAGE_TEST(shadows, a_renderer_on_no_layer_casts_nothing) {
    casts_nothing("a post on no layer", [](rn::Renderer& r, Yard& y) {
        const jage::ecs::Entity p = y.post(r);
        y.world.get<rn::MeshRenderer>(p)->layers = 0;
        return std::vector<jage::ecs::Entity>{p};
    });
}

// A renderer on a layer the camera's mask leaves out is left out of that camera's shadow casters too.
JAGE_TEST(shadows, a_renderer_on_a_layer_the_camera_leaves_out_casts_nothing) {
    casts_nothing("a post on layer 2 under a camera of layer 1", [](rn::Renderer& r, Yard& y) {
        y.world.get<rn::Camera>(y.camera)->layers = 1;
        const jage::ecs::Entity p = y.post(r);
        y.world.get<rn::MeshRenderer>(p)->layers = 2;
        return std::vector<jage::ecs::Entity>{p};
    });
}

// A disabled entity is not extracted: it draws and casts nothing.
JAGE_TEST(shadows, a_disabled_entity_casts_nothing) {
    casts_nothing("a disabled post", [](rn::Renderer& r, Yard& y) {
        const jage::ecs::Entity p = y.post(r);
        y.world.set_enabled(p, false);
        return std::vector<jage::ecs::Entity>{p};
    });
}

// What the editor hides (a hold on the entity) casts nothing in that view.
JAGE_TEST(shadows, an_entity_hidden_in_the_editor_casts_nothing) {
    constexpr std::uint64_t kGroup = 0x5eed5eedull;
    casts_nothing("a post hidden by a hold", [](rn::Renderer& r, Yard& y) {
        const jage::ecs::Entity p = y.post(r);
        r.hold_entity_group(y.world.id(), p.id(), kGroup);
        return std::vector<jage::ecs::Entity>{p};
    });
    if (device().renderer) device().renderer->release_entity_group(kGroup);  // the hold ends with the test, also when a check failed
}

// An entity whose drawing a stand-in or a far-field switch took away casts nothing.
JAGE_TEST(shadows, an_undrawn_entity_casts_nothing) {
    casts_nothing("an undrawn post", [](rn::Renderer& r, Yard& y) {
        const jage::ecs::Entity p = y.post(r);
        const std::uint64_t ids[] = {p.id()};
        r.set_entities_drawn(y.world.id(), ids, false);
        return std::vector<jage::ecs::Entity>{p};
    });
}

// A renderer whose mesh is not bound (missing or not streamed in yet) casts nothing.
JAGE_TEST(shadows, a_renderer_without_its_mesh_casts_nothing) {
    casts_nothing("a post without its mesh", [](rn::Renderer& r, Yard& y) { return std::vector<jage::ecs::Entity>{y.post(r, ~0u, false)}; });
}

// A material the forward pass cannot draw (its pipeline refused) casts nothing, also in the cached shadow maps and in the frame of
// the refusal; one Warning names it; corrected, it draws and casts again.
JAGE_TEST(shadows, a_renderer_whose_material_the_forward_pass_refuses_casts_nothing_and_casts_again_once_corrected) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    for (const rn::CullStage stage : stages(d)) {
        Warnings named("material test/shadow-casters-refused (SimpleLit) is not drawn");
        // a renderer of its own per stage, so each passes through the frame of the refusal
        rn::Renderer r(*d.device);
        std::string error;
        JAGE_CHECK(r.init(error));
        r.refuse_pipelines("material SimpleLit variant");
        Yard yard(r);
        std::vector<std::uint8_t> without, first, with, corrected;
        JAGE_CHECK(frames(r, yard, stage, without, true));
        const std::uint32_t refused = yard.material(r, "test/shadow-casters-refused", "SimpleLit");
        yard.post(r, refused);
        yard.world.advance_tick();
        JAGE_CHECK(r.render_to_image(yard.world, yard_settings(stage, true), first, error));
        JAGE_CHECK(frames(r, yard, stage, with, true, 4));
        // the same material corrected to another shader, whose pipeline the device makes
        r.refuse_pipelines({});
        rn::GpuMaterial m;
        m.sampler = r.textures().sampler();
        m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.6f;
        JAGE_CHECK(r.materials().add("test/shadow-casters-refused", m, "Lit", false, false) == refused);
        JAGE_CHECK(frames(r, yard, stage, corrected, true, 4));
        // one Warning per refused colour pipeline (a stage's draw-run form is a second one), never one a frame or for a depth or equal form
        const std::size_t keys = static_cast<std::size_t>(std::count_if(r.failed_pipelines().begin(), r.failed_pipelines().end(), [](const std::string& f) {
            return f.find("material SimpleLit variant") != std::string::npos && f.find(" equal") == std::string::npos && f.find(" depth alone") == std::string::npos;
        }));
        const std::size_t flash = apart(first, without), kept = apart(with, without), back = apart(corrected, without);
        std::printf("    %s stage, caches on: %zu bytes apart in the frame of the refusal, %zu after it, %zu once corrected; %zu Warnings for %zu refused colour pipelines\n", stage_name(stage), flash, kept, back, named.count, keys);
        JAGE_CHECK(flash == 0 && kept == 0 && back > 1465 && keys >= 1 && named.count == keys);
    }
}

JAGE_TEST(shadows, the_sun_rows_leave_out_a_caster_until_its_forward_pipeline_draws) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer r(*d.device);
    std::string error;
    if (!r.init(error)) { JAGE_CHECK(false); return; }
    Yard yard(r);
    auto s = yard_settings(rn::CullStage::Cpu);
    s.view_work = true;
    std::vector<std::uint8_t> image;
    const auto measure = [&] {
        JAGE_CHECK(r.render_to_image(yard.world, s, image, error));
        const auto row = r.take_view_work(1);
        std::uint64_t triangles = 0;
        JAGE_CHECK(row.find("sun") && !row.find("error"));
        if (row.find("sun")) for (const auto& ring : row.find("sun")->as_array()) triangles += ring.find("triangles")->as_uint();
        JAGE_CHECK(triangles == r.stats().shadow_triangles);
        return triangles;
    };
    const auto floor_triangles = measure();
    r.set_stand_in_surfaces(false);
    r.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
    yard.post(r, yard.material(r, "test/held-caster", "ComplexLit"));
    yard.world.advance_tick();
    const auto pending = measure();
    JAGE_CHECK(r.threaded_jobs_unfinished() != 0 && pending == floor_triangles);
    r.set_threaded_pipelines(false);
    JAGE_CHECK(measure() > pending);
}

// A renderer whose forward pipeline is in the making casts nothing in those frames; once made it casts, in the cached maps too.
JAGE_TEST(shadows, a_renderer_whose_forward_pipeline_is_in_the_making_casts_once_it_draws) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    for (const rn::CullStage stage : stages(d)) {
        // a renderer of its own, so the post's pipeline is new to it
        rn::Renderer r(*d.device);
        std::string error;
        JAGE_CHECK(r.init(error));
        Yard yard(r);
        std::vector<std::uint8_t> without, pending, drawn, reference, scratch;
        JAGE_CHECK(frames(r, yard, stage, scratch));
        const std::uint32_t draws_without = r.stats().shadow_draws;
        JAGE_CHECK(frames(r, yard, stage, without, true));
        r.set_threaded_pipelines(true, 0, 300'000'000);
        yard.post(r, yard.material(r, "test/shadow-casters-late", "ComplexLit"));
        yard.world.advance_tick();
        JAGE_CHECK(r.render_to_image(yard.world, yard_settings(stage, true), pending, error));
        const bool waited = r.threaded_jobs_unfinished() != 0;
        // the skipped buckets leave the counts: an uncached frame while the pipeline is still in the making draws as many as before
        JAGE_CHECK(r.render_to_image(yard.world, yard_settings(stage), scratch, error));
        const std::uint32_t draws_pending = r.stats().shadow_draws;
        JAGE_CHECK(until_made(r, yard, stage, drawn));
        JAGE_CHECK(r.render_to_image(yard.world, yard_settings(stage), reference, error));
        r.set_threaded_pipelines(false);
        const std::size_t first = apart(pending, without), later = apart(drawn, without), cache = apart(drawn, reference);
        std::printf("    %s stage, caches on: in the making %d, %zu bytes apart in its frame, %zu once it draws, %zu from the uncached frame; shadow draws %u without, %u in the making\n", stage_name(stage), waited ? 1 : 0, first, later, cache, draws_without, draws_pending);
        JAGE_CHECK(waited && first == 0 && later > 1465 && cache == 0 && draws_pending == draws_without);
    }
}

// One key of a material in the making (a mirrored instance) leaves the shadows of its drawn renderers in place.
JAGE_TEST(shadows, a_second_key_of_a_material_in_the_making_leaves_the_drawn_renderers_shadows) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    for (const rn::CullStage stage : stages(d)) {
        rn::Renderer r(*d.device);
        std::string error;
        JAGE_CHECK(r.init(error));
        Yard yard(r);
        const std::uint32_t shared = yard.material(r, "test/shadow-casters-shared", "ComplexLit");
        yard.post(r, shared);
        std::vector<std::uint8_t> one, pending, both, reference;
        JAGE_CHECK(frames(r, yard, stage, one, true));
        r.set_threaded_pipelines(true, 0, 300'000'000);
        const jage::ecs::Entity mirrored = yard.box(r, {-2, 2, -6}, {-0.8f, 4, 0.8f}, shared);
        (void)mirrored;
        JAGE_CHECK(r.render_to_image(yard.world, yard_settings(stage, true), pending, error));
        const bool waited = r.threaded_jobs_unfinished() != 0;
        JAGE_CHECK(until_made(r, yard, stage, both));
        JAGE_CHECK(r.render_to_image(yard.world, yard_settings(stage), reference, error));
        r.set_threaded_pipelines(false);
        const std::size_t kept = apart(pending, one), added = apart(both, one), cache = apart(both, reference);
        std::printf("    %s stage: mirrored key in the making %d, %zu bytes apart from the one post's frame, %zu once drawn, %zu from the uncached frame\n", stage_name(stage), waited ? 1 : 0, kept, added, cache);
        JAGE_CHECK(waited && kept == 0 && added > 300 && cache == 0);
    }
}

// A key owed while its stages were made and then no longer asked for (its renderer gone) holds back no later redraw.
JAGE_TEST(shadows, a_forward_key_no_longer_asked_for_holds_back_no_shadow_redraw) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    for (const rn::CullStage stage : stages(d)) {
        rn::Renderer r(*d.device);
        std::string error;
        JAGE_CHECK(r.init(error));
        Yard yard(r);
        std::vector<std::uint8_t> img, reference;
        JAGE_CHECK(frames(r, yard, stage, img, true));
        r.set_threaded_pipelines(true, 0, 200'000'000);
        // emission: a variant whose stages are made off the frame; the post leaves before anyone asks for its pipeline again
        rn::GpuMaterial m;
        m.sampler = r.textures().sampler();
        m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.6f;
        m.emission_color[1] = 0.2f; m.emission_color[3] = 1.0f;
        const jage::ecs::Entity gone = yard.post(r, r.materials().add("test/shadow-casters-gone", m, "Lit", false, false));
        yard.world.advance_tick();
        JAGE_CHECK(r.render_to_image(yard.world, yard_settings(stage, true), img, error));
        yard.world.destroy(gone);
        // the same stages under another shader name: a later pipeline in the making whose arrival must redraw its shadow
        yard.post(r, r.materials().add("test/shadow-casters-after", m, "ComplexLit", false, false));
        JAGE_CHECK(until_made(r, yard, stage, img));
        JAGE_CHECK(r.render_to_image(yard.world, yard_settings(stage), reference, error));
        r.set_threaded_pipelines(false);
        const std::size_t cache = apart(img, reference);
        std::printf("    %s stage: cached frame %zu bytes apart from the uncached one\n", stage_name(stage), cache);
        JAGE_CHECK(cache == 0);
    }
}

// A caster at rest switched off by its layers after its shadow was cached, and a camera that drops its layer, leave the cached maps.
JAGE_TEST(shadows, layers_and_the_camera_mask_reach_the_cached_shadow_maps) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& r = *d.renderer;
    for (const rn::CullStage stage : stages(d)) {
        Yard yard(r);
        std::vector<std::uint8_t> without, img;
        JAGE_CHECK(frames(r, yard, stage, without, true));
        const jage::ecs::Entity p = yard.post(r);
        JAGE_CHECK(frames(r, yard, stage, img, true, 6));
        const std::size_t cast = apart(img, without);
        yard.world.get<rn::MeshRenderer>(p)->layers = 0;
        JAGE_CHECK(frames(r, yard, stage, img, true));
        const std::size_t off = apart(img, without);
        yard.world.get<rn::MeshRenderer>(p)->layers = 2;
        JAGE_CHECK(frames(r, yard, stage, img, true, 6));
        const std::size_t on = apart(img, without);
        yard.world.get<rn::Camera>(yard.camera)->layers = 1;
        JAGE_CHECK(frames(r, yard, stage, img, true));
        const std::size_t masked = apart(img, without);
        std::printf("    %s stage, caches on: %zu bytes cast, %zu at layers 0, %zu on layer 2, %zu under a camera of layer 1\n", stage_name(stage), cast, off, on, masked);
        JAGE_CHECK(cast > 1465 && off == 0 && on == cast && masked == 0);
    }
}

// Two cameras of different masks under one point light: each shows the shadow of exactly what it draws, with the caches on.
JAGE_TEST(shadows, two_cameras_of_different_masks_each_see_the_local_shadow_of_what_they_draw) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& r = *d.renderer;
    for (const rn::CullStage stage : stages(d)) {
        Yard yard(r);
        rn::Camera* frame = yard.world.get<rn::Camera>(yard.camera);
        frame->viewport = {0.5f, 0, 0.5f, 1};
        frame->priority = 1;
        frame->layers = 1;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity left = yard.world.create(cam_types);
        yard.world.get<jage::scene::Transform>(left)->position = {0, 6, 6};
        yard.world.get<jage::scene::Transform>(left)->rotation = rn::quat_from_euler_degrees(-30, 0, 0);
        yard.world.get<rn::Camera>(left)->viewport = {0, 0, 0.5f, 1};
        yard.world.get<rn::Camera>(left)->layers = 3;
        const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity lamp = yard.world.create(light_types);
        yard.world.get<jage::scene::Transform>(lamp)->position = {4, 5, -4};
        rn::Light* l = yard.world.get<rn::Light>(lamp);
        l->kind = rn::LightKind::Point; l->range = 14; rn::set_reference_intensity(*l, 6.0f); l->shadows = true;
        yard.world.get<rn::Light>(yard.sun)->shadows = false;
        const jage::ecs::Entity p = yard.post(r);
        yard.world.get<rn::MeshRenderer>(p)->layers = 2;
        std::vector<std::uint8_t> img, reference;
        JAGE_CHECK(frames(r, yard, stage, img, true, 5));
        std::string error;
        JAGE_CHECK(r.render_to_image(yard.world, yard_settings(stage), reference, error));
        const std::size_t n = apart(img, reference);
        std::printf("    %s stage: cached split screen %zu bytes apart from the uncached one\n", stage_name(stage), n);
        JAGE_CHECK(n == 0);
    }
}

// A LOD group's level the camera does not draw casts nothing: the shadow takes the camera's pick.
JAGE_TEST(shadows, a_lod_level_the_camera_does_not_draw_casts_nothing) {
    casts_nothing("a far level of a near group", [](rn::Renderer& r, Yard& y) {
        const jage::ecs::TypeId group_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::LodGroup>()};
        const jage::ecs::Entity group = y.world.create(group_types);
        const jage::schema::Vec3 at{-3, 0.4f, -3};
        y.world.get<jage::scene::Transform>(group)->position = at;
        rn::LodGroup* g = y.world.get<rn::LodGroup>(group);
        g->size = 1;
        g->levels.push_back({0.001f, 0});
        g->levels.push_back({0.0001f, 0});
        const jage::ecs::Entity near_level = y.box(r, at, {0.8f, 0.8f, 0.8f});
        const jage::ecs::Entity far_level = y.post(r);
        JAGE_CHECK(y.world.add(near_level, jage::ecs::type_id<rn::LodMember>()) && y.world.add(far_level, jage::ecs::type_id<rn::LodMember>()));
        *y.world.get<rn::LodMember>(near_level) = rn::LodMember{jage::schema::EntityRef{group.id()}, 0};
        *y.world.get<rn::LodMember>(far_level) = rn::LodMember{jage::schema::EntityRef{group.id()}, 1};
        return std::vector<jage::ecs::Entity>{far_level};
    });
}

// ShadowsOnly casts without being drawn: its image is the drawn post's shadow without the post.
JAGE_TEST(shadows, a_shadows_only_renderer_casts) {
    casts("a ShadowsOnly post", [](rn::Renderer& r, Yard& y) {
        const jage::ecs::Entity p = y.post(r);
        y.world.get<rn::MeshRenderer>(p)->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
        return std::vector<jage::ecs::Entity>{p};
    });
}

// A caster behind the camera casts into the view: the frustum culls what is drawn, not who casts.
JAGE_TEST(shadows, a_caster_outside_the_view_casts_into_it) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    for (const rn::CullStage stage : stages(d)) {
        Yard yard(renderer);
        std::vector<std::uint8_t> empty, on, only;
        JAGE_CHECK(frames(renderer, yard, stage, empty));
        const jage::ecs::Entity tower = yard.box(renderer, {0, 5, 10}, {2, 10, 2});
        JAGE_CHECK(frames(renderer, yard, stage, on));
        yard.world.get<rn::MeshRenderer>(tower)->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
        JAGE_CHECK(frames(renderer, yard, stage, only));
        const std::size_t cast = apart(on, empty), seen = apart(on, only);
        std::printf("    a tower behind the camera, %s stage: %zu bytes of shadow, %zu bytes of its own drawing\n", stage == rn::CullStage::Gpu ? "GPU" : "CPU", cast, seen);
        JAGE_CHECK(cast > 300 && seen == 0);
    }
}

namespace {
std::uint32_t buried_cylinder(rn::Renderer& r) {
    constexpr std::uint32_t sides = 32;
    std::vector<rn::GpuVertex> vertices;
    std::vector<std::uint32_t> indices;
    for (std::uint32_t i = 0; i <= sides; ++i) {
        const float u = static_cast<float>(i) / sides;
        double s = 0, c = 1;
        jage::core::detmath::sincos(6.283185307179586 * (i == sides ? 0.0 : static_cast<double>(u)), s, c);
        const float x = static_cast<float>(c), z = static_cast<float>(s);
        for (const float v : {0.0f, 1.0f})
            vertices.push_back({0.45f * x, 3 * v - 1, 0.45f * z, x, 0, z, -z, 0, x, -1, u, v, 0, 0, 0xFFFFFFFFu, 0});
        const std::uint32_t a = 2 * i;
        if (i < sides) indices.insert(indices.end(), {a, a + 1, a + 2, a + 2, a + 1, a + 3});
        if (i > 0 && i < sides - 1) indices.insert(indices.end(), {0, a, a + 2, 1, a + 3, a + 1});
    }
    return r.meshes().add_vertices("test/buried-cylinder", vertices, indices);
}

std::uint32_t cylinder_graph(rn::Renderer& r, const char* name, bool search, bool clip) {
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;
    using json::Value;
    sg::Graph g = sg::new_graph(name, sg::TargetMaterial::Lit);
    g.target.render_face = sg::RenderFace::Both;
    g.target.alpha_clip = clip;
    std::string error, height, position, uv;
    JAGE_CHECK(sg::add_property(g, "texture2d", "Height", "_Height", height, error));
    JAGE_CHECK(sg::add_node(g, "Position", 0, 0, Value(json::Object{{"space", Value("object")}}), position, error));
    JAGE_CHECK(sg::add_node(g, "UV", 0, 0, Value(json::Object{}), uv, error));
    const auto connect = [&](const char* function, const std::string& body, const char* type, const std::string& from, const std::string& to) {
        const Value in(json::Object{{"id", Value(0)}, {"name", Value("In")}, {"type", Value(type)}});
        const Value out(json::Object{{"id", Value(1)}, {"name", Value("Out")}, {"type", Value("vector3")}});
        const json::Object settings{{"function", Value(function)}, {"source_type", Value("string")}, {"body", Value(body)},
                                    {"inputs", Value(json::Array{in})}, {"outputs", Value(json::Array{out})}};
        std::string node;
        JAGE_CHECK(sg::add_node(g, "CustomFunction", 0, 0, Value(settings), node, error));
        JAGE_CHECK(sg::connect(g, from, 0, node, 0, error) && sg::connect(g, node, 1, to, 0, error));
    };
    // A measurable difference between the straight stand-in and the graph, at rest.
    connect("Lean", "Out = In + float3(In.y * 0.08, 0.0, 0.0);", "vector3", position, g.vertex_blocks.front());
    const std::string guard = search ? "In.y >= 0.0" : "false";
    connect("TraceHeight", "float2 p = In;\nif (" + guard + ") {\n"
            "    float layers = ceil(3.0 + 9.0 * saturate(In.y));\n"
            "    float height = 1.0;\n"
            "    for (float layer = 0.0; layer < layers && layer < height * layers; layer += 1.0) {\n"
            "        height = sg_sample_texture2d_lod(_Height, _Height_sampler, p, 0.0).r;\n"
            "        p.x += 0.25 / layers;\n"
            "    }\n}\n"
            "Out = sg_sample_texture2d_lod(_Height, _Height_sampler, p, 0.0).ggg;", "vector2", uv, g.fragment_blocks.front());
    if (clip) {
        std::string alpha, threshold;
        JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Alpha", alpha, error));
        JAGE_CHECK(sg::add_block(g, "SurfaceDescription.AlphaClipThreshold", threshold, error));
    }
    Value material = sg::default_material(g, name, name);
    material.set("textures", Value(json::Object{{"_Height", Value("test/cylinder-height")}}));
    std::vector<std::string> issues;
    const auto index = rn::add_graph_material(r.materials(), r.textures(), name, g, name, material, {}, {}, issues);
    for (const auto& issue : issues) std::printf("    %s\n", issue.c_str());
    JAGE_CHECK(issues.empty());
    return index;
}

struct CylinderFrame {
    std::vector<std::uint8_t> image;
    std::vector<float> depths;
    void read(rn::Renderer& r, const char* name, const char* phase) {
        std::uint32_t side = 0;
        std::vector<float> atlas;
        if (!r.read_shadow_atlas(atlas, side)) { JAGE_CHECK(false); return; }
        for (const rn::ShadowView& v : r.shadow_views()) {
            if (v.kind != 0 || v.layer == 2 || v.strip) continue;
            for (std::uint32_t y = 0; y < v.size; ++y) {
                const auto row = atlas.begin() + (v.y + y) * side + v.x;
                depths.insert(depths.end(), row, row + v.size);
            }
        }
        const auto written = std::count_if(depths.begin(), depths.end(), [](float d) { return d < 1.0f; });
        const auto& st = r.stats();
        std::printf("    %s %s: %llu unfinished, %u stand-ins, %u sun draws, %u cached, %td depths, visibility %d\n", name, phase,
                    static_cast<unsigned long long>(r.off_frame_work().unfinished), st.stand_in_draws, st.sun_shadow_draws, st.sun_shadow_views_cached, written, st.sun_visibility ? 1 : 0);
        JAGE_CHECK(written > 100 && image.size() == 320 * 180 * 4);
    }
};

struct CylinderRun { CylinderFrame first, ready, fresh; };

void compare_cylinder(const char* name, const char* phase, const CylinderFrame& a, const CylinderFrame& b) {
    if (a.image.size() != 320 * 180 * 4 || a.image.size() != b.image.size() || a.depths.size() != b.depths.size()) { JAGE_CHECK(false); return; }
    std::size_t mesh = 0, floor = 0, depths = 0;
    for (std::size_t i = 0; i < a.depths.size(); ++i) if (!(std::abs(a.depths[i] - b.depths[i]) <= 1e-5f)) ++depths;
    for (int y = 0; y < 180; ++y) for (int x = 0; x < 320; ++x) {
        const std::size_t at = static_cast<std::size_t>(y * 320 + x) * 4;
        if (std::abs(static_cast<int>(a.image[at]) - b.image[at]) <= 4) continue;
        if (x >= 151 && x < 169 && y >= 64 && y < 121) ++mesh;
        if (std::abs(x - 160) >= 30 && y >= 90) ++floor;
    }
    std::printf("    %s %s: %zu depths, %zu cylinder and %zu ground pixels differ\n", name, phase, depths, mesh, floor);
    JAGE_CHECK(depths == 0 && mesh == 0 && floor == 0);
}
}  // namespace

JAGE_TEST(shadows, a_colour_texture_search_keeps_the_same_sun_shadow_on_a_buried_cylinder_and_the_ground) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer r(*d.device);
    std::string error;
    if (!r.init(error) || !r.make_stand_in_surfaces()) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
    Yard yard(r);
    yard.world.get<rn::MeshRenderer>(yard.floor)->shadow_casting_mode = rn::ShadowCastingMode::Off;
    auto* eye = yard.world.get<jage::scene::Transform>(yard.camera);
    eye->position = {0, 1.7f, 3.8f};
    eye->rotation = rn::quat_from_euler_degrees(-14, 0, 0);
    yard.world.get<jage::scene::Transform>(yard.sun)->rotation = rn::quat_from_euler_degrees(-40, 65, 0);
    const auto mesh = buried_cylinder(r);
    JAGE_CHECK(mesh != 0);
    const auto place = [&](std::uint32_t material) {
        const auto e = yard.box(r, {0, 0, 0}, {1, 1, 1}, material);
        r.bind_mesh(yard.world.get<rn::MeshRenderer>(e)->mesh.id, mesh);
        yard.world.advance_tick();
        return e;
    };
    // Red varies with height. Green, sampled at the UV found, keeps the albedo identical.
    std::vector<std::uint8_t> pixels;
    for (int i = 0; i < 64; ++i) pixels.insert(pixels.end(), {static_cast<std::uint8_t>(64 + (37 * i) % 176), 160, 0, 255});
    JAGE_CHECK(r.textures().add_rgba8("test/cylinder-height", 8, 8, pixels, false) != 0);
    rn::RenderSettings settings = yard_settings(rn::CullStage::Auto, true);
    settings.depth_normals_prepass = settings.sun_visibility = true;
    settings.shadow_levels = 1;
    settings.shadow_distance = 9;
    settings.shadow_level_resolution = 512;
    r.set_stand_in_surfaces(true);
    r.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
    const auto draw = [&](std::vector<std::uint8_t>& image) {
        if (!r.render_to_image(yard.world, settings, image, error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); }
    };
    const auto settle = [&](std::vector<std::uint8_t>& image) {
        for (const jage::test::HangDeadline deadline(120.0); deadline.open();) {
            const auto before = r.off_frame_work();
            draw(image);
            if (r.step_threaded_pipelines()) continue;
            const auto after = r.off_frame_work();
            if (after.unfinished == 0 && before.asked == after.asked && before.unfinished == 0) return;
        }
        JAGE_CHECK(false);
    };
    // Prime the shared plain surfaces and both generic shadow pipelines before any graph is registered.
    std::vector<std::uint8_t> scratch;
    for (const bool clip : {false, true}) {
        jage::shadergraph::MaterialOptions options;
        options.face = jage::shadergraph::RenderFace::Both;
        options.alpha_clip = clip;
        rn::GpuMaterial m = rn::graph_material_record(options);
        m.sampler = r.textures().sampler();
        const auto warm = place(r.materials().add(clip ? "test/solid-cutout" : "test/solid", m, "Lit", false, true));
        settle(scratch);
        yard.world.destroy(warm);
    }
    const auto run = [&](const char* name, bool search, bool clip) {
        CylinderRun out;
        const auto material = cylinder_graph(r, name, search, clip);
        // Rebinding a live caster counts as movement and puts it in the moving tile.
        const auto post = place(material);
        const auto asset = yard.world.get<rn::MeshRenderer>(post)->material.id;
        settings.sun_shadow_cache = true;
        draw(out.first.image);
        out.first.read(r, name, "first");
        JAGE_CHECK(r.threaded_jobs_unfinished() != 0 && r.stats().stand_in_draws > 0);
        const auto caster = [&](bool stand_in) {
            return std::any_of(r.shadow_buckets().begin(), r.shadow_buckets().end(), [&](const rn::Bucket& b) {
                return b.material == material && b.outline == clip && (stand_in ? b.stands_for != 0xFFFFFFFFu : b.program >= rn::Renderer::kMaterialPrograms);
            });
        };
        JAGE_CHECK(caster(true));
        settle(scratch);
        draw(out.ready.image);
        out.ready.read(r, name, "ready");
        JAGE_CHECK(r.material_programs(asset) == rn::MaterialPrograms::Made && r.stats().stand_in_draws == 0 && r.off_frame_work().unfinished == 0);
        JAGE_CHECK(r.stats().sun_shadow_views_cached > 0 && r.failed_pipelines().empty());
        settings.sun_shadow_cache = false;
        draw(out.fresh.image);
        out.fresh.read(r, name, "redrawn");
        JAGE_CHECK(caster(false) && r.stats().sun_shadow_draws > 0 && r.off_frame_work().unfinished == 0);
        JAGE_CHECK(out.first.depths != out.fresh.depths);
        compare_cylinder(name, "cache vs redraw", out.ready, out.fresh);
        if (!search) {
            yard.world.get<rn::MeshRenderer>(post)->shadow_casting_mode = rn::ShadowCastingMode::Off;
            yard.world.advance_tick();
            settle(scratch);
            std::size_t shaded = 0;
            if (scratch.size() == 320 * 180 * 4 && scratch.size() == out.fresh.image.size()) {
                for (int y = 90; y < 180; ++y) for (int x = 0; x < 320; ++x) {
                    const std::size_t at = static_cast<std::size_t>(y * 320 + x) * 4;
                    if (std::abs(x - 160) >= 30 && scratch[at] > out.fresh.image[at] + 8) ++shaded;
                }
            }
            std::printf("    %zu ground pixels darkened by the cylinder\n", shaded);
            JAGE_CHECK(shaded > 50);
        }
        yard.world.destroy(post);
        return out;
    };
    const CylinderRun plain = run("test/no-search", false, false);
    for (const bool clip : {false, true}) {
        const char* name = clip ? "test/clipped-search" : "test/opaque-search";
        const CylinderRun searched = run(name, true, clip);
        compare_cylinder(name, "first vs no search", plain.first, searched.first);
        compare_cylinder(name, "ready vs no search", plain.ready, searched.ready);
        compare_cylinder(name, "redrawn vs no search", plain.fresh, searched.fresh);
    }
    r.set_threaded_pipelines(false);
}

namespace {
// A procedural source on layer 4 that draws nothing (no mesh): what it adds is its layer, as the terrain's draws do.
struct LayerFourGround final : rn::ProceduralSource {
    void collect(rn::Renderer&, const rn::ProceduralView&, std::vector<rn::ProceduralDraw>& out) override {
        rn::ProceduralDraw d;
        d.mesh = 0xFFFFFFFFu;
        d.layers = 4;
        out.push_back(d);
    }
    void record(rn::Renderer&, const rn::ProceduralView&, std::vector<jage::rendergraph::ResourceUse>&) override {}
};
}  // namespace

// Two cameras whose masks differ only on the terrain's layer draw their own spot and point tiles; equal masks share them.
JAGE_TEST(shadows, two_cameras_whose_masks_differ_only_on_the_terrains_layer_draw_their_own_local_tiles) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer r(*d.device);
    std::string error;
    JAGE_CHECK(r.init(error));
    Yard yard(r);
    rn::Camera* frame = yard.world.get<rn::Camera>(yard.camera);
    frame->viewport = {0.5f, 0, 0.5f, 1};
    frame->priority = 1;
    frame->layers = 1;
    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity left = yard.world.create(cam_types);
    yard.world.get<jage::scene::Transform>(left)->position = {0, 6, 6};
    yard.world.get<jage::scene::Transform>(left)->rotation = rn::quat_from_euler_degrees(-30, 0, 0);
    yard.world.get<rn::Camera>(left)->viewport = {0, 0, 0.5f, 1};
    yard.world.get<rn::Camera>(left)->layers = 5;
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity lamp = yard.world.create(light_types);
    yard.world.get<jage::scene::Transform>(lamp)->position = {4, 5, -4};
    rn::Light* l = yard.world.get<rn::Light>(lamp);
    l->kind = rn::LightKind::Point; l->range = 14; rn::set_reference_intensity(*l, 6.0f); l->shadows = true;
    yard.world.get<rn::Light>(yard.sun)->shadows = false;
    yard.post(r);
    const auto redrawn = [&](std::uint32_t& views) {
        std::vector<std::uint8_t> img;
        views = 0;
        if (!frames(r, yard, rn::CullStage::Cpu, img, true, 6)) return false;
        for (int f = 0; f < 3; ++f) {
            if (!r.render_to_image(yard.world, yard_settings(rn::CullStage::Cpu, true), img, error)) return false;
            views += r.stats().local_shadow_views_rendered;
        }
        return true;
    };
    std::uint32_t shared = 0, own = 0;
    JAGE_CHECK(redrawn(shared));
    LayerFourGround ground;
    r.add_procedural_source(&ground);
    const auto before = r.local_shadow_views_drawn();
    JAGE_CHECK(redrawn(own));
    const auto placed = r.local_shadow_views_drawn() - before;
    r.remove_procedural_source(&ground);
    std::printf("    masks 1 and 5, casters on layer 1: %u local views drawn in 3 settled frames; with a layer 4 ground: %u, %llu on placement\n", shared, own, static_cast<unsigned long long>(placed));
    JAGE_CHECK(shared == 0 && placed >= 6 && own == 0);
}

namespace {
// A ball of three mesh levels, or its levels as single meshes
constexpr float kBallFractions[3] = {1.0f, 0.15f, 0.05f};
std::uint32_t ball_mesh(rn::Renderer& r, int only = -1) {
    jage::assets::MeshBlob blob;
    const std::uint32_t segments[3] = {48, 16, 8};
    for (int i = 0; i < 3; ++i) {
        if (only >= 0 && i != only) continue;
        jage::assets::LodLevel l;
        l.mesh = rn::make_sphere(0.5f, segments[i], segments[i] / 2);
        l.screen_fraction = only >= 0 ? 1.0f : kBallFractions[i];
        blob.lods.push_back(std::move(l));
    }
    return r.meshes().add("test/shadow-casters-ball" + std::to_string(only), blob);
}
std::uint64_t triangles_of(rn::Renderer& r, std::uint32_t mesh, std::size_t level = 0) { return r.meshes().mesh(mesh)->lods[level].index_count / 3; }
jage::ecs::Entity place(rn::Renderer& r, Yard& y, std::uint32_t mesh, const jage::schema::Vec3& at, float size) {
    const jage::ecs::Entity e = y.box(r, at, {size, size, size});
    r.bind_mesh(y.world.get<rn::MeshRenderer>(e)->mesh.id, mesh);
    return e;
}
float sphere_of(rn::Renderer& r, std::uint32_t mesh) { return r.meshes().mesh(mesh)->bounds_radius; }
// The level whose fraction `radius` stays under where 1080 lines span twice `half` metres
std::size_t level_at(float radius, float half) { return radius >= kBallFractions[1] * half ? 0 : radius >= kBallFractions[2] * half ? 1 : 2; }
// The shadow triangles of a frame drawn whole, on the GPU stage once its counts are back
std::uint64_t shadow_triangles(rn::Renderer& r, Yard& y, rn::CullStage stage, float texels, bool groups) {
    rn::RenderSettings s = yard_settings(stage);
    s.shadow_lod_threshold = texels;
    s.shadow_lod_groups = groups;
    std::vector<std::uint8_t> image;
    std::string error;
    y.world.advance_tick();
    for (int f = 0; f < 8; ++f) JAGE_CHECK(r.render_to_image(y.world, s, image, error));
    return r.stats().shadow_triangles;
}
std::uint64_t added_triangles(rn::Renderer& r, Yard& y, rn::CullStage stage, float texels, const std::vector<jage::ecs::Entity>& of, bool groups = false) {
    const std::uint64_t with = shadow_triangles(r, y, stage, texels, groups);
    std::vector<std::uint32_t> layers;
    for (const jage::ecs::Entity e : of) layers.push_back(std::exchange(y.world.get<rn::MeshRenderer>(e)->layers, 0u));
    const std::uint64_t without = shadow_triangles(r, y, stage, texels, groups);
    for (std::size_t i = 0; i < of.size(); ++i) y.world.get<rn::MeshRenderer>(of[i])->layers = layers[i];
    return with - without;
}
}  // namespace

namespace {
// Two material names for one generated file. The second always draws both of its shadow stages.
struct GraphCaster {
    std::uint32_t material = 0, both = 0;
    std::string name, shader;
    GraphCaster(rn::Renderer& r, std::string key, bool move = false, bool discard = false) : name(std::move(key)) {
        namespace sg = jage::shadergraph;
        namespace json = jage::core::json;
        using json::Value;
        sg::Graph g = sg::new_graph(name, sg::TargetMaterial::Lit);
        std::string error, uv, alpha, threshold;
        JAGE_CHECK(sg::add_node(g, "UV", 0, 0, Value(json::Object{}), uv, error));
        JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Alpha", alpha, error));
        JAGE_CHECK(sg::add_block(g, "SurfaceDescription.AlphaClipThreshold", threshold, error));
        JAGE_CHECK(sg::connect(g, uv, 0, alpha, 0, error));
        if (move || discard) {
            std::string node, position;
            const Value in(json::Object{{"id", Value(0)}, {"name", Value("In")}, {"type", Value("vector3")}});
            const Value out(json::Object{{"id", Value(1)}, {"name", Value("Out")}, {"type", Value("vector3")}});
            const char* body = move ? "Out = In + float3(0.3, 0.0, 0.0);" : "if (In.x < 0.5) discard; Out = In;";
            const json::Object settings{{"function", Value("Caster")}, {"source_type", Value("string")}, {"body", Value(body)},
                                        {"inputs", Value(json::Array{in})}, {"outputs", Value(json::Array{out})}};
            JAGE_CHECK(sg::add_node(g, "CustomFunction", 0, 0, Value(settings), node, error));
            if (move) JAGE_CHECK(sg::add_node(g, "Position", 0, 0, Value(json::Object{{"space", Value("object")}}), position, error));
            JAGE_CHECK(sg::connect(g, move ? position : uv, 0, node, 0, error));
            JAGE_CHECK(sg::connect(g, node, 1, move ? g.vertex_blocks.front() : g.fragment_blocks.front(), 0, error));
        }
        std::vector<std::string> issues;
        material = rn::add_graph_material(r.materials(), r.textures(), name, g, name, sg::default_material(g, name, name), {}, {}, issues);
        shader = r.materials().shader_of(material);
        const auto* graph = r.materials().graph_shader(shader);
        if (!issues.empty() || !graph) { JAGE_CHECK(false); return; }
        auto full = *graph;
        full.requirements &= ~static_cast<std::uint32_t>(sg::kSharedShadowDepth);
        r.materials().set_graph_shader(shader + "-both", std::move(full));
        both = r.materials().add_graph(name + "-both", *r.materials().record(material), shader + "-both", false, false, {}, {});
    }
    void clip(rn::Renderer& r, bool on, bool reference = false) const {
        const auto handle = reference ? both : material;
        const std::string suffix = reference ? "-both" : "";
        auto m = *r.materials().record(handle);
        if (on) m.flags |= rn::kAlphaClip;
        else m.flags &= ~static_cast<std::uint32_t>(rn::kAlphaClip);
        JAGE_CHECK(r.materials().add_graph(name + suffix, m, shader + suffix, false, false, {}, {}) == handle);
    }
};

struct CasterYard : Yard {
    rn::Renderer& r;
    rn::RenderSettings settings;
    jage::ecs::Entity caster;
    std::uint32_t current = ~0u;
    explicit CasterYard(rn::Renderer& renderer, rn::CullStage stage = rn::CullStage::Cpu)
        : Yard(renderer), r(renderer), settings(yard_settings(stage)), caster(post(r)) {
        world.get<rn::MeshRenderer>(floor)->shadow_casting_mode = rn::ShadowCastingMode::Off;
        settings.shadow_levels = 1;
        settings.shadow_level_resolution = 512;
        settings.shadow_distance = 24;
        settings.shadow_lod_threshold = 0;
    }
    std::vector<float> depths(std::uint32_t mat) {
        if (std::exchange(current, mat) != mat) r.bind_material(world.get_read<rn::MeshRenderer>(caster)->material.id, mat);
        world.advance_tick();
        std::string error;
        std::vector<std::uint8_t> image;
        std::vector<float> atlas;
        std::uint32_t side = 0;
        JAGE_CHECK(r.render_to_image(world, settings, image, error));
        JAGE_CHECK(r.read_shadow_atlas(atlas, side) && !atlas.empty() && std::ranges::count_if(atlas, [](float z) { return z < 1; }) > 20);
        return atlas;
    }
    void route(std::uint32_t material, bool shared, bool depth) const {
        std::size_t count = 0;
        for (const rn::Bucket& b : r.shadow_buckets()) if (b.material == material) {
            ++count;
            JAGE_CHECK(shared ? b.program == rn::Renderer::kLitProgram : b.program >= rn::Renderer::kMaterialPrograms);
            JAGE_CHECK(b.shared_graph_shadow == shared);
            if (shared && b.instance_count != 0) JAGE_CHECK(b.outline != depth);
            if (!shared) JAGE_CHECK(((b.variant & rn::kLitGraphOpaque) != 0) == depth);
        }
        JAGE_CHECK(count > 0);
    }
};

constexpr std::uint64_t kSphereMaterial = 591000;
void place_spheres(rn::Renderer& r, Yard& y) {
    y.world.get<rn::MeshRenderer>(y.floor)->shadow_casting_mode = rn::ShadowCastingMode::Off;
    const auto mesh = r.meshes().add_primitive("test/shadow-cost", rn::make_sphere(0.65f, 64, 32));
    for (int i = 0; i < 96; ++i) {
        const auto e = place(r, y, mesh, {1.25f * (static_cast<float>(i % 12) - 5.5f), 1, -2.0f - 1.25f * static_cast<float>(i / 12)}, 1);
        auto* mr = y.world.get<rn::MeshRenderer>(e);
        mr->material.id = kSphereMaterial;
        mr->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
    }
}

rn::RenderSettings sphere_settings(const char* tier) {
    rn::QualityRequest q;
    q.tier = tier;
    q.profile = "desktop";
    auto s = rn::resolve_quality(q).settings;
    s.sun_shadow_cache = false;
    s.width = 320;
    s.height = 180;
    return s;
}

void same_atlas(const std::vector<float>& a, const std::vector<float>& b) {
    std::size_t different = 0, coverage = 0, peak = 0;
    for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
        if (std::memcmp(&a[i], &b[i], sizeof(float)) == 0) continue;
        if (different == 0 || std::abs(a[i] - b[i]) > std::abs(a[peak] - b[peak])) peak = i;
        ++different;
        if ((a[i] < 1) != (b[i] < 1)) ++coverage;
    }
    std::printf("    sun atlas: %zu / %zu depths differ, %zu coverage changes\n", different, a.size(), coverage);
    if (different != 0) std::printf("    largest difference at %zu: %.9g vs %.9g\n", peak, static_cast<double>(a[peak]), static_cast<double>(b[peak]));
    JAGE_CHECK(!a.empty() && a.size() == b.size() && different == 0);
}
}  // namespace

JAGE_TEST(shadows, a_solid_graph_uses_lit_casters_with_identical_depths) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    auto& r = *d.renderer;
    GraphCaster g(r, "solid-caster");
    for (const auto stage : stages(d)) {
        CasterYard y(r, stage);
        const auto full = y.depths(g.both);
        y.route(g.both, false, false);
        same_atlas(full, y.depths(y.grey));
        same_atlas(full, y.depths(g.material));
        y.route(g.material, true, true);
    }
}

JAGE_TEST(shadows, a_solid_graph_keeps_the_depth_of_steep_triangles) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    auto& r = *d.renderer;
    Yard y(r);
    const GraphCaster g(r, "steep-caster");
    place_spheres(r, y);
    const auto settings = sphere_settings("low");
    const auto draw = [&](std::uint32_t mat) {
        r.bind_material(kSphereMaterial, mat);
        y.world.advance_tick();
        std::string error;
        std::vector<std::uint8_t> image;
        std::vector<float> atlas;
        std::uint32_t side = 0;
        JAGE_CHECK(r.render_to_image(y.world, settings, image, error));
        JAGE_CHECK(r.read_shadow_atlas(atlas, side) && std::ranges::count_if(atlas, [](float z) { return z < 1; }) > 100);
        return atlas;
    };
    const auto original = draw(g.both);
    same_atlas(original, draw(g.material));
    for (const auto& b : r.shadow_buckets()) JAGE_CHECK(b.program == rn::Renderer::kLitProgram);
}

JAGE_TEST(shadows, a_displaced_graph_keeps_its_vertex_and_writes_depth_without_a_mask) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    auto& r = *d.renderer;
    CasterYard y(r);
    GraphCaster g(r, "offset-caster", true);
    const auto full = y.depths(g.both);
    JAGE_CHECK(full != y.depths(y.grey));
    same_atlas(full, y.depths(g.material));
    y.route(g.material, false, true);
    g.clip(r, true);
    JAGE_CHECK(full != y.depths(g.material));
    y.route(g.material, false, false);
}

JAGE_TEST(shadows, a_graphs_alpha_switch_changes_the_cached_shadow_on_the_next_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    auto& r = *d.renderer;
    GraphCaster g(r, "switched-caster");
    for (const auto stage : stages(d)) {
        CasterYard y(r, stage);
        y.settings.sun_shadow_cache = true;
        const auto solid = y.depths(g.material);
        y.route(g.material, true, true);
        same_atlas(solid, y.depths(g.material));
        JAGE_CHECK(r.stats().sun_shadow_views_cached > 0);
        g.clip(r, true);
        const auto mask = y.depths(g.material);
        y.route(g.material, false, false);
        g.clip(r, false);
        const auto restored = y.depths(g.material);
        y.route(g.material, true, true);
        // Compare both states with the original stages after the same edits.
        JAGE_CHECK(mask != restored);
        same_atlas(restored, y.depths(g.both));
        g.clip(r, true, true);
        same_atlas(mask, y.depths(g.both));
        g.clip(r, false, true);
    }
}

JAGE_TEST(shadows, a_graphs_custom_discard_cuts_the_shadow_even_with_alpha_clip_off) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    auto& r = *d.renderer;
    CasterYard y(r);
    GraphCaster g(r, "discard-caster", false, true);
    const auto full = y.depths(g.both);
    JAGE_CHECK(full != y.depths(y.grey));
    same_atlas(full, y.depths(g.material));
    y.route(g.material, false, false);
}

JAGE_TEST(shadows, a_solid_graph_shares_the_lod_dither_in_both_halves_of_a_fade) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    auto& r = *d.renderer;
    CasterYard y(r);
    GraphCaster g(r, "fading-caster");
    auto* mr = y.world.get<rn::MeshRenderer>(y.caster);
    r.bind_mesh(mr->mesh.id, ball_mesh(r));
    mr->lod_fade_width = 1;
    auto* tr = y.world.get<jage::scene::Transform>(y.caster);
    tr->scale = {4, 4, 4};
    tr->position = {0, 3, 0.8f};
    y.settings.lod_cross_fade = true;
    const auto full = y.depths(g.both);
    same_atlas(full, y.depths(g.material));
    y.route(g.material, true, false);
    bool positive = false, negative = false;
    for (const auto& b : r.shadow_buckets()) for (std::uint32_t k = 0; k < b.instance_count; ++k) {
        const float f = r.drawn_record(b, k).lod_fade;
        positive |= b.outline && f > 0;
        negative |= b.outline && f < 0;
    }
    JAGE_CHECK(positive && negative);
}

// Run alone on an idle device, without validation. Rotate the three materials through every place in the order.
JAGE_TEST(shadowcost, graph_against_lit) {
    namespace rg = jage::rendergraph;
    namespace rh = jage::rhi;
    auto dev = jage::test::try_create_native_device("shadow-cost");
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer r(*dev);
    std::string error;
    if (!r.init(error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
    Yard y(r);
    const GraphCaster g(r, "cost-caster");
    const std::uint32_t materials[] = {g.both, g.material, y.grey};
    place_spheres(r, y);
    const auto median = [](std::vector<std::uint64_t>& samples) {
        std::ranges::sort(samples);
        return samples.empty() ? 0.0 : static_cast<double>(samples[samples.size() / 2]) * 1e-6;
    };
    for (const char* tier : {"low", "medium", "high"}) {
        const auto s = sphere_settings(tier);
        rh::TextureDesc td;
        td.width = s.width;
        td.height = s.height;
        td.format = rh::Format::RGBA16Float;
        td.usage = rh::TextureUsage::CopyDest | rh::TextureUsage::CopySource;
        td.name = "shadow-cost-target";
        const auto target = dev->create_texture(td);
        std::vector<std::uint64_t> times[3];
        std::vector<float> original, plain;
        constexpr int order[] = {0, 1, 2, 1, 2, 0, 2, 0, 1, 2, 1, 0, 0, 2, 1, 1, 0, 2};
        constexpr std::uint32_t cycle = std::size(order), warm = 2 * cycle, end = warm + 32 * cycle;
        std::uint32_t draws = 0;
        std::uint64_t triangles = 0;
        rg::Graph graph(*dev);
        graph.set_gpu_timing(rg::GpuTiming::On);
        for (std::uint32_t f = 0; f < end + dev->frames_in_flight(); ++f) {
            const int which = order[f % cycle];
            r.bind_material(kSphereMaterial, materials[which]);
            y.world.advance_tick();
            dev->begin_frame();
            graph.begin();
            const auto id = graph.import_texture(target, rh::ResourceState::Common, "shadow-cost-target");
            r.render(y.world, graph, id, s);
            graph.export_resource(id, rh::ResourceState::Common);
            const bool ok = graph.compile();
            if (ok) graph.execute();
            dev->end_frame();
            JAGE_CHECK(ok);
            if (f >= cycle - 1 && f < cycle + 3) {
                dev->wait_idle();
                const auto& stats = r.stats();
                std::printf("    %s form=%d atlas=%u views=%u draws=%u triangles=%llu\n", tier, which,
                            stats.shadow_atlas, stats.shadow_views, stats.sun_shadow_draws, static_cast<unsigned long long>(stats.shadow_triangles));
                if (f == cycle - 1) { draws = stats.sun_shadow_draws; triangles = stats.shadow_triangles; }
                JAGE_CHECK(draws > 0 && triangles > 0 && draws == stats.sun_shadow_draws && triangles == stats.shadow_triangles);
                for (const auto& b : r.shadow_buckets()) {
                    JAGE_CHECK(b.material == materials[which] && !b.outline);
                    JAGE_CHECK(which == 0 ? b.program >= rn::Renderer::kMaterialPrograms : b.program == rn::Renderer::kLitProgram);
                }
                std::vector<float> atlas;
                std::uint32_t side = 0;
                JAGE_CHECK(r.read_shadow_atlas(atlas, side) && std::ranges::count_if(atlas, [](float z) { return z < 1; }) > 100);
                // Lit rejects equal depths. Each material must reproduce its own atlas.
                if (f == cycle - 1) plain = std::move(atlas);
                else if (which == 0) original = std::move(atlas);
                else same_atlas(which == 1 ? original : plain, atlas);
            }
            const auto& frame = graph.frame_data();
            if (frame.timed_frame < warm || frame.timed_frame >= end) continue;
            const int measured = order[frame.timed_frame % cycle];
            for (const auto& p : frame.timed) if (p.name == "shadows" && p.gpu_ns > 0) times[measured].push_back(p.gpu_ns);
        }
        dev->wait_idle();
        graph.release();
        for (const auto& samples : times) JAGE_CHECK(samples.size() == (end - warm) / 3);
        dev->destroy(target);
        const double before = median(times[0]), after = median(times[1]), lit = median(times[2]);
        std::printf("    shadows %s: both %.6f ms, shared %.6f ms, Lit %.6f ms, shared/Lit %.4f, samples %zu/%zu/%zu\n",
                    tier, before, after, lit, lit > 0 ? after / lit : 0, times[0].size(), times[1].size(), times[2].size());
        JAGE_CHECK(lit > 0 && after > 0 && before > 0 && (after <= 1.05 * lit || !jage::test::timing_asserted()));
    }
}

// A sun level draws a caster at the mesh level one of its texels allows, never a finer one than the camera's.
JAGE_TEST(shadows, a_far_sun_level_draws_the_coarse_mesh_and_a_near_one_the_cameras) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& r = *d.renderer;
    const std::uint32_t mesh = ball_mesh(r);
    for (const rn::CullStage stage : stages(d)) {
        Yard y(r);
        const std::vector<jage::ecs::Entity> ball{place(r, y, mesh, {0, 3, 0.8f}, 4)};  // 6 m before the camera: the camera's level 0
        const std::uint64_t camera = added_triangles(r, y, stage, 0, ball), own = added_triangles(r, y, stage, 1, ball);
        std::uint64_t all = 0, expected = 0;
        std::size_t used[3] = {0, 0, 0};
        for (const rn::ShadowView& v : r.shadow_views()) {
            if (v.kind != 0) continue;
            const std::size_t level = level_at(4 * sphere_of(r, mesh), 540 * v.texel_world);
            ++used[level];
            all += triangles_of(r, mesh);
            expected += triangles_of(r, mesh, level);
        }
        std::printf("    %s stage: the ball adds %llu shadow triangles at the camera's level (%llu in every sun level), %llu at the sun levels' own (%llu expected; %zu, %zu and %zu levels at mesh level 0, 1 and 2)\n", stage_name(stage),
                    static_cast<unsigned long long>(camera), static_cast<unsigned long long>(all), static_cast<unsigned long long>(own), static_cast<unsigned long long>(expected), used[0], used[1], used[2]);
        JAGE_CHECK(camera == all && own == expected && used[0] > 0 && used[1] + used[2] > 0);
    }
}

// With `shadow_lod_groups` a LOD group's coarser member casts in the sun levels whose texels its height allows, without it none does. A level
// without a caster the camera's layers hold is none, and a group whose level in view casts nothing casts nothing.
JAGE_TEST(shadows, a_far_sun_level_takes_a_groups_coarser_member_that_casts) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& r = *d.renderer;
    const std::uint32_t meshes[3] = {ball_mesh(r, 0), ball_mesh(r, 1), ball_mesh(r, 2)};
    for (const rn::CullStage stage : stages(d)) {
        Yard y(r);
        const jage::schema::Vec3 at{0, 3, 0.8f};
        const jage::ecs::TypeId group_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::LodGroup>()};
        const jage::ecs::Entity group = y.world.create(group_types);
        y.world.get<jage::scene::Transform>(group)->position = at;
        rn::LodGroup* g = y.world.get<rn::LodGroup>(group);
        g->size = 4;
        g->levels.push_back({kBallFractions[1], 0}); g->levels.push_back({kBallFractions[2], 0}); g->levels.push_back({0.001f, 0});
        std::vector<jage::ecs::Entity> members;
        for (std::uint32_t i = 0; i < 3; ++i) {
            members.push_back(place(r, y, meshes[i], at, 4));
            JAGE_CHECK(y.world.add(members[i], jage::ecs::type_id<rn::LodMember>()));
            *y.world.get<rn::LodMember>(members[i]) = rn::LodMember{jage::schema::EntityRef{group.id()}, i};
        }
        y.world.get<rn::MeshRenderer>(members[2])->shadow_casting_mode = rn::ShadowCastingMode::Off;
        const std::uint64_t camera = added_triangles(r, y, stage, 0, members), alone = added_triangles(r, y, stage, 1, members), own = added_triangles(r, y, stage, 1, members, true);
        std::uint64_t all = 0, expected = 0;
        for (const rn::ShadowView& v : r.shadow_views()) {
            if (v.kind != 0) continue;
            all += triangles_of(r, meshes[0]);
            expected += triangles_of(r, meshes[std::min<std::size_t>(level_at(2, 540 * v.texel_world), 1)]);
        }
        std::printf("    %s stage: the group adds %llu shadow triangles at the camera's level (%llu), %llu at the sun levels' own (%llu expected)\n", stage_name(stage), static_cast<unsigned long long>(camera),
                    static_cast<unsigned long long>(all), static_cast<unsigned long long>(own), static_cast<unsigned long long>(expected));
        JAGE_CHECK(camera == all && alone == all && own == expected && expected < all);
        // the coarser caster on a layer this camera leaves out: the group casts from its first level as before
        y.world.get<rn::Camera>(y.camera)->layers = 1;
        for (const jage::ecs::Entity e : members) y.world.get<rn::MeshRenderer>(e)->layers = 1;
        y.world.get<rn::MeshRenderer>(members[1])->layers = 2;
        const std::uint64_t left_out = added_triangles(r, y, stage, 1, members, true);
        // a coarser member that only covers from the weather casts in no light: the first level casts as before
        y.world.get<rn::MeshRenderer>(members[1])->layers = 1;
        y.world.get<rn::MeshRenderer>(members[1])->weather_cover = rn::WeatherCover::Only;
        const std::uint64_t covers = added_triangles(r, y, stage, 1, members, true);
        y.world.get<rn::MeshRenderer>(members[1])->weather_cover = rn::WeatherCover::Auto;
        // the level in view casts nothing while a coarser one would: nothing is cast
        y.world.get<rn::MeshRenderer>(members[0])->shadow_casting_mode = rn::ShadowCastingMode::Off;
        const std::uint64_t unlit = added_triangles(r, y, stage, 1, members, true);
        std::printf("    %s stage: %llu with the coarser caster on a layer the camera leaves out, %llu where it only covers from the weather, %llu where the level in view casts nothing\n", stage_name(stage),
                    static_cast<unsigned long long>(left_out), static_cast<unsigned long long>(covers), static_cast<unsigned long long>(unlit));
        JAGE_CHECK(left_out == all && covers == all && unlit == 0);
    }
}

JAGE_TEST(shadows, a_group_keeps_its_camera_caster_while_a_proxy_replaces_the_coarse_member) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& r = *d.renderer;
    const std::uint32_t meshes[] = {ball_mesh(r, 0), ball_mesh(r, 1)};
    for (const rn::CullStage stage : stages(d)) {
        Yard y(r);
        y.world.get<rn::MeshRenderer>(y.floor)->shadow_casting_mode = rn::ShadowCastingMode::Off;
        const jage::schema::Vec3 at{0, 3, 0.8f};
        const auto group = y.world.create<jage::scene::Transform, rn::LodGroup>();
        y.world.get<jage::scene::Transform>(group)->position = at;
        auto& g = *y.world.get<rn::LodGroup>(group);
        g.size = 4;
        g.levels.push_back({kBallFractions[1], 0});
        g.levels.push_back({0.001f, 0});
        for (std::uint32_t i = 0; i < 2; ++i) {
            const auto member = place(r, y, meshes[i], at, 4);
            y.world.get<rn::MeshRenderer>(member)->is_static = i == 1;
            JAGE_CHECK(y.world.add(member, jage::ecs::type_id<rn::LodMember>()));
            *y.world.get<rn::LodMember>(member) = rn::LodMember{jage::schema::EntityRef{group.id()}, i};
        }
        // A cell without shadow geometry isolates the two members' triangle counts.
        jage::assets::HlodProxy proxy;
        proxy.members = 1;
        proxy.bounds_min[0] = -2; proxy.bounds_min[1] = 1; proxy.bounds_min[2] = -1.2f;
        proxy.bounds_max[0] = 2; proxy.bounds_max[1] = 5; proxy.bounds_max[2] = 2.8f;
        std::string error;
        JAGE_CHECK(r.add_hlod_proxies("mixed-group", std::span<const jage::assets::HlodProxy>(&proxy, 1), error));
        rn::RenderSettings s = yard_settings(stage);
        s.shadow_lod_threshold = 1;
        s.shadow_lod_groups = true;
        s.hlod = s.lod_cross_fade = true;
        s.hlod_fade_width = 0.25f;
        std::vector<std::uint8_t> image;
        using State = rn::Renderer::HlodState;
        const auto check = [&](float distance, State state) {
            s.hlod_switch_distance = distance;
            y.world.advance_tick();
            for (int f = 0; f < 8; ++f) JAGE_CHECK(r.render_to_image(y.world, s, image, error));
            const auto cells = r.hlod_cells();
            JAGE_CHECK(cells.size() == 1 && cells[0].parts == 1 && cells[0].state == state);
            std::uint64_t fine = 0, selected = 0;
            for (const rn::ShadowView& v : r.shadow_views()) {
                if (v.kind != 0) continue;
                fine += triangles_of(r, meshes[0]);
                selected += triangles_of(r, meshes[level_at(2, 540 * v.texel_world) == 0 ? 0 : 1]);
            }
            JAGE_CHECK(selected > 0 && selected < fine);
            JAGE_CHECK(r.stats().shadow_triangles == (state == State::Sources ? selected : fine));
        };
        check(5, State::Sources);
        check(3, State::Fading);
        check(2, State::Proxy);
        check(3, State::Fading);
        check(5, State::Sources);
        r.remove_hlod_proxies("mixed-group");
    }
}

// Under a lamp a caster near it keeps its detail and one far below it drops to the level its tile's texels allow there.
JAGE_TEST(shadows, a_lamps_tile_draws_a_far_caster_coarser_than_a_near_one) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& r = *d.renderer;
    const std::uint32_t mesh = ball_mesh(r);
    for (const rn::CullStage stage : stages(d)) {
        Yard y(r);
        y.world.get<rn::Light>(y.sun)->shadows = false;
        const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity lamp = y.world.create(light_types);
        y.world.get<jage::scene::Transform>(lamp)->position = {0, 9, 0};
        y.world.get<jage::scene::Transform>(lamp)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        rn::Light* l = y.world.get<rn::Light>(lamp);
        l->kind = rn::LightKind::Spot; rn::set_reference_intensity(*l, 20); l->shadows = true; l->range = 20; l->spot_angle = 60;
        const std::vector<jage::ecs::Entity> balls{place(r, y, mesh, {0, 7, 0}, 2), place(r, y, mesh, {0, 1.2f, 0}, 2)};  // 1 m and 6.8 m below the lamp
        const std::uint64_t camera = added_triangles(r, y, stage, 0, balls), own = added_triangles(r, y, stage, 1, balls);
        const rn::ShadowView* tile = nullptr;
        for (const rn::ShadowView& v : r.shadow_views()) if (v.kind == 2) tile = &v;
        JAGE_CHECK(tile != nullptr);
        if (tile == nullptr) return;
        const float half = 540 * tile->texel_world * std::cos(3.14159265f / 6);
        const std::size_t near = level_at(2 * sphere_of(r, mesh), half * 1.0f), far = level_at(2 * sphere_of(r, mesh), half * 6.8f);
        const std::uint64_t expected = triangles_of(r, mesh, near) + triangles_of(r, mesh, far);
        std::printf("    %s stage: a tile of %u texels, %llu shadow triangles at the camera's level, %llu at the tile's own (%llu expected, mesh levels %zu and %zu)\n", stage_name(stage), tile->size,
                    static_cast<unsigned long long>(camera), static_cast<unsigned long long>(own), static_cast<unsigned long long>(expected), near, far);
        JAGE_CHECK(camera == 2 * triangles_of(r, mesh) && own == expected && near == 0 && far > 0);
    }
}

// Where the sun levels draw a coarser mesh anyway, or the one the camera switches to, its switch draws nothing again: no more rects than the same
// step beside a ball of one level. The kept levels stay the uncached ones.
JAGE_TEST(shadows, a_level_switch_of_the_camera_draws_no_sun_level_again_that_draws_a_coarser_one) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& r = *d.renderer;
    const std::uint32_t mesh = ball_mesh(r);
    for (const rn::CullStage stage : stages(d)) {
        std::uint32_t rects[3] = {0, 0, 0};
        std::size_t fine = 0, same = 0;
        for (int own = 0; own < 3; ++own) {
            Yard y(r);
            (void)place(r, y, own == 2 ? ball_mesh(r, 1) : mesh, {0, 1, -8}, 1);
            jage::scene::Transform* eye = y.world.get<jage::scene::Transform>(y.camera);
            rn::RenderSettings s = yard_settings(stage, true);
            s.shadow_lod_threshold = own != 0 ? 1.0f : 0.0f;
            std::vector<std::uint8_t> cached, uncached;
            std::string error;
            // where the ball's sphere takes 0.15 of half the view of 60 degrees the camera switches: from 0.3 m nearer to 0.3 m past it
            const float turn = sphere_of(r, mesh) / (kBallFractions[1] * 0.5773503f);
            const auto stand = [&](float distance, int count) {
                eye = y.world.get<jage::scene::Transform>(y.camera);
                eye->position = {0, 1 + distance * 0.5f, -8 + distance * 0.8660254f};
                y.world.advance_tick();
                std::uint32_t drawn = 0;
                for (int f = 0; f < count; ++f) { JAGE_CHECK(r.render_to_image(y.world, s, cached, error)); drawn += r.stats().sun_shadow_rects; }
                return drawn;
            };
            (void)stand(turn - 0.3f, 6);
            rects[own] = stand(turn + 0.3f, 4);
            rn::RenderSettings whole = s;
            whole.sun_shadow_cache = false;
            for (int f = 0; f < 3; ++f) JAGE_CHECK(r.render_to_image(y.world, whole, uncached, error));
            const std::size_t n = apart(cached, uncached);
            std::printf("    %s stage, %s: %u rects drawn again over the step, %zu bytes apart from the uncached picture\n", stage_name(stage),
                        own == 0 ? "the camera's levels" : own == 1 ? "the sun levels' own mesh levels" : "a ball of one level", rects[own], n);
            JAGE_CHECK(n == 0);
            if (own != 1) continue;
            for (const rn::ShadowView& v : r.shadow_views()) {
                const std::size_t level = level_at(sphere_of(r, mesh), 540 * v.texel_world);
                fine += v.kind == 0 && level == 0 ? 1u : 0u;
                same += v.kind == 0 && level == 1 ? 1u : 0u;
            }
        }
        std::printf("    %s stage: %zu sun levels draw the finest mesh, %zu the one the camera switches to\n", stage_name(stage), fine, same);
        JAGE_CHECK(rects[0] > rects[1] && same > 0 && rects[1] <= rects[2] + fine);
    }
}

// The coarser casters shade no lit surface of their own: a form drawn finely under the shadow of its coarser level is lit as under its own, also where
// that level lies outside the fine one by all the threshold allows, and under a sun that grazes the surface. On the floor the shadow's edge may move.
JAGE_TEST(shadows, a_caster_at_a_coarser_level_leaves_its_own_lit_side_lit) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& r = *d.renderer;
    // a second level whose surface lies `grow` of the size outside the first, at the fraction chapter 10 gives that error
    const auto grown = [&](const char* name, const jage::assets::MeshPrimitive& fine, const jage::assets::MeshPrimitive& coarse, float error) {
        jage::assets::MeshBlob blob;
        blob.lods.resize(2);
        blob.lods[0].mesh = fine; blob.lods[0].screen_fraction = 1;
        blob.lods[1].mesh = coarse; blob.lods[1].screen_fraction = 0.8660254f / (error * 540);  // both forms fill a cube of 1 m, whose sphere the level is picked by
        return r.meshes().add(std::string("test/shadow-casters-grown-") + name, blob);
    };
    const float ring = std::cos(3.14159265f / 16), outside = 0.5f / (ring * ring);
    struct Case { const char* name; std::uint32_t mesh; float error, pitch; };
    const Case cases[] = {
        {"a ball of authored levels", ball_mesh(r), 0, -40},
        {"a ball inside its coarser one", grown("ball", rn::make_sphere(0.5f, 48, 24), rn::make_sphere(outside, 16, 8), outside - 0.5f), outside - 0.5f, -40},
        {"a box inside its coarser one", grown("box", rn::make_cube(1), rn::make_cube(1.04f), 0.02f * 1.7320508f), 0.02f * 1.7320508f, -40},
        {"the box under a sun 8 degrees up", grown("box", rn::make_cube(1), rn::make_cube(1.04f), 0.02f * 1.7320508f), 0.02f * 1.7320508f, -8},
    };
    for (const rn::CullStage stage : stages(d)) for (const Case& c : cases) {
        for (const float texels : {0.5f, 1.0f}) {
            Yard y(r);
            y.world.get<jage::scene::Transform>(y.sun)->rotation = rn::quat_from_euler_degrees(c.pitch, 30, 0);
            float size = 4;
            if (c.error > 0) {
                // the size at which the first sun level just takes the coarser mesh, seen from near
                std::vector<std::uint8_t> image;
                std::string error;
                JAGE_CHECK(r.render_to_image(y.world, yard_settings(stage), image, error));
                float texel = 1e9f;
                for (const rn::ShadowView& v : r.shadow_views()) if (v.kind == 0) texel = std::min(texel, v.texel_world);
                size = 0.98f * texels * texel / c.error;
            }
            const jage::ecs::Entity form = place(r, y, c.mesh, {0, 0.5f * size + 0.2f, 0.8f}, size);
            if (c.error > 0) {
                jage::scene::Transform* eye = y.world.get<jage::scene::Transform>(y.camera);
                eye->position = {0, 0.5f * size + 0.2f + size * 1.5f, 0.8f + size * 2.6f};
            }
            std::vector<std::uint8_t> images[3];  // under the fine caster, under the coarser one, and the fine caster's shadow without the form
            std::vector<float> depths[2];
            std::uint32_t sides[2]{};
            std::string error;
            for (int own = 0; own < 3; ++own) {
                if (own == 2) y.world.get<rn::MeshRenderer>(form)->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
                y.world.advance_tick();
                rn::RenderSettings s = yard_settings(stage);
                s.width = 1280; s.height = 720;
                s.mesh_lod_threshold = 720.0f / 1080.0f;
                s.shadow_lod_threshold = own == 1 ? texels : 0.0f;
                for (int f = 0; f < 4; ++f) JAGE_CHECK(r.render_to_image(y.world, s, images[own], error));
                if (own < 2 && c.error > 0) JAGE_CHECK(r.read_shadow_atlas(depths[own], sides[own]));
            }
            if (c.error > 0) JAGE_CHECK(sides[0] != 0 && sides[0] == sides[1] && depths[0] != depths[1]);
            std::size_t on = 0, darker = 0, lighter = 0, beside = 0;
            for (std::size_t i = 0; i + 3 < std::min({images[0].size(), images[1].size(), images[2].size()}); i += 4) {
                const int fine = images[0][i + 1], coarse = images[1][i + 1];
                const bool changed = std::abs(fine - coarse) > 16;
                if (std::abs(fine - images[2][i + 1]) <= 2) { beside += changed ? 1u : 0u; continue; }
                ++on;
                darker += changed && fine > coarse ? 1u : 0u;
                lighter += changed && coarse > fine ? 1u : 0u;
            }
            std::printf("    %s stage, %s, %.2f m, %.1f texels: %zu of its %zu pixels darker and %zu lighter than under the fine caster, %zu changed on the floor\n", stage_name(stage), c.name, static_cast<double>(size),
                        static_cast<double>(texels), darker, on, lighter, beside);
            JAGE_CHECK(on > 10'000 && darker < on / 200 && lighter < on / 200);
        }
    }
}
