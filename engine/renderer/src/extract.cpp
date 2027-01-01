// source: eastlake2026, own, manual 15 "Instance store"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/cloth.hpp"

#include <algorithm>
#include <cmath>

#include "jage/assets/image.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/ids.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/camera_fade.hpp"
#include "jage/scene/components.hpp"

namespace jage::renderer {

std::uint64_t mesh_part_key(std::uint64_t mesh, std::uint32_t part) noexcept {
    if (part == 0) return mesh;
    if (core::is_script_local_id(mesh)) return core::script_local_submesh_id(mesh, part);
    std::uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < 8; ++i) { h ^= (mesh >> (i * 8)) & 0xFFu; h *= 1099511628211ull; }
    for (int i = 0; i < 4; ++i) { h ^= (part >> (i * 8)) & 0xFFu; h *= 1099511628211ull; }
    return h == 0 ? 1 : h;
}

std::uint64_t impostor_key(std::uint64_t mesh_key, std::uint64_t material_key, const Impostor& c, std::span<const schema::AssetRef<MaterialAssetTag>> materials) noexcept {
    // FNV-1a over the fields, never 0 (0 means no impostor)
    std::uint64_t h = 1469598103934665603ull;
    auto mix = [&h](std::uint64_t v) { for (int i = 0; i < 8; ++i) { h ^= (v >> (i * 8)) & 0xFFu; h *= 1099511628211ull; } };
    mix(mesh_key); mix(material_key); mix(static_cast<std::uint64_t>(c.layout)); mix(c.frames); mix(c.frame_size);
    for (std::size_t i = 1; i < materials.size(); ++i) mix(materials[i].id);
    return h == 0 ? 1 : h;
}

std::uint32_t group_impostor_level(const LodGroup& group, float screen_fraction) noexcept {
    const auto count = static_cast<std::uint32_t>(group.levels.size());
    std::uint32_t shown = 0;
    while (shown + 1 < count && group.levels[shown].screen_height > screen_fraction) ++shown;
    return shown == 0 ? 0u : shown - 1;
}

float group_impostor_height(const LodGroup& group, float screen_fraction) noexcept {
    const std::size_t count = group.levels.size();
    return count == 0 ? 0.0f : std::max(screen_fraction, group.levels[count - 1].screen_height);
}

std::uint64_t impostor_place(std::uint64_t below, const scene::Transform& t) noexcept {
    const float v[10] = {t.position.x, t.position.y, t.position.z, t.rotation.x, t.rotation.y, t.rotation.z, t.rotation.w, t.scale.x, t.scale.y, t.scale.z};
    return core::xxh64(v, sizeof v, below);
}
std::uint64_t impostor_place(std::uint64_t below, const scene::AffineTransform& t) noexcept {
    return core::xxh64(t.matrix, sizeof t.matrix, below);
}

std::uint64_t impostor_part_hash(const MeshRenderer& renderer, std::uint64_t place) noexcept {
    std::uint64_t h = core::xxh64(&renderer.mesh.id, sizeof renderer.mesh.id, place);
    const std::size_t slots = std::max<std::size_t>(1, material_count(renderer));
    for (std::size_t s = 0; s < slots; ++s) { const std::uint64_t material = material_of(renderer, s); h = core::xxh64(&material, sizeof material, h); }
    return h == 0 ? 1 : h;
}

void place_group_impostor(ExtractedInstance& x, const std::array<float, 4>& s) noexcept {
    const schema::Vec3 centre = x.world.transform_point({s[0], s[1], s[2]});
    const float radius = s[3] * max_scale(x.world);
    x.bounds_min = {centre.x - radius, centre.y - radius, centre.z - radius};
    x.bounds_max = {centre.x + radius, centre.y + radius, centre.z + radius};
}

void cell_group_impostors(std::span<ExtractedInstance> instances) {
    struct Held { std::uint64_t group = 0; std::uint32_t level = 0; std::int32_t cell = -1; bool met = false; };
    std::vector<Held> held;
    for (const ExtractedInstance& e : instances) if (e.group_impostor) held.push_back({e.lod_group, e.impostor_level});
    if (held.empty()) return;
    std::sort(held.begin(), held.end(), [](const Held& a, const Held& b) { return a.group < b.group; });
    const auto of = [&](std::uint64_t group) -> Held* {
        const auto it = std::lower_bound(held.begin(), held.end(), group, [](const Held& h, std::uint64_t id) { return h.group < id; });
        return it != held.end() && it->group == group ? &*it : nullptr;
    };
    std::uint64_t last = 0;  // a group's parts mostly follow each other
    Held* h = nullptr;
    for (const ExtractedInstance& e : instances) {
        // the parts the picture holds, as read_group_parts takes them
        if (e.lod_group == 0 || e.group_impostor || e.skinned || e.cloth || e.shadow_casting_mode == ShadowCastingMode::ShadowsOnly || e.weather_cover == WeatherCover::Only) continue;
        if (e.lod_group != last) h = of(last = e.lod_group);
        if (h == nullptr || e.lod_level != h->level) continue;
        h->cell = !h->met || h->cell == e.hlod_cell ? e.hlod_cell : -1;
        h->met = true;
    }
    for (ExtractedInstance& e : instances) if (e.group_impostor) e.hlod_cell = of(e.lod_group)->cell;
}

std::uint64_t group_impostor_key(std::uint64_t part_sum, const Impostor& c) noexcept {
    const std::uint64_t v[4] = {part_sum, static_cast<std::uint64_t>(c.layout), c.frames, c.frame_size};
    const std::uint64_t h = core::xxh64(v, sizeof v);
    return h == 0 ? 1 : h;
}

void sprite_words(const SpriteBinding& b, const SpriteRenderer& r, std::uint32_t rank, std::uint32_t (&w)[kSpriteWords]) noexcept {
    const auto pair = [](std::uint32_t lo, std::uint32_t hi) { return (lo & 0xFFFFu) | (hi << 16); };
    const auto unorm16 = [](float v) { return !(v > 0.0f) ? 0u : v >= 1.0f ? 65535u : static_cast<std::uint32_t>(static_cast<double>(v) * 65535.0 + 0.5); };
    for (std::uint32_t& x : w) x = 0;
    w[0] = pair(b.x, b.y);
    w[1] = pair(b.width, b.height);
    w[2] = pair(b.page_width, b.page_height);
    w[3] = b.layer | (static_cast<std::uint32_t>(r.draw_mode) & 3u) << 16 | (static_cast<std::uint32_t>(r.mask_interaction) & 3u) << 18 | (rank & 0xFFu) << 24;
    w[4] = pair(unorm16(assets::srgb_to_linear(r.color.r)), unorm16(assets::srgb_to_linear(r.color.g)));
    w[5] = pair(unorm16(assets::srgb_to_linear(r.color.b)), unorm16(r.color.a));
    w[6] = pair(b.border[0], b.border[1]);
    w[7] = pair(b.border[2], b.border[3]);
    if (r.draw_mode == SpriteDrawMode::Simple) return;
    // Sliced and Tiled: each border's share of the drawn size; two borders wider than the size shrink together
    const float ppu = b.pixels_per_unit > 0 ? b.pixels_per_unit : 100.0f;
    float share[4] = {0, 0, 0, 0};
    const float size[2] = {r.size.x, r.size.y};
    for (int axis = 0; axis < 2; ++axis) {
        const float lo = static_cast<float>(b.border[axis]) / ppu, hi = static_cast<float>(b.border[axis + 2]) / ppu;
        if (!(size[axis] > 0.0f) || lo + hi <= 0.0f) continue;
        const float fit = lo + hi > size[axis] ? size[axis] / (lo + hi) : 1.0f;
        share[axis] = lo * fit / size[axis];
        share[axis + 2] = hi * fit / size[axis];
    }
    w[8] = pair(unorm16(share[0]), unorm16(share[1]));
    w[9] = pair(unorm16(share[2]), unorm16(share[3]));
    if (r.draw_mode != SpriteDrawMode::Tiled) return;
    // the centre's tiles along each axis, unsigned 16.16: the drawn centre over the sprite's centre in units
    const float rect[2] = {static_cast<float>(b.width), static_cast<float>(b.height)};
    for (int axis = 0; axis < 2; ++axis) {
        const float centre = (rect[axis] - static_cast<float>(b.border[axis]) - static_cast<float>(b.border[axis + 2])) / ppu;
        const float drawn = size[axis] * (1.0f - share[axis] - share[axis + 2]);
        const double tiles = centre > 0.0f && drawn > 0.0f ? static_cast<double>(drawn) / static_cast<double>(centre) : 0.0;
        w[10 + axis] = tiles * 65536.0 >= 4294967295.0 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(tiles * 65536.0 + 0.5);
    }
}

void sprite_pivot(const SpriteBinding& b, const SpriteRenderer& r, float (&out)[2]) noexcept {
    // sprite_world's quad corner q maps to the pivot where T(-pivot * s + trim) + S(t) q is 0
    const float ppu = b.pixels_per_unit > 0 ? b.pixels_per_unit : 100.0f;
    const bool simple = r.draw_mode == SpriteDrawMode::Simple;
    const float sx = simple ? static_cast<float>(b.untrimmed_width) / ppu : r.size.x, sy = simple ? static_cast<float>(b.untrimmed_height) / ppu : r.size.y;
    const float tx = simple ? static_cast<float>(b.width) / ppu : r.size.x, ty = simple ? static_cast<float>(b.height) / ppu : r.size.y;
    const float ox = simple ? static_cast<float>(b.trim_x) / ppu : 0.0f, oy = simple ? static_cast<float>(b.trim_y) / ppu : 0.0f;
    out[0] = tx > 0.0f ? (b.pivot.x * sx - ox) / tx : 0.0f;
    out[1] = ty > 0.0f ? (b.pivot.y * sy - oy) / ty : 0.0f;
}

Mat4 sprite_world(const Mat4& local_to_world, const SpriteBinding& b, const SpriteRenderer& r) noexcept {
    const float ppu = b.pixels_per_unit > 0 ? b.pixels_per_unit : 100.0f;
    const bool simple = r.draw_mode == SpriteDrawMode::Simple;
    const float sx = simple ? static_cast<float>(b.untrimmed_width) / ppu : r.size.x, sy = simple ? static_cast<float>(b.untrimmed_height) / ppu : r.size.y;
    const float tx = simple ? static_cast<float>(b.width) / ppu : r.size.x, ty = simple ? static_cast<float>(b.height) / ppu : r.size.y;
    const float ox = simple ? static_cast<float>(b.trim_x) / ppu : 0.0f, oy = simple ? static_cast<float>(b.trim_y) / ppu : 0.0f;
    const Mat4 flip = Mat4::scale(r.flip_x ? -1.0f : 1.0f, r.flip_y ? -1.0f : 1.0f, 1.0f);
    return local_to_world * flip * Mat4::translation(-b.pivot.x * sx + ox, -b.pivot.y * sy + oy, 0.0f) * Mat4::scale(tx, ty, 1.0f);
}

void Extractor::mesh_parts_changed(std::uint64_t mesh) {
    if (const auto it = mesh_chunks_.find(mesh); it != mesh_chunks_.end())
        for (const auto serial : it->second) if (auto c = cache_.find(serial); c != cache_.end()) c->second.parts_changed = true;
}

void Extractor::forget_meshes(std::uint64_t serial, const ChunkCache& chunk) {
    for (const auto& e : chunk.instances) {
        if (e.part != 0 && !chunk.part_gone) continue;
        const auto it = mesh_chunks_.find(e.renderer_mesh);
        if (it == mesh_chunks_.end()) continue;
        it->second.erase(serial);
        if (it->second.empty()) mesh_chunks_.erase(it);
    }
}

void Extractor::set_asset_gate(AssetGate* gate, std::uint64_t version) noexcept {
    // a gate turned on or off: every chunk is tested or drawn as it is from now on
    if (gate != gate_) { cache_.clear(); mesh_chunks_.clear(); }
    gate_ = gate;
    gate_version_ = version;
}

std::uint64_t Extractor::cache_bytes() const noexcept {
    std::uint64_t bytes = 0;
    for (const auto& [serial, c] : cache_) bytes += sizeof c + core::held_bytes(c.instances) + core::held_bytes(c.sprites) + core::held_bytes(c.waiting_levels) + core::held_bytes(c.withheld) + core::held_bytes(c.kept) + core::held_bytes(c.unbound);
    return bytes;
}

void Extractor::index_rows(const ChunkCache& c, std::vector<Rows>& out) {
    if (!c.instances.empty() && c.instances.front().group_impostor) return;  // no renderer's rows
    for (std::uint32_t i = 0; i < c.instances.size();) {
        const std::uint64_t e = c.instances[i].entity.id();
        std::uint32_t n = 1;
        while (i + n < c.instances.size() && c.instances[i + n].entity.id() == e) ++n;
        out.push_back(Rows{e, i, n, &c});
        i += n;
    }
}

void Extractor::update_sorting_groups(ecs::World& world) {
    if (group_moved_any_) { group_moved_.clear(); group_moved_any_ = false; }
    // the groups and every Parent column: any write stamp or enable change moves the signature even while paused
    std::uint64_t sig = 1469598103934665603ull;
    const auto mix = [&sig](std::uint64_t v) { sig = (sig ^ v) * 1099511628211ull; };
    bool any = false;
    ecs::Query groups(world, ecs::QueryDesc{{ecs::type_id<SortingGroup>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : groups.chunks()) {
        if (v.count == 0) continue;
        any = true;
        const std::uint64_t gv = v.write_stamp(ecs::type_id<SortingGroup>()), ev = v.enabled_stamp();
        mix(v.chunk_serial()); mix(gv); mix(ev); mix(v.count);
    }
    if (!any && sorting_groups.empty() && group_members_.empty()) return;
    if (any) {
        ecs::Query parents(world, ecs::QueryDesc{{ecs::type_id<ecs::Parent>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : parents.chunks()) {
            const std::uint64_t pv = v.write_stamp(ecs::type_id<ecs::Parent>());
            mix(v.chunk_serial()); mix(pv); mix(v.count);
        }
    }
    const auto place = [&world](ExtractedSortingGroup& g) {
        const ecs::Entity e = ecs::Entity::from_id(g.entity);
        const auto* l2w = world.get_read<scene::LocalToWorld>(e);
        const Mat4 m = l2w != nullptr ? l2w->value : scene::world_of(world, e);
        g.position = {m.m[12], m.m[13], m.m[14]};
    };
    if (!world_changed_ && sig == group_signature_) {
        for (ExtractedSortingGroup& g : sorting_groups) place(g);
        return;
    }
    group_signature_ = sig;
    ++group_rebuilds_;
    std::vector<ExtractedSortingGroup> table;
    std::vector<bool> at_root;
    std::vector<std::pair<std::uint64_t, std::size_t>> order;
    for (ecs::ChunkView& v : groups.chunks()) {
        const std::span<const ecs::Entity> ents = v.entities();
        const std::span<const SortingGroup> gs = v.get_read<SortingGroup>();
        for (std::uint32_t row = 0; row < v.count; ++row) {
            if (!v.enabled(row)) continue;
            order.emplace_back(ents[row].id(), table.size());
            table.push_back(ExtractedSortingGroup{ents[row].id(), gs[row].sorting_layer, gs[row].order_in_layer, 0, {}});
            at_root.push_back(gs[row].sort_at_root);
        }
    }
    std::sort(order.begin(), order.end());
    std::vector<ExtractedSortingGroup> sorted;
    std::vector<bool> root;
    std::unordered_map<std::uint64_t, std::uint32_t> index;
    for (const auto& [id, at] : order) { sorted.push_back(table[at]); root.push_back(at_root[at]); index.emplace(id, static_cast<std::uint32_t>(sorted.size())); }
    // a group's parent: its nearest enabled ancestor group; members: every entity below it down to the next group, itself included
    std::unordered_map<std::uint64_t, std::uint32_t> members;
    std::vector<ecs::Entity> stack;
    for (std::uint32_t i = 0; i < sorted.size(); ++i) {
        const ecs::Entity e = ecs::Entity::from_id(sorted[i].entity);
        if (!root[i])
            for (ecs::Entity a = ecs::parent_of(world, e); a.valid(); a = ecs::parent_of(world, a))
                if (const auto it = index.find(a.id()); it != index.end()) { sorted[i].parent = it->second; break; }
        members[e.id()] = i + 1;
        stack.assign(1, e);
        while (!stack.empty()) {
            const ecs::Entity at = stack.back();
            stack.pop_back();
            for (const schema::EntityRef c : ecs::children_of(world, at)) {
                if (index.contains(c.id)) continue;
                members[c.id] = i + 1;
                stack.push_back(ecs::Entity::from_id(c.id));
            }
        }
    }
    for (ExtractedSortingGroup& g : sorted) place(g);
    // an entity whose group or group index changed rebuilds its chunk in this extract; the groups' keys are read from the table
    const auto entity_at = [](const std::vector<ExtractedSortingGroup>& table, std::uint32_t at) { return at != 0 && at <= table.size() ? table[at - 1].entity : 0ull; };
    const auto moved = [&](std::uint64_t id) {
        const auto index = static_cast<std::uint32_t>(id);
        if (index >= group_moved_.size()) group_moved_.resize(static_cast<std::size_t>(index) + 1, 0);
        group_moved_[index] = 1;
        group_moved_any_ = true;
    };
    for (const auto& [id, at] : members) {
        const auto old = group_members_.find(id);
        const std::uint32_t was = old == group_members_.end() ? 0u : old->second;
        if (was != at || entity_at(sorting_groups, was) != entity_at(sorted, at)) moved(id);
    }
    for (const auto& [id, at] : group_members_) if (!members.contains(id)) moved(id);
    sorting_groups = std::move(sorted);
    group_members_ = std::move(members);
}

namespace {

bool listed(const std::vector<std::uint64_t>& sorted, std::uint64_t id) { return std::binary_search(sorted.begin(), sorted.end(), id); }

const auto by_entity = [](const auto& a, const auto& b) { return a.entity < b.entity; };

constexpr std::uint64_t kGroupSpan = 1ull << 63;  // a chunk of LOD groups beside the same chunk's renderers
constexpr float kAlways = 1.0e9f;                 // the screen fraction no instance reaches: it draws its impostor

}  // namespace

void Extractor::set_presented_hidden(std::span<const std::uint64_t> sorted_ids) {
    if (std::equal(sorted_ids.begin(), sorted_ids.end(), presented_hidden_.begin(), presented_hidden_.end())) return;
    presented_hidden_.assign(sorted_ids.begin(), sorted_ids.end());
    ++hold_version_;
}

bool Extractor::presented_hidden(std::uint64_t id) const noexcept {
    return !presented_hidden_.empty() && std::binary_search(presented_hidden_.begin(), presented_hidden_.end(), id);
}

Mat4 Extractor::drawn_world(const ecs::World& world, ecs::Entity e) const {
    if (presented_worlds_ != nullptr)
        if (const auto it = presented_worlds_->find(e.id()); it != presented_worlds_->end()) return it->second;
    return scene::world_of(world, e);
}

namespace {
template<class T>
void pack_ambient(ExtractedAmbient& out, const T& v, schema::Quat rotation) noexcept {
    const schema::Quat local = v.axes == AmbientAxes::Carrier ? inverse(rotation) : schema::Quat{};
    const auto x = rotate(local, {1, 0, 0}), y = rotate(local, {0, 1, 0}), z = rotate(local, {0, 0, 1});
    auto channel = [&](int k, float schema::Vec3::*c) {
        const schema::Vec3 linear{v.c3.*c, v.c1.*c, v.c2.*c};
        // Fold the common part of xx and yy into the constant using xx + yy + zz = 1.
        auto q = [&](schema::Vec3 a, schema::Vec3 b) {
            return v.c8.*c * (a.x * b.x - a.y * b.y) + 3.0f * (v.c6.*c) * a.z * b.z
                 + 0.5f * (v.c4.*c * (a.x * b.y + a.y * b.x) + v.c5.*c * (a.y * b.z + a.z * b.y) + v.c7.*c * (a.z * b.x + a.x * b.z));
        };
        const float xx = q(x, x), yy = q(y, y), shift = 0.5f * (xx + yy);
        out.sh[k][0] = dot(linear, x);
        out.sh[k][1] = dot(linear, y);
        out.sh[k][2] = dot(linear, z);
        out.sh[k][3] = v.c0.*c - v.c6.*c + shift;
        out.sh[k + 3][0] = 2.0f * q(x, y);
        out.sh[k + 3][1] = 2.0f * q(y, z);
        out.sh[k + 3][2] = q(z, z) - shift;
        out.sh[k + 3][3] = 2.0f * q(z, x);
        out.sh[6][k] = 0.5f * (xx - yy);
    };
    channel(0, &schema::Vec3::x);
    channel(1, &schema::Vec3::y);
    channel(2, &schema::Vec3::z);
}
}  // namespace

void Extractor::extract_ambient(ecs::World& world) {
    ambient.clear();
    if (world_changed_ || !ambient_renderers_) {
        ambient_renderers_.emplace(world, ecs::QueryDesc{{ecs::type_id<RendererAmbient>()}});
        ambient_volumes_.emplace(world, ecs::QueryDesc{{ecs::type_id<AmbientVolume>()}});
    }
    for (ecs::ChunkView& v : ambient_renderers_->chunks()) {
        const auto values = v.get_read<RendererAmbient>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            const ecs::Entity e = v.entities()[i];
            if (!v.enabled(i) || hidden(e.id())) continue;
            auto& a = ambient.emplace_back();
            a.entity = e.id();
            pack_ambient(a, values[i], values[i].axes == AmbientAxes::Carrier ? rotation_of(drawn_world(world, e)) : schema::Quat{});
        }
    }
    std::ranges::sort(ambient, {}, &ExtractedAmbient::entity);
    ambient_overrides_ = ambient.size();
    for (ecs::ChunkView& v : ambient_volumes_->chunks()) {
        const auto boxes = v.get_read<AmbientVolume>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            const ecs::Entity e = v.entities()[i];
            if (!v.enabled(i) || hidden(e.id())) continue;
            const auto& box = boxes[i];
            const auto size = box.box_size;
            if (!(size.x > 0 && size.y > 0 && size.z > 0)) continue;
            const Mat4 w = drawn_world(world, e);
            const auto rot = rotation_of(w);
            const auto offset = rotate(rot, box.box_offset);
            auto& a = ambient.emplace_back();
            a.entity = e.id();
            a.center = {w.m[12] + offset.x, w.m[13] + offset.y, w.m[14] + offset.z};
            a.extents = {size.x * 0.5f, size.y * 0.5f, size.z * 0.5f};
            a.to_local = inverse(rot);
            a.priority = box.priority;
            a.blend_distance = box.blend_distance;
            pack_ambient(a, box, rot);
        }
    }
    std::ranges::sort(std::span(ambient).subspan(ambient_overrides_), [](const ExtractedAmbient& a, const ExtractedAmbient& b) {
        return a.priority != b.priority ? a.priority > b.priority : a.entity < b.entity;
    });
}

std::uint32_t Extractor::ambient_at(std::uint64_t entity, schema::Vec3 center) const noexcept {
    const auto overrides = std::span(ambient).first(ambient_overrides_);
    if (!overrides.empty()) {
        const auto it = std::ranges::lower_bound(overrides, entity, {}, &ExtractedAmbient::entity);
        if (it != overrides.end() && it->entity == entity) return (static_cast<std::uint32_t>(it - overrides.begin() + 1) << 8) | 255u;
    }
    for (std::size_t i = ambient_overrides_; i < ambient.size(); ++i) {
        const auto& a = ambient[i];
        const auto p = rotate(a.to_local, {center.x - a.center.x, center.y - a.center.y, center.z - a.center.z});
        const float d = std::min({a.extents.x - std::fabs(p.x), a.extents.y - std::fabs(p.y), a.extents.z - std::fabs(p.z)});
        if (!(d >= 0)) continue;
        const float w = a.blend_distance > 0 ? std::min(1.0f, d / a.blend_distance) : 1.0f;
        const auto weight = static_cast<std::uint32_t>(255.0f * w + 0.5f);
        if (weight != 0) return (static_cast<std::uint32_t>(i + 1) << 8) | weight;
    }
    return 0;
}

bool Extractor::hidden(std::uint64_t id) const noexcept {
    return (held_ && held_->contains(id)) || presented_hidden(id);
}

// The rows of a chunk that draw in a LOD group; a skinned part or a cloth is in no impostor.
void Extractor::read_group_parts(ecs::World& world, ecs::ChunkView& v, std::vector<GroupPart>& out) const {
    if (v.column_read(ecs::type_id<SkinnedMesh>()) != nullptr || v.column_read(ecs::type_id<Cloth>()) != nullptr) return;
    const std::span<const ecs::Entity> ents = v.entities();
    const std::span<const MeshRenderer> mrs = v.get_read<MeshRenderer>();
    const auto* members = static_cast<const LodMember*>(v.column_read(ecs::type_id<LodMember>()));
    for (std::uint32_t row = 0; members != nullptr && row < v.count; ++row) {
        const MeshRenderer& mr = mrs[row];
        if (!v.enabled(row) || members[row].group.id == 0 || mr.mesh.id == 0 || mr.shadow_casting_mode == ShadowCastingMode::ShadowsOnly || mr.weather_cover == WeatherCover::Only) continue;
        GroupPart p;
        p.group = members[row].group.id; p.level = members[row].level;
        p.layers = mr.layers; p.casts = mr.shadow_casting_mode; p.cover = mr.weather_cover; p.receives = mr.receive_shadows; p.is_static = mr.is_static;
        std::uint64_t place = 0;
        for (ecs::Entity at = ents[row]; at.valid(); at = ecs::parent_of(world, at)) {
            if (at.id() == p.group) { p.hash = impostor_part_hash(mr, place); break; }
            if (const auto* a = world.get_read<scene::AffineTransform>(at); a != nullptr) place = impostor_place(place, *a);
            else if (const auto* t = world.get_read<scene::Transform>(at); t != nullptr) place = impostor_place(place, *t);
        }
        out.push_back(p);
    }
}

void Extractor::keep_group_parts(std::uint64_t serial, std::vector<GroupPart>& had, std::vector<GroupPart>&& now) {
    if (had == now) return;
    for (const GroupPart& p : had) {
        touched_groups_.insert(p.group);
        const auto it = group_parts_.find(p.group);
        if (it == group_parts_.end()) continue;
        std::erase_if(it->second, [&](const auto& e) { return e.first == serial; });
        if (it->second.empty()) group_parts_.erase(it);
    }
    for (const GroupPart& p : now) { touched_groups_.insert(p.group); group_parts_[p.group].emplace_back(serial, p); }
    had = std::move(now);
}

// One instance for every LOD group whose impostor is bound, by the groups' chunks.
void Extractor::extract_group_impostors(ecs::World& world, std::vector<ExtractedInstance>& instances, std::map<std::uint64_t, ChunkCache>& next, ExtractStats& stats, bool force) {
    ecs::Query query(world, ecs::QueryDesc{{ecs::type_id<LodGroup>(), ecs::type_id<Impostor>()}, {}, {}, {}, false});
    bool heights_moved = false;
    for (ecs::ChunkView& v : query.chunks()) {
        ++stats.chunks;
        const std::uint64_t key = v.chunk_serial() | kGroupSpan;
        const std::span<const ecs::Entity> ents = v.entities();
        const auto* ltws = static_cast<const scene::LocalToWorld*>(v.column_read(ecs::type_id<scene::LocalToWorld>()));
        const std::uint64_t tv = v.write_stamp(ecs::type_id<scene::LocalToWorld>()), gv = v.write_stamp(ecs::type_id<LodGroup>()), iv = v.write_stamp(ecs::type_id<Impostor>()), ev = v.enabled_stamp();
        const auto it = cache_.find(key);
        bool kept = !force && ltws != nullptr && it != cache_.end() && it->second.local_to_world_version == tv && it->second.group_version == gv && it->second.impostor_version == iv &&
                    it->second.enabled_version == ev && it->second.rows == v.count && it->second.hold_version == hold_version_ && it->second.impostor_serial == impostor_version_;
        for (std::size_t i = 0; kept && !touched_groups_.empty() && i < ents.size(); ++i) kept = !touched_groups_.contains(ents[i].id());
        ChunkCache c;
        if (kept) c = std::move(it->second);
        else {
            ++stats.rebuilt_chunks;
            c.local_to_world_version = tv; c.group_version = gv; c.impostor_version = iv; c.enabled_version = ev;
            c.rows = v.count; c.hold_version = hold_version_; c.impostor_serial = impostor_version_;
            const std::span<const LodGroup> groups = v.get_read<LodGroup>();
            const std::span<const Impostor> impostors = v.get_read<Impostor>();
            for (std::uint32_t row = 0; impostor_spheres_ != nullptr && row < v.count; ++row) {
                const std::uint64_t id = ents[row].id();
                const auto parts = group_parts_.find(id);
                const float height = group_impostor_height(groups[row], impostors[row].screen_fraction);
                if (!v.enabled(row) || hidden(id) || std::ranges::binary_search(part_groups_, id) || parts == group_parts_.end() || !(height > 0)) continue;
                std::uint32_t level = 0;
                for (const auto& [serial, p] : parts->second) if (p.level <= group_impostor_level(groups[row], impostors[row].screen_fraction)) level = std::max(level, p.level);
                ExtractedInstance x;
                x.layers = 0;
                x.shadow_casting_mode = ShadowCastingMode::Off;
                x.receive_shadows = false;
                std::uint64_t sum = 0;
                bool whole = false, covers = false;
                for (const auto& [serial, p] : parts->second) {
                    if (p.level != level) continue;
                    sum += p.hash;
                    whole = p.hash != 0;
                    if (!whole) break;
                    x.layers |= p.layers;
                    if (p.casts != ShadowCastingMode::Off) x.shadow_casting_mode = ShadowCastingMode::On;
                    covers = covers || (p.cover != WeatherCover::Off && (p.casts != ShadowCastingMode::Off || p.cover == WeatherCover::On));
                    x.receive_shadows = x.receive_shadows || p.receives;
                    x.is_static = x.is_static || p.is_static;
                }
                if (!whole) continue;
                x.weather_cover = covers ? WeatherCover::On : WeatherCover::Off;
                x.impostor_key = group_impostor_key(sum, impostors[row]);
                const auto sphere = impostor_spheres_->find(x.impostor_key);
                if (sphere == impostor_spheres_->end()) continue;
                x.entity = ents[row];
                x.world = ltws != nullptr ? ltws[row].value : scene::world_matrix(world, ents[row]);
                x.mesh_key = x.renderer_mesh = impostor_quad_;
                x.impostor_fraction = kAlways;
                x.lod_group = id;
                x.lod_level = static_cast<std::uint32_t>(groups[row].levels.size());
                x.impostor_level = level;
                x.part = 0xFFFFFFFFu;  // the entity may draw a mesh of its own as part 0
                x.group_impostor = x.has_bounds = true;
                place_group_impostor(x, sphere->second);
                c.instances.push_back(x);
                c.heights.emplace_back(id, height);
            }
            const bool same = it != cache_.end() ? it->second.heights == c.heights : c.heights.empty();
            c.heights_version = same ? (it != cache_.end() ? it->second.heights_version : 0) : ++heights_serial_;
            heights_moved = heights_moved || !same;
            if (it != cache_.end()) it->second.heights.clear();
        }
        spans.push_back(Span{key, static_cast<std::uint32_t>(instances.size()), static_cast<std::uint32_t>(c.instances.size()), !kept});
        instances.insert(instances.end(), c.instances.begin(), c.instances.end());
        next[key] = std::move(c);
    }
    touched_groups_.clear();
    for (const auto& [serial, old] : cache_) heights_moved = heights_moved || !old.heights.empty();  // a chunk that went
    if (!heights_moved) return;
    impostor_heights_.clear();
    ++impostor_groups_version_;
    for (const auto& [serial, c] : next) impostor_heights_.insert(c.heights.begin(), c.heights.end());
}

void detail::InstanceChunk::put(Extractor& target, std::uint64_t key, InstanceChunk chunk) {
    chunk.changed = true;
    chunk.version = ++target.derived_serial_;
    target.derived_[key] = std::move(chunk);
}
void detail::InstanceChunk::erase(Extractor& target, std::uint64_t key) {
    target.derived_.erase(key);
}

ExtractStats Extractor::extract(ecs::World& world, std::vector<ExtractedInstance>& instances, std::vector<ExtractedLight>& lights, ExtractedCamera& camera, bool force) {
    ExtractStats stats;
    instances.clear();
    lights.clear();
    sprites.clear();
    mesh_and_sprite.clear();
    sprite_overrides.clear();
    mask_beside_renderer.clear();
    unbound_sprites.clear();
    waiting_levels.clear();
    camera = ExtractedCamera{};
    world_changed_ = world.id() != world_id_;
    if (world_changed_) {
        // another world: nothing cached from the previous one applies, whatever its addresses and versions were; its entity ids repeat
        cache_.clear();
        mesh_chunks_.clear();
        warned_.clear();
        warned_meshes_.clear();
        warned_both_.clear();
        warned_masks_.clear();
        group_parts_.clear();
        touched_groups_.clear();
        impostor_heights_.clear();
        ++impostor_groups_version_;
        world_id_ = world.id();
    }
    // a simulated world composed LocalToWorld in its late simulation; a world without one (documents, tools) composes here
    const bool simulated = scene::transforms_scheduled(world);
    transform_stats_ = simulated ? scene::TransformStats{} : transforms_.update(world);
    update_sorting_groups(world);
    ecs::Query renderers(world, ecs::QueryDesc{{ecs::type_id<MeshRenderer>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
    ecs::Query affine_only(world, ecs::QueryDesc{{ecs::type_id<MeshRenderer>(), ecs::type_id<scene::AffineTransform>()}, {ecs::type_id<scene::Transform>()}, {}, {}, false});
    // the parts of the LOD groups are read once a group in the world carries an Impostor
    ecs::Query standing(world, ecs::QueryDesc{{ecs::type_id<LodGroup>(), ecs::type_id<Impostor>()}, {}, {}, {}, false});
    bool groups_stand = false;
    for (const ecs::ChunkView& v : standing.chunks()) groups_stand = groups_stand || v.count != 0;
    part_groups_.clear();
    for (const HeldPart& p : held_parts_)
        if (const ecs::Entity e = ecs::Entity::from_id(p.entity); world.alive(e))
            if (const auto* member = world.get_read<LodMember>(e); member != nullptr && member->group.id != 0) part_groups_.push_back(member->group.id);
    std::ranges::sort(part_groups_);
    std::map<std::uint64_t, ChunkCache> next;
    spans.clear();
    fade_indices.clear();
    std::vector<Rows> moved;  // the old cache's rows by entity, made once a row waits whose entity is not in its chunk's old entry
    bool moved_indexed = false;
    auto extract_chunk = [&](ecs::ChunkView& v) {
        ++stats.chunks;
        const std::uint64_t key = v.chunk_serial();
        const auto* ltws = static_cast<const scene::LocalToWorld*>(v.column_read(ecs::type_id<scene::LocalToWorld>()));
        const std::uint64_t tv = v.write_stamp(ecs::type_id<scene::LocalToWorld>()), rv = v.write_stamp(ecs::type_id<MeshRenderer>()), ev = v.enabled_stamp();
        const std::uint64_t iv = v.write_stamp(ecs::type_id<Impostor>());  // 0 when the archetype has no Impostor column
        const std::uint64_t ov = v.write_stamp(ecs::type_id<MaterialOverride>());
        const std::uint64_t mv = v.write_stamp(ecs::type_id<LodMember>());
        const std::uint64_t uv = v.write_stamp(ecs::type_id<RendererUserValue>());
        const std::uint64_t sv = v.write_stamp(ecs::type_id<SkinnedMesh>());
        const std::uint64_t idv = v.write_stamp(ecs::type_id<ecs::StableId>());
        auto it = cache_.find(key);
        ChunkCache c;
        bool rebuilt = false;
        const bool waits = gate_ != nullptr && it != cache_.end() && (!it->second.withheld.empty() || !it->second.kept.empty());
        const bool gate_moved = waits && it->second.gate_version != gate_version_;
        if (!force && !gate_moved && ltws != nullptr && it != cache_.end() && it->second.local_to_world_version == tv && it->second.renderer_version == rv && it->second.enabled_version == ev && it->second.impostor_version == iv && it->second.override_version == ov && it->second.member_version == mv && it->second.user_version == uv && it->second.skin_version == sv && it->second.stable_version == idv && it->second.rows == v.count && !it->second.parts_changed && it->second.parts_version == parts_version_ && it->second.hold_version == hold_version_ && !group_moved_in(v)) {
            c = std::move(it->second);
        } else {
            ++stats.rebuilt_chunks;
            rebuilt = true;
            c.local_to_world_version = tv; c.renderer_version = rv; c.enabled_version = ev; c.impostor_version = iv; c.override_version = ov; c.member_version = mv; c.user_version = uv; c.skin_version = sv; c.stable_version = idv;
            c.rows = v.count; c.parts_version = parts_version_; c.hold_version = hold_version_; c.gate_version = gate_version_;
            // the last test's verdict holds while no renderer, enabled row, row or hold of the chunk changed
            const ChunkCache* old = it != cache_.end() ? &it->second : nullptr;
            const bool carried = gate_ != nullptr && !force && !world_changed_ && old != nullptr && old->renderer_version == rv && old->enabled_version == ev && old->rows == v.count && old->hold_version == hold_version_;
            std::vector<Rows> own;
            bool own_indexed = false;
            const auto previous = [&](std::uint64_t entity) -> Rows {
                ++stats.lookups;
                if (old != nullptr) {
                    if (!own_indexed) { index_rows(*old, own); std::sort(own.begin(), own.end(), by_entity); own_indexed = true; }
                    if (const auto r = std::lower_bound(own.begin(), own.end(), Rows{entity}, by_entity); r != own.end() && r->entity == entity) return *r;
                }
                if (!moved_indexed) {
                    for (const auto& [k, entry] : cache_) index_rows(entry, moved);
                    std::sort(moved.begin(), moved.end(), by_entity);
                    moved_indexed = true;
                    ++stats.cache_indexes;
                }
                if (const auto r = std::lower_bound(moved.begin(), moved.end(), Rows{entity}, by_entity); r != moved.end() && r->entity == entity) return *r;
                return Rows{};
            };
            // rows of an entry an unchanged chunk took over since the index was made hold nothing: the row is withheld
            const auto intact = [](const Rows& r) {
                return r.chunk != nullptr && r.count != 0 && r.first + r.count <= r.chunk->instances.size() && r.chunk->instances[r.first].entity.id() == r.entity;
            };
            const std::span<const ecs::Entity> ents = v.entities();
            const std::span<const MeshRenderer> mrs = v.get_read<MeshRenderer>();
            const auto* impostors = static_cast<const Impostor*>(v.column_read(ecs::type_id<Impostor>()));
            const auto* overrides = static_cast<const MaterialOverride*>(v.column_read(ecs::type_id<MaterialOverride>()));
            const auto* members = static_cast<const LodMember*>(v.column_read(ecs::type_id<LodMember>()));
            const auto* user_values = static_cast<const RendererUserValue*>(v.column_read(ecs::type_id<RendererUserValue>()));
            const auto* stables = static_cast<const ecs::StableId*>(v.column_read(ecs::type_id<ecs::StableId>()));
            const bool skinned = v.column_read(ecs::type_id<SkinnedMesh>()) != nullptr;
            const bool cloth = v.column_read(ecs::type_id<Cloth>()) != nullptr;
            const bool whole_group = v.column_read(ecs::type_id<LodGroup>()) != nullptr;  // its Impostor stands for the group
            for (std::uint32_t row = 0; row < v.count; ++row) {
                const bool shown = v.enabled(row) && !hidden(ents[row].id());
                const MeshRenderer& mr = mrs[row];
                enum class Wait : std::uint8_t { None, Withhold, Keep } wait = Wait::None;
                Rows before;
                if (gate_ != nullptr) {
                    // every row's ids are tested, shown or not, so what IsVisualReady waits for is binding
                    const std::uint64_t e = ents[row].id();
                    const bool was_withheld = carried && listed(old->withheld, e), was_kept = carried && listed(old->kept, e);
                    const bool test = !carried || ((was_withheld || was_kept) && old->gate_version != gate_version_);
                    bool settled = true;
                    if (test) {
                        gate_->row(ltws != nullptr ? &ltws[row].value : nullptr, shown);
                        settled = gate_->settled(mr.mesh.id, true);
                        const std::size_t slots = std::max<std::size_t>(1, material_count(mr));
                        for (std::size_t s = 0; s < slots; ++s) settled = gate_->settled(material_of(mr, s), false) && settled;
                        if (skinned) settled = gate_->skin_settled(mr.mesh.id) && settled;
                    }
                    // a row withheld last frame drew nothing anywhere: unsettled, it stays withheld with nothing to look up
                    if (shown && !(test && settled) && (was_withheld || (!carried && old != nullptr && listed(old->withheld, e)))) {
                        wait = Wait::Withhold;
                    } else if (shown && (test ? !settled : was_kept)) {
                        before = previous(e);
                        wait = intact(before) ? Wait::Keep : Wait::Withhold;
                        // a kept row whose previous key a release freed is withheld
                        for (std::uint32_t k = 0; test && wait == Wait::Keep && k < before.count; ++k) {
                            const ExtractedInstance& x = before.chunk->instances[before.first + k];
                            if (!gate_->still_bound(x.mesh_key, true) || !gate_->still_bound(x.material_key, false)) wait = Wait::Withhold;
                        }
                    }
                }
                if (!shown) continue;
                const auto gone = held_parts_.empty() ? held_parts_ : std::span<const HeldPart>(std::ranges::equal_range(held_parts_, ents[row].id(), {}, &HeldPart::entity));
                const auto left_out = [gone](std::uint32_t slot) { return std::ranges::any_of(gone, [slot](const HeldPart& p) { return p.slot == slot; }); };
                if (wait == Wait::Withhold) {
                    if (members != nullptr && mr.mesh.id != 0) c.waiting_levels.push_back({members[row].group.id, ents[row].id(), members[row].level});
                    c.withheld.push_back(ents[row].id());
                    ++stats.withheld;
                    continue;
                }
                // the row of slot 0, which the other slots count back to; a hidden one leaves each its own
                constexpr std::size_t kNoPart = ~std::size_t{0};
                std::size_t first_part = kNoPart;
                if (wait == Wait::Keep) {
                    // the previous assets with this frame's transform and flags, until every new id is settled
                    const Mat4 at = ltws != nullptr ? ltws[row].value : scene::world_matrix(world, ents[row]);
                    for (std::uint32_t k = 0; k < before.count; ++k) {
                        ExtractedInstance x = before.chunk->instances[before.first + k];
                        if (left_out(x.part)) { c.part_gone = c.part_gone || x.part == 0; continue; }
                        if (!gone.empty()) { x.impostor_key = 0; x.impostor_fraction = 0; }
                        x.entity = ents[row];
                        x.world = at;
                        x.layers = mr.layers; x.sorting_layer = mr.sorting_layer; x.order_in_layer = mr.order_in_layer; x.lod_bias = mr.lod_bias; x.shadow_casting_mode = mr.shadow_casting_mode; x.weather_cover = mr.weather_cover;
                        x.sorting_group = sorting_group_of(ents[row].id());
                        x.receive_shadows = mr.receive_shadows; x.lod_fade_width = mr.lod_fade_width; x.lod_fade_animate = mr.lod_fade_animate;
                        x.is_static = mr.is_static; x.occluder = mr.occluder; x.occludee = mr.occludee;
                        x.override_block = overrides != nullptr ? overrides[row].block : 0;
                        if (members != nullptr) { x.lod_group = members[row].group.id; x.lod_level = members[row].level; } else { x.lod_group = 0; x.lod_level = 0; }
                        x.user_value = user_values != nullptr ? user_values[row].value : 0;
                        x.stable = stables != nullptr ? stables[row].value : 0;
                        x.skinned = skinned;
                        x.cloth = cloth;
                        if (x.part == 0) first_part = c.instances.size();
                        x.part_offset = first_part == kNoPart ? 0u : static_cast<std::uint32_t>(c.instances.size() - first_part);
                        c.instances.push_back(x);
                    }
                    c.kept.push_back(ents[row].id());
                    ++stats.kept;
                    continue;
                }
                ExtractedInstance inst;
                inst.entity = ents[row];
                inst.world = ltws != nullptr ? ltws[row].value : scene::world_matrix(world, ents[row]);  // a row that fits no chunk with its LocalToWorld
                inst.mesh_key = inst.renderer_mesh = mr.mesh.id;
                inst.material_key = material_of(mr, 0);
                if (inst.material_key == 0 && mr.mesh.id != 0 && !bare_meshes_.contains(mr.mesh.id) && warned_meshes_.insert(mr.mesh.id).second) default_material_meshes.push_back({ents[row], mr.mesh.id});
                inst.layers = mrs[row].layers;
                inst.sorting_layer = mrs[row].sorting_layer;
                inst.order_in_layer = mrs[row].order_in_layer;
                inst.sorting_group = sorting_group_of(ents[row].id());
                inst.lod_bias = mrs[row].lod_bias;
                inst.shadow_casting_mode = mrs[row].shadow_casting_mode;
                inst.weather_cover = mrs[row].weather_cover;
                inst.receive_shadows = mrs[row].receive_shadows;
                inst.lod_fade_width = mrs[row].lod_fade_width;
                inst.lod_fade_animate = mrs[row].lod_fade_animate;
                inst.is_static = mrs[row].is_static;
                inst.occluder = mrs[row].occluder;
                inst.occludee = mrs[row].occludee;
                if (impostors != nullptr && !whole_group && gone.empty()) { inst.impostor_key = impostor_key(inst.mesh_key, inst.material_key, impostors[row], std::span(mr.materials.begin(), mr.materials.end())); inst.impostor_fraction = impostors[row].screen_fraction; }
                if (overrides != nullptr) inst.override_block = overrides[row].block;
                if (members != nullptr) { inst.lod_group = members[row].group.id; inst.lod_level = members[row].level; }
                if (user_values != nullptr) inst.user_value = user_values[row].value;
                if (stables != nullptr) inst.stable = stables[row].value;
                inst.skinned = skinned;
                inst.cloth = cloth;
                first_part = left_out(0) ? kNoPart : c.instances.size();
                if (left_out(0)) c.part_gone = true;
                else c.instances.push_back(inst);
                // slot i draws primitive i in materials[i]; a primitive past the list or with an empty entry draws nothing, a slot past
                // the primitives the last again
                std::uint32_t prims = 1;
                if (parts_ != nullptr) if (const auto pit = parts_->find(mr.mesh.id); pit != parts_->end()) prims = std::max(1u, pit->second);
                const auto slots = static_cast<std::uint32_t>(material_count(mr));
                ShortRenderer quiet{ents[row], mr.mesh.id, prims, slots, 0, {}};
                for (std::uint32_t s = 1; s < slots; ++s) {
                    ExtractedInstance x = inst;
                    x.part = s;
                    x.primitive = std::min(s, prims - 1);
                    x.mesh_key = mesh_part_key(mr.mesh.id, x.primitive);
                    x.material_key = material_of(mr, s);
                    x.impostor_key = 0;
                    x.impostor_fraction = 0;
                    if (x.material_key == 0) { ++quiet.empty; if (s < prims) quiet.silent.push_back(s); continue; }
                    if (left_out(s)) continue;
                    x.part_offset = first_part == kNoPart ? 0u : static_cast<std::uint32_t>(c.instances.size() - first_part);
                    c.instances.push_back(x);
                }
                for (std::uint32_t s = slots; s < prims; ++s) quiet.silent.push_back(s);
                if (!quiet.silent.empty() && warned_.insert(ents[row].id()).second) short_renderers.push_back(std::move(quiet));
            }
            std::sort(c.withheld.begin(), c.withheld.end());
            std::sort(c.kept.begin(), c.kept.end());
        }
        spans.push_back(Span{key, static_cast<std::uint32_t>(instances.size()), static_cast<std::uint32_t>(c.instances.size()), rebuilt});
        if (v.column_read(ecs::type_id<CameraFade>())) {
            const Span& range = spans.back();
            for (std::uint32_t i = 0; i < range.count; ++i) fade_indices.push_back(range.first + i);
        }
        instances.insert(instances.end(), c.instances.begin(), c.instances.end());
        if (rebuilt) {
            if (it != cache_.end()) forget_meshes(key, it->second);
            for (const auto& x : c.instances) if (x.part == 0 || c.part_gone) mesh_chunks_[x.renderer_mesh].insert(key);
        }
        if (rebuilt && it != cache_.end()) { c.group_parts = std::move(it->second.group_parts); it->second.group_parts.clear(); }
        if (groups_stand && (rebuilt || !c.parts_read) && v.column_read(ecs::type_id<LodMember>()) != nullptr) {
            std::vector<GroupPart> parts;
            read_group_parts(world, v, parts);
            keep_group_parts(key, c.group_parts, std::move(parts));
            c.parts_read = true;
        }
        if (!c.waiting_levels.empty()) waiting_levels.insert(waiting_levels.end(), c.waiting_levels.begin(), c.waiting_levels.end());
        next[key] = std::move(c);
    };
    for (ecs::ChunkView& v : renderers.chunks()) extract_chunk(v);
    for (ecs::ChunkView& v : affine_only.chunks()) extract_chunk(v);
    for (auto& [serial, old] : cache_) if (!old.group_parts.empty()) keep_group_parts(serial, old.group_parts, {});  // a chunk that went
    if (groups_stand) extract_group_impostors(world, instances, next, stats, force);
    else if (!group_parts_.empty()) {
        for (auto& [serial, c] : next) { c.group_parts.clear(); c.parts_read = false; }
        group_parts_.clear();
        touched_groups_.clear();
        impostor_heights_.clear();
        ++impostor_groups_version_;
    }
    // sprites: one quad per bound sprite, its words beside the instance; an entity with a MeshRenderer draws that instead. Masks
    // (`masks`): a SpriteMask's quad as a Simple sprite with its cutoff in word 12, drawn with the built-in mask material
    const auto extract_sprite_chunk = [&](ecs::ChunkView& v, bool masks) {
        ++stats.chunks;
        const std::uint64_t key = v.chunk_serial();
        const auto* ltws = static_cast<const scene::LocalToWorld*>(v.column_read(ecs::type_id<scene::LocalToWorld>()));
        const ecs::TypeId own = masks ? ecs::type_id<SpriteMask>() : ecs::type_id<SpriteRenderer>();
        const std::uint64_t tv = v.write_stamp(ecs::type_id<scene::LocalToWorld>()), rv = v.write_stamp(own), ev = v.enabled_stamp();
        const std::uint64_t uv = v.write_stamp(ecs::type_id<RendererUserValue>());
        auto it = cache_.find(key);
        ChunkCache c;
        bool rebuilt = false;
        if (!force && ltws != nullptr && it != cache_.end() && it->second.local_to_world_version == tv && it->second.renderer_version == rv && it->second.enabled_version == ev && it->second.user_version == uv && it->second.rows == v.count && it->second.sprite_version == sprite_version_ && it->second.hold_version == hold_version_ && (!it->second.waits || it->second.gate_version == gate_version_) && !group_moved_in(v)) {
            c = std::move(it->second);
        } else {
            ++stats.rebuilt_chunks;
            rebuilt = true;
            c.local_to_world_version = tv; c.renderer_version = rv; c.enabled_version = ev; c.user_version = uv;
            c.rows = v.count; c.sprite_version = sprite_version_; c.hold_version = hold_version_; c.gate_version = gate_version_;
            const std::span<const ecs::Entity> ents = v.entities();
            const SpriteRenderer* srs = masks ? nullptr : v.get_read<SpriteRenderer>().data();
            const SpriteMask* sms = masks ? v.get_read<SpriteMask>().data() : nullptr;
            const auto* user_values = static_cast<const RendererUserValue*>(v.column_read(ecs::type_id<RendererUserValue>()));
            const auto* overrides = static_cast<const MaterialOverride*>(v.column_read(ecs::type_id<MaterialOverride>()));
            for (std::uint32_t row = 0; row < v.count; ++row) {
                if (!v.enabled(row) || hidden(ents[row].id())) continue;
                // a sprite takes its per-sprite values through RendererUserValue; a MaterialOverride is reported and ignored
                if (overrides != nullptr && overrides[row].block != 0 && warned_both_.insert(ents[row].id()).second) sprite_overrides.push_back(ents[row]);
                // a mask draws as a Simple sprite of its own sprite
                SpriteRenderer sr;
                if (masks) {
                    sr.sprite = sms[row].sprite;
                    sr.sort_point = sms[row].sort_point;
                    sr.layers = sms[row].layers;
                } else {
                    sr = srs[row];
                }
                const SpriteBinding* b = nullptr;
                if (sprite_bindings_ != nullptr) if (const auto bit = sprite_bindings_->find(sr.sprite.id); bit != sprite_bindings_->end()) b = &bit->second;
                // an unbound sprite draws nothing until it binds
                if (b == nullptr || b->width == 0 || b->height == 0) {
                    c.withheld.push_back(ents[row].id());
                    if (sr.sprite.id != 0) c.unbound.push_back(sr.sprite.id);
                    ++stats.withheld;
                    continue;
                }
                // nor does one whose material is still read
                if (gate_ != nullptr && !gate_->settled(sr.material.id, false)) {
                    c.withheld.push_back(ents[row].id());
                    c.waits = true;
                    ++stats.withheld;
                    continue;
                }
                ExtractedInstance inst;
                inst.entity = ents[row];
                const Mat4 l2w = ltws != nullptr ? ltws[row].value : scene::world_matrix(world, ents[row]);
                inst.world = sprite_world(l2w, *b, sr);
                inst.mesh_key = inst.renderer_mesh = sr.draw_mode == SpriteDrawMode::Simple ? sprite_quad_ : sprite_grid_;
                inst.material_key = masks ? mask_material_ : sr.material.id != 0 ? sr.material.id : sprite_material_;
                inst.layers = sr.layers;
                inst.sorting_layer = sr.sorting_layer;
                inst.order_in_layer = sr.order_in_layer;
                inst.sorting_group = sorting_group_of(ents[row].id());
                inst.shadow_casting_mode = ShadowCastingMode::Off;
                inst.receive_shadows = false;
                inst.occluder = false;
                inst.override_block = b->block;
                if (user_values != nullptr) inst.user_value = user_values[row].value;
                SpriteExtract x;
                x.sprite = sr.sprite.id;
                x.page = b->page;
                sprite_words(*b, sr, sorting_ != nullptr ? sorting_->rank_of(sr.sorting_layer) : 0u, x.words);
                sprite_pivot(*b, sr, x.pivot);
                x.mode = static_cast<std::uint8_t>(sr.draw_mode);
                x.sort_point = static_cast<std::uint8_t>(sr.sort_point);
                x.interaction = static_cast<std::uint8_t>(sr.mask_interaction);
                if (masks) {
                    const SpriteMask& m = sms[row];
                    x.mask = true;
                    x.custom_range = m.custom_range;
                    x.front_layer = m.front_sorting_layer; x.front_order = m.front_order;
                    x.back_layer = m.back_sorting_layer; x.back_order = m.back_order;
                    const float cut = std::isnan(m.alpha_cutoff) ? 0.0f : std::clamp(m.alpha_cutoff, 0.0f, 1.0f);
                    x.words[12] = static_cast<std::uint32_t>(static_cast<double>(cut) * 65535.0 + 0.5);
                }
                c.sprites.push_back(x);
                inst.sprite_entry = static_cast<std::uint32_t>(c.sprites.size());
                c.instances.push_back(inst);
            }
            std::sort(c.withheld.begin(), c.withheld.end());
            std::sort(c.unbound.begin(), c.unbound.end());
            c.unbound.erase(std::unique(c.unbound.begin(), c.unbound.end()), c.unbound.end());
        }
        unbound_sprites.insert(unbound_sprites.end(), c.unbound.begin(), c.unbound.end());
        spans.push_back(Span{key, static_cast<std::uint32_t>(instances.size()), static_cast<std::uint32_t>(c.instances.size()), rebuilt});
        const std::size_t first = instances.size();
        const auto base = static_cast<std::uint32_t>(sprites.size());
        instances.insert(instances.end(), c.instances.begin(), c.instances.end());
        for (std::size_t i = first; i < instances.size(); ++i) instances[i].sprite_entry += base;
        sprites.insert(sprites.end(), c.sprites.begin(), c.sprites.end());
        next[key] = std::move(c);
    };
    ecs::Query sprite_rows(world, ecs::QueryDesc{{ecs::type_id<SpriteRenderer>(), ecs::type_id<scene::Transform>()}, {ecs::type_id<MeshRenderer>()}, {}, {}, false});
    ecs::Query sprite_affine(world, ecs::QueryDesc{{ecs::type_id<SpriteRenderer>(), ecs::type_id<scene::AffineTransform>()}, {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>()}, {}, {}, false});
    ecs::Query mask_rows(world, ecs::QueryDesc{{ecs::type_id<SpriteMask>(), ecs::type_id<scene::Transform>()}, {ecs::type_id<MeshRenderer>(), ecs::type_id<SpriteRenderer>()}, {}, {}, false});
    ecs::Query mask_affine(world, ecs::QueryDesc{{ecs::type_id<SpriteMask>(), ecs::type_id<scene::AffineTransform>()}, {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>(), ecs::type_id<SpriteRenderer>()}, {}, {}, false});
    sprite_first = static_cast<std::uint32_t>(instances.size());
    for (ecs::ChunkView& v : sprite_rows.chunks()) extract_sprite_chunk(v, false);
    for (ecs::ChunkView& v : sprite_affine.chunks()) extract_sprite_chunk(v, false);
    for (ecs::ChunkView& v : mask_rows.chunks()) extract_sprite_chunk(v, true);
    for (ecs::ChunkView& v : mask_affine.chunks()) extract_sprite_chunk(v, true);
    sprite_rows_extracted = static_cast<std::uint32_t>(instances.size()) - sprite_first;
    ecs::Query both(world, ecs::QueryDesc{{ecs::type_id<SpriteRenderer>(), ecs::type_id<MeshRenderer>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : both.chunks()) for (const ecs::Entity e : v.entities()) if (warned_both_.insert(e.id()).second) mesh_and_sprite.push_back(e);
    for (const ecs::TypeId drawn : {ecs::type_id<SpriteRenderer>(), ecs::type_id<MeshRenderer>()}) {
        ecs::Query masked(world, ecs::QueryDesc{{ecs::type_id<SpriteMask>(), drawn}, {}, {}, {}, false});
        for (ecs::ChunkView& v : masked.chunks()) for (const ecs::Entity e : v.entities()) if (warned_masks_.insert(e.id()).second) mask_beside_renderer.push_back(e);
    }
    for (const auto& [serial, c] : cache_) if (!c.instances.empty() && !next.contains(serial)) forget_meshes(serial, c);
    cache_ = std::move(next);
    for (auto& [serial, c] : derived_) {
        if (c.world != world_id_) continue;
        const bool changed = force || world_changed_ || c.changed;
        spans.push_back({serial,static_cast<std::uint32_t>(instances.size()),static_cast<std::uint32_t>(c.instances.size()),changed});
        instances.insert(instances.end(),c.instances.begin(),c.instances.end());
        ++stats.chunks;
        if (changed) ++stats.rebuilt_chunks;
        c.changed = false;
    }
    stats.instances = static_cast<std::uint32_t>(instances.size());
    ecs::Query light_query(world, ecs::QueryDesc{{ecs::type_id<Light>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : light_query.chunks()) {
        const std::span<const ecs::Entity> ents = v.entities();
        const std::span<const Light> ls = v.get_read<Light>();
        for (std::uint32_t row = 0; row < v.count; ++row) {
            if (!v.enabled(row)) continue;
            if (presented_hidden(ents[row].id())) continue;
            ExtractedLight l;
            l.light = ls[row];
            l.entity = ents[row].id();
            const Mat4 w = drawn_world(world, ents[row]);
            l.position = w.transform_point({0, 0, 0});
            const schema::Vec3 fwd = w.transform({0, 0, -1, 0}).x == 0 && w.transform({0, 0, -1, 0}).y == 0 && w.transform({0, 0, -1, 0}).z == 0 ? schema::Vec3{0, -1, 0} : normalize({w.transform({0, 0, -1, 0}).x, w.transform({0, 0, -1, 0}).y, w.transform({0, 0, -1, 0}).z});
            l.direction = fwd;
            const schema::Vec3 y = {w.transform({0, 1, 0, 0}).x, w.transform({0, 1, 0, 0}).y, w.transform({0, 1, 0, 0}).z};
            const float along = scene::dot(y, fwd);
            schema::Vec3 up = {y.x - fwd.x * along, y.y - fwd.y * along, y.z - fwd.z * along};
            if (scene::dot(up, up) < 1e-12f) up = scene::cross(scene::cross(fwd, std::abs(fwd.y) < 0.9f ? schema::Vec3{0, 1, 0} : schema::Vec3{1, 0, 0}), fwd);
            l.up = normalize(up);
            lights.push_back(l);
        }
    }
    stats.lights = static_cast<std::uint32_t>(lights.size());
    // the LOD groups by chunk: one that stands keeps its groups, at another place when an earlier chunk gained or lost some
    ecs::Query group_query(world, ecs::QueryDesc{{ecs::type_id<LodGroup>()}, {}, {}, {}, false});
    const std::span<ecs::ChunkView> group_views = group_query.chunks();
    std::vector<GroupChunk> group_now(group_views.size());
    std::vector<const detail::InstanceChunk*> group_sets;
    const std::size_t sets = group_views.size();  // the banks' own sets come after the chunks
    const bool group_known = !force && !world_changed_ && lod_groups_version_ != 0;
    for (std::size_t k = 0; k < group_views.size(); ++k) {
        ecs::ChunkView& v = group_views[k];
        GroupChunk& g = group_now[k];
        g.serial = v.chunk_serial(); g.rows = v.count; g.enabled_version = v.enabled_stamp();
        g.group_version = v.write_stamp(ecs::type_id<LodGroup>()); g.world_version = v.write_stamp(ecs::type_id<scene::LocalToWorld>());
        // a world matrix composed through the parents shows in no version of this chunk
        g.composed = v.count != 0 && v.column_read(ecs::type_id<scene::LocalToWorld>()) == nullptr;
        if (const auto stands = groups_stand ? cache_.find(g.serial | kGroupSpan) : cache_.end(); stands != cache_.end()) g.heights_version = stands->second.heights_version;
    }
    for (const auto& [serial, set] : derived_) {
        if (set.world != world_id_ || set.groups.empty()) continue;
        GroupChunk& g = group_now.emplace_back();
        g.serial = serial; g.group_version = set.version;
        g.rows = g.enabled = static_cast<std::uint32_t>(set.groups.size());
        group_sets.push_back(&set);
    }
    bool group_same = group_known && group_now.size() == group_chunks_.size();
    for (std::size_t k = 0; group_same && k < group_now.size(); ++k) group_same = group_now[k].serial == group_chunks_[k].serial && group_now[k].rows == group_chunks_[k].rows && group_now[k].enabled_version == group_chunks_[k].enabled_version;
    const auto group_rows = [&](std::size_t k, std::size_t at) {
        if (k >= sets) { const auto& set = group_sets[k - sets]->groups; std::copy(set.begin(), set.end(), lod_groups.begin() + static_cast<std::ptrdiff_t>(at)); return; }
        ecs::ChunkView& v = group_views[k];
        const std::span<const ecs::Entity> ents = v.entities();
        const std::span<const LodGroup> gs = v.get_read<LodGroup>();
        for (std::uint32_t row = 0; row < v.count; ++row)
            if (v.enabled(row)) {
                const auto height = impostor_heights_.find(ents[row].id());
                lod_groups[at++] = ExtractedLodGroup{ents[row].id(), scene::world_of(world, ents[row]), gs[row], height != impostor_heights_.end() ? height->second : 0.0f};
            }
    };
    const auto stands_as = [](const GroupChunk& g, const GroupChunk& was) { return g.group_version == was.group_version && g.world_version == was.world_version && g.heights_version == was.heights_version && !g.composed; };
    lod_group_changes_.clear();
    if (group_same) {
        for (std::size_t k = 0; k < group_now.size(); ++k) {
            GroupChunk& g = group_now[k];
            const GroupChunk& was = group_chunks_[k];
            g.first = was.first; g.enabled = was.enabled;
            if (stands_as(g, was)) continue;
            group_rows(k, g.first);
            lod_group_changes_.push_back({g.first, g.enabled});
        }
        if (!lod_group_changes_.empty()) { ++lod_groups_version_; lod_groups_whole_ = false; }
    } else {
        std::uint32_t total = 0;
        for (std::size_t k = 0; k < group_now.size(); ++k) {
            std::uint32_t enabled = group_now[k].enabled;
            if (k < sets) for (std::uint32_t row = 0; row < group_views[k].count; ++row) enabled += group_views[k].enabled(row) ? 1u : 0u;
            group_now[k].first = total; group_now[k].enabled = enabled;
            total += enabled;
        }
        std::unordered_map<std::uint64_t, const GroupChunk*> known;
        if (group_known) for (const GroupChunk& g : group_chunks_) known.emplace(g.serial, &g);
        lod_groups_were_.swap(lod_groups);
        lod_groups.resize(total);
        for (std::size_t k = 0; k < group_now.size(); ++k) {
            const GroupChunk& g = group_now[k];
            const auto it = known.find(g.serial);
            if (it != known.end() && it->second->rows == g.rows && it->second->enabled_version == g.enabled_version && stands_as(g, *it->second)) {
                std::move(lod_groups_were_.data() + it->second->first, lod_groups_were_.data() + it->second->first + it->second->enabled, lod_groups.data() + g.first);
                continue;
            }
            group_rows(k, g.first);
            if (g.enabled != 0) lod_group_changes_.push_back({g.first, g.enabled});
        }
        ++lod_groups_version_;
        lod_groups_whole_ = true;
    }
    group_chunks_ = std::move(group_now);
    // the frame camera: the last screen camera in render order
    cameras.clear();
    for (const CameraEntry& c : cameras_in_render_order(world)) {
        if (presented_hidden(c.entity.id())) continue;
        ExtractedCamera ec;
        ec.camera = c.camera;
        ec.world = scene::world_of(world, c.entity);
        ec.valid = true;
        ec.entity = c.entity.id();
        cameras.push_back(ec);
        if (c.camera.target_texture.id == 0) camera = ec;
    }
    extract_ambient(world);
    reflection_probes.clear();
    ecs::Query probe_query(world, ecs::QueryDesc{{ecs::type_id<ReflectionProbe>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : probe_query.chunks()) {
        const std::span<const ecs::Entity> ents = v.entities();
        const std::span<const ReflectionProbe> ps = v.get_read<ReflectionProbe>();
        for (std::uint32_t row = 0; row < v.count; ++row) {
            if (!v.enabled(row)) continue;
            if (hidden(ents[row].id())) continue;
            ExtractedReflectionProbe p;
            p.probe = ps[row];
            p.entity = ents[row].id();
            const Mat4 w = drawn_world(world, ents[row]);
            p.position = w.transform_point({0, 0, 0});
            p.rotation = rotation_of(w);
            const schema::Vec3 off = rotate(p.rotation, p.probe.box_offset);
            p.center = {p.position.x + off.x, p.position.y + off.y, p.position.z + off.z};
            p.extents = {std::fabs(p.probe.box_size.x) * 0.5f, std::fabs(p.probe.box_size.y) * 0.5f, std::fabs(p.probe.box_size.z) * 0.5f};
            reflection_probes.push_back(p);
        }
    }
    std::sort(reflection_probes.begin(), reflection_probes.end(), [](const ExtractedReflectionProbe& a, const ExtractedReflectionProbe& b) { return a.entity < b.entity; });
    planar_probes.clear();
    ecs::Query planar_query(world, ecs::QueryDesc{{ecs::type_id<PlanarReflectionProbe>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : planar_query.chunks()) {
        const std::span<const ecs::Entity> ents = v.entities();
        const std::span<const PlanarReflectionProbe> ps = v.get_read<PlanarReflectionProbe>();
        for (std::uint32_t row = 0; row < v.count; ++row) {
            if (!v.enabled(row) || hidden(ents[row].id())) continue;
            const Mat4 w = scene::world_of(world, ents[row]);
            planar_probes.push_back(ExtractedPlanarProbe{ps[row], ents[row].id(), w.transform_point({0, 0, 0}), rotation_of(w)});
        }
    }
    std::sort(planar_probes.begin(), planar_probes.end(), [](const ExtractedPlanarProbe& a, const ExtractedPlanarProbe& b) { return a.entity < b.entity; });
    decals.clear();
    ecs::Query decal_query(world, ecs::QueryDesc{{ecs::type_id<DecalProjector>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : decal_query.chunks()) {
        const std::span<const ecs::Entity> ents = v.entities();
        const std::span<const DecalProjector> ds = v.get_read<DecalProjector>();
        for (std::uint32_t row = 0; row < v.count; ++row) {
            if (!v.enabled(row)) continue;
            if (hidden(ents[row].id())) continue;
            ExtractedDecal d;
            d.projector = ds[row];
            d.entity = ents[row].id();
            d.world = drawn_world(world, ents[row]);
            decals.push_back(d);
        }
    }
    std::sort(decals.begin(), decals.end(), [](const ExtractedDecal& a, const ExtractedDecal& b) { return a.entity < b.entity; });
    environment = select_environment(world, held_, presented_hidden_);
    return stats;
}

ExtractedEnvironment select_environment(ecs::World& world, const std::unordered_set<std::uint64_t>* held, std::span<const std::uint64_t> hidden) {
    ExtractedEnvironment best;
    const std::uint32_t active = scene::active_scene_id(world.id());
    bool best_in_active = false;
    ecs::Query env_query(world, ecs::QueryDesc{{ecs::type_id<Environment>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : env_query.chunks()) {
        const std::span<const ecs::Entity> ents = v.entities();
        const std::span<const Environment> envs = v.get_read<Environment>();
        for (std::uint32_t row = 0; row < v.count; ++row) {
            if (!v.enabled(row)) continue;
            const std::uint64_t eid = ents[row].id();
            if ((held != nullptr && held->contains(eid)) || std::binary_search(hidden.begin(), hidden.end(), eid)) continue;
            const scene::SceneOwner* so = world.get_read<scene::SceneOwner>(ents[row]);
            const std::uint32_t owner = so != nullptr ? so->scene : 0u;
            const bool in_active = active != 0u && owner == active;
            bool beats = !best.valid;
            if (!beats) {
                if (envs[row].priority != best.environment.priority) beats = envs[row].priority > best.environment.priority;
                else if (in_active != best_in_active) beats = in_active;
                else if (owner != best.owner_scene) beats = owner < best.owner_scene;
                else beats = eid < best.entity;
            }
            if (beats) {
                best.environment = envs[row];
                best.valid = true;
                best.entity = eid;
                best.owner_scene = owner;
                best_in_active = in_active;
            }
        }
    }
    return best;
}

}  // namespace jage::renderer
