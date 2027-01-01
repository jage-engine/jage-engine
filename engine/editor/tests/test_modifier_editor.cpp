// Movement modifiers in the editor: their parts and values by command, several on the small figure, and one given to a figure of the scene.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
using jage::core::json::Array;
using jage::core::json::Object;
using jage::core::json::Type;
using jage::core::json::Value;

namespace {
constexpr const char* kTired = "moves/tired.movemod.json";
constexpr const char* kLoad = "moves/load.movemod.json";
constexpr const char* kHit = "moves/hit.movemod.json";

Value parse(std::string_view text) { Value v; jage::core::json::ParseError e; if (!jage::core::json::parse(text, v, e)) std::printf("    %s\n", e.message.c_str()); return v; }

struct Bench {
    jage::test::TempDir dir{"modifier-editor", false};
    ed::Session s;
    bool open() {
        std::string error;
        std::vector<std::uint8_t> glb;
        const std::string& root = dir.path();
        if (!jage::scene::Project::create(root, "demo", error) || !p::read_file(p::join(JAGE_REPO_ROOT, "engine/animation/tests/fixtures/adventurer.glb"), glb)) return false;
        if (!p::create_directories(p::join(root, "assets/figure")) || !p::write_file(p::join(root, "assets/figure/adventurer.glb"), glb)) return false;
        { jage::assets::Database db(root); if (!db.open()) return false; db.scan(); if (!db.save()) return false; }
        s.autosave_enabled = false;
        return s.open_project(root, error) && s.assets() != nullptr;
    }
    std::string text(const char* path) const { std::string t; (void)p::read_text(p::join(dir.path(), std::string("assets/") + path), t); return t; }
    ed::CommandResult ask(const char* command, std::string_view args, const char* path = nullptr) {
        Value v = parse(args);
        if (path != nullptr) v.set("path", Value(path));
        return s.run(command, v);
    }
    bool run(const char* command, std::string_view args, const char* path) {
        const ed::CommandResult r = ask(command, args, path);
        if (!r.ok) std::printf("    %s %.*s: %s\n", command, static_cast<int>(args.size()), args.data(), r.error.c_str());
        return r.ok;
    }
    Value modifier(const char* path) { const ed::CommandResult r = ask("anim.modifier.get", "{}", path); return r.ok ? *r.value.find("modifier") : Value(); }
    std::string part(const char* path, std::size_t index) {
        const Value m = modifier(path);
        const Value* parts = m.find("parts");
        return parts != nullptr && index < parts->as_array().size() ? jage::core::json::write(parts->as_array()[index]) : std::string();
    }
    Value look(const std::string& modifiers, const char* more = "") {
        const ed::CommandResult r = ask("anim.modifier.preview", "{\"modifiers\": " + modifiers + more + "}");
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(r.ok);
        return r.value;
    }
};
double number(const Value& v, const char* key) { const Value* n = v.find(key); return n != nullptr && n->is_number() ? n->as_double() : -1; }
bool near(double a, double b) { return std::fabs(a - b) < 1e-4; }
// "walk 0.60: load 0.8, tired 0.75" of a preview's or a figure's rows.
std::string row(const Value& v, std::string_view what, std::string_view name) {
    const Value* rows = v.find("together");
    if (rows != nullptr) for (const Value& r : rows->as_array()) {
        if (r.find("what")->as_string() != what || r.find("name")->as_string() != name) continue;
        char text[64];
        std::snprintf(text, sizeof text, "%.3f:", r.find("value")->as_double());
        std::string out = text;
        for (const Value& c : r.find("causes")->as_array()) {
            std::snprintf(text, sizeof text, " %.3f", c.find("value")->as_double());
            out += " " + (c.find("name") != nullptr ? c.find("name")->as_string() : std::string("state")) + text;
        }
        return out;
    }
    return {};
}
}  // namespace

JAGE_TEST(modifier_editor, a_modifier_is_made_of_parts_and_every_step_is_undone) {
    Bench b;
    JAGE_CHECK(b.open());
    if (b.s.assets() == nullptr) return;
    const std::pair<const char*, const char*> steps[] = {
        {"anim.modifier.new", R"({"name": "tired"})"},
        {"anim.modifier.set", R"({"group": "mood", "rank": 3, "in": 0.5, "out": 1.5, "hold": 4, "again": "stronger"})"},
        {"anim.modifier.set", R"({"strength_from": {"component": "Health", "field": "breath", "from": 100, "to": 0}})"},
        {"anim.modifier.add_part", R"({"part": {"kind": "pace"}})"},
        {"anim.modifier.set_value", R"({"index": 0, "field": "walk", "at1": 0.5})"},
        {"anim.modifier.set_value", R"({"index": 0, "field": "walk", "at0": 0.9})"},
        {"anim.modifier.set_part", R"({"index": 0, "part": {"from": 0.25}})"},
        {"anim.modifier.set_part", R"({"index": 0, "part": {"run": [[0, 1], [0.5, 0.9], [1, 0.4]]}})"},
        {"anim.modifier.set_value", R"({"index": 0, "field": "run", "at0": 0.95, "at1": 0.3})"},
        {"anim.modifier.add_part", R"({"part": {"kind": "signal", "event": "breath"}, "at": 0})"},
        {"anim.modifier.remove_part", R"({"index": 0})"},
        {"anim.modifier.set", R"({"hold": {"steps": 6}, "strength_from": null})"},
    };
    std::vector<std::string> texts{""};
    for (const auto& [command, args] : steps) {
        JAGE_CHECK(b.run(command, args, kTired));
        texts.push_back(b.text(kTired));
        if (texts.back() == texts[texts.size() - 2]) std::printf("    %s %s changed nothing\n", command, args);
        JAGE_CHECK(texts.back() != texts[texts.size() - 2]);
    }
    const Value made = b.modifier(kTired);
    JAGE_CHECK(made.find("group")->as_string() == "mood" && number(made, "rank") == 3 && near(number(made, "in"), 0.5) && near(number(made, "out"), 1.5) && made.find("again")->as_string() == "stronger");
    JAGE_CHECK(made.find("strength_from") == nullptr && number(*made.find("hold"), "steps") == 6 && made.find("parts")->as_array().size() == 1);
    // each end alone, the keys between them stay
    const Value pace = parse(b.part(kTired, 0));
    const auto& walk = pace.find("walk")->as_array();
    const auto& run = pace.find("run")->as_array();
    JAGE_CHECK(near(number(pace, "from"), 0.25) && near(walk[0].as_double(), 0.9) && near(walk[1].as_double(), 0.5));
    JAGE_CHECK(run.size() == 3 && near(run[0].as_array()[1].as_double(), 0.95) && near(run[1].as_array()[1].as_double(), 0.9) && near(run[2].as_array()[1].as_double(), 0.3) && near(run[1].as_array()[0].as_double(), 0.5));
    for (std::size_t i = texts.size() - 1; i-- > 0;) JAGE_CHECK(b.s.run("edit.undo").ok && b.text(kTired) == texts[i]);
    for (std::size_t i = 1; i < texts.size(); ++i) JAGE_CHECK(b.s.run("edit.redo").ok && b.text(kTired) == texts[i]);
    // what is no value over the strength is said, with the ones that are
    const ed::CommandResult wrong = b.ask("anim.modifier.set_value", R"({"index": 0, "field": "not_possible", "at1": 1})", kTired);
    JAGE_CHECK(!wrong.ok && wrong.error.find("walk, run, sprint") != std::string::npos && b.text(kTired) == texts.back());
    JAGE_CHECK(!b.ask("anim.modifier.set_value", R"({"index": 0, "field": "walk"})", kTired).ok && !b.ask("anim.modifier.set_value", R"({"index": 0, "field": "walk", "at1": "slow"})", kTired).ok);
}

JAGE_TEST(modifier_editor, the_small_figure_wears_several_at_once_and_says_who_causes_what) {
    Bench b;
    JAGE_CHECK(b.open());
    if (b.s.assets() == nullptr) return;
    JAGE_CHECK(b.run("anim.modifier.new", "{}", kTired) && b.run("anim.modifier.new", "{}", kLoad) && b.run("anim.modifier.new", "{}", kHit));
    b.s.assets()->scan();
    JAGE_CHECK(b.run("anim.modifier.add_part", R"({"part": {"kind": "pace", "walk": [1, 0.5], "while": "moving"}})", kTired) &&
               b.run("anim.modifier.add_part", R"({"part": {"kind": "pace", "walk": 0.8, "run": 0.6, "not_possible": ["sprint"]}})", kLoad) &&
               b.run("anim.modifier.set", R"({"hold": 0.5, "in": 0.1, "out": 0.4})", kHit) && b.run("anim.modifier.add_part", R"({"part": {"kind": "pace", "walk": 0.25}})", kHit));
    std::string attack;
    if (const auto r = b.s.assets()->find_path("figure/adventurer.glb"); r != nullptr) for (const auto& sub : r->subassets) if (sub.name == "clip:Attack") attack = sub.id.str();
    JAGE_CHECK(!attack.empty() && b.run("anim.modifier.add_part", "{\"part\": {\"kind\": \"layer\", \"clip\": \"" + attack + "\", \"body\": [\"right_arm\"]}}", kLoad));
    const std::string both = "[{\"modifier\": \"" + std::string(kTired) + "\", \"strength\": 0.5}, {\"modifier\": \"" + kLoad + "\"}]";

    const Value bare = b.look("[]"), walk = b.look(both), run = b.look(both, R"(, "clip": "figure/adventurer.glb", "clip_name": "Walk", "motion": "run")"), stand = b.look(both, R"(, "motion": "stand")");
    std::printf("    walk %s, sprint %s, arm %s\n", row(walk, "pace", "walk").c_str(), row(walk, "not_possible", "sprint").c_str(), row(walk, "body", "right_arm").c_str());
    JAGE_CHECK(bare.find("together") == nullptr && walk.find("clip")->as_string() == "Walk" && stand.find("clip")->as_string() == "Idle");
    JAGE_CHECK(row(walk, "pace", "walk") == "0.600: load 0.800 tired 0.750" && row(walk, "not_possible", "sprint") == "1.000: load 1.000");
    JAGE_CHECK(row(walk, "body", "right_arm") == "1.000: load 1.000" && row(walk, "body", "left_leg").empty());
    // a part that works while the figure moves rests on the one that stands
    JAGE_CHECK(row(stand, "pace", "walk") == "0.800: load 0.800" && row(run, "pace", "run") == "0.600: load 0.600");
    // what stays is there from the start; what has its time begins there, is seen whole and leaves
    const std::string hit = "[{\"modifier\": \"" + std::string(kHit) + "\"}]";
    const auto at = [&](const char* time) { return number(b.look(hit, time).find("modifiers")->as_array()[0], "works_at"); };
    JAGE_CHECK(number(walk.find("modifiers")->as_array()[0], "works_at") == 0.5 && number(walk.find("modifiers")->as_array()[1], "works_at") == 1);
    const Value whole = b.look(hit);
    JAGE_CHECK(at(R"(, "time": 0)") == 0 && at(R"(, "time": 0.2)") == 1 && number(whole, "seconds") > 1.0 && at((", \"time\": " + std::to_string(number(whole, "seconds"))).c_str()) == 0);
    JAGE_CHECK(!b.ask("anim.modifier.preview", R"({"modifiers": [{"modifier": "moves/none.movemod.json"}]})").ok);
    // a project without such a clip is told so, and by which names it is looked for
    const ed::CommandResult no_run = b.ask("anim.modifier.preview", R"({"motion": "run"})");
    JAGE_CHECK(!no_run.ok && no_run.error.find("no running clip") != std::string::npos && no_run.error.find("run or jog") != std::string::npos);

    if (std::string folder; p::get_env("JAGE_MODIFIER_PICTURES", folder) && !folder.empty()) {
        JAGE_CHECK(p::create_directories(folder));
        const auto snapshot = [&](const char* file, const std::string& modifiers) {
            (void)b.look(modifiers, (R"(, "time": 0.3, "size": 768, "out": ")" + p::join(folder, file) + "\"").c_str());
        };
        snapshot("before.png", "[]");
        snapshot("after.png", both);
    }

    // the picture: the layer is seen, at strength 0 nothing is, and the same call draws the same
    const auto picture = [&](const char* name, const std::string& modifiers) {
        const std::string to = p::join(b.dir.path(), name);
        std::vector<std::uint8_t> bytes;
        (void)b.look(modifiers, (R"(, "time": 0.3, "size": 128, "out": ")" + to + "\"").c_str());
        JAGE_CHECK(p::read_file(to, bytes) && bytes.size() > 500);
        return bytes;
    };
    const auto none = picture("none.png", "[]"), loaded = picture("loaded.png", both);
    JAGE_CHECK(none != loaded && loaded == picture("again.png", both));
    JAGE_CHECK(none == picture("off.png", "[{\"modifier\": \"" + std::string(kLoad) + "\", \"strength\": 0}]"));
}

JAGE_TEST(modifier_editor, a_figure_of_the_scene_gets_a_bound_modifier_in_one_step) {
    Bench b;
    JAGE_CHECK(b.open());
    std::string error;
    if (b.s.assets() == nullptr || b.s.open_scene("main", error) == nullptr) { JAGE_CHECK(false); return; }
    JAGE_CHECK(b.run("anim.modifier.new", "{}", kTired) && b.run("anim.modifier.add_part", R"({"part": {"kind": "pace", "walk": [1, 0.5]}})", kTired) && b.run("anim.modifier.new", "{}", kLoad) &&
               b.run("anim.modifier.set", R"({"strength_from": {"component": "Animator", "field": "speed", "from": 1, "to": 3}})", kLoad));
    b.s.assets()->scan();
    const ed::CommandResult placed = b.ask("model.place", R"({"path": "figure/adventurer.glb", "clip": "Walk"})");
    JAGE_CHECK(placed.ok);
    if (!placed.ok) return;
    const auto hero = jage::scene::LocalId::parse(placed.value.find("created")->as_string());
    const auto wears = [&] {
        const auto& has = b.s.active()->doc->find(hero)->components;
        const auto it = has.find("MoveModifiers");
        return it == has.end() ? -1 : static_cast<int>(it->second.find("follows")->as_array().size());
    };
    b.s.select({hero}, hero);
    // without a bound strength only the game can put it on, and it says so
    const ed::CommandResult loose = b.ask("anim.modifier.use", "{}", kTired);
    JAGE_CHECK(!loose.ok && loose.error.find("strength_from") != std::string::npos && wears() == -1);
    JAGE_CHECK(b.run("anim.modifier.set", R"({"strength_from": {"component": "Health", "field": "breath", "from": 100, "to": 0}})", kTired));
    const auto uses = [&] {
        const auto answer = b.ask("anim.modifier.uses", "{}", kTired);
        const auto* figures = answer.ok ? answer.value.find("figures") : nullptr;
        return figures ? figures->as_array().size() : std::size_t{99};
    };
    JAGE_CHECK(uses() == 0);
    const ed::CommandResult used = b.ask("anim.modifier.use", "{}", kTired);
    if (!used.ok) std::printf("    %s\n", used.error.c_str());
    JAGE_CHECK(used.ok && used.value.find("note") != nullptr && used.value.find("note")->as_string().find("Health") != std::string::npos && wears() == 1);
    JAGE_CHECK(b.s.run("edit.undo").ok && wears() == -1 && b.s.run("edit.redo").ok && wears() == 1);
    // a second one joins it, the same one again changes nothing, and each goes alone
    const ed::CommandResult second = b.ask("anim.modifier.use", "{}", kLoad);
    JAGE_CHECK(second.ok && second.value.find("note") == nullptr && wears() == 2 && b.run("anim.modifier.use", "{}", kLoad) && wears() == 2);
    JAGE_CHECK(b.s.run("edit.undo").ok && wears() == 1 && b.s.run("edit.redo").ok && wears() == 2);
    JAGE_CHECK(b.run("anim.modifier.use", R"({"on": false})", kTired) && wears() == 1 && uses() == 0 && b.s.run("edit.undo").ok && wears() == 2 && uses() == 1);

    // in the play the field holds the strength, and the command says who causes what
    JAGE_CHECK(b.run("anim.modifier.add_part", R"({"part": {"kind": "pace", "run": [1, 0.2]}})", kLoad));
    JAGE_CHECK(b.ask("property.set", "{\"id\": \"" + hero.str() + R"(", "type": "Animator", "field": "speed", "value": 2})").ok && b.s.run("play.start").ok);
    jage::ecs::Entity figure;
    Value rows;
    for (int i = 0; i < 2000 && b.s.playing(); ++i) {
        b.s.tick(1.0f / 60);
        figure = b.s.play_entity(hero);
        if (b.s.world() == nullptr || !figure.valid()) continue;
        const ed::CommandResult now = b.ask("anim.modifier.together", "{}");
        if (!now.ok || now.value.find("figures")->as_array().empty()) continue;
        rows = now.value.find("figures")->as_array()[0];
        if (row(rows, "pace", "run").starts_with("0.600")) break;
    }
    std::printf("    in the play: run %s\n", row(rows, "pace", "run").c_str());
    JAGE_CHECK(row(rows, "pace", "run") == "0.600: load 0.600" && row(rows, "pace", "walk").empty() && number(rows, "entity") == static_cast<double>(figure.id()));
    JAGE_CHECK(!b.ask("anim.modifier.use", "{}", kTired).ok);
    (void)b.s.run("play.stop");
}
