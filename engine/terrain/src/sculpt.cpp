#include "jage/terrain/edit.hpp"
#include "jage/terrain/files_behind.hpp"

#include <algorithm>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstring>

#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"

namespace jage::terrain {
namespace {
constexpr std::size_t kHead = 24, kRecord = 8 + sizeof(SculptBlock);
constexpr char kMagic[] = "JAGESCPT";
std::uint32_t side(std::uint32_t samples) { return (samples + kSculptSide - 1) / kSculptSide; }
void put(std::vector<std::uint8_t>& bytes, std::uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) bytes.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
std::uint32_t get(std::span<const std::uint8_t> bytes, std::size_t at) {
    std::uint32_t v = 0;
    for (unsigned i = 0; i < 4; ++i) v |= std::uint32_t{bytes[at + i]} << (8 * i);
    return v;
}
bool nonzero(const SculptBlock& b) { return std::any_of(b.begin(), b.end(), [](float v) { return v != 0; }); }

}

float Sculpt::at(std::uint32_t x, std::uint32_t z) const {
    const auto it = blocks.find((z / kSculptSide) * side(samples) + x / kSculptSide);
    return it == blocks.end() ? 0.0f : it->second[(z % kSculptSide) * kSculptSide + x % kSculptSide];
}
void Sculpt::set(std::uint32_t x, std::uint32_t z, float delta) {
    const std::uint32_t index = (z / kSculptSide) * side(samples) + x / kSculptSide;
    if (delta == 0 && !blocks.contains(index)) return;
    blocks[index][(z % kSculptSide) * kSculptSide + x % kSculptSide] = delta == 0 ? 0.0f : delta;
}
void Sculpt::prune() { std::erase_if(blocks, [](const auto& kv) { return !nonzero(kv.second); }); }

std::vector<std::uint8_t> sculpt_bytes(const Sculpt& sculpt) {
    if (sculpt.blocks.empty()) return {};
    std::vector<std::uint8_t> bytes;
    bytes.reserve(kHead + sculpt.blocks.size() * kRecord);
    bytes.insert(bytes.end(), kMagic, kMagic + 8);
    put(bytes, 1); put(bytes, sculpt.samples); put(bytes, kSculptSide); put(bytes, static_cast<std::uint32_t>(sculpt.blocks.size()));
    for (const auto& [index, block] : sculpt.blocks) {
        put(bytes, index % side(sculpt.samples)); put(bytes, index / side(sculpt.samples));
        for (const float v : block) put(bytes, std::bit_cast<std::uint32_t>(v));
    }
    return bytes;
}

bool check_sculpt(std::span<const std::uint8_t> bytes, std::uint32_t samples, Sculpt& out, std::string& error) {
    out = Sculpt{};
    out.samples = samples;
    if (samples < scene::kMinHeightSamples || samples > scene::kMaxHeightSamples) { error = "invalid sculpt sample count"; return false; }
    if (bytes.size() < kHead || std::memcmp(bytes.data(), kMagic, 8) != 0) { error = "expected a 24-byte JAGESCPT head"; return false; }
    if (get(bytes, 8) != 1 || get(bytes, 12) != samples || get(bytes, 16) != kSculptSide) { error = "sculpt version, sample count or block side differs"; return false; }
    const std::uint32_t n = get(bytes, 20), bside = side(samples);
    if (n == 0 || n > bside * bside || bytes.size() != kHead + static_cast<std::size_t>(n) * kRecord) { error = "invalid sculpt block count or length"; return false; }
    std::uint32_t previous = 0;
    for (std::uint32_t b = 0; b < n; ++b) {
        const std::size_t offset = kHead + static_cast<std::size_t>(b) * kRecord;
        const std::uint32_t bx = get(bytes, offset), bz = get(bytes, offset + 4), index = bz * bside + bx;
        if (bx >= bside || bz >= bside || (b != 0 && index <= previous)) { error = "sculpt blocks must be in range and strictly row ordered"; return false; }
        previous = index;
        SculptBlock block{};
        for (std::uint32_t i = 0; i < block.size(); ++i) {
            const std::uint32_t bits = get(bytes, offset + 8 + static_cast<std::size_t>(i) * 4);
            const float v = std::bit_cast<float>(bits);
            if (!std::isfinite(v) || v == FLT_MAX || (v == 0 && bits != 0)) { error = "sculpt delta must be finite, with positive zero and without FLT_MAX"; return false; }
            if ((bx * kSculptSide + i % kSculptSide >= samples || bz * kSculptSide + i / kSculptSide >= samples) && bits != 0) { error = "sculpt padding must be zero"; return false; }
            block[i] = v;
        }
        if (!nonzero(block)) { error = "an empty sculpt block must be absent"; return false; }
        out.blocks.emplace(index, block);
    }
    return true;
}

namespace {
enum class Found { Absent, There, Unreadable };
// A file that an undo on another thread removes between the look and the read is absent.
Found read_present(const std::string& path, std::vector<std::uint8_t>& bytes, std::string& error) {
    const TileRead state = read_tile_file_state(path, bytes);
    if (state == TileRead::Present) return Found::There;
    if (state == TileRead::Absent) return Found::Absent;
    error = "cannot read " + path;
    return Found::Unreadable;
}
}  // namespace

bool read_sculpt(std::string_view directory, std::uint32_t samples, Sculpt& out, std::string& error, const platform::ResolvedRoot* root) {
    out = Sculpt{};
    out.samples = samples;
    std::string path;
    if (!platform::checked_child(root, directory, kSculptFile, path, error)) return false;
    std::vector<std::uint8_t> bytes;
    if (const Found f = read_present(path, bytes, error); f != Found::There) return f == Found::Absent;
    if (!check_sculpt(bytes, samples, out, error)) { error = path + ": " + error; return false; }
    return true;
}

bool compose_sculpt(const Sculpt& sculpt, std::span<float> heights, std::string& error) {
    if (heights.size() != static_cast<std::size_t>(sculpt.samples) * sculpt.samples) { error = "height count differs from sculpt samples"; return false; }
    for (const auto& [index, block] : sculpt.blocks) {
        const std::uint32_t bx = index % side(sculpt.samples), bz = index / side(sculpt.samples);
        for (std::uint32_t i = 0; i < block.size(); ++i) {
            const std::uint32_t x = bx * kSculptSide + i % kSculptSide, z = bz * kSculptSide + i / kSculptSide;
            if (x >= sculpt.samples || z >= sculpt.samples || block[i] == 0) continue;
            float& h = heights[static_cast<std::size_t>(z) * sculpt.samples + x];
            h += block[i];
            if (!std::isfinite(h) || h == FLT_MAX) { error = "base plus sculpt is not a finite terrain height"; return false; }
        }
    }
    return true;
}

void round_sculpted(const Sculpt& sculpt, const scene::WorldTerrain& bake, std::span<float> heights) noexcept {
    for (const auto& [index, block] : sculpt.blocks) {
        const std::uint32_t bx = index % side(sculpt.samples), bz = index / side(sculpt.samples);
        for (std::uint32_t i = 0; i < block.size(); ++i) {
            const std::uint32_t x = bx * kSculptSide + i % kSculptSide, z = bz * kSculptSide + i / kSculptSide;
            if (x >= sculpt.samples || z >= sculpt.samples || block[i] == 0) continue;
            float& h = heights[static_cast<std::size_t>(z) * sculpt.samples + x];
            h = code_height(bake, height_code(bake, h));
        }
    }
}

bool compose_heights(std::string_view directory, std::uint32_t samples, std::span<float> heights, std::string& error, const platform::ResolvedRoot* root, const scene::WorldTerrain* bake) {
    Sculpt sculpt;
    if (!read_sculpt(directory, samples, sculpt, error, root)) return false;
    if (!compose_sculpt(sculpt, heights, error)) { error = std::string(directory) + ": " + error; return false; }
    if (bake != nullptr) round_sculpted(sculpt, *bake, heights);
    return true;
}

bool read_edit_tile(std::string_view directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid,
                    std::uint32_t x, std::uint32_t z, EditTile& out, std::string& error, const platform::ResolvedRoot* root) {
    out = EditTile{};
    std::vector<std::uint8_t> bytes;
    std::string file, paint, holes, blend;
    if (!platform::checked_child(root, directory, scene::kTerrainFile, file, error) || !platform::checked_child(root, directory, scene::kPaintFile, paint, error) ||
        !platform::checked_child(root, directory, scene::kHolesFile, holes, error) || !platform::checked_child(root, directory, scene::kBlendFile, blend, error)) return false;
    if (!platform::read_file(file, bytes)) { error = "cannot read " + file; return false; }
    if (!scene::check_heights(bytes, out.head, error)) { error = file + ": " + error; return false; }
    const auto& h = out.head;
    if (h.samples != terrain.samples || h.spacing != static_cast<float>(grid.cell) / static_cast<float>(terrain.samples - 1) ||
        h.corner[0] != grid.origin_x + static_cast<double>(x) * grid.cell || h.corner[1] != 0 || h.corner[2] != grid.origin_z + static_cast<double>(z) * grid.cell) {
        error = file + ": sample count, spacing or corner differs from the world grid";
        return false;
    }
    out.base.resize(static_cast<std::size_t>(h.samples) * h.samples);
    std::memcpy(out.base.data(), bytes.data() + sizeof h, out.base.size() * sizeof(float));
    if (!read_sculpt(directory, h.samples, out.sculpt, error, root)) return false;
    out.heights = out.base;
    if (!compose_sculpt(out.sculpt, out.heights, error)) { error = file + ": " + error; return false; }
    const Found painted = read_present(paint, bytes, error);
    if (painted == Found::Unreadable) return false;
    if (painted == Found::There) {
        std::span<const std::uint8_t> indices;
        if (terrain.layers.empty()) { error = paint + ": the world has no layer table"; return false; }
        if (!scene::check_paint(bytes, h.samples - 1, static_cast<std::uint32_t>(terrain.layers.size()), indices, error)) { error = paint + ": " + error; return false; }
        out.paint.assign(indices.begin(), indices.end());
    }
    const Found soft = read_present(blend, bytes, error);
    if (soft == Found::Unreadable) return false;
    if (soft == Found::There && !scene::check_blend(bytes, h.samples - 1, static_cast<std::uint32_t>(terrain.layers.size()), out.blend, error)) { error = blend + ": " + error; return false; }
    const Found cut = read_present(holes, bytes, error);
    if (cut == Found::Unreadable) return false;
    if (cut == Found::There) {
        std::uint32_t count = 0;
        if (!scene::check_holes(bytes, h.samples - 1, out.holes, count, error)) { error = holes + ": " + error; return false; }
    }
    return true;
}

}  // namespace jage::terrain
