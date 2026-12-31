#include "jage/terrain/region.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>

#include "jage/assets/image.hpp"
#include "edit_detail.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"

namespace jage::terrain {
namespace {
namespace j = core::json;
bool check_map(const Heightmap& map, std::string& error) {
    if (!check_region_size(map.region, error)) return false;
    if (map.codes.size() != static_cast<std::size_t>(map.region.width) * map.region.depth) { error = "heightmap size must equal width * depth"; return false; }
    const double top = map.base + 65535.0 * map.quantum;
    if (!std::isfinite(map.base) || !std::isfinite(map.quantum) || map.quantum <= 0 || !std::isfinite(top) ||
        std::abs(map.base) >= static_cast<double>(FLT_MAX) || std::abs(top) >= static_cast<double>(FLT_MAX)) { error = "heightmap base and positive quantum must describe finite f32 heights"; return false; }
    return true;
}
float height(const Heightmap& map, std::size_t i) { return static_cast<float>(map.base + map.quantum * map.codes[i]); }
bool integer(const j::Value& object, const char* name, std::uint32_t& out) {
    const j::Value* v = object.find(name);
    if (v == nullptr || !v->is_number() || !(v->as_double() >= 0) || !(v->as_double() <= 1073741824.0) || std::floor(v->as_double()) != v->as_double()) return false;
    out = static_cast<std::uint32_t>(v->as_double());
    return true;
}
bool restore_file(const std::string& path, bool existed, const std::vector<std::uint8_t>& bytes) {
    return existed ? platform::write_file(path, bytes) : (!platform::exists(path) || platform::remove_file(path));
}
}

namespace {
// Each chunk the rectangle touches with its tile: fn(tile, directory, first and last quad of the rectangle in it).
template <class Fn>
bool each_chunk(std::string_view world, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid, const QuadPatch& p, std::string& error, const platform::ResolvedRoot* root, Fn&& fn) {
    const std::uint32_t q = terrain.samples - 1;
    if (!terrain.set || q == 0) { error = "the world has no terrain block"; return false; }
    if (p.width == 0 || p.depth == 0) return true;
    if (std::uint64_t{p.x} + p.width > std::uint64_t{grid.count_x} * q || std::uint64_t{p.z} + p.depth > std::uint64_t{grid.count_z} * q) { error = "a rectangle of quads beyond the world"; return false; }
    std::string chunks;
    if (!platform::checked_child(root, world, "chunks", chunks, error)) return false;
    for (std::uint32_t cz = p.z / q; cz <= (p.z + p.depth - 1) / q; ++cz)
        for (std::uint32_t cx = p.x / q; cx <= (p.x + p.width - 1) / q; ++cx) {
            std::string directory;
            EditTile tile;
            if (!platform::checked_child(root, chunks, grid.key_of(cx, cz), directory, error) || !read_edit_tile(directory, terrain, grid, cx, cz, tile, error, root)) return false;
            fn(tile, directory, std::max(p.x, cx * q), std::max(p.z, cz * q), std::min(p.x + p.width, (cx + 1) * q), std::min(p.z + p.depth, (cz + 1) * q));
        }
    return true;
}
}  // namespace

bool read_quads(std::string_view directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid, QuadPatch& out, std::string& error, const platform::ResolvedRoot* root) {
    JAGE_PROFILE_ZONE("terrain.read_quads", "terrain");
    const std::uint32_t q = terrain.samples - 1;
    out.quads.assign(std::size_t{out.width} * out.depth, {});
    return each_chunk(directory, terrain, grid, out, error, root, [&](const EditTile& tile, const std::string&, std::uint32_t x0, std::uint32_t z0, std::uint32_t x1, std::uint32_t z1) {
        for (std::uint32_t z = z0; z < z1; ++z)
            for (std::uint32_t x = x0; x < x1; ++x) out.quads[std::size_t{z - out.z} * out.width + (x - out.x)] = detail::quad_of(tile, std::size_t{z % q} * q + x % q);
    });
}

bool add_quads(std::string_view directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid, const QuadPatch& patch, StrokeEdit& edit, std::string& error, const platform::ResolvedRoot* root) {
    JAGE_PROFILE_ZONE("terrain.add_quads", "terrain");
    if (patch.quads.size() != std::size_t{patch.width} * patch.depth) { error = "patch size must equal width * depth"; return false; }
    const std::uint32_t q = terrain.samples - 1;
    edit.samples = terrain.samples;
    return each_chunk(directory, terrain, grid, patch, error, root, [&](const EditTile& tile, const std::string& chunk, std::uint32_t x0, std::uint32_t z0, std::uint32_t x1, std::uint32_t z1) {
        std::vector<std::uint8_t> paint = tile.paint;
        std::vector<std::uint16_t> blend = tile.blend;
        paint.resize(std::size_t{q} * q, 0);
        blend.resize(std::size_t{q} * q, 0);
        for (std::uint32_t z = z0; z < z1; ++z)
            for (std::uint32_t x = x0; x < x1; ++x) {
                const QuadLayers& to = patch.quads[std::size_t{z - patch.z} * patch.width + (x - patch.x)];
                const std::size_t i = std::size_t{z % q} * q + x % q;
                paint[i] = to.first;
                blend[i] = to.blend;
            }
        detail::paint_diff(chunk, q, tile, paint, blend, edit);
    });
}

bool check_region_size(const Region& r, std::string& error) {
    if (r.width == 0 || r.depth == 0 || r.x > 1073741824u || r.z > 1073741824u ||
        r.width > 1073741824u || r.depth > 1073741824u || static_cast<std::uint64_t>(r.width) * r.depth > 1073741824u) {
        error = "region needs positive width and depth, at most 2^30 samples and coordinates within 2^30";
        return false;
    }
    return true;
}

bool read_heightmap(std::string_view path, TileFormat format, Heightmap& out, std::string& error) {
    out = Heightmap{};
    error.clear();
    if (format != TileFormat::Raw && format != TileFormat::Png16) { error = "heightmap format must be raw or png16"; return false; }
    const std::string sidecar = std::string(path) + ".json";
    std::string text;
    if (!platform::read_text(sidecar, text)) { error = "cannot read " + sidecar; return false; }
    j::Value meta;
    j::ParseError parse_error;
    if (!j::parse(text, meta, parse_error)) { error = sidecar + ": " + parse_error.message; return false; }
    Heightmap map;
    std::uint32_t version = 0;
    if (!integer(meta, "version", version) || version != 1 || !integer(meta, "x", map.region.x) || !integer(meta, "z", map.region.z) ||
        !integer(meta, "width", map.region.width) || !integer(meta, "depth", map.region.depth)) { error = sidecar + ": expected version 1, x, z, width and depth in global samples"; return false; }
    const j::Value* base = meta.find("base"), *quantum = meta.find("quantum");
    if (base == nullptr || quantum == nullptr || !base->is_number() || !quantum->is_number()) { error = sidecar + ": expected height base and quantum in metres"; return false; }
    map.base = base->as_double(); map.quantum = quantum->as_double();
    if (!check_region_size(map.region, error)) return false;
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) { error = "cannot read " + std::string(path); return false; }
    const std::size_t count = static_cast<std::size_t>(map.region.width) * map.region.depth;
    if (format == TileFormat::Raw) {
        if (bytes.size() != count * 2) { error = "raw heightmap size must equal width * depth * 2 bytes"; return false; }
        map.codes.resize(count);
        for (std::size_t i = 0; i < count; ++i) map.codes[i] = static_cast<std::uint16_t>(static_cast<unsigned>(bytes[i * 2]) | (static_cast<unsigned>(bytes[i * 2 + 1]) << 8));
    } else {
        assets::Image img;
        if (!assets::decode_png(bytes, img, error)) return false;
        if (img.format != assets::PixelFormat::RGBA16) { error = "heightmap must be a 16-bit PNG"; return false; }
        if (img.width != map.region.width || img.height != map.region.depth) { error = "PNG heightmap size differs from sidecar width and depth"; return false; }
        map.codes.resize(count);
        for (std::size_t i = 0; i < count; ++i) std::memcpy(&map.codes[i], img.pixels.data() + i * 8, 2);
    }
    if (!check_map(map, error)) return false;
    out = std::move(map);
    return true;
}

bool write_heightmap(std::string_view path, TileFormat format, const Heightmap& map, std::string& error) {
    error.clear();
    if (!check_map(map, error)) return false;
    std::vector<std::uint8_t> bytes;
    if (format == TileFormat::Raw) {
        bytes.reserve(map.codes.size() * 2);
        for (const std::uint16_t code : map.codes) { bytes.push_back(static_cast<std::uint8_t>(code)); bytes.push_back(static_cast<std::uint8_t>(code >> 8)); }
    } else if (format == TileFormat::Png16) {
        assets::Image img;
        img.width = map.region.width; img.height = map.region.depth; img.format = assets::PixelFormat::RGBA16; img.srgb = false;
        img.pixels.resize(map.codes.size() * 8);
        for (std::size_t i = 0; i < map.codes.size(); ++i) {
            const std::uint16_t rgba[4] = {map.codes[i], map.codes[i], map.codes[i], 65535};
            std::memcpy(img.pixels.data() + i * 8, rgba, sizeof rgba);
        }
        bytes = assets::encode_png(img);
        if (bytes.empty()) { error = "cannot encode heightmap PNG"; return false; }
    } else { error = "heightmap format must be raw or png16"; return false; }
    const Region& r = map.region;
    const std::string meta = j::write(j::Value(j::Object{{"version", j::Value(1)}, {"x", j::Value(static_cast<std::int64_t>(r.x))},
        {"z", j::Value(static_cast<std::int64_t>(r.z))}, {"width", j::Value(static_cast<std::int64_t>(r.width))},
        {"depth", j::Value(static_cast<std::int64_t>(r.depth))}, {"base", j::Value(map.base)}, {"quantum", j::Value(map.quantum)}}));
    const std::string file(path), sidecar = file + ".json";
    const bool had_file = platform::exists(file), had_meta = platform::exists(sidecar);
    std::vector<std::uint8_t> old_file, old_meta;
    if ((had_file && !platform::read_file(file, old_file)) || (had_meta && !platform::read_file(sidecar, old_meta))) { error = "cannot read existing heightmap output"; return false; }
    const std::string staged_file = platform::temp_sibling(file), staged_meta = platform::temp_sibling(sidecar);
    const auto clean = [&] { (void)platform::remove_file(staged_file); (void)platform::remove_file(staged_meta); };
    if (!platform::write_file(staged_file, bytes) || !platform::write_text(staged_meta, meta)) { error = "cannot stage heightmap and sidecar"; clean(); return false; }
    if (!platform::replace_file(staged_file, file)) { error = "cannot replace " + file; clean(); return false; }
    if (!platform::replace_file(staged_meta, sidecar)) {
        error = "cannot replace " + sidecar;
        if (!restore_file(file, had_file, old_file)) error += "; cannot restore " + file;
        clean();
        return false;
    }
    clean();
    return true;
}

bool export_region(std::string_view directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid,
                   const Region& region, std::string_view path, TileFormat format, std::uint64_t& off_grid, std::string& error, const platform::ResolvedRoot* root) {
    off_grid = 0;
    Stamp patch;
    if (!read_region(directory, terrain, grid, region, patch, error, root)) return false;
    Heightmap map{region, terrain.base, terrain.quantum, {}};
    map.codes.reserve(patch.heights.size());
    for (const float h : patch.heights) {
        if (static_cast<double>(h) < terrain.base - terrain.quantum * 0.5 || static_cast<double>(h) > terrain.base + terrain.quantum * 65535.5) {
            error = "export height outside the world range";
            return false;
        }
        map.codes.push_back(height_code(terrain, h));
        if (!on_grid(terrain, h)) ++off_grid;
    }
    return write_heightmap(path, format, map, error);
}

bool prepare_import(std::string_view directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid,
                    const Region& expected, const Heightmap& map, StrokeEdit& out, std::string& error, const platform::ResolvedRoot* root) {
    out = StrokeEdit{};
    error.clear();
    if (!check_map(map, error) || !check_region(terrain, grid, expected, error)) return false;
    const Region& r = map.region;
    if (r.x != expected.x || r.z != expected.z || r.width != expected.width || r.depth != expected.depth) {
        error = "heightmap origin or size differs from the requested region";
        return false;
    }
    Stamp patch;
    if (!read_region(directory, terrain, grid, expected, patch, error, root)) return false;
    for (std::size_t i = 0; i < patch.heights.size(); ++i) {
        const float h = height(map, i);
        if (static_cast<double>(h) < terrain.base - terrain.quantum * 0.5 || static_cast<double>(h) > terrain.base + terrain.quantum * 65535.5) {
            error = "import height outside the world range at global sample (" + std::to_string(r.x + i % r.width) + ", " + std::to_string(r.z + i / r.width) + ")";
            return false;
        }
        if (map.base == terrain.base && map.quantum == terrain.quantum && height_code(terrain, patch.heights[i]) == map.codes[i]) continue;
        patch.heights[i] = h;
    }
    return prepare_patch(directory, terrain, grid, patch, StampBlend::Replace, 1, out, error, root);
}

bool heightmap_stamp(const Heightmap& map, const StampTransform& t, Stamp& out, std::string& error) {
    out = Stamp{};
    error.clear();
    if (!check_map(map, error)) return false;
    if (t.rotation > 270 || t.rotation % 90 != 0 || !std::isfinite(t.scale) || t.scale <= 0 ||
        t.blend > StampBlend::Max || !std::isfinite(t.strength) || t.strength < 0 || t.strength > 1) { error = "stamp needs rotation 0, 90, 180 or 270, positive scale and strength in [0, 1]"; return false; }
    const bool swap = t.rotation == 90 || t.rotation == 270;
    const std::uint32_t width = swap ? map.region.depth : map.region.width, depth = swap ? map.region.width : map.region.depth;
    const double w = std::floor(static_cast<double>(width - 1) * t.scale) + 1, d = std::floor(static_cast<double>(depth - 1) * t.scale) + 1;
    if (!std::isfinite(w) || !std::isfinite(d) || w > 1073741824.0 || d > 1073741824.0) { error = "scaled stamp exceeds the sample limit"; return false; }
    Region r{t.x, t.z, static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(d)};
    if (!check_region_size(r, error)) return false;
    Stamp patch{r.x, r.z, r.width, r.depth, {}};
    patch.heights.reserve(static_cast<std::size_t>(r.width) * r.depth);
    const auto sample = [&](std::uint32_t x, std::uint32_t z) {
        std::uint32_t sx = x, sz = z;
        if (t.rotation == 90) { sx = z; sz = map.region.depth - 1 - x; }
        if (t.rotation == 180) { sx = map.region.width - 1 - x; sz = map.region.depth - 1 - z; }
        if (t.rotation == 270) { sx = map.region.width - 1 - z; sz = x; }
        const std::size_t i = static_cast<std::size_t>(sz) * map.region.width + sx;
        return t.blend == StampBlend::Add ? static_cast<float>(map.quantum * map.codes[i]) : height(map, i);
    };
    for (std::uint32_t z = 0; z < r.depth; ++z)
        for (std::uint32_t x = 0; x < r.width; ++x) {
            const double u = std::min(static_cast<double>(x) / t.scale, static_cast<double>(width - 1));
            const double v = std::min(static_cast<double>(z) / t.scale, static_cast<double>(depth - 1));
            const auto x0 = static_cast<std::uint32_t>(u), z0 = static_cast<std::uint32_t>(v);
            const std::uint32_t x1 = std::min(x0 + 1, width - 1), z1 = std::min(z0 + 1, depth - 1);
            const double fx = u - x0, fz = v - z0;
            const double a = static_cast<double>(sample(x0, z0)), b = static_cast<double>(sample(x0, z1));
            const double lo = a + (static_cast<double>(sample(x1, z0)) - a) * fx;
            const double hi = b + (static_cast<double>(sample(x1, z1)) - b) * fx;
            patch.heights.push_back(static_cast<float>(lo + (hi - lo) * fz));
        }
    out = std::move(patch);
    return true;
}

}  // namespace jage::terrain
