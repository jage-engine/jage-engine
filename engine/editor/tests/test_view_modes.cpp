#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/player/player.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/project.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/menu.hpp"

namespace a = jage::assets;
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace sc = jage::scene;

namespace {
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) {
    j::Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

j::Value parse_json(const std::string& text) {
    j::Value v;
    j::ParseError err;
    JAGE_CHECK(j::parse(text, v, err));
    return v;
}

std::string sub_id(const a::Database& db, const std::string& name) {
    for (const a::AssetRecord& r : db.records())
        for (const a::SubAsset& s : r.subassets)
            if (s.name == name) return s.id.str();
    return {};
}

a::MeshData make_box(const std::string& name, float uv_tile = 1.0f) {
    a::MeshPrimitive q;
    q.name = name;
    const float normals[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    for (const auto& f : normals) {
        const a::Vec3 nn{f[0], f[1], f[2]};
        const a::Vec3 u = std::fabs(f[1]) > 0.5f ? a::Vec3{1, 0, 0} : a::Vec3{0, 1, 0};
        const a::Vec3 v{nn.y * u.z - nn.z * u.y, nn.z * u.x - nn.x * u.z, nn.x * u.y - nn.y * u.x};
        const auto base = static_cast<std::uint32_t>(q.positions.size());
        for (const float s : {-1.0f, 1.0f}) {
            for (const float t : {-1.0f, 1.0f}) {
                q.positions.push_back({0.5f * (nn.x + s * u.x + t * v.x), 0.5f * (nn.y + s * u.y + t * v.y), 0.5f * (nn.z + s * u.z + t * v.z)});
                q.normals.push_back(nn);
                q.uv0.push_back({(s + 1.0f) * 0.5f * uv_tile, (t + 1.0f) * 0.5f * uv_tile});
            }
        }
        q.indices.insert(q.indices.end(), {base, base + 3, base + 1, base, base + 2, base + 3});
    }
    q.material = 0;
    q.bounds_min = {-0.5f, -0.5f, -0.5f};
    q.bounds_max = {0.5f, 0.5f, 0.5f};
    a::generate_tangents(q);
    return a::MeshData{name, {q}};
}

a::MeshData make_sphere(const std::string& name, int stacks = 18, int slices = 28) {
    a::MeshPrimitive q;
    q.name = name;
    constexpr float kPi = 3.14159265358979f;
    for (int st = 0; st <= stacks; ++st) {
        const float phi = kPi * static_cast<float>(st) / static_cast<float>(stacks);
        const float sp = std::sin(phi), cp = std::cos(phi);
        for (int sl = 0; sl <= slices; ++sl) {
            const float theta = 2.0f * kPi * static_cast<float>(sl) / static_cast<float>(slices);
            const float x = sp * std::cos(theta), y = cp, z = sp * std::sin(theta);
            q.positions.push_back({x * 0.5f, y * 0.5f, z * 0.5f});
            q.normals.push_back({x, y, z});
            q.uv0.push_back({static_cast<float>(sl) / static_cast<float>(slices), static_cast<float>(st) / static_cast<float>(stacks)});
        }
    }
    const auto stride = static_cast<std::uint32_t>(slices + 1);
    for (int st = 0; st < stacks; ++st) {
        for (int sl = 0; sl < slices; ++sl) {
            const std::uint32_t a0 = static_cast<std::uint32_t>(st) * stride + static_cast<std::uint32_t>(sl);
            const std::uint32_t b0 = a0 + stride;
            q.indices.insert(q.indices.end(), {a0, a0 + 1, b0, b0, a0 + 1, b0 + 1});
        }
    }
    q.material = 0;
    q.bounds_min = {-0.5f, -0.5f, -0.5f};
    q.bounds_max = {0.5f, 0.5f, 0.5f};
    a::generate_tangents(q);
    return a::MeshData{name, {q}};
}

a::MeshData make_triangle(const std::string& name) {
    a::MeshPrimitive q;
    q.name = name;
    q.positions = {{-1.2f, -0.9f, 0.0f}, {1.2f, -0.9f, 0.0f}, {0.0f, 1.1f, 0.0f}};
    q.normals = {{0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 1.0f}};
    q.uv0 = {{0.0f, 0.0f}, {1.0f, 0.0f}, {0.5f, 1.0f}};
    q.indices = {0, 1, 2};
    q.material = 0;
    q.bounds_min = {-1.2f, -0.9f, -0.05f};
    q.bounds_max = {1.2f, 1.1f, 0.05f};
    a::generate_tangents(q);
    return a::MeshData{name, {q}};
}

std::vector<std::uint8_t> make_checker_png(std::uint32_t size, std::uint32_t cells, std::array<std::uint8_t, 3> a_col, std::array<std::uint8_t, 3> b_col) {
    a::Image img;
    img.width = size;
    img.height = size;
    img.pixels.resize(static_cast<std::size_t>(size) * size * 4);
    const std::uint32_t step = std::max<std::uint32_t>(1, size / cells);
    for (std::uint32_t y = 0; y < size; ++y) {
        for (std::uint32_t x = 0; x < size; ++x) {
            const bool odd = (((x / step) + (y / step)) & 1u) != 0u;
            const auto& c = odd ? a_col : b_col;
            const std::size_t at = (static_cast<std::size_t>(y) * size + x) * 4;
            img.pixels[at] = c[0];
            img.pixels[at + 1] = c[1];
            img.pixels[at + 2] = c[2];
            img.pixels[at + 3] = 255;
        }
    }
    return a::encode_png(img);
}

a::MaterialData make_material(const std::string& name, a::Vec4 color, float metallic, float roughness, std::string base_tex = {}, std::string ao_tex = {}) {
    a::MaterialData m;
    m.name = name;
    m.base_color = color;
    m.metallic = metallic;
    m.roughness = roughness;
    m.double_sided = true;
    if (!base_tex.empty()) m.base_color_texture.image = std::move(base_tex);
    if (!ao_tex.empty()) {
        m.occlusion_texture.image = std::move(ao_tex);
        m.occlusion_strength = 1.0f;
    }
    return m;
}

j::Value xform(float x, float y, float z, float sx, float sy, float sz) {
    char buf[256];
    std::snprintf(buf, sizeof buf, R"({"position": [%g, %g, %g], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [%g, %g, %g]})",
                  static_cast<double>(x), static_cast<double>(y), static_cast<double>(z),
                  static_cast<double>(sx), static_cast<double>(sy), static_cast<double>(sz));
    return parse_json(buf);
}

struct RichScene {
    std::optional<jage::test::TempDir> dir_owner;
    std::string dir;
    sc::LocalId matte_cube, metal_sphere, stack_front, lod_near, lod_mid, lod_far;
};

void clipmap_off(const std::string& dir) {
    std::string error;
    sc::Project project;
    JAGE_CHECK(project.open(dir, error));
    j::Value& settings = project.settings();
    if (settings.type() != j::Type::Object) settings = j::Value(j::Object{});
    j::Object renderer;
    renderer.emplace_back("scene_clipmap", j::Value("off"));
    renderer.emplace_back("contact_shadows_temporal", j::Value(false));
    renderer.emplace_back("aa_method", j::Value("none"));
    settings.as_object().emplace_back("renderer", j::Value(std::move(renderer)));
    JAGE_CHECK(project.save(error));
}

RichScene build_rich_scene(const std::string& tag) {
    RichScene f;
    f.dir_owner.emplace(tag, false);
    f.dir = f.dir_owner->child("project");
    std::string error;
    JAGE_CHECK(sc::Project::create(f.dir, "ViewModes", error));
    clipmap_off(f.dir);
    JAGE_CHECK(p::create_directories(p::join(f.dir, "assets/models")));
    // Write high-contrast checker texture and AO ramp texture beside the GLB so mip and AO modes show clear structure.
    JAGE_CHECK(p::write_file(p::join(f.dir, "assets/models/floor_checker.png"), make_checker_png(512, 16, {196, 202, 210}, {92, 98, 108})));
    JAGE_CHECK(p::write_file(p::join(f.dir, "assets/models/cube_checker.png"), make_checker_png(256, 8, {225, 92, 66}, {168, 52, 38})));
    JAGE_CHECK(p::write_file(p::join(f.dir, "assets/models/ao_checker.png"), make_checker_png(128, 4, {235, 235, 235}, {65, 65, 65})));

    a::Model model;
    model.meshes = {make_box("Box", 1.0f), make_box("Floor", 12.0f), make_sphere("Sphere")};
    model.materials = {
        make_material("FloorMat", {1.0f, 1.0f, 1.0f, 1.0f}, 0.0f, 0.72f, "floor_checker.png"),
        make_material("MatteMat", {1.0f, 1.0f, 1.0f, 1.0f}, 0.0f, 0.92f, "cube_checker.png", "ao_checker.png"),
        make_material("MetalMat", {0.92f, 0.72f, 0.28f, 1.0f}, 1.0f, 0.14f),
        make_material("StackMat", {0.22f, 0.56f, 0.90f, 1.0f}, 0.15f, 0.45f),
        make_material("PillarMat", {0.72f, 0.76f, 0.80f, 1.0f}, 0.2f, 0.55f),
    };
    JAGE_CHECK(p::write_file(p::join(f.dir, "assets/models/showcase.glb"), a::save_glb(model)));

    a::Database db(f.dir);
    JAGE_CHECK(db.open());
    db.scan();
    const std::string box_mesh = sub_id(db, "mesh:Box");
    const std::string floor_mesh = sub_id(db, "mesh:Floor");
    const std::string sphere_mesh = sub_id(db, "mesh:Sphere");
    const std::string floor_mat = sub_id(db, "material:FloorMat");
    const std::string matte_mat = sub_id(db, "material:MatteMat");
    const std::string metal_mat = sub_id(db, "material:MetalMat");
    const std::string stack_mat = sub_id(db, "material:StackMat");
    const std::string pillar_mat = sub_id(db, "material:PillarMat");
    JAGE_CHECK(db.save() && !box_mesh.empty() && !floor_mesh.empty() && !sphere_mesh.empty() &&
               !floor_mat.empty() && !matte_mat.empty() && !metal_mat.empty() && !stack_mat.empty() && !pillar_mat.empty());

    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(p::join(f.dir, "scenes/main"), issues));

    auto add_mesh = [&](const char* name, sc::LocalId parent, const std::string& mesh, const std::string& mat,
                        float x, float y, float z, float sx, float sy, float sz) {
        sc::Entity& e = doc.create(name, parent);
        e.components["Transform"] = xform(x, y, z, sx, sy, sz);
        e.components["MeshRenderer"] = parse_json("{\"mesh\": \"" + mesh + "\", \"material\": \"" + mat + "\"}");
        return e.id;
    };

    // Textured ground plane extending into the distance so Mip Level displays clear distance bands.
    (void)add_mesh("Ground", {}, floor_mesh, floor_mat, 0.0f, -0.05f, -6.0f, 28.0f, 0.1f, 28.0f);
    // Matte textured cube on the left (high roughness, 0 metallic, textured albedo and AO).
    f.matte_cube = add_mesh("MatteCube", {}, box_mesh, matte_mat, -2.0f, 0.65f, 0.0f, 1.3f, 1.3f, 1.3f);
    // Smooth gold metallic sphere in the centre (low roughness, 1 metallic).
    f.metal_sphere = add_mesh("MetalSphere", {}, sphere_mesh, metal_mat, 0.0f, 0.85f, 0.2f, 1.5f, 1.5f, 1.5f);
    // Four overlapping boxes stacked along the camera ray on the right for Overdraw heat contrast.
    for (int k = 0; k < 4; ++k) {
        const sc::LocalId id = add_mesh(("StackBox" + std::to_string(k)).c_str(), {}, box_mesh, stack_mat,
                                        2.1f, 0.65f, 0.4f - 0.55f * static_cast<float>(k), 1.15f, 1.15f, 0.35f);
        if (k == 0) f.stack_front = id;
    }

    // Three LODGroup pillars positioned at distances that pick LOD 0, LOD 1 and LOD 2 respectively.
    auto add_lod_pillar = [&](const char* name, float x, float z) {
        sc::Entity& grp = doc.create(name, {});
        grp.components["Transform"] = xform(x, 1.0f, z, 1.0f, 1.0f, 1.0f);
        grp.components["LodGroup"] = parse_json(R"({"size": 2.4, "levels": [{"screen_height": 0.28}, {"screen_height": 0.14}, {"screen_height": 0.02}]})");
        for (int lv = 0; lv < 3; ++lv) {
            const sc::LocalId child = add_mesh((std::string(name) + "_L" + std::to_string(lv)).c_str(), grp.id, box_mesh, pillar_mat,
                                               0.0f, 0.0f, 0.0f, 0.75f, 2.0f, 0.75f);
            sc::Entity* ce = doc.find(child);
            JAGE_CHECK(ce != nullptr);
            if (ce != nullptr) {
                char buf[128];
                std::snprintf(buf, sizeof buf, R"({"group": "%s", "level": %d})", grp.id.str().c_str(), lv);
                ce->components["LodMember"] = parse_json(buf);
            }
        }
        return grp.id;
    };
    f.lod_near = add_lod_pillar("PillarNear", -3.4f, 1.6f);
    f.lod_mid = add_lod_pillar("PillarMid", -1.4f, -4.8f);
    f.lod_far = add_lod_pillar("PillarFar", 1.8f, -11.0f);

    sc::Entity& sun = doc.create("Sun", {});
    sun.components["Light"] = parse_json(R"({"kind": "Directional", "color": [1.0, 0.96, 0.90, 1.0], "intensity": 2.4})");
    sun.components["Transform"] = parse_json(R"({"position": [-4.0, 6.0, 4.0], "rotation": [-0.32, 0.36, 0.13, 0.86], "scale": [1.0, 1.0, 1.0]})");

    sc::Entity& fill = doc.create("RimLight", {});
    fill.components["Light"] = parse_json(R"({"kind": "Point", "color": [0.45, 0.72, 1.0, 1.0], "intensity": 12.0, "range": 14.0})");
    fill.components["Transform"] = xform(3.5f, 2.5f, 2.5f, 1.0f, 1.0f, 1.0f);

    sc::Entity& cam = doc.create("MainCamera", {});
    cam.components["Camera"] = parse_json(R"({"fov": 52.0, "main": true, "post_processing": true})");
    cam.components["Transform"] = parse_json(R"({"position": [0.0, 2.3, 6.8], "rotation": [-0.12, 0.0, 0.0, 0.992], "scale": [1.0, 1.0, 1.0]})");

    JAGE_CHECK(doc.save(p::join(f.dir, "scenes/main"), issues));
    return f;
}

void frame_rich_scene(ed::Session& s) {
    JAGE_CHECK(s.run("view.camera", obj({
        {"x", j::Value(0.0)}, {"y", j::Value(2.35)}, {"z", j::Value(6.8)},
        {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.22)}, {"fov", j::Value(52.0)}, {"focus", j::Value(6.8)},
    })).ok);
}

std::array<double, 3> sample_rgb(const std::vector<std::uint8_t>& rgba, std::uint32_t w, std::uint32_t h, int cx, int cy, int radius = 1) {
    double r = 0, g = 0, b = 0;
    int count = 0;
    for (int dy = -radius; dy <= radius; ++dy) {
        for (int dx = -radius; dx <= radius; ++dx) {
            const int x = std::clamp(cx + dx, 0, static_cast<int>(w) - 1);
            const int y = std::clamp(cy + dy, 0, static_cast<int>(h) - 1);
            const std::size_t at = (static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x)) * 4;
            r += rgba[at];
            g += rgba[at + 1];
            b += rgba[at + 2];
            ++count;
        }
    }
    return {r / count, g / count, b / count};
}

double max_lum_in_box(const std::vector<std::uint8_t>& rgba, std::uint32_t w, std::uint32_t h, int cx, int cy, int radius) {
    double best = 0;
    for (int dy = -radius; dy <= radius; ++dy) {
        for (int dx = -radius; dx <= radius; ++dx) {
            const int x = std::clamp(cx + dx, 0, static_cast<int>(w) - 1);
            const int y = std::clamp(cy + dy, 0, static_cast<int>(h) - 1);
            const std::size_t at = (static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x)) * 4;
            const double lum = 0.299 * rgba[at] + 0.587 * rgba[at + 1] + 0.114 * rgba[at + 2];
            best = std::max(best, lum);
        }
    }
    return best;
}

bool project_px(const ed::Session& s, std::uint32_t w, std::uint32_t h, float wx, float wy, float wz, int& out_x, int& out_y) {
    const float pt[3] = {wx, wy, wz};
    float sx = 0, sy = 0, d = 0;
    if (!ed::world_to_view(s.camera, static_cast<float>(w), static_cast<float>(h), pt, sx, sy, d)) return false;
    out_x = jage::core::saturate_cast<int>(std::round(sx));
    out_y = jage::core::saturate_cast<int>(std::round(sy));
    return out_x >= 0 && out_x < static_cast<int>(w) && out_y >= 0 && out_y < static_cast<int>(h);
}

void write_png(const std::string& path, std::uint32_t w, std::uint32_t h, const std::vector<std::uint8_t>& rgba) {
    a::Image img;
    img.width = w;
    img.height = h;
    img.pixels = rgba;
    const std::vector<std::uint8_t> png = a::encode_png(img);
    JAGE_CHECK(!png.empty() && p::write_file(path, png));
}
}  // namespace

JAGE_TEST(view_modes, every_mode_renders_cleanly_with_expected_signatures) {
    if (!jage::test::require_native_backend("scene view draw modes")) return;
    RichScene f = build_rich_scene("viewmodes-all");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
    frame_rich_scene(s);

    ed::SceneView& view = ed::scene_view(s);
    constexpr std::uint32_t kW = 320, kH = 180;
    view.set_size(kW, kH);

    const std::uint64_t errors_before = jage::core::errors_emitted();

    JAGE_CHECK(ed::scene_draw_modes().size() == 16);
    std::map<std::string, std::vector<std::uint8_t>> frames;
    for (const ed::DrawModeInfo& m : ed::scene_draw_modes()) {
        const ed::CommandResult res = s.run("view.draw_mode", obj({{"mode", j::Value(std::string(m.id))}}));
        JAGE_CHECK(res.ok && s.draw_mode == m.id);
        std::vector<std::uint8_t> rgba;
        JAGE_CHECK(view.render_now(error) && view.read_display(rgba, error));
        if (!error.empty()) std::printf("    mode %s error: %s\n", std::string(m.id).c_str(), error.c_str());
        JAGE_CHECK(rgba.size() == static_cast<std::size_t>(kW) * kH * 4);
        frames[std::string(m.id)] = std::move(rgba);
    }
    JAGE_CHECK(jage::core::errors_emitted() == errors_before);

    int cx_cube = 0, cy_cube = 0, cx_sphere = 0, cy_sphere = 0, cx_stack = 0, cy_stack = 0;
    int cx_lod0 = 0, cy_lod0 = 0, cx_lod1 = 0, cy_lod1 = 0, cx_lod2 = 0, cy_lod2 = 0;
    int cx_floor_near = 0, cy_floor_near = 0, cx_floor_far = 0, cy_floor_far = 0;
    JAGE_CHECK(project_px(s, kW, kH, -2.0f, 0.65f, 0.65f, cx_cube, cy_cube));
    JAGE_CHECK(project_px(s, kW, kH, 0.0f, 0.85f, 0.95f, cx_sphere, cy_sphere));
    JAGE_CHECK(project_px(s, kW, kH, 2.1f, 0.65f, 0.58f, cx_stack, cy_stack));
    JAGE_CHECK(project_px(s, kW, kH, -3.4f, 1.0f, 1.98f, cx_lod0, cy_lod0));
    JAGE_CHECK(project_px(s, kW, kH, -1.4f, 1.0f, -4.4f, cx_lod1, cy_lod1));
    JAGE_CHECK(project_px(s, kW, kH, 1.8f, 1.0f, -10.6f, cx_lod2, cy_lod2));
    JAGE_CHECK(project_px(s, kW, kH, 0.0f, 0.0f, 3.6f, cx_floor_near, cy_floor_near));
    JAGE_CHECK(project_px(s, kW, kH, -4.2f, 0.0f, -9.5f, cx_floor_far, cy_floor_far));

    // Roughness: matte cube (0.92) brighter than polished metallic sphere (0.14).
    const auto r_cube = sample_rgb(frames["roughness"], kW, kH, cx_cube, cy_cube);
    const auto r_sphere = sample_rgb(frames["roughness"], kW, kH, cx_sphere, cy_sphere);
    JAGE_CHECK(r_cube[0] > r_sphere[0] + 80.0);

    // Metallic: metallic sphere (1.0) brighter than dielectric matte cube (0.0).
    const auto m_cube = sample_rgb(frames["metallic"], kW, kH, cx_cube, cy_cube);
    const auto m_sphere = sample_rgb(frames["metallic"], kW, kH, cx_sphere, cy_sphere);
    JAGE_CHECK(m_sphere[0] > m_cube[0] + 150.0);

    // Normals: front face of matte cube (+Z) has strong blue channel.
    const auto n_front = sample_rgb(frames["normals"], kW, kH, cx_cube, cy_cube);
    JAGE_CHECK(n_front[2] > 210.0);

    // Lighting: neutral lit grey loses red albedo chroma on matte cube compared to Unlit.
    const auto u_cube = sample_rgb(frames["unlit"], kW, kH, cx_cube, cy_cube, 2);
    const auto l_cube = sample_rgb(frames["lighting"], kW, kH, cx_cube, cy_cube, 2);
    JAGE_CHECK((u_cube[0] - u_cube[2]) > 60.0);
    JAGE_CHECK(std::fabs(l_cube[0] - l_cube[2]) < 35.0);

    // Overdraw: 4 stacked boxes much brighter than 1 single cube, and sky background stays black.
    const auto od_stack = sample_rgb(frames["overdraw"], kW, kH, cx_stack, cy_stack);
    const auto od_single = sample_rgb(frames["overdraw"], kW, kH, cx_cube, cy_cube);
    const auto od_sky = sample_rgb(frames["overdraw"], kW, kH, 10, 10, 0);
    JAGE_CHECK(od_stack[0] > od_single[0] + 40.0 && od_sky[0] < 4.0 && od_sky[1] < 4.0 && od_sky[2] < 4.0);

    // LOD Level: near pillar LOD 0 (green dominant), mid pillar LOD 1 (yellow: R & G > B), far pillar LOD 2 (orange: R > G > B).
    const auto c_lod0 = sample_rgb(frames["lod"], kW, kH, cx_lod0, cy_lod0, 0);
    const auto c_lod1 = sample_rgb(frames["lod"], kW, kH, cx_lod1, cy_lod1, 0);
    const auto c_lod2 = sample_rgb(frames["lod"], kW, kH, cx_lod2, cy_lod2, 0);
    JAGE_CHECK(c_lod0[1] > c_lod0[0] + 40.0 && c_lod0[1] > c_lod0[2] + 40.0);
    JAGE_CHECK(c_lod1[0] > c_lod1[2] + 60.0 && c_lod1[1] > c_lod1[2] + 60.0);
    JAGE_CHECK(c_lod2[0] > c_lod2[1] + 30.0 && c_lod2[1] > c_lod2[2] + 20.0);

    // Mip Level: near textured floor has higher blue (low mip) than far textured floor (higher mip).
    const auto mip_near = sample_rgb(frames["mip"], kW, kH, cx_floor_near, cy_floor_near, 1);
    const auto mip_far = sample_rgb(frames["mip"], kW, kH, cx_floor_far, cy_floor_far, 1);
    JAGE_CHECK(mip_near[2] > mip_far[2] + 20.0 || mip_far[0] > mip_near[0] + 20.0 || mip_near[1] > mip_far[1] + 20.0);

    // Motion: translating the camera produces non-neutral motion vectors across the scene.
    JAGE_CHECK(s.run("view.draw_mode", obj({{"mode", j::Value("motion")}})).ok);
    JAGE_CHECK(view.render_now(error));
    JAGE_CHECK(s.run("view.camera", obj({
        {"x", j::Value(0.45)}, {"y", j::Value(2.35)}, {"z", j::Value(6.8)},
        {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.22)}, {"fov", j::Value(52.0)}, {"focus", j::Value(6.8)},
    })).ok);
    std::vector<std::uint8_t> mot_move;
    // the moving frame itself: the standing frame after it has no motion
    JAGE_CHECK(view.render_now(error) && view.read_display(mot_move, error, false));
    const auto mot_cube = sample_rgb(mot_move, kW, kH, cx_cube, cy_cube, 2);
    JAGE_CHECK(std::fabs(mot_cube[0] - 188.0) > 20.0);

    // Shaded Wireframe differs from pure Shaded while keeping interior shading.
    std::size_t diff_pixels = 0;
    const auto& sh = frames["shaded"];
    const auto& sw = frames["shaded-wireframe"];
    for (std::size_t i = 0; i < sh.size(); i += 4)
        if (std::abs(int(sh[i]) - int(sw[i])) + std::abs(int(sh[i + 1]) - int(sw[i + 1])) + std::abs(int(sh[i + 2]) - int(sw[i + 2])) > 18) ++diff_pixels;
    JAGE_CHECK(diff_pixels > 400);

    // Texel Density: textured floor (~219 px/m) shows green while untextured metallic sphere shows neutral dark slate.
    const auto td_floor = sample_rgb(frames["texel-density"], kW, kH, cx_floor_near, cy_floor_near, 2);
    const auto td_sphere = sample_rgb(frames["texel-density"], kW, kH, cx_sphere, cy_sphere, 2);
    JAGE_CHECK(td_floor[1] > td_floor[0] + 40.0 && td_floor[1] > td_floor[2] + 30.0);
    JAGE_CHECK(std::fabs(td_sphere[0] - td_sphere[2]) < 25.0 && std::fabs(td_sphere[0] - td_sphere[1]) < 20.0 && td_sphere[1] < 135.0);

    // Shadow Cascades: near floor lies in cascade 0 (red dominant).
    const auto sc_near = sample_rgb(frames["shadow-cascades"], kW, kH, cx_floor_near, cy_floor_near, 2);
    JAGE_CHECK(sc_near[0] > sc_near[1] + 50.0 && sc_near[0] > sc_near[2] + 50.0);

    s.shutdown();
}

// Texel Density distinguishes low/target/high world-space density and stays camera-distance invariant; Shadow Cascades splits cascades by distance.
JAGE_TEST(view_modes, texel_density_is_distance_invariant_and_shadow_cascades_split_by_distance) {
    if (!jage::test::require_native_backend("texel density and shadow cascades")) return;
    jage::test::TempDir root("viewmodes-td-sc", false);
    const std::string dir = root.child("project");
    std::string error;
    JAGE_CHECK(sc::Project::create(dir, "TexelCascades", error));
    clipmap_off(dir);
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/models")));
    JAGE_CHECK(p::write_file(p::join(dir, "assets/models/low64.png"), make_checker_png(64, 4, {220, 220, 220}, {120, 120, 120})));
    JAGE_CHECK(p::write_file(p::join(dir, "assets/models/mid256.png"), make_checker_png(256, 8, {220, 220, 220}, {120, 120, 120})));
    JAGE_CHECK(p::write_file(p::join(dir, "assets/models/high1024.png"), make_checker_png(1024, 16, {220, 220, 220}, {120, 120, 120})));

    a::Model model;
    model.meshes = {make_box("Box", 1.0f)};
    model.materials = {
        make_material("LowMat", {1, 1, 1, 1}, 0.0f, 0.8f, "low64.png"),
        make_material("MidMat", {1, 1, 1, 1}, 0.0f, 0.8f, "mid256.png"),
        make_material("HighMat", {1, 1, 1, 1}, 0.0f, 0.8f, "high1024.png"),
        make_material("PlainMat", {0.7f, 0.7f, 0.7f, 1.0f}, 0.0f, 0.8f),
    };
    JAGE_CHECK(p::write_file(p::join(dir, "assets/models/td.glb"), a::save_glb(model)));
    a::Database db(dir);
    JAGE_CHECK(db.open());
    db.scan();
    const std::string box = sub_id(db, "mesh:Box");
    const std::string low_m = sub_id(db, "material:LowMat"), mid_m = sub_id(db, "material:MidMat");
    const std::string high_m = sub_id(db, "material:HighMat"), plain_m = sub_id(db, "material:PlainMat");
    JAGE_CHECK(db.save() && !box.empty() && !low_m.empty() && !mid_m.empty() && !high_m.empty() && !plain_m.empty());

    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(p::join(dir, "scenes/main"), issues));
    auto place = [&](const char* name, const std::string& mat, float x, float y, float z, float sx, float sy, float sz) {
        sc::Entity& e = doc.create(name, {});
        e.components["Transform"] = xform(x, y, z, sx, sy, sz);
        e.components["MeshRenderer"] = parse_json("{\"mesh\": \"" + box + "\", \"material\": \"" + mat + "\"}");
    };
    // 64 px over 2 m = 32 px/m (red), 256 px over 1 m = 256 px/m (green), 1024 px over 1 m = 1024 px/m (blue), plus untextured.
    place("LowDensity", low_m, -2.5f, 1.0f, 0.0f, 2.0f, 2.0f, 0.4f);
    place("TargetDensity", mid_m, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.4f);
    place("HighDensity", high_m, 2.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.4f);
    place("Untextured", plain_m, 3.6f, 1.0f, 0.0f, 1.0f, 1.0f, 0.4f);
    // Long ground strip (120 m deep) spanning directional shadow cascades 0, 1 and 2.
    place("CascadeFloor", plain_m, 0.0f, -0.05f, -50.0f, 50.0f, 0.1f, 120.0f);
    sc::Entity& sun = doc.create("Sun", {});
    sun.components["Light"] = parse_json(R"({"kind": "Directional", "color": [1.0, 1.0, 1.0, 1.0], "intensity": 2.5, "shadows": true})");
    sun.components["Transform"] = parse_json(R"({"position": [0.0, 20.0, 10.0], "rotation": [-0.35, 0.25, 0.10, 0.90], "scale": [1.0, 1.0, 1.0]})");
    JAGE_CHECK(doc.save(p::join(dir, "scenes/main"), issues));

    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(dir, error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
    ed::SceneView& view = ed::scene_view(s);
    constexpr std::uint32_t kW = 320, kH = 180;
    view.set_size(kW, kH);

    // Near camera: measure Texel Density and Mip Level on all four boards.
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.3)}, {"y", j::Value(1.1)}, {"z", j::Value(5.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.04)}, {"fov", j::Value(54.0)}, {"focus", j::Value(5.0)}})).ok);
    int x_lo = 0, y_lo = 0, x_mid = 0, y_mid = 0, x_hi = 0, y_hi = 0, x_un = 0, y_un = 0;
    JAGE_CHECK(project_px(s, kW, kH, -2.5f, 1.0f, 0.2f, x_lo, y_lo) && project_px(s, kW, kH, 0.0f, 1.0f, 0.2f, x_mid, y_mid) &&
               project_px(s, kW, kH, 2.0f, 1.0f, 0.2f, x_hi, y_hi) && project_px(s, kW, kH, 3.6f, 1.0f, 0.2f, x_un, y_un));

    JAGE_CHECK(s.run("view.draw_mode", obj({{"mode", j::Value("texel-density")}})).ok);
    std::vector<std::uint8_t> td_near_img, td_far_img, mip_near_img, mip_far_img;
    JAGE_CHECK(view.render_now(error) && view.read_display(td_near_img, error));
    const auto td_lo_n = sample_rgb(td_near_img, kW, kH, x_lo, y_lo, 2);
    const auto td_mid_n = sample_rgb(td_near_img, kW, kH, x_mid, y_mid, 2);
    const auto td_hi_n = sample_rgb(td_near_img, kW, kH, x_hi, y_hi, 2);
    const auto td_un_n = sample_rgb(td_near_img, kW, kH, x_un, y_un, 2);
    JAGE_CHECK(td_lo_n[0] > td_lo_n[1] + 60.0 && td_lo_n[0] > td_lo_n[2] + 60.0);
    JAGE_CHECK(td_mid_n[1] > td_mid_n[0] + 50.0 && td_mid_n[1] > td_mid_n[2] + 30.0);
    JAGE_CHECK(td_hi_n[2] > td_hi_n[0] + 60.0);
    JAGE_CHECK(std::fabs(td_un_n[0] - td_un_n[2]) < 25.0 && std::fabs(td_un_n[0] - td_un_n[1]) < 20.0 && td_un_n[1] < 135.0);

    JAGE_CHECK(s.run("view.draw_mode", obj({{"mode", j::Value("mip")}})).ok);
    JAGE_CHECK(view.render_now(error) && view.read_display(mip_near_img, error));
    const auto mip_mid_n = sample_rgb(mip_near_img, kW, kH, x_mid, y_mid, 2);

    // Pull camera 2x farther back: Texel Density keeps the same world-space colour while Mip Level shifts.
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.3)}, {"y", j::Value(1.1)}, {"z", j::Value(10.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.04)}, {"fov", j::Value(54.0)}, {"focus", j::Value(10.0)}})).ok);
    int fx_lo = 0, fy_lo = 0, fx_mid = 0, fy_mid = 0, fx_hi = 0, fy_hi = 0;
    JAGE_CHECK(project_px(s, kW, kH, -2.5f, 1.0f, 0.2f, fx_lo, fy_lo) && project_px(s, kW, kH, 0.0f, 1.0f, 0.2f, fx_mid, fy_mid) &&
               project_px(s, kW, kH, 2.0f, 1.0f, 0.2f, fx_hi, fy_hi));
    JAGE_CHECK(s.run("view.draw_mode", obj({{"mode", j::Value("texel-density")}})).ok);
    JAGE_CHECK(view.render_now(error) && view.read_display(td_far_img, error));
    const auto td_lo_f = sample_rgb(td_far_img, kW, kH, fx_lo, fy_lo, 1);
    const auto td_mid_f = sample_rgb(td_far_img, kW, kH, fx_mid, fy_mid, 1);
    const auto td_hi_f = sample_rgb(td_far_img, kW, kH, fx_hi, fy_hi, 1);
    JAGE_CHECK(td_lo_f[0] > td_lo_f[1] + 60.0 && td_mid_f[1] > td_mid_f[0] + 50.0 && td_hi_f[2] > td_hi_f[0] + 60.0);
    JAGE_CHECK(std::fabs(td_hi_f[2] - td_hi_n[2]) < 35.0 && std::fabs(td_mid_f[1] - td_mid_n[1]) < 35.0);

    JAGE_CHECK(s.run("view.draw_mode", obj({{"mode", j::Value("mip")}})).ok);
    JAGE_CHECK(view.render_now(error) && view.read_display(mip_far_img, error));
    const auto mip_mid_f = sample_rgb(mip_far_img, kW, kH, fx_mid, fy_mid, 1);
    const double mip_shift = std::fabs(mip_mid_f[0] - mip_mid_n[0]) + std::fabs(mip_mid_f[1] - mip_mid_n[1]) + std::fabs(mip_mid_f[2] - mip_mid_n[2]);
    JAGE_CHECK(mip_shift > 35.0);

    // Shadow Cascades along the 120 m ground strip: cascades 0 (red), 1 (green), 2 (blue) and 3 (yellow) appear in order from near (bottom) to far (top).
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(3.2)}, {"z", j::Value(10.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.26)}, {"fov", j::Value(60.0)}, {"focus", j::Value(10.0)}})).ok);
    JAGE_CHECK(s.run("view.draw_mode", obj({{"mode", j::Value("shadow-cascades")}})).ok);
    std::vector<std::uint8_t> sc_img;
    JAGE_CHECK(view.render_now(error) && view.read_display(sc_img, error));
    std::array<std::size_t, 4> cnt{0, 0, 0, 0};
    std::array<double, 4> sum_y{0, 0, 0, 0};
    // only the strip's pixels: a clear sky is as blue as cascade 2
    const auto on_strip = [&](std::uint32_t x, std::uint32_t y) {
        float from[3], along[3];
        ed::view_ray(s.camera, static_cast<float>(kW), static_cast<float>(kH), static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f, from, along);
        if (along[1] >= 0) return false;
        const float t = -from[1] / along[1], z = from[2] + along[2] * t;
        return std::fabs(from[0] + along[0] * t) < 25.0f && z > -110.0f && z < 10.0f;
    };
    std::size_t strip = 0, beside = 0;
    for (std::uint32_t y = 0; y < kH; ++y) {
        for (std::uint32_t x = 0; x < kW; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * kW + x) * 4;
            const int r = sc_img[i], g = sc_img[i + 1], b = sc_img[i + 2];
            if (!on_strip(x, y)) { beside += b > r + 50 && b > g + 50 ? 1u : 0u; continue; }
            ++strip;
            if (r > g + 50 && r > b + 50) { ++cnt[0]; sum_y[0] += static_cast<double>(y); }
            else if (g > r + 50 && g > b + 50) { ++cnt[1]; sum_y[1] += static_cast<double>(y); }
            else if (b > r + 50 && b > g + 50) { ++cnt[2]; sum_y[2] += static_cast<double>(y); }
            else if (r > b + 50 && g > b + 50 && std::abs(r - g) < 25) { ++cnt[3]; sum_y[3] += static_cast<double>(y); }
        }
    }
    std::printf("    cascade pixels: c0=%zu c1=%zu c2=%zu c3=%zu of the strip's %zu; as blue as c2 beside it: %zu\n", cnt[0], cnt[1], cnt[2], cnt[3], strip, beside);
    JAGE_CHECK(cnt[0] > 50 && cnt[1] > 50 && cnt[2] > 20 && cnt[3] > 20);
    if (cnt[0] > 0 && cnt[1] > 0 && cnt[2] > 0 && cnt[3] > 0) {
        const double y0 = sum_y[0] / static_cast<double>(cnt[0]);
        const double y1 = sum_y[1] / static_cast<double>(cnt[1]);
        const double y2 = sum_y[2] / static_cast<double>(cnt[2]);
        const double y3 = sum_y[3] / static_cast<double>(cnt[3]);
        JAGE_CHECK(y0 > y1 && y1 > y2 && y2 > y3);
    }
    s.shutdown();
}

// Per-SceneView draw modes stay independent across SceneView instances and leave GameView untouched; Command Palette finds every mode directly.
JAGE_TEST(view_modes, per_scene_view_draw_modes_and_direct_command_palette) {
    if (!jage::test::require_native_backend("per-view draw modes")) return;
    RichScene f = build_rich_scene("viewmodes-perview");
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    JAGE_CHECK(app.init(error) && app.open_project(f.dir, error));
    app.set_size(1280, 720);
    JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
    frame_rich_scene(s);
    JAGE_CHECK(app.frame(0.016f));

    // Two SceneView instances hold independent draw modes while Session::draw_mode and GameView remain Shaded.
    ed::SceneView& view_a = ed::scene_view(s);
    ed::SceneView view_b(s);
    view_b.use_device(app.device());
    constexpr std::uint32_t kW = 240, kH = 140;
    view_a.set_size(kW, kH);
    view_b.set_size(kW, kH);
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("game")}})).ok && app.frame(0.016f));
    ed::GameView& gv = ed::game_view(s);

    std::vector<std::uint8_t> game_base, img_a, img_b, game_after;
    std::uint32_t gw = 0, gh = 0, gw2 = 0, gh2 = 0;
    JAGE_CHECK(gv.render_now(error, &game_base, &gw, &gh) && !game_base.empty());

    JAGE_CHECK(!view_a.set_draw_mode("not-a-mode"));
    JAGE_CHECK(view_a.set_draw_mode("wireframe") && view_b.set_draw_mode("shadow-cascades"));
    JAGE_CHECK(view_a.draw_mode() == "wireframe" && view_b.draw_mode() == "shadow-cascades" && s.draw_mode == "shaded");
    JAGE_CHECK(view_a.render_now(error) && view_a.read_display(img_a, error));
    JAGE_CHECK(view_b.render_now(error) && view_b.read_display(img_b, error));
    JAGE_CHECK(gv.render_now(error, &game_after, &gw2, &gh2) && gw2 == gw && gh2 == gh);

    std::size_t ab_diff = 0;
    for (std::size_t i = 0; i < img_a.size(); i += 4)
        if (std::abs(int(img_a[i]) - int(img_b[i])) + std::abs(int(img_a[i + 1]) - int(img_b[i + 1])) + std::abs(int(img_a[i + 2]) - int(img_b[i + 2])) > 24) ++ab_diff;
    JAGE_CHECK(ab_diff > 4000);
    JAGE_CHECK(game_after == game_base);

    // Clearing the per-view override returns view_a to following Session::draw_mode.
    JAGE_CHECK(view_a.set_draw_mode({}) && view_a.draw_mode() == "shaded");

    // Return to the Scene view tab, then verify direct Command Palette entries activate modes without the picker.
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok && app.frame(0.016f));
    JAGE_CHECK(app.show_palette("Shadow Cascades") && app.frame(0.016f));
    jage::ui::Element* sc_row = app.main_window().doc->root().find("palette-draw-mode-shadow-cascades");
    JAGE_CHECK(sc_row != nullptr && sc_row->on_click != nullptr);
    if (sc_row != nullptr && sc_row->on_click) sc_row->on_click(*sc_row);
    JAGE_CHECK(app.frame(0.016f) && s.draw_mode == "shadow-cascades");
    jage::ui::Element* lbl = app.main_window().doc->root().find("viewport-draw-mode-label");
    JAGE_CHECK(lbl != nullptr && lbl->text() == "Shadow Cascades");

    JAGE_CHECK(app.show_palette("Texel Density") && app.frame(0.016f));
    jage::ui::Element* td_row = app.main_window().doc->root().find("palette-draw-mode-texel-density");
    JAGE_CHECK(td_row != nullptr && td_row->on_click != nullptr);
    if (td_row != nullptr && td_row->on_click) td_row->on_click(*td_row);
    JAGE_CHECK(app.frame(0.016f) && s.draw_mode == "texel-density");
    lbl = app.main_window().doc->root().find("viewport-draw-mode-label");
    JAGE_CHECK(lbl != nullptr && lbl->text() == "Texel Density");

    s.shutdown();
}

JAGE_TEST(view_modes, another_renderers_bind_leaves_the_game_view_frame) {
    if (!jage::test::require_native_backend("renderer isolation")) return;
    RichScene f = build_rich_scene("viewmodes-isolation");
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    JAGE_CHECK(app.init(error) && app.open_project(f.dir, error));
    app.set_size(1280, 720);
    JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
    frame_rich_scene(s);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("game")}})).ok && app.frame(0.016f));
    ed::GameView& gv = ed::game_view(s);

    std::vector<std::uint8_t> base, again, after;
    JAGE_CHECK(gv.render_now(error, &base) && !base.empty());
    // the view's host and renderer exist from its first frame on
    const bool ready = app.device() != nullptr && s.active() != nullptr && s.active()->doc != nullptr && gv.host() != nullptr && gv.host()->renderer() != nullptr;
    JAGE_CHECK(ready);
    if (!ready) { s.shutdown(); return; }
    JAGE_CHECK(gv.render_now(error, &again) && again == base);
    const std::uint64_t binds = gv.stats().binds, records = gv.host()->renderer()->runtime_material_records();

    // a second renderer on the same device binds the scene's unchanged assets and draws nothing
    {
        jage::renderer::Renderer other(*app.device());
        JAGE_CHECK(other.init(error));
        const auto lock = s.asset_lock();
        JAGE_CHECK(jage::renderer::bind_project_assets(other, *s.project(), *s.assets(), *s.active()->doc, error, nullptr, jage::renderer::Renderer::AssetOwner::Caller, {}, jage::renderer::BindReads::LeaveAwaited));
    }
    JAGE_CHECK(gv.render_now(error, &after) && after.size() == base.size());
    JAGE_CHECK(gv.stats().binds == binds);
    // the Game view records none of its materials again: the shared material entries did not move
    JAGE_CHECK(gv.host()->renderer()->runtime_material_records() == records);
    std::size_t moved = 0, first = base.size();
    for (std::size_t i = 0; i < base.size() && i < after.size(); ++i) if (base[i] != after[i]) { ++moved; first = std::min(first, i); }
    if (moved != 0) std::printf("  %zu bytes of the Game view frame moved, first at pixel %zu\n", moved, first / 4);
    JAGE_CHECK(moved == 0);
    s.shutdown();
}

JAGE_TEST(view_modes, wireframe_edges_and_barycentric_fallback_on_known_triangle) {
    if (!jage::test::require_native_backend("wireframe triangle verification")) return;
    jage::test::TempDir root("viewmodes-tri", false);
    const std::string dir = root.child("project");
    std::string error;
    JAGE_CHECK(sc::Project::create(dir, "TriWire", error));
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/models")));
    a::Model model;
    model.meshes = {make_triangle("SingleTri")};
    // A slope makes the wire need both the constant bias and the slope bias towards the viewer.
    auto& face = model.meshes.front().primitives.front();
    face.positions[0].z = face.bounds_min.z = -0.6f;
    face.positions[1].z = face.bounds_max.z = 0.6f;
    model.materials = {make_material("TriMat", {0.8f, 0.2f, 0.2f, 1.0f}, 0.0f, 0.5f)};
    JAGE_CHECK(p::write_file(p::join(dir, "assets/models/tri.glb"), a::save_glb(model)));

    a::Database db(dir);
    JAGE_CHECK(db.open());
    db.scan();
    const std::string mesh_id = sub_id(db, "mesh:SingleTri");
    const std::string mat_id = sub_id(db, "material:TriMat");
    JAGE_CHECK(db.save() && !mesh_id.empty() && !mat_id.empty());

    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(p::join(dir, "scenes/main"), issues));
    sc::Entity& tri = doc.create("Triangle", {});
    tri.components["Transform"] = xform(0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f);
    tri.components["MeshRenderer"] = parse_json("{\"mesh\": \"" + mesh_id + "\", \"material\": \"" + mat_id + "\"}");
    JAGE_CHECK(doc.save(p::join(dir, "scenes/main"), issues));

    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(dir, error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("view.camera", obj({
        {"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"z", j::Value(3.4)},
        {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"fov", j::Value(55.0)}, {"focus", j::Value(3.4)},
    })).ok);
    JAGE_CHECK(s.run("view.draw_mode", obj({{"mode", j::Value("wireframe")}})).ok);

    ed::SceneView& view = ed::scene_view(s);
    constexpr std::uint32_t kW = 320, kH = 180;
    view.set_size(kW, kH);

    // Midpoints of the three triangle edges and the centroid inside the triangle.
    const float edges[3][3] = {{0.0f, -0.9f, 0.0f}, {-0.6f, 0.1f, -0.3f}, {0.6f, 0.1f, 0.3f}};
    int ex[3]{}, ey[3]{}, ix = 0, iy = 0;
    for (int k = 0; k < 3; ++k) JAGE_CHECK(project_px(s, kW, kH, edges[k][0], edges[k][1], edges[k][2], ex[k], ey[k]));
    JAGE_CHECK(project_px(s, kW, kH, 0.0f, -0.2f, 0.0f, ix, iy));

    for (const bool bary : {false, true}) {
        view.set_wireframe_barycentric(bary);
        std::vector<std::uint8_t> rgba;
        JAGE_CHECK(view.render_now(error) && view.read_display(rgba, error));
        for (int k = 0; k < 3; ++k) {
            const double edge_lum = max_lum_in_box(rgba, kW, kH, ex[k], ey[k], 2);
            JAGE_CHECK(edge_lum > 150.0);
        }
        const double center_lum = max_lum_in_box(rgba, kW, kH, ix, iy, 2);
        JAGE_CHECK(center_lum < 75.0);
    }

    s.shutdown();
}

// A ball behind a wall shows no line through it, and one whose triangles are smaller than a pixel is no patch of lines.
JAGE_TEST(view_modes, wireframe_hides_what_lies_behind_a_surface_and_fades_dense_triangles) {
    if (!jage::test::require_native_backend("wireframe depth and density")) return;
    jage::test::TempDir root("viewmodes-wire", false);
    const std::string dir = root.child("project");
    std::string error;
    JAGE_CHECK(sc::Project::create(dir, "Wire", error));
    clipmap_off(dir);
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/models")));
    a::Model model;
    model.meshes = {make_triangle("Wall"), make_sphere("Ball", 8, 12), make_sphere("Dense", 120, 180)};
    model.materials = {make_material("Grey", {0.5f, 0.5f, 0.5f, 1.0f}, 0.0f, 0.5f)};
    JAGE_CHECK(p::write_file(p::join(dir, "assets/models/wire.glb"), a::save_glb(model)));
    a::Database db(dir);
    JAGE_CHECK(db.open());
    db.scan();
    const std::string grey = sub_id(db, "material:Grey");
    JAGE_CHECK(db.save() && !grey.empty());
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(p::join(dir, "scenes/main"), issues));
    const auto stand = [&](const char* mesh, float x, float y, float z) {
        sc::Entity& e = doc.create(mesh, {});
        e.components["Transform"] = xform(x, y, z, 1.0f, 1.0f, 1.0f);
        // its finest level at any size
        e.components["MeshRenderer"] = parse_json("{\"mesh\": \"" + sub_id(db, std::string("mesh:") + mesh) + "\", \"material\": \"" + grey + "\", \"lod_bias\": 4}");
        return e.id;
    };
    const sc::LocalId wall = stand("Wall", 0.0f, 0.0f, 0.0f);
    (void)stand("Ball", 0.0f, -0.2f, -1.5f);
    (void)stand("Dense", 2.2f, 0.0f, 0.0f);
    JAGE_CHECK(doc.save(p::join(dir, "scenes/main"), issues));

    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(dir, error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("view.camera", obj({
        {"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"z", j::Value(3.4)},
        {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"fov", j::Value(55.0)}, {"focus", j::Value(3.4)},
    })).ok);
    ed::SceneView& view = ed::scene_view(s);
    constexpr std::uint32_t kW = 320, kH = 180;
    view.set_size(kW, kH);
    int bx = 0, by = 0, dx = 0, dy = 0;
    JAGE_CHECK(project_px(s, kW, kH, 0.0f, -0.2f, -1.5f, bx, by) && project_px(s, kW, kH, 2.2f, 0.0f, 0.0f, dx, dy));
    const auto shot = [&](const char* mode, bool unrolled) {
        std::vector<std::uint8_t> rgba;
        view.set_wireframe_barycentric(unrolled);
        JAGE_CHECK(s.run("view.draw_mode", obj({{"mode", j::Value(mode)}})).ok && view.render_now(error) && view.read_display(rgba, error) && rgba.size() == std::size_t{kW} * kH * 4);
        rgba.resize(std::size_t{kW} * kH * 4);
        return rgba;
    };
    const std::vector<std::uint8_t> shaded = shot("shaded", false);
    std::vector<double> behind, dense;
    for (const bool unrolled : {false, true}) {
        const std::vector<std::uint8_t> wire = shot("wireframe", unrolled), over = shot("shaded-wireframe", unrolled);
        behind.push_back(max_lum_in_box(wire, kW, kH, bx, by, 14));
        if (!unrolled && !view.device()->capabilities().shader_barycentrics) continue;  // line fill does not know a triangle's size
        dense.push_back(max_lum_in_box(wire, kW, kH, dx, dy, 8));
        const std::array<double, 3> a_ball = sample_rgb(wire, kW, kH, dx, dy, 8), plain = sample_rgb(shaded, kW, kH, dx, dy, 8), lined = sample_rgb(over, kW, kH, dx, dy, 8);
        std::printf("    %s: dense lines at most %.0f, %.0f on average, over the shaded ball %.0f of %.0f\n", unrolled ? "unrolled" : "own stage", dense.back(), a_ball[1], lined[1], plain[1]);
        JAGE_CHECK(dense.back() < 140.0 && a_ball[1] > 60.0 && std::fabs(lined[1] - plain[1]) < 12.0);
    }
    JAGE_CHECK(s.run("entity.delete", obj({{"ids", j::Value(j::Array{j::Value(wall.str())})}})).ok);
    const double open = max_lum_in_box(shot("wireframe", false), kW, kH, bx, by, 14);
    std::printf("    the ball's lines: %.0f through the wall, %.0f with unrolled triangles, %.0f without the wall\n", behind[0], behind[1], open);
    JAGE_CHECK(behind[0] < 75.0 && behind[1] < 75.0 && open > 150.0);
    s.shutdown();
}

JAGE_TEST(view_modes, game_view_is_unaffected_by_scene_draw_modes) {
    if (!jage::test::require_native_backend("game view isolation")) return;
    RichScene f = build_rich_scene("viewmodes-game");
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    JAGE_CHECK(app.init(error) && app.open_project(f.dir, error));
    app.set_size(1280, 720);
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("game")}})).ok && app.frame(0.016f));
    frame_rich_scene(s);

    ed::SceneView& sv = ed::scene_view(s);
    ed::GameView& gv = ed::game_view(s);
    sv.set_size(320, 180);

    std::vector<std::uint8_t> gv_base, sv_base;
    std::uint32_t gw = 0, gh = 0;
    JAGE_CHECK(sv.render_now(error) && sv.read_display(sv_base, error));
    JAGE_CHECK(gv.render_now(error, &gv_base, &gw, &gh) && !gv_base.empty());

    for (const char* mode : {"wireframe", "overdraw", "unlit", "normals", "lod"}) {
        JAGE_CHECK(s.run("view.draw_mode", obj({{"mode", j::Value(mode)}})).ok);
        std::vector<std::uint8_t> sv_now, gv_now;
        std::uint32_t gw2 = 0, gh2 = 0;
        JAGE_CHECK(sv.render_now(error) && sv.read_display(sv_now, error));
        JAGE_CHECK(gv.render_now(error, &gv_now, &gw2, &gh2));
        JAGE_CHECK(sv_now != sv_base);
        JAGE_CHECK(gw2 == gw && gh2 == gh && gv_now == gv_base);
    }

    s.shutdown();
}

JAGE_TEST(view_modes, draw_mode_persists_per_project_and_exposes_ui_menu_mcp_and_cli) {
    jage::test::TempDir root("viewmodes-ui", false);
    const std::string proj_a = root.child("proj_a");
    const std::string proj_b = root.child("proj_b");
    std::string error;
    JAGE_CHECK(sc::Project::create(proj_a, "ProjA", error) && sc::Project::create(proj_b, "ProjB", error));

    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(proj_a, error));
    app.set_size(1280, 720);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(s.draw_mode == "shaded");

    // Scene toolbar dropdown button reflects active mode and opens grouped menu.
    jage::ui::Element* btn = app.main_window().doc->root().find("viewport-draw-mode");
    jage::ui::Element* lbl = app.main_window().doc->root().find("viewport-draw-mode-label");
    JAGE_CHECK(btn != nullptr && lbl != nullptr && lbl->text() == "Shaded");
    if (btn != nullptr && btn->on_click) {
        btn->on_click(*btn);
        JAGE_CHECK(app.main_window().doc->menu().is_open());
        for (const ed::DrawModeInfo& dm : ed::scene_draw_modes())
            JAGE_CHECK(app.main_window().doc->root().find("menu-item-draw-mode-" + std::string(dm.id)) != nullptr);
        JAGE_CHECK(app.frame(0.016f));
        jage::ui::Element* wire_row = app.main_window().doc->root().find("menu-item-draw-mode-wireframe");
        JAGE_CHECK(wire_row != nullptr);
        if (wire_row != nullptr) {
            const jage::ui::Rect box = wire_row->box().world;
            const float px = box.x + box.width * 0.5f, py = box.y + box.height * 0.5f;
            jage::platform::Event down{};
            down.type = jage::platform::EventType::MouseDown;
            down.x = px; down.y = py; down.button = jage::platform::MouseButton::Left;
            app.handle_event(down);
            jage::platform::Event up = down;
            up.type = jage::platform::EventType::MouseUp;
            app.handle_event(up);
        }
        JAGE_CHECK(s.draw_mode == "wireframe");
        app.main_window().doc->menu().close();
    }
    JAGE_CHECK(app.frame(0.016f));
    lbl = app.main_window().doc->root().find("viewport-draw-mode-label");
    JAGE_CHECK(lbl != nullptr && lbl->text() == "Wireframe");

    // View / Draw Mode submenu exposes all 13 items with active mode checked.
    const std::vector<jage::ui::MenuItem> menu_rows = ed::menu_items(s, app.layout(), "View/Draw Mode", [](std::string_view, const j::Value&) {});
    JAGE_CHECK(menu_rows.size() == ed::scene_draw_modes().size() + 1);
    bool wire_checked = false;
    for (const jage::ui::MenuItem& it : menu_rows) if (it.text == "Wireframe" && it.checked) wire_checked = true;
    JAGE_CHECK(wire_checked);

    // Per-project persistence: ProjA keeps wireframe, ProjB starts shaded and persists normals.
    JAGE_CHECK(s.save_preferences(error));
    JAGE_CHECK(app.open_project(proj_b, error));
    JAGE_CHECK(s.draw_mode == "shaded");
    JAGE_CHECK(s.run("view.draw_mode", obj({{"mode", j::Value("normals")}})).ok && s.save_preferences(error));
    JAGE_CHECK(app.open_project(proj_a, error));
    JAGE_CHECK(s.draw_mode == "wireframe");
    JAGE_CHECK(app.open_project(proj_b, error));
    JAGE_CHECK(s.draw_mode == "normals");

    // Unknown mode is refused cleanly.
    JAGE_CHECK(!s.run("view.draw_mode", obj({{"mode", j::Value("bogus-mode")}})).ok && s.draw_mode == "normals");

    // MCP twin: tools/list contains view.draw_mode and tools/call switches and queries it.
    ed::McpServer mcp(s);
    const std::string listed = mcp.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}})");
    JAGE_CHECK(listed.find("view.draw_mode") != std::string::npos);
    const std::string called = mcp.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"view.draw_mode","arguments":{"mode":"overdraw"}}})");
    JAGE_CHECK(called.find("overdraw") != std::string::npos && s.draw_mode == "overdraw");
    JAGE_CHECK(s.save_preferences(error));

    // CLI twin: jage edit view.draw_mode sets roughness and reads it back across invocations.
    const std::array<std::string_view, 5> set_args = {"edit", "view.draw_mode", "mode=roughness", "--project", proj_b};
    p::ProcessResult set_res;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, set_args, set_res) && set_res.exit_code == 0 && set_res.stdout_text.find("roughness") != std::string::npos);
    const std::array<std::string_view, 4> get_args = {"edit", "view.draw_mode", "--project", proj_b};
    p::ProcessResult get_res;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, get_args, get_res) && get_res.exit_code == 0 && get_res.stdout_text.find("roughness") != std::string::npos);

    s.shutdown();
}

JAGE_TEST(view_modes, capture_retina_stills_when_requested) {
    const char* out_env = std::getenv("JAGE_EDITOR_VIEWMODES_STILLS");
    if (out_env == nullptr || out_env[0] == '\0') return;
    if (!jage::test::require_native_backend("retina stills capture")) return;
    const std::string out_dir(out_env);
    JAGE_CHECK(p::create_directories(out_dir));

    RichScene f = build_rich_scene("viewmodes-stills");
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    JAGE_CHECK(app.init(error) && app.open_project(f.dir, error));
    app.set_size(1440, 900);
    app.set_dpi(2.0f);
    frame_rich_scene(s);
    JAGE_CHECK(app.frame(0.016f));

    ed::SceneView& sv = ed::scene_view(s);
    auto snap = [&](const std::string& filename) {
        JAGE_CHECK(app.frame(0.016f));
        JAGE_CHECK(sv.render_now(error));
        JAGE_CHECK(app.frame(0.016f));
        std::vector<std::uint8_t> rgba;
        JAGE_CHECK(app.screenshot(rgba, error));
        JAGE_CHECK(rgba.size() == 2880u * 1800u * 4u);
        write_png(p::join(out_dir, filename), 2880, 1800, rgba);
    };

    const std::pair<const char*, const char*> modes[] = {
        {"shaded", "01-shaded.png"},
        {"wireframe", "02-wireframe.png"},
        {"shaded-wireframe", "04-shaded-wireframe.png"},
        {"unlit", "05-unlit.png"},
        {"lighting", "06-lighting.png"},
        {"overdraw", "07-overdraw.png"},
        {"normals", "08-normals.png"},
        {"roughness", "09-roughness.png"},
        {"metallic", "10-metallic.png"},
        {"ao", "11-ao.png"},
        {"motion", "12-motion.png"},
        {"lod", "13-lod.png"},
        {"mip", "14-mip.png"},
        {"texel-density", "15-texel-density.png"},
        {"shadow-cascades", "16-shadow-cascades.png"},
    };
    for (const auto& [id, file] : modes) {
        sv.set_wireframe_barycentric(false);
        JAGE_CHECK(s.run("view.draw_mode", obj({{"mode", j::Value(id)}})).ok);
        if (std::string_view(id) == "motion") {
            JAGE_CHECK(app.frame(0.016f) && sv.render_now(error));
            JAGE_CHECK(s.run("view.camera", obj({
                {"x", j::Value(0.55)}, {"y", j::Value(2.35)}, {"z", j::Value(6.8)},
                {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.22)}, {"fov", j::Value(52.0)}, {"focus", j::Value(6.8)},
            })).ok);
            JAGE_CHECK(sv.render_now(error));
            std::vector<std::uint8_t> mrgba;
            JAGE_CHECK(app.screenshot(mrgba, error) && mrgba.size() == 2880u * 1800u * 4u);
            write_png(p::join(out_dir, file), 2880, 1800, mrgba);
            frame_rich_scene(s);
        } else {
            snap(file);
        }
        if (std::string_view(id) == "wireframe") {
            sv.set_wireframe_barycentric(true);
            snap("03-wireframe-barycentric.png");
            sv.set_wireframe_barycentric(false);
        }
    }

    // Still 17: Draw Mode menu open in the Scene view toolbar (all 15 modes).
    JAGE_CHECK(s.run("view.draw_mode", obj({{"mode", j::Value("shaded-wireframe")}})).ok);
    JAGE_CHECK(app.frame(0.016f) && sv.render_now(error) && app.frame(0.016f));
    if (jage::ui::Element* btn = app.main_window().doc->root().find("viewport-draw-mode"); btn != nullptr && btn->on_click) {
        btn->on_click(*btn);
        std::vector<std::uint8_t> rgba;
        JAGE_CHECK(app.frame(0.016f) && app.screenshot(rgba, error));
        write_png(p::join(out_dir, "17-draw-mode-menu-open.png"), 2880, 1800, rgba);
        app.main_window().doc->menu().close();
    }

    // Still 18: Command Palette showing direct Draw Mode entries.
    JAGE_CHECK(app.show_palette("Draw Mode") && app.frame(0.016f));
    {
        std::vector<std::uint8_t> rgba;
        JAGE_CHECK(app.screenshot(rgba, error));
        write_png(p::join(out_dir, "18-palette-draw-modes.png"), 2880, 1800, rgba);
    }
    if (jage::ui::Element* wire_item = app.main_window().doc->root().find("palette-draw-mode-wireframe"); wire_item != nullptr && wire_item->on_click) wire_item->on_click(*wire_item);
    JAGE_CHECK(app.frame(0.016f) && s.draw_mode == "wireframe");

    // Still 19: Scene view in Wireframe docked beside Game view still drawing Shaded.
    JAGE_CHECK(app.layout().dock("game", "viewport", ed::DockEdge::Right));
    app.rebuild_all();
    JAGE_CHECK(app.frame(0.016f) && sv.render_now(error) && ed::game_view(s).render_now(error) && app.frame(0.016f));
    std::vector<std::uint8_t> split_rgba;
    JAGE_CHECK(app.screenshot(split_rgba, error));
    write_png(p::join(out_dir, "19-scene-wireframe-game-shaded.png"), 2880, 1800, split_rgba);

    s.shutdown();
}

// Re-recording an unchanged material via restore_asset_materials or reverting a shading-only edit keeps the Game view frame bit-identical.
JAGE_TEST(view_modes, restoring_or_reverting_an_unchanged_material_leaves_the_game_view_frame) {
    if (!jage::test::require_native_backend("material re-record isolation")) return;
    RichScene f = build_rich_scene("viewmodes-rerecord");
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    JAGE_CHECK(app.init(error) && app.open_project(f.dir, error));
    app.set_size(1280, 720);
    JAGE_CHECK(s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
    frame_rich_scene(s);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("game")}})).ok && app.frame(0.016f));
    ed::GameView& gv = ed::game_view(s);

    std::vector<std::uint8_t> base, again, after_restore, edited, reverted;
    JAGE_CHECK(gv.render_now(error, &base) && !base.empty());
    const bool ready = gv.host() != nullptr && gv.host()->renderer() != nullptr;
    JAGE_CHECK(ready);
    if (!ready) { s.shutdown(); return; }
    JAGE_CHECK(gv.render_now(error, &again) && again == base);

    jage::renderer::Renderer& r = *gv.host()->renderer();
    const std::string floor_key = sub_id(*s.assets(), "material:FloorMat");
    const std::uint64_t floor_id = std::strtoull(floor_key.c_str(), nullptr, 16);
    const std::uint32_t floor_idx = r.materials().find(floor_key);
    JAGE_CHECK(floor_idx != 0xFFFFFFFFu);
    const std::uint64_t rev_before = r.materials().revision(floor_idx);

    // Path 1: edit then restore before drawing, so sync_runtime_assets records identical content.
    jage::renderer::RuntimeMaterial* editable = r.asset_material_editable(floor_id);
    JAGE_CHECK(editable != nullptr);
    float orig_smoothness = 0.0f;
    if (editable != nullptr) {
        JAGE_CHECK(editable->get_float("_Smoothness", orig_smoothness));
        JAGE_CHECK(editable->set_float("_Smoothness", 0.5f));
    }
    r.restore_asset_materials();
    JAGE_CHECK(r.materials().revision(floor_idx) == rev_before);
    JAGE_CHECK(gv.render_now(error, &after_restore) && after_restore.size() == base.size());
    std::size_t moved_restore = 0, first_restore = base.size();
    for (std::size_t i = 0; i < base.size() && i < after_restore.size(); ++i)
        if (base[i] != after_restore[i]) { ++moved_restore; first_restore = std::min(first_restore, i); }
    const jage::renderer::RenderStats st_restore = r.stats();
    std::printf("    restore without visible change: rev %llu->%llu, moved=%zu bytes (first px %zu), sun_mov=%u, loc_mov=%u\n",
                static_cast<unsigned long long>(rev_before), static_cast<unsigned long long>(r.materials().revision(floor_idx)),
                moved_restore, first_restore / 4, st_restore.sun_shadow_views_moving, st_restore.local_shadow_views_moving);
    JAGE_CHECK(moved_restore == 0 && st_restore.sun_shadow_views_moving == 0 && st_restore.local_shadow_views_moving == 0);

    // Path 2: render a real shading-only edit, then revert it via restore_asset_materials.
    if (editable != nullptr) JAGE_CHECK(editable->set_float("_Smoothness", 0.9f));
    JAGE_CHECK(gv.render_now(error, &edited) && edited != base);
    const jage::renderer::RenderStats st_edit = r.stats();
    JAGE_CHECK(st_edit.sun_shadow_views_moving == 0 && st_edit.local_shadow_views_moving == 0);
    r.restore_asset_materials();
    JAGE_CHECK(gv.render_now(error, &reverted) && reverted.size() == base.size());
    std::size_t moved_revert = 0, first_revert = base.size();
    for (std::size_t i = 0; i < base.size() && i < reverted.size(); ++i)
        if (base[i] != reverted[i]) { ++moved_revert; first_revert = std::min(first_revert, i); }
    const jage::renderer::RenderStats st_revert = r.stats();
    std::printf("    real edit rendered then reverted: moved=%zu bytes (first px %zu), sun_mov=%u, loc_mov=%u\n",
                moved_revert, first_revert / 4, st_revert.sun_shadow_views_moving, st_revert.local_shadow_views_moving);
    JAGE_CHECK(moved_revert == 0 && st_revert.sun_shadow_views_moving == 0 && st_revert.local_shadow_views_moving == 0);
    s.shutdown();
}
