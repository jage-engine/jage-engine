// The ABI table (abi.h, manual chapter 22).
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <span>
#include <tuple>
#include <type_traits>
#include <vector>
#include <mutex>
#include <random>
#include <set>
#include <chrono>
#include <condition_variable>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "jage/core/content_hash.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/recent_lines.hpp"
#include "jage/core/step_depth.hpp"
#include "jage/core/version.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/library.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/scripting/managed_call.hpp"
#include "jage/scripting/project_assets.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/scripting/unit_load.hpp"
#include "jage/scripting/text_output.hpp"

namespace jage::scripting::detail {
bool is_runtime_system(std::string_view name) noexcept {
    return name == "Jage.Scenes.Step" || name == "Jage.Scenes.Frame" || name == "Jage.Capture.Frame" || name == "Jage.Annotations.Frame";
}
std::mutex& runtime_declared_mutex() {
    static auto* m = new std::mutex();
    return *m;
}
std::unordered_map<std::string_view, std::uint32_t>& runtime_declared_counts() {
    static auto* c = new std::unordered_map<std::string_view, std::uint32_t>();
    return *c;
}
void runtime_declare_add(std::string_view name) {
    const std::lock_guard lock(runtime_declared_mutex());
    ++runtime_declared_counts()[name];
}
void runtime_undeclare_one(std::string_view name, std::string_view module) {
    bool drop = false;
    {
        const std::lock_guard lock(runtime_declared_mutex());
        auto& counts = runtime_declared_counts();
        if (const auto it = counts.find(name); it != counts.end() && it->second > 0) {
            if (--it->second == 0) { counts.erase(it); drop = true; }
        }
    }
    if (drop) schema::undeclare_system(name, module);
}
}  // namespace jage::scripting::detail

struct JageSim {
    struct System {
        JageSim* owner = nullptr;
        std::string_view name;
        JageEachFn each = nullptr;
        JageMainFn main = nullptr;
        void* user = nullptr;
        std::unique_ptr<jage::ecs::Query> query;
        jage::sim::SystemId id = jage::sim::kNoSystem;
        std::uint32_t unit = 0;
        std::atomic<std::int64_t> frame_bytes{0};
        std::atomic<std::int64_t> total_bytes{0};
        std::atomic<std::uint64_t> calls{0};
    };
    struct Declared {
        std::uint32_t unit = 0;
        std::string_view name, module;
    };
    ~JageSim() {
        // release owned simulation first so its on_remove hooks run while systems is still alive
        owned.reset();
        if (sim != nullptr && !systems.empty()) {
            std::vector<jage::sim::SystemId> ids;
            ids.reserve(systems.size());
            for (const auto& [id, sys] : systems) ids.push_back(id);
            for (const jage::sim::SystemId id : ids) (void)sim->remove(id);
        }
        for (const Declared& d : declared) {
            if (d.unit == 0 && jage::scripting::detail::is_runtime_system(d.name)) jage::scripting::detail::runtime_undeclare_one(d.name, d.module);
            else jage::schema::undeclare_system(d.name, d.module);
        }
    }
    jage::sim::Simulation* sim = nullptr;
    std::unique_ptr<jage::sim::Simulation> owned;
    std::map<jage::sim::SystemId, std::unique_ptr<System>> systems;  // scheduled ones only: a removed system is freed
    std::vector<Declared> declared;                                  // the registry entries of those systems (system_declare)
};

// JageQuery* is an opaque generational handle (the 1-based slot in the low bits, the generation above it); never dereferenced.
struct JageQuery {};

namespace jage::scripting {
void fill_java(JageApi& table);  // abi_java.cpp
void fill_speech_rows(JageApi& t);  // abi_speech.cpp
void fill_share_rows(JageApi& t);   // abi_share.cpp
void fill_haptics_rows(JageApi& t);  // abi_haptics.cpp
void fill_process_rows(JageApi& t);  // abi_process.cpp
void fill_text_format_rows(JageApi& t);  // abi_text_format.cpp
namespace {

static_assert(sizeof(JageTick) == sizeof(sim::Tick) && offsetof(JageTick, dt) == offsetof(sim::Tick, dt) &&
              offsetof(JageTick, alpha) == offsetof(sim::Tick, alpha) && offsetof(JageTick, elapsed) == offsetof(sim::Tick, elapsed), "JageTick mirrors sim::Tick");
static_assert(sizeof(ecs::Entity) == sizeof(std::uint64_t) && sizeof(schema::EntityRef) == sizeof(std::uint64_t), "entity ids are 64-bit");

constinit thread_local std::uint32_t t_unit = 0;
constinit thread_local std::string_view t_unit_name;
constinit thread_local std::uint64_t t_migration_owner = 0;

struct Names {
    static constexpr std::size_t kMax = 1u << 16;
    std::mutex mutex;
    std::deque<std::string> texts;
    std::unordered_map<std::string_view, std::uint32_t> ids;
    std::array<std::string_view, kMax> views{};
    std::atomic<std::uint32_t> count{1};  // 0 is the empty name
};
Names& names() {
    static Names* n = new Names();
    return *n;
}

std::atomic<JageControlFn> g_control{nullptr};
std::atomic<bool> g_frame_start_pending{false};
std::atomic<std::uint64_t> g_last_device_epoch{0};
std::atomic<std::uint64_t> g_frame_start_dispatches{0};
// immortal, as the entropy's: a game thread may still call at the process's exit
std::mutex& gc_mutex() {
    static auto* m = new std::mutex();
    return *m;
}
GcTotals g_gc;

ecs::World& W(JageWorld* w) { return world_of(w); }
ecs::Entity E(std::uint64_t id) { return ecs::Entity::from_id(id); }
ecs::Entity (*g_prefab_resolver)(JageWorld*, std::uint32_t) = nullptr;
void (*g_project_binder)(std::string_view) = nullptr;
assets::Database* (*g_project_assets)() = nullptr;
// an entity of a world, a prefab handle resolved to that world's template
ecs::Entity E(JageWorld* w, std::uint64_t id) {
    const ecs::Entity e = ecs::Entity::from_id(id);
    if (e.index != kPrefabIndex || e.generation == 0) return e;
    return g_prefab_resolver != nullptr ? g_prefab_resolver(w, e.generation) : ecs::kNullEntity;
}
ecs::ChunkView& C(JageChunk* c) { return *reinterpret_cast<ecs::ChunkView*>(c); }

std::size_t hash_handle_ptr(std::uintptr_t p) noexcept {
    std::uint64_t x = static_cast<std::uint64_t>(p);
    x ^= x >> 33;
    x *= 0xFF51AFD7ED558CCDULL;
    x ^= x >> 33;
    return static_cast<std::size_t>(x);
}

struct QueryRegistry {
    static constexpr std::size_t kFastSlots = 4096;
    static constexpr unsigned kSlotBits = sizeof(std::uintptr_t) == 8 ? 24 : 14;
    static constexpr std::uint32_t kSlotMask = (1u << kSlotBits) - 1u;
    static constexpr std::uint64_t kMaxGen = (1ULL << (sizeof(std::uintptr_t) * 8 - kSlotBits)) - 1ULL;

    enum class State : std::uint8_t { Destroyed = 0, Live = 1, Orphaned = 2 };
    struct Slot {
        std::unique_ptr<ecs::Query> query;
        std::uint64_t generation = 0;
        std::uint64_t world_id = 0;
        const std::atomic<std::uint64_t>* live_slot = nullptr;
        State state = State::Destroyed;
    };

    std::mutex mutex;
    std::atomic<std::uint64_t> seq{0};
    std::array<std::atomic<std::uint64_t>, kFastSlots> fast_gen{};
    std::array<std::atomic<ecs::Query*>, kFastSlots> fast_query{};
    std::array<std::atomic<std::uint64_t>, kFastSlots> fast_world_id{};
    std::array<std::atomic<const std::atomic<std::uint64_t>*>, kFastSlots> fast_world_slot{};
    std::vector<Slot> slots;
    std::deque<std::uint32_t> free_slots;
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> by_world;
    std::size_t live_queries = 0;

    static JageQuery* encode(std::uint32_t slot_index, std::uint64_t gen) noexcept {
        return reinterpret_cast<JageQuery*>(static_cast<std::uintptr_t>((gen << kSlotBits) | (slot_index + 1u)));
    }
    static bool decode(JageQuery* q, std::uint32_t& slot_index, std::uint64_t& gen) noexcept {
        const std::uintptr_t raw = reinterpret_cast<std::uintptr_t>(q);
        const std::uint32_t s1 = static_cast<std::uint32_t>(raw & kSlotMask);
        gen = static_cast<std::uint64_t>(raw >> kSlotBits);
        if (s1 == 0 || gen == 0) return false;
        slot_index = s1 - 1u;
        return true;
    }

    // a slot that has used up its generations is not handed out again, so no old handle names a later query
    void give_back_locked(std::uint32_t idx) {
        if (slots[idx].generation < kMaxGen) free_slots.push_back(idx);
    }

    void seq_begin_write() noexcept {
        seq.store(seq.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
    }
    void seq_end_write() noexcept {
        seq.store(seq.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }
    void set_fast_locked(std::uint32_t idx, std::uint64_t gen, ecs::Query* eq, std::uint64_t wid,
                         const std::atomic<std::uint64_t>* wslot) noexcept {
        if (idx >= kFastSlots) return;
        fast_gen[idx].store(gen, std::memory_order_relaxed);
        fast_query[idx].store(eq, std::memory_order_relaxed);
        fast_world_id[idx].store(wid, std::memory_order_relaxed);
        fast_world_slot[idx].store(wslot, std::memory_order_relaxed);
    }
    void clear_fast_locked(std::uint32_t idx) noexcept {
        if (idx >= kFastSlots) return;
        fast_gen[idx].store(0, std::memory_order_relaxed);
        fast_query[idx].store(nullptr, std::memory_order_relaxed);
        fast_world_id[idx].store(0, std::memory_order_relaxed);
        fast_world_slot[idx].store(nullptr, std::memory_order_relaxed);
    }

    ecs::Query* lookup_fast(JageQuery* q) noexcept {
        std::uint32_t idx = 0;
        std::uint64_t gen = 0;
        if (!decode(q, idx, gen)) return nullptr;
        if (idx < kFastSlots) {
            for (int tries = 0; tries < 8; ++tries) {
                const std::uint64_t s1 = seq.load(std::memory_order_acquire);
                if ((s1 & 1u) != 0) continue;
                ecs::Query* eq = nullptr;
                if (fast_gen[idx].load(std::memory_order_relaxed) == gen) {
                    const std::uint64_t wid = fast_world_id[idx].load(std::memory_order_relaxed);
                    const std::atomic<std::uint64_t>* sl = fast_world_slot[idx].load(std::memory_order_relaxed);
                    if (sl != nullptr && wid != 0 && sl->load(std::memory_order_relaxed) == wid) {
                        eq = fast_query[idx].load(std::memory_order_relaxed);
                    }
                }
                std::atomic_thread_fence(std::memory_order_acquire);
                if (seq.load(std::memory_order_acquire) == s1) return eq;
            }
        }
        std::lock_guard lock(mutex);
        if (idx >= slots.size()) return nullptr;
        const Slot& s = slots[idx];
        if (s.generation != gen || s.state != State::Live || s.query == nullptr || s.live_slot == nullptr) return nullptr;
        return s.live_slot->load(std::memory_order_acquire) == s.world_id ? s.query.get() : nullptr;
    }
};
QueryRegistry& query_registry() {
    static auto* r = new QueryRegistry();
    return *r;
}
JageQuery* register_query(ecs::World& w, ecs::QueryDesc desc) {
    std::uint64_t id = 0;
    const std::atomic<std::uint64_t>* slot = ecs::world_live_slot(&w, &id);
    if (slot == nullptr || id == 0) return nullptr;
    auto query = std::make_unique<ecs::Query>(w, std::move(desc));
    QueryRegistry& r = query_registry();
    std::lock_guard lock(r.mutex);
    std::uint32_t idx = 0;
    if (!r.free_slots.empty()) {
        idx = r.free_slots.front();
        r.free_slots.pop_front();
        QueryRegistry::Slot& s = r.slots[idx];
        ++s.generation;
    } else {
        if (r.slots.size() >= QueryRegistry::kSlotMask) return nullptr;
        idx = static_cast<std::uint32_t>(r.slots.size());
        r.slots.emplace_back();
        r.slots[idx].generation = 1ULL;
    }
    QueryRegistry::Slot& s = r.slots[idx];
    s.query = std::move(query);
    s.world_id = id;
    s.live_slot = slot;
    s.state = QueryRegistry::State::Live;
    ++r.live_queries;
    r.by_world[id].push_back(idx);
    r.seq_begin_write();
    r.set_fast_locked(idx, s.generation, s.query.get(), id, slot);
    r.seq_end_write();
    return QueryRegistry::encode(idx, s.generation);
}
ecs::Query* live_query(JageQuery* q, std::string_view entry) {
    if (q == nullptr) {
        core::emit(core::Severity::Error, "scripting", std::string(entry) + ": null query handle");
        return nullptr;
    }
    QueryRegistry& r = query_registry();
    if (ecs::Query* eq = r.lookup_fast(q)) return eq;
    const char* reason = "the query was destroyed";
    std::uint32_t idx = 0;
    std::uint64_t gen = 0;
    if (QueryRegistry::decode(q, idx, gen)) {
        std::lock_guard lock(r.mutex);
        if (idx < r.slots.size()) {
            const QueryRegistry::Slot& s = r.slots[idx];
            if (s.generation == gen) {
                if (s.state == QueryRegistry::State::Orphaned ||
                    (s.state == QueryRegistry::State::Live && (s.live_slot == nullptr || s.live_slot->load(std::memory_order_acquire) != s.world_id))) {
                    reason = "the world was destroyed";
                }
            } else if (gen < s.generation) {
                reason = "the query or its world was destroyed";
            }
        }
    }
    core::emit(core::Severity::Error, "scripting", std::string(entry) + ": " + reason);
    return nullptr;
}
void queries_world_end(std::uint64_t world_id) {
    std::vector<std::unique_ptr<ecs::Query>> to_free;
    {
        QueryRegistry& r = query_registry();
        std::lock_guard lock(r.mutex);
        const auto it = r.by_world.find(world_id);
        if (it == r.by_world.end()) return;
        to_free.reserve(it->second.size());
        r.seq_begin_write();
        for (const std::uint32_t idx : it->second) r.clear_fast_locked(idx);
        r.seq_end_write();
        for (const std::uint32_t idx : it->second) {
            QueryRegistry::Slot& s = r.slots[idx];
            if (s.state == QueryRegistry::State::Live) {
                if (r.live_queries > 0) --r.live_queries;
                to_free.push_back(std::move(s.query));
                s.world_id = 0;
                s.live_slot = nullptr;
                s.state = QueryRegistry::State::Orphaned;
                r.give_back_locked(idx);
            }
        }
        r.by_world.erase(it);
    }
}

struct CommandRegistry {
    static constexpr std::size_t kCap = 512;
    static constexpr std::size_t kMask = kCap - 1;
    std::mutex mutex;
    std::atomic<std::uint64_t> seq{0};
    std::atomic<bool> overflow_active{false};
    std::array<std::atomic<std::uintptr_t>, kCap> keys{};
    std::array<std::atomic<std::uint64_t>, kCap> world_ids{};
    std::array<std::atomic<const std::atomic<std::uint64_t>*>, kCap> slots{};
    struct Entry {
        std::uint64_t world_id = 0;
        const std::atomic<std::uint64_t>* slot = nullptr;
    };
    std::unordered_map<std::uintptr_t, Entry> by_ptr;
    std::unordered_map<std::uint64_t, std::vector<std::uintptr_t>> by_world;

    void hash_insert_locked(std::uintptr_t addr, Entry e) {
        std::size_t idx = hash_handle_ptr(addr) & kMask;
        for (std::size_t step = 0; step < kCap; ++step) {
            const std::uintptr_t k = keys[idx].load(std::memory_order_relaxed);
            if (k == 0 || k == addr) {
                keys[idx].store(addr, std::memory_order_relaxed);
                world_ids[idx].store(e.world_id, std::memory_order_relaxed);
                slots[idx].store(e.slot, std::memory_order_relaxed);
                return;
            }
            idx = (idx + 1) & kMask;
        }
    }
    void hash_erase_locked(std::uintptr_t addr) {
        std::size_t idx = hash_handle_ptr(addr) & kMask;
        for (std::size_t step = 0; step < kCap; ++step) {
            const std::uintptr_t k = keys[idx].load(std::memory_order_relaxed);
            if (k == 0) return;
            if (k == addr) {
                std::size_t hole = idx;
                std::size_t cur = (hole + 1) & kMask;
                while (true) {
                    const std::uintptr_t ck = keys[cur].load(std::memory_order_relaxed);
                    if (ck == 0) break;
                    const std::size_t home = hash_handle_ptr(ck) & kMask;
                    if (((hole - home) & kMask) < ((cur - home) & kMask)) {
                        keys[hole].store(ck, std::memory_order_relaxed);
                        world_ids[hole].store(world_ids[cur].load(std::memory_order_relaxed), std::memory_order_relaxed);
                        slots[hole].store(slots[cur].load(std::memory_order_relaxed), std::memory_order_relaxed);
                        hole = cur;
                    }
                    cur = (cur + 1) & kMask;
                }
                keys[hole].store(0, std::memory_order_relaxed);
                world_ids[hole].store(0, std::memory_order_relaxed);
                slots[hole].store(nullptr, std::memory_order_relaxed);
                return;
            }
            idx = (idx + 1) & kMask;
        }
    }
    void seq_begin_write() noexcept {
        seq.store(seq.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
    }
    void seq_end_write() noexcept {
        seq.store(seq.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }
    void maybe_recover_overflow_locked() {
        if (!overflow_active.load(std::memory_order_relaxed) || by_ptr.size() > kCap / 4) return;
        for (std::size_t i = 0; i < kCap; ++i) {
            keys[i].store(0, std::memory_order_relaxed);
            world_ids[i].store(0, std::memory_order_relaxed);
            slots[i].store(nullptr, std::memory_order_relaxed);
        }
        for (const auto& [addr, e] : by_ptr) hash_insert_locked(addr, e);
        overflow_active.store(false, std::memory_order_relaxed);
    }
    void note(ecs::CommandBuffer* cb, ecs::World& w) {
        const auto addr = reinterpret_cast<std::uintptr_t>(cb);
        std::uint64_t id = 0;
        const std::atomic<std::uint64_t>* slot = ecs::world_live_slot(&w, &id);
        if (slot == nullptr || id == 0) return;
        std::lock_guard lock(mutex);
        const auto it = by_ptr.find(addr);
        if (it != by_ptr.end() && it->second.world_id == id) return;
        const Entry e{id, slot};
        by_ptr[addr] = e;
        by_world[id].push_back(addr);
        seq_begin_write();
        if (!overflow_active.load(std::memory_order_relaxed) && by_ptr.size() <= kCap / 2) hash_insert_locked(addr, e);
        else overflow_active.store(true, std::memory_order_relaxed);
        seq_end_write();
    }
    void world_end(std::uint64_t world_id) {
        std::lock_guard lock(mutex);
        const auto it = by_world.find(world_id);
        if (it == by_world.end()) return;
        seq_begin_write();
        for (const std::uintptr_t addr : it->second) {
            const auto p = by_ptr.find(addr);
            if (p != by_ptr.end() && p->second.world_id == world_id) {
                by_ptr.erase(p);
                if (!overflow_active.load(std::memory_order_relaxed)) hash_erase_locked(addr);
            }
        }
        by_world.erase(it);
        maybe_recover_overflow_locked();
        seq_end_write();
    }
    bool alive_matching(JageCommands* b, std::uint64_t expected_world_id) noexcept {
        if (b == nullptr) return false;
        const auto addr = reinterpret_cast<std::uintptr_t>(b);
        for (int tries = 0; tries < 8; ++tries) {
            const std::uint64_t s1 = seq.load(std::memory_order_acquire);
            if ((s1 & 1u) != 0) continue;
            if (overflow_active.load(std::memory_order_relaxed)) break;
            std::size_t idx = hash_handle_ptr(addr) & kMask;
            bool ok = false;
            for (std::size_t step = 0; step < kCap; ++step) {
                const std::uintptr_t k = keys[idx].load(std::memory_order_relaxed);
                if (k == 0) break;
                if (k == addr) {
                    const std::uint64_t wid = world_ids[idx].load(std::memory_order_relaxed);
                    const std::atomic<std::uint64_t>* sl = slots[idx].load(std::memory_order_relaxed);
                    ok = sl != nullptr && wid != 0 && (expected_world_id == 0 || wid == expected_world_id) &&
                         sl->load(std::memory_order_relaxed) == wid;
                    break;
                }
                idx = (idx + 1) & kMask;
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            if (seq.load(std::memory_order_acquire) == s1) return ok;
        }
        std::lock_guard lock(mutex);
        const auto it = by_ptr.find(addr);
        return it != by_ptr.end() && it->second.slot != nullptr &&
               (expected_world_id == 0 || it->second.world_id == expected_world_id) &&
               it->second.slot->load(std::memory_order_acquire) == it->second.world_id;
    }
    bool alive(JageCommands* b) noexcept { return alive_matching(b, 0); }
};
CommandRegistry& command_registry() {
    static auto* r = new CommandRegistry();
    return *r;
}

void each_trampoline(ecs::World& w, ecs::ChunkView& v, const sim::Tick& t, void* user) {
    auto& s = *static_cast<JageSim::System*>(user);
    s.calls.fetch_add(1, std::memory_order_relaxed);
    managed_call(s.each, handle(w), reinterpret_cast<JageChunk*>(&v), reinterpret_cast<const JageTick*>(&t), s.user);
}
void main_trampoline(ecs::World& w, const sim::Tick& t, void* user) {
    auto& s = *static_cast<JageSim::System*>(user);
    s.calls.fetch_add(1, std::memory_order_relaxed);
    managed_call(s.main, handle(w), reinterpret_cast<const JageTick*>(&t), s.user);
}

std::vector<ecs::TypeId> types_of(const std::uint64_t* p, std::uint32_t n) { return p != nullptr ? std::vector<ecs::TypeId>(p, p + n) : std::vector<ecs::TypeId>{}; }

// a deferred instantiate: the prefab's components copied now, so the copy is the prefab of the recording's moment
std::uint64_t cmd_instantiate(JageCommands* c, JageWorld* w, std::uint64_t prefab_id) {
    ecs::CommandBuffer* cb = live_commands(c, "cmd_instantiate");
    if (cb == nullptr) return 0;
    ecs::World& world = W(w);
    const ecs::Entity prefab = E(prefab_id);
    const ecs::Archetype* a = world.archetype_of(prefab);
    if (a == nullptr) return 0;
    std::vector<ecs::TypeId> types;
    bool marked = false, hidden = false;
    for (const ecs::Archetype::Column& col : a->columns()) {
        if (ecs::is_prefab_component(col.type)) { marked = true; hidden = hidden || ecs::is_prefab_disabled_component(col.type); continue; }
        types.push_back(col.type);
    }
    ecs::CommandBuffer& b = *cb;
    const ecs::Entity e = b.create(types);
    for (const ecs::TypeId t : types) {
        if (const void* v = world.get_read(prefab, t)) b.set(e, t, v, schema::find_type(t)->size);
        if (!world.component_enabled(prefab, t)) b.set_component_enabled(e, t, false);
    }
    for (const ecs::SharedValue& sv : a->shared()) b.set_shared(e, sv);
    if ((!world.enabled(prefab) && !marked) || hidden) b.set_enabled(e, false);
    b.note_instantiated(e, prefab);
    return e.id();
}

// --- the table -------------------------------------------------------------------------------

std::uint32_t abi_version() { return JAGE_ABI_VERSION; }
JageWorld* world_create() { return handle(*new ecs::World()); }
std::vector<void (*)()>& frame_end_hooks() {
    static auto* hooks = new std::vector<void (*)()>();
    return *hooks;
}
std::vector<void (*)(JageWorld*)>& world_hooks() {
    static auto* hooks = new std::vector<void (*)(JageWorld*)>();
    return *hooks;
}
void world_destroy(JageWorld* w) {
    for (auto* hook : world_hooks()) hook(w);
    delete &W(w);
}
std::uint64_t world_entity_count(JageWorld* w) { return W(w).entity_count(); }
std::uint32_t world_tick(JageWorld* w) { return W(w).tick(); }
std::uint64_t world_hash(JageWorld* w) { return ecs::world_hash(W(w)); }
void world_playback(JageWorld* w) { W(w).playback(); }
JageCommands* world_commands(JageWorld* w) {
    ecs::World& world = W(w);
    ecs::CommandBuffer& cb = world.commands();
    auto* sc = reinterpret_cast<JageCommands*>(&cb);
    if (!command_registry().alive_matching(sc, world.id())) command_registry().note(&cb, world);
    return sc;
}
const std::uint64_t* abi_world_live_slot(JageWorld* w, std::uint64_t* id_out) {
    static_assert(sizeof(std::atomic<std::uint64_t>) == sizeof(std::uint64_t) && alignof(std::atomic<std::uint64_t>) == alignof(std::uint64_t) &&
                  std::atomic<std::uint64_t>::is_always_lock_free);
    return reinterpret_cast<const std::uint64_t*>(ecs::world_live_slot(w, id_out));
}
std::int32_t world_snapshot_write(JageWorld* w, const char* path) {
    std::vector<std::uint8_t> bytes;
    std::string error;
    if (path == nullptr || !ecs::capture(W(w), bytes, error) || !platform::write_file(path, bytes)) {
        core::emit(core::Severity::Error, "scripting", "snapshot write failed: " + error);
        return 0;
    }
    return 1;
}
std::int32_t world_snapshot_read(JageWorld* w, const char* path) {
    std::string error;
    const auto snap = path != nullptr ? ecs::Snapshot::read_file(path, error) : nullptr;
    if (snap == nullptr || !ecs::restore(W(w), *snap, error)) {
        core::emit(core::Severity::Error, "scripting", "snapshot read failed: " + error);
        return 0;
    }
    return 1;
}
std::uint64_t entity_create(JageWorld* w, const std::uint64_t* types, std::uint32_t n) {
    const std::vector<ecs::TypeId> t = types_of(types, n);
    return W(w).create(t).id();
}
void entity_destroy(JageWorld* w, std::uint64_t e) { W(w).destroy(E(w, e)); }
void entity_destroy_subtree(JageWorld* w, std::uint64_t e) { ecs::destroy_subtree(W(w), E(w, e)); }
std::int32_t entity_alive(JageWorld* w, std::uint64_t e) { return W(w).alive(E(w, e)) ? 1 : 0; }
std::uint64_t entity_instantiate(JageWorld* w, std::uint64_t e) { return ecs::instantiate_subtree(W(w), E(w, e)).id(); }
void entity_set_enabled(JageWorld* w, std::uint64_t e, std::int32_t en) { W(w).set_enabled(E(w, e), en != 0); }
std::int32_t entity_enabled(JageWorld* w, std::uint64_t e) { return W(w).enabled(E(w, e)) ? 1 : 0; }
std::int32_t entity_visual_ready(JageWorld* w, std::uint64_t) {
    (void)visual_ready_refused(w);
    return 1;
}
// without a renderer (a server) nothing binds: a group is done at once and every asset counts as bound
std::uint64_t assets_bind(const std::uint64_t*, std::uint32_t) { return 1; }
std::uint32_t assets_bind_state(std::uint64_t, std::uint32_t* failed) {
    (void)presentation_refused(nullptr, "AssetBind.Pending, Failed and IsDone");
    if (failed != nullptr) *failed = 0;
    return 0;
}
void assets_bind_release(std::uint64_t) {}
std::int32_t asset_bound(std::uint64_t) {
    (void)presentation_refused(nullptr, "Assets.IsBound");
    return 1;
}
std::uint32_t entity_types(JageWorld* w, std::uint64_t e, std::uint64_t* out, std::uint32_t capacity) {
    const ecs::Archetype* a = W(w).archetype_of(E(w, e));
    if (a == nullptr) return 0;
    const auto cols = a->columns();
    for (std::uint32_t i = 0; i < cols.size() && i < capacity; ++i) out[i] = cols[i].type;
    return static_cast<std::uint32_t>(cols.size());
}
void component_add(JageWorld* w, std::uint64_t e, std::uint64_t t) { W(w).add(E(w, e), t); }
void component_remove(JageWorld* w, std::uint64_t e, std::uint64_t t) { W(w).remove(E(w, e), t); }
std::int32_t component_has(JageWorld* w, std::uint64_t e, std::uint64_t t) { return W(w).has(E(w, e), t) ? 1 : 0; }
void* component_get(JageWorld* w, std::uint64_t e, std::uint64_t t) { return W(w).get(E(w, e), t); }
const void* component_read(JageWorld* w, std::uint64_t e, std::uint64_t t) { return W(w).get_read(E(w, e), t); }
std::int32_t component_set(JageWorld* w, std::uint64_t e, std::uint64_t t, const void* value, std::uint32_t size) {
    const schema::Type* st = schema::find_type(t);
    if (st == nullptr || st->size != size || value == nullptr || !W(w).alive(E(e))) return 0;
    if (!W(w).has(E(e), t)) W(w).add(E(e), t);
    void* dst = W(w).get(E(e), t);
    if (st->trivial) std::memcpy(dst, value, size);
    else { st->destroy(dst); st->copy(dst, value); }
    return 1;
}
// the one enabled entity with the component: a disabled one (a prefab, a ghost template) is no singleton, as queries skip it
std::uint64_t singleton(JageWorld* w, std::uint64_t t) {
    ecs::World& world = W(w);
    ecs::Entity found{};
    std::size_t count = 0;
    for (const auto& a : world.archetypes()) {
        if (!a->has(t) || a->entity_count() == 0) continue;
        for (std::uint32_t c = 0; c < a->chunk_count(); ++c)
            for (std::uint32_t r = 0; r < a->chunk_rows(c); ++r) {
                const ecs::Entity e = a->entity_at(c, r);
                if (!world.enabled(e) || !world.component_enabled(e, t)) continue;
                if (++count > 1) return 0;
                found = e;
            }
    }
    return count == 1 ? found.id() : 0;
}
std::uint32_t abi_buffer_data(void* c, std::uint64_t t, std::uint32_t f, void** d) { return buffer_data(c, t, f, d); }
void* abi_buffer_resize(void* c, std::uint64_t t, std::uint32_t f, std::uint32_t n) { return buffer_resize(c, t, f, n); }
void* script_buffer_resize(JageBuffer* b, std::uint32_t n) {
    if (b == nullptr) return nullptr;
    resize_script_buffer(*b, n);
    return b->data;
}
std::int32_t hierarchy_set_parent(JageWorld* w, std::uint64_t child, std::uint64_t parent) {
    return (parent == 0 ? ecs::detach(W(w), E(child)) : ecs::set_parent(W(w), E(child), E(parent))) ? 1 : 0;
}
std::uint64_t hierarchy_parent(JageWorld* w, std::uint64_t e) { return ecs::parent_of(W(w), E(w, e)).id(); }
std::uint32_t hierarchy_children(JageWorld* w, std::uint64_t e, const std::uint64_t** out) {
    const auto c = ecs::children_of(W(w), E(w, e));
    if (out != nullptr) *out = c.empty() ? nullptr : reinterpret_cast<const std::uint64_t*>(c.data());
    return static_cast<std::uint32_t>(c.size());
}
std::uint32_t hierarchy_depth(JageWorld* w, std::uint64_t e) { return ecs::depth_of(W(w), E(w, e)); }
JageQuery* query_create(JageWorld* w, const JageQueryDesc* d) {
    ecs::QueryDesc q;
    if (d != nullptr) {
        q.all = types_of(d->all, d->all_count);
        q.none = types_of(d->none, d->none_count);
        q.any = types_of(d->any, d->any_count);
        q.include_disabled = d->include_disabled != 0;
    }
    return register_query(W(w), std::move(q));
}
void query_destroy(JageQuery* q) {
    if (q == nullptr) return;
    bool owned = false;
    std::unique_ptr<ecs::Query> to_free;
    std::uint32_t idx = 0;
    std::uint64_t gen = 0;
    if (QueryRegistry::decode(q, idx, gen)) {
        QueryRegistry& r = query_registry();
        std::lock_guard lock(r.mutex);
        if (idx < r.slots.size()) {
            QueryRegistry::Slot& s = r.slots[idx];
            if (s.generation == gen) {
                if (s.state == QueryRegistry::State::Live) {
                    owned = true;
                    r.seq_begin_write();
                    r.clear_fast_locked(idx);
                    r.seq_end_write();
                    if (const auto it = r.by_world.find(s.world_id); it != r.by_world.end()) {
                        std::erase(it->second, idx);
                        if (it->second.empty()) r.by_world.erase(it);
                    }
                    to_free = std::move(s.query);
                    s.world_id = 0;
                    s.live_slot = nullptr;
                    s.state = QueryRegistry::State::Destroyed;
                    if (r.live_queries > 0) --r.live_queries;
                    r.give_back_locked(idx);
                } else if (s.state == QueryRegistry::State::Orphaned) {
                    owned = true;
                    s.state = QueryRegistry::State::Destroyed;
                }
            } else if (gen < s.generation) {
                // Older generation: the slot was already reclaimed and reused by a later world.
                owned = true;
            }
        }
    }
    if (!owned) {
        core::emit(core::Severity::Error, "scripting", "query_destroy: the query was destroyed");
        return;
    }
}
std::uint32_t query_chunk_count(JageQuery* q) {
    ecs::Query* eq = live_query(q, "query_chunk_count");
    return eq != nullptr ? static_cast<std::uint32_t>(eq->chunks().size()) : 0u;
}
JageChunk* query_chunk(JageQuery* q, std::uint32_t i) {
    ecs::Query* eq = live_query(q, "query_chunk");
    if (eq == nullptr) return nullptr;
    const auto chunks = eq->chunks();
    return i < chunks.size() ? reinterpret_cast<JageChunk*>(&chunks[i]) : nullptr;
}
std::string row_change_text(const ecs::RowChange& change) {
    std::string type = "a component";
    if (change.type != 0) {
        const schema::ReadScope read("scripting");
        if (const schema::Type* t = schema::find_type(change.type)) type = t->name;
    }
    const std::string entity = "Entity(" + std::to_string(change.entity.index) + ":" + std::to_string(change.entity.generation) + ")";
    switch (change.kind) {
    case ecs::RowChangeKind::Create: return entity + " was created";
    case ecs::RowChangeKind::Destroy: return entity + " was destroyed";
    case ecs::RowChangeKind::Add: return type + " was added to " + entity;
    case ecs::RowChangeKind::Remove: return type + " was removed from " + entity;
    case ecs::RowChangeKind::SetShared: return "the shared value " + type + " of " + entity + " was set";
    case ecs::RowChangeKind::RemoveShared: return "the shared value " + type + " was removed from " + entity;
    case ecs::RowChangeKind::Instantiate: return entity + " was instantiated";
    case ecs::RowChangeKind::Load: return "a scene or a cell was loaded";
    case ecs::RowChangeKind::Replace: break;
    }
    return "a snapshot or a reload of component types replaced the world's rows";
}
std::uint32_t query_rows_changed(JageQuery* q, std::uint64_t since, char* out, std::uint32_t capacity) {
    ecs::Query* eq = live_query(q, "query_rows_changed");
    ecs::RowChange change;
    if (eq == nullptr || !eq->rows_changed(since, change)) return 0;
    const std::string text = row_change_text(change);
    if (out != nullptr) std::memcpy(out, text.data(), std::min<std::size_t>(capacity, text.size()));
    return static_cast<std::uint32_t>(text.size());
}
std::uint64_t query_entity_count(JageQuery* q) {
    ecs::Query* eq = live_query(q, "query_entity_count");
    return eq != nullptr ? eq->entity_count() : 0u;
}
std::uint32_t chunk_count(JageChunk* c) { return C(c).count; }
const std::uint64_t* chunk_entities(JageChunk* c) { return reinterpret_cast<const std::uint64_t*>(C(c).entities().data()); }
void* chunk_column(JageChunk* c, std::uint64_t t) {
    void* p = C(c).column(t);
    if (p != nullptr) C(c).mark_changed(t);
    return p;
}
const void* chunk_column_read(JageChunk* c, std::uint64_t t) { return C(c).column_read(t); }
std::int32_t chunk_enabled(JageChunk* c, std::uint32_t row) { return row < C(c).count && C(c).enabled(row) ? 1 : 0; }
std::uint32_t chunk_change_version(JageChunk* c, std::uint64_t t) { return C(c).change_version(t); }
std::uint64_t cmd_create(JageCommands* b, const std::uint64_t* types, std::uint32_t n) {
    ecs::CommandBuffer* cb = live_commands(b, "cmd_create");
    if (cb == nullptr) return 0;
    const std::vector<ecs::TypeId> t = types_of(types, n);
    return cb->create(t).id();
}
void cmd_destroy(JageCommands* b, std::uint64_t e) { if (ecs::CommandBuffer* cb = live_commands(b, "cmd_destroy")) cb->destroy(E(e)); }
void cmd_add(JageCommands* b, std::uint64_t e, std::uint64_t t) { if (ecs::CommandBuffer* cb = live_commands(b, "cmd_add")) cb->add(E(e), t); }
void cmd_remove(JageCommands* b, std::uint64_t e, std::uint64_t t) { if (ecs::CommandBuffer* cb = live_commands(b, "cmd_remove")) cb->remove(E(e), t); }
void cmd_set(JageCommands* b, std::uint64_t e, std::uint64_t t, const void* v, std::uint32_t size) { if (ecs::CommandBuffer* cb = live_commands(b, "cmd_set")) cb->set(E(e), t, v, size); }
void cmd_set_enabled(JageCommands* b, std::uint64_t e, std::int32_t en) { if (ecs::CommandBuffer* cb = live_commands(b, "cmd_set_enabled")) cb->set_enabled(E(e), en != 0); }
void* cmd_set_in_place(JageCommands* b, std::uint64_t e, std::uint64_t t) { ecs::CommandBuffer* cb = live_commands(b, "cmd_set_in_place"); return cb != nullptr ? cb->set_in_place(E(e), t) : nullptr; }
void entity_set_component_enabled(JageWorld* w, std::uint64_t e, std::uint64_t t, std::int32_t en) { W(w).set_component_enabled(E(w, e), t, en != 0); }
std::int32_t entity_component_enabled(JageWorld* w, std::uint64_t e, std::uint64_t t) { return W(w).component_enabled(E(w, e), t) ? 1 : 0; }
std::int32_t chunk_component_enabled(JageChunk* c, std::uint32_t row, std::uint64_t t) { return row < C(c).count && C(c).component_enabled(row, t) ? 1 : 0; }
std::int32_t chunk_set_component_enabled(JageChunk* c, std::uint32_t row, std::uint64_t t, std::int32_t en) { return row < C(c).count && C(c).set_component_enabled(row, t, en != 0) ? 1 : 0; }
std::uint64_t chunk_row_word(JageChunk* c, std::uint32_t word) { return word < (C(c).count + 63) / 64 ? C(c).row_word(word) : 0; }
std::uint64_t chunk_shared_value(JageChunk* c, std::uint64_t t) { return C(c).shared_value(t); }
void cmd_set_component_enabled(JageCommands* b, std::uint64_t e, std::uint64_t t, std::int32_t en) { if (ecs::CommandBuffer* cb = live_commands(b, "cmd_set_component_enabled")) cb->set_component_enabled(E(e), t, en != 0); }
void cmd_set_shared(JageCommands* b, std::uint64_t e, std::uint64_t t, std::uint64_t v) { if (ecs::CommandBuffer* cb = live_commands(b, "cmd_set_shared")) cb->set_shared(E(e), ecs::SharedValue{t, v}); }
void cmd_remove_shared(JageCommands* b, std::uint64_t e, std::uint64_t t) { if (ecs::CommandBuffer* cb = live_commands(b, "cmd_remove_shared")) cb->remove_shared(E(e), t); }
void entity_set_shared(JageWorld* w, std::uint64_t e, std::uint64_t t, std::uint64_t v) { W(w).set_shared(E(w, e), ecs::SharedValue{t, v}); }
void entity_remove_shared(JageWorld* w, std::uint64_t e, std::uint64_t t) { W(w).remove_shared(E(w, e), t); }
std::int32_t entity_shared_value(JageWorld* w, std::uint64_t e, std::uint64_t t, std::uint64_t* v) {
    const ecs::Entity en = E(w, e);
    if (!W(w).has_shared(en, t)) return 0;
    if (v != nullptr) *v = W(w).shared_value(en, t);
    return 1;
}
std::vector<ecs::SharedValue> shared_of(const std::uint64_t* types, const std::uint64_t* values, std::uint32_t n) {
    std::vector<ecs::SharedValue> out;
    if (types == nullptr || values == nullptr) return out;
    for (std::uint32_t i = 0; i < n; ++i) out.push_back(ecs::SharedValue{types[i], values[i]});
    return out;
}
ecs::QueryDesc query_desc(const JageQueryDesc* d, const JageQueryFilter* f) {
    ecs::QueryDesc q;
    if (d != nullptr) {
        q.all = types_of(d->all, d->all_count);
        q.none = types_of(d->none, d->none_count);
        q.any = types_of(d->any, d->any_count);
        q.include_disabled = d->include_disabled != 0;
    }
    if (f != nullptr) {
        q.disabled = types_of(f->disabled, f->disabled_count);
        q.present = types_of(f->present, f->present_count);
        q.shared_types = types_of(f->shared_any, f->shared_any_count);
        q.shared = shared_of(f->shared_types, f->shared_values, f->shared_count);
    }
    return q;
}
JageQuery* query_create_filtered(JageWorld* w, const JageQueryDesc* d, const JageQueryFilter* f) {
    return register_query(W(w), query_desc(d, f));
}
std::int32_t chunk_entity_enabled(JageChunk* c, std::uint32_t row) { return row < C(c).count && C(c).entity_enabled(row) ? 1 : 0; }
void query_set_shared_filter(JageQuery* q, const std::uint64_t* types, const std::uint64_t* values, std::uint32_t n) {
    if (ecs::Query* eq = live_query(q, "query_set_shared_filter")) eq->set_shared_filter(shared_of(types, values, n));
}
std::int32_t query_any(JageQuery* q) {
    ecs::Query* eq = live_query(q, "query_any");
    return eq != nullptr && eq->any() ? 1 : 0;
}
void query_set_enabled(JageQuery* q, std::int32_t en) {
    if (ecs::Query* eq = live_query(q, "query_set_enabled")) eq->set_enabled(en != 0);
}
std::uint64_t query_set_component_enabled(JageQuery* q, std::uint64_t t, std::int32_t en) {
    ecs::Query* eq = live_query(q, "query_set_component_enabled");
    return eq != nullptr ? eq->set_component_enabled(t, en != 0) : 0u;
}
std::uint64_t query_destroy_entities(JageQuery* q) {
    ecs::Query* eq = live_query(q, "query_destroy_entities");
    return eq != nullptr ? eq->destroy_entities() : 0u;
}
std::int32_t type_register(const JageTypeDesc* d, std::uint32_t count) {
    std::string error;
    if (d == nullptr || !register_types(std::span<const JageTypeDesc>(d, count), error)) {
        core::emit(core::Severity::Error, "scripting", "type registration refused: " + error);
        return 0;
    }
    return 1;
}
struct ScriptMigrationStep {
    JageMigrationFn fn = nullptr;
    void* user = nullptr;
    std::string type;
    std::uint32_t from = 0;
    std::uint64_t owner = 0;
    bool abandoned = false;
};
struct ScriptMigrationStore {
    std::mutex mutex;
    std::vector<std::unique_ptr<ScriptMigrationStep>> steps;
};
struct InspectorMethod {
    std::string type, method;
    InspectorFn fn = nullptr;
    std::uint64_t owner = 0;
    std::atomic<std::uint32_t> in_flight{0};  // calls running now: a release waits for them, bounded
};
struct InspectorMethods {
    std::shared_mutex mutex;  // guards the list only; no call runs under it
    std::vector<std::shared_ptr<InspectorMethod>> methods;
    std::atomic<std::uint64_t> generation{1};
    std::mutex idle_mutex;
    std::condition_variable idle;  // a call ended
};
InspectorMethods& inspector_methods() {
    static auto* m = new InspectorMethods();
    return *m;
}
ScriptMigrationStore& script_migrations() {
    static auto* s = new ScriptMigrationStore();
    return *s;
}
void prune_reclaimed_migration_steps() {
    std::vector<std::uint64_t> candidates;
    {
        ScriptMigrationStore& store = script_migrations();
        const std::lock_guard lock(store.mutex);
        for (const std::unique_ptr<ScriptMigrationStep>& p : store.steps)
            if (p->abandoned && std::find(candidates.begin(), candidates.end(), p->owner) == candidates.end()) candidates.push_back(p->owner);
    }
    if (candidates.empty()) return;
    std::vector<std::uint64_t> dead;
    for (const std::uint64_t owner : candidates)
        if (!schema::migration_owner_referenced(owner)) dead.push_back(owner);
    if (dead.empty()) return;
    ScriptMigrationStore& store = script_migrations();
    const std::lock_guard lock(store.mutex);
    std::erase_if(store.steps, [&](const std::unique_ptr<ScriptMigrationStep>& p) {
        return p->abandoned && std::find(dead.begin(), dead.end(), p->owner) != dead.end();
    });
}
void memory_free(void* p);
bool script_migration_trampoline(core::json::Value& object, void* context) {
    const auto* step = static_cast<const ScriptMigrationStep*>(context);
    if (step == nullptr || step->fn == nullptr) return false;
    if (const platform::Confinement* held = platform::confinement(); held != nullptr && held->no_code) {
        core::emit(core::Severity::Error, "schema", "type " + step->type + ": its script migration from version " + std::to_string(step->from) + " is project code; this MCP server was started with --no-code");
        return false;
    }
    const std::string text = core::json::write_line(object);
    char* out_text = nullptr;
    std::uint32_t out_length = 0;
    const std::int32_t ok = managed_call(step->fn, step->user, text.data(), static_cast<std::uint32_t>(text.size()), &out_text, &out_length);
    struct Guard {
        char* p;
        ~Guard() { memory_free(p); }
    } guard{out_text};
    if (ok == 0 || out_text == nullptr) {
        core::emit(core::Severity::Error, "schema", "type " + step->type + ": script migration from version " + std::to_string(step->from) + " failed");
        return false;
    }
    core::json::Value migrated;
    core::json::ParseError pe;
    if (!core::json::parse(std::string_view(out_text, out_length), migrated, pe) || migrated.type() != core::json::Type::Object) {
        core::emit(core::Severity::Error, "schema", "type " + step->type + ": script migration from version " + std::to_string(step->from) + " did not return a JSON object");
        return false;
    }
    object = std::move(migrated);
    return true;
}
std::int32_t migration_register(const char* type, std::uint32_t from, JageMigrationFn fn, void* user) {
    if (type == nullptr || type[0] == '\0' || fn == nullptr) {
        core::emit(core::Severity::Error, "scripting", "migration registration refused: type and function are required");
        return 0;
    }
    const std::uint64_t owner = t_migration_owner;
    if (owner == 0) {
        core::emit(core::Severity::Error, "scripting", "migration registration refused for " + std::string(type) + ": no script unit is entering");
        return 0;
    }
    auto step = std::make_unique<ScriptMigrationStep>(ScriptMigrationStep{fn, user, std::string(type), from, owner});
    ScriptMigrationStep* raw = step.get();
    {
        ScriptMigrationStore& store = script_migrations();
        const std::lock_guard lock(store.mutex);
        store.steps.push_back(std::move(step));
    }
    if (!schema::register_migration_step(raw->type, from, &script_migration_trampoline, raw, owner)) {
        ScriptMigrationStore& store = script_migrations();
        const std::lock_guard lock(store.mutex);
        std::erase_if(store.steps, [raw](const std::unique_ptr<ScriptMigrationStep>& p) { return p.get() == raw; });
        return 0;
    }
    prune_reclaimed_migration_steps();
    return 1;
}
std::int32_t inspector_method_register(const char* type, const char* method, JageInspectorFn fn) {
    if (type == nullptr || type[0] == '\0' || method == nullptr || method[0] == '\0' || fn == nullptr) {
        core::emit(core::Severity::Error, "scripting", "inspector method registration refused: type, method and function are required");
        return 0;
    }
    if (t_migration_owner == 0) {
        core::emit(core::Severity::Error, "scripting", "inspector method " + std::string(type) + "." + std::string(method) + " refused: no script unit is entering");
        return 0;
    }
    register_inspector_method(type, method, fn, t_migration_owner);
    return 1;
}
// valid on any thread: a read scope around the definition read (a no-op on the owner thread)
std::uint32_t type_size(std::uint64_t t) {
    const schema::ReadScope read("scripting");
    const schema::Type* st = schema::find_type(t);
    return st != nullptr ? st->size : 0;
}
std::uint32_t type_align(std::uint64_t t) {
    const schema::ReadScope read("scripting");
    const schema::Type* st = schema::find_type(t);
    return st != nullptr ? st->align : 0;
}
std::uint64_t type_layout(std::uint64_t t) {
    const schema::ReadScope read("scripting");
    const schema::Type* st = schema::find_type(t);
    return st != nullptr ? schema::layout_fingerprint(*st) : 0;
}
std::uint64_t intern(const char* text, std::uint32_t n) { return schema::intern(std::string_view(text != nullptr ? text : "", text != nullptr ? n : 0)).hash; }
std::uint32_t intern_text(std::uint64_t id, const char** out) {
    const std::string_view t = schema::intern_text(schema::StringId{id});
    if (out != nullptr) *out = t.data();
    return static_cast<std::uint32_t>(t.size());
}
JageSim* sim_create(JageWorld* w, std::uint32_t hz, std::int64_t epoch) {
    auto* s = new JageSim();
    s->owned = std::make_unique<sim::Simulation>(W(w), hz, epoch);
    s->sim = s->owned.get();
    return s;
}
void sim_destroy(JageSim* s) { delete s; }
JageWorld* sim_world(JageSim* s) { return s != nullptr ? handle(s->sim->world()) : nullptr; }
void undeclare(JageSim* s, std::uint32_t unit, std::string_view name) {
    for (auto it = s->declared.begin(); it != s->declared.end();) {
        if (it->unit != unit || (!name.empty() && it->name != name)) { ++it; continue; }
        if (it->unit == 0 && detail::is_runtime_system(it->name)) detail::runtime_undeclare_one(it->name, it->module);
        else schema::undeclare_system(it->name, it->module);
        it = s->declared.erase(it);
    }
}
void release_abi_system(void* user) {
    auto* r = static_cast<JageSim::System*>(user);
    JageSim* owner = r->owner;
    const sim::SystemId id = r->id;
    const std::uint32_t unit = r->unit;
    const std::string_view name = r->name;
    void* managed_user = r->user;
    undeclare(owner, unit, name);
    owner->systems.erase(id);
    if (managed_user != nullptr && managed_attached()) {
        (void)managed_control(JAGE_CONTROL_SYSTEM_RELEASE, static_cast<std::int64_t>(reinterpret_cast<std::intptr_t>(managed_user)));
    }
}
std::uint32_t add_system(JageSim* s, const JageSystemDesc* d, const JageQueryFilter* f) {
    if (d == nullptr || d->name == nullptr) return sim::kNoSystem;
    const std::uint32_t name = name_id(d->name);
    if (name == 0) return sim::kNoSystem;
    auto owned = std::make_unique<JageSim::System>();
    JageSim::System& r = *owned;
    r.owner = s;
    r.name = name_text(name);
    r.each = d->each;
    r.main = d->main;
    r.user = d->user;
    r.unit = detail::is_runtime_system(r.name) ? 0u : t_unit;
    sim::System sys;
    sys.name = r.name;
    sys.subsystem = "script";
    sys.group = static_cast<sim::Group>(d->group);
    sys.hz = d->hz;
    sys.phase = d->phase;
    sys.order = d->order;
    sys.writes = types_of(d->writes, d->write_count);
    sys.reads = types_of(d->reads, d->read_count);
    sys.on_remove = &release_abi_system;
    sys.user = &r;
    if (d->each != nullptr) {
        r.query = std::make_unique<ecs::Query>(s->sim->world(), query_desc(d->query, f));
        sys.query = r.query.get();
        sys.each = &each_trampoline;
    }
    if (d->main != nullptr) sys.main = &main_trampoline;
    r.id = s->sim->add(std::move(sys));
    if (r.id == sim::kNoSystem) return sim::kNoSystem;
    const std::uint32_t id = r.id;
    s->systems.emplace(id, std::move(owned));
    return id;
}
std::uint32_t sim_add_system(JageSim* s, const JageSystemDesc* d) { return add_system(s, d, nullptr); }
std::uint32_t sim_add_system_filtered(JageSim* s, const JageSystemDesc* d, const JageQueryFilter* f) { return add_system(s, d, f); }
std::int32_t sim_remove_system(JageSim* s, std::uint32_t id) {
    if (s == nullptr || s->systems.find(id) == s->systems.end()) return 0;
    return s->sim->remove(id) ? 1 : 0;
}
std::int32_t system_declare(JageSim* s, const JageSystemDesc* d, const char* doc) {
    if (s == nullptr || d == nullptr || d->name == nullptr || d->group > JAGE_GROUP_PREDICTED) return 0;
    const std::string_view sys_name = name_text(name_id(d->name));
    const bool runtime_sys = detail::is_runtime_system(sys_name);
    if (!runtime_sys && t_unit_name.empty()) return 0;
    schema::SystemType t;
    t.name = sys_name;
    t.module = runtime_sys ? name_text(name_id("Jage.Runtime")) : name_text(name_id(t_unit_name));
    t.subsystem = "script";
    t.group = static_cast<schema::SystemGroup>(d->group);
    t.hz = d->hz;
    t.phase = d->phase;
    t.order = d->order;
    if (d->query != nullptr) {  // the query's own types are reads, as the scheduler counts them
        for (std::uint32_t i = 0; i < d->query->all_count; ++i) t.reads.push_back(d->query->all[i]);
        for (std::uint32_t i = 0; i < d->query->any_count; ++i) t.reads.push_back(d->query->any[i]);
        for (std::uint32_t i = 0; i < d->query->none_count; ++i)
            if (const schema::Type* nt = schema::find_type(d->query->none[i]); nt != nullptr && nt->enableable) t.reads.push_back(d->query->none[i]);
    }
    for (std::uint32_t i = 0; i < d->read_count && d->reads != nullptr; ++i) t.reads.push_back(d->reads[i]);
    for (std::uint32_t i = 0; i < d->write_count && d->writes != nullptr; ++i) t.writes.push_back(d->writes[i]);
    if (doc != nullptr && doc[0] != 0) t.doc = name_text(name_id(doc));
    const JageSim::Declared entry{runtime_sys ? 0u : t_unit, t.name, t.module};
    std::string why;
    if (!schema::declare_system(std::move(t), why)) {
        core::emit(core::Severity::Error, "scripting", why);
        return 0;
    }
    if (runtime_sys) detail::runtime_declare_add(entry.name);
    s->declared.push_back(entry);
    // the part of a game's setup that ends with this system takes its name, and the next part begins
    if (!runtime_sys && core::name_zone("game-setup", sys_name)) {
        core::end_zone();
        core::begin_zone("game-setup", "script");
    }
    return 1;
}
void sim_frame(JageSim* s, std::int64_t real_ns, JageFrameResult* out) {
    const sim::FrameResult r = s->sim->frame(real_ns);
    if (out != nullptr) *out = JageFrameResult{r.steps, r.behind ? 1u : 0u, r.alpha, r.stopped ? 1u : 0u, 0};
}
std::uint64_t sim_run(JageSim* s, std::uint64_t n) { return s->sim->run(n); }
std::uint64_t sim_run_until(JageSim* s, std::uint64_t k) { return s->sim->run_until(k); }
std::uint64_t sim_run_until_utc(JageSim* s, std::int64_t utc) { return s->sim->run_until_utc(utc); }
void sim_run_paced(JageSim* s, std::uint64_t n, JagePacedResult* out) {
    const sim::PacedResult r = s->sim->run_paced(n);
    if (out != nullptr) *out = JagePacedResult{r.steps, r.mean_late_ns, r.p99_late_ns, r.max_late_ns, r.slips, r.stopped ? 1u : 0u, 0};
}
std::uint64_t sim_step_once(JageSim* s) { return s->sim->step_once(); }
void sim_pause(JageSim* s, std::int32_t p) { s->sim->pause(p != 0); }
void sim_set_pace(JageSim* s, std::uint32_t p) { s->sim->set_pace(p == 0 ? sim::Pace::RealTime : sim::Pace::Unbounded); }
std::int32_t sim_set_scale(JageSim* s, std::uint32_t num, std::uint32_t den) { return s->sim->set_scale(num, den) ? 1 : 0; }
void sim_stop_at(JageSim* s, std::uint64_t k) { s->sim->stop_at(k); }
void sim_stop_at_utc(JageSim* s, std::int64_t utc) { s->sim->stop_at_utc(utc); }
void sim_state(JageSim* s, void* out) {
    const sim::TimeState st = s->sim->state();
    if (out != nullptr) std::memcpy(out, &st, sizeof st);
}
std::int32_t sim_restore(JageSim* s, const void* in) {
    if (in == nullptr) return 0;
    sim::TimeState st;
    std::memcpy(&st, in, sizeof st);
    std::string error;
    if (!s->sim->restore(st, error)) {
        core::emit(core::Severity::Error, "scripting", "sim_restore: " + error);
        return 0;
    }
    return 1;
}
std::uint64_t sim_step(JageSim* s) { return s->sim->step(); }
std::int64_t sim_now(JageSim* s) { return s->sim->now_ns(); }
void managed_alloc(JageSim* s, std::uint32_t id, std::int64_t bytes) {
    const auto it = s->systems.find(id);
    if (it == s->systems.end()) return;
    it->second->frame_bytes.fetch_add(bytes, std::memory_order_relaxed);
    it->second->total_bytes.fetch_add(bytes, std::memory_order_relaxed);
}
void jobs_parallel_for(const char* name, std::uint64_t count, std::uint64_t batch, JageRangeFn fn, void* user) {
    if (fn == nullptr || count == 0) return;
    if (count > SIZE_MAX || batch > SIZE_MAX) { core::emit(core::Severity::Error, "scripting", "jobs_parallel_for: the count or batch exceeds this platform's size_t"); return; }
    jobs::Counter done;
    jobs::parallel_for(jobs::ParallelForDesc{name_text(name_id(name != nullptr ? name : "script-parallel-for")), "script", static_cast<std::size_t>(count), static_cast<std::size_t>(batch),
                                             [fn, user](std::size_t b, std::size_t e) { managed_call(fn, user, std::uint64_t{b}, std::uint64_t{e}); }, &done});
    jobs::wait(done);
}
std::uint32_t jobs_worker_count() { return jobs::started() ? jobs::worker_count() : 1u; }
std::uint32_t jobs_current_worker() { return jobs::current_worker(); }
std::atomic<std::uint64_t> g_memory_live{0};
// two 8-byte slots below a block: its size, then the raw pointer
constexpr std::uintptr_t kMemoryHeader = 2 * sizeof(std::uint64_t);
void** raw_slot(std::uintptr_t at) { return reinterpret_cast<void**>(at - sizeof(std::uint64_t)); }
void* memory_alloc(std::uint64_t bytes, std::uint32_t align) {
    if (align < alignof(std::uint64_t)) align = alignof(std::uint64_t);
    if ((align & (align - 1)) != 0 || bytes == 0) return nullptr;
    void* raw = std::malloc(static_cast<std::size_t>(bytes) + align + kMemoryHeader);
    if (raw == nullptr) return nullptr;
    auto at = reinterpret_cast<std::uintptr_t>(raw) + kMemoryHeader;
    at = (at + align - 1) & ~static_cast<std::uintptr_t>(align - 1);
    reinterpret_cast<std::uint64_t*>(at)[-2] = bytes;
    g_memory_live.fetch_add(bytes, std::memory_order_relaxed);
    // a block often crosses threads through managed code, whose synchronisation TSan cannot see: the header carries the hand-off
    std::atomic_ref<void*>(*raw_slot(at)).store(raw, std::memory_order_release);
    return reinterpret_cast<void*>(at);
}
void memory_free(void* p) {
    if (p == nullptr) return;
    const auto at = reinterpret_cast<std::uintptr_t>(p);
    void* raw = std::atomic_ref<void*>(*raw_slot(at)).load(std::memory_order_acquire);
    g_memory_live.fetch_sub(reinterpret_cast<const std::uint64_t*>(at)[-2], std::memory_order_relaxed);
    std::free(raw);
}
void diag_emit(std::int32_t severity, const char* subsystem, const char* text, std::uint32_t n) {
    const int sv = severity < 0 ? 0 : severity > 4 ? 4 : severity;
    const core::GameLineScope own;
    core::emit(static_cast<core::Severity>(sv), name_text(name_id(subsystem != nullptr ? subsystem : "script")),
               std::string_view(text != nullptr ? text : "", text != nullptr ? n : 0));
}
struct Faults {
    std::mutex mutex;
    ScriptFaults faults;
    std::vector<std::pair<const JageSim*, std::uint32_t>> systems;  // a system is one fault however many workers saw it throw
};
Faults& faults() {
    static auto* f = new Faults();
    return *f;
}
constexpr std::size_t kFaultsKept = 8;
void script_fault(JageSim* sim, std::uint32_t system, const char* text, std::uint32_t n) {
    Faults& f = faults();
    const std::lock_guard lock(f.mutex);
    if (system != std::numeric_limits<std::uint32_t>::max()) {
        const std::pair<const JageSim*, std::uint32_t> key{sim, system};
        if (std::find(f.systems.begin(), f.systems.end(), key) != f.systems.end()) return;
        f.systems.push_back(key);
    }
    ++f.faults.count;
    if (f.faults.first.size() < kFaultsKept) f.faults.first.emplace_back(text != nullptr ? text : "", text != nullptr ? n : 0);
}
constinit thread_local bool t_emitting_fault = false;
// marks the emitting thread while a fault's own diagnostic goes through the sinks
struct FaultEmission {
    FaultEmission() noexcept { t_emitting_fault = true; }
    ~FaultEmission() { t_emitting_fault = false; }
    FaultEmission(const FaultEmission&) = delete;
    FaultEmission& operator=(const FaultEmission&) = delete;
};
void script_fault_emit(JageSim* sim, std::uint32_t system, const char* subsystem, const char* line, std::uint32_t line_length, const char* detail, std::uint32_t detail_length) {
    script_fault(sim, system, line, line_length);
    const FaultEmission scope;
    const core::GameLineScope own;
    core::emit(core::Severity::Error, name_text(name_id(subsystem != nullptr ? subsystem : "script")), std::string_view(detail != nullptr ? detail : "", detail != nullptr ? detail_length : 0));
}
std::uint32_t profile_name(const char* text, std::uint32_t n) { return name_id(std::string_view(text != nullptr ? text : "", text != nullptr ? n : 0)); }
void profile_begin(std::uint32_t id) { core::begin_zone(name_text(id), "script"); }
void profile_end() { core::end_zone(); }
void profile_counter(std::uint32_t id, std::int64_t v) { core::counter(name_text(id), "script", v); }
std::int64_t time_ns() { return core::now(); }
namespace {
std::atomic<std::int64_t> g_host_clock{-1};
std::mutex& entropy_mutex() {
    static auto* m = new std::mutex();
    return *m;
}
std::uint64_t g_entropy_state = 0;
constexpr std::uint64_t kEntropySeed = 0x5EED5EED5EED5EEDull;
std::atomic<std::int64_t> g_host_origin{0};   // and a fixed-rate run's from its first frame
}
// real time counts from the process start (Unity's realtimeSinceStartup), on a clock no static initialiser has to set first
std::int64_t realtime_ns() { const std::int64_t host = host_clock(); return host >= 0 ? host - g_host_origin.load(std::memory_order_relaxed) : platform::monotonic_ns() - platform::process_start_ns(); }
// the system's secure generator; a fixed-rate run (jage play --fixed-hz) replays the same, so it draws a fixed SplitMix64 stream
void entropy_fill(std::uint8_t* out, std::uint32_t length) {
    if (out == nullptr) return;
    if (host_clock() >= 0) {
        std::lock_guard lock(entropy_mutex());
        for (std::uint32_t i = 0; i < length; i += 8) {
            std::uint64_t z = (g_entropy_state += 0x9E3779B97F4A7C15ull);
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
            z ^= z >> 31;
            for (std::uint32_t k = 0; k < 8 && i + k < length; ++k) out[i + k] = static_cast<std::uint8_t>(z >> (8 * k));
        }
        return;
    }
    std::random_device device;
    for (std::uint32_t i = 0; i < length; i += 4) {
        const std::uint32_t v = device();
        for (std::uint32_t k = 0; k < 4 && i + k < length; ++k) out[i + k] = static_cast<std::uint8_t>(v >> (8 * k));
    }
}
void managed_world_end(ecs::World& world) {
    queries_world_end(world.id());
    command_registry().world_end(world.id());
    (void)managed_control(JAGE_CONTROL_WORLD_END, static_cast<std::int64_t>(reinterpret_cast<std::intptr_t>(&world)));
}
const schema::Registration managed_world_hook{[] { ecs::on_world_destroy(&managed_world_end); }};
void managed_attach(JageControlFn fn) {
    g_control.store(fn);
    g_last_device_epoch.store(platform::device_epoch(), std::memory_order_relaxed);
}
void managed_report(const JageGcStats* st) {
    if (st == nullptr) return;
    const core::Nanoseconds end = core::now();
    if (st->pause_ns > 0) core::record_zone("gc-pause", "managed", end - st->pause_ns, end);
    core::counter("managed-heap-bytes", "managed", st->heap_bytes);
    core::counter("managed-allocated-bytes", "managed", st->allocated_bytes);
    if (st->gen0 + st->gen1 + st->gen2 != 0) {
        core::counter("gc-gen0", "managed", st->gen0);
        core::counter("gc-gen1", "managed", st->gen1);
        core::counter("gc-gen2", "managed", st->gen2);
        core::counter("gc-pause-ns", "managed", st->pause_ns);
    }
    std::lock_guard lock(gc_mutex());
    ++g_gc.frames;
    g_gc.gen0 += st->gen0;
    g_gc.gen1 += st->gen1;
    g_gc.gen2 += st->gen2;
    g_gc.total_pause_ns += st->pause_ns;
    if (st->max_pause_ns > g_gc.max_pause_ns) g_gc.max_pause_ns = st->max_pause_ns;
    if (st->max_pause_ns > 1'000'000) ++g_gc.pauses_over_1ms;
    g_gc.allocated_bytes += st->allocated_bytes;
    if (g_gc.heap_first < 0) g_gc.heap_first = st->heap_bytes;
    g_gc.heap_last = st->heap_bytes;
    if (st->heap_bytes > g_gc.heap_max) g_gc.heap_max = st->heap_bytes;
}

// Simulation time: values of one simulation, not of the process (chapter 17)
void sim_set_capture_framerate(JageSim* s, std::uint32_t hz) { s->sim->set_capture_framerate(hz); }
std::uint32_t sim_capture_framerate(JageSim* s) { return s->sim->capture_framerate(); }
std::uint64_t sim_frames(JageSim* s) { return s->sim->stats().frames; }
double sim_elapsed(JageSim* s) { return s->sim->elapsed_seconds(); }
double sim_time_scale(JageSim* s) { return s->sim->time_scale(); }
std::int32_t sim_set_time_scale(JageSim* s, double scale) { return s->sim->set_time_scale(scale) ? 1 : 0; }
double sim_frame_seconds(JageSim* s) { return s->sim->frame_seconds(); }
void sim_present(JageSim* s, std::int64_t real_ns) { s->sim->present(real_ns); }

// A service the build does not carry (the bindings of chapter 22 fill these in): reported once per function, answers 0.
void report_missing(std::size_t offset) {
    static std::mutex mutex;
    static std::vector<bool> reported;
    const std::size_t index = (offset - offsetof(JageApi, abi_version)) / sizeof(void*);
    {
        std::lock_guard lock(mutex);
        if (reported.size() <= index) reported.resize(index + 1, false);
        if (reported[index]) return;
        reported[index] = true;
    }
    const std::span<const AbiFunction> fns = abi_functions();
    const std::string_view name = index < fns.size() ? fns[index].name : std::string_view("?");
    if (name.starts_with("net_")) core::emit(core::Severity::Error, "scripting", std::string(name) + ": this build carries no replication");
    else if (name.starts_with("audio_")) core::emit(core::Severity::Error, "scripting", std::string(name) + ": this build carries no audio (the server profile has none)");
    else if (name.starts_with("anim_")) core::emit(core::Severity::Error, "scripting", std::string(name) + ": this build carries no animation");
    else if (name.starts_with("physics_")) core::emit(core::Severity::Error, "scripting", std::string(name) + ": this build carries no physics");
    else if (name.starts_with("spline_")) core::emit(core::Severity::Error, "scripting", std::string(name) + ": this build carries no splines");
    else if (name.starts_with("nav_")) core::emit(core::Severity::Error, "scripting", std::string(name) + ": this build carries no navigation");
    else if (name.starts_with("player_")) core::emit(core::Severity::Error, "scripting", std::string(name) + ": this build carries no player");
    else if (name.starts_with("ar_")) core::emit(core::Severity::Error, "scripting", std::string(name) + ": this build carries no AR");
    else if (name.starts_with("character_")) core::emit(core::Severity::Error, "scripting", std::string(name) + ": no module provides this call");
    else if (name.starts_with("water_") || name.starts_with("ocean_")) core::emit(core::Severity::Error, "scripting", std::string(name) + ": this build carries no water");
    else if (name.starts_with("weather_") || name.starts_with("sky_")) core::emit(core::Severity::Error, "scripting", std::string(name) + ": this build carries no weather");
    else if (name.starts_with("tween_")) core::emit(core::Severity::Error, "scripting", std::string(name) + ": this build carries no tweens");
    else if (name.starts_with("kv_") || name.starts_with("save_") || name.starts_with("account_") || name.starts_with("zone_")) core::emit(core::Severity::Error, "scripting", std::string(name) + ": this build carries no persistence");
    else core::emit(core::Severity::Error, "scripting", std::string(name) + ": this build carries no engine services (the server profile has no UI, input, scenes, assets or renderer)");
}
template <typename F, std::size_t Offset> struct Missing;
template <typename R, typename... A, std::size_t Offset> struct Missing<R (*)(A...), Offset> {
    static R call(A...) {
        report_missing(Offset);
        if constexpr (!std::is_void_v<R>) return R{};
    }
};
// installing a dispatcher no step of the build will call is harmless: the runtime's start installs it silently
void missing_tween_set_dispatch(JageTweenDispatchFn) {}
void missing_tween_stage_set_dispatch(JageTweenDispatchFn, JageTweenManagedFn) {}
template <typename F, std::size_t Offset> struct MissingSnapshot;
template <typename R, typename... A, std::size_t Offset> struct MissingSnapshot<R (*)(A...), Offset> {
    static R call(A... a) {
        auto* out = std::get<sizeof...(A) - 1>(std::tuple{a...});
        if (out != nullptr) *out = nullptr;
        return Missing<R (*)(A...), Offset>::call(a...);
    }
};
// a keyed lookup in a build without its service finds no key: the absent value (UINT32_MAX, -1), never an empty text
template <typename... A> constexpr bool last_is_owned_text() {
    if constexpr (sizeof...(A) == 0) return false;
    else {
        using Last = std::tuple_element_t<sizeof...(A) - 1, std::tuple<A...>>;
        return std::is_pointer_v<Last> && std::is_pointer_v<std::remove_pointer_t<Last>>;
    }
}
template <typename F, std::size_t Offset> struct MissingKey;
template <typename R, typename... A, std::size_t Offset> struct MissingKey<R (*)(A...), Offset> {
    static R call(A... a) {
        if constexpr (last_is_owned_text<A...>()) (void)MissingSnapshot<R (*)(A...), Offset>::call(a...);
        else (void)Missing<R (*)(A...), Offset>::call(a...);
        return static_cast<R>(-1);
    }
};
// the rows whose documented none-value is -1 or 0xFFFFFFFF answer it in a build without their service
#define JAGE_ABSENT_VALUE_ROWS(X) \
    X(prefs_get) X(prefs_get_snapshot) X(loc_localize) X(loc_localize_snapshot) X(kv_get) X(kv_get_snapshot) X(ui_element_attribute) \
    X(ui_element_attribute_snapshot) X(ui_element_inline_style) X(ui_element_inline_style_snapshot) X(ui_element_custom_style) X(ui_element_custom_style_snapshot) X(input_add_gamepad) X(input_add_gamepad_class) X(input_add_joystick) X(audio_bus_find) \
    X(anim_parameter) X(anim_layer) X(app_loading_progress) X(loc_localize_with_snapshot) X(loc_parameter_names_snapshot)
// a build without audio refuses a parameter's definition and knows no parameter, as the contract's failure values say
std::int32_t missing_parameter_define(const char*, std::uint32_t, float, float, float) { report_missing(offsetof(JageApi, audio_parameter_define)); return -1; }
double missing_parameter_get(const char*, std::uint32_t, std::uint32_t) { report_missing(offsetof(JageApi, audio_parameter_get)); return std::numeric_limits<double>::quiet_NaN(); }
std::uint32_t missing_loc_resolve_asset_snapshot(const char*, std::uint32_t, std::uint32_t, std::uint64_t* asset_id, std::uint32_t* flags, char** text) {
    report_missing(offsetof(JageApi, loc_resolve_asset_snapshot));
    if (asset_id != nullptr) *asset_id = 0;
    if (flags != nullptr) *flags = 0;
    if (text != nullptr) *text = nullptr;
    return 0xFFFFFFFFu;
}
std::uint64_t missing_audio_clip_load_file(const char*, std::uint32_t, char** error_out, std::uint32_t* error_length) {
    report_missing(offsetof(JageApi, audio_clip_load_file));
    if (error_out != nullptr) *error_out = nullptr;
    if (error_length != nullptr) *error_length = 0;
    if (error_out != nullptr && error_length != nullptr) {
        static constexpr std::string_view kMessage = "this build carries no audio";
        if (void* buf = memory_alloc(kMessage.size(), 1)) {
            std::memcpy(buf, kMessage.data(), kMessage.size());
            *error_out = static_cast<char*>(buf);
            *error_length = static_cast<std::uint32_t>(kMessage.size());
        }
    }
    return 0;
}
std::uint64_t missing_input_device_state(std::uint32_t kind) {
    report_missing(offsetof(JageApi, input_device_state));
    return kind == JAGE_DEVICE_ACTIVE_GAMEPAD ? 0xFFFFFFFFu : 0;
}
// a process without the networked worlds streams none, which is an answer and no missing service
std::uint32_t streamed_none(JageWorld*, std::uint32_t* state, char** text) {
    if (state != nullptr) std::fill_n(state, 3, 0u);
    if (text != nullptr) *text = nullptr;
    return 0;
}
std::int32_t stub_annotate_available() { return 0; }
std::int32_t stub_annotate_open(std::uint32_t) { return static_cast<std::int32_t>(JAGE_ANNOTATE_REFUSED); }
std::int32_t stub_annotate_capture(const char*, std::uint32_t, std::uint32_t) { return static_cast<std::int32_t>(JAGE_ANNOTATE_REFUSED); }
std::uint32_t stub_annotate_event(std::uint32_t*, char*, std::uint32_t) { return 0u; }
// A script that reads the profiler is a consumer from its first read to the end of the process: a built player records, and times the GPU,
// only from then on (manual 02, "Consumers"); the first reads answer -1 until a frame has recorded.
void attach_script_consumer() noexcept {
    static const bool attached = [] { core::profiler_attach(); return true; }();
    (void)attached;
}
// Profiler reads (ProfilerRecorder, frame times): the newest sample of a name in the rings, every thread.
std::int64_t profile_value(const char* text, std::uint32_t n, std::uint32_t kind) {
    const std::string_view name(text != nullptr ? text : "", text != nullptr ? n : 0);
    if (kind == JAGE_PROFILE_MEMORY) {
        if (name == "footprint") return static_cast<std::int64_t>(platform::resident_bytes());
        if (name == "footprint-peak") return static_cast<std::int64_t>(platform::peak_resident_bytes());
        return name == "heap" ? static_cast<std::int64_t>(core::memory_totals().heap_in_use) : -1;
    }
    attach_script_consumer();
    return core::latest_value(name, kind == JAGE_PROFILE_COUNTER);
}
// the built game's identity: empty in the editor and an unbuilt run
std::uint32_t game_build_id(scripting::TextOutput out) { return out.copy(core::game_identity().build); }
std::uint32_t game_content_id(scripting::TextOutput out) { return out.copy(core::game_identity().content); }
std::uint32_t game_code_id(scripting::TextOutput out) { return out.copy(core::game_identity().code); }
std::uint32_t profile_names(scripting::TextOutput out) {
    attach_script_consumer();
    const core::Capture c = core::capture();
    std::vector<std::string_view> names;
    for (const core::Zone& z : c.zones) names.push_back(z.name);
    for (const core::CounterSample& s : c.counters) names.push_back(s.name);
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    std::string text;
    for (const std::string_view nm : names) { text += nm; text += '\n'; }
    return out.copy(text);
}

struct NativeLibraries {
    std::mutex mutex;
    NativeLibraryRule rule;
    std::vector<std::pair<std::string, std::unique_ptr<platform::Library>>> loaded;  // by the file opened; the handle is the index + 1
};
NativeLibraries& native_libraries() {
    static NativeLibraries* n = new NativeLibraries;  // never closed: code of a library may run until the process ends
    return *n;
}

std::uint64_t abi_native_library_open(const char* name, std::uint32_t length, char* error, std::uint32_t capacity) {
    std::string why;
    const std::uint64_t h = open_native_library(std::string_view(name != nullptr ? name : "", name != nullptr ? length : 0), why);
    if (h == 0 && error != nullptr && capacity > 0) {
        const std::size_t n = std::min<std::size_t>(why.size(), capacity - 1);
        std::memcpy(error, why.data(), n);
        error[n] = '\0';
    }
    return h;
}
void* abi_native_library_symbol(std::uint64_t library, const char* name, std::uint32_t length) {
    return native_library_symbol(library, std::string_view(name != nullptr ? name : "", name != nullptr ? length : 0));
}
void* abi_native_library_listed(const char* name, std::uint32_t length) {
    return native_library_listed(std::string_view(name != nullptr ? name : "", name != nullptr ? length : 0));
}

struct PackageClosure {
    std::mutex mutex;
    std::string lines;
};
PackageClosure& package_closure_text() {
    static PackageClosure c;
    return c;
}
std::uint32_t abi_packages_closure(char* out, std::uint32_t capacity) {
    const std::string lines = package_closure();
    if (out != nullptr && capacity >= lines.size()) std::memcpy(out, lines.data(), lines.size());
    return static_cast<std::uint32_t>(lines.size());
}

std::uint32_t service_none(std::uint32_t) { return 0; }
bool (*g_quit_source)() noexcept = nullptr;
void (*g_run_end)() = nullptr;
void services_idle(float) {}

std::int32_t content_hash_compute(const std::uint8_t* data, std::uint32_t length, std::uint64_t* out) {
    if (out == nullptr || (data == nullptr && length != 0)) return 0;
    const core::ContentHash hash = core::content_hash(std::span<const std::uint8_t>(data, length));
    out[0] = hash.high;
    out[1] = hash.low;
    return 1;
}

void* content_hash_create() { return new (std::nothrow) core::Sha256Stream; }

std::int32_t content_hash_append(void* stream, const std::uint8_t* data, std::uint32_t length) {
    if (stream == nullptr || (data == nullptr && length != 0)) return 0;
    static_cast<core::Sha256Stream*>(stream)->update(std::span<const std::uint8_t>(data, length));
    return 1;
}

std::int32_t content_hash_finish(const void* stream, std::uint64_t* out) {
    if (stream == nullptr || out == nullptr) return 0;
    auto copy = *static_cast<const core::Sha256Stream*>(stream);
    const core::ContentHash hash = core::ContentHash::from_sha256(copy.finish());
    out[0] = hash.high;
    out[1] = hash.low;
    return 1;
}

std::int32_t content_hash_reset(void* stream) {
    if (stream == nullptr) return 0;
    *static_cast<core::Sha256Stream*>(stream) = core::Sha256Stream{};
    return 1;
}

void content_hash_destroy(void* stream) { delete static_cast<core::Sha256Stream*>(stream); }

constexpr JageApi make_table() {
    JageApi t{};
    t.version = JAGE_ABI_VERSION;
    t.size = sizeof(JageApi);
    t.abi_version = &abi_version;
    t.world_create = &world_create;
    t.world_destroy = &world_destroy;
    t.world_entity_count = &world_entity_count;
    t.world_tick = &world_tick;
    t.world_hash = &world_hash;
    t.world_playback = &world_playback;
    t.world_commands = &world_commands;
    t.world_live_slot = &abi_world_live_slot;
    t.world_snapshot_write = &world_snapshot_write;
    t.world_snapshot_read = &world_snapshot_read;
    t.entity_create = &entity_create;
    t.entity_destroy = &entity_destroy;
    t.entity_destroy_subtree = &entity_destroy_subtree;
    t.entity_alive = &entity_alive;
    t.entity_instantiate = &entity_instantiate;
    t.entity_set_enabled = &entity_set_enabled;
    t.entity_enabled = &entity_enabled;
    t.entity_visual_ready = &entity_visual_ready;
    t.assets_bind = &assets_bind;
    t.assets_bind_state = &assets_bind_state;
    t.assets_bind_release = &assets_bind_release;
    t.load_ready = [](JageWorld*, std::uint32_t, std::uint64_t, double, double, std::uint32_t) -> std::uint32_t { return 1; };
    t.asset_bound = &asset_bound;
    t.entity_types = &entity_types;
    t.component_add = &component_add;
    t.component_remove = &component_remove;
    t.component_has = &component_has;
    t.component_get = &component_get;
    t.component_read = &component_read;
    t.component_set = &component_set;
    t.singleton = &singleton;
    t.buffer_data = &abi_buffer_data;
    t.buffer_resize = &abi_buffer_resize;
    t.jage_buffer_version = &script_buffer_version;
    t.jage_math_sin = &core::detmath::sin;
    t.jage_math_cos = &core::detmath::cos;
    t.jage_math_tan = &core::detmath::tan;
    t.jage_math_asin = &core::detmath::asin;
    t.jage_math_acos = &core::detmath::acos;
    t.jage_math_atan = &core::detmath::atan;
    t.jage_math_atan2 = &core::detmath::atan2;
    t.jage_math_pow = &core::detmath::pow;
    t.jage_math_exp = &core::detmath::exp;
    t.jage_math_log = &core::detmath::log;
    t.jage_math_log2 = &core::detmath::log2;
    t.script_buffer_resize = &script_buffer_resize;
    t.hierarchy_set_parent = &hierarchy_set_parent;
    t.hierarchy_parent = &hierarchy_parent;
    t.hierarchy_children = &hierarchy_children;
    t.hierarchy_depth = &hierarchy_depth;
    t.query_create = &query_create;
    t.query_destroy = &query_destroy;
    t.query_chunk_count = &query_chunk_count;
    t.query_chunk = &query_chunk;
    t.query_rows_changed = &query_rows_changed;
    t.query_entity_count = &query_entity_count;
    t.chunk_count = &chunk_count;
    t.chunk_entities = &chunk_entities;
    t.chunk_column = &chunk_column;
    t.chunk_column_read = &chunk_column_read;
    t.chunk_enabled = &chunk_enabled;
    t.chunk_change_version = &chunk_change_version;
    t.cmd_create = &cmd_create;
    t.cmd_destroy = &cmd_destroy;
    t.cmd_add = &cmd_add;
    t.cmd_remove = &cmd_remove;
    t.cmd_set = &cmd_set;
    t.cmd_set_enabled = &cmd_set_enabled;
    t.type_register = &type_register;
    t.type_size = &type_size;
    t.type_align = &type_align;
    t.type_layout = &type_layout;
    t.intern = &intern;
    t.intern_text = &intern_text;
    t.sim_create = &sim_create;
    t.sim_destroy = &sim_destroy;
    t.sim_world = &sim_world;
    t.sim_add_system = &sim_add_system;
    t.sim_remove_system = &sim_remove_system;
    t.sim_frame = &sim_frame;
    t.sim_run = &sim_run;
    t.sim_run_until = &sim_run_until;
    t.sim_run_until_utc = &sim_run_until_utc;
    t.sim_run_paced = &sim_run_paced;
    t.sim_step_once = &sim_step_once;
    t.sim_pause = &sim_pause;
    t.sim_set_pace = &sim_set_pace;
    t.sim_set_scale = &sim_set_scale;
    t.sim_stop_at = &sim_stop_at;
    t.sim_stop_at_utc = &sim_stop_at_utc;
    t.sim_state = &sim_state;
    t.sim_restore = &sim_restore;
    t.sim_step = &sim_step;
    t.sim_now = &sim_now;
    t.managed_alloc = &managed_alloc;
    t.jobs_parallel_for = &jobs_parallel_for;
    t.jobs_worker_count = &jobs_worker_count;
    t.jobs_current_worker = &jobs_current_worker;
    t.native_library_listed = &abi_native_library_listed;
    t.packages_closure = &abi_packages_closure;
    t.memory_alloc = &memory_alloc;
    t.memory_free = &memory_free;
    t.diag_emit = &diag_emit;
    t.script_fault = &script_fault;
    t.script_fault_emit = &script_fault_emit;
    t.profile_name = &profile_name;
    t.profile_begin = &profile_begin;
    t.profile_end = &profile_end;
    t.profile_counter = &profile_counter;
    t.time_ns = &time_ns;
    t.realtime_ns = &realtime_ns;
    t.entropy_fill = &entropy_fill;
    t.managed_attach = &managed_attach;
    t.managed_report = &managed_report;
    t.system_declare = &system_declare;
#define JAGE_SERVICE_STUB(ret, name, params, doc) t.name = &Missing<decltype(t.name), offsetof(JageApi, name)>::call;
    JAGE_ABI_SERVICES(JAGE_SERVICE_STUB)
    JAGE_ABI_NET(JAGE_SERVICE_STUB)
    JAGE_ABI_AUTHORITY(JAGE_SERVICE_STUB)
    JAGE_ABI_INPUT_HISTORY(JAGE_SERVICE_STUB)
    JAGE_ABI_AUDIO(JAGE_SERVICE_STUB)
    JAGE_ABI_AUDIO_RESIDENT(JAGE_SERVICE_STUB)
    JAGE_ABI_AUDIO_PARAMETERS(JAGE_SERVICE_STUB)
    JAGE_ABI_ANIM(JAGE_SERVICE_STUB)
    JAGE_ABI_CHARACTER(JAGE_SERVICE_STUB)
    JAGE_ABI_PERSIST(JAGE_SERVICE_STUB)
    JAGE_ABI_DRAWS(JAGE_SERVICE_STUB)
    JAGE_ABI_PLAYER(JAGE_SERVICE_STUB)
    JAGE_ABI_PLAYER_PRESENT(JAGE_SERVICE_STUB)
#define JAGE_SNAPSHOT_STUB(ret, name, params, doc) t.name = &MissingSnapshot<decltype(t.name), offsetof(JageApi, name)>::call;
    JAGE_ABI_TEXT_SNAPSHOTS(JAGE_SNAPSHOT_STUB)
    JAGE_ABI_APP_PATHS(JAGE_SNAPSHOT_STUB)
    JAGE_ABI_ASSET_NAME(JAGE_SNAPSHOT_STUB)
#undef JAGE_SNAPSHOT_STUB
    JAGE_ABI_PHYSICS_QUERIES(JAGE_SERVICE_STUB)
    JAGE_ABI_UI_INTERACTION(JAGE_SERVICE_STUB)
    JAGE_ABI_TOUCH(JAGE_SERVICE_STUB)
    JAGE_SERVICE_STUB(uint64_t, audio_clip_asset, (uint64_t clip), "")
    JAGE_ABI_UPDATES(JAGE_SERVICE_STUB)
    JAGE_ABI_QUALITY(JAGE_SERVICE_STUB)
    JAGE_ABI_RENDER_APPENDED(JAGE_SERVICE_STUB)
    JAGE_ABI_RENDER_OVERRIDES(JAGE_SERVICE_STUB)
    JAGE_ABI_TEXTURE_DRAW(JAGE_SERVICE_STUB)
    JAGE_ABI_MATERIAL_DRAW(JAGE_SERVICE_STUB)
    JAGE_ABI_TWEEN(JAGE_SERVICE_STUB)
    JAGE_ABI_TWEEN_STAGE(JAGE_SERVICE_STUB)
    t.tween_set_dispatch = &missing_tween_set_dispatch;
    t.tween_stage_set_dispatch = &missing_tween_stage_set_dispatch;
    JAGE_ABI_AUDIO_APPENDED(JAGE_SERVICE_STUB)
    JAGE_ABI_INPUT_REBIND(JAGE_SERVICE_STUB)
    JAGE_ABI_INPUT_DEVICES(JAGE_SERVICE_STUB)
    JAGE_ABI_PEN(JAGE_SERVICE_STUB)
    JAGE_ABI_UI_DOCUMENT_NAME(JAGE_SERVICE_STUB)
    JAGE_ABI_UI_NAVIGATION(JAGE_SERVICE_STUB)
    JAGE_ABI_ACHIEVEMENTS(JAGE_SERVICE_STUB)
    JAGE_ABI_VEGETATION(JAGE_SERVICE_STUB)
    JAGE_ABI_SEQUENCE(JAGE_SERVICE_STUB)
    JAGE_ABI_TERRAIN_LAYER(JAGE_SERVICE_STUB)
    JAGE_ABI_INPUT_CONTROLS(JAGE_SERVICE_STUB)
    JAGE_ABI_LAN(JAGE_SERVICE_STUB)
    JAGE_ABI_PEN_TABLET(JAGE_SERVICE_STUB)
#undef JAGE_SERVICE_STUB
    t.scene_streamed_world = &streamed_none;
    t.annotate_available = &stub_annotate_available;
    t.annotate_open = &stub_annotate_open;
    t.annotate_capture = &stub_annotate_capture;
    t.annotate_event = &stub_annotate_event;
    t.audio_parameter_define = &missing_parameter_define;
    t.audio_parameter_get = &missing_parameter_get;
    t.audio_clip_load_file = &missing_audio_clip_load_file;
    t.loc_resolve_asset_snapshot = &missing_loc_resolve_asset_snapshot;
    t.input_device_state = &missing_input_device_state;
    t.service_available = &service_none;
    t.services_frame = &services_idle;
    t.sim_set_capture_framerate = &sim_set_capture_framerate;
    t.sim_capture_framerate = &sim_capture_framerate;
    t.sim_frames = &sim_frames;
    t.sim_elapsed = &sim_elapsed;
    t.sim_time_scale = &sim_time_scale;
    t.sim_set_time_scale = &sim_set_time_scale;
    t.sim_frame_seconds = &sim_frame_seconds;
    t.sim_present = &sim_present;
    t.sim_frame_composed = &frame_composed;
    t.profile_value = &profile_value;
    t.app_build_id_snapshot = &scripting::TextCalls<&game_build_id>::snapshot;
    t.app_content_id_snapshot = &scripting::TextCalls<&game_content_id>::snapshot;
    t.app_code_id_snapshot = &scripting::TextCalls<&game_code_id>::snapshot;
    t.profile_names = &scripting::TextCalls<&profile_names>::copy;
    t.profile_names_snapshot = &scripting::TextCalls<&profile_names>::snapshot;
    t.cmd_set_in_place = &cmd_set_in_place;
    t.cmd_instantiate = &cmd_instantiate;
    t.entity_set_component_enabled = &entity_set_component_enabled;
    t.entity_component_enabled = &entity_component_enabled;
    t.chunk_component_enabled = &chunk_component_enabled;
    t.chunk_set_component_enabled = &chunk_set_component_enabled;
    t.chunk_row_word = &chunk_row_word;
    t.chunk_shared_value = &chunk_shared_value;
    t.cmd_set_component_enabled = &cmd_set_component_enabled;
    t.cmd_set_shared = &cmd_set_shared;
    t.cmd_remove_shared = &cmd_remove_shared;
    t.entity_set_shared = &entity_set_shared;
    t.entity_remove_shared = &entity_remove_shared;
    t.entity_shared_value = &entity_shared_value;
    t.query_create_filtered = &query_create_filtered;
    t.query_set_shared_filter = &query_set_shared_filter;
    t.query_any = &query_any;
    t.query_set_enabled = &query_set_enabled;
    t.query_set_component_enabled = &query_set_component_enabled;
    t.query_destroy_entities = &query_destroy_entities;
    t.chunk_entity_enabled = &chunk_entity_enabled;
    t.sim_add_system_filtered = &sim_add_system_filtered;
    t.native_library_open = &abi_native_library_open;
    t.native_library_symbol = &abi_native_library_symbol;
    t.migration_register = &migration_register;
    t.inspector_method_register = &inspector_method_register;
#define JAGE_CONTENT_HASH_ENTRY(ret, name, params, doc) t.name = &name;
    JAGE_ABI_CONTENT_HASH(JAGE_CONTENT_HASH_ENTRY)
#undef JAGE_CONTENT_HASH_ENTRY
#define JAGE_KEY_STUB(name) t.name = &MissingKey<decltype(t.name), offsetof(JageApi, name)>::call;
    JAGE_ABSENT_VALUE_ROWS(JAGE_KEY_STUB)
#undef JAGE_KEY_STUB
    // every entry no subsystem of this build provides reports the absent service instead of a null call
#define JAGE_ABSENT_STUB(ret, name, params, doc) if (t.name == nullptr) t.name = &Missing<decltype(t.name), offsetof(JageApi, name)>::call;
    JAGE_ABI_FUNCTIONS(JAGE_ABSENT_STUB)
#undef JAGE_ABSENT_STUB
    return t;
}

enum AbiSlot : std::size_t {
#define JAGE_ABI_SLOT_ENUM(ret, name, params, doc) kSlot_##name,
    JAGE_ABI_FUNCTIONS(JAGE_ABI_SLOT_ENUM)
#undef JAGE_ABI_SLOT_ENUM
    kAbiSlotCount
};
using ErasedAbiFn = void (*)();
std::array<std::atomic<ErasedAbiFn>, kAbiSlotCount>& real_abi_fns() {
    static auto* fns = new std::array<std::atomic<ErasedAbiFn>, kAbiSlotCount>{};
    return *fns;
}
void report_dead_world(std::size_t slot, JageWorld* w) {
    const std::span<const AbiFunction> fns = abi_functions();
    const std::string_view name = slot < fns.size() ? fns[slot].name : std::string_view("?");
    core::emit(core::Severity::Error, "scripting", std::string(name) + ": " + (w == nullptr ? "null world handle" : "the world was destroyed"));
}
template <std::size_t Offset, typename R, typename... Args>
bool is_absent_stub(R (*fn)(Args...)) noexcept {
    if (fn == &Missing<R (*)(Args...), Offset>::call) return true;
    if constexpr (last_is_owned_text<Args...>()) {
        if (fn == &MissingSnapshot<R (*)(Args...), Offset>::call) return true;
    }
    if constexpr (std::is_integral_v<R>) {
        if (fn == &MissingKey<R (*)(Args...), Offset>::call) return true;
    }
    return false;
}
template <typename Fn, std::size_t Slot, bool AllowNull> struct WorldGuard;
template <typename R, typename... Args, std::size_t Slot, bool AllowNull>
struct WorldGuard<R (*)(Args...), Slot, AllowNull> {
    static constexpr bool kHasWorld = (std::is_same_v<Args, JageWorld*> || ...);
    static bool ok(JageWorld* w) {
        if constexpr (AllowNull) {
            if (w == nullptr) return true;
        }
        if (ecs::world_alive(w)) return true;
        report_dead_world(Slot, w);
        return false;
    }
    template <typename T> static bool ok(const T&) noexcept { return true; }
    static R call(Args... args) {
        if (!(ok(args) && ...)) {
            if constexpr (!std::is_void_v<R>) return R{};
            else return;
        }
        const auto real = reinterpret_cast<R (*)(Args...)>(real_abi_fns()[Slot].load(std::memory_order_acquire));
        return real(args...);
    }
};
void wrap_world_entries(JageApi& t) {
    auto& reals = real_abi_fns();
#define JAGE_WRAP_WORLD(ret, name, params, doc)                                                                                       if constexpr (WorldGuard<decltype(t.name), kSlot_##name, false>::kHasWorld && kSlot_##name != kSlot_world_live_slot) {                constexpr bool kAllowNull = (kSlot_##name == kSlot_player_present_world || kSlot_##name == kSlot_voice_chat || kSlot_##name == kSlot_physics_gravity || kSlot_##name == kSlot_module_request || kSlot_##name == kSlot_module_request_snapshot);                     using Guard = WorldGuard<decltype(t.name), kSlot_##name, kAllowNull>;                                                             if (t.name != nullptr && t.name != &Guard::call && !is_absent_stub<offsetof(JageApi, name)>(t.name)) {                                reals[kSlot_##name].store(reinterpret_cast<ErasedAbiFn>(t.name), std::memory_order_release);                                      t.name = &Guard::call;                                                                                                        }                                                                                                                             }
    JAGE_ABI_FUNCTIONS(JAGE_WRAP_WORLD)
#undef JAGE_WRAP_WORLD
}

JageApi& table() {
    static JageApi t = [] {
        JageApi made = make_table();
        fill_java(made);
        fill_speech_rows(made);
        fill_share_rows(made);
        fill_haptics_rows(made);
        fill_process_rows(made);
        fill_text_format_rows(made);
        wrap_world_entries(made);
        made.layout = abi_layout();
        return made;
    }();
    return t;
}

}  // namespace

bool quit_requested() noexcept { return g_quit_source != nullptr && g_quit_source(); }
void set_quit_source(bool (*source)() noexcept) noexcept { g_quit_source = source; }
void end_run() { if (g_run_end != nullptr) g_run_end(); }
void set_run_end(void (*hook)()) noexcept { g_run_end = hook; }

std::size_t query_registry_slots() noexcept {
    QueryRegistry& r = query_registry();
    std::lock_guard lock(r.mutex);
    return r.slots.size();
}

std::size_t query_registry_live() noexcept {
    QueryRegistry& r = query_registry();
    std::lock_guard lock(r.mutex);
    return r.live_queries;
}

ecs::CommandBuffer* live_commands(JageCommands* b, std::string_view entry) {
    if (command_registry().alive(b)) return reinterpret_cast<ecs::CommandBuffer*>(b);
    core::emit(core::Severity::Error, "scripting", std::string(entry) + ": " + (b == nullptr ? "null command buffer" : "the world was destroyed"));
    return nullptr;
}

const JageApi& api() noexcept { return table(); }
std::span<const std::string_view> absent_value_rows() noexcept {
#define JAGE_ROW_NAME(name) std::string_view(#name),
    static constexpr std::string_view names[] = {JAGE_ABSENT_VALUE_ROWS(JAGE_ROW_NAME) std::string_view("loc_resolve_asset_snapshot")};
#undef JAGE_ROW_NAME
    return names;
}
void provide(void (*fill)(JageApi& table)) {
    JageApi& t = table();
    fill(t);
    wrap_world_entries(t);
}
std::vector<std::string_view> unprovided_rows() {
    const JageApi& t = table();
    std::vector<std::string_view> rows;
#define JAGE_UNPROVIDED(ret, name, params, doc) if (t.name == &Missing<decltype(t.name), offsetof(JageApi, name)>::call) rows.emplace_back(#name);
    JAGE_ABI_FUNCTIONS(JAGE_UNPROVIDED)
#undef JAGE_UNPROVIDED
#define JAGE_UNPROVIDED_SNAPSHOT(ret, name, params, doc) if (t.name == &MissingSnapshot<decltype(t.name), offsetof(JageApi, name)>::call) rows.emplace_back(#name);
    JAGE_ABI_TEXT_SNAPSHOTS(JAGE_UNPROVIDED_SNAPSHOT)
    JAGE_ABI_APP_PATHS(JAGE_UNPROVIDED_SNAPSHOT)
    JAGE_ABI_ASSET_NAME(JAGE_UNPROVIDED_SNAPSHOT)
#undef JAGE_UNPROVIDED_SNAPSHOT
#define JAGE_UNPROVIDED_KEY(name) if (t.name == &MissingKey<decltype(t.name), offsetof(JageApi, name)>::call) rows.emplace_back(#name);
    JAGE_ABSENT_VALUE_ROWS(JAGE_UNPROVIDED_KEY)
#undef JAGE_UNPROVIDED_KEY
    if (t.audio_parameter_define == &missing_parameter_define) rows.emplace_back("audio_parameter_define");
    if (t.audio_parameter_get == &missing_parameter_get) rows.emplace_back("audio_parameter_get");
    if (t.audio_clip_load_file == &missing_audio_clip_load_file) rows.emplace_back("audio_clip_load_file");
    if (t.loc_resolve_asset_snapshot == &missing_loc_resolve_asset_snapshot) rows.emplace_back("loc_resolve_asset_snapshot");
    if (t.input_device_state == &missing_input_device_state) rows.emplace_back("input_device_state");
    if (t.tween_set_dispatch == &missing_tween_set_dispatch) rows.emplace_back("tween_set_dispatch");
    if (t.tween_stage_set_dispatch == &missing_tween_stage_set_dispatch) rows.emplace_back("tween_stage_set_dispatch");
    if (t.service_available == &service_none) rows.emplace_back("service_available");
    if (t.services_frame == &services_idle) rows.emplace_back("services_frame");
    if (t.scene_streamed_world == &streamed_none) rows.emplace_back("scene_streamed_world");
    if (t.annotate_available == &stub_annotate_available) rows.emplace_back("annotate_available");
    if (t.annotate_open == &stub_annotate_open) rows.emplace_back("annotate_open");
    if (t.annotate_capture == &stub_annotate_capture) rows.emplace_back("annotate_capture");
    if (t.annotate_event == &stub_annotate_event) rows.emplace_back("annotate_event");
    JageApi own{};
    fill_process_rows(own);
#define JAGE_UNPROVIDED_OWN(ret, name, params, doc) if (own.name != nullptr && t.name == own.name) rows.emplace_back(#name);
    JAGE_ABI_FUNCTIONS(JAGE_UNPROVIDED_OWN)
#undef JAGE_UNPROVIDED_OWN
    return rows;
}
void on_world_released(void (*hook)(JageWorld* world)) { world_hooks().push_back(hook); }

void set_package_closure(std::string lines) {
    PackageClosure& c = package_closure_text();
    const std::lock_guard lock(c.mutex);
    c.lines = std::move(lines);
}
std::string package_closure() {
    PackageClosure& c = package_closure_text();
    const std::lock_guard lock(c.mutex);
    return c.lines;
}

void set_native_library_rule(NativeLibraryRule rule) {
    NativeLibraries& n = native_libraries();
    const std::lock_guard lock(n.mutex);
    n.rule = std::move(rule);
}

std::uint64_t open_native_library(std::string_view name, std::string& error) {
    if (name.empty() || name.size() > 4096 || name.find('\0') != std::string_view::npos) { error = "a native library is named by a non-empty name or path"; return 0; }
    NativeLibraries& n = native_libraries();
    const std::lock_guard lock(n.mutex);
    std::string opened;
    if (name.find_first_of("/\\") != std::string_view::npos) {
        if (n.rule.names_only) { error = std::string(name) + " is a path: a shipped player loads native libraries of its build by name only"; return 0; }
        opened = platform::canonical_path(name);
        if (opened.empty()) { error = std::string(name) + " does not load: no such file"; return 0; }
    } else {
        opened = !native_library_extension(name).empty() ? std::string(name) : platform::shared_library_name(name);
        const auto listed = std::find_if(n.rule.files.begin(), n.rule.files.end(), [&](const auto& f) { return same_library_file(f.first, opened); });
        if (listed != n.rule.files.end()) opened = listed->second;
        else if (n.rule.names_only) { error = opened + " is no native library of this build"; return 0; }
    }
    for (std::size_t i = 0; i < n.loaded.size(); ++i)
        if (n.loaded[i].first == opened) return i + 1;
    auto library = std::make_unique<platform::Library>();
    if (std::string why; !library->open(opened, why)) { error = opened + " does not load: " + why; return 0; }
    // the same file under another spelling is the library loaded already: the system hands out its handle again
    for (std::size_t i = 0; i < n.loaded.size(); ++i)
        if (n.loaded[i].second->native_handle() == library->native_handle()) return i + 1;
    n.loaded.emplace_back(opened, std::move(library));
    return n.loaded.size();
}

namespace {
constexpr bool kFoldsCase =
#if defined(_WIN32) || defined(__APPLE__)
    true;
#else
    false;
#endif
char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
}  // namespace

std::string_view native_library_extension(std::string_view n) {
    if (n.ends_with(".dylib") || n.ends_with(".so")) return n.substr(n.rfind('.'));
    if (n.size() > 4 && lower(n[n.size() - 4]) == '.' && lower(n[n.size() - 3]) == 'd' && lower(n[n.size() - 2]) == 'l' && lower(n[n.size() - 1]) == 'l') return n.substr(n.size() - 4);
    const std::size_t at = n.rfind(".so.");
    if (at == std::string_view::npos || at + 4 == n.size()) return {};
    const std::string_view version = n.substr(at + 4);
    if (version.front() == '.' || version.back() == '.' || version.find("..") != std::string_view::npos) return {};
    return std::all_of(version.begin(), version.end(), [](char c) { return (c >= '0' && c <= '9') || c == '.'; }) ? n.substr(at) : std::string_view();
}

std::string native_import_stem(std::string_view n) {
    n.remove_suffix(native_library_extension(n).size());
    std::string s(n);
    if (kFoldsCase) std::transform(s.begin(), s.end(), s.begin(), lower);
    if (s.starts_with("lib")) s.erase(0, 3);
    return s;
}

bool same_library_file(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    if (!kFoldsCase) return a == b;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (lower(a[i]) != lower(b[i])) return false;
    return true;
}

void* native_library_listed(std::string_view name) {
    if (name.empty() || name.size() > 4096 || name.find_first_of(std::string_view("/\\\0", 3)) != std::string_view::npos) return nullptr;
    std::string file;
    {
        NativeLibraries& n = native_libraries();
        const std::lock_guard lock(n.mutex);
        const auto listed = std::find_if(n.rule.files.begin(), n.rule.files.end(), [&](const auto& f) { return native_import_stem(f.first) == native_import_stem(name); });
        if (listed == n.rule.files.end()) return nullptr;
        file = listed->first;
    }
    std::string why;
    const std::uint64_t h = open_native_library(file, why);
    if (h == 0) return nullptr;
    NativeLibraries& n = native_libraries();
    const std::lock_guard lock(n.mutex);
    return n.loaded[static_cast<std::size_t>(h - 1)].second->native_handle();
}

void* native_library_symbol(std::uint64_t library, std::string_view name) {
    if (library == 0 || name.empty() || name.find('\0') != std::string_view::npos) return nullptr;
    NativeLibraries& n = native_libraries();
    const std::lock_guard lock(n.mutex);
    return library <= n.loaded.size() ? n.loaded[static_cast<std::size_t>(library - 1)].second->symbol(std::string(name).c_str()) : nullptr;
}
void set_prefab_resolver(ecs::Entity (*resolver)(JageWorld* world, std::uint32_t handle)) { g_prefab_resolver = resolver; }
void set_project_binder(void (*binder)(std::string_view folder)) { g_project_binder = binder; }
bool bind_project(std::string_view folder) {
    if (g_project_binder == nullptr) return false;
    g_project_binder(folder);
    return true;
}
void set_project_assets(assets::Database* (*reader)()) { g_project_assets = reader; }
assets::Database* project_assets() { return g_project_assets != nullptr ? g_project_assets() : nullptr; }

JageSim* bind(sim::Simulation& s) {
    auto* b = new JageSim();
    b->sim = &s;
    return b;
}
void unbind(JageSim* s) noexcept { delete s; }
sim::Simulation& simulation(JageSim* s) noexcept { return *s->sim; }

UnitScope::UnitScope(std::uint32_t unit, std::string_view name, std::uint64_t migration_owner) noexcept
    : saved_(t_unit), saved_name_(t_unit_name), saved_owner_(t_migration_owner) {
    t_unit = unit;
    t_unit_name = name;
    t_migration_owner = migration_owner;
}
UnitScope::~UnitScope() {
    t_unit = saved_;
    t_unit_name = saved_name_;
    t_migration_owner = saved_owner_;
}

namespace {
struct UnitLoads {
    int depth = 0;
    std::vector<std::pair<void (*)(void*), void*>> after;
};
constinit thread_local UnitLoads t_unit_loads;
}  // namespace

UnitLoad::UnitLoad() noexcept { ++t_unit_loads.depth; }
UnitLoad::~UnitLoad() {
    if (--t_unit_loads.depth != 0) return;
    for (const auto& [finish, self] : std::exchange(t_unit_loads.after, {})) finish(self);
}
bool after_unit_load(void (*fn)(void*), void* self) {
    if (t_unit_loads.depth == 0) return false;
    t_unit_loads.after.emplace_back(fn, self);
    return true;
}
void forget_after_unit_load(const void* self) noexcept {
    std::erase_if(t_unit_loads.after, [self](const auto& a) { return a.second == self; });
}

bool release_migration_steps(std::uint64_t owner) {
    if (owner == 0) return true;
    const bool idle = release_inspector_methods(owner);
    {
        ScriptMigrationStore& store = script_migrations();
        const std::lock_guard lock(store.mutex);
        std::erase_if(store.steps, [owner](const std::unique_ptr<ScriptMigrationStep>& p) { return p->owner == owner; });
    }
    prune_reclaimed_migration_steps();
    return idle;
}

void mark_migration_steps_abandoned(std::uint64_t owner) {
    if (owner == 0) return;
    {
        ScriptMigrationStore& store = script_migrations();
        const std::lock_guard lock(store.mutex);
        for (const std::unique_ptr<ScriptMigrationStep>& p : store.steps)
            if (p->owner == owner) p->abandoned = true;
    }
    prune_reclaimed_migration_steps();
}

std::size_t script_migration_steps_count() noexcept {
    ScriptMigrationStore& store = script_migrations();
    const std::lock_guard lock(store.mutex);
    return store.steps.size();
}

void register_inspector_method(std::string_view type, std::string_view method, InspectorFn fn, std::uint64_t owner) {
    InspectorMethods& m = inspector_methods();
    auto entry = std::make_shared<InspectorMethod>();
    entry->type = std::string(type);
    entry->method = std::string(method);
    entry->fn = fn;
    entry->owner = owner;
    {
        const std::unique_lock lock(m.mutex);
        std::erase_if(m.methods, [&](const std::shared_ptr<InspectorMethod>& e) { return e->type == type && e->method == method; });
        m.methods.push_back(std::move(entry));
    }
    m.generation.fetch_add(1, std::memory_order_acq_rel);
}

bool has_inspector_method(std::string_view type, std::string_view method) {
    InspectorMethods& m = inspector_methods();
    const std::shared_lock lock(m.mutex);
    return std::any_of(m.methods.begin(), m.methods.end(), [&](const std::shared_ptr<InspectorMethod>& e) { return e->type == type && e->method == method; });
}

std::uint64_t inspector_methods_generation() noexcept { return inspector_methods().generation.load(std::memory_order_acquire); }

std::int32_t call_inspector_method(std::string_view type, std::string_view method, void* value) {
    if (const platform::Confinement* held = platform::confinement(); held != nullptr && held->no_code) return kInspectorMethodRefused;
    InspectorMethods& m = inspector_methods();
    std::shared_ptr<InspectorMethod> e;
    {
        const std::shared_lock lock(m.mutex);
        const auto it = std::find_if(m.methods.begin(), m.methods.end(), [&](const std::shared_ptr<InspectorMethod>& x) { return x->type == type && x->method == method; });
        if (it == m.methods.end()) return kInspectorMethodMissing;
        e = *it;
        e->in_flight.fetch_add(1, std::memory_order_acq_rel);
    }
    const std::int32_t r = managed_call(e->fn, value);
    {
        const std::lock_guard lock(m.idle_mutex);
        e->in_flight.fetch_sub(1, std::memory_order_acq_rel);
    }
    m.idle.notify_all();
    return r;
}

bool release_inspector_methods(std::uint64_t owner) {
    if (owner == 0) return true;
    InspectorMethods& m = inspector_methods();
    std::vector<std::shared_ptr<InspectorMethod>> gone;
    {
        const std::unique_lock lock(m.mutex);
        for (auto it = m.methods.begin(); it != m.methods.end();) {
            if ((*it)->owner == owner) { gone.push_back(std::move(*it)); it = m.methods.erase(it); }
            else ++it;
        }
    }
    if (gone.empty()) return true;
    m.generation.fetch_add(1, std::memory_order_acq_rel);
    const auto busy = [&gone] { return std::any_of(gone.begin(), gone.end(), [](const std::shared_ptr<InspectorMethod>& e) { return e->in_flight.load(std::memory_order_acquire) != 0; }); };
    std::unique_lock lock(m.idle_mutex);
    if (m.idle.wait_for(lock, std::chrono::milliseconds(kInspectorReleaseBoundMs), [&] { return !busy(); })) return true;
    std::string names;
    for (const auto& e : gone) if (e->in_flight.load(std::memory_order_acquire) != 0) names += (names.empty() ? "" : ", ") + e->type + "." + e->method;
    core::emit(core::Severity::Error, "scripting", "inspector method " + names + " still runs " + std::to_string(kInspectorReleaseBoundMs) + " ms into its unit's unload; the unit's code stays resident");
    return false;
}

std::size_t remove_unit_systems(JageSim* s, std::uint32_t unit) {
    undeclare(s, unit, {});
    std::vector<sim::SystemId> ids;
    for (const auto& [id, sys] : s->systems) if (sys->unit == unit) ids.push_back(id);
    for (const sim::SystemId id : ids) (void)s->sim->remove(id);
    return ids.size();
}

std::vector<SystemReport> system_reports(JageSim* s) {
    std::vector<SystemReport> out;
    for (const auto& [id, r] : s->systems) out.push_back(SystemReport{r->name, r->unit, id, r->frame_bytes.load(), r->total_bytes.load(), r->calls.load()});
    return out;
}

void begin_frame() {
    const std::uint64_t epoch = platform::device_epoch();
    const bool device_changed = epoch != g_last_device_epoch.load(std::memory_order_relaxed);
    const bool pending = g_frame_start_pending.load(std::memory_order_relaxed);
    if (!pending && !device_changed) return;
    g_frame_start_pending.store(false, std::memory_order_relaxed);
    g_last_device_epoch.store(epoch, std::memory_order_relaxed);
    g_frame_start_dispatches.fetch_add(1, std::memory_order_relaxed);
    (void)managed_control(JAGE_CONTROL_FRAME_START, core::now());
}

std::uint64_t frame_start_dispatches() noexcept {
    return g_frame_start_dispatches.load(std::memory_order_relaxed);
}

void end_frame(JageSim* s, float dt) {
    for (auto& [id, r] : s->systems) {
        const std::int64_t bytes = r->frame_bytes.exchange(0, std::memory_order_relaxed);
        if (bytes != 0) core::counter(r->name, "managed-alloc", bytes);
    }
    for (void (*hook)() : frame_end_hooks()) hook();
    const std::int64_t result = managed_control(JAGE_CONTROL_FRAME_END, static_cast<std::int64_t>(std::bit_cast<std::uint32_t>(dt)));
    g_frame_start_pending.store(result > 0 && (result & 1) != 0, std::memory_order_relaxed);
    frame_composed(s);
}

void frame_composed(JageSim* s) {
    sim::compose_frame(s->sim->world());
}

void on_frame_end(void (*hook)()) { frame_end_hooks().push_back(hook); }

// a fixed-rate run starts its entropy stream from the seed, so every run of it draws the same bytes
void set_host_clock(std::int64_t ns) noexcept {
    if (g_host_clock.exchange(ns, std::memory_order_relaxed) < 0 && ns >= 0) {
        g_host_origin.store(ns, std::memory_order_relaxed);
        std::lock_guard lock(entropy_mutex());
        g_entropy_state = kEntropySeed;
    }
}
std::int64_t host_clock() noexcept { return g_host_clock.load(std::memory_order_relaxed); }

namespace {
std::atomic<bool> g_fixed_clock{false};
}  // namespace
void set_fixed_clock(bool on) noexcept { g_fixed_clock.store(on, std::memory_order_relaxed); }
bool fixed_clock() noexcept { return g_fixed_clock.load(std::memory_order_relaxed); }

bool managed_attached() noexcept { return g_control.load() != nullptr; }
std::int64_t managed_control(std::uint32_t op, std::int64_t arg) {
    const JageControlFn fn = g_control.load();
    const std::int64_t result = fn != nullptr ? managed_call(fn, op, arg) : -1;
    if (op == JAGE_CONTROL_SUSPEND_FRAME && result > 0 && (result & 1) != 0)
        g_frame_start_pending.store(true, std::memory_order_relaxed);
    return result;
}
GcTotals gc_totals() noexcept {
    std::lock_guard lock(gc_mutex());
    return g_gc;
}
void reset_gc_totals() noexcept {
    std::lock_guard lock(gc_mutex());
    g_gc = GcTotals{};
}
bool emitting_fault() noexcept { return t_emitting_fault; }

ScriptFaults script_faults() {
    Faults& f = faults();
    const std::lock_guard lock(f.mutex);
    return f.faults;
}
void reset_script_faults() {
    Faults& f = faults();
    const std::lock_guard lock(f.mutex);
    f.faults = {};
    f.systems.clear();
}

std::uint32_t name_id(std::string_view text) {
    Names& n = names();
    std::lock_guard lock(n.mutex);
    if (text.empty()) return 0;
    if (const auto it = n.ids.find(text); it != n.ids.end()) return it->second;
    const std::uint32_t id = n.count.load(std::memory_order_relaxed);
    if (id >= Names::kMax) {
        core::emit(core::Severity::Error, "scripting", "more than 65536 distinct zone, counter, system and subsystem names: \"" + std::string(text) + "\" refused");
        return 0;
    }
    n.texts.emplace_back(text);
    n.views[id] = n.texts.back();
    n.ids.emplace(n.views[id], id);
    n.count.store(id + 1, std::memory_order_release);
    return id;
}
std::string_view name_text(std::uint32_t id) noexcept {
    Names& n = names();
    return id < n.count.load(std::memory_order_acquire) ? n.views[id] : std::string_view{};
}

std::uint64_t script_memory_live_bytes() noexcept { return g_memory_live.load(std::memory_order_relaxed); }

JAGE_MEMORY_POOL("scripting-host", "scripting", "live script ABI memory_alloc blocks", core::MemoryKind::Heap, &jage::scripting::script_memory_live_bytes);
JAGE_MEMORY_POOL("managed-heap", "scripting", "what the .NET garbage collector holds from the system", core::MemoryKind::Managed,
                 []() noexcept -> std::uint64_t { return static_cast<std::uint64_t>(std::max<std::int64_t>(0, jage::scripting::managed_control(JAGE_CONTROL_HEAP_COMMITTED))); });

bool presentation_refused(JageWorld* w, std::string_view what) {
    if (core::thread_step_depth() == 0 && (w == nullptr || !world_of(w).in_step())) return false;
    static std::mutex warn_mu;
    static std::unordered_set<std::uint64_t> warned_worlds;
    static std::set<std::string, std::less<>> warned_readers;
    bool emit_now = false;
    {
        const std::lock_guard lock(warn_mu);
        emit_now = w != nullptr ? warned_worlds.insert(world_of(w).id()).second : warned_readers.insert(std::string(what)).second;
    }
    if (emit_now) core::emit(core::Severity::Error, "scripting", std::string(what) + " is presentation-only and must not be called during a simulation step");
    return true;
}

bool visual_ready_refused(JageWorld* w) { return w != nullptr && presentation_refused(w, "World.IsVisualReady"); }

namespace {
std::vector<void (*)()>& code_left_hooks() {
    static auto* h = new std::vector<void (*)()>();
    return *h;
}
}  // namespace

void on_code_left(void (*hook)()) { code_left_hooks().push_back(hook); }
void code_left() {
    g_last_device_epoch.store(platform::device_epoch(), std::memory_order_relaxed);
    for (void (*hook)() : code_left_hooks()) hook();
}

}  // namespace jage::scripting
