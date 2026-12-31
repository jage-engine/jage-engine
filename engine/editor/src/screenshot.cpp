#include "jage/editor/screenshot.hpp"

#include "sequence_preview.hpp"

#include <algorithm>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_questions.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/bar_fit.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/tour.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/menu.hpp"

namespace jage::editor {
namespace {
using core::json::Object;
using core::json::Value;

struct Shot {
    std::string view, folder;
    bool copy = false;
};

constexpr std::int64_t kTryAgainNs = 250'000'000;  // a command that draws more than its view shows runs this often at most while it lacks something

// A picture asked for while its view lacked something that is still read or made beside the frames.
struct Due {
    std::string view, project;
    std::int64_t until_ns = 0;
    std::int64_t next_ns = 0;        // the next try after one that lacked something
    std::uint64_t renders = 0;       // of the view at the last look
    bool startable = false;          // at the last look all was made that draws the first picture
    std::optional<Camera> from;      // a person's Scene view: a camera that moves on ends the wait
    CallerMarks caller;
    std::function<bool(Session&, CommandResult&, bool last)> take;  // false: the frame it drew lacks something, and it was not the last try
};

struct ScreenshotState final : CommandState {
    struct Waiting { Due due; std::shared_ptr<std::optional<CommandResult>> answer; };  // the answer a client waits for
    std::vector<Waiting> due;
    bool runs_again = false, last = false, lacked = false;  // a command of picture_later runs again, for the last time; it drew a frame that lacks something
    std::uint64_t note = 0;  // the Console entry that names `file`
    std::string file;
    std::uint64_t taken = 0;
};

ScreenshotState& state_of(Session& s) {
    std::unique_ptr<CommandState>& slot = s.command_state("view.screenshot");
    if (!slot) slot = std::make_unique<ScreenshotState>();
    return *static_cast<ScreenshotState*>(slot.get());
}

struct Picture {
    assets::Image image;
    std::string folder, stem, file, error;
    std::vector<std::uint8_t> png;
    bool copy = false;  // a person took it, no MCP caller
};

// 2026-12-23_14-05-09, the person's own time
std::string stamp() {
    char text[20];
    platform::format_local(platform::wall_ns(), text);
    std::string out(text);
    std::replace(out.begin(), out.end(), 'T', '_');
    std::replace(out.begin(), out.end(), ':', '-');
    return out;
}

void encode_and_write(Picture& p) {
    for (std::size_t i = 3; i < p.image.pixels.size(); i += 4) p.image.pixels[i] = 255;
    p.png = assets::encode_png(p.image);
    if (!platform::create_directories(p.folder)) { p.error = "cannot make the folder " + p.folder; return; }
    // the name is taken by making the file: two pictures of one second are written at the same time
    std::string file = platform::join(p.folder, p.stem + ".png");
    bool there = false;
    for (int n = 2; !platform::create_exclusive(file, p.png, &there); ++n) {
        if (!there) { p.error = "cannot write " + file; return; }
        file = platform::join(p.folder, p.stem + "_" + std::to_string(n) + ".png");
    }
    p.file = std::move(file);
}

void tell(Session& s, const Picture& p) {
    if (!p.error.empty()) { s.log(core::Severity::Error, "editor", "The picture was not saved: " + p.error); return; }
    std::string copied;
    if (s.copy_picture && p.copy) {
        std::string error;
        if (s.copy_picture({p.png, p.image.pixels, p.image.width, p.image.height}, error)) copied = " and copied";
        else s.log(core::Severity::Warning, "editor", "The picture is not in the clipboard: " + error);
    }
    s.log(core::Severity::Info, "editor", "Picture saved" + copied + ": " + p.file);
    ScreenshotState& st = state_of(s);
    st.file = p.file;
    if (const ConsoleEntry* e = s.last_said(); e != nullptr) st.note = e->sequence;
}

std::string view_under_the_pointer(Session& s) {
    const std::string panel = s.maximise_target_hook ? s.maximise_target_hook() : std::string();
    if (panel == "game" || panel == "viewport") return panel == "game" ? "game" : "scene";
    return game_view(s).visible() && !scene_view(s).visible() ? "game" : "scene";
}

// w and h: the size asked for, zero for the view's own; then the picture's.
bool take_scene(Session& s, std::vector<std::uint8_t>& rgba, std::uint32_t& w, std::uint32_t& h, bool settle, std::string& error) {
    SceneView& v = scene_view(s);
    if (s.in_window() && !v.display().valid()) { error = "the Scene view has not drawn yet"; return false; }
    struct Size { SceneView& v; std::uint32_t w, h; float scale; ~Size() { v.set_scale(scale); v.set_size(w, h); } } own{v, v.width(), v.height(), v.scale()};
    if (w == 0 || h == 0) { w = own.w; h = own.h; }
    v.set_size(w, h);
    if (s.picture_options.aids && s.paint_scene_aids) return s.paint_scene_aids(w, h, own.scale * static_cast<float>(h) / static_cast<float>(own.h), rgba, error);
    return v.picture(&rgba, s.picture_options.aids, settle, error);
}

bool take_game(Session& s, std::vector<std::uint8_t>& rgba, std::uint32_t& w, std::uint32_t& h, bool settle, std::string& error) {
    GameView& v = game_view(s);
    if (w == 0 || h == 0) return v.render_now(error, &rgba, &w, &h, settle);
    std::uint32_t own_w = 0, own_h = 0;
    float scale = 1;
    v.target_size(own_w, own_h, scale);
    GamePreset once;
    once.name = "picture";
    once.kind = "resolution";
    once.width = w;
    once.height = h;
    once.dpi_scale = scale * static_cast<float>(h) / static_cast<float>(std::max(1u, own_h));  // the UI keeps its share of the picture
    struct Override { GameView& v; ~Override() { v.set_override(nullptr); } } back{v};
    v.set_override(&once);
    return v.render_now(error, &rgba, &w, &h, settle);
}

bool holds(const std::string& folder, const std::string& path) {
    std::string why;
    return platform::inside_folders(path, std::span<const std::string>(&folder, 1), why);
}

// Pictures never go into the project or the repository around it.
bool outside_the_project(Session& s, const std::string& folder, std::string& error) {
    const std::string project = platform::canonical_path(s.project_folder());
    std::string existing = platform::absolute_path(folder);
    while (!platform::exists(existing) && platform::parent_path(existing) != existing && !platform::parent_path(existing).empty()) existing = std::string(platform::parent_path(existing));
    std::string repository = project;
    for (std::string at = project; !at.empty(); at = std::string(platform::parent_path(at))) {
        if (platform::exists(platform::join(at, ".git"))) { repository = at; break; }
        if (platform::parent_path(at) == at) break;
    }
    if (!holds(repository, existing)) return true;
    error = "pictures do not go into the project or its repository: " + folder;
    return false;
}

void open_folder(Session& s, std::string& error) {
    const ScreenshotState& st = state_of(s);
    const std::string folder = picture_folder(s);
    const std::string show = !st.file.empty() && holds(folder, st.file) && platform::exists(st.file) ? st.file : folder;
    if (!platform::create_directories(folder)) error = "cannot make the folder " + folder;
    else (void)start_tool(s, ToolStart{"the file manager", {}, ToolProgram::FileManager, {}, {show}}, error);
}

void choose_folder(Session& s) {
    platform::FileDialogDesc desc;
    desc.title = "Folder for Pictures";
    const std::string now = s.picture_options.folder;
    if (platform::is_directory(now)) desc.directory = now;
    ask_files(s, platform::FileDialogKind::Folder, desc, [](Session& to, const std::vector<std::string>& chosen) { (void)to.run("view.screenshot_options", Value(Object{{"folder", Value(chosen.front())}})); });
}

struct SizeChoice { const char* name; const char* title; std::uint32_t width, height; };
constexpr SizeChoice kSizes[] = {{"view", "As the View", 0, 0}, {"1920x1080", "1920 x 1080", 1920, 1080}, {"3840x2160", "3840 x 2160", 3840, 2160}};

Value options_json(Session& s) {
    const PictureOptions& p = s.picture_options;
    return Value(Object{{"aids", Value(p.aids)}, {"size", Value(p.width == 0 ? std::string("view") : std::to_string(p.width) + "x" + std::to_string(p.height))}, {"folder", Value(picture_folder(s))}});
}

CommandResult view_screenshot_options(Session& s, const CommandArgs& a) {
    PictureOptions p = s.picture_options;
    p.aids = a.flag("aids", p.aids);
    if (a.get("size") != nullptr) {
        const std::string size = a.str("size");
        const auto* const chosen = std::find_if(std::begin(kSizes), std::end(kSizes), [&](const SizeChoice& c) { return size == c.name; });
        if (chosen == std::end(kSizes)) return CommandResult::fail("size is view, 1920x1080 or 3840x2160");
        p.width = chosen->width;
        p.height = chosen->height;
    }
    std::string error;
    if (a.get("folder") != nullptr) {
        p.folder = a.str("folder");
        if (!p.folder.empty() && !platform::is_absolute(p.folder)) return CommandResult::fail("folder is an absolute path, or empty for the pictures folder");
        if (!p.folder.empty() && !outside_the_project(s, p.folder, error)) return CommandResult::fail(error);
    }
    if (a.get("aids") != nullptr || a.get("size") != nullptr || a.get("folder") != nullptr) {
        UserState user;
        std::string unread;
        (void)user.load(unread);
        user.set_pictures(p);
        if (!user.save(error)) return CommandResult::fail(error);
        s.picture_options = p;
        s.touch_values();
    }
    return CommandResult::success(options_json(s));
}

CommandResult view_screenshot_folder(Session& s, const CommandArgs&) {
    std::string error;
    open_folder(s, error);
    return error.empty() ? CommandResult::success(Value(Object{{"folder", Value(picture_folder(s))}})) : CommandResult::fail(error);
}

ViewLacks lacks(Session& s, std::string_view view) {
    ViewLacks out = view == "game" ? game_view(s).lacks() : scene_view(s).lacks();
    if (sequence_preview(s).waiting) out.add("what the previewed sequence names");
    return out;
}

std::uint64_t renders(Session& s, std::string_view view) { return view == "game" ? game_view(s).stats().renders : scene_view(s).stats().renders; }

// Whether the picture waits on. A view that shows draws meanwhile; one no frame drew since the last look draws here.
bool waits(Session& s, Due& d) {
    const ViewLacks before = lacks(s, d.view);
    if (before.starts) d.until_ns = platform::monotonic_ns() + ShaderWait::kPictureNs;  // no time counts before the view can draw
    if (platform::monotonic_ns() >= d.until_ns) return false;
    if (d.from.has_value()) {
        const Camera& now = s.window_camera();
        if (before.first) d.from = now;  // nobody has seen the view yet
        else if (now.x != d.from->x || now.y != d.from->y || now.z != d.from->z || now.yaw != d.from->yaw || now.pitch != d.from->pitch) return false;
    }
    std::string error;
    if (renders(s, d.view) == d.renders) {
        if (d.view == "scene") {
            SceneView& v = scene_view(s);
            const bool startable = before.first && v.shaders_ready();
            // the window's own frame goes first with a view it shows
            if (before.first ? startable && std::exchange(d.startable, true) : v.display().valid()) (void)v.render_now(error, false, false);
        } else if (game_view(s).host() != nullptr && !(s.playing() && game_view(s).visible())) (void)game_view(s).render_now(error, nullptr, nullptr, nullptr, false);
    }
    d.renders = renders(s, d.view);
    return platform::monotonic_ns() < d.next_ns || lacks(s, d.view).comes;
}

Due due(Session& s, std::string_view view) {
    Due d;
    d.view = view;
    d.project = s.project_folder();
    d.until_ns = platform::monotonic_ns() + ShaderWait::kPictureNs;
    d.renders = renders(s, view);
    d.caller = CallerMarks::current();
    return d;
}

// True: `out` is the answer; until then it stays as it is, it may hold the function that asks here.
bool step(Session& s, Due& d, CommandResult& out) {
    CommandResult taken = CommandResult::fail("the project closed");
    if (s.has_project() && s.project_folder() == d.project) {
        const CallerMarksScope as_caller(d.caller);
        if (waits(s, d)) return false;
        const bool last = platform::monotonic_ns() >= d.until_ns || lacks(s, d.view).comes;  // the time or the camera ended the wait
        if (!d.take(s, taken, last)) {
            d.next_ns = platform::monotonic_ns() + kTryAgainNs;
            return false;
        }
    }
    out = std::move(taken);
    return true;
}

CommandResult waits_answer(Session& s, const Due& d) {
    const ViewLacks now = lacks(s, d.view);
    const std::string& missing = now.names;
    s.log(core::Severity::Info, "editor", now.first ? std::string("The picture is taken as soon as the view is drawn") : "The picture is taken when the view has all it shows; it waits for " + missing);
    return CommandResult::success(Value(Object{{"view", Value(d.view)}, {"waits", Value(missing)}}));
}

// False: the frame it took lacks something that is on its way, and it was not the last try.
bool take_picture(Session& s, const Shot& shot, CommandResult& r, bool last) {
    const std::string& view = shot.view;
    auto p = std::make_shared<Picture>();
    p->folder = shot.folder;
    p->copy = shot.copy;
    std::string error;
    // the windowed editor takes the assets as they stand; a command without one waits for them
    const bool settle = !s.frame_loop;
    std::uint32_t w = s.picture_options.width, h = s.picture_options.height;
    if (!(view == "game" ? take_game(s, p->image.pixels, w, h, settle, error) : take_scene(s, p->image.pixels, w, h, settle, error))) { r = CommandResult::fail(error); return true; }
    if (s.frame_loop && !last && lacks(s, view).comes) return false;
    p->image.width = w;
    p->image.height = h;
    const OpenDocument* scene = s.active();
    p->stem = picture_name_part(s.project()->name()) + "_" + (view == "game" ? "game" : picture_name_part(scene != nullptr ? scene->name : "scene")) + "_" + stamp();
    Object o{{"view", Value(view)}, {"width", Value(static_cast<std::int64_t>(w))}, {"height", Value(static_cast<std::int64_t>(h))}, {"impostors_left", Value(static_cast<std::int64_t>(view == "game" ? game_view(s).impostors_left() : scene_view(s).impostors_left()))}};
    say_lacks(s, view, o);
    if (s.frame_loop) {
        const std::string key = "screenshot-" + std::to_string(++state_of(s).taken);
        if (!s.start_background(key, "Saving the picture", [p] { encode_and_write(*p); }, [p](Session& done) { tell(done, *p); }, error)) { r = CommandResult::fail(error); return true; }
        o.emplace_back("folder", Value(p->folder));
    } else {
        encode_and_write(*p);
        tell(s, *p);
        if (!p->error.empty()) { r = CommandResult::fail(p->error); return true; }
        o.emplace_back("file", Value(p->file));
    }
    r = CommandResult::success(Value(std::move(o)));
    return true;
}

CommandResult view_screenshot(Session& s, const CommandArgs& a) {
    Shot shot;
    shot.view = a.get("view") != nullptr ? a.str("view") : view_under_the_pointer(s);
    if (shot.view != "scene" && shot.view != "game") return CommandResult::fail("view is scene or game");
    shot.folder = picture_folder(s);
    shot.copy = !core::mcp_call();
    if (shot.folder.empty()) return CommandResult::fail(shot.copy ? "this system names no pictures folder" : "the project's cache folder takes no pictures");
    std::string error;
    if (shot.copy && !outside_the_project(s, shot.folder, error)) return CommandResult::fail(error);
    CommandResult r;
    if (!(s.frame_loop && lacks(s, shot.view).comes) && take_picture(s, shot, r, false)) return r;
    ScreenshotState::Waiting waiting{due(s, shot.view), std::make_shared<std::optional<CommandResult>>()};
    if (shot.copy && shot.view == "scene") waiting.due.from = s.window_camera();
    r = waits_answer(s, waiting.due);
    r.value.set("folder", Value(shot.folder));
    r.later = [answer = waiting.answer](Session&, CommandResult& out) {
        if (!answer->has_value()) return false;
        CommandResult taken = std::move(**answer);  // `out` may hold this function, and with it the answer
        out = std::move(taken);
        return true;
    };
    waiting.due.take = [shot = std::move(shot)](Session& to, CommandResult& out, bool last) { return take_picture(to, shot, out, last); };
    state_of(s).due.push_back(std::move(waiting));
    return r;
}

constexpr CommandParam kNone[] = {{"", "", "", false}};
constexpr CommandParam kOptions[] = {{"aids", "bool", "the Scene view's grid, icons, outlines and gizmos are in the picture", false},
                                     {"size", "string", "view, 1920x1080 or 3840x2160", false},
                                     {"folder", "string", "an absolute folder outside the project; pictures go into <folder>/<project>; empty for JAGE in the pictures folder", false}};
constexpr CommandParam kScreenshot[] = {{"view", "string", "scene or game; without it the view under the pointer, else the one that shows", false}};
}  // namespace

bool take_due_pictures(Session& s) {
    // a picture may ask for another one
    std::vector<ScreenshotState::Waiting> now = std::exchange(state_of(s).due, {}), left;
    for (ScreenshotState::Waiting& w : now) {
        CommandResult r;
        if (!step(s, w.due, r)) { left.push_back(std::move(w)); continue; }
        if (!r.ok) s.log(core::Severity::Error, "editor", "The picture was not taken: " + r.error);
        *w.answer = std::move(r);
    }
    std::vector<ScreenshotState::Waiting>& due = state_of(s).due;
    due.insert(due.begin(), std::make_move_iterator(left.begin()), std::make_move_iterator(left.end()));
    return !due.empty();
}

std::optional<CommandResult> picture_later(Session& s, std::string_view view, const CommandArgs& a, CommandResult (*run)(Session&, const CommandArgs&)) {
    if (!s.in_window() || !lacks(s, view).comes) return std::nullopt;
    ScreenshotState& st = state_of(s);
    if (st.runs_again) {
        if (st.last) return std::nullopt;
        st.lacked = true;
        return CommandResult::success();
    }
    if (s.at_once() || s.replaying()) return std::nullopt;  // whoever runs it takes the answer now
    ScreenshotState::Waiting waiting{due(s, view), std::make_shared<std::optional<CommandResult>>()};
    waiting.due.take = [a, run](Session& to, CommandResult& out, bool last) {
        ScreenshotState& at = state_of(to);
        struct Again { ScreenshotState& at; ~Again() { at.runs_again = at.last = at.lacked = false; } } again{at};
        at.runs_again = true;
        at.last = last;
        out = run(to, a);
        return !at.lacked;
    };
    CommandResult r = waits_answer(s, waiting.due);
    if (core::mcp_call()) {
        // stepped by the client's server, inside what the client may reach
        r.later = [d = std::make_shared<Due>(std::move(waiting.due))](Session& to, CommandResult& out) {
            const std::shared_ptr<Due> kept = d;  // the answer replaces this function
            return step(to, *kept, out);
        };
        return r;
    }
    r.later = [answer = waiting.answer](Session&, CommandResult& out) {
        if (!answer->has_value()) return false;
        CommandResult taken = std::move(**answer);  // `out` may hold this function, and with it the answer
        out = std::move(taken);
        return true;
    };
    st.due.push_back(std::move(waiting));
    return r;
}

void say_lacks(Session& s, std::string_view view, Object& answer) {
    if (!s.frame_loop && (view != "game" || game_view(s).assets_loading() == 0)) return;
    const std::string names = lacks(s, view).names;
    if (names.empty()) return;
    s.log(core::Severity::Warning, "editor", "The picture lacks " + names);
    answer.emplace_back("lacks", Value(names));
}

std::string picture_name_part(std::string_view name) {
    std::string out;
    for (const char c : name) {
        const bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || static_cast<unsigned char>(c) >= 0x80;
        out += keep ? c : '-';
    }
    return out.empty() ? "untitled" : out;
}

std::string picture_folder(Session& s) {
    if (core::mcp_call()) {  // an MCP caller writes below the project, beside the engine's other outputs
        std::string kept, error;
        return s.cache_file("pictures/x", kept, error) ? std::string(platform::parent_path(kept)) : std::string();
    }
    const std::string project = picture_name_part(s.project()->name());
    if (!s.picture_options.folder.empty()) return platform::join(s.picture_options.folder, project);
    const std::string pictures = platform::user_pictures_directory();
    return pictures.empty() ? std::string() : platform::join(platform::join(pictures, "JAGE"), project);
}

void add_picture_buttons(Session& s, ui::Element& row, std::string_view view) {
    ui::Element& room = add_child(row, "VisualElement", "", "jage-bar-room");
    room.set_picking(false);
    ui::Element& bar = add_child(row, "VisualElement", "", "jage-bar-end");
    const std::string name = (view == "game" ? "game" : "viewport") + std::string("-screenshot");
    add_icon_button(bar, name, Icon::Camera, command_tooltip("view.screenshot")).on_click = [&s, view = std::string(view)](ui::Element&) {
        if (const CommandResult r = s.run("view.screenshot", Value(Object{{"view", Value(view)}})); !r.ok) s.log(core::Severity::Warning, "editor", "The picture was not taken: " + r.error);
    };
    add_icon_button(bar, name + "-menu", Icon::ChevronDown, "Picture options").on_click = [&s, scene = view != "game"](ui::Element& b) {
        const auto set = [&s](const char* option, Value value) { return [&s, option, value] { (void)s.run("view.screenshot_options", Value(Object{{option, value}})); }; };
        std::vector<ui::MenuItem> items;
        const auto row = [&](std::string id, std::string text, bool checked, std::function<void()> run) {
            ui::MenuItem m;
            m.name = std::move(id);
            m.text = std::move(text);
            m.checked = checked;
            m.run = std::move(run);
            items.push_back(std::move(m));
        };
        const PictureOptions& p = s.picture_options;
        if (scene) {
            row("picture-aids", "With Grid, Icons and Gizmos", p.aids, set("aids", Value(!p.aids)));
            items.push_back(ui::MenuItem::line());
        }
        for (const SizeChoice& c : kSizes) row(std::string("picture-") + c.name, c.title, p.width == c.width && p.height == c.height, set("size", Value(c.name)));
        items.push_back(ui::MenuItem::line());
        row("picture-folder", "Show Pictures Folder", false, [&s] { (void)s.run("view.screenshot_folder"); });
        row("picture-choose", "Choose Folder...", false, [&s] { choose_folder(s); });
        b.document()->menu().open(b.box().world, std::move(items));
    };
    fit_bar(row, room, bar);
}

void add_picture_settings(Session& s, ui::Element& root) {
    ui::Element& row = add_child(root, "VisualElement", "settings-pictures", "jage-row");
    add_child(row, "Label", "", "jage-dim", "Pictures");
    ui::Element& path = add_child(row, "Label", "settings-pictures-folder", "jage-grow", picture_folder(s));
    path.set_attribute("tooltip", "The camera buttons of the Scene view and the Game view save here");
    add_child(row, "Button", "settings-pictures-choose", "", "Choose...").on_click = [&s](ui::Element&) { choose_folder(s); };
    if (!s.picture_options.folder.empty()) add_child(row, "Button", "settings-pictures-reset", "", "Reset").on_click = [&s](ui::Element&) { (void)s.run("view.screenshot_options", Value(Object{{"folder", Value("")}})); };
}

std::string picture_of_note(Session& s, std::uint64_t sequence) {
    const ScreenshotState& st = state_of(s);
    return sequence != 0 && st.note == sequence ? st.file : std::string();
}

JAGE_EDITOR_COMMAND("view.screenshot", "Take Picture", "View", "Cmd+Shift+K", "saves the Scene view or the Game View as it shows now as a PNG in the pictures folder under JAGE and the project's name, without grid, outlines and icons unless view.screenshot_options asks for them, and copies it to the clipboard", kScreenshot, &view_screenshot, true, false, false, None);
JAGE_EDITOR_COMMAND("view.screenshot_options", "Picture Options", "View", "", "what a taken picture shows, its size and its folder; what is given is kept for every project of this user, and the answer names all three", kOptions, &view_screenshot_options, true, false, false, None);
JAGE_EDITOR_COMMAND("view.screenshot_folder", "Show Pictures Folder", "View", "", "shows the last picture, or this project's pictures folder, in Finder or Explorer", kNone, &view_screenshot_folder, true, false, false, None);

}  // namespace jage::editor
