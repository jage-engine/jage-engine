#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <cstdio>
#include <chrono>
#include <limits>
#include <initializer_list>
#include <map>
#include <span>
#include <string_view>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <optional>
#include <new>
#include <set>
#include <thread>
#include <tuple>
#include <string>
#include <utility>
#include <vector>

#include "cache_frame.hpp"
#include "fill_shadow.hpp"
#if defined(__APPLE__)
#include "../../rhi/src/metal/metal_faults.hpp"
#endif
#if defined(_WIN32)
#include "../../rhi/src/d3d12/d3d12_faults.hpp"
#endif
#if defined(JAGE_RHI_VULKAN)
#include "../../rhi/src/vulkan/vulkan_faults.hpp"
#endif
#include "mesh_census.hpp"
#include "../src/cull_stage.hpp"
#include "../src/quality_matrix.hpp"
#include "../src/local_shadows.hpp"
#include "jage/build/metal_library.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/platform_descriptor.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/sha256.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/platform_data.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/paths.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/perceptual.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/skin.hpp"
#include "jage/renderer/ambient_occlusion.hpp"
#include "jage/renderer/blue_noise.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/window_registry.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/terrain/render.hpp"
#include "jage/rhi/gles.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/scene/components.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/core/command.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/start.hpp"
#include "jage/test/timing.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/weather/weather.hpp"
#include "jage/test/jage_store_range.hpp"
#include "../../rhi/tests/forwarding_device.hpp"

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

namespace rn = jage::renderer;
namespace p = jage::platform;
namespace sc = jage::schema;

namespace {
// the test scene's references: <stem>.rgba, <stem>.d3d12.rgba on D3D12, <stem>.vulkan.rgba on Vulkan
std::string scene_ref(const std::string& stem, jage::rhi::Backend backend) { return std::string(JAGE_RENDERER_REFS) + "/" + stem + std::string(jage::rhi::reference_suffix(backend)) + ".rgba"; }
}  // namespace

namespace {
bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }
// the difference of two RGBA8 images over the colour channels: the largest, the mean, the share of pixels over 4
// The test scene's top rows are sky: every pixel there lit (the brightest channel at least 32), none black
bool sky_rows_lit(const std::vector<std::uint8_t>& rgba, std::uint32_t width, std::uint32_t rows) {
    if (width == 0 || rgba.size() < static_cast<std::size_t>(width) * rows * 4) return false;
    for (std::size_t i = 0; i < static_cast<std::size_t>(width) * rows * 4; i += 4)
        if (std::max({rgba[i], rgba[i + 1], rgba[i + 2]}) < 32) return false;
    return true;
}

struct ImageDifference { unsigned max = 0; double mean = 0; double share_over_4 = 0; };
ImageDifference image_difference(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    ImageDifference d;
    if (a.size() != b.size() || a.empty()) { d.max = 255; d.mean = 255; d.share_over_4 = 1; return d; }
    std::size_t over = 0;
    double sum = 0;
    for (std::size_t i = 0; i + 3 < a.size(); i += 4) {
        unsigned px = 0;
        for (std::size_t c = 0; c < 3; ++c) { const unsigned e = static_cast<unsigned>(std::abs(static_cast<int>(a[i + c]) - static_cast<int>(b[i + c]))); px = std::max(px, e); sum += e; }
        d.max = std::max(d.max, px);
        over += px > 4 ? 1u : 0u;
    }
    const double pixels = static_cast<double>(a.size() / 4);
    d.mean = sum / (pixels * 3.0);
    d.share_over_4 = static_cast<double>(over) / pixels;
    return d;
}

bool init_renderer(rn::Renderer& renderer, std::string& error) {
    error.clear();
    if (renderer.init(error)) return true;
    std::printf("    renderer.init failed: %s\n", error.empty() ? "unknown error" : error.c_str());
    return false;
}

// One device and renderer for the cases of a suite on the desktop profile
struct Shared {
    std::unique_ptr<jage::rhi::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    Shared() {
        device = jage::test::try_create_native_device("renderer-tests", true);
        if (!device) return;
        if (!jage::jobs::started()) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*device);
        std::string error;
        const bool ok = init_renderer(*renderer, error);
        JAGE_CHECK(ok);
        if (!ok) renderer.reset();
    }
};
constexpr int kBatching = 0, kScene = 1, kShadows = 2;
template <int Suite> Shared& shared() {
    static Shared s;
    return s;
}
}  // namespace

JAGE_TEST(components, a_scene_finds_its_references_in_the_source_tree_and_never_in_the_build_tree) {
    JAGE_CHECK(p::normalize(p::parent_path(rn::test_scene_reference_path())) == p::normalize(JAGE_RENDERER_REFS));
}

JAGE_TEST(components, lamp_colours_follow_the_cie_1931_observer) {
    // Planck spectra integrated against CIE 018:2019 Table 6, before gamut clipping.
    struct Sample { double mired, x, y; };
    constexpr Sample samples[] = {
        {1000, 0.652752967919, 0.344459642273},
        {940, 0.643789328602, 0.352259521526},
        {500, 0.526680993831, 0.413296458895},
        {400, 0.476998138089, 0.413675839557},
        {250, 0.380442364030, 0.376748587612},
        {160, 0.317608974937, 0.327557121204},
        {150, 0.311003369422, 0.321152967897},
        {100, 0.280634460360, 0.288288889611},
        {50, 0.256457576052, 0.257631324033},
        {30, 0.248897649391, 0.247134190895},
    };
    for (const auto& [mired, x, y] : samples) {
        const double z = 1.0 - x - y;
        const std::array<double, 3> rgb = {
            3.240969941905 * x - 1.537383177570 * y - 0.498610760293 * z,
            -0.969243636281 * x + 1.875967501508 * y + 0.041555057407 * z,
            0.055630079697 * x - 0.203976958889 * y + 1.056971514243 * z,
        };
        const double peak = *std::max_element(rgb.begin(), rgb.end());
        const auto filter = rn::correlated_color_temperature_rgb(1e6 / mired);
        for (std::size_t i = 0; i < rgb.size(); ++i)
            JAGE_CHECK(std::fabs(filter[i] - std::max(0.0, rgb[i] / peak)) < 5.1e-9);
    }
    const auto a = rn::correlated_color_temperature_rgb(1e6 / 160);
    const auto b = rn::correlated_color_temperature_rgb(1e6 / 150);
    const auto mid = rn::correlated_color_temperature_rgb(1e6 / 155);
    for (std::size_t i = 0; i < mid.size(); ++i) JAGE_CHECK(std::fabs(mid[i] - (a[i] + b[i]) * 0.5) < 1e-14);
}

JAGE_TEST(components, lamp_temperature_clamps_at_the_correct_end_of_the_table) {
    const auto cold = rn::correlated_color_temperature_rgb(500);
    const auto hot = rn::correlated_color_temperature_rgb(40000);
    JAGE_CHECK(cold == rn::correlated_color_temperature_rgb(1000) && cold[0] == 1.0);
    JAGE_CHECK(hot == rn::correlated_color_temperature_rgb(1e6 / 30) && hot[2] == 1.0);
}

JAGE_TEST(components, mesh_renderer_migrates_the_cast_shadows_bool_to_unity_shadow_casting_mode) {
    rn::link_renderer_components();
    const sc::Type* mr = sc::find_type("MeshRenderer");
    JAGE_CHECK(mr != nullptr && mr->version == 3);
    namespace js = jage::core::json;
    auto read = [&](const char* text, rn::MeshRenderer& out, std::vector<sc::Issue>& issues) {
        js::Value v;
        js::ParseError e;
        return js::parse(text, v, e) && sc::from_json(*mr, v, &out, issues);
    };
    std::vector<sc::Issue> issues;
    rn::MeshRenderer off, on, bare, two;
    JAGE_CHECK(read("{\"cast_shadows\": false, \"layers\": 4}", off, issues) && off.shadow_casting_mode == rn::ShadowCastingMode::Off && off.layers == 4);
    JAGE_CHECK(read("{\"cast_shadows\": true}", on, issues) && on.shadow_casting_mode == rn::ShadowCastingMode::On);
    JAGE_CHECK(read("{\"layers\": 2}", bare, issues) && bare.shadow_casting_mode == rn::ShadowCastingMode::On);  // version 1 without the field: the default
    JAGE_CHECK(read("{\"$v\": 2, \"shadow_casting_mode\": \"TwoSided\"}", two, issues) && two.shadow_casting_mode == rn::ShadowCastingMode::TwoSided);
    rn::MeshRenderer num_off, num_on, bad;
    JAGE_CHECK(read("{\"cast_shadows\": 0}", num_off, issues) && num_off.shadow_casting_mode == rn::ShadowCastingMode::Off);  // the mode as a number
    JAGE_CHECK(read("{\"cast_shadows\": 1}", num_on, issues) && num_on.shadow_casting_mode == rn::ShadowCastingMode::On);
    JAGE_CHECK(issues.empty());
    JAGE_CHECK(!read("{\"cast_shadows\": \"maybe\"}", bad, issues) && issues.size() == 1 && issues[0].field == "shadow_casting_mode" && issues[0].error);  // reported, not turned into On
    issues.clear();
    rn::MeshRenderer only;
    only.shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
    const js::Value written = sc::to_json(*mr, &only);
    JAGE_CHECK(written.find("shadow_casting_mode") != nullptr && written.find("shadow_casting_mode")->as_string() == "ShadowsOnly" && written.find("cast_shadows") == nullptr);
    JAGE_CHECK(issues.empty());
    JAGE_CHECK(rn::has_shadow_caster_pass(0) && !rn::has_shadow_caster_pass(rn::kUnlit) && !rn::has_shadow_caster_pass(rn::kBakedLit) && rn::has_shadow_caster_pass(rn::kUnlit | rn::kParticle) && rn::has_shadow_caster_pass(rn::kSimpleLit | rn::kTransparent));
}

// Version 3 dropped sort_key: a version 2 renderer with one loads without an issue, keeps the rest and writes the sorting fields instead.
JAGE_TEST(components, mesh_renderer_v2_loads_without_sort_key) {
    rn::link_renderer_components();
    const sc::Type* mr = sc::find_type("MeshRenderer");
    JAGE_CHECK(mr != nullptr && mr->version == 3);
    if (mr == nullptr) return;
    namespace js = jage::core::json;
    std::vector<sc::Issue> issues;
    const auto read = [&](const char* text, rn::MeshRenderer& out) {
        js::Value v;
        js::ParseError e;
        return js::parse(text, v, e) && sc::from_json(*mr, v, &out, issues);
    };
    rn::MeshRenderer two, one;
    JAGE_CHECK(read("{\"$v\": 2, \"sort_key\": 7, \"layers\": 3, \"lod_bias\": 0.5}", two));
    JAGE_CHECK(two.layers == 3 && two.lod_bias == 0.5f && two.sorting_layer == 0);
    // a version 1 renderer takes both steps
    JAGE_CHECK(read("{\"cast_shadows\": false, \"sort_key\": 2}", one) && one.shadow_casting_mode == rn::ShadowCastingMode::Off);
    for (const sc::Issue& i : issues) std::printf("    issue: %s %s\n", i.field.c_str(), i.message.c_str());
    JAGE_CHECK(issues.empty());
    rn::MeshRenderer layered;
    layered.sorting_layer = 4;
    layered.order_in_layer = -3;
    const js::Value written = sc::to_json(*mr, &layered);
    JAGE_CHECK(written.find("sort_key") == nullptr && written.find("sorting_layer") != nullptr && written.find("sorting_layer")->as_int() == 4 && written.find("order_in_layer")->as_int() == -3);
    for (const sc::Field& f : mr->fields) if (f.name == "sorting_layer") JAGE_CHECK(f.choices == "sorting_layers");
}

JAGE_TEST(extract, ambient_boxes_follow_the_carrier_and_choose_by_centre_priority_and_entity) {
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World w;
    const auto carrier = w.create<jage::scene::Transform>();
    const auto first = w.create<jage::scene::Transform, rn::AmbientVolume>();
    const auto second = w.create<jage::scene::Transform, rn::AmbientVolume>();
    const auto part = w.create<jage::scene::Transform, rn::MeshRenderer>();
    JAGE_CHECK(jage::ecs::set_parent(w, first, carrier));
    auto& box = *w.get<rn::AmbientVolume>(first);
    box.box_size = {4, 2, 2};
    box.box_offset = {1, 0, 0};
    box.blend_distance = 0.5f;
    box.c0 = {1, 0, 0};
    *w.get<rn::AmbientVolume>(second) = box;
    rn::Extractor ex;
    std::vector<rn::ExtractedInstance> instances;
    std::vector<rn::ExtractedLight> lights;
    rn::ExtractedCamera camera;
    auto read = [&] { w.advance_tick(); (void)ex.extract(w, instances, lights, camera); };
    read();
    JAGE_CHECK(ex.ambient.size() == 2 && ex.ambient[0].entity == std::min(first.id(), second.id()));
    JAGE_CHECK(ex.ambient_at(part.id(), {1, 0, 0}) == 511u);
    JAGE_CHECK(ex.ambient_at(part.id(), {2.75f, 0, 0}) == 384u);
    JAGE_CHECK(ex.ambient_at(part.id(), {3.01f, 0, 0}) == 0);
    w.get<rn::AmbientVolume>(second)->priority = 10;
    read();
    JAGE_CHECK(!ex.ambient.empty() && ex.ambient[0].entity == second.id());
    w.set_enabled(second, false);
    w.get<jage::scene::Transform>(carrier)->position = {10, 0, 0};
    w.get<jage::scene::Transform>(carrier)->rotation = rn::quat_from_euler_degrees(0, 90, 0);
    read();
    JAGE_CHECK(ex.ambient_at(part.id(), {1, 0, 0}) == 0);
    JAGE_CHECK(ex.ambient_at(part.id(), {10, 0, -2}) == 511u);
    JAGE_CHECK(ex.ambient_at(part.id(), {12, 0, 0}) == 0);
    JAGE_CHECK(w.add(part, jage::ecs::type_id<rn::RendererAmbient>()));
    read();
    JAGE_CHECK(!ex.ambient.empty() && ex.ambient[0].entity == part.id() && ex.ambient[0].sh[0][3] == 0);
    JAGE_CHECK(ex.ambient_at(part.id(), {10, 0, -2}) == 511u && ex.ambient_at(part.id(), {40, 0, 0}) == 511u);
    JAGE_CHECK(ex.ambient_at(first.id(), {10, 0, -2}) == 767u);
}

JAGE_TEST(extract, all_nine_ambient_coefficients_turn_in_carrier_axes_and_stay_in_world_axes) {
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World w;
    const auto e = w.create<jage::scene::Transform, rn::AmbientVolume, rn::RendererAmbient>();
    const auto turn = rn::quat_from_euler_degrees(0, 90, 0);
    w.get<jage::scene::Transform>(e)->rotation = turn;
    rn::Extractor ex;
    std::vector<rn::ExtractedInstance> instances;
    std::vector<rn::ExtractedLight> lights;
    rn::ExtractedCamera camera;
    for (const auto axes : {rn::AmbientAxes::Carrier, rn::AmbientAxes::World}) {
        const auto write = [axes](auto& a) {
            a.axes = axes;
            a.c0.x = 1; a.c1.x = 2; a.c2.x = 3; a.c3.x = 4; a.c4.x = 5;
            a.c5.x = 6; a.c6.x = 7; a.c7.x = 8; a.c8.x = 9;
            a.c3.y = 1; a.c2.z = 1;
        };
        write(*w.get<rn::AmbientVolume>(e));
        write(*w.get<rn::RendererAmbient>(e));
        w.advance_tick();
        (void)ex.extract(w, instances, lights, camera);
        JAGE_CHECK(ex.ambient.size() == 2);
        for (const auto& a : ex.ambient) {
            const bool carried = axes == rn::AmbientAxes::Carrier;
            JAGE_CHECK(std::fabs(a.sh[1][carried ? 2 : 0] - (carried ? -1.0f : 1.0f)) < 1e-5f);
            JAGE_CHECK(std::fabs(a.sh[2][carried ? 0 : 2] - 1.0f) < 1e-5f);
            for (const auto n : {sc::Vec3{1, 0, 0}, sc::Vec3{0, 1, 0}, sc::Vec3{0, 0, 1}, sc::Vec3{0.36f, 0.48f, -0.8f}}) {
                const auto p = carried ? rn::rotate(rn::inverse(turn), n) : n;
                const float expected = 1 + 2*p.y + 3*p.z + 4*p.x + 5*p.x*p.y + 6*p.y*p.z + 7*(3*p.z*p.z - 1) + 8*p.z*p.x + 9*(p.x*p.x - p.y*p.y);
                const auto& l = a.sh[0];
                const auto& q = a.sh[3];
                const float got = l[0]*n.x + l[1]*n.y + l[2]*n.z + l[3] + q[0]*n.x*n.y + q[1]*n.y*n.z + q[2]*n.z*n.z + q[3]*n.z*n.x + a.sh[6][0]*(n.x*n.x - n.y*n.y);
                JAGE_CHECK(std::fabs(got - expected) < 0.0001f);
            }
        }
    }
}

JAGE_TEST(extract, presented_visibility_invalidates_cached_rows_and_composes_with_prefab_holds) {
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World world;
    const auto actor = world.create<jage::scene::Transform, rn::MeshRenderer, rn::Light, rn::Camera>();
    const auto held = world.create<jage::scene::Transform, rn::MeshRenderer>();
    world.get<rn::MeshRenderer>(actor)->mesh.id = 1;
    world.get<rn::MeshRenderer>(held)->mesh.id = 2;
    world.advance_tick();
    rn::Extractor extractor;
    std::vector<rn::ExtractedInstance> instances;
    std::vector<rn::ExtractedLight> lights;
    rn::ExtractedCamera camera;
    const auto extract = [&] { return extractor.extract(world, instances, lights, camera); };
    JAGE_CHECK(extract().instances == 2 && camera.valid && lights.size() == 1);
    const auto hash = jage::ecs::world_hash(world);
    const std::unordered_set<std::uint64_t> loading{held.id()};
    extractor.set_held_entities(&loading, 1);
    const std::uint64_t hidden[] = {actor.id()};
    extractor.set_presented_hidden(hidden);
    JAGE_CHECK(extract().instances == 0 && lights.empty() && !camera.valid);
    extractor.set_presented_hidden(hidden);
    JAGE_CHECK(extract().rebuilt_chunks == 0);
    extractor.set_presented_hidden({});
    JAGE_CHECK(extract().instances == 1 && instances.front().entity == actor && lights.size() == 1 && camera.valid);
    extractor.set_held_entities(nullptr, 2);
    JAGE_CHECK(extract().instances == 2 && jage::ecs::world_hash(world) == hash);
}

// The slots after a hidden one, or after one without a material, count back to the row of slot 0 as it stands; without that row each stands alone.
JAGE_TEST(extract, the_slots_beside_a_hidden_one_find_the_row_of_the_first) {
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World world;
    const auto bench = world.create<jage::scene::Transform, rn::MeshRenderer>();
    auto& mesh = *world.get<rn::MeshRenderer>(bench);
    mesh.mesh.id = 1;
    mesh.material.id = 11;
    for (const std::uint64_t material : {std::uint64_t{11}, std::uint64_t{12}, std::uint64_t{0}, std::uint64_t{14}, std::uint64_t{15}}) mesh.materials.push_back({material});
    world.advance_tick();
    const auto rows = [&](std::span<const rn::HeldPart> hidden) {
        rn::Extractor extractor;
        extractor.set_held_parts(hidden);
        std::vector<rn::ExtractedInstance> instances;
        std::vector<rn::ExtractedLight> lights;
        rn::ExtractedCamera camera;
        (void)extractor.extract(world, instances, lights, camera);
        std::vector<std::array<std::uint32_t, 2>> out;
        for (const auto& x : instances) out.push_back({x.part, x.part_offset});
        return out;
    };
    using Rows = std::vector<std::array<std::uint32_t, 2>>;
    const rn::HeldPart second{bench.id(), 1};
    const rn::HeldPart first{bench.id(), 0};
    JAGE_CHECK(rows({}) == Rows({{0, 0}, {1, 1}, {3, 2}, {4, 3}}));
    JAGE_CHECK(rows({&second, 1}) == Rows({{0, 0}, {3, 1}, {4, 2}}));
    JAGE_CHECK(rows({&first, 1}) == Rows({{1, 0}, {3, 0}, {4, 0}}));
}

JAGE_TEST(extract, change_versions_skip_unchanged_chunks_and_hierarchies_compose) {
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World w;
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    std::vector<jage::ecs::Entity> ents;
    for (int i = 0; i < 100; ++i) { const jage::ecs::Entity e = w.create(types); w.get<jage::scene::Transform>(e)->position = {static_cast<float>(i), 0, 0}; w.get<rn::MeshRenderer>(e)->mesh.id = 1; ents.push_back(e); }
    const jage::ecs::Entity parent = w.create(std::span<const jage::ecs::TypeId>(types, 1));
    w.get<jage::scene::Transform>(parent)->position = {0, 10, 0};
    const jage::ecs::Entity child = w.create(types);
    w.get<jage::scene::Transform>(child)->position = {1, 0, 0};
    JAGE_CHECK(jage::ecs::set_parent(w, child, parent));
    w.advance_tick();
    rn::Extractor ex;
    std::vector<rn::ExtractedInstance> inst;
    std::vector<rn::ExtractedLight> lights;
    rn::ExtractedCamera cam;
    rn::ExtractStats s = ex.extract(w, inst, lights, cam);
    JAGE_CHECK(s.instances == 101 && s.rebuilt_chunks == s.chunks && s.chunks >= 1 && !cam.valid);
    const rn::ExtractedInstance* c = nullptr;
    for (const rn::ExtractedInstance& i : inst) if (i.entity == child) c = &i;
    JAGE_CHECK(c != nullptr && near(c->world.at(0, 3), 1) && near(c->world.at(1, 3), 10));
    // nothing changed: every chunk comes from the cache
    s = ex.extract(w, inst, lights, cam);
    JAGE_CHECK(s.instances == 101 && s.rebuilt_chunks == 0);
    // a transform write stamps its chunk: only that chunk rebuilds
    w.advance_tick();
    w.get<jage::scene::Transform>(ents[5])->position = {5, 1, 0};
    {
        jage::ecs::Query q(w, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
        for (jage::ecs::ChunkView& v : q.chunks()) { for (const jage::ecs::Entity e : v.entities()) if (e == ents[5]) v.mark_changed(jage::ecs::type_id<jage::scene::Transform>()); }
    }
    s = ex.extract(w, inst, lights, cam);
    JAGE_CHECK(s.rebuilt_chunks >= 1 && s.rebuilt_chunks < s.chunks + 1);
    for (const rn::ExtractedInstance& i : inst) if (i.entity == ents[5]) JAGE_CHECK(near(i.world.at(1, 3), 1));
    // moving the parent recomposes the child's LocalToWorld: the child's chunk rebuilds, the others stay cached
    w.advance_tick();
    w.get<jage::scene::Transform>(parent)->position = {0, 20, 0};
    s = ex.extract(w, inst, lights, cam);
    JAGE_CHECK(s.rebuilt_chunks == 1 && s.chunks > 1 && ex.transform_stats().levels == 2);
    for (const rn::ExtractedInstance& i : inst) if (i.entity == child) JAGE_CHECK(near(i.world.at(1, 3), 20));
    // lights and the highest-priority camera
    const jage::ecs::TypeId lt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity le = w.create(lt);
    w.get<rn::Light>(le)->kind = rn::LightKind::Directional;
    const jage::ecs::TypeId ct[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity c1 = w.create(ct), c2 = w.create(ct);
    w.get<rn::Camera>(c1)->priority = 1; w.get<rn::Camera>(c1)->fov = 30;
    w.get<rn::Camera>(c2)->priority = 5; w.get<rn::Camera>(c2)->fov = 90;
    w.advance_tick();
    s = ex.extract(w, inst, lights, cam);
    JAGE_CHECK(s.lights == 1 && cam.valid && cam.camera.fov == 90);
}

JAGE_TEST(extract, a_renderer_draws_a_part_per_material_slot_and_reports_a_short_list_once) {
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World w;
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    // renderers on a two-primitive mesh: two materials, four, one, an empty second entry, an empty extra entry
    const std::uint64_t kMesh = 7;
    auto fill = [&](jage::ecs::World& world, std::initializer_list<std::vector<std::uint64_t>> lists) {
        std::vector<jage::ecs::Entity> out;
        for (const std::vector<std::uint64_t>& list : lists) {
            const jage::ecs::Entity e = world.create(types);
            world.get<rn::MeshRenderer>(e)->mesh.id = kMesh;
            world.get<rn::MeshRenderer>(e)->material.id = 100;
            for (const std::uint64_t m : list) world.get<rn::MeshRenderer>(e)->materials.push_back({m});
            out.push_back(e);
        }
        world.advance_tick();
        return out;
    };
    const std::vector<jage::ecs::Entity> made = fill(w, {{100, 101}, {100, 101, 102, 103}, {}, {100, 0}, {100, 101, 0}});
    const jage::ecs::Entity even = made[0], extra = made[1], shortr = made[2], holed = made[3], extra_empty = made[4];
    rn::Extractor ex;
    std::unordered_map<std::uint64_t, std::uint32_t> parts{{kMesh, 2}};
    ex.set_mesh_parts(&parts, 1);
    std::vector<rn::ExtractedInstance> inst;
    std::vector<rn::ExtractedLight> lights;
    rn::ExtractedCamera cam;
    (void)ex.extract(w, inst, lights, cam);
    auto of = [&](jage::ecs::Entity e) { std::vector<const rn::ExtractedInstance*> v; for (const rn::ExtractedInstance& i : inst) if (i.entity == e) v.push_back(&i); return v; };
    const auto a = of(even), b = of(extra), c = of(shortr);
    JAGE_CHECK(a.size() == 2 && b.size() == 4 && c.size() == 1);
    JAGE_CHECK(a[0]->mesh_key == kMesh && a[0]->material_key == 100 && a[1]->mesh_key == rn::mesh_part_key(kMesh, 1) && a[1]->material_key == 101);
    // the slots past the primitives draw the last primitive again, each with its own material
    for (std::uint32_t s = 1; s < 4; ++s) JAGE_CHECK(b[s]->part == s && b[s]->primitive == 1 && b[s]->mesh_key == rn::mesh_part_key(kMesh, 1) && b[s]->material_key == 100 + s && b[s]->renderer_mesh == kMesh);
    // one material for two primitives: primitive 1 draws nothing, reported once for the entity
    JAGE_CHECK(ex.short_renderers.size() == 2 && ex.short_renderers[0].entity == shortr && ex.short_renderers[0].primitives == 2 && ex.short_renderers[0].materials == 1 && ex.short_renderers[0].silent == std::vector<std::uint32_t>{1});
    // an empty entry is no material: no draw (the default material before), reported with the empty count; an empty extra slot adds no draw
    const auto h = of(holed), x = of(extra_empty);
    JAGE_CHECK(h.size() == 1 && h[0]->material_key == 100 && x.size() == 2 && x[1]->material_key == 101);
    JAGE_CHECK(ex.short_renderers[1].entity == holed && ex.short_renderers[1].materials == 2 && ex.short_renderers[1].empty == 1 && ex.short_renderers[1].silent == std::vector<std::uint32_t>{1});
    ex.short_renderers.clear();
    (void)ex.extract(w, inst, lights, cam);
    JAGE_CHECK(ex.short_renderers.empty());
    // Bug: a new world (another scene, play mode) whose short renderers have the same entity ids was never warned
    {
        jage::ecs::World next;
        (void)fill(next, {{100, 101}, {100, 101}, {}, {100, 0}});
        (void)ex.extract(next, inst, lights, cam);
        JAGE_CHECK(ex.short_renderers.size() == 2 && ex.short_renderers[0].entity.id() == shortr.id() && ex.short_renderers[1].entity.id() == holed.id());
        ex.short_renderers.clear();
    }
    (void)ex.extract(w, inst, lights, cam);
    ex.short_renderers.clear();
    // the mesh loses its second primitive: the cache rebuilds without a component write, and the short list is no longer short
    parts[kMesh] = 1;
    ex.set_mesh_parts(&parts, 2);
    (void)ex.extract(w, inst, lights, cam);
    JAGE_CHECK(of(even).size() == 2 && of(even)[1]->primitive == 0 && of(shortr).size() == 1);
}

// Slot 0 without a material draws with the default material: the instance stays, and the first renderer of each mesh is reported once per world.
JAGE_TEST(extract, a_renderer_without_a_material_stays_and_is_reported_once_per_mesh_and_world) {
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    auto fill = [&](jage::ecs::World& world) {
        // mesh 7 twice without a material, mesh 8 once, mesh 7 with a material, a renderer without a mesh
        std::vector<jage::ecs::Entity> out;
        for (const auto& [mesh, material] : {std::pair<std::uint64_t, std::uint64_t>{7, 0}, {7, 0}, {8, 0}, {7, 100}, {0, 0}}) {
            const jage::ecs::Entity e = world.create(types);
            world.get<rn::MeshRenderer>(e)->mesh.id = mesh;
            world.get<rn::MeshRenderer>(e)->material.id = material;
            out.push_back(e);
        }
        world.advance_tick();
        return out;
    };
    jage::ecs::World w;
    const std::vector<jage::ecs::Entity> made = fill(w);
    rn::Extractor ex;
    std::vector<rn::ExtractedInstance> inst;
    std::vector<rn::ExtractedLight> lights;
    rn::ExtractedCamera cam;
    (void)ex.extract(w, inst, lights, cam);
    JAGE_CHECK(inst.size() == 5 && std::ranges::count_if(inst, [](const rn::ExtractedInstance& i) { return i.material_key == 0; }) == 4);
    JAGE_CHECK(ex.default_material_meshes.size() == 2 && ex.default_material_meshes[0].entity == made[0] && ex.default_material_meshes[0].mesh == 7 && ex.default_material_meshes[1].entity == made[2] && ex.default_material_meshes[1].mesh == 8);
    // reported meshes stay reported: a later extract of the same world adds nothing, also when a chunk rebuilds
    ex.default_material_meshes.clear();
    w.get<jage::scene::Transform>(made[0])->position = {1, 0, 0};
    w.advance_tick();
    (void)ex.extract(w, inst, lights, cam);
    JAGE_CHECK(inst.size() == 5 && ex.default_material_meshes.empty());
    // another world (a new scene, play mode) reports its meshes again
    jage::ecs::World next;
    (void)fill(next);
    (void)ex.extract(next, inst, lights, cam);
    JAGE_CHECK(ex.default_material_meshes.size() == 2);
}

namespace {
// a world of `count` renderers at x = base + i, built identically every time (same entity ids, archetypes, versions)
void fill_extract_world(jage::ecs::World& w, int count, float base) {
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    for (int i = 0; i < count; ++i) {
        const jage::ecs::Entity e = w.create(types);
        w.get<jage::scene::Transform>(e)->position = {base + static_cast<float>(i), 0, 0};
        w.get<rn::MeshRenderer>(e)->mesh.id = 1;
    }
    w.advance_tick();
}
}  // namespace

namespace {
// 40 spinning parents with a child each, stepped by a Simulation; `render` extracts after every step
std::vector<std::uint64_t> run_spinning_world(bool render, bool& scheduled, bool& followed) {
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 30);
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    std::vector<jage::ecs::Entity> children;
    for (int i = 0; i < 40; ++i) {
        const jage::ecs::Entity parent = w.create(types), child = w.create(types);
        w.get<jage::scene::Transform>(parent)->position = {static_cast<float>(i), 0, 0};
        w.get<jage::scene::Transform>(child)->position = {0, 1, 0};
        (void)jage::ecs::set_parent(w, child, parent);
        children.push_back(child);
    }
    jage::ecs::Query parents(w, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::scene::Transform>()}, {jage::ecs::type_id<jage::ecs::Parent>()}, {}, {}, false});
    jage::sim::System spin;
    spin.name = "test-spin";
    spin.query = &parents;
    spin.writes = {jage::ecs::type_id<jage::scene::Transform>()};
    spin.each = [](jage::ecs::World&, jage::ecs::ChunkView& v, const jage::sim::Tick& t, void*) {
        for (jage::scene::Transform& tr : v.get<jage::scene::Transform>()) tr.position.z = static_cast<float>(t.step) * 0.25f;
    };
    (void)sim.add(spin);
    scheduled = jage::scene::transforms_scheduled(w);
    rn::Extractor ex;
    std::vector<rn::ExtractedInstance> inst;
    std::vector<rn::ExtractedLight> lights;
    rn::ExtractedCamera cam;
    std::vector<std::uint64_t> hashes;
    for (int k = 0; k < 30; ++k) {
        (void)sim.step_once();
        if (render) (void)ex.extract(w, inst, lights, cam);
        hashes.push_back(jage::ecs::world_hash(w));
    }
    const jage::scene::LocalToWorld* l = w.get_read<jage::scene::LocalToWorld>(children[5]);
    followed = l != nullptr && l->position().z == 30 * 0.25f && l->position().x == 5 && l->position().y == 1;
    return hashes;
}
}  // namespace

// The transform system is a late-simulation system of every Simulation: rendering only reads, so the hashes match a headless run.
JAGE_TEST(extract, a_rendering_run_hashes_like_a_headless_run) {
    bool scheduled = false, followed = false, scheduled_r = false, followed_r = false;
    const std::vector<std::uint64_t> headless = run_spinning_world(false, scheduled, followed);
    const std::vector<std::uint64_t> rendering = run_spinning_world(true, scheduled_r, followed_r);
    JAGE_CHECK(scheduled && scheduled_r && followed && followed_r && headless.size() == 30 && headless == rendering);
}

// A Transform a Presentation system writes (a behaviour's Update) is drawn in that frame, also in a frame without a step.
JAGE_TEST(extract, a_transform_written_per_frame_is_drawn_in_that_frame) {
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 50);
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    struct Placed { jage::ecs::Entity entity; float x = 0; } placed{w.create(types)};
    jage::sim::System place;
    place.name = "test-place";
    place.group = jage::sim::Group::Presentation;
    place.main = [](jage::ecs::World& world, const jage::sim::Tick&, void* user) {
        auto* p = static_cast<Placed*>(user);
        p->x += 1;
        world.get<jage::scene::Transform>(p->entity)->position.x = p->x;
    };
    place.user = &placed;
    JAGE_CHECK(sim.add(place) != jage::sim::kNoSystem);
    rn::Extractor ex;
    std::vector<rn::ExtractedInstance> inst;
    std::vector<rn::ExtractedLight> lights;
    rn::ExtractedCamera cam;
    // 60 Hz frames over 50 Hz steps: every sixth frame runs no step
    int stepless = 0, late = 0;
    for (int k = 0; k < 24; ++k) {
        if (sim.frame(16'666'667).steps == 0) ++stepless;
        (void)ex.extract(w, inst, lights, cam);
        if (inst.size() != 1 || inst[0].world.m[12] != placed.x) ++late;
    }
    JAGE_CHECK(stepless >= 3 && late == 0);
}

// Chunks created while a simulated world is paused extract once instead of every frame, while per-frame writes still draw.
JAGE_TEST(extract, paused_world_extracts_chunks_created_in_pause_once_while_drawing_per_frame_writes) {
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    // Advance one step, then pause (time scale 0: tick stands still while frames continue).
    JAGE_CHECK(sim.frame(16666667).steps == 1);
    sim.set_time_scale(0.0);
    const std::uint32_t paused_tick = w.tick();

    const jage::ecs::TypeId prop_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    for (int i = 0; i < 2000; ++i) {
        const jage::ecs::Entity e = w.create(prop_types);
        w.get<jage::scene::Transform>(e)->position = {static_cast<float>(i), 0, 0};
        rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(e);
        mr->mesh.id = 1;
        mr->material.id = 2;
    }
    const jage::ecs::TypeId mover_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::MaterialOverride>()};
    struct Mover { jage::ecs::Entity entity; float x = 10.0f; } mover{w.create(mover_types)};
    w.get<jage::scene::Transform>(mover.entity)->position = {mover.x, 0, 0};
    {
        rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(mover.entity);
        mr->mesh.id = 1;
        mr->material.id = 2;
    }
    const jage::ecs::TypeId group_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::SortingGroup>(), jage::ecs::type_id<rn::LodGroup>()};
    (void)w.create(group_types);

    jage::sim::System move_sys;
    move_sys.name = "test-paused-mover";
    move_sys.group = jage::sim::Group::Presentation;
    move_sys.main = [](jage::ecs::World& world, const jage::sim::Tick&, void* user) {
        auto* m = static_cast<Mover*>(user);
        m->x += 2.0f;
        world.get<jage::scene::Transform>(m->entity)->position.x = m->x;
    };
    move_sys.user = &mover;
    JAGE_CHECK(sim.add(move_sys) != jage::sim::kNoSystem);

    rn::Extractor ex;
    std::vector<rn::ExtractedInstance> inst;
    std::vector<rn::ExtractedLight> lights;
    rn::ExtractedCamera cam;

    // First paused frame builds every chunk created during the pause.
    JAGE_CHECK(sim.frame(16666667).steps == 0 && w.tick() == paused_tick);
    const rn::ExtractStats first = ex.extract(w, inst, lights, cam);
    JAGE_CHECK(first.chunks > 5 && first.rebuilt_chunks == first.chunks && first.instances == 2001);
    const std::uint64_t groups_after_first = ex.sorting_group_rebuilds();
    const std::uint64_t lods_after_first = ex.lod_groups_version();

    // Subsequent paused frames rebuild only the 1 chunk written in that frame, with 0 sorting/LOD group rebuilds.
    for (int f = 0; f < 5; ++f) {
        JAGE_CHECK(sim.frame(16666667).steps == 0 && w.tick() == paused_tick);
        const rn::ExtractStats s = ex.extract(w, inst, lights, cam);
        JAGE_CHECK(s.rebuilt_chunks == 1 && s.instances == 2001);
        JAGE_CHECK(ex.sorting_group_rebuilds() == groups_after_first && ex.lod_groups_version() == lods_after_first);
        bool found = false;
        for (const rn::ExtractedInstance& row : inst) {
            if (row.entity == mover.entity) {
                JAGE_CHECK(std::fabs(row.world.m[12] - mover.x) < 1e-5f);
                found = true;
                break;
            }
        }
        JAGE_CHECK(found);
    }
}

JAGE_TEST(extract, a_new_world_never_reads_the_chunk_cache_of_another) {
    rn::Extractor ex;
    std::vector<rn::ExtractedInstance> inst;
    std::vector<rn::ExtractedLight> lights;
    rn::ExtractedCamera cam;
    // two worlds alive at once, rendered alternately: each switch drops the cache and rebuilds
    {
        jage::ecs::World a, b;
        fill_extract_world(a, 10, 0);
        fill_extract_world(b, 10, 100);
        JAGE_CHECK(a.id() != b.id());
        for (int round = 0; round < 3; ++round) {
            rn::ExtractStats s = ex.extract(a, inst, lights, cam);
            JAGE_CHECK(ex.world_changed() && ex.world_id() == a.id() && s.instances == 10 && s.rebuilt_chunks == s.chunks);
            for (const rn::ExtractedInstance& i : inst) JAGE_CHECK(i.world.at(0, 3) < 50);
            s = ex.extract(a, inst, lights, cam);
            JAGE_CHECK(!ex.world_changed() && s.rebuilt_chunks == 0 && s.instances == 10);  // same world: the cache holds
            s = ex.extract(b, inst, lights, cam);
            JAGE_CHECK(ex.world_changed() && ex.world_id() == b.id() && s.instances == 10 && s.rebuilt_chunks == s.chunks);
            for (const rn::ExtractedInstance& i : inst) JAGE_CHECK(i.world.at(0, 3) >= 100);
        }
    }
    // another world built in the same storage: addresses, ticks and entity ids repeat, the content does not
    alignas(jage::ecs::World) unsigned char storage[sizeof(jage::ecs::World)];
    rn::Extractor ex2;
    std::uint64_t first_id = 0;
    for (int round = 0; round < 4; ++round) {
        jage::ecs::World* w = new (storage) jage::ecs::World;
        const float base = static_cast<float>(round) * 1000;
        fill_extract_world(*w, 10, base);
        const rn::ExtractStats s = ex2.extract(*w, inst, lights, cam);
        JAGE_CHECK(ex2.world_changed() && s.instances == 10 && s.rebuilt_chunks == s.chunks);
        for (const rn::ExtractedInstance& i : inst) JAGE_CHECK(i.world.at(0, 3) >= base && i.world.at(0, 3) < base + 10);
        if (round == 0) first_id = w->id();
        else JAGE_CHECK(w->id() != first_id);
        w->~World();
    }
    // a row disabled and enabled in a fully enabled, otherwise unchanged chunk shows in the next extract
    {
        jage::ecs::World w;
        fill_extract_world(w, 10, 0);
        rn::Extractor ex3;
        JAGE_CHECK(ex3.extract(w, inst, lights, cam).instances == 10);
        JAGE_CHECK(ex3.extract(w, inst, lights, cam).rebuilt_chunks == 0);
        jage::ecs::Entity victim{};
        { jage::ecs::Query qq(w, jage::ecs::QueryDesc{{jage::ecs::type_id<rn::MeshRenderer>()}, {}, {}, {}, false}); victim = qq.chunks()[0].entities()[3]; }
        w.advance_tick();
        w.set_enabled(victim, false);
        rn::ExtractStats s = ex3.extract(w, inst, lights, cam);
        JAGE_CHECK(s.instances == 9 && s.rebuilt_chunks >= 1);
        for (const rn::ExtractedInstance& i : inst) JAGE_CHECK(i.entity != victim);
        w.advance_tick();
        w.set_enabled(victim, true);
        s = ex3.extract(w, inst, lights, cam);
        JAGE_CHECK(s.instances == 10 && s.rebuilt_chunks >= 1);
        s = ex3.extract(w, inst, lights, cam);
        JAGE_CHECK(s.instances == 10 && s.rebuilt_chunks == 0);
    }
    // clear() forgets the world as well
    ex2.clear();
    JAGE_CHECK(ex2.world_id() == 0 && ex2.cached_chunks() == 0);
}

namespace {
// A pool of renderers a game re-places and shows in its simulation and hides in its presentation, as a draw-mesh shim does
struct RendererPool {
    std::vector<jage::ecs::Entity> slots;
    std::vector<float> placed;
    std::vector<std::uint8_t> shown;
    std::uint32_t used = 0;
};
void place_pool(jage::ecs::World& w, const jage::sim::Tick& t, void* user) {
    RendererPool& p = *static_cast<RendererPool*>(user);
    p.used = 100 + static_cast<std::uint32_t>(t.step * 37 % 200);
    const float shift = static_cast<float>(t.step / 2 % 5);  // the first drawn prop changes: every slot moves on
    for (std::uint32_t j = 0; j < p.used; ++j) {
        const float x = (static_cast<float>(j) + shift) * 2;
        if (p.placed[j] != x) { if (jage::scene::Transform* tr = w.get<jage::scene::Transform>(p.slots[j])) tr->position = {x, 0, 0}; p.placed[j] = x; }
        if (p.shown[j] == 0) { w.set_enabled(p.slots[j], true); p.shown[j] = 1; }
    }
}
}  // namespace

JAGE_TEST(extract, pooled_renderers_re_placed_shown_and_hidden_between_frames_extract_where_they_stand) {
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    RendererPool pool;
    std::map<std::uint64_t, std::uint32_t> slot_of;
    for (std::uint32_t j = 0; j < 300; ++j) {
        const jage::ecs::Entity e = w.create(types);
        w.get<rn::MeshRenderer>(e)->mesh.id = 1;
        slot_of[e.id()] = j;
        pool.slots.push_back(e);
    }
    pool.placed.assign(300, -1.0f);
    pool.shown.assign(300, 1);
    // an entity of the same archetype the presentation moves after the transforms were composed
    const jage::ecs::Entity follower = w.create(types);
    w.get<rn::MeshRenderer>(follower)->mesh.id = 2;
    jage::sim::System place;
    place.name = "test-pool";
    place.writes = {jage::ecs::type_id<jage::scene::Transform>()};
    place.main = place_pool;
    place.user = &pool;
    (void)sim.add(place);
    JAGE_CHECK(jage::scene::transforms_scheduled(w));
    rn::Extractor ex;
    std::vector<rn::ExtractedInstance> inst;
    std::vector<rn::ExtractedLight> lights;
    rn::ExtractedCamera cam;
    std::uint32_t wrong_count = 0, wrong_place = 0, hidden_drawn = 0;
    for (int frame = 0; frame < 90; ++frame) {
        // a frame runs one step, none (every seventh) or two (every eleventh)
        const int steps = frame % 7 == 6 ? 0 : frame % 11 == 10 ? 2 : 1;
        for (int s = 0; s < steps; ++s) (void)sim.step_once();
        for (std::uint32_t j = pool.used; j < 300; ++j) if (pool.shown[j] != 0) { w.set_enabled(pool.slots[j], false); pool.shown[j] = 0; }
        w.get<jage::scene::Transform>(follower)->position = {0, static_cast<float>(frame), 0};
        (void)ex.extract(w, inst, lights, cam);
        std::uint32_t props = 0;
        for (const rn::ExtractedInstance& i : inst) {
            if (i.entity == follower) continue;
            ++props;
            const std::uint32_t j = slot_of[i.entity.id()];
            if (j >= pool.used) ++hidden_drawn;
            else if (i.world.at(0, 3) != pool.placed[j]) ++wrong_place;
        }
        if (props != pool.used) ++wrong_count;
    }
    if (wrong_count + wrong_place + hidden_drawn != 0) std::printf("    frames with a wrong count %u, renderers at a stale place %u, hidden ones drawn %u\n", wrong_count, wrong_place, hidden_drawn);
    JAGE_CHECK(wrong_count == 0 && wrong_place == 0 && hidden_drawn == 0);
}

namespace {

class SetGate final : public rn::AssetGate {
public:
    std::set<std::uint64_t> bound;
    bool settled(std::uint64_t id, bool) override { return id == 0 || bound.contains(id); }
    [[nodiscard]] bool still_bound(std::uint64_t id, bool) const override { return id == 0 || bound.contains(id); }
};

}  // namespace

// A withheld row tested again while its id is still unbound stays withheld and looks nothing up, carried or rebuilt.
JAGE_TEST(extract, a_withheld_row_tested_again_and_still_unbound_looks_nothing_up) {
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World w;
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    constexpr std::uint64_t kMesh = 0x5e1ea5e000001601ull, kMaterial = 0x5e1ea5e000001602ull, kUnbound = 0x5e1ea5e000001603ull;
    std::vector<jage::ecs::Entity> ents;
    for (int i = 0; i < 9; ++i) {
        const jage::ecs::Entity e = w.create(types);
        w.get<rn::MeshRenderer>(e)->mesh.id = i == 8 ? kUnbound : kMesh;
        w.get<rn::MeshRenderer>(e)->material.id = kMaterial;
        ents.push_back(e);
    }
    w.advance_tick();
    SetGate gate;
    gate.bound = {kMesh, kMaterial};
    rn::Extractor ex;
    std::uint64_t version = 1;
    ex.set_asset_gate(&gate, version);
    std::vector<rn::ExtractedInstance> inst;
    std::vector<rn::ExtractedLight> lights;
    rn::ExtractedCamera cam;
    rn::ExtractStats s = ex.extract(w, inst, lights, cam);
    JAGE_CHECK(s.withheld == 1 && s.instances == 8);
    // the gate version moves every frame; on the third another row's renderer is written, so the chunk's verdict is not carried
    std::uint32_t lookups = 0, indexes = 0, withheld_frames = 0;
    for (int f = 0; f < 4; ++f) {
        w.advance_tick();
        ex.set_asset_gate(&gate, ++version);
        if (f == 2) w.get<rn::MeshRenderer>(ents[0])->material.id = kMaterial;
        s = ex.extract(w, inst, lights, cam);
        lookups += s.lookups;
        indexes += s.cache_indexes;
        if (s.withheld == 1 && s.instances == 8) ++withheld_frames;
    }
    std::printf("    four tests of the withheld row: lookups %u, whole-cache indexes %u, frames withheld %u\n", lookups, indexes, withheld_frames);
    JAGE_CHECK(lookups == 0 && indexes == 0 && withheld_frames == 4);
    gate.bound.insert(kUnbound);
    w.advance_tick();
    ex.set_asset_gate(&gate, ++version);
    s = ex.extract(w, inst, lights, cam);
    JAGE_CHECK(s.withheld == 0 && s.instances == 9);
}

JAGE_TEST(batching, a_sheared_world_matrix_keeps_its_bounding_sphere_around_the_box) {
    // a parent scaled (4, 1, 1) over a child turned 45 degrees about z: the unit box reaches 5.745 from its centre
    const rn::Mat4 shear = rn::Mat4::scale(4, 1, 1) * rn::Mat4::rotation(rn::quat_from_euler_degrees(0, 0, 45));
    float reach = 0, column = 0;
    for (int c = 0; c < 8; ++c) reach = std::max(reach, rn::length(shear.transform_point({(c & 1) != 0 ? 1.0f : -1.0f, (c & 2) != 0 ? 1.0f : -1.0f, (c & 4) != 0 ? 1.0f : -1.0f})));
    for (int col = 0; col < 3; ++col) column = std::max(column, std::sqrt(shear.at(0, col) * shear.at(0, col) + shear.at(1, col) * shear.at(1, col) + shear.at(2, col) * shear.at(2, col)));
    const float radius = std::sqrt(3.0f);
    JAGE_CHECK(near(reach, 5.7446f, 1e-3f) && near(column, 2.9155f, 1e-3f) && column * radius < reach);  // the largest column: 5.050, short of the corner
    JAGE_CHECK(near(rn::max_scale(shear), 4.0f, 1e-4f) && rn::max_scale(shear) * radius >= reach);
    // without shear it is the largest axis scale
    JAGE_CHECK(near(rn::max_scale(rn::Mat4::trs({1, 2, 3}, rn::quat_from_euler_degrees(20, 130, -45), {2, 5, 3})), 5.0f, 1e-4f));
    JAGE_CHECK(near(rn::max_scale(rn::Mat4::scale(1, 8, 1)), 8.0f, 1e-6f) && rn::max_scale(rn::Mat4{}) == 1.0f);
    // a 60 degree camera at the origin looking down -z: the box's corner is 0.18 inside the left plane, its centre 5.22 outside
    const rn::Frustum f = rn::Frustum::from(rn::Mat4::perspective(60 * 3.14159265f / 180, 1, 0.1f, 100));
    const rn::Mat4 world = rn::Mat4::translation(-11.8f, 0, -10) * shear;
    const jage::schema::Vec3 corner = world.transform_point({1, -1, -1}), centre = world.transform_point({0, 0, 0});
    JAGE_CHECK(f.contains_sphere(corner, 0) && !f.contains_sphere(centre, column * radius));
    JAGE_CHECK(f.contains_sphere(centre, rn::max_scale(world) * radius));
}

// A level switches where the sphere's share of the view falls below its fraction, one pixel of error in the view's lines, whichever way the model turns.
JAGE_TEST(batching, levels_switch_on_the_views_lines_and_never_as_the_model_turns) {
    Shared& sh = shared<kBatching>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::GpuMesh mesh;
    mesh.lods.resize(4);
    mesh.lods[1].screen_fraction = 0.4f;
    mesh.lods[2].screen_fraction = 0.15f;
    mesh.lods[3].screen_fraction = 0.04f;
    mesh.bounds_min = {-1, -2, -1}; mesh.bounds_max = {1, 2, 1};  // a crown as wide as half its height
    mesh.bounds_radius = std::sqrt(6.0f);
    const float tan_half = std::tan(sh.renderer->camera().camera.fov * 3.14159265f / 360);
    const auto first_at = [&](const rn::RenderSettings& s, const rn::Mat4& turn, std::uint32_t level, float bias) {
        for (float d = 1; d < 2000; d *= 1.005f) if (sh.renderer->select_lod(mesh, rn::Mat4::translation(0, 0, -d) * turn, s, bias) >= level) return d;
        return 0.0f;
    };
    rn::RenderSettings s;
    float worst = 0;
    for (const std::uint32_t lines : {1080u, 1440u, 2160u}) for (const float yaw : {0.0f, 20.0f, 45.0f, 70.0f}) for (const float threshold : {1.0f, 2.0f}) for (std::uint32_t l = 1; l < 4; ++l) {
        s.height = lines;
        s.mesh_lod_threshold = threshold;
        const float wanted = mesh.bounds_radius * (static_cast<float>(lines) / 1080.0f / threshold) / (mesh.lods[l].screen_fraction * tan_half);
        const float got = first_at(s, rn::Mat4::rotation(rn::quat_from_euler_degrees(yaw * 0.5f, yaw, 0)), l, 0);
        worst = std::max(worst, std::fabs(got / wanted - 1));
    }
    std::printf("    largest departure from the stated switch distance: %.2f %%\n", static_cast<double>(worst * 100));
    JAGE_CHECK(worst < 0.006f);  // a step of the search
    // an impostor keeps its share of the view: turning the model and more lines leave its distance
    const auto impostor_from = [&](const rn::RenderSettings& at, float yaw) {
        for (float d = 1; d < 2000; d *= 1.005f) if (sh.renderer->select_lod(mesh, rn::Mat4::translation(0, 0, -d) * rn::Mat4::rotation(rn::quat_from_euler_degrees(0, yaw, 0)), at, 0, 0.06f) == 4) return d;
        return 0.0f;
    };
    s.mesh_lod_threshold = 1; s.height = 1080;
    const float stands = impostor_from(s, 0), turned_at = impostor_from(s, 45);
    s.height = 2160;
    const float tall_at = impostor_from(s, 45);
    std::printf("    the impostor starts at %.2f, turned at %.2f, turned at 2160 lines at %.2f\n", static_cast<double>(stands), static_cast<double>(turned_at), static_cast<double>(tall_at));
    JAGE_CHECK(stands > 0 && near(turned_at / stands, 1.0f, 0.006f) && near(tall_at / stands, 1.0f, 0.006f));
    // the quality level's bias is the LOD groups'; the renderer's own still counts, and a scaled frame picks as its display does
    s.mesh_lod_threshold = 1; s.height = 1080;
    const float plain = first_at(s, {}, 2, 0);
    s.lod_bias = 2;
    JAGE_CHECK(first_at(s, {}, 2, 0) == plain && near(first_at(s, {}, 2, 1) / plain, 2.0f, 0.02f));
    s.height = 540; s.display_height = 1080;
    JAGE_CHECK(first_at(s, {}, 2, 0) == plain);
}

// A flat first part whose levels cost nothing, and a second twice its size with detail: the pair waits for the second.
JAGE_TEST(batching, a_flat_first_part_does_not_take_the_detail_of_the_others) {
    Shared& sh = shared<kBatching>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer renderer(*sh.device);  // its own: the parts stay out of the shared renderer's counts
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    const auto levels = [](float size, std::initializer_list<float> fractions) {
        jage::assets::MeshBlob blob;
        for (const float at : fractions) { jage::assets::LodLevel l; l.mesh = rn::make_cube(size); l.screen_fraction = at; blob.lods.push_back(std::move(l)); }
        return blob;
    };
    rn::MeshStore& store = renderer.meshes();
    const std::uint32_t parts[] = {store.add("join/flat", levels(1, {1, 1, 1, 1})), store.add("join/detail", levels(2, {1, 0.4f, 0.1f})), store.add("join/whole", levels(4, {1}))};
    const std::uint32_t alone = store.add("join/alone", levels(1, {1, 1, 1, 1}));
    renderer.bind_mesh_parts(355200, parts);
    renderer.bind_mesh_parts(355210, {&alone, 1});
    const rn::GpuMesh *first = store.mesh(parts[0]), *second = store.mesh(parts[1]), *single = store.mesh(alone);
    JAGE_CHECK(first != nullptr && second != nullptr && single != nullptr && first->lods.size() == 4);
    if (first == nullptr || second == nullptr || single == nullptr || first->lods.size() != 4) return;
    rn::RenderSettings s;
    for (float d = 1; d < 400; d *= 1.02f) {
        const rn::Mat4 at = rn::Mat4::translation(0, 0, -d);
        const std::uint32_t pair = renderer.select_lod(*first, at, s, 0), wanted = renderer.select_lod(*second, at, s, 0);
        JAGE_CHECK(std::min(pair, 2u) == wanted);
    }
    JAGE_CHECK(second->lods[1].screen_fraction == 0.4f && single->lods[1].screen_fraction == 1.0f);
}

JAGE_TEST(batching, a_mesh_picks_its_lod_by_its_largest_scale_not_by_its_x_axis) {
    Shared& sh = shared<kBatching>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::GpuMesh mesh;
    mesh.lods.resize(3);
    mesh.lods[1].screen_fraction = 0.5f;
    mesh.lods[2].screen_fraction = 0.1f;
    mesh.bounds_radius = 1;
    const rn::RenderSettings lines = [] { rn::RenderSettings s; s.height = 1080; return s; }();
    // a place where a radius of 1 and of 8 pick different levels: a mesh stretched to 8 along y picks as the one of 8
    bool found = false;
    for (int k = 1; k < 400 && !found; ++k) {
        const rn::Mat4 at = rn::Mat4::translation(0, 0, -static_cast<float>(k));
        const std::uint32_t unit = sh.renderer->select_lod(mesh, at, lines, 0), eightfold = sh.renderer->select_lod(mesh, at * rn::Mat4::scale(8, 8, 8), lines, 0);
        if (unit == eightfold) continue;
        found = true;
        JAGE_CHECK(sh.renderer->select_lod(mesh, at * rn::Mat4::scale(1, 8, 1), lines, 0) == eightfold);
        JAGE_CHECK(sh.renderer->select_lod(mesh, at * rn::Mat4::scale(1, 1, 8), lines, 0) == eightfold);
    }
    JAGE_CHECK(found);
}

JAGE_TEST(batching, a_short_view_picks_coarser_mesh_geometry) {
    Shared& sh = shared<kBatching>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::GpuMesh mesh;
    mesh.lods.resize(3);
    mesh.lods[1].screen_fraction = 0.5f;
    mesh.lods[2].screen_fraction = 0.1f;
    mesh.bounds_radius = 1;
    rn::RenderSettings tall, low;
    tall.height = 1080; low.height = 200;
    bool coarser = false;
    for (int k = 2; k < 40; ++k) {
        const rn::Mat4 at = rn::Mat4::translation(0, 0, -static_cast<float>(k));
        if (sh.renderer->select_lod(mesh, at, tall, 0) < sh.renderer->select_lod(mesh, at, low, 0)) coarser = true;
    }
    JAGE_CHECK(coarser);
}

// A material file states its temporal response and reactive scale; one that states neither keeps its record's bits and its text.
JAGE_TEST(materials, a_material_states_its_temporal_response_and_a_silent_one_keeps_its_record) {
    rn::MaterialAsset plain;
    plain.name = "pane";
    plain.shader = "Lit";
    plain.surface.surface = rn::SurfaceType::Transparent;
    const rn::GpuMaterial before = plain.record();
    const std::string text = jage::core::json::write(plain.to_json());
    JAGE_CHECK(text.find("temporal_response") == std::string::npos && text.find("reactive_scale") == std::string::npos);
    JAGE_CHECK(rn::temporal_response(before) == rn::TemporalResponse::Auto && near(rn::reactive_scale(before), 1.0f) && (before.features & (rn::GpuMaterial::kFeatureResponseMask | rn::GpuMaterial::kFeatureReactiveMask)) == 0);
    JAGE_CHECK(rn::material_render_state(before).response == rn::TemporalResponse::Auto && rn::make_render_state(rn::material_render_state(before)) >> 27 == 0);
    JAGE_CHECK(rn::resolved_temporal_response(rn::TemporalResponse::Auto, true) == rn::TemporalResponse::Reactive && rn::resolved_temporal_response(rn::TemporalResponse::Auto, false) == rn::TemporalResponse::Surface &&
               rn::resolved_temporal_response(rn::TemporalResponse::None, true) == rn::TemporalResponse::None);
    rn::MaterialAsset water = plain;
    water.temporal_response = rn::TemporalResponse::SurfaceReactive;
    water.reactive_scale = 0.25f;
    const jage::core::json::Value v = water.to_json();
    rn::MaterialAsset read;
    std::string error;
    JAGE_CHECK(read.from_json(v, error) && read.temporal_response == rn::TemporalResponse::SurfaceReactive && near(read.reactive_scale, 0.25f));
    JAGE_CHECK(jage::core::json::write(read.to_json()) == jage::core::json::write(v));
    // so with the lying snow: silence takes it
    rn::MaterialAsset lava = plain, cooled;
    lava.lying_snow = false;
    const jage::core::json::Value refusing = lava.to_json();
    JAGE_CHECK(plain.lying_snow && text.find("lying_snow") == std::string::npos && (before.features & rn::GpuMaterial::kFeatureNoSnow) == 0);
    JAGE_CHECK(cooled.from_json(refusing, error) && !cooled.lying_snow && (cooled.record().features & rn::GpuMaterial::kFeatureNoSnow) != 0);
    jage::core::json::Value odd = refusing;
    odd.set("lying_snow", jage::core::json::Value(1.0));
    JAGE_CHECK(!cooled.from_json(odd, error) && error.find("lying_snow") != std::string::npos);
    const rn::GpuMaterial rec = read.record();
    JAGE_CHECK(rn::temporal_response(rec) == rn::TemporalResponse::SurfaceReactive && std::fabs(rn::reactive_scale(rec) - 0.25f) <= 0.5f / 255.0f);
    // the stated response reaches the packed state a pipeline key carries, and every other bit of the record stays
    const std::uint32_t packed = rn::make_render_state(rn::material_render_state(rec));
    JAGE_CHECK(packed >> 27 == 5u && rn::unpack_render_state(packed).response == rn::TemporalResponse::SurfaceReactive && (packed & 0x07FFFFFFu) == rn::make_render_state(rn::material_render_state(before)));
    JAGE_CHECK((rec.features & ~(rn::GpuMaterial::kFeatureResponseMask | rn::GpuMaterial::kFeatureReactiveMask)) == before.features && rec.flags == before.flags && rec.render_state == before.render_state);
    // the water's family default, and what its file states instead
    rn::MaterialAsset lake;
    lake.shader = std::string(rn::kJageWater);
    JAGE_CHECK(rn::temporal_response(lake.record()) == rn::TemporalResponse::SurfaceReactive && std::fabs(rn::reactive_scale(lake.record()) - 0.25f) <= 0.5f / 255.0f);
    JAGE_CHECK(jage::core::json::write(lake.to_json()).find("temporal_response") == std::string::npos);
    lake.temporal_response = rn::TemporalResponse::Reactive;
    JAGE_CHECK(rn::temporal_response(lake.record()) == rn::TemporalResponse::Reactive && near(rn::reactive_scale(lake.record()), 1.0f));
    lake.temporal_response = rn::TemporalResponse::Auto;
    lake.reactive_scale = 0.5f;
    JAGE_CHECK(rn::temporal_response(lake.record()) == rn::TemporalResponse::SurfaceReactive && std::fabs(rn::reactive_scale(lake.record()) - 0.5f) <= 1.0f / 255.0f);
    // the five names, and a file with another word or a scale outside 0 to 1 is refused
    for (const rn::TemporalResponse r : {rn::TemporalResponse::Auto, rn::TemporalResponse::Surface, rn::TemporalResponse::Reactive, rn::TemporalResponse::None, rn::TemporalResponse::SurfaceReactive}) {
        rn::TemporalResponse back = rn::TemporalResponse::Auto;
        JAGE_CHECK(rn::parse_temporal_response(rn::temporal_response_name(r), back) && back == r);
    }
    jage::core::json::Value bad;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({"format":"jage-material","version":2,"name":"x","shader":"Lit","temporal_response":"composition"})", bad, perr));
    rn::MaterialAsset refused;
    JAGE_CHECK(!refused.from_json(bad, error) && error.find("temporal_response") != std::string::npos);
    JAGE_CHECK(jage::core::json::parse(R"({"format":"jage-material","version":2,"name":"x","shader":"Lit","reactive_scale":1.5})", bad, perr));
    JAGE_CHECK(!refused.from_json(bad, error) && error.find("reactive_scale") != std::string::npos);
}

// The Inspector's texture slots: what the binder reads for the shader, then the other keys of the file
JAGE_TEST(materials, texture_slots_follow_the_shader_and_keep_the_file_s_own_keys) {
    rn::MaterialAsset lit;
    lit.textures["_Custom"] = "textures/a.png";
    const std::vector<std::string> metallic = lit.texture_slots();
    lit.surface.workflow = rn::WorkflowMode::Specular;
    const std::vector<std::string> specular = lit.texture_slots();
    rn::MaterialAsset terrain;
    terrain.shader = "TerrainLit";
    terrain.terrain.layers.resize(2);
    const std::vector<std::string> layers = terrain.texture_slots();
    const auto has = [](const std::vector<std::string>& v, const char* k) { return std::find(v.begin(), v.end(), k) != v.end(); };
    std::printf("    lit %zu slots, specular %zu, terrain %zu\n", metallic.size(), specular.size(), layers.size());
    JAGE_CHECK(metallic.front() == "_BaseMap" && has(metallic, "_MetallicGlossMap") && !has(metallic, "_SpecGlossMap") && metallic.back() == "_Custom");
    JAGE_CHECK(has(specular, "_SpecGlossMap") && !has(specular, "_MetallicGlossMap"));
    JAGE_CHECK(layers.size() == 8 && layers[0] == "_Splat0" && layers[5] == "_Mask1" && layers[6] == "_TerrainHolesTexture" && layers[7] == "_PuddleMap");
}

JAGE_TEST(materials, the_engine_s_own_shader_names_read_as_their_shaders) {
    namespace js = jage::core::json;
    std::string error;
    js::Value doc;
    js::ParseError parsed;
    rn::MaterialAsset water;
    JAGE_CHECK(js::parse(R"({"format": "jage-material", "version": 1, "name": "sea", "shader": "JAGE/Water"})", doc, parsed) && water.from_json(doc, error));
    JAGE_CHECK(water.shader == rn::kJageWater && water.shader == "JAGE/Water" && water.to_json().find("format")->as_string() == "jage-material");
    rn::SkyboxMaterial sky;
    JAGE_CHECK(js::parse(R"({"format": "jage-material", "version": 1, "name": "sky", "shader": "JAGE/PhysicalSky"})", doc, parsed) && sky.from_json(doc, error));
    JAGE_CHECK(sky.shader == rn::kPhysicalSky && rn::SkyboxMaterial::is_skybox_shader("JAGE/CubeSky"));
    JAGE_CHECK(rn::RuntimeMaterial("JAGE/PhysicalSky").shader() == rn::kPhysicalSky);
    rn::ShaderByName by_name;
    JAGE_CHECK(rn::find_shader("JAGE/PhysicalSky", by_name) && by_name.library == rn::kPhysicalSky);
}

JAGE_TEST(materials, assets_round_trip_and_model_materials_convert) {
    rn::MaterialAsset a;
    a.name = "wood";
    a.shader = "Lit";
    a.surface.base_color.r = 0.5f;
    a.surface.metallic = 0.2f;
    a.surface.smoothness = 0.7f;
    a.surface.alpha_clip = true;
    a.textures["_BaseMap"] = "textures/wood.png";
    a.surface.cull = rn::RenderFace::Both;
    const jage::core::json::Value v = a.to_json();
    rn::MaterialAsset b;
    std::string error;
    JAGE_CHECK(b.from_json(v, error) && b.name == "wood" && near(b.record().base_color[0], 0.5f) && near(b.record().smoothness, 0.7f) && (b.record().flags & rn::kAlphaClip) && (b.record().flags & rn::kDoubleSided) && b.textures.at("_BaseMap") == "textures/wood.png");
    JAGE_CHECK(jage::core::json::write(b.to_json()) == jage::core::json::write(v));
    // a version 1 asset (the hand-written property block before the schema) still reads
    jage::core::json::Value old;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({"format":"jage-material","version":1,"name":"old","shader":"SimpleLit","properties":{"_BaseColor":[1,0,0,1],"_Surface":"transparent","_Cull":"both","_WorkflowMode":"specular","_AlphaClip":false,"_ToonSteps":0},"textures":{}})", old, perr));
    rn::MaterialAsset o;
    JAGE_CHECK(o.from_json(old, error) && o.shader == "SimpleLit" && o.transparent() && o.double_sided() && o.surface.workflow == rn::WorkflowMode::Specular && (o.record().flags & rn::kSimpleLit));
    // glTF materials map onto the material record
    jage::assets::MaterialData md;
    md.name = "crate";
    md.base_color = {0.9f, 0.8f, 0.7f, 1};
    md.metallic = 0; md.roughness = 0.4f;
    md.alpha = jage::assets::MaterialData::Alpha::Mask;
    md.double_sided = true;
    md.base_color_texture.image = "crate_albedo.png";
    const rn::MaterialAsset m = rn::MaterialAsset::from_model_material(md, "models/crate.glb");
    JAGE_CHECK(m.shader == "Lit" && near(m.record().smoothness, 0.6f) && (m.record().flags & rn::kAlphaClip) && m.double_sided() && m.textures.at("_BaseMap") == "models/crate.glb#color:crate_albedo.png");
    // the base colour texture's KHR_texture_transform becomes the material's tiling and offset; a rotation has no such field
    md.base_color_texture.uv_scale = {2, 3};
    md.base_color_texture.uv_offset = {0.25f, 0.5f};
    const rn::GpuMaterial moved = rn::MaterialAsset::from_model_material(md, "models/crate.glb").record();
    JAGE_CHECK(near(moved.tiling_offset[0], 2) && near(moved.tiling_offset[1], 3) && near(moved.tiling_offset[2], 0.25f) && near(moved.tiling_offset[3], 0.5f) && near(m.record().tiling_offset[0], 1));
    md.base_color_texture.uv_rotation = 0.5f;
    JAGE_CHECK(near(rn::MaterialAsset::from_model_material(md, "models/crate.glb").record().tiling_offset[0], 1));
    // a metallic-roughness map carries the factors (smoothness scale 1) and is named by its image and factors, so materials sharing both share it
    md.metallic_roughness_texture.image = "embedded:0";
    md.metallic_roughness_texture.uv_scale = md.base_color_texture.uv_scale;
    md.metallic_roughness_texture.uv_offset = md.base_color_texture.uv_offset;
    md.occlusion_texture = md.metallic_roughness_texture;
    md.emissive = {1, 1, 1};
    const rn::MaterialAsset mapped = rn::MaterialAsset::from_model_material(md, "models/crate.glb");
    jage::assets::MaterialData twin = md;
    twin.name = "crate_b";
    JAGE_CHECK(mapped.textures.at("_MetallicGlossMap") == "models/crate.glb#mr:embedded:0@0,26214" && mapped.textures.at("_OcclusionMap") == "models/crate.glb#occlusion:embedded:0" && near(mapped.record().smoothness, 1) && mapped.shader == "Lit");
    JAGE_CHECK(rn::MaterialAsset::from_model_material(twin, "models/crate.glb").textures.at("_MetallicGlossMap") == mapped.textures.at("_MetallicGlossMap"));
    twin.metallic_map_gray = true;
    JAGE_CHECK(rn::MaterialAsset::from_model_material(twin, "models/crate.glb").textures.at("_MetallicGlossMap") == "models/crate.glb#mr:embedded:0@0,26214,gray");
    // Bug: KHR_materials_unlit drew the base colour plus the emission; Unlit keeps the base colour and its map alone
    jage::assets::MaterialData unlit = md;
    unlit.unlit = true;
    unlit.normal_texture.image = "n.png";
    unlit.emissive_texture.image = "e.png";
    const rn::MaterialAsset flat = rn::MaterialAsset::from_model_material(unlit, "models/crate.glb");
    JAGE_CHECK(flat.shader == "Unlit" && flat.textures.size() == 1 && flat.textures.count("_BaseMap") == 1 && near(flat.record().emission_color[0], 0) && near(flat.record().emission_color[1], 0) && near(flat.record().emission_color[2], 0));
    unlit.normal_texture.texcoord = 1;
    JAGE_CHECK((rn::model_material_issues(unlit) == std::vector<std::string>{"base map has a texture rotation, Lit has no field for it"}));
    // what Lit approximates is named
    md.normal_texture.image = "n.png";
    md.normal_texture.texcoord = 1;
    md.normal_texture.uv_scale = md.base_color_texture.uv_scale;
    md.normal_texture.uv_offset = md.base_color_texture.uv_offset;
    md.emissive_texture.image = "e.png";
    const std::vector<std::string> issues = rn::model_material_issues(md);
    JAGE_CHECK((issues == std::vector<std::string>{"base map has a texture rotation, Lit has no field for it", "normal map reads UV set 1, Lit samples UV set 0", "emissive map has its own texture transform, Lit applies the base map's to every map"}));
    // Bug: without a base map a map's transform was dropped and nothing named; the first map present sets it and the others are compared to it
    jage::assets::MaterialData tiled;
    tiled.normal_texture.image = "n.png";
    tiled.normal_texture.uv_scale = {4, 4};
    JAGE_CHECK(near(rn::MaterialAsset::from_model_material(tiled, "models/crate.glb").record().tiling_offset[0], 4) && rn::model_material_issues(tiled).empty());
    tiled.emissive_texture.image = "e.png";
    JAGE_CHECK((rn::model_material_issues(tiled) == std::vector<std::string>{"emissive map has its own texture transform, Lit applies the normal map's to every map"}));
    // the parallax bias defaults to 1 (manual 15, "Parallax bias")
    JAGE_CHECK(near(rn::SurfaceMaterialProperties{}.parallax_bias, 1) && near(rn::GpuMaterial{}.parallax_bias, 1));
}

// A double-sided Lit material flips a back face's normal unless it says to keep it (a coast game's furled sails)
JAGE_TEST(materials, a_double_sided_lit_material_flips_or_keeps_its_back_face_normals) {
    rn::MaterialAsset kept;
    kept.shader = "Lit";
    kept.surface.cull = rn::RenderFace::Both;
    kept.surface.flip_back_normals = false;
    JAGE_CHECK((kept.record().flags & rn::kDoubleSided) != 0 && (kept.record().features & rn::GpuMaterial::kFeatureKeepBackNormals) != 0);
    rn::MaterialAsset own;
    own.shader = "Lit";
    own.surface.cull = rn::RenderFace::Both;
    JAGE_CHECK(own.surface.flip_back_normals && (own.record().features & rn::GpuMaterial::kFeatureKeepBackNormals) == 0);
}

// a cluster over max_lights_per_cluster keeps the closest lights, in any creation order
JAGE_TEST(batching, cluster_cap_keeps_the_closest_lights_in_any_creation_order) {
    Shared& sh = shared<kBatching>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.max_lights_per_cluster = 8;
    // nine lamps 0.02 apart along +x, 8.5 in front of the camera: one cluster holds all nine, distance grows with k
    constexpr int kLamps = 9;
    const std::uint32_t per = rn::kClusterStride;
    auto kept_per_cluster = [&](bool reversed, std::vector<std::uint32_t>& kept_masks, bool& ascending) {
        jage::ecs::World world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = world.create(cam_types);
        world.get<jage::scene::Transform>(cam)->position = {0, 0, 0};
        const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        for (int n = 0; n < kLamps; ++n) {
            const int k = reversed ? kLamps - 1 - n : n;
            const jage::ecs::Entity e = world.create(light_types);
            world.get<jage::scene::Transform>(e)->position = {0.02f * static_cast<float>(k), 0, -8.5f};
            rn::Light* l = world.get<rn::Light>(e);
            l->kind = rn::LightKind::Point; rn::set_reference_intensity(*l, 1); l->range = 1.0f; l->shadows = false;
        }
        world.advance_tick();
        std::vector<std::uint8_t> pixels;
        std::string err;
        JAGE_CHECK(renderer.render_to_image(world, settings, pixels, err));
        std::vector<std::uint32_t> clusters;
        JAGE_CHECK(renderer.read_clusters(clusters));
        const std::vector<rn::ExtractedLight>& lights = renderer.lights();
        JAGE_CHECK(lights.size() == static_cast<std::size_t>(kLamps));
        kept_masks.assign(clusters.size() / per, 0u);
        ascending = true;
        for (std::size_t c = 0; c < kept_masks.size(); ++c) {
            const std::uint32_t n = clusters[c * per] & 0xFFFFu;
            for (std::uint32_t i = 0; i < n; ++i) {
                const std::uint32_t idx = clusters[c * per + 1 + i];
                if (i > 0 && idx <= clusters[c * per + i]) ascending = false;  // the list stays in table order
                const int k = static_cast<int>(lights[idx].position.x / 0.02f + 0.5f);
                kept_masks[c] |= 1u << k;
            }
        }
    };
    std::vector<std::uint32_t> a, b;
    bool asc_a = false, asc_b = false;
    kept_per_cluster(false, a, asc_a);
    kept_per_cluster(true, b, asc_b);
    JAGE_CHECK(asc_a && asc_b && a.size() == b.size() && !a.empty());
    // the same lamps in every cluster whichever lamp was created first
    JAGE_CHECK(a == b);
    // a cluster that holds all nine lamps drops the farthest one (k = 8) and nothing else
    std::size_t capped = 0;
    for (const std::uint32_t m : a) {
        JAGE_CHECK(std::popcount(m) <= 8);
        if (std::popcount(m) == 8 && (m & (1u << 8)) == 0) ++capped;
    }
    JAGE_CHECK(capped > 0);
}

// what the cap, Disabled or a lost atlas tile drops folds into the cluster's ambient term; no drop runs no fold variant
JAGE_TEST(batching, dropped_lights_fold_into_the_cluster_ambient_term) {
    Shared& sh = shared<kBatching>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    const std::uint32_t per = rn::kClusterStride;
    struct Lists { std::size_t listed = 0, folded = 0; float fold = 0; bool lamp_listed = false; };
    // nine lamps in one cluster as above, plus optional shadowed directional lights that take the atlas
    const auto run = [&](const rn::RenderSettings& settings, int directional, bool shadowed_lamps, Lists& out, bool reversed = false, float depth = 8.5f) {
        jage::ecs::World world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        (void)world.create(cam_types);
        const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        for (int k = 0; k < directional; ++k) {
            rn::Light* l = world.get<rn::Light>(world.create(light_types));
            l->kind = rn::LightKind::Directional; l->intensity = k == 0 ? 2.0f : 0.5f; l->shadows = true;
        }
        for (int n = 0; n < 9; ++n) {
            const int k = reversed ? 8 - n : n;
            const jage::ecs::Entity e = world.create(light_types);
            world.get<jage::scene::Transform>(e)->position = {0.02f * static_cast<float>(k), 0, -depth};
            rn::Light* l = world.get<rn::Light>(e);
            l->kind = rn::LightKind::Point; l->intensity = 1; l->range = 1.0f; l->shadows = shadowed_lamps;
        }
        world.advance_tick();
        std::vector<std::uint8_t> pixels;
        std::string err;
        JAGE_CHECK(renderer.render_to_image(world, settings, pixels, err));
        std::vector<std::uint32_t> clusters;
        JAGE_CHECK(renderer.read_clusters(clusters));
        out = {};
        for (std::size_t c = 0; c + per <= clusters.size(); c += per) {
            const std::uint32_t n = clusters[c] & 0xFFFFu;
            out.listed = std::max<std::size_t>(out.listed, n);
            for (std::uint32_t i = 0; i < n; ++i) out.lamp_listed = out.lamp_listed || clusters[c + 1 + i] >= static_cast<std::uint32_t>(directional);
            if ((clusters[c] & rn::kClusterFoldBit) == 0) continue;
            ++out.folded;
            float f = 0;
            std::memcpy(&f, &clusters[c + 1 + 64], 4);
            out.fold = std::max(out.fold, f);
        }
    };
    rn::RenderSettings settings = rn::test_scene_settings();
    Lists l;
    // the cap of 8 drops the farthest lamp: its cluster carries the fold, the list keeps eight
    settings.max_lights_per_cluster = 8;
    run(settings, 0, false, l);
    JAGE_CHECK(renderer.stats().cluster_fold && l.folded > 0 && l.fold > 0 && l.listed == 8);
    // created farthest first, the eviction path drops the same lamp and folds it once
    Lists r;
    run(settings, 0, false, r, true);
    JAGE_CHECK(r.folded == l.folded && r.fold == l.fold && r.listed == 8);
    const float cap_fold = l.fold;
    // 60 m out a cluster is wider than the lamps' 1 m range: the dropped lamp still folds its light
    run(settings, 0, false, l, false, 60.0f);
    std::printf("    lamps of 1 m range 60 m out: %zu clusters fold, the largest term %g\n", l.folded, static_cast<double>(l.fold));
    JAGE_CHECK(renderer.stats().cluster_fold && l.folded > 0 && l.fold > 0);
    // with the fold off the same frame drops the lamp and folds nothing
    settings.light_fold = false;
    run(settings, 0, false, l);
    JAGE_CHECK(!renderer.stats().cluster_fold && l.folded == 0 && l.listed == 8);
    // no drop: the plain variant, no fold word
    settings.light_fold = true;
    settings.max_lights_per_cluster = 64;
    run(settings, 0, false, l);
    JAGE_CHECK((renderer.stats().cluster_cull || renderer.stats().cluster_cpu) && !renderer.stats().cluster_fold && l.folded == 0 && l.listed == 9);  // the CPU lists without compute_buffers
    // Disabled: no lamp is listed, every lamp folds
    settings.additional_lights = rn::AdditionalLights::Disabled;
    run(settings, 0, false, l);
    JAGE_CHECK(renderer.stats().cluster_fold && l.listed == 0 && l.folded > 0 && l.fold > cap_fold);
    settings.additional_lights = rn::AdditionalLights::PerPixel;
    // three shadowed suns share half the atlas: the lamps keep their tiles in the local lights' atlas, none folds
    settings.shadows = true;
    run(settings, 3, true, l);
    std::printf("    three suns: %u lamps with a local tile, %u lights folded\n", renderer.stats().local_shadow_lights, renderer.stats().lights_folded);
    JAGE_CHECK(renderer.stats().lights_folded == 0 && renderer.stats().local_shadow_lights == 9);
    // at an atlas of 256 five suns' levels are at their floor (atlas/4) and hold more than the atlas: the last sun loses its levels, the lamps keep their local tiles
    settings.shadow_atlas = 256;
    run(settings, 5, true, l);
    std::set<std::uint32_t> suns_kept;
    for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0) suns_kept.insert(v.light);
    std::printf("    five suns at an atlas of 256: %u lamps with a local tile, %u lights folded, %zu of 5 suns keep their levels\n", renderer.stats().local_shadow_lights, renderer.stats().lights_folded, suns_kept.size());
    JAGE_CHECK(renderer.stats().lights_folded == 0 && renderer.stats().local_shadow_lights == 9 && suns_kept.size() == 4);
    // the lamps fold only without a local atlas
    settings.local_shadow_atlas = 0;
    run(settings, 3, true, l);
    std::printf("    local_shadow_atlas 0: %u lights folded, %zu clusters with a fold\n", renderer.stats().lights_folded, l.folded);
    JAGE_CHECK(renderer.stats().lights_folded == 9 && renderer.stats().cluster_fold && !l.lamp_listed && l.folded > 0);
}

// what the quality checks read: at one sample the target as it is, an infinite colour kept (the shaders' max() turn a NaN colour to 0); at four its bound, and the matrix's still takes the infinity of one
JAGE_TEST(batching, render_to_float_keeps_infinity) {
    Shared& sh = shared<kBatching>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer renderer(*sh.device);  // its own: the extra material stays out of the shared renderer's counts
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    // an Unlit cube before the camera, infinite in colour
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    rn::GpuMaterial m;
    m.sampler = renderer.textures().sampler();
    m.base_color[0] = m.base_color[1] = m.base_color[2] = std::numeric_limits<float>::infinity();
    const std::uint32_t material = renderer.materials().add("test/inf", m, "Unlit", false, false);
    const jage::ecs::Entity e = world.create(types);
    world.get<jage::scene::Transform>(e)->position = {-0.5f, 1.5f, 1};
    rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
    mr->mesh.id = 6000;
    mr->material.id = 6001;
    renderer.bind_mesh(mr->mesh.id, ts.mesh_cube);
    renderer.bind_material(mr->material.id, material);
    world.advance_tick();
    rn::RenderSettings s = rn::test_scene_settings();
    s.post = false;
    const auto infinite = [](const std::vector<float>& px) { return std::count_if(px.begin(), px.end(), [](float v) { return std::isinf(v); }); };
    std::vector<float> one, four;
    s.msaa = 1;
    JAGE_CHECK(renderer.render_to_float(world, s, one, error));
    s.msaa = 4;
    JAGE_CHECK(renderer.render_to_float(world, s, four, error));
    const auto alone = infinite(one), resolved = infinite(four), bounded = std::count(four.begin(), four.end(), 65504.0f);
    JAGE_CHECK(rn::keep_undefined_light(renderer, world, s, four, error));
    std::printf("    %td infinite values at one sample, %td at four with %td at the most a target holds, %td in the matrix's still\n", alone, resolved, bounded, infinite(four));
    JAGE_CHECK(alone > 0 && resolved == 0 && bounded > 0 && infinite(four) == alone);
}

JAGE_TEST(batching, buckets_instancing_lod_layers_and_clusters) {
    Shared& sh = shared<kBatching>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    JAGE_CHECK(renderer.meshes().count() == 3 && renderer.meshes().mesh(ts.mesh_sphere)->lods.size() == 3 && renderer.materials().count() == 10);
    rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    const rn::RenderStats& st = renderer.stats();
    // 1 plane + 8 row + child + ShadowsOnly cube + 2 far spheres = 13 extracted; the ShadowsOnly cube is not visible (layer masks: renderer.shadows)
    JAGE_CHECK(st.instances == 13 && st.visible == 12 && st.lights == 3);
    // buckets: every material of the row is its own bucket; the two far spheres share Lit with the first cube only when the LOD matches
    JAGE_CHECK(st.buckets >= 10 && st.draws == st.buckets && st.transparent_draws == 1 && st.outline_draws == 1);
    JAGE_CHECK(st.lod_histogram.size() == 3 && st.lod_histogram[1] >= 1 && st.lod_histogram[2] >= 1);
    // transparents come last, opaques front to back
    const std::vector<rn::Bucket>& b = renderer.buckets();
    JAGE_CHECK(b.back().transparent && !b.front().transparent);
    // the cluster buffer: the directional sun sits in every cluster, the point lamp only near it
    std::vector<std::uint32_t> clusters;
    JAGE_CHECK(renderer.read_clusters(clusters));
    const std::uint32_t per = rn::kClusterStride;
    std::size_t with_sun = 0, with_lamp = 0, total = clusters.size() / per;
    for (std::size_t c = 0; c < total; ++c) { const std::uint32_t n = clusters[c * per]; bool sun = false, lamp = false; for (std::uint32_t i = 0; i < n && i < 64; ++i) { if (clusters[c * per + 1 + i] == 0) sun = true; if (clusters[c * per + 1 + i] == 1) lamp = true; } if (sun) ++with_sun; if (lamp) ++with_lamp; }
    JAGE_CHECK(total == 16 * 9 * 24 && with_sun == total && with_lamp > 0 && with_lamp < total / 2);
    // instancing: two cubes with the same material and LOD share one bucket
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    for (int i = 0; i < 2; ++i) { const jage::ecs::Entity e = world.create(types); world.get<jage::scene::Transform>(e)->position = {static_cast<float>(i) * 0.1f - 1, 1.5f, 1}; rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e); mr->mesh.id = 5000; mr->material.id = 5001; renderer.bind_mesh(5000, ts.mesh_cube); renderer.bind_material(5001, ts.materials[0]); }
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    bool shared = false;
    for (const rn::Bucket& bk : renderer.buckets()) if (bk.mesh == ts.mesh_cube && bk.material == ts.materials[0] && bk.instance_count >= 3) shared = true;
    JAGE_CHECK(shared && renderer.stats().visible == 14);
    // MSAA off and non-indirect draws produce the same bucket set
    settings.msaa = 1; settings.indirect = false;
    JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error) && renderer.stats().draws == renderer.buckets().size());
}

JAGE_TEST(batching, opaque_buckets_keep_materials_together_across_meshes) {
    std::vector<rn::Bucket> buckets(4);
    buckets[0].mesh = 1; buckets[0].material = 1;
    buckets[1].mesh = 2; buckets[1].material = 1;
    buckets[2].mesh = 1; buckets[2].material = 2;
    buckets[3].mesh = 2; buckets[3].material = 2;
    std::sort(buckets.begin(), buckets.end(), &rn::bucket_draws_before);
    JAGE_CHECK(buckets[0].material == 1 && buckets[1].material == 1);
    JAGE_CHECK(buckets[2].material == 2 && buckets[3].material == 2);
    std::sort(buckets.begin(), buckets.end(), &rn::bucket_draws_before_slots);
    JAGE_CHECK(buckets[0].material == 1 && buckets[1].material == 1);
    JAGE_CHECK(buckets[2].material == 2 && buckets[3].material == 2);
}

// Three spheres behind the camera, each with a program or a winding of its own, and one before it.
struct BehindTheCamera {
    static constexpr std::array<const char*, 3> kShaders{"Lit", "SimpleLit", "Unlit"};
    static constexpr std::uint64_t kMesh = 0x9e40, kFront = 0x9e41, kBehind = 0x9e50;
    jage::ecs::World world;
    jage::ecs::Entity cam;
    rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> px;
    std::string error;

    explicit BehindTheCamera(rn::Renderer& renderer) {
        renderer.bind_mesh(kMesh, renderer.meshes().add_primitive("test/behind", rn::make_sphere(0.4f, 24, 16)));
        sphere(renderer, kFront, "Unlit", {0, 0, -4});
        const auto sun = world.create<jage::scene::Transform, rn::Light>();
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-20.0f, 150.0f, 0.0f);
        world.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
        cam = world.create<jage::scene::Transform, rn::Camera>();
        world.get<rn::Camera>(cam)->fov = 45.0f;
        settings.width = 128; settings.height = 96; settings.msaa = 1; settings.post = false; settings.shadows = false;
    }
    void sphere(rn::Renderer& renderer, std::uint64_t id, const char* shader, const jage::schema::Vec3& at, bool seen_through = false, bool mirrored = false) {
        rn::MaterialAsset m;
        m.name = "behind-" + std::to_string(id);
        m.shader = shader;
        if (seen_through) m.surface.surface = rn::SurfaceType::Transparent;
        std::vector<std::string> issues;
        renderer.bind_material(id, rn::add_material_asset(renderer.materials(), renderer.textures(), m.name, m, {}, issues));
        JAGE_CHECK(issues.empty());
        const auto e = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<jage::scene::Transform>(e)->position = at;
        if (mirrored) world.get<jage::scene::Transform>(e)->scale = {-1, 1, 1};
        world.get<rn::MeshRenderer>(e)->mesh.id = kMesh;
        world.get<rn::MeshRenderer>(e)->material.id = id;
    }
    void sphere_behind(rn::Renderer& renderer, std::uint32_t i) {
        sphere(renderer, kBehind + i, kShaders[i], {static_cast<float>(i) - 1.0f, 0, 4}, i == 1, i == 2);
    }
    bool draw(rn::Renderer& renderer) {
        world.advance_tick();
        return renderer.render_to_image(world, settings, px, error);
    }
    // until three frames in a row drew with the settings asked for and found nothing to make
    void settle(rn::Renderer& renderer) {
        int still = 0;
        for (const jage::test::HangDeadline limit(120.0); limit.open() && still < 3;) {
            JAGE_CHECK(draw(renderer));
            const bool made = renderer.off_frame_work().unfinished == 0 && renderer.world_programs().unfinished == 0;
            still = made && !renderer.stats().held_settings ? still + 1 : 0;
        }
        JAGE_CHECK(still == 3);
    }
    void turn(float degrees = 180.0f) { world.get<jage::scene::Transform>(cam)->rotation = rn::quat_from_euler_degrees(0.0f, degrees, 0.0f); }
};

// Bug: what stood behind the camera when play began had no program until the turn that showed it.
JAGE_TEST(batching, what_the_world_holds_out_of_view_shows_in_the_first_frame_after_a_turn) {
    std::string error;
    if (!jage::jobs::started()) jage::jobs::start();
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) for (const bool ahead : {false, true}) {
        std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
        if (!jage::test::require_graphics_device(dev, "renderer")) return;
        if (stage == rn::CullStage::Gpu && !rn::gpu_cull_capable(dev->capabilities())) continue;
        rn::Renderer renderer(*dev);
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        BehindTheCamera scene(renderer);
        scene.settings.cull_stage = stage;
        scene.settings.lod_cross_fade = stage == rn::CullStage::Cpu;  // the GPU's stage asks for the fading form of all in view
        scene.sphere_behind(renderer, 0);
        scene.sphere_behind(renderer, 1);
        renderer.set_world_programs_ahead(ahead);
        renderer.set_threaded_pipelines(true, 0, 0);
        renderer.start_is_over();
        scene.settle(renderer);
        const std::uint64_t named = renderer.world_programs().asked;
        scene.sphere_behind(renderer, 2);  // comes with a scene or a chunk loaded later
        scene.settle(renderer);
        const std::uint64_t later = renderer.world_programs().asked, counted = renderer.threaded_jobs_asked();
        std::array<rn::MaterialPrograms, 3> before{}, after{};
        for (std::uint32_t i = 0; i < 3; ++i) before[i] = renderer.material_programs(BehindTheCamera::kBehind + i);
        scene.turn();
        JAGE_CHECK(scene.draw(renderer));
        for (std::uint32_t i = 0; i < 3; ++i) after[i] = renderer.material_programs(BehindTheCamera::kBehind + i);
        const std::uint64_t asked = renderer.threaded_jobs_asked() - counted;
        std::printf("    %s, %s: %llu draws named, %llu with the later one; the turn asked for %llu jobs\n", stage == rn::CullStage::Gpu ? "gpu" : "cpu", ahead ? "with what the world holds" : "with what is in view alone",
                    static_cast<unsigned long long>(named), static_cast<unsigned long long>(later), static_cast<unsigned long long>(asked));
        JAGE_CHECK(std::ranges::all_of(before, [](rn::MaterialPrograms p) { return p == rn::MaterialPrograms::NotDrawn; }));
        JAGE_CHECK(std::ranges::all_of(after, [&](rn::MaterialPrograms p) { return p == (ahead ? rn::MaterialPrograms::Made : rn::MaterialPrograms::Making); }));
        JAGE_CHECK((asked == 0) == ahead && (named != 0) == ahead && (later > named) == ahead);
        if (ahead) {
            // a tier with other forms: they are made out of view as well, once the frames draw with it
            scene.turn(0.0f);
            scene.settings.sh_evaluation = rn::ShEvaluation::PerVertex;
            scene.settle(renderer);
            const std::uint64_t at_tier = renderer.threaded_jobs_asked();
            scene.turn();
            JAGE_CHECK(scene.draw(renderer) && renderer.threaded_jobs_asked() == at_tier);
        }
        renderer.set_threaded_pipelines(false);
    }
    jage::jobs::stop();
}

// Bug: a frame with traced reflections draws what is seen through into the colour alone. Out of view it was made with the motion beside it, for no frame.
JAGE_TEST(batching, what_is_seen_through_is_made_out_of_view_for_the_targets_it_is_drawn_into) {
    std::string error;
    if (!jage::jobs::started()) jage::jobs::start();
    {
        std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
        if (!jage::test::require_graphics_device(dev, "renderer")) return;
        rn::Renderer renderer(*dev);
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        BehindTheCamera scene(renderer);
        scene.settings.reflections = rn::ReflectionsTier::Full;
        scene.settings.reflections_transparent = false;
        scene.settings.forward_targets = rn::ForwardTargets::Motion;
        scene.sphere_behind(renderer, 1);
        renderer.set_world_programs_ahead(true);
        renderer.set_threaded_pipelines(true, 0, 0);
        renderer.start_is_over();
        scene.settle(renderer);
        const bool traced = renderer.stats().reflections.tier != rn::ReflectionsTier::Off, split = renderer.stats().forward_split;
        scene.turn();
        JAGE_CHECK(scene.draw(renderer));
        std::printf("    reflections: %s; the pass split %d before the turn, %d after it\n", std::string(renderer.stats().reflections.reason).c_str(), split ? 1 : 0, renderer.stats().forward_split ? 1 : 0);
        JAGE_CHECK(renderer.material_programs(BehindTheCamera::kBehind + 1) == rn::MaterialPrograms::Made);
        JAGE_CHECK(!traced || (!split && renderer.stats().forward_split));
        renderer.set_threaded_pipelines(false);
    }
    jage::jobs::stop();
}

// What is drawn comes first: the world's programs wait while a lane holds a job, no count holds them, and one that comes into view goes to the lanes.
JAGE_TEST(batching, what_comes_into_view_leaves_the_queue_of_what_the_world_holds) {
    std::string error;
    if (!jage::jobs::started()) jage::jobs::start();
    std::array<std::uint64_t, 2> held{};
    for (const bool ahead : {false, true}) {
        std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
        if (!jage::test::require_graphics_device(dev, "renderer")) return;
        rn::Renderer renderer(*dev);
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        BehindTheCamera scene(renderer);
        scene.sphere_behind(renderer, 0);
        renderer.set_world_programs_ahead(ahead);
        renderer.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
        renderer.start_is_over();
        for (int f = 0; f < 4; ++f) JAGE_CHECK(scene.draw(renderer));
        held[ahead ? 1 : 0] = renderer.threaded_jobs_asked();
        const jage::rhi::LazyWork world = renderer.world_programs();
        JAGE_CHECK(renderer.threaded_jobs_unfinished() != 0 && (world.unfinished != 0) == ahead && world.unfinished == world.asked);
        scene.turn();
        JAGE_CHECK(scene.draw(renderer));
        const std::uint64_t seen = renderer.threaded_jobs_asked() - held[ahead ? 1 : 0];
        JAGE_CHECK(seen != 0 && renderer.material_programs(BehindTheCamera::kBehind) == rn::MaterialPrograms::Making);
        int frames = 0;
        for (; frames < 200 && renderer.material_programs(BehindTheCamera::kBehind) != rn::MaterialPrograms::Made; ++frames) {
            (void)renderer.step_threaded_pipelines();
            JAGE_CHECK(scene.draw(renderer));
        }
        std::printf("    %s: %llu jobs counted before the turn, %llu with it, the sphere shows after %d frames\n", ahead ? "with what the world holds" : "with what is in view alone",
                    static_cast<unsigned long long>(held[ahead ? 1 : 0]), static_cast<unsigned long long>(seen), frames);
        JAGE_CHECK(renderer.material_programs(BehindTheCamera::kBehind) == rn::MaterialPrograms::Made);
        renderer.set_threaded_pipelines(false);
    }
    JAGE_CHECK(held[0] == held[1]);
    jage::jobs::stop();
}

// Bug: a view that opened made its programs in the order of their names, every stage before the first pipeline, so nothing showed until the end;
// and a surface that is seen through, the sea of a coast, came after every opaque however large it stood in the view.
JAGE_TEST(batching, what_stands_largest_in_the_view_is_made_first) {
    std::string error;
    if (!jage::jobs::started()) jage::jobs::start();
    constexpr std::array<const char*, 3> kShaders{"Lit", "SimpleLit", "Unlit"};
    enum class Way : std::uint8_t { NearFirst, FarFirst, NearSeenThrough };
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) for (const Way way : {Way::NearFirst, Way::FarFirst, Way::NearSeenThrough}) {
        const bool turned = way == Way::FarFirst;
        std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
        if (!jage::test::require_graphics_device(dev, "renderer")) return;
        if (stage == rn::CullStage::Gpu && !rn::gpu_cull_capable(dev->capabilities())) continue;
        rn::Renderer renderer(*dev);
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        renderer.bind_mesh(0x9e01, renderer.meshes().add_primitive("test/seen-first", rn::make_sphere(0.4f, 24, 16)));
        jage::ecs::World world;
        std::array<float, 3> away{};
        for (std::uint32_t i = 0; i < 3; ++i) {
            rn::MaterialAsset m;
            m.name = std::string("seen-first-") + kShaders[i];
            m.shader = kShaders[i];
            m.surface.base_color = {0.9f, 0.4f, 0.1f, 1.0f};
            if (way == Way::NearSeenThrough && i == 0) m.surface.surface = rn::SurfaceType::Transparent;
            std::vector<std::string> issues;
            renderer.bind_material(0x9e10 + i, rn::add_material_asset(renderer.materials(), renderer.textures(), m.name, m, {}, issues));
            JAGE_CHECK(issues.empty());
            away[i] = turned ? std::array{8.0f, 4.0f, 2.0f}[i] : std::array{2.0f, 4.0f, 8.0f}[i];
            const auto e = world.create<jage::scene::Transform, rn::MeshRenderer>();
            world.get<jage::scene::Transform>(e)->position = {(static_cast<float>(i) - 1.0f) * 0.3f * away[i], 0.0f, -away[i]};
            world.get<rn::MeshRenderer>(e)->mesh.id = 0x9e01;
            world.get<rn::MeshRenderer>(e)->material.id = 0x9e10 + i;
        }
        const auto sun = world.create<jage::scene::Transform, rn::Light>();
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-20.0f, 30.0f, 0.0f);
        world.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*world.get<rn::Light>(sun), 0.8f);
        const auto cam = world.create<jage::scene::Transform, rn::Camera>();
        world.get<rn::Camera>(cam)->fov = 45.0f;
        world.advance_tick();
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 128; s.height = 96; s.msaa = 1; s.post = false;
        s.cull_stage = stage;
        renderer.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
        std::vector<std::vector<std::uint8_t>> frames;
        std::vector<std::array<rn::MaterialPrograms, 3>> said;
        std::vector<std::uint64_t> left;
        for (bool more = true; more && frames.size() < 200; more = renderer.step_threaded_pipelines()) {
            JAGE_CHECK(renderer.render_to_image(world, s, frames.emplace_back(), error));
            said.push_back({renderer.material_programs(0x9e10), renderer.material_programs(0x9e11), renderer.material_programs(0x9e12)});
            left.push_back(renderer.programs_in_making());
        }
        // the frame from which a sphere's middle has its orange: the sky and the clear colour never have
        const auto shown = [&](std::uint32_t i) {
            const std::size_t x = 64 + static_cast<std::size_t>(static_cast<std::ptrdiff_t>(i) * 35 - 35), at = (std::size_t{48} * 128 + x) * 4;
            const auto orange = [&](const std::vector<std::uint8_t>& px) { return px.size() >= at + 4 && int{px[at]} > int{px[at + 2]} + 40; };
            JAGE_CHECK(!orange(frames.front()) && orange(frames.back()));
            // a game that asks for the material hears of it from the frame that shows it (manual 15, "Asking for a material's programs")
            std::size_t wrong = 0;
            for (std::size_t f = 0; f < frames.size(); ++f) wrong += said[f][i] != (orange(frames[f]) ? rn::MaterialPrograms::Made : rn::MaterialPrograms::Making) ? 1u : 0u;
            JAGE_CHECK(wrong == 0);
            return std::ranges::find_if(frames, orange) - frames.begin();
        };
        const std::array<std::ptrdiff_t, 3> at{shown(turned ? 2 : 0), shown(1), shown(turned ? 0 : 2)};
        std::printf("    %s, %s: %zu frames, the near sphere from frame %td, the middle one from %td, the far one from %td\n", stage == rn::CullStage::Gpu ? "gpu" : "cpu",
                    turned ? "far to near" : way == Way::NearFirst ? "near to far" : "near to far, the near one seen through", frames.size(), at[0], at[1], at[2]);
        JAGE_CHECK(at[0] < at[1] && at[1] < at[2]);
        JAGE_CHECK(left.front() > left.back() && renderer.material_programs(0x9eff) == rn::MaterialPrograms::NotDrawn);
        renderer.set_threaded_pipelines(false);
    }
    jage::jobs::stop();
}

// The renderer's start makes its shader stages and no pipeline; the first frame makes the pipelines it draws with (manual 15, "Pipelines at first use").
JAGE_TEST(scene, the_renderer_start_makes_no_pipeline_and_a_frame_makes_what_it_draws) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer renderer(*sh.device);
    std::string error;
    const std::uint64_t before = jage::rhi::compile_stats().pipelines;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    const std::uint64_t at_start = jage::rhi::compile_stats().pipelines - before;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(renderer.render_to_image(world, rn::test_scene_settings(jage::shaders::default_profile()), pixels, error));
    const std::uint64_t drawn = jage::rhi::compile_stats().pipelines - before - at_start;
    std::printf("    pipelines made by the renderer's start: %llu, by its first frame: %llu\n", static_cast<unsigned long long>(at_start), static_cast<unsigned long long>(drawn));
    JAGE_CHECK(at_start == 0 && drawn > 0);
}

// The depth-normals prepass writes the scene's depth at one sample and the forward passes test against it (manual 15, "Depth"): the
// picture of the prepass's own buffer, byte for byte; four samples and prepass_depth false keep the buffers apart.
JAGE_TEST(scene, the_prepass_fills_the_scene_depth_at_one_sample_and_the_picture_stays) {
    std::string error;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.msaa = 1;
    settings.depth_normals_prepass = true;
    std::vector<std::uint8_t> filled, own, four;
    const bool fills = rn::prepass_depth_proven(dev->capabilities().backend);
    if (!fills) std::printf("    the prepass keeps its own depth on this backend: the two frames are one form\n");
    JAGE_CHECK(renderer.render_to_image(world, settings, filled, error) && renderer.stats().depth_normals && renderer.stats().prepass_fills_depth == fills);
    settings.prepass_depth = false;
    JAGE_CHECK(renderer.render_to_image(world, settings, own, error) && renderer.stats().depth_normals && !renderer.stats().prepass_fills_depth);
    std::size_t differing = 0;
    for (std::size_t i = 0; i < filled.size() && i < own.size(); ++i) differing += filled[i] != own[i] ? 1u : 0u;
    std::printf("    %u draws in the prepass, %zu of %zu bytes differ between the scene's depth and the prepass's own\n", renderer.stats().depth_normals_draws, differing, filled.size());
    JAGE_CHECK(!filled.empty() && filled.size() == own.size() && differing == 0 && renderer.stats().depth_normals_draws > 0);
    settings.prepass_depth = true;
    settings.msaa = 4;
    if (jage::rhi::supported_samples(dev->capabilities(), 4) == 4) JAGE_CHECK(renderer.render_to_image(world, settings, four, error) && renderer.stats().depth_normals && !renderer.stats().prepass_fills_depth);
}

// Cutouts shade against a depth written before them (manual 15, "Cutouts shaded once"): the prepass's at one sample, a coverage draw's at
// four. The picture is the one of draw order; a refused coverage pipeline draws in draw order.
JAGE_TEST(scene, cutouts_shade_once_against_a_depth_written_before_them) {
    std::string error;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const bool proven = rn::prepass_depth_proven(dev->capabilities().backend) && dev->capabilities().binding != jage::rhi::BindingModel::TextureSlots;
    const bool four = jage::rhi::supported_samples(dev->capabilities(), 4) == 4;
    if (!proven) std::printf("    cutouts shade in draw order on this backend: the frames are one form\n");
    for (const bool refuse : {false, true}) {
        rn::Renderer renderer(*dev);
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        if (refuse) renderer.refuse_pipelines("coverage");
        jage::ecs::World world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
        rn::RenderSettings settings = rn::test_scene_settings();
        settings.depth_normals_prepass = true;
        for (const std::uint32_t samples : {1u, 4u}) {
            if (samples == 4 && !four) continue;
            settings.msaa = samples;
            std::vector<std::uint8_t> once, ordered;
            settings.depth_equal = true;
            JAGE_CHECK(renderer.render_to_image(world, settings, once, error));
            const std::uint32_t equal = renderer.stats().depth_equal_draws, coverage = renderer.stats().coverage_draws;
            settings.depth_equal = false;
            JAGE_CHECK(renderer.render_to_image(world, settings, ordered, error) && renderer.stats().depth_equal_draws == 0 && renderer.stats().coverage_draws == 0);
            std::size_t differing = 0;
            for (std::size_t i = 0; i < once.size() && i < ordered.size(); ++i) differing += once[i] != ordered[i] ? 1u : 0u;
            std::printf("    %u samples%s: %u cutout draws shaded against a written depth, %u of a coverage draw, %zu of %zu bytes differ from draw order\n", samples, refuse ? ", coverage refused" : "", equal, coverage, differing, once.size());
            const bool path = proven && !(refuse && samples == 4);
            JAGE_CHECK((equal > 0) == path && coverage == (samples == 4 ? equal : 0u));
            JAGE_CHECK(!once.empty() && once.size() == ordered.size() && differing == 0);
        }
    }
}

// A bucket whose forward pipeline is not made stays out of a prepass that fills the scene's depth: its depth without its colour would be a hole
// in the clear colour. The frame is the one of the prepass's own buffer, byte for byte, with what lies behind the missing surfaces.
JAGE_TEST(scene, a_bucket_without_its_forward_pipeline_leaves_no_hole_in_the_filled_depth) {
    std::string error;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    renderer.refuse_pipelines("material Lit");
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.msaa = 1;
    settings.depth_normals_prepass = true;
    std::vector<std::uint8_t> filled, own;
    // the frame of a refusal still draws its casters' shadows; both compared frames come after it
    JAGE_CHECK(renderer.render_to_image(world, settings, filled, error));
    JAGE_CHECK(renderer.render_to_image(world, settings, filled, error) && renderer.stats().prepass_fills_depth == rn::prepass_depth_proven(dev->capabilities().backend));
    settings.prepass_depth = false;
    JAGE_CHECK(renderer.render_to_image(world, settings, own, error) && !renderer.stats().prepass_fills_depth);
    std::size_t differing = 0;
    for (std::size_t i = 0; i < filled.size() && i < own.size(); ++i) differing += filled[i] != own[i] ? 1u : 0u;
    std::printf("    %zu forward pipelines refused, %zu of %zu bytes differ between the scene's depth and the prepass's own\n", renderer.failed_pipelines().size(), differing, filled.size());
    JAGE_CHECK(!renderer.failed_pipelines().empty() && !filled.empty() && filled.size() == own.size() && differing == 0);
}

JAGE_TEST(scene, the_test_scene_matches_the_reference_image) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    jage::rhi::Device* dev = sh.device.get();
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    // the active platform profile's settings and reference: desktop here, low where the runner sets that profile
    const std::string profile = jage::shaders::default_profile();
    const rn::RenderSettings settings = rn::test_scene_settings(profile);
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    // the image is not empty: the clear colour does not cover the middle row
    std::size_t lit = 0;
    for (std::size_t i = 0; i < pixels.size(); i += 4) if (pixels[i] > 40 || pixels[i + 1] > 40 || pixels[i + 2] > 45) ++lit;
    JAGE_CHECK(lit > pixels.size() / 4 / 10);
    if (profile.empty() && !jage::shaders::target_info(jage::rhi::shader_target(*dev)).spirv_to_glsl_es) {
        // the desktop draws Lit through its specialised variants with the full lighting; the GL device compiles in the slots profile's low forms
        std::set<std::uint32_t> variants;
        for (const rn::Bucket& b : renderer.buckets()) if (b.program == 0) { JAGE_CHECK((b.variant & (rn::kLitSpecialised | rn::kLitReduced)) == rn::kLitSpecialised); variants.insert(b.variant); }
        std::printf("    %zu Lit variants in the test scene\n", variants.size());
        JAGE_CHECK(variants.size() == 6);
    }
    const std::string ref_file = scene_ref(profile.empty() ? "test-scene" : "test-scene-" + profile, dev->capabilities().backend);
    std::vector<std::uint8_t> ref;
    auto report = [&](const char* what, const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) { std::size_t shown = 0; for (std::size_t i = 0; i + 3 < a.size() && shown < 6; i += 4) if (a[i] != b[i] || a[i + 1] != b[i + 1] || a[i + 2] != b[i + 2]) { std::printf("    %s pixel %zu,%zu: %u %u %u vs %u %u %u\n", what, (i / 4) % settings.width, (i / 4) / settings.width, a[i], a[i + 1], a[i + 2], b[i], b[i + 1], b[i + 2]); ++shown; } };
    if (jage::test::load_reference(ref_file, pixels, ref, rn::owns_reference(dev->capabilities().backend))) { const std::size_t diff = jage::rhi::compare_reference(pixels, ref, 4); if (diff != 0) { std::printf("    %zu bytes differ\n", diff); report("ref", pixels, ref); jage::test::keep_actual(ref_file, pixels); } JAGE_CHECK(diff == 0); }
    // the same frame twice is byte-identical (deterministic frame)
    std::vector<std::uint8_t> again;
    JAGE_CHECK(renderer.render_to_image(world, settings, again, error));
    if (again != pixels) report("frame 2", again, pixels);
    JAGE_CHECK(again == pixels);
}

// OpenGL ES makes every pipeline the test scene's frame asks for, the sky's two among them, the sky's pass writes the frame's top rows,
// and the sky rows and the lit frame are the shared low reference's within the tolerances below.
JAGE_TEST(scene, gl_makes_every_pipeline_the_test_scene_asks_for_and_draws_its_sky) {
    struct Errors {
        std::mutex lock;
        std::string text;
        Errors() { jage::core::set_diagnostic_listener(&listen, this, nullptr); }
        ~Errors() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
        static void listen(const jage::core::Diagnostic& d, void* user, void*) {
            if (d.severity < jage::core::Severity::Error || d.message.find("pipeline") == std::string_view::npos) return;
            Errors& e = *static_cast<Errors*>(user);
            const std::scoped_lock hold(e.lock);
            e.text.append("    ").append(d.subsystem).append(": ").append(d.message).append("\n");
        }
    };
    for (const jage::rhi::DeviceClass cls : {jage::rhi::DeviceClass::Gl31, jage::rhi::DeviceClass::Gl30}) {
        const char* name = cls == jage::rhi::DeviceClass::Gl31 ? "gl31" : "gl30";
        std::unique_ptr<jage::rhi::Device> dev = jage::test::create_gles_device(cls, "the test scene's pipelines and its sky");
        if (dev == nullptr) return;
        if (!jage::jobs::started()) jage::jobs::start();
        Errors errors;
        rn::Renderer renderer(*dev);
        std::string error;
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        jage::ecs::World world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
        const rn::RenderSettings settings = rn::test_scene_settings();
        jage::rhi::note_objects(true);
        (void)jage::rhi::take_noted_objects();
        std::vector<std::uint8_t> pixels;
        JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error) && error.empty());
        std::size_t made = 0, sky = 0, sky_map = 0;
        for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) {
            if (o.kind != "pipeline" && o.kind != "compute pipeline") continue;
            ++made;
            if (o.name == "renderer-skybox") ++sky;
            if (o.name == "fullscreen-fsSkyMap") ++sky_map;
        }
        jage::rhi::note_objects(false);
        std::string refused;
        {
            const std::scoped_lock hold(errors.lock);
            refused = errors.text;
        }
        std::printf("    %s: the frame asked for %zu pipelines, renderer-skybox %zu, fullscreen-fsSkyMap %zu, sky map baked %d\n%s", name, made, sky, sky_map,
                    renderer.stats().sky_map_baked ? 1 : 0, refused.c_str());
        JAGE_CHECK(refused.empty());
        JAGE_CHECK(sky == 1 && sky_map == 1 && renderer.stats().sky_map_baked);
        JAGE_CHECK(sky_rows_lit(pixels, settings.width, 8));
        // the sky's table reaches the map's bake and the environment's raster: sky and light as Metal's low frame has them
        std::vector<std::uint8_t> low;
        JAGE_CHECK(jage::test::read_reference(scene_ref("test-scene-low", jage::rhi::Backend::Metal), low) && low.size() == pixels.size());
        if (low.size() != pixels.size()) return;
        unsigned sky_max = 0;
        for (std::size_t i = 0; i < std::size_t{settings.width} * 8 * 4; ++i)
            if (i % 4 != 3) sky_max = std::max(sky_max, static_cast<unsigned>(std::abs(static_cast<int>(pixels[i]) - static_cast<int>(low[i]))));
        const ImageDifference lit = image_difference(pixels, low);
        std::printf("    %s against Metal's test-scene-low: the top 8 rows differ by at most %u (first pixel %u %u %u, Metal %u %u %u); the frame max %u, mean %.3f, %.2f%% of the pixels over 4\n", name, sky_max,
                    pixels[0], pixels[1], pixels[2], low[0], low[1], low[2], lit.max, lit.mean, lit.share_over_4 * 100.0);
        JAGE_CHECK(sky_max <= 2);
        JAGE_CHECK(lit.mean < 0.5 && lit.share_over_4 < 0.02);
        // the same camera clearing to its colour draws no sky: the sky's pass wrote every pixel of the top rows
        world.get<rn::Camera>(ts.camera)->clear_flags = rn::CameraClearFlags::SolidColor;
        world.advance_tick();
        std::vector<std::uint8_t> cleared;
        JAGE_CHECK(renderer.render_to_image(world, settings, cleared, error) && error.empty() && cleared.size() == pixels.size());
        const std::size_t sky_pixels = std::size_t{settings.width} * 8;
        std::size_t drawn = 0;
        for (std::size_t i = 0; i < sky_pixels && i * 4 + 3 < pixels.size() && cleared.size() == pixels.size(); ++i)
            if (std::memcmp(&pixels[i * 4], &cleared[i * 4], 3) != 0) ++drawn;
        if (pixels.size() >= 4 && cleared.size() >= 4)
            std::printf("    %s: the sky's pass wrote %zu of the %zu pixels of the top 8 rows (first pixel %u %u %u, cleared %u %u %u)\n", name, drawn, sky_pixels, pixels[0], pixels[1], pixels[2],
                        cleared[0], cleared[1], cleared[2]);
        JAGE_CHECK(drawn == sky_pixels);
    }
}

// OpenGL ES reads the fog's sky-view table in the lit draws: under a medium thick enough to hide the scene, the floor takes the
// table's green, not the equal channels of a table that reads white.
JAGE_TEST(scene, gl_fogs_the_lit_draws_with_the_sky_view_table) {
    for (const jage::rhi::DeviceClass cls : {jage::rhi::DeviceClass::Gl31, jage::rhi::DeviceClass::Gl30}) {
        const char* name = cls == jage::rhi::DeviceClass::Gl31 ? "gl31" : "gl30";
        std::unique_ptr<jage::rhi::Device> dev = jage::test::create_gles_device(cls, "the fog's sky-view table");
        if (dev == nullptr) return;
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        jage::ecs::World world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
        const std::uint64_t table = renderer.create_texture("test/fog-sky-view", 4, 4, rn::TextureFormat::RGBA8, true, false);
        rn::RuntimeTexture* pixels = renderer.runtime_texture(table);
        JAGE_CHECK(pixels != nullptr);
        if (pixels == nullptr) return;
        const std::vector<jage::schema::Color> green(16, jage::schema::Color{0, 0.25f, 0, 1});
        JAGE_CHECK(pixels->set_pixels(green) && renderer.apply_texture(table));
        rn::FrameOverride fog;
        fog.active = true;
        fog.fog = true;
        fog.fog_medium = true;
        fog.fog_air[3] = 1.0f;
        fog.fog_sky_view = table;
        renderer.set_frame_override(fog);
        const rn::RenderSettings settings = rn::test_scene_settings();
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && error.empty());
        if (img.size() < std::size_t{settings.width} * settings.height * 4) return;
        // the bottom row's middle pixel: floor behind metres of the medium
        const std::uint8_t* px = &img[(std::size_t{settings.width} * (settings.height - 1) + settings.width / 2) * 4];
        std::printf("    %s: the floor through the medium %u %u %u\n", name, px[0], px[1], px[2]);
        JAGE_CHECK(px[1] > px[0] + 32 && px[1] > px[2] + 32);
    }
}

// OpenGL ES draws a frame as a function of the scene: on each class the test scene and its graded evening frame have the same bytes drawn
// again, by a second renderer of the device and by a second device.
JAGE_TEST(scene, gl_draws_the_test_scene_and_its_evening_frame_with_the_same_bytes_every_time) {
    for (const jage::rhi::DeviceClass cls : {jage::rhi::DeviceClass::Gl31, jage::rhi::DeviceClass::Gl30}) {
        const char* name = cls == jage::rhi::DeviceClass::Gl31 ? "gl31" : "gl30";
        const rn::RenderSettings settings = rn::test_scene_settings();
        std::vector<std::uint8_t> plain, graded;
        auto same = [&](const std::vector<std::uint8_t>& frame, std::vector<std::uint8_t>& first, const char* scene, int device, int renderer, int draw) {
            if (first.empty()) first = frame;
            if (frame == first) return;
            std::size_t pixel = 0;
            while (pixel * 4 + 3 < frame.size() && pixel * 4 + 3 < first.size() && std::memcmp(&frame[pixel * 4], &first[pixel * 4], 4) == 0) ++pixel;
            std::printf("    %s %s: device %d renderer %d draw %d differs from the first frame in %zu bytes, first at pixel %zu,%zu\n", name, scene, device, renderer, draw,
                        jage::rhi::compare_reference(frame, first, 0), pixel % settings.width, pixel / settings.width);
            JAGE_CHECK(frame == first);
        };
        for (int device = 0; device < 2; ++device) {
            std::unique_ptr<jage::rhi::Device> dev = jage::test::create_gles_device(cls, "the same bytes for the same scene");
            if (dev == nullptr) return;
            if (!jage::jobs::started()) jage::jobs::start();
            for (int pass = 0; pass < 2 - device; ++pass) {
                rn::Renderer renderer(*dev);
                std::string error;
                const bool inited = init_renderer(renderer, error);
                JAGE_CHECK(inited);
                if (!inited) return;
                jage::ecs::World world;
                rn::TestScene ts;
                JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
                std::vector<std::uint8_t> frame;
                for (int draw = 0; draw < 3; ++draw) {
                    JAGE_CHECK(renderer.render_to_image(world, settings, frame, error) && error.empty() && !frame.empty());
                    same(frame, plain, "test scene", device, pass, draw);
                }
                JAGE_CHECK(sky_rows_lit(frame, settings.width, 8));
                JAGE_CHECK(rn::add_global_volume(renderer, world, std::string(JAGE_RENDERER_FIXTURES) + "/evening.volume.json", error));
                for (int draw = 0; draw < 2; ++draw) {
                    JAGE_CHECK(renderer.render_to_image(world, settings, frame, error) && error.empty() && !frame.empty());
                    same(frame, graded, "evening frame", device, pass, draw);
                }
            }
        }
        JAGE_CHECK(plain != graded);
        std::printf("    %s: 9 draws of the test scene %016llx and 6 of its evening frame %016llx, each the same bytes on 2 devices and 3 renderers\n", name,
                    static_cast<unsigned long long>(jage::core::xxh64(plain.data(), plain.size())), static_cast<unsigned long long>(jage::core::xxh64(graded.data(), graded.size())));
    }
}

// The indexed GLSL ES form draws what the ladder form draws: the test scene and its evening frame on gl32 and gl31 have the same bytes.
JAGE_TEST(scene, gl32_draws_the_test_scene_and_its_evening_frame_with_the_bytes_of_gl31) {
    const rn::RenderSettings settings = rn::test_scene_settings();
    const jage::rhi::DeviceClass classes[] = {jage::rhi::DeviceClass::Gl32, jage::rhi::DeviceClass::Gl31};
    std::vector<std::uint8_t> plain[2], graded[2];
    for (int i = 0; i < 2; ++i) {
        std::unique_ptr<jage::rhi::Device> dev = jage::test::create_gles_device(classes[i], "the test scene on gl32 against gl31");
        if (dev == nullptr) return;
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        jage::ecs::World world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
        JAGE_CHECK(renderer.render_to_image(world, settings, plain[i], error) && error.empty() && !plain[i].empty());
        JAGE_CHECK(rn::add_global_volume(renderer, world, std::string(JAGE_RENDERER_FIXTURES) + "/evening.volume.json", error));
        JAGE_CHECK(renderer.render_to_image(world, settings, graded[i], error) && error.empty() && !graded[i].empty());
    }
    const auto same = [&](const std::vector<std::uint8_t>& indexed, const std::vector<std::uint8_t>& ladder, const char* scene) {
        if (indexed == ladder) return;
        std::size_t pixel = 0;
        while (pixel * 4 + 3 < indexed.size() && pixel * 4 + 3 < ladder.size() && std::memcmp(&indexed[pixel * 4], &ladder[pixel * 4], 4) == 0) ++pixel;
        std::printf("    %s: gl32 differs from gl31 in %zu bytes, first at pixel %zu,%zu\n", scene, jage::rhi::compare_reference(indexed, ladder, 0), pixel % settings.width, pixel / settings.width);
        JAGE_CHECK(indexed == ladder);
    };
    same(plain[0], plain[1], "test scene");
    same(graded[0], graded[1], "evening frame");
    std::printf("    gl32 and gl31: the test scene %016llx and its evening frame %016llx\n", static_cast<unsigned long long>(jage::core::xxh64(plain[0].data(), plain[0].size())),
                static_cast<unsigned long long>(jage::core::xxh64(graded[0].data(), graded[0].size())));
}

JAGE_TEST(scene, the_test_scene_a_thousand_kilometres_from_the_origin_culls_and_draws_as_its_twin_at_the_origin) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    // 977 grid cells out on x and z, 98 and 977 up: the render origin lands there, the twin stands where the far scene's float positions put it
    const float g = rn::Renderer::kRenderOriginGrid;
    for (const jage::schema::Vec3 far : {jage::schema::Vec3{977 * g, 0, 977 * g}, jage::schema::Vec3{0, 98 * g, 0}, jage::schema::Vec3{0, 977 * g, 0}})
    for (const bool shadows : {false, true}) {
        rn::RenderSettings settings = rn::test_scene_settings();
        settings.shadows = shadows;
        std::vector<jage::schema::Vec3> realised;
        std::vector<std::uint8_t> frames[2];
        rn::RenderStats stats[2];
        for (int k = 0; k < 2; ++k) {
            jage::ecs::World world;
            rn::TestScene ts;
            std::string error;
            JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
            jage::ecs::Query roots(world, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::scene::Transform>()}, {jage::ecs::type_id<jage::ecs::Parent>()}, {}, {}, true});
            world.advance_tick();
            std::size_t i = 0;
            for (jage::ecs::ChunkView& v : roots.chunks())
                for (jage::scene::Transform& t : v.get<jage::scene::Transform>()) {
                    if (k == 0) { t.position.x += far.x; t.position.y += far.y; t.position.z += far.z; realised.push_back(t.position); }
                    else if (i < realised.size()) t.position = {realised[i].x - far.x, realised[i].y - far.y, realised[i].z - far.z};
                    ++i;
                }
            JAGE_CHECK(i == realised.size());
            JAGE_CHECK(renderer.render_to_image(world, settings, frames[k], error));
            stats[k] = renderer.stats();
            const jage::schema::Vec3& o = renderer.render_origin();
            JAGE_CHECK(o.x == (k == 0 ? far.x : 0.0f) && o.y == (k == 0 ? far.y : 0.0f) && o.z == (k == 0 ? far.z : 0.0f));
        }
        std::size_t apart = 0;
        int largest = 0;
        for (std::size_t q = 0; q + 3 < frames[0].size() && frames[0].size() == frames[1].size(); q += 4) {
            int m = 0;
            for (std::size_t c = 0; c < 3; ++c) m = std::max(m, std::abs(static_cast<int>(frames[0][q + c]) - static_cast<int>(frames[1][q + c])));
            largest = std::max(largest, m);
            if (m > 4) ++apart;
        }
        std::printf("    %.0f m out, %.0f m up, shadows %s: visible %u and %u, draws %u and %u, shadow casters %u and %u, %zu of %u pixels apart by more than 4 (largest %d)\n", static_cast<double>(far.x), static_cast<double>(far.y), shadows ? "on" : "off", stats[0].visible, stats[1].visible, stats[0].draws, stats[1].draws, stats[0].shadow_casters, stats[1].shadow_casters, apart, settings.width * settings.height, largest);
        JAGE_CHECK(frames[0].size() == frames[1].size() && stats[0].visible == stats[1].visible && stats[0].visible == 12);
        JAGE_CHECK(stats[0].draws == stats[1].draws && stats[0].shadow_casters == stats[1].shadow_casters);
        // the cascades' texel grid is the world's, so the twin's shadow edges sample it at another phase
        JAGE_CHECK(apart <= (shadows ? settings.width * settings.height / 200u : 0u));
    }
}

namespace {
// Every Metal entry of `from` as jage build ships it, its text compiled by the build's own Metal library step, written into `to`; the count, 0 on a failure.
std::size_t metal_library_entries(const std::string& from, const std::string& to, std::string& error) {
    jage::build::MetalToolchain toolchain;
    if (!jage::build::find_metal_toolchain("/usr/bin/xcrun", "15.0", toolchain, error)) return 0;
    std::vector<jage::platform::FileInfo> files;
    if (!jage::platform::list_directory(from, files)) { error = "cannot list " + from; return 0; }
    const std::string saved = jage::shaders::cache_directory();
    jage::shaders::set_cache_directory(from);
    std::vector<std::string> names;
    std::vector<jage::shaders::CompileResult> entries;
    for (const jage::platform::FileInfo& f : files) {
        if (f.name.size() != 20 || !f.name.ends_with(".bin")) continue;
        std::uint64_t key = 0;
        if (std::from_chars(f.name.data(), f.name.data() + 16, key, 16).ec != std::errc{}) continue;
        jage::shaders::CompileResult r;
        if (!jage::shaders::read_entry(key, r) || r.code.empty() || std::string(r.code.begin(), r.code.end()).find("metal_stdlib") == std::string::npos) continue;
        names.push_back(f.name);
        entries.push_back(std::move(r));
    }
    jage::shaders::set_cache_directory(saved);
    std::vector<std::span<const std::uint8_t>> sources;
    for (const jage::shaders::CompileResult& r : entries) sources.emplace_back(r.code);
    std::vector<std::vector<std::uint8_t>> libraries;
    jage::build::MetalCount count;
    if (!jage::build::metal_libraries(toolchain, sources, names, jage::platform::join(to, "metal"), 0, libraries, count, error)) return 0;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        entries[i].code = std::move(libraries[i]);
        if (!jage::platform::write_file(jage::platform::join(to, names[i]), jage::shaders::compiled_entry(entries[i]))) { error = "cannot write into " + to; return 0; }
    }
    return entries.size();
}
}  // namespace

JAGE_TEST(scene, the_test_scene_drawn_from_metal_libraries_is_the_frame_drawn_from_source) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("renderer-tests", true, "Metal shader library rendering");
    if (!dev) return;
    if (dev->capabilities().backend != jage::rhi::Backend::Metal) { std::printf("    Metal only: skipped\n"); return; }
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::test::TempDir base_tmp_1("renderer-metallib", false);
    const std::string& base = base_tmp_1.path();
    const std::string source_cache = jage::platform::join(base, "source"), libraries = jage::platform::join(base, "libraries"), empty = jage::platform::join(base, "empty");
    JAGE_CHECK(jage::platform::create_directories(source_cache) && jage::platform::create_directories(libraries) && jage::platform::create_directories(empty));
    const std::string saved = jage::shaders::cache_directory();
    const rn::RenderSettings settings = rn::test_scene_settings("");
    auto draw = [&](std::vector<std::uint8_t>& pixels) {
        rn::Renderer renderer(*dev);
        std::string error;
        jage::ecs::World world;
        rn::TestScene ts;
        const bool ok = renderer.init(error) && rn::build_test_scene(renderer, world, ts, error) && renderer.render_to_image(world, settings, pixels, error);
        if (!error.empty()) std::printf("    %s\n", error.c_str());
        return ok && error.empty();
    };
    // the frame from the shading language text, compiled by the device into a cache of its own
    jage::shaders::set_cache_directory(source_cache);
    const jage::rhi::CompileStats s0 = jage::rhi::compile_stats();
    std::vector<std::uint8_t> from_source, from_libraries;
    JAGE_CHECK(draw(from_source));
    const jage::rhi::CompileStats s1 = jage::rhi::compile_stats();
    // the same entries as the libraries Apple's offline compiler makes of them, answered from a pack folder and nothing else
    std::string error;
    const std::size_t converted = metal_library_entries(source_cache, libraries, error);
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(converted > 0);
    jage::shaders::set_cache_directory(empty);
    jage::shaders::set_precompiled_directory(libraries);
    JAGE_CHECK(draw(from_libraries));
    const jage::rhi::CompileStats s2 = jage::rhi::compile_stats();
    jage::shaders::set_precompiled_directory("");
    jage::shaders::set_cache_directory(saved);
    std::printf("    %zu entries; from source %llu shaders, then %llu from libraries and %llu from source\n", converted, static_cast<unsigned long long>(s1.shaders_from_source - s0.shaders_from_source),
                static_cast<unsigned long long>(s2.shaders_from_library - s1.shaders_from_library), static_cast<unsigned long long>(s2.shaders_from_source - s1.shaders_from_source));
    JAGE_CHECK(s1.shaders_from_source > s0.shaders_from_source && s2.shaders_from_source == s1.shaders_from_source && s2.shaders_from_library > s1.shaders_from_library);
    const ImageDifference d = image_difference(from_source, from_libraries);
    if (from_source != from_libraries) std::printf("    the frames differ: max %u, mean %.4f\n", d.max, d.mean);
    JAGE_CHECK(!from_source.empty() && from_source == from_libraries);
    JAGE_CHECK(jage::platform::remove_directory(base));
}

JAGE_TEST(rendersettings, sun_level_ends_keep_their_scale_when_the_scene_fits_nearer) {
    rn::RenderSettings s;
    s.shadow_distance = 250;
    float r[4], automatic[4];
    for (const float far : {5.0f, 20.0f, 250.0f, 1000.0f}) {
        const auto n = rn::Renderer::shadow_level_radii(far, 4, automatic);
        JAGE_CHECK(rn::Renderer::shadow_level_radii(far, s, r) == n && std::memcmp(r, automatic, sizeof r) == 0);
    }
    s.shadow_level_ends = {{0.032, 0.101, 0.24}, true};
    JAGE_CHECK(rn::Renderer::shadow_level_radii(250, s, r) == 4 && r[0] == 8 && r[1] == 25.25f && r[2] == 60 && r[3] == 250);
    JAGE_CHECK(rn::Renderer::shadow_level_radii(50, s, r) == 3 && r[0] == 8 && r[1] == 25.25f && r[2] == 50 && r[3] == 50);
    JAGE_CHECK(rn::Renderer::shadow_level_radii(8, s, r) == 1 && r[0] == 8 && r[3] == 8);
    s.shadow_distance = 500;
    JAGE_CHECK(rn::Renderer::shadow_level_radii(500, s, r) == 4 && r[0] == 16 && r[1] == 50.5f && r[2] == 120);
    s.shadow_level_ends = {{8, 25.25, 60}, false};
    JAGE_CHECK(rn::Renderer::shadow_level_radii(40, s, r, 30) == 2 && r[0] == 30 && r[1] == 50);
    s.sun_shadows = rn::SunShadows::Floor;
    JAGE_CHECK(rn::Renderer::shadow_level_radii(250, s, r) == 2 && r[0] == 8 && r[1] == 250);
    s.sun_shadows = rn::SunShadows::Levels;
    s.shadow_levels = 1;
    JAGE_CHECK(rn::Renderer::shadow_level_radii(250, s, r) == 1 && r[0] == 250);
    s.shadow_levels = 4;
    s.shadow_level_ends = {{12, 0, 0}, false};
    JAGE_CHECK(rn::Renderer::shadow_level_radii(250, s, r) == 2 && r[0] == 12 && r[1] == 250);
}

JAGE_TEST(shadows, levels_spot_and_point_views_darken_the_scene) {
    // the levels: 8 m, then at least doubling, the last on the far end; only as many as the far end needs
    float r[4];
    JAGE_CHECK(rn::Renderer::shadow_level_radii(100, 4, r) == 4 && r[0] == rn::kShadowLevelRadius && r[1] >= 2 * r[0] && r[2] >= 2 * r[1] && r[3] == 100);
    JAGE_CHECK(rn::Renderer::shadow_level_radii(20, 4, r) == 3 && r[0] == 8 && r[1] == 16 && r[2] == 32);
    JAGE_CHECK(rn::Renderer::shadow_level_radii(5, 4, r) == 1 && r[0] == 8);
    JAGE_CHECK(rn::Renderer::shadow_level_radii(1500, 2, r) == 2 && r[0] == 8 && r[1] == 1500);
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> with_shadows, without;
    JAGE_CHECK(renderer.render_to_image(world, settings, with_shadows, error));
    const rn::RenderStats st = renderer.stats();
    // 4 cascades + 1 spot + 6 point faces, every view in the atlas, casters without the transparent cube
    JAGE_CHECK(st.shadow_views == 11 && st.shadow_draws > 0 && st.shadow_casters > 0);
    const std::vector<rn::ShadowView>& views = renderer.shadow_views();
    // the cascades in the shared atlas; the spot and the six point faces in the local lights' atlas, a power of two by their size on screen
    JAGE_CHECK(views.size() == 11 && views[0].kind == 0 && views[0].size == 1024 && views[1].size == 512 && views[4].kind == 2 && views[5].kind == 1);
    for (std::size_t i = 4; i < views.size(); ++i) JAGE_CHECK(std::has_single_bit(views[i].size) && views[i].size >= 64 && views[i].size <= settings.local_shadow_resolution);
    for (std::size_t i = 0; i < views.size(); ++i) for (std::size_t j = i + 1; j < views.size(); ++j) {
        if ((views[i].kind == 0) != (views[j].kind == 0)) continue;
        const bool overlap = views[i].x < views[j].x + views[j].size && views[j].x < views[i].x + views[i].size && views[i].y < views[j].y + views[j].size && views[j].y < views[i].y + views[i].size;
        JAGE_CHECK(!overlap);
    }
    JAGE_CHECK(renderer.shadow_level_ends()[3] < 100 && renderer.shadow_level_ends()[0] < renderer.shadow_level_ends()[1]);  // the levels end at the scene's farthest renderer
    // the levels' light matrices see the scene: the ground centre projects inside every level's tile
    for (int c = 0; c < 4; ++c) { const rn::ShadowView& cv = views[static_cast<std::size_t>(c)]; const sc::Vec4 p = cv.view_projection.transform({-cv.sphere_centre.x, -cv.sphere_centre.y, -cv.sphere_centre.z, 1}); JAGE_CHECK(std::fabs(p.x / p.w) <= 1 && std::fabs(p.y / p.w) <= 1 && p.z / p.w >= 0 && p.z / p.w <= 1); }
    settings.shadows = false;
    JAGE_CHECK(renderer.render_to_image(world, settings, without, error));
    JAGE_CHECK(renderer.stats().shadow_views == 0);
    // shadows only remove light: no pixel gets brighter, a measurable share gets darker
    std::size_t darker = 0, brighter = 0;
    for (std::size_t i = 0; i + 3 < with_shadows.size(); i += 4) {
        const int a = with_shadows[i] + with_shadows[i + 1] + with_shadows[i + 2], b = without[i] + without[i + 1] + without[i + 2];
        if (a + 6 < b) ++darker;
        if (a > b + 6) ++brighter;
    }
    JAGE_CHECK(darker > with_shadows.size() / 4 / 50 && brighter == 0);
}

JAGE_TEST(shadows, casters_whose_shadow_cannot_reach_the_view_are_culled_and_the_frame_is_unchanged) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    // the camera's receivers cull the uncached levels; a cached level holds the whole level (manual 15, "Sun shadow cache")
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.sun_shadow_cache = false;
    std::vector<std::uint8_t> warm, before, after;
    JAGE_CHECK(renderer.render_to_image(world, settings, warm, error) && renderer.render_to_image(world, settings, before, error));
    const std::uint32_t culled_before = renderer.stats().shadow_casters_culled;
    // cubes behind the camera: inside the far cascades' squares, but the low sun throws their shadows away from the view
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const rn::MeshRenderer like = *world.get_read<rn::MeshRenderer>(ts.entities[0]);
    for (const sc::Vec3 at : {sc::Vec3{0, 0.5f, 20}, sc::Vec3{5, 0.5f, 25}, sc::Vec3{-5, 0.5f, 30}}) {
        const jage::ecs::Entity e = world.create(types);
        world.get<jage::scene::Transform>(e)->position = at;
        *world.get<rn::MeshRenderer>(e) = like;
    }
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, after, error));
    JAGE_CHECK(renderer.stats().shadow_casters_culled >= culled_before + 3);
    JAGE_CHECK(before == after);
}

// The shadow views find their casters in fixed chunks on the job system: one worker and four give the same buckets and the same frame.
JAGE_TEST(shadows, one_worker_and_four_find_the_same_casters_and_draw_the_same_frame) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    std::vector<rn::MeshRenderer> kinds;
    for (const jage::ecs::Entity e : ts.entities) if (const rn::MeshRenderer* mr = world.get_read<rn::MeshRenderer>(e)) kinds.push_back(*mr);
    JAGE_CHECK(kinds.size() > 1);
    for (int x = 0; x < 48; ++x) for (int z = 0; z < 48; ++z) {
        const jage::ecs::Entity e = world.create(types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = {static_cast<float>(x) * 1.5f - 36, 0.2f, static_cast<float>(z) * -1.5f + 4};
        t->scale = {0.4f, 0.4f, 0.4f};
        *world.get<rn::MeshRenderer>(e) = kinds[static_cast<std::size_t>(x * 48 + z) % kinds.size()];  // every chunk holds several buckets
    }
    world.advance_tick();
    const rn::RenderSettings settings = rn::test_scene_settings();
    struct Frame { std::vector<std::uint8_t> image; rn::RenderStats stats; std::vector<std::array<std::uint32_t, 8>> buckets; std::vector<float> records; };
    // each render starts from an empty sun cache: the second run would otherwise keep the static tiles the first one drew
    const auto render = [&](std::vector<std::uint8_t>& image) { renderer.empty_sun_shadow_cache(); return renderer.render_to_image(world, settings, image, error); };
    auto draw = [&](Frame& f) {
        JAGE_CHECK(render(f.image) && render(f.image));
        f.stats = renderer.stats();
        for (const rn::Bucket& b : renderer.shadow_buckets()) {
            f.buckets.push_back({b.program, b.outline ? 1u : 0u, b.window, b.mesh, b.lod, b.material, b.first_instance, b.instance_count});
            for (std::uint32_t k = 0; k < b.instance_count; ++k) { const rn::GpuInstance gi = renderer.drawn_record(b, k); f.records.insert(f.records.end(), gi.world, gi.world + 16); f.records.push_back(gi.lod_fade); }
        }
    };
    struct Restore { bool was = jage::jobs::started(); ~Restore() { if (was && !jage::jobs::started()) jage::jobs::start(); if (!was && jage::jobs::started()) jage::jobs::stop(); } } restore;
    if (jage::jobs::started()) jage::jobs::stop();
    Frame one, four;
    draw(one);
    jage::jobs::start(4);
    JAGE_CHECK(jage::jobs::worker_count() == 4);
    draw(four);
    jage::jobs::stop();
    std::printf("    %u casters in %u views, %u culled by their receivers, %u shadow draws\n", one.stats.shadow_casters, one.stats.shadow_views, one.stats.shadow_casters_culled, one.stats.shadow_draws);
    std::printf("    of them %u sun moving tiles\n", one.stats.sun_shadow_views_moving);
    JAGE_CHECK(one.stats.shadow_casters > 2048 && one.stats.shadow_views == 11 && one.stats.sun_shadow_views_moving == 0);  // casters summed over the views
    JAGE_CHECK(four.stats.shadow_views == 11 && four.stats.sun_shadow_views_moving == 0);
    JAGE_CHECK(one.stats.shadow_casters == four.stats.shadow_casters && one.stats.shadow_casters_culled == four.stats.shadow_casters_culled && one.stats.shadow_draws == four.stats.shadow_draws && one.stats.shadow_triangles == four.stats.shadow_triangles);
    JAGE_CHECK(one.buckets == four.buckets && one.records == four.records);
    JAGE_CHECK(!one.image.empty() && one.image == four.image);
}

// The instance store keeps every renderer's record between frames: a still frame uploads none, a frame with one percent moving exactly those, the next their settled velocity.
JAGE_TEST(scene, the_instance_store_uploads_nothing_on_a_still_frame_and_only_the_moved_records) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    // the test scene with 400 cubes; `moved`: four of them a quarter metre along x
    auto build = [&](jage::ecs::World& world, rn::TestScene& ts, std::vector<jage::ecs::Entity>& cubes, bool moved) {
        const bool built = rn::build_test_scene(renderer, world, ts, error);
        JAGE_CHECK(built);
        if (!built) return;
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const rn::MeshRenderer like = *world.get_read<rn::MeshRenderer>(ts.entities[0]);
        for (int x = 0; x < 20; ++x) for (int z = 0; z < 20; ++z) {
            const jage::ecs::Entity e = world.create(types);
            jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
            t->position = {static_cast<float>(x) * 1.5f - 15 + (moved && (x * 20 + z) % 100 == 0 ? 0.25f : 0.0f), 0.2f, static_cast<float>(z) * -1.5f};
            t->scale = {0.3f, 0.3f, 0.3f};
            *world.get<rn::MeshRenderer>(e) = like;
            cubes.push_back(e);
        }
        world.advance_tick();
    };
    jage::ecs::World world;
    rn::TestScene ts;
    std::vector<jage::ecs::Entity> cubes;
    build(world, ts, cubes, false);
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const std::uint32_t records = renderer.stats().store_records;
    JAGE_CHECK(records >= cubes.size());
    renderer.empty_sun_shadow_cache();  // the still frame draws the sun's static tiles again
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    std::printf("    %u records; still frame: %u written, %llu bytes uploaded, %llu list bytes\n", records, renderer.stats().store_written, static_cast<unsigned long long>(renderer.stats().store_bytes), static_cast<unsigned long long>(renderer.stats().visible_bytes));
    JAGE_CHECK(renderer.stats().store_written == 0 && renderer.stats().store_bytes == 0);
    std::printf("    %u shadow casters, %u frame records\n", renderer.stats().shadow_casters, renderer.stats().store_frame_records);
    JAGE_CHECK(renderer.stats().shadow_casters > 0 && renderer.stats().store_frame_records == 0);  // the shadow views draw the store's records
    std::map<std::uint64_t, std::vector<float>> camera_worlds;
    for (const rn::Bucket& b : renderer.buckets())
        for (std::uint32_t k = 0; k < b.instance_count; ++k) if (const std::uint64_t id = renderer.drawn_entity(b, k); id != 0) { const rn::GpuInstance gi = renderer.drawn_record(b, k); camera_worlds[id].assign(gi.world, gi.world + 16); }
    std::size_t same_world = 0, other_world = 0;
    for (const rn::Bucket& b : renderer.shadow_buckets())
        for (std::uint32_t k = 0; k < b.instance_count; ++k) {
            const auto it = camera_worlds.find(renderer.drawn_entity(b, k));
            if (it == camera_worlds.end()) continue;
            const rn::GpuInstance gi = renderer.drawn_record(b, k);
            (std::equal(gi.world, gi.world + 16, it->second.begin()) ? same_world : other_world) += 1;
        }
    JAGE_CHECK(same_world > 0 && other_world == 0);  // a caster's entry names its own renderer's record
    for (std::size_t k = 0; k < cubes.size(); k += 100) world.get<jage::scene::Transform>(cubes[k])->position.x += 0.25f;  // four of 400, one percent
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    std::printf("    moved frame: %u written, %llu bytes\n", renderer.stats().store_written, static_cast<unsigned long long>(renderer.stats().store_bytes));
    JAGE_CHECK(renderer.stats().store_written == 4 && renderer.stats().store_bytes == 4 * sizeof(rn::GpuInstance));
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    JAGE_CHECK(renderer.stats().store_written == 4 && renderer.stats().store_bytes == 4 * sizeof(rn::GpuInstance));  // the velocity settles to zero
    std::vector<std::uint8_t> still;
    for (std::uint32_t f = 0; f < rn::local_shadows::kRestFrames + 4; ++f) JAGE_CHECK(renderer.render_to_image(world, settings, still, error));  // until the four rest in the static tiles
    JAGE_CHECK(renderer.stats().store_written == 0 && renderer.stats().store_bytes == 0 && renderer.stats().store_records == records);
    // A renderer column touched in place rebuilds its records without allocating one map entry per part.
    // the engine's own: a driver's or validation layer's allocations on the frame thread are not the renderer's
    const auto allocations = [&](bool touch) {
        if (touch) for (const auto cube : cubes) (void)world.get<rn::MeshRenderer>(cube);
        world.advance_tick();
        jage::test_alloc::start();
        const bool ok = renderer.render_to_image(world, settings, img, error);
        const jage::test_alloc::Allocations count = jage::test_alloc::stop();
        JAGE_CHECK(ok && img == still && renderer.stats().store_written == 0);
        if (touch) JAGE_CHECK(renderer.stats().store_built >= cubes.size());
        return count;
    };
    // with job threads the frame thread records only the passes it happens to take while it waits, so both frames are counted without them
    const bool with_jobs = jage::jobs::started();
    if (with_jobs) jage::jobs::stop();
    (void)allocations(true);
    const jage::test_alloc::Allocations kept = allocations(false), rebuilt = allocations(true);
    if (with_jobs) jage::jobs::start();
    std::printf("    frame thread allocations: kept %llu (%llu the engine's), rebuilt in place %llu (%llu the engine's)\n", static_cast<unsigned long long>(kept.thread_count),
                static_cast<unsigned long long>(kept.thread_own_count), static_cast<unsigned long long>(rebuilt.thread_count), static_cast<unsigned long long>(rebuilt.thread_own_count));
    if (jage::test_alloc::counts()) {
        JAGE_CHECK(kept.thread_own_count > cubes.size() / 2);  // the engine's frame is found as its own, so the bound below is not vacuous
        JAGE_CHECK(rebuilt.thread_own_count < kept.thread_own_count + cubes.size() / 2);
    }
    // the written runs landed in their slots: the same frame as a world uploaded whole
    jage::ecs::World fresh;
    rn::TestScene fresh_ts;
    std::vector<jage::ecs::Entity> fresh_cubes;
    build(fresh, fresh_ts, fresh_cubes, true);
    std::vector<std::uint8_t> whole;
    JAGE_CHECK(renderer.render_to_image(fresh, settings, whole, error) && renderer.render_to_image(fresh, settings, whole, error));
    JAGE_CHECK(!still.empty() && still == whole);
}

namespace {
// The test scene with a grid of small cubes, the cubes in creation order.
std::vector<jage::ecs::Entity> store_scene(rn::Renderer& renderer, jage::ecs::World& world, rn::TestScene& ts, int nx, int nz, std::string& error) {
    std::vector<jage::ecs::Entity> cubes;
    if (!rn::build_test_scene(renderer, world, ts, error)) return cubes;
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const rn::MeshRenderer like = *world.get_read<rn::MeshRenderer>(ts.entities[0]);
    for (int x = 0; x < nx; ++x) for (int z = 0; z < nz; ++z) {
        const jage::ecs::Entity e = world.create(types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = {static_cast<float>(x) * 1.5f - 15, 0.2f, static_cast<float>(z) * -1.5f};
        t->scale = {0.3f, 0.3f, 0.3f};
        *world.get<rn::MeshRenderer>(e) = like;
        cubes.push_back(e);
    }
    world.advance_tick();
    return cubes;
}
// The record the camera draws for an entity's first entry, or none.
std::optional<rn::GpuInstance> camera_record(const rn::Renderer& renderer, jage::ecs::Entity e) {
    for (const rn::Bucket& b : renderer.buckets())
        for (std::uint32_t k = 0; k < b.instance_count; ++k) if (renderer.drawn_entity(b, k) == e.id()) return renderer.drawn_record(b, k);
    return std::nullopt;
}
// The Hamilton product a * b: b's turn, then a's.
jage::schema::Quat qmul(const jage::schema::Quat& a, const jage::schema::Quat& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
// The cubes the camera draws, in creation order.
std::vector<jage::ecs::Entity> drawn_cubes(const rn::Renderer& renderer, const std::vector<jage::ecs::Entity>& cubes) {
    std::vector<jage::ecs::Entity> out;
    for (const jage::ecs::Entity e : cubes) if (camera_record(renderer, e)) out.push_back(e);
    return out;
}
}  // namespace

// The lists sit at the device buffer's start and the buffer is sized to its records: a list never moves past a backend's bound range as the records grow.
JAGE_TEST(scene, the_store_keeps_the_lists_at_the_buffer_start_and_sizes_the_buffer_to_its_records) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    const std::vector<jage::ecs::Entity> cubes = store_scene(renderer, world, ts, 60, 60, error);
    JAGE_CHECK(cubes.size() == 3600);
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const rn::Renderer::StoreLayout l = renderer.store_layout();
    const std::uint64_t records = renderer.stats().store_records + renderer.stats().store_frame_records;
    std::printf("    lists %llu bytes at %llu, records from %llu, buffer %llu bytes for %llu records\n", static_cast<unsigned long long>(l.list_bytes), static_cast<unsigned long long>(l.list_offset), static_cast<unsigned long long>(l.record_offset), static_cast<unsigned long long>(l.buffer_bytes), static_cast<unsigned long long>(records));
    JAGE_CHECK(l.list_offset == 0 && l.list_bytes > 0 && l.list_bytes <= l.record_offset);
    JAGE_CHECK(l.record_offset <= 1024 * 1024 && l.buffer_bytes <= l.record_offset + (records * 2 + 4096) * sizeof(rn::GpuInstance));
    // most of the scene unloaded: the store moves its records together and the buffer follows
    for (std::size_t k = 200; k < cubes.size(); ++k) world.destroy(cubes[k]);
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const rn::Renderer::StoreLayout small = renderer.store_layout();
    const std::uint64_t live = renderer.stats().store_records + renderer.stats().store_frame_records;
    std::printf("    200 cubes left: buffer %llu bytes for %llu records\n", static_cast<unsigned long long>(small.buffer_bytes), static_cast<unsigned long long>(live));
    JAGE_CHECK(small.buffer_bytes <= small.record_offset + (live * 2 + 4096) * sizeof(rn::GpuInstance) && small.buffer_bytes < l.buffer_bytes);
    std::vector<jage::ecs::Entity> left(cubes.begin(), cubes.begin() + 200);
    left = drawn_cubes(renderer, left);
    JAGE_CHECK(!left.empty() && camera_record(renderer, left[0])->world[12] == world.get_read<jage::scene::Transform>(left[0])->position.x);
    // an entry whose record ends past the binding's reach names the empty record before the records
    JAGE_CHECK(rn::store_device_entry(rn::kVisibleNoMotion | 3u, 4096, 1u << 20) == (rn::kVisibleNoMotion | (4096 + 3 * 240) / 16));
    JAGE_CHECK(rn::store_device_entry(rn::kVisibleOutline | 5000u, 4096, 1u << 20) == (rn::kVisibleOutline | (4096 - 240) / 16));
}

// A graph that never runs (dropped, or failed to compile) leaves what its upload carried marked: the next frame uploads it.
JAGE_TEST(scene, a_dropped_graph_leaves_its_store_upload_to_the_next_frame) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    std::vector<jage::ecs::Entity> cubes = store_scene(renderer, world, ts, 20, 20, error);
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> img, after, whole;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    // a cube created in the frame whose graph is dropped: its record is written once
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity added = world.create(types);
    world.get<jage::scene::Transform>(added)->position = {0.5f, 1.2f, 2.0f};
    *world.get<rn::MeshRenderer>(added) = *world.get_read<rn::MeshRenderer>(ts.entities[0]);
    world.advance_tick();
    {
        jage::rhi::TextureDesc td;
        td.width = settings.width; td.height = settings.height;
        td.format = jage::rhi::Format::RGBA16Float;
        td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
        const jage::rhi::TextureHandle target = sh.device->create_texture(td);
        jage::rendergraph::Graph dropped(*sh.device);
        sh.device->begin_frame();
        dropped.begin();
        const jage::rendergraph::TextureId id = dropped.import_texture(target, jage::rhi::ResourceState::Common, "target");
        renderer.render(world, dropped, id, settings);
        sh.device->end_frame();
        dropped.release();
        sh.device->destroy(target);
    }
    JAGE_CHECK(renderer.render_to_image(world, settings, after, error) && renderer.render_to_image(world, settings, after, error));
    jage::ecs::World fresh;
    rn::TestScene fresh_ts;
    (void)store_scene(renderer, fresh, fresh_ts, 20, 20, error);
    const jage::ecs::Entity twin = fresh.create(types);
    fresh.get<jage::scene::Transform>(twin)->position = {0.5f, 1.2f, 2.0f};
    *fresh.get<rn::MeshRenderer>(twin) = *fresh.get_read<rn::MeshRenderer>(fresh_ts.entities[0]);
    fresh.advance_tick();
    JAGE_CHECK(renderer.render_to_image(fresh, settings, whole, error) && renderer.render_to_image(fresh, settings, whole, error));
    JAGE_CHECK(!after.empty() && after == whole);
}

namespace {
// A renderer of its own on the shared device with the test scene: a store that starts empty
struct OwnScene {
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    rn::TestScene ts;
};
bool own_scene(Shared& sh, OwnScene& o, std::string& error) {
    o.renderer = std::make_unique<rn::Renderer>(*sh.device);
    if (!init_renderer(*o.renderer, error)) { o.renderer.reset(); return false; }
    if (!rn::build_test_scene(*o.renderer, o.world, o.ts, error)) {
        std::printf("    build_test_scene failed: %s\n", error.empty() ? "unknown error" : error.c_str());
        return false;
    }
    return true;
}
// nx by nz small plates in one tick, 0.3 m apart, as a streamed chunk's rows come; at a `scale` of 0.1 they are 1.2 m wide and overlap, so the
// order of the draws picks some pixels
std::vector<jage::ecs::Entity> add_cubes(jage::ecs::World& world, const rn::TestScene& ts, int nx, int nz, float x0, float z0, float scale = 0.1f) {
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const rn::MeshRenderer like = *world.get_read<rn::MeshRenderer>(ts.entities[0]);
    std::vector<jage::ecs::Entity> cubes;
    for (int x = 0; x < nx; ++x) for (int z = 0; z < nz; ++z) {
        const jage::ecs::Entity e = world.create(types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = {x0 + static_cast<float>(x) * 0.3f, 0.2f, z0 - static_cast<float>(z) * 0.3f};
        t->scale = {scale, scale, scale};
        *world.get<rn::MeshRenderer>(e) = like;
        cubes.push_back(e);
    }
    world.advance_tick();
    return cubes;
}
// The store's counters summed over a renderer's frames: what entered less what left is what draws
struct Ledger {
    std::uint64_t entered = 0, left = 0, most = 0;
    std::uint32_t frames = 0, remade = 0, compacted = 0;
    bool balanced = true;
    void add(const rn::RenderStats& st) {
        entered += st.store_entered; left += st.store_left; most = std::max(most, st.store_bytes); ++frames;
        remade += st.store_remade ? 1u : 0u; compacted += st.store_compacted ? 1u : 0u;
        balanced = balanced && entered - left == static_cast<std::uint64_t>(st.store_records) - st.store_waiting;
    }
};
}  // namespace

// 2000 renderers past the budget on a growing store, both stages: within the budget every frame, hidden until all are up, freed at once.
JAGE_TEST(scene, renderers_entering_past_the_store_budget_draw_together_once_their_records_are_up_and_leave_at_once) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        if (stage == rn::CullStage::Gpu && !rn::gpu_cull_capable(sh.device->capabilities())) continue;
        std::string error;
        OwnScene o;
        const bool built = own_scene(sh, o, error);
        JAGE_CHECK(built);
        if (!built) return;
        rn::Renderer& renderer = *o.renderer;
        rn::RenderSettings settings = rn::test_scene_settings();
        settings.cull_stage = stage;
        constexpr std::uint64_t kBudget = 256 * sizeof(rn::GpuInstance);
        settings.store_upload_budget = kBudget;
        Ledger ledger;
        std::vector<std::uint8_t> before, img;
        JAGE_CHECK(renderer.render_to_image(o.world, settings, before, error));
        ledger.add(renderer.stats());
        JAGE_CHECK(renderer.render_to_image(o.world, settings, before, error));
        ledger.add(renderer.stats());
        const std::uint32_t records = renderer.stats().store_records;
        const std::vector<jage::ecs::Entity> cubes = add_cubes(o.world, o.ts, 40, 50, -6, -1);
        const std::uint64_t first_most = ledger.most;
        ledger.most = 0;
        std::uint32_t frames = 0, carried = 0;
        bool hidden = true;
        for (; frames < 64; ++frames) {
            JAGE_CHECK(renderer.render_to_image(o.world, settings, img, error));
            ledger.add(renderer.stats());
            carried += renderer.stats().store_carried;
            if (renderer.stats().store_waiting == 0) break;
            hidden = hidden && drawn_cubes(renderer, cubes).empty() && img == before;
        }
        const std::uint32_t added = renderer.stats().store_records - records;
        const std::uint32_t expected = static_cast<std::uint32_t>((static_cast<std::uint64_t>(added) * sizeof(rn::GpuInstance) + kBudget - 1) / kBudget);
        std::printf("    %s stage: %u records entered in %u frames (%u expected), %llu bytes a frame at most against %llu, the buffer made anew %u times, %u records copied on the device\n",
                    stage == rn::CullStage::Gpu ? "gpu" : "cpu", added, frames + 1, expected, static_cast<unsigned long long>(ledger.most), static_cast<unsigned long long>(kBudget), ledger.remade, carried);
        JAGE_CHECK(added == cubes.size() && frames + 1 == expected && ledger.most <= kBudget && first_most <= kBudget && hidden && ledger.remade >= 1 && carried > 0);
        // the frame they enter draws every one of them as a renderer without a budget does
        const std::vector<jage::ecs::Entity> drawn = drawn_cubes(renderer, cubes);
        OwnScene twin;
        const bool twin_built = own_scene(sh, twin, error);
        JAGE_CHECK(twin_built);
        if (!twin_built) return;
        (void)add_cubes(twin.world, twin.ts, 40, 50, -6, -1);
        rn::RenderSettings unbounded = settings;
        unbounded.store_upload_budget = 0;
        std::vector<std::uint8_t> reference;
        JAGE_CHECK(twin.renderer->render_to_image(twin.world, unbounded, reference, error) && twin.renderer->render_to_image(twin.world, unbounded, reference, error));
        const std::size_t differ = img.size() == reference.size() ? jage::rhi::compare_reference(img, reference, 0) : img.size();
        std::printf("    the entering frame: %zu cubes drawn, %zu bytes from a renderer without a budget\n", drawn.size(), differ);
        JAGE_CHECK((stage == rn::CullStage::Gpu || drawn.size() == cubes.size()) && differ == 0 && img != before);  // the GPU stage's lists are on the device
        // leaving: their slots go in the frame they leave, the frame is the one before they came
        for (const jage::ecs::Entity e : cubes) o.world.destroy(e);
        o.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(o.world, settings, img, error));
        ledger.add(renderer.stats());
        std::printf("    left: %u records freed, %u held; entered %llu, left %llu over %u frames\n", renderer.stats().store_left, renderer.stats().store_records,
                    static_cast<unsigned long long>(ledger.entered), static_cast<unsigned long long>(ledger.left), ledger.frames);
        JAGE_CHECK(renderer.stats().store_left == added && renderer.stats().store_records == records && img == before && ledger.balanced);
    }
}

// A quarter of the budget goes to waiting batches: 300 enter within five frames while 400 moving renderers take the whole budget.
JAGE_TEST(scene, a_waiting_batch_enters_while_the_frames_own_writes_take_the_whole_budget) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    std::string error;
    OwnScene o;
    const bool built = own_scene(sh, o, error);
    JAGE_CHECK(built);
    if (!built) return;
    rn::Renderer& renderer = *o.renderer;
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.store_upload_budget = 256 * sizeof(rn::GpuInstance);
    const std::vector<jage::ecs::Entity> moving = add_cubes(o.world, o.ts, 20, 20, -6, -1);
    std::vector<std::uint8_t> img;
    for (int i = 0; i < 4; ++i) JAGE_CHECK(renderer.render_to_image(o.world, settings, img, error));
    const auto step = [&](int i) {
        for (const jage::ecs::Entity e : moving) o.world.get<jage::scene::Transform>(e)->position.y = 0.2f + 0.01f * static_cast<float>(i % 7);
        o.world.advance_tick();
    };
    std::vector<jage::ecs::Entity> batch = add_cubes(o.world, o.ts, 15, 20, 0.5f, -1);
    std::uint32_t frames = 0;
    std::uint64_t written = 0;
    for (; frames < 64; ++frames) {
        step(static_cast<int>(frames) + 1);
        JAGE_CHECK(renderer.render_to_image(o.world, settings, img, error));
        written = std::max<std::uint64_t>(written, renderer.stats().store_written);
        if (renderer.stats().store_waiting == 0) break;
    }
    std::printf("    300 records entered in %u frames while up to %llu records a frame were written against a budget of 256\n", frames + 1, static_cast<unsigned long long>(written));
    JAGE_CHECK(written > 256 && frames + 1 <= 5 && drawn_cubes(renderer, batch).size() == batch.size());
}

// A waiting batch through leaving, moving, slot reuse, a compaction and a dropped graph draws a fresh renderer's frame; a capture admits all.
JAGE_TEST(scene, a_waiting_batch_survives_leaving_moving_slot_reuse_a_compaction_and_a_dropped_graph) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    std::string error;
    OwnScene o;
    const bool built = own_scene(sh, o, error);
    JAGE_CHECK(built);
    if (!built) return;
    rn::Renderer& renderer = *o.renderer;
    constexpr float kApart = 0.02f;  // plates 0.24 m wide: none overlaps another
    rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> img;
    Ledger ledger;
    const auto frame = [&](const rn::RenderSettings& s) { JAGE_CHECK(renderer.render_to_image(o.world, s, img, error)); ledger.add(renderer.stats()); };
    frame(settings);
    const std::uint32_t scene = renderer.stats().store_records;
    // a large scene without a budget, then the budget of 64 records and a batch of 600
    std::vector<jage::ecs::Entity> old = add_cubes(o.world, o.ts, 60, 100, -30, 60, kApart);
    frame(settings); frame(settings);
    settings.store_upload_budget = 64 * sizeof(rn::GpuInstance);
    std::vector<jage::ecs::Entity> first = add_cubes(o.world, o.ts, 20, 30, -3, -1, kApart);
    frame(settings);
    JAGE_CHECK(renderer.stats().store_waiting == first.size() && drawn_cubes(renderer, first).empty());
    // a hundred of them leave and a hundred move while they wait; 5800 old cubes leave and 50 new ones take their slots
    for (std::size_t k = 0; k < 100; ++k) o.world.destroy(first[k]);
    first.erase(first.begin(), first.begin() + 100);
    for (std::size_t k = 0; k < 100; ++k) o.world.get<jage::scene::Transform>(first[k])->position.y += 0.5f;
    for (std::size_t k = 0; k < 5800; ++k) o.world.destroy(old[k]);
    old.erase(old.begin(), old.begin() + 5800);
    o.world.advance_tick();
    std::vector<jage::ecs::Entity> second = add_cubes(o.world, o.ts, 5, 10, 3, -1, kApart);
    frame(settings);
    const std::uint32_t left_first = renderer.stats().store_left;
    // the next frame compacts the store, the one after is dropped
    frame(settings);
    const bool compacted = renderer.stats().store_compacted;
    bool hidden = drawn_cubes(renderer, first).empty() && drawn_cubes(renderer, second).empty();
    {
        jage::rhi::TextureDesc td;
        td.width = settings.width; td.height = settings.height;
        td.format = jage::rhi::Format::RGBA16Float;
        td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
        const jage::rhi::TextureHandle target = sh.device->create_texture(td);
        jage::rendergraph::Graph dropped(*sh.device);
        sh.device->begin_frame();
        dropped.begin();
        renderer.render(o.world, dropped, dropped.import_texture(target, jage::rhi::ResourceState::Common, "target"), settings);
        sh.device->end_frame();
        dropped.release();
        sh.device->destroy(target);
    }
    std::uint32_t frames = 0;
    for (; frames < 64 && (frames == 0 || renderer.stats().store_waiting != 0); ++frames) {
        frame(settings);
        if (renderer.stats().store_waiting != 0) hidden = hidden && drawn_cubes(renderer, second).empty();
    }
    frame(settings);
    // the same renderers in a renderer without a budget draw the same frame
    OwnScene twin;
    const bool twin_built = own_scene(sh, twin, error);
    JAGE_CHECK(twin_built);
    if (!twin_built) return;
    for (const std::vector<jage::ecs::Entity>* list : {&old, &first, &second})
        for (const jage::ecs::Entity e : *list) {
            const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
            const jage::ecs::Entity t = twin.world.create(types);
            *twin.world.get<jage::scene::Transform>(t) = *o.world.get_read<jage::scene::Transform>(e);
            *twin.world.get<rn::MeshRenderer>(t) = *twin.world.get_read<rn::MeshRenderer>(twin.ts.entities[0]);
        }
    twin.world.advance_tick();
    std::vector<std::uint8_t> reference;
    rn::RenderSettings unbounded = settings;
    unbounded.store_upload_budget = 0;
    JAGE_CHECK(twin.renderer->render_to_image(twin.world, unbounded, reference, error) && twin.renderer->render_to_image(twin.world, unbounded, reference, error));
    std::printf("    600 waited, 100 left (%u left that frame), 100 moved, 5800 old ones left, 50 took their slots; compacted %s; %u frames to the end\n",
                left_first, compacted ? "yes" : "no", frames);
    JAGE_CHECK(compacted && hidden && renderer.stats().store_waiting == 0 && left_first == 5800 && ledger.balanced && img == reference);
    const std::size_t drawn_first = drawn_cubes(renderer, first).size(), drawn_second = drawn_cubes(renderer, second).size();
    std::printf("    drawn at the end: %zu of %zu, %zu of %zu; %u records for them, the 200 old ones behind the camera and the scene\n", drawn_first, first.size(), drawn_second, second.size(), renderer.stats().store_records);
    JAGE_CHECK(drawn_first == first.size() && drawn_second == second.size() && renderer.stats().store_records == first.size() + second.size() + old.size() + scene);
    // a capture admits every waiting record: the frame after it has none waiting
    std::vector<jage::ecs::Entity> third = add_cubes(o.world, o.ts, 10, 10, 4, -4, kApart);
    frame(settings);
    JAGE_CHECK(renderer.stats().store_waiting == third.size());
    jage::assets::Image faces;
    (void)renderer.capture_reflection_probe(o.world, settings, third[0].id(), faces, error);  // no probe there: the capture updates the store and gives up
    frame(settings);
    std::printf("    a capture with %zu records waiting: %u wait the frame after\n", third.size(), renderer.stats().store_waiting);
    JAGE_CHECK(renderer.stats().store_waiting == 0 && drawn_cubes(renderer, third).size() == third.size());
}

// An announced inexact shift and a turn: each record uploads once, no velocity, nothing settles, a feature's history reprojects in place.
JAGE_TEST(scene, a_scene_origin_move_through_the_renderer_leaves_every_velocity_zero) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    std::string error;
    OwnScene o;
    const bool built = own_scene(sh, o, error);
    JAGE_CHECK(built);
    if (!built) return;
    rn::Renderer& renderer = *o.renderer;
    struct Reproject final : rn::RendererFeature {
        rn::Mat4 prev, now;
        bool history = false;
        std::string_view name() const noexcept override { return "reproject"; }
        rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRenderingOpaques; }
        bool requires_motion_depth() const noexcept override { return false; }
        bool writes_camera_color() const noexcept override { return false; }
        void record(rn::FeatureFrame& f) override { prev = f.prev_view_projection; now = f.projection * f.view; history = f.history; }
    };
    auto feature = std::make_unique<Reproject>();
    Reproject& seen = *feature;
    renderer.add_feature(std::move(feature));
    const std::vector<jage::ecs::Entity> cubes = add_cubes(o.world, o.ts, 20, 20, -3, -1);
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(o.world, settings, img, error) && renderer.render_to_image(o.world, settings, img, error));
    const std::uint32_t records = renderer.stats().store_records;
    const auto move_roots = [&](const rn::Mat4& map, const jage::schema::Quat& turn) {
        jage::ecs::Query roots(o.world, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::scene::Transform>()}, {jage::ecs::type_id<jage::ecs::Parent>()}, {}, {}, true});
        o.world.advance_tick();
        for (jage::ecs::ChunkView& v : roots.chunks())
            for (jage::scene::Transform& t : v.get<jage::scene::Transform>()) { t.position = map.transform_point(t.position); t.rotation = qmul(turn, t.rotation); }
        renderer.move_scene_origin(map);
    };
    const auto moving = [&] {
        std::size_t n = 0;
        for (std::uint32_t s = 0; s < renderer.instances().size(); ++s) {
            const rn::GpuInstance& g = renderer.instances()[s];
            if (!std::equal(g.world, g.world + 16, g.prev_world)) ++n;
        }
        return n;
    };
    // the last frame's clip position of a point of the new frame against where the last frame drew it
    const auto reprojection = [&](const rn::Mat4& map, const rn::Mat4& last_vp) {
        double worst = 0;
        for (std::size_t k = 0; k < cubes.size(); k += 37) {
            const jage::schema::Vec3 p = o.world.get_read<jage::scene::Transform>(cubes[k])->position;
            const jage::schema::Vec3 was = map.inverse().transform_point(p);
            const float a[4] = {p.x, p.y, p.z, 1}, b[4] = {was.x, was.y, was.z, 1};
            float ca[4] = {}, cb[4] = {};
            for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) { ca[r] += seen.prev.at(r, c) * a[c]; cb[r] += last_vp.at(r, c) * b[c]; }
            for (int r = 0; r < 2; ++r) worst = std::max(worst, std::fabs(static_cast<double>(ca[r] / ca[3] - cb[r] / cb[3])));
        }
        return worst;
    };
    struct Move { const char* name; rn::Mat4 map; jage::schema::Quat turn; };
    const jage::schema::Quat none{0, 0, 0, 1}, turn = rn::quat_from_euler_degrees(0, 0.25f, 0);
    for (const Move& m : {Move{"shift", rn::Mat4::translation(-37.4321f, 0.123f, 12.9871f), none}, Move{"turn and shift", rn::Mat4::translation(120.37f, 0, -64.11f) * rn::Mat4::rotation(turn), turn}}) {
        const rn::Mat4 last_vp = seen.now;
        move_roots(m.map, m.turn);
        JAGE_CHECK(renderer.render_to_image(o.world, settings, img, error));
        const std::uint64_t bytes = renderer.stats().store_bytes;
        const std::size_t with_velocity = moving();
        const double off = reprojection(m.map, last_vp);
        JAGE_CHECK(renderer.render_to_image(o.world, settings, img, error));
        std::printf("    %s: %llu of %u records' bytes uploaded once, %zu with a velocity, %u written the frame after, reprojection %.2e off in clip space\n", m.name,
                    static_cast<unsigned long long>(bytes / sizeof(rn::GpuInstance)), records, with_velocity, renderer.stats().store_written, off);
        JAGE_CHECK(bytes == std::uint64_t{records} * sizeof(rn::GpuInstance) && with_velocity == 0 && renderer.stats().store_written == 0 && seen.history && off < 1e-4);
    }
}

// Frozen culling keeps the camera's lists through a half turn and a 300 m origin move on both stages; off again they follow the camera.
JAGE_TEST(scene, frozen_culling_keeps_the_lists_of_the_camera_where_it_stood_while_it_turns_away) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        std::string error;
        OwnScene o;
        const bool built = own_scene(sh, o, error);
        JAGE_CHECK(built);
        if (!built) return;
        rn::Renderer& renderer = *o.renderer;
        (void)add_cubes(o.world, o.ts, 20, 20, -3, -1);
        rn::RenderSettings settings = rn::test_scene_settings();
        settings.cull_stage = stage;
        settings.shadows = false;  // the shadow views follow the live camera; the camera's lists are what freezes
        std::vector<std::uint8_t> img;
        const jage::schema::Quat facing = o.world.get_read<jage::scene::Transform>(o.ts.camera)->rotation;
        JAGE_CHECK(renderer.render_to_image(o.world, settings, img, error));
        std::vector<std::uint32_t> lists, frozen, moved, free_lists;
        settings.freeze_culling = true;
        JAGE_CHECK(renderer.render_to_image(o.world, settings, img, error) && renderer.cull_lists(lists, error));
        o.world.get<jage::scene::Transform>(o.ts.camera)->rotation = qmul(rn::quat_from_euler_degrees(0, 180, 0), facing);
        o.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(o.world, settings, img, error) && renderer.cull_lists(frozen, error));
        const bool held = renderer.stats().culling_frozen;
        {
            const rn::Mat4 map = rn::Mat4::translation(300, 0, 0);
            jage::ecs::Query roots(o.world, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::scene::Transform>()}, {jage::ecs::type_id<jage::ecs::Parent>()}, {}, {}, true});
            o.world.advance_tick();
            for (jage::ecs::ChunkView& v : roots.chunks()) for (jage::scene::Transform& t : v.get<jage::scene::Transform>()) t.position = map.transform_point(t.position);
            renderer.move_scene_origin(map);
        }
        JAGE_CHECK(renderer.render_to_image(o.world, settings, img, error) && renderer.cull_lists(moved, error));
        settings.freeze_culling = false;
        JAGE_CHECK(renderer.render_to_image(o.world, settings, img, error) && renderer.cull_lists(free_lists, error));
        std::printf("    %s stage: %zu list words frozen, after the turn %s, after a 300 m move %s, %zu with the switch off\n", stage == rn::CullStage::Gpu ? "gpu" : "cpu", lists.size(),
                    frozen == lists ? "equal" : "different", moved == lists ? "equal" : "different", free_lists.size());
        JAGE_CHECK(!lists.empty() && held && frozen == lists && moved == lists && !renderer.stats().culling_frozen && free_lists != lists);
    }
}

// A renderer keeps its motion history when an archetype move gives it another chunk, and when a probe capture extracts between two frames.
JAGE_TEST(scene, the_store_keeps_motion_history_through_an_archetype_move_and_a_probe_capture) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    std::vector<jage::ecs::Entity> cubes = store_scene(renderer, world, ts, 20, 20, error);
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    cubes = drawn_cubes(renderer, cubes);
    JAGE_CHECK(cubes.size() >= 2);
    if (cubes.size() < 2) return;
    world.get<jage::scene::Transform>(cubes[0])->position.x += 0.25f;
    JAGE_CHECK(world.add(cubes[0], jage::ecs::type_id<jage::scene::EntityName>()));  // another archetype, another chunk
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const std::optional<rn::GpuInstance> moved = camera_record(renderer, cubes[0]);
    JAGE_CHECK(moved.has_value() && moved->prev_world[12] + 0.25f == moved->world[12]);
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    world.get<jage::scene::Transform>(cubes[1])->position.x += 0.25f;
    world.advance_tick();
    jage::assets::Image faces;
    (void)renderer.capture_reflection_probe(world, settings, cubes[1].id(), faces, error);  // no probe there: the capture extracts and gives up
    error.clear();
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const std::optional<rn::GpuInstance> captured = camera_record(renderer, cubes[1]);
    JAGE_CHECK(captured.has_value() && captured->prev_world[12] + 0.25f == captured->world[12]);
    // a renderer that moves every frame and once more before a capture
    world.get<jage::scene::Transform>(cubes[1])->position.x += 0.25f;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    world.get<jage::scene::Transform>(cubes[1])->position.x += 0.25f;
    world.advance_tick();
    (void)renderer.capture_reflection_probe(world, settings, cubes[1].id(), faces, error);
    error.clear();
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const std::optional<rn::GpuInstance> moving = camera_record(renderer, cubes[1]);
    JAGE_CHECK(moving.has_value() && moving->prev_world[12] + 0.25f == moving->world[12]);
}

// A presented world rewrites the chunk that holds it and no other, and a presentation that ends puts the transform back.
JAGE_TEST(scene, a_presented_world_rewrites_its_chunk_and_goes_back_when_the_presentation_ends) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    std::vector<jage::ecs::Entity> cubes = store_scene(renderer, world, ts, 50, 40, error);
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> img;
    std::unordered_map<std::uint64_t, rn::Mat4> worlds;
    worlds[cubes[0].id()] = rn::Mat4::translation(0.0f, 0.6f, 0.0f);
    renderer.set_presentation_source([&](const jage::ecs::World&) { return rn::Renderer::PresentedFrame{&worlds, nullptr}; });
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    worlds.clear();
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    cubes = drawn_cubes(renderer, cubes);
    JAGE_CHECK(!cubes.empty());
    if (cubes.empty()) { renderer.set_presentation_source({}); return; }
    const rn::Mat4 there = rn::Mat4::translation(world.get_read<jage::scene::Transform>(cubes[0])->position.x + 0.5f, 0.6f, world.get_read<jage::scene::Transform>(cubes[0])->position.z);
    worlds[cubes[0].id()] = there;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    const std::uint32_t built = renderer.stats().store_built, records = renderer.stats().store_records;
    const std::optional<rn::GpuInstance> presented = camera_record(renderer, cubes[0]);
    std::printf("    one presented of %u records: %u built a frame\n", records, built);
    JAGE_CHECK(presented.has_value() && presented->world[12] == there.m[12] && presented->world[13] == 0.6f);
    JAGE_CHECK(built * 4 < records);
    worlds.clear();
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const std::optional<rn::GpuInstance> back = camera_record(renderer, cubes[0]);
    JAGE_CHECK(back.has_value() && back->world[12] == world.get_read<jage::scene::Transform>(cubes[0])->position.x && back->world[13] == 0.2f);
    renderer.set_presentation_source({});
}

// Bug: a lamp, a decal and a reflection probe that an attachment carries stayed at their LocalToWorld beside a mesh drawn at the presented world.
JAGE_TEST(scene, a_presented_light_decal_and_probe_stand_where_the_frame_draws_them) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    (void)store_scene(renderer, world, ts, 2, 2, error);
    const jage::ecs::Entity lamp = world.create<jage::scene::Transform, rn::Light>(), decal = world.create<jage::scene::Transform, rn::DecalProjector>(),
                            probe = world.create<jage::scene::Transform, rn::ReflectionProbe>();
    world.get<rn::Light>(lamp)->kind = rn::LightKind::Spot;
    const jage::ecs::Entity carried[] = {lamp, decal, probe};
    for (const jage::ecs::Entity e : carried) world.get<jage::scene::Transform>(e)->position = {1, 2, 3};
    world.advance_tick();
    struct Drawn { jage::schema::Vec3 at{}, forward{}; };
    const auto drawn = [&] {
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(world, rn::test_scene_settings(), img, error));
        std::array<Drawn, 3> out;
        std::size_t found = 0;
        for (const rn::ExtractedLight& l : renderer.lights()) if (l.entity == lamp.id()) { out[0] = {l.position, l.direction}; ++found; }
        for (const rn::ExtractedDecal& d : renderer.extractor().decals)
            if (d.entity == decal.id()) { const auto f = d.world.transform({0, 0, -1, 0}); out[1] = {d.world.transform_point({}), {f.x, f.y, f.z}}; ++found; }
        for (const rn::ExtractedReflectionProbe& p : renderer.extractor().reflection_probes) if (p.entity == probe.id()) { out[2] = {p.position, rn::rotate(p.rotation, {0, 0, -1})}; ++found; }
        JAGE_CHECK(found == 3);
        return out;
    };
    const auto close_to = [](jage::schema::Vec3 a, jage::schema::Vec3 b) { return std::fabs(a.x - b.x) < 1e-4f && std::fabs(a.y - b.y) < 1e-4f && std::fabs(a.z - b.z) < 1e-4f; };
    const std::array<Drawn, 3> own = drawn();
    // a quarter turn about y, half a metre along x and a quarter up
    rn::Mat4 there = rn::Mat4::translation(1.5f, 2.25f, 3.0f);
    there.m[0] = 0; there.m[2] = -1; there.m[8] = 1; there.m[10] = 0;
    std::unordered_map<std::uint64_t, rn::Mat4> worlds;
    for (const jage::ecs::Entity e : carried) worlds[e.id()] = there;
    renderer.set_presentation_source([&](const jage::ecs::World&) { return rn::Renderer::PresentedFrame{&worlds, nullptr}; });
    const std::array<Drawn, 3> presented = drawn();
    const char* names[] = {"light", "decal", "reflection probe"};
    for (std::size_t i = 0; i < 3; ++i) {
        const jage::schema::Vec3 moved{presented[i].at.x - own[i].at.x, presented[i].at.y - own[i].at.y, presented[i].at.z - own[i].at.z};
        std::printf("    %s: moved %.3f %.3f %.3f, looks %.3f %.3f %.3f\n", names[i], static_cast<double>(moved.x), static_cast<double>(moved.y), static_cast<double>(moved.z),
                    static_cast<double>(presented[i].forward.x), static_cast<double>(presented[i].forward.y), static_cast<double>(presented[i].forward.z));
        JAGE_CHECK(close_to(moved, {0.5f, 0.25f, 0}) && close_to(own[i].forward, {0, 0, -1}) && close_to(presented[i].forward, {-1, 0, 0}));
    }
    renderer.set_presentation_source({});
    const std::array<Drawn, 3> back = drawn();
    for (std::size_t i = 0; i < 3; ++i) JAGE_CHECK(close_to(back[i].at, own[i].at) && close_to(back[i].forward, own[i].forward));
}

// A material bound to a renderer's asset after its record was written reaches the record, though the renderer did not change.
JAGE_TEST(scene, a_material_bound_after_the_record_was_written_reaches_the_record) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    std::vector<jage::ecs::Entity> cubes = store_scene(renderer, world, ts, 20, 20, error);
    constexpr std::uint64_t kAsset = 0x5eed0001u;
    renderer.bind_material(kAsset, ts.materials[0]);
    for (const jage::ecs::Entity e : cubes) world.get<rn::MeshRenderer>(e)->material = {kAsset};
    world.advance_tick();
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.render_to_image(world, settings, img, error));
    cubes = drawn_cubes(renderer, cubes);
    JAGE_CHECK(!cubes.empty() && camera_record(renderer, cubes[0])->material == ts.materials[0]);
    renderer.bind_material(kAsset, ts.materials[2]);
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    std::unordered_set<std::uint64_t> ids;
    for (const jage::ecs::Entity e : cubes) ids.insert(e.id());
    std::size_t named = 0, stale = 0;
    for (const rn::Bucket& b : renderer.buckets())
        for (std::uint32_t k = 0; k < b.instance_count; ++k) {
            if (!ids.contains(renderer.drawn_entity(b, k))) continue;
            const std::uint32_t m = renderer.drawn_record(b, k).material;
            if (m == ts.materials[2] && b.material == m) ++named; else ++stale;
        }
    std::printf("    rebound: %zu records name the new material, %zu the old\n", named, stale);
    JAGE_CHECK(named >= cubes.size() && stale == 0);
}

JAGE_TEST(scene, placing_changing_and_removing_material_slots_visit_the_parts_linearly) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    const bool built = rn::build_test_scene(renderer, world, ts, error);
    JAGE_CHECK(built);
    if (!built) return;
    const auto plane = ts.entities[0];
    const auto glass = world.get_read<rn::MeshRenderer>(ts.entities[7])->material;
    world.get<jage::scene::Transform>(plane)->position = {0, 0.2f, -2};
    world.get<jage::scene::Transform>(plane)->scale = {0.002f, 0.002f, 0.002f};
    constexpr std::uint32_t kSlots = 4096;
    auto* mr = world.get<rn::MeshRenderer>(plane);
    for (std::uint32_t i = 0; i < kSlots; ++i) mr->materials.push_back(mr->material);
    mr->materials[1].id = 0;
    const auto settings = rn::test_scene_settings();
    std::vector<std::uint8_t> image;
    auto frame = [&](const char* step, std::uint32_t expected, bool transparent) {
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, settings, image, error));
        const auto visits = jage::core::latest_value("cull-part-visits", true);
        std::uint32_t drawn = 0;
        for (const rn::Bucket& b : renderer.buckets())
            for (std::uint32_t i = 0; i < b.instance_count; ++i) if (renderer.drawn_entity(b, i) == plane.id()) ++drawn;
        const auto& cull = rn::StoreRangeTest::cull(renderer);
        std::uint32_t linked = 0, cpu = 0, counted = 0;
        for (std::size_t i = 0; i < cull.sources.size(); ++i) {
            const auto& source = cull.sources[i];
            if (source.entity != plane.id() || source.part0 >= cull.sources.size()) continue;
            const auto& root = cull.sources[source.part0];
            if (root.entity == plane.id() && root.part == 0) ++linked;
            if (source.part == 0) counted = cull.parts[source.part0].cpu;
            if ((cull.records[i].flags & rn::cull::kCpuList) != 0) ++cpu;
        }
        std::printf("    %s: %u parts drawn, %u linked to slot zero, %u CPU, %lld part visits, %u casters visited\n",
                    step, drawn, linked, cpu, static_cast<long long>(visits), renderer.stats().casters_visited);
        JAGE_CHECK(drawn == expected && linked == expected);
        JAGE_CHECK(cpu == counted && cpu == (transparent ? expected : 0u));
        JAGE_CHECK(visits >= 0 && visits <= 4 * kSlots);
        return visits;
    };
    const auto placed = frame("place", kSlots - 1, false);
    JAGE_CHECK(placed >= kSlots - 1);
    world.get<rn::MeshRenderer>(plane)->materials[kSlots - 1] = glass;
    const auto changed = frame("last slot transparent", kSlots - 1, true);
    JAGE_CHECK(changed >= kSlots - 1);
    mr = world.get<rn::MeshRenderer>(plane);
    for (std::uint32_t i = 2; i < kSlots; ++i) mr->materials[i].id = 0;
    const auto removed = frame("remove", 1, false);
    JAGE_CHECK(removed >= kSlots - 2);
}

// Finding a part's primitive 0 is linear in a renderer's material slots: one renderer of 40000 slots costs a frame what 40000 renderers do.
JAGE_TEST(scene, a_renderer_with_many_material_slots_costs_what_as_many_renderers_cost) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    constexpr int kSlots = 40000;
    auto frame_ms = [&](bool one) {
        jage::ecs::World world;
        rn::TestScene ts;
        const bool built = rn::build_test_scene(renderer, world, ts, error);
        JAGE_CHECK(built);
        if (!built) return 0.0;
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const rn::MeshRenderer like = *world.get_read<rn::MeshRenderer>(ts.entities[0]);
        for (int k = 0; k < (one ? 1 : kSlots); ++k) {
            const jage::ecs::Entity e = world.create(types);
            world.get<jage::scene::Transform>(e)->position = {0, 0.2f, -2};
            world.get<jage::scene::Transform>(e)->scale = {0.002f, 0.002f, 0.002f};  // under a pixel: 40000 planes' fragments are no part of the frame
            rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
            *mr = like;
            if (one) for (int m = 0; m < kSlots; ++m) mr->materials.push_back(like.material);
        }
        world.advance_tick();
        const rn::RenderSettings settings = rn::test_scene_settings();
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
        const auto visits = jage::core::latest_value("cull-part-visits", true);
        std::printf("    %d renderers, %d slots: %lld part visits on entry\n", one ? 1 : kSlots, kSlots, static_cast<long long>(visits));
        JAGE_CHECK(visits >= kSlots && visits <= 4 * kSlots);
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
        double best = 1e9;
        for (int f = 0; f < 3; ++f) {
            const auto t0 = std::chrono::steady_clock::now();
            JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
            best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        }
        const auto device = sh.device->frame_stats();
        const auto& stats = renderer.stats();
        std::printf("    %d renderers, %d slots: %u device draws, %u command lists, %llu store bytes, %u caster visits\n",
                    one ? 1 : kSlots, kSlots, device.draws, device.command_lists, static_cast<unsigned long long>(stats.store_bytes), stats.casters_visited);
        JAGE_CHECK(stats.casters_visited < kSlots && stats.store_bytes == 0);
        // the camera's entries as the cull stage made them, the GPU stage's read back (manual 15, "Cull stage")
        std::uint64_t entries = 0;
        std::vector<std::uint32_t> lists;
        JAGE_CHECK(renderer.cull_lists(lists, error));
        for (std::size_t at = 0; at + 4 <= lists.size(); at += 4 + 2 * static_cast<std::size_t>(lists[at + 2])) if (lists[at] == 0) entries += lists[at + 2];
        JAGE_CHECK(entries >= kSlots);
        return best;
    };
    (void)jage::test::timing_holds("one renderer of 40000 slots against 40000 renderers", "at most 1.5 x + 2 ms", [&] {
        const double one = frame_ms(true), many = frame_ms(false);
        char text[128];
        std::snprintf(text, sizeof text, "one renderer %.1f ms a frame, %d renderers %.1f ms", one, kSlots, many);
        return jage::test::TimingMeasure{one <= many * 1.5 + 2, text};
    });
}

// The camera culls and fills its visible lists in fixed chunks on the job system: one worker and four give the same buckets, lists and frame.
JAGE_TEST(scene, one_worker_and_four_build_the_same_camera_buckets_and_lists) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    std::vector<rn::MeshRenderer> kinds;
    for (const jage::ecs::Entity e : ts.entities) if (const rn::MeshRenderer* mr = world.get_read<rn::MeshRenderer>(e)) kinds.push_back(*mr);
    JAGE_CHECK(kinds.size() > 1);
    for (int x = 0; x < 48; ++x) for (int z = 0; z < 48; ++z) {
        const jage::ecs::Entity e = world.create(types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = {static_cast<float>(x) * 1.5f - 36, 0.2f, static_cast<float>(z) * -1.5f + 4};
        t->scale = {0.4f, 0.4f, 0.4f};
        *world.get<rn::MeshRenderer>(e) = kinds[static_cast<std::size_t>(x * 48 + z) % kinds.size()];  // every chunk holds several buckets
    }
    world.advance_tick();
    const rn::RenderSettings settings = rn::test_scene_settings();
    struct Frame { std::vector<std::uint8_t> image; rn::RenderStats stats; std::vector<std::array<std::uint32_t, 8>> buckets; std::vector<std::array<std::uint32_t, 2>> lists; };
    // each render starts from an empty sun cache: the lists hold the shadow casters, and the second run would otherwise keep the static tiles the first one drew
    const auto render = [&](std::vector<std::uint8_t>& image) { renderer.empty_sun_shadow_cache(); return renderer.render_to_image(world, settings, image, error); };
    auto draw = [&](Frame& f) {
        JAGE_CHECK(render(f.image) && render(f.image));
        f.stats = renderer.stats();
        for (const rn::Bucket& b : renderer.buckets()) f.buckets.push_back({b.program, b.outline ? 1u : 0u, b.window, b.mesh, b.lod, b.material, b.first_instance, std::bit_cast<std::uint32_t>(b.depth)});
        f.lists = renderer.visible();
    };
    struct Restore { bool was = jage::jobs::started(); ~Restore() { if (was && !jage::jobs::started()) jage::jobs::start(); if (!was && jage::jobs::started()) jage::jobs::stop(); } } restore;
    if (jage::jobs::started()) jage::jobs::stop();
    Frame one, four;
    draw(one);
    jage::jobs::start(4);
    JAGE_CHECK(jage::jobs::worker_count() == 4);
    draw(four);
    jage::jobs::stop();
    std::printf("    %u visible, %u draws, %zu list entries\n", one.stats.visible, one.stats.draws, one.lists.size());
    JAGE_CHECK(one.stats.visible > 1024 && one.stats.visible == four.stats.visible && one.stats.draws == four.stats.draws && one.stats.box_culled == four.stats.box_culled && one.stats.lod_histogram == four.stats.lod_histogram);
    JAGE_CHECK(one.buckets == four.buckets && one.lists == four.lists);
    JAGE_CHECK(!one.image.empty() && one.image == four.image);
}

// The camera culls a renderer by its world box: a long strip of the ground plane behind the camera, whose sphere reaches into the view, draws nothing.
JAGE_TEST(scene, an_instance_whose_sphere_meets_the_view_but_whose_box_does_not_is_culled) {
    Shared& sh = shared<kScene>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> before, after;
    JAGE_CHECK(renderer.render_to_image(world, settings, before, error) && renderer.render_to_image(world, settings, before, error));
    const rn::RenderStats was = renderer.stats();
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity e = world.create(types);
    jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
    t->position = {0, 2.2f, 8.5f};  // two metres behind the camera at (0, 2.2, 6.5), across its view
    t->scale = {8, 0.1f, 0.1f};  // inside the scene's reach: the cascades' far end stays
    rn::MeshRenderer strip = *world.get_read<rn::MeshRenderer>(ts.entities[0]);
    strip.shadow_casting_mode = rn::ShadowCastingMode::Off;
    *world.get<rn::MeshRenderer>(e) = strip;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, after, error));
    JAGE_CHECK(renderer.stats().box_culled == was.box_culled + 1 && renderer.stats().visible == was.visible);
    JAGE_CHECK(before == after);
}

// RenderStats::shadow_triangles: a cube added to the scene adds its 12 triangles once for each shadow view that draws it.
JAGE_TEST(shadows, the_shadow_triangles_count_each_view_that_draws_a_caster) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.cull_stage = rn::CullStage::Cpu;  // the GPU stage's counts arrive frames late; test_cull holds both stages alike
    settings.sun_shadow_cache = settings.local_shadow_cache = false;  // every view draws every frame
    std::vector<std::uint8_t> frame;
    JAGE_CHECK(renderer.render_to_image(world, settings, frame, error) && renderer.render_to_image(world, settings, frame, error));
    const rn::RenderStats before = renderer.stats();
    JAGE_CHECK(before.shadow_triangles > 0);
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity e = world.create(types);
    jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
    t->position = renderer.shadow_views()[0].sphere_centre;
    t->scale = {0.05f, 0.05f, 0.05f};
    *world.get<rn::MeshRenderer>(e) = *world.get_read<rn::MeshRenderer>(ts.entities[1]);  // the first cube of the row
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, frame, error));
    const rn::RenderStats after = renderer.stats();
    const std::uint64_t added = after.shadow_triangles - before.shadow_triangles, casters = after.shadow_casters - before.shadow_casters;
    JAGE_CHECK(casters >= 1 && added == casters * 12);
}

JAGE_TEST(shadows, casters_that_never_clip_draw_through_the_depth_stage_and_alpha_clip_keeps_its_clips) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.cull_stage = rn::CullStage::Cpu;  // this frame's counts
    settings.sun_shadow_cache = settings.local_shadow_cache = false;  // every view draws its casters
    std::vector<std::uint8_t> frame;
    JAGE_CHECK(renderer.render_to_image(world, settings, frame, error));
    const rn::RenderStats st = renderer.stats();
    // the opaque row draws without clips; the alpha clip material and the toon outline keep the clipping stage
    JAGE_CHECK(st.shadow_depth_draws > 0 && st.shadow_depth_draws < st.shadow_draws);
}

// The sun's filter is the light's soft shadow quality (a hard light the low one), and its levels' receiver bias one texel whatever the filter.
JAGE_TEST(shadows, the_filter_is_the_lights_urp_quality_and_the_level_bias_one_texel) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    rn::RenderSettings s = rn::test_scene_settings();
    s.debug_view = 1;  // the shadow term
    s.shadow_filter = 3;
    // the share of penumbra pixels at a light's filter
    auto penumbra = [&](std::uint32_t quality, bool soft, std::uint32_t& filter) {
        rn::Light* sun = world.get<rn::Light>(ts.sun);
        sun->soft_shadow_quality = quality; sun->soft_shadows = soft;
        world.advance_tick();
        std::vector<std::uint8_t> px;
        JAGE_CHECK(renderer.render_to_image(world, s, px, error));
        filter = renderer.shadow_views().empty() ? 99u : renderer.shadow_views()[0].filter;
        std::size_t n = 0;
        for (std::size_t i = 0; i < px.size(); i += 4) if (px[i] > 24 && px[i] < 232) ++n;
        return n;
    };
    std::uint32_t high_f = 0, low_f = 0, hard_f = 0;
    const std::size_t high = penumbra(0, true, high_f), low = penumbra(1, true, low_f), hard = penumbra(3, false, hard_f);
    std::printf("    penumbra pixels: pipeline high %zu, light low %zu, hard %zu\n", high, low, hard);
    JAGE_CHECK(high_f == 3 && low_f == 1 && hard_f == 1);  // a hard light takes the low filter
    JAGE_CHECK(high > low && low == hard && hard > 0);
    // the receiver's bias: one texel of the level whatever the filter
    const rn::ShadowView& v = renderer.shadow_views()[0];
    JAGE_CHECK(v.depth_bias == rn::kShadowReceiverBiasTexels * v.texel_world);
}

// A thin slab on a floor under a point light at a grazing angle: with a depth and normal bias alone its shadow breaks into stripes, one per face texel row.
JAGE_TEST(shadows, a_thin_casters_shadow_under_a_grazing_point_light_has_no_stripes) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    const std::uint32_t plane = renderer.meshes().add_primitive("test/grazing-floor", rn::make_plane(60, 1));
    const std::uint32_t cube = renderer.meshes().add_primitive("test/grazing-slab", rn::make_cube(1));
    rn::GpuMaterial m;
    m.sampler = renderer.textures().sampler();
    m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.5f;
    const std::uint32_t material = renderer.materials().add("test/grazing-floor", m, "Lit", false, false);
    const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    std::uint64_t next_id = 480001;
    auto place = [&](std::uint32_t mesh, const jage::schema::Vec3& position, const jage::schema::Vec3& scale) {
        const jage::ecs::Entity e = world.create(mesh_types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = position; t->scale = scale;
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++;
        renderer.bind_mesh(mr->mesh.id, mesh);
        renderer.bind_material(mr->material.id, material);
    };
    // the floor, and a slab 11 cm proud of it that starts 4 m beside the light
    place(plane, {0, 0, 0}, {1, 1, 1});
    place(cube, {7.25f, 0.05f, 1.5f}, {6.5f, 0.12f, 1.6f});
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity lamp = world.create(light_types);
    world.get<jage::scene::Transform>(lamp)->position = {0, 2.6f, 0};
    rn::Light* l = world.get<rn::Light>(lamp);
    l->kind = rn::LightKind::Point; rn::set_reference_intensity(*l, 30); l->range = 14; l->shadows = true;
    // the camera straight down on the floor 0.3 to 12.7 m beside the light
    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    jage::scene::Transform* eye = world.get<jage::scene::Transform>(world.create(cam_types));
    eye->position = {6.5f, 6, 0};
    eye->rotation = {-0.70710678f, 0, 0, 0.70710678f};
    world.advance_tick();
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 640; s.height = 360;
    s.shadow_atlas = 4096;  // point faces 512
    s.debug_view = 8;       // the first three lights' shadow terms as rgb
    // pixels where the light's shadow term turns around along the image row by 16 levels or more: a stripe's flank
    auto stripes = [&]() {
        std::vector<std::uint8_t> px;
        JAGE_CHECK(renderer.render_to_image(world, s, px, error));
        std::size_t n = 0;
        for (std::uint32_t y = 0; y < s.height; ++y)
            for (std::uint32_t x = 1; x + 1 < s.width; ++x) {
                const int a = px[(y * s.width + x - 1) * 4], b = px[(y * s.width + x) * 4], c = px[(y * s.width + x + 1) * 4];
                if ((b - a >= 16 && b - c >= 16) || (a - b >= 16 && c - b >= 16)) ++n;
            }
        return n;
    };
    const std::size_t flanks = stripes();
    std::printf("    stripe flanks in the slab's shadow: %zu\n", flanks);
    JAGE_CHECK(flanks < 8);  // the receiver's plane per filter texel leaves no stripes
}

// Every view's receiver bias is one of its own texels (a spot's and a point face's per metre of the receiver's depth); no setting changes it.
JAGE_TEST(shadows, every_view_takes_a_receiver_bias_of_one_of_its_own_texels) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    for (const std::uint32_t pcf : {0u, 2u, 3u}) {
        rn::RenderSettings s = rn::test_scene_settings();
        s.shadow_filter = pcf;
        std::vector<std::uint8_t> px;
        JAGE_CHECK(renderer.render_to_image(world, s, px, error));
        const rn::Light& spot = *world.get<rn::Light>(ts.spot);
        bool level = false, spot_view = false, point_view = false;
        for (const rn::ShadowView& v : renderer.shadow_views()) {
            if (v.kind == 0) { level = true; JAGE_CHECK(near(v.depth_bias, v.texel_world, 1e-6f)); }
            if (v.kind == 2) { spot_view = true; JAGE_CHECK(near(v.depth_bias, 2 * std::tan(spot.spot_angle * 3.14159265f / 360) / static_cast<float>(v.size), 1e-6f)); }
            if (v.kind == 1) { point_view = true; JAGE_CHECK(near(v.depth_bias, v.texel_world, 1e-6f) && v.texel_world > 2.0f / static_cast<float>(v.size)); }  // a face texel inside its guard band
        }
        JAGE_CHECK(level && spot_view && point_view);
    }
}

// ---- shadow stability, holes and edges (manual 15, "Shadow stability and holes") -------------------------------

namespace {
// A floor under a low sun, a closed cube, a single-sided plane and a 2 cm slab, seen straight down at 1/64 m a pixel.
struct ShadowFloorScene {
    static constexpr std::uint32_t kWidth = 640, kHeight = 360;
    static constexpr float kPixel = 1.0f / 64;
    struct Caster { sc::Vec3 centre, half; float yaw; };
    jage::ecs::World world;
    jage::ecs::Entity camera, floor;
    sc::Vec3 sun{};
    float offset = 0, lift = 0, height = 0, pixel = kPixel, sun_pitch = -28, sun_yaw = 63;  // the scene `offset` out on x and z and `lift` up
    bool lamp_only = false, lamp_soft = true;  // a point light at `lamp` instead of the sun
    float tile = 0;                             // the floor's tile size, 0 one plane
    sc::Vec3 lamp{0.2f, 1.4f, 0.1f};
    float lamp_range = 3;
    jage::ecs::Entity light_entity;
    std::uint32_t material = 0;
    std::uint64_t next_id = 565001;
    std::vector<Caster> casters;
    std::vector<Caster> only;  // these casters instead of the scene's four
    std::vector<jage::ecs::Entity> caster_entities;
    jage::ecs::Entity place(rn::Renderer& renderer, std::uint32_t mesh, const sc::Vec3& position, float yaw, const sc::Vec3& scale) {
        const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e = world.create(mesh_types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = {position.x + offset, position.y + lift, position.z + offset}; t->rotation = {0, std::sin(yaw / 2), 0, std::cos(yaw / 2)}; t->scale = scale;
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++;
        renderer.bind_mesh(mr->mesh.id, mesh);
        renderer.bind_material(mr->material.id, material);
        return e;
    }
    // where a position relative to the scene's origin stands once its float transform holds it, relative to that origin again
    [[nodiscard]] sc::Vec3 realised(const sc::Vec3& p) const {
        const sc::Vec3 w{p.x + offset, p.y + lift, p.z + offset};
        return {static_cast<float>(static_cast<double>(w.x) - static_cast<double>(offset)), static_cast<float>(static_cast<double>(w.y) - static_cast<double>(lift)), static_cast<float>(static_cast<double>(w.z) - static_cast<double>(offset))};
    }
    bool build(rn::Renderer& renderer, float at, float up = 0) {
        offset = at;
        lift = up;
        const std::uint32_t plane = renderer.meshes().add_primitive("test/shadow-floor", rn::make_plane(1, 1));
        const std::uint32_t cube = renderer.meshes().add_primitive("test/shadow-caster", rn::make_cube(1));
        rn::GpuMaterial m;
        m.sampler = renderer.textures().sampler();
        m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.6f;
        material = renderer.materials().add("test/shadow-floor", m, "Lit", false, false);
        floor = place(renderer, plane, {0, 0, 0}, 0, tile > 0 ? sc::Vec3{tile, 1, tile} : sc::Vec3{40, 1, 40});
        // a floor of tiles: their shared edges run through the shadows
        for (int k = 0; tile > 0 && k < 144; ++k) if (k != 78) place(renderer, plane, {(static_cast<float>(k % 12) - 6) * tile, 0, (static_cast<float>(k / 12) - 6) * tile}, 0, {tile, 1, tile});
        // a closed cube, a single-sided plane, a 2 cm slab and a 6 cm cube
        casters = {{{-1.25f, 0.75f, 0.5f}, {0.25f, 0.25f, 0.25f}, 0.35f}, {{0.75f, 0.375f, -1.0f}, {0.375f, 0, 0.375f}, 0.35f}, {{0.75f, 0.0625f, 1.25f}, {0.375f, 0.01f, 0.375f}, 0.35f}, {{-0.25f, 0.03f, -0.5f}, {0.03f, 0.03f, 0.03f}, 0.35f}};
        // two thin bars whose shadows cross the lamp's cube face seams, one along x and one along the diagonal
        if (lamp_only) { casters.push_back({{lamp.x + 1.4f, 0.6f, lamp.z - 0.6f}, {0.8f, 0.02f, 0.15f}, 0}); casters.push_back({{lamp.x - 1.0f, 0.7f, lamp.z - 1.0f}, {0.8f, 0.02f, 0.15f}, -0.785398f}); }
        if (!only.empty()) casters = only;
        for (Caster& c : casters) c.centre = realised(c.centre);
        lamp = realised(lamp);
        for (const Caster& c : casters) caster_entities.push_back(c.half.y == 0 ? place(renderer, plane, c.centre, c.yaw, {2 * c.half.x, 1, 2 * c.half.z}) : place(renderer, cube, c.centre, c.yaw, {2 * c.half.x, 2 * c.half.y, 2 * c.half.z}));
        const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity l = world.create(light_types);
        light_entity = l;
        world.get<jage::scene::Transform>(l)->rotation = rn::quat_from_euler_degrees(sun_pitch, sun_yaw, 0);
        rn::Light* light = world.get<rn::Light>(l);
        light->kind = rn::LightKind::Directional; rn::set_reference_intensity(*light, 2); light->shadows = true;
        if (lamp_only) {
            world.get<jage::scene::Transform>(l)->position = {lamp.x + offset, lamp.y + lift, lamp.z + offset};
            light->kind = rn::LightKind::Point; light->range = lamp_range; rn::set_reference_intensity(*light, 4); light->soft_shadows = lamp_soft;
        }
        sun = rn::rotate(world.get_read<jage::scene::Transform>(l)->rotation, {0, 0, -1});
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        camera = world.create(cam_types);
        const float nominal = kPixel * static_cast<float>(kHeight) / (2 * std::tan(30.0f * 3.14159265f / 180));
        height = realised({0, nominal, 0}).y;
        pixel = kPixel * height / nominal;  // a lifted camera's float height scales the floor's pixel
        outline_shadows();
        move(0);
        return true;
    }
    // the camera k steps of whole floor pixels along x: one pixel, or the float's step where that is larger (4 at 1000 km)
    int step = 1, stride = 1;  // stride: the fewest pixels a step takes
    [[nodiscard]] int shift(int k) const noexcept { return k * step; }
    void move(int k) {
        jage::scene::Transform* t = world.get<jage::scene::Transform>(camera);
        step = std::max(stride, static_cast<int>(std::lround((std::nextafter(offset, 2 * offset + 1) - offset) / kPixel)));
        t->position = {offset + static_cast<float>(shift(k)) * kPixel, height + lift, offset};
        JAGE_CHECK(static_cast<double>(t->position.x) - static_cast<double>(offset) == static_cast<double>(shift(k)) * static_cast<double>(kPixel));
        t->rotation = {-0.70710678f, 0, 0, 0.70710678f};
        world.advance_tick();
    }
    // a camera at eye (relative to the scene's origin) turned by yaw and pitch in degrees; where it stands
    sc::Vec3 pose(const sc::Vec3& eye, float yaw, float pitch) {
        jage::scene::Transform* t = world.get<jage::scene::Transform>(camera);
        t->position = {eye.x + offset, eye.y + lift, eye.z + offset};
        t->rotation = rn::quat_from_euler_degrees(pitch, yaw, 0);
        world.advance_tick();
        return realised(eye);
    }
    // the floor point seen through pixel (x, y) of that camera (false: the ray misses the floor)
    [[nodiscard]] static bool floor_hit(const sc::Vec3& eye, float yaw, float pitch, std::uint32_t x, std::uint32_t y, std::array<float, 2>& f) {
        const float th = std::tan(30.0f * 3.14159265f / 180), aspect = static_cast<float>(kWidth) / static_cast<float>(kHeight);
        const sc::Vec3 local{(2 * (static_cast<float>(x) + 0.5f) / static_cast<float>(kWidth) - 1) * th * aspect, (1 - 2 * (static_cast<float>(y) + 0.5f) / static_cast<float>(kHeight)) * th, -1};
        const sc::Vec3 d = rn::rotate(rn::quat_from_euler_degrees(pitch, yaw, 0), local);
        if (d.y > -1e-4f) return false;
        const float t = -eye.y / d.y;
        f = {eye.x + d.x * t, eye.z + d.z * t};
        return true;
    }
    // the floor point under pixel (x, y) of the camera at step k, relative to the scene's origin
    [[nodiscard]] std::array<float, 2> floor_point(std::uint32_t x, std::uint32_t y, int k) const {
        if (lift != 0) return {(static_cast<float>(x) + 0.5f - static_cast<float>(kWidth) / 2) * pixel + static_cast<float>(k) * kPixel, (static_cast<float>(y) + 0.5f - static_cast<float>(kHeight) / 2) * pixel};
        return {(static_cast<float>(x) + 0.5f - static_cast<float>(kWidth) / 2 + static_cast<float>(k)) * kPixel, (static_cast<float>(y) + 0.5f - static_cast<float>(kHeight) / 2) * kPixel};
    }
    // whether the ray to a floor point passes through a caster's box (the floor point is hidden or shadowed by the caster's own sides)
    [[nodiscard]] bool hidden(const std::array<float, 2>& f, int k) const { return hidden_from(f, {static_cast<float>(k) * kPixel, height, 0}); }
    [[nodiscard]] bool hidden_from(const std::array<float, 2>& f, const sc::Vec3& eye) const {
        for (const Caster& c : casters) {
            const float cs = std::cos(c.yaw), sn = std::sin(c.yaw);
            float t0 = 0, t1 = 1;
            const sc::Vec3 d{f[0] - eye.x, -eye.y, f[1] - eye.z};
            const sc::Vec3 o{eye.x - c.centre.x, eye.y - c.centre.y, eye.z - c.centre.z};
            const float ox = o.x * cs - o.z * sn, oz = o.x * sn + o.z * cs, dx = d.x * cs - d.z * sn, dz = d.x * sn + d.z * cs;
            const float lo[3] = {ox, o.y, oz}, dir[3] = {dx, d.y, dz}, half[3] = {c.half.x + 0.02f, c.half.y + 0.02f, c.half.z + 0.02f};
            bool hit = true;
            for (int a = 0; a < 3 && hit; ++a) {
                if (std::fabs(dir[a]) < 1e-9f) { hit = std::fabs(lo[a]) <= half[a]; continue; }
                float ta = (-half[a] - lo[a]) / dir[a], tb = (half[a] - lo[a]) / dir[a];
                if (ta > tb) std::swap(ta, tb);
                t0 = std::max(t0, ta); t1 = std::min(t1, tb);
                hit = t0 <= t1;
            }
            if (hit) return true;
        }
        return false;
    }
    // a floor point (relative to the scene's origin) relative to the renderer's render origin, in double
    [[nodiscard]] sc::Vec3 relative(const rn::Renderer& r, const std::array<float, 2>& f) const {
        return {static_cast<float>(static_cast<double>(f[0]) + static_cast<double>(offset) - static_cast<double>(r.render_origin().x)), static_cast<float>(static_cast<double>(lift) - static_cast<double>(r.render_origin().y)),
                static_cast<float>(static_cast<double>(f[1]) + static_cast<double>(offset) - static_cast<double>(r.render_origin().z))};
    }
    // whether the segment from a to b passes through a caster's box grown by `grow` (negative: shrunk)
    [[nodiscard]] bool segment_hits(const sc::Vec3& a, const sc::Vec3& b, float grow) const {
        for (const Caster& c : casters) {
            const float cs = std::cos(c.yaw), sn = std::sin(c.yaw);
            const sc::Vec3 d{b.x - a.x, b.y - a.y, b.z - a.z}, o{a.x - c.centre.x, a.y - c.centre.y, a.z - c.centre.z};
            const float lo[3] = {o.x * cs - o.z * sn, o.y, o.x * sn + o.z * cs}, dir[3] = {d.x * cs - d.z * sn, d.y, d.x * sn + d.z * cs};
            const float half[3] = {c.half.x + grow, c.half.y + grow, c.half.z + grow};
            if (half[0] <= 0 || half[2] <= 0) continue;
            float t0 = 0, t1 = 1;
            bool hit = true;
            for (int k = 0; k < 3 && hit; ++k) {
                if (std::fabs(dir[k]) < 1e-9f) { hit = std::fabs(lo[k]) <= std::max(half[k], 0.0f); continue; }
                float ta = (-std::max(half[k], 0.0f) - lo[k]) / dir[k], tb = (std::max(half[k], 0.0f) - lo[k]) / dir[k];
                if (ta > tb) std::swap(ta, tb);
                t0 = std::max(t0, ta); t1 = std::min(t1, tb);
                hit = t0 <= t1;
            }
            if (hit) return true;
        }
        return false;
    }
    std::vector<std::vector<std::array<float, 2>>> shadows;  // each caster's analytic shadow on the floor, counter-clockwise
    void outline_shadows() {
        shadows.clear();
        for (const Caster& c : casters) {
            std::vector<std::array<float, 2>> pts;
            const float cs = std::cos(c.yaw), sn = std::sin(c.yaw);
            for (int k = 0; k < 8; ++k) {
                const sc::Vec3 l{(k & 1) ? c.half.x : -c.half.x, (k & 2) ? c.half.y : -c.half.y, (k & 4) ? c.half.z : -c.half.z};
                const sc::Vec3 p{c.centre.x + l.x * cs + l.z * sn, c.centre.y + l.y, c.centre.z - l.x * sn + l.z * cs};
                const float t = -p.y / sun.y;
                pts.push_back({p.x + sun.x * t, p.z + sun.z * t});
            }
            std::sort(pts.begin(), pts.end());
            auto turn = [](const std::array<float, 2>& o, const std::array<float, 2>& a, const std::array<float, 2>& b) { return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0]); };
            std::vector<std::array<float, 2>> hull(2 * pts.size());
            std::size_t n = 0;
            for (std::size_t i = 0; i < pts.size(); ++i) { while (n >= 2 && turn(hull[n - 2], hull[n - 1], pts[i]) <= 0) --n; hull[n++] = pts[i]; }
            for (std::size_t i = pts.size() - 1, t = n + 1; i > 0; --i) { while (n >= t && turn(hull[n - 2], hull[n - 1], pts[i - 1]) <= 0) --n; hull[n++] = pts[i - 1]; }
            hull.resize(n - 1);
            shadows.push_back(std::move(hull));
        }
    }
    // how deep a floor point lies inside a caster's analytic shadow (negative: outside), the deepest over the casters
    [[nodiscard]] float shadow_depth(const std::array<float, 2>& f) const {
        float best = -1e9f;
        for (const std::vector<std::array<float, 2>>& hull : shadows) {
            float d = 1e9f;
            for (std::size_t i = 0; i < hull.size(); ++i) {
                const auto& a = hull[i]; const auto& b = hull[(i + 1) % hull.size()];
                const float ex = b[0] - a[0], ez = b[1] - a[1];
                d = std::min(d, (ex * (f[1] - a[1]) - ez * (f[0] - a[0])) / std::sqrt(ex * ex + ez * ez));
            }
            best = std::max(best, d);
        }
        return best;
    }
};

struct ShadowFloorCounts { std::size_t floor = 0, changed = 0, inside = 0, lit_inside = 0; float largest_change = 0; };

// Over eight one-pixel camera steps: floor points whose term changes by over 0.1, points over 0.1 deeper than `margin` in a shadow.
ShadowFloorCounts shadow_floor_counts(rn::Renderer& renderer, ShadowFloorScene& scene, const rn::RenderSettings& s, float margin) {
    ShadowFloorCounts n;
    std::vector<float> first, frame;
    std::string error;
    for (int k = 0; k <= 8; ++k) {
        scene.move(k);
        const int sk = scene.shift(k);
        JAGE_CHECK(renderer.render_to_float(scene.world, s, frame, error));
        if (frame.size() != static_cast<std::size_t>(ShadowFloorScene::kWidth) * ShadowFloorScene::kHeight * 4) return n;
        for (std::uint32_t y = 8; y + 8 < ShadowFloorScene::kHeight; ++y)
            for (std::uint32_t x = 8; x + 40 < ShadowFloorScene::kWidth; ++x) {
                const std::array<float, 2> f = scene.floor_point(x, y, sk);
                if (scene.hidden(f, sk)) continue;
                const float term = frame[(static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + x) * 4];
                if (scene.shadow_depth(f) > margin) { ++n.inside; if (term > 0.1f) ++n.lit_inside; }
                if (k == 0) { ++n.floor; continue; }
                const float was = first[(static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + x + static_cast<std::uint32_t>(sk)) * 4];
                n.largest_change = std::max(n.largest_change, std::fabs(term - was));
                if (std::fabs(term - was) > 0.1f) ++n.changed;
            }
        if (k == 0) first = frame;
    }
    return n;
}
// The filter's reach on the floor at a point in world space: the widest of the levels it reads (its own and, from 0.87 of its radius from the camera, the next).
float shadow_floor_margin(const std::vector<rn::ShadowView>& views, const sc::Vec3& p, float sin_elevation, int& cascade) {  // p relative to the render origin
    cascade = -1;
    float texel = 0;
    for (std::size_t c = 0; c < views.size() && views[c].kind == 0; ++c) {
        const sc::Vec3 d{p.x - views[c].sphere_centre.x, p.y - views[c].sphere_centre.y, p.z - views[c].sphere_centre.z};
        const float r = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z) / views[c].sphere_radius;
        if (r >= 1) continue;
        if (cascade < 0) { cascade = static_cast<int>(c); texel = views[c].texel_world * (static_cast<float>(views[c].filter) + 1.5f); if (r * views[c].sphere_radius + views[c].texel_world < 0.87f * views[c].sphere_radius) break; continue; }
        texel = std::max(texel, views[c].texel_world * (static_cast<float>(views[c].filter) + 1.5f));
        break;
    }
    return texel / sin_elevation + 0.005f;
}

// Holes seen from a camera on a pose path: points over 0.1 deeper in a shadow than the filter's reach, per cascade.
struct ShadowPoseHoles { std::size_t inside = 0, lit_inside = 0; std::array<std::size_t, 4> per_cascade{}; };
ShadowPoseHoles shadow_pose_holes(rn::Renderer& renderer, ShadowFloorScene& scene, const rn::RenderSettings& s, const sc::Vec3& asked, float pitch, const std::vector<float>& yaws) {
    ShadowPoseHoles n;
    std::vector<float> frame;
    std::string error;
    const float sin_elevation = -scene.sun.y;
    for (const float yaw : yaws) {
        const sc::Vec3 eye = scene.pose(asked, yaw, pitch);
        JAGE_CHECK(renderer.render_to_float(scene.world, s, frame, error));
        if (frame.size() != static_cast<std::size_t>(ShadowFloorScene::kWidth) * ShadowFloorScene::kHeight * 4) return n;
        const std::vector<rn::ShadowView> views = renderer.shadow_views();
        const float fade_from = renderer.shadow_level_ends()[3] * 0.85f;
        for (std::uint32_t y = 0; y < ShadowFloorScene::kHeight; ++y)
            for (std::uint32_t x = 0; x < ShadowFloorScene::kWidth; ++x) {
                std::array<float, 2> f{};
                if (!ShadowFloorScene::floor_hit(eye, yaw, pitch, x, y, f) || scene.hidden_from(f, eye)) continue;
                const float dx = f[0] - eye.x, dz = f[1] - eye.z;
                if (std::sqrt(dx * dx + eye.y * eye.y + dz * dz) > fade_from) continue;
                int cascade = -1;
                const float margin = shadow_floor_margin(views, scene.relative(renderer, f), sin_elevation, cascade);
                if (cascade < 0 || scene.shadow_depth(f) <= margin) continue;
                ++n.inside;
                ++n.per_cascade[static_cast<std::size_t>(cascade)];
                if (frame[(static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + x) * 4] > 0.1f) ++n.lit_inside;
            }
    }
    return n;
}

// Seen from the straight-down camera: points over 0.1 deeper in a shadow than the filter's reach that the frame shows lit.
struct ShadowTopHoles { std::size_t inside = 0, lit_inside = 0, specks = 0; };
ShadowTopHoles shadow_top_holes(rn::Renderer& renderer, ShadowFloorScene& scene, const rn::RenderSettings& s) {
    ShadowTopHoles n;
    std::vector<float> frame;
    std::string error;
    scene.move(0);
    JAGE_CHECK(renderer.render_to_float(scene.world, s, frame, error));
    if (frame.size() != static_cast<std::size_t>(ShadowFloorScene::kWidth) * ShadowFloorScene::kHeight * 4) return n;
    const std::vector<rn::ShadowView> views = renderer.shadow_views();
    std::vector<std::uint8_t> lit(static_cast<std::size_t>(ShadowFloorScene::kWidth) * ShadowFloorScene::kHeight, 0);
    for (std::uint32_t y = 0; y < ShadowFloorScene::kHeight; ++y)
        for (std::uint32_t x = 0; x < ShadowFloorScene::kWidth; ++x) {
            const std::array<float, 2> f = scene.floor_point(x, y, 0);
            if (scene.hidden(f, 0)) continue;
            int cascade = -1;
            const float margin = shadow_floor_margin(views, scene.relative(renderer, f), -scene.sun.y, cascade);
            const float depth = scene.shadow_depth(f);
            if (cascade < 0 || depth <= margin) continue;
            ++n.inside;
            const float term = frame[(static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + x) * 4];
            if (term <= 0.1f) continue;
            ++n.lit_inside;
            lit[static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + x] = 1;
        }
    for (std::size_t i = 0; i < lit.size(); ++i) {
        if (lit[i] != 1) continue;
        ++n.specks;
        std::vector<std::size_t> stack{i};
        lit[i] = 2;
        while (!stack.empty()) {
            const std::size_t j = stack.back(); stack.pop_back();
            const std::size_t x = j % ShadowFloorScene::kWidth, y = j / ShadowFloorScene::kWidth;
            const std::size_t next[4] = {x > 0 ? j - 1 : j, x + 1 < ShadowFloorScene::kWidth ? j + 1 : j, y > 0 ? j - ShadowFloorScene::kWidth : j, y + 1 < ShadowFloorScene::kHeight ? j + ShadowFloorScene::kWidth : j};
            for (const std::size_t k : next) if (lit[k] == 1) { lit[k] = 2; stack.push_back(k); }
        }
    }
    return n;
}

// The point light's shadow seen straight down: floor points whose whole filter footprint the casters hide from the lamp, lit in the frame.
ShadowTopHoles lamp_top_holes(rn::Renderer& renderer, ShadowFloorScene& scene, const rn::RenderSettings& s) {
    ShadowTopHoles n;
    std::vector<float> frame;
    std::string error;
    scene.move(0);
    JAGE_CHECK(renderer.render_to_float(scene.world, s, frame, error));
    if (frame.size() != static_cast<std::size_t>(ShadowFloorScene::kWidth) * ShadowFloorScene::kHeight * 4) return n;
    std::uint32_t face = 0, filter = 0;
    for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 1) { face = v.size; filter = v.filter; }
    if (face == 0) return n;
    const sc::Vec3 lamp = scene.lamp;
    for (std::uint32_t y = 0; y < ShadowFloorScene::kHeight; ++y)
        for (std::uint32_t x = 0; x < ShadowFloorScene::kWidth; ++x) {
            const std::array<float, 2> f = scene.floor_point(x, y, 0);
            if (scene.hidden(f, 0)) continue;
            const float dx = f[0] - lamp.x, dz = f[1] - lamp.z, d = std::sqrt(dx * dx + lamp.y * lamp.y + dz * dz);
            if (d > scene.lamp_range * 0.9f) continue;
            const float reach = (static_cast<float>(filter) + 2.5f) * 2 * d / static_cast<float>(face) / std::max(lamp.y / d, 0.2f) + 0.005f;
            bool deep = true;
            for (int k = 0; k < 9 && deep; ++k) {
                const sc::Vec3 q{f[0] + reach * static_cast<float>(k % 3 - 1), 0, f[1] + reach * static_cast<float>(k / 3 - 1)};
                deep = scene.segment_hits(q, lamp, -0.01f);
            }
            if (!deep) continue;
            ++n.inside;
            const float term = frame[(static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + x) * 4];
            if (term <= 0.1f) continue;
            ++n.lit_inside;
        }
    return n;
}

// The places the far tests put the scene: out on x and z, and up
struct FarPlace { float out, up; };
constexpr FarPlace kFarPlaces[] = {{0, 0}, {1000, 0}, {10000, 0}, {100000, 0}, {1000000, 0}, {0, 100000}, {0, 1000000}};
std::string far_place(const FarPlace& p) {
    char text[64];
    std::snprintf(text, sizeof text, p.up == 0 ? "%.0f m from the origin" : "%.0f m up", static_cast<double>(p.up == 0 ? p.out : p.up));
    return text;
}

rn::RenderSettings shadow_floor_settings() {
    rn::RenderSettings s;
    s.metal_quad_guard = true;
    s.width = ShadowFloorScene::kWidth; s.height = ShadowFloorScene::kHeight;
    s.msaa = 1;
    s.debug_view = 8;  // the first three lights' shadow terms as rgb: the sun's in red
    s.post = false;
    return s;
}
}  // namespace

// The main pass's float world positions moved the floor's points from 100 km: camera-relative, none moves to 1000 km.
JAGE_TEST(shadows, a_moving_camera_changes_no_floor_points_shadow_term_near_the_origin_or_far_from_it) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    for (const FarPlace& at : kFarPlaces) {
        ShadowFloorScene scene;
        JAGE_CHECK(scene.build(*sh.renderer, at.out, at.up));
        const ShadowFloorCounts n = shadow_floor_counts(*sh.renderer, scene, shadow_floor_settings(), 1e9f);
        std::printf("    %s: %zu of %zu floor points change by more than 0.1 over 8 steps of %d px, largest change %.3f\n", far_place(at).c_str(), n.changed, n.floor, scene.step, static_cast<double>(n.largest_change));
        // since the matrix product is unfused every backend measures 18 points by 0.109 at most at 1000 km out, 0 elsewhere
        JAGE_CHECK(n.floor > 100000 && n.changed <= (at.out == 1000000.0f ? 40u : 0u));
    }
}

// The normal bias inset casters (the slab vanished) and culled back faces let a single-sided plane cast from one side only.
// Seen from above and from a low turning camera (cascades 0 and 1, the blend band), to 1000 km from the origin.
JAGE_TEST(shadows, closed_single_sided_thin_and_small_casters_leave_no_lit_point_inside_their_shadow) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    std::vector<float> yaws;
    for (int k = 0; k <= 8; ++k) yaws.push_back(-100.0f + 2.5f * static_cast<float>(k));
    for (const FarPlace& at : kFarPlaces) {
        ShadowFloorScene scene;
        JAGE_CHECK(scene.build(*sh.renderer, at.out, at.up));
        const ShadowFloorCounts n = shadow_floor_counts(*sh.renderer, scene, shadow_floor_settings(), 0.06f);
        ShadowPoseHoles low = shadow_pose_holes(*sh.renderer, scene, shadow_floor_settings(), {-5.5f, 0.6f, 0.0f}, -10.0f, yaws);
        const ShadowPoseHoles farther = shadow_pose_holes(*sh.renderer, scene, shadow_floor_settings(), {-11.0f, 2.5f, 0.0f}, -14.0f, yaws);
        low.inside += farther.inside; low.lit_inside += farther.lit_inside;
        for (std::size_t c = 0; c < 4; ++c) low.per_cascade[c] += farther.per_cascade[c];
        std::printf("    %s: from above %zu of %zu points inside the shadows lit; low and turning %zu of %zu (cascades %zu, %zu, %zu, %zu)\n", far_place(at).c_str(), n.lit_inside, n.inside, low.lit_inside, low.inside, low.per_cascade[0], low.per_cascade[1], low.per_cascade[2], low.per_cascade[3]);
        JAGE_CHECK(n.inside > 20000 && n.lit_inside == 0);
        JAGE_CHECK(low.per_cascade[0] > 1000 && low.per_cascade[1] > 200 && low.lit_inside == 0);
    }
}

// A camera walking 20 m over the floor scene's casters and back scrolls the sun's cached levels both ways, columns only under a sun without an x part, rows too under
// a yawed one (manual 15, "Sun shadow cache"): against the uncached frame no floor point is more than 1/255 apart and none in a shadow lit, to 1000 km.
JAGE_TEST(shadows, a_walk_over_scrolled_sun_levels_stays_within_1_of_255_of_the_uncached_frame_with_no_hole_to_1000_km) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer uncached(*sh.device);
    std::string error;
    const bool inited = init_renderer(uncached, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    rn::RenderSettings on = shadow_floor_settings(), off = on;
    off.sun_shadow_cache = false;
    constexpr int kSteps = 40;
    // the high sun yawed nearly onto the walk turns the rows along it, so the casters enter level 0 through its rows both ways
    struct Run { FarPlace at; float sun_yaw, sun_pitch; };
    for (const Run& run : {Run{FarPlace{0, 0}, 0, -28}, Run{FarPlace{1000000, 0}, 0, -28}, Run{FarPlace{0, 0}, 80, -80}}) {
        const FarPlace& at = run.at;
        ShadowFloorScene walked, reference;
        walked.stride = reference.stride = 16;
        walked.sun_yaw = reference.sun_yaw = run.sun_yaw;  // 0: the light without an x part, the walk along x keeps the depth grid and scrolls columns only
        walked.sun_pitch = reference.sun_pitch = run.sun_pitch;
        JAGE_CHECK(walked.build(*sh.renderer, at.out, at.up) && reference.build(uncached, at.out, at.up));
        std::vector<float> a, b;
        float largest = 0;
        std::size_t points = 0, inside = 0, lit_inside = 0;
        std::uint32_t scrolled = 0, whole = 0, signs[4] = {0, 0, 0, 0};
        // over the casters (-40 to 40) and back (39 to -40), so they enter the levels from both sides
        for (int i = 0; i <= 4 * kSteps; ++i) {
            const int k = i <= 2 * kSteps ? i - kSteps : 3 * kSteps - i;
            walked.move(k);
            reference.move(k);
            JAGE_CHECK(sh.renderer->render_to_float(walked.world, on, a, error) && uncached.render_to_float(reference.world, off, b, error));
            if (i > 0) { scrolled += sh.renderer->stats().sun_shadow_views_scrolled; whole += sh.renderer->stats().sun_shadow_views_rendered; }
            if (a.size() != b.size() || a.size() != static_cast<std::size_t>(ShadowFloorScene::kWidth) * ShadowFloorScene::kHeight * 4) break;
            const std::vector<rn::ShadowView> views = sh.renderer->shadow_views();
            for (const rn::ShadowView& v : views) {
                if (v.kind != 0 || !v.scroll) continue;
                signs[0] += v.scroll_x < 0 ? 1u : 0u; signs[1] += v.scroll_x > 0 ? 1u : 0u;
                signs[2] += v.scroll_y < 0 ? 1u : 0u; signs[3] += v.scroll_y > 0 ? 1u : 0u;
            }
            for (std::uint32_t y = 0; y < ShadowFloorScene::kHeight; ++y)
                for (std::uint32_t x = 0; x < ShadowFloorScene::kWidth; ++x) {
                    const std::array<float, 2> f = walked.floor_point(x, y, walked.shift(k));
                    if (walked.hidden(f, walked.shift(k))) continue;
                    const std::size_t idx = (static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + x) * 4;
                    ++points;
                    largest = std::max(largest, std::fabs(a[idx] - b[idx]));
                    int cascade = -1;
                    const float margin = shadow_floor_margin(views, walked.relative(*sh.renderer, f), -walked.sun.y, cascade);
                    if (cascade < 0 || walked.shadow_depth(f) <= margin) continue;
                    ++inside;
                    lit_inside += a[idx] > 0.1f ? 1u : 0u;
                }
        }
        std::printf("    %s, sun yaw %.0f pitch %.0f: %d steps of %d px over the casters and back, %u levels scrolled (columns %u back and %u on, rows %u back and %u on), %u drawn whole after the first frame; %zu floor points, the largest shadow term difference from the uncached frame %.5f (%.2f / 255); %zu of %zu points inside the shadows lit\n",
                    far_place(at).c_str(), static_cast<double>(run.sun_yaw), static_cast<double>(run.sun_pitch), 4 * kSteps, walked.step, scrolled, signs[0], signs[1], signs[2], signs[3], whole, points, static_cast<double>(largest), static_cast<double>(largest) * 255, lit_inside, inside);
        JAGE_CHECK(scrolled >= static_cast<std::uint32_t>(4 * kSteps) && signs[0] > 0 && signs[1] > 0 && points > 4000000 && largest <= 1.0f / 255 && inside > (run.sun_yaw != 0 ? 40000u : 80000u) && lit_inside == 0);
        // without an x part every step keeps the depth grid: nothing draws whole; a yawed sun scrolls the rows both ways too
        JAGE_CHECK(run.sun_yaw != 0 ? signs[2] > 0 && signs[3] > 0 : whole == 0);
    }
}

// Seen straight down (the demo's top view): a grazing sun on one floor or on tiles, a hard and a soft point light across its cube face seams.
JAGE_TEST(shadows, a_straight_down_camera_sees_no_lit_point_inside_the_shadows_of_a_grazing_sun_or_a_point_light) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    struct Case { float pitch, tile; std::uint32_t pcf; };
    for (const Case& c : {Case{-13, 0, 3}, Case{-13, 0, 1}, Case{-13, 1, 3}, Case{-5, 0, 3}, Case{-5, 0, 1}}) {
        ShadowFloorScene scene;
        scene.sun_pitch = c.pitch; scene.tile = c.tile;
        JAGE_CHECK(scene.build(*sh.renderer, 0));
        // a 1.6 m block: at 5 degrees the widest filter reaches 0.4 m over the sine, the small casters' shadows hold few points deeper
        const sc::Vec3 block{2.5f, 0.25f, 1.8f};
        (void)scene.place(*sh.renderer, sh.renderer->meshes().add_primitive("test/shadow-caster", rn::make_cube(1)), block, 0, {1.6f, 0.5f, 1.6f});
        scene.casters.push_back({block, {0.8f, 0.25f, 0.8f}, 0});
        scene.outline_shadows();
        rn::RenderSettings s = shadow_floor_settings();
        s.shadow_filter = c.pcf;
        const ShadowTopHoles n = shadow_top_holes(*sh.renderer, scene, s);
        std::printf("    sun %.0f degrees, pcf %u, %s: %zu of %zu points inside the shadows lit (%zu specks)\n", static_cast<double>(-c.pitch), c.pcf, c.tile > 0 ? "1 m tiles" : "one floor", n.lit_inside, n.inside, n.specks);
        JAGE_CHECK(n.inside > 400 && n.lit_inside == 0);
    }
    for (const bool soft : {false, true}) {
        ShadowFloorScene scene;
        scene.lamp_only = true; scene.lamp_soft = soft;
        JAGE_CHECK(scene.build(*sh.renderer, 0));
        const ShadowTopHoles n = lamp_top_holes(*sh.renderer, scene, shadow_floor_settings());
        std::printf("    %s point light: %zu of %zu points inside its shadows lit\n", soft ? "soft" : "hard", n.lit_inside, n.inside);
        JAGE_CHECK(n.inside > 2000 && n.lit_inside == 0);
    }
}

// The cascades' world-space matrices lost the texel far from the origin: their caster coverage, shifted by the snapped grid, stays put to 1000 km.
JAGE_TEST(shadows, the_cascades_caster_texels_stay_put_under_a_moving_camera_up_to_1000_km_from_the_origin) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::RenderSettings s = shadow_floor_settings();
    const bool apart = sh.device->capabilities().backend == jage::rhi::Backend::D3D12 || sh.device->capabilities().backend == jage::rhi::Backend::Vulkan;
    for (const FarPlace& at : kFarPlaces) {
        ShadowFloorScene scene;
        JAGE_CHECK(scene.build(*sh.renderer, at.out, at.up));
        scene.world.get<rn::MeshRenderer>(scene.floor)->shadow_casting_mode = rn::ShadowCastingMode::Off;  // the casters alone in the map
        std::vector<float> frame, first, atlas;
        std::vector<rn::ShadowView> first_views;
        std::uint32_t size = 0;
        std::string error;
        std::size_t covered = 0, moved = 0;
        double worst_fraction = 0;
        for (int k = 0; k <= 8; ++k) {
            // steps of 1/16 m: a float's step at 1000 km
            jage::scene::Transform* t = scene.world.get<jage::scene::Transform>(scene.camera);
            t->position.x = at.out + static_cast<float>(k) * 0.0625f;
            scene.world.advance_tick();
            JAGE_CHECK(sh.renderer->render_to_float(scene.world, s, frame, error) && sh.renderer->read_shadow_atlas(atlas, size));
            const std::vector<rn::ShadowView>& views = sh.renderer->shadow_views();
            if (k == 0) { first = atlas; first_views = views; continue; }
            for (std::size_t c = 0; c < views.size() && c < first_views.size() && views[c].kind == 0; ++c) {
                const rn::ShadowView& a = first_views[c];
                const rn::ShadowView& b = views[c];
                // the shift between the two tiles' grids: the scene's origin in both, in texels
                auto texel_of = [&](const rn::ShadowView& v) {
                    const sc::Vec3 o = scene.relative(*sh.renderer, {0, 0});
                    const sc::Vec4 q = v.view_projection.transform({o.x - v.sphere_centre.x, o.y - v.sphere_centre.y, o.z - v.sphere_centre.z, 1});
                    return std::array<double, 2>{(static_cast<double>(q.x / q.w) * 0.5 + 0.5) * v.size, (0.5 - static_cast<double>(q.y / q.w) * 0.5) * v.size};
                };
                const std::array<double, 2> ta = texel_of(a), tb = texel_of(b);
                const double dx = tb[0] - ta[0], dy = tb[1] - ta[1];
                worst_fraction = std::max({worst_fraction, std::fabs(dx - std::round(dx)), std::fabs(dy - std::round(dy))});
                const int ix = static_cast<int>(std::lround(dx)), iy = static_cast<int>(std::lround(dy));
                for (int y = 16; y + 16 < static_cast<int>(a.size); ++y)
                    for (int x = 16; x + 16 < static_cast<int>(a.size); ++x) {
                        const int bx = x + ix, by = y + iy;
                        if (bx < 0 || by < 0 || bx >= static_cast<int>(b.size) || by >= static_cast<int>(b.size)) continue;
                        const float da = first[(static_cast<std::size_t>(a.y) + static_cast<std::size_t>(y)) * size + a.x + static_cast<std::size_t>(x)];
                        const float db = atlas[(static_cast<std::size_t>(b.y) + static_cast<std::size_t>(by)) * size + b.x + static_cast<std::size_t>(bx)];
                        // a caster at the far end of the depth range lies beyond every receiver, where the moving centre clips it
                        if (da < 0.995f) ++covered;
                        if ((da < 0.995f && db >= 1.0f) || (db < 0.995f && da >= 1.0f)) ++moved;
                    }
            }
        }
        std::printf("    %s: %zu of %zu covered cascade texels moved over 8 camera steps, grid shifts off whole texels by %.5f at most\n", far_place(at).c_str(), moved, covered, worst_fraction);
        // D3D12 measured 1 texel of about 303,000 at 100 and 1000 km up, Vulkan on lavapipe 2 at 100 km up, 0 elsewhere
        JAGE_CHECK(covered > 10000 && moved <= (apart && at.up != 0 ? 2u : 0u) && worst_fraction < 0.01);
    }
}

// The 100 m cascades' 3 cm texels under the narrow filter showed as steps of the shadow's edge over a screen pixel.
JAGE_TEST(shadows, the_edge_of_a_shadow_on_the_floor_shows_no_texel_steps_of_a_screen_pixel) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    ShadowFloorScene scene;
    JAGE_CHECK(scene.build(*sh.renderer, 0));
    std::vector<float> frame;
    std::string error;
    JAGE_CHECK(sh.renderer->render_to_float(scene.world, shadow_floor_settings(), frame, error));
    const float w = static_cast<float>(ShadowFloorScene::kWidth), hgt = static_cast<float>(ShadowFloorScene::kHeight);
    auto term = [&](float fx, float fz) {
        const float px = fx / ShadowFloorScene::kPixel + w / 2 - 0.5f, py = fz / ShadowFloorScene::kPixel + hgt / 2 - 0.5f;
        const int x0 = static_cast<int>(std::floor(px)), y0 = static_cast<int>(std::floor(py));
        if (x0 < 0 || y0 < 0 || x0 + 1 >= static_cast<int>(ShadowFloorScene::kWidth) || y0 + 1 >= static_cast<int>(ShadowFloorScene::kHeight)) return -1.0f;
        const float ax = px - static_cast<float>(x0), ay = py - static_cast<float>(y0);
        auto at = [&](int x, int y) { return frame[(static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + static_cast<std::size_t>(x)) * 4]; };
        return (at(x0, y0) * (1 - ax) + at(x0 + 1, y0) * ax) * (1 - ay) + (at(x0, y0 + 1) * (1 - ax) + at(x0 + 1, y0 + 1) * ax) * ay;
    };
    // the plane's corners along the sun onto the floor
    const ShadowFloorScene::Caster& c = scene.casters[1];
    std::array<float, 2> corner[4];
    const float cs = std::cos(c.yaw), sn = std::sin(c.yaw);
    const float lx[4] = {-1, 1, 1, -1}, lz[4] = {-1, -1, 1, 1};
    for (int i = 0; i < 4; ++i) {
        const float x = c.centre.x + c.half.x * (lx[i] * cs + lz[i] * sn), z = c.centre.z + c.half.z * (-lx[i] * sn + lz[i] * cs), t = -c.centre.y / scene.sun.y;
        corner[i] = {x + scene.sun.x * t, z + scene.sun.z * t};
    }
    float worst = 0;
    std::size_t lines = 0;
    for (int e = 0; e < 4; ++e) {
        const auto& a = corner[e]; const auto& b = corner[(e + 1) % 4];
        const float ex = b[0] - a[0], ez = b[1] - a[1], len = std::sqrt(ex * ex + ez * ez);
        const float tx = ex / len, tz = ez / len;
        float nx = tz, nz = -tx;
        const float mx = (corner[0][0] + corner[2][0]) / 2 - a[0], mz = (corner[0][1] + corner[2][1]) / 2 - a[1];
        if (nx * mx + nz * mz > 0) { nx = -nx; nz = -nz; }
        float lo = 1e9f, hi = -1e9f;
        for (float s = 0.2f * len; s < 0.8f * len; s += ShadowFloorScene::kPixel / 2) {
            float prev = -1, cross = 1e9f;
            for (float o = -12 * ShadowFloorScene::kPixel; o <= 12 * ShadowFloorScene::kPixel; o += ShadowFloorScene::kPixel / 4) {
                const float fx = a[0] + tx * s + nx * o, fz = a[1] + tz * s + nz * o;
                if (scene.hidden({fx, fz}, 0)) { cross = 1e9f; break; }
                const float t = term(fx, fz);
                if (t < 0) { cross = 1e9f; break; }
                if (cross > 1e8f && prev >= 0 && prev < 0.5f && t >= 0.5f) cross = o - ShadowFloorScene::kPixel / 4 * (t - 0.5f) / std::max(t - prev, 1e-6f);
                prev = t;
            }
            if (cross > 1e8f) continue;
            lo = std::min(lo, cross); hi = std::max(hi, cross);
            ++lines;
        }
        if (hi >= lo) worst = std::max(worst, (hi - lo) / ShadowFloorScene::kPixel);
    }
    std::printf("    %zu lines across the plane's shadow edges: the 0.5 crossing moves by %.2f px at most along an edge\n", lines, static_cast<double>(worst));
    JAGE_CHECK(lines > 100 && worst < 1.0f);
}

namespace {
// A camera 0.5 m above the floor looking along the shadow edge of a low wall's top: the sun's term along the screen rows across that edge.
struct ShadowEdgeSteps { float plateau = 0, jump = 0, wander = 0, texel = 0, lit = 1, dark = 0; std::size_t rows = 0; int level = -1; };
ShadowEdgeSteps shadow_edge_steps(rn::Renderer& renderer, float sun_pitch, std::uint32_t pcf) {
    constexpr std::uint32_t kSub = 2, kW = 1920 * kSub, kH = 1080 * kSub;  // samples per screen pixel and axis
    ShadowEdgeSteps n;
    ShadowFloorScene scene;
    scene.sun_pitch = sun_pitch;
    const sc::Vec3 sun = rn::rotate(rn::quat_from_euler_degrees(sun_pitch, 63, 0), {0, 0, -1});
    const float ground = std::sqrt(sun.x * sun.x + sun.z * sun.z), px = -sun.z / ground, pz = sun.x / ground;
    // the wall 20 degrees off the line across the sun: its shadow edge crosses the map's texel rows slowly
    const float turn = 20.0f * 3.14159265f / 180, ax = px * std::cos(turn) - pz * std::sin(turn), az = px * std::sin(turn) + pz * std::cos(turn);
    scene.only = {{{0, 0.2f, 0}, {4.0f, 0.2f, 0.05f}, std::atan2(-az, ax)}};
    if (!scene.build(renderer, 0) || scene.shadows.empty()) return n;
    const std::vector<std::array<float, 2>>& hull = scene.shadows[0];
    std::array<float, 2> a{}, b{};
    float best = -1e9f;
    for (std::size_t i = 0; i < hull.size(); ++i) {
        const auto& p = hull[i]; const auto& q = hull[(i + 1) % hull.size()];
        const float along = ((p[0] + q[0]) * sun.x + (p[1] + q[1]) * sun.z) / 2;
        if (std::hypot(q[0] - p[0], q[1] - p[1]) > 7 && along > best) { best = along; a = p; b = q; }
    }
    const float len = std::hypot(b[0] - a[0], b[1] - a[1]), ex = (b[0] - a[0]) / len, ez = (b[1] - a[1]) / len;
    const sc::Vec3 quarter = rn::rotate(rn::quat_from_euler_degrees(0, 90, 0), {0, 0, -1});
    const float yaw = std::atan2(ex / quarter.x, -ez) * 180 / 3.14159265f, pitch = -14;
    const sc::Vec3 eye = scene.pose({a[0] + ex * 0.25f * len, 0.5f, a[1] + ez * 0.25f * len}, yaw, pitch);
    rn::RenderSettings s = shadow_floor_settings();
    s.width = kW; s.height = kH; s.shadow_filter = pcf; s.shadow_straight_edges = true;
    std::vector<float> frame;
    std::string error;
    JAGE_CHECK(renderer.render_to_float(scene.world, s, frame, error));
    if (frame.size() != static_cast<std::size_t>(kW) * kH * 4) return n;
    const float th = std::tan(30.0f * 3.14159265f / 180), aspect = static_cast<float>(kW) / static_cast<float>(kH);
    const auto q = rn::quat_from_euler_degrees(pitch, yaw, 0);
    auto hit = [&](float x, float y, float& forward, float& side) {
        const sc::Vec3 d = rn::rotate(q, {(2 * (x + 0.5f) / static_cast<float>(kW) - 1) * th * aspect, (1 - 2 * (y + 0.5f) / static_cast<float>(kH)) * th, -1});
        if (d.y > -1e-4f) return false;
        const float t = -eye.y / d.y, fx = d.x * t, fz = d.z * t;
        forward = fx * ex + fz * ez; side = fx * ez - fz * ex;
        return true;
    };
    {
        int level = -1;
        (void)shadow_floor_margin(renderer.shadow_views(), scene.relative(renderer, {eye.x + ex * 2, eye.z + ez * 2}), -scene.sun.y, level);
        n.level = level;
        if (level >= 0) n.texel = renderer.shadow_views()[static_cast<std::size_t>(level)].texel_world;
    }
    std::vector<double> ys, xs;
    for (std::uint32_t y = kH / 2; y < kH; ++y) {
        float forward = 0, side = 0, side1 = 0;
        if (!hit(static_cast<float>(kW) / 2, static_cast<float>(y), forward, side) || forward < 0.6f || forward > 4.0f) continue;
        (void)hit(static_cast<float>(kW) / 2 + 1, static_cast<float>(y), forward, side1);
        const int reach = std::min(static_cast<int>(kW / 2) - 2, static_cast<int>(0.6f / std::fabs(side1 - side)));
        float cross = -1, row_plateau = 0, row_jump = 0, row_lit = 0, row_dark = 1;
        auto at = [&](int x) { return frame[(static_cast<std::size_t>(y) * kW + static_cast<std::size_t>(x)) * 4]; };
        // a plateau: steps in the band's core under a quarter of the core's mean step
        int core = 0, run = 0;
        for (int x = static_cast<int>(kW / 2) - reach; x < static_cast<int>(kW / 2) + reach; ++x) core += at(x) > 0.2f && at(x) < 0.8f ? 1 : 0;
        const float flat = core > 0 ? 0.25f * 0.6f / static_cast<float>(core) : 0;
        for (int x = static_cast<int>(kW / 2) - reach; x < static_cast<int>(kW / 2) + reach; ++x) {
            const float t = at(x), next = at(x + 1);
            row_jump = std::max(row_jump, std::fabs(next - t));
            row_lit = std::max(row_lit, t); row_dark = std::min(row_dark, t);
            if (cross < 0 && (t < 0.5f) != (next < 0.5f)) cross = (static_cast<float>(x) + (0.5f - t) / (next - t)) / static_cast<float>(kSub);
            run = t > 0.2f && t < 0.8f && next > 0.2f && next < 0.8f && std::fabs(next - t) < flat ? run + 1 : 0;
            row_plateau = std::max(row_plateau, static_cast<float>(run) / static_cast<float>(kSub));
        }
        if (cross < 0) continue;
        ++n.rows;
        n.plateau = std::max(n.plateau, row_plateau); n.jump = std::max(n.jump, row_jump);
        n.lit = std::min(n.lit, row_lit); n.dark = std::max(n.dark, row_dark);
        ys.push_back(static_cast<double>(y) / kSub); xs.push_back(static_cast<double>(cross));
    }
    // the edge is a straight line on the screen: the crossing's distance from the line fitted through it
    double sy = 0, sx = 0, syy = 0, sxy = 0;
    const double count = static_cast<double>(ys.size());
    for (std::size_t i = 0; i < ys.size(); ++i) { sy += ys[i]; sx += xs[i]; syy += ys[i] * ys[i]; sxy += ys[i] * xs[i]; }
    const double den = count * syy - sy * sy, slope = den != 0 ? (count * sxy - sy * sx) / den : 0, base = count > 0 ? (sx - slope * sy) / count : 0;
    double lo = 1e9, hi = -1e9;
    for (std::size_t i = 0; i < ys.size(); ++i) { const double r = xs[i] - (base + slope * ys[i]); lo = std::min(lo, r); hi = std::max(hi, r); }
    if (hi >= lo) n.wander = static_cast<float>(hi - lo);
    return n;
}
}  // namespace

// A grazing sun's texel staircase on the floor seen from 0.5 m: the edge is straight and the term has no plateau across it at every tier.
JAGE_TEST(shadows, a_low_camera_along_a_grazing_suns_shadow_edge_sees_a_straight_edge_without_plateaus) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    struct Case { float pitch; std::uint32_t pcf; };
    for (const Case& c : {Case{-13, 3}, Case{-13, 2}, Case{-13, 1}, Case{-5, 3}, Case{-5, 2}, Case{-5, 1}}) {
        const ShadowEdgeSteps n = shadow_edge_steps(*sh.renderer, c.pitch, c.pcf);
        std::printf("    sun %.0f degrees, filter %u: level %d, texel %.2f mm; %zu rows: plateau %.1f px, jump %.3f, the 0.5 crossing %.2f px off a straight line; lit side %.3f, dark side %.3f\n", static_cast<double>(-c.pitch), c.pcf, n.level, static_cast<double>(n.texel * 1000), n.rows, static_cast<double>(n.plateau), static_cast<double>(n.jump), static_cast<double>(n.wander), static_cast<double>(n.lit), static_cast<double>(n.dark));
        JAGE_CHECK(n.rows > 100 && (c.pcf < 2 || n.wander < 2.5f) && n.plateau < 0.5f && n.jump < 0.15f && n.lit > 0.99f && n.dark < 0.01f);  // the narrow filter keeps the plain filter
    }
}

namespace {
// Casters under a 13 degree sun seen from 0.5 m above the floor at two samples per 1080p pixel: the sun's term near given floor points.
struct ShadowCornerFrame { std::vector<float> term; std::vector<char> near; std::uint32_t w = 0, h = 0; float texel = 0; };
ShadowCornerFrame shadow_corner_frame(rn::Renderer& renderer, const std::vector<ShadowFloorScene::Caster>& casters, const std::vector<std::array<float, 2>>& points, float radius, bool straight) {
    constexpr std::uint32_t kSub = 2, kW = 960 * kSub, kH = 540 * kSub;
    ShadowCornerFrame c;
    ShadowFloorScene scene;
    scene.sun_pitch = -13;
    scene.only = casters;
    if (!scene.build(renderer, 0) || points.empty()) return c;
    float tx = 0, tz = 0;
    for (const auto& q : points) { tx += q[0] / static_cast<float>(points.size()); tz += q[1] / static_cast<float>(points.size()); }
    const float g = std::hypot(scene.sun.x, scene.sun.z), vx = -scene.sun.z / g, vz = scene.sun.x / g;  // the view across the sun
    const sc::Vec3 quarter = rn::rotate(rn::quat_from_euler_degrees(0, 90, 0), {0, 0, -1});
    const float yaw = std::atan2(vx / quarter.x, -vz) * 180 / 3.14159265f, pitch = -std::atan2(0.5f, 1.6f) * 180 / 3.14159265f;
    const sc::Vec3 eye = scene.pose({tx - vx * 1.6f, 0.5f, tz - vz * 1.6f}, yaw, pitch);
    rn::RenderSettings s = shadow_floor_settings();
    s.width = kW; s.height = kH; s.shadow_filter = 3; s.shadow_straight_edges = straight;
    std::string error;
    JAGE_CHECK(renderer.render_to_float(scene.world, s, c.term, error));
    for (const rn::Bucket& b : renderer.buckets()) JAGE_CHECK(rn::has_straight_edges(b.variant) == straight);  // the search is in a variant of its own
    if (c.term.size() != static_cast<std::size_t>(kW) * kH * 4) { c.term.clear(); return c; }
    c.w = kW; c.h = kH; c.near.assign(static_cast<std::size_t>(kW) * kH, 0);
    if (!renderer.shadow_views().empty()) c.texel = renderer.shadow_views()[0].texel_world;
    const float th = std::tan(30.0f * 3.14159265f / 180), aspect = static_cast<float>(kW) / static_cast<float>(kH);
    const auto q = rn::quat_from_euler_degrees(pitch, yaw, 0);
    for (std::uint32_t y = 0; y < kH; ++y) for (std::uint32_t x = 0; x < kW; ++x) {
        const sc::Vec3 d = rn::rotate(q, {(2 * (static_cast<float>(x) + 0.5f) / static_cast<float>(kW) - 1) * th * aspect, (1 - 2 * (static_cast<float>(y) + 0.5f) / static_cast<float>(kH)) * th, -1});
        if (d.y > -1e-4f) continue;
        const float t = -eye.y / d.y;
        const std::array<float, 2> f{eye.x + d.x * t, eye.z + d.z * t};
        bool close = false;
        for (const auto& p : points) close = close || std::hypot(f[0] - p[0], f[1] - p[1]) < radius;
        if (close && !scene.hidden_from(f, eye)) c.near[static_cast<std::size_t>(y) * kW + x] = 1;
    }
    return c;
}
// the largest change of the term between neighbouring samples near the points
float shadow_corner_jump(const ShadowCornerFrame& c, std::size_t& over) {
    float worst = 0;
    over = 0;
    for (std::uint32_t y = 0; y + 1 < c.h; ++y) for (std::uint32_t x = 0; x + 1 < c.w; ++x) {
        const std::size_t i = static_cast<std::size_t>(y) * c.w + x;
        if (!c.near[i]) continue;
        for (const std::size_t j : {i + 1, i + c.w}) {
            if (!c.near[j]) continue;
            const float d = std::fabs(c.term[j * 4] - c.term[i * 4]);
            worst = std::max(worst, d);
            over += d > 0.05f ? 1 : 0;
        }
    }
    return worst;
}
// neighbours near the points of both frames that step by over 0.1 in `a` where `b` steps by under 0.05: steps `a` made
std::size_t shadow_corner_new_steps(const ShadowCornerFrame& a, const ShadowCornerFrame& b) {
    std::size_t n = 0;
    for (std::uint32_t y = 0; y + 1 < a.h && a.w == b.w && a.h == b.h; ++y) for (std::uint32_t x = 0; x + 1 < a.w; ++x) {
        const std::size_t i = static_cast<std::size_t>(y) * a.w + x;
        if (!a.near[i] || !b.near[i]) continue;
        for (const std::size_t j : {i + 1, i + a.w}) {
            if (!a.near[j] || !b.near[j]) continue;
            n += std::fabs(a.term[j * 4] - a.term[i * 4]) > 0.1f && std::fabs(b.term[j * 4] - b.term[i * 4]) < 0.05f ? 1 : 0;
        }
    }
    return n;
}
// the largest difference of two frames' terms near the points of both
float shadow_corner_difference(const ShadowCornerFrame& a, const ShadowCornerFrame& b) {
    float worst = 0;
    for (std::size_t i = 0; i < a.near.size() && i < b.near.size(); ++i) if (a.near[i] && b.near[i]) worst = std::max(worst, std::fabs(a.term[i * 4] - b.term[i * 4]));
    return worst;
}
// a box's top corners cast onto the floor along the sun
void shadow_top_corners(const ShadowFloorScene::Caster& c, const sc::Vec3& sun, std::vector<std::array<float, 2>>& out) {
    const float cs = std::cos(c.yaw), sn = std::sin(c.yaw), top = c.centre.y + c.half.y;
    for (const float a : {-1.0f, 1.0f}) for (const float b : {-1.0f, 1.0f}) {
        const float lx = a * c.half.x, lz = b * c.half.z, x = c.centre.x + lx * cs + lz * sn, z = c.centre.z - lx * sn + lz * cs;
        out.push_back({x - sun.x * top / sun.y, z - sun.z * top / sun.y});
    }
}
// casters around the origin turned by yaw: local (x, z) into the world
ShadowFloorScene::Caster shadow_turned(float x, float y, float z, const sc::Vec3& half, float yaw) {
    return {{x * std::cos(yaw) + z * std::sin(yaw), y, -x * std::sin(yaw) + z * std::cos(yaw)}, half, yaw};
}
}  // namespace

// A box's outer corner, an L's inner corner and one caster's edge across another's shadow: the straight edge falls back to the plain filter there.
JAGE_TEST(shadows, at_shadow_corners_and_crossing_edges_the_straight_edge_keeps_the_plain_filters_continuity) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    const sc::Vec3 sun = rn::rotate(rn::quat_from_euler_degrees(-13, 63, 0), {0, 0, -1});
    const float g = std::hypot(sun.x, sun.z), yaw = std::atan2(sun.x / g, sun.z / g) + 10.0f * 3.14159265f / 180;  // within 10 degrees of the map's axes
    struct Case { const char* name; std::vector<ShadowFloorScene::Caster> casters; std::vector<std::array<float, 2>> points; float radius; };
    std::vector<Case> cases;
    cases.push_back({"outer corner of a box", {shadow_turned(0, 0.2f, 0, {0.3f, 0.2f, 0.3f}, yaw)}, {}, 0.25f});
    cases.push_back({"inner corner of an L", {shadow_turned(0, 0.2f, 0, {0.1f, 0.2f, 0.4f}, yaw), shadow_turned(0.3f, 0.2f, 0.3f, {0.3f, 0.2f, 0.1f}, yaw)}, {}, 0.25f});
    const float up = 0.7f / std::tan(13.0f * 3.14159265f / 180) - 0.9f;  // the bar's shadow 0.9 m into the box's
    cases.push_back({"a bar's edge across a box's shadow", {shadow_turned(0, 0.2f, 0, {0.3f, 0.2f, 0.3f}, yaw), {{-sun.x / g * up, 0.7f, -sun.z / g * up}, {1.0f, 0.02f, 0.04f}, yaw + 0.785398f}}, {{sun.x / g * 0.9f, sun.z / g * 0.9f}}, 0.45f});
    for (Case& c : cases) {
        if (c.points.empty()) for (const auto& k : c.casters) shadow_top_corners(k, sun, c.points);
        const ShadowCornerFrame on = shadow_corner_frame(*sh.renderer, c.casters, c.points, c.radius, true), off = shadow_corner_frame(*sh.renderer, c.casters, c.points, c.radius, false);
        JAGE_CHECK(!on.term.empty() && !off.term.empty());
        if (on.term.empty() || off.term.empty()) continue;
        std::size_t samples = 0;
        for (const char k : on.near) samples += k ? 1 : 0;
        std::size_t over_on = 0, over_off = 0;
        const float jump_on = shadow_corner_jump(on, over_on), jump_off = shadow_corner_jump(off, over_off), apart = shadow_corner_difference(on, off);
        const std::size_t made = shadow_corner_new_steps(on, off);
        std::printf("    %s: %zu samples, largest jump %.3f (plain filter %.3f), %zu neighbours over 0.05 apart (plain filter %zu), %zu over 0.1 apart where the plain filter's are under 0.05, largest difference from the plain filter %.3f\n", c.name, samples, static_cast<double>(jump_on), static_cast<double>(jump_off), over_on, over_off, made, static_cast<double>(apart));
        JAGE_CHECK(samples > 1000 && jump_on <= jump_off + 0.01f && made == 0 && over_on * 50 <= over_off * 51 && apart < 0.2f);
    }
}

// A caster moved by quarter texels: near its shadow's corners the term changes per step no more than the plain filter's does.
JAGE_TEST(shadows, a_caster_moved_by_quarter_texels_changes_its_shadows_corners_as_the_plain_filter) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    const sc::Vec3 sun = rn::rotate(rn::quat_from_euler_degrees(-13, 63, 0), {0, 0, -1});
    const float g = std::hypot(sun.x, sun.z), yaw = std::atan2(sun.x / g, sun.z / g) + 10.0f * 3.14159265f / 180;
    float worst[2] = {0, 0};
    for (int mode = 0; mode < 2; ++mode) {
        ShadowCornerFrame last;
        float texel = 0.005f;
        for (int k = 0; k <= 8; ++k) {
            ShadowFloorScene::Caster box = shadow_turned(0, 0.2f, 0, {0.3f, 0.2f, 0.3f}, yaw);
            box.centre.x += static_cast<float>(k) * texel / 4;
            std::vector<std::array<float, 2>> points;
            shadow_top_corners(shadow_turned(0, 0.2f, 0, {0.3f, 0.2f, 0.3f}, yaw), sun, points);
            const ShadowCornerFrame now = shadow_corner_frame(*sh.renderer, {box}, points, 0.25f, mode == 0);
            JAGE_CHECK(!now.term.empty());
            if (k == 0 && now.texel > 0) texel = now.texel;
            if (k > 0 && !last.term.empty() && !now.term.empty()) worst[mode] = std::max(worst[mode], shadow_corner_difference(now, last));
            last = now;
        }
    }
    std::printf("    8 steps of a quarter texel: the term near the corners changes by %.3f a step at most (plain filter %.3f)\n", static_cast<double>(worst[0]), static_cast<double>(worst[1]));
    JAGE_CHECK(worst[0] > 0 && worst[0] <= worst[1] + 0.02f);
}


// The receiver plane came from the shading normal: a normal map or a smooth low-poly sphere tilted it off the surface (acne and leaks).
JAGE_TEST(shadows, a_normal_mapped_floor_and_a_smooth_low_poly_sphere_shadow_as_their_flat_twins) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    // bumps of up to 35 degrees, two to a metre; the flat map points straight out
    std::vector<std::uint8_t> bumps(64 * 64 * 4), flat(64 * 64 * 4);
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) {
            const float a = 0.57f * std::sin(static_cast<float>(x) * 3.14159265f / 32), b = 0.57f * std::cos(static_cast<float>(y) * 3.14159265f / 32);
            std::uint8_t* q = &bumps[static_cast<std::size_t>(y * 64 + x) * 4];
            q[0] = static_cast<std::uint8_t>(std::lround((a * 0.5f + 0.5f) * 255)); q[1] = static_cast<std::uint8_t>(std::lround((b * 0.5f + 0.5f) * 255)); q[2] = 255; q[3] = 255;
            std::uint8_t* f = &flat[static_cast<std::size_t>(y * 64 + x) * 4];
            f[0] = 128; f[1] = 128; f[2] = 255; f[3] = 255;
        }
    const std::uint32_t bump_map = renderer.textures().add_rgba8("test/shadow-bumps", 64, 64, bumps, false);
    const std::uint32_t flat_map = renderer.textures().add_rgba8("test/shadow-flat-normal", 64, 64, flat, false);
    auto floor_material = [&](const char* key, std::uint32_t map) {
        rn::GpuMaterial m;
        m.sampler = renderer.textures().sampler();
        m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.6f;
        m.bump_map = map;
        m.tiling_offset[0] = m.tiling_offset[1] = 40;  // a tile a metre over the 40 m floor
        return renderer.materials().add(key, m, "Lit", false, false);
    };
    const std::uint32_t bumpy = floor_material("test/shadow-floor-bumps", bump_map), plain = floor_material("test/shadow-floor-flat", flat_map);
    // an 8 by 6 sphere with shared normals and its faceted twin with the face normals
    jage::assets::MeshPrimitive smooth = rn::make_sphere(0.4f, 8, 6), faceted = smooth;
    faceted.positions.clear(); faceted.normals.clear(); faceted.uv0.clear(); faceted.tangents.clear(); faceted.indices.clear();
    for (std::size_t t = 0; t + 2 < smooth.indices.size(); t += 3) {
        const auto a = smooth.positions[smooth.indices[t]], b = smooth.positions[smooth.indices[t + 1]], c = smooth.positions[smooth.indices[t + 2]];
        const float ux = b.x - a.x, uy = b.y - a.y, uz = b.z - a.z, vx = c.x - a.x, vy = c.y - a.y, vz = c.z - a.z;
        auto n = a;
        n.x = uy * vz - uz * vy; n.y = uz * vx - ux * vz; n.z = ux * vy - uy * vx;
        const float l = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
        n.x /= l; n.y /= l; n.z /= l;
        for (const auto& v : {a, b, c}) { faceted.indices.push_back(static_cast<std::uint32_t>(faceted.positions.size())); faceted.positions.push_back(v); faceted.normals.push_back(n); faceted.uv0.push_back(smooth.uv0[smooth.indices[t]]); }
    }
    jage::assets::generate_tangents(faceted);
    const std::uint32_t smooth_mesh = renderer.meshes().add_primitive("test/shadow-sphere-smooth", smooth), faceted_mesh = renderer.meshes().add_primitive("test/shadow-sphere-faceted", faceted);
    ShadowFloorScene scene;
    scene.sun_pitch = -13;  // a partner demo's sun
    JAGE_CHECK(scene.build(renderer, 0));
    const jage::ecs::Entity sphere = scene.place(renderer, smooth_mesh, {-0.3f, 0.4f, -0.2f}, 0.2f, {1, 1, 1});
    const std::uint64_t floor_material_key = scene.world.get_read<rn::MeshRenderer>(scene.floor)->material.id, sphere_mesh_key = scene.world.get_read<rn::MeshRenderer>(sphere)->mesh.id;
    rn::RenderSettings s = shadow_floor_settings();
    s.sun_shadow_cache = false;  // a changed mesh counts as moving and would go over into the moving tile
    std::vector<float> a, b;
    std::string error;
    auto frame = [&](std::uint32_t floor, std::uint32_t mesh, std::vector<float>& out) {
        renderer.bind_material(floor_material_key, floor);
        renderer.bind_mesh(sphere_mesh_key, mesh);
        scene.world.advance_tick();
        JAGE_CHECK(renderer.render_to_float(scene.world, s, out, error));
    };
    auto changed = [&]() {
        std::size_t n = 0;
        for (std::size_t i = 0; i < a.size() && i < b.size(); i += 4) if (std::fabs(a[i] - b[i]) > 0.1f) ++n;
        return n;
    };
    frame(plain, faceted_mesh, a);
    frame(bumpy, faceted_mesh, b);
    const std::size_t floor_changed = changed();
    frame(plain, smooth_mesh, b);
    const std::size_t sphere_changed = changed();
    std::printf("    shadow terms over 0.1 apart: normal-mapped floor %zu, smooth sphere %zu of %zu pixels\n", floor_changed, sphere_changed, a.size() / 4);
    JAGE_CHECK(!a.empty() && floor_changed == 0 && sphere_changed == 0);
    renderer.bind_material(floor_material_key, scene.material);
}

// The cascades' far end was the scene's farthest depth along the view: turning the camera changed the splits, radii and texels.
JAGE_TEST(shadows, a_turning_camera_keeps_the_levels_radii_and_texels) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    ShadowFloorScene scene;
    JAGE_CHECK(scene.build(renderer, 0));
    const std::uint32_t cube = renderer.meshes().add_primitive("test/shadow-caster", rn::make_cube(1));
    // a 30 by 8 m room around the casters: the floor shrinks to it, four walls
    scene.world.get<jage::scene::Transform>(scene.floor)->scale = {30, 1, 8};
    (void)scene.place(renderer, cube, {0, 1.5f, 4}, 0, {30, 3, 0.2f});
    (void)scene.place(renderer, cube, {0, 1.5f, -4}, 0, {30, 3, 0.2f});
    (void)scene.place(renderer, cube, {15, 1.5f, 0}, 0, {0.2f, 3, 8});
    (void)scene.place(renderer, cube, {-15, 1.5f, 0}, 0, {0.2f, 3, 8});
    const rn::RenderSettings s = shadow_floor_settings();
    std::vector<float> frame;
    std::string error;
    std::array<float, 4> splits{};
    std::vector<std::array<float, 2>> cascades;
    std::size_t differing = 0;
    for (int k = 0; k < 24; ++k) {
        scene.pose({-12, 1.7f, 0.5f}, 15.0f * static_cast<float>(k), -15);
        JAGE_CHECK(renderer.render_to_float(scene.world, s, frame, error));
        std::vector<std::array<float, 2>> now;
        for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0) now.push_back({v.sphere_radius, v.texel_world});
        const std::array<float, 4> at{renderer.shadow_level_ends()[0], renderer.shadow_level_ends()[1], renderer.shadow_level_ends()[2], renderer.shadow_level_ends()[3]};
        if (k == 0) { splits = at; cascades = now; continue; }
        if (at != splits || now != cascades) ++differing;
    }
    std::printf("    24 headings 15 degrees apart: %zu with other splits, radii or texels than the first (far end %.2f m)\n", differing, static_cast<double>(splits[3]));
    float radii[4];
    JAGE_CHECK(cascades.size() == rn::Renderer::shadow_level_radii(splits[3], 4, radii) && cascades.size() >= 2 && differing == 0 && splits[3] < 100);
}

namespace {
// A directional level's record as the shaders read it: its matrix, anchor, radius, size and texel, bit for bit.
std::vector<std::uint32_t> level_records(const rn::Renderer& renderer) {
    std::vector<std::uint32_t> out;
    const auto put = [&](float f) { out.push_back(std::bit_cast<std::uint32_t>(f)); };
    for (const rn::ShadowView& v : renderer.shadow_views()) {
        if (v.kind != 0) continue;
        for (const float f : v.view_projection.m) put(f);
        put(v.sphere_centre.x); put(v.sphere_centre.y); put(v.sphere_centre.z); put(v.sphere_radius); put(v.texel_world);
        out.push_back(v.size);
    }
    return out;
}
}  // namespace

// The cascades sat in the view frustum: a turn or another field of view moved every cascade and the cascade a floor point reads.
JAGE_TEST(shadows, a_turning_camera_and_another_field_of_view_leave_every_shadow_level_bit_for_bit) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    ShadowFloorScene scene;
    JAGE_CHECK(scene.build(renderer, 0));
    scene.world.get<jage::scene::Transform>(scene.floor)->scale = {60, 1, 60};
    const rn::RenderSettings s = shadow_floor_settings();
    std::vector<float> frame;
    std::string error;
    std::vector<std::uint32_t> first;
    std::size_t poses = 0, differing = 0, levels = 0;
    for (const float fov : {60.0f, 35.0f, 90.0f}) {
        scene.world.get<rn::Camera>(scene.camera)->fov = fov;
        for (int k = 0; k < 24; ++k) {
            scene.pose({-3, 1.7f, 0.5f}, 15.0f * static_cast<float>(k), -15.0f + static_cast<float>(k % 4) * 10.0f);
            JAGE_CHECK(renderer.render_to_float(scene.world, s, frame, error));
            const std::vector<std::uint32_t> now = level_records(renderer);
            ++poses;
            if (first.empty()) { first = now; levels = now.size() / 22; continue; }
            if (now != first) ++differing;
        }
    }
    std::printf("    %zu poses (24 headings, 4 pitches, fields of view 60, 35, 90): %zu with another level record than the first, %zu levels\n", poses, differing, levels);
    JAGE_CHECK(levels >= 2 && differing == 0);
}

namespace {
// A camera moved in steps of 1/16 of level 0's texel along x, y and z: level steps, grid crossings, record changes, changes off a crossing.
struct TexelCrossings { std::size_t steps = 0, crossings = 0, changes = 0, mismatched = 0; };
TexelCrossings texel_crossings(rn::Renderer& renderer, ShadowFloorScene& scene, const rn::RenderSettings& s) {
    std::vector<float> frame;
    std::string error;
    const sc::Vec3 start{-3.0f, 1.7f, 0.5f};
    scene.pose(start, 40, -20);
    JAGE_CHECK(renderer.render_to_float(scene.world, s, frame, error));
    std::vector<rn::ShadowView> base;
    for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0) base.push_back(v);
    if (base.empty()) return {};
    // the light's axes as shadows.cpp takes them, and the cell of the level's texel grid the eye lies in
    const sc::Vec3 dir = base[0].forward;
    const sc::Vec3 up = std::fabs(dir.y) < 0.99f ? sc::Vec3{0, 1, 0} : sc::Vec3{1, 0, 0};
    sc::Vec3 ax{dir.y * up.z - dir.z * up.y, dir.z * up.x - dir.x * up.z, dir.x * up.y - dir.y * up.x};
    const float al = std::sqrt(ax.x * ax.x + ax.y * ax.y + ax.z * ax.z);
    ax = {ax.x / al, ax.y / al, ax.z / al};
    const sc::Vec3 ay{ax.y * dir.z - ax.z * dir.y, ax.z * dir.x - ax.x * dir.z, ax.x * dir.y - ax.y * dir.x};
    const auto cell = [&](const sc::Vec3& eye, double texel) {
        const auto along = [&](const sc::Vec3& a) { return std::llround((static_cast<double>(eye.x) * static_cast<double>(a.x) + static_cast<double>(eye.y) * static_cast<double>(a.y) + static_cast<double>(eye.z) * static_cast<double>(a.z)) / texel); };
        return std::array<long long, 3>{along(ax), along(ay), along(dir)};
    };
    std::size_t steps = 0, crossings = 0, changes = 0, mismatched = 0;
    for (const sc::Vec3 step : {sc::Vec3{1, 0, 0}, sc::Vec3{0, 1, 0}, sc::Vec3{0, 0, 1}}) {
        std::vector<std::vector<std::uint32_t>> was;
        std::vector<std::array<long long, 3>> was_cell;
        for (int k = 0; k <= 32; ++k) {
            // steps of a sixteenth of the nearest level's texel
            const float d = static_cast<float>(k) * base[0].texel_world / 16;
            const sc::Vec3 eye = scene.pose({start.x + step.x * d, start.y + step.y * d, start.z + step.z * d}, 40, -20);
            JAGE_CHECK(renderer.render_to_float(scene.world, s, frame, error));
            std::size_t li = 0;
            for (const rn::ShadowView& v : renderer.shadow_views()) {
                if (v.kind != 0) continue;
                std::vector<std::uint32_t> rec;
                for (const float f : v.view_projection.m) rec.push_back(std::bit_cast<std::uint32_t>(f));
                for (const float f : {v.sphere_centre.x, v.sphere_centre.y, v.sphere_centre.z}) rec.push_back(std::bit_cast<std::uint32_t>(f));
                const std::array<long long, 3> c = cell(eye, 2.0 * static_cast<double>(v.sphere_radius) / static_cast<double>(v.size));
                if (k > 0 && li < was.size()) {
                    ++steps;
                    const bool crossed = c != was_cell[li], changed = rec != was[li];
                    crossings += crossed ? 1u : 0u;
                    changes += changed ? 1u : 0u;
                    mismatched += crossed != changed ? 1u : 0u;
                }
                if (li >= was.size()) { was.push_back(rec); was_cell.push_back(c); } else { was[li] = rec; was_cell[li] = c; }
                ++li;
            }
        }
    }
    return {steps, crossings, changes, mismatched};
}
}  // namespace

// The cascades' centres followed the camera unsnapped along the light: every move of the camera rebuilt every cascade's matrix.
JAGE_TEST(shadows, a_camera_moving_by_parts_of_a_texel_changes_a_level_only_when_it_crosses_the_levels_texel_grid) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    ShadowFloorScene scene;
    JAGE_CHECK(scene.build(renderer, 0));
    scene.world.get<jage::scene::Transform>(scene.floor)->scale = {60, 1, 60};
    const TexelCrossings c = texel_crossings(renderer, scene, shadow_floor_settings());
    std::printf("    %zu level steps of 1/16 texel along x, y and z: %zu crossed the level's texel grid, %zu changed the level's record, %zu of them not where the grid was crossed\n", c.steps, c.crossings, c.changes, c.mismatched);
    JAGE_CHECK(c.steps > 150 && c.crossings > 0 && c.mismatched == 0);
}

// Each engine tier's shadow keys (atlas, level resolution, filter, levels) on the floor scene: level 0 at the tier's resolution, the records bit for bit
// under 24 headings, a record that changes only where the eye crosses its grid, and no lit point inside a shadow from above or from a low turning camera.
JAGE_TEST(shadows, every_tier_keeps_its_levels_still_and_its_shadows_whole_at_its_level_resolution) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::vector<float> yaws;
    for (int k = 0; k <= 8; ++k) yaws.push_back(-100.0f + 2.5f * static_cast<float>(k));
    for (const char* tier : {"low", "medium", "high"}) {
        rn::RenderSettings s = shadow_floor_settings();
        {
            rn::RenderSettings t;
            std::vector<std::string> issues;
            rn::render_settings_from_json(rn::quality_preset(tier), t, issues);
            JAGE_CHECK(issues.empty());
            s.shadow_atlas = t.shadow_atlas; s.shadow_level_resolution = t.shadow_level_resolution; s.shadow_filter = t.shadow_filter; s.shadow_levels = t.shadow_levels;
        }
        ShadowFloorScene wide;
        JAGE_CHECK(wide.build(renderer, 0));
        wide.world.get<jage::scene::Transform>(wide.floor)->scale = {60, 1, 60};
        std::vector<float> frame;
        std::string error;
        std::vector<std::uint32_t> first;
        std::vector<std::uint32_t> sizes;
        std::size_t differing = 0;
        for (int k = 0; k < 24; ++k) {
            wide.pose({-3, 1.7f, 0.5f}, 15.0f * static_cast<float>(k), -15.0f + static_cast<float>(k % 4) * 10.0f);
            JAGE_CHECK(renderer.render_to_float(wide.world, s, frame, error));
            const std::vector<std::uint32_t> now = level_records(renderer);
            if (k == 0) { first = now; for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0) sizes.push_back(v.size); continue; }
            if (now != first) ++differing;
        }
        const TexelCrossings c = texel_crossings(renderer, wide, s);
        ShadowFloorScene scene;
        JAGE_CHECK(scene.build(renderer, 0));
        const ShadowFloorCounts n = shadow_floor_counts(renderer, scene, s, 0.06f);
        const ShadowPoseHoles low = shadow_pose_holes(renderer, scene, s, {-5.5f, 0.6f, 0.0f}, -10.0f, yaws);
        std::string text;
        for (const std::uint32_t z : sizes) text += (text.empty() ? "" : "/") + std::to_string(z);
        std::printf("    %s (atlas %u, level resolution %u, filter %u): levels %s; 24 headings, %zu with another record; %zu steps of 1/16 texel, %zu crossings, %zu changes off a crossing; "
                    "from above %zu of %zu points inside the shadows lit, low and turning %zu of %zu\n",
                    tier, s.shadow_atlas, s.shadow_level_resolution, s.shadow_filter, text.c_str(), differing, c.steps, c.crossings, c.mismatched, n.lit_inside, n.inside, low.lit_inside, low.inside);
        const std::uint32_t top = std::min(s.shadow_level_resolution, s.shadow_atlas / 2);
        JAGE_CHECK(sizes.size() == 4 && sizes[0] == top && sizes[1] == top / 2 && sizes[2] == top / 2 && sizes[3] == top / 2);
        JAGE_CHECK(differing == 0 && c.steps > 150 && c.crossings > 0 && c.mismatched == 0);
        JAGE_CHECK(n.inside > 20000 && n.lit_inside == 0 && low.inside > 1000 && low.lit_inside == 0);
    }
}

JAGE_TEST(shadows, the_level_report_takes_project_tiers_and_a_receiver_distance_on_the_command_line_and_mcp) {
    namespace js = jage::core::json;
    p::ProcessResult result;
    const std::string_view bad[] = {"shadow", "levels", "--set", R"(shadows.level_ends={"shares":[1]})"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bad, result, 2) && result.stderr_text.find("shadows.level_ends") != std::string::npos);
    const std::string_view missing[] = {"shadow", "cost", "--strut-mm", "60"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, missing, result, 2) && result.stderr_text.find("--at") != std::string::npos);
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    const jage::test::TempDir tmp("shadow-level-ends", false);
    JAGE_CHECK(p::create_directories(p::join(tmp.path(), "scenes/Main")));
    JAGE_CHECK(p::write_text(p::join(tmp.path(), "project.json"), R"({"format":"jage-project","version":1,"name":"Levels","id":"0123456789abcdef0123456789abcdef",
        "documents":[{"name":"Main","kind":"scene","path":"scenes/Main","boot":true,"persistent":false}],
        "settings":{"quality":{"tiers":{"near":{"base":"high","shadows.level_ends":{"shares":[0.05,0.125,0.2]}}}}}})"));
    const std::string_view args[] = {"shadow", "levels", "--scenes", "test-scene", "--project", tmp.path(), "--tiers", "near", "--size", "160x90",
                                     "--set", "shadows.distance=80", "--at", "6", "--strut-mm", "1", "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, result));
    js::Value reply;
    js::ParseError parse;
    JAGE_CHECK(js::parse(result.stdout_text, reply, parse) && reply.find("rows"));
    if (!reply.find("rows") || reply.find("rows")->as_array().empty()) return;
    const auto* levels = reply.find("rows")->as_array().front().find("levels");
    JAGE_CHECK(levels && levels->find("level_ends") && levels->find("suns") && !levels->find("suns")->as_array().empty());
    if (!levels || !levels->find("suns") || levels->find("suns")->as_array().empty()) return;
    const auto& ends = levels->find("level_ends")->as_array();
    JAGE_CHECK(ends.size() == 4 && ends[0].as_double() == 4 && ends[1].as_double() == 10 && ends[2].as_double() == 16);
    const auto& sun = levels->find("suns")->as_array().front();
    const auto* sample = sun.find("sample");
    JAGE_CHECK(sample && sample->find("level") && sample->find("level")->as_int() == 1 && sample->find("shadow_estimate")->as_string() == "no");
    const auto& views = sun.find("levels")->as_array();
    JAGE_CHECK(views.size() == 4 && views[1].find("radius")->as_double() == 10 && views[1].find("texel")->as_double() == 20.0 / 1024);
    p::Process server;
    const std::string_view mcp[] = {"mcp", "--allow", tmp.path()};
    JAGE_CHECK(server.start(p::ProgramClass::Engine, JAGE_CLI_BINARY, mcp, tmp.path()));
    JAGE_CHECK(server.write(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})" "\n"));
    JAGE_CHECK(server.write(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"cli.shadow","arguments":{"args":"levels --scenes test-scene --tiers high --size 160x90 --set shadows.level_ends={\"metres\":[4, 10, 16]} --at 6 --strut-mm 1"}}})" "\n"));
    server.close_stdin();
    std::string text;
    JAGE_CHECK(server.read_until(text, "projected strut shadow estimate: no", 120000));
    JAGE_CHECK(text.find("level 1, 19.5 mm/texel, nominal filter") != std::string::npos);
    JAGE_CHECK(server.wait(120000) == 0);
}

JAGE_TEST(shadows, placed_levels_change_the_texel_under_a_receiver_without_growing_the_atlas) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    auto& renderer = *sh.renderer;
    ShadowFloorScene scene;
    JAGE_CHECK(scene.build(renderer, 0));
    scene.world.get<jage::scene::Transform>(scene.floor)->scale = {2000, 1, 2000};
    scene.world.get<rn::Camera>(scene.camera)->far_plane = 2000;
    auto* sun = scene.world.get<rn::Light>(scene.light_entity);
    sun->soft_shadows = true;
    sun->soft_shadow_quality = 3;
    scene.move(0);
    auto s = shadow_floor_settings();
    s.shadow_distance = 250;
    std::vector<float> frame;
    std::string error;
    const auto draw = [&]() { return renderer.render_to_float(scene.world, s, frame, error); };
    JAGE_CHECK(draw());
    const auto automatic = level_records(renderer);
    const auto atlas = renderer.stats().shadow_atlas;
    const auto sample = [&](double distance, double mm) {
        const auto report = rn::shadow_levels_json(renderer, distance, mm);
        const auto& suns = report.find("suns")->as_array();
        JAGE_CHECK(suns.size() == 1 && suns.front().find("sample"));
        return suns.empty() || !suns.front().find("sample") ? jage::core::json::Value{} : *suns.front().find("sample");
    };
    JAGE_CHECK(renderer.shadow_level_ends()[2] == 79.375f);
    s.shadow_level_ends = {{8, 25.25, 60}, false};
    JAGE_CHECK(draw() && renderer.stats().shadow_atlas == atlas && renderer.shadow_level_ends()[2] == 60);
    const auto at = sample(30, 60);
    if (!at.find("texel_mm")) { JAGE_CHECK(false); return; }
    JAGE_CHECK(at.find("level")->as_int() == 2 && at.find("texel_mm")->as_double() == 117.1875);
    JAGE_CHECK(at.find("filter_texels")->as_int() == 7 && at.find("filter_mm")->as_double() == 820.3125);
    JAGE_CHECK(at.find("shadow_estimate")->as_string() == "no" && sample(20, 60).find("shadow_estimate")->as_string() == "weak");
    JAGE_CHECK(sample(4, 60).find("shadow_estimate")->as_string() == "yes" && !sample(251, 60).find("in_range")->as_bool());
    s.shadow_level_ends = {};
    JAGE_CHECK(draw() && level_records(renderer) == automatic);
    s.shadow_distance = 1000;
    JAGE_CHECK(draw() && sample(260, 100).find("texel_mm")->as_double() == 1953.125);
    s.shadow_level_ends = {{8, 40, 300}, false};
    JAGE_CHECK(draw() && renderer.stats().shadow_atlas == atlas);
    const auto far = sample(260, 100);
    JAGE_CHECK(far.find("level") && far.find("level")->as_int() == 2 && far.find("texel_mm")->as_double() == 585.9375);
}

// `jage shadow levels`: each quality scene at each tier, level 0 at the tier's resolution, the texel its diameter over its tile, the suns in half the atlas.
JAGE_TEST(shadows, the_shadow_command_prints_each_tiers_levels_at_its_level_resolution) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    p::ProcessResult res;
    const std::string_view args[] = {"shadow", "levels", "--scenes", "test-scene,lamp-room", "--tiers", "low,medium,high", "--size", "320x180", "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res));
    jage::core::json::Value out;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(res.stdout_text, out, perr) && out.find("rows") != nullptr);
    if (out.find("rows") == nullptr) { std::printf("    %s%s\n", res.stdout_text.c_str(), res.stderr_text.c_str()); return; }
    const jage::core::json::Array& rows = out.find("rows")->as_array();
    JAGE_CHECK(rows.size() == 6);
    std::size_t checked = 0;
    for (const jage::core::json::Value& row : rows) {
        const std::string tier = row.find("tier")->as_string();
        rn::RenderSettings t;
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::quality_preset(tier), t, issues);
        const jage::core::json::Value& lv = *row.find("levels");
        const std::uint32_t top = std::min(t.shadow_level_resolution, t.shadow_atlas / 2);
        const jage::core::json::Array& suns = lv.find("suns")->as_array();
        JAGE_CHECK(suns.size() == 1 && lv.find("sun_share")->as_double() <= 0.5 + 1e-9);
        if (suns.size() != 1) continue;
        const jage::core::json::Array& levels = suns[0].find("levels")->as_array();
        std::string text;
        for (std::size_t k = 0; k < levels.size(); ++k) {
            const jage::core::json::Value& l = levels[k];
            const double radius = l.find("radius")->as_double(), size = static_cast<double>(l.find("size")->as_int());
            const double want = k == 0 || levels.size() <= 2 ? top : top / 2;
            JAGE_CHECK(size == want && std::fabs(l.find("texel")->as_double() - 2 * radius / size) <= 1e-6 * radius);
            text += (text.empty() ? "" : ", ") + std::to_string(static_cast<int>(size)) + " over " + std::to_string(radius).substr(0, 5) + " m";
        }
        JAGE_CHECK(!levels.empty() && std::fabs(levels[0].find("radius")->as_double() - 8) < 1e-6 && !suns[0].find("texel_at")->as_array().empty());
        std::printf("    %s %s: %s\n", row.find("scene")->as_string().c_str(), tier.c_str(), text.c_str());
        ++checked;
    }
    JAGE_CHECK(checked == 6);
    // a cost run takes one to 99999 frames; another word than levels or cost is refused
    const std::string_view zero[] = {"shadow", "cost", "--frames", "0"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, zero, res, 2));
    const std::string_view other[] = {"shadow", "cascades"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, other, res, 2));
}

// `jage shadow cost`, small and short (no time bound): the shadows pass timed, the run without shadows, every cost field finite, the still written.
JAGE_TEST(shadows, the_shadow_cost_command_times_the_shadows_pass_and_the_frame_without_shadows_and_writes_the_stills) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    const jage::test::TempDir tmp("shadow-cost", false);
    const std::string folder = p::join(tmp.path(), "stills");
    p::ProcessResult res;
    const std::string_view args[] = {"shadow", "cost", "--scenes", "lamp-room", "--tiers", "low,high", "--size", "320x180", "--frames", "12", "--out", folder, "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res));
    jage::core::json::Value out;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(res.stdout_text, out, perr) && out.find("rows") != nullptr);
    if (out.find("rows") == nullptr) { std::printf("    %s%s\n", res.stdout_text.c_str(), res.stderr_text.c_str()); return; }
    const jage::core::json::Array& rows = out.find("rows")->as_array();
    JAGE_CHECK(rows.size() == 2);
    for (const jage::core::json::Value& row : rows) {
        const std::string tier = row.find("tier")->as_string();
        const auto ms = [&](const char* field) { const jage::core::json::Value* v = row.find(field); return v != nullptr && v->is_number() ? v->as_double() : -1.0; };
        std::printf("    lamp-room %s: sun passes %.3f ms cached and %.3f ms uncached, frame %.3f and %.3f ms, without shadows %.3f ms (320x180, 12 frames)\n", tier.c_str(), ms("shadow_pass_ms"),
                    ms("shadow_pass_uncached_ms"), ms("frame_ms"), ms("frame_uncached_ms"), ms("frame_without_shadows_ms"));
        // a still scene's cached frames draw no level: their sun passes may take 0
        JAGE_CHECK(std::isfinite(ms("shadow_pass_ms")) && ms("shadow_pass_ms") >= 0);
        for (const char* field : {"shadow_pass_uncached_ms", "frame_ms", "frame_uncached_ms", "frame_without_shadows_ms"}) JAGE_CHECK(std::isfinite(ms(field)) && ms(field) > 0);
        JAGE_CHECK(row.find("scene")->as_string() == "lamp-room" && row.find("frames")->as_int() == 12 && row.find("width")->as_int() == 320 && row.find("height")->as_int() == 180);
        const jage::core::json::Value* levels = row.find("levels");
        JAGE_CHECK(levels != nullptr && levels->find("suns") != nullptr && levels->find("suns")->as_array().size() == 1);
        const std::string png = p::join(folder, "lamp-room-" + tier + ".png");
        p::FileInfo info;
        JAGE_CHECK(row.find("still") != nullptr && row.find("still")->as_string() == png && p::stat(png, info) && info.size > 0);
    }
    JAGE_CHECK(rows.size() == 2 && rows[0].find("tier")->as_string() == "low" && rows[1].find("tier")->as_string() == "high");
    // one frame reads back no GPU time on Metal (frames in flight): an error naming --frames, not a row of zeros
    if (sh.renderer->device().capabilities().backend != jage::rhi::Backend::Metal) return;
    const std::string_view one[] = {"shadow", "cost", "--scenes", "lamp-room", "--tiers", "low", "--size", "320x180", "--frames", "1", "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, one, res, 1));
    JAGE_CHECK(res.stdout_text.empty() && res.stderr_text.find("shadow cost: lamp-room low: the device timed no frame on the GPU in 1 frames; give more --frames") != std::string::npos);
    // four frames on default 3-frame flight resolves post-settle frame 4 on the last iteration: must record it, not drop it
    const std::string_view four[] = {"shadow", "cost", "--scenes", "lamp-room", "--tiers", "low", "--size", "320x180", "--frames", "4", "--json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, four, res, 0));
    jage::core::json::Value out4;
    JAGE_CHECK(jage::core::json::parse(res.stdout_text, out4, perr) && out4.find("rows") != nullptr && out4.find("rows")->as_array().size() == 1);
    if (out4.find("rows") != nullptr && !out4.find("rows")->as_array().empty()) {
        const jage::core::json::Value& r4 = out4.find("rows")->as_array()[0];
        JAGE_CHECK(r4.find("frames")->as_int() == 4 && r4.find("frame_ms")->as_double() > 0 && r4.find("shadow_pass_uncached_ms")->as_double() > 0);
    }
}

// An orthographic camera 60 m above the floor (inside the fitted far end, about 67 m from the camera): no hole in a block's shadow.
JAGE_TEST(shadows, a_top_down_orthographic_camera_60_m_up_sees_no_lit_point_inside_a_shadow) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    ShadowFloorScene scene;
    JAGE_CHECK(scene.build(renderer, 0));
    const sc::Vec3 block{2.0f, 0.5f, 0.0f};
    (void)scene.place(renderer, renderer.meshes().add_primitive("test/shadow-caster", rn::make_cube(1)), block, 0, {4.0f, 1.0f, 4.0f});
    scene.casters.push_back({block, {2.0f, 0.5f, 2.0f}, 0});
    scene.outline_shadows();
    // the orthographic view of the same floor pixels as the scene's perspective one: 1/64 m a pixel
    scene.move(0);
    scene.world.get<jage::scene::Transform>(scene.camera)->position.y = 60;
    rn::Camera* cam = scene.world.get<rn::Camera>(scene.camera);
    cam->orthographic = true;
    cam->ortho_size = ShadowFloorScene::kPixel * static_cast<float>(ShadowFloorScene::kHeight) / 2;
    scene.world.advance_tick();
    rn::RenderSettings s = shadow_floor_settings();
    s.shadow_filter = 1;
    std::vector<float> frame;
    std::string error;
    JAGE_CHECK(renderer.render_to_float(scene.world, s, frame, error));
    if (frame.size() != static_cast<std::size_t>(ShadowFloorScene::kWidth) * ShadowFloorScene::kHeight * 4) return;
    const std::vector<rn::ShadowView> views = renderer.shadow_views();
    std::size_t inside = 0, lit = 0;
    float texel = 0;
    for (std::uint32_t y = 0; y < ShadowFloorScene::kHeight; ++y)
        for (std::uint32_t x = 0; x < ShadowFloorScene::kWidth; ++x) {
            const std::array<float, 2> f = scene.floor_point(x, y, 0);
            if (scene.hidden_from(f, {f[0], 60, f[1]})) continue;
            int level = -1;
            const float margin = shadow_floor_margin(views, scene.relative(renderer, f), -scene.sun.y, level);
            if (level < 0 || scene.shadow_depth(f) <= margin) continue;
            texel = std::max(texel, views[static_cast<std::size_t>(level)].texel_world);
            ++inside;
            if (frame[(static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + x) * 4] > 0.1f) ++lit;
        }
    std::printf("    %zu levels, the floor read at texels up to %.3f m: %zu of %zu points inside the shadows lit\n", views.size(), static_cast<double>(texel), lit, inside);
    JAGE_CHECK(inside > 2000 && lit == 0);
}

// A floor point in the blend between two levels under a camera walking 1/48 m a frame (1.25 m/s at 60 Hz): its term changes by 2/255 at most.
JAGE_TEST(shadows, a_floor_point_in_the_blend_between_two_levels_changes_by_at_most_2_of_255_a_frame) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    ShadowFloorScene scene;
    JAGE_CHECK(scene.build(renderer, 0));
    scene.world.get<jage::scene::Transform>(scene.floor)->scale = {60, 1, 60};
    // eight posts 4 m out: their shadows cross the blend between the first two levels
    const std::uint32_t cube = renderer.meshes().add_primitive("test/shadow-caster", rn::make_cube(1));
    for (int a = 0; a < 8; ++a) {
        const float ang = static_cast<float>(a) * 0.785398f;
        const sc::Vec3 at{4.0f * std::cos(ang), 1.0f, 4.0f * std::sin(ang)};
        (void)scene.place(renderer, cube, at, 0, {0.3f, 2.0f, 0.3f});
        scene.casters.push_back({at, {0.15f, 1.0f, 0.15f}, 0});
    }
    scene.outline_shadows();
    const rn::RenderSettings s = shadow_floor_settings();
    // straight down from where a pixel is 1/48 m of floor; each frame the camera moves one pixel along x
    constexpr float kStep = 1.0f / 48;
    const float height = kStep * static_cast<float>(ShadowFloorScene::kHeight) / (2 * std::tan(30.0f * 3.14159265f / 180));
    std::vector<float> frame, prev;
    std::string error;
    std::size_t band = 0, over = 0, moved = 0, penumbra = 0;
    float largest = 0;
    for (int k = 0; k <= 16; ++k) {
        const sc::Vec3 eye = scene.pose({static_cast<float>(k) * kStep, height, 0}, 0, -90);
        JAGE_CHECK(renderer.render_to_float(scene.world, s, frame, error));
        if (frame.size() != static_cast<std::size_t>(ShadowFloorScene::kWidth) * ShadowFloorScene::kHeight * 4) return;
        std::vector<float> radii;
        for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0) radii.push_back(v.sphere_radius);
        if (k > 0)
            for (std::uint32_t y = 2; y + 2 < ShadowFloorScene::kHeight; ++y)
                for (std::uint32_t x = 2; x + 3 < ShadowFloorScene::kWidth; ++x) {
                    std::array<float, 2> f{}, g{};
                    if (!ShadowFloorScene::floor_hit(eye, 0, -90, x, y, f) || scene.hidden_from(f, eye)) continue;
                    // the same floor point one pixel to the right in the frame before
                    const sc::Vec3 was{eye.x - kStep, eye.y, eye.z};
                    if (!ShadowFloorScene::floor_hit(was, 0, -90, x + 1, y, g) || std::fabs(f[0] - g[0]) > 1e-3f || std::fabs(f[1] - g[1]) > 1e-3f) continue;
                    const float d = std::sqrt((f[0] - eye.x) * (f[0] - eye.x) + eye.y * eye.y + (f[1] - eye.z) * (f[1] - eye.z));
                    bool in_band = false;
                    for (std::size_t i = 0; i + 1 < radii.size(); ++i) in_band = in_band || (d >= 0.65f * radii[i] && d <= radii[i]);
                    if (!in_band) continue;
                    ++band;
                    const float now = frame[(static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + x) * 4];
                    if (now > 0.05f && now < 0.95f) ++penumbra;
                    const float change = std::fabs(frame[(static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + x) * 4] - prev[(static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + x + 1) * 4]);
                    largest = std::max(largest, change);
                    if (change > 0) ++moved;
                    if (change > 2.0f / 255.0f) ++over;
                }
        prev = frame;
    }
    std::printf("    16 steps of 1/48 m: %zu floor points in the blends (%zu in a penumbra), %zu changed, %zu by more than 2/255, largest %.4f (%.2f / 255)\n", band, penumbra, moved, over, static_cast<double>(largest), static_cast<double>(largest * 255));
    JAGE_CHECK(band > 50000 && penumbra > 2000 && over == 0);
}

namespace {
std::uint32_t sun_receiver_graph(rn::Renderer& renderer) {
    const auto graph = jage::shadergraph::new_graph("sun-receiver", jage::shadergraph::TargetMaterial::Lit);
    std::vector<std::string> issues;
    const auto material = rn::add_graph_material(renderer.materials(), renderer.textures(), "sun-receiver/graph", graph, "sun-receiver/graph",
                                                 jage::shadergraph::default_material(graph, "sun-receiver/graph", "sun-receiver/graph"), rn::MaterialTextureLoader{}, jage::shadergraph::GenerateOptions{}, issues);
    JAGE_CHECK(issues.empty() && material != 0);
    return material;
}

void only_direct_sun(jage::ecs::World& world) {
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<rn::Environment>()};
    rn::Environment* env = world.get<rn::Environment>(world.create(types));
    env->ambient_mode = rn::AmbientMode::Flat;
    env->ambient_sky_color = {0, 0, 0, 1};
    env->ambient_intensity = 0;
    env->reflection_intensity = 0;
    world.advance_tick();
}

rn::RenderSettings narrow_sun_settings() {
    rn::RenderSettings s = shadow_floor_settings();
    s.debug_view = 0;
    s.shadow_atlas = 2048;
    s.shadow_level_resolution = 1024;
    s.shadow_penumbra = rn::ShadowPenumbraTier::Off;
    s.contact_shadows = rn::ContactShadowsTier::Off;
    s.ambient_occlusion = rn::AmbientOcclusionForm::Off;
    return s;
}
}  // namespace

JAGE_TEST(shadows, the_reduced_graph_keeps_the_grazing_suns_edge_across_two_levels) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& r = *sh.renderer;
    ShadowFloorScene scene;
    scene.sun_pitch = -13;
    scene.sun_yaw = 90;
    scene.only = {{{0, 0.25f, 0}, {5, 0.02f, 0.15f}, 0.25f}};
    JAGE_CHECK(scene.build(r, 0));
    r.bind_material(scene.world.get_read<rn::MeshRenderer>(scene.floor)->material.id, sun_receiver_graph(r));
    scene.world.get<rn::MeshRenderer>(scene.caster_entities.front())->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
    only_direct_sun(scene.world);
    rn::RenderSettings s = narrow_sun_settings();
    s.shadow_level_ends = {{6, 0, 0}, false};
    s.shadow_levels = 2;
    std::string error;
    std::vector<float> open, full, reduced;
    s.shadows = false;
    JAGE_CHECK(r.render_to_float(scene.world, s, open, error));
    s.shadows = true;
    for (const std::uint32_t filter : {1u, 0u}) {
        s.shadow_filter = filter;
        s.low_forms = false;
        JAGE_CHECK(r.render_to_float(scene.world, s, full, error));
        s.low_forms = true;
        JAGE_CHECK(r.render_to_float(scene.world, s, reduced, error));
        if (open.size() != static_cast<std::size_t>(s.width) * s.height * 4 || full.size() != open.size() || reduced.size() != open.size()) return;
        std::size_t lit = 0, dark = 0, edge = 0, acne = 0;
        float worst = 0;
        for (std::uint32_t y = 0; y < s.height; ++y)
            for (std::uint32_t x = 0; x < s.width; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * s.width + x) * 4;
                if (!(open[i] > 1e-4f)) continue;
                const float a = full[i] / open[i], b = reduced[i] / open[i];
                worst = std::max(worst, std::fabs(a - b));
                if (a > 0.99f) { ++lit; if (b < 0.9f) ++acne; }
                if (a < 0.01f) ++dark;
                const auto f = scene.floor_point(x, y, 0);
                const float d = std::sqrt(f[0] * f[0] + f[1] * f[1] + scene.height * scene.height);
                if (d > 0.87f * 6 && d < 5.9f && a > 0.05f && a < 0.95f) ++edge;
            }
        std::printf("    filter %u: %zu lit, %zu dark, %zu partial in blend, %zu acne, largest change %.6f\n", filter, lit, dark, edge, acne, static_cast<double>(worst));
        JAGE_CHECK(lit > 50000 && dark > 1000 && edge > 50 && acne == 0 && worst <= 1.0f / 255);
    }
}

// Light that reaches a surface keeps it lit: the floor outside every shadow under a grazing sun, at the desktop's and the low tier's texels and both filters.
JAGE_TEST(shadows, a_floor_lit_by_a_grazing_sun_shows_no_acne_at_any_tier) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    struct Case { float pitch; std::uint32_t atlas, pcf, level_resolution; };
    for (const Case& c : {Case{-13, 4096, 3, 2048}, Case{-5, 4096, 3, 2048}, Case{-5, 4096, 1, 2048}, Case{-13, 2048, 1, 512}, Case{-5, 2048, 1, 512}, Case{-3, 2048, 1, 512}}) {
        ShadowFloorScene scene;
        scene.sun_pitch = c.pitch;
        JAGE_CHECK(scene.build(*sh.renderer, 0));
        rn::RenderSettings s = shadow_floor_settings();
        s.shadow_atlas = c.atlas; s.shadow_filter = c.pcf; s.shadow_level_resolution = c.level_resolution;
        std::vector<float> frame;
        std::string error;
        scene.move(0);
        JAGE_CHECK(sh.renderer->render_to_float(scene.world, s, frame, error));
        if (frame.size() != static_cast<std::size_t>(ShadowFloorScene::kWidth) * ShadowFloorScene::kHeight * 4) return;
        const std::vector<rn::ShadowView> views = sh.renderer->shadow_views();
        std::size_t lit = 0, acne = 0;
        float darkest = 1;
        for (std::uint32_t y = 0; y < ShadowFloorScene::kHeight; ++y)
            for (std::uint32_t x = 0; x < ShadowFloorScene::kWidth; ++x) {
                const std::array<float, 2> f = scene.floor_point(x, y, 0);
                if (scene.hidden(f, 0)) continue;
                int level = -1;
                const float margin = shadow_floor_margin(views, scene.relative(*sh.renderer, f), -scene.sun.y, level);
                if (level < 0 || scene.shadow_depth(f) > -margin) continue;
                ++lit;
                const float term = frame[(static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + x) * 4];
                darkest = std::min(darkest, term);
                if (term < 0.9f) ++acne;
            }
        std::printf("    sun %.0f degrees, atlas %u, pcf %u: %zu of %zu lit floor points below 0.9 (darkest %.3f)\n", static_cast<double>(-c.pitch), c.atlas, c.pcf, acne, lit, static_cast<double>(darkest));
        JAGE_CHECK(lit > 50000 && acne == 0);
    }
}

// The blend into the next level ends before level k's filter clamps to its tile: no point that takes some of level k reads it displaced.
JAGE_TEST(shadows, no_point_in_the_blend_between_levels_reads_a_level_where_its_filter_clamps_to_the_tile) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    ShadowFloorScene scene;
    JAGE_CHECK(scene.build(renderer, 0));
    scene.world.get<jage::scene::Transform>(scene.floor)->scale = {60, 1, 60};
    struct Case { std::uint32_t atlas, pcf, level_resolution; };
    std::size_t band_total = 0, clamped_total = 0;
    for (const Case& c : {Case{4096, 3, 2048}, Case{4096, 0, 2048}, Case{2048, 1, 512}}) {
        rn::RenderSettings s = shadow_floor_settings();
        s.width = 64; s.height = 36;
        s.shadow_atlas = c.atlas; s.shadow_filter = c.pcf; s.shadow_level_resolution = c.level_resolution;
        std::vector<float> frame;
        std::string error;
        const sc::Vec3 start{-3.0f, 1.7f, 0.5f};
        scene.pose(start, 0, -20);
        JAGE_CHECK(renderer.render_to_float(scene.world, s, frame, error));
        std::vector<rn::ShadowView> first;
        for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0) first.push_back(v);
        if (first.size() < 2) { JAGE_CHECK(first.size() >= 2); return; }
        // the light's tile axes as shadows.cpp takes them
        const sc::Vec3 dir = first[0].forward;
        const sc::Vec3 up = std::fabs(dir.y) < 0.99f ? sc::Vec3{0, 1, 0} : sc::Vec3{1, 0, 0};
        sc::Vec3 ax{dir.y * up.z - dir.z * up.y, dir.z * up.x - dir.x * up.z, dir.x * up.y - dir.y * up.x};
        const float al = std::sqrt(ax.x * ax.x + ax.y * ax.y + ax.z * ax.z);
        ax = {ax.x / al, ax.y / al, ax.z / al};
        const sc::Vec3 ay{ax.y * dir.z - ax.z * dir.y, ax.z * dir.x - ax.x * dir.z, ax.x * dir.y - ax.y * dir.x};
        // directions in the tile's plane and over the sphere
        std::vector<sc::Vec3> dirs;
        for (int a = 0; a < 64; ++a) {
            const float ang = static_cast<float>(a) * 6.2831853f / 64, ca = std::cos(ang), sa = std::sin(ang);
            dirs.push_back({ax.x * ca + ay.x * sa, ax.y * ca + ay.y * sa, ax.z * ca + ay.z * sa});
        }
        for (int i = 0; i < 1024; ++i) {
            const float y = 1 - 2 * (static_cast<float>(i) + 0.5f) / 1024, rr = std::sqrt(std::max(0.0f, 1 - y * y)), ph = static_cast<float>(i) * 2.3999632f;
            dirs.push_back({rr * std::cos(ph), y, rr * std::sin(ph)});
        }
        const float grid = first[first.size() - 2].texel_world;
        std::size_t band = 0, clamped = 0;
        for (int k = 0; k < 16; ++k) {
            // the eye at quarters of the second last level's texel across the light, so every level's snapped centre sits at many offsets
            const float ox = static_cast<float>(k % 4) * grid / 4, oy = static_cast<float>(k / 4) * grid / 4;
            const sc::Vec3 eye = scene.pose({start.x + ax.x * ox + ay.x * oy, start.y + ax.y * ox + ay.y * oy, start.z + ax.z * ox + ay.z * oy}, 0, -20);
            JAGE_CHECK(renderer.render_to_float(scene.world, s, frame, error));
            std::vector<rn::ShadowView> views;
            for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0) views.push_back(v);
            const sc::Vec3 ro = renderer.render_origin();
            const sc::Vec3 cam{static_cast<float>(static_cast<double>(eye.x) - static_cast<double>(ro.x)), static_cast<float>(static_cast<double>(eye.y) - static_cast<double>(ro.y)), static_cast<float>(static_cast<double>(eye.z) - static_cast<double>(ro.z))};
            const auto inside = [&](const rn::ShadowView& v, const sc::Vec3& p) {
                const sc::Vec3 d{p.x - v.sphere_centre.x, p.y - v.sphere_centre.y, p.z - v.sphere_centre.z};
                return d.x * d.x + d.y * d.y + d.z * d.z < v.sphere_radius * v.sphere_radius;
            };
            for (std::size_t li = 0; li + 1 < views.size(); ++li) {
                const rn::ShadowView& v = views[li];
                const float margin = static_cast<float>(v.filter) + 1.5f, size = static_cast<float>(v.size);
                std::vector<float> dists;
                for (int i = 0; i < 48; ++i) dists.push_back(0.87f * v.sphere_radius + (v.blend_end - 0.87f * v.sphere_radius) * static_cast<float>(i) / 48);
                for (int i = 1; i <= 40; ++i) dists.push_back(v.blend_end - static_cast<float>(i) * v.texel_world / 8);
                for (const sc::Vec3& dv : dirs)
                    for (const float d : dists) {
                        const sc::Vec3 p{cam.x + dv.x * d, cam.y + dv.y * d, cam.z + dv.z * d};
                        std::size_t level = views.size();
                        for (std::size_t j = 0; j < views.size() && level == views.size(); ++j) if (inside(views[j], p)) level = j;
                        if (level != li || !inside(views[li + 1], p) || d >= v.blend_end) continue;
                        ++band;
                        const sc::Vec4 q = v.view_projection.transform({p.x - v.sphere_centre.x, p.y - v.sphere_centre.y, p.z - v.sphere_centre.z, 1});
                        const float u = (q.x / q.w * 0.5f + 0.5f) * size, w = (0.5f - q.y / q.w * 0.5f) * size;
                        if (u < margin || u > size - margin || w < margin || w > size - margin) ++clamped;
                    }
            }
        }
        std::printf("    atlas %u, pcf %u: %zu points in the blends that take some of their own level, %zu of them read it where the filter clamps to the tile\n", c.atlas, c.pcf, band, clamped);
        band_total += band; clamped_total += clamped;
    }
    JAGE_CHECK(band_total > 100000 && clamped_total == 0);
}

namespace {
// A floor, a caster standing on it with its far foot on the line x = 0, one light, and a camera straight down over the floor beside the foot at 1/256 m a pixel.
struct ContactScene {
    static constexpr std::uint32_t kWidth = 640, kHeight = 360;
    static constexpr float kPixel = 1.0f / 256;
    jage::ecs::World world;
    jage::ecs::Entity light, camera;
    float eye_x = 0;
    std::uint64_t next_id = 578001;
    sc::Vec3 half{};
    void place(rn::Renderer& r, std::uint32_t mesh, std::uint32_t material, const sc::Vec3& p, const sc::Vec3& scale) {
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e = world.create(types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = p; t->scale = scale;
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++;
        r.bind_mesh(mr->mesh.id, mesh);
        r.bind_material(mr->material.id, material);
    }
    // the caster's half extents, x across its foot; the light: a sun at `elevation` degrees shining along +x, or a lamp at `lamp` of `kind`
    bool build(rn::Renderer& r, const sc::Vec3& caster_half, float elevation, rn::LightKind kind = rn::LightKind::Directional, const sc::Vec3& lamp = {}) {
        half = caster_half;
        const std::uint32_t plane = r.meshes().add_primitive("test/contact-floor", rn::make_plane(1, 1));
        const std::uint32_t cube = r.meshes().add_primitive("test/contact-caster", rn::make_cube(1));
        rn::GpuMaterial m;
        m.sampler = r.textures().sampler();
        m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.6f;
        const std::uint32_t material = r.materials().add("test/contact-floor", m, "Lit", false, false);
        place(r, plane, material, {0, 0, 0}, {40, 1, 40});
        place(r, cube, material, {-half.x, half.y, 0}, {2 * half.x, 2 * half.y, 2 * half.z});
        const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        light = world.create(light_types);
        rn::Light* l = world.get<rn::Light>(light);
        l->kind = kind; l->shadows = true;
        jage::scene::Transform* lt = world.get<jage::scene::Transform>(light);
        if (kind == rn::LightKind::Directional) {
            rn::set_reference_intensity(*l, 2);
            for (const float yaw : {-90.0f, 90.0f}) {
                lt->rotation = rn::quat_from_euler_degrees(-elevation, yaw, 0);
                if (rn::rotate(lt->rotation, {0, 0, -1}).x > 0.5f) break;
            }
            const sc::Vec3 sun = rn::rotate(lt->rotation, {0, 0, -1});
            JAGE_CHECK(sun.x > 0.5f && std::fabs(sun.z) < 1e-4f);
        } else {
            lt->position = lamp;
            l->range = 10; rn::set_reference_intensity(*l, 4);
            if (kind == rn::LightKind::Spot) { l->spot_angle = 90; lt->rotation = rn::quat_from_euler_degrees(-30, -90, 0); if (rn::rotate(lt->rotation, {0, 0, -1}).x < 0.5f) lt->rotation = rn::quat_from_euler_degrees(-30, 90, 0); }
        }
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        camera = world.create(cam_types);
        jage::scene::Transform* eye = world.get<jage::scene::Transform>(camera);
        eye_x = 0.3f * static_cast<float>(kWidth) * kPixel;
        eye->position = {eye_x, kPixel * static_cast<float>(kHeight) / (2 * std::tan(30.0f * 3.14159265f / 180)), 0};
        eye->rotation = {-0.70710678f, 0, 0, 0.70710678f};
        world.advance_tick();
        return true;
    }
    // the widest lit gap between the foot and the shadow along +x over the caster's middle rows, to the first shadowed pixel's near edge (no shadow: `reach`)
    [[nodiscard]] float gap(rn::Renderer& r, const rn::RenderSettings& s, float reach) {
        std::vector<float> frame;
        std::string error;
        JAGE_CHECK(r.render_to_float(world, s, frame, error));
        if (frame.size() != static_cast<std::size_t>(kWidth) * kHeight * 4) return reach;
        float widest = 0;
        for (std::uint32_t y = 0; y < kHeight; ++y) {
            const float z = (static_cast<float>(y) + 0.5f - static_cast<float>(kHeight) / 2) * kPixel;
            if (std::fabs(z) > 0.6f * half.z) continue;
            float g = reach;
            for (std::uint32_t x = 0; x < kWidth; ++x) {
                const float fx = (static_cast<float>(x) + 0.5f - static_cast<float>(kWidth) / 2) * kPixel + eye_x;
                if (fx < 0 || fx > reach) continue;
                if (frame[(static_cast<std::size_t>(y) * kWidth + x) * 4] < 0.5f) { g = fx - kPixel / 2; break; }
            }
            widest = std::max(widest, g);
        }
        return widest;
    }
};
}  // namespace

// The caster raster bias kept (depth 1, slope 1.5) under a grazing sun: the lit gap between a caster's foot and its shadow, a box and a 2 cm panel.
JAGE_TEST(shadows, a_caster_on_the_floor_keeps_its_shadows_contact_under_a_grazing_sun) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    struct Case { float elevation; std::uint32_t atlas, pcf, level_resolution; };
    float worst = 0;
    for (const sc::Vec3 half : {sc::Vec3{0.2f, 0.2f, 0.3f}, sc::Vec3{0.01f, 0.15f, 0.4f}})
        for (const Case& c : {Case{13, 4096, 3, 2048}, Case{5, 4096, 3, 2048}, Case{3, 4096, 3, 2048}, Case{13, 2048, 1, 512}, Case{5, 2048, 1, 512}, Case{3, 2048, 1, 512}}) {
            ContactScene scene;
            JAGE_CHECK(scene.build(*sh.renderer, half, c.elevation));
            rn::RenderSettings s = shadow_floor_settings();
            s.width = ContactScene::kWidth; s.height = ContactScene::kHeight;
            s.shadow_atlas = c.atlas; s.shadow_filter = c.pcf; s.shadow_level_resolution = c.level_resolution;
            const float g = scene.gap(*sh.renderer, s, 1.0f);
            const rn::ShadowView* level = nullptr;
            for (const rn::ShadowView& v : sh.renderer->shadow_views()) if (v.kind == 0 && level == nullptr) level = &v;
            if (level == nullptr) { JAGE_CHECK(level != nullptr); return; }
            const float texels = g / level->texel_world;
            std::printf("    %s, sun %.0f degrees, atlas %u, pcf %u: gap %.1f mm, %.2f texels of %.1f mm\n", half.x > 0.1f ? "box 40 cm" : "panel 2 cm", static_cast<double>(c.elevation), c.atlas, c.pcf, static_cast<double>(g * 1000), static_cast<double>(texels), static_cast<double>(level->texel_world * 1000));
            worst = std::max(worst, texels);
        }
    std::printf("    widest gap: %.2f texels of level 0\n", static_cast<double>(worst));
    JAGE_CHECK(worst <= 1.0f);
}

namespace {
// whether the segment from a to b passes through the box lo..hi grown by g on every side
bool segment_hits_box(const sc::Vec3& a, const sc::Vec3& b, const sc::Vec3& lo, const sc::Vec3& hi, float g) {
    const float o[3] = {a.x, a.y, a.z}, d[3] = {b.x - a.x, b.y - a.y, b.z - a.z}, l[3] = {lo.x - g, lo.y - g, lo.z - g}, h[3] = {hi.x + g, hi.y + g, hi.z + g};
    float t0 = 0, t1 = 1;
    for (int k = 0; k < 3; ++k) {
        if (std::fabs(d[k]) < 1e-9f) { if (o[k] < l[k] || o[k] > h[k]) return false; continue; }
        float ta = (l[k] - o[k]) / d[k], tb = (h[k] - o[k]) / d[k];
        if (ta > tb) std::swap(ta, tb);
        t0 = std::max(t0, ta); t1 = std::min(t1, tb);
        if (t0 > t1) return false;
    }
    return true;
}
}  // namespace

namespace {
// A closed room of 4 x 3 x 4 m, walls 25 cm thick under a roof that covers them, the sun shining along +x: shadow terms of the +x wall inside and the -x wall outside.
struct RoofedRoom {
    static constexpr float kHalf = 2, kHeight = 3, kWall = 0.25f;
    ContactScene scene;
    sc::Vec3 eye{};
    float wall = 0;  // the seen wall's plane, x
    bool build(rn::Renderer& r, float elevation, float roof, bool inside, std::uint32_t material = 0) {
        if (!scene.build(r, {kHalf + kWall, roof / 2, kHalf + kWall}, 45)) return false;
        const std::uint32_t cube = r.meshes().add_primitive("test/contact-caster", rn::make_cube(1));
        rn::GpuMaterial m;
        m.sampler = r.textures().sampler();
        if (material == 0) material = r.materials().add("test/contact-floor", m, "Lit", false, false);
        const float mid = kHalf + kWall / 2, side = 2 * (kHalf + kWall);
        scene.place(r, cube, material, {0, kHeight + roof / 2, 0}, {side, roof, side});
        for (const float d : {-1.0f, 1.0f}) {
            scene.place(r, cube, material, {d * mid, kHeight / 2, 0}, {kWall, kHeight, side});
            scene.place(r, cube, material, {0, kHeight / 2, d * mid}, {2 * kHalf, kHeight, kWall});
        }
        eye = inside ? sc::Vec3{1.2f, kHeight - 0.25f, 0} : sc::Vec3{-kHalf - kWall - 0.8f, kHeight - 0.25f, 0};
        wall = inside ? kHalf : -kHalf - kWall;
        jage::scene::Transform* t = scene.world.get<jage::scene::Transform>(scene.camera);
        t->position = eye;
        t->rotation = rn::quat_from_euler_degrees(0, -90, 0);
        if (rn::rotate(t->rotation, {0, 0, -1}).x < 0) t->rotation = rn::quat_from_euler_degrees(0, 90, 0);
        rn::Light* l = scene.world.get<rn::Light>(scene.light);
        l->soft_shadows = true; l->source_angle = 0.53f;
        jage::scene::Transform* lt = scene.world.get<jage::scene::Transform>(scene.light);
        for (const float yaw : {-90.0f, 90.0f}) {
            lt->rotation = rn::quat_from_euler_degrees(-elevation, yaw, 0);
            if (rn::rotate(lt->rotation, {0, 0, -1}).x > 0) break;
        }
        const sc::Vec3 sun = rn::rotate(lt->rotation, {0, 0, -1});
        if (sun.x <= 0.05f || std::fabs(sun.z) > 1e-4f) return false;
        scene.world.advance_tick();
        return true;
    }
    // the wall's height at a pixel, negative where the pixel shows another surface
    [[nodiscard]] float height_at(std::uint32_t x, std::uint32_t y) const {
        const float k = 2 * std::tan(30.0f * 3.14159265f / 180) / static_cast<float>(ContactScene::kHeight), d = wall - eye.x;
        const float up = (static_cast<float>(ContactScene::kHeight) / 2 - static_cast<float>(y) - 0.5f) * k * d, along = (static_cast<float>(x) + 0.5f - static_cast<float>(ContactScene::kWidth) / 2) * k * d;
        return std::fabs(along) < kHalf - 0.01f && eye.y + up < kHeight - 0.002f ? eye.y + up : -1.0f;
    }
};
}  // namespace

JAGE_TEST(shadows, the_reduced_graph_keeps_the_joint_of_a_roof_and_wall_dark) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& r = *sh.renderer;
    RoofedRoom room;
    JAGE_CHECK(room.build(r, 85, 0.125f, true, sun_receiver_graph(r)));
    only_direct_sun(room.scene.world);
    rn::RenderSettings s = narrow_sun_settings();
    s.width = ContactScene::kWidth;
    s.height = ContactScene::kHeight;
    s.low_forms = true;
    std::string error;
    std::vector<float> open, frame;
    s.shadows = false;
    JAGE_CHECK(r.render_to_float(room.scene.world, s, open, error));
    s.shadows = true;
    for (const std::uint32_t filter : {1u, 0u}) {
        s.shadow_filter = filter;
        JAGE_CHECK(r.render_to_float(room.scene.world, s, frame, error));
        if (frame.size() != static_cast<std::size_t>(s.width) * s.height * 4 || open.size() != frame.size()) return;
        std::size_t seen = 0, leaks = 0;
        for (std::uint32_t y = 0; y < s.height; ++y)
            for (std::uint32_t x = 0; x < s.width; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * s.width + x) * 4;
                if (room.height_at(x, y) < 0 || !(open[i] > 1e-4f)) continue;
                ++seen;
                if (frame[i] > 0.02f * open[i]) ++leaks;
            }
        std::printf("    filter %u: %zu of %zu points on the inner wall lit\n", filter, leaks, seen);
        JAGE_CHECK(seen > 20000 && leaks == 0);
    }
}

// Under a closed roof no point of a wall takes sun up to the joint, at every filter and penumbra; the same sun lights the outer wall without acne.
JAGE_TEST(shadows, a_roof_on_its_walls_lets_no_sun_through_the_joint_and_the_outer_wall_stays_lit) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    struct Tier { const char* name; std::uint32_t atlas, pcf, level_resolution; rn::ShadowPenumbraTier penumbra; };
    const Tier tiers[] = {{"hard", 4096, 0, 2048, rn::ShadowPenumbraTier::Off}, {"narrow", 2048, 1, 1024, rn::ShadowPenumbraTier::Off}, {"narrow, 512", 2048, 1, 512, rn::ShadowPenumbraTier::Off}, {"5x5", 4096, 2, 2048, rn::ShadowPenumbraTier::Off},
                          {"7x7", 4096, 3, 2048, rn::ShadowPenumbraTier::Off}, {"penumbra medium", 4096, 3, 2048, rn::ShadowPenumbraTier::Medium}, {"penumbra high", 4096, 3, 2048, rn::ShadowPenumbraTier::High}};
    std::size_t leaks = 0, dark = 0;
    for (const Tier& c : tiers)
        for (const float elevation : {85.0f, 75.0f, 45.0f})
            for (const bool inside : {true, false}) {
                RoofedRoom room;
                JAGE_CHECK(room.build(*sh.renderer, elevation, 0.125f, inside));
                rn::RenderSettings s = shadow_floor_settings();
                s.width = ContactScene::kWidth; s.height = ContactScene::kHeight;
                s.shadow_atlas = c.atlas; s.shadow_filter = c.pcf; s.shadow_level_resolution = c.level_resolution; s.shadow_penumbra = c.penumbra;
                std::vector<float> frame;
                std::string error;
                JAGE_CHECK(sh.renderer->render_to_float(room.scene.world, s, frame, error));
                if (frame.size() != static_cast<std::size_t>(ContactScene::kWidth) * ContactScene::kHeight * 4) return;
                // at 85 degrees the outer wall dims to 0.79 below the roof's edge, with this fix and without it
                const float least = elevation > 80 ? 0.75f : 0.9f;
                std::size_t seen = 0, wrong = 0;
                float worst = inside ? 0.0f : 1.0f, lowest = RoofedRoom::kHeight;
                for (std::uint32_t y = 0; y < ContactScene::kHeight; ++y)
                    for (std::uint32_t x = 0; x < ContactScene::kWidth; ++x) {
                        const float h = room.height_at(x, y);
                        if (h < 0) continue;
                        ++seen;
                        const float term = frame[(static_cast<std::size_t>(y) * ContactScene::kWidth + x) * 4];
                        worst = inside ? std::max(worst, term) : std::min(worst, term);
                        if (inside ? term > 0.02f : term < least) { ++wrong; lowest = std::min(lowest, h); }
                    }
                std::printf("    %s, sun %.0f degrees, %s: %zu of %zu points %s (worst %.3f), down to %.1f cm under the joint\n", c.name, static_cast<double>(elevation), inside ? "inside" : "outside", wrong, seen, inside ? "lit" : "darker than the bound",
                            static_cast<double>(worst), static_cast<double>((RoofedRoom::kHeight - lowest) * 100));
                JAGE_CHECK(seen > 20000);
                (inside ? leaks : dark) += wrong;
            }
    std::printf("    %zu points inside lit, %zu points of the outer wall darker than the bound\n", leaks, dark);
    JAGE_CHECK(leaks == 0);
    JAGE_CHECK(dark == 0);
}

// A 1 cm panel half a metre from a lamp of 10 m range, 30 cm and 4 cm over the floor, desktop and low tiles: the shadow keeps its contact,
// the floor it shadows reads dark (no lift) and the floor it does not shadow shows no acne.
JAGE_TEST(shadows, a_thin_panel_beside_a_lamp_keeps_its_shadow_and_its_contact) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    struct Tier { std::uint32_t atlas, pcf; };
    float worst = 0;
    std::size_t lit_total = 0, acne_total = 0, dark_total = 0, leak_total = 0;
    for (const rn::LightKind kind : {rn::LightKind::Point, rn::LightKind::Spot})
        for (const Tier tier : {Tier{4096, 3}, Tier{2048, 1}})
            for (const float up : {0.3f, 0.04f}) {
                ContactScene scene;
                const sc::Vec3 lamp{-0.5f, up, 0};
                JAGE_CHECK(scene.build(*sh.renderer, {0.005f, 0.1f, 0.3f}, 0, kind, lamp));
                rn::RenderSettings s = shadow_floor_settings();
                s.width = ContactScene::kWidth; s.height = ContactScene::kHeight;
                s.shadow_atlas = tier.atlas; s.shadow_filter = tier.pcf;
                std::vector<float> frame;
                std::string error;
                JAGE_CHECK(sh.renderer->render_to_float(scene.world, s, frame, error));
                if (frame.size() != static_cast<std::size_t>(ContactScene::kWidth) * ContactScene::kHeight * 4) return;
                std::uint32_t size = 0, filter = 0;
                for (const rn::ShadowView& v : sh.renderer->shadow_views()) if (v.kind != 0) { size = v.size; filter = v.filter; }
                if (size == 0) { JAGE_CHECK(size != 0); return; }
                const sc::Vec3 forward = kind == rn::LightKind::Spot ? rn::rotate(scene.world.get_read<jage::scene::Transform>(scene.light)->rotation, {0, 0, -1}) : sc::Vec3{1, 0, 0};
                // one texel of the view at a floor point's depth along it (a point light: the face's major axis)
                const auto texel_at = [&](const sc::Vec3& f) {
                    const sc::Vec3 d{f.x - lamp.x, f.y - lamp.y, f.z - lamp.z};
                    const float depth = kind == rn::LightKind::Spot ? d.x * forward.x + d.y * forward.y + d.z * forward.z : std::max(std::fabs(d.x), std::max(std::fabs(d.y), std::fabs(d.z)));
                    return 2.0f * depth / static_cast<float>(size);  // a 90 degree spot's tan(45) is 1, as a cube face's
                };
                // acne: floor points the panel cannot shadow by the filter's reach and one texel, inside the light's reach and cone, below 0.9
                const sc::Vec3 lo{-0.01f, 0, -0.3f}, hi{0, 0.2f, 0.3f}, eye{scene.eye_x, ContactScene::kPixel * static_cast<float>(ContactScene::kHeight) / (2 * std::tan(30.0f * 3.14159265f / 180)), 0};
                std::size_t lit = 0, acne = 0, dark = 0, leak = 0;
                float darkest = 1, brightest = 0;
                for (std::uint32_t y = 0; y < ContactScene::kHeight; ++y)
                    for (std::uint32_t x = 0; x < ContactScene::kWidth; ++x) {
                        const sc::Vec3 f{(static_cast<float>(x) + 0.5f - static_cast<float>(ContactScene::kWidth) / 2) * ContactScene::kPixel + scene.eye_x, 0, (static_cast<float>(y) + 0.5f - static_cast<float>(ContactScene::kHeight) / 2) * ContactScene::kPixel};
                        const sc::Vec3 d{f.x - lamp.x, f.y - lamp.y, f.z - lamp.z};
                        const float dist = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
                        if (dist < 0.06f || dist > 0.9f * 10) continue;
                        if (kind == rn::LightKind::Spot && (d.x * forward.x + d.y * forward.y + d.z * forward.z) < std::cos(40.0f * 3.14159265f / 180) * dist) continue;
                        if (segment_hits_box(f, eye, lo, hi, 0.005f)) continue;
                        const float term = frame[(static_cast<std::size_t>(y) * ContactScene::kWidth + x) * 4];
                        if (segment_hits_box(f, lamp, lo, hi, (static_cast<float>(filter) + 2.5f) * texel_at(f) + 0.002f)) {
                            // shadow: the ray to the lamp crosses the panel's lit face a texel above its foot and the filter's reach inside its top and ends
                            if (f.x <= 0) continue;
                            const float k = (lo.x - f.x) / (lamp.x - f.x);
                            const sc::Vec3 c{lo.x, f.y + (lamp.y - f.y) * k, f.z + (lamp.z - f.z) * k};
                            const float reach = (static_cast<float>(filter) + 2.5f) * texel_at(c) + 0.002f;
                            if (c.y < texel_at(c) || c.y > hi.y - reach || std::fabs(c.z) > hi.z - reach) continue;
                            ++dark;
                            brightest = std::max(brightest, term);
                            if (term >= 0.5f) ++leak;
                            continue;
                        }
                        ++lit;
                        darkest = std::min(darkest, term);
                        if (term < 0.9f) ++acne;
                    }
                lit_total += lit; acne_total += acne; dark_total += dark; leak_total += leak;
                const char* name = kind == rn::LightKind::Point ? "point light" : "spot light";
                std::printf("    %s %.0f cm up, atlas %u, pcf %u, tiles of %u: %zu of %zu lit floor points below 0.9 (darkest %.3f), %zu of %zu shadowed at 0.5 or above (brightest %.3f)", name, static_cast<double>(up * 100), tier.atlas, filter, size, acne, lit, static_cast<double>(darkest), leak, dark, static_cast<double>(brightest));
                const float g = scene.gap(*sh.renderer, s, 0.5f);
                const float t = texel_at({0, 0, 0});
                // the gap as the lamp sees it: its width across the ray, in texels of the view at the foot (the floor meets the ray at asin(up / distance))
                const float seen = g * up / std::sqrt(lamp.x * lamp.x + up * up) / t;
                std::printf(", contact gap %.1f mm, %.2f texels at the foot along the floor, %.2f across the ray\n", static_cast<double>(g * 1000), static_cast<double>(g / t), static_cast<double>(seen));
                worst = std::max(worst, seen);
            }
    std::printf("    %zu of %zu lit floor points below 0.9; %zu of %zu shadowed floor points at 0.5 or above; widest contact gap %.2f texels across the ray\n", acne_total, lit_total, leak_total, dark_total, static_cast<double>(worst));
    JAGE_CHECK(lit_total > 100000 && acne_total == 0);
    JAGE_CHECK(dark_total > 10000 && leak_total == 0);
    JAGE_CHECK(worst <= 1.0f);
}

namespace {
// a scene of `count` shadowed suns over a wide floor: each sun's level sizes, and the texels all levels take
std::map<std::uint32_t, std::vector<std::uint32_t>> sun_level_sizes(rn::Renderer& renderer, std::uint32_t count, std::uint32_t atlas, std::uint64_t& area) {
    ShadowFloorScene scene;
    JAGE_CHECK(scene.build(renderer, 0));
    scene.world.get<jage::scene::Transform>(scene.floor)->scale = {60, 1, 60};
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    for (std::uint32_t k = 1; k < count; ++k) {
        const jage::ecs::Entity e = scene.world.create(light_types);
        scene.world.get<jage::scene::Transform>(e)->rotation = rn::quat_from_euler_degrees(-40, 150.0f - 37.0f * static_cast<float>(k), 0);
        rn::Light* l = scene.world.get<rn::Light>(e);
        l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 1); l->shadows = true;
    }
    rn::RenderSettings s = shadow_floor_settings();
    s.shadow_atlas = atlas;
    std::vector<float> frame;
    std::string error;
    scene.pose({-3.0f, 1.7f, 0.5f}, 40, -20);
    JAGE_CHECK(renderer.render_to_float(scene.world, s, frame, error));
    std::map<std::uint32_t, std::vector<std::uint32_t>> suns;
    area = 0;
    for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0) { suns[v.light].push_back(v.size); area += static_cast<std::uint64_t>(v.size) * v.size; }
    return suns;
}
}  // namespace

// The suns' budget halves the largest level first, the outermost among equals: two suns keep 1024 on every level, three halve levels 3 and 2,
// and nine at an atlas of 1024 stop at the 128 floor beyond half the atlas and keep every level.
JAGE_TEST(shadows, the_suns_halve_their_largest_level_first_and_stop_at_the_floor) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    struct Case { std::uint32_t suns, atlas; std::vector<std::uint32_t> sizes; };
    const Case cases[] = {{1, 4096, {2048, 1024, 1024, 1024}}, {2, 4096, {1024, 1024, 1024, 1024}}, {3, 4096, {1024, 1024, 512, 512}}, {9, 1024, {128, 128, 128, 128}}};
    std::size_t wrong = 0;
    for (const Case& c : cases) {
        std::uint64_t area = 0;
        const auto suns = sun_level_sizes(*sh.renderer, c.suns, c.atlas, area);
        std::size_t matched = 0;
        for (const auto& [light, sizes] : suns) matched += sizes == c.sizes ? 1u : 0u;
        std::printf("    %u suns at an atlas of %u: %zu of %zu with", c.suns, c.atlas, matched, suns.size());
        for (const std::uint32_t v : suns.empty() ? std::vector<std::uint32_t>{} : suns.begin()->second) std::printf(" %u", v);
        std::printf(" texels, %llu of %llu texels in half the atlas\n", static_cast<unsigned long long>(area), static_cast<unsigned long long>(static_cast<std::uint64_t>(c.atlas) * c.atlas / 2));
        wrong += suns.size() == c.suns && matched == c.suns ? 0u : 1u;
    }
    JAGE_CHECK(wrong == 0);
}

// Three shadowed suns: each keeps every level inside half the atlas, the outer levels smaller, and each level moves only when the eye crosses its own texel grid.
JAGE_TEST(shadows, three_shadowed_suns_keep_every_level_in_half_the_atlas_and_their_levels_stay_put) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    ShadowFloorScene scene;
    JAGE_CHECK(scene.build(renderer, 0));
    scene.world.get<jage::scene::Transform>(scene.floor)->scale = {60, 1, 60};
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    for (const float yaw : {150.0f, -100.0f}) {
        const jage::ecs::Entity e = scene.world.create(light_types);
        scene.world.get<jage::scene::Transform>(e)->rotation = rn::quat_from_euler_degrees(-40, yaw, 0);
        rn::Light* l = scene.world.get<rn::Light>(e);
        l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 1); l->shadows = true;
    }
    const rn::RenderSettings s = shadow_floor_settings();
    std::vector<float> frame;
    std::string error;
    const sc::Vec3 start{-3.0f, 1.7f, 0.5f};
    scene.pose(start, 40, -20);
    JAGE_CHECK(renderer.render_to_float(scene.world, s, frame, error));
    std::map<std::uint32_t, std::vector<rn::ShadowView>> suns;
    std::uint64_t area = 0;
    for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0) { suns[v.light].push_back(v); area += static_cast<std::uint64_t>(v.size) * v.size; }
    const std::uint64_t half = static_cast<std::uint64_t>(s.shadow_atlas) * s.shadow_atlas / 2;
    const std::size_t levels = suns.empty() ? 0 : suns.begin()->second.size();
    std::size_t full = 0;
    for (const auto& [light, views] : suns) {
        std::printf("    sun %u:", light);
        for (const rn::ShadowView& v : views) std::printf(" %u", v.size);
        std::printf(" texels\n");
        full += views.size() == levels ? 1u : 0u;
    }
    std::printf("    %zu suns with all %zu levels, %llu of %llu texels (half the atlas)\n", full, levels, static_cast<unsigned long long>(area), static_cast<unsigned long long>(half));
    JAGE_CHECK(suns.size() == 3 && full == 3 && levels == 4 && area <= half);
    for (const auto& [light, views] : suns) JAGE_CHECK(views.size() == 4 && views[0].size == 1024 && views[1].size == 1024 && views[2].size == 512 && views[3].size == 512);
    // sub-texel moves of the eye: a level's record changes exactly where the eye crosses that level's texel grid along its own light
    const float t0 = suns.begin()->second[0].texel_world;
    std::size_t steps = 0, crossings = 0, mismatched = 0;
    std::map<std::uint32_t, std::vector<std::vector<std::uint32_t>>> was;
    std::map<std::uint32_t, std::vector<std::array<long long, 3>>> was_cell;
    for (int k = 0; k <= 32; ++k) {
        const float d = static_cast<float>(k) * t0 / 16;
        const sc::Vec3 eye = scene.pose({start.x + d, start.y + 0.37f * d, start.z + 0.61f * d}, 40, -20);
        JAGE_CHECK(renderer.render_to_float(scene.world, s, frame, error));
        std::map<std::uint32_t, std::size_t> index;
        for (const rn::ShadowView& v : renderer.shadow_views()) {
            if (v.kind != 0) continue;
            const sc::Vec3 dir = v.forward;
            const sc::Vec3 up = std::fabs(dir.y) < 0.99f ? sc::Vec3{0, 1, 0} : sc::Vec3{1, 0, 0};
            sc::Vec3 ax{dir.y * up.z - dir.z * up.y, dir.z * up.x - dir.x * up.z, dir.x * up.y - dir.y * up.x};
            const float al = std::sqrt(ax.x * ax.x + ax.y * ax.y + ax.z * ax.z);
            ax = {ax.x / al, ax.y / al, ax.z / al};
            const sc::Vec3 ay{ax.y * dir.z - ax.z * dir.y, ax.z * dir.x - ax.x * dir.z, ax.x * dir.y - ax.y * dir.x};
            const double texel = 2.0 * static_cast<double>(v.sphere_radius) / static_cast<double>(v.size);
            const auto along = [&](const sc::Vec3& a) { return std::llround((static_cast<double>(eye.x) * static_cast<double>(a.x) + static_cast<double>(eye.y) * static_cast<double>(a.y) + static_cast<double>(eye.z) * static_cast<double>(a.z)) / texel); };
            const std::array<long long, 3> c{along(ax), along(ay), along(dir)};
            std::vector<std::uint32_t> rec;
            for (const float f : v.view_projection.m) rec.push_back(std::bit_cast<std::uint32_t>(f));
            for (const float f : {v.sphere_centre.x, v.sphere_centre.y, v.sphere_centre.z}) rec.push_back(std::bit_cast<std::uint32_t>(f));
            const std::size_t li = index[v.light]++;
            auto& wr = was[v.light];
            auto& wc = was_cell[v.light];
            if (li < wr.size()) {
                ++steps;
                const bool crossed = c != wc[li], changed = rec != wr[li];
                crossings += crossed ? 1u : 0u;
                mismatched += crossed != changed ? 1u : 0u;
                wr[li] = rec; wc[li] = c;
            } else { wr.push_back(rec); wc.push_back(c); }
        }
    }
    std::printf("    %zu level steps of 1/16 texel: %zu crossed the level's grid, %zu changed the record elsewhere or kept it at a crossing\n", steps, crossings, mismatched);
    JAGE_CHECK(steps >= 32 * 3 * levels && crossings > 0 && mismatched == 0);
}

// The low profile with 100 shadowed point lamps (600 views, more than a constant buffer of 64 KiB holds): each darkens the floor under its caster.
JAGE_TEST(shadows, the_low_profile_gives_every_view_past_512_its_record_and_every_lamp_its_shadow) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!rn::runs_low_profile(dev->capabilities().backend)) { std::printf("%s", rn::kLowProfileSkipped); return; }
    if (!jage::jobs::started()) jage::jobs::start();
    const std::string previous_profile = jage::shaders::default_profile();
    jage::shaders::set_default_profile("low");
    struct Restore { std::string p; ~Restore() { jage::shaders::set_default_profile(p); } } restore{previous_profile};
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    jage::ecs::World world;
    const std::uint32_t plane = renderer.meshes().add_primitive("test/records-floor", rn::make_plane(1, 1));
    const std::uint32_t cube = renderer.meshes().add_primitive("test/records-caster", rn::make_cube(1));
    rn::GpuMaterial m;
    m.sampler = renderer.textures().sampler();
    m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.6f;
    const std::uint32_t material = renderer.materials().add("test/records-floor", m, "Lit", false, false);
    std::uint64_t next_id = 578301;
    auto place = [&](std::uint32_t mesh, const sc::Vec3& p, const sc::Vec3& scale) {
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e = world.create(types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = p; t->scale = scale;
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++;
        renderer.bind_mesh(mr->mesh.id, mesh);
        renderer.bind_material(mr->material.id, material);
    };
    place(plane, {0, 0, 0}, {60, 1, 60});
    // ten by ten lamps 2 m apart, each 0.6 m over the floor with a 20 cm cube halfway down, reaching 0.9 m
    std::vector<sc::Vec3> lamps;
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    for (int i = 0; i < 100; ++i) {
        const sc::Vec3 at{(static_cast<float>(i % 10) - 4.5f) * 2, 0.6f, (static_cast<float>(i / 10) - 4.5f) * 2};
        lamps.push_back(at);
        place(cube, {at.x, 0.3f, at.z}, {0.2f, 0.2f, 0.2f});
        const jage::ecs::Entity e = world.create(light_types);
        world.get<jage::scene::Transform>(e)->position = at;
        rn::Light* l = world.get<rn::Light>(e);
        l->kind = rn::LightKind::Point; l->range = 0.9f; rn::set_reference_intensity(*l, 2); l->shadows = true;
    }
    // straight down from 20 m: a pixel is 64 mm of floor
    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    jage::scene::Transform* eye = world.get<jage::scene::Transform>(world.create(cam_types));
    constexpr std::uint32_t kW = 640, kH = 360;
    const float height = 20, pixel = 2 * height * std::tan(30.0f * 3.14159265f / 180) / static_cast<float>(kH);
    eye->position = {0, height, 0};
    eye->rotation = {-0.70710678f, 0, 0, 0.70710678f};
    world.advance_tick();
    rn::RenderSettings s;
    s.width = kW; s.height = kH; s.msaa = 1; s.post = false; s.max_lights_per_cluster = 16;
    std::vector<float> frame;
    JAGE_CHECK(renderer.render_to_float(world, s, frame, error));
    if (frame.size() != static_cast<std::size_t>(kW) * kH * 4) return;
    const auto at = [&](float x, float z) {
        const long px = std::lround(x / pixel + static_cast<float>(kW) / 2 - 0.5f), py = std::lround(z / pixel + static_cast<float>(kH) / 2 - 0.5f);
        return frame[(static_cast<std::size_t>(py) * kW + static_cast<std::size_t>(px)) * 4];
    };
    std::size_t shadowed = 0, lit = 0;
    for (const sc::Vec3& l : lamps) {
        // toward the camera from the lamp, so the camera's ray to the floor point leaves the cube behind
        const float n = std::sqrt(l.x * l.x + l.z * l.z), nx = -l.x / n, nz = -l.z / n;
        const float under = at(l.x + 0.2f * nx, l.z + 0.2f * nz), beside = at(l.x + 0.5f * nx, l.z + 0.5f * nz);
        lit += beside > 0.01f ? 1u : 0u;
        shadowed += under < 0.25f * beside ? 1u : 0u;
    }
    std::printf("    %u shadow views (a constant buffer of 64 KiB held 512); of 100 lamps %zu light the floor beside their cube and %zu darken it under the cube\n", renderer.stats().shadow_views, lit, shadowed);
    JAGE_CHECK(renderer.stats().shadow_views > 512 && lit == 100 && shadowed == 100);
}

// The fitted far end and its hysteresis were one value per renderer: a second camera handed its own to the first.
JAGE_TEST(shadows, each_camera_keeps_its_own_fitted_levels) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    ShadowFloorScene scene;
    JAGE_CHECK(scene.build(renderer, 0));
    scene.world.get<jage::scene::Transform>(scene.floor)->scale = {2, 1, 2};
    // a second camera farther out: its far end lies one quarter octave above the first one's
    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity second = scene.world.create(cam_types);
    scene.pose({0, 0, 7.6f}, 0, 0);
    jage::scene::Transform* t = scene.world.get<jage::scene::Transform>(second);
    t->position = {0, 0, 9.2f};
    scene.world.advance_tick();
    rn::RenderSettings first = shadow_floor_settings(), other = first;
    first.frame_camera = scene.camera.id();
    other.frame_camera = second.id();
    std::vector<float> frame;
    std::string error;
    JAGE_CHECK(renderer.render_to_float(scene.world, first, frame, error));
    const float near_far = renderer.shadow_level_ends()[3];
    JAGE_CHECK(renderer.render_to_float(scene.world, other, frame, error));
    const float far_far = renderer.shadow_level_ends()[3];
    JAGE_CHECK(renderer.render_to_float(scene.world, first, frame, error));
    const float again = renderer.shadow_level_ends()[3];
    std::printf("    far ends: first camera %.3f m, second %.3f m, first again %.3f m\n", static_cast<double>(near_far), static_cast<double>(far_far), static_cast<double>(again));
    JAGE_CHECK(far_far > near_far && again == near_far);
}

// Point faces of an eighth of the atlas beside the doubled first cascade fit three point lights, and a light without room went unshadowed silently.
JAGE_TEST(shadows, a_sun_and_eight_shadowed_point_lights_each_keep_their_shadow) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    jage::ecs::World world;
    const std::uint32_t plane = renderer.meshes().add_primitive("test/shadow-floor", rn::make_plane(1, 1));
    const std::uint32_t cube = renderer.meshes().add_primitive("test/shadow-caster", rn::make_cube(1));
    rn::GpuMaterial m;
    m.sampler = renderer.textures().sampler();
    m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.6f;
    const std::uint32_t material = renderer.materials().add("test/shadow-floor", m, "Lit", false, false);
    const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    std::uint64_t next_id = 566001;
    auto place = [&](std::uint32_t mesh, const sc::Vec3& p, const sc::Vec3& scale) {
        const jage::ecs::Entity e = world.create(mesh_types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = p; t->scale = scale;
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++;
        renderer.bind_mesh(mr->mesh.id, mesh);
        renderer.bind_material(mr->material.id, material);
    };
    place(plane, {0, 0, 0}, {24, 1, 12});
    // a sun shining from below the floor: it takes its cascades and lights nothing on top
    const jage::ecs::Entity sun = world.create(light_types);
    world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(60, 30, 0);
    rn::Light* sl = world.get<rn::Light>(sun);
    sl->kind = rn::LightKind::Directional; rn::set_reference_intensity(*sl, 1); sl->shadows = true;
    // eight cells 5 m apart, each a lamp 1 m up and a wall 0.6 m beside it
    std::vector<sc::Vec3> lamps;
    for (int i = 0; i < 8; ++i) {
        const sc::Vec3 c{-7.5f + 5.0f * static_cast<float>(i % 4), 1.0f, i < 4 ? -2.5f : 2.5f};
        lamps.push_back(c);
        place(cube, {c.x + 0.6f, 1.0f, c.z}, {0.1f, 2.0f, 2.0f});
        const jage::ecs::Entity l = world.create(light_types);
        world.get<jage::scene::Transform>(l)->position = c;
        rn::Light* pl = world.get<rn::Light>(l);
        pl->kind = rn::LightKind::Point; rn::set_reference_intensity(*pl, 3); pl->range = 2.5f; pl->shadows = true;
    }
    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity camera = world.create(cam_types);
    world.get<jage::scene::Transform>(camera)->position = {0, 30, 0};  // high enough that no wall hides a floor point
    world.get<jage::scene::Transform>(camera)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    world.advance_tick();
    rn::RenderSettings s = shadow_floor_settings();
    s.debug_view = 0;
    std::vector<float> frame;
    std::string error;
    JAGE_CHECK(renderer.render_to_float(world, s, frame, error));
    std::size_t faces = 0;
    for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 1) ++faces;
    // per lamp: the floor 1.4 m behind its wall against the floor 1.4 m on its open side, the same distance from it
    const sc::Vec3 eye{0, 30, 0};
    auto luminance_at = [&](float wx, float wz) {
        float best = 1e9f, value = 0;
        for (std::uint32_t y = 0; y < ShadowFloorScene::kHeight; ++y)
            for (std::uint32_t x = 0; x < ShadowFloorScene::kWidth; ++x) {
                std::array<float, 2> f{};
                if (!ShadowFloorScene::floor_hit(eye, 0, -90, x, y, f)) continue;
                const float d = (f[0] - wx) * (f[0] - wx) + (f[1] - wz) * (f[1] - wz);
                if (d < best) { best = d; const float* q = &frame[(static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + x) * 4]; value = q[0] + q[1] + q[2]; }
            }
        return value;
    };
    std::size_t shadowed = 0;
    for (const sc::Vec3& c : lamps) {
        const float behind = luminance_at(c.x + 1.4f, c.z), open = luminance_at(c.x - 1.4f, c.z);
        if (behind * 2 < open) ++shadowed;
    }
    std::printf("    %zu point faces in the atlas, %zu of 8 lamps dark behind their wall\n", faces, shadowed);
    JAGE_CHECK(faces == 48 && shadowed == 8);
}

JAGE_TEST(shadows, a_mesh_renderer_with_receive_shadows_false_stays_lit_inside_directional_and_local_shadows) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    const std::uint32_t plane = renderer.meshes().add_primitive("test/recv-shadow-plane", rn::make_plane(1, 1));
    const std::uint32_t cube = renderer.meshes().add_primitive("test/recv-shadow-caster", rn::make_cube(1));
    rn::GpuMaterial m;
    m.sampler = renderer.textures().sampler();
    m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.7f;
    const std::uint32_t material = renderer.materials().add("test/recv-shadow-mat", m, "Lit", false, false);
    const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};

    const sc::Vec3 eye{0, 12, 0};
    auto sample_luma = [&](const std::vector<float>& frame, float wx, float wz) {
        float best = 1e9f, value = 0;
        for (std::uint32_t y = 0; y < ShadowFloorScene::kHeight; ++y)
            for (std::uint32_t x = 0; x < ShadowFloorScene::kWidth; ++x) {
                std::array<float, 2> f{};
                if (!ShadowFloorScene::floor_hit(eye, 0, -90, x, y, f)) continue;
                const float d = (f[0] - wx) * (f[0] - wx) + (f[1] - wz) * (f[1] - wz);
                if (d < best) { best = d; const float* q = &frame[(static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + x) * 4]; value = q[0] + q[1] + q[2]; }
            }
        return value;
    };

    auto run_case = [&](bool local_point) {
        jage::ecs::World world;
        std::uint64_t next_id = local_point ? 573201 : 573101;
        auto place = [&](std::uint32_t mesh, const sc::Vec3& p, const sc::Vec3& scale, bool recv, rn::ShadowCastingMode cast) {
            const jage::ecs::Entity e = world.create(mesh_types);
            jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
            t->position = p; t->scale = scale;
            rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
            mr->mesh.id = next_id++; mr->material.id = 573001;
            mr->receive_shadows = recv;
            mr->shadow_casting_mode = cast;
            renderer.bind_mesh(mr->mesh.id, mesh);
            renderer.bind_material(mr->material.id, material);
            return e;
        };
        // Two identical receivers sharing one Lit material inside the caster's shadow: left receives shadows, right does not.
        place(plane, {-2.0f, 0.0f, 0.0f}, {2.5f, 1.0f, 2.5f}, true, rn::ShadowCastingMode::Off);
        place(plane, { 2.0f, 0.0f, 0.0f}, {2.5f, 1.0f, 2.5f}, false, rn::ShadowCastingMode::Off);
        // Open reference receiver outside the caster's shadow.
        place(plane, { 0.0f, 0.0f, 4.0f}, {2.5f, 1.0f, 2.5f}, true, rn::ShadowCastingMode::Off);
        // ShadowsOnly occluder directly above left and right receivers (unobstructed from the top-down camera).
        place(cube, {0.0f, 1.5f, 0.0f}, {8.0f, 0.2f, 3.0f}, true, rn::ShadowCastingMode::ShadowsOnly);

        const jage::ecs::Entity light = world.create(light_types);
        if (!local_point) {
            world.get<jage::scene::Transform>(light)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
            rn::Light* dl = world.get<rn::Light>(light);
            dl->kind = rn::LightKind::Directional; rn::set_reference_intensity(*dl, 3.0f); dl->shadows = true;
        } else {
            world.get<jage::scene::Transform>(light)->position = {0.0f, 3.5f, 0.0f};
            rn::Light* pl = world.get<rn::Light>(light);
            pl->kind = rn::LightKind::Point; rn::set_reference_intensity(*pl, 12.0f); pl->range = 12.0f; pl->shadows = true;
        }
        const jage::ecs::Entity camera = world.create(cam_types);
        world.get<jage::scene::Transform>(camera)->position = eye;
        world.get<jage::scene::Transform>(camera)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        rn::Camera* cam = world.get<rn::Camera>(camera);
        cam->clear_flags = rn::CameraClearFlags::SolidColor;
        cam->clear_color = {0, 0, 0, 1};
        world.advance_tick();
        rn::RenderSettings s = shadow_floor_settings();
        s.debug_view = 0;
        std::vector<float> frame;
        std::string error;
        JAGE_CHECK(renderer.render_to_float(world, s, frame, error));
        const float left = sample_luma(frame, -2.0f, 0.0f);
        const float right = sample_luma(frame, 2.0f, 0.0f);
        const float open = sample_luma(frame, 0.0f, 4.0f);
        std::printf("    %s: shadowed=%.4f no_recv=%.4f open=%.4f\n", local_point ? "point" : "sun", static_cast<double>(left), static_cast<double>(right), static_cast<double>(open));
        JAGE_CHECK(left * 2.0f < open);
        JAGE_CHECK(right > left * 2.0f);
        if (!local_point) JAGE_CHECK(right > open * 0.9f);
    };
    run_case(false);
    run_case(true);
}

namespace {
// The fill scene: a floor, a slab that shadows its -x half from an overhead red sun, a green fill from the side.
struct FillCase {
    bool reduced = false, use_main = false, fill_shadows = false, fill_first = false, recv_shadows = true;
    float shadow_strength = 1.0f;
    std::uint32_t sun_layers = 0xFFFFFFFFu, plane_layers = 0xFFFFFFFFu, fill_layers = 0xFFFFFFFFu;
};
struct FillFrame {
    std::vector<float> hdr;
    std::vector<std::uint8_t> ldr;
    std::array<float, 3> shadowed{}, lit{};  // under the slab, beside it
    std::uint32_t views = 0;
    bool reduced = false;
};
const sc::Vec3 kFillEye{0, 12, 0};
struct FillMeshes { std::uint32_t plane = 0, cube = 0, material = 0; };
const FillMeshes& fill_meshes(rn::Renderer& renderer) {
    static FillMeshes m;
    if (m.plane != 0) return m;
    m.plane = renderer.meshes().add_primitive("test/dir-fill-plane", rn::make_plane(1, 1));
    m.cube = renderer.meshes().add_primitive("test/dir-fill-caster", rn::make_cube(1));
    rn::GpuMaterial gm;
    gm.sampler = renderer.textures().sampler();
    gm.base_color[0] = gm.base_color[1] = gm.base_color[2] = 0.7f;
    gm.smoothness = 0.5f;
    m.material = renderer.materials().add("test/dir-fill-mat", gm, "Lit", false, false);
    return m;
}
std::array<float, 3> fill_sample(const std::vector<float>& frame, float wx, float wz) {
    float best = 1e9f;
    std::array<float, 3> rgb{0, 0, 0};
    if (frame.size() != static_cast<std::size_t>(ShadowFloorScene::kWidth) * ShadowFloorScene::kHeight * 4) return rgb;
    for (std::uint32_t y = 0; y < ShadowFloorScene::kHeight; ++y)
        for (std::uint32_t x = 0; x < ShadowFloorScene::kWidth; ++x) {
            std::array<float, 2> f{};
            if (!ShadowFloorScene::floor_hit(kFillEye, 0, -90, x, y, f)) continue;
            const float d = (f[0] - wx) * (f[0] - wx) + (f[1] - wz) * (f[1] - wz);
            if (d < best) { best = d; const float* q = &frame[(static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + x) * 4]; rgb = {q[0], q[1], q[2]}; }
        }
    return rgb;
}
// the floor and the slab of the fill scene, and a black flat ambient
rn::Environment* fill_ground(rn::Renderer& renderer, jage::ecs::World& world, bool recv_shadows, std::uint32_t plane_layers) {
    const FillMeshes& m = fill_meshes(renderer);
    const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::TypeId env_types[] = {jage::ecs::type_id<rn::Environment>()};
    rn::Environment* env = world.get<rn::Environment>(world.create(env_types));
    env->ambient_mode = rn::AmbientMode::Flat;
    env->ambient_sky_color = {0, 0, 0, 1};
    env->ambient_intensity = 0.0f;
    env->reflection_intensity = 0.0f;
    auto place = [&](std::uint64_t id, std::uint32_t mesh, const sc::Vec3& pos, const sc::Vec3& scale, bool recv, std::uint32_t layers, rn::ShadowCastingMode cast) {
        const jage::ecs::Entity e = world.create(mesh_types);
        world.get<jage::scene::Transform>(e)->position = pos;
        world.get<jage::scene::Transform>(e)->scale = scale;
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = id; mr->material.id = 574001;
        mr->receive_shadows = recv;
        mr->layers = layers;
        mr->shadow_casting_mode = cast;
        renderer.bind_mesh(mr->mesh.id, mesh);
        renderer.bind_material(mr->material.id, m.material);
    };
    place(574101, m.plane, {0.0f, 0.0f, 0.0f}, {10.0f, 1.0f, 10.0f}, recv_shadows, plane_layers, rn::ShadowCastingMode::Off);
    place(574102, m.cube, {-2.5f, 2.0f, 0.0f}, {3.0f, 0.4f, 3.0f}, true, 0xFFFFFFFFu, rn::ShadowCastingMode::ShadowsOnly);
    return env;
}
void fill_camera(jage::ecs::World& world) {
    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity cam_e = world.create(cam_types);
    world.get<jage::scene::Transform>(cam_e)->position = kFillEye;
    world.get<jage::scene::Transform>(cam_e)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    rn::Camera* cam = world.get<rn::Camera>(cam_e);
    cam->clear_flags = rn::CameraClearFlags::SolidColor;
    cam->clear_color = {0, 0, 0, 1};
}
FillFrame render_fill(rn::Renderer& renderer, const FillCase& opt, bool with_ldr = false) {
    FillFrame out;
    jage::ecs::World world;
    (void)fill_ground(renderer, world, opt.recv_shadows, opt.plane_layers);
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    auto add_sun = [&] {
        const jage::ecs::Entity sun_e = world.create(light_types);
        world.get<jage::scene::Transform>(sun_e)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        rn::Light* sun = world.get<rn::Light>(sun_e);
        sun->kind = rn::LightKind::Directional; sun->color = {1.0f, 0.0f, 0.0f};
        rn::set_reference_intensity(*sun, 4.0f); sun->shadows = true;
        sun->shadow_strength = opt.shadow_strength; sun->layers = opt.sun_layers;
    };
    auto add_fill = [&] {
        const jage::ecs::Entity fill_e = world.create(light_types);
        world.get<jage::scene::Transform>(fill_e)->rotation = rn::quat_from_euler_degrees(-35, 180, 0);
        rn::Light* fill = world.get<rn::Light>(fill_e);
        fill->kind = rn::LightKind::Directional; fill->color = {0.0f, 1.0f, 0.0f};
        rn::set_reference_intensity(*fill, 2.0f); fill->shadows = opt.fill_shadows;
        fill->use_main_light_shadow = opt.use_main; fill->layers = opt.fill_layers;
    };
    if (opt.fill_first) { add_fill(); add_sun(); } else { add_sun(); add_fill(); }
    fill_camera(world);
    world.advance_tick();
    rn::RenderSettings s = shadow_floor_settings();
    s.debug_view = 0;
    s.sh_evaluation = opt.reduced ? rn::ShEvaluation::Mixed : rn::ShEvaluation::PerPixel;
    std::string error;
    JAGE_CHECK(renderer.render_to_float(world, s, out.hdr, error));
    out.views = renderer.stats().shadow_views;
    for (const rn::Bucket& b : renderer.buckets()) if (b.program == 0 && (b.variant & rn::kLitReduced) != 0u) out.reduced = true;
    if (with_ldr) JAGE_CHECK(renderer.render_to_image(world, s, out.ldr, error));
    out.shadowed = fill_sample(out.hdr, -2.5f, 0.0f);
    out.lit = fill_sample(out.hdr, 2.5f, 0.0f);
    return out;
}
void print_fill(const char* what, bool reduced, const FillFrame& f) {
    std::printf("    %s (%s): shadowed (%.4f, %.4f), lit (%.4f, %.4f), %u views\n", what, reduced ? "reduced" : "clustered", static_cast<double>(f.shadowed[0]), static_cast<double>(f.shadowed[1]),
                static_cast<double>(f.lit[0]), static_cast<double>(f.lit[1]), f.views);
}
}  // namespace

JAGE_TEST(shadows, directional_fill_option_round_trips_through_json_and_reads_false_from_a_file_without_it) {
    rn::link_renderer_components();
    const jage::schema::Type* lt = jage::schema::find_type("Light");
    JAGE_CHECK(lt != nullptr);
    if (lt == nullptr) return;
    rn::Light src;
    src.use_main_light_shadow = true;
    const jage::core::json::Value jv = jage::schema::to_json(*lt, &src);
    JAGE_CHECK(jv.find("use_main_light_shadow") != nullptr && jv.find("use_main_light_shadow")->as_bool());
    rn::Light dst;
    std::vector<jage::schema::Issue> issues;
    JAGE_CHECK(jage::schema::from_json(*lt, jv, &dst, issues) && issues.empty() && dst.use_main_light_shadow);
    jage::core::json::Value old_v2;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({"kind":"Directional","shadows":false})", old_v2, perr));
    rn::Light legacy;
    legacy.use_main_light_shadow = true;
    issues.clear();
    JAGE_CHECK(jage::schema::from_json(*lt, old_v2, &legacy, issues) && issues.empty() && !legacy.use_main_light_shadow);
}

JAGE_TEST(shadows, directional_fill_reuses_main_light_shadow_on_lit_and_reduced) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    // the low shader profile has the reduced form alone
    const bool low = sh.renderer->low_forms(rn::RenderSettings{});
    if (low) std::printf("    the device's shader profile is the low one: both rounds draw the reduced form\n");
    for (const bool reduced : {false, true}) {
        const FillFrame off = render_fill(*sh.renderer, {.reduced = reduced});
        const FillFrame on = render_fill(*sh.renderer, {.reduced = reduced, .use_main = true});
        // off, the fill is as bright under the slab as beside it; on, it is dark under the slab and unchanged beside it
        const bool ok = off.reduced == (reduced || low) && on.reduced == (reduced || low) && off.lit[0] > 0.5f && off.lit[1] > 0.2f && off.shadowed[0] < 0.01f && std::fabs(off.shadowed[1] - off.lit[1]) < 1e-3f &&
                        on.shadowed[1] < 0.01f * on.lit[1] && std::fabs(on.lit[1] - off.lit[1]) < 1e-3f;
        if (!ok) { print_fill("off", reduced, off); print_fill("on", reduced, on); }
        JAGE_CHECK(ok);
    }
}

JAGE_TEST(shadows, directional_fill_follows_the_main_lights_shadow_strength) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    for (const bool reduced : {false, true}) {
        const FillFrame half = render_fill(*sh.renderer, {.reduced = reduced, .use_main = true, .shadow_strength = 0.5f});
        const float sun_ratio = half.shadowed[0] / half.lit[0], fill_ratio = half.shadowed[1] / half.lit[1];
        const bool ok = std::fabs(sun_ratio - 0.5f) < 0.02f && std::fabs(fill_ratio - sun_ratio) < 0.01f;
        if (!ok) print_fill("strength 0.5", reduced, half);
        JAGE_CHECK(ok);
    }
}

JAGE_TEST(shadows, directional_fill_with_shadows_on_adds_no_shadow_views) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    for (const bool reduced : {false, true}) {
        const FillFrame sun_only = render_fill(*sh.renderer, {.reduced = reduced});
        const FillFrame on = render_fill(*sh.renderer, {.reduced = reduced, .use_main = true});
        const FillFrame both = render_fill(*sh.renderer, {.reduced = reduced, .use_main = true, .fill_shadows = true});
        const bool ok = sun_only.views > 0 && on.views == sun_only.views && both.views == sun_only.views && both.hdr == on.hdr;
        if (!ok) { print_fill("sun's views", reduced, sun_only); print_fill("option", reduced, on); print_fill("option and shadows", reduced, both); }
        JAGE_CHECK(ok);
    }
}

JAGE_TEST(shadows, directional_fill_is_independent_of_the_light_order) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    for (const bool reduced : {false, true}) {
        const FillFrame sun_first = render_fill(*sh.renderer, {.reduced = reduced, .use_main = true});
        const FillFrame fill_first = render_fill(*sh.renderer, {.reduced = reduced, .use_main = true, .fill_first = true});
        const bool ok = !sun_first.hdr.empty() && fill_first.hdr.size() == sun_first.hdr.size() && std::memcmp(fill_first.hdr.data(), sun_first.hdr.data(), sun_first.hdr.size() * sizeof(float)) == 0;
        if (!ok) { print_fill("sun first", reduced, sun_first); print_fill("fill first", reduced, fill_first); }
        JAGE_CHECK(ok);
    }
}

JAGE_TEST(shadows, directional_fill_takes_the_shadow_of_a_main_light_masked_off_the_receiver) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    for (const bool reduced : {false, true}) {
        const FillFrame f = render_fill(*sh.renderer, {.reduced = reduced, .use_main = true, .sun_layers = 0x2u, .plane_layers = 0x1u, .fill_layers = 0x1u});
        // the sun adds no red to the floor, and the fill is still dark under the slab
        const bool ok = f.lit[0] < 1e-4f && f.lit[1] > 0.2f && f.shadowed[1] < 0.01f * f.lit[1];
        if (!ok) print_fill("masked sun", reduced, f);
        JAGE_CHECK(ok);
    }
}

JAGE_TEST(shadows, directional_fill_stays_lit_on_a_receiver_without_receive_shadows) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    for (const bool reduced : {false, true}) {
        const FillFrame f = render_fill(*sh.renderer, {.reduced = reduced, .use_main = true, .recv_shadows = false});
        const bool ok = f.lit[0] > 0.5f && f.lit[1] > 0.2f && std::fabs(f.shadowed[0] - f.lit[0]) < 1e-3f && std::fabs(f.shadowed[1] - f.lit[1]) < 1e-3f;
        if (!ok) print_fill("receive_shadows false", reduced, f);
        JAGE_CHECK(ok);
    }
}

// Two suns throw the slab's shadow to opposite sides, so the shadows cross under it: each sun is dark in its own shadow alone, whichever is the main light.
JAGE_TEST(shadows, two_suns_with_crossed_shadows_each_keep_their_own) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    if (sh.renderer->low_forms(rn::RenderSettings{})) {
        std::printf("    the device's shader profile is the low one: it shadows the main light alone\n");
        return;
    }
    for (const bool red_first : {true, false}) {
        jage::ecs::World world;
        (void)fill_ground(*sh.renderer, world, true, 0xFFFFFFFFu);
        const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        auto add_sun = [&](bool red) {
            const jage::ecs::Entity e = world.create(light_types);
            // 60 degrees above the horizon: the slab two metres up shades from 0.4 m on the near side to 2.7 m on the far one
            world.get<jage::scene::Transform>(e)->rotation = rn::quat_from_euler_degrees(-60, red ? 0.0f : 180.0f, 0);
            rn::Light* l = world.get<rn::Light>(e);
            l->kind = rn::LightKind::Directional; l->shadows = true;
            l->color = red ? sc::Color{1, 0, 0, 1} : sc::Color{0, 1, 0, 1};
            rn::set_reference_intensity(*l, red ? 4.0f : 2.0f);
        };
        add_sun(red_first);
        add_sun(!red_first);
        fill_camera(world);
        world.advance_tick();
        rn::RenderSettings s = shadow_floor_settings();
        s.debug_view = 0;
        std::string error;
        std::vector<float> frame;
        JAGE_CHECK(sh.renderer->render_to_float(world, s, frame, error));
        const std::array<float, 3> in_red = fill_sample(frame, -2.5f, -1.5f), in_green = fill_sample(frame, -2.5f, 1.5f), in_both = fill_sample(frame, -2.5f, 0.0f);
        // the floor's highlight follows the place: each point is held against its mirror on the lit half
        const std::array<float, 3> lit = fill_sample(frame, 2.5f, 0.0f), lit_red = fill_sample(frame, 2.5f, -1.5f), lit_green = fill_sample(frame, 2.5f, 1.5f);
        const auto dark = [&](const std::array<float, 3>& at, std::size_t c) { return at[c] < 0.01f * lit[c]; };
        const auto bright = [](const std::array<float, 3>& at, const std::array<float, 3>& mirror, std::size_t c) { return std::fabs(at[c] - mirror[c]) < 0.02f * mirror[c]; };
        const bool ok = lit[0] > 0.5f && lit[1] > 0.2f && dark(in_red, 0) && bright(in_red, lit_red, 1) && bright(in_green, lit_green, 0) && dark(in_green, 1) && dark(in_both, 0) && dark(in_both, 1);
        if (!ok) {
            std::printf("    %s sun first, red and green: lit (%.4f, %.4f), in the red sun's shadow (%.4f, %.4f), in the green one's (%.4f, %.4f), in both (%.4f, %.4f)\n", red_first ? "red" : "green",
                        static_cast<double>(lit[0]), static_cast<double>(lit[1]), static_cast<double>(in_red[0]), static_cast<double>(in_red[1]), static_cast<double>(in_green[0]), static_cast<double>(in_green[1]),
                        static_cast<double>(in_both[0]), static_cast<double>(in_both[1]));
        }
        JAGE_CHECK(ok);
    }
}

// The Environment's sun is light 1025: no record, so no main light, and the fill that asks for its shadow stays lit.
JAGE_TEST(shadows, directional_fill_stays_lit_when_the_sun_is_past_the_1024_light_cap) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    jage::ecs::World world;
    rn::Environment* env = fill_ground(renderer, world, true, 0xFFFFFFFFu);
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity fill_e = world.create(light_types);
    world.get<jage::scene::Transform>(fill_e)->rotation = rn::quat_from_euler_degrees(-35, 180, 0);
    rn::Light* fill = world.get<rn::Light>(fill_e);
    fill->kind = rn::LightKind::Directional; fill->color = {0.0f, 1.0f, 0.0f}; rn::set_reference_intensity(*fill, 3.0f); fill->use_main_light_shadow = true;
    for (int k = 1; k < 1024; ++k) {
        const jage::ecs::Entity pe_l = world.create(light_types);
        world.get<jage::scene::Transform>(pe_l)->position = {0.0f, -100.0f, 0.0f};
        rn::Light* pl = world.get<rn::Light>(pe_l);
        pl->kind = rn::LightKind::Point; pl->intensity = 0.0f; pl->range = 0.1f;
    }
    const jage::ecs::Entity sun_e = world.create(light_types);
    world.get<jage::scene::Transform>(sun_e)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    rn::Light* sun = world.get<rn::Light>(sun_e);
    sun->kind = rn::LightKind::Directional; sun->color = {1.0f, 0.0f, 0.0f}; rn::set_reference_intensity(*sun, 3.0f); sun->shadows = true;
    env->sun.id = sun_e.id();
    fill_camera(world);
    world.advance_tick();
    rn::RenderSettings s = shadow_floor_settings();
    s.debug_view = 0;
    std::vector<float> hdr;
    std::string error;
    JAGE_CHECK(renderer.render_to_float(world, s, hdr, error));
    JAGE_CHECK(renderer.main_light() == 0u);
    JAGE_CHECK(sh.device->gpu_errors() == 0u && renderer.stats().lights == 1024u);
    const auto under = fill_sample(hdr, -2.5f, 0.0f);
    const auto beside = fill_sample(hdr, 2.5f, 0.0f);
    const bool ok = beside[1] > 0.2f && std::fabs(under[1] - beside[1]) < 1e-3f && beside[0] < 1e-4f;
    if (!ok) std::printf("    under the slab (%.4f, %.4f), beside it (%.4f, %.4f), main light %u\n", static_cast<double>(under[0]), static_cast<double>(under[1]), static_cast<double>(beside[0]), static_cast<double>(beside[1]), renderer.main_light());
    JAGE_CHECK(ok);
    // the next frame of the suite's renderer resolves its own main light
    const FillFrame after = render_fill(renderer, {.use_main = true});
    JAGE_CHECK(renderer.main_light() != 0u && after.lit[0] > 0.5f);
}

JAGE_TEST(shadows, directional_fill_scene_matches_its_reference) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    const FillFrame on = render_fill(*sh.renderer, {.use_main = true}, true);
    const jage::rhi::Backend backend = sh.device->capabilities().backend;
    const std::string ref_file = scene_ref("shadow-directional-fill", backend);
    std::vector<std::uint8_t> ref;
    if (jage::test::load_reference(ref_file, on.ldr, ref, rn::owns_reference(backend))) {
        const std::size_t diff = jage::rhi::compare_reference(on.ldr, ref, 4);
        if (diff != 0) { std::printf("    shadow-directional-fill: %zu bytes differ\n", diff); jage::test::keep_actual(ref_file, on.ldr); }
        JAGE_CHECK(diff == 0);
    }
}

JAGE_TEST(shadows, directional_fill_reuses_main_light_shadow_on_water_tiers) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    const std::uint32_t plane = renderer.meshes().add_primitive("test/dir-fill-water-plane", rn::make_plane(1, 1));
    const std::uint32_t cube = renderer.meshes().add_primitive("test/dir-fill-water-caster", rn::make_cube(1));
    rn::RuntimeMaterial wm(rn::kJageWater);
    JAGE_CHECK(wm.set_int("_Kind", 1));
    JAGE_CHECK(wm.set_color("_DeepColor", {0.0f, 0.9f, 0.0f, 1.0f}));
    JAGE_CHECK(wm.set_float("_Clarity", 0.0f));
    JAGE_CHECK(wm.set_float("_ShoreFade", 0.0f));
    JAGE_CHECK(wm.set_float("_Foam", 0.0f));
    JAGE_CHECK(wm.set_float("_NormalStrength", 0.0f));
    JAGE_CHECK(wm.set_float("_Roughness", 0.12f));
    const std::uint64_t water_mat_id = renderer.create_material("test/dir-fill-water", wm);
    JAGE_CHECK(water_mat_id != 0);
    rn::RuntimeMaterial gm(rn::kJageWater);
    JAGE_CHECK(gm.set_int("_Kind", 1));
    JAGE_CHECK(gm.set_color("_DeepColor", {0.0f, 0.0f, 0.0f, 1.0f}));
    JAGE_CHECK(gm.set_color("_ScatterColor", {0.0f, 0.0f, 0.0f, 1.0f}));
    JAGE_CHECK(gm.set_float("_Clarity", 0.0f));
    JAGE_CHECK(gm.set_float("_ShoreFade", 0.0f));
    JAGE_CHECK(gm.set_float("_Foam", 0.0f));
    JAGE_CHECK(gm.set_float("_NormalStrength", 0.0f));
    JAGE_CHECK(gm.set_float("_Roughness", 0.12f));
    const std::uint64_t glint_mat_id = renderer.create_material("test/dir-fill-water-glint", gm);
    JAGE_CHECK(glint_mat_id != 0);
    rn::GpuMaterial caster_m;
    caster_m.sampler = renderer.textures().sampler();
    const std::uint32_t caster_mat = renderer.materials().add("test/dir-fill-water-caster-mat", caster_m, "Lit", false, false);
    const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::TypeId env_types[] = {jage::ecs::type_id<rn::Environment>()};

    // Specular glint check: black-body water mirrored into angled camera (pitch -45, fill mirrored in y-z plane).
    // Diffuse body check: top-down camera (pitch -90) with fill tilted at -35 deg so specular glint at normal is negligible.
    auto run_water = [&](std::uint32_t tier, bool use_main, bool glint_view, std::uint32_t sun_layers, float& out_sh_g, float& out_lit_g) {
        jage::ecs::World world;
        const jage::ecs::Entity env_e = world.create(env_types);
        rn::Environment* env = world.get<rn::Environment>(env_e);
        env->ambient_mode = rn::AmbientMode::Flat; env->ambient_sky_color = {0, 0, 0, 1}; env->ambient_intensity = 0.0f; env->reflection_intensity = 0.0f;
        auto place = [&](std::uint64_t mid, std::uint32_t mesh, std::uint64_t mat_id, const sc::Vec3& p, const sc::Vec3& scale, rn::ShadowCastingMode cast) {
            const jage::ecs::Entity e = world.create(mesh_types);
            world.get<jage::scene::Transform>(e)->position = p;
            world.get<jage::scene::Transform>(e)->scale = scale;
            rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
            mr->mesh.id = mid; mr->material.id = mat_id;
            mr->receive_shadows = true; mr->shadow_casting_mode = cast;
            renderer.bind_mesh(mid, mesh);
            if (mat_id == 574399) renderer.bind_material(mat_id, caster_mat);
        };
        place(574301, plane, glint_view ? glint_mat_id : water_mat_id, {0.0f, 0.0f, 0.0f}, {12.0f, 1.0f, 12.0f}, rn::ShadowCastingMode::Off);
        place(574302, cube, 574399, glint_view ? sc::Vec3{0.0f, 2.5f, 0.0f} : sc::Vec3{-2.5f, 2.5f, 0.0f}, {3.5f, 0.4f, 4.0f}, rn::ShadowCastingMode::ShadowsOnly);
        const jage::ecs::Entity sun_e = world.create(light_types);
        world.get<jage::scene::Transform>(sun_e)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        rn::Light* sun = world.get<rn::Light>(sun_e);
        sun->kind = rn::LightKind::Directional; sun->color = {1.0f, 0.0f, 0.0f};
        rn::set_reference_intensity(*sun, 6.0f); sun->shadows = true; sun->layers = sun_layers;
        const jage::ecs::Entity fill_e = world.create(light_types);
        world.get<jage::scene::Transform>(fill_e)->rotation = rn::quat_from_euler_degrees(glint_view ? -45.0f : -35.0f, 180.0f, 0.0f);
        rn::Light* fill = world.get<rn::Light>(fill_e);
        fill->kind = rn::LightKind::Directional; fill->color = {0.0f, 1.0f, 0.0f};
        rn::set_reference_intensity(*fill, 4.0f); fill->use_main_light_shadow = use_main;
        const sc::Vec3 eye = glint_view ? sc::Vec3{0.0f, 6.0f, 6.0f} : sc::Vec3{0.0f, 12.0f, 0.0f};
        const float pitch = glint_view ? -45.0f : -90.0f;
        const jage::ecs::Entity cam_e = world.create(cam_types);
        world.get<jage::scene::Transform>(cam_e)->position = eye;
        world.get<jage::scene::Transform>(cam_e)->rotation = rn::quat_from_euler_degrees(pitch, 0, 0);
        world.get<rn::Camera>(cam_e)->clear_flags = rn::CameraClearFlags::SolidColor;
        world.get<rn::Camera>(cam_e)->clear_color = {0, 0, 0, 1};
        world.advance_tick();
        rn::WaterFrame wf{};
        wf.tier = tier;
        wf.surface_detail = tier;
        renderer.set_water_frame(wf);
        rn::RenderSettings s = shadow_floor_settings();
        s.debug_view = 0;
        std::vector<float> frame;
        std::string error;
        JAGE_CHECK(renderer.render_to_float(world, s, frame, error));
        renderer.set_water_frame(rn::WaterFrame{});
        auto sample_g = [&](float wx, float wz) {
            float best = 1e9f, val = 0.0f;
            for (std::uint32_t y = 0; y < ShadowFloorScene::kHeight; ++y)
                for (std::uint32_t x = 0; x < ShadowFloorScene::kWidth; ++x) {
                    std::array<float, 2> f{};
                    if (!ShadowFloorScene::floor_hit(eye, 0, pitch, x, y, f)) continue;
                    const float d = (f[0] - wx) * (f[0] - wx) + (f[1] - wz) * (f[1] - wz);
                    if (d < best) { best = d; val = frame[(static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + x) * 4 + 1]; }
                }
            return val;
        };
        out_sh_g = sample_g(glint_view ? 0.0f : -2.5f, 0.0f);
        out_lit_g = sample_g(2.5f, 0.0f);
    };

    float sh_g = 0, lit_g = 0, ctrl_sh_g = 0, ctrl_lit_g = 0;
    auto report = [&](const char* what, bool ok) {
        if (!ok) std::printf("    water %s: option off (%.4f, %.4f), on (%.4f, %.4f) under the slab and beside it\n", what, static_cast<double>(ctrl_sh_g), static_cast<double>(ctrl_lit_g), static_cast<double>(sh_g), static_cast<double>(lit_g));
        JAGE_CHECK(ok);
    };
    // Low tier (tier 1, water_surface.z <= 1.5): diffuse body stays unshadowed, glint is shadowed.
    run_water(1, false, false, 0xFFFFFFFFu, ctrl_sh_g, ctrl_lit_g);
    run_water(1, true, false, 0xFFFFFFFFu, sh_g, lit_g);
    report("tier 1 body", lit_g > 0.05f && std::fabs(sh_g - lit_g) < 0.02f * lit_g);
    run_water(1, false, true, 0xFFFFFFFFu, ctrl_sh_g, ctrl_lit_g);
    run_water(1, true, true, 0xFFFFFFFFu, sh_g, lit_g);
    report("tier 1 glint", ctrl_sh_g > 0.1f && sh_g < 0.05f * ctrl_sh_g);

    // Medium tier (tier 2, water_surface.z > 1.5): both body and glint are shadowed; sun layer mask 0 still shadows fill.
    run_water(2, true, false, 0xFFFFFFFFu, sh_g, lit_g);
    report("tier 2 body", lit_g > 0.05f && sh_g < 0.05f * lit_g);
    run_water(2, true, false, 0u, sh_g, lit_g);
    report("tier 2 body, sun on no layer", lit_g > 0.05f && sh_g < 0.05f * lit_g);
}

JAGE_TEST(shadows, a_water_mesh_with_receive_shadows_false_stays_lit_inside_a_directional_shadow) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    const std::uint32_t plane = renderer.meshes().add_primitive("test/recv-shadow-water-plane", rn::make_plane(1, 1));
    const std::uint32_t cube = renderer.meshes().add_primitive("test/recv-shadow-water-caster", rn::make_cube(1));
    rn::RuntimeMaterial wm(rn::kJageWater);
    JAGE_CHECK(wm.set_int("_Kind", 1));
    JAGE_CHECK(wm.set_color("_DeepColor", {0.25f, 0.55f, 0.85f, 1.0f}));
    JAGE_CHECK(wm.set_float("_Clarity", 0.2f));
    JAGE_CHECK(wm.set_float("_ShoreFade", 0.0f));
    JAGE_CHECK(wm.set_float("_Foam", 0.0f));
    JAGE_CHECK(wm.set_float("_NormalStrength", 0.0f));
    const std::uint64_t water_mat_id = renderer.create_material("test/recv-shadow-water", wm);
    JAGE_CHECK(water_mat_id != 0);
    rn::GpuMaterial caster_m;
    caster_m.sampler = renderer.textures().sampler();
    const std::uint32_t caster_mat = renderer.materials().add("test/recv-shadow-water-caster-mat", caster_m, "Lit", false, false);

    const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};

    jage::ecs::World world;
    std::uint64_t next_id = 573301;
    auto place = [&](std::uint32_t mesh, std::uint64_t mat_id, const sc::Vec3& p, const sc::Vec3& scale, bool recv, rn::ShadowCastingMode cast) {
        const jage::ecs::Entity e = world.create(mesh_types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = p; t->scale = scale;
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = mat_id;
        mr->receive_shadows = recv;
        mr->shadow_casting_mode = cast;
        renderer.bind_mesh(mr->mesh.id, mesh);
        if (mat_id == 573399) renderer.bind_material(mat_id, caster_mat);
    };
    // Three water quads sharing one JAGE/Water material: left shadowed, right receive_shadows=false inside the same shadow, far open.
    place(plane, water_mat_id, {-2.0f, 0.0f, 0.0f}, {2.5f, 1.0f, 2.5f}, true, rn::ShadowCastingMode::Off);
    place(plane, water_mat_id, { 2.0f, 0.0f, 0.0f}, {2.5f, 1.0f, 2.5f}, false, rn::ShadowCastingMode::Off);
    place(plane, water_mat_id, { 0.0f, 0.0f, 4.0f}, {2.5f, 1.0f, 2.5f}, true, rn::ShadowCastingMode::Off);
    place(cube, 573399, {0.0f, 1.5f, 0.0f}, {8.0f, 0.2f, 3.0f}, true, rn::ShadowCastingMode::ShadowsOnly);

    const jage::ecs::Entity light = world.create(light_types);
    world.get<jage::scene::Transform>(light)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    rn::Light* dl = world.get<rn::Light>(light);
    dl->kind = rn::LightKind::Directional; rn::set_reference_intensity(*dl, 6.0f); dl->shadows = true;

    const sc::Vec3 eye{0, 12, 0};
    const jage::ecs::Entity camera = world.create(cam_types);
    world.get<jage::scene::Transform>(camera)->position = eye;
    world.get<jage::scene::Transform>(camera)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    world.advance_tick();

    // Tier 2 (Medium) enables directional shadows on the water body (water_surface.z > 1.5).
    rn::WaterFrame wf{};
    wf.tier = 2;
    wf.surface_detail = 2;
    renderer.set_water_frame(wf);
    rn::RenderSettings s = shadow_floor_settings();
    s.debug_view = 0;
    std::vector<float> frame;
    std::string error;
    JAGE_CHECK(renderer.render_to_float(world, s, frame, error));
    renderer.set_water_frame(rn::WaterFrame{});

    auto sample_luma = [&](float wx, float wz) {
        float best = 1e9f, value = 0;
        for (std::uint32_t y = 0; y < ShadowFloorScene::kHeight; ++y)
            for (std::uint32_t x = 0; x < ShadowFloorScene::kWidth; ++x) {
                std::array<float, 2> f{};
                if (!ShadowFloorScene::floor_hit(eye, 0, -90, x, y, f)) continue;
                const float d = (f[0] - wx) * (f[0] - wx) + (f[1] - wz) * (f[1] - wz);
                if (d < best) { best = d; const float* q = &frame[(static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + x) * 4]; value = q[0] + q[1] + q[2]; }
            }
        return value;
    };
    const float left = sample_luma(-2.0f, 0.0f);
    const float right = sample_luma(2.0f, 0.0f);
    const float open = sample_luma(0.0f, 4.0f);
    std::printf("    water sun: shadowed=%.4f no_recv=%.4f open=%.4f buckets=%u\n", static_cast<double>(left), static_cast<double>(right), static_cast<double>(open), renderer.stats().buckets);
    JAGE_CHECK(left * 1.5f < open);
    JAGE_CHECK(right > left * 1.5f);
    JAGE_CHECK(right > open * 0.85f);
    JAGE_CHECK(renderer.stats().buckets == 1u);
}

JAGE_TEST(shadows, terrain_lit_meshes_with_receive_shadows_false_stay_lit_in_shadow) {
    Shared& sh = shared<kShadows>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::Renderer& renderer = *sh.renderer;
    const std::uint32_t plane = renderer.meshes().add_primitive("test/recv-shadow-extra-plane", rn::make_plane(1, 1));
    const std::uint32_t cube = renderer.meshes().add_primitive("test/recv-shadow-extra-caster", rn::make_cube(1));
    rn::GpuMaterial caster_m;
    caster_m.sampler = renderer.textures().sampler();
    const std::uint32_t caster_mat = renderer.materials().add("test/recv-shadow-extra-caster-mat", caster_m, "Lit", false, false);

    // a TerrainLit material (single layer, grey albedo, no textures required)
    rn::MaterialAsset terrain_asset;
    terrain_asset.shader = "TerrainLit";
    terrain_asset.terrain.terrain_size = {4, 4};
    terrain_asset.terrain.basemap_distance = 1000;
    rn::TerrainLayerProperties layer;
    layer.tile_size = {1, 1};
    layer.smoothness = 0;
    terrain_asset.terrain.layers.push_back(layer);
    std::vector<std::string> issues;
    const rn::MaterialTextureLoader none;
    const std::uint32_t terrain_mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "test/recv-shadow-terrain-lit", terrain_asset, none, issues);
    JAGE_CHECK(terrain_mat != 0 && issues.empty());

    const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const sc::Vec3 eye{0, 12, 0};

    auto run_mat = [&](const char* label, std::uint32_t mat_idx, std::uint64_t id_base) {
        jage::ecs::World world;
        std::uint64_t next_id = id_base;
        auto place = [&](std::uint32_t mesh, std::uint32_t mat, std::uint64_t mat_id, const sc::Vec3& p, const sc::Vec3& scale, bool recv, rn::ShadowCastingMode cast) {
            const jage::ecs::Entity e = world.create(mesh_types);
            jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
            t->position = p; t->scale = scale;
            rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
            mr->mesh.id = next_id++; mr->material.id = mat_id;
            mr->receive_shadows = recv;
            mr->shadow_casting_mode = cast;
            renderer.bind_mesh(mr->mesh.id, mesh);
            renderer.bind_material(mr->material.id, mat);
        };
        place(plane, mat_idx, id_base + 50, {-2.0f, 0.0f, 0.0f}, {2.5f, 1.0f, 2.5f}, true, rn::ShadowCastingMode::Off);
        place(plane, mat_idx, id_base + 50, { 2.0f, 0.0f, 0.0f}, {2.5f, 1.0f, 2.5f}, false, rn::ShadowCastingMode::Off);
        place(plane, mat_idx, id_base + 50, { 0.0f, 0.0f, 4.0f}, {2.5f, 1.0f, 2.5f}, true, rn::ShadowCastingMode::Off);
        place(cube, caster_mat, id_base + 51, {0.0f, 1.5f, 0.0f}, {8.0f, 0.2f, 3.0f}, true, rn::ShadowCastingMode::ShadowsOnly);

        const jage::ecs::Entity light = world.create(light_types);
        world.get<jage::scene::Transform>(light)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        rn::Light* dl = world.get<rn::Light>(light);
        dl->kind = rn::LightKind::Directional; rn::set_reference_intensity(*dl, 3.0f); dl->shadows = true;
        const jage::ecs::Entity camera = world.create(cam_types);
        world.get<jage::scene::Transform>(camera)->position = eye;
        world.get<jage::scene::Transform>(camera)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        rn::Camera* cam = world.get<rn::Camera>(camera);
        cam->clear_flags = rn::CameraClearFlags::SolidColor;
        cam->clear_color = {0, 0, 0, 1};
        world.advance_tick();
        rn::RenderSettings s = shadow_floor_settings();
        s.debug_view = 0;
        std::vector<float> frame;
        std::string error;
        JAGE_CHECK(renderer.render_to_float(world, s, frame, error));
        auto sample_luma = [&](float wx, float wz) {
            float best = 1e9f, value = 0;
            for (std::uint32_t y = 0; y < ShadowFloorScene::kHeight; ++y)
                for (std::uint32_t x = 0; x < ShadowFloorScene::kWidth; ++x) {
                    std::array<float, 2> f{};
                    if (!ShadowFloorScene::floor_hit(eye, 0, -90, x, y, f)) continue;
                    const float d = (f[0] - wx) * (f[0] - wx) + (f[1] - wz) * (f[1] - wz);
                    if (d < best) { best = d; const float* q = &frame[(static_cast<std::size_t>(y) * ShadowFloorScene::kWidth + x) * 4]; value = q[0] + q[1] + q[2]; }
                }
            return value;
        };
        const float left = sample_luma(-2.0f, 0.0f);
        const float right = sample_luma(2.0f, 0.0f);
        const float open = sample_luma(0.0f, 4.0f);
        std::printf("    %s: shadowed=%.4f no_recv=%.4f open=%.4f buckets=%u\n", label, static_cast<double>(left), static_cast<double>(right), static_cast<double>(open), renderer.stats().buckets);
        JAGE_CHECK(left * 2.0f < open);
        JAGE_CHECK(right > left * 2.0f);
        JAGE_CHECK(right > open * 0.9f);
        JAGE_CHECK(renderer.stats().buckets == 1u);
    };
    run_mat("terrain_lit", terrain_mat, 573400);
}

// ---- post-processing volume stack ----------------------------------------------------------------

namespace {
std::string fixture(const char* name) { return std::string(JAGE_RENDERER_FIXTURES) + "/" + name; }
// the effects alone: no display transform, LDR grading
rn::RenderSettings urp_post_settings() { rn::RenderSettings s = rn::test_scene_settings(); s.display_transform = rn::TonemappingMode::None; s.grading_hdr = false; return s; }
double mean_abs_diff(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) { double s = 0; for (std::size_t i = 0; i < a.size(); ++i) if ((i & 3) != 3) s += std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])); return s / static_cast<double>(a.size() / 4 * 3); }
// local contrast of a region: mean absolute difference between horizontal neighbours
double sharpness(const std::vector<std::uint8_t>& px, std::uint32_t w, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) { double s = 0; std::size_t n = 0; for (std::uint32_t y = y0; y < y1; ++y) for (std::uint32_t x = x0; x + 1 < x1; ++x) { const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 4; s += std::abs(static_cast<int>(px[i + 1]) - static_cast<int>(px[i + 5])); ++n; } return n ? s / static_cast<double>(n) : 0; }
}  // namespace

// A Volume whose profile is not bound warns once, in hex, and only once nothing loads it: a held entity's waits.
JAGE_TEST(post, an_unbound_volume_profile_warns_once_and_not_while_its_entity_loads) {
    rn::link_renderer_components();
    struct Warnings {
        std::vector<std::string> lines;
        static void sink(const jage::core::Diagnostic& d, void* u) { if (d.severity == jage::core::Severity::Warning) static_cast<Warnings*>(u)->lines.emplace_back(d.message); }
    } cap;
    void* prev_user = nullptr;
    const jage::core::DiagnosticSink prev = jage::core::diagnostic_sink(&prev_user);
    jage::core::set_diagnostic_sink(&Warnings::sink, &cap);
    jage::ecs::World w;
    rn::VolumeStack vs;
    rn::VolumeProfile bound;
    bound.settings.bloom.intensity = {2, true};
    vs.bind_profile(1, bound);
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Volume>()};
    const jage::ecs::Entity a = w.create(types);
    w.get<rn::Volume>(a)->profile.id = 1;
    const jage::ecs::Entity held = w.create(types);
    w.get<rn::Volume>(held)->profile.id = 0xab12;
    const std::function<bool(std::uint64_t)> loading = [&](std::uint64_t e) { return e == held.id(); };
    rn::VolumeStackStats st;
    for (int i = 0; i < 2; ++i) JAGE_CHECK(near(vs.evaluate(w, {0, 0, 0}, &st, loading).bloom.intensity.value, 2));
    const std::size_t while_loading = cap.lines.size();
    for (int i = 0; i < 2; ++i) (void)vs.evaluate(w, {0, 0, 0}, &st);
    const std::vector<std::string> after_hold = cap.lines;
    vs.bind_profile(0xab12, bound);
    (void)vs.evaluate(w, {0, 0, 0}, &st);
    const std::size_t while_bound = cap.lines.size();
    JAGE_CHECK(vs.unbind_profile(0xab12));
    (void)vs.evaluate(w, {0, 0, 0}, &st);
    jage::core::set_diagnostic_sink(prev, prev_user);
    const std::string text = "Volume profile 000000000000ab12 is not bound: the volume applies nothing";
    std::printf("    %zu while loading, %zu after the hold, %zu while bound, %zu after the release\n", while_loading, after_hold.size(), while_bound, cap.lines.size());
    JAGE_CHECK(while_loading == 0);
    JAGE_CHECK(after_hold.size() == 1 && after_hold[0] == text);
    JAGE_CHECK(while_bound == 1);
    JAGE_CHECK(cap.lines.size() == 2 && cap.lines[1] == text);
}

// A volume of weight 1 handed on a + (b - a): a sample dimmer of -0.8 arrived as -0.79999995, one byte off its +0.8 twin.
JAGE_TEST(post, a_volume_of_full_weight_hands_on_its_values_exactly) {
    for (const float v : {-0.8f, 0.8f, -0.4f, 0.4f, 0.1f, 3.3f}) {
        rn::PostSettings stack;
        rn::VolumeProfile prof;
        prof.settings.lens_flare.sample_dimmer = {v, true};
        rn::blend_profile(stack, prof, 1.0f);
        JAGE_CHECK(stack.lens_flare.sample_dimmer.value == v);
    }
}

JAGE_TEST(post, profiles_blend_volumes_weigh_and_survive_json) {
    rn::link_renderer_components();
    // a profile survives JSON with every override flag
    rn::VolumeProfile a;
    a.name = "a";
    a.settings.bloom.intensity = {2, true};
    a.settings.tonemapping.mode = {rn::TonemappingMode::ACES, true};
    a.settings.vignette.color = {{0.1f, 0.2f, 0.3f, 1}, true};
    a.settings.color_curves.master.keys = {{0, 0, 1, 1}, {1, 1, 1, 1}};
    a.settings.color_curves.master.override = true;
    rn::VolumeProfile back;
    std::string error;
    JAGE_CHECK(back.from_json(a.to_json(), error) && back.name == "a" && back.settings.bloom.intensity.override && near(back.settings.bloom.intensity.value, 2) && back.settings.tonemapping.mode.value == rn::TonemappingMode::ACES && !back.settings.bloom.threshold.override && back.settings.color_curves.master.keys.size() == 2);
    JAGE_CHECK(jage::core::json::write(back.to_json()) == jage::core::json::write(a.to_json()));
    // blending: overridden parameters lerp by weight, the rest stay; enums switch above zero weight
    rn::PostSettings stack;
    rn::VolumeProfile b;
    b.settings.bloom.intensity = {4, true};
    b.settings.color_adjustments.contrast = {50, true};
    rn::blend_profile(stack, a, 1);
    rn::blend_profile(stack, b, 0.5f);
    JAGE_CHECK(near(stack.bloom.intensity.value, 3) && near(stack.color_adjustments.contrast.value, 25) && stack.tonemapping.mode.value == rn::TonemappingMode::ACES && near(stack.bloom.threshold.value, 0.9f));
    JAGE_CHECK(stack.bloom_active() && stack.grading_active() && stack.uber_active() && !stack.dof_active());
    // local volume weight: inside 1, fades over the blend distance, zero beyond
    rn::Volume local;
    local.global = false; local.extents = {1, 1, 1}; local.blend_distance = 2;
    const rn::Mat4 at = rn::Mat4::translation(10, 0, 0);
    JAGE_CHECK(near(rn::volume_weight(local, at, {10, 0, 0}), 1) && near(rn::volume_weight(local, at, {12, 0, 0}), 0.5f) && rn::volume_weight(local, at, {14, 0, 0}) == 0);
    // curves: hermite through the keys, identity without keys
    rn::Curve c;
    JAGE_CHECK(near(c.evaluate(0.3f), 0.3f));
    c.keys = {{0, 0, 1, 1}, {1, 1, 1, 1}};
    JAGE_CHECK(near(c.evaluate(0.25f), 0.25f, 1e-4f) && near(c.evaluate(2), 1));
    // the stack over a world: priorities order the blend, global and local volumes
    jage::ecs::World w;
    rn::VolumeStack vs;
    vs.bind_profile(1, a);
    vs.bind_profile(2, b);
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Volume>()};
    const jage::ecs::Entity g = w.create(types);
    w.get<rn::Volume>(g)->profile.id = 1;
    const jage::ecs::Entity l = w.create(types);
    w.get<rn::Volume>(l)->profile.id = 2; w.get<rn::Volume>(l)->global = false; w.get<rn::Volume>(l)->priority = 1; w.get<rn::Volume>(l)->extents = {1, 1, 1};
    w.get<jage::scene::Transform>(l)->position = {5, 0, 0};
    rn::VolumeStackStats st;
    rn::PostSettings inside = vs.evaluate(w, {5, 0, 0}, &st);
    JAGE_CHECK(st.volumes == 2 && st.applied == 2 && near(inside.bloom.intensity.value, 4));
    rn::PostSettings outside = vs.evaluate(w, {0, 0, 0}, &st);
    JAGE_CHECK(st.applied == 1 && near(outside.bloom.intensity.value, 2) && !outside.color_adjustments.contrast.override);
    // the filmic curve's defaults, and a curve of its own that survives JSON (manual chapter 15, "Tonemapping")
    const rn::Tonemapping hable;
    JAGE_CHECK(hable.mode.value == rn::TonemappingMode::None && near(hable.shoulder_strength.value, 0.15f) && near(hable.white_point.value, 11.2f) && near(hable.exposure_bias.value, 2.0f));
    rn::VolumeProfile filmic, filmic_back;
    filmic.settings.tonemapping.mode = {rn::TonemappingMode::Filmic, true};
    filmic.settings.tonemapping.exposure_bias = {1.313385f, true};
    JAGE_CHECK(filmic_back.from_json(filmic.to_json(), error) && filmic_back.settings.tonemapping.mode.value == rn::TonemappingMode::Filmic && near(filmic_back.settings.tonemapping.exposure_bias.value, 1.313385f));
}

JAGE_TEST(postgpu, the_stack_renders_every_effect_deterministically) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> plain, graded, again;
    JAGE_CHECK(renderer.render_to_image(world, settings, plain, error));
    JAGE_CHECK(renderer.stats().post_passes == 0);  // camera without post-processing: the stack costs nothing
    JAGE_CHECK(rn::add_global_volume(renderer, world, fixture("evening.volume.json"), error));
    JAGE_CHECK(renderer.render_to_image(world, settings, graded, error));
    const std::uint32_t passes = renderer.stats().post_passes;
    JAGE_CHECK(passes == 20 && renderer.stats().volumes.applied == 1);  // bloom 1 + 2x5 + 5, lens flare composition and write, LUT, uber
    JAGE_CHECK(mean_abs_diff(plain, graded) > 3);
    JAGE_CHECK(renderer.render_to_image(world, settings, again, error) && again == graded);
    // the converted reference
    const std::string ref_file = scene_ref("test-scene-evening", dev->capabilities().backend);
    std::vector<std::uint8_t> ref;
    if (jage::test::load_reference(ref_file, graded, ref, rn::owns_reference(dev->capabilities().backend))) { const std::size_t diff = jage::rhi::compare_reference(graded, ref, 4); if (diff != 0) { std::printf("    %zu bytes differ from the evening reference\n", diff); jage::test::keep_actual(ref_file, graded); } JAGE_CHECK(diff == 0); }
    // a profile per effect: each one changes the image and stays deterministic
    struct Case { const char* name; std::function<void(rn::PostSettings&)> set; };
    const Case cases[] = {
        {"bloom", [](rn::PostSettings& s) { s.bloom.intensity = {3, true}; s.bloom.threshold = {0.5f, true}; }},
        {"neutral", [](rn::PostSettings& s) { s.tonemapping.mode = {rn::TonemappingMode::Neutral, true}; }},
        {"filmic", [](rn::PostSettings& s) { s.tonemapping.mode = {rn::TonemappingMode::Filmic, true}; }},
        {"white balance", [](rn::PostSettings& s) { s.white_balance.temperature = {40, true}; }},
        {"split toning", [](rn::PostSettings& s) { s.split_toning.shadows = {{0.2f, 0.4f, 0.9f, 1}, true}; s.split_toning.highlights = {{0.9f, 0.6f, 0.2f, 1}, true}; }},
        {"channel mixer", [](rn::PostSettings& s) { s.channel_mixer.red_out_red = {50, true}; s.channel_mixer.red_out_blue = {50, true}; }},
        {"smh", [](rn::PostSettings& s) { s.shadows_midtones_highlights.shadows = {{1, 0.8f, 1.2f, 0.2f}, true}; }},
        {"lens distortion", [](rn::PostSettings& s) { s.lens_distortion.intensity = {0.5f, true}; }},
        {"panini", [](rn::PostSettings& s) { s.panini_projection.distance = {0.8f, true}; }},
        {"lens flare", [](rn::PostSettings& s) { s.lens_flare.intensity = {2, true}; s.lens_flare.streaks_intensity = {1, true}; s.lens_flare.chromatic_aberration = {1, true}; s.lens_flare.samples = {3, true}; }},
        {"dof gaussian", [](rn::PostSettings& s) { s.depth_of_field.mode = {rn::DepthOfFieldMode::Gaussian, true}; s.depth_of_field.gaussian_start = {3, true}; s.depth_of_field.gaussian_end = {8, true}; }},
        {"dof bokeh", [](rn::PostSettings& s) { s.depth_of_field.mode = {rn::DepthOfFieldMode::Bokeh, true}; s.depth_of_field.focus_distance = {6.5f, true}; s.depth_of_field.aperture = {1.4f, true}; s.depth_of_field.focal_length = {135, true}; }},
    };
    jage::ecs::World single;
    rn::TestScene ts2;
    rn::Renderer r2(*dev);
    const bool r2_inited = init_renderer(r2, error);
    JAGE_CHECK(r2_inited);
    if (!r2_inited) return;
    JAGE_CHECK(rn::build_test_scene(r2, single, ts2, error));
    single.get<rn::Camera>(ts2.camera)->post_processing = true;  // grading (identity here) runs with post-processing on
    single.advance_tick();
    settings = urp_post_settings();
    std::vector<std::uint8_t> base;
    JAGE_CHECK(r2.render_to_image(single, settings, base, error));
    const jage::ecs::TypeId vt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Volume>()};
    const jage::ecs::Entity ve = single.create(vt);
    single.get<rn::Volume>(ve)->profile.id = 77;
    for (const Case& c : cases) {
        rn::VolumeProfile prof;
        c.set(prof.settings);
        r2.volumes().bind_profile(77, prof);
        std::vector<std::uint8_t> img, img2;
        JAGE_CHECK(r2.render_to_image(single, settings, img, error) && r2.render_to_image(single, settings, img2, error));
        const double d = mean_abs_diff(base, img);
        if (d < 0.5 || img != img2) std::printf("    %s: mean difference %.2f, deterministic %d\n", c.name, d, img == img2 ? 1 : 0);
        JAGE_CHECK(d >= 0.5 && img == img2);
        if (std::string_view(c.name) == "dof gaussian") {
            // the far ground (top rows of the floor) loses detail, the near ground keeps it
            JAGE_CHECK(sharpness(img, settings.width, 0, 95, 320, 105) < sharpness(base, settings.width, 0, 95, 320, 105) * 0.8);
            JAGE_CHECK(sharpness(img, settings.width, 0, 160, 320, 175) > sharpness(base, settings.width, 0, 160, 320, 175) * 0.9);
        }
        if (std::string_view(c.name) == "lens distortion") {
            // barrel distortion leaves the centre in place and moves the edges
            auto region_diff = [&](std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) { double d2 = 0; std::size_t n = 0; for (std::uint32_t y = y0; y < y1; ++y) for (std::uint32_t x = x0; x < x1; ++x) { const std::size_t i = (static_cast<std::size_t>(y) * settings.width + x) * 4 + 1; d2 += std::abs(static_cast<int>(img[i]) - static_cast<int>(base[i])); ++n; } return d2 / static_cast<double>(n); };
            const double centre = region_diff(150, 80, 170, 100), edges = region_diff(0, 150, 60, 180) + region_diff(260, 150, 320, 180);
            JAGE_CHECK(centre * 2 < edges / 2);
        }
    }
    // FXAA: flat regions keep their value, the edges change
    single.destroy(ve);
    single.advance_tick();
    settings.msaa = 1;
    std::vector<std::uint8_t> aliased, smoothed;
    JAGE_CHECK(r2.render_to_image(single, settings, aliased, error));
    settings.aa_method = rn::AaMethod::Fxaa;
    JAGE_CHECK(r2.render_to_image(single, settings, smoothed, error) && r2.stats().post_passes == 2);  // uber, FXAA
    JAGE_CHECK(mean_abs_diff(aliased, smoothed) > 0.05 && aliased[4 * 5 + 1] == smoothed[4 * 5 + 1]);
    jage::jobs::stop();
}

namespace {
// a 96 x 48 lens dirt texture with a gradient in red and green and a checker in blue, bound under "test/dirt-gradient"
void bind_test_dirt(rn::Renderer& renderer) {
    std::vector<std::uint8_t> dirt(96 * 48 * 4);
    for (std::uint32_t y = 0; y < 48; ++y) for (std::uint32_t x = 0; x < 96; ++x) {
        const std::size_t k = (static_cast<std::size_t>(y) * 96 + x) * 4;
        dirt[k] = static_cast<std::uint8_t>(x * 255 / 95); dirt[k + 1] = static_cast<std::uint8_t>(y * 255 / 47); dirt[k + 2] = ((x / 8 + y / 8) & 1) != 0 ? 255 : 40; dirt[k + 3] = 255;
    }
    renderer.bind_post_texture("test/dirt-gradient", renderer.textures().add_rgba8("test/dirt-gradient", 96, 48, dirt, true), 96, 48);
}

// the test scene with post-processing on and one global volume; render() draws it under the profile the caller fills in
struct PostRig {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    rn::TestScene ts;
    rn::RenderSettings settings = urp_post_settings();
    std::string error;
    bool started_jobs = false;
    bool open(std::uint32_t width, std::uint32_t height) {
        dev = jage::test::try_create_native_device("renderer-tests", true);
        if (!jage::test::require_graphics_device(dev, "renderer")) return false;
        if (!jage::jobs::started()) { jage::jobs::start(); started_jobs = true; }
        renderer = std::make_unique<rn::Renderer>(*dev);
        const bool inited = init_renderer(*renderer, error);
        JAGE_CHECK(inited);
        if (!inited) { renderer.reset(); return false; }
        JAGE_CHECK(rn::build_test_scene(*renderer, world, ts, error));
        world.get<rn::Camera>(ts.camera)->post_processing = true;
        const jage::ecs::TypeId vt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Volume>()};
        world.get<rn::Volume>(world.create(vt))->profile.id = 90;
        world.advance_tick();
        settings.width = width; settings.height = height;
        return true;
    }
    PostRig() = default;
    PostRig(const PostRig&) = delete;
    PostRig& operator=(const PostRig&) = delete;
    ~PostRig() { if (started_jobs) jage::jobs::stop(); }
    std::vector<std::uint8_t> render(const std::function<void(rn::PostSettings&)>& set, bool dithering = false, float post_time = 0, bool fxaa = false) {
        rn::VolumeProfile prof;
        set(prof.settings);
        renderer->volumes().bind_profile(90, prof);
        world.get<rn::Camera>(ts.camera)->dithering = dithering;
        settings.post_time = post_time;
        settings.aa_method = fxaa ? rn::AaMethod::Fxaa : rn::AaMethod::None;
        world.advance_tick();
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer->render_to_image(world, settings, img, error));
        return img;
    }
};

std::size_t differing_bytes(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    if (a.size() != b.size()) return std::max(a.size(), b.size());
    std::size_t n = 0;
    for (std::size_t i = 0; i < a.size(); ++i) n += (i & 3) != 3 && a[i] != b[i] ? 1u : 0u;
    return n;
}
double srgb_byte_to_linear(std::uint8_t v) { const double c = v / 255.0; return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); }
// the bloom the cases below share: threshold 0.5 and the given intensity on the given filter
void bloom_case(rn::PostSettings& s, rn::BloomFilter filter, float intensity) { s.bloom.filter = {filter, true}; s.bloom.intensity = {intensity, true}; s.bloom.threshold = {0.5f, true}; }
// frames cut at `starts` against a reference of the same layout, each within four levels; a frame beyond that or a reference of another size is reported and the frames go to actual_file
bool frames_match_reference(const std::vector<std::uint8_t>& frames, const std::vector<std::size_t>& starts, const std::vector<const char*>& names, const std::vector<std::uint8_t>& ref, const std::string& ref_file, const std::string& actual_file) {
    const bool same_size = ref.size() == frames.size();
    bool beyond = !same_size;
    if (!same_size) std::printf("    %s holds %zu bytes, the frames are %zu\n", ref_file.c_str(), ref.size(), frames.size());
    for (std::size_t i = 0; same_size && i < starts.size(); ++i) {
        const std::size_t end = i + 1 < starts.size() ? starts[i + 1] : frames.size();
        const std::size_t diff = jage::rhi::compare_reference(std::span<const std::uint8_t>(frames).subspan(starts[i], end - starts[i]), std::span<const std::uint8_t>(ref).subspan(starts[i], end - starts[i]), 4);
        if (diff != 0) { std::printf("    %s: %zu bytes differ\n", names[i], diff); beyond = true; }
    }
    if (beyond && p::write_file(actual_file, frames)) std::printf("    this run's frames are in %s\n", actual_file.c_str());
    return !beyond;
}
}  // namespace

// Intensity is the share of light the farthest corner loses, and the full smoothness puts half of it at half the way there
JAGE_TEST(postgpu, the_vignette_takes_its_intensity_from_the_corner_and_half_of_it_half_way) {
    PostRig rig;
    if (!rig.open(64, 64)) return;
    rn::Camera* cam = rig.world.get<rn::Camera>(rig.ts.camera);
    cam->layers = 1u << 5; cam->clear_flags = rn::CameraClearFlags::SolidColor; cam->clear_color = {0.5f, 0.5f, 0.5f, 1};
    cam->effects.fog = false; cam->effects.clouds = false;
    double worst = 0;  // one 8-bit step of this grey is 1.2 percent of its light
    for (const auto& [intensity, smoothness] : {std::pair{1.0f, 1.0f}, std::pair{1.0f, 0.4f}, std::pair{0.4f, 1.0f}, std::pair{0.4f, 0.0f}}) {
        const auto draw = [&](float strength) {
            return rig.render([&](rn::PostSettings& s) { s.vignette.intensity = {strength, true}; s.vignette.smoothness = {smoothness, true}; });
        };
        const std::vector<std::uint8_t> plain = draw(0), dark = draw(intensity);
        double at[64] = {};
        for (int i = 32; i < 64; ++i) {
            const std::size_t p = static_cast<std::size_t>(i * 64 + i) * 4 + 1;
            at[i] = srgb_byte_to_linear(dark[p]) / srgb_byte_to_linear(plain[p]);
            const double r = (i + 0.5 - 32) / 32, u = r * r, corner = u * u * (3 - 2 * u), wide = u * (3 - 2 * r);
            worst = std::max(worst, std::fabs(at[i] - (1 - static_cast<double>(intensity) * (corner * corner + (wide - corner * corner) * static_cast<double>(smoothness)))));
        }
        const double half = (at[47] + at[48]) / 2;
        std::printf("    intensity %.1f, smoothness %.1f: %.3f of the light half way, %.3f at the corner\n", static_cast<double>(intensity), static_cast<double>(smoothness), half, at[63]);
        JAGE_CHECK(std::fabs(at[63] - (1 - static_cast<double>(intensity))) < 0.012 && std::fabs(at[32] - 1) < 0.012);
        if (smoothness == 1.0f) JAGE_CHECK(std::fabs(half - (1 - static_cast<double>(intensity) / 2)) < 0.015);
    }
    std::printf("    largest error against the curve %.4f\n", worst);
    JAGE_CHECK(worst < 0.012);
}

// each bloom filter, the flare's sources and passes, the uber pass and Panini against small per-backend references
JAGE_TEST(postgpu, bloom_filters_flares_uber_and_panini_match_their_references) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) { jage::jobs::stop(); return; }
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    world.get<rn::Camera>(ts.camera)->post_processing = true;
    bind_test_dirt(renderer);
    const jage::ecs::TypeId vt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Volume>()};
    const jage::ecs::Entity ve = world.create(vt);
    world.get<rn::Volume>(ve)->profile.id = 90;
    world.advance_tick();
    rn::RenderSettings settings = urp_post_settings();
    settings.width = 128; settings.height = 72;
    // the five flare cases have the warped flare on, at sample scales 2.25 and 6.25 (1 and 4 in the prefilter case)
    const auto flare = [](rn::PostSettings& s) {
        rn::ScreenSpaceLensFlare& f = s.lens_flare;
        f.intensity = {2, true}; f.secondary_intensity = {0.7f, true}; f.warped_intensity = {0.8f, true}; f.samples = {2, true}; f.sample_dimmer = {0.6f, true};
        f.vignette = {0.5f, true}; f.chromatic_aberration = {1, true}; f.tint = {{1, 0.7f, 0.5f, 1}, true}; f.streaks_intensity = {1.5f, true}; f.streaks_length = {0.7f, true};
        f.streaks_orientation = {30, true}; f.streaks_threshold = {0.1f, true}; f.starting_position = {1.5f, true}; f.scale = {2, true};
    };
    const auto bloom = [](rn::PostSettings& s, rn::BloomFilter filter, float intensity) { s.bloom.filter = {filter, true}; s.bloom.intensity = {intensity, true}; s.bloom.threshold = {0.5f, true}; };
    struct Case { const char* name; bool dither; std::function<void(rn::PostSettings&)> set; };
    const Case cases[] = {
        {"gaussian, high quality, tint and clamp", false, [&](rn::PostSettings& s) { bloom(s, rn::BloomFilter::Gaussian, 3); s.bloom.high_quality_filtering = {true, true}; s.bloom.tint = {{1, 0.8f, 0.6f, 1}, true}; s.bloom.scatter = {0.6f, true}; s.bloom.clamp = {20, true}; }},
        {"gaussian, quarter, four levels, lens dirt", false, [&](rn::PostSettings& s) { bloom(s, rn::BloomFilter::Gaussian, 2); s.bloom.downscale = {rn::BloomDownscale::Quarter, true}; s.bloom.max_iterations = {4, true}; s.bloom.dirt_texture = {"test/dirt-gradient", true}; s.bloom.dirt_intensity = {2, true}; }},
        {"dual, high quality", false, [&](rn::PostSettings& s) { bloom(s, rn::BloomFilter::Dual, 3); s.bloom.high_quality_filtering = {true, true}; s.bloom.scatter = {0.3f, true}; }},
        {"kawase", false, [&](rn::PostSettings& s) { bloom(s, rn::BloomFilter::Kawase, 3); s.bloom.scatter = {0.5f, true}; }},
        {"kawase, quarter, high quality, full scatter", false, [&](rn::PostSettings& s) { bloom(s, rn::BloomFilter::Kawase, 3); s.bloom.downscale = {rn::BloomDownscale::Quarter, true}; s.bloom.high_quality_filtering = {true, true}; s.bloom.scatter = {1, true}; }},
        {"flare on the second gaussian level, half resolution", false, [&](rn::PostSettings& s) { bloom(s, rn::BloomFilter::Gaussian, 1); flare(s); s.lens_flare.bloom_mip = {2, true}; s.lens_flare.resolution = {rn::LensFlareResolution::Half, true}; }},
        {"flare alone on the last gaussian level, eighth resolution", false, [&](rn::PostSettings& s) { s.bloom.threshold = {0.5f, true}; s.bloom.max_iterations = {2, true}; flare(s); s.lens_flare.streaks_orientation = {100, true}; s.lens_flare.resolution = {rn::LensFlareResolution::Eighth, true}; }},
        {"flare on the last dual level", false, [&](rn::PostSettings& s) { bloom(s, rn::BloomFilter::Dual, 1); s.bloom.max_iterations = {2, true}; flare(s); }},
        {"flare on kawase, warp scale (2, 0.5)", false, [&](rn::PostSettings& s) { bloom(s, rn::BloomFilter::Kawase, 1); flare(s); s.lens_flare.warped_scale = {{2, 0.5f}, true}; }},
        {"flare on the prefilter of one level, sample scales 1 and 4", false, [&](rn::PostSettings& s) { bloom(s, rn::BloomFilter::Gaussian, 1); s.bloom.max_iterations = {1, true}; flare(s); s.lens_flare.starting_position = {1, true}; s.lens_flare.scale = {2, true}; }},
        {"barrel distortion, fringes, rounded vignette, dithering, panini", true, [&](rn::PostSettings& s) {
            s.lens_distortion.intensity = {0.4f, true}; s.lens_distortion.x_multiplier = {0.8f, true}; s.lens_distortion.center = {{0.45f, 0.55f}, true}; s.lens_distortion.scale = {1.1f, true};
            s.chromatic_aberration.intensity = {0.7f, true};
            s.vignette.intensity = {0.5f, true}; s.vignette.smoothness = {0.6f, true}; s.vignette.rounded = {true, true}; s.vignette.center = {{0.4f, 0.6f}, true}; s.vignette.color = {{0.2f, 0, 0.1f, 1}, true};
            s.panini_projection.distance = {0.7f, true}; s.panini_projection.crop_to_fit = {0.6f, true}; }},
        {"pincushion distortion, square vignette, full panini", false, [&](rn::PostSettings& s) {
            s.lens_distortion.intensity = {-0.5f, true}; s.lens_distortion.y_multiplier = {0.6f, true}; s.lens_distortion.scale = {0.9f, true}; s.chromatic_aberration.intensity = {0.3f, true};
            s.vignette.intensity = {0.4f, true}; s.vignette.smoothness = {0.3f, true}; s.panini_projection.distance = {1, true}; s.panini_projection.crop_to_fit = {1, true}; }},
        {"warped flare alone on the first level, sample scale 1, strong fringe, darkened", false, [&](rn::PostSettings& s) {
            s.bloom.threshold = {0.5f, true}; s.color_adjustments.post_exposure = {-3, true};
            rn::ScreenSpaceLensFlare& f = s.lens_flare;
            f.intensity = {8, true}; f.first_intensity = {0, true}; f.secondary_intensity = {0, true}; f.warped_intensity = {1, true}; f.samples = {1, true}; f.starting_position = {1, true}; f.scale = {1, true};
            f.bloom_mip = {0, true}; f.resolution = {rn::LensFlareResolution::Full, true}; f.chromatic_aberration = {4, true}; f.vignette = {0, true}; }},
    };
    std::vector<std::uint8_t> all;
    std::vector<std::size_t> starts;
    for (const Case& c : cases) {
        rn::VolumeProfile prof;
        c.set(prof.settings);
        renderer.volumes().bind_profile(90, prof);
        world.get<rn::Camera>(ts.camera)->dithering = c.dither;
        world.advance_tick();
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
        starts.push_back(all.size());
        all.insert(all.end(), img.begin(), img.end());
    }
    const jage::rhi::Backend backend = dev->capabilities().backend;
    const std::string ref_file = scene_ref("post-effects", backend);
    std::vector<std::uint8_t> ref;
    if (jage::test::load_reference(ref_file, all, ref, rn::owns_reference(backend))) {
        std::vector<const char*> names;
        for (const Case& c : cases) names.push_back(c.name);
        JAGE_CHECK(frames_match_reference(all, starts, names, ref, ref_file, jage::test::reference_actual_path(ref_file, p::executable_directory())));
    }
    jage::jobs::stop();
}

// a reference of another size than the frames fails like a frame beyond the tolerance and leaves the frames beside the build; a matching one writes nothing
JAGE_TEST(postgpu, a_reference_of_another_size_fails_and_leaves_the_frames) {
    const jage::test::TempDir dir_tmp_2("reference-size", false);
    const std::string& dir = dir_tmp_2.path();  // per process: presets and worktrees run this suite at the same time
    JAGE_CHECK(p::create_directories(dir));
    const std::string temp_file = p::join(dir, "frames.rgba"), actual_file = p::join(dir, "frames.actual.rgba");
    const std::vector<const char*> names = {"first", "second"};
    const std::vector<std::size_t> starts = {0, 64};
    const std::vector<std::uint8_t> frames(128, 100), longer(192, 100);
    std::vector<std::uint8_t> shifted = frames;
    shifted[70] = 120;
    std::vector<std::uint8_t> left;
    JAGE_CHECK(p::write_file(temp_file, frames));
    JAGE_CHECK(frames_match_reference(frames, starts, names, frames, temp_file, actual_file));
    JAGE_CHECK(!p::exists(actual_file));
    JAGE_CHECK(!frames_match_reference(frames, starts, names, longer, temp_file, actual_file));
    JAGE_CHECK(p::read_file(actual_file, left) && left == frames);
    JAGE_CHECK(p::remove_file(actual_file));
    JAGE_CHECK(!frames_match_reference(shifted, starts, names, frames, temp_file, actual_file));
    JAGE_CHECK(p::read_file(actual_file, left) && left == shifted);
    (void)p::remove_directory(dir);
}

namespace {
// the CPU twin of the dither at a pixel centre (post_common.slang's gradient_noise, shaped as in post_uber_params.slang), in 8-bit steps
double dither_noise(std::size_t x, std::size_t y, float frame) {
    const float offset = 5.588238f * rn::post_time_of(static_cast<double>(frame));
    const float px = static_cast<float>(x) + 0.5f + offset, py = static_cast<float>(y) + 0.5f + offset;
    const float d = px * 0.06711056f + py * 0.00583715f;
    const float t = 52.9829189f * (d - std::floor(d));
    const double n = 2.0 * static_cast<double>(t - std::floor(t)) - 1.0;
    return (n < 0 ? -1.0 : 1.0) * (1.0 - std::sqrt(1.0 - std::fabs(n)));
}
struct DitherPattern { double mean = 0, magnitude = 0; };
DitherPattern dither_pattern(std::size_t width, std::size_t height, float frame) {
    DitherPattern p;
    for (std::size_t y = 0; y < height; ++y)
        for (std::size_t x = 0; x < width; ++x) { const double n = dither_noise(x, y, frame); p.mean += n; p.magnitude += std::fabs(n); }
    p.mean /= static_cast<double>(width * height);
    p.magnitude /= static_cast<double>(width * height);
    return p;
}
}  // namespace

// dithering: triangular noise of one 8-bit step moves a byte by one level in the noise's direction (manual 15, "Post-processing")
JAGE_TEST(postgpu, dithering_moves_a_third_of_the_bytes_by_one_level) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) { jage::jobs::stop(); return; }
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    world.get<rn::Camera>(ts.camera)->post_processing = true;
    world.advance_tick();
    const rn::RenderSettings settings = urp_post_settings();
    std::vector<std::uint8_t> plain, dithered;
    JAGE_CHECK(renderer.render_to_image(world, settings, plain, error));
    world.get<rn::Camera>(ts.camera)->dithering = true;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, dithered, error));
    // a byte at fraction f moves with probability 0.25 + f^2 under triangular noise: 0.25 to 0.5, a uniform one moves half
    std::size_t counted = 0, moved = 0, far = 0, agreeing = 0;
    long sum = 0;
    for (std::size_t i = 0; i + 3 < plain.size(); i += 4) for (std::size_t k = 0; k < 3; ++k) {
        if (plain[i + k] < 8 || plain[i + k] > 247) continue;
        const int d = static_cast<int>(dithered[i + k]) - static_cast<int>(plain[i + k]);
        ++counted; sum += d;
        if (d != 0) { ++moved; if ((d > 0) == (dither_noise((i / 4) % settings.width, (i / 4) / settings.width, settings.post_time) > 0)) ++agreeing; }
        if (std::abs(d) > 1) ++far;
    }
    const double share = static_cast<double>(moved) / static_cast<double>(counted), mean = static_cast<double>(sum) / static_cast<double>(counted);
    const DitherPattern pattern = dither_pattern(settings.width, settings.height, settings.post_time);
    std::printf("    %zu bytes, %.3f moved, %zu by more than one level, %zu of %zu moved bytes the noise's way, the picture's mean shift %.4f; the twin's mean %.5f, magnitude %.4f\n",
                counted, share, far, agreeing, moved, mean, pattern.mean, pattern.magnitude);
    JAGE_CHECK(counted > 50000 && share > 0.25 && share < 0.5 && far * 1000 < counted && agreeing * 1000 >= moved * 995);
    JAGE_CHECK(std::fabs(pattern.mean) < 0.002 && std::fabs(pattern.magnitude - 1.0 / 3.0) < 0.005);
    jage::jobs::stop();
}

// the user scatter is clamped to 0..1 before each of its three maps, so a profile holding 1.5 or -0.5 renders as 1 or 0
JAGE_TEST(postgpu, a_bloom_scatter_outside_zero_to_one_renders_as_the_nearest_end) {
    PostRig rig;
    if (!rig.open(128, 72)) return;
    for (const rn::BloomFilter filter : {rn::BloomFilter::Gaussian, rn::BloomFilter::Dual, rn::BloomFilter::Kawase}) {
        const auto at = [&](float scatter) { return rig.render([&](rn::PostSettings& s) { bloom_case(s, filter, 3); s.bloom.scatter = {scatter, true}; }); };
        const std::vector<std::uint8_t> zero = at(0), one = at(1);
        JAGE_CHECK(differing_bytes(zero, one) > 500);
        JAGE_CHECK(at(1.5f) == one);
        JAGE_CHECK(at(-0.5f) == zero);
    }
}

// one bright pixel in the middle of a black picture: the bicubic lookups leave the centre of its glow on it
JAGE_TEST(postgpu, the_high_quality_glow_of_one_bright_pixel_is_centred_on_it) {
    PostRig rig;
    constexpr std::uint32_t kW = 129, kH = 73, kLayer = 1u << 5;
    if (!rig.open(kW, kH)) return;
    rn::Camera* cam = rig.world.get<rn::Camera>(rig.ts.camera);
    cam->layers = kLayer; cam->msaa = 1; cam->orthographic = true; cam->ortho_size = static_cast<float>(kH) / 2;
    cam->clear_flags = rn::CameraClearFlags::SolidColor; cam->clear_color = {0, 0, 0, 1};
    cam->effects.fog = false; cam->effects.clouds = false;
    *rig.world.get<jage::scene::Transform>(rig.ts.camera) = {};
    rig.settings.msaa = 1;
    rn::GpuMaterial m;
    m.sampler = rig.renderer->textures().sampler();
    m.base_color[0] = m.base_color[1] = m.base_color[2] = 60;
    m.flags |= rn::kUnlit;
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity light = rig.world.create(types);
    rig.world.get<jage::scene::Transform>(light)->position = {0, 0, -10};
    rn::MeshRenderer* mr = rig.world.get<rn::MeshRenderer>(light);
    mr->mesh.id = 0x5200; mr->material.id = 0x5201; mr->layers = kLayer;
    rig.renderer->bind_mesh(mr->mesh.id, rig.renderer->meshes().add_primitive("test/one-pixel", rn::make_cube(1)));
    rig.renderer->bind_material(mr->material.id, rig.renderer->materials().add("test/one-pixel", m, "Unlit", false, false));
    const std::vector<std::uint8_t> dark = rig.render([](rn::PostSettings&) {});
    const std::size_t middle = (static_cast<std::size_t>(kH / 2) * kW + kW / 2) * 4;
    std::size_t lit = 0;
    for (std::size_t i = 0; i < dark.size(); i += 4) lit += dark[i + 1] != 0 ? 1u : 0u;
    JAGE_CHECK(dark.size() == static_cast<std::size_t>(kW) * kH * 4 && lit == 1 && dark[middle + 1] == 255);
    for (const rn::BloomFilter filter : {rn::BloomFilter::Gaussian, rn::BloomFilter::Dual, rn::BloomFilter::Kawase}) {
        const std::vector<std::uint8_t> img = rig.render([&](rn::PostSettings& s) { bloom_case(s, filter, 3); s.bloom.high_quality_filtering = {true, true}; });
        double sum = 0, x = 0, y = 0;
        std::size_t reached = 0;
        for (std::size_t i = 0; i + 3 < img.size(); i += 4) {
            if (i == middle) continue;
            const double v = srgb_byte_to_linear(img[i + 1]);
            const std::size_t at = i / 4;
            sum += v; x += v * static_cast<double>(at % kW); y += v * static_cast<double>(at / kW);
            reached += img[i + 1] != 0 ? 1u : 0u;
        }
        JAGE_CHECK(sum > 1 && reached > 200);
        if (sum <= 0) continue;
        x = x / sum - kW / 2; y = y / sum - kH / 2;
        std::printf("    filter %d: the glow's centre is %.3f right and %.3f below its light, %zu pixels\n", static_cast<int>(filter), x, y, reached);
        JAGE_CHECK(std::fabs(x) < 0.5 && std::fabs(y) < 0.5);
    }
}

// a bloom tint of luminance 0 counts as white
JAGE_TEST(postgpu, a_black_bloom_tint_renders_as_a_white_one) {
    PostRig rig;
    if (!rig.open(128, 72)) return;
    const auto tinted = [&](float level) { return rig.render([&](rn::PostSettings& s) { bloom_case(s, rn::BloomFilter::Gaussian, 3); s.bloom.tint = {{level, level, level, 1}, true}; }); };
    const std::vector<std::uint8_t> none = rig.render([](rn::PostSettings&) {}), black = tinted(0), white = tinted(1);
    JAGE_CHECK(image_difference(white, none).max > 20);
    unsigned most = 0;
    for (std::size_t i = 0; i < black.size(); ++i) if ((i & 3) != 3) most = std::max(most, static_cast<unsigned>(std::abs(static_cast<int>(black[i]) - static_cast<int>(white[i]))));
    JAGE_CHECK(most <= 1);
}

// the lens dirt multiplies the bloom at its intensity without the tint, so a tint changes the bloom term and leaves the dirt term as it is
JAGE_TEST(postgpu, the_lens_dirt_term_does_not_follow_the_bloom_tint) {
    PostRig rig;
    if (!rig.open(128, 72)) return;
    bind_test_dirt(*rig.renderer);
    const auto frame = [&](sc::Color tint, bool dirt) {
        return rig.render([&](rn::PostSettings& s) {
            bloom_case(s, rn::BloomFilter::Gaussian, 2);
            s.bloom.tint = {tint, true};
            if (dirt) { s.bloom.dirt_texture = {"test/dirt-gradient", true}; s.bloom.dirt_intensity = {2, true}; }
        });
    };
    const sc::Color warm{1, 0.5f, 0.25f, 1}, white{1, 1, 1, 1};
    const std::vector<std::uint8_t> warm_dirt = frame(warm, true), warm_plain = frame(warm, false), white_dirt = frame(white, true), white_plain = frame(white, false);
    JAGE_CHECK(differing_bytes(warm_plain, white_plain) > 500);
    double warm_term[3] = {0, 0, 0}, white_term[3] = {0, 0, 0};
    for (std::size_t i = 0; i + 3 < warm_dirt.size(); i += 4) {
        bool inside = true;
        for (std::size_t k = 0; k < 3; ++k) for (const std::vector<std::uint8_t>* f : {&warm_dirt, &warm_plain, &white_dirt, &white_plain}) inside = inside && (*f)[i + k] >= 3 && (*f)[i + k] <= 250;
        if (!inside) continue;
        for (std::size_t k = 0; k < 3; ++k) {
            warm_term[k] += srgb_byte_to_linear(warm_dirt[i + k]) - srgb_byte_to_linear(warm_plain[i + k]);
            white_term[k] += srgb_byte_to_linear(white_dirt[i + k]) - srgb_byte_to_linear(white_plain[i + k]);
        }
    }
    for (std::size_t k = 0; k < 3; ++k) {
        std::printf("    channel %zu: dirt term %.3f under the tint, %.3f under white\n", k, warm_term[k], white_term[k]);
        JAGE_CHECK(white_term[k] > 1.0 && warm_term[k] > 0.85 * white_term[k] && warm_term[k] < 1.15 * white_term[k]);
    }
}

// Each axis multiplier of the lens distortion is at least 0.0001, so a value under it renders as 0.0001 (the volume blend of 0.00005 stays under it)
JAGE_TEST(postgpu, a_lens_distortion_axis_multiplier_under_one_ten_thousandth_renders_as_one_ten_thousandth) {
    PostRig rig;
    if (!rig.open(320, 180)) return;
    // a strong pincushion: the displacement the floor leaves is a few hundredths of a pixel at the edges, enough to move bytes
    const auto with = [&](float x, float y) { return rig.render([&](rn::PostSettings& s) { s.lens_distortion.intensity = {-1, true}; s.lens_distortion.x_multiplier = {x, true}; s.lens_distortion.y_multiplier = {y, true}; }); };
    JAGE_CHECK(differing_bytes(with(1, 1), rig.render([](rn::PostSettings&) {})) > 1000);
    const std::vector<std::uint8_t> floored = with(0, 0);
    JAGE_CHECK(floored == with(0.00005f, 0.00005f));
    JAGE_CHECK(with(0, 1) == with(0.00005f, 1));
    JAGE_CHECK(with(1, 0) == with(1, 0.00005f));
    std::printf("    bytes between the floor and three times the floor: %zu\n", differing_bytes(floored, with(0.0003f, 0.0003f)));
    JAGE_CHECK(differing_bytes(floored, with(0.0003f, 0.0003f)) > 100);
}

// the dithering noise is read at the frame offset the grain block carries, the render settings' post time
JAGE_TEST(postgpu, the_dithering_pattern_follows_the_post_time) {
    PostRig rig;
    if (!rig.open(320, 180)) return;
    const auto none = [](rn::PostSettings&) {};
    // the noise's sign decides the direction of the step
    const auto noise_up = [](std::size_t x, std::size_t y, float frame) { return dither_noise(x, y, frame) > 0; };
    // the statistic of the dithering test above, and the direction of each moved byte against the noise at this offset
    const auto check = [&](const std::vector<std::uint8_t>& plain, const std::vector<std::uint8_t>& dithered, float frame, const char* what) {
        std::size_t counted = 0, moved = 0, far = 0, agreeing = 0;
        long sum = 0;
        const std::size_t width = rig.settings.width;
        for (std::size_t i = 0; i + 3 < plain.size(); i += 4) for (std::size_t k = 0; k < 3; ++k) {
            if (plain[i + k] < 8 || plain[i + k] > 247) continue;
            const int d = static_cast<int>(dithered[i + k]) - static_cast<int>(plain[i + k]);
            ++counted; sum += d;
            if (d != 0) { ++moved; if ((d > 0) == noise_up((i / 4) % width, (i / 4) / width, frame)) ++agreeing; }
            if (std::abs(d) > 1) ++far;
        }
        const double share = static_cast<double>(moved) / static_cast<double>(counted), mean = static_cast<double>(sum) / static_cast<double>(counted);
        const DitherPattern pattern = dither_pattern(width, plain.size() / 4 / width, frame);
        std::printf("    %s, post time %.2f: %zu bytes, %.3f moved, %zu by more than one level, the picture's mean shift %.4f, %zu of %zu moved bytes the noise's way; the twin's mean %.5f, magnitude %.4f\n",
                    what, static_cast<double>(frame), counted, share, far, mean, agreeing, moved, pattern.mean, pattern.magnitude);
        JAGE_CHECK(counted > 50000 && share > 0.25 && share < 0.5 && far * 1000 < counted && agreeing * 1000 >= moved * 995);
        JAGE_CHECK(std::fabs(pattern.mean) < 0.002 && std::fabs(pattern.magnitude - 1.0 / 3.0) < 0.005);
    };
    for (const bool fxaa : {false, true}) {
        const std::vector<std::uint8_t> plain = rig.render(none, false, 0, fxaa);
        const std::vector<std::uint8_t> at_0 = rig.render(none, true, 0, fxaa), at_1_5 = rig.render(none, true, 1.5f, fxaa), at_7 = rig.render(none, true, 7, fxaa);
        check(plain, at_0, 0, fxaa ? "behind FXAA" : "uber pass");
        check(plain, at_1_5, 1.5f, fxaa ? "behind FXAA" : "uber pass");
        check(plain, at_7, 7, fxaa ? "behind FXAA" : "uber pass");
        JAGE_CHECK(rig.render(none, true, 65.5f, fxaa) == at_1_5);
        // each byte's unrounded value x, within half a level of the plain byte, must round to every dithered byte with the twin's noise
        // added: an offset or a gain on the GPU's noise leaves bytes with no such x
        std::size_t bytes = 0, inconsistent = 0;
        const std::size_t width = rig.settings.width;
        for (std::size_t i = 0; i + 3 < plain.size(); i += 4) for (std::size_t k = 0; k < 3; ++k) {
            if (plain[i + k] < 8 || plain[i + k] > 247) continue;
            const std::size_t x = (i / 4) % width, y = (i / 4) / width;
            double lo = plain[i + k] - 0.5, hi = plain[i + k] + 0.5;
            const std::pair<const std::vector<std::uint8_t>*, float> runs[] = {{&at_0, 0.0f}, {&at_1_5, 1.5f}, {&at_7, 7.0f}};
            for (const auto& [run, t] : runs) {
                const double n = dither_noise(x, y, t);
                lo = std::max(lo, (*run)[i + k] - 0.5 - n);
                hi = std::min(hi, (*run)[i + k] + 0.5 - n);
            }
            ++bytes;
            if (lo > hi + 0.01) ++inconsistent;
        }
        std::printf("    %s: %zu of %zu bytes with no value that all three post times round from\n", fxaa ? "behind FXAA" : "uber pass", inconsistent, bytes);
        JAGE_CHECK(bytes > 50000 && inconsistent * 2000 < bytes);
        JAGE_CHECK(differing_bytes(at_0, at_1_5) * 5 > plain.size() && differing_bytes(at_1_5, at_7) * 5 > plain.size());
    }
}

namespace {
// the CPU twin of cell_hash.slang's hash_cell
std::uint32_t pcg_twin(std::uint32_t v) {
    const std::uint32_t s = v * 747796405u + 2891336453u;
    const std::uint32_t w = ((s >> ((s >> 28u) + 4u)) ^ s) * 277803737u;
    return (w >> 22u) ^ w;
}
double grain_twin(std::uint32_t cx, std::uint32_t cy, std::uint32_t seed) { return static_cast<double>(pcg_twin(cx + pcg_twin(cy + pcg_twin(seed))) >> 8u) / 16777216.0 * 2.0 - 1.0; }
}  // namespace

// film grain of 1.5-pixel cells (Medium1): pixel x falls into cell (2x + 1) / 3 on every GPU, the edge pixels 1, 4, 7 among them (manual 15, "Post-processing")
JAGE_TEST(postgpu, film_grain_cells_of_one_and_a_half_pixels_follow_the_pixel_grid) {
    PostRig rig;
    if (!rig.open(320, 180)) return;
    const std::vector<std::uint8_t> plain = rig.render([](rn::PostSettings&) {});
    const std::vector<std::uint8_t> grained = rig.render([](rn::PostSettings& s) {
        s.film_grain.type = {rn::FilmGrainType::Medium1, true};
        s.film_grain.intensity = {1, true};
        s.film_grain.response = {0, true};
    });
    // each byte the grain moved moves the way its cell's hash says; a pixel counted into a neighbour's cell takes that cell's sign half the time
    std::size_t counted = 0, against = 0, edge_counted = 0, edge_against = 0;
    const std::size_t width = rig.settings.width;
    for (std::size_t i = 0; i + 3 < plain.size(); i += 4) {
        const std::uint32_t x = static_cast<std::uint32_t>((i / 4) % width), y = static_cast<std::uint32_t>((i / 4) / width);
        const double g = grain_twin((2 * x + 1) / 3, (2 * y + 1) / 3, 0);
        if (std::fabs(g) < 0.2) continue;
        for (std::size_t k = 0; k < 3; ++k) {
            if (plain[i + k] < 40 || plain[i + k] > 215) continue;
            const int d = static_cast<int>(grained[i + k]) - static_cast<int>(plain[i + k]);
            const bool edge = x % 3 == 1 || y % 3 == 1;
            ++counted;
            edge_counted += edge ? 1u : 0u;
            if (d == 0 || (d > 0) != (g > 0)) { ++against; edge_against += edge ? 1u : 0u; }
        }
    }
    std::printf("    %zu of %zu moved bytes against their cell's hash, %zu of %zu on a cell edge\n", against, counted, edge_against, edge_counted);
    JAGE_CHECK(counted > 10000 && edge_counted > 5000 && against == 0);
}

// a flare kind enters only with its intensity above 0 and the streaks only with a streak intensity above 0: a negative one adds nothing
JAGE_TEST(postgpu, a_negative_flare_intensity_adds_nothing) {
    PostRig rig;
    if (!rig.open(128, 72)) return;
    const auto flares = [&](const std::function<void(rn::ScreenSpaceLensFlare&)>& edit) {
        return rig.render([&](rn::PostSettings& s) {
            bloom_case(s, rn::BloomFilter::Gaussian, 1);
            rn::ScreenSpaceLensFlare& f = s.lens_flare;
            f.intensity = {2, true}; f.first_intensity = {1, true}; f.secondary_intensity = {0.7f, true}; f.warped_intensity = {0.8f, true}; f.samples = {3, true}; f.sample_dimmer = {0.6f, true};
            f.streaks_intensity = {1.5f, true}; f.streaks_length = {0.7f, true}; f.streaks_orientation = {30, true}; f.streaks_threshold = {0.1f, true}; f.starting_position = {1, true}; f.scale = {1, true};
            edit(f);
        });
    };
    const auto set = [](rn::Param<float> rn::ScreenSpaceLensFlare::*member, float v) { return [=](rn::ScreenSpaceLensFlare& f) { (f.*member) = {v, true}; }; };
    const struct { const char* name; rn::Param<float> rn::ScreenSpaceLensFlare::*member; } parts[] = {
        {"first", &rn::ScreenSpaceLensFlare::first_intensity}, {"secondary", &rn::ScreenSpaceLensFlare::secondary_intensity},
        {"warped", &rn::ScreenSpaceLensFlare::warped_intensity}, {"streaks", &rn::ScreenSpaceLensFlare::streaks_intensity}};
    for (const auto& part : parts) {
        const std::vector<std::uint8_t> on = flares(set(part.member, 1)), off = flares(set(part.member, 0)), negative = flares(set(part.member, -1));
        std::printf("    %s: %zu bytes differ between on and off\n", part.name, differing_bytes(on, off));
        JAGE_CHECK(differing_bytes(on, off) > 200);
        JAGE_CHECK(negative == off);
    }
}

// on an even field each ghost family adds 1/24 of the light, whatever the number of samples
JAGE_TEST(postgpu, the_ghosts_together_stay_three_stops_below_their_light) {
    PostRig rig;
    if (!rig.open(64, 64)) return;
    constexpr float kField = 0.125f, kStrength = 12;
    rn::Camera* cam = rig.world.get<rn::Camera>(rig.ts.camera);
    cam->layers = 1u << 5; cam->clear_flags = rn::CameraClearFlags::SolidColor; cam->clear_color = {kField, kField, kField, 1};
    cam->effects.fog = false; cam->effects.clouds = false;
    const auto level = [&](float regular, float reversed, int samples) {
        const std::vector<std::uint8_t> img = rig.render([&](rn::PostSettings& s) {
            bloom_case(s, rn::BloomFilter::Gaussian, 1);
            s.bloom.threshold = {0, true};
            rn::ScreenSpaceLensFlare& f = s.lens_flare;
            f.intensity = {kStrength, true}; f.first_intensity = {regular, true}; f.secondary_intensity = {reversed, true}; f.warped_intensity = {0, true};
            f.samples = {samples, true}; f.sample_dimmer = {0.5f, true}; f.vignette = {0, true}; f.streaks_intensity = {0, true}; f.chromatic_aberration = {0, true};
        });
        return srgb_byte_to_linear(img[(32 * 64 + 32) * 4 + 1]);
    };
    const double plain = level(0, 0, 1), one = level(1, 0, 1), both = level(1, 1, 1), three = level(1, 1, 3);
    std::printf("    field %.4f, one family %.4f more, two %.4f more, two of three samples %.4f more\n", plain, one - plain, both - plain, three - plain);
    const double field = plain / 2, share = field * static_cast<double>(kStrength) / 24;  // the frame holds the field and its even bloom
    JAGE_CHECK(field > 0.1);
    JAGE_CHECK(std::fabs(one - plain - share) < 0.004 && std::fabs(both - plain - 2 * share) < 0.004 && std::fabs(three - both) < 0.004);
}

// The pass that writes the flares into the bloom reads no parameter block, its neighbours do: a validating device reports no binding
JAGE_TEST(postgpu, the_flare_passes_bind_only_the_buffers_their_entries_read) {
    PostRig rig;
    if (!rig.open(128, 72)) return;
    const jage::test::RhiErrors errors;
    const std::vector<std::uint8_t> px = rig.render([&](rn::PostSettings& s) {
        bloom_case(s, rn::BloomFilter::Gaussian, 1);
        rn::ScreenSpaceLensFlare& f = s.lens_flare;
        f.intensity = {2, true}; f.first_intensity = {1, true}; f.samples = {3, true}; f.streaks_intensity = {1.5f, true}; f.starting_position = {1, true}; f.scale = {1, true};
    });
    std::printf("%s", errors.text().c_str());
    JAGE_CHECK(!px.empty() && rig.error.empty() && errors.text().empty());
}

// The dimmer of sample k is its absolute value, at least 1.192092896e-07, to the power k
JAGE_TEST(postgpu, a_negative_sample_dimmer_acts_as_its_absolute_value) {
    PostRig rig;
    if (!rig.open(128, 72)) return;
    const auto dimmed = [&](float dimmer) {
        return rig.render([&](rn::PostSettings& s) {
            bloom_case(s, rn::BloomFilter::Gaussian, 1);
            rn::ScreenSpaceLensFlare& f = s.lens_flare;
            f.intensity = {2, true}; f.samples = {3, true}; f.sample_dimmer = {dimmer, true}; f.starting_position = {1, true}; f.scale = {1, true};
        });
    };
    JAGE_CHECK(differing_bytes(dimmed(0.8f), dimmed(0.4f)) > 200);
    JAGE_CHECK(dimmed(-0.8f) == dimmed(0.8f));
    JAGE_CHECK(dimmed(-0.4f) == dimmed(0.4f));
}

namespace {
float half_to_float(std::uint16_t h);

class MotionDepthObserver final : public rn::RendererFeature {
public:
    explicit MotionDepthObserver(jage::rhi::Device& device) : device_(device) {}
    ~MotionDepthObserver() override {
        if (depth_buf_.valid()) device_.destroy(depth_buf_);
        if (vel_buf_.valid()) device_.destroy(vel_buf_);
    }
    [[nodiscard]] std::string_view name() const noexcept override { return "motion-depth-observer"; }
    [[nodiscard]] rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::BeforeRenderingPostProcessing; }
    [[nodiscard]] bool requires_motion_depth() const noexcept override { return false; }
    [[nodiscard]] bool writes_camera_color() const noexcept override { return false; }
    void record(rn::FeatureFrame& frame) override {
        saw_depth = frame.linear_depth.valid();
        saw_velocity = frame.velocity.valid();
        width_ = frame.width;
        height_ = frame.height;
        if (saw_depth) {
            depth_pitch_ = jage::rhi::texture_copy_pitch(width_ * 4u);
            if (!depth_buf_.valid()) {
                jage::rhi::BufferDesc bd;
                bd.size = static_cast<std::uint64_t>(depth_pitch_) * height_;
                bd.memory = jage::rhi::MemoryKind::Readback;
                bd.usage = jage::rhi::BufferUsage::CopyDest;
                depth_buf_ = device_.create_buffer(bd);
            }
            jage::rendergraph::PassDesc p;
            p.name = "obs-depth-readback";
            p.queue = jage::rhi::QueueType::Copy;
            p.reads = {jage::rendergraph::ResourceUse{frame.linear_depth, jage::rendergraph::Access::CopySource}};
            p.side_effects = true;
            const jage::rendergraph::TextureId id = frame.linear_depth;
            const jage::rhi::BufferHandle buf = depth_buf_;
            const std::uint32_t pitch = depth_pitch_;
            p.execute = [id, buf, pitch](jage::rendergraph::PassContext& ctx) { ctx.list.copy_texture_to_buffer(ctx.texture(id), jage::rhi::TextureRegion{}, buf, 0, pitch); };
            (void)frame.graph.add_pass(std::move(p));
        }
        if (saw_velocity) {
            vel_channels_ = frame.graph.texture_desc(frame.velocity).format == jage::rhi::Format::RGBA16Float ? 4u : 2u;
            vel_pitch_ = jage::rhi::texture_copy_pitch(width_ * 2u * vel_channels_);
            if (vel_buf_.valid() && vel_buf_pitch_ != vel_pitch_) { device_.wait_idle(); device_.destroy(vel_buf_); vel_buf_ = {}; }
            if (!vel_buf_.valid()) {
                vel_buf_pitch_ = vel_pitch_;
                jage::rhi::BufferDesc bd;
                bd.size = static_cast<std::uint64_t>(vel_pitch_) * height_;
                bd.memory = jage::rhi::MemoryKind::Readback;
                bd.usage = jage::rhi::BufferUsage::CopyDest;
                vel_buf_ = device_.create_buffer(bd);
            }
            jage::rendergraph::PassDesc p;
            p.name = "obs-vel-readback";
            p.queue = jage::rhi::QueueType::Copy;
            p.reads = {jage::rendergraph::ResourceUse{frame.velocity, jage::rendergraph::Access::CopySource}};
            p.side_effects = true;
            const jage::rendergraph::TextureId id = frame.velocity;
            const jage::rhi::BufferHandle buf = vel_buf_;
            const std::uint32_t pitch = vel_pitch_;
            p.execute = [id, buf, pitch](jage::rendergraph::PassContext& ctx) { ctx.list.copy_texture_to_buffer(ctx.texture(id), jage::rhi::TextureRegion{}, buf, 0, pitch); };
            (void)frame.graph.add_pass(std::move(p));
        }
    }
    [[nodiscard]] float depth_at(std::uint32_t x, std::uint32_t y) {
        device_.wait_idle();
        const auto* bytes = depth_buf_.valid() ? static_cast<const std::uint8_t*>(device_.map(depth_buf_)) : nullptr;
        if (bytes == nullptr) return -1.0f;
        float v = -1.0f;
        std::memcpy(&v, bytes + static_cast<std::size_t>(y) * depth_pitch_ + static_cast<std::size_t>(x) * 4u, 4);
        device_.unmap(depth_buf_);
        return v;
    }
    [[nodiscard]] std::array<float, 2> velocity_at(std::uint32_t x, std::uint32_t y) {
        device_.wait_idle();
        const auto* bytes = vel_buf_.valid() ? static_cast<const std::uint8_t*>(device_.map(vel_buf_)) : nullptr;
        if (bytes == nullptr) return {0.0f, 0.0f};
        std::uint16_t h[2] = {};
        std::memcpy(h, bytes + static_cast<std::size_t>(y) * vel_pitch_ + static_cast<std::size_t>(x) * 2u * vel_channels_, 4);
        device_.unmap(vel_buf_);
        return {half_to_float(h[0]) * static_cast<float>(width_), half_to_float(h[1]) * static_cast<float>(height_)};
    }
    bool saw_depth = false, saw_velocity = false;

private:
    jage::rhi::Device& device_;
    jage::rhi::BufferHandle depth_buf_, vel_buf_;
    std::uint32_t width_ = 0, height_ = 0, depth_pitch_ = 0, vel_pitch_ = 0, vel_buf_pitch_ = 0, vel_channels_ = 2;
};

class AfterOpaquesColorProbe final : public rn::RendererFeature {
public:
    explicit AfterOpaquesColorProbe(jage::rhi::Device& dev) : device_(dev) { active = false; }
    ~AfterOpaquesColorProbe() override {
        if (buf_.valid()) { device_.wait_idle(); device_.destroy(buf_); }
    }
    [[nodiscard]] std::string_view name() const noexcept override { return "test-after-opaques-color"; }
    [[nodiscard]] rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRenderingOpaques; }
    void record(rn::FeatureFrame& frame) override {
        if (!frame.color.valid()) return;
        width_ = frame.width;
        height_ = frame.height;
        pitch_ = jage::rhi::texture_copy_pitch(width_ * 8u);
        if (!buf_.valid()) {
            jage::rhi::BufferDesc bd;
            bd.size = static_cast<std::uint64_t>(pitch_) * height_;
            bd.memory = jage::rhi::MemoryKind::Readback;
            bd.usage = jage::rhi::BufferUsage::CopyDest;
            buf_ = device_.create_buffer(bd);
        }
        jage::rendergraph::PassDesc p;
        p.name = "probe-after-opaques-color";
        p.queue = jage::rhi::QueueType::Copy;
        p.reads = {jage::rendergraph::ResourceUse{frame.color, jage::rendergraph::Access::CopySource}};
        p.side_effects = true;
        const jage::rendergraph::TextureId id = frame.color;
        const jage::rhi::BufferHandle buf = buf_;
        const std::uint32_t pitch = pitch_;
        p.execute = [id, buf, pitch](jage::rendergraph::PassContext& ctx) { ctx.list.copy_texture_to_buffer(ctx.texture(id), jage::rhi::TextureRegion{}, buf, 0, pitch); };
        (void)frame.graph.add_pass(std::move(p));
    }
    [[nodiscard]] std::array<float, 3> rgb_at(std::uint32_t x, std::uint32_t y) {
        device_.wait_idle();
        const auto* bytes = buf_.valid() ? static_cast<const std::uint8_t*>(device_.map(buf_)) : nullptr;
        if (bytes == nullptr) return {0.0f, 0.0f, 0.0f};
        std::uint16_t h[4] = {};
        std::memcpy(h, bytes + static_cast<std::size_t>(y) * pitch_ + static_cast<std::size_t>(x) * 8u, 8);
        device_.unmap(buf_);
        return {half_to_float(h[0]), half_to_float(h[1]), half_to_float(h[2])};
    }

private:
    jage::rhi::Device& device_;
    jage::rhi::BufferHandle buf_;
    std::uint32_t width_ = 0, height_ = 0, pitch_ = 0;
};

struct RhiErrorLog {
    std::mutex lock;
    std::string errors;
    RhiErrorLog() { jage::core::set_diagnostic_listener(&listen, this, nullptr); }
    ~RhiErrorLog() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
    static void listen(const jage::core::Diagnostic& d, void* user, void*) {
        if (d.severity < jage::core::Severity::Error || d.subsystem != "rhi") return;
        auto& self = *static_cast<RhiErrorLog*>(user);
        const std::scoped_lock hold(self.lock);
        self.errors.append(d.message).append("\n");
    }
};
}  // namespace

// A depth of field frame and a motion blur frame over a transparent keep the opaque's linear depth and velocity without independent_blend.
JAGE_TEST(postgpu, transparent_keeps_opaque_depth_and_velocity_without_independent_blend) {
    auto run_on = [](jage::rhi::Device& dev, const char* label) {
        rn::Renderer renderer(dev);
        std::string error;
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return std::pair{std::array<int, 3>{}, std::array<int, 3>{}};
        const std::uint32_t cube = renderer.meshes().add_primitive("test/indblend-cube", rn::make_cube(1.0f));
        renderer.bind_mesh(9600, cube);
        rn::GpuMaterial opq;
        opq.sampler = renderer.textures().sampler();
        opq.base_color[0] = 0.85f; opq.base_color[1] = 0.2f; opq.base_color[2] = 0.15f; opq.smoothness = 0.2f;
        const std::uint32_t opq_mat = renderer.materials().add("test/indblend-opaque", opq, "Lit", false, false);
        rn::GpuMaterial tr;
        tr.sampler = renderer.textures().sampler();
        tr.flags |= rn::kTransparent | rn::kAlphaPremultiply;
        tr.render_state = rn::make_render_state(rn::urp_render_state(rn::SurfaceType::Transparent, rn::BlendMode::Premultiply, true, rn::RenderFace::Front));
        tr.base_color[0] = 0.1f; tr.base_color[1] = 0.25f; tr.base_color[2] = 0.9f; tr.base_color[3] = 0.5f; tr.smoothness = 0.2f;
        const std::uint32_t tr_mat = renderer.materials().add("test/indblend-trans", tr, "Lit", true, false);
        rn::GpuMaterial none_opq = opq;
        none_opq.base_color[0] = 0.15f; none_opq.base_color[1] = 0.85f; none_opq.base_color[2] = 0.15f;
        rn::set_temporal_response(none_opq, rn::TemporalResponse::None);
        const std::uint32_t none_mat = renderer.materials().add("test/indblend-none-opq", none_opq, "Lit", false, false);
        renderer.bind_material(9601, opq_mat);
        renderer.bind_material(9602, tr_mat);
        renderer.bind_material(9603, none_mat);
        renderer.bind_skybox(9604, rn::default_sky());

        jage::ecs::World world;
        const jage::ecs::TypeId env_t[] = {jage::ecs::type_id<rn::Environment>()};
        world.get<rn::Environment>(world.create(env_t))->skybox.id = 9604;
        const jage::ecs::TypeId cam_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = world.create(cam_t);
        world.get<jage::scene::Transform>(cam)->position = {0, 0, 5};
        rn::Camera* camera = world.get<rn::Camera>(cam);
        camera->post_processing = true;
        camera->clear_flags = rn::CameraClearFlags::Skybox;
        const jage::ecs::TypeId light_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity light = world.create(light_t);
        world.get<jage::scene::Transform>(light)->rotation = {-0.2955202f, 0.0f, 0.0f, 0.9553365f};
        world.get<rn::Light>(light)->intensity = 2.0f;
        const jage::ecs::TypeId vol_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Volume>()};
        world.get<rn::Volume>(world.create(vol_t))->profile.id = 9605;

        const jage::ecs::TypeId mesh_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity moving = world.create(mesh_t);
        world.get<jage::scene::Transform>(moving)->scale = {2.2f, 2.2f, 1.0f};
        world.get<rn::MeshRenderer>(moving)->mesh.id = 9600;
        world.get<rn::MeshRenderer>(moving)->material.id = 9601;

        const jage::ecs::Entity glass = world.create(mesh_t);
        world.get<jage::scene::Transform>(glass)->position = {0, 0, 2.0f};
        world.get<jage::scene::Transform>(glass)->scale = {1.5f, 1.5f, 0.2f};
        world.get<rn::MeshRenderer>(glass)->mesh.id = 9600;
        world.get<rn::MeshRenderer>(glass)->material.id = 9602;

        const jage::ecs::Entity side = world.create(mesh_t);
        world.get<jage::scene::Transform>(side)->position = {-1.7f, 0, 0};
        world.get<jage::scene::Transform>(side)->scale = {0.7f, 0.7f, 0.7f};
        world.get<rn::MeshRenderer>(side)->mesh.id = 9600;
        world.get<rn::MeshRenderer>(side)->material.id = 9603;

        auto obs_ptr = std::make_unique<MotionDepthObserver>(dev);
        MotionDepthObserver* obs = obs_ptr.get();
        renderer.add_feature(std::move(obs_ptr));
        auto pre_copy_ptr = std::make_unique<AfterOpaquesColorProbe>(dev);
        AfterOpaquesColorProbe* pre_copy = pre_copy_ptr.get();
        renderer.add_feature(std::move(pre_copy_ptr));

        rn::RenderSettings settings = urp_post_settings();
        settings.width = 64;
        settings.height = 64;
        settings.msaa = 1;
        settings.shadows = false;
        settings.post = true;
        settings.post_effects = true;
        const std::uint32_t cx = 32, cy = 32;
        const std::size_t cidx = (static_cast<std::size_t>(cy) * settings.width + cx) * 4u;

        RhiErrorLog rhi_log;
        auto render_pair = [&](const rn::VolumeProfile& prof, bool show_glass, std::vector<std::uint8_t>& out, float& d, std::array<float, 2>& v) {
            renderer.volumes().bind_profile(9605, prof);
            world.get<jage::scene::Transform>(glass)->position = show_glass ? jage::schema::Vec3{0.25f, 0, 2.0f} : jage::schema::Vec3{0, 50.0f, 2.0f};
            world.get<jage::scene::Transform>(moving)->position = {-0.35f, 0, 0};
            world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(world, settings, out, error) && error.empty());
            world.get<jage::scene::Transform>(glass)->position = show_glass ? jage::schema::Vec3{-0.25f, 0, 2.0f} : jage::schema::Vec3{0, 50.0f, 2.0f};
            world.get<jage::scene::Transform>(moving)->position = {0.35f, 0, 0};
            world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(world, settings, out, error) && error.empty());
            d = obs->depth_at(cx, cy);
            v = obs->velocity_at(cx, cy);
        };

        rn::VolumeProfile dof_prof;
        dof_prof.settings.depth_of_field.mode = {rn::DepthOfFieldMode::Gaussian, true};
        dof_prof.settings.depth_of_field.gaussian_start = {1.0f, true};
        dof_prof.settings.depth_of_field.gaussian_end = {10.0f, true};

        rn::VolumeProfile mb_prof;
        mb_prof.settings.motion_blur.intensity = {0.8f, true};
        mb_prof.settings.motion_blur.clamp = {0.2f, true};
        mb_prof.settings.motion_blur.mode = {rn::MotionBlurMode::CameraAndObjects, true};

        std::vector<std::uint8_t> dof_opq_img, dof_tr_img, mb_opq_img, mb_tr_img;
        float dof_opq_d = 0, dof_tr_d = 0, mb_opq_d = 0, mb_tr_d = 0;
        std::array<float, 2> dummy_v{}, mb_opq_v{}, mb_tr_v{};

        render_pair(dof_prof, false, dof_opq_img, dof_opq_d, dummy_v);
        JAGE_CHECK(obs->saw_depth && !obs->saw_velocity && dof_opq_d > 3.0f && dof_opq_d < 5.5f);
        render_pair(dof_prof, true, dof_tr_img, dof_tr_d, dummy_v);
        JAGE_CHECK(obs->saw_depth && !obs->saw_velocity);
        const int dof_colour_diff = std::abs(int(dof_tr_img[cidx]) - int(dof_opq_img[cidx])) + std::abs(int(dof_tr_img[cidx + 2]) - int(dof_opq_img[cidx + 2]));
        std::printf("    [%s] dof depth opaque=%.4f over-transparent=%.4f diff=%.5f colour_diff=%d split=%d\n",
                    label, static_cast<double>(dof_opq_d), static_cast<double>(dof_tr_d), static_cast<double>(std::fabs(dof_tr_d - dof_opq_d)), dof_colour_diff, renderer.stats().forward_split ? 1 : 0);
        JAGE_CHECK(dev.capabilities().independent_blend || renderer.stats().forward_split);
        JAGE_CHECK(dof_colour_diff > 20);
        JAGE_CHECK(std::fabs(dof_tr_d - dof_opq_d) < 1e-3f);

        render_pair(mb_prof, false, mb_opq_img, mb_opq_d, mb_opq_v);
        JAGE_CHECK(obs->saw_depth && obs->saw_velocity && std::fabs(mb_opq_v[0]) > 1.0f);
        render_pair(mb_prof, true, mb_tr_img, mb_tr_d, mb_tr_v);
        JAGE_CHECK(obs->saw_depth && obs->saw_velocity);
        const int mb_colour_diff = std::abs(int(mb_tr_img[cidx]) - int(mb_opq_img[cidx])) + std::abs(int(mb_tr_img[cidx + 2]) - int(mb_opq_img[cidx + 2]));
        std::printf("    [%s] motion depth opaque=%.4f over-transparent=%.4f vel_x opaque=%.4f over-transparent=%.4f colour_diff=%d split=%d\n",
                    label, static_cast<double>(mb_opq_d), static_cast<double>(mb_tr_d), static_cast<double>(mb_opq_v[0]), static_cast<double>(mb_tr_v[0]), mb_colour_diff, renderer.stats().forward_split ? 1 : 0);
        JAGE_CHECK(dev.capabilities().independent_blend || renderer.stats().forward_split);
        JAGE_CHECK(mb_colour_diff > 20);
        JAGE_CHECK(std::fabs(mb_tr_d - mb_opq_d) < 1e-3f);
        JAGE_CHECK(std::fabs(mb_tr_v[0] - mb_opq_v[0]) < 1e-2f && std::fabs(mb_tr_v[1] - mb_opq_v[1]) < 1e-2f);

        // verify the TemporalResponse::None opaque renders green and is already drawn at AfterRenderingOpaques (before depth copy)
        const std::uint32_t sx = 13, sy = 32;
        const std::size_t sidx = (static_cast<std::size_t>(sy) * settings.width + sx) * 4u;
        JAGE_CHECK(dof_opq_img[sidx + 1] > dof_opq_img[sidx] + 10 && dof_opq_img[sidx + 1] > dof_opq_img[sidx + 2] + 8);
        pre_copy->active = true;
        std::vector<std::uint8_t> probe_img;
        float probe_d = 0;
        std::array<float, 2> probe_v{};
        render_pair(dof_prof, false, probe_img, probe_d, probe_v);
        const std::array<float, 3> side_pre = pre_copy->rgb_at(sx, sy);
        pre_copy->active = false;
        std::printf("    [%s] side opaque pre-copy hdr rgb=(%.3f,%.3f,%.3f) final=(%u,%u,%u)\n",
                    label, static_cast<double>(side_pre[0]), static_cast<double>(side_pre[1]), static_cast<double>(side_pre[2]),
                    unsigned(dof_opq_img[sidx]), unsigned(dof_opq_img[sidx + 1]), unsigned(dof_opq_img[sidx + 2]));
        JAGE_CHECK(side_pre[1] > 0.05f && side_pre[1] > side_pre[0] * 2.5f && side_pre[1] > side_pre[2] * 2.5f);

        // camera background in depth and motion forms without independent_blend: corner pixel must carry the grey image
        struct ClearBg { ~ClearBg() { rn::register_camera_background_source(nullptr); } } clear_bg;
        rn::register_camera_background_source([](jage::ecs::World&, jage::ecs::Entity, rn::CameraBackground& out) {
            static const std::uint8_t kGrey[16] = {160, 160, 160, 160, 160, 160, 160, 160, 160, 160, 160, 160, 160, 160, 160, 160};
            out.width = 4; out.height = 4; out.image = 1;
            out.luminance = kGrey;
            return true;
        });
        const std::size_t bidx = (2u * settings.width + 2u) * 4u;
        std::vector<std::uint8_t> bg_dof_img, bg_mb_img;
        float bg_d = 0;
        std::array<float, 2> bg_v{};
        render_pair(dof_prof, true, bg_dof_img, bg_d, bg_v);
        JAGE_CHECK(std::fabs(bg_d - dof_opq_d) < 1e-3f);
        render_pair(mb_prof, true, bg_mb_img, bg_d, bg_v);
        JAGE_CHECK(std::fabs(bg_d - mb_opq_d) < 1e-3f && std::fabs(bg_v[0] - mb_opq_v[0]) < 1e-2f);
        const auto check_bg_corner = [&](const std::vector<std::uint8_t>& img, const char* kind) {
            const int r = img[bidx], g = img[bidx + 1], b = img[bidx + 2];
            std::printf("    [%s] %s camera-bg corner=(%d,%d,%d)\n", label, kind, r, g, b);
            JAGE_CHECK(r > 80 && g > 80 && b > 80 && std::abs(r - g) <= 8 && std::abs(r - b) <= 8);
            return std::array<int, 3>{r, g, b};
        };
        const std::array<int, 3> corner_dof = check_bg_corner(bg_dof_img, "dof");
        const std::array<int, 3> corner_mb = check_bg_corner(bg_mb_img, "motion");
        if (!rhi_log.errors.empty()) std::printf("    [%s] rhi errors:\n%s", label, rhi_log.errors.c_str());
        JAGE_CHECK(rhi_log.errors.empty());
        return std::pair{corner_dof, corner_mb};
    };

    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-indblend", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const auto native_bg = run_on(*dev, dev->capabilities().independent_blend ? "native" : "native-no-indblend");
    if (dev->capabilities().independent_blend) {
        jage::rhi::DeviceDesc dd;
        dd.name = "renderer-no-indblend";
        dd.capabilities_off = {"independent_blend"};
        std::unique_ptr<jage::rhi::Device> no_ib = jage::test::try_create_native_device(dd);
        JAGE_CHECK(no_ib != nullptr && !no_ib->capabilities().independent_blend);
        if (no_ib != nullptr) {
            const auto off_bg = run_on(*no_ib, "capabilities-off");
            for (std::size_t ch = 0; ch < 3; ++ch) {
                JAGE_CHECK(std::abs(off_bg.first[ch] - native_bg.first[ch]) <= 4);
                JAGE_CHECK(std::abs(off_bg.second[ch] - native_bg.second[ch]) <= 4);
            }
        }
    }
    jage::jobs::stop();
}

// HDR emission (3.5 linear) and bloom pass through the Volume tonemapper (manual 15, "Tonemapping")
namespace {
constexpr float kLowSun[3] = {1.0f, 0.467f, 0.112f};  // a sun a few degrees up
// degrees on the colour circle, the same for a light at every brightness
double hue_of(const std::array<double, 3>& c) {
    const double top = std::max({c[0], c[1], c[2]}), span = top - std::min({c[0], c[1], c[2]});
    if (!(span > 0)) return -1000;
    return 60 * (top == c[0] ? (c[1] - c[2]) / span : top == c[1] ? 2 + (c[2] - c[0]) / span : 4 + (c[0] - c[1]) / span);
}
// what bloom adds around a light in the frame's middle: the frame with it less the one without, over the pixels from `clear` pixels off the middle on
std::array<double, 3> glow_of(rn::Renderer& renderer, jage::ecs::World& world, const rn::RenderSettings& s, std::uint64_t profile, float bloom_most, float intensity, double clear) {
    std::array<std::vector<float>, 2> img;
    std::string error;
    for (std::size_t on = 0; on < 2; ++on) {
        rn::VolumeProfile vp;
        vp.settings.tonemapping.mode = {rn::TonemappingMode::None, true};
        vp.settings.bloom.intensity = {on != 0 ? intensity : 0.0f, true};
        vp.settings.bloom.clamp = {bloom_most, true};
        renderer.volumes().bind_profile(profile, vp);
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_float(world, s, img[on], error));
    }
    std::array<double, 3> glow{};
    float brightest = 0;
    if (img[0].size() != img[1].size() || img[0].size() != static_cast<std::size_t>(s.width) * s.height * 4) { JAGE_CHECK(false); return glow; }
    for (std::uint32_t y = 0; y < s.height; ++y)
        for (std::uint32_t x = 0; x < s.width; ++x) {
            if (std::hypot(x + 0.5 - s.width * 0.5, y + 0.5 - s.height * 0.5) < clear) continue;
            const std::size_t at = (static_cast<std::size_t>(y) * s.width + x) * 4;
            for (std::size_t c = 0; c < 3; ++c) { glow[c] += static_cast<double>(img[1][at + c]) - static_cast<double>(img[0][at + c]); brightest = std::max(brightest, img[1][at + c]); }
        }
    std::printf("      the glow 1 : %.4f : %.4f, %.3f over the frame, its brightest pixel %.3f\n", glow[1] / glow[0], glow[2] / glow[0], glow[0], static_cast<double>(brightest));
    JAGE_CHECK(glow[0] > 0 && brightest < 0.99f);  // the display's own end takes nothing off it
    return glow;
}
// a camera before a dark green wall with a small light patch in the frame's middle
struct PatchRig {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    jage::ecs::Entity camera{};
    rn::RenderSettings settings = rn::test_scene_settings();
    std::string error;
    int materials = 0;
    bool open() {
        if (!jage::test::require_graphics_device(dev, "renderer")) return false;
        if (!jage::jobs::started()) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*dev);
        const bool inited = init_renderer(*renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return false;
        const jage::ecs::TypeId ct[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        camera = world.create(ct);
        world.get<jage::scene::Transform>(camera)->position = {0, 0, 5};
        rn::Camera* cam = world.get<rn::Camera>(camera);
        cam->fov = 45; cam->post_processing = true; cam->dithering = false; cam->exposure_mode = rn::ExposureMode::Fixed;
        const jage::ecs::TypeId et[] = {jage::ecs::type_id<rn::Environment>()};
        rn::Environment* env = world.get<rn::Environment>(world.create(et));
        env->ambient_mode = rn::AmbientMode::Flat; env->ambient_sky_color = {0, 0, 0, 1}; env->ambient_intensity = 0; env->reflection_intensity = 0;
        const jage::ecs::TypeId vt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Volume>()};
        world.get<rn::Volume>(world.create(vt))->profile.id = 9013;
        place(9010, 6.0f, -3.0f);  // wider than the frame: its background reaches the display's white four stops up
        place(9011, 0.3f, 0.15f);
        glow(9010, 0.001f, 0.005f, 0.0015f);
        settings.width = 96; settings.height = 96;
        settings.auto_exposure = false;
        settings.grading_hdr = false;
        return true;
    }
    void place(std::uint64_t id, float size, float z) {
        const jage::ecs::TypeId mt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e = world.create(mt);
        world.get<jage::scene::Transform>(e)->position = {0, 0, z};
        world.get<rn::MeshRenderer>(e)->mesh.id = id;
        world.get<rn::MeshRenderer>(e)->material.id = id;
        renderer->bind_mesh(id, renderer->meshes().add_primitive("test/light-patch-" + std::to_string(id), rn::make_cube(size)));
    }
    void glow(std::uint64_t id, float r, float g, float b) {
        rn::GpuMaterial mat;
        mat.sampler = renderer->textures().sampler();
        mat.base_color[0] = mat.base_color[1] = mat.base_color[2] = 0;
        mat.metallic = mat.smoothness = 0;
        mat.emission_color[0] = r; mat.emission_color[1] = g; mat.emission_color[2] = b; mat.emission_color[3] = 1;
        renderer->bind_material(id, renderer->materials().add("test/light-patch-" + std::to_string(++materials), mat, "Lit", false, false));
    }
};
}  // namespace

// Bug: light over the largest half float was cut channel by channel, so an orange light's glow turned yellow at a brighter exposure.
JAGE_TEST(postgpu, a_lights_glow_keeps_its_hue_over_the_most_a_target_holds) {
    PatchRig rig;
    if (!rig.open()) return;
    rig.glow(9011, 20000 * kLowSun[0], 20000 * kLowSun[1], 20000 * kLowSun[2]);
    struct Case { const char* name; float ev100, bloom_most, intensity; };
    // the last case's glow is made as bright as the first's: a dimmer one shows the steps of the grading table's filter, 1/7936
    constexpr Case kCases[] = {{"below the limit", 15, 65472, 1e-4f}, {"four stops brighter", 11, 65472, 1e-4f}, {"bloom's own limit", 15, 3000, 6.7e-4f}};
    for (const std::uint32_t samples : {1u, 4u}) {
        rig.settings.msaa = samples;
        double below = 0;
        for (const Case& c : kCases) {
            rig.world.get<rn::Camera>(rig.camera)->ev100 = c.ev100;
            const double hue = hue_of(glow_of(*rig.renderer, rig.world, rig.settings, 9013, c.bloom_most, c.intensity, 8));
            if (&c == kCases) below = hue;
            std::printf("    %u samples, %s: hue %.2f degrees\n", samples, c.name, hue);
            JAGE_CHECK(std::abs(hue - below) <= 2 && std::abs(hue - hue_of({static_cast<double>(kLowSun[0]), static_cast<double>(kLowSun[1]), static_cast<double>(kLowSun[2])})) <= 2);
        }
    }
}

// Bug: the grading table ends at 59 times white, where it cut an orange light's channels one by one to yellow. Above it the light keeps its hue and goes on to white.
JAGE_TEST(postgpu, graded_light_keeps_its_hue_over_the_tables_end_and_goes_on_to_white) {
    PatchRig rig;
    if (!rig.open()) return;
    rig.settings.grading_hdr = true;
    rig.glow(9011, 40 * kLowSun[0], 40 * kLowSun[1], 40 * kLowSun[2]);
    rn::VolumeProfile vp;
    vp.settings.tonemapping.mode = {rn::TonemappingMode::Neutral, true};
    rig.renderer->volumes().bind_profile(9013, vp);
    double below = 0, colour_before = 1;
    for (const float ev100 : {15.0f, 13.0f, 9.0f}) {
        rig.world.get<rn::Camera>(rig.camera)->ev100 = ev100;
        rig.world.advance_tick();
        std::vector<float> img;
        JAGE_CHECK(rig.renderer->render_to_float(rig.world, rig.settings, img, rig.error));
        const std::size_t middle = (static_cast<std::size_t>(rig.settings.height / 2) * rig.settings.width + rig.settings.width / 2) * 4;
        if (img.size() < middle + 4) { JAGE_CHECK(false); return; }
        const double top = static_cast<double>(img[middle]), colour = top - static_cast<double>(img[middle + 2]);
        const double hue = hue_of({top, static_cast<double>(img[middle + 1]), static_cast<double>(img[middle + 2])});
        if (ev100 == 15.0f) below = hue;
        std::printf("    EV100 %.0f: %.4f %.4f %.4f, hue %.2f degrees\n", static_cast<double>(ev100), static_cast<double>(img[middle]), static_cast<double>(img[middle + 1]), static_cast<double>(img[middle + 2]), hue);
        JAGE_CHECK(top > 0.99 && colour < colour_before);
        JAGE_CHECK(ev100 == 9.0f ? colour < 0.01 : std::abs(hue - below) <= 2);
        colour_before = colour;
    }
}

// The shaders' limit on light: every bit below it stays, above it the channels keep their ratio, and infinite light passes for the guard behind it.
JAGE_TEST(postgpu, a_limit_on_light_passes_what_is_below_it_and_scales_the_whole_colour_above) {
    namespace r = jage::rhi;
    namespace sh = jage::shaders;
    auto dev = jage::test::try_create_native_device("light-limit", true);
    if (!jage::test::require_graphics_device(dev, "the limit on light")) return;
    if (!dev->capabilities().compute) { std::printf("    the device has no compute\n"); return; }
    const jage::test::TempDir dir("light-limit", false);
    JAGE_CHECK(p::create_directories(dir.path()));
    const std::string source = p::join(dir.path(), "limit_check.slang"), lib = sh::engine_library_path();
    JAGE_CHECK(p::write_text(source, "import light_limit;\nStructuredBuffer<uint4> gAsked;\nRWStructuredBuffer<uint4> gAnswers;\n[shader(\"compute\")] [numthreads(64, 1, 1)] void csMain(uint3 id : SV_DispatchThreadID) {\n"
                                     "    gAnswers[id.x] = uint4(asuint(light_within(asfloat(gAsked[id.x].xyz), asfloat(gAsked[id.x].w))), 0u);\n}\n"));
    sh::CompileRequest req;
    req.source_path = source;
    req.search_paths = {dir.path(), p::join(lib, "rhi"), p::join(lib, "renderer")};
    req.entry = "csMain";
    req.stage = sh::Stage::Compute;
    req.target = r::shader_target(*dev);
    const sh::CompileResult built = sh::compile(req);
    if (!built.ok) std::printf("    %s\n", built.diagnostics.c_str());
    JAGE_CHECK(built.ok);
    if (!built.ok) return;
    std::vector<r::ShaderBinding> bindings;
    std::array<std::uint32_t, 2> slot{};
    for (const sh::Binding& b : built.bindings) {
        bindings.push_back(r::ShaderBinding{b.name, r::BindingKind::StorageBuffer, b.set, b.slot, b.size, b.writable, b.texture});
        slot[b.name == "gAsked" ? 0 : 1] = b.slot;
    }
    r::ShaderDesc sd;
    sd.stage = r::ShaderStage::Compute;
    sd.code = built.code;
    sd.entry = sh::entry_function_name("csMain");
    sd.bindings = bindings;
    sd.threadgroup[0] = 64; sd.threadgroup[1] = sd.threadgroup[2] = 1;
    sd.code_hash = built.key;
    sd.name = "light-limit";
    const std::unique_ptr<r::ShaderObject> shader = dev->create_shader(sd);
    JAGE_CHECK(shader != nullptr);
    if (!shader) return;
    r::ComputePipelineDesc cd;
    cd.compute = shader.get();
    cd.name = "light-limit";
    const r::PipelineHandle pipe = dev->create_compute_pipeline(cd);
    JAGE_CHECK(pipe.valid());
    if (!pipe.valid()) return;
    std::vector<std::array<float, 4>> asked;
    for (const float most : {65504.0f, 60000.0f, 3000.0f, 58.8566f})
        for (const float part : {0.0f, 1e-6f, 0.1f, 0.33333334f, 0.9999999f, 1.0f, 1.0000001f, 1.7f, 16.0f, 1e6f})
            for (const std::array<float, 3> c : {std::array<float, 3>{1, 0.467f, 0.112f}, std::array<float, 3>{0.2f, 1, 0.7f}, std::array<float, 3>{-0.001f, 0.03f, 1}, std::array<float, 3>{1, 1, 1}})
                asked.push_back({c[0] * most * part, c[1] * most * part, c[2] * most * part, most});
    const std::size_t finite = asked.size();
    asked.push_back({std::numeric_limits<float>::infinity(), 3, 0.5f, 65504});
    asked.resize((asked.size() + 63) / 64 * 64, {0, 0, 0, 1});
    const std::uint64_t bytes = asked.size() * sizeof asked[0];
    const auto buffer = [&](r::MemoryKind memory, std::uint32_t usage) {
        r::BufferDesc d;
        d.size = bytes; d.memory = memory; d.usage = usage; d.name = "light-limit";
        const r::BufferHandle b = dev->create_buffer(d);
        JAGE_CHECK(b.valid());
        return b;
    };
    const r::BufferHandle in = buffer(r::MemoryKind::Upload, r::BufferUsage::Storage), out = buffer(r::MemoryKind::Device, r::BufferUsage::Storage | r::BufferUsage::CopySource), back = buffer(r::MemoryKind::Readback, r::BufferUsage::CopyDest);
    std::memcpy(dev->map(in), asked.data(), bytes);
    dev->unmap(in);
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "light-limit");
    cl->begin();
    const r::BufferBarrier to_write[] = {{out, r::ResourceState::Common, r::ResourceState::ShaderWrite}};
    cl->barrier({}, to_write);
    r::ComputePassDesc pass;
    pass.name = "light-limit";
    cl->begin_compute_pass(pass);
    cl->set_pipeline(pipe);
    cl->set_parameter_buffer(r::BindingKind::StorageBuffer, slot[0], in, 0);
    cl->set_parameter_buffer(r::BindingKind::StorageBuffer, slot[1], out, 0);
    cl->dispatch(static_cast<std::uint32_t>(asked.size() / 64), 1, 1);
    cl->end_compute_pass();
    const r::BufferBarrier to_back[] = {{out, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
    cl->barrier({}, to_back);
    cl->copy_buffer(out, 0, back, 0, bytes);
    cl->end();
    r::CommandList* lists[] = {cl};
    dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
    std::vector<std::array<float, 4>> answers(asked.size());
    std::memcpy(answers.data(), dev->map(back), bytes);
    dev->unmap(back);
    std::size_t held = 0, moved = 0, bent = 0;
    for (std::size_t i = 0; i < finite; ++i) {
        const std::array<float, 4>& a = asked[i], &b = answers[i];
        const float top = std::max({a[0], a[1], a[2]});
        if (top <= a[3]) { moved += std::memcmp(a.data(), b.data(), 12) != 0 ? 1u : 0u; continue; }
        ++held;
        for (std::size_t c = 0; c < 3; ++c) bent += std::abs(b[c] - a[c] * (a[3] / top)) > 2e-6f * a[3] || (a[c] == top && b[c] < a[3]) ? 1u : 0u;
    }
    std::printf("    %zu colours, %zu over their limit: %zu below it changed, %zu channels above it off their ratio\n", finite, held, moved, bent);
    JAGE_CHECK(held > 0 && held < finite && moved == 0 && bent == 0);
    JAGE_CHECK(std::isinf(answers[finite][0]) && answers[finite][1] == 3 && answers[finite][2] == 0.5f);
    for (const r::BufferHandle b : {in, out, back}) dev->destroy(b);
    dev->destroy_command_list(cl);
    dev->destroy(pipe);
}

JAGE_TEST(postgpu, hdr_emission_passes_through_every_tonemapper) {
    auto dev = jage::test::create_native_device();
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();

    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;

    jage::ecs::World world;
    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity cam_e = world.create(cam_types);
    world.get<jage::scene::Transform>(cam_e)->position = {0, 0, 5};
    rn::Camera* cam = world.get<rn::Camera>(cam_e);
    cam->fov = 45;
    cam->post_processing = true;
    cam->dithering = false;
    cam->exposure_mode = rn::ExposureMode::Fixed;
    cam->ev100 = 15.0f;

    const jage::ecs::TypeId env_types[] = {jage::ecs::type_id<rn::Environment>()};
    const jage::ecs::Entity env_e = world.create(env_types);
    rn::Environment* env = world.get<rn::Environment>(env_e);
    env->ambient_mode = rn::AmbientMode::Flat;
    env->ambient_sky_color = {0, 0, 0, 1};
    env->ambient_intensity = 0;
    env->reflection_intensity = 0;

    const std::uint32_t mesh_id = renderer.meshes().add_primitive("test/emissive-wall", rn::make_cube(4.0f));
    JAGE_CHECK(mesh_id != 0);
    const jage::ecs::TypeId wall_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity wall_e = world.create(wall_types);
    world.get<jage::scene::Transform>(wall_e)->position = {0, 0, -2};
    world.get<rn::MeshRenderer>(wall_e)->mesh.id = 9001;
    world.get<rn::MeshRenderer>(wall_e)->material.id = 9002;
    renderer.bind_mesh(9001, mesh_id);

    const jage::ecs::TypeId vol_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Volume>()};
    const jage::ecs::Entity vol_e = world.create(vol_types);
    world.get<rn::Volume>(vol_e)->global = true;
    world.get<rn::Volume>(vol_e)->profile.id = 9003;

    int mat_gen = 0;
    const auto set_emission = [&](float r, float g, float b) {
        rn::GpuMaterial mat;
        mat.sampler = renderer.textures().sampler();
        mat.base_color[0] = mat.base_color[1] = mat.base_color[2] = 0.0f;
        mat.metallic = 0.0f;
        mat.smoothness = 0.0f;
        mat.emission_color[0] = r; mat.emission_color[1] = g; mat.emission_color[2] = b; mat.emission_color[3] = 1.0f;
        renderer.bind_material(9002, renderer.materials().add("test/emissive-lit-" + std::to_string(++mat_gen), mat, "Lit", false, false));
        world.advance_tick();
    };

    constexpr std::uint32_t W = 64, H = 64;
    const auto render_profile = [&](const rn::VolumeProfile& vp, bool grading_hdr, std::vector<std::uint8_t>& img) {
        renderer.volumes().bind_profile(9003, vp);
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = W; s.height = H;
        s.post = true;
        s.auto_exposure = false;
        s.grading_hdr = grading_hdr;
        s.display_transform = rn::TonemappingMode::None;
        return renderer.render_to_image(world, s, img, error);
    };
    const auto make_profile = [](rn::TonemappingMode mode, bool bloom = false) {
        rn::VolumeProfile vp;
        vp.name = "tonemap-glow";
        vp.settings.tonemapping.mode = {mode, true};
        if (bloom) {
            vp.settings.bloom.intensity = {0.5f, true};
            vp.settings.bloom.threshold = {0.9f, true};
        }
        return vp;
    };
    const auto px = [](const std::vector<std::uint8_t>& img, std::uint32_t x, std::uint32_t y) -> std::array<int, 3> {
        const std::size_t o = (static_cast<std::size_t>(y) * W + x) * 4;
        return {img[o], img[o + 1], img[o + 2]};
    };
    const auto equal_surface_pixels = [&](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
        std::uint32_t eq = 0;
        for (std::uint32_t y = 24; y < 40; ++y)
            for (std::uint32_t x = 24; x < 40; ++x)
                if (px(a, x, y) == px(b, x, y)) ++eq;
        return eq;
    };

    // 1. Pure 3.5 linear emissive Lit surface: Filmic vs None in both HDR (default) and LDR grading
    set_emission(3.5f, 0.0f, 0.0f);
    for (const bool hdr : {true, false}) {
        std::vector<std::uint8_t> none_img, filmic_img;
        JAGE_CHECK(render_profile(make_profile(rn::TonemappingMode::None), hdr, none_img));
        JAGE_CHECK(render_profile(make_profile(rn::TonemappingMode::Filmic), hdr, filmic_img));
        const auto pn = px(none_img, W / 2, H / 2);
        const auto pf = px(filmic_img, W / 2, H / 2);
        JAGE_CHECK(equal_surface_pixels(none_img, filmic_img) == 0);
        JAGE_CHECK(pn[0] == 255 && pf[0] < 255 && pf[0] >= 238 && pf[0] <= 244 && pf[1] == 0 && pf[2] == 0);
    }

    // 2. Bloom added before tonemapping still rolls off under Filmic
    {
        std::vector<std::uint8_t> bn, bf;
        JAGE_CHECK(render_profile(make_profile(rn::TonemappingMode::None, true), true, bn));
        JAGE_CHECK(render_profile(make_profile(rn::TonemappingMode::Filmic, true), true, bf));
        JAGE_CHECK(equal_surface_pixels(bn, bf) == 0);
        JAGE_CHECK(px(bn, W / 2, H / 2)[0] == 255 && px(bf, W / 2, H / 2)[0] < 255);
    }

    // 3. Saturated emissive colour 0xD80C50 * 3.5 linear across all five modes in HDR and LDR grading
    set_emission(0.686685f * 3.5f, 0.0036765f * 3.5f, 0.0802198f * 3.5f);
    const rn::TonemappingMode modes[] = {
        rn::TonemappingMode::None, rn::TonemappingMode::Neutral, rn::TonemappingMode::ACES,
        rn::TonemappingMode::Filmic, rn::TonemappingMode::AgX,
    };
    for (const bool hdr : {true, false}) {
        std::array<std::vector<std::uint8_t>, 5> imgs;
        std::array<std::array<int, 3>, 5> centres{};
        for (std::size_t i = 0; i < 5; ++i) {
            JAGE_CHECK(render_profile(make_profile(modes[i]), hdr, imgs[i]));
            centres[i] = px(imgs[i], W / 2, H / 2);
        }
        for (std::size_t i = 1; i < 5; ++i) JAGE_CHECK(equal_surface_pixels(imgs[0], imgs[i]) == 0);
        // Neutral, Filmic and AgX roll red strictly below 255; ACES desaturates into green
        JAGE_CHECK(centres[1][0] < 255 && centres[1][1] > centres[0][1] + 50);
        JAGE_CHECK(centres[2][1] > centres[0][1] + 30);
        JAGE_CHECK(centres[3][0] < 240 && centres[3][1] < centres[0][1]);
        JAGE_CHECK(centres[4][0] < 250 && centres[4][1] > centres[0][1] + 30);
        for (std::size_t i = 0; i < 5; ++i)
            for (std::size_t j = i + 1; j < 5; ++j)
                JAGE_CHECK(centres[i] != centres[j]);
    }

    // 4. Tuning Filmic parameters (exposure bias / white point) moves the rolled-off glow
    {
        rn::VolumeProfile base = make_profile(rn::TonemappingMode::Filmic);
        rn::VolumeProfile brighter = base;
        brighter.settings.tonemapping.exposure_bias = {4.0f, true};
        std::vector<std::uint8_t> img_base, img_brighter;
        JAGE_CHECK(render_profile(base, true, img_base));
        JAGE_CHECK(render_profile(brighter, true, img_brighter));
        JAGE_CHECK(px(img_brighter, W / 2, H / 2)[0] > px(img_base, W / 2, H / 2)[0]);
    }
}

// A fading bucket and its still twin order by the fade, whichever cull key the cull stage gave first.
JAGE_TEST(batching, a_fading_bucket_and_its_still_twin_order_by_the_fade_not_by_the_cull_key) {
    rn::Bucket still, fading;
    fading.fading = true;
    for (const std::uint32_t first : {0u, 1u}) {
        still.cull_key = first;
        fading.cull_key = 1u - first;
        for (const rn::BucketOrder order : {&rn::bucket_draws_before, &rn::bucket_draws_before_slots}) JAGE_CHECK(order(still, fading) && !order(fading, still));
    }
}

// Opaque draws order by kind before their keys: procedural ones (the terrain) first, store buckets, indirect ones (ground cover) last.
JAGE_TEST(batching, opaque_procedural_draws_lead_and_indirect_draws_follow_whatever_their_program_keys) {
    rn::Bucket procedural, store, indirect;
    procedural.sort_class = 1;
    procedural.program_order = 3;
    store.program_order = 2;
    indirect.sort_class = 2;
    indirect.program_order = 1;
    for (const rn::BucketOrder order : {&rn::bucket_draws_before, &rn::bucket_draws_before_slots})
        JAGE_CHECK(order(procedural, store) && order(store, indirect) && order(procedural, indirect) && !order(indirect, store) && !order(store, procedural));
}

// A mesh entry set again under another name orders by that name, not by the one it was made with.
JAGE_TEST(batching, a_mesh_entry_set_again_under_another_name_orders_by_that_name) {
    Shared& sh = shared<kBatching>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    rn::MeshStore& meshes = sh.renderer->meshes();
    const std::vector<rn::GpuVertex> vertices(3);
    const jage::rhi::BufferHandle buffer = meshes.upload_vertices(vertices);
    const std::uint32_t entry = meshes.set_procedural(0, "order/first", buffer, 3, {}, 0);
    JAGE_CHECK(entry != 0 && meshes.set_procedural(entry, "order/second", buffer, 3, {}, 0) == entry);
    JAGE_CHECK(meshes.mesh(entry) != nullptr && meshes.mesh(entry)->key_hash == jage::core::fnv1a64("order/second"));
    (void)meshes.remove("order/first");
    sh.device->destroy(buffer);
}

// bindless windows: window-1 texture aliases, buckets grouped by window, passes switch windows only on change
JAGE_TEST(batching, bindless_windows_group_buckets_and_switch_on_change) {
    Shared& sh = shared<kBatching>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    jage::rhi::Device* dev = sh.device.get();
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    const std::uint32_t global = dev->capabilities().bindless_global;
    const std::uint32_t expected_global = dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots ? jage::rhi::gles::kGlobalHandles : 2048u;  // the slot map's global range on GL
    JAGE_CHECK(global == expected_global && renderer.textures().find("jage/bayer-8") < global && renderer.textures().find("test/checker") >= global);
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    const jage::rhi::Capabilities& caps = dev->capabilities();
    if (caps.binding == jage::rhi::BindingModel::TextureSlots) {
        // each texture set has its own window: a window hint changes nothing, and the buckets keep the pipeline-first order
        for (const std::size_t m : {std::size_t{2}, std::size_t{8}}) {
            const std::uint32_t before = renderer.materials().window(ts.materials[m]);
            const rn::GpuMaterial rec = *renderer.materials().record(ts.materials[m]);
            const std::uint32_t again = renderer.materials().add(m == 2 ? "test/simple-lit" : "test/ground", rec, m == 2 ? "SimpleLit" : "Lit", false, false, 1);
            JAGE_CHECK(again == ts.materials[m] && renderer.materials().window(again) == before);
            JAGE_CHECK(jage::rhi::bindless_window(renderer.materials().record(again)->base_map, caps) == before);
        }
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
        const std::vector<rn::Bucket>& buckets = renderer.buckets();
        JAGE_CHECK(std::is_sorted(buckets.begin(), buckets.end(), rn::bucket_order(caps)));
        std::printf("    %u window switches over %zu buckets\n", renderer.bindless_window_switches(), buckets.size());
        return;
    }
    JAGE_CHECK(renderer.bindless_window_switches() == 0);  // every material in window 0
    for (const rn::Bucket& b : renderer.buckets()) JAGE_CHECK(b.window == 0);
    // the simple-lit and ground materials (both sample the checker) into window 1
    for (const std::size_t m : {std::size_t{2}, std::size_t{8}}) {
        const rn::GpuMaterial rec = *renderer.materials().record(ts.materials[m]);
        const std::uint32_t again = renderer.materials().add(m == 2 ? "test/simple-lit" : "test/ground", rec, m == 2 ? "SimpleLit" : "Lit", false, false, 1);
        JAGE_CHECK(again == ts.materials[m] && renderer.materials().window(again) == 1);
        JAGE_CHECK(jage::rhi::bindless_window(renderer.materials().record(again)->base_map, caps) == 1);
    }
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    bool in_one = false, grouped = true;
    std::uint32_t last = 0;
    for (const rn::Bucket& b : renderer.buckets()) {
        if (b.material == ts.materials[2]) in_one = b.window == 1;
        if (!b.transparent) { if (b.window < last) grouped = false; last = b.window; }
    }
    JAGE_CHECK(in_one && grouped);
    // forward and depth-normals switch once to window 1, each shadow view drawing a window-1 caster once
    const std::uint32_t switches = renderer.bindless_window_switches();
    std::printf("    %u window switches\n", switches);
    JAGE_CHECK(switches >= 1 && switches <= 2 + renderer.stats().shadow_views);
}

// Texture slots: the test scene's forward pass binds and writes once per run of one pipeline and window; table devices count no binds.
JAGE_TEST(batching, gl_draws_bind_only_what_changed) {
    {
        Shared& sh = shared<kBatching>();
        if (sh.renderer && sh.device->capabilities().binding != jage::rhi::BindingModel::TextureSlots) {
            jage::ecs::World world;
            rn::TestScene ts;
            std::string error;
            std::vector<std::uint8_t> pixels;
            JAGE_CHECK(rn::build_test_scene(*sh.renderer, world, ts, error) && sh.renderer->render_to_image(world, rn::test_scene_settings(), pixels, error));
            JAGE_CHECK(sh.renderer->stats().texture_binds == 0 && sh.renderer->stats().table_writes == sh.renderer->bindless_window_switches());
        }
    }
    for (const jage::rhi::DeviceClass cls : {jage::rhi::DeviceClass::Gl31, jage::rhi::DeviceClass::Gl30}) {
        const char* name = cls == jage::rhi::DeviceClass::Gl31 ? "gl31" : "gl30";
        std::unique_ptr<jage::rhi::Device> dev = jage::test::create_gles_device(cls, "the binding counts of the test scene");
        if (dev == nullptr) return;
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        jage::ecs::World world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
        const rn::RenderSettings settings = rn::test_scene_settings();
        std::vector<std::uint8_t> pixels;
        JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
        jage::rhi::gles::BindingCounts all;
        std::vector<jage::rhi::gles::PassBindingCounts> passes;
        JAGE_CHECK(jage::rhi::gles::frame_binding_counts(*dev, dev->frame_index() - 1, all, &passes));  // end_frame moved the index on
        JAGE_CHECK(renderer.stats().texture_binds == all.unit_binds && renderer.stats().table_writes == all.slot_map_writes + all.record_map_writes);
        // a run: consecutive camera buckets of one pipeline and window
        std::uint32_t runs = 0;
        const rn::Bucket* last = nullptr;
        for (const rn::Bucket& b : renderer.buckets()) {
            const auto key = [](const rn::Bucket& k) { return std::tie(k.transparent, k.program, k.variant, k.render_state, k.stencil_state, k.stencil_ref, k.double_sided, k.flipped, k.layout, k.outline, k.window); };
            if (last == nullptr || key(*last) != key(b)) ++runs;
            last = &b;
        }
        jage::rhi::gles::BindingCounts fwd;
        for (const jage::rhi::gles::PassBindingCounts& p : passes) {
            const jage::rhi::gles::BindingCounts& c = p.counts;
            std::printf("    %s %s: %llu draws, %llu unit binds, %llu sampler binds, %llu slot map writes, %llu record map writes, %llu program binds\n", name, p.pass.c_str(),
                        static_cast<unsigned long long>(c.draws), static_cast<unsigned long long>(c.unit_binds), static_cast<unsigned long long>(c.sampler_binds),
                        static_cast<unsigned long long>(c.slot_map_writes), static_cast<unsigned long long>(c.record_map_writes), static_cast<unsigned long long>(c.program_binds));
            if (p.pass != "forward") continue;
            fwd = c;
        }
        std::printf("    %s frame: %llu draws, %llu unit binds, %llu map writes; forward: %u buckets in %u runs\n", name, static_cast<unsigned long long>(all.draws),
                    static_cast<unsigned long long>(all.unit_binds), static_cast<unsigned long long>(all.slot_map_writes + all.record_map_writes),
                    static_cast<unsigned>(renderer.buckets().size()), runs);
        // per run at most the 2 record units, the 14 slot units and the pass start's white rebinds; one slot map and one record map
        JAGE_CHECK(fwd.draws >= renderer.buckets().size() && fwd.draws > runs);
        JAGE_CHECK(fwd.unit_binds <= 16ull * runs + 8 && fwd.slot_map_writes <= runs + 1 && fwd.record_map_writes <= runs + 1 && fwd.program_binds <= runs);
    }
}

namespace {
// `jage quality change` on the weather stage from low to high, once for the two cases below: a GPU device's rise bound of 1 MiB, a CPU device's of 65536.
const std::string& gl_change_output() {
    static std::string text;
    static bool ran = false;
    if (ran) return text;
    ran = true;
    const jage::test::TempDir tmp("quality-change-gl", false);
    const std::string folder = p::join(tmp.path(), "out");
    p::ProcessResult res;
    const std::string_view args[] = {"quality", "change", "--require", "--size", "160x90", "--frames", "8", "--scenes", "weather-stage", "--tiers", "low,high",
                                     "--max-rise-mib", "1", "--max-rise-software-mib", "65536", "--out", folder};
    (void)jage::test::run_process(JAGE_CLI_BINARY, args, res);
    text = res.stdout_text + res.stderr_text;
    return text;
}
std::string line_with(const std::string& text, std::string_view what) {
    const std::size_t at = text.find(what);
    if (at == std::string::npos) return {};
    const std::size_t from = text.rfind('\n', at) + 1, to = text.find('\n', at);
    return text.substr(from, to == std::string::npos ? to : to - from);
}
}  // namespace

// On a device of the low shader profile every frame after a commit of `jage quality change` equals its fresh start's: the fresh start takes the profile's low forms.
JAGE_TEST(batching, a_quality_change_on_a_low_profile_device_equals_its_fresh_start) {
    Shared& sh = shared<kBatching>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    if (!sh.renderer->low_forms(rn::RenderSettings{})) { std::printf("    the device's shader profile is not the low one: its fresh starts take no low forms, nothing to pin here\n"); return; }
    const std::string line = line_with(gl_change_output(), "weather-stage low -> high: commit at");
    std::printf("    %s\n", line.empty() ? gl_change_output().c_str() : line.c_str());
    JAGE_CHECK(line.find("equal to a fresh start's frame of the same age from 0 frames after the commit") != std::string::npos);
}

// OpenGL ES on a CPU device takes `--max-rise-software-mib` as its bound of the resident rise, as Vulkan on one does.
JAGE_TEST(batching, a_quality_change_on_a_cpu_gl_device_takes_the_software_rise_bound) {
    Shared& sh = shared<kBatching>();
    if (!jage::test::require_graphics_device(sh.renderer, "renderer")) return;
    const auto& caps = sh.device->capabilities();
    if (caps.backend != jage::rhi::Backend::Gles || !caps.software) { std::printf("    not OpenGL ES on a CPU device: nothing to pin here\n"); return; }
    const std::string& text = gl_change_output();
    const std::string rise = line_with(text, "weather-stage: resident memory rises by"), failed = line_with(text, "FAILED, resident memory rises");
    std::printf("    %s\n", rise.empty() ? text.c_str() : rise.c_str());
    if (!failed.empty()) std::printf("    %s\n", failed.c_str());
    JAGE_CHECK(!rise.empty() && failed.empty());
}

JAGE_TEST(materials, a_reused_texture_index_gets_a_fresh_sampler_twin) {
    namespace r = jage::rhi;
    const auto forced = jage::test::forced_gles_class();
    auto dev = jage::test::create_gles_device(forced == r::DeviceClass::None ? r::DeviceClass::Gl30 : forced, "reused sampler twin");
    if (dev == nullptr) return;
    rn::WindowRegistry registry(*dev);
    r::TextureDesc desc;
    desc.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    desc.residency = r::BindlessResidency::Window;
    const auto place = [&](std::uint32_t primary) {
        std::uint32_t own = primary, twin = primary;
        std::uint32_t* fields[] = {&own};
        const rn::WindowRegistry::Twin twins[] = {{&twin, 17}};
        const auto window = registry.place(fields, rn::WindowRegistry::Holder::Material, rn::WindowRegistry::kAnyWindow, nullptr, nullptr, twins);
        JAGE_CHECK(own != twin && twin != 0 && own != r::kInvalidBindless && twin != r::kInvalidBindless);
        JAGE_CHECK(dev->bindless_free(window) + 2 == dev->capabilities().window_handles);
        return window;
    };
    const auto first = dev->create_texture(desc);
    const auto index = dev->bindless_index(first);
    const auto window = place(index);
    registry.drop_texture(index);
    dev->begin_frame();
    dev->destroy(first);
    dev->end_frame();
    dev->wait_idle();
    dev->reclaim_deferred();
    dev->wait_idle();
    const auto second = dev->create_texture(desc);
    JAGE_CHECK(dev->bindless_index(second) == index);
    const auto again = place(dev->bindless_index(second));
    JAGE_CHECK(again == window);
    registry.drop(window);
    registry.drop(again);
    dev->destroy(second);
}

// Texture slots: every distinct texture set has a window of its own, equal sets share it, a released window is taken again, and a decal
// and a texture-draw pair of a material's set take the material's window.
JAGE_TEST(materials, on_texture_slots_each_texture_set_has_its_own_window) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::create_gles_device(jage::rhi::DeviceClass::Gl30, "texture windows on texture slots");
    if (dev == nullptr) return;
    const jage::rhi::Capabilities& caps = dev->capabilities();
    rn::MaterialStore materials(*dev);
    rn::DecalMaterialStore decals(*dev);
    decals.set_window_registry(materials.window_registry());
    rn::WindowRegistry& registry = *materials.window_registry();
    std::vector<jage::rhi::TextureHandle> textures;
    const auto texture = [&] {
        jage::rhi::TextureDesc td;
        td.usage = jage::rhi::TextureUsage::Sampled | jage::rhi::TextureUsage::Bindless;
        td.residency = jage::rhi::BindlessResidency::Window;
        textures.push_back(dev->create_texture(td));
        return dev->bindless_index(textures.back());
    };
    std::vector<std::uint32_t> t;
    for (int i = 0; i < 302; ++i) t.push_back(texture());
    const std::uint64_t errors = jage::core::diagnostic_counts().error;
    const auto material = [&](std::uint32_t a, std::uint32_t b) {
        rn::GpuMaterial rec;
        rec.base_map = a;
        rec.bump_map = b;
        return rec;
    };
    std::set<std::uint32_t> windows;
    std::vector<std::uint32_t> index;
    for (std::uint32_t i = 0; i < 300; ++i) {
        index.push_back(materials.add("set-" + std::to_string(i), material(t[i], t[i + 1]), "Lit", false, false));
        const std::uint32_t w = materials.window(index.back());
        windows.insert(w);
        const rn::GpuMaterial* rec = materials.record(index.back());
        JAGE_CHECK(rec != nullptr && jage::rhi::bindless_window(rec->base_map, caps) == w && jage::rhi::bindless_window(rec->bump_map, caps) == w);
    }
    JAGE_CHECK(windows.size() == 300 && jage::core::diagnostic_counts().error == errors && registry.held_windows() == 300);
    // an equal set, in another field order, shares the window
    const std::uint32_t w0 = materials.window(index[0]);
    const std::uint32_t twin = materials.add("set-0-twin", material(t[1], t[0]), "Lit", false, false);
    JAGE_CHECK(materials.window(twin) == w0 && registry.holders(w0) == 2);
    // a decal and a texture-draw pair of the same set take it too
    rn::GpuDecalMaterial decal;
    decal.base_map = t[0];
    decal.normal_map = t[1];
    const std::uint32_t d = decals.add("set-0-decal", decal);
    JAGE_CHECK(decals.window(d) == w0 && registry.holders(w0) == 3);
    std::uint32_t a = t[0], b = t[1];
    std::uint32_t* pair[] = {&a, &b};
    JAGE_CHECK(registry.place(pair, rn::WindowRegistry::Holder::TextureDraw) == w0 && registry.holders(w0) == 4);
    JAGE_CHECK(registry.place(pair, rn::WindowRegistry::Holder::TextureDraw) == w0 && registry.holders(w0) == 4);  // a pair drawn again holds no more
    // the last holder of a window leaves: its aliases go after the frames in flight, and the next new set takes it
    const std::uint32_t w5 = materials.window(index[5]);
    JAGE_CHECK(materials.remove("set-5") && registry.holders(w5) == 0);
    for (int f = 0; f < 4; ++f) { dev->begin_frame(); dev->end_frame(); }
    JAGE_CHECK(dev->bindless_free(w5) == caps.window_handles);
    const std::uint32_t fresh = materials.add("set-new", material(t[300], t[301]), "Lit", false, false);
    JAGE_CHECK(materials.window(fresh) == w5 && jage::core::diagnostic_counts().error == errors);
    for (const jage::rhi::TextureHandle h : textures) dev->destroy(h);
}

// the low profile's shaders (constant-buffer handle table) render the same references on Metal
JAGE_TEST(scene, the_low_profile_renders_the_references_through_the_constant_buffer_table) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!rn::runs_low_profile(dev->capabilities().backend)) { std::printf("%s", rn::kLowProfileSkipped); return; }
    if (!jage::jobs::started()) jage::jobs::start();
    const std::string previous_profile = jage::shaders::default_profile();
    jage::shaders::set_default_profile("low");
    struct Restore { std::string p; ~Restore() { jage::shaders::set_default_profile(p); } } restore{previous_profile};
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    // materials in window 1 behind a pad texture: a draw without the window switch would read the pad and differ
    const std::uint8_t grey[4] = {128, 128, 128, 255};
    const std::uint32_t pad = renderer.textures().add_rgba8("test/window-pad", 1, 1, grey, false);
    const std::uint32_t pad1 = dev->bindless_alias(pad, 1);
    JAGE_CHECK(jage::rhi::bindless_window(pad1, dev->capabilities()) == 1);
    for (const std::size_t m : {std::size_t{2}, std::size_t{8}}) {
        const rn::GpuMaterial rec = *renderer.materials().record(ts.materials[m]);
        (void)renderer.materials().add(m == 2 ? "test/simple-lit" : "test/ground", rec, m == 2 ? "SimpleLit" : "Lit", false, false, 1);
        JAGE_CHECK(renderer.materials().window(ts.materials[m]) == 1);
    }
    const std::uint32_t checker = renderer.textures().find("test/checker"), checker1 = renderer.materials().record(ts.materials[2])->base_map;
    JAGE_CHECK(jage::rhi::bindless_window(checker1, dev->capabilities()) == 1 && checker1 % jage::rhi::kBindlessWindowHandles != checker % jage::rhi::kBindlessWindowHandles);
    JAGE_CHECK(renderer.textures().find("jage/bayer-8") < dev->capabilities().bindless_global);
    // the low profile's renderer keys against its own references (manual chapter 15, "Low-profile lit path")
    const rn::RenderSettings settings = rn::test_scene_settings("low");
    JAGE_CHECK(settings.sh_evaluation == rn::ShEvaluation::PerVertex && settings.max_lights_per_cluster == 8);
    auto compare = [&](const std::vector<std::uint8_t>& pixels, const char* name, const char* desktop) {
        // the low tier draws its sky from the map: drawn, not black, on every backend
        JAGE_CHECK(sky_rows_lit(pixels, settings.width, 8));
        std::vector<std::uint8_t> ref, desk;
        const std::string file = scene_ref(name, dev->capabilities().backend);
        if (!jage::test::load_reference(file, pixels, ref, rn::owns_reference(dev->capabilities().backend))) return;
        // by the adapter's rule: a hardware D3D12 adapter draws a penumbra pixel beside WARP's file (manual 15, "Reference images")
        const jage::test::ReferenceDifference diff = jage::test::compare_with_reference(pixels, ref, 4, jage::test::reference_adapter(dev->capabilities()));
        if (diff.bytes != 0) std::printf("    %s: %zu bytes differ, %zu pixels beyond %d levels (%zu allowed on a hardware adapter), %zu beyond %d\n", name, diff.bytes, diff.pixels, jage::test::kHardwareLevels, diff.allowed, diff.beyond, jage::test::kHardwareLimit);
        if (!diff.holds) jage::test::keep_actual(file, pixels);
        JAGE_CHECK(diff.holds);
        JAGE_CHECK(jage::test::read_reference(scene_ref(desktop, dev->capabilities().backend), desk) && desk.size() == pixels.size());
        // file against file: the levels an adapter draws beside the references' writer are no part of the profile's distance
        const ImageDifference d = image_difference(ref, desk);
        std::printf("    %s against %s: max %u, mean %.3f, %.2f%% of the pixels over 4\n", name, desktop, d.max, d.mean, d.share_over_4 * 100.0);
        // Metal max 95: the shadow edge over the gold sphere's highlight at (101, 89) one pixel over; 17 counts of room for another backend
        JAGE_CHECK(d.max <= 112 && d.mean < 0.25 && d.share_over_4 < 0.014);
    };
    // a frame is a function of the scene: drawn again, and by a fresh renderer over a fresh world, it has the same bytes
    auto same = [&](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, const char* what) {
        if (a != b) std::printf("    %s: %zu bytes differ from the first frame\n", what, jage::rhi::compare_reference(a, b, 0));
        JAGE_CHECK(a == b);
    };
    std::vector<std::uint8_t> plain, graded, again;
    JAGE_CHECK(renderer.render_to_image(world, settings, plain, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(renderer.stats().sky_map_baked);
    for (const rn::Bucket& b : renderer.buckets()) JAGE_CHECK(b.program != 0 || (b.variant & rn::kLitSpecialised) != 0);
    compare(plain, "test-scene-low", "test-scene");
    JAGE_CHECK(renderer.render_to_image(world, settings, again, error));
    same(again, plain, "test-scene-low drawn again");
    {
        rn::Renderer fresh(*dev);
        const bool fresh_inited = init_renderer(fresh, error);
        JAGE_CHECK(fresh_inited);
        if (!fresh_inited) return;
        jage::ecs::World fresh_world;
        rn::TestScene fresh_scene;
        JAGE_CHECK(rn::build_test_scene(fresh, fresh_world, fresh_scene, error));
        JAGE_CHECK(fresh.render_to_image(fresh_world, settings, again, error));
        same(again, plain, "test-scene-low from a fresh renderer");
    }
    JAGE_CHECK(rn::add_global_volume(renderer, world, fixture("evening.volume.json"), error));
    JAGE_CHECK(renderer.render_to_image(world, settings, graded, error));
    compare(graded, "test-scene-evening-low", "test-scene-evening");
    JAGE_CHECK(renderer.render_to_image(world, settings, again, error));
    same(again, graded, "test-scene-evening-low drawn again");
    jage::jobs::stop();
}

// A Simple Lit plane under one point light reads the cluster lists the cull pass wrote without a validation message, under D3D12's GPU-based validation there.
JAGE_TEST(lit, a_lit_draw_reads_gpu_culled_clusters_without_a_validation_message) {
    jage::rhi::DeviceDesc dd;
    dd.name = "renderer-gpu-validation";
    dd.validation = true;
    dd.gpu_validation = true;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device(dd);
    if (!jage::test::require_graphics_device(dev, "the clusters under GPU-based validation")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    std::string error;
    {
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        rn::Renderer renderer(*dev);
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        renderer.bind_mesh(0x7C10001, renderer.meshes().add_primitive("clusters/ground", rn::make_plane(8, 1)));
        rn::GpuMaterial grey;
        grey.base_color[0] = grey.base_color[1] = grey.base_color[2] = 0.6f;
        grey.flags = rn::kSimpleLit | rn::kReceiveShadowsOff | rn::kEnvironmentReflectionsOff;  // the smallest Lit shader: GPU-based validation patches it at first use
        renderer.bind_material(0x7C10011, renderer.materials().add("clusters/grey", grey, "Lit", false, false));
        jage::ecs::World world;
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity ground = world.create(types);
        world.get<rn::MeshRenderer>(ground)->mesh.id = 0x7C10001;
        world.get<rn::MeshRenderer>(ground)->material.id = 0x7C10011;
        const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity lamp = world.create(light_types);
        world.get<jage::scene::Transform>(lamp)->position = {0, 1, 0};
        rn::Light* l = world.get<rn::Light>(lamp);
        l->kind = rn::LightKind::Point; rn::set_reference_intensity(*l, 6); l->range = 4; l->shadows = false;
        const jage::ecs::TypeId camera_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity camera = world.create(camera_types);
        world.get<jage::scene::Transform>(camera)->position = {0, 3, 4};
        world.get<jage::scene::Transform>(camera)->rotation = rn::quat_from_euler_degrees(-35, 0, 0);
        rn::Camera* c = world.get<rn::Camera>(camera);
        c->fov = 50; c->msaa = 1; c->clear_flags = rn::CameraClearFlags::SolidColor; c->clear_color = {0.2f, 0.3f, 0.4f, 1};
        world.advance_tick();
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 64; s.height = 36; s.msaa = 1; s.post = false; s.shadows = false;
        s.contact_shadows = rn::ContactShadowsTier::Off;
        const jage::rhi::ValidationCount before = jage::rhi::validation_count_in_process();
        std::vector<std::uint8_t> pixels;
        JAGE_CHECK(renderer.render_to_image(world, s, pixels, error));
        // the lamp makes the lists: the cull pass, or the job system on a device whose compute writes no buffer
        const bool cpu_lists = !(dev->capabilities().compute && dev->capabilities().compute_buffers);
        JAGE_CHECK(renderer.stats().cluster_cull == !cpu_lists && renderer.stats().cluster_cpu == cpu_lists);
        dev->wait_idle();
        const jage::rhi::ValidationCount after = jage::rhi::validation_count_in_process();
        const jage::rhi::Backend backend = dev->capabilities().backend;
        std::printf("    %.*s: %llu validation messages, GPU-based validation %s\n", static_cast<int>(jage::rhi::backend_name(backend).size()), jage::rhi::backend_name(backend).data(),
                    static_cast<unsigned long long>(after.messages - before.messages),
                    after.gpu_devices > 0 ? "on" : backend == jage::rhi::Backend::D3D12 ? "not offered by this debug layer" : "is D3D12's only");
        JAGE_CHECK(after.messages == before.messages && dev->gpu_errors() == 0);
    }
    jage::jobs::stop();
}

// Lit's specialised variants carry only the paths a material can take and draw the desktop image
JAGE_TEST(lit, specialised_variants_and_the_lighting_forms) {
    // the feature bits of the test scene's materials
    rn::GpuMaterial lit;
    JAGE_CHECK(rn::lit_material_bits(lit) == (rn::kLitPbr | rn::kLitShadows | rn::kLitReflections));
    lit.stylised[1] = 0.1f;
    JAGE_CHECK((rn::lit_material_bits(lit) & rn::kLitStylised) == 0);
    lit.stylised[0] = 3;
    JAGE_CHECK((rn::lit_material_bits(lit) & rn::kLitStylised) == 0);
    rn::GpuMaterial unlit;
    unlit.flags = rn::kUnlit;
    unlit.emission_color[0] = 1;
    JAGE_CHECK(rn::lit_material_bits(unlit) == (rn::kLitUnlit | rn::kLitEmission));
    rn::GpuMaterial simple;
    simple.flags = rn::kSimpleLit | rn::kReceiveShadowsOff | rn::kClearCoat;
    simple.metallic_gloss_map = 5; simple.occlusion_map = 6;
    JAGE_CHECK(rn::lit_material_bits(simple) == (rn::kLitSimple | rn::kLitMaps | rn::kLitReflections));  // Simple Lit reads no occlusion map and has no coat
    rn::GpuMaterial complex;
    complex.flags = rn::kClearCoat | rn::kDetail | rn::kAlphaClip | rn::kOutline | rn::kEnvironmentReflectionsOff;
    complex.detail_normal_map = 3; complex.parallax_map = 4; complex.occlusion_map = 7;
    JAGE_CHECK(rn::lit_material_bits(complex) == (rn::kLitPbr | rn::kLitClearCoat | rn::kLitDetail | rn::kLitNormalMap | rn::kLitParallax | rn::kLitAlphaClip | rn::kLitStylised | rn::kLitMaps | rn::kLitShadows));
    // the frame bits: none on the desktop with per-pixel forms; the low profile's per-vertex ambient probe
    rn::RenderSettings desk;
    desk.shadow_filter = 1;  // the low tier's filter
    JAGE_CHECK(rn::lit_frame_bits(desk, false) == 0);
    JAGE_CHECK(rn::lit_frame_bits(desk, true) == (rn::kLitSpecialised | rn::kLitReduced | rn::kLitShVertex | rn::kLitPcf1));  // the default PCF radius 1, fixed at compile time
    rn::RenderSettings forms;
    forms.shadow_filter = 1;
    forms.sh_evaluation = rn::ShEvaluation::Mixed;
    forms.additional_lights = rn::AdditionalLights::PerVertex;
    forms.debug_view = 2;
    JAGE_CHECK(rn::lit_frame_bits(forms, false) == (rn::kLitSpecialised | rn::kLitReduced | rn::kLitShMixed | rn::kLitVertexLights | rn::kLitDebug | rn::kLitPcf1));
    forms.shadow_filter = 0;
    forms.reflection_probe_blending = true;
    JAGE_CHECK((rn::lit_frame_bits(forms, false) & (rn::kLitPcf0 | rn::kLitPcf1 | rn::kLitProbeBlend)) == (rn::kLitPcf0 | rn::kLitProbeBlend));
    forms.shadow_filter = 2;
    JAGE_CHECK((rn::lit_frame_bits(forms, false) & (rn::kLitPcf0 | rn::kLitPcf1)) == 0);  // a wider kernel keeps the camera's radius
    forms.shadow_filter = 1;
    forms.reflection_probe_blending = false;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer image checks")) return;
    if (!rn::runs_low_profile(dev->capabilities().backend)) { std::printf("%s", rn::kLowProfileSkipped); return; }
    if (!jage::jobs::started()) jage::jobs::start();
    const std::string previous_profile = jage::shaders::default_profile();
    jage::shaders::set_default_profile("low");
    struct Restore { std::string p; ~Restore() { jage::shaders::set_default_profile(p); } } restore{previous_profile};
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    std::vector<std::uint8_t> desktop_ref, pixels;
    JAGE_CHECK(p::read_file(scene_ref("test-scene", dev->capabilities().backend), desktop_ref));
    // the reduced lighting with the ambient probe per pixel: the desktop image
    rn::RenderSettings s = rn::test_scene_settings("low");
    s.sh_evaluation = rn::ShEvaluation::PerPixel;
    const rn::RenderSettings desk_tier = rn::test_scene_settings();
    s.shadow_filter = desk_tier.shadow_filter; s.shadow_atlas = desk_tier.shadow_atlas; s.shadow_level_resolution = desk_tier.shadow_level_resolution;  // the desktop's shadow tier: the lighting is compared
    JAGE_CHECK(renderer.render_to_image(world, s, pixels, error));
    std::set<std::uint32_t> variants;
    for (const rn::Bucket& b : renderer.buckets()) if (b.program == 0) { JAGE_CHECK((b.variant & (rn::kLitSpecialised | rn::kLitReduced)) == (rn::kLitSpecialised | rn::kLitReduced) && (b.variant & rn::kLitShVertex) == 0); variants.insert(b.variant); }
    std::printf("    %zu Lit variants in the test scene\n", variants.size());
    JAGE_CHECK(variants.size() == 6);  // Lit (both workflows, the transparent and the ground share it), Simple Lit, Unlit, Toon, Flat, alpha clip
    if (dev->capabilities().backend == jage::rhi::Backend::Gles) {
        // the GL classes draw the low profile alone: their file is the test scene's own frame, the probe per vertex, no desktop image
        std::vector<std::uint8_t> own;
        JAGE_CHECK(renderer.render_to_image(world, rn::test_scene_settings(), own, error));
        const std::size_t off = jage::rhi::compare_reference(own, desktop_ref, 4);
        std::printf("    the GL reference is the low profile's own frame: %zu bytes off it, the per-pixel probe %zu\n", off, jage::rhi::compare_reference(pixels, desktop_ref, 4));
        JAGE_CHECK(off == 0);
    } else {
        const std::size_t exact = jage::rhi::compare_reference(pixels, desktop_ref, 4);
        if (exact != 0) std::printf("    reduced lighting: %zu bytes differ from the desktop reference\n", exact);
        JAGE_CHECK(exact == 0);
        // the mixed ambient probe (L2 per vertex): within the reference tolerance as well
        s.sh_evaluation = rn::ShEvaluation::Mixed;
        JAGE_CHECK(renderer.render_to_image(world, s, pixels, error));
        JAGE_CHECK(jage::rhi::compare_reference(pixels, desktop_ref, 4) == 0);
    }
    // additional lights Disabled without the fold: the image of the scene whose lamp and spot give no light; with it, their light stays as ambient
    s.sh_evaluation = rn::ShEvaluation::PerPixel;
    s.additional_lights = rn::AdditionalLights::Disabled;
    s.light_fold = false;
    std::vector<std::uint8_t> disabled, dark, folded;
    JAGE_CHECK(renderer.render_to_image(world, s, disabled, error));
    s.light_fold = true;
    JAGE_CHECK(renderer.render_to_image(world, s, folded, error));
    world.get<rn::Light>(ts.lamp)->intensity = 0;
    world.get<rn::Light>(ts.spot)->intensity = 0;
    world.advance_tick();
    s.additional_lights = rn::AdditionalLights::PerPixel;
    JAGE_CHECK(renderer.render_to_image(world, s, dark, error));
    JAGE_CHECK(jage::rhi::compare_reference(disabled, dark, 1) == 0 && jage::rhi::compare_reference(disabled, desktop_ref, 4) != 0);
    const auto sum = [](const std::vector<std::uint8_t>& p) { std::uint64_t t = 0; for (std::size_t i = 0; i < p.size(); i += 4) t += p[i] + p[i + 1] + p[i + 2]; return t; };
    std::printf("    Disabled: %llu without the fold, %llu with it, %llu with the lamps\n", static_cast<unsigned long long>(sum(disabled)), static_cast<unsigned long long>(sum(folded)), static_cast<unsigned long long>(sum(desktop_ref)));
    JAGE_CHECK(sum(folded) > sum(disabled) && sum(folded) < sum(desktop_ref));
    rn::set_reference_intensity(*world.get<rn::Light>(ts.lamp), 6);
    rn::set_reference_intensity(*world.get<rn::Light>(ts.spot), 12);
    world.advance_tick();
    // the additional lights per vertex (over the cluster's lights: Lambert, unshadowed, interpolated)
    s.additional_lights = rn::AdditionalLights::PerVertex;
    JAGE_CHECK(renderer.render_to_image(world, s, pixels, error));
    const ImageDifference vd = image_difference(pixels, desktop_ref);
    std::printf("    additional lights per vertex against the desktop reference: max %u, mean %.3f, %.2f%% over 4\n", vd.max, vd.mean, vd.share_over_4 * 100.0);
    JAGE_CHECK(vd.mean > 0.5 && vd.mean < 6.0);
    // the cluster cap: with one light per cluster the cluster light count view (4) shows at most the main light and one more
    s.additional_lights = rn::AdditionalLights::PerPixel;
    s.max_lights_per_cluster = 1;
    s.debug_view = 4;
    JAGE_CHECK(renderer.render_to_image(world, s, pixels, error));
    std::uint8_t most = 0;
    for (std::size_t i = 0; i < pixels.size(); i += 4) if (pixels[i + 2] == 0) most = std::max(most, pixels[i]);  // red n/16, sRGB-encoded, on the lit pixels (blue 0)
    s.max_lights_per_cluster = 64;
    std::vector<std::uint8_t> uncapped;
    JAGE_CHECK(renderer.render_to_image(world, s, uncapped, error));
    std::uint8_t most_uncapped = 0;
    for (std::size_t i = 0; i < uncapped.size(); i += 4) if (uncapped[i + 2] == 0) most_uncapped = std::max(most_uncapped, uncapped[i]);
    std::printf("    cluster light count: capped %u, uncapped %u (sRGB of n/16: 99 for two lights, 120 for three)\n", most, most_uncapped);
    JAGE_CHECK(most <= 101 && most_uncapped > most);
    // a filter fixed at compile time is the same sum as the light's filter read from its record: filters 0 and 2
    s.debug_view = 0;
    s.max_lights_per_cluster = 64;
    s.sh_evaluation = rn::ShEvaluation::PerPixel;
    // a platform from outside the tree whose shaders are the low profile's has no desktop variants to draw with
    if (dev->capabilities().backend == jage::rhi::Backend::External && jage::core::platform_descriptor::kShaderProfile == "low") {
        std::printf("    the filter read from the record is not compared: this platform has the low profile's shaders alone\n");
    } else {
        jage::shaders::set_default_profile({});
        rn::Renderer desktop(*dev);
        jage::ecs::World dworld;
        rn::TestScene dts;
        const bool desktop_inited = init_renderer(desktop, error);
        JAGE_CHECK(desktop_inited);
        if (!desktop_inited) return;
        JAGE_CHECK(rn::build_test_scene(desktop, dworld, dts, error));
        jage::shaders::set_default_profile("low");
        for (const std::uint32_t radius : {0u, 2u}) {
            s.shadow_filter = radius;
            JAGE_CHECK(renderer.render_to_image(world, s, pixels, error));
            JAGE_CHECK((renderer.buckets().front().variant & (rn::kLitPcf0 | rn::kLitPcf1)) == (radius == 0 ? rn::kLitPcf0 : 0u));
            jage::shaders::set_default_profile({});
            std::vector<std::uint8_t> per_tap;
            JAGE_CHECK(desktop.render_to_image(dworld, s, per_tap, error));
            jage::shaders::set_default_profile("low");
            const std::size_t kernel_diff = jage::rhi::compare_reference(pixels, per_tap, 4);
            if (kernel_diff != 0) std::printf("    shadow filter %u: %zu bytes differ between the fixed and the record's filter\n", radius, kernel_diff);
            JAGE_CHECK(kernel_diff == 0);
        }
    }
    s.shadow_filter = 1;
    // cross-fading instances draw in their own bucket with the dither clip; the others without it
    for (const jage::ecs::Entity e : ts.entities) if (rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e)) mr->lod_fade_width = 1;  // every LOD band fades (the lodfade test's setup)
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, s, pixels, error) && renderer.stats().lod_fading > 0);
    std::size_t fade_buckets = 0, still_buckets = 0;
    for (const rn::Bucket& b : renderer.buckets()) {
        if (b.program != 0) continue;
        bool fading = false, still = false;
        for (std::uint32_t k = 0; k < b.instance_count; ++k) (renderer.drawn_record(b, k).lod_fade != 0.0f ? fading : still) = true;
        JAGE_CHECK(!(fading && still) && fading == ((b.variant & rn::kLitLodFade) != 0));
        fade_buckets += fading ? 1u : 0u;
        still_buckets += still ? 1u : 0u;
    }
    JAGE_CHECK(fade_buckets > 0 && still_buckets > 0);
    jage::jobs::stop();
}

JAGE_TEST(lit, low_profile_tests_restore_the_previous_default_profile) {
    const std::string saved = jage::shaders::default_profile();
    struct Restore { std::string p; ~Restore() { jage::shaders::set_default_profile(p); } } restore{saved};
    const bool jobs_before = jage::jobs::started();
    for (const auto& [name, fn] : std::initializer_list<std::pair<const char*, void (*)()>>{
             {"shadows.the_low_profile_gives_every_view_past_512_its_record_and_every_lamp_its_shadow",
              &jage_test_shadows_the_low_profile_gives_every_view_past_512_its_record_and_every_lamp_its_shadow},
             {"scene.the_low_profile_renders_the_references_through_the_constant_buffer_table",
              &jage_test_scene_the_low_profile_renders_the_references_through_the_constant_buffer_table},
             {"lit.specialised_variants_and_the_lighting_forms",
              &jage_test_lit_specialised_variants_and_the_lighting_forms},
         }) {
        jage::shaders::set_default_profile("low");
        fn();
        const std::string after = jage::shaders::default_profile();
        if (after != "low") std::printf("    %s left default_profile \"%s\" instead of \"low\"\n", name, after.c_str());
        JAGE_CHECK(after == "low");
    }
    if (jobs_before && !jage::jobs::started()) jage::jobs::start();
}

// Camera Only is the default mode: a moving object blurs by its own velocity in Camera And Objects alone.
JAGE_TEST(motion, camera_only_blur_leaves_a_moving_object_sharp_and_objects_mode_blurs_it) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::RenderSettings settings = rn::test_scene_settings();
    JAGE_CHECK(rn::MotionBlur{}.mode.value == rn::MotionBlurMode::CameraOnly);
    // Move the cube in all three runs so its shadow uses the same moving tile.
    settings.forward_targets = rn::ForwardTargets::Motion;
    auto render = [&](rn::MotionBlurMode mode, bool blur, std::vector<std::uint8_t>& out) -> bool {
        rn::Renderer renderer(*dev);
        std::string error;
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return false;
        jage::ecs::World world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
        world.get<rn::Camera>(ts.camera)->post_processing = true;
        rn::VolumeProfile prof;
        prof.settings.motion_blur.intensity = {blur ? 1.0f : 0.0f, true};
        prof.settings.motion_blur.clamp = {0.2f, true};
        prof.settings.motion_blur.quality = {rn::MotionBlurQuality::High, true};
        prof.settings.motion_blur.mode = {mode, true};
        renderer.volumes().bind_profile(9, prof);
        const jage::ecs::TypeId vt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Volume>()};
        world.get<rn::Volume>(world.create(vt))->profile.id = 9;
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, settings, out, error));
        world.get<jage::scene::Transform>(ts.entities[1])->position.y += 1.5f;
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, settings, out, error));
        return true;
    };
    std::vector<std::uint8_t> sharp, camera_only, objects;
    if (!render(rn::MotionBlurMode::CameraOnly, false, sharp) ||
        !render(rn::MotionBlurMode::CameraOnly, true, camera_only) ||
        !render(rn::MotionBlurMode::CameraAndObjects, true, objects)) {
        jage::jobs::stop();
        return;
    }
    const double d_camera = mean_abs_diff(camera_only, sharp), d_objects = mean_abs_diff(objects, sharp);
    std::printf("    against the sharp moved pose: camera only %.3f, camera and objects %.3f\n", d_camera, d_objects);
    JAGE_CHECK(d_camera < 0.02 && d_objects > 0.1);
    jage::jobs::stop();
}

namespace {
// One draw of a mesh at its own vertices for every camera.
struct OneProceduralDraw final : rn::ProceduralSource {
    rn::ProceduralDraw draw;
    void collect(rn::Renderer&, const rn::ProceduralView&, std::vector<rn::ProceduralDraw>& out) override { out.push_back(draw); }
    void record(rn::Renderer&, const rn::ProceduralView&, std::vector<jage::rendergraph::ResourceUse>&) override {}
};
}  // namespace

JAGE_TEST(motion, velocity_drives_motion_blur_only_when_things_move) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> still, blurred_still, moved_sharp, moved_blur;
    world.get<rn::Camera>(ts.camera)->post_processing = true;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, still, error));
    rn::VolumeProfile prof;
    prof.settings.motion_blur.intensity = {1, true};
    prof.settings.motion_blur.clamp = {0.2f, true};
    prof.settings.motion_blur.quality = {rn::MotionBlurQuality::High, true};
    renderer.volumes().bind_profile(9, prof);
    const jage::ecs::TypeId vt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Volume>()};
    const jage::ecs::Entity ve = world.create(vt);
    world.get<rn::Volume>(ve)->profile.id = 9;
    world.advance_tick();
    // nothing moves: zero velocity, the blur is a no-op up to the dither
    JAGE_CHECK(renderer.render_to_image(world, settings, blurred_still, error) && renderer.stats().post_passes == 2);  // motion blur, uber
    JAGE_CHECK(mean_abs_diff(still, blurred_still) < 0.5);
    // the camera pans between two frames: the second frame is blurred against a sharp render of the same pose
    world.get<jage::scene::Transform>(ts.camera)->position.x += 0.4f;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, moved_blur, error));
    rn::Renderer sharp(*dev);
    jage::ecs::World w2;
    rn::TestScene ts2;
    const bool sharp_inited = init_renderer(sharp, error);
    JAGE_CHECK(sharp_inited);
    if (!sharp_inited) return;
    JAGE_CHECK(rn::build_test_scene(sharp, w2, ts2, error));
    w2.get<jage::scene::Transform>(ts2.camera)->position.x += 0.4f;
    w2.get<rn::Camera>(ts2.camera)->post_processing = true;
    w2.advance_tick();
    JAGE_CHECK(sharp.render_to_image(w2, settings, moved_sharp, error));
    JAGE_CHECK(sharpness(moved_blur, settings.width, 0, 120, 320, 175) < sharpness(moved_sharp, settings.width, 0, 120, 320, 175) * 0.9);
    // a floating origin's move (SceneOrigin) moves camera and previous frame alike: motion vectors stay zero, no blur
    std::vector<std::uint8_t> settled, shifted;
    const jage::ecs::Entity scene_origin = world.create<jage::scene::SceneOrigin>();
    world.get<jage::scene::SceneOrigin>(scene_origin)->ecef = {6378137.0, 0, 0};
    jage::scene::OriginWatch watch(world);
    (void)watch.moved();
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, settled, error));
    {
        jage::ecs::Query roots(world, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::scene::Transform>()}, {jage::ecs::type_id<jage::ecs::Parent>()}, {}, {}, true});
        world.advance_tick();
        world.get<jage::scene::SceneOrigin>(scene_origin)->ecef = {6378137.0, 37.5, 12.25};
        JAGE_CHECK(watch.moved());
        for (jage::ecs::ChunkView& v : roots.chunks())
            for (jage::scene::Transform& t : v.get<jage::scene::Transform>()) { t.position = watch.map(t.position); t.rotation = watch.map_rotation(t.rotation); }
    }
    JAGE_CHECK(renderer.render_to_image(world, settings, shifted, error));
    JAGE_CHECK(mean_abs_diff(settled, shifted) < 0.5);
    // a move of the render origin moves the last frame's matrices with it: the frame two cells out matches, a procedural draw's history is this origin's
    const std::vector<std::uint8_t> reference = shifted;
    OneProceduralDraw source;  // at the world origin: out of the view two cells out
    source.draw.mesh = ts.mesh_cube; source.draw.material = ts.materials[0];
    source.draw.bounds_min = {-1e6f, -1e6f, -1e6f}; source.draw.bounds_max = {1e6f, 1e6f, 1e6f};
    renderer.add_procedural_source(&source);
    JAGE_CHECK(renderer.render_to_image(world, settings, settled, error));
    const jage::schema::Vec3 before = renderer.render_origin();
    {
        jage::ecs::Query roots(world, jage::ecs::QueryDesc{{jage::ecs::type_id<jage::scene::Transform>()}, {jage::ecs::type_id<jage::ecs::Parent>()}, {}, {}, true});
        world.advance_tick();
        world.get<jage::scene::SceneOrigin>(scene_origin)->ecef = {6378137.0, 37.5 - 2.0 * static_cast<double>(rn::Renderer::kRenderOriginGrid), 12.25};  // the roots 2 cells east
        JAGE_CHECK(watch.moved());
        for (jage::ecs::ChunkView& v : roots.chunks())
            for (jage::scene::Transform& t : v.get<jage::scene::Transform>()) { t.position = watch.map(t.position); t.rotation = watch.map_rotation(t.rotation); }
    }
    JAGE_CHECK(renderer.render_to_image(world, settings, shifted, error));
    const jage::schema::Vec3 after = renderer.render_origin();
    std::size_t procedural = 0;
    for (const rn::GpuInstance& g : renderer.instances())
        if (g.world[12] == -after.x && g.world[14] == -after.z && g.world[0] == 1) { ++procedural; JAGE_CHECK(g.prev_world[12] == -after.x && g.prev_world[14] == -after.z); }
    std::printf("    render origin %.0f m to %.0f m: %zu procedural instance records, frames %.3f apart\n", static_cast<double>(before.x), static_cast<double>(after.x), procedural, mean_abs_diff(reference, shifted));
    JAGE_CHECK(after.x == before.x + 2 * rn::Renderer::kRenderOriginGrid && procedural > 0);
    JAGE_CHECK(mean_abs_diff(reference, shifted) < 0.5);
    renderer.remove_procedural_source(&source);
    jage::jobs::stop();
}

// The render origin's grid is the world's: the same place keeps its remainder over it wherever a Flat world's origin moves
JAGE_TEST(motion, the_render_origins_grid_stands_in_a_flat_world_when_its_origin_moves) {
    const double g = static_cast<double>(rn::Renderer::kRenderOriginGrid);
    const jage::core::Vec3d place{700'123.0, 4.0, -400'321.0};
    jage::schema::Vec3 at{};
    double off = 0, away = 0;
    for (const double way : {0.0, 333.25, 5000.4, 811'000.7}) {
        const jage::core::Vec3d scene{690'000.3 + way, 35.0, -400'000.0 - way};
        const jage::schema::Vec3 camera{static_cast<float>(place.x - scene.x), static_cast<float>(place.y - scene.y), static_cast<float>(place.z - scene.z)};
        at = rn::Renderer::next_render_origin(at, scene, camera);
        off = std::max({off, std::fabs(std::remainder(scene.x + static_cast<double>(at.x), g)), std::fabs(std::remainder(scene.z + static_cast<double>(at.z), g))});
        away = std::max({away, std::fabs(static_cast<double>(camera.x - at.x)), std::fabs(static_cast<double>(camera.z - at.z))});
        const jage::schema::Vec3 again = rn::Renderer::next_render_origin(at, scene, camera);
        JAGE_CHECK(again.x == at.x && again.y == at.y && again.z == at.z && at.y == 0.0f);
    }
    std::printf("    over four origins the grid is at most %.6f m off the world's, the camera at most %.1f m from it\n", off, away);
    JAGE_CHECK(off < 0.05 && away <= g);
    // without a Flat origin the grid is the world's own, and a camera within a cell keeps the origin
    const jage::schema::Vec3 near_zero = rn::Renderer::next_render_origin({}, {}, {900, 0, -1000}), out = rn::Renderer::next_render_origin({}, {}, {1600, 0, 100});
    JAGE_CHECK(near_zero.x == 0.0f && near_zero.z == 0.0f && out.x == 2048.0f && out.z == 0.0f);
}

// A move of the render origin shifted the last frame's matrices only through the instances' common shift: a frame without static instances
// (open sea, procedural draws alone) and an instance spawned on the move frame took a velocity of a whole cell.
JAGE_TEST(motion, a_render_origin_move_without_static_instances_keeps_the_motion_vectors_of_a_frame_without_one) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::RenderSettings settings = rn::test_scene_settings();
    // the camera steps 1 m along x, from base - 0.5 to base + 0.5; quads of a procedural source and a cube spawned on the second frame
    auto run = [&](float base, std::vector<std::uint8_t>& out, jage::schema::Vec3& origins) -> bool {
        rn::Renderer renderer(*dev);
        std::string error;
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return false;
        jage::ecs::World props, world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, props, ts, error));
        rn::VolumeProfile prof;
        prof.settings.motion_blur.intensity = {1, true};
        prof.settings.motion_blur.clamp = {0.2f, true};
        prof.settings.motion_blur.quality = {rn::MotionBlurQuality::High, true};
        prof.settings.motion_blur.mode = {rn::MotionBlurMode::CameraAndObjects, true};
        renderer.volumes().bind_profile(9, prof);
        const jage::ecs::TypeId vt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Volume>()};
        world.get<rn::Volume>(world.create(vt))->profile.id = 9;
        const jage::ecs::TypeId ct[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = world.create(ct);
        world.get<jage::scene::Transform>(cam)->position = {base - 0.5f, 1.5f, 0};
        rn::Camera* c = world.get<rn::Camera>(cam);
        c->fov = 55; c->post_processing = true; c->clear_color = {0.09f, 0.1f, 0.13f, 1};
        const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
        std::vector<rn::GpuVertex> vertices;
        std::vector<std::uint32_t> indices;
        for (int q = 0; q < 5; ++q) {
            const rn::ParticleQuad pq = rn::make_particle_quad({base + static_cast<float>(q) - 2.0f, 1.0f + 0.3f * static_cast<float>(q % 2), -6.0f}, 0.6f, 0.6f, full, full, 0, white);
            const std::uint32_t first = static_cast<std::uint32_t>(vertices.size());
            vertices.insert(vertices.end(), pq.vertices.begin(), pq.vertices.end());
            for (const std::uint32_t i : pq.indices) indices.push_back(first + i);
        }
        OneProceduralDraw source;
        source.draw.mesh = renderer.meshes().add_vertices("test/origin-quads", vertices, indices);
        source.draw.material = ts.materials[0];
        source.draw.bounds_min = {base - 3, 0, -7}; source.draw.bounds_max = {base + 3, 3, -5};
        renderer.add_procedural_source(&source);
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, settings, out, error));
        origins.x = renderer.render_origin().x;
        world.get<jage::scene::Transform>(cam)->position.x = base + 0.5f;
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity spawned = world.create(types);
        world.get<jage::scene::Transform>(spawned)->position = {base + 0.25f, 1.25f, -4.0f};
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(spawned);
        mr->mesh.id = 5100; mr->material.id = 5101;
        renderer.bind_mesh(5100, ts.mesh_cube);
        renderer.bind_material(5101, ts.materials[1]);
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, settings, out, error));
        origins.z = renderer.render_origin().x;
        renderer.remove_procedural_source(&source);
        return true;
    };
    std::vector<std::uint8_t> moved, still;
    jage::schema::Vec3 o_moved{}, o_still{};
    if (!run(rn::Renderer::kRenderOriginGrid, moved, o_moved) || !run(0, still, o_still)) {
        jage::jobs::stop();
        return;
    }
    const double apart = mean_abs_diff(moved, still);
    std::printf("    render origin %.0f m then %.0f m against %.0f m then %.0f m: the second frames %.3f apart\n", static_cast<double>(o_moved.x), static_cast<double>(o_moved.z), static_cast<double>(o_still.x), static_cast<double>(o_still.z), apart);
    JAGE_CHECK(o_moved.x == 0 && o_moved.z == rn::Renderer::kRenderOriginGrid && o_still.x == 0 && o_still.z == 0);
    JAGE_CHECK(apart < 0.05);  // 0.337 with the last frame's matrices left at the old origin
    jage::jobs::stop();
}


JAGE_TEST(grading, urp_modes_colour_lookup_and_lens_dirt) {
    // The preparation formulas are pinned through their effect on a render; the CPU side first:
    rn::PostSettings defaults;
    JAGE_CHECK(!defaults.grading_active() && !defaults.uber_active());
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    rn::RenderSettings settings = urp_post_settings();
    settings.msaa = 1;
    std::vector<std::uint8_t> off, ldr, hdr, lut_identity, lut_invert, dirt;
    JAGE_CHECK(renderer.render_to_image(world, settings, off, error));
    world.get<rn::Camera>(ts.camera)->post_processing = true;
    world.advance_tick();
    // post-processing on without volumes: the identity LDR LUT only quantises
    JAGE_CHECK(renderer.render_to_image(world, settings, ldr, error) && renderer.stats().post_passes == 2);
    JAGE_CHECK(mean_abs_diff(off, ldr) < 1.0);
    settings.grading_hdr = true;
    JAGE_CHECK(renderer.render_to_image(world, settings, hdr, error));
    JAGE_CHECK(mean_abs_diff(off, hdr) < 1.0);
    settings.grading_hdr = false;
    // colour lookup: an identity strip LUT changes nothing, an inverting one inverts
    const std::uint32_t n = 16;
    std::vector<std::uint8_t> ident(static_cast<std::size_t>(n * n) * n * 4), inv(ident.size());
    for (std::uint32_t b = 0; b < n; ++b) for (std::uint32_t g = 0; g < n; ++g) for (std::uint32_t r = 0; r < n; ++r) {
        const std::size_t i = (static_cast<std::size_t>(g) * n * n + b * n + r) * 4;
        const auto v = [&](std::uint32_t c) { return static_cast<std::uint8_t>(c * 255 / (n - 1)); };
        ident[i] = v(r); ident[i + 1] = v(n - 1 - g); ident[i + 2] = v(b); ident[i + 3] = 255;  // rows run top to bottom, green grows upwards
        inv[i] = static_cast<std::uint8_t>(255 - v(r)); inv[i + 1] = static_cast<std::uint8_t>(255 - v(n - 1 - g)); inv[i + 2] = static_cast<std::uint8_t>(255 - v(b)); inv[i + 3] = 255;
    }
    renderer.bind_post_texture("test/lut-identity", renderer.textures().add_rgba8("test/lut-identity", n * n, n, ident, false), n * n, n);
    renderer.bind_post_texture("test/lut-invert", renderer.textures().add_rgba8("test/lut-invert", n * n, n, inv, false), n * n, n);
    const jage::ecs::TypeId vt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Volume>()};
    const jage::ecs::Entity ve = world.create(vt);
    world.get<rn::Volume>(ve)->profile.id = 31;
    world.advance_tick();
    rn::VolumeProfile prof;
    prof.settings.color_lookup.texture = {"test/lut-identity", true};
    prof.settings.color_lookup.contribution = {1, true};
    renderer.volumes().bind_profile(31, prof);
    JAGE_CHECK(renderer.render_to_image(world, settings, lut_identity, error));
    JAGE_CHECK(mean_abs_diff(ldr, lut_identity) < 3.0);
    prof.settings.color_lookup.texture = {"test/lut-invert", true};
    renderer.volumes().bind_profile(31, prof);
    JAGE_CHECK(renderer.render_to_image(world, settings, lut_invert, error));
    // the sky (top left, JAGE's default physical sky): its blue over its red turns into red over blue
    std::printf("    sky pixel %d %d %d, inverted %d %d %d\n", ldr[4 * 5], ldr[4 * 5 + 1], ldr[4 * 5 + 2], lut_invert[4 * 5], lut_invert[4 * 5 + 1], lut_invert[4 * 5 + 2]);
    JAGE_CHECK(ldr[4 * 5 + 2] > ldr[4 * 5] + 20 && lut_invert[4 * 5 + 2] + 20 < lut_invert[4 * 5]);
    // lens dirt multiplies the bloom: with dirt the bright unlit sphere glows wider
    std::vector<std::uint8_t> white(64 * 64 * 4, 255);
    renderer.bind_post_texture("test/dirt", renderer.textures().add_rgba8("test/dirt", 64, 64, white, true), 64, 64);
    rn::VolumeProfile b;
    b.settings.bloom.intensity = {1, true};
    b.settings.bloom.threshold = {0.6f, true};
    renderer.volumes().bind_profile(31, b);
    std::vector<std::uint8_t> bloom_only;
    JAGE_CHECK(renderer.render_to_image(world, settings, bloom_only, error));
    b.settings.bloom.dirt_texture = {"test/dirt", true};
    b.settings.bloom.dirt_intensity = {3, true};
    renderer.volumes().bind_profile(31, b);
    JAGE_CHECK(renderer.render_to_image(world, settings, dirt, error));
    JAGE_CHECK(mean_abs_diff(bloom_only, dirt) > 0.2);
    jage::jobs::stop();
}

namespace {
struct RecordingFeature final : rn::RendererFeature {
    RecordingFeature(std::string n, rn::RenderPassEvent e, int o, std::vector<std::string>* log) : name_(std::move(n)), event_(e), offset_(o), log_(log) {}
    std::string_view name() const noexcept override { return name_; }
    rn::RenderPassEvent event() const noexcept override { return event_; }
    int event_offset() const noexcept override { return offset_; }
    void record(rn::FeatureFrame& frame) override { log_->push_back(name_ + (frame.samples > 1 ? ":msaa" : ":single")); }
    std::string name_; rn::RenderPassEvent event_; int offset_; std::vector<std::string>* log_;
};
std::uint8_t srgb_invert(std::uint8_t v) {
    const float c = static_cast<float>(v) / 255.0f;
    const float l = c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
    const float inv = std::max(1.0f - l, 0.0f);
    const float e = inv <= 0.0031308f ? inv * 12.92f : 1.055f * std::pow(inv, 1.0f / 2.4f) - 0.055f;
    return static_cast<std::uint8_t>(std::clamp(e, 0.0f, 1.0f) * 255.0f + 0.5f);
}
}  // namespace

// Play: a full-screen pass a frame asks for the first time is compiled beside the frames; a file that does not compile is said once,
// the frames go on without the pass, and it comes when the file is saved again
JAGE_TEST(features, a_full_screen_pass_asked_for_in_play_is_made_beside_the_frames) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(init_renderer(renderer, error));
    jage::ecs::World world;
    rn::TestScene ts;
    if (!error.empty() || !rn::build_test_scene(renderer, world, ts, error)) { JAGE_CHECK(false); return; }
    const rn::RenderSettings settings = rn::test_scene_settings();
    const jage::test::TempDir tmp("renderer-play-pass");
    const std::string file = jage::platform::join(tmp.path(), "invert.slang");
    std::string source;
    JAGE_CHECK(jage::platform::read_text(fixture("shaders/invert.slang"), source) && jage::platform::write_text(file, "this is no shader\n" + source));
    const jage::shaders::ProjectRootScope root(tmp.path());
    std::vector<std::uint8_t> plain, img;
    JAGE_CHECK(renderer.render_to_image(world, settings, plain, error));
    struct Said {
        std::atomic<int> errors{0};
        static void sink(const jage::core::Diagnostic& d, void* u) {
            if (d.severity == jage::core::Severity::Error && d.message.find("invert.slang") != std::string::npos) static_cast<Said*>(u)->errors.fetch_add(1);
        }
    } said;
    void* user = nullptr;
    const auto previous = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink(&Said::sink, &said);
    renderer.set_threaded_pipelines(true, 0);
    rn::FullscreenFeatureDesc d;
    d.name = "invert";
    d.shader = file;
    d.entry = "fsInvert";
    d.params[0] = 1;
    renderer.add_feature(std::make_unique<rn::FullscreenFeature>(d));
    const auto& pass = static_cast<const rn::FullscreenFeature&>(*renderer.features().front());
    jage::rhi::note_objects(true);
    (void)jage::rhi::take_noted_objects();
    // frames until the pass answers: `drawn` it changed the picture, else it holds its error; both counted on the frames' thread
    const auto until = [&](bool drawn) {
        std::size_t frames = 0;
        for (const jage::test::HangDeadline deadline(120); deadline.open(); ++frames) {
            JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
            if (drawn ? mean_abs_diff(plain, img) > 5 : !pass.error().empty()) return frames + 1;
            jage::platform::sleep_ns(2'000'000);
        }
        return std::size_t{0};
    };
    const std::size_t refused = until(false);
    for (int k = 0; k < 5; ++k) JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && mean_abs_diff(plain, img) < 0.5);
    JAGE_CHECK(refused > 1 && said.errors.load() == 1);
    // a clock that ticks in whole seconds sees the second save too
    jage::platform::FileInfo saved;
    JAGE_CHECK(jage::platform::stat(file, saved) && jage::platform::write_text(file, source) && jage::platform::set_modified_time(file, saved.modified_ns + 2'000'000'000));
    const std::size_t came = until(true);
    std::size_t here = 0, beside = 0;
    for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects())
        if (o.name.contains("invert") || o.name.contains("fsInvert")) ++(o.thread == jage::platform::current_thread_id() ? here : beside);
    jage::rhi::note_objects(false);
    jage::core::set_diagnostic_sink(previous, user);
    std::printf("    the broken file was refused after %zu frames and said %d times, the saved one drew after %zu; its programs on a frame %zu, beside %zu\n", refused, said.errors.load(), came, here, beside);
    JAGE_CHECK(came > 0 && here == 0 && beside >= 2);
    renderer.set_threaded_pipelines(false);
}

JAGE_TEST(features, injection_points_order_split_and_full_screen_passes) {
    rn::RenderPassEvent e;
    JAGE_CHECK(rn::render_pass_event_from_name("AfterRenderingOpaques", e) && e == rn::RenderPassEvent::AfterRenderingOpaques && rn::render_pass_event_name(e) == "AfterRenderingOpaques");
    JAGE_CHECK(rn::render_pass_event_from_name("AfterRenderingGbuffer", e) && e == rn::RenderPassEvent::AfterRenderingPrePasses && !rn::render_pass_event_from_name("Nope", e));
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> plain, img;
    JAGE_CHECK(renderer.render_to_image(world, settings, plain, error));
    // order: event, then offset, then insertion; MSAA target inside the forward pass, resolved after
    std::vector<std::string> log;
    using E = rn::RenderPassEvent;
    renderer.add_feature(std::make_unique<RecordingFeature>("after-post", E::AfterRenderingPostProcessing, 0, &log));
    renderer.add_feature(std::make_unique<RecordingFeature>("reconstructed", E::AfterReconstruction, 0, &log));
    renderer.add_feature(std::make_unique<RecordingFeature>("opaque-b", E::AfterRenderingOpaques, 0, &log));
    renderer.add_feature(std::make_unique<RecordingFeature>("opaque-a", E::AfterRenderingOpaques, -1, &log));
    renderer.add_feature(std::make_unique<RecordingFeature>("shadows", E::BeforeRenderingShadows, 0, &log));
    renderer.add_feature(std::make_unique<RecordingFeature>("transparent", E::AfterRenderingTransparents, 0, &log));
    renderer.add_feature(std::make_unique<RecordingFeature>("before-opaque", E::BeforeRenderingOpaques, 0, &log));
    renderer.add_feature(std::make_unique<RecordingFeature>("before-post", E::BeforeRenderingPostProcessing, 0, &log));
    renderer.add_feature(std::make_unique<RecordingFeature>("end", E::AfterRendering, 0, &log));
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const std::vector<std::string> expected = {"shadows:msaa", "before-opaque:msaa", "opaque-a:msaa", "opaque-b:msaa", "transparent:msaa", "before-post:single", "reconstructed:single", "after-post:single", "end:single"};
    JAGE_CHECK(log == expected);
    if (log != expected) for (const std::string& l : log) std::printf("    %s\n", l.c_str());
    // recording features change nothing: split forward, clear pass and late resolve render the same image
    JAGE_CHECK(mean_abs_diff(plain, img) < 0.01);
    for (const char* n : {"after-post", "reconstructed", "opaque-b", "opaque-a", "shadows", "transparent", "before-opaque", "before-post", "end"}) JAGE_CHECK(renderer.remove_feature(n));
    JAGE_CHECK(renderer.features().empty() && !renderer.remove_feature("end"));
    // full-screen pass after post-processing: an exact inversion
    rn::FullscreenFeatureDesc d;
    d.name = "invert";
    const jage::shaders::ProjectRootScope fixture_root(JAGE_RENDERER_FIXTURES);
    d.shader = fixture("shaders/invert.slang");
    d.entry = "fsInvert";
    d.params[0] = 1;
    renderer.add_feature(std::make_unique<rn::FullscreenFeature>(d));
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    std::size_t off = 0;
    for (std::size_t i = 0; i < img.size(); i += 4) for (int c = 0; c < 3; ++c) if (std::abs(static_cast<int>(img[i + static_cast<std::size_t>(c)]) - static_cast<int>(srgb_invert(plain[i + static_cast<std::size_t>(c)]))) > 3) ++off;
    JAGE_CHECK(off < img.size() / 4 / 100);
    // after the opaques with 4x MSAA: the ground is inverted, the transparent cube drawn afterwards is not
    renderer.remove_feature("invert");
    d.event = E::AfterRenderingOpaques;
    renderer.add_feature(std::make_unique<rn::FullscreenFeature>(d));
    std::vector<std::uint8_t> mid;
    JAGE_CHECK(renderer.render_to_image(world, settings, mid, error));
    const std::size_t ground = (static_cast<std::size_t>(170) * settings.width + 160) * 4;
    JAGE_CHECK(std::abs(static_cast<int>(mid[ground]) - static_cast<int>(img[ground])) <= 4);  // opaque ground: inverted like the full-frame inversion
    // the transparent cube's pixels differ from the full inversion (it was drawn on top of the inverted opaques)
    const std::size_t cube = (static_cast<std::size_t>(90) * settings.width + 228) * 4;
    JAGE_CHECK(std::abs(static_cast<int>(mid[cube + 2]) - static_cast<int>(img[cube + 2])) > 8);
    // before the opaques: fill the screen; the geometry covers it, and so does the skybox (it draws after the opaques)
    renderer.remove_feature("invert");
    d.event = E::BeforeRenderingOpaques;
    d.params[0] = 0; d.params[1] = 1; d.params[4] = 1; d.params[5] = 0; d.params[6] = 0;
    renderer.add_feature(std::make_unique<rn::FullscreenFeature>(d));
    std::vector<std::uint8_t> filled;
    JAGE_CHECK(renderer.render_to_image(world, settings, filled, error));
    JAGE_CHECK(filled[4 * 5] == plain[4 * 5] && filled[4 * 5 + 2] == plain[4 * 5 + 2] && std::abs(static_cast<int>(filled[ground]) - static_cast<int>(plain[ground])) <= 2);
    // a solid colour camera has no skybox: the fill stays where no geometry is
    world.get<rn::Camera>(ts.camera)->clear_flags = rn::CameraClearFlags::SolidColor;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, filled, error));
    JAGE_CHECK(filled[4 * 5] > 240 && filled[4 * 5 + 1] < 10 && std::abs(static_cast<int>(filled[ground]) - static_cast<int>(plain[ground])) <= 2 && !renderer.stats().skybox);
    world.get<rn::Camera>(ts.camera)->clear_flags = rn::CameraClearFlags::Skybox;
    world.advance_tick();
    // after the transparents with MSAA: inverted before the late resolve, the whole frame matches the post-processing inversion
    renderer.remove_feature("invert");
    d.event = E::AfterRenderingTransparents;
    d.params[0] = 1; d.params[1] = 0;
    renderer.add_feature(std::make_unique<rn::FullscreenFeature>(d));
    std::vector<std::uint8_t> late;
    JAGE_CHECK(renderer.render_to_image(world, settings, late, error));
    JAGE_CHECK(mean_abs_diff(late, img) < 1.5);
    jage::jobs::stop();
}

namespace {
int g_custom_made = 0;
JAGE_RENDERER_FEATURE("TestCustom", [](const jage::core::json::Value& d, std::string_view, std::string&) -> std::unique_ptr<rn::RendererFeature> {
    ++g_custom_made;
    static std::vector<std::string> sink;
    rn::RenderPassEvent e = rn::RenderPassEvent::AfterRenderingOpaques;
    if (const jage::core::json::Value* v = d.find("event")) (void)rn::render_pass_event_from_name(v->as_string(), e);
    return std::make_unique<RecordingFeature>(d.find("name") != nullptr ? d.find("name")->as_string() : "custom", e, 0, &sink);
});
}  // namespace

// Saved settings carried cascade_lambda and cascade_split until the shadow levels replaced them: such a file names both and still loads the rest.
JAGE_TEST(rendersettings, a_file_with_the_former_split_keys_gets_an_issue_for_each_and_keeps_its_other_keys) {
    jage::core::json::Value v;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({ "cascade_lambda": 0.8, "cascade_split": [0.1, 0.3, 0], "shadow_levels": 3, "shadow_distance": 70, "shadow_filter": 2 })", v, perr));
    rn::RenderSettings s;
    std::vector<std::string> issues;
    rn::render_settings_from_json(v, s, issues);
    for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(issues.size() == 2);
    JAGE_CHECK(issues.size() == 2 && issues[0] == "renderer: cascade_lambda is gone: the shadow levels' radii follow the camera, not split fractions (manual 15, \"Shadow levels\")");
    JAGE_CHECK(issues.size() == 2 && issues[1].rfind("renderer: cascade_split is gone:", 0) == 0);
    JAGE_CHECK(s.shadow_levels == 3 && s.shadow_distance == 70 && s.shadow_filter == 2);
    // the settings written today hold neither key
    const jage::core::json::Value out = rn::render_settings_to_json(s);
    JAGE_CHECK(out.find("cascade_lambda") == nullptr && out.find("cascade_split") == nullptr && out.find("shadow_levels") != nullptr);
}

// The sun's shadow settings carried URP's names (cascades, cascade_border, pcf, first_cascade_doubled, sun_shadows "cascades"): each gets an issue, a renamed one keeps its value.
JAGE_TEST(rendersettings, a_file_with_the_former_urp_shadow_names_gets_an_issue_for_each_and_keeps_the_renamed_values) {
    jage::core::json::Value v;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({ "cascades": 3, "cascade_border": 0.2, "pcf": 1, "first_cascade_doubled": false, "sun_shadows": "cascades", "shadow_atlas": 2048 })", v, perr));
    rn::RenderSettings s;
    s.sun_shadows = rn::SunShadows::Floor;
    std::vector<std::string> issues;
    rn::render_settings_from_json(v, s, issues);
    for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(issues.size() == 5);
    const auto has = [&](std::string_view text) { return std::any_of(issues.begin(), issues.end(), [&](const std::string& i) { return i.rfind(text, 0) == 0; }); };
    JAGE_CHECK(has("renderer: cascades is now shadow_levels and was read as it") && has("renderer: cascade_border is now shadow_fade") && has("renderer: pcf is now shadow_filter"));
    JAGE_CHECK(has("renderer: first_cascade_doubled is gone: every level asks for shadow_level_resolution") && has("renderer: sun_shadows \"cascades\" is now \"levels\""));
    JAGE_CHECK(s.shadow_levels == 3 && near(s.shadow_fade, 0.2f) && s.shadow_filter == 1 && s.sun_shadows == rn::SunShadows::Levels && s.shadow_atlas == 2048 && s.shadow_level_resolution == 2048);
    // the settings written today carry the engine's names only, and read back without an issue
    const jage::core::json::Value out = rn::render_settings_to_json(s);
    for (const char* gone : {"cascades", "cascade_border", "pcf", "first_cascade_doubled"}) JAGE_CHECK(out.find(gone) == nullptr);
    JAGE_CHECK(out.find("shadow_levels") != nullptr && out.find("shadow_fade") != nullptr && out.find("shadow_filter") != nullptr && out.find("shadow_level_resolution") != nullptr);
    JAGE_CHECK(out.find("sun_shadows")->as_string() == "levels");
    rn::RenderSettings back;
    issues.clear();
    rn::render_settings_from_json(out, back, issues);
    JAGE_CHECK(issues.empty() && back.shadow_levels == 3 && back.shadow_filter == 1);
    // a level resolution that is no power of two from 128 to 8192 is refused by name
    for (const char* bad : {R"({ "shadow_level_resolution": 1000 })", R"({ "shadow_level_resolution": 64 })", R"({ "shadow_level_resolution": "high" })"}) {
        JAGE_CHECK(jage::core::json::parse(bad, v, perr));
        issues.clear();
        rn::RenderSettings r;
        rn::render_settings_from_json(v, r, issues);
        JAGE_CHECK(issues.size() == 1 && issues[0] == "renderer: shadow_level_resolution takes a power of two from 128 to 8192" && r.shadow_level_resolution == 2048);
    }
}

// The receiver's bias is automatic: a file that still sets depth_bias, normal_bias or point_normal_bias gets an issue for each and keeps its other keys.
JAGE_TEST(rendersettings, a_file_with_the_former_bias_keys_gets_an_issue_for_each_and_keeps_its_other_keys) {
    jage::core::json::Value v;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({ "depth_bias": 2, "normal_bias": 0.5, "point_normal_bias": 1, "shadow_filter": 1, "shadow_atlas": 2048 })", v, perr));
    rn::RenderSettings s;
    std::vector<std::string> issues;
    rn::render_settings_from_json(v, s, issues);
    for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(issues.size() == 3);
    for (const std::string& i : issues) JAGE_CHECK(i.find(" is gone: the receiver's bias is one texel of its shadow view (manual 15, \"Receiver bias\")") != std::string::npos);
    JAGE_CHECK(s.shadow_filter == 1 && s.shadow_atlas == 2048);
    const jage::core::json::Value out = rn::render_settings_to_json(s);
    JAGE_CHECK(out.find("depth_bias") == nullptr && out.find("normal_bias") == nullptr && out.find("point_normal_bias") == nullptr);
}

JAGE_TEST(rendersettings, the_shader_clock_steps_by_the_frame_after_thirty_days) {
    // 30 days at 60 Hz: a float clock steps by 0.25 s there, the frame's 16.67 ms must reach unity_DeltaTime and _SinTime
    const double day30 = 30.0 * 86400.0, step = 1.0 / 60.0;
    rn::ShaderClock clock;
    const rn::ShaderTime a = clock.advance(day30), b = clock.advance(day30 + step), held = clock.advance(day30 + step);
    JAGE_CHECK(a.delta_time[0] == 0.0f);
    JAGE_CHECK(std::fabs(b.delta_time[0] - static_cast<float>(step)) < 1e-8f && std::fabs(b.delta_time[1] - 60.0f) < 1e-4f);
    JAGE_CHECK(held.delta_time[0] == b.delta_time[0]);  // a frame at the same time keeps the last step
    const double expect = std::sin((day30 + step) / 8) - std::sin(day30 / 8);
    JAGE_CHECK(std::fabs(static_cast<double>(b.sin_time[0] - a.sin_time[0]) - expect) < 1e-6);
    JAGE_CHECK(b.sin_time[3] != a.sin_time[3] && b.cos_time[3] != a.cos_time[3]);
    // the post passes' seed keeps a millisecond's resolution and moves every frame
    const float p0 = rn::post_time_of(day30), p1 = rn::post_time_of(day30 + step);
    JAGE_CHECK(p0 >= 0 && p0 < 64 && p1 != p0 && std::fabs(std::fabs(p1 - p0) - static_cast<float>(step)) < 1e-5f);
}

// Bug: _Time was a float of the seconds, 0.25 s steps after 30 days; it wraps at the project's period, which 30 days are whole periods of.
JAGE_TEST(rendersettings, the_shader_time_thirty_days_on_is_the_shader_time_of_the_first_hour) {
    const double t = 1000.3, month = 30.0 * 86400.0;
    const rn::ShaderTime a = rn::shader_time(t, 0), b = rn::shader_time(t + month, 0);
    std::printf("    _Time.y at %.1f s: %.6f, 30 days on: %.6f\n", t, static_cast<double>(a.time[1]), static_cast<double>(b.time[1]));
    JAGE_CHECK(std::memcmp(a.time, b.time, sizeof a.time) == 0);
    JAGE_CHECK(std::fabs(static_cast<double>(a.time[1]) - t) < 1e-4);
}

// Bug: a rate times float seconds lost the seconds' fraction after days; the split clock keeps a rate's cycles to a float of the fraction.
JAGE_TEST(rendersettings, the_shader_clock_keeps_a_rates_cycles_exact_thirty_days_on) {
    const double t = 1000.3 + 30.0 * 86400.0;
    float clock[4];
    rn::shader_clock_split(t, clock);
    double worst = 0, worst_float = 0;
    for (const float rate : {0.21f, -0.13f, 0.37f, 1.7f, 0.5f, 3.1f, -0.0021f}) {
        const double exact = static_cast<double>(rate) * t, whole = std::floor(exact);
        const rn::ClockCycles c = rn::clock_cycles(clock, rate);
        const auto expect = static_cast<std::uint32_t>(static_cast<std::int64_t>(whole));
        const double err = std::fabs(static_cast<double>(static_cast<std::int32_t>(c.whole - expect)) + static_cast<double>(c.fraction) - (exact - whole));
        const float product = static_cast<float>(t) * rate;
        const double float_err = std::fabs(static_cast<double>(product - std::floor(product)) - (exact - whole));
        worst = std::max(worst, err);
        worst_float = std::max(worst_float, std::min(float_err, 1.0 - float_err));
        JAGE_CHECK(c.fraction >= 0.0f && c.fraction < 1.0f);
    }
    // the cloud drift's mechanism: an integral in double handed modulo its period, a jump of the clock placed as a constant rate would be
    rn::PhaseClock drift;
    (void)drift.advance(t - 1.0 / 64.0, 0.7, 40.0);
    const float step = drift.advance(t, 0.7, 40.0);
    const double drift_exact = 0.7 * t - 40.0 * std::floor(0.7 * t / 40.0);
    rn::PhaseClock jumped;
    const float placed = jumped.advance(t, 0.7, 40.0);
    std::printf("    cycles off at 30 days: float seconds %.4f, split clock %.2e; drift %.6f of %.6f\n", worst_float, worst, static_cast<double>(step), drift_exact);
    JAGE_CHECK(worst < 2e-4);
    JAGE_CHECK(std::fabs(static_cast<double>(step) - drift_exact) < 1e-5 && std::fabs(static_cast<double>(placed) - drift_exact) < 1e-5);
    JAGE_CHECK(std::fabs(drift.step - 0.7 / 64.0) < 1e-12 && jumped.step == 0.0);
    // a changed rate goes on from where the drift is; a clock corrected back by a millisecond steps back, it does not teleport
    rn::PhaseClock wind;
    (void)wind.advance(t, 2.0, 4294967296.0);
    (void)wind.advance(t + 0.5, -3.0, 4294967296.0);
    (void)wind.advance(t + 0.499, -3.0, 4294967296.0);
    const double wind_exact = 2.0 * t - 1.5 + 0.003;
    const rn::ClockCycles cells = wind.cells(0.25);
    const double cells_exact = wind_exact / 0.25;
    std::printf("    drift after a rate change and a step back: %.6f of %.6f; cells %u + %.4f of %.4f\n", wind.value, wind_exact, cells.whole, static_cast<double>(cells.fraction), cells_exact);
    JAGE_CHECK(std::fabs(wind.value - wind_exact) < 1e-6 && std::fabs(wind.step - 0.003) < 1e-9);
    JAGE_CHECK(std::fabs(static_cast<double>(cells.whole) + static_cast<double>(cells.fraction) - cells_exact) < 1e-4);
    float bad[4] = {300.0f, 0, 0, 1};
    JAGE_CHECK(rn::clock_cycles(clock, 3.0e7f).whole == 0 && rn::clock_cycles(bad, 1.0f).whole == 0 && rn::clock_cycles(clock, std::numeric_limits<float>::quiet_NaN()).fraction == 0.0f);
    JAGE_CHECK(rn::wrap_phase(-0.25, 1.0) == 0.75f && rn::wrap_phase(std::numeric_limits<double>::quiet_NaN(), 1.0) == 0.0f);
}

JAGE_TEST(rendersettings, the_shader_clock_restarts_when_its_time_goes_back) {
    // a world switch restarts the frame clock: the old world's hour came back as unity_DeltaTime -3600
    rn::ShaderClock clock;
    (void)clock.advance(3600.0);
    const rn::ShaderTime fresh = clock.advance(1.0 / 60.0), next = clock.advance(2.0 / 60.0);
    std::printf("shader clock after a world switch: delta %.6f s, then %.6f s\n", static_cast<double>(fresh.delta_time[0]), static_cast<double>(next.delta_time[0]));
    JAGE_CHECK(fresh.delta_time[0] == 0.0f && fresh.delta_time[1] == 0.0f && std::fabs(next.delta_time[0] - 1.0f / 60.0f) < 1e-7f);
    // seconds below zero keep the grain moving within the period instead of freezing it at 0
    const float a = rn::post_time_of(-1.0), b = rn::post_time_of(-1.0 + 1.0 / 60.0);
    std::printf("post time at -1 s: %.6f, a frame later %.6f\n", static_cast<double>(a), static_cast<double>(b));
    JAGE_CHECK(a == 63.0f && std::fabs(b - a - 1.0f / 60.0f) < 1e-5f && rn::post_time_of(std::numeric_limits<double>::quiet_NaN()) == 0.0f);
}

// A mobile family's build draws with the low keys its project leaves unset; a key the project or its profile sets wins.
// The scaled size rounds each side half away from zero, at least 1 pixel: the low tier's 0.75, the 0.667 of manual 15 and the floor 0.5.
JAGE_TEST(rendersettings, the_render_scale_size_rounds_each_side_half_away_from_zero) {
    struct Case { float scale; std::uint32_t w, h, sw, sh; };
    const Case cases[] = {
        {0.75f, 1920, 1080, 1440, 810}, {0.75f, 1280, 800, 960, 600}, {0.75f, 1366, 768, 1025, 576}, {0.75f, 1081, 2407, 811, 1805},
        {0.75f, 45, 3, 34, 2}, {0.75f, 1, 1, 1, 1}, {0.667f, 1920, 1080, 1281, 720}, {0.667f, 1280, 800, 854, 534},
        {0.667f, 1081, 2407, 721, 1605}, {0.5f, 1081, 2407, 541, 1204}, {0.5f, 45, 3, 23, 2}, {0.5f, 1, 1, 1, 1},
        {1.0f, 1081, 2407, 1081, 2407}, {0.25f, 1366, 768, 683, 384}, {std::numeric_limits<float>::quiet_NaN(), 1920, 1080, 1, 1}};
    for (const Case& c : cases) {
        rn::RenderSettings s;
        s.render_scale = c.scale;
        const std::array<std::uint32_t, 2> got = rn::render_scale_size(s, c.w, c.h);
        if (got[0] != c.sw || got[1] != c.sh) std::printf("    scale %g %ux%u: %ux%u, want %ux%u\n", static_cast<double>(c.scale), c.w, c.h, got[0], got[1], c.sw, c.sh);
        JAGE_CHECK(got[0] == c.sw && got[1] == c.sh);
    }
}

JAGE_TEST(rendersettings, a_mobile_build_takes_the_low_keys_the_project_leaves_unset) {
    jage::core::json::Value project, profile;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({ "renderer": { "shadow_filter": 3 } })", project, perr));
    JAGE_CHECK(jage::core::json::parse(R"({ "renderer": { "max_lights_per_cluster": 16 } })", profile, perr));
    const std::size_t low = rn::renderer_profile_defaults("low").as_object().size();
    const jage::core::json::Value none(jage::core::json::Object{});
    JAGE_CHECK(rn::tier_defaults_applied(none, nullptr, "low").size() == low && low > 10);
    JAGE_CHECK(rn::tier_defaults_applied(project, &profile, "low").size() == low - 2 && rn::tier_defaults_applied(none, nullptr, "high").size() == rn::renderer_profile_defaults("high").as_object().size());
    rn::RenderSettings m, d;
    std::vector<std::string> issues;
    rn::render_settings_from_json(rn::project_renderer_json(project, &profile, "desktop", "mobile"), m, issues);
    rn::render_settings_from_json(rn::project_renderer_json(project, &profile, "desktop", "desktop"), d, issues);
    JAGE_CHECK(issues.empty() && m.shadow_filter == 3 && m.max_lights_per_cluster == 16 && m.shadow_atlas == 2048 && m.sh_evaluation == rn::ShEvaluation::PerVertex);
    JAGE_CHECK(d.shadow_filter == 3 && d.max_lights_per_cluster == 16 && d.sh_evaluation != rn::ShEvaluation::PerVertex);
}

// Bug: a known key with a value of another type, a name it does not have or a number beyond a float was taken (or reported as an unknown key);
// each is refused by its key, and the forward switches go to the JSON and back.
JAGE_TEST(rendersettings, a_value_a_key_does_not_take_is_refused_by_the_key) {
    const std::pair<const char*, const char*> refused[] = {
        {R"({ "post": 1 })", "renderer: post takes true or false"},
        {R"({ "fxaa": "on" })", "renderer: fxaa takes true or false"},
        {R"({ "grading": "sdr" })", "renderer: grading takes hdr or ldr"},
        {R"({ "forward_targets": "none" })", "renderer: forward_targets takes auto, depth or motion"},
        {R"({ "forward_split": "never" })", "renderer: forward_split takes auto or always"},
        {R"({ "linear_depth_resolve": "average" })", "renderer: linear_depth_resolve takes nearest, farthest or sample0"},
        {R"({ "terrain_sample": "half" })", "renderer: terrain_sample takes off, colour or full"},
        {R"({ "lod_bias": 1e300 })", "renderer: lod_bias takes a number within a float's range"},
        {R"({ "msaa": "four" })", "renderer: msaa takes a number"},
    };
    for (const auto& [text, issue] : refused) {
        jage::core::json::Value v;
        jage::core::json::ParseError perr;
        JAGE_CHECK(jage::core::json::parse(text, v, perr));
        rn::RenderSettings s;
        const rn::RenderSettings before = s;
        std::vector<std::string> issues;
        rn::render_settings_from_json(v, s, issues);
        JAGE_CHECK(issues.size() == 1 && issues[0] == issue && s.post == before.post && s.aa_method == before.aa_method && s.grading_hdr == before.grading_hdr && s.lod_bias == before.lod_bias);
        if (issues.size() != 1 || issues[0] != issue) std::printf("    %s: %s\n", text, issues.empty() ? "taken" : issues[0].c_str());
    }
    for (const rn::ForwardTargets t : {rn::ForwardTargets::Auto, rn::ForwardTargets::Depth, rn::ForwardTargets::Motion})
        for (const rn::ForwardSplit split : {rn::ForwardSplit::Auto, rn::ForwardSplit::Always}) {
            rn::RenderSettings s, back;
            s.forward_targets = t;
            s.forward_split = split;
            std::vector<std::string> issues;
            rn::render_settings_from_json(rn::render_settings_to_json(s), back, issues);
            JAGE_CHECK(issues.empty() && back.forward_targets == t && back.forward_split == split);
        }
    for (const rn::LinearDepthResolve mode : {rn::LinearDepthResolve::Nearest, rn::LinearDepthResolve::Farthest, rn::LinearDepthResolve::Sample0}) {
        rn::RenderSettings s, back;
        s.linear_depth_resolve = mode;
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::render_settings_to_json(s), back, issues);
        JAGE_CHECK(issues.empty() && back.linear_depth_resolve == mode);
    }
    for (const rn::TerrainSample mode : {rn::TerrainSample::Off, rn::TerrainSample::Colour, rn::TerrainSample::Full}) {
        rn::RenderSettings s, back;
        s.terrain_sample = mode;
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::render_settings_to_json(s), back, issues);
        JAGE_CHECK(issues.empty() && back.terrain_sample == mode);
    }
    {
        rn::RenderSettings low;
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::renderer_profile_defaults("low"), low, issues);
        JAGE_CHECK(issues.empty() && low.terrain_sample == rn::TerrainSample::Colour);
    }
}

// Bug: a FullScreenPass shader of the project's renderer settings that climbed out of the project became the main source of a renderer compile.
JAGE_TEST(rendersettings, a_full_screen_pass_shader_outside_the_project_is_refused) {
    const jage::test::TempDir dir("renderer-feature-roots", true);
    const std::string proj = p::join(dir.path(), "proj");
    JAGE_CHECK(p::create_directories(p::join(proj, "shaders")) && p::create_directories(p::join(dir.path(), "outside")));
    JAGE_CHECK(p::write_text(p::join(dir.path(), "outside/secret.slang"), "x=$(y)\nmachine example.org login SECRET_LINE_FEATURE password hunter2\n"));
    JAGE_CHECK(p::write_text(p::join(proj, "shaders/pass.slang"), "x\n"));
    auto feature = [&](const std::string& shader, std::string& error, bool bare = false) {
        jage::core::json::Value d;
        jage::core::json::ParseError perr;
        JAGE_CHECK(jage::core::json::parse("{\"type\": \"FullScreenPass\", \"name\": \"probe\", \"shader\": \"" + shader + "\", \"entry\": \"$\"}", d, perr));
        error.clear();
        return rn::make_feature(d, bare ? std::string_view() : std::string_view(proj), error);
    };
    std::string error;
    for (const std::string& shader : {std::string("../outside/secret.slang"), std::string("../outside/missing.slang"), std::string("shaders/../../outside/secret.slang")}) {
        const bool made = feature(shader, error) != nullptr;
        const std::string expected = "FullScreenPass shader \"" + shader + "\" is outside the project";
        if (made || error != expected) std::printf("    %s: made %d, %s\n", shader.c_str(), made ? 1 : 0, error.c_str());
        JAGE_CHECK(!made && error == expected);
    }
    JAGE_CHECK(feature("shaders/pass.slang", error) != nullptr && error.empty());
    // a renderer file named by its bare name (jage render --renderer renderer.json): the working folder is the base
    const bool beside = feature("shaders/pass.slang", error, true) != nullptr;
    if (!beside) std::printf("    empty folder: %s\n", error.c_str());
    JAGE_CHECK(beside && error.empty());
    JAGE_CHECK(feature("../outside/secret.slang", error, true) == nullptr && error == "FullScreenPass shader \"../outside/secret.slang\" is outside the project");
}

JAGE_TEST(rendersettings, project_renderer_json_profiles_and_feature_registry) {
    const char* text = R"({
      "renderer": { "msaa": 2, "grading": "hdr", "lut_size": 33, "fxaa": true, "shadow_atlas": 2048, "bogus": 1,
        "features": [ { "type": "TestCustom", "name": "outline", "event": "AfterRenderingOpaques" },
                      { "type": "FullScreenPass", "name": "tint", "shader": "shaders/invert.slang", "entry": "fsInvert", "event": "AfterRenderingPostProcessing", "params": [1, 0, 0, 0], "active": false },
                      { "type": "NoSuchFeature" } ] } })";
    jage::core::json::Value project;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(text, project, perr));
    jage::core::json::Value profile;
    JAGE_CHECK(jage::core::json::parse(R"({ "renderer": { "msaa": 1, "fxaa": false } })", profile, perr));
    const jage::core::json::Value base = rn::project_renderer_json(project, nullptr);
    const jage::core::json::Value deck = rn::project_renderer_json(project, &profile);
    rn::RenderSettings s;
    std::vector<std::string> issues;
    rn::render_settings_from_json(base, s, issues);
    JAGE_CHECK(s.msaa == 2 && s.grading_hdr && s.lut_size == 33 && s.aa_method == rn::AaMethod::Fxaa && s.shadow_atlas == 2048);
    JAGE_CHECK(issues.size() == 1 && issues[0] == "renderer: unknown key bogus");
    rn::RenderSettings sd;
    issues.clear();
    rn::render_settings_from_json(deck, sd, issues);
    JAGE_CHECK(sd.msaa == 1 && sd.aa_method == rn::AaMethod::None && sd.grading_hdr && sd.shadow_atlas == 2048);  // profile keys over the base
    // the round trip of the settings object
    rn::RenderSettings back;
    issues.clear();
    rn::render_settings_from_json(rn::render_settings_to_json(s), back, issues);
    JAGE_CHECK(issues.empty() && back.msaa == 2 && back.grading_hdr && back.lut_size == 33 && back.shadow_atlas == 2048);
    // the lighting forms: URP's names, the cap clamped to the cluster stride, the low profile's keys
    jage::core::json::Value forms;
    JAGE_CHECK(jage::core::json::parse(R"({ "sh_evaluation": "mixed", "additional_lights": "disabled", "max_lights_per_cluster": 99 })", forms, perr));
    rn::RenderSettings f;
    issues.clear();
    rn::render_settings_from_json(forms, f, issues);
    JAGE_CHECK(issues.empty() && f.sh_evaluation == rn::ShEvaluation::Mixed && f.additional_lights == rn::AdditionalLights::Disabled && f.max_lights_per_cluster == 64);
    rn::RenderSettings f2;
    rn::render_settings_from_json(rn::render_settings_to_json(f), f2, issues);
    JAGE_CHECK(issues.empty() && f2.sh_evaluation == rn::ShEvaluation::Mixed && f2.additional_lights == rn::AdditionalLights::Disabled && f2.max_lights_per_cluster == 64);
    JAGE_CHECK(jage::core::json::parse(R"({ "sh_evaluation": "sometimes" })", forms, perr));
    rn::render_settings_from_json(forms, f, issues);
    JAGE_CHECK(issues.size() == 1 && f.sh_evaluation == rn::ShEvaluation::Mixed);  // an unknown value is reported and changes nothing
    issues.clear();
    rn::RenderSettings sw;
    rn::render_settings_from_json(rn::renderer_profile_defaults("low"), sw, issues);
    JAGE_CHECK(issues.empty() && sw.sh_evaluation == rn::ShEvaluation::PerVertex && sw.additional_lights == rn::AdditionalLights::PerPixel && sw.max_lights_per_cluster == 8);
    // the water and weather tier (manual 37, "Quality tiers and the sampled sea"): the key, the profiles' defaults, the order of component, settings, platform
    using WT = rn::WaterWeatherTier;
    JAGE_CHECK(jage::core::json::parse(R"({ "water_weather_tier": "medium" })", forms, perr));
    rn::RenderSettings tier, tier_back;
    rn::render_settings_from_json(forms, tier, issues);
    rn::render_settings_from_json(rn::render_settings_to_json(tier), tier_back, issues);
    JAGE_CHECK(issues.empty() && tier.water_weather_tier == WT::Medium && tier_back.water_weather_tier == WT::Medium);
    JAGE_CHECK(jage::core::json::parse(R"({ "water_weather_tier": "ultra" })", forms, perr));
    rn::render_settings_from_json(forms, tier, issues);
    JAGE_CHECK(issues.size() == 1 && tier.water_weather_tier == WT::Medium);
    issues.clear();
    // the clouds at full resolution (manual 38, "Quality tiers"): off by default, the key and its round trip
    JAGE_CHECK(jage::core::json::parse(R"({ "clouds_full_resolution": true })", forms, perr));
    rn::RenderSettings full, full_back;
    rn::render_settings_from_json(forms, full, issues);
    rn::render_settings_from_json(rn::render_settings_to_json(full), full_back, issues);
    JAGE_CHECK(issues.empty() && !rn::RenderSettings{}.clouds_full_resolution && full.clouds_full_resolution && full_back.clouds_full_resolution);
    // the light shafts (manual 38, "Light shafts"): on by default, the key and its round trip
    JAGE_CHECK(jage::core::json::parse(R"({ "light_shafts": false })", forms, perr));
    rn::RenderSettings plain, plain_back;
    rn::render_settings_from_json(forms, plain, issues);
    rn::render_settings_from_json(rn::render_settings_to_json(plain), plain_back, issues);
    JAGE_CHECK(issues.empty() && rn::RenderSettings{}.light_shafts && !plain.light_shafts && !plain_back.light_shafts);
    // the lamps in the fog (manual 15, "Lights in the fog"): auto by default, the key and its round trip, no other name
    for (const rn::FogLightsMode mode : {rn::FogLightsMode::Off, rn::FogLightsMode::On, rn::FogLightsMode::Auto}) {
        JAGE_CHECK(jage::core::json::parse(R"({ "fog_lights": ")" + std::string(rn::fog_lights_mode_name(mode)) + "\" }", forms, perr));
        rn::RenderSettings lamps, lamps_back;
        lamps.fog_lights = lamps_back.fog_lights = mode == rn::FogLightsMode::On ? rn::FogLightsMode::Off : rn::FogLightsMode::On;
        rn::render_settings_from_json(forms, lamps, issues);
        rn::render_settings_from_json(rn::render_settings_to_json(lamps), lamps_back, issues);
        JAGE_CHECK(issues.empty() && rn::RenderSettings{}.fog_lights == rn::FogLightsMode::Auto && lamps.fog_lights == mode && lamps_back.fog_lights == mode);
    }
    std::vector<std::string> refused;
    rn::RenderSettings switched;
    JAGE_CHECK(jage::core::json::parse(R"({ "fog_lights": true })", forms, perr));
    rn::render_settings_from_json(forms, switched, refused);
    JAGE_CHECK(refused.size() == 1 && switched.fog_lights == rn::FogLightsMode::Auto);
    // the clouds' detail, near span, alto shell, cirrus volume and far deck (manual 38, "Switches"): on by default, the keys round trip
    JAGE_CHECK(jage::core::json::parse(R"({ "cloud_detail": false, "cloud_near": false, "cloud_alto": false, "cloud_cirrus": false, "cloud_far_deck": false, "cloud_shadows": false })", forms, perr));
    rn::RenderSettings parts, parts_back;
    const rn::RenderSettings parts_default;
    rn::render_settings_from_json(forms, parts, issues);
    rn::render_settings_from_json(rn::render_settings_to_json(parts), parts_back, issues);
    JAGE_CHECK(issues.empty() && !parts.cloud_detail && !parts.cloud_near && !parts.cloud_alto && !parts.cloud_cirrus && !parts.cloud_far_deck && !parts.cloud_shadows);
    JAGE_CHECK(!parts_back.cloud_detail && !parts_back.cloud_near && !parts_back.cloud_alto && !parts_back.cloud_cirrus && !parts_back.cloud_far_deck && !parts_back.cloud_shadows);
    JAGE_CHECK(parts_default.cloud_detail && parts_default.cloud_near && parts_default.cloud_alto && parts_default.cloud_cirrus && parts_default.cloud_far_deck && parts_default.cloud_shadows);
    for (const char* p : {"low", "deck", "desktop"}) {
        rn::RenderSettings d;
        rn::render_settings_from_json(rn::renderer_profile_defaults(p), d, issues);
        JAGE_CHECK(issues.empty() && d.water_weather_tier == (std::string_view(p) == "desktop" ? WT::Auto : WT::Low));
    }
    rn::RenderSettings unset, low_forms;
    low_forms.low_forms = true;
    JAGE_CHECK(rn::resolve_water_weather_tier(WT::Auto, unset) == WT::High && rn::resolve_water_weather_tier(WT::Auto, low_forms) == WT::Low);
    JAGE_CHECK(rn::resolve_water_weather_tier(WT::Auto, tier) == WT::Medium && rn::resolve_water_weather_tier(WT::High, tier) == WT::High);
    // the water surface's detail (manual 37, "Surface detail"): the key, its default per tier, the key over the tier
    using WD = rn::WaterSurfaceDetail;
    JAGE_CHECK(jage::core::json::parse(R"({ "water_weather_tier": "medium", "water_surface_detail": "low" })", forms, perr));
    rn::RenderSettings tablet, tablet_back;
    rn::render_settings_from_json(forms, tablet, issues);
    rn::render_settings_from_json(rn::render_settings_to_json(tablet), tablet_back, issues);
    JAGE_CHECK(issues.empty() && tablet.water_surface_detail == WD::Low && tablet_back.water_surface_detail == WD::Low && tablet_back.water_weather_tier == WT::Medium);
    JAGE_CHECK(jage::core::json::parse(R"({ "water_surface_detail": "medium" })", forms, perr));
    rn::render_settings_from_json(forms, tablet, issues);
    JAGE_CHECK(issues.size() == 1 && tablet.water_surface_detail == WD::Low);
    issues.clear();
    JAGE_CHECK(unset.water_surface_detail == WD::Auto && rn::resolve_water_surface_detail(WT::Low, unset) == WD::Low && rn::resolve_water_surface_detail(WT::Medium, unset) == WD::Full &&
               rn::resolve_water_surface_detail(WT::High, unset) == WD::Full && rn::resolve_water_surface_detail(WT::Medium, tablet) == WD::Low);
    rn::RenderSettings full_at_low;
    full_at_low.water_surface_detail = WD::Full;
    JAGE_CHECK(rn::resolve_water_surface_detail(WT::Low, full_at_low) == WD::Full);
    const std::vector<std::string> types = rn::feature_types();
    JAGE_CHECK(std::find(types.begin(), types.end(), "FullScreenPass") != types.end() && std::find(types.begin(), types.end(), "TestCustom") != types.end());
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(jage::rhi::DeviceDesc{});
    rn::Renderer renderer(*dev);
    issues.clear();
    rn::RenderSettings applied;
    JAGE_CHECK(!rn::apply_renderer_json(renderer, base, JAGE_RENDERER_FIXTURES, applied, issues));  // the unknown type fails the apply
    JAGE_CHECK(g_custom_made == 1 && renderer.features().size() == 2);
    JAGE_CHECK(renderer.features()[0]->name() == "outline" && renderer.features()[1]->name() == "tint" && !renderer.features()[1]->active);
    bool reported = false;
    for (const std::string& i : issues) if (i == "renderer feature: unknown renderer feature type NoSuchFeature") reported = true;
    JAGE_CHECK(reported);
    // applying again replaces the features
    JAGE_CHECK(!rn::apply_renderer_json(renderer, base, JAGE_RENDERER_FIXTURES, applied, issues) && renderer.features().size() == 2);
    // a type registered without a factory is an error return, not std::bad_function_call
    rn::register_feature_type("NoFactory", {});
    std::string error;
    JAGE_CHECK(rn::make_feature(jage::core::json::Value(jage::core::json::Object{{"type", jage::core::json::Value("NoFactory")}}), JAGE_RENDERER_FIXTURES, error) == nullptr && error == "renderer feature type NoFactory was registered without a factory");
}

JAGE_TEST(rendersettings, shader_request_adds_source_folder_only_below_project_or_editor_shaders) {
    const jage::test::TempDir tmp("renderer-shader-request-roots", false);
    const std::string& base = tmp.path();
    const std::string proj = p::join(base, "proj"), outside = p::join(base, "outside");
    JAGE_CHECK(p::create_directories(p::join(proj, "shaders")) && p::create_directories(outside));
    std::vector<std::uint8_t> invert_bytes;
    JAGE_CHECK(p::read_file(fixture("shaders/invert.slang"), invert_bytes));
    const std::string proj_shader = p::join(proj, "shaders/invert.slang");
    const std::string out_shader = p::join(outside, "secret.slang");
    JAGE_CHECK(p::write_file(proj_shader, invert_bytes) && p::write_file(out_shader, invert_bytes));
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(jage::rhi::DeviceDesc{});
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "renderer shader request roots")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    const jage::shaders::ProjectRootScope project_scope(proj);
    error.clear();
    rn::Renderer::PostProgram* bad = renderer.fullscreen_program(out_shader, "fsInvert", jage::rhi::Format::RGBA8Unorm, 1, rn::Renderer::Blend::None, error);
    if (bad != nullptr || error.find("is outside the shader roots") == std::string::npos)
        std::printf("    outside fullscreen_program: ok=%d err=%s\n", bad != nullptr ? 1 : 0, error.c_str());
    JAGE_CHECK(bad == nullptr && error.find("is outside the shader roots") != std::string::npos);
    error.clear();
    rn::Renderer::PostProgram* good = renderer.fullscreen_program(proj_shader, "fsInvert", jage::rhi::Format::RGBA8Unorm, 1, rn::Renderer::Blend::None, error);
    if (good == nullptr) std::printf("    project fullscreen_program failed: %s\n", error.c_str());
    JAGE_CHECK(good != nullptr);
    jage::shaders::set_project_root("");
    rn::Renderer renderer_unset(*dev);
    JAGE_CHECK(renderer_unset.init(error));
    error.clear();
    rn::Renderer::PostProgram* unset = renderer_unset.fullscreen_program(proj_shader, "fsInvert", jage::rhi::Format::RGBA8Unorm, 1, rn::Renderer::Blend::None, error);
    if (unset != nullptr || error.find("is outside the shader roots") == std::string::npos)
        std::printf("    unset fullscreen_program: ok=%d err=%s\n", unset != nullptr ? 1 : 0, error.c_str());
    JAGE_CHECK(unset == nullptr && error.find("is outside the shader roots") != std::string::npos);
    const std::string editor_shader = p::join(JAGE_SOURCE_ROOT, "engine/editor/shaders/viewport.slang");
    JAGE_CHECK(p::exists(editor_shader));
    if (p::exists(editor_shader)) {
        error.clear();
        rn::Renderer::PostProgram* ed = renderer.fullscreen_program(editor_shader, "fsDisplay", jage::rhi::Format::RGBA8Unorm, 1, rn::Renderer::Blend::None, error);
        if (ed == nullptr) std::printf("    editor viewport fullscreen_program failed: %s\n", error.c_str());
        JAGE_CHECK(ed != nullptr);
    }
    (void)p::remove_directory(base);
}

JAGE_TEST(cli, render_and_project_renderer_features) {
    jage::rhi::Backend backend = jage::rhi::Backend::Null;
    if (const std::unique_ptr<jage::rhi::Device> probe = jage::test::try_create_native_device("renderer-tests", true)) backend = probe->capabilities().backend;
    const bool native = backend != jage::rhi::Backend::Null;
    const jage::test::TempDir dir_tmp_3("renderer-cli", false);
    const std::string& dir = dir_tmp_3.path();  // per process: presets and worktrees run this suite at the same time
    JAGE_CHECK(p::create_directories(dir));
    p::ProcessResult res;
    if (!jage::test::require_graphics_device(native, "renderer render steps")) return;
    // the test scene with --profile low: the low profile's shaders and renderer keys, the profile's reference
    const std::string png_low = p::join(dir, "scene-low.png");
    const std::string_view render_low[] = {"render", "test-scene", "--profile", "low", "--out", png_low};
    if (!rn::runs_low_profile(backend)) std::printf("%s", rn::kLowProfileSkipped);
    else {
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, render_low, res));
        std::vector<std::uint8_t> bytes, ref;
        jage::assets::Image img;
        std::string derr;
        JAGE_CHECK(p::read_file(png_low, bytes) && jage::assets::decode_image(bytes, img, derr) && p::read_file(scene_ref("test-scene-low", backend), ref));
        JAGE_CHECK(jage::rhi::compare_reference(img.pixels, ref, 4) == 0);
    }
    // an output that cannot be written is a clean exit 1 with the reason, not an abort at exit
    const std::string unwritable = p::join(dir, "missing-folder/scene.png");
    const std::string_view render_fail[] = {"render", "test-scene", "--out", unwritable, "--size", "32x18"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, render_fail, res, 1) && res.stdout_text.find("cannot write " + unwritable) != std::string::npos && res.stderr_text.find("terminating") == std::string::npos);
    // a project whose renderer section adds a full-screen feature: the frame comes out filled
    const std::string project_dir = p::join(dir, "proj");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(project_dir, "RendererCli", error));
    JAGE_CHECK(p::create_directories(p::join(project_dir, "shaders")));
    std::vector<std::uint8_t> shader;
    JAGE_CHECK(p::read_file(fixture("shaders/invert.slang"), shader) && p::write_file(p::join(project_dir, "shaders/invert.slang"), shader));
    jage::scene::Project project;
    JAGE_CHECK(project.open(project_dir, error));
    jage::core::json::Value renderer_json;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({ "msaa": 1, "features": [ { "type": "FullScreenPass", "name": "fill", "shader": "shaders/invert.slang", "entry": "fsInvert", "event": "AfterRendering", "params": [0, 1, 0, 0, 0, 1, 0, 0] } ] })", renderer_json, perr));
    jage::core::json::Object settings = project.settings().type() == jage::core::json::Type::Object ? project.settings().as_object() : jage::core::json::Object{};
    settings.emplace_back("renderer", renderer_json);
    project.settings() = jage::core::json::Value(std::move(settings));
    JAGE_CHECK(project.save(error));
    const std::string out = p::join(dir, "project.png");
    const std::string_view prender[] = {"render", project_dir, "main", "--out", out, "--size", "64x36"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, prender, res));
    std::vector<std::uint8_t> bytes;
    jage::assets::Image img;
    JAGE_CHECK(p::read_file(out, bytes) && jage::assets::decode_image(bytes, img, error) && img.width == 64 && img.height == 36);
    std::size_t green = 0;
    for (std::size_t i = 0; i + 3 < img.pixels.size(); i += 4) if (img.pixels[i] < 5 && img.pixels[i + 1] > 250 && img.pixels[i + 2] < 5) ++green;
    JAGE_CHECK(green == 64u * 36u);
    // camera facing away (+Z) draws 0 of 1 instances and warns; facing -Z draws 1 and stays silent
    const std::string away_dir = p::join(dir, "away");
    JAGE_CHECK(jage::scene::Project::create(away_dir, "FacingAway", error));
    {
        const std::string_view c1[] = {"edit", "csg.combine.create", "--project", away_dir, "--scene", "main", "name=Box"};
        const std::string_view c2[] = {"edit", "csg.brush.create", "--project", away_dir, "--scene", "main", "shape=Box"};
        const std::string_view c3[] = {"edit", "csg.bake", "--project", away_dir, "--scene", "main"};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, c1, res));
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, c2, res));
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, c3, res));
        const std::string_view c4[] = {"edit", "entity.create", "--project", away_dir, "--scene", "main", "name=Cam"};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, c4, res));
        jage::core::json::Value created;
        JAGE_CHECK(jage::core::json::parse(res.stdout_text, created, perr));
        const jage::core::json::Value* cid = created.find("created");
        JAGE_CHECK(cid != nullptr && cid->type() == jage::core::json::Type::String);
        const std::string id_arg = "id=" + cid->as_string();
        const std::string_view c5[] = {"edit", "component.add", "--project", away_dir, "--scene", "main", id_arg, "type=Transform", "value={\"position\":[0,0,5],\"rotation\":[0,1,0,0],\"scale\":[1,1,1]}"};
        const std::string_view c6[] = {"edit", "component.add", "--project", away_dir, "--scene", "main", id_arg, "type=Camera", "value={\"main\":true,\"clear_flags\":\"SolidColor\",\"clear_color\":[0.012,0.012,0.02,1]}"};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, c5, res));
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, c6, res));
        const std::string away_png = p::join(dir, "away.png");
        const std::string_view r_away[] = {"render", away_dir, "main", "--out", away_png, "--size", "64x36"};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, r_away, res));
        JAGE_CHECK(res.stdout_text.find("1 instances, 0 visible, 0 buckets, 0 draws") != std::string::npos);
        JAGE_CHECK(res.stderr_text.find("frame drew 0 of 1 instances") != std::string::npos);
        const std::string_view c7[] = {"edit", "component.add", "--project", away_dir, "--scene", "main", id_arg, "type=Transform", "value={\"position\":[0,0,5],\"rotation\":[0,0,0,1],\"scale\":[1,1,1]}"};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, c7, res));
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, r_away, res));
        JAGE_CHECK(res.stdout_text.find("1 instances, 1 visible") != std::string::npos);
        JAGE_CHECK(res.stderr_text.find("frame drew 0 of") == std::string::npos);
    }
    (void)p::remove_directory(dir);
}

JAGE_TEST(cli, project_commands_use_the_project_as_shader_root) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-cli-roots", true);
    if (!jage::test::require_graphics_device(dev != nullptr && dev->capabilities().backend != jage::rhi::Backend::Null, "renderer project root cli")) return;
    const jage::test::TempDir dir_tmp("renderer-cli-project-root", false);
    const std::string& dir = dir_tmp.path();
    const std::string project_dir = p::join(dir, "proj");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(project_dir, "RootCli", error));
    JAGE_CHECK(p::create_directories(p::join(project_dir, "shaders/common")) && p::create_directories(p::join(project_dir, "shaders/post")));
    JAGE_CHECK(p::write_text(p::join(project_dir, "shaders/common/tint.slang"), "float4 project_tint() { return float4(0.0, 1.0, 0.0, 1.0); }\n"));
    JAGE_CHECK(p::write_text(p::join(project_dir, "shaders/post/fill.slang"),
                             "#include \"../common/tint.slang\"\n"
                             "struct FsIn { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
                             "[shader(\"fragment\")] float4 fsFill(FsIn i) : SV_Target { return project_tint(); }\n"));
    jage::scene::Project project;
    JAGE_CHECK(project.open(project_dir, error));
    jage::core::json::Value renderer_json;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({ "msaa": 1, "features": [ { "type": "FullScreenPass", "name": "fill", "shader": "shaders/post/fill.slang", "entry": "fsFill", "event": "AfterRendering" } ] })", renderer_json, perr));
    jage::core::json::Object settings = project.settings().type() == jage::core::json::Type::Object ? project.settings().as_object() : jage::core::json::Object{};
    settings.emplace_back("renderer", renderer_json);
    project.settings() = jage::core::json::Value(std::move(settings));
    JAGE_CHECK(project.save(error));
    const std::string out = p::join(dir, "project.png");
    const std::string_view prender[] = {"render", project_dir, "main", "--out", out, "--size", "32x18"};
    p::ProcessResult res;
    const bool ran = jage::test::run_process(JAGE_CLI_BINARY, prender, res);
    if (!ran || res.stdout_text.find("outside the shader roots") != std::string::npos)
        std::printf("    jage render output: exit=%d stdout=%s\n", res.exit_code, res.stdout_text.c_str());
    JAGE_CHECK(ran && res.exit_code == 0 && res.stdout_text.find("outside the shader roots") == std::string::npos && res.stderr_text.find("outside the shader roots") == std::string::npos);
    std::vector<std::uint8_t> bytes;
    jage::assets::Image img;
    JAGE_CHECK(p::read_file(out, bytes) && jage::assets::decode_image(bytes, img, error) && img.width == 32 && img.height == 18);
    std::size_t green = 0;
    for (std::size_t i = 0; i + 3 < img.pixels.size(); i += 4) if (img.pixels[i] < 5 && img.pixels[i + 1] > 250 && img.pixels[i + 2] < 5) ++green;
    if (green != 32u * 18u) std::printf("    sibling-include render green=%zu of %u\n", green, 32u * 18u);
    JAGE_CHECK(green == 32u * 18u);
    const std::string flight = p::join(dir, "flight.json"), after = p::join(dir, "after.png");
    JAGE_CHECK(p::write_text(flight, R"([{"frame":0,"camera":[0,0,0]}])"));
    jage::scene::Document scene;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(project.load_document("main", scene, issues, error));
    auto& camera = scene.create("Camera", {});
    camera.components["Camera"] = jage::core::json::Value(jage::core::json::Object{{"main", jage::core::json::Value(true)}});
    camera.components["Transform"] = jage::core::json::Value(jage::core::json::Object{});
    JAGE_CHECK(project.save_document("main", scene, issues, error));
    const auto* command = jage::core::find_command("occlusion");
    const std::string log = p::join(dir, "flight.txt");
    const std::string_view fly[] = {"check", project_dir, "main", "--path", flight, "--size", "32x18"};
    jage::shaders::set_request_log(log);
    JAGE_CHECK(command && jage::core::run_command(*command, fly) == 0);
    jage::shaders::set_request_log("");
    std::string requests;
    JAGE_CHECK(p::read_text(log, requests) && requests.find("project:shaders/post/fill.slang\tfsFill") != std::string::npos);
    const auto filled = [&](const std::string& path) {
        return p::read_file(path, bytes) && jage::assets::decode_image(bytes, img, error) && img.pixels.size() == 32u * 18u * 4u &&
               img.pixels[0] < 5 && img.pixels[1] > 250 && img.pixels[2] < 5;
    };
    const std::string_view capture[] = {"annotate", "capture", "--project", project_dir, "--scene", "main", "--size", "32x18", "--id", "ann-7c9f2a4b10e3"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, capture, res) && res.exit_code == 0);
    JAGE_CHECK(filled(p::join(project_dir, "annotations/inbox/ann-7c9f2a4b10e3/raw.png")));
    const std::string_view recapture[] = {"annotate", "recapture", "ann-7c9f2a4b10e3", "--project", project_dir, "--out", after};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, recapture, res) && res.exit_code == 0);
    JAGE_CHECK(filled(after));
    const std::string renderer_file = p::join(project_dir, "render.json");
    JAGE_CHECK(p::write_text(renderer_file, jage::core::json::write(renderer_json)));
    const std::string splash_out = p::join(dir, "splash");
    const std::string qmatrix_out = p::join(dir, "qmatrix");
    auto check_cli_no_root_refusal = [&](std::span<const std::string_view> cmd_args) {
        p::ProcessResult r;
        const bool ok = jage::test::run_process(JAGE_CLI_BINARY, cmd_args, r);
        JAGE_CHECK(ok);
        JAGE_CHECK(r.stdout_text.find("outside the shader roots") == std::string::npos);
        JAGE_CHECK(r.stderr_text.find("outside the shader roots") == std::string::npos);
    };
    const std::string_view with_file[] = {"render", "test-scene", "--renderer", renderer_file, "--out", out, "--size", "32x18"};
    check_cli_no_root_refusal(with_file);
    const std::string_view psplash[] = {"splash", "play", project_dir, "--headless", "--size", "64x36", "--load-delay", "0.0", "--out", splash_out};
    check_cli_no_root_refusal(psplash);
    const std::string_view pprobe[] = {"probe", "bake", project_dir, "main"};
    check_cli_no_root_refusal(pprobe);
    const std::string_view phlod[] = {"hlod", "bake", project_dir, "main"};
    check_cli_no_root_refusal(phlod);
    const std::string_view pimp[] = {"impostor", "bake", project_dir, "main"};
    check_cli_no_root_refusal(pimp);
    const std::string_view pqmat[] = {"quality", "matrix", "--project", project_dir, "--scenes", "test-scene", "--profiles", "low", "--tiers", "low", "--keys", "shadows.enabled", "--frames", "0", "--size", "64x36", "--out", qmatrix_out};
    check_cli_no_root_refusal(pqmat);
    const std::string_view change[] = {"quality", "change", "--project", project_dir, "--scenes", "test-scene", "--tiers", "low,high", "--frames", "8", "--size", "64x36"};
    check_cli_no_root_refusal(change);
    (void)p::remove_directory(dir);
}

JAGE_TEST(lodfade, jages_blue_noise_is_deterministic_and_flat) {
    // every level equally often, low-pass flat (energy in the high frequencies)
    const std::vector<std::uint8_t> a = rn::blue_noise(64), b = rn::blue_noise(64);
    JAGE_CHECK(a == b && a.size() == 4096);
    std::vector<int> hist(256, 0);
    for (const std::uint8_t x : a) ++hist[x];
    JAGE_CHECK(*std::min_element(hist.begin(), hist.end()) == 16 && *std::max_element(hist.begin(), hist.end()) == 16);
    double var = 0;
    for (std::uint32_t y = 0; y < 64; y += 4) for (std::uint32_t x = 0; x < 64; x += 4) {
        double m = 0;
        for (std::uint32_t dy = 0; dy < 4; ++dy) for (std::uint32_t dx = 0; dx < 4; ++dx) m += a[(y + dy) * 64 + x + dx];
        m /= 16;
        var += (m - 127.5) * (m - 127.5);
    }
    JAGE_CHECK(std::sqrt(var / 256) < 12.0);  // white noise would sit near 18
}

// The test scene: contacts darken, open ground keeps its value, both forms run, a frame without history repeats exactly.
JAGE_TEST(aogpu, the_test_scene_darkens_at_contacts_in_both_forms_and_keeps_open_ground) {
    std::string error;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    error.clear();
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.msaa = 1;
    std::vector<std::uint8_t> off, on, on2;
    JAGE_CHECK(renderer.render_to_image(world, settings, off, error) && !renderer.stats().depth_normals);
    rn::AmbientOcclusionSettings strong;
    strong.intensity = 2; strong.radius = 0.5f; strong.temporal = false;
    renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(strong));
    JAGE_CHECK(renderer.render_to_image(world, settings, on, error) && renderer.stats().depth_normals && renderer.stats().depth_pyramid);
    JAGE_CHECK(renderer.render_to_image(world, settings, on2, error) && on == on2);
    auto lum = [&](const std::vector<std::uint8_t>& img, std::uint32_t x, std::uint32_t y) { const std::size_t i = (static_cast<std::size_t>(y) * settings.width + x) * 4; return img[i] * 0.2126 + img[i + 1] * 0.7152 + img[i + 2] * 0.0722; };
    auto darkened = [&](const std::vector<std::uint8_t>& img) { std::size_t n = 0, brighter = 0; for (std::uint32_t y = 0; y < settings.height; ++y) for (std::uint32_t x = 0; x < settings.width; ++x) { const double d = lum(off, x, y) - lum(img, x, y); if (d > 3) ++n; if (d < -3) ++brighter; } if (brighter != 0) std::printf("    %zu pixels brighter\n", brighter); return brighter * 500 <= static_cast<std::size_t>(settings.width) * settings.height ? n : 0; };  // a bent normal may turn a pixel to brighter sky
    const std::size_t total = static_cast<std::size_t>(settings.width) * settings.height;
    double open_off = 0, open_on = 0;
    for (std::uint32_t x = 140; x < 180; ++x) { open_off += lum(off, x, 172); open_on += lum(on, x, 172); }
    const std::size_t dark_full = darkened(on);
    std::printf("    full: darkened %zu of %zu, open ground %.2f vs %.2f\n", dark_full, total, open_on / 40, open_off / 40);
    JAGE_CHECK(dark_full > total / 200);
    JAGE_CHECK(std::fabs(open_on - open_off) < open_off * 0.02);
    settings.ambient_occlusion = rn::AmbientOcclusionForm::Half;
    std::vector<std::uint8_t> half;
    JAGE_CHECK(renderer.render_to_image(world, settings, half, error) && renderer.stats().ambient_occlusion == rn::AmbientOcclusionForm::Half);
    const std::size_t dark_half = darkened(half);
    std::printf("    half: darkened %zu of %zu\n", dark_half, total);
    JAGE_CHECK(dark_half > total / 200);
    jage::jobs::stop();
}

JAGE_TEST(lodfade, band_and_animated_cross_fades_dither_complementary_lods) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> base, img, again;
    JAGE_CHECK(renderer.render_to_image(world, settings, base, error) && renderer.stats().lod_fading == 0);
    const std::uint32_t buckets_plain = renderer.stats().buckets;
    auto for_renderers = [&](auto&& fn) { for (const jage::ecs::Entity e : ts.entities) if (rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e)) fn(*mr); world.advance_tick(); };
    // Fade Transition Width 1: the whole band of every LOD but the last fades into the next one
    for_renderers([](rn::MeshRenderer& mr) { mr.lod_fade_width = 1; });
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const std::uint32_t fading = renderer.stats().lod_fading;
    JAGE_CHECK(fading >= 1 && renderer.stats().buckets > buckets_plain && img != base);
    // each fading instance is drawn into both LODs with opposite fade signs, the visible share on the nearer LOD
    std::uint32_t positive = 0, negative = 0;
    std::uint32_t shadow_positive = 0, shadow_negative = 0;
    for (const rn::Bucket& b : renderer.buckets()) for (std::uint32_t k = 0; k < b.instance_count; ++k) { const float f = renderer.drawn_record(b, k).lod_fade; if (f > 0) ++positive; if (f < 0) ++negative; }
    for (const rn::Bucket& b : renderer.shadow_buckets()) for (std::uint32_t k = 0; k < b.instance_count; ++k) { const float f = renderer.drawn_record(b, k).lod_fade; if (f > 0) ++shadow_positive; if (f < 0) ++shadow_negative; }
    JAGE_CHECK(positive >= fading && negative >= fading && shadow_positive > 0 && shadow_negative > 0);  // the shadows draw the same pairs
    JAGE_CHECK(renderer.render_to_image(world, settings, again, error) && again == img);  // the dither is stable over frames
    // Bayer and blue noise dither differently; switching cross-fade off draws the plain picks again
    settings.lod_dither_blue_noise = false;
    JAGE_CHECK(renderer.render_to_image(world, settings, again, error) && again != img && renderer.stats().lod_fading == fading);
    settings.lod_cross_fade = false;
    JAGE_CHECK(renderer.render_to_image(world, settings, again, error) && again == base && renderer.stats().lod_fading == 0);
    settings.lod_cross_fade = true; settings.lod_dither_blue_noise = true;
    // Animate Cross-fading: a LOD change fades over the duration, then settles
    for_renderers([](rn::MeshRenderer& mr) { mr.lod_fade_width = 0; mr.lod_fade_animate = true; });
    settings.time_seconds = 0;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.stats().lod_fading == 0 && img == base);
    const float fine = settings.mesh_lod_threshold;
    settings.mesh_lod_threshold = fine * 8;  // every sphere drops to a coarser LOD
    settings.time_seconds = 0.1;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.stats().lod_fading >= 1);
    settings.time_seconds = 0.35;
    JAGE_CHECK(renderer.render_to_image(world, settings, again, error) && renderer.stats().lod_fading >= 1 && again != img);
    settings.time_seconds = 0.7;  // past the 0.5 s duration
    JAGE_CHECK(renderer.render_to_image(world, settings, again, error) && renderer.stats().lod_fading == 0);
    // another world with the same entity ids: the animated fade states of the first do not carry over
    settings.mesh_lod_threshold = fine;
    settings.time_seconds = 1.0;
    JAGE_CHECK(renderer.render_to_image(world, settings, again, error) && renderer.lod_fade_state_count() >= 1);
    const std::uint64_t switches = renderer.world_switches();
    jage::ecs::World world2;
    rn::TestScene ts2;
    JAGE_CHECK(rn::build_test_scene(renderer, world2, ts2, error));
    for (const jage::ecs::Entity e : ts2.entities) if (rn::MeshRenderer* mr = world2.get<rn::MeshRenderer>(e)) { mr->lod_fade_width = 0; mr->lod_fade_animate = true; }
    world2.advance_tick();
    settings.mesh_lod_threshold = fine * 8;  // a stale state (fine LOD) would fade into this coarser pick
    settings.time_seconds = 1.05;
    JAGE_CHECK(renderer.render_to_image(world2, settings, img, error));
    JAGE_CHECK(renderer.world_switches() == switches + 1 && renderer.stats().lod_fading == 0);
    JAGE_CHECK(renderer.lod_fade_state_count() >= 1);  // the new world's own states
    jage::jobs::stop();
}

// Bug: the first level change of a scene left the mesh and its shadow out until the worker had the dithered form.
JAGE_TEST(lodfade, a_level_that_fades_in_draws_whole_until_its_dithered_form_is_made) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> px;
    for (int k = 0; k < 3; ++k) JAGE_CHECK(renderer.render_to_image(world, settings, px, error));
    renderer.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
    for (const jage::ecs::Entity e : ts.entities) if (rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e)) mr->lod_fade_width = 1;
    world.advance_tick();
    const auto dithered = [&] { return std::count_if(renderer.buckets().begin(), renderer.buckets().end(), [](const rn::Bucket& b) { return (b.variant & rn::kLitLodFade) != 0; }); };
    int frames = 0, whole = 0;
    for (bool more = true; more; ++frames) {
        JAGE_CHECK(renderer.render_to_image(world, settings, px, error) && renderer.stats().lod_fading > 0);
        if (frames == 0) JAGE_CHECK(dithered() == 0);  // nothing is made yet: a bucket that asks for the dither would not draw
        whole += dithered() == 0 ? 1 : 0;
        more = renderer.step_threaded_pipelines();
    }
    std::printf("    %d frames, %d with the fading levels whole, %td buckets dithered afterwards\n", frames, whole, dithered());
    JAGE_CHECK(whole > 0 && dithered() > 0);
    renderer.set_threaded_pipelines(false);
    jage::jobs::stop();
}

// A camera that sways a few centimetres over a switch distance flips no level back and forth: the levels hold until it is 0.1 m away.
JAGE_TEST(lodfade, a_swaying_camera_on_a_switch_distance_flips_no_level) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.width = 160; settings.height = 90;
    settings.lod_cross_fade = false;
    const sc::Vec3 start = world.get<jage::scene::Transform>(ts.camera)->position;
    std::vector<std::uint8_t> img;
    const auto levels_at = [&](float back) {
        world.get<jage::scene::Transform>(ts.camera)->position = {start.x, start.y, start.z + back};
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
        return renderer.stats().lod_histogram;
    };
    std::vector<std::uint32_t> before = levels_at(0), now;
    int at = 0;
    for (int step = 1; step < 400 && at == 0; ++step) { now = levels_at(static_cast<float>(step) * 0.25f); if (now != before) at = step; before = now; }
    JAGE_CHECK(at != 0);
    // the switch lies between the two steps: walk up to it in small steps, then sway over it
    before = levels_at(static_cast<float>(at - 1) * 0.25f);
    float edge = static_cast<float>(at) * 0.25f;
    for (int step = 1; step <= 25; ++step) { const float back = static_cast<float>(at - 1) * 0.25f + static_cast<float>(step) * 0.01f; (void)levels_at(back + 5); now = levels_at(back); if (now != before) { edge = back; break; } }
    (void)levels_at(edge + 5);
    before = levels_at(edge);
    int flips = 0;
    for (int step = 0; step < 20; ++step) { now = levels_at(edge + (step % 2 == 0 ? -0.09f : 0.0f)); flips += now != before ? 1 : 0; before = now; }
    // half a metre is no sway: the levels follow
    const std::vector<std::uint32_t> away = levels_at(edge - 0.5f);
    std::printf("    a level switches %.2f m behind the start; %d flips in 20 sways of 9 cm\n", static_cast<double>(edge), flips);
    JAGE_CHECK(flips == 0 && away != before);
}

namespace {
// A group of two levels alone before the sky: its camera, its sun and the levels' two meshes.
struct FadeBench {
    static constexpr int kSide = 192;
    static constexpr float kAway = 5, kSize = 2;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    std::unique_ptr<rn::Renderer> r;
    jage::ecs::World world;
    rn::RenderSettings settings;
    jage::ecs::Entity camera, group, parts[2];
    std::string error;

    bool ready() {
        if (!jage::test::require_graphics_device(dev, "renderer")) return false;
        if (!jage::jobs::started()) jage::jobs::start();
        r = std::make_unique<rn::Renderer>(*dev);
        const bool inited = init_renderer(*r, error);
        JAGE_CHECK(inited);
        if (!inited) return false;
        const auto transform = jage::ecs::type_id<jage::scene::Transform>();
        const jage::ecs::TypeId ct[] = {transform, jage::ecs::type_id<rn::Camera>()}, lt[] = {transform, jage::ecs::type_id<rn::Light>()}, gt[] = {transform, jage::ecs::type_id<rn::LodGroup>()};
        camera = world.create(ct);
        world.get<jage::scene::Transform>(camera)->position = {0, 0, kAway};
        world.get<rn::Camera>(camera)->fov = 60;
        const jage::ecs::Entity sun = world.create(lt);
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-50, 30, 0);
        rn::Light& light = *world.get<rn::Light>(sun);
        light.kind = rn::LightKind::Directional;
        rn::set_reference_intensity(light, 2);
        group = world.create(gt);
        settings.width = settings.height = kSide;
        settings.shadow_atlas = 1024;
        settings.scene_clipmap = rn::SceneClipmapTier::Off;
        return true;
    }
    jage::ecs::Entity part(std::uint32_t mesh, std::uint32_t material, std::uint64_t id) {
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e = world.create(types);
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = id; mr->material.id = id + 1; mr->layers = 1;
        r->bind_mesh(id, mesh);
        r->bind_material(id + 1, material);
        return e;
    }
    void levels(std::uint32_t mesh0, std::uint32_t mesh1, std::uint32_t material0, std::uint32_t material1) {
        const std::uint32_t meshes[] = {mesh0, mesh1}, materials[] = {material0, material1};
        for (std::uint32_t k = 0; k < 2; ++k) {
            parts[k] = part(meshes[k], materials[k], 9100 + k * 2);
            JAGE_CHECK(world.add(parts[k], jage::ecs::type_id<rn::LodMember>()));
            *world.get<rn::LodMember>(parts[k]) = rn::LodMember{jage::schema::EntityRef{group.id()}, k};
        }
    }
    std::uint32_t cards(const char* key, std::span<const std::array<float, 6>> at, bool ground = false) {  // place, turn, tilt, half a side
        std::vector<rn::GpuVertex> v;
        std::vector<std::uint32_t> i;
        for (const auto& c : at) {
            const float ct = std::cos(c[3]), st = std::sin(c[3]), cp = std::cos(c[4]), sp = std::sin(c[4]);
            const sc::Vec3 x{ct, 0, -st}, y{st * sp, cp, ct * sp}, n{st * cp, -sp, ct * cp};
            const auto first = static_cast<std::uint32_t>(v.size());
            for (int k = 0; k < 4; ++k) {
                const float a = (k & 1) != 0 ? c[5] : -c[5], b = (k & 2) != 0 ? c[5] : -c[5];
                rn::GpuVertex g{};
                g.px = c[0] + x.x * a + y.x * b; g.py = c[1] + x.y * a + y.y * b; g.pz = c[2] + x.z * a + y.z * b;
                g.nx = n.x; g.ny = n.y; g.nz = n.z; g.tx = x.x; g.ty = x.y; g.tz = x.z; g.tw = 1;
                g.u0 = (k & 1) != 0 ? 1.0f : 0.0f; g.v0 = (k & 2) != 0 ? 0.0f : 1.0f;
                g.color = ground ? 0xFF00FF00u : 0xFFFFFFFFu;
                v.push_back(g);
            }
            for (const std::uint32_t k : {0u, 1u, 3u, 0u, 3u, 2u}) i.push_back(first + k);
        }
        rn::MeshStore& meshes = r->meshes();
        if (ground) {
            const std::vector<std::uint8_t> weights(v.size() * 16, 0);  // zero weights leave the vertex colour
            return meshes.add_vertices(key, v, i, weights, 16);
        }
        const auto vb = meshes.upload_stream(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(v.data()), v.size() * sizeof v[0]));
        buffers.push_back(vb);
        return meshes.set_runtime(0, key, vb, static_cast<std::uint32_t>(v.size()), std::span<const std::uint32_t>(i), {-2, -2, -2}, {2, 2, 2});
    }
    std::uint32_t leaf(const char* key, sc::Color tint, bool round_leaf, const char* shader = "Lit", bool ground = false) {
        rn::MaterialAsset a;
        a.shader = shader;
        auto doc = a.to_json();
        if (round_leaf || tint.a < 1) for (const char* k : {"_AlphaClip", "_AlphaToMask"}) doc.find("properties")->set(k, jage::core::json::Value(true));
        JAGE_CHECK(a.from_json(doc, error));
        a.surface.cull = rn::RenderFace::Both;
        a.surface.base_color = tint;
        a.surface.ground_splat = ground;
        if (round_leaf) a.textures["_BaseMap"] = "lodfade/leaf";
        std::vector<std::string> issues;
        const auto id = rn::add_material_asset(r->materials(), r->textures(), key, a, [](const std::string&, jage::assets::Image& img) {
            img.width = img.height = 64;  // a round leaf
            for (int i = 0; i < 64 * 64; ++i) {
                const float x = static_cast<float>(i % 64) - 31.5f, y = static_cast<float>(i / 64) - 31.5f;
                img.pixels.insert(img.pixels.end(), {255, 255, 255, static_cast<std::uint8_t>(std::clamp((29.0f - std::sqrt(x * x + y * y)) * 40.0f + 128.0f, 0.0f, 255.0f))});
            }
            return true;
        }, issues);
        JAGE_CHECK(issues.empty());
        return id;
    }
    // the nearer level's share: 1 it alone, 0 the other alone, between them the fade by distance
    void share(float f, bool animate = false) {
        const float height = kSize / (2 * kAway * std::tan(3.14159265f / 6)), width = 0.1f;
        rn::LodGroup* g = world.get<rn::LodGroup>(group);
        g->size = kSize;
        g->cross_fade = f > 0 && f < 1;
        g->animate_cross_fade = animate;
        g->levels = {};
        (void)g->levels.push_back({f >= 1 ? 0.01f : f <= 0 ? 0.9f : (height - f * width) / (1 - f * width), width});
        (void)g->levels.push_back({0.0001f, 0});
        world.advance_tick();
    }
    std::vector<std::uint8_t> draw() {
        std::vector<std::uint8_t> img;
        for (int k = 0; k < 2; ++k) JAGE_CHECK(r->render_to_image(world, settings, img, error));
        return img;
    }
    ~FadeBench() {
        r.reset();
        for (const auto b : buffers) dev->destroy(b);
        jage::jobs::stop();
    }
    std::vector<jage::rhi::BufferHandle> buffers;
};
// how far a pixel stands from the four around it, the mean over the middle of the picture
double grain(const std::vector<std::uint8_t>& px) {
    constexpr int n = FadeBench::kSide;
    const auto at = [&](int x, int y) { const std::size_t o = static_cast<std::size_t>(y * n + x) * 4; return 0.2126 * px[o] + 0.7152 * px[o + 1] + 0.0722 * px[o + 2]; };
    double sum = 0;
    int count = 0;
    for (int y = n / 3; y < 2 * n / 3; ++y) for (int x = n / 3; x < 2 * n / 3; ++x, ++count) sum += std::abs(at(x, y) - (at(x - 1, y) + at(x + 1, y) + at(x, y - 1) + at(x, y + 1)) / 4);
    return sum / count;
}
double apart(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    double sum = 0;
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) sum += std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
    return sum / static_cast<double>(std::max<std::size_t>(a.size(), 1));
}
struct FadeJump {
    int peak = 0;
    double rms = 0;
    void measure(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
        JAGE_CHECK(!a.empty() && a.size() == b.size());
        if (a.empty() || a.size() != b.size()) return;
        double squares = 0;
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (i % 4 == 3) continue;
            const int d = std::abs(static_cast<int>(a[i]) - b[i]);
            peak = std::max(peak, d);
            squares += d * d;
        }
        rms = std::max(rms, std::sqrt(squares / static_cast<double>(a.size() / 4 * 3)));
    }
};
double brightness(const std::vector<std::uint8_t>& px) { double sum = 0; for (std::size_t i = 0; i < px.size(); i += 4) sum += px[i + 1]; return sum / static_cast<double>(std::max<std::size_t>(px.size() / 4, 1)); }
// two levels of one shrub: many small leaves and fewer large ones
std::array<std::uint32_t, 2> shrub(FadeBench& b) {
    std::array<std::uint32_t, 2> out{};
    for (int level = 0; level < 2; ++level) {
        std::uint32_t seed = 77 + static_cast<std::uint32_t>(level);
        const auto next = [&seed] { seed = seed * 1664525u + 1013904223u; return static_cast<float>(seed >> 8) / 16777216.0f; };
        std::vector<std::array<float, 6>> at;
        while (at.size() < (level == 0 ? 220u : 90u)) {
            const float x = next() * 2 - 1, y = next() * 2 - 1, z = next() * 2 - 1;
            if (x * x + y * y + z * z < 1) at.push_back({x, y, z, next() * 6.28f, (next() - 0.5f) * 2, level == 0 ? 0.14f : 0.22f});
        }
        out[static_cast<std::size_t>(level)] = b.cards(level == 0 ? "shrub-0" : "shrub-1", at);
    }
    return out;
}
}  // namespace

// Bug: a shrub whose distance lay between two levels stood there as a pattern of single pixels, for as long as the camera rested.
JAGE_TEST(lodfade, a_shrub_in_the_middle_of_its_fade_shows_no_pattern_of_pixels) {
    FadeBench b;
    if (!b.ready()) return;
    const auto meshes = shrub(b);
    const std::uint32_t leaf = b.leaf("lodfade/leaf", {0.25f, 0.5f, 0.12f, 1}, true);
    b.levels(meshes[0], meshes[1], leaf, leaf);
    for (const std::uint32_t samples : {2u, 4u}) {
        if (jage::rhi::supported_samples(b.dev->capabilities(), samples) != samples) { std::printf("    the device has no %u-sample targets\n", samples); continue; }
        b.settings.msaa = samples;
        for (const bool equal : {true, false}) {
            b.settings.depth_equal = equal;
            b.share(1);
            const auto near = b.draw();
            b.share(0);
            const auto far = b.draw();
            b.share(0.5f);
            const auto middle = b.draw();
            JAGE_CHECK(b.r->stats().lod_fading == 2);
            if (near.size() != FadeBench::kSide * FadeBench::kSide * 4 || near.size() != far.size() || near.size() != middle.size()) { JAGE_CHECK(false); return; }
            const double alone = std::max(grain(near), grain(far)), mixed = grain(middle);
            std::printf("    %u samples%s: a pixel stands %.2f from its neighbours at one level, %.2f at the other, %.2f in the middle of the fade\n", samples, equal ? "" : " in draw order", grain(near), grain(far), mixed);
            JAGE_CHECK(apart(near, far) > 2);
            if (b.dev->capabilities().binding != jage::rhi::BindingModel::TextureSlots) JAGE_CHECK(mixed < 1.1 * alone);
        }
    }
    // a slow walk through the fade: no step stands out
    double most = 0, all = 0;
    std::vector<std::uint8_t> first, before;
    FadeJump step, whole;
    constexpr int kSteps = 32;
    for (int k = 0; k <= kSteps; ++k) {
        b.share(1 - static_cast<float>(k) / kSteps);
        auto now = b.draw();
        if (k == 0) first = now;
        else {
            const double d = apart(before, now);
            most = std::max(most, d);
            all += d;
            step.measure(before, now);
        }
        before = std::move(now);
    }
    std::printf("    a walk of %d steps: %.3f of 255 a step, %.3f the largest\n", kSteps, all / kSteps, most);
    JAGE_CHECK(most < 2 * all / kSteps);
    // A whole-pixel fade spends the squared difference of the two pictures over the steps.
    whole.measure(first, before);
    const double whole_rms = whole.rms / std::sqrt(static_cast<double>(kSteps));
    std::printf("    largest RGB jump %d, largest step RMS %.3f, whole pixels %d and at least %.3f\n", step.peak, step.rms, whole.peak, whole_rms);
    if (jage::rhi::supported_samples(b.dev->capabilities(), b.settings.msaa) > 1 && b.dev->capabilities().binding != jage::rhi::BindingModel::TextureSlots)
        JAGE_CHECK(step.peak < whole.peak && step.rms < whole_rms);
}

namespace {
// Green and blue share each pixel at half fade. Red shows any sample neither level took.
void check_fade_wall(bool ground) {
    FadeBench b;
    if (!b.ready()) return;
    b.settings.shadows = false;
    b.settings.post = false;
    const std::array<float, 6> wall{0, 0, 0, 0, 0, 4}, wall_behind{0, 0, -0.1f, 0, 0, 4};
    const float value = ground ? 1.0f : 0.6f;
    const auto green = b.leaf("lodfade/solid-0", {0, value, 0, 1}, false, "Unlit", ground);
    const auto blue = b.leaf("lodfade/solid-1", {0, 0, value, 1}, false, "Unlit");
    if (ground) JAGE_CHECK(b.r->materials().shader_of(green) == rn::kGroundSplatShader);
    b.levels(b.cards("wall-0", std::span(&wall, 1), ground), b.cards("wall-1", std::span(&wall_behind, 1)), green, blue);
    const auto red = b.leaf("lodfade/behind", {0.9f, 0, 0, 1}, false, "Unlit");
    const std::array<float, 6> back{0, 0, -1, 0, 0, 6};
    (void)b.part(b.cards("back", std::span(&back, 1)), red, 9200);
    for (const std::uint32_t samples : {1u, 2u, 4u, 8u}) {
        if (ground && samples != 4) continue;
        if (jage::rhi::supported_samples(b.dev->capabilities(), samples) != samples) continue;
        b.settings.msaa = samples;
        b.world.get<rn::Camera>(b.camera)->msaa = samples;
        b.share(1);
        const auto near = b.draw();
        for (const float f : {0.13f, 0.3f, 0.5f, 0.75f, 0.9f}) {
            b.share(f);
            const auto img = b.draw();
            JAGE_CHECK(b.r->stats().lod_fading == 2);
            if (ground) {
                bool splat = false;
                for (const rn::Bucket& k : b.r->buckets()) if (k.program == rn::Renderer::kGroundSplatProgram && (k.variant & rn::kLitLodFade) != 0) splat = true;
                JAGE_CHECK(splat);
            }
            JAGE_CHECK(!img.empty() && img.size() == near.size());
            if (img.size() != near.size()) return;
            int through = 0, balanced = 0, single = 0;
            for (std::size_t i = 0; i < img.size(); i += 4) {
                through += img[i] > near[i] + 6 ? 1 : 0;
                const int g = img[i + 1], blue_value = img[i + 2];
                if (g > img[i] && blue_value > img[i] && std::abs(g - blue_value) <= 1) ++balanced;
                if ((g > img[i]) != (blue_value > img[i])) ++single;
            }
            if (through != 0) std::printf("    %u samples, share %.2f: %d pixels let the wall behind through\n", samples, static_cast<double>(f), through);
            JAGE_CHECK(through == 0);
            if (f == 0.5f) {
                const bool by_sample = samples > 1 && b.dev->capabilities().binding != jage::rhi::BindingModel::TextureSlots;
                std::printf("    %u samples: %d of %zu pixels share green and blue equally, %d show one colour\n", samples, balanced, img.size() / 4, single);
                JAGE_CHECK((by_sample ? balanced : single) == static_cast<int>(img.size() / 4));
            }
        }
    }
}
}  // namespace

JAGE_TEST(lodfade, two_levels_of_a_fade_fill_every_sample_between_them) { check_fade_wall(false); }
JAGE_TEST(lodfade, painted_ground_writes_its_share_of_the_samples) { check_fade_wall(true); }

JAGE_TEST(lodfade, a_half_covered_leaf_keeps_half_its_samples_at_half_fade) {
    FadeBench b;
    if (!b.ready()) return;
    if (b.dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots || jage::rhi::supported_samples(b.dev->capabilities(), 4) != 4) {
        std::printf("    no four-sample shader coverage on this device\n");
        return;
    }
    b.settings.msaa = 4;
    b.settings.shadows = b.settings.post = false;
    const std::array<float, 6> wall{0, 0, 0, 0, 0, 4}, back{0, 0, -1, 0, 0, 6};
    const auto mesh = b.cards("leaf-wall", std::span(&wall, 1));
    const auto green = b.leaf("lodfade/half-0", {0, 1, 0, 0.5f}, false, "Unlit");
    const auto blue = b.leaf("lodfade/half-1", {0, 0, 1, 0.5f}, false, "Unlit");
    b.levels(mesh, mesh, green, blue);
    const auto red = b.leaf("lodfade/half-back", {0.5f, 0, 0, 1}, false, "Unlit");
    (void)b.part(b.cards("half-back", std::span(&back, 1)), red, 9200);
    b.share(0.5f);
    const auto img = b.draw();
    std::size_t balanced = 0;
    for (std::size_t i = 0; i + 3 < img.size(); i += 4) {
        const int r = img[i], g = img[i + 1], blue_value = img[i + 2];
        if (r > 0 && std::abs(g - r) <= 1 && std::abs(blue_value - r) <= 1) ++balanced;
    }
    std::printf("    %zu of %zu pixels have one green, one blue and two red samples\n", balanced, img.size() / 4);
    JAGE_CHECK(!img.empty() && b.r->stats().lod_fading == 2 && balanced == img.size() / 4);
}

// The shadow of a shrub in its fade is as dense as its levels' shadows.
JAGE_TEST(lodfade, a_fading_shrubs_shadow_keeps_its_density) {
    FadeBench b;
    if (!b.ready()) return;
    const auto meshes = shrub(b);
    const std::uint32_t leaf = b.leaf("lodfade/leaf", {0.25f, 0.5f, 0.12f, 1}, true);
    b.levels(meshes[0], meshes[1], leaf, leaf);
    const std::array<float, 6> ground{0, 0, -1.5f, 0, 0, 6};
    (void)b.part(b.cards("ground", std::span(&ground, 1)), b.leaf("lodfade/ground", {0.7f, 0.7f, 0.7f, 1}, false), 9200);
    for (const jage::ecs::Entity e : b.parts) b.world.get<rn::MeshRenderer>(e)->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
    b.share(1);
    b.settings.shadows = false;
    const double lit = brightness(b.draw());
    b.settings.shadows = true;
    const double near = brightness(b.draw());
    b.share(0);
    const double far = brightness(b.draw());
    std::printf("    ground without a shadow %.2f, with each level %.2f and %.2f\n", lit, near, far);
    JAGE_CHECK(lit - std::max(near, far) > 1.5);
    for (const float f : {0.75f, 0.5f, 0.25f}) {
        b.share(f);
        const double now = brightness(b.draw()), wanted = far + (near - far) * static_cast<double>(f);
        std::printf("    share %.2f: ground %.2f, its levels %.2f and %.2f\n", static_cast<double>(f), now, near, far);
        JAGE_CHECK(std::abs(now - wanted) < 1.5);
    }
}

// A group with an animated fade stands on one level when the camera rests, wherever that is; one that asks for the fade by distance keeps it.
JAGE_TEST(lodfade, an_animated_group_settles_turns_round_and_is_whole_after_a_cut) {
    FadeBench b;
    if (!b.ready()) return;
    const auto meshes = shrub(b);
    const std::uint32_t leaf = b.leaf("lodfade/leaf", {0.25f, 0.5f, 0.12f, 1}, true);
    b.levels(meshes[0], meshes[1], leaf, leaf);
    std::vector<std::uint8_t> img;
    float signed_fade = 0;
    // the share of the first level that this frame draws
    const auto drawn = [&](float away, double at) {
        b.world.get<jage::scene::Transform>(b.camera)->position = {0, 0, away};
        b.world.advance_tick();
        b.settings.time_seconds = at;
        JAGE_CHECK(b.r->render_to_image(b.world, b.settings, img, b.error));
        signed_fade = 0;
        for (const rn::Bucket& k : b.r->buckets()) for (std::uint32_t i = 0; i < k.instance_count; ++i) {
            if (b.r->drawn_entity(k, i) == b.parts[0].id()) {
                signed_fade = b.r->drawn_record(k, i).lod_fade;
                return signed_fade > 0 ? signed_fade : 1 + signed_fade;
            }
        }
        return 0.0f;
    };
    const auto near = [](float a, float w) { return std::abs(a - w) < 0.01f; };
    b.share(0.5f);
    JAGE_CHECK(near(drawn(5, 0), 0.5f) && near(drawn(5, 9), 0.5f));
    b.share(0.5f, true);
    JAGE_CHECK(near(drawn(5, 10), 1) && near(drawn(5, 19), 1));  // inside the band by distance, and whole
    JAGE_CHECK(near(drawn(7, 20), 1) && near(drawn(7, 20.3), 0.4f));
    const float before = signed_fade;
    JAGE_CHECK(near(drawn(5, 20.3), 0.4f));
    std::printf("    first level signed fade at reversal %.6f to %.6f\n", static_cast<double>(before), static_cast<double>(signed_fade));
    JAGE_CHECK(near(signed_fade, before));  // the same samples as well as the same share
    JAGE_CHECK(near(drawn(5, 20.4), 0.6f));
    JAGE_CHECK(near(drawn(5, 20.7), 1) && b.r->stats().lod_fading == 0);
    JAGE_CHECK(near(drawn(7, 21), 1) && near(drawn(7, 21.25), 0.5f));
    b.r->cut_camera();
    JAGE_CHECK(near(drawn(7, 21.26), 0) && b.r->stats().lod_fading == 0);
    for (int k = 0; k < 10; ++k) (void)drawn(7, 22);  // a paused game: its time stands, its camera does not
    JAGE_CHECK(near(drawn(5, 22), 1) && b.r->stats().lod_fading == 0);
}

namespace {
// the rotation that turns JAGE's light forward (0, 0, -1) towards `d`
sc::Quat rotation_to(sc::Vec3 d) {
    const float ax = 0, ay = 0, az = -1;
    const float cx = ay * d.z - az * d.y, cy = az * d.x - ax * d.z, cz = ax * d.y - ay * d.x;
    const float w = 1 + (ax * d.x + ay * d.y + az * d.z);
    const float n = std::sqrt(cx * cx + cy * cy + cz * cz + w * w);
    return sc::Quat{cx / n, cy / n, cz / n, w / n};
}
float half_to_float(std::uint16_t h) {
    const std::uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 31u, mant = h & 1023u;
    float v = exp == 0 ? std::ldexp(static_cast<float>(mant), -24) : exp == 31 ? 65504.0f : std::ldexp(static_cast<float>(mant | 1024u), static_cast<int>(exp) - 25);
    return sign != 0 ? -v : v;
}
// the reflection chain's mip 0 (the sky itself) towards a direction: the octahedral encoding, nearest texel
std::array<float, 3> environment_texel(const rn::EnvironmentReadback& env, float x, float y, float z) {
    const float s = std::abs(x) + std::abs(y) + std::abs(z);
    x /= s; y /= s; z /= s;
    const float t = std::clamp(-z, 0.0f, 1.0f);
    const float u = std::clamp((x + (x >= 0 ? t : -t)) * 0.5f + 0.5f, 0.0f, 1.0f), v = std::clamp((y + (y >= 0 ? t : -t)) * 0.5f + 0.5f, 0.0f, 1.0f);
    const float px = u * env.mip_scale_offset[0][0] + env.mip_scale_offset[0][2], py = v * env.mip_scale_offset[0][1] + env.mip_scale_offset[0][3];
    const auto ix = static_cast<std::size_t>(std::min(px * static_cast<float>(env.atlas_width), static_cast<float>(env.atlas_width - 1)));
    const auto iy = static_cast<std::size_t>(std::min(py * static_cast<float>(env.atlas_height), static_cast<float>(env.atlas_height - 1)));
    const std::size_t o = (iy * env.atlas_width + ix) * 4;
    return {half_to_float(env.atlas[o]), half_to_float(env.atlas[o + 1]), half_to_float(env.atlas[o + 2])};
}
// the reference scene: no Environment (the default sky), a directional light at Euler(50, -30, 0) and a camera
jage::ecs::Entity light_reference_scene(jage::ecs::World& world, jage::ecs::Entity* sun_out = nullptr) {
    const jage::ecs::TypeId lt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity sun = world.create(lt);
    if (sun_out != nullptr) *sun_out = sun;
    world.get<jage::scene::Transform>(sun)->rotation = rotation_to({-0.321393818f, -0.766044557f, -0.5566703f});  // a left-handed scene's forward with z flipped
    rn::Light* l = world.get<rn::Light>(sun);
    l->kind = rn::LightKind::Directional; l->color = {1.0f, 0.904661f, 0.672443f, 1}; rn::set_reference_intensity(*l, 1);
    const jage::ecs::TypeId ct[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity cam = world.create(ct);
    world.get<jage::scene::Transform>(cam)->position = {0, 1, 5};
    world.advance_tick();
    return cam;
}
}  // namespace

namespace {
// the light of light_reference_scene: its luminance is the sun's illuminance above the atmosphere for a physical sky without a presenter
constexpr float kReferenceLightColour[3] = {1.0f, 0.904661f, 0.672443f};
constexpr float kReferenceSun[3] = {0.321393818f, 0.766044557f, 0.5566703f};  // towards the sun
float reference_light_luminance() { return 0.2126f * kReferenceLightColour[0] + 0.7152f * kReferenceLightColour[1] + 0.0722f * kReferenceLightColour[2]; }
// the physical sky's radiance per lux of sun as the table holds it (pi times the luminance), 2 m up
std::array<float, 3> physical_radiance(const jage::weather::Sky& air, sc::Vec3 view) {
    const auto tables = jage::weather::cached_tables(jage::weather::atmosphere_of(air, jage::weather::ResolvedWeather{}));
    const sc::Vec3 l = jage::weather::sky_luminance(*tables, 2.0f, view, sc::Vec3{kReferenceSun[0], kReferenceSun[1], kReferenceSun[2]}, 1.0f);
    const float pi = 3.14159265f;
    return {l.x * pi, l.y * pi, l.z * pi};
}
bool within(float value, float expected, float relative) { return std::abs(value - expected) <= relative * std::abs(expected); }
// a renderer with the reference scene and an Environment whose skybox is `id`: one frame, then the environment read back
struct SkyRig {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    jage::ecs::Entity environment{}, camera{}, sun{};
    std::vector<std::uint8_t> img;
    std::string error;
    explicit SkyRig(bool with_environment, std::unique_ptr<jage::rhi::Device> device = jage::test::try_create_native_device("renderer-tests", true)) : dev(std::move(device)) {
        if (!dev) return;
        if (!jage::jobs::started()) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*dev);
        const bool ok = init_renderer(*renderer, error);
        JAGE_CHECK(ok);
        if (!ok) { renderer.reset(); return; }
        camera = light_reference_scene(world, &sun);
        if (with_environment) {
            const jage::ecs::TypeId et[] = {jage::ecs::type_id<rn::Environment>()};
            environment = world.create(et);
        }
    }
    bool render(std::uint64_t sky, rn::EnvironmentReadback& out) {
        if (environment.id() != 0) world.get<rn::Environment>(environment)->skybox.id = sky;
        world.advance_tick();
        return renderer->render_to_image(world, rn::test_scene_settings(), img, error) && renderer->stats().environment_baked && renderer->read_environment(out);
    }
};
// a face image whose texels say where they are: red the column's centre (u), green the row's from the top (v), blue `mark`
std::vector<std::uint8_t> labelled_image(int w, int h, float mark) {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(w * h * 4));
    for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
        const std::size_t o = static_cast<std::size_t>((y * w + x) * 4);
        px[o] = static_cast<std::uint8_t>(std::lround((x + 0.5) / w * 255));
        px[o + 1] = static_cast<std::uint8_t>(std::lround((y + 0.5) / h * 255));
        px[o + 2] = static_cast<std::uint8_t>(std::lround(mark * 255)); px[o + 3] = 255;
    }
    return px;
}
std::vector<std::uint8_t> solid_image(int w, int h, std::array<std::uint8_t, 3> c) {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(w * h * 4));
    for (std::size_t i = 0; i < px.size(); i += 4) { px[i] = c[0]; px[i + 1] = c[1]; px[i + 2] = c[2]; px[i + 3] = 255; }
    return px;
}
rn::SkyboxMaterial sky_of(std::string_view shader) {
    rn::SkyboxMaterial sky;
    sky.shader = std::string(shader);
    return sky;
}
}  // namespace

// A scene without an Environment draws JAGE's default physical sky: the reflection's zenith is the CPU's sky-view value for the
// frame's sun and light, and the ambient probe is that sky's SH irradiance (Ramamoorthi and Hanrahan 2001)
JAGE_TEST(environment, a_scene_without_an_environment_bakes_jages_default_physical_sky) {
    SkyRig rig(false);
    if (!jage::test::require_graphics_device(rig.dev, "renderer")) return;
    if (!rig.renderer) { std::printf("    %s\n", rig.error.c_str()); JAGE_CHECK(false); return; }
    rn::EnvironmentReadback env;
    JAGE_CHECK(rig.render(0, env) && rig.renderer->stats().skybox);
    const float e = reference_light_luminance();
    const std::array<float, 3> zenith = physical_radiance(jage::weather::Sky{}, sc::Vec3{0, 1, 0});
    const std::array<float, 3> texel = environment_texel(env, 0, 1, 0);
    std::printf("    zenith %.5f %.5f %.5f, the table %.5f %.5f %.5f\n", double(texel[0]), double(texel[1]), double(texel[2]), double(zenith[0] * e), double(zenith[1] * e), double(zenith[2] * e));
    for (std::size_t c = 0; c < 3; ++c) JAGE_CHECK(within(texel[c], zenith[c] * e, 0.02f));
    JAGE_CHECK(texel[2] > texel[0]);  // a clear sky is blue
    // the probe towards the zenith is the sky's irradiance on a level surface over pi, in display units; order 2 leaks the planet into it
    const auto tables = jage::weather::cached_tables(jage::weather::atmosphere_of(jage::weather::Sky{}, jage::weather::ResolvedWeather{}));
    const sc::Vec3 irr = jage::weather::sky_irradiance(*tables, 2.0f, sc::Vec3{kReferenceSun[0], kReferenceSun[1], kReferenceSun[2]}, 1.0f);
    const std::array<float, 3> up = rn::evaluate_sh(env.sh, 0, 1, 0), down = rn::evaluate_sh(env.sh, 0, -1, 0);
    std::printf("    probe up %.5f %.5f %.5f, irradiance %.5f %.5f %.5f, down %.5f\n", double(up[0]), double(up[1]), double(up[2]), double(irr.x * e), double(irr.y * e), double(irr.z * e), double(down[1]));
    JAGE_CHECK(within(up[0], irr.x * e, 0.1f) && within(up[1], irr.y * e, 0.1f) && within(up[2], irr.z * e, 0.1f));
    // towards the ground: the ground albedo (0.3) lit by the light (its height above the horizon) and the sky
    const float ground = 0.3f * (kReferenceLightColour[1] * kReferenceSun[1] + texel[1] * 0.425f);
    JAGE_CHECK(within(down[1], ground, 0.1f));
}

JAGE_TEST(environment, a_second_bake_of_the_physical_sky_equals_a_fresh_renderers_bake) {
    SkyRig again(false);
    if (!jage::test::require_graphics_device(again.dev, "renderer")) return;
    SkyRig fresh(false);
    if (!again.renderer || !fresh.renderer) {
        jage::core::emit(jage::core::Severity::Error, "renderer", again.error + fresh.error);
        JAGE_CHECK(false);
        return;
    }
    rn::EnvironmentReadback first, second, once;
    again.world.get<rn::Light>(again.sun)->kind = rn::LightKind::Point;
    again.world.get<jage::scene::Transform>(again.sun)->position = {0, -500, 0};
    JAGE_CHECK(again.render(0, first));
    for (SkyRig* rig : {&again, &fresh}) {
        auto& transform = *rig->world.get<jage::scene::Transform>(rig->sun);
        transform.rotation = {0, 0, 0, 1};
        transform.position = {0, 2, 4};
        rn::Light& light = *rig->world.get<rn::Light>(rig->sun);
        light.kind = rn::LightKind::Directional;
        light.color = {1, 1, 1, 1};
        light.intensity = 100000.0f;
    }
    JAGE_CHECK(again.render(0, second) && fresh.render(0, once));
    jage::core::emit(jage::core::Severity::Info, "renderer", "green SH[1] sunless " + std::to_string(first.sh[1][1])
        + ", horizon " + std::to_string(second.sh[1][1]) + ", fresh " + std::to_string(once.sh[1][1]));
    JAGE_CHECK(first.atlas != once.atlas);
    for (const auto& band : second.sh) for (float value : band) JAGE_CHECK(std::isfinite(value));
    JAGE_CHECK(std::memcmp(second.sh, once.sh, sizeof second.sh) == 0);
    JAGE_CHECK(!second.atlas.empty() && second.atlas_scale == once.atlas_scale && second.atlas == once.atlas);
}

// A scene document's Environment singleton applies in `jage render`: skybox none shows the camera's clear colour, Flat ambient lights the crate
JAGE_TEST(environment, a_scene_documents_environment_singleton_applies_in_jage_render) {
    jage::rhi::Backend backend = jage::rhi::Backend::Null;
    if (const std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true)) backend = dev->capabilities().backend;
    if (!jage::test::require_graphics_device(backend != jage::rhi::Backend::Null, "renderer")) return;
    const jage::test::TempDir dir_tmp_5("environment-singleton", false);
    const std::string& dir = dir_tmp_5.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "EnvironmentSingleton", error));
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/models")));
    for (const char* f : {"scene.glb", "crate_albedo.png"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(std::string(JAGE_ASSET_FIXTURES) + "/model/" + f, bytes) && p::write_file(p::join(dir, std::string("assets/models/") + f), bytes));
    }
    std::string mesh, material;
    {
        jage::assets::Database db(dir);
        JAGE_CHECK(db.open());
        db.scan();
        const auto r = db.find_path("models/scene.glb");
        JAGE_CHECK(r != nullptr && r->imported);
        if (r != nullptr) for (const jage::assets::SubAsset& sa : r->subassets) { if (sa.name == "mesh:Cube") mesh = sa.id.str(); if (sa.name == "material:CrateMaterial") material = sa.id.str(); }
        JAGE_CHECK(!mesh.empty() && !material.empty() && db.save());
    }
    jage::scene::Project project;
    JAGE_CHECK(project.open(dir, error));
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(scene_dir(project, "main"), issues));
    rn::link_renderer_components();
    jage::core::json::Value env, camera, tr, crate, crate_tr;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({ "skybox": "", "ambient_mode": "Flat", "ambient_sky_color": [0.9, 0.4, 0.1, 1] })", env, perr));
    JAGE_CHECK(jage::core::json::parse(R"({ "clear_flags": "Skybox", "clear_color": [0.1, 0.6, 0.2, 1], "post_processing": false, "main": true })", camera, perr));
    JAGE_CHECK(jage::core::json::parse(R"({ "position": [0, 1, 0], "rotation": [-0.2588190, 0, 0, 0.9659258], "scale": [1, 1, 1] })", tr, perr));
    JAGE_CHECK(jage::core::json::parse("{ \"mesh\": \"" + mesh + "\", \"material\": \"" + material + "\" }", crate, perr));
    JAGE_CHECK(jage::core::json::parse(R"({ "position": [0, 0, -4], "rotation": [0, 0.3826834, 0, 0.9238795], "scale": [0.5, 0.5, 0.5] })", crate_tr, perr));
    doc.singletons()["Environment"] = env;
    jage::scene::Entity& cam = doc.create("Camera", {});
    cam.components["Camera"] = camera;
    cam.components["Transform"] = tr;
    jage::scene::Entity& box = doc.create("Crate", {});
    box.components["MeshRenderer"] = crate;
    box.components["Transform"] = crate_tr;
    JAGE_CHECK(doc.save());
    const std::string png = p::join(dir, "frame.png");
    const std::string_view render[] = {"render", dir, "main", "--out", png, "--size", "64x36"};
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, render, res));
    std::vector<std::uint8_t> bytes;
    jage::assets::Image img;
    JAGE_CHECK(p::read_file(png, bytes) && jage::assets::decode_image(bytes, img, error) && img.width == 64 && img.height == 36);
    if (img.pixels.size() != 64u * 36u * 4u) img.pixels.assign(64u * 36u * 4u, 0);
    // the clear colour in sRGB: 0.1, 0.6, 0.2 give 89, 203, 124; the top row is above the crate
    auto is_clear = [&](std::size_t i) { return std::abs(img.pixels[i] - 89) <= 3 && std::abs(img.pixels[i + 1] - 203) <= 3 && std::abs(img.pixels[i + 2] - 124) <= 3; };
    std::size_t clear = 0, top = 0;
    for (std::size_t i = 0; i + 3 < img.pixels.size(); i += 4) if (is_clear(i)) { ++clear; if (i < 64u * 4u) ++top; }
    std::printf("    %zu of %u pixels the clear colour, top row %zu of 64, first %u %u %u\n", clear, 64u * 36u, top, unsigned(img.pixels[0]), unsigned(img.pixels[1]), unsigned(img.pixels[2]));
    JAGE_CHECK(top == 64u && clear > 64u * 36u / 2u && clear < 64u * 36u);
    // the frame against Metal's reference: Metal within four levels, D3D12 and Vulkan at most one pixel in 200 beyond four levels
    const std::string ref_file = std::string(JAGE_RENDERER_REFS) + "/environment-singleton.rgba";
    std::vector<std::uint8_t> ref;
    if (jage::test::load_reference(ref_file, img.pixels, ref, backend == jage::rhi::Backend::Metal)) {
        std::size_t over = 0;
        for (std::size_t i = 0; ref.size() == img.pixels.size() && i + 3 < img.pixels.size(); i += 4)
            for (std::size_t c = 0; c < 3; ++c) if (std::abs(static_cast<int>(img.pixels[i + c]) - static_cast<int>(ref[i + c])) > 4) { ++over; break; }
        const bool matches = ref.size() == img.pixels.size() && (backend == jage::rhi::Backend::Metal ? over == 0 : over * 200 <= img.pixels.size() / 4);
        std::printf("    %zu pixels beyond four levels of the reference\n", over);
        if (!matches) jage::test::keep_actual(ref_file, img.pixels);
        JAGE_CHECK(matches);
    }
    (void)p::remove_directory(dir);
}

// Two loaded scenes each with an Environment: active scene wins, switching switches it, unloading falls back
JAGE_TEST(environment, active_scene_environment_wins_switches_and_falls_back) {
    auto dev = jage::test::create_native_device();
    if (!dev) return;
    if (!jage::jobs::started()) jage::jobs::start();

    rn::link_renderer_components();
    const jage::test::TempDir dir_tmp("env-active-scene", false);
    const std::string& dir = dir_tmp.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "EnvActive", error));
    jage::scene::Project project;
    JAGE_CHECK(project.open(dir, error));
    JAGE_CHECK(project.add_document("night", "scene", false, false, &error) && project.save(error));
    {
        jage::scene::Document night;
        night.set_name("night");
        std::vector<jage::scene::Issue> iss;
        JAGE_CHECK(night.save(scene_dir(project, "night"), iss));
    }

    auto write_env = [&](const char* scene_name, const char* json_text) {
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> iss;
        JAGE_CHECK(doc.load(scene_dir(project, scene_name), iss));
        jage::core::json::Value v;
        jage::core::json::ParseError pe;
        JAGE_CHECK(jage::core::json::parse(json_text, v, pe));
        doc.singletons()["Environment"] = v;
        JAGE_CHECK(doc.save());
    };
    write_env("main", R"({ "skybox": "", "ambient_mode": "Flat", "ambient_sky_color": [1.0, 0.0, 0.0, 1], "reflection_intensity": 0 })");
    write_env("night", R"({ "skybox": "", "ambient_mode": "Flat", "ambient_sky_color": [0.0, 0.0, 1.0, 1], "reflection_intensity": 0 })");

    rn::Renderer renderer(*dev);
    JAGE_CHECK(init_renderer(renderer, error));
    jage::ecs::World world;
    jage::scene::SceneManager flow(world, project);
    std::vector<jage::scene::Issue> issues;
    const jage::scene::SceneHandle ha = flow.load("main", jage::scene::LoadMode::Additive, issues);
    const jage::scene::SceneHandle hb = flow.load("night", jage::scene::LoadMode::Additive, issues);
    JAGE_CHECK(ha.valid() && hb.valid() && flow.active() == ha);

    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity cam_e = world.create(cam_types);
    world.get<jage::scene::Transform>(cam_e)->position = {0, 0, 5};
    rn::Camera* cam = world.get<rn::Camera>(cam_e);
    cam->fov = 45; cam->post_processing = false; cam->clear_flags = rn::CameraClearFlags::SolidColor;
    cam->clear_color = {0, 0, 0, 1}; cam->exposure_mode = rn::ExposureMode::Fixed; cam->ev100 = 15.0f;

    const std::uint32_t mesh_id = renderer.meshes().add_primitive("test/env-cube", rn::make_cube(4.0f));
    rn::GpuMaterial mat;
    mat.sampler = renderer.textures().sampler();
    mat.base_color[0] = mat.base_color[1] = mat.base_color[2] = 1.0f;
    mat.metallic = 0.0f; mat.smoothness = 0.0f;
    const std::uint32_t mat_id = renderer.materials().add("test/env-white", mat, "Lit", false, false);
    const jage::ecs::TypeId box_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity box_e = world.create(box_types);
    world.get<jage::scene::Transform>(box_e)->position = {0, 0, -2};
    world.get<rn::MeshRenderer>(box_e)->mesh.id = 9101;
    world.get<rn::MeshRenderer>(box_e)->material.id = 9102;
    renderer.bind_mesh(9101, mesh_id);
    renderer.bind_material(9102, mat_id);

    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 64; s.height = 64; s.post = false; s.auto_exposure = false; s.display_transform = rn::TonemappingMode::None;
    auto centre = [&]() -> std::array<int, 3> {
        world.advance_tick();
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(world, s, img, error));
        const std::size_t o = (32u * 64u + 32u) * 4u;
        return {img[o], img[o + 1], img[o + 2]};
    };

    auto find_env_entity = [&](jage::scene::SceneHandle sh) {
        jage::ecs::Entity found;
        jage::ecs::Query q(world, jage::ecs::QueryDesc{{jage::ecs::type_id<rn::Environment>()}, {}, {}, {}, false});
        q.each_chunk([&](jage::ecs::ChunkView& v) {
            for (std::uint32_t row = 0; row < v.count; ++row) {
                const jage::scene::SceneOwner* o = world.get_read<jage::scene::SceneOwner>(v.entities()[row]);
                if (o != nullptr && o->scene == sh.id) found = v.entities()[row];
            }
        });
        return found;
    };
    const jage::ecs::Entity env_a = find_env_entity(ha);
    const jage::ecs::Entity env_b = find_env_entity(hb);
    JAGE_CHECK(env_a.valid() && env_b.valid() && env_a != env_b);
    // Additive load of a second Environment emits no stale duplicate-singleton warning
    for (const jage::scene::Issue& i : flow.scene(hb)->issues) JAGE_CHECK(i.component != "Environment");

    // 1. Active scene (main) wins and renders red ambient
    JAGE_CHECK(rn::select_environment(world).entity == env_a.id());
    const auto c_a = centre();
    JAGE_CHECK(c_a[0] > c_a[2] + 40);

    // 2. Switching active scene to night switches rendered ambient to blue
    JAGE_CHECK(flow.set_active(hb));
    JAGE_CHECK(rn::select_environment(world).entity == env_b.id());
    const auto c_b = centre();
    JAGE_CHECK(c_b[2] > c_b[0] + 40);

    // 3. Moving an Environment entity between chunks keeps selection deterministic
    JAGE_CHECK(world.add(env_b, jage::ecs::type_id<jage::scene::EntityName>()));
    JAGE_CHECK(rn::select_environment(world).entity == env_b.id());
    world.remove(env_b, jage::ecs::type_id<jage::scene::EntityName>());
    JAGE_CHECK(rn::select_environment(world).entity == env_b.id());

    // 4. Higher Environment::priority overrides the active scene
    world.get<rn::Environment>(env_a)->priority = 5;
    JAGE_CHECK(rn::select_environment(world).entity == env_a.id());
    const auto c_prio = centre();
    JAGE_CHECK(c_prio[0] > c_prio[2] + 40);
    world.get<rn::Environment>(env_a)->priority = 0;
    JAGE_CHECK(rn::select_environment(world).entity == env_b.id());

    // 5. No active scene falls back deterministically by lowest SceneOwner::scene
    jage::scene::set_active_scene_id(world.id(), 0);
    JAGE_CHECK(rn::select_environment(world).entity == env_a.id());
    JAGE_CHECK(world.add(env_a, jage::ecs::type_id<jage::scene::EntityName>()));
    JAGE_CHECK(rn::select_environment(world).entity == env_a.id());
    jage::scene::set_active_scene_id(world.id(), hb.id);
    JAGE_CHECK(rn::select_environment(world).entity == env_b.id());

    // 6. Unloading active scene hands active back to main and falls back to red ambient
    JAGE_CHECK(flow.unload(hb));
    JAGE_CHECK(flow.active() == ha && rn::select_environment(world).entity == env_a.id());
    const auto c_back = centre();
    JAGE_CHECK(c_back[0] > c_back[2] + 40);
    (void)p::remove_directory(dir);
}

// The default sky's table is the renderer's own texture: a game's runtime ids are the same whether a frame drew it before or not
JAGE_TEST(environment, the_physical_sky_table_leaves_the_games_runtime_ids_alone) {
    SkyRig drawn(false);
    if (!jage::test::require_graphics_device(drawn.dev, "renderer")) return;
    if (!drawn.renderer) { std::printf("    %s\n", drawn.error.c_str()); JAGE_CHECK(false); return; }
    rn::EnvironmentReadback env;
    JAGE_CHECK(drawn.render(0, env));
    rn::Renderer fresh(*drawn.dev);
    std::string error;
    const bool inited = init_renderer(fresh, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    const std::uint64_t a = drawn.renderer->create_mesh("cube"), b = fresh.create_mesh("cube");
    JAGE_CHECK(a != 0 && a == b);
}

namespace {
// the light's forward for a direction towards the sun
sc::Vec3 towards_light(sc::Vec3 d) {
    const float l = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    return {-d.x / l, -d.y / l, -d.z / l};
}
// the relative luminance error of the texels above a thousandth of the table's brightest: the 99.9th percentile and the worst
std::pair<double, double> table_agreement(const std::vector<float>& gpu, const std::vector<float>& cpu, std::size_t& texels) {
    texels = 0;
    if (gpu.size() != cpu.size() || cpu.empty()) return {1, 1};
    const auto lum = [](const float* c) { return 0.2126 * static_cast<double>(c[0]) + 0.7152 * static_cast<double>(c[1]) + 0.0722 * static_cast<double>(c[2]); };
    double top = 0;
    for (std::size_t i = 0; i < cpu.size(); i += 3) top = std::max(top, lum(&cpu[i]));
    std::vector<double> errors;
    for (std::size_t i = 0; i < cpu.size(); i += 3)
        if (const double want = lum(&cpu[i]); want > top * 1e-3) errors.push_back(std::fabs(lum(&gpu[i]) - want) / want);
    if (errors.empty()) return {1, 1};
    std::sort(errors.begin(), errors.end());
    texels = errors.size();
    return {errors[std::min(errors.size() - 1, errors.size() * 999 / 1000)], errors.back()};
}
}  // namespace

// The authored physical sky's table on the GPU is the CPU's for the same inputs: 1 % at the 99.9th percentile, 0.2 % at worst
JAGE_TEST(environment, the_authored_physical_skys_gpu_table_is_the_cpus) {
    SkyRig rig(false);
    if (!jage::test::require_graphics_device(rig.dev, "renderer")) return;
    if (!rig.renderer) { std::printf("    %s\n", rig.error.c_str()); JAGE_CHECK(false); return; }
    rn::RenderSettings s = rn::test_scene_settings();
    s.sky_gpu_tables = true;
    struct Case { const char* name; sc::Vec3 towards; };
    const Case cases[] = {{"reference sun", {0.321393818f, 0.766044557f, 0.5566703f}}, {"low sun", {0.8f, 0.0523f, 0.6f}}, {"sun below the horizon", {-0.6f, -0.0698f, 0.8f}}};
    for (const Case& c : cases) {
        rig.world.get<jage::scene::Transform>(rig.sun)->rotation = rotation_to(towards_light(c.towards));
        rig.world.advance_tick();
        JAGE_CHECK(rig.renderer->render_to_image(rig.world, s, rig.img, rig.error));
        if (!rig.dev->capabilities().storage_textures) { std::printf("    %s: the device writes no storage textures\n", c.name); return; }
        JAGE_CHECK(rig.renderer->stats().physical_table_gpu);
        std::vector<float> gpu, cpu;
        JAGE_CHECK(rig.renderer->read_physical_sky_table(gpu, cpu));
        std::size_t texels = 0;
        const auto [p999, worst] = table_agreement(gpu, cpu, texels);
        std::printf("    %s: %zu texels, relative luminance error 99.9th percentile %.4f%%, worst %.4f%%\n", c.name, texels, p999 * 100.0, worst * 100.0);
        JAGE_CHECK(texels > 1000 && p999 < 0.01 && worst < 0.002);
    }
}

// The GPU path builds a table for every sun that moves and none on the CPU; off, the CPU builds it only at the sun's 0.25 degree steps
JAGE_TEST(environment, the_authored_physical_sky_follows_the_exact_sun_on_the_gpu) {
    SkyRig rig(false);
    if (!jage::test::require_graphics_device(rig.dev, "renderer")) return;
    if (!rig.renderer) { std::printf("    %s\n", rig.error.c_str()); JAGE_CHECK(false); return; }
    if (!rig.dev->capabilities().storage_textures) { std::printf("    the device writes no storage textures\n"); return; }
    for (const bool on : {true, false}) {
        rn::RenderSettings s = rn::test_scene_settings();
        s.sky_gpu_tables = on;
        std::uint32_t cpu = 0, gpu = 0, first_cpu = 0;
        for (int i = 0; i < 4; ++i) {
            const float a = 0.002f * static_cast<float>(i);  // radians, about a tenth of a degree a frame
            const sc::Vec3 d{0.321393818f + a, 0.766044557f, 0.5566703f};
            rig.world.get<jage::scene::Transform>(rig.sun)->rotation = rotation_to(towards_light(d));
            rig.world.advance_tick();
            JAGE_CHECK(rig.renderer->render_to_image(rig.world, s, rig.img, rig.error));
            if (i > 0) { cpu += rig.renderer->stats().physical_table_builds; gpu += rig.renderer->stats().physical_table_gpu_builds; }
            else first_cpu = rig.renderer->stats().physical_table_builds;
        }
        std::printf("    GPU path %s: the first frame built %u tables on the CPU; three moves of the sun %u on the CPU, %u on the GPU\n", on ? "on" : "off", first_cpu, cpu, gpu);
        JAGE_CHECK(on ? (cpu == 0 && gpu == 3 && rig.renderer->stats().physical_table_gpu) : (first_cpu == 1 && gpu == 0 && cpu == 2 && !rig.renderer->stats().physical_table_gpu));
    }
}

JAGE_TEST(environment, a_rejected_sky_map_bake_runs_in_the_next_frame) {
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.water_weather_tier = rn::WaterWeatherTier::Low;
    settings.width = 96; settings.height = 54;
    settings.shadows = false;
    std::vector<std::uint8_t> reference;
    for (bool reject : {false, true}) {
        SkyRig rig(true);
        if (!jage::test::require_graphics_device(rig.dev, "renderer")) return;
        if (!rig.renderer) { JAGE_CHECK(false); return; }
        auto& renderer = *rig.renderer;
        rn::SkyboxMaterial sky = rn::default_sky();
        renderer.bind_skybox(94, sky);
        sky.floats["rayleigh"] = 2.0f;
        renderer.bind_skybox(95, sky);
        rig.world.get<rn::Environment>(rig.environment)->skybox.id = 94;
        rig.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(rig.world, settings, rig.img, rig.error) && renderer.stats().sky_map_baked);
        rig.world.get<rn::Environment>(rig.environment)->skybox.id = 95;
        rig.world.advance_tick();
        if (reject) {
            rn::test::cache_frame(renderer, rig.world, settings, true);
            JAGE_CHECK(renderer.stats().sky_map_baked);
        }
        std::vector<std::uint8_t> next;
        JAGE_CHECK(renderer.render_to_image(rig.world, settings, next, rig.error) && renderer.stats().skybox);
        if (!reject) {
            JAGE_CHECK(next != rig.img && renderer.stats().sky_map_baked);
            reference = std::move(next);
            continue;
        }
        std::printf("    after rejected sky map: baked %d, %zu bytes, equal %d\n", int(renderer.stats().sky_map_baked), next.size(), int(next == reference));
        JAGE_CHECK(renderer.stats().sky_map_baked && next == reference);
        rn::test::cache_frame(renderer, rig.world, settings, false);
    }
}

// The low tier draws the physical sky from its map: baked when the sky changes, close to the sky evaluated per pixel
JAGE_TEST(environment, the_low_tier_draws_the_physical_sky_from_its_map) {
    SkyRig rig(true);
    if (!jage::test::require_graphics_device(rig.dev, "renderer")) return;
    if (!rig.renderer) { std::printf("    %s\n", rig.error.c_str()); JAGE_CHECK(false); return; }
    const rn::SkyboxMaterial a = rn::default_sky();
    rn::SkyboxMaterial b = a;
    b.floats["rayleigh"] = 2.0f;
    rig.renderer->bind_skybox(94, a);
    rig.renderer->bind_skybox(95, b);
    rn::RenderSettings high = rn::test_scene_settings(), low = high;
    high.water_weather_tier = rn::WaterWeatherTier::High;
    low.water_weather_tier = rn::WaterWeatherTier::Low;
    auto frame = [&rig](std::uint64_t sky, const rn::RenderSettings& s, std::vector<std::uint8_t>& out) {
        rig.world.get<rn::Environment>(rig.environment)->skybox.id = sky;
        rig.world.advance_tick();
        return rig.renderer->render_to_image(rig.world, s, out, rig.error) && rig.renderer->stats().skybox;
    };
    std::vector<std::uint8_t> per_pixel, mapped, again;
    JAGE_CHECK(frame(94, high, per_pixel) && !rig.renderer->stats().sky_map_baked);
    JAGE_CHECK(frame(94, low, mapped) && rig.renderer->stats().sky_map_baked);
    JAGE_CHECK(frame(94, low, again) && !rig.renderer->stats().sky_map_baked && again == mapped);
    JAGE_CHECK(frame(95, low, again) && rig.renderer->stats().sky_map_baked);
    auto close = [&per_pixel, &mapped](const char* what) {
        if (per_pixel.size() != mapped.size() || per_pixel.empty()) return false;
        double sum = 0;
        std::size_t over = 0;
        for (std::size_t i = 0; i + 3 < per_pixel.size(); i += 4) {
            int worst = 0;
            for (std::size_t c = 0; c < 3; ++c) {
                const int d = std::abs(static_cast<int>(per_pixel[i + c]) - static_cast<int>(mapped[i + c]));
                sum += d;
                worst = std::max(worst, d);
            }
            if (worst > 8) ++over;
        }
        const double pixels = static_cast<double>(per_pixel.size() / 4);
        std::printf("    %s, low against high: mean %.3f, over 8 %.4f\n", what, sum / (pixels * 3), static_cast<double>(over) / pixels);
        return sum / (pixels * 3) < 0.5 && static_cast<double>(over) / pixels < 0.02;
    };
    JAGE_CHECK(close("the scene"));
    // the sun's disc drawn over the map: the camera towards the light, the disc in the image's centre on both paths
    rig.world.get<jage::scene::Transform>(rig.camera)->rotation = rotation_to({0.321393818f, 0.766044557f, 0.5566703f});
    JAGE_CHECK(frame(94, high, per_pixel) && frame(94, low, mapped) && close("towards the sun"));
    const std::size_t centre = (static_cast<std::size_t>(high.height / 2) * high.width + high.width / 2) * 4;
    JAGE_CHECK(centre + 2 < mapped.size() && per_pixel[centre] > 250 && mapped[centre] > 250);
}

// Bug: a low sun's disc lost red alone at its own limit and at the target's, so its glow turned from orange to yellow at a brighter exposure.
JAGE_TEST(environment, a_low_suns_glow_keeps_its_hue_at_every_exposure) {
    SkyRig rig(true);
    if (!jage::test::require_graphics_device(rig.dev, "renderer")) return;
    if (!rig.renderer) { std::printf("    %s\n", rig.error.c_str()); JAGE_CHECK(false); return; }
    rn::SkyboxMaterial dim = rn::default_sky();
    dim.floats["exposure"] = 1e-4f;  // the air's light stays far below the disc's glow
    rig.renderer->bind_skybox(98, dim);
    rig.world.get<rn::Environment>(rig.environment)->skybox.id = 98;
    const jage::ecs::TypeId vt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Volume>()};
    rig.world.get<rn::Volume>(rig.world.create(vt))->profile.id = 9014;
    const float up = std::sin(7 * 3.14159265f / 180), along = std::cos(7 * 3.14159265f / 180);
    rig.world.get<jage::scene::Transform>(rig.sun)->rotation = rotation_to({0, -up, along});
    rig.world.get<jage::scene::Transform>(rig.camera)->rotation = rotation_to({0, up, -along});
    rig.world.get<rn::Light>(rig.sun)->color = {kLowSun[0], kLowSun[1], kLowSun[2], 1};
    rn::Camera* camera = rig.world.get<rn::Camera>(rig.camera);
    camera->fov = 10; camera->post_processing = true; camera->dithering = false;
    struct Case { const char* name; float sun, ev100; };
    constexpr Case kCases[] = {{"below both limits", 0.4f, 15}, {"three stops brighter", 0.4f, 12}, {"ten times the sun", 4, 15}};
    for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::High, rn::WaterWeatherTier::Low}) {
        const bool low = tier == rn::WaterWeatherTier::Low;
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 96; s.height = 96;
        s.water_weather_tier = tier;
        s.auto_exposure = false;
        s.grading_hdr = false;
        double below = 0;
        for (const Case& c : kCases) {
            rn::set_reference_intensity(*rig.world.get<rn::Light>(rig.sun), c.sun);
            rig.world.get<rn::Camera>(rig.camera)->ev100 = c.ev100;
            rig.world.advance_tick();
            JAGE_CHECK(rig.renderer->render_to_image(rig.world, s, rig.img, rig.error) && rig.renderer->stats().skybox && (&c != kCases || rig.renderer->stats().sky_map_baked == low));
            const double hue = hue_of(glow_of(*rig.renderer, rig.world, s, 9014, 65472, 1e-4f, 8));
            if (&c == kCases) below = hue;
            std::printf("    %s tier, %s: hue %.2f degrees\n", low ? "low" : "high", c.name, hue);
            JAGE_CHECK(std::abs(hue - below) <= 2);
        }
    }
}

// The low tier's map keeps a night sky: it holds the sky times the pre-exposure's power of two, so 1e-7 of a day sky is not lost.
JAGE_TEST(environment, the_low_tier_map_keeps_a_night_sky_the_half_floats_would_lose) {
    SkyRig rig(true);
    if (!jage::test::require_graphics_device(rig.dev, "renderer")) return;
    if (!rig.renderer) { std::printf("    %s\n", rig.error.c_str()); JAGE_CHECK(false); return; }
    rn::SkyboxMaterial night = rn::default_sky();
    night.floats["exposure"] = 1e-7f;
    rig.renderer->bind_skybox(96, night);
    rig.world.get<rn::Camera>(rig.camera)->ev100 = -8;
    rn::RenderSettings high = rn::test_scene_settings(), low = high;
    high.water_weather_tier = rn::WaterWeatherTier::High;
    low.water_weather_tier = rn::WaterWeatherTier::Low;
    std::vector<std::uint8_t> per_pixel, mapped;
    auto frame = [&rig](const rn::RenderSettings& s, std::vector<std::uint8_t>& out) {
        rig.world.get<rn::Environment>(rig.environment)->skybox.id = 96;
        rig.world.advance_tick();
        return rig.renderer->render_to_image(rig.world, s, out, rig.error) && rig.renderer->stats().skybox;
    };
    JAGE_CHECK(frame(high, per_pixel) && frame(low, mapped) && rig.renderer->stats().sky_map_baked && per_pixel.size() == mapped.size());
    double sum = 0, lit = 0;
    for (std::size_t i = 0; i + 3 < per_pixel.size(); i += 4)
        for (std::size_t c = 0; c < 3; ++c) { sum += std::abs(static_cast<int>(per_pixel[i + c]) - static_cast<int>(mapped[i + c])); lit += per_pixel[i + c]; }
    const double values = static_cast<double>(per_pixel.size() / 4 * 3);
    std::printf("    a sky of 1e-7 at EV100 -8: per pixel mean %.2f, low against high mean %.3f\n", lit / values, sum / values);
    JAGE_CHECK(lit / values > 20 && sum / values < 0.5);
}

// A physical sky material's air, tint and ground albedo reach the sky it renders
JAGE_TEST(environment, a_physical_sky_material_renders_its_air_and_tint) {
    rn::SkyboxMaterial sky = sky_of(rn::kPhysicalSky);
    sky.floats = {{"rayleigh", 1.3f}, {"sun_disc", 1.0f}, {"sun_diameter", 0.53f}, {"exposure", 1.0f}};
    sky.colors["tint"] = {0.62f, 1.49f, 3.68f, 1};
    sky.colors["ground_albedo"] = {0.112169f, 0.099887f, 0.095206f, 1};
    SkyRig rig(true);
    if (!jage::test::require_graphics_device(rig.dev, "renderer")) return;
    if (!rig.renderer) { std::printf("    %s\n", rig.error.c_str()); JAGE_CHECK(false); return; }
    rig.renderer->bind_skybox(91, sky);
    rn::EnvironmentReadback env;
    JAGE_CHECK(rig.render(91, env) && rig.renderer->stats().skybox);
    jage::weather::Sky air;
    air.rayleigh = 1.3f;
    air.ground_albedo = {0.112169f, 0.099887f, 0.095206f, 1};
    const sc::Vec3 view{0.0f, 0.6f, -0.8f};
    const std::array<float, 3> expected = physical_radiance(air, view);
    const std::array<float, 3> texel = environment_texel(env, view.x, view.y, view.z);
    const float e = reference_light_luminance();
    for (std::size_t c = 0; c < 3; ++c) {
        const float want = expected[c] * sky.color("tint")[c] * e;
        std::printf("    channel %zu: %.5f, the table times the tint %.5f\n", c, double(texel[c]), double(want));
        JAGE_CHECK(within(texel[c], want, 0.03f));
    }
}

// A cube sky samples its cube in the graphics APIs' cube convention: JAGE's -z reads the cube's +z face; the
// rotation turns -z towards +x
JAGE_TEST(environment, a_cube_sky_renders_its_cube) {
    rn::SkyboxMaterial sky = sky_of(rn::kCubeSky);
    JAGE_CHECK(near(sky.color("tint")[0], 1) && near(sky.number("exposure"), 1));
    SkyRig rig(true);
    if (!jage::test::require_graphics_device(rig.dev, "renderer")) return;
    if (!rig.renderer) { std::printf("    %s\n", rig.error.c_str()); JAGE_CHECK(false); return; }
    static const std::array<std::uint8_t, 3> kFace[6] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 0}, {0, 255, 255}, {255, 0, 255}};
    std::array<jage::assets::Image, 6> faces;
    for (std::size_t i = 0; i < 6; ++i) { faces[i].width = faces[i].height = 8; faces[i].srgb = false; faces[i].pixels = solid_image(8, 8, kFace[i]); }
    JAGE_CHECK(rig.renderer->textures().add_cube("test/cube-faces", faces) != 0);
    sky.textures["cube"] = "test/cube-faces";
    rig.renderer->bind_skybox(92, sky);
    sky.floats["rotation"] = 90;
    rig.renderer->bind_skybox(93, sky);
    rn::EnvironmentReadback env, turned;
    JAGE_CHECK(rig.render(92, env) && rig.render(93, turned));
    auto face_of = [](const std::array<float, 3>& c) {
        for (std::size_t i = 0; i < 6; ++i) {
            bool same = true;
            for (std::size_t k = 0; k < 3; ++k) same = same && std::abs(c[k] - kFace[i][k] / 255.0f) < 0.05f;
            if (same) return static_cast<int>(i);
        }
        return -1;
    };
    // JAGE +x, -x, +y, -y, +z, -z against the cube's faces +x, -x, +y, -y, -z, +z
    static const float kDirs[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    static const int kWant[6] = {0, 1, 2, 3, 5, 4};
    for (int i = 0; i < 6; ++i) JAGE_CHECK(face_of(environment_texel(env, kDirs[i][0], kDirs[i][1], kDirs[i][2])) == kWant[i]);
    JAGE_CHECK(face_of(environment_texel(turned, 1, 0, 0)) == 4);   // turned 90 degrees: +x shows what -z showed
    JAGE_CHECK(face_of(environment_texel(turned, 0, 0, 1)) == 0);
}

// Each face of a six-sided sky seen from inside is upright and unmirrored, up and down unfold from the -z face
JAGE_TEST(environment, a_six_sided_sky_renders_its_faces) {
    rn::SkyboxMaterial sky = sky_of(rn::kFaceSky);
    SkyRig rig(true);
    if (!jage::test::require_graphics_device(rig.dev, "renderer")) return;
    if (!rig.renderer) { std::printf("    %s\n", rig.error.c_str()); JAGE_CHECK(false); return; }
    const char* faces[6] = {"pos_x", "neg_x", "pos_y", "neg_y", "pos_z", "neg_z"};
    for (int i = 0; i < 6; ++i) {
        const std::string key = "test/jage-face-" + std::to_string(i);
        (void)rig.renderer->textures().add_rgba8(key, 16, 16, labelled_image(16, 16, static_cast<float>(i + 1) / 6.0f), false);
        sky.textures[faces[i]] = key;
    }
    rig.renderer->bind_skybox(94, sky);
    rn::EnvironmentReadback env;
    JAGE_CHECK(rig.render(94, env));
    // each face's axis, its image's right and down: a direction axis + 0.4 right + 0.3 down reads u 0.7, v 0.65
    static const float kFace[6][3][3] = {
        {{1, 0, 0}, {0, 0, 1}, {0, -1, 0}}, {{-1, 0, 0}, {0, 0, -1}, {0, -1, 0}}, {{0, 1, 0}, {1, 0, 0}, {0, 0, -1}},
        {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}}, {{0, 0, 1}, {-1, 0, 0}, {0, -1, 0}}, {{0, 0, -1}, {1, 0, 0}, {0, -1, 0}}};
    for (int i = 0; i < 6; ++i) {
        float d[3];
        for (int k = 0; k < 3; ++k) d[k] = kFace[i][0][k] + 0.4f * kFace[i][1][k] + 0.3f * kFace[i][2][k];
        const std::array<float, 3> c = environment_texel(env, d[0], d[1], d[2]);
        std::printf("    face %s: u %.3f v %.3f mark %.3f\n", faces[i], double(c[0]), double(c[1]), double(c[2]));
        JAGE_CHECK(std::abs(c[0] - 0.7f) < 0.04f && std::abs(c[1] - 0.65f) < 0.04f && std::abs(c[2] - static_cast<float>(i + 1) / 6.0f) < 0.02f);
    }
}

// OpenGL ES draws a cube sky and a six-sided sky from their textures: the store's textures, read through their global aliases, reach
// the environment's raster and the frame's sky rows.
JAGE_TEST(environment, gl_draws_a_cube_sky_and_a_six_sided_sky_from_their_textures) {
    for (const jage::rhi::DeviceClass cls : {jage::rhi::DeviceClass::Gl31, jage::rhi::DeviceClass::Gl30}) {
        const char* name = cls == jage::rhi::DeviceClass::Gl31 ? "gl31" : "gl30";
        SkyRig rig(true, jage::test::create_gles_device(cls, "a textured sky"));
        if (!rig.dev) return;
        if (!rig.renderer) { std::printf("    %s\n", rig.error.c_str()); JAGE_CHECK(false); return; }
        rn::SkyboxMaterial cube = sky_of(rn::kCubeSky), six = sky_of(rn::kFaceSky);
        std::array<jage::assets::Image, 6> faces;
        for (jage::assets::Image& f : faces) { f.width = f.height = 8; f.srgb = false; f.pixels = solid_image(8, 8, {0, 255, 0}); }
        JAGE_CHECK(rig.renderer->textures().add_cube("test/gl-cube", faces) != 0);
        cube.textures["cube"] = "test/gl-cube";
        const char* sides[6] = {"pos_x", "neg_x", "pos_y", "neg_y", "pos_z", "neg_z"};
        for (int i = 0; i < 6; ++i) {
            const std::string key = "test/gl-face-" + std::to_string(i);
            (void)rig.renderer->textures().add_rgba8(key, 8, 8, solid_image(8, 8, {0, 0, 255}), false);
            six.textures[sides[i]] = key;
        }
        rig.renderer->bind_skybox(96, cube);
        rig.renderer->bind_skybox(97, six);
        struct Case { std::uint64_t sky; int channel; const char* what; };
        for (const Case c : {Case{96, 1, "cube"}, Case{97, 2, "six faces"}}) {
            rn::EnvironmentReadback env;
            JAGE_CHECK(rig.render(c.sky, env) && rig.renderer->stats().skybox);
            if (rig.img.size() < 4 || env.atlas.empty()) return;
            const std::array<float, 3> up = environment_texel(env, 0, 1, 0), side = environment_texel(env, 1, 0, 0);
            const std::uint8_t* px = rig.img.data();
            std::printf("    %s, %s: the environment up %.3f %.3f %.3f, towards +x %.3f %.3f %.3f; the frame's first pixel %u %u %u\n", name, c.what, double(up[0]), double(up[1]), double(up[2]),
                        double(side[0]), double(side[1]), double(side[2]), px[0], px[1], px[2]);
            for (int k = 0; k < 3; ++k) {
                const float want = k == c.channel ? 1.0f : 0.0f;
                JAGE_CHECK(std::abs(up[static_cast<std::size_t>(k)] - want) < 0.05f && std::abs(side[static_cast<std::size_t>(k)] - want) < 0.05f);
                // a sky that read white has three equal channels
                if (k != c.channel) JAGE_CHECK(px[c.channel] > px[k] + 64);
            }
        }
    }
}

// A presented sky's spread bake fades in with every frame between the two skies, also where a pass reads only the textures it declares
// (OpenGL ES: an undeclared one is white); a cover's wait and a sky that does not follow stand at once.
JAGE_TEST(environment, a_presented_skys_fade_stays_between_its_two_skies_and_a_jump_or_a_cover_has_none) {
    for (const char* name : {"native", "gl31", "gl30"}) {
        const bool native = std::string_view(name) == "native";
        SkyRig rig(true, native ? jage::test::try_create_native_device("renderer-tests", true) :
                                  jage::test::create_gles_device(std::string_view(name) == "gl31" ? jage::rhi::DeviceClass::Gl31 : jage::rhi::DeviceClass::Gl30, "a sky's fade"));
        if (!rig.dev) continue;
        if (!rig.renderer) { std::printf("    %s\n", rig.error.c_str()); JAGE_CHECK(false); return; }
        rn::Renderer& r = *rig.renderer;
        rn::SkyboxMaterial skies[2];
        for (int k = 0; k < 2; ++k) {
            skies[k] = sky_of(rn::kCubeSky);
            std::array<jage::assets::Image, 6> faces;
            for (jage::assets::Image& f : faces) { f.width = f.height = 8; f.srgb = false; f.pixels = solid_image(8, 8, {0, static_cast<std::uint8_t>(k == 0 ? 51 : 153), 0}); }
            const std::string key = "test/fade-cube-" + std::to_string(k);
            JAGE_CHECK(r.textures().add_cube(key, faces) != 0);
            skies[k].textures["cube"] = key;
        }
        rn::RenderSettings settings = rn::test_scene_settings();
        rn::FrameOverride& o = r.frame_override();
        o.active = o.sky = true;
        std::array<float, 3> up{};
        const auto frame = [&] {
            rn::EnvironmentReadback env;
            rig.world.advance_tick();
            if (!r.render_to_image(rig.world, settings, rig.img, rig.error) || !r.read_environment(env)) return false;
            up = environment_texel(env, 0, 1, 0);
            return true;
        };
        const auto present = [&](int sky) { o.skybox = skies[sky]; ++o.sky_key; };
        present(0);
        JAGE_CHECK(frame());
        const float dark = up[1];
        settings.environment_amortised = true;
        for (int i = 0; i < 4; ++i) JAGE_CHECK(frame());
        JAGE_CHECK(dark > 0.1f && dark < 0.3f && r.environment_shown() == r.environment_change());
        // the frames that show neither sky whole, until the last change is at the front
        struct Fade { int mixed = 0; bool between = true, rising = true, done = false; };
        const auto follow = [&](int cover_after) {
            Fade f;
            float last = dark;
            for (int i = 0; i < 120 && !f.done; ++i) {
                if (cover_after >= 0 && f.mixed > cover_after) r.stand_environment();
                if (!frame()) break;
                f.done = r.environment_shown() == r.environment_change() && i > 0;
                f.between = f.between && up[0] < 0.05f && up[2] < 0.05f && up[1] > dark - 0.02f && up[1] < 0.65f;
                f.rising = f.rising && up[1] >= last - 0.005f;
                if (up[1] > dark + 0.01f && up[1] < 0.59f) ++f.mixed;
                last = up[1];
            }
            return f;
        };
        present(1);
        const Fade faded = follow(-1);
        const float bright = up[1];
        const auto dark_again = [&] { ++o.sky_cuts; present(0); return follow(-1); };
        const Fade cut = dark_again();
        const float back = up[1];
        present(1);
        const Fade covered = follow(4);
        std::printf("    %s: the reflection's zenith from %.3f to %.3f, %d frames between them, %d after a cut (%.3f), %d with a cover from the sixth on\n", name, static_cast<double>(dark),
                    static_cast<double>(bright), faded.mixed, cut.mixed, static_cast<double>(back), covered.mixed);
        JAGE_CHECK(faded.done && faded.between && faded.rising && faded.mixed == static_cast<int>(rn::kEnvironmentFadeFrames) - 1 && std::fabs(bright - 0.6f) < 0.03f);
        JAGE_CHECK(cut.done && cut.between && cut.mixed == 0 && std::fabs(back - dark) < 0.01f);
        JAGE_CHECK(covered.done && covered.between && covered.mixed == 5);
    }
}

// A panorama sky: the longitude 0 at -z growing towards +x across u, the latitude down v; a half
// image is black behind or mirrored, a stereo image reads its left eye, a six-frame net reads the graphics APIs' faces
JAGE_TEST(environment, a_panorama_sky_renders_its_image) {
    rn::SkyboxMaterial sky = sky_of(rn::kPanoramaSky);
    JAGE_CHECK(near(sky.number("layout"), 0) && near(sky.number("span"), 360) && near(sky.number("stereo"), 0) && near(sky.color("tint")[1], 1));
    sky.floats["rotation"] = 90;
    SkyRig rig(true);
    if (!jage::test::require_graphics_device(rig.dev, "renderer")) return;
    if (!rig.renderer) { std::printf("    %s\n", rig.error.c_str()); JAGE_CHECK(false); return; }
    (void)rig.renderer->textures().add_rgba8("test/pano", 32, 16, labelled_image(32, 16, 0.5f), false);
    sky.textures["panorama"] = "test/pano";
    const float turn = sky.number("rotation");
    rig.renderer->bind_skybox(95, sky);
    rn::EnvironmentReadback env;
    JAGE_CHECK(rig.render(95, env));
    const float pi = 3.14159265f;
    // the content turned by `turn`: the direction d shows the content at longitude lon(d) - turn
    auto expect_u = [&](float lon_degrees, float span) { float u = 0.5f + (lon_degrees - turn) / span; return u - std::floor(u); };
    for (const float lon : {-60.0f, 0.0f, 45.0f, 100.0f}) {
        const float r = lon * pi / 180.0f, lat = 30.0f * pi / 180.0f;
        const std::array<float, 3> c = environment_texel(env, std::sin(r) * std::cos(lat), std::sin(lat), -std::cos(r) * std::cos(lat));
        std::printf("    longitude %.0f: u %.3f (%.3f), v %.3f\n", double(lon), double(c[0]), double(expect_u(lon, 360)), double(c[1]));
        JAGE_CHECK(std::abs(c[0] - expect_u(lon, 360)) < 0.03f && std::abs(c[1] - 1.0f / 3.0f) < 0.04f);
    }
    // a half image: black behind, then mirrored at the plane of the side directions
    rn::SkyboxMaterial half = sky;
    half.floats["span"] = 180;
    half.floats["rotation"] = 0;
    rig.renderer->bind_skybox(96, half);
    half.floats["mirror_back"] = 1;
    rig.renderer->bind_skybox(97, half);
    rn::EnvironmentReadback black, mirrored;
    JAGE_CHECK(rig.render(96, black) && rig.render(97, mirrored));
    const std::array<float, 3> front = environment_texel(black, std::sin(0.5f), 0, -std::cos(0.5f)), back = environment_texel(black, std::sin(0.5f), 0, std::cos(0.5f));
    const std::array<float, 3> mback = environment_texel(mirrored, std::sin(0.5f), 0, std::cos(0.5f));
    std::printf("    half: front u %.3f, back %.3f, mirrored back u %.3f\n", double(front[0]), double(back[2]), double(mback[0]));
    JAGE_CHECK(std::abs(front[0] - (0.5f + 0.5f / pi)) < 0.03f && back[2] < 0.01f && std::abs(mback[0] - front[0]) < 0.03f);
    // side by side: the left half
    rn::SkyboxMaterial stereo = sky;
    stereo.floats["stereo"] = 1;
    stereo.floats["rotation"] = 0;
    rig.renderer->bind_skybox(98, stereo);
    rn::EnvironmentReadback left;
    JAGE_CHECK(rig.render(98, left));
    const std::array<float, 3> l = environment_texel(left, std::sin(0.5f), 0, -std::cos(0.5f));
    JAGE_CHECK(std::abs(l[0] - 0.5f * (0.5f + 0.5f / (2 * pi))) < 0.03f);
    // a six-frame strip: frame k is the graphics APIs' face k, so JAGE's -z reads frame 4 and +x frame 0
    std::vector<std::uint8_t> strip(static_cast<std::size_t>(48 * 8 * 4));
    for (int y = 0; y < 8; ++y) for (int x = 0; x < 48; ++x) {
        const std::size_t o = static_cast<std::size_t>((y * 48 + x) * 4);
        strip[o] = static_cast<std::uint8_t>((x / 8) * 40); strip[o + 1] = 0; strip[o + 2] = 0; strip[o + 3] = 255;
    }
    (void)rig.renderer->textures().add_rgba8("test/strip", 48, 8, strip, false);
    rn::SkyboxMaterial net = sky;
    net.textures["panorama"] = "test/strip";
    net.floats["layout"] = 1;
    net.floats["rotation"] = 0;
    rig.renderer->bind_skybox(99, net);
    rn::EnvironmentReadback frames;
    JAGE_CHECK(rig.render(99, frames));
    const std::array<float, 3> minus_z = environment_texel(frames, 0, 0, -1), plus_x = environment_texel(frames, 1, 0, 0), plus_y = environment_texel(frames, 0, 1, 0);
    std::printf("    strip: -z %.3f, +x %.3f, +y %.3f\n", double(minus_z[0]), double(plus_x[0]), double(plus_y[0]));
    JAGE_CHECK(std::abs(minus_z[0] - 160 / 255.0f) < 0.02f && plus_x[0] < 0.02f && std::abs(plus_y[0] - 80 / 255.0f) < 0.02f);
}

// The sky is one triangle on the far plane for every camera: a perspective camera sees each pixel's own direction, an orthographic
// one its view axis in every pixel
JAGE_TEST(environment, the_sky_is_one_far_plane_triangle_for_every_camera) {
    SkyRig rig(true);
    if (!jage::test::require_graphics_device(rig.dev, "renderer")) return;
    if (!rig.renderer) { std::printf("    %s\n", rig.error.c_str()); JAGE_CHECK(false); return; }
    rn::SkyboxMaterial sky;
    sky.shader = std::string(rn::kFaceSky);
    static const std::array<std::uint8_t, 3> kFace[6] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 0}, {0, 255, 255}, {255, 0, 255}};
    const char* faces[6] = {"pos_x", "neg_x", "pos_y", "neg_y", "pos_z", "neg_z"};
    for (int i = 0; i < 6; ++i) {
        const std::string key = "test/solid-face-" + std::to_string(i);
        (void)rig.renderer->textures().add_rgba8(key, 4, 4, solid_image(4, 4, kFace[i]), false);
        sky.textures[faces[i]] = key;
    }
    rig.renderer->bind_skybox(100, sky);
    const jage::ecs::Entity cam = rig.camera;
    rn::Camera* c = rig.world.get<rn::Camera>(cam);
    c->fov = 100;
    rn::EnvironmentReadback env;
    JAGE_CHECK(rig.render(100, env));
    const rn::RenderSettings s = rn::test_scene_settings();
    auto pixel = [&](std::uint32_t x, std::uint32_t y) { const std::size_t o = (static_cast<std::size_t>(y) * s.width + x) * 4; return std::array<int, 3>{rig.img[o], rig.img[o + 1], rig.img[o + 2]}; };
    auto is = [](std::array<int, 3> p, std::array<std::uint8_t, 3> f) { for (std::size_t k = 0; k < 3; ++k) if ((f[k] > 128) != (p[k] > 128)) return false; return true; };
    // the camera looks along -z: the centre is the -z face, the top right corner (about 50 degrees right and 35 up) the +x face
    JAGE_CHECK(is(pixel(s.width / 2, s.height / 2), kFace[5]));
    JAGE_CHECK(is(pixel(s.width - 1, 0), kFace[0]));
    JAGE_CHECK(is(pixel(0, 0), kFace[1]));
    c = rig.world.get<rn::Camera>(cam);
    c->orthographic = true;
    rig.world.advance_tick();
    JAGE_CHECK(rig.renderer->render_to_image(rig.world, s, rig.img, rig.error));
    for (const auto& [x, y] : {std::pair{0u, 0u}, std::pair{s.width - 1, 0u}, std::pair{s.width / 2, s.height / 2}, std::pair{0u, s.height - 1}}) JAGE_CHECK(is(pixel(x, y), kFace[5]));
}

// The ambient probe reaches the shaders as camera constants on the frame that bakes it, equal to the bake's texels
JAGE_TEST(environment, ambient_probe_reaches_the_camera_constants_on_its_bake_frame) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    const rn::RenderSettings settings = rn::test_scene_settings();
    // a flat white ambient, then a flat red one: the frame that bakes the red already shades with it
    const jage::ecs::TypeId et[] = {jage::ecs::type_id<rn::Environment>()};
    const jage::ecs::Entity ee = world.create(et);
    rn::Environment* e = world.get<rn::Environment>(ee);
    e->ambient_mode = rn::AmbientMode::Flat;
    e->ambient_sky_color = {1, 1, 1, 1};
    world.advance_tick();
    std::vector<std::uint8_t> before, baked, next;
    JAGE_CHECK(renderer.render_to_image(world, settings, before, error) && renderer.stats().environment_baked);
    rn::EnvironmentReadback env;
    JAGE_CHECK(renderer.read_environment(env) && std::memcmp(renderer.ambient_probe().data(), &env.sh[0][0], sizeof env.sh) == 0);
    world.get<rn::Environment>(ee)->ambient_sky_color = {4, 0, 0, 1};
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, baked, error) && renderer.stats().environment_baked);
    JAGE_CHECK(renderer.read_environment(env) && std::memcmp(renderer.ambient_probe().data(), &env.sh[0][0], sizeof env.sh) == 0 && env.sh[0][3] > 1.0f);
    JAGE_CHECK(renderer.render_to_image(world, settings, next, error) && !renderer.stats().environment_baked);
    JAGE_CHECK(baked.size() == next.size() && baked.size() == before.size());
    int worst = 0;
    double redder = 0;
    for (std::size_t i = 0; i < baked.size(); ++i) {
        worst = std::max(worst, std::abs(int(baked[i]) - int(next[i])));
        if (i % 4 == 0) redder += (int(baked[i]) - int(before[i])) - (int(baked[i + 2]) - int(before[i + 2]));
    }
    redder /= static_cast<double>(baked.size() / 4);
    std::printf("    bake frame against the next: max %d; red over blue against the white ambient: %+.1f\n", worst, redder);
    JAGE_CHECK(worst == 0 && redder > 5.0);
    jage::jobs::stop();
}

// A sky baked after another gives the probe a fresh renderer bakes for it
JAGE_TEST(environment, a_sky_baked_after_another_gives_the_probe_of_a_first_bake) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::RenderSettings settings = shadow_floor_settings();
    settings.debug_view = 0;
    auto bake = [&](rn::Renderer& renderer, bool sun) {
        jage::ecs::World world;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        (void)world.create(cam_types);
        if (sun) {
            const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
            const jage::ecs::Entity light = world.create(light_types);
            world.get<jage::scene::Transform>(light)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
            rn::Light* l = world.get<rn::Light>(light);
            l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 3.0f); l->shadows = true;
        }
        world.advance_tick();
        std::vector<float> frame;
        std::string error;
        JAGE_CHECK(renderer.render_to_float(world, settings, frame, error) && renderer.stats().environment_baked);
        const auto p = renderer.ambient_probe();
        return std::vector<float>(p.begin(), p.end());
    };
    std::vector<float> first, again;
    for (const bool after_sun : {false, true}) {
        rn::Renderer renderer(*dev);
        std::string error;
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        if (after_sun) (void)bake(renderer, true);
        (after_sun ? again : first) = bake(renderer, false);
    }
    std::printf("    constant terms: first %.4f %.4f %.4f, after a sun %.4f %.4f %.4f\n", static_cast<double>(first[3]), static_cast<double>(first[7]), static_cast<double>(first[11]), static_cast<double>(again[3]), static_cast<double>(again[7]), static_cast<double>(again[11]));
    JAGE_CHECK(first == again);
    jage::jobs::stop();
}

// A material with _DepthNormals off stays out of the depth-normals prepass and still draws forward
JAGE_TEST(aogpu, a_material_that_left_the_depth_normals_prepass_draws_forward_only) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    {
        rn::Renderer renderer(*dev);
        std::string error;
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        jage::ecs::World world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
        rn::RenderSettings settings = rn::test_scene_settings();
        settings.msaa = 1;
        renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(rn::AmbientOcclusionSettings{}));
        // every opaque Lit renderer gets a copy of its material: the copies draw in the prepass as their sources did
        std::vector<std::uint64_t> copies;
        for (const jage::ecs::Entity e : ts.entities) {
            if (world.get<rn::MeshRenderer>(e) == nullptr) continue;
            const std::uint64_t id = renderer.instance_material(world, e);
            if (id != 0 && renderer.runtime_material(id)->shader() == "Lit") copies.push_back(id);
        }
        std::vector<std::uint8_t> in, out;
        JAGE_CHECK(!copies.empty() && renderer.render_to_image(world, settings, in, error) && renderer.stats().depth_normals);
        const std::uint32_t draws_in = renderer.stats().depth_normals_draws, forward = renderer.stats().draws;
        for (const std::uint64_t id : copies) JAGE_CHECK(renderer.runtime_material(id)->set_float("_DepthNormals", 0));
        JAGE_CHECK(renderer.render_to_image(world, settings, out, error) && renderer.stats().depth_normals);
        const std::uint32_t draws_out = renderer.stats().depth_normals_draws;
        std::printf("    prepass draws %u with the materials in, %u with %zu materials out; forward draws %u and %u\n", draws_in, draws_out, copies.size(), forward, renderer.stats().draws);
        JAGE_CHECK(draws_in > 0 && draws_out < draws_in && renderer.stats().draws == forward);
        for (const std::uint64_t id : copies) JAGE_CHECK((renderer.materials().record(renderer.bound_material(id))->features & rn::GpuMaterial::kFeatureNoDepthNormals) != 0);
    }
    jage::jobs::stop();
}

namespace {
// The device a test renders on, counting the CPU's waits for the GPU.
class WaitCountingDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    WaitCountingDevice(std::unique_ptr<jage::rhi::Device> inner, const jage::rhi::Device& real) : ForwardingDevice(std::move(inner), "wait-counting"), real_(real) {}
    const jage::rhi::Capabilities& capabilities() const noexcept override { return real_.capabilities(); }
    void wait(jage::rhi::QueueType q, std::uint64_t v) override { ++waits; ForwardingDevice::wait(q, v); }
    int waits = 0;

private:
    const jage::rhi::Device& real_;
};
}  // namespace

namespace {
// A device with a Mali GPU's sample counts (1, 4 and 8, no 2) that notes every multisampled texture and pipeline.
class MaliSamplesDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    MaliSamplesDevice(std::unique_ptr<jage::rhi::Device> inner, jage::rhi::Capabilities caps) : ForwardingDevice(std::move(inner), "mali-samples"), caps_(std::move(caps)) { caps_.sample_counts = 1u | 4u | 8u; }
    const jage::rhi::Capabilities& capabilities() const noexcept override { return caps_; }
    jage::rhi::TextureHandle create_texture(const jage::rhi::TextureDesc& d, std::span<const std::uint8_t> i) override { if (d.samples > 1) seen |= d.samples; return ForwardingDevice::create_texture(d, i); }
    jage::rhi::PipelineHandle create_graphics_pipeline(const jage::rhi::GraphicsPipelineDesc& d) override { if (d.samples > 1) seen |= d.samples; return ForwardingDevice::create_graphics_pipeline(d); }
    std::uint32_t seen = 0;

private:
    jage::rhi::Capabilities caps_;
};
}  // namespace

// An MSAA 2 camera on a device without 2-sample targets draws its frame at 4 samples and never asks for 2 (the test scene has no decals).
JAGE_TEST(scene, an_msaa_2_camera_draws_at_4_samples_on_a_device_without_2) {
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(native, "renderer")) return;
    const jage::rhi::Capabilities caps = native->capabilities();
    MaliSamplesDevice dev(std::move(native), caps);
    {
        rn::Renderer renderer(dev);
        std::string error;
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        jage::ecs::World world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
        rn::RenderSettings settings = rn::test_scene_settings();
        settings.msaa = 2;
        std::vector<std::uint8_t> pixels;
        JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
        std::printf("    sample counts made: 0x%x\n", dev.seen);
        JAGE_CHECK((dev.seen & 4u) != 0 && (dev.seen & 2u) == 0);
    }
    dev.wait_idle();
}

namespace {
// Notes the sample count of every forward material pipeline (`renderer-<shader>`) the renderer makes.
class ForwardSamplesDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    ForwardSamplesDevice(std::unique_ptr<jage::rhi::Device> inner, jage::rhi::Capabilities caps) : ForwardingDevice(std::move(inner), "forward-samples"), caps_(std::move(caps)) {}
    const jage::rhi::Capabilities& capabilities() const noexcept override { return caps_; }
    jage::rhi::PipelineHandle create_graphics_pipeline(const jage::rhi::GraphicsPipelineDesc& d) override {
        static constexpr std::string_view kOwnNames[] = {"renderer-skinn", "renderer-depth-normals", "renderer-shadow", "renderer-skybox", "renderer-decal", "renderer-cluster"};
        const bool own = std::any_of(std::begin(kOwnNames), std::end(kOwnNames), [&](std::string_view n) { return d.name.starts_with(n); });
        if (d.name.starts_with("renderer-") && !own) made.push_back(d.samples);
        return ForwardingDevice::create_graphics_pipeline(d);
    }
    std::vector<std::uint32_t> made;

private:
    jage::rhi::Capabilities caps_;
};
}  // namespace

// A camera at 2 or 8 samples and then one at 1 (a reflection probe's capture) draw with pipelines of their own counts: the
// renderer's pipeline key holds the sample count, not whether it is 4.
JAGE_TEST(scene, cameras_of_one_and_of_two_or_eight_samples_draw_with_their_own_pipelines) {
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(native, "renderer")) return;
    const jage::rhi::Capabilities caps = native->capabilities();
    const std::uint32_t many = (caps.sample_counts & 2u) != 0 ? 2u : (caps.sample_counts & 8u) != 0 ? 8u : 0u;
    if (many == 0) { std::printf("    the device has neither 2 nor 8 samples: skipped\n"); return; }
    ForwardSamplesDevice dev(std::move(native), caps);
    {
        rn::Renderer renderer(dev);
        std::string error;
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        jage::ecs::World world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
        rn::RenderSettings settings = rn::test_scene_settings();
        std::vector<std::uint8_t> pixels;
        settings.msaa = many;
        JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
        const std::size_t at_many = dev.made.size();
        settings.msaa = 1;
        JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
        const std::size_t at_one = dev.made.size() - at_many;
        std::printf("    forward pipelines: %zu at %u samples, then %zu at 1\n", at_many, many, at_one);
        JAGE_CHECK(at_many > 0 && at_one > 0);
        for (std::size_t i = 0; i < dev.made.size(); ++i) JAGE_CHECK(dev.made[i] == (i < at_many ? many : 1u));
    }
    dev.wait_idle();
}

namespace {
// A device that answers read-backs as the WebGPU device does: map() of a Readback buffer is a CPU copy that a ticket fills `polls` polls after it was asked.
class LateReadbackDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    LateReadbackDevice(std::unique_ptr<jage::rhi::Device> inner, const jage::rhi::Device& real, int polls) : ForwardingDevice(std::move(inner), "late-readback"), real_(real), polls_(polls) {}
    using ForwardingDevice::destroy;
    const jage::rhi::Capabilities& capabilities() const noexcept override { return real_.capabilities(); }
    jage::rhi::BufferHandle create_buffer(const jage::rhi::BufferDesc& d, std::span<const std::uint8_t> i) override {
        const jage::rhi::BufferHandle h = ForwardingDevice::create_buffer(d, i);
        if (h.valid() && d.memory == jage::rhi::MemoryKind::Readback) copies_[key(h)].assign(static_cast<std::size_t>(d.size), 0);
        return h;
    }
    void destroy(jage::rhi::BufferHandle h) override {
        copies_.erase(key(h));
        for (const Asked& a : asked_) if (a.buffer == h) ready_.insert(a.ticket);
        std::erase_if(asked_, [&](const Asked& a) { return a.buffer == h; });
        ForwardingDevice::destroy(h);
    }
    void* map(jage::rhi::BufferHandle h) override { const auto it = copies_.find(key(h)); return it != copies_.end() ? it->second.data() : ForwardingDevice::map(h); }
    void unmap(jage::rhi::BufferHandle h) override { if (!copies_.contains(key(h))) ForwardingDevice::unmap(h); }
    jage::rhi::ReadbackTicket request_readback(jage::rhi::BufferHandle h) override { asked_.push_back({h, ++next_, polls_}); return {next_}; }
    bool readback_ready(jage::rhi::ReadbackTicket t) const noexcept override { return t.valid() && ready_.contains(t.value); }
    void poll_completions() override {
        ForwardingDevice::wait_idle();
        for (Asked& a : asked_) {
            if (--a.polls > 0) continue;
            std::vector<std::uint8_t>& copy = copies_[key(a.buffer)];
            if (const void* p = ForwardingDevice::map(a.buffer); p != nullptr) std::memcpy(copy.data(), p, copy.size());
            ForwardingDevice::unmap(a.buffer);
            ready_.insert(a.ticket);
        }
        std::erase_if(asked_, [](const Asked& a) { return a.polls <= 0; });
    }

private:
    struct Asked { jage::rhi::BufferHandle buffer; std::uint64_t ticket = 0; int polls = 0; };
    static std::uint64_t key(jage::rhi::BufferHandle h) noexcept { return (static_cast<std::uint64_t>(h.generation) << 32) | h.index; }
    const jage::rhi::Device& real_;
    int polls_ = 0;
    std::uint64_t next_ = 0;
    std::unordered_map<std::uint64_t, std::vector<std::uint8_t>> copies_;
    std::vector<Asked> asked_;
    std::unordered_set<std::uint64_t> ready_;
};

struct LateRun {
    std::vector<std::uint8_t> image;  // the first frame drawn with the ambient probe in
    std::array<float, 28> probe{};
    std::uint64_t visible = 0, drawn = 0, triangles = 0, casters = 0;  // the GPU cull stage's counts after the last frame
    int first_valid = -1;
};

// The test scene on the GPU cull stage for eight frames through start_render_to_image and finish_render_to_image, polling the device between.
bool run_late_frames(jage::rhi::Device& dev, LateRun& out, std::string& error) {
    rn::Renderer renderer(dev);
    if (!init_renderer(renderer, error)) return false;
    jage::ecs::World world;
    rn::TestScene ts;
    if (!rn::build_test_scene(renderer, world, ts, error)) return false;
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.cull_stage = rn::CullStage::Gpu;
    for (int f = 0; f < 8; ++f) {
        rn::Renderer::ImageRun run;
        if (!renderer.start_render_to_image(world, settings, run, error)) return false;
        const bool pending = renderer.stats().ambient_probe_pending;
        for (int polls = 0; polls < 16 && !dev.readback_ready(run.ticket); ++polls) dev.poll_completions();
        std::vector<std::uint8_t> image;
        if (!renderer.finish_render_to_image(run, image, error)) return false;
        if (!pending && out.first_valid < 0) { out.first_valid = f; out.image = std::move(image); }
    }
    std::memcpy(out.probe.data(), renderer.ambient_probe().data(), sizeof(float) * 28);
    const rn::RenderStats& st = renderer.stats();
    out.visible = st.visible; out.drawn = st.drawn_instances; out.triangles = st.triangles; out.casters = st.shadow_casters;
    dev.wait_idle();
    return true;
}
}  // namespace

// A device that answers read-backs frames later (the WebGPU device's way) gets the ambient probe and the GPU cull counts a device answering at once gets
JAGE_TEST(environment, a_device_answering_read_backs_later_gets_the_ambient_probe_and_the_cull_counts) {
    if (!jage::jobs::started()) jage::jobs::start();
    LateRun now, later;
    std::string error;
    {
        std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("renderer-tests", true);
        if (!jage::test::require_graphics_device(native, "renderer")) return;
        JAGE_CHECK(run_late_frames(*native, now, error));
    }
    {
        std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("renderer-tests", true);
        if (!jage::test::require_graphics_device(native, "renderer")) return;
        const jage::rhi::Device& real = *native;
        LateReadbackDevice dev(std::move(native), real, 2);
        JAGE_CHECK(run_late_frames(dev, later, error));
    }
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    std::printf("    first frame with the probe: %d at once, %d later; probe L0 red %.4f and %.4f; triangles %llu and %llu, visible %llu and %llu\n", now.first_valid, later.first_valid, static_cast<double>(now.probe[3]), static_cast<double>(later.probe[3]),
                static_cast<unsigned long long>(now.triangles), static_cast<unsigned long long>(later.triangles), static_cast<unsigned long long>(now.visible), static_cast<unsigned long long>(later.visible));
    JAGE_CHECK(now.first_valid == 0 && later.first_valid >= 1);
    JAGE_CHECK(now.probe[3] > 0.0f && std::memcmp(now.probe.data(), later.probe.data(), sizeof(float) * 28) == 0);
    JAGE_CHECK(!now.image.empty() && later.image.size() == now.image.size() && jage::rhi::compare_reference(later.image, now.image, 4) == 0);
    JAGE_CHECK(now.triangles > 0 && now.visible > 0);
    JAGE_CHECK(later.visible == now.visible && later.drawn == now.drawn && later.triangles == now.triangles && later.casters == now.casters);
}

// A host that presents frames: an environment change records a frame's work a frame, switches whole frames_in_flight frames after its last pass and never waits for the GPU
JAGE_TEST(environment, an_amortised_bake_switches_whole_after_its_stages_without_a_wait) {
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(native, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::rhi::Device& real = *native;
    WaitCountingDevice dev(std::move(native), real);
    {
        rn::Renderer renderer(dev);
        std::string error;
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        jage::ecs::World world;
        rn::CameraTargetScene cs;  // a camera with a target texture and a clear colour of its own renders inside every frame, and on request between the frames
        JAGE_CHECK(rn::build_camera_target_scene(renderer, world, cs, error));
        rn::RenderSettings settings = rn::test_scene_settings();
        settings.environment_amortised = true;
        const jage::ecs::TypeId et[] = {jage::ecs::type_id<rn::Environment>()};
        const jage::ecs::Entity ee = world.create(et);
        world.get<rn::Environment>(ee)->ambient_mode = rn::AmbientMode::Flat;
        world.get<rn::Environment>(ee)->ambient_sky_color = {1, 1, 1, 1};
        world.advance_tick();
        auto set_red = [&](bool red) {
            world.get<rn::Environment>(ee)->ambient_sky_color = red ? jage::schema::Color{4, 0, 0, 1} : jage::schema::Color{1, 1, 1, 1};
            world.advance_tick();
        };
        auto probe = [&] { const auto p = renderer.ambient_probe(); return std::vector<float>(p.begin(), p.end()); };
        auto camera_render = [&] {
            dev.begin_frame();  // the caller owns the device frame
            const bool ok = renderer.render_camera(world, cs.target_camera, settings);
            dev.end_frame();
            return ok;
        };
        // the first bakes are whole and at once, the frame camera's last; a frame without a change gives the waits of a frame
        std::vector<std::uint8_t> white, idle, frame, switched, at_once;
        JAGE_CHECK(renderer.render_to_image(world, settings, frame, error) && renderer.stats().environment_baked);
        JAGE_CHECK(renderer.render_to_image(world, settings, white, error) && !renderer.stats().environment_baked);
        const std::vector<float> white_probe = probe();
        int before = dev.waits;
        JAGE_CHECK(renderer.render_to_image(world, settings, idle, error) && !renderer.stats().environment_baked && idle == white);
        const int frame_waits = dev.waits - before;
        before = dev.waits;
        JAGE_CHECK(camera_render() && !renderer.stats().environment_baked);
        const int camera_waits = dev.waits - before;
        // the change: a frame's work a frame, the old environment whole until the switch
        set_red(true);
        const std::uint32_t fif = std::max(1u, dev.frames_in_flight());
        std::uint32_t lag = 0, bake_frames = 0, passes = 0;
        std::uint64_t most = 0, work = 0;
        bool staged = true, held = true, no_wait = true;
        for (std::uint32_t after = 0, left = 1; (left != 0 || after + 1 < fif) && lag < 256; ++lag) {
            before = dev.waits;
            JAGE_CHECK(renderer.render_to_image(world, settings, frame, error));
            const rn::RenderStats st = renderer.stats();
            // every frame until the last pass records some of the bake, within a frame's work, which counts every texel its passes write
            staged = staged && st.environment_baked == (left != 0) && !st.environment_switched && st.environment_bake_started == (lag == 0);
            staged = staged && st.environment_bake_work <= rn::kEnvironmentFrameWork && st.environment_bake_texels <= st.environment_bake_work;
            bake_frames += st.environment_baked ? 1 : 0;
            after += st.environment_baked ? 0 : 1;
            most = std::max(most, st.environment_bake_work);
            work += st.environment_bake_work;
            passes += st.environment_bake_passes;
            left = st.environment_bake_left;
            held = held && probe() == white_probe && frame == white;
            no_wait = no_wait && dev.waits - before == frame_waits;
            // Camera.Render between the frames: no part, no switch, no frame counted, so the switch stays frames_in_flight frames behind the copy
            for (int k = 0; k < 2; ++k) {
                before = dev.waits;
                JAGE_CHECK(camera_render());
                staged = staged && !renderer.stats().environment_baked && !renderer.stats().environment_switched;
                held = held && probe() == white_probe;
                no_wait = no_wait && dev.waits - before == camera_waits;
            }
        }
        JAGE_CHECK(staged && held && no_wait);
        // the default reflection of 128 texels: more frames than the bake has kinds of passes, none over a frame's work
        JAGE_CHECK(bake_frames > 3 && lag == bake_frames + fif - 1 && most <= rn::kEnvironmentFrameWork && work > 3 * rn::kEnvironmentFrameWork);
        before = dev.waits;
        JAGE_CHECK(renderer.render_to_image(world, settings, switched, error) && renderer.stats().environment_switched && !renderer.stats().environment_baked);
        JAGE_CHECK(dev.waits - before == frame_waits && switched != white);
        const std::vector<float> switched_probe = probe();
        rn::EnvironmentReadback spread, whole;
        JAGE_CHECK(renderer.read_environment(spread));
        // the same change at once waits and leaves the same probe and the same reflection atlas for the frame camera
        settings.environment_amortised = false;
        set_red(false);
        JAGE_CHECK(renderer.render_to_image(world, settings, frame, error) && renderer.stats().environment_baked && probe() == white_probe);
        set_red(true);
        before = dev.waits;
        JAGE_CHECK(renderer.render_to_image(world, settings, at_once, error) && renderer.stats().environment_baked);
        JAGE_CHECK(dev.waits - before > frame_waits);
        JAGE_CHECK(renderer.read_environment(whole) && whole.atlas == spread.atlas && std::memcmp(whole.sh, spread.sh, sizeof whole.sh) == 0);
        JAGE_CHECK(probe() == switched_probe && switched_probe != white_probe);
        std::printf("    %u frames from the change to the switch, %d wait(s) a frame; the bake in %u frames and %u passes, work %llu, most in a frame %llu of %llu\n", lag, frame_waits,
                    bake_frames, passes, static_cast<unsigned long long>(work), static_cast<unsigned long long>(most), static_cast<unsigned long long>(rn::kEnvironmentFrameWork));
    }
    jage::jobs::stop();
}

namespace {
// A device whose GPU a test holds: nothing submitted after `hold` counts as completed until `release`. It counts the waits for such work.
class HeldGpuDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    HeldGpuDevice(std::unique_ptr<jage::rhi::Device> inner, const jage::rhi::Device& real) : ForwardingDevice(std::move(inner), "held-gpu"), real_(real) {}
    const jage::rhi::Capabilities& capabilities() const noexcept override { return real_.capabilities(); }
    std::uint64_t completed_value(jage::rhi::QueueType q) const noexcept override { return std::min(ForwardingDevice::completed_value(q), held_ ? at_[static_cast<std::size_t>(q)] : ~std::uint64_t{0}); }
    void wait(jage::rhi::QueueType q, std::uint64_t v) override { waits += held_ && v > at_[static_cast<std::size_t>(q)] ? 1 : 0; ForwardingDevice::wait(q, v); }
    void hold() {
        ForwardingDevice::wait_idle();
        for (std::size_t q = 0; q < at_.size(); ++q) at_[q] = ForwardingDevice::completed_value(static_cast<jage::rhi::QueueType>(q));
        held_ = true;
    }
    void release() { held_ = false; ForwardingDevice::wait_idle(); }
    int waits = 0;

private:
    const jage::rhi::Device& real_;
    std::array<std::uint64_t, 3> at_{};
    bool held_ = false;
};

// Draws nothing and counts how often the renderer let go of what the frames before left.
class HistoryCount final : public rn::RendererFeature {
public:
    explicit HistoryCount(int& resets) : resets_(resets) {}
    std::string_view name() const noexcept override { return "history-count"; }
    rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRenderingOpaques; }
    bool requires_motion_depth() const noexcept override { return false; }
    bool writes_camera_color() const noexcept override { return false; }
    void reset_history() noexcept override { ++resets_; }
    void record(rn::FeatureFrame&) override {}

private:
    int& resets_;
};
}  // namespace

// Bug: the first bake and every change of the environment held the window's thread until the GPU had baked the ambient probe (18 ms)
JAGE_TEST(environment, no_frame_beside_the_gpu_waits_for_a_bakes_probe_and_the_last_change_is_shown_whole) {
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(native, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::rhi::Device& real = *native;
    HeldGpuDevice dev(std::move(native), real);
    {
        rn::Renderer renderer(dev);
        std::string error;
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        int resets = 0;
        renderer.add_feature(std::make_unique<HistoryCount>(resets));
        jage::ecs::World world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
        const rn::RenderSettings at_once = rn::test_scene_settings();
        rn::RenderSettings beside = at_once;
        beside.environment_beside = true;
        const jage::ecs::TypeId et[] = {jage::ecs::type_id<rn::Environment>()};
        const jage::ecs::Entity ee = world.create(et);
        world.get<rn::Environment>(ee)->ambient_mode = rn::AmbientMode::Flat;
        const auto light = [&](float r, float g, float b) {
            world.get<rn::Environment>(ee)->ambient_sky_color = {r, g, b, 1};
            world.advance_tick();
        };
        jage::rendergraph::Graph graph(dev);
        const auto frame = [&] {
            dev.begin_frame();
            graph.begin();
            JAGE_CHECK(renderer.render_frame(world, graph, beside).valid() && graph.compile());
            graph.execute();
            dev.end_frame();
        };
        // the probe's constant terms are the flat colour
        const auto lit = [&](float r, float g, float b) {
            const auto p = renderer.ambient_probe();
            return std::fabs(p[3] - r) < 0.02f * (1 + r) && std::fabs(p[7] - g) < 0.02f * (1 + g) && std::fabs(p[11] - b) < 0.02f * (1 + b);
        };
        const auto in = [&] { return renderer.environment_shown() == renderer.environment_change() && !renderer.environment_comes(); };
        // the first bake: no frame has a probe before the GPU is past it, each says so
        light(1, 1, 1);
        dev.hold();
        bool said = true;
        for (int i = 0; i < 4; ++i) { frame(); said = said && renderer.first_environment_comes() && renderer.stats().ambient_probe_pending && lit(0, 0, 0); }
        JAGE_CHECK(said && dev.waits == 0);
        const int unlit_resets = resets;
        dev.release();
        frame();
        JAGE_CHECK(in() && lit(1, 1, 1) && resets == unlit_resets + 1);  // no history and no exposure of the frames without light
        // a value dragged on while a bake is in flight: the frames keep the environment they had, probe and reflection of one bake
        const rn::EnvironmentReadback before = [&] { rn::EnvironmentReadback e; JAGE_CHECK(renderer.read_environment(e)); return e; }();
        dev.hold();
        bool kept = true;
        for (int i = 0; i < 4; ++i) {
            light(4, static_cast<float>(i), 0);
            frame();
            kept = kept && lit(1, 1, 1) && renderer.environment_comes() && !renderer.first_environment_comes() && !renderer.stats().environment_switched;
        }
        JAGE_CHECK(kept && dev.waits == 0);
        dev.release();
        rn::EnvironmentReadback still;
        JAGE_CHECK(renderer.read_environment(still) && still.atlas == before.atlas);
        frame();  // the first of the four, and the newest begins
        JAGE_CHECK(lit(4, 0, 0) && renderer.stats().environment_switched && renderer.environment_comes());
        dev.wait_idle();
        frame();
        JAGE_CHECK(in() && lit(4, 3, 0) && resets == unlit_resets + 1);
        // a frame whose pixels are read holds the newest environment itself, also over a bake in flight
        std::vector<std::uint8_t> whole, after, fresh;
        light(0, 2, 5);
        dev.hold();
        frame();
        JAGE_CHECK(renderer.environment_comes() && lit(4, 3, 0));
        const int beside_waits = dev.waits;
        light(0, 0, 3);
        JAGE_CHECK(renderer.render_to_image(world, at_once, whole, error) && in() && lit(0, 0, 3));
        dev.release();
        light(2, 2, 0);
        frame();
        dev.wait_idle();
        frame();
        light(0, 0, 3);
        frame();
        dev.wait_idle();
        frame();
        JAGE_CHECK(in() && renderer.render_to_image(world, at_once, after, error) && !renderer.stats().environment_baked && after == whole);
        rn::EnvironmentReadback own, other;
        JAGE_CHECK(renderer.read_environment(own));
        // the picture and the reflection of a renderer that only ever waited
        rn::Renderer waited(dev);
        JAGE_CHECK(init_renderer(waited, error));
        jage::ecs::World second;
        rn::TestScene second_scene;
        JAGE_CHECK(rn::build_test_scene(waited, second, second_scene, error));
        const jage::ecs::Entity se = second.create(et);
        second.get<rn::Environment>(se)->ambient_mode = rn::AmbientMode::Flat;
        second.get<rn::Environment>(se)->ambient_sky_color = {0, 0, 3, 1};
        second.advance_tick();
        JAGE_CHECK(waited.render_to_image(second, at_once, fresh, error) && waited.read_environment(other) && other.atlas == own.atlas && std::memcmp(other.sh, own.sh, sizeof own.sh) == 0);
        JAGE_CHECK(beside_waits == 0 && fresh.size() == whole.size() && jage::rhi::compare_reference(fresh, whole, 4) == 0);
        std::printf("    %d waits for work the GPU had not done in the frames beside it, %d in all\n", beside_waits, dev.waits);
        dev.wait_idle();
    }
    jage::jobs::stop();
}

// A bake spread over frames keeps the ambient inputs of the frame it started in: its probe, two frames later, is not the next setting's
JAGE_TEST(environment, an_amortised_bake_keeps_the_ambient_inputs_of_its_first_stage) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    {
        rn::Renderer renderer(*dev);
        std::string error;
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        jage::ecs::World world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
        rn::RenderSettings settings = rn::test_scene_settings();
        const jage::ecs::TypeId et[] = {jage::ecs::type_id<rn::Environment>()};
        const jage::ecs::Entity ee = world.create(et);
        world.get<rn::Environment>(ee)->ambient_mode = rn::AmbientMode::Flat;
        auto ambient = [&](const jage::schema::Color& c) { world.get<rn::Environment>(ee)->ambient_sky_color = c; world.advance_tick(); };
        auto probe = [&] { const auto p = renderer.ambient_probe(); return std::vector<float>(p.begin(), p.end()); };
        const jage::schema::Color white{1, 1, 1, 1}, red{4, 0, 0, 1}, blue{0, 0, 4, 1};
        std::vector<std::uint8_t> frame;
        // each colour baked at once: its probe
        ambient(red);
        JAGE_CHECK(renderer.render_to_image(world, settings, frame, error));
        const std::vector<float> red_probe = probe();
        ambient(blue);
        JAGE_CHECK(renderer.render_to_image(world, settings, frame, error));
        const std::vector<float> blue_probe = probe();
        ambient(white);
        JAGE_CHECK(renderer.render_to_image(world, settings, frame, error) && red_probe != blue_probe);
        // red starts a bake and blue arrives a frame later: the switch brings red, the one after it blue
        settings.environment_amortised = true;
        ambient(red);
        JAGE_CHECK(renderer.render_to_image(world, settings, frame, error));
        ambient(blue);
        std::uint32_t lag = 1;
        for (; lag < 256 && renderer.render_to_image(world, settings, frame, error) && !renderer.stats().environment_switched; ++lag) {}
        JAGE_CHECK(lag > 1 && lag < 256 && renderer.stats().environment_switched && probe() == red_probe);
        for (std::uint32_t f = 1; f < lag; ++f) JAGE_CHECK(renderer.render_to_image(world, settings, frame, error) && !renderer.stats().environment_switched && probe() == red_probe);
        JAGE_CHECK(renderer.render_to_image(world, settings, frame, error) && renderer.stats().environment_switched && probe() == blue_probe);
    }
    jage::jobs::stop();
}

// The bands of a spread bake hold the texels of the bake at once: a textured sky at a reflection of 256, whose raster, scale blocks, sky mips and chain are all cut
JAGE_TEST(environment, a_spread_bake_of_a_textured_sky_has_the_texels_of_the_bake_at_once) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    {
        rn::Renderer renderer(*dev);
        std::string error;
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        jage::ecs::World world;
        (void)light_reference_scene(world);
        rn::RenderSettings settings = rn::test_scene_settings();
        const jage::ecs::TypeId et[] = {jage::ecs::type_id<rn::Environment>()};
        const jage::ecs::Entity ee = world.create(et);
        world.get<rn::Environment>(ee)->reflection_resolution = 256;
        world.get<rn::Environment>(ee)->ambient_mode = rn::AmbientMode::Skybox;
        // two six-sided skies: each face a gradient across u and v, the second one's turned and brighter
        const char* props[6] = {"pos_x", "neg_x", "pos_y", "neg_y", "pos_z", "neg_z"};
        rn::SkyboxMaterial first, second;
        first.shader = second.shader = std::string(rn::kFaceSky);
        for (int i = 0; i < 6; ++i) {
            std::vector<std::uint8_t> a(16 * 16 * 4), b(16 * 16 * 4);
            for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
                const std::size_t o = static_cast<std::size_t>((y * 16 + x) * 4);
                a[o] = static_cast<std::uint8_t>(x * 16 + 8); a[o + 1] = static_cast<std::uint8_t>(y * 16 + 8); a[o + 2] = static_cast<std::uint8_t>(40 * i + 20); a[o + 3] = 255;
                b[o] = static_cast<std::uint8_t>(255 - y * 12); b[o + 1] = static_cast<std::uint8_t>(40 * i + 30); b[o + 2] = static_cast<std::uint8_t>(255 - x * 12); b[o + 3] = 255;
            }
            (void)renderer.textures().add_rgba8("test/band-a-" + std::to_string(i), 16, 16, a, false);
            (void)renderer.textures().add_rgba8("test/band-b-" + std::to_string(i), 16, 16, b, false);
            first.textures[props[i]] = "test/band-a-" + std::to_string(i);
            second.textures[props[i]] = "test/band-b-" + std::to_string(i);
        }
        renderer.bind_skybox(91, first);
        renderer.bind_skybox(92, second);
        std::vector<std::uint8_t> img;
        auto sky = [&](std::uint64_t id) { world.get<rn::Environment>(ee)->skybox.id = id; world.advance_tick(); };
        auto same = [](const rn::EnvironmentReadback& a, const rn::EnvironmentReadback& b) { return a.atlas == b.atlas && std::memcmp(a.sh, b.sh, sizeof a.sh) == 0; };
        // each sky baked at once
        rn::EnvironmentReadback whole_first, whole_second, spread, again;
        sky(92);
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.stats().environment_baked && renderer.read_environment(whole_second));
        const std::uint32_t whole_passes = renderer.stats().environment_bake_passes;
        sky(91);
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.stats().environment_baked && renderer.read_environment(whole_first));
        JAGE_CHECK(!same(whole_first, whole_second));
        // the second sky spread over frames: every frame within a frame's work, the switch with the texels of the bake at once
        settings.environment_amortised = true;
        sky(92);
        std::uint32_t frames = 0, passes = 0;
        bool within = true;
        for (; frames < 1024 && renderer.render_to_image(world, settings, img, error) && !renderer.stats().environment_switched; ++frames) {
            within = within && renderer.stats().environment_bake_work <= rn::kEnvironmentFrameWork && renderer.stats().environment_bake_texels <= renderer.stats().environment_bake_work;
            passes += renderer.stats().environment_bake_passes;
        }
        // the bake at once records the same bands in its one frame
        JAGE_CHECK(within && frames < 1024 && frames > 3 && passes == whole_passes && renderer.read_environment(spread));
        JAGE_CHECK(same(spread, whole_second));
        // the first sky starts a bake and the second comes back under its raster: the raster starts again, and the switch holds the second sky alone
        sky(91);
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.stats().environment_bake_started);
        sky(92);
        std::uint32_t starts = 0, to_switch = 1;
        for (; to_switch < 1024 && renderer.render_to_image(world, settings, img, error) && !renderer.stats().environment_switched; ++to_switch) starts += renderer.stats().environment_bake_started ? 1 : 0;
        JAGE_CHECK(starts == 1 && to_switch < 1024 && renderer.read_environment(again) && same(again, whole_second));
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && !renderer.stats().environment_baked);
        std::printf("    reflection 256: %u passes at once, %u spread over %u frames; a sky that changed under the raster switched %u frames after it\n", whole_passes, passes, frames, to_switch - 1);
    }
    jage::jobs::stop();
}

// A bake at once at a reflection of 1024 and of 2048 fails no command buffer and has the texels of the spread bake
JAGE_TEST(environment, a_bake_at_once_of_a_large_reflection_fails_no_command_buffer) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    {
        rn::Renderer renderer(*dev);
        std::string error;
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        jage::ecs::World world;
        (void)light_reference_scene(world);
        rn::RenderSettings settings = rn::test_scene_settings();
        const jage::ecs::TypeId et[] = {jage::ecs::type_id<rn::Environment>()};
        const jage::ecs::Entity ee = world.create(et);
        world.get<rn::Environment>(ee)->ambient_mode = rn::AmbientMode::Skybox;
        const char* props[6] = {"pos_x", "neg_x", "pos_y", "neg_y", "pos_z", "neg_z"};
        rn::SkyboxMaterial first, second;
        first.shader = second.shader = std::string(rn::kFaceSky);
        for (int i = 0; i < 6; ++i) {
            std::vector<std::uint8_t> a(16 * 16 * 4), b(16 * 16 * 4);
            for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
                const std::size_t o = static_cast<std::size_t>((y * 16 + x) * 4);
                a[o] = static_cast<std::uint8_t>(x * 16 + 8); a[o + 1] = static_cast<std::uint8_t>(y * 16 + 8); a[o + 2] = static_cast<std::uint8_t>(40 * i + 20); a[o + 3] = 255;
                b[o] = static_cast<std::uint8_t>(255 - y * 12); b[o + 1] = static_cast<std::uint8_t>(40 * i + 30); b[o + 2] = static_cast<std::uint8_t>(255 - x * 12); b[o + 3] = 255;
            }
            (void)renderer.textures().add_rgba8("test/large-a-" + std::to_string(i), 16, 16, a, false);
            (void)renderer.textures().add_rgba8("test/large-b-" + std::to_string(i), 16, 16, b, false);
            first.textures[props[i]] = "test/large-a-" + std::to_string(i);
            second.textures[props[i]] = "test/large-b-" + std::to_string(i);
        }
        renderer.bind_skybox(93, first);
        renderer.bind_skybox(94, second);
        std::vector<std::uint8_t> img;
        auto sky = [&](std::uint64_t id) { world.get<rn::Environment>(ee)->skybox.id = id; world.advance_tick(); };
        auto same = [](const rn::EnvironmentReadback& a, const rn::EnvironmentReadback& b) { return a.atlas == b.atlas && std::memcmp(a.sh, b.sh, sizeof a.sh) == 0; };
        auto lit = [](const rn::EnvironmentReadback& e) {
            bool sh = false;
            for (const auto& v : e.sh) sh = sh || v[0] != 0.0f || v[1] != 0.0f || v[2] != 0.0f || v[3] != 0.0f;
            return sh && e.atlas_scale > 0.0f && std::any_of(e.atlas.begin(), e.atlas.end(), [](std::uint16_t h) { return (h & 0x7FFFu) != 0; });
        };
        auto own_failures = [&] { dev->wait_idle(); return dev->gpu_errors() - dev->gpu_recovery_errors(); };
        // a CPU rasteriser has no encoder limit, and 2048 records 1024's bands four times over
        const std::vector<std::uint32_t> resolutions = dev->capabilities().software ? std::vector<std::uint32_t>{1024u} : std::vector<std::uint32_t>{1024u, 2048u};
        if (dev->capabilities().software) std::printf("    %s is a CPU rasteriser: the bake at 2048 is left to GPUs\n", dev->capabilities().device_name.c_str());
        for (const std::uint32_t resolution : resolutions) {
            settings.environment_amortised = false;
            world.get<rn::Environment>(ee)->reflection_resolution = resolution;
            const std::uint64_t failed = own_failures();
            rn::EnvironmentReadback whole, other, spread;
            sky(94);
            const auto t0 = std::chrono::steady_clock::now();
            JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.stats().environment_baked);
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            const std::uint32_t whole_passes = renderer.stats().environment_bake_passes;
            JAGE_CHECK(own_failures() == failed && renderer.read_environment(whole) && lit(whole));
            sky(93);
            JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.stats().environment_baked && renderer.read_environment(other));
            JAGE_CHECK(own_failures() == failed && lit(other) && !same(whole, other));
            // the same sky spread over frames switches to the texels of the bake at once
            settings.environment_amortised = true;
            sky(94);
            std::uint32_t frames = 0, passes = 0;
            for (; frames < 16384 && renderer.render_to_image(world, settings, img, error) && !renderer.stats().environment_switched; ++frames) passes += renderer.stats().environment_bake_passes;
            JAGE_CHECK(frames < 16384 && passes == whole_passes && renderer.read_environment(spread) && own_failures() == failed);
            JAGE_CHECK(same(spread, whole));
            std::printf("    reflection %u: the bake at once in %u passes, %.1f ms; the spread bake switched after %u frames; %llu failed command buffers\n", resolution, whole_passes, ms,
                        frames, static_cast<unsigned long long>(own_failures() - failed));
        }
    }
    jage::jobs::stop();
}

// Skybox textures sample with their own sampler state (clamp, Point) instead of the engine's Repeat sampler
JAGE_TEST(environment, sky_textures_sample_with_their_own_sampler_state) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    jage::ecs::World world;
    (void)light_reference_scene(world);
    const rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<std::uint8_t> img;
    const jage::ecs::TypeId et[] = {jage::ecs::type_id<rn::Environment>()};
    const jage::ecs::Entity ee = world.create(et);
    auto render_sky = [&](std::uint64_t id, rn::EnvironmentReadback& out) {
        world.get<rn::Environment>(ee)->skybox.id = id;
        world.advance_tick();
        return renderer.render_to_image(world, settings, img, error) && renderer.stats().environment_baked && renderer.read_environment(out);
    };
    // six faces whose red channel runs 0 to 1 across u: under Repeat the last texel column blends with the first
    const char* props[6] = {"pos_x", "neg_x", "pos_y", "neg_y", "pos_z", "neg_z"};
    rn::SkyboxMaterial six;
    six.shader = std::string(rn::kFaceSky);
    rn::SkyboxMaterial clamped = six;
    jage::assets::SamplerSettings clamp;
    clamp.wrap_u = clamp.wrap_v = clamp.wrap_w = jage::assets::TextureWrap::Clamp;
    for (int i = 0; i < 6; ++i) {
        std::vector<std::uint8_t> px(8 * 8 * 4);
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            const std::size_t o = static_cast<std::size_t>((y * 8 + x) * 4);
            px[o] = static_cast<std::uint8_t>(std::lround((x + 0.5) / 8 * 255)); px[o + 1] = 128; px[o + 2] = 128; px[o + 3] = 255;
        }
        (void)renderer.textures().add_rgba8("test/repeat-" + std::to_string(i), 8, 8, px, false);
        (void)renderer.textures().add_rgba8("test/clamp-" + std::to_string(i), 8, 8, px, false);
        renderer.textures().set_sampler_settings("test/clamp-" + std::to_string(i), clamp);
        six.textures[props[i]] = "test/repeat-" + std::to_string(i);
        clamped.textures[props[i]] = "test/clamp-" + std::to_string(i);
    }
    renderer.bind_skybox(81, six);
    renderer.bind_skybox(82, clamped);
    // the -z face at u = 0.995 of its width (its right is +x): the last column's centre is at 0.9375
    const float towards[3] = {0.99f, 0.0f, -1.0f};
    rn::EnvironmentReadback repeat_env, clamp_env;
    JAGE_CHECK(render_sky(81, repeat_env) && render_sky(82, clamp_env));
    const std::array<float, 3> r = environment_texel(repeat_env, towards[0], towards[1], towards[2]);
    const std::array<float, 3> c = environment_texel(clamp_env, towards[0], towards[1], towards[2]);
    std::printf("    six-sided edge: repeat %.3f, clamp %.3f\n", double(r[0]), double(c[0]));
    JAGE_CHECK(c[0] > 0.88f && c[0] < 0.97f);  // the edge texel, 0.9375
    JAGE_CHECK(r[0] > 0.45f && r[0] < 0.65f);  // blended with texel 0 (0.0625) by 0.46
    // away from the edges both read the same
    const std::array<float, 3> mr = environment_texel(repeat_env, 0.0f, 0.0f, -1.0f), mc = environment_texel(clamp_env, 0.0f, 0.0f, -1.0f);
    JAGE_CHECK(std::abs(mr[0] - mc[0]) < 0.02f);
    // every face with its own state: even faces clamp (0.9375 at 0.985 of the width), odd ones repeat (blended 0.605)
    rn::SkyboxMaterial alternating = six;
    for (int i = 0; i < 6; ++i) {
        std::vector<std::uint8_t> px(8 * 8 * 4);
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            const std::size_t o = static_cast<std::size_t>((y * 8 + x) * 4);
            px[o] = static_cast<std::uint8_t>(std::lround((x + 0.5) / 8 * 255)); px[o + 1] = 128; px[o + 2] = 128; px[o + 3] = 255;
        }
        const std::string key = "test/alt-" + std::to_string(i);
        (void)renderer.textures().add_rgba8(key, 8, 8, px, false);
        if (i % 2 == 0) renderer.textures().set_sampler_settings(key, clamp);
        alternating.textures[props[i]] = key;
    }
    renderer.bind_skybox(85, alternating);
    rn::EnvironmentReadback alt_env;
    JAGE_CHECK(render_sky(85, alt_env));
    // each face's axis plus 0.97 of its image's right: +x, -x, +y, -y, +z, -z
    static const float kFaceDirs[6][3] = {{1, 0, 0.97f}, {-1, 0, -0.97f}, {0.97f, 1, 0}, {0.97f, -1, 0}, {-0.97f, 0, 1}, {0.97f, 0, -1}};
    for (int i = 0; i < 6; ++i) {
        const std::array<float, 3> a = environment_texel(alt_env, kFaceDirs[i][0], kFaceDirs[i][1], kFaceDirs[i][2]);
        std::printf("    face %d (%s): red %.3f\n", i, i % 2 == 0 ? "clamp" : "repeat", double(a[0]));
        if (i % 2 == 0) JAGE_CHECK(a[0] > 0.85f && a[0] < 0.97f);
        else JAGE_CHECK(a[0] > 0.5f && a[0] < 0.72f);
    }
    // a panoramic sky of two texels, Point against Bilinear, at u = 0.6 (the texel centres are 0.25 and 0.75)
    rn::SkyboxMaterial pano;
    pano.shader = std::string(rn::kPanoramaSky);
    const std::vector<std::uint8_t> two = {64, 128, 128, 255, 192, 128, 128, 255};
    (void)renderer.textures().add_rgba8("test/pano-bilinear", 2, 1, two, false);
    (void)renderer.textures().add_rgba8("test/pano-point", 2, 1, two, false);
    jage::assets::SamplerSettings point;
    point.filter = jage::assets::TextureFilter::Point;
    renderer.textures().set_sampler_settings("test/pano-point", point);
    rn::SkyboxMaterial pano_point = pano;
    pano.textures["panorama"] = "test/pano-bilinear";
    pano_point.textures["panorama"] = "test/pano-point";
    renderer.bind_skybox(83, pano);
    renderer.bind_skybox(84, pano_point);
    rn::EnvironmentReadback bilinear_env, point_env;
    JAGE_CHECK(render_sky(83, bilinear_env) && render_sky(84, point_env));
    const float lon = (0.6f - 0.5f) * 2.0f * 3.14159265f;  // from -z towards +x
    const std::array<float, 3> b = environment_texel(bilinear_env, std::sin(lon), 0.0f, -std::cos(lon));
    const std::array<float, 3> p = environment_texel(point_env, std::sin(lon), 0.0f, -std::cos(lon));
    std::printf("    panoramic: bilinear %.3f, point %.3f\n", double(b[0]), double(p[0]));
    JAGE_CHECK(std::abs(p[0] - 0.75f) < 0.03f);
    JAGE_CHECK(b[0] > 0.52f && b[0] < 0.68f);
    // the sky's samplers are cache states like a material's: clamp and point are two more than the default
    JAGE_CHECK(renderer.textures().material_sampler_count() >= 3);
    JAGE_CHECK(renderer.textures().refused_samplers() == 0);
    jage::jobs::stop();
}

// the sampler keys of a texture's import settings, written and read back
JAGE_TEST(urp, sampler_import_settings_read_back) {
    jage::assets::SamplerSettings odd;
    odd.filter = jage::assets::TextureFilter::Point; odd.aniso = 0; odd.mip_bias = -0.5f;
    odd.wrap_u = jage::assets::TextureWrap::Mirror; odd.wrap_v = jage::assets::TextureWrap::MirrorOnce; odd.wrap_w = jage::assets::TextureWrap::Clamp;
    jage::core::json::Object settings;
    jage::assets::write_sampler_settings(odd, settings);
    jage::assets::SamplerSettings back;
    std::string error;
    JAGE_CHECK(jage::assets::parse_sampler_settings(jage::core::json::Value(settings), back, error) && back == odd);
    jage::core::json::Object none;
    jage::assets::write_sampler_settings(jage::assets::SamplerSettings{}, none);
    JAGE_CHECK(none.empty());  // the defaults write no key
    jage::core::json::Object wrong;
    wrong.emplace_back("aniso_level", jage::core::json::Value(std::int64_t{17}));
    JAGE_CHECK(!jage::assets::parse_sampler_settings(jage::core::json::Value(wrong), back, error) && error.find("aniso_level") != std::string::npos);
}

// The RHI sampler of an import setting's sampler state under the anisotropic filtering rule.
JAGE_TEST(urp, material_samplers_follow_the_import_settings_filter_wrap_and_anisotropy) {
    using jage::assets::AnisotropicFiltering;
    using jage::assets::TextureFilter;
    using jage::assets::TextureWrap;
    jage::assets::SamplerSettings s;
    jage::rhi::SamplerDesc d = rn::material_sampler_desc(s, AnisotropicFiltering::Enable);  // the defaults: bilinear, anisotropy level 1, repeat
    JAGE_CHECK(d.min == jage::rhi::Filter::Linear && d.mag == jage::rhi::Filter::Linear && d.mip == jage::rhi::Filter::Nearest && d.u == jage::rhi::AddressMode::Repeat && d.max_anisotropy == 1.0f && d.mip_lod_bias == 0.0f);
    s.filter = TextureFilter::Trilinear; s.wrap_u = TextureWrap::Clamp; s.wrap_v = TextureWrap::Mirror; s.wrap_w = TextureWrap::MirrorOnce; s.mip_bias = 0.75f;
    d = rn::material_sampler_desc(s, AnisotropicFiltering::Enable);
    JAGE_CHECK(d.mip == jage::rhi::Filter::Linear && d.u == jage::rhi::AddressMode::ClampToEdge && d.v == jage::rhi::AddressMode::MirrorRepeat && d.w == jage::rhi::AddressMode::MirrorOnce && d.mip_lod_bias == 0.75f);
    s.filter = TextureFilter::Point;
    d = rn::material_sampler_desc(s, AnisotropicFiltering::ForceEnable);
    JAGE_CHECK(d.min == jage::rhi::Filter::Nearest && d.mag == jage::rhi::Filter::Nearest && d.mip == jage::rhi::Filter::Nearest && d.max_anisotropy == 1.0f);
    // Texture.anisoLevel: Disable none; Enable the level (0 and 1 none, at most 16); Forced On 0 none, 1 to 9 nine, above nine the level up to 16
    const std::uint32_t levels[] = {0, 1, 4, 8, 9, 12, 16, 20};
    const std::uint32_t disable[] = {1, 1, 1, 1, 1, 1, 1, 1}, enable[] = {1, 1, 4, 8, 9, 12, 16, 16}, force[] = {1, 9, 9, 9, 9, 12, 16, 16};
    for (std::size_t i = 0; i < 8; ++i) {
        jage::assets::SamplerSettings a;
        a.aniso = levels[i];
        JAGE_CHECK(jage::assets::effective_anisotropy(a, AnisotropicFiltering::Disable) == disable[i] && jage::assets::effective_anisotropy(a, AnisotropicFiltering::Enable) == enable[i] && jage::assets::effective_anisotropy(a, AnisotropicFiltering::ForceEnable) == force[i]);
        a.filter = TextureFilter::Point;
        JAGE_CHECK(jage::assets::effective_anisotropy(a, AnisotropicFiltering::ForceEnable) == 1);
    }
    // the render setting and its JSON key
    rn::RenderSettings rs;
    JAGE_CHECK(rs.anisotropic_filtering == AnisotropicFiltering::Enable);
    rs.anisotropic_filtering = AnisotropicFiltering::ForceEnable;
    rn::RenderSettings back;
    std::vector<std::string> issues;
    rn::render_settings_from_json(rn::render_settings_to_json(rs), back, issues);
    JAGE_CHECK(issues.empty() && back.anisotropic_filtering == AnisotropicFiltering::ForceEnable);
}

// Bug: a census looked the stages its materials share up again for each of them, with a report and without one.
JAGE_TEST(shaderentries, a_census_looks_a_stage_up_once_however_many_materials_have_it) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::RenderSettings small;
    small.width = 64; small.height = 36; small.msaa = 1; small.scene_clipmap = rn::SceneClipmapTier::Off;
    struct Seen { std::size_t stages = 0, told = 0; std::uint64_t repeats = 0; };
    const auto census = [&](int materials, bool with_report) {
        Seen seen;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(init_renderer(renderer, error));
        for (int i = 0; i < materials; ++i) (void)renderer.create_material("census-" + std::to_string(i), rn::RuntimeMaterial("Lit"));
        const rn::CensusReport report{.stage = [&](const jage::shaders::CompileRequest&, const jage::shaders::CompileResult&) { ++seen.told; }, .next = [](std::size_t) { return true; }};
        rn::ShaderCensus asked = mesh_census();
        if (with_report) asked.report = &report;
        const std::uint64_t before = jage::shaders::remembered_answers();
        seen.stages = renderer.census(small, asked);
        seen.repeats = jage::shaders::remembered_answers() - before;
        return seen;
    };
    for (int i = 0; i < 2; ++i) (void)census(1, false);  // the first compiles, the second finds the entries and remembers them
    for (const bool with_report : {false, true}) {
        const Seen one = census(1, with_report), many = census(40, with_report);
        std::printf("    %s: %zu stages of one material, %llu looked up; %zu stages of forty, %llu looked up, %zu told\n", with_report ? "with a report" : "without one", one.stages,
                    static_cast<unsigned long long>(one.repeats), many.stages, static_cast<unsigned long long>(many.repeats), many.told);
        JAGE_CHECK(many.stages > one.stages && many.repeats == one.repeats);
        JAGE_CHECK(!with_report || (many.told > one.told && one.told > 0));
    }
    // the kept answers go with their census: the next one of the same renderer looks every different stage up again
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(init_renderer(renderer, error));
    for (int i = 0; i < 2; ++i) {
        std::set<jage::shaders::CompileRequest, jage::shaders::RequestLess> different;
        const rn::CensusReport report{.stage = [&](const jage::shaders::CompileRequest& q, const jage::shaders::CompileResult&) { different.insert(q); }, .next = [](std::size_t) { return true; }};
        rn::ShaderCensus asked = mesh_census();
        asked.report = &report;
        const std::uint64_t before = jage::shaders::remembered_answers();
        (void)renderer.census(small, asked);
        const std::uint64_t rise = jage::shaders::remembered_answers() - before;
        std::printf("    census %d of one renderer: %zu different stages told, %llu looked up\n", i + 1, different.size(), static_cast<unsigned long long>(rise));
        JAGE_CHECK(!different.empty() && rise >= different.size());
    }
}

// Bug: the batch asked a blended surface's stages without the form its pipelines draw with, so each compiled alone when its pipeline was listed.
JAGE_TEST(shaderentries, a_census_batch_asks_every_material_stage_its_pipelines_are_made_of) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(init_renderer(renderer, error));
    for (const std::string_view shader : {"Lit", "SimpleLit", "Unlit", "ParticlesLit", "ParticlesUnlit"}) {
        rn::RuntimeMaterial opaque(shader), blended(shader);
        (void)blended.set_keyword("_SURFACE_TYPE_TRANSPARENT", true);
        if (shader == "Lit") JAGE_CHECK(blended.set_keyword("_RECEIVE_SHADOWS_OFF", true));  // a glass prepass with no opaque twin
        (void)renderer.create_material("batch-opaque-" + std::string(shader), opaque);
        (void)renderer.create_material("batch-blended-" + std::string(shader), blended);
    }
    // Only blended surfaces clip. Both Toon widths need the opaque hull.
    rn::RuntimeMaterial clip("Lit"), toon("Toon");
    JAGE_CHECK(clip.set_keyword("_SURFACE_TYPE_TRANSPARENT", true) && clip.set_keyword("_ALPHATEST_ON", true));
    JAGE_CHECK(clip.set_keyword("_ENVIRONMENTREFLECTIONS_OFF", true));
    JAGE_CHECK(toon.set_keyword("_SURFACE_TYPE_TRANSPARENT", true) && toon.set_float("_OutlineWidth", 0.04f));
    (void)renderer.create_material("batch-blended-clip", clip);
    (void)renderer.create_material("batch-blended-hull", toon);
    JAGE_CHECK(toon.set_float("_OutlineWidth", 0.0f) && toon.set_keyword("_ALPHATEST_ON", true));
    (void)renderer.create_material("batch-blended-late-hull", toon);
    const jage::test::TempDir tmp("census-batch");
    const std::string log = p::join(tmp.path(), "requests.txt");
    std::set<std::string> batch;
    bool clipped = false, plain_clip = false;
    bool glass_base = false, glass_depth = false, glass_motion = false;
    std::set<std::uint32_t> hulls, surfaces;
    const rn::CensusReport report{.stage = [&](const jage::shaders::CompileRequest& q, const jage::shaders::CompileResult& r) {
        batch.insert(jage::shaders::key_hex(r.key));
        if (!q.entry.starts_with("fsLit<")) return;
        const auto v = static_cast<std::uint32_t>(std::strtoul(q.entry.c_str() + 6, nullptr, 10));
        const bool blend = std::find(q.defines.begin(), q.defines.end(), "JAGE_BLENDED=1") != q.defines.end();
        if ((v & rn::kLitStylised) != 0) (blend ? surfaces : hulls).insert(v & rn::kLitAlphaClip);
        else if ((v & rn::kLitAlphaClip) != 0) (blend ? clipped : plain_clip) = true;
        else if (!blend && (v & (rn::kLitPbr | rn::kLitReflections | rn::kLitShadows)) == (rn::kLitPbr | rn::kLitReflections)) {
            const auto has = [&](const char* def) { return std::find(q.defines.begin(), q.defines.end(), def) != q.defines.end(); };
            if (has("JAGE_FORWARD_DEPTH=1")) glass_depth = true;
            else if (has("JAGE_FORWARD_MOTION=1")) glass_motion = true;
            else glass_base = true;
        }
    }, .next = [](std::size_t) { return true; }};
    rn::ShaderCensus asked = mesh_census();
    asked.report = &report;
    rn::RenderSettings small;
    small.width = 64; small.height = 36; small.scene_clipmap = rn::SceneClipmapTier::Off;
    small.reflections = rn::ReflectionsTier::Half;
    small.forward_targets = rn::ForwardTargets::Motion;
    jage::shaders::set_request_log(log);
    jage::rhi::record_pipelines(true);
    (void)renderer.census(small, asked);
    jage::rhi::record_pipelines(false);
    jage::shaders::set_request_log("");
    std::string text;
    JAGE_CHECK(p::read_text(log, text));
    std::string capture;
    if (p::get_env("JAGE_CENSUS_CAPTURE", capture) && !capture.empty()) {
        JAGE_CHECK(p::write_file(capture + ".pipelines", jage::rhi::recorded_pipelines()));
        JAGE_CHECK(p::write_text(capture + ".requests", text));
    }
    std::size_t stages = 0, blended = 0, alone = 0;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        if (line.find("renderer/lit.slang\t") == std::string::npos && line.find("renderer/particles.slang\t") == std::string::npos) continue;
        ++stages;
        blended += line.find("JAGE_BLENDED=1") != std::string::npos ? 1u : 0u;
        if (batch.contains(line.substr(0, 16))) continue;
        ++alone;
        std::printf("    compiled alone: %s\n", line.c_str());
    }
    std::printf("    %zu stages of the materials, %zu of them blended, %zu outside the batch\n", stages, blended, alone);
    JAGE_CHECK(stages > 0 && blended > 0 && alone == 0);
    JAGE_CHECK(clipped && !plain_clip);
    JAGE_CHECK(!glass_base || (glass_depth && glass_motion));
    JAGE_CHECK(hulls.contains(0u) && hulls.contains(rn::kLitAlphaClip) && surfaces == hulls);
}

// Bug: a pack without a blended surface held no blended every-path stages, so a surface a script made transparent was left out.
JAGE_TEST(shaderentries, a_census_asks_the_blended_every_path_stages_without_a_blended_material) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(init_renderer(renderer, error));
    std::map<std::string, std::set<std::vector<std::string>>> plain, blended;
    const rn::CensusReport report{.stage = [&](const jage::shaders::CompileRequest& q, const jage::shaders::CompileResult&) {
        const std::string_view file = p::file_name(q.source_path);
        if (!(file == "lit.slang" && q.entry == "fsMain") && !(file == "ground_splat.slang" && q.entry == "fsGroundSplat")) return;
        std::vector<std::string> defines = q.defines;
        const auto has = [&](std::string_view name) { return std::find(defines.begin(), defines.end(), name) != defines.end(); };
        if (has("JAGE_FORWARD_COVERAGE=1") || has("JAGE_SNOW=1")) return;  // forms no blended surface draws in
        const bool blend = std::erase(defines, "JAGE_BLENDED=1") != 0;
        (blend ? blended : plain)[q.entry].insert(std::move(defines));
    }, .next = [](std::size_t) { return true; }};
    rn::ShaderCensus asked = mesh_census();
    asked.report = &report;
    rn::RenderSettings small;
    small.width = 64; small.height = 36; small.scene_clipmap = rn::SceneClipmapTier::Off;
    JAGE_CHECK(renderer.census(small, asked) > 0);
    std::printf("    every-path forms: %zu of Lit and %zu of the splat ground, blended %zu and %zu\n", plain["fsMain"].size(), plain["fsGroundSplat"].size(), blended["fsMain"].size(), blended["fsGroundSplat"].size());
    JAGE_CHECK(!plain["fsMain"].empty() && !plain["fsGroundSplat"].empty());
    JAGE_CHECK(blended == plain);
}

namespace {
void refuse_next_driver_pipeline([[maybe_unused]] jage::rhi::Backend backend) {
#if defined(_WIN32)
    if (backend == jage::rhi::Backend::D3D12) jage::rhi::d3d12_faults::refuse_next_graphics_pipeline();
#endif
#if defined(JAGE_RHI_VULKAN)
    if (backend == jage::rhi::Backend::Vulkan) jage::rhi::vulkan_faults::refuse_next_graphics_pipeline();
#endif
#if defined(__APPLE__)
    if (backend == jage::rhi::Backend::Metal) jage::rhi::metal_faults::refuse_next_graphics_pipeline();
#endif
}

// The native device, counting what a census lists and what it makes of that; `refuse` has the driver refuse the next of them.
class ListingDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    ListingDevice(std::unique_ptr<jage::rhi::Device> inner, jage::rhi::Capabilities caps) : ForwardingDevice(std::move(inner), "listing"), caps_(std::move(caps)) {}
    const jage::rhi::Capabilities& capabilities() const noexcept override { return caps_; }
    jage::rhi::PipelineHandle create_graphics_pipeline(const jage::rhi::GraphicsPipelineDesc& d) override {
        if (d.listed_only) { ++listed; early += made; }
        return ForwardingDevice::create_graphics_pipeline(d);
    }
    bool make_listed(jage::rhi::PipelineHandle h, const jage::rhi::GraphicsPipelineDesc& d) override {
        ++made;
        if (!refuse_cause.empty() && jage::rhi::object_cause().starts_with(refuse_cause)) return false;
        if (refuse.exchange(false)) refuse_next_driver_pipeline(caps_.backend);
        const bool ok = ForwardingDevice::make_listed(h, d);
        {
            const std::lock_guard lock(mutex_);
            if (ok && d.fragment != nullptr) fragments.emplace(d.fragment->code_hash(), d.samples, d.color_count);
            const auto [first, fresh] = makers_.emplace(std::pair{d.vertex->code_hash(), d.fragment != nullptr ? d.fragment->code_hash() : 0}, std::this_thread::get_id());
            shared += !fresh;
            split += first->second != std::this_thread::get_id();
            if (ok && live_.emplace(h.index, h.generation).second) most_live = std::max(most_live, live_.size());
        }
        return ok;
    }
    void unmake_listed(jage::rhi::PipelineHandle h) override {
        ForwardingDevice::unmake_listed(h);
        const std::lock_guard lock(mutex_);
        live_.erase({h.index, h.generation});
    }
    [[nodiscard]] std::size_t live() const noexcept { return live_.size(); }
    std::size_t listed = 0, early = 0;  // early: made while the census still listed
    std::atomic<std::size_t> made{0};
    std::atomic<bool> refuse{false};
    std::string refuse_cause;
    std::set<std::tuple<std::uint64_t, std::uint32_t, std::uint32_t>> fragments;
    std::size_t shared = 0, split = 0;  // pipelines of two stages another has too, and those of them another thread made
    std::size_t most_live = 0;  // the most driver objects of listed pipelines at one time

private:
    jage::rhi::Capabilities caps_;
    std::mutex mutex_;
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::thread::id> makers_;
    std::set<std::pair<std::uint32_t, std::uint32_t>> live_;
};

bool bind_skin_project(rn::Renderer& renderer, const std::string& root, std::string& error) {
    if (!jage::scene::Project::create(root, "Skin", error)) return false;
    const std::string assets = p::join(root, "assets");
    jage::assets::Image pixel;
    pixel.width = pixel.height = 1;
    pixel.pixels = {128, 128, 255, 255};
    if (!p::create_directories(p::join(assets, "materials")) ||
        !p::write_text(p::join(assets, "surface.diffusion.json"), rn::DiffusionProfile{}.to_canonical_json()) ||
        !p::write_file(p::join(assets, "normal.png"), jage::assets::encode_png(pixel)) ||
        !p::write_file(p::join(assets, "mask.png"), jage::assets::encode_png(pixel))) return false;
    rn::MaterialAsset skin;
    skin.name = "Skin";
    skin.shader = "Lit";
    skin.surface.skin = true;
    skin.surface.diffusion_profile = jage::schema::intern("surface.diffusion.json");
    skin.textures["_BumpMap"] = "normal.png";
    skin.textures["_MetallicGlossMap"] = "mask.png";
    if (!p::write_text(p::join(assets, "materials/face.material.json"), jage::core::json::write_line(skin.to_json()))) return false;
    jage::assets::Database db(root);
    if (!db.open()) return false;
    db.scan();
    jage::scene::Project project;
    return db.save() && project.open(root, error) && rn::bind_material_assets(renderer, project, error);
}
}  // namespace

JAGE_TEST(shaderentries, a_refused_skin_pipeline_names_the_material_file) {
    auto native = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(native, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const auto caps = native->capabilities();
    ListingDevice dev(std::move(native), caps);
    rn::Renderer renderer(dev);
    const jage::test::TempDir tmp("skin-file");
    std::string error;
    JAGE_CHECK(init_renderer(renderer, error));
    JAGE_CHECK(bind_skin_project(renderer, p::join(tmp.path(), "game"), error));
    rn::RenderSettings settings = rn::test_scene_settings("low");
    settings.metal_quad_guard = false;
    settings.msaa = 1;
    settings.lod_cross_fade = false;
    renderer.refuse_pipelines("material Lit variant 0x8230b881 layout 0");
    dev.refuse_cause = "material Lit variant 0x8230b891 layout 0";
    JAGE_CHECK(renderer.census(settings, mesh_census()) > 0);
    const auto& failed = renderer.failed_pipelines();
    for (const auto& cause : failed) std::printf("    refused: %s\n", cause.c_str());
    for (const std::string_view variant : {"0x8230b881", "0x8230b891"}) {
        const std::string expected = "material Lit variant " + std::string(variant) + " layout 0";
        JAGE_CHECK(std::ranges::any_of(failed, [&](const std::string& cause) {
            return cause.starts_with(expected) && cause.find("assets/materials/face.material.json") != std::string::npos;
        }));
    }
}

#if defined(__APPLE__)
JAGE_TEST(shaderentries, metal_makes_each_reduced_skin_pipeline_with_normal_and_gloss_maps) {
    const jage::shaders::ScopedMetalQuadGuard guard(false);
    if (!jage::jobs::started()) jage::jobs::start();
    for (const std::string_view tier : {"low", "deck"}) {
        jage::rhi::DeviceDesc desc;
        desc.backend = jage::rhi::Backend::Metal;
        desc.name = "skin-pipelines";
        auto native = jage::test::try_create_native_device(desc);
        if (!jage::test::require_graphics_device(native, "renderer")) return;
        const auto caps = native->capabilities();
        ListingDevice dev(std::move(native), caps);
        rn::Renderer renderer(dev);
        const jage::test::TempDir tmp("skin-pipelines");
        std::string error;
        JAGE_CHECK(init_renderer(renderer, error));
        JAGE_CHECK(bind_skin_project(renderer, p::join(tmp.path(), "game"), error));
        rn::RenderSettings settings = rn::test_scene_settings(tier);
        settings.metal_quad_guard = false;
        settings.msaa = tier == "low" ? 1u : 4u;
        std::map<std::pair<std::string, bool>, std::array<std::uint64_t, 2>> fragments;
        const rn::CensusReport report{.stage = [&](const jage::shaders::CompileRequest& q, const jage::shaders::CompileResult& result) {
            if (!q.entry.starts_with("fsLit<") || !result.ok) return;
            const bool depth = std::ranges::find(q.defines, "JAGE_FORWARD_DEPTH=1") != q.defines.end();
            const bool covered = std::ranges::find(q.defines, "JAGE_COVERED_INPUTS=1") != q.defines.end();
            const bool bare = std::ranges::find(q.defines, "JAGE_NO_CLIPMAP=1") != q.defines.end();  // the test scene has no clipmap
            const bool cutout = std::ranges::find(q.defines, "JAGE_LIT_CUTOUT=1") != q.defines.end();
            if (bare && covered == (settings.msaa > 1) && q.defines.size() == 1u + (depth ? 1u : 0u) + (covered ? 1u : 0u) + (cutout ? 1u : 0u))
                fragments[{q.entry, cutout}][depth ? 1 : 0] = result.key;
        }, .next = [](std::size_t) { return true; }};
        rn::ShaderCensus asked = mesh_census();
        asked.report = &report;
        JAGE_CHECK(renderer.census(settings, asked) > 0);
        for (const auto& cause : renderer.failed_pipelines()) std::printf("    refused: %s\n", cause.c_str());
        JAGE_CHECK(renderer.failed_pipelines().empty());
        const std::uint32_t skin = rn::kLitReduced | rn::kLitShVertex | rn::kLitPcf1 | rn::kLitPbr | rn::kLitShadows |
                                   rn::kLitReflections | rn::kLitNormalMap | rn::kLitMaps | rn::kLitSkin;
        for (const bool fade : {false, true}) for (const bool emission : {false, true}) {
            const auto variant = skin | (fade ? rn::kLitLodFade : 0u) | (emission ? rn::kLitEmission : 0u);
            const auto& keys = fragments[{"fsLit<" + std::to_string(variant) + ">", fade}];
            const bool colour = dev.fragments.contains({keys[0], settings.msaa, 1u});
            const bool depth = dev.fragments.contains({keys[1], settings.msaa, 2u});
            std::printf("    %s %ux Lit 0x%x skin fragments made: colour=%d depth=%d\n", tier.data(), settings.msaa, variant | rn::kLitSpecialised, colour, depth);
            JAGE_CHECK(keys[0] != 0 && keys[1] != 0 && colour && depth);
        }
    }
}
#endif

// The census lists the materials' pipelines, then makes each once on the makers' threads; what the driver refuses there ends the build by its name.
JAGE_TEST(shaderentries, a_census_makes_its_pipelines_after_the_listing_and_names_a_refused_one) {
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(native, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::rhi::Capabilities caps = native->capabilities();
    ListingDevice dev(std::move(native), caps);
    rn::Renderer renderer(dev);
    std::string error;
    JAGE_CHECK(init_renderer(renderer, error));
    rn::RenderSettings small;
    small.width = 64; small.height = 36; small.scene_clipmap = rn::SceneClipmapTier::Off;
    (void)renderer.create_material("listed-opaque", rn::RuntimeMaterial("Lit"));
    (void)renderer.census(small, mesh_census());
    const std::size_t first = dev.made;
    std::printf("    %zu pipelines listed, %zu made, %zu of them before the listing ended; %zu of stages made before, %zu by another thread\n", dev.listed, first, dev.early, dev.shared, dev.split);
    JAGE_CHECK(dev.listed > 0 && first == dev.listed && dev.early == 0 && renderer.failed_pipelines().empty());
    JAGE_CHECK(dev.shared > 0 && dev.split == 0);
    rn::RuntimeMaterial blended("Lit");
    JAGE_CHECK(blended.set_keyword("_SURFACE_TYPE_TRANSPARENT", true));
    (void)renderer.create_material("listed-blended", blended);
    dev.refuse = true;
    (void)renderer.census(small, mesh_census());
    const std::vector<std::string>& failed = renderer.failed_pipelines();
    std::printf("    refused: %s\n", failed.empty() ? "none" : failed.front().c_str());
    JAGE_CHECK(dev.made > first && failed.size() == 1 && failed.front().starts_with("material "));
}

// Bug: a census held every pipeline the driver had made until its device ended, 40 GB on a software driver.
JAGE_TEST(shaderentries, a_census_nothing_draws_after_gives_each_pipeline_back_once_the_driver_took_it) {
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(native, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::rhi::Capabilities caps = native->capabilities();
    ListingDevice dev(std::move(native), caps);
    rn::Renderer renderer(dev);
    std::string error;
    JAGE_CHECK(init_renderer(renderer, error));
    rn::RenderSettings small;
    small.width = 64; small.height = 36; small.scene_clipmap = rn::SceneClipmapTier::Off;
    (void)renderer.create_material("given-back", rn::RuntimeMaterial("Lit"));
    rn::ShaderCensus census = mesh_census();
    census.gives_back = true;
    (void)renderer.census(small, census);
    const std::size_t made = dev.made;
    std::printf("    %zu pipelines made, %zu live at most, %zu live after the census\n", made, dev.most_live, dev.live());
    // eight makers, each with the one it makes and the one before
    JAGE_CHECK(made > 16 && dev.most_live <= 16 && dev.live() == 0 && renderer.failed_pipelines().empty());
}

// Bug: a census asked its report while stages compiled alone, so one that had to end still waited for the driver to make every listed pipeline.
JAGE_TEST(shaderentries, a_census_that_has_to_end_makes_no_pipeline_after_those_at_work) {
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(native, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::rhi::Capabilities caps = native->capabilities();
    ListingDevice dev(std::move(native), caps);
    // the first ends while stages compile and its materials' pipelines are listed, the second while the driver makes them
    for (const std::size_t allowed : {std::size_t{0}, std::size_t{3}}) {
        const std::size_t most = allowed == 0 ? 0 : allowed + 7;  // eight threads make them, and each may have asked before the last one counted
        dev.listed = 0;
        dev.made = 0;
        rn::Renderer renderer(dev);
        std::string error;
        JAGE_CHECK(init_renderer(renderer, error));
        rn::RuntimeMaterial blended("Lit");
        JAGE_CHECK(blended.set_keyword("_SURFACE_TYPE_TRANSPARENT", true));
        (void)renderer.create_material("ended-opaque", rn::RuntimeMaterial("Lit"));
        (void)renderer.create_material("ended-blended", blended);
        const rn::CensusReport report{.stage = [](const jage::shaders::CompileRequest&, const jage::shaders::CompileResult&) {}, .next = [&](std::size_t) { return dev.listed == 0 || dev.made < allowed; }};
        rn::ShaderCensus asked = mesh_census();
        asked.report = &report;
        rn::RenderSettings small;
        small.width = 64; small.height = 36; small.scene_clipmap = rn::SceneClipmapTier::Off;
        (void)renderer.census(small, asked);
        const std::size_t made = dev.made;
        std::printf("    told to end after %zu: %zu pipelines listed, %zu made, %zu named as refused\n", allowed, dev.listed, made, renderer.failed_pipelines().size());
        JAGE_CHECK(dev.listed > most && made >= allowed && made <= most);
        JAGE_CHECK(renderer.failed_pipelines().empty());
    }
}

// jage build --shaders-only: the same requests and the same list as a census whose pipelines the driver makes, and the driver makes none of a material's.
JAGE_TEST(shaderentries, a_list_only_census_gives_the_same_requests_and_the_same_list) {
    const jage::test::TempDir tmp("list-only");
    std::string requests[2], error;
    std::vector<std::uint8_t> lists[2];
    std::size_t materials[2] = {}, made[2] = {};
    for (const bool list_only : {false, true}) {
        std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
        if (!jage::test::require_graphics_device(dev, "renderer")) return;
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        JAGE_CHECK(init_renderer(renderer, error));
        rn::RuntimeMaterial blended("Lit");
        JAGE_CHECK(blended.set_keyword("_SURFACE_TYPE_TRANSPARENT", true));
        (void)renderer.create_material("list-opaque", rn::RuntimeMaterial("Lit"));
        (void)renderer.create_material("list-blended", blended);
        rn::ShaderCensus asked = mesh_census();
        asked.list_only = list_only;
        rn::RenderSettings small;
        small.width = 64; small.height = 36; small.scene_clipmap = rn::SceneClipmapTier::Off;
        const std::string log = p::join(tmp.path(), list_only ? "listed.txt" : "made.txt");
        jage::shaders::set_request_log(log);
        jage::rhi::record_pipelines(true);
        jage::rhi::note_objects(true);
        (void)renderer.census(small, asked);
        jage::rhi::note_objects(false);
        jage::rhi::record_pipelines(false);
        jage::shaders::set_request_log("");
        for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) materials[list_only] += o.kind == "pipeline" && o.cause.starts_with("material ") ? 1u : 0u;
        std::string text;
        JAGE_CHECK(p::read_text(log, text) && renderer.failed_pipelines().empty());
        std::set<std::string> lines;
        for (std::size_t at = 0; at < text.size();) {
            const std::size_t end = std::min(text.find('\n', at), text.size());
            lines.insert(text.substr(at, end - at));
            at = end + 1;
        }
        for (const std::string& line : lines) requests[list_only] += line + "\n";
        lists[list_only] = jage::rhi::recorded_pipelines();
        made[list_only] = jage::rhi::made_graphics_pipelines().size();
        dev->wait_idle();
    }
    std::printf("    material pipelines the driver made: %zu, list only %zu; %zu pipelines listed\n", materials[0], materials[1], jage::rhi::pipeline_list_size(lists[0]));
    JAGE_CHECK(materials[0] > 0 && materials[1] == 0 && made[1] < made[0]);
    JAGE_CHECK(!requests[0].empty() && requests[0] == requests[1] && !lists[0].empty() && lists[0] == lists[1]);
}

// Compare actual fragment keys from an opaque control with the pack requests made before the switch.
static void check_surface_switch(rn::Renderer& renderer, std::initializer_list<std::uint64_t> ids, std::initializer_list<std::string_view> files) {
    namespace sh = jage::shaders;
    std::map<std::string, std::set<std::string>> packed, control;
    std::set<std::string> blended;
    bool switched = false, set_only = false;
    const rn::CensusReport report{.stage = [&](const sh::CompileRequest& q, const sh::CompileResult& result) {
        const std::string file(p::file_name(q.source_path));
        if (std::find(files.begin(), files.end(), file) == files.end()) return;
        const bool blend = std::find(q.defines.begin(), q.defines.end(), "JAGE_BLENDED=1") != q.defines.end();
        if (file == "water.slang" && q.entry == "fsMain4" && !switched) {
            JAGE_CHECK(blend);
            set_only = true;
        }
        if (q.entry.starts_with("fsLit<") || q.entry.starts_with("fsGroundSplatLit<")) {
            const auto v = std::strtoul(q.entry.c_str() + q.entry.find('<') + 1, nullptr, 10);
            if ((v & rn::kLitStochastic) == 0) return;
        } else if (!(file == "water.slang" && q.entry == "fsMain0") && !(file == "particles.slang" && q.entry == "fsMain")) return;
        JAGE_CHECK(result.ok);
        if (!blend) (switched ? control : packed)[file].insert(sh::key_hex(result.key));
        else if (!switched) blended.insert(file);
    }, .next = [](std::size_t) { return true; }};
    rn::ShaderCensus asked = mesh_census();
    asked.report = &report;
    rn::RenderSettings settings;
    settings.width = 64; settings.height = 36; settings.forward_targets = rn::ForwardTargets::Motion;
    settings.scene_clipmap = rn::SceneClipmapTier::Off;
    settings.lod_cross_fade = false;
    JAGE_CHECK(renderer.census(settings, asked) > 0);
    for (const auto id : ids) JAGE_CHECK(renderer.materials().transparent(renderer.bound_material(id)));
    switched = true;
    for (const bool transparent : {false, true}) {
        for (const auto id : ids) {
            auto* mat = renderer.runtime_material(id);
            if (mat->asset().shader == rn::kJageWater) mat->set_render_queue(transparent ? 2990 : 2500);
            else JAGE_CHECK(mat->set_float("_Surface", transparent ? 1.0f : 0.0f));
        }
        renderer.sync_runtime_assets();
        for (const auto id : ids) JAGE_CHECK(renderer.materials().transparent(renderer.bound_material(id)) == transparent);
        if (!transparent) JAGE_CHECK(renderer.census(settings, asked) > 0);
    }
    for (const std::string_view name : files) {
        const std::string file(name);
        JAGE_CHECK(blended.contains(file) && !control[file].empty());
        for (const auto& key : control[file]) JAGE_CHECK(packed[file].contains(key));
        if (file == "water.slang") JAGE_CHECK(set_only);
    }
}

JAGE_TEST(shaderentries, a_transparent_particle_keeps_its_opaque_fragment_before_the_first_draw) {
    Shared scene;
    if (!jage::test::require_graphics_device(scene.device, "renderer") || !scene.renderer) return;
    rn::Renderer& renderer = *scene.renderer;
    rn::RuntimeMaterial particle("ParticlesUnlit");
    JAGE_CHECK(particle.set_float("_Surface", 1));
    const auto particles = renderer.create_material("particles", particle);
    check_surface_switch(renderer, {particles}, {"particles.slang"});
}

JAGE_TEST(shaderentries, a_water_mesh_can_cross_the_opaque_queue_but_a_census_set_stays_blended) {
    Shared scene;
    if (!jage::test::require_graphics_device(scene.device, "renderer") || !scene.renderer) return;
    rn::Renderer& renderer = *scene.renderer;
    struct WaterSet final : rn::RendererFeature {
        std::string_view name() const noexcept override { return "water set"; }
        rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRenderingOpaques; }
        void record(rn::FeatureFrame&) override {}
        void census(rn::Renderer& r, const rn::RenderSettings&, rn::FeatureCensus&) override {
            rn::MaterialAsset low;
            low.shader = rn::kJageWater;
            low.water.surface_detail = 1;
            r.census_material(rn::RuntimeMaterial(low));
        }
    };
    renderer.add_feature(std::make_unique<WaterSet>());
    const auto water = renderer.create_material("mesh-water", rn::RuntimeMaterial(rn::kJageWater));
    check_surface_switch(renderer, {water}, {"water.slang"});
}

JAGE_TEST(shaderentries, lit_and_ground_splat_keep_stochastic_sampling_after_a_surface_switch) {
    Shared scene;
    if (!jage::test::require_graphics_device(scene.device, "renderer") || !scene.renderer) return;
    rn::Renderer& renderer = *scene.renderer;
    const std::uint8_t pixels[] = {40, 40, 40, 255, 200, 200, 200, 255};
    JAGE_CHECK(renderer.textures().add_rgba8("test/stripes", 2, 1, pixels, true) != 0);
    rn::MaterialAsset tile;
    tile.surface.surface = rn::SurfaceType::Transparent;
    tile.surface.stochastic.enabled = true;
    tile.textures["_BaseMap"] = "test/stripes";
    const auto lit = renderer.create_material("tile", rn::RuntimeMaterial(tile));
    tile.surface.ground_splat = true;
    const auto ground = renderer.create_material("ground", rn::RuntimeMaterial(tile));
    check_surface_switch(renderer, {lit, ground}, {"lit.slang", "ground_splat.slang"});
}

JAGE_TEST(shaderentries, the_renderer_requests_only_entries_its_shader_files_declare) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const std::uint64_t before = jage::shaders::missing_entry_requests();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.msaa = 1;
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    JAGE_CHECK(rn::add_global_volume(renderer, world, fixture("evening.volume.json"), error));
    renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(rn::AmbientOcclusionSettings{}));
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    JAGE_CHECK(renderer.stats().post_passes > 0);  // the post stack ran: its programs were requested
    JAGE_CHECK(jage::shaders::missing_entry_requests() == before);
    // the scene_copy programs the opaque texture pass builds take the shared full-screen vertex stage
    const std::string lib = jage::shaders::engine_library_path();
    JAGE_CHECK(!jage::shaders::declares_entry(jage::platform::join(jage::platform::join(lib, "renderer"), "scene_copy.slang"), "vsMain"));
    JAGE_CHECK(jage::shaders::declares_entry(jage::platform::join(jage::platform::join(lib, "renderer"), "fullscreen_vs.slang"), "vsMain"));
}

// Bug: the Scene view's display pass pushed 20 bytes to a block SPIR-V rounds up to 32, and Vulkan dropped the short push.
JAGE_TEST(shaderentries, every_full_screen_push_covers_the_block_spirv_rounds_up_to) {
    const std::string lib = jage::shaders::engine_library_path();
    const std::string folders[] = {p::join(lib, "renderer"), p::join(p::join(p::join(JAGE_SOURCE_ROOT, "engine"), "editor"), "shaders")};
    const auto push_block = [](const jage::shaders::CompileResult& r) {
        std::uint32_t bytes = 0;
        for (const jage::shaders::Binding& b : r.bindings) if (b.name == "gPush" || b.kind == jage::shaders::BindingKind::PushConstant) bytes = std::max(bytes, b.size);
        return bytes;
    };
    std::size_t entries = 0;
    for (const std::string& folder : folders) {
        std::vector<p::FileInfo> files;
        JAGE_CHECK(p::list_directory(folder, files));
        for (const p::FileInfo& f : files) {
            const std::string path = p::join(folder, f.name);
            std::string text;
            if (!f.name.ends_with(".slang") || !p::read_text(path, text)) continue;
            const std::string_view mark = "[shader(\"fragment\")]";
            for (std::size_t at = text.find(mark); at != std::string::npos; at = text.find(mark, at + 1)) {
                const std::size_t head = text.find_first_not_of(" \t\r\n", at + mark.size());
                const std::string_view decl = std::string_view(text).substr(head == std::string::npos ? text.size() : head);
                const std::string_view line = decl.substr(0, decl.find('\n'));
                const std::size_t open = line.find('(');
                if (open == std::string_view::npos || !line.substr(open + 1).starts_with("FullscreenOut ")) continue;
                const std::size_t name_end = line.find_last_not_of(' ', open - 1) + 1, name_begin = line.find_last_of(' ', name_end - 1) + 1;
                jage::shaders::CompileRequest req;
                req.source_path = path;
                req.search_paths = {folder, p::join(lib, "rhi"), p::join(lib, "renderer")};
                req.entry = std::string(line.substr(name_begin, name_end - name_begin));
                req.stage = jage::shaders::Stage::Fragment;
                req.target = jage::shaders::Target::Spirv;
                const jage::shaders::CompileResult spirv = jage::shaders::compile(req);
                req.target = jage::shaders::Target::Metal;
                const jage::shaders::CompileResult metal = jage::shaders::compile(req);
                JAGE_CHECK(spirv.ok && metal.ok);
                if (!spirv.ok || !metal.ok) { std::printf("    %s %s: %s%s\n", f.name.c_str(), req.entry.c_str(), spirv.diagnostics.c_str(), metal.diagnostics.c_str()); continue; }
                ++entries;
                const std::uint32_t pushed = push_block(metal), block = push_block(spirv);
                const bool covered = rn::Renderer::fullscreen_push_bytes(pushed) >= block;
                if (!covered) std::printf("    %s %s: a builder of the %u bytes Metal takes pushes %zu, the SPIR-V block is %u\n", f.name.c_str(), req.entry.c_str(), pushed, rn::Renderer::fullscreen_push_bytes(pushed), block);
                JAGE_CHECK(covered);
            }
        }
    }
    JAGE_CHECK(entries >= 60);
}

namespace {
// The fragment entries a request log holds: "<key>\t<status>\t<request line>"
std::vector<std::pair<std::string, std::string>> logged_entries(const std::string& file) {
    std::string text;
    std::vector<std::pair<std::string, std::string>> out;
    if (!p::read_text(file, text)) return out;
    const std::string graphs = p::join(jage::shaders::cache_directory(), "shadergraph");
    jage::shaders::add_path_map(graphs, graphs);  // generated graph files lie outside the library
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        const std::string_view line(text.data() + at, end - at);
        at = end + 1;
        const std::size_t first = line.find('\t'), second = first == std::string_view::npos ? first : line.find('\t', first + 1);
        jage::shaders::CompileRequest req;
        if (second == std::string_view::npos || !jage::shaders::parse_request_line(line.substr(second + 1), req) || req.stage != jage::shaders::Stage::Fragment) continue;
        out.emplace_back(std::string(p::file_name(req.source_path)), req.entry);
    }
    jage::shaders::clear_path_maps();
    return out;
}
// A Debug entry, or a generic entry whose variant holds kLitDebug ("fsLit<131072>")
bool debug_view_entry(const std::string& entry) {
    const std::size_t open = entry.find('<');
    const std::string base = entry.substr(0, open);
    if (base.ends_with("Debug")) return true;
    if (open == std::string::npos) return false;
    std::uint32_t variant = 0;
    const char* first = entry.data() + open + 1;
    return std::from_chars(first, entry.data() + entry.size(), variant).ec == std::errc{} && (variant & rn::kLitDebug) != 0;
}
std::uint8_t srgb8(float linear) { return static_cast<std::uint8_t>(std::lround(255.0f * (linear <= 0.0031308f ? 12.92f * linear : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f))); }
}  // namespace

// Bug: particles, the world terrain and graphs compiled the debug views into their play entries; a frame with a view draws them through
// their Debug entries and shows the view, a frame without one asks no Debug entry and no variant with kLitDebug (manual 15, "Debug views").
JAGE_TEST(shaderentries, a_debug_view_draws_particles_the_world_terrain_and_graphs_through_their_debug_entries) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    // the world terrain: one flat tile of 16 m at the origin
    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 17; wt.base = 0.0; wt.quantum = 0.01;
    jage::scene::WorldGrid wg;
    wg.cell = 16.0;
    std::unique_ptr<jage::terrain::TerrainRenderer> terrain = jage::terrain::TerrainRenderer::create(renderer, wt, wg, 1, jage::terrain::TerrainMaterial{}, error);
    JAGE_CHECK(terrain != nullptr);
    if (terrain == nullptr) { std::printf("    terrain: %s\n", error.c_str()); return; }
    jage::terrain::RenderTile tile;
    const std::vector<float> heights(17u * 17u, 0.0f);
    JAGE_CHECK(jage::terrain::bake_tile(wt, 0, 0, heights, {}, tile, error) && terrain->add(std::move(tile), error));
    // a particle material and a lit graph above it, facing up as the ground does
    std::vector<std::string> issues;
    const rn::MaterialTextureLoader none;
    rn::MaterialAsset particles;
    particles.shader = "ParticlesLit";
    particles.particle.base_color = {0.9f, 0.1f, 0.1f, 1};
    particles.particle.cull = rn::RenderFace::Both;
    const std::uint32_t particle_mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "debug-entries/particles", particles, none, issues);
    const jage::shadergraph::Graph graph = jage::shadergraph::new_graph("debug-entries", jage::shadergraph::TargetMaterial::Lit);
    const std::uint32_t graph_mat = rn::add_graph_material(renderer.materials(), renderer.textures(), "debug-entries/graph", graph, "debug-entries/graph",
                                                           jage::shadergraph::default_material(graph, "debug-entries/graph", "debug-entries/graph"), none, jage::shadergraph::GenerateOptions{}, issues);
    for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(issues.empty() && particle_mat != 0 && graph_mat != 0);
    const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 1, 1, full, full, 0, white);
    const std::uint32_t particle_quad = renderer.meshes().add_vertices("debug-entries/particle-quad", q.vertices, q.indices);
    const std::uint32_t plane = renderer.meshes().add_primitive("debug-entries/plane", rn::make_plane(4, 1));
    const sc::Quat down{-0.70710678f, 0, 0, 0.70710678f};  // -90 degrees about x: the camera looks down, the quad's +z turns up
    jage::ecs::World world;
    auto object = [&](std::uint32_t mesh, std::uint32_t material, sc::Vec3 at, sc::Quat rotation, sc::Vec3 scale, std::uint64_t id) {
        const jage::ecs::Entity e = world.create<jage::scene::Transform, rn::MeshRenderer>();
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = at; t->rotation = rotation; t->scale = scale;
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = id; mr->material.id = id + 1;
        renderer.bind_mesh(id, mesh);
        renderer.bind_material(id + 1, material);
    };
    object(particle_quad, particle_mat, {3, 2, 8}, down, {4, 4, 1}, 97100);
    object(plane, graph_mat, {13, 2, 8}, {0, 0, 0, 1}, {1, 1, 1}, 97102);
    const jage::ecs::Entity cam = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(cam)->position = {8, 30, 8};
    world.get<jage::scene::Transform>(cam)->rotation = down;
    rn::Camera* c = world.get<rn::Camera>(cam);
    c->fov = 60; c->msaa = 1; c->clear_flags = rn::CameraClearFlags::SolidColor; c->clear_color = {1, 0, 1, 1};
    rn::RenderSettings s;
    s.width = s.height = 64;
    s.msaa = 1;
    s.post = false;
    s.shadows = false;
    s.scene_clipmap = rn::SceneClipmapTier::Off;
    // the pixels of the particle quad, the graph's plane and the ground, rows top down (the image's top is -z)
    struct Pixel { const char* what; int x, y; };
    const Pixel kPixels[] = {{"the particle material", 22, 32}, {"the lit graph", 41, 32}, {"the world terrain", 32, 43}};
    const jage::test::TempDir log_tmp("debug-entries.log", false);
    jage::shaders::set_request_log(log_tmp.path());
    std::vector<std::uint8_t> plain, view;
    JAGE_CHECK(renderer.render_to_image(world, s, plain, error));
    for (const auto& [file, entry] : logged_entries(log_tmp.path())) {
        if (!debug_view_entry(entry)) continue;
        std::printf("    a frame without a debug view asked %s %s\n", file.c_str(), entry.c_str());
        JAGE_CHECK(false);
    }
    jage::shaders::set_request_log(log_tmp.path());
    s.debug_view = 2;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, s, view, error));
    const std::vector<std::pair<std::string, std::string>> debug_entries = logged_entries(log_tmp.path());
    jage::shaders::set_request_log("");
    std::set<std::string> asked;
    for (const auto& [file, entry] : debug_entries) if (debug_view_entry(entry)) asked.insert(file.starts_with("sg_") ? "graph " + entry : file + " " + entry);
    for (const char* want : {"particles.slang fsMainDebug", "terrain_cdlod.slang fsTerrainDebug", "graph fsMainDebug"}) {
        if (!asked.contains(want)) std::printf("    the frame with debug view 2 did not ask %s\n", want);
        JAGE_CHECK(asked.contains(want));
    }
    // view 2: the world normal, up, as (0.5, 1, 0.5); the plain frame shows the lit surface
    const std::uint8_t up[3] = {srgb8(0.5f), srgb8(1.0f), srgb8(0.5f)};
    JAGE_CHECK(plain.size() == 64u * 64u * 4u && view.size() == plain.size());
    if (plain.size() != 64u * 64u * 4u || view.size() != plain.size()) return;
    for (const Pixel& px : kPixels) {
        const std::size_t i = (static_cast<std::size_t>(px.y) * 64u + static_cast<std::size_t>(px.x)) * 4u;
        bool shows = true, plain_differs = false;
        for (std::size_t ch = 0; ch < 3; ++ch) {
            shows = shows && std::abs(static_cast<int>(view[i + ch]) - static_cast<int>(up[ch])) <= 3;
            plain_differs = plain_differs || std::abs(static_cast<int>(plain[i + ch]) - static_cast<int>(up[ch])) > 24;
        }
        std::printf("    %s: view 2 %u %u %u, plain %u %u %u, the normal %u %u %u\n", px.what, view[i], view[i + 1], view[i + 2], plain[i], plain[i + 1], plain[i + 2], up[0], up[1], up[2]);
        JAGE_CHECK(shows && plain_differs);
    }
}

// Every shader debug view in 1..39 maps via debug_view_group to the exact JAGE_DEBUG_GROUP block in lighting.slang (or lit.slang for view 27).
JAGE_TEST(shaderentries, every_shader_debug_view_matches_its_lighting_group) {
    const std::string lib = jage::shaders::engine_library_path();
    std::string lighting, lit;
    JAGE_CHECK(p::read_text(p::join(p::join(lib, "renderer"), "lighting.slang"), lighting));
    JAGE_CHECK(p::read_text(p::join(p::join(lib, "renderer"), "lit.slang"), lit));
    const std::size_t fn_pos = lighting.find("public float4 debug_color(");
    JAGE_CHECK(fn_pos != std::string::npos);
    if (fn_pos == std::string::npos) return;
    std::string group_text[rn::kDebugViewGroupCount];
    for (std::uint8_t g = 0; g < rn::kDebugViewGroupCount; ++g) {
        const std::string tag = (g == 0 ? "#if JAGE_DEBUG_GROUP == 0" : "#elif JAGE_DEBUG_GROUP == " + std::to_string(g));
        const std::size_t start = lighting.find(tag, fn_pos);
        JAGE_CHECK(start != std::string::npos);
        if (start == std::string::npos) return;
        std::size_t end = g + 1 < rn::kDebugViewGroupCount ? lighting.find("#elif JAGE_DEBUG_GROUP == " + std::to_string(g + 1), start + tag.size())
                                                           : lighting.find("return float4(1, 0, 1, 1);", start + tag.size());
        JAGE_CHECK(end != std::string::npos && end > start);
        if (end == std::string::npos) return;
        group_text[g] = lighting.substr(start, end - start);
    }
    const auto handles_mode = [&](std::uint8_t g, std::uint32_t v) {
        const std::string needle = "mode == " + std::to_string(v) + "u";
        if (group_text[g].find(needle) != std::string::npos) return true;
        if (v >= 5u && v <= 7u && group_text[g].find("mode >= 5u && mode <= 7u") != std::string::npos) return true;
        return false;
    };
    std::uint32_t shader_views = 0;
    for (std::uint32_t v = 1u; v <= 39u; ++v) {
        rn::RenderSettings rs;
        rs.debug_view = v;
        if (rn::shader_debug_view(rs) == 0u) continue;
        ++shader_views;
        const std::uint8_t g = rn::debug_view_group(v);
        JAGE_CHECK(g < rn::kDebugViewGroupCount);
        if (v == 27u) {
            JAGE_CHECK(g == 0u && lit.find("gCamera.debug_view == 27u") != std::string::npos);
            continue;
        }
        bool matched_own = handles_mode(g, v);
        bool matched_other = false;
        for (std::uint8_t o = 0; o < rn::kDebugViewGroupCount; ++o) {
            if (o != g && handles_mode(o, v)) matched_other = true;
        }
        if (!matched_own || matched_other) std::printf("    view %u -> group %u: own=%d other=%d\n", v, g, matched_own ? 1 : 0, matched_other ? 1 : 0);
        JAGE_CHECK(matched_own && !matched_other);
    }
    // reverse check: every mode == <N>u literal inside debug_color maps back to its own group
    for (std::uint8_t g = 0; g < rn::kDebugViewGroupCount; ++g) {
        std::size_t pos = 0;
        while ((pos = group_text[g].find("mode == ", pos)) != std::string::npos) {
            pos += 8;
            std::uint32_t v = 0;
            while (pos < group_text[g].size() && group_text[g][pos] >= '0' && group_text[g][pos] <= '9') {
                v = v * 10u + static_cast<std::uint32_t>(group_text[g][pos] - '0');
                ++pos;
            }
            if (v != 0u) JAGE_CHECK(rn::debug_view_group(v) == g);
        }
    }
    std::printf("    %u shader debug views pinned against %u JAGE_DEBUG_GROUP blocks\n", shader_views, static_cast<unsigned>(rn::kDebugViewGroupCount));
    JAGE_CHECK(shader_views == 28u);
}

// Views that do not apply to a surface (27 non-stochastic), unknown modes (40), and view 28 on texture-slot devices draw magenta.
JAGE_TEST(shaderentries, non_applicable_and_unknown_debug_views_draw_magenta) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    auto check_magenta = [](jage::rhi::Device& device, const char* label, std::uint32_t view) {
        rn::Renderer renderer(device);
        std::string error;
        const bool inited = init_renderer(renderer, error);
        JAGE_CHECK(inited);
        if (!inited) return;
        rn::GpuMaterial mat;
        mat.base_color[0] = 0.7f; mat.base_color[1] = 0.7f; mat.base_color[2] = 0.7f;
        const std::uint32_t mat_id = renderer.materials().add("debug-magenta/lit", mat, "Lit", false, false);
        const std::uint32_t cube_id = renderer.meshes().add_primitive("debug-magenta/cube", rn::make_cube(2.0f));
        jage::ecs::World world;
        const jage::ecs::Entity box = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<jage::scene::Transform>(box)->position = {0, 0, 0};
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(box);
        mr->mesh.id = 97200; mr->material.id = 97201;
        renderer.bind_mesh(97200, cube_id);
        renderer.bind_material(97201, mat_id);
        const jage::ecs::Entity sun = world.create<jage::scene::Transform, rn::Light>();
        world.get<jage::scene::Transform>(sun)->rotation = {0.35f, 0.25f, 0.0f, 0.90f};
        rn::Light* l = world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional; l->intensity = 3.0f; l->shadows = true;
        const jage::ecs::Entity cam = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(cam)->position = {0, 0, 4};
        rn::Camera* c = world.get<rn::Camera>(cam);
        c->msaa = 1; c->clear_flags = rn::CameraClearFlags::SolidColor; c->clear_color = {0, 0, 0, 1};
        rn::RenderSettings s;
        s.width = s.height = 32;
        s.msaa = 1;
        s.post = false;
        s.shadows = true;
        s.scene_clipmap = rn::SceneClipmapTier::Off;
        s.debug_view = view;
        world.advance_tick();
        std::vector<std::uint8_t> rgba;
        JAGE_CHECK(renderer.render_to_image(world, s, rgba, error));
        JAGE_CHECK(rgba.size() == 32u * 32u * 4u);
        if (rgba.size() != 32u * 32u * 4u) return;
        const std::size_t idx = (16u * 32u + 16u) * 4u;
        const std::uint8_t r = rgba[idx], g = rgba[idx + 1], b = rgba[idx + 2];
        std::printf("    %s: center (%u, %u, %u)\n", label, r, g, b);
        JAGE_CHECK(r >= 245 && g <= 10 && b >= 245);
    };
    check_magenta(*dev, "view 27 non-stochastic", 27u);
    check_magenta(*dev, "view 40 unknown", 40u);
    if (std::unique_ptr<jage::rhi::Device> gl30 = jage::test::create_gles_device(jage::rhi::DeviceClass::Gl30, "view 28 on texture slots")) {
        check_magenta(*gl30, "view 28 texture-slot GL30", 28u);
    }
}

// The views draw an unlit material as Lit draws a rough dielectric of its colour, through the one debug_color call of Lit's stages.
JAGE_TEST(shaderentries, an_unlit_material_shows_a_view_as_a_rough_dielectric) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    rn::GpuMaterial rough, unlit;
    for (rn::GpuMaterial* m : {&rough, &unlit}) { m->base_color[0] = 0.7f; m->base_color[1] = 0.4f; m->base_color[2] = 0.2f; m->metallic = 0.0f; m->smoothness = 0.0f; }
    unlit.metallic = 1.0f; unlit.smoothness = 0.9f;  // an unlit surface has neither
    unlit.flags = rn::kUnlit;
    const std::uint32_t ids[2] = {renderer.materials().add("view/rough", rough, "Lit", false, false), renderer.materials().add("view/unlit", unlit, "Unlit", false, false)};
    renderer.bind_mesh(97210, renderer.meshes().add_primitive("view/cube", rn::make_cube(2.0f)));
    jage::ecs::World world;
    const jage::ecs::Entity box = world.create<jage::scene::Transform, rn::MeshRenderer>();
    world.get<jage::scene::Transform>(box)->rotation = {0.2f, 0.35f, 0.0f, 0.915f};
    world.get<rn::MeshRenderer>(box)->mesh.id = 97210; world.get<rn::MeshRenderer>(box)->material.id = 97211;
    const jage::ecs::Entity sun = world.create<jage::scene::Transform, rn::Light>();
    world.get<jage::scene::Transform>(sun)->rotation = {0.35f, 0.25f, 0.0f, 0.90f};
    world.get<rn::Light>(sun)->kind = rn::LightKind::Directional; world.get<rn::Light>(sun)->intensity = 0.6f;
    const jage::ecs::Entity cam = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(cam)->position = {0, 0, 4};
    rn::Camera* c = world.get<rn::Camera>(cam);
    c->msaa = 1; c->clear_flags = rn::CameraClearFlags::SolidColor; c->clear_color = {0, 0, 0, 1};
    for (const std::uint32_t view : {30u, 31u, 32u, 33u}) {
        rn::RenderSettings s;
        s.width = s.height = 32; s.msaa = 1; s.post = false; s.shadows = false; s.scene_clipmap = rn::SceneClipmapTier::Off;
        s.debug_view = view;
        std::vector<std::uint8_t> px[2];
        for (int k = 0; k < 2; ++k) {
            renderer.bind_material(97211, ids[k]);
            world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(world, s, px[k], error));
        }
        int worst = 0;
        for (std::size_t i = 0; i < px[0].size() && i < px[1].size(); ++i) worst = std::max(worst, std::abs(int(px[0][i]) - int(px[1][i])));
        const std::size_t centre = (16u * 32u + 16u) * 4u;
        JAGE_CHECK(px[0].size() == 32u * 32u * 4u && px[1].size() == px[0].size());
        if (px[1].size() <= centre) return;
        std::printf("    view %u: %u %u %u at the centre, off by %d at most\n", view, unsigned(px[1][centre]), unsigned(px[1][centre + 1]), unsigned(px[1][centre + 2]), worst);
        JAGE_CHECK(worst <= 1);
    }
}

namespace {
// A feature that records nothing at `at`: after the opaques it gives the sky a pass of its own, after the sky it splits the forward pass
struct NothingAt final : rn::RendererFeature {
    rn::RenderPassEvent at;
    std::string label;
    NothingAt(rn::RenderPassEvent e, std::string n) : at(e), label(std::move(n)) {}
    std::string_view name() const noexcept override { return label; }
    rn::RenderPassEvent event() const noexcept override { return at; }
    bool requires_motion_depth() const noexcept override { return false; }
    bool writes_camera_color() const noexcept override { return false; }
    void record(rn::FeatureFrame& frame) override { (void)frame; }
};
}  // namespace

// The sky at the end of the opaques' pass draws the same pixels as the sky in a pass of its own
JAGE_TEST(environment, the_sky_drawn_with_the_opaques_matches_its_own_pass) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    renderer.bind_skybox(94, rn::default_sky());
    const jage::ecs::TypeId et[] = {jage::ecs::type_id<rn::Environment>()};
    world.get<rn::Environment>(world.create(et))->skybox.id = 94;
    rn::RenderSettings settings = rn::test_scene_settings();
    renderer.add_feature(std::make_unique<NothingAt>(rn::RenderPassEvent::AfterRenderingSkybox, "after-sky"));
    std::vector<std::uint8_t> merged, separate;
    JAGE_CHECK(renderer.render_to_image(world, settings, merged, error) && renderer.stats().skybox && renderer.stats().sky_with_opaques);
    renderer.add_feature(std::make_unique<NothingAt>(rn::RenderPassEvent::AfterRenderingOpaques, "after-opaques"));
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, separate, error) && renderer.stats().skybox && !renderer.stats().sky_with_opaques);
    JAGE_CHECK(!merged.empty() && merged == separate);
}

JAGE_TEST(scene, mirrored_single_sided_mesh_draws_front_facing) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    // single-sided cube facing camera at z = 3, mirrored along X (det < 0)
    const std::uint32_t mesh_idx = renderer.meshes().add_primitive("test/affine-cube", rn::make_cube(1.5f));
    renderer.bind_mesh(9100, mesh_idx);
    rn::GpuMaterial m{};
    m.sampler = renderer.textures().sampler();
    m.smoothness = 0.0f;
    m.base_color[0] = 0.9f; m.base_color[1] = 0.05f; m.base_color[2] = 0.05f; m.base_color[3] = 1.0f;
    const std::uint32_t mat_idx = renderer.materials().add("test/affine-red", m, "Lit", false, false);
    renderer.bind_material(9101, mat_idx);
    jage::ecs::World world;
    const jage::ecs::TypeId cam_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity cam = world.create(cam_t);
    world.get<jage::scene::Transform>(cam)->position = {0, 0, 3};
    const jage::ecs::TypeId light_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity light = world.create(light_t);
    rn::Light* l = world.get<rn::Light>(light);
    l->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*l, 3.0f);
    l->shadows = false;
    world.get<rn::Camera>(cam)->clear_color = {0.09f, 0.1f, 0.13f, 1.0f};
    const jage::ecs::TypeId mesh_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity q = world.create(mesh_t);
    world.get<jage::scene::Transform>(q)->scale = {-1, 1, 1};
    world.get<rn::MeshRenderer>(q)->mesh.id = 9100;
    world.get<rn::MeshRenderer>(q)->material.id = 9101;
    rn::RenderSettings settings;
    settings.width = 64;
    settings.height = 64;
    settings.shadows = false;
    std::vector<std::uint8_t> rgba;
    JAGE_CHECK(renderer.render_to_image(world, settings, rgba, error));
    const std::size_t c = (32u * 64u + 32u) * 4u;
    // centre pixel must hit the red single-sided cube front face (flipped bucket), not culled/backface
    JAGE_CHECK(!renderer.buckets().empty() && renderer.buckets()[0].flipped);
    JAGE_CHECK(rgba.size() == 64u * 64u * 4u && rgba[c] > rgba[c + 2] + 30u);
}

// TRS, mirrored (det = -1) and sheared+mirrored (det < 0) normal-mapped single-sided cubes match reference on CPU & GPU cull across forward, shadow, depth-normals and occlusion.
JAGE_TEST(scene, affine_transforms_scene_matches_reference_across_cull_and_passes) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    const std::uint32_t cube_mesh = renderer.meshes().add_primitive("test/affine-ref-cube", rn::make_cube(1.2f));
    const std::uint32_t plane_mesh = renderer.meshes().add_primitive("test/affine-ref-plane", rn::make_plane(14.0f, 1));
    renderer.bind_mesh(9200, cube_mesh);
    renderer.bind_mesh(9201, plane_mesh);
    // sloped tangent-space normal map (+X tilt) to verify mirrored tangent handedness
    std::vector<std::uint8_t> nmap(16u * 16u * 4u, 255u);
    for (std::size_t i = 0; i < 16u * 16u; ++i) {
        nmap[i * 4 + 0] = 200u;
        nmap[i * 4 + 1] = 160u;
        nmap[i * 4 + 2] = 220u;
        nmap[i * 4 + 3] = 255u;
    }
    const std::uint32_t ntex = renderer.textures().add_rgba8("test/affine-normal", 16, 16, nmap, false);
    rn::GpuMaterial m_cube{};
    m_cube.sampler = renderer.textures().sampler();
    m_cube.bump_map = ntex;
    m_cube.normal_scale = 1.0f;
    m_cube.smoothness = 0.25f;
    m_cube.base_color[0] = 0.85f; m_cube.base_color[1] = 0.30f; m_cube.base_color[2] = 0.20f; m_cube.base_color[3] = 1.0f;
    const std::uint32_t mat_cube = renderer.materials().add("0000000000009202", m_cube, "Lit", false, false);
    rn::GpuMaterial m_ground{};
    m_ground.sampler = renderer.textures().sampler();
    m_ground.smoothness = 0.1f;
    m_ground.base_color[0] = 0.45f; m_ground.base_color[1] = 0.48f; m_ground.base_color[2] = 0.50f; m_ground.base_color[3] = 1.0f;
    const std::uint32_t mat_ground = renderer.materials().add("0000000000009203", m_ground, "Lit", false, false);
    renderer.bind_material(9202, mat_cube);
    renderer.bind_material(9203, mat_ground);
    jage::ecs::World world;
    const jage::ecs::TypeId cam_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity cam = world.create(cam_t);
    world.get<jage::scene::Transform>(cam)->position = {0, 1.8f, 6.0f};
    world.get<jage::scene::Transform>(cam)->rotation = rn::quat_from_euler_degrees(-12, 0, 0);
    world.get<rn::Camera>(cam)->clear_color = {0.10f, 0.12f, 0.16f, 1.0f};
    const jage::ecs::TypeId light_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity light = world.create(light_t);
    world.get<jage::scene::Transform>(light)->position = {0, 6, 4};
    world.get<jage::scene::Transform>(light)->rotation = rn::quat_from_euler_degrees(-35, 30, 0);
    rn::Light* sun = world.get<rn::Light>(light);
    sun->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*sun, 2.5f);
    sun->shadows = true;
    const jage::ecs::TypeId mesh_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity floor = world.create(mesh_t);
    world.get<rn::MeshRenderer>(floor)->mesh.id = 9201;
    world.get<rn::MeshRenderer>(floor)->material.id = 9203;
    // left: identity TRS
    const jage::ecs::Entity e_trs = world.create(mesh_t);
    world.get<jage::scene::Transform>(e_trs)->position = {-2.2f, 0.6f, 0.0f};
    world.get<rn::MeshRenderer>(e_trs)->mesh.id = 9200;
    world.get<rn::MeshRenderer>(e_trs)->material.id = 9202;
    // centre: mirrored TRS (det = -1)
    const jage::ecs::Entity e_mir = world.create(mesh_t);
    world.get<jage::scene::Transform>(e_mir)->position = {0.0f, 0.6f, 0.0f};
    world.get<jage::scene::Transform>(e_mir)->scale = {-1.0f, 1.0f, 1.0f};
    world.get<rn::MeshRenderer>(e_mir)->mesh.id = 9200;
    world.get<rn::MeshRenderer>(e_mir)->material.id = 9202;
    // right: sheared + mirrored AffineTransform (det < 0)
    const jage::ecs::Entity e_sh = world.create<jage::scene::Transform, jage::scene::AffineTransform, rn::MeshRenderer>();
    const double sm[12] = {-1.0, 0.0, 0.0, 0.35, 1.0, 0.0, 0.0, 0.0, 1.0, 2.2, 0.6, 0.0};
    for (int i = 0; i < 12; ++i) world.get<jage::scene::AffineTransform>(e_sh)->matrix[i] = sm[i];
    world.get<rn::MeshRenderer>(e_sh)->mesh.id = 9200;
    world.get<rn::MeshRenderer>(e_sh)->material.id = 9202;
    rn::AmbientOcclusionSettings ao{};
    ao.temporal = false;
    renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(ao));
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.width = 160;
    settings.height = 90;
    settings.shadows = true;
    settings.sun_shadow_cache = false;
    settings.environment_amortised = false;
    settings.occlusion = rn::Occlusion::On;
    settings.indirect = true;
    settings.cull_stage = rn::CullStage::Cpu;
    std::size_t warn_count = 0, err_count = 0;
    auto count_diag = [](const jage::core::Diagnostic& d, void* u) {
        auto* p = static_cast<std::pair<std::size_t*, std::size_t*>*>(u);
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "renderer") ++(*p->first);
        if (d.severity == jage::core::Severity::Error && d.subsystem == "renderer") ++(*p->second);
    };
    std::vector<std::uint8_t> warm, img_cpu, img_gpu, searched;
    settings.sun_visibility = false;
    JAGE_CHECK(renderer.render_to_image(world, settings, searched, error));
    settings.sun_visibility = true;
    for (std::uint32_t f = 0; f < renderer.still_frames(); ++f) JAGE_CHECK(renderer.render_to_image(world, settings, warm, error));
    std::pair<std::size_t*, std::size_t*> counters{&warn_count, &err_count};
    jage::core::set_diagnostic_sink(count_diag, &counters);
    JAGE_CHECK(renderer.render_to_image(world, settings, img_cpu, error));
    std::uint32_t cpu_flipped = 0, cpu_unflipped = 0;
    for (const rn::Bucket& b : renderer.buckets()) {
        if (b.material == mat_cube) { if (b.flipped) ++cpu_flipped; else ++cpu_unflipped; }
    }
    settings.cull_stage = rn::CullStage::Gpu;
    JAGE_CHECK(renderer.render_to_image(world, settings, img_gpu, error));
    jage::test::install_sink();
    JAGE_CHECK(warn_count == 0 && err_count == 0);
    JAGE_CHECK(img_cpu.size() == 160u * 90u * 4u && jage::rhi::compare_reference(img_cpu, img_gpu, 0) == 0);
    // verify flipped bucket split: cube material splits into unflipped and flipped buckets on both CPU and GPU stages
    std::uint32_t gpu_flipped = 0, gpu_unflipped = 0;
    for (const rn::Bucket& b : renderer.buckets()) {
        if (b.material == mat_cube) { if (b.flipped) ++gpu_flipped; else ++gpu_unflipped; }
    }
    JAGE_CHECK(cpu_flipped == 1 && cpu_unflipped == 1 && gpu_flipped >= 1 && gpu_unflipped >= 1);
    const std::string ref_file = std::string(JAGE_RENDERER_REFS) + "/affine-transforms.rgba";
    std::vector<std::uint8_t> ref;
    const bool metal = dev->capabilities().backend == jage::rhi::Backend::Metal;
    JAGE_CHECK(rn::fill_test::shadow_difference("affine search / pass", settings.width, searched, img_cpu) <= (metal ? 1 : 4));
    if (jage::test::load_reference(ref_file, img_cpu, ref, metal)) {
        const std::size_t diff = jage::rhi::compare_reference(img_cpu, ref, metal ? 1 : 4);
        const std::size_t max_diff = metal ? 0u : (160u * 90u * 4u) / 200u;
        if (diff > max_diff) { std::printf("    %s: %zu bytes beyond threshold (max %zu)\n", ref_file.c_str(), diff, max_diff); jage::test::keep_actual(ref_file, img_cpu); }
        JAGE_CHECK(diff <= max_diff);
    }
}

// Flipped shader census rules: standalone unset Renderer (with bind_project_assets), unlocked session, read-only pack fallback, DerivedMaterial sync, and additive read-only updates.
JAGE_TEST(scene, flipped_census_standalone_unlocked_and_readonly_modes) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    // 1. Standalone unset Renderer using bind_project_assets stays unset
    {
        const jage::test::TempDir td("renderer-flipped-unset");
        const std::string root = jage::platform::join(td.path(), "game");
        jage::scene::Project proj;
        std::string err;
        JAGE_CHECK(jage::scene::Project::create(root, "UnsetProj", err));
        JAGE_CHECK(proj.open(root, err));
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(proj.load_document("main", doc, issues, err));
        rn::Renderer renderer(*dev);
        const bool inited = init_renderer(renderer, err);
        JAGE_CHECK(inited);
        if (!inited) return;
        JAGE_CHECK(rn::bind_project_assets(renderer, proj, doc, err));
        JAGE_CHECK(!renderer.census_flipped_configured());
        const std::uint32_t cube = renderer.meshes().add_primitive("test/unset-cube", rn::make_cube(1.2f));
        rn::GpuMaterial m{};
        m.sampler = renderer.textures().sampler();
        m.smoothness = 0.0f;
        m.base_color[0] = 0.9f; m.base_color[1] = 0.1f; m.base_color[2] = 0.1f; m.base_color[3] = 1.0f;
        const std::uint32_t mat = renderer.materials().add("000000000000aaaa", m, "Lit", false, false);
        renderer.bind_mesh(9300, cube);
        renderer.bind_material(9301, mat);
        jage::ecs::World w;
        const jage::ecs::Entity cam = w.create<jage::scene::Transform, rn::Camera>();
        w.get<jage::scene::Transform>(cam)->position = {0, 0, 3};
        const jage::ecs::Entity sun = w.create<jage::scene::Transform, rn::Light>();
        rn::set_reference_intensity(*w.get<rn::Light>(sun), 2.5f);
        w.get<rn::Light>(sun)->shadows = true;
        const jage::ecs::Entity obj = w.create<jage::scene::Transform, rn::MeshRenderer>();
        w.get<jage::scene::Transform>(obj)->scale = {-1, 1, 1};
        w.get<rn::MeshRenderer>(obj)->mesh.id = 9300;
        w.get<rn::MeshRenderer>(obj)->material.id = 9301;
        rn::AmbientOcclusionSettings ao{};
    ao.temporal = false;
    renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(ao));
        rn::RenderSettings st;
        st.width = 64; st.height = 64; st.shadows = true; st.occlusion = rn::Occlusion::On;
        struct Said { std::mutex lock; std::vector<std::string> lines; } said;
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            if (d.subsystem != "renderer" || (d.severity != jage::core::Severity::Warning && d.severity != jage::core::Severity::Error)) return;
            Said& to = *static_cast<Said*>(u);
            const std::lock_guard<std::mutex> hold(to.lock);
            to.lines.push_back(std::string(d.severity == jage::core::Severity::Error ? "error: " : "warning: ") + std::string(d.message));
        }, &said);
        std::vector<std::uint8_t> rgba;
        JAGE_CHECK(renderer.render_to_image(w, st, rgba, err));
        jage::test::install_sink();
        for (const std::string& line : said.lines) std::printf("    the frame said: %s\n", line.c_str());
        JAGE_CHECK(said.lines.empty());
        JAGE_CHECK(!renderer.buckets().empty() && renderer.buckets()[0].flipped);
    }
    // 2. Unlocked vs read-only census, DerivedMaterial sync, and additive read-only update on both CPU and GPU cull stages
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        rn::Renderer renderer(*dev);
        std::string err;
        const bool inited = init_renderer(renderer, err);
        JAGE_CHECK(inited);
        if (!inited) return;
        const std::uint32_t cube = renderer.meshes().add_primitive("test/census-cube", rn::make_cube(1.2f));
        rn::GpuMaterial m{};
        m.sampler = renderer.textures().sampler();
        m.smoothness = 0.0f;
        m.base_color[0] = 0.9f; m.base_color[1] = 0.1f; m.base_color[2] = 0.1f; m.base_color[3] = 1.0f;
        const std::uint32_t mat_a = renderer.materials().add("0000000000001111", m, "Lit", false, false);
        const std::uint32_t mat_b = renderer.materials().add("0000000000002222", m, "Lit", false, false);
        renderer.bind_mesh(9400, cube);
        renderer.bind_material(9401, mat_a);
        renderer.bind_material(9402, mat_b);
        const std::uint64_t pb = renderer.create_property_block();
        renderer.property_block(pb)->set_color("_BaseColor", {0.2f, 0.8f, 0.2f, 1.0f});
        const std::string init_keys[] = {"0000000000001111"};
        renderer.set_census_flipped_materials(init_keys, false);
        jage::ecs::World w;
        const jage::ecs::Entity cam = w.create<jage::scene::Transform, rn::Camera>();
        w.get<jage::scene::Transform>(cam)->position = {0, 0, 4};
        const jage::ecs::Entity sun = w.create<jage::scene::Transform, rn::Light>();
        rn::set_reference_intensity(*w.get<rn::Light>(sun), 2.5f);
        w.get<rn::Light>(sun)->shadows = true;
        const jage::ecs::Entity ea = w.create<jage::scene::Transform, rn::MeshRenderer>();
        w.get<jage::scene::Transform>(ea)->position = {-1.2f, 0, 0};
        w.get<jage::scene::Transform>(ea)->scale = {-1, 1, 1};
        w.get<rn::MeshRenderer>(ea)->mesh.id = 9400; w.get<rn::MeshRenderer>(ea)->material.id = 9401;
        const jage::ecs::Entity eb = w.create<jage::scene::Transform, rn::MeshRenderer, rn::MaterialOverride>();
        w.get<jage::scene::Transform>(eb)->position = {1.2f, 0, 0};
        w.get<jage::scene::Transform>(eb)->scale = {-1, 1, 1};
        w.get<rn::MeshRenderer>(eb)->mesh.id = 9400; w.get<rn::MeshRenderer>(eb)->material.id = 9402;
        w.get<rn::MaterialOverride>(eb)->block = pb;
        rn::AmbientOcclusionSettings ao{};
        ao.temporal = false;
        renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(ao));
        rn::RenderSettings st;
        st.width = 64; st.height = 64; st.shadows = true; st.occlusion = rn::Occlusion::On;
        st.cull_stage = stage;
        st.indirect = true;
        std::size_t warns = 0, errs = 0;
        std::pair<std::size_t*, std::size_t*> cnt{&warns, &errs};
        auto sink = [](const jage::core::Diagnostic& d, void* u) {
            auto* p = static_cast<std::pair<std::size_t*, std::size_t*>*>(u);
            if (d.subsystem == "renderer" && d.severity == jage::core::Severity::Warning && d.message.find("flipped shader census") != std::string_view::npos) ++(*p->first);
            if (d.subsystem == "renderer" && d.severity == jage::core::Severity::Error) ++(*p->second);
        };
        // unlocked: mat_a flagged (0 warns), mat_b+override unflagged (1 warn, still draws flipped, 0 errors)
        jage::core::set_diagnostic_sink(sink, &cnt);
        std::vector<std::uint8_t> rgba;
        JAGE_CHECK(renderer.render_to_image(w, st, rgba, err));
        jage::test::install_sink();
        JAGE_CHECK(warns == 1 && errs == 0);
        for (const rn::Bucket& b : renderer.buckets()) JAGE_CHECK(b.flipped);
        // read-only: mat_a flagged (flipped=true), mat_b+override unflagged (1 warn, falls back to flipped=false, 0 errors)
        renderer.set_census_flipped_materials(init_keys, true);
        JAGE_CHECK(renderer.census_flipped_read_only());
        warns = errs = 0;
        jage::core::set_diagnostic_sink(sink, &cnt);
        JAGE_CHECK(renderer.render_to_image(w, st, rgba, err));
        jage::test::install_sink();
        JAGE_CHECK(warns == 1 && errs == 0);
        bool saw_a_flipped = false, saw_b_unflipped = false;
        for (const rn::Bucket& b : renderer.buckets()) {
            if (b.material == mat_a && b.flipped) saw_a_flipped = true;
            if (b.material != mat_a && !b.flipped) saw_b_unflipped = true;
        }
        JAGE_CHECK(saw_a_flipped && saw_b_unflipped);
        // additive update preserves read_only=true and refreshes already-cached DerivedMaterial
        const std::string added[] = {"0000000000002222"};
        renderer.add_census_flipped_materials(added);
        JAGE_CHECK(renderer.census_flipped_read_only());
        warns = errs = 0;
        jage::core::set_diagnostic_sink(sink, &cnt);
        JAGE_CHECK(renderer.render_to_image(w, st, rgba, err));
        jage::test::install_sink();
        JAGE_CHECK(warns == 0 && errs == 0);
        for (const rn::Bucket& b : renderer.buckets()) JAGE_CHECK(b.flipped);
    }
}

namespace {
// Runs the readonly-pack flipped-census check on `dev`, stopping with `err` when renderer.init fails.
bool run_flipped_census_readonly_pack(jage::rhi::Device& dev, std::span<const std::string> flipped, const std::string& m_chunk, const std::string& m_prefab, std::string& err) {
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        rn::Renderer renderer(dev);
        err.clear();
        if (!renderer.init(err)) {
            if (err.empty()) err = "renderer.init failed";
            return false;
        }
        const std::uint32_t cube = renderer.meshes().add_primitive("test/pack-cube", rn::make_cube(1.2f));
        rn::GpuMaterial gm{};
        gm.sampler = renderer.textures().sampler();
        gm.smoothness = 0.0f;
        const std::uint32_t mat_chunk = renderer.materials().add(m_chunk, gm, "Lit", false, false);
        const std::uint32_t mat_prefab = renderer.materials().add(m_prefab, gm, "Lit", false, false);
        renderer.bind_mesh(9600, cube);
        renderer.bind_material(9601, mat_chunk);
        renderer.bind_material(9602, mat_prefab);
        renderer.set_census_flipped_materials(flipped, true);
        rn::AmbientOcclusionSettings ao{};
        ao.temporal = false;
        renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(ao));
        rn::RenderSettings st;
        st.width = 64; st.height = 64; st.shadows = true; st.occlusion = rn::Occlusion::On;
        st.cull_stage = stage;
        st.indirect = true;
        // baseline census frame (neither m_chunk nor m_prefab drawn) followed by census enumeration
        jage::ecs::World base_w;
        const jage::ecs::Entity cam0 = base_w.create<jage::scene::Transform, rn::Camera>();
        base_w.get<jage::scene::Transform>(cam0)->position = {0, 0, 4};
        const jage::ecs::Entity sun0 = base_w.create<jage::scene::Transform, rn::Light>();
        rn::set_reference_intensity(*base_w.get<rn::Light>(sun0), 2.5f);
        base_w.get<rn::Light>(sun0)->shadows = true;
        std::vector<std::uint8_t> rgba;
        JAGE_CHECK(renderer.render_to_image(base_w, st, rgba, err));
        (void)renderer.census(st, mesh_census());
        const std::uint32_t late_before = renderer.late_pipelines();
        // runtime draw of previously unvisited chunk material and unplaced prefab material under det < 0
        const jage::ecs::Entity ec = base_w.create<jage::scene::Transform, rn::MeshRenderer>();
        base_w.get<jage::scene::Transform>(ec)->position = {-1.2f, 0, 0};
        base_w.get<jage::scene::Transform>(ec)->scale = {-1, 1, 1};
        base_w.get<rn::MeshRenderer>(ec)->mesh.id = 9600; base_w.get<rn::MeshRenderer>(ec)->material.id = 9601;
        const jage::ecs::Entity ep = base_w.create<jage::scene::Transform, rn::MeshRenderer>();
        base_w.get<jage::scene::Transform>(ep)->position = {1.2f, 0, 0};
        base_w.get<jage::scene::Transform>(ep)->scale = {-1, 1, 1};
        base_w.get<rn::MeshRenderer>(ep)->mesh.id = 9600; base_w.get<rn::MeshRenderer>(ep)->material.id = 9602;
        std::size_t warns = 0, errs = 0;
        std::pair<std::size_t*, std::size_t*> cnt{&warns, &errs};
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            auto* c = static_cast<std::pair<std::size_t*, std::size_t*>*>(u);
            if (d.subsystem == "renderer" && d.severity == jage::core::Severity::Warning && d.message.find("flipped shader census") != std::string_view::npos) ++(*c->first);
            if (d.subsystem == "renderer" && d.severity == jage::core::Severity::Error) ++(*c->second);
        }, &cnt);
        JAGE_CHECK(renderer.render_to_image(base_w, st, rgba, err));
        jage::test::install_sink();
        JAGE_CHECK(renderer.late_pipelines() == late_before && warns == 0 && errs == 0 && !renderer.buckets().empty());
        bool saw_chunk = false, saw_prefab = false;
        for (const rn::Bucket& b : renderer.buckets()) {
            JAGE_CHECK(b.flipped);
            if (b.material == mat_chunk) saw_chunk = true;
            if (b.material == mat_prefab) saw_prefab = true;
        }
        JAGE_CHECK(saw_chunk && saw_prefab);
    }
    return true;
}

class RefusingShaderDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    RefusingShaderDevice(std::unique_ptr<jage::rhi::Device> inner, jage::rhi::Capabilities caps)
        : ForwardingDevice(std::move(inner), "refusing-shader"), caps_(std::move(caps)) {}
    const jage::rhi::Capabilities& capabilities() const noexcept override { return caps_; }
    std::unique_ptr<jage::rhi::ShaderObject> create_shader(const jage::rhi::ShaderDesc&) override {
        ++create_shader_calls;
        return nullptr;
    }
    std::uint32_t create_shader_calls = 0;

private:
    jage::rhi::Capabilities caps_;
};
}  // namespace

// Read-only shader census pre-warms flipped CW pipelines for unvisited mirrored chunks and unplaced mirrored prefabs with 0 runtime pipeline builds.
JAGE_TEST(scene, flipped_census_readonly_pack_zero_late_pipelines_for_unvisited_chunk_and_unplaced_prefab) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-tests", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::test::TempDir td("renderer-flipped-pack");
    const std::string root = jage::platform::join(td.path(), "game");
    std::string err;
    jage::scene::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = jage::scene::Distribution{8, 8, 8, 8, 25};
    spec.colliders = jage::scene::Distribution{4, 4, 4, 4, 13};
    jage::scene::WorldReport wrep;
    JAGE_CHECK(jage::scene::generate_synthetic_world(root, spec, wrep, err));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/materials")));
    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/chunk_m.material.json"), "{\"shader\":\"Lit\",\"double_sided\":false}\n"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/materials/prefab_m.material.json"), "{\"shader\":\"Lit\",\"double_sided\":false}\n"));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    const auto chunk_rec = db.find_path("materials/chunk_m.material.json");
    const auto prefab_rec = db.find_path("materials/prefab_m.material.json");
    JAGE_CHECK(chunk_rec != nullptr && prefab_rec != nullptr);
    if (!chunk_rec || !prefab_rec) return;
    const std::string m_chunk = chunk_rec->id.str();
    const std::string m_prefab = prefab_rec->id.str();
    jage::scene::Project proj;
    JAGE_CHECK(proj.open(root, err));
    // unvisited chunk (1,1) carries mirrored m_chunk
    {
        jage::scene::WorldGrid g; g.cell = 64; g.count_x = g.count_z = 2;
        std::string cdir;
        JAGE_CHECK(proj.scene_path("world/" + g.key_of(1, 1), "", cdir, err));
        jage::scene::Document cdoc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(cdoc.load(cdir, issues));
        jage::scene::Entity& ce = cdoc.create("UnvisitedMirrored", {});
        ce.components["AffineTransform"] = jage::core::json::Value(jage::core::json::Object{{"matrix", jage::core::json::Value(jage::core::json::Array{
            jage::core::json::Value(-1.0), jage::core::json::Value(0.0), jage::core::json::Value(0.0),
            jage::core::json::Value(0.2), jage::core::json::Value(1.0), jage::core::json::Value(0.0),
            jage::core::json::Value(0.0), jage::core::json::Value(0.0), jage::core::json::Value(1.0),
            jage::core::json::Value(80.0), jage::core::json::Value(0.0), jage::core::json::Value(80.0)
        })}});
        ce.components["MeshRenderer"] = jage::core::json::Value(jage::core::json::Object{{"material", jage::core::json::Value(m_chunk)}});
        JAGE_CHECK(cdoc.save(cdir, issues, false));
    }
    // unplaced prefab (kind == "prefab", never placed in any scene) carries mirrored m_prefab
    {
        JAGE_CHECK(proj.add_document("mirrored_prefab", "prefab", false, false, &err));
        jage::scene::Document pdoc;
        pdoc.set_kind(jage::scene::DocumentKind::Prefab);
        jage::scene::Entity& pe = pdoc.create("MirroredLeaf", {});
        pe.components["Transform"] = jage::core::json::Value(jage::core::json::Object{{"scale", jage::core::json::Value(jage::core::json::Array{
            jage::core::json::Value(-1.0), jage::core::json::Value(1.0), jage::core::json::Value(1.0)
        })}});
        pe.components["MeshRenderer"] = jage::core::json::Value(jage::core::json::Object{{"material", jage::core::json::Value(m_prefab)}});
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(proj.save_document("mirrored_prefab", pdoc, issues, err));
        JAGE_CHECK(proj.save(err));
    }
    // build WorldIndex v6 so collect_project_flipped_materials reads section 8 for unvisited chunks
    {
        jage::streaming::BuildOptions bo;
        jage::streaming::BuildResult br;
        JAGE_CHECK(jage::streaming::build_world_index(proj, "world", bo, br, err));
        const std::string idx_path = jage::streaming::default_index_path(proj, "world");
        JAGE_CHECK(p::create_directories(idx_path.substr(0, idx_path.rfind('/'))) && p::write_file(idx_path, br.bytes));
    }
    const std::vector<std::string> flipped = rn::collect_project_flipped_materials(proj, db);
    JAGE_CHECK(std::find(flipped.begin(), flipped.end(), m_chunk) != flipped.end());
    JAGE_CHECK(std::find(flipped.begin(), flipped.end(), m_prefab) != flipped.end());
    {
        const jage::jobs::ScopedStart pool(4);
        const std::shared_ptr<rn::FlippedScan> beside = rn::FlippedScan::start(std::string(proj.folder()));
        const std::int64_t until = p::monotonic_ns() + 60'000'000'000;
        while (!beside->done() && p::monotonic_ns() < until) p::sleep_ns(1'000'000);
        JAGE_CHECK(beside->done() && beside->take() == flipped);
    }
    const bool ok = run_flipped_census_readonly_pack(*dev, flipped, m_chunk, m_prefab, err);
    if (!ok) std::printf("    renderer.init failed: %s\n", err.c_str());
    JAGE_CHECK(ok);
}

// A refusing device whose renderer.init fails ends the readonly-pack helper with an error and no crash.
JAGE_TEST(scene, flipped_census_readonly_pack_stops_without_crash_when_renderer_init_fails) {
    const std::string m_chunk = "000000000000c111", m_prefab = "000000000000f222";
    const std::vector<std::string> flipped = {m_chunk, m_prefab};
    jage::rhi::DeviceDesc nd;
    nd.backend = jage::rhi::Backend::Null;
    nd.prefer_native = false;
    std::unique_ptr<jage::rhi::Device> null_dev = jage::rhi::create_device(nd);
    JAGE_CHECK(null_dev != nullptr);
    if (!null_dev) return;
    std::string err;
    JAGE_CHECK(!run_flipped_census_readonly_pack(*null_dev, flipped, m_chunk, m_prefab, err));
    JAGE_CHECK(!err.empty() && err.find("native backend") != std::string::npos);
    // census on an uninitialised renderer returns 0 rather than dereferencing null state
    {
        rn::Renderer uninited(*null_dev);
        rn::RenderSettings st;
        st.width = 64; st.height = 64;
        JAGE_CHECK(uninited.census(st, rn::ShaderCensus{}) == 0);
    }
    // mid-init refusal on a native device that refuses shader creation stops cleanly without crashing
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("renderer-tests", true);
    if (native) {
        const jage::rhi::Capabilities caps = native->capabilities();
        RefusingShaderDevice refusing(std::move(native), caps);
        err.clear();
        const jage::test::StartRefusalExpected expected;
        JAGE_CHECK(!run_flipped_census_readonly_pack(refusing, flipped, m_chunk, m_prefab, err));
        JAGE_CHECK(!err.empty() && err.find("create_shader failed") != std::string::npos);
        JAGE_CHECK(refusing.create_shader_calls > 0);
    }
}

JAGE_TEST(materials, replacing_a_graph_with_a_plain_material_drops_its_sampler_bindings) {
    jage::rhi::DeviceDesc dd;
    dd.prefer_native = false;
    auto dev = jage::rhi::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (!dev) return;
    rn::TextureStore textures(*dev);
    rn::MaterialStore store(*dev);
    const std::uint32_t words[16] = {textures.white(), 7u, 0u, 0u, 9u};
    const std::uint32_t texture[] = {0}, state[] = {4};
    const auto graph = store.add_graph("swap", {}, "ShaderGraph:swap", false, false, words, texture, {}, rn::MaterialStore::kAnyWindow, state);
    JAGE_CHECK(store.graph_texture_words(graph).size() == 1 && store.graph_sampler_state_words(graph).size() == 1);
    const auto before = store.sampler_indices();
    JAGE_CHECK(std::find(before.begin(), before.end(), 7u) != before.end());
    const auto revision = store.revision(graph);
    JAGE_CHECK(store.add_graph("swap", {}, "ShaderGraph:swap", false, false, words, texture, {}, rn::MaterialStore::kAnyWindow, state) == graph && store.revision(graph) == revision);
    JAGE_CHECK(store.add_graph("swap", {}, "ShaderGraph:swap", false, false, words, texture) == graph && store.revision(graph) > revision && store.graph_sampler_state_words(graph).empty());
    const auto plain = store.add("swap", {}, "Lit", false, false);
    JAGE_CHECK(plain == graph);
    JAGE_CHECK(store.graph_texture_words(plain).empty() && store.graph_sampler_state_words(plain).empty());
    const auto after = store.sampler_indices();
    JAGE_CHECK(std::find(after.begin(), after.end(), 7u) == after.end());
}

// a graph material's texture samplers are material samplers too: a sampler rule change keeps their states and the property block follows
JAGE_TEST(materials, a_graph_materials_texture_samplers_follow_a_sampler_rule_change) {
    jage::rhi::DeviceDesc dd;
    dd.prefer_native = false;
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (!dev) return;
    rn::TextureStore textures(*dev);
    rn::MaterialStore store(*dev);
    jage::assets::SamplerSettings rock;
    rock.filter = jage::assets::TextureFilter::Trilinear;
    rock.aniso = 8;
    std::vector<std::uint32_t> words(12, 0);  // one texture property: index, sampler, texel size, tiling and offset
    words[0] = textures.white();
    words[1] = textures.material_sampler(rock);
    const std::uint32_t texture_words[] = {0};
    const std::uint32_t material = store.add_graph("graph", rn::GpuMaterial{}, "ShaderGraph:1", false, false, words, texture_words);
    auto sampler = [&] { return store.graph_properties()[store.record(material)->graph_properties * 4 + 1]; };
    auto in_use = [&] { const std::vector<std::uint32_t> v = store.sampler_indices(); return std::find(v.begin(), v.end(), sampler()) != v.end(); };
    JAGE_CHECK(in_use());
    for (int i = 0; i < 4; ++i) {
        store.remap_samplers(textures.set_anisotropic_filtering(i % 2 == 0 ? jage::assets::AnisotropicFiltering::ForceEnable : jage::assets::AnisotropicFiltering::Disable, store.sampler_indices()));
        JAGE_CHECK(textures.material_sampler_count() == 1 && sampler() == textures.material_sampler(rock) && in_use());
    }
}

// A full bindless sampler table: each refusal is reported once, and rule changes never grow the sampler cache.
JAGE_TEST(materials, the_material_sampler_cache_reports_a_full_sampler_table_and_stays_bounded) {
    jage::rhi::DeviceDesc dd;
    dd.prefer_native = false;
    dd.bindless_samplers = 8;
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    if (!dev) return;
    struct Capture { std::vector<std::string> errors; } capture;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { if (d.severity == jage::core::Severity::Error) static_cast<Capture*>(user)->errors.emplace_back(d.message); }, &capture);
    rn::TextureStore textures(*dev);  // takes two entries (the engine's samplers)
    rn::MaterialStore store(*dev);
    auto state = [](std::uint32_t i) { jage::assets::SamplerSettings s; s.mip_bias = static_cast<float>(i) * 0.25f; return s; };
    std::vector<std::uint32_t> indices;
    for (std::uint32_t i = 0; i < 9; ++i) indices.push_back(textures.material_sampler(state(i), "texture-" + std::to_string(i) + ".png"));
    // six fit beside the engine's two; the other three read the engine's sampler, each reported once
    JAGE_CHECK(textures.refused_samplers() == 3 && capture.errors.size() == 3);
    JAGE_CHECK(indices[5] != textures.sampler() && indices[6] == textures.sampler() && indices[8] == textures.sampler());
    JAGE_CHECK(!capture.errors.empty() && capture.errors[0].find("texture-6.png") != std::string::npos && capture.errors[0].find("mip bias 1.5") != std::string::npos && capture.errors[0].find("bindless sampler table full") != std::string::npos);
    JAGE_CHECK(textures.material_sampler(state(7), "again.png") == textures.sampler() && capture.errors.size() == 3);  // a refused state is reported once
    // a rule change keeps the two states a material uses (the table is full, so they keep the previous samplers)
    rn::GpuMaterial m;
    m.sampler = indices[0];
    m.bump_sampler = indices[1];
    const std::uint32_t mat = store.add("two-samplers", m, "Lit", false, false);
    JAGE_CHECK(store.sampler_indices().size() == 2);
    auto frames = [&] { for (int f = 0; f < 4; ++f) { dev->begin_frame(); dev->end_frame(); } };  // destroyed samplers leave the table past the frames in flight
    store.remap_samplers(textures.set_anisotropic_filtering(jage::assets::AnisotropicFiltering::ForceEnable, store.sampler_indices()));
    JAGE_CHECK(textures.material_sampler_count() == 2 && textures.refused_samplers() == 5 && capture.errors.size() == 5 && store.record(mat)->sampler == indices[0] && store.record(mat)->bump_sampler == indices[1]);
    frames();
    // with room again, rule changes back and forth: the cache stays at the two states, the record follows
    for (int i = 0; i < 6; ++i) {
        const std::uint32_t before = store.record(mat)->sampler;
        store.remap_samplers(textures.set_anisotropic_filtering(i % 2 == 0 ? jage::assets::AnisotropicFiltering::Disable : jage::assets::AnisotropicFiltering::ForceEnable, store.sampler_indices()));
        frames();
        JAGE_CHECK(textures.material_sampler_count() == 2 && store.record(mat)->sampler != before && store.record(mat)->sampler == textures.material_sampler(state(0)) && store.record(mat)->bump_sampler == textures.material_sampler(state(1)));
    }
    JAGE_CHECK(textures.refused_samplers() == 5 && capture.errors.size() == 5);
    // the table has room for new states again
    JAGE_CHECK(textures.material_sampler(state(20), "late.png") != textures.sampler() && textures.refused_samplers() == 5);
    jage::test::install_sink();
}

// The instance store walks the extract's chunks over the frame's instances: chunks past the list or out of order are a named failure, never a read past it.
JAGE_TEST(materials, chunks_that_no_longer_cover_the_instances_are_named) {
    const rn::Extractor::Span ok[] = {{1, 0, 4, false}, {2, 4, 3, false}};
    JAGE_CHECK(rn::extract_spans_mismatch(ok, 7).empty() && rn::extract_spans_mismatch(ok, 9).empty());
    const std::string past = rn::extract_spans_mismatch(ok, 6);
    JAGE_CHECK(past.find("chunk 2 spans instances 4 to 7 of 6") != std::string::npos);
    const rn::Extractor::Span overlapping[] = {{1, 0, 4, false}, {2, 3, 2, false}};
    JAGE_CHECK(!rn::extract_spans_mismatch(overlapping, 9).empty());
}

// `jage image compare` reports the metric of perceptual_difference, judges a rule by its exit code and writes the sheet
JAGE_TEST(cli, the_image_command_compares_by_the_perceptual_metric) {
    const jage::test::TempDir dir_tmp_4("image-compare", false);
    const std::string& dir = dir_tmp_4.path();
    JAGE_CHECK(p::create_directories(dir));
    jage::assets::Image a, b;
    a.width = b.width = 48; a.height = b.height = 32; a.format = b.format = jage::assets::PixelFormat::RGBA8;
    for (std::uint32_t y = 0; y < 32; ++y) for (std::uint32_t x = 0; x < 48; ++x) {
        const std::uint8_t c[4] = {static_cast<std::uint8_t>(x * 5), static_cast<std::uint8_t>(y * 7), static_cast<std::uint8_t>((x ^ y) * 9), 255};
        a.pixels.insert(a.pixels.end(), c, c + 4);
        const std::uint8_t d[4] = {static_cast<std::uint8_t>(std::min(255u, x * 5 + 6)), c[1], c[2], 255};
        b.pixels.insert(b.pixels.end(), d, d + 4);
    }
    const std::string pa = p::join(dir, "a.png"), pb = p::join(dir, "b.png"), sheet = p::join(dir, "sheet.png");
    JAGE_CHECK(p::write_file(pa, jage::assets::encode_png(a)) && p::write_file(pb, jage::assets::encode_png(b)));
    const rn::PerceptualDifference d = rn::perceptual_difference(a.pixels, b.pixels, 48, 32);
    const std::string_view args[] = {"image", "compare", pa, pb, "--json", "--sheet", sheet};
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res));
    jage::core::json::Value v;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(res.stdout_text, v, perr));
    JAGE_CHECK(std::fabs(v.find("mssim")->as_double() - d.mssim) < 1e-9 && std::fabs(v.find("delta_e_mean")->as_double() - d.delta_e_mean) < 1e-9 && std::fabs(v.find("delta_e_over")->as_double() - d.delta_e_over) < 1e-9);
    std::vector<std::uint8_t> bytes;
    jage::assets::Image s;
    std::string error;
    JAGE_CHECK(p::read_file(sheet, bytes) && jage::assets::decode_image(bytes, s, error) && s.width == 144 && s.height == 32);
    const std::string loose = std::to_string(d.mssim - 0.01) + "," + std::to_string(d.delta_e_mean + 0.1) + ",1", tight = std::to_string(d.mssim + 1e-3) + ",100,1";
    const std::string_view within_rule[] = {"image", "compare", pa, pb, "--rule", loose};
    const std::string_view outside_rule[] = {"image", "compare", pa, pb, "--rule", tight};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, within_rule, res));
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, outside_rule, res, 3));
    // a region judges only its pixels: c is a on the left half and b on the right
    jage::assets::Image c = a;
    for (std::size_t i = 0; i < c.pixels.size(); i += 4) if ((i / 4) % 48 >= 24) c.pixels[i] = b.pixels[i];
    const std::string pc = p::join(dir, "c.png");
    JAGE_CHECK(p::write_file(pc, jage::assets::encode_png(c)));
    const std::string_view left[] = {"image", "compare", pa, pc, "--rule", "0.999999,0,0", "--region", "0,0,24,32"};
    const std::string_view right[] = {"image", "compare", pa, pc, "--rule", "0.999999,0,0", "--region", "24,0,24,32"};
    const std::string_view outside[] = {"image", "compare", pa, pc, "--region", "40,0,24,32"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, left, res));
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, right, res, 3));
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, outside, res, 2));
    (void)p::remove_directory(dir);
}

JAGE_TEST(grading, the_perceptual_metric_follows_its_published_definitions) {
    // Sharma, Wu and Dalal's supplementary pairs 1 to 3, 7, 9, 11, 13, 15 (hue wrap, zero chroma) and 16 to 20
    struct Pair { rn::Lab x, y; double expected; };
    const Pair pairs[] = {{{50, 2.6772, -79.7751}, {50, 0, -82.7485}, 2.0425}, {{50, 3.1571, -77.2803}, {50, 0, -82.7485}, 2.8615}, {{50, 2.8361, -74.0200}, {50, 0, -82.7485}, 3.4412},
                          {{50, 0, 0}, {50, -1, 2}, 2.3669}, {{50, 2.49, -0.001}, {50, -2.49, 0.0009}, 7.1792}, {{50, 2.49, -0.001}, {50, -2.49, 0.0011}, 7.2195}, {{50, -0.001, 2.49}, {50, 0.0009, -2.49}, 4.8045}, {{50, -0.001, 2.49}, {50, 0.0011, -2.49}, 4.7461},
                          {{50, 2.5, 0}, {50, 0, -2.5}, 4.3065}, {{50, 2.5, 0}, {73, 25, -18}, 27.1492}, {{50, 2.5, 0}, {61, -5, 29}, 22.8977}, {{50, 2.5, 0}, {56, -27, -3}, 31.9030}, {{50, 2.5, 0}, {58, 24, 15}, 19.4535}};
    for (const Pair& pr : pairs) {
        JAGE_CHECK(std::abs(rn::delta_e_2000(pr.x, pr.y) - pr.expected) < 1e-4);
        JAGE_CHECK(std::abs(rn::delta_e_2000(pr.y, pr.x) - pr.expected) < 1e-4);
    }
    const rn::Lab white = rn::srgb8_to_lab(255, 255, 255), black = rn::srgb8_to_lab(0, 0, 0), red = rn::srgb8_to_lab(255, 0, 0);
    JAGE_CHECK(std::abs(white.l - 100) < 0.01 && std::abs(white.a) < 0.01 && std::abs(white.b) < 0.01 && std::abs(black.l) < 1e-9);
    JAGE_CHECK(std::abs(red.l - 53.2408) < 0.01 && std::abs(red.a - 80.0925) < 0.01 && std::abs(red.b - 67.2032) < 0.01);
    const std::uint8_t grey[3] = {128, 128, 128}, grey_up[3] = {129, 128, 128}, grey_far[3] = {140, 128, 128};
    JAGE_CHECK(rn::delta_e_2000_srgb8(grey, grey) == 0 && rn::delta_e_2000_srgb8(grey, grey_up) < 1.0 && rn::delta_e_2000_srgb8(grey, grey_far) > rn::kVisibleDeltaE);
    // SSIM of two flat greys is the luminance term alone: (2 a b + C1) / (a^2 + b^2 + C1)
    auto flat = [](std::uint8_t v) { std::vector<std::uint8_t> img(32 * 32 * 4, v); for (std::size_t i = 3; i < img.size(); i += 4) img[i] = 255; return img; };
    const double c1 = (0.01 * 255) * (0.01 * 255);
    const rn::PerceptualDifference flats = rn::perceptual_difference(flat(100), flat(120), 32, 32);
    JAGE_CHECK(std::abs(flats.mssim - (2 * 100.0 * 120.0 + c1) / (100.0 * 100.0 + 120.0 * 120.0 + c1)) < 1e-9);
    // a gradient with a texture: equal images are exact, a one-pixel shift and a flattened copy are not
    std::vector<std::uint8_t> ramp(64 * 64 * 4), shifted(64 * 64 * 4), blurred(64 * 64 * 4);
    for (std::size_t y = 0; y < 64; ++y)
        for (std::size_t x = 0; x < 64; ++x)
            for (std::size_t c = 0; c < 4; ++c) {
                auto value = [&](std::size_t xx) { return static_cast<std::uint8_t>(c == 3 ? 255 : (xx * 4 + y * 2 + ((xx / 4 + y / 4) % 2) * 60 + c * 10) % 256); };
                ramp[(y * 64 + x) * 4 + c] = value(x);
                shifted[(y * 64 + x) * 4 + c] = value(x + 1);
                blurred[(y * 64 + x) * 4 + c] = c == 3 ? 255 : 128;
            }
    const rn::PerceptualDifference same = rn::perceptual_difference(ramp, ramp, 64, 64), moved = rn::perceptual_difference(ramp, shifted, 64, 64), flattened = rn::perceptual_difference(ramp, blurred, 64, 64);
    JAGE_CHECK(same.mssim == 1.0 && same.delta_e_mean == 0 && same.delta_e_max == 0 && same.delta_e_over == 0);
    JAGE_CHECK(moved.mssim < 0.9 && flattened.mssim < 0.1 && moved.delta_e_mean > 0);
    // a size mismatch and an image under the 11 x 11 window report the worst values
    JAGE_CHECK(rn::perceptual_difference(ramp, flat(10), 64, 64).mssim == 0 && rn::perceptual_difference(flat(1), flat(1), 8, 8).delta_e_over == 1);
}

// Skybox, sky map, environment bake, shadow and AO passes leave no declared buffer parameter unset under RHI validation.
JAGE_TEST(scene, skybox_sky_map_shadow_and_ao_passes_leave_no_declared_buffer_unset) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-unset-buffers", true);
    if (!jage::test::require_graphics_device(dev, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    const bool inited = init_renderer(renderer, error);
    JAGE_CHECK(inited);
    if (!inited) return;
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    rn::AmbientOcclusionSettings ao;
    ao.temporal = true;
    renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(ao));
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.width = 160;
    settings.height = 90;
    settings.msaa = 1;
    settings.shadows = true;
    settings.ambient_occlusion = rn::AmbientOcclusionForm::Half;
    settings.water_weather_tier = rn::WaterWeatherTier::Low;  // exercises the sky map bake alongside the skybox and environment bake

    const jage::test::RhiErrors rhi_errors;
    std::vector<std::uint8_t> rgba;
    const bool frame1 = renderer.render_to_image(world, settings, rgba, error);
    const bool baked_env = renderer.stats().environment_baked;
    const bool baked_map = renderer.stats().sky_map_baked;
    const bool ran_ao = renderer.stats().ambient_occlusion != rn::AmbientOcclusionForm::Off;
    const bool frame2 = renderer.render_to_image(world, settings, rgba, error);  // second frame exercises temporal AO history
    std::printf("%s", rhi_errors.text().c_str());
    JAGE_CHECK(frame1 && frame2 && baked_env && baked_map && ran_ao);
    JAGE_CHECK(rhi_errors.text().empty());
}
