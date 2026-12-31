// source: own, manual 46 "Builds, release, streaming and preload"

// Sprite pages as the binders read them (manual 46, "Builds, release and streaming"): a built client's sprite table, a project's
// derivations, the upload with every sprite of a page, and the project binder.
#include "jage/renderer/sprite_assets.hpp"

#include <algorithm>

#include "jage/assets/sprite.hpp"
#include "jage/assets/sprite_atlas.hpp"
#include "jage/assets/sprite_build.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::renderer {
namespace {

SpriteBinding binding_of(const assets::SpriteAtlasBlob& blob, const assets::SpriteAtlasEntry& e, std::uint64_t page) {
    SpriteBinding b;
    b.page = page;
    b.layer = e.layer;
    b.x = e.x; b.y = e.y; b.width = e.width; b.height = e.height;
    b.page_width = b.page_height = static_cast<std::uint16_t>(blob.layer_size);
    b.trim_x = e.trim_x; b.trim_y = e.trim_y;
    b.untrimmed_width = e.untrimmed_width; b.untrimmed_height = e.untrimmed_height;
    for (int i = 0; i < 4; ++i) b.border[i] = e.border[i];
    b.pivot = {e.pivot.x, e.pivot.y};
    b.pixels_per_unit = e.pixels_per_unit;
    return b;
}

SpriteBinding binding_of(const assets::SpriteBuildSprite& s, std::uint64_t page) {
    SpriteBinding b;
    b.page = page;
    b.layer = s.layer;
    b.x = s.x; b.y = s.y; b.width = s.width; b.height = s.height;
    b.page_width = s.page_width; b.page_height = s.page_height;
    b.trim_x = s.trim_x; b.trim_y = s.trim_y;
    b.untrimmed_width = s.untrimmed_width; b.untrimmed_height = s.untrimmed_height;
    for (int i = 0; i < 4; ++i) b.border[i] = s.border[i];
    b.pivot = {s.pivot.x, s.pivot.y};
    b.pixels_per_unit = s.pixels_per_unit;
    return b;
}

// a loose sprite in its texture: the rect from the bottom-left in source texels, the page the source's size
SpriteBinding loose_binding(const assets::SpriteDef& d, float pixels_per_unit, std::uint32_t width, std::uint32_t height, std::uint64_t page) {
    SpriteBinding b;
    b.page = page;
    b.x = static_cast<std::uint16_t>(d.rect.x);
    b.y = static_cast<std::uint16_t>(height - d.rect.y - d.rect.height);
    b.width = b.untrimmed_width = static_cast<std::uint16_t>(d.rect.width);
    b.height = b.untrimmed_height = static_cast<std::uint16_t>(d.rect.height);
    b.page_width = static_cast<std::uint16_t>(width);
    b.page_height = static_cast<std::uint16_t>(height);
    for (int i = 0; i < 4; ++i) b.border[i] = d.border[i];
    b.pivot = {d.pivot.x, d.pivot.y};
    b.pixels_per_unit = pixels_per_unit;
    return b;
}

// a page's store key names its content, so a re-packed atlas or a changed texture uploads beside the page it replaces
std::string atlas_key(std::uint64_t atlas, std::string_view profile, const core::Sha256& content) { return "sprite-atlas:" + assets::AssetId{atlas}.str() + ":" + std::string(profile) + ":" + content.hex().substr(0, 16); }
std::string texture_key(std::uint64_t texture, const core::Sha256& content) { return "sprite-texture:" + assets::AssetId{texture}.str() + ":" + content.hex().substr(0, 16); }

bool metadata_size(const assets::AssetRecord& rec, std::uint32_t& width, std::uint32_t& height) {
    const core::json::Value* w = rec.metadata.find("width");
    const core::json::Value* h = rec.metadata.find("height");
    if (w == nullptr || h == nullptr || w->type() != core::json::Type::Int || h->type() != core::json::Type::Int || w->as_int() < 1 || h->as_int() < 1 || w->as_int() > 0xFFFF || h->as_int() > 0xFFFF) return false;
    width = static_cast<std::uint32_t>(w->as_int());
    height = static_cast<std::uint32_t>(h->as_int());
    return true;
}

std::uint64_t blob_bytes(const assets::TextureBlob& t) {
    std::uint64_t n = 0;
    for (const assets::TextureMip& m : t.mips) n += m.bytes.size();
    return n;
}

// the texture's effective import settings: its sampler, colour space and role as its import ran
void texture_settings(assets::Database& db, const std::string& path, assets::SamplerSettings& sampler, MaterialTextureImport& imp) {
    const auto manifest = db.manifest_snapshot();
    const assets::ManifestEntry* me = manifest != nullptr ? manifest->find_path(path) : nullptr;
    const core::json::Value settings = assets::texture_effective_settings(me != nullptr ? &me->settings : nullptr);
    std::string ignored;
    (void)assets::parse_sampler_settings(settings, sampler, ignored);
    (void)texture_import_from_settings(settings, imp);
}

// a loose texture's page from its source when no derivation names it: the import's intermediate, else the shipped source
bool loose_image(assets::Database& db, const assets::AssetRecord& rec, bool srgb, assets::Image& out, std::string& error) {
    assets::TextureRole role = assets::TextureRole::Color;
    if (assets::read_texture_image(db, rec.id, out, role)) { out.srgb = srgb && out.format == assets::PixelFormat::RGBA8; return true; }
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(db.checked_file(rec.path), bytes) || !assets::decode_image(bytes, out, error)) { error = rec.path + ": the sprite texture does not read" + (error.empty() ? std::string() : ": " + error); return false; }
    out.srgb = srgb && out.format == assets::PixelFormat::RGBA8;
    return true;
}

bool prepare_built(assets::Database& db, const assets::SpriteBuildTable& table, std::uint64_t id, PreparedSpritePage& out, std::string& error) {
    const assets::AssetId wanted = db.resolve_id(assets::AssetId{id});
    std::uint64_t atlas = 0, texture = 0;
    if (const assets::SpriteBuildSprite* s = table.sprite(wanted)) {
        if (s->atlas.valid()) atlas = s->atlas.value;
        else texture = s->texture.value;
    } else if (table.atlas(wanted) != nullptr) atlas = wanted.value;
    else { error = "sprite " + wanted.str() + ": not in the build's sprite table"; return false; }
    if (atlas != 0) {
        const assets::SpriteBuildAtlas* a = table.atlas(assets::AssetId{atlas});
        assets::SpriteAtlasBlob blob;
        std::vector<std::uint8_t> bytes;
        if (!db.derivations().read(a->key, bytes) || !assets::deserialize_sprite_atlas(bytes, blob)) { error = a->path + ": the build's atlas blob does not read"; return false; }
        if (blob.layer_size != a->layer_size || blob.layer_count != a->layer_count || blob.layers.size() != a->layer_count || !assets::sprite_atlas_matches_profile(blob, table.profile)) { error = a->path + ": the atlas blob disagrees with the sprite table"; return false; }
        out.page = atlas;
        out.array = true;
        out.texture_key = atlas_key(atlas, table.profile, a->key);
        out.sampler.filter = blob.filter;
        out.sampler.wrap_u = out.sampler.wrap_v = out.sampler.wrap_w = assets::TextureWrap::Clamp;
        out.layers = std::move(blob.layers);
        for (const assets::TextureBlob& l : out.layers) out.bytes += blob_bytes(l);
    } else {
        const auto rec = db.find(assets::AssetId{texture});
        if (rec == nullptr) { error = "sprite texture " + assets::AssetId{texture}.str() + ": not in the build"; return false; }
        MaterialTextureImport imp;
        texture_settings(db, rec->path, out.sampler, imp);
        out.page = texture;
        const assets::SpriteBuildSprite* s = table.sprite(wanted);
        // the table's page is its texture's size, which every sprite of the texture shares
        std::uint32_t width = 0, height = 0;
        if (!metadata_size(*rec, width, height)) { error = rec->path + ": the build's record has no size of the sprite texture"; return false; }
        for (const assets::SpriteBuildSprite& o : table.sprites)
            if (!o.atlas.valid() && o.texture.value == texture && (o.page_width != width || o.page_height != height)) { error = rec->path + ": the sprite table's page is not the texture's " + std::to_string(width) + " x " + std::to_string(height); return false; }
        if (s->has_texture_key) {
            assets::TextureBlob blob;
            std::vector<std::uint8_t> bytes;
            if (!db.derivations().read(s->texture_key, bytes) || !assets::deserialize_texture(bytes, blob)) { error = rec->path + ": the build's sprite texture blob does not read"; return false; }
            out.texture_key = texture_key(texture, s->texture_key);
            out.bytes = blob_bytes(blob);
            out.layers.push_back(std::move(blob));
        } else {
            if (!loose_image(db, *rec, imp.srgb != 0, out.image, error)) return false;
            if (out.image.width != width || out.image.height != height) { error = rec->path + ": the shipped image is not the sprite table's " + std::to_string(width) + " x " + std::to_string(height); return false; }
            out.texture_key = texture_key(texture, core::sha256(out.image.pixels));
            out.bytes = out.image.pixels.size();
        }
    }
    for (const assets::SpriteBuildSprite& s : table.sprites) {
        if (atlas != 0 ? s.atlas.value != atlas : (s.atlas.valid() || s.texture.value != texture)) continue;
        out.sprites.emplace_back(s.id.value, binding_of(s, out.page));
        if (s.single) out.sprites.emplace_back(s.texture.value, binding_of(s, out.page));
    }
    std::ranges::sort(out.sprites, [](const auto& a, const auto& b) { return a.first < b.first; });
    return true;
}

bool prepare_project(assets::Database& db, std::uint64_t id, std::string_view profile, PreparedSpritePage& out, std::string& error) {
    std::string atlas_path;
    std::uint64_t atlas = 0;
    assets::SpriteInfo info;
    std::shared_ptr<const assets::AssetRecord> texture;
    if (const auto rec = db.find(assets::AssetId{id}); rec != nullptr && assets::is_sprite_atlas_path(rec->path)) {
        atlas_path = rec->path;
        atlas = rec->id.value;
    } else {
        if (!assets::read_sprite(db, assets::AssetId{id}, info)) { error = "sprite " + assets::AssetId{id}.str() + ": no sprite of a texture in sprite mode"; return false; }
        texture = db.find(info.texture);
        if (texture == nullptr) { error = "sprite " + info.id.str() + ": its texture is gone"; return false; }
        atlas_path = assets::sprite_atlas_of(db, texture->path);
        if (!atlas_path.empty()) if (const auto doc = db.find_path(atlas_path)) atlas = doc->id.value;
    }
    if (atlas != 0) {
        assets::SpriteAtlasBlob blob;
        core::Sha256 key;
        if (!assets::derive_sprite_atlas(db, atlas_path, profile, blob, error, nullptr, &key)) { if (error.empty()) error = atlas_path + ": the atlas does not derive"; return false; }
        out.page = atlas;
        out.array = true;
        out.texture_key = atlas_key(atlas, profile, key);
        out.sampler.filter = blob.filter;
        out.sampler.wrap_u = out.sampler.wrap_v = out.sampler.wrap_w = assets::TextureWrap::Clamp;
        for (const assets::SpriteAtlasEntry& e : blob.entries) {
            out.sprites.emplace_back(e.sprite.value, binding_of(blob, e, atlas));
            // a Single member's texture id stands for its sprite
            if (const auto owner = db.find_subasset_owner(e.sprite); owner != nullptr) {
                assets::SpriteImport table;
                std::string ignored;
                if (assets::read_sprite_table(owner->metadata, table, ignored) && table.mode == assets::SpriteMode::Single) out.sprites.emplace_back(owner->id.value, binding_of(blob, e, atlas));
            }
        }
        out.layers = std::move(blob.layers);
        for (const assets::TextureBlob& l : out.layers) out.bytes += blob_bytes(l);
    } else {
        if (info.texture_width > 0xFFFFu || info.texture_height > 0xFFFFu) { error = texture->path + ": over 65535 texels"; return false; }
        MaterialTextureImport imp;
        texture_settings(db, texture->path, out.sampler, imp);
        const bool srgb = imp.srgb != 0;
        const assets::TextureRole role = imp.normal_map ? assets::TextureRole::Normal : assets::TextureRole::Color;
        out.page = texture->id.value;
        DerivedTexturePlan plan;
        assets::TextureBlob blob;
        if (plan_derived_texture(db, texture->path, role, srgb, plan, true, profile) && derive_planned_texture(db.derivations(), plan, blob, error)) {
            out.texture_key = texture_key(texture->id.value, plan.key);
            out.bytes = blob_bytes(blob);
            out.layers.push_back(std::move(blob));
        } else {
            error.clear();
            if (!loose_image(db, *texture, srgb, out.image, error)) return false;
            out.texture_key = texture_key(texture->id.value, core::sha256(out.image.pixels));
            out.bytes = out.image.pixels.size();
        }
        assets::SpriteImport table;
        if (!assets::read_sprite_table(texture->metadata, table, error)) { error = texture->path + ": " + error; return false; }
        for (const assets::SpriteDef& d : table.sprites) {
            const SpriteBinding b = loose_binding(d, table.pixels_per_unit, info.texture_width, info.texture_height, out.page);
            out.sprites.emplace_back(assets::AssetId::sub(texture->id, assets::sprite_subasset_name(d.name)).value, b);
            if (table.mode == assets::SpriteMode::Single) out.sprites.emplace_back(texture->id.value, b);
        }
    }
    std::ranges::sort(out.sprites, [](const auto& a, const auto& b) { return a.first < b.first; });
    return true;
}

}  // namespace

std::string sprite_bind_profile(assets::Database& db) {
    const assets::SpriteBuildTableView view = assets::project_sprite_table(db.root());
    return view.state == assets::SpriteBuildTableState::Read ? view.table->profile : std::string(kBindTextureProfile);
}

std::uint64_t sprite_page_of(assets::Database& db, std::uint64_t id) {
    if (id == 0) return 0;
    const assets::SpriteBuildTableView view = assets::project_sprite_table(db.root());
    if (view.state == assets::SpriteBuildTableState::Read) {
        const assets::AssetId wanted = db.resolve_id(assets::AssetId{id});
        if (const assets::SpriteBuildSprite* s = view.table->sprite(wanted)) return s->atlas.valid() ? s->atlas.value : s->texture.value;
        return view.table->atlas(wanted) != nullptr ? wanted.value : 0;
    }
    if (view.state == assets::SpriteBuildTableState::Refused) return 0;
    if (const auto rec = db.find(assets::AssetId{id}); rec != nullptr && assets::is_sprite_atlas_path(rec->path)) return rec->id.value;
    assets::SpriteInfo info;
    if (!assets::read_sprite(db, assets::AssetId{id}, info)) return 0;
    const auto texture = db.find(info.texture);
    if (texture == nullptr) return 0;
    const std::string atlas = assets::sprite_atlas_of(db, texture->path);
    if (atlas.empty()) return info.texture.value;
    const auto doc = db.find_path(atlas);
    return doc != nullptr ? doc->id.value : 0;
}

bool prepare_sprite_page(assets::Database& db, std::uint64_t id, std::string_view profile, PreparedSpritePage& out, std::string& error) {
    out = PreparedSpritePage{};
    const assets::SpriteBuildTableView view = assets::project_sprite_table(db.root());
    if (view.state == assets::SpriteBuildTableState::Refused) { error = view.error; return false; }
    if (view.state == assets::SpriteBuildTableState::Read) return prepare_built(db, *view.table, id, out, error);
    return prepare_project(db, id, profile, out, error);
}

bool upload_sprite_page(Renderer& renderer, const PreparedSpritePage& page, Renderer::AssetOwner owner, std::uint64_t id, std::string& error) {
    TextureStore& textures = renderer.textures();
    if (textures.find(page.texture_key) == 0) {
        if (page.array) {
            const std::uint32_t most = renderer.device().capabilities().max_texture_layers;
            if (page.layers.size() > most) { error = "sprite page " + assets::AssetId{page.page}.str() + ": " + std::to_string(page.layers.size()) + " layers, the device takes at most " + std::to_string(most) + " in an array texture"; return false; }
        }
        textures.set_sampler_settings(page.texture_key, page.sampler);
        const std::uint32_t index = page.array ? textures.add_encoded_array(page.texture_key, page.layers)
                                  : !page.layers.empty() ? textures.add_derived(page.texture_key, page.layers.front())
                                  : textures.add_image(page.texture_key, page.image);
        if (index == 0) { error = "sprite page " + assets::AssetId{page.page}.str() + ": its texture did not upload"; return false; }
    }
    // a page bound before with other content (a re-packed atlas) takes the new texture, and its sprites their new rects
    const bool fresh = renderer.sprite_page_block(page.page) == 0;
    const bool replaced = !fresh && renderer.sprite_page_texture(page.page) != page.texture_key;
    if (fresh && renderer.add_sprite_page(page.page, page.texture_key, page.array, true) == 0) { error = "sprite page " + assets::AssetId{page.page}.str() + ": no property block"; return false; }
    if (replaced && !renderer.replace_sprite_page_texture(page.page, page.texture_key)) { error = "sprite page " + assets::AssetId{page.page}.str() + ": its new texture did not bind"; return false; }
    // the page's own id (an atlas, a Multiple texture) asks for every sprite of it
    const bool whole = id == page.page;
    for (const auto& [sprite, binding] : page.sprites) {
        const bool asked = whole || sprite == id;
        const Renderer::AssetOwner who = asked ? owner : Renderer::AssetOwner::Scenes;
        if (const SpriteBinding* bound = renderer.sprite_binding(sprite); bound != nullptr && bound->page == page.page) {
            if (replaced) (void)renderer.update_sprite_binding(sprite, binding);
            if (asked) renderer.own_asset(sprite, who);
            continue;
        }
        (void)renderer.bind_sprite(sprite, binding, who);
    }
    if (replaced)
        for (const std::uint64_t gone : renderer.sprite_page_members(page.page))
            if (!std::ranges::binary_search(page.sprites, gone, {}, [](const auto& p) { return p.first; })) renderer.unbind_sprite(gone);
    if (whole) renderer.own_asset(page.page, owner);
    return true;
}

bool refresh_sprite_page(Renderer& renderer, assets::Database& db, std::uint64_t id, std::string& error, std::string_view profile) {
    PreparedSpritePage page;
    const std::string prof = profile.empty() ? sprite_bind_profile(db) : std::string(profile);
    if (!prepare_sprite_page(db, id, prof, page, error)) return false;
    if (renderer.sprite_page_block(page.page) == 0) return true;
    return upload_sprite_page(renderer, page, Renderer::AssetOwner::Scenes, 0, error);
}

bool bind_sprite_asset(Renderer& renderer, assets::Database& db, std::uint64_t id, std::string& error, std::string_view profile, Renderer::AssetOwner owner) {
    if (renderer.sprite_binding(id) != nullptr || renderer.sprite_page_block(id) != 0) {
        // bound already: the owner takes it, and a page's id every sprite of the page
        if (renderer.sprite_page_block(id) != 0) for (const std::uint64_t s : renderer.sprite_page_members(id)) renderer.own_asset(s, owner);
        renderer.own_asset(id, owner);
        return true;
    }
    PreparedSpritePage page;
    const std::string prof = profile.empty() ? sprite_bind_profile(db) : std::string(profile);
    if (!prepare_sprite_page(db, id, prof, page, error) || !upload_sprite_page(renderer, page, owner, id, error)) return false;
    if (renderer.sprite_binding(id) == nullptr && renderer.sprite_page_block(id) == 0) { error = "sprite " + assets::AssetId{id}.str() + ": not in its page"; return false; }
    return true;
}

}  // namespace jage::renderer
