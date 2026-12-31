#pragma once

#include <atomic>
#include <cstdint>

namespace jage::ecs { class World; }

namespace jage::physics::detail {

// The frame and the callback each keep a share, including when the reader finishes first.
struct MeshRead {
    explicit MeshRead(std::uint64_t id) : asset(id) {}
    MeshRead(const MeshRead&) = delete;
    MeshRead& operator=(const MeshRead&) = delete;
    ~MeshRead();
    void pending();
    std::uint64_t asset;
    bool started = false, failed = false;
};

// Include worlds that still need to put the finished shape into their next sync.
inline std::atomic<std::uint64_t> mesh_waits{0};
bool reading_mesh(std::uint64_t asset);
bool awaiting_collider(ecs::World& world);

}  // namespace jage::physics::detail
