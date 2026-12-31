// The model intermediate "JAGEMDL1": deserialize_model on any bytes returns the meshes, materials, skeletons and animations or false.
#include <string>

#include "blob_checks.hpp"
#include "fuzz.hpp"
#include "jage/assets/model.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::Model model;
    if (!jage::assets::deserialize_model(input, model)) return 0;
    for (const jage::assets::MeshData& mesh : model.meshes) for (const jage::assets::MeshPrimitive& p : mesh.primitives) jage::fuzz::blob_checks::require_primitive(p);
    // the consumers in the library: the summary and both exporters, which refuse an inconsistent node graph or material index themselves
    (void)jage::assets::model_summary(model);
    (void)jage::assets::save_glb(model);
    (void)jage::assets::save_fbx(model);
    // what the reader accepts, the import writes, and the reader accepts it again
    jage::fuzz::Bytes written;
    std::string error;
    JAGE_FUZZ_REQUIRE(jage::assets::serialize_model_checked(model, written, error));
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() { return {jage::assets::serialize_model(jage::assets::Model{})}; }

}  // namespace

JAGE_FUZZ_HARNESS(assets_blob_model, run, seeds);
