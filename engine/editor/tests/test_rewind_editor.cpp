// Looking back at a figure of a play: the keys, the window, the file and the annotation that takes it along (manual chapter 32, "Rewind").
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "rewind_desk.hpp"
#include "jage/animation/movement.hpp"
#include "jage/animation/system.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/docking.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/annotate.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/document.hpp"

namespace an = jage::animation;
namespace rw = jage::animation::rewind;
namespace ann = jage::player::annotate;
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;

namespace {

constexpr float kTick = 1.0f / 60;
constexpr std::uint32_t kStand = 1, kWalk = 2, kFight = 4;
constexpr float kPace = 1.4f;  // metres a second

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) {
    j::Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return j::Value(std::move(o));
}
std::string text_of(const j::Value& v, const char* key) {
    const j::Value* f = v.find(key);
    return f != nullptr && f->type() == j::Type::String ? f->as_string() : std::string();
}

j::Value parsed(const char* text) {
    j::Value v;
    j::ParseError error;
    if (!j::parse(text, v, error)) std::printf("    %s: %s\n", text, error.message.c_str());
    return v;
}
// The fixture's figure walks on the spot: its root goes ahead here, evenly over the take.
bool sets_out(std::vector<std::uint8_t>& glb) {
    const auto number = [](const j::Value* v) { return v != nullptr && v->is_number() ? static_cast<std::size_t>(v->as_int()) : std::size_t{0}; };
    const auto u32 = [&](std::size_t at) { std::uint32_t v = 0; std::memcpy(&v, glb.data() + at, 4); return static_cast<std::size_t>(v); };
    if (glb.size() < 28) return false;
    const std::size_t text = u32(12), data = 20 + text + 8;
    j::Value doc;
    j::ParseError error;
    if (!j::parse(std::string(glb.begin() + 20, glb.begin() + 20 + static_cast<std::ptrdiff_t>(text)), doc, error)) return false;
    const auto floats = [&](std::size_t accessor) {
        const j::Value& a = doc.find("accessors")->as_array()[accessor];
        return data + number(doc.find("bufferViews")->as_array()[number(a.find("bufferView"))].find("byteOffset")) + number(a.find("byteOffset"));
    };
    for (const j::Value& take : doc.find("animations")->as_array()) for (const j::Value& channel : take.find("channels")->as_array()) {
        const j::Value& target = *channel.find("target");
        if (text_of(take, "name") != "Walk" || text_of(target, "path") != "translation" || text_of(doc.find("nodes")->as_array()[number(target.find("node"))], "name") != "root") continue;
        const j::Value& sampler = take.find("samplers")->as_array()[number(channel.find("sampler"))];
        const std::size_t times = number(sampler.find("input")), places = number(sampler.find("output")), keys = number(doc.find("accessors")->as_array()[times].find("count"));
        for (std::size_t k = 0; k < keys; ++k) {
            float t = 0;
            std::memcpy(&t, glb.data() + floats(times) + 4 * k, 4);
            const float ahead = kPace * t;
            std::memcpy(glb.data() + floats(places) + 12 * k + 8, &ahead, 4);
        }
        return keys > 1;
    }
    return false;
}

// The skinned adventurer of the fixtures with a database of its takes; a script asks it to stand, to walk and to stand again.
struct Walker {
    jage::test::TempDir dir{"rewind", false};
    std::string placed;
    int tick = 0;

    bool make() {
        std::string error;
        if (!jage::scene::Project::create(dir.path(), "demo", error)) return false;
        std::vector<std::uint8_t> glb;
        if (!p::read_file(p::join(JAGE_REPO_ROOT, "engine/animation/tests/fixtures/adventurer.glb"), glb) || !sets_out(glb)) return false;
        if (!p::create_directories(p::join(dir.path(), "assets/figure")) || !p::write_file(p::join(dir.path(), "assets/figure/adventurer.glb"), glb)) return false;
        jage::assets::Database db(dir.path());
        if (!db.open()) return false;
        db.scan();
        return db.save();
    }
    bool place(ed::Session& s) {
        std::string error;
        const char* base = "figure/moves.posedb.json";
        const auto done = [&](const char* command, const j::Value& args) {
            const ed::CommandResult r = s.run(command, args);
            if (!r.ok) std::printf("    %s: %s\n", command, r.error.c_str());
            return r.ok;
        };
        if (s.active() == nullptr && s.open_scene("main", error) == nullptr) return false;
        if (!done("asset.settings.set", obj({{"path", j::Value("figure/adventurer.glb")}, {"field", j::Value("clips.Walk")}, {"value", obj({{"loop", j::Value(true)}, {"root_travel", j::Value("root_motion")}})}}))) return false;
        if (!done("anim.posedb.new", obj({{"path", j::Value(base)}})) || !done("anim.posedb.set_tags", obj({{"path", j::Value(base)}, {"tags", parsed(R"(["stand", "walk", "fight"])")}}))) return false;
        for (const auto& [take, tag] : {std::pair{"Idle", kStand}, std::pair{"Walk", kWalk}, std::pair{"Attack", kFight}})
            if (!done("anim.posedb.add_clip", obj({{"path", j::Value(base)}, {"clip", j::Value("figure/adventurer.glb")}, {"clip_name", j::Value(take)}, {"tag_mask", j::Value(static_cast<double>(tag))}}))) return false;
        const ed::CommandResult model = s.run("model.place", obj({{"path", j::Value("figure/adventurer.glb")}, {"clip", j::Value("Idle")}}));
        const auto moves = s.assets()->find_path(base);
        if (!model.ok || moves == nullptr) return false;
        placed = text_of(model.value, "created");
        return done("property.set", obj({{"id", j::Value(placed)}, {"type", j::Value("Animator")}, {"field", j::Value("apply_root_motion")}, {"value", j::Value(true)}})) &&
               done("component.add", obj({{"id", j::Value(placed)}, {"type", j::Value("MotionMatcher")}, {"value", obj({{"database", j::Value(moves->id.str())}})}}));
    }
    // What it takes to see it: the ground, the sun and a camera ahead of its way.
    static bool light(ed::Session& s) {
        const auto make = [&](const char* name, const std::string& parent, const char* transform, std::initializer_list<std::pair<const char*, const char*>> parts) {
            const ed::CommandResult made = s.run("entity.create", parent.empty() ? obj({{"name", j::Value(name)}}) : obj({{"name", j::Value(name)}, {"parent", j::Value(parent)}}));
            const std::string id = made.ok ? text_of(made.value, "created") : std::string();
            bool ok = made.ok && s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")}, {"value", parsed(transform)}})).ok;
            for (const auto& [type, value] : parts) {
                const ed::CommandResult added = s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value(type)}, {"value", parsed(value)}}));
                if (!added.ok) std::printf("    %s: %s\n", type, added.error.c_str());
                ok = ok && added.ok;
            }
            return ok ? id : std::string();
        };
        const std::string ground = make("Ground", "", R"({"position": [0, -0.1, 0]})", {{"CsgCombine", "{}"}});
        return !ground.empty() && !make("Slab", ground, "{}", {{"CsgBrush", R"({"shape": "Box", "operation": "Add", "size": [40, 0.2, 40]})"}}).empty() &&
               !make("Sun", "", R"({"position": [0, 10, 0], "rotation": [-0.3663, 0.54, 0.2811, 0.7037]})", {{"Light", R"({"kind": "Directional", "intensity": 100000, "unit": "Candela"})"}}).empty() &&
               !make("Camera", "", R"({"position": [2.6, 1.4, 4.4], "rotation": [-0.0499, 0.3420, 0.0182, 0.9382]})", {{"Camera", R"({"fov": 42, "ev100": 15, "main": true})"}}).empty();
    }
    jage::ecs::Entity figure(ed::Session& s) const { return s.play_entity(jage::scene::LocalId::parse(placed)); }
    // One frame with the path the script asks for: 60 standing, 90 walking, then standing.
    void step(ed::Session& s) {
        if (s.world() != nullptr && figure(s).valid()) {
            const bool walks = tick >= 60 && tick < 150;
            const float speed = walks ? kPace : 0.0f;
            auto& matcher = *s.world()->get<an::MotionMatcher>(figure(s));
            matcher.tag_mask = kStand | kWalk;  // the path decides between them
            auto& path = matcher.trajectory;
            path.clear();
            for (const float ahead : {0.2f, 0.4f, 0.6f}) path.push_back({ahead, {0, speed * ahead}, 0});
        }
        s.tick(kTick);
        ++tick;
    }
    // Its takes stream in behind the play.
    bool starts(ed::Session& s) {
        if (!s.run("play.start").ok) return false;
        for (int i = 0; i < 2000 && s.playing(); ++i) {
            s.tick(kTick);
            const auto* state = s.world() != nullptr && figure(s).valid() ? s.world()->get_read<an::MotionMatchState>(figure(s)) : nullptr;
            if (state != nullptr && state->clip_index >= 0) return true;
        }
        return false;
    }
};

// The bones an animated frame of the play places, and the figure itself.
std::vector<jage::ecs::Entity> placed_by(ed::Session& s, jage::ecs::Entity figure) {
    std::vector<jage::ecs::Entity> out{figure};
    for (const auto& [id, at] : *an::presented(*s.world()).worlds) out.push_back(jage::ecs::Entity::from_id(id));
    return out;
}
// Where the renderer finds them.
std::vector<jage::scene::Mat4> drawn(ed::Session& s, const std::vector<jage::ecs::Entity>& bones) {
    std::vector<jage::scene::Mat4> out;
    const auto& worlds = *an::presented(*s.world()).worlds;
    for (const jage::ecs::Entity e : bones) {
        const auto it = worlds.find(e.id());
        out.push_back(it != worlds.end() ? it->second : jage::scene::world_of(*s.world(), e));
    }
    return out;
}
bool same(const std::vector<jage::scene::Mat4>& a, const std::vector<jage::scene::Mat4>& b) { return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof a[0]) == 0; }

void press(ed::EditorApp& app, p::Key key, bool shift = false) {
    p::Event e;
    e.type = p::EventType::KeyDown;
    e.key = key;
    e.mods.shift = shift;
    app.handle_event(e);
    e.type = p::EventType::KeyUp;
    app.handle_event(e);
}

}  // namespace

JAGE_TEST(rewind, a_key_goes_back_to_the_frame_as_it_was_drawn_and_the_window_says_what_it_played) {
    an::link_animation_components();
    Walker walker;
    JAGE_CHECK(walker.make());
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    JAGE_CHECK(app.init(error) && app.open_project(walker.dir.path(), error) && walker.place(s) && Walker::light(s));
    JAGE_CHECK(walker.starts(s));
    if (!s.playing()) { std::printf("    %s\n", error.c_str()); return; }
    const std::vector<jage::ecs::Entity> bones = placed_by(s, walker.figure(s));
    JAGE_CHECK(bones.size() > 20);
    std::vector<std::vector<jage::scene::Mat4>> seen;
    while (walker.tick < 240) {
        walker.step(s);
        seen.push_back(drawn(s, bones));
    }
    const ed::CommandResult live = s.run("anim.rewind.get");
    JAGE_CHECK(live.ok && live.value.find("figures")->as_array().size() == 1 && live.value.find("recording") != nullptr);
    JAGE_CHECK(!s.paused());  // asking stops nothing

    JAGE_CHECK(app.show_panel("animrewind") && app.frame(kTick));
    const std::size_t shown = seen.size();
    seen.push_back(drawn(s, bones));
    press(app, p::Key::F6);
    JAGE_CHECK(s.paused());
    const ed::RewindDesk& desk = ed::rewind_desk(s);
    JAGE_CHECK(desk.look != nullptr && desk.in_play);
    if (desk.look == nullptr) return;
    JAGE_CHECK(desk.frame == std::ssize(desk.look->frames) - 2);
    std::size_t differ = 0;
    for (int back = 1; back < 200; ++back) {
        s.tick(kTick);  // the paused play's next frame draws it
        differ += same(drawn(s, bones), seen[shown - static_cast<std::size_t>(back)]) ? 0 : 1;
        press(app, p::Key::F6);
    }
    JAGE_CHECK(differ == 0);
    for (int on = 0; on < 200; ++on) press(app, p::Key::F7);
    s.tick(kTick);
    JAGE_CHECK(same(drawn(s, bones), seen[shown]));

    // the foot that is said to stand is the one the world keeps under it, and the marks lie on the level of a figure whose ground nothing probes
    int told = 0, right = 0;
    float off_level = 0;
    const rw::Recording& look = *desk.look;
    an::Pose was, is;
    for (std::size_t i = 1; i < look.frames.size(); ++i) {
        const rw::Frame &a = look.frames[i - 1], &b = look.frames[i];
        look.pose(i - 1, was);
        look.pose(i, is);
        for (std::size_t side = 0; side < 2; ++side) off_level = std::max(off_level, std::fabs(rw::under_foot(look, b, is, side).y - b.root.m[13]));
        const bool left = b.contacts[0] > 0.5f, moves = b.root.m[14] > a.root.m[14] + 0.001f;
        if (!moves || left == (b.contacts[1] > 0.5f)) continue;
        const auto way = [&](std::size_t side) {
            const auto bone = static_cast<std::size_t>(look.feet[side]);
            const jage::schema::Vec3 from = a.root.transform_point(was[bone].t), to = b.root.transform_point(is[bone].t);
            return std::hypot(to.x - from.x, to.y - from.y, to.z - from.z);
        };
        ++told;
        right += way(left ? 0 : 1) < way(left ? 1 : 0) ? 1 : 0;
    }
    std::printf("    one foot stands in %d frames of the walk, the slower one in %d; the marks lie up to %.3f m off the figure's level\n", told, right, static_cast<double>(off_level));
    JAGE_CHECK(told > 5 && right == told && off_level < 0.001f);

    // the last change of its take: it stands again, because walking was not asked for any more
    press(app, p::Key::F6, true);
    JAGE_CHECK(app.frame(kTick));
    const ed::CommandResult cut = s.run("anim.rewind.show");
    JAGE_CHECK(cut.ok && cut.value.find("shown") != nullptr);
    jage::ui::Document& doc = *app.main_window().doc;
    const jage::ui::Element* now = doc.root().find("animrewind-now");
    JAGE_CHECK(now != nullptr && now->text().contains("Idle") && now->text().contains("Walk") && now->text().contains("cost"));
    const jage::ui::Element* why = doc.root().find("animrewind-word-1");
    JAGE_CHECK(why != nullptr && why->text().starts_with("Its path fits better"));
    if (why != nullptr) std::printf("    %s\n", why->text().c_str());
    if (now != nullptr) std::printf("    %s\n", now->text().c_str());
    JAGE_CHECK(doc.root().find("animrewind-row-0") != nullptr && doc.root().find("animrewind-row-1") != nullptr && doc.root().find("animrewind-view") != nullptr);
    bool refused = false;
    for (int i = 0; const jage::ui::Element* row = doc.root().find("animrewind-row-" + std::to_string(i)); ++i) {
        std::string line;
        for (std::size_t c = 0; c < row->child_count(); ++c) line += row->child(c)->text() + " | ";
        std::printf("    %s\n", line.c_str());
        refused = refused || (line.contains("Attack") && line.contains("not allowed: tag fight"));
    }
    JAGE_CHECK(refused);
    const std::vector<ed::RewindLine> lines = ed::rewind_lines(s);
    JAGE_CHECK(!lines.empty());
    press(app, p::Key::F6, true);
    JAGE_CHECK(app.frame(kTick));
    now = doc.root().find("animrewind-now");
    JAGE_CHECK(now != nullptr && now->text().contains("Walk") && now->text().contains("instead of"));

    std::string stills;
    if (p::get_env("JAGE_REWIND_STILLS", stills) && !stills.empty()) {
        // in the walk, where a foot stands on the ground: the Scene view beside the Game view
        const auto stands = [&] { const rw::Frame& f = desk.look->frames[static_cast<std::size_t>(desk.frame)]; return f.contacts[0] > 0.5f || f.contacts[1] > 0.5f; };
        for (int i = 0; i < 20 || (i < 80 && !stands()); ++i) press(app, p::Key::F7);
        app.set_dpi(2.0f);
        JAGE_CHECK(app.layout().dock("game", "viewport", ed::DockEdge::Right));
        app.rebuild_all();
        const auto draw = [&](const char* name) {
            app.set_size(1720, 1080);
            jage::assets::Image picture;
            picture.width = 3440;
            picture.height = 2160;
            const jage::test::HangDeadline wait(120);
            for (int drawn_frames = 0; drawn_frames < 200 && wait.open(); p::sleep_ns(2'000'000)) {
                (void)app.frame(kTick);
                if (!app.screenshot(picture.pixels, error)) break;
                const bool loads = ed::scene_view(s).assets_loading() > 0 || ed::game_view(s).assets_loading() > 0;
                drawn_frames = loads ? 0 : drawn_frames + 1;
                if (drawn_frames != 20) continue;
                s.camera.yaw = -0.9f;
                s.camera.pitch = -0.2f;
                JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(walker.placed)})}})).ok && s.run("view.focus").ok);
            }
            JAGE_CHECK(!picture.pixels.empty() && p::write_file(p::join(stills, name), jage::assets::encode_png(picture)));
        };
        draw("wide.png");
        JAGE_CHECK(app.layout().dock("animrewind", "inspector", ed::DockEdge::Center));
        app.rebuild_all();
        draw("narrow.png");
    }

    // going on ends the look back
    s.pause(false);
    walker.step(s);
    walker.step(s);
    JAGE_CHECK(desk.look == nullptr && !s.paused());

    // off, a play keeps nothing
    JAGE_CHECK(s.run("anim.rewind.watch", obj({{"keeps", j::Value(false)}})).ok);
    walker.step(s);
    JAGE_CHECK(!rw::recording(s.world()->id()) && rw::figures(s.world()->id()).empty());
    JAGE_CHECK(!s.run("anim.rewind.back").ok && !s.paused());
}

// Written with commands, put on a figure of the play and taken off: the live view, the figure's last seconds and the file say the same.
JAGE_TEST(rewind, a_movement_modifier_is_written_undone_and_put_on_a_figure_of_the_play) {
    an::link_animation_components();
    Walker walker;
    JAGE_CHECK(walker.make());
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(walker.dir.path(), error) && walker.place(s));
    const char* file = "figure/tired.movemod.json";
    const auto run = [&](const char* command, const j::Value& args) {
        const ed::CommandResult r = s.run(command, args);
        if (!r.ok) std::printf("    %s: %s\n", command, r.error.c_str());
        return r;
    };
    const auto text = [&] {
        std::string out;
        return p::read_text(p::join(walker.dir.path(), std::string("assets/") + file), out) ? out : std::string();
    };
    // a file a command makes is an asset at once, and none any more once it is taken back
    const auto listed = [&](const char* path) { return s.assets()->find_path(path) != nullptr; };
    for (const auto& [command, made] : {std::pair{"anim.graph.new", "figure/steps.animgraph.json"}, std::pair{"anim.posedb.new", "figure/steps.posedb.json"}})
        JAGE_CHECK(run(command, obj({{"path", j::Value(made)}})).ok && listed(made) && s.run("edit.undo").ok && !listed(made));
    JAGE_CHECK(run("anim.modifier.new", obj({{"path", j::Value(file)}})).ok && listed(file));
    JAGE_CHECK(run("anim.modifier.set", obj({{"path", j::Value(file)}, {"in", j::Value(0.1)}, {"out", j::Value(0.1)}})).ok);
    JAGE_CHECK(run("anim.modifier.add_part", obj({{"path", j::Value(file)}, {"part", parsed(R"({"kind": "pace", "walk": [1, 0.5]})")}, {"at", j::Value(0)}})).ok);
    const std::string one = text();
    // a bound strength is taken back with null
    JAGE_CHECK(run("anim.modifier.set", obj({{"path", j::Value(file)}, {"strength_from", parsed(R"({"component": "Wound", "field": "depth"})")}})).ok && text().find("strength_from") != std::string::npos);
    JAGE_CHECK(run("anim.modifier.set", obj({{"path", j::Value(file)}, {"strength_from", j::Value()}})).ok && text() == one);
    JAGE_CHECK(run("anim.modifier.add_part", obj({{"path", j::Value(file)}, {"part", parsed(R"({"kind": "signal", "event": "breath", "at": "foot_down"})")}, {"at", j::Value(0)}})).ok);
    const std::string two = text();
    JAGE_CHECK(!one.empty() && two != one && s.run("edit.undo").ok && text() == one && s.run("edit.redo").ok && text() == two);
    JAGE_CHECK(!s.run("anim.modifier.add_part", obj({{"path", j::Value(file)}, {"part", parsed(R"({"kind": "no such kind"})")}})).ok && text() == two);

    // its parts are changed, moved and removed one by one, and what a command answers is what the file holds
    const auto kinds_of = [&] {
        const ed::CommandResult r = run("anim.modifier.get", obj({{"path", j::Value(file)}}));
        const j::Value* parts = r.ok ? r.value.find("modifier")->find("parts") : nullptr;
        std::string out;
        if (parts != nullptr) for (const j::Value& v : parts->as_array()) out += text_of(v, "kind") + " ";
        return out;
    };
    JAGE_CHECK(kinds_of() == "signal pace ");
    JAGE_CHECK(run("anim.modifier.move_part", obj({{"path", j::Value(file)}, {"index", j::Value(0)}, {"to", j::Value(1)}})).ok && kinds_of() == "pace signal ");
    JAGE_CHECK(run("anim.modifier.set_part", obj({{"path", j::Value(file)}, {"index", j::Value(0)}, {"part", parsed(R"({"run": 0.75})")}})).ok && text().find("0.75") != std::string::npos);
    JAGE_CHECK(run("anim.modifier.set_part", obj({{"path", j::Value(file)}, {"index", j::Value(0)}, {"part", parsed(R"({"run": null})")}})).ok && text().find("0.75") == std::string::npos);
    JAGE_CHECK(!s.run("anim.modifier.remove_part", obj({{"path", j::Value(file)}, {"index", j::Value(2)}})).ok);
    JAGE_CHECK(run("anim.modifier.add_part", obj({{"path", j::Value(file)}, {"part", parsed(R"({"kind": "pace", "turn": 0.5})")}, {"at", j::Value(2)}})).ok && kinds_of() == "pace signal pace ");
    JAGE_CHECK(run("anim.modifier.remove_part", obj({{"path", j::Value(file)}, {"index", j::Value(2)}})).ok && kinds_of() == "pace signal ");
    // a leg that limps is written as any part, and the command line reads the same file: what it holds, and what in it is wrong
    JAGE_CHECK(run("anim.modifier.add_part", obj({{"path", j::Value(file)}, {"part", parsed(R"({"kind": "gait", "leg": "left", "ground_time": [1, 0.65]})")}})).ok && kinds_of() == "pace signal gait ");
    const auto told = [&](const std::string& path, p::ProcessResult& out, int exit_code) {
        const std::string_view cli[] = {"anim", "modifier", path};
        return jage::test::run_process(JAGE_CLI_BINARY, cli, out, exit_code);
    };
    p::ProcessResult whole, faulty;
    JAGE_CHECK(told(p::join(walker.dir.path(), std::string("assets/") + file), whole, 0) && whole.stdout_text.find("modifier tired") != std::string::npos && whole.stdout_text.find("ground_time") != std::string::npos);
    const std::string broken = p::join(walker.dir.path(), "broken.movemod.json");
    JAGE_CHECK(p::write_text(broken, R"({"format": "jage-move-modifier", "name": "broken", "parts": [{"kind": "no such kind"}]})") && told(broken, faulty, 3) && faulty.stdout_text.find("no such kind") != std::string::npos);
    JAGE_CHECK(run("anim.modifier.remove_part", obj({{"path", j::Value(file)}, {"index", j::Value(2)}})).ok && kinds_of() == "pace signal ");
    const ed::CommandResult kinds = run("anim.modifier.kinds", {});
    std::string names;
    if (kinds.ok) for (const j::Value& v : kinds.value.find("kinds")->as_array()) names += text_of(v, "kind") + " ";
    for (const char* kind : {"layer", "takes", "pace", "signal"}) JAGE_CHECK(names.find(kind) != std::string::npos);

    const j::Value blast("figure/blast.movemod.json");
    JAGE_CHECK(run("anim.modifier.new", obj({{"path", blast}})).ok);
    JAGE_CHECK(run("anim.modifier.add_part", obj({{"path", blast}, {"part", parsed(R"({"kind": "stagger", "way": [0, 1], "seconds": 1, "dodge_from": 0.5})")}})).ok);
    JAGE_CHECK(run("anim.modifier.set", obj({{"path", blast}, {"in", j::Value(0)}, {"out", j::Value(0)}, {"hold", j::Value("parts")}})).ok);

    JAGE_CHECK(walker.starts(s));
    if (!s.playing()) return;
    while (walker.tick < 60) walker.step(s);
    const j::Value figure(static_cast<double>(walker.figure(s).id()));
    JAGE_CHECK(run("anim.modifier.put", obj({{"entity", figure}, {"modifier", j::Value(file)}, {"strength", j::Value(0.5)}})).ok);
    while (walker.tick < 90) walker.step(s);
    const ed::CommandResult live = run("anim.live", obj({{"entity", figure}}));
    const j::Value* on = live.ok ? live.value.find("animators")->as_array()[0].find("modifiers") : nullptr;
    JAGE_CHECK(on != nullptr && on->as_array().size() == 1 && text_of(on->as_array()[0], "name") == "tired" && on->as_array()[0].find("strength")->as_double() == 0.5);
    const ed::CommandResult parts = run("anim.modifier.strength", obj({{"entity", figure}, {"modifier", j::Value(file)}, {"strength", j::Value(0.5)}}));
    const j::Value* row = parts.ok ? parts.value.find("modifiers")->as_array()[0].find("parts") : nullptr;
    JAGE_CHECK(row != nullptr && !row->as_array().empty() && !text_of(row->as_array()[0], "rests").empty());
    if (on != nullptr) JAGE_CHECK(std::fabs(live.value.find("animators")->as_array()[0].find("pace")->find("walk")->as_double() - 0.75) < 1e-6);
    const ed::CommandResult weaker = run("anim.modifier.strength", obj({{"entity", figure}, {"modifier", j::Value(file)}, {"strength", j::Value(0.25)}}));
    JAGE_CHECK(weaker.ok && weaker.value.find("modifiers")->as_array().size() == 1 && weaker.value.find("modifiers")->as_array()[0].find("strength")->as_double() == 0.25);
    JAGE_CHECK(!s.run("anim.modifier.strength", obj({{"entity", j::Value(0.5)}, {"modifier", j::Value(file)}, {"strength", j::Value(1)}})).ok);
    JAGE_CHECK(run("anim.modifier.take", obj({{"entity", figure}, {"modifier", j::Value(file)}})).ok);
    while (walker.tick < 120) walker.step(s);
    const auto& last = *s.world()->get_read<an::MoveModifiers>(walker.figure(s));
    JAGE_CHECK(last.active.empty() && last.pace.walk == 1);

    rw::Recording kept;
    JAGE_CHECK(rw::snapshot(s.world()->id(), walker.figure(s), kept));
    std::size_t with = 0;
    for (const rw::Tick& t : kept.ticks) with += t.modifier_count == 1 && kept.modifiers[t.modifiers[0].name] == "tired" ? 1 : 0;
    std::printf("    %zu of %zu recorded ticks show the modifier\n", with, kept.ticks.size());
    JAGE_CHECK(with == 18);  // half a second at 30 ticks a second, and the 0.1 s it takes to go

    // a reaction from the palette or the command line: with its way, and broken off from the moment it allows
    JAGE_CHECK(!s.run("anim.modifier.react", obj({{"entity", figure}, {"modifier", blast}, {"direction", j::Value(90)}, {"way", parsed("[1, 0, 0]")}})).ok);
    JAGE_CHECK(run("anim.modifier.react", obj({{"entity", figure}, {"modifier", blast}, {"direction", j::Value(90)}, {"strength", j::Value(0.5)}})).ok);
    const auto on_after = [&](int frames) { const auto until = walker.tick + frames; while (walker.tick < until) walker.step(s); return *s.world()->get_read<an::MoveModifiers>(walker.figure(s)); };
    const auto first = on_after(3);
    JAGE_CHECK(first.active.size() == 1 && std::fabs(first.active[0].direction - 90) < 0.01f && first.pace.push.x > 0.5f && first.pace.control == 0);
    JAGE_CHECK(!s.run("anim.modifier.break_off", obj({{"entity", figure}})).ok);
    (void)on_after(24);  // 0.45 s after its start: a stagger of one second allows a dodge from its half on
    JAGE_CHECK(!s.run("anim.modifier.break_off", obj({{"entity", figure}})).ok);
    (void)on_after(6);
    JAGE_CHECK(run("anim.modifier.break_off", obj({{"entity", figure}})).ok);
    const auto off = on_after(2);
    JAGE_CHECK(off.active.empty() && off.pace.control == 1);
}

JAGE_TEST(rewind, a_saved_figure_opens_in_another_editor_and_an_annotation_takes_it_along) {
    an::link_animation_components();
    Walker walker;
    JAGE_CHECK(walker.make());
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(walker.dir.path(), error) && walker.place(s) && walker.starts(s));
    if (!s.playing()) { std::printf("    %s\n", error.c_str()); return; }
    while (walker.tick < 200) walker.step(s);

    // what the annotation overlays write while the scene plays
    const std::vector<std::uint8_t> png = jage::assets::encode_png(jage::assets::Image{.width = 1, .height = 1, .pixels = {0, 0, 0, 255}});
    ann::Annotation a;
    a.project_id = "demo";
    a.category = "look";
    a.summary = "it hitches here";
    a.image.width = a.image.height = 1;
    std::string package;
    JAGE_CHECK(ann::write_annotation(ann::project_root(walker.dir.path()), a, png, png, package, error));
    ann::Annotation again;
    JAGE_CHECK(ann::read_annotation(package, again, error) && again.files.animation == ann::kAnimationFile);
    std::vector<std::uint8_t> bytes;
    rw::Recording taken;
    JAGE_CHECK(p::read_file(p::join(package, ann::kAnimationFile), bytes) && rw::read(bytes, taken, error) && taken.ticks.size() > 90);

    JAGE_CHECK(s.run("anim.rewind.cut_back").ok);
    const ed::CommandResult saved = s.run("anim.rewind.save");
    s.finish_background();
    JAGE_CHECK(saved.ok);
    const ed::CommandResult here = s.run("anim.rewind.get");
    std::vector<p::FileInfo> files;
    const std::string folder = p::join(walker.dir.path(), "cache/rewind");
    JAGE_CHECK(p::list_directory(folder, files) && files.size() == 1 && files[0].name.ends_with(rw::kFileEnding));
    // its play ends: the seconds stay to be looked at
    JAGE_CHECK(s.run("play.stop").ok);
    JAGE_CHECK(ed::rewind_desk(s).look != nullptr && !ed::rewind_desk(s).in_play && s.run("anim.rewind.back").ok);
    if (files.empty()) return;

    Walker elsewhere;  // without the figure, its takes and its scene
    JAGE_CHECK(jage::scene::Project::create(elsewhere.dir.path(), "other", error));
    ed::Session other;
    other.autosave_enabled = false;
    JAGE_CHECK(other.open_project(elsewhere.dir.path(), error));
    JAGE_CHECK(p::read_file(p::join(folder, files[0].name), bytes) && p::write_file(p::join(elsewhere.dir.path(), "figure.animrewind"), bytes));
    const ed::CommandResult opened = other.run("anim.rewind.open", obj({{"path", j::Value("figure.animrewind")}}));
    if (!opened.ok) std::printf("    %s\n", opened.error.c_str());
    other.finish_background();
    const ed::CommandResult there = other.run("anim.rewind.get");
    JAGE_CHECK(there.ok && there.value.find("shown") != nullptr);
    if (there.value.find("shown") == nullptr || here.value.find("shown") == nullptr) return;
    JAGE_CHECK(j::write(*there.value.find("shown")) == j::write(*here.value.find("shown")));
    JAGE_CHECK(ed::rewind_lines(other).size() > 20);  // the figure itself is drawn too: no world holds it here

    const std::vector<std::uint8_t> half(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(bytes.size() / 2));
    JAGE_CHECK(p::write_file(p::join(elsewhere.dir.path(), "half.animrewind"), half));
    const ed::CommandResult refused = other.run("anim.rewind.open", obj({{"path", j::Value("half.animrewind")}}));
    other.finish_background();
    JAGE_CHECK(ed::rewind_desk(other).file.ends_with("figure.animrewind"));
    (void)refused;
}
