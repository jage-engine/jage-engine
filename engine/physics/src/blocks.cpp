// Static blocks: a chunk's static colliders as compound and heightfield bodies, prepared off the frame thread, added and removed in batches (manual 35).
#include "jolt.hpp"
#include "step.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>

#include "jage/core/profiler.hpp"

namespace jage::physics {

std::atomic<std::uint64_t>& detail::block_bytes() noexcept {
    static constinit std::atomic<std::uint64_t> bytes{0};
    return bytes;
}
JAGE_MEMORY_POOL("physics-blocks", "physics", "the chunks' static blocks, prepared or resident: shapes, records, terrain layers and welds", core::MemoryKind::Heap,
                 []() noexcept -> std::uint64_t { return detail::block_bytes().load(std::memory_order_relaxed); });

PreparedBlock::PreparedBlock() = default;
PreparedBlock::PreparedBlock(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
PreparedBlock::~PreparedBlock() = default;
PreparedBlock::PreparedBlock(PreparedBlock&&) noexcept = default;
PreparedBlock& PreparedBlock::operator=(PreparedBlock&&) noexcept = default;
bool PreparedBlock::ready() const noexcept { return impl_ != nullptr; }
std::uint32_t PreparedBlock::chunk() const noexcept { return impl_ ? impl_->chunk : kNoChunk; }
std::uint32_t PreparedBlock::bodies() const noexcept { return impl_ ? static_cast<std::uint32_t>(impl_->parts.size()) : 0; }
std::uint64_t PreparedBlock::shape_bytes() const noexcept { return impl_ ? impl_->bytes : 0; }
std::unique_ptr<PreparedBlock::Impl> PreparedBlock::release() noexcept { return std::move(impl_); }

namespace {

using namespace detail;

JPH::RefConst<JPH::Shape> make_shape(JPH::ShapeSettings& s, std::string& error) {
    JPH::ShapeSettings::ShapeResult r = s.Create();
    if (r.HasError()) { error = std::string(r.GetError().c_str()); return nullptr; }
    return r.Get();
}

std::string record_name(const StaticBlockDesc& d, std::size_t i) {
    char text[64];
    std::snprintf(text, sizeof text, "chunk %u record %016llx", d.chunk, static_cast<unsigned long long>(d.records[i].stable_id));
    return text;
}

bool finite(const Vec3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
bool finite(const Vec3d& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

bool finite(const StaticRecord& r) {
    for (const float v : r.matrix) if (!std::isfinite(v)) return false;
    const Quat& q = r.rotation;
    const float norm = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    return finite(r.size) && finite(r.center) && std::isfinite(norm) && norm > 0 && std::isfinite(r.friction) && std::isfinite(r.restitution);
}

// The block's origin in the frame of the records' translations and the terrain origin: zero for a relative desc.
JPH::Vec3 placement_base(const StaticBlockDesc& d) { return d.relative ? JPH::Vec3::sZero() : to_jolt(d.origin); }

}  // namespace

namespace {

using Groups = std::map<std::uint32_t, std::vector<std::uint32_t>>;  // layer and mask: their records in stable id order

// The quads of the ring of kTerrainHoleRing quads around a tile of `samples`.
std::size_t ring_quads(std::uint32_t samples) noexcept {
    const std::size_t q = samples - 1, n = q + 2 * kTerrainHoleRing;
    return n * n - q * q;
}

// Position (x, z) of the ring's (q + 2 r)^2 grid, the tile's quads at r to r + q - 1, as its index among the ring's quads.
std::size_t ring_index(std::int64_t x, std::int64_t z, std::int64_t q) noexcept { return detail::terrain_ring_index(x, z, q); }

bool cut_bit(std::span<const std::uint8_t> bits, std::size_t i) noexcept { return ((bits[i >> 3] >> (i & 7u)) & 1u) != 0; }

// The block's records, leaves and layer groups from the desc, checked; the shapes are left to the caller.
bool begin_block(const StaticBlockDesc& d, PreparedBlock::Impl& b, Groups& groups, std::string& error) {
    b.chunk = d.chunk;
    const bool frame_finite = std::isfinite(d.frame_ecef.x) && std::isfinite(d.frame_ecef.y) && std::isfinite(d.frame_ecef.z);
    const bool origin_finite = d.has_world_origin ? finite(d.world_origin) : finite(d.origin);
    if (!origin_finite || (d.terrain.samples != 0 && !finite(d.terrain.origin)) || (d.has_frame && !frame_finite)) {
        error = "chunk " + std::to_string(d.chunk) + ": the block's, frame's or terrain's origin is not finite";
        return false;
    }
    b.origin = d.has_world_origin ? to_jolt_r(d.world_origin) : JPH::RVec3(to_jolt(d.origin));
    b.absolute = d.has_world_origin;
    b.committed_origin = b.origin;
    b.committed_rotation = b.rotation;
    b.committed_frame = {d.frame_ecef.x, d.frame_ecef.y, d.frame_ecef.z};
    b.has_committed_frame = d.has_frame;
    const std::size_t n = d.records.size();
    if (n >= 0x00FFFFFFu) { error = "chunk " + std::to_string(d.chunk) + ": more than 16 million records"; return false; }
    b.stable_ids.resize(n);
    b.leaves.resize(n);
    b.record_part.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const StaticRecord& r = d.records[i];
        if (i > 0 && r.stable_id <= d.records[i - 1].stable_id) { error = record_name(d, i) + ": the records are not in ascending stable id order"; return false; }
        if (!finite(r)) { error = record_name(d, i) + ": its matrix, size, rotation, friction or restitution is not finite"; return false; }
        b.stable_ids[i] = r.stable_id;
        b.leaves[i] = Leaf{r.stable_id, r.friction, r.restitution, false, r.material};
        groups[(static_cast<std::uint32_t>(r.layer & 15u) << 16) | r.collides_with].push_back(static_cast<std::uint32_t>(i));
    }
    if (groups.size() > 255) { error = "chunk " + std::to_string(d.chunk) + ": more than 255 layer groups"; return false; }
    if (d.terrain.samples != 0) {
        const StaticTerrain& tr = d.terrain;
        if (tr.samples < 4) { error = "chunk " + std::to_string(d.chunk) + ": a terrain has at least 4 x 4 samples"; return false; }
        const std::size_t quads = static_cast<std::size_t>(tr.samples - 1) * (tr.samples - 1);
        if (tr.apron != 0 && tr.apron != kTerrainApron) { error = "chunk " + std::to_string(d.chunk) + ": a terrain apron is 0 or " + std::to_string(kTerrainApron) + " samples"; return false; }
        if (!tr.holes.empty() && tr.holes.size() != (quads + 7) / 8) { error = "chunk " + std::to_string(d.chunk) + ": the terrain's holes are not one bit per quad"; return false; }
        if (!tr.apron_holes.empty() && (tr.apron == 0 || tr.apron_holes.size() != (ring_quads(tr.samples) + 7) / 8)) {
            error = "chunk " + std::to_string(d.chunk) + ": the terrain's apron holes are not one bit per quad of the ring beyond its apron";
            return false;
        }
        const std::size_t field_quads = static_cast<std::size_t>(tr.samples + 2 * tr.apron - 1) * (tr.samples + 2 * tr.apron - 1);
        if (!tr.paint.empty() && tr.paint.size() != field_quads) { error = "chunk " + std::to_string(d.chunk) + ": the terrain's paint is not one layer per quad of the height field and its apron"; return false; }
        if (tr.layers.size() > 255) { error = "chunk " + std::to_string(d.chunk) + ": more than 255 terrain layers"; return false; }
        for (const TerrainLayerMaterial& l : tr.layers)
            if (!std::isfinite(l.friction) || !std::isfinite(l.restitution)) { error = "chunk " + std::to_string(d.chunk) + ": a terrain layer's friction or restitution is not finite"; return false; }
        b.terrain_id = tr.stable_id;
        b.terrain_leaf = Leaf{tr.stable_id, tr.friction, tr.restitution, false};
        b.terrain_paint.assign(tr.paint.begin(), tr.paint.end());
        b.terrain_layers.clear();
        for (const TerrainLayerMaterial& l : tr.layers) b.terrain_layers.push_back(Leaf{tr.stable_id, l.friction, l.restitution, false, l.material});
        b.terrain_samples = tr.samples;
        b.terrain_apron = tr.apron;
        b.terrain_holes.assign(tr.holes.begin(), tr.holes.end());
        b.terrain_apron_holes.assign(tr.apron_holes.begin(), tr.apron_holes.end());
    }
    return true;
}

// The parts without their shapes: the terrain first, then one per layer group in key order.
void block_parts(const StaticBlockDesc& d, const Groups& groups, PreparedBlock::Impl& b) {
    if (d.terrain.samples != 0) {
        BlockPart p;
        p.slot = 0;
        p.terrain = true;
        p.layer = d.terrain.layer & 15u;
        p.mask = d.terrain.collides_with;
        b.parts.push_back(std::move(p));
    }
    std::uint32_t slot = 1;
    for (const auto& [key, records] : groups) {
        BlockPart p;
        p.slot = slot++;
        p.layer = static_cast<std::uint8_t>(key >> 16);
        p.mask = static_cast<std::uint16_t>(key & 0xFFFFu);
        if (records.size() == 1) p.single = records.front();
        for (const std::uint32_t i : records) b.record_part[i] = static_cast<std::uint8_t>(b.parts.size());
        b.parts.push_back(std::move(p));
    }
}

JPH::AABox block_bounds(const PreparedBlock::Impl& b, const BlockPart& p) {
    return p.shape->GetWorldSpaceBounds(JPH::RMat44::sRotationTranslation(b.rotation, b.origin + JPH::RVec3(b.rotation * p.shape->GetCenterOfMass())), JPH::Vec3::sOne());
}

// Every part's root names its chunk and part; the bounds and the memory follow the shapes.
void finish_block(PreparedBlock::Impl& b) {
    JPH::Shape::VisitedShapes visited;
    b.bytes = 0;
    for (std::size_t k = 0; k < b.parts.size(); ++k) {
        BlockPart& p = b.parts[k];
        const_cast<JPH::Shape*>(p.shape.GetPtr())->SetUserData(block_user(b.chunk, static_cast<std::uint32_t>(k)));
        p.bounds = block_bounds(b, p);
        b.bytes += p.shape->GetStatsRecursive(visited).mSizeBytes;
    }
    prepare_block_welds(b);
    b.count();
}

class BytesOut final : public JPH::StreamOut {
public:
    explicit BytesOut(std::vector<std::uint8_t>& b) : bytes(b) {}
    void WriteBytes(const void* data, size_t n) override { const auto* c = static_cast<const std::uint8_t*>(data); bytes.insert(bytes.end(), c, c + n); }
    bool IsFailed() const override { return false; }
    std::vector<std::uint8_t>& bytes;
};
class BytesIn final : public JPH::StreamIn {
public:
    explicit BytesIn(std::span<const std::uint8_t> b) : b_(b) {}
    void ReadBytes(void* data, size_t n) override {
        if (n == 0) return;  // Jolt reads an empty array as (nullptr, 0)
        if (n > b_.size() - at_) { failed_ = true; std::memset(data, 0, n); return; }
        std::memcpy(data, b_.data() + at_, n);
        at_ += n;
    }
    // as std::istream: the end is reached by a read past it
    bool IsEOF() const override { return failed_; }
    bool IsFailed() const override { return failed_; }
    [[nodiscard]] std::size_t at() const noexcept { return at_; }
private:
    std::span<const std::uint8_t> b_;
    std::size_t at_ = 0;
    bool failed_ = false;
};

constexpr std::uint64_t kSavedBlockVersion = 5;  // 4: sharp static Box and Convex leaves (radius 0); 5: records and terrain layers name physics materials

}  // namespace

void terrain_apron_holes(std::uint32_t samples, const std::span<const std::uint8_t> (&neighbours)[9], std::vector<std::uint8_t>& ring) {
    ring.clear();
    if (samples < 4) return;
    const std::int64_t q = samples - 1, r = kTerrainHoleRing, n = q + 2 * r;
    const std::size_t own = static_cast<std::size_t>(q * q + 7) / 8;
    bool any = false;
    std::vector<std::uint8_t> bits((ring_quads(samples) + 7) / 8, 0);
    for (std::int64_t z = 0; z < n; ++z)
        for (std::int64_t x = 0; x < n; ++x) {
            const std::int64_t qx = x - r, qz = z - r;
            const std::int64_t ox = qx < 0 ? -1 : qx >= q ? 1 : 0, oz = qz < 0 ? -1 : qz >= q ? 1 : 0;
            if (ox == 0 && oz == 0) continue;
            const std::span<const std::uint8_t> nb = neighbours[(oz + 1) * 3 + ox + 1];
            const std::int64_t lx = qx - ox * q, lz = qz - oz * q;
            if (nb.size() != own || lx < 0 || lz < 0 || lx >= q || lz >= q || !cut_bit(nb, static_cast<std::size_t>(lz * q + lx))) continue;
            const std::size_t i = ring_index(x, z, q);
            bits[i >> 3] = static_cast<std::uint8_t>(bits[i >> 3] | (1u << (i & 7u)));
            any = true;
        }
    if (any) ring = std::move(bits);
}

bool terrain_no_collision(const StaticTerrain& t, std::vector<std::uint8_t>& out) {
    out.clear();
    if (t.samples < 4) return false;
    const std::int64_t s = t.samples, q = s - 1, a = t.apron, m = s + 2 * a, r = kTerrainHoleRing;
    const bool own = t.holes.size() == static_cast<std::size_t>(q * q + 7) / 8, ring = a != 0 && t.apron_holes.size() == (ring_quads(t.samples) + 7) / 8;
    if (!own && !ring) return false;
    const auto cut = [&](std::int64_t qx, std::int64_t qz) {
        if (qx >= 0 && qz >= 0 && qx < q && qz < q) return own && cut_bit(t.holes, static_cast<std::size_t>(qz * q + qx));
        if (!ring || qx < -r || qz < -r || qx >= q + r || qz >= q + r) return false;
        return cut_bit(t.apron_holes, ring_index(qx + r, qz + r, q));
    };
    // a sample whose four quads are cut, each looked at from the cut quads it is a corner of
    const auto corners = [&](std::int64_t qx, std::int64_t qz) {
        for (std::int64_t dz = 0; dz <= 1; ++dz)
            for (std::int64_t dx = 0; dx <= 1; ++dx) {
                const std::int64_t sx = qx + dx, sz = qz + dz;
                if (sx < -a || sz < -a || sx >= s + a || sz >= s + a || !cut(sx - 1, sz - 1) || !cut(sx, sz - 1) || !cut(sx - 1, sz) || !cut(sx, sz)) continue;
                if (out.empty()) out.assign(static_cast<std::size_t>(m * m + 7) / 8, 0);
                const std::size_t i = static_cast<std::size_t>((sz + a) * m + sx + a);
                out[i >> 3] = static_cast<std::uint8_t>(out[i >> 3] | (1u << (i & 7u)));
            }
    };
    if (own)
        for (std::size_t b = 0; b < t.holes.size(); ++b)
            for (std::uint32_t k = 0; t.holes[b] != 0 && k < 8; ++k)
                if (((t.holes[b] >> k) & 1u) != 0 && b * 8 + k < static_cast<std::size_t>(q * q)) corners(static_cast<std::int64_t>(b * 8 + k) % q, static_cast<std::int64_t>(b * 8 + k) / q);
    if (ring)
        for (std::int64_t z = 0; z < q + 2 * r; ++z)
            for (std::int64_t x = 0; x < q + 2 * r; ++x)
                if ((x < r || z < r || x >= q + r || z >= q + r) && cut_bit(t.apron_holes, ring_index(x, z, q))) corners(x - r, z - r);
    return !out.empty();
}

std::uint64_t static_block_format() noexcept {
    return (kSavedBlockVersion << 48) | (std::uint64_t{JPH_VERSION_MAJOR} << 32) | (std::uint64_t{JPH_VERSION_MINOR} << 16) | std::uint64_t{JPH_VERSION_PATCH};
}

bool save_static_block(const PreparedBlock& block, std::vector<std::uint8_t>& out, std::string& error) {
    out.clear();
    if (!block.ready()) { error = "the block was not prepared"; return false; }
    const PreparedBlock::Impl& b = *block.impl();
    const std::uint64_t format = static_block_format();
    const std::uint32_t head[2] = {static_cast<std::uint32_t>(b.parts.size()), 0};
    out.resize(16);
    std::memcpy(out.data(), &format, 8);
    std::memcpy(out.data() + 8, head, 8);
    BytesOut stream(out);
    JPH::Shape::ShapeToIDMap shapes;
    JPH::Shape::MaterialToIDMap materials;
    for (const BlockPart& p : b.parts) p.shape->SaveWithChildren(stream, shapes, materials);
    return true;
}

namespace {

// The terrain part's heightfield, 16 bits against the world's range, from the desc's heights.
bool build_terrain_part(const StaticBlockDesc& d, PreparedBlock::Impl& block, std::string& error) {
    const StaticTerrain& tr = d.terrain;
    const std::uint32_t m = tr.samples + 2 * tr.apron;
    if (tr.samples < 4 || tr.heights.size() != std::size_t{m} * m) { error = "chunk " + std::to_string(d.chunk) + ": the terrain needs (samples + 2 apron)^2 heights, at least 4 x 4 samples"; return false; }
    if (!(tr.spacing > 0) || !std::isfinite(tr.spacing)) { error = "chunk " + std::to_string(d.chunk) + ": the terrain's spacing is not a positive number"; return false; }
    for (const float h : tr.heights) if (!std::isfinite(h) || h == JPH::HeightFieldShapeConstants::cNoCollisionValue) { error = "chunk " + std::to_string(d.chunk) + ": a terrain height is not finite"; return false; }
    if (!(tr.min_height <= tr.max_height) || !std::isfinite(tr.min_height) || !std::isfinite(tr.max_height)) { error = "chunk " + std::to_string(d.chunk) + ": the terrain's range is not finite"; return false; }
    const float lead = static_cast<float>(tr.apron) * tr.spacing;
    JPH::HeightFieldShapeSettings s(tr.heights.data(), to_jolt(tr.origin) - placement_base(d) - JPH::Vec3(lead, 0, lead), JPH::Vec3(tr.spacing, 1, tr.spacing), m);
    // 16 bits against the world's range: a shared sample gets one code in both tiles, the apron makes the block ranges alike
    s.mBitsPerSample = 16;
    if (tr.max_height > tr.min_height) { s.mMinHeightValue = tr.min_height; s.mMaxHeightValue = tr.max_height; }
    // inside a hole Jolt's own no-collision samples remove the cut triangles, so it flags the rim edges active
    if (std::vector<std::uint8_t> holes; terrain_no_collision(tr, holes))
        for (std::size_t i = 0; i < s.mHeightSamples.size(); ++i)
            if (((holes[i >> 3] >> (i & 7u)) & 1u) != 0) s.mHeightSamples[i] = JPH::HeightFieldShapeConstants::cNoCollisionValue;
    BlockPart& p = block.parts.front();
    p.shape = make_shape(s, error);
    if (p.shape == nullptr) { error = "chunk " + std::to_string(d.chunk) + ": the terrain: " + error; return false; }
    return true;
}

bool restore_block(const StaticBlockDesc& d, std::span<const std::uint8_t> saved, bool build_terrain, PreparedBlock& out, std::string& error) {
    ensure_jolt();
    out = PreparedBlock{};
    std::uint64_t format = 0;
    std::uint32_t head[2] = {};
    if (saved.size() < 16) { error = "chunk " + std::to_string(d.chunk) + ": the saved block is shorter than its head"; return false; }
    std::memcpy(&format, saved.data(), 8);
    std::memcpy(head, saved.data() + 8, 8);
    if (format != static_block_format()) { error = "chunk " + std::to_string(d.chunk) + ": the saved block is of physics format " + std::to_string(format) + ", this engine's is " + std::to_string(static_block_format()); return false; }
    auto block = std::make_unique<PreparedBlock::Impl>();
    Groups groups;
    if (!begin_block(d, *block, groups, error)) return false;
    block_parts(d, groups, *block);
    const std::size_t built = build_terrain && d.terrain.samples != 0 ? 1 : 0;
    if (head[0] + built != block->parts.size()) { error = "chunk " + std::to_string(d.chunk) + ": the saved block has " + std::to_string(head[0]) + " parts, its records and terrain make " + std::to_string(block->parts.size() - built); return false; }
    if (built != 0 && !build_terrain_part(d, *block, error)) return false;
    BytesIn in(saved.subspan(16));
    JPH::Shape::IDToShapeMap shapes;
    JPH::Shape::IDToMaterialMap materials;
    for (std::size_t k = built; k < block->parts.size(); ++k) {
        JPH::Shape::ShapeResult r = JPH::Shape::sRestoreWithChildren(in, shapes, materials);
        if (!r.IsValid() || in.IsFailed()) { error = "chunk " + std::to_string(d.chunk) + ": a saved shape does not restore" + (r.HasError() ? std::string(": ") + r.GetError().c_str() : std::string()); return false; }
        block->parts[k].shape = r.Get();
    }
    if (in.at() + 16 != saved.size()) { error = "chunk " + std::to_string(d.chunk) + ": the saved block has bytes after its shapes"; return false; }
    finish_block(*block);
    out = PreparedBlock(std::move(block));
    return true;
}

}  // namespace

bool restore_static_block(const StaticBlockDesc& d, std::span<const std::uint8_t> saved, PreparedBlock& out, std::string& error) {
    JAGE_PROFILE_ZONE("physics.block.restore", "physics");
    return restore_block(d, saved, false, out, error);
}

bool restore_static_block_building_terrain(const StaticBlockDesc& d, std::span<const std::uint8_t> saved, PreparedBlock& out, std::string& error) {
    JAGE_PROFILE_ZONE("physics.block.restore", "physics");
    return restore_block(d, saved, true, out, error);
}

namespace {
JPH::RefConst<JPH::Shape> record_leaf(const StaticBlockDesc& d, std::size_t i, AffineGeometryCache& cache, const std::string& owner, JPH::Vec3& position, JPH::Quat& rotation, std::string& error) {
    const StaticRecord& r = d.records[i];
    const float* m = r.matrix;
    const JPH::Mat44 world(JPH::Vec4(m[0], m[1], m[2], 0), JPH::Vec4(m[3], m[4], m[5], 0), JPH::Vec4(m[6], m[7], m[8], 0), JPH::Vec4(JPH::Vec3(m[9], m[10], m[11]) - placement_base(d), 1));
    const JPH::Mat44 composed = world * JPH::Mat44::sRotationTranslation(to_jolt(r.rotation).Normalized(), to_jolt(r.center));
    return build_static_leaf(r.shape, r.size, r.mesh, 1000.0f, 0, composed, &cache, owner, position, rotation, error);
}

bool build_block(const StaticBlockDesc& d, const PreparedBlock* keep, PreparedBlock& out, std::string& error) {
    ensure_jolt();
    out = PreparedBlock{};
    auto block = std::make_unique<PreparedBlock::Impl>();
    Groups groups;
    if (!begin_block(d, *block, groups, error)) return false;
    block_parts(d, groups, *block);
    const StaticTerrain& tr = d.terrain;
    std::size_t part = 0;
    if (tr.samples != 0 && keep != nullptr) {
        const PreparedBlock::Impl* k = keep->impl();
        if (k == nullptr || k->parts.empty() || !k->parts.front().terrain || k->chunk != d.chunk) { error = "chunk " + std::to_string(d.chunk) + ": the block to keep the terrain of has none"; return false; }
        block->parts[part++].shape = k->parts.front().shape;
    } else if (tr.samples != 0) {
        if (!build_terrain_part(d, *block, error)) return false;
        ++part;
    }
    AffineGeometryCache cache;
    for (const auto& [key, records] : groups) {
        BlockPart& p = block->parts[part++];
        JPH::StaticCompoundShapeSettings compound;
        JPH::Vec3 single_position = JPH::Vec3::sZero();
        JPH::Quat single_rotation = JPH::Quat::sIdentity();
        JPH::RefConst<JPH::Shape> single;
        for (const std::uint32_t i : records) {
            JPH::Vec3 position;
            JPH::Quat rotation;
            const std::string owner = record_name(d, i);
            JPH::RefConst<JPH::Shape> leaf = record_leaf(d, i, cache, owner, position, rotation, error);
            if (leaf == nullptr) { error = owner + ": " + error; return false; }
            if (records.size() == 1) { single = leaf; single_position = position; single_rotation = rotation; continue; }
            compound.AddShape(position, rotation, leaf.GetPtr(), i);
        }
        if (records.size() == 1) {
            JPH::RotatedTranslatedShapeSettings placed(single_position, single_rotation, single);
            p.shape = make_shape(placed, error);
        } else {
            p.shape = make_shape(compound, error);
        }
        if (p.shape == nullptr) { error = "chunk " + std::to_string(d.chunk) + ": " + error; return false; }
    }
    finish_block(*block);
    out = PreparedBlock(std::move(block));
    return true;
}
}  // namespace

bool prepare_static_block(const StaticBlockDesc& d, PreparedBlock& out, std::string& error) {
    JAGE_PROFILE_ZONE("physics.block.prepare", "physics");
    return build_block(d, nullptr, out, error);
}

std::vector<RejectedRecord> rejected_static_records(const StaticBlockDesc& d) {
    JAGE_PROFILE_ZONE("physics.block.rejected", "physics");
    ensure_jolt();
    std::vector<RejectedRecord> out;
    AffineGeometryCache cache;
    for (std::size_t i = 0; i < d.records.size(); ++i) {
        JPH::Vec3 position;
        JPH::Quat rotation;
        std::string error;
        if (!finite(d.records[i])) error = "its matrix, size, rotation, friction or restitution is not finite";
        else if (record_leaf(d, i, cache, record_name(d, i), position, rotation, error) != nullptr) continue;
        out.push_back(RejectedRecord{d.records[i].stable_id, std::move(error)});
    }
    return out;
}

bool prepare_static_block_keeping_terrain(const StaticBlockDesc& d, const PreparedBlock& terrain, PreparedBlock& out, std::string& error) {
    JAGE_PROFILE_ZONE("physics.block.prepare", "physics");
    return build_block(d, &terrain, out, error);
}

bool reserve_static_blocks(ecs::World& world, std::uint32_t chunks, std::uint32_t layer_groups, std::string& error) {
    Table& t = table(world);
    const Changing changing(t);
    if (t.block_stride != 0) { error = "the static blocks of this world are reserved already"; return false; }
    if (chunks == 0 || layer_groups == 0 || layer_groups > 255) { error = "static blocks need at least one chunk and 1 to 255 layer groups"; return false; }
    const std::uint64_t ids = static_cast<std::uint64_t>(chunks) * (layer_groups + 1);
    const std::uint32_t limit = t.slot_limit != 0 ? std::min<std::uint32_t>(t.slot_limit, kMaxBodies) : kMaxBodies;
    if (t.next_slot + ids > limit) { error = "the physics world is full: " + std::to_string(ids) + " body ids for " + std::to_string(chunks) + " chunks do not fit"; return false; }
    t.block_base = t.next_slot;
    t.block_stride = layer_groups + 1;
    t.next_slot += static_cast<std::uint32_t>(ids);
    t.blocks.resize(chunks);
    t.welds.bodies.reserve(t.next_slot);
    ensure_system(t);  // the first commit adds bodies and creates nothing
    return true;
}

namespace {
// A block's pose in the world: its authored pose in Flat worlds and without an origin, through its frame on the Earth.
void place_block(PreparedBlock::Impl& block, const OriginFrame& now) {
    block.origin = block.committed_origin;
    block.rotation = block.committed_rotation;
    if (now.active && !now.flat && !block.absolute) {
        if (!block.has_committed_frame) {
            block.committed_frame = {now.origin.ecef.x, now.origin.ecef.y, now.origin.ecef.z};
            block.has_committed_frame = true;
        }
        scene::SceneOrigin authored = now.origin;
        authored.ecef = {block.committed_frame.x, block.committed_frame.y, block.committed_frame.z};
        const OriginFrame frame(authored);
        block.origin = frame.pos_to_world(from_jolt(JPH::Vec3(block.committed_origin)));
        block.rotation = frame.rot_to_world(from_jolt(block.committed_rotation));
    }
    for (BlockPart& part : block.parts) part.bounds = block_bounds(block, part);
}
}  // namespace

bool static_blocks_reserved(ecs::World& world, std::uint32_t chunks, std::uint32_t layer_groups) {
    const Table& t = table(world);
    return t.block_stride == layer_groups + 1 && t.blocks.size() == chunks;
}

bool commit_static_blocks(ecs::World& world, std::span<PreparedBlock> blocks, std::string& error) {
    JAGE_PROFILE_ZONE("physics.block.commit", "physics");
    Table& t = table(world);
    if (t.block_stride == 0) { error = "reserve_static_blocks first"; return false; }
    const Changing changing(t);
    follow_world_origin(world);
    std::vector<PreparedBlock*> order;
    for (PreparedBlock& b : blocks) {
        if (!b.ready()) { error = "a block was not prepared"; return false; }
        const std::uint32_t c = b.chunk();
        if (c >= t.blocks.size()) { error = "chunk " + std::to_string(c) + " is beyond the " + std::to_string(t.blocks.size()) + " reserved"; return false; }
        if (t.blocks[c]) { error = "chunk " + std::to_string(c) + "'s block is resident already"; return false; }
        if (b.impl()->parts.size() > t.block_stride || (!b.impl()->parts.empty() && b.impl()->parts.back().slot >= t.block_stride)) {
            error = "chunk " + std::to_string(c) + " has more layer groups than the " + std::to_string(t.block_stride - 1) + " reserved";
            return false;
        }
        order.push_back(&b);
    }
    std::sort(order.begin(), order.end(), [](PreparedBlock* a, PreparedBlock* b) { return a->chunk() < b->chunk(); });
    for (std::size_t i = 1; i < order.size(); ++i)
        if (order[i]->chunk() == order[i - 1]->chunk()) { error = "chunk " + std::to_string(order[i]->chunk()) + " is in the commit twice"; return false; }
    ensure_system(t);
    JPH::BodyInterface& bi = t.system->GetBodyInterfaceNoLock();
    std::vector<JPH::BodyID> ids;
    const OriginFrame now(world);
    for (PreparedBlock* b : order) {
        PreparedBlock::Impl& block = *b->impl();
        place_block(block, now);
        for (std::size_t k = 0; k < block.parts.size(); ++k) {
            BlockPart& p = block.parts[k];
            JPH::BodyCreationSettings s(p.shape, block.origin, block.rotation, JPH::EMotionType::Static, object_layer(p.layer, p.mask, false));
            s.mUserData = block_user(block.chunk, static_cast<std::uint32_t>(k));
            s.mFriction = p.terrain ? block.terrain_leaf.friction : 0.5f;
            s.mEnhancedInternalEdgeRemoval = p.terrain || has_mesh_or_heightfield(*p.shape);
            const JPH::BodyID id(t.block_base + block.chunk * t.block_stride + p.slot, 1);
            JPH::Body* body = bi.CreateBodyWithID(id, s);
            if (body == nullptr) {
                if (!ids.empty()) bi.DestroyBodies(ids.data(), static_cast<int>(ids.size()));
                error = "chunk " + std::to_string(block.chunk) + ": the physics world is full";
                return false;
            }
            p.id = id;
            ids.push_back(id);
        }
    }
    if (!ids.empty()) {
        JPH::BodyInterface::AddState state = bi.AddBodiesPrepare(ids.data(), static_cast<int>(ids.size()));
        bi.AddBodiesFinalize(ids.data(), static_cast<int>(ids.size()), state, JPH::EActivation::DontActivate);
        // Jolt wakes nothing on an add either: what slept where a block arrives would stay inside it
        for (PreparedBlock* b : order)
            for (const BlockPart& p : b->impl()->parts) {
                JPH::AABox bounds = p.bounds;
                bounds.ExpandBy(JPH::Vec3::sReplicate(0.05f));
                bi.ActivateBodiesInAABox(bounds, {}, {});
            }
    }
    for (PreparedBlock* b : order) {
        const std::uint32_t c = b->chunk();
        t.block_bodies += b->bodies();
        t.blocks[c] = b->release();
        ++t.blocks_resident;
        for (const BlockPart& p : t.blocks[c]->parts) {
            ground_changed(t, p.bounds);
            if (!p.terrain) weld_dirty(t, p.id);
        }
    }
    update_welds(t);
    return true;
}

namespace {
// Takes the resident blocks of `gone` (ascending, each resident) out of Jolt in one batched call and wakes what rested on them.
void detach_blocks(Table& t, std::span<const std::uint32_t> gone) {
    std::vector<JPH::BodyID> ids;
    for (const std::uint32_t c : gone) for (const BlockPart& p : t.blocks[c]->parts) ids.push_back(p.id);
    JPH::BodyInterface& bi = t.system->GetBodyInterfaceNoLock();
    if (!ids.empty()) {
        bi.RemoveBodies(ids.data(), static_cast<int>(ids.size()));
        bi.DestroyBodies(ids.data(), static_cast<int>(ids.size()));
    }
    // Jolt wakes nothing on a removal: what slept on a block would hang in the air
    for (const std::uint32_t c : gone) {
        for (BlockPart& p : t.blocks[c]->parts) {
            JPH::AABox bounds = p.bounds;
            ground_changed(t, bounds);
            bounds.ExpandBy(JPH::Vec3::sReplicate(0.05f));
            bi.ActivateBodiesInAABox(bounds, {}, {});
            p.id = JPH::BodyID();
        }
        t.block_bodies -= static_cast<std::uint32_t>(t.blocks[c]->parts.size());
        --t.blocks_resident;
    }
}
}  // namespace

namespace detail {
void map_static_blocks(Table& t, const OriginFrame& now) {
    JPH::BodyInterface& bi = t.system->GetBodyInterfaceNoLock();
    for (const std::unique_ptr<PreparedBlock::Impl>& stored : t.blocks) {
        if (!stored) continue;
        PreparedBlock::Impl& block = *stored;
        place_block(block, now);
        for (BlockPart& part : block.parts) {
            if (part.id.IsInvalid() || !bi.IsAdded(part.id)) continue;
            bi.SetPositionAndRotation(part.id, block.origin, block.rotation, JPH::EActivation::DontActivate);
        }
    }
}
}  // namespace detail

std::uint32_t remove_static_blocks(ecs::World& world, std::span<const std::uint32_t> chunks) {
    JAGE_PROFILE_ZONE("physics.block.remove", "physics");
    Table* t = find_table(world);
    if (t == nullptr || !t->system) return 0;
    const Changing changing(*t);
    follow_world_origin(world);
    std::vector<std::uint32_t> gone(chunks.begin(), chunks.end());
    std::sort(gone.begin(), gone.end());
    gone.erase(std::unique(gone.begin(), gone.end()), gone.end());
    std::erase_if(gone, [&](std::uint32_t c) { return c >= t->blocks.size() || !t->blocks[c]; });
    for (const std::uint32_t c : gone)
        for (const BlockPart& p : t->blocks[c]->parts)
            if (!p.terrain) weld_dirty(*t, p.id);
    detach_blocks(*t, gone);
    for (const std::uint32_t c : gone) t->blocks[c].reset();
    update_welds(*t);
    return static_cast<std::uint32_t>(gone.size());
}

bool take_static_block(ecs::World& world, std::uint32_t chunk, PreparedBlock& out) {
    JAGE_PROFILE_ZONE("physics.block.take", "physics");
    out = PreparedBlock{};
    Table* t = find_table(world);
    if (t == nullptr || !t->system || chunk >= t->blocks.size() || !t->blocks[chunk]) return false;
    const Changing changing(*t);
    follow_world_origin(world);
    for (const BlockPart& p : t->blocks[chunk]->parts)
        if (!p.terrain) weld_dirty(*t, p.id);
    const std::uint32_t gone[1] = {chunk};
    detach_blocks(*t, gone);
    out = PreparedBlock(std::move(t->blocks[chunk]));
    update_welds(*t);
    return true;
}

namespace detail {
std::uint32_t block_body_id(ecs::World& world, std::uint32_t chunk, std::uint32_t part) {
    const Table* t = find_table(world);
    if (t == nullptr || chunk >= t->blocks.size() || !t->blocks[chunk] || part >= t->blocks[chunk]->parts.size()) return JPH::BodyID::cInvalidBodyID;
    return t->blocks[chunk]->parts[part].id.GetIndexAndSequenceNumber();
}
}  // namespace detail

bool static_block_resident(ecs::World& world, std::uint32_t chunk) {
    const Table* t = find_table(world);
    return t != nullptr && chunk < t->blocks.size() && t->blocks[chunk] != nullptr;
}

bool static_block_origin(ecs::World& world, std::uint32_t chunk, Vec3& origin) {
    const Table* t = find_table(world);
    if (t == nullptr || chunk >= t->blocks.size() || !t->blocks[chunk]) return false;
    origin = OriginFrame(world).pos_to_local(t->blocks[chunk]->origin);
    return true;
}

bool replace_static_block_terrain(ecs::World& world, PreparedBlock&& ground, std::string& error) {
    JAGE_PROFILE_ZONE("physics.block.ground", "physics");
    Table* t = find_table(world);
    if (!ground.ready()) { error = "the ground was not prepared"; return false; }
    if (t != nullptr) follow_world_origin(world);
    const std::unique_ptr<PreparedBlock::Impl> fresh = ground.release();
    const std::string name = "chunk " + std::to_string(fresh->chunk);
    if (t == nullptr || !t->system || fresh->chunk >= t->blocks.size() || !t->blocks[fresh->chunk]) { error = name + ": its block is not resident"; return false; }
    PreparedBlock::Impl& block = *t->blocks[fresh->chunk];
    if (fresh->parts.size() != 1 || !fresh->parts.front().terrain || block.parts.empty() || !block.parts.front().terrain || fresh->terrain_samples != block.terrain_samples ||
        fresh->terrain_apron != block.terrain_apron || fresh->committed_origin != block.committed_origin) {
        error = name + ": the ground is not a terrain of the resident block's samples and origin";
        return false;
    }
    const Changing changing(*t);
    BlockPart& p = block.parts.front();
    const BlockPart& f = fresh->parts.front();
    JPH::BodyInterface& bi = t->system->GetBodyInterfaceNoLock();
    bi.SetShape(p.id, f.shape.GetPtr(), false, JPH::EActivation::DontActivate);
    p.shape = f.shape;
    JPH::AABox bounds = p.bounds;
    p.bounds = bi.GetTransformedShape(p.id).GetWorldSpaceBounds();
    bounds.Encapsulate(p.bounds);
    ground_changed(*t, bounds);
    bounds.ExpandBy(JPH::Vec3::sReplicate(0.05f));
    block.terrain_holes = fresh->terrain_holes;
    block.terrain_apron_holes = fresh->terrain_apron_holes;
    block.terrain_paint = fresh->terrain_paint;
    block.terrain_layers = fresh->terrain_layers;
    block.terrain_leaf = fresh->terrain_leaf;
    block.count();
    bi.ActivateBodiesInAABox(bounds, {}, {});
    return true;
}

bool static_block_terrain_height(const PreparedBlock& block, std::uint32_t x, std::uint32_t z, float& height) {
    const PreparedBlock::Impl* b = block.impl();
    if (b == nullptr || b->parts.empty() || !b->parts.front().terrain || x >= b->terrain_samples || z >= b->terrain_samples) return false;
    const auto& field = static_cast<const JPH::HeightFieldShape&>(*b->parts.front().shape);
    height = static_cast<float>((b->committed_origin + JPH::RVec3(b->committed_rotation * field.GetPosition(b->terrain_apron + x, b->terrain_apron + z))).GetY());
    return true;
}

namespace {

// the block's parts as world-space triangles, the terrain's uncut quads split as Jolt splits them; with `layers` each triangle's collider layer
void block_triangles(const PreparedBlock::Impl& block, std::vector<Vec3>& triangles, std::vector<std::uint8_t>* layers, const OriginFrame& frame) {
    for (const BlockPart& p : block.parts) {
        const std::size_t before = triangles.size();
        if (!p.terrain || (block.terrain_apron == 0 && block.terrain_holes.empty())) {
            world_triangles(*p.shape, block.origin + JPH::RVec3(block.rotation * p.shape->GetCenterOfMass()), block.rotation, frame, triangles);
        } else {
            const auto& field = static_cast<const JPH::HeightFieldShape&>(*p.shape);
            const std::uint32_t a = block.terrain_apron, q = block.terrain_samples - 1;
            const auto at = [&](std::uint32_t x, std::uint32_t y) { return frame.pos_to_local(block.origin + JPH::RVec3(block.rotation * field.GetPosition(x, y))); };
            for (std::uint32_t y = 0; y < q; ++y)
                for (std::uint32_t x = 0; x < q; ++x) {
                    const std::size_t i = static_cast<std::size_t>(y) * q + x;
                    if (!block.terrain_holes.empty() && ((block.terrain_holes[i >> 3] >> (i & 7u)) & 1u) != 0) continue;
                    const Vec3 v00 = at(a + x, a + y), v01 = at(a + x, a + y + 1), v11 = at(a + x + 1, a + y + 1), v10 = at(a + x + 1, a + y);
                    triangles.insert(triangles.end(), {v00, v01, v11, v00, v11, v10});
                }
        }
        if (layers != nullptr) layers->insert(layers->end(), (triangles.size() - before) / 3, p.layer);
    }
}

}  // namespace

bool static_block_triangles(ecs::World& world, std::uint32_t chunk, std::vector<Vec3>& triangles) {
    triangles.clear();
    const Table* t = find_table(world);
    if (t == nullptr || chunk >= t->blocks.size() || !t->blocks[chunk]) return false;
    block_triangles(*t->blocks[chunk], triangles, nullptr, OriginFrame(world));
    return true;
}

bool prepared_block_triangles(const PreparedBlock& block, std::vector<Vec3>& triangles, std::vector<std::uint8_t>& layers) {
    triangles.clear();
    layers.clear();
    if (block.impl() == nullptr) return false;
    block_triangles(*block.impl(), triangles, &layers, OriginFrame{});
    return true;
}

}  // namespace jage::physics
