#pragma once
#include <array>
#include <memory>
#include <vector>
#include <string_view>
#include <string>
#include "jage/ui/components.hpp"
#include "jage/ui/label_layout.hpp"

#include "jage/core/json.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/ui/style.hpp"

namespace jage::ecs { class World; struct Entity; }
namespace jage::renderer { struct ExtractedCamera; struct RenderSettings; class Renderer; class ProceduralSource; }
namespace jage::text { class LocalizationManager; }
namespace jage::ui {
class FontSet;
class DeviceTextures;
struct TextStyle;

enum class WorldFacing : std::uint8_t { Fixed, Billboard, BillboardUp };
enum class WorldLighting : std::uint8_t { Unlit, Lit };
enum class WorldDepth : std::uint8_t { Tested, AlwaysOnTop };

struct PanelMaterialAssetTag { static constexpr std::string_view name = "material"; };
struct WorldPanel {
    schema::AssetRef<UiMarkupAssetTag> markup{};
    schema::AssetRef<StyleSheetAssetTag> style{};
    schema::Vec2 size{1, 0.5f};
    float pixels_per_metre = 512;
    schema::Vec2 pivot{0.5f, 0.5f};
    WorldFacing facing = WorldFacing::Fixed;
    WorldLighting lighting = WorldLighting::Unlit;
    WorldDepth depth = WorldDepth::Tested;
    bool double_sided = false;
    schema::AssetRef<PanelMaterialAssetTag> material{};
    schema::Color clear{0, 0, 0, 0};
    float sort_bias = 0, max_distance = 0;
    std::uint32_t sorting_layer = 0;
    std::int16_t order_in_layer = 0;
    bool interactive = true, line_of_sight = true;
    float interact_distance = 0;
    std::uint16_t blocking_layers = 0xffff;
    std::uint32_t layers = 1;
    bool enabled = true;
};

struct WorldLabel {
    schema::StringId text{};
    schema::LocalizedString term{};
    schema::StringId template_name{}, style_class{};
    schema::Vec3 offset{}, extent{};
    LabelSide side = LabelSide::Above;
    float gap = 6, margin = 4;
    std::uint8_t priority = 128, moves = 0;
    bool leader = false;
    LabelOcclusion occlusion = LabelOcclusion::None;
    float occluded_opacity = 0;
    std::uint16_t occlusion_layers = 0xffff;
    float fade_distance = 0, max_distance = 0;
    LabelEdge edge = LabelEdge::Leave;
    std::uint32_t layers = 1;
    bool enabled = true;
};

using LabelDesc = WorldLabel;
struct LabelHandle { std::uint32_t index = 0, generation = 0; };
struct WorldLabelState {
    float x = 0, y = 0, opacity = 0, distance = 0, edge_angle = 0;
    std::uint8_t slot = 0;
    bool shown = false, clamped = false, occluded = false, blocked = false;
};
struct LabelOptions {
    LabelTiming timing;
    bool anchors_block = true;
    std::int32_t sorting_order = -1000;
    std::string markup, style;
};

void read_label_options(LabelOptions& options, const core::json::Value* v, std::vector<std::string>& issues);

class Document;
class Element;
class LabelLayer {
public:
    struct Stats { std::uint32_t labels = 0, candidates = 0, shown = 0, blocked = 0, occluded = 0, rays = 0, moved = 0; };
    LabelLayer(ecs::World& world, Document& doc, const LabelOptions& options = {});
    ~LabelLayer();
    [[nodiscard]] LabelHandle attach(Element& element, ecs::Entity entity, const LabelDesc& desc);
    [[nodiscard]] LabelHandle attach(Element& element, const double position[3], const LabelDesc& desc);
    void move(LabelHandle h, const double position[3]) noexcept;
    void detach(LabelHandle h) noexcept;
    [[nodiscard]] Element* element(ecs::Entity entity) const noexcept;
    void set_text(ecs::Entity entity, std::string_view utf8);
    [[nodiscard]] bool state(ecs::Entity entity, WorldLabelState& out) const noexcept;
    [[nodiscard]] bool state(LabelHandle h, WorldLabelState& out) const noexcept;
    [[nodiscard]] std::uint32_t keep_out(const Element& element);
    void remove_keep_out(std::uint32_t id) noexcept;
    void set_timing(const LabelTiming& t) noexcept;
    void settle() noexcept;
    [[nodiscard]] std::size_t storage_bytes() const noexcept;
    [[nodiscard]] const Stats& stats() const noexcept;
    void update_labels(const renderer::ExtractedCamera& camera, const renderer::RenderSettings& settings, float dt);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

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
struct WorldTextRect {
    std::uint64_t entity;
    std::array<schema::Vec3, 4> corners;
    bool on_top;
};
struct WorldTextSelection {
    bool requested = false;
    std::vector<WorldTextRect> rects;
};
using WorldFontSource = WorldFonts (*)(renderer::Renderer&, bool terms);
[[nodiscard]] std::unique_ptr<renderer::ProceduralSource> world_text_source(renderer::Renderer& renderer, WorldFontSource source, WorldTextSelection* selection = nullptr);
}  // namespace jage::ui

JAGE_SCHEMA_TRAITS_NAMED(jage::ui::WorldLabel, "WorldLabel");
JAGE_SCHEMA_TRAITS_NAMED(jage::ui::WorldText, "WorldText");
JAGE_SCHEMA_TRAITS_NAMED(jage::ui::WorldPanel, "WorldPanel");
