#include "jage/renderer/texture_draw_scene.hpp"
#include "jage/core/command_part.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "shader_internal.hpp"
#include "texture_texel.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {

// Deterministic procedural star-and-ring stamp texture (32x32 straight RGBA8) for stamp and clip scenes.
std::uint64_t make_stamp_texture(Renderer& renderer) {
    constexpr std::uint32_t kS = 32;
    const std::uint64_t id = renderer.create_texture("texture-draw-stamp-src", kS, kS, TextureFormat::RGBA8, true, false);
    if (id == 0) return 0;
    RuntimeTexture& t = *renderer.runtime_texture(id);
    for (std::uint32_t y = 0; y < kS; ++y) {
        for (std::uint32_t x = 0; x < kS; ++x) {
            const float ux = (static_cast<float>(x) + 0.5f) / static_cast<float>(kS) * 2.0f - 1.0f;
            const float uy = (static_cast<float>(y) + 0.5f) / static_cast<float>(kS) * 2.0f - 1.0f;
            const float r = std::sqrt(ux * ux + uy * uy);
            const float ang = core::detmath::atan2f(uy, ux);
            const float star_r = 0.68f + 0.24f * core::detmath::cosf(5.0f * ang);
            const float alpha = std::clamp((star_r - r) * 8.0f, 0.0f, 1.0f);
            const float cx = std::clamp(0.5f + 0.5f * ux, 0.0f, 1.0f);
            const float cy = std::clamp(0.5f + 0.5f * uy, 0.0f, 1.0f);
            t.set_pixel(x, y, {1.0f, 0.75f * (1.0f - cy) + 0.25f, 0.2f + 0.7f * cx, alpha});
        }
    }
    (void)renderer.apply_texture(id);
    return id;
}

// Deterministic diagonal split + circular aperture mask (128x128 linear RGBA8) for mask scene.
std::uint64_t make_mask_texture(Renderer& renderer, std::uint32_t w, std::uint32_t h) {
    const std::uint64_t id = renderer.create_texture("texture-draw-mask-src", w, h, TextureFormat::RGBA8, true, false);
    if (id == 0) return 0;
    RuntimeTexture& t = *renderer.runtime_texture(id);
    const float cx = static_cast<float>(w) * 0.5f, cy = static_cast<float>(h) * 0.5f;
    const float outer = static_cast<float>(std::min(w, h)) * 0.42f;
    const float inner = static_cast<float>(std::min(w, h)) * 0.14f;
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            const float dx = static_cast<float>(x) + 0.5f - cx;
            const float dy = static_cast<float>(y) + 0.5f - cy;
            const float d = std::sqrt(dx * dx + dy * dy);
            const float ring = std::clamp((outer - d) * 0.25f, 0.0f, 1.0f) * std::clamp((d - inner) * 0.35f, 0.0f, 1.0f);
            const float bar = (y >= h / 4 && y < (3 * h) / 4 && x >= w / 8 && x < (7 * w) / 8) ? 0.6f : 0.0f;
            const float a = std::clamp(std::max(ring, bar), 0.0f, 1.0f);
            const float red = x < w / 2 ? a : 0.0f;
            t.set_pixel(x, y, {red, a, a, a});
        }
    }
    (void)renderer.apply_texture(id);
    return id;
}

bool render_quad_with_texture(Renderer& renderer, std::uint64_t tex_id, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t>& rgba8, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    ecs::World world;
    const std::uint32_t plane_mesh = renderer.meshes().add_primitive("texture-draw/plane", make_plane(2.0f, 1));
    if (plane_mesh == 0) { error = "failed to build plane mesh"; return false; }
    constexpr std::uint64_t kPlane = 9801;
    renderer.bind_mesh(kPlane, plane_mesh);
    RuntimeMaterial mat("Unlit");
    if (!mat.set_texture("_BaseMap", Renderer::texture_reference(tex_id)) || !mat.set_texture_scale("_BaseMap", {0.25f, 0.25f}) || !mat.set_texture_offset("_BaseMap", {0.0f, 0.75f})) {
        error = "failed to configure unlit material";
        return false;
    }
    const std::uint64_t mat_id = renderer.create_material("texture-draw-mat", mat);
    const ecs::TypeId mesh_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>()};
    const ecs::Entity quad = world.create(mesh_types);
    world.get<scene::Transform>(quad)->rotation = quat_from_euler_degrees(90, 0, 0);
    world.get<MeshRenderer>(quad)->mesh.id = kPlane;
    world.get<MeshRenderer>(quad)->material.id = mat_id;
    const ecs::TypeId cam_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Camera>()};
    const ecs::Entity cam = world.create(cam_types);
    world.get<scene::Transform>(cam)->position = {0, 0, 2.8f};
    Camera* c = world.get<Camera>(cam);
    c->clear_flags = CameraClearFlags::SolidColor;
    c->clear_color = {0.08f, 0.09f, 0.12f, 1.0f};
    c->main = true;
    world.advance_tick();
    RenderSettings settings = test_scene_settings();
    settings.width = width;
    settings.height = height;
    settings.shadows = false;
    settings.msaa = 1;
    const bool rendered = renderer.render_to_image(world, settings, rgba8, error);
    (void)renderer.destroy_material(mat_id);
    return rendered;
}

}  // namespace

bool render_texture_draw_scene(Renderer& renderer, std::string_view scene_name, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t>& rgba8, std::string& error) {
    constexpr std::uint32_t kTex = 128;
    std::uint64_t canvas = renderer.create_texture("texture-draw-canvas", kTex, kTex, TextureFormat::RGBA8, false, false);
    if (canvas == 0) { error = "failed to create canvas runtime texture"; return false; }
    std::uint64_t aux_tex = 0;
    struct Cleanup {
        Renderer& r;
        std::uint64_t& a;
        std::uint64_t& b;
        ~Cleanup() {
            if (b != 0) (void)r.destroy_texture(b);
            if (a != 0) (void)r.destroy_texture(a);
        }
    } cleanup{renderer, canvas, aux_tex};

    bool ok = false;
    if (scene_name == "brush") {
        std::vector<TextureDrawOp> ops;
        ops.push_back(TextureDrawOp::make_clear({0.94f, 0.92f, 0.86f, 1.0f}));
        ops.push_back(TextureDrawOp::make_brush({18, 26}, {108, 42}, 5.0f, 14.0f, 0.45f, 1.0f, {0.85f, 0.15f, 0.12f, 1.0f}, 0.7f, TextureBlendMode::Alpha));
        ops.push_back(TextureDrawOp::make_brush({24, 96}, {104, 72}, 13.0f, 6.0f, 0.9f, 0.55f, {0.10f, 0.35f, 0.85f, 0.85f}, 0.5f, TextureBlendMode::Alpha));
        ops.push_back(TextureDrawOp::make_brush({44, 24}, {84, 104}, 8.0f, 8.0f, 0.65f, 0.65f, {0.15f, 0.75f, 0.20f, 1.0f}, 0.35f, TextureBlendMode::Additive));
        ops.push_back(TextureDrawOp::make_brush({32, 64}, {96, 64}, 6.0f, 6.0f, 0.85f, 0.85f, {1.0f, 1.0f, 1.0f, 1.0f}, 0.9f, TextureBlendMode::Erase));
        ok = renderer.draw_texture(canvas, ops);
    } else if (scene_name == "max") {
        std::vector<TextureDrawOp> ops;
        ops.push_back(TextureDrawOp::make_clear({0.05f, 0.05f, 0.08f, 1.0f}));
        // Three overlapping strokes in Max blend: overlap keeps per-channel max without self-overdraw darkening.
        ops.push_back(TextureDrawOp::make_brush({20, 36}, {108, 36}, 14.0f, 14.0f, 0.7f, 0.7f, {0.95f, 0.25f, 0.15f, 1.0f}, 0.6f, TextureBlendMode::Max));
        ops.push_back(TextureDrawOp::make_brush({36, 20}, {92, 108}, 14.0f, 14.0f, 0.7f, 0.7f, {0.95f, 0.25f, 0.15f, 1.0f}, 0.6f, TextureBlendMode::Max));
        ops.push_back(TextureDrawOp::make_brush({20, 92}, {108, 72}, 15.0f, 10.0f, 0.85f, 0.6f, {0.15f, 0.85f, 0.45f, 1.0f}, 0.45f, TextureBlendMode::Max));
        ok = renderer.draw_texture(canvas, ops);
    } else if (scene_name == "min") {
        aux_tex = make_stamp_texture(renderer);
        if (aux_tex == 0) { error = "failed to create stamp texture"; return false; }
        std::vector<TextureDrawOp> ops;
        ops.push_back(TextureDrawOp::make_clear({0.92f, 0.94f, 0.98f, 1.0f}));
        // Two strokes that cross are as deep at the crossing as one; the stamp's empty border and the white dab leave no mark.
        ops.push_back(TextureDrawOp::make_brush({20, 36}, {108, 36}, 14.0f, 14.0f, 0.9f, 0.9f, {0.25f, 0.45f, 0.70f, 1.0f}, 0.6f, TextureBlendMode::Min));
        ops.push_back(TextureDrawOp::make_brush({36, 20}, {92, 108}, 14.0f, 14.0f, 0.9f, 0.9f, {0.25f, 0.45f, 0.70f, 1.0f}, 0.6f, TextureBlendMode::Min));
        ops.push_back(TextureDrawOp::make_brush({20, 92}, {108, 72}, 15.0f, 10.0f, 0.85f, 0.6f, {0.70f, 0.25f, 0.35f, 1.0f}, 0.45f, TextureBlendMode::Min));
        ops.push_back(TextureDrawOp::make_stamp(aux_tex, {92, 96}, {44, 44}, 0.3f, {0, 0, 1, 1}, {0.50f, 0.35f, 0.20f, 1.0f}, TextureBlendMode::Min));
        ops.push_back(TextureDrawOp::make_brush({64, 64}, {64, 64}, 10.0f, 10.0f, 1.0f, 1.0f, {1.0f, 1.0f, 1.0f, 1.0f}, 1.0f, TextureBlendMode::Min));
        ok = renderer.draw_texture(canvas, ops);
    } else if (scene_name == "mask") {
        aux_tex = make_mask_texture(renderer, kTex, kTex);
        if (aux_tex == 0) { error = "failed to create mask texture"; return false; }
        std::vector<TextureDrawOp> ops;
        ops.push_back(TextureDrawOp::make_clear({0.12f, 0.14f, 0.18f, 1.0f}));
        ops.push_back(TextureDrawOp::make_brush({10, 24}, {118, 104}, 24.0f, 24.0f, 1.0f, 1.0f, {0.95f, 0.45f, 0.10f, 1.0f}, 0.85f, TextureBlendMode::Alpha, 0, 0.0f, aux_tex, TextureMaskChannel::Alpha));
        ops.push_back(TextureDrawOp::make_brush({10, 104}, {118, 24}, 20.0f, 20.0f, 1.0f, 1.0f, {0.15f, 0.75f, 0.95f, 1.0f}, 0.85f, TextureBlendMode::Alpha, 0, 0.0f, aux_tex, TextureMaskChannel::Red));
        ok = renderer.draw_texture(canvas, ops);
    } else if (scene_name == "stamp") {
        aux_tex = make_stamp_texture(renderer);
        if (aux_tex == 0) { error = "failed to create stamp texture"; return false; }
        std::vector<TextureDrawOp> ops;
        ops.push_back(TextureDrawOp::make_clear({0.10f, 0.16f, 0.26f, 1.0f}));
        ops.push_back(TextureDrawOp::make_stamp(aux_tex, {38, 38}, {44, 44}, 0.0f, {0, 0, 1, 1}, {1.0f, 0.95f, 0.30f, 1.0f}, TextureBlendMode::Alpha));
        ops.push_back(TextureDrawOp::make_stamp(aux_tex, {88, 44}, {36, 36}, 0.55f, {0, 0, 1, 1}, {0.95f, 0.35f, 0.65f, 0.9f}, TextureBlendMode::Alpha));
        ops.push_back(TextureDrawOp::make_stamp(aux_tex, {44, 92}, {48, 30}, -0.35f, {0, 0, 1, 1}, {0.35f, 0.95f, 0.55f, 0.85f}, TextureBlendMode::Additive));
        ops.push_back(TextureDrawOp::make_stamp(aux_tex, {92, 92}, {34, 34}, 0.0f, {0.0f, 0.0f, 0.5f, 0.5f}, {0.95f, 0.95f, 1.0f, 1.0f}, TextureBlendMode::Alpha));
        ok = renderer.draw_texture(canvas, ops);
    } else if (scene_name == "clip") {
        aux_tex = make_stamp_texture(renderer);
        if (aux_tex == 0) { error = "failed to create stamp texture"; return false; }
        const TextureClipRect left_clip{12, 16, 48, 96};
        const TextureClipRect right_clip{68, 24, 48, 80};
        std::vector<TextureDrawOp> ops;
        ops.push_back(TextureDrawOp::make_clear({0.14f, 0.14f, 0.18f, 1.0f}));
        ops.push_back(TextureDrawOp::make_clear({0.22f, 0.28f, 0.36f, 1.0f}, 0, TextureMaskChannel::Alpha, &left_clip, TextureBlendMode::Replace));
        ops.push_back(TextureDrawOp::make_brush({0, 10}, {128, 118}, 18.0f, 18.0f, 1.0f, 1.0f, {0.95f, 0.25f, 0.20f, 1.0f}, 0.85f, TextureBlendMode::Alpha, 0, 0.0f, 0, TextureMaskChannel::Alpha, &left_clip));
        ops.push_back(TextureDrawOp::make_clear({0.20f, 0.32f, 0.24f, 1.0f}, 0, TextureMaskChannel::Alpha, &right_clip, TextureBlendMode::Replace));
        ops.push_back(TextureDrawOp::make_stamp(aux_tex, {92, 64}, {90, 90}, 0.25f, {0, 0, 1, 1}, {1.0f, 0.85f, 0.25f, 1.0f}, TextureBlendMode::Alpha, 0, TextureMaskChannel::Alpha, &right_clip));
        ok = renderer.draw_texture(canvas, ops);
    } else {
        error = "unknown texture-draw scene '" + std::string(scene_name) + "' (expected brush, max, min, mask, stamp or clip)";
        return false;
    }
    if (!ok) { error = "draw_texture failed for scene " + std::string(scene_name); return false; }
    return render_quad_with_texture(renderer, canvas, width, height, rgba8, error);
}

namespace {

int cmd_texture_draw(std::span<const std::string_view> args) {
    if (args.empty()) {
        std::printf("usage: jage texture-draw api [--json] | scene <brush|max|min|mask|stamp|clip> --out <png> [--size WxH]\n");
        return 2;
    }
    if (args[0] == "scene") {
        if (args.size() < 2) { std::printf("usage: jage texture-draw scene <brush|max|min|mask|stamp|clip> --out <png> [--size WxH]\n"); return 2; }
        const std::string_view name = args[1];
        std::string out;
        std::uint32_t w = 256, h = 256;
        for (std::size_t i = 2; i < args.size(); ++i) {
            if (args[i] == "--out" && i + 1 < args.size()) out = std::string(args[++i]);
            else if (args[i] == "--size" && i + 1 < args.size()) {
                const std::string sz(args[++i]);
                const std::size_t x = sz.find('x');
                if (x == std::string::npos) { std::printf("texture-draw: invalid --size (expected WxH)\n"); return 2; }
                w = static_cast<std::uint32_t>(std::strtoul(sz.substr(0, x).c_str(), nullptr, 10));
                h = static_cast<std::uint32_t>(std::strtoul(sz.substr(x + 1).c_str(), nullptr, 10));
                if (w == 0 || h == 0) { std::printf("texture-draw: --size must be positive\n"); return 2; }
            }
        }
        if (out.empty()) { std::printf("texture-draw: --out <png> required\n"); return 2; }
        rhi::DeviceDesc dd;
        dd.name = "cli-texture-draw";
        std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
        if (!dev || dev->capabilities().backend == rhi::Backend::Null) { std::printf("texture-draw: no native graphics device\n"); return 1; }
        if (!jobs::started()) jobs::start();
        struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
        Renderer renderer(*dev);
        std::string error;
        if (!renderer.init(error)) { std::printf("texture-draw: %s\n", error.c_str()); return 1; }
        std::vector<std::uint8_t> rgba;
        if (!render_texture_draw_scene(renderer, name, w, h, rgba, error)) { std::printf("texture-draw: %s\n", error.c_str()); return 1; }
        assets::Image img;
        img.width = w; img.height = h; img.pixels = std::move(rgba);
        if (!platform::write_file(out, assets::encode_png(img))) { std::printf("texture-draw: cannot write %s\n", out.c_str()); return 1; }
        std::printf("wrote %s (%ux%u)\n", out.c_str(), w, h);
        return 0;
    }
    std::printf("texture-draw: unknown subcommand %s\n", std::string(args[0]).c_str());
    return 2;
}

bool probe_texture_draw() {
    rhi::DeviceDesc dd;
    dd.validation = true;
    dd.name = "probe-texture-draw";
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev || dev->capabilities().backend == rhi::Backend::Null) return true;
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) { core::emit(core::Severity::Error, "renderer", "probe texture-draw: " + error); return false; }
    for (const std::string_view name : {"brush", "max", "min", "mask", "stamp", "clip"}) {
        std::vector<std::uint8_t> a, b;
        if (!render_texture_draw_scene(renderer, name, 128, 128, a, error) || !render_texture_draw_scene(renderer, name, 128, 128, b, error)) {
            core::emit(core::Severity::Error, "renderer", "probe texture-draw (" + std::string(name) + "): " + error);
            return false;
        }
        if (a != b) {
            core::emit(core::Severity::Error, "renderer", "probe texture-draw (" + std::string(name) + "): render not deterministic");
            return false;
        }
    }
    return true;
}

}  // namespace

}  // namespace jage::renderer

JAGE_TEST_SCENE_PROBE("texture-draw", "renderer", &jage::renderer::probe_texture_draw);

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"texture-draw", "scene", "<brush|max|min|mask|stamp|clip> --out <png> [--size WxH]", &jage::renderer::cmd_texture_draw, {.values = "size", .paths = "out"}});
