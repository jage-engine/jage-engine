// The tile set format: `nav/<scene>.jagenav` and section 7 of a server chunk package (manual 47, "Formats").
#include <algorithm>
#include <cmath>
#include <cstring>

#include "recast.hpp"
#include "jage/core/hash.hpp"

namespace jage::navigation {
namespace {

constexpr std::uint32_t kMagic = 0x564e4653u;  // "SFNV"
constexpr std::size_t kHeadBytes = 64;
constexpr std::size_t kEntryBytes = 32;
constexpr std::size_t kProfileBytes = 64;

std::size_t align8(std::size_t v) { return (v + 7) & ~std::size_t{7}; }

template <typename T> void put(std::vector<std::uint8_t>& b, std::size_t at, T v) { std::memcpy(b.data() + at, &v, sizeof v); }
template <typename T> T get(std::span<const std::uint8_t> b, std::size_t at) {
    T v;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

bool tile_less(std::int32_t az, std::int32_t ax, std::uint32_t al, std::int32_t bz, std::int32_t bx, std::uint32_t bl) {
    if (az != bz) return az < bz;
    if (ax != bx) return ax < bx;
    return al < bl;
}

void write_profile(std::vector<std::uint8_t>& b, std::size_t at, const NavProfile& p) {
    const float f[] = {p.height, p.radius, p.climb, p.slope, p.cell, p.cell_height, p.tile, p.snap.x, p.snap.y, p.snap.z, p.max_water_depth, p.edge_error};
    std::memcpy(b.data() + at, f, sizeof f);
    put(b, at + sizeof f, p.layers);
}

NavProfile read_profile(std::span<const std::uint8_t> b, std::size_t at) {
    float f[12];
    std::memcpy(f, b.data() + at, sizeof f);
    NavProfile p;
    p.height = f[0]; p.radius = f[1]; p.climb = f[2]; p.slope = f[3]; p.cell = f[4]; p.cell_height = f[5]; p.tile = f[6];
    p.snap = Vec3{f[7], f[8], f[9]};
    p.max_water_depth = f[10];
    p.edge_error = f[11];
    p.layers = get<std::uint32_t>(b, at + sizeof f);
    return p;
}

}  // namespace

std::vector<std::uint8_t> write_tile_set(const TileSet& set) {
    std::size_t tiles = 0;
    for (const auto& p : set.profiles) tiles += p.tiles.size();
    const std::size_t dir = kHeadBytes, entries = dir + set.profiles.size() * kProfileBytes;
    std::size_t data = entries + tiles * kEntryBytes;
    std::size_t size = data;
    for (const auto& p : set.profiles)
        for (const BakedTile& t : p.tiles) size = align8(align8(size) + t.layer_data.size()) + t.mesh_data.size();
    std::vector<std::uint8_t> b(align8(size), 0);
    put(b, 0, kMagic);
    put(b, 4, kTileSetVersion);
    put(b, 8, set.settings_hash);
    put(b, 16, static_cast<std::uint32_t>(set.profiles.size()));
    put(b, 20, static_cast<std::uint32_t>(tiles));
    put(b, 24, static_cast<std::uint64_t>(b.size()));
    std::size_t entry = 0;
    for (std::size_t p = 0; p < set.profiles.size(); ++p) {
        const std::size_t d = dir + p * kProfileBytes;
        put(b, d, static_cast<std::uint32_t>(entry));
        put(b, d + 4, static_cast<std::uint32_t>(set.profiles[p].tiles.size()));
        write_profile(b, d + 8, set.profiles[p].profile);
        for (const BakedTile& t : set.profiles[p].tiles) {
            const std::size_t e = entries + entry * kEntryBytes;
            data = align8(data);
            const std::size_t lo = data;
            if (!t.layer_data.empty()) std::memcpy(b.data() + lo, t.layer_data.data(), t.layer_data.size());
            data = align8(lo + t.layer_data.size());
            const std::size_t mo = data;
            if (!t.mesh_data.empty()) std::memcpy(b.data() + mo, t.mesh_data.data(), t.mesh_data.size());
            data = mo + t.mesh_data.size();
            put(b, e, static_cast<std::int16_t>(t.x));
            put(b, e + 2, static_cast<std::int16_t>(t.z));
            put(b, e + 4, t.layer);
            put(b, e + 8, t.polygons);
            put(b, e + 12, static_cast<std::uint32_t>(lo));
            put(b, e + 16, static_cast<std::uint32_t>(t.layer_data.size()));
            put(b, e + 20, static_cast<std::uint32_t>(mo));
            put(b, e + 24, static_cast<std::uint32_t>(t.mesh_data.size()));
            ++entry;
        }
    }
    return b;
}

bool view_tile_set(std::span<std::uint8_t> bytes, TileSetView& out, std::string& error) {
    out = TileSetView{};
    const std::span<const std::uint8_t> b(bytes.data(), bytes.size());
    if (b.size() < kHeadBytes || get<std::uint32_t>(b, 0) != kMagic) { error = "not a navigation tile set"; return false; }
    if (get<std::uint32_t>(b, 4) != kTileSetVersion) { error = "tile set format " + std::to_string(get<std::uint32_t>(b, 4)) + ", this engine reads " + std::to_string(kTileSetVersion) + ": bake the tiles again"; return false; }
    if ((reinterpret_cast<std::uintptr_t>(bytes.data()) & 7u) != 0) { error = "a tile set must start on an 8-byte boundary"; return false; }
    if (get<std::uint64_t>(b, 24) != b.size()) { error = "the tile set's size does not match its head"; return false; }
    const std::uint32_t profiles = get<std::uint32_t>(b, 16), tiles = get<std::uint32_t>(b, 20);
    if (profiles > kMaxProfiles) { error = "the tile set names more than 8 profiles"; return false; }
    const std::size_t entries = kHeadBytes + std::size_t{profiles} * kProfileBytes;
    if (entries + std::size_t{tiles} * kEntryBytes > b.size()) { error = "the tile set's table runs past its end"; return false; }
    out.settings_hash = get<std::uint64_t>(b, 8);
    out.profiles.resize(profiles);
    std::size_t expect = 0;
    for (std::uint32_t p = 0; p < profiles; ++p) {
        const std::size_t d = kHeadBytes + std::size_t{p} * kProfileBytes;
        const std::uint32_t first = get<std::uint32_t>(b, d), count = get<std::uint32_t>(b, d + 4);
        if (first != expect || std::size_t{first} + count > tiles) { error = "profile " + std::to_string(p) + "'s tiles lie outside the table"; return false; }
        expect = std::size_t{first} + count;
        out.profiles[p].profile = read_profile(b, d + 8);
        NavSettings one;
        one.profiles.push_back(out.profiles[p].profile);
        if (std::string why; !validate(one, 0, why)) { error = "profile " + std::to_string(p) + " of the tile set: " + why; return false; }
        out.profiles[p].tiles.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::size_t e = entries + (std::size_t{first} + i) * kEntryBytes;
            TileView t;
            t.x = get<std::int16_t>(b, e);
            t.z = get<std::int16_t>(b, e + 2);
            t.layer = get<std::uint32_t>(b, e + 4);
            t.polygons = get<std::uint32_t>(b, e + 8);
            const std::size_t lo = get<std::uint32_t>(b, e + 12), ls = get<std::uint32_t>(b, e + 16), mo = get<std::uint32_t>(b, e + 20), ms = get<std::uint32_t>(b, e + 24);
            if (lo % 8 != 0 || mo % 8 != 0 || lo > b.size() || ls > b.size() - lo || mo > b.size() || ms > b.size() - mo || ms < sizeof(dtMeshHeader) || t.polygons > kMaxTilePolygons) {
                error = "tile " + std::to_string(t.x) + "," + std::to_string(t.z) + " layer " + std::to_string(t.layer) + " lies outside the tile set";
                return false;
            }
            if (!out.profiles[p].tiles.empty()) {
                const TileView& prev = out.profiles[p].tiles.back();
                if (!tile_less(prev.z, prev.x, prev.layer, t.z, t.x, t.layer)) { error = "profile " + std::to_string(p) + "'s tiles are not in (z, x, layer) order"; return false; }
            }
            dtMeshHeader h;
            std::memcpy(&h, b.data() + mo, sizeof h);
            if (h.magic != DT_NAVMESH_MAGIC || h.version != DT_NAVMESH_VERSION || h.x != t.x || h.y != t.z || h.layer != static_cast<int>(t.layer) || h.polyCount != static_cast<int>(t.polygons) ||
                h.offMeshConCount != 0) {
                error = "tile " + std::to_string(t.x) + "," + std::to_string(t.z) + " layer " + std::to_string(t.layer) + ": its Detour head does not match the table";
                return false;
            }
            // in 64 bits: a hostile count cannot overflow the sum
            const auto section = [](std::uint64_t unit, int count) { return (unit * static_cast<std::uint64_t>(std::max(0, count)) + 3) & ~std::uint64_t{3}; };
            const std::uint64_t need = section(sizeof(dtMeshHeader), 1) + section(12, h.vertCount) + section(sizeof(dtPoly), h.polyCount) + section(sizeof(dtLink), h.maxLinkCount) +
                                       section(sizeof(dtPolyDetail), h.detailMeshCount) + section(12, h.detailVertCount) + section(4, h.detailTriCount) + section(sizeof(dtBVNode), h.bvNodeCount);
            if (h.vertCount < 0 || h.maxLinkCount < 1 || h.detailVertCount < 0 || h.detailTriCount < 0 || h.bvNodeCount < 0 || h.detailMeshCount != h.polyCount || need != static_cast<std::uint64_t>(ms)) {
                error = "tile " + std::to_string(t.x) + "," + std::to_string(t.z) + " layer " + std::to_string(t.layer) + ": its Detour sections do not add up to its size";
                return false;
            }
            t.layer_data = bytes.subspan(lo, ls);
            t.mesh_data = bytes.subspan(mo, ms);
            out.profiles[p].tiles.push_back(t);
        }
    }
    if (expect != tiles) { error = "the tile set's profiles do not cover its table"; return false; }
    return true;
}

namespace detail {

const char* tile_mesh_defect(std::span<const std::uint8_t> mesh_data) {
    if (mesh_data.size() < sizeof(dtMeshHeader)) return "its Detour sections do not add up to its size";
    std::vector<std::uint64_t> aligned((mesh_data.size() + 7) / 8);
    std::memcpy(aligned.data(), mesh_data.data(), mesh_data.size());
    const auto* at = reinterpret_cast<const std::uint8_t*>(aligned.data());
    const auto& h = *reinterpret_cast<const dtMeshHeader*>(at);
    const auto section = [](std::uint64_t unit, int count) { return (unit * static_cast<std::uint64_t>(std::max(0, count)) + 3) & ~std::uint64_t{3}; };
    const std::uint64_t need = section(sizeof(dtMeshHeader), 1) + section(12, h.vertCount) + section(sizeof(dtPoly), h.polyCount) + section(sizeof(dtLink), h.maxLinkCount) +
                               section(sizeof(dtPolyDetail), h.detailMeshCount) + section(12, h.detailVertCount) + section(4, h.detailTriCount) + section(sizeof(dtBVNode), h.bvNodeCount);
    if (h.magic != DT_NAVMESH_MAGIC || h.version != DT_NAVMESH_VERSION || h.offMeshConCount != 0 || h.vertCount < 0 || h.polyCount < 0 || h.maxLinkCount < 1 ||
        h.detailVertCount < 0 || h.detailTriCount < 0 || h.bvNodeCount < 0 || h.detailMeshCount != h.polyCount || need != static_cast<std::uint64_t>(mesh_data.size()))
        return "its Detour sections do not add up to its size";
    constexpr const char* kOutside = "its polygons point outside its own bytes";
    const auto next = [&at](std::size_t unit, int count) { const std::uint8_t* p = at; at += (unit * static_cast<std::size_t>(std::max(0, count)) + 3) & ~std::size_t{3}; return p; };
    (void)next(sizeof(dtMeshHeader), 1);
    const auto* verts = reinterpret_cast<const float*>(next(12, h.vertCount));
    const auto* polys = reinterpret_cast<const dtPoly*>(next(sizeof(dtPoly), h.polyCount));
    (void)next(sizeof(dtLink), h.maxLinkCount);
    const auto* meshes = reinterpret_cast<const dtPolyDetail*>(next(sizeof(dtPolyDetail), h.detailMeshCount));
    const auto* detail = reinterpret_cast<const float*>(next(12, h.detailVertCount));
    const std::uint8_t* tris = next(4, h.detailTriCount);
    const auto* nodes = reinterpret_cast<const dtBVNode*>(next(sizeof(dtBVNode), h.bvNodeCount));
    const auto finite = [](const float* f, int count) { for (int i = 0; i < count; ++i) if (!std::isfinite(f[i])) return false; return true; };
    const float extents[] = {h.walkableHeight, h.walkableRadius, h.walkableClimb, h.bvQuantFactor};
    if (!finite(h.bmin, 3) || !finite(h.bmax, 3) || !finite(extents, 4) || !finite(verts, h.vertCount * 3) || !finite(detail, std::max(0, h.detailVertCount) * 3) || h.offMeshBase != h.polyCount) return kOutside;
    // the query's quantized box, as Detour computes it in floats, stays inside an unsigned short
    for (int k = 0; k < 3; ++k)
        if (!(h.bmin[k] <= h.bmax[k]) || !(h.bvQuantFactor >= 0.0f) || !(h.bvQuantFactor * (h.bmax[k] - h.bmin[k]) + 1.0f <= 65535.0f)) return "its box does not quantize to Detour's 16-bit bounds";
    const auto in_distance_range = [](const float* f, int count) { for (int i = 0; i < count; ++i) if (!detail::coord_in_distance_range(f[i])) return false; return true; };
    if (!in_distance_range(verts, h.vertCount * 3) || !in_distance_range(detail, std::max(0, h.detailVertCount) * 3)) return "a vertex coordinate exceeds Detour's float distance range";
    constexpr std::uint8_t kAnyBoundaryEdge = static_cast<std::uint8_t>((DT_DETAIL_EDGE_BOUNDARY << 0) | (DT_DETAIL_EDGE_BOUNDARY << 2) | (DT_DETAIL_EDGE_BOUNDARY << 4));
    for (int i = 0; i < h.polyCount; ++i) {
        const dtPoly& p = polys[i];
        if (p.vertCount < 3 || p.vertCount > DT_VERTS_PER_POLYGON || p.getType() != DT_POLYTYPE_GROUND) return kOutside;
        for (int k = 0; k < p.vertCount; ++k)
            if (p.verts[k] >= h.vertCount || ((p.neis[k] & DT_EXT_LINK) != 0 ? (p.neis[k] & 0xff) > 7 : p.neis[k] > h.polyCount)) return kOutside;
        const dtPolyDetail& d = meshes[i];
        if (d.triCount == 0) return "a polygon has an empty detail mesh";
        const std::uint32_t corners = std::uint32_t{p.vertCount} + d.vertCount;
        if (std::uint64_t{d.vertBase} + d.vertCount > static_cast<std::uint64_t>(std::max(0, h.detailVertCount)) || std::uint64_t{d.triBase} + d.triCount > static_cast<std::uint64_t>(std::max(0, h.detailTriCount))) return kOutside;
        bool has_boundary = false;
        for (std::uint32_t t = 0; t < d.triCount; ++t) {
            const std::uint8_t* tri = tris + (d.triBase + t) * 4;
            for (std::uint32_t k = 0; k < 3; ++k)
                if (tri[k] >= corners) return kOutside;
            if ((tri[3] & kAnyBoundaryEdge) != 0) has_boundary = true;
        }
        if (!has_boundary) return "a polygon's detail mesh has no boundary edge";
    }
    for (int i = 0; i < h.bvNodeCount; ++i)
        if (nodes[i].i >= 0 ? nodes[i].i >= h.polyCount : nodes[i].i < i - h.bvNodeCount) return kOutside;
    return nullptr;
}

}  // namespace detail

bool read_tile_set(std::span<const std::uint8_t> bytes, TileSet& out, std::string& error) {
    out = TileSet{};
    std::vector<std::uint64_t> aligned((bytes.size() + 7) / 8);
    if (!bytes.empty()) std::memcpy(aligned.data(), bytes.data(), bytes.size());
    TileSetView view;
    if (!view_tile_set(std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(aligned.data()), bytes.size()), view, error)) return false;
    out.settings_hash = view.settings_hash;
    out.profiles.resize(view.profiles.size());
    for (std::size_t p = 0; p < view.profiles.size(); ++p) {
        out.profiles[p].profile = view.profiles[p].profile;
        for (const TileView& t : view.profiles[p].tiles) {
            if (const char* why = detail::tile_mesh_defect(t.mesh_data); why != nullptr) {
                error = "tile " + std::to_string(t.x) + "," + std::to_string(t.z) + " layer " + std::to_string(t.layer) + ": " + why;
                out = TileSet{};
                return false;
            }
            BakedTile b;
            b.x = t.x;
            b.z = t.z;
            b.layer = t.layer;
            b.polygons = t.polygons;
            b.layer_data.assign(t.layer_data.begin(), t.layer_data.end());
            b.mesh_data.assign(t.mesh_data.begin(), t.mesh_data.end());
            out.profiles[p].tiles.push_back(std::move(b));
        }
    }
    return true;
}

NavSettings settings_of(const TileSet& set) {
    NavSettings s;
    for (const TileSetProfile& p : set.profiles) s.profiles.push_back(p.profile);
    return s;
}

std::uint64_t tile_set_digest(const TileSet& set) {
    const std::vector<std::uint8_t> b = write_tile_set(set);
    return core::xxh64(b.data(), b.size());
}

}  // namespace jage::navigation
