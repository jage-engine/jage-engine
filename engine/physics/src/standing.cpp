#include "standing.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

#include "bodies.hpp"
#include "jage/csg/body.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"

namespace jage::physics::detail {
namespace {

// Every component plan_body reads of a collider, its body or an ancestor; a CSG result is asked for by sync_impl.
const auto& read_types() {
    static const std::array types{ecs::type_id<Collider>(),         ecs::type_id<RigidBody>(),           ecs::type_id<Body2D>(),      ecs::type_id<scene::Transform>(),
                                  ecs::type_id<scene::AffineTransform>(), ecs::type_id<scene::WorldPosition>(), ecs::type_id<ecs::Parent>(), ecs::type_id<csg::CsgBody>()};
    return types;
}

bool bit(const std::vector<std::uint64_t>& bits, std::size_t row) noexcept { return row / 64 < bits.size() && ((bits[row / 64] >> (row % 64)) & 1u) != 0; }

}  // namespace

void Standing::forget() noexcept {
    query_.reset();
    world_ = 0;
    nodes_.clear();
    free_nodes_.clear();
    node_of_.clear();
    chunks_.clear();
    free_chunks_.clear();
    by_serial_.clear();
    bodies_.clear();
    due_.clear();
    meshed_.clear();
    csg_.clear();
    gone_.clear();
    emptied_.clear();
}

void Standing::settle(std::uint64_t body, bool of_mesh, bool of_csg) {
    if (due_.erase(body) == 0) return;
    if (of_mesh) meshed_.insert(body);
    if (of_csg) csg_.insert(body);
}

void Standing::touch(std::uint64_t body) {
    if (!bodies_.contains(body) || !due_.insert(body).second) return;
    meshed_.erase(body);
    csg_.erase(body);
}

void Standing::touch_collider(ecs::Entity collider) {
    if (const std::uint32_t n = find(collider); n != none && nodes_[n].body != 0) touch(nodes_[n].body);
}

void Standing::touch_all() {
    for (const auto& [id, colliders] : bodies_) due_.insert(due_.end(), id);
    meshed_.clear();
    csg_.clear();
}

std::uint32_t Standing::find(ecs::Entity e) const noexcept {
    const std::uint32_t n = e.index < node_of_.size() ? node_of_[e.index] : none;
    return n != none && nodes_[n].entity == e ? n : none;
}

std::uint32_t Standing::chunk_at(const ecs::ChunkView& view) {
    const auto [at, made] = by_serial_.try_emplace(view.chunk_serial(), 0u);
    if (!made) return at->second;
    if (free_chunks_.empty()) { free_chunks_.push_back(static_cast<std::uint32_t>(chunks_.size())); chunks_.emplace_back(); }
    const std::uint32_t place = at->second = free_chunks_.back();
    free_chunks_.pop_back();
    Chunk& c = chunks_[place];
    c = {};
    c.archetype = view.archetype;
    c.index = view.chunk_index;
    c.serial = view.chunk_serial();
    c.stamp = view.enabled_stamp();
    c.colliders = view.archetype->has(ecs::type_id<Collider>());
    read_rows(c, view);
    const auto columns = view.archetype->columns();
    for (const ecs::TypeId type : read_types()) {
        const int column = view.archetype->column_index(type);
        if (column < 0) continue;
        Column k;
        k.type = type;
        k.size = columns[static_cast<std::size_t>(column)].size;
        k.link = type == ecs::type_id<ecs::Parent>();
        k.stamp = view.write_stamp(type);
        const auto* values = static_cast<const std::uint8_t*>(view.column_read(type));
        k.values.assign(values, values + std::size_t{k.size} * view.count);
        c.columns.push_back(std::move(k));
    }
    return place;
}

void Standing::read_rows(Chunk& chunk, const ecs::ChunkView& view) {
    const auto rows = view.entities();
    const std::uint64_t* bits = view.archetype->entity_bits(view.chunk_index);
    chunk.rows.assign(rows.begin(), rows.end());
    chunk.enabled.assign(bits, bits + view.archetype->bit_words());
}

// The chunk is no more: what it held is somewhere else or gone.
void Standing::leave(Chunk& chunk) {
    moved_.insert(moved_.end(), chunk.rows.begin(), chunk.rows.end());
    by_serial_.erase(chunk.serial);
    chunk.archetype = nullptr;
    chunk.colliders = false;
    chunk.rows.clear();
    chunk.columns.clear();
}

void Standing::read(Chunk& chunk) {
    if (chunk.index >= chunk.archetype->chunk_count()) { leave(chunk); return; }
    const ecs::ChunkView view{chunk.archetype, chunk.index, chunk.archetype->chunk_rows(chunk.index), nullptr, true};
    if (view.chunk_serial() != chunk.serial) { leave(chunk); return; }
    const std::uint64_t stamp = view.enabled_stamp();
    const bool rows_moved = stamp != chunk.stamp;
    if (rows_moved) {
        chunk.stamp = stamp;
        const auto now = view.entities();
        for (std::size_t r = 0; r < std::max(now.size(), chunk.rows.size()); ++r) {
            const ecs::Entity was = r < chunk.rows.size() ? chunk.rows[r] : ecs::kNullEntity, is = r < now.size() ? now[r] : ecs::kNullEntity;
            if (was == is && bit(chunk.enabled, r) == view.entity_enabled(static_cast<std::uint32_t>(r))) continue;
            if (was.valid()) moved_.push_back(was);
            if (is.valid() && is != was) moved_.push_back(is);
        }
        read_rows(chunk, view);
    }
    for (Column& k : chunk.columns) {
        const std::uint64_t written = view.write_stamp(k.type);
        if (written == k.stamp && !rows_moved) continue;
        k.stamp = written;
        const auto* values = static_cast<const std::uint8_t*>(view.column_read(k.type));
        const std::size_t bytes = std::size_t{k.size} * view.count, both = std::min(bytes, k.values.size());
        if (bytes == k.values.size() && (bytes == 0 || std::memcmp(values, k.values.data(), bytes) == 0)) continue;
        std::vector<ecs::Entity>& changed = k.link ? moved_ : written_;
        for (std::size_t at = 0, r = 0; at < both; at += k.size, ++r)
            if (std::memcmp(values + at, k.values.data() + at, k.size) != 0) changed.push_back(chunk.rows[r]);
        k.values.assign(values, values + bytes);
    }
}

// Chunks that hold no collider and no ancestor of one any more.
void Standing::sweep() {
    for (std::uint32_t i = 0; i < chunks_.size(); ++i) {
        Chunk& c = chunks_[i];
        if (c.nodes != 0 || c.colliders || c.free) continue;
        if (c.archetype != nullptr) by_serial_.erase(c.serial);
        c = {};
        c.free = true;
        free_chunks_.push_back(i);
    }
}

std::uint32_t Standing::make(const ecs::World& world, ecs::Entity e) {
    const std::uint32_t chunk = chunk_at(world.chunk_of(e));
    if (free_nodes_.empty()) { free_nodes_.push_back(static_cast<std::uint32_t>(nodes_.size())); nodes_.emplace_back(); }
    const std::uint32_t n = free_nodes_.back();
    free_nodes_.pop_back();
    if (e.index >= node_of_.size()) node_of_.resize(std::size_t{e.index} + 1, none);
    node_of_[e.index] = n;
    nodes_[n] = {};
    nodes_[n].entity = e;
    nodes_[n].chunk = chunk;
    ++chunks_[chunk].nodes;
    return n;
}

// The entity's node with those of its ancestors above it.
std::uint32_t Standing::chain(const ecs::World& world, ecs::Entity e) {
    std::uint32_t result = none, below = none;
    for (ecs::Entity at = e; at.valid() && world.alive(at); at = ecs::parent_of(world, at)) {
        std::uint32_t n = find(at);
        const bool known = n != none;
        if (!known) n = make(world, at);
        if (result == none) result = n;
        if (below != none) {
            Node& child = nodes_[below];
            child.above = n;
            child.next = nodes_[n].first;
            if (child.next != none) nodes_[child.next].before = below;
            nodes_[n].first = below;
        }
        if (known) break;
        below = n;
    }
    return result;
}

void Standing::link(ecs::World& world, ecs::Entity e) {
    if (!world.alive(e) || !world.enabled(e) || !world.has<Collider>(e)) return;
    const std::uint32_t n = chain(world, e);
    Node& node = nodes_[n];
    if (node.collider) return;
    node.collider = true;
    const ecs::Entity body = owner_of(world, e);
    if (body != e && !world.enabled(body)) return;
    node.body = body.id();
    std::vector<std::uint32_t>& colliders = bodies_[node.body];
    node.place = static_cast<std::uint32_t>(colliders.size());
    colliders.push_back(n);
    touch(node.body);
}

void Standing::unlink(std::uint32_t n) {
    Node& node = nodes_[n];
    if (node.body != 0) {
        std::vector<std::uint32_t>& colliders = bodies_.find(node.body)->second;
        nodes_[colliders.back()].place = node.place;
        colliders[node.place] = colliders.back();
        colliders.pop_back();
        touch(node.body);
        if (colliders.empty()) emptied_.push_back(node.body);
    }
    node.body = 0;
    node.collider = false;
    links_.push_back(node.entity);
    for (std::uint32_t at = n; at != none && !nodes_[at].collider && nodes_[at].first == none;) {
        const Node& x = nodes_[at];
        const std::uint32_t above = x.above;
        if (x.before != none) nodes_[x.before].next = x.next;
        else if (above != none) nodes_[above].first = x.next;
        if (x.next != none) nodes_[x.next].before = x.before;
        --chunks_[x.chunk].nodes;
        node_of_[x.entity.index] = none;
        nodes_[at] = {};
        free_nodes_.push_back(at);
        at = above;
    }
}

void Standing::unlink_below(std::uint32_t top) {
    leaves_.clear();
    walk_.assign(1, top);
    while (!walk_.empty()) {
        const std::uint32_t n = walk_.back();
        walk_.pop_back();
        if (nodes_[n].collider) leaves_.push_back(n);
        for (std::uint32_t c = nodes_[n].first; c != none; c = nodes_[c].next) walk_.push_back(c);
    }
    for (const std::uint32_t n : leaves_) unlink(n);
}

void Standing::touch_below(std::uint32_t top) {
    walk_.assign(1, top);
    while (!walk_.empty()) {
        Node& node = nodes_[walk_.back()];
        walk_.pop_back();
        if (node.pass == pass_) continue;
        node.pass = pass_;
        if (node.body != 0) touch(node.body);
        for (std::uint32_t c = node.first; c != none; c = nodes_[c].next) walk_.push_back(c);
    }
}

bool Standing::look(ecs::World& world, std::uint64_t materials, std::uint64_t meshes) {
    const bool anew = query_ == nullptr || world_ != world.id() || structure_ != world.structure() || restores_ != world.restores();
    if (anew) {
        forget();
        world_ = world.id();
        structure_ = world.structure();
        restores_ = world.restores();
        query_ = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<Collider>()}, {}, {}, {}, true});
    } else {
        if (materials != materials_) touch_all();
        if (meshes != meshes_)
            for (const std::uint64_t body : std::exchange(meshed_, {})) touch(body);
    }
    materials_ = materials;
    meshes_ = meshes;
    ++pass_;
    gone_.clear();
    moved_.clear();
    written_.clear();
    links_.clear();
    for (Chunk& c : chunks_) if (c.archetype != nullptr) read(c);
    for (const ecs::ChunkView& v : query_->chunks()) {
        if (by_serial_.contains(v.chunk_serial())) continue;
        (void)chunk_at(v);
        const auto rows = v.entities();
        moved_.insert(moved_.end(), rows.begin(), rows.end());
    }
    for (const ecs::Entity e : moved_) {
        if (const std::uint32_t n = find(e); n != none) unlink_below(n);
        links_.push_back(e);  // an ancestor too: it may have got its collider back
    }
    for (const ecs::Entity e : links_) link(world, e);
    for (const ecs::Entity e : written_) if (const std::uint32_t n = find(e); n != none) touch_below(n);
    for (const std::uint64_t id : emptied_) {
        const auto b = bodies_.find(id);
        if (b == bodies_.end() || !b->second.empty()) continue;
        bodies_.erase(b);
        due_.erase(id);
        gone_.push_back(id);
    }
    emptied_.clear();
    std::sort(gone_.begin(), gone_.end());
    if (!moved_.empty()) sweep();
    return anew;
}

}  // namespace jage::physics::detail
