// Baked chunks: archetype chunk images keyed by type hash and layout fingerprint, the migration fallback.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "stored_fields.hpp"
#include "text_fields.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/baked_image.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/schema/intern.hpp"

namespace jage::ecs {
namespace {

constexpr char kMagic[8] = {'J', 'A', 'G', 'E', 'C', 'H', 'N', 'K'};
constexpr std::uint32_t kBakeVersion = 2;
constexpr std::uint32_t kBakeVersionBits = 3;  // version 2 plus the enable bits of enableable columns, written when a world has them
constexpr std::uint32_t kBakeVersionTexts = 4;  // version 3 plus the texts of the names in the images, written when they hold one
constexpr std::size_t kSaidText = 100;          // bytes of a name's text in a message
constexpr unsigned kMaxDepth = 32;
constexpr std::uint8_t kMaxKind = static_cast<std::uint8_t>(schema::Kind::LocalizedAsset);

struct Writer {
    std::vector<std::uint8_t>& out;
    template <typename T> void put(const T& v) { const auto* p = reinterpret_cast<const std::uint8_t*>(&v); out.insert(out.end(), p, p + sizeof(T)); }
    void bytes(const void* p, std::size_t n) { if (n != 0) { const auto* b = static_cast<const std::uint8_t*>(p); out.insert(out.end(), b, b + n); } }
    void text(std::string_view s) { put(static_cast<std::uint32_t>(s.size())); bytes(s.data(), s.size()); }
    void align16() { out.resize((out.size() + 15) & ~std::size_t{15}, 0); }
};

struct Reader {
    std::span<const std::uint8_t> in;
    std::size_t pos = 0;
    bool ok = true;
    template <typename T> T get() {
        T v{};
        if (!ok || sizeof(T) > in.size() - pos) { ok = false; return v; }
        std::memcpy(&v, in.data() + pos, sizeof(T));
        pos += sizeof(T);
        return v;
    }
    std::size_t skip(std::size_t n) {
        if (!ok || n > in.size() - pos) { ok = false; return 0; }
        const std::size_t at = pos;
        pos += n;
        return at;
    }
    bool text(std::string& s) {
        const auto n = get<std::uint32_t>();
        const std::size_t at = skip(n);
        if (!ok) return false;
        s.assign(reinterpret_cast<const char*>(in.data() + at), n);
        return true;
    }
    bool text(std::string_view& s) {
        const auto n = get<std::uint32_t>();
        const std::size_t at = skip(n);
        if (ok) s = std::string_view(reinterpret_cast<const char*>(in.data() + at), n);
        return ok;
    }
    void align16() {
        const std::size_t a = (pos + 15) & ~std::size_t{15};
        if (a > in.size()) ok = false;
        else pos = a;
    }
};

// Every column type of the file and the structs nested in it, in first-use order.
struct TypeTable {
    std::vector<const schema::Type*> types;
    std::map<std::uint64_t, std::uint32_t> index;
    void add(const schema::Type* t) {
        if (t == nullptr || index.contains(t->hash)) return;
        index.emplace(t->hash, static_cast<std::uint32_t>(types.size()));
        types.push_back(t);
        for (const schema::Field& f : t->fields)
            if (f.kind == schema::Kind::Struct || (f.kind == schema::Kind::Buffer && f.element == schema::Kind::Struct)) add(schema::find_type(f.type));
    }
};

void write_type(const schema::Type& t, Writer& o) {
    o.put(t.hash);
    o.put(t.version);
    o.put(t.size);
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
        o.put(f.inline_capacity);
        o.put(f.type);
    }
}

struct StoredField {
    std::string name;
    schema::Kind kind{}, element{};
    std::uint32_t offset = 0, size = 0, count = 1, element_size = 0, inline_capacity = 0;
    std::uint64_t type = 0;
};
struct StoredType {
    std::uint64_t hash = 0;
    std::uint32_t version = 0, size = 0;
    std::string name;
    std::vector<StoredField> fields;
};

struct Column {
    TypeId type = 0;
    std::uint64_t fingerprint = 0;
    std::uint32_t size = 0, offset = 0;
    const StoredType* stored = nullptr;
    const schema::Type* live = nullptr;
};
struct ParsedChunk {
    std::uint32_t count = 0;
    std::size_t ids = 0, enabled = 0;
    std::vector<std::pair<std::uint32_t, std::size_t>> bits;  // per enableable column: its index and the offset of its words
    std::size_t image = 0, overflow = 0, overflow_size = 0;
    std::vector<std::pair<std::size_t, std::uint32_t>> cells;  // JSON rows: offset and length, row-major
};
struct ParsedArchetype {
    std::vector<Column> columns;
    std::vector<SharedValue> shared;
    std::uint32_t capacity = 0;
    bool image = false;
    bool migrate = false;
    std::vector<ParsedChunk> chunks;
};
struct Parsed {
    std::map<std::uint64_t, StoredType> types;
    std::vector<schema::HashedText> texts;  // in the file's bytes, ascending by hash
    std::set<std::uint64_t> named;          // of an older file, which has no texts: its types that hold a name
    std::vector<ParsedArchetype> archetypes;
    bool migrate = false;
};

bool fail(std::string why) {
    core::emit(core::Severity::Error, "ecs", "baked chunks: " + why);
    return false;
}

// The fields one value of a stored type holds, its structs' included, and how many structs lie one inside another in it.
struct Held {
    std::uint64_t fields = 0;
    unsigned depth = 0;
    bool counted = false;
};

// False for a type no value can have: a walk through its structs would leave the value, not end, or take as good as forever.
bool count_held(const Parsed& p, const StoredType& t, std::map<std::uint64_t, Held>& held, unsigned level = 0) {
    const auto too_deep = [&t] { return fail("type " + t.name + " is part of more than " + std::to_string(kMaxDepth) + " structs one inside another"); };
    if (level > kMaxDepth) return too_deep();
    const auto [at, added] = held.try_emplace(t.hash);
    Held& h = at->second;
    if (!added) return h.counted || fail("type " + t.name + " contains itself");
    for (const StoredField& f : t.fields) {
        const bool buffer = f.kind == schema::Kind::Buffer;
        const std::uint64_t n = buffer ? f.inline_capacity : f.count;
        const auto nested = (buffer ? f.element : f.kind) == schema::Kind::Struct ? p.types.find(f.type) : p.types.end();
        if (nested != p.types.end() && nested->second.size != (buffer ? f.element_size : f.size)) return fail("type " + t.name + " nests a struct of another size in its field " + f.name);
        if (nested == p.types.end() || n == 0) {
            ++h.fields;
        } else {
            if (!count_held(p, nested->second, held, level + 1)) return false;
            const Held& in = held[f.type];
            h.fields += n * in.fields;
            h.depth = std::max(h.depth, in.depth + 1);
        }
        if (h.depth > kMaxDepth) return too_deep();
        if (h.fields > t.size) return fail("type " + t.name + " has more fields than bytes");
    }
    h.counted = true;
    return true;
}

// The stored types that hold a name, by themselves or in a struct of theirs.
std::set<std::uint64_t> types_with_names(const Parsed& p) {
    std::set<std::uint64_t> named;
    bool grew = true;
    for (unsigned pass = 0; grew && pass <= kMaxDepth + 1; ++pass) {  // a buffer in the row, then the structs of its element
        grew = false;
        for (const auto& [hash, t] : p.types) {
            if (named.contains(hash)) continue;
            const bool holds = std::any_of(t.fields.begin(), t.fields.end(), [&named](const StoredField& f) {
                const schema::Kind kind = f.kind == schema::Kind::Buffer ? f.element : f.kind;
                return detail::holds_text(kind) || (kind == schema::Kind::Struct && named.contains(f.type));
            });
            if (holds) { named.insert(hash); grew = true; }
        }
    }
    return named;
}

// What a file is read for: its rows; its rows with the names taken before; its names alone, whatever types this process has.
enum class ParseFor : std::uint8_t { Rows, NamedRows, Names };

bool parse(std::span<const std::uint8_t> bytes, Parsed& p, ParseFor what = ParseFor::Rows) {
    Reader rd{bytes};
    const std::size_t m = rd.skip(8);
    if (!rd.ok || std::memcmp(bytes.data() + m, kMagic, 8) != 0) return fail("bad magic");
    const auto version = rd.get<std::uint32_t>();
    if (version < kBakeVersion || version > kBakeVersionTexts) return fail("format version " + std::to_string(version) + " is not " + std::to_string(kBakeVersion) + " to " + std::to_string(kBakeVersionTexts) + " (bake the source again)");
    const auto ntypes = rd.get<std::uint32_t>();
    if (!rd.ok || ntypes > bytes.size() / 24) return fail("truncated");
    for (std::uint32_t i = 0; i < ntypes; ++i) {
        StoredType t;
        t.hash = rd.get<std::uint64_t>();
        t.version = rd.get<std::uint32_t>();
        t.size = rd.get<std::uint32_t>();
        if (!rd.text(t.name)) return fail("truncated");
        const auto nf = rd.get<std::uint32_t>();
        if (!rd.ok || nf > (bytes.size() - rd.pos) / 36) return fail("truncated");
        t.fields.resize(nf);
        for (StoredField& f : t.fields) {
            if (!rd.text(f.name)) return fail("truncated");
            const auto kind = rd.get<std::uint8_t>(), element = rd.get<std::uint8_t>();
            (void)rd.get<std::uint16_t>();
            f.offset = rd.get<std::uint32_t>();
            f.size = rd.get<std::uint32_t>();
            f.count = rd.get<std::uint32_t>();
            f.element_size = rd.get<std::uint32_t>();
            f.inline_capacity = rd.get<std::uint32_t>();
            f.type = rd.get<std::uint64_t>();
            if (!rd.ok) return fail("truncated");
            if (kind > kMaxKind || element > kMaxKind) return fail("type " + t.name + " has a field of an unknown kind");
            f.kind = static_cast<schema::Kind>(kind);
            f.element = static_cast<schema::Kind>(element);
            const std::uint64_t extent = std::uint64_t{f.offset} + std::uint64_t{f.size} * f.count;
            if (f.count == 0 || extent > t.size) return fail("type " + t.name + " has a field outside its size");
            if (f.kind == schema::Kind::Buffer && (f.element_size == 0 || std::uint64_t{schema::kBufferHeaderBytes} + std::uint64_t{f.inline_capacity} * f.element_size > f.size))
                return fail("type " + t.name + " has a buffer whose inline elements do not fit it");
            if (const std::string_view fault = detail::field_fault(f.kind, f.size, f.element, f.element_size); !fault.empty()) return fail("type " + t.name + " has " + std::string(fault) + " in its field " + f.name);
        }
        if (t.hash != core::fnv1a64(t.name)) return fail("type " + t.name + " carries a hash that is not its name's");
        if (!p.types.emplace(t.hash, std::move(t)).second) return fail("a type is listed twice");
    }
    if (what != ParseFor::NamedRows) {
        std::map<std::uint64_t, Held> held;
        for (const auto& entry : p.types) if (!count_held(p, entry.second, held)) return false;
    }
    if (version == kBakeVersionTexts) {
        const auto ntexts = rd.get<std::uint32_t>();
        if (!rd.ok || ntexts > (bytes.size() - rd.pos) / 12) return fail("truncated");
        if (what != ParseFor::NamedRows) p.texts.reserve(ntexts);
        for (std::uint32_t i = 0; i < ntexts; ++i) {
            schema::HashedText t;
            t.hash = rd.get<std::uint64_t>();
            if (!rd.text(t.text)) return fail("truncated");
            if (what == ParseFor::NamedRows) continue;
            if (t.hash <= (p.texts.empty() ? std::uint64_t{0} : p.texts.back().hash)) return fail("the names' texts are not sorted");
            if (t.text.empty() || core::fnv1a64(t.text) != t.hash) return fail("a name's text does not hash to its id");
            p.texts.push_back(t);
        }
    } else if (what != ParseFor::NamedRows) {
        p.named = types_with_names(p);
    }
    if (what == ParseFor::Names && p.named.empty()) return true;
    const auto narch = rd.get<std::uint32_t>();
    if (!rd.ok || narch > (bytes.size() - rd.pos) / 16) return fail("truncated");
    p.archetypes.resize(narch);
    for (ParsedArchetype& a : p.archetypes) {
        const auto ncol = rd.get<std::uint32_t>();
        if (!rd.ok || ncol > (bytes.size() - rd.pos) / 24) return fail("truncated");
        a.columns.resize(ncol);
        for (Column& c : a.columns) {
            c.type = rd.get<TypeId>();
            if (&c != a.columns.data() && c.type <= (&c - 1)->type) return fail("an archetype's column types are not ascending");
            c.fingerprint = rd.get<std::uint64_t>();
            c.size = rd.get<std::uint32_t>();
            c.offset = rd.get<std::uint32_t>();
            if (!rd.ok) return fail("truncated");
            const auto it = p.types.find(c.type);
            if (it == p.types.end() || it->second.size != c.size) return fail("a column names no type of the type table");
            c.stored = &it->second;
            if (what == ParseFor::Names) continue;
            c.live = schema::find_type(c.type);
            if (c.live == nullptr) return fail("component type " + it->second.name + " is not registered in this process");
            if (it->second.version > c.live->version) return fail("component type " + it->second.name + " is version " + std::to_string(it->second.version) + " in the file and only " + std::to_string(c.live->version) + " here");
            if (c.fingerprint != schema::layout_fingerprint(*c.live) || it->second.version != c.live->version) a.migrate = true;
        }
        const auto nshared = rd.get<std::uint32_t>();
        if (!rd.ok || nshared > (bytes.size() - rd.pos) / 16) return fail("truncated");
        for (std::uint32_t k = 0; k < nshared; ++k) {
            const TypeId t = rd.get<TypeId>();
            if (k && t <= a.shared.back().type) return fail("shared types are repeated or out of order");
            a.shared.push_back(SharedValue{t, rd.get<std::uint64_t>()});
        }
        a.capacity = rd.get<std::uint32_t>();
        a.image = rd.get<std::uint32_t>() != 0;
        const auto nchunks = rd.get<std::uint32_t>();
        if (!rd.ok || nchunks > (bytes.size() - rd.pos) / 4 + 1) return fail("truncated");
        if (a.capacity == 0 || a.capacity > 0xFFFFu + 1) return fail("an archetype's capacity is out of range");
        for (const Column& c : a.columns)
            if (std::uint64_t{c.offset} + std::uint64_t{c.size} * a.capacity > kChunkSize) return fail("a column lies outside the chunk");
        a.chunks.resize(nchunks);
        const std::size_t words = (std::size_t{a.capacity} + 63) / 64;
        for (ParsedChunk& c : a.chunks) {
            c.count = rd.get<std::uint32_t>();
            if (!rd.ok || c.count > a.capacity) return fail("a chunk holds more rows than its capacity");
            c.ids = rd.skip(std::size_t{c.count} * 8);
            c.enabled = rd.skip(words * 8);
            if (version >= kBakeVersionBits) {
                const auto nbits = rd.get<std::uint32_t>();
                if (!rd.ok || nbits > a.columns.size()) return fail("a chunk names more enable bit arrays than columns");
                for (std::uint32_t b = 0; b < nbits; ++b) {
                    const auto k = rd.get<std::uint32_t>();
                    if (!rd.ok || k >= a.columns.size() || (b != 0 && k <= c.bits.back().first)) return fail("a chunk's enable bits name no column or are not sorted");
                    if (what != ParseFor::Names && !a.columns[k].live->enableable && a.columns[k].stored->version == a.columns[k].live->version) return fail("component type " + a.columns[k].stored->name + " carries enable bits but is not enableable in this registry");
                    c.bits.emplace_back(k, rd.skip(words * 8));
                }
            }
            if (a.image) {
                const auto overflow = rd.get<std::uint64_t>();
                rd.align16();
                c.image = rd.skip(kChunkSize);
                if (!rd.ok || overflow > bytes.size() - rd.pos) return fail("truncated");
                c.overflow_size = static_cast<std::size_t>(overflow);
                c.overflow = rd.skip(c.overflow_size);
            } else {
                for (std::uint32_t r = 0; r < c.count; ++r)
                    for (std::size_t k = 0; k < a.columns.size(); ++k) {
                        const auto len = rd.get<std::uint32_t>();
                        const std::size_t at = rd.skip(len);
                        if (!rd.ok) return fail("truncated");
                        c.cells.emplace_back(at, len);
                    }
            }
            if (!rd.ok) return fail("truncated");
        }
        p.migrate = p.migrate || a.migrate;
    }
    if (!rd.ok) return fail("truncated");
    return true;
}

// Rewrites entity references in a struct instance through the baked-id table.
void remap_refs(const schema::Type& t, void* data, const std::unordered_map<std::uint64_t, Entity>& table) {
    for (const schema::Field& f : t.fields) {
        void* p = schema::field_ptr(data, f);
        auto remap_one = [&](void* cell, schema::Kind kind, std::uint64_t nested) {
            if (kind == schema::Kind::EntityRef) {
                auto* r = static_cast<schema::EntityRef*>(cell);
                const auto it = table.find(r->id);
                r->id = it == table.end() ? 0 : it->second.id();
            } else if (kind == schema::Kind::Struct) {
                if (const schema::Type* n = schema::find_type(nested)) remap_refs(*n, cell, table);
            }
        };
        if (f.kind == schema::Kind::Buffer) {
            const std::size_t n = f.buffer_size(p);
            char* base = static_cast<char*>(f.buffer_data(p));
            for (std::size_t i = 0; i < n; ++i) remap_one(base + i * f.element_size, f.element, f.type);
        } else {
            for (std::uint32_t i = 0; i < f.count; ++i) remap_one(static_cast<char*>(p) + i * f.size, f.kind, f.type);
        }
    }
}

// The JSON of one scalar through the schema writer, so enum names and reference texts follow the live rules.
core::json::Value scalar_json(const StoredField& f, schema::Kind kind, std::uint32_t size, const std::uint8_t* p) {
    alignas(16) std::uint8_t local[64] = {};
    if (size > sizeof local) return core::json::Value(nullptr);
    std::memcpy(local, p, size);
    schema::Type one;
    one.name = "baked";
    schema::Field fd;
    fd.name = "v";
    fd.kind = kind;
    fd.size = size;
    fd.type = f.type;
    one.fields.push_back(fd);
    one.size = size;
    core::json::Value object = schema::to_json(one, local);
    const core::json::Value* v = object.find("v");
    return v != nullptr ? *v : core::json::Value(nullptr);
}

// Reads the overflowed buffers of one image cell in field order.
struct Overflow {
    std::span<const std::uint8_t> bytes;
    std::size_t pos = 0;
    const std::uint8_t* take(std::uint64_t n) {
        if (n > bytes.size() - pos) return nullptr;
        const std::uint8_t* p = bytes.data() + pos;
        pos += static_cast<std::size_t>(n);
        return p;
    }
};

// A stored image value as the JSON its stored version wrote; from_json then climbs the migration ladder.
bool stored_json(const Parsed& p, const StoredType& t, const std::uint8_t* row, Overflow& ov, core::json::Value& out, unsigned depth) {
    if (depth > kMaxDepth) return false;
    out = core::json::Object{};
    if (t.version > 1) out.set("$v", static_cast<std::int64_t>(t.version));
    const auto element = [&](const StoredField& f, schema::Kind kind, std::uint32_t size, const std::uint8_t* at, core::json::Value& v) {
        if (kind != schema::Kind::Struct) { v = scalar_json(f, kind, size, at); return true; }
        const auto nested = p.types.find(f.type);
        if (nested == p.types.end()) { v = core::json::Value(nullptr); return true; }
        return stored_json(p, nested->second, at, ov, v, depth + 1);
    };
    for (const StoredField& f : t.fields) {
        const std::uint8_t* fp = row + f.offset;
        if (f.kind == schema::Kind::Buffer) {
            schema::BufferHeader h;
            std::memcpy(&h, fp, sizeof h);
            const std::uint8_t* data = fp + schema::kBufferHeaderBytes;
            if (h.size > f.inline_capacity) data = ov.take(std::uint64_t{h.size} * f.element_size);
            if (data == nullptr) return false;
            core::json::Array a;
            for (std::uint32_t i = 0; i < h.size; ++i) {
                core::json::Value v;
                if (!element(f, f.element, f.element_size, data + std::size_t{i} * f.element_size, v)) return false;
                a.push_back(std::move(v));
            }
            out.set(f.name, core::json::Value(std::move(a)));
        } else if (f.count > 1) {
            core::json::Array a;
            for (std::uint32_t i = 0; i < f.count; ++i) {
                core::json::Value v;
                if (!element(f, f.kind, f.size, fp + std::size_t{i} * f.size, v)) return false;
                a.push_back(std::move(v));
            }
            out.set(f.name, core::json::Value(std::move(a)));
        } else {
            core::json::Value v;
            if (!element(f, f.kind, f.size, fp, v)) return false;
            out.set(f.name, std::move(v));
        }
    }
    return true;
}

// The overflow bytes the buffer headers of an image claim, in bake order, UINT64_MAX for more; `starts` gets each (column, row) start.
std::uint64_t claimed_overflow(const ParsedArchetype& pa, const std::uint8_t* image, std::uint32_t count, std::vector<std::size_t>* starts) {
    std::uint64_t at = 0;
    for (std::size_t k = 0; k < pa.columns.size(); ++k)
        for (std::uint32_t r = 0; r < count; ++r) {
            if (starts != nullptr) starts->push_back(static_cast<std::size_t>(at));
            for (const StoredField& f : pa.columns[k].stored->fields) {
                if (f.kind != schema::Kind::Buffer || f.inline_capacity == 0) continue;
                schema::BufferHeader h;
                std::memcpy(&h, image + pa.columns[k].offset + std::size_t{pa.columns[k].size} * r + f.offset, sizeof h);
                if (h.size <= f.inline_capacity) continue;
                const std::uint64_t more = std::uint64_t{h.size} * f.element_size;
                at = more > UINT64_MAX - at ? UINT64_MAX : at + more;
            }
        }
    return at;
}

// Calls `visit` with the hash of every name of a stored image value; false for one that lies past its value.
template <typename Visit> bool stored_names(const Parsed& p, const StoredType& t, const std::uint8_t* row, Overflow& ov, const Visit& visit, unsigned depth = 0) {
    if (depth > kMaxDepth) return true;
    for (const StoredField& f : t.fields) {
        const bool buffer = f.kind == schema::Kind::Buffer;
        const schema::Kind kind = buffer ? f.element : f.kind;
        const std::uint8_t* at = row + f.offset;
        std::size_t n = f.count;
        const std::size_t step = buffer ? f.element_size : f.size;
        if (buffer) {
            if (depth != 0 || f.inline_capacity == 0) continue;  // an image holds its buffers in the rows' own fields
            schema::BufferHeader h;
            std::memcpy(&h, at, sizeof h);
            n = h.size;
            at = h.size > f.inline_capacity ? ov.take(std::uint64_t{h.size} * f.element_size) : at + schema::kBufferHeaderBytes;
            if (at == nullptr) return false;
        }
        if (detail::holds_text(kind)) {
            if (step < sizeof(std::uint64_t)) return false;
            for (std::size_t i = 0; i < n; ++i) {
                std::uint64_t hash = 0;
                std::memcpy(&hash, at + i * step, sizeof hash);
                if (hash != 0) visit(hash);
            }
        } else if (kind == schema::Kind::Struct && p.named.contains(f.type)) {
            const StoredType& nested = p.types.find(f.type)->second;
            if (nested.size > step) return false;
            for (std::size_t i = 0; i < n; ++i) if (!stored_names(p, nested, at + i * step, ov, visit, depth + 1)) return false;
        }
    }
    return true;
}

// An older file says no name's text: refused with the first name nobody in this process has said.
bool older_names_known(std::span<const std::uint8_t> bytes, const Parsed& p) {
    std::set<std::uint64_t> known;
    for (const ParsedArchetype& pa : p.archetypes) {
        if (!pa.image || std::none_of(pa.columns.begin(), pa.columns.end(), [&p](const Column& c) { return p.named.contains(c.type); })) continue;
        for (const ParsedChunk& pc : pa.chunks) {
            const std::uint8_t* image = bytes.data() + pc.image;
            std::vector<std::size_t> starts;
            if (claimed_overflow(pa, image, pc.count, &starts) != pc.overflow_size) return fail("an image's overflow block does not match its buffers");
            for (std::size_t k = 0; k < pa.columns.size(); ++k) {
                const Column& c = pa.columns[k];
                if (!p.named.contains(c.type)) continue;
                for (std::uint32_t r = 0; r < pc.count; ++r) {
                    Overflow ov{bytes.subspan(pc.overflow, pc.overflow_size), starts[k * pc.count + r]};
                    bool all = true;
                    const bool read = stored_names(p, *c.stored, image + c.offset + std::size_t{c.size} * r, ov, [&](std::uint64_t hash) {
                        if (known.contains(hash)) return;
                        if (schema::intern_text(schema::StringId{hash}).empty()) all = false;
                        else known.insert(hash);
                    });
                    if (!read) return fail("a name of " + c.stored->name + " lies past its value");
                    if (!all) return fail("a row of " + c.stored->name + " holds a name whose text neither this older file nor this process has (bake the source again)");
                }
            }
        }
    }
    return true;
}

// The names of a parsed file, checked and in this process's table before a row of it is in a world.
bool take_names(std::span<const std::uint8_t> bytes, const Parsed& p) {
    if (const schema::HashedText* t = schema::intern_texts(p.texts))
        return fail("the name \"" + std::string(t->text.substr(0, core::utf8_prefix(t->text, kSaidText))) + "\" has the hash of another text of this process");
    return p.named.empty() || older_names_known(bytes, p);
}

// Buffer fields of a relocatable column: the ones whose elements may sit inline in an image.
template <typename Fn> void each_inline_buffer(const schema::Type& t, Fn&& fn) {
    for (const schema::Field& f : t.fields)
        if (f.kind == schema::Kind::Buffer && f.inline_capacity != 0) fn(f);
}

}  // namespace

struct BakedIo {
    // heap pointers cleared, overflowed elements moved behind the image, elements of short heap buffers moved inline
    static void normalise(const Archetype& a, std::uint32_t count, std::uint8_t* image, std::vector<std::uint8_t>& overflow) {
        for (const Archetype::Column& c : a.columns_) {
            if (c.trivial) continue;
            for (std::uint32_t r = 0; r < count; ++r)
                each_inline_buffer(*c.schema, [&](const schema::Field& f) {
                    std::uint8_t* cell = image + c.offset + std::size_t{c.size} * r + f.offset;
                    schema::BufferHeader h;
                    std::memcpy(&h, cell, sizeof h);
                    std::uint8_t* inl = cell + schema::kBufferHeaderBytes;
                    const std::size_t inline_bytes = std::size_t{f.inline_capacity} * f.element_size, n = std::size_t{h.size} * f.element_size;
                    if (h.heap != nullptr) {
                        const auto* elems = static_cast<const std::uint8_t*>(h.heap);
                        if (h.size > f.inline_capacity) overflow.insert(overflow.end(), elems, elems + n);
                        else std::memcpy(inl, elems, n);
                    }
                    if (h.size > f.inline_capacity) std::memset(inl, 0, inline_bytes);
                    else std::memset(inl + n, 0, inline_bytes - n);
                    h.heap = nullptr;
                    h.capacity = f.inline_capacity;
                    std::memcpy(cell, &h, sizeof h);
                });
        }
    }

    // One Warning per component field whose names nobody in this process has said: whoever reads the bake finds them empty.
    static void warn_unsaid(const World& w, const std::set<std::uint64_t>& unsaid) {
        std::map<std::string, std::size_t> fields;
        for (const auto& a : w.archetypes_)
            for (const Archetype::Column& c : a->columns_) {
                if (!detail::has_strings(*c.schema)) continue;
                for (const schema::Field& f : c.schema->fields)
                    for (const auto& ch : a->chunks_)
                        for (std::uint32_t r = 0; r < ch->count; ++r)
                            detail::visit_texts(f, ch->data + c.offset + std::size_t{c.size} * r + f.offset, [&](std::uint64_t hash) {
                                if (unsaid.contains(hash)) ++fields[std::string(c.schema->name) + "." + std::string(f.name)];
                            });
            }
        for (const auto& [field, names] : fields)
            core::emit(core::Severity::Warning, "ecs", "baked chunks: " + field + " holds " + std::to_string(names) + (names == 1 ? " name" : " names") + " by a hash whose text this process does not know: empty for whoever reads the bake (intern the text)");
    }

    static std::vector<std::uint8_t> bake(const World& w) {
        JAGE_PROFILE_ZONE("ecs.bake", "ecs");
        std::vector<std::uint8_t> out;
        Writer wr{out};
        wr.bytes(kMagic, 8);
        bool bits = false;
        for (const auto& a : w.archetypes_) bits = bits || a->enableable_ != 0;
        // a row holds a name by its hash alone: another process knows the text from the file; a JSON row has it written out
        std::set<std::uint64_t> names, written_out, unsaid;
        for (const auto& a : w.archetypes_)
            for (const Archetype::Column& c : a->columns_) {
                if (!detail::has_strings(*c.schema)) continue;
                for (const auto& ch : a->chunks_)
                    for (std::uint32_t r = 0; r < ch->count; ++r) detail::collect_strings(*c.schema, ch->data + c.offset + std::size_t{c.size} * r, a->relocatable_ ? names : written_out);
            }
        std::vector<schema::HashedText> texts;
        for (const std::uint64_t h : names) {
            if (const std::string_view t = schema::intern_text(schema::StringId{h}); !t.empty()) texts.push_back({h, t});
            else unsaid.insert(h);
        }
        for (const std::uint64_t h : written_out) if (!names.contains(h) && schema::intern_text(schema::StringId{h}).empty()) unsaid.insert(h);
        if (!unsaid.empty()) warn_unsaid(w, unsaid);
        const bool named = !names.empty();
        bits = bits || named;
        wr.put(named ? kBakeVersionTexts : bits ? kBakeVersionBits : kBakeVersion);
        TypeTable table;
        for (const auto& a : w.archetypes_) for (const Archetype::Column& c : a->columns_) table.add(c.schema);
        wr.put(static_cast<std::uint32_t>(table.types.size()));
        for (const schema::Type* t : table.types) write_type(*t, wr);
        if (named) {
            wr.put(static_cast<std::uint32_t>(texts.size()));
            for (const schema::HashedText& t : texts) { wr.put(t.hash); wr.text(t.text); }
        }
        wr.put(static_cast<std::uint32_t>(w.archetypes_.size()));
        std::vector<std::uint8_t> image(kChunkSize), overflow;
        for (const auto& a : w.archetypes_) {
            wr.put(static_cast<std::uint32_t>(a->columns_.size()));
            for (const Archetype::Column& c : a->columns_) { wr.put(c.type); wr.put(schema::layout_fingerprint(*c.schema)); wr.put(c.size); wr.put(c.offset); }
            wr.put(static_cast<std::uint32_t>(a->shared_.size()));
            for (const SharedValue& s : a->shared_) { wr.put(s.type); wr.put(s.value); }
            wr.put(a->capacity_);
            wr.put(static_cast<std::uint32_t>(a->relocatable_ ? 1 : 0));
            wr.put(a->chunk_count());
            for (const auto& ch : a->chunks_) {
                wr.put(ch->count);
                for (std::uint32_t r = 0; r < ch->count; ++r) wr.put(ch->entities[r].id());
                for (const std::uint64_t v : ch->enabled) wr.put(v);
                if (bits) {
                    wr.put(a->enableable_);
                    for (std::size_t k = 0; k < a->columns_.size(); ++k) {
                        const std::int32_t slot = a->columns_[k].enable_slot;
                        if (slot < 0) continue;
                        wr.put(static_cast<std::uint32_t>(k));
                        for (std::uint32_t i = 0; i < a->words_; ++i) wr.put(ch->component_bits[static_cast<std::size_t>(slot) * a->words_ + i]);
                    }
                }
                if (a->relocatable_) {
                    std::memcpy(image.data(), ch->data, kChunkSize);
                    overflow.clear();
                    if (!a->trivial_) normalise(*a, ch->count, image.data(), overflow);
                    wr.put(static_cast<std::uint64_t>(overflow.size()));
                    wr.align16();
                    wr.bytes(image.data(), kChunkSize);
                    wr.bytes(overflow.data(), overflow.size());
                } else {
                    // values that own more than inline buffers go through the schema as JSON per row
                    for (std::uint32_t r = 0; r < ch->count; ++r)
                        for (const Archetype::Column& c : a->columns_) wr.text(core::json::write(schema::to_json(*c.schema, ch->data + c.offset + std::size_t{c.size} * r)));
                }
            }
        }
        return out;
    }

    static Entity spawn(World& w, Archetype* a, std::uint32_t chunk_index, std::uint32_t row) {
        std::uint32_t index;
        if (!w.free_.empty()) { index = w.free_.back(); w.free_.pop_back(); }
        else { index = static_cast<std::uint32_t>(w.generations_.size()); w.generations_.push_back(0); w.locations_.push_back({}); }
        if (++w.generations_[index] >= CommandBuffer::kPlaceholder) w.generations_[index] = 1;  // the high bit marks placeholders
        const Entity e{index, w.generations_[index]};
        w.locations_[index] = World::Location{a, chunk_index, row};
        ++w.alive_;
        return e;
    }

    // Buffer headers of an owned image chunk: overflowed elements back from the overflow block, in bake order.
    static void attach_overflow(Archetype& a, Archetype::Chunk& ch, std::span<const std::uint8_t> overflow) {
        Overflow ov{overflow};
        for (const Archetype::Column& c : a.columns_) {
            if (c.trivial) continue;
            for (std::uint32_t r = 0; r < ch.count; ++r)
                each_inline_buffer(*c.schema, [&](const schema::Field& f) {
                    std::uint8_t* cell = ch.data + c.offset + std::size_t{c.size} * r + f.offset;
                    schema::BufferHeader h;
                    std::memcpy(&h, cell, sizeof h);
                    if (h.size <= f.inline_capacity) {
                        h.heap = nullptr;  // a damaged file never hands out a pointer
                        h.capacity = f.inline_capacity;
                        std::memcpy(cell, &h, sizeof h);
                        return;
                    }
                    const std::uint8_t* src = ov.take(std::uint64_t{h.size} * f.element_size);  // claimed_overflow checked the total
                    const schema::BufferHeader empty{nullptr, 0, f.inline_capacity};
                    std::memcpy(cell, &empty, sizeof empty);
                    f.buffer_resize(cell, h.size);
                    std::memcpy(f.buffer_data(cell), src, std::size_t{h.size} * f.element_size);
                });
        }
    }

    // Every buffer header of a mapped image claims at most its inline elements.
    static bool inline_only(const Archetype& a, const std::uint8_t* image, std::uint32_t count) {
        bool ok = true;
        for (const Archetype::Column& c : a.columns_) {
            if (c.trivial) continue;
            for (std::uint32_t r = 0; r < count; ++r)
                each_inline_buffer(*c.schema, [&](const schema::Field& f) {
                    schema::BufferHeader h;
                    std::memcpy(&h, image + c.offset + std::size_t{c.size} * r + f.offset, sizeof h);
                    ok = ok && h.size <= f.inline_capacity && h.heap == nullptr && h.capacity == f.inline_capacity;
                });
        }
        return ok;
    }

    // Loads a file whose layouts all match the registry; `may_map` false copies every image.
    static bool load_current(World& w, std::span<const std::uint8_t> bytes, const Parsed& p, bool may_map, std::vector<Entity>* created) {
        // every check on an unregistered layout first: a refused file leaves the world without a new archetype
        std::vector<std::vector<TypeId>> type_sets;
        for (const ParsedArchetype& pa : p.archetypes) {
            std::vector<TypeId>& types = type_sets.emplace_back();
            for (const Column& c : pa.columns) types.push_back(c.type);
            const std::unique_ptr<Archetype> layout(new Archetype(w, types, pa.shared));
            if (layout->capacity_ == 0) return fail("an archetype's row does not fit one chunk in this registry");
            if (layout->capacity_ != pa.capacity || layout->relocatable_ != pa.image) return fail("an archetype's capacity or form differs from this registry's");
            for (std::size_t k = 0; k < pa.columns.size(); ++k)
                if (layout->columns_[k].offset != pa.columns[k].offset) return fail("an archetype's column offsets differ from this registry's");
            if (pa.image)
                for (const ParsedChunk& pc : pa.chunks)
                    if (claimed_overflow(pa, bytes.data() + pc.image, pc.count, nullptr) != pc.overflow_size) return fail("an image's overflow block does not match its buffers");
        }
        std::vector<Archetype*> targets;
        for (std::size_t ai = 0; ai < p.archetypes.size(); ++ai) targets.push_back(w.archetype_for(type_sets[ai], p.archetypes[ai].shared));
        w.change_ = RowChange{RowChangeKind::Load, 0, kNullEntity};
        std::unordered_map<std::uint64_t, Entity> table;
        std::vector<std::pair<Archetype*, std::uint32_t>> remap;
        std::vector<std::uint64_t> ids;
        bool ok = true;
        for (std::size_t ai = 0; ai < p.archetypes.size(); ++ai) {
            const ParsedArchetype& pa = p.archetypes[ai];
            Archetype* a = targets[ai];
            std::uint32_t next = a->free_hint_;  // no chunk below it is empty
            for (const ParsedChunk& pc : pa.chunks) {
                const std::uint32_t chunk_index = a->empty_chunk(next);
                next = chunk_index + 1;
                Archetype::Chunk& ch = *a->chunks_[chunk_index];
                ids.resize(pc.count);
                if (pc.count != 0) std::memcpy(ids.data(), bytes.data() + pc.ids, std::size_t{pc.count} * 8);
                for (std::uint32_t r = 0; r < pc.count; ++r) {
                    const Entity e = spawn(w, a, chunk_index, r);
                    ch.entities[r] = e;
                    table[ids[r]] = e;
                    if (created != nullptr) created->push_back(e);
                }
                ch.count = pc.count;
                std::memcpy(ch.enabled.data(), bytes.data() + pc.enabled, ch.enabled.size() * 8);
                for (const auto& [k, at] : pc.bits) {
                    const std::int32_t slot = a->columns_[k].type == pa.columns[k].type ? a->columns_[k].enable_slot : -1;
                    if (slot >= 0) std::memcpy(ch.component_bits.data() + static_cast<std::size_t>(slot) * a->words_, bytes.data() + at, std::size_t{a->words_} * 8);
                }
                ch.reset_unused_bits();
                a->entities_ += pc.count;
                a->count_row_change();
                if (pa.image) {
                    const std::uint8_t* image = bytes.data() + pc.image;
                    const bool aligned = reinterpret_cast<std::uintptr_t>(image) % 16 == 0;
                    if (may_map && aligned && !a->has_refs_ && pc.overflow_size == 0 && (a->trivial_ || inline_only(*a, image, pc.count))) {
                        ch.owned = false;
                        ++a->mapped_;
                        ch.data = const_cast<std::uint8_t*>(image);  // mapped in place; copy-on-write
                        continue;
                    }
                    std::memcpy(ch.data, image, kChunkSize);
                    a->zero_past_count(ch);
                    if (!a->trivial_) attach_overflow(*a, ch, bytes.subspan(pc.overflow, pc.overflow_size));
                    if (a->has_refs_) remap.emplace_back(a, chunk_index);
                } else {
                    for (std::uint32_t r = 0; r < pc.count; ++r)
                        for (std::size_t k = 0; k < a->columns_.size(); ++k) {
                            const Archetype::Column& c = a->columns_[k];
                            const auto [at, len] = pc.cells[std::size_t{r} * a->columns_.size() + k];
                            void* cell = ch.data + c.offset + std::size_t{c.size} * r;
                            c.schema->copy(cell, c.schema->defaults);
                            core::json::Value v;
                            core::json::ParseError err;
                            std::vector<schema::Issue> issues;
                            if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data() + at), len), v, err) || !schema::from_json(*c.schema, v, cell, issues)) ok = false;
                        }
                    remap.emplace_back(a, chunk_index);
                }
            }
        }
        for (const auto& [a, ci] : remap) {
            Archetype::Chunk& ch = *a->chunks_[ci];
            for (const Archetype::Column& c : a->columns_)
                for (std::uint32_t r = 0; r < ch.count; ++r) remap_refs(*c.schema, ch.data + c.offset + std::size_t{c.size} * r, table);
        }
        if (!ok) core::emit(core::Severity::Error, "ecs", "baked chunks: a JSON row did not read back cleanly; its values are defaults");
        return true;
    }

    // Rows of moved layouts through the migration ladder into a staging world of this registry's layout.
    static bool migrate(std::span<const std::uint8_t> bytes, const Parsed& p, World& staging) {
        std::unordered_map<std::uint64_t, Entity> table;
        std::vector<std::uint64_t> ids;
        for (const ParsedArchetype& pa : p.archetypes) {
            std::vector<TypeId> types;
            for (const Column& c : pa.columns) types.push_back(c.type);
            Archetype* a = staging.archetype_for(types, pa.shared);
            if (a == nullptr) return false;
            std::vector<int> live_column;
            for (const Column& c : pa.columns) live_column.push_back(a->column_index(c.type));
            for (const ParsedChunk& pc : pa.chunks) {
                ids.resize(pc.count);
                if (pc.count != 0) std::memcpy(ids.data(), bytes.data() + pc.ids, std::size_t{pc.count} * 8);
                std::vector<std::size_t> starts;
                if (pa.image && claimed_overflow(pa, bytes.data() + pc.image, pc.count, &starts) != pc.overflow_size) return fail("an image's overflow block does not match its buffers");
                for (std::uint32_t r = 0; r < pc.count; ++r) {
                    const std::uint32_t packed = a->add_row(kNullEntity);
                    const std::uint32_t ci = packed >> 16, row = packed & 0xFFFFu;
                    const Entity e = spawn(staging, a, ci, row);
                    a->chunks_[ci]->entities[row] = e;
                    table[ids[r]] = e;
                    std::uint64_t bits = 0;
                    std::memcpy(&bits, bytes.data() + pc.enabled + (r / 64) * 8, 8);
                    if (((bits >> (r % 64)) & 1u) == 0) a->chunks_[ci]->enabled[row / 64] &= ~(std::uint64_t{1} << (row % 64));
                    for (const auto& [k, at] : pc.bits) {
                        std::memcpy(&bits, bytes.data() + at + (r / 64) * 8, 8);
                        const std::int32_t slot = a->columns_[static_cast<std::size_t>(live_column[k])].enable_slot;
                        if (slot >= 0 && ((bits >> (r % 64)) & 1u) == 0) a->chunks_[ci]->component_bits[static_cast<std::size_t>(slot) * a->words_ + row / 64] &= ~(std::uint64_t{1} << (row % 64));
                    }
                    for (std::size_t k = 0; k < pa.columns.size(); ++k) {
                        const Column& c = pa.columns[k];
                        core::json::Value v;
                        if (pa.image) {
                            Overflow ov{bytes.subspan(pc.overflow, pc.overflow_size), starts[k * pc.count + r]};
                            if (!stored_json(p, *c.stored, bytes.data() + pc.image + c.offset + std::size_t{c.size} * r, ov, v, 0)) return fail("a row of " + c.stored->name + " does not read back");
                        } else {
                            const auto [at, len] = pc.cells[std::size_t{r} * pa.columns.size() + k];
                            core::json::ParseError err;
                            if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data() + at), len), v, err)) return fail("a row of " + c.stored->name + " is not JSON");
                        }
                        std::vector<schema::Issue> issues;
                        void* cell = a->cell(ci, live_column[k], row);
                        if (!schema::from_json(*c.live, v, cell, issues)) {
                            std::string why = "migrating " + c.stored->name + " from version " + std::to_string(c.stored->version) + " failed";
                            for (const schema::Issue& i : issues) if (i.error) { why += ": " + i.field + " " + i.message; break; }
                            return fail(why);
                        }
                    }
                }
            }
        }
        for (const auto& a : staging.archetypes_)
            if (a->has_refs_)
                for (const auto& ch : a->chunks_)
                    for (const Archetype::Column& c : a->columns_)
                        for (std::uint32_t r = 0; r < ch->count; ++r) remap_refs(*c.schema, ch->data + c.offset + std::size_t{c.size} * r, table);
        return true;
    }

    static bool load(World& w, std::span<const std::uint8_t> bytes, BakedLoad& io, bool names_taken) {
        JAGE_PROFILE_ZONE("ecs.load_baked", "ecs");
        io.migrated = false;
        Parsed p;
        if (!parse(bytes, p, names_taken ? ParseFor::NamedRows : ParseFor::Rows)) return false;
        if (!names_taken && !take_names(bytes, p)) return false;
        if (!p.migrate) return load_current(w, bytes, p, true, io.created);
        JAGE_PROFILE_ZONE("ecs.load_baked.migrate", "ecs");
        World staging;
        if (!migrate(bytes, p, staging)) return false;
        std::vector<std::uint8_t> local;
        std::vector<std::uint8_t>& rebaked = io.rewritten != nullptr ? *io.rewritten : local;
        rebaked = BakedIo::bake(staging);
        Parsed current;
        if (!parse(rebaked, current) || current.migrate) return fail("the migrated rows do not bake to this registry's layout");
        io.migrated = true;
        core::emit(core::Severity::Info, "ecs", "baked chunks: stored layouts moved, the rows went through the migration ladder");
        return load_current(w, rebaked, current, io.rewritten != nullptr, io.created);
    }

    static void keep(World& w, std::span<const Entity> rows, const std::shared_ptr<const void>& bytes) noexcept {
        for (const Entity e : rows) {
            if (!w.alive(e)) continue;
            const World::Location& l = w.locations_[e.index];
            Archetype::Chunk& ch = *l.archetype->chunks_[l.chunk];
            if (!ch.owned && ch.backing == nullptr) ch.backing = bytes;
        }
    }
};

std::vector<std::uint8_t> bake(const World& w) { return BakedIo::bake(w); }

bool load_baked(World& w, std::span<const std::uint8_t> bytes, BakedLoad& io) { return BakedIo::load(w, bytes, io, false); }

bool load_baked(World& w, std::span<const std::uint8_t> bytes, std::vector<Entity>* created) {
    BakedLoad io;
    io.created = created;
    return BakedIo::load(w, bytes, io, false);
}

bool read_baked_names(std::span<const std::uint8_t> bytes) {
    JAGE_PROFILE_ZONE("ecs.read_baked_names", "ecs");
    Parsed p;
    return parse(bytes, p, ParseFor::Names) && take_names(bytes, p);
}

bool load_named_baked(World& world, std::span<const std::uint8_t> bytes, std::vector<Entity>* created) {
    BakedLoad io;
    io.created = created;
    return BakedIo::load(world, bytes, io, true);
}

void keep_baked_image(World& world, std::span<const Entity> rows, const std::shared_ptr<const void>& bytes) noexcept { BakedIo::keep(world, rows, bytes); }

}  // namespace jage::ecs
