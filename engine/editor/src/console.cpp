// The Console: filters, search, collapse, stack frames, its panel and its commands (manual 14, "Console").
#include "jage/editor/console.hpp"

#include <algorithm>
#include <charconv>
#include <map>
#include <memory>
#include <optional>
#include <tuple>
#include <utility>

#include "jage/editor/commands.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/ui/choices.hpp"
#include "component_source.hpp"

namespace jage::editor {
using core::json::Array;
using core::json::Object;
using core::json::Value;

namespace {
constexpr const char* kLevels[3] = {"info", "warning", "error"};
constexpr std::uint32_t kRowsPerEntry = 1000;  // without collapse a repeated entry takes this many rows, the last one says how many more
constexpr std::size_t kFrameBytes = 64 * 1024;  // of a message, for its frames

char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }

bool contains(std::string_view text, std::string_view lowered) noexcept {
    return std::search(text.begin(), text.end(), lowered.begin(), lowered.end(), [](char a, char b) { return lower(a) == b; }) != text.end();
}

// The number at `at`, which moves behind it; -1 without one.
int number_at(std::string_view text, std::size_t& at) noexcept {
    int value = -1;
    const auto [end, error] = std::from_chars(text.data() + at, text.data() + text.size(), value);
    if (error != std::errc{}) return -1;
    at = static_cast<std::size_t>(end - text.data());
    return value;
}

// A path of a compiler's message: it ends in a source suffix.
bool source_path(std::string_view p) noexcept {
    for (const std::string_view x : {".cs", ".cpp", ".hpp", ".h", ".mm", ".slang", ".hlsl", ".uss", ".xml", ".uxml", ".json"}) if (p.size() > x.size() && p.ends_with(x)) return true;
    return false;
}

// "<file>(12,5): error CS0103: ..." and "<file>:12:5: error: ...": the file and its line
bool compiler_place(std::string_view line, StackFrame& out) {
    for (const char mark : {'(', ':'})
        for (std::size_t at = line.find(mark); at != std::string_view::npos; at = line.find(mark, at + 1)) {
            const std::string_view file = line.substr(0, at);
            std::size_t next = at + 1;
            if (!source_path(file)) continue;
            const int number = next < line.size() ? number_at(line, next) : -1;
            if (number <= 0 || next >= line.size() || !(line[next] == ',' || line[next] == ')' || line[next] == ':')) continue;
            // the path starts after the words before it: "compile failed: /game/source/A.cs(3,1)"
            std::size_t begin = 0;
            if (const std::size_t lead = file.rfind(": "); lead != std::string_view::npos) begin = lead + 2;
            out.file = std::string(file.substr(begin));
            out.line = number;
            if (line[next] != ')' && ++next < line.size()) out.column = std::max(number_at(line, next), 0);
            return true;
        }
    return false;
}
}  // namespace

std::vector<StackFrame> stack_frames(std::string_view message) {
    std::vector<StackFrame> out;
    message = message.substr(0, kFrameBytes);
    for (std::size_t at = 0; at < message.size();) {
        std::size_t end = message.find('\n', at);
        if (end == std::string_view::npos) end = message.size();
        std::string_view line = message.substr(at, end - at);
        at = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
        StackFrame frame;
        if (line.starts_with("at ")) {
            frame.text = std::string(line);
            // "at Game.Door.Open(Int32) in /game/source/Door.cs:line 12"
            std::size_t in = line.find(") in ");
            const std::size_t mark = line.rfind(":line ");
            if (in != std::string_view::npos && mark != std::string_view::npos && mark > ++in) {
                std::size_t digits = mark + 6;
                frame.file = std::string(line.substr(in + 4, mark - in - 4));
                frame.line = digits < line.size() ? std::max(number_at(line, digits), 1) : 1;
            }
            out.push_back(std::move(frame));
        } else if (compiler_place(line, frame)) {
            frame.text = std::string(line);
            out.push_back(std::move(frame));
        }
    }
    return out;
}

ConsoleRows console_rows(std::span<const ConsoleEntry> entries, const ConsoleView& view) {
    ConsoleRows out;
    std::string search = view.search;
    std::transform(search.begin(), search.end(), search.begin(), lower);
    const bool on[3] = {view.info, view.warning, view.error};
    std::map<std::string_view, std::size_t> subsystems;
    std::map<std::tuple<core::Severity, std::string_view, std::string_view>, std::size_t> known;  // the row of each message
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const ConsoleEntry& e = entries[i];
        const std::size_t level = console_level(e.severity);
        if (!search.empty() && !contains(e.message, search) && !contains(e.subsystem, search) && !contains(e.file, search)) continue;
        const bool source = view.subsystem.empty() || e.subsystem == view.subsystem;
        if (source) ++out.severities[level];
        if (on[level]) ++subsystems[e.subsystem];
        if (!source || !on[level]) continue;
        if (view.collapse) {
            const auto [it, added] = known.try_emplace({e.severity, e.subsystem, e.message}, out.rows.size());
            if (added) out.rows.push_back({i, 0});
            out.rows[it->second].count += e.count;
            if (e.sequence == view.selected) out.selected = it->second;
            continue;
        }
        if (e.sequence == view.selected) out.selected = out.rows.size();
        const std::uint32_t rows = e.one_row ? 1u : std::min(e.count, kRowsPerEntry);
        for (std::uint32_t k = 0; k + 1 < rows; ++k) out.rows.push_back({i, 1});
        out.rows.push_back({i, e.count - (rows - 1)});
    }
    for (const auto& [name, count] : subsystems) out.subsystems.emplace_back(std::string(name), count);
    return out;
}

void Session::set_console_view(ConsoleView view) {
    if (view.selected != 0 && console_rows(console(), view).selected == static_cast<std::size_t>(-1)) view.selected = 0;
    console_view = std::move(view);
    if (console_view.selected == unread_error_) unread_error_ = 0;
    ++console_revision_;
}

std::string console_text(const ConsoleEntry& e) {
    char utc[21];
    platform::format_utc(e.last_ns, utc);
    return std::string(utc) + " " + severity_name(e.severity) + " " + e.subsystem + ": " + e.message + (e.count > 1 ? " (x" + std::to_string(e.count) + ")" : "");
}

namespace {
std::string clock_text(std::int64_t wall) {
    char local[20];
    platform::format_local(wall, local);
    return std::string(local + 11, 8);
}

// "18 info", "1 warning", "15 warnings"
std::string count_text(std::size_t level, std::size_t count) { return std::to_string(count) + " " + kLevels[level] + (level > 0 && count != 1 ? "s" : ""); }

const ConsoleEntry* entry_of(const Session& s, std::uint64_t sequence) {
    const auto it = std::ranges::find_if(s.console(), [&](const ConsoleEntry& e) { return e.sequence == sequence; });
    return it != s.console().end() ? &*it : nullptr;
}

Value obj(std::initializer_list<std::pair<const char*, Value>> fields) { Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return Value(std::move(o)); }
Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }

struct NamedObject { std::string document; std::uint64_t stable = 0; };
// The object an entry names as "chunk <key>: object "<name>" (<stable id>)", in the open world's chunk or always-loaded set or in a "scene <name>".
std::optional<NamedObject> named_object(Session& s, std::string_view message) {
    const std::size_t object = message.find(": object \""), at = object == std::string_view::npos ? object : message.find("\" (", object + 1);
    if (at == std::string_view::npos) return std::nullopt;
    const std::size_t end = message.find(')', at);
    NamedObject out;
    if (end == std::string_view::npos || !scene::parse_stable_ref(message.substr(at + 3, end - at - 3), out.stable)) return std::nullopt;
    constexpr std::string_view kChunk = "chunk ", kScene = "scene ";
    if (message.starts_with(kScene)) out.document = std::string(message.substr(kScene.size(), object - kScene.size()));
    else if (s.world_editing() == nullptr) return std::nullopt;
    else out.document = s.world_editing()->world + (message.starts_with(kChunk) ? "/" + std::string(message.substr(kChunk.size(), object - kChunk.size())) : std::string());
    return out;
}
// Selects it and frames it in the Scene view.
void show_object(Session& s, std::uint64_t sequence) {
    if (s.run("console.select", obj({{"sequence", whole(sequence)}})).ok) (void)s.run("view.focus");
}

class ConsolePanel : public Panel {
public:
    std::string_view id() const noexcept override { return "console"; }
    void tick(Session& s, ui::Element& root, float) override {
        if (ui::Element* rows = root.find("console-rows"); rows != nullptr && rows->document() != nullptr) {
            const ui::Element* view = root.find("console-list");
            const float top = rows->document()->list_scroll_offset(*rows), bottom = top + (view != nullptr ? view->box().world.height : 0);
            at_end_ = view == nullptr || bottom >= static_cast<float>(shown_.rows.size()) * kRowHeight - kRowHeight;
            // the list gets its height beside the detail with the layouts after the build
            if (settle_ > 0 && shown_.selected < shown_.rows.size()) {
                --settle_;
                const ui::Element* row = root.find("console-entry-" + std::to_string(s.console_view.selected));
                const ui::Rect* in = view != nullptr ? &view->box().world : nullptr;
                const bool whole = row != nullptr && in != nullptr && row->box().world.y >= in->y && row->box().world.y + row->box().world.height <= in->y + in->height;
                if (!whole) rows->scroll_to_index(shown_.selected);
            }
        }
        if (s.console_revision() != seen_) dirty = true;  // a new or repeated entry, or another view
    }
    void build(Session& s, ui::Element& root) override {
        seen_ = s.console_revision();
        const ConsoleView& view = s.console_view;
        shown_ = console_rows(s.console(), view);
        ui::Element& bar = add_child(root, "VisualElement", "", "jage-panelbar");
        ui::Element& clear = add_child(bar, "Button", "console-clear", "", "Clear");
        clear.set_attribute("tooltip", "Clear the console");
        clear.on_click = [&s](ui::Element&) { (void)s.run("console.clear"); };
        ui::Element& switches = add_child(bar, "VisualElement", "", "jage-segment");
        toggle(s, switches, "console-clear-on-play", "clear_on_play", view.clear_on_play, "Clear on Play", "Start every Play with an empty console");
        toggle(s, switches, "console-collapse", "collapse", view.collapse, "Collapse", "Show equal entries as one row with their count");
        segment_ends(switches);
        ui::Element& field = add_child(bar, "VisualElement", "", "jage-search jage-grow");
        ui::Element& search = add_child(field, "TextField", "console-search", "jage-search__field jage-grow");
        add_icon(field, Icon::Search, "jage-search__icon");
        search.set_attribute("placeholder", "Search");
        search.set_text(view.search);
        search.on_text_changed = [&s](ui::Element& e) { (void)s.run("console.view", obj({{"search", Value(e.text())}})); };
        subsystem_menu(s, bar);
        ui::Element& filters = add_child(bar, "VisualElement", "console-filters", "jage-segment");
        const bool on[3] = {view.info, view.warning, view.error};
        for (std::size_t i = 0; i < 3; ++i) {
            ui::Element& t = toggle(s, filters, std::string("console-") + kLevels[i], kLevels[i], on[i], count_text(i, shown_.severities[i]), std::string(on[i] ? "Hide " : "Show ") + kLevels[i] + " entries");
            t.set_attribute("class", t.attribute("class") + " jage-console-filter--" + kLevels[i]);
        }
        segment_ends(filters);
        ui::Element& copy = add_child(bar, "Button", "console-copy-all", "", "Copy all");
        copy.set_attribute("tooltip", "Copy every entry the filters show");
        copy.on_click = [&s](ui::Element&) { (void)s.run("console.copy", obj({{"all", Value(true)}})); };

        ui::Element& list = add_child(root, "ScrollView", "console-list", "jage-grow");
        if (shown_.rows.empty()) {
            add_child(list, "Label", "", "jage-hint", s.console().empty() ? "The console is empty" : "No entry matches the search and the filters");
        } else {
            // one row of fixed height per entry, an element only for those in view
            ui::Element& rows = add_child(list, "ListView", "console-rows", "jage-rows");
            rows.on_bind_row = [this, &s](ui::Element& row, std::size_t index) { if (index < shown_.rows.size() && shown_.rows[index].entry < s.console().size()) fill(s, row, index); };
            (void)rows.configure_list(shown_.rows.size(), kRowHeight);
            // an entry chosen anew comes into view; the list follows the newest one only while it stands at the end
            const bool anew = view.selected != chosen_ && shown_.selected < shown_.rows.size();
            if (anew) settle_ = 4;
            if (anew) rows.scroll_to_index(shown_.selected);
            else if (at_end_ && shown_.selected >= shown_.rows.size()) rows.scroll_to_index(shown_.rows.size() - 1);
        }
        chosen_ = view.selected;
        if (const ConsoleEntry* chosen = entry_of(s, view.selected)) detail(s, root, *chosen);
    }

private:
    static constexpr float kRowHeight = 22;  // --row-h

    ui::Element& toggle(Session& s, ui::Element& parent, const std::string& name, const char* key, bool on, const std::string& text, const std::string& tooltip) {
        ui::Element& t = add_child(parent, "Button", name, on ? "jage-seg jage-seg--on" : "jage-seg", text);
        t.set_attribute("tooltip", tooltip);
        t.on_click = [&s, key, on](ui::Element&) { (void)s.run("console.view", obj({{key, Value(!on)}})); };
        return t;
    }

    void subsystem_menu(Session& s, ui::Element& bar) {
        std::vector<std::string> names{""};
        std::string choices = "All sources";
        std::size_t at = 0;
        const std::string& chosen = s.console_view.subsystem;
        bool listed = chosen.empty();
        for (const auto& [name, count] : shown_.subsystems) {
            if (name.empty()) continue;
            if (name == chosen) { at = names.size(); listed = true; }
            names.push_back(name);
            ui::append_choice(choices, name + " (" + std::to_string(count) + ")");
        }
        if (!listed) { at = names.size(); names.push_back(chosen); ui::append_choice(choices, chosen + " (0)"); }
        ui::Element& menu = add_child(bar, "Dropdown", "console-subsystem", "");
        menu.set_attribute("choices", choices);
        menu.set_attribute("tooltip", "Show the entries of one source");
        menu.set_selected_index(at);
        menu.on_change = [&s, names](ui::Element& e) { if (e.selected_index() < names.size()) (void)s.run("console.view", obj({{"subsystem", Value(names[e.selected_index()])}})); };
    }

    // Makes `r` the row of one entry, whatever entry it showed before: its children are made once and reused.
    void fill(Session& s, ui::Element& r, std::size_t index) {
        const ConsoleRow& row = shown_.rows[index];
        const ConsoleEntry& e = s.console()[row.entry];
        if (r.child_count() == 0) {
            add_child(r, "Label", "", "jage-console__time");
            add_child(r, "Label", "", "jage-console__sub");
            add_child(r, "Label", "", "jage-grow jage-row__name jage-console__line");
            add_child(r, "Label", "", "jage-console__count");
            add_child(r, "Button", "", "", "open");
            add_child(r, "Button", "", "", "retry");
            add_child(r, "Button", "", "", "show object");
            add_child(r, "Button", "", "", "code editor").set_attribute("tooltip", "Choose the program scripts open in");
        }
        r.set_attribute("class", std::string(index == shown_.selected ? "jage-row jage-row--selected jage-console--" : "jage-row jage-console--") + kLevels[console_level(e.severity)]);
        r.set_name("console-entry-" + std::to_string(e.sequence));
        r.set_picking(true);
        r.child(0)->set_text(clock_text(e.last_ns));
        r.child(1)->set_text(e.subsystem);
        r.child(2)->set_text(console_summary(e.message));
        r.child(3)->set_text(row.count > 1 ? std::to_string(row.count) : std::string());
        r.child(3)->set_inline_property("display", row.count > 1 ? "flex" : "none");
        const std::uint64_t sequence = e.sequence;
        r.on_click = [this, &s, sequence, index](ui::Element&) {
            if (clicks_.click(std::to_string(sequence))) { (void)s.run("console.open", obj({{"sequence", whole(sequence)}})); return; }
            (void)s.run("console.select", obj({{"sequence", whole(index == shown_.selected ? 0 : sequence)}}));
        };
        ui::Element& open = *r.child(4);
        open.set_inline_property("display", e.file.empty() ? "none" : "flex");
        open.set_attribute("tooltip", "Open in " + code_editor_label(s));
        if (e.file.empty()) open.on_click = nullptr;
        else open.on_click = [&s, sequence](ui::Element&) { (void)s.run("console.open", obj({{"sequence", whole(sequence)}})); };
        ui::Element& retry = *r.child(5);
        const bool import = e.subsystem == "assets" && e.severity >= core::Severity::Warning;
        retry.set_inline_property("display", import ? "flex" : "none");
        if (import) retry.on_click = [&s](ui::Element&) { (void)s.run("asset.scan", obj({{"failed", Value(true)}})); };
        else retry.on_click = nullptr;
        ui::Element& show = *r.child(6);
        const bool names = !s.playing() && named_object(s, e.message).has_value();
        show.set_inline_property("display", names ? "flex" : "none");
        if (names) show.on_click = [&s, sequence](ui::Element&) { show_object(s, sequence); };
        else show.on_click = nullptr;
        ui::Element& setting = *r.child(7);
        setting.set_inline_property("display", e.code_editor ? "flex" : "none");
        if (e.code_editor) setting.on_click = [&s](ui::Element&) { (void)s.run("prefs.open", obj({{"page", Value("tools")}})); };
        else setting.on_click = nullptr;
    }

    // The chosen entry: when, how often and from where, the whole message, and its frames as rows that open their source.
    void detail(Session& s, ui::Element& root, const ConsoleEntry& e) {
        ui::Element& head = add_child(root, "VisualElement", "console-detail-head", "jage-panelbar jage-console__head");
        std::string when = clock_text(e.first_ns);
        if (e.count > 1) when += " to " + clock_text(e.last_ns) + ", " + std::to_string(e.count) + " times";
        add_child(head, "Label", "console-detail-about", "jage-dim jage-grow", when + ", " + e.subsystem + ", " + severity_name(e.severity));
        const std::uint64_t sequence = e.sequence;
        ui::Element& copy = add_child(head, "Button", "console-copy", "", "Copy");
        copy.set_attribute("tooltip", "Copy this entry with its whole message");
        copy.on_click = [&s, sequence](ui::Element&) { (void)s.run("console.copy", obj({{"sequence", whole(sequence)}})); };
        if (!s.playing() && named_object(s, e.message).has_value()) {
            ui::Element& show = add_child(head, "Button", "console-show-object", "", "Show Object");
            show.set_attribute("tooltip", "Select the object this entry names and frame it in the Scene view");
            show.on_click = [&s, sequence](ui::Element&) { show_object(s, sequence); };
        }
        ui::Element& close = add_icon_button(head, "console-detail-close", Icon::Close, "Close the detail");
        close.on_click = [&s](ui::Element&) { (void)s.run("console.select", obj({{"sequence", Value(0)}})); };
        ui::Element& body = add_child(root, "ScrollView", "console-detail", "jage-console__detail");
        const std::vector<StackFrame> frames = stack_frames(e.message);
        // the frames stand below as rows, so the text ends where the stack begins
        std::string text = e.message;
        if (const std::size_t stack = text.find("\n   at "); stack != std::string::npos && !frames.empty()) text.resize(stack);
        add_child(body, "Label", "console-detail-text", std::string("jage-console__text jage-console--") + kLevels[console_level(e.severity)], text);
        for (std::size_t i = 0; i < frames.size(); ++i) {
            const StackFrame& f = frames[i];
            const std::string file = s.source_path(f.file);
            const bool source = !file.empty();
            // the file as the project names it instead of the assembly's mapped path
            std::string text_of_frame = f.text;
            const std::string root_folder = s.project_folder() + "/";
            if (const std::size_t at = source ? text_of_frame.find(f.file) : std::string::npos; at != std::string::npos) text_of_frame.replace(at, f.file.size(), file.starts_with(root_folder) ? file.substr(root_folder.size()) : file);
            ui::Element& row = add_child(body, source ? "Button" : "Label", "console-frame-" + std::to_string(i), source ? "jage-console__frame jage-console__frame--source" : "jage-console__frame", text_of_frame);
            if (!source) continue;
            row.set_attribute("tooltip", "Open " + f.file + " at line " + std::to_string(f.line));
            row.on_click = [&s, sequence, i](ui::Element&) { (void)s.run("console.open", obj({{"sequence", whole(sequence)}, {"frame", whole(i)}})); };
        }
    }

    std::uint64_t seen_ = 0;  // the console revision the panel shows
    ConsoleRows shown_;
    std::uint64_t chosen_ = 0;  // the entry of the last build
    bool at_end_ = true;
    int settle_ = 0;  // frames in which the chosen row is still brought into view
    DoubleClick clicks_;
};

Value entry_json(const ConsoleEntry& e, std::uint64_t count) {
    Object o;
    o.emplace_back("severity", Value(static_cast<std::int64_t>(e.severity)));
    o.emplace_back("subsystem", Value(e.subsystem));
    o.emplace_back("message", Value(e.message));
    o.emplace_back("count", whole(count));
    o.emplace_back("sequence", whole(e.sequence));
    if (!e.file.empty()) { o.emplace_back("file", Value(e.file)); o.emplace_back("line", Value(static_cast<std::int64_t>(e.line))); }
    return Value(std::move(o));
}

CommandResult console_clear(Session& s, const CommandArgs&) { s.clear_console(); return CommandResult::success(); }

CommandResult console_list(Session& s, const CommandArgs& a) {
    Array out;
    if (a.flag("shown")) for (const auto visible_console = console_rows(s.console(), s.console_view); const ConsoleRow& r : visible_console.rows) out.push_back(entry_json(s.console()[r.entry], r.count));
    else for (const ConsoleEntry& e : s.console()) out.push_back(entry_json(e, e.count));
    return CommandResult::success(Value(std::move(out)));
}

CommandResult console_view(Session& s, const CommandArgs& a) {
    ConsoleView view = s.console_view;
    if (a.get("search") != nullptr) view.search = a.str("search");
    if (a.get("subsystem") != nullptr) view.subsystem = a.str("subsystem");
    for (const auto& [key, to] : {std::pair<const char*, bool*>{"info", &view.info}, {"warning", &view.warning}, {"error", &view.error}, {"collapse", &view.collapse}, {"clear_on_play", &view.clear_on_play}})
        if (a.get(key) != nullptr) *to = a.flag(key);
    s.set_console_view(view);
    const ConsoleRows rows = console_rows(s.console(), view);
    Object sources;
    for (const auto& [name, count] : rows.subsystems) sources.emplace_back(name, whole(count));
    return CommandResult::success(Value(Object{{"search", Value(view.search)}, {"subsystem", Value(view.subsystem)}, {"info", Value(view.info)}, {"warning", Value(view.warning)}, {"error", Value(view.error)},
                                               {"collapse", Value(view.collapse)}, {"clear_on_play", Value(view.clear_on_play)}, {"rows", whole(rows.rows.size())},
                                               {"counts", Value(Object{{"info", whole(rows.severities[0])}, {"warning", whole(rows.severities[1])}, {"error", whole(rows.severities[2])}})}, {"subsystems", Value(std::move(sources))}}));
}

// The entry a command names, the chosen one without a name.
const ConsoleEntry* named_entry(Session& s, const CommandArgs& a, std::string& error) {
    const std::uint64_t sequence = a.get("sequence") != nullptr ? static_cast<std::uint64_t>(std::max(0.0, a.num("sequence"))) : s.console_view.selected;
    const ConsoleEntry* e = entry_of(s, sequence);
    if (e == nullptr) error = sequence == 0 ? "no console entry is chosen: console.select, or sequence" : "no console entry " + std::to_string(sequence);
    return e;
}

// Selects the object an entry names.
bool select_named_object(Session& s, std::string_view message) {
    const std::optional<NamedObject> named = s.playing() ? std::nullopt : named_object(s, message);
    if (!named.has_value()) return false;
    const auto& [document, stable] = *named;
    std::string error;
    const OpenDocument* d = s.load_scene(document, false, error);
    if (d == nullptr) return false;
    for (const scene::LocalId id : d->doc->all()) {
        if (d->doc->find(id)->stable != stable) continue;
        s.set_active(document);
        s.select({id}, id);
        return true;
    }
    return false;
}

CommandResult console_select(Session& s, const CommandArgs& a) {
    std::string error;
    if (a.num("sequence") == 0) { ConsoleView view = s.console_view; view.selected = 0; s.set_console_view(view); return CommandResult::success(); }
    const ConsoleEntry* e = named_entry(s, a, error);
    if (e == nullptr) return CommandResult::fail(error);
    ConsoleView view = s.console_view;
    view.selected = e->sequence;
    // an entry the filters hide comes into view
    if (console_rows(s.console(), view).selected == static_cast<std::size_t>(-1)) {
        view.search.clear();
        view.subsystem.clear();
        (console_level(e->severity) == 2 ? view.error : console_level(e->severity) == 1 ? view.warning : view.info) = true;
    }
    s.set_console_view(view);
    (void)select_named_object(s, std::string(e->message));  // the selection may add entries: a copy
    e = named_entry(s, a, error);
    if (e == nullptr) return CommandResult::success();
    Array frames;
    for (const StackFrame& f : stack_frames(e->message)) {
        Object o{{"text", Value(f.text)}};
        if (!f.file.empty()) { o.emplace_back("file", Value(f.file)); o.emplace_back("line", Value(static_cast<std::int64_t>(f.line))); }
        frames.emplace_back(std::move(o));
    }
    Value out = entry_json(*e, e->count);
    out.set("frames", Value(std::move(frames)));
    return CommandResult::success(std::move(out));
}

CommandResult console_copy(Session& s, const CommandArgs& a) {
    std::string text, error;
    if (a.flag("all")) {
        for (const auto visible_console = console_rows(s.console(), s.console_view); const ConsoleRow& r : visible_console.rows) {
            ConsoleEntry e = s.console()[r.entry];
            e.count = static_cast<std::uint32_t>(r.count);
            text += console_text(e) + "\n";
        }
    } else {
        const ConsoleEntry* e = named_entry(s, a, error);
        if (e == nullptr) return CommandResult::fail(error);
        text = console_text(*e);
    }
    platform::set_clipboard_text(text);
    return CommandResult::success(Value(Object{{"text", Value(std::move(text))}}));
}

CommandResult console_open(Session& s, const CommandArgs& a) {
    std::string error;
    const ConsoleEntry* e = named_entry(s, a, error);
    if (e == nullptr) return CommandResult::fail(error);
    std::string file = e->file;
    int line = e->line, column = e->column;
    if (a.get("frame") != nullptr) {
        const std::vector<StackFrame> frames = stack_frames(e->message);
        const auto i = static_cast<std::size_t>(std::max(0.0, a.num("frame")));
        if (i >= frames.size() || frames[i].file.empty()) return CommandResult::fail("the entry has no frame " + std::to_string(i) + " with a source");
        file = frames[i].file;
        line = frames[i].line;
        column = frames[i].column;
    }
    if (file.empty()) return CommandResult::fail("the entry names no source file");
    if (const std::string found = s.source_path(file); !found.empty()) file = found;
    Object open{{"file", Value(file)}, {"line", Value(static_cast<std::int64_t>(line))}};
    if (column > 0) open.emplace_back("column", Value(static_cast<std::int64_t>(column)));
    if (a.flag("dry_run")) open.emplace_back("dry_run", Value(true));
    return s.run("script.open", Value(std::move(open)));
}

constexpr CommandParam kList[] = {{"shown", "bool", "only the rows the Console shows: searched, filtered and collapsed as console.view sets it", false}};
constexpr CommandParam kView[] = {{"search", "string", "text in the message, the source or the file, without case; empty for all", false}, {"subsystem", "string", "only the entries of this source; empty for all", false},
                                  {"info", "bool", "show information", false}, {"warning", "bool", "show warnings", false}, {"error", "bool", "show errors", false},
                                  {"collapse", "bool", "equal entries as one row with their count", false}, {"clear_on_play", "bool", "every Play starts with an empty console", false}};
constexpr CommandParam kSelect[] = {{"sequence", "number", "the entry's sequence; 0 closes the detail", true}};
constexpr CommandParam kCopy[] = {{"sequence", "number", "the entry's sequence; the chosen entry when absent", false}, {"all", "bool", "every row the Console shows", false}};
constexpr CommandParam kOpen[] = {{"sequence", "number", "the entry's sequence; the chosen entry when absent", false}, {"frame", "number", "the index of a stack frame; the first place the message names when absent", false}, {"dry_run", "bool", "only report what would start", false}};
constexpr CommandParam kNone[] = {{"", "", "", false}};
}  // namespace

std::unique_ptr<Panel> make_console_panel() { return std::make_unique<ConsolePanel>(); }

JAGE_EDITOR_COMMAND("console.clear", "Clear Console", "View", "", "clears the console", kNone, &console_clear, false, false, false, None);
JAGE_EDITOR_COMMAND("console.list", "Console Entries", "View", "", "the console entries, or the rows the Console shows", kList, &console_list, false, false, false, None);
JAGE_EDITOR_COMMAND("console.view", "Console View", "View", "", "sets the Console's search, filters, collapse and clear on Play, and returns them with what each filter would show", kView, &console_view, false, false, false, None);
JAGE_EDITOR_COMMAND("console.select", "Choose Console Entry", "View", "", "shows an entry's whole message and stack, and returns them", kSelect, &console_select, false, false, false, None);
JAGE_EDITOR_COMMAND("console.copy", "Copy Console Entry", "View", "Cmd+Shift+C", "copies the chosen entry, or every row the Console shows, to the clipboard", kCopy, &console_copy, false, false, false, None);
JAGE_EDITOR_COMMAND("console.open", "Open Console Source", "View", "", "opens the source an entry or one of its stack frames names in the code editor", kOpen, &console_open, false, false, false, None);

}  // namespace jage::editor
