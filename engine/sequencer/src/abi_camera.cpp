#include "jage/sequencer/player.hpp"

#include "jage/scripting/abi.h"
#include "jage/scripting/scripting.hpp"

namespace jage::sequencer {
namespace {

std::int32_t state(JageWorld* handle, const char* name, std::uint32_t length) {
    if (!handle || (length && !name) || length > 128) return 0;
    schema::StringId value{};
    if (length && !schema::try_intern({name, length}, value)) return 0;
    Stage::of(scripting::world_of(handle)).set_camera_state(value);
    return 1;
}

std::int32_t impulse(JageWorld* handle, std::uint64_t camera, float tx, float ty, float tz,
                     float rx, float ry, float rz, std::int64_t duration_ns, std::uint32_t seed) {
    if (!handle) return 0;
    return Stage::of(scripting::world_of(handle)).emit_camera_impulse(ecs::Entity::from_id(camera),
                                                                       {tx, ty, tz}, {rx, ry, rz}, duration_ns, seed);
}

void provide(JageApi& table) {
    table.camera_state = &state;
    table.camera_impulse = &impulse;
}

const bool registered = [] { scripting::provide(&provide); return true; }();

}  // namespace
}  // namespace jage::sequencer
