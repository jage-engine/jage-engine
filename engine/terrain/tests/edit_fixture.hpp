#pragma once
#include <cstring>

#include "jage/platform/file.hpp"
#include "jage/terrain/edit.hpp"
#include "jage/test/test.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace terrain_test {
namespace p = jage::platform;
namespace sc = jage::scene;
namespace tr = jage::terrain;

struct World {
    jage::test::TempDir temp;
    std::string folder, directory;
    sc::Project project;
    sc::WorldGrid grid;
    sc::WorldTerrain terrain;
    explicit World(std::string_view tag, std::uint32_t samples = 9, std::uint32_t count = 2, bool painted = true) : temp(tag), folder(temp.path()) {
        std::string error;
        JAGE_CHECK(sc::Project::create(folder, "terrain", error));
        JAGE_CHECK(project.open(folder, error));
        JAGE_CHECK(project.add_document("world", "world"));
        JAGE_CHECK(project.save(error));
        JAGE_CHECK(project.scene_path("world", "", directory, error));
        grid.cell = 64;
        grid.origin_x = -128; grid.origin_z = 256;
        grid.count_x = grid.count_z = count;
        terrain.set = true; terrain.samples = samples; terrain.quantum = 0.125;
        if (painted) terrain.layers = {"grass", "rock"};
        sc::Document doc;
        doc.set_kind(sc::DocumentKind::World); doc.set_name("world"); doc.set_grid(grid); doc.set_terrain(terrain);
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.save(directory, issues, false));
        for (std::uint32_t z = 0; z < grid.count_z; ++z)
            for (std::uint32_t x = 0; x < grid.count_x; ++x) {
                const std::string dir = tile(x, z);
                sc::Document chunk;
                chunk.set_kind(sc::DocumentKind::Chunk); chunk.set_name(grid.key_of(x, z));
                JAGE_CHECK(chunk.save(dir, issues, false));
                sc::HeightsHead h;
                h.samples = samples; h.spacing = 64.0f / static_cast<float>(samples - 1);
                h.corner[0] = grid.origin_x + x * grid.cell; h.corner[2] = grid.origin_z + z * grid.cell;
                h.stable = (std::uint64_t{1} << 40) + z * grid.count_x + x;
                JAGE_CHECK(p::write_file(p::join(dir, sc::kTerrainFile), sc::heights_bytes(h, std::vector<float>(static_cast<std::size_t>(samples) * samples, 10.0f))));
                if (!painted) continue;
                const std::size_t quads = static_cast<std::size_t>(samples - 1) * (samples - 1);
                JAGE_CHECK(p::write_file(p::join(dir, sc::kPaintFile), sc::paint_bytes(samples - 1, std::vector<std::uint8_t>(quads, 1))));
                std::vector<std::uint8_t> holes(quads, 0); holes[quads / 2] = 1;
                JAGE_CHECK(p::write_file(p::join(dir, sc::kHolesFile), sc::holes_bytes(samples - 1, holes)));
            }
    }
    std::string tile(std::uint32_t x, std::uint32_t z) const { return p::join(p::join(directory, "chunks"), grid.key_of(x, z)); }
    tr::EditTile read(std::uint32_t x, std::uint32_t z) const {
        tr::EditTile out;
        std::string error;
        JAGE_CHECK(tr::read_edit_tile(tile(x, z), terrain, grid, x, z, out, error));
        return out;
    }
    jage::core::Sha256 hash() const { return sc::directory_digest(directory); }
    tr::StrokeEdit apply(const tr::Stroke& stroke) const {
        tr::StrokeEdit edit;
        std::string error;
        const bool prepared = tr::prepare_stroke(directory, terrain, grid, stroke, edit, error);
        JAGE_CHECK(prepared);
        if (prepared) JAGE_CHECK(tr::write_edit(edit, true, error));
        return edit;
    }
    void base(std::uint32_t gx, std::uint32_t gz, float value) const {
        const std::uint32_t q = terrain.samples - 1;
        for (std::uint32_t z = 0; z < grid.count_z; ++z)
            for (std::uint32_t x = 0; x < grid.count_x; ++x) {
                if (gx < x * q || gx > (x + 1) * q || gz < z * q || gz > (z + 1) * q) continue;
                const std::string path = p::join(tile(x, z), sc::kTerrainFile);
                std::vector<std::uint8_t> bytes;
                JAGE_CHECK(p::read_file(path, bytes));
                const std::size_t at = sizeof(sc::HeightsHead) + (static_cast<std::size_t>(gz - z * q) * terrain.samples + gx - x * q) * sizeof(float);
                if (at + sizeof(float) <= bytes.size()) std::memcpy(bytes.data() + at, &value, sizeof value);
                JAGE_CHECK(p::write_file(path, bytes));
            }
    }
};
}

JAGE_FP_STRICT_END
