#pragma once
// The sky-view table on the GPU (manual 38, "The sky-view table on the GPU"): the CPU's atmosphere tables uploaded once per atmosphere,
// the view and the air's light per opacity computed by sky_tables.slang ahead of the frame; the weather's sky and the authored one use it.

#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/weather/weather.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace jage::renderer {

// the pass's compile request: the census compiles it ahead of play
[[nodiscard]] shaders::CompileRequest sky_table_request(rhi::Device& dev);
// Builds the sky-table compute pipeline during census so replay_pipelines creates it at load.
bool census_sky_tables(rhi::Device& dev);

class GpuSkyTables {
public:
    // the textures' names start with the prefix; internal ones take their ids from their names (the renderer's own sky)
    explicit GpuSkyTables(Renderer& r, std::string_view prefix = "weather", bool internal = false);
    ~GpuSkyTables();
    GpuSkyTables(const GpuSkyTables&) = delete;
    GpuSkyTables& operator=(const GpuSkyTables&) = delete;
    // The device writes RGBA32F storage textures and the pass compiled; tried once, false keeps the CPU table
    [[nodiscard]] bool available();
    void make();  // the pass and its targets now, on the thread that starts the renderer
    [[nodiscard]] std::uint64_t view() const noexcept { return view_; }
    [[nodiscard]] std::uint64_t air() const noexcept { return air_; }
    // the view under the last build's ambient illuminances, 0 when it asked for none
    [[nodiscard]] std::uint64_t ambient() const noexcept { return last_.ambient ? ambient_ : 0; }
    struct Request {
        std::shared_ptr<const weather::AtmosphereTables> tables;
        weather::SkyViewFrame frame;
        float first_illuminance = 0, second_illuminance = 0, airglow = 0, scale = 1;
        weather::CloudShade shade;
        // a second view for the ground's light (manual 38, "The moon apart from its light"): its own frame and illuminances
        bool ambient = false;
        weather::SkyViewFrame ambient_frame;
        float ambient_first = 0, ambient_second = 0;
    };
    // Records the pass into a graph of its own and submits it ahead of the frame's bake and cameras
    bool build(const Request& request);
    [[nodiscard]] const Request& last() const noexcept { return last_; }  // the last build's inputs
    [[nodiscard]] double gpu_ms() const noexcept { return gpu_ms_; }   // the last build that has resolved, GPU time
    [[nodiscard]] bool read(std::vector<float>& rgb, bool air = false);  // the view (or its air) in display units, rgb, as the last build left it

private:
    bool upload(const weather::AtmosphereTables& t);
    Renderer& renderer_;
    std::string prefix_;
    std::string pass_name_, view_name_, air_name_, input_name_, pipeline_name_;  // the graph's and the device's names, from the prefix
    std::string ambient_pass_name_, ambient_name_, ambient_air_name_;
    bool internal_ = false;
    bool tried_ = false, ok_ = false;
    struct Compiled;
    std::unique_ptr<Compiled> shader_;
    std::uint64_t view_ = 0, air_ = 0;
    std::uint64_t ambient_ = 0, ambient_air_ = 0;  // made by the first build that asks for them
    std::uint64_t transmittance_ = 0, multiple_ = 0, ground_ = 0, params_ = 0;
    const weather::AtmosphereTables* uploaded_ = nullptr;
    std::shared_ptr<const weather::AtmosphereTables> held_;
    std::unique_ptr<rendergraph::Graph> graph_;
    double gpu_ms_ = 0;
    Request last_;
    rhi::OffFrameBuild build_;
};

}  // namespace jage::renderer
