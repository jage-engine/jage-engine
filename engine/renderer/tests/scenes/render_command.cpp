#include "jage/renderer/impostor_scene.hpp"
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
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/upscaler_scene.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#if JAGE_PRIVATE_TESTS
#include "private_scenes.hpp"
#endif
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/schema/schema.hpp"
#include "occlusion_bench.hpp"
#include "probe_failure.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace {

int draw_scene(RenderInput input) {
    auto [args, renderer, device, world, settings, pixels, error, platform_profile, volume_profile, out] = input;
    auto* dev = &device;
    bool write_ref = false, size_given = false, aa_method_given = false, sharpness_given = false;
    std::uint32_t frames = 1;
    std::string renderer_file;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--size") size_given = true;
        else if (args[i] == "--aa-method") aa_method_given = true;
        else if (args[i] == "--sharpness") sharpness_given = true;
        else if (args[i] == "--write-ref") write_ref = true;
        else if (args[i] == "--no-lod-bias") settings.material_samplers_lod_bias = false;
        else if (args[i] == "--renderer" && i + 1 < args.size()) renderer_file = std::string(args[++i]);
        else if (args[i] == "--frames" && i + 1 < args.size()) frames = static_cast<std::uint32_t>(std::atoi(std::string(args[++i]).c_str()));
    }
    if (args[0] == "urp-shaders") {
        // the material shader library's scene (manual chapter 15, "Material shader library")
        const RenderSettings given = settings;
        settings = urp_shader_scene_settings();
        settings.debug_view = given.debug_view;
        settings.occlusion = given.occlusion;
        settings.occlusion_shadows = given.occlusion_shadows;
        settings.occlusion_depth_normals = given.occlusion_depth_normals;
        settings.occlusion_view_level = given.occlusion_view_level;
        settings.msaa = given.msaa;
        if (size_given) { settings.width = given.width; settings.height = given.height; }
        UrpShaderScene us;
        if (!build_urp_shader_scene(renderer, world, us, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (!renderer.render_to_image(world, settings, pixels, error)) { std::printf("%s\n", error.c_str()); return 1; }
        for (std::uint32_t f = 1; f < frames; ++f) { std::vector<std::uint8_t> again; if (!renderer.render_to_image(world, settings, again, error)) { std::printf("%s\n", error.c_str()); return 1; } std::size_t diff = 0; for (std::size_t b = 0; b < again.size(); ++b) if (again[b] != pixels[b]) ++diff; std::printf("frame %u: %zu bytes differ from frame 1\n", f + 1, diff); }
        if (write_ref) { const std::string ref = urp_shader_scene_reference_path(dev->capabilities().backend); (void)platform::create_directories(std::string(platform::parent_path(ref))); if (!platform::write_file(ref, pixels)) { std::printf("cannot write %s\n", ref.c_str()); return 1; } std::printf("wrote %s\n", ref.c_str()); }
    } else if (args[0] == "impostors") {
        // the impostor scene (manual chapter 15, "Impostors"): the tree as a mesh, cross-fading and as impostors
        const RenderSettings given = settings;
        settings = impostor_scene_settings(platform_profile);
        settings.shadows = given.shadows;
        settings.msaa = given.msaa;
        settings.debug_view = given.debug_view;
        settings.occlusion = given.occlusion;
        settings.occlusion_shadows = given.occlusion_shadows;
        settings.occlusion_depth_normals = given.occlusion_depth_normals;
        settings.occlusion_view_level = given.occlusion_view_level;
        if (size_given) { settings.width = given.width; settings.height = given.height; }
        ImpostorScene is;
        if (!build_impostor_scene(renderer, world, is, error, settings)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("impostor: %u x %u frames of %u x %u texels, atlas %u x %u, baked in %.1f ms\n", is.blob.settings.frames, is.blob.settings.frames, is.blob.frame_width, is.blob.frame_height, is.blob.atlas_width, is.blob.atlas_height, is.bake_ms);
        if (!renderer.render_to_image(world, settings, pixels, error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("%u instances on their impostor, %u impostor draws, %u impostor shadow draws, %u cross-fading\n", renderer.stats().impostors, renderer.stats().impostor_draws, renderer.stats().impostor_shadow_draws, renderer.stats().lod_fading);
        for (std::uint32_t f = 1; f < frames; ++f) { std::vector<std::uint8_t> again; if (!renderer.render_to_image(world, settings, again, error)) { std::printf("%s\n", error.c_str()); return 1; } std::size_t diff = 0; for (std::size_t b = 0; b < again.size(); ++b) if (again[b] != pixels[b]) ++diff; std::printf("frame %u: %zu bytes differ from frame 1\n", f + 1, diff); }
        if (write_ref) { const std::string ref = impostor_scene_reference_path(platform_profile); (void)platform::create_directories(std::string(platform::parent_path(ref))); if (!platform::write_file(ref, pixels)) { std::printf("cannot write %s\n", ref.c_str()); return 1; } std::printf("wrote %s\n", ref.c_str()); }
    } else if (args[0] == "decals") {
        // the decals' scene (manual chapter 15, "Decals"): the technique the feature gets, Automatic by profile
        const RenderSettings given = settings;
        settings = test_scene_settings(platform_profile);
        settings.debug_view = given.debug_view;
        settings.occlusion = given.occlusion;
        settings.occlusion_shadows = given.occlusion_shadows;
        settings.occlusion_depth_normals = given.occlusion_depth_normals;
        settings.occlusion_view_level = given.occlusion_view_level;
        settings.msaa = given.msaa;
        if (size_given) { settings.width = given.width; settings.height = given.height; }
        DecalSettings::Technique technique = DecalSettings::Technique::Automatic;
        for (std::size_t i = 1; i + 1 < args.size(); ++i) if (args[i] == "--technique") technique = args[i + 1] == "dbuffer" ? DecalSettings::Technique::DBuffer : args[i + 1] == "screen-space" ? DecalSettings::Technique::ScreenSpace : DecalSettings::Technique::Automatic;
        DecalScene ds;
        if (!build_decal_scene(renderer, world, ds, technique, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (!renderer.render_to_image(world, settings, pixels, error)) { std::printf("%s\n", error.c_str()); return 1; }
        for (std::uint32_t f = 1; f < frames; ++f) { std::vector<std::uint8_t> again; if (!renderer.render_to_image(world, settings, again, error)) { std::printf("%s\n", error.c_str()); return 1; } std::size_t diff = 0; for (std::size_t b = 0; b < again.size(); ++b) if (again[b] != pixels[b]) ++diff; std::printf("frame %u: %zu bytes differ from frame 1\n", f + 1, diff); }
        const RenderStats& st = renderer.stats();
        std::printf("decals %u, decal meshes %u, decal draws %u, %s\n", st.decals, st.decal_meshes, st.decal_draws, st.dbuffer ? "dbuffer" : st.decal_screen_space ? "screen space" : "no decal pass");
        DecalSettings asked;
        asked.technique = technique;
        const DecalTechnique resolved = decal_technique(asked, shaders::profile_rules(shaders::default_profile()).low_variant);
        if (write_ref) { const std::string ref = decal_scene_reference_path(resolved, dev->capabilities().backend, platform_profile); (void)platform::create_directories(std::string(platform::parent_path(ref))); if (!platform::write_file(ref, pixels)) { std::printf("cannot write %s\n", ref.c_str()); return 1; } std::printf("wrote %s\n", ref.c_str()); }
#if JAGE_PRIVATE_TESTS
    } else if (args[0] == "shadergraph") {
        // The large-world game's shader graphs (manual chapter 21, "The large-world scene")
        const RenderSettings given = settings;
        settings = shadergraph_scene_settings();
        settings.debug_view = given.debug_view;
        settings.occlusion = given.occlusion;
        settings.occlusion_shadows = given.occlusion_shadows;
        settings.occlusion_depth_normals = given.occlusion_depth_normals;
        settings.occlusion_view_level = given.occlusion_view_level;
        settings.msaa = given.msaa;
        if (size_given) { settings.width = given.width; settings.height = given.height; }
        ShaderGraphScene sgs;
        if (!build_shadergraph_scene(renderer, world, sgs, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (!renderer.render_to_image(world, settings, pixels, error)) { std::printf("%s\n", error.c_str()); return 1; }
        for (std::uint32_t f = 1; f < frames; ++f) { std::vector<std::uint8_t> again; if (!renderer.render_to_image(world, settings, again, error)) { std::printf("%s\n", error.c_str()); return 1; } std::size_t diff = 0; for (std::size_t b = 0; b < again.size(); ++b) if (again[b] != pixels[b]) ++diff; std::printf("frame %u: %zu bytes differ from frame 1\n", f + 1, diff); }
        if (write_ref) { const std::string ref = shadergraph_scene_reference_path(dev->capabilities().backend); (void)platform::create_directories(std::string(platform::parent_path(ref))); if (!platform::write_file(ref, pixels)) { std::printf("cannot write %s\n", ref.c_str()); return 1; } std::printf("wrote %s\n", ref.c_str()); }
#endif
    } else if (args[0] == "runtime") {
        // the render-to-texture scene; --write-ref writes every runtime reference of this backend (manual chapter 15)
        settings = test_scene_settings();
        CameraTargetScene cs;
        if (!build_camera_target_scene(renderer, world, cs, error) || !renderer.render_to_image(world, settings, pixels, error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("%u cameras\n", renderer.stats().cameras);
        if (write_ref) {
            Renderer fresh(*dev);
            std::vector<std::string> written;
            if (!fresh.init(error) || !write_runtime_references(fresh, dev->capabilities().backend, written, error)) { std::printf("%s\n", error.c_str()); return 1; }
            for (const std::string& w : written) std::printf("wrote %s\n", w.c_str());
        }
    } else if (args[0] == "stencil-queue") {
        const RenderSettings given = settings;
        bool msaa_given = false;
        for (std::size_t i = 1; i < args.size(); ++i) if (args[i] == "--msaa") msaa_given = true;
        settings = stencil_queue_scene_settings(msaa_given ? given.msaa : 1u);
        settings.debug_view = given.debug_view;
        if (size_given) { settings.width = given.width; settings.height = given.height; }
        StencilQueueScene sq;
        if (!build_stencil_queue_scene(renderer, world, sq, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (Camera* cam = world.get<Camera>(sq.camera)) cam->msaa = settings.msaa;
        if (!renderer.render_to_image(world, settings, pixels, error)) { std::printf("%s\n", error.c_str()); return 1; }
        for (std::uint32_t f = 1; f < frames; ++f) { std::vector<std::uint8_t> again; if (!renderer.render_to_image(world, settings, again, error)) { std::printf("%s\n", error.c_str()); return 1; } std::size_t diff = 0; for (std::size_t b = 0; b < again.size(); ++b) if (again[b] != pixels[b]) ++diff; std::printf("frame %u: %zu bytes differ from frame 1\n", f + 1, diff); }
        if (write_ref && settings.msaa != 1 && settings.msaa != 4) { std::printf("--write-ref needs --msaa 1 or 4\n"); return 1; }
        if (write_ref) { const std::string ref = stencil_queue_scene_reference_path(settings.msaa, dev->capabilities().backend); (void)platform::create_directories(std::string(platform::parent_path(ref))); if (!platform::write_file(ref, pixels)) { std::printf("cannot write %s\n", ref.c_str()); return 1; } std::printf("wrote %s\n", ref.c_str()); }
    } else if (args[0] == "sprites") {
        // the draw-bound scene: 10 000 sprites of one atlas and material on two sorting layers; --write-ref writes this backend's sprites-10k
        const RenderSettings given = settings;
        settings = sprite_bound_scene_settings();
        if (size_given) { settings.width = given.width; settings.height = given.height; }
        SpriteBoundScene sb;
        if (!build_sprite_bound_scene(renderer, world, SpriteBoundOptions{}, sb, error) || !renderer.render_to_image(world, settings, pixels, error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("%u sprites in %u sprite draws, %u atlas layers\n", renderer.stats().sprites, renderer.stats().sprite_draws, sb.layers);
        if (write_ref && size_given) { std::printf("the reference is drawn at 320x320: leave --size out\n"); return 1; }
        if (write_ref) { const std::string ref = platform::join(std::string(platform::parent_path(test_scene_reference_path())), sprite_bound_reference_name(dev->capabilities().backend)); if (!platform::write_file(ref, pixels)) { std::printf("cannot write %s\n", ref.c_str()); return 1; } std::printf("wrote %s\n", ref.c_str()); }
    } else if (args[0] == "sprite-masks") {
        // the sprite mask scene: a disc mask of a custom range, sprites inside, outside and past it; --write-ref writes this backend's sprite-masks
        const RenderSettings given = settings;
        settings = sprite_mask_scene_settings();
        if (size_given) { settings.width = given.width; settings.height = given.height; }
        SpriteMaskScene sm;
        if (!build_sprite_mask_scene(renderer, world, sm, error) || !renderer.render_to_image(world, settings, pixels, error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("%u sprites in %u sprite draws, %u mask draws%s\n", renderer.stats().sprites, renderer.stats().sprite_draws, renderer.mask_draws(), renderer.stencil_active() ? "" : " (no stencil target: masks draw nothing)");
        if (write_ref && size_given) { std::printf("the reference is drawn at 128x128: leave --size out\n"); return 1; }
        if (write_ref) { const std::string ref = platform::join(std::string(platform::parent_path(test_scene_reference_path())), sprite_mask_reference_name(dev->capabilities().backend)); if (!platform::write_file(ref, pixels)) { std::printf("cannot write %s\n", ref.c_str()); return 1; } std::printf("wrote %s\n", ref.c_str()); }
    } else if (args[0] == "test-scene") {
        const RenderSettings given = settings;
        settings = test_scene_settings(platform_profile);
        settings.shadows = given.shadows;
        settings.msaa = given.msaa;
        settings.debug_view = given.debug_view;
        settings.occlusion = given.occlusion;
        settings.occlusion_shadows = given.occlusion_shadows;
        settings.occlusion_depth_normals = given.occlusion_depth_normals;
        settings.occlusion_view_level = given.occlusion_view_level;
        settings.aa_method = given.aa_method;
        settings.aa_sharpness = given.aa_sharpness;
        settings.grading_hdr = given.grading_hdr;
        settings.lut_size = given.lut_size;
        if (size_given) { settings.width = given.width; settings.height = given.height; }
        TestScene ts;
        if (!build_test_scene(renderer, world, ts, error)) { std::printf("%s\n", error.c_str()); return 1; }
        const shaders::ProjectRootScope root_scope;
        if (!renderer_file.empty()) {
            // a renderer section (project.json's "renderer" object) applied to the test scene; feature paths relative to the file
            std::string text;
            core::json::Value v;
            core::json::ParseError perr;
            if (!platform::read_text(renderer_file, text) || !core::json::parse(text, v, perr)) { std::printf("cannot read %s\n", renderer_file.c_str()); return 1; }
            std::vector<std::string> issues;
            const RenderSettings given2 = settings;
            const std::string_view folder = platform::parent_path(renderer_file);
            shaders::set_project_root(folder.empty() ? "." : folder);
            if (!apply_renderer_json(renderer, v, folder, settings, issues)) std::printf("renderer settings had errors\n");
            for (const std::string& i : issues) std::printf("%s\n", i.c_str());
            settings.width = given2.width; settings.height = given2.height;
            for (std::size_t i = 1; i < args.size(); ++i) if (args[i] == "--msaa") settings.msaa = given2.msaa; else if (args[i] == "--debug-view") settings.debug_view = given2.debug_view; else if (args[i] == "--exposure-debug") settings.exposure_debug = true;
            if (aa_method_given) settings.aa_method = given2.aa_method;
            if (sharpness_given) settings.aa_sharpness = given2.aa_sharpness;
        }
        if (!volume_profile.empty() && !add_global_volume(renderer, world, volume_profile, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (!renderer.render_to_image(world, settings, pixels, error)) { std::printf("%s\n", error.c_str()); return 1; }
        for (std::uint32_t f = 1; f < frames; ++f) { std::vector<std::uint8_t> again; if (!renderer.render_to_image(world, settings, again, error)) { std::printf("%s\n", error.c_str()); return 1; } std::size_t diff = 0; for (std::size_t b = 0; b < again.size(); ++b) if (again[b] != pixels[b]) ++diff; std::printf("frame %u: %zu bytes differ from frame 1\n", f + 1, diff); if (diff != 0) { assets::Image img; img.width = settings.width; img.height = settings.height; img.pixels = again; (void)platform::write_file(out + ".frame" + std::to_string(f + 1) + ".png", assets::encode_png(img)); } }
        if (write_ref) { const std::string ref = test_scene_reference_path(platform_profile, dev->capabilities().backend); (void)platform::create_directories(std::string(platform::parent_path(ref))); if (!platform::write_file(ref, pixels)) { std::printf("cannot write %s\n", ref.c_str()); return 1; } std::printf("wrote %s\n", ref.c_str()); }
    }
    return 0;
}

int render_scene(std::span<const std::string_view> args) {
    return render_image(args, draw_scene);
}

int occlusion_bench(std::span<const std::string_view> args) {
    return street::bench(args.subspan(1));
}

bool probe_test_scene() {
    constexpr std::string_view kProbe = "test-scene";
    rhi::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == rhi::Backend::Null) return true;  // no image on the null backend
    if (!jobs::started()) jobs::start();
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    ecs::World world;
    TestScene ts;
    if (!build_test_scene(renderer, world, ts, error)) return probe_failed(kProbe, "scene: " + error);
    const RenderSettings settings = test_scene_settings();
    std::vector<std::uint8_t> pixels;
    if (!renderer.render_to_image(world, settings, pixels, error)) return probe_failed(kProbe, "frame: " + error);
    jage::jobs::stop();
    return probe_matches_reference(kProbe, pixels, test_scene_reference_path({}, dev->capabilities().backend), settings.width);
}

// The Low-profile lit path: Lit's specialised variants match their own reference.
bool probe_low_profile_lit_path() {
    constexpr std::string_view kProbe = "low-profile-lit-path";
    rhi::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == rhi::Backend::Null) return true;  // no image on the null backend
    if (!runs_low_profile(dev->capabilities().backend)) return true;  // the low profile's constant-buffer tables are no Vulkan path
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    const std::string previous = shaders::default_profile();
    shaders::set_default_profile("low");
    struct Restore { std::string p; ~Restore() { shaders::set_default_profile(p); } } restore{previous};
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    ecs::World world;
    TestScene ts;
    if (!build_test_scene(renderer, world, ts, error)) return probe_failed(kProbe, "scene: " + error);
    RenderSettings settings = test_scene_settings("low");
    std::vector<std::uint8_t> pixels;
    if (!renderer.render_to_image(world, settings, pixels, error)) return probe_failed(kProbe, "low frame: " + error);
    for (const Bucket& b : renderer.buckets())
        if (b.program == 0 && (b.variant & kLitSpecialised) == 0) return probe_failed(kProbe, "a Lit bucket of variant " + std::to_string(b.variant) + " is not specialised");
    if (!probe_matches_reference(kProbe, pixels, test_scene_reference_path("low", dev->capabilities().backend), settings.width)) return false;
    settings.sh_evaluation = ShEvaluation::PerPixel;
    const RenderSettings desk = test_scene_settings();
    settings.shadow_filter = desk.shadow_filter; settings.shadow_atlas = desk.shadow_atlas; settings.shadow_level_resolution = desk.shadow_level_resolution;  // the desktop's shadow tier: the lighting is compared
    if (!renderer.render_to_image(world, settings, pixels, error)) return probe_failed(kProbe, "per-pixel frame: " + error);
    return probe_matches_reference(kProbe, pixels, test_scene_reference_path({}, dev->capabilities().backend), settings.width);
}

// The test scene with a realtime reflection probe over the row; two frames are byte-identical.
bool probe_reflection_probes() {
    constexpr std::string_view kProbe = "reflection-probes";
    rhi::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == rhi::Backend::Null) return true;  // no image on the null backend
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    ecs::World world;
    TestScene ts;
    if (!build_test_scene(renderer, world, ts, error)) return probe_failed(kProbe, "scene: " + error);
    const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<ReflectionProbe>()};
    const ecs::Entity probe = world.create(types);
    world.get<scene::Transform>(probe)->position = {0, 1, 0};
    ReflectionProbe* rp = world.get<ReflectionProbe>(probe);
    rp->type = ReflectionProbeType::Realtime;
    rp->refresh_mode = ReflectionProbeRefreshMode::OnAwake;
    rp->time_slicing = ReflectionProbeTimeSlicing::NoTimeSlicing;
    rp->resolution = 32;
    rp->box_size = {12, 6, 12};
    rp->box_projection = true;
    world.advance_tick();
    RenderSettings settings = test_scene_settings();
    settings.reflection_probe_blending = true;
    settings.reflection_probe_box_projection = true;
    std::vector<std::uint8_t> first, second;
    if (!renderer.render_to_image(world, settings, first, error)) return probe_failed(kProbe, "first frame: " + error);
    if (renderer.stats().probe_faces != 6 || renderer.stats().reflection_probes != 1)
        return probe_failed(kProbe, "first frame rendered " + std::to_string(renderer.stats().probe_faces) + " probe faces of " + std::to_string(renderer.stats().reflection_probes) + " probes, 6 of 1 expected");
    if (!renderer.render_to_image(world, settings, second, error)) return probe_failed(kProbe, "second frame: " + error);
    if (renderer.stats().probe_faces != 0 || renderer.stats().reflection_probes != 1)
        return probe_failed(kProbe, "second frame rendered " + std::to_string(renderer.stats().probe_faces) + " probe faces of " + std::to_string(renderer.stats().reflection_probes) + " probes, 0 of 1 expected");
    if (!probe_frames_equal(kProbe, "test scene", first, second, settings.width)) return false;
    ReflectionProbeReadback r;
    if (!renderer.read_reflection_probe(probe.id(), r)) return probe_failed(kProbe, "the probe cannot be read back");
    if (!r.has_content || r.update_count != 1) return probe_failed(kProbe, "the probe has " + std::string(r.has_content ? "content" : "no content") + " after " + std::to_string(r.update_count) + " updates, content after 1 expected");
    return true;
}

bool probe_urp_shaders() {
    constexpr std::string_view kProbe = "urp-shaders";
    rhi::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == rhi::Backend::Null) return true;  // no image on the null backend
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    ecs::World world;
    UrpShaderScene us;
    if (!build_urp_shader_scene(renderer, world, us, error)) return probe_failed(kProbe, "scene: " + error);
    const RenderSettings settings = urp_shader_scene_settings();
    std::vector<std::uint8_t> first, second;
    if (!renderer.render_to_image(world, settings, first, error)) return probe_failed(kProbe, "first frame: " + error);
    if (renderer.stats().basemap_bakes != 1 || !renderer.stats().depth_texture || !renderer.stats().opaque_texture)
        return probe_failed(kProbe, "first frame baked " + std::to_string(renderer.stats().basemap_bakes) + " basemaps (1 expected), depth texture " + (renderer.stats().depth_texture ? "on" : "off") + ", opaque texture " + (renderer.stats().opaque_texture ? "on" : "off"));
    if (!renderer.render_to_image(world, settings, second, error)) return probe_failed(kProbe, "second frame: " + error);
    if (renderer.stats().basemap_bakes != 0) return probe_failed(kProbe, "second frame baked " + std::to_string(renderer.stats().basemap_bakes) + " basemaps again");
    return probe_frames_equal(kProbe, "URP shaders", first, second, settings.width) &&
           probe_matches_reference(kProbe, first, urp_shader_scene_reference_path(dev->capabilities().backend), settings.width);
}

// Every stage of the material shader library compiles in the low profile without diagnostics.
bool probe_urp_shaders_low_profile() {
    const std::string lib = shaders::engine_library_path();
    struct Entry { const char* file; const char* entry; shaders::Stage stage; };
    static const Entry entries[] = {
        {"lit.slang", "vsMain", shaders::Stage::Vertex}, {"lit.slang", "fsMain", shaders::Stage::Fragment}, {"lit.slang", "fsDepthNormals", shaders::Stage::Fragment},
        // Lit's specialised variants with the low profile's forms: every path, and the plain Lit material's
        {"lit.slang", "vsLit<2147483647>", shaders::Stage::Vertex}, {"lit.slang", "fsLit<2147483647>", shaders::Stage::Fragment}, {"lit.slang", "fsLitDepthNormals<2147483647>", shaders::Stage::Fragment},
        {"lit.slang", "vsLit<3158144>", shaders::Stage::Vertex}, {"lit.slang", "fsLit<3158144>", shaders::Stage::Fragment},
        {"particles.slang", "vsMain", shaders::Stage::Vertex}, {"particles.slang", "fsMain", shaders::Stage::Fragment}, {"particles.slang", "fsMainDebug", shaders::Stage::Fragment}, {"particles.slang", "fsDepthNormals", shaders::Stage::Fragment},
        {"terrain_lit.slang", "vsMain", shaders::Stage::Vertex}, {"terrain_lit.slang", "fsMain", shaders::Stage::Fragment}, {"terrain_lit.slang", "fsMainDBuffer", shaders::Stage::Fragment}, {"terrain_lit.slang", "fsMainDebug", shaders::Stage::Fragment}, {"terrain_lit.slang", "fsMainDBufferDebug", shaders::Stage::Fragment}, {"terrain_lit.slang", "fsDepthNormals", shaders::Stage::Fragment},
        {"terrain_lit.slang", "vsBasemap", shaders::Stage::Vertex}, {"terrain_lit.slang", "fsBasemapAlbedo", shaders::Stage::Fragment}, {"terrain_lit.slang", "fsBasemapMetallic", shaders::Stage::Fragment},
        {"shadow.slang", "vsMain", shaders::Stage::Vertex}, {"shadow.slang", "fsMain", shaders::Stage::Fragment},
        {"scene_copy.slang", "fsCopy", shaders::Stage::Fragment}, {"scene_copy.slang", "fsBoxDownsample", shaders::Stage::Fragment},
        {"depth_resolve.slang", "fsResolveLinearDepth", shaders::Stage::Fragment},
        {"skybox.slang", "vsSky", shaders::Stage::Vertex}, {"skybox.slang", "fsSky", shaders::Stage::Fragment}, {"skybox.slang", "fsSkyMap", shaders::Stage::Fragment},
        {"environment_bake.slang", "fsSkyRaster", shaders::Stage::Fragment}};
    for (const Entry& e : entries) {
        shaders::CompileRequest req;
        req.source_path = renderer_shader_path(e.file);
        req.search_paths = {platform::join(lib, "rhi"), platform::join(lib, "renderer")};
        req.entry = e.entry;
        req.stage = e.stage;
        req.target = shaders::Target::Spirv;
        req.profile = "low";
        if (!probe_compiles_clean("urp-shaders-low-profile", req)) return false;
    }
    return true;
}

// The decals' scene through both techniques against the profile's references within four levels.
bool probe_decals() {
    constexpr std::string_view kProbe = "decals";
    rhi::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == rhi::Backend::Null) return true;  // no image on the null backend
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    const std::string profile = shaders::profile_rules(shaders::default_profile()).low_variant ? "low" : "";
    for (const DecalSettings::Technique technique : {DecalSettings::Technique::DBuffer, DecalSettings::Technique::ScreenSpace}) {
        const std::string name = technique == DecalSettings::Technique::DBuffer ? "dbuffer" : "screen-space";
        Renderer renderer(*dev);
        std::string error;
        if (!renderer.init(error)) return probe_failed(kProbe, name + " renderer init: " + error);
        ecs::World world;
        DecalScene ds;
        if (!build_decal_scene(renderer, world, ds, technique, error)) return probe_failed(kProbe, name + " scene: " + error);
        const RenderSettings settings = decal_scene_settings(profile);
        std::vector<std::uint8_t> first, second;
        if (!renderer.render_to_image(world, settings, first, error)) return probe_failed(kProbe, name + " first frame: " + error);
        if (renderer.stats().decals == 0) return probe_failed(kProbe, name + " first frame drew no decal");
        if (technique == DecalSettings::Technique::DBuffer ? !renderer.stats().dbuffer : !renderer.stats().decal_screen_space) return probe_failed(kProbe, name + " first frame did not run its technique");
        if (!renderer.render_to_image(world, settings, second, error)) return probe_failed(kProbe, name + " second frame: " + error);
        const DecalTechnique resolved = technique == DecalSettings::Technique::DBuffer ? DecalTechnique::DBuffer : DecalTechnique::ScreenSpace;
        if (!probe_frames_equal(kProbe, name, first, second, settings.width)) return false;
        if (!probe_matches_reference(kProbe, first, decal_scene_reference_path(resolved, dev->capabilities().backend, profile), settings.width)) return false;
    }
    return true;
}

// every stage of decal.slang compiles in the low profile: no non-uniform resource index, no diagnostics
bool probe_decals_low_profile() {
    const std::string lib = shaders::engine_library_path();
    struct Entry { const char* entry; shaders::Stage stage; };
    static const Entry entries[] = {
        {"vsDecal", shaders::Stage::Vertex}, {"vsDecalMesh", shaders::Stage::Vertex},
        {"fsDBufferAlbedo", shaders::Stage::Fragment}, {"fsDBufferAlbedoNormal", shaders::Stage::Fragment}, {"fsDBufferAll", shaders::Stage::Fragment},
        {"fsDBufferMeshAlbedo", shaders::Stage::Fragment}, {"fsDBufferMeshAlbedoNormal", shaders::Stage::Fragment}, {"fsDBufferMeshAll", shaders::Stage::Fragment},
        {"fsEmissive", shaders::Stage::Fragment}, {"fsEmissiveMesh", shaders::Stage::Fragment},
        {"fsScreenSpace<0>", shaders::Stage::Fragment}, {"fsScreenSpace<1>", shaders::Stage::Fragment}, {"fsScreenSpace<2>", shaders::Stage::Fragment}, {"fsScreenSpace<6>", shaders::Stage::Fragment},
        {"fsScreenSpaceMesh<0>", shaders::Stage::Fragment}, {"fsScreenSpaceMesh<1>", shaders::Stage::Fragment}, {"fsScreenSpaceMesh<2>", shaders::Stage::Fragment}, {"fsScreenSpaceMesh<6>", shaders::Stage::Fragment}};
    for (const Entry& e : entries) {
        shaders::CompileRequest req;
        req.source_path = platform::join(platform::join(lib, "renderer"), "decal.slang");
        req.search_paths = {platform::join(lib, "rhi"), platform::join(lib, "renderer")};
        req.entry = e.entry;
        req.stage = e.stage;
        req.target = shaders::Target::Spirv;
        req.profile = "low";
        if (!probe_compiles_clean("decals-low-profile", req)) return false;
    }
    return true;
}

// A camera renders into a texture that the frame camera shows: the frame matches its reference.
bool probe_camera_targets() {
    constexpr std::string_view kProbe = "camera-targets";
    rhi::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == rhi::Backend::Null) return true;  // no image on the null backend
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    ecs::World world;
    CameraTargetScene cs;
    if (!build_camera_target_scene(renderer, world, cs, error)) return probe_failed(kProbe, "scene: " + error);
    const RenderSettings settings = test_scene_settings();
    std::vector<std::uint8_t> pixels;
    if (!renderer.render_to_image(world, settings, pixels, error)) return probe_failed(kProbe, "frame: " + error);
    if (renderer.stats().cameras != 2) return probe_failed(kProbe, "the frame rendered " + std::to_string(renderer.stats().cameras) + " cameras, 2 expected");
    return probe_matches_reference(kProbe, pixels, runtime_reference_path("render-texture", dev->capabilities().backend), settings.width);
}

// A mesh of two primitives draws each in its own material and an empty entry draws nothing; two renderers count as two.
bool probe_submeshes() {
    constexpr std::string_view kProbe = "submeshes";
    rhi::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == rhi::Backend::Null) return true;  // no image on the null backend
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    ecs::World world;
    SubmeshScene ss;
    if (!build_submesh_scene(renderer, world, ss, error)) return probe_failed(kProbe, "scene: " + error);
    const RenderSettings settings = test_scene_settings();
    std::vector<std::uint8_t> pixels;
    if (!renderer.render_to_image(world, settings, pixels, error)) return probe_failed(kProbe, "frame: " + error);
    std::string why;
    if (!submesh_scene_matches(world, ss, pixels, settings.width, settings.height, why)) return probe_failed(kProbe, why);
    if (renderer.stats().visible != 2) return probe_failed(kProbe, std::to_string(renderer.stats().visible) + " renderers visible, 2 expected");
    return true;
}

// Camera math round trips, the main camera query and the CPU side of runtime meshes, textures and materials.
bool probe_runtime_assets() {
    constexpr std::string_view kProbe = "runtime-assets";
    link_renderer_components();
    scene::link_builtin_components();
    ecs::World world;
    const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Camera>()};
    const ecs::Entity a = world.create(types), b = world.create(types);
    world.get<scene::Transform>(b)->position = {1, 2, 3};
    world.get<scene::Transform>(b)->rotation = quat_from_euler_degrees(-20, 35, 0);
    world.get<Camera>(b)->main = true;
    world.get<Camera>(a)->priority = 5;
    if (main_camera(world) != b) return probe_failed(kProbe, "the main camera query does not pick the camera marked main");
    const Camera& c = *world.get_read<Camera>(b);
    const Mat4 w = Extractor::world_matrix(world, b);
    const schema::Vec3 p{0.4f, 1.1f, -4};
    const schema::Vec3 s = world_to_screen_point(c, w, 640, 360, p);
    const schema::Vec3 back = screen_to_world_point(c, w, 640, 360, s);
    if (std::fabs(back.x - p.x) > 1e-3f || std::fabs(back.y - p.y) > 1e-3f || std::fabs(back.z - p.z) > 1e-3f) return probe_failed(kProbe, "a world point through the screen and back moves by more than 1e-3");
    const Ray r = screen_point_to_ray(c, w, 640, 360, {s.x, s.y});
    const schema::Vec3 d{p.x - r.origin.x, p.y - r.origin.y, p.z - r.origin.z};
    if (length(cross(d, r.direction)) > 1e-3f * length(d)) return probe_failed(kProbe, "the ray through a point's screen position misses the point");
    DynamicMesh m;
    const schema::Vec3 quad[] = {{0, 0, 0}, {1, 0, 0}, {1, 0, 1}, {0, 0, 1}};
    const std::uint32_t tris[] = {0, 2, 1, 0, 3, 2};
    if (!m.set_positions(quad) || !m.set_indices(tris) || !m.recalculate_normals() || m.normals()[0].y < 0.99f || m.bounds_max().x != 1) return probe_failed(kProbe, "a runtime quad's normals or bounds are wrong");
    const std::uint32_t bad[] = {0, 1, 4};
    if (m.set_indices(bad)) return probe_failed(kProbe, "a runtime mesh takes an index past its vertices");
    RuntimeTexture t(4, 2);
    t.set_pixel(3, 1, {1, 0.5f, 0, 1});
    std::string err;
    RuntimeTexture decoded;
    if (!decoded.load_image(t.encode_png(), err) || decoded.get_pixels32()[7] != Color32{255, 128, 0, 255}) return probe_failed(kProbe, "a runtime texture does not survive its PNG round trip " + err);
    RuntimeMaterial mat("SimpleLit");
    if (!mat.set_color("_BaseColor", {0, 1, 0, 1}) || !mat.set_keyword("_ALPHATEST_ON", true) || !mat.keyword("_ALPHATEST_ON") || !mat.set_texture_scale("_BaseMap", {2, 3})) return probe_failed(kProbe, "a runtime material refuses a colour, a keyword or a texture scale");
    schema::Vec4 st;
    if (!mat.get_vector("_BaseMap_ST", st) || st.x != 2 || st.y != 3) return probe_failed(kProbe, "a runtime material's texture scale does not read back");
    if (mat.set_float("no_such_property", 1)) return probe_failed(kProbe, "a runtime material takes a property its shader lacks");
    return true;
}

bool probe_stencil_queue() {
    constexpr std::string_view kProbe = "stencil-queue";
    rhi::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == rhi::Backend::Null) return true;
    if (!dev->supports_format(rhi::Format::D32FloatS8, rhi::TextureUsage::DepthStencil)) return true;
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    const rhi::Backend backend = dev->capabilities().backend;
    for (const std::uint32_t msaa : {1u, 4u}) {
        const std::string name = std::to_string(msaa) + " samples";
        Renderer renderer(*dev);
        std::string error;
        if (!renderer.init(error)) return probe_failed(kProbe, name + " renderer init: " + error);
        ecs::World world;
        StencilQueueScene sq;
        if (!build_stencil_queue_scene(renderer, world, sq, error)) return probe_failed(kProbe, name + " scene: " + error);
        if (Camera* cam = world.get<Camera>(sq.camera)) cam->msaa = msaa;
        const RenderSettings settings = stencil_queue_scene_settings(msaa);
        std::vector<std::uint8_t> first, second;
        if (!renderer.render_to_image(world, settings, first, error)) return probe_failed(kProbe, name + " first frame: " + error);
        if (!renderer.render_to_image(world, settings, second, error)) return probe_failed(kProbe, name + " second frame: " + error);
        if (!probe_frames_equal(kProbe, name, first, second, settings.width)) return false;
        const Camera& c = *world.get_read<Camera>(sq.camera);
        const Mat4 cw = Extractor::world_matrix(world, sq.camera);
        auto sample_world = [&](schema::Vec3 pt) -> const std::uint8_t* {
            const schema::Vec3 sp = world_to_screen_point(c, cw, settings.width, settings.height, pt);
            const std::uint32_t sx = static_cast<std::uint32_t>(std::clamp(static_cast<int>(sp.x), 0, static_cast<int>(settings.width) - 1));
            const std::uint32_t sy = static_cast<std::uint32_t>(std::clamp(static_cast<int>(sp.y), 0, static_cast<int>(settings.height) - 1));
            return first.data() + (static_cast<std::size_t>(sy) * settings.width + sx) * 4;
        };
        auto rgb = [](const std::uint8_t* px) { return std::to_string(px[0]) + "," + std::to_string(px[1]) + "," + std::to_string(px[2]); };
        const std::uint8_t* p_left = sample_world({-1.5f, -0.15f, 0.0f});
        const std::uint8_t* p_right = sample_world({1.5f, -0.15f, 0.0f});
        const std::uint8_t* p_water = sample_world({0.0f, 0.0f, 0.0f});
        if (!(p_left[0] > p_left[2] + 15)) return probe_failed(kProbe, name + ": the left box is not red, " + rgb(p_left));
        if (!(p_right[1] > p_right[0] + 30 && p_right[1] > p_right[2] + 30)) return probe_failed(kProbe, name + ": the right box is not green, " + rgb(p_right));
        if (!(p_water[2] > p_water[0] + 10 && p_water[1] < p_right[1] - 40)) return probe_failed(kProbe, name + ": the water is not blue over the boxes, " + rgb(p_water));
        if (!probe_matches_reference(kProbe, first, stencil_queue_scene_reference_path(msaa, backend), settings.width)) return false;
    }
    return true;
}

bool probe_directional_fill_shadow() {
    rhi::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev) return false;
    if (dev->capabilities().backend == rhi::Backend::Null) return true;
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return false;
    const std::uint32_t plane = renderer.meshes().add_primitive("probe/dir-fill-plane", make_plane(1, 1));
    const std::uint32_t cube = renderer.meshes().add_primitive("probe/dir-fill-caster", make_cube(1));
    GpuMaterial m;
    m.sampler = renderer.textures().sampler();
    m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.7f;
    const std::uint32_t mat = renderer.materials().add("probe/dir-fill-mat", m, "Lit", false, false);
    const ecs::TypeId mesh_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>()};
    const ecs::TypeId light_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Light>()};
    const ecs::TypeId cam_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Camera>()};
    const ecs::TypeId env_types[] = {ecs::type_id<Environment>()};
    ecs::World w;
    const ecs::Entity env_e = w.create(env_types);
    Environment* env = w.get<Environment>(env_e);
    env->ambient_mode = AmbientMode::Flat; env->ambient_sky_color = {0, 0, 0, 1}; env->ambient_intensity = 0.0f; env->reflection_intensity = 0.0f;
    auto place = [&](std::uint64_t mid, std::uint32_t mesh, const schema::Vec3& p, const schema::Vec3& sc, ShadowCastingMode cast) {
        const ecs::Entity e = w.create(mesh_types);
        w.get<scene::Transform>(e)->position = p; w.get<scene::Transform>(e)->scale = sc;
        MeshRenderer* mr = w.get<MeshRenderer>(e);
        mr->mesh.id = mid; mr->material.id = 590001; mr->shadow_casting_mode = cast;
        renderer.bind_mesh(mid, mesh); renderer.bind_material(590001, mat);
    };
    place(590101, plane, {0.0f, 0.0f, 0.0f}, {10.0f, 1.0f, 10.0f}, ShadowCastingMode::Off);
    place(590102, cube, {-2.5f, 2.0f, 0.0f}, {3.0f, 0.4f, 3.0f}, ShadowCastingMode::ShadowsOnly);
    const ecs::Entity sun_e = w.create(light_types);
    w.get<scene::Transform>(sun_e)->rotation = quat_from_euler_degrees(-90, 0, 0);
    Light* sun = w.get<Light>(sun_e);
    sun->kind = LightKind::Directional; sun->color = {1.0f, 0.0f, 0.0f}; set_reference_intensity(*sun, 4.0f); sun->shadows = true;
    const ecs::Entity fill_e = w.create(light_types);
    w.get<scene::Transform>(fill_e)->rotation = quat_from_euler_degrees(-35, 180, 0);
    Light* fill = w.get<Light>(fill_e);
    fill->kind = LightKind::Directional; fill->color = {0.0f, 1.0f, 0.0f}; set_reference_intensity(*fill, 2.0f); fill->shadows = false;
    const ecs::Entity cam_e = w.create(cam_types);
    w.get<scene::Transform>(cam_e)->position = {0.0f, 12.0f, 0.0f};
    w.get<scene::Transform>(cam_e)->rotation = quat_from_euler_degrees(-90, 0, 0);
    Camera* cam = w.get<Camera>(cam_e);
    cam->fov = 60; cam->msaa = 1; cam->clear_flags = CameraClearFlags::SolidColor; cam->clear_color = {0, 0, 0, 1}; cam->ev100 = 10;
    RenderSettings s;
    s.width = 64; s.height = 64; s.msaa = 1; s.shadows = true; s.shadow_distance = 30; s.shadow_levels = 2; s.shadow_level_resolution = 512;
    s.contact_shadows = ContactShadowsTier::Off; s.ambient_occlusion = AmbientOcclusionForm::Off;
    std::vector<float> ctrl, on;
    w.advance_tick();
    if (!renderer.render_to_float(w, s, ctrl, error)) return false;
    const std::uint32_t base_views = renderer.stats().shadow_views;
    fill->use_main_light_shadow = true; fill->shadows = true;
    w.advance_tick();
    if (!renderer.render_to_float(w, s, on, error)) return false;
    if (renderer.stats().shadow_views != base_views) return false;
    const float* csh = &ctrl[(32u * 64u + 20u) * 4u];
    const float* clit = &ctrl[(32u * 64u + 44u) * 4u];
    const float* osh = &on[(32u * 64u + 20u) * 4u];
    const float* olit = &on[(32u * 64u + 44u) * 4u];
    return clit[1] > 0.1f && std::fabs(csh[1] - clit[1]) < 1e-3f && olit[1] > 0.1f && osh[1] < 0.02f * olit[1];
}

}  // namespace
}  // namespace jage::renderer

JAGE_TEST_SCENE_PROBE("camera-targets", "renderer", &jage::renderer::probe_camera_targets);
JAGE_TEST_SCENE_PROBE("runtime-assets", "renderer", &jage::renderer::probe_runtime_assets);
JAGE_TEST_SCENE_PROBE("submeshes", "renderer", &jage::renderer::probe_submeshes);
JAGE_TEST_SCENE_PROBE("stencil-queue", "renderer", &jage::renderer::probe_stencil_queue);
JAGE_TEST_SCENE_PROBE("directional-fill-shadow", "renderer", &jage::renderer::probe_directional_fill_shadow);
JAGE_TEST_SCENE_PROBE("test-scene", "renderer", &jage::renderer::probe_test_scene);
JAGE_TEST_SCENE_PROBE("low-profile-lit-path", "renderer", &jage::renderer::probe_low_profile_lit_path);
JAGE_TEST_SCENE_PROBE("reflection-probes", "renderer", &jage::renderer::probe_reflection_probes);
JAGE_TEST_SCENE_PROBE("urp-shaders", "renderer", &jage::renderer::probe_urp_shaders);
JAGE_TEST_SCENE_PROBE("urp-shaders-low-profile", "renderer", &jage::renderer::probe_urp_shaders_low_profile);
JAGE_TEST_SCENE_PROBE("decals", "renderer", &jage::renderer::probe_decals);
JAGE_TEST_SCENE_PROBE("decals-low-profile", "renderer", &jage::renderer::probe_decals_low_profile);

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"render", "test-scene", "--out <png> [--write-ref] [--frames N] [--profile <name>] [--renderer <file>] [--no-lod-bias]", &jage::renderer::render_scene, {.values = "frames", .paths = "renderer", .flags = "write-ref no-lod-bias"}});

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"render", "urp-shaders", "--out <png> [--write-ref] [--frames N] [--profile <name>]", &jage::renderer::render_scene});

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"render", "impostors", "--out <png> [--write-ref] [--frames N] [--profile <name>]", &jage::renderer::render_scene});

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"render", "decals", "--out <png> [--write-ref] [--frames N] [--profile <name>] [--technique dbuffer|screen]", &jage::renderer::render_scene, {.values = "technique"}});

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"render", "runtime", "--out <png> [--write-ref] [--frames N] [--profile <name>]", &jage::renderer::render_scene});

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"render", "stencil-queue", "--out <png> [--write-ref] [--frames N] [--profile <name>]", &jage::renderer::render_scene});

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"render", "sprites", "--out <png> [--write-ref] [--frames N] [--profile <name>]", &jage::renderer::render_scene});

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"render", "sprite-masks", "--out <png> [--write-ref] [--frames N] [--profile <name>]", &jage::renderer::render_scene});
#if JAGE_PRIVATE_TESTS

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"render", "shadergraph", "--out <png> [--write-ref]", &jage::renderer::render_scene});
#endif

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"occlusion", "bench", "[--size WxH] [--frames N] [--rounds N] [--per-house 1..250] [--lists 1..500] [--aa 1|4|temporal|all] [--json]", &jage::renderer::occlusion_bench, {.values = "frames rounds per-house lists aa"}});
