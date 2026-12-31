// The contact log and the active contacts (manual 35, "Contact log"): presentation state beside the game's events, never in a
// snapshot or a hash, written after each step in the step's fixed event order.
#include "jolt.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/profiler.hpp"

namespace jage::physics {
namespace detail {
namespace {

std::uint64_t leaf_material(const Table& t, std::uint64_t collider) {
    const auto it = t.leaf_of.find(collider);
    return it != t.leaf_of.end() ? it->second->material : 0;
}

bool block_body(const JPH::BodyID id, const Table& t) {
    const JPH::BodyInterface& bi = t.system->GetBodyInterfaceNoLock();
    return (bi.GetUserData(id) & kBlockTag) != 0;
}

// One side of a pair: an entity's collider, or a block's record or terrain with the leaf of the sub-shape.
struct Side {
    std::uint64_t collider = 0, stable = 0;
    std::uint32_t chunk = kNoChunk;
    const Leaf* leaf = nullptr;
    bool block = false;
};
bool side_of(const Table& t, JPH::BodyID body, JPH::SubShapeID sub, Side& out) {
    const JPH::BodyLockInterface& locks = t.system->GetBodyLockInterfaceNoLock();
    JPH::BodyLockRead lock(locks, body);
    if (!lock.Succeeded()) return false;
    const JPH::Body& b = lock.GetBody();
    out = Side{};
    if ((b.GetUserData() & kBlockTag) != 0) {
        out.block = true;
        out.leaf = block_leaf_at(t, b.GetShape(), sub, out.stable, out.chunk);
        return out.leaf != nullptr;
    }
    out.collider = collider_of(t, body, sub);
    if (out.collider == 0) return false;
    const auto it = t.leaf_of.find(out.collider);
    out.leaf = it != t.leaf_of.end() ? it->second : nullptr;
    return true;
}

ContactRecord block_record(std::uint64_t step, ContactEvent::Kind kind, const BlockSub& s, std::uint64_t material_b, std::uint64_t material_a) {
    ContactRecord r;
    r.step = step;
    r.kind = kind;
    r.a = ecs::Entity::from_id(s.collider);
    r.stable_b = s.stable;
    r.chunk_b = s.chunk;
    r.material_a = material_a;
    r.material_b = material_b;
    return r;
}

ContactEvent::Kind exit_kind(bool trigger) { return trigger ? ContactEvent::Kind::TriggerExit : ContactEvent::Kind::CollisionExit; }

std::uint64_t block_record_material(const Table& t, std::uint64_t stable, std::uint32_t chunk) {
    if (chunk >= t.blocks.size() || !t.blocks[chunk]) return 0;
    const PreparedBlock::Impl& b = *t.blocks[chunk];
    if (b.terrain_samples != 0 && stable == b.terrain_id) return b.terrain_leaf.material;
    const auto it = std::lower_bound(b.stable_ids.begin(), b.stable_ids.end(), stable);
    return it != b.stable_ids.end() && *it == stable ? b.leaves[static_cast<std::size_t>(it - b.stable_ids.begin())].material : 0;
}

void end_block_sub(Table& t, const BlockSub& s, std::uint64_t step, std::vector<LoggedContact>& out) {
    const auto pit = t.block_pairs.find(BlockPairKey{s.collider, s.stable, s.chunk});
    if (pit == t.block_pairs.end() || --pit->second != 0) return;
    t.block_pairs.erase(pit);
    out.push_back({block_record(step, exit_kind(s.trigger), s, block_record_material(t, s.stable, s.chunk), leaf_material(t, s.collider)), {}});
}

}  // namespace

void log_contacts(Table& t, std::span<const ContactEventWorld> events, std::span<const RawContact> records, std::uint64_t step) {
    JAGE_PROFILE_ZONE("physics.contact_log", "physics");
    std::vector<KeptUpdate> updates;
    {
        const std::lock_guard<std::mutex> lock(t.contacts_mutex);
        updates.swap(t.kept_updates);
    }
    std::stable_sort(updates.begin(), updates.end(), [](const KeptUpdate& a, const KeptUpdate& b) { return std::minmax(a.key1, a.key2) < std::minmax(b.key1, b.key2); });
    for (const KeptUpdate& u : updates) t.kept[std::minmax(u.key1, u.key2)] = u.kept;
    // a contact that stood before the log knew it (a restored snapshot, a log turned on late) is tracked again, without an Enter
    std::set<std::pair<std::uint64_t, std::uint64_t>> added;
    for (const RawContact& r : records) if (r.added) added.insert(std::minmax(r.key1, r.key2));
    for (const KeptUpdate& u : updates) {
        const auto key = std::minmax(u.key1, u.key2);
        if (t.block_subs.contains(key) || added.contains(key)) continue;
        const bool b1 = block_body(u.kept.body1, t), b2 = block_body(u.kept.body2, t);
        Side entity, block;
        if (b1 == b2 || !side_of(t, b1 ? u.kept.body2 : u.kept.body1, b1 ? u.kept.sub2 : u.kept.sub1, entity) || !side_of(t, b1 ? u.kept.body1 : u.kept.body2, b1 ? u.kept.sub1 : u.kept.sub2, block)) continue;
        BlockSub s;
        s.collider = entity.collider;
        s.stable = block.stable;
        s.chunk = block.chunk;
        t.block_subs[key] = s;
        ++t.block_pairs[BlockPairKey{s.collider, s.stable, s.chunk}];
    }
    std::vector<LoggedContact> out;
    for (const RawContact& r : records) {
        const auto key = std::minmax(r.key1, r.key2);
        if (!r.added) {
            if (asleep(t, r.body1, r.body2)) {
                if (const auto it = t.block_subs.find(key); it != t.block_subs.end()) it->second.dormant = 1;
                continue;
            }
            t.kept.erase(key);
            const auto it = t.block_subs.find(key);
            if (it == t.block_subs.end()) continue;
            const BlockSub s = it->second;
            t.block_subs.erase(it);
            end_block_sub(t, s, step, out);
            continue;
        }
        const bool b1 = block_body(r.body1, t), b2 = block_body(r.body2, t);
        if (b1 == b2) continue;
        if (const auto known = t.block_subs.find(key); known != t.block_subs.end()) { known->second.dormant = 0; continue; }
        Side entity, block;
        if (!side_of(t, b1 ? r.body2 : r.body1, b1 ? r.sub2 : r.sub1, entity) || !side_of(t, b1 ? r.body1 : r.body2, b1 ? r.sub1 : r.sub2, block)) continue;
        BlockSub s;
        s.collider = entity.collider;
        s.stable = block.stable;
        s.chunk = block.chunk;
        s.trigger = r.sensor || (entity.leaf != nullptr && entity.leaf->trigger);
        t.block_subs[key] = s;
        if (t.block_pairs[BlockPairKey{s.collider, s.stable, s.chunk}]++ != 0) continue;
        LoggedContact logged;
        ContactRecord& c = logged.record;
        c = block_record(step, s.trigger ? ContactEvent::Kind::TriggerEnter : ContactEvent::Kind::CollisionEnter, s, block.leaf->material,
                         entity.leaf != nullptr ? entity.leaf->material : 0);
        if (!s.trigger) {
            // the normal from the entity's side to the block's
            c.normal = b1 ? Vec3{-r.normal.x, -r.normal.y, -r.normal.z} : r.normal;
            logged.point = r.point;
            c.speed = r.speed;
        }
        out.push_back(logged);
    }
    // a block that left the world takes its contacts along; a dormant contact whose entity woke and did not come back has ended
    for (auto it = t.block_subs.begin(); it != t.block_subs.end();) {
        BlockSub& s = it->second;
        const bool gone = s.chunk >= t.blocks.size() || !t.blocks[s.chunk];
        if (!gone && s.dormant == 0) { ++it; continue; }
        if (!gone) {
            const JPH::BodyID body1(static_cast<std::uint32_t>(it->first.first >> 32)), body2(static_cast<std::uint32_t>(it->first.second >> 32));
            if (asleep(t, body1, body2)) { s.dormant = 1; ++it; continue; }
            if (++s.dormant < 3) { ++it; continue; }
        }
        const BlockSub ended = s;
        t.kept.erase(it->first);
        it = t.block_subs.erase(it);
        end_block_sub(t, ended, step, out);
    }
    // a kept point whose contact no longer stands
    std::erase_if(t.kept, [&](const auto& k) { return !t.sub_pairs.contains(k.first) && !t.block_subs.contains(k.first); });
    for (const ContactEventWorld& e : events) {
        LoggedContact logged{{}, e.point};
        ContactRecord& c = logged.record;
        c.step = step;
        c.kind = e.kind;
        c.a = e.a;
        c.b = e.b;
        c.normal = e.normal;
        c.speed = e.speed;
        c.material_a = leaf_material(t, e.a.id());
        c.material_b = leaf_material(t, e.b.id());
        out.push_back(logged);
    }
    std::stable_sort(out.begin(), out.end(), [](const LoggedContact& x, const LoggedContact& y) {
        const ContactRecord &a = x.record, &b = y.record;
        if (a.kind != b.kind) return a.kind < b.kind;
        if (a.a.id() != b.a.id()) return a.a.id() < b.a.id();
        if (a.b.id() != b.b.id()) return a.b.id() < b.b.id();
        if (a.chunk_b != b.chunk_b) return a.chunk_b < b.chunk_b;
        return a.stable_b < b.stable_b;
    });
    ContactLog& log = t.log;
    const std::size_t capacity = log.ring.size();
    for (const LoggedContact& c : out) log.ring[static_cast<std::size_t>(log.next++ % capacity)] = c;
}

}  // namespace detail

using namespace detail;

void set_contact_log(ecs::World& world, std::uint32_t capacity) {
    Table& t = table(world);
    t.log.chosen = true;
    if (capacity == t.log.ring.size()) return;
    t.log.ring.assign(capacity, LoggedContact{});
    t.log.base = t.log.next;
    if (capacity != 0) return;
    const std::lock_guard<std::mutex> lock(t.contacts_mutex);
    t.kept_updates.clear();
    t.kept.clear();
    t.block_subs.clear();
    t.block_pairs.clear();
}

bool contact_log_chosen(ecs::World& world) {
    const Table* t = find_table(world);
    return t != nullptr && t->log.chosen;
}

std::uint32_t read_contacts(ecs::World& world, std::uint64_t& cursor, std::span<ContactRecord> out, std::uint32_t* missed) {
    if (missed != nullptr) *missed = 0;
    Table* t = find_table(world);
    if (t == nullptr || t->log.ring.empty()) return 0;
    const ContactLog& log = t->log;
    const std::uint64_t capacity = log.ring.size();
    const std::uint64_t oldest = std::max(log.base, log.next > capacity ? log.next - capacity : 0);
    if (cursor > log.next) cursor = log.next;
    if (cursor < oldest) {
        if (missed != nullptr) *missed = static_cast<std::uint32_t>(std::min<std::uint64_t>(oldest - cursor, 0xFFFFFFFFu));
        cursor = oldest;
    }
    const OriginFrame frame(world);
    std::uint32_t n = 0;
    for (; cursor < log.next && n < out.size(); ++cursor, ++n) {
        const LoggedContact& c = log.ring[static_cast<std::size_t>(cursor % capacity)];
        out[n] = c.record;
        out[n].point = placed(c.record.kind) ? frame.pos_to_local(c.point) : Vec3{};
        out[n].normal = frame.dir_to_local(c.record.normal);
    }
    return n;
}

std::uint32_t active_contacts(ecs::World& world, float min_tangential_speed, std::span<ActiveContact> out) {
    Table* t = find_table(world);
    if (t == nullptr || !t->system || t->log.ring.empty()) return 0;
    const OriginFrame frame(world);
    const JPH::BodyInterface& bi = t->system->GetBodyInterfaceNoLock();
    struct PairKey {
        std::uint64_t a = 0, b = 0, stable_a = 0, stable_b = 0;
        std::uint32_t chunk_a = kNoChunk, chunk_b = kNoChunk;
        auto operator<=>(const PairKey&) const = default;
    };
    std::map<PairKey, ActiveContact> pairs;
    for (const auto& [key, kp] : t->kept) {
        (void)key;
        if (!bi.IsAdded(kp.body1) || !bi.IsAdded(kp.body2)) continue;
        Side s1, s2;
        if (!side_of(*t, kp.body1, kp.sub1, s1) || !side_of(*t, kp.body2, kp.sub2, s2) || (s1.block && s2.block)) continue;
        if ((s1.leaf != nullptr && s1.leaf->trigger) || (s2.leaf != nullptr && s2.leaf->trigger)) continue;
        // a is the entity of the lower collider id, or the entity beside a block; the normal runs from a to b
        const bool flip = s1.block || (!s2.block && s2.collider < s1.collider);
        const Side& a = flip ? s2 : s1;
        const Side& b = flip ? s1 : s2;
        const PairKey pk{a.collider, b.collider, a.stable, b.stable, a.chunk, b.chunk};
        if (pairs.contains(pk)) continue;
        const bool plane = planar(bi.GetObjectLayer(kp.body1));
        const JPH::RVec3 p = plane ? JPH::RVec3(to_jolt(frame.pos_to_local(kp.point))) : to_jolt_r(kp.point);
        const JPH::Vec3 seen = plane ? to_jolt(frame.dir_to_local(kp.normal)) : to_jolt(kp.normal), n = flip ? -seen : seen;
        const JPH::Vec3 va = bi.GetPointVelocity(flip ? kp.body2 : kp.body1, p), vb = bi.GetPointVelocity(flip ? kp.body1 : kp.body2, p);
        const JPH::Vec3 rel = va - vb;
        const float along = rel.Dot(n);
        ActiveContact c;
        c.a = ecs::Entity::from_id(a.collider);
        c.b = ecs::Entity::from_id(b.collider);
        c.stable_a = a.stable;
        c.stable_b = b.stable;
        c.chunk_a = a.chunk;
        c.chunk_b = b.chunk;
        c.point = frame.pos_to_local(kp.point);
        c.normal = frame_of(frame, plane).dir_to_local(n);
        c.normal_speed = along;
        c.tangential_speed = (rel - n * along).Length();
        c.material_a = a.leaf != nullptr ? a.leaf->material : 0;
        c.material_b = b.leaf != nullptr ? b.leaf->material : 0;
        pairs.emplace(pk, c);
    }
    std::vector<std::pair<PairKey, ActiveContact>> list;
    for (const auto& [k, c] : pairs) if (c.tangential_speed >= min_tangential_speed) list.emplace_back(k, c);
    std::stable_sort(list.begin(), list.end(), [](const auto& x, const auto& y) { return x.second.tangential_speed > y.second.tangential_speed; });
    for (std::size_t i = 0; i < list.size() && i < out.size(); ++i) out[i] = list[i].second;
    return static_cast<std::uint32_t>(list.size());
}

}  // namespace jage::physics
