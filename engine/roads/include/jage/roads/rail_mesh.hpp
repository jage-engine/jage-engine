#pragma once
#include <functional>
#include "jage/roads/railway.hpp"
#include "jage/roads/street.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads {

enum class RailMaterial : std::uint8_t { ballast, metal, concrete, paint, glass, timber, road, iron, count };
enum class RailLevel : std::uint8_t { full, strip, ribbon };

struct RailCell {
    int x, z;
    friend auto operator<=>(const RailCell&, const RailCell&) = default;
};

struct RailSleeper {
    RailFrame frame;
    double width;
    bool wooden = false;
};

struct RailChunk {
    RailLevel level{};
    RailPoint origin;
    std::array<StreetBatch,static_cast<std::size_t>(RailMaterial::count)> batches;
    std::vector<RailSleeper> sleepers;
    std::vector<std::size_t> switches, gates;
    [[nodiscard]] std::size_t draws() const noexcept;
    [[nodiscard]] std::size_t triangles() const noexcept;
};

using RailMeshes = std::map<RailCell,RailChunk>;

struct RailIndex {
    std::map<RailCell,std::vector<std::pair<std::size_t,double>>> sections;
    explicit RailIndex(const Railway& railway);
};

struct RailView {
    RailPoint eye;
    double full = 120, strip = 600, far = 5000;
    std::optional<RailCell> only;
    std::function<bool(RailCell,RailLevel)> retain;
    std::vector<double> blades, closures;
    const RailIndex* index = nullptr;
    std::size_t* visits = nullptr;
};

struct RailSignal {
    std::size_t crossing;
    RailFrame pivot;
    double angle;
    bool red;
};

// Build one cell or the visible set on a worker. Sleeper transforms share one mesh.
bool rail_meshes(const Railway& r, const RailView& view, RailMeshes& out, Problems& problems);
[[nodiscard]] StreetBatch rail_sleeper(bool wooden = false);
[[nodiscard]] std::array<RailSignal,2> rail_signals(const Railway& r, std::size_t crossing, double closure);
[[nodiscard]] std::array<RailChunk,4> rail_car_parts(const RailTrack& track);
void rail_train_mesh(const Railway& r, const RailRoute& route, double travel, RailChunk& out);
void rail_car_mesh(const Railway& r, const RailRoute& route, std::size_t car, double travel, RailChunk& out);
void move_blades(Railway& r, double seconds) noexcept;

}  // namespace jage::roads
JAGE_FP_STRICT_END
