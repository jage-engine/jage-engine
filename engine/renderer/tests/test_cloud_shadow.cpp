// The clouds' shadow map at every main-light site of the shader library (manual 15, "The clouds' shadow").
#include <array>
#include <cmath>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "jage/jobs/jobs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/material_types.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/skin.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/transform.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/water/render.hpp"
#include "jage/water/water.hpp"

namespace {
namespace rn = jage::renderer;
namespace r = jage::rhi;
namespace sg = jage::shadergraph;
namespace json = jage::core::json;
namespace wa = jage::water;
namespace e = jage::ecs;
using jage::scene::Transform;

constexpr float kDepth = 3.0f;   // the cloud's optical depth towards the light
constexpr float kUndim = 2.0f;   // 1 / the even dimming the light carries
enum class Sky : std::uint8_t { None, Cloud, Gap };

// a map of two texels, the cloud west of its centre and the gap east of it, the centre a kilometre beside the object
class MapFeature final : public rn::RendererFeature {
public:
    MapFeature(r::TextureHandle map, const Sky& sky) : map_(map), sky_(sky) {}
    [[nodiscard]] std::string_view name() const noexcept override { return "test-cloud-shadow"; }
    [[nodiscard]] rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRenderingShadows; }
    [[nodiscard]] bool requires_motion_depth() const noexcept override { return false; }
    [[nodiscard]] bool writes_camera_color() const noexcept override { return false; }
    void prepare(rn::Renderer& renderer, const rn::RenderSettings& settings) override {
        (void)settings;
        if (sky_ == Sky::None) return;
        rn::Renderer::CloudShadow c;
        c.texture = map_;
        c.map[0] = (sky_ == Sky::Cloud ? 1000.0f : -1000.0f) - renderer.render_origin().x;
        c.map[3] = 1.0f;  // past a metre from the centre the warp is at the map's edge
        c.sun[1] = 1.0f;
        c.sun[3] = kUndim;
        c.shell[0] = 4000.0f;
        c.shell[1] = 5000.0f;
        renderer.set_cloud_shadow(c);
    }
    void record(rn::FeatureFrame& f) override {
        if (f.renderer.cloud_shadow() != nullptr) f.renderer.set_cloud_shadow_id(f.graph.import_texture(map_, r::ResourceState::ShaderRead, "test-cloud-shadow"));
    }
private:
    r::TextureHandle map_;
    const Sky& sky_;
};

std::uint32_t lit(rn::Renderer& rnd, const char* key, bool skin) {
    rn::DiffusionProfile prof;
    prof.thickness_remap = {0.0f, 0.02f};
    rnd.materials().bind_diffusion_profile("profiles/cloud-shadow.diffusion.json", prof, &rnd.textures());
    rn::MaterialAsset m;
    m.name = key;
    m.shader = "Lit";
    m.surface.base_color = {0.8f, 0.6f, 0.5f, 1.0f};
    m.surface.environment_reflections = false;
    m.surface.skin = skin;
    if (skin) m.surface.diffusion_profile = jage::schema::intern("profiles/cloud-shadow.diffusion.json");
    std::vector<std::string> issues;
    const std::uint32_t index = rn::add_material_asset(rnd.materials(), rnd.textures(), key, m, {}, issues);
    JAGE_CHECK(issues.empty());
    return index;
}

// an Unlit graph whose colour is a hand-written function of the position and the normal
std::uint32_t hand_lit(rn::Renderer& rnd, const char* key, const char* body) {
    sg::Graph g = sg::new_graph(key, sg::TargetMaterial::Unlit);
    std::string error, pos, nrm, cf, out;
    const auto world = [] { json::Object o; o.emplace_back("space", json::Value("world")); return json::Value(std::move(o)); };
    JAGE_CHECK(sg::add_node(g, "Position", 0, 0, world(), pos, error) && sg::add_node(g, "NormalVector", 0, 0, world(), nrm, error));
    const auto port = [](std::int64_t id, const char* name) {
        json::Object o;
        o.emplace_back("id", json::Value(id)); o.emplace_back("name", json::Value(name)); o.emplace_back("type", json::Value("vector3"));
        return json::Value(std::move(o));
    };
    json::Object s;
    s.emplace_back("function", json::Value("HandLit"));
    s.emplace_back("source_type", json::Value("string"));
    s.emplace_back("body", json::Value(body));
    s.emplace_back("inputs", json::Value(json::Array{port(0, "PositionWS"), port(1, "NormalWS")}));
    s.emplace_back("outputs", json::Value(json::Array{port(2, "Out")}));
    JAGE_CHECK(sg::add_node(g, "CustomFunction", 0, 0, json::Value(std::move(s)), cf, error));
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") out = b;
    JAGE_CHECK(sg::connect(g, pos, 0, cf, 0, error) && sg::connect(g, nrm, 0, cf, 1, error) && sg::connect(g, cf, 2, out, 0, error));
    std::vector<std::string> issues;
    const std::uint32_t index = rn::add_graph_material(rnd.materials(), rnd.textures(), key, g, key, sg::default_material(g, key, key), rn::MaterialTextureLoader{}, sg::GenerateOptions{}, issues);
    JAGE_CHECK(issues.empty());
    return index;
}

// a Lit graph of the transmission mode: lit from behind, only the light it lets through reaches the camera
std::uint32_t leaf(rn::Renderer& rnd, const char* key) {
    rn::DiffusionProfile prof;
    prof.scatter_distance = 0.006f;
    prof.thickness_remap = {0.0f, 0.02f};
    rnd.materials().bind_diffusion_profile("profiles/cloud-leaf.diffusion.json", prof, &rnd.textures());
    sg::Graph g = sg::new_graph(key, sg::TargetMaterial::Lit);
    std::string error, block, prop, node;
    JAGE_CHECK(sg::set_target(g, "subsurface", json::Value("transmission"), error) && sg::add_block(g, "SurfaceDescription.Thickness", block, error) &&
               sg::add_property(g, "float", "Thick", "_Thick", prop, error));
    json::Object named;
    named.emplace_back("property", json::Value(prop));
    JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(std::move(named)), node, error) && sg::connect(g, node, 0, block, 0, error));
    json::Object props, mat;
    props.emplace_back("_Thick", json::Value(0.05));
    props.emplace_back("diffusion_profile", json::Value("profiles/cloud-leaf.diffusion.json"));
    mat.emplace_back("shader", json::Value("ShaderGraph"));
    mat.emplace_back("properties", json::Value(std::move(props)));
    std::vector<std::string> issues;
    const std::uint32_t index = rn::add_graph_material(rnd.materials(), rnd.textures(), key, g, key, json::Value(std::move(mat)), {}, {}, issues);
    JAGE_CHECK(issues.empty());
    return index;
}
}  // namespace

// Every site that takes the main light takes it through the map: under the cloud and in the gap the frame, lit by that light alone, is the
// unshadowed one times the light's transmission over the even dimming.
JAGE_TEST(lit, every_main_light_site_takes_the_clouds) {
    const std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("renderer-cloud-shadow", true);
    if (!jage::test::require_graphics_device(dev, "lit.every_main_light_site_takes_the_clouds")) return;
    const bool jobs_here = !jage::jobs::started();
    if (jobs_here) jage::jobs::start();
    // a texture slots device keeps the even dimming (manual 07, "Texture slots")
    const bool capable = rn::Renderer::cloud_shadow_capable(*dev);
    const double depth = static_cast<double>(kDepth), undim = static_cast<double>(kUndim);
    const double under = capable ? undim * (std::exp(-depth) + 0.5 * std::exp(-0.5 * depth) + 0.25 * std::exp(-0.25 * depth)) / 1.75 : 1.0, gap = capable ? undim : 1.0;
    // half floats: 3.0 and 0.0
    const std::array<std::uint16_t, 2> texels{0x4200, 0x0000};
    r::TextureDesc td;
    td.width = 2;
    td.height = 1;
    td.format = r::Format::R16Float;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    td.upload_state = r::ResourceState::ShaderRead;
    td.name = "test-cloud-shadow";
    const r::TextureHandle map = dev->create_texture(td, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(texels.data()), sizeof texels));
    JAGE_CHECK(map.valid());

    struct Site {
        const char* name;
        std::function<std::uint32_t(rn::Renderer&)> material;  // none: the lake
        rn::ShEvaluation sh;                                   // Mixed draws Lit's reduced variants, whose main light is shade_main_light
        bool behind;                                           // the light behind the object
    };
    const Site sites[] = {
        {"lighting.slang shade_clustered", [](rn::Renderer& x) { return lit(x, "cloud-shadow/lit", false); }, rn::ShEvaluation::PerPixel, false},
        {"lighting.slang shade_main_light", [](rn::Renderer& x) { return lit(x, "cloud-shadow/lit", false); }, rn::ShEvaluation::Mixed, false},
        {"skin.slang skin_shade_clustered", [](rn::Renderer& x) { return lit(x, "cloud-shadow/skin", true); }, rn::ShEvaluation::PerPixel, false},
        {"skin.slang skin_shade_main_light", [](rn::Renderer& x) { return lit(x, "cloud-shadow/skin", true); }, rn::ShEvaluation::Mixed, false},
        {"skin.slang skin_transmission_clustered", [](rn::Renderer& x) { return leaf(x, "cloud-shadow/leaf"); }, rn::ShEvaluation::PerPixel, true},
        {"shadergraph.slang sg_main_light", [](rn::Renderer& x) { return hand_lit(x, "cloud-shadow/main", "float3 c; float s; float3 l = sg_main_light(PositionWS, NormalWS, c, s); Out = c * s * saturate(dot(l, NormalWS));"); },
         rn::ShEvaluation::PerPixel, false},
        {"shadergraph.slang sg_light_translucency", [](rn::Renderer& x) { return hand_lit(x, "cloud-shadow/through", "Out = sg_light_translucency(PositionWS, NormalWS, 0.0, 1.0, 1.0, 0.0, 1.0);"); }, rn::ShEvaluation::PerPixel, true},
        {"water.slang", nullptr, rn::ShEvaluation::PerPixel, true},
    };
    for (const Site& site : sites) {
        rn::Renderer rnd(*dev);
        std::string error;
        JAGE_CHECK(rnd.init(error));
        const bool lake = site.material == nullptr;
        if (lake) { wa::attach_renderer(rnd); wa::link_water_components(); }
        rn::link_renderer_components();
        Sky sky = Sky::None;
        rnd.add_feature(std::make_unique<MapFeature>(map, sky));
        e::World w;
        // the main light alone: no ambient, no reflection, a black background
        const e::Entity env = w.create<rn::Environment>();
        w.get<rn::Environment>(env)->ambient_intensity = 0;
        w.get<rn::Environment>(env)->reflection_intensity = 0;
        const e::Entity sun = w.create<Transform, rn::Light>();
        w.get<Transform>(sun)->rotation = lake ? rn::quat_from_euler_degrees(45.0f, 180.0f, 0.0f) : rn::quat_from_euler_degrees(20.0f, site.behind ? 180.0f : 0.0f, 0.0f);
        rn::Light& light = *w.get<rn::Light>(sun);
        light.kind = rn::LightKind::Directional;
        // the lake's sun shines from below: level water lets 0.15 of what a wave would through and has neither glint nor lit body
        rn::set_reference_intensity(light, lake ? 8.0f : 1.0f);
        light.shadows = false;
        const e::Entity cam = w.create<Transform, rn::Camera>();
        w.get<Transform>(cam)->position = lake ? jage::schema::Vec3{0, 11, 8} : jage::schema::Vec3{0, 0, 2};
        if (lake) w.get<Transform>(cam)->rotation = rn::quat_from_euler_degrees(-45.0f, 0.0f, 0.0f);
        w.get<rn::Camera>(cam)->clear_flags = rn::CameraClearFlags::SolidColor;
        w.get<rn::Camera>(cam)->clear_color = {0, 0, 0, 1};
        w.get<rn::Camera>(cam)->main = true;
        if (lake) {
            const e::Entity body = w.create<Transform, wa::Water>();
            w.get<Transform>(body)->position = {0, -2, 0};
            wa::Water& water = *w.get<wa::Water>(body);
            water.size = {60, 10, 60};
            water.deep_color = {1, 1, 1, 1};
        } else {
            rnd.bind_mesh(0x7A01, rnd.meshes().add_primitive("cloud-shadow-box", rn::make_cube(1.0f)));
            rnd.bind_material(0x7A02, site.material(rnd));
            const e::Entity box = w.create<Transform, rn::MeshRenderer>();
            w.get<Transform>(box)->scale = {1.0f, 1.0f, 0.01f};
            w.get<rn::MeshRenderer>(box)->mesh.id = 0x7A01;
            w.get<rn::MeshRenderer>(box)->material.id = 0x7A02;
        }
        w.advance_tick();
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 64;
        s.height = 64;
        s.msaa = 1;
        s.post = false;
        s.shadows = false;
        s.contact_shadows = rn::ContactShadowsTier::Off;
        s.skin_scatter = rn::SkinScatterTier::Lookup;
        s.sh_evaluation = site.sh;
        s.time_seconds = 3;
        const auto frame = [&](Sky state) {
            sky = state;
            std::vector<float> px;
            // the first frame of a lake makes its materials
            JAGE_CHECK(rnd.render_to_float(w, s, px, error) && rnd.render_to_float(w, s, px, error));
            return px;
        };
        const std::vector<float> none = frame(Sky::None), cloud = frame(Sky::Cloud), clear = frame(Sky::Gap);
        double sum[3] = {0, 0, 0}, worst = 0, brightest = 0;
        for (std::size_t i = 1; i < none.size(); i += 4) {
            const double n = static_cast<double>(none[i]), c = static_cast<double>(cloud[i]), g = static_cast<double>(clear[i]);
            sum[0] += n;
            sum[1] += c;
            sum[2] += g;
            brightest = std::max(brightest, n);
            // a site's specular and diffuse light alike: no lit pixel off the two shares
            if (n > 0.01) worst = std::max({worst, std::fabs(c / n - under), std::fabs(g / n - gap)});
        }
        std::printf("    %s: brightest %.4f, under the cloud %.4f (expected %.4f), in the gap %.4f (expected %.4f), worst pixel off by %.4f\n", site.name, brightest, sum[1] / std::max(sum[0], 1e-9), under,
                    sum[2] / std::max(sum[0], 1e-9), gap, worst);
        JAGE_CHECK(brightest > 0.02);
        JAGE_CHECK(std::fabs(sum[1] / std::max(sum[0], 1e-9) - under) < 0.01 && std::fabs(sum[2] / std::max(sum[0], 1e-9) - gap) < 0.02);
        JAGE_CHECK(worst < 0.04);
        if (lake) wa::detach_renderer(rnd);
    }
    dev->destroy(map);
    JAGE_CHECK(dev->gpu_errors() == 0u);
    if (jobs_here) jage::jobs::stop();
}
