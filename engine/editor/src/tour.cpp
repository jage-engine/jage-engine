// tour.*: the first start's coach marks and the per-user state they keep (manual 14, "The tour").
#include "jage/editor/extensions.hpp"
#include "jage/editor/tour.hpp"
#include "jage/editor/ide.hpp"

#include <algorithm>
#include <memory>
#include <mutex>

#include "jage/core/diagnostics.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/templates.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::editor {
namespace {
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::size_t kTemplateSteps = 3;
constexpr std::string_view kAdvances[] = {"next", "play", "stop", "edit"};

bool string_member(const Value& v, std::string_view key, std::string& out, bool required, std::string& error) {
    const Value* m = v.find(std::string(key));
    if (m == nullptr && !required) return true;
    if (m == nullptr || m->type() != Type::String || m->as_string().empty()) {
        error = "its member " + std::string(key) + " is no non-empty string";
        return false;
    }
    out = m->as_string();
    return true;
}

// The session's tour: the user's state, the steps of the project's template, what the current step waits for.
struct TourState final : CommandState {
    UserState user;
    bool loaded = false;
    bool have_steps = false;
    std::string template_id;
    std::vector<TourStep> steps;
    int entered = 0;  // the step whose start the fields below describe
    bool armed = false;
    std::uint64_t edits = 0;
    std::uint64_t revision = 1;
    bool this_session = false;
};

TourState& state_of(Session& s) {
    std::unique_ptr<CommandState>& p = s.command_state("tour");
    if (p == nullptr) p = std::make_unique<TourState>();
    TourState& t = static_cast<TourState&>(*p);
    if (!t.loaded) {
        t.loaded = true;
        std::string error;
        if (!t.user.load(error)) s.log(core::Severity::Warning, "editor", error);
    }
    return t;
}

const std::vector<TourStep>& steps_of(Session& s, TourState& t) {
    if (t.have_steps && t.template_id == s.template_id) return t.steps;
    t.steps.clear();
    if (const TourData* d = tour_data()) t.steps = d->steps;
    const std::string folder = templates_folder();
    ProjectTemplate tpl;
    std::string error;
    if (!t.steps.empty() && !s.template_id.empty() && !folder.empty() && valid_template_id(s.template_id) && read_template(platform::join(folder, s.template_id), tpl, error)) t.steps = tour_steps_with(t.steps, tpl.tour);
    t.template_id = s.template_id;
    t.have_steps = true;
    return t.steps;
}

TourView view_of(Session& s, TourState& t) {
    const std::vector<TourStep>& steps = steps_of(s, t);
    const UserState::Tour u = t.user.tour();
    TourView v;
    v.count = static_cast<int>(steps.size());
    v.done = u.done;
    v.step = std::clamp(u.step, 0, v.count);
    // the stored title finds its step again where another template's steps moved it
    if (!u.title.empty() && (v.step < 1 || steps[static_cast<std::size_t>(v.step - 1)].title != u.title)) {
        const auto it = std::find_if(steps.begin(), steps.end(), [&](const TourStep& st) { return st.title == u.title; });
        if (it != steps.end()) v.step = static_cast<int>(it - steps.begin()) + 1;
    }
    v.active = !u.done && v.step >= 1;
    if (v.active) v.current = steps[static_cast<std::size_t>(v.step - 1)];
    v.revision = t.revision;
    v.this_session = t.this_session;
    return v;
}

// `restart` is tour.start's: every other write keeps an end another editor of this user wrote since
bool set_tour(Session& s, TourState& t, int step, bool done, bool restart, std::string& error) {
    std::string reread;
    if (!t.user.load(reread)) s.log(core::Severity::Warning, "editor", reread);
    const bool ended_elsewhere = !restart && t.user.tour().done;
    if (!ended_elsewhere) {
        const std::vector<TourStep>& steps = steps_of(s, t);
        UserState::Tour u;
        u.known = true;
        u.step = step;
        u.done = done;
        if (step >= 1 && step <= static_cast<int>(steps.size())) u.title = steps[static_cast<std::size_t>(step - 1)].title;
        t.user.set_tour(u);
    }
    ++t.revision;
    t.entered = step;
    t.armed = s.playing();
    t.edits = s.edit_count();
    t.this_session = true;
    s.touch("tour");
    return ended_elsewhere || t.user.save(error);
}

bool move(Session& s, TourState& t, int by, std::string& error) {
    const TourView v = view_of(s, t);
    if (!v.active) {
        error = "the tour is not running: tour.start starts it";
        return false;
    }
    if (by > 0 && v.step >= v.count) return set_tour(s, t, v.count, true, false, error);
    return set_tour(s, t, std::clamp(v.step + by, 1, v.count), false, false, error);
}

Value status_json(const TourView& v) {
    return Value(Object{{"active", Value(v.active)}, {"done", Value(v.done)}, {"step", Value(static_cast<std::int64_t>(v.step))}, {"count", Value(static_cast<std::int64_t>(v.count))},
                        {"anchor", Value(v.current.anchor)}, {"title", Value(v.current.title)}, {"text", Value(v.current.text)}, {"advance", Value(v.active ? v.current.advance : std::string())}});
}

CommandResult tour_result(Session& s, bool ok, const std::string& error) {
    if (!ok) return CommandResult::fail(error);
    return CommandResult::success(status_json(tour_observe(s)));
}

CommandResult cmd_start(Session& s, const CommandArgs&) {
    std::string error;
    const bool ok = tour_start(s, false, error);
    return tour_result(s, ok, error);
}
CommandResult cmd_next(Session& s, const CommandArgs&) {
    (void)tour_observe(s);
    std::string error;
    const bool ok = move(s, state_of(s), 1, error);
    return tour_result(s, ok, error);
}
CommandResult cmd_back(Session& s, const CommandArgs&) {
    (void)tour_observe(s);
    std::string error;
    const bool ok = move(s, state_of(s), -1, error);
    return tour_result(s, ok, error);
}
CommandResult cmd_skip(Session& s, const CommandArgs&) {
    TourState& t = state_of(s);
    const TourView v = view_of(s, t);
    std::string error;
    const bool ok = set_tour(s, t, v.step, true, false, error);
    return tour_result(s, ok, error);
}
CommandResult cmd_status(Session& s, const CommandArgs&) { return CommandResult::success(status_json(tour_observe(s))); }

constexpr CommandParam kNone[] = {{"", "", "", false}};

}  // namespace

std::vector<TourStep> tour_steps_with(const std::vector<TourStep>& base, const std::vector<TemplateTourStep>& own) {
    std::vector<TourStep> steps = base;
    std::vector<TourStep> added;
    for (const TemplateTourStep& step : own) {
        if (added.size() == kTemplateSteps) break;
        added.push_back(TourStep{step.anchor, step.title, step.text, "next", {}});
    }
    steps.insert(steps.begin() + static_cast<std::ptrdiff_t>(std::min(kTemplateSteps, steps.size())), added.begin(), added.end());
    return steps;
}

// share/jage above bin/ of an install and above cli/ of a build tree, whose test binaries sit up to three levels deeper
std::string share_path(std::string_view relative) {
    const std::string exe = platform::executable_directory();
    for (const char* up : {"../share/jage", "../../share/jage", "../../../share/jage", "../../../../share/jage"}) {
        const std::string n = platform::normalize(platform::join(platform::join(exe, up), relative));
        if (platform::exists(n)) return n;
    }
    return {};
}

std::string tour_file() { return share_path("editor/tour.json"); }

bool read_tour(std::string_view file, TourData& out, std::string& error) {
    std::string text;
    if (!platform::read_text(file, text)) {
        error = "cannot read " + std::string(file);
        return false;
    }
    Value v;
    core::json::ParseError perr;
    if (!core::json::parse(text, v, perr) || v.type() != Type::Object) {
        error = std::string(file) + " is no JSON object";
        return false;
    }
    const Value* format = v.find("format");
    const Value* version = v.find("version");
    if (format == nullptr || format->type() != Type::String || format->as_string() != "jage-tour" || version == nullptr || version->type() != Type::Int || version->as_int() != 1) {
        error = std::string(file) + " is no tour of format jage-tour, version 1";
        return false;
    }
    const Value* steps = v.find("steps");
    if (steps == nullptr || steps->type() != Type::Array || steps->as_array().empty()) {
        error = std::string(file) + ": its member steps is no list of steps";
        return false;
    }
    out = TourData{};
    for (const Value& s : steps->as_array()) {
        TourStep step;
        if (s.type() != Type::Object || !string_member(s, "anchor", step.anchor, true, error) || !string_member(s, "title", step.title, true, error) ||
            !string_member(s, "text", step.text, true, error) || !string_member(s, "advance", step.advance, false, error) || !string_member(s, "show", step.show, false, error)) {
            error = std::string(file) + ": step " + std::to_string(out.steps.size() + 1) + ": " + (error.empty() ? std::string("it is no object") : error);
            return false;
        }
        if (std::find(std::begin(kAdvances), std::end(kAdvances), step.advance) == std::end(kAdvances)) {
            error = std::string(file) + ": step " + std::to_string(out.steps.size() + 1) + ": advance " + step.advance + " is none of next, play, stop, edit";
            return false;
        }
        out.steps.push_back(std::move(step));
    }
    if (const Value* chapters = v.find("chapters")) {
        if (chapters->type() != Type::Object) {
            error = std::string(file) + ": its member chapters is no object";
            return false;
        }
        for (const auto& [panel, chapter] : chapters->as_object()) {
            if (chapter.type() != Type::Int || chapter.as_int() < 0 || chapter.as_int() > 99) {
                error = std::string(file) + ": the chapter of panel " + panel + " is no whole number from 0 to 99";
                return false;
            }
            out.chapters.emplace_back(panel, static_cast<int>(chapter.as_int()));
        }
    }
    return true;
}

const TourData* tour_data() {
    static std::once_flag once;
    static std::unique_ptr<TourData> data;
    std::call_once(once, [] {
        const std::string file = tour_file();
        if (file.empty()) return;
        auto d = std::make_unique<TourData>();
        std::string error;
        if (!read_tour(file, *d, error)) {
            core::emit(core::Severity::Warning, "editor", "no tour and no panel chapters: " + error);
            return;
        }
        data = std::move(d);
    });
    return data.get();
}

int panel_chapter(std::string_view panel) {
    if (const TourData* d = tour_data())
        for (const auto& [id, chapter] : d->chapters)
            if (id == panel) return chapter;
    const PanelEntry* entry = panel_registry.find(panel);
    return entry != nullptr ? entry->chapter : 0;
}

std::string UserState::file() {
    std::string named;
    if (platform::get_env("JAGE_EDITOR_STATE", named) && !named.empty()) return named;
    return platform::join(platform::engine_data_directory(), "editor-state.json");
}

bool UserState::load(std::string& error) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::EditorState, platform::join(platform::engine_data_directory(), "editor-state.json"), platform::EngineFolderOnly{});
    doc_ = Value(Object{});
    const std::string f = file();
    if (!platform::exists(f)) return true;
    std::string text;
    Value v;
    core::json::ParseError perr;
    if (!platform::read_text(f, text) || !core::json::parse(text, v, perr) || v.type() != Type::Object) {
        error = f + " is no JSON object: the editor writes it again";
        return false;
    }
    doc_ = std::move(v);
    return true;
}

bool UserState::save(std::string& error) const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::EditorState, platform::join(platform::engine_data_directory(), "editor-state.json"), platform::EngineFolderOnly{});
    const std::string f = file();
    if (!platform::create_directories(std::string(platform::parent_path(f))) || !platform::write_text(f, core::json::write(doc_) + "\n")) {
        error = "cannot write " + f;
        return false;
    }
    return true;
}

UserState::Tour UserState::tour() const {
    Tour t;
    const Value* v = doc_.find("tour");
    if (v == nullptr || v->type() != Type::Object) return t;
    t.known = true;
    if (const Value* d = v->find("done"); d != nullptr && d->type() == Type::Bool) t.done = d->as_bool();
    if (const Value* s = v->find("step"); s != nullptr && s->type() == Type::Int) t.step = static_cast<int>(std::clamp<std::int64_t>(s->as_int(), 0, 1000));
    if (const Value* n = v->find("title"); n != nullptr && n->type() == Type::String) t.title = n->as_string();
    return t;
}

void UserState::set_tour(const Tour& t) {
    if (doc_.type() != Type::Object) doc_ = Value(Object{});
    Value tour(Object{{"done", Value(t.done)}, {"step", Value(static_cast<std::int64_t>(t.step))}});
    if (!t.title.empty()) tour.set("title", Value(t.title));
    doc_.set("tour", std::move(tour));
}

std::string UserState::ide() const {
    const Value* v = doc_.find("ide");
    return v != nullptr && v->type() == Type::String && known_ide(v->as_string()) ? v->as_string() : std::string("auto");
}

std::vector<UserState::Recent> UserState::recent() const {
    std::vector<Recent> out;
    const Value* list = doc_.find("recent");
    if (list == nullptr || list->type() != Type::Array) return out;
    for (const Value& v : list->as_array()) {
        const Value* folder = v.type() == Type::Object ? v.find("folder") : nullptr;
        const Value* name = v.type() == Type::Object ? v.find("name") : nullptr;
        if (folder == nullptr || folder->type() != Type::String || folder->as_string().empty()) continue;
        out.push_back({folder->as_string(), name != nullptr && name->type() == Type::String ? name->as_string() : std::string()});
    }
    return out;
}

void UserState::add_recent(std::string_view folder, std::string_view name) {
    constexpr std::size_t kMost = 12;
    core::json::Array list;
    const auto entry = [](std::string_view at, std::string_view called) { return Value(Object{{"folder", Value(std::string(at))}, {"name", Value(std::string(called))}}); };
    list.push_back(entry(folder, name));
    for (const Recent& r : recent())
        if (r.folder != folder && list.size() < kMost) list.push_back(entry(r.folder, r.name));
    if (doc_.type() != Type::Object) doc_ = Value(Object{});
    doc_.set("recent", Value(std::move(list)));
}

std::string UserState::projects_folder() const {
    const Value* v = doc_.find("projects_folder");
    return v != nullptr && v->type() == Type::String ? v->as_string() : std::string();
}

void UserState::set_projects_folder(std::string_view folder) {
    if (doc_.type() != Type::Object) doc_ = Value(Object{});
    doc_.set("projects_folder", Value(std::string(folder)));
}

std::vector<TourStep> tour_steps(Session& s) { return steps_of(s, state_of(s)); }

PictureOptions UserState::pictures() const {
    PictureOptions p;
    const Value* v = doc_.find("pictures");
    if (v == nullptr || v->type() != Type::Object) return p;
    if (const Value* a = v->find("aids"); a != nullptr && a->type() == Type::Bool) p.aids = a->as_bool();
    const Value *w = v->find("width"), *h = v->find("height");
    if (w != nullptr && h != nullptr && w->type() == Type::Int && h->type() == Type::Int && w->as_int() >= 8 && h->as_int() >= 8 && w->as_int() <= 8192 && h->as_int() <= 8192) {
        p.width = static_cast<std::uint32_t>(w->as_int());
        p.height = static_cast<std::uint32_t>(h->as_int());
    }
    if (const Value* f = v->find("folder"); f != nullptr && f->type() == Type::String) p.folder = f->as_string();
    return p;
}

void UserState::set_pictures(const PictureOptions& p) {
    if (doc_.type() != Type::Object) doc_ = Value(Object{});
    doc_.set("pictures", Value(Object{{"aids", Value(p.aids)}, {"width", Value(static_cast<std::int64_t>(p.width))}, {"height", Value(static_cast<std::int64_t>(p.height))}, {"folder", Value(p.folder)}}));
}

std::size_t UserState::undo_megabytes() const {
    const Value* v = doc_.find("undo_megabytes");
    const bool fits = v != nullptr && v->type() == Type::Int && v->as_int() >= static_cast<std::int64_t>(kLeastUndoMegabytes) && v->as_int() <= static_cast<std::int64_t>(kMostUndoMegabytes);
    return fits ? static_cast<std::size_t>(v->as_int()) : Session::kUndoMegabytes;
}

void UserState::set_undo_megabytes(std::size_t megabytes) {
    if (doc_.type() != Type::Object) doc_ = Value(Object{});
    doc_.set("undo_megabytes", Value(static_cast<std::int64_t>(megabytes)));
}

UserState::Tour tour_user_state(Session& s) { return state_of(s).user.tour(); }

TourView tour_observe(Session& s) {
    TourState& t = state_of(s);
    TourView v = view_of(s, t);
    // a tour only read from the user's file moves in no session that did not start it
    if (!v.active || !t.this_session) return v;
    if (t.entered != v.step) {
        t.entered = v.step;
        t.armed = s.playing();
        t.edits = s.edit_count();
    }
    const std::string& advance = v.current.advance;
    bool next = false;
    if (advance == "play") next = s.playing();
    else if (advance == "stop") {
        if (s.playing()) t.armed = true;
        else next = t.armed;
    } else if (advance == "edit") next = s.edit_count() > t.edits;
    if (!next) return v;
    std::string error;
    if (!move(s, t, 1, error)) s.log(core::Severity::Warning, "editor", error);
    return view_of(s, t);
}

bool tour_start(Session& s, bool resume, std::string& error) {
    TourState& t = state_of(s);
    const TourView v = view_of(s, t);
    if (v.count == 0) {
        error = tour_file().empty() ? "this engine has no tour: share/jage/editor/tour.json is missing" : "this engine's tour does not hold: " + tour_file();
        return false;
    }
    if (resume && v.active) {
        t.this_session = true;
        ++t.revision;
        return true;
    }
    return set_tour(s, t, 1, false, true, error);
}

bool tour_starts_by_itself(bool persons_run, bool headless, const UserState::Tour& state) { return persons_run && !headless && !state.done; }

}  // namespace jage::editor

JAGE_EDITOR_COMMAND("tour.start", "Start the Tour", "Help", "", "starts the editor's tour at its first step: Scene view, Play, the Game tab, Hierarchy and Inspector, Project and Console, Build And Run, the manual", jage::editor::kNone, &jage::editor::cmd_start, true, false, false, None);
JAGE_EDITOR_COMMAND("tour.next", "Next Tour Step", "Help", "", "moves the running tour to its next step; the last step ends it", jage::editor::kNone, &jage::editor::cmd_next, true, false, false, None);
JAGE_EDITOR_COMMAND("tour.back", "Previous Tour Step", "Help", "", "moves the running tour back one step", jage::editor::kNone, &jage::editor::cmd_back, true, false, false, None);
JAGE_EDITOR_COMMAND("tour.skip", "Skip the Tour", "Help", "", "ends the tour for this user; Start the Tour starts it again", jage::editor::kNone, &jage::editor::cmd_skip, true, false, false, None);
JAGE_EDITOR_COMMAND("tour.status", "Tour Status", "Help", "", "the tour's step, its count, the anchor, title and text of the step and what moves it on", jage::editor::kNone, &jage::editor::cmd_status, true, false, false, None);
