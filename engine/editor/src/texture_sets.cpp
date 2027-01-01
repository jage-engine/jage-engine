// What a texture set becomes in a project: its file, the settings of its pictures, its material and the parts that wear it. source: own, manual 14 "Texture sets on objects"
#include "jage/editor/texture_sets.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <set>
#include <utility>

#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/texture.hpp"
#include "jage/editor/asset_drop.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/gpu.hpp"

namespace jage::editor {
namespace {
using assets::NormalGreen;
using assets::TextureMap;
using assets::TextureSet;
using assets::TextureSetMap;
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr double kMostParallax = 0.08;  // Lit's range of _Parallax

std::string lowered(std::string_view text) { std::string out(text); for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32); return out; }
std::string joined(const std::string& folder, const std::string& file) { return folder.empty() ? file : folder + "/" + file; }
bool same(const Value& a, const Value& b) { return core::json::write(a) == core::json::write(b); }

// Takes the number of a UV tile off the end of a set's name: "body_1002".
std::uint32_t tile_of(std::string& name) {
    if (name.size() < 6 || name[name.size() - 5] != '_' || name[name.size() - 4] != '1') return 0;
    std::uint32_t tile = 0;
    for (const char c : name.substr(name.size() - 4)) { if (c < '0' || c > '9') return 0; tile = tile * 10 + static_cast<std::uint32_t>(c - '0'); }
    if (tile < 1001) return 0;
    name.resize(name.size() - 5);
    return tile;
}
double median(std::vector<double>& values) {
    if (values.empty()) return 0;
    const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
    std::nth_element(values.begin(), middle, values.end());
    return *middle;
}

// The manifest as the step found it, and the entries of the files it makes.
struct Entries {
    assets::Database& db;
    std::shared_ptr<const assets::Manifest> manifest;
    TextureSetStep& out;
    std::map<std::string, std::size_t> made;
    assets::AssetId id(const std::string& path) {
        if (const assets::ManifestEntry* e = manifest->find_path(path)) return e->id;
        return entry(path).id;
    }
    assets::ManifestEntry& entry(const std::string& path) {
        if (const auto at = made.find(path); at != made.end()) return out.entries[at->second];
        assets::ManifestEntry e;
        do e.id = assets::AssetId::random(); while (manifest->find(e.id) != nullptr);
        e.path = path;
        e.licence = db.licence_for(path);
        made.emplace(path, out.entries.size());
        out.entries.push_back(std::move(e));
        return out.entries.back();
    }
    void settings(const std::string& path, const std::function<void(Value&)>& change) {
        const assets::ManifestEntry* had = manifest->find_path(path);
        Value& held = had == nullptr ? entry(path).settings : settings_of(*had);
        if (held.type() != Type::Object) held = Value(Object{});
        change(held);
    }

private:
    Value& settings_of(const assets::ManifestEntry& e) {
        for (TextureSetStep::Settings& x : out.settings) if (x.id == e.id) return x.after;
        return out.settings.emplace_back(TextureSetStep::Settings{e.id, e.path, e.settings, e.settings}).after;
    }
};

// What the import has to know of a picture that the set says and its name does not. True when the colour takes an opacity it did not have.
bool set_picture(Entries& entries, const std::string& folder, const TextureSet& set, const TextureSet& before, std::vector<std::string>& notes) {
    bool cut = false;
    const auto own = [](const TextureSet& of, TextureMap map) -> const TextureSetMap* {
        for (const TextureSetMap& m : of.maps) if (m.map == map) return &m;
        return nullptr;
    };
    const TextureSetMap *opacity = own(set, TextureMap::Opacity), *had_opacity = own(before, TextureMap::Opacity);
    for (const TextureSetMap& m : set.maps) {
        const std::string path = joined(folder, m.file);
        entries.settings(path, [&](Value& v) {
            if (set.point_filter) v.set("filter_mode", Value("point")); else if (before.point_filter) (void)v.erase("filter_mode");
            const assets::TextureRole role = m.map == TextureMap::Color ? assets::TextureRole::Color : m.map == TextureMap::Normal ? assets::TextureRole::Normal : m.map == TextureMap::Emissive ? assets::TextureRole::Emissive : assets::TextureRole::Mask;
            const bool read = m.map == TextureMap::Color || m.map == TextureMap::Normal || m.map == TextureMap::Emissive || m.map == TextureMap::Packed;
            if (read && assets::texture_colour(path, assets::texture_effective_settings(&v), false).role != role) v.set("role", Value(std::string(assets::role_name(role))));
            if (m.map == TextureMap::Normal) { if (m.green == NormalGreen::Down) v.set("normal_green", Value("down")); else if (m.green == NormalGreen::Up) (void)v.erase("normal_green"); }
            if (m.map != TextureMap::Color) return;
            const std::string below(platform::parent_path(m.file)), lead = below.empty() ? std::string() : below + "/";
            if (opacity == nullptr) { if (had_opacity != nullptr) (void)v.erase("alpha_map"); return; }
            if (!opacity->file.starts_with(lead)) { notes.push_back(opacity->file + " is not below the folder of " + m.file + ": the colour cannot take its opacity from there"); return; }
            cut = cut || v.find("alpha_map") == nullptr;
            v.set("alpha_map", Value(opacity->file.substr(lead.size())));
        });
    }
    if (opacity != nullptr && own(set, TextureMap::Color) == nullptr) notes.push_back("no colour map takes the opacity of " + opacity->file);
    return cut;
}

struct Ours { std::set<std::string> here, away; };  // the ids a set puts into a material's slots: of files that are there, of files that are not

// Where the maps of a set go in Lit. `before`: the set the material was filled from. A slot with a map of somebody else's stays, and a value is
// set when the map that needs it comes, so a later change by hand stays. `cut`: the colour has an opacity since this step.
void fill_material(Entries& entries, const std::string& folder, const std::string& path, const TextureSet& set, const TextureSet& before, bool cut, renderer::MaterialAsset& m, const Ours& ours, std::vector<std::string>& notes) {
    const assets::MaskPlan plan = assets::plan_mask(set), was = assets::plan_mask(before);
    const auto own = [&](TextureMap map) { for (const TextureSetMap& x : set.maps) if (x.map == map) return entries.id(joined(folder, x.file)).str(); return std::string(); };
    // true: the slot was empty until now
    const auto put = [&](const char* slot, const std::string& id) {
        const auto at = m.textures.find(slot);
        const bool fresh = at == m.textures.end() || at->second.empty();
        if (id.empty()) { if (!fresh && ours.here.contains(at->second)) m.textures.erase(at); return false; }
        if (fresh || ours.here.contains(at->second) || ours.away.contains(at->second)) m.textures[slot] = id;
        return fresh;
    };
    const auto holds = [&](const char* slot, const std::string& id) { const auto at = m.textures.find(slot); return !id.empty() && at != m.textures.end() && at->second == id; };
    const std::string mask = !plan.any() ? std::string() : plan.ready ? entries.id(joined(folder, set.maps[*plan.ready].file)).str() : entries.id(path).str();
    const bool coloured = put("_BaseMap", own(TextureMap::Color));
    (void)put("_BumpMap", own(TextureMap::Normal));
    const bool masked = put("_MetallicGlossMap", mask);
    const auto came = [&](std::size_t channel) { return holds("_MetallicGlossMap", mask) && plan.channels[channel].given && (masked || !was.channels[channel].given); };
    if (came(3)) m.surface.smoothness = 1;
    (void)put("_OcclusionMap", plan.channels[1].given ? mask : std::string());
    if (put("_EmissionMap", own(TextureMap::Emissive))) m.surface.emission_color = {1, 1, 1, 1};
    if (came(2)) m.surface.height_from_mask = true; else if (!plan.channels[2].given && was.channels[2].given) m.surface.height_from_mask = false;
    if (plan.channels[2].given && !m.surface.height_from_mask) notes.push_back("the set has a height and the material does not read it: _HeightFromMask is off");
    if (plan.channels[2].given && set.depth && set.tile) {
        const double wanted = (*set.depth)[0] / (*set.tile)[0];
        // `then`: what the set gave it until now; another value is somebody's own
        const auto follow = [&](float& value, float then, double now) { if (came(2) || std::fabs(value - then) <= 1e-5f) value = static_cast<float>(now); };
        const bool had = before.depth && before.tile;
        const renderer::MaterialAsset lit;
        follow(m.surface.parallax, had ? static_cast<float>(std::clamp((*before.depth)[0] / (*before.tile)[0], 0.0, kMostParallax)) : lit.surface.parallax, std::clamp(wanted, 0.0, kMostParallax));
        follow(m.surface.parallax_surface, had ? static_cast<float>(std::clamp((*before.depth)[1], 0.0, 1.0)) : lit.surface.parallax_surface, std::clamp((*set.depth)[1], 0.0, 1.0));
        follow(m.surface.parallax_ratio, had ? static_cast<float>((*before.tile)[0] / (*before.tile)[1]) : lit.surface.parallax_ratio, (*set.tile)[0] / (*set.tile)[1]);
        if (wanted > kMostParallax) notes.push_back("the height is deeper than one shift of the texture can show: _Parallax stays at 0.08");
    }
    bool cutout = false;
    for (const TextureSetMap& x : set.maps) cutout = cutout || x.map == TextureMap::Opacity;
    if (cutout && (coloured || cut) && holds("_BaseMap", own(TextureMap::Color))) m.surface.alpha_clip = true;
    if (!plan.channels[1].given) notes.push_back("no occlusion map: it is lit as if it were white");
}

// The parts of all objects whose material has the set's name; a tile's set takes the parts that lie in its tile.
std::vector<TextureSetWorn> find_parts(const std::string& name, const std::string& path, const std::vector<TextureSetObject>& objects) {
    std::vector<TextureSetWorn> best;
    std::size_t score = 0;
    std::string file(platform::file_name(path));
    file.resize(file.size() - assets::kTextureSetEnding.size());
    for (const std::string& whole : {lowered(name), lowered(file)}) {
        std::string stem = whole;
        const std::uint32_t tile = tile_of(stem);
        for (std::size_t o = 0; o < objects.size(); ++o) for (std::size_t p = 0; p < objects[o].parts.size(); ++p) {
            const MeshPart& part = objects[o].parts[p];
            const std::string material = lowered(part.material);
            if (material.empty()) continue;
            std::size_t fits = 0;  // the whole name, then the longest end of it: <object>_<material>
            if (material == whole) fits = 1u << 20;
            else if ((tile == 0 || part.tile == tile) && material == stem) fits = 1u << 19;
            else if ((tile == 0 || part.tile == tile) && stem.size() > material.size() && stem.ends_with(material) && (stem[stem.size() - material.size() - 1] == '_' || stem[stem.size() - material.size() - 1] == ' ')) fits = material.size();
            if (fits == 0 || fits < score) continue;
            if (fits > score) { best.clear(); score = fits; }
            if (best.empty() || best.back().object != o) best.emplace_back().object = o;
            best.back().parts.push_back(p);
        }
        if (!best.empty()) break;
    }
    return best;
}

// The name in front of a last single letter: "ui/arrow" of "ui/arrow_n.png"; empty without one.
std::string before_letter(const std::string& path) {
    const std::string name = lowered(path.substr(0, path.rfind('.')));
    const std::size_t n = name.size();
    return n > 2 && name[n - 1] >= 'a' && name[n - 1] <= 'z' && (name[n - 2] == '_' || name[n - 2] == '-' || name[n - 2] == ' ') && name[n - 3] != '/' ? name.substr(0, n - 2) : std::string();
}
// A colour and another map of the surface: what makes a material of pictures nobody called a set.
bool speaks_for_itself(const TextureSet& set) {
    const auto holds = [&](TextureMap map) { return assets::texture_set_map(set, map) != nullptr; };
    return holds(TextureMap::Color) && (holds(TextureMap::Normal) || holds(TextureMap::Metallic) || holds(TextureMap::Roughness) || holds(TextureMap::Smoothness) || holds(TextureMap::Height));
}

struct Settings final : FileParticipant {
    Settings(Session& session, std::vector<TextureSetStep::Settings> given) : s(session), list(std::move(given)) {}
    std::optional<FileProblem> refuse(bool) const override { return s.assets() == nullptr ? std::optional<FileProblem>({"assets", "no asset database is open", false}) : std::nullopt; }
    bool turn(bool, OnChange, std::string&) override { s.touch("assets"); return true; }
    bool turn_beside(bool forward, std::string& error) override {
        std::vector<std::string> paths;
        {
            const auto hold = s.asset_lock();
            const auto manifest = s.assets()->manifest_snapshot();
            for (const TextureSetStep::Settings& x : list) {
                const assets::ManifestEntry* e = manifest->find(x.id);
                // what somebody changed since stays
                if (e == nullptr || !same(e->settings, forward ? x.before : x.after)) continue;
                (void)s.assets()->set_entry_settings(x.id, forward ? x.after : x.before);
                paths.push_back(e->path);
            }
        }
        return paths.empty() || settle_files(s, true, error, paths);
    }
    Session& s;
    std::vector<TextureSetStep::Settings> list;
};
}  // namespace

std::vector<MeshPart> mesh_parts(const assets::Model& model, const assets::MeshData& mesh, const scene::Mat4& to_world) {
    std::vector<MeshPart> out;
    for (const assets::MeshPrimitive& prim : mesh.primitives) {
        MeshPart part;
        if (prim.material >= 0 && static_cast<std::size_t>(prim.material) < model.materials.size()) part.material = model.materials[static_cast<std::size_t>(prim.material)].name;
        std::vector<double> along_u, along_v, us, vs;
        for (std::size_t t = 0; t + 2 < prim.indices.size() && !prim.uv0.empty(); t += 3) {
            const std::uint32_t a = prim.indices[t], b = prim.indices[t + 1], c = prim.indices[t + 2];
            const auto edge = [&](std::uint32_t to) {
                const double x = static_cast<double>(prim.positions[to].x) - static_cast<double>(prim.positions[a].x), y = static_cast<double>(prim.positions[to].y) - static_cast<double>(prim.positions[a].y), z = static_cast<double>(prim.positions[to].z) - static_cast<double>(prim.positions[a].z);
                std::array<double, 3> e{};
                for (int r = 0; r < 3; ++r) e[static_cast<std::size_t>(r)] = static_cast<double>(to_world.at(r, 0)) * x + static_cast<double>(to_world.at(r, 1)) * y + static_cast<double>(to_world.at(r, 2)) * z;
                return e;
            };
            const double u1 = static_cast<double>(prim.uv0[b].x) - static_cast<double>(prim.uv0[a].x), v1 = static_cast<double>(prim.uv0[b].y) - static_cast<double>(prim.uv0[a].y), u2 = static_cast<double>(prim.uv0[c].x) - static_cast<double>(prim.uv0[a].x), v2 = static_cast<double>(prim.uv0[c].y) - static_cast<double>(prim.uv0[a].y);
            us.push_back(static_cast<double>(prim.uv0[a].x) + (u1 + u2) / 3);
            vs.push_back(static_cast<double>(prim.uv0[a].y) + (v1 + v2) / 3);
            const double turn = u1 * v2 - u2 * v1;
            if (std::fabs(turn) < 1e-12) continue;
            const std::array<double, 3> e1 = edge(b), e2 = edge(c);
            // the way over the surface while u, or v, grows by one
            const auto length = [&](double p, double q) { return std::hypot((e1[0] * p + e2[0] * q) / turn, (e1[1] * p + e2[1] * q) / turn, (e1[2] * p + e2[2] * q) / turn); };
            along_u.push_back(length(v2, -v1));
            along_v.push_back(length(-u2, u1));
        }
        part.metres_u = median(along_u);
        part.metres_v = median(along_v);
        // v runs down the picture here and up in the tiles' numbers
        const double u = std::floor(median(us)), v = -std::floor(median(vs));
        if (!us.empty() && u >= 0 && u < 10 && v >= 0 && v < 100) part.tile = 1001 + static_cast<std::uint32_t>(u) + 10 * static_cast<std::uint32_t>(v);
        out.push_back(std::move(part));
    }
    return out;
}

std::vector<TextureSetObject> texture_set_objects(Session& s, scene::LocalId id, std::string& why) {
    std::vector<TextureSetObject> out;
    const OpenDocument* d = s.active();
    if (d == nullptr) { why = "no scene is open"; return out; }
    const scene::Document& doc = *d->doc;
    const auto add = [&](scene::LocalId at) {
        const scene::Entity* e = doc.find(at);
        TextureSetObject o;
        o.id = at;
        o.name = e->name;
        const auto mr = e->components.find("MeshRenderer");
        o.component = mr != e->components.end() ? "MeshRenderer" : "CsgCombine";
        const Value& c = mr != e->components.end() ? mr->second : e->components.at("CsgCombine");
        if (const Value* list = c.find("materials"); list != nullptr && list->type() == Type::Array) for (const Value& v : list->as_array()) o.materials.push_back(v.type() == Type::String ? v.as_string() : std::string());
        if (const Value* first = c.find("material"); o.materials.empty() && first != nullptr && first->type() == Type::String) o.materials.push_back(first->as_string());
        if (const Value* mesh = c.find("mesh"); mesh != nullptr && mesh->type() == Type::String && s.assets() != nullptr) {
            o.mesh = assets::AssetId::parse(mesh->as_string());
            if (o.mesh.valid()) o.model = s.assets()->find_subasset_owner(o.mesh);
        }
        o.to_world = prefab_world_matrix(s, doc, at);
        out.push_back(std::move(o));
    };
    const scene::LocalId target = material_target(doc, id, why);
    if (target.valid()) { add(target); return out; }
    // a placed model is a root without a surface: the meshes below it take the sets
    if (doc.find(id) == nullptr) return out;
    for (const scene::LocalId at : doc.all()) if (const scene::Entity* e = doc.find(at); e != nullptr && e->components.contains("MeshRenderer") && doc.is_ancestor(id, at)) add(at);
    if (!out.empty()) why.clear();
    return out;
}

bool plan_texture_sets(Session& s, TextureSetRequest request, FilePlan& plan, TextureSetStep& out, std::string& error) {
    assets::Database& db = *s.assets();
    std::shared_ptr<const assets::Manifest> manifest;
    { const auto hold = s.asset_lock(); manifest = db.manifest_snapshot(); }
    Entries entries{db, manifest, out, {}};
    const auto disk = [&](const std::string& path) { const auto at = request.brought.find(path); return at != request.brought.end() ? at->second.from : db.checked_file(path); };
    const auto refuse = [&](std::string why) { error = std::move(why); return false; };

    // the pictures with what lies beside them: one map dropped again finds its set
    struct Work { std::string path, folder; TextureSet set, before; std::string text; std::optional<core::ContentHash> read_as; bool stands = false; };
    std::vector<Work> work;
    std::vector<std::string> pictures, folders, set_folders, left;
    for (const std::string& p : request.paths) if (assets::is_texture_set_path(p)) work.push_back({p, std::string(platform::parent_path(p)), {}, {}, {}, {}, true});
        else { pictures.push_back(p); folders.emplace_back(platform::parent_path(p)); }
    const std::vector<std::string> given = pictures;
    for (const assets::ManifestEntry& e : manifest->entries())
        if (!e.missing && !request.brought.contains(e.path) && std::ranges::find(given, e.path) == given.end() && std::ranges::find(folders, std::string(platform::parent_path(e.path))) != folders.end() && assets::match_texture_name(e.path).name != nullptr) pictures.push_back(e.path);
    if (!request.single) {
        // one letter that names a map is none where the same name has one that does not, "arrow_n" beside "arrow_w", and no file says it is the colour
        std::set<std::string> rows;
        const auto row = [&](const std::string& p) {
            const assets::Importer* importer = assets::importer_for(p);
            if (std::string of = before_letter(p); !of.empty() && importer != nullptr && importer->kind == assets::Kind::Texture && assets::match_texture_name(p).name == nullptr) rows.insert(std::move(of));
        };
        for (const std::string& p : pictures) row(p);
        for (const assets::ManifestEntry& e : manifest->entries()) if (!e.missing && std::ranges::find(folders, std::string(platform::parent_path(e.path))) != folders.end()) row(e.path);
        for (const std::string& p : pictures) if (const assets::TextureNameMatch m = assets::match_texture_name(p); m.name != nullptr && m.name->map == TextureMap::Color) rows.erase(lowered(joined(std::string(platform::parent_path(p)), std::string(m.stem))));
        std::erase_if(pictures, [&](const std::string& p) { return rows.contains(before_letter(p)); });
    }
    std::vector<TextureSet> groups = assets::group_texture_files(pictures, set_folders, left);
    for (std::size_t i = 0; i < groups.size(); ++i) {
        const auto asked = [&](const TextureSetMap& m) { return std::ranges::find(given, joined(set_folders[i], m.file)) != given.end(); };
        if (std::ranges::none_of(groups[i].maps, asked)) continue;
        // beside a set that stands a map goes into it
        if (!request.single && !speaks_for_itself(groups[i]) && !platform::exists(db.checked_file(joined(set_folders[i], groups[i].name + std::string(assets::kTextureSetEnding))))) {
            for (const TextureSetMap& m : groups[i].maps) if (asked(m)) out.left.push_back(joined(set_folders[i], m.file));
            continue;
        }
        Work w{joined(set_folders[i], groups[i].name + std::string(assets::kTextureSetEnding)), set_folders[i], std::move(groups[i]), {}, {}, {}, false};
        if (std::ranges::any_of(work, [&](const Work& x) { return x.path == w.path; })) continue;
        w.stands = platform::exists(db.checked_file(w.path));
        // pictures that were numbered make a set of their own file name, called as the painting program called it
        if (const auto b = request.brought.find(joined(w.folder, w.set.maps.front().file)); !w.stands && b != request.brought.end() && !b->second.was.empty())
            w.set.name = std::string(assets::match_texture_name(b->second.was).stem) + w.set.name.substr(assets::match_texture_name(b->first).stem.size());
        work.push_back(std::move(w));
    }
    for (std::string& p : left) {
        if (std::ranges::find(given, p) == given.end()) continue;
        const assets::Importer* importer = assets::importer_for(p);
        if (!request.single || importer == nullptr || importer->kind != assets::Kind::Texture) { out.left.push_back(std::move(p)); continue; }
        // a picture without an ending is a colour map
        TextureSet set;
        const std::string name(platform::file_name(p));
        set.name = name.substr(0, name.rfind('.'));
        set.maps.emplace_back().file = name;
        const std::string folder(platform::parent_path(p)), path = joined(folder, set.name + std::string(assets::kTextureSetEnding));
        work.push_back({path, folder, std::move(set), {}, {}, {}, platform::exists(db.checked_file(path))});
    }

    for (TextureSetObject& o : request.objects) {
        if (o.model == nullptr || !o.model->imported || o.model->intermediate_files.empty()) continue;
        assets::Model model;
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(platform::join(o.model->intermediate_dir, o.model->intermediate_files[0]), bytes) || !assets::deserialize_model(bytes, model)) return refuse("cannot read the imported model at " + o.model->path);
        for (const assets::MeshData& mesh : model.meshes) if (assets::AssetId::sub(o.model->id, "mesh:" + mesh.name) == o.mesh) o.parts = mesh_parts(model, mesh, o.to_world);
    }

    for (Work& w : work) {
        TextureSetMade made;
        made.path = w.path;
        if (w.stands) {
            TextureSet stored;
            std::vector<std::uint8_t> bytes;
            const auto brought = request.brought.find(w.path);
            if (!platform::read_file(disk(w.path), bytes)) return refuse("cannot read assets/" + w.path);
            w.text.assign(bytes.begin(), bytes.end());
            if (std::string why; !assets::parse_texture_set(w.text, stored, why)) {
                // a command for this set alone fails; of several files the others go on
                if (request.edit || (request.single && work.size() == 1)) return refuse("assets/" + w.path + ": " + why);
                if (brought != request.brought.end()) plan.write("assets/" + w.path, w.text, brought->second.over);
                for (const TextureSetMap& m : w.set.maps) if (std::ranges::find(given, joined(w.folder, m.file)) != given.end()) out.left.push_back(joined(w.folder, m.file));
                const std::string_view file = platform::file_name(w.path);
                made.name = std::string(file.substr(0, file.size() - assets::kTextureSetEnding.size()));
                made.notes.push_back("the set is left out: " + why);
                out.sets.push_back(std::move(made));
                continue;
            }
            w.before = stored;
            if (brought == request.brought.end()) w.read_as = core::content_hash(std::span<const std::uint8_t>(bytes));
            else {
                w.read_as = brought->second.over;
                w.stands = false;
                // the materials that stand were filled from the file it replaces
                w.before = {};
                std::vector<std::uint8_t> old;
                std::string ignored;
                if (w.read_as && platform::read_file(db.checked_file(w.path), old) && !assets::parse_texture_set(std::string(old.begin(), old.end()), w.before, ignored)) w.before = {};
                for (TextureSetMap& m : stored.maps) for (const auto& [now, b] : request.brought)
                    if (!b.was.empty() && b.was == joined(w.folder, m.file)) { m.file = now.substr(w.folder.empty() ? 0 : w.folder.size() + 1); break; }
            }
            // the set as it was changed by hand stays; what came anew is added
            for (TextureSetMap& m : w.set.maps)
                if (std::ranges::find(given, joined(w.folder, m.file)) != given.end() && std::ranges::none_of(stored.maps, [&](const TextureSetMap& x) { return x.file == m.file; })) stored.maps.push_back(std::move(m));
            w.set = std::move(stored);
        }
        TextureSet& set = w.set;
        if (request.edit && !request.edit(set, error)) return false;
        if (set.tool.empty()) set.tool = request.tool;
        std::vector<std::string> taken;
        for (const TextureSetMap& m : set.maps) for (const std::string& t : request.take) if (t == m.file || t == joined(w.folder, m.file) || t == "assets/" + joined(w.folder, m.file)) taken.push_back(m.file);
        assets::settle_claims(set, taken);
        made.name = set.name;
        made.tool = set.tool;
        const TextureSetMap* height = nullptr;
        std::set<std::string> absent;
        for (const TextureSetMap& m : set.maps) {
            if (m.map == TextureMap::Height) height = &m;
            if (!platform::exists(disk(joined(w.folder, m.file)))) { made.notes.push_back("no file " + m.file); absent.insert(m.file); }
        }
        for (TextureSetMap& m : set.maps) {
            if (m.map != TextureMap::Normal || m.green != NormalGreen::Unknown) continue;
            m.green = request.green;
            if (m.green != NormalGreen::Unknown) out.answered.push_back(set.tool);
            assets::Image normal, heights;
            std::vector<std::uint8_t> a, b;
            std::string ignored;
            if (m.green == NormalGreen::Unknown && height != nullptr && platform::read_file(disk(joined(w.folder, m.file)), a) && platform::read_file(disk(joined(w.folder, height->file)), b) && assets::decode_image(a, normal, ignored) && assets::decode_image(b, heights, ignored))
                m.green = assets::green_by_height(normal, heights);
            if (const auto known = request.known_green.find(set.tool); m.green == NormalGreen::Unknown && known != request.known_green.end()) m.green = known->second;
            if (m.green == NormalGreen::Unknown) made.questions.emplace_back(Object{{"kind", Value("green")}, {"tool", Value(set.tool)}, {"files", Value(Array{Value(joined(w.folder, m.file))})}, {"text", Value(m.file + " does not say where its green points: up (OpenGL) or down (DirectX)")}});
        }
        const std::string text = assets::texture_set_json(set) + "\n";
        if (!w.stands || assets::texture_set_json(w.before) != assets::texture_set_json(set)) plan.write("assets/" + w.path, text, w.read_as);
        (void)entries.id(w.path);
        const std::vector<assets::TextureSetClaim> rivals = assets::texture_set_rivals(set);
        const std::vector<std::string> claims = assets::texture_set_claims(set);
        for (std::size_t i = 0; i < rivals.size(); ++i) {
            Array files;
            for (const std::size_t m : rivals[i].maps) files.emplace_back(joined(w.folder, set.maps[m].file));
            made.questions.emplace_back(Object{{"kind", Value("claim")}, {"map", Value(std::string(assets::texture_map_name(rivals[i].map)))}, {"files", Value(std::move(files))}, {"text", Value(claims[i])}});
        }
        if (!rivals.empty()) { made.notes.push_back("no material yet: the set waits for an answer"); out.sets.push_back(std::move(made)); continue; }
        if (std::ranges::all_of(set.maps, [](const TextureSetMap& m) { return m.map == TextureMap::Extra; })) { made.notes.push_back("no map a material takes"); out.sets.push_back(std::move(made)); continue; }
        TextureSet here = set;  // what the material can take now
        std::erase_if(here.maps, [&](const TextureSetMap& m) { return absent.contains(m.file); });
        const bool cut = set_picture(entries, w.folder, here, w.before, made.notes);
        if (set.point_filter || w.before.point_filter) entries.settings(w.path, [&](Value& v) { if (set.point_filter) v.set("filter_mode", Value("point")); else (void)v.erase("filter_mode"); });

        if (!request.objects.empty()) {
            made.worn = find_parts(set.name, w.path, request.objects);
            if (made.worn.empty() && work.size() == 1) made.worn.emplace_back().parts = {std::min(request.part.value_or(0), std::max<std::size_t>(1, request.objects[0].parts.size()) - 1)};
            if (made.worn.empty()) made.notes.push_back("no material slot of " + request.objects[0].name + " has the name " + set.name + ": the material is made and on no object");
        }

        // the set's materials that stand all follow it; an object whose surface needs other repeats gets one of its own
        const std::string stem = w.path.substr(0, w.path.size() - assets::kTextureSetEnding.size());
        Ours ours;
        ours.here.insert(entries.id(w.path).str());
        for (const TextureSet* of : {&set, &w.before}) for (const TextureSetMap& m : of->maps) {
            const std::string path = joined(w.folder, m.file);
            if (!absent.contains(m.file) && platform::exists(disk(path))) ours.here.insert(entries.id(path).str());
            else if (const assets::ManifestEntry* e = manifest->find_path(path); e != nullptr) ours.away.insert(e->id.str());
        }
        TextureSet before = w.before;  // a map whose file comes only now was none of it
        std::erase_if(before.maps, [&](const TextureSetMap& m) { const auto b = request.brought.find(joined(w.folder, m.file)); return absent.contains(m.file) || (b != request.brought.end() && !b->second.over); });
        struct Standing { std::string path, id; double u = 1, v = 1; };
        std::vector<Standing> standing;
        const auto write = [&](const std::string& path, renderer::MaterialAsset& m, const Value& old, std::optional<core::ContentHash> read_as) {
            fill_material(entries, w.folder, w.path, here, before, cut, m, ours, made.notes);
            Value next = m.to_json();
            if (old.type() == Type::Object) for (const auto& [key, value] : old.as_object()) if (next.find(key) == nullptr && key != "textures") next.set(key, value);
            if (!same(next, old)) plan.write("assets/" + path, core::json::write(next) + "\n", read_as);
        };
        const auto numbered = [&](std::size_t n) { return stem + (n == 1 ? "" : " " + std::to_string(n)) + ".material.json"; };
        std::size_t free = 1;
        for (;; ++free) {
            const std::string path = numbered(free), full = db.checked_file(path);
            if (full.empty()) return refuse("assets/" + path + " is no place for a material");
            if (!platform::exists(full)) break;
            std::vector<std::uint8_t> bytes;
            Value doc;
            core::json::ParseError perr;
            renderer::MaterialAsset m;
            std::string why;
            if (!platform::read_file(full, bytes) || !core::json::parse(std::string(bytes.begin(), bytes.end()), doc, perr) || !m.from_json(doc, why)) continue;
            if (std::ranges::none_of(m.textures, [&](const auto& t) { return ours.here.contains(t.second) || ours.away.contains(t.second); })) continue;
            const double was_u = static_cast<double>(m.surface.base_map_st.x), was_v = static_cast<double>(m.surface.base_map_st.y);
            if (w.before.tile && set.tile && *w.before.tile != *set.tile) {
                m.surface.base_map_st.x = static_cast<float>(was_u * (*w.before.tile)[0] / (*set.tile)[0]);
                m.surface.base_map_st.y = static_cast<float>(was_v * (*w.before.tile)[1] / (*set.tile)[1]);
            }
            standing.push_back({path, entries.id(path).str(), static_cast<double>(m.surface.base_map_st.x), static_cast<double>(m.surface.base_map_st.y)});
            write(path, m, doc, core::content_hash(std::span<const std::uint8_t>(bytes)));
        }
        // the first material whose repeats fit the surface, or that it wears already; else one of its own
        const auto dress = [&](TextureSetWorn& x, const TextureSetObject* on) {
            const MeshPart* part = on != nullptr && x.parts.front() < on->parts.size() ? &on->parts[x.parts.front()] : nullptr;
            const bool measured = set.tile && part != nullptr && part->metres_u > 0 && part->metres_v > 0;
            const auto tidy = [](double v) { return std::round(v * 10000) / 10000; };
            const auto near = [](double a, double b) { return std::fabs(a - b) <= 0.01 * std::max(std::fabs(a), std::fabs(b)); };
            if (measured) x.repeats = {tidy(part->metres_u / (*set.tile)[0]), tidy(part->metres_v / (*set.tile)[1])};
            auto at = std::ranges::find_if(standing, [&](const Standing& y) {
                const bool worn = on != nullptr && std::ranges::any_of(x.parts, [&](std::size_t p) { return p < on->materials.size() && on->materials[p] == y.id; });
                return !measured || worn || (near(y.u, x.repeats[0]) && near(y.v, x.repeats[1]));
            });
            if (at == standing.end()) {
                while (platform::exists(db.checked_file(numbered(free)))) ++free;
                const std::string path = numbered(free++);
                renderer::MaterialAsset m;
                m.name = set.name;
                m.surface.base_map_st = {static_cast<float>(x.repeats[0]), static_cast<float>(x.repeats[1]), 0, 0};
                write(path, m, {}, std::nullopt);
                at = standing.insert(standing.end(), Standing{path, entries.id(path).str(), x.repeats[0], x.repeats[1]});
            }
            x.material = at->path;
            x.material_id = entries.id(at->path);
            x.repeats = {at->u, at->v};
        };
        TextureSetWorn nobody;
        for (TextureSetWorn& x : made.worn) dress(x, &request.objects[x.object]);
        if (made.worn.empty()) dress(nobody, nullptr);
        const TextureSetWorn& first = made.worn.empty() ? nobody : made.worn.front();
        made.material = first.material;
        made.material_id = first.material_id;
        made.repeats = first.repeats;
        std::ranges::sort(made.notes);
        made.notes.erase(std::ranges::unique(made.notes).begin(), made.notes.end());
        out.sets.push_back(std::move(made));
    }
    std::erase_if(out.settings, [](const TextureSetStep::Settings& x) { return same(x.before.type() == Type::Object ? x.before : Value(Object{}), x.after); });
    return true;
}

std::shared_ptr<FileParticipant> texture_set_settings(Session& s, const TextureSetStep& step) { return step.settings.empty() ? nullptr : std::make_shared<Settings>(s, step.settings); }

std::optional<scene::Command> texture_set_command(const scene::Document& now, const TextureSetStep& step, const std::vector<TextureSetObject>& objects) {
    std::vector<scene::Command> edits;
    for (std::size_t o = 0; o < objects.size(); ++o) {
        const TextureSetObject& on = objects[o];
        const scene::Entity* e = now.find(on.id);
        if (e == nullptr || !e->components.contains(on.component)) continue;
        std::vector<std::string> wears = on.materials;
        const std::string first = wears.empty() ? std::string() : wears.front();
        for (const TextureSetMade& m : step.sets) for (const TextureSetWorn& x : m.worn) {
            if (x.object != o || !x.material_id.valid()) continue;
            for (const std::size_t p : x.parts) {
                // a part without an entry draws the first material
                if (p >= wears.size()) wears.resize(std::max(p + 1, on.parts.size()), first);
                wears[p] = x.material_id.str();
            }
        }
        if (wears == on.materials || wears.empty()) continue;
        Array list;
        for (const std::string& id : wears) list.emplace_back(id);
        if (on.component == "MeshRenderer" && wears.front() != first) edits.push_back(scene::cmd_set_property(on.id, on.component, "material", Value(wears.front())));
        if (on.component != "MeshRenderer" || wears.size() > 1) edits.push_back(scene::cmd_set_property(on.id, on.component, "materials", Value(std::move(list))));
    }
    if (edits.empty()) return std::nullopt;
    return edits.size() == 1 ? std::move(edits.front()) : scene::cmd_batch(std::move(edits));
}

Array texture_set_answer(const TextureSetStep& step, const std::vector<TextureSetObject>& objects) {
    Array out;
    for (const TextureSetMade& m : step.sets) {
        Array notes, others;
        for (const std::string& n : m.notes) notes.emplace_back(n);
        const auto place = [&](const TextureSetWorn& x, Object& to) {
            Array parts;
            for (const std::size_t p : x.parts) parts.emplace_back(static_cast<std::int64_t>(p));
            to.emplace_back("on", Value(objects[x.object].id.str()));
            to.emplace_back("slots", Value(std::move(parts)));
        };
        Object o{{"path", Value(m.path)}, {"name", Value(m.name)}, {"tool", Value(m.tool)}, {"material", Value(m.material)}, {"material_id", Value(m.material_id.valid() ? m.material_id.str() : std::string())},
                 {"repeats", Value(Array{Value(m.repeats[0]), Value(m.repeats[1])})}, {"questions", Value(m.questions)}, {"notes", Value(std::move(notes))}};
        if (!m.worn.empty()) place(m.worn.front(), o);
        for (std::size_t i = 1; i < m.worn.size(); ++i) {
            const TextureSetWorn& x = m.worn[i];
            Object other{{"material", Value(x.material)}, {"repeats", Value(Array{Value(x.repeats[0]), Value(x.repeats[1])})}};
            place(x, other);
            others.emplace_back(Value(std::move(other)));
        }
        if (!others.empty()) o.emplace_back("others", Value(std::move(others)));
        out.emplace_back(Value(std::move(o)));
    }
    return out;
}

}  // namespace jage::editor
