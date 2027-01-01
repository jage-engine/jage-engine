#include <algorithm>
#include <cmath>
#include <set>
#include <cstdio>
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/timing.hpp"

#include "edit_fixture.hpp"
#include "road_window.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/window.hpp"
#include "jage/roads/survey.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/drag.hpp"

namespace {
namespace rw = jage::editor::road_window;
namespace p = jage::platform;
namespace rd = jage::roads;
namespace ed = jage::editor;
using rw::Array;
using rw::Object;
using rw::Value;
constexpr auto file = "roads/main.network.json";
constexpr auto base = "roads/source.network.json";

struct Project {
    jage::test::TempDir dir{"road-window"};
    std::string root = p::join(dir.path(),"project"), error;
    ed::Session session;
    Project() {
        JAGE_CHECK(jage::scene::Project::create(root,"Roads",error));
        JAGE_CHECK(p::create_directories(p::join(root,"roads")));
        session.autosave_enabled = false;
    }
    void open() { JAGE_CHECK(session.open_project(root,error)); }
    std::string bytes() const {
        std::string text;
        JAGE_CHECK(p::read_text(p::join(root,file),text));
        return text;
    }
    void round_trip(const std::string& before) {
        const auto after = bytes();
        JAGE_CHECK(before != after);
        JAGE_CHECK(session.run("edit.undo").ok && bytes() == before);
        JAGE_CHECK(session.run("edit.redo").ok && bytes() == after);
    }
    bool write(const rd::Document& doc, const char* path = file) {
        return p::write_text(p::join(root,path),rd::write(doc));
    }
};

bool survey(rd::SurveyResult& out, int count, const rd::Document* old = nullptr, const rd::Document* hand = nullptr) {
    std::string csv = "id,x,z\n";
    for (int i = 0; i < count; ++i) {
        const auto a = std::to_string(i*2+1), b = std::to_string(i*2+2), z = std::to_string(i*100);
        csv += a+",0,"+z+"\n"+a+",100,"+z+"\n"+b+",50,"+z+"\n"+b+",50,"+std::to_string(i*100+40)+"\n";
    }
    rd::SurveyInput input;
    const rd::SurveyFile files[] = {{"test.csv",csv}};
    input.files = files;
    input.previous = old;
    input.hand = hand;
    input.table = Object{{"sources",Array{Object{{"name","survey"},{"year",2020},{"file","test.csv"},
        {"licence","CC0-1.0"},{"credit","Street plan"}}}}};
    rd::Problems issues;
    return rd::import_survey(input,out,issues);
}

JAGE_TEST(road_window, pixel_centres_and_three_metre_junction_correction_survive_import) {
    Project g;
    rd::SurveyResult first;
    rd::Document hand;
    hand.base = {base};
    JAGE_CHECK(survey(first,1) && g.write(first.base,base) && g.write(hand));
    jage::assets::Image image;
    image.width = 100;
    image.height = 60;
    image.pixels.assign(100*60*4,255);
    JAGE_CHECK(p::write_file(p::join(g.root,"roads/photo.png"),jage::assets::encode_png(image)));
    g.open();
    auto& s = g.session;
    JAGE_CHECK(s.run("roads.open",Object{{"file",file}}).ok);
    JAGE_CHECK(s.run("roads.photograph",Object{{"file","roads/photo.png"},{"corners",Array{45,-3,55,3}},{"strength",0.4}}).ok);
    auto& st = rw::state(s);
    JAGE_CHECK(st.photograph && st.strength == 0.4 && s.run("roads.next").ok && st.selected.node);
    if (!st.photograph || !st.selected.node) return;
    const auto pixel = st.photograph->pixel(79,29);
    const jage::ui::Rect box{20,40,800,400};
    jage::ui::Document doc;
    if (!rw::scene(s,doc.root())) { JAGE_CHECK(false); return; }
    auto* map = doc.root().find("road-map");
    if (!map || !map->on_paint) { JAGE_CHECK(false); return; }
    jage::ui::DrawList paint;
    map->on_paint(*map,paint,box);
    bool drawn = false;
    for (const auto& v : paint.vertices()) if (v.mode == static_cast<std::uint32_t>(jage::ui::DrawMode::Image)) {
        const auto corner = st.map.ground(box,static_cast<double>(v.x),static_cast<double>(v.y));
        const auto dx = corner.x-(45.+10.*static_cast<double>(v.u));
        const auto dz = corner.z-(-3.+6.*static_cast<double>(v.v));
        JAGE_CHECK(std::hypot(dx,dz) < 0.05);
        drawn = true;
    }
    JAGE_CHECK(drawn);
    const auto xy = st.map.screen(box,pixel);
    const auto actual = st.map.ground(box,xy.x,xy.z);
    JAGE_CHECK(std::hypot(actual.x-52.95,actual.z+0.05) < 0.05);
    const auto id = st.selected.id, before = g.bytes();
    const auto run = [&](const char* op) {
        return s.run("roads.edit",Object{{"file",file},{"edit",Object{{"op",op},{"on",id},{"at",Array{53,0}}}}}).ok;
    };
    JAGE_CHECK(run("move-junction"));
    g.round_trip(before);
    rd::Problems issues;
    rd::SurveyResult second;
    JAGE_CHECK(rd::read(g.bytes(),hand,issues) && survey(second,1,&first.base,&hand));
    const auto combined = rd::reconcile(hand,std::span(&second.base,1),issues);
    JAGE_CHECK(!rd::has_errors(issues) && !combined.nodes.empty());
    for (const auto& n : combined.nodes) JAGE_CHECK(rw::position(rw::field(n,"at")).x == 53);
    for (const auto& w : combined.ways) {
        if (w.from.as_string() == id) JAGE_CHECK(w.points.front().at.x == 53);
        if (w.to.as_string() == id) JAGE_CHECK(w.points.back().at.x == 53);
    }
    const auto moved = g.bytes();
    JAGE_CHECK(run("take-junction") && g.bytes() == before);
    g.round_trip(moved);
}

JAGE_TEST(road_window, new_network_refuses_an_existing_file_and_undo_removes_only_the_new_file) {
    Project g;
    g.open();
    const Object create{{"file",file},{"create",true}};
    if (!g.session.run("roads.edit",create).ok) { JAGE_CHECK(false); return; }
    const auto empty = g.bytes();
    JAGE_CHECK(!empty.empty() && !g.session.run("roads.edit",create).ok && g.bytes() == empty);
    JAGE_CHECK(g.session.run("edit.undo").ok && !p::exists(p::join(g.root,file)));
    JAGE_CHECK(!rw::state(g.session).drawing && !rw::state(g.session).top);
    JAGE_CHECK(g.session.run("edit.redo").ok && g.bytes() == empty);
}

JAGE_TEST(road_window, done_remembers_the_disputed_pair_and_leaves_the_filled_corners) {
    Project g;
    constexpr auto csv = "role,id,x,z\nway,1,-40,0\nway,1,40,0\nway,2,0,-40\nway,2,0,40\n"
                         "corner,inner,9.25,-3.25\ncorner,inner,5.007,-5.007\ncorner,inner,3.25,-9.25\n"
                         "corner,outer,9,-2\ncorner,outer,5,-4\ncorner,outer,2,-9\n";
    const rd::SurveyFile files[] = {{"test.csv",csv}};
    rd::SurveyInput input;
    input.files = files;
    input.table = Object{{"sources",Array{Object{{"name","plan"},{"year",2020},{"file","test.csv"},
        {"licence","CC0-1.0"},{"credit","Street plan"}}}}};
    rd::SurveyResult out;
    rd::Problems issues;
    rd::Document hand;
    hand.base = {base};
    if (!rd::import_survey(input,out,issues) || !g.write(out.base,base) || !g.write(hand)) { JAGE_CHECK(false); return; }
    auto& s = g.session;
    ed::EditorApp app(s,true);
    if (!app.init(g.error) || !app.open_project(g.root,g.error) || !app.show_panel("roads")) { JAGE_CHECK(false); return; }
    const auto open = [&]{ return s.run("roads.open",Object{{"file",file}}).ok; };
    const auto& st = rw::state(s);
    if (!open() || !st.drawing || st.drawing->checks.size() != 2) { JAGE_CHECK(false); return; }
    const auto row = st.drawing->checks.back();
    const auto& pair_id = rw::str(row,"pair");
    JAGE_CHECK(rw::str(row,"type") == "corner" && !pair_id.empty() && !row.find("id"));
    const auto before = g.bytes();
    const auto bad = s.run("roads.edit",Object{{"file",file},{"edit",Object{{"op","done"},{"on",rw::str(row,"on")}}}});
    JAGE_CHECK(!bad.ok && !bad.error.empty() && g.bytes() == before);
    JAGE_CHECK(s.run("roads.next",Object{{"index",1}}).ok && s.run("roads.done").ok);
    const auto hidden = [&]{
        return st.drawing && st.drawing->checks.size() == 1 && rw::str(st.drawing->checks.front(),"type") == "corners";
    };
    JAGE_CHECK(hidden());
    const auto saved = g.bytes();
    if (!rd::read(saved,hand,issues) || hand.edits.size() != 1) { JAGE_CHECK(false); return; }
    const auto& places = rw::field(rw::field(hand.edits.front(),"set"),"corrected").as_array();
    JAGE_CHECK(places.size() == 1 && places.front().as_string() == pair_id);
    JAGE_CHECK(s.run("edit.undo").ok && g.bytes() == before && app.frame(0.016f) && app.frame(0.016f));
    JAGE_CHECK(st.drawing && st.drawing->checks.size() == 2 && rw::str(st.drawing->checks.back(),"pair") == pair_id);
    JAGE_CHECK(s.run("edit.redo").ok && g.bytes() == saved && open() && hidden());
}

bool finish(ed::Session& s, const ed::CommandResult& request) {
    if (!request.later) return request.ok;
    ed::CommandResult answer;
    const jage::test::HangDeadline wait(10);
    while (wait.open()) {
        s.tick(0.016f);
        if (request.later(s,answer)) return answer.ok;
        p::sleep_ns(1000000);
    }
    return false;
}

JAGE_TEST(road_window, done_leaves_the_frame_and_makes_one_file_step) {
    const jage::jobs::ScopedStart pool;
    Project g;
    rd::SurveyResult input;
    rd::Document hand;
    hand.base = {base};
    if (!survey(input,1) || !g.write(input.base,base) || !g.write(hand)) { JAGE_CHECK(false); return; }
    g.open();
    auto& s = g.session;
    JAGE_CHECK(s.run("roads.open",Object{{"file",file}}).ok && s.run("roads.next").ok);
    const auto before = g.bytes();
    s.frame_loop = s.watch_in_background = true;
    jage::core::reset_frame_load_waits();
    ed::CommandResult request;
    {
        jage::core::FrameThread frame("road check");
        request = s.run("roads.done");
    }
    JAGE_CHECK(request.ok && request.later && g.bytes() == before && jage::core::frame_load_waits().count == 0);
    JAGE_CHECK(finish(s,request));
    s.frame_loop = s.watch_in_background = false;
    JAGE_CHECK(rw::state(s).drawing && rw::state(s).drawing->checks.empty());
    g.round_trip(before);
}

JAGE_TEST(road_window, correcting_the_selected_corner_never_finishes_its_neighbour) {
    Project g;
    rd::SurveyResult input;
    rd::Document hand;
    hand.base = {base};
    if (!survey(input,2) || !g.write(input.base,base) || !g.write(hand)) { JAGE_CHECK(false); return; }
    g.open();
    auto& s = g.session;
    JAGE_CHECK(s.run("roads.open",Object{{"file",file}}).ok && s.run("roads.next").ok);
    const auto& st = rw::state(s);
    if (!st.drawing || st.drawing->checks.size() != 2) { JAGE_CHECK(false); return; }
    const auto row = st.drawing->checks.front();
    const auto other = rw::str(st.drawing->checks.back(),"on");
    const auto& pairs = rw::field(row,"pairs").as_array();
    if (pairs.empty()) { JAGE_CHECK(false); return; }
    const Object values{{"corners",Object{{pairs.front().as_string(),4}}}};
    rw::edit(s,Object{{"op","set"},{"on",rw::str(row,"on")},{"set",values}});
    if (st.drawing->checks.size() != 1) { JAGE_CHECK(false); return; }
    const auto fixed = g.bytes();
    JAGE_CHECK(!st.current && !s.run("roads.done").ok && g.bytes() == fixed);
    JAGE_CHECK(s.run("roads.next").ok && rw::str(st.drawing->checks.front(),"on") == other);
}

JAGE_TEST(road_window, next_uses_the_local_station_on_a_split_survey_even_after_reimport) {
    Project g;
    const rd::SurveyFile files[] = {
        {"ways.csv","id,x,z\n1,0,0\n1,200,0\n2,50,-40\n2,50,40\n3,150,-40\n3,150,40\n"},
        {"checks.csv","id,role,way,point,distance,against,when\n1,check,1,52,1,plan,2025-11\n2,check,1,149,2,plan,2025-11\n"}};
    rd::SurveyInput input;
    input.files = files;
    Array sources;
    for (const auto& part : files) sources.emplace_back(Object{{"name",part.path},{"file",part.path},{"year",2020},
        {"licence","CC0-1.0"},{"credit","Street plan"}});
    input.table = Object{{"sources",sources}};
    rd::SurveyResult previous;
    rd::Document hand;
    hand.base = {base};
    g.open();
    if (!g.write(hand)) { JAGE_CHECK(false); return; }
    for (int pass = 0; pass < 2; ++pass) {
        rd::SurveyResult out;
        rd::Problems issues;
        if (pass) {
            input.previous = &previous.base;
            input.files = std::span(files,1);
            sources.pop_back();
            input.table = Object{{"sources",sources}};
        }
        if (!rd::import_survey(input,out,issues) || !g.write(out.base,base) ||
            !g.session.run("roads.open",Object{{"file",file}}).ok) { JAGE_CHECK(false); return; }
        const auto& st = rw::state(g.session);
        int seen = 0;
        for (std::size_t i = 0; i < st.drawing->checks.size(); ++i) {
            const auto& row = st.drawing->checks[i];
            if (rw::str(row,"type") != "difference") continue;
            const double m = rw::field(row,"point").as_double();
            JAGE_CHECK(g.session.run("roads.next",Object{{"index",static_cast<std::uint64_t>(i)}}).ok);
            JAGE_CHECK((m == 52 || m == 149) && std::abs(st.map.centre.x-m) < 0.01 && std::abs(st.map.centre.z) < 0.01);
            ++seen;
        }
        JAGE_CHECK(seen == 2);
        previous = std::move(out);
    }
}

JAGE_TEST(road_window, take_restores_a_hand_arm_at_a_surveyed_junction) {
    Project g;
    rd::SurveyResult input;
    rd::Document hand;
    hand.base = {base};
    if (!survey(input,1) || input.base.nodes.empty()) { JAGE_CHECK(false); return; }
    const auto& id = rw::str(input.base.nodes.front(),"id");
    auto& arm = hand.ways.emplace_back();
    arm.id = "hand";
    arm.kind = "lane";
    arm.from = id;
    for (const auto& name : {"a","b"}) {
        auto& mark = arm.points.emplace_back();
        mark.id = name;
        mark.at = {50,mark.id == "a" ? 0. : -30.};
    }
    g.open();
    if (!g.write(input.base,base) || !g.write(hand)) { JAGE_CHECK(false); return; }
    const auto before = g.bytes();
    const auto run = [&](const char* op){
        return g.session.run("roads.edit",Object{{"file",file},{"edit",Object{{"op",op},{"on",id},{"at",Array{53,0}}}}}).ok;
    };
    JAGE_CHECK(run("move-junction") && g.bytes() != before);
    JAGE_CHECK(run("take-junction") && g.bytes() == before);
}

bool key(ed::EditorApp& app, p::Key k) {
    p::Event e;
    e.type = p::EventType::KeyDown;
    e.key = k;
    e.mods.shift = true;
    e.mods.super = true;
#if !defined(__APPLE__)
    e.mods.control = true;
#endif
    return app.run_shortcut(e);
}
JAGE_TEST(road_window, keyboard_reviews_forty_junctions_once) {
    Project g;
    rd::SurveyResult first;
    rd::Document hand;
    hand.base = {base};
    JAGE_CHECK(survey(first,40) && g.write(first.base,base) && g.write(hand));
    auto& s = g.session;
    ed::EditorApp app(s,true);
    if (!app.init(g.error) || !app.open_project(g.root,g.error)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(app.show_panel("roads"));
    JAGE_CHECK(s.run("roads.open",Object{{"file",file}}).ok);
    auto& st = rw::state(s);
    JAGE_CHECK(key(app,p::Key::T) && !st.top && key(app,p::Key::T) && st.top);
    for (std::size_t n = 40; n > 0; --n) {
        JAGE_CHECK(st.drawing && st.drawing->checks.size() == n);
        if (!st.drawing || st.drawing->checks.size() != n) return;
        JAGE_CHECK(key(app,p::Key::J) && st.current && st.selected.node);
        const auto before = g.bytes();
        JAGE_CHECK(key(app,p::Key::D));
        if (n == 1) g.round_trip(before);
    }
    rd::Problems issues;
    rd::SurveyResult second;
    JAGE_CHECK(rd::read(g.bytes(),hand,issues) && survey(second,40,&first.base,&hand));
    JAGE_CHECK(second.base.areas.size() == 40 && rd::survey_review(second.base,hand).empty());
}
void path(rd::Document& doc, std::string id, std::initializer_list<rd::XZ> points) {
    auto& w = doc.ways.emplace_back();
    w.id = std::move(id);
    w.kind = "lane";
    for (const auto& p : points) {
        auto& mark = w.points.emplace_back();
        mark.id = "p"+std::to_string(w.points.size());
        mark.at = p;
    }
}

struct Canvas {
    Project g;
    ed::EditorApp app;
    explicit Canvas(bool window) : app(g.session,!window) {}
    bool open(const rd::Document& d) {
        if (!g.write(d) || !app.init(g.error) || !app.open_project(g.root,g.error)) return false;
        app.set_size(2560,1440);
        if (!app.show_panel("roads") || !g.session.run("roads.open",Object{{"file",file}}).ok) return false;
        const jage::test::HangDeadline wait(10);
        do {
            if (!frame()) return false;
            if (get("road-map")) return true;
        } while (wait.open());
        return false;
    }
    bool frame() { return app.frame(0.016f); }
    rw::Element* get(std::string_view name) { return app.main_window().doc->root().find(name); }
    bool click(std::string_view name) {
        auto* e = get(name);
        if (!e || !e->on_click) return false;
        e->on_click(*e);
        return frame();
    }
    bool send(std::string_view kind, rd::XZ at) {
        auto* map = get("road-map");
        if (!map || !map->on_pointer) return false;
        const auto xy = rw::state(g.session).map.screen(map->box().world,at);
        jage::ui::PointerEventRef event;
        event.kind = kind;
        event.x = static_cast<float>(xy.x);
        event.y = static_cast<float>(xy.z);
        map->on_pointer(*map,event);
        return true;
    }
    void still(const std::string& name) {
        std::string folder;
        if (!p::get_env("JAGE_EDITOR_ROAD_STILLS",folder) || folder.empty() || jage::test::windows_allowed()) return;
        jage::assets::Image picture;
        picture.width = 2560;
        picture.height = 1440;
        JAGE_CHECK(frame() && app.screenshot(picture.pixels,g.error));
        if (picture.pixels.size() != 2560*1440*4) { JAGE_CHECK(false); return; }
        JAGE_CHECK(p::create_directories(folder) && p::write_file(p::join(folder,name+".png"),jage::assets::encode_png(picture)));
    }
    void history(const std::string& before) {
        const auto after = g.bytes();
        JAGE_CHECK(after != before);
        for (const bool redo : {false,true}) {
            const auto request = g.session.run(redo ? "edit.redo" : "edit.undo");
            JAGE_CHECK(request.ok && finish(g.session,request));
            const jage::test::HangDeadline wait(10);
            do { JAGE_CHECK(frame()); } while (wait.open() && (rw::state(g.session).refresh || !g.session.files_running().empty()));
            JAGE_CHECK(g.bytes() == (redo ? after : before));
        }
    }
    void apply(std::string_view name, rd::XZ from, rd::XZ to) {
        const auto before = g.bytes();
        JAGE_CHECK(click(name) && send("down",from) && send("move",to) && send("up",to));
        const jage::test::HangDeadline wait(10);
        do { JAGE_CHECK(frame()); } while (wait.open() && (g.bytes() == before || !g.session.files_running().empty()));
        JAGE_CHECK(g.bytes() != before);
        history(before);
        JAGE_CHECK(frame() && frame());
    }
};

JAGE_TEST(road_window, findings_name_the_street_and_keep_the_measured_and_required_widths) {
    auto drawing = std::make_shared<rw::Drawing>();
    path(drawing->network,"w1",{{0,0},{0,60}});
    drawing->network.ways.front().name = "Market Street";
    rw::State st;
    st.drawing = drawing;
    const rd::Problem crossing{"x","refuge","",rd::Level::warning,{"w1",12,0.784,1.5}};
    JAGE_CHECK(rw::finding_text(st,crossing) ==
        "At 12 m on Market Street, the crossing leaves 0.78 m to wait where pedestrians need 1.50 m.");
}

JAGE_TEST(road_window, the_empty_map_has_a_metre_grid) {
    Canvas ui(false);
    if (!ui.open({})) { JAGE_CHECK(false); return; }
    auto* map = ui.get("road-map");
    if (!map || !map->on_paint) { JAGE_CHECK(false); return; }
    auto& view = rw::state(ui.g.session).map;
    view.centre = {};
    for (double zoom : {0.05,5.,400.}) {
        view.zoom = zoom;
        jage::ui::DrawList out;
        map->on_paint(*map,out,{0,0,800,400});
        JAGE_CHECK(out.vertices().size() > 20 && out.vertices().size() < 300);
    }
}

JAGE_TEST(road_window, history_refreshes_the_map_behind_another_tab_and_ends_the_old_line) {
    Canvas ui(false);
    if (!ui.open({}) || !ui.app.show_panel("hierarchy") || !ui.frame()) { JAGE_CHECK(false); return; }
    auto& s = ui.g.session;
    const auto& st = rw::state(s);
    const auto click = [&](double x){ return ui.send("down",{x,0}) && ui.send("up",{x,0}); };
    JAGE_CHECK(ui.click("road-tool-draw") && click(0) && click(40) && ui.frame());
    JAGE_CHECK(st.draft && st.drawing && st.drawing->paths.size() == 1);
    JAGE_CHECK(s.run("edit.undo").ok && ui.frame() && ui.frame());
    JAGE_CHECK(!st.draft && st.drawing && st.drawing->paths.empty());
    const auto empty = ui.g.bytes();
    JAGE_CHECK(click(10) && st.draft && st.draft->way.empty() && ui.g.bytes() == empty);
    JAGE_CHECK(s.run("edit.redo").ok && ui.frame() && ui.frame());
    JAGE_CHECK(!st.draft && st.drawing && st.drawing->paths.size() == 1);
}

JAGE_TEST(road_window, leaving_the_map_discards_an_unfinished_slope_click) {
    Canvas ui(false);
    if (!ui.open({})) { JAGE_CHECK(false); return; }
    auto& st = rw::state(ui.g.session);
    const auto before = ui.g.bytes();
    JAGE_CHECK(ui.g.session.run("roads.tool",Object{{"tool","draw"},{"snap","contour"}}).ok && ui.frame());
    auto work = std::make_shared<rw::Slope>();
    st.draft.emplace();
    st.draft->pending = work;
    st.draft->click = rd::XZ{35,10};
    JAGE_CHECK(ui.app.show_panel("game") && ui.frame() && !st.draft && !st.pending);
    work->direction = {0,1};
    work->ready.store(true,std::memory_order_release);
    JAGE_CHECK(ui.app.show_panel("viewport") && ui.frame() && ui.frame());
    JAGE_CHECK(!st.draft && !st.pending && ui.g.bytes() == before);
}

JAGE_TEST(road_window, a_world_switch_discards_the_old_tiles_and_an_outstanding_read) {
    const jage::jobs::ScopedStart pool;
    terrain_test::World first("road-heights",9,1);
    namespace sc = jage::scene;
    std::string folder, error;
    if (!first.project.add_document("second","world") || !first.project.save(error) ||
        !first.project.scene_path("second","",folder,error)) { JAGE_CHECK(false); return; }
    sc::Document other, chunk;
    other.set_kind(sc::DocumentKind::World);
    other.set_name("second");
    other.set_grid(first.grid);
    other.set_terrain(first.terrain);
    const auto key = first.grid.key_of(0,0);
    const auto tile = p::join(p::join(folder,"chunks"),key);
    chunk.set_kind(sc::DocumentKind::Chunk);
    chunk.set_name(key);
    std::vector<sc::Issue> issues;
    if (!other.save(folder,issues,false) || !chunk.save(tile,issues,false)) { JAGE_CHECK(false); return; }
    sc::HeightsHead head;
    head.samples = 9;
    head.spacing = 8;
    head.corner[0] = first.grid.origin_x;
    head.corner[2] = first.grid.origin_z;
    head.stable = (std::uint64_t{1} << 41);
    JAGE_CHECK(p::write_file(p::join(tile,sc::kTerrainFile),sc::heights_bytes(head,std::vector<float>(81,25.f))));
    for (auto name : {sc::kPaintFile,sc::kHolesFile})
        JAGE_CHECK(p::copy_file(p::join(first.tile(0,0),name),p::join(tile,name)));
    rd::Document roads;
    path(roads,"across",{{-120,272},{-80,272}});
    JAGE_CHECK(p::create_directories(p::join(first.folder,"roads")) && p::write_text(p::join(first.folder,file),rd::write(roads)));
    ed::Session s;
    s.autosave_enabled = false;
    if (!s.open_project(first.folder,error) || !s.open_scene("world",error) || !s.open_scene("second",error)) {
        JAGE_CHECK(false);
        return;
    }
    const auto& st = rw::state(s);
    const auto height = [&]{
        if (!st.drawing || !st.drawing->paths.contains("across")) return -1.;
        return st.drawing->paths.at("across").ground.front();
    };
    (void)s.begin_world_editing("world");
    JAGE_CHECK(s.run("roads.open",Object{{"file",file}}).ok && height() == 10);
    (void)s.begin_world_editing("second");
    s.tick(0.016f);
    JAGE_CHECK(height() == 25);
    s.frame_loop = s.watch_in_background = true;
    const auto pending = s.run("roads.open",Object{{"file",file}});
    (void)s.begin_world_editing("world");
    JAGE_CHECK(pending.later && finish(s,pending));
    JAGE_CHECK(!st.drawing || height() == 10);
    const jage::test::HangDeadline wait(10);
    while (wait.open() && (st.refresh || !s.files_running().empty() || !st.drawing)) {
        s.tick(0.016f);
        p::sleep_ns(1000000);
    }
    JAGE_CHECK(height() == 10);
    s.frame_loop = s.watch_in_background = false;
}

JAGE_TEST(road_window, a_height_mismatch_refuses_the_join_without_losing_either_way) {
    Project g;
    rd::Document d;
    path(d,"flat",{{0,0},{25,0},{50,0}});
    path(d,"branch",{{25,0},{25,30}});
    d.ways.back().points.front().y = 3;
    g.open();
    if (!g.write(d) || !g.session.run("roads.open",Object{{"file",file}}).ok) { JAGE_CHECK(false); return; }
    const auto before = g.bytes();
    const Object mouth{{"on","flat"},{"at","p2"},{"join","mouth"}};
    const Object op{{"op","set"},{"on","branch"},{"set",Object{{"from",mouth}}}};
    const auto joined = g.session.run("roads.edit",Object{{"file",file},{"edit",op}});
    const auto& st = rw::state(g.session);
    JAGE_CHECK(!joined.ok && !joined.error.empty() && g.bytes() == before);
    JAGE_CHECK(st.drawing && st.drawing->paths.contains("flat") && st.drawing->paths.contains("branch"));
}

JAGE_TEST(road_window, one_row_places_sixty_pairs_and_the_moved_street_names_each_part) {
    Project g;
    rd::Document d;
    path(d,"track",{{0,0},{0,2000}});
    d.ways.back().kind = "railway";
    path(d,"street",{{10,0},{10,2000}});
    d.ways.back().kind = "town-street";
    g.open();
    if (!g.write(d) || !g.session.run("roads.open",Object{{"file",file}}).ok) { JAGE_CHECK(false); return; }
    auto& st = rw::state(g.session);
    const auto before = g.bytes();
    st.every = 33.333;
    st.start = 20;
    st.separation = 2;
    JAGE_CHECK(g.session.run("roads.tool",Object{{"tool","row"}}).ok);
    st.along = "track";
    rw::place_thing(g.session,{});
    if (st.drawing->review.feet.size() != 120) { JAGE_CHECK(false); return; }
    JAGE_CHECK(st.drawing->hand.things.size() == 1 && st.drawing->review.contacts.empty());
    JAGE_CHECK(std::abs(st.drawing->review.feet.back().at.z-1986.647) < 0.001);
    const auto third = st.drawing->review.feet[2];
    JAGE_CHECK(st.drawing->responses.contains(third.id) && st.drawing->responses.at(third.id).title == "Pillar 3");
    g.round_trip(before);
    const auto apply = [&](Value op) { return g.session.run("roads.edit",Object{{"file",file},{"edit",op}}).ok; };
    JAGE_CHECK(apply(rw::move_foot(*st.drawing,third,{third.at.x+0.25,third.at.z+2})));
    const auto move = [&](const std::string& id, int x) {
        const auto tip = [&](const char* key,int z){ return Object{{"op","move"},{"on",id+key},{"at",Array{x,z}}}; };
        return apply(Object{{"op","batch"},{"steps",Array{tip(".p1",0),tip(".p2",2000)}}});
    };
    JAGE_CHECK(move("track",2));
    const auto* changed = st.drawing->foot(third.id);
    JAGE_CHECK(changed && std::abs(changed->at.x-third.at.x-2.25) < 0.001 && std::abs(changed->at.z-third.at.z-2) < 0.001);
    const auto began = p::monotonic_ns();
    JAGE_CHECK(move("street",2));
    const auto& drawn = *st.drawing;
    std::printf("    Street edit to published checks for 120 feet (including file write) %.3f ms\n",
                static_cast<double>(p::monotonic_ns()-began)/1e6);
    std::set<std::string> seen;
    for (const auto& [index,detail] : drawn.street_checks) {
        const auto& c = drawn.checks[index];
        JAGE_CHECK(c.find("foot"));
        const auto h = drawn.place(c);
        JAGE_CHECK(!h.id.empty() && h.at.x == rw::position(rw::field(c,"at")).x && h.at.z == rw::position(rw::field(c,"at")).z);
        if (detail.level == rd::Level::info) seen.insert(h.id);
    }
    JAGE_CHECK(seen.size() == 120 && !drawn.surface.empty());
    JAGE_CHECK(g.session.run("roads.next").ok && seen.contains(st.selected.id));
    JAGE_CHECK(!g.session.run("roads.done").ok);
}

jage::scene::LocalId created(const ed::CommandResult& r) {
    return jage::scene::LocalId::parse(rw::str(r.value,r.value.find("created") ? "created" : "id"));
}

jage::scene::LocalId tree(ed::Session& s) {
    const auto id = created(s.run("entity.create",Object{{"name","Tree"}}));
    if (!id.valid() || !s.run("component.add",Object{{"id",id.str()},{"type","Collider"},
        {"value",Object{{"shape","Capsule"},{"size",Array{0.6,6,0.6}}}}}).ok) return {};
    return id;
}

rd::Document town_street() {
    rd::Document d;
    path(d,"street",{{0,0},{0,60}});
    d.ways.front().kind = "town-street";
    return d;
}

JAGE_TEST(road_window, the_map_follows_a_drop_and_undo_while_hierarchy_covers_roads) {
    const jage::jobs::ScopedStart pool;
    Canvas ui(jage::test::windows_allowed());
    auto& s = ui.g.session;
    if (!ui.open(town_street()) || !ui.app.show_panel("hierarchy") || !ui.frame()) { JAGE_CHECK(false); return; }
    const jage::test::HangDeadline opened(10);
    while (!s.active() && opened.open()) JAGE_CHECK(ui.frame());
    if (!s.active()) { JAGE_CHECK(false); return; }
    const auto id = tree(s);
    auto* map = ui.get("road-map");
    if (!id.valid() || !map || !map->on_drop || ui.get("road-file")) { JAGE_CHECK(false); return; }
    auto& st = rw::state(s);
    const auto xy = st.map.screen(map->box().world,{0,30});
    jage::ui::DragData data;
    data.type = "entities";
    data.items = {id.str()};
    data.origin = s.active()->name;
    jage::ui::DragEvent drop{data,static_cast<float>(xy.x),static_cast<float>(xy.z),false,false,false,0,false,jage::ui::DropPlace::Into,0,{},false};
    auto previous = st.drawing;
    map->on_drop(*map,drop);
    const auto published = [&](bool present) {
        const jage::test::HangDeadline wait(10);
        do {
            if (!ui.frame() || ui.get("road-file") || !ui.get("road-map")) return false;
            if (!st.drawing || st.drawing == previous || !s.active() || st.drawing->revision != s.active()->revision ||
                st.drawing->scene_name != s.active()->name) continue;
            previous = st.drawing;
            const auto& d = *st.drawing;
            const bool lane = std::ranges::any_of(d.street_checks,[](const auto& c){ return c.second.level == rd::Level::info; });
            if (!present) return d.objects.empty() && d.review.feet.empty() && !lane;
            return d.objects.size() == 1 && d.objects.begin()->second.entity == id.str() && d.review.feet.size() == 1 &&
                   std::abs(d.review.feet.front().at.z-30) < 0.01 && lane && !d.surface.empty();
        } while (wait.open());
        return false;
    };
    JAGE_CHECK(published(true));
    JAGE_CHECK(s.run("edit.undo").ok && published(false));
    JAGE_CHECK(s.run("edit.redo").ok && published(true));
}

JAGE_TEST(road_window, an_old_foot_cannot_edit_the_same_local_id_in_another_scene) {
    Project g;
    g.open();
    auto& s = g.session;
    if (!s.open_scene("main",g.error)) { JAGE_CHECK(false); return; }
    const auto id = tree(s);
    if (!id.valid() || !s.run("roads.object",Object{{"id",id.str()},{"at",Array{0,30}}}).ok ||
        !g.write(town_street()) || !s.run("roads.open",Object{{"file",file}}).ok) { JAGE_CHECK(false); return; }
    auto& st = rw::state(s);
    if (!st.drawing || st.drawing->review.feet.size() != 1) { JAGE_CHECK(false); return; }
    const auto& foot = st.drawing->review.feet.front();
    st.selected = {foot.id,{},foot.at};
    rw::Element inspector("VisualElement");
    JAGE_CHECK(rw::thing_inspector(s,inspector));
    auto* clear = inspector.find("road-foot-clear");
    const auto stable = s.active()->doc->find(id)->stable;
    if (!clear || !clear->on_confirm || !s.create_scene("Other",false,g.error,false)) { JAGE_CHECK(false); return; }
    auto& other = *s.active()->doc;
    other.create("Other",{},id,stable == 1 ? 2 : 1);
    clear->set_text("2");
    clear->on_confirm(*clear);
    JAGE_CHECK(!other.find(id)->components.contains("RoadNeeds"));
    st.drag.handle = st.selected;
    st.drag.start = st.selected.at;
    st.drag.active = true;
    rw::gesture(s,{4,30},true);
    JAGE_CHECK(!other.find(id)->components.contains("RoadNeeds") && ed::prefab_world_matrix(s,other,id).at(0,3) == 0);
    JAGE_CHECK(!st.drag.active && st.refresh);
}

JAGE_TEST(road_window, cancelling_a_read_keeps_the_last_plan_and_allows_the_next_refresh) {
    const jage::jobs::ScopedStart pool;
    Project g;
    g.open();
    auto& s = g.session;
    if (!g.write(town_street()) || !s.run("roads.open",Object{{"file",file}}).ok) { JAGE_CHECK(false); return; }
    auto& st = rw::state(s);
    const auto previous = st.drawing;
    s.frame_loop = s.watch_in_background = true;
    const auto request = s.run("roads.open",Object{{"file",file}});
    JAGE_CHECK(request.ok && request.later);
    bool cancelled = false;
    for (const auto& work : s.running_work())
        if (work.title == "Read roads" && work.cancellable) cancelled = s.cancel_work(work.id,g.error);
    JAGE_CHECK(cancelled);
    const jage::test::HangDeadline wait(10);
    while (wait.open() && !s.files_running().empty()) s.tick(0.016f);
    ed::CommandResult answer;
    JAGE_CHECK(request.later && request.later(s,answer) && !answer.ok);
    JAGE_CHECK(s.files_running().empty() && st.drawing == previous);
    st.refresh = true;
    while (wait.open() && st.drawing == previous) s.tick(0.016f);
    JAGE_CHECK(st.drawing && st.drawing != previous && !st.refresh);
    s.frame_loop = s.watch_in_background = false;
}

JAGE_TEST(road_window, a_scene_drop_and_an_inherited_answer_are_independent_undo_steps) {
    Project g;
    g.open();
    auto& s = g.session;
    if (!s.open_scene("main",g.error)) { JAGE_CHECK(false); return; }
    const auto a = tree(s);
    if (!a.valid()) { JAGE_CHECK(false); return; }
    const auto drop = [&]{ return s.run("roads.object",Object{{"id",a.str()},{"at",Array{3,5}}}).ok; };
    const auto placed = [&](float x, float z, bool needs) {
        const auto& doc = *s.active()->doc;
        const auto world = ed::prefab_world_matrix(s,doc,a);
        return doc.find(a) && doc.find(a)->components.contains("RoadNeeds") == needs && world.at(0,3) == x && world.at(2,3) == z;
    };
    JAGE_CHECK(drop() && placed(3,5,true));
    JAGE_CHECK(s.run("edit.undo").ok && placed(0,0,false));
    JAGE_CHECK(s.run("edit.redo").ok && placed(3,5,true));
    s.select({a},a);
    if (!s.run("prefab.create",Object{{"name","Tree"}}).ok) { JAGE_CHECK(false); return; }
    const auto b = created(s.run("prefab.instantiate",Object{{"name","Other"},{"path","prefabs/Tree"}}));
    JAGE_CHECK(b.valid() && s.run("roads.object",Object{{"id",b.str()},{"field","clear"},{"value",0.75}}).ok);
    rw::Drawing drawing;
    rw::snapshot_objects(s,drawing);
    rw::footprints(drawing,g.root);
    JAGE_CHECK(drawing.objects.size() == 2);
    for (const auto& [key,obj] : drawing.objects) {
        JAGE_CHECK(std::abs(rw::field(rw::field(obj.placed,"shape"),"round").as_double()-0.3) < 0.001);
        JAGE_CHECK(!rw::field(obj.placed,"building").as_bool());
        JAGE_CHECK(rw::field(obj.needs,"clear").as_double() == (obj.entity == b.str() ? 0.75 : 0));
        JAGE_CHECK(!obj.baseline.is_null() && rw::field(obj.baseline,"clear").as_double() == 0);
    }
    const auto clearances = [&](double expected) {
        rw::Drawing now;
        rw::snapshot_objects(s,now);
        bool original = false, instance = false;
        for (const auto& entry : now.objects) {
            const auto& obj = entry.second;
            const auto clear = rw::field(obj.needs,"clear").as_double();
            if (obj.entity == a.str()) original = clear == 0;
            if (obj.entity == b.str()) instance = clear == expected;
        }
        return original && instance;
    };
    JAGE_CHECK(s.run("edit.undo").ok && clearances(0));
    JAGE_CHECK(s.run("edit.redo").ok && clearances(0.75));
}

JAGE_TEST(road_window, an_island_too_wide_for_a_measured_street_is_named_without_changing_the_request) {
    rd::Document d;
    path(d,"street",{{0,0},{0,60}});
    d.ways.front().kind = "town-street";
    for (auto& tip : d.ways.front().points) tip.l = tip.r = 3.25;
    d.things.emplace_back(Object{{"id","base"},{"at",Array{0,30}},{"shape",Object{{"box",Array{7,2}}}},
                                 {"needs",Object{{"answer","island"}}}});
    Project g;
    g.open();
    if (!g.write(d) || !g.session.run("roads.open",Object{{"file",file}}).ok) { JAGE_CHECK(false); return; }
    const auto& shown = *rw::state(g.session).drawing;
    const auto* foot = shown.foot("base");
    JAGE_CHECK(foot && foot->answer == rd::RoadAnswer::Island);
    const auto named = [](const std::string& text){ return text.find("Island for base is wider than street") != std::string::npos; };
    JAGE_CHECK(shown.responses.contains("base") && std::ranges::any_of(shown.responses.at("base").issues,named));
    JAGE_CHECK(std::ranges::any_of(shown.checks,[&](const Value& row){
        return rw::str(row,"text").contains("the island needs 7.50 m") && shown.place(row).id == "base";
    }));
}

JAGE_TEST(road_window, the_lowest_two_metres_set_the_outline_and_a_tag_can_change_it) {
    rw::Drawing d;
    auto& obj = d.objects["wall"];
    obj.id = "wall";
    obj.tag = "corner";
    obj.collider = Object{{"shape","Box"},{"size",Array{6,4,1}},{"center",Array{1,2,0}}};
    rw::footprints(d,{});
    JAGE_CHECK(rw::field(obj.placed,"building").as_bool() && rw::position(rw::field(obj.placed,"at")).x == 1);
    d.network.things.emplace_back(Object{{"id","custom"},{"tag","corner"},{"shape",Object{{"round",1}}},{"building",false}});
    rw::footprints(d,{});
    JAGE_CHECK(!rw::field(obj.placed,"building").as_bool() && rw::field(rw::field(obj.placed,"shape"),"round").as_double() == 1);
}

rd::Document town_square() {
    rd::Document d;
    path(d,"avenue",{{0,-60},{0,60}});
    d.ways.back().kind = "town-street";
    path(d,"side",{{0,0},{55,0}});
    d.ways.back().kind = "village-street";
    d.things.emplace_back(Object{{"id","pillar"},{"at",Array{3.2,20}},{"shape",Object{{"round",0.5}}}});
    d.things.emplace_back(Object{{"id","corner"},{"at",Array{-4,-12}},{"shape",Object{{"box",Array{3,6}}}},{"building",true}});
    return d;
}

JAGE_TEST(road_window, labels_and_command_checks_describe_the_road_reaction_in_words) {
    Project g;
    g.open();
    if (!g.write(town_square())) { JAGE_CHECK(false); return; }
    const auto opened = g.session.run("roads.open",Object{{"file",file}});
    const auto& st = rw::state(g.session);
    if (!opened.ok || !st.drawing) { JAGE_CHECK(false); return; }
    const auto& responses = st.drawing->responses;
    JAGE_CHECK(responses.contains("corner") && responses.at("corner").title == "Building corner" &&
               responses.at("corner").answer == "road shifts");
    JAGE_CHECK(responses.contains("pillar") && responses.at("pillar").title == "Pillar" &&
               responses.at("pillar").answer == "rounded kerb");
    const auto& checks = rw::field(opened.value,"checks").as_array();
    JAGE_CHECK(checks.size() == 3 && checks.size() == st.drawing->street_checks.size());
    for (std::size_t i = 0; i < checks.size(); ++i) {
        const auto& text = rw::str(checks[i],"text");
        const auto it = st.drawing->street_checks.find(i);
        JAGE_CHECK(it != st.drawing->street_checks.end() && text == rw::finding_text(st,it->second));
        JAGE_CHECK(!text.contains("step-back") && !text.contains(" round ") && !text.contains("avenue"));
        const auto next = g.session.run("roads.next",Object{{"index",static_cast<std::uint64_t>(i)}});
        JAGE_CHECK(next.ok && rw::str(next.value,"text") == text);
    }
}

JAGE_TEST(road_window, the_square_keeps_the_last_surface_while_the_outline_tracks_the_pointer) {
    const jage::jobs::ScopedStart pool;
    const bool visible = jage::test::windows_allowed();
    Canvas ui(visible);
    const auto d = town_square();
    if (!ui.open(d)) { JAGE_CHECK(false); return; }
    auto& st = rw::state(ui.g.session);
    const auto initial = st.drawing;
    st.map.centre = {4,5};
    st.map.zoom = 14;
    if (!initial || initial->surface.empty() || !initial->responses.contains("pillar")) { JAGE_CHECK(false); return; }
    if (!initial->responses.contains("corner")) { JAGE_CHECK(false); return; }
    const auto& pillar = initial->responses.at("pillar");
    const auto& corner = initial->responses.at("corner");
    JAGE_CHECK(pillar.label == "Pillar: rounded kerb" && corner.label == "Building corner: road shifts");
    JAGE_CHECK(!corner.issues.empty() && pillar.issues.empty());
    const auto west = corner.label_box({-4,-12},{0,0},14,false,160,20);
    const auto east = pillar.label_box({3.2,20},{0,0},14,true,130,20);
    JAGE_CHECK(west.x+west.width < -1.5f*14 && east.x > 3.5f*14);
    JAGE_CHECK(ui.send("down",{3.2,20}) && ui.send("up",{3.2,20}) && ui.frame());
    const auto* heading = ui.get("road-reaction");
    const auto* automatic = ui.get("road-answer-auto");
    JAGE_CHECK(heading && heading->text() == "How the road reacts" && !ui.get("road-language"));
    JAGE_CHECK(automatic && automatic->text() == "By itself: rounded kerb" && automatic->has_class("jage-row--selected"));
    for (const auto* id : {"road-foot-clear","road-foot-lane"}) {
        const auto* field = ui.get(id);
        JAGE_CHECK(field && field->tooltip().contains("metres"));
    }
    const auto* first = ui.get("road-check-0-label");
    if (!first) { JAGE_CHECK(false); return; }
    const auto shows = [&](const char* id, const char* text) {
        const auto* e = ui.get(std::string(id)+"-label");
        return e && e->text() == text && e->has_class("jage-road-finding") && e->type() == "Label" &&
               e->style().text_align == jage::ui::TextAlign::Left && e->box().world.width > 0 &&
               std::abs(e->box().world.x-first->box().world.x) < 0.01f;
    };
    JAGE_CHECK(shows("road-check-0","At 48 m on Town Street 1, the building corner blocks the lane, so the road must shift sideways."));
    JAGE_CHECK(shows("road-check-1","At 80 m on Town Street 1, the pillar extends into the lane and needs a rounded kerb."));
    JAGE_CHECK(shows("road-check-2","At 48 m on Town Street 1, the building corner leaves 0.12 m of pavement where pedestrians need 0.80 m."));
    ui.still("town-square");
    JAGE_CHECK(ui.click("road-check-1") && st.selected.id == "pillar");
    JAGE_CHECK(ui.send("down",{3.2,20}));
    jage::core::reset_frame_load_waits();
    const auto measure = [&] {
        if (std::abs(st.drag.now.x) < 0.001) JAGE_CHECK(ui.send("move",{3.2,20}) && ui.frame());
        const auto start = p::monotonic_ns();
        for (int i = 1; i <= 60; ++i) {
            const double x = 3.2*(1-i/60.);
            jage::core::FrameThread frame("drag road foot");
            JAGE_CHECK(ui.send("move",{x,20}) && ui.frame());
            JAGE_CHECK(st.drag.active && std::abs(st.drag.now.x-x) < 0.001 && st.drawing == initial);
            JAGE_CHECK(!st.finished || !st.finished->surface.empty());
        }
        return static_cast<double>(p::monotonic_ns()-start)/6e7;
    };
    if (visible) jage::test::timing_bound("Town square GUI drag at 1440p",jage::test::Bound::AtMost,1000./60,"ms",measure);
    else (void)measure();
    const jage::test::HangDeadline wait(20);
    while (st.pending && wait.open()) JAGE_CHECK(ui.frame());
    JAGE_CHECK(st.finished && st.finished->responses.at("pillar").answer == "traffic island");
    const auto side_line = [](const rw::Drawing& drawing) {
        double edge = 0;
        for (const auto& run : drawing.surface) if (run.material == rd::StreetMaterial::paint)
            for (const auto& pt : run.points) if (pt.x > 30 && pt.x < 50) edge = std::max(edge,pt.z);
        return edge;
    };
    const double edge = side_line(*initial);
    JAGE_CHECK(edge > 0 && st.finished && std::abs(side_line(*st.finished)-edge) < 0.001);
    JAGE_CHECK(jage::core::frame_load_waits().count == 0);
    const auto before = ui.g.bytes();
    JAGE_CHECK(ui.send("up",{0,20}));
    while (st.drawing == initial && wait.open()) JAGE_CHECK(ui.frame());
    JAGE_CHECK(st.drawing != initial && st.drawing->responses.at("pillar").answer == "traffic island");
    if (!visible) ui.g.round_trip(before);
}

JAGE_TEST(road_window, toolbar_and_canvas_edits_have_one_file_step_each) {
    const jage::jobs::ScopedStart pool;
    Canvas ui(jage::test::windows_allowed());
    rd::Document d;
    path(d,"road",{{0,0},{25,0},{50,0}});
    path(d,"branch",{{10,10},{10,40}});
    if (!ui.open(d)) { JAGE_CHECK(false); return; }
    const auto& st = rw::state(ui.g.session);
    ui.apply("road-tool-lift",{25,0},{25,-3});
    const auto* lifted = st.drawing->way("road");
    JAGE_CHECK(lifted && lifted->points[1].y == 3);
    ui.apply("road-tool-widen",{25,0},{25,5});
    const auto* widened = st.drawing->way("road");
    JAGE_CHECK(widened && widened->points[1].r == 5);
    ui.apply("road-tool-join",{10,10},{10,0});
    const auto* joined = st.drawing->way("branch");
    JAGE_CHECK(joined && rw::str(joined->from,"on") == "road" && joined->points.front().at.z == 0);
    ui.apply("road-tool-split",{25,0},{25,0});
    ui.apply("road-tool-roundabout",{40,0},{40,0});
    JAGE_CHECK(ui.click("road-tool-draw") && ui.send("down",{5,0}) && ui.send("up",{5,0}));
    const auto before = ui.g.bytes();
    JAGE_CHECK(ui.send("down",{5,-35}) && ui.send("up",{5,-35}));
    const jage::test::HangDeadline wait(10);
    do { JAGE_CHECK(ui.frame()); } while (wait.open() && (ui.g.bytes() == before || !ui.g.session.files_running().empty()));
    ui.history(before);
    rd::Problems issues;
    JAGE_CHECK(rd::read(ui.g.bytes(),d,issues) && d.ways.size() == 5 && d.nodes.size() == 1);
    if (!d.nodes.empty()) JAGE_CHECK(rw::str(d.nodes.front(),"as") == "roundabout");
}

JAGE_TEST(road_window, survey_button_restores_the_original_position) {
    rd::SurveyResult input;
    Canvas ui(jage::test::windows_allowed());
    rd::Document hand;
    hand.base = {base};
    if (!survey(input,1) || !ui.g.write(input.base,base) || !ui.open(hand)) { JAGE_CHECK(false); return; }
    const auto before = ui.g.bytes();
    jage::assets::Image plan;
    plan.width = 1200;
    plan.height = 800;
    plan.pixels.resize(plan.width*plan.height*4);
    for (std::uint32_t y = 0; y < plan.height; ++y) for (std::uint32_t x = 0; x < plan.width; ++x) {
        const auto i = (y*plan.width+x)*4;
        const bool road = (y >= 383 && y < 417) || (y >= 400 && x >= 613 && x < 647);
        const bool grid = x%100 == 0 || y%100 == 0;
        const std::uint8_t shade = road ? 160 : grid ? 105 : 72;
        plan.pixels[i] = plan.pixels[i+1] = plan.pixels[i+2] = shade;
        plan.pixels[i+3] = 255;
    }
    JAGE_CHECK(p::write_file(p::join(ui.g.root,"roads/plan.png"),jage::assets::encode_png(plan)));
    JAGE_CHECK(ui.g.session.run("roads.photograph",Object{{"file","roads/plan.png"},{"corners",Array{-10,-40,110,40}}}).ok);
    const jage::test::HangDeadline loading(10);
    do { JAGE_CHECK(ui.frame()); } while (loading.open() && !rw::state(ui.g.session).photograph);
    JAGE_CHECK(rw::state(ui.g.session).photograph && ui.click("road-next"));
    const auto* check = ui.get("road-check-0");
    const auto* check_text = ui.get("road-check-0-label");
    JAGE_CHECK(check && check_text && !check->tooltip().empty() && check_text->text().starts_with("Check the estimated corners at Junction") &&
               check_text->text().ends_with("against the photograph.") && !check_text->text().contains(check->tooltip()));
    ui.apply("road-tool-move",{50,0},{53,0});
    ui.still("survey");
    const auto& st = rw::state(ui.g.session);
    const auto* title = ui.get("road-title");
    JAGE_CHECK(title && title->tooltip() == st.selected.id && !title->text().contains(st.selected.id));
    const auto* entry = ui.get("road-way-"+st.selected.way);
    JAGE_CHECK(entry && entry->tooltip() == st.selected.way && entry->text().starts_with("Town Street, ") && entry->text().ends_with(" of 3"));
    for (const auto* id : {"road-choice-from","road-choice-to"}) {
        const auto* box = ui.get(id);
        JAGE_CHECK(box && !box->tooltip().empty() && box->attribute("choices").contains("Point 1 (0 m)") &&
                   !box->attribute("choices").contains(box->tooltip()));
    }
    const auto* left = ui.get("road-edge-left");
    const auto* right = ui.get("road-edge-right");
    JAGE_CHECK(left && left->text() == "Left: 0 m, survey 2020, filled");
    JAGE_CHECK(right && right->text() == "Right: 0 m, survey 2020, filled");
    const auto* back = ui.get("road-take-at");
    JAGE_CHECK(back && back->text().ends_with("Go back to the survey"));
    const auto vertices = [&] {
        jage::ui::DrawList out;
        if (auto* map = ui.get("road-map"); map && map->on_paint) map->on_paint(*map,out,map->box().world);
        return out.vertices().size();
    };
    const auto plain = vertices();
    std::string previous;
    int seen = 0;
    for (const auto& area : input.base.areas) {
        const auto& ends = rw::field(area,"holds").as_array();
        for (std::size_t i = 0; i < ends.size(); ++i) {
            const auto way = [&](std::size_t n) {
                const auto& end = ends[n%ends.size()].as_string();
                return end.substr(0,end.find('.'));
            };
            const auto pair = way(i)+"|"+way(i+1);
            auto* field = ui.get("road-number-"+pair);
            if (!field || !field->document()) continue;
            const auto* label = ui.get("road-label-"+pair);
            JAGE_CHECK(label && label->text().contains(" / ") && previous != label->text());
            if (label) previous = label->text();
            field->document()->focus(field);
            JAGE_CHECK(vertices() > plain);
            field->document()->focus(nullptr);
            JAGE_CHECK(vertices() == plain);
            ++seen;
        }
    }
    JAGE_CHECK(seen == 2);
    JAGE_CHECK(ui.click("road-take-at"));
    const jage::test::HangDeadline wait(10);
    while (ui.g.bytes() != before && wait.open()) JAGE_CHECK(ui.frame());
    JAGE_CHECK(ui.g.bytes() == before);
}

JAGE_TEST(road_window, the_first_two_clicks_snap_on_ground_that_has_no_road_yet) {
    const jage::jobs::ScopedStart pool;
    for (const bool climb : {false,true}) {
        Canvas ui(false);
        if (!ui.open({})) { JAGE_CHECK(false); return; }
        auto& st = rw::state(ui.g.session);
        auto empty = std::make_shared<rw::Drawing>();
        rw::snapshot_objects(ui.g.session,*empty);
        empty->ground = [](rd::XZ){ return 0.; };
        empty->worker_ground = []() -> rd::Ground { return [](rd::XZ at){ return at.x+2*at.z; }; };
        st.drawing = empty;
        JAGE_CHECK(ui.g.session.run("roads.tool",Object{{"tool","draw"},{"snap",climb ? "climb" : "contour"}}).ok);
        JAGE_CHECK(ui.frame() && ui.send("down",{0,0}) && ui.send("up",{0,0}));
        JAGE_CHECK(ui.send("down",{50,0}) && ui.send("up",{50,0}));
        const jage::test::HangDeadline wait(10);
        while (st.drawing == empty && wait.open()) JAGE_CHECK(ui.frame());
        if (!st.drawing || st.drawing->network.ways.size() != 1) { JAGE_CHECK(false); return; }
        const auto tip = st.drawing->network.ways.front().points.back().at;
        JAGE_CHECK(std::abs(tip.x-(climb ? 10 : 40)) < 0.001 && std::abs(tip.z-(climb ? 20 : -20)) < 0.001);
    }
}

JAGE_TEST(road_window, five_hundred_ways_keep_the_last_mesh_without_a_frame_wait) {
    const jage::jobs::ScopedStart pool;
    Canvas ui(jage::test::windows_allowed());
    rd::Document d;
    for (int i = 0; i < 500; ++i) {
        const double z = i*10.;
        path(d,"w"+std::to_string(i),{{0,z},{40,z},{80,z}});
    }
    if (!ui.open(d)) { JAGE_CHECK(false); return; }
    auto& st = rw::state(ui.g.session);
    const auto drag = [&] {
        const auto initial = st.drawing;
        auto* map = ui.get("road-map");
        if (!initial || initial->paths.size() != 500 || !map || !map->on_paint) { JAGE_CHECK(false); return jage::test::TimingMeasure{}; }
        jage::ui::DrawList out;
        map->on_paint(*map,out,map->box().world);
        const auto start = p::monotonic_ns();
        for (int i = 0; i < 30; ++i) {
            out.clear();
            map->on_paint(*map,out,map->box().world);
        }
        const auto idle = static_cast<double>(p::monotonic_ns()-start)/3e7;
        JAGE_CHECK(!out.vertices().empty() && ui.send("down",{40,0}));
        jage::core::reset_frame_load_waits();
        const auto began = p::monotonic_ns();
        auto last = began;
        for (int i = 1; i <= 60; ++i) {
            if (i == 60) last = p::monotonic_ns();
            jage::core::FrameThread frame("road drag");
            JAGE_CHECK(ui.send("move",{40,i*0.05}) && ui.frame());
            JAGE_CHECK(st.drawing == initial && st.drag.active);
        }
        const auto frames_end = p::monotonic_ns();
        JAGE_CHECK(jage::core::frame_load_waits().count == 0);
        const jage::test::HangDeadline wait(10);
        while (st.pending && wait.open()) JAGE_CHECK(ui.frame());
        const auto end = p::monotonic_ns();
        JAGE_CHECK(st.finished && !st.pending && st.finished->paths.size() == 500);
        JAGE_CHECK(jage::core::frame_load_waits().count == 0);
        const double mean = static_cast<double>(frames_end-began)/6e7, settle = static_cast<double>(end-last)/1e6;
        if (st.finished) {
            const auto* changed = st.finished->way("w0");
            JAGE_CHECK(changed && std::abs(changed->points[1].at.z-3) < 0.001);
        }
        auto& s = ui.g.session;
        const bool background = s.watch_in_background;
        s.watch_in_background = true;
        const auto release = p::monotonic_ns();
        {
            jage::core::FrameThread frame("road release");
            JAGE_CHECK(ui.send("up",{40,3}));
        }
        JAGE_CHECK(st.drawing == initial);
        const jage::test::HangDeadline publish(10);
        while (st.drawing == initial && publish.open()) JAGE_CHECK(ui.frame());
        const double saved = static_cast<double>(p::monotonic_ns()-release)/1e6;
        JAGE_CHECK(st.drawing && st.drawing != initial && st.drawing->paths.size() == 500);
        const auto* changed = st.drawing ? st.drawing->way("w0") : nullptr;
        JAGE_CHECK(changed && std::abs(changed->points[1].at.z-3) < 0.001);
        JAGE_CHECK(jage::core::frame_load_waits().count == 0);
        const auto undo = s.run("edit.undo");
        JAGE_CHECK(undo.ok && finish(s,undo));
        const jage::test::HangDeadline restore(10);
        do { JAGE_CHECK(ui.frame()); } while (restore.open() && (st.refresh || !s.files_running().empty()));
        s.watch_in_background = background;
        char text[192];
        std::snprintf(text,sizeof text,"1440p frame %.3f ms, last move to mesh %.3f ms, release %.3f ms, idle paint %.3f ms",mean,settle,saved,idle);
        return jage::test::TimingMeasure{mean <= 1000./60 && settle <= 100 && saved <= 100 && idle < 1,text};
    };
    std::string reference;
    if (p::get_env("JAGE_ROAD_REFERENCE",reference) && reference == "1")
        jage::test::timing_holds("Roads drag at 1440p","60 fps, mesh and release within 100 ms each and idle paint under 1 ms",drag);
    else std::printf("    %s\n",drag().figures.c_str());
}
JAGE_TEST(road_window, bridge_choices_follow_the_kind_and_the_builder_after_reset) {
    for (const bool explicit_edge : {false,true}) {
        Canvas ui(false);
        rd::Document d;
        path(d,"span",{{0,0},{30,0}});
        auto kind = *rd::find_kind("lane");
        kind.name = "narrow";
        kind.extra.emplace_back("bridgeKind","timber");
        if (explicit_edge) kind.extra.emplace_back("railing","railing");
        d.ways.front().kind = kind.name;
        d.stretches.emplace_back(Object{{"id","deck"},{"on","span"},{"from","p1"},{"to","p2"},{"as","bridge"}});
        if (!p::create_directories(p::join(ui.g.root,"roads/kinds")) ||
            !p::write_text(p::join(ui.g.root,"roads/kinds/narrow.waykind.json"),rd::write_kind(kind)) || !ui.open(d)) {
            JAGE_CHECK(false);
            return;
        }
        const auto selected = [&](std::string_view id, std::size_t i){
            const auto* box = ui.get(id);
            return box && box->selected_index() == i;
        };
        const auto choose = [&](std::string_view id, std::size_t i){
            auto* box = ui.get(id);
            if (!box || !box->on_change) return false;
            box->set_selected_index(i);
            box->on_change(*box);
            return ui.frame();
        };
        const std::size_t edge = explicit_edge ? 1u : 3u;
        JAGE_CHECK(selected("road-choice-bridgeKind",3) && selected("road-choice-railing",edge));
        const auto* builders = ui.get("road-choice-bridgeKind");
        const auto* edges = ui.get("road-choice-railing");
        JAGE_CHECK(builders && builders->attribute("choices") == "Slab,Beams,Stone arch,Timber,Steel beams");
        JAGE_CHECK(edges && edges->attribute("choices") == "Guard rail,Railing,Wall,Fence,None");
        const auto before = ui.g.bytes();
        JAGE_CHECK(choose("road-choice-bridgeKind",2) && selected("road-choice-railing",explicit_edge ? 1u : 2u));
        ui.history(before);
        const auto arch = ui.g.bytes();
        JAGE_CHECK(ui.click("road-reset-bridgeKind") && ui.g.bytes() == before);
        ui.history(arch);
        JAGE_CHECK(selected("road-choice-bridgeKind",3) && selected("road-choice-railing",edge));
        JAGE_CHECK(choose("road-choice-railing",0) && selected("road-choice-railing",0));
        ui.history(before);
        const auto rail = ui.g.bytes();
        JAGE_CHECK(ui.click("road-reset-railing") && ui.g.bytes() == before);
        ui.history(rail);
        JAGE_CHECK(selected("road-choice-railing",edge));
    }
}

JAGE_TEST(road_window, a_lane_for_trams_remains_a_street) {
    Canvas ui(false);
    rd::Document d;
    path(d,"street",{{0,0},{80,0}});
    auto kind = *rd::find_kind("lane");
    kind.name = "tram";
    kind.strips.push_back({"lane","rail","both",3.6,0,{}});
    d.ways.front().kind = kind.name;
    if (!p::create_directories(p::join(ui.g.root,"roads/kinds")) ||
        !p::write_text(p::join(ui.g.root,"roads/kinds/tram.waykind.json"),rd::write_kind(kind)) || !ui.open(d)) {
        JAGE_CHECK(false);
        return;
    }
    JAGE_CHECK(!ui.get("road-train") && !rd::railway_kind(&kind) && rd::railway_kind(rd::find_kind("railway")));
}

JAGE_TEST(road_window, railway_inspector_dispatches_and_previews_a_train) {
    Canvas ui(false);
    rd::Document d;
    path(d,"line",{{0,0},{80,0},{240,0}});
    d.ways.front().kind = "railway";
    if (!ui.open(d) || !ui.click("road-train")) { JAGE_CHECK(false); return; }
    const auto confirm = [&](std::string_view id, const char* text) {
        auto* e = ui.get(id);
        if (!e || !e->on_confirm) return false;
        e->set_text(text);
        e->on_confirm(*e);
        return ui.frame() && ui.frame();
    };
    auto* material = ui.get("road-choice-wooden");
    if (!material || !material->on_change) { JAGE_CHECK(false); return; }
    material->set_selected_index(1);
    material->on_change(*material);
    JAGE_CHECK(ui.frame() && ui.frame());
    JAGE_CHECK(confirm("road-number-cars","3"));
    JAGE_CHECK(confirm("road-number-speed","72"));
    JAGE_CHECK(confirm("road-stops","[100]"));
    JAGE_CHECK(confirm("road-number-preview","7"));
    const auto before = ui.g.bytes();
    auto* box = ui.get("road-choice-platform");
    if (!box || !box->on_change) { JAGE_CHECK(false); return; }
    box->set_selected_index(1);
    box->on_change(*box);
    JAGE_CHECK(ui.frame() && ui.frame());
    const auto& st = rw::state(ui.g.session);
    JAGE_CHECK(st.rail_seconds == 7 && st.drawing->rail_checks.empty());
    auto stale = ui.g.session.run("roads.control",Object{{"handle",999999},{"way","line"},{"field","gates"},{"on",false},{"seconds",7}});
    JAGE_CHECK(!stale.ok && stale.error.find("handle") != std::string::npos);
    const auto& groups = st.drawing->paths.at("line").rails;
    JAGE_CHECK(groups.size() > 5);
    for (const auto& group : groups) {
        JAGE_CHECK(!group.lines.empty() && group.lines.size() <= 64);
        for (const auto& stroke : group.lines)
            JAGE_CHECK(stroke.a.x >= group.low.x && stroke.b.x <= group.high.x);
    }
    if (st.drawing->routes.size() != 1) { JAGE_CHECK(false); return; }
    const auto& route = st.drawing->routes.front();
    JAGE_CHECK(route.service.cars == 3 && route.motion(7).travel == 100 && route.motion(7).speed == 0);
    JAGE_CHECK(st.drawing->railway.tracks.front().wooden);
    JAGE_CHECK(st.drawing->railway.tracks.front().platforms.size() == 1);
    ui.g.round_trip(before);
}

JAGE_TEST(road_window, choose_two_stretches_in_the_inspector_then_drag_the_profile) {
    Canvas ui(false);
    rd::Document d;
    path(d,"hill",{{0,0},{40,0},{80,0},{120,0},{160,0}});
    path(d,"lane",{{80,0},{80,40}});
    d.ways.back().from = Object{{"on","hill"},{"at","p3"},{"join","mouth"}};
    if (!ui.open(d)) { JAGE_CHECK(false); return; }
    const auto choose = [&](std::string_view id, std::size_t index) {
        auto* e = ui.get(id);
        if (!e || !e->on_change) return false;
        e->set_selected_index(index);
        e->on_change(*e);
        return ui.frame();
    };
    JAGE_CHECK(choose("road-choice-to",1));
    auto before = ui.g.bytes();
    JAGE_CHECK(ui.click("road-as-bridge"));
    ui.g.round_trip(before);
    JAGE_CHECK(ui.frame() && ui.frame());
    JAGE_CHECK(choose("road-choice-to",4) && choose("road-choice-from",3));
    before = ui.g.bytes();
    JAGE_CHECK(ui.click("road-as-tunnel"));
    ui.g.round_trip(before);
    JAGE_CHECK(ui.frame() && ui.frame());
    rd::Problems issues;
    JAGE_CHECK(rd::read(ui.g.bytes(),d,issues) && d.stretches.size() == 2);
    for (const auto& span : d.stretches) {
        const auto bridge = rw::str(span,"as") == "bridge";
        JAGE_CHECK(rw::str(span,"from") == (bridge ? "p1" : "p4") && rw::str(span,"to") == (bridge ? "p2" : "p5"));
    }
    before = ui.g.bytes();
    if (auto* speed = ui.get("road-number-speed"); speed && speed->on_confirm) {
        speed->set_text("45");
        speed->on_confirm(*speed);
    } else { JAGE_CHECK(false); return; }
    JAGE_CHECK(ui.frame());
    ui.history(before);
    const auto changed = ui.g.bytes();
    JAGE_CHECK(ui.click("road-reset-speed") && ui.g.bytes() == before);
    ui.history(changed);
    auto* plot = ui.get("road-height");
    if (!plot || !plot->on_pointer) { JAGE_CHECK(false); return; }
    const auto r = plot->box().world;
    jage::ui::PointerEventRef event;
    event.x = r.x+48+(r.width-64)*0.5f;
    event.y = r.y+24+(r.height-46)*0.5f;
    event.kind = "down";
    plot->on_pointer(*plot,event);
    event.y -= 24;
    event.kind = "move";
    plot->on_pointer(*plot,event);
    event.kind = "up";
    plot->on_pointer(*plot,event);
    ui.g.round_trip(before);
    JAGE_CHECK(ui.frame() && ui.frame());
    const auto& st = rw::state(ui.g.session);
    const auto* hill = st.drawing->way("hill");
    JAGE_CHECK(hill && hill->points[2].y.value_or(0) > 0);
    for (const auto* key : {"ground","road","cut","fill"}) {
        const auto* swatch = ui.get(std::string("road-swatch-")+key);
        JAGE_CHECK(swatch && swatch->has_class(std::string("jage-road-key-")+key) && swatch->box().world.width > 0);
    }
    const auto* hint = ui.get("road-height-hint");
    JAGE_CHECK(hint && hint->text() == "Drag a point to change height" && hint->box().world.x > r.x+r.width*0.5f);
    ui.still("profile");
}
JAGE_TEST(road_window, finishing_one_conflict_keeps_the_other_and_new_evidence) {
    rd::Document input, hand;
    hand.base = {base};
    path(input,"street",{{0,0},{100,0}});
    Value conflict = Object{{"from",10},{"to",20},{"distance",1},{"side","left"},{"source","plan"},
                            {"year",2020},{"other","photo"},{"otherYear",2021}};
    Value second = conflict;
    second.set("side","right");
    input.ways[0].extra.emplace_back("disagreements",Array{conflict,second});
    const auto review = rd::survey_review(input,hand);
    if (review.size() != 2) { JAGE_CHECK(false); return; }
    const auto id = rw::str(review.front(),"id");
    rd::Problems issues;
    JAGE_CHECK(!id.empty() && rd::edit(hand,Object{{"op","done"},{"on","street"},{"id",id}},issues,{},std::span(&input,1)));
    const auto remaining = rd::survey_review(input,hand);
    JAGE_CHECK(remaining.size() == 1 && rw::str(remaining.front(),"side") == "right");
    input.ways[0].extra.front().second.as_array().front().set("otherYear",2022);
    JAGE_CHECK(rd::survey_review(input,hand).size() == 2);
}

JAGE_TEST(road_window, a_rejected_join_keeps_the_file_unchanged) {
    Project g;
    rd::Document d;
    path(d,"arm",{{0,0},{100,0}});
    g.open();
    JAGE_CHECK(g.write(d) && g.session.run("roads.open",Object{{"file",file}}).ok);
    const auto before = g.bytes();
    const Array steps{Object{{"op","move"},{"on","arm.p1"},{"at",Array{1,1}}},
                      Object{{"op","set"},{"on","arm"},{"set",Object{{"from","absent"}}}}};
    JAGE_CHECK(!g.session.run("roads.edit",Object{{"file",file},{"edit",Object{{"op","batch"},{"steps",steps}}}}).ok);
    JAGE_CHECK(g.bytes() == before);
}
}  // namespace
