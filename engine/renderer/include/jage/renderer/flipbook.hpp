#pragma once
#include <map>
#include <string>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/renderer/components.hpp"

namespace jage::renderer {

struct SpriteFrame2D {
    schema::StringId clip{};
    std::uint32_t index = 0, ticks = 1;
    schema::AssetRef<SpriteAssetTag> sprite{};
    schema::StringId marker{}, next{};
    bool hold = false;
};

struct SpriteAnimator {
    schema::EntityRef library{};
    schema::StringId clip{}, request{};
    bool playing = true;
    std::uint32_t cursor = 0, frame = 0;
    schema::StringId marker{};
    std::uint64_t serial = 0;
};

struct SpriteFrameEvent {
    schema::EntityRef actor{};
    schema::StringId clip{}, marker{};
    std::uint32_t frame = 0;
    std::uint64_t serial = 0;
};

struct SpriteClip {
    schema::StringId name{};
    std::vector<SpriteFrame2D> frames;
    std::uint32_t duration = 0;
    [[nodiscard]] const SpriteFrame2D& sample(std::uint32_t tick, bool& entered) const;
};
struct Flipbook {
    std::vector<SpriteClip> clips;
    std::uint64_t hash = 0;
    [[nodiscard]] const SpriteClip* find(schema::StringId name) const;
};

void link_flipbooks() noexcept;
[[nodiscard]] bool derive_flipbook(const ecs::World& world, ecs::Entity library, Flipbook& book, std::string& error);
// Broken libraries by entity with the reason last reported; each reason is a Warning once.
using FlipbookIssues = std::map<std::uint64_t, std::string>;
void step_flipbooks(ecs::World& world, FlipbookIssues& issues);
[[nodiscard]] std::vector<SpriteFrameEvent> sprite_events(ecs::World& world);

}  // namespace jage::renderer
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::SpriteAnimator, "SpriteAnimator");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::SpriteFrame2D, "SpriteFrame2D");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::SpriteFrameEvent, "SpriteFrameEvent");
