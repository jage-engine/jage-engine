#include "jage/schema/intern.hpp"
#include "jage/schema/layout.hpp"
#include "jage/schema/migrate.hpp"
#include "testing.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <memory>
#include <type_traits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "jage/core/version.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/docs.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"

using jage::core::ContentHash;
JAGE_STRUCT_IMPL(ContentHash, 1) { JAGE_FIELD(high); JAGE_FIELD(low); }
using jage::core::LoopTime;
JAGE_STRUCT_IMPL(LoopTime, 1) {
    b.doc("a normalised time held exactly: whole loops plus the fraction of a loop");
    JAGE_FIELD(loops).doc("whole loops, negative below zero");
    JAGE_FIELD(fraction).loop_fraction().doc("the fraction of a loop in 2^-64");
}

namespace jage::schema {
namespace {

// --- intern table ----------------------------------------------------------------------------
std::mutex g_intern_mutex;
constinit thread_local std::uint64_t t_intern_locks = 0;
struct InternLock {
    InternLock() { ++t_intern_locks; }
    std::lock_guard<std::mutex> held{g_intern_mutex};
};
std::unordered_map<std::uint64_t, std::string>& intern_table() {
    static std::unordered_map<std::uint64_t, std::string> t;
    return t;
}
// texts other processes sent, never changed once kept, so a view intern_text gave stays valid
std::unordered_map<std::uint64_t, std::string>& learnt_table() {
    static std::unordered_map<std::uint64_t, std::string> t;
    return t;
}
std::size_t g_learnt_cap = kMaxLearntTexts;

// --- registry ----------------------------------------------------------------------------------
// Append-only: a published entry never moves, so every thread scans the published count without the lock.
constexpr std::size_t kTypeChunk = 256;
constexpr std::size_t kTypeChunks = 256;
// The types by hash, one chain per bucket: a node never changes once a head names it, so a lookup takes no lock either.
struct TypeNode { std::uint64_t hash = 0; Type* type = nullptr; const TypeNode* next = nullptr; };
constexpr std::size_t kTypeBuckets = 1024;
struct TypeStore {
    std::array<std::atomic<Type**>, kTypeChunks> chunks{};
    std::array<std::atomic<const TypeNode*>, kTypeBuckets> by_hash{};
    std::atomic<std::size_t> count{0};
    std::size_t capacity = kTypeChunk * kTypeChunks;  // under the registry mutex
};
TypeStore& type_store() {
    static auto* t = new TypeStore();  // immortal: registry entries stay reachable at exit, so LeakSanitizer sees them as live
    return *t;
}
Type* find_hash(std::uint64_t hash) {
    for (const TypeNode* n = type_store().by_hash[hash % kTypeBuckets].load(std::memory_order_acquire); n != nullptr; n = n->next)
        if (n->hash == hash) return n->type;
    return nullptr;
}
template <typename Match> Type* scan_types(const Match& match) {
    TypeStore& store = type_store();
    const std::size_t n = store.count.load(std::memory_order_acquire);
    for (std::size_t i = 0; i < n; ++i) {
        Type* t = store.chunks[i / kTypeChunk].load(std::memory_order_acquire)[i % kTypeChunk];
        if (match(*t)) return t;
    }
    return nullptr;
}
// The name-sorted table types() hands out; a replaced one stays readable until the next safe point.
std::atomic<const std::vector<const Type*>*> g_sorted_types{nullptr};
std::vector<const std::vector<const Type*>*>& retired_sorted_types() {
    static auto* r = new std::vector<const std::vector<const Type*>*>();
    return *r;
}
// New types published inside a frame, off the owner or on a worker: their revision and hooks wait for the safe point.
std::vector<std::uint64_t>& unnoticed_types() {
    static auto* u = new std::vector<std::uint64_t>();
    return *u;
}
struct PendingMigration { std::string type; Migration step; };
std::vector<PendingMigration>& pending_migrations() {
    static std::vector<PendingMigration> p;
    return p;
}
// Migrations for a registered type that wait for the next point at which no reader is open.
std::vector<PendingMigration>& queued_migrations() {
    static auto* q = new std::vector<PendingMigration>();
    return *q;
}
// Owners whose code stayed resident after a held shutdown removal: a later host's step for the same version replaces theirs.
std::unordered_set<std::uint64_t>& abandoned_owners() {
    static auto* a = new std::unordered_set<std::uint64_t>();
    return *a;
}
bool is_abandoned_locked(std::uint64_t owner) { return owner != 0 && abandoned_owners().count(owner) != 0; }
// At most one retired generation per type stays alive; the next change of that type frees the previous one.
struct RetiredGeneration {
    std::vector<Field> fields;
    std::vector<EnumEntry> enum_entries;
    std::shared_ptr<const void> defaults_owner;
};
std::unordered_map<std::uint64_t, RetiredGeneration>& retired_by_type() {
    static auto* r = new std::unordered_map<std::uint64_t, RetiredGeneration>();
    return *r;
}
std::vector<Type>& pending_registrations() {
    static auto* p = new std::vector<Type>();
    return *p;
}
std::vector<SafePointHook>& safe_point_hooks() {
    static auto* h = new std::vector<SafePointHook>();
    return *h;
}
std::mutex g_registry_mutex;
std::atomic<std::uint64_t> g_registration_revision{1};
}  // namespace
struct SystemBatch::Pending {
    struct Op {
        std::unique_ptr<SystemType> declaration;  // null: a removal of `name` declared by `module`
        std::string name, module;
    };
    std::vector<Op> ops;
};
namespace {
struct ReaderSlot;
// One trivial thread-local for the gate: a single TLS access on the hot path.
struct ThreadState {
    std::uint64_t key = 0;
    ReaderSlot* slot = nullptr;       // this thread's reader slot once taken
    std::size_t batch_reserve = 0;
    std::uint32_t overflow_held = 0;
    int depth = 0;                    // ReadScope and FrameScope nesting on this thread
    int frame_depth = 0;              // FrameScope only
    int batch_drained = 0;            // the owner holds a drained batch: its changes apply without waiting
    SystemBatch::Pending* system_batch = nullptr;  // the owner collects its system changes for one drain
    bool worker = false;
    bool job_cover = false;
    bool waiter_cover = false;
    bool check_reported = false;
};
constinit thread_local ThreadState t_state;
extern std::atomic<std::size_t> g_systems_queued;  // the system queue's length
// names the registry owns: a published entry's name never points into a caller's storage
std::deque<std::string>& owned_names() {
    static auto* n = new std::deque<std::string>();
    return *n;
}
// the other texts of a definition (module, docs, field and entry names), kept once each: a declaring library may close
std::unordered_set<std::string>& owned_texts() {
    static auto* n = new std::unordered_set<std::string>();
    return *n;
}
std::string_view own_text_locked(std::string_view text) {
    if (text.empty()) return {};
    return *owned_texts().emplace(text).first;
}
void own_texts_locked(Type& t) {
    t.module = own_text_locked(t.module);
    t.doc = own_text_locked(t.doc);
    for (Field& f : t.fields) {
        f.name = own_text_locked(f.name);
        f.doc = own_text_locked(f.doc);
        f.first_is = own_text_locked(f.first_is);
        f.keyed = own_text_locked(f.keyed);
        f.choices = own_text_locked(f.choices);
        f.shown_when = own_text_locked(f.shown_when);
        f.inspector = own_text_locked(f.inspector);
    }
    t.inspector = own_text_locked(t.inspector);
    for (EnumEntry& e : t.enum_entries) e.name = own_text_locked(e.name);
}
std::size_t g_reserved_types = 0;          // under the registry mutex: room batches hold for their new types

// --- the read gate (manual 03, "Reading definitions") ---------------------------------------------
std::atomic<std::uint64_t> g_next_key{1};
std::atomic<std::uint64_t> g_owner_key{0};  // 0: no owner recorded
std::uint64_t this_key() noexcept {
    if (t_state.key == 0) t_state.key = g_next_key.fetch_add(1, std::memory_order_relaxed);
    return t_state.key;
}
bool on_owner() noexcept {
    const std::uint64_t owner = g_owner_key.load(std::memory_order_acquire);
    return owner != 0 && owner == this_key();
}
// the owner, or no owner yet: a thread that may apply a change itself
bool may_apply() noexcept { return !t_state.worker && (g_owner_key.load(std::memory_order_acquire) == 0 || on_owner()); }

constexpr std::size_t kSlotChunk = 64;
constexpr std::size_t kSlotChunks = 64;
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(push)
#pragma warning(disable : 4324)  // the cache-line alignment pads each reader's slot on purpose
#endif
struct alignas(128) ReaderSlot {
    std::atomic<std::uint32_t> active{0};
    std::atomic<std::uint32_t> depth{0};
    std::atomic<std::uint64_t> key{0};
    std::atomic<const char*> label{nullptr};
};
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#endif
std::array<std::atomic<ReaderSlot*>, kSlotChunks> g_slot_chunks{};
std::atomic<std::size_t> g_slot_count{0};
std::mutex g_slot_mutex;
std::vector<std::size_t>& free_slots() {
    static auto* f = new std::vector<std::size_t>();
    return *f;
}
std::atomic<std::uint32_t> g_overflow_readers{0};  // threads beyond the slots share one counter
std::atomic<bool> g_overflow_reported{false};
std::atomic<int> g_apply_pending{0};
std::mutex g_gate_mutex;
std::condition_variable& gate_cv() {
    static auto* c = new std::condition_variable();  // registrations run during static initialisation
    return *c;
}
std::atomic<std::int64_t> g_drain_bound_ns{100'000'000};
std::atomic<int> g_skip_drains{0};
std::atomic<int> g_refuse_drains{0};
std::atomic<int> g_skip_system_drains{0};
std::atomic<int> g_refuse_system_drains{0};
std::atomic<int> g_owner_joining{0};
std::atomic<int> g_read_check{-1};  // -1: not decided yet (manual 03, "The read check")
std::atomic<std::uint32_t> g_ended_in_scope{0};  // threads that ended inside a scope, reported by the next drain
std::uint32_t g_safe_point_skips = 0;  // owner only
constexpr std::uint32_t kEscalateAfter = 600;

ReaderSlot* slot_at(std::size_t i) noexcept { return &g_slot_chunks[i / kSlotChunk].load(std::memory_order_acquire)[i % kSlotChunk]; }

// The thread's slot, taken at its first counted read and given back at thread exit.
struct SlotHolder {
    ReaderSlot* slot = nullptr;
    std::size_t index = 0;
    bool none = false;  // the slots were full: this thread uses the shared counter
    ~SlotHolder() {
        if (slot == nullptr) return;
        if (slot->active.load(std::memory_order_relaxed) != 0) {
            // no emit here: this thread's own diagnostics may be gone already
            g_ended_in_scope.fetch_add(1, std::memory_order_relaxed);
            slot->active.store(0, std::memory_order_seq_cst);
            slot->depth.store(0, std::memory_order_relaxed);
        }
        slot->key.store(0, std::memory_order_relaxed);
        slot->label.store(nullptr, std::memory_order_relaxed);
        std::lock_guard lock(g_slot_mutex);
        free_slots().push_back(index);
    }
};
constinit thread_local SlotHolder t_slot;

ReaderSlot* my_slot() noexcept {
    if (t_state.slot != nullptr) return t_state.slot;
    if (t_slot.slot != nullptr || t_slot.none) return t_state.slot = t_slot.slot;
    bool full = false;
    {
        std::lock_guard lock(g_slot_mutex);
        std::size_t index = 0;
        if (!free_slots().empty()) {
            index = free_slots().back();
            free_slots().pop_back();
        } else {
            index = g_slot_count.load(std::memory_order_relaxed);
            if (index == kSlotChunk * kSlotChunks) full = true;
            else {
                if (g_slot_chunks[index / kSlotChunk].load(std::memory_order_relaxed) == nullptr)
                    g_slot_chunks[index / kSlotChunk].store(new ReaderSlot[kSlotChunk], std::memory_order_release);
                g_slot_count.store(index + 1, std::memory_order_seq_cst);
            }
        }
        if (!full) {
            t_slot.index = index;
            t_slot.slot = slot_at(index);
            t_slot.slot->key.store(this_key(), std::memory_order_relaxed);
        }
    }
    if (full) {
        t_slot.none = true;
        if (!g_overflow_reported.exchange(true))
            core::emit(core::Severity::Error, "schema", "more than " + std::to_string(kSlotChunk * kSlotChunks) + " threads hold schema read slots; the others share one counter");
    }
    return t_state.slot = t_slot.slot;
}

void wake_gate() noexcept {
    { std::lock_guard lock(g_gate_mutex); }
    gate_cv().notify_all();
}

// Outermost counted open: announce the read, and back off while the owner applies.
void enter_read(const char* label) noexcept {
    ReaderSlot* slot = my_slot();
    for (;;) {
        if (slot != nullptr) slot->active.store(1, std::memory_order_seq_cst);
        else { g_overflow_readers.fetch_add(1, std::memory_order_seq_cst); ++t_state.overflow_held; }
        if (g_apply_pending.load(std::memory_order_seq_cst) == 0) break;
        if (slot != nullptr) slot->active.store(0, std::memory_order_seq_cst);
        else { g_overflow_readers.fetch_sub(1, std::memory_order_seq_cst); --t_state.overflow_held; }
        wake_gate();
        std::unique_lock lock(g_gate_mutex);
        gate_cv().wait(lock, [] { return g_apply_pending.load(std::memory_order_seq_cst) == 0; });
    }
    if (slot != nullptr) {
        slot->label.store(label, std::memory_order_relaxed);
        slot->depth.store(1, std::memory_order_relaxed);
    }
}

void leave_read() noexcept {
    ReaderSlot* slot = t_state.slot;
    if (slot != nullptr) {
        slot->depth.store(0, std::memory_order_relaxed);
        slot->active.store(0, std::memory_order_seq_cst);
    } else {
        g_overflow_readers.fetch_sub(1, std::memory_order_seq_cst);
        --t_state.overflow_held;
    }
    if (g_apply_pending.load(std::memory_order_seq_cst) != 0) wake_gate();
}

// Open on this thread: the outermost open of a non-owner counts; nested opens pass, also while an apply is pending.
bool open_scope(const char* label) noexcept {
    ThreadState& ts = t_state;
    if (ts.depth++ != 0) return false;
    if (ts.key == 0) ts.key = g_next_key.fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t owner = g_owner_key.load(std::memory_order_acquire);
    if (owner != 0 && owner == ts.key) {
        // the owner's scope holds nothing back; its depth only tells a hand-over that a scope is open
        if (ReaderSlot* slot = ts.slot != nullptr ? ts.slot : my_slot()) slot->depth.store(1, std::memory_order_relaxed);
        return false;
    }
    if (ts.waiter_cover) return false;  // a job a counted waiter waits for: that waiter's slot covers it
    enter_read(label);
    return true;
}
void close_scope(bool counted) noexcept {
    ThreadState& ts = t_state;
    if (--ts.depth == 0 && !counted && ts.slot != nullptr) ts.slot->depth.store(0, std::memory_order_relaxed);
    if (counted) leave_read();
}

// Every other thread's scope closed, the slot of the draining thread skipped; `holders` names the open ones.
bool readers_closed(std::string* holders) noexcept {
    const std::uint64_t me = this_key();
    bool closed = true;
    // seq_cst: a slot appended before its reader's seq_cst activation precedes this scan in the single total order
    const std::size_t n = g_slot_count.load(std::memory_order_seq_cst);
    for (std::size_t i = 0; i < n; ++i) {
        ReaderSlot* slot = slot_at(i);
        if (slot->active.load(std::memory_order_seq_cst) == 0 || slot->key.load(std::memory_order_relaxed) == me) continue;
        closed = false;
        if (holders == nullptr) return false;
        const char* label = slot->label.load(std::memory_order_relaxed);
        if (!holders->empty()) *holders += ", ";
        *holders += std::string(label != nullptr ? label : "frame") + " on thread " + std::to_string(slot->key.load(std::memory_order_relaxed));
    }
    if (g_overflow_readers.load(std::memory_order_seq_cst) > t_state.overflow_held) {
        closed = false;
        if (holders != nullptr) *holders += std::string(holders->empty() ? "" : ", ") + "threads beyond the slots";
    }
    return closed;
}

void end_drain() noexcept;
// Writer preference: new readers wait from here on; true once every other reader closed (the gate stays held).
// `test_counted`: a drain of a type change, which refuse_drains_for_tests counts; a system change's is not.
bool drain(bool wait, std::string* holders, bool test_counted = true) noexcept {
    g_apply_pending.fetch_add(1, std::memory_order_seq_cst);
    bool closed = false;
    bool refuse = false;
    if (test_counted && g_skip_drains.load(std::memory_order_relaxed) > 0) g_skip_drains.fetch_sub(1);
    else if (test_counted && g_refuse_drains.load(std::memory_order_relaxed) > 0) refuse = g_refuse_drains.fetch_sub(1) > 0;
    else if (!test_counted && g_skip_system_drains.load(std::memory_order_relaxed) > 0) g_skip_system_drains.fetch_sub(1);
    else if (!test_counted && g_refuse_system_drains.load(std::memory_order_relaxed) > 0) refuse = g_refuse_system_drains.fetch_sub(1) > 0;
    if (refuse) {
        if (holders != nullptr) *holders = "a test that refuses this drain";
    } else if (!wait) {
        closed = readers_closed(nullptr);
    } else {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(g_drain_bound_ns.load(std::memory_order_relaxed));
        std::unique_lock lock(g_gate_mutex);
        closed = gate_cv().wait_until(lock, deadline, [] { return readers_closed(nullptr); });
        if (!closed && holders != nullptr) (void)readers_closed(holders);
    }
    if (!closed) end_drain();
    return closed;
}
void end_drain() noexcept {
    g_apply_pending.fetch_sub(1, std::memory_order_seq_cst);
    wake_gate();
    if (const std::uint32_t ended = g_ended_in_scope.exchange(0, std::memory_order_relaxed); ended != 0)
        core::emit(core::Severity::Error, "schema", std::to_string(ended) + " threads ended inside a schema read scope; their slots were closed");
}

// A lookup on a thread that may race a change: reported once per thread when the read check is on.
// On in a build without NDEBUG; JAGE_SCHEMA_READ_CHECK=1 or 0 decides otherwise (the test main sets 1).
int decide_read_check() noexcept {
    const char* env = std::getenv("JAGE_SCHEMA_READ_CHECK");
#if defined(NDEBUG)
    int on = 0;
#else
    int on = 1;
#endif
    if (env != nullptr && (env[0] == '0' || env[0] == '1') && env[1] == 0) on = env[0] - '0';
    int undecided = -1;
    (void)g_read_check.compare_exchange_strong(undecided, on, std::memory_order_relaxed);
    return g_read_check.load(std::memory_order_relaxed);
}
void check_read(std::string_view what) noexcept {
    int on = g_read_check.load(std::memory_order_relaxed);
    if (on == 0 || t_state.check_reported) return;
    // decided once an owner exists: the static initialisers run before a test main sets the switch
    if (on < 0 && (g_owner_key.load(std::memory_order_acquire) == 0 || decide_read_check() == 0)) return;
    if (t_state.depth > 0 || t_state.job_cover || g_owner_key.load(std::memory_order_acquire) == 0 || on_owner() || g_owner_joining.load(std::memory_order_acquire) > 0) return;
    t_state.check_reported = true;
    core::emit(core::Severity::Error, "schema", "thread " + std::to_string(this_key()) + " read " + std::string(what) + " outside a read scope while another thread may change it");
}

std::vector<SystemType*>& system_table() {
    static auto* t = new std::vector<SystemType*>();  // immortal like the type table
    return *t;
}
// Undeclared entries stay allocated and reachable: a span of systems() may still point at them
std::vector<SystemType*>& retired_systems() {
    static auto* r = new std::vector<SystemType*>();
    return *r;
}

Type* find_mutable(std::string_view name) {
    Type* t = find_hash(core::fnv1a64(name));
    return t != nullptr && t->name == name ? t : nullptr;
}

const char* const kKindNames[] = {"bool", "i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "f32", "f64",
                                  "vec2", "vec3", "vec4", "quat", "color", "string", "enum", "entityRef", "assetRef", "struct", "buffer",
                                  "vec3d", "quatd", "localizedString", "localizedAsset"};

// A term key is text without control characters and without leading or trailing space; empty means unset.
bool valid_term(std::string_view key) {
    if (key.empty()) return true;
    if (key.front() == ' ' || key.back() == ' ') return false;
    for (const char c : key)
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) return false;
    return true;
}

std::string number_text(double v) {
    char b[48];
    std::snprintf(b, sizeof b, "%.6g", v);
    return b;
}

std::string default_entity_to_text(std::uint64_t id) { return std::to_string(id); }
bool default_entity_from_text(std::string_view s, std::uint64_t& id) {
    if (s.empty()) return false;
    std::uint64_t v = 0;
    for (const char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<std::uint64_t>(c - '0');
    }
    id = v;
    return true;
}
std::string default_asset_to_text(std::uint64_t id, std::uint64_t) { return std::to_string(id); }
bool default_asset_from_text(std::string_view s, std::uint64_t, std::uint64_t& id) { return default_entity_from_text(s, id); }

const RefCodec g_default_codec{&default_entity_to_text, &default_entity_from_text, &default_asset_to_text, &default_asset_from_text};

// --- scalar write ------------------------------------------------------------------------------
core::json::Value floats(const float* p, int n) {
    core::json::Array a;
    for (int i = 0; i < n; ++i) a.emplace_back(static_cast<double>(p[i]));
    return core::json::Value(std::move(a));
}

core::json::Value doubles(const double* p, int n) {
    core::json::Array a;
    for (int i = 0; i < n; ++i) a.emplace_back(p[i]);
    return core::json::Value(std::move(a));
}

core::json::Value write_scalar(const Field& f, const void* p, const RefCodec& codec, bool always_version = false, bool fixed_text_strings = false);

struct EntryOrder {
    std::vector<std::size_t> order;
    core::json::Array keys;
    EntryOrder(const Field& f, const char* base, std::size_t n, const RefCodec& codec) {
        if (f.keyed.empty() || n < 2) return;
        const Field* key = key_field(f);
        if (key == nullptr) return;
        order.reserve(n);
        keys.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            keys.push_back(write_scalar(*key, base + i * f.element_size + key->offset, codec));
            order.push_back(i);
        }
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return key_less(*key, keys[a], keys[b]); });
    }
    std::size_t operator[](std::size_t i) const { return order.empty() ? i : order[i]; }
};

core::json::Value write_struct(const Type& t, const void* data, const RefCodec& codec, bool always_version = false, bool fixed_text_strings = false) {
    core::json::Value out = core::json::Object{};
    if (always_version || t.version > 1) out.set("$v", static_cast<std::int64_t>(t.version));
    for (const Field& f : t.fields) {
        const void* p = field_ptr(data, f);
        if (f.kind == Kind::Buffer) {
            core::json::Array a;
            const std::size_t n = f.buffer_size(p);
            const char* base = static_cast<const char*>(f.buffer_data(const_cast<void*>(p)));
            Field elem = f;
            elem.kind = f.element;
            elem.size = f.element_size;
            elem.count = 1;
            const EntryOrder sorted(f, base, n, codec);
            for (std::size_t i = 0; i < n; ++i) a.push_back(write_scalar(elem, i == 0 && f.first_is_field >= 0 ? field_ptr(data, t.fields[static_cast<std::size_t>(f.first_is_field)]) : base + sorted[i] * f.element_size, codec, always_version, fixed_text_strings));
            out.set(f.name, core::json::Value(std::move(a)));
        } else if (f.count > 1) {
            core::json::Array a;
            Field elem = f;
            elem.count = 1;
            for (std::uint32_t i = 0; i < f.count; ++i) a.push_back(write_scalar(elem, static_cast<const char*>(p) + i * f.size, codec, always_version, fixed_text_strings));
            out.set(f.name, core::json::Value(std::move(a)));
        } else {
            out.set(f.name, write_scalar(f, p, codec, always_version, fixed_text_strings));
        }
    }
    return out;
}

core::json::Value write_scalar(const Field& f, const void* p, const RefCodec& codec, bool always_version, bool fixed_text_strings) {
    using core::json::Value;
    switch (f.kind) {
        case Kind::Bool: return Value(*static_cast<const bool*>(p));
        case Kind::I8: return Value(static_cast<std::int64_t>(*static_cast<const std::int8_t*>(p)));
        case Kind::I16: return Value(static_cast<std::int64_t>(*static_cast<const std::int16_t*>(p)));
        case Kind::I32: return Value(static_cast<std::int64_t>(*static_cast<const std::int32_t*>(p)));
        case Kind::I64: return Value(*static_cast<const std::int64_t*>(p));
        case Kind::U8: return Value(static_cast<std::int64_t>(*static_cast<const std::uint8_t*>(p)));
        case Kind::U16: return Value(static_cast<std::int64_t>(*static_cast<const std::uint16_t*>(p)));
        case Kind::U32: return Value(static_cast<std::int64_t>(*static_cast<const std::uint32_t*>(p)));
        case Kind::U64: return Value::unsigned_literal(*static_cast<const std::uint64_t*>(p));  // unsigned digits above INT64_MAX
        case Kind::F32: return Value(static_cast<double>(*static_cast<const float*>(p)));
        case Kind::F64: return Value(*static_cast<const double*>(p));
        case Kind::Vec2: return floats(static_cast<const float*>(p), 2);
        case Kind::Vec3: return floats(static_cast<const float*>(p), 3);
        case Kind::Vec4: case Kind::Quat: case Kind::Color: return floats(static_cast<const float*>(p), 4);
        case Kind::StringId: return Value(std::string(intern_text(*static_cast<const StringId*>(p))));
        case Kind::Enum: {
            const Type* e = find_type(f.type);
            std::uint64_t raw = 0;
            std::memcpy(&raw, p, f.size);
            const bool is_signed = e != nullptr && std::any_of(e->enum_entries.begin(), e->enum_entries.end(),
                                                               [](const EnumEntry& en) { return en.value < 0; });
            std::int64_t v = static_cast<std::int64_t>(raw);
            if (is_signed && f.size < 8 && (v & (std::int64_t{1} << (f.size * 8 - 1)))) v |= ~((std::int64_t{1} << (f.size * 8)) - 1);
            if (e != nullptr)
                for (const auto& en : e->enum_entries)
                    if (en.value == v) return Value(std::string(en.name));
            return Value(v);
        }
        case Kind::EntityRef: return Value(codec.entity_to_text(static_cast<const EntityRef*>(p)->id));
        case Kind::AssetRef: return Value(codec.asset_to_text(*static_cast<const std::uint64_t*>(p), f.type));
        case Kind::Struct: {
            const Type* s = find_type(f.type);
            if (s == nullptr) return Value(nullptr);
            if (fixed_text_strings && fixed_text(*s)) {
                std::uint16_t len = 0;
                std::memcpy(&len, field_ptr(p, s->fields[0]), sizeof len);
                const std::size_t n = std::min<std::size_t>(len, s->fields[1].count);
                return Value(std::string(static_cast<const char*>(field_ptr(p, s->fields[1])), n));
            }
            return write_struct(*s, p, codec, always_version, fixed_text_strings);
        }
        case Kind::Buffer: return Value(nullptr);  // handled by the caller
        case Kind::Vec3d: return doubles(static_cast<const double*>(p), 3);
        case Kind::Quatd: return doubles(static_cast<const double*>(p), 4);
        case Kind::LocalizedString: case Kind::LocalizedAsset: return Value(std::string(intern_text(StringId{*static_cast<const std::uint64_t*>(p)})));
    }
    return Value(nullptr);
}

// --- text write: the bytes write_line gives for write_struct's tree, without the tree ----------------
struct TextWriter {
    std::string& out;
    const RefCodec& codec;
    bool fixed_strings;

    template <class T>
    void integer(T v) {
        char b[24];
        const auto r = std::to_chars(b, b + sizeof b, v);
        out.append(b, r.ptr);
    }
    void numbers(const float* p, int n) {
        out += '[';
        for (int i = 0; i < n; ++i) {
            if (i != 0) out += ',';
            core::json::append_number(out, static_cast<double>(p[i]));
        }
        out += ']';
    }
    void numbers(const double* p, int n) {
        out += '[';
        for (int i = 0; i < n; ++i) {
            if (i != 0) out += ',';
            core::json::append_number(out, p[i]);
        }
        out += ']';
    }
    // A fixed text as its string when its used bytes are UTF-8 and every byte past them is zero.
    bool fixed_string(const Type& t, const void* data) {
        std::uint16_t length = 0;
        std::memcpy(&length, field_ptr(data, t.fields[0]), sizeof length);
        const Field& bytes = t.fields[1];
        if (length > bytes.count) return false;
        const char* b = static_cast<const char*>(field_ptr(data, bytes));
        for (std::uint32_t i = length; i < bytes.count; ++i)
            if (b[i] != 0) return false;
        const std::string_view text(b, length);
        if (!core::valid_utf8(text)) return false;
        core::json::append_string(out, text);
        return true;
    }
    void structure(const Type& t, const void* data, bool saved) {
        out += '{';
        bool first = true;
        const auto key = [&](std::string_view name) {
            if (!first) out += ',';
            first = false;
            core::json::append_string(out, name);
            out += ':';
        };
        if (t.version > 1 && !saved) {
            key("$v");
            integer(static_cast<std::int64_t>(t.version));
        }
        for (const Field& f : t.fields) {
            if (saved && f.not_saved) continue;
            const void* p = field_ptr(data, f);
            key(f.name);
            if (f.kind == Kind::Buffer) {
                const std::size_t n = f.buffer_size(p);
                const char* base = static_cast<const char*>(f.buffer_data(const_cast<void*>(p)));
                Field elem = f;
                elem.kind = f.element;
                elem.size = f.element_size;
                elem.count = 1;
                const EntryOrder sorted(f, base, n, codec);
                out += '[';
                for (std::size_t i = 0; i < n; ++i) {
                    if (i != 0) out += ',';
                    scalar(elem, i == 0 && f.first_is_field >= 0 ? field_ptr(data, t.fields[static_cast<std::size_t>(f.first_is_field)]) : base + sorted[i] * f.element_size);
                }
                out += ']';
            } else if (f.count > 1) {
                Field elem = f;
                elem.count = 1;
                out += '[';
                for (std::uint32_t i = 0; i < f.count; ++i) {
                    if (i != 0) out += ',';
                    scalar(elem, static_cast<const char*>(p) + i * f.size);
                }
                out += ']';
            } else {
                scalar(f, p);
            }
        }
        out += '}';
    }
    void scalar(const Field& f, const void* p) {
        switch (f.kind) {
            case Kind::Bool: out += *static_cast<const bool*>(p) ? "true" : "false"; return;
            case Kind::I8: integer(static_cast<std::int64_t>(*static_cast<const std::int8_t*>(p))); return;
            case Kind::I16: integer(static_cast<std::int64_t>(*static_cast<const std::int16_t*>(p))); return;
            case Kind::I32: integer(static_cast<std::int64_t>(*static_cast<const std::int32_t*>(p))); return;
            case Kind::I64: integer(*static_cast<const std::int64_t*>(p)); return;
            case Kind::U8: integer(static_cast<std::int64_t>(*static_cast<const std::uint8_t*>(p))); return;
            case Kind::U16: integer(static_cast<std::int64_t>(*static_cast<const std::uint16_t*>(p))); return;
            case Kind::U32: integer(static_cast<std::int64_t>(*static_cast<const std::uint32_t*>(p))); return;
            case Kind::U64: integer(*static_cast<const std::uint64_t*>(p)); return;  // unsigned digits, as the tree writes
            case Kind::F32: core::json::append_number(out, static_cast<double>(*static_cast<const float*>(p))); return;
            case Kind::F64: core::json::append_number(out, *static_cast<const double*>(p)); return;
            case Kind::Vec2: numbers(static_cast<const float*>(p), 2); return;
            case Kind::Vec3: numbers(static_cast<const float*>(p), 3); return;
            case Kind::Vec4: case Kind::Quat: case Kind::Color: numbers(static_cast<const float*>(p), 4); return;
            case Kind::StringId: core::json::append_string(out, intern_text(*static_cast<const StringId*>(p))); return;
            case Kind::Enum: {
                const Type* e = find_type(f.type);
                std::uint64_t raw = 0;
                std::memcpy(&raw, p, f.size);
                const bool is_signed = e != nullptr && std::any_of(e->enum_entries.begin(), e->enum_entries.end(),
                                                                   [](const EnumEntry& en) { return en.value < 0; });
                std::int64_t v = static_cast<std::int64_t>(raw);
                if (is_signed && f.size < 8 && (v & (std::int64_t{1} << (f.size * 8 - 1)))) v |= ~((std::int64_t{1} << (f.size * 8)) - 1);
                if (e != nullptr)
                    for (const auto& en : e->enum_entries)
                        if (en.value == v) { core::json::append_string(out, en.name); return; }
                integer(v);
                return;
            }
            case Kind::EntityRef: core::json::append_string(out, codec.entity_to_text(static_cast<const EntityRef*>(p)->id)); return;
            case Kind::AssetRef: core::json::append_string(out, codec.asset_to_text(*static_cast<const std::uint64_t*>(p), f.type)); return;
            case Kind::Struct: {
                const Type* s = find_type(f.type);
                if (s == nullptr) { out += "null"; return; }
                if (fixed_strings && fixed_text(*s) && fixed_string(*s, p)) return;
                structure(*s, p, false);
                return;
            }
            case Kind::Buffer: out += "null"; return;
            case Kind::Vec3d: numbers(static_cast<const double*>(p), 3); return;
            case Kind::Quatd: numbers(static_cast<const double*>(p), 4); return;
            case Kind::LocalizedString: case Kind::LocalizedAsset: core::json::append_string(out, intern_text(StringId{*static_cast<const std::uint64_t*>(p)})); return;
        }
        out += "null";
    }
};

// --- read ---------------------------------------------------------------------------------------
struct Reader {
    std::vector<Issue>& issues;
    const RefCodec& codec;
    bool ok = true;

    void error(std::string_view type, const std::string& field, std::string msg) {
        issues.push_back(Issue{std::string(type), field, std::move(msg), true});
        ok = false;
    }
    void warning(std::string_view type, const std::string& field, std::string msg) {
        issues.push_back(Issue{std::string(type), field, std::move(msg), false});
    }
    static std::string join(const std::string& a, std::string_view b) { return a.empty() ? std::string(b) : a + "." + std::string(b); }

    // A value outside the replication range is clamped on the wire: usable, so a warning.
    void check_quantised(const Type& t, const std::string& path, const Field& f, double d) {
        if (f.quant.active() && !f.quant.stepped() && (d < f.quant.min || d > f.quant.max))
            warning(t.name, path, "outside the quantisation range " + number_text(f.quant.min) + " to " + number_text(f.quant.max) + ", clamped when replicated");
    }

    bool read_floats(const Type& t, const std::string& path, const Field& f, const core::json::Value& v, float* out, int n) {
        if (v.type() != core::json::Type::Array || v.as_array().size() != static_cast<std::size_t>(n)) {
            error(t.name, path, "expected an array of " + std::to_string(n) + " numbers");
            return false;
        }
        for (int i = 0; i < n; ++i) {
            if (!v.as_array()[static_cast<std::size_t>(i)].is_number()) { error(t.name, path, "expected a number"); return false; }
            const double d = v.as_array()[static_cast<std::size_t>(i)].as_double();
            out[i] = static_cast<float>(d);
            check_quantised(t, path, f, d);
        }
        return true;
    }

    bool read_doubles(const Type& t, const std::string& path, const Field& f, const core::json::Value& v, double* out, int n) {
        if (v.type() != core::json::Type::Array || v.as_array().size() != static_cast<std::size_t>(n)) {
            error(t.name, path, "expected an array of " + std::to_string(n) + " numbers");
            return false;
        }
        for (int i = 0; i < n; ++i) {
            if (!v.as_array()[static_cast<std::size_t>(i)].is_number()) { error(t.name, path, "expected a number"); return false; }
            out[i] = v.as_array()[static_cast<std::size_t>(i)].as_double();
            check_quantised(t, path, f, out[i]);
        }
        return true;
    }

    // an integer value against a double bound, exact for every int64 and uint64 (a U64 field reads its bits unsigned)
    static bool int_beyond(const core::json::Value& v, Kind kind, double m, bool below) {
        if (v.type() != core::json::Type::Int) return below ? v.as_double() < m : v.as_double() > m;
        if (std::isnan(m)) return false;
        if (kind == Kind::U64 || v.is_unsigned_int()) {
            const std::uint64_t x = v.as_uint();
            if (m < 0) return !below;
            if (m >= 18446744073709551616.0) return below;
            return below ? x < jage::core::saturate_cast<std::uint64_t>(std::ceil(m)) : x > jage::core::saturate_cast<std::uint64_t>(std::floor(m));
        }
        const std::int64_t x = v.as_int();
        if (m >= 9223372036854775808.0) return below;
        if (m < -9223372036854775808.0) return !below;
        return below ? x < jage::core::saturate_cast<std::int64_t>(std::ceil(m)) : x > jage::core::saturate_cast<std::int64_t>(std::floor(m));
    }
    static bool below(const core::json::Value& v, Kind kind, double m) { return int_beyond(v, kind, m, true); }
    static bool above(const core::json::Value& v, Kind kind, double m) { return int_beyond(v, kind, m, false); }

    template <typename I>
    bool read_int(const Type& t, const std::string& path, const Field& f, const core::json::Value& v, void* p) {
        if (!v.is_number()) { error(t.name, path, "expected an integer"); return false; }
        const double d = v.as_double();
        if (f.has_min && below(v, f.kind, f.min)) { error(t.name, path, "below the minimum of " + core::json::shortest_number(f.min)); return false; }
        if (f.has_max && above(v, f.kind, f.max)) { error(t.name, path, "above the maximum of " + core::json::shortest_number(f.max)); return false; }
        if (v.type() == core::json::Type::Int) {
            if constexpr (std::is_same_v<I, std::uint64_t>) {
                // U64 retains two's-complement compatibility for legacy signed JSON integers.
            } else if constexpr (std::is_unsigned_v<I>) {
                if (!v.is_unsigned_int() && v.as_int() < 0) { error(t.name, path, "integer out of range for field type"); return false; }
                if (v.as_uint() > static_cast<std::uint64_t>(std::numeric_limits<I>::max())) { error(t.name, path, "integer out of range for field type"); return false; }
            } else {
                if (v.is_unsigned_int()) {
                    if (v.as_uint() > static_cast<std::uint64_t>(std::numeric_limits<I>::max())) { error(t.name, path, "integer out of range for field type"); return false; }
                } else {
                    const std::int64_t x = v.as_int();
                    if (x < static_cast<std::int64_t>(std::numeric_limits<I>::min()) || x > static_cast<std::int64_t>(std::numeric_limits<I>::max())) {
                        error(t.name, path, "integer out of range for field type");
                        return false;
                    }
                }
            }
        } else {
            if (!std::isfinite(d)) { error(t.name, path, "integer out of range for field type"); return false; }
            if constexpr (std::is_same_v<I, std::uint64_t>) {
                if (d < 0.0 || d >= 18446744073709551616.0) { error(t.name, path, "integer out of range for field type"); return false; }
            } else if constexpr (std::is_same_v<I, std::int64_t>) {
                if (d < -9223372036854775808.0 || d >= 9223372036854775808.0) { error(t.name, path, "integer out of range for field type"); return false; }
            } else {
                if (d < static_cast<double>(std::numeric_limits<I>::min()) || d > static_cast<double>(std::numeric_limits<I>::max())) {
                    error(t.name, path, "integer out of range for field type");
                    return false;
                }
            }
        }
        check_quantised(t, path, f, d);
        if constexpr (std::is_same_v<I, std::uint64_t>) *static_cast<I*>(p) = v.as_uint();
        else if constexpr (std::is_unsigned_v<I>) *static_cast<I*>(p) = static_cast<I>(v.as_uint());
        else *static_cast<I*>(p) = static_cast<I>(v.as_int());
        return true;
    }

    bool read_scalar(const Type& t, const std::string& path, const Field& f, const core::json::Value& v, void* p) {
        using core::json::Type;
        switch (f.kind) {
            case Kind::Bool:
                if (v.type() != Type::Bool) { error(t.name, path, "expected true or false"); return false; }
                *static_cast<bool*>(p) = v.as_bool();
                return true;
            case Kind::I8: return read_int<std::int8_t>(t, path, f, v, p);
            case Kind::I16: return read_int<std::int16_t>(t, path, f, v, p);
            case Kind::I32: return read_int<std::int32_t>(t, path, f, v, p);
            case Kind::I64: return read_int<std::int64_t>(t, path, f, v, p);
            case Kind::U8: return read_int<std::uint8_t>(t, path, f, v, p);
            case Kind::U16: return read_int<std::uint16_t>(t, path, f, v, p);
            case Kind::U32: return read_int<std::uint32_t>(t, path, f, v, p);
            case Kind::U64: return read_int<std::uint64_t>(t, path, f, v, p);
            case Kind::F32: case Kind::F64: {
                if (!v.is_number()) { error(t.name, path, "expected a number"); return false; }
                const double d = v.as_double();
                if (f.has_min && d < f.min) { error(t.name, path, "below the minimum of " + core::json::shortest_number(f.min)); return false; }
                if (f.has_max && d > f.max) { error(t.name, path, "above the maximum of " + core::json::shortest_number(f.max)); return false; }
                check_quantised(t, path, f, d);
                if (f.kind == Kind::F32) *static_cast<float*>(p) = static_cast<float>(d); else *static_cast<double*>(p) = d;
                return true;
            }
            case Kind::Vec2: return read_floats(t, path, f, v, static_cast<float*>(p), 2);
            case Kind::Vec3: return read_floats(t, path, f, v, static_cast<float*>(p), 3);
            case Kind::Vec4: case Kind::Quat: case Kind::Color: return read_floats(t, path, f, v, static_cast<float*>(p), 4);
            case Kind::StringId:
                if (v.type() != Type::String) { error(t.name, path, "expected a string"); return false; }
                if (!try_intern(v.as_string(), *static_cast<StringId*>(p))) { error(t.name, path, "the text shares its 64-bit hash with other interned text"); return false; }
                return true;
            case Kind::Enum: {
                const schema::Type* e = find_type(f.type);
                std::int64_t value = 0;
                if (v.type() == Type::String) {
                    bool found = false;
                    if (e != nullptr)
                        for (const auto& en : e->enum_entries)
                            if (en.name == v.as_string()) { value = en.value; found = true; break; }
                    if (!found) { error(t.name, path, "unknown enum name \"" + v.as_string() + "\""); return false; }
                } else if (v.is_number()) {
                    value = v.as_int();
                } else {
                    error(t.name, path, "expected an enum name");
                    return false;
                }
                std::memcpy(p, &value, f.size);
                return true;
            }
            case Kind::EntityRef: {
                if (v.type() != Type::String) { error(t.name, path, "expected an entity reference"); return false; }
                std::uint64_t id = 0;
                if (!codec.entity_from_text(v.as_string(), id)) { error(t.name, path, "unresolvable entity reference \"" + v.as_string() + "\""); return false; }
                static_cast<EntityRef*>(p)->id = id;
                return true;
            }
            case Kind::AssetRef: {
                if (v.type() != Type::String) { error(t.name, path, "expected an asset reference"); return false; }
                std::uint64_t id = 0;
                if (!codec.asset_from_text(v.as_string(), f.type, id)) { error(t.name, path, "unresolvable asset reference \"" + v.as_string() + "\""); return false; }
                *static_cast<std::uint64_t*>(p) = id;
                return true;
            }
            case Kind::Struct: {
                const schema::Type* s = find_type(f.type);
                if (s == nullptr) { error(t.name, path, "unknown struct type"); return false; }
                return read_struct(*s, path, v, p);
            }
            case Kind::Buffer: return false;
            case Kind::Vec3d: return read_doubles(t, path, f, v, static_cast<double*>(p), 3);
            case Kind::Quatd: return read_doubles(t, path, f, v, static_cast<double*>(p), 4);
            case Kind::LocalizedString: case Kind::LocalizedAsset: {
                if (v.type() != Type::String) { error(t.name, path, "expected a term key"); return false; }
                if (!valid_term(v.as_string())) { error(t.name, path, "a term key has no control characters and no leading or trailing space"); return false; }
                StringId key;
                if (!try_intern(v.as_string(), key)) { error(t.name, path, "the term key shares its 64-bit hash with other interned text"); return false; }
                *static_cast<std::uint64_t*>(p) = key.hash;
                return true;
            }
        }
        return false;
    }

    bool read_struct(const Type& t, const std::string& prefix, const core::json::Value& input, void* data) {
        if (input.type() == core::json::Type::String && fixed_text(t)) {
            const std::string& text = input.as_string();
            const Field& bytes = t.fields[1];
            if (text.size() > bytes.count) { error(t.name, prefix, "the text is " + std::to_string(text.size()) + " bytes, the field holds " + std::to_string(bytes.count)); return false; }
            std::memset(data, 0, t.size);
            const std::uint16_t length = static_cast<std::uint16_t>(text.size());
            std::memcpy(field_ptr(data, t.fields[0]), &length, sizeof length);
            if (!text.empty()) std::memcpy(field_ptr(data, bytes), text.data(), text.size());
            return true;
        }
        if (input.type() != core::json::Type::Object) { error(t.name, prefix, "expected an object"); return false; }
        std::uint32_t version = 1;
        if (const auto* v = input.find("$v"); v != nullptr && v->is_number()) version = static_cast<std::uint32_t>(v->as_int());
        core::json::Value migrated;  // migrations rewrite a copy
        if (version < t.version) {
            migrated = input;
            std::string reason;
            if (!migrate_fields(t, migrated, version, reason)) { error(t.name, prefix, reason); return false; }
        }
        const core::json::Value& object = version < t.version ? migrated : input;
        if (version > t.version) warning(t.name, prefix, "written by a newer version " + std::to_string(version) + ", read as " + std::to_string(t.version));
        // defaults first, then every field present in the object
        if (t.trivial || t.copy == nullptr) std::memcpy(data, t.defaults, t.size);
        else { if (t.destroy != nullptr) t.destroy(data); t.copy(data, t.defaults); }
        for (const Field& f : t.fields) {
            const std::string path = join(prefix, f.name);
            const core::json::Value* v = object.find(f.name);
            if (v == nullptr) continue;
            void* p = field_ptr(data, f);
            if (f.kind == Kind::Buffer) {
                if (v->type() != core::json::Type::Array) { error(t.name, path, "expected an array"); continue; }
                const auto& a = v->as_array();
                f.buffer_resize(p, a.size());
                char* base = static_cast<char*>(f.buffer_data(p));
                Field elem = f;
                elem.kind = f.element;
                elem.size = f.element_size;
                elem.count = 1;
                for (std::size_t i = 0; i < a.size(); ++i) {
                    void* ep = base + i * f.element_size;
                    if (f.element == Kind::Struct) {
                        const schema::Type* s = find_type(f.type);
                        if (s != nullptr) std::memcpy(ep, s->defaults, s->size);
                    }
                    read_scalar(t, path + "[" + std::to_string(i) + "]", elem, a[i], ep);
                }
                if (!f.keyed.empty()) {
                    const Field* key = key_field(f);
                    if (key == nullptr) { error(t.name, path, "keyed needs a StringId or integer field named " + std::string(f.keyed)); continue; }
                    const EntryOrder sorted(f, base, a.size(), codec);
                    bool duplicate = false;
                    for (std::size_t i = 1; i < a.size(); ++i) {
                        const auto left = sorted[i - 1], right = sorted[i];
                        if (key_less(*key, sorted.keys[left], sorted.keys[right])) continue;
                        auto name = core::json::write_line(sorted.keys[left]);
                        name.pop_back();
                        error(t.name, path, path + "[" + std::to_string(left) + "] and " + path + "[" + std::to_string(right) +
                              "] have the same key " + std::string(f.keyed) + " = " + name + ". The list was omitted.");
                        issues.back().duplicate_key = true;
                        duplicate = true;
                        break;
                    }
                    if (duplicate) f.buffer_resize(p, 0);
                    else if (!std::is_sorted(sorted.order.begin(), sorted.order.end())) {
                        const std::vector<char> copy(base, base + a.size() * f.element_size);
                        for (std::size_t i = 0; i < a.size(); ++i)
                            std::memcpy(base + i * f.element_size, copy.data() + sorted[i] * f.element_size, f.element_size);
                    }
                }
            } else if (f.count > 1) {
                if (v->type() != core::json::Type::Array || v->as_array().size() != f.count) { error(t.name, path, "expected an array of " + std::to_string(f.count)); continue; }
                Field elem = f;
                elem.count = 1;
                for (std::uint32_t i = 0; i < f.count; ++i)
                    read_scalar(t, path + "[" + std::to_string(i) + "]", elem, v->as_array()[i], static_cast<char*>(p) + i * f.size);
            } else {
                read_scalar(t, path, f, *v, p);
            }
        }
        for (const Field& f : t.fields) {
            if (f.first_is_field < 0) continue;
            void* p = field_ptr(data, f);
            if (f.buffer_size(p) > 0) std::memcpy(f.buffer_data(p), field_ptr(data, t.fields[static_cast<std::size_t>(f.first_is_field)]), f.element_size);
        }
        for (const auto& [k, v] : object.as_object()) {
            bool known = k == "$v";
            for (const Field& f : t.fields) if (f.name == k) known = true;
            if (known) continue;
            warning(t.name, join(prefix, k), "unknown field, ignored");
            issues.back().unknown_field = true;
        }
        return ok;
    }
};

}  // namespace

// --- docs ---------------------------------------------------------------------------------------
namespace {

std::string kind_text(const Field& f) {
    std::string kind(kind_name(f.kind));
    if (f.kind == Kind::Enum || f.kind == Kind::Struct) { const Type* n = find_type(f.type); if (n) kind += " " + std::string(n->name); }
    if (f.kind == Kind::Buffer) { kind += " of " + std::string(kind_name(f.element)); const Type* n = find_type(f.type); if (n) kind += " " + std::string(n->name); }
    if (f.count > 1) kind += "[" + std::to_string(f.count) + "]";
    return kind;
}

// "group=Stats;show_if=mode=Melee|Ranged" reads "group Stats, show_if mode=Melee or Ranged": a bar would split the docs' table row
std::string inspector_docs_text(std::string_view text) {
    std::string out;
    for (const InspectorItem& item : inspector_items(text)) {
        if (!out.empty()) out += ", ";
        out += std::string(item.key);
        if (!item.value.empty()) out += " " + std::string(item.value);
    }
    for (std::size_t bar = out.find('|'); bar != std::string::npos; bar = out.find('|')) out.replace(bar, 1, " or ");
    return out;
}

void field_table(std::string& out, const Type& t) {
    out += "| Field | Kind | Default | Constraints | Flags | Doc |\n|---|---|---|---|---|---|\n";
    const core::json::Value defaults = to_json(t, t.defaults);
    for (const Field& f : t.fields) {
        std::string dflt;
        if (const auto* d = defaults.find(f.name)) { dflt = core::json::write(*d); while (!dflt.empty() && (dflt.back() == '\n')) dflt.pop_back(); for (char& c : dflt) if (c == '\n') c = ' '; }
        std::string cons;
        if (f.has_min) cons += "min " + core::json::shortest_number(f.min) + " ";
        if (f.has_max) cons += "max " + core::json::shortest_number(f.max) + " ";
        if (f.has_step) cons += "step " + core::json::shortest_number(f.step);
        if (f.quant.active()) {
            if (!cons.empty() && cons.back() != ' ') cons += ' ';
            cons += f.quant.stepped() ? "quantised in steps of " + number_text(f.quant.precision)
                                      : "quantised " + std::to_string(f.quant.bits) + " bits over " + number_text(f.quant.min) + " to " + number_text(f.quant.max) + ", precision " + number_text(f.quant.precision);
        }
        if (f.period > 0) {
            if (!cons.empty() && cons.back() != ' ') cons += ' ';
            cons += "period " + core::json::shortest_number(f.period);
        }
        std::string flags;
        if (f.replicated) flags += "replicated ";
        if (f.predicted) flags += "predicted ";
        if (f.interpolated) flags += "interpolated ";
        if (f.send_to == ReplicateTo::Owner) flags += "owner-only ";
        if (f.send_to == ReplicateTo::NonOwner) flags += "non-owner-only ";
        if (!f.keyed.empty()) flags += "keyed by " + std::string(f.keyed) + " ";
        if (f.not_saved) flags += "not-saved ";
        if (f.hidden) flags += "hidden ";
        if (f.ecef) flags += "ECEF ";
        if (f.read_only) flags += "read-only";
        if (f.mask) flags += (flags.empty() || flags.back() == ' ' ? "" : " ") + std::string("mask of ") + std::string(f.choices) + " ";
        if (!f.shown_when.empty()) {
            // "kind=Point|Spot" reads "kind is Point or Spot": a bar would split the docs' table row
            std::string cond(f.shown_when);
            if (const std::size_t eq = cond.find('='); eq != std::string::npos) cond.replace(eq, 1, " is ");
            for (std::size_t bar = cond.find('|'); bar != std::string::npos; bar = cond.find('|')) cond.replace(bar, 1, " or ");
            flags += std::string(flags.empty() || flags.back() == ' ' ? "" : " ") + "shown when " + cond;
        }
        if (!f.inspector.empty()) flags += std::string(flags.empty() || flags.back() == ' ' ? "" : " ") + "inspector " + inspector_docs_text(f.inspector);
        out += "| " + std::string(f.name) + " | " + kind_text(f) + " | `" + dflt + "` | " + cons + " | " + flags + " | " + std::string(f.doc) + " |\n";
    }
}

std::string names_text(const std::vector<std::uint64_t>& hashes) {
    std::string out;
    for (const std::uint64_t h : hashes) {
        if (!out.empty()) out += ", ";
        if (const Type* t = find_type(h)) out += std::string(t->name);
        else { char b[24]; std::snprintf(b, sizeof b, "0x%016llx", static_cast<unsigned long long>(h)); out += b; }
    }
    return out;
}

}  // namespace

std::vector<InspectorItem> inspector_items(std::string_view text) {
    std::vector<InspectorItem> out;
    while (!text.empty()) {
        const std::size_t semi = text.find(';');
        const std::string_view item = text.substr(0, semi);
        text = semi == std::string_view::npos ? std::string_view{} : text.substr(semi + 1);
        if (item.empty()) continue;
        const std::size_t eq = item.find('=');
        out.push_back(InspectorItem{item.substr(0, eq), eq == std::string_view::npos ? std::string_view{} : item.substr(eq + 1)});
    }
    return out;
}

namespace {
bool field_named(const Type& t, std::string_view name) {
    return std::any_of(t.fields.begin(), t.fields.end(), [name](const Field& f) { return f.name == name; });
}
std::string condition_issue(const Type& t, std::string_view key, std::string_view cond) {
    if (cond.empty()) return std::string(key) + " needs a condition";
    if (cond == "play" || (cond.size() > 2 && cond.ends_with("()"))) return {};
    const std::string_view name = cond.substr(0, cond.find('='));
    if (!field_named(t, name)) return std::string(key) + " names " + std::string(name) + ", which is no field of " + std::string(t.name);
    return {};
}
bool whole_number(std::string_view v) {
    if (v.starts_with('-')) v.remove_prefix(1);
    return !v.empty() && v.size() < 10 && std::all_of(v.begin(), v.end(), [](char c) { return c >= '0' && c <= '9'; });
}
std::string container_issue(std::string_view key, std::string_view value) {
    if (value.empty()) return std::string(key) + " needs a name";
    if (key == "tab") {
        const std::size_t slash = value.find('/');
        if (slash == std::string_view::npos || slash == 0 || slash + 1 == value.size() || value.find('/', slash + 1) != std::string_view::npos)
            return "tab needs <tab group>/<tab>";
    }
    return {};
}
bool container_key(std::string_view key) { return key == "group" || key == "foldout" || key == "tab" || key == "row"; }
// "Reverb:1|Filter:2": foldouts whose header check reads and writes one bit of an unsigned field each
std::string bit_foldouts_issue(const Field& f, std::string_view v) {
    std::uint32_t bits = 0;
    switch (f.kind) {
        case Kind::U8: bits = 8; break;
        case Kind::U16: bits = 16; break;
        case Kind::U32: bits = 32; break;
        default: return "bit_foldouts applies to an unsigned 8, 16 or 32 bit field";
    }
    if (v.empty()) return "bit_foldouts needs <foldout>:<bit> entries";
    while (!v.empty()) {
        const std::size_t bar = v.find('|');
        const std::string_view entry = v.substr(0, bar);
        v = bar == std::string_view::npos ? std::string_view{} : v.substr(bar + 1);
        const std::size_t colon = entry.find(':');
        if (colon == std::string_view::npos || colon == 0) return "bit_foldouts entry " + std::string(entry) + " needs <foldout>:<bit>";
        const std::string_view bit = entry.substr(colon + 1);
        if (!whole_number(bit) || bit.starts_with('-')) return "bit_foldouts entry " + std::string(entry) + " needs a bit value";
        const unsigned long long value = std::strtoull(std::string(bit).c_str(), nullptr, 10);
        if (value == 0 || (value & (value - 1)) != 0 || value >= (1ull << bits)) return "bit_foldouts entry " + std::string(entry) + " needs one bit of the field";
    }
    return {};
}
}  // namespace

std::string inspector_item_issue(const Type& type, const Field* field, const InspectorItem& item) {
    const std::string_view k = item.key, v = item.value;
    if (field == nullptr) {
        if (k == "window") return v.empty() ? "window needs a title" : std::string();
        if (k != "button") return "unknown inspector attribute " + std::string(k) + " on a type";
        std::string_view rest = v;
        const std::string_view method = rest.substr(0, rest.find('|'));
        if (method.empty()) return "button needs a method";
        rest = rest.find('|') == std::string_view::npos ? std::string_view{} : rest.substr(rest.find('|') + 1);
        rest = rest.find('|') == std::string_view::npos ? std::string_view{} : rest.substr(rest.find('|') + 1);
        while (!rest.empty()) {
            const std::size_t comma = rest.find(',');
            const std::string_view place = rest.substr(0, comma);
            rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
            const std::size_t colon = place.find(':');
            const std::string_view pk = place.substr(0, colon), pv = colon == std::string_view::npos ? std::string_view{} : place.substr(colon + 1);
            if (!container_key(pk)) return "button " + std::string(method) + " is placed in " + std::string(pk) + ", which is no group, foldout, tab or row";
            if (std::string why = container_issue(pk, pv); !why.empty()) return "button " + std::string(method) + ": " + why;
        }
        return {};
    }
    if (container_key(k)) return container_issue(k, v);
    if (k == "keyed") return !v.empty() && field->kind == Kind::Buffer && field->element == Kind::Struct ? std::string() : "keyed needs a struct buffer and a field name";
    if (k == "order") return whole_number(v) ? std::string() : "order needs a whole number";
    if (k == "label" || k == "hide_label" || k == "read_only") return {};
    if (k == "title" || k == "info" || k == "warning" || k == "error") return v.empty() ? std::string(k) + " needs a text" : std::string();
    if (k == "show_if" || k == "hide_if" || k == "enable_if" || k == "disable_if") return condition_issue(type, k, v);
    if (k == "table") {
        const bool structs = (field->kind == Kind::Buffer && field->element == Kind::Struct) || (field->kind == Kind::Struct && field->count > 1);
        return structs ? std::string() : "table applies to a list or a fixed array of structs";
    }
    if (k == "bit_foldouts") return bit_foldouts_issue(*field, v);
    if (k == "picker") {
        if (field->kind != Kind::StringId) return "picker applies to a StringId field";
        return v.empty() ? "picker needs a source" : std::string();
    }
    return "unknown inspector attribute " + std::string(k);
}

void docs_components(std::string& out) {
    out += "# Component reference\n\nGenerated by `jage docs` from the schema registry; do not edit.\n";
    for (const Type* t : types()) {
        if (!t->is_component || t->internal) continue;
        out += "\n## " + std::string(t->name) + "\n\nVersion " + std::to_string(t->version) + ", " + std::to_string(t->size) + " bytes" + (t->client ? ", client only (no server chunk package carries it)" : "") + (t->client_chunk ? ", carried by client and server chunks" : "") + (t->carry_on_handover ? ", carried on handover" : "") + (t->not_saved ? ", not saved (no save record holds it)" : "") + (t->bake_input ? ", a bake input (bakes read it from documents, no server chunk package carries it)" : "") + (t->both_sides ? ", in the chunk packages of server and client" : "") + ".\n\n";
        if (!t->doc.empty()) out += std::string(t->doc) + "\n\n";
        if (!t->inspector.empty()) out += "Inspector: " + inspector_docs_text(t->inspector) + ".\n\n";
        field_table(out, *t);
    }
    out += "\n## Structs\n\nThe schema structs that are no component or event: the fields of components and events, and documents read through the schema (the vegetation table, chapter 48).\n";
    for (const Type* t : types()) {
        if (t->is_component || t->is_event || t->is_telemetry || t->internal || !t->enum_entries.empty() || t->fields.empty()) continue;
        out += "\n### " + std::string(t->name) + "\n\nVersion " + std::to_string(t->version) + ", " + std::to_string(t->size) + " bytes.\n\n";
        if (!t->doc.empty()) out += std::string(t->doc) + "\n\n";
        field_table(out, *t);
    }
    out += "\n## Enums\n";
    for (const Type* t : types()) {
        if (t->enum_entries.empty() || t->internal) continue;
        out += "\n- " + std::string(t->name) + ":";
        for (const auto& e : t->enum_entries) out += " " + std::string(e.name) + "=" + std::to_string(e.value);
        out += "\n";
    }
}

namespace {

std::vector<const Type*> sorted_telemetry_types(bool include_internal) {
    std::vector<const Type*> out;
    for (const Type* t : types())
        if (t->is_telemetry && (include_internal || !t->internal)) out.push_back(t);
    std::sort(out.begin(), out.end(), [](const Type* a, const Type* b) { return a->name < b->name; });
    return out;
}

std::string hex64(std::uint64_t v) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "0x%016llx", static_cast<unsigned long long>(v));
    return buf;
}

std::string telemetry_cpp_category(TelemetryCategory c) {
    return c == TelemetryCategory::Crash ? "Crash" : "Usage";
}

void append_telemetry_sections(std::string& out, const std::vector<const Type*>& list, std::string_view heading_prefix) {
    for (const Type* t : list) {
        out += "\n" + std::string(heading_prefix) + " " + std::string(t->name) + "\n\n";
        out += "Version " + std::to_string(t->version) + ", category " + std::string(telemetry_category_name(t->telemetry_category)) +
               ", " + std::to_string(t->size) + " bytes, hash `" + hex64(t->hash) + "`, layout `" + hex64(layout_fingerprint(*t)) + "`.\n\n";
        if (!t->doc.empty()) out += std::string(t->doc) + "\n\n";
        if (!t->inspector.empty()) out += "Inspector: " + inspector_docs_text(t->inspector) + ".\n\n";
        field_table(out, *t);
    }
}

}  // namespace

void docs_telemetry_reference(std::string& out, bool include_internal) {
    out += "# Telemetry event reference\n\nGenerated by `jage telemetry docs` from the schema registry; do not edit.\n";
    const std::vector<const Type*> list = sorted_telemetry_types(include_internal);
    if (list.empty()) {
        out += "\nNo telemetry event is declared in this build.\n";
        return;
    }
    append_telemetry_sections(out, list, "##");
}

void docs_telemetry_cpp(std::string& out, bool include_internal) {
    out += "// <auto-generated> by `jage telemetry generate --cpp` from the schema registry; do not edit. </auto-generated>\n"
           "#pragma once\n"
           "#include <cstdint>\n"
           "#include <string_view>\n"
           "#include <vector>\n\n"
           "#include \"jage/framework/privacy.hpp\"\n"
           "#include \"jage/schema/schema.hpp\"\n\n"
           "namespace jage::framework::telemetry_events {\n\n";
    const std::vector<const Type*> list = sorted_telemetry_types(include_internal);
    for (const Type* t : list) {
        const std::string name(t->name);
        out += "struct " + name + "Spec {\n";
        out += "    static constexpr std::string_view name = \"" + name + "\";\n";
        out += "    static constexpr std::uint64_t hash = " + hex64(t->hash) + "ULL;\n";
        out += "    static constexpr std::uint64_t layout_hash = " + hex64(layout_fingerprint(*t)) + "ULL;\n";
        out += "    static constexpr std::uint32_t version = " + std::to_string(t->version) + "u;\n";
        out += "    static constexpr ::jage::schema::TelemetryCategory category = ::jage::schema::TelemetryCategory::" +
               telemetry_cpp_category(t->telemetry_category) + ";\n";
        out += "    template <typename T>\n";
        out += "    [[nodiscard]] static bool record(const T& event, std::vector<::jage::schema::Issue>* issues = nullptr) {\n";
        out += "        static_assert(sizeof(T) == " + std::to_string(t->size) + ", \"telemetry event layout size mismatch\");\n";
        out += "        const ::jage::schema::Type* type = ::jage::schema::find_type(hash);\n";
        out += "        if (type == nullptr) return false;\n";
        out += "        return ::jage::framework::record_telemetry(*type, &event, issues);\n";
        out += "    }\n";
        out += "};\n\n";
    }
    out += "struct DeclaredEvent {\n"
           "    std::string_view name;\n"
           "    std::uint64_t hash;\n"
           "    std::uint64_t layout_hash;\n"
           "    std::uint32_t version;\n"
           "    ::jage::schema::TelemetryCategory category;\n"
           "};\n\n"
           "inline constexpr DeclaredEvent kDeclaredTelemetryEvents[] = {\n";
    for (const Type* t : list) {
        out += "    {\"" + std::string(t->name) + "\", " + hex64(t->hash) + "ULL, " + hex64(layout_fingerprint(*t)) + "ULL, " +
               std::to_string(t->version) + "u, ::jage::schema::TelemetryCategory::" + telemetry_cpp_category(t->telemetry_category) + "},\n";
    }
    if (list.empty()) out += "    {\"\", 0ULL, 0ULL, 0u, ::jage::schema::TelemetryCategory::Usage},\n";
    out += "};\n"
           "inline constexpr std::size_t kDeclaredTelemetryEventCount = " + std::to_string(list.size()) + "u;\n\n"
           "}  // namespace jage::framework::telemetry_events\n";
}

core::json::Value telemetry_inspector_json(bool include_internal) {
    using core::json::Array;
    using core::json::Object;
    using core::json::Value;
    const auto items_json = [](std::string_view text) {
        Array arr;
        for (const InspectorItem& it : inspector_items(text))
            arr.emplace_back(Object{{"key", Value(std::string(it.key))}, {"value", Value(std::string(it.value))}});
        return arr;
    };
    Array events;
    for (const Type* t : sorted_telemetry_types(include_internal)) {
        Array fields;
        for (const Field& f : t->fields) {
            Object fo{{"name", Value(std::string(f.name))}, {"kind", Value(std::string(kind_name(f.kind)))},
                      {"count", Value(static_cast<std::uint64_t>(f.count))}, {"hidden", Value(f.hidden)},
                      {"read_only", Value(f.read_only)}};
            if (f.kind == Kind::Enum || f.kind == Kind::Struct) {
                if (const Type* nt = find_type(f.type)) {
                    fo.emplace_back("type", Value(std::string(nt->name)));
                    if (!nt->enum_entries.empty()) {
                        Array evs;
                        for (const EnumEntry& en : nt->enum_entries)
                            evs.emplace_back(Object{{"name", Value(std::string(en.name))}, {"value", Value(en.value)}});
                        fo.emplace_back("enum_values", Value(std::move(evs)));
                    }
                }
            } else if (f.kind == Kind::Buffer) {
                if (!f.keyed.empty()) fo.emplace_back("keyed", Value(std::string(f.keyed)));
                fo.emplace_back("element", Value(std::string(kind_name(f.element))));
                if (const Type* nt = find_type(f.type)) fo.emplace_back("type", Value(std::string(nt->name)));
            }
            if (f.has_min) fo.emplace_back("min", Value(f.min));
            if (f.has_max) fo.emplace_back("max", Value(f.max));
            if (f.has_step) fo.emplace_back("step", Value(f.step));
            if (!f.doc.empty()) fo.emplace_back("doc", Value(std::string(f.doc)));
            if (!f.group.empty()) fo.emplace_back("group", Value(std::string(f.group)));
            if (!f.choices.empty()) fo.emplace_back("choices", Value(std::string(f.choices)));
            if (!f.inspector.empty()) fo.emplace_back("inspector", Value(items_json(f.inspector)));
            fields.emplace_back(std::move(fo));
        }
        Object eo{{"name", Value(std::string(t->name))}, {"hash", Value(hex64(t->hash))},
                  {"layout_hash", Value(hex64(layout_fingerprint(*t)))},
                  {"version", Value(static_cast<std::uint64_t>(t->version))},
                  {"category", Value(std::string(telemetry_category_name(t->telemetry_category)))},
                  {"size", Value(static_cast<std::uint64_t>(t->size))},
                  {"doc", Value(std::string(t->doc))},
                  {"inspector", Value(items_json(t->inspector))},
                  {"fields", Value(std::move(fields))}};
        events.emplace_back(std::move(eo));
    }
    return Value(Object{{"format", Value("jage-telemetry-inspector")}, {"version", Value(std::uint64_t{1})},
                        {"events", Value(std::move(events))}});
}

void docs_telemetry_inspector(std::string& out, bool include_internal) {
    out += core::json::write(telemetry_inspector_json(include_internal)) + "\n";
}

void docs_events(std::string& out) {
    out += "# Event reference\n\nGenerated by `jage docs` from the schema registry; do not edit.\n";
    const std::span<const Type* const> all = types();
    const bool any_game = std::any_of(all.begin(), all.end(), [](const Type* t) { return t->is_event && !t->internal; });
    const std::vector<const Type*> telemetry = sorted_telemetry_types(false);
    if (!any_game && telemetry.empty()) out += "\nNo event is declared in this build.\n";
    for (const Type* t : all) {
        if (!t->is_event || t->internal) continue;
        out += "\n## " + std::string(t->name) + "\n\nVersion " + std::to_string(t->version) + ", " + std::to_string(t->size) + " bytes, route " + std::string(event_route_name(t->route)) + (t->admission ? ", passes an open admission (never held)" : "") + ".\n\n";
        if (!t->doc.empty()) out += std::string(t->doc) + "\n\n";
        field_table(out, *t);
    }
    if (!telemetry.empty()) {
        out += "\n## Telemetry events\n\nVersioned telemetry events gated by category consent (manual 51).\n";
        append_telemetry_sections(out, telemetry, "###");
    }
}

void docs_systems(std::string& out) {
    out += "# System reference\n\nGenerated by `jage docs` from the schema registry; do not edit.\n\n";
    out += "| System | Subsystem | Group | Rate | Phase | Order | Reads | Writes | Hash | Doc |\n|---|---|---|---|---|---|---|---|---|---|\n";
    std::vector<const SystemType*> sorted;
    for (const SystemType* s : systems())
        if (!s->internal && !s->script) sorted.push_back(s);
    std::stable_sort(sorted.begin(), sorted.end(), [](const SystemType* a, const SystemType* b) { return a->subsystem != b->subsystem ? a->subsystem < b->subsystem : a->name < b->name; });
    for (const SystemType* s : sorted) {
        char hash[24];
        std::snprintf(hash, sizeof hash, "0x%016llx", static_cast<unsigned long long>(s->hash));
        out += "| " + std::string(s->name) + " | " + std::string(s->subsystem) + " | " + std::string(system_group_name(s->group)) + " | " +
               (s->hz == 0 ? std::string("every step") : std::to_string(s->hz) + " Hz") + " | " + std::to_string(s->phase) + " | " + std::to_string(s->order) + " | " +
               names_text(s->reads) + " | " + names_text(s->writes) + " | `" + hash + "` | " + std::string(s->doc) + " |\n";
    }
}

namespace {

bool probe_round_trip() {
    for (const Type* t : types()) {
        if (!t->is_component && !t->is_event && !t->is_telemetry) continue;
        std::vector<char> buf(t->size);
        if (!t->trivial) t->copy(buf.data(), t->defaults);  // a constructed instance, as from_json requires
        std::vector<Issue> issues;
        const bool ok = from_json(*t, to_json(*t, t->defaults), buf.data(), issues) &&
                        core::json::write(to_json(*t, buf.data())) == core::json::write(to_json(*t, t->defaults));
        if (!t->trivial) t->destroy(buf.data());
        if (!ok) return false;
    }
    return true;
}

}  // namespace

bool intern_under(std::uint64_t hash, std::string_view text) {
    bool displaced = false;
    {
        const InternLock lock;
        auto& t = intern_table();
        const auto it = t.find(hash);
        if (it != t.end()) return it->second == text;
        const auto learnt = learnt_table().find(hash);
        displaced = learnt != learnt_table().end() && learnt->second != text;
        t.emplace(hash, std::string(text));
    }
    if (displaced) core::emit(core::Severity::Warning, "schema", "a text another process sent under a hash gives way to this process's own text of it");
    return true;
}

const HashedText* intern_texts(std::span<const HashedText> texts) {
    if (texts.empty()) return nullptr;
    // the copies are made outside the lock, which every reader of a name waits for
    std::unordered_map<std::uint64_t, std::string> fresh;
    fresh.reserve(texts.size());
    for (const HashedText& t : texts) fresh.emplace(t.hash, std::string(t.text));
    bool displaced = false;
    {
        const InternLock lock;
        auto& own = intern_table();
        for (const HashedText& t : texts) {
            if (const auto it = own.find(t.hash); it != own.end() && it->second != t.text) return &t;
            const auto learnt = learnt_table().find(t.hash);
            displaced = displaced || (learnt != learnt_table().end() && learnt->second != t.text);
        }
        own.merge(fresh);
    }
    if (displaced) core::emit(core::Severity::Warning, "schema", "a text another process sent under a hash gives way to this process's own text of it");
    return nullptr;
}

std::uint64_t intern_locks() noexcept { return t_intern_locks; }

Learnt learn_text(std::uint64_t hash, std::string_view text) {
    const InternLock lock;
    if (const auto own = intern_table().find(hash); own != intern_table().end()) return own->second == text ? Learnt::Known : Learnt::Mismatch;
    auto& t = learnt_table();
    if (const auto it = t.find(hash); it != t.end()) return it->second == text ? Learnt::Known : Learnt::Mismatch;
    if (t.size() >= g_learnt_cap) return Learnt::Full;
    t.emplace(hash, std::string(text));
    return Learnt::Added;
}

void set_learnt_cap(std::size_t cap) noexcept {
    const InternLock lock;
    g_learnt_cap = cap;
}

bool try_intern(std::string_view text, StringId& out) {
    out = StringId{};
    if (text.empty()) return true;
    const StringId id{core::fnv1a64(text)};
    if (!intern_under(id.hash, text)) return false;
    out = id;
    return true;
}

StringId intern(std::string_view text) {
    StringId id;
    if (!try_intern(text, id)) {
        core::emit(core::Severity::Error, "schema", "string hash collision in the intern table");
        return StringId{core::fnv1a64(text)};
    }
    return id;
}

std::string_view intern_text(StringId id) noexcept {
    if (id.hash == 0) return {};
    const InternLock lock;
    if (const auto it = intern_table().find(id.hash); it != intern_table().end()) return it->second;
    const auto it = learnt_table().find(id.hash);
    return it == learnt_table().end() ? std::string_view{} : std::string_view(it->second);
}

std::string_view kind_name(Kind k) noexcept { return kKindNames[static_cast<int>(k)]; }

std::string_view event_route_name(EventRoute r) noexcept {
    switch (r) {
        case EventRoute::Local: return "local";
        case EventRoute::ServerToClients: return "server-to-clients";
        case EventRoute::ServerToOwner: return "server-to-owner";
        case EventRoute::ClientToServer: return "client-to-server";
    }
    return "local";
}

std::string_view telemetry_category_name(TelemetryCategory c) noexcept {
    switch (c) {
        case TelemetryCategory::Usage: return "usage";
        case TelemetryCategory::Crash: return "crash";
    }
    return "usage";
}

std::string_view system_group_name(SystemGroup g) noexcept {
    switch (g) {
        case SystemGroup::Simulation: return "simulation";
        case SystemGroup::LateSimulation: return "late-simulation";
        case SystemGroup::Presentation: return "presentation";
        case SystemGroup::Input: return "input";
        case SystemGroup::Predicted: return "predicted";
    }
    return "simulation";
}

std::span<const Type* const> types() noexcept {
    check_read("the type table");
    const std::vector<const Type*>* view = g_sorted_types.load(std::memory_order_acquire);
    if (view == nullptr || view->size() != type_store().count.load(std::memory_order_acquire)) {
        std::lock_guard lock(g_registry_mutex);
        view = g_sorted_types.load(std::memory_order_relaxed);
        TypeStore& store = type_store();
        const std::size_t n = store.count.load(std::memory_order_relaxed);
        if (view == nullptr || view->size() != n) {
            auto* fresh = new std::vector<const Type*>();
            fresh->reserve(n);
            for (std::size_t i = 0; i < n; ++i) fresh->push_back(store.chunks[i / kTypeChunk].load(std::memory_order_relaxed)[i % kTypeChunk]);
            std::sort(fresh->begin(), fresh->end(), [](const Type* a, const Type* b) { return a->name < b->name; });
            if (view != nullptr) retired_sorted_types().push_back(view);
            g_sorted_types.store(fresh, std::memory_order_release);
            view = fresh;
        }
    }
    return std::span<const Type* const>(view->data(), view->size());
}
const Type* find_type(std::string_view name) noexcept {
    check_read(name);
    return find_mutable(name);
}
const Type* find_type(std::uint64_t hash) noexcept {
    check_read("a type by hash");
    return find_hash(hash);
}

namespace {

// The widest component a hint may name for a kind, 0 for kinds a hint does not apply to.
std::uint32_t quantisation_bits_limit(Kind k, std::uint32_t size) noexcept {
    switch (k) {
        case Kind::I8: case Kind::I16: case Kind::I32: case Kind::I64: case Kind::U8: case Kind::U16: case Kind::U32: case Kind::U64: return size * 8;
        case Kind::F32: case Kind::Vec2: case Kind::Vec3: case Kind::Vec4: case Kind::Quat: case Kind::Color: return 32;
        case Kind::F64: case Kind::Vec3d: case Kind::Quatd: return 62;  // a bounded lane's top integer 2^bits - 1 is exact up to 62 bits
        default: return 0;
    }
}

// A hint that cannot be honoured is an Error and is dropped: the field stays usable, it just travels at full precision.
void check_quantisation(Type& t) {
    for (Field& f : t.fields) {
        if (!f.quant.active()) continue;
        const Kind k = f.kind == Kind::Buffer ? f.element : f.kind;
        const std::uint32_t limit = quantisation_bits_limit(k, f.kind == Kind::Buffer ? f.element_size : f.size);
        std::string why;
        if (limit == 0) why = "quantisation applies to numbers, vectors, quaternions and colours";
        else if (!f.replicated) why = "quantisation needs a replicated field";
        else if (f.quant.bits == Quantisation::kInvalid) why = "quantisation needs at least one bit, or a precision above zero, over a finite range with min below max";
        else if (f.quant.stepped()) {
            if (!(f.quant.precision > 0) || !std::isfinite(f.quant.precision)) why = "a quantisation step needs a precision above zero";
            else if (k != Kind::F32 && k != Kind::F64 && k != Kind::Vec2 && k != Kind::Vec3 && k != Kind::Vec4 && k != Kind::Quat && k != Kind::Color && k != Kind::Vec3d && k != Kind::Quatd)
                why = "a quantisation step applies to floating-point kinds";
        }
        else if (!(f.quant.max > f.quant.min) || !std::isfinite(f.quant.min) || !std::isfinite(f.quant.max)) why = "quantisation needs a finite range with min below max";
        else if (f.quant.bits > limit) why = "quantisation of " + std::to_string(f.quant.bits) + " bits does not fit a component of the kind, which takes at most " + std::to_string(limit);
        if (why.empty()) continue;
        core::emit(core::Severity::Error, "schema", std::string(t.name) + "." + std::string(f.name) + ": " + why);
        f.quant = Quantisation{};
    }
}

// A period that replication cannot apply is an Error and is dropped: the field then compares plainly.
void check_period(Type& t) {
    // a nested struct that marks no field replicated is sent whole
    const bool sent_whole = !t.is_component && !t.is_event && std::none_of(t.fields.begin(), t.fields.end(), [](const Field& f) { return f.replicated; });
    for (Field& f : t.fields) {
        if (f.period == 0) continue;
        const Kind k = f.kind;
        std::string why;
        if (!(f.period > 0) || !std::isfinite(f.period)) why = "a period needs a finite number above zero";
        else if (k == Kind::Buffer) why = "a period applies to a buffer's element struct, not the buffer";
        else if (k != Kind::F32 && k != Kind::F64 && k != Kind::Vec2 && k != Kind::Vec3 && k != Kind::Vec4 && k != Kind::Vec3d)
            why = "a period applies to f32, f64 and their vectors";
        else if (!f.replicated && !sent_whole) why = "a period needs a replicated field";
        if (why.empty()) continue;
        core::emit(core::Severity::Error, "schema", std::string(t.name) + "." + std::string(f.name) + ": " + why);
        f.period = 0;
    }
}

// A buffer's first_is names a scalar of its element's kind and size beside it; else an Error, and the link is dropped.
void resolve_first_is(Type& t) {
    for (Field& f : t.fields) {
        f.first_is_field = -1;
        if (f.first_is.empty()) continue;
        for (std::size_t j = 0; j < t.fields.size(); ++j) {
            const Field& s = t.fields[j];
            if (s.name == f.first_is && f.kind == Kind::Buffer && s.kind == f.element && s.size == f.element_size && s.count == 1 && s.kind != Kind::Struct) f.first_is_field = static_cast<std::int32_t>(j);
        }
        if (f.first_is_field >= 0) continue;
        core::emit(core::Severity::Error, "schema", std::string(t.name) + "." + std::string(f.name) + ": first_is needs a buffer and a scalar field of its element's kind, " + std::string(f.first_is) + " is not one");
        f.first_is = {};
    }
}

// Only a component stays out of save records; a mark on anything else is an Error and is cleared.
void check_not_saved(Type& t) {
    if (t.is_component) return;
    if (t.not_saved) core::emit(core::Severity::Error, "schema", std::string(t.name) + ": only a component stays out of save records");
    t.not_saved = false;
    t.carry_on_handover = false;
    for (Field& f : t.fields) {
        if (f.not_saved) core::emit(core::Severity::Error, "schema", std::string(t.name) + "." + std::string(f.name) + ": only a component's field stays out of save records");
        f.not_saved = false;
    }
}

// A first_is pair holds one value: a not_saved mark on one side only is an Error, and both marks are cleared.
void check_first_is_marks(Type& t) {
    for (Field& f : t.fields) {
        if (f.first_is_field < 0) continue;
        Field& s = t.fields[static_cast<std::size_t>(f.first_is_field)];
        if (f.not_saved == s.not_saved) continue;
        core::emit(core::Severity::Error, "schema", std::string(t.name) + "." + std::string(f.not_saved ? f.name : s.name) + ": not_saved on one side of the first_is pair " + std::string(f.name) + " and " + std::string(s.name) + "; mark both or neither");
        f.not_saved = false;
        s.not_saved = false;
    }
}

// Each inspector attribute a type or field carries is checked; an invalid one is an Error and the inspector ignores it.
void check_inspector(const Type& t) {
    for (const InspectorItem& item : inspector_items(t.inspector)) {
        const std::string issue = inspector_item_issue(t, nullptr, item);
        if (!issue.empty()) core::emit(core::Severity::Error, "schema", std::string(t.name) + ": " + issue);
    }
    for (const Field& f : t.fields)
        for (const InspectorItem& item : inspector_items(f.inspector)) {
            const std::string issue = inspector_item_issue(t, &f, item);
            if (!issue.empty()) core::emit(core::Severity::Error, "schema", std::string(t.name) + "." + std::string(f.name) + ": " + issue);
        }
}

// Only a client-to-server event passes an open admission; a mark on anything else is an Error and is cleared.
void check_admission(Type& t) {
    if (!t.admission || (t.is_event && t.route == EventRoute::ClientToServer)) return;
    core::emit(core::Severity::Error, "schema", std::string(t.name) + ": only a client-to-server event passes an open admission");
    t.admission = false;
}

bool same_double(double a, double b) noexcept { return std::memcmp(&a, &b, sizeof(double)) == 0; }

bool same_field(const Field& a, const Field& b) noexcept {
    return a.name == b.name && a.kind == b.kind && a.offset == b.offset && a.size == b.size && a.count == b.count &&
           a.type == b.type && a.element == b.element && a.element_size == b.element_size &&
           same_double(a.min, b.min) && same_double(a.max, b.max) && same_double(a.step, b.step) &&
           a.has_min == b.has_min && a.has_max == b.has_max && a.has_step == b.has_step &&
           a.replicated == b.replicated && a.predicted == b.predicted && a.hidden == b.hidden && a.read_only == b.read_only &&
           a.interpolated == b.interpolated && a.not_sent == b.not_sent && a.ledger == b.ledger && a.not_saved == b.not_saved &&
           a.send_to == b.send_to && a.ecef == b.ecef && same_double(a.period, b.period) &&
           a.quant.bits == b.quant.bits && same_double(a.quant.min, b.quant.min) && same_double(a.quant.max, b.quant.max) &&
           same_double(a.quant.precision, b.quant.precision) && a.doc == b.doc && a.first_is == b.first_is && a.keyed == b.keyed && a.choices == b.choices && a.mask == b.mask && a.loop_fraction == b.loop_fraction && a.shown_when == b.shown_when && a.inspector == b.inspector &&
           a.first_is_field == b.first_is_field && a.inline_capacity == b.inline_capacity &&
           a.buffer_size == b.buffer_size && a.buffer_resize == b.buffer_resize && a.buffer_data == b.buffer_data;
}

bool same_type(const Type& a, const Type& b) noexcept {
    if (a.name != b.name || a.hash != b.hash || a.version != b.version || a.size != b.size || a.align != b.align ||
        a.is_component != b.is_component || a.is_event != b.is_event || a.is_telemetry != b.is_telemetry ||
        a.telemetry_category != b.telemetry_category || a.presentation != b.presentation ||
        a.enableable != b.enableable || a.not_saved != b.not_saved || a.client_chunk != b.client_chunk || a.carry_on_handover != b.carry_on_handover || a.bake_input != b.bake_input || a.both_sides != b.both_sides || a.route != b.route || a.admission != b.admission ||
        a.doc != b.doc || a.inspector != b.inspector || a.copy != b.copy || a.destroy != b.destroy || a.trivial != b.trivial ||
        a.relocatable != b.relocatable || a.internal != b.internal || a.widget != b.widget || a.engine_owned != b.engine_owned ||
        a.module != b.module || a.client != b.client || a.place != b.place)
        return false;
    if (a.fields.size() != b.fields.size() || a.enum_entries.size() != b.enum_entries.size()) return false;
    for (std::size_t i = 0; i < a.fields.size(); ++i)
        if (!same_field(a.fields[i], b.fields[i])) return false;
    for (std::size_t i = 0; i < a.enum_entries.size(); ++i)
        if (a.enum_entries[i].name != b.enum_entries[i].name || a.enum_entries[i].value != b.enum_entries[i].value) return false;
    if (a.defaults != b.defaults) {
        if (a.defaults == nullptr || b.defaults == nullptr) return false;
        if (a.size != 0 && std::memcmp(a.defaults, b.defaults, a.size) != 0) return false;
    }
    return true;
}

bool owner_has_attached_locked(std::uint64_t owner) {
    return scan_types([owner](const Type& t) { return std::any_of(t.migrations.begin(), t.migrations.end(), [owner](const Migration& m) { return m.owner == owner; }); }) != nullptr;
}

bool owner_referenced_locked(std::uint64_t owner) {
    if (owner == 0) return false;
    const auto mine = [owner](const PendingMigration& m) { return m.step.owner == owner; };
    return owner_has_attached_locked(owner) ||
           std::any_of(pending_migrations().begin(), pending_migrations().end(), mine) ||
           std::any_of(queued_migrations().begin(), queued_migrations().end(), mine);
}

void prune_abandoned_owners_locked(std::span<const std::uint64_t> candidates) {
    for (const std::uint64_t owner : candidates)
        if (owner != 0 && abandoned_owners().count(owner) != 0 && !owner_referenced_locked(owner)) abandoned_owners().erase(owner);
}

void attach_pending_migrations_locked(Type& t) {
    auto& pend = pending_migrations();
    std::vector<std::uint64_t> replaced;
    for (auto it = pend.begin(); it != pend.end();) {
        if (it->type == t.name) {
            std::erase_if(t.migrations, [&](const Migration& e) {
                if (e.from == it->step.from && is_abandoned_locked(e.owner)) { replaced.push_back(e.owner); return true; }
                return false;
            });
            t.migrations.push_back(it->step);
            it = pend.erase(it);
        } else {
            ++it;
        }
    }
    if (!replaced.empty()) prune_abandoned_owners_locked(replaced);
}

// The queued migrations of registered types, at a point where no reader is open; the number attached.
std::size_t attach_queued_migrations_locked() {
    auto& q = queued_migrations();
    const std::size_t n = q.size();
    std::vector<std::uint64_t> replaced;
    for (const PendingMigration& m : q)
        if (Type* t = find_mutable(m.type)) {
            std::erase_if(t->migrations, [&](const Migration& e) {
                if (e.from == m.step.from && is_abandoned_locked(e.owner)) { replaced.push_back(e.owner); return true; }
                return false;
            });
            t->migrations.push_back(m.step);
        }
    q.clear();
    if (!replaced.empty()) prune_abandoned_owners_locked(replaced);
    return n;
}

// A new entry is complete before its count is published; false when the store is full.
bool publish_new_locked(Type&& t) {
    TypeStore& store = type_store();
    const std::size_t i = store.count.load(std::memory_order_relaxed);
    if (t_state.batch_reserve > 0) {
        --t_state.batch_reserve;
        --g_reserved_types;
    } else if (i + g_reserved_types >= store.capacity) {
        return false;
    }
    t.revision = 1;
    t.name = owned_names().emplace_back(t.name);
    own_texts_locked(t);
    Type* n = new Type(std::move(t));  // registry entries live for the process
    attach_pending_migrations_locked(*n);
    Type** chunk = store.chunks[i / kTypeChunk].load(std::memory_order_relaxed);
    if (chunk == nullptr) {
        chunk = new Type*[kTypeChunk]();
        store.chunks[i / kTypeChunk].store(chunk, std::memory_order_release);
    }
    chunk[i % kTypeChunk] = n;
    std::atomic<const TypeNode*>& head = store.by_hash[n->hash % kTypeBuckets];
    head.store(new TypeNode{n->hash, n, head.load(std::memory_order_relaxed)}, std::memory_order_release);
    store.count.store(i + 1, std::memory_order_release);
    return true;
}

void free_retired_sorted_types_locked() {
    for (const std::vector<const Type*>* view : retired_sorted_types()) delete view;
    retired_sorted_types().clear();
}

// At a safe point: the new types published since the last one are noticed now.
void take_unnoticed_locked(std::vector<std::uint64_t>& changed) {
    auto& unnoticed = unnoticed_types();
    if (unnoticed.empty()) return;
    changed.insert(changed.end(), unnoticed.begin(), unnoticed.end());
    unnoticed.clear();
    g_registration_revision.fetch_add(1, std::memory_order_acq_rel);
}

// Everything a changed definition replaces; the lookup keys (name, hash) are never written after publication.
void assign_definition(Type& to, Type&& from) {
    to.version = from.version;
    to.size = from.size;
    to.align = from.align;
    to.is_component = from.is_component;
    to.is_event = from.is_event;
    to.is_telemetry = from.is_telemetry;
    to.telemetry_category = from.telemetry_category;
    to.presentation = from.presentation;
    to.enableable = from.enableable;
    to.not_saved = from.not_saved;
    to.client_chunk = from.client_chunk;
    to.carry_on_handover = from.carry_on_handover;
    to.bake_input = from.bake_input;
    to.both_sides = from.both_sides;
    to.route = from.route;
    to.admission = from.admission;
    to.doc = from.doc;
    to.fields = std::move(from.fields);
    to.migrations = std::move(from.migrations);
    to.enum_entries = std::move(from.enum_entries);
    to.defaults = from.defaults;
    to.defaults_owner = std::move(from.defaults_owner);
    to.copy = from.copy;
    to.destroy = from.destroy;
    to.trivial = from.trivial;
    to.relocatable = from.relocatable;
    to.internal = from.internal;
    to.engine_owned = from.engine_owned;
    to.widget = from.widget;
    to.module = from.module;
    to.client = from.client;
    to.place = from.place;
    to.revision = from.revision;
    to.inspector = from.inspector;
}
// A new member of Type fails here until assign_definition copies it.
struct AnyMember {
    template <typename T> operator T() const noexcept;
};
template <typename T, std::size_t... I> constexpr bool brace_constructible(std::index_sequence<I...>) {
    return requires { T{(void(I), AnyMember{})...}; };
}
template <typename T, std::size_t N = 0> constexpr std::size_t member_count() {
    if constexpr (brace_constructible<T>(std::make_index_sequence<N + 1>{})) return member_count<T, N + 1>();
    else return N;
}
static_assert(member_count<Type>() == 36, "a Type member was added: copy it in assign_definition");

std::string full_text(std::string_view name) {
    return "type " + std::string(name) + " refused: the schema registry is full (" + std::to_string(type_store().capacity) + " types)";
}

// A name belongs to one module: a reload replaces its own type, never a linked module's; empty when t may replace it.
std::string foreign_text(const Type& existing, const Type& t, bool linked) {
    if (existing.module == t.module) return {};
    if (!linked && std::ranges::find(core::modules(), existing.module, &core::ModuleIdentity::name) == core::modules().end()) return {};
    const auto owner = [](std::string_view m) { return m.empty() ? std::string("the engine or a game's code") : "the module " + std::string(m); };
    return "type " + std::string(t.name) + " refused: " + owner(existing.module) + " declares it, and " + owner(t.module) + " declares it again";
}

// False when a new type finds the store full or its name is another module's; `refused` then names it for an emit after the lock.
bool apply_one_locked(Type&& t, std::vector<std::uint64_t>& changed, std::string& refused) {
    Type* existing = find_mutable(t.name);
    if (existing != nullptr) {
        if (refused = foreign_text(*existing, t, false); !refused.empty()) return false;
        if (same_type(*existing, t)) return true;
        t.migrations = existing->migrations;  // keep migrations registered before a re-registration
        RetiredGeneration prev;
        prev.fields = std::move(existing->fields);
        prev.enum_entries = std::move(existing->enum_entries);
        prev.defaults_owner = std::move(existing->defaults_owner);
        retired_by_type()[existing->hash] = std::move(prev);
        t.revision = existing->revision + 1;
        own_texts_locked(t);
        assign_definition(*existing, std::move(t));
        g_registration_revision.fetch_add(1, std::memory_order_acq_rel);
        changed.push_back(existing->hash);
        attach_pending_migrations_locked(*existing);
        return true;
    }
    const std::uint64_t hash = t.hash;
    const std::string_view name = t.name;
    if (!publish_new_locked(std::move(t))) {
        refused = full_text(name);
        return false;
    }
    g_registration_revision.fetch_add(1, std::memory_order_acq_rel);
    changed.push_back(hash);
    return true;
}

void notify_safe_point(const std::vector<SafePointHook>& hooks, const std::vector<std::uint64_t>& changed) {
    if (changed.empty()) return;
    for (const SafePointHook hook : hooks) hook(changed);
}

}  // namespace

ReadScope::ReadScope(const char* subsystem) noexcept : counted_(open_scope(subsystem)) {}
ReadScope::~ReadScope() noexcept { close_scope(counted_); }
FrameScope::FrameScope() noexcept {
    ++t_state.frame_depth;
    counted_ = open_scope(nullptr);
}
bool FrameScope::counted() const noexcept { return counted_; }
FrameScope::~FrameScope() noexcept {
    close_scope(counted_);
    --t_state.frame_depth;
}
// Off the owner, the caller's own counted scope holds every change back until the join ends.
OwnerJoin::OwnerJoin() noexcept : opened_(!on_owner()) {
    if (opened_) counted_ = open_scope("join");
    g_owner_joining.fetch_add(1, std::memory_order_acq_rel);
}
OwnerJoin::~OwnerJoin() noexcept {
    g_owner_joining.fetch_sub(1, std::memory_order_acq_rel);
    if (opened_) close_scope(counted_);
}

void set_worker_thread(bool on) noexcept { t_state.worker = on; }
bool is_worker_thread() noexcept { return t_state.worker; }
void record_owner_thread() noexcept {
    if (t_state.worker || g_owner_key.load(std::memory_order_acquire) != 0) return;
    std::uint64_t none = 0;
    (void)g_owner_key.compare_exchange_strong(none, this_key(), std::memory_order_acq_rel);
}
void set_owner_thread() noexcept {
    const std::uint64_t previous = g_owner_key.exchange(this_key(), std::memory_order_acq_rel);
    if (previous == 0 || previous == this_key()) return;
    const std::size_t n = g_slot_count.load(std::memory_order_acquire);
    for (std::size_t i = 0; i < n; ++i) {
        ReaderSlot* slot = slot_at(i);
        if (slot->key.load(std::memory_order_relaxed) == previous && slot->depth.load(std::memory_order_relaxed) != 0)
            core::emit(core::Severity::Error, "schema", "schema ownership moved while the previous owner, thread " + std::to_string(previous) + ", held a read scope");
    }
}
bool is_owner_thread() noexcept { return on_owner(); }
bool in_frame() noexcept { return t_state.frame_depth > 0; }
bool read_cover_for_job() noexcept { return t_state.depth > 0 || on_owner() || g_owner_key.load(std::memory_order_acquire) == 0; }
void set_job_read_cover(bool covered) noexcept { t_state.job_cover = covered; }
void set_job_waiter_cover(bool covered) noexcept { t_state.waiter_cover = covered; }
void set_read_check(bool on) noexcept { g_read_check.store(on ? 1 : 0, std::memory_order_relaxed); }

std::size_t pending_registration_count() noexcept {
    std::lock_guard lock(g_registry_mutex);
    return pending_registrations().size();
}

bool has_pending_registration(std::uint64_t hash) noexcept {
    std::lock_guard lock(g_registry_mutex);
    for (const Type& t : pending_registrations())
        if (t.hash == hash) return true;
    return false;
}

void add_safe_point_hook(SafePointHook hook) {
    if (hook == nullptr) return;
    std::lock_guard lock(g_registry_mutex);
    auto& hooks = safe_point_hooks();
    if (std::find(hooks.begin(), hooks.end(), hook) == hooks.end()) hooks.push_back(hook);
}

std::size_t retired_generation_count() noexcept {
    std::lock_guard lock(g_registry_mutex);
    return retired_by_type().size();
}

std::size_t retired_generation_count(std::uint64_t type_hash) noexcept {
    std::lock_guard lock(g_registry_mutex);
    return retired_by_type().contains(type_hash) ? 1u : 0u;
}

std::uint64_t registration_revision() noexcept { return g_registration_revision.load(std::memory_order_acquire); }

void set_type_capacity_for_tests(std::size_t capacity) noexcept {
    std::lock_guard lock(g_registry_mutex);
    type_store().capacity = std::min(capacity, kTypeChunk * kTypeChunks);
}
void set_drain_bound_for_tests(std::int64_t ns) noexcept { g_drain_bound_ns.store(ns > 0 ? ns : 100'000'000, std::memory_order_relaxed); }
void refuse_system_drains_for_tests(int skip, int count) noexcept {
    g_skip_system_drains.store(skip, std::memory_order_relaxed);
    g_refuse_system_drains.store(count, std::memory_order_relaxed);
}
void refuse_drains_for_tests(int skip, int count) noexcept {
    g_skip_drains.store(skip, std::memory_order_relaxed);
    g_refuse_drains.store(count, std::memory_order_relaxed);
}
void forget_owner_for_tests() noexcept { g_owner_key.store(0, std::memory_order_release); }
bool apply_pending_for_tests() noexcept { return g_apply_pending.load(std::memory_order_seq_cst) != 0; }
std::size_t reader_slots_in_use_for_tests() noexcept {
    std::lock_guard lock(g_slot_mutex);
    return g_slot_count.load(std::memory_order_relaxed) - free_slots().size();
}

namespace {

std::string bound_text() { return std::to_string(g_drain_bound_ns.load(std::memory_order_relaxed) / 1'000'000) + " ms"; }

// The notices of new types and the freeing of replaced tables, at a point where no reader is open.
void settle_locked(std::vector<std::uint64_t>& changed, std::vector<SafePointHook>& hooks) {
    take_unnoticed_locked(changed);
    free_retired_sorted_types_locked();
    if (!changed.empty()) hooks = safe_point_hooks();
}

}  // namespace

std::string shared_bytes_issue(const Type& t) {
    const auto end = [](const Field& f) { return std::uint64_t{f.offset} + std::uint64_t{f.size} * f.count; };
    for (std::size_t i = 1; i < t.fields.size(); ++i)
        for (std::size_t j = 0; j < i; ++j) {
            const Field& a = t.fields[j];
            const Field& b = t.fields[i];
            if (std::max(a.offset, b.offset) < std::min(end(a), end(b)))
                return "its fields " + std::string(a.name) + " and " + std::string(b.name) + " share bytes (a union, or offsets that overlap): each field needs its own";
        }
    return {};
}

static bool register_one(Type&& t, bool linked) {
    check_quantisation(t);
    check_period(t);
    check_not_saved(t);
    check_admission(t);
    for (Field& f : t.fields) {
        if (f.ledger.empty()) continue;
        if (t.is_component && f.count == 1 && f.kind >= Kind::I8 && f.kind <= Kind::U32 && f.ledger.size() <= 185) continue;
        core::emit(core::Severity::Error, "schema", std::string(t.name) + "." + std::string(f.name) +
                   ": a ledger needs one integer component field in the signed 64-bit range and a name of at most 185 bytes");
        f.ledger = {};
    }
    check_inspector(t);
    resolve_first_is(t);
    check_first_is_marks(t);
    if (t.hash != core::fnv1a64(t.name)) {
        core::emit(core::Severity::Error, "schema", "type " + std::string(t.name) + " refused: its hash is not fnv1a64 of its name");
        return false;
    }
    if (const std::string issue = shared_bytes_issue(t); !issue.empty()) {
        core::emit(core::Severity::Error, "schema", "type " + std::string(t.name) + " refused: " + issue);
        return false;
    }
    std::vector<std::uint64_t> changed;
    std::vector<SafePointHook> hooks;
    std::string refused;
    const bool direct = may_apply() && t_state.frame_depth == 0;
    std::unique_lock lock(g_registry_mutex);
    Type* existing = find_mutable(t.name);
    if (existing == nullptr) {
        // a new entry moves nothing another thread reads: its lookups find it from here on
        const std::uint64_t hash = t.hash;
        const std::string_view name = t.name;
        if (!publish_new_locked(std::move(t))) refused = full_text(name);
        else unnoticed_types().push_back(hash);
        if (refused.empty() && direct) {
            if (t_state.batch_drained > 0) {
                settle_locked(changed, hooks);
            } else {
                lock.unlock();
                if (drain(false, nullptr)) {
                    lock.lock();
                    settle_locked(changed, hooks);
                    lock.unlock();
                    end_drain();
                }
            }
        }
    } else if (refused = foreign_text(*existing, t, linked); !refused.empty()) {
    } else if (same_type(*existing, t)) {
        auto& q = pending_registrations();
        std::erase_if(q, [&](const Type& p) { return p.name == t.name; });
    } else if (!direct) {
        // queued past this call: its texts become the registry's now, as an applied change's would
        t.name = existing->name;
        own_texts_locked(t);
        auto& q = pending_registrations();
        auto queued = std::find_if(q.begin(), q.end(), [&](const Type& p) { return p.name == t.name; });
        if (queued != q.end()) *queued = std::move(t);
        else q.push_back(std::move(t));
    } else if (t_state.batch_drained > 0) {
        (void)apply_one_locked(std::move(t), changed, refused);
        settle_locked(changed, hooks);
    } else {
        // a lone changed registration is a batch of one: it drains, then applies, or is refused whole
        const std::string name(t.name);
        lock.unlock();
        std::string holders;
        if (!drain(true, &holders)) {
            refused = "the change of " + name + " was refused: " + holders + " held a read scope for " + bound_text() + "; the old definition stays";
        } else {
            lock.lock();
            (void)apply_one_locked(std::move(t), changed, refused);
            settle_locked(changed, hooks);
            lock.unlock();
            end_drain();
        }
    }
    if (lock.owns_lock()) lock.unlock();
    if (!refused.empty()) {
        core::emit(core::Severity::Error, "schema", refused);
        return false;
    }
    notify_safe_point(hooks, changed);
    return true;
}

bool register_type(Type&& t) { return register_one(std::move(t), false); }
bool register_linked_type(Type&& t) { return register_one(std::move(t), true); }

void flush_queued_systems_at_safe_point();  // the system queue, under a safe point's drain

std::size_t apply_pending_registrations() {
    if (t_state.frame_depth > 0) return 0;
    bool wrong_thread = false, queued = false;
    {
        std::lock_guard lock(g_registry_mutex);
        queued = !pending_registrations().empty() || !queued_migrations().empty() || g_systems_queued.load(std::memory_order_relaxed) != 0;
        if (!queued && unnoticed_types().empty() && retired_sorted_types().empty()) return 0;
        if (!may_apply()) {
            if (!queued) return 0;
            wrong_thread = true;
        }
    }
    if (wrong_thread) {
        core::emit(core::Severity::Error, "schema", "apply_pending_registrations must run on the simulation owner thread; queued registrations refused");
        return 0;
    }
    // an ordinary safe point never waits; after many in a row with a change held back it waits once, bounded
    if (!drain(false, nullptr)) {
        if (!queued || ++g_safe_point_skips < kEscalateAfter) return 0;
        g_safe_point_skips = 0;
        std::string holders;
        if (!drain(true, &holders)) {
            core::emit(core::Severity::Warning, "schema", "queued schema changes wait: " + holders + " held a read scope for " + bound_text() + " after " + std::to_string(kEscalateAfter) + " safe points; they stay queued");
            return 0;
        }
    }
    g_safe_point_skips = 0;
    std::vector<std::uint64_t> changed;
    std::vector<SafePointHook> hooks;
    std::vector<std::string> refusals;
    std::size_t applied = 0;
    {
        std::lock_guard lock(g_registry_mutex);
        std::vector<Type> batch;
        batch.swap(pending_registrations());
        applied = batch.size();
        for (Type& item : batch) {
            std::string refused;
            if (!apply_one_locked(std::move(item), changed, refused)) refusals.push_back(std::move(refused));
        }
        applied += attach_queued_migrations_locked();
        settle_locked(changed, hooks);
    }
    flush_queued_systems_at_safe_point();
    end_drain();
    for (const std::string& refused : refusals) core::emit(core::Severity::Error, "schema", refused);
    notify_safe_point(hooks, changed);
    return applied;
}

bool probe_drain(const char* subsystem, std::string& error) {
    if (!may_apply()) return true;
    std::string holders;
    if (drain(true, &holders)) {
        end_drain();
        return true;
    }
    error = std::string(subsystem) + ": " + holders + " held a read scope for " + bound_text();
    core::emit(core::Severity::Error, "schema", error);
    return false;
}

BatchScope::BatchScope(std::span<const Type* const> batch, const char* subsystem) noexcept {
    std::size_t fresh = 0;
    std::string changes;
    {
        std::lock_guard lock(g_registry_mutex);
        for (const Type* t : batch) {
            const Type* existing = find_mutable(t->name);
            if (existing == nullptr) ++fresh;
            else if (!same_type(*existing, *t)) changes += (changes.empty() ? "" : ", ") + std::string(t->name);
        }
        const TypeStore& store = type_store();
        if (store.count.load(std::memory_order_relaxed) + g_reserved_types + fresh > store.capacity) {
            ok_ = false;
            error_ = std::string(subsystem) + ": the schema registry is full (" + std::to_string(store.capacity) + " types); the batch adds " + std::to_string(fresh);
        } else {
            g_reserved_types += fresh;
            reserved_ = fresh;
        }
    }
    if (!ok_) {
        core::emit(core::Severity::Error, "schema", error_);
        return;
    }
    t_state.batch_reserve += reserved_;
    const bool test_refusal = g_refuse_drains.load(std::memory_order_relaxed) > 0;
    if ((changes.empty() && !test_refusal) || !may_apply() || t_state.frame_depth > 0 || t_state.batch_drained > 0) return;
    std::string holders;
    if (!drain(true, &holders)) {
        ok_ = false;
        drain_refused_ = true;
        error_ = std::string(subsystem) + ": the change of " + changes + " was refused: " + holders + " held a read scope for " + bound_text() + "; the old definitions stay";
        core::emit(core::Severity::Error, "schema", error_);
        return;
    }
    drained_ = true;
    ++t_state.batch_drained;
}

BatchScope::~BatchScope() noexcept {
    const std::size_t unused = std::min(reserved_, t_state.batch_reserve);
    if (unused != 0) {
        t_state.batch_reserve -= unused;
        std::lock_guard lock(g_registry_mutex);
        g_reserved_types -= unused;
    }
    if (!drained_) return;
    --t_state.batch_drained;
    std::vector<std::uint64_t> changed;
    std::vector<SafePointHook> hooks;
    {
        std::lock_guard lock(g_registry_mutex);
        settle_locked(changed, hooks);
    }
    end_drain();
    notify_safe_point(hooks, changed);
}

namespace {
bool register_step(std::string_view type_name, const Migration& step) {
    const std::uint32_t from = step.from;
    const bool direct = may_apply() && t_state.frame_depth == 0;
    std::unique_lock lock(g_registry_mutex);
    Type* t = find_mutable(type_name);
    const auto live_same = [&](const PendingMigration& m) { return m.type == type_name && m.step.from == from && !is_abandoned_locked(m.step.owner); };
    const bool twice = std::any_of(pending_migrations().begin(), pending_migrations().end(), live_same) ||
                       std::any_of(queued_migrations().begin(), queued_migrations().end(), live_same) ||
                       (t != nullptr && std::any_of(t->migrations.begin(), t->migrations.end(), [&](const Migration& m) { return m.from == from && !is_abandoned_locked(m.owner); }));
    if (twice) {
        lock.unlock();
        core::emit(core::Severity::Error, "schema", "type " + std::string(type_name) + ": a second migration from version " + std::to_string(from) +
                                                       " was refused; the first registered stays");
        return false;
    }
    std::vector<std::uint64_t> erased_owners;
    const auto abandoned_same = [&](const PendingMigration& m) {
        if (m.type == type_name && m.step.from == from && is_abandoned_locked(m.step.owner)) { erased_owners.push_back(m.step.owner); return true; }
        return false;
    };
    const std::size_t erased_pending = std::erase_if(pending_migrations(), abandoned_same);
    const std::size_t erased_queued = std::erase_if(queued_migrations(), abandoned_same);
    if (!erased_owners.empty()) prune_abandoned_owners_locked(erased_owners);
    const bool had_attached = t != nullptr && std::any_of(t->migrations.begin(), t->migrations.end(), [&](const Migration& m) { return m.from == from && is_abandoned_locked(m.owner); });
    const bool replaced = erased_pending > 0 || erased_queued > 0 || had_attached;
    if (t == nullptr) {
        pending_migrations().push_back(PendingMigration{std::string(type_name), step});
        lock.unlock();
        if (replaced) core::emit(core::Severity::Warning, "schema", "type " + std::string(type_name) + ": replaced leftover migration from version " + std::to_string(from) + " of a resident unit");
        return true;
    }
    queued_migrations().push_back(PendingMigration{std::string(type_name), step});
    if (!direct) {
        lock.unlock();
        if (replaced) core::emit(core::Severity::Warning, "schema", "type " + std::string(type_name) + ": queued replacement of leftover migration from version " + std::to_string(from) + " of a resident unit");
        return true;
    }
    if (t_state.batch_drained > 0) {
        (void)attach_queued_migrations_locked();
        lock.unlock();
        if (replaced) core::emit(core::Severity::Warning, "schema", "type " + std::string(type_name) + ": replaced leftover migration from version " + std::to_string(from) + " of a resident unit");
        return true;
    }
    // the owner never waits here: a reader that holds the gate leaves it to the next safe point
    lock.unlock();
    if (!drain(false, nullptr)) {
        if (replaced) core::emit(core::Severity::Warning, "schema", "type " + std::string(type_name) + ": queued replacement of leftover migration from version " + std::to_string(from) + " of a resident unit");
        return true;
    }
    lock.lock();
    (void)attach_queued_migrations_locked();
    lock.unlock();
    end_drain();
    if (replaced) core::emit(core::Severity::Warning, "schema", "type " + std::string(type_name) + ": replaced leftover migration from version " + std::to_string(from) + " of a resident unit");
    return true;
}

void remove_attached_locked(std::uint64_t owner) {
    (void)scan_types([owner](Type& t) {
        std::erase_if(t.migrations, [owner](const Migration& m) { return m.owner == owner; });
        return false;
    });
}
}  // namespace

// A migration for a registered type changes its definition: on the owner outside its frame it attaches at once when no reader is open,
// otherwise at the next safe point; one for an unknown type attaches when it registers. A second one for the same version is refused.
void register_migration(std::string_view type_name, std::uint32_t from, MigrationFn fn) {
    (void)register_step(type_name, Migration{from, fn, nullptr, nullptr, 0});
}

bool register_migration_step(std::string_view type_name, std::uint32_t from, MigrationStepFn fn, void* context, std::uint64_t owner) {
    if (fn == nullptr || owner == 0) {
        core::emit(core::Severity::Error, "schema", "type " + std::string(type_name) + ": a migration step from version " + std::to_string(from) + " needs a function and an owner; refused");
        return false;
    }
    return register_step(type_name, Migration{from, nullptr, fn, context, owner});
}

void abandon_migrations(std::uint64_t owner) {
    if (owner == 0) return;
    std::lock_guard lock(g_registry_mutex);
    if (owner_referenced_locked(owner)) abandoned_owners().insert(owner);
}

bool migration_owner_referenced(std::uint64_t owner) noexcept {
    if (owner == 0) return false;
    std::lock_guard lock(g_registry_mutex);
    return owner_referenced_locked(owner);
}

std::size_t abandoned_migration_owners_count() noexcept {
    std::lock_guard lock(g_registry_mutex);
    return abandoned_owners().size();
}

// The steps of an owner leave whole, never one by one: a reader in a scope sees the whole old or the whole new ladder.
bool remove_migrations(std::uint64_t owner, std::string& error) {
    if (owner == 0) return true;
    const auto mine = [owner](const PendingMigration& m) { return m.step.owner == owner; };
    std::unique_lock lock(g_registry_mutex);
    if (!owner_has_attached_locked(owner)) {
        std::erase_if(pending_migrations(), mine);
        std::erase_if(queued_migrations(), mine);
        abandoned_owners().erase(owner);
        return true;
    }
    if (!may_apply() || t_state.frame_depth > 0) {
        error = "migration steps leave on the simulation owner thread outside its frame; they stay";
        return false;
    }
    if (t_state.batch_drained == 0) {
        lock.unlock();
        std::string holders;
        if (!drain(true, &holders)) {
            error = "the migration steps were not removed: " + holders + " held a read scope for " + bound_text() + "; they stay";
            return false;
        }
        lock.lock();
        remove_attached_locked(owner);
        std::erase_if(pending_migrations(), mine);
        std::erase_if(queued_migrations(), mine);
        abandoned_owners().erase(owner);
        lock.unlock();
        end_drain();
        return true;
    }
    remove_attached_locked(owner);
    std::erase_if(pending_migrations(), mine);
    std::erase_if(queued_migrations(), mine);
    abandoned_owners().erase(owner);
    return true;
}

void register_enum(std::string_view name, std::span<const EnumEntry> entries, std::string_view module) {
    Type t;
    t.name = name;
    t.module = module;
    t.hash = core::fnv1a64(name);
    t.enum_entries.assign(entries.begin(), entries.end());
    register_type(std::move(t));
}

const RefCodec& default_ref_codec() noexcept { return g_default_codec; }

core::json::Value to_json(const Type& t, const void* data, const RefCodec& codec) {
    JAGE_PROFILE_ZONE("schema.to_json", "schema");
    return write_struct(t, data, codec);
}

void append_json(std::string& out, const Type& t, const void* data, const RefCodec& codec, const TextOptions& options) {
    JAGE_PROFILE_ZONE("schema.append_json", "schema");
    TextWriter w{out, codec, options.fixed_text_strings};
    w.structure(t, data, options.saved);
}

bool fixed_text(const Type& t) noexcept {
    return !t.is_component && !t.is_event && !t.is_telemetry && t.name.starts_with("FixedString") && t.fields.size() == 2 && t.fields[0].name == "length" && t.fields[0].kind == Kind::U16 &&
           t.fields[0].count == 1 && t.fields[1].name == "bytes" && t.fields[1].kind == Kind::U8 && t.fields[1].count > 1 && t.fields[1].count <= 0xFFFF && t.fields[1].size == 1;
}

bool fixed_text_of(const core::json::Value& v, std::string& out) {
    out.clear();
    if (v.type() == core::json::Type::String) { out = v.as_string(); return true; }
    const core::json::Value* length = v.type() == core::json::Type::Object ? v.find("length") : nullptr;
    const core::json::Value* bytes = v.type() == core::json::Type::Object ? v.find("bytes") : nullptr;
    if (length == nullptr || bytes == nullptr || !length->is_number() || bytes->type() != core::json::Type::Array) return false;
    const auto& b = bytes->as_array();
    const std::int64_t n = length->as_int();
    if (n < 0 || static_cast<std::uint64_t>(n) > b.size()) return false;
    for (std::size_t i = 0; i < static_cast<std::size_t>(n); ++i) out.push_back(static_cast<char>(static_cast<unsigned char>(b[i].as_int())));
    return true;
}

bool migrate_fields(const Type& t, core::json::Value& object, std::uint32_t version, std::string& error) {
    while (version < t.version) {
        const Migration* m = nullptr;
        for (const Migration& cand : t.migrations)
            if (cand.from == version) m = &cand;
        if (m == nullptr) { error = "no migration from version " + std::to_string(version) + " to " + std::to_string(version + 1); return false; }
        bool migrated = true;
        {
            JAGE_PROFILE_ZONE("schema.migrate", "schema");
            if (m->step != nullptr) migrated = m->step(object, m->context);
            else m->fn(object);
        }
        if (!migrated) {
            error = "migration from version " + std::to_string(version) + " to " + std::to_string(version + 1) + " failed";
            return false;
        }
        ++version;
    }
    return true;
}

namespace {
const Type* struct_of(const Field& f) { return (f.kind == Kind::Buffer ? f.element : f.kind) == Kind::Struct ? find_type(f.type) : nullptr; }
const Field* declared_field(const Type& t, std::string_view name) {
    const auto it = std::find_if(t.fields.begin(), t.fields.end(), [&](const Field& f) { return f.name == name; });
    return it != t.fields.end() ? &*it : nullptr;
}
bool holds_unknown(const Type& t, const core::json::Value& value) {
    if (value.type() != core::json::Type::Object) return false;
    for (const auto& [key, v] : value.as_object()) {
        const Field* f = declared_field(t, key);
        if (f == nullptr) { if (key != "$v") return true; continue; }
        const Type* s = struct_of(*f);
        if (s == nullptr) continue;
        if (v.type() != core::json::Type::Array) { if (holds_unknown(*s, v)) return true; continue; }
        for (const core::json::Value& cell : v.as_array()) if (holds_unknown(*s, cell)) return true;
    }
    return false;
}

// Only what no field of the struct reads, nested structs too; an empty object for none.
core::json::Value undeclared_of(const Type& t, const core::json::Value& value) {
    core::json::Value out{core::json::Object{}};
    if (value.type() != core::json::Type::Object) return out;
    for (const auto& [key, v] : value.as_object()) {
        if (key == "$v") continue;
        const Field* f = declared_field(t, key);
        const Type* s = f != nullptr ? struct_of(*f) : nullptr;
        if (f == nullptr) { out.set(key, v); continue; }
        if (s == nullptr) continue;
        if (v.type() != core::json::Type::Array) {
            if (core::json::Value inner = undeclared_of(*s, v); !inner.as_object().empty()) out.set(key, std::move(inner));
            continue;
        }
        core::json::Array cells;
        bool any = false;
        for (const core::json::Value& cell : v.as_array()) { cells.push_back(undeclared_of(*s, cell)); any = any || !cells.back().as_object().empty(); }
        if (any) out.set(key, core::json::Value(std::move(cells)));
    }
    return out;
}

// Only what the struct declares, in one form for one value: today's version, a field that is not there at its default, every number a double.
core::json::Value declared_of(const Type& t, const core::json::Value& value) {
    core::json::Value today = value;
    migrate_in_place(t, today);
    const core::json::Value defaults = to_json(t, t.defaults);
    core::json::Value out{core::json::Object{}};
    for (const Field& f : t.fields) {
        const core::json::Value* v = today.type() == core::json::Type::Object ? today.find(f.name) : nullptr;
        if (v == nullptr) v = defaults.find(f.name);
        if (v == nullptr) continue;
        const Type* s = struct_of(f);
        const auto form = [s](const core::json::Value& cell) { return s != nullptr ? declared_of(*s, cell) : cell.is_number() ? core::json::Value(cell.as_double()) : cell; };
        if (v->type() != core::json::Type::Array) { out.set(std::string(f.name), form(*v)); continue; }
        core::json::Array cells;
        for (const core::json::Value& cell : v->as_array()) cells.push_back(form(cell));
        out.set(std::string(f.name), core::json::Value(std::move(cells)));
    }
    return out;
}

// Where each element of a list `a` is in the list `b`, npos for one that went: paired in order first, as a diff does, then by content, last by
// place in a list of the same length. Of equal elements of which one went, those next to the unchanged start keep their fields (manual 03).
std::vector<std::size_t> places(const Type& s, const core::json::Array& a, const core::json::Array& b) {
    constexpr std::size_t kNone = std::string::npos;
    constexpr std::size_t kCells = std::size_t{1} << 22;  // above it the middle is paired by content alone
    std::vector<std::size_t> out(a.size(), kNone);
    std::vector<bool> taken(b.size());
    const auto give = [&](std::size_t i, std::size_t j) { out[i] = j; taken[j] = true; };
    {
        std::unordered_map<std::string, std::uint32_t> ids;
        const auto key = [&](const core::json::Value& v) { return ids.try_emplace(core::json::write_line(declared_of(s, v)), static_cast<std::uint32_t>(ids.size())).first->second; };
        std::vector<std::uint32_t> ka(a.size()), kb(b.size());
        for (std::size_t i = 0; i < a.size(); ++i) ka[i] = key(a[i]);
        for (std::size_t j = 0; j < b.size(); ++j) kb[j] = key(b[j]);
        std::size_t head = 0, na = a.size(), nb = b.size();
        while (head < na && head < nb && ka[head] == kb[head]) { give(head, head); ++head; }
        while (na > head && nb > head && ka[na - 1] == kb[nb - 1]) { give(na - 1, nb - 1); --na; --nb; }
        const std::size_t n = na - head, m = nb - head;
        if (n > 0 && m > 0 && n <= kCells / m) {
            // longest[i * (m + 1) + j]: the longest match of a from i with b from j
            std::vector<std::uint32_t> longest((n + 1) * (m + 1), 0);
            for (std::size_t i = n; i-- > 0;)
                for (std::size_t j = m; j-- > 0;)
                    longest[i * (m + 1) + j] = ka[head + i] == kb[head + j] ? longest[(i + 1) * (m + 1) + j + 1] + 1 : std::max(longest[(i + 1) * (m + 1) + j], longest[i * (m + 1) + j + 1]);
            for (std::size_t i = 0, j = 0; i < n && j < m;) {
                if (ka[head + i] == kb[head + j] && longest[i * (m + 1) + j] == longest[(i + 1) * (m + 1) + j + 1] + 1) { give(head + i, head + j); ++i; ++j; }
                else if (longest[(i + 1) * (m + 1) + j] >= longest[i * (m + 1) + j + 1]) ++i;
                else ++j;
            }
        }
    }
    const auto pass = [&](const auto& text) {
        std::vector<std::string> to(b.size());
        std::unordered_map<std::string_view, std::vector<std::size_t>> at;
        for (std::size_t j = b.size(); j-- > 0;) if (!taken[j]) { to[j] = text(b[j]); at[to[j]].push_back(j); }
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (out[i] != kNone) continue;
            const std::string from = text(a[i]);
            if (from.empty()) continue;
            const auto same = at.find(from);
            if (same == at.end()) continue;
            std::vector<std::size_t>& free = same->second;
            while (!free.empty() && taken[free.back()]) free.pop_back();
            if (!free.empty()) give(i, free.back());
        }
    };
    if (std::find(out.begin(), out.end(), kNone) != out.end()) {
        pass([](const core::json::Value& v) { return core::json::write_line(v); });
        pass([&s](const core::json::Value& v) { return core::json::write_line(declared_of(s, v)); });
        pass([&s](const core::json::Value& v) { const core::json::Value own = undeclared_of(s, v); return own.as_object().empty() ? std::string() : core::json::write_line(own); });
    }
    if (a.size() == b.size()) for (std::size_t i = 0; i < a.size(); ++i) if (out[i] == kNone && !taken[i]) give(i, i);
    return out;
}

struct Carry {
    std::vector<std::string> lost;

    void structure(const Type& t, const core::json::Value& input, core::json::Value* to, const std::string& prefix) {
        if (input.type() != core::json::Type::Object) return;
        if (to != nullptr && to->type() != core::json::Type::Object) to = nullptr;
        const core::json::Value* v = input.find("$v");
        const std::uint32_t version = v != nullptr && v->is_number() ? static_cast<std::uint32_t>(v->as_int()) : 1u;
        core::json::Value climbed;  // migrations rewrite a copy
        if (version < t.version) {
            climbed = input;
            if (std::string reason; !migrate_fields(t, climbed, version, reason)) return;
        }
        std::size_t place = to != nullptr && !to->as_object().empty() && to->as_object().front().first == "$v" ? 1 : 0;
        for (const auto& [key, value] : (version < t.version ? climbed : input).as_object()) {
            const std::string& name = key;
            if (name == "$v") continue;
            const Field* f = declared_field(t, name);
            const std::string path = Reader::join(prefix, name);
            core::json::Value* there = nullptr;
            if (to != nullptr) {
                core::json::Object& o = to->as_object();
                const auto at = std::find_if(o.begin(), o.end(), [&name](const auto& member) { return member.first == name; });
                if (at != o.end()) { there = &at->second; place = static_cast<std::size_t>(at - o.begin()) + 1; }
                else if (f == nullptr) { o.emplace(o.begin() + static_cast<std::ptrdiff_t>(place), name, value); ++place; }
            } else if (f == nullptr) {
                lost.push_back(path);
            }
            if (f != nullptr) cells(*f, value, there, path);
        }
    }

    void cells(const Field& f, const core::json::Value& from, core::json::Value* to, const std::string& path) {
        const Type* s = struct_of(f);
        if (s == nullptr) return;
        if (f.kind != Kind::Buffer && f.count <= 1) { structure(*s, from, to, path); return; }
        if (from.type() != core::json::Type::Array) return;
        const core::json::Array& a = from.as_array();
        if (std::none_of(a.begin(), a.end(), [&](const core::json::Value& cell) { return holds_unknown(*s, cell); })) return;
        if (to != nullptr && to->type() != core::json::Type::Array) to = nullptr;
        if (!f.keyed.empty()) {
            std::unordered_map<std::string, core::json::Value*> by_key;
            if (to != nullptr) for (auto& entry : to->as_array()) by_key.emplace(entry_path(f, entry), &entry);
            for (const auto& entry : a) {
                auto today = entry;
                migrate_in_place(*s, today);
                if (today.type() == core::json::Type::Object && today.find(f.keyed) == nullptr) {
                    const auto defaults = to_json(*s, s->defaults);
                    if (const auto* key = defaults.find(f.keyed)) today.set(f.keyed, *key);
                }
                const auto name = entry_path(f, today);
                const auto found = by_key.find(name);
                structure(*s, today, found == by_key.end() ? nullptr : found->second, name.empty() ? path : path + name.substr(f.name.size()));
            }
            return;
        }
        const std::vector<std::size_t> at = to != nullptr ? places(*s, a, to->as_array()) : std::vector<std::size_t>(a.size(), std::string::npos);
        for (std::size_t i = 0; i < a.size(); ++i) structure(*s, a[i], at[i] != std::string::npos ? &to->as_array()[at[i]] : nullptr, path + "[" + std::to_string(i) + "]");
    }
};
}  // namespace

std::vector<std::string> carry_unknown(const Type& t, const core::json::Value& from, core::json::Value& to) {
    Carry c;
    c.structure(t, from, &to, {});
    return std::move(c.lost);
}

std::vector<std::string> carry_unknown_field(const Type& t, std::string_view path, const core::json::Value& from, core::json::Value& to) {
    KeyedPath entry;
    if (keyed_path(t, path, entry)) {
        const Type* element = find_type(entry.list->type);
        if (!entry.member.empty()) return carry_unknown_field(*element, entry.member, from, to);
        Carry c;
        c.structure(*element, from, to.is_null() ? nullptr : &to, std::string(path));
        return std::move(c.lost);
    }
    const std::size_t dot = path.find('.');
    const Field* f = declared_field(t, path.substr(0, dot));
    const Type* s = f != nullptr ? struct_of(*f) : nullptr;
    if (s == nullptr) return {};
    std::string_view rest = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
    const bool cell = (f->kind == Kind::Buffer || f->count > 1) && !rest.empty();
    if (cell) rest = rest.find('.') == std::string_view::npos ? std::string_view{} : rest.substr(rest.find('.') + 1);
    if (!rest.empty()) return carry_unknown_field(*s, rest, from, to);
    Carry c;
    if (cell) c.structure(*s, from, &to, std::string(path));
    else c.cells(*f, from, &to, std::string(path));
    return std::move(c.lost);
}

void migrate_in_place(const Type& t, core::json::Value& object) {
    if (object.type() != core::json::Type::Object) return;
    const core::json::Value* named = object.find("$v");
    const std::uint32_t version = named != nullptr && named->is_number() ? static_cast<std::uint32_t>(named->as_int()) : 1u;
    if (version >= t.version) return;
    core::json::Value climbed = object;
    std::string reason;
    if (!migrate_fields(t, climbed, version, reason)) return;
    climbed.set("$v", static_cast<std::int64_t>(t.version));
    object = std::move(climbed);
}

namespace {
bool stamp_cells(const Field& f, core::json::Value& value, bool one, Unstamped as) {
    const Type* s = (f.kind == Kind::Buffer ? f.element : f.kind) == Kind::Struct ? find_type(f.type) : nullptr;
    if (s == nullptr) return false;
    if (one || (f.kind != Kind::Buffer && f.count <= 1)) return stamp_version(*s, value, as);
    bool wrote = false;
    if (value.type() == core::json::Type::Array) for (core::json::Value& cell : value.as_array()) wrote = stamp_version(*s, cell, as) || wrote;
    return wrote;
}
}  // namespace

bool stamp_version(const Type& t, core::json::Value& value, Unstamped as) {
    if (value.type() != core::json::Type::Object) return false;
    const core::json::Value* named = value.find("$v");
    if (named != nullptr && named->is_number() && named->as_int() != static_cast<std::int64_t>(t.version)) return false;
    bool wrote = false;
    if ((t.version > 1 || as == Unstamped::Stored) && (named == nullptr || !named->is_number())) {
        value.set("$v", static_cast<std::int64_t>(as == Unstamped::First ? 1u : t.version));
        if (as == Unstamped::First) return true;
        wrote = true;
    }
    for (const Field& f : t.fields)
        if (core::json::Value* v = value.find(f.name)) wrote = stamp_cells(f, *v, false, as) || wrote;
    return wrote;
}

bool stamp_field_version(const Type& t, std::string_view path, core::json::Value& value, Unstamped as) {
    KeyedPath entry;
    if (keyed_path(t, path, entry)) {
        if (entry.member.empty()) return stamp_cells(*entry.list, value, true, as);
        return stamp_field_version(*find_type(entry.list->type), entry.member, value, as);
    }
    const std::size_t dot = path.find('.');
    const auto f = std::find_if(t.fields.begin(), t.fields.end(), [&](const Field& x) { return x.name == path.substr(0, dot); });
    if (f == t.fields.end()) return false;
    std::string_view rest = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
    const bool cell = (f->kind == Kind::Buffer || f->count > 1) && !rest.empty();
    if (cell) rest = rest.find('.') == std::string_view::npos ? std::string_view{} : rest.substr(rest.find('.') + 1);
    if (rest.empty()) return stamp_cells(*f, value, cell, as);
    const Type* s = (f->kind == Kind::Buffer ? f->element : f->kind) == Kind::Struct ? find_type(f->type) : nullptr;
    return s != nullptr && stamp_field_version(*s, rest, value, as);
}

bool from_json(const Type& t, const core::json::Value& object, void* data, std::vector<Issue>& issues, const RefCodec& codec) {
    JAGE_PROFILE_ZONE("schema.from_json", "schema");
    Reader r{issues, codec};
    r.read_struct(t, "", object, data);
    return r.ok;
}

bool validate(const Type& t, const void* data, std::vector<Issue>& issues) {
    JAGE_PROFILE_ZONE("schema.validate", "schema");
    const std::size_t before = issues.size();
    std::vector<char> buf(t.size);
    std::vector<Issue> tmp;
    (void)from_json(t, to_json(t, data), buf.data(), tmp);
    for (auto& i : tmp) if (i.error) issues.push_back(std::move(i));
    return issues.size() == before;
}

namespace {

bool check_telemetry_values(const Type& t, const void* data, const std::string& prefix, std::vector<Issue>& issues);

bool check_telemetry_scalar(const Type& owner, const Field& f, const void* p, const std::string& path, std::vector<Issue>& issues) {
    const auto fail = [&](std::string msg) {
        issues.push_back(Issue{std::string(owner.name), path, std::move(msg), true});
        return false;
    };
    const auto check_finite_floats = [&](const float* ptr, int n) {
        for (int i = 0; i < n; ++i)
            if (!std::isfinite(ptr[i])) return fail("non-finite floating point value");
        return true;
    };
    const auto check_finite_doubles = [&](const double* ptr, int n) {
        for (int i = 0; i < n; ++i)
            if (!std::isfinite(ptr[i])) return fail("non-finite floating point value");
        return true;
    };
    switch (f.kind) {
        case Kind::F32: return check_finite_floats(static_cast<const float*>(p), 1);
        case Kind::F64: return check_finite_doubles(static_cast<const double*>(p), 1);
        case Kind::Vec2: return check_finite_floats(static_cast<const float*>(p), 2);
        case Kind::Vec3: return check_finite_floats(static_cast<const float*>(p), 3);
        case Kind::Vec4: case Kind::Quat: case Kind::Color: return check_finite_floats(static_cast<const float*>(p), 4);
        case Kind::Vec3d: return check_finite_doubles(static_cast<const double*>(p), 3);
        case Kind::Quatd: return check_finite_doubles(static_cast<const double*>(p), 4);
        case Kind::Enum: {
            const Type* e = find_type(f.type);
            if (e == nullptr) return fail("unknown enum type");
            std::uint64_t raw = 0;
            std::memcpy(&raw, p, f.size);
            const bool is_signed = std::any_of(e->enum_entries.begin(), e->enum_entries.end(),
                                               [](const EnumEntry& en) { return en.value < 0; });
            std::int64_t val = static_cast<std::int64_t>(raw);
            if (is_signed && f.size < 8 && (val & (std::int64_t{1} << (f.size * 8 - 1)))) val |= ~((std::int64_t{1} << (f.size * 8)) - 1);
            for (const EnumEntry& en : e->enum_entries)
                if (en.value == val) return true;
            return fail("enum value " + std::to_string(val) + " is not declared in " + std::string(e->name));
        }
        case Kind::Struct: {
            const Type* s = find_type(f.type);
            if (s == nullptr) return fail("unknown struct type");
            if (fixed_text(*s)) {
                std::uint16_t len = 0;
                std::memcpy(&len, field_ptr(p, s->fields[0]), sizeof len);
                const Field& bytes = s->fields[1];
                if (len > bytes.count) return fail("fixed string length exceeds capacity");
                const std::string_view text(static_cast<const char*>(field_ptr(p, bytes)), len);
                if (!core::valid_utf8(text)) return fail("fixed string contains invalid UTF-8");
                return true;
            }
            return check_telemetry_values(*s, p, path, issues);
        }
        default: return true;
    }
}

bool check_telemetry_values(const Type& t, const void* data, const std::string& prefix, std::vector<Issue>& issues) {
    bool ok = true;
    for (const Field& f : t.fields) {
        const std::string path = prefix.empty() ? std::string(f.name) : prefix + "." + std::string(f.name);
        const void* p = field_ptr(data, f);
        if (f.kind == Kind::Buffer) {
            const std::size_t n = f.buffer_size(p);
            const char* base = static_cast<const char*>(f.buffer_data(const_cast<void*>(p)));
            Field elem = f;
            elem.kind = f.element;
            elem.size = f.element_size;
            elem.count = 1;
            for (std::size_t i = 0; i < n; ++i)
                if (!check_telemetry_scalar(t, elem, base + i * f.element_size, path + "[" + std::to_string(i) + "]", issues)) ok = false;
        } else if (f.count > 1) {
            Field elem = f;
            elem.count = 1;
            for (std::uint32_t i = 0; i < f.count; ++i)
                if (!check_telemetry_scalar(t, elem, static_cast<const char*>(p) + i * f.size, path + "[" + std::to_string(i) + "]", issues)) ok = false;
        } else {
            if (!check_telemetry_scalar(t, f, p, path, issues)) ok = false;
        }
    }
    return ok;
}

bool check_declared_json_fields(const Type& t, const core::json::Value& obj, const std::string& prefix, std::vector<Issue>& issues) {
    if (obj.type() == core::json::Type::String && fixed_text(t)) return true;
    if (obj.type() != core::json::Type::Object) return true;  // type mismatch handled by from_json
    std::uint32_t obj_version = t.version;
    if (const core::json::Value* ver = obj.find("$v"); ver != nullptr) {
        const std::string vpath = prefix.empty() ? std::string("$v") : prefix + ".$v";
        if (ver->type() != core::json::Type::Int || ver->as_int() < 1 || static_cast<std::uint64_t>(ver->as_int()) > t.version) {
            issues.push_back(Issue{std::string(t.name), vpath, "unsupported schema version (expected 1.." + std::to_string(t.version) + ")", true});
            return false;
        }
        obj_version = static_cast<std::uint32_t>(ver->as_int());
    }
    if (obj_version < t.version) return true;  // older nested struct migrates inside from_json, which rejects post-migration unknown fields
    bool ok = true;
    for (const auto& [k, v] : obj.as_object()) {
        if (k == "$v") continue;
        const Field* found = nullptr;
        for (const Field& f : t.fields) if (f.name == k) { found = &f; break; }
        const std::string path = prefix.empty() ? k : prefix + "." + k;
        if (found == nullptr) {
            issues.push_back(Issue{std::string(t.name), path, "undeclared telemetry field", true});
            ok = false;
            continue;
        }
        if (found->kind == Kind::Struct) {
            const Type* s = find_type(found->type);
            if (s != nullptr) {
                if (found->count > 1 && v.type() == core::json::Type::Array) {
                    for (std::size_t i = 0; i < v.as_array().size(); ++i)
                        if (!check_declared_json_fields(*s, v.as_array()[i], path + "[" + std::to_string(i) + "]", issues)) ok = false;
                } else if (!check_declared_json_fields(*s, v, path, issues)) {
                    ok = false;
                }
            }
        } else if (found->kind == Kind::Buffer && found->element == Kind::Struct && v.type() == core::json::Type::Array) {
            const Type* s = find_type(found->type);
            if (s != nullptr) {
                for (std::size_t i = 0; i < v.as_array().size(); ++i)
                    if (!check_declared_json_fields(*s, v.as_array()[i], path + "[" + std::to_string(i) + "]", issues)) ok = false;
            }
        }
    }
    return ok;
}

}  // namespace

bool telemetry_to_json(const Type& t, const void* data, core::json::Value& out, std::vector<Issue>& issues, const RefCodec& codec) {
    JAGE_PROFILE_ZONE("schema.telemetry_to_json", "schema");
    if (!t.is_telemetry) {
        issues.push_back(Issue{std::string(t.name), {}, "type is not a declared telemetry event", true});
        return false;
    }
    const std::size_t before = issues.size();
    const bool finite_and_enums = check_telemetry_values(t, data, "", issues);
    const bool valid = validate(t, data, issues);
    if (!finite_and_enums || !valid || issues.size() != before) return false;
    out = write_struct(t, data, codec, true, true);
    return true;
}

bool telemetry_from_json(const Type& t, const core::json::Value& object, void* data, std::vector<Issue>& issues, const RefCodec& codec) {
    JAGE_PROFILE_ZONE("schema.telemetry_from_json", "schema");
    if (!t.is_telemetry) {
        issues.push_back(Issue{std::string(t.name), {}, "type is not a declared telemetry event", true});
        return false;
    }
    if (object.type() != core::json::Type::Object) {
        issues.push_back(Issue{std::string(t.name), {}, "expected a JSON object for telemetry event", true});
        return false;
    }
    core::json::Value migrated = object;
    std::uint32_t version = t.version;
    if (const core::json::Value* v = migrated.find("$v"); v != nullptr) {
        if (v->type() != core::json::Type::Int || v->as_int() < 1 || static_cast<std::uint64_t>(v->as_int()) > t.version) {
            issues.push_back(Issue{std::string(t.name), "$v", "unsupported telemetry event version (expected 1.." + std::to_string(t.version) + ")", true});
            return false;
        }
        version = static_cast<std::uint32_t>(v->as_int());
    }
    if (version < t.version) {
        std::string reason;
        if (!migrate_fields(t, migrated, version, reason)) {
            issues.push_back(Issue{std::string(t.name), "$v", reason, true});
            return false;
        }
        migrated.set("$v", static_cast<std::int64_t>(t.version));
    }
    const std::size_t before = issues.size();
    if (!check_declared_json_fields(t, migrated, "", issues)) return false;
    std::vector<Issue> read_issues;
    const bool ok = from_json(t, migrated, data, read_issues, codec);
    bool had_issue = !ok;
    for (Issue& iss : read_issues) {
        if (!iss.error && iss.message.find("unknown field") != std::string::npos) {
            iss.error = true;
            iss.message = "undeclared telemetry field";
            had_issue = true;
        } else if (iss.error) {
            had_issue = true;
        }
        issues.push_back(std::move(iss));
    }
    if (had_issue || issues.size() != before) return false;
    if (!check_telemetry_values(t, data, "", issues)) return false;
    return true;
}

namespace {

SystemType* find_system_mutable(std::string_view name) {
    for (SystemType* s : system_table())
        if (s->name == name) return s;
    return nullptr;
}

}  // namespace

std::span<const SystemType* const> systems() noexcept {
    check_read("the system table");
    auto& t = system_table();
    return std::span<const SystemType* const>(t.data(), t.size());
}
const SystemType* find_system(std::string_view name) noexcept {
    check_read("the system table");
    return find_system_mutable(name);
}
const SystemType* find_system(std::uint64_t hash) noexcept {
    check_read("the system table");
    for (const SystemType* s : system_table())
        if (s->hash == hash) return s;
    return nullptr;
}

const SystemType& declared_system(std::string_view name) {
    const SystemType* s = find_system(name);
    if (s == nullptr) {
        core::emit(core::Severity::Fatal, "schema", "system " + std::string(name) + " is not declared: JAGE_SYSTEM in a translation unit that is linked");
        std::abort();
    }
    return *s;
}

namespace {

void normalise_access(SystemType& t) {
    for (std::vector<std::uint64_t>* list : {&t.reads, &t.writes}) {  // a type named twice counts once
        std::vector<std::uint64_t> unique;
        for (const std::uint64_t h : *list)
            if (std::find(unique.begin(), unique.end(), h) == unique.end()) unique.push_back(h);
        *list = std::move(unique);
    }
}

std::string module_text(std::string_view module) { return module.empty() ? std::string("the engine") : "module " + std::string(module); }

bool same_system(const SystemType& a, const SystemType& b) noexcept {
    return a.name == b.name && a.subsystem == b.subsystem && a.group == b.group && a.hz == b.hz && a.phase == b.phase && a.order == b.order &&
           a.reads == b.reads && a.writes == b.writes && a.doc == b.doc && a.internal == b.internal && a.script == b.script && a.module == b.module;
}

std::mutex g_system_writer;  // the system table's writers and its queue
std::atomic<std::size_t> g_systems_queued{0};  // the queue's length, read by the safe point without the lock
std::vector<SystemBatch::Pending::Op>& queued_system_ops() {
    static auto* q = new std::vector<SystemBatch::Pending::Op>();
    return *q;
}

// Under g_system_writer, with no reader open: the entries replaced or removed before are no reader's any more.
void free_retired_systems_locked() {
    for (SystemType* t : retired_systems()) delete t;
    retired_systems().clear();
}

// A name belongs to one module; the same module declaring it again replaces the entry (hot reload) with a new one. Under g_system_writer.
// False with the reason when the name or its hash is another module's; `same` when the declaration is the one listed.
bool check_system_locked(const SystemType& t, bool& same, std::string& why) {
    auto& tab = system_table();
    const auto by_hash = std::find_if(tab.begin(), tab.end(), [&](const SystemType* o) { return o->hash == t.hash; });
    if (by_hash != tab.end() && (*by_hash)->name != t.name) {
        why = "system " + std::string(t.name) + " has the same name hash as " + std::string((*by_hash)->name);
        return false;
    }
    const SystemType* existing = find_system_mutable(t.name);
    if (existing != nullptr && existing->module != t.module) {
        why = "system " + std::string(t.name) + " is already declared by " + module_text(existing->module);
        return false;
    }
    same = existing != nullptr && same_system(*existing, t);
    return true;
}

// The table change itself, with no reader open: a replaced entry is retired, never rewritten, and freed at the next drain.
void put_system_locked(std::unique_ptr<SystemType> n) {
    auto& tab = system_table();
    if (SystemType* existing = find_system_mutable(n->name)) {
        *std::find(tab.begin(), tab.end(), existing) = n.release();
        retired_systems().push_back(existing);
        return;
    }
    SystemType* raw = n.release();
    tab.insert(std::lower_bound(tab.begin(), tab.end(), raw, [](const SystemType* a, const SystemType* c) { return a->name < c->name; }), raw);
}
void drop_system_locked(std::string_view name, std::string_view module) {
    auto& tab = system_table();
    const auto it = std::find_if(tab.begin(), tab.end(), [name](const SystemType* t) { return t->name == name; });
    if (it == tab.end() || (*it)->module != module) return;
    retired_systems().push_back(*it);
    tab.erase(it);
}

// Whether the queue changes the table: identical declarations and removals of what is not listed change nothing.
bool queue_changes_locked() {
    for (const SystemBatch::Pending::Op& op : queued_system_ops()) {
        if (op.declaration == nullptr) {
            const SystemType* listed = find_system_mutable(op.name);
            if (listed != nullptr && listed->module == op.module) return true;
            continue;
        }
        const SystemType* listed = find_system_mutable(op.declaration->name);
        if (listed == nullptr || !same_system(*listed, *op.declaration)) return true;
    }
    return false;
}

// With no reader open: the queue in its order, each declaration checked again against the table it meets.
void apply_queue_locked() {
    free_retired_systems_locked();
    for (SystemBatch::Pending::Op& op : queued_system_ops()) {
        if (op.declaration == nullptr) {
            drop_system_locked(op.name, op.module);
            continue;
        }
        bool same = false;
        std::string why;
        if (!check_system_locked(*op.declaration, same, why)) core::emit(core::Severity::Error, "schema", why);
        else if (!same) put_system_locked(std::move(op.declaration));
    }
    queued_system_ops().clear();
    g_systems_queued.store(0, std::memory_order_relaxed);
}

// The queued changes go into the table under one drain (`wait`: bounded); a reader that holds it keeps them queued for a later safe point.
void flush_systems_locked(bool wait) {
    if (queued_system_ops().empty()) return;
    if (!queue_changes_locked()) {
        queued_system_ops().clear();
        g_systems_queued.store(0, std::memory_order_relaxed);
        return;
    }
    if (t_state.batch_drained > 0) {
        apply_queue_locked();
        return;
    }
    if (!drain(wait, nullptr, false)) return;
    apply_queue_locked();
    end_drain();
}

// A change made where the owner may wait for its readers goes in at once; inside its frame or on another thread it waits for a safe point.
bool systems_direct() noexcept { return may_apply() && t_state.frame_depth == 0; }

void queue_system_locked(SystemBatch::Pending::Op&& op) {
    if (t_state.system_batch != nullptr) {
        t_state.system_batch->ops.push_back(std::move(op));
        return;
    }
    queued_system_ops().push_back(std::move(op));
    g_systems_queued.store(queued_system_ops().size(), std::memory_order_relaxed);
    if (systems_direct()) flush_systems_locked(true);
}

bool add_system(SystemType&& t, std::string& why) {
    const std::lock_guard writer(g_system_writer);
    bool same = false;
    if (!check_system_locked(t, same, why)) return false;
    if (same && t_state.system_batch == nullptr && queued_system_ops().empty()) return true;
    queue_system_locked(SystemBatch::Pending::Op{std::make_unique<SystemType>(std::move(t)), {}, {}});
    return true;
}

}  // namespace

void flush_queued_systems_at_safe_point() {
    const std::lock_guard writer(g_system_writer);
    apply_queue_locked();
}

namespace {

}  // namespace

void register_system(std::string_view name, std::string_view subsystem, void (*describe)(SystemBuilder&), std::string_view module) {
    SystemType t;
    t.name = name;
    t.hash = core::fnv1a64(name);
    t.subsystem = subsystem;
    t.module = module;
    SystemBuilder b(t);
    describe(b);
    normalise_access(t);
    std::string why;
    if (!add_system(std::move(t), why)) core::emit(core::Severity::Error, "schema", why);
}

bool declare_system(SystemType&& t, std::string& error) {
    if (t.name.empty() || t.module.empty()) { error = "a script system needs a name and its unit"; return false; }
    t.hash = core::fnv1a64(t.name);
    t.script = true;
    normalise_access(t);
    return add_system(std::move(t), error);
}

SystemBatch::SystemBatch() noexcept {
    if (t_state.system_batch != nullptr) return;
    pending_ = std::make_unique<Pending>();
    t_state.system_batch = pending_.get();
}

SystemBatch::~SystemBatch() noexcept { (void)apply(); }

bool SystemBatch::apply() noexcept {
    if (pending_ == nullptr) return true;
    const std::unique_ptr<Pending> pending = std::move(pending_);
    t_state.system_batch = nullptr;
    const std::lock_guard writer(g_system_writer);
    for (Pending::Op& op : pending->ops) queued_system_ops().push_back(std::move(op));
    g_systems_queued.store(queued_system_ops().size(), std::memory_order_relaxed);
    if (systems_direct()) flush_systems_locked(true);
    return queued_system_ops().empty();
}

void undeclare_system(std::string_view name, std::string_view module) {
    const std::lock_guard writer(g_system_writer);
    queue_system_locked(SystemBatch::Pending::Op{nullptr, std::string(name), std::string(module)});
}

}  // namespace jage::schema

JAGE_DOCS_SECTION("components.md", &jage::schema::docs_components);
JAGE_DOCS_SECTION("events.md", &jage::schema::docs_events);
JAGE_DOCS_SECTION("systems.md", &jage::schema::docs_systems);
JAGE_TEST_SCENE_PROBE("components-round-trip", "schema", &jage::schema::probe_round_trip);
