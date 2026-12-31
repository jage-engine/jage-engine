#pragma once
#include <string>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"

namespace jage::ecs {

// A component changing its layout under live data (manual chapter 22, "Script types").
struct ComponentStash {
    TypeId type = 0;
    std::vector<std::pair<Entity, core::json::Value>> values;
    std::vector<Entity> disabled;  // rows whose enable bit was off
};

// False with the reason when commands are pending; the world is unchanged then.
[[nodiscard]] bool stash_component(World& w, TypeId type, ComponentStash& out, std::string& error);
void restore_component(World& w, ComponentStash& stash, std::vector<schema::Issue>& issues);

}  // namespace jage::ecs
