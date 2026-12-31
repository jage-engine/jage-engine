#include <algorithm>
#include <map>
#include <set>
#include <tuple>

#include "jage/assets/sprite_atlas.hpp"
#include "jage/player/derive_ahead.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/sprite_assets.hpp"
#include "jage/scene/prefab.hpp"

namespace jage::player {
namespace {

using core::json::Type;
using core::json::Value;

bool is_id(std::string_view s) noexcept {
    return s.size() == 16 && std::ranges::all_of(s, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

DeriveKind kind_of(const assets::AssetRecord& r) noexcept {
    switch (r.kind) {
        case assets::Kind::Model: return DeriveKind::Mesh;
        case assets::Kind::Texture: return DeriveKind::Texture;
        case assets::Kind::Audio: return DeriveKind::Audio;
        case assets::Kind::Font: return DeriveKind::GlyphPages;
        default: return DeriveKind::Document;
    }
}

class Finder {
public:
    Finder(const DeriveNeedsDesc& desc, DeriveNeeds& out) : d_(desc), out_(out), loader_(scene::project_prefab_loader(*desc.project, prefabs_)) {}

    void run() {
        if (d_.whole)
            for (const assets::AssetRecord& r : d_.db->records()) asset(r, {});
        else
            for (const assets::AssetRecord& r : d_.db->records()) if (r.kind == assets::Kind::Font) asset(r, {});
        for (const std::string& name : d_.documents) documents_.push_back(name);
        // a document reaches prefabs by name, so the list grows while it is read
        for (std::size_t i = 0; i < documents_.size() && !stopped(); ++i) {
            if (d_.work != nullptr) d_.work->step("Reading " + documents_[i], i, documents_.size());
            document(documents_[i]);
        }
        for (auto& [path, m] : meshes_) out_.meshes.push_back(std::move(m));
        // a texture whose import failed is already a failure
        std::set<std::string, std::less<>> failed;
        for (const DeriveFailure& f : out_.failures) if (f.kind == DeriveKind::Texture) failed.insert(f.asset);
        std::erase_if(out_.textures, [&](const renderer::DerivedTexturePlan& p) { return failed.contains(p.asset_path); });
        std::erase_if(out_.slices, [&](const renderer::TerrainSlicePlan& p) { return failed.contains(p.asset_path); });
    }

private:
    [[nodiscard]] bool stopped() const { return d_.work != nullptr && d_.work->cancelled(); }
    void fail(DeriveKind kind, std::string asset, std::string reason) { out_.failures.push_back({kind, std::move(asset), std::move(reason)}); }

    void plans(std::vector<renderer::DerivedTexturePlan> list) {
        for (renderer::DerivedTexturePlan& p : list) if (texture_keys_.insert(p.key.hex()).second) out_.textures.push_back(std::move(p));
    }

    void asset(const assets::AssetRecord& r, std::string_view sub) {
        if (!seen_.emplace(r.path, sub).second) return;
        if (!r.imported && !r.error.empty()) {
            if (failed_.insert(r.path).second) fail(kind_of(r), r.path, r.error);
            return;
        }
        switch (r.kind) {
            case assets::Kind::Model: model(r, sub); break;
            case assets::Kind::Texture: sprite(r); break;
            case assets::Kind::Audio: out_.audio.push_back(r.path); break;
            case assets::Kind::Font: out_.fonts.push_back(r.path); break;
            default: if (r.path.ends_with(".json")) json_asset(r); break;
        }
    }

    void sprite(const assets::AssetRecord& r) {
        const std::uint64_t page = renderer::sprite_page_of(*d_.db, r.id.value);
        if (page != 0 && pages_.insert(page).second) out_.sprites.push_back({r.path, page});
    }

    void model(const assets::AssetRecord& r, std::string_view sub) {
        const auto want = [&](std::string_view name) {
            DeriveNeeds::ModelMeshes& m = meshes_.try_emplace(r.path, DeriveNeeds::ModelMeshes{r.path, r.id, false, {}}).first->second;
            if (name.empty()) m.first = true;
            else if (std::ranges::find(m.meshes, name) == m.meshes.end()) m.meshes.emplace_back(name);
        };
        const auto part = [&](const assets::SubAsset& s) {
            if (s.name.starts_with("mesh:")) want(std::string_view(s.name).substr(5));
            else if (s.name.starts_with("clip:") && clips_.insert(s.id.value).second) out_.clips.push_back({r.path + "#" + s.name.substr(5), s.id.value});
        };
        if (sub.empty()) {
            if (std::ranges::any_of(r.subassets, [](const assets::SubAsset& s) { return s.name.starts_with("mesh:"); })) want({});
            for (const assets::SubAsset& s : r.subassets) part(s);
            plans(renderer::model_material_texture_plans(*d_.db, r, d_.profile));
            return;
        }
        for (const assets::SubAsset& s : r.subassets) if (s.name == sub) part(s);
        if (sub.starts_with("material:")) plans(renderer::model_material_texture_plans(*d_.db, r, d_.profile, sub.substr(9)));
    }

    void json_asset(const assets::AssetRecord& r) {
        if (r.path.ends_with(".clip.json")) {
            if (clips_.insert(r.id.value).second) out_.clips.push_back({r.path, r.id.value});
            return;
        }
        if (r.path.ends_with(".posedb.json")) out_.poses.push_back({r.path, r.id.value});
        if (assets::is_sprite_atlas_path(r.path)) sprite(r);
        std::string text;
        Value v;
        core::json::ParseError pe;
        if (!platform::read_text(d_.db->checked_file(r.path), text)) { fail(DeriveKind::Document, r.path, "cannot read the file"); return; }
        if (!core::json::parse(text, v, pe)) { fail(DeriveKind::Document, r.path, pe.message); return; }
        if (r.path.ends_with(".material.json")) {
            plans(renderer::material_asset_texture_plans(*d_.db, r.path, d_.profile));
            renderer::TerrainMaterialPlan terrain;
            std::string error;
            if (renderer::plan_terrain_material_arrays(*d_.db, r.path, terrain, error)) {
                for (renderer::TerrainArrayPlan& a : terrain.arrays)
                    for (renderer::TerrainSlicePlan& s : a.slices) if (slice_keys_.insert(s.key.hex()).second) out_.slices.push_back(std::move(s));
            } else if (!error.empty()) {
                fail(DeriveKind::TerrainSlice, r.path, error);
            }
        }
        references(v);
    }

    // Every text that names an asset by id or path, or a prefab by name.
    void references(const Value& v) {
        if (v.type() == Type::Array) { for (const Value& x : v.as_array()) references(x); return; }
        if (v.type() == Type::Object) { for (const auto& [key, x] : v.as_object()) references(x); return; }
        if (v.type() != Type::String || v.as_string().empty()) return;
        const std::string& s = v.as_string();
        if (is_id(s)) {
            const assets::AssetId id = d_.db->resolve_id(assets::AssetId{std::strtoull(s.c_str(), nullptr, 16)});
            if (const auto r = d_.db->find(id); r != nullptr) { asset(*r, {}); return; }
            if (const auto owner = d_.db->find_subasset_owner(id); owner != nullptr)
                for (const assets::SubAsset& sub : owner->subassets) if (sub.id == id) { asset(*owner, sub.name); break; }
            return;
        }
        if (const scene::DocumentEntry* e = d_.project->document(s); e != nullptr && e->kind == "prefab") {
            if (std::ranges::find(documents_, e->name) == documents_.end()) documents_.push_back(e->name);
            return;
        }
        if (s.find('.') == std::string::npos) return;
        if (const auto r = d_.db->find_path(d_.db->canonical_path(s)); r != nullptr) asset(*r, {});
    }

    void document(const std::string& name) {
        scene::Document doc;
        std::vector<scene::Issue> issues;
        std::string error;
        if (!d_.project->load_document(name, doc, issues, error)) { fail(DeriveKind::Document, name, error.empty() ? "does not load" : error); return; }
        scene::Document expanded;
        if (!scene::expand_prefabs(doc, loader_, expanded, issues, prefabs_)) {
            fail(DeriveKind::Document, name, issues.empty() ? std::string("its prefabs do not expand") : issues.back().text());
            return;
        }
        plans(renderer::document_texture_plans(*d_.db, expanded, d_.profile));
        bool impostor = false;
        for (const scene::LocalId id : expanded.all()) {
            const scene::Entity* e = expanded.find(id);
            for (const auto& [type, value] : e->components) { references(value); impostor = impostor || type == "Impostor"; }
        }
        for (const auto& [type, value] : expanded.singletons()) references(value);
        if (impostor) out_.impostors.push_back({name, std::move(expanded)});
    }

    const DeriveNeedsDesc& d_;
    DeriveNeeds& out_;
    scene::PrefabCache prefabs_;
    scene::PrefabLoader loader_;
    std::set<std::pair<std::string, std::string>> seen_;
    std::set<std::string> failed_, texture_keys_, slice_keys_;
    std::set<std::uint64_t> pages_, clips_;
    std::map<std::string, DeriveNeeds::ModelMeshes> meshes_;
    std::vector<std::string> documents_;
};

}  // namespace

void list_derive_needs(const DeriveNeedsDesc& desc, DeriveNeeds& out) { Finder(desc, out).run(); }

}  // namespace jage::player
