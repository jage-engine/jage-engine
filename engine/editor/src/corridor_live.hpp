#pragma once
#include <memory>
#include <string>
#include <vector>

#include "jage/jobs/jobs.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/spline/terrain.hpp"
#include "jage/terrain/live_stroke.hpp"
#include "corridor_plants.hpp"
#include "terrain_tool.hpp"

// The ground of a corridor while its spline is dragged (manual 14, "Spline tool"): built on a job, shown when it is done, the newest step first.
namespace jage::vegetation { class VegetationRenderer; }
namespace jage::editor {

struct CorridorStep {
    std::string directory;
    scene::WorldTerrain block;
    scene::WorldGrid grid;
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::shared_ptr<const spline::CorridorGround> ground;  // as the drag began
    std::vector<std::unique_ptr<spline::Curve>> curves;    // of the runs
    std::vector<spline::CorridorRun> runs;
    bool plants = false;                                   // the world has a vegetation table
    terrain::GlobalRect rect;                              // where the corridor was before the drag and is now
};
struct CorridorLiveStats { std::uint64_t asked = 0, shown = 0; double build_ms = 0, show_ms = 0; };  // the longest build on the job and the longest swap on the frame

class CorridorLive {
public:
    CorridorLive() = default;
    ~CorridorLive();
    CorridorLive(const CorridorLive&) = delete;
    CorridorLive& operator=(const CorridorLive&) = delete;

    void ask(CorridorStep step);  // takes the place of a step that has not begun
    void frame(TerrainGround& ground, vegetation::VegetationRenderer* plants, std::string& error);
    [[nodiscard]] bool busy() const noexcept { return job_ != nullptr || next_ != nullptr; }
    [[nodiscard]] terrain::GlobalRect end();  // the drag is over: what it showed, for the files' ground to come back over
    [[nodiscard]] const CorridorLiveStats& stats() const noexcept { return stats_; }
    [[nodiscard]] bool showed_quads() const noexcept { return showed_quads_; }    // since the drag began
    [[nodiscard]] bool showed_plants() const noexcept { return showed_plants_; }

private:
    struct Job {
        CorridorStep step;
        terrain::GlobalRect rect;
        terrain::Stamp heights;
        spline::CorridorPaint paint;
        PlantCells plants;  // no chunks: none to show
        std::string error;
        bool ok = false, dropped = false;
        double ms = 0;
        jobs::Counter done;
    };
    std::unique_ptr<CorridorStep> next_;
    std::unique_ptr<Job> job_;
    terrain::GlobalRect shown_;  // of the last step shown: a step that lies elsewhere takes it back
    bool any_shown_ = false, showed_quads_ = false, showed_plants_ = false;
    CorridorLiveStats stats_;
};

}  // namespace jage::editor
