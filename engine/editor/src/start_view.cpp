// The start view (manual 14, "The start view").
#include "jage/editor/start_view.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/version.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/file_questions.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/templates.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/window.hpp"
#include "jage/scene/project.hpp"
#include "jage/ui/document.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr std::string_view kPicture = "template:";
constexpr std::string_view kFirstName = "My Game";
constexpr std::string_view kNoFileName = "/\\:*?\"<>|";

UserState stored(Session& s) {
    UserState user;
    std::string error;
    if (!user.load(error)) s.log(core::Severity::Warning, "editor", error);
    return user;
}

// A template's picture at half its size, which a card of a quarter of it shows sharp on a screen of either density.
bool template_picture(Session&, std::string_view source, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& rgba) {
    const std::string_view id = source.substr(kPicture.size());
    std::string file, error;
    for (const ProjectTemplate& t : project_templates()) if (t.id == id) file = t.thumbnail;
    std::vector<std::uint8_t> bytes;
    assets::Image image;
    if (file.empty() || !platform::read_file(file, bytes) || !assets::decode_image_rgba8(bytes, image, error)) return false;
    width = image.width / 2;
    height = image.height / 2;
    if (width == 0 || height == 0) return false;
    rgba.resize(std::size_t{width} * height * 4);
    const auto at = [&](std::uint32_t x, std::uint32_t y, std::uint32_t c) { return static_cast<std::uint32_t>(image.pixels[(std::size_t{y} * image.width + x) * 4 + c]); };
    for (std::uint32_t y = 0; y < height; ++y)
        for (std::uint32_t x = 0; x < width; ++x)
            for (std::uint32_t c = 0; c < 4; ++c)
                rgba[(std::size_t{y} * width + x) * 4 + c] = static_cast<std::uint8_t>((at(2 * x, 2 * y, c) + at(2 * x + 1, 2 * y, c) + at(2 * x, 2 * y + 1, c) + at(2 * x + 1, 2 * y + 1, c) + 2) / 4);
    return true;
}
std::uint64_t template_picture_revision(Session&, std::string_view, bool) { return 1; }

bool can_write(std::string_view folder) {
    const std::string probe = platform::join(folder, ".jage-new-project");
    return platform::create_directories(folder) && platform::write_text(probe, "") && platform::remove_file(probe);
}

CommandResult project_recent(Session& s, const CommandArgs&) {
    Array list;
    for (const UserState::Recent& r : recent_projects(s)) list.emplace_back(Object{{"folder", Value(r.folder)}, {"name", Value(r.name)}});
    return CommandResult::success(Value(Object{{"projects", Value(std::move(list))}, {"new_projects_in", Value(projects_folder())}}));
}
}  // namespace

std::vector<UserState::Recent> recent_projects(Session& s) {
    std::vector<UserState::Recent> out = stored(s).recent();
    std::erase_if(out, [](const UserState::Recent& r) { return !platform::exists(platform::join(r.folder, "project.json")); });
    return out;
}

void remember_project(Session& s) {
    if (!s.has_project()) return;
    UserState user = stored(s);
    user.add_recent(platform::normalize(platform::resolved_path(s.project_folder())), s.project()->title());
    if (std::string error; !user.save(error)) s.log(core::Severity::Warning, "editor", error);
}

std::string projects_folder() {
    UserState user;
    std::string error;
    (void)user.load(error);
    if (const std::string chosen = user.projects_folder(); !chosen.empty() && platform::is_directory(chosen)) return chosen;
    const std::string home = platform::user_home_directory();
    return home.empty() ? std::string() : platform::join(home, "JAGE Projects");
}

std::string free_project_name(std::string_view folder, std::string_view base) {
    std::string name(base);
    for (int n = 2; platform::exists(platform::join(folder, name)); ++n) name = std::string(base) + " " + std::to_string(n);
    return name;
}

struct StartView::Making {
    bool over = false;
    std::string error;
    void end(std::string why) { error = std::move(why); over = true; }
};

// The view is itself again: with the reason under the button, or ready for the next project.
void StartView::take_made() {
    if (making_ == nullptr || !making_->over) return;
    error_ = making_->error;
    if (error_.empty()) name_.clear();
    making_.reset();
    request_ = Request::None;  // a click from before the project stood
    rebuild_ = true;
}

void StartView::show_place(ui::Element& root) {
    const std::string_view name = typed_name(name_);
    if (ui::Element* place = root.find("start-place")) place->set_text(name.empty() || folder_.empty() ? std::string() : "Creates " + platform::join(folder_, name));
}

void StartView::build(Session& s, ui::Element& root) {
    take_made();
    const bool busy = making_ != nullptr;
    if (folder_.empty()) folder_ = projects_folder();
    if (name_.empty()) name_ = free_project_name(folder_, kFirstName);
    ui::Element& page = add_child(root, "ScrollView", "start", "jage-start jage-grow");
    ui::Element& columns = add_child(page, "VisualElement", "", "jage-start__columns");

    ui::Element& left = add_child(columns, "VisualElement", "", "jage-start__new");
    add_child(left, "Label", "", "jage-start__title", "New project");
    ui::Element& cards = add_child(left, "VisualElement", "start-templates", "jage-start__cards");
    for (const ProjectTemplate& t : project_templates()) {
        ui::Element& card = add_child(cards, "VisualElement", "start-template-" + t.id, t.id == template_ ? "jage-start__card jage-start__card--on" : "jage-start__card");
        card.set_picking(true);
        if (t.thumbnail.empty()) add_icon(add_child(card, "VisualElement", "", "jage-start__picture"), Icon::Plus, "jage-start__plus");
        else add_child(card, "Image", "", "jage-start__picture").set_attribute("src", std::string(kPicture) + t.id);
        add_child(card, "Label", "", "jage-title jage-start__name", t.title);
        add_child(card, "Label", "", "jage-start__text", t.description);
        card.on_click = [this, id = t.id](ui::Element&) { template_ = id; error_.clear(); rebuild_ = true; };
        for (std::size_t i = 0; i < card.child_count(); ++i) card.child(i)->set_picking(false);
    }
    const auto row = [&](std::string_view label) -> ui::Element& {
        ui::Element& r = add_child(left, "VisualElement", "", "jage-start__row");
        add_child(r, "Label", "", "jage-start__label", label);
        return r;
    };
    const auto field = [&](ui::Element& in, std::string_view name, std::string& value) {
        ui::Element& f = add_child(in, "TextField", name, "jage-grow");
        f.set_text(value);
        f.on_text_changed = [this, &root, &value](ui::Element& e) {
            value = e.text();
            show_place(root);
            // a refusal was about what stood there before
            error_.clear();
            if (ui::Element* line = root.find("start-error"); line != nullptr && line->parent() != nullptr) (void)line->parent()->remove(line);
        };
        f.on_confirm = [this](ui::Element&) { request_ = Request::Create; };
    };
    field(row("Name"), "start-name", name_);
    ui::Element& where = row("Folder");
    field(where, "start-folder", folder_);
    add_child(where, "Button", "start-choose", "", "Choose...").on_click = [this](ui::Element&) { request_ = Request::ChooseFolder; };
    add_child(left, "Label", "start-place", "jage-start__text");
    show_place(root);
    ui::Element& go = add_child(add_child(left, "VisualElement", "", "jage-start__row"), "Button", "start-create", "jage-start__go", busy ? "Creating project..." : "Create project");
    go.on_click = [this](ui::Element&) { request_ = Request::Create; };
    if (!error_.empty()) add_child(left, "Label", "start-error", "jage-start__error", error_);

    ui::Element& right = add_child(columns, "VisualElement", "", "jage-start__open");
    add_child(right, "Label", "", "jage-start__title", "Open project");
    add_child(add_child(right, "VisualElement", "", "jage-start__row"), "Button", "start-open", "", "Open a project folder...").on_click = [this](ui::Element&) { request_ = Request::OpenFolder; };
    add_child(right, "Label", "", "jage-start__title", "Recent projects");
    const std::vector<UserState::Recent> recent = recent_projects(s);
    if (recent.empty()) add_child(right, "Label", "start-no-recent", "jage-start__text", "The projects you open are listed here.");
    for (std::size_t i = 0; i < recent.size(); ++i) {
        ui::Element& entry = add_child(right, "VisualElement", "start-recent-" + std::to_string(i), "jage-start__recent");
        entry.set_picking(true);
        entry.set_attribute("tooltip", recent[i].folder);
        add_child(entry, "Label", "", "jage-title", recent[i].name).set_picking(false);
        add_child(entry, "Label", "", "jage-start__path", recent[i].folder).set_picking(false);
        entry.on_click = [this, folder = recent[i].folder](ui::Element&) { recent_ = folder; request_ = Request::OpenRecent; };
    }
    add_child(page, "Label", "start-version", "jage-start__version", std::string(core::kProductName) + " " + std::string(core::version_name()));
    if (!busy) return;
    columns.set_enabled(false);
    for (const char* name : {"start-create", "start-choose", "start-open"})
        if (ui::Element* button = page.find(name)) button->set_enabled(false);
}

bool StartView::key(ui::Document& doc, const platform::Event& event) {
    using platform::Key;
    if (doc.focused() || making_ || event.repeat || event.mods.control || event.mods.super || event.mods.alt || event.mods.shift) return false;
    ui::Element* cards = doc.root().find("start-templates");
    if (!cards) return false;
    const Key key = event.key;
    if (key == Key::Enter || key == Key::KpEnter) {
        request_ = Request::Create;
        return true;
    }
    const bool next = key == Key::Right || key == Key::Down;
    if (!next && key != Key::Left && key != Key::Up) return false;
    // Two key presses can arrive before the next frame marks the new card.
    const std::string selected = "start-template-" + template_;
    const std::size_t count = cards->child_count();
    for (std::size_t i = 0; i < count; ++i) {
        if (cards->child(i)->name() != selected) continue;
        ui::Element& card = *cards->child((next ? i + 1 : i + count - 1) % count);
        card.on_click(card);
        return true;
    }
    return false;
}

void StartView::run_request(Session& s, std::uint64_t parent_window) {
    const Request asked = std::exchange(request_, Request::None);
    const bool busy = making_ != nullptr;
    take_made();
    if (asked == Request::None || busy) return;  // one project at a time
    const auto run = [&](std::string_view command, Object with) {
        const CommandResult done = s.run(command, Value(std::move(with)));
        error_ = done.ok ? std::string() : done.error;
        rebuild_ = true;
        return done.ok;
    };
    const auto pick = [&](std::string_view title, FilesChosen then) {
        platform::FileDialogDesc desc;
        desc.title = title;
        desc.directory = platform::is_directory(folder_) ? std::string_view(folder_) : std::string_view();
        desc.parent = static_cast<platform::WindowId>(parent_window);
        ask_files(s, platform::FileDialogKind::Folder, desc, std::move(then));
    };
    switch (asked) {
        case Request::None: break;
        case Request::ChooseFolder:
            pick("The folder new projects are made in", [this](Session&, const std::vector<std::string>& chosen) {
                folder_ = chosen.front();
                error_.clear();
                rebuild_ = true;
            });
            break;
        case Request::OpenFolder:
            pick("Open Project", [this](Session& to, const std::vector<std::string>& chosen) {
                const CommandResult done = to.run("project.open", Value(Object{{"folder", Value(chosen.front())}}));
                error_ = done.ok ? std::string() : done.error;
                rebuild_ = true;
            });
            break;
        case Request::OpenRecent: (void)run("project.open", {{"folder", Value(recent_)}}); break;
        case Request::Create: {
            name_ = std::string(typed_name(name_));
            const std::string in = platform::normalize(folder_);
            if (name_.empty() || in.empty()) { error_ = name_.empty() ? "A project needs a name." : "A project needs a folder."; rebuild_ = true; break; }
            if (name_.find_first_of(kNoFileName) != std::string::npos) { error_ = "A name cannot hold any of / \\ : * ? \" < > |, because the project's folder is called like it."; rebuild_ = true; break; }
            std::string folded, why;
            platform::PathRefusal refusal{};
            // Windows' rules on every system: the project goes to a colleague with a PC as well
            if (!platform::fold_relative(name_, folded, why, platform::FolderItself::Refused, platform::PathForm::Windows, refusal) || folded != name_) {
                error_ = "No folder can be called " + name_ + " on every system. Choose another name.";
                rebuild_ = true;
                break;
            }
            const std::string place = platform::join(in, name_);
            if (platform::exists(place)) { error_ = name_ + " already exists in " + in + ". Choose another name."; rebuild_ = true; break; }
            // this frame shows that the click was taken; the disk's answer and the project's files come beside the next ones
            error_.clear();
            rebuild_ = true;
            making_ = std::make_shared<Making>();
            const auto writable = std::make_shared<bool>(false);
            const auto look = [writable, in] { *writable = can_write(in); };
            const auto make = [making = making_, writable, in, place, from = template_](Session& to) {
                if (!*writable) { making->end("JAGE cannot write into " + in + ". Choose another folder."); return; }
                // the folder and the title are what the person typed, the code's name is made from it
                when_answered(to, to.run("project.new", Value(Object{{"folder", Value(place)}, {"template", Value(from)}})), [making, in](Session& at, const CommandResult& made) {
                    making->end(made.ok ? std::string() : made.error);
                    if (!made.ok) return;
                    UserState user = stored(at);
                    user.set_projects_folder(in);
                    if (std::string error; !user.save(error)) at.log(core::Severity::Warning, "editor", error);
                });
            };
            std::string error;
            if (!s.saves_beside()) { look(); make(s); }
            else if (!s.start_background("start.folder", "", look, [make, ends = s.session_ends](Session& to) { if (!ends->load(std::memory_order_acquire)) make(to); }, error)) making_->end(error);
            take_made();
            break;
        }
    }
}

bool StartView::wants_rebuild() noexcept { return std::exchange(rebuild_, false); }

}  // namespace jage::editor

JAGE_EDITOR_IMAGE_SOURCE("template", &jage::editor::template_picture_revision, &jage::editor::template_picture);
JAGE_EDITOR_COMMAND("project.recent", "Recent Projects", "File", "", "the projects this user opened last, newest first, and the folder new projects are made in", {}, &jage::editor::project_recent, false, false, true, None);
