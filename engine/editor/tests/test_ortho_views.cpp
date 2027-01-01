// Orthographic projection, axis views, numpad shortcuts, orientation gizmo, ortho grid and snapping.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/gizmo.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/orientation_gizmo.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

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

j::Value num(float v) { return j::Value(static_cast<double>(v)); }

j::Value vec3_val(double x, double y, double z) {
    j::Array arr;
    arr.emplace_back(x);
    arr.emplace_back(y);
    arr.emplace_back(z);
    return j::Value(std::move(arr));
}

a::MeshData unit_box(const std::string& name) {
    a::MeshPrimitive q;
    q.name = name;
    const float n[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    for (const auto& f : n) {
        const a::Vec3 nn{f[0], f[1], f[2]};
        const a::Vec3 u = std::fabs(f[1]) > 0.5f ? a::Vec3{1, 0, 0} : a::Vec3{0, 1, 0};
        const a::Vec3 v{nn.y * u.z - nn.z * u.y, nn.z * u.x - nn.x * u.z, nn.x * u.y - nn.y * u.x};
        const auto base = static_cast<std::uint32_t>(q.positions.size());
        for (const float s : {-1.0f, 1.0f}) {
            for (const float t : {-1.0f, 1.0f}) {
                q.positions.push_back({0.5f * (nn.x + s * u.x + t * v.x), 0.5f * (nn.y + s * u.y + t * v.y), 0.5f * (nn.z + s * u.z + t * v.z)});
                q.normals.push_back(nn);
                q.uv0.push_back({(s + 1.0f) * 0.5f, (t + 1.0f) * 0.5f});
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

a::MaterialData solid_mat(const std::string& name, a::Vec4 base) {
    a::MaterialData m;
    m.name = name;
    m.base_color = base;
    m.metallic = 0.05f;
    m.roughness = 0.72f;
    m.emissive = {base.x * 0.22f, base.y * 0.22f, base.z * 0.22f};
    m.double_sided = true;
    return m;
}

std::string find_sub_id(const a::Database& db, const std::string& name) {
    for (const a::AssetRecord& r : db.records()) {
        for (const a::SubAsset& s : r.subassets) {
            if (s.name == name) return s.id.str();
        }
    }
    return {};
}

struct SceneFixture {
    std::optional<jage::test::TempDir> dir_owner;
    std::string root;
    std::string mesh_id;
    std::string mat_red;
    std::string mat_green;
    std::string mat_blue;
    std::string mat_stone;
    std::string mat_amber;
};

SceneFixture make_fixture(const char* tag) {
    SceneFixture fx;
    fx.dir_owner.emplace(std::string("editor-ortho-") + tag, false);
    fx.root = fx.dir_owner->child("project");
    std::string error;
    JAGE_CHECK(sc::Project::create(fx.root, "OrthoTest", error));
    {
        sc::Project project;
        JAGE_CHECK(project.open(fx.root, error));
        j::Value& settings = project.settings();
        if (settings.type() != j::Type::Object) settings = j::Value(j::Object{});
        j::Object ren;
        ren.emplace_back("scene_clipmap", j::Value("off"));
        settings.as_object().emplace_back("renderer", j::Value(std::move(ren)));
        JAGE_CHECK(project.save(error));
    }

    a::Model model;
    model.meshes = {unit_box("Box")};
    model.materials = {
        solid_mat("Red", {0.86f, 0.24f, 0.22f, 1.0f}),
        solid_mat("Green", {0.26f, 0.74f, 0.34f, 1.0f}),
        solid_mat("Blue", {0.24f, 0.50f, 0.90f, 1.0f}),
        solid_mat("Stone", {0.42f, 0.45f, 0.50f, 1.0f}),
        solid_mat("Amber", {0.90f, 0.66f, 0.22f, 1.0f}),
    };
    JAGE_CHECK(p::create_directories(p::join(fx.root, "assets/models")));
    JAGE_CHECK(p::write_file(p::join(fx.root, "assets/models/shapes.glb"), a::save_glb(model)));

    a::Database db(fx.root);
    JAGE_CHECK(db.open());
    db.scan();
    fx.mesh_id = find_sub_id(db, "mesh:Box");
    fx.mat_red = find_sub_id(db, "material:Red");
    fx.mat_green = find_sub_id(db, "material:Green");
    fx.mat_blue = find_sub_id(db, "material:Blue");
    fx.mat_stone = find_sub_id(db, "material:Stone");
    fx.mat_amber = find_sub_id(db, "material:Amber");
    JAGE_CHECK(db.save() && !fx.mesh_id.empty() && !fx.mat_red.empty() && !fx.mat_green.empty() && !fx.mat_blue.empty() && !fx.mat_stone.empty());
    return fx;
}

sc::LocalId add_box(ed::Session& s, const char* name, const std::string& mesh_id, const std::string& mat_id,
                    std::array<double, 3> pos, std::array<double, 3> scl = {1, 1, 1}) {
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value(name)}})).ok);
    const sc::LocalId id = s.primary();
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec3_val(pos[0], pos[1], pos[2])}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}, {"field", j::Value("scale")}, {"value", vec3_val(scl[0], scl[1], scl[2])}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("MeshRenderer")}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("MeshRenderer")}, {"field", j::Value("mesh")}, {"value", j::Value(mesh_id)}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("MeshRenderer")}, {"field", j::Value("material")}, {"value", j::Value(mat_id)}})).ok);
    return id;
}

void add_sun(ed::Session& s) {
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Sun")}})).ok);
    const sc::LocalId id = s.primary();
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec3_val(6.0, 10.0, 6.0)}})).ok);
    j::Array rot;
    for (double v : {-0.3, 0.5, 0.19, 0.79}) rot.emplace_back(v);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}, {"field", j::Value("rotation")}, {"value", j::Value(std::move(rot))}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("Light")}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("Light")}, {"field", j::Value("kind")}, {"value", j::Value("Directional")}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(2.5)}})).ok);
}

std::array<float, 3> entity_pos(ed::Session& s, sc::LocalId id) {
    const sc::Entity* e = s.active()->doc->find(id);
    JAGE_CHECK(e != nullptr);
    const auto it = e->components.find("Transform");
    JAGE_CHECK(it != e->components.end());
    const j::Value* pos = it->second.find("position");
    JAGE_CHECK(pos != nullptr && pos->as_array().size() == 3);
    return {static_cast<float>(pos->as_array()[0].as_double()),
            static_cast<float>(pos->as_array()[1].as_double()),
            static_cast<float>(pos->as_array()[2].as_double())};
}

void click_point(jage::ui::Document& doc, float x, float y) {
    jage::ui::PointerEvent ev;
    ev.x = x;
    ev.y = y;
    ev.button = jage::ui::PointerButton::Left;
    doc.pointer_move(ev);
    doc.pointer_down(ev);
    doc.pointer_up(ev);
}

void save_still(ed::EditorApp& app, const char* name) {
    const char* dir = std::getenv("JAGE_EDITOR_VIEWS_STILLS");
    if (dir == nullptr || *dir == 0) return;
    (void)p::create_directories(dir);
    std::vector<std::uint8_t> pixels;
    std::string error;
    if (!app.screenshot(pixels, error)) {
        std::printf("    still %s failed: %s\n", name, error.c_str());
        return;
    }
    a::Image img;
    img.width = app.main_window().width;
    img.height = app.main_window().height;
    img.pixels = std::move(pixels);
    const std::string file = p::join(dir, std::string(name) + ".png");
    if (p::write_file(file, a::encode_png(img))) std::printf("    wrote %s (%ux%u)\n", file.c_str(), img.width, img.height);
}

bool has_axis_pixels(const std::vector<std::uint8_t>& rgba, std::uint32_t w, std::uint32_t h, int channel,
                     std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) {
    int count = 0;
    for (std::uint32_t y = y0; y < std::min(y1, h); ++y) {
        for (std::uint32_t x = x0; x < std::min(x1, w); ++x) {
            const std::size_t off = (static_cast<std::size_t>(y) * w + x) * 4;
            const int r = rgba[off], g = rgba[off + 1], b = rgba[off + 2];
            if (channel == 0 && r > g + 35 && r > b + 35 && r > 90) ++count;
            if (channel == 1 && g > r + 25 && g > b + 25 && g > 80) ++count;
            if (channel == 2 && b > r + 35 && b > g + 15 && b > 95) ++count;
        }
    }
    return count >= 12;
}

}  // namespace

JAGE_TEST(ortho_views, projection_axis_commands_and_preferences) {
    const SceneFixture fx = make_fixture("cmds");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(fx.root, error));
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(!s.camera.orthographic);
    JAGE_CHECK(ed::camera_axis(s.camera) == ed::ViewAxis::Free);
    JAGE_CHECK(ed::camera_grid_plane(s.camera) == 0);

    // Pivot-preserving perspective <-> orthographic toggle.
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(3.0)}, {"y", j::Value(2.0)}, {"z", j::Value(6.0)}, {"yaw", j::Value(0.4)}, {"pitch", j::Value(-0.3)}, {"focus", j::Value(8.0)}})).ok);
    float rt[3], up[3], fw[3];
    ed::camera_axes(s.camera, rt, up, fw);
    const float pivot0[3] = {s.camera.x + fw[0] * s.camera.focus, s.camera.y + fw[1] * s.camera.focus, s.camera.z + fw[2] * s.camera.focus};
    const float expect_size = s.camera.focus * std::tan(s.camera.fov * 3.14159265f / 360.0f);

    const ed::CommandResult to_ortho = s.run("view.projection", obj({{"toggle", j::Value(true)}}));
    JAGE_CHECK(to_ortho.ok && s.camera.orthographic);
    JAGE_CHECK(std::fabs(s.camera.ortho_size - expect_size) < 1e-2f);
    ed::camera_axes(s.camera, rt, up, fw);
    for (int i = 0; i < 3; ++i) {
        const float piv = (i == 0 ? s.camera.x : i == 1 ? s.camera.y : s.camera.z) + fw[i] * s.camera.focus;
        JAGE_CHECK(std::fabs(piv - pivot0[i]) < 1e-3f);
    }

    // Round-trip back to perspective restores focus and position.
    const ed::CommandResult to_persp = s.run("view.projection", obj({{"mode", j::Value("perspective")}}));
    JAGE_CHECK(to_persp.ok && !s.camera.orthographic);
    JAGE_CHECK(std::fabs(s.camera.focus - 8.0f) < 1e-2f);
    JAGE_CHECK(std::fabs(s.camera.x - 3.0f) < 1e-2f && std::fabs(s.camera.y - 2.0f) < 1e-2f && std::fabs(s.camera.z - 6.0f) < 1e-2f);

    // view.axis preserves projection when orthographic is omitted; grid stays XZ in perspective.
    JAGE_CHECK(s.run("view.axis", obj({{"axis", j::Value("front")}})).ok);
    JAGE_CHECK(!s.camera.orthographic && ed::camera_axis(s.camera) == ed::ViewAxis::Front && ed::camera_grid_plane(s.camera) == 0);
    JAGE_CHECK(s.run("view.axis", obj({{"axis", j::Value("right")}, {"orthographic", j::Value(true)}})).ok);
    JAGE_CHECK(s.camera.orthographic && ed::camera_axis(s.camera) == ed::ViewAxis::Right && ed::camera_grid_plane(s.camera) == 2);

    // Dedicated numpad commands enter orthographic axis views and follow the view plane.
    struct AxisCase { const char* cmd; ed::ViewAxis axis; int plane; float fw[3]; };
    const AxisCase cases[] = {
        {"view.front", ed::ViewAxis::Front, 1, {0, 0, -1}},
        {"view.back", ed::ViewAxis::Back, 1, {0, 0, 1}},
        {"view.right", ed::ViewAxis::Right, 2, {-1, 0, 0}},
        {"view.left", ed::ViewAxis::Left, 2, {1, 0, 0}},
        {"view.top", ed::ViewAxis::Top, 0, {0, -1, 0}},
        {"view.bottom", ed::ViewAxis::Bottom, 0, {0, 1, 0}},
    };
    for (const AxisCase& c : cases) {
        const ed::CommandResult r = s.run(c.cmd);
        JAGE_CHECK(r.ok && s.camera.orthographic);
        JAGE_CHECK(ed::camera_axis(s.camera) == c.axis);
        JAGE_CHECK(ed::camera_grid_plane(s.camera) == c.plane);
        ed::camera_axes(s.camera, rt, up, fw);
        for (int i = 0; i < 3; ++i) JAGE_CHECK(std::fabs(fw[i] - c.fw[i]) < 1e-3f);
    }

    // Preferences round-trip persists orthographic flag and ortho_size per scene.
    JAGE_CHECK(s.run("view.camera", obj({{"orthographic", j::Value(true)}, {"ortho_size", j::Value(7.25)}})).ok);
    JAGE_CHECK(s.save_preferences(error));
    s.camera = ed::Camera{};
    JAGE_CHECK(!s.camera.orthographic);
    JAGE_CHECK(s.load_preferences());
    JAGE_CHECK(s.camera.orthographic && std::fabs(s.camera.ortho_size - 7.25f) < 1e-3f);
}

JAGE_TEST(ortho_views, numpad_shortcuts_orientation_gizmo_zoom_pan_and_focus) {
    const SceneFixture fx = make_fixture("ui");
    ed::Session s;
    ed::EditorApp app(s, true);
    std::string error;
    JAGE_CHECK(app.init(error));
    app.set_size(1280, 720);
    JAGE_CHECK(app.open_project(fx.root, error));
    const sc::LocalId tall = add_box(s, "TallBox", fx.mesh_id, fx.mat_amber, {0.0, 2.0, 0.0}, {2.0, 4.0, 2.0});
    JAGE_CHECK(app.frame(0.016f));

    jage::ui::Document& doc = *app.main_window().doc;
    jage::ui::Element* canvas = doc.root().find("viewport-canvas");
    jage::ui::Element* pill = doc.root().find("viewport-projection");
    JAGE_CHECK(canvas != nullptr && pill != nullptr);
    JAGE_CHECK(pill->text() == "Persp");

    // Numpad 1/3/7 + Ctrl opposites + Numpad 5 toggle.
    auto press_numpad = [&](p::Key key, bool ctrl = false) {
        p::Event ev;
        ev.type = p::EventType::KeyDown;
        ev.key = key;
        ev.mods.control = ctrl;
        app.run_shortcut(ev);
        JAGE_CHECK(app.frame(0.016f));
    };
    press_numpad(p::Key::Kp1);
    JAGE_CHECK(s.camera.orthographic && ed::camera_axis(s.camera) == ed::ViewAxis::Front && doc.root().find("viewport-projection")->text() == "Front Iso");
    press_numpad(p::Key::Kp1, true);
    JAGE_CHECK(s.camera.orthographic && ed::camera_axis(s.camera) == ed::ViewAxis::Back && doc.root().find("viewport-projection")->text() == "Back Iso");
    press_numpad(p::Key::Kp3);
    JAGE_CHECK(s.camera.orthographic && ed::camera_axis(s.camera) == ed::ViewAxis::Right && doc.root().find("viewport-projection")->text() == "Right Iso");
    press_numpad(p::Key::Kp3, true);
    JAGE_CHECK(s.camera.orthographic && ed::camera_axis(s.camera) == ed::ViewAxis::Left && doc.root().find("viewport-projection")->text() == "Left Iso");
    press_numpad(p::Key::Kp7);
    JAGE_CHECK(s.camera.orthographic && ed::camera_axis(s.camera) == ed::ViewAxis::Top && doc.root().find("viewport-projection")->text() == "Top Iso");
    press_numpad(p::Key::Kp7, true);
    JAGE_CHECK(s.camera.orthographic && ed::camera_axis(s.camera) == ed::ViewAxis::Bottom && doc.root().find("viewport-projection")->text() == "Bottom Iso");
    press_numpad(p::Key::Kp5);
    JAGE_CHECK(!s.camera.orthographic && doc.root().find("viewport-projection")->text() == "Persp");
    press_numpad(p::Key::Kp5);
    JAGE_CHECK(s.camera.orthographic && doc.root().find("viewport-projection")->text() == "Bottom Iso");

    // Orientation gizmo handle clicks and centre toggle.
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(5.0)}, {"y", j::Value(4.0)}, {"z", j::Value(7.0)}, {"yaw", j::Value(0.65)}, {"pitch", j::Value(-0.42)}, {"orthographic", j::Value(false)}})).ok);
    JAGE_CHECK(app.frame(0.016f));
    canvas = doc.root().find("viewport-canvas");
    const jage::ui::Rect cr = canvas->box().world;
    float hx = 0, hy = 0;
    JAGE_CHECK(ed::orientation_gizmo_handle_point(s.camera, cr, ed::OrientationHit::PosX, hx, hy));
    click_point(doc, hx, hy);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(!s.camera.orthographic && ed::camera_axis(s.camera) == ed::ViewAxis::Right && doc.root().find("viewport-projection")->text() == "Persp");

    JAGE_CHECK(ed::orientation_gizmo_handle_point(s.camera, cr, ed::OrientationHit::Center, hx, hy));
    click_point(doc, hx, hy);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(s.camera.orthographic && doc.root().find("viewport-projection")->text() == "Right Iso");

    JAGE_CHECK(ed::orientation_gizmo_handle_point(s.camera, cr, ed::OrientationHit::PosY, hx, hy));
    click_point(doc, hx, hy);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(s.camera.orthographic && ed::camera_axis(s.camera) == ed::ViewAxis::Top && doc.root().find("viewport-projection")->text() == "Top Iso");

    JAGE_CHECK(ed::orientation_gizmo_handle_point(s.camera, cr, ed::OrientationHit::PosZ, hx, hy));
    click_point(doc, hx, hy);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(s.camera.orthographic && ed::camera_axis(s.camera) == ed::ViewAxis::Front && doc.root().find("viewport-projection")->text() == "Front Iso");

    // Clicking the projection pill toggles perspective/ortho.
    pill = doc.root().find("viewport-projection");
    click_point(doc, pill->box().world.x + pill->box().world.width * 0.5f, pill->box().world.y + pill->box().world.height * 0.5f);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(!s.camera.orthographic && doc.root().find("viewport-projection")->text() == "Persp");

    // Ortho wheel zoom and ortho pan.
    JAGE_CHECK(s.run("view.front").ok);
    JAGE_CHECK(s.run("view.camera", obj({{"ortho_size", j::Value(5.0)}})).ok);
    JAGE_CHECK(app.frame(0.016f));
    canvas = doc.root().find("viewport-canvas");
    const jage::ui::Rect vr = canvas->box().world;
    jage::ui::PointerEvent wh;
    wh.x = vr.x + vr.width * 0.5f;
    wh.y = vr.y + vr.height * 0.5f;
    wh.wheel_y = 1.0f;
    doc.pointer_wheel(wh);
    JAGE_CHECK(std::fabs(s.camera.ortho_size - 5.0f / 1.15f) < 1e-2f);
    wh.wheel_y = -1.0f;
    doc.pointer_wheel(wh);
    JAGE_CHECK(std::fabs(s.camera.ortho_size - 5.0f) < 1e-2f);

    const float start_x = s.camera.x, start_y = s.camera.y;
    jage::ui::PointerEvent pan;
    pan.x = vr.x + vr.width * 0.5f;
    pan.y = vr.y + vr.height * 0.5f;
    pan.button = jage::ui::PointerButton::Middle;
    doc.pointer_down(pan);
    pan.x += 100.0f;
    pan.y -= 50.0f;
    doc.pointer_move(pan);
    doc.pointer_up(pan);
    const float world_per_pt = 2.0f * s.camera.ortho_size / std::max(1.0f, vr.height);
    JAGE_CHECK(std::fabs((s.camera.x - start_x) - (-100.0f * world_per_pt)) < 2e-2f);
    JAGE_CHECK(std::fabs((s.camera.y - start_y) - (-50.0f * world_per_pt)) < 2e-2f);

    // Ortho framing (view.focus) keeps orthographic projection and fits selection bounds.
    s.select({tall});
    const bool rendered = s.run("viewport.render", obj({{"width", j::Value(640)}, {"height", j::Value(360)}})).ok;
    JAGE_CHECK(s.run("view.focus").ok);
    JAGE_CHECK(s.camera.orthographic);
    JAGE_CHECK(std::fabs(s.camera.x - 0.0f) < 0.1f && std::fabs(s.camera.y - 2.0f) < 0.1f);
    if (rendered) JAGE_CHECK(std::fabs(s.camera.ortho_size - 2.3f) < 0.25f);
    else JAGE_CHECK(s.camera.ortho_size >= 0.5f && s.camera.ortho_size <= 4.0f);
}

JAGE_TEST(ortho_views, gpu_grid_planes_picking_snapping_drop_and_twins) {
    if (!jage::test::require_native_backend("orthographic GPU grid, pick, snap and drop")) return;
    const SceneFixture fx = make_fixture("gpu");
    ed::Session s;
    std::string error;
    JAGE_CHECK(s.open_project(fx.root, error));
    JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("main")}})).ok);

    // Ground slab whose top face sits at y = 0.0, plus three coloured boxes.
    const sc::LocalId ground = add_box(s, "Ground", fx.mesh_id, fx.mat_stone, {0.0, -0.25, 0.0}, {8.0, 0.5, 8.0});
    const sc::LocalId red = add_box(s, "RedBox", fx.mesh_id, fx.mat_red, {-2.0, 0.5, 0.0}, {1.0, 1.0, 1.0});
    const sc::LocalId green = add_box(s, "GreenBox", fx.mesh_id, fx.mat_green, {0.0, 2.5, 0.0}, {1.0, 1.0, 1.0});
    const sc::LocalId blue = add_box(s, "BlueBox", fx.mesh_id, fx.mat_blue, {2.0, 0.5, -1.5}, {1.0, 1.0, 1.0});
    add_sun(s);
    (void)ground;

    // 1. Verify GPU grid planes (XY in Front, YZ in Right, XZ in Top) render distinct axis colours.
    auto render_ortho_png = [&](const char* axis_cmd, std::vector<std::uint8_t>& rgba, std::uint32_t& w, std::uint32_t& h) {
        JAGE_CHECK(s.run(axis_cmd).ok);
        JAGE_CHECK(s.run("view.camera", obj({{"ortho_size", j::Value(6.0)}})).ok);
        const std::string rel = std::string("cache/") + axis_cmd + ".png";
        const ed::CommandResult r = s.run("viewport.render", obj({{"width", j::Value(480)}, {"height", j::Value(320)}, {"out", j::Value(rel)}}));
        JAGE_CHECK(r.ok);
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(fx.root, rel), bytes));
        a::Image img;
        JAGE_CHECK(a::decode_png(bytes, img, error));
        w = img.width;
        h = img.height;
        rgba = std::move(img.pixels);
    };

    std::vector<std::uint8_t> px;
    std::uint32_t rw = 0, rh = 0;
    // Front ortho -> XY grid: set pivot at (0, 3.5, 0) via Front orientation first, then verify green Y axis.
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(3.5)}, {"z", j::Value(10.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"focus", j::Value(10.0)}})).ok);
    render_ortho_png("view.front", px, rw, rh);
    JAGE_CHECK(has_axis_pixels(px, rw, rh, 1, rw / 2 - 12, 8, rw / 2 + 12, rh / 2));

    // Right ortho -> YZ grid: orbits cleanly around the same pivot (0, 3.5, 0); verify green Y axis.
    render_ortho_png("view.right", px, rw, rh);
    JAGE_CHECK(has_axis_pixels(px, rw, rh, 1, rw / 2 - 12, 8, rw / 2 + 12, rh / 2));

    // Top ortho -> XZ grid: pivot at (0, 0, 0), verify red X axis and blue Z axis outside the ground slab.
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"z", j::Value(10.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"focus", j::Value(10.0)}})).ok);
    JAGE_CHECK(s.run("view.top").ok);
    JAGE_CHECK(s.run("view.camera", obj({{"ortho_size", j::Value(8.0)}})).ok);
    const ed::CommandResult top_r = s.run("viewport.render", obj({{"width", j::Value(480)}, {"height", j::Value(320)}, {"out", j::Value("cache/top.png")}}));
    JAGE_CHECK(top_r.ok);
    {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(fx.root, "cache/top.png"), bytes));
        a::Image img;
        JAGE_CHECK(a::decode_png(bytes, img, error));
        JAGE_CHECK(has_axis_pixels(img.pixels, img.width, img.height, 0, 8, img.height / 2 - 10, 120, img.height / 2 + 10));
        JAGE_CHECK(has_axis_pixels(img.pixels, img.width, img.height, 2, img.width / 2 - 10, 8, img.width / 2 + 10, 70));
    }

    // 2. Picking in orthographic Top view picks the exact box under the projected screen coordinate.
    float sx = 0, sy = 0, sd = 0;
    const float blue_pt[3] = {2.0f, 0.5f, -1.5f};
    JAGE_CHECK(ed::world_to_view(s.camera, 480.0f, 320.0f, blue_pt, sx, sy, sd));
    const ed::CommandResult pick = s.run("viewport.pick", obj({{"x", num(sx)}, {"y", num(sy)}, {"width", j::Value(480)}, {"height", j::Value(320)}, {"mode", j::Value("replace")}}));
    JAGE_CHECK(pick.ok && s.primary() == blue);
    // The marker test adds one percent and five centimetres to the id pass's distance to the top face.
    const float limit = (sd - 0.5f) * 1.01f + 0.05f;
    const std::array<float, 3> markers[]{{sx, sy, limit - 0.01f}, {sx, sy, limit + 0.01f}};
    std::vector<bool> hidden;
    ed::scene_view(s).covered(markers, hidden);
    JAGE_CHECK(hidden.size() == 2 && !hidden[0] && hidden[1]);

    // 3. World-grid snapping via move gizmo drag in Front orthographic view.
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(1.5)}, {"z", j::Value(10.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"focus", j::Value(10.0)}})).ok);
    JAGE_CHECK(s.run("view.front").ok);
    JAGE_CHECK(s.run("view.camera", obj({{"ortho_size", j::Value(5.0)}})).ok);
    JAGE_CHECK(s.run("tool.move").ok);
    JAGE_CHECK(s.run("view.snap", obj({{"enabled", j::Value(true)}, {"world", j::Value(true)}, {"move", j::Value(1.0)}})).ok);
    s.select({red});
    float rx = 0, ry = 0, rd = 0;
    const float red_pt[3] = {-2.0f, 0.5f, 0.0f};
    JAGE_CHECK(ed::world_to_view(s.camera, 480.0f, 320.0f, red_pt, rx, ry, rd));
    const float px_per_m = 320.0f / (2.0f * s.camera.ortho_size);
    const ed::CommandResult snap_drag = s.run("gizmo.drag", obj({
        {"handle", j::Value("move-x")}, {"width", j::Value(480)}, {"height", j::Value(320)},
        {"x0", num(rx)}, {"y0", num(ry)},
        {"x", num(rx + px_per_m * 1.35f)}, {"y", num(ry)},
    }));
    JAGE_CHECK(snap_drag.ok);
    const std::array<float, 3> red_after = entity_pos(s, red);
    JAGE_CHECK(std::fabs(red_after[0] - (-1.0f)) < 1e-3f && std::fabs(red_after[1] - 0.5f) < 1e-3f);

    // 4. Surface snapping in Top orthographic view sets GreenBox onto Ground top (y = 0.5).
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"z", j::Value(10.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"focus", j::Value(10.0)}})).ok);
    JAGE_CHECK(s.run("view.top").ok);
    JAGE_CHECK(s.run("view.camera", obj({{"ortho_size", j::Value(6.0)}})).ok);
    JAGE_CHECK(s.run("view.snap", obj({{"enabled", j::Value(false)}, {"surface", j::Value(true)}, {"align", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("viewport.render", obj({{"width", j::Value(480)}, {"height", j::Value(320)}})).ok);
    s.select({green});
    float gx = 0, gy = 0, gd = 0, tx = 0, ty = 0, td = 0;
    const float green_pt[3] = {0.0f, 2.5f, 0.0f};
    const float land_pt[3] = {1.5f, 0.0f, 1.5f};
    JAGE_CHECK(ed::world_to_view(s.camera, 480.0f, 320.0f, green_pt, gx, gy, gd));
    JAGE_CHECK(ed::world_to_view(s.camera, 480.0f, 320.0f, land_pt, tx, ty, td));
    const ed::CommandResult surf_drag = s.run("gizmo.drag", obj({
        {"handle", j::Value("move-view")}, {"width", j::Value(480)}, {"height", j::Value(320)},
        {"x0", num(gx)}, {"y0", num(gy)},
        {"x", num(tx)}, {"y", num(ty)},
    }));
    JAGE_CHECK(surf_drag.ok);
    const std::array<float, 3> green_surf = entity_pos(s, green);
    JAGE_CHECK(std::fabs(green_surf[1] - 0.5f) < 0.05f && std::fabs(green_surf[0] - 1.5f) < 0.1f && std::fabs(green_surf[2] - 1.5f) < 0.1f);

    // 5. Vertex snapping in Top orthographic view snaps BlueBox corner onto RedBox corner.
    JAGE_CHECK(s.run("view.snap", obj({{"surface", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("viewport.render", obj({{"width", j::Value(480)}, {"height", j::Value(320)}})).ok);
    s.select({blue});
    float bx = 0, by = 0, bd = 0, rx2 = 0, ry2 = 0, rd2 = 0;
    const float blue_corner[3] = {1.5f, 1.0f, -1.0f};
    const float red_corner[3] = {-0.5f, 1.0f, 0.5f};
    JAGE_CHECK(ed::world_to_view(s.camera, 480.0f, 320.0f, blue_corner, bx, by, bd));
    JAGE_CHECK(ed::world_to_view(s.camera, 480.0f, 320.0f, red_corner, rx2, ry2, rd2));
    const ed::CommandResult vtx_drag = s.run("gizmo.drag", obj({
        {"handle", j::Value("vertex")}, {"width", j::Value(480)}, {"height", j::Value(320)},
        {"x0", num(bx)}, {"y0", num(by)},
        {"x", num(rx2)}, {"y", num(ry2)},
    }));
    JAGE_CHECK(vtx_drag.ok);
    const std::array<float, 3> blue_vtx = entity_pos(s, blue);
    JAGE_CHECK(std::fabs(blue_vtx[0] - 0.0f) < 0.05f && std::fabs(blue_vtx[2] - 0.0f) < 0.05f);

    // 6. Drop to Ground (transform.drop) works identically in Front orthographic view.
    JAGE_CHECK(s.run("view.front").ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(green.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec3_val(0.0, 3.0, 1.5)}})).ok);
    s.select({green});
    const ed::CommandResult drop = s.run("transform.drop");
    JAGE_CHECK(drop.ok);
    const std::array<float, 3> green_dropped = entity_pos(s, green);
    JAGE_CHECK(std::fabs(green_dropped[1] - 0.5f) < 1e-2f);

    // 7. MCP twin exposes and invokes the new camera projection and axis commands.
    ed::McpServer mcp(s);
    const std::string tools_resp = mcp.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    for (const char* name : {"view.projection", "view.axis", "view.front", "view.back", "view.right", "view.left", "view.top", "view.bottom"}) {
        JAGE_CHECK(tools_resp.find(std::string("\"name\":\"") + name + "\"") != std::string::npos);
    }
    const std::string call_resp = mcp.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"view.axis","arguments":{"axis":"top","orthographic":true}}})");
    JAGE_CHECK(call_resp.find("\"result\"") != std::string::npos && s.camera.orthographic && ed::camera_axis(s.camera) == ed::ViewAxis::Top);

    // 8. CLI twin runs view.top cleanly.
    JAGE_CHECK(s.run("scene.save").ok);
    const std::string_view cli_args[] = {"edit", "view.top", "--project", fx.root, "--scene", "main"};
    p::ProcessResult cli;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cli_args, cli) && cli.exit_code == 0);
    JAGE_CHECK(cli.stdout_text.find("\"orthographic\"") != std::string::npos && cli.stdout_text.find("\"axis\": \"top\"") != std::string::npos);
}

JAGE_TEST(ortho_views, retina_stills_capture) {
    const char* out_dir = std::getenv("JAGE_EDITOR_VIEWS_STILLS");
    if (out_dir == nullptr || *out_dir == 0) return;
    if (!jage::test::require_native_backend("orthographic retina stills")) return;

    const SceneFixture fx = make_fixture("stills");
    ed::Session s;
    ed::EditorApp app(s, true);
    std::string error;
    JAGE_CHECK(app.init(error));
    app.set_size(1440, 900);
    app.set_dpi(2.0f);
    JAGE_CHECK(app.open_project(fx.root, error));

    const sc::LocalId plinth = add_box(s, "Plinth", fx.mesh_id, fx.mat_stone, {0.0, 0.25, 0.0}, {4.0, 0.5, 4.0});
    const sc::LocalId tower = add_box(s, "RedTower", fx.mesh_id, fx.mat_red, {-2.5, 1.5, 0.0}, {1.0, 3.0, 1.0});
    const sc::LocalId beacon = add_box(s, "BlueBlock", fx.mesh_id, fx.mat_blue, {2.5, 0.75, -1.5}, {1.2, 1.5, 1.2});
    const sc::LocalId floating = add_box(s, "AmberCrate", fx.mesh_id, fx.mat_amber, {0.0, 2.75, 0.0}, {1.1, 1.1, 1.1});
    const sc::LocalId marker = add_box(s, "GreenPillar", fx.mesh_id, fx.mat_green, {0.0, 1.0, -3.0}, {0.9, 2.0, 0.9});
    add_sun(s);
    (void)plinth;
    (void)beacon;
    (void)marker;

    auto settle = [&]() {
        for (int i = 0; i < 3; ++i) JAGE_CHECK(app.frame(0.016f));
    };

    // 01: Perspective 3/4 view with orientation gizmo and XZ ground grid.
    JAGE_CHECK(s.run("tool.move").ok);
    s.select({tower});
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(6.5)}, {"y", j::Value(4.8)}, {"z", j::Value(7.5)}, {"yaw", j::Value(-0.68)}, {"pitch", j::Value(-0.38)}, {"focus", j::Value(10.0)}, {"orthographic", j::Value(false)}})).ok);
    settle();
    save_still(app, "01-perspective-orientation-gizmo");

    // 02: Numpad 1 Front Orthographic view with XY grid (red X, green Y).
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(1.8)}, {"z", j::Value(10.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"focus", j::Value(10.0)}})).ok);
    JAGE_CHECK(s.run("view.front").ok);
    JAGE_CHECK(s.run("view.camera", obj({{"ortho_size", j::Value(4.2)}})).ok);
    settle();
    save_still(app, "02-ortho-front-xy-grid");

    // 03: Numpad 3 Right Orthographic view with YZ grid (blue Z, green Y).
    JAGE_CHECK(s.run("view.right").ok);
    JAGE_CHECK(s.run("view.camera", obj({{"ortho_size", j::Value(4.2)}})).ok);
    settle();
    save_still(app, "03-ortho-right-yz-grid");

    // 04: Numpad 7 Top Orthographic view with XZ grid (red X, blue Z).
    JAGE_CHECK(s.run("view.top").ok);
    JAGE_CHECK(s.run("view.camera", obj({{"ortho_size", j::Value(5.5)}})).ok);
    settle();
    save_still(app, "04-ortho-top-xz-grid");

    // 05: Angled Isometric Orthographic view after framing (view.focus).
    s.select({floating});
    JAGE_CHECK(s.run("view.camera", obj({{"yaw", j::Value(-0.785)}, {"pitch", j::Value(-0.615)}, {"orthographic", j::Value(true)}})).ok);
    JAGE_CHECK(s.run("view.focus").ok);
    JAGE_CHECK(s.run("view.camera", obj({{"ortho_size", j::Value(4.0)}})).ok);
    settle();
    save_still(app, "05-ortho-isometric-framed");

    // 06: Front Orthographic view after snapping to grid and Drop to Ground (End).
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(1.5)}, {"z", j::Value(10.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"focus", j::Value(10.0)}})).ok);
    JAGE_CHECK(s.run("view.front").ok);
    JAGE_CHECK(s.run("view.camera", obj({{"ortho_size", j::Value(3.8)}})).ok);
    JAGE_CHECK(s.run("view.snap", obj({{"enabled", j::Value(true)}, {"world", j::Value(true)}, {"move", j::Value(0.5)}})).ok);
    s.select({floating});
    JAGE_CHECK(s.run("transform.drop").ok);
    settle();
    save_still(app, "06-ortho-snap-and-drop");
}
