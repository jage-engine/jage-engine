#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/project.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/convert.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace sc = jage::scene;

namespace {
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
j::Value json(const std::string& text) { j::Value v; j::ParseError e; JAGE_CHECK(j::parse(text, v, e)); return v; }

a::MeshData box() {
    a::MeshPrimitive q;
    q.name = "Box";
    const float n[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    for (const auto& f : n) {
        const a::Vec3 nn{f[0], f[1], f[2]};
        const a::Vec3 u = std::fabs(f[1]) > 0.5f ? a::Vec3{1, 0, 0} : a::Vec3{0, 1, 0};
        const a::Vec3 v{nn.y * u.z - nn.z * u.y, nn.z * u.x - nn.x * u.z, nn.x * u.y - nn.y * u.x};
        const auto base = static_cast<std::uint32_t>(q.positions.size());
        for (const float s : {-1.0f, 1.0f}) for (const float t : {-1.0f, 1.0f}) {
            q.positions.push_back({0.5f * (nn.x + s * u.x + t * v.x), 0.5f * (nn.y + s * u.y + t * v.y), 0.5f * (nn.z + s * u.z + t * v.z)});
            q.normals.push_back(nn);
            q.uv0.push_back({(s + 1) / 2, (t + 1) / 2});
        }
        q.indices.insert(q.indices.end(), {base, base + 3, base + 1, base, base + 2, base + 3});
    }
    q.material = 0;
    q.bounds_min = {-0.5f, -0.5f, -0.5f};
    q.bounds_max = {0.5f, 0.5f, 0.5f};
    a::generate_tangents(q);
    return a::MeshData{"Box", {q}};
}

std::string sub_id(const a::Database& db, const std::string& name) {
    for (const a::AssetRecord& r : db.records()) for (const a::SubAsset& s : r.subassets) if (s.name == name) return s.id.str();
    return {};
}

// A project whose scene "main" holds two boxes on the ground; with `world`, also converted into the one-cell world "w".
struct Fixture {
    std::optional<jage::test::TempDir> dir_owner;
    std::string dir;
    sc::LocalId red, green;
};
Fixture make_project(const std::string& tag, bool world = false) {
    Fixture f;
    f.dir_owner.emplace(tag, false);
    f.dir = f.dir_owner->child("project");
    std::string error;
    JAGE_CHECK(sc::Project::create(f.dir, "Mirror", error));
    a::Model model;
    model.meshes = {box()};
    a::MaterialData red, green;
    red.name = "Red";
    red.base_color = {0.9f, 0.15f, 0.1f, 1};
    green.name = "Green";
    green.base_color = {0.15f, 0.8f, 0.2f, 1};
    model.materials = {red, green};
    JAGE_CHECK(p::create_directories(p::join(f.dir, "assets/models")) && p::write_file(p::join(f.dir, "assets/models/box.glb"), a::save_glb(model)));
    a::Database db(f.dir);
    JAGE_CHECK(db.open());
    db.scan();
    const std::string mesh = sub_id(db, "mesh:Box"), red_id = sub_id(db, "material:Red"), green_id = sub_id(db, "material:Green");
    JAGE_CHECK(db.save() && !mesh.empty() && !red_id.empty() && !green_id.empty());
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(doc.load(p::join(f.dir, "scenes/main"), issues));
    const auto shape = [&](const char* name, const std::string& material, float x) {
        sc::Entity& e = doc.create(name, {});
        char buf[200];
        std::snprintf(buf, sizeof buf, R"({"position": [%g, 1.0, 32.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [2.0, 2.0, 2.0]})", static_cast<double>(x));
        e.components["Transform"] = json(buf);
        e.components["MeshRenderer"] = json("{\"mesh\": \"" + mesh + "\", \"material\": \"" + material + "\"}");
        return e.id;
    };
    f.red = shape("Red", red_id, 28);
    f.green = shape("Green", green_id, 36);
    JAGE_CHECK(doc.save(p::join(f.dir, "scenes/main"), issues));
    if (!world) return f;
    sc::Project project;
    JAGE_CHECK(project.open(f.dir, error));
    jage::streaming::ConvertOptions o;
    o.scenes = {"main"};
    o.world = "w";
    o.cell = 64;
    o.grid_set = true;
    o.count_x = 1;
    o.count_z = 1;
    jage::streaming::ConvertResult r;
    JAGE_CHECK(jage::streaming::convert_to_world(project, o, r, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    return f;
}

const sc::Transform* transform_of(ed::EditMirror& m, sc::LocalId id) {
    const jage::schema::Type* t = jage::schema::find_type("Transform");
    const jage::ecs::Entity e = m.entity(id);
    return t != nullptr && m.world() != nullptr && e.valid() ? static_cast<const sc::Transform*>(m.world()->get(e, t->hash)) : nullptr;
}
}  // namespace

// The mirror syncs once per edit: nothing to do without one, a value edit written in place, a structural edit rebuilds.
JAGE_TEST(edit_mirror, one_sync_per_edit_and_values_written_in_place) {
    const Fixture f = make_project("edit-mirror-sync");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    ed::EditMirror& m = ed::edit_mirror(s);
    const bool first = m.sync(error);
    if (!first) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(first && m.world() != nullptr && m.expanded() != nullptr && m.stats().rebuilds == 1);
    const ed::EditMirror::Stats built = m.stats();
    const std::uint64_t revision = m.revision();
    JAGE_CHECK(m.sync(error) && m.stats().unchanged == built.unchanged + 1 && m.revision() == revision && m.stats().rebuilds == built.rebuilds);
    // a selection step moves the undo sequence and no content: nothing is brought over for it
    JAGE_CHECK(s.run("selection.set", obj({{"ids", json("[\"" + f.red.str() + "\"]")}})).ok && m.sync(error));
    JAGE_CHECK(m.stats().unchanged == built.unchanged + 2 && m.stats().in_place == built.in_place && m.stats().rebuilds == built.rebuilds && m.revision() == revision);
    // a Transform value: written into the world in place, no rebuild and no new binding
    const std::uint64_t structure = m.structure(), binding = m.binding(), transforms = m.transforms();
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(f.red.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", json("[20.5, 1.5, 30.0]")}})).ok);
    JAGE_CHECK(m.sync(error));
    JAGE_CHECK(m.stats().in_place == built.in_place + 1 && m.stats().rebuilds == built.rebuilds);
    JAGE_CHECK(m.structure() == structure && m.binding() == binding && m.transforms() != transforms && m.revision() != revision);
    const sc::Transform* t = transform_of(m, f.red);
    JAGE_CHECK(t != nullptr && t->position.x == 20.5f && t->position.y == 1.5f && t->position.z == 30.0f);
    JAGE_CHECK(m.entity(f.red).valid() && m.owner_of(m.entity(f.red).id()) == f.red);
    // a new entity changes the structure: the world is rebuilt
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Empty")}})).ok);
    JAGE_CHECK(m.sync(error) && m.stats().rebuilds == built.rebuilds + 1 && m.structure() != structure && m.binding() != binding);
    JAGE_CHECK(m.entity(s.primary()).valid());
}

// Bug: a view that drew before the project's script types came showed a world without their components until an object was added or removed.
struct MirrorLateThing { float value = 0; };
struct MirrorOtherThing { float value = 0; };
JAGE_TEST(edit_mirror, a_component_type_that_comes_later_is_in_the_world_and_follows_edits) {
    namespace schema = jage::schema;
    const Fixture f = make_project("edit-mirror-late");
    {
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(p::join(f.dir, "scenes/main"), issues));
        doc.find(f.red)->components["MirrorLateThing"] = json(R"({"value": 2.0})");
        JAGE_CHECK(doc.save(p::join(f.dir, "scenes/main"), issues));
    }
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    ed::EditMirror& m = ed::edit_mirror(s);
    JAGE_CHECK(m.sync(error) && schema::find_type("MirrorLateThing") == nullptr);
    const std::uint64_t structure = m.structure(), rebuilds = m.stats().rebuilds;
    schema::register_declared<MirrorLateThing>("MirrorLateThing", 1, true, [](schema::Builder<MirrorLateThing>& b) { b.field("value", &MirrorLateThing::value); });
    JAGE_CHECK(m.sync(error) && m.structure() != structure && m.stats().rebuilds == rebuilds + 1);
    const auto value = [&] { const auto* held = static_cast<const MirrorLateThing*>(m.world()->get_read(m.entity(f.red), schema::find_type("MirrorLateThing")->hash)); return held != nullptr ? held->value : -1.0f; };
    JAGE_CHECK(value() == 2.0f);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(f.red.str())}, {"type", j::Value("MirrorLateThing")}, {"field", j::Value("value")}, {"value", j::Value(3.0)}})).ok);
    JAGE_CHECK(m.sync(error) && value() == 3.0f && m.stats().rebuilds == rebuilds + 1);
    // a type the scene does not hold makes nothing anew
    schema::register_declared<MirrorOtherThing>("MirrorOtherThing", 1, true, [](schema::Builder<MirrorOtherThing>& b) { b.field("value", &MirrorOtherThing::value); });
    JAGE_CHECK(m.sync(error) && m.stats().rebuilds == rebuilds + 1);
}

// The Scene view draws the mirror's world, and a second reader after it finds the mirror synced.
JAGE_TEST(edit_mirror, two_readers_share_one_world) {
    if (!jage::test::require_native_backend("the scene view's rendering of the edit mirror")) return;
    const Fixture f = make_project("edit-mirror-share");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(64, 64);
    JAGE_CHECK(view.render_now(error));
    ed::EditMirror& m = ed::edit_mirror(s);
    JAGE_CHECK(m.world() != nullptr && view.renderer() != nullptr && view.renderer()->extractor().world_id() == m.world()->id());
    // an edit: the view's render syncs the mirror once, the second reader's sync after it does no work
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(f.green.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", json("[37.0, 1.0, 32.0]")}})).ok);
    JAGE_CHECK(view.stale() && view.render_now(error));
    const ed::EditMirror::Stats after_view = m.stats();
    const std::uint64_t revision = m.revision();
    JAGE_CHECK(m.sync(error));
    JAGE_CHECK(m.stats().unchanged == after_view.unchanged + 1 && m.stats().in_place == after_view.in_place && m.stats().rebuilds == after_view.rebuilds && m.revision() == revision);
    JAGE_CHECK(m.world() != nullptr && view.renderer()->extractor().world_id() == m.world()->id());
}

// A Scene tab behind the Game tab is not wanted, and in play it draws no frame; the offscreen editor paints through its screenshots.
JAGE_TEST(edit_mirror, a_scene_tab_behind_the_game_tab_is_not_wanted) {
    if (!jage::test::require_native_backend("the offscreen editor's scene view")) return;
    const Fixture f = make_project("edit-mirror-tabs");
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    const bool opened = app.init(error) && app.open_project(f.dir, error);
    if (!opened) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(opened);
    if (!opened) return;
    app.set_size(1280, 800);
    std::vector<std::uint8_t> pixels;
    const auto frame = [&] { return app.frame(0.016f) && app.screenshot(pixels, error); };
    JAGE_CHECK(frame() && frame());
    ed::SceneView& view = ed::scene_view(s);
    JAGE_CHECK(view.wanted() && view.stats().renders > 0);
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("game")}})).ok && frame());
    JAGE_CHECK(!view.wanted());
    // held fly keys keep the loop busy only for a visible view
    view.fly.active = view.fly.forward = true;
    JAGE_CHECK(!view.needs_frames());
    view.fly = ed::FlyKeys{};
    JAGE_CHECK(s.run("play.start").ok && frame() && s.playing());
    const std::uint64_t renders = view.stats().renders;
    for (int i = 0; i < 10; ++i) JAGE_CHECK(frame());
    std::printf("    hidden in play: %llu frames rendered over ten\n", static_cast<unsigned long long>(view.stats().renders - renders));
    JAGE_CHECK(view.stats().renders == renders);
    JAGE_CHECK(s.run("play.stop").ok && frame());
    // the Scene tab active again is wanted and draws a change again
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok && frame() && view.wanted());
    view.fly.active = view.fly.forward = true;
    JAGE_CHECK(view.needs_frames());
    view.fly = ed::FlyKeys{};
    s.camera.yaw += 0.01f;
    s.camera_moved();
    JAGE_CHECK(frame() && view.stats().renders > renders);
}

// With a streamed world open the view draws that world of its own and leaves the mirror alone.
JAGE_TEST(edit_mirror, a_streamed_world_stays_the_views_own) {
    if (!jage::test::require_native_backend("the scene view's streamed world")) return;
    const Fixture f = make_project("edit-mirror-world", true);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(64, 64);
    JAGE_CHECK(view.render_now(error));
    ed::EditMirror& m = ed::edit_mirror(s);
    JAGE_CHECK(m.world() != nullptr);
    const std::uint64_t mirror_world = m.world() != nullptr ? m.world()->id() : 0;
    const ed::EditMirror::Stats before = m.stats();
    const ed::CommandResult open = s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(32.0)}, {"y", j::Value(30.0)}, {"z", j::Value(60.0)}, {"activate", j::Value(0.0)}, {"load", j::Value(1.0)}}));
    if (!open.ok) std::printf("    %s\n", open.error.c_str());
    JAGE_CHECK(open.ok && view.streamed() != nullptr);
    for (int i = 0; i < 200 && view.stale(); ++i) {
        JAGE_CHECK(view.render_now(error));
        if (view.stale()) { (void)view.hold_world(10.0); std::this_thread::yield(); }
    }
    const std::uint64_t drawn = view.renderer() != nullptr ? view.renderer()->extractor().world_id() : 0;
    JAGE_CHECK(drawn != 0 && drawn != mirror_world);
    JAGE_CHECK(m.stats().rebuilds == before.rebuilds && m.stats().in_place == before.in_place && m.stats().unchanged == before.unchanged);
    JAGE_CHECK(s.run("world.close").ok && view.streamed() == nullptr);
    // closed, the view draws the mirror's world again
    JAGE_CHECK(view.render_now(error) && m.world() != nullptr && view.renderer()->extractor().world_id() == m.world()->id());
}

// A reader that outlives a mirror never sees its counters again in the next one.
JAGE_TEST(edit_mirror, a_new_mirror_never_repeats_its_counters) {
    const Fixture f = make_project("edit-mirror-counters");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(ed::edit_mirror(s).sync(error));
    const ed::EditMirror& old = ed::edit_mirror(s);
    const std::uint64_t revision = old.revision(), structure = old.structure(), binding = old.binding(), transforms = old.transforms();
    ed::release_edit_mirror(s);
    ed::EditMirror& m = ed::edit_mirror(s);
    JAGE_CHECK(m.sync(error));
    std::printf("    structure %llu then %llu, binding %llu then %llu\n", static_cast<unsigned long long>(structure), static_cast<unsigned long long>(m.structure()),
                static_cast<unsigned long long>(binding), static_cast<unsigned long long>(m.binding()));
    JAGE_CHECK(m.revision() != revision && m.structure() != structure && m.binding() != binding && m.transforms() != transforms);
}

// Closing the project releases the mirror and its world; a reopened project has none until a reader asks.
JAGE_TEST(edit_mirror, close_project_releases_the_mirror) {
    const Fixture f = make_project("edit-mirror-close");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(ed::edit_mirror(s).sync(error) && ed::edit_mirror(s).world() != nullptr);
    s.close_project();
    JAGE_CHECK(s.command_state("editor.edit_mirror") == nullptr);
    JAGE_CHECK(s.open_project(f.dir, error) && s.open_scene("main", error) != nullptr);
    JAGE_CHECK(s.command_state("editor.edit_mirror") == nullptr);
}
