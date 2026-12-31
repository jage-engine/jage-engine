// One impostor for a whole tree: impostor.switch on a model, a folder of models, a prefab or an entity, and impostor.preview (manual 15).
#include <algorithm>
#include <array>
#include <cstdio>
#include <iterator>
#include <memory>
#include <numeric>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

#include "asset_file_steps.hpp"
#include "impostor_switch.hpp"
#include "model_tree.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/command.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/group_impostor.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/project.hpp"
#include "jage/ui/document.hpp"

namespace jage::editor {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
using file_steps::Done;

struct Ask { bool on = true; std::optional<float> screen_fraction; };

// A project's prefabs as their files hold them, each read once; the open ones as they stand. One thread at a time.
class PrefabFiles {
public:
    explicit PrefabFiles(Session& s) : root_(s.resolved_root()) {
        for (const std::unique_ptr<OpenDocument>& d : s.documents()) {
            const scene::DocumentEntry* entry = s.project()->document(d->name);
            if (d->doc->is_prefab() && entry != nullptr) docs_[entry->path] = std::make_unique<scene::Document>(clone_document(*d->doc));
        }
    }
    const scene::Document* get(std::string_view path) {
        const auto [it, first] = docs_.try_emplace(std::string(path));
        if (first) it->second = read(path);
        return it->second.get();
    }
    std::unique_ptr<scene::Document> read(std::string_view path) const {
        auto doc = std::make_unique<scene::Document>();
        std::vector<scene::Issue> issues;
        if (root_ == nullptr || !doc->load(root_, path, issues)) doc.reset();
        return doc;
    }
    [[nodiscard]] scene::PrefabLoader loader() { return [this](std::string_view path) { return get(path); }; }
    [[nodiscard]] const platform::ResolvedRoot& root() const { return *root_; }

private:
    std::shared_ptr<const platform::ResolvedRoot> root_;
    std::map<std::string, std::unique_ptr<scene::Document>, std::less<>> docs_;
};

// What the switch did to one prefab or entity.
struct Switched {
    PrefabFileChange change;
    renderer::ImpostorSwitch made;
};
Value switched_json(const renderer::ImpostorSwitch& made) {
    Array groups, stays;
    for (const renderer::ImpostorSwitch::Group& g : made.groups)
        groups.emplace_back(Value(Object{{"id", Value(g.entity.str())}, {"entity", Value(g.name)}, {"level", Value(static_cast<std::int64_t>(g.level))}, {"levels", Value(static_cast<std::int64_t>(g.levels))},
                                         {"parts", Value(static_cast<std::int64_t>(g.parts))}, {"made", Value(g.made)}}));
    for (const renderer::ImpostorSwitch::Stay& x : made.stays) stays.emplace_back(Value(Object{{"entity", Value(x.entity)}, {"what", Value(x.what)}}));
    return Value(Object{{"changed", Value(!made.commands.empty())}, {"groups", Value(std::move(groups))}, {"stays", Value(std::move(stays))}});
}
Value prefab_json(const Switched& p) {
    Value v = switched_json(p.made);
    v.set("path", Value(p.change.path));
    return v;
}

// Any thread: a prefab's file changes for the switch; its entities stay the same.
bool switch_prefab_document(PrefabFiles& files, const Ask& ask, const renderer::MeshBox& box, Switched& out, std::string& why) {
    const std::unique_ptr<scene::Document> before = files.read(out.change.path);
    if (before == nullptr || before->roots().empty()) { why = "prefab " + out.change.path + " does not load"; return false; }
    if (!renderer::switch_impostor(*before, before->roots().front(), ask.on, ask.screen_fraction, files.loader(), box, out.made, why)) return false;
    if (out.made.commands.empty()) return true;
    scene::Document after = clone_document(*before);
    for (const scene::Command& c : out.made.commands) if (const scene::Result r = scene::apply(after, c); !r.ok) { why = r.reason; return false; }
    return prefab_file_change(files.root(), *before, after, out.change, why);
}

// ---- models ----

struct ModelAsk {
    assets::AssetId id;
    std::string path;
    Value settings;  // the entry's own
    std::vector<std::uint64_t> meshes;
};
struct ModelSetting {
    assets::AssetId id;
    std::optional<Value> before, after;  // the entry's "impostor"
};
// The import setting of the models in the manifest, with the prefab files of one step; their sources and imports stay.
class ModelSettings final : public FileParticipant {
public:
    ModelSettings(Session& s, std::vector<ModelSetting> models) : s_(s), models_(std::move(models)) {}
    std::optional<FileProblem> refuse(bool) const override { return s_.assets() == nullptr ? std::optional<FileProblem>({"assets", "no asset database is open", false}) : std::nullopt; }
    bool turn_beside(bool forward, std::string& error) override {
        set(forward);
        if (settle_files(s_, true, error)) return true;
        set(!forward);
        return false;
    }
    bool turn(bool, OnChange, std::string&) override { s_.touch("assets"); return true; }

private:
    void set(bool forward) {
        const auto hold = s_.asset_lock();
        const auto manifest = s_.assets()->manifest_snapshot();
        for (const ModelSetting& m : models_) {
            const assets::ManifestEntry* e = manifest->find(m.id);
            if (e == nullptr) continue;
            Value now = e->settings.type() == Type::Object ? e->settings : Value(Object{});
            if (const std::optional<Value>& to = forward ? m.after : m.before; to) now.set("impostor", *to);
            else (void)now.erase("impostor");
            (void)s_.assets()->set_entry_settings(m.id, std::move(now));
        }
    }
    Session& s_;
    std::vector<ModelSetting> models_;
};

struct ModelsFound {
    std::vector<ModelSetting> settings;
    std::vector<Switched> prefabs;
    std::vector<std::pair<std::string, std::string>> skipped;
};
// The one model of the asked ones all meshes of a prefab come from; a prefab with others inside, or with another mesh, is made from none.
const ModelAsk* model_of(const scene::Document& doc, const std::unordered_map<std::uint64_t, const ModelAsk*>& by_mesh) {
    const ModelAsk* one = nullptr;
    for (const scene::LocalId id : doc.all()) {
        const scene::Entity& e = *doc.find(id);
        if (e.prefab != nullptr) return nullptr;
        const auto mr = e.components.find("MeshRenderer");
        const Value* mesh = mr != e.components.end() ? mr->second.find("mesh") : nullptr;
        if (mesh == nullptr || mesh->type() != Type::String || mesh->as_string().empty()) continue;
        const auto it = by_mesh.find(assets::AssetId::parse(mesh->as_string()).value);
        if (it == by_mesh.end() || (one != nullptr && one != it->second)) return nullptr;
        one = it->second;
    }
    return one;
}
// Beside the frame: the settings to change and the prefabs made from the models.
void look_at_models(core::Work& work, assets::Database& db, PrefabFiles& files, const std::vector<ModelAsk>& models, const std::vector<std::pair<std::string, std::string>>& prefabs, const Ask& ask, ModelsFound& out) {
    std::unordered_map<std::uint64_t, const ModelAsk*> by_mesh;
    for (const ModelAsk& m : models) {
        for (const std::uint64_t id : m.meshes) by_mesh.emplace(id, &m);
        // the entry says only what differs from its folder's default
        assets::ModelImportSettings folder;
        std::string error;
        const bool by_folder = assets::resolve_model_import_settings(db.assets_dir(), m.path, nullptr, folder, nullptr, error) && folder.impostor == assets::ModelImpostorMode::Whole;
        ModelSetting x{m.id, std::nullopt, std::nullopt};
        if (const Value* now = m.settings.find("impostor"); now != nullptr) x.before = *now;
        if (ask.on != by_folder) x.after = Value(ask.on ? "whole" : "off");
        if (x.before.has_value() != x.after.has_value() || (x.before && core::json::write_line(*x.before) != core::json::write_line(*x.after))) out.settings.push_back(std::move(x));
    }
    const renderer::MeshBox box = renderer::database_mesh_boxes(db);
    for (std::size_t i = 0; i < prefabs.size() && !work.cancelled(); ++i) {
        work.step("prefabs", i, prefabs.size());
        const std::unique_ptr<scene::Document> doc = files.read(prefabs[i].second);
        if (doc == nullptr || model_of(*doc, by_mesh) == nullptr) continue;
        Switched p;
        p.change.name = prefabs[i].first;
        p.change.path = prefabs[i].second;
        if (std::string why; !switch_prefab_document(files, ask, box, p, why)) out.skipped.emplace_back(p.change.path, why);
        else out.prefabs.push_back(std::move(p));
    }
}

void switch_models(Session& s, const std::string& path, const Ask& ask, Done done) {
    const auto models = std::make_shared<std::vector<ModelAsk>>();
    std::string packaged;
    {
        const auto hold = s.asset_lock();
        const auto manifest = s.assets()->manifest_snapshot();
        for (const assets::AssetRecord& r : s.assets()->records()) {
            const bool below = path.empty() || path == "." || (r.path.size() > path.size() && r.path.starts_with(path) && r.path[path.size()] == '/');
            if (r.kind != assets::Kind::Model || (r.path != path && !below)) continue;
            if (s.assets()->package_asset(r.path)) { packaged = r.path; continue; }
            const assets::ManifestEntry* e = manifest->find(r.id);
            if (e == nullptr) continue;
            ModelAsk m{r.id, r.path, e->settings.type() == Type::Object ? e->settings : Value(Object{}), {r.id.value}};
            for (const assets::SubAsset& sub : r.subassets) if (sub.name.starts_with("mesh:")) m.meshes.push_back(sub.id.value);
            models->push_back(std::move(m));
        }
    }
    if (models->empty()) {
        done(s, CommandResult::fail(packaged.empty() ? "no model and no folder with one at assets/" + path + ", and no prefab of that name" : "assets/" + packaged + " belongs to a package and is read-only"));
        return;
    }
    std::vector<std::pair<std::string, std::string>> prefabs;
    for (const scene::DocumentEntry& e : s.project()->documents()) if (e.kind == "prefab") prefabs.emplace_back(e.name, e.path);
    const auto found = std::make_shared<ModelsFound>();
    const auto files = std::make_shared<PrefabFiles>(s);
    const std::string title = models->size() == 1 ? (ask.on ? "One impostor for " : "No impostor for ") + models->front().path : (ask.on ? "One impostor each for " : "No impostor for ") + std::to_string(models->size()) + " models";
    std::string error;
    const auto look = [db = s.assets(), models, prefabs = std::move(prefabs), files, found, ask](core::Work& work) { look_at_models(work, *db, *files, *models, prefabs, ask, *found); };
    const auto then = [found, models, ask, title, done](Session& in, bool cancelled) {
        if (cancelled) { done(in, CommandResult::fail("cancelled, nothing was changed")); return; }
        Array changed, skipped, names;
        FilePlan plan(title);
        bool any = !found->settings.empty();
        for (Switched& p : found->prefabs) {
            changed.emplace_back(prefab_json(p));
            any = any || !p.change.roots.empty();
            plan_prefab_change(in, plan, std::move(p.change));
        }
        for (const auto& [file, why] : found->skipped) skipped.emplace_back(Value(Object{{"path", Value(file)}, {"why", Value(why)}}));
        for (const ModelAsk& m : *models) names.emplace_back(m.path);
        Object out{{"on", Value(ask.on)}, {"models", Value(std::move(names))}, {"prefabs", Value(std::move(changed))}, {"skipped", Value(std::move(skipped))}, {"changed", Value(any)}};
        if (!any) { done(in, CommandResult::success(Value(std::move(out)))); return; }
        if (!found->settings.empty()) plan.with(std::make_shared<ModelSettings>(in, std::move(found->settings)));
        file_steps::run_plan(in, std::move(plan), std::move(out), done);
    };
    if (!s.look_beside_frame(title, look, then, error)) done(s, CommandResult::fail(error));
}

// ---- a prefab, an entity ----

void switch_prefab(Session& s, const scene::DocumentEntry& entry, const Ask& ask, Done done) {
    const auto p = std::make_shared<Switched>();
    p->change.name = entry.name;
    p->change.path = entry.path;
    const auto files = std::make_shared<PrefabFiles>(s);
    const auto why = std::make_shared<std::string>();
    const std::string title = (ask.on ? "One impostor for " : "No impostor for ") + entry.path;
    std::string error;
    const auto look = [db = s.assets(), files, p, ask, why](core::Work&) { if (!switch_prefab_document(*files, ask, renderer::database_mesh_boxes(*db), *p, *why) && why->empty()) *why = "the prefab does not load"; };
    const auto then = [p, why, title, ask, done](Session& in, bool cancelled) {
        if (cancelled || !why->empty()) { done(in, CommandResult::fail(cancelled ? std::string("cancelled, nothing was changed") : *why)); return; }
        Value answer = prefab_json(*p);
        answer.set("on", Value(ask.on));
        if (p->change.roots.empty()) { done(in, CommandResult::success(std::move(answer))); return; }
        FilePlan plan(title);
        plan_prefab_change(in, plan, std::move(p->change));
        file_steps::run_plan(in, std::move(plan), answer.as_object(), done);
    };
    if (!s.look_beside_frame(title, look, then, error)) done(s, CommandResult::fail(error));
}

void switch_entity(Session& s, scene::LocalId id, const Ask& ask, Done done) {
    OpenDocument* d = s.active();
    const scene::Entity* e = d != nullptr ? d->doc->find(id) : nullptr;
    if (e == nullptr) { done(s, CommandResult::fail("no entity: pass path=<a model, a folder or a prefab>, id=<entity>, or select one")); return; }
    const auto tree = std::make_shared<scene::Document>();
    std::vector<scene::Issue> issues;
    if (!tree->entity_from_json(d->doc->entity_json(id), {}, "impostor", issues)) { done(s, CommandResult::fail(issues.empty() ? std::string("the entity does not read") : issues.front().text())); return; }
    if (const scene::LocalId next = d->doc->next_id(); next.value > 1) tree->reserve_id(scene::LocalId{next.value - 1});
    const auto files = std::make_shared<PrefabFiles>(s);
    const auto made = std::make_shared<renderer::ImpostorSwitch>();
    const auto why = std::make_shared<std::string>();
    const std::string title = (ask.on ? "One impostor for " : "No impostor for ") + e->name;
    std::string error;
    const auto look = [db = s.assets(), tree, files, made, ask, why](core::Work&) {
        if (!renderer::switch_impostor(*tree, tree->roots().front(), ask.on, ask.screen_fraction, files->loader(), renderer::database_mesh_boxes(*db), *made, *why) && why->empty()) *why = "the tree does not read";
    };
    const auto then = [made, why, ask, done, name = d->name, revision = d->revision](Session& in, bool cancelled) {
        if (cancelled || !why->empty()) { done(in, CommandResult::fail(cancelled ? std::string("cancelled, nothing was changed") : *why)); return; }
        if (const OpenDocument* now = in.active(); now == nullptr || now->name != name || now->revision != revision) { done(in, CommandResult::fail(name + " changed meanwhile, nothing was switched: do it again")); return; }
        if (!made->commands.empty()) if (const scene::Result r = in.apply(scene::cmd_batch(made->commands)); !r.ok) { done(in, CommandResult::fail(r.reason)); return; }
        Value answer = switched_json(*made);
        answer.set("on", Value(ask.on));
        done(in, CommandResult::success(std::move(answer)));
    };
    if (!s.look_beside_frame(title, look, then, error)) done(s, CommandResult::fail(error));
}

const scene::DocumentEntry* prefab_at(Session& s, const std::string& path) {
    for (const scene::DocumentEntry* e : {s.project()->document_by_path(path), s.project()->document(path)}) if (e != nullptr && e->kind == "prefab") return e;
    return nullptr;
}

}  // namespace

CommandResult switch_impostors(Session& s, const ImpostorPlace& place, bool on, std::optional<float> screen_fraction) {
    if (s.playing()) return CommandResult::fail("impostor.switch refuses while in play mode: stop play mode first");
    if (!s.has_project() || s.assets() == nullptr) return CommandResult::fail("no asset database: open a project first");
    if (!s.assets()->hold_owner()) return CommandResult::fail("another editor has this project open: do it there, or close it first");
    const Ask ask{on, screen_fraction};
    const auto end = std::make_shared<std::optional<CommandResult>>();
    CommandResult r = file_steps::answer_of(on ? "One Impostor for the Tree" : "No Impostor for the Tree", [&](Done done) {
        Done heard = [end, done = std::move(done)](Session& in, const CommandResult& made) { *end = made; done(in, made); };
        if (place.path.empty()) switch_entity(s, place.entity, ask, std::move(heard));
        else if (const scene::DocumentEntry* prefab = prefab_at(s, place.path); prefab != nullptr) switch_prefab(s, *prefab, ask, std::move(heard));
        else switch_models(s, place.path, ask, std::move(heard));
    });
    if (!end->has_value()) r.later = [end](Session&, CommandResult& out) { if (!end->has_value()) return false; out = **end; return true; };
    return r;
}

bool wants_whole_impostor(assets::Database& db, const assets::AssetRecord& model) {
    const auto manifest = db.manifest_snapshot();
    const assets::ManifestEntry* e = manifest->find(model.id);
    assets::ModelImportSettings settings;
    std::string error;
    return assets::resolve_model_import_settings(db.assets_dir(), model.path, e != nullptr ? &e->settings : nullptr, settings, nullptr, error) && settings.impostor == assets::ModelImpostorMode::Whole;
}

namespace {
// The entities of `tree` take their components from the document's.
void take_components(Value& tree, const scene::Document& from) {
    const Value* id = tree.find("id");
    const scene::Entity* e = id != nullptr ? from.find(scene::LocalId::parse(id->as_string())) : nullptr;
    if (e == nullptr) return;
    Object components;
    for (const auto& [type, value] : e->components) components.emplace_back(type, value);
    tree.set("components", Value(std::move(components)));
    const Value* kids = tree.find("children");
    if (kids == nullptr || kids->type() != Type::Array) return;
    Array children = kids->as_array();
    for (Value& c : children) take_components(c, from);
    tree.set("children", Value(std::move(children)));
}
}  // namespace

bool give_whole_impostor(const assets::AssetRecord& record, const assets::Model& model, Value& tree, std::string& why) {
    scene::Document doc;
    std::vector<scene::Issue> issues;
    if (!doc.entity_from_json(tree, {}, "impostor", issues)) { why = issues.empty() ? std::string("the tree does not read") : issues.front().text(); return false; }
    const renderer::MeshBox box = [&](std::uint64_t mesh, schema::Vec3& lo, schema::Vec3& hi) {
        bool read = false;
        for (const assets::SubAsset& sub : record.subassets) {
            if (sub.id.value != mesh || !sub.name.starts_with("mesh:")) continue;
            for (const assets::MeshData& md : model.meshes) {
                if (sub.name.compare(5, std::string::npos, md.name) != 0) continue;
                for (const assets::MeshPrimitive& p : md.primitives) for (const assets::Vec3& v : p.positions) {
                    if (!read) { lo = hi = {v.x, v.y, v.z}; read = true; continue; }
                    lo = {std::min(lo.x, v.x), std::min(lo.y, v.y), std::min(lo.z, v.z)};
                    hi = {std::max(hi.x, v.x), std::max(hi.y, v.y), std::max(hi.z, v.z)};
                }
                return read;
            }
        }
        return read;
    };
    renderer::ImpostorSwitch made;
    if (!renderer::switch_impostor(doc, doc.roots().front(), true, std::nullopt, [](std::string_view) { return static_cast<const scene::Document*>(nullptr); }, box, made, why)) return false;
    for (const scene::Command& c : made.commands) if (const scene::Result r = scene::apply(doc, c); !r.ok) { why = r.reason; return false; }
    take_components(tree, doc);
    return true;
}

// ---- the preview ----

ImpostorPreviews& impostor_previews(Session& s) {
    std::unique_ptr<CommandState>& state = s.command_state("impostor.preview");
    if (state == nullptr) state = std::make_unique<ImpostorPreviews>();
    auto& all = static_cast<ImpostorPreviews&>(*state);
    if (all.project != s.project_revision()) { all.by_place.clear(); all.busy.clear(); all.next.reset(); all.project = s.project_revision(); }
    return all;
}

std::string impostor_place_key(Session& s, const ImpostorPlace& place) {
    if (!place.path.empty()) return place.path;
    return s.active() != nullptr ? s.active()->name + "#" + place.entity.str() : std::string();
}

namespace {

// Where a preview's tree comes from: read on this thread already, or on the one that writes it.
using TreeSource = std::function<bool(Value& tree, std::string& error)>;

// An entity without its place in the scene, which the picture does not show.
Value tree_of(const scene::Document& doc, scene::LocalId id) {
    Value tree = doc.entity_json(id);
    if (const Value* c = tree.find("components"); c != nullptr && c->type() == Type::Object) {
        Value components = *c;
        for (const char* type : {"Transform", "AffineTransform", "Enabled"}) (void)components.erase(type);
        tree.set("components", std::move(components));
    }
    return tree;
}

// The tree of a place and what its picture depends on; false: there is nothing to draw.
bool tree_source(Session& s, const ImpostorPlace& place, TreeSource& tree, std::uint64_t& stamp, std::string& error) {
    stamp = s.asset_change_serial();
    const auto of_document = [&](const scene::Document& doc, scene::LocalId id) {
        Value v = tree_of(doc, id);
        const std::string text = core::json::write_line(v);
        stamp = core::xxh64(text.data(), text.size(), stamp);
        tree = [v = std::move(v)](Value& out, std::string&) { out = v; return true; };
        return true;
    };
    if (place.path.empty()) {
        if (s.active() == nullptr || s.active()->doc->find(place.entity) == nullptr) { error = "no entity: pass path=<a model or a prefab>, id=<entity>, or select one"; return false; }
        return of_document(*s.active()->doc, place.entity);
    }
    if (const scene::DocumentEntry* entry = prefab_at(s, place.path); entry != nullptr) {
        if (const OpenDocument* open = s.document(entry->name); open != nullptr && !open->doc->roots().empty()) return of_document(*open->doc, open->doc->roots().front());
        stamp = core::hash_combine(stamp, s.prefab_revision());
        tree = [root = s.resolved_root(), path = entry->path](Value& out, std::string& why) {
            scene::Document doc;
            std::vector<scene::Issue> issues;
            if (root == nullptr || !doc.load(root, path, issues) || doc.roots().empty()) { why = "prefab " + path + " does not load"; return false; }
            out = tree_of(doc, doc.roots().front());
            return true;
        };
        return true;
    }
    const auto record = s.assets()->find_path(place.path);
    if (record == nullptr || record->kind != assets::Kind::Model) { error = place.path + " is no model and no prefab"; return false; }
    tree = [record](Value& out, std::string& why) {
        assets::Model model;
        std::vector<std::string> warnings;
        if (!read_imported_model(*record, model, why)) return false;
        std::vector<std::uint32_t> ids(model.nodes.size() + 1);
        std::iota(ids.begin(), ids.end(), 1u);
        out = model_tree(*record, model, ids, std::string(platform::file_name(record->path)), warnings);
        out.set("components", Value(Object{}));
        return true;
    };
    return true;
}

struct Drawn { std::string error, png; assets::Image picture; Value report; };
struct PreviewFiles { std::string tree, png, report; };
bool preview_files(Session& s, std::uint64_t revision, PreviewFiles& f, std::string& error) {
    const std::string base = "impostors/preview/" + std::to_string(revision);
    return s.cache_file(base + ".tree.json", f.tree, error) && s.cache_file(base + ".png", f.png, error) && s.cache_file(base + ".json", f.report, error);
}
void read_drawn(const PreviewFiles& f, Drawn& out) {
    std::string text;
    core::json::ParseError at;
    std::vector<std::uint8_t> bytes;
    if (!platform::read_text(f.report, text) || !core::json::parse(text, out.report, at) || !platform::read_file(f.png, bytes) || !assets::decode_image_rgba8(bytes, out.picture, out.error)) {
        if (out.error.empty()) out.error = "the preview wrote no picture";
        return;
    }
    out.png = f.png;
}
std::vector<std::string> preview_args(Session& s, const PreviewFiles& f, std::optional<float> screen_fraction) {
    std::vector<std::string> args{"preview", std::string(s.project_folder()), f.tree, "--out", f.png, "--report", f.report};
    if (screen_fraction) { args.emplace_back("--screen-fraction"); args.push_back(core::json::shortest_number(static_cast<double>(*screen_fraction))); }
    return args;
}
Value preview_json(const ImpostorPreviews::One& one) {
    Value v = one.report.type() == Type::Object ? one.report : Value(Object{});
    v.set("picture", Value(one.file));
    return v;
}

void preview_ended(Session& s, const std::string& key, Drawn drawn) {
    ImpostorPreviews& all = impostor_previews(s);
    all.busy.clear();
    if (const auto it = all.by_place.find(key); it != all.by_place.end()) {
        ImpostorPreviews::One& one = it->second;
        one.running = false;
        one.error = std::move(drawn.error);
        if (one.error.empty()) {
            if (!one.file.empty() && one.file != drawn.png) (void)platform::remove_file(one.file);
            one.file = std::move(drawn.png);
            one.picture = std::move(drawn.picture);
            one.report = std::move(drawn.report);
        }
        one.revision = ++all.revisions;
    }
    s.touch("inspector");
    s.touch("assets");
    if (all.next) { const auto run = std::move(*all.next); all.next.reset(); run(s); }
}

// One at a time: a child draws beside the frame, and of those asked for meanwhile the newest is next.
void draw_beside(Session& s, const std::string& key, TreeSource tree, std::optional<float> screen_fraction) {
    ImpostorPreviews& all = impostor_previews(s);
    if (!all.busy.empty()) {
        all.next = [key, tree = std::move(tree), screen_fraction](Session& in) { draw_beside(in, key, tree, screen_fraction); };
        return;
    }
    all.busy = key;
    const auto drawn = std::make_shared<Drawn>();
    const auto files = std::make_shared<PreviewFiles>();
    std::string program, error;
    if (!preview_files(s, ++all.revisions, *files, error) || !s.tool_program(program, error)) {
        drawn->error = error;
        preview_ended(s, key, std::move(*drawn));
        return;
    }
    const auto write = [tree = std::move(tree), files, drawn] {
        Value v;
        if (tree(v, drawn->error) && !platform::write_text(files->tree, core::json::write(v))) drawn->error = "cannot write " + files->tree;
    };
    const auto draw = [files, drawn, key, screen_fraction, program](Session& in) {
        if (!drawn->error.empty()) { preview_ended(in, key, std::move(*drawn)); return; }
        std::vector<std::string> args{"impostor"};
        for (std::string& a : preview_args(in, *files, screen_fraction)) args.push_back(std::move(a));
        platform::OperationStop stop;
        stop.close_records = true;
        const CommandResult started = start_operation(in, platform::OperationDesc{"Preview the impostor of " + key, platform::ProgramClass::Engine, program, std::move(args), "impostor-preview"}, false, [files, drawn, key](Session& then, const platform::OperationState& o) {
            if (o.stage != platform::OperationState::Stage::Succeeded) { drawn->error = o.cancel_asked ? std::string("cancelled") : o.error; preview_ended(then, key, std::move(*drawn)); return; }
            std::string refused;
            if (!then.start_background("impostor-preview", "Read the impostor's preview", [files, drawn] { read_drawn(*files, *drawn); }, [drawn, key](Session& last) { preview_ended(last, key, std::move(*drawn)); }, refused)) {
                drawn->error = refused;
                preview_ended(then, key, std::move(*drawn));
            }
        }, stop);
        if (!started.ok) { drawn->error = started.error; preview_ended(in, key, std::move(*drawn)); }
    };
    // the child reads the manifest the editor writes beside its frames
    s.save_files(SaveRequest{}, true, [key, drawn, write, draw](Session& saved, const std::string& unsaved) {
        drawn->error = unsaved;
        if (!unsaved.empty()) impostor_previews(saved).next.reset();
        else if (saved.start_background("impostor-preview", "Write the tree of " + key, write, draw, drawn->error)) return;
        preview_ended(saved, key, std::move(*drawn));
    });
}

// Draws the place's preview when it has none of this state, or `again`.
CommandResult preview(Session& s, const ImpostorPlace& place, std::optional<float> screen_fraction, bool again) {
    TreeSource tree;
    std::uint64_t stamp = 0;
    std::string error;
    if (!s.has_project() || s.assets() == nullptr) return CommandResult::fail("no asset database: open a project first");
    if (!tree_source(s, place, tree, stamp, error)) return CommandResult::fail(error);
    if (screen_fraction) stamp = core::xxh64(&*screen_fraction, sizeof(float), stamp);
    const std::string key = impostor_place_key(s, place);
    ImpostorPreviews& all = impostor_previews(s);
    ImpostorPreviews::One& one = all.by_place[key];
    if (!again && one.stamp == stamp) return one.running ? CommandResult::success(Value(Object{{"running", Value(key)}})) : one.error.empty() ? CommandResult::success(preview_json(one)) : CommandResult::fail(one.error);
    one.stamp = stamp;
    if (s.beside_frame()) {
        one.running = true;
        draw_beside(s, key, std::move(tree), screen_fraction);
        CommandResult r = CommandResult::success(Value(Object{{"running", Value(key)}}));
        r.later = [key, stamp](Session& in, CommandResult& out) {
            ImpostorPreviews& now = impostor_previews(in);
            const auto it = now.by_place.find(key);
            if (it == now.by_place.end() || it->second.stamp != stamp) { out = CommandResult::fail("another preview of " + key + " took its place"); return true; }
            if (it->second.running) return false;
            out = it->second.error.empty() ? CommandResult::success(preview_json(it->second)) : CommandResult::fail(it->second.error);
            return true;
        };
        return r;
    }
    Drawn drawn;
    PreviewFiles files;
    Value v;
    const core::Command* cli = core::find_command("impostor");
    if (cli == nullptr) return CommandResult::fail("the impostor command is not part of this binary (the renderer registers it)");
    if (!preview_files(s, ++all.revisions, files, error) || !s.save_assets() || !tree(v, error) || !platform::write_text(files.tree, core::json::write(v)))
        return CommandResult::fail(error.empty() ? std::string("cannot write the preview's files") : error);
    const std::vector<std::string> args = preview_args(s, files, screen_fraction);
    const std::vector<std::string_view> views(args.begin(), args.end());
    if (const int code = cli->fn(views); code != 0) drawn.error = "jage impostor preview exited with " + std::to_string(code);
    else read_drawn(files, drawn);
    preview_ended(s, key, std::move(drawn));
    const ImpostorPreviews::One& made = all.by_place[key];
    return made.error.empty() ? CommandResult::success(preview_json(made)) : CommandResult::fail(made.error);
}

constexpr std::string_view kScheme = "impostor:";
std::uint64_t picture_revision(Session& s, std::string_view source, bool) {
    const auto it = impostor_previews(s).by_place.find(source.substr(kScheme.size()));
    return it != impostor_previews(s).by_place.end() ? it->second.revision : 0;
}
bool picture_pixels(Session& s, std::string_view source, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& rgba) {
    const auto it = impostor_previews(s).by_place.find(source.substr(kScheme.size()));
    if (it == impostor_previews(s).by_place.end() || it->second.picture.pixels.empty()) return false;
    width = it->second.picture.width;
    height = it->second.picture.height;
    rgba = it->second.picture.pixels;
    return true;
}

double number(const Value& v, const char* half, const char* key) {
    const Value* h = half != nullptr ? v.find(half) : &v;
    const Value* n = h != nullptr ? h->find(key) : nullptr;
    return n != nullptr && n->is_number() ? n->as_double() : 0;
}
std::string grouped(double n) {
    std::string digits = std::to_string(static_cast<std::int64_t>(n)), out;
    for (std::size_t i = 0; i < digits.size(); ++i) { if (i != 0 && (digits.size() - i) % 3 == 0) out += ','; out += digits[i]; }
    return out;
}
std::string cost(const Value& report, const char* half) {
    char mib[32];
    std::snprintf(mib, sizeof mib, "%.1f MiB", number(report, half, "bytes") / 1048576.0);
    return grouped(number(report, half, "triangles")) + " triangles, " + mib;
}

Value place_params(const ImpostorPlace& place) { return place.path.empty() ? Value(Object{{"id", Value(place.entity.str())}}) : Value(Object{{"path", Value(place.path)}}); }

}  // namespace

bool offers_impostor_switch(const scene::Document& doc, scene::LocalId root, bool& on) {
    on = renderer::impostor_switched_on(doc, root);
    return on || std::ranges::any_of(doc.subtree(root), [&](scene::LocalId id) { const scene::Entity* e = doc.find(id); return e->prefab != nullptr || e->components.contains("MeshRenderer"); });
}

void build_impostor_switch(Session& s, ui::Element& parent, const ImpostorPlace& place, bool on) {
    ui::Element& box = add_child(parent, "VisualElement", "whole-impostor", "jage-component");
    ui::Element& row = add_child(box, "VisualElement", "", "jage-row");
    ui::Element& label = add_child(row, "Label", "", "jage-grow", "One impostor for all parts");
    label.set_attribute("tooltip", "Far away one picture stands for everything below; nearer the meshes return");
    ui::Element& toggle = add_child(row, "Toggle", "whole-impostor-on", "");
    toggle.set_checked(on);
    const Value params = place_params(place);
    toggle.on_change = [&s, params](ui::Element& t) {
        Value p = params;
        p.set("on", Value(t.checked()));
        (void)s.run("impostor.switch", p);
    };
    const std::string key = impostor_place_key(s, place);
    if (on && s.beside_frame() && !s.playing()) (void)preview(s, place, std::nullopt, false);
    const ImpostorPreviews& all = impostor_previews(s);
    const auto it = all.by_place.find(key);
    const ImpostorPreviews::One* one = it != all.by_place.end() ? &it->second : nullptr;
    if (one != nullptr && !one->picture.pixels.empty()) {
        ui::Element& image = add_child(box, "Image", "impostor-preview", "jage-impostor-preview");
        image.set_attribute("src", std::string(kScheme) + key);
        char size[64];
        const std::uint32_t width = std::min(320u, one->picture.width);
        std::snprintf(size, sizeof size, "width: %upx; height: %upx;", width, width / 2);
        image.set_inline_style(size);
        char at[96];
        std::snprintf(at, sizeof at, "Meshes and impostor at %.0f m, where one takes over from the other", number(one->report, nullptr, "distance_m"));
        add_child(box, "Label", "impostor-preview-distance", "jage-dim", at);
        add_child(box, "Label", "impostor-preview-mesh", "jage-dim", "Meshes: " + cost(one->report, "mesh"));
        add_child(box, "Label", "impostor-preview-impostor", "jage-dim", "Impostor: " + cost(one->report, "impostor"));
        add_child(box, "Label", "impostor-preview-level", "jage-dim", "Made from level " + grouped(number(one->report, nullptr, "level") + 1) + " of " + grouped(number(one->report, nullptr, "levels")) + ", " + grouped(number(one->report, nullptr, "parts")) + " parts");
        if (const Value* stays = one->report.find("stays"); stays != nullptr && stays->type() == Type::Array) {
            constexpr std::size_t kNamed = 6;
            const Array& list = stays->as_array();
            for (std::size_t i = 0; i < std::min(kNamed, list.size()); ++i)
                add_child(box, "Label", "", "jage-dim", "Stays: " + list[i].find("entity")->as_string() + ", " + list[i].find("what")->as_string());
            if (list.size() > kNamed) add_child(box, "Label", "", "jage-dim", "and " + std::to_string(list.size() - kNamed) + " more that stay");
        }
    }
    if (one != nullptr && !one->error.empty()) add_child(box, "Label", "impostor-preview-error", "jage-palette-error", one->error);
    if (one != nullptr && one->running) { add_child(box, "Label", "impostor-preview-running", "jage-dim", "The preview is being drawn"); return; }
    ui::Element& draw = add_child(box, "Button", "impostor-preview-draw", "", one != nullptr && !one->picture.pixels.empty() ? "Draw the Preview Again" : "Preview the Impostor");
    draw.on_click = [&s, params](ui::Element&) { Value p = params; p.set("again", Value(true)); (void)s.run("impostor.preview", p); };
}

namespace {

bool read_place(Session& s, const CommandArgs& a, ImpostorPlace& place, std::optional<float>& screen_fraction, std::string& error) {
    const bool selected = s.active() != nullptr && s.active()->doc->find(s.primary()) != nullptr;
    place.path = a.str("path", a.get("id") == nullptr && !selected ? s.asset_selection : std::string());
    while (place.path.ends_with('/')) place.path.pop_back();
    if (place.path.starts_with("assets/")) place.path.erase(0, 7);
    if (!place.path.empty() && a.get("id") != nullptr) { error = "path and id exclude each other"; return false; }
    if (place.path.empty()) place.entity = a.str("id").empty() ? s.primary() : scene::LocalId::parse(a.str("id"));
    if (const Value* f = a.get("screen_fraction"); f != nullptr) {
        if (!f->is_number() || !(f->as_double() >= 0 && f->as_double() <= 1)) { error = "screen_fraction is a number from 0 to 1"; return false; }
        screen_fraction = static_cast<float>(f->as_double());
    }
    return true;
}
CommandResult impostor_switch(Session& s, const CommandArgs& a) {
    ImpostorPlace place;
    std::optional<float> screen_fraction;
    std::string error;
    if (!read_place(s, a, place, screen_fraction, error)) return CommandResult::fail(error);
    return switch_impostors(s, place, a.flag("on", true), screen_fraction);
}
CommandResult impostor_preview(Session& s, const CommandArgs& a) {
    ImpostorPlace place;
    std::optional<float> screen_fraction;
    std::string error;
    if (!read_place(s, a, place, screen_fraction, error)) return CommandResult::fail(error);
    return preview(s, place, screen_fraction, a.flag("again"));
}
constexpr CommandParam kWholeImpostor[] = {
    {"path", "string", "a model or a folder of models below assets/, or a prefab", false},
    {"id", "string", "an entity of the active scene or prefab instead (default: the selection's primary, else the asset selected in the Project window)", false},
    {"on", "bool", "one impostor for the whole tree (default true); false takes back what the switch added", false},
    {"screen_fraction", "number", "the tree's height over the view's below which its impostor draws, 0 to 1 (default: what is set, else 0.06)", false}};
constexpr CommandParam kPreview[] = {
    {"path", "string", "a model below assets/ or a prefab", false},
    {"id", "string", "an entity of the active scene or prefab instead (default: the selection's primary, else the asset selected in the Project window)", false},
    {"screen_fraction", "number", "the height to draw it at instead of the one that is set, 0 to 1", false},
    {"again", "bool", "draw it anew although nothing changed since the last picture", false}};
}  // namespace

void link_impostor_editor_commands() noexcept {}

}  // namespace jage::editor

JAGE_EDITOR_IMAGE_SOURCE("impostor", &jage::editor::picture_revision, &jage::editor::picture_pixels);
JAGE_EDITOR_COMMAND("impostor.switch", "One Impostor for the Tree", "Asset", "", "gives a model, a folder of models, a prefab or an entity one impostor for the whole tree, or takes it back: sets the models' import setting, changes the prefabs made from them, one undo step", jage::editor::kWholeImpostor, &jage::editor::impostor_switch, true, false, true, None);
JAGE_EDITOR_COMMAND("impostor.preview", "Preview the Impostor", "Asset", "", "draws a tree's meshes beside its impostor where one takes over from the other, with triangles and memory of both (jage impostor preview)", jage::editor::kPreview, &jage::editor::impostor_preview, true, false, false, None);
