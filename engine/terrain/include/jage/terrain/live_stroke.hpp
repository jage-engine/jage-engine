#pragma once
#include <functional>
#include <memory>

#include "jage/terrain/edit.hpp"

JAGE_FP_STRICT_BEGIN

// A stroke of many dabs held in memory (manual 42, "Strokes of many dabs"): a drag of the editor's brush and the path of a terrain.* command.
namespace jage::terrain {

// Global samples, both ends included; empty while x0 > x1.
struct GlobalRect {
    std::uint32_t x0 = 1, z0 = 1, x1 = 0, z1 = 0;
    [[nodiscard]] bool empty() const noexcept { return x0 > x1 || z0 > z1; }
    void grow(std::uint32_t x, std::uint32_t z) noexcept;
    void grow(const GlobalRect& r) noexcept;
};

class LiveStroke {
public:
    LiveStroke(std::string_view world_directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid, std::shared_ptr<const platform::ResolvedRoot> root);
    ~LiveStroke();
    LiveStroke(const LiveStroke&) = delete;
    LiveStroke& operator=(const LiveStroke&) = delete;

    // One dab over the heights the dabs before it left; false changes nothing. A dab beyond the world's grid is refused with `error`.
    [[nodiscard]] bool add(const Stroke& dab, std::string& error);
    // Back to the heights on disk; the samples that changed are dirty.
    void reset() noexcept;
    // The samples changed since the last call.
    [[nodiscard]] GlobalRect take_dirty() noexcept;
    [[nodiscard]] const GlobalRect& touched() const noexcept;  // every sample a dab changed since the start
    // The height at a global sample, base plus sculpt as it stands; reads its tile on first use.
    [[nodiscard]] bool height(std::uint32_t x, std::uint32_t z, float& out, std::string& error);
    // The stroke as one edit against the files; write_edit applies it.
    [[nodiscard]] bool finish(StrokeEdit& out, std::string& error);

    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

// The grid's last sample on each axis.
[[nodiscard]] inline std::uint32_t last_sample_x(const scene::WorldTerrain& t, const scene::WorldGrid& g) noexcept { return g.count_x * (t.samples - 1); }
[[nodiscard]] inline std::uint32_t last_sample_z(const scene::WorldTerrain& t, const scene::WorldGrid& g) noexcept { return g.count_z * (t.samples - 1); }

}  // namespace jage::terrain

JAGE_FP_STRICT_END
