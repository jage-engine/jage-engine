#pragma once
// Which streamed world a World belongs to, told by the host that streams it (manual 41, "The world a game stands in"). Any thread.
#include <cstdint>
#include <string>
#include <string_view>

#include "jage/ecs/ecs.hpp"

namespace jage::streaming {

struct StreamedWorld {
    std::string name;          // the world document's, as world.open names it; empty: none
    std::string folder;        // that document's folder in the project
    std::uint32_t change = 0;  // the number of the last change, one count for the whole process; 0: none told
    bool ground = false;       // the chunks its first step waits for are in
};

// `world` is ecs::World::id(). The name and folder it has already change nothing.
void tell_streamed_world(std::uint64_t world, std::string_view name, std::string_view folder);
void tell_streamed_ground(std::uint64_t world, bool in);
void forget_streamed_world(std::uint64_t world);
// What the client worlds this process joins stream, until one is told its own; an empty name: nothing.
void tell_joined_streamed_world(std::string_view name, std::string_view folder);

[[nodiscard]] StreamedWorld streamed_world_of(const ecs::World& world);
[[nodiscard]] StreamedWorld joined_streamed_world();

}  // namespace jage::streaming
