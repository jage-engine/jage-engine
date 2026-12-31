// The command log of a recorded world: two length bytes, the string and schema tables for read_tables, then one entry for check.
#include <string>

#include "fuzz.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/snapshot.hpp"

struct LogFuzzStun { std::int32_t ticks = 0; };
JAGE_COMPONENT(LogFuzzStun, 1) { b.enableable(); JAGE_FIELD(ticks); }

namespace {

int run(std::span<const std::uint8_t> input) {
    if (input.size() < 2) return 0;
    const std::span<const std::uint8_t> body = input.subspan(2);
    const std::size_t tables = std::min<std::size_t>(static_cast<std::size_t>(input[0]) << 8 | input[1], body.size());
    jage::ecs::CommandLogReader reader;
    std::string error;
    if (!reader.read_tables(body.first(tables), error)) return 0;
    (void)reader.check(body.subspan(tables), error);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::ecs::World world;
    const jage::ecs::Entity x = world.create<LogFuzzStun>();
    world.commands().set_component_enabled(x, jage::ecs::type_id<LogFuzzStun>(), false);
    world.commands().set_shared(x, jage::ecs::SharedValue{jage::ecs::type_id<LogFuzzStun>(), 3});
    world.commands().remove_shared(x, jage::ecs::type_id<LogFuzzStun>());
    jage::ecs::CommandLogWriter writer;
    jage::fuzz::Bytes entry, tables;
    std::string error;
    if (!writer.append(world, entry, error)) return {};
    writer.write_tables(tables);
    jage::fuzz::Bytes seed = {static_cast<std::uint8_t>(tables.size() >> 8), static_cast<std::uint8_t>(tables.size())};
    seed.insert(seed.end(), tables.begin(), tables.end());
    seed.insert(seed.end(), entry.begin(), entry.end());
    return {seed};
}

}  // namespace

JAGE_FUZZ_HARNESS(ecs_command_log, run, seeds);
