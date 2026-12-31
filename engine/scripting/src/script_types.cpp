// Script types: schema types declared by C++ modules and C# assemblies through the ABI (chapter 22).
#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <cmath>
#include <cstddef>
#include <limits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <unordered_set>

#include "jage/core/diagnostics.hpp"
#include "jage/ecs/relayout.hpp"
#include "jage/schema/layout.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::scripting {
namespace {

constexpr std::size_t kSlots = 2048;

struct State {
    std::mutex mutex;
    std::unordered_set<std::string> strings;                  // names and docs, shared by every reload that repeats them
    std::unordered_map<std::uint64_t, std::unique_ptr<std::uint8_t[]>> blobs;          // the registered defaults per type
    std::unordered_map<std::uint64_t, std::unique_ptr<std::uint8_t[]>> pending_blobs;  // defaults for registrations queued until the safe point
    std::unordered_map<std::uint64_t, std::unique_ptr<std::uint8_t[]>> retired_blobs;  // at most one retired defaults blob per type
    std::array<const schema::Type*, kSlots> slot_types{};     // the registry entry each slot's copy and destroy serve
    std::unordered_map<std::uint64_t, std::uint32_t> slot_of;
    std::uint32_t slots = 0;
    std::vector<ecs::World*> worlds;
};

constinit thread_local bool t_in_script_register = false;
void on_script_safe_point(std::span<const std::uint64_t> changed);

State& state() {
    static State* s = [] {
        auto* inst = new State();  // outlives every static destructor that may still free a component
        schema::add_safe_point_hook(&on_script_safe_point);
        return inst;
    }();
    return *s;
}

void on_script_safe_point(std::span<const std::uint64_t> changed) {
    if (t_in_script_register) return;
    State& s = state();
    std::lock_guard lock(s.mutex);
    for (const std::uint64_t hash : changed) {
        const schema::Type* reg = schema::find_type(hash);
        if (const auto slot_it = s.slot_of.find(hash); slot_it != s.slot_of.end() && slot_it->second < kSlots && reg != nullptr)
            s.slot_types[slot_it->second] = reg;
        if (const auto pit = s.pending_blobs.find(hash); pit != s.pending_blobs.end()) {
            if (reg != nullptr && reg->defaults == pit->second.get()) {
                auto& cur = s.blobs[hash];
                if (cur != nullptr) s.retired_blobs[hash] = std::move(cur);
                cur = std::move(pit->second);
            }
            s.pending_blobs.erase(pit);
        }
    }
}

constinit thread_local int t_relayout = 0;
constinit thread_local BatchStatus t_batch_status = BatchStatus::None;

std::string_view keep(State& s, const char* text) {
    if (text == nullptr) return {};
    return *s.strings.emplace(text).first;
}

using VersionSlot = std::atomic<std::uint64_t>;
struct BufferVersions {
    std::mutex mutex;
    std::deque<VersionSlot> slots;
    std::vector<VersionSlot*> free;
};

BufferVersions& buffer_versions() {
    static auto* versions = new BufferVersions;
    return *versions;
}

struct alignas(std::max_align_t) BufferPrefix { VersionSlot* slot; };

BufferPrefix* prefix(void* data) {
    return data ? static_cast<BufferPrefix*>(data) - 1 : nullptr;
}

BufferPrefix* allocate_buffer(std::uint32_t count, std::uint32_t size) {
    constexpr auto limit = std::numeric_limits<std::size_t>::max() - sizeof(BufferPrefix);
    if (size == 0 || count <= limit / size) {
        auto* p = static_cast<BufferPrefix*>(std::malloc(sizeof(BufferPrefix) + static_cast<std::size_t>(count) * size));
        if (p) { p->slot = nullptr; return p; }
    }
    core::emit(core::Severity::Error, "scripting", "buffer allocation failed");
    return nullptr;
}

void release_buffer(JageBuffer& b) {
    auto* p = prefix(b.data);
    if (!p) return;
    if (p->slot) {
        p->slot->fetch_add(1, std::memory_order_release);
        auto& pool = buffer_versions();
        std::lock_guard lock(pool.mutex);
        pool.free.push_back(p->slot);
    }
    std::free(p);
    b.data = nullptr;
    b.count = b.capacity = 0;
}

void resize(JageBuffer& b, std::uint32_t n) {
    if (b.element_size == 0 || n == b.count) return;
    auto* old = prefix(b.data);
    if (n > b.capacity) {
        const std::uint32_t cap = std::max({n, b.capacity * 2u, 4u});
        auto* p = allocate_buffer(cap, b.element_size);
        if (!p) return;
        void* data = p + 1;
        if (b.count != 0) std::memcpy(data, b.data, static_cast<std::size_t>(b.count) * b.element_size);
        if (old && old->slot) {
            p->slot = old->slot;
            p->slot->fetch_add(1, std::memory_order_release);
        }
        std::free(old);
        b.data = data;
        b.capacity = cap;
    } else if (old && old->slot) old->slot->fetch_add(1, std::memory_order_release);
    if (n > b.count) std::memset(static_cast<std::uint8_t*>(b.data) + static_cast<std::size_t>(b.count) * b.element_size, 0, static_cast<std::size_t>(n - b.count) * b.element_size);
    b.count = n;
}

std::size_t field_size(const void* f) { return static_cast<const JageBuffer*>(f)->count; }
void field_resize(void* f, std::size_t n) { resize(*static_cast<JageBuffer*>(f), static_cast<std::uint32_t>(n)); }
void* field_data(void* f) { return static_cast<JageBuffer*>(f)->data; }

void copy_value(const schema::Type& t, void* dst, const void* src) {
    std::memcpy(dst, src, t.size);
    for (const schema::Field& f : t.fields) {
        if (f.kind == schema::Kind::Buffer) {
            auto& d = *reinterpret_cast<JageBuffer*>(static_cast<std::uint8_t*>(dst) + f.offset);
            const auto& s = *reinterpret_cast<const JageBuffer*>(static_cast<const std::uint8_t*>(src) + f.offset);
            d.data = nullptr;
            d.count = d.capacity = 0;
            d.element_size = f.element_size;
            d.element_align = s.element_align;
            resize(d, s.count);
            if (s.count != 0 && d.count == s.count) std::memcpy(d.data, s.data, static_cast<std::size_t>(s.count) * f.element_size);
        } else if (f.kind == schema::Kind::Struct) {
            const schema::Type* sub = schema::find_type(f.type);
            if (sub == nullptr || sub->trivial || sub->copy == nullptr || f.size != sub->size) continue;
            for (std::uint32_t i = 0; i < f.count; ++i) {
                const std::size_t off = f.offset + static_cast<std::size_t>(i) * f.size;
                sub->copy(static_cast<std::uint8_t*>(dst) + off, static_cast<const std::uint8_t*>(src) + off);
            }
        }
    }
}

void destroy_value(const schema::Type& t, void* p) {
    for (const schema::Field& f : t.fields) {
        if (f.kind == schema::Kind::Buffer) {
            auto& b = *reinterpret_cast<JageBuffer*>(static_cast<std::uint8_t*>(p) + f.offset);
            release_buffer(b);
        } else if (f.kind == schema::Kind::Struct) {
            const schema::Type* sub = schema::find_type(f.type);
            if (sub == nullptr || sub->trivial || sub->destroy == nullptr || f.size != sub->size) continue;
            for (std::uint32_t i = 0; i < f.count; ++i)
                sub->destroy(static_cast<std::uint8_t*>(p) + f.offset + static_cast<std::size_t>(i) * f.size);
        }
    }
}

template <std::size_t I> void slot_copy(void* d, const void* s) { copy_value(*state().slot_types[I], d, s); }
template <std::size_t I> void slot_destroy(void* p) { destroy_value(*state().slot_types[I], p); }
template <std::size_t... I> constexpr auto copies(std::index_sequence<I...>) { return std::array<void (*)(void*, const void*), sizeof...(I)>{&slot_copy<I>...}; }
template <std::size_t... I> constexpr auto destroys(std::index_sequence<I...>) { return std::array<void (*)(void*), sizeof...(I)>{&slot_destroy<I>...}; }
constexpr auto kCopies = copies(std::make_index_sequence<kSlots>{});
constexpr auto kDestroys = destroys(std::make_index_sequence<kSlots>{});

bool is_script_type(const State& s, std::uint64_t hash) { return s.slot_of.contains(hash); }

static_assert(JAGE_TYPE_CARRY_ON_HANDOVER == 64u && JAGE_TYPE_TELEMETRY == 128u && JAGE_TYPE_TELEMETRY_CRASH == 256u, "a type flag keeps its bit");
constexpr std::uint32_t kKnownTypeFlags = JAGE_TYPE_COMPONENT | JAGE_TYPE_ENUM | JAGE_TYPE_EVENT | JAGE_TYPE_ENABLEABLE | JAGE_TYPE_NOT_SAVED | JAGE_TYPE_ADMISSION | JAGE_TYPE_CARRY_ON_HANDOVER | JAGE_TYPE_TELEMETRY | JAGE_TYPE_TELEMETRY_CRASH;
constexpr std::uint32_t kKnownFieldFlags = JAGE_FIELD_HAS_MIN | JAGE_FIELD_HAS_MAX | JAGE_FIELD_REPLICATED | JAGE_FIELD_PREDICTED | JAGE_FIELD_HIDDEN |
                                           JAGE_FIELD_READ_ONLY | JAGE_FIELD_INTERPOLATED | JAGE_FIELD_OWNER_ONLY | JAGE_FIELD_NON_OWNER_ONLY |
                                           JAGE_FIELD_NOT_SENT | JAGE_FIELD_NOT_SAVED;

std::string hex_bits(std::uint32_t bits) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%X", bits);
    return text;
}

bool check(const JageTypeDesc& d, std::string& error) {
    const std::string name = d.name != nullptr ? d.name : "";
    if (name.empty()) { error = "a script type needs a name"; return false; }
    if ((d.flags & ~kKnownTypeFlags) != 0) { error = name + ": type flag bits " + hex_bits(d.flags & ~kKnownTypeFlags) + " are unknown to this engine"; return false; }
    if ((d.flags & JAGE_TYPE_ENUM) != 0) {
        if (d.entry_count != 0 && d.entries == nullptr) { error = name + ": entries missing"; return false; }
        return true;
    }
    if ((d.flags & JAGE_TYPE_EVENT) != 0 && (d.flags & JAGE_TYPE_COMPONENT) != 0) { error = name + ": an event is not a component"; return false; }
    if ((d.flags & JAGE_TYPE_TELEMETRY) != 0 && ((d.flags & JAGE_TYPE_COMPONENT) != 0 || (d.flags & JAGE_TYPE_EVENT) != 0)) {
        error = name + ": a telemetry event is neither a component nor a gameplay event";
        return false;
    }
    if ((d.flags & JAGE_TYPE_TELEMETRY_CRASH) != 0 && (d.flags & JAGE_TYPE_TELEMETRY) == 0) {
        error = name + ": only a telemetry event sets the crash category";
        return false;
    }
    if ((d.flags & JAGE_TYPE_ENABLEABLE) != 0 && (d.flags & JAGE_TYPE_COMPONENT) == 0) { error = name + ": only a component has an enable bit"; return false; }
    if ((d.flags & (JAGE_TYPE_NOT_SAVED | JAGE_TYPE_CARRY_ON_HANDOVER)) != 0 && (d.flags & JAGE_TYPE_COMPONENT) == 0) { error = name + ": only a component stays out of save records"; return false; }
    if (d.route > static_cast<std::uint32_t>(schema::EventRoute::ClientToServer)) { error = name + ": unknown event route"; return false; }
    if ((d.flags & JAGE_TYPE_ADMISSION) != 0 && ((d.flags & JAGE_TYPE_EVENT) == 0 || d.route != static_cast<std::uint32_t>(schema::EventRoute::ClientToServer))) {
        error = name + ": only a client-to-server event passes an open admission";
        return false;
    }
    if (d.size == 0 || d.align == 0 || (d.align & (d.align - 1)) != 0 || d.align > 64) { error = name + ": size or alignment out of range"; return false; }
    if (d.field_count != 0 && d.fields == nullptr) { error = name + ": fields missing"; return false; }
    for (std::uint32_t i = 0; i < d.field_count; ++i) {
        const JageFieldDesc& f = d.fields[i];
        const std::string fname = f.name != nullptr ? f.name : "";
        if (fname.empty()) { error = name + ": a field needs a name"; return false; }
        if ((f.flags & ~kKnownFieldFlags) != 0) { error = name + "." + fname + ": field flag bits " + hex_bits(f.flags & ~kKnownFieldFlags) + " are unknown to this engine"; return false; }
        if ((f.flags & JAGE_FIELD_NOT_SAVED) != 0 && (d.flags & JAGE_TYPE_COMPONENT) == 0) { error = name + "." + fname + ": only a component's field stays out of save records"; return false; }
        if (f.kind > static_cast<std::uint32_t>(schema::Kind::LocalizedAsset)) { error = name + "." + fname + ": unknown kind"; return false; }
        const std::uint64_t end = static_cast<std::uint64_t>(f.offset) + static_cast<std::uint64_t>(f.size) * std::max(f.count, 1u);
        if (f.size == 0 || end > d.size) { error = name + "." + fname + ": outside the type"; return false; }
        if (f.kind == static_cast<std::uint32_t>(schema::Kind::Buffer) && (f.size != sizeof(JageBuffer) || f.count > 1 || f.element_size == 0)) {
            error = name + "." + fname + ": a Buffer field is one JageBuffer header with an element size";
            return false;
        }
        const auto k = static_cast<schema::Kind>(f.kind == static_cast<std::uint32_t>(schema::Kind::Buffer) ? f.element : f.kind);
        if ((k == schema::Kind::Enum || k == schema::Kind::Struct) && f.type == 0) { error = name + "." + fname + ": names no type"; return false; }
    }
    return true;
}

schema::Type build(State& s, const JageTypeDesc& d, std::unique_ptr<std::uint8_t[]>& blob) {
    schema::Type t;
    t.name = keep(s, d.name);
    t.hash = core::fnv1a64(t.name);
    t.module = keep(s, d.module != nullptr ? d.module : "");
    t.version = std::max(d.version, 1u);
    if ((d.flags & JAGE_TYPE_ENUM) != 0) {
        for (std::uint32_t i = 0; i < d.entry_count; ++i) t.enum_entries.push_back(schema::EnumEntry{keep(s, d.entries[i].name), d.entries[i].value});
        return t;
    }
    t.size = d.size;
    t.align = d.align;
    t.is_component = (d.flags & JAGE_TYPE_COMPONENT) != 0;
    t.is_event = (d.flags & JAGE_TYPE_EVENT) != 0;
    t.is_telemetry = (d.flags & JAGE_TYPE_TELEMETRY) != 0;
    t.telemetry_category = (d.flags & JAGE_TYPE_TELEMETRY_CRASH) != 0 ? schema::TelemetryCategory::Crash : schema::TelemetryCategory::Usage;
    t.enableable = (d.flags & JAGE_TYPE_ENABLEABLE) != 0;
    t.carry_on_handover = (d.flags & JAGE_TYPE_CARRY_ON_HANDOVER) != 0;
    t.not_saved = t.carry_on_handover || (d.flags & JAGE_TYPE_NOT_SAVED) != 0;
    t.admission = (d.flags & JAGE_TYPE_ADMISSION) != 0;
    t.route = static_cast<schema::EventRoute>(d.route);
    if (d.doc != nullptr) t.doc = keep(s, d.doc);
    if (d.inspector != nullptr) t.inspector = keep(s, d.inspector);
    bool buffers = false;
    for (std::uint32_t i = 0; i < d.field_count; ++i) {
        const JageFieldDesc& in = d.fields[i];
        schema::Field f;
        f.name = keep(s, in.name);
        f.doc = keep(s, in.doc);
        f.inspector = keep(s, in.inspector);
        for (auto attrs = f.inspector; !attrs.empty();) {
            const auto end = attrs.find(';');
            const auto item = attrs.substr(0, end);
            if (item.starts_with("keyed=")) f.keyed = item.substr(6);
            if (item.starts_with("ledger=")) f.ledger = item.substr(7);
            if (end == attrs.npos) break;
            attrs.remove_prefix(end + 1);
        }
        f.kind = static_cast<schema::Kind>(in.kind);
        f.offset = in.offset;
        f.size = in.size;
        f.count = std::max(in.count, 1u);
        f.type = in.type;
        f.element = static_cast<schema::Kind>(in.element);
        f.element_size = in.element_size;
        f.min = in.min;
        f.max = in.max;
        f.has_min = (in.flags & JAGE_FIELD_HAS_MIN) != 0;
        f.has_max = (in.flags & JAGE_FIELD_HAS_MAX) != 0;
        f.replicated = (in.flags & (JAGE_FIELD_REPLICATED | JAGE_FIELD_PREDICTED)) != 0;
        f.predicted = (in.flags & JAGE_FIELD_PREDICTED) != 0;
        f.interpolated = (in.flags & JAGE_FIELD_INTERPOLATED) != 0;
        if (f.interpolated) f.replicated = true;
        if ((in.flags & JAGE_FIELD_OWNER_ONLY) != 0) f.send_to = schema::ReplicateTo::Owner;
        if ((in.flags & JAGE_FIELD_NON_OWNER_ONLY) != 0) f.send_to = schema::ReplicateTo::NonOwner;
        if (f.send_to != schema::ReplicateTo::All) f.replicated = true;
        f.hidden = (in.flags & JAGE_FIELD_HIDDEN) != 0;
        f.read_only = (in.flags & JAGE_FIELD_READ_ONLY) != 0;
        f.not_sent = (in.flags & JAGE_FIELD_NOT_SENT) != 0;
        f.not_saved = (in.flags & JAGE_FIELD_NOT_SAVED) != 0;
        f.period = in.period;
        if (in.quant_bits == JAGE_QUANT_STEP)
            f.quant = schema::Quantisation{in.quant_min > 0 ? schema::Quantisation::kStep : schema::Quantisation::kInvalid, 0, 0, in.quant_min};
        else if (in.quant_bits != 0)
            f.quant = schema::Quantisation{in.quant_bits, in.quant_min, in.quant_max, (in.quant_max - in.quant_min) / (std::ldexp(1.0, static_cast<int>(std::min(in.quant_bits, 1024u))) - 1.0)};
        if (f.kind == schema::Kind::Buffer) {
            buffers = true;
            f.buffer_size = &field_size;
            f.buffer_resize = &field_resize;
            f.buffer_data = &field_data;
        }
        t.fields.push_back(f);
    }
    blob = std::make_unique<std::uint8_t[]>(d.size);
    std::uint8_t* defaults = blob.get();
    if (d.defaults != nullptr) std::memcpy(defaults, d.defaults, d.size);
    else std::memset(defaults, 0, d.size);
    t.defaults = defaults;
    t.trivial = !buffers;
    t.relocatable = !buffers;  // script buffers live on the heap only: no mapped image holds them
    return t;
}

const schema::Type* find_in_built(std::uint64_t hash, std::span<const schema::Type> built) {
    for (const schema::Type& t : built)
        if (t.hash == hash) return &t;
    return nullptr;
}

const schema::Type* resolve_type(std::uint64_t hash, std::span<const schema::Type> built) {
    if (const schema::Type* local = find_in_built(hash, built)) return local;
    return schema::find_type(hash);
}

bool has_struct_cycle(const schema::Type& t, std::span<const schema::Type> built, std::vector<std::uint64_t>& stack) {
    if (std::find(stack.begin(), stack.end(), t.hash) != stack.end()) return true;
    stack.push_back(t.hash);
    for (const schema::Field& f : t.fields) {
        if (f.kind != schema::Kind::Struct) continue;
        const schema::Type* sub = resolve_type(f.type, built);
        if (sub != nullptr && has_struct_cycle(*sub, built, stack)) { stack.pop_back(); return true; }
    }
    stack.pop_back();
    return false;
}

bool has_owned_buffers(const schema::Type& t, std::span<const schema::Type> built, int depth = 0) {
    if (depth > 64) return false;
    if (t.enum_entries.empty() && t.size != 0 && find_in_built(t.hash, built) == nullptr && !t.trivial) return true;
    for (const schema::Field& f : t.fields) {
        if (f.kind == schema::Kind::Buffer) return true;
        if (f.kind == schema::Kind::Struct) {
            const schema::Type* sub = resolve_type(f.type, built);
            if (sub != nullptr && has_owned_buffers(*sub, built, depth + 1)) return true;
        }
    }
    return false;
}

void empty_engine_buffers(const schema::Type& t, std::uint8_t* dst, const std::uint8_t* def, int depth = 0) {
    if (depth > 64 || def == nullptr) return;
    for (const schema::Field& f : t.fields) {
        if (f.kind == schema::Kind::Buffer) {
            std::memcpy(dst + f.offset, def + f.offset, f.size);
        } else if (f.kind == schema::Kind::Struct) {
            const schema::Type* sub = schema::find_type(f.type);
            if (sub == nullptr || sub->trivial || sub->defaults == nullptr || f.size != sub->size) continue;
            for (std::uint32_t i = 0; i < f.count; ++i) {
                const std::size_t off = f.offset + static_cast<std::size_t>(i) * f.size;
                empty_engine_buffers(*sub, dst + off, static_cast<const std::uint8_t*>(sub->defaults), depth + 1);
            }
        }
    }
}

void empty_script_defaults(const State& s, const schema::Type& t, std::uint8_t* dst, std::span<const schema::Type> built, int depth = 0) {
    if (depth > 64) return;
    for (const schema::Field& f : t.fields) {
        if (f.kind == schema::Kind::Buffer) {
            auto& b = *reinterpret_cast<JageBuffer*>(dst + f.offset);
            b = JageBuffer{};
            b.element_size = f.element_size;
        } else if (f.kind == schema::Kind::Struct) {
            const schema::Type* sub = resolve_type(f.type, built);
            if (sub == nullptr || f.size != sub->size) continue;
            const bool sub_is_script = find_in_built(f.type, built) != nullptr || is_script_type(s, sub->hash);
            for (std::uint32_t i = 0; i < f.count; ++i) {
                std::uint8_t* elem = dst + f.offset + static_cast<std::size_t>(i) * f.size;
                if (sub_is_script) empty_script_defaults(s, *sub, elem, built, depth + 1);
                else if (!sub->trivial && sub->defaults != nullptr)
                    empty_engine_buffers(*sub, elem, static_cast<const std::uint8_t*>(sub->defaults), depth + 1);
            }
        }
    }
}

}  // namespace

RelayoutScope::RelayoutScope() noexcept { ++t_relayout; }
RelayoutScope::~RelayoutScope() { --t_relayout; }

void track_world(ecs::World& w) {
    State& s = state();
    std::lock_guard lock(s.mutex);
    if (std::find(s.worlds.begin(), s.worlds.end(), &w) == s.worlds.end()) s.worlds.push_back(&w);
}

bool script_type(std::uint64_t hash) {
    State& s = state();
    std::lock_guard lock(s.mutex);
    return is_script_type(s, hash);
}

void untrack_world(ecs::World& w) {
    State& s = state();
    std::lock_guard lock(s.mutex);
    std::erase(s.worlds, &w);
}

BatchStatus last_batch_status() noexcept { return t_batch_status; }
void reset_batch_status() noexcept { t_batch_status = BatchStatus::None; }

namespace {

bool register_batch(State& s, std::span<const JageTypeDesc> descs, std::string& error);

}  // namespace

bool register_types(std::span<const JageTypeDesc> descs, std::string& error) {
    State& s = state();
    std::lock_guard lock(s.mutex);
    const schema::ReadScope read("scripting");  // after the lock: a drain that holds it never waits on this reader
    // a drain refusal stays the outcome until the host resets it: the unit's entry may register more than once
    const bool ok = register_batch(s, descs, error);
    if (t_batch_status != BatchStatus::RefusedByDrain) t_batch_status = ok ? BatchStatus::Applied : BatchStatus::Refused;
    return ok;
}

namespace {

bool register_batch(State& s, std::span<const JageTypeDesc> descs, std::string& error) {
    for (const JageTypeDesc& d : descs)
        if (!check(d, error)) return false;
    std::vector<schema::Type> built;
    std::vector<std::unique_ptr<std::uint8_t[]>> blobs(descs.size());
    built.reserve(descs.size());
    for (std::size_t i = 0; i < descs.size(); ++i) built.push_back(build(s, descs[i], blobs[i]));
    for (std::size_t i = 0; i < built.size(); ++i) {
        if (!built[i].enum_entries.empty()) continue;
        std::vector<std::uint64_t> stack;
        if (has_struct_cycle(built[i], built, stack)) {
            error = std::string(built[i].name) + ": cyclic struct field";
            return false;
        }
        if (const std::string issue = schema::shared_bytes_issue(built[i]); !issue.empty()) {
            error = std::string(built[i].name) + ": " + issue;
            return false;
        }
        for (const schema::Field& f : built[i].fields) {
            if (f.kind != schema::Kind::Buffer || f.element != schema::Kind::Struct) continue;
            const schema::Type* sub = resolve_type(f.type, built);
            if (sub != nullptr && has_owned_buffers(*sub, built)) {
                error = std::string(built[i].name) + "." + std::string(f.name) + ": a Buffer element struct cannot hold a Buffer";
                return false;
            }
        }
        const bool owned = has_owned_buffers(built[i], built);
        built[i].trivial = !owned;
        built[i].relocatable = !owned;
        if (owned && blobs[i] != nullptr) empty_script_defaults(s, built[i], blobs[i].get(), built);
    }
    // a layout that changes under live data migrates through schema JSON (ecs/relayout.hpp)
    std::vector<std::uint64_t> changed;
    for (const schema::Type& t : built) {
        const schema::Type* old = schema::find_type(t.hash);
        if (old == nullptr) continue;
        if (!is_script_type(s, t.hash)) {
            error = std::string(t.name) + " is an engine type; a script cannot register it";
            return false;
        }
        // an enable bit that comes or goes rebuilds the archetypes like a layout change: their bit arrays follow the type
        if (schema::layout_fingerprint(*old) != schema::layout_fingerprint(t) || old->enableable != t.enableable) changed.push_back(t.hash);
    }
    // a component holding a changed struct changes with it
    for (bool grew = true; grew;) {
        grew = false;
        for (const schema::Type* t : schema::types()) {
            if (!t->is_component || std::find(changed.begin(), changed.end(), t->hash) != changed.end()) continue;
            for (const schema::Field& f : t->fields)
                if ((f.kind == schema::Kind::Struct || f.element == schema::Kind::Struct) && std::find(changed.begin(), changed.end(), f.type) != changed.end()) {
                    changed.push_back(t->hash);
                    grew = true;
                    break;
                }
        }
    }
    if (!changed.empty() && t_relayout == 0) {
        error = "the layout of " + std::string(schema::find_type(changed.front())->name) + " changed; a script host reload migrates it";
        return false;
    }
    std::size_t new_slots = 0;
    for (const schema::Type& t : built)
        if (t.enum_entries.empty() && t.size != 0 && !s.slot_of.contains(t.hash)) ++new_slots;
    if (s.slots + new_slots > kSlots) {
        error = "more than 2048 script types";
        return false;
    }
    for (ecs::World* w : s.worlds)
        if (!changed.empty() && w->pending_command_count() != 0) {
            error = "commands are pending: play them back before a component changes its layout";
            return false;
        }
    // a type that comes again as it is compares equal, so a batch of such and of new types waits for no reader
    for (schema::Type& t : built)
        if (const auto it = s.slot_of.find(t.hash); it != s.slot_of.end() && it->second < kSlots) { t.copy = kCopies[it->second]; t.destroy = kDestroys[it->second]; }
    // one drain for the whole batch before anything is stashed or written
    std::vector<const schema::Type*> members;
    members.reserve(built.size());
    for (const schema::Type& t : built) members.push_back(&t);
    const schema::BatchScope batch(members, "scripting");
    if (!batch.ok()) {
        if (batch.refused_by_drain()) t_batch_status = BatchStatus::RefusedByDrain;
        error = batch.error();
        return false;
    }
    std::vector<ecs::ComponentStash> stashes;
    for (ecs::World* w : s.worlds)
        for (const std::uint64_t type : changed) {
            const schema::Type* t = schema::find_type(type);
            if (t == nullptr || !t->is_component) continue;
            ecs::ComponentStash st;
            if (!ecs::stash_component(*w, type, st, error)) return false;
            stashes.push_back(std::move(st));
        }
    // a refusal here is not the drain's or the limit's (the batch holds both): the rest still completes
    std::string full;
    t_in_script_register = true;
    for (std::size_t i = 0; i < built.size(); ++i) {
        schema::Type& t = built[i];
        const std::uint64_t hash = t.hash;
        if (t.enum_entries.empty() && t.size != 0) {
            auto it = s.slot_of.find(t.hash);
            std::uint32_t slot = 0;
            if (it != s.slot_of.end()) slot = it->second;
            else {
                if (s.slots == kSlots) {
                    t_in_script_register = false;
                    error = "more than 2048 script types";
                    return false;
                }
                slot = s.slots++;
                s.slot_of.emplace(t.hash, slot);
            }
            t.copy = kCopies[slot];
            t.destroy = kDestroys[slot];
            const std::string name(t.name);
            if (!schema::register_type(std::move(t))) {
                if (full.empty()) full = name + " refused by the schema registry";
                continue;
            }
            if (const schema::Type* reg = schema::find_type(hash)) s.slot_types[slot] = reg;
        } else {
            s.slot_of.emplace(t.hash, 0xFFFFFFFFu);
            const std::string name(t.name);
            if (!schema::register_type(std::move(t))) {
                if (full.empty()) full = name + " refused by the schema registry";
                continue;
            }
        }
        // keep active or queued defaults alive; at most one retired blob per type stays live
        if (blobs[i] != nullptr) {
            const schema::Type* reg = schema::find_type(hash);
            if (reg != nullptr && reg->defaults == blobs[i].get()) {
                auto& cur = s.blobs[hash];
                if (cur != nullptr) s.retired_blobs[hash] = std::move(cur);
                cur = std::move(blobs[i]);
            } else if (schema::has_pending_registration(hash)) {
                s.pending_blobs[hash] = std::move(blobs[i]);
            }
        }
    }
    t_in_script_register = false;
    std::size_t k = 0;
    std::unordered_set<std::string> said;  // one line for a field, whatever its rows
    for (ecs::World* w : s.worlds)
        for (const std::uint64_t type : changed) {
            const schema::Type* t = schema::find_type(type);
            if (t == nullptr || !t->is_component) continue;
            std::vector<schema::Issue> issues;
            ecs::restore_component(*w, stashes[k++], issues);
            for (const schema::Issue& i : issues)
                if (std::string text = i.type + "." + i.field + ": " + i.message; said.insert(text).second)
                    core::emit(i.error ? core::Severity::Error : core::Severity::Warning, "scripting", text);
        }
    for (const std::uint64_t type : changed)
        core::emit(core::Severity::Info, "scripting", "migrated " + std::string(schema::find_type(type)->name) + " to its new layout");
    if (!full.empty()) {
        error = std::move(full);
        return false;
    }
    return true;
}

}  // namespace

std::uint32_t buffer_data(void* component, std::uint64_t type, std::uint32_t field, void** data) {
    const schema::Type* t = schema::find_type(type);
    if (component == nullptr || t == nullptr || field >= t->fields.size() || t->fields[field].kind != schema::Kind::Buffer) {
        if (data != nullptr) *data = nullptr;
        return 0;
    }
    const schema::Field& f = t->fields[field];
    void* p = static_cast<std::uint8_t*>(component) + f.offset;
    if (data != nullptr) *data = f.buffer_data(p);
    return static_cast<std::uint32_t>(f.buffer_size(p));
}

const std::uint64_t* script_buffer_version(JageBuffer* buffer) {
    if (!buffer) return nullptr;
    std::atomic_ref<void*> data(buffer->data);
    auto* p = prefix(data.load(std::memory_order_acquire));
    if (p) {
        auto* slot = std::atomic_ref<VersionSlot*>(p->slot).load(std::memory_order_acquire);
        if (slot) return reinterpret_cast<const std::uint64_t*>(slot);
    }
    auto& pool = buffer_versions();
    std::lock_guard lock(pool.mutex);
    p = prefix(data.load(std::memory_order_acquire));
    if (!p) {
        p = allocate_buffer(0, 0);
        if (!p) return nullptr;
        data.store(p + 1, std::memory_order_release);
    }
    std::atomic_ref<VersionSlot*> version(p->slot);
    auto* slot = version.load(std::memory_order_acquire);
    if (!slot) {
        if (pool.free.empty()) slot = &pool.slots.emplace_back(1);
        else { slot = pool.free.back(); pool.free.pop_back(); }
        version.store(slot, std::memory_order_release);
    }
    return reinterpret_cast<const std::uint64_t*>(slot);
}

void resize_script_buffer(JageBuffer& b, std::uint32_t count) { resize(b, count); }

void* buffer_resize(void* component JAGE_LIFETIMEBOUND, std::uint64_t type, std::uint32_t field, std::uint32_t count) {
    const schema::Type* t = schema::find_type(type);
    if (component == nullptr || t == nullptr || field >= t->fields.size() || t->fields[field].kind != schema::Kind::Buffer) return nullptr;
    const schema::Field& f = t->fields[field];
    void* p = static_cast<std::uint8_t*>(component) + f.offset;
    if (f.buffer_resize == &field_resize) static_cast<JageBuffer*>(p)->element_size = f.element_size;
    f.buffer_resize(p, count);
    return f.buffer_data(p);
}

}  // namespace jage::scripting
