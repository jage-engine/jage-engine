// Project window asset creation: material.new, volume.new, audio.group.new and NewAssetPrompt (manual 14, "Project window").
#include "jage/editor/asset_index.hpp"
#include "jage/editor/asset_create.hpp"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "asset_file_steps.hpp"
#include "jage/assets/assets.hpp"
#include "jage/audio/audio.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/ui_authoring.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/post.hpp"
#include "jage/schema/schema.hpp"
#include "jage/ui/document.hpp"
#include <map>
#include <set>
#include "jage/editor/ide.hpp"
#include "jage/editor/templates.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/text/natural.hpp"

namespace jage::editor {
namespace {
using core::json::Object;
using core::json::Value;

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

std::string folder_arg(const CommandArgs& a, AssetCreateKind kind) {
    std::string f = text_arg(a, "folder", asset_create_default_folder(kind));
    for (char& c : f) if (c == '\\') c = '/';
    while (f.size() > 1 && f.back() == '/') f.pop_back();
    return f;
}

std::string upper_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    return out;
}

bool windows_reserved_name(std::string_view name) {
    const std::string_view head = name.substr(0, name.find('.'));
    const std::string u = upper_ascii(head);
    if (u == "CON" || u == "PRN" || u == "AUX" || u == "NUL") return true;
    if (u.size() == 4 && (u.starts_with("COM") || u.starts_with("LPT")) && u[3] >= '1' && u[3] <= '9') return true;
    return false;
}

std::string command_of(AssetCreateKind kind) noexcept {
    switch (kind) {
        case AssetCreateKind::Material: return "material.new";
        case AssetCreateKind::VolumeProfile: return "volume.new";
        case AssetCreateKind::SoundGroup: return "audio.group.new";
    }
    return "material.new";
}

std::string_view title_of(AssetCreateKind kind) noexcept {
    switch (kind) {
        case AssetCreateKind::Material: return "New Material";
        case AssetCreateKind::VolumeProfile: return "New Volume Profile";
        case AssetCreateKind::SoundGroup: return "New Sound Group";
    }
    return "New Material";
}

std::string_view log_tag_of(AssetCreateKind kind) noexcept {
    switch (kind) {
        case AssetCreateKind::Material: return "material";
        case AssetCreateKind::VolumeProfile: return "volume";
        case AssetCreateKind::SoundGroup: return "audio";
    }
    return "assets";
}

std::string name_arg(Session& s, const CommandArgs& a, AssetCreateKind kind, std::string_view folder) {
    const std::string given = text_arg(a, "name", "");
    return given.empty() ? free_asset_create_name(s, kind, folder) : given;
}

bool valid_material_shader(std::string_view shader) {
    renderer::link_material_types();
    for (const renderer::EngineShader& es : renderer::engine_shaders()) {
        if (es.kind != renderer::EngineShaderKind::Material || es.name != shader) continue;
        renderer::MaterialAsset probe;
        probe.shader = std::string(es.name);
        if (probe.family() == renderer::MaterialFamily::Skybox) return false;
        return !probe.schema_type().empty() && schema::find_type(probe.schema_type()) != nullptr;
    }
    return false;
}

// Clears the material inspector when an undo removes the material it is showing.
class MaterialCreateParticipant final : public FileParticipant {
public:
    MaterialCreateParticipant(Session& session, std::string rel) : s_(session), rel_(std::move(rel)) {}
    std::optional<FileProblem> refuse(bool) const override { return std::nullopt; }
    bool turn(bool forward, OnChange, std::string&) override {
        if (forward) return true;
        bool changed = false;
        if (s_.inspected_material == rel_) { s_.inspected_material.clear(); changed = true; }
        const std::size_t before = s_.inspected_materials.size();
        std::erase(s_.inspected_materials, rel_);
        if (s_.inspected_materials.size() != before) changed = true;
        if (changed) s_.touch("selection");
        return true;
    }

private:
    Session& s_;
    std::string rel_;
};

// The texts of the project's documents whose paths end so.
std::vector<std::pair<std::string, std::string>> asset_texts(Session& s, std::string_view ending) {
    std::vector<std::pair<std::string, std::string>> out;
    assets::Database* const db = s.assets();
    for (std::string& path : assets_ending(s, ending, {}, true)) {
        std::string full, text, refused;
        if ((db != nullptr ? db->file(path, full, refused) : assets_path(s, "path", path, full, refused)) && platform::read_text(full, text)) out.emplace_back(std::move(path), std::move(text));
    }
    return out;
}

std::string sound_group_id_collision(Session& s, std::string_view group_id, bool check_engine) {
    if (check_engine && audio::engine().running() && audio::engine().find_group(group_id) != 0)
        return "sound group id '" + std::string(group_id) + "' already exists in the audio engine";
    for (const auto& [rel, text] : asset_texts(s, ".soundgroup.json")) {
        Value doc;
        core::json::ParseError pe;
        if (!core::json::parse(text, doc, pe) || doc.type() != core::json::Type::Object) continue;
        const Value* id = doc.find("id");
        if (id != nullptr && id->type() == core::json::Type::String && id->as_string() == group_id)
            return "sound group id '" + std::string(group_id) + "' is already defined in " + rel;
    }
    return {};
}

bool audio_bus_known(Session& s, std::string_view bus) {
    if (bus.empty() || bus == "master") return true;
    if (audio::engine().running() && audio::engine().find_bus(bus) != 0xFFFFFFFFu) return true;
    for (const auto& [rel, text] : asset_texts(s, ".mixer.json")) {
        Value doc;
        core::json::ParseError pe;
        if (!core::json::parse(text, doc, pe) || doc.type() != core::json::Type::Object) continue;
        const Value* buses = doc.find("buses");
        if (buses == nullptr || buses->type() != core::json::Type::Array) continue;
        for (const Value& b : buses->as_array()) {
            const Value* id = b.find("id");
            if (id != nullptr && id->type() == core::json::Type::String && id->as_string() == bus) return true;
        }
    }
    return false;
}

// Registers a new sound group with a running audio engine and touches the Audio panel on undo/redo.
class SoundGroupCreateParticipant final : public FileParticipant {
public:
    SoundGroupCreateParticipant(Session& session, std::string rel, audio::SoundGroupDesc desc) : s_(session), rel_(std::move(rel)), desc_(std::move(desc)) {}
    std::optional<FileProblem> refuse(bool forward) const override {
        if (!forward) return std::nullopt;
        if (const std::string why = sound_group_id_collision(s_, desc_.id, !defined_by_us_); !why.empty()) return FileProblem{rel_, why, false, false};
        return std::nullopt;
    }
    bool turn(bool forward, OnChange, std::string&) override {
        if (forward && audio::engine().running()) {
            (void)audio::engine().define_group(desc_);
            defined_by_us_ = true;
        }
        s_.touch("audio");
        return true;
    }

private:
    Session& s_;
    std::string rel_;
    audio::SoundGroupDesc desc_;
    bool defined_by_us_ = false;
};

CommandResult create_file(Session& s, const CommandArgs& a, AssetCreateKind kind, const std::string& folder, const std::string& name, std::string text,
                          std::shared_ptr<FileParticipant> extra, Object fields, Object resolved) {
    if (std::string why = asset_create_error(s, kind, folder, name); !why.empty()) return CommandResult::fail(why);
    const std::string rel = asset_create_path(kind, folder, name);
    FilePlan plan(std::string(title_of(kind)) + " " + rel);
    plan.write("assets/" + rel, std::move(text));
    plan.with(scanned_state(s, plan));
    if (extra != nullptr) plan.with(std::move(extra));
    return files_first(s, a.command, a, std::move(plan), [name, rel, fields = std::move(fields), resolved = std::move(resolved)](Session& to, const scene::Result& step) {
        if (!step.ok) return CommandResult::fail(step.reason);
        const auto rec = to.assets() != nullptr ? to.assets()->find_path(rel) : nullptr;
        Object out;
        out.emplace_back("name", Value(name));
        out.emplace_back("path", Value(rel));
        out.emplace_back("id", Value(rec != nullptr ? rec->id.str() : std::string()));
        for (const auto& [k, v] : fields) out.emplace_back(k, v);
        out.emplace_back("undo", Value(true));
        CommandResult res = CommandResult::success(Value(std::move(out)));
        res.resolved = Value(resolved);
        return res;
    });
}

CommandResult material_new(Session& s, const CommandArgs& a) {
    const std::string folder = folder_arg(a, AssetCreateKind::Material);
    const std::string name = name_arg(s, a, AssetCreateKind::Material, folder);
    const std::string shader = a.str("shader", "Lit");
    if (!valid_material_shader(shader)) return CommandResult::fail("unknown material shader '" + shader + "'");
    renderer::MaterialAsset mat;
    mat.name = name;
    mat.shader = shader;
    const std::string rel = asset_create_path(AssetCreateKind::Material, folder, name);
    Object fields{{"shader", Value(shader)}};
    Object resolved{{"name", Value(name)}, {"folder", Value(folder)}, {"shader", Value(shader)}};
    return create_file(s, a, AssetCreateKind::Material, folder, name, core::json::write(mat.to_json()) + "\n",
                       std::make_shared<MaterialCreateParticipant>(s, rel), std::move(fields), std::move(resolved));
}

CommandResult volume_new(Session& s, const CommandArgs& a) {
    const std::string folder = folder_arg(a, AssetCreateKind::VolumeProfile);
    const std::string name = name_arg(s, a, AssetCreateKind::VolumeProfile, folder);
    Object doc;
    doc.emplace_back("format", Value("jage-volume-profile"));
    doc.emplace_back("version", Value(1));
    doc.emplace_back("name", Value(name));
    doc.emplace_back("effects", Value(Object{}));
    Object resolved{{"name", Value(name)}, {"folder", Value(folder)}};
    return create_file(s, a, AssetCreateKind::VolumeProfile, folder, name, core::json::write(Value(std::move(doc))) + "\n",
                       nullptr, Object{}, std::move(resolved));
}

CommandResult audio_group_new(Session& s, const CommandArgs& a) {
    const std::string folder = folder_arg(a, AssetCreateKind::SoundGroup);
    const std::string name = name_arg(s, a, AssetCreateKind::SoundGroup, folder);
    const std::string group_id = text_arg(a, "id", name);
    if (group_id.empty()) return CommandResult::fail("sound group id must not be empty");
    if (const std::string why = sound_group_id_collision(s, group_id, true); !why.empty()) return CommandResult::fail(why);
    const std::string bus = a.str("bus");
    if (!audio_bus_known(s, bus)) return CommandResult::fail("unknown audio bus '" + bus + "': define it in a .mixer.json or use master");
    audio::SoundGroupDesc g;
    g.id = group_id;
    g.params.bus = bus;
    const std::string rel = asset_create_path(AssetCreateKind::SoundGroup, folder, name);
    Object fields{{"group_id", Value(group_id)}, {"bus", Value(bus)}};
    Object resolved{{"name", Value(name)}, {"folder", Value(folder)}, {"id", Value(group_id)}, {"bus", Value(bus)}};
    return create_file(s, a, AssetCreateKind::SoundGroup, folder, name, core::json::write(audio::group_to_json(g)) + "\n",
                       std::make_shared<SoundGroupCreateParticipant>(s, rel, g), std::move(fields), std::move(resolved));
}

constexpr CommandParam kMaterialNew[] = {
    {"name", "string", "the material's base name without .material.json (default: first free Material, Material2 ...)", false},
    {"folder", "string", "folder below assets/ (default materials)", false},
    {"shader", "string", "built-in material shader (default Lit)", false},
};
constexpr CommandParam kVolumeNew[] = {
    {"name", "string", "the volume profile's base name without .volume.json (default: first free VolumeProfile, VolumeProfile2 ...)", false},
    {"folder", "string", "folder below assets/ (default volumes)", false},
};
constexpr CommandParam kAudioGroupNew[] = {
    {"name", "string", "the sound group's base name without .soundgroup.json (default: first free SoundGroup, SoundGroup2 ...)", false},
    {"folder", "string", "folder below assets/ (default audio)", false},
    {"id", "string", "the sound group id inside the document (default: name)", false},
    {"bus", "string", "bus id the group plays on (default: master)", false},
};
}  // namespace

std::string_view asset_create_default_name(AssetCreateKind kind) noexcept {
    switch (kind) {
        case AssetCreateKind::Material: return "Material";
        case AssetCreateKind::VolumeProfile: return "VolumeProfile";
        case AssetCreateKind::SoundGroup: return "SoundGroup";
    }
    return "Material";
}

std::string_view asset_create_default_folder(AssetCreateKind kind) noexcept {
    switch (kind) {
        case AssetCreateKind::Material: return "materials";
        case AssetCreateKind::VolumeProfile: return "volumes";
        case AssetCreateKind::SoundGroup: return "audio";
    }
    return "materials";
}

std::string_view asset_create_extension(AssetCreateKind kind) noexcept {
    switch (kind) {
        case AssetCreateKind::Material: return ".material.json";
        case AssetCreateKind::VolumeProfile: return ".volume.json";
        case AssetCreateKind::SoundGroup: return ".soundgroup.json";
    }
    return ".material.json";
}

std::string asset_create_name_error(std::string_view name) {
    if (name.empty()) return "a name is needed";
    if (name.size() > 128) return "the name is longer than 128 characters";
    if (name.front() == '.' || name.back() == '.' || name.front() == ' ' || name.back() == ' ')
        return "a name does not start or end with a dot or a space";
    for (const char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F || std::string_view("/\\:*?\"<>|").find(c) != std::string_view::npos)
            return "a name holds none of / \\ : * ? \" < > | or control characters";
    }
    if (windows_reserved_name(name)) return "that name is reserved on Windows";
    return {};
}

std::string asset_create_path(AssetCreateKind kind, std::string_view folder, std::string_view name) {
    std::string file(name);
    file += asset_create_extension(kind);
    return folder.empty() ? file : std::string(folder) + "/" + file;
}

std::string asset_create_error(Session& s, AssetCreateKind kind, std::string_view folder, std::string_view name) {
    assets::Database* db = s.assets();
    if (db == nullptr) return "no asset database";
    if (s.playing()) return "play mode runs: stop it first";
    if (std::string err = asset_create_name_error(name); !err.empty()) return err;
    if (std::string err = ui_folder_error(folder); !err.empty()) return err;
    const std::string rel = asset_create_path(kind, folder, name);
    if (db->package_asset(rel)) return "assets/" + std::string(folder) + " belongs to a package and is read-only";
    std::string full, error;
    if (!assets::project_file(db->project(), rel, full, error)) return "assets/" + rel + " is refused: " + error;
    if (name_taken(full)) return "assets/" + rel + " exists";
    return {};
}

std::string free_asset_create_name(Session& s, AssetCreateKind kind, std::string_view folder) {
    const std::string base(asset_create_default_name(kind));
    assets::Database* db = s.assets();
    if (db == nullptr) return base;
    for (int n = 1; n < 10000; ++n) {
        const std::string cand = n == 1 ? base : base + std::to_string(n);
        std::string full, error;
        if (!assets::project_file(db->project(), asset_create_path(kind, folder, cand), full, error)) return cand;
        if (!name_taken(full)) return cand;
    }
    return base;
}

void NewAssetPrompt::open(Session& s, AssetCreateKind kind, std::string_view folder) {
    kind_ = kind;
    folder_ = folder.empty() ? std::string(asset_create_default_folder(kind)) : std::string(folder);
    name_ = free_asset_create_name(s, kind, folder_);
    refused_.clear();
    open_ = true;
}

bool NewAssetPrompt::create(Session& s, const std::function<void(const std::string&)>& created) {
    const std::string command = command_of(kind_);
    const CommandResult r = s.run(command, Value(Object{{"name", Value(name_)}, {"folder", Value(folder_)}}));
    if (!r.ok) {
        refused_ = r.error;
        s.log(core::Severity::Warning, log_tag_of(kind_), command + " refused: " + r.error);
        return false;
    }
    open_ = false;
    const Value* path = r.value.find("path");
    if (created) created(path != nullptr ? path->as_string() : std::string());
    return true;
}

void NewAssetPrompt::build(Session& s, ui::Element& parent, const std::function<void()>& changed, const std::function<void(const std::string&)>& created) {
    if (!open_) return;
    const std::string check = asset_create_error(s, kind_, folder_, name_);
    const std::string problem = !refused_.empty() ? refused_ : check;
    const std::string target = "assets/" + asset_create_path(kind_, folder_, name_);
    ui::Element& box = add_child(parent, "VisualElement", "asset-prompt", "jage-component");
    add_child(box, "Label", "", "jage-title", title_of(kind_));
    ui::Element& row = add_child(box, "VisualElement", "", "jage-row");
    add_child(row, "Label", "", "", "Name");
    ui::Element& field = add_child(row, "TextField", "asset-name", "jage-grow", name_);
    field.set_attribute("tooltip", "Base name of the asset file");
    field.on_text_changed = [this, changed](ui::Element& e) { name_ = e.text(); refused_.clear(); changed(); };
    field.on_confirm = [this, &s, changed, created](ui::Element&) { if (create(s, created)) changed(); };
    field.on_navigation = [this, changed](ui::Element&, ui::NavigationEvent& n) { if (n.kind == ui::NavigationEvent::Kind::Cancel) { n.prevented = true; close(); changed(); } };
    add_child(box, "Label", "asset-name-problem", problem.empty() ? "jage-dim" : "jage-console--error", problem.empty() ? target : problem);
    ui::Element& actions = add_child(box, "VisualElement", "", "jage-toolbar");
    ui::Element& ok = add_child(actions, "Button", "asset-create", "", "Create");
    ok.set_enabled(check.empty());
    ok.on_click = [this, &s, changed, created](ui::Element&) { if (create(s, created)) changed(); };
    ui::Element& cancel = add_child(actions, "Button", "asset-cancel", "", "Cancel");
    cancel.on_click = [this, changed](ui::Element&) { close(); changed(); };
}

JAGE_EDITOR_COMMAND("material.new", "New Material", "Asset", "", "creates a material asset (<folder>/<name>.material.json) with validated shader defaults as one undo step", kMaterialNew, &material_new, true, false, true, None);
JAGE_EDITOR_COMMAND("volume.new", "New Volume Profile", "Asset", "", "creates a post-processing volume profile asset (<folder>/<name>.volume.json) as one undo step", kVolumeNew, &volume_new, true, false, true, None);
JAGE_EDITOR_COMMAND("audio.group.new", "New Sound Group", "Audio", "", "creates a sound group asset (<folder>/<name>.soundgroup.json) as one undo step", kAudioGroupNew, &audio_group_new, true, false, true, None);


// ---- scene, prefab and script file transactions ----
namespace file_steps {
std::string below_rel(std::string_view folder, std::string_view name) {
    return folder.empty() ? std::string(name) : std::string(folder) + "/" + std::string(name);
}

std::string doc_name_error(std::string_view name) {
    if (std::string err = asset_create_name_error(name); !err.empty()) return err;
    std::string folded, why;
    if (!platform::fold_relative(name, folded, why)) return why;
    if (folded != name) return "name is not in its folded form (" + folded + ")";
    return {};
}

bool check_writable_project(const Session& s, std::string& error) {
    if (!s.has_project()) { error = "no project is open"; return false; }
    if (const std::string ro = platform::read_only_root(s.project_folder()); !ro.empty()) {
        error = "project is read-only: " + ro;
        return false;
    }
    return true;
}

bool project_doc_clash(const scene::Project& proj, std::string_view doc_name, std::string_view doc_path,
                       std::string& reason, std::string_view ignore_path) {
    const std::string name_f = text::fold_for_search(doc_name);
    const std::string path_f = text::fold_for_search(doc_path);
    const std::string ignore_f = text::fold_for_search(ignore_path);
    for (const scene::DocumentEntry& ex : proj.documents()) {
        const std::string ex_path_f = text::fold_for_search(ex.path);
        if (!ignore_f.empty() && ex_path_f == ignore_f) continue;
        const std::string ex_name_f = text::fold_for_search(ex.name);
        if (ex_name_f == name_f || ex_path_f == path_f) {
            reason = "document already exists: " + ex.name;
            return true;
        }
        if (path_f.starts_with(ex_path_f + "/") || ex_path_f.starts_with(path_f + "/")) {
            reason = "folder " + std::string(doc_path) + " overlaps registered document " + ex.path;
            return true;
        }
    }
    return false;
}

namespace {
bool doc_name_exists_ci(const scene::Project& proj, std::string_view candidate, std::string_view ignore_path) {
    const std::string cf = text::fold_for_search(candidate);
    const std::string ignore_f = text::fold_for_search(ignore_path);
    for (const scene::DocumentEntry& ex : proj.documents()) {
        if (!ignore_f.empty() && text::fold_for_search(ex.path) == ignore_f) continue;
        if (text::fold_for_search(ex.name) == cf) return true;
    }
    return false;
}
}  // namespace

// Numbers duplicate document names consistently (no / separators in document keys).
std::string unique_doc_key(const scene::Project& proj, std::string_view base_name, std::string_view ignore_path) {
    std::string candidate(base_name);
    if (!doc_name_exists_ci(proj, candidate, ignore_path)) return candidate;
    for (int n = 2; n < 10000; ++n) {
        const std::string numbered = candidate + " " + std::to_string(n);
        if (!doc_name_exists_ci(proj, numbered, ignore_path)) return numbered;
    }
    return candidate;
}
}  // namespace file_steps

namespace {
using namespace file_steps;

// Normalizes a target folder for scenes or prefabs (default_root or any assets/... folder) and verifies it exists.
bool resolve_doc_folder(Session& s, std::string_view raw_folder, std::string_view default_root,
                        std::string& proj_rel_folder, std::string& full_dir, bool& under_assets, std::string& error) {
    if (!check_writable_project(s, error)) return false;
    std::string f(raw_folder);
    for (char& c : f) if (c == '\\') c = '/';
    while (!f.empty() && f.back() == '/') f.pop_back();
    const std::string def_prefix = std::string(default_root) + "/";
    if (f.empty() || f == "*" || f == "#scenes" || f == "#prefabs" || f == "#scripts") {
        f = std::string(default_root);
    } else if (f != default_root && !f.starts_with(def_prefix) && f != "assets" && !f.starts_with("assets/")) {
        f = "assets/" + f;
    }
    std::string folded, why;
    if (!platform::fold_relative(f, folded, why)) { error = "invalid folder: " + why; return false; }
    f = std::move(folded);
    const bool in_default = (f == default_root || f.starts_with(def_prefix));
    under_assets = (f == "assets" || f.starts_with("assets/"));
    if (!in_default && !under_assets) {
        error = "folder must stay inside " + std::string(default_root) + "/ or assets/: " + f;
        return false;
    }
    if (under_assets && s.assets() != nullptr) {
        const std::string sub = f.size() > 7 ? f.substr(7) : std::string();
        if (s.assets()->package_asset(below_rel(sub, "x"))) {
            error = f + " belongs to a package and is read-only";
            return false;
        }
    }
    if (!s.resolved_root()->inside(f, full_dir, error)) return false;
    if (!platform::is_directory(full_dir)) {
        error = "folder does not exist: " + f;
        return false;
    }
    proj_rel_folder = std::move(f);
    return true;
}

std::string free_doc_name(const scene::Project& proj, const std::string& folder_rel,
                          const std::string& folder_full, std::string_view base) {
    auto taken = [&](const std::string& candidate) {
        std::string ignore;
        const std::string path = below_rel(folder_rel, candidate);
        if (project_doc_clash(proj, candidate, path, ignore)) return true;
        if (name_taken(platform::join(folder_full, candidate))) return true;
        return false;
    };
    std::string cand(base);
    if (!taken(cand)) return cand;
    for (int n = 2; n < 10000; ++n) {
        cand = std::string(base) + " " + std::to_string(n);
        if (!taken(cand)) return cand;
    }
    return cand;
}

// FileParticipant that registers/removes a newly created scene or prefab in scene::Project in memory.
class CreatedDocParticipant final : public FileParticipant {
public:
    CreatedDocParticipant(Session& s, std::string name, std::string kind, std::string path)
        : s_(s), name_(std::move(name)), kind_(std::move(kind)), path_(std::move(path)) {}

    std::optional<FileProblem> refuse(bool forward) const override {
        if (!s_.has_project()) return FileProblem{path_, "no project open", false};
        if (forward && s_.project()->document(name_) != nullptr) return FileProblem{path_, "document already registered: " + name_, false};
        if (!forward) {
            if (const OpenDocument* od = s_.document(name_); od != nullptr && od->dirty) {
                return FileProblem{path_, kind_ + " " + name_ + " has unsaved edits: save or discard them first", true};
            }
        }
        return std::nullopt;
    }

    bool turn(bool forward, OnChange, std::string& error) override {
        if (!s_.has_project()) { error = "no project open"; return false; }
        if (forward) {
            if (s_.project()->document(name_) == nullptr &&
                !s_.project()->add_document(name_, kind_, false, false, &error, path_)) {
                return false;
            }
            s_.touch("project");
            if (kind_ == "prefab") s_.touch_prefabs(path_);
            return true;
        }
        if (s_.document(name_) != nullptr) s_.close_scene(name_);
        (void)s_.project()->remove_document(name_);
        s_.touch("project");
        if (kind_ == "prefab") s_.touch_prefabs(path_);
        return true;
    }

private:
    Session& s_;
    std::string name_, kind_, path_;
};

CommandResult execute_doc_plan(Session& s, const CommandArgs& a, FilePlan plan, Object out) {
    out.emplace_back("undo", Value(true));
    return files_first(s, a.command, a, std::move(plan), [out = std::move(out)](Session&, const scene::Result& r) { return r.ok ? CommandResult::success(Value(out)) : CommandResult::fail(r.reason); });
}

CommandResult asset_scene_new(Session& s, const CommandArgs& a) {
    if (s.playing()) return CommandResult::fail("asset.scene.new refuses while in play mode: stop play mode first");
    std::string proj_rel_folder, full_dir, error;
    bool under_assets = false;
    if (!resolve_doc_folder(s, a.str("folder"), "scenes", proj_rel_folder, full_dir, under_assets, error)) {
        return CommandResult::fail(error);
    }

    std::string name = a.str("name");
    if (name.empty()) {
        name = free_doc_name(*s.project(), proj_rel_folder, full_dir, "New Scene");
    } else {
        if (const std::string why = doc_name_error(name); !why.empty()) return CommandResult::fail(why);
        if (name_taken(platform::join(full_dir, name))) {
            return CommandResult::fail("scene folder already exists: " + below_rel(proj_rel_folder, name));
        }
    }

    const std::string target_path = below_rel(proj_rel_folder, name);
    const std::string doc_name = unique_doc_key(*s.project(), name);
    std::string clash_reason;
    if (project_doc_clash(*s.project(), doc_name, target_path, clash_reason)) return CommandResult::fail(clash_reason);

    scene::Document doc;
    doc.set_name(doc_name);
    doc.set_kind(scene::DocumentKind::Scene);
    const bool camera_and_light = a.get("camera_and_light") == nullptr || a.flag("camera_and_light");
    if (camera_and_light) {
        if (project_view_is_2d(s)) populate_default_2d_scene(doc);
        else populate_default_scene(doc);
    }

    FilePlan plan("New Scene " + doc_name);
    plan.make_new_folder(target_path);
    plan.write(target_path + "/" + doc.file_name(), core::json::write(doc.scene_json()) + "\n");
    for (const scene::LocalId rid : doc.roots()) {
        plan.write(target_path + "/objects/" + rid.str() + ".json", core::json::write(doc.entity_json(rid)) + "\n");
    }
    Object doc_entry;
    doc_entry.emplace_back("name", Value(doc_name));
    doc_entry.emplace_back("kind", Value("scene"));
    doc_entry.emplace_back("path", Value(target_path));
    doc_entry.emplace_back("boot", Value(false));
    doc_entry.emplace_back("persistent", Value(false));
    plan.change("project.json", {ValueChange{"/documents" + entry_part("name", doc_name), std::nullopt, Value(std::move(doc_entry))}});
    plan.with(std::make_shared<CreatedDocParticipant>(s, doc_name, "scene", target_path));
    if (under_assets) plan.with(scanned_state(s, plan));

    Object out;
    out.emplace_back("name", Value(doc_name));
    out.emplace_back("path", Value(target_path));
    out.emplace_back("folder", Value(proj_rel_folder));
    return execute_doc_plan(s, a, std::move(plan), std::move(out));
}

CommandResult prefab_new_impl(Session& s, const CommandArgs& a, bool require_variant) {
    if (s.playing()) return CommandResult::fail("prefab.new refuses while in play mode: stop play mode first");
    std::string proj_rel_folder, full_dir, error;
    bool under_assets = false;
    if (!resolve_doc_folder(s, a.str("folder"), "prefabs", proj_rel_folder, full_dir, under_assets, error)) {
        return CommandResult::fail(error);
    }

    std::string variant_of = a.str("variant_of");
    if (require_variant && variant_of.empty()) return CommandResult::fail("variant_of is required");

    std::string base_path, base_label;
    if (!variant_of.empty()) {
        const scene::DocumentEntry* base_entry = s.project()->document_by_path(variant_of);
        if (base_entry == nullptr) base_entry = s.project()->document(variant_of);
        if (base_entry == nullptr && !variant_of.starts_with("prefabs/")) {
            base_entry = s.project()->document_by_path("prefabs/" + variant_of);
        }
        if (base_entry == nullptr || base_entry->kind != "prefab") {
            return CommandResult::fail("base prefab not found: " + variant_of);
        }
        base_path = base_entry->path;
        const std::size_t slash = base_entry->name.rfind('/');
        base_label = slash == std::string::npos ? base_entry->name : base_entry->name.substr(slash + 1);
    }

    const std::string default_base = base_label.empty() ? std::string("New Prefab") : (base_label + " Variant");
    std::string name = a.str("name");
    if (name.empty()) {
        name = free_doc_name(*s.project(), proj_rel_folder, full_dir, default_base);
    } else {
        if (const std::string why = doc_name_error(name); !why.empty()) return CommandResult::fail(why);
        if (name_taken(platform::join(full_dir, name))) {
            return CommandResult::fail("prefab folder already exists: " + below_rel(proj_rel_folder, name));
        }
    }

    const std::string target_path = below_rel(proj_rel_folder, name);
    const std::string doc_name = unique_doc_key(*s.project(), name);
    std::string clash_reason;
    if (project_doc_clash(*s.project(), doc_name, target_path, clash_reason)) return CommandResult::fail(clash_reason);

    scene::Document doc;
    doc.set_name(doc_name);
    doc.set_kind(scene::DocumentKind::Prefab);
    const scene::LocalId root_id = doc.next_id();
    if (!base_path.empty()) {
        (void)scene::apply(doc, scene::cmd_instantiate_prefab(name, base_path, {}));
    } else {
        (void)scene::apply(doc, scene::cmd_create(name, {}, 0xFFFFFFFFu, root_id));
        (void)scene::apply(doc, scene::cmd_set_component(root_id, "Transform", Value(Object{
            {"position", Value(core::json::Array{Value(0.0), Value(0.0), Value(0.0)})},
            {"rotation", Value(core::json::Array{Value(0.0), Value(0.0), Value(0.0), Value(1.0)})},
            {"scale", Value(core::json::Array{Value(1.0), Value(1.0), Value(1.0)})},
        })));
    }

    FilePlan plan(base_path.empty() ? ("New Prefab " + doc_name) : ("New Prefab Variant " + doc_name));
    plan.make_new_folder(target_path);
    plan.write(target_path + "/" + doc.file_name(), core::json::write(doc.scene_json()) + "\n");
    for (const scene::LocalId rid : doc.roots()) {
        plan.write(target_path + "/objects/" + rid.str() + ".json", core::json::write(doc.entity_json(rid)) + "\n");
    }
    Object doc_entry;
    doc_entry.emplace_back("name", Value(doc_name));
    doc_entry.emplace_back("kind", Value("prefab"));
    doc_entry.emplace_back("path", Value(target_path));
    doc_entry.emplace_back("boot", Value(false));
    doc_entry.emplace_back("persistent", Value(false));
    plan.change("project.json", {ValueChange{"/documents" + entry_part("name", doc_name), std::nullopt, Value(std::move(doc_entry))}});
    plan.with(std::make_shared<CreatedDocParticipant>(s, doc_name, "prefab", target_path));
    if (under_assets) plan.with(scanned_state(s, plan));

    Object out;
    out.emplace_back("name", Value(doc_name));
    out.emplace_back("path", Value(target_path));
    out.emplace_back("folder", Value(proj_rel_folder));
    if (!base_path.empty()) out.emplace_back("variant_of", Value(base_path));
    return execute_doc_plan(s, a, std::move(plan), std::move(out));
}

CommandResult prefab_new(Session& s, const CommandArgs& a) { return prefab_new_impl(s, a, false); }
CommandResult prefab_variant_new(Session& s, const CommandArgs& a) { return prefab_new_impl(s, a, true); }

constexpr CommandParam kAssetSceneNew[] = {
    {"folder", "string", "target folder (default: scenes, or any folder below assets/)", false},
    {"name", "string", "scene name (default: New Scene, numbered when taken)", false},
    {"camera_and_light", "bool", "start with Camera and directional Sun (default: true)", false},
};
constexpr CommandParam kPrefabNew[] = {
    {"folder", "string", "target folder (default: prefabs, or any folder below assets/)", false},
    {"name", "string", "prefab name (default: New Prefab or <Base> Variant, numbered when taken)", false},
    {"variant_of", "string", "existing prefab path or name to create a prefab variant of", false},
};
constexpr CommandParam kPrefabVariantNew[] = {
    {"variant_of", "string", "existing prefab path or name to create a prefab variant of", true},
    {"folder", "string", "target folder (default: prefabs, or any folder below assets/)", false},
    {"name", "string", "variant name (default: <Base> Variant, numbered when taken)", false},
};

}  // namespace

void populate_default_scene(scene::Document& doc) {
    const scene::LocalId cam = doc.next_id();
    (void)scene::apply(doc, scene::cmd_create("Camera", {}, 0xFFFFFFFFu, cam));
    (void)scene::apply(doc, scene::cmd_set_component(cam, "Camera", Value(Object{{"fov", Value(50.0)}, {"main", Value(true)}})));
    (void)scene::apply(doc, scene::cmd_set_component(cam, "Transform", Value(Object{
        {"position", Value(core::json::Array{Value(0.0), Value(1.6), Value(6.0)})},
        {"rotation", Value(core::json::Array{Value(-0.1305262), Value(0.0), Value(0.0), Value(0.9914449)})},
    })));
    const scene::LocalId sun = doc.next_id();
    (void)scene::apply(doc, scene::cmd_create("Sun", {}, 0xFFFFFFFFu, sun));
    (void)scene::apply(doc, scene::cmd_set_component(sun, "Light", Value(Object{
        {"kind", Value("Directional")},
        {"intensity", Value(1.3 * renderer::kReferenceIlluminance)},
        {"unit", Value("Candela")},
        {"shadows", Value(true)},
        {"color", Value(core::json::Array{Value(1.0), Value(0.95), Value(0.88), Value(1.0)})},
    })));
    (void)scene::apply(doc, scene::cmd_set_component(sun, "Transform", Value(Object{
        {"position", Value(core::json::Array{Value(0.0), Value(10.0), Value(0.0)})},
        {"rotation", Value(core::json::Array{Value(-0.3535534), Value(0.3535534), Value(0.1464466), Value(0.8535534)})},
    })));
}

void populate_default_2d_scene(scene::Document& doc) {
    const scene::LocalId cam = doc.next_id();
    (void)scene::apply(doc, scene::cmd_create("Camera", {}, 0xFFFFFFFFu, cam));
    (void)scene::apply(doc, scene::cmd_set_component(cam, "Camera", Value(Object{
        {"orthographic", Value(true)},
        {"ortho_size", Value(5.0)},
        {"near_plane", Value(0.1)},
        {"far_plane", Value(100.0)},
        {"main", Value(true)},
        {"clear_flags", Value("SolidColor")},
        {"clear_color", Value(core::json::Array{Value(0.015), Value(0.026), Value(0.055), Value(1.0)})},
        {"exposure_mode", Value("Fixed")},
        {"ev100", Value(15.0)},
        {"post_processing", Value(false)},
        {"occlusion_culling", Value(false)},
    })));
    (void)scene::apply(doc, scene::cmd_set_component(cam, "Camera2D", Value(Object{
        {"reference_width", Value(640)},
        {"reference_height", Value(360)},
        {"pixels_per_unit", Value(16.0)},
        {"integer_scale", Value(true)},
        {"pixel_snap", Value(true)},
    })));
    (void)scene::apply(doc, scene::cmd_set_component(cam, "Transform", Value(Object{
        {"position", Value(core::json::Array{Value(0.0), Value(0.0), Value(10.0)})},
        {"rotation", Value(core::json::Array{Value(0.0), Value(0.0), Value(0.0), Value(1.0)})},
    })));
    (void)scene::apply(doc, scene::cmd_set_component(cam, "AudioListener", Value(Object{
        {"volume", Value(1.0)},
        {"priority", Value(0)},
    })));
}

std::string build_script_source(std::string_view kind, std::string_view name, std::string& ext, std::string& error) {
    const std::string n(name);
    if (kind == "cpp") {
        ext = ".cpp";
        return "// " + n + ": a C++ gameplay module of this project (manual chapter 22).\n"
               "#include \"jage/scripting/gameplay.hpp\"\n\n"
               "struct " + n + " { float value = 0; };\n"
               "JAGE_GAMEPLAY_COMPONENT(" + n + ", \"" + n + "\", 1) { JAGE_FIELD(value); }\n\n"
               "struct " + n + "System {\n"
               "    static void declare(jage::gameplay::SystemBuilder& b) { b.name(\"" + n + "\").write<" + n + ">(); }\n"
               "    void each(jage::gameplay::Context& ctx, jage::gameplay::Chunk& c) { for (" + n + "& v : c.get<" + n + ">()) v.value += ctx.dt(); }\n"
               "};\n\n"
               "JAGE_GAMEPLAY_MODULE(" + n + ") { game.system<" + n + "System>(); }\n";
    }
    if (kind == "cs") {
        ext = ".cs";
        return "// " + n + ": a C# script of this project on the generated JAGE Engine surface.\n"
               "// Hover a Jage type or member for its documentation; the manual: Help > Manual in the editor, chapter 22 \"C# surface\".\n"
               "using Jage;\n\n"
               "// The engine runs this system because of this line.\n"
               "[assembly: global::Jage.GameSystem(typeof(global::" + n + "System))]\n\n"
               "// the data: a component each entity can carry, one value per entity\n"
               "[Component] public partial struct " + n + " { public float value; }\n\n"
               "// the behaviour: every step, for each chunk of entities with " + n + ", on job workers\n"
               "public sealed class " + n + "System : IChunkSystem\n{\n"
               "    public void Declare(SystemBuilder b) => b.Name(\"" + n + "\").Write<" + n + ">();\n"
               "    public void Execute(ref SystemContext ctx, in Chunk chunk) { foreach (ref var v in chunk.Get<" + n + ">()) v.value += ctx.DeltaTime; }\n"
               "}\n";
    }
    if (kind == "graph") {
        ext = ".graph.json";
        return "{\n  \"format\": \"jage-graph\",\n  \"version\": 1,\n  \"name\": \"" + n + "\",\n  \"nodes\": [],\n  \"edges\": []\n}\n";
    }
    error = "unknown script kind " + std::string(kind) + " (cpp, cs, graph)";
    return {};
}

bool script_folder(std::string_view given, std::string& below_source, std::string& error) {
    std::string sub(given);
    for (char& c : sub) if (c == '\\') c = '/';
    if (sub == "source") sub.clear();
    else if (sub.starts_with("source/")) sub = sub.substr(7);
    while (!sub.empty() && sub.back() == '/') sub.pop_back();
    below_source.clear();
    if (sub.empty()) return true;
    std::string why;
    if (!platform::fold_relative(sub, below_source, why)) { error = "invalid folder: " + why; return false; }
    if (below_source == ".." || below_source.starts_with("../")) { error = "folder must stay inside source/"; return false; }
    return true;
}

std::string asset_create_refusal(const Session& s, std::string_view command) {
    if (command != "asset.folder.new" && command != "material.new" && command != "volume.new" &&
        command != "audio.group.new" && command != "asset.scene.new" && command != "prefab.new" &&
        command != "prefab.variant.new" && command != "asset.document.rename") {
        return {};
    }
    if (!s.has_project()) return "no project is open";
    if (s.playing()) return "not available in play mode";
    if (const std::string ro = platform::read_only_root(s.project_folder()); !ro.empty()) {
        return "project is read-only: " + ro;
    }
    if (command == "prefab.variant.new") {
        const scene::Project* proj = s.project();
        const bool has_prefab = proj != nullptr && std::any_of(proj->documents().begin(), proj->documents().end(),
                                                               [](const scene::DocumentEntry& d) { return d.kind == "prefab"; });
        if (!has_prefab) return "the project has no prefabs";
    }
    return {};
}

JAGE_EDITOR_COMMAND("asset.scene.new", "New Scene Asset", "Asset", "", "creates a scene document in the chosen folder in one undoable file transaction without switching the active scene", kAssetSceneNew, &asset_scene_new, true, false, true, None);
JAGE_EDITOR_COMMAND("prefab.new", "New Prefab", "Entity", "", "creates an empty prefab (or a prefab variant when variant_of is set) in one undoable file transaction", kPrefabNew, &prefab_new, true, false, true, None);
JAGE_EDITOR_COMMAND("prefab.variant.new", "New Prefab Variant", "Entity", "", "creates a prefab variant inheriting from an existing prefab in one undoable file transaction", kPrefabVariantNew, &prefab_variant_new, true, false, true, None);

}  // namespace jage::editor
