// The glTF reader, .gltf JSON and binary .glb: an external buffer or image resolves in an empty folder of the harness.
#include <cmath>
#include <initializer_list>
#include <string>

#include "fuzz.hpp"
#include "jage/assets/model.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::Model model;
    std::string error;
    if (!jage::assets::load_gltf(input, jage::fuzz::scratch_directory("assets_gltf"), model, error)) return 0;
    // a loaded model carries finite node transforms and material factors, and writes as an intermediate
    const auto finite = [](std::initializer_list<float> fs) { for (const float f : fs) if (!std::isfinite(f)) return false; return true; };
    for (const jage::assets::NodeData& n : model.nodes) JAGE_FUZZ_REQUIRE(finite({n.translation.x, n.translation.y, n.translation.z, n.rotation.x, n.rotation.y, n.rotation.z, n.rotation.w, n.scale.x, n.scale.y, n.scale.z}));
    for (const jage::assets::MaterialData& m : model.materials) JAGE_FUZZ_REQUIRE(finite({m.base_color.x, m.base_color.y, m.base_color.z, m.base_color.w, m.metallic, m.roughness, m.emissive.x, m.emissive.y, m.emissive.z, m.normal_scale, m.occlusion_strength, m.alpha_cutoff}));
    jage::fuzz::Bytes written;
    JAGE_FUZZ_REQUIRE(jage::assets::serialize_model_checked(model, written, error));
    return 0;
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_gltf, run, nullptr);
