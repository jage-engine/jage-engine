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

// What the import has to know of a picture that the set says and its name does not.
void set_picture(Entries& entries, const std::string& folder, const TextureSet& set, const TextureSet& before, std::vector<std::string>& notes) {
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
            v.set("alpha_map", Value(opacity->file.substr(lead.size())));
        });
    }
    if (opacity != nullptr && own(set, TextureMap::Color) == nullptr) notes.push_back("no colour map takes the opacity of " + opacity->file);
}

// Where the maps of a set go in Lit. A value is set with the map that needs it, so a later change by hand stays.
void fill_material(Entries& entries, const std::string& folder, const std::string& path, const TextureSet& set, renderer::MaterialAsset& m, const std::set<std::string>& ours, std::vector<std::string>& notes) {
    const assets::MaskPlan plan = assets::plan_mask(set);
    const auto own = [&](TextureMap map) { for (const TextureSetMap& x : set.maps) if (x.map == map) return entries.id(joined(folder, x.file)).str(); return std::string(); };
    // true: the slot was empty until now
    const auto put = [&](const char* slot, const std::string& id) {
        const auto at = m.textures.find(slot);
        if (id.empty()) { if (at != m.textures.end() && ours.contains(at->second)) m.textures.erase(at); return false; }
        const bool fresh = at == m.textures.end() || at->second.empty();
        m.textures[slot] = id;
        return fresh;
    };
    const std::string mask = !plan.any() ? std::string() : plan.ready ? entries.id(joined(folder, set.maps[*plan.ready].file)).str() : entries.id(path).str();
    (void)put("_BaseMap", own(TextureMap::Color));
    (void)put("_BumpMap", own(TextureMap::Normal));
    if (put("_MetallicGlossMap", mask) && plan.channels[3].given) m.surface.smoothness = 1;
    (void)put("_OcclusionMap", plan.channels[1].given ? mask : std::string());
    if (put("_EmissionMap", own(TextureMap::Emissive))) m.surface.emission_color = {1, 1, 1, 1};
    m.surface.height_from_mask = plan.channels[2].given;
    if (plan.channels[2].given && set.depth && set.tile) {
        const double wanted = (*set.depth)[0] / (*set.tile)[0];
        m.surface.parallax = static_cast<float>(std::clamp(wanted, 0.0, kMostParallax));
        m.surface.parallax_surface = static_cast<float>(std::clamp((*set.depth)[1], 0.0, 1.0));
        m.surface.parallax_ratio = static_cast<float>((*set.tile)[0] / (*set.tile)[1]);
        if (wanted > kMostParallax) notes.push_back("the height is deeper than one shift of the texture can show: _Parallax stays at 0.08");
    }
    bool cutout = false;
    for (const TextureSetMap& x : set.maps) cutout = cutout || x.map == TextureMap::Opacity;
    if (cutout) m.surface.alpha_clip = true;
    if (!plan.channels[1].given) notes.push_back("no occlusion map: it is lit as if it were white");
}

struct Found { std::optional<std::size_t> object; std::vector<std::size_t> parts; };
// The parts whose material has the set's name; a tile's set takes the part that lies in its tile.
Found find_parts(const std::string& name, const std::string& path, const std::vector<TextureSetObject>& objects) {
    Found best;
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
            if (fits > score || best.object != o) { if (fits == score) continue; best = {o, {}}; score = fits; }
            best.parts.push_back(p);
        }
        if (best.object) break;
    }
    return best;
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
    std::vector<TextureSet> groups = assets::group_texture_files(pictures, set_folders, left);
    for (std::size_t i = 0; i < groups.size(); ++i) {
        const auto asked = [&](const TextureSetMap& m) { return std::ranges::find(given, joined(set_folders[i], m.file)) != given.end(); };
        if (std::ranges::none_of(groups[i].maps, asked)) continue;
        if (groups[i].maps.size() < 2 && !request.single) { out.left.push_back(joined(set_folders[i], groups[i].maps.front().file)); continue; }
        Work w{joined(set_folders[i], groups[i].name + std::string(assets::kTextureSetEnding)), set_folders[i], std::move(groups[i]), {}, {}, {}, false};
        if (std::ranges::any_of(work, [&](const Work& x) { return x.path == w.path; })) continue;
        w.stands = platform::exists(db.checked_file(w.path));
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
            if (!assets::parse_texture_set(w.text, stored, error)) return refuse("assets/" + w.path + ": " + error);
            if (brought == request.brought.end()) w.read_as = core::content_hash(std::span<const std::uint8_t>(bytes)); else { w.read_as = brought->second.over; w.stands = false; }
            w.before = stored;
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
        set_picture(entries, w.folder, here, w.before, made.notes);
        if (set.point_filter != w.before.point_filter) entries.settings(w.path, [&](Value& v) { if (set.point_filter) v.set("filter_mode", Value("point")); else (void)v.erase("filter_mode"); });

        if (!request.objects.empty()) {
            Found found = find_parts(set.name, w.path, request.objects);
            if (!found.object && work.size() == 1) found = {0, {std::min(request.part.value_or(0), std::max<std::size_t>(1, request.objects[0].parts.size()) - 1)}};
            made.object = found.object;
            made.parts = std::move(found.parts);
            if (!found.object) made.notes.push_back("no material slot of " + request.objects[0].name + " has the name " + set.name + ": the material is made and on no object");
        }
        const TextureSetObject* on = made.object ? &request.objects[*made.object] : nullptr;
        const MeshPart* part = on != nullptr && made.parts.front() < on->parts.size() ? &on->parts[made.parts.front()] : nullptr;
        const bool measured = set.tile && part != nullptr && part->metres_u > 0 && part->metres_v > 0;
        const auto tidy = [](double v) { return std::round(v * 10000) / 10000; };
        if (measured) made.repeats = {tidy(part->metres_u / (*set.tile)[0]), tidy(part->metres_v / (*set.tile)[1])};

        // the set's materials that stand all follow it; an object whose surface needs other repeats gets one of its own
        const std::string stem = w.path.substr(0, w.path.size() - assets::kTextureSetEnding.size());
        std::set<std::string> ids{entries.id(w.path).str()};
        for (const TextureSet* of : {&here, &w.before}) for (const TextureSetMap& m : of->maps)
            if (!absent.contains(m.file) && platform::exists(disk(joined(w.folder, m.file)))) ids.insert(entries.id(joined(w.folder, m.file)).str());
        std::string free;
        const auto write = [&](const std::string& path, renderer::MaterialAsset& m, const Value& old, std::optional<core::ContentHash> read_as) {
            fill_material(entries, w.folder, w.path, here, m, ids, made.notes);
            Value next = m.to_json();
            if (old.type() == Type::Object) for (const auto& [key, value] : old.as_object()) if (next.find(key) == nullptr && key != "textures") next.set(key, value);
            if (!same(next, old)) plan.write("assets/" + path, core::json::write(next) + "\n", read_as);
        };
        for (std::size_t n = 1; free.empty(); ++n) {
            const std::string path = stem + (n == 1 ? "" : " " + std::to_string(n)) + ".material.json", full = db.checked_file(path);
            if (full.empty()) return refuse("assets/" + path + " is no place for a material");
            if (!platform::exists(full)) { free = path; break; }
            std::vector<std::uint8_t> bytes;
            Value doc;
            core::json::ParseError perr;
            renderer::MaterialAsset m;
            std::string why;
            if (!platform::read_file(full, bytes) || !core::json::parse(std::string(bytes.begin(), bytes.end()), doc, perr) || !m.from_json(doc, why)) continue;
            if (std::ranges::none_of(m.textures, [&](const auto& t) { return ids.contains(t.second); })) continue;
            const double was_u = static_cast<double>(m.surface.base_map_st.x), was_v = static_cast<double>(m.surface.base_map_st.y);
            if (w.before.tile && set.tile && *w.before.tile != *set.tile) {
                m.surface.base_map_st.x = static_cast<float>(was_u * (*w.before.tile)[0] / (*set.tile)[0]);
                m.surface.base_map_st.y = static_cast<float>(was_v * (*w.before.tile)[1] / (*set.tile)[1]);
            }
            const std::string id = entries.id(path).str();
            const bool worn = on != nullptr && std::ranges::any_of(made.parts, [&](std::size_t p) { return p < on->materials.size() && on->materials[p] == id; });
            const auto near = [](double a, double b) { return std::fabs(a - b) <= 0.01 * std::max(std::fabs(a), std::fabs(b)); };
            const bool fits = !measured || worn || (near(static_cast<double>(m.surface.base_map_st.x), made.repeats[0]) && near(static_cast<double>(m.surface.base_map_st.y), made.repeats[1]));
            if (fits && made.material.empty()) { made.material = path; made.repeats = {static_cast<double>(m.surface.base_map_st.x), static_cast<double>(m.surface.base_map_st.y)}; }
            write(path, m, doc, core::content_hash(std::span<const std::uint8_t>(bytes)));
        }
        if (made.material.empty()) {
            renderer::MaterialAsset m;
            m.name = set.name;
            m.surface.base_map_st = {static_cast<float>(made.repeats[0]), static_cast<float>(made.repeats[1]), 0, 0};
            write(free, m, {}, std::nullopt);
            made.material = free;
        }
        made.material_id = entries.id(made.material);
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
        for (const TextureSetMade& m : step.sets) {
            if (m.object != o || !m.material_id.valid()) continue;
            for (const std::size_t p : m.parts) {
                // a part without an entry draws the first material
                if (p >= wears.size()) wears.resize(std::max(p + 1, on.parts.size()), first);
                wears[p] = m.material_id.str();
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
        Array notes, parts;
        for (const std::string& n : m.notes) notes.emplace_back(n);
        for (const std::size_t p : m.parts) parts.emplace_back(static_cast<std::int64_t>(p));
        Object o{{"path", Value(m.path)}, {"name", Value(m.name)}, {"tool", Value(m.tool)}, {"material", Value(m.material)}, {"material_id", Value(m.material_id.valid() ? m.material_id.str() : std::string())},
                 {"repeats", Value(Array{Value(m.repeats[0]), Value(m.repeats[1])})}, {"questions", Value(m.questions)}, {"notes", Value(std::move(notes))}};
        if (m.object) { o.emplace_back("on", Value(objects[*m.object].id.str())); o.emplace_back("slots", Value(std::move(parts))); }
        out.emplace_back(Value(std::move(o)));
    }
    return out;
}

}  // namespace jage::editor
