#pragma once
#include <cstdint>

#include "jage/ecs/ecs.hpp"

namespace jage::ecs {

// The stable id of an authored or baked object (manual 06): it outlives re-bakes, renames and the live entity index.
struct StableId {
    std::uint64_t value = 0;
};

// The live entity carrying `id`, kNullEntity when none does; a scan of the StableId columns.
[[nodiscard]] Entity find_stable(const World& w, std::uint64_t id) noexcept;

}  // namespace jage::ecs

JAGE_SCHEMA_TRAITS_NAMED(jage::ecs::StableId, "StableId");
