#pragma once
#include "jage/ecs/ecs.hpp"

namespace jage::renderer { class Renderer; }

// jage_csg_render: every renderer draws the CSG render table (CsgBody results, greybox combines) once it is ready.
namespace jage::csg {

void attach_renderer(renderer::Renderer& r);
// The render children and runtime meshes of a world, brought up to date now (the renderer does it in each primary frame).
void sync_render(renderer::Renderer& r, ecs::World& world);

}  // namespace jage::csg
