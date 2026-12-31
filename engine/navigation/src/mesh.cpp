// The mesh: Detour's tiles used in place, link chains sorted by stable keys after every tile added or removed, the state hash (manual 47).
#include <algorithm>
#include <atomic>
#include <cstring>

#include "DetourAssert.h"
#include "RecastAssert.h"
#include "mesh_impl.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"

namespace jage::navigation {
namespace {

std::atomic<std::uint64_t> g_serial{1}, g_revision{1};
constexpr int kAround = 256;  // tiles over each other at one square that are read
constexpr int kJoined = 32;   // and the ones Detour joins a new tile to

#ifndef NDEBUG
// Recast's and Detour's asserts in builds that keep them: one Error each instead of C's assert
void failed_assert(const char* expression, const char* file, int line) {
    core::emit(core::Severity::Error, "navigation", std::string("recastnavigation assertion failed: ") + (expression != nullptr ? expression : "?") + " at " + (file != nullptr ? file : "?") + ":" + std::to_string(line));
}
const schema::Registration g_asserts{[] {
    rcAssertFailSetCustom(&failed_assert);
    dtAssertFailSetCustom(&failed_assert);
}};
#endif

std::string tile_name(std::int32_t x, std::int32_t z, std::uint32_t layer) { return "tile " + std::to_string(x) + "," + std::to_string(z) + " layer " + std::to_string(layer); }

std::uint32_t next_pow2(std::uint32_t v) {
    std::uint32_t p = 1;
    while (p < v && p < (1u << 28)) p <<= 1;
    return p;
}

struct LinkKey {
    std::uint8_t edge, side, bmin, bmax;
    std::uint64_t target;
    std::uint32_t index;
};

bool key_less(const LinkKey& a, const LinkKey& b) {
    if (a.edge != b.edge) return a.edge < b.edge;
    if (a.target != b.target) return a.target < b.target;
    if (a.bmin != b.bmin) return a.bmin < b.bmin;
    if (a.bmax != b.bmax) return a.bmax < b.bmax;
    return a.side < b.side;
}

void sort_chain(const Mesh::Impl& m, dtMeshTile* tile, dtPoly* poly, std::vector<LinkKey>& keys) {
    keys.clear();
    for (unsigned int i = poly->firstLink; i != DT_NULL_LINK; i = tile->links[i].next) {
        const dtLink& l = tile->links[i];
        keys.push_back(LinkKey{l.edge, l.side, l.bmin, l.bmax, m.stable(l.ref).value, i});
    }
    if (keys.size() < 2) return;
    std::sort(keys.begin(), keys.end(), key_less);
    poly->firstLink = keys[0].index;
    for (std::size_t k = 0; k + 1 < keys.size(); ++k) tile->links[keys[k].index].next = keys[k + 1].index;
    tile->links[keys.back().index].next = DT_NULL_LINK;
}

bool has_border(const dtPoly& p) {
    for (int j = 0; j < p.vertCount; ++j)
        if (p.neis[j] & DT_EXT_LINK) return true;
    return false;
}

double poly_area(const dtMeshTile* tile, const dtPoly& p) {
    double a = 0;
    const float* v0 = &tile->verts[p.verts[0] * 3];
    for (int j = 2; j < p.vertCount; ++j) a += static_cast<double>(dtTriArea2D(v0, &tile->verts[p.verts[j - 1] * 3], &tile->verts[p.verts[j] * 3]));
    return a;
}

}  // namespace

void Mesh::Impl::set_costs(const NavSettings& settings) {
    max_nodes = std::clamp<std::uint32_t>(settings.max_nodes, 2, kMaxSearchNodes);
    min_cost = area_cost(settings, index, kWalkableArea);
    for (std::uint32_t a = 0; a < 64; ++a) {
        costs[a] = area_cost(settings, index, a);
        if (a != 0) min_cost = std::min(min_cost, costs[a]);
    }
    update_links();
}

void Mesh::set_costs(const NavSettings& settings) { impl_->set_costs(settings); }

Mesh::Impl::~Impl() {
    if (nav != nullptr) dtFreeNavMesh(nav);
}

StableId Mesh::Impl::stable(dtPolyRef ref) const {
    const dtMeshTile* tile = nullptr;
    const dtPoly* poly = nullptr;
    if (ref == 0 || dtStatusFailed(nav->getTileAndPolyByRef(ref, &tile, &poly))) return StableId{};
    return StableId::make(tile->header->x, tile->header->y, static_cast<std::uint32_t>(tile->header->layer), nav->decodePolyIdPoly(ref));
}

dtPolyRef Mesh::Impl::ref_of(StableId id) const {
    if (!id.valid()) return 0;
    const auto it = tiles.find(Key{id.z(), id.x(), id.layer()});
    if (it == tiles.end()) return 0;
    const dtMeshTile* tile = nav->getTileByRef(it->second.ref);
    if (tile == nullptr || id.polygon() >= static_cast<std::uint32_t>(tile->header->polyCount)) return 0;
    return nav->getPolyRefBase(tile) | static_cast<dtPolyRef>(id.polygon());
}

namespace detail {

AreaFilter::AreaFilter(const Mesh::Impl& mesh, std::uint64_t areas) : mask_(areas) {
    for (int a = 0; a < DT_MAX_AREAS; ++a) setAreaCost(a, mesh.costs[a]);
    setIncludeFlags(1);
    setExcludeFlags(0);
}

bool AreaFilter::passFilter(const dtPolyRef, const dtMeshTile*, const dtPoly* poly) const { return (poly->flags & 1) != 0 && allows(poly->getArea()); }

void portal_points(const dtMeshTile* tile, const dtPoly* poly, const dtLink& link, float* left, float* right) noexcept {
    const float* v0 = &tile->verts[poly->verts[link.edge] * 3];
    const float* v1 = &tile->verts[poly->verts[(link.edge + 1) % poly->vertCount] * 3];
    dtVcopy(left, v0);
    dtVcopy(right, v1);
    if (link.side != 0xff && (link.bmin != 0 || link.bmax != 255)) {
        const float s = 1.0f / 255.0f;
        dtVlerp(left, v0, v1, static_cast<float>(link.bmin) * s);
        dtVlerp(right, v0, v1, static_cast<float>(link.bmax) * s);
    }
}

}  // namespace detail

Mesh::Mesh(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Mesh::~Mesh() = default;

std::unique_ptr<Mesh> Mesh::create(const NavSettings& settings, std::uint32_t profile, std::uint32_t max_tiles, std::string& error) {
    if (!validate(settings, 0, error)) return nullptr;
    if (profile >= profile_count(settings)) { error = "profile " + std::to_string(profile) + " is not in the settings"; return nullptr; }
    auto impl = std::make_unique<Impl>();
    impl->profile = profile_of(settings, profile);
    impl->index = profile;
    impl->serial = g_serial.fetch_add(1);
    impl->revision = g_revision.fetch_add(1);
    impl->set_costs(settings);
    impl->nav = dtAllocNavMesh();
    dtNavMeshParams params;
    std::memset(&params, 0, sizeof params);
    params.tileWidth = impl->profile.tile;
    params.tileHeight = impl->profile.tile;
    params.maxTiles = static_cast<int>(next_pow2(std::max(1u, max_tiles)));
    params.maxPolys = static_cast<int>(kMaxTilePolygons + 1);
    if (impl->nav == nullptr || dtStatusFailed(impl->nav->init(&params))) { error = "Detour could not make a mesh of " + std::to_string(params.maxTiles) + " tile slots"; return nullptr; }
    return std::unique_ptr<Mesh>(new Mesh(std::move(impl)));
}

const NavProfile& Mesh::profile() const noexcept { return impl_->profile; }
std::uint64_t Mesh::revision() const noexcept { return impl_->revision; }

bool Mesh::add_tile(std::span<std::uint8_t> mesh_data, std::string& error) {
    JAGE_PROFILE_ZONE("nav.tiles", "navigation");
    Impl& m = *impl_;
    if (mesh_data.size() < sizeof(dtMeshHeader) || (reinterpret_cast<std::uintptr_t>(mesh_data.data()) & 7u) != 0) { error = "a tile's bytes are short or not on an 8-byte boundary"; return false; }
    dtMeshHeader h;
    std::memcpy(&h, mesh_data.data(), sizeof h);
    if (h.magic != DT_NAVMESH_MAGIC || h.version != DT_NAVMESH_VERSION) { error = "not a Detour tile of version " + std::to_string(DT_NAVMESH_VERSION); return false; }
    const std::string name = tile_name(h.x, h.y, static_cast<std::uint32_t>(h.layer));
    if (h.x < -32768 || h.x > 32767 || h.y < -32768 || h.y > 32767 || h.layer < 0 || h.layer > 0xfffff) { error = name + " lies outside the stable id's range"; return false; }
    if (h.polyCount < 0 || static_cast<std::uint32_t>(h.polyCount) > kMaxTilePolygons || h.offMeshConCount != 0) { error = name + " holds more than 4095 polygons or Detour connections"; return false; }
    const Impl::Key key{h.y, h.x, static_cast<std::uint32_t>(h.layer)};
    if (m.tiles.contains(key)) { error = name + " is in the mesh already"; return false; }
    dtTileRef ref = 0;
    const dtStatus st = m.nav->addTile(mesh_data.data(), static_cast<int>(mesh_data.size()), 0, 0, &ref);
    if (dtStatusFailed(st)) { error = name + ": Detour refused the tile" + ((st & DT_OUT_OF_MEMORY) != 0 ? " (no free tile slot)" : ""); return false; }
    m.revision = g_revision.fetch_add(1);
    Impl::Tile& t = m.tiles[key];
    t.data = mesh_data.data();
    t.size = mesh_data.size();
    t.ref = ref;
    dtMeshTile* tile = const_cast<dtMeshTile*>(m.nav->getTileByRef(ref));
    for (int i = 0; i < tile->header->polyCount; ++i)
        if ((tile->polys[i].flags & 1) != 0 && tile->polys[i].getArea() != 0) t.area += poly_area(tile, tile->polys[i]);
    // the new tile's chains and the border chains of every tile beside and above it, in a stable order
    std::vector<LinkKey> keys;
    for (int i = 0; i < tile->header->polyCount; ++i) sort_chain(m, tile, &tile->polys[i], keys);
    const dtMeshTile* around[kAround];
    std::vector<dtMeshTile*> touched{tile};
    for (int dz = -1; dz <= 1; ++dz)
        for (int dx = -1; dx <= 1; ++dx) {
            const int n = m.nav->getTilesAt(h.x + dx, h.y + dz, around, kAround);
            if (n > kJoined)
                core::emit(core::Severity::Error, "navigation", name + ": " + std::to_string(n) + " tiles lie over each other at " + std::to_string(h.x + dx) + "," + std::to_string(h.y + dz) + ", Detour joins it to the first " + std::to_string(kJoined) + " of them");
            for (int k = 0; k < n; ++k) {
                dtMeshTile* nt = const_cast<dtMeshTile*>(around[k]);
                if (nt == tile) continue;
                touched.push_back(nt);
                for (int i = 0; i < nt->header->polyCount; ++i)
                    if (has_border(nt->polys[i])) sort_chain(m, nt, &nt->polys[i], keys);
            }
        }
    for (const dtMeshTile* tt : touched)
        if (tt->linksFreeList == DT_NULL_LINK)
            core::emit(core::Severity::Error, "navigation", tile_name(tt->header->x, tt->header->y, static_cast<std::uint32_t>(tt->header->layer)) + ": its link pool is full, links beyond it are lost");
    return true;
}

bool Mesh::add_tile_copy(std::span<const std::uint8_t> mesh_data, std::string& error) {
    std::vector<std::uint64_t> copy((mesh_data.size() + 7) / 8);
    if (!mesh_data.empty()) std::memcpy(copy.data(), mesh_data.data(), mesh_data.size());
    if (!add_tile(std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(copy.data()), mesh_data.size()), error)) return false;
    dtMeshHeader h;
    std::memcpy(&h, mesh_data.data(), sizeof h);
    impl_->tiles[Impl::Key{h.y, h.x, static_cast<std::uint32_t>(h.layer)}].copy = std::move(copy);
    return true;
}

bool Mesh::remove_tile(std::int32_t x, std::int32_t z, std::uint32_t layer) {
    JAGE_PROFILE_ZONE("nav.tiles", "navigation");
    Impl& m = *impl_;
    const auto it = m.tiles.find(Impl::Key{z, x, layer});
    if (it == m.tiles.end()) return false;
    (void)m.nav->removeTile(it->second.ref, nullptr, nullptr);
    m.tiles.erase(it);
    m.revision = g_revision.fetch_add(1);
    std::vector<LinkKey> keys;
    const dtMeshTile* around[kAround];
    for (int dz = -1; dz <= 1; ++dz)
        for (int dx = -1; dx <= 1; ++dx) {
            const int n = m.nav->getTilesAt(x + dx, z + dz, around, kAround);
            for (int k = 0; k < n; ++k) {
                dtMeshTile* nt = const_cast<dtMeshTile*>(around[k]);
                for (int i = 0; i < nt->header->polyCount; ++i)
                    if (has_border(nt->polys[i])) sort_chain(m, nt, &nt->polys[i], keys);
            }
        }
    return true;
}

bool Mesh::has_tile(std::int32_t x, std::int32_t z, std::uint32_t layer) const { return impl_->tiles.contains(Impl::Key{z, x, layer}); }

MeshStats Mesh::stats() const {
    MeshStats s;
    for (const auto& [key, t] : impl_->tiles) {
        const dtMeshTile* tile = impl_->nav->getTileByRef(t.ref);
        ++s.tiles;
        s.polygons += static_cast<std::uint32_t>(tile->header->polyCount);
        s.tile_bytes += t.size;
        if (tile->linksFreeList == DT_NULL_LINK) ++s.full_link_pools;
    }
    s.links = static_cast<std::uint32_t>(impl_->links.size());
    return s;
}

void Mesh::outline(MeshOutline& out) const {
    const Impl& m = *impl_;
    out = MeshOutline{};
    for (const auto& [key, t] : m.tiles) {
        const dtMeshTile* tile = m.nav->getTileByRef(t.ref);
        const dtMeshHeader& hd = *tile->header;
        const auto layer = static_cast<std::uint32_t>(hd.layer);
        out.tiles.push_back(OutlineTile{hd.x, hd.y, layer, Vec3{hd.bmin[0], hd.bmin[1], hd.bmin[2]}, Vec3{hd.bmax[0], hd.bmax[1], hd.bmax[2]}});
        for (int i = 0; i < hd.polyCount; ++i) {
            const dtPoly& p = tile->polys[i];
            if (p.getType() != DT_POLYTYPE_GROUND) continue;
            OutlinePolygon op;
            op.id = StableId::make(hd.x, hd.y, layer, static_cast<std::uint32_t>(i));
            op.area = p.getArea();
            op.first = static_cast<std::uint32_t>(out.corners.size());
            op.count = p.vertCount;
            for (int j = 0; j < p.vertCount; ++j) {
                const float* v = &tile->verts[p.verts[j] * 3];
                out.corners.push_back(Vec3{v[0], v[1], v[2]});
                NavEdge e = p.neis[j] == 0 ? NavEdge::Wall : NavEdge::Inner;
                if ((p.neis[j] & DT_EXT_LINK) != 0) {
                    e = NavEdge::Open;
                    for (unsigned int l = p.firstLink; l != DT_NULL_LINK; l = tile->links[l].next)
                        if (tile->links[l].edge == j && tile->links[l].side != 0xff) { e = NavEdge::Joined; break; }
                }
                out.edges.push_back(e);
            }
            out.polygons.push_back(op);
        }
    }
}

std::uint64_t Mesh::state_hash() const {
    const Impl& m = *impl_;
    std::uint64_t h = core::fnv1a64("jage-nav-mesh");
    for (const auto& [key, t] : m.tiles) {
        const dtMeshTile* tile = m.nav->getTileByRef(t.ref);
        const dtMeshHeader& hd = *tile->header;
        const std::int32_t head[] = {hd.x, hd.y, hd.layer, hd.polyCount, hd.vertCount};
        h = core::xxh64(head, sizeof head, h);
        h = core::xxh64(tile->verts, sizeof(float) * 3 * static_cast<std::size_t>(hd.vertCount), h);
        h = core::xxh64(tile->detailVerts, sizeof(float) * 3 * static_cast<std::size_t>(hd.detailVertCount), h);
        h = core::xxh64(tile->detailTris, 4 * static_cast<std::size_t>(hd.detailTriCount), h);
        for (int i = 0; i < hd.polyCount; ++i) {
            const dtPoly& p = tile->polys[i];
            h = core::xxh64(p.verts, sizeof p.verts, h);
            h = core::xxh64(p.neis, sizeof p.neis, h);
            const std::uint32_t meta[] = {p.flags, p.vertCount, p.areaAndtype};
            h = core::xxh64(meta, sizeof meta, h);
            for (unsigned int l = p.firstLink; l != DT_NULL_LINK; l = tile->links[l].next) {
                const dtLink& k = tile->links[l];
                const std::uint64_t link[] = {m.stable(k.ref).value, (std::uint64_t{k.edge} << 24) | (std::uint64_t{k.side} << 16) | (std::uint64_t{k.bmin} << 8) | k.bmax};
                h = core::xxh64(link, sizeof link, h);
            }
        }
    }
    return h;
}

}  // namespace jage::navigation
