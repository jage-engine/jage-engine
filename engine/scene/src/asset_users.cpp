#include "jage/scene/asset_users.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/schema/schema.hpp"

namespace jage::scene {
namespace {

using Ids = std::vector<std::uint64_t>;

std::uint64_t read_id(const std::uint8_t* at) noexcept {
    std::uint64_t id = 0;
    std::memcpy(&id, at, sizeof id);
    return id;
}

// the byte offsets of a component's AssetRef ids, its buffers apart: built once per registration, so a row costs a load per reference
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

void read_fields(const schema::Type& t, const std::uint8_t* p, Ids& out);

void read_buffer(const schema::Field& f, const std::uint8_t* at, Ids& out) {
    if (f.buffer_size == nullptr || f.buffer_data == nullptr) return;
    const std::size_t n = f.buffer_size(at);
    if (n == 0) return;
    const auto* data = static_cast<const std::uint8_t*>(f.buffer_data(const_cast<std::uint8_t*>(at)));
    const schema::Type* nested = f.element == schema::Kind::Struct ? schema::find_type(f.type) : nullptr;
    for (std::size_t i = 0; i < n; ++i) {
        if (f.element == schema::Kind::AssetRef) out.push_back(read_id(data + i * f.element_size));
        else if (nested != nullptr) read_fields(*nested, data + i * f.element_size, out);
    }
}

void read_fields(const schema::Type& t, const std::uint8_t* p, Ids& out) {
    for (const schema::Field& f : t.fields) {
        const std::uint8_t* at = p + f.offset;
        if (f.kind == schema::Kind::AssetRef) {
            for (std::uint32_t i = 0; i < f.count; ++i) out.push_back(read_id(at + static_cast<std::size_t>(i) * f.size));
        } else if (f.kind == schema::Kind::Struct) {
            if (const schema::Type* nested = schema::find_type(f.type)) for (std::uint32_t i = 0; i < f.count; ++i) read_fields(*nested, at + static_cast<std::size_t>(i) * f.size, out);
        } else if (f.kind == schema::Kind::Buffer) {
            read_buffer(f, at, out);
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

void read_row(const Plan& plan, const std::uint8_t* row, Ids& out) {
    for (const std::size_t o : plan.ids) out.push_back(read_id(row + o));
    for (const Plan::Buffer& b : plan.buffers) {
        const schema::Field& f = *b.field;
        if (f.buffer_size == nullptr || f.buffer_data == nullptr) continue;
        const std::uint8_t* at = row + b.offset;
        const std::size_t n = f.buffer_size(at);
        if (n == 0) continue;
        if (b.deep != nullptr) { read_buffer(f, at, out); continue; }
        const auto* data = static_cast<const std::uint8_t*>(f.buffer_data(const_cast<std::uint8_t*>(at)));
        for (std::size_t i = 0; i < n; ++i) for (const std::size_t o : b.ids) out.push_back(read_id(data + i * f.element_size + o));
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

// What a world's entities name: the ids of each chunk as last read, and how often each asset is among them.
class Census {
public:
    std::mutex mutex;
    // Reads every chunk that changed since it was read.
    std::uint64_t count(ecs::World& world) { return look(world, false); }
    // Reads the chunks rows came to or left and those a count read in the tick they were written in, once nothing writes them.
    std::uint64_t note(ecs::World& world) { return look(world, true); }
    [[nodiscard]] std::uint32_t users(std::uint64_t id) const noexcept {
        const auto it = users_.find(id);
        return it == users_.end() ? 0 : it->second;
    }
private:
    struct Chunk {
        std::uint64_t serial = 0, moved = 0, written = 0;  // its stamps when it was read, the write stamps of its columns summed
        bool open = false;                                 // written in the tick it was looked at: a pointer to it may still write
        std::uint32_t since = 0;                           // that tick
        Ids ids;                                           // row by row
    };
    struct Table {  // an archetype with columns that name assets
        ecs::Archetype* archetype = nullptr;
        std::vector<std::size_t> plans;
        std::uint64_t row_change = ~std::uint64_t{0};
        bool again = false;  // for the next note, whether rows change or not: a chunk is open
        std::vector<Chunk> chunks;
    };
    struct Column { const Plan* plan; const std::uint8_t* rows; std::size_t stride; };
    std::uint64_t look(ecs::World& world, bool noting);
    void read(const Table& table, const ecs::ChunkView& view);  // the ids of a chunk into now_
    void take(Chunk& chunk);                                    // the chunk names what now_ holds
    std::uint64_t structure_ = 0, registration_ = ~std::uint64_t{0}, row_changes_ = 0;
    std::size_t archetypes_ = 0;  // of the world's, looked through for tables_
    bool again_ = false;          // a table's
    std::vector<Plan> plans_;
    std::vector<Table> tables_;
    std::unordered_map<std::uint64_t, std::uint32_t> users_;
    std::vector<Column> columns_;
    Ids now_;
};

void Census::read(const Table& table, const ecs::ChunkView& view) {
    columns_.clear();
    for (const std::size_t p : table.plans) {
        const ecs::TypeId type = plans_[p].type->hash;
        const auto column = static_cast<std::size_t>(table.archetype->column_index(type));
        columns_.push_back({&plans_[p], static_cast<const std::uint8_t*>(view.column_read(type)), table.archetype->columns()[column].size});
    }
    for (std::uint32_t r = 0; r < view.count; ++r) for (const Column& c : columns_) read_row(*c.plan, c.rows + r * c.stride, now_);
}

void Census::take(Chunk& chunk) {
    const std::size_t both = std::min(chunk.ids.size(), now_.size());
    const auto add = [&](std::uint64_t id) { if (id != 0) ++users_[id]; };
    const auto remove = [&](std::uint64_t id) {
        if (id == 0) return;
        if (const auto it = users_.find(id); --it->second == 0) users_.erase(it);
    };
    for (std::size_t i = 0; i < both; ++i) if (chunk.ids[i] != now_[i]) { add(now_[i]); remove(chunk.ids[i]); }
    for (std::size_t i = both; i < now_.size(); ++i) add(now_[i]);
    for (std::size_t i = both; i < chunk.ids.size(); ++i) remove(chunk.ids[i]);
    chunk.ids = now_;
}

std::uint64_t Census::look(ecs::World& world, bool noting) {
    const std::uint64_t registration = schema::registration_revision();
    if (registration_ != registration || structure_ != world.structure()) {
        if (registration_ != registration) plans_ = plans();
        registration_ = registration;
        structure_ = world.structure();
        archetypes_ = 0;
        tables_.clear();
        users_.clear();
    } else if (noting && !again_ && row_changes_ == world.row_changes()) {
        return 0;
    }
    row_changes_ = world.row_changes();
    for (const auto all = world.archetypes(); archetypes_ < all.size(); ++archetypes_) {
        Table table;
        table.archetype = all[archetypes_].get();
        for (std::size_t p = 0; p < plans_.size(); ++p) if (table.archetype->has(plans_[p].type->hash)) table.plans.push_back(p);
        if (!table.plans.empty()) tables_.push_back(std::move(table));
    }
    std::uint64_t rows = 0;
    again_ = false;
    for (Table& table : tables_) {
        if (noting && !table.again && table.row_change == table.archetype->row_change()) continue;
        table.row_change = table.archetype->row_change();
        table.again = false;
        const std::uint32_t chunks = table.archetype->chunk_count();
        now_.clear();
        for (std::size_t c = chunks; c < table.chunks.size(); ++c) take(table.chunks[c]);
        table.chunks.resize(chunks);
        for (std::uint32_t c = 0; c < chunks; ++c) {
            Chunk& chunk = table.chunks[c];
            const ecs::ChunkView view{table.archetype, c, table.archetype->chunk_rows(c), nullptr, true};
            const std::uint64_t serial = view.chunk_serial(), moved = view.enabled_stamp();
            const bool rows_stayed = chunk.serial == serial && chunk.moved == moved;
            if (noting && rows_stayed && !chunk.open) continue;
            std::uint64_t written = 0;
            bool open = false;
            for (const std::size_t p : table.plans) {
                written += view.write_stamp(plans_[p].type->hash);
                open = open || view.change_version(plans_[p].type->hash) >= world.tick();
            }
            if (noting && open) {
                // the next tick reads it; one written in that tick as well is left to the counts
                if (!std::exchange(chunk.open, true)) chunk.since = world.tick();
                table.again = table.again || chunk.since == world.tick();
                continue;
            }
            if (rows_stayed && chunk.written == written && !chunk.open) continue;
            now_.clear();
            read(table, view);
            take(chunk);
            chunk.serial = serial;
            chunk.moved = moved;
            chunk.written = written;
            chunk.open = open;
            chunk.since = world.tick();
            table.again = table.again || open;
            rows += view.count * table.plans.size();
        }
        again_ = again_ || table.again;
    }
    return rows;
}

struct Kept {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, std::unique_ptr<Census>> worlds;  // by World::id
};
Kept& kept() {
    static auto* const all = new Kept();
    return *all;
}
Census& census(const ecs::World& world) {
    const std::lock_guard lock(kept().mutex);
    std::unique_ptr<Census>& c = kept().worlds[world.id()];
    if (c == nullptr) c = std::make_unique<Census>();
    return *c;
}
void forget(ecs::World& world) {
    const std::lock_guard lock(kept().mutex);
    kept().worlds.erase(world.id());
}
[[maybe_unused]] const bool g_worlds_leave = [] { ecs::on_world_destroy(&forget); return true; }();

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

std::uint32_t AssetUsers::users(std::uint64_t id) const noexcept {
    const auto it = std::lower_bound(ids_.begin(), ids_.end(), id);
    return it != ids_.end() && *it == id ? counts_[static_cast<std::size_t>(it - ids_.begin())] : 0;
}

std::uint64_t scene_asset_id(std::string_view scene_name) noexcept {
    const std::uint64_t id = core::fnv1a64("jage-scene/" + std::string(scene_name));
    return id == 0 ? 1 : id;
}

void count_asset_users(ecs::World& world, AssetUsers& users) {
    if (users.empty()) return;
    Census& c = census(world);
    const std::lock_guard lock(c.mutex);
    users.rows += c.count(world);
    users.add_each([&](std::uint64_t id) { return c.users(id); });
}

std::uint64_t note_asset_users(ecs::World& world) {
    JAGE_PROFILE_ZONE("scene.note-asset-users", "scene");
    Census& c = census(world);
    const std::lock_guard lock(c.mutex);
    return c.note(world);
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
