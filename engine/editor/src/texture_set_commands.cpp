// The commands of texture sets, the questions a window asks about them and what a drag of their files means (manual 14, "Texture sets on objects").
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "asset_file_steps.hpp"
#include "edit_step.hpp"
#include "jage/assets/texture_set.hpp"
#include "jage/core/command.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/asset_index.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/texture_sets.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"

namespace jage::editor {

namespace {
using assets::NormalGreen;
using assets::TextureSet;
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr const char* kProjectKey = "texture_sets";
constexpr std::string_view kNoTool = "other";  // the project's key for sets that name no program
constexpr const char* kTitle = "Bring In Texture Set";

std::string text_of(const Value& v, std::string_view key) { const Value* x = v.find(key); return x != nullptr && x->type() == Type::String ? x->as_string() : std::string(); }
bool texts(const CommandArgs& a, std::string_view key, std::vector<std::string>& out) {
    const Value* v = a.get(key);
    if (v == nullptr) return true;
    if (v->type() == Type::String) { out.push_back(v->as_string()); return true; }
    if (v->type() != Type::Array) return false;
    for (const Value& x : v->as_array()) { if (x.type() != Type::String) return false; out.push_back(x.as_string()); }
    return true;
}
bool below_assets(std::string_view path) { return path.starts_with("assets/"); }

constexpr CommandParam kImport[] = {
    {"files", "array", "the pictures of one or several sets, or set files: on disk, or in the project as assets/<path>", true},
    {"folder", "string", "the folder files from outside go into, relative to assets/ (default: the assets folder itself)", false},
    {"on", "string", "the object that wears the materials, by local id ('primary' for the selection's primary); each goes on the slots whose material has the set's name", false},
    {"slot", "number", "the mesh part that takes a single set when no name fits (default 0, the first)", false},
    {"take", "array", "where two files claim one map: the file that holds it", false},
    {"green", "string", "up or down: where the green of the normal maps points that do not say it; the project keeps the answer for the program they come from", false},
    {"tool", "string", "the program that wrote the files, for sets that do not name one", false},
    {"overwrite", "bool", "replace files of the same names (default false: refused with the files in clash)", false},
    {"rename", "bool", "copy under the next free number when a name is taken (default false)", false}};
CommandResult textureset_import(Session& s, const CommandArgs& a) {
    if (s.assets() == nullptr) return CommandResult::fail("no asset database");
    file_steps::BringIn what;
    TextureSetRequest& request = what.request;
    std::vector<std::string> files;
    std::string error;
    if (!texts(a, "files", files) || !texts(a, "take", request.take)) return CommandResult::fail("files and take are lists of paths");
    if (files.empty()) return CommandResult::fail("pass files: the pictures of a set, or its .textureset.json");
    for (const std::string& f : files) {
        std::string full;
        if (!below_assets(f)) { if (!caller_path(s, "files", f, Reach::Read, full, error)) return CommandResult::fail(error); what.files.push_back(std::move(full)); continue; }
        if (s.assets()->package_asset(f.substr(7))) return CommandResult::fail(f + " belongs to a package and is read-only");
        if (!s.assets()->file(f.substr(7), full, error)) return CommandResult::fail(error);
        if (!platform::exists(full)) return CommandResult::fail("no file " + f);
        request.paths.push_back(f.substr(7));
    }
    const std::string green = a.str("green");
    if (!green.empty() && green != "up" && green != "down") return CommandResult::fail("green is up or down");
    request.green = green == "up" ? NormalGreen::Up : green == "down" ? NormalGreen::Down : NormalGreen::Unknown;
    request.tool = a.str("tool");
    request.single = true;
    if (const std::string on = a.str("on"); !on.empty()) {
        std::string why;
        request.objects = texture_set_objects(s, on == "primary" ? s.primary() : scene::LocalId::parse(on), why);
        if (request.objects.empty()) return CommandResult::fail(why.empty() ? "no entity " + on : why);
        std::uint64_t slot = 0;
        if (!a.whole("slot", 0, 0, 1u << 20, slot, error)) return CommandResult::fail(error);
        request.part = static_cast<std::size_t>(slot);
    }
    what.folder = a.str("folder");
    what.overwrite = a.flag("overwrite");
    what.rename = a.flag("rename");
    return file_steps::bring_in(s, std::move(what), kTitle);
}

constexpr CommandParam kShow[] = {{"path", "string", "the set file below assets/ (<name>.textureset.json)", true}};
bool read_set(Session& s, const std::string& path, TextureSet& set, std::string& error) {
    std::string full, text;
    if (s.assets() == nullptr) { error = "no asset database"; return false; }
    if (!assets::is_texture_set_path(path)) { error = path + " is no texture set"; return false; }
    if (!s.assets()->file(path, full, error)) return false;
    if (!platform::read_text(full, text)) { error = "no file assets/" + path; return false; }
    return assets::parse_texture_set(text, set, error);
}
CommandResult textureset_show(Session& s, const CommandArgs& a) {
    std::string path = a.str("path"), error;
    if (below_assets(path)) path.erase(0, 7);
    TextureSet set;
    if (!read_set(s, path, set, error)) return CommandResult::fail(error);
    const std::string folder(platform::parent_path(path)), lead = folder.empty() ? std::string() : folder + "/";
    Value shown;
    core::json::ParseError perr;
    (void)core::json::parse(assets::texture_set_json(set), shown, perr);
    Object o{{"path", Value(path)}};
    for (const auto& [key, value] : shown.as_object()) if (key != "format" && key != "version") o.emplace_back(key, value);
    Array absent, questions, materials, mask;
    for (const assets::TextureSetMap& m : set.maps) if (!platform::exists(s.assets()->checked_file(lead + m.file))) absent.emplace_back(m.file);
    for (const std::string& q : assets::texture_set_questions(set)) questions.emplace_back(q);
    if (assets::texture_set_claims(set).empty()) {
        const assets::MaskPlan plan = assets::plan_mask(set);
        for (std::size_t c = 0; c < 4; ++c) {
            const assets::MaskSource& from = plan.channels[c];
            Object one{{"map", Value(std::string(assets::texture_map_name(assets::kMaskChannels[c])))}};
            if (from.given) { one.emplace_back("file", Value(set.maps[from.map].file)); one.emplace_back("channel", Value(std::string(1, "rgba"[from.channel & 3]))); one.emplace_back("inverted", Value(from.inverted)); }
            mask.emplace_back(Value(std::move(one)));
        }
        o.emplace_back("packed", Value(plan.any() && !plan.ready));
    }
    const std::string stem = path.substr(0, path.size() - assets::kTextureSetEnding.size());
    for (int n = 1;; ++n) {
        const std::string material = stem + (n == 1 ? "" : " " + std::to_string(n)) + ".material.json";
        if (!platform::exists(s.assets()->checked_file(material))) break;
        materials.emplace_back(material);
    }
    o.emplace_back("mask", Value(std::move(mask)));
    o.emplace_back("missing", Value(std::move(absent)));
    o.emplace_back("questions", Value(std::move(questions)));
    o.emplace_back("materials", Value(std::move(materials)));
    return CommandResult::success(Value(std::move(o)));
}

constexpr CommandParam kSet[] = {
    {"path", "string", "the set file below assets/ (<name>.textureset.json)", true},
    {"file", "string", "a map of the set: field is then map (none takes the file out of the set), channels, green or name; a file the set does not hold is added with map", false},
    {"field", "string", "name, tool, tile, depth, second_reading or filter; with file: map, channels, green or name", true},
    {"value", "any", "the new value: tile {width, height} or [w, h] in metres, depth {range, surface}, second_reading {x, y}, filter point; null takes the field away", false}};
bool change_set(TextureSet& set, const std::string& file, const std::string& field, Value value, std::string& error) {
    Value doc;
    core::json::ParseError perr;
    if (!core::json::parse(assets::texture_set_json(set), doc, perr)) { error = perr.message; return false; }
    if (file.empty()) {
        struct Pair { std::string_view field; const char *first, *second; };
        for (const Pair& p : {Pair{"tile", "width", "height"}, {"depth", "range", "surface"}, {"second_reading", "x", "y"}})
            if (field == p.field && value.type() == Type::Array && value.as_array().size() == 2) value = Value(Object{{p.first, value.as_array()[0]}, {p.second, value.as_array()[1]}});
        constexpr std::string_view kFields[] = {"name", "tool", "tile", "depth", "second_reading"};
        if (field == "filter") {
            if (value.is_null() || (value.type() == Type::String && value.as_string().empty())) (void)doc.erase("sampler");
            else if (value.type() == Type::String && value.as_string() == "point") doc.set("sampler", Value(Object{{"filter", Value("point")}}));
            else { error = "filter takes point, or null for the filter of every texture"; return false; }
        } else if (std::ranges::find(kFields, std::string_view(field)) == std::end(kFields)) { error = "a texture set has no field " + field + ": name, tool, tile, depth, second_reading or filter, and with file map, channels, green or name"; return false; }
        else if (value.is_null()) (void)doc.erase(field); else doc.set(field, std::move(value));
    } else {
        if (field != "map" && field != "channels" && field != "green" && field != "name") { error = "a map has no field " + field + ": map, channels, green or name"; return false; }
        Array maps = doc.find("maps")->as_array();
        auto at = std::ranges::find_if(maps, [&](const Value& m) { return text_of(m, "file") == file; });
        if (at == maps.end()) {
            if (field != "map") { error = "the set does not hold " + file; return false; }
            at = maps.insert(maps.end(), Value(Object{{"file", Value(file)}}));
        }
        if (field == "map" && value.type() == Type::String && value.as_string() == "none") maps.erase(at);
        else if (value.is_null()) (void)at->erase(field);
        else {
            const std::string map = field == "map" && value.type() == Type::String ? value.as_string() : std::string();
            at->set(field, std::move(value));
            if (field == "map" && map != "packed") (void)at->erase("channels");
            if (field == "map" && map != "normal") (void)at->erase("green");
            if (map == "packed" && at->find("channels") == nullptr) {
                Array order;
                for (const assets::TextureMap c : assets::kMaskChannels) order.emplace_back(std::string(assets::texture_map_name(c)));
                at->set("channels", Value(std::move(order)));
            }
        }
        doc.set("maps", Value(std::move(maps)));
    }
    TextureSet next;
    if (!assets::parse_texture_set(core::json::write(doc), next, error)) return false;
    set = std::move(next);
    return true;
}
CommandResult textureset_set(Session& s, const CommandArgs& a) {
    std::string path = a.str("path"), error;
    if (below_assets(path)) path.erase(0, 7);
    TextureSet set;
    if (!read_set(s, path, set, error)) return CommandResult::fail(error);
    if (s.assets()->package_asset(path)) return CommandResult::fail("assets/" + path + " belongs to a package and is read-only");
    const std::string file = a.str("file"), field = a.str("field");
    const Value value = a.get("value") != nullptr ? *a.get("value") : Value();
    if (!change_set(set, file, field, value, error)) return CommandResult::fail(error);
    file_steps::BringIn what;
    what.request.paths = {path};
    what.request.single = true;
    what.request.edit = [file, field, value](TextureSet& to, std::string& why) { return change_set(to, file, field, value, why); };
    return file_steps::bring_in(s, std::move(what), "Set " + field + " of " + path);
}

platform::MessageResult ask(const std::string& text) {
    platform::MessageBoxDesc box;
    box.title = kTitle;
    box.text = text;
    box.kind = platform::MessageKind::Question;
    box.buttons = platform::MessageButtons::YesNoCancel;
    return platform::message_box(box);
}
// One set after the other: its questions, then the import that carries the answers.
struct Asking {
    Array sets;
    Value args;
    std::size_t next = 0;
    std::map<std::string, std::string> green;  // by tool: one question for all its sets
    bool step = false;                         // the newest undo step is this import's
};
void ask_next(Session& s, const std::shared_ptr<Asking>& all) {
    while (all->next < all->sets.size()) {
        const Value& set = all->sets[all->next++];
        const Value* questions = set.find("questions");
        if (questions == nullptr || questions->type() != Type::Array || questions->as_array().empty()) continue;
        const std::string tool = text_of(set, "tool");
        Array take;
        std::string green;
        for (const Value& q : questions->as_array()) {
            std::vector<std::string> files;
            if (const Value* list = q.find("files"); list != nullptr) for (const Value& f : list->as_array()) files.push_back(f.as_string());
            if (text_of(q, "kind") == "green") {
                if (const auto known = all->green.find(tool); known != all->green.end()) { green = known->second; continue; }
                const platform::MessageResult r = ask(text_of(q, "text") + ".\n\nYes: up, No: down. The project keeps the answer for every set " + (tool.empty() ? std::string("that names no program.") : "of " + tool + "."));
                if (r != platform::MessageResult::Yes && r != platform::MessageResult::No) continue;
                green = r == platform::MessageResult::Yes ? "up" : "down";
                all->green[tool] = green;
                continue;
            }
            for (std::size_t i = 0; i + 1 < files.size(); ++i) {
                const bool last = i + 2 == files.size();
                const platform::MessageResult r = ask(text_of(q, "text") + ".\n\nYes: " + files[i] + "\nNo: " + (last ? files[i + 1] : std::string("another one")) + "\nCancel: the set waits, and no material is made.");
                if (r == platform::MessageResult::Yes) take.emplace_back("assets/" + files[i]);
                else if (r == platform::MessageResult::No && last) take.emplace_back("assets/" + files[i + 1]);
                if (r != platform::MessageResult::No) break;
            }
        }
        if (take.empty() && green.empty()) continue;
        Value args = all->args;
        args.set("files", Value(Array{Value("assets/" + text_of(set, "path"))}));
        if (!take.empty()) args.set("take", Value(std::move(take)));
        if (!green.empty()) args.set("green", Value(green));
        const std::size_t mark = s.undo_mark();
        when_answered(s, s.run("textureset.import", args), [all, mark](Session& in, const CommandResult& r) {
            // the answer belongs to the drop: one undo takes both back
            if (file_steps::told(kTitle, r) && in.undo_mark() == mark + 1) { if (all->step && mark > 0) in.join_undo(mark - 1); all->step = true; }
            ask_next(in, all);
        });
        return;
    }
}

constexpr CommandParam kScript[] = {{"tool", "string", "the program that is to write the maps: substance-painter, blender or texturecraft", true},
                                    {"folder", "string", "the folder the maps go into, relative to assets/ (default: the assets folder itself)", false}};
CommandResult textureset_script(Session& s, const CommandArgs& a) {
    if (s.assets() == nullptr) return CommandResult::fail("no asset database");
    const TextureTool* tool = find_texture_tool(a.str("tool"));
    if (tool == nullptr) return CommandResult::fail("tool is one of " + texture_tool_ids());
    std::string folder = a.str("folder"), full = s.assets()->assets_dir(), error;
    while (folder.ends_with('/')) folder.pop_back();
    if (!folder.empty() && !s.assets()->file(folder, full, error)) return CommandResult::fail(error);
    full = platform::absolute_path(full);  // the script runs in the other program's folder
    if (!platform::is_directory(full)) return CommandResult::fail("no folder assets/" + folder);
    return CommandResult::success(Value(Object{{"tool", Value(std::string(tool->id))}, {"title", Value(std::string(tool->title))}, {"file", Value(std::string(tool->file))}, {"folder", Value(full)},
                                               {"script", Value(tool->script(full))}, {"table", Value(tool->table())}}));
}

int textureset_usage() { std::fputs(core::usage_text(*core::find_command("textureset")).c_str(), stdout); return 2; }
// Prints the script itself, so it can go straight into a file.
int cmd_script(std::span<const std::string_view> args) {
    std::string project, folder, id;
    bool table = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--table") { table = true; continue; }
        if (i + 1 >= args.size() || (args[i] != "--project" && args[i] != "--folder" && args[i] != "--tool")) return textureset_usage();
        const std::string_view key = args[i];
        (key == "--project" ? project : key == "--folder" ? folder : id) = std::string(args[++i]);
    }
    if (!table && (id.empty() || project.empty())) return textureset_usage();
    if (id.empty()) { std::fputs(texture_table().c_str(), stdout); return 0; }
    const TextureTool* tool = find_texture_tool(id);
    if (tool == nullptr) { std::fprintf(stderr, "jage textureset: --tool is one of %s\n", texture_tool_ids().c_str()); return 2; }
    if (table) { std::fputs(tool->table().c_str(), stdout); return 0; }
    const std::string full = platform::absolute_path(platform::join(project, folder.empty() ? "assets" : "assets/" + folder));
    if (!platform::is_directory(full)) { std::fprintf(stderr, "jage textureset: no folder %s\n", full.c_str()); return 1; }
    std::fputs(tool->script(full).c_str(), stdout);
    return 0;
}
// The command line's short way to the editor's commands.
int cmd_textureset(std::span<const std::string_view> args) {
    if (!args.empty() && args[0] == "script") return cmd_script(args.subspan(1));
    if (args.empty() || (args[0] != "import" && args[0] != "show" && args[0] != "set")) return textureset_usage();
    const std::string verb(args[0]);
    std::vector<std::string> given{"textureset." + verb}, plain;
    Array take;
    const auto pair = [&](const char* key, const Value& value) { given.push_back(std::string(key) + "=" + core::json::write(value)); };
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view x = args[i];
        if (x == "--overwrite" || x == "--rename") { pair(x == "--rename" ? "rename" : "overwrite", Value(true)); continue; }
        if (!x.starts_with("--")) { plain.emplace_back(x); continue; }
        if (i + 1 >= args.size()) return textureset_usage();
        const std::string value(args[++i]);
        if (x == "--project" || x == "--scene") { given.emplace_back(x); given.push_back(value); }
        else if (x == "--take") take.emplace_back(value);
        else if (x == "--slot") given.push_back("slot=" + value);
        else if (x == "--on" || x == "--green" || x == "--tool" || x == "--folder" || x == "--file") pair(std::string(x.substr(2)).c_str(), Value(value));
        else return textureset_usage();
    }
    if (!take.empty()) pair("take", Value(std::move(take)));
    if (verb == "import") {
        if (plain.empty()) return textureset_usage();
        Array files;
        for (const std::string& f : plain) files.emplace_back(below_assets(f) ? f : platform::absolute_path(f));
        pair("files", Value(std::move(files)));
    } else {
        if (plain.size() != (verb == "show" ? 1u : 3u)) return textureset_usage();
        pair("path", Value(plain[0]));
        if (verb == "set") {
            pair("field", Value(plain[1]));
            Value value;
            core::json::ParseError perr;
            if (!core::json::parse(plain[2], value, perr)) value = Value(plain[2]);
            pair("value", value);
        }
    }
    const std::vector<std::string_view> views(given.begin(), given.end());
    return core::run_command(*core::find_command("edit"), views);
}

JAGE_EDITOR_COMMAND("textureset.import", "Bring In Texture Set", "Asset", "", "makes one material of the pictures that belong together by name (or of a .textureset.json), packs their mask, finds the direction of green and puts the material on the slots of an object that have its name, as one undo step", kImport, &textureset_import, true, false, true, None);
JAGE_EDITOR_COMMAND("textureset.show", "Show Texture Set", "Asset", "", "what a texture set holds: its maps, where each channel of its mask comes from, what it waits for and its materials", kShow, &textureset_show, true, false, false, None);
JAGE_EDITOR_COMMAND("textureset.set", "Set Texture Set Field", "Asset", "", "changes a field of a texture set or of one of its maps; its materials and the import settings of its pictures follow in the same undo step", kSet, &textureset_set, true, false, true, None);
JAGE_EDITOR_COMMAND("textureset.script", "Export Script for a Painting Program", "Asset", "", "the script or command line that makes another program write its maps into a folder of the project, named and packed as JAGE reads them, and the same as a table for that program's export window", kScript, &textureset_script, true, false, false, None);
}  // namespace

std::map<std::string, NormalGreen> known_greens(const Session& s) {
    std::map<std::string, NormalGreen> out;
    const Value* sets = s.project() != nullptr ? s.project()->settings().find(kProjectKey) : nullptr;
    const Value* green = sets != nullptr ? sets->find("green") : nullptr;
    if (green == nullptr || green->type() != Type::Object) return out;
    for (const auto& [tool, way] : green->as_object())
        if (way.type() == Type::String && (way.as_string() == "up" || way.as_string() == "down")) out[tool == kNoTool ? std::string() : tool] = way.as_string() == "up" ? NormalGreen::Up : NormalGreen::Down;
    return out;
}
bool keep_green(Session& s, const std::string& tool, NormalGreen green, std::string& error) {
    if (s.project() == nullptr || green == NormalGreen::Unknown) return true;
    if (const auto known = known_greens(s); known.contains(tool) && known.at(tool) == green) return true;
    EditStep step(s, "Direction of green");
    Value& settings = step.project();
    if (settings.type() != Type::Object) settings = Value(Object{});
    Value sets = settings.find(kProjectKey) != nullptr ? *settings.find(kProjectKey) : Value(Object{});
    Value greens = sets.find("green") != nullptr ? *sets.find("green") : Value(Object{});
    greens.set(tool.empty() ? std::string(kNoTool) : tool, Value(green == NormalGreen::Up ? "up" : "down"));
    sets.set("green", std::move(greens));
    settings.set(kProjectKey, std::move(sets));
    return step.keep(error);
}

std::vector<std::string> texture_set_drop(Session& s, const ui::DragData& data) {
    std::vector<std::string> out;
    if (data.type != "files" && data.type != "assets") return out;
    const bool outside = data.type == "files";
    const AssetIndex* index = outside || s.assets() == nullptr ? nullptr : &asset_index_shown(s);
    for (const std::string& item : data.items) {
        // a file of a tool stands for the set its maps are named in, beside it under the same name
        if (const std::uint32_t at = index != nullptr ? index->item(item) : AssetIndex::kNone; at != AssetIndex::kNone && !index->items()[at].module.empty()) {
            const std::string set = item.substr(0, item.find('.', item.rfind('/') + 1)) + ".textureset.json";
            if (index->item(set) == AssetIndex::kNone) return {};
            out.push_back("assets/" + set);
            continue;
        }
        bool picture = assets::is_texture_set_path(item);
        if (!picture && outside) { const assets::Importer* importer = assets::importer_for(item); picture = importer != nullptr && importer->kind == assets::Kind::Texture; }
        if (!picture && index != nullptr) { const std::uint32_t at = index->item(item); picture = at != AssetIndex::kNone && index->items()[at].kind == assets::Kind::Texture; }
        if (!picture) return {};
        out.push_back(outside ? item : "assets/" + item);
    }
    return out;
}

void bring_in_on(Session& s, const std::vector<std::string>& files, scene::LocalId on, std::size_t part) {
    Array list;
    for (const std::string& f : files) list.emplace_back(f);
    std::string folder = asset_view(s).folder;
    if (asset_index(s).folder(folder) == AssetIndex::kNone) folder.clear();  // All Assets, Scripts and Prefabs are no folders
    Object args{{"files", Value(std::move(list))}, {"folder", Value(std::move(folder))}};
    if (on.valid()) { args.emplace_back("on", Value(on.str())); args.emplace_back("slot", Value(static_cast<std::int64_t>(part))); }
    ask_and_bring_in(s, Value(std::move(args)));
}

void ask_texture_sets(Session& s, const Value& answer, Value args) {
    const Value* sets = answer.find("sets");
    if (sets == nullptr || sets->type() != Type::Array) return;
    const auto all = std::make_shared<Asking>();
    all->sets = sets->as_array();
    all->args = std::move(args);
    const Value* undo = answer.find("undo");
    all->step = undo != nullptr && undo->type() == Type::Bool && undo->as_bool();
    for (const Value& set : all->sets) if (const Value* notes = set.find("notes"); notes != nullptr && notes->type() == Type::Array)
        for (const Value& n : notes->as_array()) s.log(core::Severity::Info, "assets", text_of(set, "path") + ": " + n.as_string());
    ask_next(s, all);
}

}  // namespace jage::editor

JAGE_COMMAND("textureset", "editor", "make one material of the pictures a painting program wrote: import packs their mask and puts the material on an object's slots, show prints what a set holds, set changes a field of it, script prints what makes a painting program write JAGE's maps",
             "import --project <folder> [--scene <name>] [--on <entity>] [--slot N] [--folder <folder below assets>] [--tool <name>] [--green up|down] [--take <file>]... [--overwrite | --rename] <file>... | show --project <folder> <set> | set --project <folder> [--file <map's file>] <set> <field> <value> | script --tool <id> --project <folder> [--folder <folder below assets>] | script [--tool <id>] --table", &jage::editor::cmd_textureset, None,
             {.values = "scene on slot folder tool green take file", .paths = "project", .flags = "overwrite rename table"});
