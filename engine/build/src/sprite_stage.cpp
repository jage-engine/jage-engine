// jage build's sprite stage (manual 28, "Sprite atlases"): the atlases and loose sprite textures of a client and its sprite table.
#include "sprite_stage.hpp"

#include <algorithm>
#include <map>
#include <set>

#include "jage/assets/sprite.hpp"
#include "jage/assets/sprite_atlas.hpp"
#include "jage/core/json.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::build::detail {
namespace {

std::string pack_path(const core::Sha256& key) {
    const std::string hex = key.hex();
    return "cache/derived/" + hex.substr(0, 2) + "/" + hex;
}

// the derivation's bytes as the cache holds them, the ones a player reads by the key
bool cached_bytes(assets::Database& db, const core::Sha256& key, std::vector<std::uint8_t>& out) { return db.derivations().read(key, out); }

bool single_texture(const assets::AssetRecord& r) {
    assets::SpriteImport table;
    std::string ignored;
    return assets::read_sprite_table(r.metadata, table, ignored) && table.mode == assets::SpriteMode::Single;
}

}  // namespace

bool sprite_stage(assets::Database& db, std::string_view profile, SpriteStageOutput& out, std::string& error, const std::set<std::string>* excluded_paths) {
    out = SpriteStageOutput{};
    out.table.profile = std::string(profile);
    const std::map<std::string, std::string, std::less<>> members = assets::sprite_atlas_members(db);
    std::set<std::string> packed_atlases;
    for (const auto& [texture, atlas] : members) {
        if (excluded_paths != nullptr && (excluded_paths->contains(texture) || excluded_paths->contains(atlas))) continue;
        out.members.emplace(texture, atlas);
        packed_atlases.insert(atlas);
    }
    std::map<std::string, SpriteStageBlob, std::less<>> blobs;
    // every atlas that takes a member: its derivation of the profile, the blob a loose project derives under the same key
    for (const std::string& path : packed_atlases) {
        const auto doc = db.find_path(path);
        if (doc == nullptr) continue;
        assets::SpriteAtlasBlob blob;
        std::string warning;
        core::Sha256 key;
        if (!assets::derive_sprite_atlas(db, path, profile, blob, error, &warning, &key)) { error = "sprite atlas " + path + ": " + (error.empty() ? std::string("the derivation failed") : error); return false; }
        if (!warning.empty()) out.warnings.push_back("sprite atlas " + path + ": " + warning);
        std::vector<std::uint8_t> bytes;
        if (!cached_bytes(db, key, bytes)) bytes = assets::serialize_sprite_atlas(blob);
        out.bytes += bytes.size();
        out.layers += blob.layer_count;
        const bool neutral = blob.profile.empty() && blob.compression == assets::TextureCompression::None;
        blobs.try_emplace(pack_path(key), SpriteStageBlob{pack_path(key), path, key, std::move(bytes), neutral});
        out.table.atlases.push_back(assets::SpriteBuildAtlas{doc->id, path, blob.layer_size, blob.layer_count, key});
        for (const assets::SpriteAtlasEntry& e : blob.entries) {
            assets::SpriteBuildSprite s;
            s.id = e.sprite;
            s.atlas = doc->id;
            const auto owner = db.find_subasset_owner(e.sprite);
            if (owner == nullptr) { error = "sprite atlas " + path + ": sprite " + e.sprite.str() + " has no texture"; return false; }
            s.texture = owner->id;
            s.single = single_texture(*owner);
            s.layer = e.layer;
            s.x = e.x; s.y = e.y; s.width = e.width; s.height = e.height;
            s.trim_x = e.trim_x; s.trim_y = e.trim_y; s.untrimmed_width = e.untrimmed_width; s.untrimmed_height = e.untrimmed_height;
            s.page_width = s.page_height = static_cast<std::uint16_t>(blob.layer_size);
            for (int i = 0; i < 4; ++i) s.border[i] = e.border[i];
            s.pivot = e.pivot;
            s.pixels_per_unit = e.pixels_per_unit;
            out.table.sprites.push_back(s);
        }
    }
    // loose sprite textures: the derivation of their own import settings, which a built player binds by the table's key
    for (const assets::AssetRecord& r : db.records()) {
        if (r.kind != assets::Kind::Texture || r.metadata.find("sprites") == nullptr || members.contains(r.path) || (excluded_paths != nullptr && excluded_paths->contains(r.path))) continue;
        assets::SpriteImport table;
        if (!r.imported || !assets::read_sprite_table(r.metadata, table, error)) { error = "sprite texture " + r.path + ": " + (error.empty() ? r.error : error); return false; }
        const auto manifest = db.manifest_snapshot();
        const assets::ManifestEntry* me = manifest != nullptr ? manifest->find_path(r.path) : nullptr;
        renderer::MaterialTextureImport imp;
        (void)renderer::texture_import_from_settings(assets::texture_effective_settings(me != nullptr ? &me->settings : nullptr), imp);
        const assets::TextureRole role = imp.normal_map ? assets::TextureRole::Normal : assets::TextureRole::Color;
        renderer::DerivedTexturePlan plan;
        const bool planned = renderer::plan_derived_texture(db, r.path, role, imp.srgb != 0, plan, true, profile);
        if (planned) {
            assets::TextureBlob derived;
            if (!renderer::derive_planned_texture(db.derivations(), plan, derived, error)) { error = "sprite texture " + r.path + ": " + error; return false; }
            std::vector<std::uint8_t> bytes;
            if (!cached_bytes(db, plan.key, bytes)) { error = "sprite texture " + r.path + ": its derivation is not in the cache"; return false; }
            out.bytes += bytes.size();
            blobs.try_emplace(pack_path(plan.key), SpriteStageBlob{pack_path(plan.key), r.path, plan.key, std::move(bytes), !rhi::format_is_compressed(plan.target.format)});
        }
        for (const assets::SpriteDef& d : table.sprites) {
            assets::SpriteInfo info;
            const assets::AssetId id = assets::AssetId::sub(r.id, assets::sprite_subasset_name(d.name));
            if (!assets::read_sprite(db, id, info) || info.texture_width > 0xFFFFu || info.texture_height > 0xFFFFu) { error = "sprite texture " + r.path + ": sprite " + d.name + " does not read"; return false; }
            assets::SpriteBuildSprite s;
            s.id = id;
            s.texture = r.id;
            s.single = table.mode == assets::SpriteMode::Single;
            s.x = static_cast<std::uint16_t>(d.rect.x);
            s.y = static_cast<std::uint16_t>(info.texture_height - d.rect.y - d.rect.height);
            s.width = s.untrimmed_width = static_cast<std::uint16_t>(d.rect.width);
            s.height = s.untrimmed_height = static_cast<std::uint16_t>(d.rect.height);
            s.page_width = static_cast<std::uint16_t>(info.texture_width);
            s.page_height = static_cast<std::uint16_t>(info.texture_height);
            for (int i = 0; i < 4; ++i) s.border[i] = d.border[i];
            s.pivot = {d.pivot.x, d.pivot.y};
            s.pixels_per_unit = table.pixels_per_unit;
            s.texture_key = plan.key;
            s.has_texture_key = planned;
            out.table.sprites.push_back(s);
        }
    }
    std::ranges::sort(out.table.atlases, [](const auto& a, const auto& b) { return a.id.value < b.id.value; });
    std::ranges::sort(out.table.sprites, [](const auto& a, const auto& b) { return a.id.value < b.id.value; });
    for (std::size_t i = 1; i < out.table.sprites.size(); ++i)
        if (out.table.sprites[i].id == out.table.sprites[i - 1].id) { error = "sprite " + out.table.sprites[i].id.str() + " is in the sprite table twice"; return false; }
    for (auto& [path, blob] : blobs) out.blobs.push_back(std::move(blob));
    // the table writes what its reader takes: a refusal here is a build defect, named before anything ships
    assets::SpriteBuildTable again;
    if (!out.empty() && !assets::parse_sprite_build_table(assets::sprite_build_table_json(out.table), again, error)) { error = "the sprite table does not read back: " + error; return false; }
    return true;
}

}  // namespace jage::build::detail
