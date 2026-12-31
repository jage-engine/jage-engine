#pragma once
#include <cstdint>

#include "jage/assets/model.hpp"
#include "jage/ecs/ecs.hpp"

namespace jage::renderer { class Renderer; }

// jage_spline_render: every renderer draws the sweeps and arrays of the splines in a world (manual 36, "Rendering").
namespace jage::spline {

void attach_renderer(renderer::Renderer& r);
// The render children and runtime meshes of a world, brought up to date now (the renderer does it in each primary frame).
void sync_render(renderer::Renderer& r, ecs::World& world);
// A module mesh asset's vertices for SplineArray (the renderer hands each mesh a document names).
void bind_module(std::uint64_t asset_id, const assets::MeshPrimitive& primitive);
// A renderer library that draws some sweeps itself (a river's water surface) claims them: a claimed sweep gets no render child here.
using SweepClaim = bool (*)(ecs::World& world, ecs::Entity entity);
void claim_sweeps(SweepClaim claim) noexcept;

}  // namespace jage::spline
