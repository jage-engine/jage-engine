#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/scene/project.hpp"
#include "jage/streaming/far_terrain.hpp"
#include "jage/weather/cloud_ground.hpp"

JAGE_FP_STRICT_BEGIN

// The land under a streamed world's clouds, from its far terrain: a client, a server and the editor have it whole before the first
// chunk is loaded (manual 38).
namespace jage::ecs { class World; }

namespace jage::streaming {

// A world's ground at every far sample inside its grid, rows along +z.
struct LandHeights {
    double x = 0, z = 0, step = 0, base = 0, quantum = 0;
    std::uint32_t width = 0, depth = 0;
    std::vector<std::uint16_t> codes;
    using Code = std::function<bool(std::uint32_t x, std::uint32_t z, std::uint16_t& code)>;  // of a tile sample of the world; false: not known
    // The samples on the world's tile samples (x0, z0) to (x1, z1), both included, take `code` of theirs; false when none changed.
    bool update(std::uint32_t x0, std::uint32_t z0, std::uint32_t x1, std::uint32_t z1, const Code& code);
};
[[nodiscard]] LandHeights land_heights(const FarTerrain& far, const scene::WorldGrid& grid);
[[nodiscard]] std::shared_ptr<const weather::CloudGround> cloud_ground_of(const LandHeights& land);
// Any thread: null for bytes that hold no far terrain, `error` says why.
[[nodiscard]] std::shared_ptr<const weather::CloudGround> read_cloud_ground(std::span<const std::uint8_t> far_bytes, const scene::WorldGrid& grid, std::string& error);

// A project's world: its derived far terrain, or what a pack would bake where there is none. Null with an empty `error` for a world without terrain.
[[nodiscard]] std::shared_ptr<const weather::CloudGround> project_cloud_ground(const scene::Project& project, std::string_view world, std::string& error);

// The land of a world whose terrain is edited: a job builds it again after an edit, the frame thread hands it to the world.
class LiveCloudGround {
public:
    void start(LandHeights land);
    void edit(std::uint32_t x0, std::uint32_t z0, std::uint32_t x1, std::uint32_t z1, const LandHeights::Code& code);
    void frame(ecs::World& world);       // once a frame; waits for nothing
    [[nodiscard]] bool closed() const;   // no job runs
    [[nodiscard]] bool settled() const { return !due_ && closed(); }

private:
    struct Build;
    LandHeights land_;
    std::shared_ptr<Build> build_;
    bool due_ = false;
};

}  // namespace jage::streaming

JAGE_FP_STRICT_END
