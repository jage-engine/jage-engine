// source: own, manual 15 "Test scene and references"

#include "jage/core/command_part.hpp"
#include "render_command.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/renderer/occlusion_check.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/schema/schema.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
int cmd_render_bind(std::span<const std::string_view> args);
int cmd_render_bind_assets(std::span<const std::string_view> args);
namespace {

// A project scene instantiated into `world`: prefabs expanded, the document kept for entity names.
struct ProjectScene {
    scene::Project project;
    scene::Document expanded;
    scene::Instantiated instantiated;
    scene::PrefabCache prefabs;
};
bool load_project_scene(std::string_view project_dir, std::string_view scene_name, ecs::World& world, ProjectScene& out, std::string& error) {
    if (!out.project.open(project_dir, error)) return false;
    scene::Document doc;
    std::vector<scene::Issue> issues;
    if (!out.project.load_document(scene_name, doc, issues, error)) { error = "cannot load scene " + std::string(scene_name) + ": " + error; return false; }
    const scene::PrefabLoader loader = scene::project_prefab_loader(out.project, out.prefabs);
    (void)scene::expand_prefabs(doc, loader, out.expanded, issues, out.prefabs);
    out.instantiated = scene::instantiate(out.expanded, world);
    return true;
}
// The entity of a named camera in a loaded project scene; null when no entity of that name has a Camera.
ecs::Entity named_camera(const ProjectScene& ps, ecs::World& world, std::string_view name) {
    const scene::Entity* e = ps.expanded.find_name(name);
    if (e == nullptr) return ecs::Entity{};
    const auto it = ps.instantiated.entities.find(e->id);
    if (it == ps.instantiated.entities.end() || world.get_read<Camera>(it->second) == nullptr) return ecs::Entity{};
    return it->second;
}
// The pixel size a camera renders at: its render texture asset's, else the given size.
void camera_target_size(const ProjectScene& ps, const Camera& c, std::uint32_t& width, std::uint32_t& height) {
    if (c.target_texture.id == 0) return;
    assets::Database db(ps.project.resolved_root());
    if (!db.open()) return;
    const auto rec = db.find(assets::AssetId{c.target_texture.id});
    std::string text, err;
    core::json::Value v;
    core::json::ParseError perr;
    std::uint32_t w = 0, h = 0;
    if (rec != nullptr && platform::read_text(db.checked_file(rec->path), text) && core::json::parse(text, v, perr) && parse_render_texture_asset(v, w, h, err)) { width = w; height = h; }
}
bool parse_floats(std::string_view s, float* out, int n) {
    const std::string text(s);
    const char* p = text.c_str();
    for (int i = 0; i < n; ++i) {
        char* end = nullptr;
        out[i] = std::strtof(p, &end);
        if (end == p) return false;
        p = end;
        if (i + 1 < n) { if (*p != ',') return false; ++p; }
    }
    return *p == '\0';
}

int cmd_render(std::span<const std::string_view> args) {
    if (const auto part = core::command_part("render", args)) return part(args);
    if (!args.empty() && args[0] == "upscaler") return upscaler_info(args);
    if (!args.empty() && args[0] == "bind") return cmd_render_bind(args);
    if (!args.empty() && args[0] == "bind-assets") return cmd_render_bind_assets(args);
    return render_image(args, nullptr);
}

}  // namespace

int render_image(std::span<const std::string_view> args, RenderSource source) {
    if (args.size() < 2) { std::printf("usage: jage render <project> <scene> --out <png> [--preview] [--camera <name>] [--size WxH] [--msaa N] [--aa-method none|fxaa|temporal] [--sharpness 0..1] [--no-shadows] [--shadow-atlas N] [--debug-view N] [--occlusion auto|on|off] [--occlusion-shadows auto|on|off] [--occlusion-depth-normals auto|on|off] [--occlusion-level N] [--portals on|off] [--volume-profile <file>] [--fxaa] [--grading hdr|ldr] [--lut-size N] [--profile <name>] [--atlas-out <png>] [--shader-requests <file>] | jage render upscaler [--backend none|fsr|xess] [--mode <mode>|all] [--size WxH] [--json]\n"); return 2; }
    std::string out;
    RenderSettings settings;
    settings.width = 640; settings.height = 360;
    bool preview = false;
    std::string atlas_out, volume_profile, platform_profile, camera_name, shader_requests;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--out" && i + 1 < args.size()) out = std::string(args[++i]);
        else if (args[i] == "--camera" && i + 1 < args.size()) camera_name = std::string(args[++i]);
        else if (args[i] == "--msaa" && i + 1 < args.size()) settings.msaa = static_cast<std::uint32_t>(std::atoi(std::string(args[++i]).c_str()));
        else if (i > 1 && args[i] == "--preview") preview = true;
        else if (args[i] == "--no-shadows") settings.shadows = false;
        else if (args[i] == "--volume-profile" && i + 1 < args.size()) volume_profile = std::string(args[++i]);
        else if (args[i] == "--profile" && i + 1 < args.size()) platform_profile = std::string(args[++i]);
        else if (args[i] == "--shader-requests" && i + 1 < args.size()) shader_requests = std::string(args[++i]);
        else if (args[i] == "--fxaa") settings.aa_method = AaMethod::Fxaa;
        else if (args[i] == "--aa-method" && i + 1 < args.size()) {
            const std::string_view value = args[++i];
            if (value != "none" && value != "fxaa" && value != "temporal") { std::printf("--aa-method takes none, fxaa or temporal\n"); return 2; }
            settings.aa_method = value == "temporal" ? AaMethod::Temporal : value == "fxaa" ? AaMethod::Fxaa : AaMethod::None;
        }
        else if (args[i] == "--sharpness" && i + 1 < args.size()) {
            const std::string value(args[++i]);
            char* end = nullptr;
            const float sharpness = std::strtof(value.c_str(), &end);
            if (end != value.c_str() + value.size() || !std::isfinite(sharpness) || sharpness < 0 || sharpness > 1) { std::printf("--sharpness takes a value from 0 to 1\n"); return 2; }
            settings.aa_sharpness = sharpness;
        }
        else if (args[i] == "--grading" && i + 1 < args.size()) settings.grading_hdr = args[++i] == "hdr";
        else if (args[i] == "--lut-size" && i + 1 < args.size()) settings.lut_size = static_cast<std::uint32_t>(std::atoi(std::string(args[++i]).c_str()));
        else if (args[i] == "--debug-view" && i + 1 < args.size()) settings.debug_view = static_cast<std::uint32_t>(std::atoi(std::string(args[++i]).c_str()));
        else if (args[i] == "--exposure-debug") settings.exposure_debug = true;
        else if (args[i] == "--occlusion" && i + 1 < args.size() && (args[i + 1] == "auto" || args[i + 1] == "on" || args[i + 1] == "off")) { const std::string_view v = args[++i]; settings.occlusion = v == "on" ? Occlusion::On : v == "off" ? Occlusion::Off : Occlusion::Auto; }
        else if (args[i] == "--portals" && i + 1 < args.size() && (args[i + 1] == "on" || args[i + 1] == "off")) settings.portals = args[++i] == "off" ? Portals::Off : Portals::On;
        else if ((args[i] == "--occlusion-shadows" || args[i] == "--occlusion-depth-normals") && i + 1 < args.size() && (args[i + 1] == "auto" || args[i + 1] == "on" || args[i + 1] == "off")) {
            const bool shadows = args[i] == "--occlusion-shadows";
            const std::string_view v = args[++i];
            (shadows ? settings.occlusion_shadows : settings.occlusion_depth_normals) = v == "on" ? Occlusion::On : v == "off" ? Occlusion::Off : Occlusion::Auto;
        }
        else if (args[i] == "--occlusion-level" && i + 1 < args.size()) settings.occlusion_view_level = static_cast<std::uint32_t>(std::atoi(std::string(args[++i]).c_str()));
        else if (args[i] == "--atlas-out" && i + 1 < args.size()) atlas_out = std::string(args[++i]);
        else if (args[i] == "--shadow-atlas" && i + 1 < args.size()) settings.shadow_atlas = static_cast<std::uint32_t>(std::atoi(std::string(args[++i]).c_str()));
        else if (args[i] == "--size" && i + 1 < args.size()) { const std::string s(args[++i]); const std::size_t x = s.find('x'); if (x != std::string::npos) { settings.width = static_cast<std::uint32_t>(std::strtoul(s.c_str(), nullptr, 10)); settings.height = static_cast<std::uint32_t>(std::strtoul(s.c_str() + x + 1, nullptr, 10)); } }
    }
    // --profile: the platform profile's shaders (the low profile's variants) and renderer keys
    if (!platform_profile.empty()) shaders::set_default_profile(platform_profile);
    // --shader-requests: every request the run's compiles answer, as jage play --shader-requests writes them
    struct RequestLog { bool on; ~RequestLog() { if (on) shaders::set_request_log(""); } } request_log{!shader_requests.empty()};
    if (request_log.on) shaders::set_request_log(shader_requests);
    rhi::DeviceDesc dd;
    dd.name = "jage-render";
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev || dev->capabilities().backend == rhi::Backend::Null) { std::printf("no native backend\n"); return 1; }
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;  // every return path, the error exits too
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) { std::printf("%s\n", error.c_str()); return 1; }
    renderer.set_side_by_side(true);
    ecs::World world;
    std::vector<std::uint8_t> pixels;
    if (source) {
        const int status = source({args, renderer, *dev, world, settings, pixels, error, platform_profile, volume_profile, out});
        if (status != 0) return status;
    } else {
        if (args.size() < 2) { std::printf("scene name missing\n"); return 2; }
        ProjectScene ps;
        if (!load_project_scene(args[0], args[1], world, ps, error)) { std::printf("%s\n", error.c_str()); return 1; }
        scene::Project& project = ps.project;
        const shaders::ProjectRootScope root_scope(project.resolved_root());
        {
            // the project's renderer (profile overrides with --profile), then the explicit flags again
            const core::json::Value* profile_settings = nullptr;
            std::string_view profile_name;
            for (std::size_t i = 1; i + 1 < args.size(); ++i) if (args[i] == "--profile") { profile_name = args[i + 1]; for (const scene::Profile& p : project.profiles()) if (p.name == args[i + 1]) profile_settings = &p.settings; }
            std::vector<std::string> issues;
            const RenderSettings given = settings;
            if (!apply_renderer_json(renderer, project_renderer_json(project.settings(), profile_settings, profile_name), project.folder(), settings, issues)) std::printf("renderer settings had errors\n");
            renderer.set_sprite_settings(project_sprite_settings(project.settings(), &issues));
            for (const std::string& i : issues) std::printf("%s\n", i.c_str());
            settings.width = given.width; settings.height = given.height;  // the output size is the command's, not the project's
            for (std::size_t i = 1; i < args.size(); ++i) {
                if (args[i] == "--msaa") settings.msaa = given.msaa;
                else if (args[i] == "--no-shadows") settings.shadows = false;
                else if (args[i] == "--fxaa" || args[i] == "--aa-method") settings.aa_method = given.aa_method;
                else if (args[i] == "--sharpness") settings.aa_sharpness = given.aa_sharpness;
                else if (args[i] == "--grading") settings.grading_hdr = given.grading_hdr;
                else if (args[i] == "--lut-size") settings.lut_size = given.lut_size;
                else if (args[i] == "--shadow-atlas") settings.shadow_atlas = given.shadow_atlas;
                else if (args[i] == "--occlusion") settings.occlusion = given.occlusion;
                else if (args[i] == "--portals") settings.portals = given.portals;
                else if (args[i] == "--occlusion-shadows") settings.occlusion_shadows = given.occlusion_shadows;
                else if (args[i] == "--occlusion-depth-normals") settings.occlusion_depth_normals = given.occlusion_depth_normals;
            }
        }
        renderer.configure_stencil(settings.stencil || project_uses_stencil(project.folder()));
        if (!bind_project_assets(renderer, project, ps.expanded, error, &settings)) {
            core::command_result((preview ? "incomplete preview: " : "cannot bind scene assets: ") + error + "\n");
            if (!preview) return 1;
        }
        if (!volume_profile.empty() && !add_global_volume(renderer, world, volume_profile, error)) { std::printf("%s\n", error.c_str()); return 1; }
        // --camera: a screen camera renders the frame; a target camera's render texture is the output
        std::uint64_t capture = 0;
        if (!camera_name.empty()) {
            const ecs::Entity cam = named_camera(ps, world, camera_name);
            if (!cam.valid()) { std::printf("no camera named %s in scene %s\n", camera_name.c_str(), std::string(args[1]).c_str()); return 1; }
            capture = world.get_read<Camera>(cam)->target_texture.id;
            if (capture == 0) settings.frame_camera = cam.id();
        }
        // the still converges the features' histories (the volumetric clouds: 32 frames, manual 38)
        if (!renderer.render_to_image(world, settings, pixels, error)) { std::printf("%s\n", error.c_str()); return 1; }
        for (std::uint32_t f = 1; f < renderer.still_frames(); ++f) if (!renderer.render_to_image(world, settings, pixels, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (capture != 0) {
            assets::Image target;
            if (!renderer.read_render_texture(capture, target)) { std::printf("the target texture of camera %s is not bound\n", camera_name.c_str()); return 1; }
            settings.width = target.width; settings.height = target.height;
            pixels.resize(static_cast<std::size_t>(target.width) * target.height * 4);
            const auto* f = reinterpret_cast<const float*>(target.pixels.data());
            for (std::size_t i = 0; i < pixels.size(); ++i) pixels[i] = static_cast<std::uint8_t>(std::clamp((i & 3) == 3 ? 1.0f : linear_to_srgb(f[i]), 0.0f, 1.0f) * 255.0f + 0.5f);
            std::printf("camera %s: render texture %ux%u\n", camera_name.c_str(), target.width, target.height);
        }
        std::printf("%u cameras\n", renderer.stats().cameras);
    }
    if (!atlas_out.empty()) {
        std::vector<float> atlas;
        std::uint32_t size = 0;
        if (renderer.read_shadow_atlas(atlas, size)) {
            assets::Image img;
            img.width = size; img.height = size; img.pixels.resize(atlas.size() * 4);
            std::size_t written = 0;
            for (std::size_t i = 0; i < atlas.size(); ++i) { const std::uint8_t g = static_cast<std::uint8_t>(std::clamp(atlas[i], 0.0f, 1.0f) * 255.0f); if (atlas[i] < 1.0f) ++written; img.pixels[i * 4] = img.pixels[i * 4 + 1] = img.pixels[i * 4 + 2] = g; img.pixels[i * 4 + 3] = 255; }
            (void)platform::write_file(atlas_out, assets::encode_png(img));
            std::printf("atlas %ux%u, %zu texels written, %s\n", size, size, written, atlas_out.c_str());
        } else std::printf("no shadow atlas\n");
    }
    const RenderStats& st = renderer.stats();
    std::printf("%u instances, %u visible, %u buckets, %u draws, %u lights, %u shadow views, %u shadow draws, %u post passes, %s\n", st.instances, st.visible, st.buckets, st.draws, st.lights, st.shadow_views, st.shadow_draws, st.post_passes, std::string(rhi::backend_name(dev->capabilities().backend)).c_str());
    if (!st.gpu_cull && st.cameras > 0 && st.instances > 0 && st.visible == 0 && st.draws == 0)
        core::emit(core::Severity::Warning, "renderer", zero_visible_instances_message(st.instances));
    std::printf("%llu texture bytes at mip limit %u\n", static_cast<unsigned long long>(renderer.textures().image_bytes()), renderer.textures().mip_limit());
    if (const TextureStore::DerivedStats& ds = renderer.textures().derived_stats(); ds.bound != 0 || ds.failed != 0)
        std::printf("%u textures from derivations (%u in their format, %u decoded), %u cache hits, %u derived on jobs in %.1f s, %u at bind, %u failed, %llu bytes\n", ds.bound, ds.native, ds.decoded, ds.cache_hits, ds.prederived,
                    static_cast<double>(ds.derive_ns) * 1e-9, ds.derived, ds.failed, static_cast<unsigned long long>(ds.bytes));
    if (!out.empty()) {
        assets::Image img;
        img.width = settings.width; img.height = settings.height; img.pixels = std::move(pixels);
        if (!platform::write_file(out, assets::encode_png(img))) { std::printf("cannot write %s\n", out.c_str()); return 1; }
        std::printf("wrote %s\n", out.c_str());
    }
    return 0;
}


namespace {
// `jage occlusion check`: a project scene flown with the portal walk and occlusion culling off and on (manual 15, "Sealed cells").
int cmd_occlusion(std::span<const std::string_view> args) {
    if (const auto part = core::command_part("occlusion", args)) return part(args);
    const char* usage = "usage: jage occlusion check <project> <scene> --path <input script> [--sun-arc <min-height> <max-height> <min-heading> <max-heading>] [--size WxH] [--profile <name>] [--json]\n";
    if (args.size() < 3 || args[0] != "check") { std::printf("%s", usage); return 2; }
    std::string path, profile_name;
    SunArc arc;
    bool specified = false;
    std::uint32_t width = 640, height = 360;
    bool json = false;
    for (std::size_t i = 3; i < args.size(); ++i) {
        if (args[i] == "--sun-arc") {
            if (i + 4 >= args.size() || !parse_sun_arc(args.subspan(i + 1, 4), arc)) {
                std::printf("--sun-arc takes increasing height limits (0 to 90) and heading limits (-360 to 720, at most one turn) in degrees\n");
                return 2;
            }
            specified = true;
            i += 4;
        } else if (args[i] == "--path" && i + 1 < args.size()) path = std::string(args[++i]);
        else if (args[i] == "--profile" && i + 1 < args.size()) profile_name = std::string(args[++i]);
        else if (args[i] == "--json") json = true;
        else if (args[i] == "--size" && i + 1 < args.size()) {
            const std::string s(args[++i]);
            const std::size_t x = s.find('x');
            width = x == std::string::npos ? 0u : static_cast<std::uint32_t>(std::strtoul(s.c_str(), nullptr, 10));
            height = x == std::string::npos ? 0u : static_cast<std::uint32_t>(std::strtoul(s.c_str() + x + 1, nullptr, 10));
            if (width == 0 || height == 0 || width > 8192 || height > 8192) { std::printf("--size takes WxH, 1 to 8192 each\n"); return 2; }
        } else { std::printf("unknown option %s\n%s", std::string(args[i]).c_str(), usage); return 2; }
    }
    if (path.empty()) { std::printf("--path <input script> is missing\n%s", usage); return 2; }
    std::string text;
    core::json::Value script;
    core::json::ParseError perr;
    if (!platform::read_text(path, text)) { std::printf("input script %s cannot be read\n", path.c_str()); return 1; }
    if (!core::json::parse(text, script, perr)) { std::printf("input script %s is not JSON\n", path.c_str()); return 1; }
    std::vector<FlightKey> keys;
    std::string error;
    if (!read_flight_keys(script, keys, error)) { std::printf("%s: %s\n", path.c_str(), error.c_str()); return 1; }
    link_renderer_components();
    scene::link_builtin_components();
    rhi::DeviceDesc dd;
    dd.name = "jage-occlusion-check";
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev || dev->capabilities().backend == rhi::Backend::Null) { std::printf("no native backend\n"); return 1; }
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    const std::string project_dir(args[1]), scene_name(args[2]);
    const shaders::ProjectRootScope root_scope(project_dir);
    std::vector<std::unique_ptr<ProjectScene>> held;
    const OcclusionCheckLoad load = [&](Renderer& renderer, ecs::World& world, RenderSettings& settings, std::string& err) {
        held.push_back(std::make_unique<ProjectScene>());
        ProjectScene& ps = *held.back();
        if (!load_project_scene(project_dir, scene_name, world, ps, err)) return false;
        const core::json::Value* profile_settings = nullptr;
        for (const scene::Profile& p : ps.project.profiles()) if (p.name == profile_name) profile_settings = &p.settings;
        std::vector<std::string> issues;
        (void)apply_renderer_json(renderer, project_renderer_json(ps.project.settings(), profile_settings, profile_name), ps.project.folder(), settings, issues);
        renderer.set_sprite_settings(project_sprite_settings(ps.project.settings(), &issues));
        renderer.configure_stencil(settings.stencil || project_uses_stencil(ps.project.folder()));
        if (!bind_project_assets(renderer, ps.project, ps.expanded, err, &settings)) return false;
        return true;
    };
    std::vector<OcclusionCheckState> states;
    if (!occlusion_check(*dev, load, keys, width, height, states, error, specified ? &arc : nullptr)) { std::printf("%s\n", error.c_str()); return 1; }
    bool sealed = true;
    for (const OcclusionCheckState& s : states) sealed = sealed && s.differing == 0 && s.sun_leak.empty();
    if (json) {
        core::json::Array rows;
        for (const OcclusionCheckState& s : states) {
            core::json::Object o;
            o.emplace_back("state", core::json::Value(s.name));
            if (!s.sun_leak.empty()) o.emplace_back("sun_leak", core::json::Value(s.sun_leak));
            o.emplace_back("frames", core::json::Value(static_cast<std::int64_t>(s.frames)));
            o.emplace_back("differing", core::json::Value(static_cast<std::int64_t>(s.differing)));
            if (s.differing != 0) { o.emplace_back("first_frame", core::json::Value(static_cast<std::int64_t>(s.first_frame))); o.emplace_back("first_pixels", core::json::Value(static_cast<std::int64_t>(s.first_pixels))); }
            o.emplace_back("cells", core::json::Value(static_cast<std::int64_t>(s.cells)));
            o.emplace_back("portals", core::json::Value(static_cast<std::int64_t>(s.portals)));
            o.emplace_back("portal_culled", core::json::Value(static_cast<std::int64_t>(s.portal_culled)));
            o.emplace_back("occlusion_culled", core::json::Value(static_cast<std::int64_t>(s.occlusion_culled)));
            rows.emplace_back(std::move(o));
        }
        core::json::Object top;
        top.emplace_back("sealed", core::json::Value(sealed));
        top.emplace_back("states", core::json::Value(std::move(rows)));
        std::printf("%s\n", core::json::write(core::json::Value(std::move(top))).c_str());
    } else {
        for (const OcclusionCheckState& s : states) {
            if (!s.sun_leak.empty()) std::printf("%s\n", s.sun_leak.c_str());
            std::printf("%s: %u frames, %u differ", s.name.c_str(), s.frames, s.differing);
            if (s.differing != 0) std::printf(" (first frame %llu, %llu pixels)", static_cast<unsigned long long>(s.first_frame), static_cast<unsigned long long>(s.first_pixels));
            std::printf(", %u cells, %u portals, %llu instances culled by the walk, %llu by occlusion\n", s.cells, s.portals, static_cast<unsigned long long>(s.portal_culled), static_cast<unsigned long long>(s.occlusion_culled));
        }
        std::printf(sealed ? "sealed: every frame as with both off\n" : "not sealed: a cell shows through a wall, a shut door has no leaf or sunlight enters\n");
    }
    return sealed ? 0 : 1;
}

// "clouds,fog" or "all" onto the fields of `effects`; false with the first name that is none of them.
bool switch_effects(CameraEffects& effects, std::string_view names, bool on, std::string& unknown) {
    const schema::Type* type = schema::find_type("CameraEffects");
    for (std::size_t at = 0; type != nullptr && at <= names.size();) {
        const std::size_t end = std::min(names.find(',', at), names.size());
        const std::string_view name = names.substr(at, end - at);
        bool found = false;
        for (const schema::Field& f : type->fields)
            if (name == "all" || name == f.name) { *static_cast<bool*>(schema::field_ptr(&effects, f)) = on; found = true; }
        if (!found) { unknown = name; return false; }
        at = end + 1;
    }
    return true;
}
// ", without clouds, fog" for a camera that leaves effects out, else nothing.
std::string effects_text(const CameraEffects& effects) {
    std::string out;
    if (const schema::Type* type = schema::find_type("CameraEffects"))
        for (const schema::Field& f : type->fields)
            if (!*static_cast<const bool*>(schema::field_ptr(&effects, f))) out += (out.empty() ? ", without " : ", ") + std::string(f.name);
    return out;
}
int camera_effects(ProjectScene& ps, std::string_view scene_name, const std::string& camera_name, CameraEffects effects, std::span<const std::pair<std::string_view, bool>> switches) {
    std::string error;
    for (const auto& [names, on] : switches) if (!switch_effects(effects, names, on, error)) { std::printf("no effect named %s\n", error.c_str()); return 2; }
    if (!switches.empty()) {
        scene::Document doc;
        std::vector<scene::Issue> issues;
        if (!ps.project.load_document(scene_name, doc, issues, error)) { std::printf("cannot load scene %s: %s\n", std::string(scene_name).c_str(), error.c_str()); return 1; }
        const scene::Entity* shown = ps.expanded.find_name(camera_name);
        scene::Entity* e = shown != nullptr ? doc.find(shown->id) : nullptr;
        if (e != nullptr && (e->stable != shown->stable || e->prefab != nullptr)) e = nullptr;
        const auto it = e != nullptr ? e->components.find("Camera") : std::map<std::string, core::json::Value>::iterator{};
        if (e == nullptr || it == e->components.end()) { std::printf("%s is part of a prefab instance: change the camera in the prefab\n", camera_name.c_str()); return 1; }
        it->second.set("effects", schema::to_json(*schema::find_type("CameraEffects"), &effects));
        std::vector<scene::Issue> unsaved;
        if (!doc.save(unsaved)) { std::printf("cannot save the scene: %s\n", unsaved.empty() ? "no reason given" : unsaved.front().text().c_str()); return 1; }
        if (const std::string kept = doc.kept_text(); !kept.empty()) std::printf("%s\n", kept.c_str());
    }
    const std::string without = effects_text(effects);
    std::printf("%s: %s\n", camera_name.c_str(), without.empty() ? "every effect" : without.c_str() + 2);
    return 0;
}

// `jage camera`: the scene's cameras and the camera math the editor viewport picks with, headless.
int cmd_camera(std::span<const std::string_view> args) {
    const char* usage = "usage: jage camera <project> <scene> list | effects --camera <name> [--on <effects>] [--off <effects>] | ray --camera <name> --point x,y [--size WxH] | project --camera <name> --world x,y,z [--size WxH]\n"
                        "<effects>: all, or names with commas: shadows, ambient_occlusion, contact_shadows, decals, clouds, fog, particles, precipitation\n";
    if (args.size() < 3) { std::printf("%s", usage); return 2; }
    std::string camera_name;
    std::vector<std::pair<std::string_view, bool>> switches;  // the effects of --on and --off in their order
    std::uint32_t width = 1280, height = 720;
    float point[2] = {0, 0}, world_point[3] = {0, 0, 0};
    bool has_point = false, has_world = false;
    for (std::size_t i = 3; i < args.size(); ++i) {
        if (args[i] == "--camera" && i + 1 < args.size()) camera_name = std::string(args[++i]);
        else if ((args[i] == "--on" || args[i] == "--off") && i + 1 < args.size()) { const bool on = args[i] == "--on"; switches.emplace_back(args[++i], on); }
        else if (args[i] == "--point" && i + 1 < args.size()) { if (!parse_floats(args[++i], point, 2)) { std::printf("--point takes x,y\n"); return 2; } has_point = true; }
        else if (args[i] == "--world" && i + 1 < args.size()) { if (!parse_floats(args[++i], world_point, 3)) { std::printf("--world takes x,y,z\n"); return 2; } has_world = true; }
        else if (args[i] == "--size" && i + 1 < args.size()) { const std::string s(args[++i]); const std::size_t x = s.find('x'); if (x == std::string::npos) { std::printf("--size takes WxH\n"); return 2; } width = static_cast<std::uint32_t>(std::strtoul(s.c_str(), nullptr, 10)); height = static_cast<std::uint32_t>(std::strtoul(s.c_str() + x + 1, nullptr, 10)); }
        else { std::printf("unknown option %s\n%s", std::string(args[i]).c_str(), usage); return 2; }
    }
    link_renderer_components();
    scene::link_builtin_components();
    ecs::World world;
    ProjectScene ps;
    std::string error;
    if (!load_project_scene(args[0], args[1], world, ps, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (args[2] == "list") {
        const ecs::Entity main = main_camera(world);
        const std::vector<CameraEntry> cams = cameras_in_render_order(world);
        std::uint64_t frame = 0;
        for (const CameraEntry& c : cams) if (c.camera.target_texture.id == 0) frame = c.entity.id();
        for (const CameraEntry& c : cams) {
            std::string name;
            for (const auto& [local, ent] : ps.instantiated.entities) if (ent == c.entity) if (const scene::Entity* d = ps.expanded.find(local)) name = d->name;
            std::uint32_t w = 0, h = 0;
            camera_target_size(ps, c.camera, w, h);
            std::printf("%s: priority %d, %s, viewport %g %g %g %g%s%s%s\n", name.c_str(), c.camera.priority, c.camera.target_texture.id != 0 ? ("target " + std::to_string(w) + "x" + std::to_string(h)).c_str() : "screen",
                        static_cast<double>(c.camera.viewport.x), static_cast<double>(c.camera.viewport.y), static_cast<double>(c.camera.viewport.z), static_cast<double>(c.camera.viewport.w), c.entity == main ? ", main" : "", c.entity.id() == frame ? ", renders the frame" : "", effects_text(c.camera.effects).c_str());
        }
        std::printf("%zu cameras\n", cams.size());
        return 0;
    }
    if (camera_name.empty()) { std::printf("--camera <name> is missing\n%s", usage); return 2; }
    const ecs::Entity cam = named_camera(ps, world, camera_name);
    if (!cam.valid()) { std::printf("no camera named %s\n", camera_name.c_str()); return 1; }
    const Camera& c = *world.get_read<Camera>(cam);
    if (args[2] == "effects") return camera_effects(ps, args[1], camera_name, c.effects, switches);
    camera_target_size(ps, c, width, height);
    const Mat4 cw = Extractor::world_matrix(world, cam);
    if (args[2] == "ray") {
        if (!has_point) { std::printf("--point x,y is missing\n"); return 2; }
        const Ray r = screen_point_to_ray(c, cw, width, height, {point[0], point[1]});
        std::printf("origin %.6f %.6f %.6f direction %.6f %.6f %.6f\n", static_cast<double>(r.origin.x), static_cast<double>(r.origin.y), static_cast<double>(r.origin.z), static_cast<double>(r.direction.x), static_cast<double>(r.direction.y), static_cast<double>(r.direction.z));
        return 0;
    }
    if (args[2] == "project") {
        if (!has_world) { std::printf("--world x,y,z is missing\n"); return 2; }
        const schema::Vec3 v = world_to_viewport_point(c, cw, camera_aspect(c, width, height), {world_point[0], world_point[1], world_point[2]});
        const schema::Vec3 s = viewport_to_screen_point(c, width, height, v);
        std::printf("viewport %.6f %.6f %.6f screen %.3f %.3f\n", static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z), static_cast<double>(s.x), static_cast<double>(s.y));
        return 0;
    }
    std::printf("%s", usage);
    return 2;
}

// `jage probe bake <project> <scene> [--profile <name>]`: writes assets/<scene>/ReflectionProbe-<n>.exr (or .png).
int cmd_probe(std::span<const std::string_view> args) {
    if (args.size() < 3 || args[0] != "bake") { std::printf("usage: jage probe bake <project> <scene> [--profile <name>]\n"); return 2; }
    rhi::DeviceDesc dd;
    dd.name = "jage-probe-bake";
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev || dev->capabilities().backend == rhi::Backend::Null) { std::printf("no native backend\n"); return 1; }
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) { std::printf("%s\n", error.c_str()); return 1; }
    scene::Project project;
    if (!project.open(args[1], error)) { std::printf("%s\n", error.c_str()); return 1; }
    const shaders::ProjectRootScope root_scope(project.resolved_root());
    RenderSettings settings;
    {
        const core::json::Value* profile_settings = nullptr;
        std::string_view profile_name;
        for (std::size_t i = 3; i + 1 < args.size(); ++i) if (args[i] == "--profile") { profile_name = args[i + 1]; for (const scene::Profile& pr : project.profiles()) if (pr.name == args[i + 1]) profile_settings = &pr.settings; }
        std::vector<std::string> issues;
        if (!apply_renderer_json(renderer, project_renderer_json(project.settings(), profile_settings, profile_name), project.folder(), settings, issues)) std::printf("renderer settings had errors\n");
        renderer.set_sprite_settings(project_sprite_settings(project.settings(), &issues));
        for (const std::string& i : issues) std::printf("%s\n", i.c_str());
    }
    scene::Document doc;
    std::vector<scene::Issue> issues;
    std::string why;
    if (!project.load_document(args[2], doc, issues, why)) { std::printf("cannot load scene %s: %s\n", std::string(args[2]).c_str(), why.c_str()); return 1; }
    scene::PrefabCache loaded;
    const scene::PrefabLoader loader = scene::project_prefab_loader(project, loaded);
    scene::Document expanded;
    (void)scene::expand_prefabs(doc, loader, expanded, issues, loaded);
    ecs::World world;
    const scene::Instantiated inst = scene::instantiate(expanded, world);
    if (!bind_project_assets(renderer, project, expanded, error, &settings)) std::printf("%s\n", error.c_str());
    link_renderer_components();
    const schema::Type* type = schema::find_type("ReflectionProbe");
    if (type == nullptr) { std::printf("the ReflectionProbe component is not registered\n"); return 1; }
    assets::Database db(project.resolved_root());
    if (!db.open()) { std::printf("the project's asset database did not open\n"); return 1; }
    const std::string folder = std::string(args[2]);
    (void)platform::create_directories(db.checked_file(folder));
    struct Written { scene::LocalId id; std::string path; };
    std::vector<Written> written;
    std::uint32_t index = 0;
    for (const scene::LocalId id : expanded.all()) {
        const scene::Entity* e = expanded.find(id);
        const auto pit = e->components.find("ReflectionProbe");
        if (pit == e->components.end()) continue;
        ReflectionProbe probe;
        std::vector<schema::Issue> si;
        if (!schema::from_json(*type, pit->second, &probe, si, scene::scene_ref_codec()) || probe.type != ReflectionProbeType::Baked) continue;
        const auto ent = inst.entities.find(id);
        if (ent == inst.entities.end()) continue;
        assets::Image faces;
        if (!renderer.capture_reflection_probe(world, settings, ent->second.id(), faces, error)) { std::printf("%s: %s\n", e->name.c_str(), error.c_str()); ++index; continue; }
        std::vector<std::uint8_t> bytes;
        std::string rel = folder + "/ReflectionProbe-" + std::to_string(index++);
        if (probe.hdr) { rel += ".exr"; bytes = assets::encode_exr(faces); }
        else {
            assets::Image ldr;
            ldr.width = faces.width; ldr.height = faces.height; ldr.format = assets::PixelFormat::RGBA8; ldr.srgb = true;
            ldr.pixels.resize(static_cast<std::size_t>(faces.width) * faces.height * 4);
            const auto* px = reinterpret_cast<const float*>(faces.pixels.data());
            for (std::size_t i = 0; i < ldr.pixels.size(); ++i) { const float v = std::clamp(px[i], 0.0f, 1.0f); ldr.pixels[i] = static_cast<std::uint8_t>(jage::core::saturate_cast<long>(std::round(((i & 3) == 3 ? v : assets::linear_to_srgb(v)) * 255.0f))); }
            rel += ".png";
            bytes = assets::encode_png(ldr);
        }
        const std::string path = db.checked_file(rel);
        if (!platform::write_file(path, bytes)) { std::printf("cannot write %s\n", path.c_str()); return 1; }
        std::printf("baked %s into %s (%ux%u faces)\n", e->name.c_str(), rel.c_str(), faces.height, faces.height);
        written.push_back(Written{id, rel});
    }
    db.scan();
    std::size_t referenced = 0;
    for (const Written& w : written) {
        const auto rec = db.find_path(w.path);
        scene::Entity* e = doc.find(w.id);  // probes of prefab instances keep their prefab's reference
        const scene::Entity* x = expanded.find(w.id);
        if (e != nullptr && (x == nullptr || e->stable != x->stable || e->prefab != nullptr)) e = nullptr;
        if (rec == nullptr || e == nullptr) { std::printf("%s: written, the scene's entity is part of a prefab instance; reference it in the prefab\n", w.path.c_str()); continue; }
        auto pit = e->components.find("ReflectionProbe");
        if (pit == e->components.end()) continue;
        ReflectionProbe probe;
        std::vector<schema::Issue> si;
        (void)schema::from_json(*type, pit->second, &probe, si, scene::scene_ref_codec());
        probe.baked_texture.id = rec->id.value;
        core::json::Value baked = schema::to_json(*type, &probe, scene::scene_ref_codec());
        (void)schema::carry_unknown(*type, pit->second, baked);
        pit->second = std::move(baked);
        ++referenced;
    }
    (void)db.save();
    if (!written.empty()) {
        std::vector<scene::Issue> unsaved;
        if (!doc.save(unsaved)) { std::printf("cannot save the scene: %s\n", unsaved.empty() ? "no reason given" : unsaved.front().text().c_str()); return 1; }
        if (const std::string kept = doc.kept_text(); !kept.empty()) std::printf("%s\n", kept.c_str());
    }
    std::printf("%zu probes baked, %zu referenced\n", written.size(), referenced);
    return 0;
}
bool parse_stencil_compare(std::string_view s, StencilCompare& out) noexcept {
    if (s == "disabled" || s == "Disabled") { out = StencilCompare::Disabled; return true; }
    if (s == "never" || s == "Never") { out = StencilCompare::Never; return true; }
    if (s == "less" || s == "Less") { out = StencilCompare::Less; return true; }
    if (s == "equal" || s == "Equal") { out = StencilCompare::Equal; return true; }
    if (s == "less-equal" || s == "LessEqual") { out = StencilCompare::LessEqual; return true; }
    if (s == "greater" || s == "Greater") { out = StencilCompare::Greater; return true; }
    if (s == "not-equal" || s == "NotEqual") { out = StencilCompare::NotEqual; return true; }
    if (s == "greater-equal" || s == "GreaterEqual") { out = StencilCompare::GreaterEqual; return true; }
    if (s == "always" || s == "Always") { out = StencilCompare::Always; return true; }
    return false;
}
bool parse_stencil_op(std::string_view s, StencilOp& out) noexcept {
    if (s == "keep" || s == "Keep") { out = StencilOp::Keep; return true; }
    if (s == "zero" || s == "Zero") { out = StencilOp::Zero; return true; }
    if (s == "replace" || s == "Replace") { out = StencilOp::Replace; return true; }
    if (s == "inc-clamp" || s == "IncClamp" || s == "IncrementClamp") { out = StencilOp::IncClamp; return true; }
    if (s == "dec-clamp" || s == "DecClamp" || s == "DecrementClamp") { out = StencilOp::DecClamp; return true; }
    if (s == "invert" || s == "Invert") { out = StencilOp::Invert; return true; }
    if (s == "inc-wrap" || s == "IncWrap" || s == "IncrementWrap") { out = StencilOp::IncWrap; return true; }
    if (s == "dec-wrap" || s == "DecWrap" || s == "DecrementWrap") { out = StencilOp::DecWrap; return true; }
    return false;
}
bool parse_int_strict(std::string_view s, std::int64_t lo, std::int64_t hi, std::int64_t& out) noexcept {
    if (s.empty()) return false;
    const std::string buf(s);
    char* end = nullptr;
    const long long v = std::strtoll(buf.c_str(), &end, 10);
    if (end == buf.c_str() || *end != '\0' || v < lo || v > hi) return false;
    out = static_cast<std::int64_t>(v);
    return true;
}
int cmd_material(std::span<const std::string_view> args) {
    const char* usage = "usage: jage material set <file.material.json> [--render-queue N] [--stencil-compare disabled|never|less|equal|less-equal|greater|not-equal|greater-equal|always] [--stencil-ref N] [--stencil-read-mask N] [--stencil-write-mask N] [--stencil-pass keep|zero|replace|inc-clamp|dec-clamp|invert|inc-wrap|dec-wrap] [--stencil-fail <op>] [--stencil-depth-fail <op>] [--stochastic on|off] [--stochastic-rotation free|quarter|none] [--stochastic-band X] [--stochastic-jitter X] [--stochastic-scale X] [--skin on|off] [--diffusion-profile <path>] [--thickness-map <path>] [--skin-lobes <sharp>,<broad>,<mix>]\n  (for shader graph materials use `jage edit material.set`)\n";
    if (args.size() < 2 || args[0] != "set") { std::printf("%s", usage); return 2; }
    std::string text, read_error;
    if (!platform::read_utf8_text(args[1], text, read_error)) { std::printf("%s\n", read_error.c_str()); return 1; }
    core::json::Value v;
    core::json::ParseError perr;
    if (!core::json::parse(text, v, perr)) { std::printf("cannot parse %s: %s\n", std::string(args[1]).c_str(), perr.message.c_str()); return 1; }
    MaterialAsset mat;
    std::string mat_error;
    if (!mat.from_json(v, mat_error)) { std::printf("%s (for shader graph materials use `jage edit material.set`)\n", mat_error.empty() ? "not a material asset" : mat_error.c_str()); return 1; }
    bool touched_stencil = false, touched_stochastic = false, touched_skin = false;
    StochasticSettings& stochastic = mat.family() == MaterialFamily::Terrain ? mat.terrain.stochastic : mat.surface.stochastic;
    const auto unit = [](std::string_view text, float lo, float hi, float& out) {
        const std::string buf(text);
        char* end = nullptr;
        const float v = std::strtof(buf.c_str(), &end);
        if (end == buf.c_str() || *end != '\0' || !(v >= lo && v <= hi)) return false;
        out = v;
        return true;
    };
    for (std::size_t i = 2; i < args.size(); ++i) {
        std::int64_t n = 0;
        if (args[i] == "--render-queue" && i + 1 < args.size()) {
            if (!parse_int_strict(args[++i], -1, 5000, n)) { std::printf("invalid --render-queue (expected -1..5000)\n%s", usage); return 2; }
            mat.queue = static_cast<std::int32_t>(n);
        } else if (args[i] == "--stencil-compare" && i + 1 < args.size()) {
            touched_stencil = true;
            if (!parse_stencil_compare(args[++i], mat.surface.stencil_compare)) { std::printf("unknown stencil compare\n%s", usage); return 2; }
        } else if (args[i] == "--stencil-ref" && i + 1 < args.size()) {
            touched_stencil = true;
            if (!parse_int_strict(args[++i], 0, 255, n)) { std::printf("invalid --stencil-ref (expected 0..255)\n%s", usage); return 2; }
            mat.surface.stencil_ref = static_cast<std::uint8_t>(n);
        } else if (args[i] == "--stencil-read-mask" && i + 1 < args.size()) {
            touched_stencil = true;
            if (!parse_int_strict(args[++i], 0, 255, n)) { std::printf("invalid --stencil-read-mask (expected 0..255)\n%s", usage); return 2; }
            mat.surface.stencil_read_mask = static_cast<std::uint8_t>(n);
        } else if (args[i] == "--stencil-write-mask" && i + 1 < args.size()) {
            touched_stencil = true;
            if (!parse_int_strict(args[++i], 0, 255, n)) { std::printf("invalid --stencil-write-mask (expected 0..255)\n%s", usage); return 2; }
            mat.surface.stencil_write_mask = static_cast<std::uint8_t>(n);
        } else if (args[i] == "--stencil-pass" && i + 1 < args.size()) {
            touched_stencil = true;
            if (!parse_stencil_op(args[++i], mat.surface.stencil_pass)) { std::printf("unknown stencil op\n%s", usage); return 2; }
        } else if (args[i] == "--stencil-fail" && i + 1 < args.size()) {
            touched_stencil = true;
            if (!parse_stencil_op(args[++i], mat.surface.stencil_fail)) { std::printf("unknown stencil op\n%s", usage); return 2; }
        } else if (args[i] == "--stencil-depth-fail" && i + 1 < args.size()) {
            touched_stencil = true;
            if (!parse_stencil_op(args[++i], mat.surface.stencil_depth_fail)) { std::printf("unknown stencil op\n%s", usage); return 2; }
        } else if (args[i] == "--stochastic" && i + 1 < args.size()) {
            touched_stochastic = true;
            const std::string_view on = args[++i];
            if (on != "on" && on != "off") { std::printf("--stochastic takes on or off\n%s", usage); return 2; }
            stochastic.enabled = on == "on";
        } else if (args[i] == "--stochastic-rotation" && i + 1 < args.size()) {
            touched_stochastic = true;
            const std::string_view r = args[++i];
            if (r != "free" && r != "quarter" && r != "none") { std::printf("--stochastic-rotation takes free, quarter or none\n%s", usage); return 2; }
            stochastic.rotation = r == "free" ? StochasticRotation::Free : r == "quarter" ? StochasticRotation::Quarter : StochasticRotation::None;
        } else if (args[i] == "--stochastic-band" && i + 1 < args.size()) {
            touched_stochastic = true;
            if (!unit(args[++i], 0.0f, 1.0f, stochastic.band)) { std::printf("invalid --stochastic-band (expected 0..1)\n%s", usage); return 2; }
        } else if (args[i] == "--stochastic-jitter" && i + 1 < args.size()) {
            touched_stochastic = true;
            if (!unit(args[++i], 0.0f, kStochasticMaxJitter, stochastic.jitter)) { std::printf("invalid --stochastic-jitter (expected 0..0.85)\n%s", usage); return 2; }
        } else if (args[i] == "--stochastic-scale" && i + 1 < args.size()) {
            touched_stochastic = true;
            if (!unit(args[++i], 0.0625f, 15.9375f, stochastic.scale)) { std::printf("invalid --stochastic-scale (expected 0.0625..15.9375)\n%s", usage); return 2; }
        } else if (args[i] == "--skin" && i + 1 < args.size()) {
            touched_skin = true;
            const std::string_view on = args[++i];
            if (on != "on" && on != "off") { std::printf("--skin takes on or off\n%s", usage); return 2; }
            mat.surface.skin = on == "on";
        } else if (args[i] == "--diffusion-profile" && i + 1 < args.size()) {
            touched_skin = true;
            const std::string_view ref = args[++i];
            mat.surface.diffusion_profile = ref.empty() ? schema::StringId{} : schema::intern(ref);
        } else if (args[i] == "--thickness-map" && i + 1 < args.size()) {
            touched_skin = true;
            const std::string_view ref = args[++i];
            mat.surface.thickness_map = ref.empty() ? schema::StringId{} : schema::intern(ref);
            if (ref.empty()) mat.textures.erase("_ThicknessMap");
            else mat.textures["_ThicknessMap"] = std::string(ref);
        } else if (args[i] == "--skin-lobes" && i + 1 < args.size()) {
            touched_skin = true;
            const std::string_view spec = args[++i];
            const std::size_t c1 = spec.find(',');
            const std::size_t c2 = c1 == std::string_view::npos ? std::string_view::npos : spec.find(',', c1 + 1);
            if (c1 == std::string_view::npos || c2 == std::string_view::npos || spec.find(',', c2 + 1) != std::string_view::npos) {
                std::printf("invalid --skin-lobes (expected sharp,broad,mix)\n%s", usage); return 2;
            }
            float sharp = 0, broad = 0, mix = 0;
            if (!unit(spec.substr(0, c1), 0.05f, 4.0f, sharp) || !unit(spec.substr(c1 + 1, c2 - c1 - 1), 0.05f, 4.0f, broad) || !unit(spec.substr(c2 + 1), 0.0f, 1.0f, mix)) {
                std::printf("invalid --skin-lobes (expected sharp 0.05..4, broad 0.05..4, mix 0..1)\n%s", usage); return 2;
            }
            mat.surface.skin_lobe_sharp = sharp;
            mat.surface.skin_lobe_broad = broad;
            mat.surface.skin_lobe_mix = mix;
        } else { std::printf("unknown option %s\n%s", std::string(args[i]).c_str(), usage); return 2; }
    }
    if (touched_stochastic && mat.family() != MaterialFamily::Surface && mat.family() != MaterialFamily::Terrain) {
        std::printf("stochastic options apply to Surface and Terrain Lit materials only (shader %s)\n", mat.shader.c_str());
        return 1;
    }
    if (touched_stencil && mat.family() != MaterialFamily::Surface) {
        std::printf("stencil options apply to Surface materials only (shader %s is not a Surface material)\n", mat.shader.c_str());
        return 1;
    }
    if (touched_skin && mat.family() != MaterialFamily::Surface) {
        std::printf("skin options apply to Surface materials only (shader %s is not a Surface material)\n", mat.shader.c_str());
        return 1;
    }
    if (mat.family() == MaterialFamily::Surface && mat.surface.skin && mat.surface.clear_coat) {
        std::printf("skin shading cannot be combined with clear coat\n");
        return 1;
    }
    const std::string written = core::json::write(mat.to_json()) + "\n";
    if (!platform::write_text(args[1], written)) { std::printf("cannot write %s\n", std::string(args[1]).c_str()); return 1; }
    std::printf("updated %s (queue %d, stencil %u, stochastic %s)\n", std::string(args[1]).c_str(), mat.queue, static_cast<unsigned>(mat.surface.stencil_ref), stochastic.enabled ? "on" : "off");
    return 0;
}

}  // namespace
}  // namespace jage::renderer

JAGE_COMMAND("occlusion", "renderer", "check sealed cells and portals along a camera path against the scene sun or a range of heights and headings", "check <project> <scene> --path <input script> [--sun-arc <min-height> <max-height> <min-heading> <max-heading>] [--size WxH] [--profile <name>] [--json]", &jage::renderer::cmd_occlusion, None,
             {.values = "size profile", .paths = "path", .flags = "json", .group = {"sun-arc", 4, 0}});
JAGE_COMMAND("camera", "renderer", "list a scene's cameras in render order, choose the effects a named camera draws, or turn a screen point into a world ray and a world point into viewport and screen points through it", "<project> <scene> list | effects --camera <name> [--on <effects>] [--off <effects>] | ray --camera <name> --point x,y [--size WxH] | project --camera <name> --world x,y,z [--size WxH]", &jage::renderer::cmd_camera, None,
             {.values = "camera on off point size world", .first = 3});
JAGE_COMMAND("render", "renderer", "render a scene of a project, through a named camera or as that camera's render texture headless to a PNG; the device's upscaler chain and modes. A project render fails on asset binding errors unless --preview allows an incomplete frame. Bind a document's assets or bind assets ahead as Assets.Bind does", "<project> <scene> --out <png> [--preview] [--camera <name>] [--size WxH] [--msaa N] [--aa-method none|fxaa|temporal] [--sharpness 0..1] [--no-shadows] [--shadow-atlas N] [--debug-view N] [--exposure-debug] [--occlusion auto|on|off] [--occlusion-shadows auto|on|off] [--occlusion-depth-normals auto|on|off] [--occlusion-level N] [--portals on|off] [--volume-profile <file>] [--fxaa] [--grading hdr|ldr] [--lut-size N] [--profile <name>] [--atlas-out <png>] [--shader-requests <file>] | bind <project> <document>... | bind-assets <project> <id>... | upscaler [--backend none|fsr|xess] [--mode native_aa|quality|balanced|performance|ultra_performance|all] [--size WxH] [--json]", &jage::renderer::cmd_render, None,
             {.values = "camera size msaa aa-method sharpness shadow-atlas debug-view occlusion occlusion-shadows occlusion-depth-normals occlusion-level portals grading "
                          "lut-size profile backend mode",
              .paths = "out volume-profile atlas-out shader-requests",
              .flags = "preview no-shadows exposure-debug fxaa json",
              .start = [](auto a) -> std::size_t { return a[0] == "bind" || a[0] == "bind-assets" ? 2 : 1; }});
JAGE_COMMAND("probe", "renderer", "bake the scene's Baked reflection probes into OpenEXR (HDR) or PNG faces and reference them", "bake <project> <scene> [--profile <name>]", &jage::renderer::cmd_probe, None,
             {.values = "profile"});
JAGE_COMMAND("material", "renderer", "update render queue, stencil state, stochastic sampling and skin properties on a material asset", "set <file.material.json> [--render-queue N] [--stencil-compare disabled|never|less|equal|less-equal|greater|not-equal|greater-equal|always] [--stencil-ref N] [--stencil-read-mask N] [--stencil-write-mask N] [--stencil-pass <op>] [--stencil-fail <op>] [--stencil-depth-fail <op>] [--stochastic on|off] [--stochastic-rotation free|quarter|none] [--stochastic-band X] [--stochastic-jitter X] [--stochastic-scale X] [--skin on|off] [--diffusion-profile <path>] [--thickness-map <path>] [--skin-lobes <sharp>,<broad>,<mix>]", &jage::renderer::cmd_material, None,
             {.values = "render-queue stencil-compare stencil-ref stencil-read-mask stencil-write-mask stencil-pass stencil-fail stencil-depth-fail stochastic "
                          "stochastic-rotation stochastic-band stochastic-jitter stochastic-scale skin skin-lobes",
              .paths = "diffusion-profile thickness-map",
              .first = 1});
