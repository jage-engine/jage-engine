// source: own, manual 15 "Runtime meshes, textures and materials"

// The runtime scenes of the tests, the camera-targets and submeshes probes and `jage render runtime --write-ref`.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/saturate.hpp"

#include "jage/platform/file.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/core/detmath.hpp"

namespace jage::renderer {

namespace {
ecs::Entity spawn_at(ecs::World& world, const schema::Vec3& pos, const schema::Quat& rot, const schema::Vec3& scale, ecs::TypeId extra) {
    const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), extra};
    const ecs::Entity e = world.create(types);
    scene::Transform* t = world.get<scene::Transform>(e);
    t->position = pos; t->rotation = rot; t->scale = scale;
    return e;
}
ecs::Entity spawn_renderer(ecs::World& world, const schema::Vec3& pos, const schema::Quat& rot, const schema::Vec3& scale, std::uint64_t mesh, std::uint64_t material, std::uint32_t layers) {
    const ecs::Entity e = spawn_at(world, pos, rot, scale, ecs::type_id<MeshRenderer>());
    MeshRenderer* mr = world.get<MeshRenderer>(e);
    mr->mesh.id = mesh; mr->material.id = material; mr->layers = layers;
    return e;
}
}  // namespace

std::string runtime_reference_path(std::string_view name, rhi::Backend backend) {
    const std::string p = test_scene_reference_path();
    return platform::join(std::string(platform::parent_path(p)), "runtime-" + std::string(name) + std::string(rhi::reference_suffix(backend)) + ".rgba");
}

bool build_camera_target_scene(Renderer& renderer, ecs::World& world, CameraTargetScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    out.mesh_cube = renderer.meshes().add_primitive("runtime/cube", make_cube(1));
    out.mesh_plane = renderer.meshes().add_primitive("runtime/plane", make_plane(2, 1));
    if (out.mesh_cube == 0 || out.mesh_plane == 0) { error = "camera target scene meshes did not upload"; return false; }
    constexpr std::uint64_t kCube = 7001, kPlane = 7002;
    renderer.bind_mesh(kCube, out.mesh_cube);
    renderer.bind_mesh(kPlane, out.mesh_plane);
    out.render_texture = renderer.create_render_texture("camera-target", 64, 64);
    if (out.render_texture == 0) { error = "render texture failed"; return false; }
    RuntimeMaterial cube("Lit");
    if (!cube.set_color("_BaseColor", {0.9f, 0.45f, 0.1f, 1})) { error = "camera target scene materials"; return false; }
    if (!cube.set_float("_Smoothness", 0.4f)) { error = "camera target scene materials"; return false; }
    out.cube_material = renderer.create_material("cube", cube);
    RuntimeMaterial screen("Unlit");
    if (!screen.set_texture("_BaseMap", Renderer::texture_reference(out.render_texture)) || !screen.set_texture_scale("_BaseMap", {0.25f, 0.25f}) || !screen.set_texture_offset("_BaseMap", {0, 0.75f})) { error = "camera target scene materials"; return false; }  // make_plane's uv runs to 4; tiling acts in uv with v from the bottom
    out.screen_material = renderer.create_material("screen", screen);
    // the cube on layer 2 only the target camera sees; the quad on layer 1 only the main camera sees
    out.cube = spawn_renderer(world, {0, 0, 0}, quat_from_euler_degrees(0, 30, 0), {1, 1, 1}, kCube, out.cube_material, 2);
    out.screen = spawn_renderer(world, {0, 1.5f, 0}, quat_from_euler_degrees(90, 0, 0), {1, 1, 1}, kPlane, out.screen_material, 1);
    out.sun = spawn_at(world, {0, 5, 0}, quat_from_euler_degrees(-40, 30, 0), {1, 1, 1}, ecs::type_id<Light>());
    Light* sun = world.get<Light>(out.sun);
    sun->kind = LightKind::Directional; set_reference_intensity(*sun, 2); sun->shadows = false;
    out.target_camera = spawn_at(world, {0, 0.8f, 2.6f}, quat_from_euler_degrees(-15, 0, 0), {1, 1, 1}, ecs::type_id<Camera>());
    Camera* tc = world.get<Camera>(out.target_camera);
    tc->layers = 2; tc->clear_flags = CameraClearFlags::SolidColor; tc->clear_color = {0.05f, 0.15f, 0.4f, 1}; tc->msaa = 1; tc->target_texture.id = out.render_texture;
    out.main_camera = spawn_at(world, {0, 1.5f, 3.2f}, {}, {1, 1, 1}, ecs::type_id<Camera>());
    Camera* mc = world.get<Camera>(out.main_camera);
    mc->layers = 1; mc->clear_flags = CameraClearFlags::SolidColor; mc->clear_color = {0.2f, 0.2f, 0.2f, 1}; mc->main = true;
    world.advance_tick();
    return true;
}

namespace {
constexpr std::uint32_t kGridCells = 12, kGridRow = kGridCells + 1;
std::vector<schema::Vec3> grid_positions(float height) {
    std::vector<schema::Vec3> pos;
    for (std::uint32_t z = 0; z < kGridRow; ++z) for (std::uint32_t x = 0; x < kGridRow; ++x) { const float px = -2 + 4.0f * static_cast<float>(x) / kGridCells, pz = -2 + 4.0f * static_cast<float>(z) / kGridCells; pos.push_back({px, height * core::detmath::expf(-(px * px + pz * pz)), pz}); }
    return pos;
}
ecs::Entity add_sun(ecs::World& world, const schema::Quat& rot) {
    const ecs::Entity sun = spawn_at(world, {0, 5, 0}, rot, {1, 1, 1}, ecs::type_id<Light>());
    world.get<Light>(sun)->kind = LightKind::Directional;
    set_reference_intensity(*world.get<Light>(sun), 2);
    return sun;
}
}  // namespace

bool build_dynamic_mesh_scene(Renderer& renderer, ecs::World& world, DynamicMeshScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    out.mesh = renderer.create_mesh("terrain");
    DynamicMesh& mesh = *renderer.dynamic_mesh(out.mesh);
    std::vector<schema::Color> colors;
    std::vector<schema::Vec2> uvs;
    for (std::uint32_t z = 0; z < kGridRow; ++z) for (std::uint32_t x = 0; x < kGridRow; ++x) { colors.push_back({static_cast<float>(x) / kGridCells, 0.5f, static_cast<float>(z) / kGridCells, 1}); uvs.push_back({static_cast<float>(x) / kGridCells, static_cast<float>(z) / kGridCells}); }
    std::vector<std::uint32_t> left, right;
    for (std::uint32_t z = 0; z < kGridCells; ++z) for (std::uint32_t x = 0; x < kGridCells; ++x) {
        const std::uint32_t a = z * kGridRow + x, b = a + 1, c = a + kGridRow, d = c + 1;
        auto& part = x < kGridCells / 2 ? left : right;
        part.insert(part.end(), {a, c, b, b, c, d});
    }
    mesh.set_submesh_count(2);
    if (!mesh.set_positions(grid_positions(0)) || !mesh.set_colors(colors) || !mesh.set_uvs(0, uvs) || !mesh.set_indices(left, 0) || !mesh.set_indices(right, 1) || !mesh.recalculate_normals() || !mesh.recalculate_tangents()) { error = "dynamic mesh scene: the mesh was refused"; return false; }
    RuntimeMaterial green("Lit"), brown("Lit");
    if (!green.set_color("_BaseColor", {0.2f, 0.7f, 0.25f, 1}) || !green.set_float("_Smoothness", 0.5f) ||
        !brown.set_color("_BaseColor", {0.6f, 0.4f, 0.2f, 1}) || !brown.set_float("_Smoothness", 0.5f)) { error = "dynamic mesh scene materials"; return false; }
    out.materials[0] = renderer.create_material("green", green);
    out.materials[1] = renderer.create_material("brown", brown);
    for (std::uint32_t s = 0; s < 2; ++s) out.parts[s] = spawn_renderer(world, {0, 0, 0}, {}, {1, 1, 1}, Renderer::submesh_id(out.mesh, s), out.materials[s], 1);
    (void)add_sun(world, quat_from_euler_degrees(-50, 40, 0));
    (void)spawn_at(world, {0, 3.2f, 4.2f}, quat_from_euler_degrees(-35, 0, 0), {1, 1, 1}, ecs::type_id<Camera>());
    world.advance_tick();
    return true;
}

namespace {
// The box's faces: normal, then the two edge directions whose cross product is the normal (counter-clockwise from outside).
constexpr float kBoxFaces[6][9] = {{1, 0, 0, 0, 1, 0, 0, 0, 1}, {-1, 0, 0, 0, 0, 1, 0, 1, 0}, {0, 1, 0, 0, 0, 1, 1, 0, 0}, {0, -1, 0, 1, 0, 0, 0, 0, 1}, {0, 0, 1, 1, 0, 0, 0, 1, 0}, {0, 0, -1, 0, 1, 0, 1, 0, 0}};
struct BoxVertex { schema::Vec3 position, normal; schema::Vec2 uv; schema::Color color; };
std::vector<BoxVertex> box_vertices() {
    std::vector<BoxVertex> out;
    for (const auto& f : kBoxFaces) {
        const schema::Vec3 n{f[0], f[1], f[2]}, u{f[3], f[4], f[5]}, v{f[6], f[7], f[8]};
        const float corners[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
        for (const auto& k : corners)
            out.push_back({{(n.x + u.x * k[0] + v.x * k[1]) * 0.5f, (n.y + u.y * k[0] + v.y * k[1]) * 0.5f, (n.z + u.z * k[0] + v.z * k[1]) * 0.5f}, n, {k[0] * 0.5f + 0.5f, k[1] * 0.5f + 0.5f}, {1, 1, 1, 1}});
    }
    return out;
}
// exact for the box's values: 0, 0.5 and 1 with either sign
std::uint16_t half_bits(float v) noexcept {
    const std::uint16_t sign = v < 0 ? 0x8000u : 0u;
    const float a = std::fabs(v);
    return static_cast<std::uint16_t>(sign | (a == 0 ? 0u : a == 0.5f ? 0x3800u : 0x3C00u));
}
}  // namespace

std::vector<std::uint32_t> box_indices(std::uint32_t submesh) {
    std::vector<std::uint32_t> out;
    for (std::uint32_t f = 0; f < 6; ++f) {
        if ((f == 2) != (submesh == 0)) continue;  // submesh 0: the top face
        const std::uint32_t b = f * 4;
        out.insert(out.end(), {b, b + 1, b + 2, b, b + 2, b + 3});
    }
    return out;
}

std::vector<VertexElement> packed_box_layout() {
    return {{VertexAttribute::Position, VertexFormat::Float16, 4}, {VertexAttribute::Normal, VertexFormat::SNorm8, 4}, {VertexAttribute::Color, VertexFormat::UNorm8, 4}, {VertexAttribute::TexCoord0, VertexFormat::Float16, 2}};
}

std::vector<std::uint8_t> packed_box_vertices() {
    std::vector<std::uint8_t> out;
    auto snorm = [](float v) { return static_cast<std::uint8_t>(static_cast<std::int8_t>(jage::core::saturate_cast<long>(std::round(v * 127.0f)))); };
    for (const BoxVertex& v : box_vertices()) {
        const std::uint16_t position[4] = {half_bits(v.position.x), half_bits(v.position.y), half_bits(v.position.z), half_bits(1)};
        const std::uint8_t normal[4] = {snorm(v.normal.x), snorm(v.normal.y), snorm(v.normal.z), 127};
        const std::uint8_t color[4] = {255, 255, 255, 255};
        const std::uint16_t uv[2] = {half_bits(v.uv.x), half_bits(v.uv.y)};
        const std::size_t at = out.size();
        out.resize(at + 20);
        std::memcpy(&out[at], position, 8); std::memcpy(&out[at + 8], normal, 4); std::memcpy(&out[at + 12], color, 4); std::memcpy(&out[at + 16], uv, 4);
    }
    return out;
}

bool build_draw_scene(Renderer& renderer, ecs::World& world, bool entities, DrawScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    const std::vector<BoxVertex> verts = box_vertices();
    std::vector<schema::Vec3> positions, normals;
    std::vector<schema::Vec2> uvs;
    std::vector<schema::Color> colors;
    for (const BoxVertex& v : verts) { positions.push_back(v.position); normals.push_back(v.normal); uvs.push_back(v.uv); colors.push_back(v.color); }
    out.box = renderer.create_mesh("draws-box");
    DynamicMesh& box = *renderer.dynamic_mesh(out.box);
    box.set_submesh_count(2);
    if (!box.set_positions(positions) || !box.set_normals(normals) || !box.set_uvs(0, uvs) || !box.set_colors(colors) || !box.set_indices(box_indices(0), 0) || !box.set_indices(box_indices(1), 1)) { error = "draws scene box"; return false; }
    out.packed_box = renderer.create_mesh("draws-packed-box");
    DynamicMesh& packed = *renderer.dynamic_mesh(out.packed_box);
    packed.set_submesh_count(2);
    const std::vector<VertexElement> layout = packed_box_layout();
    const std::vector<std::uint8_t> bytes = packed_box_vertices();
    if (!packed.set_vertex_stream(layout, static_cast<std::uint32_t>(verts.size()), bytes) || !packed.set_indices(box_indices(0), 0) || !packed.set_indices(box_indices(1), 1)) { error = "draws scene packed box"; return false; }
    constexpr std::uint64_t kFloor = 7101;
    const std::uint32_t floor = renderer.meshes().add_primitive("draws/floor", make_plane(8, 1));
    if (floor == 0) { error = "draws scene floor"; return false; }
    renderer.bind_mesh(kFloor, floor);
    out.floor = kFloor;
    RuntimeMaterial top("Lit"), sides("Lit"), ground("Lit");
    if (!top.set_color("_BaseColor", {0.9f, 0.45f, 0.1f, 1}) || !top.set_float("_Smoothness", 0.5f) ||
        !sides.set_color("_BaseColor", {0.15f, 0.35f, 0.8f, 1}) || !sides.set_float("_Smoothness", 0.5f) ||
        !ground.set_color("_BaseColor", {0.6f, 0.6f, 0.6f, 1}) || !ground.set_float("_Smoothness", 0.5f)) { error = "draws scene materials"; return false; }
    out.materials[0] = renderer.create_material("draws-top", top);
    out.materials[1] = renderer.create_material("draws-sides", sides);
    out.materials[2] = renderer.create_material("draws-floor", ground);
    (void)spawn_renderer(world, {0, 0, 0}, {}, {1, 1, 1}, kFloor, out.materials[2], 1);
    const schema::Vec3 at[3] = {{-1.5f, 0.5f, 0}, {0, 0.5f, 0.5f}, {1.5f, 0.5f, 0}};
    out.boxes.clear();
    out.entities.clear();
    for (const schema::Vec3& p : at) {
        out.boxes.push_back(Mat4::translation(p.x, p.y, p.z));
        if (!entities) continue;
        for (std::uint32_t s = 0; s < 2; ++s) out.entities.push_back(spawn_renderer(world, p, {}, {1, 1, 1}, Renderer::submesh_id(out.box, s), out.materials[s], 1));
    }
    const ecs::Entity sun = add_sun(world, quat_from_euler_degrees(-50, 40, 0));
    world.get<Light>(sun)->shadows = true;
    out.camera = spawn_at(world, {0, 3.2f, 4.6f}, quat_from_euler_degrees(-35, 0, 0), {1, 1, 1}, ecs::type_id<Camera>());
    world.advance_tick();
    return true;
}

bool shape_dynamic_mesh_scene(Renderer& renderer, const DynamicMeshScene& scene, float height) {
    DynamicMesh* mesh = renderer.dynamic_mesh(scene.mesh);
    if (mesh == nullptr || !mesh->set_positions(grid_positions(height)) || !mesh->recalculate_normals()) return false;
    mesh->recalculate_bounds();
    return true;
}

bool build_material_override_scene(Renderer& renderer, ecs::World& world, MaterialOverrideScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    out.mesh_cube = renderer.meshes().add_primitive("override/cube", make_cube(0.8f));
    if (out.mesh_cube == 0) { error = "material override scene mesh"; return false; }
    constexpr std::uint64_t kCube = 8001;
    renderer.bind_mesh(kCube, out.mesh_cube);
    RuntimeMaterial grey("Lit");
    if (!grey.set_color("_BaseColor", {0.6f, 0.6f, 0.6f, 1}) || !grey.set_float("_Smoothness", 0.3f)) { error = "material override scene material"; return false; }
    out.material = renderer.create_material("grey", grey);
    for (int i = 0; i < 4; ++i) {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>(), ecs::type_id<MaterialOverride>()};
        const ecs::Entity e = world.create(types);
        world.get<scene::Transform>(e)->position = {-1.8f + 1.2f * static_cast<float>(i), 0.4f, 0};
        world.get<MeshRenderer>(e)->mesh.id = kCube;
        world.get<MeshRenderer>(e)->material.id = out.material;
        out.cubes.push_back(e);
    }
    (void)add_sun(world, quat_from_euler_degrees(-45, 30, 0));
    (void)spawn_at(world, {0, 1.6f, 4.5f}, quat_from_euler_degrees(-15, 0, 0), {1, 1, 1}, ecs::type_id<Camera>());
    out.block = renderer.create_property_block();
    renderer.property_block(out.block)->set_color("_BaseColor", {0.9f, 0.1f, 0.1f, 1});
    world.get<MaterialOverride>(out.cubes[1])->block = out.block;
    world.advance_tick();
    return true;
}

namespace {
// A quad in the z = 0 plane from x0 to x1, y -1 to 1, wound both ways so every cull mode draws it.
assets::MeshPrimitive quad_primitive(float x0, float x1) {
    assets::MeshPrimitive q;
    q.positions = {{x0, -1, 0}, {x1, -1, 0}, {x1, 1, 0}, {x0, 1, 0}};
    q.normals.assign(4, assets::Vec3{0, 0, 1});
    q.uv0 = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    q.indices = {0, 1, 2, 0, 2, 3, 0, 2, 1, 0, 3, 2};
    q.bounds_min = {x0, -1, 0};
    q.bounds_max = {x1, 1, 0};
    assets::generate_tangents(q);
    return q;
}
}  // namespace

bool build_submesh_scene(Renderer& renderer, ecs::World& world, SubmeshScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    out.primitives[0] = quad_primitive(-1.0f, -0.1f);
    out.primitives[1] = quad_primitive(0.1f, 1.0f);
    const std::uint32_t left = renderer.meshes().add_primitive("submesh/left", out.primitives[0]);
    const std::uint32_t right = renderer.meshes().add_primitive("submesh/right", out.primitives[1]);
    if (left == 0 || right == 0) { error = "submesh scene meshes did not upload"; return false; }
    out.mesh = 9001;
    const std::uint32_t parts[] = {left, right};
    renderer.bind_mesh_parts(out.mesh, parts);
    RuntimeMaterial red("Unlit"), blue("Unlit");
    if (!red.set_color("_BaseColor", {1, 0, 0, 1}) || !blue.set_color("_BaseColor", {0, 0, 1, 1})) { error = "submesh scene materials"; return false; }
    out.red = renderer.create_material("submesh-red", red);
    out.blue = renderer.create_material("submesh-blue", blue);
    out.listed = spawn_renderer(world, {-1.1f, 0, 0}, {}, {1, 1, 1}, out.mesh, out.red, 1);
    out.holed = spawn_renderer(world, {1.1f, 0, 0}, {}, {1, 1, 1}, out.mesh, out.red, 1);
    for (const std::uint64_t m : {out.red, out.blue}) world.get<MeshRenderer>(out.listed)->materials.push_back({m});
    for (const std::uint64_t m : {out.red, std::uint64_t{0}}) world.get<MeshRenderer>(out.holed)->materials.push_back({m});
    out.samples[0] = {-1.65f, 0, 0}; out.samples[1] = {-0.55f, 0, 0}; out.samples[2] = {0.55f, 0, 0}; out.samples[3] = {1.65f, 0, 0};
    out.camera = spawn_at(world, {0, 0, 4}, {}, {1, 1, 1}, ecs::type_id<Camera>());
    Camera* c = world.get<Camera>(out.camera);
    c->clear_flags = CameraClearFlags::SolidColor; c->clear_color = {0, 0, 0, 1}; c->main = true; c->post_processing = false;
    world.advance_tick();
    return true;
}

bool submesh_scene_matches(const ecs::World& world, const SubmeshScene& scene, const std::vector<std::uint8_t>& rgba, std::uint32_t width, std::uint32_t height, std::string& why) {
    const Camera* c = world.get_read<Camera>(scene.camera);
    if (c == nullptr || rgba.size() != static_cast<std::size_t>(width) * height * 4u) { why = "no camera or no frame"; return false; }
    const Mat4 cw = Extractor::world_matrix(world, scene.camera);
    static constexpr const char* kWant[] = {"red", "blue", "red", "the clear colour"};
    for (int i = 0; i < 4; ++i) {
        const schema::Vec3 v = world_to_viewport_point(*c, cw, camera_aspect(*c, width, height), scene.samples[i]);
        const auto x = static_cast<std::uint32_t>(std::clamp(v.x * static_cast<float>(width), 0.0f, static_cast<float>(width - 1)));
        const auto y = static_cast<std::uint32_t>(std::clamp(v.y * static_cast<float>(height), 0.0f, static_cast<float>(height - 1)));
        const std::uint8_t* p = &rgba[(static_cast<std::size_t>(y) * width + x) * 4u];
        const bool ok = i == 0 || i == 2 ? p[0] > 180 && p[1] < 60 && p[2] < 60 : i == 1 ? p[2] > 180 && p[0] < 60 && p[1] < 60 : p[0] < 30 && p[1] < 30 && p[2] < 30;
        if (!ok) { why = "sample " + std::to_string(i) + " at " + std::to_string(x) + "," + std::to_string(y) + " is " + std::to_string(p[0]) + " " + std::to_string(p[1]) + " " + std::to_string(p[2]) + ", not " + kWant[i]; return false; }
    }
    return true;
}

bool camera_target_readback(Renderer& renderer, const CameraTargetScene& scene, std::vector<std::uint8_t>& rgba8, std::string& error) {
    const std::uint64_t tex = renderer.create_texture("readback", 64, 64);
    if (tex == 0 || !renderer.read_pixels(scene.render_texture, 0, 0, 64, 64, tex)) { error = "readback into a runtime texture failed"; return false; }
    assets::Image decoded;
    if (!assets::decode_image(renderer.runtime_texture(tex)->encode_png(), decoded, error)) return false;
    rgba8 = std::move(decoded.pixels);
    return true;
}

bool write_runtime_references(Renderer& renderer, rhi::Backend backend, std::vector<std::string>& written, std::string& error) {
    const RenderSettings settings = test_scene_settings();
    std::vector<std::uint8_t> pixels;
    auto write = [&](std::string_view name) {
        const std::string path = runtime_reference_path(name, backend);
        (void)platform::create_directories(std::string(platform::parent_path(path)));
        if (!platform::write_file(path, pixels)) { error = "cannot write " + path; return false; }
        written.push_back(path);
        return true;
    };
    {
        ecs::World world;
        CameraTargetScene cs;
        if (!build_camera_target_scene(renderer, world, cs, error) || !renderer.render_to_image(world, settings, pixels, error) || !write("render-texture")) return false;
        if (!camera_target_readback(renderer, cs, pixels, error) || !write("readback")) return false;
    }
    {
        ecs::World world;
        DynamicMeshScene ds;
        if (!build_dynamic_mesh_scene(renderer, world, ds, error) || !renderer.render_to_image(world, settings, pixels, error) || !write("dynamic-mesh")) return false;
        if (!shape_dynamic_mesh_scene(renderer, ds, 1.2f) || !renderer.render_to_image(world, settings, pixels, error) || !write("dynamic-mesh-updated")) return false;
    }
    {
        ecs::World world;
        MaterialOverrideScene ms;
        if (!build_material_override_scene(renderer, world, ms, error) || !renderer.render_to_image(world, settings, pixels, error) || !write("material-override")) return false;
    }
    return true;
}

}  // namespace jage::renderer
