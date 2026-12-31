#pragma once
#include "jage/ecs/ecs.hpp"
#include "jage/sequencer/director.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::sequencer {

struct SequenceOriginal {
    std::uint64_t track = 0;
    schema::EntityRef target{};
    std::uint64_t field = 0;
    double x = 0, y = 0, z = 0, w = 0;
    bool captured = false;
};

struct SequencePlayer {
    SequenceRef sequence{};
    std::int64_t time_ns = -1;
    double remainder = 0;
    std::uint64_t cycle = 0;
    bool paused = false, finished = false;
    schema::Buffer<SequenceOriginal> originals;
};

struct SequenceSignal {
    schema::EntityRef director{};
    schema::StringId name{}, payload{};
    std::uint64_t step = 0;
};

struct SequenceAction {
    schema::EntityRef director{};
    schema::StringId name{}, args{};
    std::uint64_t step = 0;
    std::int64_t local_ns = 0;
    std::uint8_t phase = 0;
};

// Main thread. Register the simulation's sources before the first step, including on a restored server.
void register_sequence(ecs::World& world, SequenceRef ref, const Document& doc);
void register_prefab(ecs::World& world, std::uint64_t id, ecs::Entity root);
void bind_sequences(ecs::World& world, assets::Database* database);
// Rows of every step of the current frame in step order, each naming its step; explicit steps outside a frame keep one step's rows.
[[nodiscard]] std::span<const SequenceSignal> signals(const ecs::World& world);
[[nodiscard]] std::span<const SequenceAction> simulation_actions(const ecs::World& world);
// The entity a binding name resolves to in a simulation director's sequence or nested scope, invalid when unbound or dead.
[[nodiscard]] ecs::Entity simulation_binding(std::uint64_t world_id, ecs::Entity director, std::uint32_t scope, std::string_view name);

}  // namespace jage::sequencer

JAGE_SCHEMA_TRAITS_NAMED(jage::sequencer::SequenceOriginal, "SequenceOriginal");
JAGE_SCHEMA_TRAITS_NAMED(jage::sequencer::SequencePlayer, "SequencePlayer");
JAGE_SCHEMA_TRAITS_NAMED(jage::sequencer::SequenceSignal, "SequenceSignal");
JAGE_SCHEMA_TRAITS_NAMED(jage::sequencer::SequenceAction, "SequenceAction");
JAGE_FP_STRICT_END
