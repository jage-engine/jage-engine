// The surface table in the editor: audio.surface.define, remove and list, audio.content.add with the bundled content's provenance.
#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "edit_step.hpp"
#include "jage/assets/assets.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/surfaces.hpp"
#include "jage/core/content_hash.hpp"
#include "jage/core/sha256.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/asset_index.hpp"
#include "jage/editor/audio_environment.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/editor/tour.hpp"
#include "jage/platform/file.hpp"

namespace jage::editor {

namespace {
bool parse_surface_table_text(std::string_view label, const std::string& text, bool exists, core::json::Value& doc, std::string& error) {
    using core::json::Array;
    using core::json::Object;
    if (!exists) {
        Object o;
        o.emplace_back("format", std::string(audio::kSurfaceTableFormat));
        o.emplace_back("version", 1);
        o.emplace_back("default", "");
        o.emplace_back("kinds", Object{});
        o.emplace_back("surfaces", Array{});
        doc = core::json::Value(std::move(o));
        return true;
    }
    core::json::ParseError pe;
    if (!core::json::parse(text, doc, pe)) { error = std::string(label) + ":" + std::to_string(pe.line) + ": " + pe.message; return false; }
    audio::SurfaceTable check;
    if (!audio::surface_table_from_json(doc, check, error)) { error = std::string(label) + ": " + error; return false; }
    if (doc.find("surfaces") == nullptr) doc.set("surfaces", core::json::Value(Array{}));
    if (doc.find("kinds") == nullptr) doc.set("kinds", core::json::Value(Object{}));
    return true;
}

bool read_surface_table_guarded(const Session& s, const std::string& path, core::json::Value& doc, std::optional<core::ContentHash>* read_as, std::string& error) {
    std::string text;
    std::optional<core::ContentHash> hash;
    if (!read_guarded_file(s, path, text, hash, error)) return false;
    if (read_as != nullptr) *read_as = hash;
    return parse_surface_table_text(path, text, hash.has_value(), doc, error);
}
}  // namespace

bool read_surface_table(const std::string& full, core::json::Value& doc, std::string& error) {
    if (!platform::exists(full)) return parse_surface_table_text(full, "", false, doc, error);
    std::string text;
    if (!platform::read_text(full, text)) { error = "cannot read " + full; return false; }
    return parse_surface_table_text(full, text, true, doc, error);
}
bool read_surface_table(const Session& s, const std::string& path, core::json::Value& doc, std::optional<core::ContentHash>* read_as, std::string& error) {
    return read_surface_table_guarded(s, path, doc, read_as, error);
}

std::vector<std::string> project_surfaces(Session& s) {
    std::vector<std::string> out;
    if (!s.has_project()) return out;
    std::vector<std::string> tables = asset_files_ending(s, ".surfacetable.json");
    const std::string main = "/" + std::string(audio::kSurfaceTableDocument);
    std::stable_partition(tables.begin(), tables.end(), [&](const std::string& t) { return platform::normalize(t).ends_with(main); });
    for (const std::string& full : tables) {
        core::json::Value doc;
        audio::SurfaceTable t;
        std::string error;
        if (!read_surface_table(full, doc, error) || !audio::surface_table_from_json(doc, t, error)) continue;
        for (const audio::SurfaceDesc& sd : t.surfaces)
            if (std::find(out.begin(), out.end(), sd.id) == out.end()) out.push_back(sd.id);
    }
    return out;
}

namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

std::string text_of(const Value& v, std::string_view key) {
    const Value* x = v.find(key);
    return x != nullptr && x->type() == core::json::Type::String ? x->as_string() : std::string();
}

// The edited document checked whole, written, and taken by a running engine; the file stays as it was when the check fails.
bool commit_table(Session& s, const std::string& path, const Value& doc, std::string& error) {
    audio::SurfaceTable t;
    if (!audio::surface_table_from_json(doc, t, error)) { error = path + ": " + error; return false; }
    std::string full, prev;
    std::optional<core::ContentHash> read_as;
    Value was;
    if (!project_path(s, "path", path, full, error) || !read_guarded_file(s, path, prev, read_as, error) || !parse_surface_table_text(full, prev, read_as.has_value(), was, error)) return false;
    EditStep step(s, "Edit " + std::string(platform::file_name(path)), "surface table " + path);
    if (!step.write(path, core::json::write(doc), read_as, error)) return false;
    const auto take = [path](Session& at, const Value& table) {
        audio::SurfaceTable now;
        std::string ignored;
        if (audio::engine().running() && path == audio::kSurfaceTableDocument && audio::surface_table_from_json(table, now, ignored)) audio::set_surface_table(now, 0, at.project_folder());
        at.touch("audio");
    };
    step.follow([take, full, was = std::move(was), is = doc](Session& at, bool redone) {
        Value now;
        std::string ignored;
        take(at, read_surface_table(full, now, ignored) ? now : redone ? is : was);
    });
    if (!step.done(error)) return false;
    take(s, doc);
    return true;
}

// A profile or one stop of it from the call: profile (a group or {dry, damp, wet}) whole, or group and gain into one stop.
bool edit_profile(Value& profile, const CommandArgs& a, std::string& error) {
    if (const Value* p = a.get("profile")) { profile = *p; return true; }
    const std::string stop = a.str("stop");
    const Value* group = a.get("group");
    const Value* gain = a.get("gain");
    if (group == nullptr && gain == nullptr) return true;
    if (group != nullptr && group->type() != core::json::Type::String) { error = "group is a sound group (its asset id, a path under assets/ or a group id)"; return false; }
    if (gain != nullptr && (!gain->is_number() || !std::isfinite(gain->as_double()) || gain->as_double() < 0 || gain->as_double() > 16)) { error = "gain is a number from 0 to 16"; return false; }
    // a bare group string stands for all three stops: spread it before one stop changes
    if (profile.type() == core::json::Type::String) {
        const std::string g = profile.as_string();
        Object o;
        for (const char* st : {"dry", "damp", "wet"}) o.emplace_back(st, Value(Object{{"group", Value(g)}, {"gain", Value(1.0)}}));
        profile = Value(std::move(o));
    }
    if (profile.type() != core::json::Type::Object) profile = Value(Object{});
    const std::vector<std::string> stops = stop.empty() ? std::vector<std::string>{"dry", "damp", "wet"} : std::vector<std::string>{stop};
    for (const std::string& st : stops) {
        if (st != "dry" && st != "damp" && st != "wet") { error = "stop is dry, damp or wet"; return false; }
        Value entry = profile.find(st) != nullptr && profile.find(st)->type() == core::json::Type::Object ? *profile.find(st) : Value(Object{{"gain", Value(1.0)}});
        if (group != nullptr) entry.set("group", *group);
        if (gain != nullptr) entry.set("gain", gain->as_double());
        profile.set(st, std::move(entry));
    }
    return true;
}

CommandResult surface_define(Session& s, const CommandArgs& a) {
    const std::string id = a.str("surface");
    if (id.empty()) return CommandResult::fail("audio.surface.define needs surface (the surface id, as a physics material names it)");
    const std::string path = a.str("path", audio::kSurfaceTableDocument);
    std::string full, error;
    if (!project_path(s, "path", path, full, error)) return CommandResult::fail(error);
    Value doc;
    if (!read_surface_table_guarded(s, path, doc, nullptr, error)) return CommandResult::fail(error);
    Array& surfaces = doc.find("surfaces")->as_array();
    std::size_t at = surfaces.size();
    for (std::size_t i = 0; i < surfaces.size(); ++i) if (text_of(surfaces[i], "id") == id) at = i;
    const bool created = at == surfaces.size();
    Value surface = created ? Value(Object{{"id", Value(id)}}) : surfaces[at];
    const std::string kind = a.str("kind");
    if (!kind.empty()) {
        audio::SurfaceKind k{};
        if (!audio::surface_kind_from_name(kind, k)) return CommandResult::fail("kind is footstep_walk, footstep_run, land, impact or slide");
        Value profile = surface.find(kind) != nullptr ? *surface.find(kind) : Value(Object{});
        if (!edit_profile(profile, a, error)) return CommandResult::fail(error);
        if (a.flag("clear")) surface.erase(kind);
        else surface.set(kind, std::move(profile));
        if (const Value* range = a.get("range")) {
            Value& kinds = *doc.find("kinds");
            if (range->type() == core::json::Type::Null) kinds.erase(kind);
            else kinds.set(kind, *range);
        }
    } else if (a.get("profile") != nullptr || a.get("group") != nullptr || a.get("range") != nullptr) {
        return CommandResult::fail("profile, group, gain and range need kind (footstep_walk, footstep_run, land, impact or slide)");
    }
    if (created) surfaces.push_back(surface);
    else surfaces[at] = surface;
    if (a.flag("default") || text_of(doc, "default").empty()) doc.set("default", id);
    if (!commit_table(s, path, doc, error)) return CommandResult::fail(error);
    Object o;
    o.emplace_back("path", path);
    o.emplace_back("created", created);
    o.emplace_back("default", text_of(doc, "default"));
    o.emplace_back("surface", std::move(surface));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult surface_remove(Session& s, const CommandArgs& a) {
    const std::string id = a.str("surface");
    if (id.empty()) return CommandResult::fail("audio.surface.remove needs surface (the surface id)");
    const std::string path = a.str("path", audio::kSurfaceTableDocument);
    std::string full, error;
    if (!project_path(s, "path", path, full, error)) return CommandResult::fail(error);
    Value doc;
    std::optional<core::ContentHash> read_as;
    if (!read_surface_table_guarded(s, path, doc, &read_as, error)) return CommandResult::fail(error);
    if (!read_as.has_value()) return CommandResult::fail("no surface table " + path);
    Array& surfaces = doc.find("surfaces")->as_array();
    const auto it = std::find_if(surfaces.begin(), surfaces.end(), [&](const Value& v) { return text_of(v, "id") == id; });
    if (it == surfaces.end()) return CommandResult::fail("no surface " + id + " in " + path);
    if (text_of(doc, "default") == id && surfaces.size() > 1) return CommandResult::fail("surface " + id + " is the table's default: make another the default first (audio.surface.define default=true)");
    surfaces.erase(it);
    if (surfaces.empty()) doc.set("default", "");
    if (!commit_table(s, path, doc, error)) return CommandResult::fail(error);
    Object o;
    o.emplace_back("path", path);
    o.emplace_back("removed", id);
    return CommandResult::success(Value(std::move(o)));
}

CommandResult surface_list(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path", audio::kSurfaceTableDocument);
    std::string full, error;
    if (!project_path(s, "path", path, full, error)) return CommandResult::fail(error);
    Value doc;
    std::optional<core::ContentHash> read_as;
    if (!read_surface_table_guarded(s, path, doc, &read_as, error)) return CommandResult::fail(error);
    if (!read_as.has_value()) return CommandResult::fail("no surface table " + path + ": audio.surface.define writes one, audio.content.add copies the bundled one");
    audio::SurfaceTable t;
    (void)audio::surface_table_from_json(doc, t, error);
    // every group the table names, found under the project or not
    Array groups;
    std::int64_t missing = 0;
    for (const audio::SurfaceDesc& sd : t.surfaces)
        for (std::size_t k = 0; k < audio::kSurfaceKinds; ++k)
            for (std::size_t st = 0; st < 3; ++st) {
                const std::string& g = sd.kinds[k].stops[st].group;
                if (g.empty()) continue;
                bool found = false;
                std::string file;
                if (g.size() == 16) {
                    if (assets::Database* db = s.assets(); db != nullptr) found = std::as_const(db->manifest()).find(assets::AssetId::parse(g)) != nullptr;
                } else if (g.ends_with(".soundgroup.json")) {
                    found = assets_path(s, "group", g, file, error) && platform::exists(file);
                } else {
                    found = audio::engine().find_group(g) != 0;
                }
                missing += found ? 0 : 1;
                static constexpr const char* kStops[3] = {"dry", "damp", "wet"};
                groups.emplace_back(Value(Object{{"surface", Value(sd.id)}, {"kind", Value(std::string(audio::surface_kind_name(static_cast<audio::SurfaceKind>(k))))}, {"stop", Value(kStops[st])}, {"group", Value(g)}, {"found", Value(found)}}));
            }
    Object o;
    o.emplace_back("path", path);
    o.emplace_back("table", std::move(doc));
    o.emplace_back("groups", Value(std::move(groups)));
    o.emplace_back("missing", missing);
    return CommandResult::success(Value(std::move(o)));
}

// The bundled content: each file of its fragment below share/jage/audio with its place under assets/, licence and provenance, read on any thread.
struct Bundle {
    struct File { std::string source; std::optional<core::ContentHash> read_as; assets::ManifestEntry entry; };
    std::string from, error;
    std::shared_ptr<const platform::ResolvedRoot> root;
    bool overwrite = false;
    std::vector<File> files;
    std::vector<std::string> kept;

    void read() {
        const std::string fragment = platform::join(from, "content.manifest.json");
        std::string text;
        Value doc;
        core::json::ParseError pe;
        if (!platform::read_text(fragment, text) || !core::json::parse(text, doc, pe)) { error = "cannot read " + fragment; return; }
        const Value* const list = doc.find("files");
        if (list == nullptr || list->type() != core::json::Type::Array) { error = fragment + ": files is not a list"; return; }
        for (const Value& f : list->as_array()) {
            const std::string path = text_of(f, "path");
            if (path.empty() || path.find("..") != std::string::npos || path.front() == '/') { error = fragment + ": a file has no path below assets/"; return; }
            File file;
            file.source = platform::join(from, path);
            std::string bytes, target;
            if (!root->inside("assets/" + path, target, error)) return;
            if (!platform::read_text(file.source, bytes)) { error = "cannot read " + file.source; return; }
            const std::string want = text_of(f, "sha256");
            if (!want.empty() && core::sha256(bytes).hex() != want) { error = file.source + " does not match its sha256 in " + fragment; return; }
            if (platform::exists(target)) {
                if (!overwrite) { kept.push_back(path); continue; }
                std::string now;
                if (!platform::read_text(target, now)) { error = "cannot read " + target; return; }
                file.read_as = core::content_hash(now);
            }
            assets::ManifestEntry& e = file.entry;
            e.path = path;
            const assets::AssetId fixed = assets::AssetId::parse(text_of(f, "id"));
            e.id = fixed.valid() ? fixed : assets::AssetId::random();
            e.licence = text_of(f, "licence");
            if (const Value* p = f.find("provenance"); p != nullptr && p->type() == core::json::Type::Object) {
                e.provenance.library = text_of(*p, "library");
                e.provenance.entry = text_of(*p, "entry");
                e.provenance.revision = text_of(*p, "revision");
            }
            files.push_back(std::move(file));
        }
    }
};
CommandResult content_add(Session& s, const CommandArgs& a) {
    std::string from = share_path("audio"), error;
    if (const std::string given = a.str("from"); !given.empty() && !caller_path(s, "from", given, Reach::Read, from, error)) return CommandResult::fail(error);
    if (from.empty() || !platform::is_directory(from)) return CommandResult::fail("no bundled audio content (share/jage/audio of an installed engine, engine/audio/content of a checkout)");
    assets::Database* const db = s.assets();
    if (db == nullptr) return CommandResult::fail("no asset database is open");
    const auto bundle = std::make_shared<Bundle>();
    bundle->from = from;
    bundle->root = db->resolved_root();
    bundle->overwrite = a.flag("overwrite");
    return looked_first(s, "audio.content.add", a, "Read the bundled audio content", [bundle] { bundle->read(); }, [bundle, a](Session& to) {
        if (!bundle->error.empty()) return CommandResult::fail(bundle->error);
        FilePlan plan("Add Bundled Audio Content");
        Array copied, kept;
        for (const std::string& path : bundle->kept) kept.emplace_back(path);
        std::vector<assets::ManifestEntry> entries;
        const auto manifest = to.assets()->manifest_snapshot();
        for (const Bundle::File& f : bundle->files) {
            plan.copy(f.source, "assets/" + f.entry.path, f.read_as);
            copied.emplace_back(f.entry.path);
            if (manifest->find_path(f.entry.path) != nullptr || manifest->find(f.entry.id) != nullptr) continue;
            entries.push_back(f.entry);
            if (entries.back().licence.empty()) entries.back().licence = to.assets()->licence_for(f.entry.path);
        }
        Object o{{"from", Value(bundle->from)}, {"copied", Value(std::move(copied))}, {"kept", Value(std::move(kept))}, {"entries", Value(static_cast<std::int64_t>(bundle->files.size()))}};
        if (bundle->files.empty()) return CommandResult::success(Value(std::move(o)));
        // the entries stand before a scan finds the files, so they keep their ids, licences and provenance
        plan.with(scanned_state(to, plan, std::move(entries)));
        return files_first(to, "audio.content.add", a, std::move(plan), [o = std::move(o)](Session& in, const scene::Result& r) {
            if (!r.ok) return CommandResult::fail(r.reason);
            in.touch("audio");
            return CommandResult::success(Value(o));
        });
    });
}

constexpr CommandParam kDefine[] = {{"surface", "string", "the surface id (what a physics material's surface names)", true},
                                    {"kind", "string", "footstep_walk, footstep_run, land, impact or slide", false},
                                    {"profile", "object", "the kind's whole profile: a sound group, or {dry, damp, wet} of {group, gain}", false},
                                    {"stop", "string", "dry, damp or wet: the stop group and gain change (none: all three)", false},
                                    {"group", "string", "a sound group: its asset id, a path under assets/ or a group id", false},
                                    {"gain", "number", "the stop's linear gain, 0 to 16", false},
                                    {"clear", "bool", "removes the kind's profile", false},
                                    {"range", "object", "the kind's strength law {speed: [low, high], volume: [low, high]}; null removes it", false},
                                    {"default", "bool", "makes the surface the table's default (the first surface is)", false},
                                    {"path", "string", "the table under the project (default assets/audio/main.surfacetable.json)", false}};
constexpr CommandParam kRemove[] = {{"surface", "string", "the surface id", true}, {"path", "string", "the table under the project (default assets/audio/main.surfacetable.json)", false}};
constexpr CommandParam kList[] = {{"path", "string", "the table under the project (default assets/audio/main.surfacetable.json)", false}};
constexpr CommandParam kContent[] = {{"from", "string", "the content folder (default: share/jage/audio of the engine)", false},
                                     {"overwrite", "bool", "replaces files the project already holds (default: they stay)", false}};

}  // namespace
}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("audio.surface.define", "Define Surface", "Audio", "", "defines a surface of the project's surface table or edits one kind's profile, stop or strength law, keeping what the call leaves out; a running engine takes it at once", kDefine, &surface_define, true, false, true, None);
JAGE_EDITOR_COMMAND("audio.surface.remove", "Remove Surface", "Audio", "", "removes a surface from the project's surface table unless it is the default of other surfaces", kRemove, &surface_remove, true, false, true, None);
JAGE_EDITOR_COMMAND("audio.surface.list", "List Surfaces", "Audio", "", "the project's surface table and every sound group it names, found or missing", kList, &surface_list, true, false, false, None);
JAGE_EDITOR_COMMAND("audio.content.add", "Add Audio Content", "Audio", "", "copies the engine's bundled physics materials, surface table, sound groups and CC0 recordings into the project with manifest entries carrying each file's licence and provenance", kContent, &content_add, true, false, true, None);
