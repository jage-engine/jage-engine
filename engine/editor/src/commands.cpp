#include "jage/editor/commands.hpp"
#include "editor_code.hpp"

#include "jage/assets/assets.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/ui/choices.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <utility>

namespace jage::editor {
void link_builtin_editor_commands() noexcept;  // defined next to the built-in commands: referencing it keeps their registrations in static-library links
namespace {
std::string lower(std::string_view s) { std::string o(s); for (char& c : o) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return o; }
// subsequence score: consecutive matches and word starts score higher; -1 when not a subsequence
int fuzzy(std::string_view query, std::string_view text) {
    if (query.empty()) return 1;
    int score = 0, qi = 0;
    bool consecutive = false;
    for (std::size_t i = 0; i < text.size() && qi < static_cast<int>(query.size()); ++i) {
        if (text[i] == query[static_cast<std::size_t>(qi)]) {
            score += consecutive ? 3 : 1;
            if (i == 0 || text[i - 1] == ' ' || text[i - 1] == '.' || text[i - 1] == '-' || text[i - 1] == '/') score += 2;
            consecutive = true;
            ++qi;
        } else consecutive = false;
    }
    return qi == static_cast<int>(query.size()) ? score : -1;
}
}  // namespace

std::string CommandArgs::str(std::string_view key, std::string_view fallback) const {
    const core::json::Value* v = params.find(std::string(key));
    if (v == nullptr) return std::string(fallback);
    switch (v->type()) {
        case core::json::Type::String: return v->as_string();
        case core::json::Type::Bool:
        case core::json::Type::Int:
        case core::json::Type::Double: return core::json::write(*v);
        default: return std::string(fallback);  // an array or object is never a text: no handler reads one as a path
    }
}
double CommandArgs::num(std::string_view key, double fallback) const { const core::json::Value* v = params.find(std::string(key)); return v != nullptr && (v->type() == core::json::Type::Int || v->type() == core::json::Type::Double) ? v->as_double() : v != nullptr && v->type() == core::json::Type::String ? std::strtod(v->as_string().c_str(), nullptr) : fallback; }
bool CommandArgs::flag(std::string_view key, bool fallback) const { const core::json::Value* v = params.find(std::string(key)); return v != nullptr && v->type() == core::json::Type::Bool ? v->as_bool() : v != nullptr && v->type() == core::json::Type::String ? v->as_string() == "true" : fallback; }
const core::json::Value* CommandArgs::get(std::string_view key) const JAGE_LIFETIMEBOUND { return params.type() == core::json::Type::Object ? params.find(std::string(key)) : nullptr; }
bool CommandArgs::whole(std::string_view key, std::uint64_t fallback, std::uint64_t min, std::uint64_t max, std::uint64_t& out, std::string& error) const {
    if (get(key) == nullptr) { out = fallback; return true; }
    max = std::min(max, kMaxWholeArg);
    const double d = num(key, -1);
    if (!(d >= static_cast<double>(min)) || !(d <= static_cast<double>(max)) || d != std::floor(d)) {
        error = std::string(key) + ": a whole number from " + std::to_string(min) + " to " + std::to_string(max);
        return false;
    }
    out = static_cast<std::uint64_t>(d);
    return true;
}

constinit core::Registry<EditorCommand> editor_command_registry{
    "editor commands", "editor", [](const EditorCommand& c) noexcept { return c.name; }, nullptr,
    [](const EditorCommand& c) noexcept { return c.code == core::CodeUse::Unstated ? std::string_view("states no code use (None or Runs)") : std::string_view(); }};

std::span<const EditorCommand> editor_commands() noexcept {
    link_builtin_editor_commands();
    return editor_command_registry.all();
}

const EditorCommand* find_editor_command(std::string_view name) noexcept {
    link_builtin_editor_commands();
    return editor_command_registry.find(name);
}

std::span<const EditorCommand> editor_commands(const Session& s) noexcept {
    const auto* code = static_cast<const EditorCode*>(s.find_command_state("editor-code"));
    if (!code || code->table.empty()) return editor_commands();
    return code->table;
}

const EditorCommand* find_editor_command(const Session& s, std::string_view name) noexcept {
    if (const auto* c = find_editor_command(name)) return c;
    const auto all = editor_commands(s);
    const auto it = std::ranges::lower_bound(all, name, {}, &EditorCommand::name);
    return it != all.end() && it->name == name ? &*it : nullptr;
}

const CommandAsk* command_ask(const Session& s, std::string_view command, const core::json::Value& given) noexcept {
    if (const auto* ask = command_ask(command, given)) return ask;
    const auto* code = static_cast<const EditorCode*>(s.find_command_state("editor-code"));
    if (code) for (const auto& c : code->commands)
        for (const auto& a : c->asks) if (a.command == command && !given.find(a.param)) return &a;
    return nullptr;
}

std::string undeclared_params(std::string_view command, std::span<const std::string_view> known, const core::json::Value& params) {
    if (params.type() != core::json::Type::Object) return {};
    std::string unknown, takes;
    for (const auto& [key, value] : params.as_object()) {
        if (std::find(known.begin(), known.end(), key) != known.end()) continue;
        const std::string nearest = core::nearest_name(key, known);
        unknown += (unknown.empty() ? "" : ", ") + key + (nearest.empty() ? "" : " (did you mean " + nearest + "?)");
    }
    if (unknown.empty()) return {};
    for (const std::string_view k : known) takes += (takes.empty() ? "" : ", ") + std::string(k);
    return std::string(command) + " takes no parameter " + unknown + "; it takes " + (takes.empty() ? "none" : takes);
}

std::string undeclared_params(const EditorCommand& command, const core::json::Value& params) {
    std::vector<std::string_view> known;
    for (const CommandParam& p : command.params) if (!p.name.empty()) known.push_back(p.name);
    return undeclared_params(command.name, known, params);
}

bool asked_state(const CommandArgs& a, std::string_view key, bool now, bool& next, std::string& error) {
    const core::json::Value* set = a.get(key);
    const core::json::Value* toggle = a.get("toggle");
    for (const auto& [name, v] : {std::pair{key, set}, {std::string_view("toggle"), toggle}})
        if (v != nullptr && v->type() != core::json::Type::Bool) { error = std::string(name) + " is true or false"; return false; }
    next = set != nullptr ? set->as_bool() : now != (toggle != nullptr && toggle->as_bool());
    return true;
}

core::json::Value person_params(std::string_view command, const core::json::Value& params) {
    core::json::Value out = params.type() == core::json::Type::Object ? params : core::json::Value(core::json::Object{});
    if (command == "component.add" && out.find("fit") == nullptr) out.set("fit", core::json::Value(true));
    const EditorCommand* c = find_editor_command(command);
    if (c == nullptr || std::ranges::none_of(c->params, [](const CommandParam& p) { return p.name == "toggle"; })) return out;
    for (const char* state : {"toggle", "on", "show", "enabled", "mode", "orthographic", "light"}) if (out.find(state) != nullptr) return out;
    out.set("toggle", core::json::Value(true));
    return out;
}

bool stays_below(std::string_view p) noexcept {
    if (p.starts_with('/') || p.starts_with('\\') || p.starts_with('~')) return false;
    if (p.size() >= 2 && p[1] == ':' && std::isalpha(static_cast<unsigned char>(p[0])) != 0) return false;
    std::size_t start = 0;
    while (start <= p.size()) {
        const std::size_t end = std::min(p.find_first_of("/\\", start), p.size());
        std::string_view seg = p.substr(start, end - start);
        // only dots and spaces with two dots or more: Windows trims trailing dots and spaces, so it may become ..
        if (seg.find_first_not_of(". ") == std::string_view::npos && std::count(seg.begin(), seg.end(), '.') >= 2) return false;
        start = end + 1;
    }
    return true;
}

namespace {
std::string named(std::string_view key, std::string text) { return key.empty() ? text : std::string(key) + ": " + text; }
}  // namespace

bool project_path(const Session& s, std::string_view key, std::string_view relative, std::string& full, std::string& error) {
    const std::shared_ptr<const platform::ResolvedRoot> root = s.resolved_root();
    if (root == nullptr) { error = named(key, "a path below the project needs an open project: " + platform::detail::quoted(relative)); return false; }
    if (relative.empty()) { error = named(key, "a path below the project is required"); return false; }
    if (root->inside(relative, full, error)) return true;
    error = named(key, std::move(error));
    return false;
}

bool assets_path(const Session& s, std::string_view key, std::string_view relative, std::string& full, std::string& error) {
    const std::shared_ptr<const platform::ResolvedRoot> root = s.resolved_root();
    if (root == nullptr) { error = named(key, "a path below assets/ needs an open project: " + platform::detail::quoted(relative)); return false; }
    if (relative.empty()) { error = named(key, "a path below assets/ is required"); return false; }
    if (assets::project_file(*root, relative, full, error)) return true;
    error = named(key, std::move(error));
    return false;
}

bool write_project_path(const Session& s, std::string_view key, std::string_view relative, std::span<const std::uint8_t> data, std::string& full, std::string& error, bool make_folders) {
    const std::shared_ptr<const platform::ResolvedRoot> root = s.resolved_root();
    if (root == nullptr) { error = named(key, "a path below the project needs an open project: " + platform::detail::quoted(relative)); return false; }
    if (relative.empty()) { error = named(key, "a path below the project is required"); return false; }
    if (root->write_file(relative, data, full, error, make_folders)) return true;
    error = named(key, error.empty() ? "cannot write " + full : std::move(error));
    return false;
}

bool write_project_text(const Session& s, std::string_view key, std::string_view relative, std::string_view text, std::string& full, std::string& error, bool make_folders) {
    return write_project_path(s, key, relative, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), full, error, make_folders);
}

bool project_file(const Session& s, std::string_view value, std::string& file, std::string& error) {
    if (platform::is_absolute(value) && mcp_call()) return caller_path(s, {}, value, Reach::Write, file, error);
    if (platform::is_absolute(value)) { file = std::string(value); return true; }
    return project_path(s, {}, value, file, error);
}

bool write_project_output(const Session& s, std::string_view value, std::span<const std::uint8_t> data, std::string& file, std::string& error, bool make_folders) {
    if (platform::is_absolute(value) && mcp_call()) {
        std::shared_ptr<const platform::ResolvedRoot> root;
        std::string relative;
        if (!mcp_write_target(s, {}, value, root, relative, error)) return false;
        if (root->write_file(relative, data, file, error, make_folders)) return true;
        if (error.empty()) error = "cannot write " + file;
        return false;
    }
    if (platform::is_absolute(value)) {
        file = std::string(value);
        if (make_folders) (void)platform::create_directories(std::string(platform::parent_path(file)));
        if (platform::write_file(file, data)) return true;
        error = "cannot write " + file;
        return false;
    }
    return write_project_path(s, {}, value, data, file, error, make_folders);
}

std::function<bool(std::span<const std::uint8_t>, std::string&, std::string&)> project_output_writer(const Session& s, std::string_view value, std::string& error, bool make_folders) {
    std::shared_ptr<const platform::ResolvedRoot> root = s.resolved_root();
    std::string relative(value);
    if (platform::is_absolute(value)) {
        if (!mcp_call()) return [file_name = std::string(value), make_folders](std::span<const std::uint8_t> data, std::string& file, std::string& why) {
            file = file_name;
            if (make_folders) (void)platform::create_directories(std::string(platform::parent_path(file)));
            if (platform::write_file(file, data)) return true;
            why = "cannot write " + file;
            return false;
        };
        if (!mcp_write_target(s, {}, value, root, relative, error)) return {};
    } else if (root == nullptr) { error = "a path below the project needs an open project: " + platform::detail::quoted(value); return {}; }
    return [root, relative, make_folders](std::span<const std::uint8_t> data, std::string& file, std::string& why) {
        if (root->write_file(relative, data, file, why, make_folders)) return true;
        if (why.empty()) why = "cannot write " + file;
        return false;
    };
}

int palette_score(std::string_view query, std::string_view title, std::string_view name, std::string_view category) {
    constexpr int kBegins = kPaletteCategory / 2;  // above every fuzzy score
    const std::string q = lower(query), c = lower(category);
    const int rank = ui::name_rank(title, query);
    if (rank == 2) return kPaletteCategory + 1;
    if (!q.empty() && q == c) return kPaletteCategory;
    const int st = fuzzy(q, lower(title)), sn = fuzzy(q, lower(name)), sc = fuzzy(q, c);
    const int best = std::max({st, sn, sc >= 0 ? sc - 1 : -1});
    return rank == 1 ? kBegins + std::max(best, 0) : best;
}

namespace {
std::vector<PaletteHit> search(std::span<const EditorCommand> table, std::string_view query, std::size_t limit) {
    std::vector<PaletteHit> hits;
    for (const EditorCommand& c : table) {
        if (c.name == "launcher.open" && launcher_program().empty()) continue;
        const int best = palette_score(query, c.title, c.name, c.category);
        if (best >= 0) hits.push_back(PaletteHit{&c, best});
    }
    std::stable_sort(hits.begin(), hits.end(), [](const PaletteHit& a, const PaletteHit& b) { return a.score != b.score ? a.score > b.score : a.command->title < b.command->title; });
    if (hits.size() > limit) hits.resize(limit);
    return hits;
}
}  // namespace

std::vector<PaletteHit> palette_search(const Session& s, std::string_view query, std::size_t limit) {
    return search(editor_commands(s), query, limit);
}

std::vector<PaletteHit> palette_search(std::string_view query, std::size_t limit) {
    return search(editor_commands(), query, limit);
}

}  // namespace jage::editor
