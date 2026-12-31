// Bit streams and the field programs: the encoder generated from the schema's replicated fields and quantisation hints.
#include "jage/replication/codec.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/loop_time.hpp"
#include "jage/core/ids.hpp"
#include "jage/replication/replication.hpp"

static_assert(std::endian::native == std::endian::little, "the bit streams assume a little-endian target");

namespace jage::replication {

// --- bit streams ------------------------------------------------------------------------------

void BitWriter::varint(std::uint64_t v) {
    while (v >= 0x80) {
        write((v & 0x7f) | 0x80, 8);
        v >>= 7;
    }
    write(v, 8);
}

void BitWriter::packed(std::uint64_t v, std::uint32_t width) {
    if (v < 64) { write(0, 2); write(v, 6); }
    else if (v < 4096) { write(1, 2); write(v, 12); }
    else if (v < (1u << 20) || width <= 20) { write(2, 2); write(v, 20); }
    else { write(3, 2); write(v, width); }
}

void BitWriter::packed_varint(std::uint64_t v) {
    if (v < 64) { write(0, 2); write(v, 6); }
    else if (v < 4096) { write(1, 2); write(v, 12); }
    else if (v < (1u << 20)) { write(2, 2); write(v, 20); }
    else { write(3, 2); varint(v); }
}

// Whole words shifted into place; the last one masked to the bits it holds.
void BitWriter::append(std::span<const std::uint64_t> words, std::size_t bits) {
    if (bits == 0) return;
    const std::size_t full = bits / 64, rest = bits % 64, used = bits_ % 64;
    if (used == 0) {
        words_.resize(bits_ / 64);
        words_.insert(words_.end(), words.begin(), words.begin() + static_cast<std::ptrdiff_t>(full));
        if (rest != 0) words_.push_back(words[full] & ((std::uint64_t{1} << rest) - 1));
        bits_ += bits;
        return;
    }
    for (std::size_t i = 0; i < full; ++i) {
        const std::uint64_t v = words[i];
        words_.back() |= v << used;
        words_.push_back(v >> (64 - used));
    }
    bits_ += full * 64;
    if (rest != 0) write(words[full], static_cast<std::uint32_t>(rest));
}

void BitWriter::append(const BitWriter& other) {
    if (&other == this) {
        const std::vector<std::uint64_t> words = words_;
        append(words, bits_);
        return;
    }
    append(other.words_, other.bits_);
}

void BitWriter::bytes(std::span<const std::uint8_t> data) {
    for (const std::uint8_t b : data) write(b, 8);
}

void BitWriter::copy_to(std::vector<std::uint8_t>& out) const {
    const std::size_t n = byte_size(), at = out.size();
    out.resize(at + n);
    if (n != 0) std::memcpy(out.data() + at, words_.data(), n);
}

std::uint64_t BitReader::read(std::uint32_t bits) noexcept {
    if (bits == 0) return 0;
    if (!ok_ || pos_ + bits > data_.size() * 8) {
        ok_ = false;
        return 0;
    }
    std::uint64_t v = 0;
    std::uint32_t got = 0;
    while (got < bits) {
        const std::size_t byte = pos_ / 8, bit = pos_ % 8;
        const std::uint32_t take = std::min<std::uint32_t>(bits - got, static_cast<std::uint32_t>(8 - bit));
        const std::uint64_t chunk = (static_cast<std::uint64_t>(data_[byte]) >> bit) & ((std::uint64_t{1} << take) - 1);
        v |= chunk << got;
        got += take;
        pos_ += take;
    }
    return v;
}

std::uint64_t BitReader::varint() noexcept {
    std::uint64_t v = 0;
    for (std::uint32_t shift = 0; shift < 64; shift += 7) {
        const std::uint64_t b = read(8);
        v |= (b & 0x7f) << shift;
        if ((b & 0x80) == 0) return v;
    }
    ok_ = false;
    return 0;
}

std::uint64_t BitReader::packed(std::uint32_t width) noexcept {
    switch (read(2)) {
        case 0: return read(6);
        case 1: return read(12);
        case 2: return read(20);
        default: return read(width);
    }
}

std::uint64_t BitReader::packed_varint() noexcept {
    switch (read(2)) {
        case 0: return read(6);
        case 1: return read(12);
        case 2: return read(20);
        default: return varint();
    }
}

bool BitReader::bytes(std::span<std::uint8_t> out) noexcept {
    for (std::uint8_t& b : out) b = static_cast<std::uint8_t>(read(8));
    return ok_;
}

// --- programs ---------------------------------------------------------------------------------

namespace {

struct Cached {
    std::uint64_t layout = 0;
    std::uint64_t revision = 0;
    std::unique_ptr<Program> program;  // null: the type has nothing to send
};

// The answer of defaults_copy_as_bytes for one generation of a type.
struct CopyAnswer {
    std::uint64_t layout = 0;
    std::uint64_t revision = 0;
    bool ok = true;
};

struct Programs {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, CopyAnswer> copies;
    std::unordered_map<std::uint64_t, Cached> replicated, full, nested, commands;
    std::unordered_map<std::uint64_t, std::unique_ptr<Program>> primitive_elements;
    Cached transform_scale_only;
    // at most one retired program per (cache, type): freed when the next change of that type applies
    std::unordered_map<std::uint64_t, std::unique_ptr<Program>> retired_replicated, retired_full, retired_nested, retired_commands;
    std::unique_ptr<Program> retired_transform_scale_only;
    std::set<const schema::Field*> coarse_floats;   // bounded f32 fields already reported as coarser than their grid
    std::uint64_t effective_cache_rev = 0;
    std::unordered_map<std::uint64_t, std::uint64_t> effective_revisions;
    std::size_t last_effective_visits = 0;
};

void on_schema_safe_point(std::span<const std::uint64_t> changed);

Programs& programs() {
    static Programs& p = []() -> Programs& {
        auto* inst = new Programs();  // never destroyed: sessions may run until the process ends
        schema::add_safe_point_hook(&on_schema_safe_point);
        return *inst;
    }();
    return p;
}

// Folds a type's own revision with every reachable nested struct (or buffer-of-struct) revision, visiting each type at most once.
std::uint64_t compute_effective_revision(const schema::Type& t, std::unordered_set<std::uint64_t>& visited, std::size_t& visits) {
    if (!visited.insert(t.hash).second) return t.revision;
    ++visits;
    std::uint64_t h = t.revision;
    for (const schema::Field& f : t.fields) {
        if (f.kind == schema::Kind::Struct || (f.kind == schema::Kind::Buffer && f.element == schema::Kind::Struct)) {
            if (const schema::Type* nt = schema::find_type(f.type)) {
                const std::uint64_t nr = compute_effective_revision(*nt, visited, visits);
                h ^= nr + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
            }
        }
    }
    return h;
}

// Cached per type under ps.mutex; invalidated whenever any schema registration applies.
std::uint64_t effective_revision_locked(Programs& ps, const schema::Type& t) {
    const std::uint64_t reg = schema::registration_revision();
    if (ps.effective_cache_rev != reg) {
        ps.effective_revisions.clear();
        ps.effective_cache_rev = reg;
    }
    if (const auto it = ps.effective_revisions.find(t.hash); it != ps.effective_revisions.end()) {
        ps.last_effective_visits = 0;
        return it->second;
    }
    std::unordered_set<std::uint64_t> visited;
    std::size_t visits = 0;
    const std::uint64_t rev = compute_effective_revision(t, visited, visits);
    ps.last_effective_visits = visits;
    ps.effective_revisions.emplace(t.hash, rev);
    return rev;
}

void drop_stale_cache(Programs& ps, std::unordered_map<std::uint64_t, Cached>& cache,
                      std::unordered_map<std::uint64_t, std::unique_ptr<Program>>& retired) {
    for (auto it = cache.begin(); it != cache.end();) {
        const schema::Type* t = schema::find_type(it->first);
        if (t == nullptr || it->second.revision != effective_revision_locked(ps, *t) || it->second.layout != schema::layout_fingerprint(*t)) {
            if (it->second.program != nullptr) retired[it->first] = std::move(it->second.program);
            it = cache.erase(it);
        } else {
            ++it;
        }
    }
}

void on_schema_safe_point(std::span<const std::uint64_t>) {
    Programs& ps = programs();
    std::lock_guard lock(ps.mutex);
    ps.coarse_floats.clear();
    ps.effective_revisions.clear();
    ps.effective_cache_rev = schema::registration_revision();
    drop_stale_cache(ps, ps.replicated, ps.retired_replicated);
    drop_stale_cache(ps, ps.full, ps.retired_full);
    drop_stale_cache(ps, ps.nested, ps.retired_nested);
    drop_stale_cache(ps, ps.commands, ps.retired_commands);
    if (ps.transform_scale_only.program != nullptr) {
        const schema::Type* t = schema::find_type(core::fnv1a64("Transform"));
        if (t == nullptr || ps.transform_scale_only.revision != effective_revision_locked(ps, *t) ||
            ps.transform_scale_only.layout != schema::layout_fingerprint(*t)) {
            ps.retired_transform_scale_only = std::move(ps.transform_scale_only.program);
            ps.transform_scale_only = Cached{};
        }
    }
}

std::uint8_t lanes_of(schema::Kind k) noexcept {
    switch (k) {
        case schema::Kind::Vec2: return 2;
        case schema::Kind::Vec3: case schema::Kind::Vec3d: return 3;
        case schema::Kind::Vec4: case schema::Kind::Quat: case schema::Kind::Color: case schema::Kind::Quatd: return 4;
        default: return 1;
    }
}

bool has_replicated(const schema::Type& t) {
    for (const schema::Field& f : t.fields)
        if (f.replicated) return true;
    return false;
}

// One-op element program for Buffer<T> of primitive/value kinds (called with ps.mutex held).
const Program* primitive_element_program(schema::Kind element, std::uint32_t element_size) {
    if (element == schema::Kind::Struct || element == schema::Kind::Buffer || element_size == 0) return nullptr;
    FieldOp op;
    op.offset = 0;
    op.count = 1;
    op.stride = element_size;
    op.send_to = schema::ReplicateTo::All;
    switch (element) {
        case schema::Kind::Bool:
            if (element_size != 1) return nullptr;
            op.code = FieldCode::Bool; break;
        case schema::Kind::I8:
            if (element_size != 1) return nullptr;
            op.code = FieldCode::Signed; op.width = 8; break;
        case schema::Kind::I16:
            if (element_size != 2) return nullptr;
            op.code = FieldCode::Signed; op.width = 16; break;
        case schema::Kind::I32:
            if (element_size != 4) return nullptr;
            op.code = FieldCode::Signed; op.width = 32; break;
        case schema::Kind::I64:
            if (element_size != 8) return nullptr;
            op.code = FieldCode::Signed; op.width = 64; break;
        case schema::Kind::U8:
            if (element_size != 1) return nullptr;
            op.code = FieldCode::Unsigned; op.width = 8; break;
        case schema::Kind::U16:
            if (element_size != 2) return nullptr;
            op.code = FieldCode::Unsigned; op.width = 16; break;
        case schema::Kind::U32:
            if (element_size != 4) return nullptr;
            op.code = FieldCode::Unsigned; op.width = 32; break;
        case schema::Kind::U64:
            if (element_size != 8) return nullptr;
            op.code = FieldCode::Unsigned; op.width = 64; break;
        case schema::Kind::Enum:
            if (element_size != 1 && element_size != 2 && element_size != 4 && element_size != 8) return nullptr;
            op.code = FieldCode::Unsigned; op.width = static_cast<std::uint8_t>(element_size * 8); break;
        case schema::Kind::F32: case schema::Kind::Vec2: case schema::Kind::Vec3: case schema::Kind::Vec4: case schema::Kind::Quat: case schema::Kind::Color:
            op.lanes = lanes_of(element);
            if (element_size != static_cast<std::uint32_t>(op.lanes) * 4u) return nullptr;
            op.code = FieldCode::F32; op.rotation = element == schema::Kind::Quat; break;
        case schema::Kind::F64: case schema::Kind::Vec3d: case schema::Kind::Quatd:
            op.lanes = lanes_of(element);
            if (element_size != static_cast<std::uint32_t>(op.lanes) * 8u) return nullptr;
            op.code = FieldCode::F64; op.f64 = true; op.rotation = element == schema::Kind::Quatd; break;
        case schema::Kind::EntityRef:
            if (element_size != 8) return nullptr;
            op.code = FieldCode::Entity; break;
        case schema::Kind::StringId: case schema::Kind::AssetRef: case schema::Kind::LocalizedString: case schema::Kind::LocalizedAsset:
            if (element_size != 8) return nullptr;
            op.code = FieldCode::Raw; op.width = 64; op.text = element == schema::Kind::StringId; op.asset = element == schema::Kind::AssetRef; break;
        default: return nullptr;
    }
    const std::uint64_t key = (static_cast<std::uint64_t>(element) << 32) | element_size;
    Programs& ps = programs();
    auto& entry = ps.primitive_elements[key];
    if (!entry) {
        auto ep = std::make_unique<Program>();
        ep->defaults.assign(element_size, 0);
        ep->ops.push_back(op);
        entry = std::move(ep);
    }
    return entry.get();
}

std::unique_ptr<Program> build(const schema::Type& t, bool all, bool top, bool commands = false);

// A nested type sends its replicated fields when it marks any, else all of them.
const Program* nested_program(std::uint64_t type) {
    const schema::Type* n = schema::find_type(type);
    if (n == nullptr) return nullptr;
    Programs& ps = programs();
    const std::uint64_t layout = schema::layout_fingerprint(*n);
    const std::uint64_t revision = effective_revision_locked(ps, *n);
    Cached& c = ps.nested[type];
    if (c.program == nullptr || c.layout != layout || c.revision != revision) {
        c.layout = layout;
        c.revision = revision;
        if (c.program != nullptr) ps.retired_nested[type] = std::move(c.program);
        c.program = build(*n, !has_replicated(*n), false);
    }
    return c.program.get();
}

std::unique_ptr<Program> build(const schema::Type& t, bool all, bool top, bool commands) {
    auto p = std::make_unique<Program>();
    p->type = &t;
    p->loop_time = t.name == "LoopTime" && t.size == sizeof(core::LoopTime);
    for (const schema::Field& f : t.fields) {
        FieldOp op;
        op.field = &f;
        op.offset = f.offset;
        op.count = f.count == 0 ? 1 : f.count;
        op.stride = f.size;
        op.interpolate = f.interpolated;
        op.send_to = f.send_to;
        bool wanted = all || f.replicated;
        switch (f.kind) {
            case schema::Kind::Bool: op.code = FieldCode::Bool; break;
            case schema::Kind::I8: case schema::Kind::I16: case schema::Kind::I32: case schema::Kind::I64:
                op.code = FieldCode::Signed; op.width = static_cast<std::uint8_t>(f.size * 8); break;
            case schema::Kind::U8: case schema::Kind::U16: case schema::Kind::U32: case schema::Kind::U64: case schema::Kind::Enum:
                op.code = FieldCode::Unsigned; op.width = static_cast<std::uint8_t>(f.size * 8); break;
            case schema::Kind::F32: case schema::Kind::Vec2: case schema::Kind::Vec3: case schema::Kind::Vec4: case schema::Kind::Quat: case schema::Kind::Color:
                op.code = FieldCode::F32; op.lanes = lanes_of(f.kind); break;
            case schema::Kind::F64: case schema::Kind::Vec3d: case schema::Kind::Quatd:
                op.code = FieldCode::F64; op.lanes = lanes_of(f.kind); op.f64 = true; break;
            case schema::Kind::EntityRef: op.code = FieldCode::Entity; break;
            case schema::Kind::StringId: case schema::Kind::AssetRef: case schema::Kind::LocalizedString: case schema::Kind::LocalizedAsset:
                op.code = FieldCode::Raw; op.width = 64; op.text = f.kind == schema::Kind::StringId; op.asset = f.kind == schema::Kind::AssetRef; break;
            case schema::Kind::Struct: {
                op.code = FieldCode::Struct;
                op.nested = nested_program(f.type);
                if (!all && !f.replicated && op.nested != nullptr && op.nested->type != nullptr && has_replicated(*op.nested->type)) wanted = true;
                if (op.nested == nullptr || op.nested->ops.empty()) wanted = false;
                break;
            }
            case schema::Kind::Buffer: {
                op.code = FieldCode::Buffer;
                op.element_size = f.element_size;
                if (!top) { wanted = false; break; }  // only a component's own buffers have a place in an image
                if (f.element == schema::Kind::Struct) {
                    op.nested = nested_program(f.type);
                    if (!all && !f.replicated && op.nested != nullptr && op.nested->type != nullptr && has_replicated(*op.nested->type)) wanted = true;
                    if (op.nested == nullptr || op.nested->ops.empty()) wanted = false;
                } else {
                    op.nested = primitive_element_program(f.element, f.element_size);
                    if (op.nested == nullptr || op.nested->ops.empty()) wanted = false;
                }
                break;
            }
        }
        // a command leaves out its not-sent fields; a buffer keeps its place in the image and goes
        if (commands && f.not_sent && op.code != FieldCode::Buffer) wanted = false;
        if (!wanted) continue;
        // integers travel as packed deltas already; a hint on a float picks the bounded or the stepped grid
        if (f.quant.active() && f.quant.bits != schema::Quantisation::kInvalid && (op.code == FieldCode::F32 || op.code == FieldCode::F64) && f.quant.precision > 0) {
            op.f64 = op.code == FieldCode::F64;
            op.code = f.quant.stepped() ? FieldCode::Stepped : FieldCode::Quantized;
            op.bits = f.quant.stepped() ? 64 : f.quant.bits;
            op.min = f.quant.stepped() ? 0 : f.quant.min;
            op.step = f.quant.precision;
            op.scale = 1.0 / f.quant.precision;
        }
        op.position = op.interpolate && op.lanes == 3;
        op.rotation = f.kind == schema::Kind::Quat || f.kind == schema::Kind::Quatd;
        op.period = f.period > 0 ? f.period : 0;
        if (op.code == FieldCode::Quantized && !op.f64) {
            const double highest = std::ldexp(1.0, static_cast<int>(op.bits > 62 ? 62 : op.bits)) - 1;
            const float reach = static_cast<float>(std::max(std::fabs(op.min), std::fabs(op.min + highest * op.step)));
            const double spacing = static_cast<double>(std::nextafter(reach, std::numeric_limits<float>::infinity())) - static_cast<double>(reach);
            if (spacing > op.step && programs().coarse_floats.insert(&f).second) {
                char m[256];
                std::snprintf(m, sizeof m, ": its range reaches %g, where a float's spacing of %g is above its step of %g; true neighbours there read up to %g grid points apart",
                              static_cast<double>(reach), spacing, op.step, 1 + 2 * std::floor(spacing / (2 * op.step) + 0.5));
                core::emit(core::Severity::Warning, "replication", std::string(t.name) + "." + std::string(f.name) + m);
            }
        }
        if (op.code == FieldCode::Buffer) {
            if (p->buffers == 64) {
                core::emit(core::Severity::Error, "replication", std::string(t.name) + "." + std::string(f.name) + ": a type replicates at most 64 buffers; this one stays on the server");
                continue;
            }
            ++p->buffers;
        }
        if (f.predicted) op.prediction = Prediction::All;
        else if (op.nested != nullptr) op.prediction = op.nested->prediction;
        if (p->ops.empty()) p->prediction = op.prediction;
        else if (p->prediction != op.prediction) p->prediction = Prediction::Mixed;
        p->ops.push_back(op);
    }
    // the defaults' image
    if (t.defaults != nullptr) capture(*p, t.defaults, p->defaults);
    else p->defaults.assign(t.size, 0);
    return p;
}

enum class CopyVerdict : std::uint8_t { Bytes, OwnsMemory, Cycle, TooDeep, Malformed };

// Every Buffer of the value at `value` (a `t`, nested structs included) holds no data or keeps it in [begin, end).
CopyVerdict buffers_inside(const schema::Type& t, std::uint8_t* value, std::uintptr_t begin, std::uintptr_t end, std::uint64_t* path, std::uint32_t depth) noexcept {
    constexpr std::uint32_t kMaxDepth = 16;
    if (depth >= kMaxDepth) return CopyVerdict::TooDeep;
    path[depth] = t.hash;
    for (const schema::Field& f : t.fields) {
        if (f.kind == schema::Kind::Buffer && f.buffer_data != nullptr) {
            const auto at = reinterpret_cast<std::uintptr_t>(f.buffer_data(value + f.offset));
            if (at != 0 && (at < begin || at >= end)) return CopyVerdict::OwnsMemory;
        } else if (f.kind == schema::Kind::Struct) {
            const schema::Type* n = schema::find_type(f.type);
            if (n == nullptr || (n->trivial && n->defaults_owner != nullptr)) continue;
            if (n->defaults_owner != nullptr && !n->relocatable) return CopyVerdict::OwnsMemory;
            for (std::uint32_t k = 0; k <= depth; ++k)
                if (path[k] == n->hash) return CopyVerdict::Cycle;
            if (f.size != n->size) return CopyVerdict::Malformed;
            for (std::uint32_t i = 0; i < std::max(f.count, 1u); ++i) {
                const CopyVerdict v = buffers_inside(*n, value + f.offset + static_cast<std::size_t>(i) * f.size, begin, end, path, depth + 1);
                if (v != CopyVerdict::Bytes) return v;
            }
        }
    }
    return CopyVerdict::Bytes;
}

CopyVerdict copy_verdict(const schema::Type& t) noexcept {
    if (t.defaults == nullptr || t.copy == nullptr) return CopyVerdict::Bytes;
    // a declare<T> type: trivial sees every member; a registered one that owns memory and is no inline Buffer clears relocatable
    if (t.defaults_owner != nullptr && (t.trivial || !t.relocatable)) return t.trivial ? CopyVerdict::Bytes : CopyVerdict::OwnsMemory;
    // only Buffers own memory, a script type's nested ones too: the default's sit inline or hold no data
    auto* base = static_cast<std::uint8_t*>(const_cast<void*>(t.defaults));
    const auto begin = reinterpret_cast<std::uintptr_t>(base);
    std::uint64_t path[16]{};
    return buffers_inside(t, base, begin, begin + t.size, path, 0);
}

// The cached answer for this generation of `t`; a refusal is told once per generation with its reason.
bool copies_locked(Programs& ps, const schema::Type& t, std::uint64_t layout, std::uint64_t revision) {
    CopyAnswer& a = ps.copies[t.hash];
    if (a.layout == layout && a.revision == revision && layout != 0) return a.ok;
    a.layout = layout;
    a.revision = revision;
    const CopyVerdict v = copy_verdict(t);
    a.ok = v == CopyVerdict::Bytes;
    const char* why = v == CopyVerdict::OwnsMemory ? "its default value holds memory a byte copy would share"
                      : v == CopyVerdict::Cycle    ? "a struct field names a type that contains it"
                      : v == CopyVerdict::TooDeep  ? "its struct fields nest more than 16 deep"
                      : v == CopyVerdict::Malformed ? "a struct field's size differs from its type's"
                                                    : nullptr;
    if (why != nullptr && (t.is_event || is_input(t.hash)))
        core::emit(core::Severity::Error, "replication", std::string(t.name) + ": " + why + "; this event or input does not replicate");
    return a.ok;
}

const Program* lookup(std::uint64_t type, bool all, bool commands = false) {
    const schema::Type* t = schema::find_type(type);
    if (t == nullptr) return nullptr;
    Programs& ps = programs();
    std::lock_guard lock(ps.mutex);
    auto& cache = commands ? ps.commands : all ? ps.full : ps.replicated;
    auto& retired = commands ? ps.retired_commands : all ? ps.retired_full : ps.retired_replicated;
    const std::uint64_t layout = schema::layout_fingerprint(*t);
    const std::uint64_t revision = effective_revision_locked(ps, *t);
    Cached& c = cache[type];
    if (c.revision != revision || c.layout != layout || (c.program == nullptr && c.layout == 0)) {
        c.layout = layout;
        c.revision = revision;
        if (c.program != nullptr) retired[type] = std::move(c.program);
        if (all && (t->is_event || is_input(t->hash)) && !copies_locked(ps, *t, layout, revision)) return nullptr;
        c.program = build(*t, all, true, commands);
        if (c.program->ops.empty() && !commands) c.program.reset();
    }
    return c.program.get();
}

template <typename T>
T load(const std::uint8_t* p) noexcept {
    T v;
    std::memcpy(&v, p, sizeof(T));
    return v;
}
template <typename T>
void store(std::uint8_t* p, T v) noexcept { std::memcpy(p, &v, sizeof(T)); }

std::uint64_t load_bits(const std::uint8_t* p, std::uint32_t width) noexcept {
    switch (width) {
        case 8: return load<std::uint8_t>(p);
        case 16: return load<std::uint16_t>(p);
        case 32: return load<std::uint32_t>(p);
        default: return load<std::uint64_t>(p);
    }
}
void store_bits(std::uint8_t* p, std::uint64_t v, std::uint32_t width) noexcept {
    switch (width) {
        case 8: store<std::uint8_t>(p, static_cast<std::uint8_t>(v)); break;
        case 16: store<std::uint16_t>(p, static_cast<std::uint16_t>(v)); break;
        case 32: store<std::uint32_t>(p, static_cast<std::uint32_t>(v)); break;
        default: store<std::uint64_t>(p, v); break;
    }
}
std::int64_t sign_extend(std::uint64_t v, std::uint32_t width) noexcept {
    if (width >= 64) return static_cast<std::int64_t>(v);
    const std::uint64_t m = std::uint64_t{1} << (width - 1);
    v &= (std::uint64_t{1} << width) - 1;
    return static_cast<std::int64_t>((v ^ m) - m);
}

double lane(const FieldOp& op, const std::uint8_t* p, std::uint32_t i) noexcept {
    return op.f64 ? load<double>(p + i * 8) : static_cast<double>(load<float>(p + i * 4));
}
void set_lane(const FieldOp& op, std::uint8_t* p, std::uint32_t i, double v) noexcept {
    if (op.f64) store<double>(p + i * 8, v);
    else store<float>(p + i * 4, static_cast<float>(v));
}
// The delta of grid integers modulo 2^64: a stepped lane may cross the whole int64 grid.
std::int64_t wrapping_sub(std::int64_t a, std::int64_t b) noexcept { return static_cast<std::int64_t>(static_cast<std::uint64_t>(a) - static_cast<std::uint64_t>(b)); }
// The largest integer of a bounded lane, 2^bits - 1 (at most 62 bits).
std::int64_t grid_top(const FieldOp& op) noexcept { return static_cast<std::int64_t>((std::uint64_t{1} << (op.bits > 62 ? 62 : op.bits)) - 1); }
// The integer a quantised lane travels as: bounded lanes clamp to their range, stepped lanes to what an int64 holds.
std::int64_t quantize(const FieldOp& op, double v) noexcept {
    double q = std::nearbyint((v - op.min) * op.scale);
    if (op.code == FieldCode::Quantized) {
        // 2^bits is exact in a double where 2^bits - 1 rounds up to it from 54 bits on: clamp there, then in integers
        const double over = std::ldexp(1.0, static_cast<int>(op.bits > 62 ? 62 : op.bits));
        if (!(q >= 0)) q = 0;
        if (q > over) q = over;
        return std::min(static_cast<std::int64_t>(q), grid_top(op));
    }
    if (!(q > -9.0e18 && q < 9.0e18)) q = 0;
    return static_cast<std::int64_t>(q);
}
double dequantize(const FieldOp& op, std::int64_t q) noexcept { return op.min + static_cast<double>(q) * op.step; }

// A base integer plus a wire delta, modulo 2^64; false when the sum leaves the integers `quantize` gives: the delta is the peer's.
bool add_delta(const FieldOp& op, std::int64_t base, std::int64_t delta, std::int64_t& out) noexcept {
    out = static_cast<std::int64_t>(static_cast<std::uint64_t>(base) + static_cast<std::uint64_t>(delta));
    if (op.code == FieldCode::Quantized) return out >= 0 && out <= grid_top(op);
    return out > -9'000'000'000'000'000'000LL && out < 9'000'000'000'000'000'000LL;
}

// A bounded lane's range in the lane's own precision: its minimum and the value of its top integer.
void range_edges(const FieldOp& op, double& lo, double& hi) noexcept {
    lo = op.min;
    hi = op.min + static_cast<double>(grid_top(op)) * op.step;
    if (op.f64) return;
    lo = static_cast<double>(static_cast<float>(lo));
    hi = static_cast<double>(static_cast<float>(hi));
}

// A bounded lane that arrived as bits: inside its range in the lane's own precision, where `normalise` puts every value it sends.
bool within_range(const FieldOp& op, const std::uint8_t* p, std::uint32_t l) noexcept {
    const double v = lane(op, p, l);
    double lo = 0, hi = 0;
    range_edges(op, lo, hi);
    return v >= lo && v <= hi;
}

// A lane on the grid: the stored value is the dequantised value of its integer, which gives that integer back.
bool on_grid(const FieldOp& op, const std::uint8_t* p, std::uint32_t l) noexcept {
    const double v = lane(op, p, l);
    const std::int64_t q = quantize(op, v);
    std::uint8_t probe[8];
    set_lane(op, probe, 0, dequantize(op, q));
    return std::memcmp(probe, p + l * (op.f64 ? 8 : 4), op.f64 ? 8 : 4) == 0;
}

// Where `normalise` reports the non-finite lanes it replaced: the image's type and the running ordinal of its float lanes.
struct NonFiniteSink {
    std::uint64_t type = 0;
    std::uint32_t lane = 0;
    std::vector<NonFiniteLane>* out = nullptr;
};

// The finite value a non-finite lane is sent as: its default (0 when that is not finite) within the field's declared range.
double finite_stand_in(const FieldOp& op, const std::uint8_t* defaults, std::uint32_t l) noexcept {
    double w = defaults != nullptr ? lane(op, defaults, l) : 0.0;
    if (!std::isfinite(w)) w = 0.0;
    const schema::Field* f = op.field;
    if (f != nullptr && f->has_min && w < f->min) w = f->min;
    if (f != nullptr && f->has_max && w > f->max) w = f->max;
    return w;
}

// A replay lane keeps its bits inside the wire range. The encoder uses the grid only when it reproduces those bits.
void normalise(const Program& p, std::uint8_t* value, const std::uint8_t* defaults, NonFiniteSink& sink, Prediction exact) noexcept {
    for (const FieldOp& op : p.ops) {
        const Prediction keep = exact == Prediction::Mixed ? op.prediction : exact;
        for (std::uint32_t e = 0; e < op.count; ++e) {
            const std::uint32_t off = op.offset + e * op.stride;
            std::uint8_t* at = value + off;
            const std::uint8_t* def = defaults != nullptr ? defaults + off : nullptr;
            if (op.code == FieldCode::Struct && op.nested != nullptr) {
                normalise(*op.nested, at, def, sink, keep);
                continue;
            }
            if (op.asset) {
                if (core::is_script_local_id(load<std::uint64_t>(at))) store<std::uint64_t>(at, 0);
                continue;
            }
            const bool real = op.code == FieldCode::F32 || op.code == FieldCode::F64 || op.code == FieldCode::Quantized || op.code == FieldCode::Stepped;
            if (!real) continue;
            for (std::uint32_t l = 0; l < op.lanes; ++l, ++sink.lane) {
                if (!std::isfinite(lane(op, at, l))) {
                    set_lane(op, at, l, finite_stand_in(op, def, l));
                    if (sink.out != nullptr) sink.out->push_back(NonFiniteLane{sink.type, sink.lane});
                }
                if (op.code != FieldCode::Quantized && op.code != FieldCode::Stepped) continue;
                if (keep != Prediction::All) {
                    std::uint8_t snapped[8];
                    const std::int64_t q = quantize(op, lane(op, at, l));
                    set_lane(op, snapped, 0, dequantize(op, q));
                    if (quantize(op, lane(op, snapped, 0)) == q) {
                        std::memcpy(at + l * (op.f64 ? 8 : 4), snapped, op.f64 ? 8 : 4);
                        continue;
                    }
                }
                if (op.code != FieldCode::Quantized) continue;
                double lo = 0, hi = 0, v = lane(op, at, l);
                range_edges(op, lo, hi);
                if (!(v >= lo)) v = lo;
                if (v > hi) v = hi;
                set_lane(op, at, l, v);
            }
        }
    }
}

// Checks, and with `fix` corrects, every scalar lane of a value against its field: finite floats, declared ranges.
bool lanes_within(const Program& p, std::uint8_t* value, const std::uint8_t* defaults, bool fix) noexcept {
    bool ok = true;
    for (const FieldOp& op : p.ops) {
        if (op.code == FieldCode::Buffer) continue;
        const schema::Field* f = op.field;
        const bool lo = f != nullptr && f->has_min, hi = f != nullptr && f->has_max;
        for (std::uint32_t e = 0; e < op.count; ++e) {
            const std::uint32_t at = op.offset + e * op.stride;
            if (op.code == FieldCode::Struct) {
                if (op.nested != nullptr) ok = lanes_within(*op.nested, value + at, defaults != nullptr ? defaults + at : nullptr, fix) && ok;
                continue;
            }
            const bool real = op.code == FieldCode::F32 || op.code == FieldCode::F64 || op.code == FieldCode::Quantized || op.code == FieldCode::Stepped;
            if (real) {
                // bounds in the lane's own precision, so a clamped float passes the check
                const double mn = lo ? (op.f64 ? f->min : static_cast<double>(static_cast<float>(f->min))) : 0.0;
                const double mx = hi ? (op.f64 ? f->max : static_cast<double>(static_cast<float>(f->max))) : 0.0;
                for (std::uint32_t l = 0; l < op.lanes; ++l) {
                    const double v = lane(op, value + at, l);
                    double w = v;
                    if (!std::isfinite(w)) w = defaults != nullptr ? lane(op, defaults + at, l) : 0.0;
                    if (!std::isfinite(w)) w = 0.0;
                    if (lo && w < mn) w = mn;
                    if (hi && w > mx) w = mx;
                    if (std::isfinite(v) && w == v) continue;
                    ok = false;
                    if (fix) set_lane(op, value + at, l, w);
                }
            } else if ((op.code == FieldCode::Signed || op.code == FieldCode::Unsigned) && (lo || hi)) {
                const std::uint64_t bits = load_bits(value + at, op.width);
                const double v = op.code == FieldCode::Signed ? static_cast<double>(sign_extend(bits, op.width)) : static_cast<double>(bits);
                double w = v;
                if (lo && w < std::ceil(f->min)) w = std::ceil(f->min);
                if (hi && w > std::floor(f->max)) w = std::floor(f->max);
                if (w == v) continue;
                ok = false;
                if (fix) store_bits(value + at, op.code == FieldCode::Signed ? static_cast<std::uint64_t>(static_cast<std::int64_t>(w)) : static_cast<std::uint64_t>(w), op.width);
            }
        }
    }
    return ok;
}

bool image_within(const Program& p, std::uint8_t* image, bool fix) noexcept {
    bool ok = lanes_within(p, image, p.defaults.size() >= p.type->size ? p.defaults.data() : nullptr, fix);
    std::uint8_t* at = image + p.type->size;
    for (const FieldOp& op : p.ops) {
        if (op.code != FieldCode::Buffer) continue;
        const auto count = load<std::uint32_t>(at);
        for (std::uint32_t i = 0; i < count && op.nested != nullptr; ++i)
            ok = lanes_within(*op.nested, at + 4 + static_cast<std::size_t>(i) * op.element_size, op.nested->defaults.data(), fix) && ok;
        at += 4 + static_cast<std::size_t>(count) * op.element_size;
    }
    return ok;
}

// The buffer sections of an image: start and element count of each top-level buffer.
struct Section {
    const std::uint8_t* data = nullptr;
    std::uint32_t count = 0;
};
void sections(const Program& p, const std::uint8_t* image, Section* out) noexcept {
    const std::uint8_t* at = image + p.type->size;
    std::uint32_t k = 0;
    for (const FieldOp& op : p.ops) {
        if (op.code != FieldCode::Buffer) continue;
        out[k].count = load<std::uint32_t>(at);
        out[k].data = at + 4;
        at += 4 + static_cast<std::size_t>(out[k].count) * op.element_size;
        ++k;
    }
}

void map_cells(const Program& p, std::uint8_t* value, const EntityMap& map, bool to_wire);

void map_op(const FieldOp& op, std::uint8_t* base, const EntityMap& map, bool to_wire) {
    for (std::uint32_t e = 0; e < op.count; ++e) {
        std::uint8_t* at = base + op.offset + e * op.stride;
        if (op.code == FieldCode::Entity) {
            const std::uint64_t v = load<std::uint64_t>(at);
            store<std::uint64_t>(at, v == 0 ? 0 : to_wire ? map.to_wire(v) : map.from_wire(v));
        } else if (op.code == FieldCode::Struct && op.nested != nullptr) {
            map_cells(*op.nested, at, map, to_wire);
        }
    }
}

void map_cells(const Program& p, std::uint8_t* value, const EntityMap& map, bool to_wire) {
    for (const FieldOp& op : p.ops)
        if (op.code == FieldCode::Entity || op.code == FieldCode::Struct) map_op(op, value, map, to_wire);
}

void fixed_cells(const Program& p, const std::uint8_t* value, std::vector<std::uint64_t>& out, std::uint32_t except_offset = UINT32_MAX) {
    for (const FieldOp& op : p.ops)
        for (std::uint32_t e = 0; e < op.count && (op.code == FieldCode::Entity || op.code == FieldCode::Struct); ++e) {
            const std::uint8_t* at = value + op.offset + e * op.stride;
            if (op.code == FieldCode::Entity) { if (op.offset != except_offset) out.push_back(load<std::uint64_t>(at)); }
            else if (op.nested != nullptr) fixed_cells(*op.nested, at, out);
        }
}

bool ops_equal(const Program& p, const std::uint8_t* a, const std::uint8_t* b, double epsilon, bool exact, Audience audience) noexcept;

// The distance of two lanes, modulo the field's period.
double lane_gap(const FieldOp& op, double x, double y) noexcept {
    const double d = std::fabs(x - y);
    if (!(op.period > 0)) return d;
    const double r = std::fmod(d, op.period);
    return std::min(r, op.period - r);
}

// Two quantised lanes in grid points apart, modulo the period in grid points (a whole number when within a millionth of one).
double grid_gap(const FieldOp& op, double x, double y) noexcept {
    const double d = std::fabs(static_cast<double>(quantize(op, x)) - static_cast<double>(quantize(op, y)));
    if (!(op.period > 0)) return d;
    double period = op.period * op.scale;
    if (std::fabs(period - std::nearbyint(period)) <= 1e-6) period = std::nearbyint(period);
    const double r = std::fmod(d, period);
    return std::min(r, period - r);
}

// The grid points true neighbours can read apart through the lane's own float type: 1 wherever the float holds the grid.
double grid_allowance(const FieldOp& op, double x, double y) noexcept {
    const double m = std::max(std::fabs(x), std::fabs(y));
    double ulp = 0;
    if (op.f64) ulp = std::nextafter(m, std::numeric_limits<double>::infinity()) - m;
    else {
        const float f = static_cast<float>(m);
        ulp = static_cast<double>(std::nextafter(f, std::numeric_limits<float>::infinity())) - static_cast<double>(f);
    }
    if (!std::isfinite(ulp)) return 1;
    return 1 + 2 * std::floor(ulp / (2 * op.step) + 0.5);
}

// A lane matches within epsilon in value space, or, quantised, when its grid points are no further apart than its float allows.
bool lane_close(const FieldOp& op, double x, double y, double epsilon) noexcept {
    if (lane_gap(op, x, y) <= epsilon) return true;
    if ((op.code != FieldCode::Quantized && op.code != FieldCode::Stepped) || !(op.step > 0)) return false;
    return grid_gap(op, x, y) <= grid_allowance(op, x, y);
}

// q and -q are one rotation: a quaternion is close when it or its negation is, lane by lane.
bool quat_close(const FieldOp& op, const std::uint8_t* x, const std::uint8_t* y, double epsilon) noexcept {
    bool same = true, flipped = true;
    for (std::uint32_t l = 0; l < op.lanes; ++l) {
        const double p = lane(op, x, l), q = lane(op, y, l);
        same = same && lane_close(op, p, q, epsilon);
        flipped = flipped && lane_close(op, p, -q, epsilon);
    }
    return same || flipped;
}

bool op_equal(const FieldOp& op, const std::uint8_t* a, const std::uint8_t* b, double epsilon, bool exact, Audience audience) noexcept {
    for (std::uint32_t e = 0; e < op.count; ++e) {
        const std::uint8_t* x = a + op.offset + e * op.stride;
        const std::uint8_t* y = b + op.offset + e * op.stride;
        if (!exact && op.rotation && op.lanes == 4 && op.code != FieldCode::Struct) {
            if (!quat_close(op, x, y, epsilon)) return false;
            continue;
        }
        switch (op.code) {
            case FieldCode::Bool:
                if ((load<std::uint8_t>(x) != 0) != (load<std::uint8_t>(y) != 0)) return false;
                break;
            case FieldCode::Struct:
                if (!exact && op.nested != nullptr && op.nested->loop_time) {
                    const core::LoopTime la{load<std::int64_t>(x), load<std::uint64_t>(x + 8)};
                    const core::LoopTime lb{load<std::int64_t>(y), load<std::uint64_t>(y + 8)};
                    if (!(std::fabs(core::loop_difference(la, lb)) <= epsilon)) return false;
                } else if (op.nested != nullptr && !ops_equal(*op.nested, x, y, epsilon, exact, audience)) return false;
                break;
            case FieldCode::Quantized: case FieldCode::Stepped:
                if (exact) {
                    if (std::memcmp(x, y, static_cast<std::size_t>(op.lanes) * (op.f64 ? 8 : 4)) != 0) return false;
                } else {
                    for (std::uint32_t l = 0; l < op.lanes; ++l)
                        if (!lane_close(op, lane(op, x, l), lane(op, y, l), epsilon)) return false;
                }
                break;
            case FieldCode::F32: case FieldCode::F64:
                if (exact) {
                    if (std::memcmp(x, y, static_cast<std::size_t>(op.lanes) * (op.f64 ? 8 : 4)) != 0) return false;
                } else {
                    for (std::uint32_t l = 0; l < op.lanes; ++l)
                        if (!(lane_gap(op, lane(op, x, l), lane(op, y, l)) <= epsilon)) return false;
                }
                break;
            case FieldCode::Buffer: break;  // compared with the sections
            default:
                if (std::memcmp(x, y, op.code == FieldCode::Entity || op.code == FieldCode::Raw ? 8 : op.stride) != 0) return false;
                break;
        }
    }
    return true;
}

bool ops_equal(const Program& p, const std::uint8_t* a, const std::uint8_t* b, double epsilon, bool exact, Audience audience) noexcept {
    for (const FieldOp& op : p.ops)
        if (op.code != FieldCode::Buffer && receives(op.send_to, audience) && !op_equal(op, a, b, epsilon, exact, audience)) return false;
    return true;
}

bool images_equal(const Program& p, const std::uint8_t* a, const std::uint8_t* b, double epsilon, bool exact, Audience audience = Audience::All) noexcept {
    if (!ops_equal(p, a, b, epsilon, exact, audience)) return false;
    if (p.buffers == 0) return true;
    Section sa[64], sb[64];
    if (p.buffers > 64) return false;
    sections(p, a, sa);
    sections(p, b, sb);
    std::uint32_t k = 0;
    for (const FieldOp& op : p.ops) {
        if (op.code != FieldCode::Buffer) continue;
        if (!receives(op.send_to, audience)) {
            ++k;
            continue;
        }
        if (sa[k].count != sb[k].count) return false;
        for (std::uint32_t i = 0; i < sa[k].count; ++i)
            if (!ops_equal(*op.nested, sa[k].data + static_cast<std::size_t>(i) * op.element_size, sb[k].data + static_cast<std::size_t>(i) * op.element_size, epsilon, exact, audience)) return false;
        ++k;
    }
    return true;
}

// --- correction attribution: the same judgement as images_equal, naming the first field it finds apart

std::uint32_t op_leaves(const FieldOp& op) noexcept;
std::uint32_t leaves(const Program& p) noexcept {
    std::uint32_t n = 0;
    for (const FieldOp& op : p.ops) n += op_leaves(op);
    return n;
}
std::uint32_t op_leaves(const FieldOp& op) noexcept {
    if (op.code == FieldCode::Struct) return op.nested != nullptr ? leaves(*op.nested) : 0;
    if (op.code == FieldCode::Buffer) return 1 + (op.nested != nullptr ? leaves(*op.nested) : 0);
    return 1;
}

// The verdict of a quantised element apart by d.gap: within 1.5 steps with a lane off its grid it is near the step.
void step_verdict(const FieldOp& op, const std::uint8_t* x, const std::uint8_t* y, FieldDifference& d) noexcept {
    if ((op.code != FieldCode::Quantized && op.code != FieldCode::Stepped) || !(op.step > 0)) return;
    d.steps = d.gap / op.step;
    if (!(d.gap <= 1.5 * op.step)) return;
    bool grid = true;
    for (std::uint32_t l = 0; l < op.lanes; ++l) grid = grid && on_grid(op, x, l) && on_grid(op, y, l);
    d.near_step = !grid;
}

// One element of a leaf field as op_equal judges it (not exact); its lane distance and the step verdict into d.
bool element_apart(const FieldOp& op, const std::uint8_t* x, const std::uint8_t* y, double epsilon, FieldDifference& d) noexcept {
    if (op.rotation && op.lanes == 4) {
        if (quat_close(op, x, y, epsilon)) return false;
        double same = 0, flipped = 0;
        for (std::uint32_t l = 0; l < op.lanes; ++l) {
            const double p = lane(op, x, l), q = lane(op, y, l);
            same = std::max(same, std::fabs(p - q));
            flipped = std::max(flipped, std::fabs(p + q));
        }
        d.numeric = true;
        d.gap = std::min(same, flipped);
        step_verdict(op, x, y, d);
        return true;
    }
    switch (op.code) {
        case FieldCode::Bool:
            return (load<std::uint8_t>(x) != 0) != (load<std::uint8_t>(y) != 0);
        case FieldCode::Quantized: case FieldCode::Stepped: case FieldCode::F32: case FieldCode::F64: {
            bool apart = false;
            double gap = 0;
            for (std::uint32_t l = 0; l < op.lanes; ++l) {
                const double u = lane(op, x, l), v = lane(op, y, l), g = lane_gap(op, u, v);
                if (!lane_close(op, u, v, epsilon)) apart = true;
                if (g > gap || std::isnan(g)) gap = g;
            }
            if (!apart) return false;
            d.numeric = true;
            d.gap = gap;
            step_verdict(op, x, y, d);
            return true;
        }
        case FieldCode::Struct: case FieldCode::Buffer: return false;
        default: {
            if (std::memcmp(x, y, op.code == FieldCode::Entity || op.code == FieldCode::Raw ? 8 : op.stride) == 0) return false;
            if (op.code == FieldCode::Signed || op.code == FieldCode::Unsigned) {
                const std::uint64_t u = load_bits(x, op.width), v = load_bits(y, op.width);
                d.numeric = true;
                d.gap = op.code == FieldCode::Signed ? std::fabs(static_cast<double>(sign_extend(u, op.width)) - static_cast<double>(sign_extend(v, op.width)))
                                                     : (u > v ? static_cast<double>(u - v) : static_cast<double>(v - u));
            }
            return true;
        }
    }
}

bool nested_apart(const Program& p, const std::uint8_t* a, const std::uint8_t* b, double epsilon, std::uint32_t slot, FieldDifference& d, Audience audience, bool predicted_only) noexcept;

// A field that is no buffer at the bases a and b; `slot` is its first leaf.
bool op_apart(const FieldOp& op, const std::uint8_t* a, const std::uint8_t* b, double epsilon, std::uint32_t slot, FieldDifference& d, Audience audience, bool predicted_only) noexcept {
    if (predicted_only && op.prediction == Prediction::None) return false;
    for (std::uint32_t e = 0; e < op.count; ++e) {
        const std::uint8_t* x = a + op.offset + e * op.stride;
        const std::uint8_t* y = b + op.offset + e * op.stride;
        if (op.code == FieldCode::Struct) {
            if (op.nested != nullptr && op.nested->loop_time) {
                const core::LoopTime la{load<std::int64_t>(x), load<std::uint64_t>(x + 8)};
                const core::LoopTime lb{load<std::int64_t>(y), load<std::uint64_t>(y + 8)};
                if (std::fabs(core::loop_difference(la, lb)) <= epsilon) continue;
            }
            if (op.nested != nullptr && nested_apart(*op.nested, x, y, epsilon, slot, d, audience, predicted_only && op.prediction == Prediction::Mixed)) return true;
            continue;
        }
        if (element_apart(op, x, y, epsilon, d)) {
            d.op = &op;
            d.slot = slot;
            d.element = e;
            d.a = x;
            d.b = y;
            return true;
        }
    }
    return false;
}

bool nested_apart(const Program& p, const std::uint8_t* a, const std::uint8_t* b, double epsilon, std::uint32_t slot, FieldDifference& d, Audience audience, bool predicted_only) noexcept {
    for (const FieldOp& op : p.ops) {
        if (op.code != FieldCode::Buffer && receives(op.send_to, audience) && op_apart(op, a, b, epsilon, slot, d, audience, predicted_only)) return true;
        slot += op_leaves(op);
    }
    return false;
}

// The op of a leaf and the path to it.
const FieldOp* leaf_op(const Program& p, std::uint32_t slot, std::string* path) {
    for (const FieldOp& op : p.ops) {
        const std::uint32_t n = op_leaves(op);
        if (slot >= n) {
            slot -= n;
            continue;
        }
        if (path != nullptr && op.field != nullptr) {
            path->append(op.field->name);
            if (op.count > 1) path->append("[]");
        }
        if (op.code == FieldCode::Struct) {
            if (path != nullptr) path->push_back('.');
            return op.nested != nullptr ? leaf_op(*op.nested, slot, path) : nullptr;
        }
        if (op.code == FieldCode::Buffer) {
            if (path != nullptr) path->append("[]");
            if (slot == 0 || op.nested == nullptr) return &op;
            if (path != nullptr && op.nested->type != nullptr) path->push_back('.');
            return leaf_op(*op.nested, slot - 1, path);
        }
        return &op;
    }
    return nullptr;
}

void encode_ops(const Program& p, const std::uint8_t* base, const std::uint8_t* now, BitWriter& w, const EntityMap* map, Audience audience = Audience::All, bool texts = false);

enum TextCount : std::size_t { kLearnt, kOtherHash, kNotUtf8, kMismatch, kFull, kTooLong, kTextCounts };
std::array<std::atomic<std::uint64_t>, kTextCounts> g_text_counts{};
std::array<std::atomic<bool>, kTextCounts> g_text_told{};

void count_text(TextCount what, const std::string& warning) {
    g_text_counts[what].fetch_add(1, std::memory_order_relaxed);
    if (!warning.empty() && !g_text_told[what].exchange(true)) core::emit(core::Severity::Warning, "replication", warning);
}

// a StringId's text after its hash, so another process can read it: its byte count (0 when unknown or longer), then the bytes
void write_text(BitWriter& w, std::uint64_t hash) {
    const std::string_view text = hash != 0 ? schema::intern_text(schema::StringId{hash}) : std::string_view();
    const std::size_t n = text.size() <= kMaxSnapshotText ? text.size() : 0;
    if (n == 0 && !text.empty())
        count_text(kTooLong, "a StringId text of " + std::to_string(text.size()) + " bytes is longer than the " + std::to_string(kMaxSnapshotText) +
                                 " a snapshot carries: clients in other processes get its hash alone");
    w.varint(n);
    if (n != 0) w.bytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), n));
}

// the receiver keeps a text only under the hash it has
bool read_text(BitReader& r, std::uint64_t hash) {
    const std::uint64_t n = r.varint();
    if (!r.ok() || n > kMaxSnapshotText) return false;
    if (n == 0) return true;
    std::array<std::uint8_t, kMaxSnapshotText> bytes{};
    if (!r.bytes(std::span<std::uint8_t>(bytes.data(), static_cast<std::size_t>(n)))) return false;
    const std::string_view text(reinterpret_cast<const char*>(bytes.data()), static_cast<std::size_t>(n));
    if (core::fnv1a64(text) != hash) {
        count_text(kOtherHash, "a snapshot sent a text that is not its StringId's: the ghost keeps the hash alone");
        return true;
    }
    if (!core::valid_utf8(text)) {
        count_text(kNotUtf8, "a snapshot sent a StringId text that is no valid UTF-8: the ghost keeps the hash alone");
        return true;
    }
    switch (schema::learn_text(hash, text)) {
        case schema::Learnt::Added: count_text(kLearnt, {}); break;
        case schema::Learnt::Known: break;
        case schema::Learnt::Mismatch: count_text(kMismatch, "a snapshot sent another text for a StringId this process holds: the first text stays"); break;
        case schema::Learnt::Full:
            count_text(kFull, "the intern table holds " + std::to_string(schema::kMaxLearntTexts) + " texts from snapshots, its cap: later StringIds stay hashes");
            break;
    }
    return true;
}

void encode_value(const FieldOp& op, const std::uint8_t* b, const std::uint8_t* n, BitWriter& w, const EntityMap* map, Audience audience, bool texts) {
    for (std::uint32_t e = 0; e < op.count; ++e) {
        const std::uint8_t* x = b + op.offset + e * op.stride;
        const std::uint8_t* y = n + op.offset + e * op.stride;
        switch (op.code) {
            case FieldCode::Bool: w.bit(load<std::uint8_t>(y) != 0); break;
            case FieldCode::Unsigned: case FieldCode::Signed: {
                const std::uint64_t d = load_bits(y, op.width) - load_bits(x, op.width);
                w.packed(zigzag(sign_extend(d, op.width)), op.width);
                break;
            }
            case FieldCode::F32: case FieldCode::F64: case FieldCode::Quantized: case FieldCode::Stepped:
                // a change bit per lane; a lane on the grid as the difference of its integers, else as the difference of its bits
                for (std::uint32_t l = 0; l < op.lanes; ++l) {
                    const bool wide = op.f64;
                    const std::uint64_t was = wide ? load<std::uint64_t>(x + l * 8) : load<std::uint32_t>(x + l * 4);
                    const std::uint64_t is = wide ? load<std::uint64_t>(y + l * 8) : load<std::uint32_t>(y + l * 4);
                    w.bit(was != is);
                    if (was == is) continue;
                    const bool grid = (op.code == FieldCode::Quantized || op.code == FieldCode::Stepped) && on_grid(op, y, l);
                    if (op.code == FieldCode::Quantized || op.code == FieldCode::Stepped) w.bit(grid);
                    if (grid) {
                        const std::uint64_t zz = zigzag(wrapping_sub(quantize(op, lane(op, y, l)), quantize(op, lane(op, x, l))));
                        if (op.code == FieldCode::Stepped && op.f64) w.packed_varint(zz);
                        else w.packed(zz, 64);
                    }
                    else if (wide) w.packed(zigzag(static_cast<std::int64_t>(is - was)), 64);
                    else w.packed(zigzag(static_cast<std::int32_t>(static_cast<std::uint32_t>(is - was))), 32);
                }
                break;
            case FieldCode::Entity: {
                const std::uint64_t v = load<std::uint64_t>(y);
                const std::uint64_t g = v == 0 ? 0 : map != nullptr ? map->to_wire(v) : v;
                w.varint(g);
                break;
            }
            case FieldCode::Raw:
                w.write(load<std::uint64_t>(y), 64);
                if (op.text && texts) write_text(w, load<std::uint64_t>(y));
                break;
            case FieldCode::Struct: encode_ops(*op.nested, x, y, w, map, audience, texts); break;
            case FieldCode::Buffer: break;
        }
    }
}

void encode_ops(const Program& p, const std::uint8_t* base, const std::uint8_t* now, BitWriter& w, const EntityMap* map, Audience audience, bool texts) {
    for (const FieldOp& op : p.ops) {
        if (op.code == FieldCode::Buffer || !receives(op.send_to, audience)) continue;
        const bool changed = !op_equal(op, base, now, 0, true, audience);
        w.bit(changed);
        if (changed) encode_value(op, base, now, w, map, audience, texts);
    }
}

bool decode_ops(const Program& p, const std::uint8_t* base, BitReader& r, std::uint8_t* out, bool& non_finite, Audience audience = Audience::All, bool texts = false, bool parse_only = false);

// `non_finite` tells a refusal of a float lane that decoded to NaN or an infinity from a malformed stream.
bool decode_value(const FieldOp& op, const std::uint8_t* b, BitReader& r, std::uint8_t* out, bool& non_finite, Audience audience, bool texts, bool parse_only) {
    for (std::uint32_t e = 0; e < op.count; ++e) {
        const std::uint8_t* x = b + op.offset + e * op.stride;
        std::uint8_t* y = out + op.offset + e * op.stride;
        switch (op.code) {
            case FieldCode::Bool: store<std::uint8_t>(y, r.bit() ? 1 : 0); break;
            case FieldCode::Unsigned: case FieldCode::Signed: {
                const auto d = static_cast<std::uint64_t>(unzigzag(r.packed(op.width)));
                store_bits(y, load_bits(x, op.width) + d, op.width);
                break;
            }
            case FieldCode::F32: case FieldCode::F64: case FieldCode::Quantized: case FieldCode::Stepped:
                for (std::uint32_t l = 0; l < op.lanes; ++l) {
                    if (!r.bit()) continue;  // the lane kept its base value, which `out` already holds
                    const bool quantised = op.code == FieldCode::Quantized || op.code == FieldCode::Stepped;
                    const bool grid = quantised && r.bit();
                    if (grid) {
                        const std::int64_t delta = unzigzag((op.code == FieldCode::Stepped && op.f64) ? r.packed_varint() : r.packed(64));
                        if (!parse_only) {
                            std::int64_t q = 0;
                            if (!add_delta(op, quantize(op, lane(op, x, l)), delta, q)) return false;
                            set_lane(op, y, l, dequantize(op, q));
                        }
                    } else if (op.f64) {
                        const std::uint64_t delta = static_cast<std::uint64_t>(unzigzag(r.packed(64)));
                        if (!parse_only) store<std::uint64_t>(y + l * 8, load<std::uint64_t>(x + l * 8) + delta);
                    } else {
                        const std::uint32_t delta = static_cast<std::uint32_t>(unzigzag(r.packed(32)));
                        if (!parse_only) store<std::uint32_t>(y + l * 4, load<std::uint32_t>(x + l * 4) + delta);
                    }
                    if (!r.ok()) return false;
                    if (!parse_only && !std::isfinite(lane(op, y, l))) {
                        non_finite = true;
                        return false;
                    }
                    // a bounded lane's bits outside its range refuse the value
                    if (!parse_only && !grid && op.code == FieldCode::Quantized && !within_range(op, y, l)) return false;
                }
                break;
            case FieldCode::Entity: store<std::uint64_t>(y, r.varint()); break;
            case FieldCode::Raw: {
                const std::uint64_t raw = r.read(64);
                store<std::uint64_t>(y, raw);
                if (op.text && texts) {
                    if (parse_only) {
                        const std::uint64_t n = r.varint();
                        if (!r.ok() || n > kMaxSnapshotText) return false;
                        if (n != 0) {
                            std::array<std::uint8_t, kMaxSnapshotText> skip{};
                            if (!r.bytes(std::span<std::uint8_t>(skip.data(), static_cast<std::size_t>(n)))) return false;
                        }
                    } else if (!read_text(r, raw)) {
                        return false;
                    }
                }
                break;
            }
            case FieldCode::Struct:
                if (!decode_ops(*op.nested, x, r, y, non_finite, audience, texts, parse_only)) return false;
                break;
            case FieldCode::Buffer: break;
        }
    }
    return r.ok();
}

bool decode_ops(const Program& p, const std::uint8_t* base, BitReader& r, std::uint8_t* out, bool& non_finite, Audience audience, bool texts, bool parse_only) {
    for (const FieldOp& op : p.ops) {
        if (op.code == FieldCode::Buffer || !receives(op.send_to, audience)) continue;
        if (r.bit() && !decode_value(op, base, r, out, non_finite, audience, texts, parse_only)) return false;
    }
    return r.ok();
}

void restore_ops(const Program& p, const std::uint8_t* image, std::uint8_t* value, const EntityMap* map, Audience audience, bool server_only) {
    for (const FieldOp& op : p.ops) {
        if (op.code == FieldCode::Buffer || (server_only && op.prediction == Prediction::All) || !receives(op.send_to, audience)) continue;
        if (op.code == FieldCode::Struct) {
            for (std::uint32_t e = 0; e < op.count; ++e)
                restore_ops(*op.nested, image + op.offset + e * op.stride, value + op.offset + e * op.stride, map, audience, server_only);
            continue;
        }
        if (op.code == FieldCode::Entity) {
            for (std::uint32_t e = 0; e < op.count; ++e) {
                const std::uint64_t v = load<std::uint64_t>(image + op.offset + e * op.stride);
                store<std::uint64_t>(value + op.offset + e * op.stride, v == 0 || map == nullptr ? v : map->from_wire(v));
            }
            continue;
        }
        std::memcpy(value + op.offset, image + op.offset, static_cast<std::size_t>(op.count) * op.stride);
    }
}

void lerp_ops(const Program& p, const std::uint8_t* a, const std::uint8_t* b, float t, float teleport, std::uint8_t* out) {
    for (const FieldOp& op : p.ops) {
        if (op.code == FieldCode::Struct) {
            for (std::uint32_t e = 0; e < op.count; ++e) lerp_ops(*op.nested, a + op.offset + e * op.stride, b + op.offset + e * op.stride, t, teleport, out + op.offset + e * op.stride);
            continue;
        }
        if (!op.interpolate || (op.code != FieldCode::F32 && op.code != FieldCode::F64 && op.code != FieldCode::Quantized && op.code != FieldCode::Stepped)) continue;
        for (std::uint32_t e = 0; e < op.count; ++e) {
            const std::uint8_t* x = a + op.offset + e * op.stride;
            const std::uint8_t* y = b + op.offset + e * op.stride;
            std::uint8_t* o = out + op.offset + e * op.stride;
            if (op.position && teleport > 0) {
                double d2 = 0;
                for (std::uint32_t l = 0; l < 3; ++l) d2 += (lane(op, y, l) - lane(op, x, l)) * (lane(op, y, l) - lane(op, x, l));
                if (d2 > static_cast<double>(teleport) * static_cast<double>(teleport)) {
                    std::memcpy(o, y, op.stride);
                    continue;
                }
            }
            double sign = 1;
            if (op.rotation) {
                double dot = 0;
                for (std::uint32_t l = 0; l < 4; ++l) dot += lane(op, x, l) * lane(op, y, l);
                if (dot < 0) sign = -1;  // the short way round for a rotation
            }
            double len2 = 0;
            double v[4] = {};
            for (std::uint32_t l = 0; l < op.lanes && l < 4; ++l) {
                const double way = sign * lane(op, y, l) - lane(op, x, l);
                v[l] = lane(op, x, l) + (op.period > 0 ? std::remainder(way, op.period) : way) * static_cast<double>(t);
                len2 += v[l] * v[l];
            }
            const double norm = op.rotation && len2 > 0 ? 1.0 / std::sqrt(len2) : 1.0;
            for (std::uint32_t l = 0; l < op.lanes && l < 4; ++l) set_lane(op, o, l, v[l] * norm);
        }
    }
}

// Three-lane interpolated fields and rotations past b at the pace from a to b (t above 1), the rotation as a normalised linear step.
void extrapolate_ops(const Program& p, const std::uint8_t* a, const std::uint8_t* b, float t, std::uint8_t* out) {
    for (const FieldOp& op : p.ops) {
        if (op.code == FieldCode::Struct) {
            for (std::uint32_t e = 0; e < op.count; ++e) extrapolate_ops(*op.nested, a + op.offset + e * op.stride, b + op.offset + e * op.stride, t, out + op.offset + e * op.stride);
            continue;
        }
        if (!op.interpolate || !(op.position || op.rotation) || (op.code != FieldCode::F32 && op.code != FieldCode::F64 && op.code != FieldCode::Quantized && op.code != FieldCode::Stepped)) continue;
        for (std::uint32_t e = 0; e < op.count; ++e) {
            const std::uint8_t* x = a + op.offset + e * op.stride;
            const std::uint8_t* y = b + op.offset + e * op.stride;
            std::uint8_t* o = out + op.offset + e * op.stride;
            double sign = 1;
            if (op.rotation) {
                double dot = 0;
                for (std::uint32_t l = 0; l < 4; ++l) dot += lane(op, x, l) * lane(op, y, l);
                if (dot < 0) sign = -1;
            }
            double len2 = 0;
            double v[4] = {};
            for (std::uint32_t l = 0; l < op.lanes && l < 4; ++l) {
                const double from = sign * lane(op, x, l), to = lane(op, y, l);
                v[l] = to + (to - from) * (static_cast<double>(t) - 1.0);
                len2 += v[l] * v[l];
            }
            const double norm = op.rotation && len2 > 0 ? 1.0 / std::sqrt(len2) : 1.0;
            for (std::uint32_t l = 0; l < op.lanes && l < 4; ++l) set_lane(op, o, l, v[l] * norm);
        }
    }
}

}  // namespace

void entity_cells(const Program& p, const std::uint8_t* image, std::vector<std::uint64_t>& out, std::uint32_t except_offset) {
    fixed_cells(p, image, out, except_offset);
    if (p.buffers == 0 || p.buffers > 64) return;
    Section s[64];
    sections(p, image, s);
    std::uint32_t k = 0;
    for (const FieldOp& op : p.ops) {
        if (op.code != FieldCode::Buffer) continue;
        for (std::uint32_t i = 0; i < s[k].count && op.nested != nullptr; ++i) fixed_cells(*op.nested, s[k].data + static_cast<std::size_t>(i) * op.element_size, out);
        ++k;
    }
}

bool defaults_copy_as_bytes(const schema::Type& t) noexcept { return copy_verdict(t) == CopyVerdict::Bytes; }

bool defaults_copy_as_bytes(std::uint64_t type) noexcept {
    const schema::Type* t = schema::find_type(type);
    if (t == nullptr) return true;
    Programs& ps = programs();
    std::lock_guard lock(ps.mutex);
    return copies_locked(ps, *t, schema::layout_fingerprint(*t), effective_revision_locked(ps, *t));
}

const Program* replicated_program(std::uint64_t type) { return lookup(type, false); }
const Program* full_program(std::uint64_t type) { return lookup(type, true); }
const Program* command_program(std::uint64_t type) { return lookup(type, true, true); }

void capture(const Program& p, const void* component, std::vector<std::uint8_t>& out, const EntityMap* map, std::vector<NonFiniteLane>* non_finite) {
    detail::capture_image(p, component, out, map, non_finite, detail::Capture::Grid);
}

void detail::capture_image(const Program& p, const void* component, std::vector<std::uint8_t>& out, const EntityMap* map, std::vector<NonFiniteLane>* non_finite, Capture form) {
    const Prediction exact = form == Capture::Replay ? p.prediction : Prediction::None;
    const std::size_t at = out.size();
    const auto* src = static_cast<const std::uint8_t*>(component);
    out.insert(out.end(), src, src + p.type->size);
    NonFiniteSink sink{p.type->hash, 0, non_finite};
    normalise(p, out.data() + at, p.defaults.size() >= p.type->size ? p.defaults.data() : nullptr, sink, exact);
    if (map != nullptr) map_cells(p, out.data() + at, *map, true);
    for (const FieldOp& op : p.ops) {
        if (op.code != FieldCode::Buffer) continue;
        void* field = const_cast<std::uint8_t*>(src) + op.offset;
        const auto count = static_cast<std::uint32_t>(op.field->buffer_size != nullptr ? op.field->buffer_size(field) : 0);
        const auto* data = static_cast<const std::uint8_t*>(count != 0 && op.field->buffer_data != nullptr ? op.field->buffer_data(field) : nullptr);
        const std::size_t start = out.size();
        out.resize(start + 4 + static_cast<std::size_t>(count) * op.element_size);
        store<std::uint32_t>(out.data() + start, count);
        if (count != 0 && data != nullptr) std::memcpy(out.data() + start + 4, data, static_cast<std::size_t>(count) * op.element_size);
        for (std::uint32_t i = 0; i < count; ++i) {
            std::uint8_t* element = out.data() + start + 4 + static_cast<std::size_t>(i) * op.element_size;
            normalise(*op.nested, element, op.nested->defaults.size() >= op.element_size ? op.nested->defaults.data() : nullptr, sink, exact == Prediction::Mixed ? op.prediction : exact);
            if (map != nullptr) map_cells(*op.nested, element, *map, true);
        }
    }
}

bool within_schema(const Program& p, const std::uint8_t* image) noexcept { return image_within(p, const_cast<std::uint8_t*>(image), false); }
void clamp_to_schema(const Program& p, std::uint8_t* image) noexcept { (void)image_within(p, image, true); }

std::size_t image_size(const Program& p, const std::uint8_t* image) noexcept {
    std::size_t n = p.type->size;
    for (const FieldOp& op : p.ops)
        if (op.code == FieldCode::Buffer) n += 4 + static_cast<std::size_t>(load<std::uint32_t>(image + n)) * op.element_size;
    return n;
}

namespace {
void restore_fields(const Program& p, const std::uint8_t* image, void* component, const EntityMap* map, Audience audience, bool server_only) {
    auto* dst = static_cast<std::uint8_t*>(component);
    restore_ops(p, image, dst, map, audience, server_only);
    if (p.buffers == 0) return;
    Section s[64];
    if (p.buffers > 64) return;
    sections(p, image, s);
    std::uint32_t k = 0;
    for (const FieldOp& op : p.ops) {
        if (op.code != FieldCode::Buffer) continue;
        if ((server_only && op.prediction == Prediction::All) || !receives(op.send_to, audience)) {
            ++k;
            continue;
        }
        void* field = dst + op.offset;
        if (op.field->buffer_resize != nullptr && op.field->buffer_data != nullptr) {
            // A buffer with predicted elements also predicts its length.
            std::size_t n = s[k].count;
            if (server_only && op.prediction == Prediction::Mixed) n = op.field->buffer_size != nullptr ? std::min(n, op.field->buffer_size(field)) : 0;
            else op.field->buffer_resize(field, n);
            auto* data = static_cast<std::uint8_t*>(n != 0 ? op.field->buffer_data(field) : nullptr);
            for (std::size_t i = 0; i < n && data != nullptr; ++i)
                restore_ops(*op.nested, s[k].data + i * op.element_size, data + i * op.element_size, map, audience, server_only);
        }
        ++k;
    }
}
}  // namespace

void restore(const Program& p, const std::uint8_t* image, void* component, const EntityMap* map, Audience audience) {
    restore_fields(p, image, component, map, audience, false);
}

void detail::restore_server_fields(const Program& p, const std::uint8_t* image, void* component, const EntityMap* map, Audience audience) {
    restore_fields(p, image, component, map, audience, true);
}

bool equal(const Program& p, const std::uint8_t* a, const std::uint8_t* b) noexcept { return images_equal(p, a, b, 0, true); }
bool close(const Program& p, const std::uint8_t* a, const std::uint8_t* b, double epsilon, Audience audience) noexcept { return images_equal(p, a, b, epsilon, false, audience); }

namespace {
bool find_difference(const Program& p, const std::uint8_t* a, const std::uint8_t* b, double epsilon, Audience audience, FieldDifference& out, bool predicted_only) noexcept {
    out = FieldDifference{};
    if (p.buffers > 64) return false;
    Section sa[64], sb[64];
    if (p.buffers != 0) {
        sections(p, a, sa);
        sections(p, b, sb);
    }
    std::uint32_t slot = 0, k = 0;
    for (const FieldOp& op : p.ops) {
        const bool buffer = op.code == FieldCode::Buffer;
        if (receives(op.send_to, audience) && (!predicted_only || op.prediction != Prediction::None)) {
            if (!buffer) {
                if (op_apart(op, a, b, epsilon, slot, out, audience, predicted_only)) return true;
            } else if (sa[k].count != sb[k].count) {
                out.op = &op;
                out.slot = slot;
                out.a = sa[k].data - 4;
                out.b = sb[k].data - 4;
                out.numeric = true;
                out.count = true;
                out.gap = std::fabs(static_cast<double>(sa[k].count) - static_cast<double>(sb[k].count));
                return true;
            } else if (op.nested != nullptr) {
                for (std::uint32_t i = 0; i < sa[k].count; ++i)
                    if (nested_apart(*op.nested, sa[k].data + static_cast<std::size_t>(i) * op.element_size, sb[k].data + static_cast<std::size_t>(i) * op.element_size, epsilon, slot + 1, out, audience,
                                     predicted_only && op.prediction == Prediction::Mixed)) {
                        out.element = i;
                        return true;
                    }
            }
        }
        if (buffer) ++k;
        slot += op_leaves(op);
    }
    return false;
}
}  // namespace

bool first_difference(const Program& p, const std::uint8_t* a, const std::uint8_t* b, double epsilon, Audience audience, FieldDifference& out) noexcept {
    return find_difference(p, a, b, epsilon, audience, out, false);
}

bool detail::prediction_difference(const Program& p, const std::uint8_t* a, const std::uint8_t* b, double epsilon, Audience audience, FieldDifference& out) noexcept {
    return find_difference(p, a, b, epsilon, audience, out, true);
}

std::uint32_t leaf_count(const Program& p) noexcept { return leaves(p); }

std::string leaf_name(const Program& p, std::uint32_t slot) {
    std::string path;
    if (leaf_op(p, slot, &path) == nullptr) path.clear();
    return path;
}

double leaf_step(const Program& p, std::uint32_t slot) noexcept {
    const FieldOp* op = leaf_op(p, slot, nullptr);
    return op != nullptr && (op->code == FieldCode::Quantized || op->code == FieldCode::Stepped) ? op->step : 0.0;
}

void append_value(std::string& out, const FieldDifference& d, bool second) {
    const FieldOp* op = d.op;
    const std::uint8_t* x = second ? d.b : d.a;
    if (op == nullptr || x == nullptr) return;
    char text[64] = {};
    if (d.count) {
        std::snprintf(text, sizeof text, "%u elements", load<std::uint32_t>(x));
        out += text;
        return;
    }
    switch (op->code) {
        case FieldCode::Bool: out += load<std::uint8_t>(x) != 0 ? "true" : "false"; return;
        case FieldCode::Signed:
            std::snprintf(text, sizeof text, "%lld", static_cast<long long>(sign_extend(load_bits(x, op->width), op->width)));
            break;
        case FieldCode::Unsigned:
            std::snprintf(text, sizeof text, "%llu", static_cast<unsigned long long>(load_bits(x, op->width)));
            break;
        case FieldCode::Entity:
            std::snprintf(text, sizeof text, "ghost %llu", static_cast<unsigned long long>(load<std::uint64_t>(x)));
            break;
        case FieldCode::Raw:
            std::snprintf(text, sizeof text, "0x%016llx", static_cast<unsigned long long>(load<std::uint64_t>(x)));
            break;
        case FieldCode::Quantized: case FieldCode::Stepped: case FieldCode::F32: case FieldCode::F64: {
            if (op->lanes > 1) out += '(';
            for (std::uint32_t l = 0; l < op->lanes; ++l) {
                if (l != 0) out += ", ";
                std::snprintf(text, sizeof text, "%.9g", lane(*op, x, l));
                out += text;
            }
            if (op->lanes > 1) out += ')';
            return;
        }
        case FieldCode::Struct: case FieldCode::Buffer: return;
    }
    out += text;
}

void encode(const Program& p, const std::uint8_t* base, const std::uint8_t* now, BitWriter& w, const EntityMap* map, Audience audience) {
    if (base == nullptr) base = p.defaults.data();
    const bool texts = audience != Audience::All;  // a snapshot: another process reads it
    encode_ops(p, base, now, w, map, audience, texts);
    if (p.buffers == 0) return;
    Section sb[64], sn[64];
    if (p.buffers > 64) return;
    sections(p, base, sb);
    sections(p, now, sn);
    std::uint32_t k = 0;
    for (const FieldOp& op : p.ops) {
        if (op.code != FieldCode::Buffer) continue;
        if (!receives(op.send_to, audience)) {
            ++k;
            continue;
        }
        bool changed = sb[k].count != sn[k].count;
        for (std::uint32_t i = 0; !changed && i < sn[k].count; ++i)
            changed = !ops_equal(*op.nested, sb[k].data + static_cast<std::size_t>(i) * op.element_size, sn[k].data + static_cast<std::size_t>(i) * op.element_size, 0, true, audience);
        w.bit(changed);
        if (changed) {
            w.varint(sn[k].count);
            for (std::uint32_t i = 0; i < sn[k].count; ++i) {
                const std::uint8_t* from = i < sb[k].count ? sb[k].data + static_cast<std::size_t>(i) * op.element_size : op.nested->defaults.data();
                encode_ops(*op.nested, from, sn[k].data + static_cast<std::size_t>(i) * op.element_size, w, map, audience, texts);
            }
        }
        ++k;
    }
}

bool decode(const Program& p, const std::uint8_t* base, BitReader& r, std::vector<std::uint8_t>& out, Audience audience, bool parse_only) {
    return decode_checked(p, base, r, out, audience, parse_only) == Decoded::Ok;
}

Decoded decode_checked(const Program& p, const std::uint8_t* base, BitReader& r, std::vector<std::uint8_t>& out, Audience audience, bool parse_only) {
    bool non_finite = false;
    const auto refused = [&non_finite] { return non_finite ? Decoded::NonFinite : Decoded::Malformed; };
    if (base == nullptr) base = p.defaults.data();
    out.assign(base, base + p.type->size);
    const bool texts = audience != Audience::All;
    if (!decode_ops(p, base, r, out.data(), non_finite, audience, texts, parse_only)) return refused();
    if (p.buffers == 0) return r.ok() ? Decoded::Ok : Decoded::Malformed;
    Section sb[64];
    if (p.buffers > 64) return Decoded::Malformed;
    sections(p, base, sb);
    std::uint32_t k = 0;
    for (const FieldOp& op : p.ops) {
        if (op.code != FieldCode::Buffer) continue;
        if (!receives(op.send_to, audience) || !r.bit()) {
            const std::size_t at = out.size(), n = static_cast<std::size_t>(sb[k].count) * op.element_size;
            out.resize(at + 4 + n);
            store<std::uint32_t>(out.data() + at, sb[k].count);
            if (n != 0) std::memcpy(out.data() + at + 4, sb[k].data, n);
        } else {
            const std::uint64_t count = r.varint();
            // a buffer cannot be longer than the bits that describe it: every element costs one bit per field at least
            if (!r.ok() || count > r.remaining() + 1 || count > kMaxReceivedElements) return Decoded::Malformed;
            const std::size_t at = out.size();
            out.resize(at + 4 + static_cast<std::size_t>(count) * op.element_size);
            store<std::uint32_t>(out.data() + at, static_cast<std::uint32_t>(count));
            for (std::uint32_t i = 0; i < count; ++i) {
                const std::uint8_t* from = i < sb[k].count ? sb[k].data + static_cast<std::size_t>(i) * op.element_size : op.nested->defaults.data();
                std::uint8_t* to = out.data() + at + 4 + static_cast<std::size_t>(i) * op.element_size;
                std::memcpy(to, from, op.element_size);
                if (!decode_ops(*op.nested, from, r, to, non_finite, audience, texts, parse_only)) return refused();
            }
        }
        ++k;
    }
    return r.ok() ? Decoded::Ok : Decoded::Malformed;
}

void interpolate(const Program& p, const std::uint8_t* a, const std::uint8_t* b, float t, float teleport, std::vector<std::uint8_t>& out) {
    out.assign(a, a + image_size(p, a));
    lerp_ops(p, a, b, t, teleport, out.data());
}

void extrapolate(const Program& p, const std::uint8_t* a, const std::uint8_t* b, float t, std::vector<std::uint8_t>& out) {
    out.assign(b, b + image_size(p, b));
    extrapolate_ops(p, a, b, t, out.data());
}

SnapshotTextCounts snapshot_text_counts() noexcept {
    const auto at = [](std::size_t i) { return g_text_counts[i].load(std::memory_order_relaxed); };
    return SnapshotTextCounts{at(kLearnt), at(kOtherHash), at(kNotUtf8), at(kMismatch), at(kFull), at(kTooLong)};
}

std::size_t retired_program_count() noexcept {
    Programs& ps = programs();
    std::lock_guard lock(ps.mutex);
    return ps.retired_replicated.size() + ps.retired_full.size() + ps.retired_nested.size() + ps.retired_commands.size() +
           (ps.retired_transform_scale_only != nullptr ? 1u : 0u);
}

const Program* replicated_transform_scale_only_program() {
    const schema::Type* t = schema::find_type(core::fnv1a64("Transform"));
    if (t == nullptr) return nullptr;
    Programs& ps = programs();
    std::lock_guard lock(ps.mutex);
    const std::uint64_t layout = schema::layout_fingerprint(*t);
    const std::uint64_t revision = effective_revision_locked(ps, *t);
    Cached& c = ps.transform_scale_only;
    if (c.revision != revision || c.layout != layout || (c.program == nullptr && c.layout == 0)) {
        c.layout = layout;
        c.revision = revision;
        if (c.program != nullptr) ps.retired_transform_scale_only = std::move(c.program);
        std::unique_ptr<Program> full_tr = build(*t, false, true, false);
        std::erase_if(full_tr->ops, [](const FieldOp& op) { return op.field == nullptr || op.field->name != "scale"; });
        if (t->defaults != nullptr) capture(*full_tr, t->defaults, full_tr->defaults);
        else full_tr->defaults.assign(t->size, 0);
        c.program = std::move(full_tr);
    }
    return c.program.get();
}

std::size_t last_effective_revision_visits() noexcept {
    Programs& ps = programs();
    std::lock_guard lock(ps.mutex);
    return ps.last_effective_visits;
}

std::size_t coarse_float_report_count() noexcept {
    Programs& ps = programs();
    std::lock_guard lock(ps.mutex);
    return ps.coarse_floats.size();
}

namespace {

void destroy_received_value(std::uint64_t type, std::vector<std::uint8_t>& value) noexcept {
    if (type == 0 || value.empty()) return;
    const schema::Type* t = schema::find_type(type);
    if (t != nullptr && !t->trivial && t->destroy != nullptr && value.size() == t->size)
        t->destroy(value.data());
}

}  // namespace

ReceivedEvent::ReceivedEvent(const ReceivedEvent& other)
    : connection(other.connection), type(other.type), earlier_connection(other.earlier_connection) {
    if (other.value.empty()) return;
    const schema::Type* t = type != 0 ? schema::find_type(type) : nullptr;
    if (t != nullptr && !t->trivial && t->copy != nullptr && other.value.size() == t->size) {
        value.resize(t->size);
        t->copy(value.data(), other.value.data());
    } else {
        value = other.value;
    }
}

ReceivedEvent& ReceivedEvent::operator=(const ReceivedEvent& other) {
    if (this == &other) return *this;
    ReceivedEvent copy(other);
    *this = std::move(copy);
    return *this;
}

ReceivedEvent::ReceivedEvent(ReceivedEvent&& other) noexcept
    : connection(other.connection), type(other.type), value(std::move(other.value)), earlier_connection(other.earlier_connection) {
    other.type = 0;
    other.value.clear();
}

ReceivedEvent& ReceivedEvent::operator=(ReceivedEvent&& other) noexcept {
    if (this == &other) return *this;
    destroy_received_value(type, value);
    connection = other.connection;
    type = other.type;
    value = std::move(other.value);
    earlier_connection = other.earlier_connection;
    other.type = 0;
    other.value.clear();
    return *this;
}

ReceivedEvent::~ReceivedEvent() { destroy_received_value(type, value); }

}  // namespace jage::replication
