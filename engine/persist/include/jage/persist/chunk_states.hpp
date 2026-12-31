#pragma once
#include <climits>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/core/sha256.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/persist/kv.hpp"
#include "jage/persist/records.hpp"
#include "jage/scene/origin.hpp"
#include "jage/streaming/residency.hpp"

// A streamed chunk's state across its deactivation (manual 33, "Streamed worlds"): what changed is captured as save
// records keyed by stable id before the chunk's destroy and re-applied after its next commit, both at ticks the sources decide.
namespace jage::persist {

// One object's state while no activated chunk holds it.
struct ObjectState {
    std::uint32_t owner = 0;     // the chunk that re-applies it
    bool live = false;           // it lives in another chunk's rows: its package row goes at every commit until that chunk captures it
    bool destroyed = false;      // the world destroyed it: its package row goes at every commit
    bool enabled = true;
    bool spawned = false;        // runtime-spawned (not a package row or static): destroying it erases its state without a tombstone
    bool unread = false;         // this build does not read its record: the record stays as it is stored, whatever the object does
    bool away = false;           // unread, and its entity went with its parent to another chunk's rows: its package row goes until that chunk lets it go
    EntityRecord record;         // its persistent components; empty while live or destroyed
};

struct ChunkStateCounters {
    std::uint64_t deactivations = 0, activations = 0;
    std::uint64_t checked = 0, captured = 0, reowned = 0, destroyed = 0;    // rows looked at, records made, entities handed to another chunk, tombstones
    std::uint64_t applied = 0, spawned = 0, removed = 0, promoted = 0;      // records re-applied onto rows, entities made from records, rows removed, statics made entities again
    std::int64_t capture_ns = 0, capture_ns_max = 0;                         // thread CPU of the deactivation hook: total, largest
    std::int64_t apply_ns = 0, apply_ns_max = 0;                             // of the activation hook
    std::uint64_t snapshots = 0, snapshot_chunks_max = 0;                    // snapshot calls, the most activated chunks one call took
};

class ChunkStates {
public:
    void bind(streaming::Residency& residency);
    // The residency's hooks (ChunkHooks): the hosted world calls them, then its journal.
    void activated(ecs::World& w, std::uint32_t chunk);
    void deactivating(ecs::World& w, std::uint32_t chunk);
    // An entity a chunk took after its commit (a runtime spawn, a promoted static): captured with the chunk and written in the next generation.
    void adopted(std::uint32_t chunk, ecs::Entity e, std::uint64_t stable, bool spawned = false);
    [[nodiscard]] bool tracks_entity(ecs::Entity e) const noexcept { return adopted_ids_.contains(e.id()); }
    [[nodiscard]] const ObjectState* find(std::uint64_t stable) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::size_t size() const noexcept { return objects_.size(); }
    [[nodiscard]] const ChunkStateCounters& counters() const noexcept JAGE_LIFETIMEBOUND { return counters_; }
    // The states changed since the last write as store entries chunkstate/<world>/<stable> (puts and erases); whoever stores the world
    // commits them, and read() takes them back.
    void write(std::string_view world, KvBatch& batch);
    // The activated chunks' changes as they are now, into the store beside the states (the chunks stay): a restart re-applies them.
    // `first` and `count` take a slice of the units, so a server spreads the snapshot over the ticks of its interval.
    void snapshot(ecs::World& w, std::string_view world, KvBatch& batch, std::uint32_t first = 0, std::uint32_t count = UINT32_MAX);
    [[nodiscard]] bool read(std::string_view world, const KvStore& store, std::string& error);
    // write and snapshot for a commit that may fail or never come: what they put or erase is in every later capture again
    // until stored() names this one or a later one.
    [[nodiscard]] std::uint64_t capture(ecs::World& w, std::string_view world, KvBatch& batch);
    void stored(std::uint64_t capture);
    [[nodiscard]] std::size_t pending() const noexcept { return pending_.size(); }

private:
    struct Commit {
        std::vector<std::uint8_t> enabled;                    // per row: its enable bit after the commit
        std::unordered_map<std::uint64_t, std::string> written;  // rows the commit itself wrote: their capture then
        std::vector<std::uint8_t> restored;                   // per row: a captured state was applied after the commit
    };
    struct Adopted {
        ecs::Entity entity;
        std::uint64_t stable = 0;
        bool spawned = false;
    };
    void tombstone(std::uint32_t chunk, std::uint64_t stable);
    void reown(ecs::World& w, std::uint32_t from, std::uint32_t to, ecs::Entity e, std::uint64_t stable, bool spawned);
    void handle(ecs::World& w, std::uint32_t chunk, ecs::Entity e, std::uint64_t stable, bool from_package, std::size_t row, bool spawned);
    void foreign(std::uint32_t chunk, std::uint64_t stable);
    [[nodiscard]] bool unread(std::uint64_t stable) const noexcept;
    // Applies the record of `stable` to an entity of `chunk`; false, told once, when this build does not read it: the state stays.
    [[nodiscard]] bool apply(ecs::World& w, std::uint32_t chunk, ecs::Entity e, std::uint64_t stable, ObjectState& s);
    [[nodiscard]] bool changed(const ecs::World& w, std::uint32_t chunk, ecs::Entity e, std::uint64_t stable, std::size_t row) const;
    static void put(std::string_view world, std::uint64_t stable, const ObjectState& s, KvBatch& batch);
    void size_for(std::uint32_t chunk);
    streaming::Residency* residency_ = nullptr;
    scene::GridFrame grid_;
    std::uint32_t kept_places_ = 0;                            // of the chunk being activated: MigrationReport::kept_place
    std::unordered_map<std::uint64_t, ObjectState> objects_;
    std::vector<std::vector<std::uint64_t>> foreign_;          // per chunk: its states that are no row of its package
    std::vector<Commit> commits_;                              // per activated chunk
    std::vector<std::vector<Adopted>> adopted_;
    std::unordered_set<std::uint64_t> adopted_ids_;            // live entity ids currently held in adopted_
    std::vector<std::vector<std::uint64_t>> snapshots_;        // per activated chunk: the stable ids its last snapshot stored, ascending
    std::unordered_set<std::uint64_t> dirty_;
    std::map<std::uint64_t, std::uint64_t> pending_;  // a stable id a capture put or erased, and the last capture that did
    std::uint64_t captures_ = 0;
    ChunkStateCounters counters_;
};

// SHA-256 over every entity with a stable id, in stable id order: the id, its enable bit and its persistent components as a save
// record holds them. ecs::world_hash also covers entity slots, archetype chunks and change versions, which an unload changes.
[[nodiscard]] core::Sha256 stable_state_hash(ecs::World& w);

}  // namespace jage::persist
