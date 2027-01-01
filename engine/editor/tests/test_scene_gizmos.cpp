#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "gizmo_batches.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/edit_marks.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/timing.hpp"
#include "jage/test/csharp.hpp"
#include "jage/editor/gizmos.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/test/reference.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/scene_gizmos.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace sc = jage::scene;

namespace {

constexpr float kW = 960.0f, kH = 600.0f;

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) {
    j::Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

j::Value num(float v) { return j::Value(static_cast<double>(v)); }

j::Value vec(std::initializer_list<double> values) {
    j::Array a;
    for (const double v : values) a.emplace_back(v);
    return j::Value(std::move(a));
}

template <class A, class B> bool near(A a, B b, double tol = 1e-2) { return std::fabs(static_cast<double>(a) - static_cast<double>(b)) <= tol; }

struct GizmoFixture {
    jage::test::TempDir dir_owner;
    std::string dir;
    ed::Session s;

    explicit GizmoFixture(const char* tag, bool trust = false) : dir_owner(std::string("scene-gizmos-") + tag, false), dir(dir_owner.path()) {
        std::string error;
        s.trust_on_open = trust;
        JAGE_CHECK(sc::Project::create(dir, "Gizmos", error) && s.open_project(dir, error) && s.open_scene("main", error) != nullptr);
        s.autosave_enabled = false;
        JAGE_CHECK(s.run("view.camera", obj({
            {"x", j::Value(0.0)}, {"y", j::Value(3.0)}, {"z", j::Value(9.0)},
            {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.22)}, {"fov", j::Value(55.0)},
        })).ok);
    }

    ~GizmoFixture() { s.close_project(); }

    sc::LocalId add_entity(const char* name, std::initializer_list<double> pos, sc::LocalId parent = {}) {
        j::Object args{{"name", j::Value(name)}};
        if (parent.valid()) args.emplace_back("parent", j::Value(parent.str()));
        JAGE_CHECK(s.run("entity.create", j::Value(std::move(args))).ok);
        const sc::LocalId id = s.primary();
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}})).ok);
        JAGE_CHECK(s.run("property.set", obj({
            {"id", j::Value(id.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec(pos)},
        })).ok);
        return id;
    }

    void set_prop(sc::LocalId id, const char* comp, const char* field, j::Value val) {
        JAGE_CHECK(s.run("property.set", obj({
            {"id", j::Value(id.str())}, {"type", j::Value(comp)}, {"field", j::Value(field)}, {"value", std::move(val)},
        })).ok);
    }

    void add_comp(sc::LocalId id, const char* comp) {
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value(comp)}})).ok);
    }

    void select(sc::LocalId id) {
        JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(id.str())})}})).ok);
    }

    double light_num(sc::LocalId id, const char* field) {
        const sc::Entity* e = s.active()->doc->find(id);
        return e->components.at("Light").find(field)->as_double();
    }

    bool screen(float x, float y, float z, float& sx, float& sy) const {
        const float w[3] = {x, y, z};
        float d = 0.0f;
        return ed::world_to_view(s.camera, kW, kH, w, sx, sy, d);
    }

    std::size_t undo_count() { return s.active()->undo->undo_count(); }
};


// Builds a lit CSG courtyard with lights, camera, audio source, reflection probe, and decal projector.
struct DemoScene {
    sc::LocalId stage, sun, point, spot, cam, audio, probe, decal;
};

DemoScene build_demo_scene(ed::Session& s) {
    DemoScene ids;
    auto run_json = [&](const char* cmd, const char* txt) {
        j::Value v;
        j::ParseError err;
        JAGE_CHECK(j::parse(txt, v, err));
        JAGE_CHECK(s.run(cmd, v).ok);
    };
    run_json("csg.combine.create", R"({"name": "Stage"})");
    ids.stage = s.primary();
    const std::string stage_id = ids.stage.str();
    auto brush = [&](const char* shape, const char* size, const char* pos) {
        const std::string body = std::string(R"({"parent": ")") + stage_id + R"(", "shape": ")" + shape + R"(", "size": )" + size + R"(, "position": )" + pos + "}";
        run_json("csg.brush.create", body.c_str());
    };
    brush("Box", "[14, 0.4, 14]", "[0, -0.2, 0]");
    brush("Box", "[2.8, 0.8, 2.8]", "[0, 0.4, 0]");
    brush("Cylinder", "[1.1, 1.8, 1.1]", "[0, 1.3, 0]");
    brush("Box", "[0.9, 3.2, 0.9]", "[-3.2, 1.6, -2.6]");
    brush("Box", "[0.9, 3.2, 0.9]", "[3.2, 1.6, -2.6]");
    brush("Box", "[7.4, 0.6, 0.9]", "[0, 3.4, -2.6]");
    brush("Wedge", "[1.8, 0.9, 1.6]", "[2.5, 0.45, 1.6]");

    auto make_ent = [&](const char* name, std::initializer_list<double> pos) {
        JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value(name)}})).ok);
        const sc::LocalId id = s.primary();
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec(pos)}})).ok);
        return id;
    };
    auto set = [&](sc::LocalId id, const char* comp, const char* field, j::Value val) {
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value(comp)}, {"field", j::Value(field)}, {"value", std::move(val)}})).ok);
    };
    auto comp = [&](sc::LocalId id, const char* type) {
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value(type)}})).ok);
    };

    ids.sun = make_ent("Key Sun", {-3.8, 4.6, 2.6});
    comp(ids.sun, "Light");
    set(ids.sun, "Light", "kind", j::Value("Directional"));
    set(ids.sun, "Light", "intensity", j::Value(80000.0));
    set(ids.sun, "Light", "color", vec({1.0, 0.95, 0.86, 1.0}));
    set(ids.sun, "Transform", "rotation", vec({-0.38, -0.22, -0.09, 0.89}));

    ids.point = make_ent("Warm Lantern", {-2.1, 2.0, 1.4});
    comp(ids.point, "Light");
    set(ids.point, "Light", "kind", j::Value("Point"));
    set(ids.point, "Light", "range", j::Value(3.0));
    set(ids.point, "Light", "intensity", j::Value(4500.0));
    set(ids.point, "Light", "color", vec({1.0, 0.72, 0.34, 1.0}));

    ids.spot = make_ent("Hero Spot", {2.3, 3.2, 2.2});
    comp(ids.spot, "Light");
    set(ids.spot, "Light", "kind", j::Value("Spot"));
    set(ids.spot, "Light", "range", j::Value(5.6));
    set(ids.spot, "Light", "spot_angle", j::Value(48.0));
    set(ids.spot, "Light", "spot_blend", j::Value(0.35));
    set(ids.spot, "Light", "intensity", j::Value(6500.0));
    set(ids.spot, "Light", "color", vec({0.55, 0.86, 1.0, 1.0}));
    // Aim the spot light from (2.3, 3.2, 2.2) down and left toward the central pedestal.
    set(ids.spot, "Transform", "rotation", vec({-0.30, 0.36, 0.12, 0.87}));

    ids.cam = make_ent("Main Camera", {0.2, 2.0, 5.8});
    comp(ids.cam, "Camera");
    set(ids.cam, "Camera", "fov", j::Value(52.0));
    set(ids.cam, "Camera", "near_plane", j::Value(0.25));
    set(ids.cam, "Camera", "far_plane", j::Value(40.0));
    set(ids.cam, "Transform", "rotation", vec({-0.08, 0.0, 0.0, 0.9968}));

    ids.audio = make_ent("Courtyard Audio", {-4.6, 1.6, 1.1});
    comp(ids.audio, "AudioSource");

    ids.probe = make_ent("Court Probe", {0.0, 2.8, -0.8});
    comp(ids.probe, "ReflectionProbe");

    ids.decal = make_ent("Floor Emblem", {1.9, 1.1, -1.5});
    comp(ids.decal, "DecalProjector");

    return ids;
}

}  // namespace

// Component icons classify all meshless components, pick at screen-pixel size, and switch off cleanly from one gate.
JAGE_TEST(scene_gizmos, component_icons_classify_pick_and_toggle_cleanly) {
    GizmoFixture f("icons");
    const sc::LocalId sun = f.add_entity("Sun", {-3.0, 2.0, 0.0});
    f.add_comp(sun, "Light");
    f.set_prop(sun, "Light", "kind", j::Value("Directional"));

    const sc::LocalId bulb = f.add_entity("Bulb", {-1.0, 2.0, 0.0});
    f.add_comp(bulb, "Light");
    f.set_prop(bulb, "Light", "kind", j::Value("Point"));

    const sc::LocalId spot = f.add_entity("Spot", {1.0, 2.0, 0.0});
    f.add_comp(spot, "Light");
    f.set_prop(spot, "Light", "kind", j::Value("Spot"));

    const sc::LocalId cam = f.add_entity("MainCam", {3.0, 2.0, 0.0});
    f.add_comp(cam, "Camera");

    const sc::LocalId audio = f.add_entity("Audio", {-2.0, 0.5, 0.0});
    f.add_comp(audio, "AudioSource");

    const sc::LocalId probe = f.add_entity("Probe", {0.0, 0.5, 0.0});
    f.add_comp(probe, "ReflectionProbe");

    const sc::LocalId decal = f.add_entity("Decal", {2.0, 0.5, 0.0});
    f.add_comp(decal, "DecalProjector");

    const sc::Document& doc = *f.s.active()->doc;
    JAGE_CHECK(ed::scene_gizmo_icon_kind(*doc.find(sun)) == ed::ComponentIconKind::LightDirectional);
    JAGE_CHECK(ed::scene_gizmo_icon_kind(*doc.find(bulb)) == ed::ComponentIconKind::LightPoint);
    JAGE_CHECK(ed::scene_gizmo_icon_kind(*doc.find(spot)) == ed::ComponentIconKind::LightSpot);
    JAGE_CHECK(ed::scene_gizmo_icon_kind(*doc.find(cam)) == ed::ComponentIconKind::Camera);
    JAGE_CHECK(ed::scene_gizmo_icon_kind(*doc.find(audio)) == ed::ComponentIconKind::Audio);
    JAGE_CHECK(ed::scene_gizmo_icon_kind(*doc.find(probe)) == ed::ComponentIconKind::ReflectionProbe);
    JAGE_CHECK(ed::scene_gizmo_icon_kind(*doc.find(decal)) == ed::ComponentIconKind::DecalProjector);

    // Picking a component icon selects the entity.
    float sx = 0, sy = 0;
    JAGE_CHECK(f.screen(-1.0f, 2.0f, 0.0f, sx, sy));
    const std::vector<sc::LocalId> hit_bulb = ed::pick_markers(f.s, kW, kH, sx + 5.0f, sy - 4.0f, 0, 0, 10.0f);
    JAGE_CHECK(!hit_bulb.empty() && hit_bulb.front() == bulb);

    JAGE_CHECK(f.screen(-2.0f, 0.5f, 0.0f, sx, sy));
    const std::vector<sc::LocalId> hit_audio = ed::pick_markers(f.s, kW, kH, sx, sy, 0, 0, 10.0f);
    JAGE_CHECK(!hit_audio.empty() && hit_audio.front() == audio);

    // Painting with icons enabled produces geometry; toggling gizmo.icons off hides icons and disables marker picking.
    jage::ui::DrawList dl_on;
    ed::paint_scene_gizmos(f.s, dl_on, jage::ui::Rect{0, 0, kW, kH});
    JAGE_CHECK(dl_on.triangle_count() > 100);

    const ed::CommandResult off = f.s.run("gizmo.icons", obj({{"enabled", j::Value(false)}}));
    JAGE_CHECK(off.ok && !off.value.find("enabled")->as_bool() && !ed::scene_gizmo_icons_visible(f.s));
    JAGE_CHECK(ed::pick_markers(f.s, kW, kH, sx, sy, 0, 0, 10.0f).empty());

    // Deselected with icons off paints zero gizmo geometry.
    JAGE_CHECK(f.s.run("selection.clear").ok);
    jage::ui::DrawList dl_off;
    ed::paint_scene_gizmos(f.s, dl_off, jage::ui::Rect{0, 0, kW, kH});
    JAGE_CHECK(dl_off.triangle_count() == 0);

    const ed::CommandResult on = f.s.run("gizmo.icons", obj({{"enabled", j::Value(true)}}));
    JAGE_CHECK(on.ok && on.value.find("enabled")->as_bool() && ed::scene_gizmo_icons_visible(f.s));
}

JAGE_TEST(scene_gizmos, the_sky_and_its_sun_share_a_compass_only_at_a_real_place) {
    GizmoFixture f("sun-compass");
    const sc::LocalId sun = f.add_entity("Sun", {0.0, 0.0, 0.0});
    f.add_comp(sun, "Light");
    f.set_prop(sun, "Light", "kind", j::Value("Directional"));
    const auto result = f.s.run("sky.set", obj({{"sun", j::Value(sun.str())}, {"latitude", j::Value(47.3)}}));
    JAGE_CHECK(result.ok);
    const auto sky = sc::LocalId::parse(result.value.find("id")->as_string());
    JAGE_CHECK(f.s.run("gizmo.icons", obj({{"enabled", j::Value(false)}})).ok);
    const auto compass = [&](sc::LocalId id) {
        f.select(id);
        const auto listed = f.s.run("gizmo.list", obj({{"entity", j::Value(id.str())}}));
        JAGE_CHECK(listed.ok);
        std::string marks;
        if (listed.ok) for (const auto& item : listed.value.find("primitives")->as_array())
            if (const auto* text = item.find("text")) marks += text->as_string();
        return marks;
    };
    JAGE_CHECK(compass(sun).empty() && compass(sky).empty());
    const auto placed = f.s.run("sky.set", obj({{"sun_by_location", j::Value(true)}, {"north_degrees", j::Value(45.0)}}));
    JAGE_CHECK(placed.ok && placed.value.find("sun")->as_string() == sun.str());
    JAGE_CHECK(compass(sun) == "NE" && compass(sky) == "NE");
    JAGE_CHECK(f.s.run("sky.set", obj({{"sun_by_location", j::Value(false)}})).ok && compass(sun).empty());
}

// Point and Spot light handles pick accurately, drag range/angle/blend smoothly, and collapse into one undo step per drag.
JAGE_TEST(scene_gizmos, light_gizmo_handles_drag_range_and_spot_cone_in_one_undo_step) {
    GizmoFixture f("light-handles");
    JAGE_CHECK(f.s.run("view.camera", obj({
        {"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"z", j::Value(10.0)},
        {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"fov", j::Value(50.0)},
    })).ok);

    // 1. Point light range handle drag via pointer helpers -> single undo step.
    const sc::LocalId point = f.add_entity("PointLamp", {0.0, 0.0, 0.0});
    f.add_comp(point, "Light");
    f.set_prop(point, "Light", "kind", j::Value("Point"));
    f.set_prop(point, "Light", "range", j::Value(2.5));
    f.select(point);

    float hx = 0, hy = 0, tx1 = 0, ty1 = 0, tx2 = 0, ty2 = 0;
    JAGE_CHECK(f.screen(2.5f, 0.0f, 0.0f, hx, hy));
    const jage::ui::Rect vr{0, 0, kW, kH};
    JAGE_CHECK(ed::pick_light_gizmo_handle(f.s, vr, hx, hy) == ed::LightGizmoHandle::PointRangePosX);

    const std::size_t before_point = f.undo_count();
    JAGE_CHECK(ed::scene_gizmo_pointer_down(f.s, vr, hx, hy) && ed::scene_gizmo_dragging(f.s));
    JAGE_CHECK(f.screen(3.5f, 0.0f, 0.0f, tx1, ty1));
    JAGE_CHECK(f.screen(4.8f, 0.0f, 0.0f, tx2, ty2));
    JAGE_CHECK(ed::scene_gizmo_pointer_drag(f.s, vr, tx1, ty1));
    JAGE_CHECK(ed::scene_gizmo_pointer_drag(f.s, vr, tx2, ty2));
    JAGE_CHECK(ed::scene_gizmo_pointer_up(f.s) && !ed::scene_gizmo_dragging(f.s));
    JAGE_CHECK(near(f.light_num(point, "range"), 4.8, 0.15));
    JAGE_CHECK(f.undo_count() == before_point + 1);
    JAGE_CHECK(f.s.run("edit.undo").ok && near(f.light_num(point, "range"), 2.5, 1e-3));

    // 2. Spot light rotated +90 deg about Y so its -Z forward axis points along +X (clear side-profile view).
    const sc::LocalId spot = f.add_entity("SpotLamp", {-2.0, 0.0, 0.0});
    f.add_comp(spot, "Light");
    f.set_prop(spot, "Light", "kind", j::Value("Spot"));
    f.set_prop(spot, "Light", "range", j::Value(4.0));
    f.set_prop(spot, "Light", "spot_angle", j::Value(50.0));
    f.set_prop(spot, "Light", "spot_blend", j::Value(0.3));
    // Rotation -90 deg about Y maps local -Z (0,0,-1) to world +X (1,0,0).
    const double s45 = std::sin(-3.14159265358979323846 / 4.0);
    const double c45 = std::cos(-3.14159265358979323846 / 4.0);
    f.set_prop(spot, "Transform", "rotation", vec({0.0, s45, 0.0, c45}));
    f.select(spot);

    // Pick & drag SpotRange tip at (-2 + 4, 0, 0) = (2, 0, 0).
    JAGE_CHECK(f.screen(2.0f, 0.0f, 0.0f, hx, hy));
    const ed::CommandResult pick_r = f.s.run("gizmo.light.pick", obj({
        {"x", num(hx)}, {"y", num(hy)}, {"width", num(kW)}, {"height", num(kH)},
    }));
    JAGE_CHECK(pick_r.ok && pick_r.value.find("handle")->as_string() == "spot-range");

    // Pick & drag SpotAngle+Y outer rim handle: along +X by range*cos(25deg), along +Y by range*sin(25deg).
    const float half_rad = 25.0f * 3.14159265f / 180.0f;
    const float rim_x = -2.0f + 4.0f * std::cos(half_rad);
    const float rim_y = 4.0f * std::sin(half_rad);
    JAGE_CHECK(f.screen(rim_x, rim_y, 0.0f, hx, hy));
    JAGE_CHECK(ed::pick_light_gizmo_handle(f.s, vr, hx, hy) == ed::LightGizmoHandle::SpotAnglePosY);

    // Drag outer angle wider to ~70 deg (half = 35 deg) in two merged command updates -> one undo step!
    const std::size_t before_angle = f.undo_count();
    float ax1 = 0, ay1 = 0, ax2 = 0, ay2 = 0;
    JAGE_CHECK(f.screen(rim_x, 4.0f * std::sin(30.0f * 3.14159265f / 180.0f), 0.0f, ax1, ay1));
    JAGE_CHECK(f.screen(-2.0f + 4.0f * std::cos(35.0f * 3.14159265f / 180.0f), 4.0f * std::sin(35.0f * 3.14159265f / 180.0f), 0.0f, ax2, ay2));
    JAGE_CHECK(f.s.run("gizmo.light.drag", obj({
        {"x0", num(hx)}, {"y0", num(hy)}, {"x", num(ax1)}, {"y", num(ay1)},
        {"width", num(kW)}, {"height", num(kH)}, {"merge", j::Value(false)},
    })).ok);
    JAGE_CHECK(f.s.run("gizmo.light.drag", obj({
        {"handle", j::Value("spot-angle+y")}, {"x", num(ax2)}, {"y", num(ay2)},
        {"width", num(kW)}, {"height", num(kH)}, {"merge", j::Value(true)},
    })).ok);
    JAGE_CHECK(near(f.light_num(spot, "spot_angle"), 70.0, 2.0));
    JAGE_CHECK(f.undo_count() == before_angle + 1);
    JAGE_CHECK(f.s.run("edit.undo").ok && near(f.light_num(spot, "spot_angle"), 50.0, 1e-2));

    // Drag SpotInner+Y handle to change spot_blend cleanly.
    const float half_inner = half_rad * (1.0f - 0.3f);
    JAGE_CHECK(f.screen(-2.0f + 4.0f * std::cos(half_inner), 4.0f * std::sin(half_inner), 0.0f, hx, hy));
    JAGE_CHECK(ed::pick_light_gizmo_handle(f.s, vr, hx, hy) == ed::LightGizmoHandle::SpotInnerPosY);
    float bx = 0, by = 0;
    const float target_inner = half_rad * 0.4f;  // spot_blend = 0.6
    JAGE_CHECK(f.screen(-2.0f + 4.0f * std::cos(target_inner), 4.0f * std::sin(target_inner), 0.0f, bx, by));
    JAGE_CHECK(f.s.run("gizmo.light.drag", obj({
        {"handle", j::Value("spot-inner+y")}, {"x", num(bx)}, {"y", num(by)},
        {"width", num(kW)}, {"height", num(kH)},
    })).ok);
    JAGE_CHECK(near(f.light_num(spot, "spot_blend"), 0.6, 0.05));

    // Wrong-kind handle and removed Area light handle must be refused (MUST 3 + SHOULD 4).
    f.select(point);
    JAGE_CHECK(!f.s.run("gizmo.light.drag", obj({
        {"handle", j::Value("spot-angle+x")}, {"x", num(hx)}, {"y", num(hy)}, {"width", num(kW)}, {"height", num(kH)},
    })).ok);
    JAGE_CHECK(!f.s.run("gizmo.light.drag", obj({
        {"handle", j::Value("area-width+x")}, {"x", num(hx)}, {"y", num(hy)}, {"width", num(kW)}, {"height", num(kH)},
    })).ok);

    // Orthographic Scene view: world_to_view projection picks and drags handles accurately (MUST 2).
    JAGE_CHECK(f.s.run("view.front").ok);
    JAGE_CHECK(f.s.camera.orthographic);
    f.s.camera.ortho_size = 6.0f;
    float ohx = 0, ohy = 0, otx = 0, oty = 0;
    JAGE_CHECK(f.screen(2.5f, 0.0f, 0.0f, ohx, ohy));
    JAGE_CHECK(ed::pick_light_gizmo_handle(f.s, vr, ohx, ohy) == ed::LightGizmoHandle::PointRangePosX);
    JAGE_CHECK(f.screen(4.2f, 0.0f, 0.0f, otx, oty));
    JAGE_CHECK(f.s.run("gizmo.light.drag", obj({
        {"x0", num(ohx)}, {"y0", num(ohy)}, {"x", num(otx)}, {"y", num(oty)},
        {"width", num(kW)}, {"height", num(kH)},
    })).ok);
    JAGE_CHECK(near(f.light_num(point, "range"), 4.2, 0.15));
}

// The canvas: a drag starts past a click's jitter, the transform gizmo goes first, and a window that loses the focus ends the drag.
JAGE_TEST(scene_gizmos, a_light_drag_on_the_canvas_ends_with_its_press_and_leaves_the_gizmo_first) {
    const jage::test::TempDir dir("scene-gizmos-canvas", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(dir.path(), "GizmoCanvas", error));
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    if (!app.init(error) || !app.open_project(dir.path(), error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
    app.set_size(1280, 800);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"z", j::Value(10.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"fov", j::Value(50.0)}})).ok);
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Lamp")}})).ok);
    const sc::LocalId lamp = s.primary();
    const j::Value id(lamp.str());
    if (!s.active()->doc->find(lamp)->components.contains("Transform")) JAGE_CHECK(s.run("component.add", obj({{"id", id}, {"type", j::Value("Transform")}})).ok);
    JAGE_CHECK(s.run("component.add", obj({{"id", id}, {"type", j::Value("Light")}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", id}, {"type", j::Value("Light")}, {"field", j::Value("kind")}, {"value", j::Value("Point")}})).ok);
    const auto set_range = [&](double v) { JAGE_CHECK(s.run("property.set", obj({{"id", id}, {"type", j::Value("Light")}, {"field", j::Value("range")}, {"value", j::Value(v)}})).ok); };
    const auto range = [&] { return s.active()->doc->find(lamp)->components.at("Light").find("range")->as_double(); };
    set_range(2.5);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{id})}})).ok);
    s.tool = "select";
    JAGE_CHECK(app.frame(0.016f) && app.frame(0.016f));
    const auto canvas = [&] { return app.main_window().doc->root().find("viewport-canvas"); };
    JAGE_CHECK(canvas() != nullptr);
    if (canvas() == nullptr) return;
    const auto at = [&](float x, float& px, float& py) {
        const jage::ui::Rect r = canvas()->box().world;
        const float w[3] = {x, 0, 0};
        float d = 0;
        JAGE_CHECK(ed::world_to_view(s.camera, r.width, r.height, w, px, py, d));
        px += r.x; py += r.y;
    };
    const auto send = [&](const char* kind, float x, float y, int button = 1) { jage::ui::Element* c = canvas(); c->on_pointer(*c, jage::ui::PointerEventRef{kind, x, y, button, 0, 0, false, false, false}); };
    float hx = 0, hy = 0, fx = 0, fy = 0;
    at(2.5f, hx, hy);
    at(4.0f, fx, fy);

    // a click with a pixel of jitter changes nothing and adds no undo step
    const std::size_t steps = s.active()->undo->undo_count();
    send("down", hx, hy);
    JAGE_CHECK(ed::scene_gizmo_dragging(s));
    send("move", hx + 1, hy);
    send("up", hx + 1, hy);
    JAGE_CHECK(range() == 2.5 && s.active()->undo->undo_count() == steps && !ed::scene_gizmo_dragging(s));

    // the right button during the drag neither looks around nor ends it
    send("down", hx, hy);
    send("move", fx, fy);
    JAGE_CHECK(near(range(), 4.0, 0.1));
    send("down", fx, fy, 2);
    JAGE_CHECK(!ed::scene_view(s).fly.active && ed::scene_gizmo_dragging(s));
    send("up", fx, fy, 2);
    JAGE_CHECK(ed::scene_gizmo_dragging(s));

    // Escape takes the drag back whole and keeps the selection
    JAGE_CHECK(ed::scene_view(s).drag_held);
    send("escape", 0, 0, 0);
    JAGE_CHECK(!ed::scene_gizmo_dragging(s) && !ed::scene_view(s).drag_held && range() == 2.5 && s.primary() == lamp);
    send("down", hx, hy);
    send("move", fx, fy);
    JAGE_CHECK(near(range(), 4.0, 0.1));

    // the focus goes: the drag is over, and the next one is a marquee
    send("cancel", fx, fy);
    JAGE_CHECK(!ed::scene_gizmo_dragging(s));
    const double kept = range();
    const std::size_t after = s.active()->undo->undo_count();
    const jage::ui::Rect r = canvas()->box().world;
    send("down", r.x + 30, r.y + r.height - 60);
    send("move", r.x + 90, r.y + r.height - 100);
    JAGE_CHECK(range() == kept && s.active()->undo->undo_count() == after && !ed::scene_gizmo_dragging(s));
    send("cancel", r.x + 90, r.y + r.height - 100);

    // a light whose handle stands on the move gizmo's arrow leaves the press to the gizmo; the hand tool drags no light
    s.tool = "move";
    float ox = 0, oy = 0;
    at(0.0f, ox, oy);
    set_range(1.0);
    float gx = 0, gy = 0;
    at(1.0f, gx, gy);
    const auto handle_at = [&](float x, float y) {
        const ed::CommandResult h = s.run("gizmo.pick", obj({{"x", num(x - r.x)}, {"y", num(y - r.y)}, {"width", num(r.width)}, {"height", num(r.height)}}));
        return h.ok && h.value.find("handle") != nullptr ? h.value.find("handle")->as_string() : std::string();
    };
    JAGE_CHECK(handle_at(gx, gy) == "move-x" && ed::pick_light_gizmo_handle(s, r, gx, gy) == ed::LightGizmoHandle::PointRangePosX);
    send("down", gx, gy);
    JAGE_CHECK(!ed::scene_gizmo_dragging(s));
    send("cancel", gx, gy);
    s.tool = "hand";
    send("down", gx, gy);
    JAGE_CHECK(!ed::scene_gizmo_dragging(s));
    send("cancel", gx, gy);
}

// The switches are the person's: they come back with the editor's state, and overlays off take the preview along.
JAGE_TEST(scene_gizmos, icon_and_preview_switches_are_stored_and_follow_the_overlays) {
    GizmoFixture f("switches");
    const sc::LocalId cam = f.add_entity("Cam", {0.0, 1.0, 0.0});
    f.add_comp(cam, "Camera");
    f.select(cam);
    JAGE_CHECK(ed::camera_preview_active(f.s));
    JAGE_CHECK(f.s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok && !ed::camera_preview_active(f.s));
    JAGE_CHECK(f.s.run("view.overlays", obj({{"enabled", j::Value(true)}})).ok && ed::camera_preview_active(f.s));
    JAGE_CHECK(f.s.run("gizmo.icons", obj({{"enabled", j::Value(false)}})).ok && f.s.run("camera.preview", obj({{"enabled", j::Value(false)}})).ok);
    std::string error;
    JAGE_CHECK(f.s.save_preferences(error));
    ed::set_scene_gizmo_icons_visible(f.s, true);
    ed::set_camera_preview_visible(f.s, true);
    JAGE_CHECK(f.s.load_preferences() && !ed::scene_gizmo_icons_visible(f.s) && !ed::camera_preview_visible(f.s));
}

// MCP, View menu, schema camera extraction (layers/msaa), and absence of duplicate camera.align_* commands.
JAGE_TEST(scene_gizmos, camera_preview_controls_menus_and_mcp) {
    GizmoFixture f("camera-preview-meta");
    const sc::LocalId cam = f.add_entity("CineCam", {2.0, 1.0, -1.0});
    f.add_comp(cam, "Camera");
    f.set_prop(cam, "Camera", "fov", j::Value(38.0));
    f.set_prop(cam, "Camera", "layers", j::Value(static_cast<std::int64_t>(0x5)));
    f.select(cam);

    // Extracted camera preserves schema fields such as layers (SHOULD 2).
    jage::renderer::ExtractedCamera extracted{};
    std::uint64_t key = 0;
    JAGE_CHECK(ed::extract_selected_camera(f.s, extracted, key));
    JAGE_CHECK(extracted.valid && near(extracted.camera.fov, 38.0, 1e-3) && extracted.camera.layers == 0x5u);

    // Duplicate camera.align_* commands are dropped in favour of transform.align_to_view and view.to_selection (MUST 1).
    JAGE_CHECK(ed::find_editor_command("camera.align_with_view") == nullptr);
    JAGE_CHECK(ed::find_editor_command("camera.align_view_to_selected") == nullptr);
    JAGE_CHECK(ed::find_editor_command("transform.align_to_view") != nullptr);
    JAGE_CHECK(ed::find_editor_command("view.to_selection") != nullptr);

    // MCP channel classes and tools/list cover the 4 gizmo/preview commands.
    ed::McpServer mcp(f.s);
    const std::string list = mcp.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    for (const char* name : {"gizmo.icons", "gizmo.light.pick", "gizmo.light.drag", "camera.preview"}) {
        JAGE_CHECK(ed::channel_class(name) == ed::ChannelClass::Open);
        JAGE_CHECK(list.find(std::string("\"name\":\"") + name + "\"") != std::string::npos);
    }

    // View menu exposes the toggles and reflects checked state.
    ed::DockLayout layout;
    const std::vector<jage::ui::MenuItem> view_rows = ed::menu_items(f.s, layout, "View", {});
    auto has_row = [](const std::vector<jage::ui::MenuItem>& rows, const char* label) {
        return std::ranges::any_of(rows, [&](const jage::ui::MenuItem& r) { return r.text == label; });
    };
    auto checked_row = [](const std::vector<jage::ui::MenuItem>& rows, const char* label) {
        const auto it = std::ranges::find_if(rows, [&](const jage::ui::MenuItem& r) { return r.text == label; });
        return it != rows.end() && it->checked;
    };
    JAGE_CHECK(has_row(view_rows, "Scene Component Icons") && has_row(view_rows, "Camera Preview"));
    JAGE_CHECK(checked_row(view_rows, "Scene Component Icons") && checked_row(view_rows, "Camera Preview"));
}

// Selected camera draws its frustum and renders a live non-blank PiP preview in the Scene view.
JAGE_TEST(scene_gizmos, selected_camera_renders_live_pip_preview) {
    const jage::test::TempDir root_dir("scene-gizmos-pip", false);
    const std::string& root = root_dir.path();
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "GizmosPreview", error));

    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    if (!app.init(error)) {
        std::printf("    init: %s\n", error.c_str());
        JAGE_CHECK(false);
        return;
    }

    app.set_size(960, 600);
    app.set_dpi(1.0f);
    JAGE_CHECK(app.open_project(root, error));

    const DemoScene demo = build_demo_scene(s);
    JAGE_CHECK(s.run("view.camera", obj({
        {"x", j::Value(5.6)}, {"y", j::Value(4.4)}, {"z", j::Value(9.6)},
        {"yaw", j::Value(-0.46)}, {"pitch", j::Value(-0.30)}, {"fov", j::Value(52.0)},
    })).ok);

    // 1. Unselected overview: no camera preview card shown.
    JAGE_CHECK(s.run("selection.clear").ok);
    JAGE_CHECK(app.frame(0.016f) && app.frame(0.016f));
    jage::ui::Document& doc = *app.main_window().doc;
    JAGE_CHECK(doc.root().find("viewport-camera-preview") == nullptr);

    // 4. Select Main Camera -> frustum draws, PiP preview card mounts with Align buttons.
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(demo.cam.str())})}})).ok);
    JAGE_CHECK(app.frame(0.016f) && app.frame(0.016f));
    JAGE_CHECK(doc.root().find("viewport-camera-preview") != nullptr);
    JAGE_CHECK(doc.root().find("camera-align-with-view") != nullptr);
    JAGE_CHECK(doc.root().find("camera-align-view-to-selected") != nullptr);

    // Camera frustum wireframe paints non-empty geometry.
    jage::ui::DrawList cam_dl;
    ed::paint_scene_gizmos(s, cam_dl, jage::ui::Rect{0, 0, kW, kH});
    JAGE_CHECK(cam_dl.triangle_count() > 50);

    // On a native GPU backend, verify live rendered PiP preview pixels are non-blank and react to camera rotation.
    if (jage::test::require_native_backend("live camera preview render")) {
        std::vector<std::uint8_t> preview_a;
        std::uint32_t pw = 0, ph = 0;
        JAGE_CHECK(ed::scene_view(s).read_camera_preview(preview_a, pw, ph, error));
        if (!error.empty()) std::printf("    read_camera_preview: %s\n", error.c_str());
        JAGE_CHECK(pw == ed::kCameraPreviewWidth && ph == ed::kCameraPreviewHeight);
        JAGE_CHECK(preview_a.size() == static_cast<std::size_t>(pw) * ph * 4);

        // Verify non-blank pixel diversity (sky + lit greybox geometry).
        std::uint8_t min_l = 255, max_l = 0;
        for (std::size_t i = 0; i < preview_a.size(); i += 16) {
            const std::uint8_t l = static_cast<std::uint8_t>((preview_a[i] + preview_a[i + 1] + preview_a[i + 2]) / 3);
            min_l = std::min(min_l, l);
            max_l = std::max(max_l, l);
        }
        std::printf("    camera preview luminance range: %u..%u\n", static_cast<unsigned>(min_l), static_cast<unsigned>(max_l));
        JAGE_CHECK(max_l - min_l >= 24);

        // The view's own camera leaves the preview alone; hiding an object the camera sees draws it again.
        ed::SceneView& view = ed::scene_view(s);
        for (int i = 0; i < 600 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
        const std::uint64_t drawn = view.camera_preview_renders();
        JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(6.6)}, {"y", j::Value(4.4)}, {"z", j::Value(9.6)}})).ok && view.render_now(error));
        JAGE_CHECK(view.camera_preview_renders() == drawn);
        JAGE_CHECK(s.run("view.hide", obj({{"ids", j::Value(j::Array{j::Value(demo.stage.str())})}, {"on", j::Value(true)}})).ok);
        std::vector<std::uint8_t> hidden;
        JAGE_CHECK(view.read_camera_preview(hidden, pw, ph, error) && view.camera_preview_renders() > drawn && hidden != preview_a);
        JAGE_CHECK(s.run("view.hide", obj({{"ids", j::Value(j::Array{j::Value(demo.stage.str())})}, {"on", j::Value(false)}})).ok);

        // Rotate the camera away from the stage -> rendered PiP preview pixels must change visibly.
        JAGE_CHECK(s.run("property.set", obj({
            {"id", j::Value(demo.cam.str())}, {"type", j::Value("Transform")},
            {"field", j::Value("rotation")}, {"value", vec({0.0, 0.7071, 0.0, 0.7071})},
        })).ok);
        JAGE_CHECK(app.frame(0.016f));
        std::vector<std::uint8_t> preview_b;
        JAGE_CHECK(ed::scene_view(s).read_camera_preview(preview_b, pw, ph, error));
        std::size_t diff_px = 0;
        for (std::size_t i = 0; i < preview_a.size(); i += 4) {
            const int dr = std::abs(static_cast<int>(preview_a[i]) - static_cast<int>(preview_b[i]));
            const int dg = std::abs(static_cast<int>(preview_a[i + 1]) - static_cast<int>(preview_b[i + 1]));
            const int db = std::abs(static_cast<int>(preview_a[i + 2]) - static_cast<int>(preview_b[i + 2]));
            if (dr + dg + db > 15) ++diff_px;
        }
        std::printf("    camera rotation changed %zu / %u preview pixels\n", diff_px, pw * ph);
        JAGE_CHECK(diff_px > static_cast<std::size_t>(pw) * ph / 20);
    }

    // Toggling camera.preview off removes the PiP card cleanly.
    JAGE_CHECK(s.run("camera.preview", obj({{"enabled", j::Value(false)}})).ok);
    JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(doc.root().find("viewport-camera-preview") == nullptr);
}

// Bug: a press on the card reached the canvas first, picked the empty ground and took the selection from the button
JAGE_TEST(scene_gizmos, the_buttons_of_the_camera_preview_act_on_the_selected_camera) {
    const jage::test::TempDir root_dir("scene-gizmos-pip-press", false);
    std::string error;
    JAGE_CHECK(sc::Project::create(root_dir.path(), "GizmosPress", error));
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    if (!app.init(error)) { std::printf("    init: %s\n", error.c_str()); JAGE_CHECK(false); return; }
    app.set_size(960, 600);
    app.set_dpi(1.0f);
    JAGE_CHECK(app.open_project(root_dir.path(), error));
    const ed::CommandResult made = s.run("object.create", obj({{"kind", j::Value("camera")}, {"position", vec({4.0, 1.0, 2.0})}}));
    JAGE_CHECK(made.ok);
    const sc::LocalId cam = s.primary();
    const auto x = [&] {
        const sc::Entity* e = s.active()->doc->find(cam);
        return e != nullptr && e->components.contains("Transform") ? e->components.find("Transform")->second.find("position")->as_array()[0].as_double() : -99.0;
    };
    const auto view_at = [&](double to) { return s.run("view.camera", obj({{"x", j::Value(to)}, {"y", j::Value(3.0)}, {"z", j::Value(9.0)}, {"yaw", j::Value(0.3)}, {"pitch", j::Value(0.4)}})).ok; };
    // the view looks up into the empty sky: what lies behind the card is nothing
    const auto press = [&](const char* name) {
        JAGE_CHECK(app.frame(0.016f) && app.frame(0.016f));
        jage::ui::Document& doc = *app.main_window().doc;
        const jage::ui::Element* e = doc.root().find(name);
        JAGE_CHECK(e != nullptr);
        if (e == nullptr) return;
        const jage::ui::Rect r = e->box().world;
        jage::ui::PointerEvent ev;
        ev.x = r.x + r.width * 0.5f;
        ev.y = r.y + r.height * 0.5f;
        ev.button = jage::ui::PointerButton::Left;
        doc.pointer_move(ev);
        doc.pointer_down(ev);
        doc.pointer_up(ev);
        JAGE_CHECK(app.frame(0.016f));
    };
    JAGE_CHECK(near(x(), 4.0) && view_at(-7.0));
    press("viewport-camera-preview-title");
    JAGE_CHECK(s.primary() == cam && near(x(), 4.0));
    press("camera-align-with-view");
    JAGE_CHECK(s.primary() == cam && near(x(), -7.0));
    JAGE_CHECK(s.run("edit.undo").ok && near(x(), 4.0));
    press("camera-align-view-to-selected");
    JAGE_CHECK(s.primary() == cam && near(s.camera.x, 4.0));
    press("viewport-camera-preview-close");
    JAGE_CHECK(s.primary() == cam && !ed::camera_preview_visible(s) && app.frame(0.016f) && app.main_window().doc->root().find("viewport-camera-preview") == nullptr);
}

JAGE_TEST(scene_gizmos, a_drawer_counts_overflow_and_writes_shapes_and_text_into_the_given_storage) {
    ed::GizmoPrimitive small[1];
    ed::GizmoWriter w{small, nullptr, 1};
    w.row = 2;
    w.width = 1.5f;
    w.pickable = 1;
    w.box({}, {1, 2, 3});
    w.label({}, "lamp");
    JAGE_CHECK(!w.fits() && w.count == 13 && w.used == 4);
    JAGE_CHECK(small[0].row == 2 && small[0].width == 1.5f && small[0].pickable == 1 && small[0].b.x == 1);
    std::vector<ed::GizmoPrimitive> shapes(4096);
    char text[4];
    w = {shapes.data(), text, 4096, 4};
    w.label({}, "lamp");
    w.icon({}, ed::GizmoIcon::Camera);
    JAGE_CHECK(shapes[0].size == 4 && std::string_view(text, 4) == "lamp" && shapes[1].first == 4);
    const ed::GizmoWriter::Point corners[8] = {};
    for (const auto fill : {ed::GizmoFill::Wire, ed::GizmoFill::Solid}) {
        w.count = 0;
        w.box({}, {1, 2, 3}, fill);
        w.frustum(corners, fill);
        JAGE_CHECK(w.count == 24);
        w.sphere({}, 1, fill);
        w.capsule({}, {0, 1, 0}, 1, fill);
        w.cylinder({}, {1, 0, 0}, 1, fill);
        w.cone({}, {0, 0, 1}, 1, fill);
        w.arc({}, {0, 1, 0}, {0, 0, 1}, 0, 1, fill);
        JAGE_CHECK(w.mesh(corners, std::array<std::uint32_t, 3>{0, 1, 2}, fill));
        const auto count = w.count;
        JAGE_CHECK(w.fits() && count > 200 && !w.mesh(corners, std::array<std::uint32_t, 3>{0, 1, 8}, fill) && w.count == count);
        for (std::size_t i = 0; i < count; ++i)
            JAGE_CHECK(shapes[i].kind == (fill == ed::GizmoFill::Wire ? ed::GizmoKind::Line : ed::GizmoKind::Triangle));
    }
}

namespace {
void draw_meter(const ed::GizmoChunk& chunk, ed::GizmoWriter& w) {
    if (chunk.stride != sizeof(jage::renderer::Light)) return;
    const auto* lights = static_cast<const jage::renderer::Light*>(chunk.components);
    for (std::uint32_t i = 0; i < chunk.count; ++i) {
        if (lights[i].range != 12.375f || !(chunk.flags[i] & ed::GizmoVisible)) continue;
        w.row = i;
        w.pickable = 1;
        w.width = 3;
        w.rgba = 0xff4090ff;
        w.line({-1, 0, 0}, {1, 0, 0});
        w.triangle({1, -0.2f, 0}, {1.25f, 0, 0}, {1, 0.2f, 0});
        w.label({0, 0.3f, 0}, "Length");
    }
}
constexpr ed::GizmoDrawer meter_drawers[] = {{"Meter", "Light", &draw_meter, 15}};
}  // namespace

JAGE_TEST(scene_gizmos, list_and_native_drawers_share_the_mirror_and_only_rebuild_changed_chunks) {
    GizmoFixture f("list");
    JAGE_CHECK(!ed::set_gizmo_drawers(f.s, meter_drawers, ed::kGizmoLayout ^ 1));
    JAGE_CHECK(ed::set_gizmo_drawers(f.s, meter_drawers));
    const auto lamp = f.add_entity("Meter", {0, 0, 0});
    f.add_comp(lamp, "Light");
    f.set_prop(lamp, "Light", "range", num(12.375f));
    JAGE_CHECK(f.s.run("selection.clear").ok);
    const auto list = [&] {
        auto result = f.s.run("gizmo.list", obj({{"entity", j::Value(lamp.str())}, {"type", j::Value("Light")}, {"scene", j::Value("main")}}));
        JAGE_CHECK(result.ok && result.value.find("primitives"));
        j::Array own;
        if (result.ok) for (const auto& item : result.value.find("primitives")->as_array())
            if (item.find("drawer")->as_string() == "Meter") own.push_back(item);
        return own;
    };
    const auto first = list();
    JAGE_CHECK(first.size() == 3);
    if (first.size() != 3) return;
    JAGE_CHECK(first[0].find("stable") && first[0].find("stable")->as_string() == sc::stable_ref_text(f.s.active()->doc->find(lamp)->stable));
    JAGE_CHECK(first[0].find("pickable")->as_bool() && first[0].find("width")->as_double() == 3);
    JAGE_CHECK(first[1].find("kind")->as_string() == "triangle" && first[2].find("text")->as_string() == "Length");
    const auto& batches = ed::collect_gizmos(f.s, kW, kH);
    const auto builds = batches.rebuilds;
    JAGE_CHECK(std::any_of(batches.drawn.begin(), batches.drawn.end(), [](const auto* b) {
        return b->drawer == "Meter" && b->pickable && b->labels;
    }));
    JAGE_CHECK(list().size() == 3 && ed::collect_gizmos(f.s, kW, kH).rebuilds == builds);
    f.set_prop(lamp, "Transform", "position", vec({2, 0, 0}));
    const auto moved = list();
    JAGE_CHECK(moved.size() == 3 && near(moved[0].find("a")->as_array()[0].as_double(), 1));
    JAGE_CHECK(ed::collect_gizmos(f.s, kW, kH).rebuilds == builds);
    f.set_prop(lamp, "Transform", "position", vec({0, 0, -50}));
    JAGE_CHECK(list().empty());
    f.select(lamp);
    JAGE_CHECK(list().size() == 3 && ed::collect_gizmos(f.s, kW, kH).rebuilds > builds);
    JAGE_CHECK(ed::set_gizmo_drawers(f.s, {}));
    JAGE_CHECK(list().empty());
    JAGE_CHECK(ed::set_gizmo_drawers(f.s, meter_drawers));
    JAGE_CHECK(list().size() == 3);
    f.set_prop(lamp, "Light", "range", num(5));
    JAGE_CHECK(list().empty());
    JAGE_CHECK(!f.s.run("gizmo.list", obj({{"entity", j::Value("bad")}})).ok);
    JAGE_CHECK(!f.s.run("gizmo.list", obj({{"scene", j::Value("not-open")}})).ok);
}

JAGE_TEST(scene_gizmos, orthographic_lines_cross_the_near_plane_and_keep_their_owner) {
    if (!jage::test::require_native_backend("orthographic wire picks")) return;
    GizmoFixture f("ortho");
    f.s.camera = {0,0,9,0,0,60,9};
    const auto lamp = f.add_entity("Lamp", {0,0,0});
    f.add_comp(lamp, "Light");
    f.s.select({}, {});
    ed::set_scene_gizmo_icons_visible(f.s, false);
    const ed::GizmoDrawer table[] = {{"Long", "Light", [](const ed::GizmoChunk&, ed::GizmoWriter& w) {
        w.width = 2;
        w.pickable = 1;
        w.line({-5000,0,10}, {5000,0,0});
    }}};
    JAGE_CHECK(ed::set_gizmo_drawers(f.s, table));
    auto& view = ed::scene_view(f.s);
    view.set_size(320, 200);
    for (const bool ortho : {false,true}) {
        f.s.camera.orthographic = ortho;
        f.s.camera.ortho_size = 3;
        std::uint32_t w = 320, h = 1;
        std::string error;
        std::vector<std::uint32_t> ids;
        JAGE_CHECK(view.read_ids(0, 100, w, h, ids, error));
        JAGE_CHECK(std::count(ids.begin(), ids.end(), 0x80000000u | lamp.value) == 320);
    }
}

JAGE_TEST(scene_gizmos, a_pickable_line_writes_the_owner_at_both_pixel_scales) {
    if (!jage::test::require_native_backend("the Scene gizmo id target")) return;
    GizmoFixture f("ids");
    JAGE_CHECK(ed::set_gizmo_drawers(f.s, meter_drawers));
    const auto lamp = f.add_entity("Meter", {0, 0, 0});
    f.add_comp(lamp, "Light");
    f.set_prop(lamp, "Light", "range", num(12.375f));
    JAGE_CHECK(f.s.run("selection.clear").ok);
    ed::set_scene_gizmo_icons_visible(f.s, false);
    auto& view = ed::scene_view(f.s);
    for (const float scale : {1.0f, 2.0f}) {
        view.set_scale(scale);
        view.set_size(static_cast<std::uint32_t>(480*scale), static_cast<std::uint32_t>(300*scale));
        float x = 0, y = 0, d = 0;
        const float at[3] = {0,0,0};
        JAGE_CHECK(ed::world_to_view(f.s.camera, 480, 300, at, x, y, d));
        std::uint32_t w = 1, h = 16;
        std::vector<std::uint32_t> ids;
        std::string error;
        JAGE_CHECK(view.read_ids(static_cast<std::uint32_t>(x*scale), static_cast<std::uint32_t>(y*scale)-8, w, h, ids, error));
        const auto pixels = std::count(ids.begin(), ids.end(), 0x80000000u | lamp.value);
        JAGE_CHECK(near(pixels, 3*scale, 1));
        const auto pick = f.s.run("gizmo.pick", obj({{"x", num(x)}, {"y", num(y)}, {"width", num(480)}, {"height", num(300)}}));
        JAGE_CHECK(pick.ok && pick.value.find("entity") && pick.value.find("entity")->as_string() == lamp.str());
        const auto request = ed::pick_gizmo_beside(f.s, 480, 300, x, y, ed::CommandResult::fail("missed the lamp"));
        ed::CommandResult answer;
        bool answered = false;
        for (const jage::test::HangDeadline wait; request.later && wait.open() && !answered;) {
            answered = request.later(f.s, answer);
            if (!answered && !view.render_now(error, false)) break;
        }
        JAGE_CHECK(answered && answer.ok && answer.value.find("entity") && answer.value.find("entity")->as_string() == lamp.str());
        JAGE_CHECK(!f.s.primary().valid());
        const auto select = f.s.run("viewport.pick", obj({{"x", num(std::floor(x*scale))}, {"y", num(std::floor(y*scale))}}));
        JAGE_CHECK(select.ok && f.s.primary() == lamp);
        JAGE_CHECK(f.s.run("selection.clear").ok);
    }
}

JAGE_TEST(scene_gizmos, built_in_badges_range_wires_and_the_selection_share_the_scene_image) {
    if (!jage::test::require_native_backend("Scene gizmo reference")) return;
    GizmoFixture f("reference");
    const auto demo = build_demo_scene(f.s);
    const auto empty = f.add_entity("Origin", {-1, 2, 1});
    f.add_comp(empty, "Collider");
    f.s.select({demo.point, demo.spot, empty}, demo.point);
    auto& view = ed::scene_view(f.s);
    view.set_size(640, 400);
    std::string error;
    std::vector<std::uint8_t> pixels, ref;
    JAGE_CHECK(view.read_display(pixels, error));
    if (pixels.empty()) return;
    const auto backend = view.device()->capabilities().backend;
    const std::string file = std::string(JAGE_EDITOR_REFS) + "/scene-gizmos" + std::string(jage::rhi::reference_suffix(backend)) + ".rgba";
    if (jage::test::load_reference(file, pixels, ref, jage::renderer::owns_reference(backend))) {
        const auto diff = jage::rhi::compare_reference(pixels, ref, 3);
        if (diff) jage::test::keep_actual(file, pixels);
        JAGE_CHECK(diff == 0);
    }
}

namespace {
void measure_boxes(bool managed) {
    if (managed && !jage::test::require_csharp()) return;
    GizmoFixture f(managed ? "many-csharp" : "many", managed);
    if (managed) {
        JAGE_CHECK(p::create_directories(p::join(f.dir, "source")) && p::create_directories(p::join(f.dir, "editor")));
        JAGE_CHECK(p::write_text(p::join(f.dir, "source/Game.cs"), R"(using Jage;
[assembly: Game(typeof(GameCode))]
public sealed class GameCode : IGame { public void Setup(GameSetup game) {} }
)"));
        JAGE_CHECK(p::write_text(p::join(f.dir, "editor/Boxes.cs"), R"(using Jage;
using Jage.Editor;
using Jage.Components;
public static class Boxes {
    [GizmoDrawer(typeof(Enabled))]
    public static void Wire(GizmoChunk<Enabled> rows, GizmoWriter w) {
        for (int i = 0; i < rows.Count; ++i)
            if (w.Begin(i)) w.Box(Vec3.Zero, new Vec3(0.17f, 0.17f, 0.17f));
    }
}
)"));
        const auto built = f.s.run("script.schemas");
        if (!built.ok || !built.value.find("editor")) {
            std::printf("    %s %s\n", built.error.c_str(), j::write(built.value).c_str());
            JAGE_CHECK(false);
            return;
        }
    }
    ed::set_scene_gizmo_icons_visible(f.s, false);
    f.s.camera = {0, 0, 60, 0, 0, 60, 60};
    auto& mirror = ed::edit_mirror(f.s);
    std::string error;
    JAGE_CHECK(mirror.sync(error));
    if (!mirror.world()) return;
    auto& world = *mirror.world();
    for (int i = 0; i < 10000; ++i) {
        const auto e = world.create<sc::Transform, sc::Enabled>();
        const float x = static_cast<float>(i % 100) - 49.5f, y = static_cast<float>(i / 100) - 49.5f;
        *world.get<sc::Transform>(e) = sc::Transform::from_position(x * 0.6f, y * 0.6f, 0);
    }
    sc::TransformSystem transforms;
    transforms.update(world);
    std::uint32_t calls = 0;
    const ed::GizmoDrawer drawers[] = {{"Wire", "Enabled", [](const ed::GizmoChunk& chunk, ed::GizmoWriter& w) {
        ++*static_cast<std::uint32_t*>(chunk.context);
        for (std::uint32_t i = 0; i < chunk.count; ++i) {
            w.row = i;
            w.box({}, {0.17f, 0.17f, 0.17f});
        }
    }, 100, false, 1, &calls}};
    const auto toggle = [&](bool on) {
        if (managed) return f.s.run(on ? "extension.enable" : "extension.disable", obj({{"name", j::Value("Boxes.Wire")}})).ok;
        return ed::set_gizmo_drawers(f.s, on ? std::span<const ed::GizmoDrawer>(drawers) : std::span<const ed::GizmoDrawer>());
    };
    if (!managed) JAGE_CHECK(toggle(true));
    const auto stats = [&] {
        const auto report = f.s.run("extension.list");
        for (const auto& row : report.value.find("extensions")->as_array())
            if (row.find("name")->as_string() == "Boxes.Wire") return row;
        return j::Value{};
    };
    const auto collect = [&]() -> const ed::GizmoBatches& { return ed::collect_gizmos(f.s, 2880, 1800); };
    std::size_t count = 0;
    const auto& frame = collect();
    for (const auto* b : frame.drawn) if (b->drawer == (managed ? "Boxes.Wire" : "Wire")) count += b->primitives.size();
    JAGE_CHECK(count >= 120000 && (managed || calls > 0));
    if (count < 120000) return;
    const auto expected = calls;
    jage::ecs::Query query(world, jage::ecs::QueryDesc{{jage::ecs::type_id<sc::Enabled>()}});
    const auto median = [](auto& readings) {
        std::sort(readings.begin(), readings.end());
        return readings[readings.size()/2];
    };
    const auto before = managed ? stats() : j::Value{};
    if (managed) std::printf("    C# boxes from the generated drawer\n");
    for (const bool rebuild : {false, true}) {
        const auto measure = [&] {
            std::array<double, 21> readings{};
            for (double& elapsed : readings) {
                if (rebuild) query.each_chunk([](jage::ecs::ChunkView& chunk) { chunk.mark_changed(jage::ecs::type_id<sc::Enabled>()); });
                calls = 0;
                const auto start = p::monotonic_ns();
                (void)collect();
                elapsed = static_cast<double>(p::monotonic_ns() - start) / 1e6;
                JAGE_CHECK(calls == (rebuild ? expected : 0));
            }
            const double ms = median(readings);
            std::printf("    gizmos: %zu lines, %s %.4f ms CPU\n", count, rebuild ? "rebuild" : "unchanged", ms);
            return ms;
        };
        jage::test::timing_bound(rebuild ? "gizmo rebuild" : "unchanged gizmos", jage::test::Bound::AtMost, rebuild ? 2.0 : 0.1, "ms", measure);
    }
    if (managed) {
        const auto after = stats();
        JAGE_CHECK(before.find("calls") && after.find("calls"));
        if (!before.find("calls") || !after.find("calls")) return;
        const auto delta = [&](const char* key) { return after.find(key)->as_int() - before.find(key)->as_int(); };
        std::printf("    C# drawer: %lld calls, %lld managed bytes\n", static_cast<long long>(delta("calls")), static_cast<long long>(delta("bytes")));
        JAGE_CHECK(delta("calls") >= 21 && delta("bytes") == 0);
    }
    if (jage::core::timing_asserted() && jage::test::require_native_backend("the gizmo pass time")) {
        auto& view = ed::scene_view(f.s);
        view.set_size(320, 200);
        JAGE_CHECK(view.render_now(error));
        if (!view.device() || view.device()->capabilities().software) {
            JAGE_CHECK(toggle(false));
            return;
        }
        view.set_size(2880, 1800);
        const auto measure = [&] {
            std::vector<double> with, without, passes;
            std::uint64_t last = UINT64_MAX;
            for (int block = 0; block < 6; ++block) {
                const bool on = block % 2 == 0;
                JAGE_CHECK(toggle(on));
                for (int i = 0; i < 16; ++i) {
                    view.redraw();
                    JAGE_CHECK(view.render_now(error, i == 0));
                    if (!view.graph()) break;
                    const auto& data = view.graph()->frame_data();
                    if (i < 5 || !data.gpu_own_ns || data.timed_frame == last) continue;
                    last = data.timed_frame;
                    const auto pass = std::find_if(data.timed.begin(), data.timed.end(), [](const auto& t) { return t.name == "editor-gizmos"; });
                    JAGE_CHECK((pass != data.timed.end()) == on);
                    if (pass != data.timed.end()) passes.push_back(static_cast<double>(pass->gpu_ns) / 1e6);
                    (on ? with : without).push_back(ed::scene_gpu_ms(data));
                }
            }
            if (with.empty() && without.empty() && view.device() && !view.device()->capabilities().timestamps) return 0.0;
            JAGE_CHECK(!with.empty() && !without.empty() && !passes.empty());
            if (with.empty() || without.empty() || passes.empty()) return 1e3;
            const double enabled = median(with), baseline = median(without);
            std::printf("    gizmos: %zu lines, 2880 x 1800 GPU %.4f ms with, %.4f ms without, %.4f ms added, %.4f ms pass (%zu + %zu frames)\n",
                        count, enabled, baseline, enabled - baseline, median(passes), with.size(), without.size());
            return enabled - baseline;
        };
        jage::test::timing_bound("gizmo pass", jage::test::Bound::AtMost, 0.5, "ms", measure);
    }
    JAGE_CHECK(toggle(false));
}

}  // namespace

JAGE_TEST(scene_gizmos, ten_thousand_local_wire_boxes_keep_their_geometry) { measure_boxes(false); }
JAGE_TEST(scene_gizmos, ten_thousand_boxes_from_csharp_keep_the_budget_without_allocations) { measure_boxes(true); }

JAGE_TEST(scene_gizmos, list_names_the_built_in_owners_and_follows_helper_visibility_and_locks) {
    GizmoFixture f("owners");
    auto& s = f.s;
    const auto camera = f.add_entity("Observer", {-2, 1, 0});
    f.add_comp(camera, "Camera");
    const auto zone = f.add_entity("Room", {2, 1, 0});
    f.add_comp(zone, "AudioZone");
    const auto box = f.add_entity("Bounds", {0, 0, 0});
    f.add_comp(box, "Collider");
    const auto curve = s.run("spline.add", obj({{"name", j::Value("Path")}, {"points", j::Value(j::Array{vec({0,0,0}),vec({1,1,1}),vec({2,1,2})})}}));
    JAGE_CHECK(curve.ok && curve.value.find("created"));
    if (!curve.ok || !curve.value.find("created")) return;
    const auto path = sc::LocalId::parse(curve.value.find("created")->as_string());
    const auto count = [&](sc::LocalId owner, const char* type, const char* kind, bool pickable = true) {
        const auto result = s.run("gizmo.list", obj({{"entity", j::Value(owner.str())}, {"type", j::Value(type)}}));
        JAGE_CHECK(result.ok && result.value.find("primitives"));
        std::size_t n = 0;
        if (result.ok) for (const auto& item : result.value.find("primitives")->as_array()) {
            JAGE_CHECK(item.find("type")->as_string() == type && item.find("entity")->as_string() == owner.str());
            if (item.find("kind")->as_string() != kind) continue;
            JAGE_CHECK(item.find("pickable")->as_bool() == pickable);
            ++n;
        }
        return n;
    };
    f.select(zone);
    JAGE_CHECK(count(zone, "AudioZone", "label") == 1 && count(zone, "AudioZone", "line") > 0);
    f.select(camera);
    JAGE_CHECK(count(camera, "Camera", "icon") == 1 && count(camera, "Camera", "line") >= 12);
    JAGE_CHECK(s.run("view.helpers", obj({{"show", j::Value("all")}, {"kind", j::Value("splines")}, {"on", j::Value(true)}})).ok);
    JAGE_CHECK(count(path, "Spline", "line") > 0);
    JAGE_CHECK(s.run("view.helpers", obj({{"kind", j::Value("colliders")}, {"on", j::Value(true)}})).ok);
    JAGE_CHECK(count(box, "Collider", "line") == 12);
    ed::set_locked(s, box, true);
    JAGE_CHECK(count(box, "Collider", "line", false) == 12);
    ed::set_hidden(s, box, true);
    JAGE_CHECK(count(box, "Collider", "line") == 0);
}

namespace {
std::vector<std::uint8_t> resting_frame(ed::SceneView& view) {
    std::string error;
    for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
    JAGE_CHECK(!view.stale());
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(view.read_display(pixels, error) && !pixels.empty());
    return pixels;
}
}  // namespace

JAGE_TEST(scene_gizmos, audio_and_volatile_geometry_wake_a_resting_view_only_when_the_picture_changes) {
    if (!jage::test::require_native_backend("resting Scene view")) return;
    GizmoFixture f("rest");
    const auto zone = f.add_entity("Room", {0, 0, 0});
    f.add_comp(zone, "AudioZone");
    f.s.select({}, {});
    float height = 0;
    const ed::GizmoDrawer table[] = {{"Live", "AudioZone", [](const ed::GizmoChunk& chunk, ed::GizmoWriter& w) {
        const float y = *static_cast<float*>(chunk.context);
        w.width = 3;
        w.line({-1,y,0}, {1,y,0});
    }, 100, true, 1, &height}};
    JAGE_CHECK(ed::set_gizmo_drawers(f.s, table));
    auto& view = ed::scene_view(f.s);
    view.set_size(320, 200);
    const auto off = resting_frame(view);
    const auto overlay = [&](bool on) {
        JAGE_CHECK(f.s.run("audio.environment.overlay", obj({{"on", j::Value(on)}, {"layers", j::Value(j::Array{j::Value("zones")})}})).ok);
        JAGE_CHECK(view.stale());
        return resting_frame(view);
    };
    JAGE_CHECK(overlay(true) != off);
    JAGE_CHECK(overlay(false) == off);
    height = 1;
    JAGE_CHECK(view.stale());
    JAGE_CHECK(resting_frame(view) != off);
    JAGE_CHECK(!view.stale());
    JAGE_CHECK(ed::set_gizmo_drawers(f.s, {}));
}

JAGE_TEST(scene_gizmos, overlays_off_removes_lamps_and_empty_markers_from_the_scene_and_picks) {
    if (!jage::test::require_native_backend("Scene overlay switch")) return;
    GizmoFixture f("switch");
    f.s.camera = {0,0,9,0,0,60,9};
    const auto lamp = f.add_entity("Lamp", {0,0,0});
    f.add_comp(lamp, "Light");
    f.add_entity("Empty", {1,0,0});
    f.s.select({}, {});
    auto& view = ed::scene_view(f.s);
    view.set_size(320, 200);
    JAGE_CHECK(f.s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
    const auto list = f.s.run("gizmo.list");
    JAGE_CHECK(list.ok && list.value.find("primitives")->as_array().empty());
    const auto off = resting_frame(view);
    JAGE_CHECK(ed::pick_markers(f.s, 320, 200, 160, 100, 1, 1, 1).empty());
    std::string error;
    std::uint32_t w = 1, h = 1;
    std::vector<std::uint32_t> ids;
    JAGE_CHECK(view.read_ids(160, 100, w, h, ids, error) && !ids.empty() && ids.front() == 0);
    ed::set_scene_gizmo_icons_visible(f.s, false);
    JAGE_CHECK(off == resting_frame(view));
}

JAGE_TEST(scene_gizmos, nearer_badges_win_the_pixel_and_the_pick_in_either_document_order) {
    if (!jage::test::require_native_backend("Scene badge order")) return;
    GizmoFixture f("order");
    f.s.camera = {0,0,9,0,0,60,9};
    const auto red = f.add_entity("Red", {0,0,1});
    const auto blue = f.add_entity("Blue", {0,0,-1});
    for (const auto id : {red, blue}) {
        f.add_comp(id, "Light");
        f.set_prop(id, "Light", "kind", j::Value("Point"));
        f.set_prop(id, "Light", "color", id == red ? vec({1,0,0,1}) : vec({0,0,1,1}));
    }
    f.s.select({}, {});
    auto& view = ed::scene_view(f.s);
    view.set_size(320, 200);
    const auto check = [&](sc::LocalId top) {
        const auto image = resting_frame(view);
        const std::size_t center = (100 * 320 + 160) * 4;
        JAGE_CHECK(image.size() > center + 2 && (image[center] > image[center+2]) == (top == red));
        std::string error;
        std::uint32_t w = 1, h = 1;
        std::vector<std::uint32_t> ids;
        JAGE_CHECK(view.read_ids(160, 100, w, h, ids, error) && !ids.empty() && ids.front() == (0x80000000u | top.value));
        if (!f.s.primary().valid()) {
            const auto pick = f.s.run("gizmo.pick", obj({{"x", num(160)}, {"y", num(100)}, {"width", num(320)}, {"height", num(200)}}));
            JAGE_CHECK(pick.ok && pick.value.find("entity") && pick.value.find("entity")->as_string() == top.str());
            const auto select = f.s.run("viewport.pick", obj({{"x", num(160)}, {"y", num(100)}}));
            JAGE_CHECK(select.ok && f.s.selection().size() == 1 && f.s.primary() == top);
            f.s.select({}, {});
        }
    };
    check(red);
    f.set_prop(red, "Transform", "position", vec({0,0,-2}));
    check(blue);
    f.select(red);
    check(red);
}

JAGE_TEST(scene_gizmos, game_pixels_keeps_badges_at_the_drawn_pixel_and_depth_after_a_resize) {
    if (!jage::test::require_native_backend("Game Pixels badge picks")) return;
    GizmoFixture f("game-pixels");
    JAGE_CHECK(f.s.run("scene.new", obj({{"name", j::Value("flat")}, {"camera_and_light", j::Value(false)}})).ok);
    JAGE_CHECK(f.s.run("object.create", obj({{"kind", j::Value("camera-2d")}, {"position", vec({0,0,10})}})).ok);
    JAGE_CHECK(f.s.run("object.create", obj({{"kind", j::Value("cube")}, {"position", vec({2,1,0})}})).ok);
    const auto box = f.s.primary();
    const auto lamp = f.add_entity("Lamp", {2,1,2});
    f.add_comp(lamp, "Light");
    f.s.select({}, {});
    auto& view = ed::scene_view(f.s);
    view.set_scale(2);
    view.set_size(320, 180);
    JAGE_CHECK(f.s.run("view.2d", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(f.s.run("view.game_pixels", obj({{"on", j::Value(true)}, {"zoom", num(4)}})).ok);
    view.set_size(640, 360);
    // At 16 artwork pixels per metre and fourfold zoom, (2,1) lies 128 pixels right and 64 up.
    const auto check = [&](bool front) {
        (void)resting_frame(view);
        std::string error;
        std::uint32_t w = 1, h = 1;
        std::vector<std::uint32_t> ids;
        JAGE_CHECK(view.read_ids(448, 116, w, h, ids, error) && !ids.empty() && (ids.front() == (0x80000000u | lamp.value)) == front);
        const auto marks = ed::pick_markers(f.s, 320, 180, 224, 58, 1, 1, 10);
        JAGE_CHECK(front ? marks.size() == 1 && marks.front() == lamp : marks.empty());
        const auto pick = f.s.run("viewport.pick", obj({{"x", num(448)}, {"y", num(116)}}));
        JAGE_CHECK(pick.ok && f.s.primary() == (front ? lamp : box));
        f.s.select({}, {});
    };
    check(true);
    f.set_prop(lamp, "Transform", "position", vec({2,1,-2}));
    check(false);
}

JAGE_TEST(scene_gizmos, play_uses_live_component_values_and_stop_restores_the_edit_batch) {
    GizmoFixture f("playing");
    const auto lamp = f.add_entity("Lamp", {0,0,0});
    f.add_comp(lamp, "Light");
    f.set_prop(lamp, "Light", "range", num(12.375f));
    JAGE_CHECK(ed::set_gizmo_drawers(f.s, meter_drawers));
    const auto has_meter = [&] {
        const auto list = f.s.run("gizmo.list");
        JAGE_CHECK(list.ok);
        if (list.ok) for (const auto& p : list.value.find("primitives")->as_array())
            if (p.find("drawer")->as_string() == "Meter") return true;
        return false;
    };
    JAGE_CHECK(has_meter());
    JAGE_CHECK(f.s.run("play.start", obj({{"compile", j::Value(false)}})).ok);
    if (!f.s.world()) return;
    JAGE_CHECK(has_meter());
    auto* light = f.s.world()->get<jage::renderer::Light>(f.s.play_entity(lamp));
    JAGE_CHECK(light != nullptr);
    if (light) light->range = 1;
    JAGE_CHECK(!has_meter());
    JAGE_CHECK(f.s.run("play.stop").ok && has_meter());
}

JAGE_TEST(scene_gizmos, a_volatile_drawer_reports_reserved_bits_once_until_it_recovers) {
    GizmoFixture f("invalid");
    const auto lamp = f.add_entity("Lamp", {0,0,0});
    f.add_comp(lamp, "Light");
    std::uint32_t flag = 2;
    const ed::GizmoDrawer table[] = {{"Invalid", "Light", [](const ed::GizmoChunk& chunk, ed::GizmoWriter& w) {
        w.pickable = *static_cast<std::uint32_t*>(chunk.context);
        w.line({}, {1,0,0});
    }, 100, true, 1, &flag}};
    JAGE_CHECK(ed::set_gizmo_drawers(f.s, table));
    const auto reports = [&] {
        JAGE_CHECK(f.s.run("gizmo.list").ok);
        std::uint32_t n = 0;
        for (const auto& line : f.s.console()) if (line.subsystem == "gizmos") n += line.count;
        return n;
    };
    JAGE_CHECK(reports() == 1 && reports() == 1);
    flag = 1;
    JAGE_CHECK(reports() == 1);
    flag = 4;
    JAGE_CHECK(reports() == 2);
    JAGE_CHECK(ed::set_gizmo_drawers(f.s, {}));
}
