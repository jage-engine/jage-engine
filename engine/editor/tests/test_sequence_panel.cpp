#include <algorithm>
#include <string>
#include <vector>

#include "jage/editor/app.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/timeline.hpp"
#include "../src/sequence_preview.hpp"
#include "jage/editor/docking.hpp"
#include "jage/editor/panels.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/sequencer/registry.hpp"

namespace {
namespace ed = jage::editor;
namespace ui = jage::ui;
namespace p = jage::platform;
namespace j = jage::core::json;
using Text = std::string_view;
using j::Value;

struct Window {
    jage::test::TempDir tmp{"seq-panel", false};
    ed::Session session;
    std::unique_ptr<ed::Panel> panel = ed::make_panel("sequencer");
    ui::Document doc;
    std::string error;
    const std::string log = tmp.child("sequence.log");
    const std::string path = "arrival.sequence.json";

    bool open() {
        JAGE_CHECK(ed::panel_info("sequencer") && ed::panel_info("sequencer")->title == "Sequencer");
        JAGE_CHECK(panel && panel->id() == "sequencer");
        if (!panel) return false;
        session.autosave_enabled = false;
        if (!jage::scene::Project::create(tmp.path(), "arrival", error) || !session.open_project(tmp.path(), error) ||
            !session.open_scene("main", error)) { JAGE_CHECK(false); return false; }
        session.set_command_log(log);
        doc.set_size(1100, 620);
        std::string sheet;
        JAGE_CHECK(p::read_text(ed::editor_theme_path(), sheet) && doc.add_stylesheet(sheet, "editor"));
        doc.root().add_class("jage-editor");
        build();
        field("asset", path);
        click("new");
        return true;
    }
    void build() {
        doc.root().clear_children();
        panel->build(session, doc.root());
        panel->dirty = false;
        doc.update();
    }
    ui::Element* get(Text id) { return doc.root().find("seq-" + std::string(id)); }
    void field(Text id, Text value) {
        auto* e = get(id);
        JAGE_CHECK(e && e->on_change);
        if (!e || !e->on_change) return;
        e->set_text(value);
        e->on_change(*e);
    }
    void click(Text id) {
        auto* e = get(id);
        JAGE_CHECK(e && e->on_click);
        if (!e || !e->on_click) return;
        e->on_click(*e);
        build();
    }
    std::string bytes() {
        std::string text;
        JAGE_CHECK(p::read_text(tmp.child("assets/" + path), text));
        return text;
    }
    Value status() { return session.run("sequence.status", j::Object{}).value; }
    void drag(Text row, int from, int to, bool cancel = false) {
        const auto* el = get(row);
        JAGE_CHECK(el != nullptr);
        if (!el) return;
        const auto r = el->box().world;
        JAGE_CHECK(r.width > 300 && r.height > 0);
        ui::Timeline scale;
        scale.duration = 100;
        const auto y = r.y + r.height / 2;
        doc.pointer_down({scale.x(r, from), y, ui::PointerButton::Left});
        doc.pointer_move({scale.x(r, to), y, ui::PointerButton::Left});
        JAGE_CHECK(panel->holds_pointer(session));
        if (cancel) doc.window_blur();
        else doc.pointer_up({scale.x(r, to), y, ui::PointerButton::Left});
        JAGE_CHECK(!panel->holds_pointer(session));
        build();
    }
    void track(Text type) {
        auto* pick = get("types");
        JAGE_CHECK(pick && pick->on_change);
        if (!pick || !pick->on_change) return;
        std::size_t i = 0;
        for (const auto& t : jage::sequencer::track_types.all()) {
            if (t.name == type) break;
            ++i;
        }
        pick->set_selected_index(i);
        pick->on_change(*pick);
        click("add-track");
    }
};
}  // namespace

JAGE_TEST(sequence_panel, toolbar_opens_an_empty_asset_and_controls_the_same_preview) {
    Window w;
    if (!w.open()) return;
    JAGE_CHECK(w.get("timeline-rows") && w.get("timeline-rows")->item_count() == 0);
    w.field("frame", "15");
    w.click("play");
    const auto playing = w.status();
    JAGE_CHECK(playing.find("state") && playing.find("state")->as_string() == "playing");
    JAGE_CHECK(playing.find("time_ns") && playing.find("time_ns")->as_int() == 500000000);
    w.click("pause");
    w.click("forward");
    const auto paused = w.status();
    JAGE_CHECK(paused.find("state") && paused.find("state")->as_string() == "paused");
    JAGE_CHECK(paused.find("time_ns") && paused.find("time_ns")->as_int() == 533333333);
    w.field("rate", "2");
    w.click("loop");
    w.field("time", "0.499");
    w.click("add-marker");
    JAGE_CHECK(w.bytes().find(R"("t":500000000)") != std::string::npos);
    w.click("undo");
    JAGE_CHECK(w.bytes().find("500000000") == std::string::npos);
    w.click("redo");
    JAGE_CHECK(w.bytes().find("500000000") != std::string::npos);
    w.click("stop");
    const auto closed = w.status();
    JAGE_CHECK(closed.find("state") && closed.find("state")->as_string() == "closed");
    w.field("asset", "missing.sequence.json");
    w.click("open");
    JAGE_CHECK(w.get("error") && !w.get("error")->text().empty());
}

JAGE_TEST(sequence_panel, cue_and_action_inspectors_split_and_replay_through_commands) {
    Window w;
    if (!w.open()) return;
    w.track("subtitle");
    w.click("add-clip");
    w.field("field-term", "arrival");
    w.build();
    w.field("frame", "15");
    w.click("split");
    const auto first = w.bytes();
    const auto pos = first.find("arrival");
    JAGE_CHECK(pos != std::string::npos && first.find("arrival", pos + 1) != std::string::npos);
    w.track("action");
    w.click("add-clip");
    w.field("arg-name", "dock");
    w.build();
    w.field("arg-payload", "ship");
    JAGE_CHECK(w.bytes().find(R"("name":"dock","payload":"ship")") != std::string::npos);
    const jage::test::TempDir replay("seq-panel-replay", false);
    JAGE_CHECK(jage::scene::Project::create(replay.path(), "arrival", w.error));
    p::ProcessResult result;
    const Text cmd[] = {"edit", "replay", w.log, "--project", replay.path(), "--scene", "main"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cmd, result));
    std::string copy;
    JAGE_CHECK(p::read_text(replay.child("assets/" + w.path), copy) && w.bytes() == copy);
}

JAGE_TEST(sequence_panel, binding_tree_curve_and_key_clipboard_edit_one_document) {
    Window w;
    if (!w.open()) return;
    w.field("binding", "actor");
    w.click("add-binding");
    w.track("property");
    w.click("add-key");
    w.field("field-v", "2");
    w.build();
    w.field("frame", "15");
    w.click("add-key");
    w.field("curve-1-Value", "4");
    w.build();
    const auto two = w.bytes();
    JAGE_CHECK(two.find(R"("v":2)") != std::string::npos && two.find(R"("v":4)") != std::string::npos);
    w.click("all-keys");
    w.click("copy");
    w.field("frame", "30");
    w.click("paste");
    const auto four = w.bytes();
    JAGE_CHECK(four.find(R"("t":1000000000)") != std::string::npos && four.find(R"("t":1500000000)") != std::string::npos);
    w.click("undo");
    JAGE_CHECK(w.bytes() == two);
    w.click("redo");
    JAGE_CHECK(w.bytes() == four);
}

JAGE_TEST(sequence_panel, a_box_moves_two_keys_in_one_step_and_rejects_an_occupied_destination) {
    Window w;
    if (!w.open()) return;
    w.field("binding", "actor");
    w.click("add-binding");
    w.track("property");
    for (Text frame : {"15","30","90"}) {
        w.field("frame",frame);
        w.click("add-key");
    }
    const auto original = w.bytes();
    w.drag("timeline-row-2",2,13);
    w.drag("timeline-row-2",5,15);
    const auto moved = w.bytes();
    JAGE_CHECK(moved.find(R"("t":1500000000)") != std::string::npos && moved.find(R"("t":2000000000)") != std::string::npos);
    JAGE_CHECK(moved.find(R"("t":500000000)") == std::string::npos);
    w.click("undo");
    JAGE_CHECK(w.bytes() == original);
    w.drag("timeline-row-2",2,13);
    w.drag("timeline-row-2",5,25);
    JAGE_CHECK(w.bytes() == original && w.get("error"));
}

JAGE_TEST(sequence_panel, actual_pointer_drags_trim_move_and_cancel_cues_and_move_a_marker) {
    Window w;
    if (!w.open()) return;
    w.track("subtitle");
    w.click("add-clip");
    const auto initial = w.bytes();
    w.drag("timeline-row-0",5,15,true);
    JAGE_CHECK(w.bytes() == initial);
    w.drag("timeline-row-0",5,15);
    JAGE_CHECK(w.bytes().find(R"("start_ns":1000000000)") != std::string::npos);
    w.drag("timeline-row-0",20,25);
    JAGE_CHECK(w.bytes().find(R"("end_ns":2500000000)") != std::string::npos);
    w.field("frame","15");
    w.click("add-marker");
    w.drag("timeline-ruler",5,15);
    JAGE_CHECK(w.bytes().find(R"("t":1500000000)") != std::string::npos);
    w.drag("timeline-ruler",15,15);
    w.click("delete-marker");
    JAGE_CHECK(w.bytes().find("Marker") == std::string::npos);
}

JAGE_TEST(sequence_panel, loop_restarts_at_the_end_and_issues_name_the_bad_track) {
    Window w;
    if (!w.open()) return;
    w.field("rate","2");
    w.field("time","9");
    w.click("loop");
    w.click("play");
    ed::tick_sequence_preview(w.session,0.5f);
    w.panel->tick(w.session,w.doc.root(),0.5f);
    const auto restarted = w.status();
    JAGE_CHECK(restarted.find("state") && restarted.find("state")->as_string() == "playing");
    JAGE_CHECK(restarted.find("time_ns") && restarted.find("time_ns")->as_int() == 0);
    w.click("stop");
    JAGE_CHECK(p::write_text(w.tmp.child("assets/" + w.path),R"({
      "format":"jage-sequence","version":1,"duration_ns":500,"frame_rate":30,
      "tracks":[{"id":7,"type":"property","target":"missing","path":"Transform.position.x"}]})"));
    w.build();
    JAGE_CHECK(w.get("issue-0") && w.get("issue-0")->text().find("track 7") != std::string::npos);
}

namespace {
std::vector<Value> logged(Text text) {
    std::vector<Value> out;
    for (std::size_t at = 0; at < text.size();) {
        const auto end = std::min(text.find('\n', at), text.size());
        Value v;
        j::ParseError error;
        if (end > at) {
            JAGE_CHECK(j::parse(text.substr(at, end - at), v, error));
            out.push_back(std::move(v));
        }
        at = end + 1;
    }
    return out;
}
std::size_t count(const std::vector<Value>& log, Text command) {
    return static_cast<std::size_t>(std::ranges::count_if(log, [command](const Value& v) {
        return v.find("command") && v.find("command")->as_string() == command;
    }));
}
const Value* params(const std::vector<Value>& log, Text command) {
    for (const auto& v : log)
        if (v.find("command") && v.find("command")->as_string() == command) return v.find("params");
    return nullptr;
}
}  // namespace

JAGE_TEST(sequence_panel, key_drags_pastes_and_marker_moves_edit_only_their_part_and_the_view_command_zooms_the_panel) {
    Window w;
    if (!w.open()) return;
    w.field("binding", "actor");
    w.click("add-binding");
    w.track("property");
    for (Text frame : {"15","30"}) {
        w.field("frame",frame);
        w.click("add-key");
    }
    const auto original = w.bytes();
    const auto since = [&w](std::size_t from) { return logged(Text(w.session.command_log_text()).substr(from)); };
    auto mark = w.session.command_log_text().size();
    w.drag("timeline-row-2",5,15);
    auto log = since(mark);
    JAGE_CHECK(count(log, "sequence.keys.set") == 1 && count(log, "sequence.set") == 0);
    const auto* drag = params(log, "sequence.keys.set");
    JAGE_CHECK(drag && drag->find("remove") && j::write_line(*drag->find("remove")) == "[500000000]\n" && !drag->find("lanes"));
    JAGE_CHECK(w.bytes().find(R"("t":1500000000)") != std::string::npos && w.bytes().find(R"("t":500000000)") == std::string::npos);
    w.click("undo");
    JAGE_CHECK(w.bytes() == original);
    w.click("all-keys");
    w.click("copy");
    w.field("frame","60");
    mark = w.session.command_log_text().size();
    w.click("paste");
    log = since(mark);
    JAGE_CHECK(count(log, "sequence.keys.set") == 1 && count(log, "sequence.set") == 0);
    const auto* paste = params(log, "sequence.keys.set");
    JAGE_CHECK(paste && !paste->find("remove") && paste->find("keys") && paste->find("keys")->as_array().size() == 2);
    JAGE_CHECK(w.bytes().find(R"("t":2000000000)") != std::string::npos && w.bytes().find(R"("t":2500000000)") != std::string::npos);
    w.field("frame","15");
    w.click("add-marker");
    mark = w.session.command_log_text().size();
    w.drag("timeline-ruler",5,15);
    log = since(mark);
    const auto* moved = params(log, "sequence.set");
    JAGE_CHECK(count(log, "sequence.set") == 1 && moved && moved->find("value") && moved->find("value")->find("markers"));
    JAGE_CHECK(moved && moved->find("value") && moved->find("value")->as_object().size() == 1);
    const auto view = w.session.run("sequence.view", j::Object{{"path", w.path}, {"start_ns", 1000000000}, {"span_ns", 2000000000}});
    JAGE_CHECK(view.ok && view.value.find("span_ns") && view.value.find("span_ns")->as_int() == 2000000000);
    w.panel->tick(w.session, w.doc.root(), 0);
    JAGE_CHECK(w.panel->dirty);
    w.build();
    w.drag("timeline-row-2",50,60);
    JAGE_CHECK(w.bytes().find(R"("t":2200000000)") != std::string::npos && w.bytes().find(R"("t":2000000000)") == std::string::npos);
    const auto* row = w.get("timeline-row-2");
    JAGE_CHECK(row != nullptr);
    if (!row) return;
    const auto r = row->box().world;
    w.doc.pointer_wheel({r.x + r.width / 2, r.y + r.height / 2, ui::PointerButton::None, 0, 4 * ui::kWheelUnitsPerNotch, 1, false, true});
    const auto zoomed = w.session.run("sequence.view", j::Object{});
    JAGE_CHECK(zoomed.ok && zoomed.value.find("span_ns") && zoomed.value.find("span_ns")->as_int() == 819200000);
    JAGE_CHECK(!w.session.run("sequence.view", j::Object{{"zoom", 0}}).ok);
}
