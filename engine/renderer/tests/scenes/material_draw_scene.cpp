#include "jage/renderer/texture_draw_scene.hpp"
#include "jage/core/command_part.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "material_slots.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {

constexpr std::uint32_t kSceneSize = 64;

std::uint8_t unorm8(float v) noexcept { return core::saturate_cast<std::uint8_t>(std::round(std::clamp(v, 0.0f, 1.0f) * 255.0f)); }

// A deterministic linear RGBA8 source: a red and green ramp with a blue checker, opaque.
std::uint64_t make_source(Renderer& renderer) {
    constexpr std::uint32_t kS = 32;
    const std::uint64_t id = renderer.create_texture("material-draw-source", kS, kS, TextureFormat::RGBA8, true, false);
    if (id == 0) return 0;
    RuntimeTexture& t = *renderer.runtime_texture(id);
    for (std::uint32_t y = 0; y < kS; ++y)
        for (std::uint32_t x = 0; x < kS; ++x) {
            const float checker = ((x / 8 + y / 8) % 2 == 0) ? 0.8f : 0.2f;
            t.set_pixel(x, y, {static_cast<float>(x) / (kS - 1), static_cast<float>(y) / (kS - 1), checker, 1.0f});
        }
    (void)renderer.apply_texture(id);
    return id;
}

// An Unlit shader graph: with `main` the colour of _MainTex inverted (One Minus), else the uv as red and green.
bool make_graph_material(Renderer& renderer, std::uint64_t id, bool main, std::string& error) {
    namespace sg = shadergraph;
    sg::Graph g = sg::new_graph(main ? "material-draw-invert" : "material-draw-uv", sg::TargetMaterial::Unlit);
    std::string base_block;
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_block = b;
    if (base_block.empty()) { error = "the Unlit graph has no BaseColor block"; return false; }
    const core::json::Value none(core::json::Object{});
    if (main) {
        std::string prop, node, sample, invert;
        if (!sg::add_property(g, "texture2d", "Main Tex", "_MainTex", prop, error)) return false;
        core::json::Object setting;
        setting.emplace_back("property", core::json::Value(prop));
        if (!sg::add_node(g, "Property", 0, 0, core::json::Value(std::move(setting)), node, error) || !sg::add_node(g, "SampleTexture2D", 0, 0, none, sample, error) ||
            !sg::add_node(g, "OneMinus", 0, 0, none, invert, error))
            return false;
        if (!sg::connect(g, node, 0, sample, 1, error) || !sg::connect(g, sample, 0, invert, 0, error) || !sg::connect(g, invert, 1, base_block, 0, error)) return false;
    } else {
        std::string uv;
        if (!sg::add_node(g, "UV", 0, 0, none, uv, error) || !sg::connect(g, uv, 0, base_block, 0, error)) return false;
    }
    std::vector<std::string> issues;
    const std::string key = main ? "material-draw/invert" : "material-draw/uv";
    const std::uint32_t index = add_graph_material(renderer.materials(), renderer.textures(), key, g, key, sg::default_material(g, key, key), {}, {}, issues);
    if (index == 0xFFFFFFFFu) {
        error = "the graph material did not build";
        for (const std::string& i : issues) error += "; " + i;
        return false;
    }
    renderer.bind_material(id, index);
    return true;
}

bool read_target(Renderer& renderer, std::uint64_t rt, std::vector<std::uint8_t>& rgba8, std::string& error) {
    assets::Image img;
    if (!renderer.read_render_texture(rt, img)) { error = "the render texture did not read back"; return false; }
    const auto* f = reinterpret_cast<const float*>(img.pixels.data());
    rgba8.resize(static_cast<std::size_t>(img.width) * img.height * 4);
    for (std::size_t i = 0; i < rgba8.size(); ++i) rgba8[i] = unorm8(f[i]);
    return true;
}

}  // namespace

bool render_material_draw_scene(Renderer& renderer, std::string_view scene_name, std::vector<std::uint8_t>& rgba8, std::string& error) {
    constexpr std::uint64_t kUnlit = 0x5f1d0001, kInvert = 0x5f1d0002, kUv = 0x5f1d0003, kCube = 0x5f1d0004;
    std::vector<std::uint64_t> textures;
    std::vector<std::uint64_t> materials;
    struct Cleanup {
        Renderer& r;
        std::vector<std::uint64_t>& t;
        std::vector<std::uint64_t>& m;
        ~Cleanup() {
            for (const std::uint64_t id : m) (void)r.destroy_material(id);
            for (const std::uint64_t id : t) (void)r.destroy_texture(id);
        }
    } cleanup{renderer, textures, materials};
    const std::uint64_t rt = renderer.create_render_texture("material-draw-target", kSceneSize, kSceneSize);
    if (rt == 0) { error = "the target render texture did not allocate"; return false; }
    textures.push_back(rt);
    const std::uint64_t source = make_source(renderer);
    if (source == 0) { error = "the source texture did not allocate"; return false; }
    textures.push_back(source);
    RuntimeMaterial unlit("Unlit");
    if (!unlit.set_color("_BaseColor", {1.0f, 0.75f, 0.5f, 1.0f})) { error = "the Unlit material did not take its colour"; return false; }
    const std::uint64_t unlit_id = renderer.create_material("material-draw-unlit", unlit, kUnlit);
    if (unlit_id == 0) { error = "the Unlit material did not record"; return false; }
    materials.push_back(unlit_id);

    if (scene_name == "blit") {
        if (!renderer.blit(source, rt, unlit_id, 0)) { error = "blit with the Unlit material refused"; return false; }
        return read_target(renderer, rt, rgba8, error);
    }
    if (scene_name == "graph") {
        if (!make_graph_material(renderer, kInvert, true, error)) return false;
        if (!renderer.blit(source, rt, kInvert, 0)) { error = "blit with the graph material refused"; return false; }
        return read_target(renderer, rt, rgba8, error);
    }
    if (scene_name == "procedural") {
        if (!make_graph_material(renderer, kUv, false, error)) return false;
        if (!renderer.blit(0, rt, kUv, -1)) { error = "blit without a source refused"; return false; }
        return read_target(renderer, rt, rgba8, error);
    }
    if (scene_name == "ping-pong") {
        if (!make_graph_material(renderer, kUv, false, error) || !make_graph_material(renderer, kInvert, true, error)) return false;
        // A, a runtime texture promoted on its first draw, into B and back into A
        const std::uint64_t a = renderer.create_texture("material-draw-a", kSceneSize, kSceneSize, TextureFormat::RGBAFloat, true, false);
        if (a == 0) { error = "texture A did not allocate"; return false; }
        textures.push_back(a);
        if (!renderer.blit(0, a, kUv, 0) || !renderer.blit(a, rt, kInvert, 0) || !renderer.blit(rt, a, unlit_id, 0)) { error = "a ping-pong blit refused"; return false; }
        if (!renderer.is_drawn_runtime_texture(a) || !renderer.read_drawn_texture(a)) { error = "texture A was not promoted or did not read back"; return false; }
        const RuntimeTexture& t = *renderer.runtime_texture(a);
        rgba8.resize(static_cast<std::size_t>(kSceneSize) * kSceneSize * 4);
        for (std::uint32_t y = 0; y < kSceneSize; ++y)
            for (std::uint32_t x = 0; x < kSceneSize; ++x) {
                const schema::Color c = t.get_pixel(x, y);
                std::uint8_t* p = rgba8.data() + (static_cast<std::size_t>(y) * kSceneSize + x) * 4;
                p[0] = unorm8(c.r * c.a); p[1] = unorm8(c.g * c.a); p[2] = unorm8(c.b * c.a); p[3] = unorm8(c.a);
            }
        return true;
    }
    if (scene_name == "mesh") {
        const std::uint32_t cube = renderer.meshes().add_primitive("material-draw/cube", make_cube(1.0f));
        if (cube == 0) { error = "the cube did not upload"; return false; }
        renderer.bind_mesh(kCube, cube);
        RuntimeMaterial textured("Unlit");
        if (!textured.set_texture("_BaseMap", Renderer::texture_reference(source))) { error = "the Unlit material did not take its texture"; return false; }
        const std::uint64_t textured_id = renderer.create_material("material-draw-textured", textured, kUnlit + 16);
        if (textured_id == 0) { error = "the textured material did not record"; return false; }
        materials.push_back(textured_id);
        MeshIntoParams params;
        params.mesh = kCube;
        params.material = textured_id;
        params.world = Mat4::rotation(quat_from_euler_degrees(30, 40, 0));
        params.view_projection = Mat4::perspective(0.9f, 1.0f, 0.1f, 10.0f) * Mat4::translation(0, 0, -2.5f);
        params.clear = true;
        params.clear_color = {0.1f, 0.12f, 0.2f, 1.0f};
        if (!renderer.draw_mesh_into(rt, params)) { error = "draw_mesh_into refused"; return false; }
        return read_target(renderer, rt, rgba8, error);
    }
    error = "unknown material-draw scene '" + std::string(scene_name) + "' (expected blit, graph, procedural, ping-pong or mesh)";
    return false;
}

namespace {

int cmd_material_draw(std::span<const std::string_view> args) {
    static constexpr const char* kUsage = "usage: jage material-draw api [--json] | scene <blit|graph|procedural|ping-pong|mesh> --out <png>\n";
    if (args[0] != "scene" || args.size() < 2) { std::printf("%s", kUsage); return 2; }
    std::string out;
    for (std::size_t i = 2; i < args.size(); ++i) if (args[i] == "--out" && i + 1 < args.size()) out = std::string(args[++i]);
    if (out.empty()) { std::printf("material-draw: --out <png> required\n"); return 2; }
    rhi::DeviceDesc dd;
    dd.name = "cli-material-draw";
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev || dev->capabilities().backend == rhi::Backend::Null) { std::printf("material-draw: no native graphics device\n"); return 1; }
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) { std::printf("material-draw: %s\n", error.c_str()); return 1; }
    std::vector<std::uint8_t> rgba;
    if (!render_material_draw_scene(renderer, args[1], rgba, error)) { std::printf("material-draw: %s\n", error.c_str()); return 1; }
    assets::Image img;
    img.width = kSceneSize; img.height = kSceneSize; img.pixels = std::move(rgba);
    if (!platform::write_file(out, assets::encode_png(img))) { std::printf("material-draw: cannot write %s\n", out.c_str()); return 1; }
    std::printf("wrote %s (%ux%u)\n", out.c_str(), kSceneSize, kSceneSize);
    return 0;
}

bool probe_material_draw() {
    rhi::DeviceDesc dd;
    dd.validation = true;
    dd.name = "probe-material-draw";
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev || dev->capabilities().backend == rhi::Backend::Null) return true;
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) { core::emit(core::Severity::Error, "renderer", "probe material-draw: " + error); return false; }
    for (const std::string_view name : {"blit", "graph", "procedural", "ping-pong", "mesh"}) {
        std::vector<std::uint8_t> a, b;
        if (!render_material_draw_scene(renderer, name, a, error) || !render_material_draw_scene(renderer, name, b, error)) {
            core::emit(core::Severity::Error, "renderer", "probe material-draw (" + std::string(name) + "): " + error);
            return false;
        }
        if (a != b) {
            core::emit(core::Severity::Error, "renderer", "probe material-draw (" + std::string(name) + "): the draw is not deterministic");
            return false;
        }
    }
    return true;
}

}  // namespace

}  // namespace jage::renderer

JAGE_TEST_SCENE_PROBE("material-draw", "renderer", &jage::renderer::probe_material_draw);

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"material-draw", "scene", "<blit|graph|procedural|ping-pong|mesh> --out <png>", &jage::renderer::cmd_material_draw, {.paths = "out"}});
