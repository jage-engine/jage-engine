// source: own, manual 46 "The transparent order"

// One transparent order per camera (manual 46, "The transparent order"): sprites, store buckets, procedural and indirect draws.
#include <algorithm>
#include <bit>
#include <cmath>
#include <string>
#include <tuple>
#include <unordered_map>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "cull_stage.hpp"

namespace jage::renderer {

bool transparent_before(const TransparentKey& a, const TransparentKey& b) noexcept {
    const auto l = std::tie(a.rank, a.order, a.phase, a.event, a.queue), r = std::tie(b.rank, b.order, b.phase, b.event, b.queue);
    if (l != r) return l < r;
    if (a.depth != b.depth) return a.depth > b.depth;
    return std::tie(a.material, a.atlas, a.mesh, a.stencil, a.cls, a.value) < std::tie(b.material, b.atlas, b.mesh, b.stencil, b.cls, b.value);
}

std::uint32_t depth_order_bits(float depth) noexcept {
    // a NaN takes one positive quiet NaN's bits, so its sign never depends on the architecture that made it
    const std::uint32_t u = depth != depth ? 0x7FC00000u : std::bit_cast<std::uint32_t>(depth + 0.0f);
    return (u & 0x80000000u) != 0 ? ~u : (u | 0x80000000u);
}

float quantised_sort_depth(float depth) noexcept { return std::round(depth * 1024.0f) / 1024.0f; }

void Renderer::set_sprite_settings(const SpriteSettings& settings) {
    if (settings == sprite_settings_) return;
    sprite_settings_ = settings;
    sorting_layer_warned_.clear();
    ++sprite_version_;  // the sprite words hold the ranks
}

float Renderer::sort_metric(const schema::Vec3& p, const Mat4& view) const noexcept {
    switch (sprite_settings_.transparency_sort) {
    case TransparencySort::Perspective: {
        const Mat4 camera = view.inverse_rigid();
        const float dx = p.x - camera.m[12], dy = p.y - camera.m[13], dz = p.z - camera.m[14];
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    }
    case TransparencySort::CustomAxis: {
        const schema::Vec3& a = sprite_settings_.transparency_sort_axis;
        return p.x * a.x + p.y * a.y + p.z * a.z;
    }
    case TransparencySort::Default:
    case TransparencySort::Orthographic:
        break;
    }
    return -view.transform_point(p).z;
}

std::uint8_t Renderer::sort_rank(std::uint32_t layer) {
    if (layer == 0 && !sprite_settings_.sorting_layers.empty() && sprite_settings_.sorting_layers.front().id == 0) return 0;
    bool known = true;
    const std::uint32_t rank = sprite_settings_.rank_of(layer, &known);
    if (!known) {
        const std::uint64_t world = frame_world_ != nullptr ? frame_world_->id() : 0;
        if (world != sorting_layer_warned_world_) { sorting_layer_warned_.clear(); sorting_layer_warned_world_ = world; }
        if (sorting_layer_warned_.insert(layer).second)
            core::emit(core::Severity::Warning, "renderer", "sorting layer id " + std::to_string(layer) + " is not in settings.sprites.sorting_layers: it draws as Default");
    }
    return static_cast<std::uint8_t>(std::min<std::uint32_t>(rank, 255));
}

std::uint32_t sprite_mask_stencil(std::uint8_t event) noexcept {
    return pack_stencil_state(MaterialStencil{StencilCompare::Always, 0, 0x0F, 0x0F, event == 0 ? StencilOp::IncWrap : StencilOp::DecWrap, StencilOp::Keep, StencilOp::Keep});
}

std::uint32_t sprite_interaction_stencil(std::uint8_t interaction) noexcept {
    if (interaction == 1) return pack_stencil_state(MaterialStencil{StencilCompare::LessEqual, 1, 0x0F, 0, StencilOp::Keep, StencilOp::Keep, StencilOp::Keep});
    if (interaction == 2) return pack_stencil_state(MaterialStencil{StencilCompare::Equal, 0, 0x0F, 0, StencilOp::Keep, StencilOp::Keep, StencilOp::Keep});
    return 0;
}

std::uint32_t stencil_outside_sprite_masks(std::uint32_t packed) noexcept {
    if (packed == 0) return 0;
    MaterialStencil s = unpack_material_stencil(packed);
    if (((s.read_mask | s.write_mask) & 0x0Fu) == 0) return packed;
    s.read_mask = static_cast<std::uint8_t>(s.read_mask & 0xF0u);
    s.write_mask = static_cast<std::uint8_t>(s.write_mask & 0xF0u);
    return pack_stencil_state(s);
}

void Renderer::order_transparents(const Mat4& view, const RenderSettings& settings, std::uint32_t lit_frame, bool low_profile) {
    const core::ScopedZone zone("sprite-sort", "renderer");
    sprite_draws_ = 0;
    mask_draws_ = 0;
    mask_interactions_ = false;
    if (stencil_turn_ != nullptr) stencil_turn_->mask_draws.clear();
    // the frame's sprites and their runs as statistics and profiler counters, whichever way the function ends
    struct Report {
        Renderer& r;
        ~Report() {
            r.stats_.sprites = static_cast<std::uint32_t>(r.sprite_units_.size());
            r.stats_.sprite_draws = r.sprite_draws_;
            core::counter("sprites", "renderer", r.stats_.sprites);
            core::counter("sprite-draws", "renderer", r.stats_.sprite_draws);
        }
    } report{*this};
    // a unit of a group list: a 3D bucket, a sprite, a mask's push or pop, or a sorting group drawn in place
    enum Kind : std::uint8_t { kBucket, kSprite, kPush, kPop, kGroup };
    struct Unit { TransparentKey key; std::uint32_t index = 0; Kind kind = kBucket; std::uint32_t list = 0; };
    const std::vector<ExtractedSortingGroup>& groups = extractor_.sorting_groups;
    std::unordered_map<std::uint64_t, std::uint32_t> group_index;
    for (std::uint32_t g = 0; g < groups.size(); ++g) group_index.emplace(groups[g].entity, g + 1);
    const auto list_of = [&](std::uint64_t entity) -> std::uint32_t {
        if (entity == 0 || group_index.empty()) return 0;
        const auto it = group_index.find(entity);
        return it == group_index.end() ? 0u : it->second;
    };
    std::vector<Unit> units;
    std::uint32_t procedural = 0, indirect = 0;
    for (std::uint32_t i = 0; i < buckets_.size(); ++i) {
        Bucket& b = buckets_[i];
        if (!b.transparent) continue;
        Unit u;
        u.index = i;
        u.list = list_of(b.sorting_group);
        u.key.rank = sort_rank(b.sorting_layer);
        u.key.order = static_cast<std::uint16_t>(static_cast<std::int32_t>(b.order_in_layer) + 32768);
        u.key.queue = static_cast<std::uint16_t>(std::min<std::uint32_t>(b.queue, 65535));
        u.key.depth = depth_order_bits(b.depth);
        // a store bucket by its key's place, which follows the store's slots, procedural and indirect draws in the order they were added
        if (b.sort_class == 1) { u.key.cls = 1; u.key.value = b.sort_index = procedural++; }
        else if (b.sort_class == 2) { u.key.cls = 2; u.key.value = b.sort_index = indirect++; }
        else { u.key.cls = 0; u.key.value = cull_ && b.cull_key < cull_->camera_places.size() ? cull_->camera_places[b.cull_key] : b.cull_key; b.sort_index = b.cull_key; }
        units.push_back(u);
    }
    // a sprite's depth by the camera's metric at its sort point, rounded; the camera's position found once
    const bool perspective = sprite_settings_.transparency_sort == TransparencySort::Perspective;
    const Mat4 camera = perspective ? view.inverse_rigid() : Mat4{};
    const auto depth_at = [&](const schema::Vec3& p) {
        float d = 0;
        if (perspective) {
            const float dx = p.x - camera.m[12], dy = p.y - camera.m[13], dz = p.z - camera.m[14];
            d = std::sqrt(dx * dx + dy * dy + dz * dz);
        } else {
            d = sort_metric(p, view);
        }
        return depth_order_bits(quantised_sort_depth(d));
    };
    const std::uint64_t world = frame_world_ != nullptr ? frame_world_->id() : 0;
    if (world != mask_warned_world_) { mask_range_warned_.clear(); mask_warned_world_ = world; }
    bool masks = false;
    for (std::uint32_t i = 0; i < sprite_units_.size(); ++i) {
        SpriteUnit& s = sprite_units_[i];
        s.key.rank = sort_rank(s.layer);
        s.key.depth = depth_at(s.point);
        const std::uint32_t list = s.group;
        const SpriteExtract* x = s.sprite < extractor_.sprites.size() ? &extractor_.sprites[s.sprite] : nullptr;
        if (x == nullptr || !x->mask) { units.push_back(Unit{s.key, i, kSprite, list}); continue; }
        // a mask's two events: its group's head and tail, or after the units of its back key and of its front key
        Unit push{s.key, i, kPush, list}, pop{s.key, i, kPop, list};
        push.key.event = 0; pop.key.event = 2;
        push.key.stencil = pop.key.stencil = 0;
        if (!x->custom_range) {
            push.key.rank = 0; push.key.order = 0; push.key.phase = 0;
            pop.key.rank = 255; pop.key.order = 65535; pop.key.phase = 3;
        } else {
            push.key.rank = sort_rank(x->back_layer); push.key.order = static_cast<std::uint16_t>(static_cast<std::int32_t>(x->back_order) + 32768);
            pop.key.rank = sort_rank(x->front_layer); pop.key.order = static_cast<std::uint16_t>(static_cast<std::int32_t>(x->front_order) + 32768);
            push.key.phase = pop.key.phase = 2;
            if (std::tie(pop.key.rank, pop.key.order) <= std::tie(push.key.rank, push.key.order)) {
                if (mask_range_warned_.insert(s.key.value).second)
                    core::emit(core::Severity::Warning, "renderer", "sprite mask of entity " + std::to_string(s.key.value) + ": its custom range is empty or inverted (the front key is not above the back key), it masks nothing");
                continue;
            }
        }
        masks = true;
        units.push_back(push);
        units.push_back(pop);
    }
    // a sorting group is one unit of its parent's list, at its entity's position
    for (std::uint32_t g = 0; g < groups.size(); ++g) {
        Unit u;
        u.kind = kGroup;
        u.index = g + 1;
        u.list = groups[g].parent;
        u.key.rank = sort_rank(groups[g].sorting_layer);
        u.key.order = static_cast<std::uint16_t>(static_cast<std::int32_t>(groups[g].order_in_layer) + 32768);
        u.key.depth = depth_at(groups[g].position);
        u.key.cls = 3;
        u.key.value = groups[g].entity;
        units.push_back(u);
    }
    if (units.empty()) return;
    // each list sorted by its key; emission walks the root list and draws a group's list in its place
    std::sort(units.begin(), units.end(), [](const Unit& a, const Unit& b) { return a.list != b.list ? a.list < b.list : transparent_before(a.key, b.key); });
    std::vector<std::uint32_t> list_first(groups.size() + 2, static_cast<std::uint32_t>(units.size()));
    for (std::uint32_t i = static_cast<std::uint32_t>(units.size()); i-- > 0;) list_first[units[i].list] = i;
    for (std::size_t l = list_first.size() - 1; l-- > 0;) list_first[l] = std::min(list_first[l], list_first[l + 1]);
    std::vector<const Unit*> emitted;
    emitted.reserve(units.size());
    std::vector<std::pair<std::uint32_t, std::uint32_t>> walk{{list_first[0], list_first[1]}};  // (next, end) per open list
    std::vector<std::uint8_t> entered(groups.size() + 1, 0);
    while (!walk.empty()) {
        auto& [at, end] = walk.back();
        if (at == end) { walk.pop_back(); continue; }
        const Unit& u = units[at++];
        if (u.kind != kGroup) { emitted.push_back(&u); continue; }
        // a cycle cannot occur (a group's parent is an ancestor), and a group is entered once
        if (entered[u.index] != 0) continue;
        entered[u.index] = 1;
        walk.emplace_back(list_first[u.index], list_first[u.index + 1]);
    }
    // the stencil: without a target masks draw nothing and sprites draw regardless; at most 15 masks are open at once
    const bool stencil = masks && stencil_active_;
    if (masks && !stencil_active_ && !stencil_awaited_ && stencil_turn_ == nullptr && !mask_stencil_warned_) {
        mask_stencil_warned_ = true;
        core::emit(core::Severity::Warning, "renderer", "sprite masks need a stencil target (renderer.stencil, or a scene with a SpriteMask in the project): masks draw nothing and every sprite draws as if it had no mask interaction");
    }
    std::vector<std::uint8_t> dropped(sprite_units_.size(), 0);
    if (stencil) {
        std::uint32_t open = 0;
        bool warned = false;
        for (const Unit* u : emitted) {
            if (u->kind == kPush) {
                if (open == 15) {
                    dropped[u->index] = 1;
                    if (!warned) { warned = true; core::emit(core::Severity::Warning, "renderer", "more than 15 sprite masks open at once in this camera: the sixteenth and later masks are dropped this frame"); }
                } else {
                    ++open;
                }
            } else if (u->kind == kPop && dropped[u->index] == 0) {
                --open;
            }
        }
    }
    // runs: a 3D bucket stays one bucket; consecutive sprites of one material, page, mesh and stencil are one run, consecutive events
    // of one kind and page likewise
    const CullState& c = *cull_;
    const auto same_run = [&](const SpriteUnit& a, const SpriteUnit& b) {
        const CullCameraKey& ka = c.camera_keys[a.camera_key];
        const CullCameraKey& kb = c.camera_keys[b.camera_key];
        // a sprite program draws both faces, so a flipped sprite joins its neighbours' run
        if (ka.store_first != kb.store_first || ka.material != kb.material || ka.mesh != kb.mesh || ka.lod != kb.lod || ka.fading != kb.fading) return false;
        if (a.key.material != b.key.material || a.key.atlas != b.key.atlas || a.key.mesh != b.key.mesh || a.key.stencil != b.key.stencil) return false;
        return sprite_run_break_ != SpriteRunBreak::Rank || a.key.rank == b.key.rank;
    };
    const auto skipped = [&](const Unit* u) { return (u->kind == kPush || u->kind == kPop) && (!stencil || dropped[u->index] != 0); };
    const auto mask_stencil = [&](Bucket& b, const Unit* u, const SpriteUnit& of) {
        b.stencil_state = u->kind == kSprite ? sprite_interaction_stencil(of.key.stencil) : sprite_mask_stencil(u->kind == kPush ? 0 : 2);
        b.stencil_ref = u->kind == kSprite ? sprite_interaction_ref(of.key.stencil) : std::uint8_t{0};
        b.sprite_stencil = u->kind == kSprite ? 3 : u->kind == kPush ? 1 : 2;
    };
    // what the masks draw once stencil is on, asked for by the frames before (ask_next_settings)
    if (masks && stencil_turn_ != nullptr) {
        for (const Unit* u : emitted) {
            if (u->kind == kBucket) continue;
            const SpriteUnit& s = sprite_units_[u->index];
            if (u->kind == kSprite && s.key.stencil == 0) continue;
            const CullCameraKey& of = c.camera_keys[s.camera_key];
            Bucket b = instance_bucket(of.material, of.mesh, of.lod, false, of.fading != 0, false, settings, lit_frame, low_profile);
            b.transparent = true;
            mask_stencil(b, u, s);
            stencil_turn_->mask_draws.push_back(std::move(b));
        }
    }
    std::uint32_t seq = 0;
    for (std::size_t i = 0; i < emitted.size();) {
        const Unit* u = emitted[i];
        if (skipped(u)) { ++i; continue; }
        if (u->kind == kBucket) { buckets_[u->index].transparent_seq = seq++; ++i; continue; }
        const SpriteUnit& first = sprite_units_[u->index];
        std::size_t j = i + 1;
        while (j < emitted.size() && emitted[j]->kind == u->kind && !skipped(emitted[j]) && same_run(first, sprite_units_[emitted[j]->index])) ++j;
        const CullCameraKey& key = c.camera_keys[first.camera_key];
        Bucket b = instance_bucket(key.material, key.mesh, key.lod, false, key.fading != 0, false, settings, lit_frame, low_profile);
        b.cull_key = first.camera_key;  // occlusion tests a run's instances as it tests a store bucket's
        b.sorting_layer = first.layer;
        b.order_in_layer = static_cast<std::int16_t>(static_cast<std::int32_t>(first.key.order) - 32768);
        b.sorting_group = first.group != 0 ? groups[first.group - 1].entity : 0;
        b.sort_class = 3;
        b.sort_index = static_cast<std::uint32_t>(i);
        if (u->kind != kSprite || (stencil_active_ && first.key.stencil != 0)) mask_stencil(b, u, first);
        b.id_skip = u->kind != kSprite;
        mask_interactions_ = mask_interactions_ || b.sprite_stencil == 3;
        b.first_instance = static_cast<std::uint32_t>(visible_.size());
        for (std::size_t k = i; k < j; ++k) visible_.push_back(sprite_units_[emitted[k]->index].entry);
        b.instance_count = static_cast<std::uint32_t>(j - i);
        b.transparent = true;
        b.transparent_seq = seq++;
        buckets_.push_back(std::move(b));
        if (u->kind == kSprite) ++sprite_draws_; else ++mask_draws_;
        i = j;
    }
}

void Renderer::cut_sprite_mask_bits() {
    // a material that reads or writes the masks' bits draws with them cut to 0xF0 while this camera draws a mask or reads one
    if (mask_draws_ == 0 && !mask_interactions_) return;
    for (Bucket& b : buckets_) {
        if (b.sprite_stencil != 0 || b.stencil_state == 0) continue;
        const std::uint32_t cut = stencil_outside_sprite_masks(b.stencil_state);
        if (cut == b.stencil_state) continue;
        b.stencil_state = cut;
        const std::string_view key = materials_->key_of(b.material);
        const std::string label = !key.empty() ? std::string(key) : (!b.shader.empty() ? b.shader : ("material#" + std::to_string(b.material)));
        if (mask_collision_warned_.insert(label).second)
            core::emit(core::Severity::Warning, "renderer", "material " + label + ": sprite masks own stencil bits 0x0F; its stencil read and write masks are cut to 0xF0 while a camera draws a sprite mask or a sprite with a mask interaction");
    }
}

}  // namespace jage::renderer
