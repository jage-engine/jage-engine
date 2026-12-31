#include "jage/renderer/scene_clipmap_scene.hpp"
// The main light's shadow resolved once per pixel behind the prepass (manual 15, "Sun visibility").
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/transform.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace rn = jage::renderer;
namespace r = jage::rhi;
namespace ecs = jage::ecs;
using jage::schema::Quat;
using jage::schema::Vec3;

namespace {
constexpr std::uint32_t kW = 480, kH = 270;

// A floor under a penumbra sun with boxes, a field of thin blades, two-sided leaves over them and a clear pane in front.
struct Meadow {
    std::unique_ptr<r::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    ecs::World world;
    ecs::Entity camera, sun, pane;
    bool jobs_here = false, ok = false;

    ecs::Entity add(const Vec3& at, const Quat& turn, const Vec3& scale, std::uint32_t mesh, std::uint32_t material) {
        const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
        const ecs::Entity e = world.create(types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = at; t->rotation = turn; t->scale = scale;
        rn::MeshRenderer* m = world.get<rn::MeshRenderer>(e);
        m->mesh.id = 71000u + mesh; m->material.id = 72000u + material; m->layers = 1;
        renderer->bind_mesh(m->mesh.id, mesh);
        renderer->bind_material(m->material.id, material);
        return e;
    }
    Meadow() {
        device = r::create_device(r::DeviceDesc{});
        if (!device || device->capabilities().backend == r::Backend::Null) return;
        if (!jage::jobs::started()) { jage::jobs::start(); jobs_here = true; }
        renderer = std::make_unique<rn::Renderer>(*device);
        std::string err;
        const bool started = renderer->init(err);
        if (!started) std::printf("    renderer init: %s\n", err.c_str());
        JAGE_CHECK(started);
        if (!started) return;
        const std::uint32_t plane = renderer->meshes().add_primitive("sun-visibility/plane", rn::make_plane(60.0f, 4));
        const std::uint32_t leaf = renderer->meshes().add_primitive("sun-visibility/leaf", rn::make_plane(1.0f, 1));
        const std::uint32_t cube = renderer->meshes().add_primitive("sun-visibility/cube", rn::make_cube(1.0f));
        auto material = [&](const char* name, float grey, bool transparent, bool two_sided) {
            rn::GpuMaterial m;
            m.sampler = renderer->textures().sampler();
            m.base_color[0] = m.base_color[1] = m.base_color[2] = grey;
            m.base_color[3] = transparent ? 0.5f : 1.0f;
            m.smoothness = 0.1f;
            if (transparent) m.flags = 8u;
            return renderer->materials().add(name, m, "Lit", transparent, two_sided);
        };
        const std::uint32_t ground = material("sun-visibility/ground", 0.7f, false, false), box = material("sun-visibility/box", 0.5f, false, false);
        const std::uint32_t blade = material("sun-visibility/blade", 0.6f, false, true), glass = material("sun-visibility/glass", 0.8f, true, true);
        (void)add({0, 0, 0}, {}, {1, 1, 1}, plane, ground);
        for (int i = 0; i < 3; ++i) (void)add({-3.0f + 3.0f * static_cast<float>(i), 0.6f, -4.0f}, rn::quat_from_euler_degrees(0, 25.0f * static_cast<float>(i), 0), {1.0f, 1.2f, 1.0f}, cube, box);
        for (int i = 0; i < 160; ++i) {
            const float x = -2.4f + 0.3f * static_cast<float>(i % 16) + 0.07f * static_cast<float>(i % 7), z = -0.6f - 0.25f * static_cast<float>(i / 16);
            (void)add({x, 0.2f, z}, rn::quat_from_euler_degrees(static_cast<float>(i % 5) * 6.0f - 12.0f, static_cast<float>(i * 37 % 180), 8.0f), {0.014f, 0.4f, 0.004f}, cube, blade);
        }
        for (int i = 0; i < 8; ++i) (void)add({-2.0f + 0.6f * static_cast<float>(i), 0.8f, -1.6f}, rn::quat_from_euler_degrees(35.0f, static_cast<float>(i) * 40.0f, 20.0f), {0.4f, 1.0f, 0.4f}, leaf, blade);
        pane = add({1.0f, 0.5f, 0.4f}, rn::quat_from_euler_degrees(80.0f, 10.0f, 0), {1.2f, 1.0f, 0.8f}, leaf, glass);
        const ecs::TypeId light_types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Light>()};
        sun = world.create(light_types);
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-38.0f, 30.0f, 0);
        rn::Light* l = world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*l, 3.0f);
        l->shadows = true;
        l->source_angle = 1.0f;
        const ecs::TypeId camera_types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Camera>()};
        camera = world.create(camera_types);
        world.get<jage::scene::Transform>(camera)->position = {0, 1.3f, 3.0f};
        world.get<jage::scene::Transform>(camera)->rotation = rn::quat_from_euler_degrees(-16.0f, 0, 0);
        rn::Camera* c = world.get<rn::Camera>(camera);
        c->near_plane = 0.05f; c->far_plane = 400.0f; c->layers = 1;
        c->exposure_mode = rn::ExposureMode::Fixed; c->ev100 = 15.0f; c->post_processing = false;
        world.advance_tick();
        ok = true;
    }
    ~Meadow() {
        renderer.reset();
        device.reset();
        if (jobs_here && jage::jobs::started()) jage::jobs::stop();
    }
};

rn::RenderSettings settings_of(std::uint32_t samples) {
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = kW; s.height = kH; s.msaa = samples; s.post = false;
    s.ambient_occlusion = rn::AmbientOcclusionForm::Off;
    s.contact_shadows = rn::ContactShadowsTier::Off;
    s.scene_clipmap = rn::SceneClipmapTier::Off;
    s.depth_normals_prepass = true;
    s.sun_visibility = true;
    return s;
}

struct Apart { std::size_t over = 0; float largest = 0; double mean = 0; };
Apart apart(const std::vector<float>& a, const std::vector<float>& b) {
    Apart out;
    for (std::size_t i = 0; i + 3 < a.size() && i + 3 < b.size(); i += 4) {
        const float d = std::max({std::fabs(a[i] - b[i]), std::fabs(a[i + 1] - b[i + 1]), std::fabs(a[i + 2] - b[i + 2])});
        out.largest = std::max(out.largest, d);
        out.mean += static_cast<double>(d);
        if (d > 0.01f) ++out.over;
    }
    out.mean /= static_cast<double>(std::max<std::size_t>(a.size() / 4, 1));
    return out;
}

// The picture a frame of kFine times the width and height gives, averaged down.
constexpr std::uint32_t kFine = 4;
std::vector<float> averaged_down(const std::vector<float>& fine) {
    std::vector<float> out(static_cast<std::size_t>(kW) * kH * 4, 0.0f);
    if (fine.size() != out.size() * kFine * kFine) return {};
    for (std::size_t y = 0; y < kH * kFine; ++y)
        for (std::size_t x = 0; x < kW * kFine; ++x)
            for (std::size_t c = 0; c < 4; ++c) out[(y / kFine * kW + x / kFine) * 4 + c] += fine[(y * kW * kFine + x) * 4 + c] / static_cast<float>(kFine * kFine);
    return out;
}

// The mean distance to the reference over the pixels whose picture the sun's shadow changes.
double error_in_shadow(const std::vector<float>& a, const std::vector<float>& reference, const std::vector<float>& searched, const std::vector<float>& dark) {
    double sum = 0;
    std::size_t count = 0;
    for (std::size_t i = 0; i + 3 < a.size(); i += 4) {
        float shadow = 0, off = 0;
        for (std::size_t c = 0; c < 3; ++c) {
            shadow = std::max(shadow, std::fabs(searched[i + c] - dark[i + c]));
            off = std::max(off, std::fabs(a[i + c] - reference[i + c]));
        }
        if (shadow <= 0.01f) continue;
        sum += static_cast<double>(off);
        ++count;
    }
    return sum / static_cast<double>(std::max<std::size_t>(count, 1));
}
}  // namespace

// The picture is the one every fragment's own search gives: penumbrae, blades, both sides of the leaves, the pane, at one and four samples and jittered.
JAGE_TEST(sunvisibility, the_shadow_resolved_once_a_pixel_gives_the_picture_of_every_fragments_own_search) {
    Meadow m;
    if (!m.ok) return;
    struct Case { const char* name; std::uint32_t samples; bool temporal, orthographic; rn::ShadowPenumbraTier penumbra; };
    const Case cases[] = {{"high", 1, false, false, rn::ShadowPenumbraTier::High},   {"medium", 1, false, false, rn::ShadowPenumbraTier::Medium},
                          {"fixed filter", 1, false, false, rn::ShadowPenumbraTier::Off}, {"four samples", 4, false, false, rn::ShadowPenumbraTier::High},
                          {"temporal", 1, true, false, rn::ShadowPenumbraTier::High},    {"orthographic", 1, false, true, rn::ShadowPenumbraTier::High},
                          {"four samples, orthographic", 4, false, true, rn::ShadowPenumbraTier::High}};
    for (const Case& c : cases) {
        rn::Camera* cam = m.world.get<rn::Camera>(m.camera);
        cam->orthographic = c.orthographic; cam->ortho_size = 2.0f;
        m.world.advance_tick();
        rn::RenderSettings s = settings_of(c.samples);
        s.shadow_penumbra = c.penumbra;
        if (c.temporal) s.aa_method = rn::AaMethod::Temporal;
        std::string err;
        std::vector<float> searched, resolved, dark;
        const int frames = c.temporal ? 6 : 1;
        s.sun_visibility = false;
        m.renderer->reset_history();
        for (int f = 0; f < frames; ++f) JAGE_CHECK(m.renderer->render_to_float(m.world, s, searched, err));
        JAGE_CHECK(!m.renderer->stats().sun_visibility);
        s.sun_visibility = true;
        m.renderer->reset_history();
        for (int f = 0; f < frames; ++f) JAGE_CHECK(m.renderer->render_to_float(m.world, s, resolved, err));
        JAGE_CHECK(m.renderer->stats().sun_visibility);
        s.shadows = false;
        m.renderer->reset_history();
        for (int f = 0; f < frames; ++f) JAGE_CHECK(m.renderer->render_to_float(m.world, s, dark, err));
        JAGE_CHECK(!m.renderer->stats().sun_visibility);
        const Apart a = apart(searched, resolved), shadow = apart(searched, dark);
        std::printf("    %s: %zu of %u pixels over 0.01, largest %.4f, mean %.6f; the shadow itself changes %zu\n", c.name, a.over, kW * kH, static_cast<double>(a.largest), a.mean, shadow.over);
        JAGE_CHECK(shadow.over > kW * kH / 40);
        if (c.samples == 1) {
            JAGE_CHECK(a.over <= kW * kH / 2000);
            JAGE_CHECK(a.mean < 5e-4);
            continue;
        }
        // at four samples the search is itself an approximation: both are held against sixteen searches a pixel
        s = settings_of(1);
        s.width = kW * kFine; s.height = kH * kFine;
        s.shadow_penumbra = c.penumbra;
        s.sun_visibility = false;
        std::vector<float> fine;
        m.renderer->reset_history();
        JAGE_CHECK(m.renderer->render_to_float(m.world, s, fine, err));
        const std::vector<float> reference = averaged_down(fine);
        JAGE_CHECK(reference.size() == searched.size());
        if (reference.size() != searched.size()) continue;
        const double own = error_in_shadow(searched, reference, searched, dark), once = error_in_shadow(resolved, reference, searched, dark);
        std::printf("    %s: from the reference %.5f searched, %.5f resolved\n", c.name, own, once);
        JAGE_CHECK(once <= own * 1.1);
    }
}

JAGE_TEST(sunvisibility, sky_and_four_lamp_shadows_share_the_suns_pass_and_the_fifth_stays_lit) {
    Meadow m;
    if (!m.ok || !rn::scene_clipmap_capable(m.device->capabilities())) return;
    if (m.renderer->low_profile() || m.device->capabilities().transient_attachments ||
        m.renderer->depth_pyramid_texture_format() != r::Format::R32Float ||
        !m.device->supports_format(r::Format::RGBA16Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled)) return;
    rn::RenderSettings s = settings_of(1);
    s.sun_visibility = false;
    s.sky_visibility = s.local_visibility = true;
    std::string err;
    std::vector<float> searched, resolved;
    JAGE_CHECK(m.renderer->render_to_float(m.world, s, searched, err));
    JAGE_CHECK(!m.renderer->stats().prepass_plane && m.renderer->stats().visibility_bytes == 0);
    const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Light>()};
    ecs::Entity last{};
    for (int j = 0; j < 5; ++j) {
        last = m.world.create(types);
        m.world.get<jage::scene::Transform>(last)->position = {static_cast<float>(j) - 2.0f, 2.0f, -2.0f};
        auto* lamp = m.world.get<rn::Light>(last);
        lamp->kind = rn::LightKind::Point;
        lamp->range = 10.0f;
        lamp->shadows = true;
        rn::set_reference_intensity(*lamp, j == 4 ? 4.0f : 1.0f);
    }
    m.world.advance_tick();
    s.local_shadow_resolution = 128;
    s.shadow_penumbra = rn::ShadowPenumbraTier::Off;
    s.scene_clipmap = rn::SceneClipmapTier::Low;
    s.dynamic_gi = true;
    s.sky_visibility = s.local_visibility = false;
    std::uint32_t frames = 0;
    JAGE_CHECK(rn::settle_clipmap(*m.renderer, m.world, s, 1200, frames, err));
    JAGE_CHECK(m.renderer->render_to_float(m.world, s, searched, err));
    JAGE_CHECK(m.renderer->stats().local_shadow_lights == 5 && m.renderer->stats().visibility_bytes == 0);
    for (unsigned mask : {1u, 2u, 3u, 7u}) {
        s.sky_visibility = (mask & 1u) != 0;
        s.local_visibility = (mask & 2u) != 0;
        s.sun_visibility = (mask & 4u) != 0;
        JAGE_CHECK(m.renderer->render_to_float(m.world, s, resolved, err));
        const auto& stats = m.renderer->stats();
        JAGE_CHECK(stats.sun_visibility == s.sun_visibility && stats.sky_visibility == s.sky_visibility && stats.local_visibility == s.local_visibility);
        JAGE_CHECK(stats.visibility_bytes == kW * kH * (4u + (s.sky_visibility ? 8u : 0u) + (s.local_visibility ? 4u : 0u)));
        const Apart delta = apart(searched, resolved);
        std::printf("    visibility %u: %zu over 0.01, largest %.5f, mean %.6f\n", mask, delta.over, static_cast<double>(delta.largest), delta.mean);
        JAGE_CHECK(!searched.empty() && resolved.size() == searched.size() && delta.mean < 5e-4 && delta.over <= kW * kH / 2000);
    }
    s.sun_visibility = false;
    m.world.get<rn::Light>(last)->shadows = false;
    m.world.advance_tick();
    JAGE_CHECK(m.renderer->render_to_float(m.world, s, resolved, err));
    JAGE_CHECK(apart(searched, resolved).over > 10);
    s.msaa = 4;
    JAGE_CHECK(m.renderer->render_to_float(m.world, s, resolved, err));
    JAGE_CHECK(!m.renderer->stats().sky_visibility && !m.renderer->stats().local_visibility && !m.renderer->stats().prepass_plane);
    s.msaa = 1;
    s.low_forms = true;
    JAGE_CHECK(m.renderer->render_to_float(m.world, s, resolved, err) && m.renderer->stats().visibility_bytes == 0);
}

// A pane that receives another shadow than the floor behind it takes its own, and it stays the same with and without the pass.
JAGE_TEST(sunvisibility, a_transparent_pane_searches_its_own_shadow) {
    Meadow m;
    if (!m.ok) return;
    std::string err;
    std::vector<float> without, with, no_pane;
    rn::RenderSettings s = settings_of(1);
    s.sun_visibility = false;
    JAGE_CHECK(m.renderer->render_to_float(m.world, s, without, err));
    s.sun_visibility = true;
    JAGE_CHECK(m.renderer->render_to_float(m.world, s, with, err));
    m.world.destroy(m.pane);
    m.world.advance_tick();
    JAGE_CHECK(m.renderer->render_to_float(m.world, s, no_pane, err));
    std::size_t pane = 0, changed = 0;
    for (std::size_t i = 0; i + 3 < with.size(); i += 4) {
        if (std::fabs(with[i] - no_pane[i]) < 0.02f) continue;
        ++pane;
        if (std::fabs(with[i] - without[i]) > 0.004f) ++changed;
    }
    std::printf("    the pane covers %zu pixels, %zu of them changed\n", pane, changed);
    JAGE_CHECK(pane > 500 && changed <= pane / 200);
}

// Debug view 49 is red where a fragment searches the atlas: without the pass everywhere, with it on the pane alone, blades and leaves with their borders included.
JAGE_TEST(sunvisibility, no_fragment_the_prepass_drew_searches_the_shadow_again) {
    Meadow m;
    if (!m.ok) return;
    std::string err;
    std::vector<float> px;
    const auto searching = [&](const rn::RenderSettings& s) {
        JAGE_CHECK(m.renderer->render_to_float(m.world, s, px, err));
        std::size_t red = 0, green = 0;
        for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
            if (px[i] > 0.4f && px[i + 1] < 0.1f && px[i + 2] < 0.1f) ++red;
            if (px[i + 1] > 0.2f && px[i] < 0.1f && px[i + 2] < 0.1f) ++green;
        }
        return std::pair{red, green};
    };
    rn::RenderSettings s = settings_of(1);
    s.debug_view = rn::kSunVisibilityDebugView;
    s.sun_visibility = false;
    const auto without = searching(s);
    s.sun_visibility = true;
    const auto with = searching(s);
    m.world.destroy(m.pane);
    m.world.advance_tick();
    const auto opaque = searching(s);
    // at four samples the share of the frame that still searches: border fragments away from the centre
    const auto red_share = [&](const rn::RenderSettings& of) {
        JAGE_CHECK(m.renderer->render_to_float(m.world, of, px, err));
        double red = 0;
        for (std::size_t i = 0; i + 3 < px.size(); i += 4) red += static_cast<double>(std::max(0.0f, px[i] - px[i + 2]));
        return red / static_cast<double>(kW * kH);
    };
    rn::RenderSettings four = settings_of(4);
    four.debug_view = rn::kSunVisibilityDebugView;
    const double share = red_share(four);
    std::printf("    searching / taking: %zu / %zu without the pass, %zu / %zu with it, %zu / %zu without the pane; at four samples %.4f of the frame searches\n", without.first, without.second, with.first, with.second,
                opaque.first, opaque.second, share);
    JAGE_CHECK(share < 0.02);
    JAGE_CHECK(without.first > kW * kH / 3 && without.second == 0);
    JAGE_CHECK(with.first > 500 && with.second > kW * kH / 3);
    // a software device rounds one border fragment of the blades past the plane its prepass kept
    JAGE_CHECK(opaque.first <= 2 && opaque.second > with.second);
}

// The pass runs in medium and high under a sun that casts, and in no other frame; the low tier keeps its search.
JAGE_TEST(sunvisibility, the_shadowed_sun_orders_its_own_prepass) {
    std::vector<std::string> issues;
    rn::RenderSettings low, medium, high;
    rn::render_settings_from_json(rn::quality_preset("low"), low, issues);
    rn::render_settings_from_json(rn::quality_preset("medium"), medium, issues);
    rn::render_settings_from_json(rn::quality_preset("high"), high, issues);
    JAGE_CHECK(issues.empty() && !low.sun_visibility && !medium.sun_visibility && !high.sun_visibility && !rn::RenderSettings{}.sun_visibility);
    Meadow m;
    if (!m.ok) return;
    std::string err;
    std::vector<float> px;
    rn::RenderSettings s = settings_of(1);
    s.depth_normals_prepass = false;
    JAGE_CHECK(m.renderer->render_to_float(m.world, s, px, err) && m.renderer->stats().sun_visibility && m.renderer->stats().prepass_plane);
    s = settings_of(1);
    s.low_forms = true; s.sh_evaluation = rn::ShEvaluation::PerPixel;
    JAGE_CHECK(m.renderer->render_to_float(m.world, s, px, err) && !m.renderer->stats().sun_visibility && m.renderer->stats().depth_normals);
    s = settings_of(1);
    m.world.get<rn::Light>(m.sun)->shadows = false;
    m.world.advance_tick();
    JAGE_CHECK(m.renderer->render_to_float(m.world, s, px, err) && !m.renderer->stats().sun_visibility && m.renderer->stats().depth_normals);
    m.world.get<rn::Light>(m.sun)->shadows = true;
    m.world.advance_tick();
    JAGE_CHECK(m.renderer->render_to_float(m.world, s, px, err) && m.renderer->stats().sun_visibility);
}

// The read is a form of its own: a frame without the pass draws the programs and the prepass the engine has without it, one with it reads on the opaque surfaces alone.
JAGE_TEST(sunvisibility, only_a_frame_that_runs_the_pass_draws_the_forms_that_read_it) {
    Meadow m;
    if (!m.ok) return;
    std::string err;
    std::vector<float> px;
    const auto forms = [&](const rn::RenderSettings& s) {
        JAGE_CHECK(m.renderer->render_to_float(m.world, s, px, err));
        std::pair<std::size_t, std::size_t> reading{0, 0};
        for (const rn::Bucket& b : m.renderer->buckets()) (b.transparent ? reading.second : reading.first) += rn::has_sun_read(b.variant) ? 1u : 0u;
        return reading;
    };
    const std::uint64_t errors = jage::core::diagnostic_counts().error;  // a pipeline the census of these settings does not list is one
    for (const int without : {0, 1, 2}) {
        rn::RenderSettings s = settings_of(1);
        if (without == 0) s.sun_visibility = false;
        if (without == 1) s.shadows = false;
        if (without == 2) s.low_forms = true;
        const auto reading = forms(s);
        std::printf("    without %d: %zu opaque and %zu transparent draws read, plane %d\n", without, reading.first, reading.second, m.renderer->stats().prepass_plane ? 1 : 0);
        JAGE_CHECK(reading.first == 0 && reading.second == 0 && !m.renderer->stats().prepass_plane && !m.renderer->stats().sun_visibility);
    }
    const auto reading = forms(settings_of(1));
    std::size_t opaque = 0;
    for (const rn::Bucket& b : m.renderer->buckets()) opaque += b.transparent ? 0u : 1u;
    std::printf("    with it: %zu of %zu opaque and %zu transparent draws read, plane %d\n", reading.first, opaque, reading.second, m.renderer->stats().prepass_plane ? 1 : 0);
    JAGE_CHECK(opaque > 0 && reading.first == opaque && reading.second == 0 && m.renderer->stats().prepass_plane && m.renderer->stats().sun_visibility);
    // the same surfaces in the snow, and in the snow and the wet
    m.renderer->frame_override().snow.amount = 1;
    JAGE_CHECK(m.renderer->snow_frame() && forms(settings_of(1)).first == opaque);
    m.renderer->frame_override().wet.film = 1;
    JAGE_CHECK(m.renderer->wet_frame() && forms(settings_of(1)).first == opaque);
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors);
}

// The pass turned on and off while the worker makes the other forms: no frame waits and none lacks a surface.
JAGE_TEST(sunvisibility, a_switch_of_the_pass_keeps_every_surface_while_the_other_forms_are_made) {
    Meadow m;
    if (!m.ok) return;
    std::string err;
    std::vector<float> before, px;
    rn::RenderSettings s = settings_of(1);
    // contact shadows read the prepass: a surface it left out shows in the picture
    s.contact_shadows = rn::ContactShadowsTier::Medium;
    s.contact_shadows_temporal = false;
    s.sun_visibility = false;
    JAGE_CHECK(m.renderer->render_to_float(m.world, s, before, err));
    m.renderer->set_threaded_pipelines(true, 0, 200'000'000);
    for (const bool on : {true, false, true}) {
        s.sun_visibility = on;
        int frames = 0;
        std::size_t worst = 0;
        const auto turned = [&] { return m.renderer->stats().sun_visibility == on; };
        for (const jage::test::HangDeadline deadline(120.0); deadline.open() && (frames == 0 || !turned() || m.renderer->threaded_jobs_unfinished() != 0); ++frames) {
            m.world.advance_tick();
            if (!m.renderer->render_to_float(m.world, s, px, err)) { JAGE_CHECK(false); break; }
            worst = std::max(worst, apart(before, px).over);
        }
        std::printf("    pass %s after %d frames, at most %zu pixels over 0.01\n", on ? "on" : "off", frames, worst);
        JAGE_CHECK(turned() && worst <= kW * kH / 1000);
    }
    m.renderer->set_threaded_pipelines(false);
}

// A build whose tiers never run the pass packs none of its forms; one whose tiers do packs the plain ones as well, since a frame without a shadowed sun draws them.
JAGE_TEST(sunvisibility, the_census_asks_the_forms_that_read_only_for_settings_that_can_run_the_pass) {
    std::size_t programs[2] = {}, reads[2] = {}, planes[2] = {}, passes[2] = {};
    for (const std::size_t on : {std::size_t{0}, std::size_t{1}}) {
        Meadow m;
        if (!m.ok) return;
        const jage::test::TempDir dir("sun-visibility-census");
        const std::string log = dir.child("requests.txt");
        rn::RenderSettings s = settings_of(1);
        s.sun_visibility = on != 0;
        jage::shaders::set_request_log(log);
        JAGE_CHECK(m.renderer->census(s, rn::ShaderCensus{}) > 0);
        jage::shaders::set_request_log("");
        std::string text;
        JAGE_CHECK(jage::platform::read_text(log, text));
        // a line starts with its program's key, and a program asked from two places has two lines
        std::set<std::string_view> keys;
        for (std::size_t at = 0, end = 0; at < text.size(); at = end + 1) {
            end = std::min(text.find('\n', at), text.size());
            const std::string_view line = std::string_view(text).substr(at, end - at);
            if (!keys.insert(line.substr(0, line.find('\t'))).second) continue;
            ++programs[on];
            reads[on] += line.find("JAGE_SUN_READ=1") != std::string_view::npos ? 1u : 0u;
            planes[on] += line.find("JAGE_PREPASS_PLANE=1") != std::string_view::npos ? 1u : 0u;
            passes[on] += line.find("sun_visibility.slang") != std::string_view::npos ? 1u : 0u;
        }
    }
    std::printf("    %zu programs without the pass, %zu with it: %zu forward fragments that read, %zu prepass fragments with the plane, the pass itself %zu and %zu times\n", programs[0], programs[1], reads[1], planes[1], passes[0], passes[1]);
    JAGE_CHECK(reads[0] == 0 && planes[0] == 0 && passes[0] == 0 && reads[1] > 0 && planes[1] > 0 && passes[1] > 0);
    JAGE_CHECK(programs[1] == programs[0] + reads[1] + planes[1] + passes[1]);
}
