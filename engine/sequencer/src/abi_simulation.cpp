// The script ABI of the simulation's sequence lists (manual 54, "Run a gameplay sequence on the fixed clock").
#include <algorithm>
#include <cstring>
#include <span>

#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sequencer/simulation.hpp"

namespace jage::sequencer {
namespace {

template <class Row>
std::int32_t copy_row(std::span<const Row> rows, std::uint32_t index, void* value, std::uint32_t size) {
    if (index >= rows.size()) return 0;
    if (value != nullptr) std::memcpy(value, &rows[index], std::min<std::size_t>(size, sizeof(Row)));
    return 1;
}

std::int32_t signal_row(JageWorld* world, std::uint32_t index, void* value, std::uint32_t size) {
    return world != nullptr ? copy_row(signals(scripting::world_of(world)), index, value, size) : 0;
}

std::int32_t action_row(JageWorld* world, std::uint32_t index, void* value, std::uint32_t size) {
    return world != nullptr ? copy_row(simulation_actions(scripting::world_of(world)), index, value, size) : 0;
}

void fill(JageApi& t) {
    t.sequence_signal = &signal_row;
    t.sequence_simulation_action = &action_row;
}

const schema::Registration g_abi{[] { scripting::provide(&fill); }};

}  // namespace
}  // namespace jage::sequencer
