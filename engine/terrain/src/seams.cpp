// The physics seam check: every tile built as its static block, every shared sample's decode compared (manual 42, "Seams").
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "detail.hpp"
#include "jage/core/profiler.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/terrain/files_behind.hpp"
#include "jage/terrain/terrain.hpp"

namespace jage::terrain {

namespace {

// a tile's decoded edges: x = 0, x = last (along z); z = 0, z = last (along x)
struct Decoded {
    bool present = false;
    std::vector<float> west, east, south, north;
    double build_ms = 0;
    std::string error;
};

void decode_tile(const platform::ResolvedRoot& root, const std::string& chunks_dir, const scene::WorldTerrain& t, const scene::WorldGrid& g, std::uint32_t x, std::uint32_t z, Decoded& out) {
    const std::string key = g.key_of(x, z);
    std::vector<std::uint8_t> bytes;
    std::string heights_file, holes_file;
    if (!root.below(chunks_dir, key + "/" + std::string(scene::kTerrainFile), heights_file, out.error) || !root.below(chunks_dir, key + "/" + std::string(scene::kHolesFile), holes_file, out.error)) { out.error = key + ": " + out.error; return; }
    if (!platform::read_file(heights_file, bytes)) { out.error = key + ": no " + std::string(scene::kTerrainFile) + "; its borders are not compared"; return; }
    scene::HeightsHead head;
    std::string error;
    if (!scene::check_heights(bytes, head, error)) { out.error = key + ": " + error; return; }
    const std::uint32_t s = head.samples;
    const std::span<const float> own(reinterpret_cast<const float*>(bytes.data() + sizeof head), static_cast<std::size_t>(s) * s);
    std::vector<float> field;
    core::Sha256 digest;
    if (!apron_heights(chunks_dir, g, x, z, own, s, field, digest, error, &root, &t)) { out.error = key + ": " + error; return; }
    // the holes too: no-collision samples take part in Jolt's block ranges
    std::vector<std::uint8_t> holes, ring;
    if (read_tile_file(holes_file, holes)) {
        std::vector<std::uint8_t> cut;
        std::uint32_t count = 0;
        if (!scene::check_holes(holes, s - 1, cut, count, error)) { out.error = key + ": " + std::string(scene::kHolesFile) + ": " + error; return; }
        holes.erase(holes.begin(), holes.end() - static_cast<std::ptrdiff_t>((static_cast<std::size_t>(s - 1) * (s - 1) + 7) / 8));
    }
    if (!apron_holes(chunks_dir, g, x, z, s, ring, error, &root)) { out.error = key + ": " + error; return; }
    physics::StaticBlockDesc d;
    d.chunk = z * g.count_x + x;
    d.origin = physics::Vec3{static_cast<float>(head.corner[0]), static_cast<float>(head.corner[1]), static_cast<float>(head.corner[2])};
    d.terrain.stable_id = head.stable;
    d.terrain.samples = s;
    d.terrain.spacing = head.spacing;
    d.terrain.origin = d.origin;
    d.terrain.heights = field;
    d.terrain.apron = kApron;
    d.terrain.min_height = static_cast<float>(t.base);
    d.terrain.max_height = static_cast<float>(t.base + t.quantum * 65535.0);
    d.terrain.holes = holes;
    d.terrain.apron_holes = ring;
    physics::PreparedBlock block;
    const std::int64_t t0 = platform::monotonic_ns();
    if (!physics::prepare_static_block(d, block, error)) { out.error = key + ": " + error; return; }
    out.build_ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
    out.west.resize(s); out.east.resize(s); out.south.resize(s); out.north.resize(s);
    bool fine = true;
    for (std::uint32_t i = 0; i < s; ++i) {
        fine = fine && physics::static_block_terrain_height(block, 0, i, out.west[i]) && physics::static_block_terrain_height(block, s - 1, i, out.east[i]);
        fine = fine && physics::static_block_terrain_height(block, i, 0, out.south[i]) && physics::static_block_terrain_height(block, i, s - 1, out.north[i]);
    }
    if (!fine) { out.error = key + ": the built block has no terrain"; return; }
    out.present = true;
}

}  // namespace

bool check_seams(const scene::Project& project, std::string_view world, unsigned workers, SeamReport& out, std::string& error) {
    JAGE_PROFILE_ZONE("terrain.seams", "terrain");
    const std::int64_t t0 = platform::monotonic_ns();
    out = SeamReport{};
    const scene::DocumentEntry* entry = project.document(world);
    if (entry == nullptr || entry->kind != "world") { error = "no world named " + std::string(world) + " in project.json"; return false; }
    scene::Document doc;
    std::vector<scene::Issue> issues;
    if (!project.load_document(world, doc, issues, error) || doc.kind() != scene::DocumentKind::World) { error = std::string(world) + " is not a world document"; return false; }
    if (!doc.terrain().set) { error = std::string(world) + " has no terrain block"; return false; }
    const scene::WorldGrid& g = doc.grid();
    const std::uint32_t nx = g.count_x, nz = g.count_z, n = nx * nz;
    out.borders_expected = (nx - 1) * nz + nx * (nz - 1);
    out.corners_expected = (nx - 1) * (nz - 1);
    std::vector<Decoded> tiles(n);
    std::string chunks_dir;
    if (!project.scene_path(world, "chunks", chunks_dir, error)) return false;
    const platform::ResolvedRoot& root = *project.resolved_root();
    out.workers = detail::parallel_for(n, workers, [&](std::size_t k) {
        const auto c = static_cast<std::uint32_t>(k);
        decode_tile(root, chunks_dir, doc.terrain(), g, c % nx, c / nx, tiles[k]);
    });
    for (const Decoded& d : tiles) {
        if (!d.error.empty()) out.errors.push_back(std::string(world) + "/" + d.error);
        out.tiles += d.present ? 1u : 0u;
        out.build_ms += d.build_ms;
    }
    const auto compare = [&](std::uint32_t a, std::uint32_t b, const std::vector<float>& ea, const std::vector<float>& eb) {
        if (!tiles[a].present || !tiles[b].present) return;
        ++out.borders_compared;
        std::uint32_t differ = 0;
        for (std::size_t i = 0; i < ea.size(); ++i) {
            ++out.samples_compared;
            if (std::bit_cast<std::uint32_t>(ea[i]) == std::bit_cast<std::uint32_t>(eb[i])) continue;
            ++differ;
            out.max_difference = std::max(out.max_difference, std::fabs(static_cast<double>(ea[i]) - static_cast<double>(eb[i])));
        }
        out.samples_differing += differ;
        if (differ == 0) { ++out.borders_equal; return; }
        out.errors.push_back("border " + std::string(world) + "/" + g.key_of(a % nx, a / nx) + " | " + g.key_of(b % nx, b / nx) + ": " + std::to_string(differ) + " samples decode differently");
    };
    for (std::uint32_t z = 0; z < nz; ++z)
        for (std::uint32_t x = 0; x + 1 < nx; ++x) compare(z * nx + x, z * nx + x + 1, tiles[z * nx + x].east, tiles[z * nx + x + 1].west);
    for (std::uint32_t z = 0; z + 1 < nz; ++z)
        for (std::uint32_t x = 0; x < nx; ++x) compare(z * nx + x, (z + 1) * nx + x, tiles[z * nx + x].north, tiles[(z + 1) * nx + x].south);
    for (std::uint32_t z = 1; z < nz; ++z)
        for (std::uint32_t x = 1; x < nx; ++x) {
            const std::uint32_t sw = (z - 1) * nx + x - 1, se = (z - 1) * nx + x, nw = z * nx + x - 1, ne = z * nx + x;
            if (!tiles[sw].present || !tiles[se].present || !tiles[nw].present || !tiles[ne].present) continue;
            ++out.corners_compared;
            const float v[4] = {tiles[sw].north.back(), tiles[se].north.front(), tiles[nw].south.back(), tiles[ne].south.front()};
            const auto bits = [](float f) { return std::bit_cast<std::uint32_t>(f); };
            if (bits(v[0]) == bits(v[1]) && bits(v[0]) == bits(v[2]) && bits(v[0]) == bits(v[3])) { ++out.corners_equal; continue; }
            out.errors.push_back("corner " + std::string(world) + "/" + g.key_of(x, z) + ": its four tiles decode the shared sample differently");
        }
    if (out.borders_compared < out.borders_expected || out.corners_compared < out.corners_expected || out.tiles == 0)
        out.errors.push_back(std::string(world) + ": " + std::to_string(out.tiles) + " tiles built, compared " + std::to_string(out.borders_compared) + " of " + std::to_string(out.borders_expected) + " borders and " +
                             std::to_string(out.corners_compared) + " of " + std::to_string(out.corners_expected) + " corners");
    out.seconds = static_cast<double>(platform::monotonic_ns() - t0) / 1e9;
    return true;
}

}  // namespace jage::terrain
