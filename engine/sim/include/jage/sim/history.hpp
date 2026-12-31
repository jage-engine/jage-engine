#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"

namespace jage::sim {

// Per-step copies of chosen components or opaque bytes of chosen entities, keyed by a step or a tick (manual 17): the transforms lag
// compensation rewinds to and the states a networked client predicted (manual 27).
class HistoryRing {
public:
    explicit HistoryRing(std::uint32_t capacity = 64);
    // A component type every record copies; false for an unknown type, one with buffers, or a type tracked already.
    bool track(ecs::TypeId type);
    [[nodiscard]] std::span<const ecs::TypeId> tracked() const noexcept JAGE_LIFETIMEBOUND { return types_; }
    // Opens the record of `key`; the oldest goes when the ring is full, and records at or above `key` are discarded first.
    void begin(std::uint64_t key);
    // Copies the tracked components `e` has into the open record; an entity recorded twice keeps its last copy.
    void record(const ecs::World& w, ecs::Entity e);
    // Every entity the query matches: the disabled rows only when the query includes them.
    void record(ecs::Query& q);
    // Opaque bytes for `e` in the open record (read back with find_bytes).
    void record_bytes(ecs::Entity e, std::span<const std::uint8_t> bytes);
    [[nodiscard]] std::span<const std::uint8_t> find_bytes(std::uint64_t key, ecs::Entity e) const noexcept JAGE_LIFETIMEBOUND;
    // The copy of `type` that `e` had at `key`, null when the record, the entity or the component is missing.
    [[nodiscard]] const void* find(std::uint64_t key, ecs::Entity e, ecs::TypeId type) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] void* find(std::uint64_t key, ecs::Entity e, ecs::TypeId type) noexcept JAGE_LIFETIMEBOUND;  // to re-base a copy in place
    [[nodiscard]] bool has(std::uint64_t key) const noexcept { return slot_of(key) != nullptr; }
    [[nodiscard]] std::uint64_t oldest() const noexcept;  // 0 when empty
    [[nodiscard]] std::uint64_t newest() const noexcept { return count_ == 0 ? 0 : newest_; }
    [[nodiscard]] std::uint32_t capacity() const noexcept { return static_cast<std::uint32_t>(slots_.size()); }
    [[nodiscard]] std::span<const ecs::Entity> entities(std::uint64_t key) const noexcept JAGE_LIFETIMEBOUND;
    void clear() noexcept;
    [[nodiscard]] std::size_t bytes() const noexcept;

private:
    struct Slot {
        std::uint64_t key = 0;
        bool valid = false;
        std::vector<ecs::Entity> entities;
        std::vector<std::uint32_t> starts, sizes;  // per entity: its row in `rows`
        std::vector<std::uint8_t> rows;          // a tracked row: a presence mask (u32) and one cell per tracked type; else opaque bytes
        mutable std::vector<std::uint32_t> sorted;  // entity order by id, built on the first lookup
        mutable bool dirty = false;
    };
    [[nodiscard]] const Slot* slot_of(std::uint64_t key) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::uint8_t* row(Slot& s JAGE_LIFETIMEBOUND, ecs::Entity e, std::uint32_t size);
    [[nodiscard]] std::size_t index_of(const Slot& s, ecs::Entity e) const noexcept;
    std::vector<Slot> slots_;
    std::vector<ecs::TypeId> types_;
    std::vector<std::uint32_t> sizes_, offsets_;
    std::uint32_t stride_ = 4;
    std::uint32_t count_ = 0, head_ = 0;  // records held; head_ is the slot of the newest
    std::uint64_t newest_ = 0;
};

}  // namespace jage::sim
