#pragma once
#include <memory>
#include "jage/renderer/renderer.hpp"

namespace jage::scripting::bindings {

using Composer = renderer::Renderer::PresentedFrame (*)(const ecs::World&, renderer::Renderer::PresentedFrame);
void set_presented_composer(Composer composer);
[[nodiscard]] renderer::Renderer::PresentedFrame presented_frame(const ecs::World& world);
[[nodiscard]] ecs::Entity prefab_by_name(ecs::World& world, std::string_view name);
[[nodiscard]] ecs::Entity prefab_by_name(ecs::World& world, std::string_view name, std::shared_ptr<const void>& keep);

}  // namespace jage::scripting::bindings
