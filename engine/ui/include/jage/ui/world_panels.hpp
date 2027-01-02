#pragma once
#include <span>
#include <vector>

#include "jage/renderer/camera.hpp"
#include "jage/ui/components.hpp"
#include "jage/ui/world.hpp"

namespace jage::ui {
struct WorldPanelHit {
    ecs::Entity entity{};
    float distance = 0, x = 0, y = 0;
    schema::Vec3 point{};
    bool blocked = false;
};

struct PanelSurface {
    ecs::Entity entity{};
    WorldPanel panel;
    scene::Mat4 pose;
    std::uint32_t width = 0, height = 0;
};

[[nodiscard]] bool panel_layout(const WorldPanel& panel, std::uint32_t& width, std::uint32_t& height) noexcept;
[[nodiscard]] bool place_panel(PanelSurface& surface, const renderer::ExtractedCamera& camera, schema::Vec3 origin = {}) noexcept;
[[nodiscard]] bool project_on_world_panel(const PanelSurface& surface, const renderer::Ray& ray, WorldPanelHit& hit) noexcept;
[[nodiscard]] bool pick_world_panel(ecs::World& world, std::span<const PanelSurface> panels, const renderer::Ray& ray,
                                    float max_distance, WorldPanelHit& out);

class PanelView {
public:
    explicit PanelView(ecs::World& world);
    [[nodiscard]] bool any() { return query_.any(); }
    void gather_panels(const renderer::ExtractedCamera& camera, bool before_frame = false);
    [[nodiscard]] std::span<const PanelSurface> surfaces() const noexcept { return surfaces_; }
    [[nodiscard]] const PanelSurface* find(ecs::Entity entity) const noexcept;
private:
    ecs::World& world_;
    ecs::Query query_;
    std::vector<PanelSurface> surfaces_;
};
}  // namespace jage::ui
