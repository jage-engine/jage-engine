#pragma once
#include <cstdint>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/streaming/index.hpp"

namespace jage::player {

// A streamed world's ChunkStandIn entities (manual 41, "Stand-ins"): each draws with its children while its chunk's rows do not, switched
// in the frame the chunk's rows enter or leave. The player and the editor's Scene view run the same one. Frame thread.
class ChunkStandIns {
public:
    void start(renderer::Renderer& renderer, const streaming::WorldIndex& index);
    // The unit's rows draw from this frame (ChunkAssets::sources_drawn); only a chunk's first layer switches its stand-ins.
    void switched(std::uint32_t unit, bool drawn);
    void placed() noexcept { placed_ = true; }  // the world's always-loaded entities were made again
    // After the residency's commit and before the frame extracts. Without a switch or a changed ChunkStandIn it compares a version a chunk.
    void frame(ecs::World& world);
    [[nodiscard]] std::uint32_t stand_ins() const noexcept { return static_cast<std::uint32_t>(list_.size()); }
    [[nodiscard]] std::uint32_t hidden() const noexcept { return hidden_stand_ins_; }

private:
    struct StandIn { std::uint32_t chunk = 0, first = 0, count = 0; };  // its entity and the children below it in entities_
    struct Seen { std::uint64_t serial = 0; std::uint32_t count = 0, version = 0; bool operator==(const Seen&) const = default; };
    void list(ecs::World& world);

    renderer::Renderer* renderer_ = nullptr;
    std::unordered_map<std::uint64_t, std::uint32_t> chunks_;  // the hash of a chunk's name
    std::vector<std::uint8_t> drawn_;                          // per chunk: its rows draw
    std::unique_ptr<ecs::Query> query_;
    std::uint64_t world_ = 0;
    std::vector<Seen> seen_;
    std::vector<StandIn> list_;
    std::vector<std::uint64_t> entities_, hidden_;             // hidden_: sorted, what the renderer was told
    std::uint32_t hidden_stand_ins_ = 0;
    bool placed_ = false, switched_ = false;
};

}  // namespace jage::player
