#pragma once
#include <cstdint>

#include "jage/tween/stage.hpp"

namespace jage::renderer {
class PropertyBlock;
class RuntimeMaterial;
}  // namespace jage::renderer

namespace jage::audio {
class Engine;
}  // namespace jage::audio

// Presentation-tier writer bindings (jage_tween_present, left out of the server profile; manual chapter 43).
namespace jage::tween::present {

// Direct C++ bindings for PropertyBlock, RuntimeMaterial and audio::Engine; unbind kills any stage rows targeting the id.
void bind_property_block(std::uint64_t id, renderer::PropertyBlock* block);
void unbind_property_block(Stage& stage, std::uint64_t id);
void bind_material(std::uint64_t id, renderer::RuntimeMaterial* material);
void unbind_material(Stage& stage, std::uint64_t id);
void bind_audio(audio::Engine* engine);

}  // namespace jage::tween::present
