// The scene's UI documents (manual 13, "UI documents in a scene"), made and kept through the ABI's document rows.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "internal.hpp"
#include "jage/core/content_hash.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/schema/types.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/scripting/text_output.hpp"
#include "jage/ui/components.hpp"
#include "jage/ui/world_panels.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/panel_settings.hpp"

namespace jage::scripting::bindings::detail {
namespace {

using ui::UiDocument;

using Key = std::pair<std::uint64_t, std::uint64_t>;  // world id, entity id

constexpr core::Nanoseconds kLookEvery = 250'000'000;    // hot reload: how often the files are looked at
constexpr core::Nanoseconds kMissingWarn = 2'000'000'000;  // a file absent this long is reported once
constexpr std::int64_t kRecent = 2'000'000'000;            // content taken this soon after the file's time may miss a save of the same time
constexpr std::int64_t kSettle = 50'000'000;               // a file modified this recently may still be written: asked again soon

enum class Feeds : std::uint8_t { Markup, Sheet, Panel, Theme, Terms };

// A file a scene document was built from, as the last look saw it
struct Watch {
    Feeds feeds = Feeds::Markup;
    std::string name;  // a sheet's name in the document
    std::string file;  // where it is read
    std::string path;  // a sheet's asset path, its urls resolve against it
    core::ContentHash built{};  // the text the document was built from, a sheet's with its urls resolved
    std::uint64_t size = 0;
    std::int64_t modified_ns = 0;
    std::int64_t looked = 0;  // wall time of the look that took this content
    core::ContentHash hash{};
    core::Nanoseconds missing_since = 0;
    bool warned = false;
    bool fresh = false;  // no look asked for its size and time yet
    bool hashed = false;  // `hash` holds the content; a watch starts from size and time alone
};

struct Entry {
    ecs::Entity entity;
    std::uint64_t doc = 0;  // 0 while its markup does not resolve
    UiDocument applied{};
    bool surface = false, missing = false, invalid_size = false;
    std::string markup;  // the markup's path below assets
    std::uint32_t issues = 0;
    std::uint64_t seen = 0;
    std::uint64_t load = 0;     // the registry's serial at the last load of its markup
    bool shown = true;          // its world is the presented one, or none is presented
    bool panel_file = false;    // its panel came from the panel settings file
    AssetStamp stamp{};         // the asset service when its markup last failed to resolve
    std::string sheet;               // the component's stylesheet's name in the document: its path, also while it does not read
    std::vector<std::string> theme;  // the panel settings' theme sheets' names, in their order
    std::string theme_sounds;        // synthetic stylesheet name for jage-ui-theme sounds, empty when none
    std::uint64_t theme_id = 0;      // the panel settings' jage-ui-theme asset
    std::vector<std::pair<std::string, std::uint64_t>> fonts;  // the panel settings' fonts it uses, as the registry keys them
    std::vector<std::string> styles; // the <Style src> list of the markup load in use
    std::string good;                // the markup text of the last load that parsed
    std::vector<Watch> watches;      // hot reload: the files it was built from
    bool watched = false;            // the watches name the document's files as they are now
    std::uint64_t watch_set = 0;     // moves when the watches are made again: a look's answer about earlier ones is left
    std::uint32_t reloads = 0;
};

struct WorldQuery {
    const ecs::World* world = nullptr;
    std::unique_ptr<ecs::Query> query, surfaces;
};

struct LookJob;

struct Registry {
    std::map<Key, Entry> entries;
    std::map<Key, std::uint64_t> refused;  // the markup id whose refusal was reported for an entity
    std::unordered_map<std::uint64_t, WorldQuery> queries;
    std::unordered_set<std::uint64_t> panel_errors;
    struct Font { std::uint32_t face = 0, users = 0; };
    std::map<std::pair<std::string, std::uint64_t>, Font> fonts;  // by family and font asset: the face and the documents that use it
    std::uint64_t sync = 0;
    std::uint64_t serial = 0;          // moves when a scene document is made, loads its markup or ends
    std::uint64_t presented = 0;       // the world id the last sync presented
    std::vector<std::pair<std::uint64_t, std::uint64_t>> sequences;
    std::vector<std::pair<ecs::Entity, UiDocument>> wanted;  // the sync's scratch
    core::Nanoseconds next_look = 0;
    std::uint64_t reloads = 0;  // hot reloads that changed a document or the project's terms
    bool fresh = false;         // a watch waits for its first look
    std::shared_ptr<LookJob> look;  // the look a job is at, or its answer no frame took yet
    UiLookStats stats;
    std::unordered_map<std::uint64_t, core::ContentHash> texts;  // by asset: its text as asset_text last read it
    std::vector<Watch> terms;          // the project's localisation files
    bool terms_watched = false;
};

Registry& registry() {
    static auto* r = new Registry();
    return *r;
}

std::string hex(std::uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return b;
}

std::string entity_label(const ecs::World& w, ecs::Entity e) {
    const std::string name = entity_name_of(w, e);
    return name.empty() ? "entity " + hex(e.id()) : "entity '" + name + "'";
}

std::string asset_path(std::uint64_t id) {
    char* text = nullptr;
    const std::uint32_t n = api().asset_path_snapshot(id, &text);
    std::string out = text != nullptr && n != 0xFFFFFFFFu ? std::string(text, n) : std::string();
    api().memory_free(text);
    return out;
}

// an asset's text through the asset service, a byte order mark left out; false when it does not read
bool asset_text(std::uint64_t id, std::string& out) {
    if (id == 0) return false;
    void* data = nullptr;
    const std::uint64_t n = api().asset_read_snapshot(id, &data);
    if (data == nullptr || n == 0) { api().memory_free(data); return false; }
    const auto* bytes = static_cast<const char*>(data);
    const std::size_t skip = n >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF && static_cast<unsigned char>(bytes[1]) == 0xBB && static_cast<unsigned char>(bytes[2]) == 0xBF ? 3 : 0;
    out.assign(bytes + skip, static_cast<std::size_t>(n) - skip);
    api().memory_free(data);
    registry().texts[id] = core::content_hash(out);
    return true;
}

std::uint64_t find_asset(std::string_view key, std::uint32_t by) {
    return key.empty() ? 0 : asset_find_quiet(key, by);
}

std::string_view folder_of(std::string_view path) {
    const std::size_t slash = path.find_last_of("/\\");
    return slash == std::string_view::npos ? std::string_view() : path.substr(0, slash);
}

std::string stem_of(std::string_view path) {
    std::string_view name = path.substr(path.find_last_of("/\\") == std::string_view::npos ? 0 : path.find_last_of("/\\") + 1);
    const std::size_t dot = name.find('.');
    return std::string(dot == std::string_view::npos ? name : name.substr(0, dot));
}

std::uint32_t scale_code(ui::PanelScaleMode mode, ui::PanelScreenMatchMode match) {
    switch (mode) {
        case ui::PanelScaleMode::ScaleWithScreenSize:
            return match == ui::PanelScreenMatchMode::Shrink ? JAGE_UI_SCALE_WITH_SCREEN_SHRINK : match == ui::PanelScreenMatchMode::Expand ? JAGE_UI_SCALE_WITH_SCREEN_EXPAND : JAGE_UI_SCALE_WITH_SCREEN_SIZE;
        case ui::PanelScaleMode::ConstantPhysicalSize: return JAGE_UI_SCALE_CONSTANT_PHYSICAL_SIZE;
        case ui::PanelScaleMode::ConstantPixelSize: break;
    }
    return JAGE_UI_SCALE_CONSTANT_PIXEL_SIZE;
}

static_assert(static_cast<int>(ui::UiScaleMode::ScaleWithScreenSize) == static_cast<int>(ui::PanelScaleMode::ScaleWithScreenSize) &&
              static_cast<int>(ui::UiScaleMode::ConstantPhysicalSize) == static_cast<int>(ui::PanelScaleMode::ConstantPhysicalSize));
static_assert(static_cast<int>(ui::UiScreenMatchMode::Shrink) == static_cast<int>(ui::PanelScreenMatchMode::Shrink) &&
              static_cast<int>(ui::UiScreenMatchMode::Expand) == static_cast<int>(ui::PanelScreenMatchMode::Expand));

JageUiPanel component_panel(const UiDocument& c) {
    JageUiPanel p{};
    p.scale_with_screen = scale_code(static_cast<ui::PanelScaleMode>(c.scale_mode), static_cast<ui::PanelScreenMatchMode>(c.screen_match_mode));
    p.reference_width = c.reference_width;
    p.reference_height = c.reference_height;
    p.match = c.match;
    p.scale = c.scale;
    return p;
}

JageUiPanel file_panel(const ui::PanelSettingsFile& f) {
    JageUiPanel p{};
    p.target_texture = f.target_texture != 0 && is_render_texture(f.target_texture) ? f.target_texture : 0;
    p.clear = f.clear ? 1u : 0u;
    p.scale_with_screen = scale_code(f.scaling.mode, f.scaling.match_mode);
    p.clear_r = f.clear_color.r;
    p.clear_g = f.clear_color.g;
    p.clear_b = f.clear_color.b;
    p.clear_a = f.clear_color.a;
    p.reference_width = f.scaling.reference_width;
    p.reference_height = f.scaling.reference_height;
    p.match = f.scaling.match;
    p.scale = f.scaling.scale;
    return p;
}

// a sheet's text with its urls resolved against the folder of its path
std::string sheet_text(std::string_view text, std::string_view path) { return ui::resolve_stylesheet_urls(text, folder_of(path)); }

// the sheet under its path; `name` takes the path
bool add_sheet(std::uint64_t doc, std::uint64_t id, std::string* name = nullptr) {
    std::string text;
    if (!asset_text(id, text)) return false;
    const std::string path = asset_path(id);
    const std::string resolved = sheet_text(text, path);
    (void)api().ui_document_add_style(doc, resolved.data(), static_cast<std::uint32_t>(resolved.size()), path.data(), static_cast<std::uint32_t>(path.size()));
    if (name != nullptr) *name = path;
    return true;
}

struct ResolvedTheme {
    std::vector<std::uint64_t> sheets;
    std::string sounds_name;
    std::string sounds_uss;
};

// a jage-ui-theme asset's sounds and stylesheets by path, in order
ResolvedTheme resolve_theme(std::uint64_t theme) {
    ResolvedTheme out;
    std::string text, error;
    ui::UiThemeFile parsed;
    if (!asset_text(theme, text)) return out;
    if (!ui::read_ui_theme(text, parsed, error)) {
        if (!error.empty()) core::emit(core::Severity::Warning, "ui", "ui theme " + asset_path(theme) + ": " + error);
    } else {
        out.sounds_uss = ui::theme_sounds_stylesheet(parsed.sounds);
        if (!out.sounds_uss.empty()) {
            const std::string path = asset_path(theme);
            out.sounds_name = (path.empty() ? hex(theme) : path) + "#sounds";
        }
    }
    for (const std::string& s : parsed.stylesheets)
        if (const std::uint64_t id = find_asset(s, JAGE_ASSET_BY_PATH); id != 0) out.sheets.push_back(id);
    return out;
}

void add_theme(std::uint64_t doc, std::uint64_t theme, std::vector<std::string>& names, std::string& sounds_name) {
    names.clear();
    sounds_name.clear();
    const ResolvedTheme resolved = resolve_theme(theme);
    if (!resolved.sounds_uss.empty()) {
        (void)api().ui_document_add_style(doc, resolved.sounds_uss.data(), static_cast<std::uint32_t>(resolved.sounds_uss.size()),
                                          resolved.sounds_name.data(), static_cast<std::uint32_t>(resolved.sounds_name.size()));
        sounds_name = resolved.sounds_name;
    }
    for (const std::uint64_t id : resolved.sheets)
        if (std::string name; add_sheet(doc, id, &name)) names.push_back(std::move(name));
}

void leave_fonts(const std::vector<std::pair<std::string, std::uint64_t>>& used) {
    for (const auto& key : used)
        if (const auto it = registry().fonts.find(key); it != registry().fonts.end() && --it->second.users == 0) {
            (void)api().ui_font_release(it->second.face);
            registry().fonts.erase(it);
        }
}

// a panel settings font table: each entry's bytes under its family, read once while a document uses it; `used` are the fonts from now on
void take_fonts(const ui::PanelSettingsFile& f, std::string_view source, std::vector<std::pair<std::string, std::uint64_t>>& used) {
    const auto before = std::exchange(used, {});
    for (const ui::PanelSettingsFile::Font& font : f.fonts) {
        const std::uint64_t id = !font.id.empty() ? find_asset(font.id, JAGE_ASSET_BY_ID) : find_asset(font.path, JAGE_ASSET_BY_PATH);
        const std::string where = "panel settings " + std::string(source) + ": font entry '" + font.label + "'";
        if (id == 0) { core::emit(core::Severity::Warning, "ui", where + " did not resolve"); continue; }
        const std::string family = !font.family.empty() ? font.family : stem_of(!font.path.empty() ? std::string_view(font.path) : std::string_view(asset_path(id)));
        if (family.empty()) { core::emit(core::Severity::Warning, "ui", where + " has no family"); continue; }
        if (const auto it = registry().fonts.find({family, id}); it != registry().fonts.end()) {
            ++it->second.users;
            used.emplace_back(family, id);
            continue;
        }
        void* data = nullptr;
        const std::uint64_t n = api().asset_read_snapshot(id, &data);
        if (data == nullptr || n == 0) { api().memory_free(data); core::emit(core::Severity::Warning, "ui", where + " read no bytes"); continue; }
        if (const std::uint32_t face = api().ui_font_add(family.data(), static_cast<std::uint32_t>(family.size()), static_cast<const std::uint8_t*>(data), static_cast<std::uint32_t>(n)); face != 0) {
            registry().fonts[{family, id}] = Registry::Font{face, 1};
            used.emplace_back(family, id);
        }
        api().memory_free(data);
    }
    leave_fonts(before);
}

// the panel of the component, or of its panel settings file when that is set and reads; true for the file
bool apply_panel(std::uint64_t doc, const UiDocument& c, std::vector<std::string>& theme, std::string& theme_sounds, std::uint64_t& theme_id, std::vector<std::pair<std::string, std::uint64_t>>& fonts) {
    const JageApi& a = api();
    theme.clear();
    theme_sounds.clear();
    theme_id = 0;
    if (c.panel_settings.id != 0) {
        std::string text, error;
        const std::string path = asset_path(c.panel_settings.id);
        const std::string source = path.empty() ? hex(c.panel_settings.id) : path;
        ui::PanelSettingsFile f;
        if (asset_text(c.panel_settings.id, text) && ui::read_panel_settings(text, f, error)) {
            const JageUiPanel p = file_panel(f);
            a.ui_document_set_panel(doc, &p);
            (void)a.ui_document_sorting_order(doc, f.sort_order, 1);
            theme_id = f.theme.empty() ? 0 : find_asset(f.theme, JAGE_ASSET_BY_ID);
            if (theme_id != 0) add_theme(doc, theme_id, theme, theme_sounds);
            take_fonts(f, source, fonts);
            return true;
        }
        core::emit(core::Severity::Warning, "ui", "panel settings " + source + (error.empty() ? std::string(": does not read") : ": " + error) + "; the document takes the component's scaling");
    }
    const JageUiPanel p = component_panel(c);
    a.ui_document_set_panel(doc, &p);
    (void)a.ui_document_sorting_order(doc, c.sort_order, 1);
    return false;
}

void apply_visible(std::uint64_t doc, bool visible) {
    const std::uint64_t root = api().ui_document_root(doc);
    if (visible) api().ui_element_set_style(root, "display", 7, nullptr, 0);
    else api().ui_element_set_style(root, "display", 7, "none", 4);
}

void apply_language(std::uint64_t doc, const UiDocument& c) {
    if (c.localization.empty()) return;
    const std::string_view source = schema::intern_text(c.localization), language = schema::intern_text(c.language);
    (void)api().ui_document_set_language(doc, source.data(), static_cast<std::uint32_t>(source.size()), language.data(), static_cast<std::uint32_t>(language.size()));
}

std::size_t issue_count(std::uint64_t doc) {
    const ui::Document* d = ui_document_by_id(doc);
    return d != nullptr ? d->issues().size() : 0;
}

bool alive(std::uint64_t doc) { return doc != 0 && api().ui_document_root(doc) != 0; }

void drop(Entry& e) {
    if (alive(e.doc)) {
        api().ui_document_destroy(e.doc);
        ++registry().serial;
    }
    e.doc = 0;
    leave_fonts(std::exchange(e.fonts, {}));
}

void show(const Entry& e) { apply_visible(e.doc, e.applied.visible && e.shown); }

// loads the markup's text into the entry's document; Document::add_issue reports each issue once, this counts them
// a markup that does not parse keeps the tree it replaces, and the serial stays: false
bool load_text(Entry& e, std::uint64_t markup, std::string_view text) {
    const std::size_t before = issue_count(e.doc);
    const ui::Document* d = ui_document_by_id(e.doc);
    const std::uint64_t tree = d != nullptr ? d->tree_revision() : 0;
    e.markup = asset_path(markup);
    api().ui_document_set_name(e.doc, e.markup.data(), static_cast<std::uint32_t>(e.markup.size()));
    (void)api().ui_document_load(e.doc, text.data(), static_cast<std::uint32_t>(text.size()));
    e.issues += static_cast<std::uint32_t>(issue_count(e.doc) - before);
    e.watched = false;
    if (d != nullptr && d->tree_revision() == tree) return false;
    e.good.assign(text);
    e.load = ++registry().serial;
    return true;
}

// a sheet of `name` goes behind every other: what an added or reloaded sheet before it would otherwise override
void to_end(ui::Document& d, std::string_view name) {
    const std::vector<ui::Stylesheet>& sheets = d.stylesheets();
    for (std::size_t si = sheets.size(); si-- > 1;) {
        if (sheets[si].name() != name) continue;
        if (si + 1 != sheets.size()) {
            ui::Stylesheet copy = sheets[si];
            d.add_stylesheet(std::move(copy));
        }
        return;
    }
}

// the order a make gives: the theme's sheets, the markup's, then the component's, which so wins
void restack(ui::Document& d, const Entry& e) {
    for (const std::string& path : e.styles) to_end(d, path);
    if (!e.sheet.empty()) to_end(d, e.sheet);
}

bool own_sheet(const Entry& e, std::string_view name) { return name == e.sheet || (!e.theme_sounds.empty() && name == e.theme_sounds) || std::ranges::find(e.theme, name) != e.theme.end(); }

// after a markup load: a sheet the old markup named and the new one does not goes, a sheet it names whose text changed was
// added beside its old copy, which goes; then the make's order
void after_markup(Entry& e) {
    ui::Document* d = ui_document_by_id(e.doc);
    if (d == nullptr) return;
    const std::vector<std::string> now = d->markup_stylesheets();
    for (const std::string& old : e.styles)
        if (std::ranges::find(now, old) == now.end() && !own_sheet(e, old)) (void)d->remove_stylesheet(old);
    for (const std::string& path : now) (void)d->remove_stylesheet(path, true);
    e.styles = now;
    e.watched = false;
    restack(*d, e);
}

// an unresolved markup is one Warning naming the entity, again only for another markup; an unset one says nothing
void fail(Entry& e, const ecs::World& w, const UiDocument& c) {
    drop(e);
    e.applied = c;
    e.stamp = asset_stamp();
    if (c.markup.id == 0) return;
    std::uint64_t& reported = registry().refused[{w.id(), e.entity.id()}];
    if (reported == c.markup.id) return;
    reported = c.markup.id;
    core::emit(core::Severity::Warning, "ui", "UiDocument of " + entity_label(w, e.entity) + ": markup " + hex(c.markup.id) + " does not resolve");
}

void panel_error(Entry& e, const ecs::World& w, std::uint64_t asset, std::string_view field, std::size_t before) {
    e.missing = true;
    e.stamp = asset_stamp();
    if (!registry().panel_errors.insert(asset).second) return;
    std::string why = "the asset does not resolve";
    const auto* d = ui_document_by_id(e.doc);
    if (d && d->issues().size() > before) why = d->issues()[before].message;
    core::emit(core::Severity::Error, "ui-world", "WorldPanel of " + entity_label(w, e.entity) + ": fix " + std::string(field) + " " + hex(asset) + ": " + why);
}

// panel and theme first, then the markup with the sheets it names, then the component's own stylesheet, which so wins
bool make(Entry& e, const ecs::World& w, const UiDocument& c) {
    const JageApi& a = api();
    std::string text;
    const bool resolved = asset_text(c.markup.id, text);
    if (!resolved && !e.surface) { fail(e, w, c); return false; }
    e.missing = false;
    drop(e);
    registry().refused.erase({w.id(), e.entity.id()});
    e.doc = a.ui_document_create(0, 0);
    e.issues = 0;
    e.reloads = 0;
    e.panel_file = apply_panel(e.doc, c, e.theme, e.theme_sounds, e.theme_id, e.fonts);
    e.good.clear();
    if (resolved) {
        const auto before = issue_count(e.doc);
        const bool ok = load_text(e, c.markup.id, text);
        if (e.surface && (!ok || issue_count(e.doc) > before)) panel_error(e, w, c.markup.id, "markup", before);
    } else {
        if (c.markup.id) panel_error(e, w, c.markup.id, "markup", issue_count(e.doc));
        e.load = ++registry().serial;
    }
    const ui::Document* made = ui_document_by_id(e.doc);
    e.styles = made != nullptr ? made->markup_stylesheets() : std::vector<std::string>();
    e.sheet = c.stylesheet.id != 0 ? asset_path(c.stylesheet.id) : std::string();
    if (c.stylesheet.id != 0) {
        const std::size_t before = issue_count(e.doc);
        const bool ok = add_sheet(e.doc, c.stylesheet.id);
        if (e.surface && (!ok || issue_count(e.doc) > before)) panel_error(e, w, c.stylesheet.id, "style", before);
        else if (!ok) core::emit(core::Severity::Warning, "ui", "UiDocument of " + entity_label(w, e.entity) + ": stylesheet " + hex(c.stylesheet.id) + " does not resolve");
        e.issues += static_cast<std::uint32_t>(issue_count(e.doc) - before);
    }
    if (e.missing) (void)a.ui_document_load(e.doc, "<UI/>", 5);
    apply_language(e.doc, c);
    e.applied = c;
    if (!c.visible || !e.shown) show(e);
    return true;
}

// the component's stylesheet another: the old sheet goes, the new one comes last
void restyle(Entry& e, const ecs::World& w, const UiDocument& c) {
    ui::Document* d = ui_document_by_id(e.doc);
    if (d == nullptr) return;
    if (!e.sheet.empty()) (void)d->remove_stylesheet(e.sheet);
    e.sheet = c.stylesheet.id != 0 ? asset_path(c.stylesheet.id) : std::string();
    e.watched = false;
    if (c.stylesheet.id == 0) return;
    const std::size_t before = issue_count(e.doc);
    if (!add_sheet(e.doc, c.stylesheet.id))
        core::emit(core::Severity::Warning, "ui", "UiDocument of " + entity_label(w, e.entity) + ": stylesheet " + hex(c.stylesheet.id) + " does not resolve");
    e.issues += static_cast<std::uint32_t>(issue_count(e.doc) - before);
}

// the panel again, from the component or its panel settings file: `text` is the file as a reload just read it, else the asset
// service reads it; a file that does not read on a reload keeps the panel. The theme's sheets keep their place before the markup's.
void repanel(Entry& e, const UiDocument& c, const std::string* text) {
    ui::Document* d = ui_document_by_id(e.doc);
    if (d == nullptr) return;
    const JageApi& a = api();
    ResolvedTheme resolved;
    bool file = false;
    if (c.panel_settings.id != 0) {
        std::string read, error;
        const std::string path = asset_path(c.panel_settings.id);
        const std::string source = path.empty() ? hex(c.panel_settings.id) : path;
        ui::PanelSettingsFile f;
        const bool got = text != nullptr ? (read = *text, true) : asset_text(c.panel_settings.id, read);
        if (got && ui::read_panel_settings(read, f, error)) {
            file = true;
            const JageUiPanel p = file_panel(f);
            a.ui_document_set_panel(e.doc, &p);
            (void)a.ui_document_sorting_order(e.doc, f.sort_order, 1);
            e.theme_id = f.theme.empty() ? 0 : find_asset(f.theme, JAGE_ASSET_BY_ID);
            if (e.theme_id != 0) resolved = resolve_theme(e.theme_id);
            take_fonts(f, source, e.fonts);
        } else {
            const std::string why = error.empty() ? std::string(": does not read") : ": " + error;
            if (text != nullptr) {
                core::emit(core::Severity::Warning, "ui", "panel settings " + source + why + "; the document keeps its panel");
                return;
            }
            core::emit(core::Severity::Warning, "ui", "panel settings " + source + why + "; the document takes the component's scaling");
        }
    }
    if (!file) {
        e.theme_id = 0;
        const JageUiPanel p = component_panel(c);
        a.ui_document_set_panel(e.doc, &p);
        (void)a.ui_document_sorting_order(e.doc, c.sort_order, 1);
    }
    e.panel_file = file;
    e.watched = false;
    const std::size_t before = issue_count(e.doc);
    std::vector<std::string> names, texts;
    for (const std::uint64_t id : resolved.sheets) {
        std::string t;
        if (!asset_text(id, t)) continue;
        names.push_back(asset_path(id));
        texts.push_back(sheet_text(t, names.back()));
    }
    if (names == e.theme && resolved.sounds_name == e.theme_sounds) {
        if (!resolved.sounds_name.empty()) (void)d->replace_stylesheet(resolved.sounds_name, resolved.sounds_uss);
        for (std::size_t i = 0; i < names.size(); ++i) (void)d->replace_stylesheet(names[i], texts[i]);
    } else {
        if (!e.theme_sounds.empty()) (void)d->remove_stylesheet(e.theme_sounds);
        for (const std::string& old : e.theme) (void)d->remove_stylesheet(old);
        if (!resolved.sounds_name.empty()) (void)d->add_stylesheet(resolved.sounds_uss, resolved.sounds_name);
        for (std::size_t i = 0; i < names.size(); ++i) (void)d->add_stylesheet(texts[i], names[i]);
        e.theme_sounds = std::move(resolved.sounds_name);
        e.theme = std::move(names);
        restack(*d, e);
    }
    e.issues += static_cast<std::uint32_t>(issue_count(e.doc) - before);
}

// a changed field applies alone, to the standing document; a localisation set back to the project's makes it again
bool update(Entry& e, const ecs::World& w, const UiDocument& c) {
    const UiDocument& o = e.applied;
    if (e.doc == 0) {
        if (c.markup.id == o.markup.id && e.stamp == asset_stamp()) { e.applied = c; return false; }
        return make(e, w, c);
    }
    if (e.surface && (c.markup.id != o.markup.id || c.stylesheet.id != o.stylesheet.id || (e.missing && e.stamp != asset_stamp())))
        return make(e, w, c);
    if (c.localization.empty() && !o.localization.empty()) return make(e, w, c);
    if (c.markup.id != o.markup.id) {
        std::string text;
        if (!asset_text(c.markup.id, text)) { fail(e, w, c); return false; }
        (void)load_text(e, c.markup.id, text);
        after_markup(e);
        e.applied.markup = c.markup;
        show(e);
    }
    if (c.panel_settings.id != o.panel_settings.id) repanel(e, c, nullptr);
    if (c.stylesheet.id != o.stylesheet.id) restyle(e, w, c);
    if (!e.panel_file) {
        if (c.scale_mode != o.scale_mode || c.screen_match_mode != o.screen_match_mode || c.reference_width != o.reference_width || c.reference_height != o.reference_height ||
            c.match != o.match || c.scale != o.scale) {
            const JageUiPanel p = component_panel(c);
            api().ui_document_set_panel(e.doc, &p);
        }
        if (c.sort_order != o.sort_order) (void)api().ui_document_sorting_order(e.doc, c.sort_order, 1);
    }
    if (c.localization != o.localization || c.language != o.language) apply_language(e.doc, c);
    const bool visible_changed = c.visible != o.visible;
    e.applied = c;
    if (visible_changed) show(e);
    return true;
}

// ---- hot reload (manual 13, "Hot reload") ----

bool looking() {
    const Host& h = host();
    return (h.ui_hot_reload || h.editor) && !h.built_project;
}

std::int64_t wall_ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

bool read_file_text(const std::string& file, std::string& text, core::ContentHash& hash) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(file, bytes)) return false;
    hash = core::content_hash(std::span<const std::uint8_t>(bytes));
    text = std::string(platform::without_utf8_bom(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size())));
    return true;
}

// One look: its clocks, and each file's state asked once however many documents watch it
struct Look {
    core::Nanoseconds now = 0;
    std::int64_t wall = 0;
    std::unordered_map<std::string, std::pair<bool, platform::FileInfo>> seen;
    bool soon = false;  // a file was still being written: the next look comes after kSettle
    std::vector<std::string> warnings;
    UiLookStats stats;
    const std::pair<bool, platform::FileInfo>& stat(const std::string& file) {
        const auto [it, fresh] = seen.try_emplace(file);
        if (fresh) {
            it->second.first = platform::stat(file, it->second.second) && !it->second.second.directory && it->second.second.size != 0;
            ++stats.stats;
        }
        ++stats.files;
        return it->second;
    }
};

// The first look, which follows at once, takes the file's size and time; the content is hashed when a look first needs it.
Watch watch_of(Feeds feeds, std::string name, std::string file) {
    Watch w;
    w.feeds = feeds;
    w.name = std::move(name);
    w.file = std::move(file);
    w.looked = wall_ns();
    w.fresh = true;
    return w;
}

// true when the file's content differs from what the last look saw, `text` then that content. An absent or empty file is asked again
// next time; a file modified in the last 50 ms or written to during the read is asked again after 50 ms.
bool changed(Watch& w, Look& look, std::string& text) {
    const auto& [present, info] = look.stat(w.file);
    if (std::exchange(w.fresh, false)) {
        if (!present) {  // no Warning until it was there
            w.missing_since = look.now;
            w.warned = true;
        } else if (w.feeds == Feeds::Terms ? info.modified_ns < w.looked : w.looked - info.modified_ns >= kRecent) {
            // else its time does not say whether the document read this save, for a file system's clock runs in steps: the text decides
            w.size = info.size;
            w.modified_ns = info.modified_ns;
        }
    }
    if (!present) {
        if (w.missing_since == 0) w.missing_since = look.now;
        else if (!w.warned && look.now - w.missing_since >= kMissingWarn) {
            w.warned = true;
            look.warnings.push_back(w.file + ": missing or empty for two seconds; its document keeps what it shows");
        }
        return false;
    }
    const bool returned = w.missing_since != 0;
    const bool same = info.size == w.size && info.modified_ns == w.modified_ns;
    const std::int64_t age = look.wall - info.modified_ns;
    if (!returned && same && w.looked - info.modified_ns >= kRecent) return false;
    if (age >= 0 && age < kSettle) {
        look.soon = true;
        return false;
    }
    core::ContentHash hash{};
    platform::FileInfo after;
    if (!read_file_text(w.file, text, hash) || !platform::stat(w.file, after) || after.size != info.size || after.modified_ns != info.modified_ns) {
        look.soon = true;
        return false;
    }
    w.missing_since = 0;
    w.warned = false;
    w.size = info.size;
    w.modified_ns = info.modified_ns;
    w.looked = look.wall;
    const bool known = w.hashed;
    w.hashed = true;
    if (known && hash == w.hash) return false;
    w.hash = hash;
    if (known) return true;
    const bool stands = w.built.valid() && core::content_hash(w.feeds == Feeds::Sheet ? sheet_text(text, w.path) : text) == w.built;
    return returned || (!same && !stands);
}

// What a look found changed in a document's files, with the text it read
struct Changes {
    std::string markup, panel;
    bool markup_changed = false, panel_changed = false;
    std::vector<std::pair<std::string, std::string>> sheets;
    [[nodiscard]] bool any() const { return markup_changed || panel_changed || !sheets.empty(); }
};

Changes changes_of(std::vector<Watch>& watches, Look& look) {
    Changes c;
    std::string text;
    for (Watch& w : watches) {
        if (!changed(w, look, text)) continue;
        switch (w.feeds) {
            case Feeds::Markup: c.markup_changed = true; c.markup = std::move(text); break;
            case Feeds::Panel: c.panel_changed = true; c.panel = std::move(text); break;
            case Feeds::Theme: c.panel_changed = true; break;
            case Feeds::Sheet: c.sheets.emplace_back(w.name, std::move(text)); break;
            case Feeds::Terms: break;
        }
        text.clear();
    }
    return c;
}

// A look on copies of the watches, off the frame; the frame that finds it done takes what it says
struct LookJob {
    struct Document {
        Key key{};
        std::uint64_t doc = 0, watch_set = 0;
        std::vector<Watch> watches;
        Changes changes;
    };
    std::vector<Document> documents;
    bool due = false;  // else the first look at new watches, between two looks
    std::string terms_folder;
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::vector<Watch> terms;
    bool terms_watched = false, terms_changed = false;
    Look look;
    std::atomic<bool> done{false};
};

std::string file_of(std::uint64_t id) {
    std::vector<std::string> files;
    return id != 0 && asset_files_by_id(id, files) && !files.empty() ? files.front() : std::string();
}

std::string file_at(std::string_view path) {
    std::vector<std::string> files;
    return asset_files_by_path(path, files) && !files.empty() ? files.front() : std::string();
}

// the path a sheet's urls resolve against: the component's and the theme's are their asset paths, a <Style src> is the markup's
std::string sheet_path(const Entry& e, std::string_view name) {
    if (own_sheet(e, name)) return std::string(name);
    return style_src_path(folder_of(e.markup), name);
}

// the files the document was built from, also those that did not read; a file watched before keeps what the last look saw of it
void watch(Entry& e) {
    e.watched = true;
    ++e.watch_set;
    registry().fresh = true;
    std::vector<Watch> old = std::move(e.watches);
    e.watches.clear();
    const auto add = [&](Feeds feeds, std::string name, std::string file, std::uint64_t id = 0) {
        if (file.empty()) return;
        for (Watch& w : old)
            if (w.feeds == feeds && w.file == file && w.name == name) {
                e.watches.push_back(std::move(w));
                w.file.clear();
                return;
            }
        Watch& w = e.watches.emplace_back(watch_of(feeds, std::move(name), std::move(file)));
        if (feeds != Feeds::Sheet) {
            const auto& texts = registry().texts;
            if (const auto it = texts.find(id); it != texts.end()) w.built = it->second;
            return;
        }
        w.path = sheet_path(e, w.name);
        if (const ui::Document* d = ui_document_by_id(e.doc))
            for (const ui::Stylesheet& sheet : d->stylesheets()) if (sheet.name() == w.name) w.built = sheet.content_hash();
    };
    add(Feeds::Markup, {}, file_of(e.applied.markup.id), e.applied.markup.id);
    add(Feeds::Panel, {}, file_of(e.applied.panel_settings.id), e.applied.panel_settings.id);
    if (e.theme_id != 0) add(Feeds::Theme, {}, file_of(e.theme_id), e.theme_id);
    for (const std::string& name : e.theme) add(Feeds::Sheet, name, file_at(name));
    for (const std::string& src : e.styles) add(Feeds::Sheet, src, file_at(style_src_path(folder_of(e.markup), src)));
    if (!e.sheet.empty()) add(Feeds::Sheet, e.sheet, file_of(e.applied.stylesheet.id));
}

// what changed applies to the standing document, panel first, then the markup, then the sheets
void apply(Entry& e, const Changes& c) {
    if (!c.any()) return;
    JAGE_PROFILE_ZONE("ui.documents.reload", "ui");
    asset_forget_bytes();
    bool applied = false, reloaded = false;
    if (c.panel_changed) {
        repanel(e, e.applied, c.panel.empty() ? nullptr : &c.panel);
        applied = true;
    }
    if (c.markup_changed) {
        if (load_text(e, e.applied.markup.id, c.markup)) {
            after_markup(e);
            show(e);
            applied = reloaded = true;
        }
    }
    if (ui::Document* d = ui_document_by_id(e.doc)) {
        const std::size_t before = d->issues().size(), count = d->stylesheets().size();
        for (const auto& [name, sheet] : c.sheets) {
            if (reloaded && !own_sheet(e, name)) continue;  // the markup's load read the sheets it names
            applied = d->replace_stylesheet(name, sheet_text(sheet, sheet_path(e, name))) || applied;
        }
        if (d->stylesheets().size() > count) restack(*d, e);  // a sheet that did not read before came now
        e.issues += static_cast<std::uint32_t>(d->issues().size() - before);
    }
    if (!e.watched) watch(e);
    if (!applied) return;
    ++e.reloads;
    core::counter("ui.document_reloads", "ui", static_cast<std::int64_t>(++registry().reloads));
}

// the project's localisation files (its source folders as the loader takes them): true when one changed, came or went
bool terms_changed(LookJob& j) {
    std::vector<std::string> files;
    std::vector<platform::FileInfo> entries, inner;
    std::string full, error;
    if (platform::list_directory(j.terms_folder, entries))
        for (const platform::FileInfo& f : entries) {
            const std::string path = platform::join(j.terms_folder, f.name);
            if (!f.directory) { files.push_back(path); continue; }
            if ((f.link && j.root != nullptr && !j.root->inside("localization/" + f.name, full, error)) || !platform::list_directory(path, inner)) continue;
            for (const platform::FileInfo& g : inner) if (!g.directory) files.push_back(platform::join(path, g.name));
        }
    bool reload = false;
    std::string text;
    if (!j.terms_watched || files.size() != j.terms.size() || !std::ranges::equal(files, j.terms, {}, {}, &Watch::file)) {
        reload = j.terms_watched;
        j.terms.clear();
        for (std::string& f : files) (void)changed(j.terms.emplace_back(watch_of(Feeds::Terms, {}, std::move(f))), j.look, text);
        j.terms_watched = true;
    } else {
        for (Watch& w : j.terms) reload = changed(w, j.look, text) || reload;
    }
    return reload;
}

void run_look(LookJob& j) {
    JAGE_PROFILE_ZONE("ui.documents.look", "ui");
    j.look.now = core::now();
    j.look.wall = wall_ns();
    for (LookJob::Document& d : j.documents) d.changes = changes_of(d.watches, j.look);
    if (!j.terms_folder.empty()) j.terms_changed = terms_changed(j);
    j.look.stats.ns = core::now() - j.look.now;
    j.done.store(true, std::memory_order_release);
}

void tell(const Look& look) {
    for (const std::string& w : look.warnings) core::emit(core::Severity::Warning, "ui", w);
    UiLookStats& all = registry().stats;
    all.files += look.stats.files;
    all.stats += look.stats.stats;
    all.ns += look.stats.ns;
}

// a finished look's answer: a document that took other files meanwhile is asked about again by the next look
void take_look(Registry& r, LookJob& j) {
    tell(j.look);
    const core::Nanoseconds now = core::now();
    if (j.due) r.next_look = now + (j.look.soon ? kSettle : kLookEvery);
    else if (j.look.soon) r.next_look = std::min(r.next_look, now + kSettle);
    for (LookJob::Document& d : j.documents) {
        const auto it = r.entries.find(d.key);
        if (it == r.entries.end() || it->second.doc != d.doc || !alive(d.doc) || !it->second.watched || it->second.watch_set != d.watch_set) continue;
        it->second.watches = std::move(d.watches);
        apply(it->second, d.changes);
    }
    if (j.terms_folder.empty() || j.terms_folder != platform::join(project_folder(), "localization")) return;
    r.terms = std::move(j.terms);
    r.terms_watched = true;
    if (!j.terms_changed) return;
    JAGE_PROFILE_ZONE("ui.documents.reload", "ui");
    if (!loc_reload()) return;
    for (auto& [key, e] : r.entries)
        if (alive(e.doc) && e.applied.localization.empty()) ++e.reloads;
    core::counter("ui.document_reloads", "ui", static_cast<std::int64_t>(++r.reloads));
}

// every 0.25 s while hot reload is on (50 ms after a file was caught being written): the presented world's documents and the terms,
// asked beside the frame by a background job; new watches are asked for at once
void look(Registry& r, std::uint64_t world) {
    if (r.look != nullptr) {
        if (!r.look->done.load(std::memory_order_acquire)) return;
        take_look(r, *std::exchange(r.look, nullptr));
    }
    const core::Nanoseconds now = core::now();
    const bool due = now >= r.next_look;
    if (!due && !r.fresh) return;
    auto job = std::make_shared<LookJob>();
    job->due = due;
    for (auto& [key, e] : r.entries) {
        if (key.first != world || !alive(e.doc)) continue;
        if (!e.watched) watch(e);
        if (due || std::ranges::any_of(e.watches, &Watch::fresh)) job->documents.push_back({key, e.doc, e.watch_set, e.watches, {}});
    }
    r.fresh = false;
    if (due) {
        ++r.stats.looks;
        r.next_look = now + kLookEvery;
        if (!job->documents.empty()) {
            job->terms_folder = platform::join(project_folder(), "localization");
            job->root = bindings::project_root();
            job->terms = r.terms;
            job->terms_watched = r.terms_watched;
        }
    }
    if (job->documents.empty()) return;
    if (!jobs::started()) {
        run_look(*job);
        take_look(r, *job);
        return;
    }
    r.look = job;
    jobs::JobDesc d;
    d.name = "ui-documents-look";
    d.subsystem = "ui";
    d.background = true;
    d.fn = [job] { run_look(*job); };
    jobs::run(std::move(d));
}

// the world the screen shows: the player's row when a linked player fills it, else none
JageWorld* presented() {
    static JageWorld* (*seen)() = nullptr;
    static bool stub = true;
    const auto row = api().player_presented_world;
    if (row != seen) {
        const std::vector<std::string_view> rows = unprovided_rows();
        stub = std::find(rows.begin(), rows.end(), "player_presented_world") != rows.end();
        seen = row;
    }
    return row != nullptr && !stub ? row() : nullptr;
}

UiDocument surface_document(const ui::WorldPanel& panel) {
    UiDocument value;
    value.markup = panel.markup;
    value.stylesheet = panel.style;
    return value;
}

std::uint64_t of_entity(const ecs::World& w, ecs::Entity entity) {
    ui::link_ui_components();
    if (!w.alive(entity) || !w.enabled(entity)) return 0;
    const UiDocument* c = w.get_read<UiDocument>(entity);
    const auto* panel = w.get_read<ui::WorldPanel>(entity);
    UiDocument value;
    if (!c && panel) {
        value = surface_document(*panel);
        c = &value;
    }
    if (!c) return 0;
    Registry& r = registry();
    const Key key{w.id(), entity.id()};
    auto it = r.entries.find(key);
    if (it != r.entries.end() && alive(it->second.doc) && it->second.surface == (panel != nullptr) &&
        (!panel || (it->second.applied.markup.id == c->markup.id && it->second.applied.stylesheet.id == c->stylesheet.id && !it->second.missing)))
        return it->second.doc;
    keep_world(w);
    Entry& e = it != r.entries.end() ? it->second : r.entries[key];
    e.entity = entity;
    e.seen = r.sync;
    // a world the screen does not show keeps its documents hidden until it is presented
    JageWorld* p = presented();
    e.shown = p == nullptr || world_of(p).id() == w.id();
    const bool moved = e.surface != (panel != nullptr);
    e.surface = panel != nullptr;
    if (!moved && it != r.entries.end()) (void)update(e, w, *c);
    else (void)make(e, w, *c);
    if (panel) ui_mark_panel(e.doc, w.id(), entity);
    if (e.doc != 0 && !e.watched && looking()) watch(e);
    return e.doc;
}

std::uint64_t abi_of_entity(JageWorld* world, std::uint64_t entity) {
    return world != nullptr ? of_entity(world_of(world), ecs::Entity::from_id(entity)) : 0;
}

// every scene document as document, entity and the serial of its markup's last load; the registry's serial
std::uint64_t abi_scene_documents(std::uint64_t* out, std::uint32_t capacity, std::uint32_t* count) {
    const Registry& r = registry();
    std::uint32_t n = 0;
    for (const auto& [key, e] : r.entries) {
        if (!alive(e.doc)) continue;
        if (out != nullptr && (n + 1) * 3 <= capacity) {
            out[n * 3] = e.doc;
            out[n * 3 + 1] = e.entity.id();
            out[n * 3 + 2] = e.load;
        }
        ++n;
    }
    if (count != nullptr) *count = n;
    return r.serial;
}

// a scene document loads its markup again, same id, a fresh tree: what a unit that leaves put on it goes with the old tree; 0 when
// nothing was loaded
std::int32_t abi_scene_document_reset(std::uint64_t document) {
    for (auto& [key, e] : registry().entries) {
        if (e.doc != document || !alive(e.doc)) continue;
        // the last markup that parsed, never a file on disk that a save left broken
        const std::string text = e.good;
        if (text.empty() || !load_text(e, e.applied.markup.id, text)) return 0;
        after_markup(e);
        show(e);
        return 1;
    }
    return 0;
}

std::int32_t abi_panel_settings_read(const char* json, std::uint32_t length, JageUiPanel* panel, std::int32_t* sort_order, char** text, std::uint32_t* text_length) {
    if (text != nullptr) *text = nullptr;
    if (text_length != nullptr) *text_length = 0;
    const TextOutput out{nullptr, 0, text};
    const auto give = [&](std::string_view s) { const std::uint32_t n = text != nullptr ? out.copy(s) : 0; if (text_length != nullptr) *text_length = n; };
    ui::PanelSettingsFile f;
    std::string error;
    if (!ui::read_panel_settings(view(json, length), f, error)) {
        give(error);
        return 0;
    }
    if (panel != nullptr) {
        *panel = file_panel(f);
        panel->target_texture = f.target_texture;  // C# decides whether the id names a render texture
    }
    if (sort_order != nullptr) *sort_order = f.sort_order;
    const auto field = [](std::string_view s) { std::string v(s); for (char& ch : v) if (ch == '\t' || ch == '\n' || ch == '\r') ch = ' '; return v; };
    std::string lines = "name\t" + field(f.name) + "\ntheme\t" + field(f.theme) + "\n";
    for (const ui::PanelSettingsFile::Font& font : f.fonts) lines += "font\t" + field(font.family) + "\t" + field(font.path) + "\t" + field(font.id) + "\t" + field(font.label) + "\n";
    give(lines);
    return 1;
}

std::uint32_t resolve_urls(TextOutput out, const char* uss, std::uint32_t length, const char* folder, std::uint32_t folder_length) {
    return out.copy(ui::resolve_stylesheet_urls(view(uss, length), view(folder, folder_length)));
}

}  // namespace

ecs::World* ui_presented() {
    auto* p = presented();
    return p ? &world_of(p) : nullptr;
}

void ui_documents_sync() {
    JageWorld* handle_of_world = presented();
    if (handle_of_world == nullptr) return;
    ui::link_ui_components();
    JAGE_PROFILE_ZONE("ui.documents.sync", "ui");
    ecs::World& w = world_of(handle_of_world);
    Registry& r = registry();
    if (r.presented != w.id()) {
        r.presented = w.id();
        for (auto& [key, e] : r.entries) {
            const bool shown = key.first == w.id();
            if (e.shown == shown) continue;
            e.shown = shown;
            if (e.doc != 0) show(e);
        }
    }
    WorldQuery& q = r.queries[w.id()];
    if (q.query == nullptr || q.world != &w) {
        keep_world(w);
        q.world = &w;
        ecs::QueryDesc desc;
        desc.all = {ecs::type_id<UiDocument>()};
        q.query = std::make_unique<ecs::Query>(w, std::move(desc));
        q.surfaces = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<ui::WorldPanel>()}, {ecs::type_id<UiDocument>()}, {}, {}, false});
    }
    std::vector<std::pair<ecs::Entity, UiDocument>>& wanted = r.wanted;
    wanted.clear();
    q.query->each_chunk([&](ecs::ChunkView& v) {
        const std::span<const ecs::Entity> entities = v.entities();
        const std::span<const UiDocument> values = v.get_read<UiDocument>();
        for (std::uint32_t row = 0; row < v.count; ++row) if (v.enabled(row)) wanted.emplace_back(entities[row], values[row]);
    });
    for (auto& chunk : q.surfaces->chunks()) {
        const auto values = chunk.get_read<ui::WorldPanel>();
        for (std::uint32_t i = 0; i < chunk.count; ++i)
            if (chunk.enabled(i)) wanted.emplace_back(chunk.entities()[i], surface_document(values[i]));
    }
    std::ranges::sort(wanted, [](const auto& a, const auto& b) { return a.first.id() < b.first.id(); });
    const std::uint64_t sync = ++r.sync;
    const bool look_now = looking();
    auto& sequences = r.sequences;
    sequences.clear();
    for (const auto& [entity, value] : wanted) {
        const auto [it, made] = r.entries.try_emplace(Key{w.id(), entity.id()});
        Entry& e = it->second;
        e.seen = sync;
        if (!e.shown) { e.shown = true; if (e.doc != 0) show(e); }
        const auto* panel = w.get_read<ui::WorldPanel>(entity);
        const bool surface = panel != nullptr;
        std::uint32_t width = 0, height = 0;
        const bool invalid = panel && !ui::panel_layout(*panel, width, height);
        if (invalid && !e.invalid_size)
            core::emit(core::Severity::Error, "ui-world", "WorldPanel of " + entity_label(w, entity) + ": choose a positive size and 16 to 4096 points per metre, at most 4096 points per side.");
        e.invalid_size = invalid;
        const bool moved = e.surface != surface;
        e.surface = surface;
        if (made || moved || (e.doc != 0 && !alive(e.doc))) { e.entity = entity; (void)make(e, w, value); }
        else (void)update(e, w, value);
        if (surface) ui_mark_panel(e.doc, w.id(), entity);
        if (look_now && e.doc != 0 && !e.watched) watch(e);
        if (e.doc != 0) sequences.emplace_back(e.doc, ui_document_sequence(e.doc));
    }
    std::erase_if(r.entries, [&](auto& item) {
        if (item.first.first != w.id() || item.second.seen == sync) return false;
        drop(item.second);
        r.refused.erase(item.first);
        return true;
    });
    if (look_now) look(r, w.id());
    // equal sort orders draw in entity order: the documents' creation ranks are handed out again in that order
    if (!std::ranges::is_sorted(sequences, {}, &std::pair<std::uint64_t, std::uint64_t>::second)) {
        std::vector<std::uint64_t> ranks;
        for (const auto& s : sequences) ranks.push_back(s.second);
        std::ranges::sort(ranks);
        for (std::size_t i = 0; i < sequences.size(); ++i) sequences[i].second = ranks[i];
        ui_document_set_sequences(sequences);
    }
    core::counter("ui.documents", "ui", static_cast<std::int64_t>(sequences.size()));
}

void ui_documents_reset() {
    Registry& r = registry();
    for (auto& item : r.entries) leave_fonts(item.second.fonts);
    r.entries.clear();
    r.refused.clear();
    r.panel_errors.clear();
    r.queries.clear();
    r.fonts.clear();
    r.presented = 0;
    r.next_look = 0;
    r.fresh = false;
    r.look.reset();
    r.texts.clear();
    r.terms.clear();
    r.terms_watched = false;
    ++r.serial;
}

void ui_documents_world_destroyed(ecs::World& world) {
    const auto lock = lock_services_waiting();
    Registry& r = registry();
    const std::uint64_t id = world.id();
    if (std::ranges::any_of(r.entries, [&](const auto& item) { return item.first.first == id && item.second.doc != 0; })) gate();  // a render thread may still draw them
    std::erase_if(r.entries, [&](auto& item) {
        if (item.first.first != id) return false;
        drop(item.second);
        return true;
    });
    std::erase_if(r.refused, [&](const auto& item) { return item.first.first == id; });
    ui_release_panels(world);
    ui_release_labels(world);
    r.queries.erase(id);
}

void fill_ui_documents(JageApi& t) {
    t.ui_document_of_entity = serialized<&abi_of_entity>();
    t.ui_scene_documents = serialized<&abi_scene_documents>();
    t.ui_scene_document_reset = serialized<&abi_scene_document_reset>();
    t.ui_panel_settings_read = &abi_panel_settings_read;
    t.ui_stylesheet_resolve_urls = &scripting::TextCalls<&resolve_urls>::snapshot;
}

std::uint64_t ui_document_of_entity(const ecs::World& world, ecs::Entity entity) { return of_entity(world, entity); }

UiLookStats ui_look_stats() { return registry().stats; }

UiLookState ui_look_state() {
    const Registry& r = registry();
    return r.look == nullptr ? UiLookState::None : r.look->done.load(std::memory_order_acquire) ? UiLookState::Answered : UiLookState::Out;
}

std::uint32_t ui_documents_reload(std::uint64_t document) {
    Look look;
    look.now = core::now();
    look.wall = wall_ns();
    std::uint32_t changed = 0;
    for (auto& [key, e] : registry().entries) {
        if (!alive(e.doc) || (document != 0 && e.doc != document)) continue;
        if (!e.watched) watch(e);
        for (Watch& w : e.watches) { w.hashed = false; w.fresh = false; w.built = {}; w.size = ~std::uint64_t{0}; }  // every file reads as changed
        const std::uint32_t before = e.reloads;
        ++e.watch_set;  // the answer of a look that is out is older than this one
        apply(e, changes_of(e.watches, look));
        changed += e.reloads != before ? 1u : 0u;
    }
    tell(look);
    if (look.soon) registry().next_look = std::min(registry().next_look, core::now() + kSettle);
    return changed;
}

std::vector<UiDocumentInfo> ui_documents_info() {
    std::vector<UiDocumentInfo> out;
    for (const auto& [key, e] : registry().entries) {
        if (!alive(e.doc)) continue;
        UiDocumentInfo info;
        info.world = key.first;
        info.entity = e.entity.id();
        info.document = e.doc;
        info.markup = e.markup;
        info.sort_order = api().ui_document_sorting_order(e.doc, 0, 0);
        JageUiPanel panel{};
        api().ui_document_panel(e.doc, &panel);
        info.scale = panel.scale;
        if (const ui::Document* d = ui_document_by_id(e.doc)) { info.width = d->width(); info.height = d->height(); }
        info.visible = e.applied.visible;
        info.issues = e.issues;
        info.reloads = e.reloads;
        out.push_back(std::move(info));
    }
    return out;
}

std::uint64_t ui_documents_revision() {
    std::uint64_t k = 1469598103934665603ull;
    for (const auto& [key, e] : registry().entries) {
        if (!alive(e.doc)) continue;
        for (const std::uint64_t v : {key.first, e.entity.id(), e.doc, std::uint64_t{e.issues}, std::uint64_t{e.reloads}}) k = (k ^ v) * 1099511628211ull;
    }
    return k;
}

std::string ui_documents_file(std::uint64_t document, std::string_view source) {
    for (const auto& [key, e] : registry().entries) {
        if (e.doc != document) continue;
        if (source.empty()) return e.markup;
        if (std::ranges::find(e.styles, source) != e.styles.end() && !own_sheet(e, source)) return sheet_path(e, source);
        break;
    }
    return std::string(source);
}

}  // namespace jage::scripting::bindings::detail
