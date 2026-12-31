#pragma once
#include "jage/core/registry.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::renderer {

struct PreviewEntities {
    ecs::Entity camera;
    std::vector<ecs::Entity> entities;
};

struct PreviewStage {
    std::string_view name;
    bool (*build)(Renderer&, ecs::World&, PreviewEntities&, std::string&);
    RenderSettings (*settings)(std::string_view);
};

struct PreviewView {
    std::string_view name, census_input;
    bool (*place)(Renderer&, ecs::World&, const std::string&, std::string&);
};

extern core::Registry<PreviewView> preview_views;
extern core::Registry<PreviewStage> preview_stages;
[[nodiscard]] RenderSettings preview_settings();

}  // namespace jage::renderer
