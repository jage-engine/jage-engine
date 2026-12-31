#pragma once
#include <memory>
#include "jage/sequencer/player.hpp"

namespace jage::sequencer::detail {
using ProjectPrefab = ecs::Entity (*)(ecs::World&, std::uint64_t, std::shared_ptr<const void>&);
void set_project_prefab(ProjectPrefab prefab);
bool simulation_document(const ecs::World& world, SequenceRef asset, Document& out, std::string& error);
}  // namespace jage::sequencer::detail
