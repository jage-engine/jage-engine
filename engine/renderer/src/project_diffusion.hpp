// source: own, manual 15 "Skin shading"
#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "jage/assets/assets.hpp"
#include "jage/renderer/gpu.hpp"

namespace jage::renderer {

class Renderer;

struct ProjectDiffusion {
    std::string path, reference;
    assets::AssetId id;
    DiffusionProfile profile;
    bool loaded = false;

    void bind(Renderer& renderer) const;
};

[[nodiscard]] std::unique_ptr<ProjectDiffusion> read_project_diffusion(const assets::Database& db, const assets::Manifest& manifest, MaterialAsset& material, std::string_view label);

}  // namespace jage::renderer
