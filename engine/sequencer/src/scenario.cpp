#include "jage/sequencer/simulation.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"

struct SequenceMixValue { double height = 0; };
JAGE_COMPONENT(SequenceMixValue, 1) { b.internal(); JAGE_FIELD(height); }

namespace jage::sequencer {
namespace {

std::unique_ptr<sim::ScenarioData> mix(sim::Simulation&, ecs::World& world, std::uint64_t seed, std::size_t count, std::string& error) {
    constexpr auto bytes = R"({"format":"jage-sequence","version":1,"clock":"simulation","duration_ns":2000000000,
        "frame_rate":30,"bindings":[{"kind":"scene","name":"platform"}],"tracks":[
            {"id":1,"type":"transform","target":"platform","position":[{"t":0,"v":[0,0,0]},{"t":2000000000,"v":[5,8,1]}]},
            {"id":2,"type":"property","target":"platform","path":"SequenceMixValue.height","after":"restore",
             "keys":[{"t":0,"v":0},{"t":1000000000,"v":250},{"t":2000000000,"v":0}]},
            {"id":3,"type":"activation","mode":"enabled","target":"platform","clips":[{"start_ns":0,"end_ns":1600000000}]},
            {"id":4,"type":"action","clips":[{"start_ns":500000000,"action":"signal","args":{"name":"raised"}}]}]})";
    Document doc;
    if (!load_document(bytes, "sequence-mix.sequence.json", doc, error)) return {};
    if (!doc.issues.empty()) { error = doc.issues.front(); return {}; }
    constexpr SequenceRef ref{0x5345514d4958ull};
    register_sequence(world, ref, doc);
    const auto name = schema::intern("platform");
    for (std::size_t i = 0; i < count; ++i) {
        const auto target = world.create<scene::Transform, SequenceMixValue>();
        const auto entity = world.create<SequenceDirector>();
        auto& d = *world.get<SequenceDirector>(entity);
        d.sequence = ref;
        d.clock = Clock::Simulation;
        d.wrap = Wrap::Loop;
        d.rate = 0.5 + static_cast<double>((i + seed) % 7) * 0.25;
        d.play_on_start = true;
        d.bindings.push_back({name, schema::EntityRef{target.id()}});
    }
    return std::make_unique<sim::ScenarioData>();
}

const sim::ScenarioRegistration scenario{sim::Scenario{"sequence-mix",
    "Moving platforms, reflected fields, activation and fixed-step signals at different rates", 30, mix, nullptr, {}}};
}  // namespace
}  // namespace jage::sequencer
