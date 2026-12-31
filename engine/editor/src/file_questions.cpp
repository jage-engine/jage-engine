// Questions for files and folders, and the list the editor draws where the desktop has no chooser.
#include "jage/editor/file_questions.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string_view>
#include <utility>

#include "jage/editor/icons.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/text/natural.hpp"

namespace jage::editor {
namespace {
using platform::FileDialogKind;
using platform::FileDialogState;

constexpr std::string_view kQuestion = "file-question";
constexpr std::size_t kNone = static_cast<std::size_t>(-1);
constexpr float kRowHeight = 22;  // --row-h

struct FileQuestion : CommandState {
    enum class Stage : std::uint8_t { Desktop, List, Answered };
    FileDialogKind kind = FileDialogKind::Open;
    std::string title, folder, name, label;
    std::vector<std::string> endings;  // lower case with their dot; empty: every file
    bool multiple = false, listed = false;
    std::uint64_t project = 0, serial = 0;
    Stage stage = Stage::Desktop;
    std::vector<std::string> chosen;
    FilesChosen then;
    FileQuestion() = default;
    FileQuestion(const FileQuestion&) = delete;
    FileQuestion& operator=(const FileQuestion&) = delete;
    ~FileQuestion() override { if (stage == Stage::Desktop) platform::end_file_dialog(); }
};

FileQuestion* question(Session& s) {
    return static_cast<FileQuestion*>(s.command_state(kQuestion).get());
}

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}
bool ends_as(std::string_view name, const std::vector<std::string>& endings) {
    const std::string l = lower(name);
    return endings.empty() || std::any_of(endings.begin(), endings.end(), [&](const std::string& e) { return l.size() > e.size() && l.ends_with(e); });
}

struct Entry {
    std::string name, key;
    bool folder = false;
    std::int64_t modified_ns = 0;
};
// What stands at a path, read beside the frames.
struct Look {
    enum class Found : std::uint8_t { Nothing, Folder, File, Refused };
    std::string path, error;
    Found found = Found::Nothing;
    bool parent = false;  // the folder it would lie in is there
    std::vector<Entry> entries;
};
Look look_at(const std::string& path, bool make, bool files, const std::vector<std::string>& endings) {
    Look out;
    out.path = path;
    const bool there = platform::exists(path);
    if (make && (there || !platform::create_directories(path))) {
        out.found = Look::Found::Refused;
        out.error = there ? std::string(platform::file_name(path)) + " is there already" : "The folder " + path + " cannot be made";
        return out;
    }
    if (!make && !there) {
        out.parent = platform::is_directory(platform::parent_path(path));
        return out;
    }
    if (!platform::is_directory(path)) { out.found = Look::Found::File; return out; }
    out.found = Look::Found::Folder;
    std::vector<platform::FileInfo> found;
    if (!platform::list_directory(path, found) && found.empty()) out.error = path + " cannot be read";
    for (platform::FileInfo& f : found) {
        if (f.name.empty() || f.name.front() == '.' || (!f.directory && (!files || !ends_as(f.name, endings)))) continue;
        std::string key = text::natural_key(f.name);
        out.entries.push_back({std::move(f.name), std::move(key), f.directory, f.modified_ns});
    }
    std::sort(out.entries.begin(), out.entries.end(), [](const Entry& a, const Entry& b) { return a.folder != b.folder ? a.folder : a.key < b.key; });
    return out;
}

// The path as text, the folder's folders and files, and a name where one is saved.
class FilesPanel : public Panel {
public:
    std::string_view id() const noexcept override { return "files"; }

    void build(Session& s, ui::Element& root) override {
        const FileQuestion* q = question(s);
        if (q == nullptr) return;
        path_field_ = name_field_ = new_row_ = new_field_ = rows_ = empty_ = message_label_ = ok_ = nullptr;
        if (!q->listed) begin(s);
        root.add_class("jage-overlay__box--files");
        add_child(root, "Label", "files-title", "jage-overlay__title", q->title);
        ui::Element& bar = add_child(root, "VisualElement", "", "jage-toolbar");
        add_icon_button(bar, "files-up", Icon::ChevronUp, "The folder above").on_click = [this, &s](ui::Element&) { go(s, std::string(platform::parent_path(folder_))); };
        path_field_ = &field(bar, "files-path", "a folder or a file", typed_ ? path_ : folder_);
        path_field_->on_text_changed = [this](ui::Element& e) { path_ = e.text(); typed_ = true; say({}); };
        if (q->kind != FileDialogKind::Open) add_child(bar, "Button", "files-new", "", "New Folder").on_click = [this, &s](ui::Element&) { name_folder(s, true); };
        new_row_ = &add_child(root, "VisualElement", "files-new-row");
        if (naming_) add_new_row(s);
        ui::Element& list = add_child(root, "ScrollView", "files-list", "jage-overlay__list jage-grow");
        empty_ = &add_child(list, "Label", "files-empty", "jage-hint");
        rows_ = &add_child(list, "ListView", "files-rows", "jage-rows");
        rows_->set_focusable(false);
        rows_->on_bind_row = [this, &s](ui::Element& row, std::size_t i) { if (i < entries_.size()) bind(s, row, i); };
        message_label_ = &add_child(root, "Label", "files-message", "jage-palette-error");
        ui::Element& foot = add_child(root, "VisualElement", "", "jage-toolbar");
        if (q->kind == FileDialogKind::Save) {
            name_field_ = &field(foot, "files-name", "the file's name", name_);
            name_field_->on_text_changed = [this](ui::Element& e) { name_ = e.text(); say({}); };
        } else {
            add_child(foot, "Label", "files-kinds", "jage-dim jage-grow", q->label);
        }
        add_child(foot, "Button", "files-cancel", "", "Cancel").on_click = [this](ui::Element&) { if (choose) choose({}, core::json::Value()); };
        ok_ = &add_child(foot, "Button", "files-ok", "jage-row__button");
        ok_->on_click = [this, &s](ui::Element&) { submit(s, false); };
        show_rows();
        show_message(s);
    }

    bool key(Session& s, platform::Key k) override {
        const ui::Element* focused = rows_ != nullptr && rows_->document() != nullptr ? rows_->document()->focused() : nullptr;
        if (k == platform::Key::Escape) {
            if (naming_) { name_folder(s, false); return true; }
            if (!replace_.empty()) { say({}); return true; }
            return false;
        }
        if (k == platform::Key::Enter) {
            if (focused != nullptr && focused->type() == "Button") return false;
            if (naming_ && focused == new_field_) make_folder(s); else submit(s, true);
            return true;
        }
        const bool down = k == platform::Key::Down || k == platform::Key::PageDown, page = k == platform::Key::PageDown || k == platform::Key::PageUp;
        if ((!down && !page && k != platform::Key::Up) || entries_.empty() || rows_ == nullptr) return false;
        const std::size_t last = entries_.size() - 1, by = page ? 10 : 1;
        const std::size_t to = at_ == kNone ? (down ? 0 : last) : down ? std::min(at_ + by, last) : at_ - std::min(at_, by);
        light(to, false, false);
        rows_->scroll_to_index(to);
        hold_focus();
        return true;
    }

private:
    enum class Then : std::uint8_t { Go, Save, Pick };

    static ui::Element& field(ui::Element& in, std::string_view name, std::string_view hint, const std::string& text) {
        ui::Element& f = add_child(in, "TextField", name, "jage-grow");
        f.set_attribute("placeholder", hint);
        f.set_text(text);
        return f;
    }

    void begin(Session& s) {
        FileQuestion& q = *question(s);
        q.listed = true;
        folder_ = !q.folder.empty() ? q.folder : !folder_.empty() ? folder_ : platform::user_home_directory();
        if (folder_.empty()) folder_ = "/";
        name_ = q.name;
        path_.clear();
        new_name_.clear();
        typed_ = naming_ = false;
        opening_ = true;
        clicks_ = {};
        settle({});
        entries_.clear();
        reading_ = true;
        go(s, folder_);
    }

    // The absolute path a text names: "~" is the person's own folder, a name alone lies in the folder shown.
    [[nodiscard]] std::string named(std::string_view text) const {
        if (text == "~" || text.starts_with("~/")) return platform::normalize_as_used(platform::user_home_directory() + std::string(text.substr(1)));
        return platform::normalize_as_used(text.starts_with("/") || (text.size() > 1 && text[1] == ':') ? std::string(text) : platform::join(folder_, text));
    }

    void look(Session& s, const std::string& path, Then then, bool make = false) {
        const FileQuestion& q = *question(s);
        const auto seen = std::make_shared<Look>();
        const std::uint64_t serial = q.serial, turn = ++turn_;
        const auto work = [seen, path, make, files = q.kind != FileDialogKind::Folder, endings = q.endings] { *seen = look_at(path, make, files, endings); };
        // the panel is there as long as the question is
        const auto done = [this, seen, serial, turn, then](Session& to) {
            const FileQuestion* now = question(to);
            if (now != nullptr && now->serial == serial && now->stage == FileQuestion::Stage::List && turn == turn_) arrived(to, *seen, then);
        };
        std::string error;
        if (!s.start_background("files-list-" + std::to_string(serial) + "-" + std::to_string(turn), "", work, done, error)) { work(); done(s); }
    }
    void go(Session& s, const std::string& path) { if (!path.empty()) look(s, path, Then::Go); }

    void arrived(Session& s, Look& seen, Then then) {
        const FileQuestion& q = *question(s);
        reading_ = false;
        const bool first = std::exchange(opening_, false);
        // the folder of the last question is gone
        if (const std::string home = platform::user_home_directory(); first && seen.found != Look::Found::Folder && !home.empty() && seen.path != home) { folder_ = home; go(s, home); return; }
        if (seen.found == Look::Found::Refused) { say(seen.error); return; }
        if (seen.found == Look::Found::Folder) {
            if (then == Then::Pick) { answer(s, {seen.path}); return; }
            folder_ = seen.path;
            entries_ = std::move(seen.entries);
            typed_ = false;
            if (path_field_ != nullptr) path_field_->set_text(folder_);
            name_folder(s, false);
            hold_focus();
            show_rows();
            say(seen.error);
            return;
        }
        const bool file = seen.found == Look::Found::File;
        const std::string name(platform::file_name(seen.path));
        if (q.kind == FileDialogKind::Save && (file || seen.parent)) {
            if (file && then != Then::Save) { typed_ = false; name_ = name; if (name_field_ != nullptr) name_field_->set_text(name_); }
            if (!file && then != Then::Save) { look(s, completed(q, seen.path), Then::Save); return; }
            if (!file) { answer(s, {seen.path}); return; }
            say(name + " is there already. Replace it?", seen.path);
            return;
        }
        if (q.kind == FileDialogKind::Open && file) { answer(s, {seen.path}); return; }
        show_rows();
        say(file ? name + " is a file, not a folder" : "There is no " + seen.path);
    }

    void answer(Session& s, std::vector<std::string> paths) {
        FileQuestion& q = *question(s);
        q.chosen = std::move(paths);
        q.stage = FileQuestion::Stage::Answered;
        if (choose) choose({}, core::json::Value());
    }

    // Enter goes into a lit folder, the button takes it where a folder is asked for.
    void submit(Session& s, bool enter) {
        const FileQuestion& q = *question(s);
        if (!replace_.empty()) { answer(s, {replace_}); return; }
        if (typed_ && !path_.empty()) { look(s, named(path_), q.kind == FileDialogKind::Folder && !enter ? Then::Pick : Then::Go); return; }
        const bool on_folder = lit_.size() == 1 && entries_[*lit_.begin()].folder;
        if (on_folder && (enter || q.kind == FileDialogKind::Open)) { go(s, platform::join(folder_, entries_[*lit_.begin()].name)); return; }
        if (q.kind == FileDialogKind::Folder) { answer(s, {on_folder ? platform::join(folder_, entries_[*lit_.begin()].name) : folder_}); return; }
        if (q.kind == FileDialogKind::Save) {
            if (name_.empty()) { say("The file has no name yet"); return; }
            look(s, completed(q, named(name_)), Then::Save);
            return;
        }
        std::vector<std::string> paths;
        for (const std::size_t i : lit_) if (!entries_[i].folder) paths.push_back(platform::join(folder_, entries_[i].name));
        if (paths.empty()) say(q.multiple ? "Choose one or more files" : "Choose a file"); else answer(s, std::move(paths));
    }

    // A name without one of the question's endings gets the first.
    static std::string completed(const FileQuestion& q, const std::string& path) { return ends_as(path, q.endings) ? path : path + q.endings.front(); }

    // Enter is the list's again after a press on a button or a row.
    void hold_focus() {
        ui::Element* to = name_field_ != nullptr ? name_field_ : path_field_;
        ui::Document* doc = to != nullptr ? to->document() : nullptr;
        if (doc != nullptr && (doc->focused() == nullptr || doc->focused()->type() != "TextField")) doc->focus(to);
    }

    // Made when it is asked for: a row that was hidden takes no focus before its next style pass.
    void add_new_row(Session& s) {
        ui::Element& bar = add_child(*new_row_, "VisualElement", "", "jage-toolbar");
        new_field_ = &field(bar, "files-new-name", "the new folder's name", new_name_);
        new_field_->on_text_changed = [this](ui::Element& e) { new_name_ = e.text(); say({}); };
        add_child(bar, "Button", "files-make", "", "Make").on_click = [this, &s](ui::Element&) { make_folder(s); };
    }
    void name_folder(Session& s, bool on) {
        if (on == naming_ || new_row_ == nullptr) return;
        naming_ = on;
        new_name_.clear();
        if (on) add_new_row(s); else { new_field_ = nullptr; new_row_->clear_children(); }
        if (ui::Document* doc = new_row_->document()) doc->focus(on ? new_field_ : name_field_ != nullptr ? name_field_ : path_field_);
        say({});
    }
    void make_folder(Session& s) {
        if (new_name_.empty() || new_name_ == "." || new_name_ == ".." || new_name_.find('/') != std::string::npos) { say("A folder cannot have this name"); return; }
        look(s, platform::join(folder_, new_name_), Then::Go, true);
    }

    void light(std::size_t i, bool add, bool range) {
        if (range && at_ != kNone) {
            lit_.clear();
            for (std::size_t k = std::min(at_, i); k <= std::max(at_, i); ++k) lit_.insert(k);
        } else {
            if (!add) lit_.clear();
            if (add && lit_.contains(i)) lit_.erase(i); else lit_.insert(i);
            at_ = i;
        }
        if (name_field_ != nullptr && !entries_[i].folder) { name_ = entries_[i].name; name_field_->set_text(name_); }
        // a row chosen after a path was typed is the choice
        if (typed_) { typed_ = false; if (path_field_ != nullptr) path_field_->set_text(folder_); }
        if (rows_ != nullptr) rows_->refresh_items();
        say({});
    }
    void clicked(Session& s, ui::Element& row, std::size_t i) {
        if (i >= entries_.size()) return;
        const ui::PointerEvent at = row.document() != nullptr ? row.document()->last_pointer() : ui::PointerEvent{};
        const bool several = question(s)->multiple;
        const bool again = clicks_.click(folder_ + "/" + entries_[i].name);
        if (again && !at.ctrl && !at.shift) { light(i, false, false); submit(s, true); return; }
        light(i, several && at.ctrl, several && at.shift);
        hold_focus();
    }

    void bind(Session& s, ui::Element& row, std::size_t i) {
        if (row.child_count() == 0) {
            add_child(row, "VisualElement", "", "jage-icon jage-row__icon").set_picking(false);
            add_child(row, "Label", "", "jage-grow jage-row__name");
            add_child(row, "Label", "", "jage-meta jage-col-date");
        }
        const Entry& e = entries_[i];
        row.set_attribute("class", lit_.contains(i) ? "jage-row jage-row--selected" : "jage-row");
        row.set_name("files-entry-" + e.name);
        row.on_click = [this, &s, i](ui::Element& r) { clicked(s, r, i); };
        if (e.folder) set_icon(*row.child(0), Icon::Folder); else row.child(0)->on_paint = nullptr;
        std::string shown = e.name;
        std::replace_if(shown.begin(), shown.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20; }, ' ');
        row.child(1)->set_text(shown);
        std::string date;
        if (e.modified_ns != 0) { char text[20]; platform::format_local(e.modified_ns, text); date = std::string(text, 16); date[10] = ' '; }
        row.child(2)->set_text(date);
    }
    void show_rows() {
        lit_.clear();
        at_ = kNone;
        if (rows_ == nullptr || empty_ == nullptr) return;
        (void)rows_->configure_list(entries_.size(), kRowHeight);
        rows_->refresh_items();
        if (!entries_.empty()) rows_->scroll_to_index(0);
        empty_->set_text(reading_ ? "Reading the folder..." : "Nothing here to choose");
        empty_->set_inline_property("display", entries_.empty() ? "flex" : "none");
    }

    void settle(std::string message, std::string replace = {}) { message_ = std::move(message); replace_ = std::move(replace); }
    void say(std::string message, std::string replace = {}) {
        if (message == message_ && replace == replace_) return;
        settle(std::move(message), std::move(replace));
        if (message_label_ == nullptr || ok_ == nullptr) return;
        message_label_->set_text(message_);
        message_label_->set_inline_property("display", message_.empty() ? "none" : "flex");
        ok_->set_text(replace_.empty() ? ok_text_ : "Replace");
    }
    void show_message(Session& s) {
        const FileDialogKind kind = question(s)->kind;
        ok_text_ = kind == FileDialogKind::Open ? "Open" : kind == FileDialogKind::Save ? "Save" : "Choose";
        message_label_->set_text(message_);
        message_label_->set_inline_property("display", message_.empty() ? "none" : "flex");
        ok_->set_text(replace_.empty() ? ok_text_ : "Replace");
    }

    std::string folder_, path_, name_, new_name_, message_, replace_, ok_text_;  // path_: the typed one; replace_: the file a second press writes over
    bool typed_ = false, naming_ = false, reading_ = false, opening_ = false;
    std::vector<Entry> entries_;
    std::set<std::size_t> lit_;
    std::size_t at_ = kNone;
    std::uint64_t turn_ = 0;
    DoubleClick clicks_;
    ui::Element *path_field_ = nullptr, *name_field_ = nullptr, *new_row_ = nullptr, *new_field_ = nullptr, *rows_ = nullptr, *empty_ = nullptr, *message_label_ = nullptr, *ok_ = nullptr;
};

}  // namespace

void ask_files(Session& s, FileDialogKind kind, const platform::FileDialogDesc& desc, FilesChosen then) {
    if (files_asked(s)) return;
    std::vector<std::string> chosen;
    const FileDialogState state = platform::begin_file_dialog(kind, desc, chosen);  // no state is kept unless the question goes on
    if (state == FileDialogState::Answered && !chosen.empty()) { then(s, chosen); return; }
    if (state == FileDialogState::Answered || state == FileDialogState::Cancelled) return;
    if (state == FileDialogState::Unavailable && !s.in_window()) { s.log(core::Severity::Info, "editor", "nobody can choose files here: " + std::string(desc.title)); return; }
    static std::uint64_t serials = 0;
    auto q = std::make_unique<FileQuestion>();
    q->kind = kind;
    q->title = std::string(desc.title);
    q->folder = platform::normalize_as_used(desc.directory);
    if (desc.directory.empty()) q->folder.clear();
    q->name = std::string(desc.default_name);
    q->multiple = desc.multiple && kind == FileDialogKind::Open;
    for (const platform::FileFilter& f : desc.filters) {
        q->label += (q->label.empty() ? "" : ", ") + std::string(f.label);
        for (std::size_t at = 0; at < f.extensions.size();) {
            const std::size_t end = std::min(f.extensions.find(',', at), f.extensions.size());
            if (end != at) q->endings.push_back("." + lower(f.extensions.substr(at, end - at)));
            at = end + 1;
        }
    }
    q->project = s.project_revision();
    q->serial = ++serials;
    q->stage = state == FileDialogState::Open ? FileQuestion::Stage::Desktop : FileQuestion::Stage::List;
    q->then = std::move(then);
    s.command_state(kQuestion) = std::move(q);
}

bool files_asked(const Session& s) { return s.find_command_state(kQuestion) != nullptr; }

bool advance_file_question(Session& s) {
    FileQuestion* q = files_asked(s) ? question(s) : nullptr;
    if (q == nullptr) return false;
    if (q->project != s.project_revision()) { end_file_question(s); return false; }
    if (q->stage == FileQuestion::Stage::Desktop) {
        const FileDialogState state = platform::poll_file_dialog(q->chosen);
        if (state == FileDialogState::Open) return false;
        if (state == FileDialogState::Cancelled || (state == FileDialogState::Answered && q->chosen.empty())) { end_file_question(s); return false; }
        q->stage = state == FileDialogState::Answered ? FileQuestion::Stage::Answered : FileQuestion::Stage::List;
    }
    if (q->stage == FileQuestion::Stage::List) return !q->listed;
    const std::unique_ptr<CommandState> answered = std::move(s.command_state(kQuestion));
    q->then(s, q->chosen);
    return false;
}

void file_list_closed(Session& s) {
    if (files_asked(s) && question(s)->stage == FileQuestion::Stage::List) end_file_question(s);
}

void end_file_question(Session& s) { if (files_asked(s)) s.command_state(kQuestion).reset(); }

std::unique_ptr<Panel> make_files_panel() { return std::make_unique<FilesPanel>(); }

}  // namespace jage::editor
