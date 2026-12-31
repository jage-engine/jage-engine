#pragma once
#include "jage/core/fp_strict.hpp"
#include "jage/renderer/project_assets.hpp"

JAGE_FP_STRICT_BEGIN

// The renderer test scene: a ground, a row of meshes covering every shipped material shader, three lights, a camera.
namespace jage::renderer {

struct TestScene {
    std::vector<ecs::Entity> entities;
    ecs::Entity camera, sun, lamp, spot;
    std::uint32_t mesh_cube = 0, mesh_sphere = 0, mesh_plane = 0;
    std::vector<std::uint32_t> materials;  // store indices in shader order: Lit, Lit specular, SimpleLit, Unlit, Toon, Flat, transparent, alpha clip
};

[[nodiscard]] bool build_test_scene(Renderer& renderer, ecs::World& world, TestScene& out, std::string& error);
// engine/renderer/tests/ref/test-scene.rgba; a platform profile's own: test-scene-<profile>.rgba
[[nodiscard]] std::string test_scene_reference_path(std::string_view profile = {});
// test-scene[-<profile>].rgba, .d3d12.rgba on D3D12, .vulkan.rgba on Vulkan and .gles.rgba on OpenGL ES, whose shadow edges round apart from Metal's
[[nodiscard]] std::string test_scene_reference_path(std::string_view profile, rhi::Backend backend);
// True for the backends that own reference files (Metal's name.rgba, and every backend with a non-empty rhi::reference_suffix); any other names Metal's file and must not write it.
[[nodiscard]] inline bool owns_reference(rhi::Backend backend) noexcept { return backend == rhi::Backend::Metal || !rhi::reference_suffix(backend).empty(); }
// The low profile's shaders read constant-buffer handle tables, the low profile's path, which the Vulkan device does not bind (manual 08).
[[nodiscard]] constexpr bool runs_low_profile(rhi::Backend backend) noexcept { return backend != rhi::Backend::Vulkan; }
inline constexpr const char* kLowProfileSkipped = "    the low profile's constant-buffer tables are not a Vulkan path: skipped\n";
[[nodiscard]] RenderSettings test_scene_settings();     // 320x180, 2048 shadow atlas: what the reference was rendered with
// test_scene_settings() with the engine's renderer keys of a platform profile (renderer_profile_defaults)
[[nodiscard]] RenderSettings test_scene_settings(std::string_view profile);

// A camera renders a cube (layer 2) into a 64x64 render texture that an Unlit quad (layer 1) shows to the main camera.
struct CameraTargetScene {
    ecs::Entity main_camera, target_camera, cube, screen, sun;
    std::uint64_t render_texture = 0, cube_material = 0, screen_material = 0;
    std::uint32_t mesh_cube = 0, mesh_plane = 0;
};
[[nodiscard]] bool build_camera_target_scene(Renderer& renderer, ecs::World& world, CameraTargetScene& out, std::string& error);
// engine/renderer/tests/ref/runtime-<name>.rgba, runtime-<name><rhi::reference_suffix>.rgba on D3D12 and Vulkan
[[nodiscard]] std::string runtime_reference_path(std::string_view name, rhi::Backend backend);
// A 12 x 12 cell grid of two submeshes (green left, brown right) with colours and uvs; shape raises it into a hill.
struct DynamicMeshScene { std::uint64_t mesh = 0, materials[2] = {0, 0}; ecs::Entity parts[2]; };
[[nodiscard]] bool build_dynamic_mesh_scene(Renderer& renderer, ecs::World& world, DynamicMeshScene& out, std::string& error);
[[nodiscard]] bool shape_dynamic_mesh_scene(Renderer& renderer, const DynamicMeshScene& scene, float height);
// The draws scene: a floor and three boxes of a two-submesh runtime mesh under a sun that casts, as renderers or for the caller to draw.
struct DrawScene { std::uint64_t box = 0, packed_box = 0, floor = 0, materials[3] = {0, 0, 0}; std::vector<Mat4> boxes; std::vector<ecs::Entity> entities; ecs::Entity camera; };
[[nodiscard]] bool build_draw_scene(Renderer& renderer, ecs::World& world, bool entities, DrawScene& out, std::string& error);
// The same box packed into 20 bytes a vertex: half float positions and uvs, SNorm8 normals, UNorm8 colours.
[[nodiscard]] std::vector<VertexElement> packed_box_layout();
[[nodiscard]] std::vector<std::uint8_t> packed_box_vertices();
[[nodiscard]] std::vector<std::uint32_t> box_indices(std::uint32_t submesh);
// Four grey cubes of one runtime material; the second names a property block with a red _BaseColor.
struct MaterialOverrideScene { std::vector<ecs::Entity> cubes; std::uint32_t mesh_cube = 0; std::uint64_t material = 0, block = 0; };
[[nodiscard]] bool build_material_override_scene(Renderer& renderer, ecs::World& world, MaterialOverrideScene& out, std::string& error);
// One mesh of two quads as two primitives (manual 15, "Submeshes of an imported mesh"): `listed` draws them in [red, blue],
// `holed` beside it in [red, empty]; `samples` are the four quads' centres, the last one drawing nothing.
struct SubmeshScene { ecs::Entity camera, listed, holed; std::uint64_t mesh = 0, red = 0, blue = 0; schema::Vec3 samples[4]; assets::MeshPrimitive primitives[2]; };
[[nodiscard]] bool build_submesh_scene(Renderer& renderer, ecs::World& world, SubmeshScene& out, std::string& error);
// The frame shows red, blue, red and the black clear colour at the samples; `why` names the first that does not.
[[nodiscard]] bool submesh_scene_matches(const ecs::World& world, const SubmeshScene& scene, const std::vector<std::uint8_t>& rgba, std::uint32_t width, std::uint32_t height, std::string& why);
// The sprite scene (manual 46, "Drawing sprites"): a red and a blue atlas sprite (the blue one trimmed and flipped), a green runtime
// sprite and a grey Multiply sprite over the red one's lower half; `samples` are red, blue, green, the Multiply overlap and the clear colour.
struct SpriteScene {
    static constexpr std::uint64_t kAtlas = 0x5350524954455331ull, kRed = 0x5350524954455341ull, kBlue = kRed + 1, kMultiply = 0x535052495445534Dull;
    ecs::Entity camera, red, blue, loose, multiply;
    std::uint64_t green = 0, grey = 0;
    schema::Vec3 samples[5];
};
[[nodiscard]] bool build_sprite_scene(Renderer& renderer, ecs::World& world, SpriteScene& out, std::string& error);
[[nodiscard]] RenderSettings sprite_scene_settings();
[[nodiscard]] bool camera_2d_sequence(Renderer& renderer, ecs::World& world, const SpriteScene& sample, std::string& error);
[[nodiscard]] bool sprite_scene_matches(const ecs::World& world, const SpriteScene& scene, const std::vector<std::uint8_t>& rgba, std::uint32_t width, std::uint32_t height, std::string& why);
// The draw-bound scene (manual 46, "The draw-call bound"): `count` sprites over `images` generated images of `size_px` texels, packed
// lossless and point-filtered into `atlases` atlases, round the sorting layers at orders 0 and 1, every third flipped, at z = 0.
struct SpriteBoundOptions {
    std::uint32_t count = 10000, atlases = 1, images = 800, size_px = 120, sorting_layers = 2;
    std::uint32_t masks = 0;   // sprite masks over the grid (the stencil on), each covering order 0 of one sorting layer in turn; every fourth sprite drawn inside them
    std::uint32_t groups = 0;  // sorting groups the sprites are children of in turn
    std::uint32_t frame_count = 0;  // the camera frames the grid of max(count, frame_count) sprites
    SpriteDrawMode mode = SpriteDrawMode::Simple;
};
struct SpriteBoundScene {
    ecs::Entity camera;
    std::vector<ecs::Entity> sprites, masks, groups;
    std::uint32_t layers = 0;  // atlas layers over every atlas
};
[[nodiscard]] bool build_sprite_bound_scene(Renderer& renderer, ecs::World& world, const SpriteBoundOptions& options, SpriteBoundScene& out, std::string& error);
[[nodiscard]] SpriteSettings sprite_bound_layers(std::uint32_t count = 2);  // Default, then "Layer <id>" for ids 1 to count - 1
[[nodiscard]] RenderSettings sprite_bound_scene_settings();
[[nodiscard]] std::string sprite_bound_reference_name(rhi::Backend backend);
// The sprite mask scene (manual 46, "Sprite masks"): a disc mask of range (Default 0, Default 2], sprites inside and outside it at
// order 1, one inside it past the range and a plain one at order 3; `samples`: red in the disc, blue beside it twice, green, clear.
struct SpriteMaskScene {
    static constexpr std::uint64_t kAtlas = 0x534D41534B530001ull, kDisc = kAtlas + 1, kRed = kAtlas + 2, kBlue = kAtlas + 3, kGreen = kAtlas + 4;
    ecs::Entity camera, mask, inside, outside, past_range, plain;
    schema::Vec3 samples[5];
};
[[nodiscard]] bool build_sprite_mask_scene(Renderer& renderer, ecs::World& world, SpriteMaskScene& out, std::string& error);
[[nodiscard]] RenderSettings sprite_mask_scene_settings();
[[nodiscard]] bool sprite_mask_scene_matches(const ecs::World& world, const SpriteMaskScene& scene, const std::vector<std::uint8_t>& rgba, std::uint32_t width, std::uint32_t height, std::string& why);
[[nodiscard]] std::string sprite_mask_reference_name(rhi::Backend backend);
// The camera target read into an sRGB runtime texture, encoded to PNG and decoded: RGBA8 rows top-down.
[[nodiscard]] bool camera_target_readback(Renderer& renderer, const CameraTargetScene& scene, std::vector<std::uint8_t>& rgba8, std::string& error);
// Renders the runtime scenes and writes every runtime-<name> reference of `backend` (`jage render runtime --write-ref`).
[[nodiscard]] bool write_runtime_references(Renderer& renderer, rhi::Backend backend, std::vector<std::string>& written, std::string& error);

// Particle quad facing +z (uv rectangles u0, v0, u1, v1 from top-left); terrain patch with (0, 0) at its origin corner.
struct ParticleQuad { std::vector<GpuVertex> vertices; std::vector<std::uint32_t> indices; };
[[nodiscard]] ParticleQuad make_particle_quad(const schema::Vec3& centre, float width, float height, const float uv[4], const float uv2[4], float anim_blend, const float color[4]);
[[nodiscard]] assets::MeshPrimitive make_terrain_mesh(float size_x, float size_z, std::uint32_t cells, float amplitude);

// Layered surfaces, particles and terrain (`jage render urp-shaders`).
struct UrpShaderScene {
    std::vector<ecs::Entity> entities;
    ecs::Entity camera, sun;
    std::uint32_t mesh_sphere = 0, mesh_cube = 0, mesh_plane = 0, mesh_terrain = 0, mesh_particle = 0, mesh_particle_flip = 0, mesh_particle_soft = 0;
    std::vector<std::uint32_t> materials;  // ground, Complex Lit, Lit detail, preserve specular, flipbook, additive, soft, multiply, distortion, terrain, checker
};
[[nodiscard]] bool build_urp_shader_scene(Renderer& renderer, ecs::World& world, UrpShaderScene& out, std::string& error);
[[nodiscard]] RenderSettings urp_shader_scene_settings();     // depth and opaque textures for soft particles and distortion
[[nodiscard]] std::string urp_shader_scene_reference_name(rhi::Backend backend);  // material-layers.rgba, material-layers.d3d12.rgba on D3D12
[[nodiscard]] std::string urp_shader_scene_reference_path(rhi::Backend backend);  // engine/renderer/tests/ref/<the name>

// The decals' test scene (manual chapter 15, "Decals"): adds a DecalFeature with `technique` and decal layers on.
struct DecalScene {
    std::vector<ecs::Entity> entities, projectors;
    ecs::Entity camera, sun, lamp;
    std::map<std::string, std::uint32_t> decal_materials;  // store handles by key
};
[[nodiscard]] bool build_decal_scene(Renderer& renderer, ecs::World& world, DecalScene& out, DecalSettings::Technique technique, std::string& error);
[[nodiscard]] RenderSettings decal_scene_settings(std::string_view profile = {});  // the test scene's settings (320x180, 2048 shadow atlas) with a platform profile's renderer keys
[[nodiscard]] std::string decal_scene_reference_name(DecalTechnique technique, rhi::Backend backend, std::string_view profile = {});
[[nodiscard]] std::string decal_scene_reference_path(DecalTechnique technique, rhi::Backend backend, std::string_view profile = {});
[[nodiscard]] std::string shadergraph_fog_max_reference_name(rhi::Backend backend);  // shadergraph-fog-max.rgba, .d3d12.rgba, .vulkan.rgba
[[nodiscard]] std::string shadergraph_fog_max_reference_path(rhi::Backend backend);  // engine/renderer/tests/ref/<that name>
[[nodiscard]] bool render_shadergraph_fog_max_grid(Renderer& renderer, std::vector<std::uint8_t>& out_rgba, std::string& error);

// Stencil and after-depth-copy queue scene: queue-2000 cube vs queue-2990 stencil-marking cube under JAGE/Water + stencil-tested pass.
struct StencilQueueScene {
    ecs::Entity camera, sun, floor, left_cube, right_cube, water, overlay;
    std::uint64_t mat_floor = 0, mat_left = 0, mat_right = 0, mat_water = 0, mat_overlay = 0;
};
[[nodiscard]] bool build_stencil_queue_scene(Renderer& renderer, ecs::World& world, StencilQueueScene& out, std::string& error);
[[nodiscard]] RenderSettings stencil_queue_scene_settings(std::uint32_t msaa = 1);
[[nodiscard]] std::string stencil_queue_scene_reference_name(std::uint32_t msaa, rhi::Backend backend);
[[nodiscard]] std::string stencil_queue_scene_reference_path(std::uint32_t msaa, rhi::Backend backend);

}  // namespace jage::renderer

JAGE_FP_STRICT_END
