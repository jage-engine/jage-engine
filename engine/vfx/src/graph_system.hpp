#pragma once
// The VFX graph effects inside the world's System (manual 49, "The runtime"); system.cpp drives it, the renderer reads its draws.
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "jage/scene/origin.hpp"
#include "jage/vfx/particle_graph.hpp"
#include "jage/vfx/vfx.hpp"

namespace jage::vfx {

// What System::update gives the graph effects.
struct GraphFrameInput {
    float dt_real = 0, time_scale = 1;
    schema::Vec3 camera{};
    bool has_camera = false;
    const weather::GustRows* wind = nullptr;
    const renderer::FrameOverride::GustGround* wind_ground = nullptr;
    bool gpu_available = false;
    bool simulated = false;
    const WorldCollider* collider = nullptr;
    std::uint64_t update = 0;
    bool may_add = true;
};

// An effect the frame may simulate: its distance for the emitter cut and how many emitters its systems count as.
struct GraphCandidate {
    ecs::Entity entity;
    float distance = 0;
    std::uint32_t systems = 0;
    bool simulate = false;
    std::uint32_t cpu_systems = 0;  // of them on the CPU form, which share the CPU particle budget
};

struct GraphRuntime {
    GraphRuntime();
    ~GraphRuntime();
    GraphRuntime(const GraphRuntime&) = delete;
    GraphRuntime& operator=(const GraphRuntime&) = delete;
    struct Impl;
    std::unique_ptr<Impl> impl;
    std::vector<GraphCpuDraw> draws;
    std::vector<GraphOutputEvent> output_events;
    std::vector<GraphCandidate> candidates;  // this frame's effects in entity order; the emitter cut clears `simulate`
    std::uint32_t cpu_alive = 0;             // CPU form particles after the last frame

    // The effects of the world with their play state, distance, LOD and culling, before the emitter cut.
    void prepare(System& sys, const GraphFrameInput& in, Stats& stats);
    // The effects the cut kept: spawners, the CPU form, the GPU form's updates. Each effect adds at most `cpu_share` CPU particles and all
    // together at most `cpu_room`; `gpu_slots` holds the GPU slots taken so far.
    void simulate(System& sys, const GraphFrameInput& in, std::uint32_t cpu_share, std::uint32_t cpu_room, std::uint32_t& gpu_slots, Stats& stats);
    void follow_origin(ecs::World& w, const scene::OriginWatch& o);
    void present_play(System& sys, ecs::Entity e, System::Start how);
    void present_stop(System& sys, ecs::Entity e, bool clear);
    void present_pause(System& sys, ecs::Entity e);
    void present_simulate(System& sys, ecs::Entity e, float seconds, bool restart);
    bool queue_event(ecs::Entity e, std::string name, std::vector<GraphEventAttribute> attributes);
    void clear(ecs::Entity e);  // System::clear: the effect's rings empty
};

}  // namespace jage::vfx
