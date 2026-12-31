// World snapshots: capture, restore, copy-on-write forks, container format and schema migration.
#include "jage/ecs/snapshot.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "chunk_serial.hpp"
#include "command_order.hpp"
#include "stored_fields.hpp"
#include "text_fields.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"

namespace jage::ecs {
namespace {

using detail::collect_strings;
using detail::has_strings;

WorldCommandExtension g_world_extension = nullptr;

constexpr char kMagic[8] = {'J', 'A', 'G', 'E', 'S', 'N', 'A', 'P'};
constexpr unsigned kMaxDepth = 32;                 // nesting of struct fields and buffer elements a snapshot may describe
constexpr std::uint32_t kImage = 1;                // chunk flag: a 16 KiB image of the chunk's columns follows
constexpr std::uint32_t kBits = 2;                 // chunk flag (section version 2): the enable bits of enableable columns follow the entity bits
constexpr std::uint32_t kMaxColumns = 4096;
constexpr std::uint8_t kMaxKind = static_cast<std::uint8_t>(schema::Kind::LocalizedAsset);  // the last kind
// CommandBuffer's operations and its "no scope" value (checked against the class in SnapshotIo)
constexpr std::uint8_t kOpCreate = 0, kOpAdd = 2, kOpRemove = 3, kOpSet = 4, kOpEnableComponent = 7, kMaxOp = 7;
constexpr std::uint32_t kNoScope = 0xFFFFFFFFu;


struct Out {
    std::vector<std::uint8_t>& b;
    template <typename T> void put(const T& v) { const auto* p = reinterpret_cast<const std::uint8_t*>(&v); b.insert(b.end(), p, p + sizeof(T)); }
    void bytes(const void* p, std::size_t n) { if (n != 0) { const auto* s = static_cast<const std::uint8_t*>(p); b.insert(b.end(), s, s + n); } }
    void text(std::string_view s) { put(static_cast<std::uint32_t>(s.size())); bytes(s.data(), s.size()); }
    void align16() { b.resize((b.size() + 15) & ~std::size_t{15}, 0); }
    void var(std::uint64_t v) {  // unsigned LEB128
        while (v >= 0x80) { b.push_back(static_cast<std::uint8_t>(v | 0x80)); v >>= 7; }
        b.push_back(static_cast<std::uint8_t>(v));
    }
};

struct In {
    std::span<const std::uint8_t> b;
    std::size_t pos = 0;
    bool ok = true;
    bool need(std::size_t n) {
        if (!ok) return false;
        if (n > b.size() - pos) { ok = false; return false; }
        return true;
    }
    template <typename T> T get() {
        T v{};
        if (!need(sizeof(T))) return v;
        std::memcpy(&v, b.data() + pos, sizeof(T));
        pos += sizeof(T);
        return v;
    }
    const std::uint8_t* take(std::size_t n) {
        if (!need(n)) return nullptr;
        const std::uint8_t* p = b.data() + pos;
        pos += n;
        return p;
    }
    bool text(std::string& out) {
        const auto n = get<std::uint32_t>();
        const std::uint8_t* p = take(n);
        if (p == nullptr) return false;
        out.assign(reinterpret_cast<const char*>(p), n);
        return true;
    }
    void align16() {
        const std::size_t a = (pos + 15) & ~std::size_t{15};
        if (a > b.size()) { ok = false; return; }
        pos = a;
    }
    // unsigned LEB128 of at most 10 bytes whose value fits 64 bits; `limit` bounds the value
    std::uint64_t var(std::uint64_t limit = ~std::uint64_t{0}) {
        std::uint64_t v = 0;
        for (unsigned shift = 0; shift < 64; shift += 7) {
            const auto byte = get<std::uint8_t>();
            if (!ok) return 0;
            if (shift == 63 && byte > 1) break;
            v |= static_cast<std::uint64_t>(byte & 0x7F) << shift;
            if ((byte & 0x80) == 0) {
                if (v > limit) break;
                return v;
            }
        }
        ok = false;
        return 0;
    }
    std::size_t left() const noexcept { return b.size() - pos; }
};


// Padding byte ranges no field covers; `known` is false when a nested type is unregistered.
struct Gaps {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges;  // (offset, size)
    bool known = true;
};

void covered(const schema::Type& t, std::uint32_t base, std::vector<std::uint8_t>& mask, bool& known, unsigned depth) {
    if (depth > kMaxDepth) { known = false; return; }
    for (const schema::Field& f : t.fields) {
        if (f.kind == schema::Kind::Struct) {
            const schema::Type* nested = schema::find_type(f.type);
            if (nested == nullptr) { known = false; return; }
            for (std::uint32_t i = 0; i < f.count; ++i) covered(*nested, base + f.offset + i * f.size, mask, known, depth + 1);
        } else {
            const std::size_t end = std::min<std::size_t>(mask.size(), static_cast<std::size_t>(base) + f.offset + static_cast<std::size_t>(f.size) * f.count);
            for (std::size_t k = base + f.offset; k < end; ++k) mask[k] = 1;
        }
    }
}

const Gaps& gaps_of(const schema::Type& t, std::map<std::uint64_t, Gaps>& cache) {
    if (const auto it = cache.find(t.hash); it != cache.end()) return it->second;
    Gaps g;
    std::vector<std::uint8_t> mask(t.size, 0);
    covered(t, 0, mask, g.known, 0);
    if (g.known)
        for (std::uint32_t k = 0; k < t.size;) {
            if (mask[k] != 0) { ++k; continue; }
            std::uint32_t e = k;
            while (e < t.size && mask[e] == 0) ++e;
            g.ranges.emplace_back(k, e - k);
            k = e;
        }
    return cache.emplace(t.hash, std::move(g)).first->second;
}

void zero_gaps(const Gaps& g, std::uint8_t* row) {
    for (const auto& [off, n] : g.ranges) std::memset(row + off, 0, n);
}

// Packed value: fields in schema order without padding, a buffer as u64 length plus elements.
void encode_packed(const schema::Type& t, const std::uint8_t* p, Out& o) {
    for (const schema::Field& f : t.fields) {
        const std::uint8_t* fp = p + f.offset;
        if (f.kind == schema::Kind::Buffer) {
            const std::size_t n = f.buffer_size(fp);
            o.put(static_cast<std::uint64_t>(n));
            if (n == 0) continue;
            const auto* data = static_cast<const std::uint8_t*>(f.buffer_data(const_cast<std::uint8_t*>(fp)));
            const schema::Type* nested = f.element == schema::Kind::Struct ? schema::find_type(f.type) : nullptr;
            if (nested != nullptr) for (std::size_t i = 0; i < n; ++i) encode_packed(*nested, data + i * f.element_size, o);
            else o.bytes(data, n * f.element_size);
        } else if (f.kind == schema::Kind::Struct) {
            const schema::Type* nested = schema::find_type(f.type);
            for (std::uint32_t i = 0; i < f.count; ++i) {
                if (nested != nullptr) encode_packed(*nested, fp + static_cast<std::size_t>(i) * f.size, o);
                else o.bytes(fp + static_cast<std::size_t>(i) * f.size, f.size);
            }
        } else {
            o.bytes(fp, static_cast<std::size_t>(f.size) * f.count);
        }
    }
}

// Reads a packed value into the constructed instance `p` of `t`; bytes were checked beforehand.
void decode_packed(const schema::Type& t, In& in, std::uint8_t* p) {
    for (const schema::Field& f : t.fields) {
        std::uint8_t* fp = p + f.offset;
        if (f.kind == schema::Kind::Buffer) {
            const auto n = static_cast<std::size_t>(in.get<std::uint64_t>());
            f.buffer_resize(fp, n);
            if (n == 0) continue;
            auto* data = static_cast<std::uint8_t*>(f.buffer_data(fp));
            const schema::Type* nested = f.element == schema::Kind::Struct ? schema::find_type(f.type) : nullptr;
            if (nested != nullptr) for (std::size_t i = 0; i < n; ++i) decode_packed(*nested, in, data + i * f.element_size);
            else if (const std::uint8_t* src = in.take(n * f.element_size)) std::memcpy(data, src, n * f.element_size);
        } else if (f.kind == schema::Kind::Struct) {
            const schema::Type* nested = schema::find_type(f.type);
            for (std::uint32_t i = 0; i < f.count; ++i) {
                std::uint8_t* e = fp + static_cast<std::size_t>(i) * f.size;
                if (nested != nullptr) decode_packed(*nested, in, e);
                else if (const std::uint8_t* src = in.take(f.size)) std::memcpy(e, src, f.size);
            }
        } else if (const std::uint8_t* src = in.take(static_cast<std::size_t>(f.size) * f.count)) {
            std::memcpy(fp, src, static_cast<std::size_t>(f.size) * f.count);
        }
    }
}

struct TypeList {
    std::vector<const schema::Type*> types;
    std::map<std::uint64_t, std::uint32_t> index;
    void add(const schema::Type* t) {
        if (t == nullptr || index.contains(t->hash)) return;
        index.emplace(t->hash, static_cast<std::uint32_t>(types.size()));
        types.push_back(t);
        for (const schema::Field& f : t->fields)
            if (f.kind == schema::Kind::Struct || (f.kind == schema::Kind::Buffer && f.element == schema::Kind::Struct)) add(schema::find_type(f.type));
    }
    void add(TypeId id) { add(schema::find_type(id)); }
};

void write_type(const schema::Type& t, Out& o) {
    o.put(t.hash);
    o.put(t.version);
    o.put(t.size);
    o.put(static_cast<std::uint32_t>(t.trivial ? 1 : 0));
    o.text(t.name);
    o.put(static_cast<std::uint32_t>(t.fields.size()));
    for (const schema::Field& f : t.fields) {
        o.text(f.name);
        o.put(static_cast<std::uint8_t>(f.kind));
        o.put(static_cast<std::uint8_t>(f.element));
        o.put(std::uint16_t{0});
        o.put(f.offset);
        o.put(f.size);
        o.put(f.count);
        o.put(f.element_size);
        o.put(f.type);
    }
}

struct StoredField {
    std::string name;
    schema::Kind kind{}, element{};
    std::uint32_t offset = 0, size = 0, count = 1, element_size = 0;
    std::uint64_t type = 0;
};
struct StoredType {
    std::uint64_t hash = 0;
    std::uint32_t version = 0, size = 0;
    bool trivial = true;
    std::string name;
    std::vector<StoredField> fields;
    const schema::Type* live = nullptr;
    bool same = false;   // version, size, triviality and fields equal the registry's
    bool exact = false;  // same, and so is every nested type: the bytes restore as they are
    std::size_t min_packed = 0;
};

bool same_layout(const StoredType& s, const schema::Type& t) {
    if (s.version != t.version || s.size != t.size || s.trivial != t.trivial || s.fields.size() != t.fields.size()) return false;
    for (std::size_t i = 0; i < s.fields.size(); ++i) {
        const StoredField& a = s.fields[i];
        const schema::Field& b = t.fields[i];
        if (a.name != b.name || a.kind != b.kind || a.offset != b.offset || a.size != b.size || a.count != b.count || a.type != b.type) return false;
        if (a.kind == schema::Kind::Buffer && (a.element != b.element || a.element_size != b.element_size)) return false;
    }
    return true;
}

struct ParsedChunk {
    std::uint32_t count = 0, enabled_version = 0;
    std::vector<std::uint32_t> versions;
    std::vector<std::uint64_t> enabled;
    std::vector<std::pair<std::uint32_t, std::vector<std::uint64_t>>> bits;  // per enableable column: its index and words
    std::vector<Entity> entities;
    std::size_t image = 0;                 // offset of the chunk image in the section, 0: none
    std::vector<std::size_t> cells;        // non-trivial archetypes: offset of each packed cell (row-major)
};
struct ParsedArchetype {
    std::vector<std::uint32_t> type_index;  // into the type table, per column
    std::vector<TypeId> types;
    std::vector<SharedValue> shared;
    std::vector<std::uint32_t> offsets;
    std::uint32_t capacity = 0;
    bool trivial = true;                    // the chunks hold images; otherwise packed cells
    bool migrate = false;
    std::vector<ParsedChunk> chunks;
};
struct ParsedRecord {
    std::uint8_t op = 0;
    bool flag = false;
    std::uint32_t data_offset = 0, data_size = 0;
    Entity e;
    TypeId type = 0;
    std::uint64_t shared = 0;
};
struct ParsedBuffer {
    std::uint32_t slot = 0, loose_scope = 0;
    bool open = false;
    std::vector<CommandKey> keys;
    std::vector<std::uint32_t> seg_scope, seg_first;
    std::vector<std::uint32_t> scopes;
    std::vector<ParsedRecord> records;
    std::size_t data = 0, data_size = 0;    // offset and size in the section
    std::vector<std::pair<TypeId, std::size_t>> owned;  // type and offset of its packed value
};
struct ParsedWorld {
    std::uint32_t tick = 1, epoch = 0;
    std::uint64_t alive = 0;
    std::vector<StoredType> types;
    std::vector<std::pair<std::uint64_t, std::string>> strings;
    std::vector<std::uint32_t> generations, free;
    std::vector<ParsedArchetype> archetypes;
    std::vector<ParsedBuffer> buffers;
};

struct Parser {
    In in;
    std::string& error;
    ParsedWorld& w;
    std::map<std::uint64_t, std::uint32_t> type_index;
    std::uint32_t version = kWorldSectionVersion;

    bool fail(std::string why) {
        if (error.empty()) error = "snapshot: " + std::move(why);
        in.ok = false;
        return false;
    }
    bool truncated() { return fail("the world section is truncated"); }

    const StoredType* stored(std::uint64_t hash) const {
        const auto it = type_index.find(hash);
        return it == type_index.end() ? nullptr : &w.types[it->second];
    }

    // walks a packed value of a stored type, checking every length against the bytes left
    bool skip_packed(const StoredType& t, unsigned depth) {
        if (depth > kMaxDepth) return fail("type " + t.name + " nests deeper than 32 levels");
        for (const StoredField& f : t.fields) {
            if (f.kind == schema::Kind::Buffer) {
                const auto n = in.get<std::uint64_t>();
                if (!in.ok) return truncated();
                if (f.element == schema::Kind::Struct) {
                    const StoredType* nested = stored(f.type);
                    if (nested == nullptr) return fail("type " + t.name + " names a struct the snapshot does not describe");
                    // zero-size elements are bounded by the bytes left
                    if (n > in.b.size() - in.pos && (nested->min_packed == 0 || n > (in.b.size() - in.pos) / nested->min_packed)) return truncated();
                    for (std::uint64_t i = 0; i < n; ++i) if (!skip_packed(*nested, depth + 1)) return false;
                } else {
                    if (f.element_size == 0 || n > (in.b.size() - in.pos) / f.element_size) return truncated();
                    in.pos += static_cast<std::size_t>(n) * f.element_size;
                }
            } else if (f.kind == schema::Kind::Struct) {
                const StoredType* nested = stored(f.type);
                for (std::uint32_t i = 0; i < f.count; ++i) {
                    if (nested != nullptr) { if (!skip_packed(*nested, depth + 1)) return false; }
                    else if (in.take(f.size) == nullptr) return truncated();
                }
            } else if (in.take(static_cast<std::size_t>(f.size) * f.count) == nullptr) {
                return truncated();
            }
        }
        return true;
    }

    bool parse_types() {
        const auto n = in.get<std::uint32_t>();
        if (!in.ok || n > in.b.size() / 24) return truncated();
        w.types.resize(n);
        for (std::uint32_t i = 0; i < n; ++i) {
            StoredType& t = w.types[i];
            t.hash = in.get<std::uint64_t>();
            t.version = in.get<std::uint32_t>();
            t.size = in.get<std::uint32_t>();
            t.trivial = in.get<std::uint32_t>() != 0;
            if (!in.text(t.name)) return truncated();
            const auto nf = in.get<std::uint32_t>();
            if (!in.ok || nf > (in.b.size() - in.pos) / 32) return truncated();
            t.fields.resize(nf);
            for (StoredField& f : t.fields) {
                if (!in.text(f.name)) return truncated();
                const auto kind = in.get<std::uint8_t>(), element = in.get<std::uint8_t>();
                (void)in.get<std::uint16_t>();
                f.offset = in.get<std::uint32_t>();
                f.size = in.get<std::uint32_t>();
                f.count = in.get<std::uint32_t>();
                f.element_size = in.get<std::uint32_t>();
                f.type = in.get<std::uint64_t>();
                if (!in.ok) return truncated();
                if (kind > kMaxKind || element > kMaxKind) return fail("type " + t.name + " has a field of an unknown kind");
                f.kind = static_cast<schema::Kind>(kind);
                f.element = static_cast<schema::Kind>(element);
                const std::uint64_t extent = static_cast<std::uint64_t>(f.offset) + static_cast<std::uint64_t>(f.size) * f.count;
                if (f.count == 0 || extent > t.size) return fail("type " + t.name + " has a field outside its size");
                if (f.kind == schema::Kind::Buffer && f.element_size == 0) return fail("type " + t.name + " has a buffer of zero-size elements");
                if (const std::string_view fault = detail::field_fault(f.kind, f.size, f.element, f.element_size); !fault.empty()) return fail("type " + t.name + " has " + std::string(fault) + " in its field " + f.name);
            }
            if (t.hash != core::fnv1a64(t.name)) return fail("type " + t.name + " carries a hash that is not its name's");
            if (!type_index.emplace(t.hash, i).second) return fail("type " + t.name + " is listed twice");
        }
        // nested structs: their stored size is the field's element size
        for (const StoredType& t : w.types)
            for (const StoredField& f : t.fields) {
                const bool nested_field = f.kind == schema::Kind::Struct;
                const bool nested_element = f.kind == schema::Kind::Buffer && f.element == schema::Kind::Struct;
                if (!nested_field && !nested_element) continue;
                const StoredType* nested = stored(f.type);
                if (nested != nullptr && nested->size != (nested_field ? f.size : f.element_size)) return fail("type " + t.name + " nests a struct of another size");
            }
        // registry match, then nested types; a layout change at one version is refused
        for (StoredType& t : w.types) {
            t.live = schema::find_type(t.hash);
            t.same = t.live != nullptr && same_layout(t, *t.live);
            if (t.live != nullptr && !t.same && t.version == t.live->version)
                return fail("type " + t.name + " has another layout than the registry at the same version " + std::to_string(t.version) + " (a layout change needs a new version and a migration)");
            t.exact = t.same;
            for (const StoredField& f : t.fields)
                if (f.kind == schema::Kind::Buffer) t.min_packed += 8;
                else if (f.kind != schema::Kind::Struct) t.min_packed += static_cast<std::size_t>(f.size) * f.count;
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (StoredType& t : w.types) {
                if (!t.exact) continue;
                for (const StoredField& f : t.fields) {
                    if (f.kind != schema::Kind::Struct && !(f.kind == schema::Kind::Buffer && f.element == schema::Kind::Struct)) continue;
                    const StoredType* nested = stored(f.type);
                    if (nested == nullptr || !nested->exact) { t.exact = false; changed = true; break; }
                }
            }
        }
        return true;
    }

    bool parse_strings() {
        const auto n = in.get<std::uint32_t>();
        if (!in.ok || n > (in.b.size() - in.pos) / 12) return truncated();
        w.strings.resize(n);
        std::uint64_t last = 0;
        for (std::uint32_t i = 0; i < n; ++i) {
            w.strings[i].first = in.get<std::uint64_t>();
            if (!in.text(w.strings[i].second)) return truncated();
            if (i != 0 && w.strings[i].first <= last) return fail("the string table is not sorted");
            last = w.strings[i].first;
            if (schema::intern(w.strings[i].second).hash != w.strings[i].first) return fail("a string of the string table does not hash to its id");
        }
        return true;
    }

    bool parse_entities(std::vector<std::uint8_t>& is_free) {
        const auto g = in.get<std::uint64_t>();
        if (!in.ok || g > (in.b.size() - in.pos) / 4 || g > 0xFFFFFFFFull) return truncated();
        w.generations.resize(static_cast<std::size_t>(g));
        if (g != 0) std::memcpy(w.generations.data(), in.take(static_cast<std::size_t>(g) * 4), static_cast<std::size_t>(g) * 4);
        for (const std::uint32_t gen : w.generations)
            if (gen >= CommandBuffer::kPlaceholder) return fail("a generation carries the placeholder bit");
        const auto f = in.get<std::uint64_t>();
        if (!in.ok || f > g || f > (in.b.size() - in.pos) / 4) return truncated();
        w.free.resize(static_cast<std::size_t>(f));
        if (f != 0) std::memcpy(w.free.data(), in.take(static_cast<std::size_t>(f) * 4), static_cast<std::size_t>(f) * 4);
        is_free.assign(static_cast<std::size_t>(g), 0);
        for (const std::uint32_t i : w.free) {
            if (i >= g) return fail("the free list names an index outside the entity table");
            if (is_free[i] != 0) return fail("the free list names an index twice");
            is_free[i] = 1;
        }
        return in.ok || truncated();
    }

    bool parse_archetypes(const std::vector<std::uint8_t>& is_free) {
        const auto n = in.get<std::uint32_t>();
        if (!in.ok || n > (in.b.size() - in.pos) / 12) return truncated();
        w.archetypes.resize(n);
        std::vector<std::uint8_t> seen(w.generations.size(), 0);
        std::set<std::vector<std::uint64_t>> keys;
        std::uint64_t live = 0;
        for (ParsedArchetype& a : w.archetypes) {
            const auto ncol = in.get<std::uint32_t>();
            if (!in.ok || ncol > kMaxColumns) return fail("an archetype has too many columns");
            std::vector<std::uint64_t> key;
            for (std::uint32_t k = 0; k < ncol; ++k) {
                const auto ti = in.get<std::uint32_t>();
                const auto off = in.get<std::uint32_t>();
                if (!in.ok) return truncated();
                if (ti >= w.types.size()) return fail("a column names no type of the type table");
                const StoredType& st = w.types[ti];
                if (st.live == nullptr) return fail("component type " + st.name + " is not registered in this process");
                if (st.version > st.live->version) return fail("component type " + st.name + " is version " + std::to_string(st.version) + " in the snapshot and only " + std::to_string(st.live->version) + " here");
                if (!a.types.empty() && st.hash <= a.types.back()) return fail("an archetype's types are not sorted");
                a.type_index.push_back(ti);
                a.types.push_back(st.hash);
                a.offsets.push_back(off);
                key.push_back(st.hash);
                if (!st.exact) a.migrate = true;
            }
            const auto nsh = in.get<std::uint32_t>();
            if (!in.ok || nsh > kMaxColumns) return fail("an archetype has too many shared values");
            key.push_back(0);
            for (std::uint32_t k = 0; k < nsh; ++k) {
                const SharedValue sv{in.get<std::uint64_t>(), in.get<std::uint64_t>()};
                if (!a.shared.empty() && sv.type <= a.shared.back().type) return fail("an archetype's shared values are not sorted");
                a.shared.push_back(sv);
                key.push_back(sv.type);
                key.push_back(sv.value);
            }
            a.capacity = in.get<std::uint32_t>();
            a.trivial = in.get<std::uint32_t>() != 0;
            const auto nchunks = in.get<std::uint32_t>();
            if (!in.ok) return truncated();
            if (!keys.insert(key).second) return fail("two archetypes carry the same types and shared values");
            // the stored layout must be self-consistent and, without migration, equal the live one
            if (a.capacity == 0 || a.capacity > 0xFFFFu + 1) return fail("an archetype's capacity is out of range");
            std::uint64_t row_bytes = 0;
            for (std::size_t k = 0; k < a.types.size(); ++k) {
                const StoredType& st = w.types[a.type_index[k]];
                if (!st.trivial && a.trivial) return fail("an archetype with buffer types is stored as images");
                if (static_cast<std::uint64_t>(a.offsets[k]) + static_cast<std::uint64_t>(st.size) * a.capacity > kChunkSize) return fail("a column lies outside the chunk");
                row_bytes += st.live->size;
            }
            const std::uint32_t live_capacity = row_bytes > kChunkSize ? 0 : chunk_capacity(a.types.size(), static_cast<std::size_t>(row_bytes));
            if (live_capacity == 0) return fail("an archetype's row of " + std::to_string(row_bytes) + " bytes does not fit one chunk in this registry");
            if (!a.migrate) {
                if (live_capacity != a.capacity) return fail("an archetype's capacity differs from this registry's layout");
                std::uint32_t offset = 0;
                bool live_trivial = true;
                for (std::size_t k = 0; k < a.types.size(); ++k) {
                    const schema::Type& lt = *w.types[a.type_index[k]].live;
                    offset = (offset + 15u) & ~15u;
                    if (offset != a.offsets[k]) return fail("an archetype's column offsets differ from this registry's layout");
                    offset += lt.size * live_capacity;
                    live_trivial = live_trivial && lt.trivial;
                }
                if (live_trivial != a.trivial) return fail("an archetype's triviality differs from this registry's types");
            }
            if (nchunks > (in.b.size() - in.pos) / 12 + 1) return truncated();
            a.chunks.resize(nchunks);
            const std::size_t words = (static_cast<std::size_t>(a.capacity) + 63) / 64;
            for (ParsedChunk& c : a.chunks) {
                c.count = in.get<std::uint32_t>();
                c.enabled_version = in.get<std::uint32_t>();
                const auto flags = in.get<std::uint32_t>();
                if (!in.ok) return truncated();
                if (c.count > a.capacity) return fail("a chunk holds more rows than its capacity");
                if (!in.need(a.types.size() * 4 + words * 8 + static_cast<std::size_t>(c.count) * 8)) return truncated();
                c.versions.resize(a.types.size());
                for (std::uint32_t& v : c.versions) v = in.get<std::uint32_t>();
                c.enabled.resize(words);
                for (std::uint64_t& v : c.enabled) v = in.get<std::uint64_t>();
                if ((flags & ~(kImage | kBits)) != 0 || ((flags & kBits) != 0 && version < 2)) return fail("a chunk carries a flag its section version does not have");
                if ((flags & kBits) != 0) {
                    const auto nbits = in.get<std::uint32_t>();
                    if (!in.ok || nbits > a.types.size()) return fail("a chunk names more enable bit arrays than columns");
                    std::uint32_t last_bit_column = 0;
                    for (std::uint32_t b = 0; b < nbits; ++b) {
                        const auto k = in.get<std::uint32_t>();
                        if (!in.ok || k >= a.types.size() || (b != 0 && k <= last_bit_column)) return fail("a chunk's enable bits name no column or are not sorted");
                        last_bit_column = k;
                        const StoredType& st = w.types[a.type_index[k]];
                        if (!st.live->enableable && st.version == st.live->version) return fail("component type " + st.name + " carries enable bits but is not enableable in this registry");
                        if (!in.need(words * 8)) return truncated();
                        std::vector<std::uint64_t> bw(words);
                        for (std::uint64_t& v : bw) v = in.get<std::uint64_t>();
                        if (st.live->enableable) c.bits.emplace_back(k, std::move(bw));
                    }
                }
                if (!in.need(static_cast<std::size_t>(c.count) * 8)) return truncated();
                c.entities.resize(c.count);
                for (Entity& e : c.entities) {
                    e = Entity::from_id(in.get<std::uint64_t>());
                    if (e.index >= w.generations.size() || w.generations[e.index] != e.generation || e.generation == 0) return fail("a chunk row names an entity the entity table does not hold");
                    if (is_free[e.index] != 0) return fail("a chunk row names an entity on the free list");
                    if (seen[e.index] != 0) return fail("an entity sits in two rows");
                    seen[e.index] = 1;
                    ++live;
                }
                if (a.trivial) {
                    if ((flags & kImage) != 0) {
                        in.align16();
                        if (!in.need(kChunkSize)) return truncated();
                        c.image = in.pos;
                        in.pos += kChunkSize;
                    } else if (c.count != 0 && row_bytes != 0) {
                        return fail("a chunk with rows has no image");
                    }
                } else {
                    if ((flags & kImage) != 0) return fail("a chunk of an archetype with buffer types carries an image");
                    c.cells.reserve(static_cast<std::size_t>(c.count) * a.types.size());
                    for (std::uint32_t r = 0; r < c.count; ++r)
                        for (const std::uint32_t ti : a.type_index) {
                            c.cells.push_back(in.pos);
                            if (!skip_packed(w.types[ti], 0)) return false;
                        }
                }
            }
        }
        if (live != w.alive) return fail("the live count differs from the rows");
        if (live + w.free.size() != w.generations.size()) return fail("an entity index is neither alive nor free");
        return true;
    }

    bool parse_commands() {
        const auto nb = in.get<std::uint32_t>();
        if (!in.ok || nb > 1) return fail("the command section names more than one buffer (capture writes the pending commands as one, in playback order)");
        w.buffers.resize(nb);
        std::uint32_t last_slot = 0;
        for (std::uint32_t bi = 0; bi < nb; ++bi) {
            ParsedBuffer& b = w.buffers[bi];
            b.slot = in.get<std::uint32_t>();
            b.loose_scope = in.get<std::uint32_t>();
            b.open = in.get<std::uint32_t>() != 0;
            if (!in.ok) return truncated();
            if (b.slot != 0 || (bi != 0 && b.slot <= last_slot)) return fail("the pending commands are not in the main thread's buffer");
            last_slot = b.slot;
            const auto nseg = in.get<std::uint32_t>();
            if (!in.ok || nseg > (in.b.size() - in.pos) / 24) return truncated();
            for (std::uint32_t s = 0; s < nseg; ++s) {
                CommandKey k;
                k.epoch = in.get<std::uint32_t>();
                k.group = in.get<std::uint32_t>();
                k.item = in.get<std::uint64_t>();
                b.keys.push_back(k);
                b.seg_scope.push_back(in.get<std::uint32_t>());
                b.seg_first.push_back(in.get<std::uint32_t>());
            }
            const auto nscopes = in.get<std::uint32_t>();
            if (!in.ok || nscopes > CommandBuffer::kMaxScopes || nscopes > (in.b.size() - in.pos) / 4) return truncated();
            b.scopes.resize(nscopes);
            for (std::uint32_t& c : b.scopes) c = in.get<std::uint32_t>();
            const auto nops = in.get<std::uint32_t>();
            if (!in.ok || nops > (in.b.size() - in.pos) / 40) return truncated();
            b.records.resize(nops);
            for (ParsedRecord& r : b.records) {
                r.op = in.get<std::uint8_t>();
                r.flag = in.get<std::uint8_t>() != 0;
                (void)in.get<std::uint16_t>();
                r.data_offset = in.get<std::uint32_t>();
                r.data_size = in.get<std::uint32_t>();
                (void)in.get<std::uint32_t>();
                r.e = Entity::from_id(in.get<std::uint64_t>());
                r.type = in.get<std::uint64_t>();
                r.shared = in.get<std::uint64_t>();
            }
            const auto nd = in.get<std::uint64_t>();
            if (!in.ok || nd > in.b.size() - in.pos) return truncated();
            b.data = in.pos;
            b.data_size = static_cast<std::size_t>(nd);
            in.pos += b.data_size;
            const auto nowned = in.get<std::uint32_t>();
            if (!in.ok || nowned > (in.b.size() - in.pos) / 8) return truncated();
            for (std::uint32_t o = 0; o < nowned; ++o) {
                const auto type = in.get<std::uint64_t>();
                const StoredType* st = stored(type);
                if (!in.ok) return truncated();
                if (st == nullptr || !st->exact || st->trivial) return fail("a pending command owns a value of a type that is unknown, migrated or without buffers");
                b.owned.emplace_back(type, in.pos);
                if (!skip_packed(*st, 0)) return false;
            }
            // segments: in recording order, each naming an allocated scope
            if (nops != 0 && (nseg == 0 || b.seg_first[0] != 0)) return fail("pending commands lie outside every segment");
            for (std::uint32_t s = 0; s < nseg; ++s) {
                if (b.seg_scope[s] >= nscopes) return fail("a segment names a scope that was not allocated");
                if (b.seg_first[s] > nops || (s != 0 && b.seg_first[s] < b.seg_first[s - 1])) return fail("the segments are out of order");
            }
            if (b.loose_scope != kNoScope && b.loose_scope >= nscopes) return fail("the loose scope was not allocated");
            if (b.open && nseg == 0) return fail("an open segment that does not exist");
            // placeholder count = number of creates in its segments, numbered in recording order
            std::vector<std::uint32_t> creates(nscopes, 0);
            for (std::uint32_t s = 0; s < nseg; ++s) {
                const std::uint32_t end = s + 1 < nseg ? b.seg_first[s + 1] : nops;
                for (std::uint32_t i = b.seg_first[s]; i < end; ++i) {
                    const ParsedRecord& r = b.records[i];
                    if (r.op > kMaxOp) return fail("a pending command has an unknown operation");
                    const std::uint8_t op = r.op;
                    if (op == kOpCreate) {
                        // the placeholder must be the next one of its own scope
                        const std::uint32_t slot = (r.e.generation & ~CommandBuffer::kPlaceholder) >> CommandBuffer::kScopeBits;
                        const std::uint32_t scope = r.e.generation & (CommandBuffer::kMaxScopes - 1);
                        const std::uint32_t num = 0xFFFFFFFFu - r.e.index;
                        if ((r.e.generation & CommandBuffer::kPlaceholder) == 0 || slot != b.slot || scope != b.seg_scope[s] || num != creates[scope])
                            return fail("a pending create names a placeholder outside its scope");
                        ++creates[scope];
                        if (r.data_size % sizeof(TypeId) != 0 || static_cast<std::uint64_t>(r.data_offset) + r.data_size > b.data_size) return fail("a pending create's types lie outside the command data");
                        for (std::uint32_t k = 0; k < r.data_size / sizeof(TypeId); ++k) {
                            TypeId t = 0;
                            std::memcpy(&t, in.b.data() + b.data + r.data_offset + k * sizeof(TypeId), sizeof t);
                            if (schema::find_type(t) == nullptr) return fail("a pending create names a type that is not registered");
                        }
                    } else if (op == kOpSet) {
                        const StoredType* st = stored(r.type);
                        if (st == nullptr || !st->exact) return fail("a pending set names a type that is unknown or migrated (capture after the playback)");
                        // a value with buffers is an owned copy, a trivial one raw bytes
                        if (r.flag == st->trivial) return fail("a pending set of " + st->name + (st->trivial ? " names an owned value" : " carries raw bytes of a type with buffers"));
                        if (r.flag) {
                            if (r.data_offset >= b.owned.size() || b.owned[r.data_offset].first != r.type || r.data_size != st->size) return fail("a pending set names an owned value that does not exist");
                        } else if (static_cast<std::uint64_t>(r.data_offset) + r.data_size > b.data_size) {
                            return fail("a pending set's value lies outside the command data");
                        }
                    } else if ((op == kOpAdd || op == kOpRemove || op == kOpEnableComponent) && schema::find_type(r.type) == nullptr) {
                        return fail("a pending command names a type that is not registered");
                    } else if (r.data_offset != 0 || r.data_size != 0) {
                        return fail("a pending command without a value names command data");
                    }
                }
            }
            for (std::uint32_t sc = 0; sc < nscopes; ++sc)
                if (creates[sc] != b.scopes[sc]) return fail("a scope's placeholder count differs from the creates it recorded");
        }
        return true;
    }

    bool run() {
        w.tick = in.get<std::uint32_t>();
        w.epoch = in.get<std::uint32_t>();
        w.alive = in.get<std::uint64_t>();
        if (!in.ok) return truncated();
        std::vector<std::uint8_t> is_free;
        if (!parse_types() || !parse_strings() || !parse_entities(is_free) || !parse_archetypes(is_free) || !parse_commands()) return false;
        if (in.pos != in.b.size()) return fail("the world section has bytes after its end");
        return true;
    }
};


core::json::Value scalar_json(const StoredField& f, schema::Kind kind, std::uint32_t size, const std::uint8_t* p) {
    schema::Type one;
    one.name = "snapshot";
    schema::Field fd;
    fd.name = "v";
    fd.kind = kind;
    fd.size = size;
    fd.type = f.type;
    one.fields.push_back(fd);
    one.size = size;
    core::json::Value object = schema::to_json(one, p);
    const core::json::Value* v = object.find("v");
    return v != nullptr ? *v : core::json::Value(nullptr);
}

core::json::Value packed_json(const Parser& ps, const StoredType& t, In& in, unsigned depth);

core::json::Value element_json(const Parser& ps, const StoredField& f, schema::Kind kind, std::uint32_t size, In& in, unsigned depth) {
    if (kind == schema::Kind::Struct) {
        if (const StoredType* nested = ps.stored(f.type)) return packed_json(ps, *nested, in, depth + 1);
        (void)in.take(size);
        return core::json::Value(nullptr);
    }
    const std::uint8_t* p = in.take(size);
    if (p == nullptr) return core::json::Value(nullptr);
    alignas(16) std::uint8_t local[64] = {};
    if (size <= sizeof local) { std::memcpy(local, p, size); return scalar_json(f, kind, size, local); }
    return core::json::Value(nullptr);
}

core::json::Value packed_json(const Parser& ps, const StoredType& t, In& in, unsigned depth) {
    if (depth > kMaxDepth) { in.ok = false; return core::json::Value(nullptr); }
    core::json::Value out = core::json::Object{};
    if (t.version > 1) out.set("$v", static_cast<std::int64_t>(t.version));
    for (const StoredField& f : t.fields) {
        if (f.kind == schema::Kind::Buffer) {
            const auto n = in.get<std::uint64_t>();
            core::json::Array a;
            for (std::uint64_t i = 0; i < n && in.ok; ++i) a.push_back(element_json(ps, f, f.element, f.element_size, in, depth));
            out.set(f.name, core::json::Value(std::move(a)));
        } else if (f.count > 1) {
            core::json::Array a;
            for (std::uint32_t i = 0; i < f.count; ++i) a.push_back(element_json(ps, f, f.kind, f.size, in, depth));
            out.set(f.name, core::json::Value(std::move(a)));
        } else {
            out.set(f.name, element_json(ps, f, f.kind, f.size, in, depth));
        }
    }
    return out;
}

// the packed form of a trivial stored value laid out with its stored offsets (an image row)
void pack_stored(const Parser& ps, const StoredType& t, const std::uint8_t* p, Out& o, unsigned depth) {
    for (const StoredField& f : t.fields) {
        const std::uint8_t* fp = p + f.offset;
        const StoredType* nested = f.kind == schema::Kind::Struct ? ps.stored(f.type) : nullptr;
        for (std::uint32_t i = 0; i < f.count; ++i) {
            if (nested != nullptr && depth < kMaxDepth) pack_stored(ps, *nested, fp + static_cast<std::size_t>(i) * f.size, o, depth + 1);
            else o.bytes(fp + static_cast<std::size_t>(i) * f.size, f.size);
        }
    }
}

// One migrated cell: an image row or packed cell into `dst`, a constructed live instance.
bool migrate_cell(const Parser& ps, const StoredType& st, const std::uint8_t* image_row, std::size_t packed_at, std::uint8_t* dst, std::string& why) {
    std::vector<std::uint8_t> packed;
    In in{ps.in.b};
    if (image_row != nullptr) {
        Out o{packed};
        pack_stored(ps, st, image_row, o, 0);
        in = In{packed};
    } else {
        in.pos = packed_at;
    }
    const core::json::Value json = packed_json(ps, st, in, 0);
    std::vector<schema::Issue> issues;
    if (schema::from_json(*st.live, json, dst, issues)) return true;
    for (const schema::Issue& i : issues)
        if (i.error) { why = "migrating " + st.name + " from version " + std::to_string(st.version) + ": " + i.field + " " + i.message; break; }
    if (why.empty()) why = "migrating " + st.name + " failed";
    return false;
}

// A scratch instance of a live type for the dry run of a migration.
struct Scratch {
    const schema::Type& t;
    std::unique_ptr<std::uint8_t[]> bytes;
    explicit Scratch(const schema::Type& type) : t(type), bytes(new std::uint8_t[type.size == 0 ? 1 : type.size]()) {
        if (t.trivial || t.copy == nullptr) std::memcpy(bytes.get(), t.defaults, t.size);
        else t.copy(bytes.get(), t.defaults);
    }
    ~Scratch() { if (!t.trivial && t.destroy != nullptr) t.destroy(bytes.get()); }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
};

}  // namespace


struct SnapshotIo {
    static_assert(static_cast<std::uint8_t>(CommandBuffer::Op::Create) == kOpCreate && static_cast<std::uint8_t>(CommandBuffer::Op::Add) == kOpAdd &&
                  static_cast<std::uint8_t>(CommandBuffer::Op::Remove) == kOpRemove && static_cast<std::uint8_t>(CommandBuffer::Op::Set) == kOpSet &&
                  static_cast<std::uint8_t>(CommandBuffer::Op::EnableComponent) == kOpEnableComponent && kOpEnableComponent == kMaxOp && CommandBuffer::kNoScope == kNoScope);
    struct Normalised {
        struct Seg { CommandKey key; std::uint32_t scope, first; };
        std::vector<Seg> segs;
        std::vector<CommandBuffer::Record> records;
        std::vector<std::uint8_t> data;
        std::vector<const CommandBuffer::Owned*> owned;
        std::vector<std::uint32_t> counts;
        std::uint32_t loose = kNoScope;
    };
    static void normalise(const World& w, Normalised& n, std::map<std::uint64_t, Gaps>& gap_cache) {
        std::vector<CommandOrder::Ref> order;
        CommandOrder::collect(w, order);
        std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> scope_of;  // (slot, scope) -> normalised scope
        auto map_scope = [&](std::uint32_t slot, std::uint32_t scope) {
            const auto [it, added] = scope_of.emplace(std::make_pair(slot, scope), static_cast<std::uint32_t>(n.counts.size()));
            if (added) n.counts.push_back(w.buffers_[slot]->scope_placeholders_[scope]);
            return it->second;
        };
        for (const CommandOrder::Ref& ref : order) (void)map_scope(ref.slot, w.buffers_[ref.slot]->segments_[ref.segment].scope);
        for (std::size_t b = 0; b < w.buffers_.size(); ++b)  // scopes without a segment (none are made today) keep their counts
            for (std::size_t sc = 0; sc < w.buffers_[b]->scope_placeholders_.size(); ++sc) (void)map_scope(static_cast<std::uint32_t>(b), static_cast<std::uint32_t>(sc));
        auto map_entity = [&](Entity e) {
            if ((e.generation & CommandBuffer::kPlaceholder) == 0) return e;
            const std::uint32_t slot = (e.generation & ~CommandBuffer::kPlaceholder) >> CommandBuffer::kScopeBits;
            const std::uint32_t scope = e.generation & (CommandBuffer::kMaxScopes - 1);
            const auto it = scope_of.find(std::make_pair(slot, scope));
            // no scope: the last scope index, which no buffer reaches, so it stays unresolvable
            const std::uint32_t mapped = it == scope_of.end() ? CommandBuffer::kMaxScopes - 1 : it->second;
            return Entity{e.index, CommandBuffer::kPlaceholder | mapped};
        };
        for (const CommandOrder::Ref& ref : order) {
            const CommandBuffer& b = *w.buffers_[ref.slot];
            const CommandBuffer::Segment& seg = b.segments_[ref.segment];
            const std::uint32_t scope = scope_of[std::make_pair(ref.slot, seg.scope)];
            const std::uint32_t end = CommandOrder::end(b, ref.segment);
            if (seg.first == end) continue;
            if (n.segs.empty() || n.segs.back().key != seg.key || n.segs.back().scope != scope) n.segs.push_back(Normalised::Seg{seg.key, scope, static_cast<std::uint32_t>(n.records.size())});
            for (std::uint32_t i = seg.first; i < end; ++i) {
                CommandBuffer::Record r = b.ops_[i];
                r.e = map_entity(r.e);
                if (r.op == CommandBuffer::Op::Set && r.flag) {
                    r.data_offset = static_cast<std::uint32_t>(n.owned.size());
                    n.owned.push_back(&b.owned_[b.ops_[i].data_offset]);
                } else if (r.data_size != 0) {
                    const std::size_t at = n.data.size();
                    n.data.insert(n.data.end(), b.data_.begin() + static_cast<std::ptrdiff_t>(b.ops_[i].data_offset), b.data_.begin() + static_cast<std::ptrdiff_t>(b.ops_[i].data_offset + r.data_size));
                    r.data_offset = static_cast<std::uint32_t>(at);
                    if (r.op == CommandBuffer::Op::Set) {
                        const schema::Type* st = schema::find_type(r.type);
                        if (st != nullptr && st->trivial && st->size == r.data_size) zero_gaps(gaps_of(*st, gap_cache), n.data.data() + at);
                    }
                } else {
                    r.data_offset = 0;
                }
                n.records.push_back(r);
            }
        }
        const CommandBuffer& main = *w.buffers_[0];
        n.loose = main.loose_scope_ == CommandBuffer::kNoScope ? kNoScope : scope_of[std::make_pair(0u, main.loose_scope_)];
    }

    static void write_commands(const World& w, Out& o, std::map<std::uint64_t, Gaps>& gap_cache) {
        Normalised n;
        normalise(w, n, gap_cache);
        const bool any = !n.records.empty() || !n.counts.empty() || n.loose != kNoScope;
        o.put(static_cast<std::uint32_t>(any ? 1 : 0));
        if (!any) return;
        o.put(std::uint32_t{0});  // the main thread's buffer
        o.put(n.loose);
        o.put(std::uint32_t{0});  // no open segment: the next recording opens or extends one by key and scope
        o.put(static_cast<std::uint32_t>(n.segs.size()));
        for (const Normalised::Seg& sg : n.segs) { o.put(sg.key.epoch); o.put(sg.key.group); o.put(sg.key.item); o.put(sg.scope); o.put(sg.first); }
        o.put(static_cast<std::uint32_t>(n.counts.size()));
        o.bytes(n.counts.data(), n.counts.size() * sizeof(std::uint32_t));
        o.put(static_cast<std::uint32_t>(n.records.size()));
        for (const CommandBuffer::Record& r : n.records) {
            o.put(static_cast<std::uint8_t>(r.op));
            o.put(static_cast<std::uint8_t>(r.flag ? 1 : 0));
            o.put(std::uint16_t{0});
            o.put(r.data_offset);
            o.put(r.data_size);
            o.put(std::uint32_t{0});
            o.put(r.e.id());
            o.put(r.type);
            o.put(r.shared);
        }
        o.put(static_cast<std::uint64_t>(n.data.size()));
        o.bytes(n.data.data(), n.data.size());
        o.put(static_cast<std::uint32_t>(n.owned.size()));
        for (const CommandBuffer::Owned* ow : n.owned) { o.put(ow->type->hash); encode_packed(*ow->type, ow->bytes.get(), o); }
    }

    static bool capture(const World& w, std::vector<std::uint8_t>& section, std::string& error) {
        JAGE_PROFILE_ZONE("snapshot-capture", "ecs");
        for (const std::unique_ptr<CommandBuffer>& b : w.buffers_)
            if (b->scoped()) { error = "snapshot: a CommandScope is open (capture on the main thread between steps)"; return false; }
        section.clear();
        Out o{section};
        o.put(w.tick_);
        o.put(w.epoch_);
        o.put(static_cast<std::uint64_t>(w.alive_));

        // the type table: column types in archetype order, then the types pending commands name
        TypeList types;
        for (const auto& a : w.archetypes_) for (const Archetype::Column& c : a->columns_) types.add(c.schema);
        for (const std::unique_ptr<CommandBuffer>& b : w.buffers_) {
            for (const CommandBuffer::Record& r : b->ops_) if (r.op == CommandBuffer::Op::Set) types.add(r.type);
            for (const CommandBuffer::Owned& ow : b->owned_) types.add(ow.type);
        }
        o.put(static_cast<std::uint32_t>(types.types.size()));
        for (const schema::Type* t : types.types) write_type(*t, o);

        std::set<std::uint64_t> strings;
        for (const auto& a : w.archetypes_)
            for (std::size_t k = 0; k < a->columns_.size(); ++k) {
                const Archetype::Column& c = a->columns_[k];
                if (!has_strings(*c.schema)) continue;
                for (const auto& ch : a->chunks_)
                    for (std::uint32_t r = 0; r < ch->count; ++r) collect_strings(*c.schema, ch->data + c.offset + static_cast<std::size_t>(c.size) * r, strings, 0);
            }
        for (const std::unique_ptr<CommandBuffer>& b : w.buffers_) {
            for (const CommandBuffer::Owned& ow : b->owned_) collect_strings(*ow.type, ow.bytes.get(), strings, 0);
            for (const CommandBuffer::Record& r : b->ops_) {
                if (r.op != CommandBuffer::Op::Set || r.flag) continue;
                const schema::Type* st = schema::find_type(r.type);
                if (st != nullptr && st->size == r.data_size) collect_strings(*st, b->data_.data() + r.data_offset, strings, 0);
            }
        }
        std::vector<std::pair<std::uint64_t, std::string_view>> texts;
        for (const std::uint64_t h : strings)
            if (const std::string_view t = schema::intern_text(schema::StringId{h}); !t.empty()) texts.emplace_back(h, t);
        o.put(static_cast<std::uint32_t>(texts.size()));
        for (const auto& [h, t] : texts) { o.put(h); o.text(t); }

        o.put(static_cast<std::uint64_t>(w.generations_.size()));
        o.bytes(w.generations_.data(), w.generations_.size() * sizeof(std::uint32_t));
        o.put(static_cast<std::uint64_t>(w.free_.size()));
        o.bytes(w.free_.data(), w.free_.size() * sizeof(std::uint32_t));

        // archetypes in creation order, chunks at their positions
        std::map<std::uint64_t, Gaps> gap_cache;
        o.put(static_cast<std::uint32_t>(w.archetypes_.size()));
        for (const auto& a : w.archetypes_) {
            o.put(static_cast<std::uint32_t>(a->columns_.size()));
            std::size_t row_bytes = 0;
            for (const Archetype::Column& c : a->columns_) {
                const auto it = types.index.find(c.type);
                o.put(it == types.index.end() ? std::uint32_t{0} : it->second);  // every column's schema is in the table
                o.put(c.offset);
                row_bytes += c.size;
            }
            o.put(static_cast<std::uint32_t>(a->shared_.size()));
            for (const SharedValue& sv : a->shared_) { o.put(sv.type); o.put(sv.value); }
            o.put(a->capacity_);
            o.put(static_cast<std::uint32_t>(a->trivial_ ? 1 : 0));
            o.put(static_cast<std::uint32_t>(a->chunks_.size()));
            for (const auto& ch : a->chunks_) {
                const bool image = a->trivial_ && ch->count != 0 && row_bytes != 0;
                o.put(ch->count);
                o.put(ch->enabled_version);
                o.put((image ? kImage : 0u) | (a->enableable_ != 0 ? kBits : 0u));
                o.bytes(ch->versions.data(), ch->versions.size() * sizeof(std::uint32_t));
                o.bytes(ch->enabled.data(), ch->enabled.size() * sizeof(std::uint64_t));
                if (a->enableable_ != 0) {
                    o.put(a->enableable_);
                    for (std::size_t k = 0; k < a->columns_.size(); ++k) {
                        const std::int32_t slot = a->columns_[k].enable_slot;
                        if (slot < 0) continue;
                        o.put(static_cast<std::uint32_t>(k));
                        // rows past the count are on in every chunk, so equal states write equal words
                        o.bytes(ch->component_bits.data() + static_cast<std::size_t>(slot) * a->words_, std::size_t{a->words_} * sizeof(std::uint64_t));
                    }
                }
                for (std::uint32_t r = 0; r < ch->count; ++r) o.put(ch->entities[r].id());
                if (image) {
                    // live rows of every column; padding and unused rows zero: bytes follow state
                    o.align16();
                    const std::size_t at = section.size();
                    section.resize(at + kChunkSize, 0);
                    std::uint8_t* img = section.data() + at;
                    for (const Archetype::Column& c : a->columns_) {
                        if (c.size == 0) continue;
                        std::memcpy(img + c.offset, ch->data + c.offset, static_cast<std::size_t>(c.size) * ch->count);
                        if (c.dense) continue;
                        const Gaps& g = gaps_of(*c.schema, gap_cache);
                        if (g.ranges.empty()) continue;
                        for (std::uint32_t r = 0; r < ch->count; ++r) zero_gaps(g, img + c.offset + static_cast<std::size_t>(c.size) * r);
                    }
                } else if (!a->trivial_) {
                    for (std::uint32_t r = 0; r < ch->count; ++r)
                        for (const Archetype::Column& c : a->columns_) encode_packed(*c.schema, ch->data + c.offset + static_cast<std::size_t>(c.size) * r, o);
                }
            }
        }

        // pending commands: one buffer in playback order, scopes renumbered as met, padding zeroed
        write_commands(w, o, gap_cache);
        return true;
    }

    static bool restore(World& w, const Snapshot& s, std::string& error, const std::shared_ptr<const Snapshot>* share) {
        JAGE_PROFILE_ZONE(share != nullptr ? std::string_view("snapshot-fork") : std::string_view("snapshot-restore"), "ecs");
        if (!s.has(kWorldSection)) { error = "snapshot: no world section"; return false; }
        const std::uint32_t version = s.section_version(kWorldSection);
        if (version < 1 || version > kWorldSectionVersion) { error = "snapshot: world section version " + std::to_string(version) + " is not 1 to " + std::to_string(kWorldSectionVersion); return false; }
        for (const std::unique_ptr<CommandBuffer>& b : w.buffers_)
            if (b->scoped()) { error = "snapshot: a CommandScope of the target world is open"; return false; }
        const std::span<const std::uint8_t> sec = s.section(kWorldSection);
        ParsedWorld pw;
        error.clear();
        Parser ps{In{sec}, error, pw, {}, version};
        if (!ps.run()) return false;
        // migration dry run: every migrated cell must read back cleanly before the world is touched
        for (const ParsedArchetype& a : pw.archetypes) {
            if (!a.migrate) continue;
            for (std::size_t k = 0; k < a.types.size(); ++k) {
                const StoredType& st = pw.types[a.type_index[k]];
                if (st.exact) continue;
                const Scratch scratch(*st.live);
                for (const ParsedChunk& c : a.chunks)
                    for (std::uint32_t r = 0; r < c.count; ++r) {
                        std::string why;
                        const std::uint8_t* row = a.trivial ? sec.data() + c.image + a.offsets[k] + static_cast<std::size_t>(st.size) * r : nullptr;
                        const std::size_t at = a.trivial ? 0 : c.cells[static_cast<std::size_t>(r) * a.types.size() + k];
                        if (!migrate_cell(ps, st, row, at, scratch.bytes.get(), why)) { error = "snapshot: " + why; return false; }
                    }
            }
        }

        // the world: emptied, then rebuilt (nothing below can fail)
        clear(w);
        w.archetype_index_.clear();
        w.archetypes_replaced();
        ++w.restores_;
        w.tick_ = pw.tick;
        w.epoch_ = pw.epoch;
        w.alive_ = static_cast<std::size_t>(pw.alive);
        w.generations_ = std::move(pw.generations);
        w.free_ = std::move(pw.free);
        w.locations_.assign(w.generations_.size(), World::Location{});
        for (const auto& [h, t] : pw.strings) (void)schema::intern(t);

        const bool aligned = (reinterpret_cast<std::uintptr_t>(sec.data()) & 15u) == 0;
        for (const ParsedArchetype& pa : pw.archetypes) {
            Archetype* a = w.archetype_for(pa.types, pa.shared);
            if (pa.migrate) { rebuild_migrated(w, *a, pa, ps, sec); continue; }
            // every chunk gets its slot now, so a first write never grows the slab under other chunks
            a->reserve_slots(static_cast<std::uint32_t>(a->chunks_.size() + pa.chunks.size()));
            for (const ParsedChunk& pc : pa.chunks) {
                auto ch = std::make_unique<Archetype::Chunk>();
                ch->serial = detail::next_chunk_serial();
                const auto ci = static_cast<std::uint32_t>(a->chunks_.size());
                if (pa.trivial && pc.image != 0 && share != nullptr && aligned) {
                    ch->data = const_cast<std::uint8_t*>(sec.data() + pc.image);  // mapped, copied on the first write
                    ch->backing = *share;
                    ++a->mapped_;
                } else {
                    ch->data = a->claim_slot(ci);
                    ch->owned = true;
                    if (pa.trivial && pc.image != 0) std::memcpy(ch->data, sec.data() + pc.image, kChunkSize);
                }
                ch->entities.resize(a->capacity_);
                for (std::uint32_t r = 0; r < pc.count; ++r) {
                    ch->entities[r] = pc.entities[r];
                    w.locations_[pc.entities[r].index] = World::Location{a, ci, r};
                }
                ch->count = pc.count;
                ch->versions = pc.versions;
                ch->write_stamps.assign(a->columns_.size(), 1);
                ch->enabled = pc.enabled;
                ch->component_bits.assign(std::size_t{a->enableable_} * a->words_, ~std::uint64_t{0});
                for (const auto& [k, words] : pc.bits)
                    std::copy(words.begin(), words.end(), ch->component_bits.begin() + static_cast<std::ptrdiff_t>(a->columns_[k].enable_slot) * static_cast<std::ptrdiff_t>(a->words_));
                ch->reset_unused_bits();
                ch->enabled_version = pc.enabled_version;
                ch->enabled_stamp = 1;
                if (!pa.trivial) {
                    In in{sec};
                    for (std::uint32_t r = 0; r < pc.count; ++r)
                        for (std::size_t k = 0; k < a->columns_.size(); ++k) {
                            const Archetype::Column& c = a->columns_[k];
                            std::uint8_t* cell = ch->data + c.offset + static_cast<std::size_t>(c.size) * r;
                            c.schema->copy(cell, c.schema->defaults);
                            in.pos = pc.cells[static_cast<std::size_t>(r) * a->columns_.size() + k];
                            decode_packed(*c.schema, in, cell);
                        }
                }
                a->entities_ += pc.count;
                a->count_row_change();
                a->chunks_.push_back(std::move(ch));
            }
        }

        for (const ParsedBuffer& pb : pw.buffers) {
            while (w.buffers_.size() <= pb.slot) w.buffers_.push_back(std::unique_ptr<CommandBuffer>(new CommandBuffer(w, static_cast<unsigned>(w.buffers_.size()))));
            CommandBuffer& b = *w.buffers_[pb.slot];
            b.ops_.reserve(pb.records.size());
            for (const ParsedRecord& r : pb.records)
                b.ops_.push_back(CommandBuffer::Record{static_cast<CommandBuffer::Op>(r.op), r.flag, r.e, r.type, r.data_offset, r.data_size, r.shared});
            b.data_.assign(sec.data() + pb.data, sec.data() + pb.data + pb.data_size);
            for (const auto& [type, at] : pb.owned) {
                const schema::Type* st = schema::find_type(type);
                CommandBuffer::Owned ow{st, std::make_unique<std::uint8_t[]>(st->size)};
                st->copy(ow.bytes.get(), st->defaults);
                In in{sec};
                in.pos = at;
                decode_packed(*st, in, ow.bytes.get());
                b.owned_.push_back(std::move(ow));
            }
            for (std::size_t i = 0; i < pb.keys.size(); ++i) b.segments_.push_back(CommandBuffer::Segment{pb.keys[i], pb.seg_scope[i], pb.seg_first[i]});
            b.scope_placeholders_ = pb.scopes;
            b.loose_scope_ = pb.loose_scope;
            b.open_ = pb.open;
            b.set_scoped(false);
            b.scope_ = CommandBuffer::kNoScope;
        }
        return true;
    }

    // A migrated archetype: rows in stored order at the registry's capacity, columns stamped
    static void rebuild_migrated(World& w, Archetype& a, const ParsedArchetype& pa, const Parser& ps, std::span<const std::uint8_t> sec) {
        for (const ParsedChunk& pc : pa.chunks)
            for (std::uint32_t r = 0; r < pc.count; ++r) {
                const Entity e = pc.entities[r];
                const std::uint32_t packed = a.add_row(e);  // defaults, versions and enabled_version at the snapshot's tick
                const std::uint32_t ci = packed >> 16, row = packed & 0xFFFFu;
                w.locations_[e.index] = World::Location{&a, ci, row};
                Archetype::Chunk& ch = *a.chunks_[ci];
                a.stamp_enabled(ch, w.tick_);
                if (((pc.enabled[r / 64] >> (r % 64)) & 1u) == 0) ch.enabled[row / 64] &= ~(std::uint64_t{1} << (row % 64));
                for (const auto& [k, words] : pc.bits)
                    if (((words[r / 64] >> (r % 64)) & 1u) == 0)
                        ch.component_bits[static_cast<std::size_t>(a.columns_[k].enable_slot) * a.words_ + row / 64] &= ~(std::uint64_t{1} << (row % 64));
                for (std::size_t k = 0; k < a.columns_.size(); ++k) {
                    const Archetype::Column& c = a.columns_[k];
                    const StoredType& st = ps.w.types[pa.type_index[k]];
                    auto* cell = static_cast<std::uint8_t*>(a.cell(ci, static_cast<int>(k), row));
                    const std::uint8_t* image_row = pa.trivial ? sec.data() + pc.image + pa.offsets[k] + static_cast<std::size_t>(st.size) * r : nullptr;
                    const std::size_t at = pa.trivial ? 0 : pc.cells[static_cast<std::size_t>(r) * pa.types.size() + k];
                    if (st.exact) {
                        if (image_row != nullptr) { std::memcpy(cell, image_row, c.size); continue; }
                        In in{sec};
                        in.pos = at;
                        decode_packed(*c.schema, in, cell);
                    } else {
                        std::string why;
                        (void)migrate_cell(ps, st, image_row, at, cell, why);  // checked by the dry run
                    }
                }
            }
        // add_row counted the rows into the live count; the entity table already holds them
    }

    // Empties a world in place; a forked chunk is never copied just to be dropped.
    static void clear(World& w) {
        for (const auto& a : w.archetypes_) {
            if (a->trivial_) continue;
            for (const auto& ch : a->chunks_)
                for (const Archetype::Column& c : a->columns_) {
                    if (c.trivial) continue;
                    for (std::uint32_t r = 0; r < ch->count; ++r) c.schema->destroy(ch->data + c.offset + static_cast<std::size_t>(c.size) * r);
                }
        }
        for (const std::unique_ptr<CommandBuffer>& b : w.buffers_) b->clear();
        w.archetypes_.clear();
        w.generations_.clear();
        w.free_.clear();
        w.locations_.clear();
        w.alive_ = 0;
    }


    static constexpr std::uint8_t kHeadOp = 0x07, kHeadFlag = 0x08, kHeadPlaceholder = 0x10;

    static void put_entity(Out& o, Entity e) {
        if ((e.generation & CommandBuffer::kPlaceholder) != 0) {
            o.var(e.generation & (CommandBuffer::kMaxScopes - 1));  // normalised: worker slot 0
            o.var(0xFFFFFFFFu - e.index);
        } else {
            o.var(e.index);
            o.var(e.generation);
        }
    }

    static bool append_entry(CommandLogWriter& lw, const World& w, std::vector<std::uint8_t>& out, std::string& error) {
        for (const std::unique_ptr<CommandBuffer>& b : w.buffers_)
            if (b->scoped()) { error = "run log: a CommandScope is open (inputs are taken on the main thread between steps)"; return false; }
        std::map<std::uint64_t, Gaps> gap_cache;
        Normalised n;
        normalise(w, n, gap_cache);
        // every named type is registered (a snapshot refuses others on restore, a log here)
        auto known = [&](TypeId t, std::string_view what) {
            if (schema::find_type(t) != nullptr) return true;
            error = "run log: a pending " + std::string(what) + " names a component type that is not registered";
            return false;
        };
        for (const CommandBuffer::Record& r : n.records) {
            if (r.op == CommandBuffer::Op::Create) {
                for (std::uint32_t k = 0; k < r.data_size / sizeof(TypeId); ++k) {
                    TypeId t = 0;
                    std::memcpy(&t, n.data.data() + r.data_offset + k * sizeof(TypeId), sizeof t);
                    if (!known(t, "create")) return false;
                }
            } else if ((r.op == CommandBuffer::Op::Add || r.op == CommandBuffer::Op::Remove || r.op == CommandBuffer::Op::EnableComponent) && !known(r.type, "add, remove or enable")) {
                return false;
            } else if (r.op == CommandBuffer::Op::Set && !known(r.type, "set")) {
                return false;
            }
        }
        std::set<std::uint64_t> strings;
        Out o{out};
        o.var(n.counts.size());
        for (const std::uint32_t c : n.counts) o.var(c);
        o.var(n.loose == kNoScope ? 0 : std::uint64_t{n.loose} + 1);
        o.var(n.segs.size());
        for (std::size_t i = 0; i < n.segs.size(); ++i) {
            const Normalised::Seg& sg = n.segs[i];
            const std::uint32_t end = i + 1 < n.segs.size() ? n.segs[i + 1].first : static_cast<std::uint32_t>(n.records.size());
            o.var(sg.key.epoch);
            o.var(sg.key.group);
            o.var(sg.key.item);
            o.var(sg.scope);
            o.var(end - sg.first);
        }
        for (const CommandBuffer::Record& r : n.records) {
            const auto op = static_cast<std::uint8_t>(r.op);
            const bool placeholder = r.op != CommandBuffer::Op::Create && (r.e.generation & CommandBuffer::kPlaceholder) != 0;
            const bool flag = (r.op == CommandBuffer::Op::Set || r.op == CommandBuffer::Op::Enable || r.op == CommandBuffer::Op::Shared || r.op == CommandBuffer::Op::EnableComponent) && r.flag;
            o.put(static_cast<std::uint8_t>(op | (flag ? kHeadFlag : 0) | (placeholder ? kHeadPlaceholder : 0)));
            if (r.op != CommandBuffer::Op::Create) put_entity(o, r.e);
            switch (r.op) {
                case CommandBuffer::Op::Create: {
                    const std::uint32_t count = r.data_size / static_cast<std::uint32_t>(sizeof(TypeId));
                    o.var(count);
                    for (std::uint32_t k = 0; k < count; ++k) {
                        TypeId t = 0;
                        std::memcpy(&t, n.data.data() + r.data_offset + k * sizeof(TypeId), sizeof t);
                        o.var(lw.index_of(schema::find_type(t)));
                    }
                    break;
                }
                case CommandBuffer::Op::Destroy: case CommandBuffer::Op::Enable: break;
                case CommandBuffer::Op::Add: case CommandBuffer::Op::Remove: case CommandBuffer::Op::EnableComponent: o.var(lw.index_of(schema::find_type(r.type))); break;
                case CommandBuffer::Op::Set: {
                    const schema::Type* st = schema::find_type(r.type);
                    o.var(lw.index_of(st));
                    if (r.flag) {
                        const CommandBuffer::Owned& ow = *n.owned[r.data_offset];
                        encode_packed(*ow.type, ow.bytes.get(), o);
                        collect_strings(*ow.type, ow.bytes.get(), strings, 0);
                    } else {
                        o.var(r.data_size);
                        o.bytes(n.data.data() + r.data_offset, r.data_size);
                        if (st->size == r.data_size) collect_strings(*st, n.data.data() + r.data_offset, strings, 0);
                    }
                    break;
                }
                case CommandBuffer::Op::Shared: o.put(r.type); o.put(r.shared); break;
            }
        }
        for (const std::uint64_t h : strings) {
            const auto it = std::lower_bound(lw.strings_.begin(), lw.strings_.end(), h);
            if (it == lw.strings_.end() || *it != h) lw.strings_.insert(it, h);
        }
        return true;
    }

    struct ParsedEntry {
        std::vector<std::uint32_t> counts;
        std::uint32_t loose = kNoScope;
        std::vector<CommandBuffer::Segment> segs;
        std::vector<CommandBuffer::Record> records;
        std::vector<std::uint8_t> data;
        std::vector<std::pair<const schema::Type*, std::size_t>> owned;  // the type and its packed value's offset in the entry
    };

    static bool parse_entry(const CommandLogReader::State& st, std::span<const std::uint8_t> bytes, ParsedEntry& pe, std::string& error);

    static void install_entry(World& w, const ParsedEntry& pe, std::span<const std::uint8_t> bytes) {
        for (const std::unique_ptr<CommandBuffer>& b : w.buffers_) b->clear();
        CommandBuffer& b = *w.buffers_[0];
        b.ops_ = pe.records;
        b.data_ = pe.data;
        for (const auto& [type, at] : pe.owned) {
            CommandBuffer::Owned ow{type, std::make_unique<std::uint8_t[]>(type->size)};
            type->copy(ow.bytes.get(), type->defaults);
            In in{bytes};
            in.pos = at;
            decode_packed(*type, in, ow.bytes.get());
            b.owned_.push_back(std::move(ow));
        }
        b.segments_ = pe.segs;
        b.scope_placeholders_ = pe.counts;
        b.loose_scope_ = pe.loose;
        b.open_ = false;
        b.set_scoped(false);
        b.scope_ = CommandBuffer::kNoScope;
    }

    static bool scoped(const World& w) {
        for (const std::unique_ptr<CommandBuffer>& b : w.buffers_) if (b->scoped()) return true;
        return false;
    }

    static void discard(World& w) {
        for (const std::unique_ptr<CommandBuffer>& b : w.buffers_) b->clear();
    }

    static WorldMemory memory(const World& w) {
        WorldMemory m;
        m.table_bytes = w.generations_.capacity() * 4 + w.free_.capacity() * 4 + w.locations_.capacity() * sizeof(World::Location);
        for (const auto& a : w.archetypes_) {
            m.table_bytes += sizeof(Archetype) + a->columns_.capacity() * sizeof(Archetype::Column) + a->committed_.capacity() * 8;
            m.slab_reserved_bytes += std::size_t{a->slab_chunks_} * kChunkSize;
            m.slab_committed_bytes += std::size_t{a->committed_slots_} * kChunkSize;
            for (const auto& ch : a->chunks_) {
                ++m.chunks;
                m.table_bytes += sizeof(Archetype::Chunk) + ch->entities.capacity() * sizeof(Entity) + ch->versions.capacity() * 4 + ch->write_stamps.capacity() * 8 + ch->enabled.capacity() * 8 + ch->component_bits.capacity() * 8;
                if (ch->owned) m.owned_chunk_bytes += kChunkSize;
                else { m.shared_chunk_bytes += kChunkSize; ++m.shared_chunks; }
            }
        }
        for (const std::unique_ptr<CommandBuffer>& b : w.buffers_)
            m.table_bytes += b->ops_.capacity() * sizeof(CommandBuffer::Record) + b->data_.capacity() + b->segments_.capacity() * sizeof(CommandBuffer::Segment);
        return m;
    }
};


struct CommandLogReader::State {
    mutable ParsedWorld pw;                         // the tables' types (the parser's skip_packed reads them)
    std::map<std::uint64_t, std::uint32_t> type_index;
};

std::uint32_t CommandLogWriter::index_of(const schema::Type* t) {
    const auto it = std::lower_bound(index_.begin(), index_.end(), t->hash, [](const std::pair<std::uint64_t, std::uint32_t>& e, std::uint64_t h) { return e.first < h; });
    if (it != index_.end() && it->first == t->hash) return it->second;
    const auto i = static_cast<std::uint32_t>(types_.size());
    index_.insert(it, std::make_pair(t->hash, i));
    types_.push_back(t);
    // the structs nested in it, so a reader can walk its packed values
    for (const schema::Field& f : t->fields)
        if (f.kind == schema::Kind::Struct || (f.kind == schema::Kind::Buffer && f.element == schema::Kind::Struct))
            if (const schema::Type* nested = schema::find_type(f.type)) (void)index_of(nested);
    return i;
}

bool CommandLogWriter::append(const World& w, std::vector<std::uint8_t>& out, std::string& error) {
    JAGE_PROFILE_ZONE("run-log-append", "ecs");
    const std::size_t before = out.size();
    if (SnapshotIo::append_entry(*this, w, out, error)) return true;
    out.resize(before);
    return false;
}

void CommandLogWriter::write_tables(std::vector<std::uint8_t>& out) const {
    Out o{out};
    o.put(static_cast<std::uint32_t>(types_.size()));
    for (const schema::Type* t : types_) write_type(*t, o);
    std::vector<std::pair<std::uint64_t, std::string_view>> texts;
    for (const std::uint64_t h : strings_)
        if (const std::string_view t = schema::intern_text(schema::StringId{h}); !t.empty()) texts.emplace_back(h, t);
    o.put(static_cast<std::uint32_t>(texts.size()));
    for (const auto& [h, t] : texts) { o.put(h); o.text(t); }
}

CommandLogReader::CommandLogReader() : s_(std::make_unique<State>()) {}
CommandLogReader::~CommandLogReader() = default;

bool CommandLogReader::read_tables(std::span<const std::uint8_t> tables, std::string& error) {
    auto s = std::make_unique<State>();
    std::string why;
    Parser ps{In{tables}, why, s->pw, {}};
    if (!ps.parse_types() || !ps.parse_strings() || (ps.in.pos != tables.size() && !ps.fail("the tables have bytes after their end"))) {
        error = "run log tables: " + (why.starts_with("snapshot: ") ? why.substr(10) : why);
        return false;
    }
    for (const StoredType& t : s->pw.types) {
        if (t.live == nullptr) { error = "run log: component type " + t.name + " is not registered in this build"; return false; }
        if (!t.exact) {
            error = "run log: component type " + t.name + " differs from this build's (log version " + std::to_string(t.version) + ", size " + std::to_string(t.size) +
                    "; build version " + std::to_string(t.live->version) + ", size " + std::to_string(t.live->size) + ")";
            return false;
        }
    }
    s->type_index = std::move(ps.type_index);
    s_ = std::move(s);
    return true;
}

bool SnapshotIo::parse_entry(const CommandLogReader::State& st, std::span<const std::uint8_t> bytes, ParsedEntry& pe, std::string& error) {
    std::string why;
    Parser ps{In{bytes}, why, st.pw, st.type_index};
    In& in = ps.in;
    auto fail = [&](std::string_view what) {
        error = "run log entry: " + (why.empty() ? std::string(what) : (why.starts_with("snapshot: ") ? why.substr(10) : why));
        return false;
    };
    const std::uint64_t nscopes = in.var(CommandBuffer::kMaxScopes);
    if (!in.ok || nscopes > in.left()) return fail("truncated");
    pe.counts.resize(static_cast<std::size_t>(nscopes));
    for (std::uint32_t& c : pe.counts) c = static_cast<std::uint32_t>(in.var(0xFFFFFFFFu));
    const std::uint64_t loose = in.var(nscopes);
    pe.loose = loose == 0 ? kNoScope : static_cast<std::uint32_t>(loose - 1);
    const std::uint64_t nsegs = in.var();
    if (!in.ok || nsegs > in.left() / 5) return fail("truncated");
    std::uint64_t total = 0;
    pe.segs.reserve(static_cast<std::size_t>(nsegs));
    for (std::uint64_t i = 0; i < nsegs; ++i) {
        CommandBuffer::Segment sg{};
        sg.key.epoch = static_cast<std::uint32_t>(in.var(0xFFFFFFFFu));
        sg.key.group = static_cast<std::uint32_t>(in.var(0xFFFFFFFFu));
        sg.key.item = in.var();
        sg.scope = static_cast<std::uint32_t>(in.var(0xFFFFFFFFu));
        const std::uint64_t count = in.var();
        if (!in.ok || count > in.left() || total + count > 0xFFFFFFFFu) return fail("truncated");
        if (sg.scope >= nscopes) return fail("a segment names a scope that was not allocated");
        sg.first = static_cast<std::uint32_t>(total);
        total += count;
        pe.segs.push_back(sg);
    }
    if (total > in.left()) return fail("truncated");
    pe.records.reserve(static_cast<std::size_t>(total));
    std::vector<std::uint32_t> creates(pe.counts.size(), 0);
    for (std::size_t s = 0; s < pe.segs.size(); ++s) {
        const std::uint32_t end = s + 1 < pe.segs.size() ? pe.segs[s + 1].first : static_cast<std::uint32_t>(total);
        for (std::uint32_t i = pe.segs[s].first; i < end; ++i) {
            const auto head = in.get<std::uint8_t>();
            if (!in.ok) return fail("truncated");
            const std::uint8_t op = head & kHeadOp;
            const bool flag = (head & kHeadFlag) != 0, placeholder = (head & kHeadPlaceholder) != 0;
            if ((head & ~(kHeadOp | kHeadFlag | kHeadPlaceholder)) != 0 || op > kMaxOp) return fail("a record has an unknown operation");
            const auto o = static_cast<CommandBuffer::Op>(op);
            if (flag && o != CommandBuffer::Op::Set && o != CommandBuffer::Op::Enable && o != CommandBuffer::Op::Shared && o != CommandBuffer::Op::EnableComponent)
                return fail("a record carries a flag its operation does not have");
            CommandBuffer::Record r{o, flag, Entity{}, 0, 0, 0, 0};
            if (o == CommandBuffer::Op::Create) {
                if (placeholder) return fail("a create names an entity");
                const std::uint32_t scope = pe.segs[s].scope;
                r.e = Entity{0xFFFFFFFFu - creates[scope]++, CommandBuffer::kPlaceholder | scope};
            } else if (placeholder) {
                const std::uint64_t scope = in.var(CommandBuffer::kMaxScopes - 1);
                const std::uint64_t number = in.var(0xFFFFFFFFu);
                r.e = Entity{0xFFFFFFFFu - static_cast<std::uint32_t>(number), CommandBuffer::kPlaceholder | static_cast<std::uint32_t>(scope)};
            } else {
                const std::uint64_t index = in.var(0xFFFFFFFFu);
                const std::uint64_t generation = in.var(CommandBuffer::kPlaceholder - 1);
                r.e = Entity{static_cast<std::uint32_t>(index), static_cast<std::uint32_t>(generation)};
            }
            if (!in.ok) return fail("an entity is truncated or out of range");
            auto type_at = [&](const StoredType*& t) {
                const std::uint64_t k = in.var(st.pw.types.size() == 0 ? 0 : st.pw.types.size() - 1);
                if (!in.ok || st.pw.types.empty()) return false;
                t = &st.pw.types[static_cast<std::size_t>(k)];
                return true;
            };
            const StoredType* t = nullptr;
            switch (o) {
                case CommandBuffer::Op::Create: {
                    const std::uint64_t count = in.var();
                    if (!in.ok || count > in.left()) return fail("a create's types are truncated");
                    r.data_offset = static_cast<std::uint32_t>(pe.data.size());
                    r.data_size = static_cast<std::uint32_t>(count * sizeof(TypeId));
                    for (std::uint64_t k = 0; k < count; ++k) {
                        if (!type_at(t)) return fail("a create names a type outside the tables");
                        const auto* p = reinterpret_cast<const std::uint8_t*>(&t->hash);
                        pe.data.insert(pe.data.end(), p, p + sizeof(TypeId));
                    }
                    break;
                }
                case CommandBuffer::Op::Destroy: case CommandBuffer::Op::Enable: break;
                case CommandBuffer::Op::Add: case CommandBuffer::Op::Remove: case CommandBuffer::Op::EnableComponent:
                    if (!type_at(t)) return fail("a record names a type outside the tables");
                    r.type = t->hash;
                    break;
                case CommandBuffer::Op::Set: {
                    if (!type_at(t)) return fail("a set names a type outside the tables");
                    r.type = t->hash;
                    // a value with buffers is an owned copy, a trivial one raw bytes
                    if (flag != !t->trivial) return fail("a set of " + t->name + (t->trivial ? " names an owned value" : " carries raw bytes of a type with buffers"));
                    if (flag) {
                        r.data_offset = static_cast<std::uint32_t>(pe.owned.size());
                        r.data_size = t->size;
                        pe.owned.emplace_back(t->live, in.pos);
                        if (!ps.skip_packed(*t, 0)) return fail("");
                    } else {
                        const std::uint64_t size = in.var(0xFFFFFFFFu);
                        const std::uint8_t* p = in.ok ? in.take(static_cast<std::size_t>(size)) : nullptr;
                        if (p == nullptr) return fail("a set's value is truncated");
                        r.data_offset = static_cast<std::uint32_t>(pe.data.size());
                        r.data_size = static_cast<std::uint32_t>(size);
                        pe.data.insert(pe.data.end(), p, p + size);
                    }
                    break;
                }
                case CommandBuffer::Op::Shared:
                    r.type = in.get<std::uint64_t>();
                    r.shared = in.get<std::uint64_t>();
                    if (!in.ok) return fail("a shared value is truncated");
                    break;
            }
            if (pe.data.size() > 0xFFFFFFFFu) return fail("the values exceed 4 GiB");
            pe.records.push_back(r);
        }
    }
    if (in.pos != bytes.size()) return fail("bytes after the entry's end");
    for (std::size_t sc = 0; sc < pe.counts.size(); ++sc)
        if (creates[sc] != pe.counts[sc]) return fail("a scope's placeholder count differs from the creates it recorded");
    return true;
}

bool CommandLogReader::check(std::span<const std::uint8_t> entry, std::string& error) const {
    SnapshotIo::ParsedEntry pe;
    return SnapshotIo::parse_entry(*s_, entry, pe, error);
}

bool CommandLogReader::apply(World& w, std::span<const std::uint8_t> entry, std::string& error) const {
    JAGE_PROFILE_ZONE("run-log-apply", "ecs");
    if (SnapshotIo::scoped(w)) { error = "run log: a CommandScope of the target world is open"; return false; }
    SnapshotIo::ParsedEntry pe;
    if (!SnapshotIo::parse_entry(*s_, entry, pe, error)) return false;
    SnapshotIo::install_entry(w, pe, entry);
    return true;
}

void discard_commands(World& w) { SnapshotIo::discard(w); }


std::shared_ptr<const Snapshot> Snapshot::open(std::vector<std::uint8_t> bytes, std::string& error) {
    if (bytes.size() < kSnapshotHeaderBytes) { error = "snapshot: shorter than its header (truncated)"; return nullptr; }
    if (std::memcmp(bytes.data(), kMagic, 8) != 0) { error = "snapshot: bad magic (not a JAGE world snapshot)"; return nullptr; }
    In in{bytes};
    in.pos = 8;
    const auto format = in.get<std::uint32_t>();
    const auto count = in.get<std::uint32_t>();
    const auto total = in.get<std::uint64_t>();
    const auto checksum = in.get<std::uint64_t>();
    if (format != kSnapshotFormat) { error = "snapshot: format version " + std::to_string(format) + " is not " + std::to_string(kSnapshotFormat); return nullptr; }
    if (total != bytes.size()) { error = "snapshot: " + std::to_string(bytes.size()) + " bytes where the header says " + std::to_string(total) + " (truncated or extended)"; return nullptr; }
    if (core::xxh64(bytes.data() + kSnapshotHeaderBytes, bytes.size() - kSnapshotHeaderBytes, kSnapshotChecksumSeed) != checksum) { error = "snapshot: checksum mismatch (corrupted)"; return nullptr; }
    if (count > (bytes.size() - kSnapshotHeaderBytes) / kSnapshotEntryBytes) { error = "snapshot: the section table is truncated"; return nullptr; }
    std::vector<Entry> entries;
    const std::uint64_t table_end = kSnapshotHeaderBytes + static_cast<std::uint64_t>(count) * kSnapshotEntryBytes;
    for (std::uint32_t i = 0; i < count; ++i) {
        Entry e{in.get<std::uint32_t>(), in.get<std::uint32_t>(), in.get<std::uint64_t>(), in.get<std::uint64_t>()};
        (void)in.get<std::uint64_t>();
        if (e.offset % 16 != 0 || e.offset < table_end || e.offset > bytes.size() || e.size > bytes.size() - e.offset) { error = "snapshot: a section lies outside the file"; return nullptr; }
        for (const Entry& o : entries) if (o.tag == e.tag) { error = "snapshot: a section is listed twice"; return nullptr; }
        entries.push_back(e);
    }
    return std::make_shared<const Snapshot>(Key{}, std::move(bytes), std::move(entries));
}

std::shared_ptr<const Snapshot> Snapshot::read_file(std::string_view path, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) { error = "snapshot: cannot read " + std::string(path); return nullptr; }
    return open(std::move(bytes), error);
}

std::span<const std::uint8_t> Snapshot::section(std::uint32_t tag) const noexcept JAGE_LIFETIMEBOUND {
    for (const Entry& e : entries_) if (e.tag == tag) return std::span<const std::uint8_t>(bytes_).subspan(static_cast<std::size_t>(e.offset), static_cast<std::size_t>(e.size));
    return {};
}
bool Snapshot::has(std::uint32_t tag) const noexcept {
    for (const Entry& e : entries_) if (e.tag == tag) return true;
    return false;
}
std::uint32_t Snapshot::section_version(std::uint32_t tag) const noexcept {
    for (const Entry& e : entries_) if (e.tag == tag) return e.version;
    return 0;
}
bool Snapshot::write_file(std::string_view path, std::string& error) const {
    if (platform::write_file(path, bytes_)) return true;
    error = "snapshot: cannot write " + std::string(path);
    return false;
}

std::vector<std::uint8_t> build_snapshot(std::span<const SnapshotSection> sections) {
    std::vector<std::uint8_t> out;
    Out o{out};
    o.bytes(kMagic, 8);
    o.put(kSnapshotFormat);
    o.put(static_cast<std::uint32_t>(sections.size()));
    o.put(std::uint64_t{0});  // total, patched below
    o.put(std::uint64_t{0});  // checksum, patched below
    std::uint64_t offset = kSnapshotHeaderBytes + sections.size() * kSnapshotEntryBytes;
    for (const SnapshotSection& s : sections) {
        offset = (offset + 15) & ~std::uint64_t{15};
        o.put(s.tag);
        o.put(s.version);
        o.put(offset);
        o.put(static_cast<std::uint64_t>(s.bytes.size()));
        o.put(std::uint64_t{0});
        offset += s.bytes.size();
    }
    for (const SnapshotSection& s : sections) {
        o.align16();
        o.bytes(s.bytes.data(), s.bytes.size());
    }
    const std::uint64_t total = out.size();
    std::memcpy(out.data() + 16, &total, 8);
    const std::uint64_t checksum = core::xxh64(out.data() + kSnapshotHeaderBytes, out.size() - kSnapshotHeaderBytes, kSnapshotChecksumSeed);
    std::memcpy(out.data() + 24, &checksum, 8);
    return out;
}

bool capture_world(const World& w, std::vector<std::uint8_t>& section, std::string& error) { return SnapshotIo::capture(w, section, error); }

namespace {
std::array<SnapshotSectionHooks, kMaxSnapshotSections> g_sections{};
unsigned g_section_count = 0;

bool check_sections(const Snapshot& s, std::string& error) {
    for (unsigned i = 0; i < g_section_count; ++i) {
        const SnapshotSectionHooks& h = g_sections[i];
        if (h.check != nullptr && !h.check(s.section(h.tag), s.section_version(h.tag), error)) return false;
    }
    return true;
}

void restore_sections(World& w, const Snapshot& s) {
    for (unsigned i = 0; i < g_section_count; ++i)
        if (g_sections[i].restore != nullptr) g_sections[i].restore(w, s.section(g_sections[i].tag), s.section_version(g_sections[i].tag));
}
}  // namespace

void register_snapshot_section(const SnapshotSectionHooks& hooks) {
    if (hooks.tag == 0 || hooks.tag == kWorldSection) { core::emit(core::Severity::Error, "ecs", "register_snapshot_section: tag 0 and WRLD are the world's"); return; }
    for (unsigned i = 0; i < g_section_count; ++i)
        if (g_sections[i].tag == hooks.tag) { core::emit(core::Severity::Error, "ecs", "register_snapshot_section: the tag is registered already"); return; }
    if (g_section_count == kMaxSnapshotSections) { core::emit(core::Severity::Fatal, "ecs", "register_snapshot_section: no room for another section"); return; }
    unsigned at = g_section_count++;
    for (; at > 0 && g_sections[at - 1].tag > hooks.tag; --at) g_sections[at] = g_sections[at - 1];
    g_sections[at] = hooks;
}

bool capture_sections(const World& w, std::vector<SnapshotSection>& sections, std::string& error) {
    for (unsigned i = 0; i < g_section_count; ++i) {
        const SnapshotSectionHooks& h = g_sections[i];
        if (h.capture == nullptr) continue;
        SnapshotSection s{h.tag, h.version, {}};
        if (!h.capture(w, s.bytes, error)) return false;
        if (!s.bytes.empty()) sections.push_back(std::move(s));
    }
    return true;
}

bool capture(const World& w, std::vector<std::uint8_t>& out, std::string& error) {
    std::vector<SnapshotSection> sections(1, SnapshotSection{kWorldSection, kWorldSectionVersion, {}});
    if (!capture_world(w, sections.front().bytes, error) || !capture_sections(w, sections, error)) return false;
    out = build_snapshot(sections);
    return true;
}

bool restore(World& w, const Snapshot& s, std::string& error) {
    if (!check_sections(s, error) || !SnapshotIo::restore(w, s, error, nullptr)) return false;
    restore_sections(w, s);
    return true;
}

bool fork(World& w, const std::shared_ptr<const Snapshot>& s, std::string& error) {
    if (s == nullptr) { error = "snapshot: none to fork"; return false; }
    if (!check_sections(*s, error) || !SnapshotIo::restore(w, *s, error, &s)) return false;
    restore_sections(w, *s);
    return true;
}

WorldMemory memory_use(const World& w) { return SnapshotIo::memory(w); }

void set_world_command_extension(WorldCommandExtension fn) noexcept { g_world_extension = fn; }
WorldCommandExtension world_command_extension() noexcept { return g_world_extension; }

}  // namespace jage::ecs
