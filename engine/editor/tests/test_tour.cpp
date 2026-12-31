// The first start's tour: tour.json, tour.*, the per-user state and the coach mark (manual 14, "The tour").
#include <cstdio>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/docking.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/templates.hpp"
#include "jage/editor/tour.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace {
namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> members) {
    j::Object o;
    for (const auto& [k, v] : members) o.emplace_back(k, v);
    return j::Value(std::move(o));
}
// a project with its scene open and the tour's state in a file of the test's own
struct TourProject {
    jage::test::TempDir dir{"tour", false};
    std::string project, state, before;
    bool had = false;
    TourProject() {
        project = p::join(dir.path(), "Demo");
        state = p::join(dir.path(), "user/editor-state.json");
        std::string error;
        if (!jage::scene::Project::create(project, "demo", error)) std::printf("    %s\n", error.c_str());
        had = p::get_env("JAGE_EDITOR_STATE", before);
        (void)p::set_env("JAGE_EDITOR_STATE", state);
    }
    ~TourProject() { (void)(had ? p::set_env("JAGE_EDITOR_STATE", before) : p::unset_env("JAGE_EDITOR_STATE")); }
    TourProject(const TourProject&) = delete;
    TourProject& operator=(const TourProject&) = delete;
};
bool open(ed::Session& s, const TourProject& t) {
    std::string error;
    s.autosave_enabled = false;
    const bool ok = s.open_project(t.project, error) && s.run("scene.open", obj({{"name", j::Value("main")}})).ok;
    if (!ok) std::printf("    %s\n", error.c_str());
    return ok;
}
struct Status {
    bool active = false, done = false;
    std::int64_t step = 0, count = 0;
    std::string anchor, advance;
};
Status status(ed::Session& s) {
    const ed::CommandResult r = s.run("tour.status");
    Status out;
    if (!r.ok) return out;
    out.active = r.value.find("active")->as_bool();
    out.done = r.value.find("done")->as_bool();
    out.step = r.value.find("step")->as_int();
    out.count = r.value.find("count")->as_int();
    out.anchor = r.value.find("anchor")->as_string();
    out.advance = r.value.find("advance")->as_string();
    return out;
}
const jage::ui::Element* named(ed::EditorApp& app, std::string_view name) { return app.main_window().doc->root().find(name); }
}  // namespace

JAGE_TEST(tour, the_steps_run_in_order_and_wait_for_play_its_end_and_an_edit) {
    const TourProject t;
    ed::Session s;
    JAGE_CHECK(open(s, t));
    const std::vector<ed::TourStep> steps = ed::tour_steps(s);
    JAGE_CHECK(steps.size() == 7 && steps[0].anchor == "viewport" && steps[1].advance == "play" && steps[2].advance == "stop" && steps[3].advance == "edit");
    Status st = status(s);
    JAGE_CHECK(!st.active && !st.done && st.step == 0 && st.count == 7);
    JAGE_CHECK(!s.run("tour.next").ok);
    JAGE_CHECK(s.run("tour.start").ok);
    st = status(s);
    JAGE_CHECK(st.active && st.step == 1 && st.anchor == "viewport" && st.advance == "next");
    JAGE_CHECK(s.run("tour.next").ok && status(s).step == 2 && status(s).anchor == "play-toggle");
    // Next is not the only way on: step 2 waits for play mode, step 3 for its end, step 4 for an edit
    JAGE_CHECK(status(s).step == 2);
    JAGE_CHECK(s.run("play.start").ok && status(s).step == 3);
    JAGE_CHECK(status(s).step == 3);
    JAGE_CHECK(s.run("play.stop").ok && status(s).step == 4);
    JAGE_CHECK(s.run("entity.create").ok && status(s).step == 5);
    JAGE_CHECK(s.run("tour.back").ok && status(s).step == 4 && s.run("tour.next").ok && status(s).step == 5);
    JAGE_CHECK(s.run("tour.next").ok && status(s).step == 6 && steps[5].show == "build");
    JAGE_CHECK(s.run("tour.next").ok && status(s).step == 7);
    JAGE_CHECK(s.run("tour.next").ok);
    st = status(s);
    JAGE_CHECK(!st.active && st.done && st.advance.empty());
    std::string text;
    JAGE_CHECK(p::read_text(t.state, text) && text.find("\"done\": true") != std::string::npos);
}

JAGE_TEST(tour, a_skipped_tour_does_not_start_by_itself_again_and_tour_start_brings_it_back) {
    const TourProject t;
    ed::UserState::Tour fresh;
    JAGE_CHECK(ed::tour_starts_by_itself(true, false, fresh));
    JAGE_CHECK(!ed::tour_starts_by_itself(false, false, fresh) && !ed::tour_starts_by_itself(true, true, fresh));
    {
        ed::Session s;
        JAGE_CHECK(open(s, t));
        JAGE_CHECK(!ed::tour_user_state(s).known);
        JAGE_CHECK(s.run("tour.start").ok && s.run("tour.next").ok && s.run("tour.skip").ok);
        JAGE_CHECK(status(s).done && !status(s).active);
    }
    // the next session of the same user reads the skip and leaves the tour alone
    ed::Session again;
    JAGE_CHECK(open(again, t));
    const ed::UserState::Tour stored = ed::tour_user_state(again);
    JAGE_CHECK(stored.known && stored.done);
    JAGE_CHECK(!ed::tour_starts_by_itself(true, false, stored));
    JAGE_CHECK(again.run("tour.start").ok && status(again).step == 1 && status(again).active);
}

JAGE_TEST(tour, a_headless_run_starts_no_tour_and_shows_the_coach_once_a_command_starts_it) {
    const TourProject t;
    const jage::test::TempDir home("tour-home", false);
    JAGE_CHECK(p::set_env("JAGE_EXPORT_HOME", home.path()));
    ed::Session s;
    s.autosave_enabled = false;
    s.persons_run = true;
    ed::EditorApp app(s, true);
    std::string error;
    const bool started = app.init(error) && app.open_project(t.project, error) && app.frame(0.016f);
    if (!started) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(started);
    if (started) {
        JAGE_CHECK(!ed::tour_user_state(s).known && named(app, "tour-coach") == nullptr);
        JAGE_CHECK(s.run("tour.start").ok && app.frame(0.016f));
        JAGE_CHECK(named(app, "tour-coach") != nullptr && named(app, "tour-outline") != nullptr && named(app, "tour-next") != nullptr);
        JAGE_CHECK(named(app, "tour-count") != nullptr && named(app, "tour-count")->text() == "1 of 7");
        JAGE_CHECK(named(app, "tour-outline")->attribute("anchor") == "viewport");
        JAGE_CHECK(s.run("tour.next").ok && app.frame(0.016f) && named(app, "tour-count")->text() == "2 of 7");
        // every panel group shows the "?" of its active panel
        std::size_t helps = 0;
        for (const ed::PanelInfo& info : ed::panel_infos())
            if (named(app, "help-" + std::string(info.id)) != nullptr) ++helps;
        JAGE_CHECK(helps > 0);
        JAGE_CHECK(s.run("tour.skip").ok && app.frame(0.016f) && named(app, "tour-coach") == nullptr);
    }
    JAGE_CHECK(p::unset_env("JAGE_EXPORT_HOME"));
}

JAGE_TEST(tour, every_panel_names_a_chapter_the_manual_has) {
    jage::platform::set_batch_mode(true);
    ed::Session s;
    JAGE_CHECK(ed::panel_chapter("sequencer") == 54);
    for (const ed::PanelInfo& info : ed::panel_infos()) {
        const int chapter = ed::panel_chapter(info.id);
        JAGE_CHECK(s.run("help.manual", j::Value(j::Object{{"panel", j::Value(info.id)}})).ok);
        const ed::CommandResult r = s.run("help.manual", j::Value(j::Object{{"chapter", j::Value(chapter)}}));
        if (!r.ok) std::printf("    the panel %.*s: chapter %d: %s\n", static_cast<int>(info.id.size()), info.id.data(), chapter, r.error.c_str());
        JAGE_CHECK(chapter > 0 && r.ok);
    }
}

// Bug: a person's stored tour brought up the Build panel and drew the coach in runs no person started.
JAGE_TEST(tour, a_stored_tour_acts_in_no_run_that_did_not_start_it) {
    const TourProject t;
    JAGE_CHECK(p::create_directories(std::string(p::parent_path(t.state))) && p::write_text(t.state, "{\"tour\": {\"done\": false, \"step\": 6}}\n"));
    const jage::test::TempDir home("tour-home", false);
    JAGE_CHECK(p::set_env("JAGE_EXPORT_HOME", home.path()));
    for (const bool persons_run : {false, true}) {
        ed::Session s;
        s.autosave_enabled = false;
        s.persons_run = persons_run;
        ed::EditorApp app(s, true);
        std::string error;
        const bool started = app.init(error) && app.open_project(t.project, error) && app.frame(0.016f) && app.frame(0.016f);
        if (!started) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(started);
        if (!started) continue;
        JAGE_CHECK(!app.layout().contains("build"));
        JAGE_CHECK(named(app, "tour-coach") == nullptr && named(app, "tour-outline") == nullptr);
        const Status st = status(s);
        JAGE_CHECK(st.active && st.step == 6);
    }
    std::string text;
    JAGE_CHECK(p::read_text(t.state, text));
    j::Value stored;
    j::ParseError bad;
    JAGE_CHECK(j::parse(text, stored, bad));
    const j::Value* tour = stored.find("tour");
    const j::Value *done = tour != nullptr ? tour->find("done") : nullptr, *step = tour != nullptr ? tour->find("step") : nullptr;
    JAGE_CHECK(done != nullptr && !done->as_bool() && step != nullptr && step->as_int() == 6 && tour->find("title") == nullptr);
    JAGE_CHECK(p::unset_env("JAGE_EXPORT_HOME"));
}

// Bug: a second editor of the same user wrote its cached tour over the first one's skip and dropped what else the file held.
JAGE_TEST(tour, two_editors_of_one_user_keep_each_others_end_of_the_tour) {
    const TourProject t;
    ed::Session a, b;
    JAGE_CHECK(open(a, t) && open(b, t));
    JAGE_CHECK(b.run("tour.start").ok && status(a).active && status(a).step == 1);
    JAGE_CHECK(a.run("tour.skip").ok && status(a).done);
    j::Value doc;
    j::ParseError perr;
    std::string text;
    JAGE_CHECK(p::read_text(t.state, text) && j::parse(text, doc, perr));
    doc.set("other", j::Value(std::int64_t{7}));
    JAGE_CHECK(p::write_text(t.state, j::write(doc) + "\n"));
    JAGE_CHECK(b.run("tour.next").ok);
    const Status st = status(b);
    JAGE_CHECK(st.done && !st.active);
    JAGE_CHECK(p::read_text(t.state, text) && j::parse(text, doc, perr) && doc.find("other") != nullptr && doc.find("tour")->find("done")->as_bool());
    // tour.start still starts it again
    JAGE_CHECK(b.run("tour.start").ok && status(b).active && status(b).step == 1);
}

JAGE_TEST(tour, a_templates_own_steps_follow_step_3_and_a_left_step_is_found_by_its_title) {
    const ed::TourData* data = ed::tour_data();
    JAGE_CHECK(data != nullptr);
    if (data == nullptr) return;
    const jage::test::TempDir root("tour-template");
    const std::string dir = p::join(root.path(), "kart");
    JAGE_CHECK(p::create_directories(dir) && p::write_text(p::join(dir, "project.json"), "{}\n"));
    JAGE_CHECK(p::write_text(p::join(dir, "template.json"), R"({"format": "jage-template", "version": 1, "id": "kart", "title": "Kart", "order": 5, "description": "", "tags": [], "platforms": [],
        "tour": [{"anchor": "viewport", "title": "Steer", "text": "A and D steer."}, {"anchor": "game", "title": "Boost", "text": "Space boosts."}]})"));
    ed::ProjectTemplate tpl;
    std::string error;
    JAGE_CHECK(ed::read_template(dir, tpl, error) && tpl.tour.size() == 2);
    const std::vector<ed::TourStep> steps = ed::tour_steps_with(data->steps, tpl.tour);
    JAGE_CHECK(steps.size() == 9 && steps[3].title == "Steer" && steps[4].title == "Boost" && steps[4].advance == "next" && steps[2].title == data->steps[2].title && steps[5].title == data->steps[3].title);
    // a tour left at the template project's step 8 (Build And Run) resumes there in a project without template steps
    const TourProject t;
    JAGE_CHECK(p::create_directories(std::string(p::parent_path(t.state))));
    JAGE_CHECK(p::write_text(t.state, "{\"tour\": {\"done\": false, \"step\": 8, \"title\": \"" + steps[7].title + "\"}}\n"));
    ed::Session s;
    JAGE_CHECK(open(s, t));
    const Status st = status(s);
    JAGE_CHECK(st.active && st.step == 6 && st.anchor == "build");
}
