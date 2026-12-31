// The return direction of the Blender bridge (manual 10, "Blender bridge"): Open in Blender writes the entity's model into the
// project's exchange folder and opens it in Blender through the JAGE Bridge add-on, whose send writes the same asset back.
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/csg/brush.hpp"
#include "jage/editor/blender.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/preferences.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/document.hpp"

namespace jage::editor {
namespace {
using core::json::Object;
using core::json::Value;

// the Blender each project opened (its pid), so a second open updates it through the exchange revision instead of starting another
std::map<std::string, std::uint32_t>& blenders() {
    static std::map<std::string, std::uint32_t> m;
    return m;
}

// "Blender 4.10" after "Blender 4.9": digit runs compare as numbers, a name without a version (Blender.app) before every other
bool newer_install(std::string_view a, std::string_view b) {
    const auto versioned = [](std::string_view n) { return n.find_first_of("0123456789") != std::string_view::npos; };
    if (versioned(a) != versioned(b)) return !versioned(a);
    std::size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        const bool da = a[i] >= '0' && a[i] <= '9', db = b[j] >= '0' && b[j] <= '9';
        if (da && db) {
            std::size_t ei = i, ej = j;
            while (ei < a.size() && a[ei] >= '0' && a[ei] <= '9') ++ei;
            while (ej < b.size() && b[ej] >= '0' && b[ej] <= '9') ++ej;
            const std::string_view na = a.substr(i, ei - i), nb = b.substr(j, ej - j);
            const std::string_view ta = na.substr(std::min(na.find_first_not_of('0'), na.size())), tb = nb.substr(std::min(nb.find_first_not_of('0'), nb.size()));
            if (ta.size() != tb.size()) return ta.size() > tb.size();
            if (ta != tb) return ta > tb;
            i = ei;
            j = ej;
            continue;
        }
        if (a[i] != b[j]) return a[i] > b[j];
        ++i;
        ++j;
    }
    return a.size() - i > b.size() - j;
}

// the executable inside an entry of an install root that is named Blender*, or empty
std::string install_executable(const std::string& root, const platform::FileInfo& f) {
    const std::string entry = platform::join(root, f.name);
#if defined(__APPLE__)
    const std::string exe = f.name.ends_with(".app") ? platform::join(entry, "Contents/MacOS/Blender") : std::string();
#elif defined(_WIN32)
    const std::string exe = platform::join(entry, "blender.exe");
#else
    const std::string exe = f.directory ? platform::join(entry, "blender") : entry;
#endif
    return !exe.empty() && platform::exists(exe) ? exe : std::string();
}

bool blender_named(std::string_view name) {
    return name.size() >= 7 && (name.substr(0, 7) == "Blender" || name.substr(0, 7) == "blender");
}

std::string env_or_empty(const char* name) {
    std::string v;
    return platform::get_env(name, v) ? v : std::string();
}

// the model asset a MeshRenderer names (its own id or one of its sub-assets) as a manifest entry
const assets::ManifestEntry* model_entry(const assets::Manifest& m, assets::AssetId id) {
    id = m.resolve(id);  // a sub-asset a re-import renamed, by its old id
    if (const assets::ManifestEntry* e = m.find(id)) return e;
    for (const assets::ManifestEntry& e : m.entries())
        for (const assets::SubAsset& s : e.subassets)
            if (s.id == id) return &e;
    return nullptr;
}

// `s` as a Python expression that decodes it from hex, so no character of a path becomes code
std::string py_text(std::string_view s) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string r = "bytes.fromhex('";
    for (const char c : s) { const auto b = static_cast<unsigned char>(c); r += kHex[b >> 4]; r += kHex[b & 15]; }
    return r + "').decode('utf-8', 'surrogateescape')";
}

// the model file of a manifest entry as a model blender.open can export
CommandResult load_entry_model(const platform::ResolvedRoot& root, const assets::ManifestEntry& entry, assets::Model& model) {
    std::string source, refusal;
    if (!assets::project_file(root, entry.path, source, refusal)) return CommandResult::fail(refusal);
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(source, bytes)) return CommandResult::fail("cannot read " + source);
    std::string error;
    if (!assets::load_model_source(bytes, source, model, error)) return CommandResult::fail(entry.path + ": " + error);
    return CommandResult::success(Value());
}

// What Blender gets: the model it opens, found and exported beside the frames.
struct HandOver {
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::shared_ptr<const assets::Manifest> manifest;  // the open project's, newer than its file
    std::string project, path, mesh_id, entity_name, named, configured;
    bool launch = true;
    Object out;
    std::string folder, blender, missing;
};
CommandResult write_exchange(HandOver& h) {
    const std::string &project = h.project, &path = h.path, &mesh_id = h.mesh_id, &entity_name = h.entity_name;
    Object& out = h.out;
    assets::Manifest saved;
    std::string checked, refusal;
    if (h.manifest == nullptr && !assets::manifest_file(*h.root, checked, refusal)) return CommandResult::fail(refusal);
    if (h.manifest == nullptr && !saved.load(checked)) return CommandResult::fail("cannot read the project's assets.manifest.json");
    const assets::Manifest& manifest = h.manifest != nullptr ? *h.manifest : saved;
    const assets::ManifestEntry* entry = nullptr;
    if (!path.empty()) {
        for (const assets::ManifestEntry& e : manifest.entries()) if (e.path == path) { entry = &e; break; }
        if (entry == nullptr) return CommandResult::fail("no asset at " + path + " (the path is relative to the assets folder; rescan if the file is new)");
        std::string lower = path;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (!lower.ends_with(".fbx") && !lower.ends_with(".glb") && !lower.ends_with(".gltf") && !lower.ends_with(".obj")) return CommandResult::fail(path + " is no FBX, glTF or OBJ model");
    } else {
        entry = model_entry(manifest, assets::AssetId::parse(mesh_id));
        if (entry == nullptr) return CommandResult::fail("the mesh " + mesh_id + " is no asset of the manifest");
    }
    assets::Model model;
    if (const CommandResult loaded = load_entry_model(*h.root, *entry, model); !loaded.ok) return loaded;
    std::vector<std::string> lost, lost_shapes;
    const std::vector<std::uint8_t> glb = assets::save_glb(model, {.lost_clips = &lost, .lost_shapes = &lost_shapes});
    if (glb.empty()) return CommandResult::fail(entry->path + ": the model does not export");
    const std::string exchange = ".jage/blender/" + entry->id.str();
    std::string model_file, bridge;
    std::string& folder = h.folder;
    if (!h.root->inside(exchange, folder, refusal) || !h.root->write_file(exchange + "/model.glb", glb, model_file, refusal, true)) return CommandResult::fail(refusal.empty() ? "cannot write the exchange folder " + folder : refusal);
    std::int64_t revision = 1;
    if (!h.root->inside(exchange + "/bridge.json", bridge, refusal)) return CommandResult::fail(refusal);
    if (std::string old; platform::read_text(bridge, old)) {
        Value prev;
        core::json::ParseError pe;
        if (core::json::parse(old, prev, pe)) if (const Value* r = prev.find("revision"); r != nullptr && r->is_number()) revision = r->as_int() + 1;
    }
    const std::size_t slash = entry->path.find_last_of('/'), dot = entry->path.find_last_of('.');
    const std::string file_stem = entry->path.substr(slash == std::string::npos ? 0 : slash + 1, dot == std::string::npos || (slash != std::string::npos && dot < slash) ? std::string::npos : dot - (slash == std::string::npos ? 0 : slash + 1));
    const std::string name = entity_name.empty() ? file_stem : entity_name;
    const Value info(Object{{"asset_id", Value(entry->id.str())}, {"target", Value("assets/" + entry->path)}, {"project", Value(project)}, {"name", Value(name)},
                            {"model", Value("model.glb")}, {"revision", Value(revision)},
                            {"lost_clips", Value(core::json::Array(lost.begin(), lost.end()))},
                            {"lost_shapes", Value(core::json::Array(lost_shapes.begin(), lost_shapes.end()))}});
    const std::string text = core::json::write(info) + "\n";
    if (!h.root->write_file(exchange + "/bridge.json", std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), bridge, refusal)) return CommandResult::fail(refusal.empty() ? "cannot write bridge.json" : refusal);
    out.emplace_back("exchange", Value(folder));
    out.emplace_back("asset_id", Value(entry->id.str()));
    out.emplace_back("target", Value("assets/" + entry->path));
    out.emplace_back("revision", Value(revision));
    if (!lost.empty()) out.emplace_back("lost_clips", Value(core::json::Array(lost.begin(), lost.end())));
    if (!lost_shapes.empty()) out.emplace_back("lost_shapes", Value(core::json::Array(lost_shapes.begin(), lost_shapes.end())));
    if (!h.launch) return CommandResult::success();
    const std::vector<std::string> roots = blender_install_roots();
    h.blender = find_blender(h.named.empty() ? h.configured : h.named, roots);
    std::string searched;
    for (const std::string& r : roots) searched += ", " + r;
    if (h.blender.empty())
        h.missing = h.named.empty() ? "no Blender found in JAGE_BLENDER, the PATH" + searched + ": install Blender 4.2 or newer, set JAGE_BLENDER or pass blender=<path>" : "no Blender found: " + h.named + " does not exist";
    return CommandResult::success();
}
CommandResult hand_over(Session& s, const CommandArgs& a, HandOver ask) {
    const auto h = std::make_shared<HandOver>(std::move(ask));
    h->root = s.resolved_root();
    if (s.assets() != nullptr) h->manifest = s.assets()->manifest_snapshot();
    h->project = platform::absolute_path(s.project_folder());
    h->named = a.str("blender");
    h->configured = user_preferences(s).blender_path;
    const bool launch = a.flag("launch", true);
    if (const std::uint32_t pid = blenders()[h->project]; pid != 0) h->launch = launch && !platform::process_alive(pid);
    else h->launch = launch;
    return answer_beside(s, a, "Hand the model to Blender", [h] { return write_exchange(*h); }, [h, launch](Session& to, CommandResult r) {
        if (!r.ok) return r;
        Object& out = h->out;
        if (!h->launch) {
            out.emplace_back("launched", Value(false));
            if (launch) out.emplace_back("updated", Value(true));
            return CommandResult::success(Value(std::move(out)));
        }
        if (h->blender.empty()) return CommandResult::fail(h->missing);
        const std::string addon_dir = platform::join(platform::executable_directory(), "../share/jage/blender");
        const std::string script = "import sys; sys.dont_write_bytecode = True; sys.path.insert(0, " + py_text(platform::absolute_path(addon_dir)) + "); import jage_bridge, bpy\n"
                                   "if not hasattr(bpy.types.Scene, 'jage'): jage_bridge.register()\njage_bridge.open_exchange(" + py_text(h->folder) + ")";
        const ToolStart start{"Blender", h->blender, h->named.empty() ? ToolProgram::Configured : ToolProgram::Caller, {"--python-expr", script}, {h->folder}};
        std::string error;
        std::uint32_t& running = blenders()[h->project];
        running = start_tool(to, start, error);
        if (running == 0) return CommandResult::fail(error);
        out.emplace_back("launched", Value(true));
        out.emplace_back("blender", Value(h->blender));
        return CommandResult::success(Value(std::move(out)));
    });
}

CommandResult blender_open(Session& s, const CommandArgs& a) {
    if (s.resolved_root() == nullptr) return CommandResult::fail("no project is open");
    if (std::string refusal; !caller_program_allowed("blender.open", "blender", a.str("blender"), refusal)) return CommandResult::fail(refusal);
    HandOver ask;
    std::string& path = ask.path = a.str("path");
    const std::string id_text = a.str("id");
    OpenDocument* d = s.active();
    // no entity named and none selected: the model the Project window selected
    if (path.empty() && id_text.empty() && (d == nullptr || !d->doc->find(s.primary())) && !s.asset_selection.empty()) path = s.asset_selection;
    if (path.empty()) {
        if (d == nullptr) return CommandResult::fail("no active scene: pass path=<model below assets/> or open a scene and select an entity");
        const scene::LocalId id = id_text.empty() || id_text == "primary" ? s.primary() : scene::LocalId::parse(id_text);
        const scene::Entity* e = d->doc->find(id);
        if (e == nullptr) return CommandResult::fail(id_text.empty() ? std::string("nothing selected: pass id=<entity> or path=<model below assets/>") : "no entity " + id_text);
        ask.entity_name = e->name;
        if (csg::combine_of(*d->doc, id).valid()) {
            // a greybox opens as its baked model: csg.bake writes it (same asset id on every bake) and Blender sends back over it
            return in_steps(s, a, [ask, a, part = std::make_shared<CommandPart>(), id = csg::combine_of(*d->doc, id).str()](Session& to) mutable -> std::optional<CommandResult> {
                const std::optional<CommandResult> baked = part->run(to, "csg.bake", Value(Object{{"id", Value(id)}}));
                if (!baked) return std::nullopt;
                if (!baked->ok) return CommandResult::fail("csg.bake: " + baked->error);
                if (const Value* asset = baked->value.find("asset")) ask.mesh_id = asset->as_string();
                ask.out.emplace_back("baked", baked->value);
                return hand_over(to, a, std::move(ask));
            });
        } else {
            const scene::Entity* holder = e;
            if (!e->components.contains("MeshRenderer"))
                for (const scene::LocalId c : e->children) if (const scene::Entity* ce = d->doc->find(c); ce != nullptr && ce->components.contains("MeshRenderer")) { holder = ce; break; }
            const auto mr = holder->components.find("MeshRenderer");
            const Value* mesh = mr != holder->components.end() ? mr->second.find("mesh") : nullptr;
            if (mesh != nullptr && mesh->type() == core::json::Type::String) ask.mesh_id = mesh->as_string();
        }
        if (ask.mesh_id.empty()) return CommandResult::fail("the entity is no CSG combine and has no MeshRenderer with a mesh asset");
    }
    return hand_over(s, a, std::move(ask));
}

constexpr CommandParam kBlenderOpen[] = {{"id", "string", "local id of a CSG combine or brush (baked first, csg.bake) or of an entity whose MeshRenderer model opens (default: the primary selection)", false},
                                         {"path", "string", "a model below assets/ (.fbx, .glb, .gltf, .obj) that opens instead of an entity's (default: the Project window's selected model when no entity is selected)", false},
                                         {"launch", "bool", "start Blender (default true); false only writes the exchange folder, a running Blender picks up its new revision", false},
                                         {"blender", "string", "the Blender executable (default: JAGE_BLENDER, the PATH, then the standard install: /Applications/Blender.app and ~/Applications on macOS, Program Files/Blender Foundation on Windows); refused through MCP, which starts that Blender only", false}};
}  // namespace

std::vector<std::string> blender_install_roots() {
    std::vector<std::string> roots;
    const auto add = [&roots](std::string r) {
        std::replace(r.begin(), r.end(), '\\', '/');
        if (!r.empty() && std::find(roots.begin(), roots.end(), r) == roots.end()) roots.push_back(std::move(r));
    };
#if defined(__APPLE__)
    add("/Applications");
    if (const std::string home = env_or_empty("HOME"); !home.empty()) add(platform::join(home, "Applications"));
#elif defined(_WIN32)
    if (const std::string pf = env_or_empty("ProgramFiles"); !pf.empty()) add(pf + "/Blender Foundation");
    add("C:/Program Files/Blender Foundation");
#else
    add("/opt");
    add("/snap/bin");
#endif
    return roots;
}

std::string find_blender(std::string_view explicit_path, std::span<const std::string> install_roots) {
    if (!explicit_path.empty()) return platform::exists(explicit_path) ? std::string(explicit_path) : std::string();
    const platform::EngineRootAccess look(platform::EngineRoot::Toolchain, platform::EveryFolder{});  // the user's own program: JAGE_BLENDER, PATH and the install folders
    if (const std::string env = env_or_empty("JAGE_BLENDER"); !env.empty() && platform::exists(env)) return env;
    if (const std::string path = env_or_empty("PATH"); !path.empty()) {
        std::string_view rest(path);
#if defined(_WIN32)
        const char sep = ';';
        const char* exe = "blender.exe";
#else
        const char sep = ':';
        const char* exe = "blender";
#endif
        while (!rest.empty()) {
            const std::size_t at = rest.find(sep);
            const std::string dir(rest.substr(0, at));
            // a relative entry ('.', bin) would start a project's own file named blender
            const bool absolute = !dir.empty() && (dir.front() == '/' || (dir.size() > 2 && dir[1] == ':' && (dir[2] == '/' || dir[2] == '\\')));
            if (absolute && platform::exists(platform::join(dir, exe))) return platform::join(dir, exe);
            rest = at == std::string_view::npos ? std::string_view() : rest.substr(at + 1);
        }
    }
    for (const std::string& root : install_roots) {
        std::vector<platform::FileInfo> entries;
        if (!platform::list_directory(root, entries)) continue;
        std::string best, best_name;
        for (const platform::FileInfo& f : entries) {
            if (!blender_named(f.name)) continue;
            if (std::string exe = install_executable(root, f); !exe.empty() && (best.empty() || newer_install(f.name, best_name))) { best = std::move(exe); best_name = f.name; }
        }
        if (!best.empty()) return best;
    }
    return {};
}

void link_blender_commands() noexcept {}

namespace {
// Open in Blender on a renderer whose mesh is a model of the project
bool renderer_action(Session& s, std::string_view entity, const Value& renderer, Value& out) {
    const Value* mesh = renderer.find("mesh");
    const auto manifest = s.assets() != nullptr ? s.assets()->manifest_snapshot() : nullptr;
    if (manifest == nullptr || mesh == nullptr || mesh->type() != core::json::Type::String) return false;
    const assets::ManifestEntry* entry = model_entry(*manifest, assets::AssetId::parse(mesh->as_string()));
    if (entry == nullptr || s.assets()->package_asset(entry->path) || entry->path.ends_with(".vox")) return false;
    // an instance's renderer stands in its prefab, where the command's entity lookup finds none: the model goes by its path
    const OpenDocument* d = s.active();
    const scene::Entity* own = d != nullptr ? d->doc->find(scene::LocalId::parse(entity)) : nullptr;
    const Value* held = nullptr;
    if (own != nullptr) if (const auto it = own->components.find("MeshRenderer"); it != own->components.end()) held = it->second.find("mesh");
    out = held != nullptr ? Value(Object{{"id", Value(std::string(entity))}}) : Value(Object{{"path", Value(entry->path)}});
    return true;
}
}  // namespace

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("blender.open", "Open in Blender", "Assets", "", "writes the entity's or the model asset's model into the project's Blender exchange folder (.jage/blender/<asset id>) and opens it in a detached Blender through the JAGE Bridge add-on; the add-on's Send back to JAGE writes the same asset, so its id and every reference stay", kBlenderOpen, &blender_open, true, false, false, None);
JAGE_EDITOR_INSPECTOR_ACTION("MeshRenderer", "blender-open", "Open in Blender", "blender.open", &renderer_action);
