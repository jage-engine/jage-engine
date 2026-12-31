// source: own, manual 46 "Drawing sprites"

// Sprites through the instance store (manual 46, "Drawing sprites"): pages, bindings, the quad and the built-in material.
#include <algorithm>
#include <string>

#include "jage/core/diagnostics.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/components.hpp"

namespace jage::renderer {

std::uint64_t Renderer::add_sprite_page(std::uint64_t page, std::string_view texture_key, bool array, bool owns_texture) {
    if (page == 0 || textures_->find(texture_key) == 0) return 0;
    SpritePage& p = sprite_pages_[page];
    if (p.block == 0) p.block = create_property_block();
    PropertyBlock* block = property_block(p.block);
    if (block == nullptr) return 0;
    p.texture = std::string(texture_key);
    p.array = array;
    p.owns_texture = owns_texture;
    block->clear();
    block->set_texture("_BaseMap", p.texture);
    block->set_float("_SpriteArray", array ? 1.0f : 0.0f);
    for (auto& [id, b] : sprite_bindings_) if (b.page == page) b.block = p.block;
    ++sprite_version_;
    // an asset's page answers for its id: an atlas id or a Multiple texture's binds, preloads and pins like a sprite's
    if (owns_texture) {
        const std::lock_guard lock(await_mutex_);
        bound_sprite_ids_.insert(page);
    }
    return p.block;
}

std::vector<std::uint64_t> Renderer::sprite_page_members(std::uint64_t page) const {
    std::vector<std::uint64_t> out;
    for (const auto& [id, b] : sprite_bindings_) if (b.page == page) out.push_back(id);
    std::ranges::sort(out);
    return out;
}

std::vector<std::uint64_t> Renderer::asset_sprite_pages() const {
    std::vector<std::uint64_t> out;
    for (const auto& [id, p] : sprite_pages_) if (p.owns_texture) out.push_back(id);
    std::ranges::sort(out);
    return out;
}

std::string_view Renderer::sprite_page_texture(std::uint64_t page) const noexcept {
    const auto it = sprite_pages_.find(page);
    return it == sprite_pages_.end() ? std::string_view() : std::string_view(it->second.texture);
}

bool Renderer::replace_sprite_page_texture(std::uint64_t page, std::string_view texture_key) {
    const auto it = sprite_pages_.find(page);
    if (it == sprite_pages_.end() || textures_->find(texture_key) == 0) return false;
    if (it->second.texture == texture_key) return true;
    const std::string old = it->second.texture;
    const bool owned = it->second.owns_texture;
    if (add_sprite_page(page, texture_key, it->second.array, owned) == 0) return false;
    if (owned) remove_unread_texture(old);
    return true;
}

bool Renderer::update_sprite_binding(std::uint64_t sprite, SpriteBinding binding) {
    const auto it = sprite_bindings_.find(sprite);
    if (it == sprite_bindings_.end() || it->second.page != binding.page) return false;
    binding.block = it->second.block;
    binding.array = it->second.array;
    it->second = binding;
    ++sprite_version_;
    return true;
}

std::uint64_t Renderer::sprite_page_block(std::uint64_t page) const noexcept {
    const auto it = sprite_pages_.find(page);
    return it == sprite_pages_.end() ? 0 : it->second.block;
}

std::uint32_t Renderer::sprite_page_sprites(std::uint64_t page) const noexcept {
    const auto it = sprite_pages_.find(page);
    return it == sprite_pages_.end() ? 0 : it->second.sprites;
}

bool Renderer::bind_sprite(std::uint64_t sprite, SpriteBinding binding, AssetOwner owner) {
    const auto it = sprite_pages_.find(binding.page);
    if (sprite == 0 || it == sprite_pages_.end()) return false;
    binding.block = it->second.block;
    binding.array = it->second.array;
    const auto [at, fresh] = sprite_bindings_.try_emplace(sprite, binding);
    if (!fresh && at->second.page != binding.page) {
        const std::uint64_t old = at->second.page;
        at->second = binding;
        ++it->second.sprites;
        if (const auto o = sprite_pages_.find(old); o != sprite_pages_.end() && --o->second.sprites == 0 && o->second.owns_texture) release_sprite_page(old);
    } else {
        at->second = binding;
        if (fresh) ++it->second.sprites;
    }
    ++sprite_version_;
    if (!runtime_sprite_pages_.contains(binding.page)) {
        own_asset(sprite, owner);
        const std::lock_guard lock(await_mutex_);
        bound_sprite_ids_.insert(sprite);
    }
    return true;
}

void Renderer::unbind_sprite(std::uint64_t sprite) {
    const auto it = sprite_bindings_.find(sprite);
    if (it == sprite_bindings_.end()) return;
    const std::uint64_t page = it->second.page;
    sprite_bindings_.erase(it);
    ++sprite_version_;
    // a Single texture's id is its page's as well: bound while the page is
    if (const auto own = sprite_pages_.find(sprite); own == sprite_pages_.end() || !own->second.owns_texture) {
        const std::lock_guard lock(await_mutex_);
        bound_sprite_ids_.erase(sprite);
    }
    if (const auto p = sprite_pages_.find(page); p != sprite_pages_.end() && p->second.sprites > 0 && --p->second.sprites == 0 && p->second.owns_texture) release_sprite_page(page);
}

const SpriteBinding* Renderer::sprite_binding(std::uint64_t sprite) const noexcept {
    const auto it = sprite_bindings_.find(sprite);
    return it == sprite_bindings_.end() ? nullptr : &it->second;
}

void Renderer::release_sprite_page(std::uint64_t page) {
    const auto it = sprite_pages_.find(page);
    if (it == sprite_pages_.end()) return;
    // the page's derived materials return their record slots with its block
    (void)destroy_property_block(it->second.block);
    const bool owned = it->second.owns_texture;
    const std::string texture = std::move(it->second.texture);
    sprite_pages_.erase(it);
    ++sprite_version_;
    if (!owned) return;
    {
        const std::lock_guard lock(await_mutex_);
        if (!sprite_bindings_.contains(page)) bound_sprite_ids_.erase(page);
    }
    remove_unread_texture(texture);
}

bool Renderer::free_sprite_asset(std::uint64_t id) {
    if (!sprite_bindings_.contains(id)) return false;
    unbind_sprite(id);
    return true;
}

bool Renderer::kept_by_pin(std::uint64_t id) const noexcept {
    if (pins_.contains(id)) return true;
    const auto it = sprite_bindings_.find(id);
    return it != sprite_bindings_.end() && pins_.contains(it->second.page);
}

void Renderer::preload_sprites(std::span<const std::uint64_t> ids) {
    const bool awaiting = awaits_now();
    for (const std::uint64_t id : ids) {
        if (id == 0) continue;
        pin_asset(id);
        if (sprite_bindings_.contains(id) || sprite_pages_.contains(id)) continue;
        if (awaiting) (void)await_sprite_settled(id);
        else note_missed(id, MissedAsset::Sprite);
    }
    if (awaiting) hand_new_awaits();
}

void Renderer::release_preloaded_sprites(std::span<const std::uint64_t> ids) {
    for (const std::uint64_t id : ids) unpin_asset(id);
}

std::uint64_t Renderer::create_sprite(std::string_view texture_key, const assets::SpriteRect& rect, schema::Vec2 pivot, float pixels_per_unit, const std::uint16_t (&border)[4]) {
    const std::uint32_t index = textures_->find(texture_key);
    if (index == 0 || rect.width == 0 || rect.height == 0 || !(pixels_per_unit > 0)) return 0;
    const auto size = textures_->size(texture_key);
    if (size[0] > 0xFFFFu || size[1] > 0xFFFFu || rect.x > size[0] || rect.y > size[1] || rect.width > size[0] - rect.x || rect.height > size[1] - rect.y) return 0;
    const std::uint64_t id = runtime_id("sprite", std::string(texture_key) + "#" + std::to_string(++runtime_sprite_serial_));
    if (add_sprite_page(id, texture_key, false) == 0) return 0;
    runtime_sprite_pages_[id] = RuntimeSprite{std::string(texture_key), rect, size[0], size[1]};
    SpriteBinding b;
    b.page = id;
    b.x = static_cast<std::uint16_t>(rect.x);
    b.y = static_cast<std::uint16_t>(size[1] - rect.y - rect.height);
    b.width = b.untrimmed_width = static_cast<std::uint16_t>(rect.width);
    b.height = b.untrimmed_height = static_cast<std::uint16_t>(rect.height);
    b.page_width = static_cast<std::uint16_t>(size[0]);
    b.page_height = static_cast<std::uint16_t>(size[1]);
    for (int i = 0; i < 4; ++i) b.border[i] = border[i];
    b.pivot = pivot;
    b.pixels_per_unit = pixels_per_unit;
    return bind_sprite(id, b) ? id : 0;
}

void Renderer::destroy_sprite(std::uint64_t sprite) {
    unbind_sprite(sprite);
    if (runtime_sprite_pages_.erase(sprite) != 0) release_sprite_page(sprite);
}

std::array<std::uint32_t, 2> Renderer::runtime_sprite_texture_size(std::uint64_t sprite) const {
    const auto it = runtime_sprite_pages_.find(sprite);
    if (it == runtime_sprite_pages_.end() || textures_->find(it->second.texture) == 0) return {0, 0};
    const auto size = textures_->size(it->second.texture);
    const assets::SpriteRect& r = it->second.rect;
    if (size[0] > 0xFFFFu || size[1] > 0xFFFFu || r.x > size[0] || r.y > size[1] || r.width > size[0] - r.x || r.height > size[1] - r.y) return {0, 0};
    return {size[0], size[1]};
}

void Renderer::sync_runtime_sprites() {
    for (auto& [id, rs] : runtime_sprite_pages_) {
        const std::array<std::uint32_t, 2> size = runtime_sprite_texture_size(id);
        if (size[0] == rs.width && size[1] == rs.height) continue;
        rs.width = size[0];
        rs.height = size[1];
        const auto bit = sprite_bindings_.find(id);
        if (bit == sprite_bindings_.end()) continue;
        SpriteBinding& b = bit->second;
        ++sprite_version_;
        // gone or too small: an empty rect draws nothing, and without its page no block names the texture
        if (size[0] == 0) {
            b.width = b.height = 0;
            release_sprite_page(id);
            continue;
        }
        if (!sprite_pages_.contains(id) && add_sprite_page(id, rs.texture, false) == 0) { b.width = b.height = 0; rs.width = rs.height = 0; continue; }
        SpritePage& page = sprite_pages_[id];
        page.sprites = 1;
        b.block = page.block;
        b.x = static_cast<std::uint16_t>(rs.rect.x);
        b.y = static_cast<std::uint16_t>(size[1] - rs.rect.y - rs.rect.height);
        b.width = b.untrimmed_width = static_cast<std::uint16_t>(rs.rect.width);
        b.height = b.untrimmed_height = static_cast<std::uint16_t>(rs.rect.height);
        b.page_width = static_cast<std::uint16_t>(size[0]);
        b.page_height = static_cast<std::uint16_t>(size[1]);
    }
}

void Renderer::ensure_sprite_assets() {
    if (sprite_bindings_.empty()) return;
    if (bound_mesh(kSpriteQuadMeshId) == 0) {
        // the unit quad: the vertex stage reads its position as the corner (sprite_vertex), the record's world places it
        std::vector<GpuVertex> v(4);
        const float corners[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
        for (std::size_t i = 0; i < 4; ++i) v[i] = GpuVertex{corners[i][0], corners[i][1], 0, 0, 0, 1, 1, 0, 0, 1, corners[i][0], 1.0f - corners[i][1], 0, 0, 0xFFFFFFFFu, 0};
        const std::uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
        const std::uint32_t mesh = meshes_->add_vertices("jage/sprite-quad", v, idx);
        if (mesh != 0) bind_mesh(kSpriteQuadMeshId, mesh);
    }
    if (bound_mesh(kSpriteGridMeshId) == 0) {
        // Sliced and Tiled: 4 x 4 vertices at 0, 1/3, 2/3 and 1, so culling and picking see the rect; sprite_vertex moves the inner lines
        std::vector<GpuVertex> v(16);
        for (std::uint32_t j = 0; j < 4; ++j)
            for (std::uint32_t i = 0; i < 4; ++i) {
                const float x = static_cast<float>(i) / 3.0f, y = static_cast<float>(j) / 3.0f;
                v[j * 4 + i] = GpuVertex{x, y, 0, 0, 0, 1, 1, 0, 0, 1, x, 1.0f - y, 0, 0, 0xFFFFFFFFu, 0};
            }
        std::vector<std::uint32_t> idx;
        for (std::uint32_t j = 0; j < 3; ++j)
            for (std::uint32_t i = 0; i < 3; ++i) {
                const std::uint32_t a = j * 4 + i, b = a + 1, c = a + 5, d = a + 4;
                idx.insert(idx.end(), {a, b, c, a, c, d});
            }
        const std::uint32_t mesh = meshes_->add_vertices("jage/sprite-grid", v, idx);
        if (mesh != 0) bind_mesh(kSpriteGridMeshId, mesh);
    }
    if (!material_binding_.contains(kSpriteMaterialId)) {
        GpuMaterial m;
        m.flags = kTransparent | kUnlit | kDoubleSided;
        m.render_state = make_render_state(urp_render_state(SurfaceType::Transparent, BlendMode::Alpha, false, RenderFace::Both));
        m.sampler = textures_->clamp_sampler();
        const std::uint32_t index = materials_->add("jage/sprite-unlit", m, kSpriteShader, true, true);
        materials_->set_queue(index, 3000);
        if (materials_->record(index) != nullptr) bind_material(kSpriteMaterialId, index);
    }
    if (!material_binding_.contains(kSpriteMaskMaterialId)) {
        // a mask's events: no colour (blend Zero, One), no depth write, depth test Always, so push and pop cover the same samples
        GpuMaterial m;
        m.flags = kTransparent | kUnlit | kDoubleSided;
        RenderState rs;
        rs.blend = true;
        rs.src_color = rhi::BlendFactor::Zero; rs.dst_color = rhi::BlendFactor::One;
        rs.src_alpha = rhi::BlendFactor::Zero; rs.dst_alpha = rhi::BlendFactor::One;
        rs.depth_write = false;
        rs.cull = 0;
        rs.ztest = 1 + static_cast<std::uint32_t>(StencilCompare::Always);
        m.render_state = make_render_state(rs);
        m.sampler = textures_->clamp_sampler();
        const std::uint32_t index = materials_->add("jage/sprite-mask", m, kSpriteMaskShader, true, true);
        materials_->set_queue(index, 3000);
        if (materials_->record(index) != nullptr) bind_material(kSpriteMaskMaterialId, index);
    }
}

void Renderer::report_sprite_rows(const ecs::World& world) {
    const auto who = [&](ecs::Entity e) { return entity_label(world, e); };
    for (const ecs::Entity e : extractor_.mesh_and_sprite) core::emit(core::Severity::Warning, "renderer", who(e) + ": a MeshRenderer and a SpriteRenderer on one entity: the MeshRenderer draws");
    for (const ecs::Entity e : extractor_.mask_beside_renderer) core::emit(core::Severity::Warning, "renderer", who(e) + ": a SpriteMask beside a renderer masks nothing (the SpriteRenderer or MeshRenderer on the entity draws); put the mask on an entity of its own");
    for (const ecs::Entity e : extractor_.sprite_overrides) core::emit(core::Severity::Warning, "renderer", who(e) + ": a sprite ignores its MaterialOverride; RendererUserValue passes per-sprite values");
}

}  // namespace jage::renderer
