#pragma once
#include <memory>
#include <string_view>

#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/ui/style.hpp"

namespace jage::ecs { class World; struct Entity; }
namespace jage::renderer { class Renderer; class ProceduralSource; }
namespace jage::text { class LocalizationManager; }
namespace jage::ui {
class FontSet;
class DeviceTextures;
struct TextStyle;

enum class WorldFacing : std::uint8_t { Fixed, Billboard, BillboardUp };
enum class WorldLighting : std::uint8_t { Unlit, Lit };
enum class WorldDepth : std::uint8_t { Tested, AlwaysOnTop };

struct WorldText {
    schema::StringId text{};
    schema::LocalizedString term{};
    schema::StringId font_family{};
    float size = 0.2f;
    TextAlign align = TextAlign::Center;
    schema::Vec2 pivot{0.5f, 0.5f};
    float wrap_width = 0, line_height = 0, letter_spacing = 0;
    schema::Color color{1, 1, 1, 1};
    float outline = 0;
    schema::Color outline_color{0, 0, 0, 1};
    WorldFacing facing = WorldFacing::Fixed;
    WorldLighting lighting = WorldLighting::Unlit;
    WorldDepth depth = WorldDepth::Tested;
    bool double_sided = true;
    float sort_bias = 0, max_distance = 0;
    std::uint32_t sorting_layer = 0;
    std::int16_t order_in_layer = 0;
    std::uint32_t layers = 1;
    bool enabled = true;
};

void set_world_text(ecs::World& world, ecs::Entity entity, std::string_view utf8);
[[nodiscard]] TextStyle world_text_style(const WorldText& text, std::string_view language = {});
[[nodiscard]] schema::Vec2 measure_world_text(const WorldText& text, std::string_view utf8, const FontSet& fonts, std::string_view language = {});

struct WorldFonts {
    std::shared_ptr<FontSet> fonts;
    std::shared_ptr<DeviceTextures> pages;
    std::shared_ptr<text::LocalizationManager> terms;
    std::uint64_t terms_revision = 0;
};
using WorldFontSource = WorldFonts (*)(renderer::Renderer&, bool terms);
[[nodiscard]] std::unique_ptr<renderer::ProceduralSource> world_text_source(renderer::Renderer& renderer, WorldFontSource source);
}  // namespace jage::ui

JAGE_SCHEMA_TRAITS_NAMED(jage::ui::WorldText, "WorldText");
