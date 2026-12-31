#include "rows.hpp"

#include <algorithm>

#include "jage/ecs/baked_image.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"

namespace jage::streaming::detail {

bool commit_baked_rows(ecs::World& world, std::span<const std::uint8_t> entities, bool names_taken, std::span<const StableEntry> stable, std::span<const std::uint32_t> referrers,
                       std::uint32_t externals, std::uint32_t row_count, std::vector<ecs::Entity>& rows, std::string& error) {
    rows.clear();
    // the always-loaded objects the chunk references are in the world before it
    std::vector<std::pair<std::uint32_t, ecs::Entity>> targets;
    if (externals != 0) {
        for (const StableEntry& e : stable) {
            if (e.kind != static_cast<std::uint32_t>(StableKind::External)) continue;
            ecs::Entity live = ecs::find_stable(world, e.stable);
            // another chunk's object is there or not by the order of the loads, so it is never the target
            if (live.valid()) if (const scene::SceneOwner* o = world.get_read<scene::SceneOwner>(live); o != nullptr && o->scene >= scene::kChunkOwnerBase) live = ecs::Entity{};
            if (!live.valid()) core::emit(core::Severity::Warning, "streaming", "a chunk references " + scene::stable_ref_text(e.stable) + ", which no object of the always-loaded set holds: the reference is empty, and a joint that names it is left out");
            targets.emplace_back(e.index, live);
        }
    }
    if (!(names_taken ? ecs::load_named_baked(world, entities, &rows) : ecs::load_baked(world, entities, &rows))) { error = "the chunk's entities do not load into this world"; return false; }
    // the tables index rows by the header's count: a bake of another count is refused with its rows gone again
    if (rows.size() != row_count) {
        for (const ecs::Entity e : rows) world.destroy(e);
        error = "the chunk's entity bake holds " + std::to_string(rows.size()) + " rows, its header " + std::to_string(row_count);
        rows.clear();
        return false;
    }
    if (targets.empty()) return true;
    std::vector<std::pair<std::uint64_t, ecs::Entity>> remap;
    for (const auto& [row, live] : targets) remap.emplace_back(rows[row].id(), live);
    std::sort(remap.begin(), remap.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    const ecs::TypeId joint = core::fnv1a64("Joint");
    std::vector<ecs::Entity> loose;
    for (const std::uint32_t r : referrers) {
        const ecs::Archetype* a = world.archetype_of(rows[r]);
        if (a == nullptr) continue;
        for (const ecs::Archetype::Column& col : a->columns()) {
            if (col.schema == nullptr) continue;
            void* data = world.get(rows[r], col.type);
            if (data == nullptr) continue;
            ecs::visit_entity_refs(*col.schema, data, [&](schema::EntityRef& ref) {
                const auto it = std::lower_bound(remap.begin(), remap.end(), ref.id, [](const auto& m, std::uint64_t v) { return m.first < v; });
                if (it == remap.end() || it->first != ref.id) return;
                ref.id = it->second.id();
                if (!it->second.valid() && col.type == joint) loose.push_back(rows[r]);
            });
        }
    }
    for (const ecs::Entity e : loose) if (world.has(e, joint)) world.remove(e, joint);
    for (const auto& [row, live] : targets) {
        world.destroy(rows[row]);
        rows[row] = ecs::Entity{};
    }
    return true;
}

}  // namespace jage::streaming::detail
