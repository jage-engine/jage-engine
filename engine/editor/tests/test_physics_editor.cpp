// Physics in the editor (manual 35, "Editor"): bodies and fitted colliders, the drop to rest as one undoable edit, the ray query.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "document_world.hpp"
#include "jage/schema/schema.hpp"
#include "jage/animation/system.hpp"
#include "jage/assets/assets.hpp"
#include "jage/audio/audio.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/helpers.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_loader.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/choices.hpp"
#include "jage/ui/document.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace sc = jage::scripting;

namespace {

j::Value parse(const std::string& text) { j::Value v; j::ParseError e; (void)j::parse(text, v, e); return v; }

struct Open {
    jage::test::TempDir root_dir;
    std::string root;
    ed::Session s;
    explicit Open(const char* tag) : root_dir(tag, false), root(root_dir.path()) {
        std::string error;
        if (!jage::scene::Project::create(root, "demo", error)) std::printf("    %s\n", error.c_str());
        s.autosave_enabled = false;
        (void)s.open_project(root, error);
        (void)s.run("scene.open", parse(R"({"name": "main"})"));
    }
    ed::CommandResult run(const char* name, const std::string& json) { return s.run(name, parse(json)); }
    std::string create(const char* name, const char* position) {
        const ed::CommandResult c = run("entity.create", std::string(R"({"name": ")") + name + "\"}");
        const std::string id = c.value.find("created") != nullptr ? c.value.find("created")->as_string() : std::string();
        JAGE_CHECK(run("component.add", R"({"id": ")" + id + R"(", "type": "Transform", "value": {"position": )" + position + "}}").ok);
        return id;
    }
    float y(const std::string& id) {
        const jage::scene::Entity* e = s.active()->doc->find(jage::scene::LocalId::parse(id));
        const j::Value* t = e != nullptr && e->components.contains("Transform") ? e->components.at("Transform").find("position") : nullptr;
        return t != nullptr ? static_cast<float>(t->as_array()[1].as_double()) : -1000.0f;
    }
};

}  // namespace

// Acceptance: a body gets a fitted collider, a drop settles it on the floor as one edit that undo takes back, a ray finds it.
JAGE_TEST(physics, bodies_drop_to_rest_as_one_edit_and_rays_find_them) {
    Open o("drop");
    const std::string floor = o.create("Floor", "[0, -0.5, 0]");
    const std::string crate = o.create("Crate", "[0, 3, 0]");
    JAGE_CHECK(o.run("physics.collider.add", R"({"id": ")" + floor + R"(", "size": [20, 1, 20]})").ok);
    const ed::CommandResult body = o.run("physics.body.add", R"({"id": ")" + crate + R"("})");
    JAGE_CHECK(body.ok && body.value.find("collider_added") != nullptr && body.value.find("collider_added")->as_bool());
    const ed::CommandResult info = o.run("physics.info", "{}");
    JAGE_CHECK(info.ok && j::write(*info.value.find("colliders")) == j::write(parse(R"({"Box": 2})")) && j::write(*info.value.find("bodies")) == j::write(parse(R"({"Dynamic": 1})")));
    const std::uint64_t edits = o.s.edit_count();
    const ed::CommandResult drop = o.run("physics.drop", R"({"ids": [")" + crate + R"("]})");
    JAGE_CHECK(drop.ok && o.s.edit_count() == edits + 1);
    JAGE_CHECK(std::fabs(o.y(crate) - 0.5f) < 0.03f);
    JAGE_CHECK(std::fabs(o.y(floor) + 0.5f) < 1e-6f);
    const ed::CommandResult ray = o.run("physics.raycast", R"({"origin": [0, 10, 0], "direction": [0, -1, 0]})");
    JAGE_CHECK(ray.ok && ray.value.find("id") != nullptr && ray.value.find("id")->as_string() == crate);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && std::fabs(o.y(crate) - 3) < 1e-6f);
}

// Bug: an object with a RigidBody and no Collider stood still in Play and nothing said why.
JAGE_TEST(physics, a_body_without_a_collider_says_so_and_offers_the_one_of_the_menu) {
    Open o("no-shape");
    const auto add = [&](const std::string& id, const char* type, const char* value) {
        JAGE_CHECK(o.run("component.add", R"({"id": ")" + id + R"(", "type": ")" + type + R"(", "value": )" + value + "}").ok);
    };
    const auto collider = [&](const std::string& id) {
        const auto& held = o.s.active()->doc->find(jage::scene::LocalId::parse(id))->components;
        const auto it = held.find("Collider");
        return it != held.end() ? j::write(it->second) : std::string();
    };
    // the RigidBody card of the selected objects, always in the same panel: whether it offers a Collider, and its button pressed
    const std::unique_ptr<ed::Panel> panel = ed::make_panel("inspector");
    jage::ui::Document doc;
    const auto offers = [&](const std::string& ids, bool press = false) {
        JAGE_CHECK(o.run("selection.set", R"({"ids": [")" + ids + R"("]})").ok);
        doc.root().clear_children();
        panel->build(o.s, doc.root());
        JAGE_CHECK(doc.root().find("component-RigidBody") != nullptr);
        jage::ui::Element* line = doc.root().find("rigidbody-no-shape");
        jage::ui::Element* button = doc.root().find("rigidbody-add-collider");
        JAGE_CHECK((line != nullptr) == (button != nullptr));
        if (line == nullptr || button == nullptr) return false;
        JAGE_CHECK(line->children().front()->text().starts_with("This body has no shape, so it neither moves nor collides"));
        JAGE_CHECK(button->enabled() && button->on_click);
        if (press) button->on_click(*button);
        return true;
    };
    const std::string crate = o.create("Crate", "[0, 3, 0]");
    add(crate, "CsgBrush", R"({"size": [2, 3, 4]})");
    add(crate, "RigidBody", "{}");
    JAGE_CHECK(offers(crate, true));
    const std::string offered = collider(crate);
    // one undo step takes the Collider alone, and the menu's command on the selection gives the same one
    JAGE_CHECK(!offered.empty() && o.run("edit.undo", "{}").ok && collider(crate).empty() && offers(crate));
    JAGE_CHECK(o.run("physics.collider.add", "{}").ok && collider(crate) == offered && !offers(crate));
    // an object that is switched off is not blamed for a Collider it has
    add(crate, "Enabled", R"({"value": false})");
    JAGE_CHECK(!offers(crate));
    // a child's Collider is part of the body while the child is switched on and no body itself
    const std::string cart = o.create("Cart", "[9, 3, 0]");
    const ed::CommandResult made = o.run("entity.create", R"({"name": "Box", "parent": ")" + cart + R"(", "transform": true})");
    JAGE_CHECK(made.ok && made.value.find("created") != nullptr);
    if (!made.ok || made.value.find("created") == nullptr) return;
    const std::string box = made.value.find("created")->as_string();
    add(cart, "RigidBody", "{}");
    JAGE_CHECK(offers(cart) && o.run("physics.collider.add", R"({"id": ")" + box + R"("})").ok && !offers(cart));
    add(box, "Enabled", R"({"value": false})");
    JAGE_CHECK(offers(cart));
    add(box, "Enabled", R"({"value": true})");
    JAGE_CHECK(!offers(cart));
    add(box, "RigidBody", "{}");
    JAGE_CHECK(offers(cart) && !offers(box));
    // the command takes one object, so the card of several offers nothing
    JAGE_CHECK(!offers(cart + R"(", ")" + crate));
    // a placed prefab is asked with its parts: the one with a Collider on a child is in order, the one without any is not
    const auto placed = [&](const char* name, const std::string& id) {
        const ed::CommandResult r = o.run("prefab.create", std::string(R"({"name": ")") + name + R"(", "ids": [")" + id + R"("]})");
        const std::string instance = r.ok && r.value.find("created") != nullptr ? r.value.find("created")->as_string() : std::string();
        const jage::scene::Entity* e = o.s.active()->doc->find(jage::scene::LocalId::parse(instance));
        JAGE_CHECK(e != nullptr && e->prefab != nullptr && !e->components.contains("RigidBody"));
        return instance;
    };
    JAGE_CHECK(o.run("component.remove", R"({"id": ")" + box + R"(", "type": "RigidBody"})").ok);
    const std::string barrow = o.create("Barrow", "[18, 3, 0]");
    add(barrow, "RigidBody", "{}");
    JAGE_CHECK(!offers(placed("Cart", cart)) && offers(placed("Barrow", barrow)));
}

// The line follows the running game, and its button reaches that game and leaves the scene as it is.
JAGE_TEST(physics, a_collider_in_the_running_game_ends_the_line_about_a_missing_one) {
    Open o("no-shape-play");
    const std::string crate = o.create("Crate", "[0, 3, 0]");
    const jage::scene::LocalId id = jage::scene::LocalId::parse(crate);
    JAGE_CHECK(o.run("component.add", R"({"id": ")" + crate + R"(", "type": "RigidBody"})").ok && o.run("selection.set", R"({"ids": [")" + crate + R"("]})").ok);
    JAGE_CHECK(o.run("play.start", "{}").ok && o.s.world() != nullptr);
    if (o.s.world() == nullptr) return;
    jage::ecs::World& game = *o.s.world();
    const jage::ecs::Entity live = o.s.play_entity(id);
    const jage::ecs::TypeId type = jage::ecs::type_id<jage::physics::Collider>();
    const std::unique_ptr<ed::Panel> panel = ed::make_panel("inspector");
    jage::ui::Document doc;
    const auto line = [&] {
        doc.root().clear_children();
        panel->build(o.s, doc.root());
        panel->dirty = false;
        JAGE_CHECK(doc.root().find("component-RigidBody") != nullptr);
        return doc.root().find("rigidbody-no-shape") != nullptr;
    };
    const auto moved = [&] {
        panel->tick(o.s, doc.root(), 0.016f);
        return panel->dirty;
    };
    JAGE_CHECK(line() && !moved());
    JAGE_CHECK(game.add(live, type) && moved() && !line() && !moved());
    game.remove(live, type);
    JAGE_CHECK(moved() && line());
    jage::ui::Element* button = doc.root().find("rigidbody-add-collider");
    JAGE_CHECK(button != nullptr && button->enabled());
    if (button != nullptr && button->on_click) button->on_click(*button);
    JAGE_CHECK(game.has<jage::physics::Collider>(live) && !line());
    JAGE_CHECK(o.run("play.step", "{}").ok && jage::physics::body_state(game, live).exists);
    JAGE_CHECK(o.run("play.stop", "{}").ok && !o.s.active()->doc->find(id)->components.contains("Collider") && line());
}

// Acceptance: a placed model's collider has the model's size and middle, on its own and on what holds several, and the model drops onto its feet.
JAGE_TEST(physics, a_placed_models_collider_has_the_models_size_and_middle) {
    Open o("fitted");
    // 2 by 3 by 4 metres, the origin between its feet
    JAGE_CHECK(p::create_directories(p::join(o.root, "assets")) && p::write_text(p::join(o.root, "assets/crate.obj"),
        "v -1 0 -2\nv 1 0 -2\nv 1 3 -2\nv -1 3 -2\nv -1 0 2\nv 1 0 2\nv 1 3 2\nv -1 3 2\nf 1 4 3 2\nf 5 6 7 8\nf 1 2 6 5\nf 4 8 7 3\nf 1 5 8 4\nf 2 3 7 6\n") &&
        p::write_text(p::join(o.root, "assets/pane.obj"), "v -1 0 -1\nv 1 0 -1\nv 1 0 1\nv -1 0 1\nf 1 4 3 2\n"));
    JAGE_CHECK(o.run("asset.scan", "{}").ok);
    const auto place = [&](const char* at) {
        const ed::CommandResult r = o.run("model.place", std::string(R"({"path": "crate.obj", "position": )") + at + "}");
        if (!r.ok) std::printf("    model.place: %s\n", r.error.c_str());
        return r.ok ? r.value.find("created")->as_string() : std::string();
    };
    const auto holds = [&](const std::string& id, const char* what, const std::vector<double>& size, const std::vector<double>& center) {
        const jage::scene::Entity* e = o.s.active()->doc->find(jage::scene::LocalId::parse(id));
        if (e == nullptr || !e->components.contains("Collider")) return false;
        const j::Value& c = e->components.at("Collider");
        std::printf("    %s: %s\n", what, j::write(c).c_str());
        const auto is = [&](const char* key, const std::vector<double>& wanted, double absent) {
            const j::Value* v = c.find(key);
            for (std::size_t i = 0; i < 3; ++i) if (std::fabs((v != nullptr ? v->as_array()[i].as_double() : absent) - wanted[i]) > 1e-4) return false;
            return true;
        };
        return is("size", size, 1) && is("center", center, 0);
    };
    const auto add = [&](const std::string& id, const std::string& more) { return o.run("physics.collider.add", R"({"id": ")" + id + "\"" + more + "}").ok; };
    const std::string crate = place("[0, 0, 0]");
    JAGE_CHECK(add(crate, "") && holds(crate, "a crate", {2, 3, 4}, {0, 1.5, 0}));
    // in the object's own space: its turn and scale are the body's
    JAGE_CHECK(o.run("component.add", R"({"id": ")" + crate + R"(", "type": "Transform", "value": {"position": [3, 1, 0], "rotation": [0, 0.3826834, 0, 0.9238795], "scale": [2, 2, 2]}})").ok);
    JAGE_CHECK(add(crate, R"(, "shape": "Box")") && holds(crate, "turned and twice as large", {2, 3, 4}, {0, 1.5, 0}));
    JAGE_CHECK(add(crate, R"(, "shape": "Sphere")") && holds(crate, "a sphere", {4, 4, 4}, {0, 1.5, 0}));
    JAGE_CHECK(add(crate, R"(, "shape": "Capsule")") && holds(crate, "a capsule", {4, 3, 4}, {0, 1.5, 0}));
    // a mesh's size is its scale, and a size the caller gives stays as it is
    JAGE_CHECK(add(crate, R"(, "shape": "Mesh")") && holds(crate, "a mesh", {1, 1, 1}, {0, 0, 0}));
    JAGE_CHECK(add(crate, R"(, "size": [1, 1, 2])") && holds(crate, "a given size", {1, 1, 2}, {0, 0, 0}));
    const std::string house = o.create("House", "[0, 0, 0]"), left = place("[10, 0, 0]"), right = place("[14, 3, 0]");
    for (const std::string& id : {left, right}) JAGE_CHECK(o.run("entity.reparent", R"({"id": ")" + id + R"(", "parent": ")" + house + R"("})").ok);
    JAGE_CHECK(add(house, "") && holds(house, "a house of two", {6, 6, 4}, {12, 3, 0}));
    // the Create menu's plane and cube take their own form: the model stands with its feet on the plane, the cube lies on it
    const auto made = [&](const char* kind, const char* at) {
        const ed::CommandResult r = o.run("object.create", std::string(R"({"kind": ")") + kind + R"(", "position": )" + at + "}");
        return r.ok ? r.value.find("created")->as_string() : std::string();
    };
    const std::string plane = made("plane", "[0, 3, 40]"), cube = made("cube", "[4, 5, 40]"), falling = place("[0, 5, 40]");
    JAGE_CHECK(add(plane, "") && holds(plane, "a plane", {1, 1, 1}, {0, 0, 0}));
    for (const std::string& id : {falling, cube}) JAGE_CHECK(o.run("physics.body.add", R"({"id": ")" + id + R"("})").ok);
    JAGE_CHECK(holds(falling, "a body", {2, 3, 4}, {0, 1.5, 0}));
    JAGE_CHECK(o.run("physics.drop", R"({"ids": [")" + falling + R"(", ")" + cube + R"("]})").ok);
    std::printf("    on the plane at 3 m: the model's feet at %.3f m, the cube's middle at %.3f m\n", static_cast<double>(o.y(falling)), static_cast<double>(o.y(cube)));
    JAGE_CHECK(std::fabs(o.y(falling) - 3) < 0.03f && std::fabs(o.y(cube) - 3.5f) < 0.03f);
    // a greybox without a collider of its own, a shape the caller names and a flat model get the box
    JAGE_CHECK(add(cube, R"(, "shape": "Box")") && holds(cube, "a cube's box", {1, 1, 1}, {0, 0, 0}) && add(plane, R"(, "shape": "Box")") && holds(plane, "a plane's box", {10, 0.1, 10}, {0, -0.05, 0}));
    const std::string pane = o.run("model.place", R"({"path": "pane.obj"})").value.find("created")->as_string();
    JAGE_CHECK(add(pane, "") && holds(pane, "a flat model", {2, 0.01, 2}, {0, 0, 0}));
}

// Bug: Add Component in the Inspector gave a placed model a box of one metre around its origin, the menu's Add Collider fitted it.
JAGE_TEST(physics, a_collider_added_in_the_inspector_is_the_one_the_menu_adds) {
    Open o("two-ways");
    // 2 by 3 by 4 metres with the origin between its feet, and a flat one
    JAGE_CHECK(p::create_directories(p::join(o.root, "assets")) && p::write_text(p::join(o.root, "assets/crate.obj"),
        "v -1 0 -2\nv 1 0 -2\nv 1 3 -2\nv -1 3 -2\nv -1 0 2\nv 1 0 2\nv 1 3 2\nv -1 3 2\nf 1 4 3 2\nf 5 6 7 8\nf 1 2 6 5\nf 4 8 7 3\nf 1 5 8 4\nf 2 3 7 6\n") &&
        p::write_text(p::join(o.root, "assets/pane.obj"), "v -1 0 -1\nv 1 0 -1\nv 1 0 1\nv -1 0 1\nf 1 4 3 2\n"));
    JAGE_CHECK(o.run("asset.scan", "{}").ok);
    const auto place = [&](const char* file, const char* at) {
        const ed::CommandResult r = o.run("model.place", std::string(R"({"path": ")") + file + R"(", "position": )" + at + "}");
        if (!r.ok) std::printf("    model.place: %s\n", r.error.c_str());
        return r.ok ? r.value.find("created")->as_string() : std::string();
    };
    const auto collider = [&](const std::string& id) {
        const jage::scene::Entity* e = o.s.active()->doc->find(jage::scene::LocalId::parse(id));
        return e != nullptr && e->components.contains("Collider") ? j::write(e->components.at("Collider")) : std::string();
    };
    const auto holds = [&](const std::string& id, const std::vector<double>& size, const std::vector<double>& center) {
        const j::Value c = parse(collider(id));
        const auto is = [&](const char* key, const std::vector<double>& wanted, double absent) {
            const j::Value* v = c.find(key);
            for (std::size_t i = 0; i < 3; ++i) if (std::fabs((v != nullptr ? v->as_array()[i].as_double() : absent) - wanted[i]) > 1e-4) return false;
            return true;
        };
        return c.find("shape") != nullptr && is("size", size, 1) && is("center", center, 0);
    };
    const auto named = [](const std::string& id) { return "\"" + id + "\""; };
    // the selected objects, and the row Collider of the Inspector's Add Component
    const auto choose = [&](const std::string& ids) {
        if (!o.run("selection.set", R"({"ids": [)" + ids + "]}").ok) return false;
        const std::unique_ptr<ed::Panel> inspector = ed::make_panel("inspector");
        jage::ui::Document doc;
        inspector->build(o.s, doc.root());
        jage::ui::Element* const add = doc.root().find("inspector-add");
        if (add == nullptr || !add->on_change) return false;
        const std::string choices = add->attribute("choices");
        std::string_view rest = choices, text;
        std::string scratch;
        for (std::size_t i = 0; jage::ui::next_choice(rest, text, scratch); ++i) {
            if (text != "Collider") continue;
            add->set_selected_index(i);
            add->on_change(*add);
            return true;
        }
        return false;
    };
    const std::string first = place("crate.obj", "[0, 0, 0]"), second = place("crate.obj", "[9, 0, 0]"), pane = place("pane.obj", "[0, 0, 9]"), bare = o.create("Bare", "[0, 0, 0]");
    JAGE_CHECK(o.run("physics.collider.add", R"({"id": )" + named(first) + "}").ok && holds(first, {2, 3, 4}, {0, 1.5, 0}));
    const std::string menu = collider(first);
    JAGE_CHECK(choose(named(second)));
    std::printf("    the menu: %s\n    the Inspector: %s\n", menu.c_str(), collider(second).c_str());
    JAGE_CHECK(collider(second) == menu);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && collider(second).empty());
    // several objects in one step: each its own box, and one of a metre for what draws nothing
    JAGE_CHECK(choose(named(second) + ", " + named(pane) + ", " + named(bare)) && collider(second) == menu && holds(pane, {2, 0.01, 2}, {0, 0, 0}) && holds(bare, {1, 1, 1}, {0, 0, 0}));
    JAGE_CHECK(o.run("edit.undo", "{}").ok && collider(second).empty() && collider(pane).empty() && collider(bare).empty());
    // the list the menu's Add Component asks with
    const std::string add = R"({"type": "Collider", "id": )" + named(second);
    JAGE_CHECK(o.s.run("component.add", ed::person_params("component.add", parse(add + "}"))).ok && collider(second) == menu);
    // the command by itself keeps the defaults, and a value the caller gives stands
    JAGE_CHECK(o.run("component.add", add + "}").ok && holds(second, {1, 1, 1}, {0, 0, 0}));
    JAGE_CHECK(o.run("component.add", add + R"(, "fit": true, "value": {"size": [1, 1, 2]}})").ok && holds(second, {1, 1, 2}, {0, 0, 0}));
}

// Bug: a fitted box that became a Mesh kept its metres in `size`, which scales the mesh: a 3 m model had a collider 9 m high.
JAGE_TEST(physics, a_fitted_box_that_becomes_a_mesh_takes_the_mesh_as_it_is) {
    Open o("reshaped");
    JAGE_CHECK(p::create_directories(p::join(o.root, "assets")) && p::write_text(p::join(o.root, "assets/crate.obj"),
        "v -1 0 -2\nv 1 0 -2\nv 1 3 -2\nv -1 3 -2\nv -1 0 2\nv 1 0 2\nv 1 3 2\nv -1 3 2\nf 1 4 3 2\nf 5 6 7 8\nf 1 2 6 5\nf 4 8 7 3\nf 1 5 8 4\nf 2 3 7 6\n") && o.run("asset.scan", "{}").ok);
    const ed::CommandResult placed = o.run("model.place", R"({"path": "crate.obj", "position": [0, 0, 0]})");
    JAGE_CHECK(placed.ok);
    std::string mesh, id = placed.ok ? placed.value.find("created")->as_string() : std::string();
    for (const jage::assets::AssetRecord& r : o.s.assets()->records())
        for (const jage::assets::SubAsset& sub : r.subassets) if (sub.name.starts_with("mesh:")) mesh = sub.id.str();
    const auto set = [&](const char* field, const std::string& value) { return o.run("property.set", R"({"id": ")" + id + R"(", "type": "Collider", "field": ")" + field + R"(", "value": )" + value + "}").ok; };
    const auto holds = [&](const char* shape, const std::vector<double>& size, const std::vector<double>& center) {
        const jage::scene::Entity* e = o.s.active()->doc->find(jage::scene::LocalId::parse(id));
        if (e == nullptr || !e->components.contains("Collider")) return false;
        const j::Value& c = e->components.at("Collider");
        const auto is = [&](const char* key, const std::vector<double>& wanted, double absent) {
            const j::Value* v = c.find(key);
            for (std::size_t i = 0; i < 3; ++i) if (std::fabs((v != nullptr ? v->as_array()[i].as_double() : absent) - wanted[i]) > 1e-4) return false;
            return true;
        };
        return c.find("shape")->as_string() == shape && is("size", size, 1) && is("center", center, 0);
    };
    // the height a ray from above finds the collider at
    const auto top = [&](const char* what) {
        const ed::CommandResult r = o.run("physics.raycast", R"({"origin": [0.1, 30, 0.1], "direction": [0, -1, 0]})");
        const j::Value* d = r.ok ? r.value.find("distance") : nullptr;
        const double y = d != nullptr ? 30 - d->as_double() : -1000;
        std::printf("    %s: its top is at %.3f m\n", what, y);
        return y;
    };
    JAGE_CHECK(o.run("physics.collider.add", R"({"id": ")" + id + R"("})").ok && set("mesh", "\"" + mesh + "\"") && holds("Box", {2, 3, 4}, {0, 1.5, 0}) && std::fabs(top("the fitted box") - 3) < 1e-3);
    for (const char* shape : {"Mesh", "Convex"}) {
        const std::string named = std::string("\"") + shape + "\"";
        JAGE_CHECK(set("shape", named) && holds(shape, {1, 1, 1}, {0, 0, 0}) && std::fabs(top(shape) - 3) < 1e-3);
        JAGE_CHECK(o.run("edit.undo", "{}").ok && holds("Box", {2, 3, 4}, {0, 1.5, 0}));
    }
    // a scale of the person's own stays between the two, and the way back fits the box again
    JAGE_CHECK(set("shape", "\"Mesh\"") && set("size", "[2, 2, 2]") && set("shape", "\"Convex\"") && holds("Convex", {2, 2, 2}, {0, 0, 0}));
    JAGE_CHECK(set("shape", "\"Box\"") && holds("Box", {2, 3, 4}, {0, 1.5, 0}) && set("size", "[2, 5, 4]") && set("shape", "\"Capsule\"") && holds("Capsule", {2, 5, 4}, {0, 1.5, 0}));
    JAGE_CHECK(set("shape", "\"Mesh\"") && o.run("property.reset", R"({"ids": [")" + id + R"("], "type": "Collider", "field": "shape"})").ok && holds("Box", {2, 3, 4}, {0, 1.5, 0}));
    // an instance whose prefab holds the box
    JAGE_CHECK(o.run("prefab.create", R"({"ids": [")" + id + R"("]})").ok);
    id.clear();
    for (const jage::scene::LocalId e : o.s.active()->doc->all()) if (const auto& prefab = o.s.active()->doc->find(e)->prefab; prefab != nullptr && prefab->path.starts_with("prefabs/")) id = e.str();
    JAGE_CHECK(!id.empty() && set("shape", "\"Mesh\"") && std::fabs(top("an instance of a prefab") - 3) < 1e-3);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && std::fabs(top("the instance's box") - 3) < 1e-3);
}

// Bug: a shape of the Create menu had no collider, so everything fell through a made Plane.
JAGE_TEST(physics, a_made_plane_holds_a_made_cube_without_a_further_step) {
    Open o("made");
    const auto entity = [&](const std::string& id) { return o.s.active()->doc->find(jage::scene::LocalId::parse(id)); };
    const auto solid = [&](const std::string& id) {
        const jage::scene::Entity* e = entity(id);
        const j::Value* shape = e != nullptr && e->components.contains("Collider") ? e->components.at("Collider").find("shape") : nullptr;
        return shape != nullptr && shape->as_string() == "Csg";
    };
    const auto made = [&](const std::string& kind, const char* at, const std::string& parent = {}) {
        const ed::CommandResult r = o.run("object.create", R"({"kind": ")" + kind + R"(", "position": )" + at + (parent.empty() ? "}" : R"(, "parent": ")" + parent + "\"}"));
        return r.ok ? r.value.find("created")->as_string() : std::string();
    };
    for (const char* kind : {"sphere", "cylinder", "cone", "wedge", "stairs", "plane", "cube"}) {
        const std::size_t entities = o.s.active()->doc->entity_count();
        const bool is = solid(made(kind, "[0, 0, 0]"));
        std::printf("    %s: %s\n", kind, is ? "Csg" : "no collider");
        JAGE_CHECK(is && o.run("edit.undo", "{}").ok && o.s.active()->doc->entity_count() == entities);
    }
    const std::string plane = made("plane", "[0, 3, 0]"), cube = made("cube", "[1, 5, 1]");
    // Add Collider on a made shape leaves it as it is
    JAGE_CHECK(o.run("physics.collider.add", R"({"id": ")" + cube + R"("})").ok && solid(cube));
    JAGE_CHECK(o.run("physics.body.add", R"({"id": ")" + cube + R"("})").ok && o.run("physics.drop", R"({"ids": [")" + cube + R"("]})").ok);
    std::printf("    dropped onto the plane at 3 m, the cube's middle stands at %.3f m\n", static_cast<double>(o.y(cube)));
    JAGE_CHECK(std::fabs(o.y(cube) - 3.5f) < 0.03f && std::fabs(o.y(plane) - 3) < 1e-6f);
    // a shape made below a figure is solid as well, and he walks as before
    const std::string figure = o.create("Figure", "[-3, 3.05, -4.5]");
    JAGE_CHECK(o.run("component.add", R"({"id": ")" + figure + R"(", "type": "CharacterMotor"})").ok);
    const auto walk = [&] {
        ed::DocumentWorld w;
        std::string error;
        if (!w.build(o.s, error)) return jage::schema::Vec3{};
        const jage::ecs::Entity e = w.inst.entities.at(jage::scene::LocalId::parse(figure));
        jage::physics::MotorInput run;
        run.y = 1;
        for (int i = 0; i < 90; ++i) { (void)jage::physics::motor_step(w.world, e, run, 1.0f / 60); jage::physics::step(w.world, 1.0f / 60); }
        const auto at = w.world.get_read<jage::scene::Transform>(e)->position;
        return jage::schema::Vec3{at.x, at.y, at.z};
    };
    const jage::schema::Vec3 alone = walk();
    JAGE_CHECK(solid(made("cube", "[0, 0.9, 0]", figure)));
    const jage::schema::Vec3 with = walk();
    std::printf("    a figure walks from -4.500 m to %.3f m, with a made cube below it to %.3f m\n", static_cast<double>(alone.z), static_cast<double>(with.z));
    JAGE_CHECK(alone.z > 0 && std::memcmp(&alone, &with, sizeof alone) == 0);
}

// Bug: a made shape with a collider of its own took away the body of the shape it was a cutter of.
JAGE_TEST(physics, a_made_shape_that_cuts_another_leaves_it_its_body) {
    Open o("cutter");
    const auto solid = [&](const std::string& id) { const jage::scene::Entity* e = o.s.active()->doc->find(jage::scene::LocalId::parse(id)); return e != nullptr && e->components.contains("Collider"); };
    const auto made = [&](const char* kind, const char* at, const std::string& parent = {}) {
        const ed::CommandResult r = o.run("object.create", std::string(R"({"kind": ")") + kind + R"(", "position": )" + at + (parent.empty() ? "}" : R"(, "parent": ")" + parent + "\"}"));
        return r.ok ? r.value.find("created")->as_string() : std::string();
    };
    const auto cut = [&](const char* way, const std::string& body, const std::string& cutter) {
        JAGE_CHECK(o.run("property.set", R"({"id": ")" + cutter + R"(", "type": "CsgCombine", "field": "operation", "value": "Subtract"})").ok);
        JAGE_CHECK(o.run("physics.body.add", R"({"id": ")" + body + R"("})").ok && o.run("physics.drop", R"({"ids": [")" + body + R"("]})").ok);
        std::printf("    %s: the cut cube fell from 5 m to %.3f m\n", way, static_cast<double>(o.y(body)));
        JAGE_CHECK(std::fabs(o.y(body) - 3.5f) < 0.03f);
    };
    (void)made("plane", "[0, 3, 0]");
    // made there, and dragged there from the root
    for (const char* way : {"made there", "entity.move", "entity.reparent"}) {
        const std::string body = made("cube", "[0, 5, 0]"), command = way;
        const bool there = command == "made there";
        const std::string cutter = there ? made("cube", "[0.5, 0.5, 0]", body) : made("cube", "[0.5, 5.5, 0]");
        JAGE_CHECK(solid(body) && solid(cutter) != there);
        const std::string which = command == "entity.move" ? R"({"ids": [")" + cutter + "\"]" : R"({"id": ")" + cutter + "\"";
        if (!there) JAGE_CHECK(o.run(way, which + R"(, "parent": ")" + body + "\"}").ok && !solid(cutter) && o.run("edit.undo", "{}").ok && solid(cutter) && o.run("edit.redo", "{}").ok);
        cut(way, body, cutter);
        // out again it is a solid shape of its own
        if (!there) JAGE_CHECK(o.run(way, which + R"(, "parent": ""})").ok && solid(cutter));
        JAGE_CHECK(o.run("entity.delete", R"({"ids": [")" + body + "\"" + (there ? std::string() : R"(, ")" + cutter + "\"") + "]}").ok);
    }
    // a row dragged there from another open scene, and a copy of a part pasted where its greybox is not
    const std::string loose = made("cube", "[0.5, 5.5, 0]");
    std::string error;
    JAGE_CHECK(o.s.save_all(error) && o.run("scene.new", R"({"name": "other", "camera_and_light": false})").ok && (o.s.document("main") != nullptr || o.s.open_scene("main", error) != nullptr));
    o.s.set_active("other");
    (void)made("plane", "[0, 3, 0]");
    const std::string body = made("cube", "[0, 5, 0]");
    JAGE_CHECK(o.run("entity.to_scene", R"({"from": "main", "to": "other", "ids": [")" + loose + R"("], "parent": ")" + body + "\"}").ok);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && o.s.document("main")->doc->find(jage::scene::LocalId::parse(loose)) != nullptr && o.run("edit.redo", "{}").ok);
    const std::string part = o.s.active()->doc->find(jage::scene::LocalId::parse(body))->children.back().str();
    JAGE_CHECK(!solid(part));
    cut("entity.to_scene", body, part);
    JAGE_CHECK(o.run("entity.copy", R"({"ids": [")" + made("cube", "[0, 0.5, 0.5]", body) + "\"]}").ok);
    o.s.set_active("main");
    JAGE_CHECK(o.run("entity.paste", "{}").ok && o.s.active()->name == "main" && solid(o.s.primary().str()));
}

// Acceptance: an added joint takes the other frame where it stands, holds a dropped body and goes with one undo.
JAGE_TEST(physics, a_joint_holds_a_dropped_body_where_it_was_added_and_undo_takes_it_back) {
    Open o("joint");
    const std::string anchor = o.create("Anchor", "[0, 5, 0]");
    const std::string bob = o.create("Bob", "[1, 5, 0]");
    JAGE_CHECK(o.run("physics.collider.add", R"({"id": ")" + anchor + R"(", "size": [0.2, 0.2, 0.2]})").ok);
    JAGE_CHECK(o.run("physics.body.add", R"({"id": ")" + bob + R"(", "shape": "Sphere"})").ok);
    JAGE_CHECK(!o.run("physics.joint.add", R"({"id": ")" + bob + R"(", "kind": "Spring"})").ok);
    const std::uint64_t edits = o.s.edit_count();
    const ed::CommandResult joint = o.run("physics.joint.add", R"({"id": ")" + bob + R"(", "body": ")" + anchor + R"(", "anchor": [-1, 0, 0]})");
    const j::Value* at = joint.ok ? joint.value.find("joint")->find("anchor_b") : nullptr;
    JAGE_CHECK(at != nullptr && std::fabs(at->as_array()[0].as_double()) < 1e-6 && std::fabs(at->as_array()[1].as_double()) < 1e-6 && o.s.edit_count() == edits + 1);
    JAGE_CHECK(o.run("physics.drop", R"({"ids": [")" + bob + R"("], "seconds": 2})").ok);
    const jage::scene::Entity* e = o.s.active()->doc->find(jage::scene::LocalId::parse(bob));
    const j::Value& pos = *e->components.at("Transform").find("position");
    const double x = pos.as_array()[0].as_double(), y = pos.as_array()[1].as_double();
    std::printf("    the jointed bob after the drop: %.4f %.4f, %.4f m from its point\n", x, y, std::sqrt(x * x + (y - 5) * (y - 5)));
    JAGE_CHECK(y < 5 && std::fabs(std::sqrt(x * x + (y - 5) * (y - 5)) - 1) < 0.02);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && o.run("edit.undo", "{}").ok);
    JAGE_CHECK(!o.s.active()->doc->find(jage::scene::LocalId::parse(bob))->components.contains("Joint"));
}

// Acceptance: a slider with a motor and a rope as long as its gap come from one command each, and a motor on a point is refused.
JAGE_TEST(physics, a_driven_slider_and_a_rope_of_the_gap_are_added_by_the_joint_command) {
    Open o("slider");
    const std::string lift = o.create("Lift", "[0, 5, 0]"), bob = o.create("Bob", "[3, 5, 0]");
    for (const std::string& id : {lift, bob}) JAGE_CHECK(o.run("physics.body.add", R"({"id": ")" + id + R"(", "shape": "Box"})").ok);
    JAGE_CHECK(!o.run("physics.joint.add", R"({"id": ")" + bob + R"(", "kind": "Point", "motor": "Velocity"})").ok);
    const ed::CommandResult slider = o.run("physics.joint.add", R"({"id": ")" + lift + R"(", "kind": "Slider", "travel_min": 0, "travel_max": 3, "motor": "Velocity", "motor_speed": 0.5, "break_force": 5000})");
    const ed::CommandResult rope = o.run("physics.joint.add", R"({"id": ")" + bob + R"(", "kind": "Distance", "anchor_b": [3, 9, 0]})");
    JAGE_CHECK(slider.ok && rope.ok);
    if (!slider.ok || !rope.ok) return;
    const j::Value &s = *slider.value.find("joint"), &r = *rope.value.find("joint");
    JAGE_CHECK(s.find("travel_max")->as_double() == 3 && s.find("motor")->as_string() == "Velocity" && s.find("motor_speed")->as_double() == 0.5 && s.find("break_force")->as_double() == 5000);
    JAGE_CHECK(r.find("travel_min")->as_double() == 0 && std::fabs(r.find("travel_max")->as_double() - 4) < 1e-5);
    JAGE_CHECK(o.s.active()->doc->find(jage::scene::LocalId::parse(lift))->components.contains("Joint"));
}

// Bug: a ray's world, kept by the session until exit, was destroyed after tween's registry mutex: the editor's end aborted.
JAGE_TEST(physics, a_process_that_kept_a_rays_world_ends_with_exit_code_0) {
    Open o("exit");
    JAGE_CHECK(o.run("physics.collider.add", R"({"id": ")" + o.create("Floor", "[0, -0.5, 0]") + R"(", "size": [20, 1, 20]})").ok && o.run("scene.save", "{}").ok);
    const std::vector<std::string_view> ray = {"edit", "physics.raycast", "--project", o.root, "--scene", "main", "origin=[0,10,0]", "direction=[0,-1,0]"};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, ray, r));
    std::printf("    exit %d signal %d %s%s\n", r.exit_code, r.signal, r.stdout_text.c_str(), r.stderr_text.c_str());
    JAGE_CHECK(r.exit_code == 0 && r.signal == 0 && parse(r.stdout_text).find("hit") != nullptr && parse(r.stdout_text).find("hit")->as_bool());
}

// Every module's world destroy hook on a world that ends after the module's statics.
JAGE_TEST(physics, a_world_that_outlives_every_modules_statics_ends_quietly) {
    const std::vector<std::string_view> child = {"world-at-exit"};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), child, r));
    std::printf("    exit %d signal %d %s%s\n", r.exit_code, r.signal, r.stdout_text.c_str(), r.stderr_text.c_str());
    JAGE_CHECK(r.exit_code == 0 && r.signal == 0 && r.stdout_text.find("stepped") != std::string::npos);
}

// Acceptance: a hinge on a turned body gets body B's frame in B's space, and an entity without a body takes no joint.
JAGE_TEST(physics, a_hinge_to_a_turned_body_gets_the_frame_in_its_space_and_bodiless_entities_are_refused) {
    Open o("hinge");
    const std::string post = o.create("Post", "[0, 5, 0]");
    const std::string door = o.create("Door", "[1, 5, 0]");
    const std::string empty = o.create("Empty", "[3, 5, 0]");
    JAGE_CHECK(o.run("component.add", R"({"id": ")" + post + R"(", "type": "Transform", "value": {"position": [0, 5, 0], "rotation": [0, 0.70710678, 0, 0.70710678]}})").ok);
    JAGE_CHECK(o.run("physics.collider.add", R"({"id": ")" + post + R"(", "size": [0.2, 0.2, 0.2]})").ok);
    JAGE_CHECK(o.run("physics.body.add", R"({"id": ")" + door + R"(", "shape": "Box"})").ok);
    JAGE_CHECK(!o.run("physics.joint.add", R"({"id": ")" + door + R"(", "body": ")" + empty + R"("})").ok);
    JAGE_CHECK(!o.run("physics.joint.add", R"({"id": ")" + empty + R"(", "body": ")" + post + R"("})").ok);
    const ed::CommandResult hinge = o.run("physics.joint.add", R"({"id": ")" + door + R"(", "body": ")" + post + R"(", "kind": "Hinge", "anchor": [-0.5, 0, 0], "rotation": [0, 0, 0.70710678, 0.70710678]})");
    JAGE_CHECK(hinge.ok);
    if (!hinge.ok) return;
    const j::Value& jv = *hinge.value.find("joint");
    const auto num = [&](const char* field, std::size_t i) { return jv.find(field)->as_array()[i].as_double(); };
    const double qx = num("rotation_b", 0), qy = num("rotation_b", 1), qz = num("rotation_b", 2), qw = num("rotation_b", 3);
    // +x and +y of rotation_b: the hinge axis is world +y, which the turned post keeps as +y; the normal, world -x, is the post's -z
    const double ax[3] = {1 - 2 * (qy * qy + qz * qz), 2 * (qx * qy + qw * qz), 2 * (qx * qz - qw * qy)};
    const double ay[3] = {2 * (qx * qy - qw * qz), 1 - 2 * (qx * qx + qz * qz), 2 * (qy * qz + qw * qx)};
    std::printf("    hinge frame on the post: anchor %.4f %.4f %.4f, axis %.4f %.4f %.4f, normal %.4f %.4f %.4f\n", num("anchor_b", 0), num("anchor_b", 1), num("anchor_b", 2), ax[0], ax[1], ax[2], ay[0], ay[1], ay[2]);
    JAGE_CHECK(std::fabs(num("anchor_b", 0)) < 1e-5 && std::fabs(num("anchor_b", 1)) < 1e-5 && std::fabs(num("anchor_b", 2) - 0.5) < 1e-5);
    JAGE_CHECK(std::fabs(ax[0]) < 1e-5 && std::fabs(ax[1] - 1) < 1e-5 && std::fabs(ax[2]) < 1e-5);
    JAGE_CHECK(std::fabs(ay[0]) < 1e-5 && std::fabs(ay[1]) < 1e-5 && std::fabs(ay[2] + 1) < 1e-5);
    const ed::CommandResult info = o.run("physics.info", "{}");
    JAGE_CHECK(info.ok && info.value.find("joints") != nullptr && info.value.find("joints")->find("Hinge") != nullptr && info.value.find("joints")->find("Hinge")->as_int() == 1);
}

// Acceptance: a fixed joint added to a turned body under a mirrored parent holds the body's pose through a drop.
JAGE_TEST(physics, a_fixed_joint_under_a_mirrored_parent_holds_the_pose_it_was_added_at) {
    Open o("mirror");
    const std::string mirror = o.create("Mirror", "[0, 3, 0]");
    JAGE_CHECK(o.run("component.add", R"({"id": ")" + mirror + R"(", "type": "Transform", "value": {"position": [0, 3, 0], "scale": [-1, 1, 1]}})").ok);
    const std::string crate = o.create("Crate", "[0, 0, 0]");
    JAGE_CHECK(o.run("entity.reparent", R"({"id": ")" + crate + R"(", "parent": ")" + mirror + R"("})").ok);
    JAGE_CHECK(o.run("component.add", R"({"id": ")" + crate + R"(", "type": "Transform", "value": {"position": [1, 0, 0], "rotation": [0, 0.38268343, 0, 0.92387953]}})").ok);
    JAGE_CHECK(o.run("physics.body.add", R"({"id": ")" + crate + R"(", "shape": "Box"})").ok);
    JAGE_CHECK(o.run("physics.joint.add", R"({"id": ")" + crate + R"(", "kind": "Fixed"})").ok);
    JAGE_CHECK(o.run("physics.drop", R"({"ids": [")" + crate + R"("], "seconds": 1})").ok);
    const j::Value& t = o.s.active()->doc->find(jage::scene::LocalId::parse(crate))->components.at("Transform");
    const auto at = [&](const char* field, std::size_t i) { return t.find(field)->as_array()[i].as_double(); };
    const double dot = at("rotation", 1) * 0.38268343 + at("rotation", 3) * 0.92387953;
    std::printf("    mirrored crate after the drop: position %.4f %.4f %.4f, rotation %.4f %.4f %.4f %.4f\n", at("position", 0), at("position", 1), at("position", 2), at("rotation", 0), at("rotation", 1), at("rotation", 2), at("rotation", 3));
    JAGE_CHECK(std::fabs(std::fabs(dot) - 1) < 1e-3 && std::fabs(at("position", 0) - 1) < 1e-2 && std::fabs(at("position", 1)) < 1e-2);
}

// Acceptance: a loop of rays builds the physics world once; an edit, an undo or a new scene makes the next ray build it again.
JAGE_TEST(physics, rays_share_one_physics_world_until_the_session_changes) {
    Open o("rays");
    const std::string floor = o.create("Floor", "[0, -0.5, 0]");
    JAGE_CHECK(o.run("physics.collider.add", R"({"id": ")" + floor + R"(", "size": [20, 1, 20]})").ok);
    for (int i = 0; i < 200; ++i) {
        const std::string at = "[" + std::to_string(i % 20 * 3) + ", 1, " + std::to_string(i / 20 * 3 + 20) + "]";
        JAGE_CHECK(o.run("physics.collider.add", R"({"id": ")" + o.create(("Box" + std::to_string(i)).c_str(), at.c_str()) + R"(", "size": [1, 2, 1]})").ok);
    }
    auto ray = [&](int i) {
        const ed::CommandResult r = o.run("physics.raycast", R"({"origin": [)" + std::to_string(i % 5) + R"(, 10, 0], "direction": [0, -1, 0]})");
        JAGE_CHECK(r.ok && r.value.find("hit") != nullptr && r.value.find("hit")->as_bool());
        return r.value.find("world") != nullptr ? r.value.find("world")->as_string() : std::string();
    };
    const std::int64_t t0 = p::monotonic_ns();
    JAGE_CHECK(ray(0) == "built");
    const std::int64_t t1 = p::monotonic_ns();
    for (int i = 1; i <= 20; ++i) JAGE_CHECK(ray(i) == "reused");
    const std::int64_t t2 = p::monotonic_ns();
    std::printf("physics.raycast: first ray %.0f us, then %.0f us each\n", static_cast<double>(t1 - t0) / 1000.0, static_cast<double>(t2 - t1) / 1000.0 / 20.0);
    (void)o.create("Other", "[5, 0, 0]");
    JAGE_CHECK(ray(0) == "built" && ray(1) == "reused");
    JAGE_CHECK(o.run("edit.undo", "{}").ok);
    JAGE_CHECK(ray(0) == "built" && ray(1) == "reused");
}

// Acceptance (manuals 30, 32 and 35): in play mode audio's rays and the foot probes hit the scene's static colliders, not its bodies,
// and the project's gravity applies; stop gives the queries back.
JAGE_TEST(physics, play_mode_binds_gravity_audio_rays_and_foot_probes) {
    Open o("audio");
    o.s.project()->settings().set("physics", parse(R"({"gravity": [0, -3.5, 0]})"));
    const std::string wall = o.create("Wall", "[3, 0, 0]");
    const std::string crate = o.create("Crate", "[1.5, 0, 0]");
    JAGE_CHECK(o.run("physics.collider.add", R"({"id": ")" + wall + R"(", "size": [0.5, 6, 6]})").ok);
    JAGE_CHECK(o.run("physics.body.add", R"({"id": ")" + crate + R"("})").ok);
    jage::audio::Engine& e = jage::audio::engine();
    std::string error;
    jage::audio::EngineDesc d;
    d.device = "null";
    JAGE_CHECK(e.running() || e.start(d, error));
    JAGE_CHECK(o.run("play.start", "{}").ok && o.run("play.step", "{}").ok);
    const jage::audio::Vec3 origin{0, 0, 0}, x{1, 0, 0};
    float hit = 0;
    JAGE_CHECK(e.ray(origin, x, 10, ~0u, hit) && std::fabs(hit - 2.75f) < 1e-3f);  // the wall, through the crate's body
    jage::physics::Vec3 foot{}, normal{};
    JAGE_CHECK(jage::animation::probe_ground(*o.s.world(), {3.4f, 1, 0}, {2.4f, 1, 0}, foot, normal) && std::fabs(foot.x - 3.25f) < 1e-3f && normal.x > 0.99f);
    JAGE_CHECK(jage::physics::gravity(*o.s.world()).y == -3.5f);
    JAGE_CHECK(o.run("play.stop", "{}").ok);
    JAGE_CHECK(!e.ray(origin, x, 10, ~0u, hit));
}

// Bug: a session that opened, closed or ended beside a playing one gave that one its own settings or the engine's.
JAGE_TEST(physics, a_session_beside_a_playing_one_leaves_its_settings_alone) {
    namespace ph = jage::physics;
    const auto kept = [] { return ph::project_gravity().y == -3.5f && jage::sim::project_base_hz() == 50 && jage::scene::loaded_project_host().has_value(); };
    {
        Open a("plays");
        a.s.project()->settings().set("physics", parse(R"({"gravity": [0, -3.5, 0]})"));
        a.s.project()->settings().set("time", parse(R"({"base_rate_hz": 50})"));
        JAGE_CHECK(a.run("physics.body.add", R"({"id": ")" + a.create("Crate", "[0, 100, 0]") + R"("})").ok);
        Open b("closes");
        JAGE_CHECK(a.run("play.start", "{}").ok && a.s.simulation()->clock().base_hz == 50 && kept());
        b.s.close_project();
        JAGE_CHECK(kept());
        { Open c("ends"); JAGE_CHECK(kept() && c.s.sim_base_hz == jage::sim::kDefaultBaseHz); }
        JAGE_CHECK(kept());
        JAGE_CHECK(a.run("play.step", "{}").ok && ph::gravity(*a.s.world()).y == -3.5f);
        JAGE_CHECK(a.run("play.stop", "{}").ok);
    }
    JAGE_CHECK(ph::project_gravity().y == ph::PhysicsSettings{}.gravity.y && !jage::scene::loaded_project_host());
}

// Bug: closing the session that owned project settings cleared another open session's settings, and ~Session unloaded settings before play teardown.
JAGE_TEST(physics, closing_a_session_restores_anothers_settings_and_destruction_stops_before_unload) {
    namespace ph = jage::physics;
    const auto make_project = [](const std::string& folder, const char* settings_json) {
        std::string error;
        JAGE_CHECK(jage::scene::Project::create(folder, "demo", error));
        std::string text;
        j::Value doc;
        j::ParseError pe;
        const std::string file = p::join(folder, "project.json");
        JAGE_CHECK(p::read_text(file, text) && j::parse(text, doc, pe));
        doc.set("settings", parse(settings_json));
        JAGE_CHECK(p::write_text(file, j::write(doc)));
    };
    const jage::test::TempDir dir_a("settings-keep-a", false), dir_b("settings-keep-b", false);
    make_project(dir_a.path(), R"({"physics": {"gravity": [0, -3.5, 0]}, "time": {"base_rate_hz": 50}})");
    make_project(dir_b.path(), R"({"physics": {"gravity": [0, -1.5, 0]}, "time": {"base_rate_hz": 30}})");
    std::string error;
    {
        ed::Session a;
        a.autosave_enabled = false;
        JAGE_CHECK(a.open_project(dir_a.path(), error) && ph::project_gravity().y == -3.5f && jage::sim::project_base_hz() == 50);
        ed::Session b;
        b.autosave_enabled = false;
        JAGE_CHECK(b.open_project(dir_b.path(), error) && ph::project_gravity().y == -1.5f && jage::sim::project_base_hz() == 30);
        b.close_project();
        JAGE_CHECK(ph::project_gravity().y == -3.5f && jage::sim::project_base_hz() == 50 && jage::scene::loaded_project_host() == jage::scene::ProjectHost::Editor);
        {
            ed::Session c;
            c.autosave_enabled = false;
            JAGE_CHECK(c.open_project(dir_b.path(), error) && ph::project_gravity().y == -1.5f);
        }
        JAGE_CHECK(ph::project_gravity().y == -3.5f && jage::sim::project_base_hz() == 50 && jage::scene::loaded_project_host() == jage::scene::ProjectHost::Editor);
    }
    JAGE_CHECK(ph::project_gravity().y == ph::PhysicsSettings{}.gravity.y && !jage::scene::loaded_project_host());

    bool saw_stopping = false, host_at_stop = false, world_at_stop = false;
    float gravity_at_stop = 0.0f;
    {
        Open d("teardown-order");
        d.s.project()->settings().set("physics", parse(R"({"gravity": [0, -3.5, 0]})"));
        JAGE_CHECK(d.run("play.start", "{}").ok);
        (void)d.s.add_view_hook([&](ed::Session::ViewEvent ev) {
            if (ev != ed::Session::ViewEvent::PlayStopping) return;
            saw_stopping = true;
            gravity_at_stop = ph::project_gravity().y;
            host_at_stop = jage::scene::loaded_project_host().has_value();
            world_at_stop = d.s.world() != nullptr;
        });
    }
    JAGE_CHECK(saw_stopping && gravity_at_stop == -3.5f && host_at_stop && world_at_stop);
    JAGE_CHECK(ph::project_gravity().y == ph::PhysicsSettings{}.gravity.y && !jage::scene::loaded_project_host());
}

// Bug: stopping Play reset audio convolution to the project default and dropped the active quality tier's limit.
JAGE_TEST(physics, play_stop_keeps_active_audio_quality_tier_limits) {
    Open d("audio-tier-play-stop");
    d.s.project()->settings().set("audio", parse(R"({"convolution": true, "reverb_slots": 4})"));
    d.s.project()->settings().set("quality", parse(R"({"tiers": {"low": {"audio.convolution": false, "audio.reverb_slots": 2}}})"));
    JAGE_CHECK(d.run("play.start", "{}").ok);
    jage::audio::apply_quality_tier(d.s.project()->settings(), "low");
    JAGE_CHECK(d.run("play.stop", "{}").ok);
    JAGE_CHECK(!jage::audio::engine().convolution());
    d.s.close_project();
    JAGE_CHECK(jage::audio::engine().convolution());
}

// Bug: multiplayer play ran on the settings of the last open or play.
JAGE_TEST(physics, multiplayer_play_starts_on_the_projects_settings_as_they_stand) {
    Open o("net-settings");
    o.s.project()->settings().set("physics", parse(R"({"gravity": [0, -3.5, 0]})"));
    o.s.project()->settings().set("time", parse(R"({"base_rate_hz": 50})"));
    const ed::CommandResult r = o.run("net.play", R"({"clients": 1})");
    JAGE_CHECK(r.ok && o.s.net_play() != nullptr && o.s.net_play()->simulation().clock().base_hz == 50 && jage::physics::project_gravity().y == -3.5f);
    JAGE_CHECK(o.run("play.stop", "{}").ok);
}

JAGE_TEST(commands, soundscape_audition_uses_the_edit_scene_and_has_cli_and_mcp_twins) {
    Open o("soundscape");
    namespace audio = jage::audio;
    std::string error;
    auto& engine = audio::engine();
    audio::EngineDesc desc;
    desc.device = "offline";
    engine.stop();
    JAGE_CHECK(engine.start(desc, error));
    jage::assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 1;
    pcm.samples.assign(48000, 0.1f);
    audio::SoundGroupDesc g;
    g.id = "sea";
    g.params.loop = true;
    g.variations.push_back({audio::make_clip(pcm, audio::ClipFormat::Float32, "water", error)});
    const auto bed = engine.define_group(g);
    g.id = "cloth";
    g.params.loop = false;
    const auto shot = engine.define_group(g);
    const auto id = o.create("Cove", "[1,0,0]");
    JAGE_CHECK(o.run("component.add", R"({"id":")" + id + R"(","type":"AmbientEmitter","value":{"layers":[{"group":"sea"}]}})").ok);
    JAGE_CHECK(o.run("component.add", R"({"id":")" + id + R"(","type":"CharacterSoundProfile","value":{"water_depth":0,"cues":[{"event":"draw","group":"cloth"},{"event":"broken","group":"unknown"}]}})").ok);
    const auto edits = o.s.edit_count();
    const auto result = o.run("audio.soundscape", R"({"hour":22})");
    JAGE_CHECK(result.ok && result.value.find("emitters") && result.value.find("emitters")->as_int() == 1);
    JAGE_CHECK(engine.active_voices(bed) == 1);
    const auto heard = o.run("audio.soundscape", R"({"id":")" + id + R"(","event":"draw"})");
    JAGE_CHECK(heard.ok && heard.value.find("triggered") && heard.value.find("triggered")->as_int() == 1);
    JAGE_CHECK(!o.run("audio.soundscape", R"({"id":")" + id + R"(","event":"broken"})").ok);
    o.s.tick(0.01f);
    JAGE_CHECK(engine.active_voices(shot) == 1 && engine.active_voices(bed) == 1);
    JAGE_CHECK(!o.s.playing() && o.s.edit_count() == edits);
    JAGE_CHECK(!o.run("audio.soundscape", R"({"hour":25})").ok);
    ed::McpServer server(o.s);
    const std::string reply = server.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"audio.soundscape","arguments":{"stop":true}}})");
    JAGE_CHECK(reply.find("\"isError\":false") != std::string::npos);
    JAGE_CHECK(engine.active_voices(bed) == 0 && engine.active_voices(shot) == 0);
    p::ProcessResult res;
    const std::string_view args[] = {"edit", "audio.soundscape", "--project", o.root, "--scene", "main", "hour=22"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res) && parse(res.stdout_text).find("emitters") != nullptr);
}

// Bug: audio.parameters redefining a parameter's range reset its default to the range's minimum
JAGE_TEST(commands, audio_parameters_keeps_what_a_redefinition_leaves_out) {
    Open o("audio-parameters");
    JAGE_CHECK(o.run("audio.parameters", R"({"name": "game.speed", "min": 0, "max": 10, "default": 4})").ok);
    JAGE_CHECK(o.run("audio.parameters", R"({"name": "game.speed", "max": 20})").ok);
    const jage::audio::Engine& e = jage::audio::engine();
    const jage::audio::ParameterState st = e.parameter_state(e.find_parameter("game.speed"));
    std::printf("game.speed after a new max: %g to %g, default %g\n", static_cast<double>(st.min), static_cast<double>(st.max), static_cast<double>(st.default_value));
    JAGE_CHECK(st.min == 0.0f && st.max == 20.0f && st.default_value == 4.0f);
    JAGE_CHECK(o.run("audio.parameters", R"({"name": "game.speed", "default": 7})").ok);
    JAGE_CHECK(e.parameter_state(e.find_parameter("game.speed")).max == 20.0f && e.parameter_state(e.find_parameter("game.speed")).default_value == 7.0f);
}

// Bug: no command defined a bus, so a game's volume options needed a hand-written mixer document.
JAGE_TEST(commands, audio_bus_define_writes_the_mixer_document_and_keeps_what_a_call_leaves_out) {
    Open o("audio-bus");
    const std::string full = p::join(o.root, "assets/audio/main.mixer.json");
    JAGE_CHECK(p::create_directories(p::join(o.root, "assets/audio")));
    JAGE_CHECK(p::write_text(full, R"({"format": "jage-audio-mixer", "version": 1, "buses": [{"id": "svc-amb", "volume": 0.25}],
        "snapshots": [{"name": "quiet", "buses": [{"bus": "svc-voice", "volume_db": -6}]}], "exposed": {"AmbVolume": "svc-amb"}})"));
    const ed::CommandResult voice = o.run("audio.bus.define", R"({"bus": "svc-voice"})");
    if (!voice.ok) std::printf("audio.bus.define: %s\n", voice.error.c_str());
    JAGE_CHECK(voice.ok && voice.value.find("created")->as_bool());
    JAGE_CHECK(o.run("audio.bus.define", R"({"bus": "svc-music", "parent": "svc-voice", "volume": 0.5, "ducks": [{"target": "svc-amb", "duck_to": 0.4}]})").ok);
    const ed::CommandResult again = o.run("audio.bus.define", R"({"bus": "svc-music", "lowpass_hz": 8000})");
    JAGE_CHECK(again.ok && !again.value.find("created")->as_bool());
    std::string text;
    j::Value doc;
    j::ParseError pe;
    JAGE_CHECK(p::read_text(full, text) && j::parse(text, doc, pe));
    const j::Array& buses = doc.find("buses")->as_array();
    const j::Value* music = nullptr;
    for (const j::Value& b : buses) if (b.find("id")->as_string() == "svc-music") music = &b;
    std::printf("after the second define: %zu buses, svc-music %s\n", buses.size(), music != nullptr ? j::write(*music).c_str() : "missing");
    JAGE_CHECK(buses.size() == 3 && buses[0].find("volume")->as_double() == 0.25 && music != nullptr);
    JAGE_CHECK(music->find("parent")->as_string() == "svc-voice" && music->find("volume")->as_double() == 0.5 && music->find("lowpass_hz")->as_double() == 8000);
    JAGE_CHECK(music->find("ducks")->as_array().size() == 1 && music->find("ducks")->as_array()[0].find("target")->as_string() == "svc-amb");
    JAGE_CHECK(doc.find("snapshots")->as_array().size() == 1 && doc.find("exposed")->find("AmbVolume")->as_string() == "svc-amb");
    // a refusal leaves the document as it was, byte for byte
    for (const char* refused : {R"({"volume": 1})", R"({"bus": "x", "volume": "loud"})", R"({"bus": "x", "volume": 2})", R"({"bus": "x", "parent": "nowhere"})",
                                R"({"bus": "svc-voice", "parent": "svc-music"})", R"({"bus": "master", "parent": "svc-amb"})", R"({"bus": "x", "ducks": [{"target": "nowhere"}]})"}) {
        const ed::CommandResult r = o.run("audio.bus.define", refused);
        std::string now;
        JAGE_CHECK(!r.ok && p::read_text(full, now) && now == text);
    }
    const ed::CommandResult parent = o.run("audio.bus.remove", R"({"bus": "svc-voice"})");
    std::printf("removing a parent: %s\n", parent.error.c_str());
    JAGE_CHECK(!parent.ok && parent.error.find("svc-music (parent)") != std::string::npos && parent.error.find("snapshot quiet") != std::string::npos);
    JAGE_CHECK(!o.run("audio.bus.remove", R"({"bus": "svc-amb"})").ok);  // a duck target and an exposed volume
    std::string unchanged;
    JAGE_CHECK(p::read_text(full, unchanged) && unchanged == text);
    const ed::CommandResult leaf = o.run("audio.bus.remove", R"({"bus": "svc-music"})");
    JAGE_CHECK(leaf.ok && leaf.value.find("removed")->as_string() == "svc-music");
    // an entry written by hand without a parent sits under master, and its redefinition keeps it there
    const ed::CommandResult amb = o.run("audio.bus.define", R"({"bus": "svc-amb", "volume": 0.5})");
    std::printf("redefining a bus written without a parent: %s\n", amb.ok ? j::write(*amb.value.find("bus")).c_str() : amb.error.c_str());
    JAGE_CHECK(amb.ok && amb.value.find("bus")->find("parent")->as_string() == "master" && amb.value.find("bus")->find("volume")->as_double() == 0.5);
    // a running engine takes the one bus, its parents first where it lacks them, and keeps what the game set on the others
    jage::audio::Engine& e = jage::audio::engine();
    jage::audio::EngineDesc offline;
    offline.device = "offline";
    std::string audio_error;
    JAGE_CHECK(e.running() || e.start(offline, audio_error));
    e.reset();
    JAGE_CHECK(o.run("audio.bus.define", R"({"bus": "live-a", "volume": 0.5})").ok);
    const jage::audio::BusId live = e.find_bus("live-a");
    JAGE_CHECK(live != 0xFFFFFFFFu);
    e.set_bus_volume(live, 0.9f);
    JAGE_CHECK(o.run("audio.bus.define", R"({"bus": "live-b", "parent": "svc-voice"})").ok);
    float kept = -1;
    std::string under;
    for (const jage::audio::BusState& b : e.buses()) {
        if (b.id == "live-a") kept = b.volume;
        if (b.id == "live-b") under = b.parent;
    }
    std::printf("after defining live-b under svc-voice: live-a's volume %g (the game set 0.9), live-b's parent %s\n", static_cast<double>(kept), under.c_str());
    JAGE_CHECK(kept == 0.9f && under == "svc-voice" && e.find_bus("svc-voice") != 0xFFFFFFFFu);
    e.reset();
    // the MCP tools and the CLI twin, each `jage edit` its own process
    ed::McpServer server(o.s);
    const std::string tools = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    JAGE_CHECK(tools.find("\"name\":\"audio.bus.define\"") != std::string::npos && tools.find("\"name\":\"audio.bus.remove\"") != std::string::npos);
    JAGE_CHECK(server.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"audio.bus.define","arguments":{"bus":"svc-sfx"}}})").find("\"isError\":false") != std::string::npos);
    p::ProcessResult made, read;
    const std::string_view define[] = {"edit", "audio.bus.define", "--project", o.root, "bus=svc-ui", "volume=0.7"};
    j::Value first, second;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, define, made) && j::parse(made.stdout_text, first, pe) && first.find("created")->as_bool());
    const std::string_view again_cli[] = {"edit", "audio.bus.define", "--project", o.root, "bus=svc-ui"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, again_cli, read) && j::parse(read.stdout_text, second, pe));
    std::printf("a second process reads the bus back: %s\n", j::write(second).c_str());
    JAGE_CHECK(!second.find("created")->as_bool() && second.find("bus")->find("volume")->as_double() == 0.7);
}

// Acceptance (D26 section 6): every physics editor command is an MCP tool and a `jage edit` command with the same answer.
JAGE_TEST(physics, every_command_is_an_mcp_tool_and_a_cli_command) {
    Open o("mcp");
    ed::McpServer server(o.s);
    const std::string tools = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    for (const char* n : {"physics.body.add", "physics.collider.add", "physics.joint.add", "physics.drop", "physics.raycast", "physics.info", "traversal.query"}) JAGE_CHECK(tools.find(std::string("\"name\":\"") + n + "\"") != std::string::npos);
    const std::string reply = server.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"physics.info","arguments":{}}})");
    JAGE_CHECK(reply.find("\"isError\":false") != std::string::npos);
    p::ProcessResult res;
    const std::string_view args[] = {"edit", "physics.info", "--project", o.root, "--scene", "main"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res) && parse(res.stdout_text).find("backend") != nullptr);
}

// Acceptance (manual 32, "Traversal"): traversal.query answers the decision and the warp targets as JSON, the same through MCP
// and `jage edit`, and leaves its wires for the Traversal Query helper.
JAGE_TEST(physics, traversal_query_answers_the_decision_and_targets_and_leaves_its_wires) {
    Open o("traversal");
    const std::string floor = o.create("Floor", "[0, -0.25, 0]");
    const std::string block = o.create("Block", "[0, 0.75, 1.6]");
    JAGE_CHECK(o.run("physics.collider.add", R"({"id": ")" + floor + R"(", "size": [20, 0.5, 20]})").ok);
    JAGE_CHECK(o.run("physics.collider.add", R"({"id": ")" + block + R"(", "size": [3, 1.5, 2]})").ok);
    const ed::CommandResult r = o.run("traversal.query", R"({"origin": [0, 0, 0], "direction": [0, 0, 1]})");
    std::printf("    %s\n", j::write(r.value).c_str());
    JAGE_CHECK(r.ok && r.value.find("action")->as_string() == "Mantle" && r.value.find("obstacle")->as_string() == block && std::fabs(r.value.find("height")->as_double() - 1.5) < 1e-4 &&
               std::fabs(r.value.find("edge")->as_array()[2].as_double() - 0.6) < 1e-4 && r.value.find("targets")->as_array().size() == 2);
    const ed::TraversalOverlay* wires = ed::traversal_overlay(o.s);
    JAGE_CHECK(wires != nullptr && !wires->refused && wires->lines.size() > 10 && ed::helper_kind_on(o.s, ed::HelperKind::Traversal));
    const ed::CommandResult none = o.run("traversal.query", R"({"origin": [5, 0, -5], "direction": [0, 0, -1]})");
    JAGE_CHECK(none.ok && none.value.find("refusal")->as_string() == "NoObstacle" && ed::traversal_overlay(o.s)->refused);
    JAGE_CHECK(!o.run("traversal.query", R"({"origin": [0, 0, 0]})").ok && !o.run("traversal.query", R"({"origin": [0, 0, 0], "direction": [0, 0, 1], "id": ")" + floor + R"("})").ok);
    // with an id the query stands the capsule of that entity's CharacterMotor on the block, as the game's start does
    const std::string roof = o.create("Roof", "[0, 3.6, 1.6]"), tall = o.create("Tall", "[0, 0, 0]");
    JAGE_CHECK(o.run("physics.collider.add", R"({"id": ")" + roof + R"(", "size": [3, 0.2, 2]})").ok);
    JAGE_CHECK(o.run("component.add", R"({"id": ")" + tall + R"(", "type": "CharacterMotor", "value": {"height": 2.2}})").ok &&
               o.run("component.add", R"({"id": ")" + tall + R"(", "type": "Traversal", "value": {}})").ok);
    const std::string at = R"("origin": [0, 0, 0], "direction": [0, 0, 1])";
    const ed::CommandResult low = o.run("traversal.query", "{" + at + R"(, "id": ")" + tall + R"("})"), fits = o.run("traversal.query", "{" + at + "}");
    JAGE_CHECK(low.ok && low.value.find("refusal")->as_string() == "LowCeiling" && fits.ok && fits.value.find("action")->as_string() == "Mantle");
    ed::McpServer server(o.s);
    const std::string reply = server.handle(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"traversal.query","arguments":{"origin":[0,0,0],"direction":[0,0,1]}}})");
    JAGE_CHECK(reply.find("\"isError\":false") != std::string::npos && reply.find("Mantle") != std::string::npos);
    JAGE_CHECK(o.run("scene.save", "{}").ok);
    p::ProcessResult res;
    const std::string_view args[] = {"edit", "traversal.query", "--project", o.root, "--scene", "main", "origin=[0,0,0]", "direction=[0,0,1]"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res) && parse(res.stdout_text).find("action") != nullptr && parse(res.stdout_text).find("action")->as_string() == "Mantle");
}

namespace {
// the player tests' colliders fixture, files only (no index), in a temp project: a Mesh floor (z 30) and a Convex floor (z 40) on
// one glTF of two boxes, x -2..-1 and 1..2, top at y 1
jage::test::TempDir colliders_project(const char* tag) {
    jage::test::TempDir root_dir(tag, false);
    const std::string& root = root_dir.path();
    for (const char* f : {"project.json", "assets.manifest.json", "assets/colliders/pair.gltf", "scenes/Main/scene.json", "scenes/Main/objects/aaaaab.json", "scenes/Main/objects/aaaaac.json"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(JAGE_COLLIDERS_FIXTURE, f), bytes) && p::create_directories(p::parent_path(p::join(root, f))) && p::write_file(p::join(root, f), bytes));
    }
    return root_dir;
}
}  // namespace

// Bug: a Mesh or Convex collider naming a mesh asset had no shape in the editor's ray query, drop and play (nothing bound it), and
// then none for a mesh the editor had imported but not yet saved to the index on disk, which the binding read.
JAGE_TEST(physics, mesh_colliders_from_project_assets_have_their_shape_in_edit_and_play) {
    const jage::test::TempDir root_dir = colliders_project("mesh-colliders");
    const std::string& root = root_dir.path();
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error) && s.assets() != nullptr && s.run("scene.open", parse(R"({"name": "Main"})")).ok);
    if (s.assets() != nullptr) s.assets()->scan();  // the watcher's import, in memory
    JAGE_CHECK(!p::exists(p::join(root, "cache/index.json")));
    auto ray = [&](double x, double z) {
        const ed::CommandResult r = s.run("physics.raycast", parse("{\"origin\": [" + std::to_string(x) + ", 5, " + std::to_string(z) + "], \"direction\": [0, -1, 0], \"distance\": 10}"));
        const j::Value* d = r.ok && r.value.find("hit") != nullptr && r.value.find("hit")->as_bool() ? r.value.find("distance") : nullptr;
        return d != nullptr ? d->as_double() : -1.0;
    };
    // both primitives of the Mesh collider, nothing between them, the hull over both
    JAGE_CHECK(std::abs(ray(-1.5, 30) - 4) < 0.01 && std::abs(ray(1.5, 30) - 4) < 0.01 && ray(0, 30) < 0 && std::abs(ray(0, 40) - 4) < 0.01);
    // the play world binds them as well
    JAGE_CHECK(s.run("play.start", parse("{}")).ok && s.run("sim.step", parse(R"({"count": 2})")).ok && s.world() != nullptr);
    // the services bind from the session's database while it plays, and from none after
    JAGE_CHECK(sc::bindings::bound_assets() == s.assets());
    jage::physics::Hit h;
    if (s.world() != nullptr) {
        JAGE_CHECK(jage::physics::raycast(*s.world(), {1.5f, 5, 30}, {0, -1, 0}, 10, h) && std::abs(h.distance - 4) < 0.01f);
        JAGE_CHECK(jage::physics::raycast(*s.world(), {0, 5, 40}, {0, -1, 0}, 10, h) && std::abs(h.distance - 4) < 0.01f);
    }
    (void)s.run("play.stop", parse("{}"));
    JAGE_CHECK(sc::bindings::bound_assets() == nullptr);
    (void)p::remove_directory(root);
}

namespace {
using Results = std::map<std::string, std::string>;

// ServicesFixture.Calls.<method> of `assembly` on the world and simulation, its key=value lines; no JAGE_CHECK, it runs on any thread
bool fixture_call(const std::string& assembly, const char* method, jage::ecs::World& world, jage::sim::Simulation& sim, Results& out, std::string& error) {
    const jage::test::TempDir file_tmp_2(std::string("liveplay-out-") + method, false);
    const std::string& file = file_tmp_2.path();
    JageSim* bound = sc::bind(sim);
    char handles[2][24];
    std::snprintf(handles[0], sizeof handles[0], "%" PRIxPTR, reinterpret_cast<std::uintptr_t>(sc::handle(world)));
    std::snprintf(handles[1], sizeof handles[1], "%" PRIxPTR, reinterpret_cast<std::uintptr_t>(bound));
    const std::string argument = std::string(handles[0]) + '\0' + handles[1] + '\0' + file;
    std::int32_t result = -1;
    const bool called = sc::clr_call(assembly, "ServicesFixture.Calls, ServicesFixture", method, argument, result, error);
    sc::unbind(bound);
    std::string text;
    (void)p::read_text(file, text);
    (void)p::remove_file(file);
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = text.find('\n', at), eq = text.find('=', at);
        if (eq < end) out[text.substr(at, eq - at)] = text.substr(eq + 1, end - eq - 1);
        at = end == std::string::npos ? text.size() : end + 1;
    }
    if (called && result != 0) error = out.contains("error") ? out["error"] : "result " + std::to_string(result);
    return called && result == 0;
}

// the colliders fixture with the scene Late and the prefab Spawned drawing their glTFs, ServicesFixture.dll as the project's game code
jage::test::TempDir live_project(const char* tag, const std::string& fixture_dll) {
    jage::test::TempDir root_dir = colliders_project(tag);
    const std::string& root = root_dir.path();
    for (const char* f : {"assets/colliders/late.gltf", "assets/colliders/spawned.gltf", "scenes/Late/scene.json", "scenes/Late/objects/aaaaad.json", "prefabs/Spawned/scene.json",
                          "prefabs/Spawned/objects/aaaaae.json"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(JAGE_COLLIDERS_FIXTURE, f), bytes) && p::create_directories(p::parent_path(p::join(root, f))) && p::write_file(p::join(root, f), bytes));
    }
    auto edit = [&](const char* file, const std::string& find, const std::string& with) {
        std::string text;
        const std::size_t at = p::read_text(p::join(root, file), text) ? text.find(find) : std::string::npos;
        JAGE_CHECK(at != std::string::npos);
        if (at != std::string::npos) text.replace(at, find.size(), with);
        JAGE_CHECK(p::write_text(p::join(root, file), text));
    };
    edit("scenes/Late/objects/aaaaad.json", "\"components\": {", "\"components\": {\n    \"MeshRenderer\": { \"mesh\": \"c011de2c0ffee002\" },");
    edit("prefabs/Spawned/objects/aaaaae.json", "\"components\": {", "\"components\": {\n    \"MeshRenderer\": { \"mesh\": \"c011de2c0ffee003\" },");
    std::vector<std::uint8_t> dll;
    JAGE_CHECK(p::read_file(fixture_dll, dll) && p::create_directories(p::join(root, "code")) && p::write_file(p::join(root, "code/ServicesFixture.dll"), dll));
    edit("project.json", "\"player\": {", "\"player\": {\n      \"assemblies\": [\"code/ServicesFixture.dll\"],");
    return root_dir;
}

// pixels of a frame's top or bottom half that differ from the frame before anything was loaded or spawned
std::size_t drawn_in(const std::vector<std::uint8_t>& before, const std::vector<std::uint8_t>& after, std::uint32_t width, std::uint32_t height, bool top) {
    std::size_t n = 0;
    for (std::uint32_t y = top ? 0 : height / 2; y < (top ? height / 2 : height); ++y)
        for (std::uint32_t x = 0; x < width; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * width + x) * 4;
            if (std::abs(before[i] - after[i]) + std::abs(before[i + 1] - after[i + 1]) + std::abs(before[i + 2] - after[i + 2]) > 24) ++n;
        }
    return n;
}

// the play window's next frame after one editor frame, as the editor runs them: the session's tick, then the window's present
bool next_frame(ed::Session& s, jage::player::Host& window, std::vector<std::uint8_t>& rgba, std::uint32_t& width, std::uint32_t& height) {
    s.tick(1.0f / 60);
    window.capture_next_frame();
    window.present(1.0f / 60);
    return window.captured(rgba, width, height) && width > 0 && height > 0 && rgba.size() == static_cast<std::size_t>(width) * height * 4;
}

// steps the play window until async prefab and asset streams commit, plus one draw frame after upload releases held entities
bool settle_streamed_frame(ed::Session& s, jage::player::Host& window, std::vector<std::uint8_t>& rgba, std::uint32_t& width, std::uint32_t& height) {
    const std::int64_t until = p::monotonic_ns() + 15'000'000'000LL;
    bool ok = true;
    for (int f = 0; ok && f < 2; ++f) ok = next_frame(s, window, rgba, width, height);
    while (ok && (window.prefabs_pending() > 0 || window.assets_pending() > 0) && p::monotonic_ns() < until) {
        p::sleep_ns(1'000'000);
        ok = next_frame(s, window, rgba, width, height);
    }
    return ok && window.prefabs_pending() == 0 && window.assets_pending() == 0 && next_frame(s, window, rgba, width, height);
}
}  // namespace

JAGE_TEST(liveplay, saving_the_document_list_updates_prefab_handles_during_play) {
    Open o("play-prefab-list");
    JAGE_CHECK(o.run("play.start", "{}").ok && o.s.world() != nullptr);
    if (!o.s.world() || !o.s.project()) return;
    auto& world = *o.s.world();
    const auto handle = sc::api().prefab_handle("piece", 5);
    const auto spawn = [&] { return sc::api().entity_instantiate(sc::handle(world), handle); };
    JAGE_CHECK(spawn() == 0);
    jage::scene::Document doc;
    doc.set_name("piece");
    doc.set_prefab(true);
    doc.create("piece", {});
    std::string error;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(o.s.project()->add_document("piece", "prefab") && o.s.project()->save_document("piece", doc, issues, error));
    JAGE_CHECK(o.s.save_project(error));
    const auto copy = jage::ecs::Entity::from_id(spawn());
    JAGE_CHECK(world.alive(copy));
    JAGE_CHECK(o.s.project()->remove_document("piece") && o.s.save_project(error));
    JAGE_CHECK(spawn() == 0 && world.alive(copy));
    o.s.stop();
}

// Bug: editor play bound what scripts load and spawn from the index on disk, and the asset poll changed the session's database while
// services read it from managed threads; here a script in the real play session loads and spawns on unsaved imports, then races a poll
JAGE_TEST(liveplay, editor_play_binds_the_live_database_and_changes_it_only_under_the_services_lock) {
    std::string built;
    if (!jage::test::require_csharp_file("ServicesFixture.dll", built)) return;
    const jage::test::TempDir root_dir = live_project("liveplay", built);
    const std::string& root = root_dir.path();
    const std::string dll = p::join(root, "code/ServicesFixture.dll");
    {
        ed::Session s;
        s.autosave_enabled = false;
        std::string error;
        JAGE_CHECK(s.open_project(root, error) && s.assets() != nullptr && s.run("scene.open", parse(R"({"name": "Main"})")).ok);
        // a camera 11 m over the floors' tops, looking down: Late (z 50) in the frame's top half, Spawned (z 60) in its bottom half
        const ed::CommandResult cam = s.run("entity.create", parse(R"({"name": "Camera"})"));
        const std::string cid = cam.value.find("created") != nullptr ? cam.value.find("created")->as_string() : std::string();
        JAGE_CHECK(s.run("component.add", parse(R"({"id": ")" + cid + R"(", "type": "Transform", "value": {"position": [0, 12, 55], "rotation": [-0.70710678, 0, 0, 0.70710678]}})")).ok);
        JAGE_CHECK(s.run("component.add", parse(R"({"id": ")" + cid + R"(", "type": "Camera", "value": {}})")).ok);
        if (s.assets() != nullptr) s.assets()->scan();  // the watcher's import, in memory
        JAGE_CHECK(!p::exists(p::join(root, "cache/index.json")));
        const bool playing = s.run("play.start", parse("{}")).ok && s.world() != nullptr && s.simulation() != nullptr;
        JAGE_CHECK(playing);
        JAGE_CHECK(sc::bindings::bound_assets() == s.assets());
        JAGE_CHECK(s.scripts() != nullptr && std::ranges::any_of(s.scripts()->units(), [](const auto& u) { return u.name == "ServicesFixture"; }));
        std::unique_ptr<jage::player::Host> window;
        if (playing && s.assets() != nullptr) {
            // the play window, offscreen, where a GPU is; a Null device (Linux CI) opens none and checks the rest
            jage::player::Options o;
            o.window = false;
            o.width = 320;
            o.height = 180;
            o.high_dpi = false;
            o.pipelined = false;
            window = std::make_unique<jage::player::Host>(o);
            std::string werr;
            if (!window->attach(*s.world(), *s.simulation(), root, s.play_document(), werr)) { std::printf("    no play window: %s\n", werr.c_str()); window.reset(); }
            std::vector<std::uint8_t> before, after;
            std::uint32_t w = 0, hgt = 0, w2 = 0, hgt2 = 0;
            for (int f = 0; window && f < 2; ++f) JAGE_CHECK(next_frame(s, *window, before, w, hgt));
            Results r;
            std::string cerr;
            const bool called = fixture_call(dll, "LiveAssets", *s.world(), *s.simulation(), r, cerr);
            if (!called) std::printf("    LiveAssets: %s\n", cerr.c_str());
            JAGE_CHECK(called && r["loaded"] == "True" && r["spawned"] == "True");
            if (window) JAGE_CHECK(settle_streamed_frame(s, *window, after, w2, hgt2));
            else for (int f = 0; f < 3; ++f) s.tick(1.0f / 60);
            jage::physics::Hit h;
            const bool late = jage::physics::raycast(*s.world(), {1.5f, 5, 50}, {0, -1, 0}, 10, h) && std::abs(h.distance - 4) < 0.01f;
            const bool spawned = jage::physics::raycast(*s.world(), {1.5f, 5, 60}, {0, -1, 0}, 10, h) && std::abs(h.distance - 4) < 0.01f;
            std::size_t top = 0, bottom = 0;
            if (window) {
                JAGE_CHECK(w == w2 && hgt == hgt2 && before.size() == after.size());
                if (w == w2 && hgt == hgt2 && before.size() == after.size() && !before.empty()) { top = drawn_in(before, after, w, hgt, true); bottom = drawn_in(before, after, w, hgt, false); }
                for (const std::string& i : window->report().issues) std::printf("    play window: %s\n", i.c_str());
                JAGE_CHECK(std::ranges::none_of(window->report().issues, [](const std::string& i) { return i.find("assets of") != std::string::npos; }));
            }
            std::printf("    late ray %d, spawned ray %d, drawn pixels: Late %zu, Spawned %zu (play window %d)\n", late, spawned, top, bottom, window != nullptr);
            JAGE_CHECK(late && spawned && (!window || (top > 0 && bottom > 0)));
            // the race: a script thread loads, spawns and looks up while this thread imports dropped-in files and runs the services frame
            jage::assets::Database* db = s.assets();
            std::atomic<bool> done{false}, stop{false};
            std::atomic<int> holds{0}, changed{0};
            std::thread holder([&] {
                while (!stop.load()) {
                    {
                        const auto hold = sc::bindings::lock_services();
                        const std::size_t records = db->records().size(), entries = db->manifest().entries().size();
                        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(300);
                        std::size_t chars = 0;
                        do for (const jage::assets::AssetRecord& rec : db->records()) chars += rec.path.size(); while (std::chrono::steady_clock::now() < until);
                        if (chars == 0 || db->records().size() != records || db->manifest().entries().size() != entries) changed.fetch_add(1);
                        holds.fetch_add(1);
                    }
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                }
            });
            Results race;
            std::string rerr;
            bool raced = false;
            std::thread script([&] {
                const jage::schema::ReadScope read("test-script");  // a script thread off the owner reads definitions
                raced = fixture_call(dll, "LiveRace", *s.world(), *s.simulation(), race, rerr);
                done.store(true);
            });
            std::vector<std::uint8_t> gltf;
            JAGE_CHECK(p::read_file(p::join(root, "assets/colliders/pair.gltf"), gltf) && p::create_directories(p::join(root, "assets/drops")));
            // every drop is polled while the holder holds the lock about 60 percent of the time, so an unlocked poll changes it under a hold
            int dropped = 0;
            while (!done.load() || dropped < 64) {
                if (dropped < 64) JAGE_CHECK(p::write_file(p::join(root, "assets/drops/drop" + std::to_string(dropped++) + ".gltf"), gltf));
                s.poll_assets();
                sc::bindings::frame(1.0f / 60);
            }
            script.join();
            stop.store(true);
            holder.join();
            {
                const auto hold = s.asset_lock();
                db->scan();
            }
            int imported = 0;
            for (const jage::assets::AssetRecord& rec : db->records()) imported += rec.path.starts_with("drops/") && rec.imported ? 1 : 0;
            if (!raced) std::printf("    LiveRace: %s\n", rerr.c_str());
            std::printf("    race: loads %s, spawns %s, found %s, %d files dropped and %d imported, %d holds of the lock, %d saw the database change\n", race["loads"].c_str(),
                        race["spawns"].c_str(), race["found"].c_str(), dropped, imported, holds.load(), changed.load());
            JAGE_CHECK(raced && race["loads"] == "24" && race["spawns"] == "24" && race["found"] == "24");
            JAGE_CHECK(dropped > 0 && imported == dropped && holds.load() > 0 && changed.load() == 0);
        }
        (void)s.run("play.stop", parse("{}"));
        window.reset();  // after play.stop, as the editor closes it (test playwindow closes it first)
        JAGE_CHECK(sc::bindings::bound_assets() == nullptr);
    }
    (void)p::remove_directory(root);
}

namespace {
// the session's Game View on the play world, offscreen on a device of its own where a GPU is; on a Null device (Linux CI) it draws nothing
ed::GameView* game_tab(ed::Session& s) {
    ed::GameView& v = ed::game_view(s);
    (void)s.run("game.configure", parse(R"({"preset": "Tab"})"));
    std::string error;
    if (v.render_now(error)) return &v;
    std::printf("    no game view: %s\n", error.c_str());
    v.release();
    return nullptr;
}

// the services' frame, then one Game View frame read back
bool next_game_frame(ed::Session& s, ed::GameView& v, std::vector<std::uint8_t>& rgba, std::uint32_t& width, std::uint32_t& height) {
    s.tick(1.0f / 60);
    std::string error;
    return v.render_now(error, &rgba, &width, &height) && width > 0 && height > 0 && rgba.size() == static_cast<std::size_t>(width) * height * 4;
}

// a screen panel of the play session the play windows draw: magenta over the whole frame
void magenta_panel() {
    const JageApi& api = sc::api();
    const std::uint64_t doc = api.ui_document_create(160, 90);
    const char markup[] = R"(<UI><VisualElement style="width: 100%; height: 100%; background-color: #ff00ff"/></UI>)";
    JAGE_CHECK(doc != 0 && api.ui_document_load(doc, markup, sizeof markup - 1) == 1);
}

// the share of a frame's pixels the magenta panel covers
double magenta_share(const std::vector<std::uint8_t>& rgba) {
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < rgba.size(); i += 4) n += rgba[i] > 200 && rgba[i + 1] < 64 && rgba[i + 2] > 200 ? 1 : 0;
    return rgba.empty() ? 0.0 : static_cast<double>(n) / static_cast<double>(rgba.size() / 4);
}
}  // namespace

// Bug: a play window closed before play.stop left the screen panels' canvas renderers on its destroyed device, and play.stop destroyed
// them there and crashed in ~CanvasRenderer; the Game View's host releases them while it lives, and the next host makes its own.
JAGE_TEST(playwindow, a_game_tab_closed_before_play_stop_leaves_play_mode_running_and_stopping_cleanly) {
    const jage::test::TempDir root_dir = colliders_project("playwindow");
    const std::string& root = root_dir.path();
    {
        ed::Session s;
        s.autosave_enabled = false;
        std::string error;
        JAGE_CHECK(s.open_project(root, error) && s.run("scene.open", parse(R"({"name": "Main"})")).ok);
        JAGE_CHECK(s.run("game.preset.add", parse(R"({"name": "Tab", "kind": "resolution", "width": 160, "height": 90})")).ok);
        const bool playing = s.run("play.start", parse("{}")).ok && s.world() != nullptr && s.simulation() != nullptr;
        JAGE_CHECK(playing);
        if (playing) magenta_panel();
        int frames = 0;
        double covered[2] = {0, 0};
        for (int i = 0; playing && i < 2; ++i) {  // each Game View host draws the screen panel on canvases of its own, then its tab closes while play mode runs
            ed::GameView* tab = game_tab(s);
            std::vector<std::uint8_t> rgba;
            std::uint32_t w = 0, h = 0;
            for (int f = 0; tab != nullptr && f < 2; ++f) frames += next_game_frame(s, *tab, rgba, w, h) ? 1 : 0;
            if (tab != nullptr) covered[i] = magenta_share(rgba);
            if (tab != nullptr) tab->release();
            s.tick(1.0f / 60);
            JAGE_CHECK(s.playing());
        }
        std::printf("    %d frames in two Game View hosts, each closed before play.stop; the panel covers %.3f and %.3f of their last frames\n", frames, covered[0], covered[1]);
        JAGE_CHECK(frames == 0 || (frames == 4 && covered[0] > 0.99 && covered[1] > 0.99));
        JAGE_CHECK(s.run("play.stop", parse("{}")).ok && !s.playing());
        ed::release_game_view(s);
    }
    (void)p::remove_directory(root);
}

namespace {
// a host as the test stands in for it: its own device bound to the services, its gate counting calls and opening a device frame
struct StandIn {
    jage::rhi::Device* device = nullptr;
    bool open = false;
    int calls = 0;
    std::uint64_t destroys_at_first_call = 0;  // the device's deferred destroys when the gate was first called
    static void gate(void* user) {
        auto& h = *static_cast<StandIn*>(user);
        if (h.calls++ == 0) h.destroys_at_first_call = h.device->frame_stats().deferred_destroys;
        if (!h.open) { h.device->begin_frame(); h.open = true; }
    }
    void bind() {
        const auto lock = sc::bindings::lock_services();
        sc::bindings::bind_renderer(nullptr, device);
        sc::bindings::set_render_gate(&gate, this);
        sc::bindings::prepare_screen_panels(jage::rhi::Format::BGRA8Unorm);  // its canvases, made on its device
    }
};
}  // namespace

// Bug (review of the fix above): a play window opened while another host was bound released that host's canvases under its own gate,
// so they went while that host's render thread could be drawing them, and a host closed after another bound over it unbound that one.
JAGE_TEST(playwindow, a_game_view_binding_over_another_host_releases_its_canvases_under_its_gate_and_closing_leaves_it_bound) {
    const jage::test::TempDir root_dir = colliders_project("twohosts");
    const std::string& root = root_dir.path();
    {
        ed::Session s;
        s.autosave_enabled = false;
        std::string error;
        JAGE_CHECK(s.open_project(root, error) && s.run("scene.open", parse(R"({"name": "Main"})")).ok);
        JAGE_CHECK(s.run("game.preset.add", parse(R"({"name": "Tab", "kind": "resolution", "width": 160, "height": 90})")).ok);
        const bool playing = s.run("play.start", parse("{}")).ok && s.world() != nullptr && s.simulation() != nullptr;
        JAGE_CHECK(playing);
        jage::rhi::DeviceDesc dd;
        dd.name = "stand-in";
        std::unique_ptr<jage::rhi::Device> dev = playing ? jage::rhi::create_device(dd) : nullptr;
        if (dev && dev->capabilities().backend != jage::rhi::Backend::Null) {
            magenta_panel();
            StandIn a;
            a.device = dev.get();
            a.bind();
            // the Game View's host binds over the stand-in: its canvases go after the stand-in's gate, which waits for its render thread
            const std::uint64_t before = dev->frame_stats().deferred_destroys;
            a.calls = 0;
            ed::GameView* window = game_tab(s);
            const std::uint64_t after = dev->frame_stats().deferred_destroys;
            std::printf("    Game View over the stand-in: its gate called %d times, deferred destroys %" PRIu64 " before, %" PRIu64 " at its gate, %" PRIu64 " after\n",
                        a.calls, before, a.destroys_at_first_call, after);
            JAGE_CHECK(window != nullptr && a.calls >= 1 && a.destroys_at_first_call == before && after > before);
            std::vector<std::uint8_t> rgba;
            std::uint32_t w = 0, h = 0;
            for (int f = 0; window != nullptr && f < 2; ++f) JAGE_CHECK(next_game_frame(s, *window, rgba, w, h));
            std::printf("    the Game View draws the panel over %.3f of its frame\n", magenta_share(rgba));
            JAGE_CHECK(magenta_share(rgba) > 0.99);
            // the stand-in binds over the Game View, then its tab closes: the stand-in stays bound with its canvases
            a.bind();
            const std::uint64_t kept = dev->frame_stats().deferred_destroys;
            if (window != nullptr) window->release();
            std::printf("    Game View closed under the stand-in: bound %d, deferred destroys %" PRIu64 " before, %" PRIu64 " after\n",
                        sc::bindings::bound_device() == dev.get(), kept, dev->frame_stats().deferred_destroys);
            JAGE_CHECK(sc::bindings::bound_device() == dev.get() && dev->frame_stats().deferred_destroys == kept);
            {
                const auto lock = sc::bindings::lock_services();
                sc::bindings::set_render_gate(nullptr, nullptr);
                sc::bindings::bind_renderer(nullptr, nullptr);
            }
            JAGE_CHECK(sc::bindings::bound_device() == nullptr && dev->frame_stats().deferred_destroys > kept);
            if (a.open) dev->end_frame();
            dev->wait_idle();
        }
        dev.reset();
        JAGE_CHECK(s.run("play.stop", parse("{}")).ok && !s.playing());
        ed::release_game_view(s);
    }
    (void)p::remove_directory(root);
}

JAGE_TEST(physics, avatar_ragdoll_is_one_edit_with_resolvable_body_references) {
    Open o("avatar-ragdoll");
    const auto path = p::join(o.root, "assets/fox.avatar.json");
    JAGE_CHECK(p::write_text(path, R"({"format":"jage-avatar","name":"Fox","profile":"quadruped",
        "bones":[{"name":"pelvis","t":[0,1,0]},{"name":"back","parent":0,"t":[0,0,0.5]},
                 {"name":"skull","parent":1,"t":[0,0.2,0.4]}],
        "map":[{"slot":"Hips","bone":"pelvis"},{"slot":"Spine","bone":"back"},{"slot":"Head","bone":"skull"}]})"));
    const auto edits = o.s.edit_count();
    JAGE_CHECK(!o.run("anim.avatar.ragdoll", R"({"path":"../fox.avatar.json"})").ok);
    JAGE_CHECK(!o.run("anim.avatar.ragdoll", R"({"path":"fox.avatar.json","mass":-1})").ok);
    JAGE_CHECK(p::write_text(p::join(o.root, "assets/bad.avatar.json"), R"({"format":"jage-avatar","profile":"quadruped",
        "bones":[{"name":"pelvis"},{"name":"head","parent":0.5,"t":[0,1,0]}],
        "map":[{"slot":"Hips","bone":"pelvis"},{"slot":"Head","bone":"head"}]})"));
    JAGE_CHECK(!o.run("anim.avatar.ragdoll", R"({"path":"bad.avatar.json"})").ok);
    const auto made = o.run("anim.avatar.ragdoll", R"({"path":"fox.avatar.json"})");
    if (!made.ok) std::printf("    ragdoll: %s\n", made.error.c_str());
    JAGE_CHECK(made.ok);
    if (!made.ok) return;
    JAGE_CHECK(o.s.edit_count() == edits + 1);
    const auto* ids = made.value.find("bodies");
    JAGE_CHECK(ids && ids->as_array().size() == 3 && o.s.selection().size() == 3);
    if (!ids || ids->as_array().size() != 3) return;
    const auto first = jage::scene::LocalId::parse(ids->as_array()[0].as_string());
    const auto* last = o.s.active()->doc->find(jage::scene::LocalId::parse(ids->as_array()[2].as_string()));
    JAGE_CHECK(last && last->components.contains("Joint") && last->components.contains("RagdollBone"));
    if (!last || !last->components.contains("Joint")) return;
    JAGE_CHECK(last->components.at("Joint").find("body_b")->as_string() == ids->as_array()[1].as_string());
    JAGE_CHECK(o.run("physics.info", "{}").ok);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && !o.s.active()->doc->find(first));
    JAGE_CHECK(o.run("edit.redo", "{}").ok && o.s.active()->doc->find(first));
}

JAGE_TEST(physics, motor_asset_is_checked_before_baking_the_inspectable_groups) {
    Open o("avatar-motors");
    JAGE_CHECK(p::write_text(p::join(o.root, "assets/fox.avatar.json"), R"({"format":"jage-avatar","name":"Fox","profile":"quadruped",
        "bones":[{"name":"pelvis","t":[0,1,0]},{"name":"back","parent":0,"t":[0,0,0.5]}],
        "map":[{"slot":"Hips","bone":"pelvis"},{"slot":"Spine","bone":"back"}]})"));
    const auto asset = p::join(o.root, "assets/fox.ragdoll.json");
    const auto id = o.create("Fox", "[0,0,0]");
    JAGE_CHECK(o.run("component.add", R"({"id":")" + id + R"(","type":"Animator"})").ok);
    const auto args = R"({"character":")" + id + R"(","path":"fox.avatar.json","motors":"fox.ragdoll.json"})";
    const auto edits = o.s.edit_count();
    for (const char* bad : {"\"missing\"", "\"back\",\"back\""}) {
        JAGE_CHECK(p::write_text(asset, std::string(R"({"format":"jage-ragdoll","face_up":"Up","face_down":"Down","groups":[{"name":"body","bones":["pelvis",)") + bad + "]}]}"));
        JAGE_CHECK(!o.run("anim.avatar.ragdoll", args).ok && o.s.edit_count() == edits);
    }
    JAGE_CHECK(p::write_text(asset, R"({"format":"jage-ragdoll","face_up":"Up","face_down":"Down",
        "groups":[{"name":"body","bones":["pelvis","back"],"strength":17,"weight":0.4,"recovery":0.5}]})"));
    JAGE_CHECK(p::write_text(p::join(o.root, "assets/nohips.avatar.json"), R"({"format":"jage-avatar","name":"Fox","profile":"quadruped",
        "bones":[{"name":"pelvis","t":[0,1,0]},{"name":"back","parent":0,"t":[0,0,0.5]}],
        "map":[{"slot":"Spine","bone":"pelvis"},{"slot":"Head","bone":"back"}]})"));
    const auto no_hips = o.run("anim.avatar.ragdoll", R"({"character":")" + id + R"(","path":"nohips.avatar.json","motors":"fox.ragdoll.json"})");
    JAGE_CHECK(!no_hips.ok && no_hips.error.find("Hips") != std::string::npos && o.s.edit_count() == edits);
    const auto made = o.run("anim.avatar.ragdoll", args);
    if (!made.ok) std::printf("    bake: %s\n", made.error.c_str());
    JAGE_CHECK(made.ok);
    if (!made.ok) return;
    auto* doc = o.s.active()->doc.get();
    const auto root = jage::scene::LocalId::parse(id);
    const auto link = jage::scene::LocalId::parse(made.value.find("bodies")->as_array()[1].as_string());
    JAGE_CHECK(doc->find(root)->components.contains("PhysicalAnimation"));
    const auto& comps = doc->find(link)->components;
    JAGE_CHECK(comps.contains("RagdollDrive") && comps.at("RagdollDrive").find("strength")->as_double() == 17);
    JAGE_CHECK(p::write_text(asset, R"({"format":"jage-ragdoll","face_up":"Back","face_down":"Front","ground_distance":5,"rest_seconds":0.5,"step_angle":24,"brace":0.75,
        "groups":[{"name":"body","bones":["pelvis","back"],"strength":24,"weight":0}]})"));
    const auto rebuilt = o.run("anim.avatar.ragdoll", args);
    if (!rebuilt.ok) std::printf("    reapply: %s\n", rebuilt.error.c_str());
    JAGE_CHECK(rebuilt.ok);
    if (!rebuilt.ok) return;
    JAGE_CHECK(doc->find(root)->children.size() == 2 && doc->find(link));
    JAGE_CHECK(doc->find(root)->components.at("PhysicalAnimation").find("face_up")->as_string() == "Back");
    JAGE_CHECK(doc->find(root)->components.at("PhysicalAnimation").find("pelvis")->as_string() == "pelvis");
    JAGE_CHECK(doc->find(link)->components.at("RigidBody").find("motion")->as_string() == "Kinematic");
    JAGE_CHECK(doc->find(link)->components.at("RagdollDrive").find("strength")->as_double() == 24);
    JAGE_CHECK(doc->find(root)->components.at("PhysicalAnimation").find("ground_distance")->as_double() == 5);
    JAGE_CHECK(doc->find(root)->components.at("PhysicalAnimation").find("rest_seconds")->as_double() == 0.5);
    JAGE_CHECK(doc->find(root)->components.at("PhysicalAnimation").find("step_angle")->as_double() == 24 && doc->find(root)->components.at("PhysicalAnimation").find("brace")->as_double() == 0.75);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && doc->find(link)->components.at("RagdollDrive").find("strength")->as_double() == 17);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && !doc->find(link) && !doc->find(root)->components.contains("PhysicalAnimation"));
}

JAGE_TEST(physics, motor_profile_round_trips_with_document_undo) {
    Open o("profile-edit");
    const auto get = R"({"path":"pilot.ragdoll.json"})";
    JAGE_CHECK(!o.run("anim.ragdoll.set", R"({"path":"pilot.ragdoll.json","face_up":"Back","face_down":"Front",
        "groups":[{"name":"arm","bones":["Elbow"],"damping":-1}]})").ok);
    JAGE_CHECK(!o.run("anim.ragdoll.get", get).ok);
    JAGE_CHECK(o.run("anim.ragdoll.set", R"({"path":"pilot.ragdoll.json","face_up":"Back","face_down":"Front",
        "groups":[{"name":"arm","bones":["Elbow"],"damping":0.8}]})").ok);
    const auto profile = o.run("anim.ragdoll.get", get);
    JAGE_CHECK(profile.ok && profile.value.find("groups")->as_array().front().find("damping")->as_double() == 0.8);
    JAGE_CHECK(o.run("anim.undo", get).ok && !o.run("anim.ragdoll.get", get).ok);
    JAGE_CHECK(o.run("anim.redo", get).ok && o.run("anim.ragdoll.get", get).ok);

    // a field of the file that is no parameter stays when the profile is saved
    const std::string file = p::join(o.root, "assets/pilot.ragdoll.json");
    JAGE_CHECK(p::write_text(file, R"({"format":"jage-ragdoll","version":1,"note":3,"face_up":"Back","face_down":"Front","groups":[{"name":"arm","bones":["Elbow"],"damping":0.8}]})"));
    JAGE_CHECK(o.run("anim.ragdoll.set", R"({"path":"pilot.ragdoll.json","face_up":"Rise","face_down":"Front",
        "groups":[{"name":"arm","bones":["Elbow"],"damping":0.8}]})").ok);
    const auto kept = o.run("anim.ragdoll.get", get);
    JAGE_CHECK(kept.ok && kept.value.find("note") != nullptr && kept.value.find("note")->as_double() == 3 && kept.value.find("face_up")->as_string() == "Rise");
}

// Physics materials (manual 35, "Physics materials"): a document defined and edited as undo steps and bound at once, listed, found
// under a collider by a ray, removed, and a dry run of the migration on a project without legacy colliders writes nothing.
JAGE_TEST(physics, physics_materials_are_defined_listed_found_under_a_ray_and_removed) {
    Open o("materials");
    const ed::CommandResult made = o.run("physics.material.define", R"({"name": "ice", "surface": "ice", "friction": 0.05})");
    JAGE_CHECK(made.ok && made.value.find("id") != nullptr && made.value.find("id")->as_string().size() == 16);
    if (!made.ok) { std::printf("    %s\n", made.error.c_str()); return; }
    const std::string id = made.value.find("id")->as_string(), path = made.value.find("path")->as_string();
    const std::uint64_t asset = std::strtoull(id.c_str(), nullptr, 16);
    JAGE_CHECK(path == "assets/physics/materials/ice.physicsmaterial.json" && p::exists(p::join(o.root, path)));
    JAGE_CHECK(jage::physics::material_bound(asset) && jage::physics::material_values(asset).friction == 0.05f);
    // an edit keeps what it leaves out, the running world takes it, undo gives the old values back
    JAGE_CHECK(o.run("physics.material.define", R"({"path": ")" + path + R"(", "restitution": 0.5})").ok);
    JAGE_CHECK(jage::physics::material_values(asset).friction == 0.05f && jage::physics::material_values(asset).restitution == 0.5f);
    JAGE_CHECK(o.run("edit.undo", "{}").ok && jage::physics::material_values(asset).restitution == 0.0f);
    JAGE_CHECK(!o.run("physics.material.define", R"({"name": "bad", "friction": 11})").ok);
    const ed::CommandResult list = o.run("physics.material.list", "{}");
    JAGE_CHECK(list.ok && list.value.find("materials")->as_array().size() == 1 && list.value.find("materials")->as_array()[0].find("surface")->as_string() == "ice");
    // a floor naming the material: the ray down finds its material and surface
    const std::string floor = o.create("Floor", "[0, -0.5, 0]");
    JAGE_CHECK(o.run("component.add", R"({"id": ")" + floor + R"(", "type": "Collider", "value": {"size": [20, 1, 20], "material": ")" + id + R"("}})").ok);
    const ed::CommandResult at = o.run("physics.material.at", R"({"point": [1, 2, 1]})");
    JAGE_CHECK(at.ok && at.value.find("hit")->as_bool() && at.value.find("id")->as_string() == id && at.value.find("surface")->as_string() == "ice" && at.value.find("path")->as_string() == path);
    const ed::CommandResult dry = o.run("physics.material.migrate", R"({"dry_run": true})");
    JAGE_CHECK(dry.ok && dry.value.find("materials")->as_array().empty());
    JAGE_CHECK(o.run("physics.material.remove", R"({"path": ")" + path + R"("})").ok && !p::exists(p::join(o.root, path)));
    // its values go with the document and come back with it; a new document's undo unbinds it too
    JAGE_CHECK(!jage::physics::material_bound(asset));
    JAGE_CHECK(o.run("edit.undo", "{}").ok && jage::physics::material_values(asset).friction == 0.05f);
    const ed::CommandResult mud = o.run("physics.material.define", R"({"name": "mud", "friction": 0.9})");
    JAGE_CHECK(mud.ok);
    if (!mud.ok) return;
    const std::uint64_t mud_id = std::strtoull(mud.value.find("id")->as_string().c_str(), nullptr, 16);
    JAGE_CHECK(jage::physics::material_bound(mud_id));
    JAGE_CHECK(o.run("edit.undo", "{}").ok && !jage::physics::material_bound(mud_id));
}

JAGE_TEST(liveplay, a_spawned_prefab_draws_once_its_streamed_assets_commit_even_when_reads_lag) {
    std::string built;
    if (!jage::test::require_csharp_file("ServicesFixture.dll", built)) return;
    const jage::test::TempDir root_dir = live_project("liveplay-lag", built);
    const std::string& root = root_dir.path();
    const std::string dll = p::join(root, "code/ServicesFixture.dll");
    struct ReleaseReads {
        ~ReleaseReads() { jage::renderer::StreamedAssets::hold_reads(false); }
    } release_reads;
    {
        ed::Session s;
        s.autosave_enabled = false;
        std::string error;
        JAGE_CHECK(s.open_project(root, error) && s.assets() != nullptr && s.run("scene.open", parse(R"({"name": "Main"})")).ok);
        const ed::CommandResult cam = s.run("entity.create", parse(R"({"name": "Camera"})"));
        const std::string cid = cam.value.find("created") != nullptr ? cam.value.find("created")->as_string() : std::string();
        JAGE_CHECK(s.run("component.add", parse(R"({"id": ")" + cid + R"(", "type": "Transform", "value": {"position": [0, 12, 55], "rotation": [-0.70710678, 0, 0, 0.70710678]}})")).ok);
        JAGE_CHECK(s.run("component.add", parse(R"({"id": ")" + cid + R"(", "type": "Camera", "value": {}})")).ok);
        if (s.assets() != nullptr) s.assets()->scan();
        const bool playing = s.run("play.start", parse("{}")).ok && s.world() != nullptr && s.simulation() != nullptr;
        JAGE_CHECK(playing);
        if (!playing) return;
        jage::player::Options o;
        o.window = false; o.width = 320; o.height = 180; o.high_dpi = false; o.pipelined = false;
        jage::player::Host window(o);
        std::string werr;
        if (!window.attach(*s.world(), *s.simulation(), root, s.play_document(), werr)) return;
        std::vector<std::uint8_t> before, lagged, after;
        std::uint32_t w = 0, hgt = 0, wl = 0, hl = 0, w2 = 0, hgt2 = 0;
        for (int f = 0; f < 2; ++f) JAGE_CHECK(next_frame(s, window, before, w, hgt));

        // Park the streamer reader so three frames finish before Spawned commits, then release and settle.
        jage::renderer::StreamedAssets::hold_reads(true);
        Results r;
        std::string cerr;
        JAGE_CHECK(fixture_call(dll, "LiveAssets", *s.world(), *s.simulation(), r, cerr) && r["loaded"] == "True" && r["spawned"] == "True");
        for (int f = 0; f < 3; ++f) JAGE_CHECK(next_frame(s, window, lagged, wl, hl));
        const std::size_t pending_while_lagged = window.prefabs_pending();
        const std::size_t lagged_top = drawn_in(before, lagged, w, hgt, true);
        const std::size_t lagged_bottom = drawn_in(before, lagged, w, hgt, false);
        JAGE_CHECK(pending_while_lagged > 0 && lagged_top > 0 && lagged_bottom == 0);

        jage::renderer::StreamedAssets::hold_reads(false);
        JAGE_CHECK(settle_streamed_frame(s, window, after, w2, hgt2));
        const std::size_t top = drawn_in(before, after, w, hgt, true);
        const std::size_t bottom = drawn_in(before, after, w, hgt, false);
        JAGE_CHECK(top > 0 && bottom > 0);
        JAGE_CHECK(s.run("play.stop").ok);
    }
}
