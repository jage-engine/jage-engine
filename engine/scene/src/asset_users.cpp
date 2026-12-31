#include "jage/scene/asset_users.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>

#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/schema/schema.hpp"

namespace jage::scene {
namespace {

std::uint64_t read_id(const std::uint8_t* at) noexcept {
    std::uint64_t id = 0;
    std::memcpy(&id, at, sizeof id);
    return id;
}

// the byte offsets of a component's AssetRef ids, its buffers apart: built once per walk, so a row costs a load per reference
struct Plan {
    struct Buffer {
        std::size_t offset = 0;
        const schema::Field* field = nullptr;
        std::vector<std::size_t> ids;  // in one element
        const schema::Type* deep = nullptr;  // an element with buffers of its own: walked field by field
    };
    const schema::Type* type = nullptr;
    std::vector<std::size_t> ids;
    std::vector<Buffer> buffers;
};

void count_fields(const schema::Type& t, const std::uint8_t* p, AssetUsers& users);

void count_buffer(const schema::Field& f, const std::uint8_t* at, AssetUsers& users) {
    if (f.buffer_size == nullptr || f.buffer_data == nullptr) return;
    const std::size_t n = f.buffer_size(at);
    if (n == 0) return;
    const auto* data = static_cast<const std::uint8_t*>(f.buffer_data(const_cast<std::uint8_t*>(at)));
    const schema::Type* nested = f.element == schema::Kind::Struct ? schema::find_type(f.type) : nullptr;
    for (std::size_t i = 0; i < n; ++i) {
        if (f.element == schema::Kind::AssetRef) users.add(read_id(data + i * f.element_size));
        else if (nested != nullptr) count_fields(*nested, data + i * f.element_size, users);
    }
}

void count_fields(const schema::Type& t, const std::uint8_t* p, AssetUsers& users) {
    for (const schema::Field& f : t.fields) {
        const std::uint8_t* at = p + f.offset;
        if (f.kind == schema::Kind::AssetRef) {
            for (std::uint32_t i = 0; i < f.count; ++i) users.add(read_id(at + static_cast<std::size_t>(i) * f.size));
        } else if (f.kind == schema::Kind::Struct) {
            if (const schema::Type* nested = schema::find_type(f.type)) for (std::uint32_t i = 0; i < f.count; ++i) count_fields(*nested, at + static_cast<std::size_t>(i) * f.size, users);
        } else if (f.kind == schema::Kind::Buffer) {
            count_buffer(f, at, users);
        }
    }
}

// false when the type holds a buffer, which a fixed offset list cannot reach
bool flatten(const schema::Type& t, std::size_t base, std::vector<std::size_t>& ids, std::vector<Plan::Buffer>* buffers, int depth) {
    if (depth > 8) return true;
    bool flat = true;
    for (const schema::Field& f : t.fields) {
        const std::size_t at = base + f.offset;
        if (f.kind == schema::Kind::AssetRef) {
            for (std::uint32_t i = 0; i < f.count; ++i) ids.push_back(at + static_cast<std::size_t>(i) * f.size);
        } else if (f.kind == schema::Kind::Struct) {
            if (const schema::Type* nested = schema::find_type(f.type)) for (std::uint32_t i = 0; i < f.count; ++i) flat = flatten(*nested, at + static_cast<std::size_t>(i) * f.size, ids, buffers, depth + 1) && flat;
        } else if (f.kind == schema::Kind::Buffer && (f.element == schema::Kind::AssetRef || f.element == schema::Kind::Struct)) {
            if (buffers == nullptr) { flat = false; continue; }
            Plan::Buffer b;
            b.offset = at;
            b.field = &f;
            if (f.element == schema::Kind::AssetRef) b.ids.push_back(0);
            else if (const schema::Type* nested = schema::find_type(f.type)) { if (!flatten(*nested, 0, b.ids, nullptr, depth + 1)) b.deep = nested; }
            if (!b.ids.empty() || b.deep != nullptr) buffers->push_back(std::move(b));
        }
    }
    return flat;
}

std::vector<Plan> plans() {
    std::vector<Plan> out;
    for (const schema::Type* t : schema::types()) {
        if (t == nullptr || !t->is_component || t->size == 0) continue;
        Plan p;
        p.type = t;
        (void)flatten(*t, 0, p.ids, &p.buffers, 0);
        if (!p.ids.empty() || !p.buffers.empty()) out.push_back(std::move(p));
    }
    return out;
}

void count_row(const Plan& plan, const std::uint8_t* row, AssetUsers& users) {
    for (const std::size_t o : plan.ids) users.add(read_id(row + o));
    for (const Plan::Buffer& b : plan.buffers) {
        const schema::Field& f = *b.field;
        if (f.buffer_size == nullptr || f.buffer_data == nullptr) continue;
        const std::uint8_t* at = row + b.offset;
        const std::size_t n = f.buffer_size(at);
        if (n == 0) continue;
        if (b.deep != nullptr) { count_buffer(f, at, users); continue; }
        const auto* data = static_cast<const std::uint8_t*>(f.buffer_data(const_cast<std::uint8_t*>(at)));
        for (std::size_t i = 0; i < n; ++i) for (const std::size_t o : b.ids) users.add(read_id(data + i * f.element_size + o));
    }
}

bool asset_text(const std::string& s) {
    if (s.size() != 16) return false;
    for (const char c : s) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
    return true;
}

void collect_json(const core::json::Value& v, std::vector<std::uint64_t>& out) {
    switch (v.type()) {
        case core::json::Type::String:
            if (asset_text(v.as_string())) if (const std::uint64_t id = std::strtoull(v.as_string().c_str(), nullptr, 16); id != 0) out.push_back(id);
            break;
        case core::json::Type::Array: for (const core::json::Value& e : v.as_array()) collect_json(e, out); break;
        case core::json::Type::Object: for (const auto& [key, e] : v.as_object()) collect_json(e, out); break;
        default: break;
    }
}

}  // namespace

AssetUsers::AssetUsers(std::vector<std::uint64_t> candidates) : ids_(std::move(candidates)) {
    std::sort(ids_.begin(), ids_.end());
    ids_.erase(std::unique(ids_.begin(), ids_.end()), ids_.end());
    if (!ids_.empty() && ids_.front() == 0) ids_.erase(ids_.begin());
    counts_.assign(ids_.size(), 0);
}

void AssetUsers::add(std::uint64_t id) noexcept {
    if (ids_.empty() || id < ids_.front() || id > ids_.back()) return;
    const auto it = std::lower_bound(ids_.begin(), ids_.end(), id);
    if (it != ids_.end() && *it == id) ++counts_[static_cast<std::size_t>(it - ids_.begin())];
}

void AssetUsers::add(std::span<const std::uint64_t> ids) noexcept {
    for (const std::uint64_t id : ids) add(id);
}

bool AssetUsers::candidate(std::uint64_t id) const noexcept { return std::binary_search(ids_.begin(), ids_.end(), id); }

void AssetUsers::clear_counts() noexcept { std::fill(counts_.begin(), counts_.end(), 0u); }

std::uint32_t AssetUsers::users(std::uint64_t id) const noexcept {
    const auto it = std::lower_bound(ids_.begin(), ids_.end(), id);
    return it != ids_.end() && *it == id ? counts_[static_cast<std::size_t>(it - ids_.begin())] : 0;
}

std::uint64_t scene_asset_id(std::string_view scene_name) noexcept {
    const std::uint64_t id = core::fnv1a64("jage-scene/" + std::string(scene_name));
    return id == 0 ? 1 : id;
}

void count_asset_users(ecs::World& world, AssetUsers& users) {
    AssetWalk walk;
    count_asset_users(world, users, walk, static_cast<std::size_t>(-1));
}

void count_asset_users(ecs::World& world, AssetUsers& users, AssetWalk& walk, std::size_t max_rows) {
    if (walk.done) return;
    if (users.empty()) { walk.done = true; return; }
    const std::vector<Plan> all = plans();
    std::uint64_t layout = 0;
    for (const Plan& p : all) layout = core::hash_combine(layout, p.type->hash);
    if (walk.calls++ == 0) {
        walk.since = world.tick();
        walk.structure = world.structure();
        walk.layout = layout;
    }
    const auto count_chunk = [&](const Plan& plan, ecs::ChunkView& v) {
        const auto* column = static_cast<const std::uint8_t*>(v.column_read(plan.type->hash));
        if (column == nullptr || v.archetype == nullptr) return;
        std::size_t stride = plan.type->size;
        for (const ecs::Archetype::Column& c : v.archetype->columns()) if (c.type == plan.type->hash) stride = c.size;
        for (std::size_t r = 0; r < v.count; ++r) count_row(plan, column + r * stride, users);
        users.rows += v.count;
    };
    const auto query = [&](const Plan& plan) {
        ecs::QueryDesc d;
        d.all = {plan.type->hash};
        d.include_disabled = true;
        return ecs::Query(world, std::move(d));
    };
    if (walk.structure != world.structure() || walk.layout != layout) {
        // the chunks and change versions the walk stood on are gone: the whole world once more, now
        users.clear_counts();
        for (const Plan& plan : all) {
            ecs::Query q = query(plan);
            for (ecs::ChunkView& v : q.chunks()) if (v.count != 0) count_chunk(plan, v);
        }
        walk.done = true;
        return;
    }
    std::size_t budget = max_rows;
    for (; walk.type < all.size(); ++walk.type, walk.visited.clear()) {
        ecs::Query q = query(all[walk.type]);
        for (ecs::ChunkView& v : q.chunks()) {
            if (v.count == 0) continue;
            const std::uint64_t serial = v.chunk_serial();
            const auto at = std::lower_bound(walk.visited.begin(), walk.visited.end(), serial);
            if (at != walk.visited.end() && *at == serial) continue;
            if (budget == 0) return;
            count_chunk(all[walk.type], v);
            walk.visited.insert(at, serial);
            budget -= std::min<std::size_t>(budget, v.count);
        }
    }
    walk.done = true;
    if (walk.calls == 1) return;
    for (const Plan& plan : all) {
        ecs::Query q = query(plan);
        for (ecs::ChunkView& v : q.chunks()) if (v.count != 0 && v.change_version(plan.type->hash) >= walk.since) count_chunk(plan, v);
    }
}

DocumentAssetIds::DocumentAssetIds(const Document& document) : document_(document), next_(document.all()) { std::reverse(next_.begin(), next_.end()); }

bool DocumentAssetIds::step() {
    if (done_) return true;
    if (!next_.empty()) {
        const Entity* e = document_.find(next_.back());
        next_.pop_back();
        if (e == nullptr) return false;
        for (const auto& [type, value] : e->components) collect_json(value, out_);
        if (e->prefab) for (const Override& o : e->prefab->overrides) collect_json(o.value, out_);
        return false;
    }
    for (const auto& [type, value] : document_.singletons()) collect_json(value, out_);
    std::sort(out_.begin(), out_.end());
    out_.erase(std::unique(out_.begin(), out_.end()), out_.end());
    return done_ = true;
}

std::vector<std::uint64_t> DocumentAssetIds::take() {
    while (!step()) {}
    return std::move(out_);
}

std::vector<std::uint64_t> document_asset_ids(const Document& document) { return DocumentAssetIds(document).take(); }

}  // namespace jage::scene
