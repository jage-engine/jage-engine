// UI authoring (manual 14, "Creating UI"): the starter files, ui.new, ui.stylesheet.new, ui.panel.new, ui.open, ui.documents, ui.dump, ui.reload.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/session_files.hpp"
#include "edit_step.hpp"
#include "jage/editor/ui_authoring.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/components.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/ui/components.hpp"
#include "jage/ui/document.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr std::string_view kMarkup = R"(<UI xmlns="urn:jage:ui">
  <VisualElement name="root" class="root" picking="ignore">
    <VisualElement name="panel" class="panel">
      <Label name="title" class="title" text="__NAME__"/>
      <Label name="hint" class="hint" text="Edit __NAME__.xml and __NAME__.uss: the Game tab follows each save."/>
      <Button name="start" class="button" text="Start"/>
    </VisualElement>
  </VisualElement>
</UI>
)";

constexpr std::string_view kStyle = R"(:root {
  --ink: #f3f0ff;
  --dim: #b4b8f0;
  --panel: rgba(14, 16, 34, 0.82);
  --accent: #6c63ff;
}

.root { position: absolute; left: 0; top: 0; right: 0; bottom: 0; }
.panel { position: absolute; left: 48px; top: 40px; width: 440px; padding: 24px; background-color: var(--panel); border-radius: 12px; }
.title { color: var(--ink); font-size: 34px; font-style: bold; }
.hint { color: var(--dim); font-size: 17px; margin-top: 8px; white-space: normal; }
.button { margin-top: 20px; width: 160px; height: 44px; background-color: var(--accent); color: var(--ink); border-width: 0; border-radius: 8px; font-size: 18px; }
.button:hover { background-color: #8a83ff; }
)";

constexpr std::string_view kSheet = R"(/* __NAME__: add it to a UiDocument's stylesheet field or name it in a markup's <Style src="__NAME__.uss"/>. */
.__NAME__ { color: #f3f0ff; }
)";

constexpr std::string_view kPanel = R"({
  "format": "jage-panel-settings",
  "name": "__NAME__",
  "scale_mode": "scale-with-screen-size",
  "screen_match_mode": "match-width-or-height",
  "reference_resolution": [1280, 720],
  "match": 0.5,
  "sort_order": 0
}
)";

std::string fill(std::string_view text, std::string_view name) {
    std::string out(text);
    for (std::size_t at = out.find("__NAME__"); at != std::string::npos; at = out.find("__NAME__", at + name.size())) out.replace(at, 8, name);
    return out;
}

std::string lower(std::string_view s) { std::string o(s); for (char& c : o) c = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; return o; }

// A text argument as typed on the command line too: `name=123` arrives as a number, `name=true` as a bool.
std::string text_arg(const CommandArgs& a, const char* key, std::string_view fallback) {
    const Value* v = a.get(key);
    if (v == nullptr) return std::string(fallback);
    if (v->type() == core::json::Type::Bool) return v->as_bool() ? "true" : "false";
    if (v->type() == core::json::Type::Int) return std::to_string(v->as_int());
    if (v->type() == core::json::Type::Double) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.17g", v->as_double());
        return buf;
    }
    return a.str(key, fallback);
}

// The folder below assets a create writes into: `folder` as given (backslashes as slashes, none at the end), else ui.
std::string folder_arg(const CommandArgs& a) {
    std::string f = text_arg(a, "folder", "ui");
    for (char& c : f) if (c == '\\') c = '/';
    while (f.size() > 1 && f.back() == '/') f.pop_back();
    return f;
}

// The character at `at` as a message names it: a whole UTF-8 sequence, a control character or a stray byte as \xNN.
std::string char_at(std::string_view text, std::size_t at, std::size_t& length) {
    const auto c = static_cast<unsigned char>(text[at]);
    const std::size_t n = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
    bool whole = n != 0 && at + n <= text.size();
    for (std::size_t k = 1; whole && k < n; ++k) whole = (static_cast<unsigned char>(text[at + k]) & 0xC0) == 0x80;
    if (!whole || c < 0x20 || c == 0x7F) {
        length = 1;
        char buf[8];
        std::snprintf(buf, sizeof buf, "\\x%02X", c);
        return buf;
    }
    length = n;
    return std::string(text.substr(at, n));
}

// `assets/<path>` checked below the project's resolved root: a link that leaves the project is refused, nothing is written then.
bool asset_full(Session& s, std::string_view path, std::string& full, std::string& error) {
    assets::Database* db = s.assets();
    if (db == nullptr) { error = "no asset database"; return false; }
    if (!assets::project_file(db->project(), path, full, error)) { error = "assets/" + std::string(path) + " is refused: " + error; return false; }
    return true;
}

// The files ui.new wrote, backed by FileTransaction: undo leaves any edited file as it is, redo writes back only untouched files.
class UiFilesEffect final : public scene::UndoEffect {
public:
    Session* session = nullptr;
    std::shared_ptr<FileTransaction> tx;
    std::vector<std::string> paths;  // below assets/
    std::size_t bytes() const noexcept override { return 0; }
    static bool taken_in(Session& s, const std::vector<std::string>& changed, std::string& error) { return take_in(s, changed, error); }
    bool undo(std::string& error) override {
        if (tx == nullptr) return true;
        const FileResult r = tx->undo(OnChange::Leave);
        if (!r.ok) { error = r.text(); return false; }
        for (const std::string& left : r.left) session->log(core::Severity::Warning, "ui", "undo keeps " + left + ": it was edited after ui.new wrote it");
        return taken_in(*session, paths, error);
    }
    bool redo(std::string& error) override {
        if (tx == nullptr) return true;
        const FileResult r = tx->redo(OnChange::Leave);
        if (!r.ok) { error = r.text(); return false; }
        return taken_in(*session, paths, error);
    }
};

// Plans and writes the starter files for ui.new through one FileTransaction; a failure leaves nothing on disk.
bool write_ui_new_files(Session& s, const std::string& folder, const std::string& name, std::vector<std::string>& out_paths, std::shared_ptr<FileTransaction>& out_tx, std::string& error) {
    if (std::string why = ui_create_error(s, UiFileKind::Document, folder, name); !why.empty()) { error = why; return false; }
    std::vector<GuardedWrite> writes;
    for (const std::string& path : ui_file_paths(UiFileKind::Document, folder, name)) {
        std::string full;
        if (!asset_full(s, path, full, error)) return false;
        writes.push_back(GuardedWrite{"assets/" + path, ui_starter(UiFileKind::Document, path, name), std::nullopt, false});
        out_paths.push_back(path);
    }
    GuardedOptions opts;
    opts.passing = false;
    opts.transaction = &out_tx;
    return write_guarded_files(s, "Create UI " + name, std::move(writes), error, opts);
}

std::string id_of_path(Session& s, const std::string& path) {
    const auto r = s.assets() != nullptr ? s.assets()->find_path(path) : nullptr;
    return r != nullptr ? r->id.str() : std::string();
}

std::string name_arg(Session& s, const CommandArgs& a, UiFileKind kind, const std::string& folder) {
    return a.get("name") != nullptr ? text_arg(a, "name", "") : free_ui_name(s, kind, folder);
}

scene::LocalId entity_arg(Session& s, const CommandArgs& a) {
    const std::string v = a.str("entity");
    return v.empty() || v == "primary" ? s.primary() : scene::LocalId::parse(v);
}

CommandResult ui_new(Session& s, const CommandArgs& a) {
    if (s.playing()) return CommandResult::fail("ui.new writes files and edits the scene: stop play first");
    OpenDocument* d = s.active();
    if (d == nullptr) return CommandResult::fail("no active scene");
    const std::string folder = folder_arg(a), name = name_arg(s, a, UiFileKind::Document, folder);
    scene::LocalId target;
    if (a.get("entity") != nullptr) {
        target = entity_arg(s, a);
        const scene::Entity* e = d->doc->find(target);
        if (e == nullptr) return CommandResult::fail("no entity " + a.str("entity"));
        if (e->components.contains("UiDocument")) return CommandResult::fail(e->name + " has a UiDocument already");
    }
    ui::link_ui_components();
    const schema::Type* type = schema::find_type("UiDocument");
    if (type == nullptr) return CommandResult::fail("UiDocument is not registered");
    auto effect = std::make_shared<UiFilesEffect>();
    effect->session = &s;
    std::string error;
    if (!write_ui_new_files(s, folder, name, effect->paths, effect->tx, error)) return CommandResult::fail(error);
    if (!UiFilesEffect::taken_in(s, effect->paths, error)) {
        if (effect->tx != nullptr) (void)effect->tx->undo();
        std::string again;
        (void)UiFilesEffect::taken_in(s, effect->paths, again);
        return CommandResult::fail(error);
    }
    const std::string markup = id_of_path(s, effect->paths[0]), sheet = id_of_path(s, effect->paths[1]);
    if (markup.empty() || sheet.empty()) {
        if (effect->tx != nullptr) (void)effect->tx->undo();
        (void)UiFilesEffect::taken_in(s, effect->paths, error);
        return CommandResult::fail("the asset database did not list " + effect->paths[markup.empty() ? 0 : 1]);
    }
    ui::UiDocument c;
    c.markup.id = assets::AssetId::parse(markup).value;
    c.stylesheet.id = assets::AssetId::parse(sheet).value;
    Value value = schema::to_json(*type, &c, scene::scene_ref_codec());
    std::vector<scene::Command> batch;
    const bool made = !target.valid();
    if (made) {
        target = a.str("id").empty() ? d->doc->next_id() : scene::LocalId::parse(a.str("id"));
        scene::Command create = scene::cmd_create(name, scene::LocalId{}, 0xFFFFFFFFu, target);
        const std::string stable = a.str("stable");
        create.stable = stable.empty() ? 0 : std::strtoull(stable.c_str(), nullptr, 16);
        batch.push_back(std::move(create));
    }
    batch.push_back(scene::cmd_set_component(target, "UiDocument", std::move(value)));
    const scene::Result r = s.apply(scene::cmd_batch(std::move(batch)), false, effect);
    if (!r.ok) {
        if (effect->tx != nullptr) (void)effect->tx->undo();
        (void)UiFilesEffect::taken_in(s, effect->paths, error);
        return CommandResult::fail(r.reason);
    }
    const scene::LocalId at = s.select_created(target);
    s.window_request = "show:game";
    s.touch("window");
    Object o;
    o.emplace_back("entity", Value(at.str()));
    o.emplace_back("name", Value(name));
    o.emplace_back("markup", Value(effect->paths[0]));
    o.emplace_back("stylesheet", Value(effect->paths[1]));
    o.emplace_back("markup_id", Value(markup));
    o.emplace_back("stylesheet_id", Value(sheet));
    CommandResult res = CommandResult::success(Value(std::move(o)));
    Object resolved = a.params.type() == core::json::Type::Object ? a.params.as_object() : Object{};
    std::erase_if(resolved, [](const auto& kv) { return kv.first == "name" || kv.first == "id" || kv.first == "stable"; });
    resolved.emplace_back("name", Value(name));
    if (made) {
        resolved.emplace_back("id", Value(target.str()));
        if (const scene::Entity* e = d->doc->find(target)) { char buf[17]; std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(e->stable)); resolved.emplace_back("stable", Value(std::string(buf))); }
    }
    res.resolved = Value(std::move(resolved));
    return res;
}

CommandResult new_file(Session& s, const CommandArgs& a, UiFileKind kind) {
    const std::string folder = folder_arg(a), name = name_arg(s, a, kind, folder);
    std::string error;
    if (std::string why = ui_create_error(s, kind, folder, name); !why.empty()) return CommandResult::fail(why);
    const std::vector<std::string> paths = ui_file_paths(kind, folder, name);
    EditStep step(s, kind == UiFileKind::Stylesheet ? "New Style Sheet " + name : "New Panel Settings " + name);
    if (!step.ready(error)) return CommandResult::fail(error);
    for (const std::string& path : paths) {
        std::string full;
        if (!asset_full(s, path, full, error) || !step.write_new("assets/" + path, ui_starter(kind, path, name), error)) return CommandResult::fail(error);
    }
    if (!step.flush_files(error)) return CommandResult::fail(error);
    const bool scanned = UiFilesEffect::taken_in(s, paths, error);
    const std::string id = scanned ? id_of_path(s, paths[0]) : std::string();
    if (id.empty()) {
        std::string again;
        (void)UiFilesEffect::taken_in(s, paths, again);
        return CommandResult::fail(scanned ? "the asset database did not list assets/" + paths[0] : error);
    }
    if (!step.done(error)) return CommandResult::fail(error);
    Object o;
    o.emplace_back("name", Value(name));
    o.emplace_back("path", Value(paths[0]));
    o.emplace_back("id", Value(id));
    CommandResult res = CommandResult::success(Value(std::move(o)));
    Object resolved = a.params.type() == core::json::Type::Object ? a.params.as_object() : Object{};
    std::erase_if(resolved, [](const auto& kv) { return kv.first == "name"; });
    resolved.emplace_back("name", Value(name));
    res.resolved = Value(std::move(resolved));
    return res;
}
CommandResult ui_stylesheet_new(Session& s, const CommandArgs& a) { return new_file(s, a, UiFileKind::Stylesheet); }
CommandResult ui_panel_new(Session& s, const CommandArgs& a) { return new_file(s, a, UiFileKind::Panel); }

CommandResult ui_open(Session& s, const CommandArgs& a) {
    OpenDocument* d = s.active();
    if (d == nullptr) return CommandResult::fail("no active scene");
    const scene::LocalId id = entity_arg(s, a);
    const scene::Entity* e = d->doc->find(id);
    if (e == nullptr) return CommandResult::fail("no entity " + a.str("entity", "primary"));
    const auto c = e->components.find("UiDocument");
    if (c == e->components.end()) return CommandResult::fail(e->name + " has no UiDocument");
    const std::string which = lower(a.str("which", "markup"));
    const std::string field = which == "style" || which == "stylesheet" ? "stylesheet" : which == "panel" || which == "panel_settings" ? "panel_settings" : which == "markup" ? "markup" : std::string();
    if (field.empty()) return CommandResult::fail("which: markup, stylesheet or panel_settings, not '" + a.str("which") + "'");
    const Value* ref = c->second.find(field);
    const std::string text = ref != nullptr && ref->type() == core::json::Type::String ? ref->as_string() : std::string();
    const assets::AssetId asset = assets::AssetId::parse(text);
    if (!asset.valid()) return CommandResult::fail(e->name + "'s " + field + " is not set");
    assets::Database* db = s.assets();
    const auto record = db != nullptr ? db->find(asset) : nullptr;
    if (record == nullptr) return CommandResult::fail(e->name + "'s " + field + " " + text + " is no asset of the project");
    std::string full, error;
    if (!db->file(record->path, full, error)) return CommandResult::fail(error);
    Object params{{"file", Value(full)}, {"line", Value(static_cast<std::int64_t>(std::max(1.0, a.num("line", 1))))}};
    if (a.flag("dry_run")) params.emplace_back("dry_run", Value(true));
    CommandResult opened = s.run("script.open", Value(std::move(params)));
    if (!opened.ok) return opened;
    Object o = opened.value.type() == core::json::Type::Object ? opened.value.as_object() : Object{};
    o.emplace_back("which", Value(field));
    o.emplace_back("path", Value(record->path));
    o.emplace_back("file", Value(full));
    return CommandResult::success(Value(std::move(o)));
}

// The world the live documents belong to, and the scene entity a world entity shows.
struct Live { ecs::World* world = nullptr; bool playing = false; };
Live live_world(Session& s) {
    if (s.playing()) return Live{s.world(), true};
    std::string error;
    EditMirror& m = edit_mirror(s);
    (void)m.sync(error);
    return Live{m.world(), false};
}
scene::LocalId owner_in(Session& s, const Live& l, std::uint64_t world_entity) {
    if (!l.playing) return edit_mirror(s).owner_of(world_entity);
    const scene::Document* play = s.play_document();
    if (play == nullptr) return {};
    for (const scene::LocalId id : play->all()) if (s.play_entity(id).id() == world_entity) return id;
    return {};
}

// Edit Mode documents are current once the Game View presented the mirror's state: without a host, hidden or stale it draws one frame.
void bring_up(Session& s, std::string& note) {
    if (s.playing()) return;
    GameView& v = game_view(s);
    if (v.host() != nullptr && v.visible() && !v.stale()) return;
    std::string error;
    if (!v.render_now(error)) note = "no live documents: " + error;
}

CommandResult ui_show(Session& s, const CommandArgs& a) {
    std::string path = a.str("path"), why, note;
    if (path.starts_with("assets/")) path.erase(0, 7);
    bool unsure = false;
    scene::LocalId id = ui_document_using(s, path, why, unsure);
    if (!id.valid() && unsure) {
        bring_up(s, note);
        id = ui_document_using(s, path, why, unsure);
        if (!id.valid() && unsure && !note.empty()) why += " (" + note + ")";
    }
    if (!id.valid()) return CommandResult::fail(why);
    if (s.primary() != id || s.selection().size() != 1) s.select_undoable({id}, id);
    s.window_request = "show:game";
    s.touch("window");
    return CommandResult::success(Value(Object{{"entity", Value(id.str())}, {"name", Value(s.active()->doc->find(id)->name)}, {"path", Value(path)}}));
}

Value document_json(Session& s, const Live& l, const scripting::bindings::UiDocumentInfo& info) {
    Object o;
    const scene::LocalId owner = owner_in(s, l, info.entity);
    o.emplace_back("entity", Value(owner.valid() ? owner.str() : std::string()));
    o.emplace_back("world_entity", Value(static_cast<std::int64_t>(info.entity)));
    o.emplace_back("document", Value(static_cast<std::int64_t>(info.document)));
    o.emplace_back("markup", Value(info.markup));
    Array sheets;
    {
        const auto hold = scripting::bindings::lock_services();
        if (const ui::Document* d = scripting::bindings::ui_document(info.document)) for (const ui::Stylesheet& sh : d->stylesheets()) sheets.emplace_back(Value(std::string(sh.name())));
    }
    o.emplace_back("stylesheets", Value(std::move(sheets)));
    o.emplace_back("sort_order", Value(static_cast<std::int64_t>(info.sort_order)));
    o.emplace_back("scale", Value(static_cast<double>(info.scale)));
    o.emplace_back("width", Value(static_cast<double>(info.width)));
    o.emplace_back("height", Value(static_cast<double>(info.height)));
    o.emplace_back("visible", Value(info.visible));
    o.emplace_back("reloads", Value(static_cast<std::int64_t>(info.reloads)));
    Array issues;
    for (const std::string& i : ui_document_issues(info.document)) issues.emplace_back(Value(i));
    o.emplace_back("issues", Value(std::move(issues)));
    return Value(std::move(o));
}

CommandResult ui_documents(Session& s, const CommandArgs&) {
    std::string note;
    bring_up(s, note);
    const Live l = live_world(s);
    Array list;
    if (l.world != nullptr)
        for (const scripting::bindings::UiDocumentInfo& info : scripting::bindings::ui_documents())
            if (info.world == l.world->id()) list.emplace_back(document_json(s, l, info));
    Object o;
    o.emplace_back("mode", Value(l.playing ? "play" : "edit"));
    o.emplace_back("documents", Value(std::move(list)));
    if (!note.empty()) o.emplace_back("note", Value(note));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult ui_dump(Session& s, const CommandArgs& a) {
    std::string note;
    bring_up(s, note);
    const scene::LocalId id = entity_arg(s, a);
    const std::uint64_t doc = ui_document_of(s, id);
    if (doc == 0) return CommandResult::fail("no live UI document for entity " + a.str("entity", "primary") + (note.empty() ? std::string() : " (" + note + ")"));
    std::string dump;
    {
        const auto hold = scripting::bindings::lock_services();
        if (const ui::Document* d = scripting::bindings::ui_document(doc)) dump = d->dump();
    }
    Object o;
    o.emplace_back("entity", Value(id.str()));
    o.emplace_back("document", Value(static_cast<std::int64_t>(doc)));
    o.emplace_back("layout", Value(dump));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult ui_reload(Session& s, const CommandArgs& a) {
    std::string note;
    bring_up(s, note);
    std::uint64_t doc = 0;
    if (a.get("entity") != nullptr) {
        doc = ui_document_of(s, entity_arg(s, a));
        if (doc == 0) return CommandResult::fail("no live UI document for entity " + a.str("entity"));
    }
    const std::uint32_t changed = scripting::bindings::ui_reload(doc);
    game_view(s).redraw();
    Object o;
    o.emplace_back("reloaded", Value(static_cast<std::int64_t>(changed)));
    if (!note.empty()) o.emplace_back("note", Value(note));
    return CommandResult::success(Value(std::move(o)));
}

constexpr CommandParam kUiNew[] = {{"name", "string", "the files' and the entity's name; the first free of Hud, Hud2 ... by default", false},
    {"folder", "string", "the folder below assets the files go to (ui by default)", false},
    {"entity", "string", "an entity that takes the UiDocument instead of a new one ('primary' for the selection's primary)", false},
                                    {"id", "string", "the local id to use (a replay passes the logged one)", false}, {"stable", "string", "the stable id to use, 16 hex digits (a replay passes the logged one)", false}};
constexpr CommandParam kUiFile[] = {{"name", "string", "the file's name; the first free of the kind's default by default", false}, {"folder", "string", "the folder below assets (ui by default)", false}};
constexpr CommandParam kUiOpen[] = {{"entity", "string", "the entity with the UiDocument ('primary' by default)", false}, {"which", "string", "markup (default), stylesheet or panel_settings", false},
    {"line", "number", "line", false}, {"dry_run", "bool", "answers the program and arguments without starting them", false}};
constexpr CommandParam kUiShow[] = {{"path", "string", "the markup or the stylesheet below assets, such as ui/hud.xml", true}};
constexpr CommandParam kUiEntity[] = {{"entity", "string", "the entity with the UiDocument ('primary' by default)", false}};
constexpr CommandParam kUiReload[] = {{"entity", "string", "the entity whose document reads its files again; every scene document without it", false}};
constexpr CommandParam kUiNone[] = {{"", "", "", false}};
}  // namespace

std::string_view ui_default_name(UiFileKind kind) noexcept { return kind == UiFileKind::Document ? "Hud" : kind == UiFileKind::Stylesheet ? "Styles" : "Panel"; }

std::string ui_name_error(std::string_view name) {
    if (name.empty()) return "a name is needed";
    if (name.size() > 64) return "the name is longer than 64 characters";
    for (std::size_t at = 0, n = 1; at < name.size(); at += n) {
        const char c = name[at];
        n = 1;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return "the name holds '" + char_at(name, at, n) + "': ASCII letters, digits, '_' and '-' only, as it names the entity and the files";
    }
    return {};
}

std::string ui_folder_error(std::string_view folder) {
    if (folder.empty()) return {};
    if (platform::is_absolute(folder, platform::PathForm::Windows) || platform::is_absolute(folder, platform::PathForm::Posix)) return "the folder " + std::string(folder) + " is absolute: name a folder below assets";
    for (std::size_t start = 0; start <= folder.size();) {
        std::size_t slash = folder.find('/', start);
        if (slash == std::string_view::npos) slash = folder.size();
        const std::string_view part = folder.substr(start, slash - start);
        if (part.empty() || part == "." || part == "..") return "the folder " + std::string(folder) + " is no folder below assets";
        for (std::size_t at = 0, n = 1; at < part.size(); at += n) {
            n = 1;
            const auto c = static_cast<unsigned char>(part[at]);
            const std::string ch = char_at(part, at, n);
            if (c < 0x20 || c == 0x7F || std::string_view("<>:\"|?*").find(static_cast<char>(c)) != std::string_view::npos || ch.starts_with("\\x"))
                return "the folder " + std::string(folder) + " holds '" + ch + "', which a folder name on Windows cannot hold";
        }
        if (part.back() == '.' || part.back() == ' ') return "the folder part '" + std::string(part) + "' ends with a dot or a space, which Windows drops";
        start = slash + 1;
    }
    return {};
}

std::string ui_create_error(Session& s, UiFileKind kind, std::string_view folder, std::string_view name) {
    if (std::string why = ui_name_error(name); !why.empty()) return why;
    if (std::string why = ui_folder_error(folder); !why.empty()) return why;
    if (kind == UiFileKind::Document && s.playing()) return "stop play first: a new UI document writes files and edits the scene";
    if (kind == UiFileKind::Document && s.active() == nullptr) return "open a scene first: the document is an entity of it";
    for (const std::string& path : ui_file_paths(kind, folder, name)) {
        std::string full, error;
        if (!asset_full(s, path, full, error)) return error;
        if (platform::exists(full)) return "assets/" + path + " exists: pick another name";
    }
    return {};
}

std::vector<std::string> ui_file_paths(UiFileKind kind, std::string_view folder, std::string_view name) {
    const std::string base = folder.empty() ? std::string(name) : std::string(folder) + "/" + std::string(name);
    if (kind == UiFileKind::Document) return {base + ".xml", base + ".uss"};
    if (kind == UiFileKind::Stylesheet) return {base + ".uss"};
    return {base + ".panel.json"};
}

std::string free_ui_name(Session& s, UiFileKind kind, std::string_view folder) {
    const std::string base(ui_default_name(kind));
    for (int n = 1;; ++n) {
        const std::string name = n == 1 ? base : base + std::to_string(n);
        bool taken = false;
        for (const std::string& p : ui_file_paths(kind, folder, name)) {
            std::string full, error;
            if (!asset_full(s, p, full, error)) return base;  // the create names the refusal
            taken = taken || platform::exists(full);
        }
        if (!taken) return name;
    }
}

std::string ui_starter(UiFileKind kind, std::string_view path, std::string_view name) {
    if (path.ends_with(".xml")) return fill(kMarkup, name);
    if (path.ends_with(".panel.json")) return fill(kPanel, name);
    return fill(kind == UiFileKind::Document ? kStyle : kSheet, name);
}

scene::LocalId ui_document_using(Session& s, std::string_view path, std::string& why, bool& unsure) {
    unsure = false;
    const auto none = [&](std::string text) { why = std::move(text); return scene::LocalId{}; };
    if (!path.ends_with(".xml") && !path.ends_with(".uxml") && !path.ends_with(".uss")) return none("only markup and stylesheets show in the Game view");
    if (s.active() == nullptr) return none("no scene is open");
    const assets::AssetId wanted = assets::AssetId::parse(id_of_path(s, std::string(path)));
    if (!wanted.valid()) return none("assets/" + std::string(path) + " is no asset of the project");
    const auto uses = [&](const scene::Entity& e) {
        const auto c = e.components.find("UiDocument");
        if (c == e.components.end()) return false;
        const auto names = [&](std::string_view field) { const Value* v = c->second.find(field); return v != nullptr && v->type() == core::json::Type::String && assets::AssetId::parse(v->as_string()) == wanted; };
        if (names("markup") || names("stylesheet")) return true;
        if (!path.ends_with(".uss")) return false;
        const std::uint64_t document = ui_document_of(s, e.id);
        std::vector<std::string> sheets;
        {
            const auto hold = scripting::bindings::lock_services();
            const ui::Document* d = document != 0 ? scripting::bindings::ui_document(document) : nullptr;
            unsure = unsure || d == nullptr;
            if (d != nullptr) for (const ui::Stylesheet& sheet : d->stylesheets()) sheets.emplace_back(sheet.name());
        }
        return std::ranges::any_of(sheets, [&](const std::string& sheet) { return scripting::bindings::ui_document_file(document, sheet) == path; });
    };
    const scene::Document& d = *s.active()->doc;
    if (const scene::Entity* e = d.find(s.primary()); e != nullptr && uses(*e)) return e->id;
    for (const scene::LocalId at : d.all()) if (const scene::Entity* e = d.find(at); e != nullptr && uses(*e)) return at;
    return none("no UiDocument in this scene uses assets/" + std::string(path));
}

std::uint64_t ui_document_of(Session& s, scene::LocalId id) {
    if (!id.valid() || s.active() == nullptr) return 0;
    const scene::Entity* e = s.inspected_document()->find(id);
    if (e == nullptr || !e->components.contains("UiDocument")) return 0;
    ecs::World* world = s.playing() ? s.world() : edit_mirror(s).world();  // the mirror as the Game view last synced it
    if (world == nullptr) return 0;
    const ecs::Entity we = s.playing() ? s.play_entity(id) : edit_mirror(s).entity(id);
    if (!we.valid()) return 0;
    // the documents the services made; a lookup never makes one outside their frame
    for (const scripting::bindings::UiDocumentInfo& d : scripting::bindings::ui_documents())
        if (d.world == world->id() && d.entity == we.id()) return d.document;
    return 0;
}

std::vector<std::string> ui_document_issues(std::uint64_t document) {
    std::vector<ui::DocumentIssue> issues;
    {
        const auto hold = scripting::bindings::lock_services();
        if (const ui::Document* d = document != 0 ? scripting::bindings::ui_document(document) : nullptr) issues = d->issues();
    }
    std::vector<std::string> out;
    for (const ui::DocumentIssue& i : issues) out.push_back(scripting::bindings::ui_document_file(document, i.source) + ":" + std::to_string(i.line) + ": " + i.message);
    return out;
}

void NewUiPrompt::open(Session& s, UiFileKind kind, std::string_view folder) {
    kind_ = kind;
    folder_ = std::string(folder);
    name_ = free_ui_name(s, kind, folder_);
    refused_.clear();
    open_ = true;
}

bool NewUiPrompt::create(Session& s, const std::function<void(const std::string&)>& created) {
    const char* command = kind_ == UiFileKind::Document ? "ui.new" : kind_ == UiFileKind::Stylesheet ? "ui.stylesheet.new" : "ui.panel.new";
    const CommandResult r = s.run(command, Value(Object{{"name", Value(name_)}, {"folder", Value(folder_)}}));
    if (!r.ok) {
        refused_ = r.error;
        s.log(core::Severity::Warning, "ui", std::string(command) + " refused: " + r.error);
        return false;
    }
    open_ = false;
    const Value* path = r.value.find(kind_ == UiFileKind::Document ? "markup" : "path");
    if (created) created(path != nullptr ? path->as_string() : std::string());
    return true;
}

void NewUiPrompt::build(Session& s, ui::Element& parent, const std::function<void()>& changed, const std::function<void(const std::string&)>& created) {
    if (!open_) return;
    const std::string check = ui_create_error(s, kind_, folder_, name_);
    const std::string problem = !refused_.empty() ? refused_ : check;
    std::string files;
    for (const std::string& p : ui_file_paths(kind_, folder_, name_)) files += (files.empty() ? "assets/" : ", assets/") + p;
    ui::Element& box = add_child(parent, "VisualElement", "ui-prompt", "jage-component");
    add_child(box, "Label", "", "jage-title", kind_ == UiFileKind::Document ? "New UI Document" : kind_ == UiFileKind::Stylesheet ? "New Style Sheet" : "New Panel Settings");
    ui::Element& row = add_child(box, "VisualElement", "", "jage-row");
    add_child(row, "Label", "", "", "Name");
    ui::Element& field = add_child(row, "TextField", "ui-name", "jage-grow", name_);
    field.set_attribute("tooltip", "ASCII letters, digits, '_' and '-': the name names the entity and the files");
    field.on_text_changed = [this, changed](ui::Element& e) { name_ = e.text(); refused_.clear(); changed(); };
    field.on_confirm = [this, &s, changed, created](ui::Element&) { if (create(s, created)) changed(); };
    field.on_navigation = [this, changed](ui::Element&, ui::NavigationEvent& n) { if (n.kind == ui::NavigationEvent::Kind::Cancel) { n.prevented = true; close(); changed(); } };
    add_child(box, "Label", "ui-name-problem", problem.empty() ? "jage-dim" : "jage-console--error", problem.empty() ? files : problem);
    ui::Element& actions = add_child(box, "VisualElement", "", "jage-toolbar");
    ui::Element& ok = add_child(actions, "Button", "ui-create", "", "Create");
    ok.set_enabled(check.empty());
    ok.on_click = [this, &s, changed, created](ui::Element&) { if (create(s, created)) changed(); };
    ui::Element& cancel = add_child(actions, "Button", "ui-cancel", "", "Cancel");
    cancel.on_click = [this, changed](ui::Element&) { close(); changed(); };
}

JAGE_EDITOR_COMMAND("ui.new", "New UI Document", "UI", "", "writes <folder>/<name>.xml and .uss from a starter below assets, makes the entity <name> with a UiDocument naming them (or gives it to `entity`), selects it and shows the Game tab; one undo step, which removes a file only while it holds the bytes written",
                    kUiNew, &ui_new, true, true, true, None);
JAGE_EDITOR_COMMAND("ui.stylesheet.new", "New Style Sheet", "UI", "", "writes <folder>/<name>.uss from a starter below assets", kUiFile, &ui_stylesheet_new, true, false, true, None);
JAGE_EDITOR_COMMAND("ui.panel.new", "New Panel Settings", "UI", "", "writes <folder>/<name>.panel.json, a jage-panel-settings file scaling with the screen at 1280 x 720, below assets", kUiFile, &ui_panel_new, true, false, true, None);
JAGE_EDITOR_COMMAND("ui.open", "Open UI File", "UI", "", "opens an entity's UiDocument markup, stylesheet or panel settings in the user's code editor, as script.open does", kUiOpen, &ui_open, true, true, false, None);
JAGE_EDITOR_COMMAND("ui.show", "Show in Game View", "UI", "", "selects the open scene's object whose UiDocument uses a markup or a stylesheet and shows the Game tab; refused with the reason when none does", kUiShow, &ui_show, true, true, true, None);
JAGE_EDITOR_COMMAND("ui.documents", "UI Documents", "UI", "", "the live scene UI documents of the shown world (the edit mirror, or the play world): entity, markup, stylesheets, sort order, scale, layout size, visibility, reloads and issues", kUiNone, &ui_documents, true, true, false, None);
JAGE_EDITOR_COMMAND("ui.dump", "UI Layout", "UI", "", "an entity's live UI document laid out, as `jage ui layout` prints it", kUiEntity, &ui_dump, true, true, false, None);
JAGE_EDITOR_COMMAND("ui.reload", "Reload UI", "UI", "", "reads a scene UI document's files again now (every document without `entity`) and redraws the Game tab; a file saved in the last 50 ms may still be written and waits for the next look", kUiReload, &ui_reload, true, true, false, None);

}  // namespace jage::editor
