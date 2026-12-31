#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"

namespace jage::core {

struct FrameRequest {
    std::string scene;
    std::uint32_t meshes = 0, materials = 0, textures = 0;
    std::atomic<bool> known{false};
};

struct FrameWork {
    struct Draw {
        std::uint64_t binds = 0, uploads = 0, cull = 0;
    };
    Draw inline_draw;
    std::shared_ptr<Draw> draw;
    std::uint64_t loads = 0, binds = 0, pipelines = 0;
    Nanoseconds gpu = 0, present = 0;
    std::vector<std::shared_ptr<FrameRequest>> requests;
};

// One recorder on the stepping thread. Only the longest twenty frames retain request details.
class LongFrames {
public:
    LongFrames();
    ~LongFrames();
    LongFrames(const LongFrames&) = delete;
    LongFrames& operator=(const LongFrames&) = delete;
    void begin(std::uint64_t frame);
    void end(Nanoseconds wall);
    [[nodiscard]] json::Value report() const;
    [[nodiscard]] static FrameWork* current() noexcept;
    [[nodiscard]] static bool recording() noexcept;
    [[nodiscard]] static std::shared_ptr<FrameRequest> request(std::string_view scene);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace jage::core
