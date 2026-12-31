#include "jage/terrain/region.hpp"
#include "jage/terrain/files_behind.hpp"
#include "edit_detail.hpp"
#include "edit_internal.hpp"

#include <algorithm>
#include <bit>
#include <cfloat>
#include <cmath>
#include <utility>

#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"

namespace jage::terrain {
namespace {
bool equal(float a, float b) { return std::bit_cast<std::uint32_t>(a) == std::bit_cast<std::uint32_t>(b); }
struct Loaded {
    std::string directory;
    EditTile tile;
    Sculpt edited;
    SampleRect region;
    bool dirty = false;
};
struct Copy { Loaded* tile; std::uint32_t x, z; };
struct Reader {
    std::string chunks;
    const scene::WorldTerrain& terrain;
    const scene::WorldGrid& grid;
    const platform::ResolvedRoot* root;
    std::map<std::uint32_t, Loaded> tiles;

    bool copies(std::uint32_t x, std::uint32_t z, std::vector<Copy>& out, std::string& error) {
        out.clear();
        const std::uint32_t q = terrain.samples - 1;
        const std::uint32_t x0 = x == 0 ? 0 : (x - 1) / q, x1 = std::min(x / q, grid.count_x - 1);
        const std::uint32_t z0 = z == 0 ? 0 : (z - 1) / q, z1 = std::min(z / q, grid.count_z - 1);
        for (std::uint32_t cz = z0; cz <= z1; ++cz)
            for (std::uint32_t cx = x0; cx <= x1; ++cx) {
                const std::uint32_t key = cz * grid.count_x + cx;
                auto it = tiles.find(key);
                if (it == tiles.end()) {
                    Loaded loaded;
                    if (!platform::checked_child(root, chunks, grid.key_of(cx, cz), loaded.directory, error)) return false;
                    if (!read_edit_tile(loaded.directory, terrain, grid, cx, cz, loaded.tile, error, root)) return false;
                    loaded.edited = loaded.tile.sculpt;
                    it = tiles.emplace(key, std::move(loaded)).first;
                }
                out.push_back(Copy{&it->second, x - cx * q, z - cz * q});
            }
        const Copy& first = out.front();
        const std::size_t i = static_cast<std::size_t>(first.z) * terrain.samples + first.x;
        for (const Copy& copy : out) {
            const std::size_t j = static_cast<std::size_t>(copy.z) * terrain.samples + copy.x;
            if (!equal(first.tile->tile.base[i], copy.tile->tile.base[j]) || !equal(first.tile->tile.heights[i], copy.tile->tile.heights[j])) {
                error = "shared sample (" + std::to_string(x) + ", " + std::to_string(z) + ") differs between " + first.tile->directory + " and " + copy.tile->directory;
                return false;
            }
        }
        return true;
    }
};


bool store_sample(Reader& reader, const std::vector<Copy>& copies, std::uint32_t x, std::uint32_t z,
                  float base, float after, StrokeEdit& edit, std::string& error) {
    if (after == 0) after = 0;
    if (!detail::sculpt_fits(reader.terrain, base, after)) {
        error = "edit produces a height outside the world range at global sample (" + std::to_string(x) + ", " + std::to_string(z) + ")";
        return false;
    }
    bool changed = false;
    for (const Copy& copy : copies) {
        Loaded& tile = *copy.tile;
        if (equal(after, tile.tile.sculpt.at(copy.x, copy.z))) continue;
        changed = true;
        tile.edited.set(copy.x, copy.z, after);
        if (!tile.dirty) tile.region = SampleRect{copy.x, copy.z, copy.x + 1, copy.z + 1};
        else {
            tile.region.x0 = std::min(tile.region.x0, copy.x); tile.region.z0 = std::min(tile.region.z0, copy.z);
            tile.region.x1 = std::max(tile.region.x1, copy.x + 1); tile.region.z1 = std::max(tile.region.z1, copy.z + 1);
        }
        tile.dirty = true;
    }
    if (changed) ++edit.changed;
    return true;
}

void finish_edit(Reader& reader, StrokeEdit& edit) {
    for (auto& [key, tile] : reader.tiles) {
        (void)key;
        if (!tile.dirty) continue;
        detail::sculpt_diff(tile.directory, tile.region, tile.tile.sculpt, tile.edited, edit);
    }
}

bool replace(const std::string& path, const std::shared_ptr<const std::vector<std::uint8_t>>& bytes, bool present) {
    if (!present) return !platform::exists(path) || platform::remove_file(path);
    return bytes != nullptr && platform::write_file(path, *bytes);
}
}

bool prepare_stroke(std::string_view world_directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid,
                    const Stroke& stroke, StrokeEdit& out, std::string& error, const platform::ResolvedRoot* root) {
    JAGE_PROFILE_ZONE("terrain.stroke", "terrain");
    out = StrokeEdit{};
    error.clear();
    if (!terrain.set) { error = "the world has no terrain block"; return false; }
    if (!terrain.valid(error) || !grid.valid(error) || !check_stroke(stroke, error)) return false;
    if (stroke.brush == Brush::Paint || stroke.brush == Brush::Hole)
        return prepare_quad_stroke(world_directory, terrain, grid, stroke, out, error, root);
    const std::uint32_t q = terrain.samples - 1, last_x = grid.count_x * q, last_z = grid.count_z * q;
    const float spacing = static_cast<float>(grid.cell) / static_cast<float>(q);
    if (!std::isfinite(spacing) || spacing <= 0) { error = "terrain sample spacing must be positive finite metres"; return false; }
    detail::Footprint area(stroke, spacing);
    if (!area.init(last_x, last_z, error)) return false;
    Reader reader{{}, terrain, grid, root, {}};
    if (!platform::checked_child(root, world_directory, "chunks", reader.chunks, error)) return false;
    StrokeEdit edit;
    edit.samples = terrain.samples;
    std::vector<Copy> copies, neighbours;
    bool touched = false;
    for (std::uint32_t z = area.z0; z <= area.z1; ++z) {
        area.begin_row(z);
        for (std::uint32_t x = area.x0; x <= area.x1; ++x) {
            const float weight = area.weight(x, z);
            if (weight <= 0) continue;
            touched = true;
            if (!reader.copies(x, z, copies, error)) return false;
            const Copy& first = copies.front();
            const std::size_t i = static_cast<std::size_t>(first.z) * terrain.samples + first.x;
            const float base = first.tile->tile.base[i], before = first.tile->tile.sculpt.at(first.x, first.z);
            float smooth = 0;
            if (stroke.brush == Brush::Smooth) {
                double sum = 0;
                for (int dz = -1; dz <= 1; ++dz)
                    for (int dx = -1; dx <= 1; ++dx) {
                        const auto nx = static_cast<std::uint32_t>(std::clamp(static_cast<std::int64_t>(x) + dx, std::int64_t{0}, static_cast<std::int64_t>(last_x)));
                        const auto nz = static_cast<std::uint32_t>(std::clamp(static_cast<std::int64_t>(z) + dz, std::int64_t{0}, static_cast<std::int64_t>(last_z)));
                        if (!reader.copies(nx, nz, neighbours, error)) return false;
                        const Copy& n = neighbours.front();
                        sum += static_cast<double>(n.tile->tile.heights[static_cast<std::size_t>(n.z) * terrain.samples + n.x]);
                    }
                smooth = static_cast<float>(sum / 9.0);
            }
            const float after = detail::brush_delta_with_weight(stroke, x, z, spacing, weight, base, before, smooth);
            if (!store_sample(reader, copies, x, z, base, after, edit, error)) return false;
        }
    }
    if (!touched) { error = "stroke touches no global samples"; return false; }
    finish_edit(reader, edit);
    out = std::move(edit);
    return true;
}

bool check_region(const scene::WorldTerrain& terrain, const scene::WorldGrid& grid, const Region& r, std::string& error) {
    if (!terrain.set) { error = "the world has no terrain block"; return false; }
    if (!terrain.valid(error) || !grid.valid(error) || !check_region_size(r, error)) return false;
    const std::uint64_t q = terrain.samples - 1;
    if (static_cast<std::uint64_t>(r.x) + r.width > grid.count_x * q + 1 ||
        static_cast<std::uint64_t>(r.z) + r.depth > grid.count_z * q + 1) {
        error = "region origin and size exceed the world sample grid";
        return false;
    }
    return true;
}

bool read_region(std::string_view directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid,
                 const Region& region, Stamp& out, std::string& error, const platform::ResolvedRoot* root) {
    JAGE_PROFILE_ZONE("terrain.read_region", "terrain");
    out = Stamp{};
    error.clear();
    if (!check_region(terrain, grid, region, error)) return false;
    Stamp patch{region.x, region.z, region.width, region.depth, {}};
    patch.heights.reserve(static_cast<std::size_t>(region.width) * region.depth);
    Reader reader{{}, terrain, grid, root, {}};
    if (!platform::checked_child(root, directory, "chunks", reader.chunks, error)) return false;
    std::vector<Copy> copies;
    for (std::uint32_t z = 0; z < region.depth; ++z)
        for (std::uint32_t x = 0; x < region.width; ++x) {
            if (!reader.copies(region.x + x, region.z + z, copies, error)) return false;
            const Copy& first = copies.front();
            patch.heights.push_back(first.tile->tile.heights[static_cast<std::size_t>(first.z) * terrain.samples + first.x]);
        }
    out = std::move(patch);
    return true;
}

bool prepare_patch(std::string_view directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid,
                   const Stamp& patch, StampBlend blend, float strength, StrokeEdit& out, std::string& error, const platform::ResolvedRoot* root) {
    JAGE_PROFILE_ZONE("terrain.patch", "terrain");
    out = StrokeEdit{};
    error.clear();
    if (!check_region(terrain, grid, {patch.x, patch.z, patch.width, patch.depth}, error)) return false;
    if (patch.heights.size() != static_cast<std::size_t>(patch.width) * patch.depth) { error = "patch size must equal width * depth"; return false; }
    if (blend > StampBlend::Max || !std::isfinite(strength) || strength < 0 || strength > 1) { error = "invalid stamp blend or strength outside [0, 1]"; return false; }
    Reader reader{{}, terrain, grid, root, {}};
    if (!platform::checked_child(root, directory, "chunks", reader.chunks, error)) return false;
    StrokeEdit edit;
    edit.samples = terrain.samples;
    std::vector<Copy> copies;
    for (std::uint32_t z = 0; z < patch.depth; ++z)
        for (std::uint32_t x = 0; x < patch.width; ++x) {
            const float target = patch.heights[static_cast<std::size_t>(z) * patch.width + x];
            if (!std::isfinite(target) || target == FLT_MAX) { error = "patch heights must be finite metres"; return false; }
            if (!reader.copies(patch.x + x, patch.z + z, copies, error)) return false;
            const Copy& first = copies.front();
            const float base = first.tile->tile.base[static_cast<std::size_t>(first.z) * terrain.samples + first.x];
            const float delta = first.tile->tile.sculpt.at(first.x, first.z);
            const float after = stamp_delta(base, delta, target, blend, strength);
            if (!store_sample(reader, copies, patch.x + x, patch.z + z, base, after, edit, error)) return false;
        }
    finish_edit(reader, edit);
    out = std::move(edit);
    return true;
}

bool FileWrites::prepare(const StrokeEdit& edit, bool after, std::string& error, const platform::ResolvedRoot* root) {
    JAGE_PROFILE_ZONE("terrain.prepare_write", "terrain");
    error.clear();
    hide();
    files_.clear();
    std::vector<File> files;
    for (const TileDiff& diff : edit.tiles) {
        if (diff.layer != EditLayer::Sculpt) {
            File file;
            const bool paint = diff.layer == EditLayer::Paint, blend = diff.layer == EditLayer::Blend;
            if (!platform::checked_child(root, diff.directory, paint ? scene::kPaintFile : blend ? scene::kBlendFile : scene::kHolesFile, file.path, error)) return false;
            std::vector<std::uint8_t> before_bytes;
            const TileRead state = read_tile_file_state(file.path, before_bytes);
            if (state == TileRead::Error) { error = "cannot read " + file.path; return false; }
            file.had_file = state == TileRead::Present;
            if (file.had_file != (after ? diff.had_file : diff.has_file) || core::sha256(before_bytes) != (after ? diff.before_hash : diff.after_hash)) {
                error = file.path + ": changed outside this undo step"; return false;
            }
            const std::uint32_t q = edit.samples - 1;
            std::vector<std::uint16_t> values(static_cast<std::size_t>(q) * q, 0);
            std::vector<std::uint8_t> cut;
            if (file.had_file) {
                std::span<const std::uint8_t> indices;
                std::uint32_t count = 0;
                if (paint) {
                    if (!scene::check_paint(before_bytes, q, 255, indices, error)) return false;
                    values.assign(indices.begin(), indices.end());
                } else if (blend) {
                    if (!scene::check_blend(before_bytes, q, 255, values, error)) return false;
                } else if (!scene::check_holes(before_bytes, q, cut, count, error)) return false;
                else values.assign(cut.begin(), cut.end());
            }
            for (const QuadDiff& quad : diff.quads) {
                if (quad.index >= values.size() || values[quad.index] != (after ? quad.before : quad.after)) { error = file.path + ": invalid quad diff"; return false; }
                values[quad.index] = after ? quad.after : quad.before;
            }
            file.has_file = after ? diff.has_file : diff.had_file;
            std::vector<std::uint8_t> after_bytes;
            std::vector<std::uint8_t> narrow(blend ? 0 : values.size());
            std::transform(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(narrow.size()), narrow.begin(), [](std::uint16_t v) { return static_cast<std::uint8_t>(v); });
            if (file.has_file) after_bytes = blend ? detail::quad_bytes(diff.layer, q, values) : detail::quad_bytes(diff.layer, q, narrow);
            if (core::sha256(after_bytes) != (after ? diff.after_hash : diff.before_hash)) { error = file.path + ": invalid quad region diff"; return false; }
            file.before = std::make_shared<const std::vector<std::uint8_t>>(std::move(before_bytes));
            file.after = std::make_shared<const std::vector<std::uint8_t>>(std::move(after_bytes));
            files.push_back(std::move(file));
            continue;
        }
        Sculpt sculpt;
        if (!read_sculpt(diff.directory, edit.samples, sculpt, error, root)) return false;
        File file;
        if (!platform::checked_child(root, diff.directory, kSculptFile, file.path, error)) return false;
        std::vector<std::uint8_t> canonical_before = sculpt_bytes(sculpt);
        if (core::sha256(canonical_before) != (after ? diff.before_hash : diff.after_hash)) { error = file.path + ": changed outside this undo step"; return false; }
        std::vector<std::uint8_t> raw_before;
        const TileRead raw_state = read_tile_file_state(file.path, raw_before);
        if (raw_state == TileRead::Error) { error = "cannot read " + file.path; return false; }
        for (const BlockDiff& block : diff.blocks) {
            if (after ? block.has_after : block.had_before) sculpt.blocks[block.index] = after ? block.after : block.before;
            else sculpt.blocks.erase(block.index);
        }
        std::vector<std::uint8_t> after_bytes = sculpt_bytes(sculpt);
        file.had_file = raw_state == TileRead::Present;
        file.has_file = !after_bytes.empty();
        if (core::sha256(after_bytes) != (after ? diff.after_hash : diff.before_hash)) { error = file.path + ": invalid sculpt region diff"; return false; }
        file.before = std::make_shared<const std::vector<std::uint8_t>>(std::move(raw_before));
        file.after = std::make_shared<const std::vector<std::uint8_t>>(std::move(after_bytes));
        files.push_back(std::move(file));
    }
    for (const FileDiff& diff : edit.files) {
        File file;
        if (!platform::checked_child(root, platform::parent_path(diff.path), platform::file_name(diff.path), file.path, error)) return false;
        std::vector<std::uint8_t> before_bytes;
        file.had_file = platform::exists(file.path);
        if (file.had_file && !platform::read_file(file.path, before_bytes)) { error = "cannot read " + file.path; return false; }
        if (file.had_file != (after ? diff.had_file : diff.has_file) || before_bytes != (after ? diff.before : diff.after)) {
            error = file.path + ": changed outside this undo step"; return false;
        }
        file.has_file = after ? diff.has_file : diff.had_file;
        file.before = std::make_shared<const std::vector<std::uint8_t>>(std::move(before_bytes));
        file.after = std::make_shared<const std::vector<std::uint8_t>>(after ? diff.after : diff.before);
        files.push_back(std::move(file));
    }
    files_ = std::move(files);
    return true;
}

bool FileWrites::commit(std::string& error, bool overwrite, std::vector<std::string>* changed_outside) {
    JAGE_PROFILE_ZONE("terrain.write_edit", "terrain");
    error.clear();
    if (changed_outside != nullptr) changed_outside->clear();
    std::vector<File>& files = files_;
    if (!overwrite) {
        std::vector<std::string> changed;
        for (const File& file : files) {
            const bool disk_has = platform::exists(file.path);
            std::vector<std::uint8_t> disk_bytes;
            if (disk_has && !platform::read_file(file.path, disk_bytes)) { error = "cannot read " + file.path; return false; }
            const bool same = disk_has == file.had_file && (!disk_has || (file.before != nullptr && disk_bytes == *file.before));
            if (!same) changed.push_back(file.path);
        }
        if (!changed.empty()) {
            if (changed_outside != nullptr) *changed_outside = changed;
            error = changed.front() + (changed.size() > 1 ? " and " + std::to_string(changed.size() - 1) + " more" : "") + ": changed outside";
            return false;
        }
    }
    // an object's file may be the first of its chunk, and the last: its folders come and go with it
    const auto cleanup = [&](bool done) {
        for (File& f : files) {
            if (!f.staged.empty()) (void)platform::remove_file(std::exchange(f.staged, {}));
            if (done ? f.has_file : f.had_file) continue;
            std::string_view folder = platform::parent_path(f.path);
            for (int level = 0; level < 2 && platform::remove_empty_directory(folder); ++level) folder = platform::parent_path(folder);
        }
    };
    for (File& file : files) {
        if (!file.has_file) continue;
        if (const std::string folder(platform::parent_path(file.path)); !platform::exists(folder) && !platform::create_directories(folder)) { error = "cannot create " + folder; cleanup(false); return false; }
        file.staged = platform::temp_sibling(file.path);
        if (file.after == nullptr || !platform::write_file(file.staged, *file.after)) { error = "cannot stage " + file.path; cleanup(false); return false; }
    }
    for (std::size_t i = 0; i < files.size(); ++i) {
        const File& file = files[i];
        const bool ok = !file.has_file ? (!platform::exists(file.path) || platform::remove_file(file.path)) : platform::replace_file(file.staged, file.path);
        if (ok) continue;
        error = "cannot replace " + file.path;
        for (std::size_t j = 0; j < i; ++j)
            if (!replace(files[j].path, files[j].before, files[j].had_file)) error += "; cannot restore " + files[j].path;
        cleanup(false);
        return false;
    }
    cleanup(true);
    return true;
}

bool write_edit(const StrokeEdit& edit, bool after, std::string& error, const platform::ResolvedRoot* root) {
    FileWrites writes;
    return writes.prepare(edit, after, error, root) && writes.commit(error);
}

}  // namespace jage::terrain
