// The world's u16 grid and the border validator (manual 42, "The world grid", "Validation").
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "detail.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/terrain/files_behind.hpp"
#include "jage/terrain/terrain.hpp"
#include "jage/terrain/edit.hpp"

namespace jage::terrain {

std::uint16_t height_code(const scene::WorldTerrain& t, float h) noexcept {
    const double v = std::floor((static_cast<double>(h) - t.base) / t.quantum + 0.5);
    if (!(v > 0)) return 0;
    return v >= 65535.0 ? std::uint16_t{65535} : static_cast<std::uint16_t>(v);
}

float code_height(const scene::WorldTerrain& t, std::uint16_t code) noexcept { return static_cast<float>(t.base + static_cast<double>(code) * t.quantum); }

bool on_grid(const scene::WorldTerrain& t, float h) noexcept { return std::bit_cast<std::uint32_t>(code_height(t, height_code(t, h))) == std::bit_cast<std::uint32_t>(h); }

namespace {

// One chunk's tile as the validator reads it: its four edges and its counts.
struct Tile {
    bool present = false;
    std::vector<float> west, east, south, north;  // x = 0, x = last (along z); z = 0, z = last (along x)
    TileEdges edges;
    float min = 0, max = 0;
    std::uint64_t off_grid = 0;
    bool paint = false, holes = false;
    std::uint32_t hole_quads = 0;
    std::vector<std::uint8_t> hole_bits;  // terrain.holes' bits, empty without holes
    ValidateReport::TileFiles files;
    std::vector<std::string> errors;
};

bool bit_equal(float a, float b) { return std::bit_cast<std::uint32_t>(a) == std::bit_cast<std::uint32_t>(b); }

void read_tile(const platform::ResolvedRoot* root, const std::string& chunks_dir, const std::string& key, const std::string& label, const scene::WorldTerrain& t, const scene::WorldGrid& g, std::uint32_t cx, std::uint32_t cz, Tile& out) {
    // each file of the tile checked below the root at its read; a refusal is the tile's error
    std::string refused;
    const auto file = [&](std::string_view name) {
        std::string full;
        if (!platform::checked_child(root, chunks_dir, key + "/" + std::string(name), full, refused)) out.errors.push_back(label + ": " + refused);
        return full;
    };
    std::vector<std::uint8_t> bytes;
    const std::string heights_file = file(scene::kTerrainFile);
    if (heights_file.empty()) return;
    if (!platform::read_file(heights_file, bytes)) {
        out.errors.push_back(label + ": no " + std::string(scene::kTerrainFile) + "; its borders are not compared");
        return;
    }
    out.files.heights = core::sha256(bytes);
    scene::HeightsHead h;
    std::string error;
    if (!scene::check_heights(bytes, h, error)) { out.errors.push_back(label + ": " + std::string(scene::kTerrainFile) + ": " + error); return; }
    const std::uint32_t s = t.samples;
    if (h.samples != s) { out.errors.push_back(label + ": " + std::to_string(h.samples) + " samples per axis, the world's terrain has " + std::to_string(s)); return; }
    const float spacing = static_cast<float>(g.cell) / static_cast<float>(s - 1);
    const double corner[3] = {g.origin_x + static_cast<double>(cx) * g.cell, 0.0, g.origin_z + static_cast<double>(cz) * g.cell};
    if (h.spacing != spacing || h.corner[0] != corner[0] || h.corner[1] != corner[1] || h.corner[2] != corner[2]) {
        char text[256];
        std::snprintf(text, sizeof text, ": spacing %.9g and corner (%.17g, %.17g, %.17g), the grid puts the tile at spacing %.9g and corner (%.17g, 0, %.17g)", static_cast<double>(h.spacing), h.corner[0], h.corner[1], h.corner[2],
                      static_cast<double>(spacing), corner[0], corner[2]);
        out.errors.push_back(label + text);
        return;
    }
    std::vector<float> heights(static_cast<std::size_t>(s) * s);
    std::memcpy(heights.data(), bytes.data() + sizeof h, heights.size() * sizeof(float));
    const std::string sculpt_file = file(kSculptFile);
    if (sculpt_file.empty()) return;
    Sculpt sculpt;
    if (const TileRead ss = read_tile_file_state(sculpt_file, bytes); ss != TileRead::Absent) {
        if (ss == TileRead::Error) { out.errors.push_back(label + ": cannot read " + std::string(kSculptFile)); return; }
        out.files.sculpt = core::sha256(bytes);
        if (!check_sculpt(bytes, s, sculpt, error) || !compose_sculpt(sculpt, heights, error)) { out.errors.push_back(label + ": " + std::string(kSculptFile) + ": " + error); return; }
    }
    const auto* p = reinterpret_cast<const std::uint8_t*>(heights.data());
    const auto at = [&](std::uint32_t x, std::uint32_t z) { float v; std::memcpy(&v, p + (static_cast<std::size_t>(z) * s + x) * 4, 4); return v; };
    out.west.resize(s); out.east.resize(s); out.south.resize(s); out.north.resize(s);
    for (std::uint32_t i = 0; i < s; ++i) { out.west[i] = at(0, i); out.east[i] = at(s - 1, i); out.south[i] = at(i, 0); out.north[i] = at(i, s - 1); }
    const float low = static_cast<float>(t.base - t.quantum * 0.5), high = static_cast<float>(t.base + t.quantum * 65535.5);
    std::uint64_t outside = 0;
    out.min = at(0, 0);
    out.max = out.min;
    for (std::size_t i = 0; i < static_cast<std::size_t>(s) * s; ++i) {
        float v;
        std::memcpy(&v, p + i * 4, 4);
        out.min = std::min(out.min, v);
        out.max = std::max(out.max, v);
        if (v < low || v > high) ++outside;
        else if (!on_grid(t, v)) ++out.off_grid;
    }
    if (outside != 0) {
        char text[200];
        std::snprintf(text, sizeof text, ": %llu heights outside the world's u16 grid of %.9g to %.9g m (min %.9g, max %.9g)", static_cast<unsigned long long>(outside), t.base, t.base + t.quantum * 65535.0, static_cast<double>(out.min),
                      static_cast<double>(out.max));
        out.errors.push_back(label + text);
    }
    // the apron is what the bakes copy: the sculpted heights on the grid
    round_sculpted(sculpt, t, heights);
    out.edges.read(heights, s);
    const std::uint32_t q = s - 1;
    if (const std::string paint_file = file(scene::kPaintFile); !paint_file.empty() && read_tile_file(paint_file, bytes)) {
        out.paint = true;
        out.files.paint = core::sha256(bytes);
        std::span<const std::uint8_t> indices;
        if (t.layers.empty()) out.errors.push_back(label + ": " + std::string(scene::kPaintFile) + " in a world without a layer table");
        else if (!scene::check_paint(bytes, q, static_cast<std::uint32_t>(t.layers.size()), indices, error)) out.errors.push_back(label + ": " + std::string(scene::kPaintFile) + ": " + error);
    }
    if (const std::string blend_file = file(scene::kBlendFile); !blend_file.empty() && read_tile_file(blend_file, bytes)) {
        out.files.blend = core::sha256(bytes);
        std::vector<std::uint16_t> blend;
        if (t.layers.empty()) out.errors.push_back(label + ": " + std::string(scene::kBlendFile) + " in a world without a layer table");
        else if (!scene::check_blend(bytes, q, static_cast<std::uint32_t>(t.layers.size()), blend, error)) out.errors.push_back(label + ": " + std::string(scene::kBlendFile) + ": " + error);
    }
    if (const std::string holes_file = file(scene::kHolesFile); !holes_file.empty() && read_tile_file(holes_file, bytes)) {
        out.holes = true;
        out.files.holes = core::sha256(bytes);
        std::vector<std::uint8_t> cut;
        if (!scene::check_holes(bytes, q, cut, out.hole_quads, error)) out.errors.push_back(label + ": " + std::string(scene::kHolesFile) + ": " + error);
        else out.hole_bits.assign(bytes.end() - static_cast<std::ptrdiff_t>((static_cast<std::size_t>(q) * q + 7) / 8), bytes.end());
    }
    if (const std::string cells_file = file(scene::kVegetationCellsFile); !cells_file.empty() && platform::read_file(cells_file, bytes)) out.files.cells = core::sha256(bytes);
    out.present = true;
}

constexpr char kTilesMagic[8] = {'J', 'A', 'G', 'E', 'T', 'I', 'L', 'E'};
constexpr std::uint32_t kTilesVersion = 1;

// What decides a tile's result besides its files: the format, the world's name in the messages, the terrain block and the grid.
core::Sha256 tiles_context(std::string_view world, const scene::WorldTerrain& t, const scene::WorldGrid& g) {
    core::Sha256Stream s;
    s.update(std::to_string(kTilesVersion) + "\n" + std::string(world) + "\n" + g.key + "\n");
    for (const std::string& l : t.layers) s.update(l + "\n");
    const double f[5] = {t.base, t.quantum, g.origin_x, g.origin_z, g.cell};
    const std::uint32_t c[3] = {t.samples, g.count_x, g.count_z};
    s.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(f), sizeof f));
    s.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(c), sizeof c));
    return s.finish();
}

// One tile of the record, moved by `io(pointer, bytes)`: the writer's and the reader's order are this one.
template <class Io>
void tile_bytes(Tile& t, std::uint32_t samples, Io&& io) {
    for (core::Sha256* h : {&t.files.heights, &t.files.paint, &t.files.holes, &t.files.sculpt, &t.files.cells, &t.files.blend}) io(h->bytes.data(), h->bytes.size());
    std::uint8_t flags[4] = {static_cast<std::uint8_t>(t.paint), static_cast<std::uint8_t>(t.holes), static_cast<std::uint8_t>(!t.hole_bits.empty()), 0};
    io(flags, sizeof flags);
    t.paint = flags[0] != 0;
    t.holes = flags[1] != 0;
    io(&t.min, 4);
    io(&t.max, 4);
    io(&t.hole_quads, 4);
    io(&t.off_grid, 8);
    t.edges.samples = samples;
    for (std::vector<float>* v : {&t.west, &t.east, &t.south, &t.north}) { v->resize(samples); io(v->data(), v->size() * 4); }
    for (std::vector<float>* v : {&t.edges.cols, &t.edges.rows}) { v->resize(static_cast<std::size_t>(samples) * 6); io(v->data(), v->size() * 4); }
    if (flags[2] == 0) return;
    const std::size_t quads = static_cast<std::size_t>(samples - 1) * (samples - 1);
    t.hole_bits.resize((quads + 7) / 8);
    io(t.hole_bits.data(), t.hole_bits.size());
}

// The tiles of the record whose stamps are this check's; a record of another world, or one cut short, gives none.
void read_kept(const KeptTiles& kept, const core::Sha256& context, std::uint32_t samples, std::vector<Tile>& tiles, std::vector<std::uint8_t>& b) {
    constexpr std::size_t head = sizeof kTilesMagic + 32;
    if (!platform::read_file(kept.path, b) || b.size() < head || std::memcmp(b.data(), kTilesMagic, 8) != 0 || std::memcmp(b.data() + 8, context.bytes.data(), 32) != 0) return;
    std::size_t at = head;
    while (at < b.size()) {
        std::uint32_t k = 0;
        core::Sha256 stamps;
        bool whole = true;
        const auto take = [&](void* to, std::size_t n) {
            whole = whole && n <= b.size() - at;
            if (!whole) return;
            std::memcpy(to, b.data() + at, n);
            at += n;
        };
        Tile tile;
        take(&k, 4);
        take(stamps.bytes.data(), 32);
        tile_bytes(tile, samples, take);
        if (!whole) return;
        tile.present = true;
        if (k < tiles.size() && k < kept.stamps.size() && !(stamps == core::Sha256{}) && stamps == kept.stamps[k]) tiles[k] = std::move(tile);
    }
}

void write_kept(const KeptTiles& kept, const core::Sha256& context, std::uint32_t samples, std::vector<Tile>& tiles, const std::vector<std::uint8_t>& previous) {
    std::vector<std::uint8_t> b;
    const auto put = [&](const void* from, std::size_t n) { const auto* p = static_cast<const std::uint8_t*>(from); b.insert(b.end(), p, p + n); };
    put(kTilesMagic, sizeof kTilesMagic);
    put(context.bytes.data(), 32);
    for (std::uint32_t k = 0; k < tiles.size() && k < kept.stamps.size(); ++k) {
        if (!tiles[k].present || !tiles[k].errors.empty() || kept.stamps[k] == core::Sha256{}) continue;
        put(&k, 4);
        put(kept.stamps[k].bytes.data(), 32);
        tile_bytes(tiles[k], samples, put);
    }
    if (b == previous) return;
    if (!platform::create_directories(platform::parent_path(kept.path)) || !platform::write_file(kept.path, b))
        core::emit(core::Severity::Warning, "terrain", "cannot write the terrain tiles' record " + kept.path + "; the next check of a changed world reads every tile");
}

struct Compare {
    std::uint32_t differing = 0, first = 0;
    double max = 0;
};
Compare compare(const std::vector<float>& a, const std::vector<float>& b) {
    Compare c;
    for (std::uint32_t i = 0; i < a.size(); ++i) {
        if (bit_equal(a[i], b[i])) continue;
        if (c.differing++ == 0) c.first = i;
        c.max = std::max(c.max, std::abs(static_cast<double>(a[i]) - static_cast<double>(b[i])));
    }
    return c;
}

}  // namespace

bool validate_world(const scene::Project& project, std::string_view world, unsigned workers, ValidateReport& out, std::string& error) {
    JAGE_PROFILE_ZONE("terrain.validate", "terrain");
    const std::int64_t t0 = platform::monotonic_ns();
    out = ValidateReport{};
    const scene::DocumentEntry* entry = project.document(world);
    if (entry == nullptr || entry->kind != "world") { error = "no world named " + std::string(world) + " in project.json"; return false; }
    std::string world_dir;
    if (!project.scene_path(world, "", world_dir, error)) return false;
    scene::Document doc;
    std::vector<scene::Issue> issues;
    if (!project.load_document(world, doc, issues, error) || doc.kind() != scene::DocumentKind::World) { error = std::string(world) + " is not a world document"; return false; }
    validate_tiles(world_dir, world, doc.terrain(), doc.grid(), workers, out, project.resolved_root().get());
    std::vector<std::string> block;
    for (const scene::Issue& i : issues) if (i.field == "terrain") block.push_back(std::string(world) + ": " + i.text());
    out.errors.insert(out.errors.begin(), block.begin(), block.end());
    out.seconds = static_cast<double>(platform::monotonic_ns() - t0) / 1e9;
    return true;
}

void validate_tiles(std::string_view world_dir, std::string_view world, const scene::WorldTerrain& t, const scene::WorldGrid& g, unsigned workers, ValidateReport& out, const platform::ResolvedRoot* root,
                    KeptTiles* kept) {
    const std::int64_t t0 = platform::monotonic_ns();
    out = ValidateReport{};
    out.terrain = t.set;
    out.block = t;
    if (!t.set) return;
    const std::uint32_t nx = g.count_x, nz = g.count_z;
    out.chunks = nx * nz;
    out.borders_expected = (nx - 1) * nz + nx * (nz - 1);
    out.corners_expected = (nx - 1) * (nz - 1);
    std::vector<Tile> tiles(out.chunks);
    std::vector<std::string> keys(out.chunks);
    for (std::uint32_t k = 0; k < out.chunks; ++k) keys[k] = g.key_of(k % nx, k / nx);
    std::string chunks_dir, refused;
    if (!platform::checked_child(root, world_dir, "chunks", chunks_dir, refused)) { out.errors.push_back(std::string(world) + ": " + refused); return; }
    const core::Sha256 context = kept != nullptr ? tiles_context(world, t, g) : core::Sha256{};
    std::vector<std::uint8_t> previous;
    if (kept != nullptr) read_kept(*kept, context, t.samples, tiles, previous);
    std::atomic<std::uint32_t> read{0};
    const auto stopped = [kept] { return kept != nullptr && kept->stop != nullptr && kept->stop->load(std::memory_order_acquire); };
    out.workers = detail::parallel_for(out.chunks, workers, [&](std::size_t k) {
        const auto c = static_cast<std::uint32_t>(k);
        if (tiles[k].present || stopped()) return;
        read.fetch_add(1, std::memory_order_relaxed);
        read_tile(root, chunks_dir, keys[k], std::string(world) + "/" + keys[k], t, g, c % nx, c / nx, tiles[k]);
    });
    if (stopped()) return;
    if (kept != nullptr) {
        kept->read = read.load(std::memory_order_relaxed);
        // a tile write begun meanwhile showed bytes its file does not have yet
        if (kept->read != 0 && !has_pending_tile_files(world_dir)) write_kept(*kept, context, t.samples, tiles, previous);
    }
    bool first = true;
    for (const Tile& tile : tiles) {
        out.errors.insert(out.errors.end(), tile.errors.begin(), tile.errors.end());
        if (!tile.present) continue;
        ++out.tiles;
        out.paint += tile.paint ? 1u : 0u;
        out.holes += tile.holes ? 1u : 0u;
        out.hole_quads += tile.hole_quads;
        out.off_grid += tile.off_grid;
        out.min_height = first ? tile.min : std::min(out.min_height, tile.min);
        out.max_height = first ? tile.max : std::max(out.max_height, tile.max);
        first = false;
    }
    const auto border = [&](std::uint32_t a, std::uint32_t b, const std::vector<float>& ea, const std::vector<float>& eb) {
        if (!tiles[a].present || !tiles[b].present) return;
        ++out.borders_compared;
        out.samples_compared += ea.size();
        const Compare c = compare(ea, eb);
        if (c.differing == 0) { ++out.borders_equal; return; }
        out.samples_differing += c.differing;
        char text[200];
        std::snprintf(text, sizeof text, ": %u of %zu shared samples differ, the first at %u, by up to %.9g m", c.differing, ea.size(), c.first, c.max);
        out.errors.push_back("border " + std::string(world) + "/" + keys[a] + " | " + keys[b] + text);
    };
    for (std::uint32_t z = 0; z < nz; ++z)
        for (std::uint32_t x = 0; x + 1 < nx; ++x) border(z * nx + x, z * nx + x + 1, tiles[z * nx + x].east, tiles[z * nx + x + 1].west);
    for (std::uint32_t z = 0; z + 1 < nz; ++z)
        for (std::uint32_t x = 0; x < nx; ++x) border(z * nx + x, (z + 1) * nx + x, tiles[z * nx + x].north, tiles[(z + 1) * nx + x].south);
    const std::uint32_t last = t.samples - 1;
    for (std::uint32_t z = 1; z < nz; ++z)
        for (std::uint32_t x = 1; x < nx; ++x) {
            const std::uint32_t sw = (z - 1) * nx + x - 1, se = (z - 1) * nx + x, nw = z * nx + x - 1, ne = z * nx + x;
            if (!tiles[sw].present || !tiles[se].present || !tiles[nw].present || !tiles[ne].present) continue;
            ++out.corners_compared;
            const float v[4] = {tiles[sw].north[last], tiles[se].north[0], tiles[nw].south[last], tiles[ne].south[0]};
            if (bit_equal(v[0], v[1]) && bit_equal(v[0], v[2]) && bit_equal(v[0], v[3])) { ++out.corners_equal; continue; }
            char text[160];
            std::snprintf(text, sizeof text, ": the shared corner is %.9g, %.9g, %.9g and %.9g m", static_cast<double>(v[0]), static_cast<double>(v[1]), static_cast<double>(v[2]), static_cast<double>(v[3]));
            out.errors.push_back("corner " + std::string(world) + "/" + keys[sw] + " | " + keys[se] + " | " + keys[nw] + " | " + keys[ne] + text);
        }
    out.files.resize(out.chunks);
    for (std::uint32_t k = 0; k < out.chunks; ++k) out.files[k] = tiles[k].files;
    out.aprons.assign(out.chunks, core::Sha256{});
    detail::parallel_for(out.chunks, workers, [&](std::size_t k) {
        if (!tiles[k].present) return;
        const auto c = static_cast<std::uint32_t>(k);
        const std::int64_t x = c % nx, z = c / nx;
        const TileEdges* neighbours[9] = {};
        std::span<const std::uint8_t> holes[9];
        for (std::int64_t dz = -1; dz <= 1; ++dz)
            for (std::int64_t dx = -1; dx <= 1; ++dx) {
                const std::int64_t ax = x + dx, az = z + dz;
                if ((dx == 0 && dz == 0) || ax < 0 || az < 0 || ax >= nx || az >= nz || !tiles[static_cast<std::size_t>(az * nx + ax)].present) continue;
                neighbours[(dz + 1) * 3 + dx + 1] = &tiles[static_cast<std::size_t>(az * nx + ax)].edges;
                holes[(dz + 1) * 3 + dx + 1] = tiles[static_cast<std::size_t>(az * nx + ax)].hole_bits;
            }
        std::vector<float> ring;
        apron_ring(tiles[k].edges, neighbours, ring);
        // the shape's no-collision samples, so a changed hole rebakes every package whose shape it reaches
        std::vector<std::uint8_t> apron_cut, no_collision;
        physics::terrain_apron_holes(t.samples, holes, apron_cut);
        physics::StaticTerrain shape;
        shape.samples = t.samples;
        shape.apron = kApron;
        shape.holes = tiles[k].hole_bits;
        shape.apron_holes = apron_cut;
        physics::terrain_no_collision(shape, no_collision);
        out.aprons[k] = apron_digest(ring, no_collision);
    });
    if (out.borders_compared < out.borders_expected || out.corners_compared < out.corners_expected)
        out.errors.push_back(std::string(world) + ": compared " + std::to_string(out.borders_compared) + " of " + std::to_string(out.borders_expected) + " borders and " + std::to_string(out.corners_compared) + " of " +
                             std::to_string(out.corners_expected) + " corners");
    out.seconds = static_cast<double>(platform::monotonic_ns() - t0) / 1e9;
}

std::string summary(const ValidateReport& r) {
    if (!r.terrain) return "no terrain block";
    char text[512];
    std::snprintf(text, sizeof text, "%u of %u tiles, %u of %u borders compared (%u equal), %u of %u corners compared (%u equal), %llu shared samples (%llu differ), %u with paint, %u with holes (%llu quads), %llu heights off the u16 grid, heights %.9g to %.9g m, %zu errors, %.3f s on %u threads",
                  r.tiles, r.chunks, r.borders_compared, r.borders_expected, r.borders_equal, r.corners_compared, r.corners_expected, r.corners_equal, static_cast<unsigned long long>(r.samples_compared),
                  static_cast<unsigned long long>(r.samples_differing), r.paint, r.holes, static_cast<unsigned long long>(r.hole_quads), static_cast<unsigned long long>(r.off_grid), static_cast<double>(r.min_height),
                  static_cast<double>(r.max_height), r.errors.size(), r.seconds, r.workers);
    return text;
}

}  // namespace jage::terrain
