#pragma once
#include "jage/vfx/particle_graph.hpp"

namespace jage::renderer { class Renderer; }
namespace jage::vfx {
std::shared_ptr<const BoundGraph> bind_measure_graph(renderer::Renderer& renderer, std::uint64_t id, const std::string& source, std::string& error);
}
