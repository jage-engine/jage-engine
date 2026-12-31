// The tile bake: Recast's heightfield, own slope marking, filters, erosion, heightfield layers, the coded TileCache layer and the Detour
// tile with its re-laid link pool (manual 47, "The bake").
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <unordered_map>

#include "recast.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"

namespace jage::navigation {
namespace detail {

int RunLengthCoder::maxCompressedSize(const int bufferSize) { return bufferSize + bufferSize / 128 + 16; }

dtStatus RunLengthCoder::compress(const unsigned char* buffer, const int bufferSize, unsigned char* compressed, const int maxCompressedSize, int* compressedSize) {
    int in = 0, out = 0;
    while (in < bufferSize) {
        int run = 1;
        while (in + run < bufferSize && run < 128 && buffer[in + run] == buffer[in]) ++run;
        if (run >= 2) {
            if (out + 2 > maxCompressedSize) return DT_FAILURE | DT_BUFFER_TOO_SMALL;
            compressed[out++] = static_cast<unsigned char>(257 - run);
            compressed[out++] = buffer[in];
            in += run;
            continue;
        }
        int lit = 1;
        while (in + lit < bufferSize && lit < 128 && !(in + lit + 1 < bufferSize && buffer[in + lit] == buffer[in + lit + 1])) ++lit;
        if (out + 1 + lit > maxCompressedSize) return DT_FAILURE | DT_BUFFER_TOO_SMALL;
        compressed[out++] = static_cast<unsigned char>(lit - 1);
        std::memcpy(compressed + out, buffer + in, static_cast<std::size_t>(lit));
        out += lit;
        in += lit;
    }
    *compressedSize = out;
    return DT_SUCCESS;
}

dtStatus RunLengthCoder::decompress(const unsigned char* compressed, const int compressedSize, unsigned char* buffer, const int maxBufferSize, int* bufferSize) {
    int in = 0, out = 0;
    while (in < compressedSize) {
        const int c = compressed[in++];
        if (c < 128) {
            const int lit = c + 1;
            if (in + lit > compressedSize || out + lit > maxBufferSize) return DT_FAILURE | DT_INVALID_PARAM;
            std::memcpy(buffer + out, compressed + in, static_cast<std::size_t>(lit));
            in += lit;
            out += lit;
        } else if (c > 128) {
            const int run = 257 - c;
            if (in >= compressedSize || out + run > maxBufferSize) return DT_FAILURE | DT_INVALID_PARAM;
            std::memset(buffer + out, compressed[in++], static_cast<std::size_t>(run));
            out += run;
        }
    }
    *bufferSize = out;
    return DT_SUCCESS;
}

Voxels voxels_of(const NavProfile& p) noexcept {
    Voxels v;
    const double cs = static_cast<double>(p.cell), ch = static_cast<double>(p.cell_height);
    v.height = core::saturate_cast<int>(std::ceil(static_cast<double>(p.height) / ch - 1e-4));
    v.climb = core::saturate_cast<int>(std::floor(static_cast<double>(p.climb) / ch + 1e-4));
    v.radius = core::saturate_cast<int>(std::ceil(static_cast<double>(p.radius) / cs - 1e-4));
    v.tile = core::saturate_cast<int>(std::floor(static_cast<double>(p.tile) / cs + 0.5));
    v.border = v.radius + 3;
    v.size = v.tile + 2 * v.border;
    return v;
}

bool repair_detail_meshes(const dtTileCachePolyMesh& pmesh, rcPolyMeshDetail& detail, std::uint32_t& repaired) {
    repaired = 0;
    if (pmesh.npolys <= 0) return true;
    if (pmesh.polys == nullptr || pmesh.nvp < 3) return false;
    constexpr std::uint8_t kAnyBoundaryEdge = static_cast<std::uint8_t>((DT_DETAIL_EDGE_BOUNDARY << 0) | (DT_DETAIL_EDGE_BOUNDARY << 2) | (DT_DETAIL_EDGE_BOUNDARY << 4));
    const auto poly_vert_count = [&](int i) {
        const unsigned short* p = &pmesh.polys[i * pmesh.nvp * 2];
        int nv = 0;
        while (nv < pmesh.nvp && p[nv] != DT_TILECACHE_NULL_IDX) ++nv;
        return nv;
    };
    const auto poly_valid = [&](int i, int nv) {
        if (nv < 3 || detail.nmeshes != pmesh.npolys || detail.meshes == nullptr) return false;
        const std::uint32_t vb = detail.meshes[i * 4 + 0];
        const std::uint32_t ndv = detail.meshes[i * 4 + 1];
        const std::uint32_t tb = detail.meshes[i * 4 + 2];
        const std::uint32_t nt = detail.meshes[i * 4 + 3];
        if (ndv < static_cast<std::uint32_t>(nv) || ndv - static_cast<std::uint32_t>(nv) > 255 || nt == 0 || nt > 255) return false;
        if (std::uint64_t{vb} + ndv > static_cast<std::uint64_t>(std::max(0, detail.nverts)) ||
            std::uint64_t{tb} + nt > static_cast<std::uint64_t>(std::max(0, detail.ntris)))
            return false;
        if (detail.tris == nullptr || (ndv > 0 && detail.verts == nullptr)) return false;
        bool has_boundary = false;
        for (std::uint32_t t = 0; t < nt; ++t) {
            const unsigned char* tri = &detail.tris[(tb + t) * 4];
            if (tri[0] >= ndv || tri[1] >= ndv || tri[2] >= ndv) return false;
            if ((tri[3] & kAnyBoundaryEdge) != 0) has_boundary = true;
        }
        return has_boundary;
    };
    std::vector<std::uint8_t> valid(static_cast<std::size_t>(pmesh.npolys), 0);
    bool all_valid = true;
    for (int i = 0; i < pmesh.npolys; ++i) {
        const int nv = poly_vert_count(i);
        if (nv < 3) return false;
        if (poly_valid(i, nv)) valid[static_cast<std::size_t>(i)] = 1;
        else all_valid = false;
    }
    if (all_valid) return true;

    std::vector<unsigned int> new_meshes(static_cast<std::size_t>(pmesh.npolys) * 4);
    std::vector<float> new_verts;
    std::vector<unsigned char> new_tris;
    for (int i = 0; i < pmesh.npolys; ++i) {
        const int nv = poly_vert_count(i);
        if (valid[static_cast<std::size_t>(i)] != 0) {
            const std::uint32_t vb = detail.meshes[i * 4 + 0];
            const std::uint32_t ndv = detail.meshes[i * 4 + 1];
            const std::uint32_t tb = detail.meshes[i * 4 + 2];
            const std::uint32_t nt = detail.meshes[i * 4 + 3];
            new_meshes[static_cast<std::size_t>(i) * 4 + 0] = static_cast<unsigned int>(new_verts.size() / 3);
            new_meshes[static_cast<std::size_t>(i) * 4 + 1] = ndv;
            new_meshes[static_cast<std::size_t>(i) * 4 + 2] = static_cast<unsigned int>(new_tris.size() / 4);
            new_meshes[static_cast<std::size_t>(i) * 4 + 3] = nt;
            new_verts.insert(new_verts.end(), detail.verts + std::size_t{vb} * 3, detail.verts + std::size_t{vb + ndv} * 3);
            new_tris.insert(new_tris.end(), detail.tris + std::size_t{tb} * 4, detail.tris + std::size_t{tb + nt} * 4);
        } else {
            ++repaired;
            new_meshes[static_cast<std::size_t>(i) * 4 + 0] = static_cast<unsigned int>(new_verts.size() / 3);
            new_meshes[static_cast<std::size_t>(i) * 4 + 1] = static_cast<unsigned int>(nv);
            new_meshes[static_cast<std::size_t>(i) * 4 + 2] = static_cast<unsigned int>(new_tris.size() / 4);
            new_meshes[static_cast<std::size_t>(i) * 4 + 3] = static_cast<unsigned int>(nv - 2);
            // dtCreateNavMeshData skips the first nv verts (equal to nav poly verts) when ndv == nv
            new_verts.insert(new_verts.end(), static_cast<std::size_t>(nv) * 3, 0.0f);
            for (int j = 2; j < nv; ++j) {
                unsigned char flags = static_cast<unsigned char>(DT_DETAIL_EDGE_BOUNDARY << 2);
                if (j == 2) flags |= static_cast<unsigned char>(DT_DETAIL_EDGE_BOUNDARY << 0);
                if (j == nv - 1) flags |= static_cast<unsigned char>(DT_DETAIL_EDGE_BOUNDARY << 4);
                new_tris.push_back(0);
                new_tris.push_back(static_cast<unsigned char>(j - 1));
                new_tris.push_back(static_cast<unsigned char>(j));
                new_tris.push_back(flags);
            }
        }
    }
    auto* m_buf = static_cast<unsigned int*>(rcAlloc(sizeof(unsigned int) * new_meshes.size(), RC_ALLOC_PERM));
    auto* v_buf = static_cast<float*>(rcAlloc(sizeof(float) * std::max<std::size_t>(1, new_verts.size()), RC_ALLOC_PERM));
    auto* t_buf = static_cast<unsigned char*>(rcAlloc(sizeof(unsigned char) * std::max<std::size_t>(1, new_tris.size()), RC_ALLOC_PERM));
    if (m_buf == nullptr || v_buf == nullptr || t_buf == nullptr) {
        rcFree(m_buf);
        rcFree(v_buf);
        rcFree(t_buf);
        return false;
    }
    std::memcpy(m_buf, new_meshes.data(), sizeof(unsigned int) * new_meshes.size());
    if (!new_verts.empty()) std::memcpy(v_buf, new_verts.data(), sizeof(float) * new_verts.size());
    if (!new_tris.empty()) std::memcpy(t_buf, new_tris.data(), sizeof(unsigned char) * new_tris.size());
    rcFree(detail.meshes);
    rcFree(detail.verts);
    rcFree(detail.tris);
    detail.meshes = m_buf;
    detail.verts = v_buf;
    detail.tris = t_buf;
    detail.nmeshes = pmesh.npolys;
    detail.nverts = static_cast<int>(new_verts.size() / 3);
    detail.ntris = static_cast<int>(new_tris.size() / 4);
    return true;
}

std::vector<std::uint8_t> relayout_links(std::span<const std::uint8_t> tile) {
    if (tile.size() < sizeof(dtMeshHeader)) return {};
    dtMeshHeader h;
    std::memcpy(&h, tile.data(), sizeof h);
    const std::size_t header_size = static_cast<std::size_t>(dtAlign4(static_cast<int>(sizeof(dtMeshHeader))));
    const std::size_t verts_size = static_cast<std::size_t>(dtAlign4(static_cast<int>(sizeof(float)) * 3 * h.vertCount));
    const std::size_t polys_size = static_cast<std::size_t>(dtAlign4(static_cast<int>(sizeof(dtPoly)) * h.polyCount));
    const std::size_t links_size = static_cast<std::size_t>(dtAlign4(static_cast<int>(sizeof(dtLink)) * h.maxLinkCount));
    const std::size_t rest = header_size + verts_size + polys_size + links_size;
    if (rest > tile.size()) return {};
    int edges = 0, portals = 0;
    for (int i = 0; i < h.polyCount; ++i) {
        dtPoly p;
        std::memcpy(&p, tile.data() + header_size + verts_size + static_cast<std::size_t>(i) * sizeof(dtPoly), sizeof p);
        for (int j = 0; j < p.vertCount; ++j) {
            ++edges;
            if (p.neis[j] & DT_EXT_LINK) ++portals;
        }
    }
    dtMeshHeader n = h;
    n.maxLinkCount = edges + portals * static_cast<int>(kLinksPerBorderEdge);
    // links hold 64-bit references: one unused vertex moves them to an 8-byte boundary
    if ((header_size + verts_size + polys_size) % 8 != 0) n.vertCount += 1;
    const std::size_t nverts_size = static_cast<std::size_t>(dtAlign4(static_cast<int>(sizeof(float)) * 3 * n.vertCount));
    const std::size_t nlinks_size = static_cast<std::size_t>(dtAlign4(static_cast<int>(sizeof(dtLink)) * n.maxLinkCount));
    std::vector<std::uint8_t> out(header_size + nverts_size + polys_size + nlinks_size + (tile.size() - rest), 0);
    std::memcpy(out.data(), &n, sizeof n);
    std::memcpy(out.data() + header_size, tile.data() + header_size, verts_size);
    std::memcpy(out.data() + header_size + nverts_size, tile.data() + header_size + verts_size, polys_size);
    std::memcpy(out.data() + header_size + nverts_size + polys_size + nlinks_size, tile.data() + rest, tile.size() - rest);
    return out;
}

}  // namespace detail

namespace {

using namespace detail;

class BakeContext final : public rcContext {
public:
    BakeContext() : rcContext(true) {}
    std::string last;

protected:
    void doLog(const rcLogCategory category, const char* msg, const int len) override {
        if (category == RC_LOG_ERROR) last.assign(msg, static_cast<std::size_t>(std::max(0, len)));
    }
};

template <typename T, void (*Free)(T*)> struct RcPtr {
    T* p = nullptr;
    RcPtr() = default;
    explicit RcPtr(T* x) : p(x) {}
    ~RcPtr() { if (p != nullptr) Free(p); }
    RcPtr(const RcPtr&) = delete;
    RcPtr& operator=(const RcPtr&) = delete;
};

std::string tile_name(std::int32_t x, std::int32_t z) { return "tile " + std::to_string(x) + "," + std::to_string(z); }

std::int32_t tile_index(double v, double tile) { return core::saturate_cast<std::int32_t>(std::floor(v / tile)); }

// a span whose ground lies more than `depth` under a water surface over its column, nothing solid between the two, gets no polygon
void mark_water(rcCompactHeightfield& chf, const rcHeightfield& solid, const std::vector<Vec3>& water, float depth) {
    const int w = chf.width, h = chf.height;
    const float cs = chf.cs;
    const auto flood = [&](int x, int z, float surface) {
        const rcCompactCell& cell = chf.cells[x + z * w];
        const rcSpan* below = solid.spans[x + z * w];
        for (unsigned i = cell.index, n = cell.index + cell.count; i < n; ++i) {
            const unsigned floor = chf.spans[i].y;
            // the floor of the span's top voxel: rasterising rounds the ground up to the next voxel
            const float y = chf.bmin[1] + static_cast<float>(static_cast<int>(floor) - 1) * chf.ch;
            if (surface <= y) return;
            if (chf.areas[i] == RC_NULL_AREA || !(surface - y > depth)) continue;
            while (below != nullptr && below->smax < floor) below = below->next;
            const rcSpan* over = below != nullptr ? below->next : nullptr;
            // and the solid over it begins somewhere in its lowest voxel
            if (over == nullptr || surface < chf.bmin[1] + static_cast<float>(over->smin + 1) * chf.ch) chf.areas[i] = RC_NULL_AREA;
        }
    };
    for (std::size_t t = 0; t + 2 < water.size(); t += 3) {
        const Vec3 &a = water[t], &b = water[t + 1], &c = water[t + 2];
        const float det = (b.x - a.x) * (c.z - a.z) - (c.x - a.x) * (b.z - a.z);
        if (det == 0) continue;
        const float x0 = std::min({a.x, b.x, c.x}), x1 = std::max({a.x, b.x, c.x}), z0 = std::min({a.z, b.z, c.z}), z1 = std::max({a.z, b.z, c.z});
        const int cx0 = std::max(0, core::saturate_cast<int>(std::floor((x0 - chf.bmin[0]) / cs))), cx1 = std::min(w - 1, core::saturate_cast<int>(std::floor((x1 - chf.bmin[0]) / cs)));
        const int cz0 = std::max(0, core::saturate_cast<int>(std::floor((z0 - chf.bmin[2]) / cs))), cz1 = std::min(h - 1, core::saturate_cast<int>(std::floor((z1 - chf.bmin[2]) / cs)));
        for (int z = cz0; z <= cz1; ++z)
            for (int x = cx0; x <= cx1; ++x) {
                const float px = chf.bmin[0] + (static_cast<float>(x) + 0.5f) * cs, pz = chf.bmin[2] + (static_cast<float>(z) + 0.5f) * cs;
                const float u = ((b.x - px) * (c.z - pz) - (c.x - px) * (b.z - pz)) / det;
                const float v = ((c.x - px) * (a.z - pz) - (a.x - px) * (c.z - pz)) / det;
                const float k = 1.0f - u - v;
                if (u >= 0 && v >= 0 && k >= 0) flood(x, z, u * a.y + v * b.y + k * c.y);
            }
    }
}

std::string too_many_layers(TileKey key, std::uint32_t count) {
    return tile_name(key.x, key.z) + " holds " + std::to_string(count) + " layers of ground over each other, more than " + std::to_string(kLayersPerStack - 1);
}

bool bake_one(const NavProfile& p, const BakeTriangles& g, std::span<const std::uint32_t> tris, TileKey key, std::uint32_t layer_base, std::vector<BakedTile>& out, std::string& error) {
    JAGE_PROFILE_ZONE("nav.bake.tile", "navigation");
    if (tris.empty()) return true;
    const Voxels vx = voxels_of(p);
    const float cs = p.cell, ch = p.cell_height;
    const double tile = static_cast<double>(p.tile);
    float bmin[3], bmax[3];
    bmin[0] = static_cast<float>(static_cast<double>(key.x) * tile) - static_cast<float>(vx.border) * cs;
    bmin[2] = static_cast<float>(static_cast<double>(key.z) * tile) - static_cast<float>(vx.border) * cs;
    bmax[0] = static_cast<float>(static_cast<double>(key.x + 1) * tile) + static_cast<float>(vx.border) * cs;
    bmax[2] = static_cast<float>(static_cast<double>(key.z + 1) * tile) + static_cast<float>(vx.border) * cs;
    float ymin = g.vertices[g.indices[tris[0] * 3]].y, ymax = ymin;
    for (const std::uint32_t t : tris)
        for (int k = 0; k < 3; ++k) {
            const float y = g.vertices[g.indices[t * 3 + static_cast<std::uint32_t>(k)]].y;
            ymin = std::min(ymin, y);
            ymax = std::max(ymax, y);
        }
    // the vertical origin snaps to 64 m, so neighbouring tiles quantise heights alike
    bmin[1] = static_cast<float>(std::floor(static_cast<double>(ymin) / 64.0) * 64.0);
    bmax[1] = ymax + p.height;

    BakeContext ctx;
    RcPtr<rcHeightfield, rcFreeHeightField> hf(rcAllocHeightfield());
    if (hf.p == nullptr || !rcCreateHeightfield(&ctx, *hf.p, vx.size, vx.size, bmin, bmax, cs, ch)) { error = tile_name(key.x, key.z) + ": no heightfield: " + ctx.last; return false; }
    // own slope marking: the threshold from detmath, so no libm cosine decides an area
    const float limit = static_cast<float>(core::detmath::cos(static_cast<double>(p.slope) / 180.0 * 3.14159265358979323846));
    std::vector<int> idx;
    std::vector<unsigned char> areas;
    idx.reserve(tris.size() * 3);
    areas.reserve(tris.size());
    for (const std::uint32_t t : tris) {
        const Vec3& a = g.vertices[g.indices[t * 3]];
        const Vec3& b = g.vertices[g.indices[t * 3 + 1]];
        const Vec3& c = g.vertices[g.indices[t * 3 + 2]];
        const float e0[3] = {b.x - a.x, b.y - a.y, b.z - a.z}, e1[3] = {c.x - a.x, c.y - a.y, c.z - a.z};
        float n[3] = {e0[1] * e1[2] - e0[2] * e1[1], e0[2] * e1[0] - e0[0] * e1[2], e0[0] * e1[1] - e0[1] * e1[0]};
        const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        const std::uint8_t wanted = g.areas.empty() ? kWalkableArea : g.areas[t];
        const bool walkable = len > 0 && n[1] / len >= limit - 1e-6f && wanted != kNullArea;
        for (int k = 0; k < 3; ++k) idx.push_back(static_cast<int>(g.indices[t * 3 + static_cast<std::uint32_t>(k)]));
        areas.push_back(walkable ? wanted : RC_NULL_AREA);
    }
    if (!rcRasterizeTriangles(&ctx, &g.vertices[0].x, static_cast<int>(g.vertices.size()), idx.data(), areas.data(), static_cast<int>(areas.size()), *hf.p, vx.climb)) {
        error = tile_name(key.x, key.z) + ": rasterisation failed: " + ctx.last;
        return false;
    }
    rcFilterLowHangingWalkableObstacles(&ctx, vx.climb, *hf.p);
    rcFilterLedgeSpans(&ctx, vx.height, vx.climb, *hf.p);
    rcFilterWalkableLowHeightSpans(&ctx, vx.height, *hf.p);
    RcPtr<rcCompactHeightfield, rcFreeCompactHeightfield> chf(rcAllocCompactHeightfield());
    if (chf.p == nullptr || !rcBuildCompactHeightfield(&ctx, vx.height, vx.climb, *hf.p, *chf.p)) { error = tile_name(key.x, key.z) + ": no compact heightfield: " + ctx.last; return false; }
    // a span's connections hold six bits: walkable ground past the 63rd span of a column would go unseen
    std::uint32_t stacked = 0;
    for (int i = 0; i < chf.p->width * chf.p->height; ++i) {
        const rcCompactCell& c = chf.p->cells[i];
        for (std::uint32_t s = c.index + kLayersPerStack - 1; s < c.index + c.count; ++s)
            if (chf.p->areas[s] != RC_NULL_AREA) stacked = std::max<std::uint32_t>(stacked, c.count);
    }
    if (stacked != 0) { error = too_many_layers(key, stacked); return false; }
    if (!rcErodeWalkableArea(&ctx, vx.radius, *chf.p)) { error = tile_name(key.x, key.z) + ": erosion failed: " + ctx.last; return false; }
    // modifier volumes, then the water rule: both bake inputs only, applied to the compact heightfield before its layers
    for (const BakeVolume& v : g.volumes) {
        if (v.footprint.size() < 3) continue;
        std::vector<float> pts;
        for (const Vec3& q : v.footprint) pts.insert(pts.end(), {q.x, v.bottom, q.z});
        rcMarkConvexPolyArea(&ctx, pts.data(), static_cast<int>(v.footprint.size()), v.bottom, v.top, v.area, *chf.p);
    }
    if (p.max_water_depth > 0 && g.water.size() >= 3) mark_water(*chf.p, *hf.p, g.water, p.max_water_depth);
    const std::vector<detail::LayerGrid> layers = detail::tile_layers(*chf.p, vx);
    if (layers.size() >= kLayersPerStack) { error = too_many_layers(key, static_cast<std::uint32_t>(layers.size())); return false; }
    RunLengthCoder coder;
    for (std::size_t i = 0; i < layers.size(); ++i) {
        const detail::LayerGrid& layer = layers[i];
        int minx = layer.width, maxx = 0, miny = layer.height, maxy = 0;
        for (int y = 0; y < layer.height; ++y)
            for (int x = 0; x < layer.width; ++x) {
                if (layer.areas[static_cast<std::size_t>(y * layer.width + x)] == DT_TILECACHE_NULL_AREA) continue;
                minx = std::min(minx, x);
                maxx = std::max(maxx, x);
                miny = std::min(miny, y);
                maxy = std::max(maxy, y);
            }
        dtTileCacheLayerHeader header;
        std::memset(&header, 0, sizeof header);
        header.magic = DT_TILECACHE_MAGIC;
        header.version = DT_TILECACHE_VERSION;
        header.tx = key.x;
        header.ty = key.z;
        header.tlayer = static_cast<int>(layer_base) + static_cast<int>(i);
        dtVcopy(header.bmin, layer.bmin);
        dtVcopy(header.bmax, layer.bmax);
        header.width = static_cast<unsigned char>(layer.width);
        header.height = static_cast<unsigned char>(layer.height);
        header.minx = static_cast<unsigned char>(minx > maxx ? 0 : minx);
        header.maxx = static_cast<unsigned char>(maxx);
        header.miny = static_cast<unsigned char>(miny > maxy ? 0 : miny);
        header.maxy = static_cast<unsigned char>(maxy);
        header.hmin = static_cast<unsigned short>(layer.hmin);
        header.hmax = static_cast<unsigned short>(layer.hmax);
        unsigned char* data = nullptr;
        int size = 0;
        if (dtStatusFailed(dtBuildTileCacheLayer(&coder, &header, layer.heights.data(), layer.areas.data(), layer.cons.data(), &data, &size))) {
            error = tile_name(key.x, key.z) + " layer " + std::to_string(i) + ": the TileCache layer was not built";
            return false;
        }
        BakedTile t;
        t.x = key.x;
        t.z = key.z;
        t.layer = layer_base + static_cast<std::uint32_t>(i);
        t.layer_data.assign(data, data + size);
        dtFree(data);
        if (!build_mesh_tile(p, t.layer_data, t.mesh_data, t.polygons, error)) return false;
        if (t.polygons == 0) continue;
        out.push_back(std::move(t));
    }
    return true;
}

}  // namespace

namespace {

constexpr float kDetailStep = 1.0f;    // metres between the heights a polygon is compared at
constexpr float kDetailError = 0.15f;  // metres the triangles of a polygon may stray from them

// The ground inside the polygons of a layer, from the layer's own heights: Recast's detail triangles per polygon.
bool build_detail(const NavProfile& profile, const detail::LayerGrid& grid, const dtTileCacheLayer& layer, const dtTileCachePolyMesh& pmesh, rcPolyMeshDetail& out) {
    const int w = grid.width, h = grid.height, cells = w * h;
    RcPtr<rcCompactHeightfield, rcFreeCompactHeightfield> chf(rcAllocCompactHeightfield());
    if (chf.p == nullptr) return false;
    int spans = 0;
    for (const unsigned char a : grid.areas) spans += a != DT_TILECACHE_NULL_AREA ? 1 : 0;
    chf.p->width = w;
    chf.p->height = h;
    chf.p->spanCount = spans;
    chf.p->cs = profile.cell;
    chf.p->ch = profile.cell_height;
    chf.p->cells = static_cast<rcCompactCell*>(rcAlloc(sizeof(rcCompactCell) * static_cast<std::size_t>(cells), RC_ALLOC_PERM));
    chf.p->spans = static_cast<rcCompactSpan*>(rcAlloc(sizeof(rcCompactSpan) * static_cast<std::size_t>(std::max(1, spans)), RC_ALLOC_PERM));
    if (chf.p->cells == nullptr || chf.p->spans == nullptr) return false;
    int at = 0;
    for (int i = 0; i < cells; ++i) {
        rcCompactCell& c = chf.p->cells[i];
        const bool ground = grid.areas[static_cast<std::size_t>(i)] != DT_TILECACHE_NULL_AREA;
        c.index = static_cast<unsigned>(at) & 0xffffffu;
        c.count = ground ? 1u : 0u;
        if (!ground) continue;
        rcCompactSpan& s = chf.p->spans[at++];
        s.y = grid.heights[static_cast<std::size_t>(i)];
        s.reg = 1;
        s.h = 0xff;
        s.con = 0;
        for (int dir = 0; dir < 4; ++dir) {
            const int x = i % w + rcGetDirOffsetX(dir), y = i / w + rcGetDirOffsetY(dir);
            const bool step = ((layer.cons[i] >> dir) & 1) != 0 && x >= 0 && y >= 0 && x < w && y < h && grid.areas[static_cast<std::size_t>(x + y * w)] != DT_TILECACHE_NULL_AREA;
            rcSetCon(s, dir, step ? 0 : RC_NOT_CONNECTED);
        }
    }
    std::vector<unsigned short> many(static_cast<std::size_t>(pmesh.npolys), RC_MULTIPLE_REGS);
    rcPolyMesh mesh;
    mesh.verts = pmesh.verts;
    mesh.polys = pmesh.polys;
    mesh.regs = many.data();
    mesh.nverts = pmesh.nverts;
    mesh.npolys = pmesh.npolys;
    mesh.nvp = pmesh.nvp;
    mesh.cs = profile.cell;
    mesh.ch = profile.cell_height;
    mesh.borderSize = 0;
    mesh.maxEdgeError = profile.edge_error;
    dtVcopy(mesh.bmin, layer.header->bmin);
    mesh.bmin[1] -= 2 * profile.cell_height;  // the voxel's floor, and the voxel Recast lifts its detail by
    BakeContext ctx;
    const bool built = rcBuildPolyMeshDetail(&ctx, mesh, *chf.p, kDetailStep, kDetailError, out);
    mesh.verts = nullptr;
    mesh.polys = nullptr;
    mesh.regs = nullptr;
    return built;
}

}  // namespace

bool build_mesh_tile(const NavProfile& profile, std::span<const std::uint8_t> layer_data, std::vector<std::uint8_t>& mesh_data, std::uint32_t& polygons, std::string& error,
                     std::span<const Carve> carves) {
    mesh_data.clear();
    polygons = 0;
    const Voxels vx = voxels_of(profile);
    RunLengthCoder coder;
    dtTileCacheAlloc alloc;
    dtTileCacheLayer* layer = nullptr;
    if (layer_data.size() < sizeof(dtTileCacheLayerHeader) ||
        dtStatusFailed(dtDecompressTileCacheLayer(&alloc, &coder, const_cast<unsigned char*>(layer_data.data()), static_cast<int>(layer_data.size()), &layer))) {
        error = "a coded layer does not decode";
        return false;
    }
    // Detour walks the cells without a look at the grid's edge: a connection out of it or a grid of another size is no layer of a bake
    const dtTileCacheLayerHeader& head = *layer->header;
    bool whole = head.width == vx.tile && head.height == vx.tile && std::isfinite(head.bmin[0]) && std::isfinite(head.bmin[1]) && std::isfinite(head.bmin[2]);
    for (int i = 0; whole && i < vx.tile; ++i)
        whole = (layer->cons[i * vx.tile] & 1) == 0 && (layer->cons[(vx.tile - 1) * vx.tile + i] & 2) == 0 && (layer->cons[i * vx.tile + vx.tile - 1] & 4) == 0 && (layer->cons[i] & 8) == 0;
    if (!whole) {
        dtFreeTileCacheLayer(&alloc, layer);
        error = "a coded layer is not one of this profile's bake";
        return false;
    }
    const std::int32_t tx = layer->header->tx, tz = layer->header->ty;
    const int tlayer = layer->header->tlayer;
    // ground an agent cannot stand on: within its radius beside the obstacle, and under it with less than its height to the obstacle
    for (Carve c : carves) {
        const float top = c.center.y + c.half.y, bottom = c.center.y - c.half.y - profile.height + profile.cell_height;
        c.center.y = 0.5f * (top + bottom);
        c.half = Vec3{c.half.x + profile.radius, 0.5f * (top - bottom), c.half.z + profile.radius};
        if (c.shape == NavObstacleShape::Cylinder) {
            const float base[3] = {c.center.x, c.center.y - c.half.y, c.center.z};
            (void)dtMarkCylinderArea(*layer, layer->header->bmin, profile.cell, profile.cell_height, base, c.half.x, 2 * c.half.y, DT_TILECACHE_NULL_AREA);
        } else {
            // the half-angle terms of Detour's box obstacle (its sine of minus half the angle), from the engine's own sine and cosine
            const double half = static_cast<double>(c.yaw) * (3.14159265358979323846 / 360.0);
            const float s = static_cast<float>(core::detmath::sin(half)), co = static_cast<float>(core::detmath::cos(half));
            const float center[3] = {c.center.x, c.center.y, c.center.z}, extents[3] = {c.half.x, c.half.y, c.half.z}, aux[2] = {-co * s, co * co - 0.5f};
            (void)dtMarkBoxArea(*layer, layer->header->bmin, profile.cell, profile.cell_height, center, extents, aux, DT_TILECACHE_NULL_AREA);
        }
    }
    const auto name = [&] { return tile_name(tx, tz) + " layer " + std::to_string(tlayer); };
    dtTileCacheContourSet* cset = nullptr;
    dtTileCachePolyMesh* pmesh = nullptr;
    const auto release = [&] {
        if (pmesh != nullptr) dtFreeTileCachePolyMesh(&alloc, pmesh);
        if (cset != nullptr) dtFreeTileCacheContourSet(&alloc, cset);
        dtFreeTileCacheLayer(&alloc, layer);
    };
    detail::LayerGrid grid;
    grid.width = layer->header->width;
    grid.height = layer->header->height;
    const std::size_t cells = static_cast<std::size_t>(grid.width) * static_cast<std::size_t>(grid.height);
    grid.heights.assign(layer->heights, layer->heights + cells);
    grid.areas.assign(layer->areas, layer->areas + cells);
    std::vector<std::uint32_t> region;
    const std::uint32_t regions = detail::build_regions(grid, vx.climb, region);
    if (regions > detail::kMaxLayerRegions) {
        error = name() + " holds " + std::to_string(regions) + " regions, more than " + std::to_string(detail::kMaxLayerRegions);
        release();
        return false;
    }
    for (std::size_t i = 0; i < cells; ++i) layer->regs[i] = static_cast<unsigned char>(region[i] < regions ? region[i] : 0xffu);
    layer->regCount = static_cast<unsigned char>(regions);
    bool ok = (cset = dtAllocTileCacheContourSet(&alloc)) != nullptr && !dtStatusFailed(dtBuildTileCacheContours(&alloc, *layer, vx.climb, profile.edge_error, *cset));
    if (ok) ok = (pmesh = dtAllocTileCachePolyMesh(&alloc)) != nullptr && !dtStatusFailed(dtBuildTileCachePolyMesh(&alloc, *cset, *pmesh));
    if (!ok) { error = name() + ": no polygon mesh"; release(); return false; }
    if (pmesh->npolys == 0) { release(); return true; }
    if (static_cast<std::uint32_t>(pmesh->npolys) > kMaxTilePolygons) {
        error = name() + " holds " + std::to_string(pmesh->npolys) + " polygons, more than " + std::to_string(kMaxTilePolygons);
        release();
        return false;
    }
    for (int i = 0; i < pmesh->npolys; ++i) pmesh->flags[i] = pmesh->areas[i] == DT_TILECACHE_NULL_AREA ? 0 : 1;
    RcPtr<rcPolyMeshDetail, rcFreePolyMeshDetail> ground(rcAllocPolyMeshDetail());
    if (ground.p == nullptr || !build_detail(profile, grid, *layer, *pmesh, *ground.p)) { error = name() + ": no heights inside its polygons"; release(); return false; }
    std::uint32_t repaired_detail = 0;
    if (!detail::repair_detail_meshes(*pmesh, *ground.p, repaired_detail)) { error = name() + ": a polygon detail mesh could not be triangulated"; release(); return false; }
    dtNavMeshCreateParams params;
    std::memset(&params, 0, sizeof params);
    params.detailMeshes = ground.p->meshes;
    params.detailVerts = ground.p->verts;
    params.detailVertsCount = ground.p->nverts;
    params.detailTris = ground.p->tris;
    params.detailTriCount = ground.p->ntris;
    params.verts = pmesh->verts;
    params.vertCount = pmesh->nverts;
    params.polys = pmesh->polys;
    params.polyAreas = pmesh->areas;
    params.polyFlags = pmesh->flags;
    params.polyCount = pmesh->npolys;
    params.nvp = DT_VERTS_PER_POLYGON;
    params.walkableHeight = profile.height;
    params.walkableRadius = profile.radius;
    params.walkableClimb = profile.climb;
    params.tileX = tx;
    params.tileY = tz;
    params.tileLayer = tlayer;
    params.cs = profile.cell;
    params.ch = profile.cell_height;
    params.buildBvTree = true;
    dtVcopy(params.bmin, layer->header->bmin);
    dtVcopy(params.bmax, layer->header->bmax);
    // a voxel's height is its top: ground lies on its floor
    params.bmin[1] -= profile.cell_height;
    unsigned char* nav = nullptr;
    int nav_size = 0;
    const bool built = dtCreateNavMeshData(&params, &nav, &nav_size);
    polygons = static_cast<std::uint32_t>(pmesh->npolys);
    release();
    if (!built) { error = name() + ": Detour refused the tile"; return false; }
    mesh_data = relayout_links(std::span<const std::uint8_t>(nav, static_cast<std::size_t>(nav_size)));
    dtFree(nav);
    if (mesh_data.empty()) { error = name() + ": the tile's link pool could not be re-laid"; return false; }
    if (const char* why = detail::tile_mesh_defect(mesh_data); why != nullptr) {
        mesh_data.clear();
        polygons = 0;
        error = name() + ": " + why;
        return false;
    }
    return true;
}

std::vector<TileKey> tiles_touched(const NavProfile& profile, const BakeTriangles& geometry) {
    std::vector<TileKey> keys;
    if (geometry.vertices.empty() || geometry.indices.size() < 3) return keys;
    double x0 = static_cast<double>(geometry.vertices[0].x), x1 = x0, z0 = static_cast<double>(geometry.vertices[0].z), z1 = z0;
    for (const Vec3& v : geometry.vertices) {
        x0 = std::min(x0, static_cast<double>(v.x)); x1 = std::max(x1, static_cast<double>(v.x));
        z0 = std::min(z0, static_cast<double>(v.z)); z1 = std::max(z1, static_cast<double>(v.z));
    }
    const double t = static_cast<double>(profile.tile);
    for (std::int32_t z = tile_index(z0, t); z <= tile_index(z1, t); ++z)
        for (std::int32_t x = tile_index(x0, t); x <= tile_index(x1, t); ++x) keys.push_back(TileKey{x, z});
    return keys;
}

bool bake_tiles(const NavSettings& settings, std::uint32_t profile, const BakeTriangles& geometry, std::span<const TileKey> tiles, std::vector<BakedTile>& out, std::string& error,
                std::uint32_t workers, std::vector<MissingTile>* missing, std::uint32_t layer_base, const std::atomic<bool>* stop) {
    out.clear();
    const auto stopped = [stop] { return stop != nullptr && stop->load(std::memory_order_acquire); };
    if (layer_base % kLayersPerStack != 0 || layer_base > kMaxGraphChunks * kLayersPerStack) { error = "layer base " + std::to_string(layer_base) + " is no stack of the stable ids"; return false; }
    if (profile >= profile_count(settings)) { error = "profile " + std::to_string(profile) + " is not in the settings"; return false; }
    const NavProfile p = profile_of(settings, profile);
    if (!validate(settings, 0, error)) return false;
    if (geometry.indices.size() % 3 != 0 || (!geometry.areas.empty() && geometry.areas.size() * 3 != geometry.indices.size())) { error = "the bake's triangles and areas do not match"; return false; }
    for (const std::uint32_t i : geometry.indices)
        if (i >= geometry.vertices.size()) { error = "a triangle names a vertex past the end"; return false; }
    for (const TileKey k : tiles)
        if (k.x < -32768 || k.x > 32767 || k.z < -32768 || k.z > 32767) { error = tile_name(k.x, k.z) + " lies outside the signed 16-bit tile grid"; return false; }
    // each triangle goes to every tile its bounds touch, grown by the border
    const Voxels vx = voxels_of(p);
    const double t = static_cast<double>(p.tile), grow = static_cast<double>(vx.border) * static_cast<double>(p.cell);
    std::unordered_map<std::uint64_t, std::size_t> slot;
    for (std::size_t i = 0; i < tiles.size(); ++i) slot.emplace((static_cast<std::uint64_t>(static_cast<std::uint32_t>(tiles[i].z)) << 32) | static_cast<std::uint32_t>(tiles[i].x), i);
    std::vector<std::vector<std::uint32_t>> buckets(tiles.size());
    const std::size_t count = geometry.indices.size() / 3;
    for (std::size_t tri = 0; tri < count; ++tri) {
        double x0 = 1e300, x1 = -1e300, z0 = 1e300, z1 = -1e300;
        for (std::size_t k = 0; k < 3; ++k) {
            const Vec3& v = geometry.vertices[geometry.indices[tri * 3 + k]];
            x0 = std::min(x0, static_cast<double>(v.x)); x1 = std::max(x1, static_cast<double>(v.x));
            z0 = std::min(z0, static_cast<double>(v.z)); z1 = std::max(z1, static_cast<double>(v.z));
        }
        for (std::int32_t z = tile_index(z0 - grow, t); z <= tile_index(z1 + grow, t); ++z)
            for (std::int32_t x = tile_index(x0 - grow, t); x <= tile_index(x1 + grow, t); ++x) {
                const auto it = slot.find((static_cast<std::uint64_t>(static_cast<std::uint32_t>(z)) << 32) | static_cast<std::uint32_t>(x));
                if (it != slot.end()) buckets[it->second].push_back(static_cast<std::uint32_t>(tri));
            }
    }
    std::vector<std::size_t> order(tiles.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return tiles[a].z != tiles[b].z ? tiles[a].z < tiles[b].z : tiles[a].x < tiles[b].x; });
    std::vector<std::vector<BakedTile>> results(tiles.size());
    std::vector<std::string> errors(tiles.size());
    std::vector<char> failed(tiles.size(), 0);
    const auto run = [&](std::size_t begin, std::size_t end) {
        for (std::size_t i = begin; i < end && !stopped(); ++i) {
            const std::size_t k = order[i];
            if (!bake_one(p, geometry, buckets[k], tiles[k], layer_base, results[k], errors[k])) failed[k] = 1;
        }
    };
    if (workers != 1 && jobs::started() && jobs::worker_count() > 1) {
        jobs::Counter done;
        jobs::ParallelForDesc d;
        d.name = "nav.bake";
        d.subsystem = "navigation";
        d.count = order.size();
        d.batch = 1;
        d.fn = run;
        d.signal = &done;
        jobs::parallel_for(std::move(d));
        jobs::wait(done);
    } else {
        run(0, order.size());
    }
    if (stopped()) { error = "the bake was stopped"; return false; }
    for (const std::size_t k : order) {
        if (failed[k]) {
            if (missing == nullptr) { error = errors[k]; out.clear(); return false; }
            missing->push_back(MissingTile{tiles[k], profile, errors[k]});
            continue;
        }
        for (BakedTile& b : results[k]) out.push_back(std::move(b));
    }
    return true;
}

}  // namespace jage::navigation
