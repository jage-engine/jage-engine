// The Wavefront OBJ reader and its MTL reader: assets::load_obj on any bytes, every material library it names read as the same bytes.
#include <cmath>
#include <initializer_list>
#include <string>

#include "fuzz.hpp"
#include "jage/assets/model.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::Model model;
    std::string error;
    const jage::assets::ObjFileReader read = [&](const std::string& relative, std::vector<std::uint8_t>& bytes) {
        JAGE_FUZZ_REQUIRE(!relative.starts_with("/") && !relative.starts_with("../") && relative != "..");
        bytes.assign(input.begin(), input.end());
        return true;
    };
    if (!jage::assets::load_obj(input, read, model, error)) return 0;
    // a loaded model holds consistent primitives of existing materials, finite factors, and writes as an intermediate
    const auto finite = [](std::initializer_list<float> fs) { for (const float f : fs) if (!std::isfinite(f)) return false; return true; };
    for (const jage::assets::MeshData& md : model.meshes)
        for (const jage::assets::MeshPrimitive& p : md.primitives) {
            JAGE_FUZZ_REQUIRE(jage::assets::primitive_consistent(p));
            JAGE_FUZZ_REQUIRE(p.material < static_cast<int>(model.materials.size()));
            JAGE_FUZZ_REQUIRE(p.normals.size() == p.positions.size());
        }
    for (const jage::assets::MaterialData& m : model.materials) JAGE_FUZZ_REQUIRE(finite({m.base_color.x, m.base_color.y, m.base_color.z, m.base_color.w, m.metallic, m.roughness, m.emissive.x, m.emissive.y, m.emissive.z, m.normal_scale}));
    jage::fuzz::Bytes written;
    JAGE_FUZZ_REQUIRE(jage::assets::serialize_model_checked(model, written, error));
    jage::assets::ModelImportSettings settings;
    settings.normals = jage::assets::NormalMode::Calculate;
    settings.smoothing = jage::assets::SmoothingSource::PreferGroups;
    jage::assets::apply_model_import_settings(model, settings);
    return 0;
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_obj, run, nullptr);
