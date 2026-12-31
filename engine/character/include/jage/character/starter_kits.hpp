#pragma once

#include <cstdint>
#include <string_view>

#include "jage/core/fp_strict.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/schema/types.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::character {

enum class StarterKit : std::uint8_t { ThirdPerson = 0, FirstPerson = 1, TopDown = 2 };

[[nodiscard]] std::string_view starter_kit_name(StarterKit kit) noexcept;
[[nodiscard]] bool parse_starter_kit(std::string_view text, StarterKit& out) noexcept;

struct StarterKitScene {
    StarterKit kit = StarterKit::ThirdPerson;
    ecs::Entity floor{};
    ecs::Entity platform{};
    ecs::Entity wall{};
    ecs::Entity target{};
    ecs::Entity blocked_target{};
    ecs::Entity character{};
    ecs::Entity camera{};
};

struct StarterKitResult {
    StarterKit kit = StarterKit::ThirdPerson;
    bool passed = false;
    bool pose_ok = false;
    bool camera_ok = false;
    bool target_visible = false;
    bool platform_carried = false;
    bool completed = false;
    bool replay_matched = false;
    std::uint64_t replay_hash = 0;
    std::uint32_t ticks = 0;
    double tick_us = 0;
    schema::Vec3 final_position{};
};

[[nodiscard]] StarterKitScene make_starter_kit_scene(ecs::World& world, StarterKit kit);
[[nodiscard]] StarterKitResult run_starter_kit(StarterKit kit);

}  // namespace jage::character

JAGE_FP_STRICT_END
