#include "../src/calm_numbers.hpp"
#include "../src/vfx_graph_preview.hpp"
#include "jage/animation/components.hpp"
#include "jage/renderer/material_types.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#if !defined(_WIN32)
#include <sys/stat.h>
#endif
#include <chrono>
#include <cmath>
#include "jage/ui/canvas.hpp"
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <map>
#include <memory>
#include <optional>
#include <numbers>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "jage/scripting/component_sources.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/build/package_resolve.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/hash.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/ui/document.hpp"
#include "inspector_attributes.hpp"
#include "jage/core/profiler.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/bar_fit.hpp"
#include "jage/editor/icons.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/create_objects.hpp"
#include "jage/editor/docking.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/gizmo.hpp"
#include "jage/editor/graph_canvas.hpp"
#include "jage/editor/hierarchy.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/ide.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/menus.hpp"
#include "jage/renderer/post.hpp"
#include "jage/editor/renderer_features.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/editor/panels.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/editor/view_tool.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/app_menu.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/crash_view.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/text/localization.hpp"
#include "jage/ui/layout.hpp"
#include "jage/ui/text_layout.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/host.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/platform/profile_recording.hpp"
#include "profile_memory.hpp"
#include "jage/platform/time.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace sc = jage::schema;

enum class Mode : std::uint8_t { Idle, Walk, Run };
JAGE_ENUM(Mode, {"Idle", 0}, {"Walk", 1}, {"Run", 2});
struct Inner { float depth = 1; };
JAGE_STRUCT(Inner, 1) { JAGE_FIELD(depth); }
struct IconTag { static constexpr std::string_view name = "texture"; };
struct EveryKind {
    bool flag = true; std::int32_t count = 3; float ratio = 0.5f; sc::Vec2 uv{}; sc::Vec3 pos{}; sc::Vec4 v4{}; sc::Quat rot{}; sc::Color tint{};
    sc::StringId tag{}; Mode mode = Mode::Walk; sc::EntityRef target{}; Inner inner{}; float fixed[3] = {1, 2, 3}; std::vector<float> weights{};
    sc::LocalizedString title{}; sc::LocalizedAsset<IconTag> icon{}; sc::AssetRef<IconTag> sprite{};
};
JAGE_COMPONENT(EveryKind, 1) { JAGE_FIELD(flag); JAGE_FIELD(count).range(0, 10); JAGE_FIELD(ratio).range(0, 1).step(0.05); JAGE_FIELD(uv); JAGE_FIELD(pos); JAGE_FIELD(v4); JAGE_FIELD(rot); JAGE_FIELD(tint); JAGE_FIELD(tag); JAGE_FIELD(mode); JAGE_FIELD(target); JAGE_FIELD(inner); JAGE_FIELD(fixed); JAGE_FIELD(weights); JAGE_FIELD(title); JAGE_FIELD(icon); JAGE_FIELD(sprite); }
constexpr const char* kKit = R"({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0, 1]}], "nodes": [{"mesh": 0, "name": "Cube"}, {"mesh": 1, "name": "Lid"}], "meshes": [{"name": "Cube", "primitives": [{"attributes": {"POSITION": 0}, "indices": 1}]}, {"name": "Lid", "primitives": [{"attributes": {"POSITION": 0}, "indices": 1}]}], "accessors": [{"bufferView": 0, "componentType": 5126, "count": 8, "type": "VEC3", "min": [-0.5, -0.5, -0.5], "max": [0.5, 0.5, 0.5]}, {"bufferView": 1, "componentType": 5123, "count": 36, "type": "SCALAR"}], "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 96}, {"buffer": 0, "byteOffset": 96, "byteLength": 72}], "buffers": [{"byteLength": 168, "uri": "data:application/octet-stream;base64,AAAAvwAAAL8AAAC/AAAAPwAAAL8AAAC/AAAAPwAAAD8AAAC/AAAAvwAAAD8AAAC/AAAAvwAAAL8AAAA/AAAAPwAAAL8AAAA/AAAAPwAAAD8AAAA/AAAAvwAAAD8AAAA/AAACAAEAAAADAAIABAAFAAYABAAGAAcAAAABAAUAAAAFAAQAAwAHAAYAAwAGAAIAAAAEAAcAAAAHAAMAAQACAAYAAQAGAAUA"}]})";
struct ShapeTag { static constexpr std::string_view name = "mesh"; };
struct RefSlot { sc::EntityRef who{}; sc::AssetRef<IconTag> tex{}; };
JAGE_STRUCT(RefSlot, 1) { JAGE_FIELD(who); JAGE_FIELD(tex); }
struct RefLists {
    sc::EntityRef target{}; sc::AssetRef<IconTag> icon{}; std::vector<sc::AssetRef<IconTag>> textures{}; std::vector<sc::EntityRef> targets{};
    std::vector<sc::AssetRef<IconTag>> layers{}; sc::AssetRef<IconTag> pair[2]{}; sc::AssetRef<ShapeTag> shape{}; std::vector<RefSlot> slots{};
};
JAGE_COMPONENT(RefLists, 1) { JAGE_FIELD(target); JAGE_FIELD(icon); JAGE_FIELD(textures); JAGE_FIELD(targets); JAGE_FIELD(layers).first_is("icon"); JAGE_FIELD(pair); JAGE_FIELD(shape); JAGE_FIELD(slots); }
struct Tether { sc::EntityRef to{}; sc::Vec3 knot{}; };
JAGE_COMPONENT(Tether, 1) { JAGE_FIELD(to); JAGE_FIELD(knot); }
struct WideNumbers { double phase = 0; std::uint64_t id = 0; };
JAGE_COMPONENT(WideNumbers, 1) { JAGE_FIELD(phase).range(0.0001, 100000); JAGE_FIELD(id); }
struct WideTurn { jage::schema::Quatd turn{}; };
JAGE_COMPONENT(WideTurn, 1) { JAGE_FIELD(turn); }

namespace {
jage::test::TempDir temp_project(const char* tag) { jage::test::TempDir root(std::string("shell-") + tag, false); std::string error; (void)jage::scene::Project::create(root.path(), "shell", error); return root; }
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
std::size_t count_type(const jage::ui::Element& root, std::string_view type) { std::size_t n = 0; root.visit([&](const jage::ui::Element& e) { if (e.type() == type) ++n; }); return n; }
std::size_t count_class(const jage::ui::Element& root, std::string_view cls) { std::size_t n = 0; root.visit([&](const jage::ui::Element& e) { if (e.has_class(cls)) ++n; }); return n; }
std::string shader_library_note() {
    std::string env;
    const bool has_env = p::get_env("JAGE_SHADER_LIBRARY", env);
    return " (shader library: " + jage::shaders::engine_library_path() + (has_env ? ", JAGE_SHADER_LIBRARY=" + env : ", JAGE_SHADER_LIBRARY unset") + ")";
}
}  // namespace

JAGE_TEST(docking, layout_operations_normalise_persist_and_round_trip) {
    ed::DockLayout fx;
    JAGE_CHECK(fx.reopen("vfxgraph") && fx.find_panel("vfxgraph") == fx.find_panel("viewport"));
    JAGE_CHECK(fx.reopen("animgraph") && fx.find_panel("animgraph") == fx.find_panel("viewport"));
    JAGE_CHECK(fx.dock("vfxgraph", "inspector", ed::DockEdge::Center));
    JAGE_CHECK(fx.reopen("vfxgraph") && fx.find_panel("vfxgraph") == fx.find_panel("inspector"));
    ed::DockLayout l;
    JAGE_CHECK(l.contains("viewport") && l.contains("inspector") && l.contains("hierarchy") && l.contains("console") && l.contains("game") && l.panels().size() == 8);
    const std::string before = l.text();
    JAGE_CHECK(before.find("hsplit 0.78") != std::string::npos && before.find("group: viewport*") != std::string::npos);
    JAGE_CHECK(l.activate("console") && l.text().find("console*") != std::string::npos);
    JAGE_CHECK(l.close("validation") && !l.contains("validation") && l.panels().size() == 7);
    // docking next to a panel splits its group; center adds a tab
    JAGE_CHECK(l.dock("validation", "inspector", ed::DockEdge::Bottom) && l.text().find("vsplit 0.70") != std::string::npos);
    JAGE_CHECK(l.dock("profiler", "viewport", ed::DockEdge::Center));
    ed::DockNode* vp = l.find_panel("viewport");
    JAGE_CHECK(vp != nullptr && vp->tabs.size() == 3 && vp->tabs[1] == "game" && vp->tabs[2] == "profiler" && vp->active == 2);
    // closing the last tab of a split child collapses the split
    JAGE_CHECK(l.close("validation") && l.text().find("vsplit 0.70") == std::string::npos && l.contains("inspector"));
    // undock into a floating group and back
    JAGE_CHECK(l.undock("console", 10, 20, 300, 200) && l.floating().size() == 1 && l.contains("console") && l.text().find("floating") != std::string::npos);
    JAGE_CHECK(l.redock_floating(0, "hierarchy", ed::DockEdge::Top) && l.floating().empty() && l.contains("console"));
    JAGE_CHECK(l.set_ratio(l.root().id, 0.6f) && l.root().ratio == 0.6f && !l.set_ratio(9999, 0.5f));
    JAGE_CHECK(l.dock_root("session", ed::DockEdge::Top) && l.root().split == ed::DockSplit::Vertical && l.root().first->tabs[0] == "session");
    // persistence
    const j::Value json = l.to_json();
    ed::DockLayout back;
    JAGE_CHECK(back.from_json(json) && back.text() == l.text());
    // the palette lies over the layout: it never docks, and a layout saved with it docked loses it
    JAGE_CHECK(!l.dock_root("palette", ed::DockEdge::Top) && !l.dock("palette", "inspector", ed::DockEdge::Center) && !l.undock("palette", 0, 0, 100, 100) && !l.contains("palette"));
    // a layout naming unknown panels drops them and keeps the rest; an empty layout resets to the default
    j::Value bad;
    j::ParseError err;
    JAGE_CHECK(j::parse(R"({"root": {"id": 1, "tabs": ["nope", "palette", "viewport"], "active": 0}})", bad, err) && back.from_json(bad) && back.panels().size() == 1 && back.panels()[0] == "viewport");
    JAGE_CHECK(j::parse(R"({"root": {"id": 1, "tabs": ["nope"]}})", bad, err) && back.from_json(bad) && back.panels().size() == 8);
    JAGE_CHECK(ed::panel_infos().size() == 36 && ed::panel_info("test.studio") && ed::panel_info("tile_palette") && ed::panel_info("keytest") && ed::panel_info("roads") && ed::panel_info("road_profile") && ed::panel_info("paint") != nullptr && ed::panel_info("preferences") != nullptr && ed::panel_info("sequencer") != nullptr && ed::panel_info("slicer") != nullptr && ed::panel_info("world_audit") != nullptr && ed::panel_info("vfxgraph") != nullptr && ed::panel_info("terrain") != nullptr && ed::panel_info("annotations") != nullptr && ed::panel_info("localisation") != nullptr && ed::panel_info("build") != nullptr && ed::panel_info("liveops") == nullptr && ed::panel_info("packages") != nullptr && ed::panel_info("game")->shortcut == "Cmd+9" && ed::panel_info("inspector")->shortcut == "Cmd+3" && ed::panel_info("nope") == nullptr);
}

JAGE_TEST(panels, crowd_and_layer_fractions_copy_every_bit_between_fields) {
    jage::animation::link_animation_components();
    const auto* crowd = sc::find_type("CrowdMember");
    const auto* layer = sc::find_type("AnimatorLayerState");
    JAGE_CHECK(crowd && layer);
    if (!crowd || !layer) return;
    for (const std::uint64_t bits : {1ULL, 0x8000000000000000ULL, 0xfedcba9876543211ULL, 0xffffffffffffffffULL}) {
        jage::animation::CrowdMember member;
        member.phase = bits;
        jage::animation::AnimatorLayerState state;
        jage::ui::Document doc;
        std::vector<std::uint64_t> edits;
        const auto commit = [&](const ed::FieldRef&, const j::Value& v, bool) { edits.push_back(v.as_uint()); };
        ed::build_component_widgets(doc.root(), *crowd, "CrowdMember", sc::to_json(*crowd, &member), nullptr, commit);
        ed::build_component_widgets(doc.root(), *layer, "AnimatorLayerState", sc::to_json(*layer, &state), nullptr, commit);
        auto* from = doc.root().find("field-CrowdMember-phase");
        auto* to = doc.root().find("field-AnimatorLayerState-time.fraction");
        JAGE_CHECK(from && to && from->child(1) && to->child(1));
        if (!from || !to || !from->child(1) || !to->child(1)) return;
        const std::string shown = from->child(1)->text();
        JAGE_CHECK(shown.starts_with("0."));
        if (bits == 0x8000000000000000ULL) JAGE_CHECK(shown == "0.5");
        auto* text = to->child(1);
        text->set_text(shown);
        text->on_change(*text);
        JAGE_CHECK(edits.size() == 1 && edits.back() == bits);
        text->set_text("1/4");
        text->on_change(*text);
        JAGE_CHECK(edits.size() == 2 && edits.back() == 0x4000000000000000ULL);
    }
}

JAGE_TEST(panels, inspector_numbers_read_back_as_the_same_float) {
    // %.4g showed 16384.123 as 1.638e+04: an edit of the field committed the shown digits, 0.123 m off
    const sc::Type* t = sc::find_type("EveryKind");
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    std::vector<std::uint8_t> storage(t->size);
    t->copy != nullptr ? t->copy(storage.data(), t->defaults) : (void)std::memcpy(storage.data(), t->defaults, t->size);
    EveryKind& v = *reinterpret_cast<EveryKind*>(storage.data());
    v.pos = {16384.123f, -0.1f, 1234.5678f};
    v.ratio = 0.123456789f;
    const j::Value value = sc::to_json(*t, storage.data());
    if (t->destroy != nullptr) t->destroy(storage.data());
    jage::ui::Document doc;
    std::vector<std::string> commits;
    ed::build_component_widgets(doc.root(), *t, "EveryKind", value, nullptr, [&](const ed::FieldRef& f, const j::Value& c, bool) { commits.push_back(f.path + "=" + j::write(c)); });
    jage::ui::Element* pos = doc.root().find("field-EveryKind-pos");
    jage::ui::Element* ratio = doc.root().find("field-EveryKind-ratio");
    JAGE_CHECK(pos != nullptr && ratio != nullptr);
    if (pos == nullptr || ratio == nullptr) return;
    std::vector<std::string> shown;
    std::vector<jage::ui::Element*> axes;
    pos->visit([&](jage::ui::Element& e) { if (e.has_class("jage-axis__value")) { shown.push_back(e.attribute("data-number")); axes.push_back(&e); } });
    JAGE_CHECK(shown.size() == 3);
    const float want[3] = {16384.123f, -0.1f, 1234.5678f};
    for (std::size_t i = 0; i < shown.size() && i < 3; ++i) JAGE_CHECK(std::strtof(shown[i].c_str(), nullptr) == want[i]);
    jage::ui::Element* text = nullptr;
    ratio->visit([&](jage::ui::Element& e) { if (text == nullptr && e.type() == "TextField") text = &e; });
    // the field shows seven digits and holds them all; confirming it untouched, with or without the focus, writes nothing
    JAGE_CHECK(text != nullptr && text->text() == "0.1234568" && std::strtof(text->attribute("data-number").c_str(), nullptr) == 0.123456789f);
    if (text != nullptr) axes.push_back(text);
    for (jage::ui::Element* e : axes) {
        e->on_change(*e);
        e->on_focus(*e);
        JAGE_CHECK(e->text() == e->attribute("data-number"));
        e->on_change(*e);
    }
    JAGE_CHECK(commits.empty());
    // one axis edited: the others go along with every digit
    if (axes.size() == 4) { axes[1]->set_text("2"); axes[1]->on_change(*axes[1]); }
    JAGE_CHECK(commits.size() == 1 && commits[0].find("16384.123") != std::string::npos && commits[0].find("1234.5677") != std::string::npos);
    if (!commits.empty()) std::printf("    one axis edited: %s\n", commits[0].c_str());
    if (text != nullptr) { text->set_text("0.123456791"); text->on_change(*text); }
    JAGE_CHECK(!commits.empty() && static_cast<float>(std::strtod(commits.back().substr(commits.back().find('=') + 1).c_str(), nullptr)) == 0.123456789f);
    // a double keeps every bit, a U64 above 2^63 its digits, a slider's bounds read positional
    const sc::Type* wt = sc::find_type("WideNumbers");
    JAGE_CHECK(wt != nullptr);
    if (wt == nullptr) return;
    WideNumbers wide;
    wide.phase = 1234.56789012345;
    wide.id = 0xfedcba9876543211u;
    jage::ui::Document wdoc;
    std::vector<j::Value> wide_commits;
    ed::build_component_widgets(wdoc.root(), *wt, "WideNumbers", sc::to_json(*wt, &wide), nullptr, [&](const ed::FieldRef&, const j::Value& v, bool) { wide_commits.push_back(v); });
    std::vector<std::string> texts, bounds;
    std::vector<jage::ui::Element*> fields;
    wdoc.root().visit([&](jage::ui::Element& e) {
        if (e.type() == "TextField") { texts.push_back(e.text()); fields.push_back(&e); }
        if (e.type() == "Slider") { bounds.push_back(e.attribute("data-min")); bounds.push_back(e.attribute("data-max")); }
    });
    JAGE_CHECK(texts.size() == 2 && std::strtod(texts[0].c_str(), nullptr) == 1234.56789012345 && texts[1] == "18364758544493064721");
    JAGE_CHECK(bounds.size() == 2 && bounds[0] == "0.0001" && bounds[1] == "100000");  // a log slider names its range in data-min and data-max
    // confirming the texts commits the same bits: a U64 went through strtod and llround (2^63 and up: platform-split overflow)
    if (fields.size() != 2) return;
    fields[1]->on_change(*fields[1]);
    fields[1]->set_text("9007199254740993");
    fields[1]->on_change(*fields[1]);
    fields[1]->set_text("18446744073709551615");
    fields[1]->on_change(*fields[1]);
    fields[1]->set_text("18364758544493064721");
    fields[1]->on_change(*fields[1]);
    JAGE_CHECK(wide_commits.size() == 3);  // the untouched text wrote nothing
    if (wide_commits.size() != 3) return;
    const auto bits = [&](std::size_t i) { return static_cast<std::uint64_t>(wide_commits[i].as_int()); };
    std::printf("U64 edits commit %llx, %llu, %llx\n", static_cast<unsigned long long>(bits(0)), static_cast<unsigned long long>(bits(1)), static_cast<unsigned long long>(bits(2)));
    JAGE_CHECK(bits(0) == 9007199254740993u && bits(1) == UINT64_MAX && bits(2) == 0xfedcba9876543211u);
}

namespace {
std::array<double, 4> turn_of(double ex, double ey, double ez) {
    const double cr = std::cos(ex * std::numbers::pi / 360), sr = std::sin(ex * std::numbers::pi / 360), cp = std::cos(ey * std::numbers::pi / 360), sp = std::sin(ey * std::numbers::pi / 360), cy = std::cos(ez * std::numbers::pi / 360), sy = std::sin(ez * std::numbers::pi / 360);
    return {sr * cp * cy - cr * sp * sy, cr * sp * cy + sr * cp * sy, cr * cp * sy - sr * sp * cy, cr * cp * cy + sr * sp * sy};
}
double turn_offset(const std::array<double, 4>& a, const std::array<double, 4>& b) {
    double plus = 0, minus = 0;
    for (std::size_t k = 0; k < 4; ++k) { plus = std::max(plus, std::fabs(a[k] - b[k])); minus = std::max(minus, std::fabs(a[k] + b[k])); }
    return std::min(plus, minus);
}
}  // namespace

// Bug: at a pitch of 90 degrees the euler text was rounding noise ((30, 90, 40) as (90, 90, 90)), and 45 showed as 45.00000000000001
JAGE_TEST(panels, inspector_quatd_euler_degrees_read_back_as_the_same_quaternion) {
    const sc::Type* t = sc::find_type("WideTurn");
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    struct Case { double x, y, z; const char* roll; };
    for (const Case c : {Case{0, 0, 179.123456789, "179.123456789"}, Case{0, 0, 45, "45"}, Case{30, 90, 40, nullptr}, Case{30, -90, 40, nullptr}}) {
        const std::array<double, 4> q = turn_of(c.x, c.y, c.z);
        WideTurn turn;
        turn.turn = {q[0], q[1], q[2], q[3]};
        jage::ui::Document doc;
        std::vector<j::Value> commits;
        ed::build_component_widgets(doc.root(), *t, "WideTurn", sc::to_json(*t, &turn), nullptr, [&](const ed::FieldRef&, const j::Value& v, bool) { commits.push_back(v); });
        std::vector<jage::ui::Element*> axes;
        doc.root().visit([&](jage::ui::Element& e) { if (e.has_class("jage-axis__value")) axes.push_back(&e); });
        JAGE_CHECK(axes.size() == 3);
        if (axes.size() != 3) continue;
        const std::array<double, 4> back = turn_of(std::strtod(axes[0]->text().c_str(), nullptr), std::strtod(axes[1]->text().c_str(), nullptr), std::strtod(axes[2]->text().c_str(), nullptr));
        std::printf("euler (%g, %g, %g) shown as (%s, %s, %s), its quaternion off by %.3g\n", c.x, c.y, c.z, axes[0]->text().c_str(), axes[1]->text().c_str(), axes[2]->text().c_str(), turn_offset(back, q));
        JAGE_CHECK(turn_offset(back, q) < 1e-15);
        if (c.roll != nullptr) JAGE_CHECK(axes[2]->text() == c.roll);
    }
}

JAGE_TEST(commands, third_person_installs_the_controller_and_shared_modifiers_in_one_edit) {
    const jage::test::TempDir project = temp_project("third-person");
    ed::Session session;
    session.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(session.open_project(project.path(), error) && session.open_scene("main", error) != nullptr);
    JAGE_CHECK(session.run("entity.create", obj({{"name", j::Value("Walker")}})).ok);
    const auto id = session.primary();
    const auto before = session.edit_count();
    const bool added = session.run("character.add").ok;
    JAGE_CHECK(added && session.edit_count() == before + 1);
    if (!added) return;
    const auto* entity = session.active()->doc->find(id);
    for (const char* type : {"Transform", "CharacterMotor", "CharacterCommand", "ThirdPerson", "ThirdPersonInput",
                             "CapsuleMotion", "StrideWarp", "OrientationWarp", "FootLock", "FootPlacement"})
        JAGE_CHECK(entity && entity->components.contains(type));
    JAGE_CHECK(session.run("character.add").ok && session.edit_count() == before + 1);
    JAGE_CHECK(session.run("edit.undo").ok);
    const auto* restored = session.active()->doc->find(id);
    JAGE_CHECK(restored && !restored->components.contains("ThirdPerson"));
}

JAGE_TEST(commands, a_character_volume_is_added_and_changed_field_by_field) {
    const jage::test::TempDir project = temp_project("character-volume");
    ed::Session session;
    session.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(session.open_project(project.path(), error) && session.open_scene("main", error) != nullptr);
    JAGE_CHECK(session.run("entity.create", obj({{"name", j::Value("Ladder")}})).ok);
    const auto id = session.primary();
    const auto before = session.edit_count();
    JAGE_CHECK(session.run("character.volume", obj({{"mode", j::Value("Climb")}, {"size", j::Value(j::Array{j::Value(1.0), j::Value(4.0), j::Value(1.0)})}})).ok);
    JAGE_CHECK(session.edit_count() == before + 1);
    JAGE_CHECK(session.run("character.volume", obj({{"exit_sides", j::Value(true)}, {"priority", j::Value(2)}})).ok && session.edit_count() == before + 2);
    const auto field = [&](const char* name) {
        const auto* entity = session.active()->doc->find(id);
        const auto found = entity->components.find("CharacterVolume");
        return found == entity->components.end() ? nullptr : found->second.find(name);
    };
    JAGE_CHECK(field("mode") && field("mode")->as_string() == "Climb" && field("size") && field("size")->as_array()[1].as_double() == 4.0);
    JAGE_CHECK(field("exit_sides") && field("exit_sides")->as_bool() && field("priority") && field("priority")->as_double() == 2.0);
    JAGE_CHECK(!session.run("character.volume", obj({{"mode", j::Value("Fly")}})).ok && field("mode")->as_string() == "Climb");
    JAGE_CHECK(session.run("edit.undo").ok && session.run("edit.undo").ok && field("mode") == nullptr);
}

JAGE_TEST(commands, camera_rig_command_adds_a_complete_edit_and_undo_restores_the_entity) {
    const jage::test::TempDir project = temp_project("camera-rig");
    ed::Session session;
    session.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(session.open_project(project.path(), error) && session.open_scene("main", error) != nullptr);
    const auto created = session.run("entity.create", obj({{"name", j::Value("Party Camera")}}));
    JAGE_CHECK(created.ok);
    const auto id = session.primary();
    const auto before = session.edit_count();
    const auto added = session.run("camera.rig", obj({
        {"CameraRig", obj({{"distance", j::Value(6.0)}, {"composer", j::Value("Shoulder")}})},
        {"CameraDeoccluder", obj({{"radius", j::Value(0.3)}})},
        {"CameraBlend", obj({{"duration", j::Value(0.2)}})}}));
    if (!added.ok) std::printf("    camera.rig: %s\n", added.error.c_str());
    JAGE_CHECK(added.ok && session.edit_count() == before + 1);
    const auto* entity = session.active()->doc->find(id);
    JAGE_CHECK(entity && entity->components.contains("Transform") && entity->components.contains("VirtualCamera") &&
               entity->components.contains("CameraRig") && entity->components.contains("CameraDeoccluder") &&
               entity->components.contains("CameraBlend"));
    const auto repeated = session.run("camera.rig");
    JAGE_CHECK(repeated.ok && session.edit_count() == before + 1);
    entity = session.active()->doc->find(id);
    JAGE_CHECK(entity && entity->components.at("CameraRig").find("distance") &&
               entity->components.at("CameraRig").find("distance")->as_double() == 6.0);
    JAGE_CHECK(session.run("edit.undo").ok);
    entity = session.active()->doc->find(id);
    JAGE_CHECK(entity && !entity->components.contains("CameraRig") && !entity->components.contains("CameraDeoccluder"));
}

// Bug: confirming a field's shown text unchanged committed a turn at a pitch of 90 degrees and moved an ECEF position by up to 0.055 mm
JAGE_TEST(panels, inspector_confirming_the_shown_text_commits_nothing) {
    const sc::Type* t = sc::find_type("WorldPosition");
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    const jage::core::Vec3d e = jage::core::geo::to_ecef({54.12345678912345, 10.98765432198765, 12.345678});
    const std::array<double, 4> q = turn_of(30, 90, 40);
    j::Array ecef;
    for (const double v : {e.x, e.y, e.z}) ecef.emplace_back(v);
    j::Array rot;
    for (const double v : q) rot.emplace_back(v);
    const j::Value value = obj({{"ecef", j::Value(std::move(ecef))}, {"rotation", j::Value(std::move(rot))}});
    std::vector<std::pair<std::string, j::Value>> commits;
    jage::ui::Document doc;
    ed::build_component_widgets(doc.root(), *t, "WorldPosition", value, nullptr, [&](const ed::FieldRef& f, const j::Value& v, bool) { commits.emplace_back(f.path, v); });
    std::vector<jage::ui::Element*> fields;
    doc.root().visit([&](jage::ui::Element& el) { if (el.has_class("jage-axis__value")) fields.push_back(&el); });
    JAGE_CHECK(fields.size() == 3 + 3 + 3);
    for (jage::ui::Element* field : fields) field->on_change(*field);
    double moved = 0, turned = 0;
    for (const auto& [path, v] : commits) {
        const j::Array& a = v.as_array();
        if (path == "ecef") moved = std::max(moved, std::hypot(a[0].as_double() - e.x, a[1].as_double() - e.y, a[2].as_double() - e.z));
        else turned = std::max(turned, turn_offset({a[0].as_double(), a[1].as_double(), a[2].as_double(), a[3].as_double()}, q));
    }
    std::printf("confirming %zu fields unchanged: %zu commits, ECEF moved by %.3g m, quaternion off by %.3g\n", fields.size(), commits.size(), moved, turned);
    JAGE_CHECK(commits.empty());
    fields[6]->set_text("12.5");
    fields[6]->on_change(*fields[6]);
    JAGE_CHECK(commits.size() == 1);
}

namespace {
// The EveryKind widgets in a laid-out document, each commit recorded as "path=value" with " merge" when it joins the step before.
struct TypedFields {
    jage::ui::Document doc;
    std::vector<std::string> commits;
    bool ok = false;
    TypedFields() {
        const sc::Type* t = sc::find_type("EveryKind");
        if (t == nullptr) return;
        std::vector<std::uint8_t> storage(t->size);
        t->copy != nullptr ? t->copy(storage.data(), t->defaults) : (void)std::memcpy(storage.data(), t->defaults, t->size);
        const j::Value value = sc::to_json(*t, storage.data());
        if (t->destroy != nullptr) t->destroy(storage.data());
        doc.set_size(600, 1200);
        ed::build_component_widgets(doc.root(), *t, "EveryKind", value, nullptr, [this](const ed::FieldRef& f, const j::Value& c, bool merge) { std::string v = j::write_line(c); v.pop_back(); commits.push_back(f.path + "=" + v + (merge ? " merge" : "")); });
        (void)doc.update();
        ok = true;
    }
    jage::ui::Element* field(std::string_view row, std::size_t nth = 0) {
        jage::ui::Element* r = doc.root().find("field-EveryKind-" + std::string(row));
        jage::ui::Element* out = nullptr;
        std::size_t seen = 0;
        if (r != nullptr) r->visit([&](jage::ui::Element& e) { if (out == nullptr && e.type() == "TextField" && seen++ == nth) out = &e; });
        return out;
    }
    // focus, select all with Cmd+A and type each character as its own key press
    void type_into(jage::ui::Element& f, std::string_view text) {
        doc.focus(&f);
        (void)doc.key_down(jage::ui::KeyEvent{jage::ui::Key::A, false, true});
        for (const char c : text) doc.text_input(std::string(1, c));
    }
    bool key(jage::ui::Key k, bool shift = false, bool command = false) { return doc.key_down(jage::ui::KeyEvent{k, shift, command}); }
};
}  // namespace

// Bug: every keystroke committed, so typing 0.25 was four property.set steps; a typed value commits at Enter, Tab or leaving the field
JAGE_TEST(panels, inspector_a_typed_value_commits_once_at_enter_tab_or_leaving_the_field) {
    TypedFields f;
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    jage::ui::Element* ratio = f.field("ratio");
    jage::ui::Element* count = f.field("count");
    jage::ui::Element* x = f.field("pos");
    JAGE_CHECK(ratio != nullptr && count != nullptr && x != nullptr && ratio->attribute("is-delayed") == "true");
    if (ratio == nullptr || count == nullptr || x == nullptr) return;
    f.type_into(*ratio, "0.25");
    std::printf("    typing 0.25: %zu commits before Enter\n", f.commits.size());
    JAGE_CHECK(f.commits.empty() && ratio->text() == "0.25");
    JAGE_CHECK(f.key(jage::ui::Key::Enter) && f.commits == std::vector<std::string>{"ratio=0.25"});
    f.type_into(*count, "7");
    (void)f.key(jage::ui::Key::Tab);
    JAGE_CHECK(f.commits.size() == 2 && f.commits.back() == "count=7" && f.doc.focused() != count);
    f.type_into(*x, "3");
    f.doc.focus(nullptr);
    JAGE_CHECK(f.commits.size() == 3 && f.commits.back() == "pos=[3.0,0.0,0.0]");
    // leaving a field whose text is the one it had commits nothing
    f.type_into(*x, "3");
    f.doc.focus(nullptr);
    JAGE_CHECK(f.commits.size() == 3);
}

JAGE_TEST(panels, inspector_escape_gives_a_typed_field_its_text_back_and_commits_nothing) {
    TypedFields f;
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    jage::ui::Element* ratio = f.field("ratio");
    JAGE_CHECK(ratio != nullptr);
    if (ratio == nullptr) return;
    const std::string before = ratio->text();
    f.type_into(*ratio, "0.9");
    JAGE_CHECK(f.key(jage::ui::Key::Escape));
    std::printf("    after Escape: '%s' (was '%s'), %zu commits\n", ratio->text().c_str(), before.c_str(), f.commits.size());
    JAGE_CHECK(ratio->text() == before && f.doc.focused() == nullptr && f.commits.empty());
}

JAGE_TEST(panels, inspector_number_fields_take_arithmetic) {
    TypedFields f;
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    jage::ui::Element* ratio = f.field("ratio");
    jage::ui::Element* count = f.field("count");
    jage::ui::Element* x = f.field("pos");
    if (ratio == nullptr || count == nullptr || x == nullptr) { JAGE_CHECK(false); return; }
    f.type_into(*ratio, "1/4");
    (void)f.key(jage::ui::Key::Enter);
    f.type_into(*count, "2*3");
    (void)f.key(jage::ui::Key::Enter);
    f.type_into(*x, "(1+2)*-1.5");
    (void)f.key(jage::ui::Key::Enter);
    f.type_into(*x, "2*");
    (void)f.key(jage::ui::Key::Enter);
    for (const std::string& c : f.commits) std::printf("    %s\n", c.c_str());
    JAGE_CHECK((f.commits == std::vector<std::string>{"ratio=0.25", "count=6", "pos=[-4.5,0.0,0.0]"}));
}

// Bug: a slider's or a scrub's first change merged into the edit before it, so one undo took back the typed value with the drag
JAGE_TEST(panels, inspector_a_slider_or_scrub_drag_starts_its_own_undo_step) {
    TypedFields f;
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    jage::ui::Element* ratio = f.field("ratio");
    jage::ui::Element* row = f.doc.root().find("field-EveryKind-ratio");
    jage::ui::Element* slider = nullptr;
    if (row != nullptr) row->visit([&](jage::ui::Element& e) { if (e.type() == "Slider") slider = &e; });
    if (ratio == nullptr || slider == nullptr) { JAGE_CHECK(false); return; }
    // no editor theme here: the slider and the label get a size to press on
    slider->set_inline_property("width", "200px");
    slider->set_inline_property("height", "20px");
    row->child(0)->set_inline_property("width", "100px");
    row->child(0)->set_inline_property("height", "20px");
    (void)f.doc.update();
    f.type_into(*ratio, "0.3");
    (void)f.key(jage::ui::Key::Enter);
    const jage::ui::Rect r = slider->box().world;
    const float y = r.y + r.height / 2;
    using PE = jage::ui::PointerEvent;
    f.doc.pointer_down(PE{r.x + r.width * 0.2f, y, jage::ui::PointerButton::Left});
    f.doc.pointer_move(PE{r.x + r.width * 0.5f, y, jage::ui::PointerButton::Left});
    f.doc.pointer_move(PE{r.x + r.width * 0.8f, y, jage::ui::PointerButton::Left});
    f.doc.pointer_up(PE{r.x + r.width * 0.8f, y, jage::ui::PointerButton::Left});
    const jage::ui::Rect label = row->child(0)->box().world;
    const float ly = label.y + label.height / 2;
    f.doc.pointer_down(PE{label.x + 4, ly, jage::ui::PointerButton::Left});
    f.doc.pointer_move(PE{label.x + 6, ly, jage::ui::PointerButton::Left});
    f.doc.pointer_move(PE{label.x + 8, ly, jage::ui::PointerButton::Left});
    f.doc.pointer_up(PE{label.x + 8, ly, jage::ui::PointerButton::Left});
    std::vector<bool> merges;
    for (const std::string& c : f.commits) { std::printf("    %s\n", c.c_str()); merges.push_back(c.ends_with(" merge")); }
    // the typed value, the slider's press and two moves, the scrub's two moves: each drag's first change starts a step
    JAGE_CHECK(f.commits.size() == 6 && f.commits[0] == "ratio=0.3");
    JAGE_CHECK((merges == std::vector<bool>{false, false, true, true, false, true}));
}

// Bug: a label scrub cut off by a cancelled press (the window lost focus) went on scrubbing as the pointer passed over the label
JAGE_TEST(panels, inspector_a_cancelled_scrub_stops_scrubbing) {
    TypedFields f;
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    jage::ui::Element* row = f.doc.root().find("field-EveryKind-ratio");
    jage::ui::Element* label = row != nullptr ? row->child(0) : nullptr;
    JAGE_CHECK(label != nullptr && label->on_pointer);
    if (label == nullptr || !label->on_pointer) return;
    label->on_pointer(*label, jage::ui::PointerEventRef{"down", 10, 5, 1});
    label->on_pointer(*label, jage::ui::PointerEventRef{"move", 12, 5, 1});
    label->on_pointer(*label, jage::ui::PointerEventRef{"cancel", 12, 5, 0});
    const std::size_t during = f.commits.size();
    label->on_pointer(*label, jage::ui::PointerEventRef{"move", 20, 5, 0});
    label->on_pointer(*label, jage::ui::PointerEventRef{"move", 30, 5, 0});
    std::printf("    commits: %zu while pressed, %zu after the cancel\n", during, f.commits.size() - during);
    JAGE_CHECK(during == 1 && f.commits.size() == during);
}

JAGE_TEST(panels, profiler_arms_play_by_default_and_accepts_a_manual_choice) {
    auto panel = ed::make_panel("profiler");
    ed::Session session;
    jage::ui::Document doc;
    panel->build(session, doc.root());
    auto* automatic = doc.root().find("profiler-auto");
    JAGE_CHECK(automatic && automatic->checked() && automatic->on_change);
    if (!automatic || !automatic->on_change) return;
    automatic->set_checked(false);
    automatic->on_change(*automatic);
    JAGE_CHECK(!session.record_play_starts);
    auto* canvas = doc.root().find("profiler-canvas");
    JAGE_CHECK(canvas && canvas->on_pointer && canvas->on_paint && doc.root().find("profiler-open"));
}

JAGE_TEST(panels, profiler_shows_actual_and_reserved_pose_time_against_the_animation_budget) {
    auto panel = ed::make_panel("profiler");
    ed::Session session;
    jage::ui::Document doc;
    panel->build(session, doc.root());
    const auto* label = doc.root().find("profiler-animation");
    JAGE_CHECK(label != nullptr);
    if (!label) return;
    jage::core::reset();
    jage::core::counter("anim-pose-ns", "animation", 1860000);
    jage::core::counter("anim-budget-us", "animation", 1500);
    jage::core::counter("anim-reserved-us", "animation", 1470);
    jage::core::counter("anim-interpolated", "animation", 203);
    panel->tick(session, doc.root(), 0.016f);
    const auto& text = label->text();
    JAGE_CHECK(text.find("1860 us / 1500 us (over)") != std::string::npos);
    JAGE_CHECK(text.find("reserved 1470 us") != std::string::npos && text.find("interpolated 203") != std::string::npos);
    jage::core::reset();
}

// The profiler panel displays live glyph page bytes per face against the active face and process budgets.
JAGE_TEST(panels, profiler_panel_shows_glyph_page_bytes_per_face_against_budgets) {
    const std::string font_file = p::join(jage::ui::engine_font_directory(), jage::ui::kChromeLatinFont);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(font_file, bytes));
    std::unique_ptr<ed::Panel> panel = ed::make_panel("profiler");
    ed::Session s;
    jage::ui::Document doc;
    panel->build(s, doc.root());
    jage::ui::Element* label = doc.root().find("profiler-glyphs");
    JAGE_CHECK(label != nullptr);
    if (label == nullptr) return;
    std::string face_tag;
    {
        jage::ui::FontSet fonts;
        fonts.set_clock(jage::ui::GlyphClock::Fixed);
        std::string err;
        const std::string_view scripts[] = {"Latn"};
        JAGE_CHECK(jage::ui::load_font_face(fonts, "Roboto", bytes, scripts, 32, err));
        jage::ui::TextStyle st;
        st.font_family = "Roboto";
        st.font_size = 20;
        (void)jage::ui::layout_text("Hello", st, fonts);
        fonts.settle();
        const std::string_view cname = fonts.face(0).counter_name();
        JAGE_CHECK(cname.size() > 20 && cname.starts_with("ui.glyph_face.") && cname.ends_with(".bytes"));
        face_tag = std::string(cname.substr(14, cname.size() - 20));
        jage::core::reset();
        fonts.record_profiler_counters();
        panel->tick(s, doc.root(), 0.016f);
        const std::string text = label->text();
        std::printf("    profiler-glyphs: %s\n", text.c_str());
        const jage::ui::GlyphPageBudget b = jage::ui::glyph_page_budget();
        JAGE_CHECK(text.find(std::to_string(b.process) + " B") != std::string::npos);
        JAGE_CHECK(text.find("face budget " + std::to_string(b.face) + " B") != std::string::npos);
        JAGE_CHECK(text.find(face_tag + " 1048576/" + std::to_string(b.face) + " B") != std::string::npos);
    }
    panel->tick(s, doc.root(), 0.016f);
    const std::string after = label->text();
    std::printf("    profiler-glyphs after destroy: %s\n", after.c_str());
    JAGE_CHECK(after.find(face_tag) == std::string::npos);
}

// Session::run dispatches cli.* commands.
JAGE_TEST(panels, session_run_dispatches_cli_commands) {
    const jage::test::TempDir temp("editor-cli-dispatch");
    const std::string proj = p::join(temp.path(), "My Project");
    std::string err;
    JAGE_CHECK(jage::scene::Project::create(proj, "My Project", err));
    ed::Session s;
    JAGE_CHECK(s.open_project(proj, err));
    const ed::CommandResult bad = s.run("cli.no_such_command");
    JAGE_CHECK(!bad.ok && bad.error.find("unknown command") != std::string::npos);
    const std::string direct = p::join(proj, "direct.txt");
    const ed::CommandResult ok = s.run("cli.profile", jage::core::json::Value(jage::core::json::Object{{"args", jage::core::json::Value("--out \"" + direct + "\"")}}));
    std::printf("    cli.profile direct: ok=%d err=%s exists=%d\n", ok.ok ? 1 : 0, ok.error.c_str(), p::exists(direct) ? 1 : 0);
    JAGE_CHECK(ok.ok && p::exists(direct));
}

JAGE_TEST(panels, profiler_save_button_writes_the_capture_and_says_where_or_that_it_cannot) {
    const jage::test::TempDir temp("editor-profiler-save");
    const std::string proj = p::join(temp.path(), "My Project");
    std::string err;
    JAGE_CHECK(jage::scene::Project::create(proj, "My Project", err));
    ed::Session s;
    JAGE_CHECK(s.open_project(proj, err));
    std::unique_ptr<ed::Panel> panel = ed::make_panel("profiler");
    jage::ui::Document doc;
    panel->build(s, doc.root());
    jage::ui::Element* save = doc.root().find("profiler-save");
    JAGE_CHECK(save != nullptr && save->on_click != nullptr);
    if (save == nullptr || !save->on_click) return;
    save->on_click(*save);
    const std::string capture = p::join(p::join(p::resolved_path(proj), "cache"), "capture.json");  // the message names the resolved path
    std::string text;
    JAGE_CHECK(p::read_text(capture, text) && text.starts_with("frame "));
    std::printf("    saved: %s\n", s.console().back().message.c_str());
    JAGE_CHECK(s.console().back().severity == jage::core::Severity::Info && s.console().back().message == "Saved " + capture);
    // a folder stands where the file goes
    JAGE_CHECK(p::remove_file(capture) && p::create_directories(capture));
    save->on_click(*save);
    std::printf("    refused: %s\n", s.console().back().message.c_str());
    JAGE_CHECK(s.console().back().severity == jage::core::Severity::Error && s.console().back().message == "Cannot save " + capture);
    // before a person the click writes nothing itself: the file comes beside the frames, and a later frame says so
    JAGE_CHECK(p::remove_empty_directory(capture));
    s.frame_loop = s.open_world_in_background = true;
    const std::size_t lines = s.console().size();
    save->on_click(*save);
    JAGE_CHECK(s.console().size() == lines);
    for (const jage::test::HangDeadline wait(60); s.console().size() == lines && wait.open();) { s.tick(0.016f); p::sleep_ns(2'000'000); }
    s.frame_loop = s.open_world_in_background = false;
    JAGE_CHECK(s.console().back().message == "Saved " + capture && p::read_text(capture, text) && text.starts_with("frame "));
}

namespace {
std::atomic<bool> g_retry_import_fails{true};
}

// The console's retry on an assets warning lists new sources and imports a failed one again although its source is the same.
JAGE_TEST(panels, console_retry_button_imports_a_failed_source_again) {
    jage::assets::Importer importer;
    importer.name = "retry-test";
    importer.extensions = {".jage_retry"};
    importer.fn = [](const jage::assets::ImportInput& in, jage::assets::ImportOutput& out) {
        if (g_retry_import_fails) { out.error = "the tool is not there"; return; }
        (void)p::write_text(p::join(in.intermediate_dir, "part.bin"), "part");
        out.files = {"part.bin"};
    };
    jage::assets::register_importer(std::move(importer));
    const jage::test::TempDir temp("editor-console-retry");
    const std::string proj = p::join(temp.path(), "My Project");
    std::string err;
    JAGE_CHECK(jage::scene::Project::create(proj, "My Project", err));
    JAGE_CHECK(p::create_directories(p::join(proj, "assets")) && p::write_text(p::join(proj, "assets/item.jage_retry"), "item\n"));
    ed::Session s;
    JAGE_CHECK(s.open_project(proj, err) && s.run("asset.scan").ok);
    s.poll_assets();
    const auto failure = [&]() -> const ed::ConsoleEntry* {
        const ed::ConsoleEntry* last = nullptr;
        for (const ed::ConsoleEntry& e : s.console()) if (e.subsystem == "assets" && e.message == "import failed: item.jage_retry: the tool is not there") last = &e;
        return last;
    };
    JAGE_CHECK(failure() != nullptr);
    if (failure() == nullptr) return;
    const std::uint64_t seq = failure()->sequence;
    std::unique_ptr<ed::Panel> console = ed::make_panel("console");
    jage::ui::Document doc;
    console->build(s, doc.root());
    doc.set_size(800, 400); doc.update();
    jage::ui::Element* row = doc.root().find("console-entry-" + std::to_string(seq));
    jage::ui::Element* retry = row != nullptr && row->child_count() >= 6 ? row->child(5) : nullptr;
    JAGE_CHECK(retry != nullptr && retry->on_click != nullptr);
    if (retry == nullptr || !retry->on_click) return;
    JAGE_CHECK(p::write_text(p::join(proj, "assets/hello.txt"), "hi\n"));
    g_retry_import_fails = false;
    retry->on_click(*retry);
    const auto item = s.assets()->find_path("item.jage_retry");
    std::printf("    after the retry: imported=%d error=%s\n", item != nullptr && item->imported ? 1 : 0, item != nullptr ? item->error.c_str() : "no record");
    JAGE_CHECK(item != nullptr && item->imported && item->error.empty());
    std::string manifest;
    JAGE_CHECK(p::read_text(p::join(proj, "assets.manifest.json"), manifest) && manifest.find("hello.txt") != std::string::npos);
    // in a window the click reads no source: the scan beside the frames asks for the failed import again, and the frames after it take it in
    g_retry_import_fails = true;
    JAGE_CHECK(p::write_text(p::join(proj, "assets/late.jage_retry"), "late\n") && s.run("asset.scan").ok);
    s.poll_assets();
    const auto late = [&] { return s.assets()->find_path("late.jage_retry"); };
    JAGE_CHECK(late() != nullptr && !late()->imported && !late()->error.empty());
    if (late() == nullptr) return;
    g_retry_import_fails = false;
    const std::uint64_t read = s.assets()->sources_read();
    const jage::jobs::ScopedStart pool(2);
    const bool world_beside = s.open_world_in_background;
    s.frame_loop = s.open_world_in_background = true;
    JAGE_CHECK(s.rescans_beside());
    retry->on_click(*retry);
    JAGE_CHECK(s.assets()->sources_read() == read && !late()->imported);
    // a scan in between makes the walk a stale one: the pass that takes the next walk still asks for the failed import
    { const auto hold = s.asset_lock(); s.assets()->scan(); }
    for (const jage::test::HangDeadline wait(60); !late()->imported && wait.open();) { s.tick(0.016f); p::sleep_ns(2'000'000); }
    s.frame_loop = false;
    s.open_world_in_background = world_beside;
    std::printf("    after the retry in a window: imported=%d error=%s\n", late()->imported ? 1 : 0, late()->error.c_str());
    JAGE_CHECK(late()->imported && late()->error.empty());
}

namespace {
// The candidates a picker's popup lists, each at its place: they are rows of a list, which exist after an update; `click` clicks one.
std::vector<std::string> picker_rows(jage::ui::Document& doc, jage::ui::Element& popup, std::size_t click = static_cast<std::size_t>(-1)) {
    doc.set_size(600, 4000);
    (void)doc.update();
    std::vector<std::string> listed;
    jage::ui::Element* list_box = nullptr;
    popup.visit([&](jage::ui::Element& el) { if (list_box == nullptr && el.has_class("jage-picker__list")) list_box = &el; });
    if (list_box == nullptr) return listed;
    jage::ui::Element& content = list_box->content_container();
    jage::ui::Element* rows = content.child_count() > 0 ? content.child(0) : nullptr;
    if (rows == nullptr || rows->type() != "ListView") return listed;
    listed.resize(rows->item_count());
    jage::ui::Element* chosen = nullptr;
    for (std::size_t i = 0; i < rows->child_count(); ++i) {
        jage::ui::Element* row = rows->child(i);
        std::string label = row->text();
        row->visit([&](jage::ui::Element& c) { if (c.has_class("jage-picker__label")) label = c.text(); });
        if (row->row_index() < listed.size()) listed[row->row_index()] = label;
        if (row->row_index() == click) chosen = row;
    }
    if (chosen != nullptr && chosen->on_click) chosen->on_click(*chosen);
    return listed;
}
}  // namespace

JAGE_TEST(panels, inspector_registry_covers_every_kind_and_panels_build_from_the_session) {
    const sc::Type* t = sc::find_type("EveryKind");
    JAGE_CHECK(t != nullptr);
    for (int k = 0; k <= static_cast<int>(sc::Kind::LocalizedAsset); ++k) if (k != static_cast<int>(sc::Kind::Struct)) JAGE_CHECK(ed::widget_for(static_cast<sc::Kind>(k)) != nullptr);
    jage::ui::Document doc;
    std::vector<std::uint8_t> storage(t->size);
    t->copy != nullptr ? t->copy(storage.data(), t->defaults) : (void)std::memcpy(storage.data(), t->defaults, t->size);
    const j::Value value = sc::to_json(*t, storage.data());
    if (t->destroy != nullptr) t->destroy(storage.data());
    std::vector<std::string> commits;
    ed::build_component_widgets(doc.root(), *t, "EveryKind", value, nullptr, [&](const ed::FieldRef& f, const j::Value& v, bool merge) { commits.push_back(f.path + "=" + j::write(v) + (merge ? " merge" : "")); });
    doc.set_size(600, 2000);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(count_class(doc.root(), "jage-field") >= 15);
    JAGE_CHECK(count_type(doc.root(), "Toggle") == 1 && count_type(doc.root(), "Slider") == 2 && count_type(doc.root(), "Dropdown") == 1);  // flag; count and ratio have ranges; mode is an enum
    JAGE_CHECK(count_class(doc.root(), "jage-axis") == 2 + 3 + 4 + 3 && count_class(doc.root(), "jage-color-field") == 1 && count_class(doc.root(), "jage-struct") == 1 && count_class(doc.root(), "jage-eyedropper") == 1);
    // a term key is a text field with a term picker; a localised asset also names the asset type of its terms
    jage::ui::Element* title = doc.root().find("field-EveryKind-title");
    JAGE_CHECK(title != nullptr && count_type(*title, "TextField") == 1 && count_class(*title, "jage-term-picker") == 1);
    title->child(1)->set_text("menu.start");
    title->child(1)->on_change(*title->child(1));
    JAGE_CHECK(!commits.empty() && commits.back().starts_with("title=\"menu.start\""));
    const std::vector<jage::ui::Element*> pickers = doc.query(".jage-term-picker");
    JAGE_CHECK(pickers.size() == 2 && pickers[1]->attribute("data-asset-type") == std::to_string(jage::core::fnv1a64("texture")));
    // the registry is data: a custom widget replaces the bool one
    ed::register_widget(sc::Kind::Bool, [](jage::ui::Element& parent, const ed::FieldRef&, const ed::FieldCommit&) { (void)ed::add_child(parent, "Label", "", "custom-bool", "custom"); });
    jage::ui::Document doc2;
    ed::build_component_widgets(doc2.root(), *t, "EveryKind", value, nullptr, [](const ed::FieldRef&, const j::Value&, bool) {});
    JAGE_CHECK(count_class(doc2.root(), "custom-bool") == 1);
    // edits commit through the callback: the enum dropdown and a text field
    std::vector<jage::ui::Element*> dropdowns = doc.query("Dropdown");
    JAGE_CHECK(!dropdowns.empty());
    dropdowns[0]->set_selected_index(2);
    dropdowns[0]->on_change(*dropdowns[0]);
    JAGE_CHECK(!commits.empty() && commits.back().starts_with("mode=\"Run\""));
    // the whole panel set builds against a session with a selected entity
    const jage::test::TempDir root_dir = temp_project("panels");
    const std::string& root = root_dir.path();
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    const ed::CommandResult c = s.run("entity.create", obj({{"name", j::Value("Hero")}}));
    JAGE_CHECK(c.ok && s.run("component.add", obj({{"id", *c.value.find("created")}, {"type", j::Value("EveryKind")}})).ok && s.run("component.add", obj({{"id", *c.value.find("created")}, {"type", j::Value("Transform")}})).ok);
    jage::core::emit(jage::core::Severity::Warning, "test", "a warning for the console");
    s.install_console_sink();
    s.log(jage::core::Severity::Error, "test", "an error for the console");
    for (const ed::PanelInfo& info : ed::panel_infos()) {
        std::unique_ptr<ed::Panel> panel = ed::make_panel(info.id);
        JAGE_CHECK(panel != nullptr && panel->id() == info.id);
        jage::ui::Document d;
        panel->build(s, d.root());
        d.set_size(800, 600);
        (void)d.update();
        JAGE_CHECK(d.root().child_count() > 0);
    }
    // the hierarchy shows the entity and selects on click; the inspector lists both components
    std::unique_ptr<ed::Panel> hierarchy = ed::make_panel("hierarchy");
    jage::ui::Document hd;
    hierarchy->build(s, hd.root());
    hd.set_size(400, 400);
    (void)hd.update();
    const std::vector<jage::ui::Element*> rows = hd.query(".jage-row");
    JAGE_CHECK(rows.size() == 2 && rows[0]->has_class("jage-scene-row--active") && rows[1]->child(2)->text() == "Hero" && rows[1]->child(2)->has_class("jage-row__name"));  // the scene's head; chevron, entity icon, name, eye
    (void)s.run("selection.clear");
    rows[1]->on_click(*rows[1]);
    JAGE_CHECK(s.selection().size() == 1);
    std::unique_ptr<ed::Panel> inspector = ed::make_panel("inspector");
    jage::ui::Document id;
    inspector->build(s, id.root());
    JAGE_CHECK(id.root().find("component-EveryKind") != nullptr && id.root().find("component-Transform") != nullptr && id.root().find("inspector-name")->text() == "Hero");
    // the pickers list the project's terms and assets, filter by typing and write the picked value into the field
    jage::text::LocalizationSource terms;
    terms.base_language = "en";
    (void)terms.add_language("en", "English");
    (void)terms.define("menu.start");
    (void)terms.define("menu.quit");
    (void)terms.define("icons.logo", jage::text::TermType::Image);
    terms.table("en")->entry("menu.start").value = "Start";
    JAGE_CHECK(p::create_directories(p::join(root, "localization")) && terms.save(p::join(root, "localization"), error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/ui")) && p::write_text(p::join(root, "assets/ui/logo.png"), "not a real png"));
    s.assets()->scan();
    const auto logo = s.assets()->find_path("ui/logo.png");
    JAGE_CHECK(logo != nullptr);
    const auto picker_of = [&](const char* field, std::vector<std::string>& listed, std::string_view typed) {
        jage::ui::Element* row = id.root().find(std::string("field-EveryKind-") + field);
        JAGE_CHECK(row != nullptr);
        jage::ui::Element* parent = row->parent();
        row->child(2)->on_click(*row->child(2));  // the picker button opens the list under the row
        std::size_t at = 0;
        while (parent->child(at) != row) ++at;
        jage::ui::Element* popup = parent->child(at + 1);
        JAGE_CHECK(popup != nullptr && popup->has_class("jage-picker"));
        if (!typed.empty()) {
            jage::ui::Element* flt = nullptr;
            popup->visit([&](jage::ui::Element& el) { if (flt == nullptr && el.has_class("jage-picker__filter")) flt = &el; });
            if (flt != nullptr) { flt->set_text(std::string(typed)); flt->on_text_changed(*flt); }
        }
        listed = picker_rows(id, *popup);
        return popup;
    };
    std::vector<std::string> listed;
    jage::ui::Element* list = picker_of("title", listed, "");
    JAGE_CHECK(listed.size() == 2 && listed[0] == "menu.quit" && listed[1] == "menu.start  Start");  // the text terms; the image term belongs to icon
    list = picker_of("title", listed, "");  // a second click closes the list
    id.set_size(600, 4000);
    (void)id.update();
    JAGE_CHECK(list->style().display == jage::ui::Display::None);
    list = picker_of("title", listed, "quit");
    JAGE_CHECK(listed.size() == 1 && listed[0] == "menu.quit");
    (void)picker_rows(id, *list, 0);
    JAGE_CHECK(id.root().find("field-EveryKind-title")->child(1)->text() == "menu.quit");
    list = picker_of("icon", listed, "");
    JAGE_CHECK(listed.size() == 1 && listed[0] == "icons.logo");
    (void)picker_rows(id, *list, 0);
    list = picker_of("sprite", listed, "");
    JAGE_CHECK(listed.size() == 1 && listed[0] == "logo");
    (void)picker_rows(id, *list, 0);
    const std::string shown = j::write(s.run("entity.show", obj({{"id", *c.value.find("created")}})).value);
    JAGE_CHECK(shown.find("\"title\": \"menu.quit\"") != std::string::npos && shown.find("\"icon\": \"icons.logo\"") != std::string::npos);
    JAGE_CHECK(shown.find("\"sprite\": \"" + logo->id.str() + "\"") != std::string::npos);
    // the console panel shows both entries and filters by severity
    std::unique_ptr<ed::Panel> console = ed::make_panel("console");
    jage::ui::Document cd;
    console->build(s, cd.root());
    cd.set_size(400, 400);
    (void)cd.update();
    JAGE_CHECK(cd.query(".jage-console--error").size() == 1);
    (void)p::remove_directory(root);
}

// The sprite picker lists a sheet's sprites as <path>#<name> and a Single texture by its path; picking writes the sub-asset's id.
JAGE_TEST(panels, a_sheets_second_sprite_is_picked_through_the_picker) {
    const jage::test::TempDir root_dir = temp_project("sprite-picker");
    const std::string& root = root_dir.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/sprites")));
    jage::assets::Image img;
    img.width = 32; img.height = 16; img.format = jage::assets::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.assign(32u * 16u * 4u, 255);
    JAGE_CHECK(p::write_file(p::join(root, "assets/sprites/sheet.png"), jage::assets::encode_png(img)) && p::write_file(p::join(root, "assets/sprites/icon.png"), jage::assets::encode_png(img)));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    s.assets()->scan();
    const auto sheet = s.assets()->find_path("sprites/sheet.png");
    const auto icon = s.assets()->find_path("sprites/icon.png");
    JAGE_CHECK(sheet != nullptr && icon != nullptr);
    if (sheet == nullptr || icon == nullptr) return;
    j::Value sheet_settings, icon_settings;
    j::ParseError pe;
    JAGE_CHECK(j::parse(R"({"sprite_mode": "multiple", "sprites": [{"name": "idle", "rect": [0, 0, 16, 16]}, {"name": "run", "rect": [16, 0, 16, 16]}]})", sheet_settings, pe) && j::parse(R"({"sprite_mode": "single"})", icon_settings, pe));
    JAGE_CHECK(s.assets()->set_entry_settings(sheet->id, sheet_settings) && s.assets()->set_entry_settings(icon->id, icon_settings));
    s.assets()->scan();
    const ed::CommandResult c = s.run("entity.create", obj({{"name", j::Value("Hero")}}));
    JAGE_CHECK(c.ok && s.run("component.add", obj({{"id", *c.value.find("created")}, {"type", j::Value("Transform")}})).ok && s.run("component.add", obj({{"id", *c.value.find("created")}, {"type", j::Value("SpriteRenderer")}})).ok);
    (void)s.run("selection.clear");
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{*c.value.find("created")})}})).ok && s.selection().size() == 1);
    std::unique_ptr<ed::Panel> inspector = ed::make_panel("inspector");
    jage::ui::Document id;
    inspector->build(s, id.root());
    jage::ui::Element* row = id.root().find("field-SpriteRenderer-sprite");
    JAGE_CHECK(row != nullptr);
    if (row == nullptr) return;
    jage::ui::Element* parent = row->parent();
    row->child(2)->on_click(*row->child(2));
    std::size_t at = 0;
    while (parent->child(at) != row) ++at;
    jage::ui::Element* popup = parent->child(at + 1);
    JAGE_CHECK(popup != nullptr && popup->has_class("jage-picker"));
    const std::vector<std::string> listed = picker_rows(id, *popup);
    for (const std::string& l : listed) std::printf("    %s\n", l.c_str());
    JAGE_CHECK(listed.size() == 4 && listed[0] == "sprites/icon.png" && listed[1] == "sprites/icon.png#icon" && listed[2] == "sprites/sheet.png#idle" && listed[3] == "sprites/sheet.png#run");
    if (listed.size() != 4) return;
    (void)picker_rows(id, *popup, 3);
    const std::string shown = j::write(s.run("entity.show", obj({{"id", *c.value.find("created")}})).value);
    const jage::assets::AssetId run = jage::assets::AssetId::sub(sheet->id, "sprite:run");
    JAGE_CHECK(shown.find("\"sprite\": \"" + run.str() + "\"") != std::string::npos);
}

// A picture that is no sprite yet stands in a sprite field's picker, and the pick makes it one.
JAGE_TEST(panels, a_sprite_fields_picker_lists_ordinary_pictures_and_the_pick_makes_one_a_sprite) {
    const jage::test::TempDir tmp = temp_project("sprite-picker-own");
    const std::string& root = tmp.path();
    jage::assets::Image img;
    img.width = 8; img.height = 8; img.pixels.assign(8u * 8u * 4u, 200u);
    JAGE_CHECK(p::create_directories(p::join(root, "assets/sprites")) && p::write_file(p::join(root, "assets/sprites/My Hero.png"), jage::assets::encode_png(img)));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr && s.run("asset.scan").ok);
    const auto picture = s.assets()->find_path("sprites/My Hero.png");
    JAGE_CHECK(picture != nullptr && s.run("entity.create", obj({{"name", j::Value("Hero")}})).ok);
    if (picture == nullptr) return;
    const std::string hero = s.primary().str();
    JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(hero)}, {"type", j::Value("SpriteRenderer")}})).ok);
    std::unique_ptr<ed::Panel> inspector = ed::make_panel("inspector");
    jage::ui::Document id;
    inspector->build(s, id.root());
    jage::ui::Element* row = id.root().find("field-SpriteRenderer-sprite");
    JAGE_CHECK(row != nullptr);
    if (row == nullptr) return;
    jage::ui::Element* parent = row->parent();
    row->child(2)->on_click(*row->child(2));
    std::size_t at = 0;
    while (parent->child(at) != row) ++at;
    jage::ui::Element* popup = parent->child(at + 1);
    JAGE_CHECK(popup != nullptr && popup->has_class("jage-picker"));
    const std::vector<std::string> listed = picker_rows(id, *popup);
    for (const std::string& l : listed) std::printf("    %s\n", l.c_str());
    JAGE_CHECK(listed.size() == 1 && listed[0] == "sprites/My Hero.png");
    if (listed.size() != 1) return;
    (void)picker_rows(id, *popup, 0);
    jage::assets::SpriteInfo info;
    JAGE_CHECK(j::write(s.run("entity.show", obj({{"id", j::Value(hero)}})).value).find("\"sprite\": \"" + picture->id.str() + "\"") != std::string::npos);
    JAGE_CHECK(jage::assets::read_sprite(*s.assets(), picture->id, info) && info.def.name == "My Hero");
}

JAGE_TEST(panels, a_sounds_import_warning_stands_in_the_project_windows_detail) {
    const jage::test::TempDir tmp = temp_project("sound-warning");
    const std::string& root = tmp.path();
    // four silent layer III frames of 417 bytes, no LAME header
    std::vector<std::uint8_t> mp3;
    for (int i = 0; i < 4; ++i) {
        mp3.insert(mp3.end(), {0xFF, 0xFB, 0x90, 0x64});
        mp3.resize(mp3.size() + 413, 0);
    }
    JAGE_CHECK(p::create_directories(p::join(root, "assets")) && p::write_file(p::join(root, "assets/hum.mp3"), mp3));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error));
    s.assets()->scan();
    const auto sound = s.assets()->find_path("hum.mp3");
    JAGE_CHECK(sound != nullptr && sound->imported && sound->kind == jage::assets::Kind::Audio);
    if (sound == nullptr) return;
    JAGE_CHECK(s.run("asset.show", obj({{"id", j::Value(sound->id.str())}})).ok);
    auto browser = ed::make_panel("assets");
    jage::ui::Document doc;
    browser->build(s, doc.root());
    const auto* warning = doc.root().find("assets-import-warning");
    JAGE_CHECK(warning != nullptr && warning->text().starts_with("mp3: no LAME header"));
}

JAGE_TEST(panels, sprite_slicer_previews_picks_and_rejects_stale_sheets) {
    const jage::test::TempDir tmp = temp_project("slice-panel");
    const std::string& root = tmp.path();
    jage::assets::Image img;
    img.width = 32; img.height = 16;
    img.pixels.resize(32 * 16 * 4);
    img.pixels[1 * 4 + 3] = 255;
    img.pixels[34 * 4 + 3] = 255;
    img.pixels[(14 * 32 + 29) * 4 + 3] = 127;
    const auto file = p::join(root, "assets/poses.png");
    JAGE_CHECK(p::create_directories(p::join(root, "assets")));
    JAGE_CHECK(p::write_file(file, jage::assets::encode_png(img)));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error));
    s.assets()->scan();
    const auto texture = s.assets()->find_path("poses.png");
    JAGE_CHECK(texture != nullptr);
    if (!texture) return;
    JAGE_CHECK(s.assets()->save_manifest());
    auto panel = ed::make_panel("slicer");
    JAGE_CHECK(panel != nullptr && ed::panel_info("slicer") != nullptr);
    if (!panel) return;
    jage::ui::Document doc;
    std::string theme;
    JAGE_CHECK(p::read_text(ed::editor_theme_path(), theme) && doc.add_stylesheet(theme, "editor"));
    const auto build = [&] {
        doc.root().clear_children();
        panel->build(s, doc.root());
        doc.set_size(800, 480);
        (void)doc.update();
    };
    const auto find = [&](std::string_view name) { return doc.root().find(name); };
    const auto click = [&](std::string_view name) {
        auto* button = find(name);
        JAGE_CHECK(button && button->on_click && button->enabled());
        if (button && button->on_click && button->enabled()) button->on_click(*button);
        build();
    };
    build();
    JAGE_CHECK(find("slice-image") == nullptr);
    JAGE_CHECK(s.run("asset.show", obj({{"id", j::Value(texture->id.str())}})).ok);
    auto browser = ed::make_panel("assets");
    jage::ui::Document browser_doc;
    browser->build(s, browser_doc.root());
    auto* open = browser_doc.root().find("slice-open");
    JAGE_CHECK(open && open->on_click);
    if (open && open->on_click) open->on_click(*open);
    JAGE_CHECK(s.window_request == "show:slicer");
    const auto manifest = p::join(root, "assets.manifest.json");
    std::string before, after;
    JAGE_CHECK(p::read_text(manifest, before));
    build();
    click("slice-preview");
    auto* image = find("slice-image");
    JAGE_CHECK(image && image->on_paint && image->on_pointer && find("slice-apply") && find("slice-info"));
    if (!image || !image->on_paint || !image->on_pointer || !find("slice-apply") || !find("slice-info")) return;
    JAGE_CHECK(image->attribute("src") == "sheet:poses.png");
    ed::EditorImageProvider images(s, true);
    jage::ui::TextureRef sheet, thumb;
    JAGE_CHECK(images.resolve(image->attribute("src"), sheet, nullptr) && sheet.width == 1024 && sheet.height == 512);
    JAGE_CHECK(images.resolve("thumb:1024:poses.png", thumb, nullptr) && thumb.width == 32 && thumb.key != sheet.key);
    const auto uploads = images.take_pending();
    const auto art = std::find_if(uploads.begin(), uploads.end(), [&](const auto& upload) { return upload.key == sheet.key; });
    JAGE_CHECK(art != uploads.end() && art->rgba.size() == 1024 * 512 * 4 && art->rgba[31 * 4 + 3] == 0 &&
               art->rgba[32 * 4 + 3] == 255 && art->rgba[63 * 4 + 3] == 255 && art->rgba[64 * 4 + 3] == 0);
    JAGE_CHECK(find("slice-apply")->enabled() && find("slice-info")->text().find("poses_0") != std::string::npos);
    const auto box = image->box().world;
    JAGE_CHECK(box.width > 0 && box.height > 0);
    jage::ui::DrawList lines;
    image->on_paint(*image, lines, box);
    JAGE_CHECK(!lines.vertices().empty());
    const float half = std::min(box.width * 0.5f, box.height);
    image->on_pointer(*image, {"down", box.x + box.width * 0.5f + half * 0.5f, box.y + box.height * 0.5f});
    build();
    JAGE_CHECK(find("slice-info")->text().find("poses_1") != std::string::npos);
    auto* mode = find("slice-mode");
    mode->set_selected_index(1);
    mode->on_change(*mode);
    build();
    JAGE_CHECK(!find("slice-apply")->enabled());
    const auto threshold = [&](std::string_view text) {
        auto* field = find("slice-threshold");
        field->set_text(text);
        field->on_text_changed(*field);
    };
    threshold("256");
    click("slice-preview");
    JAGE_CHECK(!find("slice-apply")->enabled());
    threshold("128");
    click("slice-preview");
    JAGE_CHECK(find("slice-apply")->enabled());
    threshold("bad");
    JAGE_CHECK(!find("slice-apply")->enabled());
    threshold("128");
    click("slice-preview");
    JAGE_CHECK(p::read_text(manifest, after) && before == after);
    click("slice-apply");
    JAGE_CHECK(!find("slice-apply")->enabled());
    jage::assets::SpriteInfo info;
    JAGE_CHECK(jage::assets::read_sprite(*s.assets(), jage::assets::AssetId::sub(texture->id, "sprite:poses_0"), info));
    JAGE_CHECK(info.def.rect == (jage::assets::SpriteRect{1, 14, 2, 2}));
    JAGE_CHECK(p::read_text(manifest, before) && after != before);
    threshold("1");
    click("slice-preview");
    img.pixels[3] = 255;
    JAGE_CHECK(p::write_file(file, jage::assets::encode_png(img)));
    click("slice-apply");
    JAGE_CHECK(!find("slice-apply")->enabled() && p::read_text(manifest, after) && before == after);
    s.asset_selection.clear();
    build();
    JAGE_CHECK(find("slice-image") == nullptr);
}

JAGE_TEST(panels, sprite_slice_previews_regions_and_only_applies_a_valid_table) {
    const jage::test::TempDir tmp = temp_project("slice-alpha");
    const std::string& root = tmp.path();
    jage::assets::Image img;
    img.width = 6; img.height = 4;
    img.pixels.resize(6 * 4 * 4);
    img.pixels[3] = 128;
    img.pixels[7 * 4 + 3] = 255;
    img.pixels[23 * 4 + 3] = 127;
    JAGE_CHECK(p::create_directories(p::join(root, "assets")));
    JAGE_CHECK(p::write_file(p::join(root, "assets/poses.png"), jage::assets::encode_png(img)));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error));
    s.assets()->scan();
    const auto texture = s.assets()->find_path("poses.png");
    JAGE_CHECK(texture != nullptr);
    if (!texture) return;
    const auto slice = [&](std::string_view args) {
        j::Value params;
        j::ParseError pe;
        JAGE_CHECK(j::parse(args, params, pe));
        params.set("path", j::Value("poses.png"));
        return s.run("sprite.slice", params);
    };
    const auto grid = slice(R"({"cell":[3,4]})");
    JAGE_CHECK(grid.ok && grid.value.find("count")->as_int() == 2);
    const auto manifest = p::join(root, "assets.manifest.json");
    std::string before, after;
    JAGE_CHECK(p::read_text(manifest, before));
    const auto preview = slice(R"({"mode":"alpha","threshold":128.0,"preview":true,"pivot":[0.5,0]})");
    JAGE_CHECK(preview.ok && preview.value.find("count")->as_int() == 1);
    if (!preview.ok) return;
    const auto split = slice(R"({"mode":"alpha","threshold":128,"preview":true,"diagonals":false})");
    JAGE_CHECK(split.ok && split.value.find("count")->as_int() == 2);
    JAGE_CHECK(!slice(R"({"mode":"alpha","cell":[1,1]})").ok);
    JAGE_CHECK(!slice(R"({"mode":"alpha","threshold":0})").ok);
    JAGE_CHECK(!slice(R"({"mode":"alpha","threshold":256})").ok);
    JAGE_CHECK(!slice(R"({"mode":"alpha","threshold":3.5})").ok);
    JAGE_CHECK(!slice(R"({"mode":"alpha","threshold":"3x"})").ok);
    JAGE_CHECK(!slice(R"({"mode":"alpha","preview":"yes"})").ok);
    JAGE_CHECK(!slice(R"({"mode":"alpha","diagonals":1})").ok);
    JAGE_CHECK(!slice(R"({"mode":"grid","cell":[1,1],"threshold":5})").ok);
    JAGE_CHECK(!slice(R"({"mode":"unknown"})").ok);
    JAGE_CHECK(p::read_text(manifest, after) && before == after);
    const auto apply = slice(R"({"mode":"alpha","threshold":128,"pivot":[0.5,0]})");
    JAGE_CHECK(apply.ok && p::read_text(manifest, after) && before != after);
    const auto current = s.assets()->manifest_snapshot();
    const auto* entry = current->find(texture->id);
    const auto* regions = preview.value.find("regions");
    JAGE_CHECK(entry && regions && entry->settings.find("sprites") &&
               j::write(*regions) == j::write(*entry->settings.find("sprites")));
    jage::assets::SpriteInfo info;
    JAGE_CHECK(jage::assets::read_sprite(*s.assets(), jage::assets::AssetId::sub(texture->id, "sprite:poses_0"), info));
    JAGE_CHECK(info.def.rect == (jage::assets::SpriteRect{0, 2, 2, 2}) && info.def.pivot.y == 0.0f);
}

// The sorting_layers commands edit settings.sprites, each one undo step that leaves the scene clean; a sorting layer field is a dropdown of them.
JAGE_TEST(panels, sorting_layers_commands_edit_the_table_each_as_one_undo_step) {
    const jage::test::TempDir root_dir = temp_project("sorting-layers");
    const std::string& root = root_dir.path();
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    const std::string log = p::join(root, "commands.jsonl");
    s.set_command_log(log);
    const auto names = [&] {
        std::string out;
        const ed::CommandResult r = s.run("sorting_layers.list");
        if (const j::Value* layers = r.ok ? r.value.find("layers") : nullptr)
            for (const j::Value& l : layers->as_array()) out += (out.empty() ? "" : ",") + l.find("name")->as_string() + ":" + std::to_string(l.find("id")->as_int());
        return out;
    };
    JAGE_CHECK(names() == "Default:0");
    const ed::CommandResult front = s.run("sorting_layers.add", obj({{"name", j::Value("Foreground")}}));
    JAGE_CHECK(front.ok && front.value.find("id") != nullptr && front.value.find("id")->as_int() == 1);
    JAGE_CHECK(s.run("sorting_layers.add", obj({{"name", j::Value("Background")}, {"index", j::Value(0)}})).ok);
    JAGE_CHECK(names() == "Background:2,Default:0,Foreground:1");
    // refused: a name twice, an empty name, Default renamed or removed, an unknown id, a rank past the end
    JAGE_CHECK(!s.run("sorting_layers.add", obj({{"name", j::Value("Foreground")}})).ok && !s.run("sorting_layers.add", obj({{"name", j::Value("")}})).ok);
    JAGE_CHECK(!s.run("sorting_layers.rename", obj({{"id", j::Value(0)}, {"name", j::Value("Base")}})).ok && !s.run("sorting_layers.remove", obj({{"id", j::Value(0)}})).ok);
    JAGE_CHECK(!s.run("sorting_layers.move", obj({{"id", j::Value(99)}, {"index", j::Value(0)}})).ok && !s.run("sorting_layers.move", obj({{"id", j::Value(1)}, {"index", j::Value(3)}})).ok);
    JAGE_CHECK(names() == "Background:2,Default:0,Foreground:1");
    const std::uint64_t revision = s.sprite_settings_revision();
    JAGE_CHECK(s.run("sorting_layers.rename", obj({{"id", j::Value(1)}, {"name", j::Value("Front")}})).ok);
    JAGE_CHECK(s.run("sorting_layers.move", obj({{"id", j::Value(2)}, {"index", j::Value(2)}})).ok);
    JAGE_CHECK(s.run("sorting_layers.remove", obj({{"id", j::Value(2)}})).ok);
    JAGE_CHECK(names() == "Default:0,Front:1" && s.sprite_settings_revision() == revision + 3);
    std::string text;
    JAGE_CHECK(p::read_text(p::join(root, "project.json"), text) && text.find("\"Front\"") != std::string::npos && text.find("\"Background\"") == std::string::npos);
    JAGE_CHECK(s.active() != nullptr && !s.active()->dirty);
    // a project settings edit is one step beside the scene's, which stays saved
    JAGE_CHECK(s.undo().ok && names() == "Default:0,Front:1,Background:2" && !s.active()->dirty);
    JAGE_CHECK(s.redo().ok && names() == "Default:0,Front:1" && !s.active()->dirty);
    s.set_command_log("");
    std::string logged;
    JAGE_CHECK(p::read_text(log, logged) && logged.find("sorting_layers.remove") != std::string::npos && logged.find("sorting_layers.add") != std::string::npos);
    // ids are never reused: a layer added after the highest id was removed takes a new one
    const ed::CommandResult fx = s.run("sorting_layers.add", obj({{"name", j::Value("FX")}}));
    if (names() != "Default:0,Front:1,FX:3") std::printf("    FX: %s %s, %s\n", fx.error.c_str(), j::write(fx.value).c_str(), names().c_str());
    JAGE_CHECK(fx.ok && fx.value.find("id") != nullptr && fx.value.find("id")->as_int() == 3);
    JAGE_CHECK(names() == "Default:0,Front:1,FX:3");
    JAGE_CHECK(p::read_text(p::join(root, "project.json"), text) && text.find("\"next_sorting_layer_id\": 4") != std::string::npos);
    // the inspector shows a MeshRenderer's sorting layer as a dropdown of the layers, valued by id
    const ed::CommandResult c = s.run("entity.create", obj({{"name", j::Value("Glass")}}));
    JAGE_CHECK(c.ok && s.run("component.add", obj({{"id", *c.value.find("created")}, {"type", j::Value("Transform")}})).ok && s.run("component.add", obj({{"id", *c.value.find("created")}, {"type", j::Value("MeshRenderer")}})).ok);
    (void)s.run("selection.clear");
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{*c.value.find("created")})}})).ok);
    std::unique_ptr<ed::Panel> inspector = ed::make_panel("inspector");
    jage::ui::Document doc;
    inspector->build(s, doc.root());
    jage::ui::Element* row = doc.root().find("field-MeshRenderer-sorting_layer");
    JAGE_CHECK(row != nullptr && row->child_count() >= 2);
    if (row == nullptr || row->child_count() < 2) return;
    jage::ui::Element* dd = row->child(1);
    std::printf("    sorting layer dropdown: %s\n", dd->attribute("choices").c_str());
    JAGE_CHECK(dd->attribute("choices") == "Default,Front,FX");
    dd->set_selected_index(1);
    dd->on_change(*dd);
    const std::string shown = j::write(s.run("entity.show", obj({{"id", *c.value.find("created")}})).value);
    JAGE_CHECK(shown.find("\"sorting_layer\": 1") != std::string::npos);
}

// Project Settings and the Inspector name a feature the project does not list, and their button is renderer_features.add
JAGE_TEST(panels, rendering_lists_every_setting_and_edits_only_one_tier) {
    const auto root = temp_project("rendering-tiers");
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(project.open(root.path(), error));
    project.settings().set("quality", obj({{"default", "evening"}, {"tiers", obj({{"evening", obj({{"base", "high"}, {"aa.method", "fxaa"}})}})}}));
    project.settings().set("renderer", obj({{"aa_method", "none"}, {"contact_shadow_length", 0.25}}));
    JAGE_CHECK(project.save(error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root.path(), error));
    const auto listed = s.run("rendering.list", obj({{"tier", "evening"}}));
    JAGE_CHECK(listed.ok);
    if (!listed.ok) return;
    JAGE_CHECK(listed.value.find("active")->as_string() == "evening");
    const auto& rows = listed.value.find("rows")->as_array();
    for (const auto& k : jage::renderer::render_feature_keys()) {
        if (k.sw != jage::renderer::SwitchKind::Settings && k.feature_setting.empty()) continue;
        const auto row = std::ranges::find_if(rows, [&](const j::Value& v) { return v.find("key")->as_string() == k.key; });
        JAGE_CHECK(row != rows.end());
        if (row == rows.end()) continue;
        JAGE_CHECK(!row->find("label")->as_string().empty() && !row->find("description")->as_string().empty());
        JAGE_CHECK(row->find("states")->as_string() == k.states && row->find("tiers")->as_object().size() == 5);
        if (k.key == "aa.method") {
            JAGE_CHECK(row->find("default")->as_string() == "none" && row->find("value")->as_string() == "fxaa");
            JAGE_CHECK(row->find("choices")->as_array().size() == 3 && row->find("tiers")->find("low")->as_string() == "none");
        }
        if (k.key == "shadows.contact_length") JAGE_CHECK(row->find("range")->as_string() == "0.02..2.0 metres");
        if (k.key == "impostors.frames") JAGE_CHECK(row->find("apply")->as_string() == "bake");
    }
    const auto settings = [&]() -> const j::Value& { return s.project()->settings(); };
    const auto original = j::write(settings());
    for (const auto& bad : {obj({{"key", "aa.method"}, {"value", "blur"}}), obj({{"key", "shadows.contact_length"}, {"value", 3}}),
                            obj({{"key", "gi.bounce"}, {"value", "pixel"}, {"tier", "missing"}}), obj({{"key", "bad.key"}, {"value", true}}),
                            obj({{"key", "gi.scene_clipmap"}, {"value", "off"}, {"tier", "low"}})})
        JAGE_CHECK(!s.run("rendering.set", bad).ok && j::write(settings()) == original);
    const auto change = obj({{"tier", "evening"}, {"key", "aa.method"}, {"value", "none"}});
    JAGE_CHECK(s.run("rendering.set", change).ok);
    const auto evening = [&]() { return settings().find("quality")->find("tiers")->find("evening"); };
    JAGE_CHECK(evening()->find("aa.method")->as_string() == "none" && evening()->find("aa_method") == nullptr);
    JAGE_CHECK(!s.run("rendering.set", change).value.find("changed")->as_bool());
    JAGE_CHECK(s.run("edit.undo").ok && j::write(settings()) == original);
    JAGE_CHECK(s.run("rendering.set", obj({{"tier", "evening"}, {"key", "aa.method"}, {"reset", true}})).ok);
    JAGE_CHECK(evening()->find("aa.method") == nullptr && evening()->find("base") != nullptr);
    JAGE_CHECK(s.run("rendering.set", obj({{"key", "quality.default"}, {"value", "auto"}})).ok && settings().find("quality")->find("default") == nullptr);
    jage::scene::Project disk;
    JAGE_CHECK(disk.open(root.path(), error) && j::write(disk.settings()) == j::write(settings()));
}

JAGE_TEST(panels, rendering_shows_the_source_of_each_value_on_the_row_and_in_the_list) {
    const auto root = temp_project("rendering-sources");
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(project.open(root.path(), error));
    project.settings().set("renderer", obj({{"gi_bounce", "vertex"}, {"final_gather", "off"}}));
    project.settings().set("quality", obj({{"default", "high"}, {"tiers", obj({{"high", obj({{"gi.bounce", "pixel"}})}})}}));
    JAGE_CHECK(project.save(error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root.path(), error));
    auto panel = ed::make_panel("settings");
    jage::ui::Document doc;
    const auto build = [&] { doc.root().clear_children(); panel->build(s, doc.root()); };
    build();
    auto* tab = doc.root().find("settings-rendering");
    if (tab == nullptr || !tab->on_click) { JAGE_CHECK(false); return; }
    tab->on_click(*tab);
    build();
    const auto listed = s.run("rendering.list", obj({{"tier", "high"}}));
    auto* edit = doc.root().find("rendering-layer");
    if (!listed.ok || edit == nullptr || !edit->on_change) { JAGE_CHECK(false); return; }
    const auto& tiers = listed.value.find("tiers")->as_array();
    for (std::size_t i = 0; i < tiers.size(); ++i) if (tiers[i].as_string() == "high") edit->set_selected_index(i + 1);
    edit->on_change(*edit);
    build();
    const auto shows = [&](const std::string& key, std::string_view source, std::string_view label) {
        const auto* line = doc.root().find("rendering-source-" + key);
        if (line == nullptr || !line->text().starts_with(label)) return false;
        for (const auto& row : listed.value.find("rows")->as_array()) if (row.find("key")->as_string() == key) {
            const auto* origin = row.find("source");
            const auto* caption = row.find("source_label");
            return origin != nullptr && origin->as_string() == source && caption != nullptr && caption->as_string() == label;
        }
        return false;
    };
    JAGE_CHECK(shows("gi.scene_clipmap", "engine", "Engine default"));
    JAGE_CHECK(shows("gi.final_gather", "project", "Set in this project"));
    JAGE_CHECK(shows("gi.bounce", "tier", "Set for High"));
}

JAGE_TEST(panels, rendering_enables_bounced_light_and_its_requirements_in_one_step) {
    const auto root = temp_project("rendering-light");
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(project.open(root.path(), error));
    project.settings().set("renderer", obj({{"scene_clipmap", "off"}, {"gi_bounce", "off"}, {"ambient_occlusion", "off"}, {"depth_normals_prepass", false}, {"msaa", 2}}));
    JAGE_CHECK(project.save(error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root.path(), error));
    const auto fields = [&] { return s.project()->settings().find("renderer"); };
    const std::string before = j::write(*fields());
    JAGE_CHECK(s.run("rendering.set", obj({{"key", "gi.final_gather"}, {"value", "medium"}, {"enable", true}})).ok);
    if (fields()->find("final_gather") == nullptr) return;
    JAGE_CHECK(fields()->find("scene_clipmap")->as_string() == "medium" && fields()->find("gi_bounce")->as_string() == "pixel");
    JAGE_CHECK(fields()->find("depth_normals_prepass")->as_bool() && fields()->find("msaa")->as_int() == 2);
    JAGE_CHECK(s.run("edit.undo").ok && j::write(*fields()) == before);
    auto panel = ed::make_panel("settings");
    jage::ui::Document doc;
    const auto build = [&] { doc.root().clear_children(); panel->build(s, doc.root()); };
    const auto click = [&](const char* name) {
        auto* e = doc.root().find(name);
        if (e == nullptr || !e->on_click) return false;
        e->on_click(*e);
        build();
        return true;
    };
    build();
    JAGE_CHECK(click("settings-rendering"));
    JAGE_CHECK(click("rendering-enable-ao.form") && fields()->find("features") != nullptr);
    JAGE_CHECK(s.run("edit.undo").ok && j::write(*fields()) == before);
    JAGE_CHECK(s.run("rendering.set", obj({{"key", "ao.thickness"}, {"value", 0.125}, {"enable", true}})).ok);
    const auto* thickness = fields()->find("ao_thickness");
    JAGE_CHECK(thickness && thickness->as_double() == 0.125 && fields()->find("ambient_occlusion")->as_string() == "half" && fields()->find("features"));
    JAGE_CHECK(s.run("edit.undo").ok && j::write(*fields()) == before);
    build();
    JAGE_CHECK(click("rendering-enable-gi.bounce") && fields()->find("scene_clipmap")->as_string() != "off");
    auto* choice = doc.root().find("rendering-field-gi.bounce");
    JAGE_CHECK(choice != nullptr && choice->on_change);
    if (choice == nullptr || !choice->on_change) return;
    choice->set_selected_index(2);
    choice->on_change(*choice);
    build();
    JAGE_CHECK(fields()->find("gi_bounce")->as_string() == "pixel");
    JAGE_CHECK(click("rendering-reset-gi.bounce") && fields()->find("gi_bounce") == nullptr);
    JAGE_CHECK(s.run("edit.undo").ok && fields()->find("gi_bounce")->as_string() == "pixel");
}

JAGE_TEST(panels, a_setting_without_its_renderer_feature_says_so_and_the_button_adds_it) {
    const jage::test::TempDir root_dir = temp_project("renderer-features");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root_dir.path(), error) && s.open_scene("main", error) != nullptr);
    const auto unlisted = [&] {
        std::string out;
        const ed::CommandResult r = s.run("renderer_features.list");
        if (const j::Value* list = r.ok ? r.value.find("unlisted") : nullptr) for (const j::Value& u : list->as_array()) out += u.find("setting")->as_string() + ":" + u.find("feature")->as_string();
        return out;
    };
    JAGE_CHECK(unlisted() == "ambient_occlusion:AmbientOcclusion");
    const ed::CommandResult decal = s.run("entity.create", obj({{"name", j::Value("Decal")}}));
    JAGE_CHECK(decal.ok && s.run("component.add", obj({{"id", *decal.value.find("created")}, {"type", j::Value("DecalProjector")}})).ok);
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{*decal.value.find("created")})}})).ok);
    // the panel's button for a feature, pressed; false where the panel shows none
    const auto press = [&](const char* panel_id, const char* row, const char* button) {
        std::unique_ptr<ed::Panel> panel = ed::make_panel(panel_id);
        jage::ui::Document doc;
        panel->build(s, doc.root());
        jage::ui::Element* line = doc.root().find(row);
        jage::ui::Element* add = doc.root().find(button);
        if (line == nullptr || add == nullptr || !add->on_click) return false;
        add->on_click(*add);
        return true;
    };
    JAGE_CHECK(press("settings", "unlisted-ambient_occlusion", "add-feature-AmbientOcclusion"));
    JAGE_CHECK(unlisted().empty() && !press("settings", "unlisted-ambient_occlusion", "add-feature-AmbientOcclusion"));
    JAGE_CHECK(press("inspector", "unlisted-Decal", "add-feature-Decal") && !press("inspector", "unlisted-Decal", "add-feature-Decal"));
    std::string text;
    JAGE_CHECK(p::read_text(p::join(root_dir.path(), "project.json"), text) && text.find("\"AmbientOcclusion\"") != std::string::npos && text.find("\"Decal\"") != std::string::npos);
    // refused: a listed feature under its former name, a feature that needs settings, an unknown type
    for (const char* type : {"ScreenSpaceAmbientOcclusion", "FullScreenPass", "Nothing"}) JAGE_CHECK(!s.run("renderer_features.add", obj({{"type", j::Value(type)}})).ok);
}

// The Inspector's line says which of the three stands in the way, and offers the button only where an entry in the project's list is the cure
JAGE_TEST(panels, an_override_that_does_nothing_names_the_setting_the_entry_or_the_list) {
    const jage::test::TempDir root_dir = temp_project("renderer-notice");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root_dir.path(), error) && s.open_scene("main", error) != nullptr);
    const auto notice = [&](const char* settings, bool& button) {
        j::ParseError pe;
        JAGE_CHECK(j::parse(settings, s.project()->settings(), pe));
        jage::ui::Document doc;
        ed::add_feature_notice(s, doc.root(), "AmbientOcclusion", "This override does nothing", "ao.form");
        const jage::ui::Element* row = doc.root().find("unlisted-AmbientOcclusion");
        button = doc.root().find("add-feature-AmbientOcclusion") != nullptr;
        return row != nullptr ? std::string(row->children().front()->text()) : std::string();
    };
    bool button = false;
    std::string text = notice(R"({ "renderer": { "ambient_occlusion": "off" } })", button);
    std::printf("    %s\n", text.c_str());
    JAGE_CHECK(!button && text.starts_with("This override does nothing: ambient_occlusion is off in the tier ") && text.find("project.json settings.renderer") != std::string::npos);
    text = notice(R"({ "renderer": { "ambient_occlusion": "full" } })", button);
    JAGE_CHECK(button && text == "This override does nothing: settings.renderer.features lists no AmbientOcclusion");
    text = notice(R"({ "renderer": { "ambient_occlusion": "full", "features": [ { "type": "AmbientOcclusion", "active": false } ] } })", button);
    JAGE_CHECK(!button && text.find("\"active\": false") != std::string::npos);
    const char* tiered = R"({ "renderer": { "ambient_occlusion": "full" }, "quality": { "tier": "high", "tiers": { "high": { "features": [] } } } })";
    text = notice(tiered, button);
    JAGE_CHECK(!button && text.find("settings.quality.tiers.high.features lists no AmbientOcclusion") != std::string::npos);
    // the command refuses an entry that would do nothing, and writes none
    const std::string before = j::write(s.project()->settings());
    const ed::CommandResult refused = s.run("renderer_features.add", obj({{"type", j::Value("AmbientOcclusion")}}));
    JAGE_CHECK(!refused.ok && refused.error.find("settings.quality.tiers.high.features") != std::string::npos && j::write(s.project()->settings()) == before);
    text = notice(R"({ "renderer": { "ambient_occlusion": "full" }, "quality": { "tier": "high", "tiers": { "high": { "features": [ { "type": "AmbientOcclusion" } ] } } } })", button);
    JAGE_CHECK(!button && text.empty() && s.run("renderer_features.add", obj({{"type", j::Value("AmbientOcclusion")}})).error == "settings.quality.tiers.high.features lists AmbientOcclusion already");
    text = notice(R"({ "renderer": { "ambient_occlusion": "full", "features": [ { "type": "AmbientOcclusion" } ] } })", button);
    JAGE_CHECK(!button && text.empty());
}

// ECEF fields show every digit and geodetic rows below; editing the latitude commits the ECEF array
JAGE_TEST(panels, ecef_fields_show_and_edit_geodetic_coordinates) {
    const sc::Type* t = sc::find_type("WorldPosition");
    JAGE_CHECK(t != nullptr && t->fields[0].kind == sc::Kind::Vec3d && t->fields[0].ecef && t->fields[1].kind == sc::Kind::Quatd);
    if (t == nullptr) return;
    const jage::core::Vec3d e = jage::core::geo::to_ecef({54.5, 10.5, 12.25});
    j::Array ecef;
    ecef.emplace_back(e.x);
    ecef.emplace_back(e.y);
    ecef.emplace_back(e.z);
    j::Array rot;
    for (const double v : {0.0, 0.0, 0.0, 1.0}) rot.emplace_back(v);
    const j::Value value = obj({{"ecef", j::Value(std::move(ecef))}, {"rotation", j::Value(std::move(rot))}});
    std::vector<std::pair<std::string, j::Value>> commits;
    jage::ui::Document doc;
    ed::build_component_widgets(doc.root(), *t, "WorldPosition", value, nullptr, [&](const ed::FieldRef& f, const j::Value& v, bool) { commits.emplace_back(f.path, v); });
    doc.set_size(600, 800);
    JAGE_CHECK(doc.update());
    jage::ui::Element* row = doc.root().find("field-WorldPosition-ecef-geodetic");
    JAGE_CHECK(row != nullptr && count_class(doc.root(), "jage-axis") == 3 + 3 + 3);  // x y z, lat lon h, the rotation as euler
    if (row == nullptr) return;
    std::vector<jage::ui::Element*> fields;
    row->visit([&](jage::ui::Element& el) { if (el.type() == "TextField") fields.push_back(&el); });
    JAGE_CHECK(fields.size() == 3 && fields[0]->text() == "54.500000000" && fields[1]->text() == "10.500000000" && fields[2]->text() == "12.2500");
    // the x field shows the shortest text that reads back as the same double
    std::vector<jage::ui::Element*> ecef_fields;
    doc.root().find("field-WorldPosition-ecef")->visit([&](jage::ui::Element& el) { if (el.type() == "TextField") ecef_fields.push_back(&el); });
    JAGE_CHECK(ecef_fields.size() == 3);
    if (!ecef_fields.empty()) { j::Value parsed; j::ParseError pe; JAGE_CHECK(j::parse(ecef_fields[0]->text(), parsed, pe) && parsed.as_double() == e.x); }
    fields[0]->set_text("54.6");
    fields[0]->on_change(*fields[0]);
    JAGE_CHECK(commits.size() == 1 && commits[0].first == "ecef");
    if (commits.size() == 1) {
        const j::Array& a = commits[0].second.as_array();
        const jage::core::geo::Geodetic back = jage::core::geo::to_geodetic({a[0].as_double(), a[1].as_double(), a[2].as_double()});
        JAGE_CHECK(std::fabs(back.lat - 54.6) < 1e-12 && std::fabs(back.lon - 10.5) < 1e-12 && std::fabs(back.height - 12.25) < 1e-6);
    }
}

JAGE_TEST(panels, flat_world_space_suppresses_geodetic_row) {
    const sc::Type* t = sc::find_type("WorldPosition");
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    j::Array ecef;
    for (const double v : {700000.5, 1.0, 200000.25}) ecef.emplace_back(v);
    j::Array rot;
    for (const double v : {0.0, 0.0, 0.0, 1.0}) rot.emplace_back(v);
    const j::Value value = obj({{"ecef", j::Value(std::move(ecef))}, {"rotation", j::Value(std::move(rot))}});
    jage::ui::Document doc;
    ed::build_component_widgets(doc.root(), *t, "WorldPosition", value, nullptr, [](const ed::FieldRef&, const j::Value&, bool) {}, {}, {}, jage::scene::WorldSpace::Flat);
    doc.set_size(600, 800);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(doc.root().find("field-WorldPosition-ecef") != nullptr);
    JAGE_CHECK(doc.root().find("field-WorldPosition-ecef-geodetic") == nullptr);
    JAGE_CHECK(count_class(doc.root(), "jage-axis") == 3 + 3);  // x y z and rotation euler, no lat lon h
}

// the splash in the editor: splash.* commands, the Project Settings inspector over the schema, the Game view preview
JAGE_TEST(panels, splash_commands_inspector_and_game_view) {
    const jage::test::TempDir root_dir = temp_project("splash");
    const std::string& root = root_dir.path();
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(!s.run("project.new", obj({})).ok);  // never into the current directory
    JAGE_CHECK(s.open_project(root, error));
    // splash.set edits by dotted path and saves project.json; ranges hold; a style switch moves the default colour
    JAGE_CHECK(s.run("splash.set", obj({{"field", j::Value("style")}, {"value", j::Value("DarkOnLight")}})).ok);
    JAGE_CHECK(s.run("splash.set", obj({{"field", j::Value("logos")}, {"value", j::Value(j::Array{j::Value()})}})).ok);
    JAGE_CHECK(s.run("splash.set", obj({{"field", j::Value("logos.0.duration")}, {"value", j::Value(3.5)}})).ok);
    JAGE_CHECK(!s.run("splash.set", obj({{"field", j::Value("logos.0.duration")}, {"value", j::Value(11.0)}})).ok);
    JAGE_CHECK(!s.run("splash.set", obj({{"field", j::Value("draw_mode")}, {"value", j::Value("Sideways")}})).ok);
    jage::scene::Project reopened;
    JAGE_CHECK(reopened.open(root, error));
    const j::Value* saved = reopened.settings().find("splash");
    JAGE_CHECK(saved != nullptr && saved->find("style")->as_string() == "DarkOnLight" && saved->find("logos")->as_array().size() == 1);
    JAGE_CHECK(std::fabs(saved->find("background_color")->as_array()[0].as_double() * 255.0 - 242.0) < 0.5);
    // app.set names the built game in project.json player; app.get fills in the defaults; a bad identifier changes nothing
    JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("company_name")}, {"value", j::Value("Silent Future")}})).ok && !s.run("app.set", obj({{"field", j::Value("bundle_identifier")}, {"value", j::Value("no identifier")}})).ok);
    // the boolean switches also take MCP's JSON text
    JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("speech")}, {"value", j::Value("true")}})).ok && s.run("app.set", obj({{"field", j::Value("keep_screen_on")}, {"value", j::Value("false")}})).ok);
    const ed::CommandResult refused = s.run("app.set", obj({{"field", j::Value("speech")}, {"value", j::Value("yes")}}));
    JAGE_CHECK(!refused.ok && refused.error == "speech takes true, false or null");
    const ed::CommandResult app = s.run("app.get");
    JAGE_CHECK(app.ok && app.value.find("speech")->as_bool() && !app.value.find("keep_screen_on")->as_bool());
    JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("speech")}, {"value", j::Value("null")}})).ok && s.run("app.set", obj({{"field", j::Value("keep_screen_on")}, {"value", j::Value("null")}})).ok);
    JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("share")}, {"value", j::Value("true")}})).ok && s.run("app.get").value.find("share")->as_bool());
    JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("share")}, {"value", j::Value("null")}})).ok);
    JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("haptics")}, {"value", j::Value("true")}})).ok && s.run("app.get").value.find("haptics")->as_bool());
    JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("haptics")}, {"value", j::Value("null")}})).ok);
    for (const char* field : {"android_bundle", "android_asset_packs", "windows_10"}) {
        JAGE_CHECK(s.run("app.set", obj({{"field", j::Value(field)}, {"value", j::Value("true")}})).ok && s.run("app.get").value.find(field)->as_bool());
        JAGE_CHECK(s.run("app.set", obj({{"field", j::Value(field)}, {"value", j::Value("null")}})).ok && s.run("app.get").value.find(field) == nullptr);
    }
    // an exporter's switch in build.run is the text true or false
    const ed::CommandResult maybe = s.run("build.run", obj({{"platform", j::Value("android")}, {"options", j::Value(j::Object{{"bundle", j::Value("maybe")}})}}));
    JAGE_CHECK(!maybe.ok && maybe.error == "bundle is a switch: true or false");
    JAGE_CHECK(app.ok && app.value.find("bundle_identifier")->as_string().starts_with("com.silent-future.") && app.value.find("category")->as_string() == "public.app-category.games");
    JAGE_CHECK(reopened.open(root, error) && reopened.settings().find("player")->find("company_name")->as_string() == "Silent Future" && reopened.settings().find("player")->find("bundle_identifier") == nullptr);
    const ed::CommandResult got = s.run("splash.get");
    JAGE_CHECK(got.ok && got.value.find("valid")->as_bool() && std::fabs(got.value.find("timeline")->find("total")->as_double() - 3.5) < 1e-9);
    // splash.preview: the frame as JSON and as a PNG
    const std::string png = p::join(root, "preview.png");
    const ed::CommandResult pv = s.run("splash.preview", obj({{"time", j::Value(1.0)}, {"size", j::Value("320x180")}, {"out", j::Value(png)}}));
    JAGE_CHECK(pv.ok && pv.value.find("frame")->find("engine")->find("visible")->as_bool() && p::exists(png));
    // the start's line at the start's height (9 px at 180, as the player and jage splash preview), in_play's at the loading screen's (10 px),
    // each image with the status line's 2 px of padding above and below
    const ed::CommandResult calm = s.run("splash.preview", obj({{"time", j::Value(5.0)}, {"scene_ready", j::Value(9.0)}, {"size", j::Value("320x180")}, {"status", j::Value("Loading game")}}));
    JAGE_CHECK(calm.ok && calm.value.find("frame")->find("loading")->find("start")->as_bool() && calm.value.find("frame")->find("loading")->find("text_height")->as_int() == 9 + 4);
    const ed::CommandResult play = s.run("splash.preview", obj({{"time", j::Value(1.0)}, {"in_play", j::Value(true)}, {"size", j::Value("320x180")}, {"status", j::Value("Loading game")}}));
    JAGE_CHECK(play.ok && !play.value.find("frame")->find("loading")->find("start")->as_bool() && play.value.find("frame")->find("loading")->find("text_height")->as_int() == 10 + 4);
    // the Project Settings panel carries the application version and splash inspector; an edit goes through app.set and splash.set
    JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("version")}, {"value", j::Value("1.0-beta")}})).ok);
    const ed::CommandResult bad_app = s.run("app.get");
    const j::Value* apple_err = bad_app.value.find("apple_version_error");
    JAGE_CHECK(bad_app.ok && apple_err != nullptr &&
               apple_err->as_string().starts_with("for Apple builds: ") &&
               apple_err->as_string().find("player.version") != std::string::npos &&
               apple_err->as_string().find("one to three non-negative integers") != std::string::npos);
    std::unique_ptr<ed::Panel> settings = ed::make_panel("settings");
    jage::ui::Document sd;
    settings->build(s, sd.root());
    sd.set_size(800, 2000);
    (void)sd.update();
    jage::ui::Element* ver_err = sd.root().find("settings-app-version-error");
    JAGE_CHECK(ver_err != nullptr && apple_err != nullptr && ver_err->text() == apple_err->as_string());
    JAGE_CHECK(s.run("app.set", obj({{"field", j::Value("version")}, {"value", j::Value("1.2.3")}})).ok);
    const ed::CommandResult good_app = s.run("app.get");
    JAGE_CHECK(good_app.ok && good_app.value.find("apple_version_error") == nullptr);
    jage::ui::Document sd_good;
    settings->build(s, sd_good.root());
    JAGE_CHECK(sd_good.root().find("settings-app-version") != nullptr && sd_good.root().find("settings-app-version")->text() == "1.2.3" && sd_good.root().find("settings-app-version-error") == nullptr);
    jage::ui::Element* box = sd.root().find("settings-splash");
    JAGE_CHECK(box != nullptr && count_class(*box, "jage-field") >= 12 && sd.root().find("field-SplashSettings-overlay_opacity") != nullptr);
    // the style dropdown (the earlier test replaced the bool widget, enums keep theirs)
    jage::ui::Element* style_row = sd.root().find("field-SplashSettings-style");
    jage::ui::Element* style = nullptr;
    if (style_row != nullptr) style_row->visit([&](jage::ui::Element& e) { if (e.type() == "Dropdown" && style == nullptr) style = &e; });
    JAGE_CHECK(style != nullptr);
    if (style != nullptr && style->on_change) {
        style->set_selected_index(0);  // LightOnDark
        style->on_change(*style);
        JAGE_CHECK(reopened.open(root, error) && reopened.settings().find("splash")->find("style")->as_string() == "LightOnDark");
    }
    // the Game tab's second source previews the splash; the preview image is one key whose pixels change with the time
    JAGE_CHECK(s.run("game.configure", j::Value(j::Object{{"source", j::Value("splash")}})).ok);
    std::unique_ptr<ed::Panel> game = ed::make_panel("game");
    jage::ui::Document gd;
    game->build(s, gd.root());
    jage::ui::Element* view = gd.root().find("game-view");
    JAGE_CHECK(view != nullptr && view->attribute("src") == "splash:0.000:480x270");
    ed::EditorImageProvider images(s);
    jage::ui::TextureRef a, b;
    JAGE_CHECK(images.resolve("splash:0.000:480x270", a, nullptr) && a.width == 480 && a.height == 270);
    std::vector<ed::EditorImageProvider::Pending> pend = images.take_pending();
    JAGE_CHECK(pend.size() == 1 && pend[0].replace && pend[0].rgba.size() == 480u * 270u * 4u);
    JAGE_CHECK(images.resolve("splash:0.000:480x270", b, nullptr) && images.take_pending().empty());  // unchanged: no new pixels
    JAGE_CHECK(images.resolve("splash:1.000:480x270", b, nullptr) && b.key == a.key);
    pend = images.take_pending();
    JAGE_CHECK(pend.size() == 1 && pend[0].rgba != std::vector<std::uint8_t>(480u * 270u * 4u, 0));
    gd.root().find("game-play")->on_click(*gd.root().find("game-play"));
    game->tick(s, gd.root(), 0.5f);
    JAGE_CHECK(game->dirty);
    (void)p::remove_directory(root);
}

JAGE_TEST(panels, a_second_graph_kind_uses_the_same_canvas_for_contexts_blocks_fields_and_flow) {
    namespace g = ed::graph;
    ed::Session session;
    auto& palette = session.graphs.palette;
    const auto shaders = palette.choices("shadergraph");
    JAGE_CHECK(std::any_of(shaders.begin(), shaders.end(), [](const auto& k) { return k.kind == "Multiply"; }));
    const auto choices = [](std::string_view context) {
        if (context == "step") return std::vector<g::Choice>{{"apply", "Apply", "Blocks"}};
        return std::vector<g::Choice>{{"step", "Step", "Contexts"}};
    };
    JAGE_CHECK(palette.add("sequence", choices) && !palette.add("sequence", choices));
    const auto blocks = palette.choices("sequence", "step");
    JAGE_CHECK(blocks.size() == 1 && blocks.front().kind == "apply");
    JAGE_CHECK(palette.choices("unknown").empty() && palette.choices("shadergraph").size() == shaders.size());
    g::Document model;
    auto& a = model.nodes.emplace_back();
    a.id = "start";
    a.title = "Start";
    a.x = 20;
    a.y = 25;
    a.ports = {{0, "Point", true}, {0, "x", true, false, 0}, {0, "Next", true, true}};
    auto& b = model.nodes.emplace_back();
    b.id = "step";
    b.title = "Step";
    b.x = 300;
    b.y = 140;
    b.ports = {{0, "Start", false, true}, {1, "Stop", false, true}, {0, "Position"},
               {0, "y", false, false, 1}, {0, "Out", true, true}};
    b.blocks.resize(2);
    b.blocks[0].id = "one";
    b.blocks[0].title = "First";
    b.blocks[1].id = "two";
    b.blocks[1].title = "Second";
    model.edges.push_back({{"start", 0, true}, {"step", 0, true}});
    model.edges.push_back({{"start", 0}, {"step", 0, false, 1}});
    model.annotations.push_back({"Steps", 10, 5, 510, 310, false});
    model.annotations.push_back({"Example", 560, 20, 130, 50, true});
    g::Canvas view;
    g::Actions actions;
    std::vector<g::Edge> edges;
    int reordered = 0;
    actions.fold = [&](const std::string& id, bool folded) {
        if (folded) model.folded.insert(id);
        else model.folded.erase(id);
    };
    actions.connect = [&](const g::Socket& from, const g::Socket& to) { edges.push_back({from, to}); };
    actions.reorder = [&](const std::string& context, const std::string& block, std::size_t index) {
        JAGE_CHECK(context == "step");
        JAGE_CHECK((reordered == 0 && block == "one" && index == 1) ||
                   (reordered == 1 && block == "two" && index == 0));
        ++reordered;
    };
    jage::ui::Document doc;
    std::string theme;
    JAGE_CHECK(p::read_text(ed::editor_theme_path(), theme) && doc.add_stylesheet(theme, "editor"));
    doc.set_size(900, 600);
    auto& canvas = ed::add_child(doc.root(), "VisualElement", "test-canvas", "jage-grow jage-graph-canvas");
    view.build(canvas, model, "seq-", actions);
    (void)doc.update();
    const auto point = [&](std::string_view event, const std::string& name) {
        auto* el = canvas.find("seq-" + name);
        JAGE_CHECK(el != nullptr);
        if (!el) return;
        const auto r = el->box().world;
        JAGE_CHECK(r.width > 0 && r.height > 0);
        canvas.on_pointer(canvas, {event, r.x + 5, r.y + r.height / 2, 1});
    };
    point("down", "flow-out-start-0");
    point("down", "port-step-0");
    JAGE_CHECK(edges.empty());
    point("down", "flow-out-start-0");
    point("down", "flow-in-step-0");
    point("down", "port-start-0-field-0");
    point("down", "port-step-0-field-1");
    JAGE_CHECK(edges.size() == 2 && edges[0].from.flow && edges[0].to.flow &&
               !edges[1].from.flow && edges[1].from.field == 0 && edges[1].to.field == 1);
    auto* whole = canvas.find("seq-port-step-0");
    auto* field = canvas.find("seq-port-step-0-field-1");
    auto* start = canvas.find("seq-flow-in-step-0");
    auto* stop = canvas.find("seq-flow-in-step-1");
    JAGE_CHECK(whole && field && whole->on_paint && field->on_paint && whole->box().world.y < field->box().world.y);
    auto* out = canvas.find("seq-flow-out-step-0");
    auto* head = canvas.find("seq-head-step");
    JAGE_CHECK(start && stop && start->on_paint && start->box().world.x == stop->box().world.x &&
               start->box().world.y < stop->box().world.y);
    JAGE_CHECK(start && head && out && start->box().world.x < head->box().world.x &&
               out->box().world.x > head->box().world.x && out->box().world.y < whole->box().world.y);
    point("down", "port-start-0");
    point("move", "port-step-0");
    point("up", "port-step-0");
    JAGE_CHECK(edges.size() == 3 && edges.back().to.field == -1 && !view.dragging());
    point("down", "flow-out-start-0");
    point("move", "flow-in-step-1");
    point("up", "flow-in-step-1");
    JAGE_CHECK(edges.size() == 4 && edges.back().to.port == 1 && edges.back().to.flow && !view.dragging());
    point("down", "port-start-0");
    point("move", "port-step-0-field-1");
    point("cancel", "port-step-0-field-1");
    point("down", "port-step-0-field-1");
    JAGE_CHECK(edges.size() == 4 && !view.dragging());
    point("down", "head-one");
    point("move", "head-two");
    point("up", "head-two");
    JAGE_CHECK(reordered == 1 && !view.dragging());
    point("down", "head-two");
    point("move", "head-one");
    point("up", "head-one");
    JAGE_CHECK(reordered == 2 && !view.dragging());
    const auto rebuild = [&] {
        canvas.clear_children();
        view.build(canvas, model, "seq-", actions);
        (void)doc.update();
    };
    const auto before = canvas.find("seq-node-step")->box().world;
    if (!out) return;
    const auto anchor = out->box().world;
    point("down", "fold-step");
    point("up", "fold-step");
    rebuild();
    const auto after = canvas.find("seq-node-step")->box().world;
    const auto folded = canvas.find("seq-flow-out-step-0")->box().world;
    const auto* source = canvas.find("seq-port-start-0");
    JAGE_CHECK(source && source->has_class("jage-graph-linked"));
    JAGE_CHECK(after.height < before.height && folded.x == anchor.x && folded.y == anchor.y);
    JAGE_CHECK(!canvas.find("seq-node-one") && !canvas.find("seq-port-step-0") && !view.dragging());
    point("down", "flow-out-start-0");
    point("up", "flow-in-step-1");
    JAGE_CHECK(edges.size() == 5 && edges.back().to.port == 1 && edges.back().to.flow);
    point("down", "fold-step");
    point("up", "fold-step");
    rebuild();
    JAGE_CHECK(canvas.find("seq-node-one") && canvas.find("seq-port-step-0-field-1") &&
               canvas.find("seq-node-step")->box().world.height == before.height);
    canvas.on_pointer(canvas, {"down", 710, 380, 1});
    canvas.on_pointer(canvas, {"move", 730, 390, 1});
    JAGE_CHECK(view.view.x == 20 && view.view.y == 10);
    canvas.on_pointer(canvas, {"cancel", 730, 390, 1});
    JAGE_CHECK(!view.dragging() && view.view.x == 0 && view.view.y == 0);
}

JAGE_TEST(panels, pan_a_canvas_with_three_hundred_connected_nodes) {
    namespace g = ed::graph;
    namespace ui = jage::ui;
    using Clock = std::chrono::steady_clock;
    const auto ms = [](auto start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); };
    g::Document model;
    for (int i = 0; i < 300; ++i) {
        auto& n = model.nodes.emplace_back();
        n.id = "n" + std::to_string(i);
        n.title = "Multiply";
        n.ports = {{0, "In"}, {1, "Out", true}};
        n.x = static_cast<float>(i % 20 * 300 + 50);
        n.y = static_cast<float>(i / 20 * 160 + 50);
        if (i % 20 != 0) model.edges.push_back({{model.nodes[model.nodes.size() - 2].id, 1}, {n.id, 0}});
    }
    g::Canvas view;
    ui::Document doc;
    std::string theme;
    JAGE_CHECK(p::read_text(ed::editor_theme_path(), theme) && doc.add_stylesheet(theme, "editor"));
    doc.set_size(1280, 720);
    auto& canvas = ed::add_child(doc.root(), "VisualElement", "test-canvas", "jage-grow jage-graph-canvas");
    const auto start = Clock::now();
    view.build(canvas, model, "bench-", {});
    const double build = ms(start);
    (void)doc.update();
    ui::DrawList out;
    canvas.on_pointer(canvas, {"down", 10, 10, 1});
    double paint = 0;
    const auto pan = Clock::now();
    for (int i = 1; i <= 30; ++i) {
        canvas.on_pointer(canvas, {"move", static_cast<float>(10 + i * 2), 10, 1});
        (void)doc.update();
        out.clear();
        const auto draw = Clock::now();
        canvas.on_paint(canvas, out, canvas.box().world);
        paint += ms(draw);
    }
    std::printf("300 nodes, 285 edges: build %.3f ms, paint %.3f ms, pan plus layout and wires %.3f ms/frame, %zu vertices\n",
                build, paint / 30, ms(pan) / 30, out.vertices().size());
    JAGE_CHECK(view.view.x == 60 && !out.vertices().empty());
    canvas.on_pointer(canvas, {"up", 70, 10, 1});
}

JAGE_TEST(panels, closing_the_project_releases_graph_edits_in_the_same_session) {
    const auto root = temp_project("graph-close");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    const auto open = [&] { return s.open_project(root.path(), error) && s.open_scene("main", error) != nullptr; };
    const auto args = obj({{"path", j::Value("shaders/Close.shadergraph.json")}});
    JAGE_CHECK(open() && s.run("shadergraph.new", args).ok);
    auto add = args;
    add.set("kind", j::Value("Multiply"));
    JAGE_CHECK(s.run("shadergraph.add_node", add).ok && !s.graphs.files.empty());
    s.close_project();
    JAGE_CHECK(s.graphs.files.empty());
    JAGE_CHECK(open());
    const auto state = s.run("shadergraph.get", args);
    JAGE_CHECK(state.ok && !state.value.find("can_undo")->as_bool() && !s.run("shadergraph.undo", args).ok);
}

JAGE_TEST(panels, shadergraph_panel_creates_a_material_without_replacing_another) {
    const jage::test::TempDir root = temp_project("graph-material-panel");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root.path(), error) && s.open_scene("main", error) != nullptr);
    const j::Value graph("shaders/Glow.shadergraph.json");
    JAGE_CHECK(s.run("shadergraph.new", obj({{"path", graph}})).ok);
    JAGE_CHECK(s.run("shadergraph.add_property", obj({{"path", graph}, {"type", j::Value("color")}, {"name", j::Value("Tint")}, {"reference", j::Value("_Tint")}})).ok);
    auto panel = ed::make_panel("shadergraph");
    jage::ui::Document doc;
    doc.set_size(900, 700);
    const auto build = [&] { doc.root().clear_children(); panel->build(s, doc.root()); (void)doc.update(); };
    const auto click = [&](const char* id) {
        auto* button = doc.root().find(id);
        if (button == nullptr || !button->enabled() || !button->on_click) return false;
        button->on_click(*button);
        build();
        return true;
    };
    build();
    const bool opened = click("shadergraph-new-material");
    JAGE_CHECK(opened);
    if (!opened) return;
    auto* entry = doc.root().find("shadergraph-material-path");
    JAGE_CHECK(entry != nullptr && entry->text() == "materials/Glow.material.json");
    JAGE_CHECK(click("shadergraph-material-cancel") && doc.root().find("shadergraph-material-path") == nullptr);
    const std::string path = "materials/Glass/Blue.material.json";
    const std::string full = p::join(root.path(), "assets/" + path);
    const auto submit = [&](const std::string& out) {
        auto* field = doc.root().find("shadergraph-material-path");
        if (field == nullptr || !field->on_change) return false;
        field->set_text(out);
        field->on_change(*field);
        return click("shadergraph-material-create");
    };
    JAGE_CHECK(click("shadergraph-new-material"));
    JAGE_CHECK(submit("../bad.material.json") && !p::exists(p::join(root.path(), "bad.material.json")));
    JAGE_CHECK(submit(path) && p::exists(full));
    JAGE_CHECK(s.inspected_material == path && s.asset_selection == path && s.asset_reveals > 0);
    JAGE_CHECK(s.window_request == "show_material");
    const auto got = s.run("material.get", obj({{"path", j::Value(path)}}));
    JAGE_CHECK(got.ok && got.value.find("properties") != nullptr && got.value.find("properties")->find("_Tint") != nullptr);
    JAGE_CHECK(s.run("edit.undo").ok && !p::exists(full));
    JAGE_CHECK(s.run("edit.redo").ok && p::exists(full));
    std::string original, after;
    JAGE_CHECK(p::read_text(full, original));
    JAGE_CHECK(click("shadergraph-new-material") && submit(path));
    JAGE_CHECK(doc.root().find("shadergraph-material-path") != nullptr && p::read_text(full, after) && original == after);
    JAGE_CHECK(!s.run("shadergraph.material", obj({{"path", graph}, {"out", j::Value(path)}, {"create_only", j::Value(true)}})).ok);
    JAGE_CHECK(submit("materials/Glow") && s.inspected_material == "materials/Glow.material.json");
    JAGE_CHECK(click("shadergraph-new-material"));
    entry = doc.root().find("shadergraph-material-path");
    JAGE_CHECK(entry != nullptr && entry->text() == "materials/Glow2.material.json");
    (void)p::remove_directory(root.path());
}

JAGE_TEST(panels, shadergraph_commands_canvas_undo_and_graph_materials) {
    const jage::test::TempDir root_dir = temp_project("shadergraph");
    const std::string& root = root_dir.path();
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    const j::Value path = j::Value("shaders/Tint.shadergraph.json");
    JAGE_CHECK(s.run("shadergraph.new", obj({{"path", path}, {"material", j::Value("lit")}})).ok);
    JAGE_CHECK(!s.run("shadergraph.new", obj({{"path", path}})).ok);                                   // exists
    JAGE_CHECK(!s.run("shadergraph.new", obj({{"path", j::Value("../outside.shadergraph.json")}})).ok);  // stays below the assets folder
    const auto fresh = s.run("shadergraph.get", obj({{"path", path}}));
    JAGE_CHECK(fresh.ok && !fresh.value.find("can_undo")->as_bool() && !fresh.value.find("can_redo")->as_bool());
    // nodes, a property, edges; type and setting errors are refused
    const ed::CommandResult prop = s.run("shadergraph.add_property", obj({{"path", path}, {"type", j::Value("color")}, {"name", j::Value("Tint")}, {"reference", j::Value("_Tint")}}));
    JAGE_CHECK(prop.ok && prop.value.find("property") != nullptr);
    const ed::CommandResult pn = s.run("shadergraph.add_node", obj({{"path", path}, {"kind", j::Value("Property")}, {"x", j::Value(-400.0)}, {"y", j::Value(0.0)}, {"settings", obj({{"property", *prop.value.find("property")}})}}));
    const ed::CommandResult mul = s.run("shadergraph.add_node", obj({{"path", path}, {"kind", j::Value("Multiply")}, {"x", j::Value(40.0)}, {"y", j::Value(40.0)}}));
    const ed::CommandResult tex = s.run("shadergraph.add_node", obj({{"path", path}, {"kind", j::Value("Texture2DAsset")}}));
    JAGE_CHECK(pn.ok && mul.ok && tex.ok && !s.run("shadergraph.add_node", obj({{"path", path}, {"kind", j::Value("NoSuchKind")}})).ok);
    const j::Value p_id = *pn.value.find("node"), m_id = *mul.value.find("node"), t_id = *tex.value.find("node");
    JAGE_CHECK(!s.run("shadergraph.connect", obj({{"path", path}, {"from", t_id}, {"from_port", j::Value(0)}, {"to", m_id}, {"to_port", j::Value(0)}})).ok);
    JAGE_CHECK(s.run("shadergraph.connect", obj({{"path", path}, {"from", p_id}, {"from_port", j::Value(0)}, {"to", m_id}, {"to_port", j::Value(0)}})).ok);
    JAGE_CHECK(s.run("shadergraph.set_input", obj({{"path", path}, {"node", m_id}, {"port", j::Value(1)}, {"value", j::Value(j::Array{j::Value(0.5), j::Value(0.5), j::Value(0.5), j::Value(1.0)})}})).ok);
    ed::CommandResult got = s.run("shadergraph.get", obj({{"path", path}}));
    std::string base;
    for (const j::Value& n : got.value.find("nodes")->as_array()) if (n.find("kind")->as_string() == "Block" && n.find("settings")->find("descriptor")->as_string() == "SurfaceDescription.BaseColor") base = n.find("id")->as_string();
    JAGE_CHECK(!base.empty() && s.run("shadergraph.connect", obj({{"path", path}, {"from", m_id}, {"from_port", j::Value(2)}, {"to", j::Value(base)}, {"to_port", j::Value(0)}})).ok);
    JAGE_CHECK(!s.run("shadergraph.set_setting", obj({{"path", path}, {"node", m_id}, {"key", j::Value("mode")}, {"value", j::Value("x")}})).ok);
    got = s.run("shadergraph.get", obj({{"path", path}}));
    JAGE_CHECK(got.ok && got.value.find("edges")->as_array().size() == 2 && got.value.find("generation")->find("ok")->as_bool() && got.value.find("can_undo")->as_bool());
    // generate and compile for the low profile
    const ed::CommandResult gen = s.run("shadergraph.generate", obj({{"path", path}, {"target", j::Value("spirv")}, {"profile", j::Value("low")}}));
    JAGE_CHECK(gen.ok && gen.value.find("ok")->as_bool() && gen.value.find("compiled") != nullptr && gen.value.find("compiled")->as_bool());
    // undo and redo per graph file
    JAGE_CHECK(s.run("shadergraph.undo", obj({{"path", path}})).ok && s.run("shadergraph.get", obj({{"path", path}})).value.find("edges")->as_array().size() == 1);
    JAGE_CHECK(s.run("shadergraph.redo", obj({{"path", path}})).ok && s.run("shadergraph.get", obj({{"path", path}})).value.find("edges")->as_array().size() == 2);
    // a material of the graph: material.get and material.set read the graph's schema (_Tint, URP's surface options)
    JAGE_CHECK(s.run("shadergraph.material", obj({{"path", path}, {"out", j::Value("materials/tint.material.json")}})).ok);
    const ed::CommandResult mg = s.run("material.get", obj({{"path", j::Value("materials/tint.material.json")}}));
    JAGE_CHECK(mg.ok && mg.value.find("schema")->as_string() == "ShaderGraph:shaders/Tint.shadergraph.json" && mg.value.find("properties")->find("_Tint") != nullptr);
    // the same material without its "format" and "schema" members is a graph material as the scene bind takes it
    {
        std::string text;
        j::Value v;
        j::ParseError perr;
        JAGE_CHECK(p::read_text(p::join(root, "assets/materials/tint.material.json"), text) && j::parse(text, v, perr));
        j::Object bare;
        for (const auto& [k, val] : v.as_object()) if (k != "format" && k != "schema") bare.emplace_back(k, val);
        JAGE_CHECK(p::write_text(p::join(root, "assets/materials/tint_bare.material.json"), j::write(j::Value(std::move(bare)))));
        const ed::CommandResult bg = s.run("material.get", obj({{"path", j::Value("materials/tint_bare.material.json")}}));
        std::printf("    a graph material without format and schema: material.get %s\n", bg.ok ? bg.value.find("schema")->as_string().c_str() : bg.error.c_str());
        JAGE_CHECK(bg.ok && bg.value.find("schema")->as_string() == "ShaderGraph:shaders/Tint.shadergraph.json" && bg.value.find("properties")->find("_Tint") != nullptr);
    }
    JAGE_CHECK(s.run("material.set", obj({{"path", j::Value("materials/tint.material.json")}, {"field", j::Value("_Tint")}, {"value", j::Value(j::Array{j::Value(1.0), j::Value(0.0), j::Value(0.0), j::Value(1.0)})}})).ok);
    JAGE_CHECK(!s.run("material.set", obj({{"path", j::Value("materials/tint.material.json")}, {"field", j::Value("_Nope")}, {"value", j::Value(1.0)}})).ok);
    JAGE_CHECK(s.run("shadergraph.set_target", obj({{"path", path}, {"field", j::Value("gi_albedo")}, {"value", j::Value(0.25)}})).ok);
    JAGE_CHECK(!s.run("shadergraph.set_target", obj({{"path", path}, {"field", j::Value("gi_albedo")}, {"value", j::Value(1.25)}})).ok);
    const auto tint = j::Value("materials/tint.material.json");
    JAGE_CHECK(s.run("material.set", obj({{"path", tint}, {"field", j::Value("gi_albedo")}, {"value", j::Value(0.75)}})).ok);
    JAGE_CHECK(!s.run("material.set", obj({{"path", tint}, {"field", j::Value("gi_albedo")}, {"value", j::Value(-0.2)}})).ok);
    const auto indirect = s.run("material.get", obj({{"path", tint}}));
    const auto* albedo = indirect.ok ? indirect.value.find("properties")->find("gi_albedo") : nullptr;
    JAGE_CHECK(albedo && albedo->as_double() == 0.75);
    // fog_max: graph target default via shadergraph.set_target and per-material override via material.set/get
    JAGE_CHECK(s.run("shadergraph.set_target", obj({{"path", path}, {"field", j::Value("fog_max")}, {"value", j::Value(0.85)}})).ok);
    JAGE_CHECK(!s.run("shadergraph.set_target", obj({{"path", path}, {"field", j::Value("fog_max")}, {"value", j::Value(1.5)}})).ok);
    JAGE_CHECK(s.run("shadergraph.set_target", obj({{"path", path}, {"field", j::Value("fog_max")}, {"value", j::Value(1.0)}})).ok);
    JAGE_CHECK(s.run("material.set", obj({{"path", j::Value("materials/tint.material.json")}, {"field", j::Value("fog_max")}, {"value", j::Value(0.85)}})).ok);
    JAGE_CHECK(!s.run("material.set", obj({{"path", j::Value("materials/tint.material.json")}, {"field", j::Value("fog_max")}, {"value", j::Value(-0.1)}})).ok);
    JAGE_CHECK(!s.run("material.set", obj({{"path", j::Value("materials/tint.material.json")}, {"field", j::Value("fog_max")}, {"value", j::Value(1.5)}})).ok);
    {
        const ed::CommandResult fm_get = s.run("material.get", obj({{"path", j::Value("materials/tint.material.json")}}));
        JAGE_CHECK(fm_get.ok && fm_get.value.find("properties")->find("fog_max") != nullptr && std::fabs(fm_get.value.find("properties")->find("fog_max")->as_double() - 0.85) < 1e-4);
    }
    const auto snapshot = [&]() {
        std::string bytes;
        JAGE_CHECK(p::read_text(p::join(root, "assets/" + path.as_string()), bytes));
        return jage::core::file_hash(bytes);
    };
    const auto before_drag = snapshot();
    const auto before_gen = s.run("shadergraph.generate", obj({{"path", path}}));
    // the panel: a node per graph node on the canvas; dragging a node header moves it through shadergraph.move_node
    std::unique_ptr<ed::Panel> panel = ed::make_panel("shadergraph");
    jage::ui::Document doc;
    doc.set_size(900, 700);
    panel->build(s, doc.root());
    (void)doc.update();
    jage::ui::Element* canvas = doc.root().find("shadergraph-canvas");
    jage::ui::Element* head = doc.root().find("sg-head-" + m_id.as_string());
    JAGE_CHECK(canvas != nullptr && head != nullptr && doc.root().find("sg-node-" + p_id.as_string()) != nullptr && doc.root().find("sg-port-" + m_id.as_string() + "-2") != nullptr);
    if (canvas != nullptr && head != nullptr && canvas->on_pointer) {
        const jage::ui::Rect h = head->box().world;
        const float x = h.x + 10, y = h.y + h.height / 2;
        canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"down", x, y, 1, 0, 0, false, false, false});
        canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"move", x + 30, y + 20, 1, 0, 0, false, false, false});
        canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"up", x + 30, y + 20, 1, 0, 0, false, false, false});
        got = s.run("shadergraph.get", obj({{"path", path}}));
        for (const j::Value& n : got.value.find("nodes")->as_array()) if (n.find("id")->as_string() == m_id.as_string()) JAGE_CHECK(std::fabs(n.find("x")->as_double() - 70.0) < 0.5 && std::fabs(n.find("y")->as_double() - 60.0) < 0.5);
        // the dragged node is selected: the rebuilt panel shows its settings and inputs
        JAGE_CHECK(panel->dirty);
        doc.root().clear_children();
        panel->build(s, doc.root());
        JAGE_CHECK(doc.root().find("shadergraph-detail") != nullptr && doc.root().find("sg-input-1") != nullptr);
    }
    const auto after_drag = snapshot();
    const auto after_gen = s.run("shadergraph.generate", obj({{"path", path}}));
    JAGE_CHECK(after_drag != before_drag && before_gen.ok && after_gen.ok);
    JAGE_CHECK(before_gen.value.find("hash")->as_string() == after_gen.value.find("hash")->as_string());
    JAGE_CHECK(s.run("shadergraph.undo", obj({{"path", path}})).ok && snapshot() == before_drag);
    JAGE_CHECK(s.run("shadergraph.redo", obj({{"path", path}})).ok && snapshot() == after_drag);
    {
        // editor shadergraph.generate resolves guid: sub-graphs from the project's asset manifest
        const std::string shared_dir = p::join(root, "assets/shared");
        JAGE_CHECK(p::create_directories(shared_dir));
        const std::string sub_rel = "shared/ed_half.shadergraph.json";
        jage::shadergraph::Graph sub;
        sub.name = "EdHalf";
        sub.kind = jage::shadergraph::GraphKind::SubGraph;
        std::string prop_id, nid, sg_err;
        JAGE_CHECK(jage::shadergraph::add_property(sub, "float", "Scale", "_Scale", prop_id, sg_err));
        j::Value pset = j::Value(j::Object{}); pset.set("property", j::Value(prop_id));
        JAGE_CHECK(jage::shadergraph::add_node(sub, "Property", 0, 0, pset, nid, sg_err));
        const std::string prop_node = nid;
        j::Array sub_outs;
        j::Value so = j::Value(j::Object{}); so.set("id", j::Value(1)); so.set("name", j::Value("Out")); so.set("type", j::Value("float")); sub_outs.push_back(so);
        j::Value oset = j::Value(j::Object{}); oset.set("outputs", j::Value(std::move(sub_outs)));
        JAGE_CHECK(jage::shadergraph::add_node(sub, "SubGraphOutput", 200, 0, oset, nid, sg_err));
        JAGE_CHECK(jage::shadergraph::connect(sub, prop_node, 0, nid, 1, sg_err));
        JAGE_CHECK(jage::shadergraph::save_graph(p::join(root, "assets/" + sub_rel), sub, sg_err));
        const std::string sub_guid = "ed197600112233445566778899aabbcc";
        jage::assets::ManifestEntry sub_e;
        sub_e.id = jage::assets::AssetId{0x1976ed0000000001ull};
        sub_e.path = sub_rel;
        sub_e.legacy_id = sub_guid;
        sub_e.licence = "proprietary";
        s.assets()->manifest().add(sub_e);
        JAGE_CHECK(s.assets()->manifest().save());
        const j::Value gpath = j::Value("shaders/GuidUser.shadergraph.json");
        JAGE_CHECK(s.run("shadergraph.new", obj({{"path", gpath}, {"material", j::Value("unlit")}})).ok);
        j::Value sg_set = j::Value(j::Object{});
        sg_set.set("subgraph", j::Value("guid:" + sub_guid));
        j::Value iface = j::Value(j::Object{});
        j::Array ins, outs;
        j::Value gi = j::Value(j::Object{}); gi.set("id", j::Value(0)); gi.set("name", j::Value("Scale")); gi.set("type", j::Value("float")); ins.push_back(gi);
        j::Value go = j::Value(j::Object{}); go.set("id", j::Value(1)); go.set("name", j::Value("Out")); go.set("type", j::Value("float")); outs.push_back(go);
        iface.set("inputs", j::Value(std::move(ins))); iface.set("outputs", j::Value(std::move(outs)));
        sg_set.set("interface", std::move(iface));
        j::Value pp = j::Value(j::Object{}); pp.set(prop_id, j::Value(0));
        sg_set.set("property_ports", std::move(pp));
        const ed::CommandResult sgn = s.run("shadergraph.add_node", obj({{"path", gpath}, {"kind", j::Value("SubGraph")}, {"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"settings", std::move(sg_set)}}));
        JAGE_CHECK(sgn.ok);
        const ed::CommandResult ggot = s.run("shadergraph.get", obj({{"path", gpath}}));
        std::string gbase;
        for (const j::Value& n : ggot.value.find("nodes")->as_array())
            if (n.find("settings")->find("descriptor") != nullptr && n.find("settings")->find("descriptor")->as_string() == "SurfaceDescription.BaseColor") gbase = n.find("id")->as_string();
        JAGE_CHECK(!gbase.empty() && s.run("shadergraph.connect", obj({{"path", gpath}, {"from", *sgn.value.find("node")}, {"from_port", j::Value(1)}, {"to", j::Value(gbase)}, {"to_port", j::Value(0)}})).ok);
        const ed::CommandResult ggen = s.run("shadergraph.generate", obj({{"path", gpath}}));
        JAGE_CHECK(ggen.ok && ggen.value.find("ok")->as_bool() && ggen.value.find("issues")->as_array().empty());
    }
    {
        ed::Session other;
        other.autosave_enabled = false;
        JAGE_CHECK(other.open_project(root, error));
        const auto reopened = other.run("shadergraph.get", obj({{"path", path}}));
        JAGE_CHECK(reopened.ok && !reopened.value.find("can_undo")->as_bool());
    }
    // a graph file copied into the project reads as the project's own
    std::string library_copy;
    const std::string assets = s.assets() != nullptr ? std::string(s.assets()->assets_dir()) : p::join(s.project_folder(), "assets");
    JAGE_CHECK(p::read_text(p::join(JAGE_REPO_ROOT, "engine/shadergraph/tests/fixtures/graphs/panel.shadergraph.json"), library_copy));
    JAGE_CHECK(p::write_text(p::join(assets, "shaders/panel.shadergraph.json"), library_copy));
    const ed::CommandResult copied = s.run("shadergraph.get", obj({{"path", j::Value("shaders/panel.shadergraph.json")}}));
    JAGE_CHECK(copied.ok && copied.value.find("nodes")->as_array().size() == 34);
    JAGE_CHECK(s.run("shadergraph.nodes").ok);
    // the CLI twin
    const std::string_view args[] = {"edit", "shadergraph.get", "--project", root, "path=shaders/panel.shadergraph.json"};
    p::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, res, 0) && res.stdout_text.find("SampleTexture2D") != std::string::npos);
    (void)p::remove_directory(root);
}

JAGE_TEST(shell, headless_app_builds_the_chrome_docks_undocks_and_matches_the_reference_image) {
    const jage::test::TempDir root_dir = temp_project("shell");
    const std::string& root = root_dir.path();
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    const bool inited = app.init(error);
    if (!inited) std::printf("    init: %s%s\n", error.c_str(), shader_library_note().c_str());
    JAGE_CHECK(inited);
    if (!inited) { (void)p::remove_directory(root); return; }
    app.set_size(640, 400);
    JAGE_CHECK(app.open_project(root, error) && s.active() != nullptr && s.active()->name == "main");
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Hero")}})).ok && s.run("component.add", obj({{"id", j::Value(s.primary().str())}, {"type", j::Value("Transform")}})).ok);
    JAGE_CHECK(app.frame(0.016f));
    jage::ui::Document& doc = *app.main_window().doc;
    std::printf("    the shell document's layout scratch holds %zu bytes\n", doc.layout_scratch().bytes());
    JAGE_CHECK(doc.layout_scratch().bytes() > 0);
    JAGE_CHECK(doc.root().find("menu") != nullptr && doc.root().find("dock-root") != nullptr && doc.root().find("panel-viewport") != nullptr && doc.root().find("panel-inspector") != nullptr && doc.root().find("panel-hierarchy") != nullptr);
    JAGE_CHECK(doc.root().find("tab-assets") != nullptr && doc.root().find("panel-assets") != nullptr && doc.root().find("panel-console") == nullptr);  // the first tab of the bottom group is active
    // the viewport fills most of the window and the inspector sits right
    const jage::ui::Rect vp = doc.root().find("panel-viewport")->box().world, ins = doc.root().find("panel-inspector")->box().world;
    JAGE_CHECK(vp.width > 250 && ins.x > vp.x + vp.width && ins.width > 100);
    // window commands: show a closed panel, undock into a floating window, close
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("console")}})).ok && app.frame(0.016f) && doc.root().find("panel-console") != nullptr);
    JAGE_CHECK(s.run("window.undock", obj({{"panel", j::Value("inspector")}})).ok && app.frame(0.016f) && app.windows().size() == 2 && app.windows()[1]->doc->root().find("panel-inspector") != nullptr && doc.root().find("panel-inspector") == nullptr);
    JAGE_CHECK(s.run("window.close", obj({{"panel", j::Value("inspector")}})).ok && app.frame(0.016f) && app.windows().size() == 1);
    JAGE_CHECK(s.run("window.reset-layout").ok && app.frame(0.016f) && doc.root().find("panel-inspector") != nullptr);
    // the layout persists through the session preferences
    JAGE_CHECK(!s.layout.is_null() && s.save_preferences(error));
    // keyboard shortcuts run commands (Cmd+Z undoes the component add)
    jage::platform::Event e;
    e.type = jage::platform::EventType::KeyDown;
    e.key = jage::platform::Key::Z;
    e.mods.super = true;
    const std::uint64_t edits = s.edit_count();
    app.run_shortcut(e);  // the layout as it was before its reset
    JAGE_CHECK(s.edit_count() == edits && s.active()->doc->find(s.primary())->components.contains("Transform"));
    app.run_shortcut(e);
    JAGE_CHECK(s.edit_count() == edits + 1 && !s.active()->doc->find(s.primary())->components.contains("Transform"));
    // the reference image of the shell on a native backend
    if (!jage::test::require_native_backend("shell image comparison")) { (void)p::remove_directory(root); return; }
    JAGE_CHECK(s.run("edit.redo").ok && s.run("edit.redo").ok && app.frame(0.016f));
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(app.screenshot(pixels, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    // a file per backend: the viewport shows the scene through the engine's renderer
    const jage::rhi::Backend backend = app.device()->capabilities().backend;
    const std::string ref_file = std::string(JAGE_EDITOR_REFS) + "/shell" + std::string(jage::rhi::reference_suffix(backend)) + ".rgba";
    std::vector<std::uint8_t> ref;
    const bool owns = jage::renderer::owns_reference(backend);
    if (jage::test::load_reference(ref_file, pixels, ref, owns)) { const std::size_t diff = jage::rhi::compare_reference(pixels, ref, 3); if (diff != 0) { std::printf("    %zu bytes differ from the reference\n", diff); jage::test::keep_actual(ref_file, pixels); } JAGE_CHECK(diff == 0); }
    (void)p::remove_directory(root);
}

namespace {
// The mean colour of a rect given in points over an RGBA8 image of `scale` pixels per point.
std::array<double, 3> box_mean(const std::vector<std::uint8_t>& px, std::uint32_t width, std::uint32_t height, const jage::ui::Rect& r, float scale) {
    const auto edge = [](float v, std::uint32_t hi) { return static_cast<std::uint32_t>(std::clamp<long>(std::lround(static_cast<double>(v)), 0L, static_cast<long>(hi))); };
    const std::uint32_t x0 = edge(r.x * scale, width), x1 = edge((r.x + r.width) * scale, width), y0 = edge(r.y * scale, height), y1 = edge((r.y + r.height) * scale, height);
    std::array<double, 3> sum{};
    std::size_t n = 0;
    for (std::uint32_t y = y0; y < y1; ++y) for (std::uint32_t x = x0; x < x1; ++x, ++n) for (std::size_t c = 0; c < 3; ++c) sum[c] += px[(static_cast<std::size_t>(y) * width + x) * 4 + c];
    for (double& v : sum) v /= static_cast<double>(std::max<std::size_t>(n, 1));
    return sum;
}
}  // namespace

// The editor lays out in points: at 1 and 2 pixels per point the chrome covers the whole framebuffer and a click hits what is drawn under it.
JAGE_TEST(shell, the_chrome_fills_the_framebuffer_at_standard_and_retina_scale_and_clicks_hit_what_is_drawn) {
    const jage::test::TempDir root_dir = temp_project("dpi");
    const std::string& root = root_dir.path();
    const bool raster = jage::test::has_native_backend();
    constexpr std::uint32_t kW = 800, kH = 500;
    const char* const probes[] = {"menu-File", "toolbar-scene", "play-toggle", "panel-hierarchy", "panel-inspector", "tab-profiler", "panel-assets", "status-text", "status-edits"};
    std::vector<std::uint8_t> images[2];
    std::vector<jage::ui::Rect> rects[2];
    for (int i = 0; i < 2; ++i) {
        const float scale = i == 0 ? 1.0f : 2.0f;
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        std::string error;
        if (!app.init(error)) { std::printf("    init: %s%s\n", error.c_str(), shader_library_note().c_str()); JAGE_CHECK(false); (void)p::remove_directory(root); return; }
        app.set_dpi(scale);
        app.set_size(kW, kH);
        JAGE_CHECK(app.open_project(root, error) && app.frame(0.016f));
        const jage::ui::HostWindow& w = app.main_window();
        JAGE_CHECK(w.width == static_cast<std::uint32_t>(static_cast<float>(kW) * scale) && w.height == static_cast<std::uint32_t>(static_cast<float>(kH) * scale) && w.points_width() == kW && w.points_height() == kH);
        jage::ui::Document& doc = *w.doc;
        // the root and the status bar reach the window's right and bottom edge in points
        const jage::ui::Rect r = doc.root().box().world, status = doc.root().find("status")->box().world;
        JAGE_CHECK(r.x == 0 && r.y == 0 && r.width == static_cast<float>(kW) && r.height == static_cast<float>(kH));
        JAGE_CHECK(std::fabs(status.y + status.height - static_cast<float>(kH)) < 0.5f && std::fabs(status.x + status.width - static_cast<float>(kW)) < 0.5f);
        for (const char* name : probes) { const jage::ui::Element* e = doc.root().find(name); JAGE_CHECK(e != nullptr); rects[i].push_back(e != nullptr ? e->box().world : jage::ui::Rect{}); }
        if (raster) { JAGE_CHECK(app.screenshot(images[i], error)); JAGE_CHECK(images[i].size() == static_cast<std::size_t>(w.width) * w.height * 4); }
        // a click at the centre of the bottom group's last tab, in window points, activates that tab
        jage::ui::Element* tab = doc.root().find("tab-profiler");
        JAGE_CHECK(tab != nullptr && doc.root().find("panel-profiler") == nullptr);
        if (tab == nullptr) return;
        const jage::ui::Rect t = tab->box().world;
        const float cx = t.x + t.width / 2, cy = t.y + t.height / 2;
        jage::ui::Element* hit = jage::ui::pick(doc.root(), cx, cy);
        while (hit != nullptr && hit != tab) hit = hit->parent();
        JAGE_CHECK(hit == tab);
        jage::platform::Event e;
        e.type = jage::platform::EventType::MouseDown; e.x = cx; e.y = cy;
        app.handle_event(e);
        e.type = jage::platform::EventType::MouseUp;
        app.handle_event(e);
        JAGE_CHECK(app.frame(0.016f) && doc.root().find("panel-profiler") != nullptr);
    }
    (void)p::remove_directory(root);
    if (!jage::test::require_graphics_device(raster, "Retina image comparison")) return;
    // the Retina image shows every probe where the standard one does, with the same mean colour
    double worst = 0;
    for (std::size_t k = 0; k < std::size(probes); ++k) {
        const std::array<double, 3> a = box_mean(images[0], kW, kH, rects[0][k], 1), b = box_mean(images[1], kW * 2, kH * 2, rects[1][k], 2);
        double d = 0;
        for (std::size_t c = 0; c < 3; ++c) d = std::max(d, std::fabs(a[c] - b[c]));
        std::printf("    %-16s %.2f\n", probes[k], d);
        worst = std::max(worst, d);
    }
    // and averaged over 2 x 2 pixels it is the standard image
    double total = 0;
    for (std::uint32_t y = 0; y < kH; ++y) for (std::uint32_t x = 0; x < kW; ++x) for (std::size_t c = 0; c < 3; ++c) {
        double v = 0;
        for (std::uint32_t dy = 0; dy < 2; ++dy) for (std::uint32_t dx = 0; dx < 2; ++dx) v += images[1][((static_cast<std::size_t>(y) * 2 + dy) * kW * 2 + x * 2 + dx) * 4 + c];
        total += std::fabs(v / 4 - images[0][(static_cast<std::size_t>(y) * kW + x) * 4 + c]);
    }
    const double mean = total / (static_cast<double>(kW) * kH * 3);
    std::printf("    worst probe %.2f, mean %.3f\n", worst, mean);
    JAGE_CHECK(worst < 4 && mean < 2);  // measured 1.03 and 0.74; drawn one pixel per point 20.3 and 8.95
}

namespace {
// A headless editor on a fresh project with one entity "Hero" carrying a Transform, laid out at 1440 x 900 points.
struct ShellFixture {
    jage::test::TempDir root_dir;
    std::string root;
    ed::Session s;
    std::unique_ptr<ed::EditorApp> app;
    bool ok = false;
    explicit ShellFixture(const char* tag) : root_dir(temp_project(tag)), root(root_dir.path()) {
        s.autosave_enabled = false;
        app = std::make_unique<ed::EditorApp>(s, true);
        std::string error;
        if (!app->init(error) || !app->open_project(root, error)) {
            std::printf("    %s%s\n", error.c_str(), shader_library_note().c_str());
            return;
        }
        app->set_size(1440, 900);
        ok = s.run("entity.create", obj({{"name", j::Value("Hero")}})).ok && s.run("component.add", obj({{"id", j::Value(s.primary().str())}, {"type", j::Value("Transform")}})).ok && app->frame(0.016f);
    }
    ~ShellFixture() { app.reset(); }
    ShellFixture(const ShellFixture&) = delete;
    ShellFixture& operator=(const ShellFixture&) = delete;
    jage::ui::Document* doc_or_null() { return app != nullptr && !app->windows().empty() ? app->main_window().doc.get() : nullptr; }
    jage::ui::Document& doc() { return *app->main_window().doc; }
    jage::ui::Rect rect(std::string_view name) {
        const jage::ui::Document* d = doc_or_null();
        const jage::ui::Element* e = d != nullptr ? d->root().find(name) : nullptr;
        return e != nullptr ? e->box().world : jage::ui::Rect{-1, -1, -1, -1};
    }
};
bool close_to(float a, float b, float tolerance = 0.5f) { return std::fabs(a - b) <= tolerance; }
}  // namespace

// The default layout: hierarchy left of scene and game, the project and console dock under both, the inspector full height right.
JAGE_TEST(shell, the_default_layout_has_its_regions_and_order) {
    ShellFixture f("layout");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const jage::ui::Rect hier = f.rect("panel-hierarchy"), scene = f.rect("panel-viewport"), bottom = f.rect("panel-assets"), ins = f.rect("panel-inspector");
    JAGE_CHECK(hier.x < scene.x && hier.x + hier.width <= scene.x);                           // hierarchy left of the scene
    JAGE_CHECK(bottom.y >= scene.y + scene.height && bottom.y >= hier.y + hier.height);        // the bottom dock under both
    JAGE_CHECK(close_to(bottom.x, hier.x, 8) && close_to(bottom.x + bottom.width, scene.x + scene.width, 8));  // and spanning both
    JAGE_CHECK(ins.x >= scene.x + scene.width && ins.x >= bottom.x + bottom.width);            // the inspector right of them
    JAGE_CHECK(ins.y <= scene.y + 0.5f && ins.y + ins.height >= bottom.y + bottom.height - 8);  // full height
    // tab order and titles: Scene and Game share the centre group; Project, Console, Validation, Profiler the bottom one
    const jage::ui::Rect t_scene = f.rect("tab-viewport"), t_game = f.rect("tab-game"), t_project = f.rect("tab-assets"), t_console = f.rect("tab-console"), t_validation = f.rect("tab-validation"), t_profiler = f.rect("tab-profiler");
    JAGE_CHECK(close_to(t_scene.y, t_game.y) && t_scene.x < t_game.x);
    JAGE_CHECK(close_to(t_project.y, t_profiler.y) && t_project.x < t_console.x && t_console.x < t_validation.x && t_validation.x < t_profiler.x);
    JAGE_CHECK(f.doc().root().find("tab-viewport")->text() == "Scene" && f.doc().root().find("tab-assets")->text() == "Project");
    JAGE_CHECK(f.app->layout().text().find("group: viewport*,game") != std::string::npos);
    // the menu bar holds only menus; play lives in the toolbar under it
    jage::ui::Element* menu = f.doc().root().find("menu");
    JAGE_CHECK(menu != nullptr && menu->find("play-toggle") == nullptr && f.doc().root().find("toolbar")->find("play-toggle") != nullptr);
    // the Tools menu between Play and Window
    JAGE_CHECK(f.rect("menu-Play").x < f.rect("menu-Tools").x && f.rect("menu-Tools").x < f.rect("menu-Window").x);
    JAGE_CHECK(f.rect("menu").y + f.rect("menu").height <= f.rect("toolbar").y + 0.5f && f.rect("toolbar").y + f.rect("toolbar").height <= f.rect("dock-root").y + 0.5f);
}

// A click on an entry of the menu bar opens its menu over the layout: the panels keep their places (before, the command palette docked and
// pushed the layout down).
JAGE_TEST(shell, the_menus_open_over_an_unchanged_layout) {
    ShellFixture f("menus");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto click = [&f](const std::string& name) {
        const jage::ui::Rect r = f.rect(name);
        for (const p::EventType type : {p::EventType::MouseDown, p::EventType::MouseUp}) {
            p::Event e;
            e.type = type;
            e.x = r.x + r.width / 2;
            e.y = r.y + r.height / 2;
            f.app->handle_event(e);
        }
        (void)f.app->frame(0.016f);
    };
    const auto key = [&f](p::Key k) { p::Event e; e.type = p::EventType::KeyDown; e.key = k; f.app->handle_event(e); (void)f.app->frame(0.016f); };
    const auto panels = [&f] {
        std::string out;
        for (const char* name : {"toolbar", "dock-root", "panel-hierarchy", "panel-viewport", "panel-inspector", "panel-assets", "status"}) { const jage::ui::Rect r = f.rect(name); out += std::to_string(r.x) + " " + std::to_string(r.y) + " " + std::to_string(r.width) + " " + std::to_string(r.height) + "\n"; }
        return out;
    };
    const std::string before = panels();
    for (const std::string_view title : ed::menu_bar()) {
        click("menu-" + std::string(title));
        const jage::ui::Rect entry = f.rect("menu-" + std::string(title));
        const jage::ui::Element* layer = f.doc().root().find("menu-layer");
        JAGE_CHECK(f.doc().menu().bar_element() == "menu-" + std::string(title) && layer != nullptr && panels() == before);
        if (layer == nullptr) return;
        const jage::ui::Rect at = layer->child(0)->box().world;
        JAGE_CHECK(at.width > 100 && close_to(at.y, entry.y + entry.height, 1) && at.y + at.height <= 900);
        click("menu-" + std::string(title));
        JAGE_CHECK(!f.doc().menu().is_open());
    }
    // the pointer and the keyboard through File and its submenu: the scene opens
    JAGE_CHECK(f.s.run("scene.new", obj({{"name", j::Value("second")}})).ok && f.app->frame(0.016f));
    const std::string first = f.s.documents().front()->name;
    click("menu-File");
    click("menu-item-Open Scene");
    JAGE_CHECK(f.doc().root().find("menu-item-scene.open:second") != nullptr);
    click("menu-item-scene.open:" + first);
    JAGE_CHECK(!f.doc().menu().is_open() && f.s.active() != nullptr && f.s.active()->name == first);
    click("menu-File");
    key(p::Key::Down);
    key(p::Key::Down);
    key(p::Key::Right);
    while (f.doc().menu().lit() != nullptr && f.doc().menu().lit()->text != "second") key(p::Key::Down);
    key(p::Key::Enter);
    JAGE_CHECK(f.s.active() != nullptr && f.s.active()->name == "second");
    // the Window menu opens a panel nothing else in the window opens; its mark says it is there
    click("menu-Window");
    click("menu-item-window.show:build");
    JAGE_CHECK(f.app->frame(0.016f) && f.app->layout().contains("build") && f.doc().root().find("panel-build") != nullptr);
    click("menu-Window");
    JAGE_CHECK(f.doc().root().find("menu-item-window.show:build")->has_class("jage-menu-row--checked") && !f.doc().root().find("menu-item-window.show:audio")->has_class("jage-menu-row--checked"));
    key(p::Key::Escape);
    // a command that needs a parameter asks for it over the layout
    const std::string with_build = panels();
    click("menu-File");
    click("menu-item-scene.new");
    JAGE_CHECK(f.doc().root().find("picker-field") != nullptr && f.doc().focused() == f.doc().root().find("picker-field") && panels() == with_build);
    f.doc().text_input("third");
    key(p::Key::Enter);
    (void)f.app->frame(0.016f);
    JAGE_CHECK(f.s.active()->name == "third" && f.doc().root().find("overlay") == nullptr);
    // the palette: centred, closed by a choice, and the layout stays
    const std::string with_third = panels();
    click("toolbar-palette");
    JAGE_CHECK(f.doc().root().find("panel-palette") != nullptr && panels() == with_third);
    f.doc().text_input("shared lib");
    key(p::Key::Enter);
    (void)f.app->frame(0.016f);
    JAGE_CHECK(f.doc().root().find("overlay") == nullptr && f.app->layout().contains("library"));
}

// A row's name is cut at its box: the descenders of g, j, p, q and y lie inside it (before, the line was 1.25 em with the face's ascender below half the
// leading, and the last pixels of "landing" were missing).
JAGE_TEST(shell, a_row_name_shows_its_descenders) {
    if (!jage::test::require_native_backend("the row's letters")) return;
    ShellFixture f("descenders");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    f.app->set_dpi(2);
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("jungle landing gypq")}})).ok && f.app->frame(0.016f));
    jage::ui::Element* row = f.doc().root().find("row-" + f.s.primary().str());
    jage::ui::Element* name = nullptr;
    if (row != nullptr) row->visit([&name](jage::ui::Element& e) { if (e.has_class("jage-row__name")) name = &e; });
    JAGE_CHECK(name != nullptr);
    if (name == nullptr) return;
    std::string error;
    std::vector<std::uint8_t> cut, whole;
    JAGE_CHECK(f.app->screenshot(cut, error));
    name->set_inline_property("overflow", "visible");
    JAGE_CHECK(f.app->screenshot(whole, error) && cut.size() == whole.size());
    const jage::ui::Rect r = name->box().world;
    const std::size_t width = 2880;
    std::size_t different = 0;
    for (std::size_t y = static_cast<std::size_t>(r.y * 2) - 2; y < static_cast<std::size_t>((r.y + r.height) * 2) + 8; ++y)
        for (std::size_t x = static_cast<std::size_t>(r.x * 2); x < static_cast<std::size_t>((r.x + 110) * 2); ++x)
            if (const std::size_t at = (y * width + x) * 4; at + 2 < cut.size() && cut[at] != whole[at]) ++different;
    JAGE_CHECK(different == 0);
}

// Which scenes are open and which is active stands in the Hierarchy's heads, the toolbar and the window title, with the unsaved mark (before, a dim
// text in the toolbar named the active one).
JAGE_TEST(shell, open_scenes_have_heads_and_the_active_one_shows_in_the_toolbar_and_the_title) {
    ShellFixture f("open-scenes");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto click = [&f](const std::string& name, p::MouseButton button = p::MouseButton::Left, int times = 1) {
        const jage::ui::Rect r = f.rect(name);
        for (int i = 0; i < times; ++i)
            for (const p::EventType type : {p::EventType::MouseDown, p::EventType::MouseUp}) { p::Event e; e.type = type; e.button = button; e.x = r.x + r.width / 2; e.y = r.y + r.height / 2; f.app->handle_event(e); }
        for (int i = 0; i < 2; ++i) (void)f.app->frame(0.016f);
    };
    const std::string first = f.s.active()->name;
    std::string error;
    JAGE_CHECK(f.s.save_all(error) && f.s.run("scene.new", obj({{"name", j::Value("second")}})).ok && f.s.save_all(error) && f.app->frame(0.016f));
    const auto active_head = [&f] {
        std::string out;
        f.doc().root().visit([&out](const jage::ui::Element& e) { if (e.has_class("jage-scene-row--active")) out += e.name() + ";"; });
        return out;
    };
    const auto toolbar = [&f] { const jage::ui::Element* e = f.doc().root().find("toolbar-scene"); return e != nullptr ? e->text() : std::string(); };
    JAGE_CHECK(f.doc().root().find("scene-" + first) != nullptr && active_head() == "scene-second;" && toolbar() == "shell / second" && f.app->window_title() == "second - shell - JAGE Engine");
    // a click on the other head selects it, a double click makes it the active one
    click("scene-" + first);
    JAGE_CHECK(f.s.active()->name == "second" && f.doc().root().find("scene-" + first)->has_class("jage-row--selected"));
    click("scene-" + first, p::MouseButton::Left, 2);
    JAGE_CHECK(active_head() == "scene-" + first + ";" && toolbar() == "shell / " + first && f.app->window_title() == first + " - shell - JAGE Engine");
    // the toolbar's drop-down switches back
    click("toolbar-scene");
    JAGE_CHECK(f.doc().root().find("menu-item-scene.open:" + first)->has_class("jage-menu-row--checked"));
    click("menu-item-scene.open:second");
    JAGE_CHECK(active_head() == "scene-second;" && f.app->window_title() == "second - shell - JAGE Engine");
    // an edit sets the mark, the head's menu saves
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Lamp")}})).ok && f.app->frame(0.016f));
    JAGE_CHECK(f.app->window_title() == "second* - shell - JAGE Engine" && toolbar() == "shell / second *");
    click("scene-second", p::MouseButton::Right);
    JAGE_CHECK(f.doc().menu().is_open());
    click("menu-item-scene-save");
    JAGE_CHECK(!f.s.active()->dirty && f.app->window_title() == "second - shell - JAGE Engine" && toolbar() == "shell / second");
    // an entity of the other scene makes its scene active; its arrow folds the head
    const jage::scene::LocalId hero = f.s.document(first)->doc->find_name("Hero")->id;
    JAGE_CHECK(f.doc().root().find("row-" + first + ":" + hero.str()) == nullptr);  // a scene that is not active starts folded
    jage::ui::Element* arrow = f.doc().root().find("scene-" + first)->child(0);
    arrow->set_name("fold-first");
    click("fold-first");
    click("row-" + first + ":" + hero.str());
    JAGE_CHECK(f.s.active()->name == first && f.s.primary() == hero);
    const std::vector<ed::HierarchyRow> rows = ed::hierarchy_rows(f.s, j::Value(j::Object{{"collapsed", j::Value(j::Array{j::Value("scene:" + first)})}, {"expanded", j::Value(j::Array{j::Value("scene:second")})}}), {});
    JAGE_CHECK(std::ranges::count(rows, first, &ed::HierarchyRow::document) == 1 && std::ranges::count(rows, std::string("second"), &ed::HierarchyRow::document) > 1);
    click("scene-menu-second");
    click("menu-item-scene-close");
    JAGE_CHECK(f.s.document("second") == nullptr && f.doc().root().find("scene-second") == nullptr);
    // the head's menu plays its own scene, not the active one
    JAGE_CHECK(f.s.open_scene("second", error) != nullptr && f.app->frame(0.016f) && active_head() == "scene-second;");
    click("scene-" + first, p::MouseButton::Right);
    JAGE_CHECK(f.doc().root().find("menu-item-scene-play") != nullptr);
    click("menu-item-scene-play");
    JAGE_CHECK(f.s.playing() && f.s.active()->name == first);
    JAGE_CHECK(f.s.run("play.stop").ok && f.s.run("scene.close", obj({{"name", j::Value("second")}})).ok && f.app->frame(0.016f));
    // play mode shows in the same places
    if (f.s.run("play.start").ok && f.s.playing()) {
        (void)f.app->frame(0.016f);
        JAGE_CHECK(f.app->window_title().ends_with("(Play mode)") && f.doc().root().find("hierarchy-playing") != nullptr && f.doc().root().find("toolbar-scene")->has_class("jage-appbar__scene--play"));
        (void)f.s.run("play.stop");
    }
}

// Create makes objects a person sees at once: a shape with its collider, a lamp as bright as the scene's exposure needs, a camera, each in one undo step
// (before, the one entry made an entity without a Transform).
JAGE_TEST(shell, create_makes_visible_objects_where_the_view_looks_and_the_palette_lists_the_last_choices_first) {
    ShellFixture f("create");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto component = [&f](const char* type, const char* field) {
        const jage::scene::Entity* e = f.s.active()->doc->find(f.s.primary());
        const auto it = e != nullptr ? e->components.find(type) : decltype(e->components.find(type)){};
        const j::Value* v = e != nullptr && it != e->components.end() ? it->second.find(field) : nullptr;
        return v != nullptr ? *v : j::Value();
    };
    f.s.camera = ed::Camera{};
    f.s.camera.x = 10;
    f.s.camera.pitch = 0;
    const std::size_t before = f.s.active()->doc->entity_count();
    for (const ed::CreateKind& k : ed::create_kinds()) {
        const ed::CommandResult r = f.s.run("object.create", obj({{"kind", j::Value(std::string(k.id))}}));
        if (!r.ok) std::printf("    %s: %s\n", std::string(k.id).c_str(), r.error.c_str());
        if (const std::string why = ed::create_refusal(f.s, k.id); !why.empty()) { JAGE_CHECK(!r.ok && r.error == why && f.s.active()->doc->entity_count() == before); continue; }
        JAGE_CHECK(r.ok && component("Transform", "position").type() == j::Type::Array);
        JAGE_CHECK(f.s.run("edit.undo").ok && f.s.active()->doc->entity_count() == before);
    }
    // a cube at the point the view orbits, with a body to collide with and a name of its own the second time
    JAGE_CHECK(f.s.run("object.create", obj({{"kind", j::Value("cube")}})).ok && component("CsgCombine", "collider").as_string() == "Exact");
    const j::Value at = component("Transform", "position");
    JAGE_CHECK(std::fabs(at.as_array()[0].as_double() - 10) < 0.02 && std::fabs(at.as_array()[2].as_double()) < 0.02);
    JAGE_CHECK(f.s.run("object.create", obj({{"kind", j::Value("cube")}})).ok && f.s.active()->doc->find(f.s.primary())->name == "Cube 2");
    // the lamp: 500000 candela in daylight (EV100 15), about 500 at EV100 5
    JAGE_CHECK(f.s.run("object.create", obj({{"kind", j::Value("point-light")}})).ok && component("Light", "unit").as_string() == "Candela" && component("Light", "intensity").as_double() == 500000);
    JAGE_CHECK(ed::visible_intensity(5) == 500);
    // through the menu: the palette's empty field lists it first
    JAGE_CHECK(f.app->open_menu("Entity/Create") && f.app->frame(0.016f));
    const jage::ui::Rect row = f.rect("menu-item-object.create:sphere");
    for (const p::EventType type : {p::EventType::MouseDown, p::EventType::MouseUp}) { p::Event e; e.type = type; e.x = row.x + 20; e.y = row.y + row.height / 2; f.app->handle_event(e); }
    JAGE_CHECK(f.app->frame(0.016f) && f.s.active()->doc->find(f.s.primary())->name == "Sphere");
    JAGE_CHECK(f.app->show_panel("palette") && f.app->frame(0.016f));
    const jage::ui::Element* list = f.doc().root().find("palette-list");
    const jage::ui::Element* first = nullptr;
    if (list != nullptr) list->visit([&first](const jage::ui::Element& e) { if (first == nullptr && e.has_class("jage-row")) first = &e; });
    JAGE_CHECK(first != nullptr && first->child(0)->text() == "Create Object: sphere");
    std::string error;
    JAGE_CHECK(f.s.save_preferences(error));
    f.s.recent_commands.clear();
    JAGE_CHECK(f.s.load_preferences() && f.s.recent_commands.size() == 1);
}

// The menus' one source is the command registry: every row names a command, every panel has its row, and the system's menu bar holds the same.
// Panels from wide to narrow: a control is whole in its bar, left of what always stays, or a row of the menu behind the three dots.
JAGE_TEST(shell, every_tool_of_a_bar_is_in_it_or_in_its_more_menu_at_any_width) {
    ShellFixture f("bar-fit");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    jage::ui::Document& doc = *f.app->main_window().doc;
    const auto press = [&f](const jage::ui::Rect& r) {
        p::Event ev;
        ev.window = f.app->main_window().window;
        ev.x = r.x + r.width / 2;
        ev.y = r.y + r.height / 2;
        for (const p::EventType type : {p::EventType::MouseMove, p::EventType::MouseDown, p::EventType::MouseUp}) { ev.type = type; f.app->handle_event(ev); }
    };
    std::size_t most = 0, least = 100;
    for (const std::uint32_t width : {2400u, 1600u, 1440u, 1280u, 1100u, 900u, 1600u}) {
        f.app->set_size(width, 800);
        JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
        const jage::ui::Element* bar = doc.root().find("scene-toolbar");
        JAGE_CHECK(bar != nullptr);
        if (bar == nullptr) return;
        const jage::ui::Rect dots = f.rect("scene-toolbar-more"), camera = f.rect("viewport-screenshot");
        const bool more = !doc.root().find("scene-toolbar-more")->has_class("jage-bar-hidden");
        const float right = more ? dots.x : camera.x, end = bar->box().world.x + bar->box().world.width;
        std::vector<std::string> waiting;
        std::size_t shown = 0;
        for (const char* name : {"tool-hand", "tool-move", "tool-rect", "tool-terrain", "tool-paint", "tool-pivot", "tool-space", "tool-snap", "snap-move", "snap-rotate", "tool-snap-align", "scene-helpers", "viewport-light", "viewport-effects", "viewport-effects-list", "viewport-brightness", "viewport-animate", "vfx-preview", "viewport-scale", "viewport-fly-speed", "viewport-draw-mode", "viewport-focus", "viewport-annotate"}) {
            const jage::ui::Element* e = doc.root().find(name);
            JAGE_CHECK(e != nullptr);
            if (e == nullptr) continue;
            const jage::ui::Rect r = e->box().world;
            if (e->has_class("jage-bar-hidden")) { waiting.emplace_back(name); continue; }
            ++shown;
            if (r.x + r.width > right + 0.5f) { std::printf("    %u: %s ends at %.0f, the end begins at %.0f\n", width, name, static_cast<double>(r.x + r.width), static_cast<double>(right)); JAGE_CHECK(false); }
        }
        JAGE_CHECK(camera.width > 0 && camera.x + camera.width <= end && waiting.empty() == !more);
        std::printf("    %u: a bar of %.0f shows %zu, %zu wait\n", width, static_cast<double>(bar->box().world.width), shown, waiting.size());
        most = std::max(most, waiting.size());
        least = std::min(least, waiting.size());
        if (!more) continue;
        press(dots);
        JAGE_CHECK(f.app->frame(0.016f) && doc.menu().is_open());
        for (const std::string& name : waiting) if (doc.root().find("menu-item-more:" + name) == nullptr) { std::printf("    %u: no row for %s\n", width, name.c_str()); JAGE_CHECK(false); }
        if (width == 900) {
            // a row does what its button does
            const bool animated = f.s.view_animate;
            const jage::ui::Rect row = f.rect("menu-item-more:viewport-animate");
            press(row);
            JAGE_CHECK(f.app->frame(0.016f) && f.s.view_animate != animated && !doc.menu().is_open());
        } else {
            doc.menu().close();
        }
    }
    JAGE_CHECK(least == 0 && most > 3);
}

// The light, the effects and the brightness of the Scene view are three switches; the effects' arrow opens a list of boxes that stays while they are pressed.
JAGE_TEST(shell, the_scene_views_effects_have_a_button_and_a_list_that_stays_open) {
    ShellFixture f("effects-list");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    f.app->set_size(2400, 800);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    jage::ui::Document& doc = *f.app->main_window().doc;
    const auto press = [&](std::string_view name) {
        const jage::ui::Element* e = doc.root().find(name);
        JAGE_CHECK(e != nullptr);
        if (e == nullptr) return;
        const jage::ui::Rect r = e->box().world;
        p::Event ev;
        ev.window = f.app->main_window().window;
        ev.x = r.x + r.width / 2;
        ev.y = r.y + r.height / 2;
        for (const p::EventType type : {p::EventType::MouseMove, p::EventType::MouseDown, p::EventType::MouseUp}) { ev.type = type; f.app->handle_event(ev); }
        JAGE_CHECK(f.app->frame(0.016f));
    };
    const auto pressed = [&](std::string_view name) { const jage::ui::Element* e = doc.root().find(name); return e != nullptr && e->has_class("jage-seg--set") && !e->has_class("jage-seg--on"); };
    const auto checked = [&](const std::string& row) { const jage::ui::Element* e = doc.root().find("menu-item-view.effects:" + row); return e != nullptr && e->has_class("jage-menu-row--checked"); };
    f.s.view_look = ed::first_view_look();
    f.s.touch("tool");
    JAGE_CHECK(f.app->frame(0.016f) && !pressed("viewport-light") && !pressed("viewport-effects") && pressed("viewport-brightness"));
    press("viewport-light");
    JAGE_CHECK(f.s.view_neutral && pressed("viewport-light") && f.s.view_look.on == ed::kSkyAlone);
    press("viewport-brightness");
    JAGE_CHECK(!f.s.view_look.fixed_brightness && !pressed("viewport-brightness"));
    press("viewport-effects-list");
    JAGE_CHECK(doc.menu().is_open() && checked("Sky") && !checked("Clouds") && !checked("Moving Plants and Water"));
    press("menu-item-view.effects:Clouds");
    press("menu-item-view.effects:Fog");
    press("menu-item-view.effects:Sky");
    JAGE_CHECK(doc.menu().is_open() && checked("Clouds") && checked("Fog") && !checked("Sky") && pressed("viewport-effects"));
    doc.menu().close();
    press("viewport-effects");
    JAGE_CHECK(f.s.view_look.on == ed::ViewEffectSet{} && !pressed("viewport-effects"));
    press("viewport-effects");
    JAGE_CHECK(f.s.view_look.on == (ed::ViewEffectSet{false, true, true, false, false, false, false}) && pressed("viewport-effects"));
}

// Bug: a comma in a preset's name made two rows of it, and the rows after it chose the wrong one
JAGE_TEST(shell, a_list_with_a_comma_in_a_name_is_one_row_of_the_more_menu) {
    ShellFixture f("bar-comma");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    for (const char* name : {"Phone, wide", "Last one"})
        JAGE_CHECK(f.s.run("game.preset.add", obj({{"name", j::Value(name)}, {"kind", j::Value("resolution")}, {"width", j::Value(640)}, {"height", j::Value(360)}})).ok);
    JAGE_CHECK(f.s.run("window.show", obj({{"panel", j::Value("game")}})).ok);
    jage::ui::Document& doc = *f.app->main_window().doc;
    const auto waits = [&doc] { const jage::ui::Element* e = doc.root().find("game-preset"); return e != nullptr && e->has_class("jage-bar-hidden"); };
    for (std::uint32_t width = 800; width >= 300 && !waits(); width -= 50) {
        f.app->set_size(width, 800);
        for (int i = 0; i < 3; ++i) JAGE_CHECK(f.app->frame(0.016f));
    }
    JAGE_CHECK(waits());
    const auto click = [&](const char* name) {
        const jage::ui::Rect r = f.rect(name);
        p::Event ev;
        ev.window = f.app->main_window().window;
        ev.x = r.x + r.width / 2;
        ev.y = r.y + r.height / 2;
        for (const p::EventType type : {p::EventType::MouseMove, p::EventType::MouseDown, p::EventType::MouseUp}) { ev.type = type; f.app->handle_event(ev); }
        for (int i = 0; i < 40; ++i) JAGE_CHECK(f.app->frame(0.016f));
    };
    click("game-bar-more");
    JAGE_CHECK(doc.root().find("menu-item-more:game-preset") != nullptr);
    click("menu-item-more:game-preset");
    JAGE_CHECK(doc.root().find("menu-item-more:game-preset:Phone, wide") != nullptr && doc.root().find("menu-item-more:game-preset: wide") == nullptr);
    click("menu-item-more:game-preset:Last one");
    std::printf("    chosen: %s\n", ed::game_view(f.s).preset().name.c_str());
    JAGE_CHECK(ed::game_view(f.s).preset().name == "Last one");
}

// Bug: a slider that did not fit (a clip preview's time) was a row without a text that did nothing
JAGE_TEST(shell, a_slider_in_the_more_menu_lists_values_of_its_range) {
    ShellFixture f("bar-slider");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    jage::ui::Document& doc = *f.app->main_window().doc;
    jage::ui::Element& bar = ed::add_child(doc.root(), "VisualElement", "narrow", "jage-panelbar");
    for (const auto& [property, value] : {std::pair{"position", "absolute"}, std::pair{"left", "300px"}, std::pair{"top", "200px"}, std::pair{"width", "110px"}}) bar.set_inline_property(property, value);
    jage::ui::Element& time = ed::add_child(bar, "Slider", "narrow-time", "jage-field__slider");
    time.set_attribute("low", "0");
    time.set_attribute("high", "2");
    time.set_attribute("tooltip", "Time in the clip, in seconds");
    time.set_value(0.5);
    double chosen = -1;
    time.on_change = [&chosen](jage::ui::Element& e) { chosen = e.value(); };
    jage::ui::Element& room = ed::add_child(bar, "VisualElement", "", "jage-bar-room");
    jage::ui::Element& end = ed::add_child(bar, "VisualElement", "", "jage-bar-end");
    (void)ed::add_icon_button(end, "narrow-last", ed::Icon::Camera, "Last");
    ed::fit_bar(bar, room, end);
    for (int i = 0; i < 3; ++i) JAGE_CHECK(f.app->frame(0.016f));
    JAGE_CHECK(time.has_class("jage-bar-hidden"));
    const auto click = [&](const char* name) {
        const jage::ui::Rect r = f.rect(name);
        p::Event ev;
        ev.window = f.app->main_window().window;
        ev.x = r.x + r.width / 2;
        ev.y = r.y + r.height / 2;
        for (const p::EventType type : {p::EventType::MouseMove, p::EventType::MouseDown, p::EventType::MouseUp}) { ev.type = type; f.app->handle_event(ev); }
        for (int i = 0; i < 40; ++i) JAGE_CHECK(f.app->frame(0.016f));
    };
    click("narrow-more");
    JAGE_CHECK(doc.root().find("menu-item-more:narrow-time") != nullptr);
    click("menu-item-more:narrow-time");
    JAGE_CHECK(doc.root().find("menu-item-more:narrow-time:0.00") != nullptr && doc.root().find("menu-item-more:narrow-time:2.00") != nullptr);
    click("menu-item-more:narrow-time:1.50");
    std::printf("    chosen: %.2f\n", chosen);
    JAGE_CHECK(chosen == 1.5 && time.value() == 1.5);
}

// Bug: the rows of the effect preview and of the annotations ran out of a narrow Scene view
JAGE_TEST(shell, the_second_rows_of_a_narrow_scene_view_wrap_with_every_control_whole) {
    ShellFixture f("bar-second-rows");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    jage::ui::Document& doc = *f.app->main_window().doc;
    ed::graph_preview(f.s).enabled = true;  // the row alone, no effect behind it
    JAGE_CHECK(f.s.run("annotate.open").ok);
    f.s.touch("vfxgraph.preview");
    std::map<std::string, float> whole;
    for (const std::uint32_t width : {2400u, 1100u, 800u}) {
        f.app->set_size(width, 800);
        for (int i = 0; i < 3; ++i) JAGE_CHECK(f.app->frame(0.016f));
        for (const char* row : {"vfx-playback", "viewport-annotate-bar"}) {
            const jage::ui::Element* bar = doc.root().find(row);
            JAGE_CHECK(bar != nullptr);
            if (bar == nullptr) return;
            const jage::ui::Rect r = bar->box().world;
            std::printf("    %u: %s is %.0f x %.0f\n", width, row, static_cast<double>(r.width), static_cast<double>(r.height));
            for (const jage::ui::ElementPtr& c : bar->children()) {
                const jage::ui::Rect at = c->box().world;
                const bool in = at.width > 0 && at.x >= r.x - 0.5f && at.x + at.width <= r.x + r.width + 0.5f && at.y + at.height <= r.y + r.height + 0.5f;
                const bool grows = c->has_class("jage-grow");
                if (!grows && width == 2400) whole[row + ("/" + c->name())] = at.width;
                const bool full = grows || at.width >= whole[row + ("/" + c->name())] - 0.5f;
                if (!in || !full) std::printf("    %u: %s in %s from %.0f, %.0f wide\n", width, c->name().c_str(), row, static_cast<double>(at.x), static_cast<double>(at.width));
                JAGE_CHECK(in && full);
            }
        }
    }
    ed::graph_preview(f.s).enabled = false;
}

JAGE_TEST(shell, every_menu_row_is_a_command_and_the_window_menu_holds_every_panel) {
    for (const ed::MenuRow& r : ed::menu_rows()) {
        const std::string_view top = r.menu.substr(0, r.menu.find('/'));
        JAGE_CHECK(std::ranges::find(ed::menu_bar(), top) != ed::menu_bar().end());
        if (!r.command.empty() && ed::find_editor_command(r.command) == nullptr) { std::printf("    no command %s\n", std::string(r.command).c_str()); JAGE_CHECK(false); }
    }
    ShellFixture f("menu-rows");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const ed::CommandChoice run = [&f](std::string_view command, const j::Value& params) { (void)f.s.run(command, params); };
    const std::vector<jage::ui::MenuItem> window = ed::menu_items(f.s, f.app->layout(), "Window", run);
    for (const ed::PanelInfo& info : ed::panel_infos()) {
        const auto row = std::ranges::find(window, "window.show:" + std::string(info.id), &jage::ui::MenuItem::name);
        if (row == window.end()) { std::printf("    no row for the panel %s\n", std::string(info.id).c_str()); JAGE_CHECK(false); continue; }
        JAGE_CHECK(row->text == info.title && row->checked == f.app->layout().contains(info.id));
    }
    // a row is grey while its command cannot run, and says why
    const auto row = [&](std::string_view menu, std::string_view name) {
        for (const jage::ui::MenuItem& m : ed::menu_items(f.s, f.app->layout(), menu, run)) if (m.name == name) return m;
        return jage::ui::MenuItem{};
    };
    JAGE_CHECK(row("Play", "play.start").enabled && !row("Play", "play.stop").enabled && row("Play", "play.stop").tooltip == "only in play mode");
    f.s.clear_selection();
    JAGE_CHECK(!row("Edit", "entity.delete").enabled && row("Edit", "edit.undo").enabled && !row("Edit", "edit.redo").enabled);
    JAGE_CHECK(f.s.run("tool.move").ok && row("View", "tool.move").checked && !row("View", "tool.rotate").checked);
}

// The system's menu bar (macOS) built without a window server: the application menu, the rows with their shortcuts, marks and state, one run per choice.
JAGE_TEST(shell, the_system_menu_bar_holds_the_menus_rows) {
    int ran = 0;
    p::MenuBarDesc desc;
    desc.application = "JAGE";
    desc.settings.title = "Settings...";
    desc.settings.shortcut = "Cmd+,";
    p::MenuBarMenu file{"File", [&ran] {
        std::vector<p::MenuBarItem> rows(4);
        rows[0].title = "Save Scene";
        rows[0].shortcut = "Cmd+S";
        rows[0].run = [&ran] { ++ran; };
        rows[1].separator = true;
        rows[2].title = "Open Scene";
        rows[2].items.resize(1);
        rows[2].items[0].title = "world";
        rows[2].items[0].checked = true;
        rows[3].title = "Pause";
        rows[3].shortcut = "Cmd+Shift+Space";
        rows[3].enabled = false;
        return rows;
    }, {}, {}};
    desc.menus = {file, p::MenuBarMenu{"Window", {}, {}, {}}};
    const std::vector<p::MenuBarItem> bar = p::menu_bar_tree(desc);
#if defined(__APPLE__)
    JAGE_CHECK(bar.size() == 3 && bar[0].title == "JAGE" && bar[1].title == "File" && bar[2].title == "Window" && bar[2].items[0].title == "Minimize");
    if (bar.size() != 3) return;
    std::string application;
    for (const p::MenuBarItem& m : bar[0].items) application += m.separator ? "| " : m.title + " [" + m.shortcut + "] ";
    JAGE_CHECK(application == "About JAGE [] | Settings... [Cmd+,] | Services [] | Hide JAGE [Cmd+H] Hide Others [Cmd+Option+H] Show All [] | Quit JAGE [Cmd+Q] ");
    const std::vector<p::MenuBarItem>& rows = bar[1].items;
    JAGE_CHECK(rows.size() == 4 && rows[0].shortcut == "Cmd+S" && rows[0].enabled && rows[1].separator && rows[2].items.size() == 1 && rows[2].items[0].checked && !rows[3].enabled && rows[3].shortcut == "Cmd+Shift+Space");
    if (rows.size() != 4) return;
    (void)p::take_menu_bar_choices();
    rows[0].run();
    const std::vector<std::function<void()>> chosen = p::take_menu_bar_choices();
    JAGE_CHECK(ran == 0 && chosen.size() == 1 && p::take_menu_bar_choices().empty());
    for (const auto& c : chosen) c();
    JAGE_CHECK(ran == 1);
    JAGE_CHECK(p::menu_bar_keeps_key("h", true) && p::menu_bar_keeps_key("m", true) && !p::menu_bar_keeps_key("s", true) && !p::menu_bar_keeps_key("c", true) && !p::menu_bar_keeps_key("h", false));
#else
    JAGE_CHECK(bar.empty() && ran == 0);
#endif
}

// Scroll areas carry overlay scrollers, macOS style: no room taken from the content, invisible until the area scrolls (a
// second after) or the pointer is over them, never a permanent bar.
JAGE_TEST(shell, scroll_areas_overlay_their_scrollers_and_show_them_only_while_scrolling) {
    ShellFixture f("overlay-scrollers");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    jage::ui::Element& view = f.doc().root().add(jage::ui::make_element("ScrollView"));
    view.set_name("overlay-probe");
    for (const char* p : {"position: absolute", "left: 0", "top: 0", "width: 100px", "height: 100px"}) { const std::string d(p); view.set_inline_property(d.substr(0, d.find(':')), d.substr(d.find(':') + 2)); }
    jage::ui::Element* content = nullptr;
    jage::ui::Element* bar = nullptr;
    for (const jage::ui::ElementPtr& c : view.children()) { if (c->has_class("jage-scroll__content")) content = c.get(); if (c->has_class("jage-scroller--vertical")) bar = c.get(); }
    JAGE_CHECK(content != nullptr && bar != nullptr);
    for (int i = 0; i < 5; ++i) content->add(jage::ui::make_element("VisualElement")).set_inline_property("height", "60px");
    for (int i = 0; i < 3; ++i) (void)f.doc().update(0.016f);
    JAGE_CHECK(bar->style().display != jage::ui::Display::None && bar->style().opacity == 0);
    JAGE_CHECK(content->box().rect.width == 100);  // the full width under the overlay
    jage::ui::PointerEvent wheel{};
    wheel.x = 50;
    wheel.y = 50;
    wheel.wheel_y = -40;
    f.doc().pointer_wheel(wheel);
    for (int i = 0; i < 20; ++i) (void)f.doc().update(0.016f);
    JAGE_CHECK(view.box().scroll_y > 0 && bar->has_class("jage-scroller--active") && bar->style().opacity == 1);
    for (int i = 0; i < 100; ++i) (void)f.doc().update(0.016f);
    JAGE_CHECK(!bar->has_class("jage-scroller--active") && bar->style().opacity == 0);
    // six days of frames later (2^19 s): a float clock no longer moved by a frame and the scroller stayed shown for good
    (void)f.doc().update(524288.0f);
    wheel.wheel_y = 40;
    f.doc().pointer_wheel(wheel);
    for (int i = 0; i < 20; ++i) (void)f.doc().update(0.016f);
    JAGE_CHECK(bar->has_class("jage-scroller--active"));
    for (int i = 0; i < 100; ++i) (void)f.doc().update(0.016f);
    JAGE_CHECK(!bar->has_class("jage-scroller--active") && bar->style().opacity == 0);
}

// The theme's overlay scrollers take no room, so a tall scroll area whose content is as wide as the area has nothing sideways: no
// sideways scroller lies over its bottom pixels to take the click of the row there, and a sideways swipe moves nothing.
JAGE_TEST(shell, a_tall_scroll_area_shows_no_sideways_scroller_and_passes_clicks_at_its_bottom_edge) {
    ShellFixture f("overlay-sideways");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    jage::ui::Element& view = f.doc().root().add(jage::ui::make_element("ScrollView"));
    view.set_name("sideways-probe");
    for (const char* p : {"position: absolute", "left: 0", "top: 0", "width: 100px", "height: 100px"}) { const std::string d(p); view.set_inline_property(d.substr(0, d.find(':')), d.substr(d.find(':') + 2)); }
    jage::ui::Element* content = nullptr;
    jage::ui::Element* vbar = nullptr;
    jage::ui::Element* hbar = nullptr;
    for (const jage::ui::ElementPtr& c : view.children()) { if (c->has_class("jage-scroll__content")) content = c.get(); if (c->has_class("jage-scroller--vertical")) vbar = c.get(); if (c->has_class("jage-scroller--horizontal")) hbar = c.get(); }
    JAGE_CHECK(content != nullptr && vbar != nullptr && hbar != nullptr);
    if (content == nullptr || vbar == nullptr || hbar == nullptr) return;
    std::vector<std::string> clicks;
    for (int i = 0; i < 5; ++i) {
        jage::ui::Element& row = content->add(jage::ui::make_element("Button"));
        row.set_name("row-" + std::to_string(i));
        row.set_inline_property("height", "60px");
        row.on_click = [&clicks](jage::ui::Element& e) { clicks.push_back(e.name()); };
    }
    for (int i = 0; i < 3; ++i) (void)f.doc().update(0.016f);
    JAGE_CHECK(vbar->style().display != jage::ui::Display::None && content->box().rect.width == 100);
    JAGE_CHECK(hbar->style().display == jage::ui::Display::None && !hbar->enabled());
    jage::ui::PointerEvent swipe{};
    swipe.x = 50;
    swipe.y = 50;
    swipe.wheel_x = -400;
    f.doc().pointer_wheel(swipe);
    (void)f.doc().update(0.016f);
    JAGE_CHECK(view.box().scroll_x == 0);
    // 4 px above the area's bottom edge, over the second row (60 to 120 of the content)
    const jage::ui::PointerEvent at{50, 96, jage::ui::PointerButton::Left};
    f.doc().pointer_down(at);
    f.doc().pointer_up(at);
    JAGE_CHECK(clicks.size() == 1 && clicks[0] == "row-1");
}

// The Hierarchy is a list of fixed rows inside its panel's scroll view: only the rows in view have an element, whatever the scene holds.
JAGE_TEST(shell, a_large_hierarchy_has_elements_for_the_rows_in_view_and_every_row_is_reachable_by_scroll) {
    ShellFixture f("tall-hierarchy");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::string first = "row-" + f.s.primary().str();
    constexpr int kEntities = 3000;
    for (int i = 0; i < kEntities; ++i) JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Entity " + std::to_string(i))}})).ok);
    const std::string last = "row-" + f.s.primary().str();
    for (int i = 0; i < 4; ++i) JAGE_CHECK(f.app->frame(0.016f));
    jage::ui::Element* list = f.doc().root().find("hierarchy-list");
    jage::ui::Element* rows = f.doc().root().find("hierarchy-rows");
    JAGE_CHECK(list != nullptr && rows != nullptr);
    if (list == nullptr || rows == nullptr) return;
    // every ScrollView of the editor holds only its content and its two scrollers
    f.doc().root().visit([](const jage::ui::Element& e) {
        if (e.type() != "ScrollView") return;
        for (const jage::ui::ElementPtr& c : e.children()) JAGE_CHECK(c->has_class("jage-scroll__content") || c->has_class("jage-scroller"));
    });
    const jage::ui::Rect panel = f.rect("panel-hierarchy"), view = list->box().world;
    JAGE_CHECK(panel.y + panel.height <= 900.5f && view.y + view.height <= panel.y + panel.height + 0.5f);
    const auto in_view = [&](std::string_view name) {
        const jage::ui::Element* row = f.doc().root().find(name);
        if (row == nullptr) return false;
        const jage::ui::Rect at = row->box().world;
        return at.y >= view.y - 0.5f && at.y + at.height <= view.y + view.height + 0.5f;
    };
    // the scene's head and 3001 rows of 22 points, elements for one view of them; the new primary came into view by itself
    JAGE_CHECK(rows->item_count() == kEntities + 2 && rows->child_count() >= 10 && static_cast<float>(rows->child_count()) <= view.height / 22 + 2);
    JAGE_CHECK(in_view(last) && f.doc().root().find(first) == nullptr);
    std::size_t elements = 0;
    f.doc().root().visit([&](const jage::ui::Element&) { ++elements; });
    JAGE_CHECK(elements < 1500);
    // the wheel reaches the first row and the last one
    jage::ui::PointerEvent wheel{};
    wheel.x = view.x + view.width / 2;
    wheel.y = view.y + view.height / 2;
    wheel.wheel_y = 100000;
    f.doc().pointer_wheel(wheel);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f) && in_view(first) && f.doc().root().find(last) == nullptr);
    wheel.wheel_y = -100000;
    f.doc().pointer_wheel(wheel);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f) && in_view(last) && f.doc().root().find(first) == nullptr);
    // a click on the row above the last selects that one, and its row shows the selection in the next frame
    const jage::ui::Rect at = f.doc().root().find(last)->box().world;
    const jage::ui::PointerEvent click{at.x + 60, at.y - at.height / 2, jage::ui::PointerButton::Left};
    std::string above;
    for (const jage::ui::Element* hit = jage::ui::pick(f.doc().root(), click.x, click.y); hit != nullptr && above.empty(); hit = hit->parent()) if (hit->name().starts_with("row-")) above = hit->name();
    JAGE_CHECK(!above.empty() && above != last);
    f.doc().pointer_down(click);
    f.doc().pointer_up(click);
    JAGE_CHECK(f.app->frame(0.016f) && "row-" + f.s.primary().str() == above);
    const jage::ui::Element* chosen = f.doc().root().find(above);
    JAGE_CHECK(chosen != nullptr && chosen->has_class("jage-row--selected") && in_view(above));
}

// One control metric (JAGE docs/39 section 5.5) on every control: 20 controls, 24 toolbar tier, 28 bars, 22 rows, 12 base type, 11 labels.
JAGE_TEST(shell, the_controls_take_the_design_system_metric_and_icon_buttons_show_tooltips) {
    ShellFixture f("metric");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::string theme = f.app->theme_text();
    for (const char* token : {"--type-s: 12px", "--type-xs: 11px", "--ctl-h: 20px", "--row-h: 22px", "--ctl-h-lg: 24px", "--bar-h: 28px", "--icon: 14px", "--indent: 12px", "--space-1: 2px", "--radius-sm: 3px", "--accent: #4d9fff", "--bg-1: #22262b"}) JAGE_CHECK(theme.find(token) != std::string::npos);
    JAGE_CHECK(close_to(f.rect("toolbar-palette").height, 20));
    JAGE_CHECK(close_to(f.rect("toolbar-undo").width, 20) && close_to(f.rect("toolbar-undo").height, 20));
    JAGE_CHECK(close_to(f.rect("play-toggle").width, 24) && close_to(f.rect("play-toggle").height, 24));
    JAGE_CHECK(close_to(f.rect("tool-move").width, 20) && close_to(f.rect("tool-move").height, 20));
    JAGE_CHECK(close_to(f.rect("tab-viewport").height, 28) && close_to(f.rect("scene-toolbar").height, 28) && close_to(f.rect("inspector-head").height, 28));
    JAGE_CHECK(close_to(f.rect("row-" + f.s.primary().str()).height, 22) && close_to(f.rect("foldout-Transform").height, 28) && close_to(f.rect("field-Transform-position").height, 22, 1));
    const jage::ui::Element* name = f.doc().root().find("row-" + f.s.primary().str())->child(2);
    JAGE_CHECK(name->style().font_size == 12);
    const std::vector<jage::ui::Element*> labels = f.doc().query(".jage-field__label");
    JAGE_CHECK(!labels.empty() && labels[0]->style().font_size == 11);
    // every icon button names its icon and carries a tooltip; one shows after the rest delay, not before
    std::size_t icons = 0;
    f.doc().root().visit([&](const jage::ui::Element& e) { if (e.has_class("jage-icon-btn")) { ++icons; JAGE_CHECK(!e.attribute("icon").empty() && !e.attribute("tooltip").empty()); } });
    JAGE_CHECK(icons >= 15);
    const jage::ui::Rect play = f.rect("play-toggle");
    jage::platform::Event move;
    move.type = jage::platform::EventType::MouseMove; move.x = play.x + play.width / 2; move.y = play.y + play.height / 2;
    f.app->handle_event(move);
    JAGE_CHECK(f.app->frame(0.2f) && f.doc().root().find("tooltip") == nullptr);
    JAGE_CHECK(f.app->frame(0.3f) && f.doc().root().find("tooltip") == nullptr && f.app->frame(0.2f) && f.doc().root().find("tooltip") != nullptr && f.doc().root().find("tooltip")->text().starts_with("Play ("));
    const jage::ui::Rect tip = f.rect("tooltip");
    JAGE_CHECK(tip.y >= play.y + play.height && tip.x + tip.width <= 1440);
}

JAGE_TEST(shell, audition_controls_drive_the_scene_overlay_and_keep_the_editor_awake) {
    ShellFixture f("shell-audition");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto id = j::Value(f.s.primary().str());
    for (const char* type : {"AudioListener", "AudioZone"})
        JAGE_CHECK(f.s.run("component.add", obj({{"id", id}, {"type", j::Value(type)}})).ok);
    JAGE_CHECK(f.app->frame(0.016f));
    const auto click = [&f](const char* name) {
        const auto r = f.rect(name);
        JAGE_CHECK(r.width > 0 && r.height > 0);
        if (r.width <= 0 || r.height <= 0) return;
        for (const auto type : {p::EventType::MouseDown, p::EventType::MouseUp}) {
            p::Event e;
            e.type = type;
            e.x = r.x + r.width / 2;
            e.y = r.y + r.height / 2;
            f.app->handle_event(e);
        }
        JAGE_CHECK(f.app->frame(0.016f));
    };
    click("audio-hear-listener");
    click("audio-toggle-overlay");
    auto* canvas = f.doc().root().find("viewport-canvas");
    JAGE_CHECK(canvas != nullptr && canvas->on_paint);
    jage::ui::DrawList draw;
    if (canvas && canvas->on_paint) canvas->on_paint(*canvas, draw, canvas->box().world);
    JAGE_CHECK(!draw.vertices().empty() && f.app->frame(0.016f));
    const auto running = [&] {
        const auto status = f.s.run("audio.audition");
        return status.ok && status.value.find("running") && status.value.find("running")->as_bool();
    };
    JAGE_CHECK(!f.s.playing() && running() && f.app->idle_wait() == 0);
    std::string shown;
    const auto seen = [&] {
        shown.clear();
        const auto* tags = f.doc().root().find("viewport-zone-tags");
        for (std::size_t i = 0; tags != nullptr && i < tags->child_count(); ++i)
            if (tags->child(i)->has_class("jage-audio-mix")) { shown += " '" + std::string(tags->child(i)->text()) + "'"; if (tags->child(i)->text().starts_with("Zone Hero 1.00")) return true; }
        return false;
    };
    // a loaded machine needs more than one frame until the label is there
    for (const jage::test::HangDeadline wait(20); !seen() && wait.open();) { JAGE_CHECK(f.app->frame(0.016f)); p::sleep_ns(2'000'000); }
    if (!seen()) std::printf("    labels:%s\n", shown.c_str());
    JAGE_CHECK(seen());
    click("audio-end-audition");
    JAGE_CHECK(!running());
}

// An idle editor paints nothing and lets the loop wait; input, a session change, a console entry and a tooltip each paint once.
JAGE_TEST(shell, an_idle_editor_paints_nothing_and_a_change_paints_once) {
    ShellFixture f("idle");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.s.run("window.show", obj({{"panel", j::Value("console")}})).ok);
    f.s.finish_background();  // the open project's look for unfinished files is over
    for (int i = 0; i < 4; ++i) JAGE_CHECK(f.app->frame(0.016f));
    const auto idle_for = [&](int frames) { const std::uint64_t before = f.app->repaints(); for (int i = 0; i < frames; ++i) (void)f.app->frame(0.016f); return f.app->repaints() == before && f.app->idle_wait() > 0; };
    const auto paints_once = [&] { const std::uint64_t before = f.app->repaints(); (void)f.app->frame(0.016f); const bool once = f.app->repaints() == before + 1; return once && idle_for(3); };
    JAGE_CHECK(idle_for(120) && f.app->idle_wait() <= ed::kIdleHeartbeat);
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Second")}})).ok && paints_once());
    f.s.log(jage::core::Severity::Info, "test", "an entry");
    JAGE_CHECK(paints_once());
    // a message from another thread ends the loop's wait at once and paints with the next frame
    std::thread worker([&] { f.s.log(jage::core::Severity::Warning, "test", "from a worker"); });
    worker.join();
    const std::int64_t start = p::monotonic_ns();
    p::wait_events(60.0);
    // a lost wake waits out its 60 s; a pending one returns at once on any host
    jage::test::hang_guard("editor.shell a pending message ends the loop's wait", static_cast<double>(p::monotonic_ns() - start) / 1e9, 30, "s");
    JAGE_CHECK(paints_once());
    // hovering the play button paints each frame of its 0.1 s hover transition, then the loop waits at most the tooltip's delay
    const jage::ui::Rect play = f.rect("play-toggle");
    p::Event move;
    move.type = p::EventType::MouseMove; move.x = play.x + play.width / 2; move.y = play.y + play.height / 2;
    f.app->handle_event(move);
    std::uint64_t before = f.app->repaints();
    int frames = 0;
    do { (void)f.app->frame(0.016f); ++frames; } while (f.doc().has_active_transitions() && frames < 30);
    JAGE_CHECK(frames > 1 && frames < 30 && f.app->repaints() == before + static_cast<std::uint64_t>(frames) && idle_for(3) && f.app->idle_wait() <= static_cast<double>(jage::ui::kTooltipDelay));
    // the tooltip paints once when it shows
    before = f.app->repaints();
    JAGE_CHECK(f.app->frame(0.5f) && f.doc().root().find("tooltip") != nullptr && f.app->repaints() == before + 1 && idle_for(30));
    // play mode paints every frame and never waits
    JAGE_CHECK(f.s.run("play.start").ok && f.app->frame(0.016f));
    const std::uint64_t playing = f.app->repaints();
    for (int i = 0; i < 5; ++i) JAGE_CHECK(f.app->frame(0.016f) && f.app->idle_wait() == 0);
    JAGE_CHECK(f.app->repaints() == playing + 5 && f.s.run("play.stop").ok);
}

// A console message of any length leaves the status bar one line, and a look over the viewport paints without a layout.
// View, Frame Time puts the Scene view's times, rate and scale into a corner of the view, and takes them away again.
JAGE_TEST(shell, the_frame_time_display_stands_in_the_scene_view_while_it_is_switched_on) {
    ShellFixture f("times");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.s.run("view.frame_time", obj({{"show", j::Value(false)}})).ok && f.app->frame(0.016f) && f.app->frame(0.016f) && f.doc().root().find("viewport-frame-time") == nullptr);
    const ed::CommandResult shown = f.s.run("view.frame_time", obj({{"toggle", j::Value(true)}}));
    JAGE_CHECK(shown.ok && shown.value.find("show")->as_bool() && shown.value.find("gpu_ms") != nullptr && f.app->frame(0.016f) && f.app->frame(0.016f));
    const jage::ui::Element* times = f.doc().root().find("viewport-frame-time");
    JAGE_CHECK(times != nullptr && times->text().find(" ms GPU  ") != std::string::npos && times->text().find(" ms CPU  ") != std::string::npos && times->text().ends_with("%"));
    std::string error;
    JAGE_CHECK(f.s.save_preferences(error) && f.s.load_preferences() && f.s.view_frame_time);
    JAGE_CHECK(f.s.run("view.frame_time", obj({{"show", j::Value(false)}})).ok && f.app->frame(0.016f) && f.app->frame(0.016f) && f.doc().root().find("viewport-frame-time") == nullptr);
    JAGE_CHECK(f.s.save_preferences(error));  // as the other tests find them
}

std::string crash_report_of(std::string_view role, std::string_view command, std::uint64_t time) {
    return "jage-crash 2\nrole " + std::string(role) + "\ncommand " + std::string(command) + "\nbuild -\nengine 0.9.1\nplatform macos-arm64\nproject Moon Base\nprocess 41 1700000000000\ntime " +
           std::to_string(time) + "\nreason unknown\nmemory 4096 8192\nlog-left-out 0\nend\n";
}

JAGE_TEST(shell, a_crash_of_an_earlier_run_is_named_once_across_the_top_and_by_the_window_that_drew_it) {
    ShellFixture f("crashnotice");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const jage::test::TempDir dir("crash-notice");
    constexpr std::uint64_t noon = 1'798'113'600;  // 24 December 2026, 12:00 UTC
    const std::string command = dir.child("20261224T110000Z-command-7.new.txt"), newest = dir.child("20261224T120000Z-editor-41");
    JAGE_CHECK(p::write_text(command, crash_report_of("command", "build", noon - 3600)));
    f.app->look_for_crashes(dir.path());
    JAGE_CHECK(f.app->frame(0.016f));
    const auto text = [&] {
        const jage::ui::Element* line = f.doc().root().find("crash-notice-text");
        return line != nullptr ? line->text() : std::string();
    };
    JAGE_CHECK(text().starts_with("jage build ended unexpectedly on 24 December, ") && text().ends_with(":00. A record of it is on this computer."));
    JAGE_CHECK(!p::exists(command) && p::exists(dir.child("20261224T110000Z-command-7.txt")));

    // the editor's own end goes before a command's, and nothing is named before a window has drawn it
    JAGE_CHECK(p::write_text(dir.child("20261223T080000Z-editor-40.new.txt"), crash_report_of("editor", "-", noon - 86400)) && p::write_text(newest + ".new.txt", crash_report_of("editor", "-", noon)));
    JAGE_CHECK(p::write_text(dir.child("20261224T130000Z-command-8.new.txt"), crash_report_of("command", "build", noon + 3600)) && p::write_text(dir.child("20261224T140000Z-editor-42.new.txt"), "cut"));
    ed::CrashNotice other;
    other.look(dir.path());
    f.app->look_for_crashes(dir.path());
    JAGE_CHECK(other.shown() && p::exists(newest + ".new.txt") && f.app->frame(0.016f) && f.app->frame(0.016f));
    JAGE_CHECK(text().starts_with("JAGE closed unexpectedly 2 times, the last on 24 December, ") && text().ends_with(". A record of each is on this computer."));
    JAGE_CHECK(p::exists(newest + ".txt") && !p::exists(newest + ".new.txt"));
    JAGE_CHECK(!other.drawn() && !other.shown());  // two windows at once: one names it
    const jage::ui::Rect line = f.rect("crash-notice"), toolbar = f.rect("toolbar");
    JAGE_CHECK(line.height > 20 && line.height < 40 && line.width > 1400 && line.y < toolbar.y && toolbar.y >= line.y + line.height - 1);
    const jage::ui::Element* show = f.doc().root().find("crash-notice-show");
    JAGE_CHECK(show != nullptr && show->text().starts_with("Show in "));
    jage::ui::Element* dismiss = f.doc().root().find("crash-notice-dismiss");
    JAGE_CHECK(dismiss != nullptr);
    if (dismiss == nullptr) return;
    dismiss->on_click(*dismiss);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f) && text().empty() && f.rect("crash-notice").width < 0);
    f.app->look_for_crashes(dir.path());
    JAGE_CHECK(f.app->frame(0.016f) && text().empty());
#if !defined(_WIN32)
    // a folder that takes no change: the line is drawn all the same
    const std::string kept = dir.child("kept"), report = p::join(kept, "20261224T150000Z-editor-43.new.txt");
    JAGE_CHECK(p::create_directories(kept) && p::write_text(report, crash_report_of("editor", "-", noon)) && ::chmod(kept.c_str(), 0500) == 0);
    f.app->look_for_crashes(kept);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f) && text().starts_with("JAGE closed unexpectedly on 24 December, "));
    JAGE_CHECK(::chmod(kept.c_str(), 0700) == 0);
#endif
}

// the names come from the symbols of every library of the engine: with a frame loop beside the frames
JAGE_TEST(shell, a_crash_report_is_read_beside_the_frames) {
    ShellFixture f("crashshow");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const jage::test::TempDir dir("crash-show");
    std::string before;
    const bool had = p::get_env("JAGE_USER_DATA_DIR", before);
    JAGE_CHECK(p::set_env("JAGE_USER_DATA_DIR", dir.path()));
    std::vector<std::string> folders;
    std::string error;
    JAGE_CHECK(p::crash_folders("", folders, error) && folders.size() == 1);
    const std::string folder = folders.empty() ? std::string() : folders.front();
    JAGE_CHECK(folder.starts_with(dir.path()) && p::create_directories(folder) && p::write_text(p::join(folder, "20261224T120000Z-editor-41.txt"), crash_report_of("editor", "-", 1'798'113'600)));
    const bool loop = std::exchange(f.s.frame_loop, true);
    ed::CommandResult r = f.s.run("crash.show");
    JAGE_CHECK(r.ok && r.later != nullptr && f.s.background_running("crash-names"));
    f.s.finish_background_job("crash-names");
    const auto later = std::exchange(r.later, nullptr);
    JAGE_CHECK(later != nullptr && later(f.s, r) && r.ok && r.value.find("project") != nullptr && r.value.find("project")->as_string() == "Moon Base");
    f.s.frame_loop = false;
    r = f.s.run("crash.show");
    JAGE_CHECK(r.ok && r.later == nullptr && r.value.find("project") != nullptr);
    f.s.frame_loop = loop;
    JAGE_CHECK(had ? p::set_env("JAGE_USER_DATA_DIR", before) : p::unset_env("JAGE_USER_DATA_DIR"));
}

namespace {
struct { bool on = false; std::string says; } g_hinting;
}  // namespace
JAGE_EDITOR_VIEW_TOOL(.id = "test.hint", .title = "Test Hint", .offered = [](const ed::Session&) { return g_hinting.on; }, .hint = [](const ed::Session&) { return g_hinting.says; });

JAGE_TEST(shell, the_status_bar_says_what_the_hand_does_with_the_chosen_view_tool) {
    ShellFixture f("fluid");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    g_hinting = {true, "Paint: drag over the object"};
    const auto said = [&] { JAGE_CHECK(f.app->frame(0.016f)); const jage::ui::Element* const e = f.doc().root().find("status-text"); return e != nullptr ? e->text() : std::string(); };
    for (int i = 0; i < 20 && said() != "ready"; ++i) JAGE_CHECK(f.app->frame(1.0f));
    JAGE_CHECK(said() == "ready");
    JAGE_CHECK(f.s.run("tool.scene", j::Value(j::Object{{"tool", j::Value("test.hint")}})).ok && said() == g_hinting.says);
    g_hinting.says = "Erase: drag over the object";
    JAGE_CHECK(said() == g_hinting.says);
    f.s.log(jage::core::Severity::Warning, "test", "a warning");
    JAGE_CHECK(said() == "a warning");
    f.s.clear_console();
    JAGE_CHECK(f.s.run("tool.move").ok && said() == "ready");
    g_hinting = {};
}

JAGE_TEST(shell, the_status_bar_is_one_cut_line_and_a_look_over_the_viewport_lays_out_nothing) {
    ShellFixture f("fluid");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    std::string message = "assets of the play scene:";
    for (int i = 0; i < 1500; ++i) message += " B_Tree_" + std::to_string(100000000 + i) + ": material asset missing or unreadable;";
    f.s.log(jage::core::Severity::Warning, "game", message);
    JAGE_CHECK(f.s.run("window.reset-layout").ok && f.app->frame(0.016f) && f.app->frame(0.016f));
    const jage::ui::Element* status = f.doc().root().find("status-text");
    JAGE_CHECK(status != nullptr);
    if (status == nullptr) return;
    // a list is summed up, a long line is cut, and either way the bar stays one line
    JAGE_CHECK(status->text() == "assets of the play scene: 1500 objects: material asset missing or unreadable");
    JAGE_CHECK(f.rect("status").height <= 30 && f.rect("dock-root").height > 780);
    f.s.log(jage::core::Severity::Info, "test", std::string(4000, 'm') + "\nsecond line");
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    status = f.doc().root().find("status-text");
    JAGE_CHECK(status != nullptr && status->text().size() == 163 && status->text().starts_with("mmmm") && status->text().ends_with("\xE2\x80\xA6"));
    JAGE_CHECK(f.rect("status").height <= 30 && f.rect("dock-root").height > 780);
    // a click on it opens the Console at that entry: its row is in view and its whole text stands in the detail
    const jage::ui::Rect bar = status->box().world;
    const jage::ui::PointerEvent press{bar.x + 20, bar.y + bar.height / 2, jage::ui::PointerButton::Left};
    f.doc().pointer_down(press);
    f.doc().pointer_up(press);
    for (int i = 0; i < 3; ++i) JAGE_CHECK(f.app->frame(0.016f));
    const jage::ui::Element* detail = f.doc().root().find("console-detail-text");
    JAGE_CHECK(detail != nullptr && detail->text().size() > 4000 && detail->text().ends_with("second line"));
    const jage::ui::Element* chosen = f.doc().root().find("console-entry-" + std::to_string(f.s.console().back().sequence));
    JAGE_CHECK(chosen != nullptr && chosen->has_class("jage-row--selected"));
    // the right button over the scene turns the camera: the window paints, no layout runs
    const jage::ui::Rect canvas = f.rect("viewport-canvas");
    p::Event e;
    e.type = p::EventType::MouseMove; e.x = canvas.x + canvas.width / 2; e.y = canvas.y + canvas.height / 2;
    f.app->handle_event(e);
    e.type = p::EventType::MouseDown; e.button = p::MouseButton::Right;
    f.app->handle_event(e);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(f.app->frame(0.016f));
    const float yaw = f.s.camera.yaw;
    const std::uint64_t paints = f.app->repaints();
    jage::core::reset();
    e.type = p::EventType::MouseMove; e.x += 24;
    f.app->handle_event(e);
    JAGE_CHECK(f.app->frame(0.016f) && f.s.camera.yaw != yaw && f.app->repaints() == paints + 1);
    std::size_t layouts = 0;
    for (const auto profile_snapshot = jage::core::capture(); const jage::core::Zone& z : profile_snapshot.zones) if (z.name == "ui.layout") ++layouts;
    JAGE_CHECK(layouts == 0);
    // a session change rebuilds the panels while the button is down: its release still ends the fly
    JAGE_CHECK(ed::scene_view(f.s).fly.active && f.s.run("entity.create", obj({{"name", j::Value("While Flying")}})).ok && f.app->frame(0.016f));
    e.type = p::EventType::MouseUp;
    f.app->handle_event(e);
    JAGE_CHECK(!ed::scene_view(f.s).fly.active && f.app->frame(0.016f));
}

// What a person holds in a panel outlives the panel's rebuild at a session change: the field typed into, a dragged slider, a scrolled list.
JAGE_TEST(shell, typing_a_slider_drag_and_a_scroll_position_outlive_the_rebuild_of_their_panel) {
    ShellFixture f("held");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::string hero = f.s.primary().str();
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(hero)}, {"type", j::Value("EveryKind")}})).ok);
    for (int i = 0; i < 60; ++i) JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Item " + std::to_string(i))}})).ok);
    JAGE_CHECK(f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(hero)})}, {"primary", j::Value(hero)}})).ok);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(f.app->frame(0.016f));
    const auto press = [&](p::EventType type, float x, float y) {
        p::Event e;
        e.type = type; e.x = x; e.y = y; e.button = p::MouseButton::Left;
        f.app->handle_event(e);
    };
    // the Hierarchy scrolled by the wheel stays where it is over an edit of the scene
    jage::ui::Element* list = f.doc().root().find("hierarchy-list");
    JAGE_CHECK(list != nullptr);
    if (list == nullptr) return;
    const jage::ui::Rect view = list->box().world;
    jage::ui::PointerEvent wheel{};
    wheel.x = view.x + view.width / 2; wheel.y = view.y + view.height / 2; wheel.wheel_y = -200;
    f.doc().pointer_wheel(wheel);
    JAGE_CHECK(f.app->frame(0.016f));
    const float scrolled = f.doc().root().find("hierarchy-list")->box().scroll_y;
    JAGE_CHECK(scrolled > 100);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(hero)}, {"type", j::Value("EveryKind")}, {"field", j::Value("count")}, {"value", j::Value(std::int64_t{4})}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f) && close_to(f.doc().root().find("hierarchy-list")->box().scroll_y, scrolled));
    // a slider of the Inspector dragged on: each step is an edit that builds the panel again, and the drag goes on to its release
    const auto ratio = [&] { return f.s.active()->doc->find(f.s.primary())->components.at("EveryKind").find("ratio")->as_double(); };
    const auto slider_rect = [&] {
        jage::ui::Element* row = f.doc().root().find("field-EveryKind-ratio");
        jage::ui::Rect r{-1, -1, -1, -1};
        if (row != nullptr) row->visit([&](jage::ui::Element& e) { if (e.type() == "Slider") r = e.box().world; });
        return r;
    };
    const jage::ui::Rect bar = slider_rect();
    JAGE_CHECK(bar.width > 20);
    if (bar.width <= 20) return;
    const float y = bar.y + bar.height / 2;
    press(p::EventType::MouseMove, bar.x + bar.width * 0.2f, y);
    press(p::EventType::MouseDown, bar.x + bar.width * 0.2f, y);
    JAGE_CHECK(f.app->frame(0.016f));
    press(p::EventType::MouseMove, bar.x + bar.width * 0.5f, y);
    JAGE_CHECK(f.app->frame(0.016f) && ratio() > 0.4 && ratio() < 0.6);
    press(p::EventType::MouseMove, bar.x + bar.width * 0.8f, y);
    JAGE_CHECK(f.app->frame(0.016f) && ratio() > 0.7 && ratio() < 0.9);
    press(p::EventType::MouseUp, bar.x + bar.width * 0.8f, y);
    JAGE_CHECK(f.app->frame(0.016f));
    const double left = ratio();
    press(p::EventType::MouseMove, bar.x + bar.width * 0.3f, y);
    JAGE_CHECK(f.app->frame(0.016f) && ratio() == left);
    // two letters typed into the Hierarchy's search: the first one builds the panel again, the field keeps the focus and the caret
    const jage::ui::Rect search = f.rect("hierarchy-search");
    press(p::EventType::MouseDown, search.x + search.width / 2, search.y + search.height / 2);
    press(p::EventType::MouseUp, search.x + search.width / 2, search.y + search.height / 2);
    JAGE_CHECK(f.app->frame(0.016f));
    for (const char letter : {'H', 'e'}) {
        p::Event text;
        text.type = p::EventType::Text; text.codepoint = static_cast<std::uint32_t>(letter);
        f.app->handle_event(text);
        JAGE_CHECK(f.app->frame(0.016f));
    }
    const jage::ui::Element* field = f.doc().root().find("hierarchy-search");
    JAGE_CHECK(field != nullptr && field->text() == "He" && f.doc().focused() == field && field->caret() == 2);
    const jage::ui::Element* rows = f.doc().root().find("hierarchy-rows");
    JAGE_CHECK(rows != nullptr && rows->item_count() == 2 && f.doc().root().find("row-" + hero) != nullptr);
}

// The play, pause and step group sits at the window's centre whatever the sides hold, and follows play mode.
JAGE_TEST(shell, profiler_gpu_and_memory_for_a_recorded_frame) {
    ShellFixture f("profiler");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    f.app->set_size(1600,992);
    using Kind = jage::core::TraceKind;
    p::Recording capture;
    capture.result = p::RecordingEnd::Complete;
    const auto event = [&](Kind kind, const char* name, const char* area, int begin, int end, std::int64_t value = 0) {
        jage::core::TracePacket sample;
        sample.kind = kind;
        sample.start = begin*1'000'000LL;
        sample.end = end*1'000'000LL;
        sample.value = value;
        std::snprintf(sample.name,sizeof(sample.name),"%s",name);
        std::snprintf(sample.area,sizeof(sample.area),"%s",area);
        capture.rows.push_back(sample);
    };
    event(Kind::Heartbeat,"Play pressed","Window",0,0);
    event(Kind::Step,"Make the play world","Scene",0,110);
    event(Kind::Zone,"editor.frame","editor",0,280);
    event(Kind::Step,"Game view and textures","Rendering",110,230);
    event(Kind::Log,"Textures bound","Rendering",178,178);
    event(Kind::Step,"First picture","Rendering",230,280);
    event(Kind::Gpu,"Depth","GPU",230,240);
    event(Kind::Gpu,"Lighting","GPU",241,270);
    event(Kind::Gpu,"Present","GPU",271,278);
    event(Kind::Frame,"Frame","frame",280,280);
    event(Kind::Heartbeat,"First picture","Window",280,280,1);
    for (const int ms : {0,70,140,210,280}) {
        event(Kind::Memory,"Resident","",ms,ms,(280+ms)*1048576LL);
        event(Kind::Memory,"Process footprint","Total",ms,ms,(280+ms)*1048576LL);
        event(Kind::Memory,"Textures GPU","Detail",ms,ms,(128+ms)*1048576LL);
        event(Kind::Memory,"Device total (named)","Pool",ms,ms,(128+ms)*1048576LL);
        event(Kind::Memory,"World and objects","Pool",ms,ms,72*1048576LL);
    }
    const auto file = f.root_dir.child("frame.jprof");
    JAGE_CHECK(p::save_recording(file,capture));
    JAGE_CHECK(f.s.run("profiler.recording",obj({{"action","open"},{"path",file}})).ok);
    JAGE_CHECK(f.s.background_running("profiler-open"));
    JAGE_CHECK(f.app->show_panel("profiler"));
    JAGE_CHECK(f.app->maximise_panel("profiler"));
    const jage::test::HangDeadline wait;
    bool loaded = false;
    do {
        JAGE_CHECK(f.app->frame(.016f));
        const auto* summary = f.doc().root().find("profiler-summary");
        loaded = summary && summary->text() == "frame.jprof";
    } while (!loaded && wait.open());
    JAGE_CHECK(loaded);
    if (!loaded) return;
    for (int i=0;i<3;++i) JAGE_CHECK(f.app->frame(.016f));
    auto* canvas = f.doc().root().find("profiler-canvas");
    JAGE_CHECK(canvas && canvas->box().world.height > 400);
    if (!canvas || !jage::test::require_native_backend("profiler timeline")) return;
    if (f.app->device()->capabilities().backend != jage::rhi::Backend::Metal) return;
    std::vector<std::uint8_t> window, pixels, reference;
    std::string error;
    const auto rect = canvas->box().world;
    JAGE_CHECK(f.app->screenshot(window,error));
    const auto shown = [&](const char* name) { const auto* e = f.doc().root().find(name); return e ? e->box().world : jage::ui::Rect{}; };
    JAGE_CHECK(shown("profiler-filter").width > 0);
    canvas = f.doc().root().find("profiler-canvas");
    JAGE_CHECK(canvas != nullptr);
    if (canvas == nullptr) return;
    for (const auto* action : {"down","up"})
        canvas->on_pointer(*canvas,{action,rect.x+30,rect.y+47+8*55+55,1});
    for (int i=0;i<3;++i) JAGE_CHECK(f.app->frame(.016f));
    JAGE_CHECK(f.app->screenshot(window,error));
    JAGE_CHECK(f.app->frame(.016f));
    // a job that ends builds the panel again: the same frame shows its controls where they stood
    for (int i=0;i<2;++i) {
        const auto button = shown("profiler-log"), filter = shown("profiler-filter");
        JAGE_CHECK(button.width > 0 && filter.width > 0 && button.y > filter.y);
        JAGE_CHECK(f.s.start_background("test.ends","",[] {},[](ed::Session&) {},error));
        f.s.finish_background_job("test.ends");
        JAGE_CHECK(f.app->frame(.016f));
    }
    JAGE_CHECK(f.app->screenshot(window,error));
    const auto x = static_cast<std::size_t>(std::max(0.f,rect.x));
    const auto y = static_cast<std::size_t>(std::max(0.f,rect.y));
    const auto w = static_cast<std::size_t>(std::max(0.f,rect.width));
    const auto h = static_cast<std::size_t>(std::max(0.f,rect.height));
    std::printf("    Profiler canvas %zu x %zu\n",w,h);
    JAGE_CHECK(x+w <= 1600 && y+h <= 992 && window.size() == 1600*992*4);
    if (x+w > 1600 || y+h > 992 || window.size() != 1600*992*4) return;
    for (auto line=y;line<y+h;++line) {
        const auto first = window.begin()+static_cast<std::ptrdiff_t>((line*1600+x)*4);
        pixels.insert(pixels.end(),first,first+static_cast<std::ptrdiff_t>(w*4));
    }
    std::string destination;
    if (p::get_env("JAGE_PROFILER_SCREENSHOT",destination) && !destination.empty()) {
        jage::assets::Image image;
        image.width = f.app->main_window().width;
        image.height = f.app->main_window().height;
        image.pixels = std::move(window);
        JAGE_CHECK(p::write_file(destination,jage::assets::encode_png(image)));
    }
    const std::string expected = std::string(JAGE_EDITOR_REFS)+"/profiler.rgba";
    if (jage::test::load_reference(expected,pixels,reference,true))
        JAGE_CHECK(jage::rhi::compare_reference(pixels,reference,3) == 0);
    const auto loaded_capture = f.s.profiler_capture;
    JAGE_CHECK(loaded_capture != nullptr);
    for (const auto* action : {"select","fit"}) {
        JAGE_CHECK(f.s.run("profiler.recording",obj({{"action",action}})).ok);
        JAGE_CHECK(!f.s.background_running("profiler-open") && f.s.profiler_capture == loaded_capture);
    }
}

JAGE_TEST(shell, the_profilers_memory_areas_name_every_owner_and_add_up_to_the_devices_total) {
    constexpr std::uint64_t kMiB = 1u << 20;
    using Kind = jage::core::MemoryKind;
    jage::core::MemoryReport r;
    r.footprint = 900 * kMiB;
    r.device_memory_model = jage::core::DeviceMemoryModel::UnifiedFootprint;
    for (std::uint64_t i = 0; i < 20; ++i) {
        r.rows.push_back({"target-" + std::to_string(i), "rhi", "", Kind::Device, (i + 1) * kMiB, 1, false, 0, i % 2 == 0});
        r.device_allocated += (i + 1) * kMiB;
    }
    r.rows.push_back({"target-19", "rhi", "", Kind::Device, 4 * kMiB, 1, true, 0, false});
    r.rows.push_back({"device (not named)", "", "", Kind::Device, 6 * kMiB, 1, false, 0, false});
    r.device_allocated += 10 * kMiB;
    r.rows.push_back({"asset-index", "assets", "", Kind::Heap, 400 * kMiB, 1, false, 0, false});
    r.rows.push_back({"heap (not named)", "", "", Kind::Heap, 50 * kMiB, 1, false, 0, false});
    std::map<std::string, std::uint64_t> areas;
    std::uint64_t device = 0;
    for (const auto& [area, bytes] : ed::profile_memory_areas(r)) {
        JAGE_CHECK(!areas.contains(area));
        areas[area] = bytes;
        if (area.starts_with("GPU")) device += bytes;
    }
    JAGE_CHECK(device == r.device_allocated && areas["GPU buffer: target-19"] == 24 * kMiB && areas["GPU texture: target-18"] == 19 * kMiB);
    JAGE_CHECK(areas["GPU: other textures"] == 4 * kMiB && areas["GPU: other buffers"] == 6 * kMiB && areas["GPU: named by no resource"] == 6 * kMiB);
    JAGE_CHECK(areas["Asset index"] == 400 * kMiB && areas["Not named yet"] == 50 * kMiB && ed::profile_memory_total(r) == 900 * kMiB);
    r.device_memory_model = jage::core::DeviceMemoryModel::SeparateDeviceMemory;
    JAGE_CHECK(ed::profile_memory_total(r) == 900 * kMiB + r.device_allocated);
    for (const jage::core::MemoryPool& pool : jage::core::memory_pools())
        JAGE_CHECK(ed::profile_memory_area({std::string(pool.name), std::string(pool.subsystem), "", pool.kind, 1, 1, false, 0, false}) != "Not named yet");
}

JAGE_TEST(shell, freed_memory_the_system_keeps_takes_nothing_from_the_profilers_other_areas) {
    constexpr std::uint64_t kMiB = 1u << 20;
    using Kind = jage::core::MemoryKind;
    jage::core::MemoryReport r;
    r.footprint = 900 * kMiB;
    r.device_memory_model = jage::core::DeviceMemoryModel::UnifiedFootprint;
    r.device_allocated = 200 * kMiB;
    r.rows = {{"heap-kept", "platform", "", Kind::Kept, 2000 * kMiB, 1, false, 0, false}, {"scene", "rhi", "", Kind::Device, 200 * kMiB, 1, false, 0, true},
              {"asset-index", "assets", "", Kind::Heap, 100 * kMiB, 1, false, 0, false}, {"physics-blocks", "physics", "", Kind::Heap, 50 * kMiB, 1, false, 0, false},
              {"terrain-tiles", "terrain", "", Kind::Heap, 40 * kMiB, 1, false, 0, false}, {"mesh-geometry", "renderer", "", Kind::Heap, 30 * kMiB, 1, false, 0, false},
              {"packs-mapped", "build", "", Kind::Mapped, 700 * kMiB, 1, false, 0, false}, {"heap (not named)", "", "", Kind::Heap, 60 * kMiB, 1, false, 0, false}};
    ed::ProfileAreas pools;
    for (const auto& [area, bytes] : ed::profile_memory_areas(r)) pools[area] = static_cast<std::int64_t>(bytes);
    const auto mib = [](const ed::ProfileAreas& areas, const char* area) { const auto it = areas.find(area); return it != areas.end() ? it->second / static_cast<std::int64_t>(kMiB) : -1; };
    // a footprint above what has a name, and one below it (paged out): every owner keeps its own figure
    for (const std::int64_t footprint : {900, 300}) {
        const ed::ProfileAreas shown = ed::profile_memory_divided(pools, footprint * static_cast<std::int64_t>(kMiB));
        JAGE_CHECK(mib(shown, "GPU texture: scene") == 200 && mib(shown, "Physics") == 50 && mib(shown, "Terrain") == 40 && mib(shown, "Meshes in memory") == 30 && mib(shown, "Asset index") == 100);
        JAGE_CHECK(mib(shown, "Freed, kept by the system") == -1 && mib(shown, "Mapped files") == -1);
        JAGE_CHECK(mib(shown, "Not named yet") == (footprint == 900 ? 480 : 60));
    }
}

JAGE_TEST(shell, a_device_resource_among_the_largest_at_one_end_only_shows_no_growth) {
    const ed::ProfileAreas before{{"GPU texture: atlas", 100}, {"GPU texture: smoke", 60}, {"GPU: other textures", 50}, {"GPU buffer: store", 10}, {"Physics", 5}};
    const ed::ProfileAreas after{{"GPU texture: atlas", 120}, {"GPU texture: clouds", 70}, {"GPU: other textures", 90}, {"GPU buffer: store", 10}, {"GPU buffer: bones", 8}, {"Terrain", 7}};
    std::map<std::string, std::optional<std::int64_t>> change;
    std::int64_t sum = 0;
    for (const ed::ProfileAreaRow& row : ed::profile_memory_changes(before, after)) {
        change[row.area] = row.change;
        sum += row.change.value_or(0);
    }
    JAGE_CHECK(change.at("GPU texture: atlas") == 20 && change.contains("GPU texture: clouds") && !change.at("GPU texture: clouds"));
    // smoke went into the rest and clouds came out of it: 90 + 70 against 50 + 60
    JAGE_CHECK(!change.contains("GPU texture: smoke") && change.at("GPU: other textures") == 50);
    // no buffer stood in a rest: the new one is growth, and so is an area that was not there
    JAGE_CHECK(change.at("GPU buffer: bones") == 8 && change.at("GPU buffer: store") == 0 && change.at("Terrain") == 7 && change.at("Physics") == -5);
    JAGE_CHECK(sum == (120 + 70 + 90 + 10 + 8 + 7) - (100 + 60 + 50 + 10 + 5));
}

JAGE_TEST(shell, a_hidden_game_ends_the_play_recording_without_a_picture) {
    ShellFixture f("profiler-hidden");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    auto& recorder = p::play_recorder();
    for (const jage::test::HangDeadline wait; recorder.busy() && wait.open();) p::sleep_ns(1'000'000);
    f.s.record_play_starts = true;
    JAGE_CHECK(f.s.run("game.configure", obj({{"show_on_play", j::Value(false)}})).ok);
    JAGE_CHECK(f.s.run("window.close", obj({{"panel", j::Value("game")}})).ok);
    JAGE_CHECK(f.app->frame(.016f));
    const auto renders = ed::game_view(f.s).stats().renders;
    JAGE_CHECK(f.s.run("play.start", obj({{"compile", false}})).ok);
    for (const jage::test::HangDeadline wait; !f.s.play_frames() && wait.open();)
        JAGE_CHECK(f.app->frame(.016f));
    for (int i = 0; i < 16; ++i) JAGE_CHECK(f.app->frame(.016f));
    JAGE_CHECK(f.s.playing() && f.s.play_frames() && ed::game_view(f.s).stats().renders == renders);
    JAGE_CHECK(!f.s.awaiting_profile_picture());
    for (const jage::test::HangDeadline wait(12.0); recorder.busy() && wait.open();) p::sleep_ns(1'000'000);
    JAGE_CHECK(!recorder.busy() && recorder.result() == p::RecordingEnd::Complete);
    p::Recording data;
    std::string error;
    JAGE_CHECK(!recorder.busy() && p::read_recording(recorder.path(), data, error) && !data.first_picture);
    f.s.stop();
}

JAGE_TEST(shell, profiler_stops_at_project_and_script_boundaries_and_remembers_auto) {
    ShellFixture f("profiler-boundaries");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    auto& recorder = p::play_recorder();
    std::string error;
    f.s.record_play_starts = false;
    JAGE_CHECK(f.s.save_preferences(error));
    f.s.record_play_starts = true;
    JAGE_CHECK(f.s.load_preferences() && !f.s.record_play_starts);
    JAGE_CHECK(recorder.start_script(f.root));
    f.s.stop();
    for (const jage::test::HangDeadline wait; recorder.busy() && wait.open();) p::sleep_ns(1'000'000);
    JAGE_CHECK(!recorder.busy() && recorder.result() == p::RecordingEnd::Complete);
    JAGE_CHECK(recorder.start(f.root,false));
    f.s.stop();
    JAGE_CHECK(recorder.busy());
    f.s.close_project();
    for (const jage::test::HangDeadline wait; recorder.busy() && wait.open();) p::sleep_ns(1'000'000);
    JAGE_CHECK(!recorder.busy() && recorder.result() == p::RecordingEnd::Complete);
    JAGE_CHECK(f.s.open_project(f.root,error) && !f.s.record_play_starts);
    f.s.record_play_starts = true;
    f.s.note_play_pressed();
    JAGE_CHECK(recorder.recording_play());
    f.s.close_project();
    for (const jage::test::HangDeadline wait; recorder.busy() && wait.open();) p::sleep_ns(1'000'000);
    JAGE_CHECK(!recorder.busy() && recorder.result() == p::RecordingEnd::Cancelled);
    JAGE_CHECK(f.s.open_project(f.root,error));
    JAGE_CHECK(recorder.start(f.root,true));
    recorder.end_start();
    f.s.shutdown();
    for (const jage::test::HangDeadline wait; recorder.busy() && wait.open();) p::sleep_ns(1'000'000);
    JAGE_CHECK(!recorder.busy() && recorder.result() == p::RecordingEnd::Complete);
}

JAGE_TEST(shell, profiler_measures_the_same_play_with_and_without_recording) {
    ShellFixture f("profiler-cost");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const bool picture = jage::test::require_native_backend("the first Game View picture and its time in the Play recording");
    auto& recorder = p::play_recorder();
    if (recorder.busy()) recorder.finish();
    for (const jage::test::HangDeadline drain; recorder.busy() && drain.open();) p::sleep_ns(1'000'000);
    JAGE_CHECK(!recorder.busy());
    for (int run = 0; run <= 20; ++run) {
        const bool record = run > 0 && run % 2 == 0;
        f.s.record_play_starts = record;
        const auto renders = ed::game_view(f.s).stats().renders;
        const auto start = p::monotonic_ns();
        JAGE_CHECK(f.s.run("play.start",obj({{"compile",false}})).ok);
        const jage::test::HangDeadline wait;
        const auto started = [&] { return f.s.play_frames() > 0 && (!picture || ed::game_view(f.s).stats().renders != renders); };
        while ((f.s.play_ready() || (f.s.playing() && !started())) && wait.open()) JAGE_CHECK(f.app->frame(.016f));
        const auto duration = p::monotonic_ns()-start;
        JAGE_CHECK(f.s.playing() && f.s.play_frames() > 0);
        if (picture) JAGE_CHECK(ed::game_view(f.s).stats().renders > renders);
        std::printf("    Play recording %s: %lld ns\n",record ? "on" : "off",static_cast<long long>(duration));
        if (record) {
            JAGE_CHECK(recorder.recording_play() && recorder.path().starts_with(f.s.project_folder()));
            recorder.finish();
            while (recorder.busy() && wait.open()) p::sleep_ns(1'000'000);
            p::Recording data;
            std::string error;
            JAGE_CHECK(!recorder.busy() && p::read_recording(recorder.path(),data,error));
            JAGE_CHECK(data.result == p::RecordingEnd::Complete);
            if (picture) JAGE_CHECK(data.first_picture > 0);
        }
        f.s.stop();
        JAGE_CHECK(!f.s.playing() && f.app->frame(.016f));
    }
}

JAGE_TEST(shell, the_play_toolbar_is_centred_and_follows_play_mode) {
    ShellFixture f("toolbar");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    for (const std::uint32_t width : {1440u, 1000u}) {
        f.app->set_size(width, 700);
        JAGE_CHECK(f.app->frame(0.016f));
        const jage::ui::Rect c = f.rect("toolbar-center");
        JAGE_CHECK(close_to(c.x + c.width / 2, static_cast<float>(width) / 2));
        JAGE_CHECK(f.rect("play-toggle").x < f.rect("play-from-view").x && f.rect("play-from-view").x < f.rect("play-pause").x && f.rect("play-pause").x < f.rect("play-step").x);
    }
    jage::ui::Element* pause = f.doc().root().find("play-pause");
    JAGE_CHECK(pause != nullptr && !pause->enabled() && !f.doc().root().find("play-step")->enabled() && f.doc().root().find("play-toggle")->attribute("tooltip").starts_with("Play ("));
    // clicking play runs play.start; the toolbar follows with the playing state, pause and step on
    jage::ui::Element* play = f.doc().root().find("play-toggle");
    play->on_click(*play);
    JAGE_CHECK(f.s.playing() && f.app->frame(0.016f));
    JAGE_CHECK(f.doc().root().find("play-toggle")->has_class("jage-seg--playing") && f.doc().root().find("play-pause")->enabled() && f.doc().root().find("play-toggle")->attribute("tooltip").starts_with("Stop ("));
    jage::ui::Element* p2 = f.doc().root().find("play-pause");
    p2->on_click(*p2);
    JAGE_CHECK(f.s.paused() && f.app->frame(0.016f) && f.doc().root().find("play-pause")->has_class("jage-seg--on"));
    JAGE_CHECK(!f.doc().root().find("play-from-view")->enabled());
    JAGE_CHECK(f.s.run("play.stop").ok && f.app->frame(0.016f) && !f.doc().root().find("play-toggle")->has_class("jage-seg--playing"));
    jage::ui::Element* here = f.doc().root().find("play-from-view");
    JAGE_CHECK(here->enabled() && here->attribute("tooltip") == "Play From Scene View (F5)");
    here->on_click(*here);
    JAGE_CHECK(f.s.playing() && jage::scripting::api().app_get(JAGE_APP_START_POSE) == 1 && f.s.run("play.stop").ok);
}

// Components are foldouts: chevron, name and remove on a header; a click folds one through inspector.fold, kept in the preferences.
JAGE_TEST(shell, inspector_components_are_foldouts_kept_per_user) {
    ShellFixture f("foldout");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    jage::ui::Element* head = f.doc().root().find("foldout-Transform");
    JAGE_CHECK(head != nullptr && head->child(0)->attribute("icon") == "chevron-down" && head->child(1)->text() == "Transform" && head->find("remove-Transform") != nullptr);
    JAGE_CHECK(f.doc().root().find("field-Transform-position") != nullptr);
    if (head == nullptr) return;
    head->on_click(*head);
    JAGE_CHECK(f.s.folded_components == std::vector<std::string>{"Transform"} && f.app->frame(0.016f));
    head = f.doc().root().find("foldout-Transform");
    JAGE_CHECK(head != nullptr && head->child(0)->attribute("icon") == "chevron-right" && f.doc().root().find("component-Transform")->has_class("jage-component--folded"));
    JAGE_CHECK(f.doc().root().find("field-Transform-position") == nullptr);
    // the CLI twin, its explicit form, and the preferences round trip
    JAGE_CHECK(f.s.run("inspector.fold", obj({{"type", j::Value("Transform")}, {"folded", j::Value(false)}})).ok && f.s.folded_components.empty());
    JAGE_CHECK(f.s.run("inspector.fold", obj({{"type", j::Value("Transform")}})).ok && !f.s.run("inspector.fold").ok);
    std::string error;
    JAGE_CHECK(f.s.save_preferences(error));
    f.s.folded_components.clear();
    JAGE_CHECK(f.s.load_preferences() && f.s.folded_components == std::vector<std::string>{"Transform"});
    // the remove icon on the header removes the component
    JAGE_CHECK(f.app->frame(0.016f));
    jage::ui::Element* remove = f.doc().root().find("remove-Transform");
    JAGE_CHECK(remove != nullptr);
    if (remove != nullptr) remove->on_click(*remove);
    JAGE_CHECK(!f.s.active()->doc->find(f.s.primary())->components.contains("Transform"));
}

// Lock keeps the Inspector on its object: a selection goes past it, an edit in it changes the locked object, and the object's end frees it.
JAGE_TEST(shell, a_locked_inspector_stays_on_its_object_and_edits_it) {
    ShellFixture f("lock");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const jage::scene::LocalId hero = f.s.primary();
    const auto find = [&f](std::string_view name) { return f.doc().root().find(name); };
    const auto text = [&](std::string_view name) { const jage::ui::Element* e = find(name); return e != nullptr ? std::string(e->text()) : std::string("missing"); };
    const auto press = [&] { jage::ui::Element* lock = find("lock-inspector"); if (lock != nullptr && lock->on_click) lock->on_click(*lock); return lock != nullptr && f.app->frame(0.016f); };
    JAGE_CHECK(find("lock-inspector") != nullptr && f.s.inspector_lock() == nullptr);
    JAGE_CHECK(press() && f.s.inspector_lock() != nullptr && f.s.inspector_lock()->primary == hero);
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Other")}})).ok && f.app->frame(0.016f));
    const jage::scene::LocalId other = f.s.primary();
    JAGE_CHECK(other != hero && text("inspector-name") == "Hero" && find("component-Transform") != nullptr);
    jage::ui::Element* name = find("inspector-name");
    JAGE_CHECK(name != nullptr && name->on_change);
    if (name == nullptr || !name->on_change) return;
    name->set_text("Captain");
    name->on_change(*name);
    const jage::scene::Document& doc = *f.s.active()->doc;
    JAGE_CHECK(doc.find(hero)->name == "Captain" && doc.find(other)->name == "Other" && f.s.primary() == other && f.s.selection().size() == 1);
    JAGE_CHECK(f.s.run("edit.undo").ok && f.app->frame(0.016f) && doc.find(hero)->name == "Hero" && f.s.primary() == other && text("inspector-name") == "Hero");
    // pressed again it follows the selection; the command locks what it names, two objects together
    JAGE_CHECK(press() && f.s.inspector_lock() == nullptr && text("inspector-name") == "Other");
    const ed::CommandResult both = f.s.run("inspector.lock", obj({{"ids", j::Value(j::Array{j::Value(other.str()), j::Value(hero.str())})}, {"id", j::Value(hero.str())}}));
    JAGE_CHECK(both.ok && both.value.find("ids")->as_array().size() == 2 && both.value.find("names")->as_array()[1].as_string() == "Hero");
    JAGE_CHECK(f.s.run("selection.clear").ok && f.app->frame(0.016f) && text("inspector-name") == "Hero" && find("inspector-multi") != nullptr);
    JAGE_CHECK(f.s.run("inspector.lock", obj({{"id", j::Value(hero.str())}})).ok && f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(other.str())})}})).ok);
    JAGE_CHECK(f.s.run("entity.delete", obj({{"id", j::Value(hero.str())}})).ok && f.app->frame(0.016f) && doc.find(hero) == nullptr);
    JAGE_CHECK(f.s.inspector_lock() == nullptr && f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(other.str())})}})).ok && f.app->frame(0.016f) && text("inspector-name") == "Other");
    JAGE_CHECK(!f.s.run("inspector.lock", obj({{"id", j::Value(hero.str())}})).ok && f.s.run("selection.clear").ok && !f.s.run("inspector.lock", obj({{"toggle", j::Value(true)}})).ok && f.s.run("inspector.lock").ok);
}

// The locked object's scene need not be the active one: an edit goes into its scene and that scene's history, and a command log replays it there.
JAGE_TEST(shell, a_locked_inspector_edits_its_object_while_another_scene_is_active) {
    ShellFixture f("lock-scene");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const jage::scene::LocalId hero = f.s.primary();
    const std::string first = f.s.active()->name, log = p::join(f.root, "cache/lock.log");
    const auto text = [&f](std::string_view name) { const jage::ui::Element* e = f.doc().root().find(name); return e != nullptr ? std::string(e->text()) : std::string("missing"); };
    std::string error;
    JAGE_CHECK(f.s.run("inspector.lock", obj({{"toggle", j::Value(true)}})).ok && f.s.save_all(error) && f.s.run("scene.new", obj({{"name", j::Value("second")}})).ok);
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Guest")}})).ok && f.app->frame(0.016f) && f.s.active()->name == "second");
    const jage::scene::LocalId guest = f.s.primary();
    JAGE_CHECK(text("inspector-name") == "Hero" && text("inspector-lock-scene") == "in " + first);
    jage::ui::Element* name = f.doc().root().find("inspector-name");
    JAGE_CHECK(name != nullptr && name->on_change);
    if (name == nullptr || !name->on_change) return;
    const std::size_t steps = f.s.active()->undo->undo_count(), theirs = f.s.document(first)->undo->undo_count();
    f.s.set_command_log(log);
    name->set_text("Captain");
    name->on_change(*name);
    f.s.set_command_log("");
    const jage::scene::Document& doc = *f.s.document(first)->doc;
    JAGE_CHECK(doc.find(hero)->name == "Captain" && f.s.active()->name == "second" && f.s.primary() == guest && f.s.active()->doc->find(guest)->name == "Guest");
    JAGE_CHECK(f.s.active()->undo->undo_count() == steps && f.s.document(first)->undo->undo_count() == theirs + 1);
    f.s.set_active(first);
    JAGE_CHECK(f.s.run("edit.undo").ok && doc.find(hero)->name == "Hero");
    f.s.set_active("second");
    std::size_t applied = 0;
    JAGE_CHECK(f.s.replay(log, applied, error) && applied == 1 && doc.find(hero)->name == "Captain" && f.s.active()->name == "second");
    // closing its scene frees the Inspector
    f.s.close_scene(first);
    JAGE_CHECK(f.app->frame(0.016f) && f.s.inspector_lock() == nullptr && f.app->frame(0.016f) && text("inspector-lock-scene") == "missing");
}

// The card of a script's component opens the C# that declares it at its line; the engine's components have no such button, and a type that is gone says so.
JAGE_TEST(shell, a_script_component_opens_its_source_in_the_code_editor) {
    ShellFixture f("edit-source");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::string folder(f.s.project()->folder()), file = p::join(folder, "source/Game.cs"), lists = p::join(folder, "cache/code/compile");
    std::string source, error;
    JAGE_CHECK(p::read_text(p::join(JAGE_REPO_ROOT, "templates/game/source/Game.cs"), source));
    for (std::size_t at = 0; (at = source.find("__NAME__", at)) != std::string::npos;) source.replace(at, 8, "Shell");
    JAGE_CHECK(p::create_directories(p::join(folder, "source")) && p::create_directories(lists) && p::write_text(file, source) && p::write_text(p::join(lists, "Shell.inputs"), "compile " + file + "\n"));
    JAGE_CHECK(jage::scripting::write_component_sources(folder, lists, error));
    struct SpinnerRow { float degrees_per_second = 0, angle = 0; };
    if (jage::schema::find_type("Spinner") == nullptr)
        jage::schema::register_declared<SpinnerRow>("Spinner", 1, true, [](jage::schema::Builder<SpinnerRow>& b) { b.field("degrees_per_second", &SpinnerRow::degrees_per_second); b.field("angle", &SpinnerRow::angle); });
    f.s.ide = "vscode";
    f.s.ide_search = ed::IdeSearch{};
    f.s.ide_search.roots = {p::join(f.root, "apps")};
    const std::string program = ed::ide_candidates(f.s.ide_search, "vscode").front();
    std::string stem = program;
    if (stem.ends_with(".exe")) stem.resize(stem.size() - 4);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(JAGE_STANDIN_IDE, bytes) && p::create_directories(std::string(p::parent_path(program))) && p::write_file(program, bytes) && p::set_executable(program));
    JAGE_CHECK(p::write_text(stem + ".gate", ""));
    const j::Value hero(f.s.primary().str());
    for (const char* type : {"Spinner", "Light"}) JAGE_CHECK(f.s.run("component.add", obj({{"id", hero}, {"type", j::Value(type)}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.doc().root().find("component-Light") != nullptr && f.doc().root().find("inspector-edit-source-Light") == nullptr);
    jage::ui::Element* edit = f.doc().root().find("inspector-edit-source-Spinner");
    JAGE_CHECK(edit != nullptr && edit->text() == "Edit in VS Code");
    if (edit == nullptr) return;
    edit->on_click(*edit);
    std::string args;
    const jage::test::HangDeadline wait(60);
    while (args.find("Game.cs") == std::string::npos && wait.open()) (void)p::read_text(stem + ".args", args);
    JAGE_CHECK(args.find(file + ":13\n") != std::string::npos);
    // a program of the person's own is named there and gets the same place
    const std::string own = p::join(f.root, "own/zed"), own_program = own + (program.ends_with(".exe") ? ".exe" : "");
    JAGE_CHECK(p::create_directories(p::join(f.root, "own")) && p::write_file(own_program, bytes) && p::set_executable(own_program) && p::write_text(own + ".gate", ""));
    f.s.ide = std::string(ed::kOwnEditor);
    f.s.ide_search.own = {own_program, {}, {}};
    f.s.touch("tool");
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    edit = f.doc().root().find("inspector-edit-source-Spinner");
    JAGE_CHECK(edit != nullptr && edit->text() == "Edit in Zed");
    if (edit == nullptr) return;
    edit->on_click(*edit);
    for (args.clear(); args.find("Game.cs") == std::string::npos && wait.open();) (void)p::read_text(own + ".args", args);
    JAGE_CHECK(args.find("Game.cs:13:1\n") != std::string::npos);
    f.s.ide = "vscode";
    // the line is read again from the file as it is now
    JAGE_CHECK(p::write_text(file, "// moved\n" + source));
    const ed::CommandResult dry = f.s.run("script.open", obj({{"type", j::Value("Spinner")}, {"dry_run", j::Value(true)}}));
    JAGE_CHECK(dry.ok && j::write(dry.value).find("Game.cs:14") != std::string::npos);
    JAGE_CHECK(p::write_text(file, "// empty\n") && f.s.run("script.open", obj({{"type", j::Value("Spinner")}})).error.find("declares no component Spinner any more") != std::string::npos);
    JAGE_CHECK(p::remove_file(file) && f.s.run("script.open", obj({{"type", j::Value("Spinner")}})).error.find("which is gone") != std::string::npos);
    JAGE_CHECK(!f.s.run("script.open", obj({{"type", j::Value("Light")}})).ok && !f.s.run("script.open").ok);
}

// Bug: a window's Inspector read the list of component sources on the frame that followed a script build.
JAGE_TEST(shell, a_windows_inspector_reads_the_component_sources_beside_its_frames) {
    ShellFixture f("edit-source-beside");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::string code = p::join(std::string(f.s.project()->folder()), "cache/code");
    JAGE_CHECK(p::create_directories(code) && p::write_text(p::join(code, "components.txt"), "SpinnerBeside\tsource/Game.cs\t13\n"));
    f.s.frame_loop = f.s.open_world_in_background = true;
    struct Row { float angle = 0; };
    jage::schema::register_declared<Row>("SpinnerBeside", 1, true, [](jage::schema::Builder<Row>& b) { b.field("angle", &Row::angle); });
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(f.s.primary().str())}, {"type", j::Value("SpinnerBeside")}})).ok);
    const auto button = [&] { return f.doc().root().find("inspector-edit-source-SpinnerBeside"); };
    const jage::test::HangDeadline wait(60);
    jage::core::reset();
    {
        JAGE_PROFILE_ZONE("test.frames", "test");
        while (button() == nullptr && wait.open()) { JAGE_CHECK(f.app->frame(0.016f)); p::sleep_ns(1'000'000); }
    }
    std::size_t here = 0, beside = 0;
    const auto shot = jage::core::capture();
    for (const auto& t : shot.zones) if (t.name == "test.frames") for (const auto& z : shot.zones) if (z.name == "script.component_sources") ++(z.thread == t.thread ? here : beside);
    std::printf("    the button of the source: shown %d; read %zu times in the frames, %zu beside them\n", button() != nullptr, here, beside);
    JAGE_CHECK(button() != nullptr && here == 0 && beside > 0 && f.doc().root().find("component-SpinnerBeside") != nullptr);
}

// The project of the asset field tests: a cube model and nine materials on a MeshRenderer, as in the owner's still (manual 14, "Asset fields").
struct AssetFieldProject {
    ShellFixture f;
    std::string mesh, mesh_path;
    std::vector<std::string> materials;
    bool ok = false;
    explicit AssetFieldProject(const char* tag) : f(tag) {
        JAGE_CHECK(f.ok);
        if (!f.ok) return;
        static constexpr const char* kNames[] = {"hull", "deck", "sail", "rope", "glass", "brass", "paint", "rust", "wood"};
        bool written = p::create_directories(p::join(f.root, "assets/models")) && p::create_directories(p::join(f.root, "assets/materials"));
        written = written && p::write_text(p::join(f.root, "assets/models/cube.gltf"), R"({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0, "name": "Cube"}], "meshes": [{"name": "Cube", "primitives": [{"attributes": {"POSITION": 0}, "indices": 1}]}], "accessors": [{"bufferView": 0, "componentType": 5126, "count": 8, "type": "VEC3", "min": [-0.5, -0.5, -0.5], "max": [0.5, 0.5, 0.5]}, {"bufferView": 1, "componentType": 5123, "count": 36, "type": "SCALAR"}], "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 96}, {"buffer": 0, "byteOffset": 96, "byteLength": 72}], "buffers": [{"byteLength": 168, "uri": "data:application/octet-stream;base64,AAAAvwAAAL8AAAC/AAAAPwAAAL8AAAC/AAAAPwAAAD8AAAC/AAAAvwAAAD8AAAC/AAAAvwAAAL8AAAA/AAAAPwAAAL8AAAA/AAAAPwAAAD8AAAA/AAAAvwAAAD8AAAA/AAACAAEAAAADAAIABAAFAAYABAAGAAcAAAABAAUAAAAFAAQAAwAHAAYAAwAGAAIAAAAEAAcAAAAHAAMAAQACAAYAAQAGAAUA"}]})");
        for (const char* n : kNames) written = written && p::write_text(p::join(f.root, std::string("assets/materials/") + n + ".material.json"), std::string(R"({"format":"jage-material","version":2,"name":")") + n + R"(","shader":"Lit","schema":"UrpLitMaterial","properties":{}})");
        JAGE_CHECK(written);
        f.s.assets()->scan();
        jage::assets::AssetRecord cube;
        JAGE_CHECK(f.s.assets()->ensure_imported_path("models/cube.gltf", cube));
        for (const jage::assets::SubAsset& sub : cube.subassets) if (sub.name.starts_with("mesh:") && mesh.empty()) { mesh = sub.id.str(); mesh_path = "models/cube.gltf#" + sub.name; }
        for (const char* n : kNames) if (const auto r = f.s.assets()->find_path(std::string("materials/") + n + ".material.json")) materials.push_back(r->id.str());
        ok = !mesh.empty() && materials.size() == 9;
        JAGE_CHECK(ok);
    }
    // a MeshRenderer on the selected entity, the Transform folded so the list fits the inspector
    bool renderer(const j::Value& mesh_value, const j::Value& material, const j::Value& list) {
        const j::Value id(f.s.primary().str());
        j::Object value;
        if (!mesh_value.is_null()) value.emplace_back("mesh", mesh_value);
        value.emplace_back("material", material);
        if (!list.as_array().empty()) value.emplace_back("materials", list);
        return f.s.run("component.add", obj({{"id", id}, {"type", j::Value("MeshRenderer")}, {"value", j::Value(std::move(value))}})).ok && f.s.run("inspector.fold", obj({{"type", j::Value("Transform")}, {"folded", j::Value(true)}})).ok && f.app->frame(0.016f) && f.app->frame(0.016f);
    }
    j::Value all_materials() const { j::Array a; for (const std::string& m : materials) a.emplace_back(m); return j::Value(std::move(a)); }
    // the value element of an asset field: the tile and the name
    jage::ui::Element* value(std::string_view path) { jage::ui::Element* row = f.doc().root().find("field-MeshRenderer-" + std::string(path)); return row != nullptr && row->child_count() > 1 ? row->child(1) : nullptr; }
    std::string name(std::string_view path) { jage::ui::Element* v = value(path); return v != nullptr && v->child_count() > 1 ? v->child(1)->text() : std::string("<no name element>"); }
    j::Value shown(std::string_view path) {
        const ed::CommandResult r = f.s.run("entity.show", obj({{"id", j::Value(f.s.primary().str())}}));
        const j::Value* assets = r.ok ? r.value.find("assets") : nullptr;
        const j::Value* entry = assets != nullptr ? assets->find("MeshRenderer." + std::string(path)) : nullptr;
        return entry != nullptr ? *entry : j::Value();
    }
    // JAGE_INSPECTOR_STILLS names a folder: the editor's picture is written there as PNG (evidence; nothing reads it)
    void still(const char* file) {
        const char* dir = std::getenv("JAGE_INSPECTOR_STILLS");
        if (dir == nullptr || *dir == 0) return;
        std::vector<std::uint8_t> pixels;
        std::string error;
        if (!f.app->screenshot(pixels, error)) { std::printf("    still %s: %s\n", file, error.c_str()); return; }
        jage::assets::Image img;
        img.width = f.app->main_window().width;
        img.height = f.app->main_window().height;
        img.pixels = std::move(pixels);
        const std::string out = p::join(dir, std::string(file) + ".png");
        if (p::write_file(out, jage::assets::encode_png(img))) std::printf("    wrote %s\n", out.c_str());
    }
};

// An asset field shows the asset's file name with its tile and the path as tooltip, a sub-asset its own name and file; a click shows it in the Project panel.
JAGE_TEST(shell, an_asset_field_shows_the_asset_name_with_its_tile_and_path) {
    AssetFieldProject pr("asset-names");
    if (!pr.ok) return;
    JAGE_CHECK(pr.renderer(j::Value(pr.mesh), j::Value(pr.materials[0]), pr.all_materials()));
    pr.still("mesh-renderer");
    std::printf("    mesh: %s, material: %s\n", pr.name("mesh").c_str(), pr.name("material").c_str());
    JAGE_CHECK(pr.name("mesh") == "Cube (cube)" && pr.name("material") == "hull");
    static constexpr const char* kFiles[] = {"hull", "deck", "sail", "rope", "glass", "brass", "paint", "rust", "wood"};
    for (std::size_t i = 0; i < 9; ++i) JAGE_CHECK(pr.name("materials." + std::to_string(i)) == kFiles[i]);
    jage::ui::Element* mesh = pr.value("mesh");
    jage::ui::Element* material = pr.value("material");
    JAGE_CHECK(mesh != nullptr && material != nullptr);
    if (mesh == nullptr || material == nullptr) return;
    JAGE_CHECK(mesh->attribute("tooltip") == pr.mesh_path && mesh->attribute("data-asset-id") == pr.mesh && mesh->child(0)->has_class("jage-thumb--model"));
    JAGE_CHECK(material->attribute("tooltip") == "materials/hull.material.json" && material->attribute("data-asset-state") == "found");
    // the CLI and MCP twin names the same
    const j::Value shown = pr.shown("material");
    JAGE_CHECK(shown.find("name") != nullptr && shown.find("name")->as_string() == "hull" && shown.find("state")->as_string() == "found" && shown.find("id")->as_string() == pr.materials[0]);
    // a click on the name shows the asset in the Project panel: its folder opens with it selected
    JAGE_CHECK(material->on_click != nullptr);
    if (material->on_click) material->on_click(*material);
    JAGE_CHECK(pr.f.s.asset_selection == "materials/hull.material.json" && pr.f.app->frame(0.016f) && pr.f.app->frame(0.016f));
    std::vector<std::string> selected;
    for (const jage::ui::Element* row : pr.f.doc().query(".jage-row--selected")) for (std::size_t i = 0; i < row->child_count(); ++i) selected.push_back(row->child(i)->text());
    JAGE_CHECK(std::find(selected.begin(), selected.end(), "hull.material.json") != selected.end());
}

// An empty asset field says None with the field's type; an id no asset has says Missing with the id, in the inspector and in entity.show.
JAGE_TEST(shell, an_empty_asset_field_says_none_and_an_unknown_id_says_missing) {
    AssetFieldProject pr("asset-missing");
    if (!pr.ok) return;
    JAGE_CHECK(pr.renderer(j::Value(), j::Value("00000000000000ff"), j::Value(j::Array{})));
    std::printf("    mesh: %s, material: %s\n", pr.name("mesh").c_str(), pr.name("material").c_str());
    JAGE_CHECK(pr.name("mesh") == "None (Mesh)" && pr.name("material") == "Missing (Material) 00000000000000ff");
    jage::ui::Element* mesh = pr.value("mesh");
    jage::ui::Element* material = pr.value("material");
    JAGE_CHECK(mesh != nullptr && material != nullptr);
    if (mesh == nullptr || material == nullptr) return;
    JAGE_CHECK(mesh->attribute("data-asset-state") == "none" && material->attribute("data-asset-state") == "missing" && material->child(1)->has_class("jage-asset-field__name--missing"));
    const j::Value none = pr.shown("mesh"), missing = pr.shown("material");
    JAGE_CHECK(none.find("state") != nullptr && none.find("state")->as_string() == "none" && none.find("name")->as_string() == "None (Mesh)");
    JAGE_CHECK(missing.find("state") != nullptr && missing.find("state")->as_string() == "missing" && missing.find("id")->as_string() == "00000000000000ff");
    // a missing asset is no click away from the Project panel
    if (material->on_click) material->on_click(*material);
    JAGE_CHECK(pr.f.s.asset_selection.empty());
}

// The rows of a list are labelled by their index, not the list's name, and take the inspector's width as a single field does.
JAGE_TEST(shell, list_rows_are_labelled_by_their_index_and_take_the_panel_width) {
    AssetFieldProject pr("asset-list");
    if (!pr.ok) return;
    JAGE_CHECK(pr.renderer(j::Value(pr.mesh), j::Value(pr.materials[0]), pr.all_materials()));
    for (std::size_t i = 0; i < 9; ++i) {
        jage::ui::Element* row = pr.f.doc().root().find("field-MeshRenderer-materials." + std::to_string(i));
        JAGE_CHECK(row != nullptr && row->child(0)->text() == "Element " + std::to_string(i));
    }
    const jage::ui::Rect single = pr.f.rect("field-MeshRenderer-material"), entry = pr.f.rect("field-MeshRenderer-materials.3");
    std::printf("    single field %.0f wide, list row %.0f wide\n", static_cast<double>(single.width), static_cast<double>(entry.width));
    jage::ui::Element* single_row = pr.f.doc().root().find("field-MeshRenderer-material");
    jage::ui::Element* entry_row = pr.f.doc().root().find("field-MeshRenderer-materials.3");
    if (single_row != nullptr && entry_row != nullptr && single_row->child_count() > 1 && entry_row->child_count() > 1)
        std::printf("    single value %.0f at %.0f, list value %.0f at %.0f\n", static_cast<double>(single_row->child(1)->box().world.width), static_cast<double>(single_row->child(1)->box().world.x), static_cast<double>(entry_row->child(1)->box().world.width), static_cast<double>(entry_row->child(1)->box().world.x));
    JAGE_CHECK(single.width > 100 && entry.width > single.width * 0.8f);
}

namespace {
p::Event key_event(p::Key key, bool command, bool shift = false) {
    p::Event e;
    e.type = p::EventType::KeyDown;
    e.key = key;
    e.mods.super = command;
    e.mods.shift = shift;
    return e;
}
// a click into the Inspector's position x field, Cmd+A, then each character as the platform's text event
jage::ui::Element* click_and_type(ShellFixture& f, std::string_view text) {
    jage::ui::Element* row = f.doc().root().find("field-Transform-position");
    jage::ui::Element* x = nullptr;
    if (row != nullptr) row->visit([&](jage::ui::Element& e) { if (x == nullptr && e.has_class("jage-axis__value")) x = &e; });
    if (x == nullptr) return nullptr;
    const jage::ui::Rect r = x->box().world;
    p::Event click;
    click.x = r.x + r.width / 2;
    click.y = r.y + r.height / 2;
    click.type = p::EventType::MouseDown;
    f.app->handle_event(click);
    click.type = p::EventType::MouseUp;
    f.app->handle_event(click);
    f.app->handle_event(key_event(p::Key::A, true));
    for (const char c : text) {
        p::Event t;
        t.type = p::EventType::Text;
        t.codepoint = static_cast<std::uint32_t>(c);
        f.app->handle_event(t);
    }
    return x;
}
}  // namespace

// Bug: a focused field took no chord, so Cmd+S neither saved nor committed; now the typing commits as one step and the scene saves
JAGE_TEST(shell, cmd_s_in_a_focused_field_commits_its_typing_as_one_undo_step_and_saves) {
    ShellFixture f("field-save");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    ed::OpenDocument* d = f.s.active();
    const std::size_t steps = d->undo->undo_count();
    jage::ui::Element* x = click_and_type(f, "4.5");
    JAGE_CHECK(x != nullptr && f.doc().focused() == x && x->text() == "4.5");
    f.app->handle_event(key_event(p::Key::S, true));
    const j::Value* pos = d->doc->find(f.s.primary())->components.at("Transform").find("position");
    const double x_now = pos != nullptr && pos->type() == j::Type::Array ? pos->as_array()[0].as_double() : -1;
    std::printf("    undo steps %zu -> %zu, dirty %d, position x %g\n", steps, d->undo->undo_count(), d->dirty ? 1 : 0, x_now);
    JAGE_CHECK(d->undo->undo_count() == steps + 1 && !d->dirty && x_now == 4.5);
}

// Bug: Cmd+Z in a focused field did nothing; it undoes the field's own typing, then, with none left, the scene's last edit
JAGE_TEST(shell, cmd_z_in_a_focused_field_undoes_its_typing_then_the_scenes_last_edit) {
    ShellFixture f("field-undo");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    ed::OpenDocument* d = f.s.active();
    const std::size_t steps = d->undo->undo_count();
    jage::ui::Element* x = click_and_type(f, "12");
    if (x == nullptr) { JAGE_CHECK(false); return; }
    const std::string typed = x->text();
    f.app->handle_event(key_event(p::Key::Z, true));
    const std::string undone = x->text();
    f.app->handle_event(key_event(p::Key::Z, true, true));
    const std::string redone = x->text();
    f.app->handle_event(key_event(p::Key::Z, true));
    std::printf("    typed '%s', Cmd+Z '%s', Cmd+Shift+Z '%s', undo steps %zu -> %zu\n", typed.c_str(), undone.c_str(), redone.c_str(), steps, d->undo->undo_count());
    JAGE_CHECK(typed == "12" && undone == "0" && redone == "12" && x->text() == "0" && d->undo->undo_count() == steps);
    // nothing of its own left: the chord reaches the editor, whose undo takes back the Transform added last
    f.app->handle_event(key_event(p::Key::Z, true));
    JAGE_CHECK(d->undo->undo_count() == steps - 1 && !d->doc->find(f.s.primary())->components.contains("Transform"));
}

// Bug: the Inspector edited only the primary; with two selected it shows what they share, a dash where they differ, and an
// edit of one axis writes that axis of both in one undo step
JAGE_TEST(shell, the_inspector_edits_every_selected_entity_and_only_the_changed_axis) {
    ShellFixture f("multi-edit");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::string hero = f.s.primary().str();
    const ed::CommandResult v = f.s.run("entity.create", obj({{"name", j::Value("Villain")}}));
    const std::string villain = v.ok ? v.value.find("created")->as_string() : std::string();
    JAGE_CHECK(v.ok && f.s.run("component.add", obj({{"id", j::Value(villain)}, {"type", j::Value("Transform")}, {"value", obj({{"position", j::Value(j::Array{j::Value(4.0), j::Value(0.0), j::Value(0.0)})}})}})).ok);
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(hero)}, {"type", j::Value("Light")}})).ok);
    JAGE_CHECK(f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(hero), j::Value(villain)})}, {"primary", j::Value(hero)}})).ok && f.app->frame(0.016f));
    std::vector<jage::ui::Element*> axes;
    if (jage::ui::Element* row = f.doc().root().find("field-Transform-position")) row->visit([&](jage::ui::Element& e) { if (e.has_class("jage-axis__value")) axes.push_back(&e); });
    JAGE_CHECK(f.doc().root().find("inspector-multi") != nullptr && f.doc().root().find("component-Light") == nullptr && f.doc().root().find("component-Transform") != nullptr);
    JAGE_CHECK(axes.size() == 3);
    if (axes.size() != 3) return;
    std::printf("    shown position: %s %s %s\n", axes[0]->text().c_str(), axes[1]->text().c_str(), axes[2]->text().c_str());
    JAGE_CHECK(axes[0]->text() == "-" && axes[1]->text() == "0");
    const std::size_t steps = f.s.active()->undo->undo_count();
    f.doc().focus(axes[1]);
    (void)f.doc().key_down(jage::ui::KeyEvent{jage::ui::Key::A, false, true});
    f.doc().text_input("7");
    (void)f.doc().key_down(jage::ui::KeyEvent{jage::ui::Key::Enter});
    const auto pos = [&](const std::string& id) { std::string t = j::write_line(*f.s.active()->doc->find(jage::scene::LocalId::parse(id))->components.at("Transform").find("position")); t.pop_back(); return t; };
    std::printf("    after y = 7: hero %s, villain %s, undo steps %zu -> %zu\n", pos(hero).c_str(), pos(villain).c_str(), steps, f.s.active()->undo->undo_count());
    JAGE_CHECK(pos(hero) == "[0.0,7.0,0.0]" && pos(villain) == "[4.0,7.0,0.0]" && f.s.active()->undo->undo_count() == steps + 1);
    // removing a shared component takes it from both
    JAGE_CHECK(f.app->frame(0.016f));
    jage::ui::Element* remove = f.doc().root().find("remove-Transform");
    if (remove != nullptr && remove->on_click) remove->on_click(*remove);
    const auto has = [&](const std::string& id) { return f.s.active()->doc->find(jage::scene::LocalId::parse(id))->components.contains("Transform"); };
    JAGE_CHECK(remove != nullptr && !has(hero) && !has(villain) && f.s.active()->undo->undo_count() == steps + 2);
}

// An editor agents keep open without a window: 200 picks leave the panels' texts at the level of the first 50.
JAGE_TEST(shell, picks_without_a_paint_keep_the_texts_of_the_last_ones_only) {
    ShellFixture f("unpainted");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    std::vector<std::string> ids{f.s.primary().str()};
    for (int i = 0; i < 3; ++i) {
        const ed::CommandResult made = f.s.run("entity.create", obj({{"name", j::Value("Pick " + std::to_string(i))}}));
        JAGE_CHECK(made.ok);
        ids.push_back(made.value.find("created")->as_string());
        for (const char* type : {"Transform", "Light", "Camera"}) JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(ids.back())}, {"type", j::Value(type)}})).ok);
    }
    std::size_t early = 0, late = 0;
    for (std::size_t i = 0; i < 200; ++i) {
        JAGE_CHECK(f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(ids[i % ids.size()])})}})).ok && f.app->frame(0.016f));
        std::size_t& most = i < 50 ? early : late;
        most = std::max(most, f.app->host().painter().kept_text_bytes());
    }
    std::printf("    200 picks and no paint: at most %zu bytes of text kept in the first 50, %zu after them\n", early, late);
    JAGE_CHECK(early > 0 && late < 2 * early);
}

// A move of a drag builds the Inspector again and no other panel; a rename and a new component reach them all.
JAGE_TEST(shell, an_edit_of_values_leaves_the_panels_that_show_none_as_they_are) {
    ShellFixture f("values");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::string hero = f.s.primary().str();
    const char* const panels[] = {"hierarchy-create", "scene-tools", "viewport-canvas"};
    const auto mark = [&] { for (const char* name : panels) if (jage::ui::Element* e = f.doc().root().find(name)) e->set_attribute("data-kept", "yes"); };
    const auto kept = [&] { int n = 0; for (const char* name : panels) { const jage::ui::Element* e = f.doc().root().find(name); n += e != nullptr && e->attribute("data-kept") == "yes" ? 1 : 0; } return n; };
    const auto shown = [&](const char* text) { bool found = false; f.doc().root().visit([&](jage::ui::Element& e) { found = found || e.text() == text; }); return found; };
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    mark();
    for (int i = 0; i < 3; ++i) JAGE_CHECK(f.s.run("transform.move", obj({{"x", j::Value(1.5)}})).ok && f.app->frame(0.016f));
    JAGE_CHECK(kept() == 3 && shown("4.5"));
    JAGE_CHECK(f.s.run("edit.undo").ok && f.app->frame(0.016f) && shown("3") && !shown("4.5"));
    mark();
    JAGE_CHECK(f.s.run("entity.rename", obj({{"id", j::Value(hero)}, {"name", j::Value("Heroine")}})).ok && f.app->frame(0.016f) && kept() == 0 && shown("Heroine"));
    mark();
    JAGE_CHECK(f.s.run("component.add", obj({{"type", j::Value("Light")}})).ok && f.app->frame(0.016f) && kept() == 0);
}

// Bug: a job that changed nothing the panels show built every one of them as it began and as it ended, as the look for unfinished files after each opening
JAGE_TEST(shell, a_job_the_panels_show_nothing_of_builds_none_of_them) {
    ShellFixture f("quiet-job");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const char* const panels[] = {"viewport-canvas", "scene-tools", "inspector-add"};  // of panels that are built whole
    const auto mark = [&] { for (const char* name : panels) if (jage::ui::Element* e = f.doc().root().find(name)) e->set_attribute("data-kept", "yes"); };
    const auto kept = [&] { int n = 0; for (const char* name : panels) { const jage::ui::Element* e = f.doc().root().find(name); n += e != nullptr && e->attribute("data-kept") == "yes" ? 1 : 0; } return n; };
    for (int i = 0; i < 20 && (i < 2 || !f.s.background().empty()); ++i) {  // what the opening began is over
        f.s.finish_background();
        JAGE_CHECK(f.app->frame(0.016f));
    }
    mark();
    f.s.clear_leftovers();
    JAGE_CHECK(f.s.background_running("leftover-files") && f.app->frame(0.016f));
    f.s.finish_background();
    JAGE_CHECK(f.app->frame(0.016f) && kept() == 3);
    // how many of the three stand after the job began, and after it ended
    const auto job = [&](std::function<void(ed::Session&)> finish, ed::Session::JobPanels shown) {
        std::atomic<bool> go{false};
        std::string error;
        mark();
        JAGE_CHECK(f.s.start_background("test.job", "", [&go] { while (!go.load()) p::sleep_ns(100'000); }, std::move(finish), error, shown));
        JAGE_CHECK(f.app->frame(0.016f));
        const int begun = kept();
        mark();
        go = true;
        f.s.finish_background_job("test.job");
        JAGE_CHECK(f.app->frame(0.016f));
        return std::pair(begun, kept());
    };
    const auto nothing = [](ed::Session&) {};
    JAGE_CHECK(job(nothing, ed::Session::JobPanels::Leave) == std::pair(3, 3));
    JAGE_CHECK(job([](ed::Session& to) { to.build_panels(); }, ed::Session::JobPanels::Leave) == std::pair(3, 0));
    JAGE_CHECK(job(nothing, ed::Session::JobPanels::Build) == std::pair(0, 0));  // one that says nothing of the panels
}

// Bug: every move of a drag built the Inspector and laid the whole window out again
JAGE_TEST(shell, a_drag_writes_its_numbers_into_the_inspector_without_a_layout) {
    ShellFixture f("numbers");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::string hero = f.s.primary().str();
    // a press on a button that is let go over the Scene view: held meanwhile, and no click
    const auto send = [&](p::EventType type, const char* over) { const jage::ui::Rect r = f.rect(over); p::Event e; e.type = type; e.button = p::MouseButton::Left; e.x = r.x + 4; e.y = r.y + 4; f.app->handle_event(e); };
    const auto move = [&](double x) { return f.s.run("property.set", obj({{"id", j::Value(hero)}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(j::Array{j::Value(x), j::Value(0.0), j::Value(0.0)})}})).ok && f.app->frame(0.016f); };
    const auto x_field = [&]() -> jage::ui::Element* { jage::ui::Element* row = f.doc().root().find("field-Transform-position"); std::vector<jage::ui::Element*> t; if (row != nullptr) row->query(".jage-axis__value", t); return t.empty() ? nullptr : t[0]; };
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    send(p::EventType::MouseDown, "toolbar-palette");
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    jage::ui::Element* const stands = x_field();
    JAGE_CHECK(stands != nullptr);
    if (stands == nullptr) return;
    jage::ui::Element* const edits = f.doc().root().find("status-edits");
    JAGE_CHECK(edits != nullptr && move(1.5));
    std::string error;
    JAGE_CHECK(f.s.start_background("test.ends", "", [] {}, [](ed::Session&) {}, error));
    f.s.finish_background_job("test.ends");
    for (int i = 0; i < 30; ++i) JAGE_CHECK(f.app->frame(0.016f));  // the pressed button's colour and the job's line are gone: both lay out
    int kept = 0, laid_out = 0;
    for (const double x : {2.5, 3.25, 123456.75}) {
        edits->box().measured_width = -1;  // a layout measures it again
        kept += move(x) && x_field() == stands && std::abs(std::stod(stands->attribute("data-number")) - x) < 0.01 ? 1 : 0;
        laid_out += edits->box().measured_width != -1 ? 1 : 0;
    }
    std::printf("    kept %d of 3, laid out %d, shows %s of %s, status %s\n", kept, laid_out, stands->text().c_str(), stands->attribute("data-number").c_str(), edits->text().c_str());
    JAGE_CHECK(kept == 3 && laid_out == 0 && edits->text() == std::to_string(f.s.edit_count()) + " edits");
    // the release builds the fields again, whose handlers then hold the new values
    send(p::EventType::MouseUp, "viewport-canvas");
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    jage::ui::Element* const after = x_field();
    JAGE_CHECK(after != nullptr && after != stands);
}

// Bug: a background job that ended during a press built every field of the Inspector anew under the hand
JAGE_TEST(shell, the_inspector_keeps_its_fields_while_a_hand_holds_one_and_a_job_ends) {
    ShellFixture f("hand");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::string hero = f.s.primary().str();
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(hero)}, {"type", j::Value("EveryKind")}})).ok);
    for (int i = 0; i < 4; ++i) { JAGE_CHECK(f.app->frame(0.016f)); f.s.finish_background(); }
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    const auto part = [&](const char* row_name, std::string_view what, std::size_t at) -> jage::ui::Element* {
        jage::ui::Element* const row = f.doc().root().find(row_name);
        std::vector<jage::ui::Element*> found;
        if (row != nullptr) row->visit([&](jage::ui::Element& e) { if (e.type() == what || e.has_class(what)) found.push_back(&e); });
        return at < found.size() ? found[at] : nullptr;
    };
    const auto axis = [&](std::size_t at) { return part("field-Transform-position", "jage-axis__value", at); };
    const auto id_of = [](const jage::ui::Element* e) { return e != nullptr ? e->id() : decltype(e->id()){}; };
    const auto number = [](const jage::ui::Element* e) { return e != nullptr && !e->attribute("data-number").empty() ? std::stod(e->attribute("data-number")) : -1e9; };
    const auto position = [&](std::size_t at) { return f.s.active()->doc->find(f.s.primary())->components.at("Transform").find("position")->as_array()[at].as_double(); };
    const auto send = [&](p::EventType type, float x, float y) { p::Event e; e.type = type; e.button = p::MouseButton::Left; e.x = x; e.y = y; f.app->handle_event(e); };
    const auto job = [&] {
        std::string error;
        const bool started = f.s.start_background("test.ends", "", [] {}, [](ed::Session&) {}, error);
        f.s.finish_background_job("test.ends");
        return started && f.app->frame(0.016f);
    };

    // a scrub on the X of the position; something else moves Y meanwhile, and the next step of the scrub keeps that
    const jage::ui::Element* label = part("field-Transform-position", "jage-axis__label", 0);
    JAGE_CHECK(label != nullptr);
    if (label == nullptr) return;
    const jage::ui::Rect at = label->box().world;
    const float x = at.x + at.width / 2, y = at.y + at.height / 2;
    const auto stood = id_of(axis(0));
    send(p::EventType::MouseDown, x, y);
    send(p::EventType::MouseMove, x + 20, y);
    JAGE_CHECK(f.app->frame(0.016f) && position(0) > 0.5);
    JAGE_CHECK(id_of(axis(0)) == stood && std::fabs(number(axis(0)) - position(0)) < 1e-3);
    const double held = position(0);
    JAGE_CHECK(job() && id_of(axis(0)) == stood && position(0) == held);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(hero)}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(j::Array{j::Value(held), j::Value(5.0), j::Value(0.0)})}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && id_of(axis(0)) == stood && std::fabs(number(axis(1)) - 5.0) < 1e-6);
    send(p::EventType::MouseMove, x + 40, y);
    JAGE_CHECK(f.app->frame(0.016f) && position(0) > held && position(1) == 5.0 && id_of(axis(0)) == stood);
    // a card more waits for the release, the numbers do not
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(hero)}, {"type", j::Value("Light")}})).ok && f.app->frame(0.016f));
    JAGE_CHECK(id_of(axis(0)) == stood && f.doc().root().find("field-Light-intensity") == nullptr);
    const double left = position(0);
    send(p::EventType::MouseUp, x + 40, y);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    JAGE_CHECK(position(0) == left && id_of(axis(0)) != stood && f.doc().root().find("field-Light-intensity") != nullptr);

    // a slider: the number beside it follows the drag, the row stays
    const auto ratio = [&] { return f.s.active()->doc->find(f.s.primary())->components.at("EveryKind").find("ratio")->as_double(); };
    const jage::ui::Element* slider = part("field-EveryKind-ratio", "Slider", 0);
    JAGE_CHECK(slider != nullptr && slider->box().world.width > 20);
    if (slider == nullptr) return;
    const jage::ui::Rect bar = slider->box().world;
    const auto stands = id_of(slider);
    send(p::EventType::MouseMove, bar.x + bar.width * 0.2f, bar.y + bar.height / 2);
    send(p::EventType::MouseDown, bar.x + bar.width * 0.2f, bar.y + bar.height / 2);
    send(p::EventType::MouseMove, bar.x + bar.width * 0.7f, bar.y + bar.height / 2);
    JAGE_CHECK(f.app->frame(0.016f) && job() && ratio() > 0.6 && ratio() < 0.8);
    JAGE_CHECK(id_of(part("field-EveryKind-ratio", "Slider", 0)) == stands && std::fabs(number(part("field-EveryKind-ratio", "TextField", 0)) - ratio()) < 1e-3);
    send(p::EventType::MouseUp, bar.x + bar.width * 0.7f, bar.y + bar.height / 2);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));

    // typing: the field and its text stay, the other numbers go on, Enter commits
    const jage::ui::Element* field = axis(0);
    JAGE_CHECK(field != nullptr);
    if (field == nullptr) return;
    const jage::ui::Rect box = field->box().world;
    send(p::EventType::MouseDown, box.x + box.width / 2, box.y + box.height / 2);
    send(p::EventType::MouseUp, box.x + box.width / 2, box.y + box.height / 2);
    JAGE_CHECK(f.app->frame(0.016f));
    p::Event key;
    key.type = p::EventType::KeyDown; key.key = p::Key::A; key.mods.super = true;
    f.app->handle_event(key);
    p::Event text;
    text.type = p::EventType::Text; text.codepoint = U'7';
    f.app->handle_event(text);
    const auto typed = id_of(axis(0));
    JAGE_CHECK(job() && id_of(axis(0)) == typed && axis(0)->text() == "7" && position(0) == left);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(hero)}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(j::Array{j::Value(left), j::Value(6.0), j::Value(0.0)})}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && id_of(axis(0)) == typed && axis(0)->text() == "7" && std::fabs(number(axis(1)) - 6.0) < 1e-6);
    key.key = p::Key::Enter; key.mods.super = false;
    f.app->handle_event(key);
    JAGE_CHECK(f.app->frame(0.016f) && position(0) == 7.0 && position(1) == 6.0);

    // another object is shown at once, whoever holds a field of the first
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Villain")}})).ok && f.app->frame(0.016f));
    const jage::ui::Element* name = f.doc().root().find("inspector-name");
    JAGE_CHECK(name != nullptr && name->text() == "Villain");
}

// The status bar names the editor's memory in a window, and memory.show its parts
JAGE_TEST(shell, the_status_bar_shows_the_editors_memory) {
    ShellFixture f("memory");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    f.s.frame_loop = f.s.open_world_in_background = true;
    JAGE_CHECK(f.s.run("window.reset-layout").ok && f.app->frame(0.016f));
    jage::ui::Element* const label = f.doc().root().find("status-memory");
    JAGE_CHECK(label != nullptr && label->text().ends_with(" GB"));
    if (label == nullptr) return;
    label->set_text("old");
    JAGE_CHECK(f.app->frame(0.6f) && label->text() == "old" && f.app->frame(0.6f) && label->text().ends_with(" GB"));
    const ed::CommandResult m = f.s.run("memory.show");
    JAGE_CHECK(m.ok && m.value.find("footprint")->as_int() > 0 && m.value.find("peak")->as_int() >= m.value.find("footprint")->as_int());
    const j::Array& parts = m.value.find("parts")->as_array();
    JAGE_CHECK(parts.size() > 1 && parts[0].find("bytes")->as_int() >= parts[1].find("bytes")->as_int());
}

// An Alt drag on a gizmo handle drags copies of the selection and leaves the originals where they stood
JAGE_TEST(shell, an_alt_drag_on_the_gizmo_duplicates_the_selection_and_moves_the_copies) {
    ShellFixture f("alt-drag");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const jage::scene::LocalId hero = f.s.primary();
    JAGE_CHECK(f.s.run("tool.move").ok && f.app->frame(0.016f));
    jage::ui::Element* canvas = f.doc().root().find("viewport-canvas");
    JAGE_CHECK(canvas != nullptr);
    if (canvas == nullptr) return;
    const jage::ui::Rect r = canvas->box().world;
    const ed::Camera& cam = f.s.camera;
    const float dy = -cam.y, forward = cam.z * std::cos(cam.yaw), cp = std::cos(cam.pitch), sp = std::sin(cam.pitch);
    const float vy = dy * cp - forward * sp, depth = dy * sp + forward * cp, focal = (r.height / 2) / std::tan(cam.fov * 3.14159265f / 360);
    const float ex = r.x + r.width / 2, ey = r.y + r.height / 2 - vy * focal / depth;  // the gizmo's centre over the entity at the origin
    const std::size_t entities = f.s.active()->doc->entity_count(), steps = f.s.active()->undo->undo_count();
    canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"down", ex, ey, 1, 0, 0, false, false, true});
    for (int i = 1; i <= 5; ++i) canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"move", ex + 8.0f * static_cast<float>(i), ey, 1, 0, 0, false, false, true});
    canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"up", ex + 40, ey, 1, 0, 0, false, false, true});
    const auto x_of = [&](jage::scene::LocalId id) { return f.s.active()->doc->find(id)->components.at("Transform").find("position")->as_array()[0].as_double(); };
    const jage::scene::LocalId copy = f.s.primary();
    std::printf("    entities %zu -> %zu, original x %g, copy x %g, undo steps %zu -> %zu\n", entities, f.s.active()->doc->entity_count(), x_of(hero), copy != hero ? x_of(copy) : 0.0, steps, f.s.active()->undo->undo_count());
    JAGE_CHECK(f.s.active()->doc->entity_count() == entities + 1 && copy != hero && x_of(hero) == 0 && x_of(copy) > 0.01);
    JAGE_CHECK(f.s.active()->doc->find(copy)->name == "Hero Copy" && f.s.selection().size() == 1);
}

namespace {
// a Light on the Hero, its colour as "r,g,b,a" with three decimals
struct ColorFixture : ShellFixture {
    std::string hero;
    explicit ColorFixture(const char* tag) : ShellFixture(tag) {
        hero = s.primary().str();
        ok = ok && s.run("component.add", obj({{"id", j::Value(hero)}, {"type", j::Value("Light")}})).ok && app->frame(0.016f);
    }
    std::string color(std::string_view type = "Light") {
        const j::Value* c = s.active()->doc->find(jage::scene::LocalId::parse(hero))->components.at(std::string(type)).find("color");
        std::string out;
        char b[32];
        for (const j::Value& v : c->as_array()) { std::snprintf(b, sizeof b, "%s%.3f", out.empty() ? "" : ",", v.as_double()); out += b; }
        return out;
    }
    std::size_t steps() { return s.active()->undo->undo_count(); }
    j::Value set(j::Object args) {
        args.emplace_back("type", j::Value("Light"));
        args.emplace_back("field", j::Value("color"));
        const ed::CommandResult r = s.run("color.set", j::Value(std::move(args)));
        if (!r.ok) std::printf("    color.set: %s\n", r.error.c_str());
        return r.ok ? r.value : j::Value();
    }
    // JAGE_INSPECTOR_STILLS names a folder: the editor's picture is written there as PNG (evidence; nothing reads it)
    void still(const char* file) {
        const char* dir = std::getenv("JAGE_INSPECTOR_STILLS");
        if (dir == nullptr || *dir == 0) return;
        std::vector<std::uint8_t> pixels;
        std::string error;
        if (!app->screenshot(pixels, error)) { std::printf("    still %s: %s\n", file, error.c_str()); return; }
        jage::assets::Image img;
        img.width = app->main_window().width;
        img.height = app->main_window().height;
        img.pixels = std::move(pixels);
        const std::string out = p::join(dir, std::string(file) + ".png");
        if (p::write_file(out, jage::assets::encode_png(img))) std::printf("    wrote %s\n", out.c_str());
    }
    bool open_picker(std::string_view type = "Light") {
        jage::ui::Element* swatch = doc().root().find("color-swatch-" + std::string(type) + "-color");
        if (swatch == nullptr || !swatch->on_click) return false;
        swatch->on_click(*swatch);
        return app->frame(0.016f) && doc().root().find("color-picker") != nullptr;
    }
};
}  // namespace

JAGE_TEST(shell, color_set_takes_hex_hsv_rgb_alpha_and_hdr_intensity_each_as_one_undo_step) {
    ColorFixture f("color-set");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::size_t steps = f.steps();
    const j::Value hex = f.set({{"hex", j::Value("#FF8000")}});
    const std::string after_hex = f.color();
    const j::Value hsv = f.set({{"hsv", j::Value(j::Array{j::Value(120.0), j::Value(1.0), j::Value(0.5)})}, {"alpha", j::Value(0.25)}});
    const std::string after_hsv = f.color();
    const j::Value hdr = f.set({{"intensity", j::Value(2.0)}});
    const std::string after_hdr = f.color();
    const j::Value rgb = f.set({{"rgb", j::Value(j::Array{j::Value(3.0), j::Value(1.5), j::Value(0.0)})}});
    std::printf("    hex %s, hsv %s, intensity 2 %s, rgb %s, undo steps %zu -> %zu\n", after_hex.c_str(), after_hsv.c_str(), after_hdr.c_str(), f.color().c_str(), steps, f.steps());
    JAGE_CHECK(after_hex == "1.000,0.502,0.000,1.000" && hex.find("hex") != nullptr && hex.find("hex")->as_string() == "#FF8000");
    JAGE_CHECK(after_hsv == "0.000,0.500,0.000,0.250" && hsv.find("hex")->as_string() == "#008000");
    // four times a green at value 0.5 reads back as full green one stop up
    JAGE_CHECK(after_hdr == "0.000,2.000,0.000,0.250" && hdr.find("intensity")->as_double() == 1.0);
    // an HDR colour splits into the colour of its hue and an intensity
    JAGE_CHECK(f.color() == "3.000,1.500,0.000,0.250" && std::fabs(rgb.find("intensity")->as_double() - std::log2(3.0)) < 1e-9 && rgb.find("hex")->as_string() == "#FF8000");
    JAGE_CHECK(f.steps() == steps + 4 && f.s.run("edit.undo").ok && f.color() == after_hdr);
    JAGE_CHECK(f.set({{"hex", j::Value("#GG0000")}}).type() == j::Type::Null && f.steps() == steps + 3);
}

JAGE_TEST(shell, the_colour_picker_opens_from_the_swatch_and_a_drag_in_its_field_is_one_undo_step) {
    ColorFixture f("color-drag");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.open_picker());
    jage::ui::Element* field = f.doc().root().find("color-field");
    JAGE_CHECK(field != nullptr && f.doc().root().find("color-hue") != nullptr && f.doc().root().find("color-intensity") != nullptr);
    if (field == nullptr) return;
    const jage::ui::Rect r = field->box().world;
    const std::size_t steps = f.steps();
    using PE = jage::ui::PointerEvent;
    f.doc().pointer_down(PE{r.x + r.width * 0.9f, r.y + r.height * 0.9f, jage::ui::PointerButton::Left});
    for (int i = 1; i <= 4; ++i) f.doc().pointer_move(PE{r.x + r.width * (0.9f - 0.2f * static_cast<float>(i)), r.y + r.height * (0.9f - 0.2f * static_cast<float>(i)), jage::ui::PointerButton::Left});
    const std::size_t during = f.steps();
    f.doc().pointer_up(PE{r.x + r.width * 0.1f, r.y + r.height * 0.1f, jage::ui::PointerButton::Left});
    JAGE_CHECK(f.app->frame(0.016f));
    std::printf("    a drag across the field: %zu steps during it, %zu -> %zu after it, colour %s\n", during - steps, steps, f.steps(), f.color().c_str());
    JAGE_CHECK(during == steps && f.steps() == steps + 1 && f.color() != "1.000,1.000,1.000,1.000");
    // the picker stays open across the rebuild the edit made, and its hex field commits once at Enter
    jage::ui::Element* hex = f.doc().root().find("color-hex");
    JAGE_CHECK(hex != nullptr);
    if (hex == nullptr) return;
    f.doc().focus(hex);
    (void)f.doc().key_down(jage::ui::KeyEvent{jage::ui::Key::A, false, true});
    for (const char c : std::string_view("#00FF00")) f.doc().text_input(std::string(1, c));
    const std::size_t typed = f.steps();
    (void)f.doc().key_down(jage::ui::KeyEvent{jage::ui::Key::Enter});
    std::printf("    hex typed: %zu steps before Enter, colour %s\n", typed - steps - 1, f.color().c_str());
    JAGE_CHECK(typed == steps + 1 && f.steps() == steps + 2 && f.color() == "0.000,1.000,0.000,1.000");
}

// A press ends with "cancel" when its element or the focus goes away: the drag stops and commits nothing
JAGE_TEST(shell, a_cancelled_drag_in_the_colour_picker_commits_nothing_and_ends_the_drag) {
    ColorFixture f("color-cancel");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.open_picker());
    const std::size_t steps = f.steps();
    for (const char* name : {"color-field", "color-hue"}) {
        jage::ui::Element* e = f.doc().root().find(name);
        JAGE_CHECK(e != nullptr && e->on_pointer);
        if (e == nullptr || !e->on_pointer) return;
        const jage::ui::Rect r = e->box().world;
        e->on_pointer(*e, jage::ui::PointerEventRef{"down", r.x + r.width * 0.5f, r.y + r.height * 0.5f, 1});
        e->on_pointer(*e, jage::ui::PointerEventRef{"move", r.x + r.width * 0.2f, r.y + r.height * 0.2f, 1});
        e->on_pointer(*e, jage::ui::PointerEventRef{"cancel", r.x + r.width * 0.2f, r.y + r.height * 0.2f, 1});
        e->on_pointer(*e, jage::ui::PointerEventRef{"up", r.x + r.width * 0.2f, r.y + r.height * 0.2f, 1});
    }
    std::printf("    two cancelled drags: undo steps %zu -> %zu\n", steps, f.steps());
    JAGE_CHECK(f.steps() == steps);
    // the next press drags and commits as before
    jage::ui::Element* field = f.doc().root().find("color-field");
    if (field == nullptr) return;
    const jage::ui::Rect r = field->box().world;
    field->on_pointer(*field, jage::ui::PointerEventRef{"down", r.x + r.width * 0.5f, r.y + r.height * 0.5f, 1});
    field->on_pointer(*field, jage::ui::PointerEventRef{"up", r.x + r.width * 0.5f, r.y + r.height * 0.5f, 1});
    JAGE_CHECK(f.steps() == steps + 1);
}

JAGE_TEST(shell, the_colour_picker_shows_hdr_intensity_only_where_the_field_takes_it) {
    ColorFixture f("color-hdr");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(f.hero)}, {"type", j::Value("SpriteRenderer")}})).ok && f.app->frame(0.016f));
    JAGE_CHECK(f.open_picker("SpriteRenderer"));
    const bool tint = f.doc().root().find("color-intensity") != nullptr;
    JAGE_CHECK(f.open_picker("SpriteRenderer") == false && f.open_picker("Light"));
    const bool light = f.doc().root().find("color-intensity") != nullptr;
    (void)f.set({{"rgb", j::Value(j::Array{j::Value(4.0), j::Value(2.0), j::Value(0.5)})}});
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    f.still("colour-picker-light");
    // a material's emission in the Inspector takes an intensity too
    JAGE_CHECK(p::create_directories(p::join(f.root, "assets/materials")) && p::write_text(p::join(f.root, "assets/materials/glow.material.json"), R"({"format":"jage-material","version":2,"name":"glow","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"_EmissionColor":[3.0,1.2,0.3,1.0]}})"));
    f.s.assets()->scan();
    JAGE_CHECK(f.s.run("material.inspect", obj({{"path", j::Value("materials/glow.material.json")}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    jage::ui::Element* emission = f.doc().root().find("color-swatch-material-_EmissionColor");
    if (emission != nullptr && emission->on_click) emission->on_click(*emission);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    jage::ui::Element* glow = f.doc().root().find("material-properties");
    const bool material = glow != nullptr && glow->find("color-intensity") != nullptr;
    std::printf("    intensity field: sprite tint %d, light colour %d, material emission %d (%s)\n", tint, light, material, material ? glow->find("color-intensity")->text().c_str() : "-");
    JAGE_CHECK(!tint && light && material);
    // a taller window, so the Inspector has room for the open picker
    f.app->set_size(1440, 1600);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    f.still("colour-picker-material-emission");
}

JAGE_TEST(shell, recent_colours_list_the_last_set_colours_newest_first_and_a_click_sets_one) {
    ColorFixture f("color-recent");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    (void)f.set({{"hex", j::Value("#FF0000")}});
    (void)f.set({{"hex", j::Value("#0000FF")}});
    const ed::CommandResult recent = f.s.run("color.recent");
    std::string listed = recent.ok ? j::write_line(*recent.value.find("recent")) : std::string();
    if (!listed.empty()) listed.pop_back();
    std::printf("    recent: %s\n", listed.c_str());
    JAGE_CHECK(listed == "[[0.0,0.0,1.0,1.0],[1.0,0.0,0.0,1.0]]");
    JAGE_CHECK(f.app->frame(0.016f) && f.open_picker());
    jage::ui::Element* older = f.doc().root().find("color-recent-1");
    JAGE_CHECK(older != nullptr && older->on_click);
    if (older == nullptr || !older->on_click) return;
    const std::size_t steps = f.steps();
    older->on_click(*older);
    JAGE_CHECK(f.color() == "1.000,0.000,0.000,1.000" && f.steps() == steps + 1);
}

JAGE_TEST(shell, the_eyedropper_samples_the_clicked_pixel_of_the_scene_or_game_view) {
    ColorFixture f("color-eyedropper");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.open_picker());
    jage::ui::Element* drop = f.doc().root().find("color-eyedropper");
    jage::ui::Element* canvas = f.doc().root().find("viewport-canvas");
    JAGE_CHECK(drop != nullptr && drop->on_click && canvas != nullptr);
    if (drop == nullptr || !drop->on_click || canvas == nullptr) return;
    (void)f.set({{"hex", j::Value("#123456")}, {"alpha", j::Value(0.5)}});
    drop->on_click(*drop);
    const jage::ui::Rect r = canvas->box().world;
    const float cx = r.x + r.width / 2, cy = r.y + r.height / 4;
    const std::size_t steps = f.steps();
    const std::size_t entities = f.s.active()->doc->entity_count();
    canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"down", cx, cy, 1});
    canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"up", cx, cy, 1});
    const float scale = ed::scene_view(f.s).scale();
    const ed::CommandResult seen = f.s.run("color.sample", obj({{"view", j::Value("scene")}, {"x", j::Value(static_cast<double>(std::floor((cx - r.x) * scale)))}, {"y", j::Value(static_cast<double>(std::floor((cy - r.y) * scale)))}}));
    j::Array want = seen.ok ? seen.value.find("color")->as_array() : j::Array{};
    std::printf("    scene pick: field %s, pixel %s, undo steps %zu -> %zu\n", f.color().c_str(), seen.ok ? j::write_line(*seen.value.find("hex")).c_str() : seen.error.c_str(), steps, f.steps());
    const auto warned = [&](std::string_view text) { return std::ranges::any_of(f.s.console(), [&](const ed::ConsoleEntry& e) { return e.severity == jage::core::Severity::Warning && e.message == text; }); };
    if (!jage::test::require_native_backend("the eyedropper's sampled pixel")) {
        // no frame to sample: the click is used up, the field keeps its colour and the console says why
        JAGE_CHECK(!seen.ok && f.steps() == steps && f.color() == "0.071,0.204,0.337,0.500" && f.s.active()->doc->entity_count() == entities);
        JAGE_CHECK(warned("eyedropper: the scene view needs a native graphics backend"));
        JAGE_CHECK(f.s.run("window.show", obj({{"panel", j::Value("game")}})).ok && f.app->frame(0.016f) && f.app->frame(0.016f));
        jage::ui::Element* game = f.doc().root().find("game-canvas");
        JAGE_CHECK(game != nullptr && f.s.run("color.eyedropper", obj({{"type", j::Value("Light")}, {"field", j::Value("color")}})).ok);
        if (game == nullptr) return;
        const ed::GameView::Placement pl = ed::game_view(f.s).placement();
        game->on_pointer(*game, jage::ui::PointerEventRef{"down", pl.x + pl.width / 2, pl.y + pl.height / 2, 1});
        JAGE_CHECK(f.steps() == steps && f.color() == "0.071,0.204,0.337,0.500" && warned("eyedropper: the game view needs a native graphics backend"));
        return;
    }
    JAGE_CHECK(seen.ok && want.size() == 4 && f.steps() == steps + 1 && f.s.active()->doc->entity_count() == entities);
    if (want.size() == 4) {
        char b[64];
        std::snprintf(b, sizeof b, "%.3f,%.3f,%.3f,0.500", want[0].as_double(), want[1].as_double(), want[2].as_double());
        JAGE_CHECK(f.color() == b && f.color() != "0.071,0.204,0.337,0.500");
    }
    // the Game view
    JAGE_CHECK(f.s.run("window.show", obj({{"panel", j::Value("game")}})).ok && f.app->frame(0.016f) && f.app->frame(0.016f));
    jage::ui::Element* game = f.doc().root().find("game-canvas");
    JAGE_CHECK(game != nullptr && f.s.run("color.eyedropper", obj({{"type", j::Value("Light")}, {"field", j::Value("color")}})).ok);
    if (game == nullptr) return;
    const ed::GameView::Placement pl = ed::game_view(f.s).placement();
    std::uint32_t tw = 0, th = 0;
    float ts = 1;
    ed::game_view(f.s).target_size(tw, th, ts);
    const float gx = pl.x + pl.width / 2, gy = pl.y + pl.height / 2;
    game->on_pointer(*game, jage::ui::PointerEventRef{"down", gx, gy, 1});
    const ed::CommandResult shown = f.s.run("color.sample", obj({{"view", j::Value("game")}, {"x", j::Value(static_cast<double>(std::floor((gx - pl.x) / pl.width * static_cast<float>(tw))))}, {"y", j::Value(static_cast<double>(std::floor((gy - pl.y) / pl.height * static_cast<float>(th))))}}));
    std::printf("    game pick: field %s, pixel %s, undo steps %zu\n", f.color().c_str(), shown.ok ? j::write_line(*shown.value.find("hex")).c_str() : shown.error.c_str(), f.steps());
    JAGE_CHECK(shown.ok && f.steps() == steps + 2);
    if (shown.ok) {
        const j::Array& g = shown.value.find("color")->as_array();
        char b[64];
        std::snprintf(b, sizeof b, "%.3f,%.3f,%.3f,0.500", g[0].as_double(), g[1].as_double(), g[2].as_double());
        JAGE_CHECK(f.color() == b);
    }
}

namespace {
// JAGE_INSPECTOR_STILLS names a folder: the editor's picture is written there as PNG (evidence; nothing reads it)
void write_still(ShellFixture& f, const char* file) {
    const char* dir = std::getenv("JAGE_INSPECTOR_STILLS");
    if (dir == nullptr || *dir == 0) return;
    std::vector<std::uint8_t> pixels;
    std::string error;
    if (!f.app->screenshot(pixels, error)) { std::printf("    still %s: %s\n", file, error.c_str()); return; }
    jage::assets::Image img;
    img.width = f.app->main_window().width;
    img.height = f.app->main_window().height;
    img.pixels = std::move(pixels);
    const std::string out = p::join(dir, std::string(file) + ".png");
    if (p::write_file(out, jage::assets::encode_png(img))) std::printf("    wrote %s\n", out.c_str());
}
// the Hero with components added through component.add, the Inspector rebuilt and laid out
struct FieldsFixture : ShellFixture {
    std::string hero;
    explicit FieldsFixture(const char* tag) : ShellFixture(tag) { hero = s.primary().str(); }
    bool add(const char* type, j::Value value = j::Value()) {
        j::Object args{{"id", j::Value(hero)}, {"type", j::Value(type)}};
        if (!value.is_null()) args.emplace_back("value", std::move(value));
        return s.run("component.add", j::Value(std::move(args))).ok && frames();
    }
    bool frames() { return app->frame(0.016f) && app->frame(0.016f) && app->frame(0.016f); }
    jage::ui::Element* row(const std::string& name) { return doc().root().find("field-" + name); }
    std::string label(const std::string& name) { jage::ui::Element* r = row(name); return r != nullptr && r->child_count() > 0 ? r->child(0)->text() : std::string("<no row>"); }
    void click(jage::ui::Element& e) {
        const jage::ui::Rect r = e.box().world;
        using PE = jage::ui::PointerEvent;
        doc().pointer_down(PE{r.x + r.width / 2, r.y + r.height / 2, jage::ui::PointerButton::Left});
        doc().pointer_up(PE{r.x + r.width / 2, r.y + r.height / 2, jage::ui::PointerButton::Left});
    }
    jage::ui::Element* button_in(const std::string& name, std::string_view cls) {
        jage::ui::Element* r = row(name);
        jage::ui::Element* out = nullptr;
        if (r != nullptr) r->visit([&](jage::ui::Element& e) { if (out == nullptr && e.has_class(cls)) out = &e; });
        return out;
    }
    // the rows of an open picker below a field's row
    std::vector<std::string> picker_rows(const std::string& name) {
        std::vector<std::string> out;
        jage::ui::Element* r = row(name);
        jage::ui::Element* parent = r != nullptr ? r->parent() : nullptr;
        if (parent == nullptr) return out;
        for (std::size_t i = 0; i + 1 < parent->child_count(); ++i)
            if (parent->child(i) == r && parent->child(i + 1)->has_class("jage-picker")) parent->child(i + 1)->visit([&](jage::ui::Element& e) { if (e.has_class("jage-row")) out.push_back(e.text()); });
        return out;
    }
    std::size_t steps() { return s.active()->undo->undo_count(); }
};
}  // namespace

JAGE_TEST(shell, the_inspector_follows_play_and_keeps_only_the_typed_value) {
    FieldsFixture f("inspector-play");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto id = f.s.primary();
    for (const char* type : {"EveryKind", "Light", "Camera", "WideNumbers", "Tether", "RefLists"}) JAGE_CHECK(f.add(type));
    JAGE_CHECK(f.s.run("inspector.fold", obj({{"type", j::Value("Camera")}, {"folded", j::Value(true)}})).ok);
    JAGE_CHECK(f.s.run("play.start").ok && f.frames() && f.s.playing());
    if (!f.s.playing()) return;
    const auto live = f.s.play_entity(id);
    auto* script = f.s.world()->get<EveryKind>(live);
    auto* pose = f.s.world()->get<jage::scene::Transform>(live);
    JAGE_CHECK(script && pose);
    if (!script || !pose) return;
    const auto field = [&](const char* name) {
        jage::ui::Element* first = nullptr;
        if (auto* row = f.row(name)) row->visit([&](jage::ui::Element& e) { if (!first && e.type() == "TextField") first = &e; });
        return first;
    };
    const auto shows = [&](const char* name, const char* text) { const auto* e = field(name); return e && e->text() == text; };
    script->count = 5;
    pose->position.x = 12;
    JAGE_CHECK(f.app->frame(0.25f) && f.frames());
    write_still(f, "play-values");
    JAGE_CHECK(shows("EveryKind-count", "5") && shows("Transform-position", "12"));
    auto* panel = f.app->panel("inspector");
    auto* root = f.doc().root().find("panel-inspector");
    JAGE_CHECK(panel && root);
    if (!panel || !root) return;
    std::vector<jage::ui::Element*> fields;
    root->query(".jage-field", fields);
    const auto sample = [&](float dt) {
        std::int64_t elapsed = 0;
        for (int i = 0; i < 20; ++i) {
            script->count = 4 + i % 2;
            pose->position.x = 11.0f + static_cast<float>(i % 2);
            const auto start = p::monotonic_ns();
            panel->tick(f.s, *root, dt);
            elapsed += p::monotonic_ns() - start;
            (void)f.doc().update(0);
        }
        return static_cast<double>(elapsed) / 20000.0;
    };
    const auto due = sample(0.21f), between = sample(0.001f);
    std::printf("    Inspector with %zu rows, mean tick over 20 in us: refresh %.1f, between refreshes %.1f\n", fields.size(), due, between);
    script->count = 6;
    panel->tick(f.s, *root, 0.01f);
    JAGE_CHECK(shows("EveryKind-count", "5"));
    auto* count = field("EveryKind-count");
    JAGE_CHECK(count != nullptr);
    if (!count) return;
    f.doc().focus(count);
    (void)f.doc().key_down(jage::ui::KeyEvent{jage::ui::Key::A, false, true});
    f.doc().text_input("7");
    script->ratio = 0.25f;
    JAGE_CHECK(f.app->frame(0.25f) && f.doc().focused() == count && count->text() == "7" && count->caret() == 1);
    JAGE_CHECK(shows("EveryKind-ratio", "0.250") && f.s.play_changes().empty());
    (void)f.doc().key_down(jage::ui::KeyEvent{jage::ui::Key::Enter});
    f.doc().focus(nullptr);
    JAGE_CHECK(f.frames() && f.s.run("play.keep", obj({{"id", j::Value(f.hero)}, {"type", j::Value("EveryKind")}, {"field", j::Value("count")}})).ok);
    script = f.s.world()->get<EveryKind>(live);
    JAGE_CHECK(script && script->count == 7);
    if (!script) return;
    script->count = 8;
    JAGE_CHECK(f.s.run("play.pause").ok && f.app->frame(0.001f) && shows("EveryKind-count", "8"));
    script->count = 9;
    JAGE_CHECK(f.s.run("play.step").ok && f.app->frame(0.001f) && shows("EveryKind-count", "9"));
    JAGE_CHECK(f.s.run("play.stop").ok && f.frames() && shows("EveryKind-count", "7") && shows("Transform-position", "0"));
}

JAGE_TEST(shell, a_colour_row_is_one_wide_swatch_with_the_alpha_below_and_the_hdr_intensity_on_it) {
    ColorFixture f("colour-row");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    (void)f.set({{"rgb", j::Value(j::Array{j::Value(4.0), j::Value(2.0), j::Value(0.5)})}, {"alpha", j::Value(0.25)}});
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    write_still(f, "colour-row");
    jage::ui::Element* row = f.doc().root().find("field-Light-color");
    jage::ui::Element* swatch = f.doc().root().find("color-swatch-Light-color");
    JAGE_CHECK(row != nullptr && swatch != nullptr);
    if (row == nullptr || swatch == nullptr) return;
    std::size_t numbers = 0;
    std::string intensity;
    float alpha = -1, track = -1;
    row->visit([&](jage::ui::Element& e) {
        if (e.type() == "TextField") ++numbers;
        if (e.has_class("jage-color-field__intensity")) intensity = e.text();
        if (e.has_class("jage-color-field__alpha")) alpha = e.box().world.width;
        if (e.has_class("jage-color-field__alpha-track")) track = e.box().world.width;
    });
    const float value_column = row->box().world.width - row->child(0)->box().world.width;
    std::printf("    swatch %.0f of %.0f points, %zu number fields, written '%s', alpha bar %.0f of %.0f\n", static_cast<double>(swatch->box().world.width), static_cast<double>(value_column), numbers, intensity.c_str(), static_cast<double>(alpha), static_cast<double>(track));
    JAGE_CHECK(numbers == 0 && swatch->box().world.width > value_column * 0.8f && intensity == "Intensity 2.00" && track > 0 && std::fabs(alpha - track * 0.25f) <= 1.0f);
    // the picker it opens reads R, G, B and A
    JAGE_CHECK(f.open_picker());
    std::vector<std::string> labels;
    if (jage::ui::Element* picker = f.doc().root().find("color-picker")) picker->visit([&](jage::ui::Element& e) { if (e.has_class("jage-color-picker__label")) labels.push_back(e.text()); });
    JAGE_CHECK((labels == std::vector<std::string>{"H", "S", "V", "R", "G", "B", "A", "Intensity"}));
    write_still(f, "colour-row-picker");
}

JAGE_TEST(shell, inspector_labels_read_as_words_name_the_identifier_in_the_tooltip_and_are_not_cut) {
    FieldsFixture f("field-labels");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.add("MeshRenderer") && f.add("Light"));
    jage::ui::Element* row = f.row("MeshRenderer-shadow_casting_mode");
    std::printf("    labels: '%s', '%s', tooltip '%s'\n", f.label("MeshRenderer-shadow_casting_mode").c_str(), f.label("Light-shadow_strength").c_str(), row != nullptr ? row->child(0)->attribute("tooltip").c_str() : "-");
    JAGE_CHECK(f.label("MeshRenderer-shadow_casting_mode") == "Shadow Casting Mode" && f.label("Light-shadow_strength") == "Shadow Strength");
    JAGE_CHECK(row != nullptr && row->child(0)->attribute("tooltip").starts_with("shadow_casting_mode"));
    std::size_t cut = 0, labels = 0;
    std::string first_cut;
    f.doc().root().visit([&](jage::ui::Element& e) {
        if (!e.has_class("jage-field__label") || e.box().measured_width <= 0) return;
        ++labels;
        if (e.box().world.width + 0.5f < e.box().measured_width) { if (cut++ == 0) first_cut = e.text(); }
    });
    std::printf("    %zu labels, %zu cut%s%s\n", labels, cut, cut != 0 ? ", first: " : "", first_cut.c_str());
    JAGE_CHECK(labels > 20 && cut == 0);
    write_still(f, "labels");
}

JAGE_TEST(shell, inspector_cards_put_the_transform_first_and_keep_every_control_inside_at_each_dock_width) {
    FieldsFixture f("inspector-cards");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.add("MeshRenderer") && f.add("Light") && f.s.run("entity.rename", obj({{"id", j::Value(f.hero)}, {"name", j::Value("Lantern 1")}})).ok);
    for (const std::uint32_t width : {1440u, 1610u, 1060u}) {
        f.app->set_size(width, 900);
        JAGE_CHECK(f.frames());
        const auto panel = f.rect("panel-inspector"), transform = f.rect("component-Transform"), light = f.rect("component-Light");
        const auto right = panel.x + panel.width - 10;
        JAGE_CHECK(transform.y + transform.height + 4 <= light.y && transform.x >= panel.x + 8 && transform.x + transform.width <= right + 0.5f);
        const auto* axis = f.button_in("Transform-position", "jage-axis");
        const auto* number = f.button_in("Light-intensity", "jage-field__value");
        const auto* slider = f.button_in("Light-intensity", "jage-field__slider");
        const auto* asset = f.button_in("MeshRenderer-material", "jage-asset-field");
        JAGE_CHECK(axis != nullptr && number != nullptr && slider != nullptr && asset != nullptr);
        if (axis == nullptr || number == nullptr || slider == nullptr || asset == nullptr) return;
        const auto n = number->box().world, track = slider->box().world, a = asset->box().world, x = axis->box().world;
        std::printf("    inspector %.0f, card %.0f, axis %.0f x %.0f, number %.0f, slider %.0f, reference %.0f\n", static_cast<double>(panel.width), static_cast<double>(transform.width), static_cast<double>(x.width),
                    static_cast<double>(x.height), static_cast<double>(n.width), static_cast<double>(track.width), static_cast<double>(a.width));
        // the axis letter and its number share one frame
        JAGE_CHECK(axis->child(0)->text() == "X" && close_to(x.height, 22, 1) && close_to(axis->child(0)->box().world.x + axis->child(0)->box().world.width, axis->child(1)->box().world.x, 1));
        JAGE_CHECK(n.width >= 48 && track.width >= 40 && n.x + n.width <= track.x + 0.5f && track.x + track.width <= right);
        JAGE_CHECK(a.width >= 72 && a.x + a.width <= right);
        const auto label = f.row("MeshRenderer-material")->child(0)->box().world;
        JAGE_CHECK(width != 1060u ? close_to(a.y + a.height / 2, label.y + label.height / 2, 2) : a.y >= label.y + label.height - 0.5f);
        write_still(f, width == 1440u ? "cards" : width == 1610u ? "cards-wide" : "cards-narrow");
    }
}

// Bug: the menu button of a card took its room from the title, which read "Tr..." for Transform in a narrow dock.
JAGE_TEST(shell, inspector_card_titles_are_readable_in_full_and_the_menu_button_keeps_the_right_edge) {
    FieldsFixture f("card-titles");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.add("MeshRenderer") && f.add("CharacterSoundCue") && f.add("ParticleGraphSystem"));
    struct Card { const char* type; const char* title; int words; };
    const Card kCards[] = {{"Transform", "Transform", 1}, {"MeshRenderer", "Mesh Renderer", 2}, {"CharacterSoundCue", "Character Sound Cue", 3}, {"ParticleGraphSystem", "Particle Graph System", 3}};
    for (const std::uint32_t width : {1440u, 640u}) {  // the default layout, and the window of the shell's picture
        f.app->set_size(width, width == 640u ? 400 : 900);
        JAGE_CHECK(f.frames());
        float line = 0, button = 0;
        for (const Card& c : kCards) {
            const auto find = [&](const char* what) { return f.doc().root().find(what + std::string(c.type)); };
            const jage::ui::Element *head = find("foldout-"), *title = head != nullptr ? head->child(1) : nullptr, *menu = find("menu-"), *remove = find("remove-");
            JAGE_CHECK(head != nullptr && title != nullptr && menu != nullptr && remove != nullptr);
            if (head == nullptr || title == nullptr || menu == nullptr || remove == nullptr) return;
            const jage::ui::LayoutBox& t = title->box();
            const jage::ui::Rect h = head->box().world, m = menu->box().world, r = remove->box().world, tools = menu->parent()->box().world;
            if (line == 0) { line = t.measured_height; button = m.width; }
            const float inner_w = t.world.width - title->style().horizontal_padding_border(), inner_h = t.world.height - title->style().vertical_padding_border();
            const auto lines = std::lround(t.measured_height / line);
            std::printf("    %u: %s, card %.0f, title %.1f of %.1f in %ld lines, menu %.0f\n", width, c.title, static_cast<double>(h.width), static_cast<double>(inner_w), static_cast<double>(t.measured_width), lines,
                        static_cast<double>(m.width));
            // the whole text is inside its box, and no line ends within a word
            JAGE_CHECK(title->text() == c.title && t.measured_width > 0 && t.measured_width <= inner_w + 0.5f && t.measured_height <= inner_h + 0.5f && lines <= c.words);
            JAGE_CHECK(head->attribute("tooltip").ends_with(c.type) && t.world.x + t.world.width <= m.x + 0.5f);
            JAGE_CHECK(m.width >= 20 && close_to(m.width, button) && close_to(m.x + m.width, tools.x + tools.width) && h.x + h.width - (m.x + m.width) <= 10);
            // Remove stands beside it where there is room; the menu holds it too
            const bool beside = r.y < tools.y + tools.height - 0.5f;
            JAGE_CHECK(beside ? r.x + r.width <= m.x + 0.5f && r.x + 0.5f >= t.world.x + t.world.width : width == 640u);
        }
        write_still(f, width == 640u ? "card-titles-narrow" : "card-titles");
    }
}

JAGE_TEST(shell, inspector_groups_of_a_light_and_a_renderer_fold_without_an_undo_step) {
    FieldsFixture f("inspector-groups");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.add("Light") && f.add("MeshRenderer"));
    for (const char* group : {"Light-Shadows", "Light-Advanced", "MeshRenderer-Level of Detail", "MeshRenderer-Visibility", "MeshRenderer-Sorting"}) JAGE_CHECK(f.doc().root().find("foldout-" + std::string(group)) != nullptr);
    jage::ui::Element* group = f.doc().root().find("foldout-Light-Advanced");
    JAGE_CHECK(group != nullptr && f.row("Light-color_temperature") != nullptr && f.row("Light-shadow_strength") != nullptr);
    if (group == nullptr) return;
    // the materials stand with the material, above the groups
    JAGE_CHECK(f.rect("field-MeshRenderer-materials").y > f.rect("field-MeshRenderer-material").y && f.rect("field-MeshRenderer-materials").y < f.rect("field-MeshRenderer-layers").y);
    const auto steps = f.steps();
    JAGE_CHECK(group->child(0)->on_click != nullptr);
    group->child(0)->on_click(*group->child(0));
    JAGE_CHECK(f.frames() && f.row("Light-color_temperature") == nullptr && f.row("Light-shadow_strength") != nullptr && f.steps() == steps);
    JAGE_CHECK(f.s.run("inspector.fold", obj({{"type", j::Value("Light/Advanced")}, {"folded", j::Value(false)}})).ok && f.frames() && f.row("Light-color_temperature") != nullptr && f.steps() == steps);
}

// What a library's document shows in the Inspector: one slider and a line, both from these numbers.
struct OwnDocument {
    std::uint64_t revision = 0;
    double value = 0.25;
    const char* line = "first";
    int builds = 0;
};
OwnDocument g_own;
void build_own_document(ed::Session&, jage::ui::Element& parent) {
    ++g_own.builds;
    auto label = std::make_unique<jage::ui::Element>("Label");
    label->set_name("own-line");
    label->set_text(g_own.line);
    parent.add(std::move(label));
    auto slider = std::make_unique<jage::ui::Element>("Slider");
    slider->set_name("own-slider");
    slider->set_value(g_own.value);
    parent.add(std::move(slider));
}
JAGE_EDITOR_INSPECTOR_CONTENT("test-own-document", [](ed::Session&) { return g_own.revision; }, &build_own_document);

JAGE_TEST(shell, the_inspector_shows_a_librarys_document_until_an_object_is_chosen) {
    FieldsFixture f("inspector-own-document");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.add("Light") && f.frames() && f.row("Light-color_temperature") != nullptr);
    const auto find = [&](const char* name) { return f.doc().root().find(name); };
    const std::vector<jage::scene::LocalId> chosen = f.s.selection();
    g_own = {.revision = 1};
    JAGE_CHECK(!ed::show_in_inspector(f.s, "nobody") && f.s.inspected_content.empty());
    JAGE_CHECK(ed::show_in_inspector(f.s, "test-own-document") && f.frames());
    // the document stands there, the object stays chosen
    JAGE_CHECK(find("own-slider") != nullptr && find("own-slider")->value() == 0.25 && f.row("Light-color_temperature") == nullptr && f.s.selection() == chosen && f.s.primary().valid());
    std::string error;
    JAGE_CHECK(!f.s.lock_inspector(error) && error.find("cannot be locked") != std::string::npos);
    // nothing is built again until its number changes
    const int builds = g_own.builds;
    JAGE_CHECK(f.frames() && g_own.builds == builds);
    g_own = {.revision = 2, .value = 0.75, .line = "second", .builds = builds};
    JAGE_CHECK(f.frames() && g_own.builds > builds && find("own-slider") != nullptr && find("own-slider")->value() == 0.75 && find("own-line")->text() == "second");
    // the same object chosen again takes the Inspector back
    f.s.select(chosen, chosen.back());
    JAGE_CHECK(f.frames() && find("own-slider") == nullptr && f.row("Light-color_temperature") != nullptr && f.s.inspected_content.empty());
    // a document that was closed shows nothing of its own
    JAGE_CHECK(ed::show_in_inspector(f.s, "test-own-document") && f.frames() && find("own-slider") != nullptr);
    g_own.revision = 0;
    JAGE_CHECK(f.frames() && find("own-slider") == nullptr && f.row("Light-color_temperature") != nullptr);
    JAGE_CHECK(f.s.lock_inspector(error));
}

JAGE_TEST(shell, inspector_keeps_the_selection_and_its_prefab_above_the_scrolling_cards) {
    FieldsFixture f("inspector-prefab");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::string scene = f.s.active()->name;
    JAGE_CHECK(f.s.run("scene.new", obj({{"name", j::Value("Lantern")}, {"prefab", j::Value(true)}})).ok);
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Lantern")}})).ok && f.s.run("scene.save").ok && f.s.run("scene.activate", obj({{"name", j::Value(scene)}})).ok);
    JAGE_CHECK(f.s.run("prefab.instantiate", obj({{"name", j::Value("Lantern 1")}, {"path", j::Value("prefabs/Lantern")}})).ok && f.frames());
    const auto find = [&](const char* name) { return f.doc().root().find(name); };
    const jage::ui::Element* header = find("inspector-entity");
    const jage::ui::Element *badge = find("inspector-prefab-badge"), *path = find("inspector-prefab-path"), *bar = find("inspector-prefab-bar"), *revert = find("prefab-revert-btn");
    JAGE_CHECK(header != nullptr && badge != nullptr && path != nullptr && bar != nullptr && revert != nullptr);
    if (header == nullptr || badge == nullptr || path == nullptr || bar == nullptr || revert == nullptr) return;
    JAGE_CHECK(badge->text() == "Prefab" && path->text() == "prefabs/Lantern" && bar->parent() == header);
    const auto h = header->box().world;
    JAGE_CHECK(f.rect("inspector-scroll").y >= h.y + h.height);
    for (const auto& b : bar->children()) JAGE_CHECK(b->box().world.x >= h.x && b->box().world.x + b->box().world.width <= h.x + h.width);
    // a button that is off keeps readable letters
    JAGE_CHECK(!revert->enabled() && revert->style().opacity == 1);
    write_still(f, "cards-prefab");
}

JAGE_TEST(shell, open_in_blender_stands_in_a_renderer_card_only_for_a_model_of_the_project) {
    AssetFieldProject pr("renderer-blender");
    if (!pr.ok) return;
    const auto button = [&] { return pr.f.doc().root().find("inspector-action-blender-open"); };
    JAGE_CHECK(pr.renderer(j::Value(), j::Value(pr.materials[0]), j::Value(j::Array{})) && pr.f.app->frame(0.016f) && button() == nullptr);
    JAGE_CHECK(pr.renderer(j::Value(pr.mesh), j::Value(pr.materials[0]), j::Value(j::Array{})) && pr.f.app->frame(0.016f) && button() != nullptr);
    // the button's command names the entity, and on a prefab instance, whose renderer stands in the prefab, the model
    const j::Value renderer = obj({{"mesh", j::Value(pr.mesh)}});
    const auto asked = [&] {
        j::Value params;
        for (const ed::InspectorAction& a : ed::inspector_action_registry.all())
            if (a.id == "blender-open") JAGE_CHECK(a.params(pr.f.s, pr.f.s.primary().str(), renderer, params));
        return params;
    };
    const j::Value here = asked();
    JAGE_CHECK(here.find("id") != nullptr && here.find("id")->as_string() == pr.f.s.primary().str() && here.find("path") == nullptr);
    const std::string scene = pr.f.s.active()->name;
    JAGE_CHECK(pr.f.s.run("scene.new", obj({{"name", j::Value("Crate")}, {"prefab", j::Value(true)}})).ok && pr.f.s.run("entity.create", obj({{"name", j::Value("Crate")}})).ok);
    JAGE_CHECK(pr.f.s.run("component.add", obj({{"id", j::Value(pr.f.s.primary().str())}, {"type", j::Value("MeshRenderer")}, {"value", renderer}})).ok && pr.f.s.run("scene.save").ok);
    JAGE_CHECK(pr.f.s.run("scene.activate", obj({{"name", j::Value(scene)}})).ok && pr.f.s.run("prefab.instantiate", obj({{"name", j::Value("Crate 1")}, {"path", j::Value("prefabs/Crate")}})).ok);
    JAGE_CHECK(pr.f.app->frame(0.016f) && button() != nullptr);
    const j::Value model = asked();
    JAGE_CHECK(model.find("path") != nullptr && model.find("path")->as_string() == "models/cube.gltf" && model.find("id") == nullptr);
}

JAGE_TEST(shell, a_material_field_lists_only_materials_and_a_mesh_field_only_meshes_by_name) {
    AssetFieldProject pr("typed-picker");
    if (!pr.ok) return;
    JAGE_CHECK(pr.renderer(j::Value(pr.mesh), j::Value(pr.materials[0]), j::Value(j::Array{})));
    const auto open = [&](const std::string& name) {
        jage::ui::Element* r = pr.f.doc().root().find("field-" + name);
        jage::ui::Element* pick = nullptr;
        if (r != nullptr) r->visit([&](jage::ui::Element& e) { if (pick == nullptr && e.has_class("jage-asset-picker")) pick = &e; });
        if (pick == nullptr || !pick->on_click) return std::vector<std::string>{};
        pick->on_click(*pick);
        (void)pr.f.app->frame(0.016f);
        std::vector<std::string> rows;
        jage::ui::Element* parent = r->parent();
        for (std::size_t i = 0; i + 1 < parent->child_count(); ++i)
            if (parent->child(i) == r && parent->child(i + 1)->has_class("jage-picker")) parent->child(i + 1)->visit([&](jage::ui::Element& e) { if (e.has_class("jage-row")) rows.push_back(e.text()); });
        return rows;
    };
    const std::vector<std::string> materials = open("MeshRenderer-material");
    std::string listed;
    for (const std::string& m : materials) listed += (listed.empty() ? "" : ",") + m;
    std::printf("    material picker: %s\n", listed.c_str());
    JAGE_CHECK((materials == std::vector<std::string>{"brass", "deck", "glass", "hull", "paint", "rope", "rust", "sail", "wood"}));
    write_still(pr.f, "picker-material");
    const std::vector<std::string> meshes = open("MeshRenderer-mesh");
    std::printf("    mesh picker: %s\n", meshes.empty() ? "-" : meshes[0].c_str());
    JAGE_CHECK((meshes == std::vector<std::string>{"Cube (cube)"}));
}

JAGE_TEST(shell, an_entity_reference_shows_the_entity_name_and_picks_from_the_scene) {
    FieldsFixture f("entity-ref");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const ed::CommandResult v = f.s.run("entity.create", obj({{"name", j::Value("Villain")}}));
    const std::string villain = v.ok ? v.value.find("created")->as_string() : std::string();
    JAGE_CHECK(f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(f.hero)})}})).ok);
    JAGE_CHECK(f.add("EveryKind", obj({{"target", j::Value(villain)}})));
    jage::ui::Element* row = f.row("EveryKind-target");
    const auto shown = [&] { jage::ui::Element* r = f.row("EveryKind-target"); return r != nullptr && r->child_count() > 1 && r->child(1)->child_count() > 1 ? r->child(1)->child(1)->text() : std::string("<none>"); };
    std::printf("    target shows '%s'\n", shown().c_str());
    write_still(f, "entity-reference-row");
    JAGE_CHECK(row != nullptr && shown() == "Villain");
    jage::ui::Element* pick = f.button_in("EveryKind-target", "jage-asset-picker");
    JAGE_CHECK(pick != nullptr && pick->on_click);
    if (pick == nullptr || !pick->on_click) return;
    pick->on_click(*pick);
    JAGE_CHECK(f.app->frame(0.016f));
    const std::vector<std::string> rows = f.picker_rows("EveryKind-target");
    std::string listed;
    for (const std::string& r : rows) listed += (listed.empty() ? "" : ",") + r;
    std::printf("    entity picker: %s\n", listed.c_str());
    JAGE_CHECK((rows == std::vector<std::string>{"None", "Hero", "Villain"}));
    write_still(f, "entity-reference");
    const std::size_t steps = f.steps();
    jage::ui::Element* hero_row = nullptr;
    for (std::size_t i = 0; i + 1 < row->parent()->child_count(); ++i)
        if (row->parent()->child(i) == row) row->parent()->child(i + 1)->visit([&](jage::ui::Element& e) { if (hero_row == nullptr && e.has_class("jage-row") && e.text() == "Hero") hero_row = &e; });
    JAGE_CHECK(hero_row != nullptr && hero_row->on_click);
    if (hero_row == nullptr || !hero_row->on_click) return;
    hero_row->on_click(*hero_row);
    JAGE_CHECK(f.frames());
    const j::Value* target = f.s.active()->doc->find(jage::scene::LocalId::parse(f.hero))->components.at("EveryKind").find("target");
    JAGE_CHECK(target != nullptr && target->as_string() == f.hero && shown() == "Hero" && f.steps() == steps + 1);
}

JAGE_TEST(shell, a_layer_mask_is_a_menu_of_the_project_layer_names_with_everything_and_nothing) {
    FieldsFixture f("layer-mask");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.add("Light"));
    JAGE_CHECK(f.s.run("render_layers.rename", obj({{"bit", j::Value(3)}, {"name", j::Value("Water")}})).ok && f.s.run("render_layers.rename", obj({{"bit", j::Value(0)}, {"name", j::Value("Ground")}})).ok == false);
    JAGE_CHECK(f.s.run("property.set", obj({{"type", j::Value("Light")}, {"field", j::Value("kind")}, {"value", j::Value("Spot")}})).ok && f.frames());
    const auto mask = [&] {
        jage::ui::Element* b = f.button_in("Light-layers", "jage-mask-field");
        jage::ui::Element* l = b != nullptr && b->child_count() > 0 ? b->child(0) : nullptr;
        return l != nullptr ? std::string(l->text()) : b != nullptr ? std::string(b->text()) : std::string("<no mask button>");
    };
    const auto layers = [&] { return f.s.active()->doc->find(jage::scene::LocalId::parse(f.hero))->components.at("Light").find("layers")->as_int(); };
    std::printf("    layers %lld shows '%s'\n", static_cast<long long>(layers()), mask().c_str());
    JAGE_CHECK(mask() == "Everything");
    const std::size_t steps = f.steps();
    const auto choose = [&](const char* item) {
        jage::ui::Element* b = f.button_in("Light-layers", "jage-mask-field");
        if (b == nullptr) return false;
        f.click(*b);
        if (!f.app->frame(0.016f) || !f.doc().menu().is_open()) return false;
        jage::ui::Element* rowe = f.doc().root().find(std::string("menu-item-") + item);
        if (rowe == nullptr) return false;
        f.click(*rowe);
        return f.frames();
    };
    JAGE_CHECK(choose("mask-nothing") && layers() == 0 && mask() == "Nothing");
    JAGE_CHECK(choose("mask-bit-3") && layers() == 8 && mask() == "Water");
    JAGE_CHECK(choose("mask-bit-0") && layers() == 9 && mask() == "Default, Water" && f.steps() == steps + 3);
    std::printf("    after Nothing, Water, Default: %lld '%s', undo steps %zu -> %zu\n", static_cast<long long>(layers()), mask().c_str(), steps, f.steps());
    if (jage::ui::Element* b = f.button_in("Light-layers", "jage-mask-field")) { f.click(*b); (void)f.app->frame(0.016f); (void)f.app->frame(0.016f); }
    write_still(f, "layer-mask");
}

JAGE_TEST(shell, fields_the_kind_does_not_use_are_hidden) {
    FieldsFixture f("kind-fields");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.add("Light"));
    const auto has = [&](const char* name) { return f.row(std::string("Light-") + name) != nullptr; };
    const bool point = has("range") && !has("spot_angle") && !has("spot_blend") && !has("source_angle");
    write_still(f, "light-point");
    JAGE_CHECK(f.s.run("property.set", obj({{"type", j::Value("Light")}, {"field", j::Value("kind")}, {"value", j::Value("Spot")}})).ok && f.frames());
    const bool spot = has("range") && has("spot_angle") && has("spot_blend");
    JAGE_CHECK(f.s.run("property.set", obj({{"type", j::Value("Light")}, {"field", j::Value("kind")}, {"value", j::Value("Directional")}})).ok && f.frames());
    const bool directional = !has("range") && !has("spot_angle") && !has("unit") && has("source_angle");
    std::printf("    point %d, spot %d, directional %d\n", point, spot, directional);
    JAGE_CHECK(point && spot && directional);
    JAGE_CHECK(f.add("Camera"));
    const bool perspective = f.row("Camera-fov") != nullptr && f.row("Camera-ortho_size") == nullptr;
    JAGE_CHECK(f.s.run("property.set", obj({{"type", j::Value("Camera")}, {"field", j::Value("orthographic")}, {"value", j::Value(true)}})).ok && f.frames());
    JAGE_CHECK(perspective && f.row("Camera-fov") == nullptr && f.row("Camera-ortho_size") != nullptr);
}

JAGE_TEST(shell, a_slider_over_more_than_three_decades_is_logarithmic) {
    FieldsFixture f("log-slider");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.add("Light"));
    const auto slider = [&](const char* name) {
        jage::ui::Element* r = f.row(std::string("Light-") + name);
        jage::ui::Element* out = nullptr;
        if (r != nullptr) r->visit([&](jage::ui::Element& e) { if (out == nullptr && e.type() == "Slider") out = &e; });
        return out;
    };
    jage::ui::Element* intensity = slider("intensity");
    jage::ui::Element* strength = slider("shadow_strength");
    JAGE_CHECK(intensity != nullptr && strength != nullptr);
    if (intensity == nullptr || strength == nullptr) return;
    // 0 to 10^11 counted from 0.01 is 13 decades
    const double now = f.s.active()->doc->find(jage::scene::LocalId::parse(f.hero))->components.at("Light").find("intensity")->as_double();
    const double expected = std::log10(1 + now / 1e11 * (1e13 - 1)) / 13;
    std::printf("    intensity %.2f sits at %.3f of its slider (%s, expected %.3f; linear %.2g), shadow strength scale '%s'\n", now, intensity->value(), intensity->attribute("data-scale").c_str(), expected, now / 1e11, strength->attribute("data-scale").c_str());
    JAGE_CHECK(intensity->attribute("data-scale") == "log" && strength->attribute("data-scale").empty() && std::fabs(intensity->value() - expected) < 1e-3);
    const jage::ui::Rect r = intensity->box().world;
    using PE = jage::ui::PointerEvent;
    f.doc().pointer_down(PE{r.x + r.width / 2, r.y + r.height / 2, jage::ui::PointerButton::Left});
    f.doc().pointer_up(PE{r.x + r.width / 2, r.y + r.height / 2, jage::ui::PointerButton::Left});
    JAGE_CHECK(f.frames());
    const double v = f.s.active()->doc->find(jage::scene::LocalId::parse(f.hero))->components.at("Light").find("intensity")->as_double();
    std::printf("    a press at the middle sets %.1f (a linear slider: 5e10)\n", v);
    JAGE_CHECK(v > 1e3 && v < 1e6);
    write_still(f, "log-slider");
}

// A project with a Lit material that takes brick.png as its base map, and two textures and a second material beside it.
struct MaterialFixture : FieldsFixture {
    std::string brick, moss, file;
    bool ready = false;
    explicit MaterialFixture(const char* tag) : FieldsFixture(tag) {
        if (!ok) return;
        jage::assets::Image img;
        img.width = img.height = 4;
        img.pixels.assign(64, 200);
        file = p::join(root, "assets/materials/brick.material.json");
        bool written = p::create_directories(p::join(root, "assets/textures")) && p::create_directories(p::join(root, "assets/materials"));
        written = written && p::write_file(p::join(root, "assets/textures/brick.png"), jage::assets::encode_png(img)) && p::write_file(p::join(root, "assets/textures/moss.png"), jage::assets::encode_png(img));
        written = written && p::write_text(file, R"({"format":"jage-material","version":2,"name":"brick","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"_Metallic":0.25},"textures":{"_BaseMap":"textures/brick.png"}})");
        written = written && p::write_text(p::join(root, "assets/materials/slate.material.json"), R"({"format":"jage-material","version":2,"name":"slate","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{}})");
        JAGE_CHECK(written);
        s.assets()->scan();
        const auto b = s.assets()->find_path("textures/brick.png");
        const auto m = s.assets()->find_path("textures/moss.png");
        if (b != nullptr) brick = b->id.str();
        if (m != nullptr) moss = m->id.str();
        ready = written && !brick.empty() && !moss.empty() && frames();
        JAGE_CHECK(ready);
    }
    std::string text() { std::string t; (void)p::read_text(file, t); return t; }
    j::Value material() {
        const ed::CommandResult r = s.run("material.get", obj({{"path", j::Value("materials/brick.material.json")}}));
        return r.ok ? r.value : j::Value();
    }
    std::string slot(const char* name) {
        const j::Value m = material();
        const j::Value* t = m.find("textures") != nullptr ? m.find("textures")->find(name) : nullptr;
        return t != nullptr ? t->as_string() : std::string();
    }
    double metallic() {
        const j::Value m = material();
        const j::Value* v = m.find("properties") != nullptr ? m.find("properties")->find("_Metallic") : nullptr;
        return v != nullptr ? v->as_double() : -1;
    }
    // the Project window opens the materials folder; a click on brick's row selects it
    bool select_in_project() {
        s.asset_selection = "materials/brick.material.json";
        ++s.asset_reveals;
        s.touch();
        if (!frames()) return false;
        jage::ui::Element* list = doc().root().find("assets-list");
        jage::ui::Element* hit = nullptr;
        const auto names = [](jage::ui::Element& row) { for (std::size_t i = 0; i < row.child_count(); ++i) if (row.child(i)->text() == "brick.material.json") return true; return false; };
        if (list != nullptr) list->visit([&](jage::ui::Element& e) { if (hit == nullptr && e.has_class("jage-row") && names(e)) hit = &e; });
        if (hit == nullptr) return false;
        click(*hit);
        return frames();
    }
};

JAGE_TEST(shell, a_material_selected_in_the_project_shows_in_the_inspector_with_its_properties_and_texture_slots) {
    MaterialFixture f("material-inspector");
    if (!f.ready) return;
    JAGE_CHECK(f.select_in_project());
    jage::ui::Element* props = f.doc().root().find("material-properties");
    jage::ui::Element* textures = f.doc().root().find("material-textures");
    std::vector<std::string> slots;
    if (textures != nullptr) textures->visit([&](jage::ui::Element& e) { if (e.name().starts_with("field-material-textures.")) slots.push_back(e.name().substr(24) + "=" + std::string(e.child(0)->text())); });
    std::string line;
    for (const std::string& x : slots) line += " " + x;
    std::printf("    inspector: properties %d, entity selection %zu, slots%s\n", props != nullptr, f.s.selection().size(), line.c_str());
    JAGE_CHECK(props != nullptr && f.row("material-_Metallic") != nullptr && f.row("material-temporal_response") != nullptr && f.s.selection().empty());
    JAGE_CHECK(slots.size() >= 9 && slots[0] == "_BaseMap=Base Map" && std::find(slots.begin(), slots.end(), "_BumpMap=Bump Map") != slots.end() && std::find(slots.begin(), slots.end(), "_MetallicGlossMap=Metallic Gloss Map") != slots.end());
    jage::ui::Element* base = f.row("material-textures._BaseMap");
    jage::ui::Element* name = nullptr;
    if (base != nullptr) base->visit([&](jage::ui::Element& e) { if (name == nullptr && e.has_class("jage-asset-field__name")) name = &e; });
    JAGE_CHECK(name != nullptr && name->text() == "brick");
    write_still(f, "material-inspector");
    // the slot's picker lists the project's textures only, by name; a pick writes the texture's id into the file
    jage::ui::Element* pick = f.button_in("material-textures._BaseMap", "jage-asset-picker");
    JAGE_CHECK(pick != nullptr);
    if (pick == nullptr) return;
    f.click(*pick);
    JAGE_CHECK(f.frames());
    const std::vector<std::string> listed = f.picker_rows("material-textures._BaseMap");
    line.clear();
    for (const std::string& x : listed) line += " " + x;
    std::printf("    base map picker:%s\n", line.c_str());
    write_still(f, "material-texture-picker");
    JAGE_CHECK(std::find(listed.begin(), listed.end(), "moss") != listed.end() && std::find(listed.begin(), listed.end(), "brick") != listed.end() && std::find(listed.begin(), listed.end(), "slate") == listed.end());
    jage::ui::Element* moss_row = nullptr;
    if (jage::ui::Element* r = f.row("material-textures._BaseMap"); r != nullptr && r->parent() != nullptr) r->parent()->visit([&](jage::ui::Element& e) { if (moss_row == nullptr && e.has_class("jage-row") && e.text() == "moss") moss_row = &e; });
    JAGE_CHECK(moss_row != nullptr);
    if (moss_row != nullptr && moss_row->on_click) moss_row->on_click(*moss_row);
    JAGE_CHECK(f.frames());
    std::printf("    after the pick: _BaseMap %s (moss %s)\n", f.slot("_BaseMap").c_str(), f.moss.c_str());
    JAGE_CHECK(f.slot("_BaseMap") == f.moss);
    // an entity selected takes the Inspector back
    JAGE_CHECK(f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(f.hero)})}})).ok && f.frames());
    JAGE_CHECK(f.doc().root().find("material-properties") == nullptr && f.doc().root().find("inspector-name") != nullptr);
}

JAGE_TEST(shell, the_inspector_names_what_a_material_s_shader_does_not_know) {
    MaterialFixture f("material-names");
    if (!f.ready) return;
    const auto said = [&] {
        std::vector<std::string> out;
        f.doc().root().visit([&](jage::ui::Element& e) { if (e.name() == "material-issue") out.emplace_back(e.text()); });
        return out;
    };
    const auto show = [&](const char* properties) {
        JAGE_CHECK(p::write_text(f.file, std::string(R"({"format":"jage-material","version":2,"name":"brick","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{)") + properties + R"(},"textures":{"_BaseMap":"textures/brick.png"}})"));
        JAGE_CHECK(f.s.run("material.inspect", obj({{"path", j::Value("materials/brick.material.json")}})).ok && f.frames());
        return said();
    };
    JAGE_CHECK(show("\"_Metallic\":0.25").empty());
    const std::vector<std::string> typo = show("\"_Metalic\":0.25");
    for (const std::string& s : typo) std::printf("    %s\n", s.c_str());
    const std::string line = "unknown property \"_Metalic\" of shader Lit, ignored: the closest known name is \"_Metallic\"";
    JAGE_CHECK(typo == std::vector<std::string>{line});
    write_still(f, "material-names");
    // the same for an agent, and the file keeps the value
    const j::Value m = f.material();
    const j::Value* issues = m.find("issues");
    JAGE_CHECK(issues != nullptr && issues->type() == j::Type::Array && issues->as_array().size() == 1 && issues->as_array()[0].as_string() == line);
    JAGE_CHECK(f.text().find("\"_Metalic\":0.25") != std::string::npos);
    JAGE_CHECK(show("\"_Metallic\":0.25").empty());
}

JAGE_TEST(shell, a_material_edit_is_one_undo_step_and_redo_restores_it) {
    MaterialFixture f("material-undo");
    if (!f.ready) return;
    JAGE_CHECK(f.s.run("material.inspect", obj({{"path", j::Value("materials/brick.material.json")}})).ok && f.frames());
    const std::size_t steps = f.steps();
    // a typed value in the Inspector
    jage::ui::Element* metal = nullptr;
    if (jage::ui::Element* r = f.row("material-_Metallic")) r->visit([&](jage::ui::Element& e) { if (metal == nullptr && e.type() == "TextField") metal = &e; });
    JAGE_CHECK(metal != nullptr);
    if (metal == nullptr) return;
    metal->set_text("0.75");
    metal->on_change(*metal);
    JAGE_CHECK(f.frames());
    // a drag: its changes join one step
    for (const double v : {0.5, 0.6, 0.7}) JAGE_CHECK(f.s.run("material.set", obj({{"path", j::Value("materials/brick.material.json")}, {"field", j::Value("_Smoothness")}, {"value", j::Value(v)}, {"merge", j::Value(v != 0.5)}})).ok);
    // a texture slot
    JAGE_CHECK(f.s.run("material.set", obj({{"path", j::Value("materials/brick.material.json")}, {"field", j::Value("textures._BumpMap")}, {"value", j::Value(f.moss)}})).ok && f.frames());
    const std::size_t after = f.steps();
    const std::string edited = f.text();
    std::printf("    undo steps %zu -> %zu, metallic %.2f, bump %s\n", steps, after, f.metallic(), f.slot("_BumpMap").c_str());
    JAGE_CHECK(after == steps + 3 && f.metallic() == 0.75 && f.slot("_BumpMap") == f.moss);
    JAGE_CHECK(f.s.run("edit.undo").ok && f.frames() && f.slot("_BumpMap").empty());
    JAGE_CHECK(f.s.run("edit.undo").ok && f.frames() && f.text().find("_Smoothness") == std::string::npos);
    JAGE_CHECK(f.s.run("edit.undo").ok && f.frames() && f.metallic() == 0.25);
    std::printf("    after three undos: metallic %.2f, bump '%s'\n", f.metallic(), f.slot("_BumpMap").c_str());
    // the Inspector shows the file as undo left it
    metal = nullptr;
    if (jage::ui::Element* r = f.row("material-_Metallic")) r->visit([&](jage::ui::Element& e) { if (metal == nullptr && e.type() == "TextField") metal = &e; });
    JAGE_CHECK(metal != nullptr && std::strtod(std::string(metal->text()).c_str(), nullptr) == 0.25);
    for (int i = 0; i < 3; ++i) JAGE_CHECK(f.s.run("edit.redo").ok && f.frames());
    std::printf("    after three redos: metallic %.2f, bump %s, file as edited %d\n", f.metallic(), f.slot("_BumpMap").c_str(), f.text() == edited);
    JAGE_CHECK(f.text() == edited);
}

// Undo and redo put back the values the edit changed: an edit of the same file made since (an editor, an agent, a checkout) stays
JAGE_TEST(shell, a_material_undo_and_redo_keep_an_edit_of_the_file_made_since) {
    MaterialFixture f("material-foreign");
    if (!f.ready) return;
    JAGE_CHECK(f.s.run("material.set", obj({{"path", j::Value("materials/brick.material.json")}, {"field", j::Value("_Metallic")}, {"value", j::Value(0.75)}})).ok);
    // somebody else writes another value of the file
    j::Value doc;
    j::ParseError perr;
    JAGE_CHECK(j::parse(f.text(), doc, perr) && doc.find("properties") != nullptr);
    if (doc.find("properties") == nullptr) return;
    doc.find("properties")->set("_Smoothness", j::Value(0.9));
    doc.set("name", j::Value("brick wall"));
    JAGE_CHECK(p::write_text(f.file, j::write(doc) + "\n"));
    const auto foreign = [&] {
        j::Value now;
        j::ParseError e;
        if (!j::parse(f.text(), now, e) || now.find("properties") == nullptr || now.find("properties")->find("_Smoothness") == nullptr) return false;
        return now.find("properties")->find("_Smoothness")->as_double() == 0.9 && now.find("name")->as_string() == "brick wall";
    };
    JAGE_CHECK(f.s.run("edit.undo").ok && f.frames());
    std::printf("    after undo: metallic %.2f, the foreign edit kept %d\n", f.metallic(), foreign());
    JAGE_CHECK(f.metallic() == 0.25 && foreign());
    JAGE_CHECK(f.s.run("edit.redo").ok && f.frames());
    std::printf("    after redo: metallic %.2f, the foreign edit kept %d\n", f.metallic(), foreign());
    JAGE_CHECK(f.metallic() == 0.75 && foreign());
}

JAGE_TEST(shell, material_inspector_honours_version_smoothness_and_resets_to_matte_default) {
    MaterialFixture f("material-smoothness-reset");
    if (!f.ready) return;
    const std::string v3_file = p::join(f.root, "assets/materials/matte.material.json");
    JAGE_CHECK(p::write_text(v3_file, R"({"format":"jage-material","version":3,"name":"matte","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{},"textures":{}})"));
    f.s.assets()->scan();

    const auto read_smooth_field = [&]() -> double {
        jage::ui::Element* tf = nullptr;
        if (jage::ui::Element* r = f.row("material-_Smoothness")) r->visit([&](jage::ui::Element& e) { if (tf == nullptr && e.type() == "TextField") tf = &e; });
        return tf != nullptr ? std::strtod(std::string(tf->text()).c_str(), nullptr) : -1.0;
    };
    // brick is version 2 without _Smoothness: the Inspector displays 0.5
    JAGE_CHECK(f.s.run("material.inspect", obj({{"path", j::Value("materials/brick.material.json")}})).ok && f.frames());
    JAGE_CHECK(std::fabs(read_smooth_field() - 0.5) < 1e-4);
    // matte is version 3 without _Smoothness: the Inspector displays 0.15
    JAGE_CHECK(f.s.run("material.inspect", obj({{"path", j::Value("materials/matte.material.json")}})).ok && f.frames());
    JAGE_CHECK(std::fabs(read_smooth_field() - 0.15) < 1e-4);
    // editing _Smoothness to 0.8 and using Reset to Default restores 0.15 in one undo step
    JAGE_CHECK(f.s.run("material.set", obj({{"path", j::Value("materials/matte.material.json")}, {"field", j::Value("_Smoothness")}, {"value", j::Value(0.8)}})).ok && f.frames());
    JAGE_CHECK(std::fabs(read_smooth_field() - 0.8) < 1e-4);
    jage::ui::Element* row = f.row("material-_Smoothness");
    JAGE_CHECK(row != nullptr && static_cast<bool>(row->on_context_menu));
    if (row == nullptr || !row->on_context_menu) return;
    row->on_context_menu(*row, jage::ui::PointerEvent{10.0f, 10.0f, jage::ui::PointerButton::Right});
    JAGE_CHECK(f.frames() && f.doc().menu().is_open());
    jage::ui::Element* reset_item = f.doc().root().find("menu-item-material-property-reset");
    JAGE_CHECK(reset_item != nullptr);
    if (reset_item == nullptr) return;
    f.click(*reset_item);
    JAGE_CHECK(f.frames() && !f.doc().menu().is_open());
    const ed::CommandResult after = f.s.run("material.get", obj({{"path", j::Value("materials/matte.material.json")}}));
    JAGE_CHECK(after.ok && std::fabs(after.value.find("properties")->find("_Smoothness")->as_double() - 0.15) < 1e-4);
    JAGE_CHECK(std::fabs(read_smooth_field() - 0.15) < 1e-4);
    JAGE_CHECK(f.s.run("edit.undo").ok && f.frames());
    const ed::CommandResult undone = f.s.run("material.get", obj({{"path", j::Value("materials/matte.material.json")}}));
    JAGE_CHECK(undone.ok && std::fabs(undone.value.find("properties")->find("_Smoothness")->as_double() - 0.8) < 1e-4);
}

JAGE_TEST(commands, material_set_fills_and_empties_texture_slots_and_material_inspect_shows_a_material) {
    MaterialFixture f("material-twins");
    if (!f.ready) return;
    const auto set = [&](const char* field, j::Value v) { return f.s.run("material.set", obj({{"path", j::Value("materials/brick.material.json")}, {"field", j::Value(field)}, {"value", std::move(v)}})); };
    const j::Value m = f.material();
    const j::Value* slots = m.find("texture_slots");
    JAGE_CHECK(slots != nullptr && slots->type() == j::Type::Array && !slots->as_array().empty());
    if (slots == nullptr || slots->as_array().empty()) return;
    JAGE_CHECK(slots->as_array()[0].find("slot")->as_string() == "_BaseMap" && slots->as_array()[0].find("texture")->as_string() == "textures/brick.png");
    // a path or an id, stored as the id; "" empties the slot
    JAGE_CHECK(set("textures._EmissionMap", j::Value("textures/moss.png")).ok && f.slot("_EmissionMap") == f.moss);
    JAGE_CHECK(set("textures._EmissionMap", j::Value("")).ok && f.slot("_EmissionMap").empty());
    const ed::CommandResult material = set("textures._BaseMap", j::Value("materials/slate.material.json"));
    const ed::CommandResult slot = set("textures._Nowhere", j::Value(f.moss));
    std::printf("    a material as texture: %s; an unknown slot: %s\n", material.error.c_str(), slot.error.c_str());
    JAGE_CHECK(!material.ok && material.error == "materials/slate.material.json is no texture of the project" && !slot.ok && slot.error == "materials/brick.material.json has no texture slot _Nowhere");
    JAGE_CHECK(f.slot("_BaseMap") == "textures/brick.png");
    // material.inspect: the Inspector shows it and the entity selection is cleared; "" gives the Inspector back
    JAGE_CHECK(f.s.run("material.inspect", obj({{"path", j::Value("materials/brick.material.json")}})).ok && f.frames() && f.s.selection().empty() && f.doc().root().find("material-textures") != nullptr);
    JAGE_CHECK(!f.s.run("material.inspect", obj({{"path", j::Value("materials/none.material.json")}})).ok);
    JAGE_CHECK(f.s.run("material.inspect", obj({{"path", j::Value("")}})).ok && f.frames() && f.doc().root().find("material-textures") == nullptr);
}

// Bug: a number wider than its box was cut without a sign (123532.45 in a Light's Intensity)
JAGE_TEST(shell, a_number_wider_than_its_box_shows_shortened_and_whole_while_focused) {
    FieldsFixture f("number-fit");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    f.app->set_size(1280, 900);
    JAGE_CHECK(f.add("Light"));
    JAGE_CHECK(f.s.run("property.set", obj({{"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(123532.45)}})).ok && f.frames());
    jage::ui::Element* field = nullptr;
    if (jage::ui::Element* r = f.row("Light-intensity")) r->visit([&](jage::ui::Element& e) { if (field == nullptr && e.type() == "TextField") field = &e; });
    JAGE_CHECK(field != nullptr);
    if (field == nullptr) return;
    const std::string shown(field->text());
    std::printf("    shows '%s' in %.0f points, tooltip '%s'\n", shown.c_str(), static_cast<double>(field->box().world.width), field->attribute("tooltip").c_str());
    JAGE_CHECK(shown != "123532.45" && std::strtod(shown.c_str(), nullptr) == 123532.0 && field->attribute("tooltip") == "123532.45");
    write_still(f, "number-shortened");
    f.doc().focus(field);
    std::printf("    focused: '%s'\n", std::string(field->text()).c_str());
    JAGE_CHECK(field->text() == "123532.45");
    write_still(f, "number-focused");
    const std::size_t steps = f.steps();
    f.doc().focus(nullptr);
    JAGE_CHECK(f.frames() && field->text() == shown && f.steps() == steps);
    // confirming the shortened text keeps the value
    field->on_change(*field);
    JAGE_CHECK(f.frames());
    const double v = f.s.active()->doc->find(jage::scene::LocalId::parse(f.hero))->components.at("Light").find("intensity")->as_double();
    std::printf("    after a confirm of the short text: %.2f\n", v);
    JAGE_CHECK(std::fabs(v - 123532.45) < 0.01);
}

JAGE_TEST(shell, the_layer_mask_button_shows_the_arrow_of_a_drop_down) {
    FieldsFixture f("mask-arrow");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.add("Light"));
    jage::ui::Element* b = f.button_in("Light-layers", "jage-mask-field");
    JAGE_CHECK(b != nullptr);
    if (b == nullptr) return;
    jage::ui::Element* arrow = nullptr;
    b->visit([&](jage::ui::Element& e) { if (arrow == nullptr && e.has_class("jage-dropdown__arrow")) arrow = &e; });
    const jage::ui::Rect box = b->box().world;
    const jage::ui::Rect at = arrow != nullptr ? arrow->box().world : jage::ui::Rect{-1, -1, -1, -1};
    std::printf("    button %.0f..%.0f, arrow %.0f..%.0f\n", static_cast<double>(box.x), static_cast<double>(box.x + box.width), static_cast<double>(at.x), static_cast<double>(at.x + at.width));
    JAGE_CHECK(arrow != nullptr && at.width > 0 && at.x > box.x + box.width * 0.75f && at.x + at.width <= box.x + box.width);
    write_still(f, "layer-mask-arrow");
}

// The scene toolbar's tools, handle position and space are commands with keyboard shortcuts (Q W E R, Z, X); drags edit the Transform.
JAGE_TEST(shell, scene_tools_are_commands_with_shortcuts_and_drags_edit_the_transform) {
    ShellFixture f("tools");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    jage::ui::Element* group = f.doc().root().find("scene-tools");
    JAGE_CHECK(group != nullptr && group->child_count() == 9 && group->child(0)->name() == "tool-hand" && group->child(4)->name() == "tool-scale" && group->child(6)->name() == "tool-transform" && group->child(7)->name() == "tool-terrain" && group->child(8)->name() == "tool-paint" && f.doc().root().find("tool-select")->has_class("jage-seg--on"));
    JAGE_CHECK(f.doc().root().find("viewport-play") == nullptr);  // play lives in the main toolbar only
    jage::platform::Event key;
    key.type = jage::platform::EventType::KeyDown;
    const std::pair<jage::platform::Key, const char*> keys[] = {{jage::platform::Key::T, "rect"}, {jage::platform::Key::Y, "transform"}, {jage::platform::Key::Q, "hand"}, {jage::platform::Key::W, "move"}, {jage::platform::Key::E, "rotate"}, {jage::platform::Key::R, "scale"}};
    for (const auto& [k, tool] : keys) { key.key = k; f.app->handle_event(key); JAGE_CHECK(f.s.tool == tool); }
    JAGE_CHECK(f.app->frame(0.016f) && f.doc().root().find("tool-scale")->has_class("jage-seg--on"));
    key.key = jage::platform::Key::Z; f.app->handle_event(key);
    key.key = jage::platform::Key::X; f.app->handle_event(key);
    JAGE_CHECK(f.s.pivot_center && f.s.space_local && f.app->frame(0.016f) && f.doc().root().find("tool-pivot")->text() == "Center" && f.doc().root().find("tool-space")->text() == "Local");
    JAGE_CHECK(f.s.run("view.pivot", obj({{"mode", j::Value("pivot")}})).ok && !f.s.pivot_center && !f.s.run("view.space", obj({{"mode", j::Value("sideways")}})).ok);
    const ed::CommandResult got = f.s.run("tool.get");
    JAGE_CHECK(got.ok && got.value.find("tool")->as_string() == "scale" && got.value.find("space")->as_string() == "local");
    // a plain key inside a text field types instead
    f.doc().focus(f.doc().root().find("hierarchy-search"));
    key.key = jage::platform::Key::W; f.app->handle_event(key);
    JAGE_CHECK(f.s.tool == "scale");
    f.doc().focus(nullptr);
    // the tools persist with the preferences
    std::string error;
    JAGE_CHECK(f.s.save_preferences(error));
    f.s.tool = "select"; f.s.space_local = false;
    JAGE_CHECK(f.s.load_preferences() && f.s.tool == "scale" && f.s.space_local);
    // drags on the selected entity: the rotate tool turns it about world up by 0.01 rad a point, the scale tool scales it by 1 % a point
    JAGE_CHECK(f.app->frame(0.016f));
    jage::ui::Element* canvas = f.doc().root().find("viewport-canvas");
    JAGE_CHECK(canvas != nullptr);
    if (canvas == nullptr) return;
    const jage::ui::Rect r = canvas->box().world;
    const ed::Camera& cam = f.s.camera;
    const float dy = -cam.y, forward = cam.z * std::cos(cam.yaw), cp = std::cos(cam.pitch), sp = std::sin(cam.pitch);
    const float vy = dy * cp - forward * sp, depth = dy * sp + forward * cp, focal = (r.height / 2) / std::tan(cam.fov * 3.14159265f / 360);
    const float ex = r.x + r.width / 2, ey = r.y + r.height / 2 - vy * focal / depth;  // where the entity at the origin is drawn
    const auto drag = [&](float dx) {
        canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"down", ex, ey, 1, 0, 0, false, false, false});
        for (int i = 1; i <= 5; ++i) canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"move", ex + dx * static_cast<float>(i) / 5, ey, 1, 0, 0, false, false, false});
        canvas->on_pointer(*canvas, jage::ui::PointerEventRef{"up", ex + dx, ey, 1, 0, 0, false, false, false});
    };
    const auto transform = [&](const char* field) { return f.s.active()->doc->find(f.s.primary())->components.at("Transform").find(field)->as_array(); };
    JAGE_CHECK(f.s.run("tool.rotate").ok && f.s.run("view.space", obj({{"mode", j::Value("global")}})).ok);
    drag(50);
    const j::Array q = transform("rotation");
    JAGE_CHECK(close_to(static_cast<float>(q[1].as_double()), std::sin(0.25f), 1e-4f) && close_to(static_cast<float>(q[3].as_double()), std::cos(0.25f), 1e-4f) && close_to(static_cast<float>(q[0].as_double()), 0, 1e-6f));
    JAGE_CHECK(f.s.run("tool.scale").ok);
    drag(20);
    const j::Array k = transform("scale");
    JAGE_CHECK(k[0].as_double() > 1.2 && close_to(static_cast<float>(k[0].as_double()), static_cast<float>(k[2].as_double()), 1e-6f));
    // one undo step per drag (merged edits)
    JAGE_CHECK(f.s.run("edit.undo").ok && close_to(static_cast<float>(transform("scale")[0].as_double()), 1, 1e-6f));
    // the hand tool pans on a left drag and does not select
    JAGE_CHECK(f.s.run("tool.hand").ok && f.s.run("selection.clear").ok);
    const float before = f.s.camera.x;
    drag(-40);
    JAGE_CHECK(f.s.selection().empty() && f.s.camera.x > before);
    // frame selected moves the camera in front of the primary at its angles
    j::Array ids;
    ids.emplace_back(f.s.active()->doc->roots()[0].str());
    JAGE_CHECK(f.s.run("selection.set", obj({{"ids", j::Value(std::move(ids))}})).ok);
    const ed::CommandResult focus = f.s.run("view.focus", obj({{"distance", j::Value(4.0)}}));
    JAGE_CHECK(focus.ok && close_to(f.s.camera.x, 0, 1e-4f) && close_to(f.s.camera.y, -std::sin(f.s.camera.pitch) * 4, 1e-4f) && close_to(f.s.camera.z, std::cos(f.s.camera.pitch) * 4, 1e-4f));
}

JAGE_TEST(panels, shell_suite_exits_cleanly_when_shader_library_is_unreadable) {
    if (!jage::test::require_native_backend("shell init failure check")) return;
    const std::vector<std::string> self = p::process_arguments();
    JAGE_CHECK(!self.empty());
    if (self.empty()) return;
    const jage::test::TempDir missing_dir("missing-shader-lib", false);
    const std::string& missing = missing_dir.path();
    const std::array<std::string_view, 1> args{"shell"};
    const std::array<std::pair<std::string, std::string>, 1> env{{{"JAGE_SHADER_LIBRARY", missing}}};
    p::ProcessResult res;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, self[0], args, res, {}, env));
    const std::string combined = res.stdout_text + res.stderr_text;
    JAGE_CHECK(res.exit_code == 1);
    JAGE_CHECK(combined.find(missing) != std::string::npos);
    JAGE_CHECK(combined.find("shell.an_idle_editor_paints_nothing_and_a_change_paints_once") != std::string::npos);
    JAGE_CHECK(combined.find("failures") != std::string::npos);
}

// material.get and material.set take the two keys a material states beside its properties, and the asset browser shows a row for each.
JAGE_TEST(panels, a_material_s_temporal_keys_edit_through_the_commands_and_the_asset_browser) {
    const jage::test::TempDir temp("editor-temporal-keys", false);
    const std::string game = p::join(temp.path(), "game");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(game, "Game", error));
    JAGE_CHECK(p::create_directories(p::join(game, "assets/materials")));
    const std::string file = p::join(game, "assets/materials/smoke.material.json");
    JAGE_CHECK(p::write_text(file, R"({"format":"jage-material","version":2,"name":"smoke","shader":"ParticlesUnlit","schema":"UrpParticleMaterial","properties":{"_Surface":"transparent"},"textures":{}})"));
    ed::Session session;
    session.autosave_enabled = false;
    JAGE_CHECK(session.open_project(game, error));
    session.assets()->scan();
    const auto set = [&](std::string_view field, j::Value value) { return session.run("material.set", obj({{"path", j::Value("materials/smoke.material.json")}, {"field", j::Value(std::string(field))}, {"value", std::move(value)}})); };
    const auto get = [&] { return session.run("material.get", obj({{"path", j::Value("materials/smoke.material.json")}})); };
    ed::CommandResult got = get();
    JAGE_CHECK(got.ok && got.value.find("temporal_response") != nullptr && got.value.find("temporal_response")->as_string() == "auto" && got.value.find("reactive_scale")->as_double() == 1.0);
    JAGE_CHECK(set("temporal_response", j::Value("surface_reactive")).ok && set("reactive_scale", j::Value(0.25)).ok);
    std::string text;
    JAGE_CHECK(p::read_text(file, text) && std::erase(text, ' ') >= 0 && text.find("\"temporal_response\":\"surface_reactive\"") != std::string::npos && text.find("\"reactive_scale\":0.25") != std::string::npos && text.find("\"_Surface\":\"transparent\"") != std::string::npos);
    got = get();
    JAGE_CHECK(got.ok && got.value.find("temporal_response")->as_string() == "surface_reactive" && got.value.find("reactive_scale")->as_double() == 0.25);
    JAGE_CHECK(got.value.find("lying_snow") != nullptr && got.value.find("lying_snow")->as_bool() && set("lying_snow", j::Value(false)).ok);
    got = get();
    JAGE_CHECK(got.ok && !got.value.find("lying_snow")->as_bool() && p::read_text(file, text) && std::erase(text, ' ') >= 0 && text.find("\"lying_snow\":false") != std::string::npos);
    // what the keys refuse never reaches the file
    JAGE_CHECK(got.value.find("rain_wetness") != nullptr && got.value.find("rain_wetness")->as_string() == "full" && set("rain_wetness", j::Value("film")).ok);
    JAGE_CHECK(p::read_text(file, text) && std::erase(text, ' ') >= 0 && text.find("\"rain_wetness\":\"film\"") != std::string::npos);
    const ed::CommandResult bad_rain = set("rain_wetness", j::Value("soaked"));
    JAGE_CHECK(!bad_rain.ok && bad_rain.error == "rain_wetness takes full, film or none");
    const ed::CommandResult bad_snow = set("lying_snow", j::Value(0.5));
    JAGE_CHECK(!bad_snow.ok && bad_snow.error == "lying_snow takes true or false");
    const ed::CommandResult bad_name = set("temporal_response", j::Value("sparkle")), bad_scale = set("reactive_scale", j::Value(1.5)), bad_type = set("reactive_scale", j::Value("high"));
    JAGE_CHECK(!bad_name.ok && bad_name.error == "temporal_response takes auto, surface, reactive, none or surface_reactive" && !bad_scale.ok && bad_scale.error == "reactive_scale takes 0 to 1" && !bad_type.ok);
    JAGE_CHECK(p::read_text(file, text) && text.find("sparkle") == std::string::npos && text.find("1.5") == std::string::npos);
    // the Inspector: a dropdown and a slider that hold the file's values and write through material.set
    auto panel = ed::make_panel("assets");
    jage::ui::Document doc;
    panel->build(session, doc.root());
    auto* filter = doc.root().find("assets-filter");
    JAGE_CHECK(filter != nullptr); if (filter == nullptr) return;
    filter->set_text("smoke.material"); filter->on_text_changed(*filter);
    doc.root().clear_children(); panel->build(session, doc.root());
    doc.set_size(900, 600);
    if (auto* view = doc.root().find("assets-list")) view->set_inline_property("height", "300px");
    (void)doc.update();
    std::vector<jage::ui::Element*> rows;
    doc.root().find("assets-list")->query(".jage-row", rows);
    JAGE_CHECK(rows.size() == 1); if (rows.size() != 1) return;
    rows.front()->on_click(*rows.front());
    // the click shows the material in the Inspector
    auto inspector = ed::make_panel("inspector");
    jage::ui::Document idoc;
    inspector->build(session, idoc.root());
    jage::ui::Element* response = idoc.root().find("material-temporal-response");
    jage::ui::Element* scale = idoc.root().find("material-reactive-scale");
    JAGE_CHECK(idoc.root().find("field-material-temporal_response") != nullptr && idoc.root().find("field-material-reactive_scale") != nullptr && response != nullptr && scale != nullptr);
    if (response == nullptr || scale == nullptr) return;
    JAGE_CHECK(response->selected_index() == 4 && scale->value() == 0.25);
    response->set_selected_index(2); response->on_change(*response);
    scale->set_value(0.5); scale->on_change(*scale);
    JAGE_CHECK(p::read_text(file, text) && std::erase(text, ' ') >= 0 && text.find("\"temporal_response\":\"reactive\"") != std::string::npos && text.find("\"reactive_scale\":0.5") != std::string::npos);
    // the lying snow's toggle holds the file's value; the defaults leave the file
    jage::ui::Element* snow = idoc.root().find("material-lying-snow");
    JAGE_CHECK(idoc.root().find("field-material-lying_snow") != nullptr && snow != nullptr); if (snow == nullptr) return;
    JAGE_CHECK(!snow->checked());
    snow->set_checked(true); snow->on_change(*snow);
    jage::ui::Element* rain = idoc.root().find("material-rain-wetness");
    JAGE_CHECK(idoc.root().find("field-material-rain_wetness") != nullptr && rain != nullptr); if (rain == nullptr) return;
    JAGE_CHECK(rain->selected_index() == 1);
    rain->set_selected_index(0); rain->on_change(*rain);
    JAGE_CHECK(set("temporal_response", j::Value("auto")).ok && set("reactive_scale", j::Value(1.0)).ok);
    JAGE_CHECK(p::read_text(file, text) && text.find("temporal_response") == std::string::npos && text.find("reactive_scale") == std::string::npos && text.find("lying_snow") == std::string::npos && text.find("rain_wetness") == std::string::npos);
}

JAGE_TEST(package_assets, the_asset_browser_marks_a_package_read_only_and_refuses_edits) {
    const jage::test::TempDir temp("editor-packages", false);
    const std::string kit = p::join(temp.path(), "kit"), game = p::join(temp.path(), "game");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(game, "Game", error));
    JAGE_CHECK(p::create_directories(p::join(kit, "assets")) && p::create_directories(p::join(kit, "source")));
    JAGE_CHECK(p::write_text(p::join(kit, "source/Kit.csproj"), "<Project />"));
    JAGE_CHECK(p::write_text(p::join(kit, "assets/shared.material.json"), R"({"shader":"Lit"})"));
    JAGE_CHECK(p::write_text(p::join(kit, "package.json"), R"({"name":"kit","version":"1.0","project":"source/Kit.csproj","assets":"assets","licence":"MIT"})"));
    const std::string_view add[] = {"add", "../kit", "--project", game};
    JAGE_CHECK(jage::build::package_command(add) == 0);
    ed::Session session;
    session.autosave_enabled = false;
    JAGE_CHECK(session.open_project(game, error));
    session.assets()->scan();
    auto panel = ed::make_panel("assets");
    jage::ui::Document doc;
    panel->build(session, doc.root());
    auto* filter = doc.root().find("assets-filter");
    JAGE_CHECK(filter != nullptr); if (filter == nullptr) return;
    filter->set_text("shared.material"); filter->on_text_changed(*filter);
    doc.root().clear_children(); panel->build(session, doc.root());
    std::vector<jage::ui::Element*> rows;
    doc.set_size(900, 900);
    (void)doc.update();  // the list binds its rows to the laid out height
    doc.root().find("assets-list")->query(".jage-row", rows);
    JAGE_CHECK(rows.size() == 1); if (rows.size() != 1) return;
    rows.front()->on_click(*rows.front());
    doc.root().clear_children(); panel->build(session, doc.root());
    JAGE_CHECK(doc.root().find("package-read-only") != nullptr);
    JAGE_CHECK(doc.root().find("material-properties") == nullptr);
    const auto asset = session.assets()->find_path("kit/shared.material.json");
    JAGE_CHECK(asset != nullptr);
    if (asset != nullptr) JAGE_CHECK(!session.assets()->set_entry_settings(asset->id, obj({})));
    const auto result = session.run("material.set", obj({{"path", j::Value("kit/shared.material.json")}, {"field", j::Value("_Metallic")}, {"value", j::Value(1.0)}}));
    JAGE_CHECK(!result.ok);
    std::string text;
    JAGE_CHECK(p::read_text(p::join(kit, "assets/shared.material.json"), text));
    JAGE_CHECK(text == R"({"shader":"Lit"})");
}

JAGE_TEST(panels, diffusion_profile_and_skin_material_group_inspect_from_schema) {
    const jage::test::TempDir root_dir = temp_project("skin-inspector");
    const std::string& root = root_dir.path();
    ed::Session session;
    session.autosave_enabled = false;
    std::string err;
    JAGE_CHECK(session.open_project(root, err));
    const ed::CommandResult made = session.run("diffusion.new", obj({{"path", j::Value("profiles/npc.diffusion.json")}}));
    JAGE_CHECK(made.ok);
    JAGE_CHECK(session.run("asset.scan", obj({})).ok);
    auto panel = ed::make_panel("assets");
    JAGE_CHECK(panel != nullptr);
    if (panel == nullptr) return;
    jage::ui::Document doc;
    doc.set_size(600, 800);
    panel->build(session, doc.root());
    jage::ui::Element* filter = doc.root().find("assets-filter");
    JAGE_CHECK(filter != nullptr);
    if (filter == nullptr) return;
    filter->set_text("npc.diffusion"); filter->on_text_changed(*filter);
    doc.root().clear_children(); panel->build(session, doc.root());
    std::vector<jage::ui::Element*> rows;
    doc.set_size(900, 900);
    (void)doc.update();  // the list binds its rows to the laid out height
    doc.root().find("assets-list")->query(".jage-row", rows);
    JAGE_CHECK(rows.size() == 1);
    if (rows.size() != 1) return;
    rows.front()->on_click(*rows.front());
    doc.root().clear_children(); panel->build(session, doc.root());
    JAGE_CHECK(doc.root().find("diffusion-profile-properties") != nullptr);
    JAGE_CHECK(doc.root().find("field-diffusion-scatter_distance") != nullptr);
    // UrpSurfaceMaterial renders a generated Skin group box in the material inspector.
    jage::renderer::link_material_types();
    const sc::Type* surf = sc::find_type("UrpSurfaceMaterial");
    JAGE_CHECK(surf != nullptr);
    if (surf != nullptr) {
        jage::ui::Document mdoc;
        ed::build_component_widgets(mdoc.root(), *surf, "material", sc::to_json(*surf, surf->defaults), nullptr, [](const ed::FieldRef&, const j::Value&, bool) {});
        std::vector<jage::ui::Element*> titles;
        mdoc.root().query(".jage-struct__title", titles);
        bool saw_skin = false;
        for (jage::ui::Element* t : titles) if (t->text() == "Skin") saw_skin = true;
        JAGE_CHECK(saw_skin);
    }
}

// A UiDocument's pickers list only their own files: markup the .xml, stylesheet the .uss, panel_settings the .panel.json (manual 13).
JAGE_TEST(panels, the_markup_picker_lists_only_markup) {
    const jage::test::TempDir root_dir = temp_project("ui-document-picker");
    const std::string& root = root_dir.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/ui")) && p::create_directories(p::join(root, "assets/data")));
    JAGE_CHECK(p::write_text(p::join(root, "assets/ui/hud.xml"), "<UI><Label text=\"hud\"/></UI>") && p::write_text(p::join(root, "assets/ui/hud.uss"), ".a { color: red; }"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/ui/hud.panel.json"), R"({"format": "jage-panel-settings", "version": 1})") && p::write_text(p::join(root, "assets/data/tuning.json"), R"({"speed": 3})"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/data/notes.xml.txt"), "not markup") && p::write_text(p::join(root, "assets/ui/theme.uss.bak"), "not a sheet"));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    s.assets()->scan();
    const ed::CommandResult c = s.run("entity.create", obj({{"name", j::Value("Hud")}}));
    JAGE_CHECK(c.ok && s.run("component.add", obj({{"id", *c.value.find("created")}, {"type", j::Value("UiDocument")}})).ok);
    (void)s.run("selection.clear");
    JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{*c.value.find("created")})}})).ok && s.selection().size() == 1);
    std::unique_ptr<ed::Panel> inspector = ed::make_panel("inspector");
    jage::ui::Document id;
    inspector->build(s, id.root());
    const auto listed_by = [&](const char* field) {
        std::vector<std::string> listed;
        jage::ui::Element* row = id.root().find(std::string("field-UiDocument-") + field);
        JAGE_CHECK(row != nullptr);
        if (row == nullptr) return listed;
        jage::ui::Element* parent = row->parent();
        row->child(2)->on_click(*row->child(2));
        std::size_t at = 0;
        while (parent->child(at) != row) ++at;
        jage::ui::Element* popup = parent->child(at + 1);
        JAGE_CHECK(popup != nullptr && popup->has_class("jage-picker"));
        if (popup == nullptr) return listed;
        listed = picker_rows(id, *popup);
        row->child(2)->on_click(*row->child(2));  // closed again
        return listed;
    };
    const std::vector<std::string> markup = listed_by("markup"), sheets = listed_by("stylesheet"), panels = listed_by("panel_settings");
    for (const auto& l : {markup, sheets, panels}) { std::string line = "   "; for (const std::string& e : l) line += " " + e; std::printf("%s\n", line.c_str()); }
    // each lists its own file by name; the path is the row's tooltip
    JAGE_CHECK(markup == std::vector<std::string>{"hud"});
    JAGE_CHECK(sheets == std::vector<std::string>{"hud"});
    JAGE_CHECK(panels == std::vector<std::string>{"hud"});
}

#if defined(__APPLE__)
// On a Mac, Control and a left drag fly as the right button does: the pointer is caught in the window of the press, and the release ends it.
JAGE_TEST(shell, a_control_drag_flies_with_the_pointer_caught_in_its_window) {
    ShellFixture f("control-fly");
    JAGE_CHECK(f.ok && f.app->frame(0.016f));
    if (!f.ok) return;
    const jage::ui::Rect r = f.rect("viewport-canvas");
    using Type = jage::platform::EventType;
    constexpr jage::platform::WindowId kWindow = 9;
    f.app->main_window().window = kWindow;
    const auto send = [&](Type type, float x, float y, bool control) {
        jage::platform::Event e;
        e.type = type;
        e.window = kWindow;
        e.x = x;
        e.y = y;
        e.button = jage::platform::MouseButton::Left;
        e.mods.control = control;
        f.app->handle_event(e);
    };
    send(Type::MouseDown, r.x + r.width / 2, r.y + r.height / 2, true);
    JAGE_CHECK(f.app->frame(0.016f) && ed::scene_view(f.s).fly.active && jage::platform::cursor_captured(kWindow) && !jage::platform::cursor_captured(0));
    const float yaw = f.s.camera.yaw;
    for (int i = 0; i < 10; ++i) send(Type::MouseMove, 40, 0, true);
    JAGE_CHECK(close_to(f.s.camera.yaw, yaw + 2, 1e-3f));
    // Control may go up first, and a rebuilt panel no longer holds the pressed element
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("While Flying")}})).ok && f.app->frame(0.016f));
    // F with Control still down is the plain F of the fly hint: it frames the selection
    const float fx = f.s.camera.x, fz = f.s.camera.z;
    jage::platform::Event focus;
    focus.type = Type::KeyDown;
    focus.window = kWindow;
    focus.key = jage::platform::Key::F;
    focus.mods.control = true;
    f.app->handle_event(focus);
    JAGE_CHECK(f.app->frame(0.016f) && (!close_to(f.s.camera.x, fx, 1e-3f) || !close_to(f.s.camera.z, fz, 1e-3f)));
    send(Type::MouseUp, 40, 0, false);
    JAGE_CHECK(!ed::scene_view(f.s).fly.active && f.app->frame(0.016f) && !jage::platform::cursor_captured(kWindow));
    // held still and let go at once it is the right click, which opens the entity menu
    send(Type::MouseDown, r.x + r.width / 2, r.y + r.height / 2, true);
    JAGE_CHECK(f.app->frame(0.016f) && !f.doc().menu().is_open());
    send(Type::MouseUp, r.x + r.width / 2, r.y + r.height / 2, true);
    const jage::test::HangDeadline wait(30);
    while (!f.doc().menu().is_open() && wait.open() && f.app->frame(0.016f)) {}
    JAGE_CHECK(f.doc().menu().is_open() && !ed::scene_view(f.s).fly.active);
    f.app->main_window().window = 0;
}
#endif

namespace {
std::string_view g_view_word;
int g_device_ends = 0;
}
JAGE_EDITOR_SESSION_HOOK(.name = "test device end", .device_closing = [](ed::Session& s) { if (s.project() != nullptr) ++g_device_ends; });

// Bug: an editor that ended with a library's textures on its device took the device first, and the library then destroyed them on nothing.
JAGE_TEST(shell, a_library_hears_of_the_end_of_the_device_while_its_project_is_open) {
    ShellFixture f("device-end");
    JAGE_CHECK(f.ok);
    g_device_ends = 0;
    f.app.reset();
    JAGE_CHECK(g_device_ends == 1 && f.s.project() != nullptr);
}

JAGE_EDITOR_VIEW_NOTE("test-view-word", [](ed::Session&) { return g_view_word; });

// The fly camera through window events: the wheel sets its speed, Shift triples it, the right button holds the pointer, F fits the speed.
JAGE_TEST(shell, the_wheel_sets_the_fly_speed_and_the_right_button_holds_the_pointer) {
    ShellFixture f("fly");
    JAGE_CHECK(f.ok && f.app->frame(0.016f));
    if (!f.ok) return;
    const jage::ui::Rect r = f.rect("viewport-canvas");
    const auto send = [&](jage::platform::EventType type, float x, float y, jage::platform::Key key = jage::platform::Key::Unknown, bool shift = false) {
        jage::platform::Event e;
        e.type = type;
        e.x = x;
        e.y = y;
        e.button = jage::platform::MouseButton::Right;
        e.key = key;
        e.mods.shift = shift;
        f.app->handle_event(e);
    };
    using Type = jage::platform::EventType;
    const auto captured = [] { return jage::platform::cursor_captured(0); };
    const auto fly = [&](float seconds) {  // metres flown in `seconds` at 60 Hz
        const ed::Camera from = f.s.camera;
        for (int i = 0; i < static_cast<int>(seconds * 60); ++i) JAGE_CHECK(f.app->frame(1.0f / 60));
        const float d[3] = {f.s.camera.x - from.x, f.s.camera.y - from.y, f.s.camera.z - from.z};
        return std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    };
    JAGE_CHECK(f.s.fly_speed == 5 && !f.s.fly_speed_set && !captured());
    // a library's word stands in the corner the speed takes while flying
    const auto word = [&] { const jage::ui::Element* e = f.doc().root().find("viewport-library-note"); return e == nullptr || e->has_class("jage-viewport-note--off") ? std::string() : std::string(e->text()); };
    JAGE_CHECK(f.app->frame(0.016f) && word().empty());
    g_view_word = "Preview";
    JAGE_CHECK(f.app->frame(0.016f) && word() == "Preview");
    send(Type::MouseDown, r.x + r.width / 2, r.y + r.height / 2);
    JAGE_CHECK(f.app->frame(0.016f) && captured() && word().empty());
    g_view_word = {};
    // the speed stands in the view while flying, with the keys until the wheel was used
    const auto note = [&] { const jage::ui::Element* e = f.doc().root().find("viewport-fly-note"); return e == nullptr || e->has_class("jage-viewport-note--off") ? std::string() : std::string(e->text()); };
    std::printf("    in the view: %s\n", note().c_str());
    JAGE_CHECK(note().starts_with("5.00 m/s") && note().find("Wheel: speed") != std::string::npos);
    // a captured move is motion, however far the pointer would have left the window
    const float yaw = f.s.camera.yaw;
    for (int i = 0; i < 50; ++i) send(Type::MouseMove, 40, 0);
    JAGE_CHECK(close_to(f.s.camera.yaw, yaw + 10, 1e-3f));
    send(Type::MouseScroll, 0, 1);
    JAGE_CHECK(close_to(f.s.fly_speed, 6.25f, 1e-4f) && f.app->frame(0.016f));
    const jage::ui::Element* field = f.doc().root().find("viewport-fly-speed");
    JAGE_CHECK(field != nullptr && note() == "6.25 m/s" && field->text() == "6.25 m/s" && f.s.fly_speed_set && f.s.fly_hint_done);
    send(Type::MouseScroll, 0, -1);
    // a tap moves at the set speed; held, it rises to four times that, Shift triples it, and a release starts over
    const auto press = [&](bool down) { send(down ? Type::KeyDown : Type::KeyUp, 0, 0, jage::platform::Key::W); };
    press(true);
    const float tap = fly(0.5f), rise = fly(1), held = fly(1);
    const std::string moving = note();
    send(Type::KeyDown, 0, 0, jage::platform::Key::LeftShift, true);
    const float fast = fly(1);
    send(Type::KeyUp, 0, 0, jage::platform::Key::LeftShift);
    press(false);
    const float rest = fly(0.2f);
    f.s.camera.focus = 4000;  // the pivot's distance is no part of it
    press(true);
    const float again = fly(0.5f);
    f.s.camera.focus = 10;
    // four frames a second fly as far as sixty
    const ed::Camera slow = f.s.camera;
    for (int i = 0; i < 4; ++i) JAGE_CHECK(f.app->frame(0.25f));
    const float four = std::sqrt((f.s.camera.x - slow.x) * (f.s.camera.x - slow.x) + (f.s.camera.y - slow.y) * (f.s.camera.y - slow.y) + (f.s.camera.z - slow.z) * (f.s.camera.z - slow.z));
    std::printf("    %.2f m in the next second at 4 frames a second\n", static_cast<double>(four));
    JAGE_CHECK(close_to(four, rise, 0.05f));
    std::printf("    %.2f m in half a second, %.2f m in the next second, %.2f m in the one after (%s), %.2f m with Shift, %.2f m in half a second after a release\n", static_cast<double>(tap), static_cast<double>(rise), static_cast<double>(held), moving.c_str(),
                static_cast<double>(fast), static_cast<double>(again));
    JAGE_CHECK(close_to(tap, 2, 0.02f) && close_to(rise, 12.5f, 0.05f) && close_to(held, 20, 0.05f) && moving == "20.0 m/s" && close_to(fast, 60, 0.1f) && rest == 0 && close_to(again, tap, 1e-3f));
    for (int i = 0; i < 40; ++i) send(Type::MouseScroll, 0, 1);
    JAGE_CHECK(f.s.fly_speed == ed::kFlyMax);
    const float km = fly(1.5f);
    std::printf("    %.0f m in 1.5 s at the top of the range\n", static_cast<double>(km));
    JAGE_CHECK(km > 1000);
    send(Type::KeyUp, 0, 0, jage::platform::Key::W);
    send(Type::MouseUp, r.x + r.width / 2, r.y + r.height / 2);
    JAGE_CHECK(f.app->frame(0.016f) && !captured());
    // without the button the wheel dollies; a blur lets the pointer go
    send(Type::MouseScroll, 0, -1);
    JAGE_CHECK(f.s.fly_speed == ed::kFlyMax);
    send(Type::MouseDown, r.x + r.width / 2, r.y + r.height / 2);
    JAGE_CHECK(f.app->frame(0.016f) && captured());
    send(Type::WindowBlur, 0, 0);
    JAGE_CHECK(f.app->frame(0.016f) && !captured());
    // kept per project, set by the command within its range
    std::string error;
    JAGE_CHECK(f.s.run("view.fly_speed", obj({{"speed", j::Value(250.0)}})).ok && f.s.save_preferences(error));
    f.s.fly_speed = 5;
    JAGE_CHECK(f.s.load_preferences() && f.s.fly_speed == 250);
    JAGE_CHECK(!f.s.run("view.fly_speed", obj({{"speed", j::Value(0.0)}})).ok && !f.s.run("view.fly_speed", obj({{"speed", j::Value(1001.0)}})).ok && f.s.fly_speed == 250);
    // F moves the camera and leaves the speed
    const jage::scene::LocalId first = f.s.active()->doc->roots()[0];
    f.s.select({first}, first);
    JAGE_CHECK(f.s.run("view.focus", obj({{"distance", j::Value(40.0)}})).ok && f.s.fly_speed == 250);
    JAGE_CHECK(f.s.run("view.fly_speed", obj({{"fit", j::Value(true)}})).ok && f.s.fly_speed == 5 && !f.s.fly_speed_set);
}

// Bug: one click on the "N hidden" sign showed everything and Ctrl+Z brought nothing back.
JAGE_TEST(shell, the_hidden_sign_lists_what_is_hidden_and_undo_brings_show_all_back) {
    ShellFixture f("hidden-sign");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto click = [&f](const std::string& name) {
        const jage::ui::Rect r = f.rect(name);
        JAGE_CHECK(r.width > 0);
        for (const p::EventType type : {p::EventType::MouseDown, p::EventType::MouseUp}) {
            p::Event e;
            e.type = type;
            e.button = p::MouseButton::Left;
            e.x = r.x + r.width / 2;
            e.y = r.y + r.height / 2;
            f.app->handle_event(e);
        }
        JAGE_CHECK(f.app->frame(0.016f));
    };
    const auto shown = [&f](const std::string& name) { const jage::ui::Element* e = f.doc().root().find(name); return e != nullptr && f.rect(name).width > 0; };
    const std::string hero = f.s.primary().str();
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Other")}})).ok);
    const std::string other = f.s.primary().str();
    JAGE_CHECK(f.s.run("view.hide", obj({{"id", j::Value(hero)}, {"on", j::Value(true)}})).ok);
    ed::Seat client;
    client.name = "Claude (client 8)";
    { const ed::SeatScope scope(f.s, &client); JAGE_CHECK(f.s.run("view.hide", obj({{"id", j::Value(other)}, {"on", j::Value(true)}})).ok); }
    const std::set<std::uint64_t> hidden = f.s.edit_marks.hidden;
    JAGE_CHECK(f.app->frame(0.016f) && hidden.size() == 2);
    // the sign opens a list and shows nothing by itself
    click("viewport-hidden");
    JAGE_CHECK(f.s.edit_marks.hidden == hidden && shown("menu-item-show-all") && shown("menu-item-show-group-0") && shown("menu-item-show-group-1"));
    click("menu-item-show-group-1");
    JAGE_CHECK(f.s.edit_marks.hidden.size() == 1 && shown("viewport-hidden") && shown("viewport-shown"));
    click("viewport-shown");
    JAGE_CHECK(f.s.edit_marks.hidden == hidden && !shown("viewport-shown"));
    // Show All, and Ctrl+Z as well as Cmd+Z on every platform
    click("viewport-hidden");
    click("menu-item-show-all");
    JAGE_CHECK(f.s.edit_marks.hidden.empty() && !shown("viewport-hidden") && shown("viewport-shown"));
    JAGE_CHECK(f.app->open_menu("Edit") && f.doc().root().find("menu-item-edit.undo") != nullptr);
    f.doc().menu().close();
    for (const jage::ui::MenuItem& m : ed::menu_items(f.s, f.app->layout(), "Edit", {})) if (m.name == "edit.undo") JAGE_CHECK(m.text == "Undo Show All");
    p::Event ctrl_z = key_event(p::Key::Z, false);
    ctrl_z.mods.control = true;
    f.app->handle_event(ctrl_z);
    JAGE_CHECK(f.app->frame(0.016f) && f.s.edit_marks.hidden == hidden && shown("viewport-hidden"));
    f.app->handle_event(key_event(p::Key::Z, true, true));
    JAGE_CHECK(f.s.edit_marks.hidden.empty());
    f.app->handle_event(key_event(p::Key::Z, true));
    JAGE_CHECK(f.s.edit_marks.hidden == hidden);
    // the line goes after its seconds
    JAGE_CHECK(f.s.run("view.show_all").ok && f.app->frame(0.016f) && shown("viewport-shown"));
    for (int i = 0; i < 100; ++i) JAGE_CHECK(f.app->frame(0.1f));
    JAGE_CHECK(!shown("viewport-shown"));
}

// A collider physics cannot build is named when it is added and when it is saved, the Inspector says why, and the file keeps it.
JAGE_TEST(shell, a_collider_without_a_usable_mesh_is_named_at_once_and_kept) {
    ShellFixture f("bad-collider");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    f.s.install_console_sink();
    const jage::scene::LocalId hero = f.s.active()->doc->find_name("Hero")->id;
    f.s.select({hero}, hero);
    const auto said = [&] {
        return std::ranges::count_if(f.s.console(), [](const ed::ConsoleEntry& c) { return c.severity == jage::core::Severity::Error && c.message.find("object \"Hero\"") != std::string::npos && c.message.find("its Collider is left out") != std::string::npos; });
    };
    const auto added = f.s.run("component.add", obj({{"id", j::Value(hero.str())}, {"type", j::Value("Collider")}, {"value", j::Value(j::Object{{"shape", j::Value("Mesh")}, {"mesh", j::Value("00000000deadbeef")}})}}));
    JAGE_CHECK(added.ok && added.value.find("collider_issue") != nullptr && said() == 1);
    JAGE_CHECK(f.app->frame(0.016f) && f.rect("inspector-collider-issue").height > 0);
    f.s.clear_console();
    std::string error;
    JAGE_CHECK(f.s.save_scene(*f.s.active(), error));
    f.s.finish_background_job("collider-check");  // it runs when the assets changed since the collider was added
    JAGE_CHECK(said() == 1 && f.s.active()->doc->find(hero)->components.contains("Collider"));
    f.s.select({}, {});
    for (const ed::ConsoleEntry& c : f.s.console())
        if (c.message.find("object \"Hero\"") != std::string::npos) { JAGE_CHECK(f.s.run("console.select", obj({{"sequence", j::Value(static_cast<std::int64_t>(c.sequence))}})).ok); break; }
    JAGE_CHECK(f.s.selection().size() == 1 && f.s.selection().front() == hero);
    JAGE_CHECK(f.s.run("component.remove", obj({{"id", j::Value(hero.str())}, {"type", j::Value("Collider")}})).ok);
    const auto good = f.s.run("component.add", obj({{"id", j::Value(hero.str())}, {"type", j::Value("Collider")}, {"value", j::Value(j::Object{{"shape", j::Value("Box")}})}}));
    JAGE_CHECK(good.ok && good.value.find("collider_issue") == nullptr && f.app->frame(0.016f) && f.rect("inspector-collider-issue").height <= 0);
}

// A save does not wait for the meshes of its colliders: they are cooked beside the frame, and the objects that share a reason are one line.
JAGE_TEST(shell, a_save_checks_its_colliders_beside_the_frame_and_names_equal_ones_in_one_line) {
    ShellFixture f("colliders-beside");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    f.s.install_console_sink();
    f.s.frame_loop = true;
    for (int i = 0; i < 3; ++i) f.s.active()->doc->create("Crate", {}).components["Collider"] = j::Value(j::Object{{"shape", j::Value("Convex")}, {"mesh", j::Value("00000000deadbeef")}});
    const auto lines = [&] { return std::ranges::count_if(f.s.console(), [](const ed::ConsoleEntry& c) { return c.message.find("its Collider is left out") != std::string::npos; }); };
    std::string error;
    JAGE_CHECK(f.s.save_scene(*f.s.active(), error) && lines() == 0 && f.s.background_running("collider-check"));
    f.s.finish_background();
    JAGE_CHECK(lines() == 1 && std::ranges::any_of(f.s.console(), [](const ed::ConsoleEntry& c) { return c.message.find("3 objects in all") != std::string::npos; }));
    // the next save knows them
    f.s.clear_console();
    JAGE_CHECK(f.s.save_scene(*f.s.active(), error) && lines() == 1);
}

// The Hierarchy's eye hides in the editor and leaves Enabled alone, the lock stands beside it, the Inspector's box switches Enabled.
JAGE_TEST(shell, the_eye_hides_the_lock_holds_and_the_inspector_enables) {
    ShellFixture f("marks");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Other")}})).ok && f.app->frame(0.016f));
    const jage::scene::LocalId hero = f.s.active()->doc->find_name("Hero")->id, other = f.s.active()->doc->find_name("Other")->id;
    const auto hover = [&](const std::string& name) {
        const jage::ui::Rect r = f.rect(name);
        jage::platform::Event e;
        e.type = jage::platform::EventType::MouseMove;
        e.x = r.x + 4;
        e.y = r.y + r.height / 2;
        f.app->handle_event(e);
        JAGE_CHECK(f.app->frame(0.016f));
    };
    const auto shown = [&](const std::string& name) { const jage::ui::Rect r = f.rect(name); return r.width > 0 && r.height > 0; };
    const auto press = [&](const std::string& name, bool alt) {
        if (const std::size_t dash = name.find('-'); name.starts_with("eye-") || name.starts_with("lock-")) hover("row-" + name.substr(dash + 1));
        const jage::ui::Rect r = f.rect(name);
        jage::platform::Event e;
        e.button = jage::platform::MouseButton::Left;
        e.x = r.x + r.width / 2;
        e.y = r.y + r.height / 2;
        e.mods.alt = alt;
        e.type = jage::platform::EventType::MouseDown;
        f.app->handle_event(e);
        e.type = jage::platform::EventType::MouseUp;
        f.app->handle_event(e);
        JAGE_CHECK(f.app->frame(0.016f));
    };
    const std::uint64_t hash = f.s.active()->doc->content_hash();
    const auto mark = [&](const std::set<std::uint64_t>& marks, jage::scene::LocalId id) { return ed::mark_of(marks, *f.s.active()->doc, id) == ed::Mark::Own; };
    // both icons only under the pointer and on the selected row, and the name takes their room
    hover("inspector-head");
    const float wide = f.doc().root().find("row-" + hero.str())->child(2)->box().world.width;
    JAGE_CHECK(!shown("eye-" + hero.str()) && !shown("lock-" + hero.str()) && shown("eye-" + other.str()) && shown("lock-" + other.str()));
    hover("row-" + hero.str());
    JAGE_CHECK(shown("eye-" + hero.str()) && shown("lock-" + hero.str()) && f.doc().root().find("row-" + hero.str())->child(2)->box().world.width < wide);
    press("eye-" + hero.str(), false);
    JAGE_CHECK(mark(f.s.edit_marks.hidden, hero) && !mark(f.s.edit_marks.hidden, other) && f.doc().root().find("viewport-hidden") != nullptr);
    press("eye-" + hero.str(), false);
    JAGE_CHECK(f.s.edit_marks.hidden.empty() && f.doc().root().find("viewport-hidden") == nullptr);
    press("eye-" + hero.str(), true);
    JAGE_CHECK(!mark(f.s.edit_marks.hidden, hero) && mark(f.s.edit_marks.hidden, other));
    press("eye-" + hero.str(), true);
    JAGE_CHECK(f.s.edit_marks.hidden.empty());
    press("lock-" + hero.str(), false);
    JAGE_CHECK(mark(f.s.edit_marks.locked, hero) && f.s.active()->doc->content_hash() == hash);
    hover("inspector-head");
    JAGE_CHECK(shown("lock-" + hero.str()) && !shown("eye-" + hero.str()));  // what is set stays in view
    // Enabled: the box at the name, one undo step, the row dimmed
    f.s.select({hero}, hero);
    f.s.touch("selection");
    JAGE_CHECK(f.app->frame(0.016f));
    const jage::ui::Element* box = f.doc().root().find("inspector-enabled");
    JAGE_CHECK(box != nullptr && box->checked());
    press("inspector-enabled", false);
    JAGE_CHECK(!ed::entity_enabled(*f.s.active()->doc, hero));
    const jage::ui::Element* row = f.doc().root().find("row-" + hero.str());
    JAGE_CHECK(row != nullptr && row->child(2)->has_class("jage-row__name--disabled"));
    JAGE_CHECK(f.s.run("edit.undo").ok && ed::entity_enabled(*f.s.active()->doc, hero));
    // of several selected objects the box switches every one, in one step
    f.s.select({hero, other}, hero);
    f.s.touch("selection");
    JAGE_CHECK(f.app->frame(0.016f));
    press("inspector-enabled", false);
    JAGE_CHECK(!ed::entity_enabled(*f.s.active()->doc, hero) && !ed::entity_enabled(*f.s.active()->doc, other));
    JAGE_CHECK(f.s.run("edit.undo").ok && ed::entity_enabled(*f.s.active()->doc, hero) && ed::entity_enabled(*f.s.active()->doc, other));
    // where they differ the box is mixed, and a press switches both on
    ed::set_entity_enabled(f.s, other, false);
    f.s.select({hero, other}, hero);
    f.s.touch("selection");
    JAGE_CHECK(f.app->frame(0.016f));
    JAGE_CHECK(f.doc().root().find("inspector-enabled")->has_class("jage-toggle--mixed"));
    press("inspector-enabled", false);
    JAGE_CHECK(ed::entity_enabled(*f.s.active()->doc, hero) && ed::entity_enabled(*f.s.active()->doc, other));
    JAGE_CHECK(f.app->frame(0.016f) && !f.doc().root().find("inspector-enabled")->has_class("jage-toggle--mixed"));
}

// The eye pressed and dragged over other rows gives them all its new state in one undo step; while the button is held only the icons show it.
JAGE_TEST(shell, the_eye_dragged_over_other_rows_hides_or_shows_them_all_in_one_step) {
    ShellFixture f("eye-sweep");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    std::vector<jage::scene::LocalId> ids{f.s.active()->doc->find_name("Hero")->id};
    for (const char* name : {"One", "Two", "Three"}) {
        JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value(name)}})).ok);
        ids.push_back(f.s.active()->doc->find_name(name)->id);
    }
    JAGE_CHECK(f.app->frame(0.016f));
    const auto row = [&](std::size_t i) { return f.rect("row-" + ids[i].str()); };
    const auto send = [&](p::EventType type, float x, std::size_t over) {
        p::Event e;
        e.type = type;
        e.button = p::MouseButton::Left;
        e.x = x;
        e.y = row(over).y + row(over).height / 2;
        f.app->handle_event(e);
        JAGE_CHECK(f.app->frame(0.016f));
    };
    const auto hidden = [&] {
        std::string out;
        for (const jage::scene::LocalId id : ids) out += ed::mark_of(f.s.edit_marks.hidden, *f.s.active()->doc, id) == ed::Mark::Own ? 'x' : '.';
        return out;
    };
    const auto icons = [&] {
        std::string out;
        for (const jage::scene::LocalId id : ids) {
            const jage::ui::Element* e = f.doc().root().find("eye-" + id.str());
            out += e == nullptr ? '?' : e->attribute("icon") == ed::icon_name(ed::Icon::EyeOff) ? 'x' : '.';
        }
        return out;
    };
    // rows follow each other in the order they were made
    JAGE_CHECK(row(0).y < row(1).y && row(1).y < row(2).y && row(2).y < row(3).y);
    const std::uint64_t hash = f.s.active()->doc->content_hash();
    send(p::EventType::MouseMove, row(0).x + 4, 0);
    const jage::ui::Rect eye = f.rect("eye-" + ids[0].str());
    JAGE_CHECK(eye.width > 0);
    const float x = eye.x + eye.width / 2;
    send(p::EventType::MouseMove, x, 0);
    send(p::EventType::MouseDown, x, 0);
    send(p::EventType::MouseMove, x, 1);
    send(p::EventType::MouseMove, x, 3);
    JAGE_CHECK(icons() == "xxxx" && hidden() == "....");
    send(p::EventType::MouseMove, x, 2);
    JAGE_CHECK(icons() == "xxx." && hidden() == "....");
    send(p::EventType::MouseUp, x, 2);
    JAGE_CHECK(hidden() == "xxx." && icons() == "xxx." && f.s.active()->doc->content_hash() == hash);
    JAGE_CHECK(f.s.run("edit.undo").ok && f.app->frame(0.016f) && hidden() == "...." && icons() == "....");
    JAGE_CHECK(f.s.run("edit.redo").ok && f.app->frame(0.016f) && hidden() == "xxx.");
    // upwards from a hidden one shows them again
    send(p::EventType::MouseMove, x, 2);
    send(p::EventType::MouseDown, x, 2);
    send(p::EventType::MouseMove, x, 1);
    send(p::EventType::MouseUp, x, 1);
    JAGE_CHECK(hidden() == "x...");
    // back on the pressed eye it is a click
    send(p::EventType::MouseMove, x, 3);
    send(p::EventType::MouseDown, x, 3);
    send(p::EventType::MouseMove, x, 1);
    send(p::EventType::MouseMove, x, 3);
    JAGE_CHECK(icons() == "x...");
    send(p::EventType::MouseUp, x, 3);
    JAGE_CHECK(hidden() == "x..x");
    // a child swept with its parent takes no mark of its own, so the parent shows it again
    JAGE_CHECK(f.s.run("view.show_all").ok && f.s.run("entity.reparent", obj({{"id", j::Value(ids[2].str())}, {"parent", j::Value(ids[1].str())}})).ok && f.app->frame(0.016f));
    JAGE_CHECK(row(1).y < row(2).y && row(2).y < row(3).y);
    send(p::EventType::MouseMove, x, 1);
    send(p::EventType::MouseDown, x, 1);
    send(p::EventType::MouseMove, x, 3);
    JAGE_CHECK(icons() == ".xxx");
    send(p::EventType::MouseUp, x, 3);
    JAGE_CHECK(hidden() == ".x.x" && icons() == ".xxx");
    JAGE_CHECK(f.s.run("view.hide", obj({{"id", j::Value(ids[1].str())}, {"on", j::Value(false)}})).ok && f.app->frame(0.016f) && icons() == "...x");
}

// Asset reference fields and pickers render real texture thumbnails, support keyboard navigation and Clear, and remaining material/inspector labels read as words.
JAGE_TEST(shell, asset_field_and_picker_show_real_thumbnails_keyboard_nav_and_readable_labels) {
    ShellFixture f("picker-thumbs");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const char* stills_dir = std::getenv("JAGE_EDITOR_PICKERS_STILLS");
    if (stills_dir != nullptr && *stills_dir != 0) {
        f.app->set_dpi(2.0f);
        f.app->set_size(1440, 900);
        JAGE_CHECK(f.app->frame(0.016f));
    }
    auto still = [&](const char* name) {
        if (stills_dir == nullptr || *stills_dir == 0) return;
        JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
        std::vector<std::uint8_t> pixels;
        std::string error;
        if (!f.app->screenshot(pixels, error)) { std::printf("    still %s: %s\n", name, error.c_str()); return; }
        jage::assets::Image img;
        img.width = f.app->main_window().width;
        img.height = f.app->main_window().height;
        img.pixels = std::move(pixels);
        const std::string out = p::join(stills_dir, std::string(name) + ".png");
        if (p::write_file(out, jage::assets::encode_png(img))) std::printf("    wrote %s (%ux%u)\n", out.c_str(), img.width, img.height);
    };
    auto make_png = [](std::uint8_t r, std::uint8_t g, std::uint8_t b, bool checker) {
        jage::assets::Image img; img.width = 32; img.height = 32; img.pixels.assign(32u * 32u * 4u, 255u);
        for (std::uint32_t y = 0; y < 32; ++y) for (std::uint32_t x = 0; x < 32; ++x) {
            const bool alt = checker && (((x / 8) + (y / 8)) & 1u) != 0;
            std::uint8_t* px = &img.pixels[(y * 32u + x) * 4u];
            px[0] = alt ? static_cast<std::uint8_t>(255 - r) : r;
            px[1] = alt ? static_cast<std::uint8_t>(255 - g) : g;
            px[2] = alt ? static_cast<std::uint8_t>(255 - b) : b;
            px[3] = 255;
        }
        return jage::assets::encode_png(img);
    };
    JAGE_CHECK(p::create_directories(p::join(f.root, "assets/textures")));
    JAGE_CHECK(p::write_file(p::join(f.root, "assets/textures/albedo.png"), make_png(220, 120, 45, false)));
    JAGE_CHECK(p::write_file(p::join(f.root, "assets/textures/checker.png"), make_png(45, 160, 230, true)));
    JAGE_CHECK(p::create_directories(p::join(f.root, "assets/materials")));
    JAGE_CHECK(p::write_text(p::join(f.root, "assets/materials/hull.material.json"), R"({"format":"jage-material","version":2,"name":"hull","shader":"TerrainLit","schema":"UrpTerrainMaterial","properties":{},"textures":{}})"));
    JAGE_CHECK(f.s.run("asset.scan").ok);

    const auto albedo = f.s.assets()->find_path("textures/albedo.png");
    const auto checker = f.s.assets()->find_path("textures/checker.png");
    JAGE_CHECK(albedo != nullptr && checker != nullptr);
    if (albedo == nullptr || checker == nullptr) return;
    const std::string hero = f.s.primary().str();
    const ed::CommandResult rc = f.s.run("entity.create", obj({{"name", j::Value("Companion")}}));
    JAGE_CHECK(rc.ok);
    if (!rc.ok) return;
    const std::string comp_id = rc.value.find("created")->as_string();
    JAGE_CHECK(f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(hero)})}, {"primary", j::Value(hero)}})).ok);
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(hero)}, {"type", j::Value("EveryKind")}, {"value", obj({{"target", j::Value(comp_id)}, {"sprite", j::Value(albedo->id.str())}})}})).ok);
    JAGE_CHECK(f.s.run("inspector.fold", obj({{"type", j::Value("Transform")}, {"folded", j::Value(true)}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));

    // Asset field shows real Image thumbnail and name; EntityRef shows name and enabled target button
    jage::ui::Element* tex_row = f.doc().root().find("field-EveryKind-sprite");
    jage::ui::Element* ent_row = f.doc().root().find("field-EveryKind-target");
    JAGE_CHECK(tex_row != nullptr && ent_row != nullptr);
    if (tex_row == nullptr || ent_row == nullptr) return;
    jage::ui::Element* tex_val = tex_row->child(1);
    JAGE_CHECK(tex_val->child_count() >= 2 && tex_val->child(0)->type() == "Image" && tex_val->child(0)->attribute("src") == "asset:textures/albedo.png" && tex_val->child(1)->text() == "albedo");
    jage::ui::Element* ent_val = ent_row->child(1);
    JAGE_CHECK(ent_val->child_count() >= 2 && ent_val->child(1)->text() == "Companion");
    for (int idx = 0; idx < 3; ++idx) { jage::ui::Element* fr = f.doc().root().find("field-EveryKind-fixed." + std::to_string(idx)); JAGE_CHECK(fr != nullptr && fr->child(0)->text() == "Fixed " + std::to_string(idx)); }
    still("01-texture-field-thumbnail-and-target");

    auto click_el = [&](const jage::ui::Element& el) {
        const jage::ui::Rect r = el.box().world;
        jage::platform::Event e{};
        e.button = jage::platform::MouseButton::Left;
        e.x = r.x + r.width * 0.5f; e.y = r.y + r.height * 0.5f;
        e.type = jage::platform::EventType::MouseDown; f.app->handle_event(e);
        e.type = jage::platform::EventType::MouseUp; f.app->handle_event(e);
    };
    auto send_key = [&](jage::platform::Key k) {
        jage::platform::Event e{};
        e.type = jage::platform::EventType::KeyDown;
        e.key = k;
        f.app->handle_event(e);
    };
    auto send_text = [&](std::string_view s) {
        for (const char c : s) {
            jage::platform::Event e{};
            e.type = jage::platform::EventType::Text;
            e.codepoint = static_cast<std::uint32_t>(static_cast<unsigned char>(c));
            f.app->handle_event(e);
        }
    };

    // Open texture picker via platform click: verify Select Texture title, real Image thumbnails, Down + Enter picks checker
    jage::ui::Element* tex_pick = tex_row->child(2);
    click_el(*tex_pick);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    jage::ui::Element* picker = nullptr;
    f.doc().root().visit([&](jage::ui::Element& el) { if (picker == nullptr && el.has_class("jage-picker") && el.style().display != jage::ui::Display::None) picker = &el; });
    JAGE_CHECK(picker != nullptr);
    if (picker == nullptr) return;
    std::string title_text;
    int thumb_images = 0;
    picker->visit([&](jage::ui::Element& el) {
        if (el.has_class("jage-picker__title")) title_text = el.text();
        if (el.type() == "Image" && el.has_class("jage-thumb-image")) ++thumb_images;
    });
    JAGE_CHECK(title_text == "Select Texture" && thumb_images >= 2);
    still("02-picker-texture-thumbnails");

    // Keyboard Down selects checker (2nd row) and Enter commits it
    send_key(jage::platform::Key::Down);
    send_key(jage::platform::Key::Enter);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    JAGE_CHECK(f.s.active()->doc->find(f.s.primary())->components.at("EveryKind").find("sprite")->as_string() == checker->id.str());
    tex_row = f.doc().root().find("field-EveryKind-sprite");
    JAGE_CHECK(tex_row != nullptr && tex_row->child(1)->child(0)->attribute("src") == "asset:textures/checker.png");

    // Reopen texture picker and click Clear ("None") button -> clears field back to empty
    click_el(*tex_row->child(2));
    JAGE_CHECK(f.app->frame(0.016f));
    jage::ui::Element* clear_btn = nullptr;
    f.doc().root().visit([&](jage::ui::Element& el) { if (clear_btn == nullptr && el.has_class("jage-picker__clear")) clear_btn = &el; });
    JAGE_CHECK(clear_btn != nullptr);
    if (clear_btn != nullptr) {
        click_el(*clear_btn);
        JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
        JAGE_CHECK(f.s.active()->doc->find(f.s.primary())->components.at("EveryKind").find("sprite")->as_string().empty());
    }

    // Open EntityRef picker, search "Comp" via platform text events, capture still 03, Escape closes cleanly
    ent_row = f.doc().root().find("field-EveryKind-target");
    JAGE_CHECK(ent_row != nullptr);
    if (ent_row != nullptr) {
        click_el(*ent_row->child(2));
        JAGE_CHECK(f.app->frame(0.016f));
        send_text("Comp");
        JAGE_CHECK(f.app->frame(0.016f));
        still("03-picker-entity-search");
        send_key(jage::platform::Key::Escape);
        JAGE_CHECK(f.app->frame(0.016f));
    }

    // Check remaining readable labels on material detail panel (Temporal Response, Reactive Scale)
    const auto mat = f.s.assets()->find_path("materials/hull.material.json");
    JAGE_CHECK(mat != nullptr && f.s.run("material.inspect", obj({{"path", j::Value("materials/hull.material.json")}})).ok && f.app->frame(0.016f) && f.app->frame(0.016f));
    jage::ui::Element* tr_row = f.doc().root().find("field-material-temporal_response");
    jage::ui::Element* rs_row = f.doc().root().find("field-material-reactive_scale");
    JAGE_CHECK(tr_row != nullptr && tr_row->child(0)->text() == "Temporal Response");
    JAGE_CHECK(rs_row != nullptr && rs_row->child(0)->text() == "Reactive Scale");
    if (jage::ui::Element* sp = nullptr; true) {
        f.doc().root().visit([&](jage::ui::Element& el) { if (sp == nullptr && el.has_class("jage-splitter--v")) sp = &el; });
        if (sp != nullptr) {
            const jage::ui::Rect sr = sp->box().world;
            const std::uint32_t win = f.app->host().main_window().window;
            p::Event dn; dn.type = p::EventType::MouseDown; dn.window = win; dn.button = p::MouseButton::Left; dn.x = sr.x + sr.width * 0.5f; dn.y = sr.y + sr.height * 0.5f;
            p::Event mv; mv.type = p::EventType::MouseMove; mv.window = win; mv.x = dn.x; mv.y = 220.0f;
            p::Event up; up.type = p::EventType::MouseUp; up.window = win; up.button = p::MouseButton::Left; up.x = dn.x; up.y = 220.0f;
            f.app->host().handle_event(dn); f.app->host().handle_event(mv); f.app->host().handle_event(up);
            JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
        }
    }
    still("05-material-readable-labels");
}

// Dragging an entity from Hierarchy onto an EntityRef field and an asset from Project onto a compatible AssetRef field assigns in one undo step, rejects wrong asset types, and the target button selects the referenced object.
JAGE_TEST(shell, drag_from_hierarchy_and_project_onto_reference_fields_and_target_button_selects) {
    ShellFixture f("picker-drag");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const char* stills_dir = std::getenv("JAGE_EDITOR_PICKERS_STILLS");
    if (stills_dir != nullptr && *stills_dir != 0) {
        f.app->set_dpi(2.0f);
        f.app->set_size(1440, 900);
        JAGE_CHECK(f.app->frame(0.016f));
    }
    auto still = [&](const char* name) {
        if (stills_dir == nullptr || *stills_dir == 0) return;
        JAGE_CHECK(f.app->frame(0.016f));
        std::vector<std::uint8_t> pixels;
        std::string error;
        if (!f.app->screenshot(pixels, error)) { std::printf("    still %s: %s\n", name, error.c_str()); return; }
        jage::assets::Image img;
        img.width = f.app->main_window().width;
        img.height = f.app->main_window().height;
        img.pixels = std::move(pixels);
        const std::string out = p::join(stills_dir, std::string(name) + ".png");
        if (p::write_file(out, jage::assets::encode_png(img))) std::printf("    wrote %s (%ux%u)\n", out.c_str(), img.width, img.height);
    };

    jage::assets::Image img; img.width = 32; img.height = 32; img.pixels.assign(32u * 32u * 4u, 255u);
    for (std::uint32_t y = 0; y < 32; ++y) for (std::uint32_t x = 0; x < 32; ++x) {
        std::uint8_t* px = &img.pixels[(y * 32u + x) * 4u];
        px[0] = 70; px[1] = 190; px[2] = 110; px[3] = 255;
    }
    JAGE_CHECK(p::create_directories(p::join(f.root, "assets/textures")) && p::write_file(p::join(f.root, "assets/textures/leaf.png"), jage::assets::encode_png(img)));
    JAGE_CHECK(f.s.run("asset.scan").ok);
    const auto leaf = f.s.assets()->find_path("textures/leaf.png");
    JAGE_CHECK(leaf != nullptr);
    if (leaf == nullptr) return;

    const std::string hero = f.s.primary().str();
    const ed::CommandResult rt = f.s.run("entity.create", obj({{"name", j::Value("TargetObj")}}));
    JAGE_CHECK(rt.ok);
    if (!rt.ok) return;
    const std::string target_id = rt.value.find("created")->as_string();
    JAGE_CHECK(f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(hero)})}, {"primary", j::Value(hero)}})).ok);
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(hero)}, {"type", j::Value("EveryKind")}})).ok);
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(hero)}, {"type", j::Value("MeshRenderer")}})).ok);
    JAGE_CHECK(f.s.run("inspector.fold", obj({{"type", j::Value("Transform")}, {"folded", j::Value(true)}})).ok);
    JAGE_CHECK(f.s.run("asset.show", obj({{"id", j::Value(leaf->id.str())}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));

    auto send_ptr = [&](jage::platform::EventType type, float x, float y) {
        jage::platform::Event e{};
        e.type = type;
        e.button = jage::platform::MouseButton::Left;
        e.x = x; e.y = y;
        f.app->handle_event(e);
    };
    // a press, a move in four steps with a frame each; true when a field under the pointer takes the payload
    auto drag_over = [&](float ax, float ay, float bx, float by) {
        send_ptr(jage::platform::EventType::MouseMove, ax, ay);
        send_ptr(jage::platform::EventType::MouseDown, ax, ay);
        for (int i = 1; i <= 4; ++i) {
            send_ptr(jage::platform::EventType::MouseMove, ax + (bx - ax) * static_cast<float>(i) / 4, ay + (by - ay) * static_cast<float>(i) / 4);
            (void)f.app->frame(0.016f);
        }
        return f.doc().drag().accepted();
    };

    // 1. Drag TargetObj row from Hierarchy onto EveryKind.target in Inspector -> highlights drop target & sets reference in 1 undo step
    jage::ui::Element* hrow = f.doc().root().find("row-" + target_id);
    jage::ui::Element* ent_field_row = f.doc().root().find("field-EveryKind-target");
    JAGE_CHECK(hrow != nullptr && ent_field_row != nullptr);
    if (hrow == nullptr || ent_field_row == nullptr) return;
    jage::ui::Element* ent_drop = ent_field_row->child(1);
    const jage::ui::Rect hr = hrow->box().world;
    const jage::ui::Rect er = ent_drop->box().world;
    const std::size_t steps1 = f.s.active()->undo->undo_count();
    JAGE_CHECK(drag_over(hr.x + 30.0f, hr.y + hr.height * 0.5f, er.x + er.width * 0.5f, er.y + er.height * 0.5f));
    still("04-drag-drop-highlight");
    send_ptr(jage::platform::EventType::MouseUp, er.x + er.width * 0.5f, er.y + er.height * 0.5f);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    JAGE_CHECK(f.s.active()->doc->find(jage::scene::LocalId::parse(hero))->components.at("EveryKind").find("target")->as_string() == target_id);
    JAGE_CHECK(f.s.active()->undo->undo_count() == steps1 + 1);

    // 2. Click the small target button beside EveryKind.target -> selects TargetObj
    jage::ui::Element* ent_target_btn = nullptr;
    f.doc().root().visit([&](jage::ui::Element& el) { if (el.attribute("data-entity-target") == "EveryKind/target") ent_target_btn = &el; });
    JAGE_CHECK(ent_target_btn != nullptr && ent_target_btn->enabled());
    if (ent_target_btn != nullptr) {
        const jage::ui::Rect tr = ent_target_btn->box().world;
        send_ptr(jage::platform::EventType::MouseDown, tr.x + tr.width * 0.5f, tr.y + tr.height * 0.5f);
        send_ptr(jage::platform::EventType::MouseUp, tr.x + tr.width * 0.5f, tr.y + tr.height * 0.5f);
        JAGE_CHECK(f.app->frame(0.016f));
        JAGE_CHECK(f.s.primary().str() == target_id);
    }

    // 3. Reselect Hero; drag leaf.png from Project panel onto EveryKind.sprite (Texture) -> assigns with thumbnail in 1 undo step
    JAGE_CHECK(f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(hero)})}, {"primary", j::Value(hero)}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    jage::ui::Element* leaf_row = nullptr;
    f.doc().root().visit([&](jage::ui::Element& el) { if (el.attribute("data-asset") == "textures/leaf.png" && el.box().world.width > 0) leaf_row = &el; });
    jage::ui::Element* tex_field_row = f.doc().root().find("field-EveryKind-sprite");
    jage::ui::Element* mesh_field_row = f.doc().root().find("field-MeshRenderer-mesh");
    JAGE_CHECK(leaf_row != nullptr && tex_field_row != nullptr && mesh_field_row != nullptr);
    if (leaf_row == nullptr || tex_field_row == nullptr || mesh_field_row == nullptr) return;
    const jage::ui::Rect lr = leaf_row->box().world;
    const jage::ui::Rect sr = tex_field_row->child(1)->box().world;
    const jage::ui::Rect mr = mesh_field_row->child(1)->box().world;

    // Wrong type drop: dragging texture onto MeshRenderer.mesh does NOT highlight or assign
    JAGE_CHECK(!drag_over(lr.x + 20.0f, lr.y + lr.height * 0.5f, mr.x + mr.width * 0.5f, mr.y + mr.height * 0.5f));
    send_ptr(jage::platform::EventType::MouseUp, mr.x + mr.width * 0.5f, mr.y + mr.height * 0.5f);
    JAGE_CHECK(f.app->frame(0.016f));
    JAGE_CHECK(f.s.active()->doc->find(jage::scene::LocalId::parse(hero))->components.at("MeshRenderer").find("mesh")->as_string().empty());

    // Compatible type drop: dragging texture onto EveryKind.sprite highlights and assigns in 1 undo step
    const std::size_t steps2 = f.s.active()->undo->undo_count();
    JAGE_CHECK(drag_over(lr.x + 20.0f, lr.y + lr.height * 0.5f, sr.x + sr.width * 0.5f, sr.y + sr.height * 0.5f));
    send_ptr(jage::platform::EventType::MouseUp, sr.x + sr.width * 0.5f, sr.y + sr.height * 0.5f);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    JAGE_CHECK(f.s.active()->doc->find(jage::scene::LocalId::parse(hero))->components.at("EveryKind").find("sprite")->as_string() == leaf->id.str());
    JAGE_CHECK(f.s.active()->undo->undo_count() == steps2 + 1);

    // 4. Click small target button beside EveryKind.sprite -> reveals leaf.png in Project
    f.s.asset_selection.clear();
    jage::ui::Element* asset_target_btn = nullptr;
    f.doc().root().visit([&](jage::ui::Element& el) { if (el.attribute("data-asset-target") == "EveryKind/sprite") asset_target_btn = &el; });
    JAGE_CHECK(asset_target_btn != nullptr && asset_target_btn->enabled());
    if (asset_target_btn != nullptr) {
        const jage::ui::Rect atr = asset_target_btn->box().world;
        send_ptr(jage::platform::EventType::MouseDown, atr.x + atr.width * 0.5f, atr.y + atr.height * 0.5f);
        send_ptr(jage::platform::EventType::MouseUp, atr.x + atr.width * 0.5f, atr.y + atr.height * 0.5f);
        JAGE_CHECK(f.app->frame(0.016f) && f.s.asset_selection == "textures/leaf.png");
    }
}

namespace {
// A project with Hero selected and no window.
struct SessionFixture {
    jage::test::TempDir root_dir;
    std::string root;
    ed::Session s;
    bool ok = false;
    explicit SessionFixture(const char* tag) : root_dir(temp_project(tag)), root(root_dir.path()) {
        s.autosave_enabled = false;
        std::string error;
        ok = s.open_project(root, error) && s.open_scene("main", error) != nullptr && s.run("entity.create", obj({{"name", j::Value("Hero")}})).ok;
    }
};
// Two textures and a material in assets/textures, Hero and Second with RefLists, Level/Door as an entity to refer to (manual 14, "References by drag and drop").
template <typename Base>
struct RefFixture : Base {
    std::string hero, second, level, door, leaf, bark;
    bool ready = false;
    explicit RefFixture(const char* tag) : Base(tag) {
        ed::Session& s = this->s;
        if (!this->ok) return;
        jage::assets::Image img; img.width = 8; img.height = 8; img.pixels.assign(8u * 8u * 4u, 200u);
        bool written = p::create_directories(p::join(this->root, "assets/textures")) && p::write_file(p::join(this->root, "assets/textures/leaf.png"), jage::assets::encode_png(img)) && p::write_file(p::join(this->root, "assets/textures/bark.png"), jage::assets::encode_png(img));
        written = written && p::write_text(p::join(this->root, "assets/textures/slate.material.json"), R"({"format":"jage-material","version":2,"name":"slate","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{}})");
        if (!written || !s.run("asset.scan").ok || s.assets()->find_path("textures/leaf.png") == nullptr || s.assets()->find_path("textures/bark.png") == nullptr) return;
        leaf = s.assets()->find_path("textures/leaf.png")->id.str();
        bark = s.assets()->find_path("textures/bark.png")->id.str();
        hero = s.primary().str();
        const auto made = [&](const char* name, const std::string& parent) { const ed::CommandResult r = s.run("entity.create", obj({{"name", j::Value(name)}, {"parent", j::Value(parent)}})); return r.ok ? r.value.find("created")->as_string() : std::string(); };
        second = made("Second", "");
        level = made("Level", "");
        door = made("Door", level);
        ready = !second.empty() && !door.empty() && s.run("component.add", obj({{"ids", j::Value(j::Array{j::Value(hero), j::Value(second)})}, {"type", j::Value("RefLists")}})).ok;
    }
    [[nodiscard]] const j::Value& refs(const std::string& id) { return this->s.active()->doc->find(jage::scene::LocalId::parse(id))->components.at("RefLists"); }
    [[nodiscard]] std::string list(const std::string& id, const char* field) { std::string out = j::write_line(*refs(id).find(field)); out.pop_back(); return out; }
    [[nodiscard]] std::size_t steps() { return this->s.active()->undo->undo_count(); }
};
}  // namespace

namespace {
// Two ordinary pictures and Hero with an empty SpriteRenderer; floor.png is also the picture of a material.
struct OwnPictureFixture : SessionFixture {
    std::string hero, own, floor;
    bool ready = false;
    explicit OwnPictureFixture(const char* tag) : SessionFixture(tag) {
        if (!ok) return;
        jage::assets::Image img; img.width = 8; img.height = 8; img.pixels.assign(8u * 8u * 4u, 200u);
        const std::string folder = p::join(root, "assets/sprites");
        bool written = p::create_directories(folder);
        for (const char* name : {"My Hero.png", "floor.png", "sheet.png", "a#b.png"}) written = written && p::write_file(p::join(folder, name), jage::assets::encode_png(img));
        if (!written || !s.run("asset.scan").ok) return;
        own = id_of("sprites/My Hero.png");
        floor = id_of("sprites/floor.png");
        hero = s.primary().str();
        ready = p::write_text(p::join(folder, "floor.material.json"), R"({"format":"jage-material","version":2,"name":"floor","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{},"textures":{"_BaseMap":")" + floor + "\"}}") &&
                s.run("asset.settings.set", obj({{"path", j::Value("sprites/sheet.png")}, {"field", j::Value("sprite_mode")}, {"value", j::Value("multiple")}})).ok && s.run("asset.scan").ok &&
                s.run("component.add", obj({{"id", j::Value(hero)}, {"type", j::Value("SpriteRenderer")}})).ok && !own.empty() && !floor.empty();
        s.clear_console();
    }
    [[nodiscard]] std::string id_of(const char* path) { const auto r = s.assets()->find_path(path); return r != nullptr ? r->id.str() : std::string(); }
    [[nodiscard]] j::Value settings(const std::string& id) {
        const auto manifest = s.assets()->manifest_snapshot();
        const jage::assets::ManifestEntry* e = manifest->find(jage::assets::AssetId::parse(id));
        return e != nullptr && e->settings.type() == j::Type::Object ? e->settings : j::Value(j::Object{});
    }
    [[nodiscard]] std::string sprite() {
        const j::Value* v = s.active()->doc->find(jage::scene::LocalId::parse(hero))->components.at("SpriteRenderer").find("sprite");
        return v != nullptr && v->type() == j::Type::String ? v->as_string() : std::string();
    }
    [[nodiscard]] ed::CommandResult assign(const char* path) {
        ed::CommandResult r = s.run("property.assign", obj({{"id", j::Value(hero)}, {"type", j::Value("SpriteRenderer")}, {"field", j::Value("sprite")}, {"assets", j::Value(j::Array{j::Value(path)})}}));
        std::printf("    %s: %s\n", path, r.ok ? "taken" : r.error.c_str());
        return r;
    }
    [[nodiscard]] std::vector<std::string> told() {
        std::vector<std::string> out;
        for (const ed::ConsoleEntry& c : s.console()) if (c.message.find("is a sprite now") != std::string::npos) out.push_back(c.message);
        return out;
    }
    [[nodiscard]] std::size_t steps() { return s.active()->undo->undo_count(); }
};
}  // namespace

// An own picture on a sprite field: its import setting changes with the assignment, in one undo step and with one line in the Console.
JAGE_TEST(commands, an_own_picture_on_a_sprite_field_becomes_a_sprite_in_one_undo_step) {
    OwnPictureFixture f("own-picture");
    JAGE_CHECK(f.ready);
    if (!f.ready) return;
    const std::size_t before = f.steps();
    const ed::CommandResult r = f.assign("sprites/My Hero.png");
    jage::assets::SpriteInfo info;
    const jage::assets::AssetId own = jage::assets::AssetId::parse(f.own);
    JAGE_CHECK(r.ok && f.sprite() == f.own && f.steps() == before + 1);
    JAGE_CHECK(j::write_line(f.settings(f.own)) == "{\"sprite_mode\":\"single\"}\n");
    JAGE_CHECK(jage::assets::read_sprite(*f.s.assets(), own, info) && info.def.name == "My Hero" && info.def.rect.width == 8);
    const std::vector<std::string> told = f.told();
    for (const std::string& line : told) std::printf("    %s\n", line.c_str());
    JAGE_CHECK(told.size() == 1 && told[0].find("sprites/My Hero.png") == 0 && told[0].find("uses it too") == std::string::npos);
    const j::Value* made = r.value.find("made_sprites");
    JAGE_CHECK(made != nullptr && made->type() == j::Type::Array && made->as_array().size() == 1);
    std::string saved;
    JAGE_CHECK(p::read_text(p::join(f.root, "assets.manifest.json"), saved) && saved.find("\"sprite_mode\": \"single\"") != std::string::npos);
    // one undo takes back the field and the import setting, a redo brings both
    JAGE_CHECK(f.s.run("edit.undo").ok && f.s.run("asset.scan").ok);
    JAGE_CHECK(f.sprite().empty() && f.settings(f.own).as_object().empty() && !jage::assets::read_sprite(*f.s.assets(), own, info) && f.steps() == before);
    JAGE_CHECK(f.s.run("edit.redo").ok && f.s.run("asset.scan").ok);
    JAGE_CHECK(f.sprite() == f.own && jage::assets::read_sprite(*f.s.assets(), own, info));
    // a sprite already: nothing to change and nothing to say
    f.s.clear_console();
    JAGE_CHECK(f.assign("sprites/My Hero.png").ok && f.told().empty());
}

// The picture is a material's too: there it draws as before, which the explicit settings hold, and the line names the material.
JAGE_TEST(commands, a_picture_a_material_draws_keeps_its_look_there_when_it_becomes_a_sprite) {
    const jage::jobs::ScopedStart pool;
    for (const bool window : {false, true}) {
        OwnPictureFixture f(window ? "own-picture-window" : "own-picture-shared");
        JAGE_CHECK(f.ready);
        if (!f.ready) return;
        if (window) f.s.frame_loop = f.s.watch_in_background = true;
        const std::size_t before = f.steps();
        JAGE_CHECK(f.assign("sprites/floor.png").ok && f.sprite() == f.floor);
        const jage::test::HangDeadline wait(60);
        while (window && wait.open() && (!f.s.files_running().empty() || f.told().empty())) { f.s.poll_assets(); f.s.finish_ended_background(); p::sleep_ns(1'000'000); }
        const j::Value now = f.settings(f.floor);
        std::printf("    %s", j::write_line(now).c_str());
        const std::vector<std::string> told = f.told();
        for (const std::string& line : told) std::printf("    %s\n", line.c_str());
        JAGE_CHECK(told.size() == 1 && told[0].find("assets/sprites/floor.material.json uses it too") != std::string::npos && f.steps() == before + 1);
        JAGE_CHECK(now.find("sprite_mode") != nullptr && now.find("mipmaps") != nullptr && now.find("mipmaps")->as_bool() && now.find("wrap_u") != nullptr && now.find("wrap_u")->as_string() == "repeat" &&
                   now.find("wrap_v") != nullptr && now.find("alpha_dilate") != nullptr && !now.find("alpha_dilate")->as_bool());
        JAGE_CHECK(f.s.run("edit.undo").ok && f.sprite().empty() && f.settings(f.floor).as_object().empty());
    }
}

// What cannot be a sprite is refused with its reason and stays as it was.
JAGE_TEST(commands, a_picture_that_cannot_be_a_sprite_is_refused_and_unchanged) {
    OwnPictureFixture f("own-picture-refused");
    JAGE_CHECK(f.ready);
    if (!f.ready) return;
    const std::size_t before = f.steps();
    const ed::CommandResult uncut = f.assign("sprites/sheet.png"), named = f.assign("sprites/a#b.png"), material = f.assign("sprites/floor.material.json");
    JAGE_CHECK(!uncut.ok && uncut.error.find("Window > Sprite Slicer") != std::string::npos && !material.ok && !named.ok);
    const ed::CommandResult by_id = f.s.run("property.set", obj({{"id", j::Value(f.hero)}, {"type", j::Value("SpriteRenderer")}, {"field", j::Value("sprite")}, {"value", j::Value(f.id_of("sprites/a#b.png"))}}));
    std::printf("    by id: %s\n", by_id.error.c_str());
    JAGE_CHECK(!by_id.ok && by_id.error.find("cannot become a sprite") != std::string::npos);
    JAGE_CHECK(f.steps() == before && f.sprite().empty() && f.settings(f.id_of("sprites/a#b.png")).as_object().empty() && f.told().empty());
}

// A field that holds an asset takes its id, its path or an empty text; any other text is refused and leaves the field.
JAGE_TEST(commands, property_set_takes_an_asset_by_its_path_and_refuses_a_text_that_names_none) {
    RefFixture<SessionFixture> f("set-assets");
    JAGE_CHECK(f.ready);
    if (!f.ready) return;
    const auto set = [&](const char* field, j::Value value) { return f.s.run("property.set", obj({{"id", j::Value(f.hero)}, {"type", j::Value("RefLists")}, {"field", j::Value(field)}, {"value", std::move(value)}})); };
    const auto icon = [&] { return f.refs(f.hero).find("icon")->as_string(); };
    JAGE_CHECK(set("icon", j::Value("textures/leaf.png")).ok && icon() == f.leaf && set("icon", j::Value("assets/textures/bark.png")).ok && icon() == f.bark && set("icon", j::Value(f.leaf)).ok && icon() == f.leaf);
    const std::size_t before = f.steps();
    for (const char* text : {"textures/none.png", "beach", "decal", "934e6ae7a15485", "textures/slate.material.json"}) {
        const ed::CommandResult r = set("icon", j::Value(text));
        std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(!r.ok && r.error.starts_with("RefLists.icon takes an asset's id or its path below assets/: ") && icon() == f.leaf);
    }
    JAGE_CHECK(!set("textures", j::Value(j::Array{j::Value("textures/leaf.png"), j::Value("beach")})).ok && f.steps() == before);
    JAGE_CHECK(set("textures", j::Value(j::Array{j::Value("textures/leaf.png"), j::Value(f.bark)})).ok && f.list(f.hero, "textures") == "[\"" + f.leaf + "\",\"" + f.bark + "\"]");
    JAGE_CHECK(set("textures.0", j::Value("textures/bark.png")).ok && !set("textures.0", j::Value("beach")).ok && f.list(f.hero, "textures") == "[\"" + f.bark + "\",\"" + f.bark + "\"]");
    JAGE_CHECK(set("icon", j::Value("")).ok && icon().empty());
    // several objects, a value each: one that names nothing leaves them all
    const auto each = [&](const char* second) {
        return f.s.run("property.set", obj({{"ids", j::Value(j::Array{j::Value(f.hero), j::Value(f.second)})}, {"type", j::Value("RefLists")}, {"field", j::Value("icon")}, {"values", j::Value(j::Array{j::Value("textures/leaf.png"), j::Value(second)})}}));
    };
    JAGE_CHECK(!each("beach").ok && icon().empty() && each("textures/bark.png").ok && icon() == f.leaf && f.refs(f.second).find("icon")->as_string() == f.bark);
    // a whole component
    const auto add = [&](const char* text) { return f.s.run("component.add", obj({{"id", j::Value(f.hero)}, {"type", j::Value("RefLists")}, {"value", obj({{"icon", j::Value(text)}})}})); };
    const ed::CommandResult wrong = add("beach");
    JAGE_CHECK(!wrong.ok && wrong.error.starts_with("RefLists.icon takes") && icon() == f.leaf && add("textures/bark.png").ok && icon() == f.bark);
}

// The command twin of a drop: a reference by path, a refused type with its reason, a list insert and the whole selection, each one undo step.
JAGE_TEST(commands, property_assign_sets_references_by_path_refuses_other_types_inserts_into_lists_and_edits_every_selected_entity) {
    RefFixture<SessionFixture> f("assign-refs");
    JAGE_CHECK(f.ready);
    if (!f.ready) return;
    const auto assign = [&](std::initializer_list<std::pair<const char*, j::Value>> args) { return f.s.run("property.assign", obj(args)); };
    const auto one = [](const std::string& v) { return j::Value(j::Array{j::Value(v)}); };
    // an asset by path, one undo step
    std::size_t before = f.steps();
    JAGE_CHECK(assign({{"id", j::Value(f.hero)}, {"type", j::Value("RefLists")}, {"field", j::Value("icon")}, {"assets", one("textures/leaf.png")}}).ok);
    JAGE_CHECK(f.refs(f.hero).find("icon")->as_string() == f.leaf && f.steps() == before + 1);
    // another type, an entity for an asset and an asset for an entity are refused with their reason and change nothing
    before = f.steps();
    const ed::CommandResult material = assign({{"id", j::Value(f.hero)}, {"type", j::Value("RefLists")}, {"field", j::Value("icon")}, {"assets", one("textures/slate.material.json")}});
    const ed::CommandResult entity = assign({{"id", j::Value(f.hero)}, {"type", j::Value("RefLists")}, {"field", j::Value("icon")}, {"entities", one(f.door)}});
    const ed::CommandResult asset = assign({{"id", j::Value(f.hero)}, {"type", j::Value("RefLists")}, {"field", j::Value("target")}, {"assets", one("textures/leaf.png")}});
    std::printf("    refused: %s | %s | %s\n", material.error.c_str(), entity.error.c_str(), asset.error.c_str());
    JAGE_CHECK(!material.ok && material.error.find("slate.material.json is no Texture") != std::string::npos);
    JAGE_CHECK(!entity.ok && entity.error == "RefLists.icon holds Texture assets: pass assets" && !asset.ok && asset.error == "RefLists.target holds entities: pass entities");
    JAGE_CHECK(f.refs(f.hero).find("icon")->as_string() == f.leaf && f.steps() == before);
    // an entity by its path of names, and by its id
    JAGE_CHECK(assign({{"id", j::Value(f.hero)}, {"type", j::Value("RefLists")}, {"field", j::Value("target")}, {"entities", one("Level/Door")}}).ok && f.refs(f.hero).find("target")->as_string() == f.door);
    JAGE_CHECK(!assign({{"id", j::Value(f.hero)}, {"type", j::Value("RefLists")}, {"field", j::Value("target")}, {"entities", one("Level/Gate")}}).ok);
    // a list: appended in order, then one inserted at an entry, one undo step each; past the end refused
    JAGE_CHECK(assign({{"id", j::Value(f.hero)}, {"type", j::Value("RefLists")}, {"field", j::Value("textures")}, {"assets", j::Value(j::Array{j::Value("textures/leaf.png"), j::Value("assets/textures/bark.png")})}}).ok);
    JAGE_CHECK(f.list(f.hero, "textures") == "[\"" + f.leaf + "\",\"" + f.bark + "\"]");
    before = f.steps();
    JAGE_CHECK(assign({{"id", j::Value(f.hero)}, {"type", j::Value("RefLists")}, {"field", j::Value("textures")}, {"assets", one(f.bark)}, {"index", j::Value(std::int64_t{1})}}).ok);
    JAGE_CHECK(f.list(f.hero, "textures") == "[\"" + f.leaf + "\",\"" + f.bark + "\",\"" + f.bark + "\"]" && f.steps() == before + 1);
    JAGE_CHECK(!assign({{"id", j::Value(f.hero)}, {"type", j::Value("RefLists")}, {"field", j::Value("textures")}, {"assets", one(f.bark)}, {"index", j::Value(std::int64_t{9})}}).ok);
    JAGE_CHECK(f.s.run("edit.undo").ok && f.list(f.hero, "textures") == "[\"" + f.leaf + "\",\"" + f.bark + "\"]");
    // an entry of the list is one reference
    JAGE_CHECK(assign({{"id", j::Value(f.hero)}, {"type", j::Value("RefLists")}, {"field", j::Value("textures.0")}, {"assets", one("textures/bark.png")}}).ok && f.list(f.hero, "textures") == "[\"" + f.bark + "\",\"" + f.bark + "\"]");
    // without ids the whole selection, each entity's own list, in one undo step
    JAGE_CHECK(f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(f.hero), j::Value(f.second)})}, {"primary", j::Value(f.hero)}})).ok);
    before = f.steps();
    JAGE_CHECK(assign({{"type", j::Value("RefLists")}, {"field", j::Value("targets")}, {"entities", j::Value(j::Array{j::Value(f.door), j::Value("Level")})}}).ok);
    JAGE_CHECK(assign({{"type", j::Value("RefLists")}, {"field", j::Value("textures")}, {"assets", one("textures/leaf.png")}}).ok);
    std::printf("    hero %s, second %s\n", f.list(f.hero, "textures").c_str(), f.list(f.second, "textures").c_str());
    JAGE_CHECK(f.list(f.hero, "targets") == "[\"" + f.door + "\",\"" + f.level + "\"]" && f.list(f.second, "targets") == f.list(f.hero, "targets"));
    JAGE_CHECK(f.list(f.hero, "textures") == "[\"" + f.bark + "\",\"" + f.bark + "\",\"" + f.leaf + "\"]" && f.list(f.second, "textures") == "[\"" + f.leaf + "\"]");
    JAGE_CHECK(f.steps() == before + 2 && f.s.run("edit.undo").ok && f.list(f.second, "textures") == "[]" && f.list(f.hero, "textures") == "[\"" + f.bark + "\",\"" + f.bark + "\"]");
    JAGE_CHECK(f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(f.hero)})}, {"primary", j::Value(f.hero)}})).ok);
    const auto on_hero = [&](const char* field, std::initializer_list<std::pair<const char*, j::Value>> more) {
        j::Object o{{"id", j::Value(f.hero)}, {"type", j::Value("RefLists")}, {"field", j::Value(field)}};
        for (const auto& [k, v] : more) o.emplace_back(k, v);
        return f.s.run("property.assign", j::Value(std::move(o)));
    };
    // an empty first_is list starts with its field: icon stays, the asset is its second entry; in front of entry 0 is refused
    JAGE_CHECK(on_hero("layers", {{"assets", one("textures/bark.png")}}).ok);
    std::printf("    layers %s, icon %s\n", f.list(f.hero, "layers").c_str(), f.refs(f.hero).find("icon")->as_string().c_str());
    JAGE_CHECK(f.list(f.hero, "layers") == "[\"" + f.leaf + "\",\"" + f.bark + "\"]" && f.refs(f.hero).find("icon")->as_string() == f.leaf);
    JAGE_CHECK(!on_hero("layers", {{"assets", one("textures/bark.png")}, {"index", j::Value(std::int64_t{0})}}).ok && f.refs(f.hero).find("icon")->as_string() == f.leaf);
    // an entry of a fixed array, a field inside a struct entry; the whole fixed array and a path part that is no whole number are refused
    JAGE_CHECK(on_hero("pair.1", {{"assets", one(f.bark)}}).ok && f.list(f.hero, "pair") == "[\"\",\"" + f.bark + "\"]");
    JAGE_CHECK(!on_hero("pair", {{"assets", one(f.bark)}}).ok && !on_hero("textures.0x", {{"assets", one(f.bark)}}).ok);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(f.hero)}, {"type", j::Value("RefLists")}, {"field", j::Value("slots")}, {"value", j::Value(j::Array{j::Value(j::Object{})})}})).ok);
    JAGE_CHECK(on_hero("slots.0.tex", {{"assets", one("textures/leaf.png")}}).ok && on_hero("slots.0.who", {{"entities", one("Level/Door")}}).ok);
    const j::Value* slot = f.refs(f.hero).find("slots");
    JAGE_CHECK(slot != nullptr && slot->type() == j::Type::Array && slot->as_array().size() == 1 && slot->as_array()[0].find("tex")->as_string() == f.leaf && slot->as_array()[0].find("who")->as_string() == f.door);
    // a model's part by <path>#<name>; the file alone gives its first mesh; a part it does not have is refused
    JAGE_CHECK(p::create_directories(p::join(f.root, "assets/models")) && p::write_text(p::join(f.root, "assets/models/kit.gltf"), kKit) && f.s.run("asset.scan").ok);
    const auto kit = f.s.assets()->find_path("models/kit.gltf");
    std::string lid, cube;
    if (kit != nullptr) for (const jage::assets::SubAsset& sub : kit->subassets) { if (sub.name == "mesh:Lid") lid = sub.id.str(); if (sub.name == "mesh:Cube") cube = sub.id.str(); }
    JAGE_CHECK(!lid.empty() && !cube.empty());
    JAGE_CHECK(on_hero("shape", {{"assets", one("models/kit.gltf#Lid")}}).ok && f.refs(f.hero).find("shape")->as_string() == lid);
    JAGE_CHECK(on_hero("shape", {{"assets", one("models/kit.gltf")}}).ok && f.refs(f.hero).find("shape")->as_string() == cube);
    JAGE_CHECK(!on_hero("shape", {{"assets", one("models/kit.gltf#Hinge")}}).ok && f.refs(f.hero).find("shape")->as_string() == cube);
    // a prefab instance root with an inherited component and a plain entity: an override and an edit, one undo step
    const ed::CommandResult box = f.s.run("entity.create", obj({{"name", j::Value("Box")}}));
    JAGE_CHECK(box.ok && f.s.run("component.add", obj({{"id", *box.value.find("created")}, {"type", j::Value("RefLists")}})).ok);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Box")}, {"ids", j::Value(j::Array{*box.value.find("created")})}})).ok);
    const ed::CommandResult copy = f.s.run("prefab.instantiate", obj({{"name", j::Value("Box2")}, {"path", j::Value("prefabs/Box")}}));
    JAGE_CHECK(copy.ok);
    const jage::scene::LocalId box2 = f.s.primary();
    const jage::scene::Entity* instance = f.s.active()->doc->find(box2);
    JAGE_CHECK(instance != nullptr && instance->prefab != nullptr);
    if (instance == nullptr) return;
    std::printf("    the instance holds RefLists itself: %d\n", instance->components.contains("RefLists") ? 1 : 0);
    JAGE_CHECK(f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(box2.str()), j::Value(f.second)})}, {"primary", j::Value(box2.str())}})).ok);
    before = f.steps();
    const ed::CommandResult both = assign({{"type", j::Value("RefLists")}, {"field", j::Value("icon")}, {"assets", one("textures/bark.png")}});
    std::printf("    a prefab instance and a plain entity: %s\n", both.ok ? "ok" : both.error.c_str());
    const auto icon_of = [&](jage::scene::LocalId id) { const auto shown = ed::prefab_effective_root_components(f.s, *f.s.active()->doc->find(id)); const auto it = shown.find("RefLists"); return it != shown.end() ? it->second.find("icon")->as_string() : std::string(); };
    JAGE_CHECK(both.ok && icon_of(box2) == f.bark && f.refs(f.second).find("icon")->as_string() == f.bark && f.steps() == before + 1);
    JAGE_CHECK(f.s.run("edit.undo").ok && icon_of(box2).empty() && f.refs(f.second).find("icon")->as_string().empty());
}

// A drop on a field the widgets build for something else than a component field (a graph's exposed property) takes the field's own
// commit; a panel that edits one entity has its drop edit that entity alone; a drop the command refuses leaves the field's name.
JAGE_TEST(commands, a_drop_goes_where_its_field_writes_and_a_refused_drop_keeps_the_shown_name) {
    RefFixture<SessionFixture> f("drop-routes");
    JAGE_CHECK(f.ready);
    if (!f.ready) return;
    JAGE_CHECK(f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(f.hero), j::Value(f.second)})}, {"primary", j::Value(f.hero)}})).ok);
    ed::bind_pickers(&f.s);
    jage::ui::Document doc;
    doc.set_size(600, 600);
    JAGE_CHECK(doc.load_markup("<UI><VisualElement name=\"from\" style=\"height: 30px\"/><VisualElement name=\"fields\"/></UI>"));
    jage::ui::Element *from = doc.find("from"), *fields = doc.find("fields");
    JAGE_CHECK(from != nullptr && fields != nullptr);
    if (from == nullptr || fields == nullptr) { ed::unbind_pickers(&f.s); return; }
    from->set_picking(true);
    from->on_drag_start = [](jage::ui::Element&, jage::ui::DragData& d) { d.type = "assets"; d.items = {"textures/leaf.png"}; d.label = "leaf.png"; return true; };
    sc::Field exposed{};
    exposed.name = "Tex";
    exposed.kind = sc::Kind::AssetRef;
    exposed.type = jage::core::fnv1a64("texture");
    const sc::Field* icon = nullptr;
    for (const sc::Field& x : sc::find_type("RefLists")->fields) if (x.name == "icon") icon = &x;
    std::vector<std::string> graph;
    const ed::AssetFieldName none = ed::asset_field_name(f.s.assets(), j::Value(""), jage::core::fnv1a64("texture"));
    {
        const ed::InspectorTargetScope scope(ed::InspectorTarget{f.hero, {}, true});
        (*ed::widget_for(sc::Kind::AssetRef))(*fields, ed::FieldRef{"ParticleGraph", "vfx-override-tex", &exposed, j::Value(""), false, false, "Tex", 0}, [&](const ed::FieldRef&, const j::Value& v, bool) { graph.push_back(v.as_string()); });
    }
    {
        const ed::InspectorTargetScope scope(ed::InspectorTarget{f.hero, {}, false});
        (*ed::widget_for(sc::Kind::AssetRef))(*fields, ed::FieldRef{"RefLists", "icon", icon, j::Value(""), false, false, "Icon", 0}, [](const ed::FieldRef&, const j::Value&, bool) {});
    }
    {
        const ed::InspectorTargetScope scope(ed::InspectorTarget{f.door, {}, false});
        (*ed::widget_for(sc::Kind::AssetRef))(*fields, ed::FieldRef{"RefLists", "icon", icon, j::Value(""), false, false, "Door icon", 0}, [](const ed::FieldRef&, const j::Value&, bool) {});
    }
    (void)doc.update(0.016f);
    const auto drop_on = [&](std::size_t row) {
        jage::ui::Element* r = row < fields->child_count() ? fields->child(row) : nullptr;
        if (r == nullptr || r->child_count() < 2) { std::printf("    no row %zu\n", row); return; }
        const jage::ui::Rect b = r->child(1)->box().world;
        const jage::ui::Rect a = from->box().world;
        jage::ui::PointerEvent e;
        e.button = jage::ui::PointerButton::Left;
        e.x = a.x + 10; e.y = a.y + a.height * 0.5f;
        doc.pointer_down(e);
        e.x = b.x + b.width * 0.5f; e.y = b.y + b.height * 0.5f;
        doc.pointer_move(e);
        (void)doc.update(0.016f);
        doc.pointer_up(e);
        (void)doc.update(0.016f);
    };
    drop_on(0);
    std::printf("    the graph property's commit got %zu values\n", graph.size());
    JAGE_CHECK(graph.size() == 1 && !graph.empty() && graph.front() == f.leaf);
    const std::size_t before = f.steps();
    drop_on(1);
    JAGE_CHECK(f.refs(f.hero).find("icon")->as_string() == f.leaf && f.refs(f.second).find("icon")->as_string().empty() && f.steps() == before + 1);
    drop_on(2);
    jage::ui::Element* refused = fields->child_count() > 2 ? fields->child(2) : nullptr;
    const std::string shown = refused != nullptr && refused->child(1)->child_count() > 1 ? std::string(refused->child(1)->child(1)->text()) : std::string();
    std::printf("    a refused drop shows '%s'\n", shown.c_str());
    JAGE_CHECK(shown == none.text && f.steps() == before + 1);
    ed::unbind_pickers(&f.s);
}

// Drops on the Inspector: a list takes a texture at its end and between entries, a wrong type is refused with its reason, a Hierarchy selection fills an entity list; every selected entity, one undo step each.
JAGE_TEST(shell, drops_on_reference_fields_and_lists_insert_refuse_with_a_reason_and_edit_every_selected_entity) {
    RefFixture<ShellFixture> f("drop-refs");
    JAGE_CHECK(f.ready);
    if (!f.ready) return;
    JAGE_CHECK(f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(f.hero), j::Value(f.second)})}, {"primary", j::Value(f.hero)}})).ok);
    JAGE_CHECK(f.s.run("inspector.fold", obj({{"type", j::Value("Transform")}, {"folded", j::Value(true)}})).ok);
    JAGE_CHECK(f.s.run("asset.show", obj({{"id", j::Value(f.leaf)}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    const auto send = [&](jage::platform::EventType type, float x, float y) {
        jage::platform::Event e{};
        e.type = type;
        e.button = jage::platform::MouseButton::Left;
        e.x = x; e.y = y;
        f.app->handle_event(e);
    };
    const auto asset_row = [&](const char* path) {
        jage::ui::Element* row = nullptr;
        f.doc().root().visit([&](jage::ui::Element& el) { if (row == nullptr && el.attribute("data-asset") == path && el.box().world.width > 0) row = &el; });
        return row;
    };
    // a press on `from` and four moves to the point at `share` of the height of `to`: whether something takes the payload there
    float bx = 0, by = 0;
    const auto hover = [&](jage::ui::Element* from, jage::ui::Element* to, float share) {
        if (from == nullptr || to == nullptr) { std::printf("    missing an element to drag from or onto\n"); return false; }
        const jage::ui::Rect a = from->box().world, b = to->box().world;
        const float ax = a.x + a.width * 0.3f, ay = a.y + a.height * 0.5f;  // past a row's fold arrow
        bx = b.x + b.width * 0.5f;
        by = b.y + b.height * share;
        send(jage::platform::EventType::MouseMove, ax, ay);
        send(jage::platform::EventType::MouseDown, ax, ay);
        for (int i = 1; i <= 4; ++i) { send(jage::platform::EventType::MouseMove, ax + (bx - ax) * static_cast<float>(i) / 4, ay + (by - ay) * static_cast<float>(i) / 4); (void)f.app->frame(0.016f); }
        return f.doc().drag().accepted();
    };
    const auto release = [&]() { send(jage::platform::EventType::MouseUp, bx, by); (void)f.app->frame(0.016f); (void)f.app->frame(0.016f); };
    const auto drag = [&](jage::ui::Element* from, jage::ui::Element* to, float share) { const bool taken = hover(from, to, share); release(); return taken; };
    const auto find = [&](const std::string& name) { return f.doc().root().find(name); };
    const auto value_of = [&](const std::string& row) { jage::ui::Element* r = find(row); return r != nullptr && r->child_count() > 1 ? r->child(1) : nullptr; };
    const auto marker_refused = [&]() { const jage::ui::Element* m = find("drag-marker"); return m != nullptr && m->has_class("jage-drag-marker--refused"); };
    const auto ghost_verb = [&]() {
        std::string verb;
        if (jage::ui::Element* g = find("drag-ghost")) g->visit([&](jage::ui::Element& el) { if (el.has_class("jage-drag-ghost__verb")) verb = std::string(el.text()); });
        return verb;
    };

    // the material over the texture field: refused, the field marked so, the reason under the ghost; the release changes nothing
    std::size_t before = f.steps();
    JAGE_CHECK(!hover(asset_row("textures/slate.material.json"), value_of("field-RefLists-icon"), 0.5f));
    std::printf("    material over the texture field: refused mark %d, '%s'\n", marker_refused() ? 1 : 0, ghost_verb().c_str());
    JAGE_CHECK(marker_refused() && ghost_verb() == "slate.material.json is no Texture");
    release();
    JAGE_CHECK(f.refs(f.hero).find("icon")->as_string().empty() && f.steps() == before && f.s.selection().size() == 2);
    // an asset over an entity field is refused too
    JAGE_CHECK(!hover(asset_row("textures/leaf.png"), value_of("field-RefLists-target"), 0.5f) && marker_refused() && ghost_verb() == "an asset is no entity: this field takes an entity of the Hierarchy");
    release();
    JAGE_CHECK(f.steps() == before);

    // a texture on the list's head: added at the end of both entities' lists, one step
    JAGE_CHECK(drag(asset_row("textures/leaf.png"), find("field-RefLists-textures"), 0.5f));
    JAGE_CHECK(f.list(f.hero, "textures") == "[\"" + f.leaf + "\"]" && f.list(f.second, "textures") == f.list(f.hero, "textures") && f.steps() == before + 1);
    // the upper quarter of Element 0 inserts in front of it
    before = f.steps();
    jage::ui::Element* entry = find("field-RefLists-textures.0");
    JAGE_CHECK(drag(asset_row("textures/bark.png"), entry != nullptr ? entry->parent() : nullptr, 0.1f));
    std::printf("    after the insert: hero %s, second %s\n", f.list(f.hero, "textures").c_str(), f.list(f.second, "textures").c_str());
    JAGE_CHECK(f.list(f.hero, "textures") == "[\"" + f.bark + "\",\"" + f.leaf + "\"]" && f.list(f.second, "textures") == f.list(f.hero, "textures") && f.steps() == before + 1);
    // the middle of an entry replaces it; one undo takes it back from both
    JAGE_CHECK(drag(asset_row("textures/bark.png"), value_of("field-RefLists-textures.1"), 0.5f));
    JAGE_CHECK(f.list(f.hero, "textures") == "[\"" + f.bark + "\",\"" + f.bark + "\"]" && f.list(f.second, "textures") == f.list(f.hero, "textures"));
    JAGE_CHECK(f.s.run("edit.undo").ok && f.list(f.hero, "textures") == "[\"" + f.bark + "\",\"" + f.leaf + "\"]" && f.list(f.second, "textures") == f.list(f.hero, "textures"));
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));

    // the selected rows of the Hierarchy onto the entity list: both in order on both entities
    before = f.steps();
    JAGE_CHECK(drag(find("row-" + f.hero), find("field-RefLists-targets"), 0.5f));
    JAGE_CHECK(f.list(f.hero, "targets") == "[\"" + f.hero + "\",\"" + f.second + "\"]" && f.list(f.second, "targets") == f.list(f.hero, "targets") && f.steps() == before + 1);
    // a row outside the selection onto the entity field: both entities refer to it
    JAGE_CHECK(drag(find("row-" + f.level), value_of("field-RefLists-target"), 0.5f));
    JAGE_CHECK(f.refs(f.hero).find("target")->as_string() == f.level && f.refs(f.second).find("target")->as_string() == f.level && f.s.selection().size() == 2);

    // the first entry of a first_is list is its field's: a drop on it is refused with the reason
    JAGE_CHECK(f.s.run("property.assign", obj({{"type", j::Value("RefLists")}, {"field", j::Value("layers")}, {"assets", j::Value(j::Array{j::Value(f.leaf), j::Value(f.bark)})}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    jage::ui::Element* layer = find("field-RefLists-layers.0");
    JAGE_CHECK(!hover(asset_row("textures/bark.png"), layer != nullptr ? layer->parent() : nullptr, 0.5f) && marker_refused() && ghost_verb() == "Element 0 is Icon: drop behind it");
    release();
    // a row of another open scene: refused with the reason, the active scene and the selection kept
    JAGE_CHECK(f.s.run("scene.new", obj({{"name", j::Value("annex")}, {"camera_and_light", j::Value(false)}})).ok);
    const ed::CommandResult gate = f.s.run("entity.create", obj({{"name", j::Value("Gate")}}));
    JAGE_CHECK(gate.ok && f.s.run("scene.activate", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(f.hero), j::Value(f.second)})}, {"primary", j::Value(f.hero)}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    const std::string gate_row = gate.ok ? "row-annex:" + gate.value.find("created")->as_string() : std::string();
    // a scene that is not active starts folded: its head's arrow opens it
    if (jage::ui::Element* head = find("scene-annex"); head != nullptr && head->child_count() > 0) {
        const jage::ui::Rect a = head->child(0)->box().world;
        send(jage::platform::EventType::MouseDown, a.x + a.width * 0.5f, a.y + a.height * 0.5f);
        send(jage::platform::EventType::MouseUp, a.x + a.width * 0.5f, a.y + a.height * 0.5f);
        JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    }
    JAGE_CHECK(!hover(find(gate_row), value_of("field-RefLists-target"), 0.5f));
    std::printf("    a row of another scene: refused mark %d, '%s', active %s, %zu selected\n", marker_refused() ? 1 : 0, ghost_verb().c_str(), f.s.active()->name.c_str(), f.s.selection().size());
    JAGE_CHECK(marker_refused() && ghost_verb() == "an entity of the scene annex: a reference stays inside its scene" && f.s.active()->name == "main" && f.s.selection().size() == 2);
    release();
    JAGE_CHECK(f.refs(f.hero).find("target")->as_string() == f.level);
}

// End-to-end material Inspector: live preview, texture drag-drop, tiling/offset, keywords, shader change, inline MeshRenderer card and multi-material editing.
JAGE_TEST(shell, material_inspector_live_preview_shader_switch_tiling_keywords_drop_mesh_slot_and_multi_edit) {
    ShellFixture f("mat-inspector-shell");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const char* stills_dir = std::getenv("JAGE_EDITOR_MATERIALS_STILLS");
    if (stills_dir != nullptr && *stills_dir != 0) {
        f.app->set_dpi(2.0f);
        f.app->set_size(1440, 900);
        JAGE_CHECK(f.app->frame(0.016f));
    }
    auto still = [&](const char* name) {
        if (stills_dir == nullptr || *stills_dir == 0) return;
        JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
        std::vector<std::uint8_t> pixels;
        std::string error;
        if (!f.app->screenshot(pixels, error)) { std::printf("    still %s: %s\n", name, error.c_str()); return; }
        jage::assets::Image img;
        img.width = f.app->host().main_window().width;
        img.height = f.app->host().main_window().height;
        img.pixels = std::move(pixels);
        const std::string out = p::join(stills_dir, std::string(name) + ".png");
        JAGE_CHECK(p::write_file(out, jage::assets::encode_png(img)));
        std::printf("    wrote %s (%ux%u)\n", out.c_str(), img.width, img.height);
    };

    // Create crisp 128x128 procedural textures (copper brick albedo + normal map, emerald tile mosaic), two materials and a shader graph
    constexpr std::uint32_t kTex = 128;
    jage::assets::Image brick_img; brick_img.width = kTex; brick_img.height = kTex; brick_img.pixels.resize(kTex * kTex * 4u);
    jage::assets::Image brick_nrm; brick_nrm.width = kTex; brick_nrm.height = kTex; brick_nrm.pixels.resize(kTex * kTex * 4u);
    jage::assets::Image moss_img; moss_img.width = kTex; moss_img.height = kTex; moss_img.pixels.resize(kTex * kTex * 4u);
    for (std::uint32_t y = 0; y < kTex; ++y) for (std::uint32_t x = 0; x < kTex; ++x) {
        const std::size_t o = (y * kTex + x) * 4u;
        const std::uint32_t row = y / 32u;
        const std::uint32_t ry = y % 32u;
        const std::uint32_t sx = (x + (row & 1u) * 32u) % kTex;
        const std::uint32_t col = sx / 64u;
        const std::uint32_t rx = sx % 64u;
        const bool mortar = (ry < 4u) || (rx < 4u);
        const std::uint32_t h = ((row * 37u + col * 17u) ^ (x * 7u + y * 13u)) & 31u;
        const int tone = static_cast<int>((row * 29u + col * 53u) % 24u) - 12;
        if (mortar) {
            const std::uint8_t m = static_cast<std::uint8_t>(118 + (h >> 2));
            brick_img.pixels[o] = m; brick_img.pixels[o + 1] = static_cast<std::uint8_t>(m - 6); brick_img.pixels[o + 2] = static_cast<std::uint8_t>(m - 12);
        } else {
            const bool bevel = (ry == 4u || ry == 31u || rx == 4u || rx == 63u);
            const int d = tone + (bevel ? -18 : 0) + static_cast<int>(h >> 2) - 4;
            brick_img.pixels[o] = static_cast<std::uint8_t>(std::clamp(192 + d, 90, 235));
            brick_img.pixels[o + 1] = static_cast<std::uint8_t>(std::clamp(82 + d / 2, 45, 130));
            brick_img.pixels[o + 2] = static_cast<std::uint8_t>(std::clamp(54 + d / 3, 30, 95));
        }
        brick_img.pixels[o + 3] = 255;
        float nx = 0.0f, ny = 0.0f;
        if (ry == 4u) ny = -0.65f; else if (ry == 31u) ny = 0.65f;
        if (rx == 4u) nx = -0.65f; else if (rx == 63u) nx = 0.65f;
        const float nz = std::sqrt(std::max(0.1f, 1.0f - nx * nx - ny * ny));
        brick_nrm.pixels[o] = static_cast<std::uint8_t>(std::clamp(static_cast<int>((nx * 0.5f + 0.5f) * 255.0f), 0, 255));
        brick_nrm.pixels[o + 1] = static_cast<std::uint8_t>(std::clamp(static_cast<int>((ny * 0.5f + 0.5f) * 255.0f), 0, 255));
        brick_nrm.pixels[o + 2] = static_cast<std::uint8_t>(std::clamp(static_cast<int>((nz * 0.5f + 0.5f) * 255.0f), 0, 255));
        brick_nrm.pixels[o + 3] = 255;
        const bool seam = (x % 32u < 2u) || (y % 32u < 2u);
        const bool chk = (((x / 32u) + (y / 32u)) & 1u) == 0u;
        moss_img.pixels[o] = seam ? 34 : (chk ? 48 : 204);
        moss_img.pixels[o + 1] = seam ? 52 : (chk ? 176 : 152);
        moss_img.pixels[o + 2] = seam ? 42 : (chk ? 92 : 44);
        moss_img.pixels[o + 3] = 255;
    }
    JAGE_CHECK(p::create_directories(p::join(f.root, "assets/textures")) && p::create_directories(p::join(f.root, "assets/materials")));
    JAGE_CHECK(p::write_file(p::join(f.root, "assets/textures/brick.png"), jage::assets::encode_png(brick_img)));
    JAGE_CHECK(p::write_file(p::join(f.root, "assets/textures/brick_normal.png"), jage::assets::encode_png(brick_nrm)));
    JAGE_CHECK(p::write_file(p::join(f.root, "assets/textures/moss.png"), jage::assets::encode_png(moss_img)));
    JAGE_CHECK(p::write_text(p::join(f.root, "assets/materials/brick.material.json"), R"({"format":"jage-material","version":2,"name":"brick","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"_BaseColor":[1.0,0.96,0.92,1.0],"_Metallic":0.12,"_Smoothness":0.68,"_BaseMap_ST":[2.0,2.0,0.0,0.0]},"textures":{"_BaseMap":"textures/brick.png","_BumpMap":"textures/brick_normal.png"}})"));
    JAGE_CHECK(p::write_text(p::join(f.root, "assets/materials/slate.material.json"), R"({"format":"jage-material","version":2,"name":"slate","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"_BaseColor":[0.35,0.45,0.6,1.0],"_Metallic":0.65,"_Smoothness":0.35},"textures":{"_BaseMap":"textures/moss.png"}})"));
    JAGE_CHECK(f.s.run("shadergraph.new", obj({{"path", j::Value("shaders/Accent.shadergraph.json")}})).ok);
    f.s.assets()->scan();
    const auto brick_rec = f.s.assets()->find_path("textures/brick.png");
    const auto moss_rec = f.s.assets()->find_path("textures/moss.png");
    const auto mat_rec = f.s.assets()->find_path("materials/brick.material.json");
    JAGE_CHECK(brick_rec != nullptr && moss_rec != nullptr && mat_rec != nullptr);
    if (brick_rec == nullptr || moss_rec == nullptr || mat_rec == nullptr) return;

    const std::uint32_t win = f.app->host().main_window().window;
    auto click_at = [&](float x, float y, bool ctrl = false) {
        p::Event dn; dn.type = p::EventType::MouseDown; dn.window = win; dn.button = p::MouseButton::Left; dn.x = x; dn.y = y; dn.mods.super = ctrl;
        p::Event up; up.type = p::EventType::MouseUp; up.window = win; up.button = p::MouseButton::Left; up.x = x; up.y = y; up.mods.super = ctrl;
        f.app->host().handle_event(dn);
        f.app->host().handle_event(up);
    };
    auto click_el = [&](jage::ui::Element& el, bool ctrl = false) {
        const jage::ui::Rect r = el.box().world;
        click_at(r.x + r.width * 0.5f, r.y + r.height * 0.5f, ctrl);
    };

    // 1. Inspect brick.material.json: live preview sphere, shader selector, textures with thumbnail, tiling/offset, keywords
    JAGE_CHECK(f.s.run("material.inspect", obj({{"path", j::Value("materials/brick.material.json")}})).ok && f.app->frame(0.016f) && f.app->frame(0.016f));
    jage::ui::Element* prev_img = f.doc().root().find("material-preview-image");
    jage::ui::Element* shader_dd = f.doc().root().find("material-shader");
    jage::ui::Element* tiling_row = f.doc().root().find("field-material-tiling");
    jage::ui::Element* offset_row = f.doc().root().find("field-material-offset");
    jage::ui::Element* kw_box = f.doc().root().find("material-keywords");
    JAGE_CHECK(prev_img != nullptr && prev_img->attribute("src").starts_with("material:materials/brick.material.json|sphere|"));
    JAGE_CHECK(shader_dd != nullptr && tiling_row != nullptr && offset_row != nullptr && kw_box != nullptr);
    jage::ui::Element* nrm_chip = f.doc().root().find("material-kw-chip-_NORMALMAP");
    JAGE_CHECK(nrm_chip != nullptr && nrm_chip->text() == "Normal Map");
    JAGE_CHECK(f.doc().root().find("material-kw-chip-_EMISSION") == nullptr && f.doc().root().find("material-kw-chip-_OCCLUSIONMAP") == nullptr);
    JAGE_CHECK(f.doc().root().find("field-material-kw-_ALPHAPREMULTIPLY_ON") == nullptr);
    still("01-material-inspector-preview");

    // 2. Drag moss.png from Project onto _BaseMap texture slot in Inspector (mid-drag highlight + 1 undo step on drop)
    f.s.asset_selection = "textures/moss.png";
    ++f.s.asset_reveals;
    f.s.touch();
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    jage::ui::Element* moss_row = nullptr;
    f.doc().root().visit([&](jage::ui::Element& el) { if (el.attribute("data-asset") == "textures/moss.png" && el.box().world.width > 0) moss_row = &el; });
    jage::ui::Element* base_slot = nullptr;
    if (jage::ui::Element* row = f.doc().root().find("field-material-textures._BaseMap"))
        row->visit([&](jage::ui::Element& el) { if (base_slot == nullptr && el.has_class("jage-asset-field")) base_slot = &el; });
    JAGE_CHECK(moss_row != nullptr && base_slot != nullptr);
    if (moss_row != nullptr && base_slot != nullptr) {
        const jage::ui::Rect sr = moss_row->box().world, dr = base_slot->box().world;
        const std::size_t before_drop = f.s.undo_mark();
        p::Event dn; dn.type = p::EventType::MouseDown; dn.window = win; dn.button = p::MouseButton::Left; dn.x = sr.x + 20.0f; dn.y = sr.y + sr.height * 0.5f;
        p::Event up; up.type = p::EventType::MouseUp; up.window = win; up.button = p::MouseButton::Left; up.x = dr.x + dr.width * 0.5f; up.y = dr.y + dr.height * 0.5f;
        p::Event at = dn; at.type = p::EventType::MouseMove;
        f.app->host().handle_event(at);
        f.app->host().handle_event(dn);
        for (int i = 1; i <= 4; ++i) {
            p::Event mv = at;
            mv.x = dn.x + (up.x - dn.x) * static_cast<float>(i) / 4;
            mv.y = dn.y + (up.y - dn.y) * static_cast<float>(i) / 4;
            f.app->host().handle_event(mv);
            JAGE_CHECK(f.app->frame(0.016f));
        }
        JAGE_CHECK(f.doc().drag().accepted());
        still("02-texture-drop-on-material-slot");
        f.app->host().handle_event(up);
        JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
        JAGE_CHECK(f.s.undo_mark() == before_drop + 1);
        const ed::CommandResult g = f.s.run("material.get", obj({{"path", j::Value("materials/brick.material.json")}}));
        JAGE_CHECK(g.ok && g.value.find("textures")->find("_BaseMap")->as_string() == moss_rec->id.str());
    }

    // 3. Change live preview shape to Cube, orbit via pointer drag, edit Tiling and toggle _ALPHATEST_ON keyword
    if (jage::ui::Element* cube_btn = f.doc().root().find("material-preview-cube")) {
        click_el(*cube_btn);
        JAGE_CHECK(f.app->frame(0.016f));
        JAGE_CHECK(f.s.material_preview_shape == "cube");
    }
    if (jage::ui::Element* pimg = f.doc().root().find("material-preview-image")) {
        const float yaw_before = f.s.material_preview_yaw;
        const jage::ui::Rect pr = pimg->box().world;
        p::Event dn; dn.type = p::EventType::MouseDown; dn.window = win; dn.button = p::MouseButton::Left; dn.x = pr.x + pr.width * 0.5f; dn.y = pr.y + pr.height * 0.5f;
        p::Event mv; mv.type = p::EventType::MouseMove; mv.window = win; mv.x = dn.x + 28.0f; mv.y = dn.y - 12.0f;
        p::Event up; up.type = p::EventType::MouseUp; up.window = win; up.button = p::MouseButton::Left; up.x = mv.x; up.y = mv.y;
        f.app->host().handle_event(dn); f.app->host().handle_event(mv); f.app->host().handle_event(up);
        JAGE_CHECK(f.app->frame(0.016f) && std::fabs(f.s.material_preview_yaw - yaw_before) > 0.2f);
    }
    JAGE_CHECK(f.s.run("material.set", obj({{"path", j::Value("materials/brick.material.json")}, {"field", j::Value("tiling")}, {"value", j::Value(j::Array{j::Value(2.0), j::Value(2.0)})}})).ok);
    JAGE_CHECK(f.s.run("material.set", obj({{"path", j::Value("materials/brick.material.json")}, {"field", j::Value("keywords._ALPHATEST_ON")}, {"value", j::Value(true)}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    still("03-material-preview-cube-tiling-keywords");

    // 4. Entity with MeshRenderer shows collapsible Material card in Inspector; expanding edits inline with live preview
    const ed::CommandResult ent = f.s.run("entity.create", obj({{"name", j::Value("Crate")}}));
    JAGE_CHECK(ent.ok);
    const std::string crate_id = ent.value.find("created")->as_string();
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(crate_id)}, {"type", j::Value("Transform")}})).ok);
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(crate_id)}, {"type", j::Value("MeshRenderer")}, {"value", obj({{"material", j::Value(mat_rec->id.str())}})}})).ok);
    JAGE_CHECK(f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(crate_id)})}, {"primary", j::Value(crate_id)}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    jage::ui::Element* fold = f.doc().root().find("mesh-material-fold-0");
    JAGE_CHECK(fold != nullptr && f.doc().root().find("slot-0-material-preview-image") == nullptr);
    if (fold != nullptr) {
        if (fold->on_click) fold->on_click(*fold);
        JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
        JAGE_CHECK(f.doc().root().find("slot-0-material-preview-image") != nullptr);
        JAGE_CHECK(f.doc().root().find("slot-0-material-shader") != nullptr);
        JAGE_CHECK(f.s.expanded_mesh_materials.size() == 1 && f.s.folded_components.empty());
        // Fold MeshRenderer so the expanded inline Material card is completely visible in still 04
        JAGE_CHECK(f.s.run("inspector.fold", obj({{"type", j::Value("MeshRenderer")}, {"folded", j::Value(true)}})).ok);
        JAGE_CHECK(f.s.run("inspector.fold", obj({{"type", j::Value("Transform")}, {"folded", j::Value(true)}})).ok);
        JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    }
    still("04-mesh-renderer-inline-material-and-shader");

    // 5. Multi-select brick.material.json + slate.material.json via Cmd+Click in Project: shows "2 Materials" with mixed indicators and edits both in 1 undo step
    f.s.material_preview_shape = "sphere";
    f.s.asset_selection = "materials/brick.material.json";
    ++f.s.asset_reveals;
    f.s.touch();
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    auto find_asset_row = [&](std::string_view fname) -> jage::ui::Element* {
        jage::ui::Element* found = nullptr;
        f.doc().root().visit([&](jage::ui::Element& el) { const std::string a = el.attribute("data-asset"); if (el.box().world.width > 0 && (a == fname || a.ends_with("/" + std::string(fname)))) found = &el; });
        return found;
    };
    jage::ui::Element* brick_mrow = find_asset_row("brick.material.json");
    jage::ui::Element* slate_mrow = find_asset_row("slate.material.json");
    JAGE_CHECK(brick_mrow != nullptr && slate_mrow != nullptr);
    if (brick_mrow != nullptr && slate_mrow != nullptr) {
        click_el(*brick_mrow, false);
        JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
        slate_mrow = find_asset_row("slate.material.json");
        JAGE_CHECK(slate_mrow != nullptr);
        if (slate_mrow != nullptr) {
            click_el(*slate_mrow, true);
            JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
            jage::ui::Element* title = f.doc().root().find("inspector-material-name");
            JAGE_CHECK(title != nullptr && title->text() == "2 Materials" && f.s.inspected_materials.size() == 2);
            jage::ui::Element* metal_row = f.doc().root().find("field-material-_Metallic");
            JAGE_CHECK(metal_row != nullptr && metal_row->has_class("jage-field--mixed"));
            still("05-multi-material-inspector-edit");
        }
    }
}

// Editing one axis of Tiling in multi-material mode preserves the untouched axis of every selected material.
JAGE_TEST(shell, multi_material_tiling_edits_only_the_changed_axis) {
    ShellFixture f("mat-must1");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(p::create_directories(p::join(f.root, "assets/materials")));
    JAGE_CHECK(p::write_text(p::join(f.root, "assets/materials/a.material.json"), R"({"format":"jage-material","version":2,"name":"a","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"_BaseMap_ST":[2,3,0,0]},"textures":{}})"));
    JAGE_CHECK(p::write_text(p::join(f.root, "assets/materials/b.material.json"), R"({"format":"jage-material","version":2,"name":"b","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"_BaseMap_ST":[4,3,0,0]},"textures":{}})"));
    f.s.assets()->scan();
    j::Array both{j::Value("materials/a.material.json"), j::Value("materials/b.material.json")};
    JAGE_CHECK(f.s.run("material.inspect", obj({{"paths", j::Value(both)}})).ok && f.app->frame(0.016f) && f.app->frame(0.016f));
    jage::ui::Element* trow = f.doc().root().find("field-material-tiling");
    JAGE_CHECK(trow != nullptr);
    if (trow == nullptr) return;
    std::vector<jage::ui::Element*> tfs;
    trow->visit([&](jage::ui::Element& el) { if (el.type() == "TextField") tfs.push_back(&el); });
    JAGE_CHECK(tfs.size() == 2 && tfs[0]->text() == "-" && tfs[1]->text() == "3");
    if (tfs.size() == 2) {
        tfs[1]->set_text("5");
        tfs[1]->on_change(*tfs[1]);
        JAGE_CHECK(f.app->frame(0.016f));
        const ed::CommandResult ga = f.s.run("material.get", obj({{"path", j::Value("materials/a.material.json")}}));
        const ed::CommandResult gb = f.s.run("material.get", obj({{"path", j::Value("materials/b.material.json")}}));
        const j::Array& sta = ga.value.find("properties")->find("_BaseMap_ST")->as_array();
        const j::Array& stb = gb.value.find("properties")->find("_BaseMap_ST")->as_array();
        JAGE_CHECK(sta[0].as_double() == 2.0 && sta[1].as_double() == 5.0);
        JAGE_CHECK(stb[0].as_double() == 4.0 && stb[1].as_double() == 5.0);
    }
    // Also verify Offset per-axis preserves differing X values across selected materials
    JAGE_CHECK(f.s.run("material.set", obj({{"path", j::Value("materials/a.material.json")}, {"field", j::Value("offset")}, {"value", j::Value(j::Array{j::Value(0.1), j::Value(0.2)})}})).ok);
    JAGE_CHECK(f.s.run("material.set", obj({{"path", j::Value("materials/b.material.json")}, {"field", j::Value("offset")}, {"value", j::Value(j::Array{j::Value(0.6), j::Value(0.2)})}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    jage::ui::Element* orow = f.doc().root().find("field-material-offset");
    JAGE_CHECK(orow != nullptr);
    if (orow != nullptr) {
        std::vector<jage::ui::Element*> otfs;
        orow->visit([&](jage::ui::Element& el) { if (el.type() == "TextField") otfs.push_back(&el); });
        JAGE_CHECK(otfs.size() == 2 && otfs[0]->text() == "-");
        if (otfs.size() == 2) {
            otfs[1]->set_text("0.75");
            otfs[1]->on_change(*otfs[1]);
            JAGE_CHECK(f.app->frame(0.016f));
            const ed::CommandResult ga = f.s.run("material.get", obj({{"path", j::Value("materials/a.material.json")}}));
            const ed::CommandResult gb = f.s.run("material.get", obj({{"path", j::Value("materials/b.material.json")}}));
            const j::Array& sta = ga.value.find("properties")->find("_BaseMap_ST")->as_array();
            const j::Array& stb = gb.value.find("properties")->find("_BaseMap_ST")->as_array();
            JAGE_CHECK(std::fabs(sta[2].as_double() - 0.1) < 1e-6 && std::fabs(sta[3].as_double() - 0.75) < 1e-6);
            JAGE_CHECK(std::fabs(stb[2].as_double() - 0.6) < 1e-6 && std::fabs(stb[3].as_double() - 0.75) < 1e-6);
        }
    }
}

// Unrelated session touches do not re-render an unchanged material preview.
JAGE_TEST(shell, unrelated_session_touches_do_not_rerender_material_preview) {
    ShellFixture f("mat-must3");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(p::create_directories(p::join(f.root, "assets/materials")));
    JAGE_CHECK(p::write_text(p::join(f.root, "assets/materials/a.material.json"), R"({"format":"jage-material","version":2,"name":"a","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"_Metallic":0.4},"textures":{}})"));
    f.s.assets()->scan();
    JAGE_CHECK(f.s.run("material.inspect", obj({{"path", j::Value("materials/a.material.json")}})).ok);
    std::vector<std::uint8_t> pixels;
    std::string err;
    for (int i = 0; i < 3; ++i) JAGE_CHECK(f.app->frame(0.016f));
    // the preview renders when the window draws its image
    if (!jage::test::require_native_backend("the material preview's render count")) return;
    JAGE_CHECK(f.app->screenshot(pixels, err));
    const std::uint64_t before = ed::material_preview_render_count();
    JAGE_CHECK(before >= 1);
    for (int i = 0; i < 5; ++i) {
        f.s.touch("tool");
        JAGE_CHECK(f.app->frame(0.016f) && f.app->screenshot(pixels, err));
    }
    JAGE_CHECK(ed::material_preview_render_count() == before);
}

// Dragging the material preview across multiple frames keeps orbiting past the first move.
JAGE_TEST(shell, material_preview_orbit_drag_survives_frames_between_moves) {
    ShellFixture f("mat-must4");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(p::create_directories(p::join(f.root, "assets/materials")));
    JAGE_CHECK(p::write_text(p::join(f.root, "assets/materials/a.material.json"), R"({"format":"jage-material","version":2,"name":"a","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"_Metallic":0.4},"textures":{}})"));
    f.s.assets()->scan();
    JAGE_CHECK(f.s.run("material.inspect", obj({{"path", j::Value("materials/a.material.json")}})).ok && f.app->frame(0.016f) && f.app->frame(0.016f));
    jage::ui::Element* pimg = f.doc().root().find("material-preview-image");
    JAGE_CHECK(pimg != nullptr);
    if (pimg == nullptr) return;
    const std::uint32_t win = f.app->host().main_window().window;
    const jage::ui::Rect pr = pimg->box().world;
    const float yaw0 = f.s.material_preview_yaw;
    p::Event dn; dn.type = p::EventType::MouseDown; dn.window = win; dn.button = p::MouseButton::Left; dn.x = pr.x + pr.width * 0.5f; dn.y = pr.y + pr.height * 0.5f;
    f.app->host().handle_event(dn);
    JAGE_CHECK(f.app->frame(0.016f));
    p::Event mv1; mv1.type = p::EventType::MouseMove; mv1.window = win; mv1.x = dn.x + 20.0f; mv1.y = dn.y;
    f.app->host().handle_event(mv1);
    JAGE_CHECK(f.app->frame(0.016f));
    const float yaw1 = f.s.material_preview_yaw;
    p::Event mv2; mv2.type = p::EventType::MouseMove; mv2.window = win; mv2.x = dn.x + 50.0f; mv2.y = dn.y;
    f.app->host().handle_event(mv2);
    JAGE_CHECK(f.app->frame(0.016f));
    const float yaw2 = f.s.material_preview_yaw;
    p::Event up; up.type = p::EventType::MouseUp; up.window = win; up.button = p::MouseButton::Left; up.x = mv2.x; up.y = mv2.y;
    f.app->host().handle_event(up);
    JAGE_CHECK(yaw1 > yaw0 + 0.1f);
    JAGE_CHECK(yaw2 > yaw1 + 0.2f);
}


// Material preview renders off the frame thread when jobs are started and frees GPU textures when selection leaves.
JAGE_TEST(shell, material_preview_renders_off_main_thread_and_frees_gpu_images) {
    ShellFixture f("mat-async-gpu");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(p::create_directories(p::join(f.root, "assets/materials")));
    JAGE_CHECK(p::write_text(p::join(f.root, "assets/materials/a.material.json"), R"({"format":"jage-material","version":2,"name":"a","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"_Metallic":0.5},"textures":{}})"));
    f.s.assets()->scan();

    // Off-main-thread rendering through jage::jobs
    {
        jage::jobs::ScopedStart pool(2);
        ed::EditorImageProvider provider(f.s);
        const std::uint64_t off_before = ed::material_preview_off_main_renders();
        jage::ui::TextureRef ref;
        (void)provider.resolve("material:materials/a.material.json|sphere|450|250|128x128", ref, nullptr);
        provider.wait_material_previews();
        JAGE_CHECK(ed::material_preview_off_main_renders() > off_before);
        JAGE_CHECK(provider.resolve("material:materials/a.material.json|sphere|450|250|128x128", ref, nullptr) && ref.key != 0);
    }

    // GPU image uploaded on inspect is released when selection leaves the material
    if (!jage::test::require_native_backend("the material preview's GPU image")) return;
    JAGE_CHECK(f.s.run("material.inspect", obj({{"path", j::Value("materials/a.material.json")}})).ok);
    std::vector<std::uint8_t> pixels;
    std::string err;
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f) && f.app->screenshot(pixels, err));
    const std::uint64_t key = ed::material_preview_key("material:materials/a.material.json|sphere|450|250|256x256");
    JAGE_CHECK(key != 0 && f.app->host().renderer() != nullptr);
    if (f.app->host().renderer() != nullptr) {
        JAGE_CHECK(f.app->host().renderer()->textures().has_image(key));
        JAGE_CHECK(f.s.run("material.inspect", obj({{"path", j::Value("")}})).ok);
        JAGE_CHECK(f.app->frame(0.016f));
        JAGE_CHECK(!f.app->host().renderer()->textures().has_image(key));
    }
}

// Editing a shown material file on disk reloads Inspector fields and re-renders the preview.
JAGE_TEST(shell, material_inspector_reloads_external_disk_edit_in_fields_and_preview) {
    ShellFixture f("mat-disk-reload");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::string mfile = p::join(f.root, "assets/materials/a.material.json");
    JAGE_CHECK(p::create_directories(p::join(f.root, "assets/materials")));
    JAGE_CHECK(p::write_text(mfile, R"({"format":"jage-material","version":2,"name":"a","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"_BaseColor":[0.9,0.1,0.1,1.0],"_Metallic":0.15},"textures":{}})"));
    f.s.assets()->scan();
    JAGE_CHECK(f.s.run("material.inspect", obj({{"path", j::Value("materials/a.material.json")}})).ok);
    std::vector<std::uint8_t> pixels;
    std::string err;
    const bool drawn = jage::test::require_native_backend("the material preview's render after a disk edit");
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f) && (!drawn || f.app->screenshot(pixels, err)));
    const std::uint64_t renders_before = ed::material_preview_render_count();

    // External edit on disk changes _BaseColor and _Metallic
    JAGE_CHECK(p::write_text(mfile, R"({"format":"jage-material","version":2,"name":"a","shader":"Lit","schema":"UrpSurfaceMaterial","properties":{"_BaseColor":[0.1,0.2,0.95,1.0],"_Metallic":0.85},"textures":{}})"));
    f.s.poll_assets();
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f) && (!drawn || f.app->screenshot(pixels, err)));
    JAGE_CHECK(!drawn || ed::material_preview_render_count() > renders_before);
    jage::ui::Element* mrow = f.doc().root().find("field-material-_Metallic");
    JAGE_CHECK(mrow != nullptr);
    double slider_val = -1.0;
    if (mrow != nullptr) mrow->visit([&](jage::ui::Element& el) { if (el.type() == "Slider") slider_val = el.value(); });
    JAGE_CHECK(std::fabs(slider_val - 0.85) < 1e-4);
}

// A 200-point Spline with a 200-entry SplineSweep scrolls inside the Inspector without growing the dock row or Scene view past the window.
JAGE_TEST(shell, a_200_point_spline_in_the_inspector_scrolls_without_growing_the_scene_view) {
    ShellFixture f("spline-inspector-scroll");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("LongRoad")}})).ok);
    const std::string id = f.s.primary().str();
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")}})).ok);
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("Spline")}})).ok);
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("SplineSweep")}})).ok);
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("UiDocument")}})).ok);
    j::Array pts;
    pts.reserve(200);
    for (int i = 0; i < 200; ++i) pts.emplace_back(j::Array{j::Value(static_cast<double>(i) * 2.0), j::Value(0.0), j::Value(static_cast<double>(i % 5))});
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("Spline")}, {"field", j::Value("points")}, {"value", j::Value(std::move(pts))}})).ok);
    j::Array profile;
    profile.reserve(200);
    for (int i = 0; i < 200; ++i) profile.emplace_back(j::Array{j::Value(-2.0 + static_cast<double>(i) * 0.02), j::Value(0.0)});
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("SplineSweep")}, {"field", j::Value("profile")}, {"value", j::Value(std::move(profile))}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));

    const float window_h = 900.0f;
    const jage::ui::Rect canvas = f.rect("viewport-canvas");
    const jage::ui::Rect hierarchy = f.rect("hierarchy-list");
    const jage::ui::Element* scroll = f.doc().root().find("inspector-scroll");
    const jage::ui::Element* last = f.doc().root().find("component-UiDocument");
    const jage::ui::Element* inspector_panel = nullptr;
    if (last != nullptr)
        for (const jage::ui::Element* cur = last; cur != nullptr; cur = cur->parent())
            if (cur->has_class("jage-panel")) { inspector_panel = cur; break; }
    const jage::ui::Rect insp = inspector_panel != nullptr ? inspector_panel->box().world : jage::ui::Rect{-1, -1, -1, -1};
    std::printf("    200-pt spline layout (900 pt window): inspector=%.1f, hierarchy=%.1f, scene_canvas=%.1f, scroll=%d\n",
                static_cast<double>(insp.height), static_cast<double>(hierarchy.height), static_cast<double>(canvas.height), scroll != nullptr ? 1 : 0);

    JAGE_CHECK(canvas.height > 100.0f && canvas.y >= 0.0f && canvas.y + canvas.height <= window_h + 1.0f);
    JAGE_CHECK(hierarchy.height > 50.0f && hierarchy.y >= 0.0f && hierarchy.y + hierarchy.height <= window_h + 1.0f);
    JAGE_CHECK(inspector_panel != nullptr && insp.height > 100.0f && insp.y >= 0.0f && insp.y + insp.height <= window_h + 1.0f);
    JAGE_CHECK(scroll != nullptr && scroll->type() == "ScrollView");
    JAGE_CHECK(last != nullptr);
    if (scroll == nullptr || last == nullptr) return;

    const jage::ui::Rect sv = scroll->box().world;
    JAGE_CHECK(sv.height > 100.0f && sv.y >= 0.0f && sv.y + sv.height <= window_h + 1.0f);
    JAGE_CHECK(last->box().world.y >= sv.y + sv.height - 1.0f);

    // Scroll to the bottom of the Inspector and verify the last component becomes visible without growing Scene view.
    for (int step = 0; step < 60; ++step) {
        jage::ui::PointerEvent wheel{};
        wheel.x = sv.x + sv.width * 0.5f;
        wheel.y = sv.y + sv.height * 0.5f;
        wheel.wheel_y = -600.0f;
        f.doc().pointer_wheel(wheel);
        JAGE_CHECK(f.app->frame(0.016f));
        const jage::ui::Element* after = f.doc().root().find("component-UiDocument");
        if (after != nullptr && after->box().world.y + after->box().world.height <= sv.y + sv.height + 1.0f) break;
    }
    const jage::ui::Element* scroll_after = f.doc().root().find("inspector-scroll");
    const jage::ui::Element* last_after = f.doc().root().find("component-UiDocument");
    const jage::ui::Rect canvas_after = f.rect("viewport-canvas");
    JAGE_CHECK(scroll_after != nullptr && scroll_after->box().scroll_y > 1000.0f);
    JAGE_CHECK(last_after != nullptr && last_after->box().world.y >= sv.y - 1.0f && last_after->box().world.y + last_after->box().world.height <= sv.y + sv.height + 1.0f);
    JAGE_CHECK(canvas_after.height > 100.0f && canvas_after.y + canvas_after.height <= window_h + 1.0f);
}

// Moving the pointer over dock splitters, text fields and Inspector scrub labels drives the window's cursor shape and holds it across drags.
JAGE_TEST(shell, pointer_over_splitters_text_fields_and_scrub_labels_sets_cursor_shape) {
    ShellFixture f("editor-cursor-shapes");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    // Give the selected entity a Light component so the Inspector has scalar numeric scrub labels (intensity, range) and text fields
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(f.s.primary().str())}, {"type", j::Value("Light")}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));

    jage::ui::Element* h_split = nullptr;
    jage::ui::Element* v_split = nullptr;
    jage::ui::Element* text_field = nullptr;
    jage::ui::Element* scrub_label = nullptr;
    f.doc().root().visit([&](jage::ui::Element& e) {
        if (h_split == nullptr && e.has_class("jage-splitter--h") && e.box().world.width > 0 && e.box().world.height > 0) h_split = &e;
        if (v_split == nullptr && e.has_class("jage-splitter--v") && e.box().world.width > 0 && e.box().world.height > 0) v_split = &e;
        if (text_field == nullptr && e.type() == "TextField" && e.enabled() && e.box().world.width > 4 && e.box().world.height > 4) text_field = &e;
        if (scrub_label == nullptr && e.has_class("jage-field__label--scrub") && e.box().world.width > 4 && e.box().world.height > 4) scrub_label = &e;
    });
    JAGE_CHECK(h_split != nullptr && v_split != nullptr && text_field != nullptr && scrub_label != nullptr);
    if (h_split == nullptr || v_split == nullptr || text_field == nullptr || scrub_label == nullptr) return;

    const p::WindowId win = f.app->main_window().window;
    const auto send_mouse = [&](p::EventType type, float x, float y) {
        p::Event e;
        e.type = type;
        e.window = win;
        e.x = x;
        e.y = y;
        e.button = p::MouseButton::Left;
        f.app->handle_event(e);
        JAGE_CHECK(f.app->frame(0.016f));
    };
    const auto hover_el = [&](const jage::ui::Element& el) {
        const jage::ui::Rect r = el.box().world;
        send_mouse(p::EventType::MouseMove, r.x + r.width * 0.5f, r.y + r.height * 0.5f);
    };

    // Horizontal splitter -> ResizeHorizontal, held while dragging across the window, restored on MouseUp
    hover_el(*h_split);
    JAGE_CHECK(f.doc().cursor_shape() == p::CursorShape::ResizeHorizontal && p::cursor_shape(win) == p::CursorShape::ResizeHorizontal);
    {
        const jage::ui::Rect hr = h_split->box().world;
        const jage::ui::Rect tr = text_field->box().world;
        send_mouse(p::EventType::MouseDown, hr.x + hr.width * 0.5f, hr.y + hr.height * 0.5f);
        send_mouse(p::EventType::MouseMove, tr.x + tr.width * 0.5f, tr.y + tr.height * 0.5f);
        JAGE_CHECK(f.doc().cursor_shape() == p::CursorShape::ResizeHorizontal && p::cursor_shape(win) == p::CursorShape::ResizeHorizontal);
        send_mouse(p::EventType::MouseUp, tr.x + tr.width * 0.5f, tr.y + tr.height * 0.5f);
    }

    // Re-query elements after splitter MouseUp layout rebuild
    h_split = v_split = text_field = scrub_label = nullptr;
    f.doc().root().visit([&](jage::ui::Element& e) {
        if (h_split == nullptr && e.has_class("jage-splitter--h") && e.box().world.width > 0 && e.box().world.height > 0) h_split = &e;
        if (v_split == nullptr && e.has_class("jage-splitter--v") && e.box().world.width > 0 && e.box().world.height > 0) v_split = &e;
        if (text_field == nullptr && e.type() == "TextField" && e.enabled() && e.box().world.width > 4 && e.box().world.height > 4) text_field = &e;
        if (scrub_label == nullptr && e.has_class("jage-field__label--scrub") && e.box().world.width > 4 && e.box().world.height > 4) scrub_label = &e;
    });
    JAGE_CHECK(h_split != nullptr && v_split != nullptr && text_field != nullptr && scrub_label != nullptr);
    if (h_split == nullptr || v_split == nullptr || text_field == nullptr || scrub_label == nullptr) return;

    // Vertical splitter -> ResizeVertical
    hover_el(*v_split);
    JAGE_CHECK(f.doc().cursor_shape() == p::CursorShape::ResizeVertical && p::cursor_shape(win) == p::CursorShape::ResizeVertical);

    // TextField -> Text
    hover_el(*text_field);
    JAGE_CHECK(f.doc().cursor_shape() == p::CursorShape::Text && p::cursor_shape(win) == p::CursorShape::Text);

    // Inspector numeric scrub label -> ResizeHorizontal
    hover_el(*scrub_label);
    JAGE_CHECK(f.doc().cursor_shape() == p::CursorShape::ResizeHorizontal && p::cursor_shape(win) == p::CursorShape::ResizeHorizontal);

    // Optional 2x Retina stills showing splitter, text field and scrub label hover highlights
    if (const char* stills = std::getenv("JAGE_EDITOR_CURSOR_STILLS"); stills != nullptr && *stills != 0) {
        (void)p::create_directories(stills);
        f.app->set_dpi(2.0f);
        f.app->set_size(1280, 720);
        JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
        const auto save = [&](const char* name) {
            std::vector<std::uint8_t> pixels;
            std::string err;
            if (!f.app->screenshot(pixels, err)) return;
            jage::assets::Image img;
            img.width = f.app->main_window().width;
            img.height = f.app->main_window().height;
            img.pixels = std::move(pixels);
            const std::string out = p::join(stills, std::string(name) + ".png");
            if (p::write_file(out, jage::assets::encode_png(img))) std::printf("    wrote %s (%ux%u)\n", out.c_str(), img.width, img.height);
        };
        hover_el(*h_split); save("hover_splitter_h");
        hover_el(*v_split); save("hover_splitter_v");
        hover_el(*text_field); save("hover_textfield");
        hover_el(*scrub_label); save("hover_scrub_label");
        f.app->set_dpi(1.0f);
        f.app->set_size(1280, 800);
        JAGE_CHECK(f.app->frame(0.016f));
    }

    // Clickable links: Console source frame and status bar jump-to-Console -> Hand
    const std::string script_file = p::join(f.root, "source/CursorLink.cs");
    JAGE_CHECK(p::create_directories(p::join(f.root, "source")) && p::write_text(script_file, "class CursorLink {}\n"));
    f.s.log(jage::core::Severity::Error, "play", "boom\n   at Game.CursorLink.Run() in " + script_file + ":line 1");
    const std::uint64_t seq = f.s.console().back().sequence;
    JAGE_CHECK(f.s.run("window.show", obj({{"panel", j::Value("console")}})).ok);
    JAGE_CHECK(f.s.run("console.select", obj({{"sequence", j::Value(static_cast<std::int64_t>(seq))}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    const jage::ui::Element* status_link = f.doc().root().find("status-text");
    const jage::ui::Element* source_link = f.doc().root().find("console-frame-0");
    JAGE_CHECK(status_link != nullptr && status_link->box().world.width > 4);
    JAGE_CHECK(source_link != nullptr && source_link->has_class("jage-console__frame--source") && source_link->box().world.width > 4);
    if (status_link != nullptr) {
        hover_el(*status_link);
        JAGE_CHECK(f.doc().cursor_shape() == p::CursorShape::Hand && p::cursor_shape(win) == p::CursorShape::Hand);
    }
    if (source_link != nullptr) {
        hover_el(*source_link);
        JAGE_CHECK(f.doc().cursor_shape() == p::CursorShape::Hand && p::cursor_shape(win) == p::CursorShape::Hand);
    }

    // Floating editor window: resizable OS window whose inner splitters and links resolve its own cursor
    JAGE_CHECK(f.app->undock_panel("console"));
    JAGE_CHECK(f.app->layout().dock("inspector", "console", ed::DockEdge::Right));
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f) && f.app->windows().size() == 2);
    if (f.app->windows().size() == 2) {
        jage::ui::Document& fdoc = *f.app->windows()[1]->doc;
        const jage::ui::Element* f_split = nullptr;
        const jage::ui::Element* f_link = fdoc.root().find("console-frame-0");
        fdoc.root().visit([&](jage::ui::Element& e) {
            if (f_split == nullptr && e.has_class("jage-splitter--h") && e.box().world.width > 0 && e.box().world.height > 0) f_split = &e;
        });
        JAGE_CHECK(f_split != nullptr && f_link != nullptr);
        if (f_split != nullptr) {
            const jage::ui::Rect sr = f_split->box().world;
            fdoc.pointer_move(jage::ui::PointerEvent{sr.x + sr.width * 0.5f, sr.y + sr.height * 0.5f});
            JAGE_CHECK(fdoc.cursor_shape() == p::CursorShape::ResizeHorizontal);
        }
        if (f_link != nullptr) {
            const jage::ui::Rect lr = f_link->box().world;
            fdoc.pointer_move(jage::ui::PointerEvent{lr.x + lr.width * 0.5f, lr.y + lr.height * 0.5f});
            JAGE_CHECK(fdoc.cursor_shape() == p::CursorShape::Hand);
        }
        fdoc.pointer_leave();
        JAGE_CHECK(fdoc.cursor_shape() == p::CursorShape::Arrow);
    }

    // Leaving the window resets the cursor shape to Arrow
    send_mouse(p::EventType::MouseLeave, 0, 0);
    JAGE_CHECK(f.doc().cursor_shape() == p::CursorShape::Arrow && p::cursor_shape(win) == p::CursorShape::Arrow);
}

// A splitter is grabbed over 8 points though 4 are drawn, and a pointer resting on it keeps its shape through a rebuild of the window.
JAGE_TEST(shell, a_splitter_is_wide_to_grab_and_keeps_its_pointer_through_a_rebuild) {
    ShellFixture f("editor-splitter-grab");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const p::WindowId win = f.app->main_window().window;
    const auto send = [&](p::EventType type, float x, float y) {
        p::Event e;
        e.type = type;
        e.window = win;
        e.x = x;
        e.y = y;
        e.button = p::MouseButton::Left;
        f.app->handle_event(e);
        JAGE_CHECK(f.app->frame(0.016f));
    };
    const auto splitter = [&](const char* cls) {
        jage::ui::Rect r;
        f.doc().root().visit([&](jage::ui::Element& e) { if (r.width <= 0 && e.has_class(cls) && e.box().world.width > 0 && e.box().world.height > 0) r = e.box().world; });
        return r;
    };
    const auto shape = [&] { return p::cursor_shape(win); };
    for (const bool columns : {true, false}) {
        const char* cls = columns ? "jage-splitter--h" : "jage-splitter--v";
        const p::CursorShape want = columns ? p::CursorShape::ResizeHorizontal : p::CursorShape::ResizeVertical;
        const jage::ui::Rect r = splitter(cls);
        JAGE_CHECK(r.width > 0 && (columns ? r.width : r.height) == 4);
        int points = 0;
        for (int i = -10; i < 14; ++i) {
            const float at = static_cast<float>(i) + 0.5f;
            send(p::EventType::MouseMove, columns ? r.x + at : r.x + r.width * 0.5f, columns ? r.y + r.height * 0.5f : r.y + at);
            if (shape() == want) ++points;
        }
        std::printf("    %s: %d points show the resize pointer\n", cls, points);
        JAGE_CHECK(points >= 8);
        // a drag from the outermost point moves the split
        const float gx = columns ? r.x - 1.5f : r.x + r.width * 0.5f, gy = columns ? r.y + r.height * 0.5f : r.y - 1.5f;
        const float tx = columns ? gx + 40 : gx, ty = columns ? gy : gy + 40;
        send(p::EventType::MouseMove, gx, gy);
        send(p::EventType::MouseDown, gx, gy);
        send(p::EventType::MouseMove, tx, ty);
        const jage::ui::Rect moved = splitter(cls);
        JAGE_CHECK(columns ? moved.x > r.x + 30 : moved.y > r.y + 30);
        const float hx = columns ? moved.x + 2 : tx, hy = columns ? ty : moved.y + 2;
        send(p::EventType::MouseMove, hx, hy);
        send(p::EventType::MouseUp, hx, hy);
        JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
        JAGE_CHECK(shape() == want);
        JAGE_CHECK(f.s.run("entity.create").ok && f.app->frame(0.016f) && f.app->frame(0.016f));
        JAGE_CHECK(shape() == want);
    }
}

// Platform events on an editor text field: double click selects a word, triple click selects the line, Cmd+A/C/X/V/Z stay inside the field and Escape restores.
JAGE_TEST(shell, editor_text_field_double_and_triple_click_and_cmd_editing_via_platform_events) {
    ShellFixture f("field-select");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::string hero_id = f.s.primary().str();
    JAGE_CHECK(f.s.run("entity.rename", obj({{"id", j::Value(hero_id)}, {"name", j::Value("Alpha Beta Gamma")}})).ok && f.app->frame(0.016f));

    auto send_click = [&](float x, float y) {
        jage::platform::Event e{};
        e.button = jage::platform::MouseButton::Left;
        e.x = x; e.y = y;
        e.type = jage::platform::EventType::MouseDown;
        f.app->handle_event(e);
        e.type = jage::platform::EventType::MouseUp;
        f.app->handle_event(e);
    };
    auto send_key = [&](jage::platform::Key k, bool super = false, bool shift = false) {
        jage::platform::Event e{};
        e.type = jage::platform::EventType::KeyDown;
        e.key = k;
        e.mods.super = super;
        e.mods.shift = shift;
        f.app->handle_event(e);
    };
    auto send_text = [&](std::string_view text) {
        for (const char c : text) {
            jage::platform::Event e{};
            e.type = jage::platform::EventType::Text;
            e.codepoint = static_cast<std::uint32_t>(static_cast<unsigned char>(c));
            f.app->handle_event(e);
        }
    };

    std::string clipboard;
    f.doc().on_clipboard_write = [&](std::string_view s) { clipboard = std::string(s); };
    f.doc().on_clipboard_read = [&](std::string& out) { out = clipboard; return true; };

    jage::ui::Element* name = f.doc().root().find("inspector-name");
    JAGE_CHECK(name != nullptr && name->attribute("is-delayed") == "true");
    if (name == nullptr) return;
    const jage::ui::Rect r = name->box().world;
    const float cw = name->style().font_size * 0.6f;
    // double click on "Beta" (columns 6..10)
    const float bx = r.x + name->style().padding[3] + name->style().border_width[3] + 8.0f * cw;
    const float by = r.y + r.height * 0.5f;
    send_click(bx, by);
    send_click(bx, by);
    JAGE_CHECK(f.doc().focused() == name && name->selection_anchor() != name->caret());
    send_key(jage::platform::Key::C, true);
    JAGE_CHECK(clipboard == "Beta");
    send_text("Delta");
    JAGE_CHECK(name->text() == "Alpha Delta Gamma" && f.s.active()->doc->find(f.s.primary())->name == "Alpha Beta Gamma");
    send_key(jage::platform::Key::Z, true);
    JAGE_CHECK(name->text() == "Alpha Beta Gamma");
    send_key(jage::platform::Key::Z, true, true);
    JAGE_CHECK(name->text() == "Alpha Delta Gamma");
    const std::size_t undos_before = f.s.active()->undo->undo_count();
    send_key(jage::platform::Key::Escape);
    JAGE_CHECK(f.app->frame(0.016f));
    JAGE_CHECK(f.s.active()->doc->find(f.s.primary())->name == "Alpha Beta Gamma" && f.s.active()->undo->undo_count() == undos_before);

    // triple click selects whole line; Cmd+X / Cmd+V / type / Enter commits once without firing shortcuts
    JAGE_CHECK(f.app->frame(0.6f));
    name = f.doc().root().find("inspector-name");
    JAGE_CHECK(name != nullptr);
    if (name == nullptr) return;
    send_click(bx, by);
    send_click(bx, by);
    send_click(bx, by);
    JAGE_CHECK(name->selection_anchor() == 0 && name->caret() == 16);
    send_key(jage::platform::Key::X, true);
    JAGE_CHECK(clipboard == "Alpha Beta Gamma" && name->text().empty());
    send_key(jage::platform::Key::V, true);
    JAGE_CHECK(name->text() == "Alpha Beta Gamma");
    send_key(jage::platform::Key::A, true);
    send_text("Hero Renamed");
    send_key(jage::platform::Key::Enter);
    JAGE_CHECK(f.app->frame(0.016f));
    JAGE_CHECK(f.s.active()->doc->find(f.s.primary())->name == "Hero Renamed" && f.s.tool == "select");
}

// Bug: Edit > Cut by mouse while a text field was typed into cut the selected entity out of the scene
JAGE_TEST(shell, cut_copy_and_paste_of_the_edit_menu_act_on_the_text_field_typed_into) {
    ShellFixture f("menu-text");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.s.run("entity.rename", obj({{"id", j::Value(f.s.primary().str())}, {"name", j::Value("Alpha Beta")}})).ok && f.app->frame(0.016f));
    std::string clipboard;
    f.doc().on_clipboard_write = [&](std::string_view s) { clipboard = std::string(s); };
    f.doc().on_clipboard_read = [&](std::string& out) { out = clipboard; return true; };
    const std::size_t entities = f.s.active()->doc->entity_count();
    const auto pointer = [&](p::EventType type, const char* name) {
        const jage::ui::Rect r = f.rect(name);
        p::Event e;
        e.type = type;
        e.button = p::MouseButton::Left;
        e.x = r.x + r.width / 2;
        e.y = r.y + r.height / 2;
        f.app->handle_event(e);
    };
    // pressed on `first`, moved over to Edit, its row taken
    const auto choose = [&](const char* first, const char* row) {
        pointer(p::EventType::MouseDown, first);
        pointer(p::EventType::MouseUp, first);
        JAGE_CHECK(f.app->frame(0.016f));
        pointer(p::EventType::MouseMove, "menu-Edit");
        JAGE_CHECK(f.app->frame(0.016f));
        const std::string at = std::string("menu-item-") + row;
        JAGE_CHECK(f.doc().root().find(at) != nullptr);
        pointer(p::EventType::MouseMove, at.c_str());
        pointer(p::EventType::MouseDown, at.c_str());
        pointer(p::EventType::MouseUp, at.c_str());
        JAGE_CHECK(f.app->frame(0.016f) && !f.doc().menu().is_open());
    };
    const auto text = [&] { const jage::ui::Element* e = f.doc().root().find("inspector-name"); return e != nullptr ? e->text() : std::string(); };
    jage::ui::Element* name = f.doc().root().find("inspector-name");
    JAGE_CHECK(name != nullptr);
    if (name == nullptr) return;
    f.doc().focus(name);
    name->set_selection(6, 0);
    choose("menu-Edit", "entity.cut");
    std::printf("    '%s', clipboard '%s', %zu entities\n", text().c_str(), clipboard.c_str(), f.s.active()->doc->entity_count());
    JAGE_CHECK(f.s.active()->doc->entity_count() == entities && clipboard == "Alpha " && text() == "Beta" && f.doc().focused() != nullptr);
    choose("menu-File", "entity.paste");
    JAGE_CHECK(text() == "Alpha Beta" && f.s.active()->doc->entity_count() == entities);
    // with no field typed into the same row is the scene's
    f.doc().focus(nullptr);
    JAGE_CHECK(f.app->frame(0.016f));
    choose("menu-Edit", "entity.cut");
    JAGE_CHECK(f.s.active()->doc->entity_count() == entities - 1);
}

// Editor value fields delay commits, accept arithmetic and relative expressions (2*3, +0.5), and scrub via labels.
JAGE_TEST(shell, editor_value_fields_delay_commit_accept_expressions_and_scrub_axis_labels) {
    ShellFixture f("field-expr");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    auto send_key = [&](jage::platform::Key k, bool super = false) {
        jage::platform::Event e{};
        e.type = jage::platform::EventType::KeyDown;
        e.key = k;
        e.mods.super = super;
        f.app->handle_event(e);
    };
    auto send_text = [&](std::string_view text) {
        for (const char c : text) {
            jage::platform::Event e{};
            e.type = jage::platform::EventType::Text;
            e.codepoint = static_cast<std::uint32_t>(static_cast<unsigned char>(c));
            f.app->handle_event(e);
        }
    };
    auto click_el = [&](const jage::ui::Element& el) {
        const jage::ui::Rect r = el.box().world;
        jage::platform::Event e{};
        e.button = jage::platform::MouseButton::Left;
        e.x = r.x + r.width * 0.5f;
        e.y = r.y + r.height * 0.5f;
        e.type = jage::platform::EventType::MouseDown;
        f.app->handle_event(e);
        e.type = jage::platform::EventType::MouseUp;
        f.app->handle_event(e);
    };
    auto pos_x = [&]() -> double {
        const jage::scene::Entity* ent = f.s.active()->doc->find(f.s.primary());
        return ent->components.at("Transform").find("position")->as_array()[0].as_double();
    };

    // 1. Inspector Transform Position X: 2*3 -> 6, then +0.5 -> 6.5, then axis label scrub in one undo step
    jage::ui::Element* row = f.doc().root().find("field-Transform-position");
    JAGE_CHECK(row != nullptr);
    if (row == nullptr) return;
    auto find_axis_x = [&]() -> std::pair<jage::ui::Element*, jage::ui::Element*> {
        jage::ui::Element* r = f.doc().root().find("field-Transform-position");
        jage::ui::Element* lbl = nullptr;
        jage::ui::Element* val = nullptr;
        if (r != nullptr) r->visit([&](jage::ui::Element& el) {
            if (el.has_class("jage-axis--x")) {
                if (el.child_count() > 0) lbl = el.child(0);
                if (el.child_count() > 1) val = el.child(1);
            }
        });
        return {lbl, val};
    };

    auto [xlbl, xval] = find_axis_x();
    JAGE_CHECK(xlbl != nullptr && xval != nullptr && xval->attribute("is-delayed") == "true");
    if (xlbl == nullptr || xval == nullptr) return;
    click_el(*xval);
    send_key(jage::platform::Key::A, true);
    send_text("2*3");
    JAGE_CHECK(std::fabs(pos_x()) < 1e-6);  // delayed: not committed before Enter
    send_key(jage::platform::Key::Enter);
    JAGE_CHECK(f.app->frame(0.016f) && std::fabs(pos_x() - 6.0) < 1e-6);

    std::tie(xlbl, xval) = find_axis_x();
    JAGE_CHECK(xval != nullptr);
    if (xval == nullptr) return;
    click_el(*xval);
    send_key(jage::platform::Key::A, true);
    send_text("+0.5");
    send_key(jage::platform::Key::Enter);
    JAGE_CHECK(f.app->frame(0.016f) && std::fabs(pos_x() - 6.5) < 1e-6);

    // Dragging the red x axis label scrubs Transform.position.x in one merged undo step
    std::tie(xlbl, xval) = find_axis_x();
    JAGE_CHECK(xlbl != nullptr);
    if (xlbl == nullptr) return;
    const std::size_t undos_before = f.s.active()->undo->undo_count();
    const jage::ui::Rect lr = xlbl->box().world;
    jage::platform::Event ev{};
    ev.button = jage::platform::MouseButton::Left;
    ev.x = lr.x + lr.width * 0.5f; ev.y = lr.y + lr.height * 0.5f;
    ev.type = jage::platform::EventType::MouseDown; f.app->handle_event(ev);
    ev.x += 10.0f; ev.type = jage::platform::EventType::MouseMove; f.app->handle_event(ev);
    ev.x += 10.0f; ev.type = jage::platform::EventType::MouseMove; f.app->handle_event(ev);
    ev.type = jage::platform::EventType::MouseUp; f.app->handle_event(ev);
    JAGE_CHECK(f.app->frame(0.016f));
    JAGE_CHECK(pos_x() > 8.0 && f.s.active()->undo->undo_count() == undos_before + 1);

    // 2. Scene toolbar snap-move: delayed, expressions (0.5*2, +0.5), Escape restores
    jage::ui::Element* snap = f.doc().root().find("snap-move");
    JAGE_CHECK(snap != nullptr && snap->attribute("is-delayed") == "true");
    if (snap == nullptr) return;
    click_el(*snap);
    send_key(jage::platform::Key::A, true);
    send_text("0.5*2");
    JAGE_CHECK(std::fabs(f.s.snap.move - 0.25f) < 1e-4f);
    send_key(jage::platform::Key::Enter);
    JAGE_CHECK(f.app->frame(0.016f) && std::fabs(f.s.snap.move - 1.0f) < 1e-4f);

    snap = f.doc().root().find("snap-move");
    JAGE_CHECK(snap != nullptr);
    if (snap == nullptr) return;
    click_el(*snap);
    send_key(jage::platform::Key::A, true);
    send_text("+0.5");
    send_key(jage::platform::Key::Enter);
    JAGE_CHECK(f.app->frame(0.016f) && std::fabs(f.s.snap.move - 1.5f) < 1e-4f);

    snap = f.doc().root().find("snap-move");
    click_el(*snap);
    send_key(jage::platform::Key::A, true);
    send_text("99");
    send_key(jage::platform::Key::Escape);
    JAGE_CHECK(f.app->frame(0.016f) && std::fabs(f.s.snap.move - 1.5f) < 1e-4f);

    // 3. Scene toolbar viewport-fly-speed: delayed, expressions (2*4, +2), in a window wide enough to show it in the bar
    f.app->set_size(2400, 900);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    jage::ui::Element* speed = f.doc().root().find("viewport-fly-speed");
    JAGE_CHECK(speed != nullptr && speed->attribute("is-delayed") == "true");
    if (speed == nullptr) return;
    click_el(*speed);
    send_key(jage::platform::Key::A, true);
    send_text("2*4");
    send_key(jage::platform::Key::Enter);
    JAGE_CHECK(f.app->frame(0.016f) && std::fabs(f.s.fly_speed - 8.0f) < 1e-4f);

    speed = f.doc().root().find("viewport-fly-speed");
    click_el(*speed);
    send_key(jage::platform::Key::A, true);
    send_text("+2");
    send_key(jage::platform::Key::Enter);
    JAGE_CHECK(f.app->frame(0.016f) && std::fabs(f.s.fly_speed - 10.0f) < 1e-4f);
}

// Add Component drop-down stays inside the window (flips up near the bottom), scrolls, filters by typing, and navigates via keyboard platform events.
JAGE_TEST(shell, editor_add_component_dropdown_flips_scrolls_filters_and_navigates_via_platform_events) {
    ShellFixture f("field-dropdown");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const char* stills_dir = std::getenv("JAGE_EDITOR_FIELDS_STILLS");
    if (stills_dir != nullptr && *stills_dir != 0) {
        f.app->set_dpi(2.0f);
        f.app->set_size(1440, 900);
        JAGE_CHECK(f.app->frame(0.016f));
    }
    auto still = [&](const char* name) {
        if (stills_dir == nullptr || *stills_dir == 0) return;
        JAGE_CHECK(f.app->frame(0.016f));
        std::vector<std::uint8_t> pixels;
        std::string error;
        if (!f.app->screenshot(pixels, error)) { std::printf("    still %s: %s\n", name, error.c_str()); return; }
        jage::assets::Image img;
        img.width = f.app->main_window().width;
        img.height = f.app->main_window().height;
        img.pixels = std::move(pixels);
        const std::string out = p::join(stills_dir, std::string(name) + ".png");
        if (p::write_file(out, jage::assets::encode_png(img))) std::printf("    wrote %s (%ux%u)\n", out.c_str(), img.width, img.height);
    };

    const std::string hero_id = f.s.primary().str();
    JAGE_CHECK(f.s.run("entity.rename", obj({{"id", j::Value(hero_id)}, {"name", j::Value("Hero Alpha Unit")}})).ok);
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(hero_id)}, {"type", j::Value("Camera")}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));

    auto send_click = [&](float x, float y) {
        jage::platform::Event e{};
        e.button = jage::platform::MouseButton::Left;
        e.x = x; e.y = y;
        e.type = jage::platform::EventType::MouseDown;
        f.app->handle_event(e);
        e.type = jage::platform::EventType::MouseUp;
        f.app->handle_event(e);
    };
    auto send_key = [&](jage::platform::Key k, bool super = false) {
        jage::platform::Event e{};
        e.type = jage::platform::EventType::KeyDown;
        e.key = k;
        e.mods.super = super;
        f.app->handle_event(e);
    };
    auto send_typed = [&](std::string_view text) {
        for (const char c : text) {
            jage::platform::Event kd{};
            kd.type = jage::platform::EventType::KeyDown;
            if (c >= 'a' && c <= 'z') kd.key = static_cast<jage::platform::Key>(static_cast<int>(jage::platform::Key::A) + (c - 'a'));
            else if (c >= 'A' && c <= 'Z') { kd.key = static_cast<jage::platform::Key>(static_cast<int>(jage::platform::Key::A) + (c - 'A')); kd.mods.shift = true; }
            f.app->handle_event(kd);
            jage::platform::Event tx{};
            tx.type = jage::platform::EventType::Text;
            tx.codepoint = static_cast<std::uint32_t>(static_cast<unsigned char>(c));
            f.app->handle_event(tx);
        }
    };

    // Still 1: double-clicked word selection inside Inspector entity name
    if (jage::ui::Element* name = f.doc().root().find("inspector-name")) {
        const jage::ui::Rect nr = name->box().world;
        const float cw = name->style().font_size * 0.6f;
        const float wx = nr.x + name->style().padding[3] + name->style().border_width[3] + 7.0f * cw;
        const float wy = nr.y + nr.height * 0.5f;
        send_click(wx, wy);
        send_click(wx, wy);
        still("01-textfield-word-selection");
        send_key(jage::platform::Key::Escape);
        JAGE_CHECK(f.app->frame(0.016f));
    }

    // Still 2: delayed expression typed into Transform Position X before commit
    if (jage::ui::Element* pos = f.doc().root().find("field-Transform-position")) {
        jage::ui::Element* xval = nullptr;
        pos->visit([&](jage::ui::Element& el) { if (el.has_class("jage-axis--x") && el.child_count() > 1) xval = el.child(1); });
        if (xval != nullptr) {
            const jage::ui::Rect xr = xval->box().world;
            send_click(xr.x + xr.width * 0.5f, xr.y + xr.height * 0.5f);
            send_key(jage::platform::Key::A, true);
            send_typed("2*3+0.5");
            still("02-textfield-expression");
            send_key(jage::platform::Key::Enter);
            JAGE_CHECK(f.app->frame(0.016f));
        }
    }

    // Scroll Inspector to the bottom so Add Component sits near the bottom edge of the window
    if (jage::ui::Element* add = f.doc().root().find("inspector-add")) {
        for (jage::ui::Element* p = add->parent(); p != nullptr; p = p->parent()) {
            if (p->type() == "ScrollView") {
                p->box().scroll_y = 2000.0f;
                p->mark_layout_dirty();
                break;
            }
        }
    }
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));

    jage::ui::Element* add = f.doc().root().find("inspector-add");
    JAGE_CHECK(add != nullptr);
    if (add == nullptr) return;
    const jage::ui::Rect ar = add->box().world;
    send_click(ar.x + ar.width * 0.5f, ar.y + ar.height * 0.5f);
    JAGE_CHECK(f.app->frame(0.016f) && f.doc().has_open_dropdown());

    jage::ui::Element* popup = nullptr;
    for (const jage::ui::ElementPtr& c : f.doc().root().children())
        if (c->has_class("jage-dropdown__popup")) popup = c.get();
    JAGE_CHECK(popup != nullptr);
    if (popup == nullptr) return;
    const jage::ui::Rect pr = popup->box().world;
    std::printf("    Add Component popup: (%.1f, %.1f) %.1fx%.1f (button y=%.1f)\n",
                static_cast<double>(pr.x), static_cast<double>(pr.y), static_cast<double>(pr.width), static_cast<double>(pr.height), static_cast<double>(ar.y));
    JAGE_CHECK(pr.x >= 3.5f && pr.y >= 3.5f && pr.x + pr.width <= 1436.5f && pr.y + pr.height <= 896.5f);
    if (ar.y > 500.0f) JAGE_CHECK(pr.y + pr.height <= ar.y + 2.0f);  // flipped above the button near the bottom

    // Verify list starts strictly below filter bar and overlay scrollbar is hidden at rest (no permanent scrollbar)
    const std::vector<jage::ui::Element*> filters = f.doc().query(".jage-dropdown__filter");
    const std::vector<jage::ui::Element*> lists = f.doc().query(".jage-dropdown__list");
    JAGE_CHECK(filters.size() == 1 && lists.size() == 1);
    if (filters.size() == 1 && lists.size() == 1) {
        const jage::ui::Rect fr = filters[0]->box().world;
        const jage::ui::Rect lr = lists[0]->box().world;
        JAGE_CHECK(lr.y >= fr.y + fr.height - 0.5f);
        jage::ui::Element* vbar = nullptr;
        lists[0]->visit([&](jage::ui::Element& el) { if (el.has_class("jage-scroller--vertical")) vbar = &el; });
        JAGE_CHECK(vbar != nullptr && !vbar->has_class("jage-scroller--active") && vbar->style().opacity < 0.01f);
        still("03a-dropdown-add-component-rest");
        // Mouse wheel scrolls by whole rows (no half-cut top row) and fades in the overlay scrollbar
        f.doc().pointer_wheel({lr.x + lr.width * 0.5f, lr.y + lr.height * 0.5f, jage::ui::PointerButton::None, 0.0f, -80.0f});
        JAGE_CHECK(f.app->frame(0.25f) && lists[0]->box().scroll_y > 0.0f);
        const std::vector<jage::ui::Element*> items = f.doc().query(".jage-dropdown__item");
        const float row_h = !items.empty() ? items[0]->box().rect.height : 22.0f;
        const float rem = std::fmod(lists[0]->box().scroll_y, row_h);
        JAGE_CHECK(row_h > 1.0f && (rem < 0.5f || std::fabs(rem - row_h) < 0.5f));
        JAGE_CHECK(vbar != nullptr && vbar->has_class("jage-scroller--active") && vbar->style().opacity > 0.9f);
        still("03-dropdown-add-component-scroll");
        // Overlay scrollbar fades back out after idle
        JAGE_CHECK(f.app->frame(1.1f) && f.app->frame(0.3f));
        JAGE_CHECK(vbar != nullptr && !vbar->has_class("jage-scroller--active") && vbar->style().opacity < 0.05f);
    }

    // Filter by typing "Light": no editor shortcut runs, list narrows cleanly
    send_typed("Light");
    JAGE_CHECK(f.app->frame(0.016f));
    JAGE_CHECK(f.s.tool == "select" && f.doc().dropdown_filter() == "Light");
    std::vector<jage::ui::Element*> visible;
    for (jage::ui::Element* item : f.doc().query(".jage-dropdown__item"))
        if (item->style().display != jage::ui::Display::None) visible.push_back(item);
    JAGE_CHECK(!visible.empty() && visible.size() <= 8);
    still("04-dropdown-add-component-filtered");

    // Escape closes without adding Light
    send_key(jage::platform::Key::Down);
    send_key(jage::platform::Key::Escape);
    JAGE_CHECK(f.app->frame(0.016f) && !f.doc().has_open_dropdown());
    JAGE_CHECK(!f.s.active()->doc->find(f.s.primary())->components.contains("Light"));

    // Reopen and type "Light": its own row is lit, and Enter adds it
    add = f.doc().root().find("inspector-add");
    JAGE_CHECK(add != nullptr);
    if (add == nullptr) return;
    const jage::ui::Rect ar2 = add->box().world;
    send_click(ar2.x + ar2.width * 0.5f, ar2.y + ar2.height * 0.5f);
    JAGE_CHECK(f.app->frame(0.016f));
    send_typed("Light");
    JAGE_CHECK(f.app->frame(0.016f));
    std::string lit;
    for (const jage::ui::Element* item : f.doc().query(".jage-dropdown__item--active")) lit += item->text();
    JAGE_CHECK(lit == "Light");
    send_key(jage::platform::Key::Enter);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    JAGE_CHECK(f.s.active()->doc->find(f.s.primary())->components.contains("Light"));
    JAGE_CHECK(f.s.run("inspector.fold", obj({{"type", j::Value("Camera")}, {"folded", j::Value(true)}})).ok && f.app->frame(0.016f));

    // Still 5: right-edge Dropdown (Light type field inside the right-hand Inspector) stays cleanly inside the right edge
    if (jage::ui::Element* type_row = f.doc().root().find("field-Light-kind")) {
        jage::ui::Element* dd = nullptr;
        type_row->visit([&](jage::ui::Element& el) { if (el.type() == "Dropdown") dd = &el; });
        if (dd != nullptr) {
            dd->set_attribute("popup-width", "220");
            const jage::ui::Rect dr = dd->box().world;
            send_click(dr.x + dr.width * 0.5f, dr.y + dr.height * 0.5f);
            JAGE_CHECK(f.app->frame(0.016f));
            jage::ui::Element* pop2 = nullptr;
            for (const jage::ui::ElementPtr& c : f.doc().root().children())
                if (c->has_class("jage-dropdown__popup")) pop2 = c.get();
            JAGE_CHECK(pop2 != nullptr);
            if (pop2 != nullptr) {
                const jage::ui::Rect p2r = pop2->box().world;
                JAGE_CHECK(p2r.x >= 3.5f && p2r.x + p2r.width <= 1436.5f);
            }
            still("05-dropdown-right-edge-flip");
        }
    }
}

namespace {
// What a person does in a panel, sent as the platform sends it.
struct PanelHand {
    ShellFixture& f;
    [[nodiscard]] bool open() const { return f.doc().has_open_dropdown(); }
    [[nodiscard]] std::string_view typed() const { return f.doc().dropdown_filter(); }
    void click(const jage::ui::Rect& at) const {
        p::Event e;
        e.button = p::MouseButton::Left; e.x = at.x + at.width / 2; e.y = at.y + at.height / 2;
        for (const p::EventType type : {p::EventType::MouseMove, p::EventType::MouseDown, p::EventType::MouseUp}) { e.type = type; f.app->handle_event(e); }
    }
    void key(p::Key k, bool shift = false, bool super = false) const {
        p::Event e;
        e.type = p::EventType::KeyDown; e.key = k; e.mods.shift = shift; e.mods.super = super;
        f.app->handle_event(e);
    }
    void type(std::string_view text) const {
        for (const char c : text) {
            const bool upper = c >= 'A' && c <= 'Z';
            key(c == ' ' ? p::Key::Space : static_cast<p::Key>(static_cast<int>(p::Key::A) + (c - (upper ? 'A' : 'a'))), upper);
            p::Event e;
            e.type = p::EventType::Text; e.codepoint = static_cast<std::uint32_t>(c);
            f.app->handle_event(e);
        }
    }
    [[nodiscard]] bool open_add_component(std::string_view text) const {
        JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
        click(f.rect("inspector-add"));
        type(text);
        return f.app->frame(0.016f) && open() && typed() == text;
    }
    // From the lit row to the one with exactly this text, then Enter.
    [[nodiscard]] bool choose(std::string_view text) const {
        int at = 0, lit = 0, wanted = -1;
        for (const jage::ui::Element* row : f.doc().query(".jage-dropdown__item")) {
            if (row->style().display == jage::ui::Display::None) continue;
            if (row->has_class("jage-dropdown__item--active")) lit = at;
            if (row->text() == text) wanted = at;
            ++at;
        }
        if (wanted < 0) return false;
        for (; lit < wanted; ++lit) key(p::Key::Down);
        for (; lit > wanted; --lit) key(p::Key::Up);
        key(p::Key::Enter);
        return f.app->frame(0.016f) && f.app->frame(0.016f);
    }
    // A picture is saved into the project from outside, and its import ends.
    [[nodiscard]] bool import_ends(const std::string& name) const {
        jage::assets::Image img;
        img.width = 8; img.height = 8;
        img.pixels.assign(8 * 8 * 4, 255);
        if (!p::create_directories(p::join(f.root, "assets")) || !p::write_file(p::join(f.root, "assets/" + name), jage::assets::encode_png(img))) return false;
        for (const jage::test::HangDeadline wait(60); f.s.assets()->find_path(name) == nullptr && wait.open(); p::sleep_ns(1'000'000)) if (!f.app->frame(0.3f)) return false;
        return f.s.assets()->find_path(name) != nullptr && f.app->frame(0.016f) && f.app->frame(0.016f);
    }
    [[nodiscard]] bool has(jage::scene::LocalId id, const char* component) const {
        const jage::scene::Entity* e = f.s.active()->doc->find(id);
        return e != nullptr && e->components.contains(component);
    }
    [[nodiscard]] std::string shown() const {
        const jage::ui::Element* name = f.doc().root().find("inspector-name");
        return name != nullptr ? std::string(name->text()) : std::string();
    }
    [[nodiscard]] std::string name_of(jage::scene::LocalId id) const {
        const jage::scene::Entity* e = f.s.active()->doc->find(id);
        return e != nullptr ? e->name : std::string();
    }
    [[nodiscard]] bool select(jage::scene::LocalId id) const { return f.s.run("selection.set", ids(id)).ok; }
    [[nodiscard]] bool frames(int n) const { for (int i = 0; i < n; ++i) if (!f.app->frame(0.3f)) return false; return true; }
    static j::Value ids(jage::scene::LocalId id) { return obj({{"ids", j::Value(j::Array{j::Value(id.str())})}}); }
};
}  // namespace

// Bug: a command that selected another object while a name was typed gave the typed name to both
JAGE_TEST(shell, a_name_typed_into_the_inspector_belongs_to_the_object_it_is_typed_for) {
    ShellFixture f("name-typed");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const PanelHand hand{f};
    const jage::scene::LocalId hero = f.s.primary();
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Other")}})).ok);
    const jage::scene::LocalId other = f.s.primary();
    const auto type_name = [&](std::string_view text) {
        JAGE_CHECK(hand.select(hero) && f.app->frame(0.016f) && f.app->frame(0.016f));
        hand.click(f.rect("inspector-name"));
        hand.key(p::Key::A, false, true);
        hand.type(text);
        hand.key(p::Key::Left);
        return f.app->frame(0.016f);
    };
    const auto typing = [&](std::string_view text) {
        const jage::ui::Element* field = f.doc().focused();
        return field != nullptr && field->name() == "inspector-name" && field->text() == text && field->caret() == text.size() - 1;
    };
    JAGE_CHECK(type_name("Captain") && hand.import_ends("arrived.png") && typing("Captain"));
    hand.key(p::Key::Enter);
    JAGE_CHECK(f.app->frame(0.016f) && hand.name_of(hero) == "Captain");

    JAGE_CHECK(type_name("Pilot") && hand.select(other) && hand.frames(3) && typing("Pilot") && hand.name_of(hero) == "Captain");
    hand.key(p::Key::Enter);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f) && hand.name_of(hero) == "Pilot" && hand.name_of(other) == "Other" && hand.shown() == "Other");

    // new component types build the panel at once: the text goes to its own object and no further
    struct Row { float angle = 0; };
    JAGE_CHECK(type_name("Scout") && hand.select(other) && hand.frames(1) && typing("Scout"));
    jage::schema::register_declared<Row>("NameRowCompiled", 1, true, [](jage::schema::Builder<Row>& b) { b.field("angle", &Row::angle); });
    JAGE_CHECK(hand.frames(1) && hand.name_of(hero) == "Scout" && hand.name_of(other) == "Other" && hand.shown() == "Other");

    JAGE_CHECK(type_name("Ghost") && f.s.run("entity.delete", PanelHand::ids(hero)).ok && hand.select(other) && hand.frames(3) && typing("Ghost"));
    hand.key(p::Key::Enter);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f) && f.s.active()->doc->find(hero) == nullptr && hand.name_of(other) == "Other" && hand.shown() == "Other");
}

// Another window or another scene ends the typing too: the text goes nowhere but to its own object
JAGE_TEST(shell, a_typed_name_is_left_with_its_window_and_with_its_scene) {
    ShellFixture f("name-left");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const PanelHand hand{f};
    const std::string first = f.s.active()->name;
    const jage::scene::LocalId hero = f.s.primary();
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Other")}})).ok);
    const jage::scene::LocalId other = f.s.primary();
    const auto type = [](jage::ui::Document& doc, const char* text) { doc.focus(doc.root().find("inspector-name")); doc.text_input(text); };

    std::string error;
    JAGE_CHECK(f.s.save_all(error) && f.s.run("scene.new", obj({{"name", j::Value("second")}})).ok && f.s.run("entity.create", obj({{"name", j::Value("Guest")}})).ok);
    const jage::scene::LocalId guest = f.s.primary();
    f.s.set_active(first);
    JAGE_CHECK(hand.select(hero) && hand.frames(2) && hand.shown() == "Hero");
    type(f.doc(), "ic");
    JAGE_CHECK(hand.frames(1) && hand.shown() != "Hero");
    f.s.set_active("second");
    JAGE_CHECK(hand.select(guest) && hand.frames(2) && hand.shown() == "Guest");
    hand.key(p::Key::Enter);
    JAGE_CHECK(hand.frames(1) && hand.name_of(guest) == "Guest");

    f.s.set_active(first);
    JAGE_CHECK(hand.select(hero) && f.s.run("window.undock", obj({{"panel", j::Value("inspector")}})).ok && hand.frames(2) && f.app->windows().size() == 2);
    if (f.app->windows().size() != 2) return;
    jage::ui::Document& beside = *f.app->windows()[1]->doc;
    const auto shown = [&beside] { const jage::ui::Element* e = beside.root().find("inspector-name"); return e != nullptr ? std::string(e->text()) : std::string(); };
    const std::string was = hand.name_of(hero);
    JAGE_CHECK(shown() == was);
    type(beside, "ine");
    const std::string typed = shown();
    JAGE_CHECK(typed != was && hand.select(other) && hand.frames(2) && shown() == typed && hand.name_of(hero) == was);
    beside.window_blur();
    JAGE_CHECK(hand.frames(2) && shown() == "Other" && hand.name_of(hero) == typed && hand.name_of(other) == "Other");
}

JAGE_TEST(shell, the_project_plus_names_creation_and_file_import) {
    ShellFixture f("project-plus");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto plus = f.rect("assets-create");
    p::Event move;
    move.type = p::EventType::MouseMove;
    move.x = plus.x + plus.width / 2;
    move.y = plus.y + plus.height / 2;
    f.app->handle_event(move);
    JAGE_CHECK(f.app->frame(0.3f) && f.app->frame(0.3f) && f.app->frame(0.3f));
    const auto* tooltip = f.doc().root().find("tooltip");
    JAGE_CHECK(tooltip != nullptr && tooltip->text() == "Create an asset or import files");
    write_still(f, "project-plus");
}

JAGE_TEST(shell, select_all_in_add_component_replaces_the_search_only) {
    ShellFixture f("component-search");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const PanelHand hand{f};
    const auto hero = f.s.primary();
    JAGE_CHECK(hand.open_add_component("light"));
    for (bool command : {true, false}) {
        p::Event key;
        key.type = p::EventType::KeyDown;
        key.key = p::Key::A;
        key.mods.super = command;
        key.mods.control = !command;
        f.app->handle_event(key);
        JAGE_CHECK(hand.frames(2) && hand.open());
        const auto fields = f.doc().query(".jage-dropdown__filter");
        JAGE_CHECK(fields.size() == 1 && fields[0]->caret() == hand.typed().size() && fields[0]->selection_anchor() == 0);
        if (command) write_still(f, "filter-selected");
        hand.type(command ? "sun" : "camera");
        JAGE_CHECK(hand.frames(2) && hand.open() && hand.typed() == (command ? "sun" : "camera"));
        if (command) write_still(f, "filter-replaced");
    }
    hand.key(p::Key::Enter);
    JAGE_CHECK(hand.frames(2) && !hand.open() && f.s.primary() == hero && hand.has(hero, "Camera") && !hand.has(hero, "Light"));
}

// Bug: the space bar added the first hit and closed the list, and the letters after it chose tools
JAGE_TEST(shell, a_component_typed_as_two_words_is_the_one_that_is_added) {
    ShellFixture f("two-words");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const PanelHand hand{f};
    const jage::scene::LocalId hero = f.s.primary();
    JAGE_CHECK(hand.open_add_component("sprite renderer"));
    hand.key(p::Key::Enter);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f) && !hand.open());
    std::printf("    tool '%s', renderer %d, animator %d\n", f.s.tool.c_str(), hand.has(hero, "SpriteRenderer") ? 1 : 0, hand.has(hero, "SpriteAnimator") ? 1 : 0);
    JAGE_CHECK(hand.has(hero, "SpriteRenderer") && !hand.has(hero, "SpriteAnimator") && f.s.tool == "select" && f.s.primary() == hero);
}

// Bug: "camera" and Enter added ArCamera, the first component that holds the word
JAGE_TEST(shell, a_component_typed_by_its_name_is_the_one_that_is_lit_and_added) {
    ShellFixture f("typed-names");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const PanelHand hand{f};
    // SpriteRenderer as a person may write it: Sprite Renderer
    const auto words = [](const std::string& name) {
        std::string out;
        for (std::size_t i = 0; i < name.size(); ++i) {
            const bool head = i > 0 && std::isupper(static_cast<unsigned char>(name[i])) != 0 && std::isupper(static_cast<unsigned char>(name[i - 1])) == 0;
            out += head ? " " : "";
            out += name[i];
        }
        return out;
    };
    const auto lit = [&] {
        std::string out;
        for (const jage::ui::Element* row : f.doc().query(".jage-dropdown__item--active")) out += row->text();
        return out;
    };
    jage::ui::KeyEvent clear;
    clear.key = jage::ui::Key::Backspace;
    clear.ctrl = true;
    JAGE_CHECK(hand.open_add_component(""));
    std::size_t names = 0;
    std::string missed;
    for (const sc::Type* t : sc::types()) {
        const std::string name(t->name);
        if (!t->is_component || t->internal || hand.has(f.s.primary(), name.c_str())) continue;
        ++names;
        for (const std::string& typed : {name, words(name)}) {
            f.doc().text_input(typed);
            if (const std::string row = lit(); row != name) missed += "\n      '" + typed + "' lights '" + row + "'";
            (void)f.doc().key_down(clear);
        }
    }
    std::printf("    %zu names%s\n", names, missed.c_str());
    JAGE_CHECK(names > 100 && missed.empty());
    hand.key(p::Key::Escape);

    for (const auto& [typed, name] : {std::pair<const char*, const char*>{"camera", "Camera"}, {"volume", "Volume"}, {"look at", "LookAt"}}) {
        JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value(name)}})).ok);
        const jage::scene::LocalId id = f.s.primary();
        JAGE_CHECK(!hand.has(id, name) && hand.open_add_component(typed));
        hand.key(p::Key::Enter);
        JAGE_CHECK(f.app->frame(0.016f) && !hand.open() && hand.has(id, name));
        for (const char* longer : {"ArCamera", "AmbientVolume", "CameraLookAt"}) JAGE_CHECK(!hand.has(id, longer));
    }
}

// Bug: a picker lit its first row whatever was typed, and a letter after the arrow keys lit it again
JAGE_TEST(shell, a_reference_picker_lights_the_typed_name_and_keeps_a_row_chosen_with_the_arrow_keys) {
    ShellFixture f("picker-typed");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const PanelHand hand{f};
    const jage::scene::LocalId hero = f.s.primary();
    std::vector<std::string> made;
    for (const char* name : {"Old Sail", "Sail", "Sail Loft", "No Entry"}) {
        JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value(name)}})).ok);
        made.push_back(f.s.primary().str());
    }
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(hero.str())}, {"type", j::Value("EveryKind")}})).ok && hand.select(hero) && hand.frames(2));
    const auto open = [&] {
        jage::ui::Element* row = f.doc().root().find("field-EveryKind-target");
        if (row == nullptr || row->child_count() < 3 || !row->child(2)->on_click) return false;
        row->child(2)->on_click(*row->child(2));
        return f.app->frame(0.016f);
    };
    const auto target = [&] {
        const j::Value* v = f.s.active()->doc->find(hero)->components.at("EveryKind").find("target");
        return v != nullptr && v->type() == j::Type::String ? v->as_string() : std::string();
    };
    JAGE_CHECK(open());
    hand.type("sail");
    hand.key(p::Key::Enter);
    JAGE_CHECK(hand.frames(2) && target() == made[1]);
    JAGE_CHECK(open());
    hand.type("sai");
    hand.key(p::Key::Down);
    hand.type("l");
    hand.key(p::Key::Enter);
    JAGE_CHECK(hand.frames(2) && target() == made[2]);
    // the name without its space
    JAGE_CHECK(open());
    hand.type("oldsail");
    hand.key(p::Key::Enter);
    JAGE_CHECK(hand.frames(2) && target() == made[0]);
    // None, which the text "no entity" lists, is reached above the row the typed text lights
    JAGE_CHECK(open());
    hand.type("no ent");
    hand.key(p::Key::Up);
    hand.key(p::Key::Enter);
    JAGE_CHECK(hand.frames(2) && std::ranges::find(made, target()) == made.end());
}

// Bug: an import that ended closed the list under a person's typing: the next letters chose tools, and Backspace deleted the object on a Mac
JAGE_TEST(shell, a_list_open_to_add_a_component_stays_over_an_ended_import_and_keeps_its_keys) {
    ShellFixture f("list-import");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const PanelHand hand{f};
    const jage::scene::LocalId hero = f.s.primary();
    JAGE_CHECK(hand.open_add_component("Lig"));
    JAGE_CHECK(hand.import_ends("arrived.png"));
    JAGE_CHECK(hand.open() && hand.typed() == "Lig");
    hand.type("t");
    hand.key(p::Key::Backspace);
    hand.type("ht");
    JAGE_CHECK(f.app->frame(0.016f) && hand.typed() == "Light" && f.s.tool == "select" && f.s.active()->doc->find(hero) != nullptr);
    JAGE_CHECK(hand.choose("Light") && hand.has(hero, "Light") && !hand.open());
    // what waited is built once the list is closed
    JAGE_CHECK(f.doc().root().find("field-Light-kind") != nullptr);
}

// The panel waits for the person, not for a time: a list adds to the object it was opened for, or to none
JAGE_TEST(shell, a_list_open_to_add_a_component_belongs_to_the_object_it_was_opened_for) {
    ShellFixture f("list-object");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const PanelHand hand{f};
    const jage::scene::LocalId hero = f.s.primary();
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Other")}})).ok);
    const jage::scene::LocalId other = f.s.primary();
    JAGE_CHECK(hand.select(hero) && hand.open_add_component("Light") && hand.select(other) && hand.frames(5));
    JAGE_CHECK(hand.open() && hand.typed() == "Light" && hand.shown() == "Hero");
    JAGE_CHECK(hand.choose("Light") && hand.has(hero, "Light") && !hand.has(other, "Light"));
    JAGE_CHECK(!hand.open() && hand.shown() == "Other");

    // a press beside the list only closes it: neither the box that stood there nor the next object's at the same place is ticked
    for (const bool quick : {true, false}) {
        JAGE_CHECK(hand.select(hero) && hand.open_add_component("Camera") && hand.select(other) && hand.frames(2) && hand.open());
        const jage::ui::Rect box = f.rect("inspector-enabled");
        p::Event e;
        e.type = p::EventType::MouseDown; e.button = p::MouseButton::Left; e.x = box.x + box.width / 2; e.y = box.y + box.height / 2;
        f.app->handle_event(e);
        if (!quick) JAGE_CHECK(f.app->frame(0.016f) && !hand.open() && hand.shown() == "Other");
        e.type = p::EventType::MouseUp;
        f.app->handle_event(e);
        JAGE_CHECK(f.app->frame(0.016f) && !hand.open() && hand.shown() == "Other" && !hand.has(hero, "Enabled") && !hand.has(other, "Enabled"));
    }

    // a component the object got meanwhile keeps its values
    JAGE_CHECK(hand.select(hero) && hand.open_add_component("Camera"));
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(hero.str())}, {"type", j::Value("Camera")}, {"value", obj({{"fov", j::Value(33.0)}})}})).ok && hand.frames(2) && hand.open());
    JAGE_CHECK(hand.choose("Camera") && !hand.open() && hand.has(hero, "Camera") && f.s.active()->doc->find(hero)->components.at("Camera").find("fov")->as_double() == 33.0);

    JAGE_CHECK(f.s.run("component.remove", obj({{"id", j::Value(hero.str())}, {"type", j::Value("Camera")}})).ok);

    // the list goes with its window's focus, as with any change before
    JAGE_CHECK(hand.open_add_component("Camera") && hand.select(other));
    f.doc().window_blur();
    JAGE_CHECK(f.app->frame(0.016f) && !hand.open() && hand.shown() == "Other");
    f.doc().window_focus();

    JAGE_CHECK(hand.select(hero) && hand.open_add_component("Camera"));
    JAGE_CHECK(f.s.run("entity.delete", PanelHand::ids(hero)).ok && hand.select(other) && hand.frames(5) && hand.open());
    const std::size_t had = f.s.active()->doc->find(other)->components.size();
    hand.key(p::Key::Enter);
    JAGE_CHECK(hand.frames(1) && f.s.active()->doc->find(hero) == nullptr && f.s.active()->doc->find(other)->components.size() == had);
    JAGE_CHECK(!hand.open() && hand.shown() == "Other");
}

// A compile that ends brings new types and changes known ones, and the second change of a type frees the fields the standing panel was built from
JAGE_TEST(shell, a_list_open_to_add_a_component_stays_over_new_component_types) {
    ShellFixture f("list-types");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const PanelHand hand{f};
    struct Row { float angle = 0, speed = 0; };
    using Fields = jage::schema::Builder<Row>;
    const auto declare = [](const char* name, void (*fields)(Fields&)) { jage::schema::register_declared<Row>(name, 1, true, fields); };
    void (*const angle)(Fields&) = [](Fields& b) { b.field("angle", &Row::angle); };
    void (*const speed)(Fields&) = [](Fields& b) { b.field("speed", &Row::speed); };
    void (*const both)(Fields&) = [](Fields& b) { b.field("angle", &Row::angle); b.field("speed", &Row::speed); };
    declare("ListRow", angle);
    const jage::scene::LocalId hero = f.s.primary();
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(hero.str())}, {"type", j::Value("ListRow")}})).ok && hand.open_add_component("Lig"));
    declare("ListRowCompiled", angle);
    JAGE_CHECK(hand.frames(3) && hand.open() && hand.typed() == "Lig");
    declare("ListRow", both);
    JAGE_CHECK(hand.frames(3) && hand.open() && hand.typed() == "Lig" && f.doc().root().find("field-ListRow-speed") == nullptr);
    declare("ListRow", speed);
    JAGE_CHECK(hand.frames(3) && hand.open() && hand.typed() == "Lig" && f.doc().root().find("field-ListRow-angle") != nullptr);
    // a drag over a label that stood there reaches no field of before
    const jage::ui::Rect row = f.rect("field-ListRow-angle");
    p::Event e;
    e.button = p::MouseButton::Left; e.x = row.x + 4; e.y = row.y + row.height / 2;
    for (const p::EventType type : {p::EventType::MouseDown, p::EventType::MouseMove, p::EventType::MouseMove, p::EventType::MouseUp}) { e.type = type; f.app->handle_event(e); e.x += 20; }
    JAGE_CHECK(!hand.open() && hand.frames(1) && f.doc().root().find("field-ListRow-speed") != nullptr && f.doc().root().find("field-ListRow-angle") == nullptr);
}

namespace {
// A field's picker in one panel, as a person sees it.
struct PickerHand {
    const PanelHand& hand;
    const char* panel;
    const char* field;
    [[nodiscard]] jage::ui::Element* row() const {
        jage::ui::Element* at = hand.f.doc().root().find(panel);
        return at != nullptr ? at->find(field) : nullptr;
    }
    [[nodiscard]] jage::ui::Element* popup() const {
        const jage::ui::Element* r = row();
        jage::ui::Element* next = r != nullptr && r->parent() != nullptr ? r->parent()->child(r->index_in_parent() + 1) : nullptr;
        return next != nullptr && next->has_class("jage-picker") && next->attribute("data-open") == "true" ? next : nullptr;
    }
    [[nodiscard]] bool open() const {
        const jage::ui::Element* r = row();
        if (r == nullptr || r->child_count() < 3) return false;
        hand.click(r->child(2)->box().world);
        return hand.f.app->frame(0.016f) && popup() != nullptr;
    }
    // its button without the pointer, because the row may lie below the panel's edge: whether the picker is open after it
    [[nodiscard]] bool press() const {
        const jage::ui::Element* r = row();
        if (r == nullptr || r->child_count() < 3 || !r->child(2)->on_click) return false;
        r->child(2)->on_click(*r->child(2));
        return popup() != nullptr;
    }
    [[nodiscard]] std::string typed() const {
        const jage::ui::Element* list = popup();
        return list != nullptr ? list->child(1)->text() : std::string("<closed>");
    }
    [[nodiscard]] std::vector<jage::ui::Element*> rows() const {
        std::vector<jage::ui::Element*> out;
        if (jage::ui::Element* list = popup()) list->visit([&](jage::ui::Element& e) { if (e.has_class("jage-picker__row")) out.push_back(&e); });
        return out;
    }
    // the rows from the top, the lit one in brackets
    [[nodiscard]] std::string listed() const {
        std::string out;
        for (jage::ui::Element* r : rows()) {
            std::string label;
            r->visit([&](jage::ui::Element& e) { if (e.has_class("jage-picker__label")) label = e.text(); });
            out += (out.empty() ? "" : " ") + (r->has_class("jage-picker__row--active") ? "[" + label + "]" : label);
        }
        return out;
    }
};
std::string held_reference(const ed::Session& s, jage::scene::LocalId id, const char* component, const char* field) {
    const jage::scene::Entity* e = s.active()->doc->find(id);
    const j::Value* v = e != nullptr && e->components.contains(component) ? e->components.at(component).find(field) : nullptr;
    return v != nullptr && v->type() == j::Type::String ? v->as_string() : std::string();
}
}  // namespace

// Bug: an import that ended closed a picker under a person's hand: the next letters chose tools, and a press on a row did nothing
JAGE_TEST(shell, an_open_picker_stays_over_an_ended_import_with_its_text_its_lit_row_and_its_press) {
    ShellFixture f("picker-import");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const PanelHand hand{f};
    const jage::scene::LocalId hero = f.s.primary();
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Sail")}})).ok);
    const jage::scene::LocalId sail = f.s.primary();
    JAGE_CHECK(hand.select(hero) && hand.import_ends("hull.png") && hand.import_ends("leaf.png"));
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(hero.str())}, {"type", j::Value("EveryKind")}})).ok);
    JAGE_CHECK(f.s.run("inspector.fold", obj({{"type", j::Value("Transform")}, {"folded", j::Value(true)}})).ok && hand.frames(2));

    const PickerHand sprite{hand, "panel-inspector", "field-EveryKind-sprite"};
    JAGE_CHECK(sprite.open());
    hand.type("l");
    hand.key(p::Key::Down);
    JAGE_CHECK(f.app->frame(0.016f) && sprite.typed() == "l" && sprite.listed() == "[hull] leaf");
    JAGE_CHECK(hand.import_ends("blossom.png"));
    std::printf("    '%s' lists %s\n", sprite.typed().c_str(), sprite.listed().c_str());
    JAGE_CHECK(sprite.typed() == "l" && sprite.listed() == "blossom [hull] leaf");
    hand.type("ea");
    JAGE_CHECK(f.app->frame(0.016f) && sprite.typed() == "lea" && sprite.listed() == "[leaf]" && f.s.tool == "select");
    hand.key(p::Key::Enter);
    const auto leaf = f.s.assets()->find_path("leaf.png");
    JAGE_CHECK(leaf != nullptr && hand.frames(2) && sprite.popup() == nullptr && held_reference(f.s, hero, "EveryKind", "sprite") == leaf->id.str());

    const PickerHand target{hand, "panel-inspector", "field-EveryKind-target"};
    JAGE_CHECK(target.open());
    hand.type("sail");
    JAGE_CHECK(f.app->frame(0.016f) && target.listed() == "[Sail]");
    if (target.rows().size() != 1) return;
    const jage::ui::Rect at = target.rows()[0]->box().world;
    p::Event e;
    e.button = p::MouseButton::Left; e.x = at.x + at.width / 2; e.y = at.y + at.height / 2;
    for (const p::EventType type : {p::EventType::MouseMove, p::EventType::MouseDown}) { e.type = type; f.app->handle_event(e); }
    JAGE_CHECK(hand.import_ends("mast.png") && target.listed() == "[Sail]");
    e.type = p::EventType::MouseUp;
    f.app->handle_event(e);
    JAGE_CHECK(hand.frames(2) && target.popup() == nullptr && held_reference(f.s, hero, "EveryKind", "target") == sail.str());

    // None, chosen with the arrow keys above the row the text names, stays chosen too
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("No Entry")}})).ok && hand.select(hero) && hand.frames(2) && target.open());
    hand.type("no ent");
    hand.key(p::Key::Up);
    JAGE_CHECK(f.app->frame(0.016f) && target.listed() == "[None] No Entry" && hand.import_ends("spar.png") && target.listed() == "[None] No Entry");
    hand.type("r");
    JAGE_CHECK(f.app->frame(0.016f) && target.listed() == "[No Entry]");
    hand.key(p::Key::Enter);
    JAGE_CHECK(hand.frames(2) && target.popup() == nullptr && target.open());
    // a name without its space, found by nothing but the name, stays lit
    hand.type("noentry");
    JAGE_CHECK(f.app->frame(0.016f) && target.listed() == "[No Entry]" && hand.import_ends("boom.png") && target.listed() == "[No Entry]");

    // the row the arrow keys light comes into view, also when a build of the panel follows the key before the frame
    hand.key(p::Key::Enter);
    for (int i = 0; i < 40; ++i) JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Buoy " + std::to_string(i))}})).ok);
    JAGE_CHECK(hand.select(hero) && hand.frames(2) && target.open());
    hand.type("buoy");
    JAGE_CHECK(f.app->frame(0.016f) && target.listed().starts_with("[Buoy 0] Buoy 1 "));
    hand.key(p::Key::Up);
    JAGE_CHECK(f.s.run("inspector.fold", obj({{"type", j::Value("Transform")}, {"folded", j::Value(false)}})).ok && hand.frames(1));
    std::printf("    after Up and a build: %s\n", target.listed().c_str());
    JAGE_CHECK(target.listed().find("[Buoy 39]") != std::string::npos);
}

// A picker is for one object, one field and the value it was opened over: with another of them it closes, so its choice reaches nothing else
JAGE_TEST(shell, a_picker_belongs_to_the_object_and_the_value_it_was_opened_for) {
    ShellFixture f("picker-object");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const PanelHand hand{f};
    const jage::scene::LocalId hero = f.s.primary();
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Other")}})).ok);
    const jage::scene::LocalId other = f.s.primary();
    const j::Value lists = obj({{"textures", j::Value(j::Array{j::Value(""), j::Value(""), j::Value("")})}});
    for (const jage::scene::LocalId id : {hero, other}) JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("RefLists")}, {"value", lists}})).ok);
    JAGE_CHECK(hand.import_ends("hull.png") && hand.select(hero) && hand.frames(2));

    const PickerHand icon{hand, "panel-inspector", "field-RefLists-icon"};
    JAGE_CHECK(icon.open() && hand.select(other) && hand.frames(2) && hand.shown() == "Other" && icon.popup() == nullptr);
    JAGE_CHECK(hand.select(hero) && hand.frames(2) && hand.shown() == "Hero" && icon.popup() == nullptr);

    const auto hull = f.s.assets()->find_path("hull.png");
    JAGE_CHECK(hull != nullptr);
    if (hull == nullptr) return;
    const auto set = [&](const char* field, j::Value value) { return f.s.run("property.set", obj({{"id", j::Value(hero.str())}, {"type", j::Value("RefLists")}, {"field", j::Value(field)}, {"value", std::move(value)}})).ok; };
    JAGE_CHECK(icon.open() && set("icon", j::Value(hull->id.str())) && hand.frames(2) && icon.row() != nullptr && icon.popup() == nullptr);

    // an entry of a list has only its place: the second one is another one once the first is gone
    const PickerHand second{hand, "panel-inspector", "field-RefLists-textures.1"};
    JAGE_CHECK(second.open() && hand.import_ends("mast.png") && second.popup() != nullptr);
    JAGE_CHECK(set("textures", j::Value(j::Array{j::Value(""), j::Value("")})) && hand.frames(2) && second.row() != nullptr && second.popup() == nullptr);

    // the card of a material keeps its place while the object gets another material, whose empty slot looks the same
    const auto material = [&](const char* name) {
        const ed::CommandResult made = f.s.run("material.new", obj({{"name", j::Value(name)}}));
        JAGE_CHECK(made.ok);
        return made.ok ? std::pair<std::string, std::string>(made.value.find("id")->as_string(), made.value.find("path")->as_string()) : std::pair<std::string, std::string>();
    };
    const auto dawn = material("Dawn"), dusk = material("Dusk");
    f.s.expanded_mesh_materials = {dawn.second, dusk.second};
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(hero.str())}, {"type", j::Value("MeshRenderer")}, {"value", obj({{"material", j::Value(dawn.first)}})}})).ok);
    JAGE_CHECK(hand.select(other) && hand.select(hero) && hand.frames(2));
    const PickerHand slot{hand, "panel-inspector", "field-slot-0-material-textures._BaseMap"};
    JAGE_CHECK(slot.press() && hand.import_ends("dew.png") && slot.popup() != nullptr);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(hero.str())}, {"type", j::Value("MeshRenderer")}, {"field", j::Value("material")}, {"value", j::Value(dusk.first)}})).ok);
    JAGE_CHECK(hand.frames(2) && slot.row() != nullptr && slot.popup() == nullptr);

    // in another window the panel has no focus yet: a picker open there would leave the typed letters to the tools
    JAGE_CHECK(icon.press() && f.s.run("window.undock", obj({{"panel", j::Value("inspector")}})).ok && hand.frames(2) && f.app->windows().size() == 2);
    if (f.app->windows().size() != 2) return;
    int open = 0;
    f.app->windows()[1]->doc->root().visit([&](jage::ui::Element& e) { if (e.has_class("jage-picker") && e.attribute("data-open") == "true") ++open; });
    JAGE_CHECK(f.app->windows()[1]->doc->root().find("field-RefLists-icon") != nullptr && open == 0);
}

namespace {
// The Hero with a Tether: a reference and a vector right below it.
struct TetherFixture : ShellFixture {
    PanelHand hand{*this};
    PickerHand to{hand, "panel-inspector", "field-Tether-to"};
    jage::scene::LocalId hero;
    explicit TetherFixture(const char* tag) : ShellFixture(tag) {
        hero = s.primary();
        ok = ok && s.run("component.add", obj({{"id", j::Value(hero.str())}, {"type", j::Value("Tether")}, {"value", obj({{"knot", triple(0, 0, 0)}})}})).ok;
        for (int i = 0; i < 4 && ok; ++i) { ok = app->frame(0.016f); s.finish_background(); }
    }
    static j::Value triple(double x, double y, double z) { return j::Value(j::Array{j::Value(x), j::Value(y), j::Value(z)}); }
    bool set(const char* type, const char* field, j::Value value) { return s.run("property.set", obj({{"id", j::Value(hero.str())}, {"type", j::Value(type)}, {"field", j::Value(field)}, {"value", std::move(value)}})).ok; }
    double held(const char* type, const char* field, std::size_t axis) { return s.active()->doc->find(hero)->components.at(type).find(field)->as_array()[axis].as_double(); }
    jage::ui::Element* part(const char* row_name, const char* what, std::size_t at) {
        std::vector<jage::ui::Element*> found;
        if (jage::ui::Element* const row = doc().root().find(row_name)) row->visit([&](jage::ui::Element& e) { if (e.has_class(what)) found.push_back(&e); });
        return at < found.size() ? found[at] : nullptr;
    }
    double number(const char* row_name, std::size_t axis) {
        const jage::ui::Element* const e = part(row_name, "jage-axis__value", axis);
        return e != nullptr && !e->attribute("data-number").empty() ? std::stod(e->attribute("data-number")) : -1e9;
    }
    void send(p::EventType type, float x, float y) { p::Event e; e.type = type; e.button = p::MouseButton::Left; e.x = x; e.y = y; app->handle_event(e); }
    bool frames(int n) { for (int i = 0; i < n; ++i) if (!app->frame(0.016f)) return false; return true; }
};
}  // namespace

// Bug: beside an open picker every move of a drag built the whole Inspector
JAGE_TEST(shell, a_drag_beside_an_open_picker_writes_its_numbers_without_a_build) {
    TetherFixture f("picker-drag");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const jage::ui::Rect button = f.rect("toolbar-palette"), canvas = f.rect("viewport-canvas");
    for (const bool picker : {false, true}) {
        if (picker) JAGE_CHECK(f.to.press());
        JAGE_CHECK(f.frames(2));
        // a press on a button that is let go over the Scene view: held meanwhile, and no click
        f.send(p::EventType::MouseDown, button.x + 4, button.y + 4);
        JAGE_CHECK(f.frames(2));
        const jage::ui::Element* const field = f.part("field-Transform-position", "jage-axis__value", 0);
        JAGE_CHECK(field != nullptr && (f.to.popup() != nullptr) == picker);
        if (field == nullptr) return;
        const auto stood = field->id();
        int kept = 0;
        for (const double x : {2.5, 3.25, 4.75}) {
            JAGE_CHECK(f.set("Transform", "position", TetherFixture::triple(x, 0, 0)) && f.frames(1));
            const jage::ui::Element* const now = f.part("field-Transform-position", "jage-axis__value", 0);
            kept += now != nullptr && now->id() == stood && std::fabs(f.number("field-Transform-position", 0) - x) < 0.01 ? 1 : 0;
        }
        std::printf("    %s: the field stood over %d of 3 moves\n", picker ? "with an open picker" : "without a picker", kept);
        JAGE_CHECK(kept == 3);
        f.send(p::EventType::MouseUp, canvas.x + 4, canvas.y + 4);
        JAGE_CHECK(f.frames(2) && (f.to.popup() != nullptr) == picker);
    }
}

// Bug: the numbers below an open picker stood still under a hand, and the scrub of one axis wrote the old number of another one back
JAGE_TEST(shell, a_scrub_below_an_open_picker_takes_the_other_axes_as_they_are_now) {
    TetherFixture f("picker-scrub");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.to.press() && f.frames(2));
    const jage::ui::Element* const label = f.part("field-Tether-knot", "jage-axis__label", 0);
    JAGE_CHECK(label != nullptr);
    if (label == nullptr) return;
    const jage::ui::Rect at = label->box().world;
    const float x = at.x + at.width / 2, y = at.y + at.height / 2;
    f.send(p::EventType::MouseDown, x, y);
    f.send(p::EventType::MouseMove, x + 20, y);
    JAGE_CHECK(f.frames(1));
    const double first = f.held("Tether", "knot", 0);
    JAGE_CHECK(first > 0.5 && std::fabs(f.number("field-Tether-knot", 0) - first) < 1e-3);
    JAGE_CHECK(f.set("Tether", "knot", TetherFixture::triple(first, 5, 0)) && f.frames(1));
    std::printf("    Y is 5 and shows %g\n", f.number("field-Tether-knot", 1));
    JAGE_CHECK(std::fabs(f.number("field-Tether-knot", 1) - 5) < 1e-6);
    f.send(p::EventType::MouseMove, x + 40, y);
    JAGE_CHECK(f.frames(1) && f.held("Tether", "knot", 0) > first && f.held("Tether", "knot", 1) == 5);
    f.send(p::EventType::MouseUp, x + 40, y);
    JAGE_CHECK(f.frames(2) && f.held("Tether", "knot", 1) == 5 && f.to.popup() != nullptr);
}

// Bug: Escape closed an open picker and left the drag that ran, or the text typed into another field, as it was
JAGE_TEST(shell, escape_gives_back_what_a_hand_holds_before_it_closes_an_open_picker) {
    TetherFixture f("picker-escape");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto open = [&f] { return f.to.popup() != nullptr; };
    const auto escape = [&f] { f.hand.key(p::Key::Escape); return f.frames(1); };
    const auto closes = [&] { return escape() && !open() && f.s.primary() == f.hero; };

    JAGE_CHECK(f.to.press() && f.frames(1));
    f.hand.click(f.rect("inspector-name"));
    f.hand.key(p::Key::A, false, true);
    f.hand.type("Captain");
    JAGE_CHECK(f.frames(1) && f.hand.shown() == "Captain" && open());
    JAGE_CHECK(escape() && open() && f.hand.shown() == "Hero" && f.hand.name_of(f.hero) == "Hero");
    JAGE_CHECK(closes());

    const auto preview = [&f] { return f.doc().root().find("dock-drop-preview") != nullptr; };
    const jage::ui::Rect tab = f.rect("tab-console"), view = f.rect("panel-viewport");
    JAGE_CHECK(f.to.press() && f.frames(1));
    f.send(p::EventType::MouseDown, tab.x + 4, tab.y + tab.height / 2);
    for (const float down : {60.0f, 40.0f}) f.send(p::EventType::MouseMove, view.x + 4, view.y + view.height / 2 + down);
    JAGE_CHECK(f.frames(1) && preview() && open());
    JAGE_CHECK(escape() && open() && !preview());
    JAGE_CHECK(closes());
    f.send(p::EventType::MouseUp, view.x + 4, view.y + view.height / 2);

    JAGE_CHECK(f.s.run("tool.move").ok && f.frames(1) && f.to.press() && f.frames(1));
    const jage::ui::Rect r = f.rect("viewport-canvas");
    const ed::Camera& cam = f.s.camera;
    const float dy = -cam.y, forward = cam.z * std::cos(cam.yaw), cp = std::cos(cam.pitch), sp = std::sin(cam.pitch);
    const float vy = dy * cp - forward * sp, depth = dy * sp + forward * cp, focal = (r.height / 2) / std::tan(cam.fov * 3.14159265f / 360);
    const float ex = r.x + r.width / 2, ey = r.y + r.height / 2 - vy * focal / depth;  // the gizmo's centre over the entity at the origin
    f.send(p::EventType::MouseDown, ex, ey);
    for (int i = 1; i <= 5; ++i) f.send(p::EventType::MouseMove, ex + 8.0f * static_cast<float>(i), ey);
    std::printf("    the gizmo moved the object to %g\n", f.held("Transform", "position", 0));
    JAGE_CHECK(f.frames(1) && f.held("Transform", "position", 0) > 0.01 && open());
    JAGE_CHECK(escape() && open() && f.held("Transform", "position", 0) == 0);
    f.send(p::EventType::MouseUp, ex + 40, ey);
    JAGE_CHECK(closes());
}

// Bug: Escape closed an open picker and left the box of a graph in the hand
JAGE_TEST(shell, escape_gives_back_a_graphs_box_before_it_closes_an_open_picker) {
    TetherFixture f("picker-graph");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.s.run("shadergraph.new", obj({{"path", j::Value("shaders/Keel.shadergraph.json")}})).ok && f.s.run("window.show", obj({{"panel", j::Value("shadergraph")}})).ok);
    // the title of the topmost box, which no other box covers
    const auto title = [&f] {
        jage::ui::Rect top{0, 0, 0, 0};
        for (const jage::ui::Element* e : f.doc().query(".jage-graph-node__title")) if (const jage::ui::Rect r = e->box().world; top.width <= 0 || r.y < top.y) top = r;
        return top;
    };
    for (const jage::test::HangDeadline wait(60); title().width <= 0 && wait.open(); p::sleep_ns(1'000'000)) if (!f.frames(1)) break;
    JAGE_CHECK(title().width > 0 && f.to.press() && f.frames(1));
    const jage::ui::Rect stood = title();
    const float x = stood.x + 10, y = stood.y + stood.height / 2;
    f.send(p::EventType::MouseDown, x, y);
    for (const float along : {30.0f, 60.0f}) f.send(p::EventType::MouseMove, x + along, y);
    JAGE_CHECK(f.frames(1));
    std::printf("    the box moved by %g\n", static_cast<double>(title().x - stood.x));
    JAGE_CHECK(title().x - stood.x > 50 && f.to.popup() != nullptr);
    f.hand.key(p::Key::Escape);
    JAGE_CHECK(f.frames(1) && close_to(title().x, stood.x) && f.to.popup() != nullptr);
    f.send(p::EventType::MouseUp, x + 60, y);
    f.hand.key(p::Key::Escape);
    JAGE_CHECK(f.frames(1) && close_to(title().x, stood.x) && f.to.popup() == nullptr);
}

// An undo is a change like another: the picker stays until it reaches the value, or the component, the picker was opened over
JAGE_TEST(shell, an_undo_beside_an_open_picker_closes_it_only_with_its_own_value) {
    TetherFixture f("picker-undo");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Sail")}})).ok);
    const std::string sail = f.s.primary().str();
    JAGE_CHECK(f.hand.select(f.hero) && f.set("Tether", "to", j::Value(sail)) && f.set("Tether", "knot", TetherFixture::triple(1, 2, 3)));
    JAGE_CHECK(f.frames(2) && f.to.press());
    f.hand.type("sa");
    JAGE_CHECK(f.frames(1) && f.to.typed() == "sa" && f.to.listed() == "[Sail]");
    JAGE_CHECK(f.s.run("edit.undo").ok && f.frames(2) && f.held("Tether", "knot", 1) == 0);
    JAGE_CHECK(f.to.typed() == "sa" && f.to.listed() == "[Sail]" && held_reference(f.s, f.hero, "Tether", "to") == sail);
    JAGE_CHECK(f.s.run("edit.undo").ok && f.frames(2) && held_reference(f.s, f.hero, "Tether", "to") != sail && f.to.row() != nullptr && f.to.popup() == nullptr);

    JAGE_CHECK(f.to.press() && f.s.run("component.remove", obj({{"id", j::Value(f.hero.str())}, {"type", j::Value("Tether")}})).ok && f.frames(2) && f.to.row() == nullptr);
    JAGE_CHECK(f.s.run("edit.undo").ok && f.frames(2) && f.to.row() != nullptr && f.to.popup() == nullptr);
}

// Bug: a picker opened again after it was closed did not have the focus in its search box, and the typed letters went elsewhere
JAGE_TEST(shell, a_picker_opened_again_takes_the_typed_letters) {
    TetherFixture f("picker-again");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Sail")}})).ok && f.hand.select(f.hero) && f.frames(2));
    for (int i = 0; i < 2; ++i) {
        JAGE_CHECK(f.to.open());
        f.hand.type("sa");
        JAGE_CHECK(f.frames(1));
        std::printf("    opening %d holds '%s'\n", i + 1, f.to.typed().c_str());
        JAGE_CHECK(f.to.typed() == "sa" && f.to.listed() == "[Sail]");
        f.hand.key(p::Key::Escape);
        JAGE_CHECK(f.frames(2) && f.to.popup() == nullptr);
    }
}

// Bug: a playing effect builds the particle panel with every frame, and the first of them closed a picker opened in it
JAGE_TEST(shell, a_picker_stays_open_beside_a_playing_effect) {
    ShellFixture f("picker-effect");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const PanelHand hand{f};
    const jage::scene::LocalId hero = f.s.primary();
    for (const char* name : {"Rust", "RustOld"}) JAGE_CHECK(f.s.run("material.new", obj({{"name", j::Value(name)}})).ok);
    JAGE_CHECK(f.s.run("asset.scan").ok);
    for (const jage::test::HangDeadline wait(60); f.s.assets()->find_path("materials/RustOld.material.json") == nullptr && wait.open(); p::sleep_ns(1'000'000)) if (!hand.frames(1)) return;
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Other")}})).ok && hand.select(hero));
    JAGE_CHECK(f.s.run("vfx.add", obj({{"effect", j::Value("fire")}})).ok && f.s.run("window.show", obj({{"panel", j::Value("particles")}})).ok && hand.frames(2));
    // the Inspector beside it shows the same field, and keeps the list it had open in its tree
    const PickerHand material{hand, "panel-particles", "field-ParticleRenderer-material"}, inspected{hand, "panel-inspector", "field-ParticleRenderer-material"};
    JAGE_CHECK(inspected.press() && !inspected.press() && material.press());
    if (material.popup() == nullptr) return;
    const auto typed = [&](const char* text) { f.doc().text_input(text); return hand.frames(3) ? material.typed() : std::string("<no frame>"); };
    JAGE_CHECK(typed("ru") == "ru" && typed("st") == "rust");
    // what the text found and the arrow keys lit goes over from frame to frame
    hand.key(p::Key::Down);
    JAGE_CHECK(hand.frames(1));
    const std::string listed = material.listed();
    std::printf("    '%s' lists %s\n", material.typed().c_str(), listed.c_str());
    JAGE_CHECK(listed.find("[RustOld]") != std::string::npos && hand.frames(3) && material.listed() == listed);
    const jage::ui::Element* play = f.doc().root().find("vfx-play");
    JAGE_CHECK(play != nullptr && play->text() == "Pause");
    // with both open Escape closes the one a person types in, wherever it stands
    for (const auto& [typing, beside] : {std::pair<const PickerHand*, const PickerHand*>{&inspected, &material}, {&material, &inspected}}) {
        if (typing->popup() != nullptr) JAGE_CHECK(!typing->press());
        JAGE_CHECK((beside->popup() != nullptr || beside->press()) && typing->press() && hand.frames(2));
        hand.key(p::Key::Escape);
        JAGE_CHECK(hand.frames(2) && typing->popup() == nullptr && beside->popup() != nullptr);
    }
}

// Cmd+D via platform events duplicates a multi-selection in one undo step, preserving parents, relative transforms and remapping internal EntityRefs.
JAGE_TEST(shell, cmd_d_duplicates_whole_selection_with_remapped_references_via_platform_events) {
    ShellFixture f("cmd-d-dup");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::string a_id = f.s.primary().str();
    const ed::CommandResult rb = f.s.run("entity.create", obj({{"name", j::Value("Partner")}}));
    JAGE_CHECK(rb.ok);
    if (!rb.ok) return;
    const std::string b_id = rb.value.find("created")->as_string();
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(b_id)}, {"type", j::Value("Transform")}})).ok);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(a_id)}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(j::Array{j::Value(2.0), j::Value(0.0), j::Value(0.0)})}})).ok);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(b_id)}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(j::Array{j::Value(5.0), j::Value(1.0), j::Value(0.0)})}})).ok);
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(a_id)}, {"type", j::Value("EveryKind")}, {"value", obj({{"target", j::Value(b_id)}})}})).ok);
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(b_id)}, {"type", j::Value("EveryKind")}, {"value", obj({{"target", j::Value(a_id)}})}})).ok);
    f.s.select({jage::scene::LocalId::parse(a_id), jage::scene::LocalId::parse(b_id)}, jage::scene::LocalId::parse(a_id));
    JAGE_CHECK(f.app->frame(0.016f));

    const std::size_t steps = f.s.active()->undo->undo_count();
    jage::platform::Event kd{};
    kd.type = jage::platform::EventType::KeyDown;
    kd.key = jage::platform::Key::D;
    kd.mods.super = true;
    f.app->handle_event(kd);
    JAGE_CHECK(f.app->frame(0.016f));
    JAGE_CHECK(f.s.active()->undo->undo_count() == steps + 1 && f.s.selection().size() == 2);
    if (f.s.selection().size() != 2) return;
    const jage::scene::Entity* ca = f.s.active()->doc->find(f.s.selection()[0]);
    const jage::scene::Entity* cb = f.s.active()->doc->find(f.s.selection()[1]);
    JAGE_CHECK(ca != nullptr && cb != nullptr && ca->id.str() != a_id && cb->id.str() != b_id);
    if (ca == nullptr || cb == nullptr) return;
    JAGE_CHECK(ca->components.at("EveryKind").find("target")->as_string() == cb->id.str());
    JAGE_CHECK(cb->components.at("EveryKind").find("target")->as_string() == ca->id.str());
    JAGE_CHECK(std::fabs(ca->components.at("Transform").find("position")->as_array()[0].as_double() - 2.0) < 1e-6);
    JAGE_CHECK(std::fabs(cb->components.at("Transform").find("position")->as_array()[0].as_double() - 5.0) < 1e-6);

    // Single Cmd+Z undoes the whole duplicate
    jage::platform::Event undo{};
    undo.type = jage::platform::EventType::KeyDown;
    undo.key = jage::platform::Key::Z;
    undo.mods.super = true;
    f.app->handle_event(undo);
    JAGE_CHECK(f.app->frame(0.016f));
    JAGE_CHECK(f.s.active()->doc->roots().size() == 2 && f.s.selection().size() == 2);
}

// Double-click on a Hierarchy row frames the entity, and case-insensitive search keeps ancestor parents dimmed without changing stored fold state.
JAGE_TEST(shell, hierarchy_double_click_frames_and_search_preserves_ancestors) {
    ShellFixture f("hierarchy-search-frame");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto make = [&](const char* name, const std::string& parent, double x = 0.0, double z = 0.0) {
        j::Object args{{"name", j::Value(std::string(name))}};
        if (!parent.empty()) args.emplace_back("parent", j::Value(parent));
        const ed::CommandResult r = f.s.run("entity.create", j::Value(std::move(args)));
        JAGE_CHECK(r.ok && r.value.find("created") != nullptr);
        const std::string id = r.ok ? r.value.find("created")->as_string() : std::string();
        if (x != 0.0 || z != 0.0) {
            JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")},
                                                     {"value", obj({{"position", j::Value(j::Array{j::Value(x), j::Value(0.0), j::Value(z)})}})}})).ok);
        }
        return id;
    };
    const std::string world_root = make("WorldRoot", "");
    const std::string village = make("Village", world_root);
    const std::string tavern = make("Tavern", village);
    const std::string lantern = make("Lantern", tavern, 420.0, -280.0);
    const std::string harbor = make("Harbor", world_root);
    JAGE_CHECK(!harbor.empty());
    for (int i = 0; i < 4; ++i) JAGE_CHECK(f.app->frame(0.016f));

    const auto click_row = [&](const std::string& id) {
        jage::ui::Element* row = f.doc().root().find("row-" + id);
        JAGE_CHECK(row != nullptr);
        if (row == nullptr) return;
        const jage::ui::Rect r = row->box().world;
        const jage::ui::PointerEvent ev{r.x + std::min(r.width * 0.5f, 80.0f), r.y + r.height * 0.5f, jage::ui::PointerButton::Left};
        f.doc().pointer_down(ev);
        f.doc().pointer_up(ev);
        JAGE_CHECK(f.app->frame(0.016f));
    };

    // Double-click on Lantern frames it in the Scene view.
    const float cam_x0 = f.s.camera.x, cam_z0 = f.s.camera.z;
    click_row(lantern);
    click_row(lantern);
    JAGE_CHECK(f.s.primary().str() == lantern);
    JAGE_CHECK(std::fabs(f.s.camera.x - cam_x0) > 100.0f && std::fabs(f.s.camera.z - cam_z0) > 100.0f);
    JAGE_CHECK(std::fabs(f.s.camera.x - 420.0f) < 50.0f && std::fabs(f.s.camera.z - (-280.0f)) < 50.0f);

    // Fold Village via its chevron arrow, then search case-insensitively for "LANTERN".
    const std::size_t rows_open = f.doc().root().find("hierarchy-rows")->item_count();
    {
        jage::ui::Element* vrow = f.doc().root().find("row-" + village);
        JAGE_CHECK(vrow != nullptr && vrow->child_count() > 0);
        if (vrow != nullptr && vrow->child_count() > 0) {
            const jage::ui::Rect ar = vrow->child(0)->box().world;
            const jage::ui::PointerEvent ev{ar.x + ar.width * 0.5f, ar.y + ar.height * 0.5f, jage::ui::PointerButton::Left};
            f.doc().pointer_down(ev);
            f.doc().pointer_up(ev);
            JAGE_CHECK(f.app->frame(0.016f));
        }
    }
    JAGE_CHECK(f.doc().root().find("hierarchy-rows")->item_count() == rows_open - 2);
    {
        jage::ui::Element* sf = f.doc().root().find("hierarchy-search");
        JAGE_CHECK(sf != nullptr);
        sf->set_text("LANTERN");
        if (sf->on_text_changed) sf->on_text_changed(*sf);
        JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    }
    // Scene head + WorldRoot (ancestor) + Village (ancestor) + Tavern (ancestor) + Lantern (match) = 5 rows.
    const jage::ui::Element* rows_el = f.doc().root().find("hierarchy-rows");
    JAGE_CHECK(rows_el != nullptr && rows_el->item_count() == 5);
    const jage::ui::Element* root_row = f.doc().root().find("row-" + world_root);
    const jage::ui::Element* lantern_row = f.doc().root().find("row-" + lantern);
    JAGE_CHECK(root_row != nullptr && lantern_row != nullptr);
    if (root_row != nullptr && root_row->child_count() > 2 && lantern_row != nullptr && lantern_row->child_count() > 2) {
        JAGE_CHECK(root_row->child(2)->has_class("jage-row__name--ancestor"));
        JAGE_CHECK(!lantern_row->child(2)->has_class("jage-row__name--ancestor"));
    }
    // Clearing search restores Village's stored folded state without mutating collapsed keys.
    {
        jage::ui::Element* sf = f.doc().root().find("hierarchy-search");
        sf->set_text("");
        if (sf->on_text_changed) sf->on_text_changed(*sf);
        JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    }
    JAGE_CHECK(f.doc().root().find("hierarchy-rows")->item_count() == rows_open - 2);
}

JAGE_TEST(shell, hierarchy_50k_entities_scroll_and_expand_within_frame_budget) {
    ShellFixture f("hierarchy-50k");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    jage::scene::Document& doc = *f.s.active()->doc;
    std::vector<jage::scene::LocalId> groups;
    groups.reserve(500);
    for (int g = 0; g < 500; ++g) {
        jage::scene::Entity& ge = doc.create("IslandZone_" + std::to_string(g), {});
        groups.push_back(ge.id);
        for (int sg = 0; sg < 10; ++sg) {
            jage::scene::Entity& sge = doc.create("Cluster_" + std::to_string(g) + "_" + std::to_string(sg), ge.id);
            for (int c = 0; c < 9; ++c)
                (void)doc.create("Prop_" + std::to_string(g) + "_" + std::to_string(sg) + "_" + std::to_string(c), sge.id);
        }
    }
    while (doc.entity_count() < 50000) (void)doc.create("Extra_" + std::to_string(doc.entity_count()), {});
    f.s.touch();
    for (int i = 0; i < 4; ++i) JAGE_CHECK(f.app->frame(0.016f));

    jage::ui::Element* list = f.doc().root().find("hierarchy-list");
    jage::ui::Element* rows = f.doc().root().find("hierarchy-rows");
    JAGE_CHECK(list != nullptr && rows != nullptr);
    if (list == nullptr || rows == nullptr) return;
    JAGE_CHECK(rows->item_count() == doc.entity_count() + 1 && rows->child_count() >= 10 && rows->child_count() < 80);
    std::printf("    50k entities=%zu item_count=%zu row_elements=%zu\n", doc.entity_count(), rows->item_count(), rows->child_count());

    const auto ms_of = [&](auto&& fn) {
        const std::int64_t t0 = p::monotonic_ns();
        fn();
        return static_cast<double>(p::monotonic_ns() - t0) / 1e6;
    };
    const auto report = [](const char* label, std::vector<double> v) {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        const double med = v[v.size() / 2];
        const double p95 = v[std::min(v.size() - 1, (v.size() * 95) / 100)];
        const double mx = v.back();
        std::printf("    MEASURED %s: median=%.3f ms p95=%.3f ms max=%.3f ms (n=%zu)\n", label, med, p95, mx, v.size());
        return med;
    };

    // Scroll 20 frames across 50,501 entities
    const jage::ui::Rect view = list->box().world;
    JAGE_CHECK(jage::test::timing_bound("editor.shell hierarchy 50k scroll", jage::test::Bound::Below, 16.0, "ms", [&] {
        std::vector<double> v;
        for (int i = 0; i < 20; ++i) {
            jage::ui::PointerEvent wheel{};
            wheel.x = view.x + view.width * 0.5f;
            wheel.y = view.y + view.height * 0.5f;
            wheel.wheel_y = (i < 10) ? -400.0f : 400.0f;
            v.push_back(ms_of([&] {
                f.doc().pointer_wheel(wheel);
                JAGE_CHECK(f.app->frame(0.016f));
            }));
        }
        return report("scroll(50k)", std::move(v));
    }));

    // Scroll back to top so groups[0] is visible
    {
        jage::ui::PointerEvent wheel{};
        wheel.x = view.x + view.width * 0.5f;
        wheel.y = view.y + view.height * 0.5f;
        wheel.wheel_y = 2000000.0f;
        f.doc().pointer_wheel(wheel);
        JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    }

    // Collapse & expand group 0 (100 descendants) twenty frames
    const std::string g0_name = "row-" + groups[0].str();
    JAGE_CHECK(jage::test::timing_bound("editor.shell hierarchy 50k expand", jage::test::Bound::Below, 16.0, "ms", [&] {
        std::vector<double> v;
        for (int i = 0; i < 20; ++i) {
            jage::ui::Element* row = f.doc().root().find(g0_name);
            JAGE_CHECK(row != nullptr && row->child_count() > 0);
            if (row == nullptr || row->child_count() == 0) break;
            jage::ui::Element* arrow = row->child(0);
            const jage::ui::Rect ar = arrow->box().world;
            v.push_back(ms_of([&] {
                f.doc().pointer_down(jage::ui::PointerEvent{ar.x + ar.width * 0.5f, ar.y + ar.height * 0.5f, jage::ui::PointerButton::Left});
                f.doc().pointer_up(jage::ui::PointerEvent{ar.x + ar.width * 0.5f, ar.y + ar.height * 0.5f, jage::ui::PointerButton::Left});
                JAGE_CHECK(f.app->frame(0.016f));
            }));
        }
        return report("expand_collapse(50k)", std::move(v));
    }));

    // Selection changes across 50k entities
    JAGE_CHECK(jage::test::timing_bound("editor.shell hierarchy 50k select", jage::test::Bound::Below, 16.0, "ms", [&] {
        std::vector<double> v;
        for (int i = 0; i < 10; ++i) {
            v.push_back(ms_of([&] {
                JAGE_CHECK(f.s.run("selection.set", obj({{"ids", [&] { j::Array a; a.emplace_back(groups[static_cast<std::size_t>(i % 2)].str()); return j::Value(std::move(a)); }()}})).ok);
                JAGE_CHECK(f.app->frame(0.016f));
            }));
        }
        return report("select(50k)", std::move(v));
    }));

    // Case-insensitive search keeping parents visible across 50k entities
    JAGE_CHECK(jage::test::timing_bound("editor.shell hierarchy 50k search", jage::test::Bound::Below, 16.0, "ms", [&] {
        std::vector<double> v;
        for (const char* q : {"prop_499_9_8", "islandzone_250", ""}) {
            v.push_back(ms_of([&] {
                jage::ui::Element* sf = f.doc().root().find("hierarchy-search");
                sf->set_text(q);
                if (sf->on_text_changed) sf->on_text_changed(*sf);
                JAGE_CHECK(f.app->frame(0.016f));
            }));
        }
        return report("search(50k)", std::move(v));
    }));
}

// Post-processing volume profile editor: full effect coverage, Inspector & inline Volume card, ValueChange undo/redo, live viewport rebind and CLI twins.
JAGE_TEST(shell, volume_profile_inspector_edits_effects_undo_inline_and_live_rebinds) {
    JAGE_CHECK(ed::find_editor_command("volume.effects") != nullptr && ed::channel_class("volume.effects") == ed::ChannelClass::Open);
    for (const char* tool : {"volume.get", "volume.inspect", "volume.effect.add", "volume.effect.remove", "volume.set"}) {
        JAGE_CHECK(ed::find_editor_command(tool) != nullptr);
        JAGE_CHECK(ed::channel_class(tool) == ed::ChannelClass::Checked);
    }
    ShellFixture f("vol-editor");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    // 1. volume.effects covers every effect and parameter/curve emitted by VolumeProfile::to_json()
    {
        const ed::CommandResult effs = f.s.run("volume.effects");
        JAGE_CHECK(effs.ok && effs.value.find("effects") != nullptr && effs.value.find("effects")->type() == j::Type::Array);
        std::map<std::string, std::set<std::string>> covered;
        if (effs.ok && effs.value.find("effects") != nullptr && effs.value.find("effects")->type() == j::Type::Array) {
            for (const j::Value& e : effs.value.find("effects")->as_array()) {
                const std::string ename = e.find("name") != nullptr ? e.find("name")->as_string() : std::string();
                if (const j::Value* ps = e.find("params"); ps != nullptr && ps->type() == j::Type::Array)
                    for (const j::Value& pv : ps->as_array())
                        if (const j::Value* pn = pv.find("name"); pn != nullptr) covered[ename].insert(pn->as_string());
                if (const j::Value* cs = e.find("curves"); cs != nullptr && cs->type() == j::Type::Array)
                    for (const j::Value& cv : cs->as_array())
                        if (const j::Value* cn = cv.find("name"); cn != nullptr) covered[ename].insert(cn->as_string());
            }
        }
        jage::renderer::VolumeProfile full;
        const j::Value full_json = full.to_json();
        const j::Value* full_effects = full_json.find("effects");
        JAGE_CHECK(full_effects != nullptr && full_effects->type() == j::Type::Object);
        std::size_t missing = 0;
        if (full_effects != nullptr && full_effects->type() == j::Type::Object) {
            for (const auto& [ename, eval] : full_effects->as_object()) {
                if (!covered.contains(ename)) { std::printf("    missing effect %s\n", ename.c_str()); ++missing; continue; }
                if (eval.type() == j::Type::Object) {
                    for (const auto& [pname, _] : eval.as_object()) {
                        if (!covered[ename].contains(pname)) { std::printf("    missing param %s.%s\n", ename.c_str(), pname.c_str()); ++missing; }
                    }
                }
            }
        }
        JAGE_CHECK(missing == 0 && covered.size() == 21);
    }

    // 2. Create a volume profile and inspect it in the Inspector
    JAGE_CHECK(p::create_directories(p::join(f.root, "assets/volumes")));
    JAGE_CHECK(p::write_text(p::join(f.root, "assets/volumes/mood.volume.json"),
                             R"({"format":"jage-volume-profile","version":1,"name":"Mood","effects":{"Tonemapping":{"mode":{"value":1,"override":true}}}})" "\n"));
    JAGE_CHECK(f.s.run("asset.scan").ok);
    const auto vrec = f.s.assets()->find_path("volumes/mood.volume.json");
    JAGE_CHECK(vrec != nullptr);
    if (vrec == nullptr) return;
    JAGE_CHECK(f.s.run("volume.inspect", obj({{"path", j::Value("volumes/mood.volume.json")}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    JAGE_CHECK(f.doc().root().find("inspector-volume-name") != nullptr);
    JAGE_CHECK(f.doc().root().find("volume-add-effect") != nullptr);
    JAGE_CHECK(f.doc().root().find("volume-effect-Tonemapping") != nullptr);
    JAGE_CHECK(f.doc().root().find("volume-value-Tonemapping-mode") != nullptr);

    // 3. Add Bloom, Vignette, ColorCurves and ScreenSpaceLensFlare; verify Inspector widgets and typed edits
    JAGE_CHECK(f.s.run("volume.effect.add", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("Bloom")}})).ok);
    JAGE_CHECK(f.s.run("volume.effect.add", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("Vignette")}})).ok);
    JAGE_CHECK(f.s.run("volume.effect.add", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("ColorCurves")}})).ok);
    JAGE_CHECK(f.s.run("volume.effect.add", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("ScreenSpaceLensFlare")}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    JAGE_CHECK(f.doc().root().find("volume-effect-Bloom") != nullptr);
    JAGE_CHECK(f.doc().root().find("volume-effect-Vignette") != nullptr);
    JAGE_CHECK(f.doc().root().find("volume-effect-ColorCurves") != nullptr);
    JAGE_CHECK(f.doc().root().find("volume-override-Vignette-intensity") != nullptr);
    JAGE_CHECK(f.doc().root().find("volume-value-Vignette-intensity") != nullptr);
    JAGE_CHECK(f.doc().root().find("volume-value-Bloom-tint") != nullptr);
    JAGE_CHECK(f.doc().root().find("volume-effect-all-Vignette") != nullptr);
    JAGE_CHECK(f.doc().root().find("volume-effect-none-Vignette") != nullptr);
    JAGE_CHECK(f.doc().root().find("volume-effect-remove-Bloom") != nullptr);

    // Enum by name and int (including non-contiguous LensFlareResolution 1/2/4/8), color, curve keys and merge drag undo
    JAGE_CHECK(f.s.run("volume.set", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("Tonemapping")}, {"param", j::Value("mode")}, {"value", j::Value("ACES")}})).ok);
    JAGE_CHECK(f.s.run("volume.set", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("ScreenSpaceLensFlare")}, {"param", j::Value("resolution")}, {"value", j::Value("Eighth")}})).ok);
    JAGE_CHECK(f.s.run("volume.set", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("Bloom")}, {"param", j::Value("tint")}, {"value", j::Value(j::Array{j::Value(1.5), j::Value(0.8), j::Value(0.4), j::Value(1.0)})}})).ok);
    JAGE_CHECK(f.s.run("volume.set", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("ColorCurves")}, {"param", j::Value("master")}, {"override", j::Value(true)}, {"value", j::Value(j::Array{j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(1.0), j::Value(1.0)}), j::Value(j::Array{j::Value(0.5), j::Value(0.65), j::Value(1.0), j::Value(1.0)}), j::Value(j::Array{j::Value(1.0), j::Value(1.0), j::Value(1.0), j::Value(1.0)})})}})).ok);
    // Slider drag with merge=true collapses into one undo step
    JAGE_CHECK(f.s.run("volume.set", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("Vignette")}, {"param", j::Value("intensity")}, {"value", j::Value(0.2)}, {"merge", j::Value(false)}})).ok);
    JAGE_CHECK(f.s.run("volume.set", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("Vignette")}, {"param", j::Value("intensity")}, {"value", j::Value(0.35)}, {"merge", j::Value(true)}})).ok);
    JAGE_CHECK(f.s.run("volume.set", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("Vignette")}, {"param", j::Value("intensity")}, {"value", j::Value(0.5)}, {"merge", j::Value(true)}})).ok);
    // Parse file via renderer VolumeProfile::from_json to verify 100% compatibility
    const auto read_profile = [&]() {
        jage::renderer::VolumeProfile out;
        std::string text, error;
        j::Value doc;
        j::ParseError pe;
        JAGE_CHECK(p::read_text(p::join(f.root, "assets/volumes/mood.volume.json"), text));
        JAGE_CHECK(j::parse(text, doc, pe) && out.from_json(doc, error));
        return out;
    };
    {
        const jage::renderer::VolumeProfile vp = read_profile();
        JAGE_CHECK(vp.settings.tonemapping.mode.value == jage::renderer::TonemappingMode::ACES && vp.settings.tonemapping.mode.override);
        JAGE_CHECK(vp.settings.lens_flare.resolution.value == jage::renderer::LensFlareResolution::Eighth && vp.settings.lens_flare.resolution.override);
        JAGE_CHECK(std::fabs(vp.settings.vignette.intensity.value - 0.5f) < 1e-4f && vp.settings.vignette.intensity.override);
        JAGE_CHECK(vp.settings.color_curves.master.override && vp.settings.color_curves.master.keys.size() == 3);
    }
    // External sibling edit on Bloom survives undo of the merged Vignette drag (ValueChange partial undo)
    {
        std::string text;
        j::Value doc;
        j::ParseError pe;
        JAGE_CHECK(p::read_text(p::join(f.root, "assets/volumes/mood.volume.json"), text) && j::parse(text, doc, pe));
        if (j::Value* ef = doc.find("effects"); ef != nullptr) { if (j::Value* bl = ef->find("Bloom"); bl != nullptr) bl->set("threshold", obj({{"value", j::Value(1.75)}, {"override", j::Value(true)}})); }
        JAGE_CHECK(p::write_text(p::join(f.root, "assets/volumes/mood.volume.json"), j::write(doc) + "\n"));
    }
    JAGE_CHECK(f.s.run("edit.undo").ok);
    {
        const jage::renderer::VolumeProfile vp = read_profile();
        JAGE_CHECK(std::fabs(vp.settings.vignette.intensity.value - 0.0f) < 1e-4f);
        JAGE_CHECK(std::fabs(vp.settings.bloom.threshold.value - 1.75f) < 1e-4f && vp.settings.bloom.threshold.override);
    }
    JAGE_CHECK(f.s.run("edit.redo").ok);
    {
        const jage::renderer::VolumeProfile vp = read_profile();
        JAGE_CHECK(std::fabs(vp.settings.vignette.intensity.value - 0.5f) < 1e-4f);
        JAGE_CHECK(std::fabs(vp.settings.bloom.threshold.value - 1.75f) < 1e-4f);
    }

    // 4. All/None override toggles and effect remove + undo
    JAGE_CHECK(f.s.run("volume.set", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("Vignette")}, {"all_overrides", j::Value(true)}})).ok);
    {
        const jage::renderer::VolumeProfile vp = read_profile();
        JAGE_CHECK(vp.settings.vignette.color.override && vp.settings.vignette.smoothness.override && vp.settings.vignette.rounded.override);
    }
    JAGE_CHECK(f.s.run("volume.set", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("Vignette")}, {"all_overrides", j::Value(false)}})).ok);
    {
        const jage::renderer::VolumeProfile vp = read_profile();
        JAGE_CHECK(!vp.settings.vignette.color.override && !vp.settings.vignette.intensity.override && !vp.settings.vignette.rounded.override);
    }
    JAGE_CHECK(f.s.run("volume.effect.remove", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("Bloom")}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.doc().root().find("volume-effect-Bloom") == nullptr);
    JAGE_CHECK(f.s.run("edit.undo").ok && f.app->frame(0.016f) && f.doc().root().find("volume-effect-Bloom") != nullptr);

    // 5. Entity with Volume component shows collapsible inline Volume Profile card and live-rebinds viewport on volume.set
    const ed::CommandResult ve = f.s.run("entity.create", obj({{"name", j::Value("PostVol")}}));
    JAGE_CHECK(ve.ok && ve.value.find("created") != nullptr);
    if (ve.ok && ve.value.find("created") != nullptr) {
        const std::string vid = ve.value.find("created")->as_string();
        JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(vid)}, {"type", j::Value("Transform")}})).ok);
        JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(vid)}, {"type", j::Value("Volume")}, {"value", obj({{"global", j::Value(true)}, {"profile", j::Value(vrec->id.str())}})}})).ok);
        JAGE_CHECK(f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(vid)})}, {"primary", j::Value(vid)}})).ok);
        JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
        jage::ui::Element* fold = f.doc().root().find("volume-profile-fold");
        JAGE_CHECK(fold != nullptr && f.doc().root().find("inline-volume-add-effect") == nullptr);
        if (fold != nullptr) {
            if (fold->on_click) fold->on_click(*fold);
            JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
            JAGE_CHECK(f.doc().root().find("inline-volume-add-effect") != nullptr);
            JAGE_CHECK(f.doc().root().find("inline-volume-effect-Tonemapping") != nullptr);
        }
        // Live viewport rebind: rendering with post=true brightens after ColorAdjustments.postExposure=4 and reverts on edit.undo
        if (jage::test::require_native_backend("the live volume viewport rebind")) {
            JAGE_CHECK(f.s.run("view.exposure", obj({{"post", j::Value("on")}})).ok);
            const auto mean_luma = [&](const char* png_name) {
                const std::string out_png = p::join(f.root, png_name);
                const ed::CommandResult rr = f.s.run("viewport.render", obj({{"width", j::Value(128)}, {"height", j::Value(96)}, {"out", j::Value(out_png)}}));
                JAGE_CHECK(rr.ok);
                std::vector<std::uint8_t> bytes;
                jage::assets::Image img;
                std::string err;
                if (!rr.ok || !p::read_file(out_png, bytes) || !jage::assets::decode_image(bytes, img, err) || img.pixels.empty()) return -1.0;
                double sum = 0.0;
                const std::size_t px = static_cast<std::size_t>(img.width) * img.height;
                for (std::size_t i = 0; i < px; ++i) sum += 0.2126 * img.pixels[i * 4] + 0.7152 * img.pixels[i * 4 + 1] + 0.0722 * img.pixels[i * 4 + 2];
                return sum / static_cast<double>(px);
            };
            const double luma_before = mean_luma("vol-before.png");
            JAGE_CHECK(f.s.run("volume.effect.add", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("ColorAdjustments")}})).ok);
            JAGE_CHECK(f.s.run("volume.set", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("ColorAdjustments")}, {"param", j::Value("postExposure")}, {"value", j::Value(4.0)}})).ok);
            const double luma_bright = mean_luma("vol-bright.png");
            JAGE_CHECK(f.s.run("edit.undo").ok);
            const double luma_reverted = mean_luma("vol-reverted.png");
            std::printf("    live volume viewport luma: before=%.2f bright=%.2f reverted=%.2f\n", luma_before, luma_bright, luma_reverted);
            JAGE_CHECK(luma_before >= 0.0 && luma_bright > luma_before + 15.0 && std::fabs(luma_reverted - luma_before) < 2.0);
        }
    }

    // 6. Validation and CLI twin
    JAGE_CHECK(!f.s.run("volume.effect.add", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("NoSuchEffect")}})).ok);
    JAGE_CHECK(!f.s.run("volume.set", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("Vignette")}, {"param", j::Value("nope")}, {"value", j::Value(1.0)}})).ok);
    JAGE_CHECK(!f.s.run("volume.set", obj({{"path", j::Value("volumes/mood.volume.json")}, {"effect", j::Value("Tonemapping")}, {"param", j::Value("mode")}, {"value", j::Value("NoSuchMode")}})).ok);
    JAGE_CHECK(!f.s.run("volume.get", obj({{"path", j::Value("../escape.volume.json")}})).ok);
    JAGE_CHECK(!f.s.run("volume.inspect", obj({{"path", j::Value("materials/notavol.material.json")}})).ok);
    {
        p::ProcessResult r;
        const std::array<std::string_view, 8> args{"edit", "volume.effect.add", "--project", f.root, "path=volumes/mood.volume.json", "effect=WhiteBalance", "--scene", "main"};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, r) && r.exit_code == 0);
        const std::array<std::string_view, 8> args2{"edit", "volume.set", "--project", f.root, "path=volumes/mood.volume.json", "effect=WhiteBalance", "param=temperature", "value=25"};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args2, r) && r.exit_code == 0);
        const jage::renderer::VolumeProfile vp = read_profile();
        JAGE_CHECK(std::fabs(vp.settings.white_balance.temperature.value - 25.0f) < 1e-4f && vp.settings.white_balance.temperature.override);
    }
}

#if defined(__APPLE__)
namespace {
// Each key goes through the window view's own key methods with the layout named, so a test sees what a person's keyboard sends.
struct LayoutKeys {
    ShellFixture& f;
    explicit LayoutKeys(ShellFixture& fixture) : f(fixture) {}
    ~LayoutKeys() { (void)use(""); }
    LayoutKeys(const LayoutKeys&) = delete;
    LayoutKeys& operator=(const LayoutKeys&) = delete;
    bool use(const char* layout) {
        const bool ok = p::backend::macos_use_keyboard_layout(layout);
        return pass() && ok;
    }
    bool pass() {
        std::vector<p::Event> events;
        (void)p::poll_events(events);
        for (p::Event e : events) { if (e.type == p::EventType::KeyDown || e.type == p::EventType::KeyUp || e.type == p::EventType::Text) e.window = f.app->main_window().window; f.app->handle_event(e); }
        return f.app->frame(0.016f);
    }
    void down(std::uint16_t code, const p::Modifiers& mods = {}) { p::backend::macos_deliver_key(f.app->main_window().window, code, mods, true); JAGE_CHECK(pass()); }
    void up(std::uint16_t code, const p::Modifiers& mods = {}) { p::backend::macos_deliver_key(f.app->main_window().window, code, mods, false); JAGE_CHECK(pass()); }
    void tap(std::uint16_t code, const p::Modifiers& mods = {}) { down(code, mods); up(code, mods); }
};
constexpr p::Modifiers kCmd{false, false, false, true}, kCmdShift{true, false, false, true}, kCtrl{false, true, false, false}, kCtrlShift{true, true, false, false};
constexpr const char *kGerman = "com.apple.keylayout.German", *kFrench = "com.apple.keylayout.French", *kUs = "com.apple.keylayout.US";
}  // namespace

// Bug: on a German keyboard Cmd+Z came as Cmd+Y and did nothing. Shortcuts and a field's edit chords go by the printed letter, the fly keys by the place.
JAGE_TEST(shell, shortcuts_go_by_the_printed_letter_and_the_fly_keys_by_the_place) {
    ShellFixture f("layouts");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    LayoutKeys keys(f);
    const auto named = [&](std::string_view name) { return f.s.active()->doc->find(f.s.primary())->name == name; };
    JAGE_CHECK(f.s.run("entity.rename", obj({{"id", j::Value(f.s.primary().str())}, {"name", j::Value("Renamed")}})).ok);
    // the key right of T prints Z on a German keyboard, the one left of X prints Y
    JAGE_CHECK(keys.use(kGerman));
    keys.tap(0x06, kCmd);
    JAGE_CHECK(named("Renamed"));
    keys.tap(0x10, kCmd);
    JAGE_CHECK(named("Hero"));
    keys.tap(0x10, kCmdShift);
    JAGE_CHECK(named("Renamed"));
    keys.tap(0x10, kCtrl);
    JAGE_CHECK(named("Hero"));
    keys.tap(0x10, kCtrlShift);
    JAGE_CHECK(named("Renamed"));
    // the layout switched while the editor runs holds at the next key
    JAGE_CHECK(keys.use(kUs));
    keys.tap(0x06, kCmd);
    JAGE_CHECK(named("Hero"));
    JAGE_CHECK(keys.use(kGerman));
    // a field's own undo and redo, and select all where a French keyboard prints A
    jage::ui::Element* x = click_and_type(f, "12");
    if (x == nullptr) { JAGE_CHECK(false); return; }
    keys.tap(0x10, kCmd);
    JAGE_CHECK(x->text() == "0");
    keys.tap(0x10, kCmdShift);
    JAGE_CHECK(x->text() == "12");
    keys.tap(0x10, kCmd);
    keys.tap(0x06, kCmd);  // the key that prints Y redoes
    JAGE_CHECK(x->text() == "12");
    JAGE_CHECK(keys.use(kFrench));
    x = f.doc().focused();  // the labels follow the layout: the window was built again around the open field
    JAGE_CHECK(x != nullptr && x->text() == "12");
    if (x == nullptr) return;
    x->set_selection(2, 2);
    keys.tap(0x0C, kCmd);
    JAGE_CHECK(std::min(x->caret(), x->selection_anchor()) == 0 && std::max(x->caret(), x->selection_anchor()) == 2);
    f.doc().focus(nullptr);
    // flying on a French keyboard: the W place, which prints Z there, goes forward, and the A place left
    ed::FlyKeys& fly = ed::scene_view(f.s).fly;
    fly.active = true;
    keys.down(0x0D);
    keys.down(0x00);
    JAGE_CHECK(fly.forward && fly.left && !fly.up && !fly.down);
    keys.up(0x0D);
    keys.up(0x00);
    JAGE_CHECK(!fly.forward && !fly.left);
    fly = ed::FlyKeys{};
}

// Every shortcut has one key on each layout, no key runs two, and the menu names the key that is printed there.
JAGE_TEST(shell, every_shortcut_has_its_one_key_on_german_french_and_us_keyboards) {
    ShellFixture f("shortcut-keys");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    std::vector<std::pair<std::string, std::string>> all;
    for (const ed::EditorCommand& c : ed::editor_commands()) if (!c.shortcut.empty()) all.emplace_back(c.name, c.shortcut);
    for (const ed::PanelInfo& i : ed::panel_infos()) if (!i.shortcut.empty()) all.emplace_back(i.id, i.shortcut);
    LayoutKeys keys(f);
    for (const char* layout : {kGerman, kFrench, kUs}) {
        JAGE_CHECK(keys.use(layout));
        std::map<std::string, std::string> taken;
        std::size_t wrong = 0;
        for (const auto& [name, text] : all) {
            ed::Shortcut wanted;
            JAGE_CHECK(ed::parse_shortcut(text, wanted));
            std::vector<std::string> labels;
            for (std::uint16_t code = 0; code < 0x80; ++code) {
                p::backend::macos_deliver_key(0, code, p::Modifiers{wanted.shift, false, wanted.alt, wanted.ctrl}, true);
                std::vector<p::Event> events;
                (void)p::poll_events(events);
                for (const p::Event& e : events) {
                    ed::Shortcut pressed;
                    if (e.type != p::EventType::KeyDown || !jage::ui::shortcut_of(e, pressed) || !(pressed == wanted)) continue;
                    labels.push_back(p::key_label(e.key));
                    const auto [at, fresh] = taken.emplace(std::to_string(code) + ed::shortcut_text(wanted, true), name);
                    if (!fresh) { ++wrong; std::printf("    %s: %s and %s share %s\n", layout, at->second.c_str(), name.c_str(), text.c_str()); }
                }
            }
            const std::string label = ed::shortcut_label(text);
            const bool letter = wanted.key.size() == 1 && std::isdigit(static_cast<unsigned char>(wanted.key[0])) == 0;  // a French digit key prints its sign first
            if (labels.size() != 1 || (letter && !label.ends_with(labels[0]))) { ++wrong; std::printf("    %s: %s has %zu keys for %s, the menu says %s\n", layout, name.c_str(), labels.size(), text.c_str(), label.c_str()); }
        }
        std::printf("    %s: %zu shortcuts, %zu wrong\n", layout, all.size(), wrong);
        JAGE_CHECK(wrong == 0);
    }
}

// A Mac keyboard's delete key is Backspace: alone or with Command it deletes the selection, never while a field is typed in, and undo brings all back.
JAGE_TEST(shell, backspace_deletes_the_selection_on_macos_and_undo_brings_it_back) {
    ShellFixture f("backspace");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    LayoutKeys keys(f);
    JAGE_CHECK(keys.use(kGerman));
    const jage::scene::LocalId parent = f.s.primary();
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Child")}, {"parent", j::Value(parent.str())}})).ok);
    const jage::scene::LocalId child = f.s.primary();
    JAGE_CHECK(f.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(parent.str())})}})).ok);
    const auto there = [&] { return f.s.active()->doc->find(parent) != nullptr && f.s.active()->doc->find(child) != nullptr; };
    const auto gone = [&] { return f.s.active()->doc->find(parent) == nullptr && f.s.active()->doc->find(child) == nullptr; };
    const std::uint64_t whole = f.s.active()->doc->content_hash();
    for (const p::Modifiers& mods : {p::Modifiers{}, kCmd}) {
        f.doc().focus(nullptr);
        keys.tap(0x33, mods);
        JAGE_CHECK(gone());
        keys.tap(0x10, kCmd);
        JAGE_CHECK(there() && f.s.active()->doc->content_hash() == whole && f.s.primary() == parent && f.s.selection().size() == 1);
    }
    for (const jage::ui::MenuItem& m : ed::menu_items(f.s, f.app->layout(), "Edit", {})) if (m.name == "entity.delete") JAGE_CHECK(m.shortcut == "Backspace");
    // in a field Backspace is the field's, with Command too, and with nothing left to delete
    jage::ui::Element* x = click_and_type(f, "12");
    if (x == nullptr) { JAGE_CHECK(false); return; }
    keys.tap(0x33);
    JAGE_CHECK(x->text() == "1" && there());
    for (int i = 0; i < 3; ++i) keys.tap(0x33, kCmd);
    for (int i = 0; i < 3; ++i) keys.tap(0x33);
    JAGE_CHECK(there());
}
#endif

// An undo or redo with nothing to take back says so in the Scene view and in the status line.
JAGE_TEST(shell, an_undo_that_does_nothing_says_why) {
    ShellFixture f("unmoved");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto line = [&] {
        const jage::ui::Element* e = f.doc().root().find("viewport-unmoved");
        return e == nullptr || e->box().world.width <= 0 ? std::string() : e->text();
    };
    f.app->handle_event(key_event(p::Key::Z, true, true));
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f) && line() == "Redo did nothing: nothing to redo");
    for (std::size_t steps = f.s.active()->undo->undo_count() + 1; steps > 0; --steps) f.app->handle_event(key_event(p::Key::Z, true));
    JAGE_CHECK(f.s.active()->undo->undo_count() == 0 && f.app->frame(0.016f) && f.app->frame(0.016f) && line() == "Undo did nothing: nothing to undo");
    const jage::ui::Element* status = f.doc().root().find("status-text");
    JAGE_CHECK(status != nullptr && status->text().find("nothing to undo") != std::string::npos);
    if (line().empty() || status == nullptr) std::printf("    line '%s', status '%s'\n", line().c_str(), status != nullptr ? status->text().c_str() : "");
    for (int i = 0; i < 100; ++i) JAGE_CHECK(f.app->frame(0.1f));
    JAGE_CHECK(line().empty());
}

namespace {
// a press and a release on the middle of a named element
void press(ShellFixture& f, const char* name) {
    const jage::ui::Rect r = f.rect(name);
    p::Event e;
    e.button = p::MouseButton::Left;
    e.x = r.x + r.width / 2;
    e.y = r.y + r.height / 2;
    for (const p::EventType type : {p::EventType::MouseDown, p::EventType::MouseUp}) { e.type = type; f.app->handle_event(e); }
}
std::vector<jage::ui::Element*> axis_fields(ShellFixture& f, const char* row) {
    std::vector<jage::ui::Element*> out;
    if (jage::ui::Element* r = f.doc().root().find(row)) r->visit([&](jage::ui::Element& e) { if (e.has_class("jage-axis__value")) out.push_back(&e); });
    return out;
}
}  // namespace

// Bug: Center did nothing with one object selected and took the mean of the origins, not the middle of what is seen.
JAGE_TEST(shell, center_stands_in_the_middle_of_what_is_drawn_and_edits_turn_about_it) {
    ShellFixture f("center");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto vec = [](double x, double y, double z) { return j::Value(j::Array{j::Value(x), j::Value(y), j::Value(z)}); };
    JAGE_CHECK(f.s.run("csg.combine.create", obj({{"position", vec(1, 0, 0)}})).ok);
    const jage::scene::LocalId body = f.s.primary();
    JAGE_CHECK(f.s.run("csg.brush.create", obj({{"parent", j::Value(body.str())}, {"shape", j::Value("Box")}, {"size", vec(1, 1, 1)}})).ok);
    const jage::scene::LocalId brush = f.s.active()->doc->find(body)->children.front();
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(brush.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec(3, 1, 0)}})).ok);
    f.s.select({body}, body);
    f.s.tool = "move";
    ed::SceneView& view = ed::scene_view(f.s);
    std::string error;
    if (!view.render_now(error)) { std::printf("    no picture, checked nothing: %s\n", error.c_str()); return; }
    JAGE_CHECK(f.app->frame(0.016f));
    const auto stands = [&](float x, float y, float z) {
        const ed::GizmoFrame g = ed::gizmo_frame(f.s, 800, 600);
        const bool ok = g.valid && std::fabs(g.origin[0] - x) < 0.02f && std::fabs(g.origin[1] - y) < 0.02f && std::fabs(g.origin[2] - z) < 0.02f;
        if (!ok) std::printf("    the handle stands at %.3f %.3f %.3f\n", static_cast<double>(g.origin[0]), static_cast<double>(g.origin[1]), static_cast<double>(g.origin[2]));
        return ok;
    };
    const auto at = [&](std::size_t i) { return f.s.active()->doc->find(body)->components.at("Transform").find("position")->as_array()[i].as_double(); };
    JAGE_CHECK(!f.s.pivot_center && stands(1, 0, 0));
    press(f, "tool-pivot");
    JAGE_CHECK(f.s.pivot_center && stands(4, 1, 0));
    JAGE_CHECK(f.app->frame(0.016f) && f.doc().root().find("tool-pivot")->text() == "Center");
    // half a turn about the middle carries the origin to the other side, as one step
    const std::size_t steps = f.s.active()->undo->undo_count();
    JAGE_CHECK(f.s.run("transform.rotate", obj({{"y", j::Value(180.0)}})).ok && f.s.active()->undo->undo_count() == steps + 1);
    JAGE_CHECK(std::fabs(at(0) - 7) < 0.01 && std::fabs(at(1)) < 0.01 && std::fabs(at(2)) < 0.01 && view.render_now(error) && stands(4, 1, 0));
    JAGE_CHECK(f.s.run("edit.undo").ok && at(0) == 1);
    JAGE_CHECK(f.s.run("transform.scale", obj({{"x", j::Value(2.0)}, {"y", j::Value(2.0)}, {"z", j::Value(2.0)}})).ok && std::fabs(at(0) + 2) < 0.01 && std::fabs(at(1) + 1) < 0.01);
    JAGE_CHECK(f.s.run("edit.undo").ok && view.render_now(error));
    // while a drag turns it the handle stays where it was grabbed
    f.s.tool = "rotate";
    for (const double x : {430.0, 470.0}) {
        JAGE_CHECK(f.s.run("gizmo.drag", obj({{"handle", j::Value("rotate-view")}, {"x0", j::Value(400.0)}, {"y0", j::Value(200.0)}, {"x", j::Value(x)}, {"y", j::Value(230.0)}, {"width", j::Value(800.0)}, {"height", j::Value(600.0)}})).ok);
        const ed::GizmoFrame g = ed::gizmo_frame(f.s, 800, 600, true);
        JAGE_CHECK(std::fabs(g.origin[0] - 4) < 0.02f && std::fabs(g.origin[1] - 1) < 0.02f);
    }
    JAGE_CHECK(f.s.run("edit.undo").ok && at(0) == 1);
    // an object that draws nothing: its origin; the choice is kept with the preferences
    const jage::scene::LocalId hero = f.s.active()->doc->roots().back() == body ? f.s.active()->doc->roots()[f.s.active()->doc->roots().size() - 2] : f.s.active()->doc->roots().back();
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(hero.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec(0, 0, 5)}})).ok);
    f.s.select({hero}, hero);
    JAGE_CHECK(stands(0, 0, 5) && f.s.save_preferences(error));
    f.s.pivot_center = false;
    JAGE_CHECK(f.s.load_preferences() && f.s.pivot_center);
    // Local takes the axes of the newest selected one, for one and for several; Global the world's
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(hero.str())}, {"type", j::Value("Transform")}, {"field", j::Value("rotation")}, {"value", j::Value(j::Array{j::Value(0.0), j::Value(0.70710678), j::Value(0.0), j::Value(0.70710678)})}})).ok);
    f.s.tool = "move";
    JAGE_CHECK(f.s.run("view.space", obj({{"mode", j::Value("global")}})).ok && ed::gizmo_frame(f.s, 800, 600).axes[0][0] == 1);
    press(f, "tool-space");
    JAGE_CHECK(f.s.space_local && ed::gizmo_frame(f.s, 800, 600).axes[0][2] < -0.99f);
    f.s.select({body, hero}, hero);
    JAGE_CHECK(ed::gizmo_frame(f.s, 800, 600).axes[0][2] < -0.99f);
    f.s.select({body, hero}, body);
    JAGE_CHECK(ed::gizmo_frame(f.s, 800, 600).axes[0][0] > 0.99f);
}

// Bug: the Transform's numbers flickered: each build showed every digit for a frame, then the fitted text.
JAGE_TEST(shell, transform_numbers_are_calm_and_show_every_digit_while_edited) {
    ShellFixture f("calm");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::string hero = f.s.primary().str();
    const auto set = [&](const char* field, j::Array v) { JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(hero)}, {"type", j::Value("Transform")}, {"field", j::Value(field)}, {"value", j::Value(std::move(v))}})).ok && f.app->frame(0.016f)); };
    const auto row = [&](const char* name) { std::string out; for (const jage::ui::Element* e : axis_fields(f, name)) out += (out.empty() ? "" : " ") + std::string(e->text()); return out; };
    set("position", {j::Value(8.3999996), j::Value(0.30000001192092896), j::Value(-0.0)});
    std::printf("    position %s\n", row("field-Transform-position").c_str());
    JAGE_CHECK(row("field-Transform-position") == "8.4 0.3 0");
    if (axis_fields(f, "field-Transform-position").size() != 3) { JAGE_CHECK(false); return; }
    // the picture after a build shows what the one before it showed
    set("position", {j::Value(-14000.123), j::Value(-9000.4567), j::Value(123.45678)});
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    const std::string calm = row("field-Transform-position"), saved = j::write(f.s.active()->doc->find(f.s.primary())->components.at("Transform"));
    JAGE_CHECK(axis_fields(f, "field-Transform-position")[0]->attribute("tooltip") == "-14000.123");
    int jumps = 0;
    for (int i = 0; i < 6; ++i) { if (i % 2 == 0) f.s.touch("change"); JAGE_CHECK(f.app->frame(0.016f)); jumps += row("field-Transform-position") != calm ? 1 : 0; }
    std::printf("    %s: %d of 6 frames show other digits\n", calm.c_str(), jumps);
    JAGE_CHECK(jumps == 0 && j::write(f.s.active()->doc->find(f.s.primary())->components.at("Transform")) == saved);
    // the open field holds every digit, and leaving it as it is writes nothing
    const std::size_t steps = f.s.active()->undo->undo_count();
    press(f, "hierarchy-search");
    jage::ui::Element* x = axis_fields(f, "field-Transform-position")[0];
    f.doc().focus(x);
    JAGE_CHECK(x->text() == "-14000.123");
    f.doc().focus(nullptr);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f) && row("field-Transform-position") == calm && f.s.active()->undo->undo_count() == steps);
    // a turn about y goes on past 90 degrees in the same form
    for (const double yaw : {80.0, 90.0, 100.0, 170.0, 190.0}) {
        const double h = yaw * 3.14159265358979 / 360;
        set("rotation", {j::Value(0.0), j::Value(static_cast<double>(static_cast<float>(std::sin(h)))), j::Value(0.0), j::Value(static_cast<double>(static_cast<float>(std::cos(h))))});
        char want[32];
        (void)std::snprintf(want, sizeof want, "0 %.0f 0", yaw);
        if (row("field-Transform-rotation") != want) std::printf("    yaw %.0f shows %s\n", yaw, row("field-Transform-rotation").c_str());
        JAGE_CHECK(row("field-Transform-rotation") == want);
    }
}

// Bug: a client that kept calling commands which changed nothing had every panel built again, so wires and fields flickered.
JAGE_TEST(shell, commands_that_change_nothing_leave_every_panel_as_it_is) {
    ShellFixture f("noop");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const std::string hero = f.s.primary().str(), scene = f.s.active()->name;
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Shade")}})).ok);
    const std::string shade = f.s.primary().str();
    const j::Value hide = obj({{"ids", j::Value(j::Array{j::Value(shade)})}, {"on", j::Value(true)}}), pick = obj({{"ids", j::Value(j::Array{j::Value(hero)})}});
    JAGE_CHECK(f.s.run("view.hide", hide).ok && f.s.run("selection.set", pick).ok);
    const j::Value camera = f.s.run("view.camera").value;
    j::Object same;
    for (const char* key : {"x", "y", "z", "yaw", "pitch", "fov"}) same.emplace_back(key, *camera.find(key));
    const auto poll = [&] {
        JAGE_CHECK(f.s.run("scene.open", obj({{"name", j::Value(scene)}})).ok && f.s.run("view.hide", hide).ok && f.s.run("selection.set", pick).ok && f.s.run("view.camera", j::Value(same)).ok);
        JAGE_CHECK(f.s.run("view.pivot", obj({{"mode", j::Value("pivot")}})).ok && f.s.run("session.status").ok && f.s.run("world.status").ok);
    };
    for (int i = 0; i < 60; ++i) JAGE_CHECK(f.app->frame(0.05f));
    // the end of a job the opening began rebuilds the panels too, and is no answer to a poll
    f.s.finish_background();
    for (int i = 0; i < 5; ++i) JAGE_CHECK(f.app->frame(0.05f));
    std::vector<std::uint8_t> before, after;
    std::string error;
    const bool pictures = f.app->screenshot(before, error);
    std::string said;  // what asked for the rebuild, if anything did
    const auto heard = f.s.on_event;
    f.s.on_event = [&](std::string_view event, const j::Value& v) { said += " " + std::string(event); if (heard) heard(event, v); };
    const std::uint64_t version = f.s.version(), camera_moves = f.s.camera_revision();
    const std::size_t steps = f.s.active()->undo->undo_count();
    for (int i = 0; i < 60; ++i) { poll(); JAGE_CHECK(f.app->frame(0.016f)); }
    f.s.on_event = heard;
    if (!said.empty()) std::printf("    events:%s\n", said.c_str());
    std::printf("    60 polls: %llu rebuilds, %llu camera moves\n", static_cast<unsigned long long>(f.s.version() - version), static_cast<unsigned long long>(f.s.camera_revision() - camera_moves));
    JAGE_CHECK(f.s.version() == version && f.s.camera_revision() == camera_moves && f.s.active()->undo->undo_count() == steps);
    if (pictures) {
        JAGE_CHECK(f.app->screenshot(after, error) && after == before);
        // a build that is due shows no other picture either
        f.s.touch("change");
        JAGE_CHECK(f.app->frame(0.016f) && f.app->screenshot(after, error) && after == before);
    } else std::printf("    no pictures: %s\n", error.c_str());
    // a number half typed stays, with its caret
    jage::ui::Element* x = click_and_type(f, "12");
    JAGE_CHECK(x != nullptr);
    if (x == nullptr) return;
    for (int i = 0; i < 10; ++i) { poll(); JAGE_CHECK(f.app->frame(0.016f)); }
    JAGE_CHECK(f.doc().focused() == x && x->text() == "12" && x->caret() == 2);
    // in Play the object moved since: the same selection again shows its numbers of now
    f.doc().focus(nullptr);
    JAGE_CHECK(f.s.run("play.start").ok && f.app->frame(0.016f) && f.s.playing() && f.s.run("selection.set", pick).ok);
    const std::uint64_t playing = f.s.version();
    JAGE_CHECK(f.s.run("selection.set", pick).ok && f.s.version() > playing && f.s.run("play.stop").ok);
}

// Bug: a narrow field cut -14000.123 to -14, which reads as the value.
JAGE_TEST(shell, a_number_cut_to_its_field_says_so) {
    const std::string more = "\xE2\x80\xA6";
    int shown = 0, wrong = 0;
    for (const char* full : {"-14000.123", "14000.12", "16384.123", "0.000123456", "-0.5", "1234567", "-9000.4567", "1.5e-7", "100000", "12"})
        for (std::size_t chars = 1; chars <= 12; ++chars, ++shown) {
            const std::string text = ed::cut_number(full, chars);
            const std::size_t at = text.find(more);
            const std::size_t wide = at == std::string::npos ? text.size() : text.size() - 2;
            const bool whole = at == std::string::npos && std::strtod(text.c_str(), nullptr) == std::strtod(full, nullptr);
            const bool marked = at != std::string::npos && (text.find('e') != std::string::npos || at == 0 || std::string(full).find('.') <= at);
            if ((whole || marked) && wide <= chars) continue;
            std::printf("    %s in %zu shows %s\n", full, chars, text.c_str());
            ++wrong;
        }
    std::printf("    %d of %d texts are neither whole nor marked; -14000.123 in 8, 5 and 3: %s %s %s\n", wrong, shown, ed::cut_number("-14000.123", 8).c_str(), ed::cut_number("-14000.123", 5).c_str(), ed::cut_number("-14000.123", 3).c_str());
    JAGE_CHECK(wrong == 0 && ed::cut_number("-14000.123", 7) == "-14000" + more && ed::cut_number("-14000.123", 5) == "-1" + more + "e4" && ed::cut_number("-14000.123", 3) == more);
    // in the Inspector: the number no longer fits, says so, and the open field holds all of it
    ShellFixture f("cut");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(f.s.primary().str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", j::Value(j::Array{j::Value(-14000.123), j::Value(-9000.4567), j::Value(123.45678)})}})).ok);
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    jage::ui::Element* x = axis_fields(f, "field-Transform-position").front();
    x->set_inline_property("max-width", "44px");
    x->set_inline_property("min-width", "44px");
    JAGE_CHECK(f.app->frame(0.016f) && f.app->frame(0.016f));
    x = axis_fields(f, "field-Transform-position").front();
    std::printf("    %.0f points show %s\n", static_cast<double>(x->box().world.width), std::string(x->text()).c_str());
    JAGE_CHECK(x->text().find(more) != std::string::npos && x->attribute("tooltip") == "-14000.123");
    f.doc().focus(x);
    JAGE_CHECK(x->text() == "-14000.123");
}

// Annotations opens beside the Inspector, not as a column of its own; a place the person gave it stays.
JAGE_TEST(docking, annotations_opens_as_a_tab_beside_the_inspector) {
    ed::DockLayout l;
    JAGE_CHECK(l.reopen("annotations") && l.find_panel("annotations") == l.find_panel("inspector"));
    JAGE_CHECK(l.close("annotations") && l.dock("inspector", "hierarchy", ed::DockEdge::Center) && l.reopen("annotations") && l.find_panel("annotations") == l.find_panel("hierarchy"));
    JAGE_CHECK(l.close("annotations") && l.close("inspector") && l.reopen("annotations") && l.find_panel("annotations") != nullptr && l.find_panel("annotations")->tabs.size() == 1);
    JAGE_CHECK(l.dock("annotations", "viewport", ed::DockEdge::Center));
    ed::DockLayout back;
    JAGE_CHECK(back.from_json(l.to_json()) && back.reopen("annotations") && back.find_panel("annotations") == back.find_panel("viewport"));
}

namespace {
constexpr int kLeftButton = static_cast<int>(jage::ui::PointerButton::Left);
// A tab of window `of` pressed and dragged to a point in that window's coordinates, still held.
jage::ui::Element* pull_tab(ed::EditorApp& app, std::size_t of, const std::string& panel, float x, float y) {
    if (of >= app.windows().size()) return nullptr;
    jage::ui::Element* tab = app.windows()[of]->doc->root().find("tab-" + panel);
    if (tab == nullptr) return nullptr;
    const jage::ui::Rect r = tab->box().world;
    tab->on_pointer(*tab, jage::ui::PointerEventRef{"down", r.x + r.width / 2, r.y + r.height / 2, kLeftButton});
    tab->on_pointer(*tab, jage::ui::PointerEventRef{"move", x, y, kLeftButton});
    return tab;
}
bool drop_tab(ed::EditorApp& app, jage::ui::Element* tab, float x, float y) {
    if (tab == nullptr) return false;
    tab->on_pointer(*tab, jage::ui::PointerEventRef{"up", x, y, kLeftButton});
    return app.frame(0.016f);
}
bool drag_tab(ed::EditorApp& app, std::size_t of, const std::string& panel, float x, float y) { return drop_tab(app, pull_tab(app, of, panel, x, y), x, y); }
std::string group_of(ed::EditorApp& app, const char* panel) {
    std::string out;
    if (const ed::DockNode* n = app.layout().find_panel(panel))
        for (const std::string& t : n->tabs) out += (out.empty() ? "" : ",") + t;
    return out;
}
}  // namespace

// Bug: a drop beside a tab split the group (the bar lies within the top quarter), so no panel could be made a tab there.
JAGE_TEST(shell, a_tab_released_on_a_tab_bar_joins_that_group_at_the_pointer) {
    ShellFixture f("tab-bar");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    jage::ui::Rect at = f.rect("tab-inspector");
    const float bar_y = at.y + at.height / 2;
    jage::ui::Element* held = pull_tab(*f.app, 0, "console", at.x + at.width * 0.25f, bar_y);
    const jage::ui::Element* mark = f.doc().root().find("dock-drop-preview");
    JAGE_CHECK(held != nullptr && mark != nullptr && mark->has_class("jage-drop-preview--bar"));
    if (mark != nullptr) JAGE_CHECK(close_to(mark->box().world.x + mark->box().world.width / 2, at.x, 1) && close_to(mark->box().world.y, at.y, 3) && mark->box().world.width < 6);
    JAGE_CHECK(drop_tab(*f.app, held, at.x + at.width * 0.25f, bar_y) && group_of(*f.app, "inspector") == "console,inspector");
    JAGE_CHECK(f.doc().root().find("dock-drop-preview") == nullptr && f.doc().root().find("panel-console") != nullptr);
    at = f.rect("tab-inspector");
    JAGE_CHECK(drag_tab(*f.app, 0, "validation", at.x + at.width + 4, bar_y) && group_of(*f.app, "inspector") == "console,inspector,validation");
    // within the own group the same drag orders the tabs
    at = f.rect("tab-console");
    JAGE_CHECK(drag_tab(*f.app, 0, "validation", at.x + 2, bar_y) && group_of(*f.app, "inspector") == "validation,console,inspector");
    at = f.rect("tab-inspector");
    JAGE_CHECK(drag_tab(*f.app, 0, "validation", at.x + at.width + 4, bar_y) && group_of(*f.app, "inspector") == "console,inspector,validation");
    // away from the bar the edges dock as before
    const jage::ui::Rect view = f.rect("panel-viewport");
    held = pull_tab(*f.app, 0, "profiler", view.x + 4, view.y + view.height / 2);
    mark = f.doc().root().find("dock-drop-preview");
    JAGE_CHECK(mark != nullptr && mark->has_class("jage-drop-preview--edge"));
    JAGE_CHECK(drop_tab(*f.app, held, view.x + 4, view.y + view.height / 2) && group_of(*f.app, "profiler") == "profiler" && f.rect("panel-profiler").x < f.rect("panel-viewport").x);
}

// Bug: a floating window's tab could be dropped inside its own window only; over the main window it floated again.
JAGE_TEST(shell, a_tab_dragged_out_of_a_floating_window_docks_into_the_main_window) {
    ShellFixture f("float-dock");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto undock = [&f](const char* panel) { return f.s.run("window.undock", obj({{"panel", j::Value(panel)}})).ok && f.app->frame(0.016f); };
    // the floating windows stand beside the main one, which is at the desktop's corner
    const auto place = [&f](std::size_t window, std::int32_t x) { if (window < f.app->windows().size()) { f.app->windows()[window]->x = x; f.app->windows()[window]->y = 0; } };
    f.app->main_window().x = 0;
    f.app->main_window().y = 0;
    JAGE_CHECK(undock("inspector") && f.app->windows().size() == 2);
    place(1, 4000);
    const jage::ui::Rect project = f.rect("tab-assets");
    const float bar_x = project.x + 2 - 4000, bar_y = project.y + project.height / 2;
    jage::ui::Element* held = pull_tab(*f.app, 1, "inspector", bar_x, bar_y);
    const jage::ui::Element* mark = f.doc().root().find("dock-drop-preview");
    JAGE_CHECK(held != nullptr && mark != nullptr && mark->has_class("jage-drop-preview--bar"));
    JAGE_CHECK(f.app->windows().size() == 2 && f.app->windows()[1]->doc->root().find("dock-drop-preview") == nullptr);
    JAGE_CHECK(drop_tab(*f.app, held, bar_x, bar_y) && f.app->windows().size() == 1 && group_of(*f.app, "assets") == "inspector,assets,console,validation,profiler");
    // at an edge
    JAGE_CHECK(undock("console") && f.app->windows().size() == 2);
    place(1, 4000);
    const jage::ui::Rect view = f.rect("panel-viewport");
    JAGE_CHECK(drag_tab(*f.app, 1, "console", view.x + 4 - 4000, view.y + view.height / 2) && f.app->windows().size() == 1);
    JAGE_CHECK(group_of(*f.app, "console") == "console" && f.rect("panel-console").x < f.rect("panel-viewport").x);
    // of two floating windows the emptied one closes, the other keeps its content and its place
    JAGE_CHECK(undock("hierarchy") && undock("game") && f.app->windows().size() == 3);
    place(1, 4000);
    place(2, 6000);
    const jage::ui::Rect tab = f.rect("tab-assets");
    JAGE_CHECK(drag_tab(*f.app, 1, "hierarchy", tab.x + 2 - 4000, tab.y + tab.height / 2) && f.app->frame(0.016f) && f.app->windows().size() == 2);
    if (f.app->windows().size() != 2) return;
    const jage::ui::Element* game = f.app->windows()[1]->doc->root().find("tab-game");
    JAGE_CHECK(game != nullptr && f.app->windows()[1]->x == 6000 && f.app->layout().floating().size() == 1 && f.app->layout().floating()[0].x == 6000.0f);
    if (game == nullptr) return;
    // and from the main window into the floating one's bar
    const jage::ui::Rect there = game->box().world;
    JAGE_CHECK(drag_tab(*f.app, 0, "console", there.x + 2 + 6000, there.y + there.height / 2) && group_of(*f.app, "game") == "console,game");
}

JAGE_TEST(shell, window_dock_puts_a_panel_beside_another_by_command_and_by_asking) {
    ShellFixture f("dock-command");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto dock = [&f](const char* panel, const char* beside, const char* edge) {
        const bool done = f.s.run("window.dock", obj({{"panel", j::Value(panel)}, {"beside", j::Value(beside)}, {"edge", j::Value(edge)}})).ok;
        return f.app->frame(0.016f) && done;
    };
    JAGE_CHECK(dock("console", "inspector", "tab") && group_of(*f.app, "inspector") == "inspector,console");
    // a maximised panel would hide the one that docks beside another
    JAGE_CHECK(f.s.run("panel.maximise", obj({{"panel", j::Value("viewport")}})).ok && f.app->frame(0.016f) && f.app->layout().is_maximised());
    JAGE_CHECK(dock("profiler", "inspector", "tab") && !f.app->layout().is_maximised() && group_of(*f.app, "inspector") == "inspector,console,profiler");
    JAGE_CHECK(f.app->layout().close("profiler"));
    JAGE_CHECK(dock("console", "viewport", "left") && group_of(*f.app, "console") == "console" && f.rect("panel-console").x < f.rect("panel-viewport").x);
    JAGE_CHECK(!dock("console", "audio", "tab") && !dock("console", "inspector", "middle") && !dock("nope", "inspector", "tab") && !dock("console", "console", "tab"));
    // asked in the window: the panel, then the open one it joins
    const auto choose = [&f](const char* typed) {
        if (f.doc().root().find("picker-field") == nullptr) return false;
        f.doc().text_input(typed);
        p::Event enter;
        enter.type = p::EventType::KeyDown;
        enter.key = p::Key::Enter;
        f.app->handle_event(enter);
        return f.app->frame(0.016f) && f.app->frame(0.016f);
    };
    f.app->invoke("window.dock", j::Value(j::Object{}));
    JAGE_CHECK(f.app->frame(0.016f) && choose("profiler") && choose("inspector"));
    JAGE_CHECK(group_of(*f.app, "inspector") == "inspector,profiler" && f.doc().root().find("overlay") == nullptr);
}
