#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/abi_layout.hpp"
#include "jage/core/fp_strict.hpp"

#if defined(_WIN32)
extern "C" __declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char* name, char* buffer, unsigned long size);
#else
#include <cstdlib>
#endif

JAGE_FP_STRICT_BEGIN

// The C++ gameplay module API, header-only over the ABI table (manual chapter 22).
namespace jage::gameplay {

inline const JageApi* g_api = nullptr;
[[nodiscard]] inline const JageApi& api() noexcept { return *g_api; }

using TypeId = std::uint64_t;
template <typename T>
[[nodiscard]] constexpr TypeId type_id() noexcept { return schema::type_hash_of<T>(); }

struct Entity {
    std::uint64_t id = 0;
    [[nodiscard]] bool valid() const noexcept { return (id >> 32) != 0; }
    [[nodiscard]] std::uint32_t index() const noexcept { return static_cast<std::uint32_t>(id); }
    [[nodiscard]] std::uint32_t generation() const noexcept { return static_cast<std::uint32_t>(id >> 32); }
    friend bool operator==(Entity a, Entity b) noexcept { return a.id == b.id; }
    [[nodiscard]] operator schema::EntityRef() const noexcept { return schema::EntityRef{id}; }
};

template <typename T>
class alignas(8) Buffer {
public:
    using value_type = T;
    [[nodiscard]] std::span<T> span() noexcept { return {static_cast<T*>(h_.data), h_.count}; }
    [[nodiscard]] std::span<const T> span() const noexcept { return {static_cast<const T*>(h_.data), h_.count}; }
    [[nodiscard]] T* data() noexcept { return static_cast<T*>(h_.data); }
    [[nodiscard]] std::size_t size() const noexcept { return h_.count; }
    void resize(std::size_t n) { api().script_buffer_resize(&h_, static_cast<std::uint32_t>(n)); }
    void push_back(const T& v) {
        resize(h_.count + 1);
        static_cast<T*>(h_.data)[h_.count - 1] = v;
    }
    void erase_front(std::size_t n) {
        if (n >= h_.count) { resize(0); return; }
        std::memmove(h_.data, static_cast<T*>(h_.data) + n, (h_.count - n) * sizeof(T));
        resize(h_.count - n);
    }
    T& operator[](std::size_t i) noexcept { return static_cast<T*>(h_.data)[i]; }
private:
    JageBuffer h_ = [] { JageBuffer b{}; b.element_size = sizeof(T); b.element_align = alignof(T); return b; }();
};
static_assert(sizeof(Buffer<float>) == sizeof(JageBuffer) && sizeof(JageBuffer) == 24 && alignof(JageBuffer) == 8 && offsetof(JageBuffer, count) == 8);

struct DeclaredType {
    std::string_view module;
    schema::Type type;
    bool is_enum = false;
};
inline std::vector<DeclaredType>& declared_types() {
    static std::vector<DeclaredType> v;
    return v;
}
#ifndef JAGE_GAMEPLAY_MODULE_NAME
#define JAGE_GAMEPLAY_MODULE_NAME ""
#endif

template <typename T>
schema::Type describe(std::string_view name, std::uint32_t version, bool component, void (*fn)(schema::Builder<T>&), bool event = false) {
    static T instance{};
    schema::Type t;
    t.name = name;
    t.hash = core::fnv1a64(name);
    t.version = version;
    t.size = sizeof(T);
    t.align = alignof(T);
    t.is_component = component;
    t.is_event = event;
    t.defaults = &instance;
    schema::Builder<T> b(t, instance);
    fn(b);
    return t;
}

struct TypeRegistration {
    TypeRegistration(std::string_view module, schema::Type t, bool is_enum = false) { declared_types().push_back(DeclaredType{module, std::move(t), is_enum}); }
};

class Commands {
public:
    explicit Commands(JageCommands* c) noexcept : c_(c) {}
    template <typename... Ts> Entity create() {
        const TypeId t[] = {type_id<Ts>()..., 0};
        return Entity{api().cmd_create(c_, t, sizeof...(Ts))};
    }
    void destroy(Entity e) { api().cmd_destroy(c_, e.id); }
    template <typename T> void add(Entity e) { api().cmd_add(c_, e.id, type_id<T>()); }
    template <typename T> void remove(Entity e) { api().cmd_remove(c_, e.id, type_id<T>()); }
    template <typename T> void set(Entity e, const T& v) { api().cmd_set(c_, e.id, type_id<T>(), &v, sizeof(T)); }
    void set_enabled(Entity e, bool on) { api().cmd_set_enabled(c_, e.id, on ? 1 : 0); }
private:
    JageCommands* c_;
};

class Chunk {
public:
    explicit Chunk(JageChunk* c) noexcept : c_(c), count_(api().chunk_count(c)) {}
    [[nodiscard]] std::uint32_t count() const { return count_; }
    [[nodiscard]] std::span<const Entity> entities() const { return {reinterpret_cast<const Entity*>(api().chunk_entities(c_)), count()}; }
    template <typename T> [[nodiscard]] std::span<T> get() {
        auto* p = static_cast<T*>(api().chunk_column(c_, type_id<T>()));
        return {p, p != nullptr ? count_ : 0u};
    }
    template <typename T> [[nodiscard]] std::span<const T> read() const {
        const auto* p = static_cast<const T*>(api().chunk_column_read(c_, type_id<T>()));
        return {p, p != nullptr ? count_ : 0u};
    }
    template <typename T> [[nodiscard]] bool has() const { return api().chunk_column_read(c_, type_id<T>()) != nullptr; }
    [[nodiscard]] bool enabled(std::uint32_t row) const { return api().chunk_enabled(c_, row) != 0; }
private:
    JageChunk* c_;
    std::uint32_t count_;
};

class Query {
public:
    Query(JageWorld* w, std::vector<TypeId> all, std::vector<TypeId> none, std::vector<TypeId> any) : all_(std::move(all)), none_(std::move(none)), any_(std::move(any)) {
        const JageQueryDesc d{all_.data(), none_.data(), any_.data(), static_cast<std::uint32_t>(all_.size()), static_cast<std::uint32_t>(none_.size()),
                              static_cast<std::uint32_t>(any_.size()), 0};
        q_ = api().query_create(w, &d);
    }
    ~Query() { if (q_ != nullptr) api().query_destroy(q_); }
    Query(const Query&) = delete;
    Query& operator=(const Query&) = delete;
    Query(Query&& o) noexcept : q_(std::exchange(o.q_, nullptr)) {}
    [[nodiscard]] std::uint64_t entity_count() const { return api().query_entity_count(q_); }
    template <typename Fn> void each_chunk(Fn&& fn) {
        const std::uint32_t n = api().query_chunk_count(q_);
        for (std::uint32_t i = 0; i < n; ++i) {
            Chunk c(api().query_chunk(q_, i));
            fn(c);
        }
    }
private:
    JageQuery* q_ = nullptr;
    std::vector<TypeId> all_, none_, any_;
};

class World {
public:
    explicit World(JageWorld* w) noexcept : w_(w) {}
    [[nodiscard]] JageWorld* handle() const noexcept { return w_; }
    template <typename... Ts> Entity create() {
        const TypeId t[] = {type_id<Ts>()..., 0};
        return Entity{api().entity_create(w_, t, sizeof...(Ts))};
    }
    void destroy(Entity e) { api().entity_destroy(w_, e.id); }
    void destroy_subtree(Entity e) { api().entity_destroy_subtree(w_, e.id); }
    [[nodiscard]] bool alive(Entity e) const { return api().entity_alive(w_, e.id) != 0; }
    Entity instantiate(Entity prefab) { return Entity{api().entity_instantiate(w_, prefab.id)}; }
    template <typename T> [[nodiscard]] T* get(Entity e) { return static_cast<T*>(api().component_get(w_, e.id, type_id<T>())); }
    template <typename T> [[nodiscard]] const T* read(Entity e) const { return static_cast<const T*>(api().component_read(w_, e.id, type_id<T>())); }
    template <typename T> [[nodiscard]] bool has(Entity e) const { return api().component_has(w_, e.id, type_id<T>()) != 0; }
    template <typename T> void add(Entity e) { api().component_add(w_, e.id, type_id<T>()); }
    template <typename T> void remove(Entity e) { api().component_remove(w_, e.id, type_id<T>()); }
    template <typename T> void set(Entity e, const T& v) { (void)api().component_set(w_, e.id, type_id<T>(), &v, sizeof(T)); }
    template <typename T> [[nodiscard]] Entity singleton() const { return Entity{api().singleton(w_, type_id<T>())}; }
    void set_enabled(Entity e, bool on) { api().entity_set_enabled(w_, e.id, on ? 1 : 0); }
    [[nodiscard]] bool enabled(Entity e) const { return api().entity_enabled(w_, e.id) != 0; }
    bool set_parent(Entity child, Entity parent) { return api().hierarchy_set_parent(w_, child.id, parent.id) != 0; }
    [[nodiscard]] Entity parent(Entity e) const { return Entity{api().hierarchy_parent(w_, e.id)}; }
    [[nodiscard]] std::span<const Entity> children(Entity e) const {
        const std::uint64_t* p = nullptr;
        const std::uint32_t n = api().hierarchy_children(w_, e.id, &p);
        return {reinterpret_cast<const Entity*>(p), n};
    }
    [[nodiscard]] std::uint64_t entity_count() const { return api().world_entity_count(w_); }
    [[nodiscard]] std::uint64_t hash() const { return api().world_hash(w_); }
    [[nodiscard]] Commands commands() { return Commands(api().world_commands(w_)); }
    void playback() { api().world_playback(w_); }
    template <typename... All> [[nodiscard]] Query query() { return Query(w_, {type_id<All>()...}, {}, {}); }
    template <typename... All> [[nodiscard]] Query query_without(std::vector<TypeId> none) { return Query(w_, {type_id<All>()...}, std::move(none), {}); }
private:
    JageWorld* w_;
};

struct Context {
    World world;
    const JageTick& tick;
    [[nodiscard]] float dt() const noexcept { return static_cast<float>(tick.dt); }
    [[nodiscard]] Commands commands() { return world.commands(); }
};

class SystemBuilder {
public:
    SystemBuilder& name(const char* n) JAGE_LIFETIMEBOUND { name_ = n; return *this; }
    SystemBuilder& group(std::uint32_t g) JAGE_LIFETIMEBOUND { group_ = g; return *this; }
    SystemBuilder& hz(std::uint32_t h) JAGE_LIFETIMEBOUND { hz_ = h; return *this; }
    SystemBuilder& phase(std::uint32_t p) JAGE_LIFETIMEBOUND { phase_ = p; return *this; }
    SystemBuilder& order(std::int32_t o) JAGE_LIFETIMEBOUND { order_ = o; return *this; }
    SystemBuilder& doc(const char* d) JAGE_LIFETIMEBOUND { doc_ = d; return *this; }
    template <typename T> SystemBuilder& read() JAGE_LIFETIMEBOUND { all_.push_back(type_id<T>()); reads_.push_back(type_id<T>()); return *this; }
    template <typename T> SystemBuilder& write() JAGE_LIFETIMEBOUND { all_.push_back(type_id<T>()); writes_.push_back(type_id<T>()); return *this; }
    template <typename T> SystemBuilder& with() JAGE_LIFETIMEBOUND { all_.push_back(type_id<T>()); return *this; }
    template <typename T> SystemBuilder& without() JAGE_LIFETIMEBOUND { none_.push_back(type_id<T>()); return *this; }
    template <typename T> SystemBuilder& reads_elsewhere() JAGE_LIFETIMEBOUND { reads_.push_back(type_id<T>()); return *this; }
    template <typename T> SystemBuilder& writes_elsewhere() JAGE_LIFETIMEBOUND { writes_.push_back(type_id<T>()); return *this; }
private:
    friend class Module;
    const char* name_ = "system";
    const char* doc_ = nullptr;
    std::uint32_t group_ = JAGE_GROUP_SIMULATION, hz_ = 0, phase_ = 0;
    std::int32_t order_ = 0;
    std::vector<TypeId> all_, none_, reads_, writes_;
};

inline void log(std::int32_t severity, std::string_view text) { api().diag_emit(severity, "gameplay", text.data(), static_cast<std::uint32_t>(text.size())); }

// A variable as the process holds it now; a module's own C runtime may hold the copy it took at load (manual 22, "C++ gameplay modules").
inline std::optional<std::string> process_env(std::string_view name) {
    const std::string n(name);
#if defined(_WIN32)
    char small[256];
    const unsigned long got = ::GetEnvironmentVariableA(n.c_str(), small, static_cast<unsigned long>(sizeof small));
    if (got == 0) return std::nullopt;
    if (got < sizeof small) return std::string(small, got);
    std::string big(got, '\0');
    const unsigned long again = ::GetEnvironmentVariableA(n.c_str(), big.data(), got);
    if (again == 0 || again >= got) return std::nullopt;
    big.resize(again);
    return big;
#else
    const char* v = std::getenv(n.c_str());
    return v == nullptr ? std::nullopt : std::optional<std::string>(v);
#endif
}

// A native library of the game by name through the engine's loading, kept until the process ends (manual 22, "Native libraries").
class NativeLibrary {
public:
    explicit NativeLibrary(std::string_view name) {
        char why[512] = {};
        handle_ = api().native_library_open(name.data(), static_cast<std::uint32_t>(name.size()), why, sizeof why);
        if (handle_ == 0) error_.assign(why, static_cast<std::size_t>(std::find(why, why + sizeof why, '\0') - why));
    }
    [[nodiscard]] bool loaded() const noexcept { return handle_ != 0; }
    [[nodiscard]] const std::string& error() const noexcept JAGE_LIFETIMEBOUND { return error_; }
    template <typename Fn> [[nodiscard]] Fn symbol(std::string_view name) const {
        return handle_ == 0 ? nullptr : reinterpret_cast<Fn>(api().native_library_symbol(handle_, name.data(), static_cast<std::uint32_t>(name.size())));
    }

private:
    std::uint64_t handle_ = 0;
    std::string error_;
};

template <typename Fn>
void parallel_for(const char* name, std::uint64_t count, std::uint64_t batch, Fn&& fn) {
    api().jobs_parallel_for(name, count, batch, [](void* user, std::uint64_t b, std::uint64_t e) { (*static_cast<std::remove_reference_t<Fn>*>(user))(b, e); }, &fn);
}

class Module {
public:
    Module(JageSim* sim, bool reload) noexcept : sim_(sim), reload_(reload) {}
    [[nodiscard]] World world() const { return World(api().sim_world(sim_)); }
    [[nodiscard]] bool reload() const noexcept { return reload_; }
    [[nodiscard]] JageSim* sim() const noexcept { return sim_; }
    template <typename S> std::uint32_t system() {
        SystemBuilder b;
        S::declare(b);
        auto holder = std::make_unique<S>();
        S* self = holder.get();
        systems().push_back(std::shared_ptr<void>(holder.release(), [](void* p) { delete static_cast<S*>(p); }));
        const JageQueryDesc q{b.all_.data(), b.none_.data(), nullptr, static_cast<std::uint32_t>(b.all_.size()), static_cast<std::uint32_t>(b.none_.size()), 0, 0};
        JageSystemDesc d{};
        d.name = b.name_;
        d.group = b.group_;
        d.hz = b.hz_;
        d.phase = b.phase_;
        d.order = b.order_;
        d.writes = b.writes_.data();
        d.write_count = static_cast<std::uint32_t>(b.writes_.size());
        d.reads = b.reads_.data();
        d.read_count = static_cast<std::uint32_t>(b.reads_.size());
        d.user = self;
        if constexpr (requires(S& s, Context& c, Chunk& k) { s.each(c, k); }) {
            d.query = &q;
            d.each = [](JageWorld* w, JageChunk* c, const JageTick* t, void* u) {
                Context ctx{World(w), *t};
                Chunk chunk(c);
                static_cast<S*>(u)->each(ctx, chunk);
            };
        } else {
            d.main = [](JageWorld* w, const JageTick* t, void* u) {
                Context ctx{World(w), *t};
                static_cast<S*>(u)->run(ctx);
            };
        }
        const std::uint32_t id = api().sim_add_system(sim_, &d);
        if (id != 0xFFFFFFFFu) (void)api().system_declare(sim_, &d, b.doc_);  // the registry lists it until the system or the module goes
        return id;
    }
    static std::vector<std::shared_ptr<void>>& systems() {
        static std::vector<std::shared_ptr<void>> v;
        return v;
    }
private:
    JageSim* sim_;
    bool reload_;
};

inline std::int32_t enter(const JageApi* table, JageSim* sim, std::uint32_t flags, std::string_view module, void (*body)(Module&)) {
    if (table == nullptr || table->version != JAGE_ABI_VERSION || table->size != sizeof(JageApi) || table->layout != scripting::kAbiLayout) return 0;
    g_api = table;
    std::vector<JageFieldDesc> fields;
    std::vector<JageEnumEntry> entries;
    std::deque<std::string> texts;
    std::vector<const DeclaredType*> mine;
    for (const DeclaredType& d : declared_types())
        if (d.module == module) mine.push_back(&d);
    std::size_t nfields = 0, nentries = 0;
    for (const DeclaredType* d : mine) { nfields += d->type.fields.size(); nentries += d->type.enum_entries.size(); }
    fields.reserve(nfields);
    entries.reserve(nentries);
    auto c_str = [&texts](std::string_view s) { texts.emplace_back(s); return texts.back().c_str(); };
    std::vector<JageTypeDesc> descs;
    const char* module_name = c_str(module);
    for (const DeclaredType* d : mine) {
        const schema::Type& t = d->type;
        JageTypeDesc td{};
        td.name = c_str(t.name);
        td.module = module_name;
        td.version = t.version;
        if (d->is_enum) {
            td.flags = JAGE_TYPE_ENUM;
            td.entries = entries.data() + entries.size();
            for (const schema::EnumEntry& e : t.enum_entries) entries.push_back(JageEnumEntry{c_str(e.name), e.value});
            td.entry_count = static_cast<std::uint32_t>(t.enum_entries.size());
        } else {
            td.size = t.size;
            td.align = t.align;
            td.flags = (t.is_component ? JAGE_TYPE_COMPONENT : 0u) | (t.is_event ? JAGE_TYPE_EVENT : 0u) | (t.not_saved ? JAGE_TYPE_NOT_SAVED : 0u) | (t.admission ? JAGE_TYPE_ADMISSION : 0u) |
                       (t.enableable ? JAGE_TYPE_ENABLEABLE : 0u) | (t.carry_on_handover ? JAGE_TYPE_CARRY_ON_HANDOVER : 0u) |
                       (t.is_telemetry ? JAGE_TYPE_TELEMETRY : 0u) | (t.is_telemetry && t.telemetry_category == schema::TelemetryCategory::Crash ? JAGE_TYPE_TELEMETRY_CRASH : 0u);
            td.doc = t.doc.empty() ? nullptr : c_str(t.doc);
            td.inspector = t.inspector.empty() ? nullptr : c_str(t.inspector);
            td.route = static_cast<std::uint32_t>(t.route);
            td.defaults = t.defaults;
            td.fields = fields.data() + fields.size();
            for (const schema::Field& f : t.fields) {
                JageFieldDesc fd{};
                fd.name = c_str(f.name);
                fd.doc = f.doc.empty() ? nullptr : c_str(f.doc);
                fd.kind = static_cast<std::uint32_t>(f.kind);
                fd.offset = f.offset;
                fd.size = f.size;
                fd.count = f.count;
                fd.type = f.type;
                fd.element = static_cast<std::uint32_t>(f.element);
                fd.element_size = f.element_size;
                fd.flags = (f.has_min ? JAGE_FIELD_HAS_MIN : 0u) | (f.has_max ? JAGE_FIELD_HAS_MAX : 0u) | (f.replicated ? JAGE_FIELD_REPLICATED : 0u) |
                           (f.predicted ? JAGE_FIELD_PREDICTED : 0u) | (f.hidden ? JAGE_FIELD_HIDDEN : 0u) | (f.read_only ? JAGE_FIELD_READ_ONLY : 0u) |
                           (f.not_sent ? JAGE_FIELD_NOT_SENT : 0u) | (f.not_saved ? JAGE_FIELD_NOT_SAVED : 0u);
                fd.min = f.min;
                fd.max = f.max;
                fd.quant_bits = f.quant.bits;
                fd.quant_min = f.quant.min;
                fd.quant_max = f.quant.max;
                fd.period = f.period;
                fd.inspector = f.inspector.empty() ? nullptr : c_str(f.inspector);
                fields.push_back(fd);
            }
            td.field_count = static_cast<std::uint32_t>(t.fields.size());
        }
        descs.push_back(td);
    }
    if (!descs.empty() && table->type_register(descs.data(), static_cast<std::uint32_t>(descs.size())) == 0) return 0;
    Module m(sim, (flags & JAGE_ENTRY_RELOAD) != 0);
    body(m);
    return 1;
}

inline void leave() { Module::systems().clear(); }

}  // namespace jage::gameplay

#define JAGE_GAMEPLAY_CONCAT2(a, b) a##b
#define JAGE_GAMEPLAY_CONCAT(a, b) JAGE_GAMEPLAY_CONCAT2(a, b)
// JAGE_GAMEPLAY_COMPONENT(Position, "Position", 1) { JAGE_FIELD(value); } after `struct Position { ... };`
#define JAGE_GAMEPLAY_TYPE_EX(T, Name, version, component, event)                                                         \
    template <> struct jage::schema::StructTraits<T> { static constexpr std::string_view name = Name; };                    \
    static void JAGE_GAMEPLAY_CONCAT(jage_gameplay_describe_, __LINE__)(::jage::schema::Builder<T>& b);                     \
    static const ::jage::gameplay::TypeRegistration JAGE_GAMEPLAY_CONCAT(jage_gameplay_reg_, __LINE__){                    \
        JAGE_GAMEPLAY_MODULE_NAME, ::jage::gameplay::describe<T>(Name, version, component, &JAGE_GAMEPLAY_CONCAT(jage_gameplay_describe_, __LINE__), event)}; \
    static void JAGE_GAMEPLAY_CONCAT(jage_gameplay_describe_, __LINE__)([[maybe_unused]] ::jage::schema::Builder<T>& b)
#define JAGE_GAMEPLAY_TYPE(T, Name, version, component) JAGE_GAMEPLAY_TYPE_EX(T, Name, version, component, false)
#define JAGE_GAMEPLAY_COMPONENT(T, Name, version) JAGE_GAMEPLAY_TYPE(T, Name, version, true)
#define JAGE_GAMEPLAY_STRUCT(T, Name, version) JAGE_GAMEPLAY_TYPE(T, Name, version, false)
// JAGE_GAMEPLAY_EVENT(Hit, "Hit", 1) { b.route(jage::schema::EventRoute::ServerToClients); JAGE_FIELD(damage); }
#define JAGE_GAMEPLAY_EVENT(T, Name, version) JAGE_GAMEPLAY_TYPE_EX(T, Name, version, false, true)
// JAGE_GAMEPLAY_ENUM(Team, "Team", {"Red", 0}, {"Blue", 1})
#define JAGE_GAMEPLAY_ENUM(E, Name, ...)                                                                                     \
    template <> struct jage::schema::EnumTraits<E> {                                                                         \
        static constexpr std::string_view name = Name;                                                                       \
        static inline const ::jage::schema::EnumEntry entries[] = {__VA_ARGS__};                                            \
    };                                                                                                                       \
    static const ::jage::gameplay::TypeRegistration JAGE_GAMEPLAY_CONCAT(jage_gameplay_enum_, __LINE__){                    \
        JAGE_GAMEPLAY_MODULE_NAME, [] { ::jage::schema::Type t; t.name = Name; t.hash = ::jage::core::fnv1a64(Name);       \
            t.enum_entries.assign(std::begin(::jage::schema::EnumTraits<E>::entries), std::end(::jage::schema::EnumTraits<E>::entries)); return t; }(), true}

// The module's entry: `jage_module_entry` in a shared library, `jage_module_entry_<name>` when linked statically.
#if defined(JAGE_GAMEPLAY_STATIC_ENTRY)
#define JAGE_GAMEPLAY_ENTRY_NAME(name) JAGE_GAMEPLAY_STATIC_ENTRY
#define JAGE_GAMEPLAY_EXIT_NAME(name) JAGE_GAMEPLAY_STATIC_EXIT
#elif defined(JAGE_GAMEPLAY_STATIC)
#define JAGE_GAMEPLAY_ENTRY_NAME(name) JAGE_GAMEPLAY_CONCAT(jage_module_entry_, name)
#define JAGE_GAMEPLAY_EXIT_NAME(name) JAGE_GAMEPLAY_CONCAT(jage_module_exit_, name)
#else
#define JAGE_GAMEPLAY_ENTRY_NAME(name) jage_module_entry
#define JAGE_GAMEPLAY_EXIT_NAME(name) jage_module_exit
#endif
// The layout marker: exported from a shared module so every linker keeps it; a statically linked module has no file of its own to scan.
#if defined(JAGE_GAMEPLAY_STATIC_ENTRY) || defined(JAGE_GAMEPLAY_STATIC)
#define JAGE_GAMEPLAY_LAYOUT_MARKER(name) \
    [[maybe_unused]] static constexpr ::jage::scripting::AbiLayoutMarker JAGE_GAMEPLAY_CONCAT(jage_module_abi_layout_, name) = ::jage::scripting::abi_layout_marker();
#else
#define JAGE_GAMEPLAY_LAYOUT_MARKER(name)                                                              \
    extern "C" JAGE_ABI_EXPORT const ::jage::scripting::AbiLayoutMarker jage_module_abi_layout;      \
    constinit const ::jage::scripting::AbiLayoutMarker jage_module_abi_layout = ::jage::scripting::abi_layout_marker();
#endif
#if defined(JAGE_DEVELOPMENT)
#define JAGE_GAMEPLAY_BUILD_MARKER() \
    static const char* volatile build_marker = "JAGE-DEVELOPMENT-MODULE:" JAGE_GAMEPLAY_MODULE_NAME ";"; \
    (void)build_marker;
#else
#define JAGE_GAMEPLAY_BUILD_MARKER()
#endif
#define JAGE_GAMEPLAY_MODULE(name)                                                                                           \
    JAGE_GAMEPLAY_LAYOUT_MARKER(name)                                                                                    \
    static void jage_gameplay_body(::jage::gameplay::Module& game);                                                      \
    extern "C" JAGE_ABI_EXPORT std::int32_t JAGE_GAMEPLAY_ENTRY_NAME(name)(const JageApi* api, JageSim* sim, std::uint32_t flags) { \
        JAGE_GAMEPLAY_BUILD_MARKER()                                                                                         \
        return ::jage::gameplay::enter(api, sim, flags, JAGE_GAMEPLAY_MODULE_NAME, &jage_gameplay_body);                    \
    }                                                                                                                        \
    extern "C" JAGE_ABI_EXPORT void JAGE_GAMEPLAY_EXIT_NAME(name)() { ::jage::gameplay::leave(); }                         \
    static void jage_gameplay_body([[maybe_unused]] ::jage::gameplay::Module& game)

JAGE_FP_STRICT_END
