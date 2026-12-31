// The history ring: per-step copies of tracked components.
#include "jage/sim/history.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

namespace jage::sim {

HistoryRing::HistoryRing(std::uint32_t capacity) : slots_(capacity == 0 ? 1 : capacity) {}

bool HistoryRing::track(ecs::TypeId type) {
    const schema::Type* t = schema::find_type(type);
    if (t == nullptr || !t->trivial || std::find(types_.begin(), types_.end(), type) != types_.end() || types_.size() >= 32) return false;
    clear();
    types_.push_back(type);
    const std::uint32_t align = t->align < 4 ? 4 : t->align;
    stride_ = (stride_ + align - 1) / align * align;
    offsets_.push_back(stride_);
    sizes_.push_back(t->size);
    stride_ += t->size;
    stride_ = (stride_ + 7) / 8 * 8;
    return true;
}

void HistoryRing::clear() noexcept {
    for (Slot& s : slots_) {
        s.valid = false;
        s.entities.clear();
        s.starts.clear();
        s.sizes.clear();
        s.rows.clear();
        s.sorted.clear();
        s.dirty = false;
    }
    count_ = 0;
    head_ = 0;
    newest_ = 0;
}

void HistoryRing::begin(std::uint64_t key) {
    // records at or above the key belong to a timeline that is being replaced
    while (count_ != 0 && newest_ >= key) {
        slots_[head_].valid = false;
        --count_;
        head_ = (head_ + static_cast<std::uint32_t>(slots_.size()) - 1) % static_cast<std::uint32_t>(slots_.size());
        newest_ = count_ == 0 ? 0 : slots_[head_].key;
    }
    head_ = count_ == 0 ? 0 : (head_ + 1) % static_cast<std::uint32_t>(slots_.size());
    if (count_ < slots_.size()) ++count_;
    Slot& s = slots_[head_];
    s.key = key;
    s.valid = true;
    s.entities.clear();
    s.starts.clear();
    s.sizes.clear();
    s.rows.clear();
    s.sorted.clear();
    s.dirty = false;
    newest_ = key;
}

std::uint64_t HistoryRing::oldest() const noexcept {
    if (count_ == 0) return 0;
    const auto n = static_cast<std::uint32_t>(slots_.size());
    return slots_[(head_ + n + 1 - count_) % n].key;
}

const HistoryRing::Slot* HistoryRing::slot_of(std::uint64_t key) const noexcept JAGE_LIFETIMEBOUND {
    if (count_ == 0 || key > newest_) return nullptr;
    const std::uint64_t back = newest_ - key;
    if (back >= count_) return nullptr;
    const auto n = static_cast<std::uint32_t>(slots_.size());
    const Slot& s = slots_[(head_ + n - static_cast<std::uint32_t>(back % n)) % n];
    // keys are usually consecutive; a gap falls back to a scan
    if (s.valid && s.key == key) return &s;
    for (const Slot& o : slots_)
        if (o.valid && o.key == key) return &o;
    return nullptr;
}

std::uint8_t* HistoryRing::row(Slot& s JAGE_LIFETIMEBOUND, ecs::Entity e, std::uint32_t size) {
    // rows start on 16 bytes, so tracked cells keep their alignment in the arena
    const std::size_t start = (s.rows.size() + 15) / 16 * 16;
    s.entities.push_back(e);
    s.starts.push_back(static_cast<std::uint32_t>(start));
    s.sizes.push_back(size);
    s.rows.resize(start + size);
    s.dirty = true;
    std::uint8_t* r = s.rows.data() + start;
    std::memset(r, 0, size < 4 ? size : 4);
    return r;
}

void HistoryRing::record_bytes(ecs::Entity e, std::span<const std::uint8_t> bytes) {
    if (count_ == 0) return;
    std::uint8_t* r = row(slots_[head_], e, static_cast<std::uint32_t>(bytes.size()));
    if (!bytes.empty()) std::memcpy(r, bytes.data(), bytes.size());
}

std::span<const std::uint8_t> HistoryRing::find_bytes(std::uint64_t key, ecs::Entity e) const noexcept JAGE_LIFETIMEBOUND {
    const Slot* s = slot_of(key);
    if (s == nullptr) return {};
    const std::size_t i = index_of(*s, e);
    if (i >= s->entities.size()) return {};
    return {s->rows.data() + s->starts[i], s->sizes[i]};
}

void HistoryRing::record(const ecs::World& w, ecs::Entity e) {
    if (count_ == 0 || !w.alive(e)) return;
    Slot& s = slots_[head_];
    std::uint8_t* r = row(s, e, stride_);
    std::uint32_t mask = 0;
    for (std::size_t i = 0; i < types_.size(); ++i) {
        const void* p = w.get_read(e, types_[i]);
        if (p == nullptr) continue;
        std::memcpy(r + offsets_[i], p, sizes_[i]);
        mask |= 1u << i;
    }
    std::memcpy(r, &mask, 4);
}

void HistoryRing::record(ecs::Query& q) {
    if (count_ == 0) return;
    Slot& s = slots_[head_];
    std::vector<const std::uint8_t*> columns(types_.size());
    const bool include_disabled = q.desc().include_disabled;
    q.each_chunk([&](ecs::ChunkView& v) {
        std::uint32_t mask = 0;
        for (std::size_t i = 0; i < types_.size(); ++i) {
            columns[i] = static_cast<const std::uint8_t*>(v.column_read(types_[i]));
            if (columns[i] != nullptr) mask |= 1u << i;
        }
        const std::span<const ecs::Entity> ents = v.entities();
        for (std::uint32_t row_index = 0; row_index < v.count; ++row_index) {
            if (!include_disabled && !v.enabled(row_index)) continue;
            std::uint8_t* r = row(s, ents[row_index], stride_);
            std::memcpy(r, &mask, 4);
            for (std::size_t i = 0; i < types_.size(); ++i)
                if (columns[i] != nullptr) std::memcpy(r + offsets_[i], columns[i] + static_cast<std::size_t>(row_index) * sizes_[i], sizes_[i]);
        }
    });
}

std::size_t HistoryRing::index_of(const Slot& s, ecs::Entity e) const noexcept {
    if (s.dirty) {
        s.sorted.resize(s.entities.size());
        for (std::uint32_t i = 0; i < s.sorted.size(); ++i) s.sorted[i] = i;
        // equal ids keep their recording order, so the last copy of an entity is found
        std::stable_sort(s.sorted.begin(), s.sorted.end(), [&](std::uint32_t a, std::uint32_t b) { return s.entities[a].id() < s.entities[b].id(); });
        s.dirty = false;
    }
    const std::uint64_t id = e.id();
    auto it = std::upper_bound(s.sorted.begin(), s.sorted.end(), id, [&](std::uint64_t v, std::uint32_t i) { return v < s.entities[i].id(); });
    if (it == s.sorted.begin() || s.entities[*(it - 1)].id() != id) return s.entities.size();
    return *(it - 1);
}

void* HistoryRing::find(std::uint64_t key, ecs::Entity e, ecs::TypeId type) noexcept JAGE_LIFETIMEBOUND {
    return const_cast<void*>(std::as_const(*this).find(key, e, type));
}

const void* HistoryRing::find(std::uint64_t key, ecs::Entity e, ecs::TypeId type) const noexcept JAGE_LIFETIMEBOUND {
    const Slot* s = slot_of(key);
    if (s == nullptr) return nullptr;
    const auto t = std::find(types_.begin(), types_.end(), type);
    if (t == types_.end()) return nullptr;
    const std::size_t i = index_of(*s, e);
    if (i >= s->entities.size()) return nullptr;
    if (s->sizes[i] != stride_) return nullptr;
    const std::uint8_t* r = s->rows.data() + s->starts[i];
    std::uint32_t mask = 0;
    std::memcpy(&mask, r, 4);
    const auto ti = static_cast<std::size_t>(t - types_.begin());
    return (mask >> ti & 1u) != 0 ? r + offsets_[ti] : nullptr;
}

std::span<const ecs::Entity> HistoryRing::entities(std::uint64_t key) const noexcept JAGE_LIFETIMEBOUND {
    const Slot* s = slot_of(key);
    return s != nullptr ? std::span<const ecs::Entity>(s->entities) : std::span<const ecs::Entity>();
}

std::size_t HistoryRing::bytes() const noexcept {
    std::size_t n = 0;
    for (const Slot& s : slots_) n += s.rows.capacity() + s.entities.capacity() * sizeof(ecs::Entity) + (s.sorted.capacity() + s.starts.capacity() + s.sizes.capacity()) * 4;
    return n;
}

}  // namespace jage::sim
