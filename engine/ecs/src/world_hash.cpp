// The world hash: one XXH64 chain per part of the world state (manual chapter 06 "Determinism").
#include <cstring>
#include <vector>

#include "command_order.hpp"
#include "jage/core/hash.hpp"
#include "jage/ecs/ecs.hpp"

namespace jage::ecs {
namespace {

constexpr std::uint64_t kSeed = 0x4A41474557484153ULL;  // "JAGEWHAS"

std::uint64_t mix(std::uint64_t h, std::uint64_t v) noexcept { return core::xxh64(&v, sizeof v, h); }

std::uint64_t hash_fields(const schema::Type& t, const std::uint8_t* p, std::uint64_t h) {
    for (const schema::Field& f : t.fields) {
        const std::uint8_t* fp = p + f.offset;
        if (f.kind == schema::Kind::Buffer) {
            const std::size_t n = f.buffer_size(fp);
            h = mix(h, n);
            if (n == 0) continue;
            const auto* data = static_cast<const std::uint8_t*>(f.buffer_data(const_cast<std::uint8_t*>(fp)));
            const schema::Type* nested = f.element == schema::Kind::Struct ? schema::find_type(f.type) : nullptr;
            if (nested != nullptr) for (std::size_t i = 0; i < n; ++i) h = hash_fields(*nested, data + i * f.element_size, h);
            else h = core::xxh64(data, n * f.element_size, h);
        } else if (f.kind == schema::Kind::Struct) {
            const schema::Type* nested = schema::find_type(f.type);
            for (std::uint32_t i = 0; i < f.count; ++i) {
                const std::uint8_t* e = fp + static_cast<std::size_t>(i) * f.size;
                h = nested != nullptr ? hash_fields(*nested, e, h) : core::xxh64(e, f.size, h);
            }
        } else {
            h = core::xxh64(fp, static_cast<std::size_t>(f.size) * f.count, h);
        }
    }
    return h;
}

// `rows` instances of a column's type back to back: dense as one range, otherwise field by field.
std::uint64_t hash_rows(const Archetype::Column& c, std::span<const std::pair<std::uint32_t, std::uint32_t>> spans, const std::uint8_t* p, std::size_t rows,
                        std::vector<std::uint8_t>& staging, std::uint64_t h) {
    const std::size_t size = c.size;
    if (c.dense) return core::xxh64(p, size * rows, h);
    if (!spans.empty()) {
        staging.clear();
        for (std::size_t r = 0; r < rows; ++r)
            for (const auto& [offset, n] : spans) staging.insert(staging.end(), p + r * size + offset, p + r * size + offset + n);
        return core::xxh64(staging.data(), staging.size(), h);
    }
    for (std::size_t r = 0; r < rows; ++r) h = hash_fields(*c.schema, p + r * size, h);
    return h;
}

}  // namespace

struct WorldHasher {
    static WorldHash run(const World& w) {
        WorldHash out;
        out.parts.push_back(WorldHashPart{"tick", 0, mix(kSeed, w.tick_)});

        std::uint64_t ents = mix(kSeed, w.generations_.size());
        ents = core::xxh64(w.generations_.data(), w.generations_.size() * sizeof(std::uint32_t), ents);
        ents = mix(ents, w.free_.size());
        ents = core::xxh64(w.free_.data(), w.free_.size() * sizeof(std::uint32_t), ents);
        ents = mix(ents, w.alive_);
        out.parts.push_back(WorldHashPart{"entities", 0, ents});

        std::uint64_t layout = mix(kSeed, w.archetypes_.size());
        std::vector<WorldHashPart> components;  // in order of first appearance
        std::vector<std::uint8_t> staging;
        for (std::size_t ai = 0; ai < w.archetypes_.size(); ++ai) {
            const Archetype& a = *w.archetypes_[ai];
            layout = mix(layout, a.columns_.size());
            for (const Archetype::Column& c : a.columns_) layout = mix(layout, c.type);
            layout = mix(layout, a.shared_.size());
            for (const SharedValue& sv : a.shared_) { layout = mix(layout, sv.type); layout = mix(layout, sv.value); }
            layout = mix(layout, a.capacity_);
            layout = mix(layout, a.chunks_.size());
            std::vector<std::size_t> part(a.columns_.size());
            for (std::size_t k = 0; k < a.columns_.size(); ++k) {
                const Archetype::Column& c = a.columns_[k];
                std::size_t i = 0;
                while (i < components.size() && components[i].type != c.type) ++i;
                if (i == components.size()) components.push_back(WorldHashPart{c.schema->name, c.type, mix(kSeed, c.type)});
                part[k] = i;
            }
            for (std::size_t ci = 0; ci < a.chunks_.size(); ++ci) {
                const Archetype::Chunk& ch = *a.chunks_[ci];
                layout = mix(layout, ch.count);
                layout = mix(layout, ch.enabled_version);
                static_assert(sizeof(Entity) == 8, "entity rows hash as two packed 32-bit words");
                layout = core::xxh64(ch.entities.data(), ch.count * sizeof(Entity), layout);
                const std::size_t words = (ch.count + 63) / 64;
                for (std::size_t wi = 0; wi < words; ++wi) {
                    const std::size_t bits = ch.count - wi * 64;
                    const std::uint64_t mask = bits >= 64 ? ~std::uint64_t{0} : ((std::uint64_t{1} << bits) - 1);
                    layout = mix(layout, ch.enabled[wi] & mask);
                    for (std::uint32_t k = 0; k < a.enableable_; ++k) layout = mix(layout, ch.component_bits[std::size_t{k} * a.words_ + wi] & mask);
                }
                for (std::size_t k = 0; k < a.columns_.size(); ++k) {
                    const Archetype::Column& c = a.columns_[k];
                    if (c.schema != nullptr && c.schema->presentation) continue;  // presentation state: frame-rate dependent by design
                    std::uint64_t& h = components[part[k]].hash;
                    h = mix(h, ai);
                    h = mix(h, ci);
                    h = mix(h, ch.count);
                    h = mix(h, ch.versions[k]);
                    h = hash_rows(c, a.field_spans_[k], ch.data + c.offset, ch.count, staging, h);
                }
            }
        }
        out.parts.push_back(WorldHashPart{"layout", 0, layout});
        out.parts.insert(out.parts.end(), components.begin(), components.end());

        // pending commands in playback order; the key goes in where it changes, not the worker
        std::vector<CommandOrder::Ref> order;
        CommandOrder::collect(w, order);
        // a placeholder hashes as its scope's first key plus its number, never its worker slot
        std::vector<std::vector<CommandKey>> scope_keys(w.buffers_.size());
        for (std::size_t b = 0; b < w.buffers_.size(); ++b) {
            const CommandBuffer& buf = *w.buffers_[b];
            scope_keys[b].assign(buf.scope_placeholders_.size(), CommandKey{});
            std::vector<bool> seen(buf.scope_placeholders_.size(), false);
            for (const CommandBuffer::Segment& seg : buf.segments_)
                if (seg.scope < seen.size() && !seen[seg.scope]) { seen[seg.scope] = true; scope_keys[b][seg.scope] = seg.key; }
        }
        auto mix_entity = [&](std::uint64_t h, Entity e) {
            if ((e.generation & CommandBuffer::kPlaceholder) == 0) return mix(h, e.id());
            const std::uint32_t slot = (e.generation & ~CommandBuffer::kPlaceholder) >> CommandBuffer::kScopeBits;
            const std::uint32_t scope = e.generation & (CommandBuffer::kMaxScopes - 1);
            CommandKey key{};
            if (slot < scope_keys.size() && scope < scope_keys[slot].size()) key = scope_keys[slot][scope];
            h = mix(h, 0xFFFFFFFFFFFFFFFFULL);  // a placeholder, never a real id (real generations stay below the high bit)
            h = mix(h, key.epoch);
            h = mix(h, key.group);
            h = mix(h, key.item);
            return mix(h, 0xFFFFFFFFu - e.index);
        };
        std::uint64_t cmds = mix(kSeed, 0);
        bool first = true;
        CommandKey last{};
        std::size_t records = 0;
        for (const CommandOrder::Ref& ref : order) {
            const CommandBuffer& b = *w.buffers_[ref.slot];
            const CommandBuffer::Segment& seg = b.segments_[ref.segment];
            const std::uint32_t end = CommandOrder::end(b, ref.segment);
            if (seg.first == end) continue;
            if (first || seg.key != last) {
                cmds = mix(cmds, seg.key.epoch);
                cmds = mix(cmds, seg.key.group);
                cmds = mix(cmds, seg.key.item);
                last = seg.key;
                first = false;
            }
            for (std::uint32_t i = seg.first; i < end; ++i) {
                const CommandBuffer::Record& r = b.ops_[i];
                cmds = mix(cmds, static_cast<std::uint64_t>(r.op) | (static_cast<std::uint64_t>(r.flag) << 8));
                cmds = mix_entity(cmds, r.e);
                cmds = mix(cmds, r.type);
                cmds = mix(cmds, r.shared);
                cmds = mix(cmds, r.data_size);
                const std::uint8_t* data = r.op == CommandBuffer::Op::Set ? CommandOrder::value(b, r) : b.data_.data() + r.data_offset;
                const schema::Type* st = r.op == CommandBuffer::Op::Set ? schema::find_type(r.type) : nullptr;
                if (st != nullptr && st->size == r.data_size) cmds = hash_fields(*st, data, cmds);
                else if (r.data_size != 0) cmds = core::xxh64(data, r.data_size, cmds);
                ++records;
            }
        }
        cmds = mix(cmds, records);
        out.parts.push_back(WorldHashPart{"commands", 0, cmds});

        std::uint64_t total = kSeed;
        for (const WorldHashPart& p : out.parts) {
            total = mix(total, p.type != 0 ? p.type : core::fnv1a64(p.name));
            total = mix(total, p.hash);
        }
        out.value = total;
        return out;
    }
};

WorldHash hash_world(const World& w) { return WorldHasher::run(w); }
std::uint64_t world_hash(const World& w) { return WorldHasher::run(w).value; }
std::uint64_t value_hash(const schema::Type& type, const void* value, std::uint64_t seed) { return hash_fields(type, static_cast<const std::uint8_t*>(value), seed); }

}  // namespace jage::ecs
