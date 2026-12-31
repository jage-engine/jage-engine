#pragma once
#include <array>
#include <cstdint>
#include <set>

#include "jage/core/bench.hpp"
#include "jage/ecs/ecs.hpp"

namespace jage::renderer { class Renderer; }

namespace jage::player::detail {

class Ride {
public:
    static constexpr const char* kBinding = "streamed";
    static constexpr unsigned kSections = 20, kStanding = 14'500;
    void start(ecs::World& world);
    void step(ecs::World& world, std::uint64_t frame, std::uint32_t warmup);
    void observe_probes(ecs::World& world, const renderer::Renderer& view);
    void finish(core::BenchSession& session) const;
    [[nodiscard]] bool failed() const { return failed_; }

private:
    ecs::Entity camera_;
    std::array<std::uint32_t, kSections> scenes_{};
    std::array<bool, kSections> seen_{};
    std::set<std::uint64_t> bound_, captured_;
    unsigned next_ = 0, gone_ = 0, loaded_ = 0;
    bool failed_ = false;
};

}  // namespace jage::player::detail
