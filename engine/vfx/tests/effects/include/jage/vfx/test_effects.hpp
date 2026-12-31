#pragma once
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/json.hpp"
#include "jage/vfx/graph.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The VFX graph test effects (manual 49, "Test effects"): fire, smoke, a water jet and sparks, each one batch of edit operations,
// and the textures they name, made from arithmetic alone so every machine writes the same bytes. Test fixtures, never shipped.
namespace jage::vfx::graph {

// test-fire, test-smoke, test-water-jet, test-sparks
[[nodiscard]] std::span<const std::string_view> test_effects() noexcept;
// The batch operation (apply_edit's form) that authors the effect from new_graph(name); false for an unknown name.
[[nodiscard]] bool test_effect_ops(std::string_view name, core::json::Value& batch);
// The effect as a document: new_graph(name) and its batch applied.
[[nodiscard]] bool test_effect(std::string_view name, Graph& out, std::string& error);
// The texture files an effect names, as paths inside the graph's folder ("textures/<file>.png").
[[nodiscard]] std::vector<std::string> test_effect_textures(std::string_view name);
// Every texture file of the test effects.
[[nodiscard]] std::span<const std::string_view> test_textures() noexcept;
// One texture by its path; linear (srgb false) for normal maps.
[[nodiscard]] bool test_texture(std::string_view path, assets::Image& out);
// Writes `<dir>/<stem>.vfxgraph.json` (the document renamed to `stem`) and its textures below `dir`; the written paths in `written`.
[[nodiscard]] bool write_test_effect(std::string_view name, std::string_view dir, std::string_view stem, std::vector<std::string>& written, std::string& error);

}  // namespace jage::vfx::graph

JAGE_FP_STRICT_END
