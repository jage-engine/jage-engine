// Every accepted FBX must write after import settings.
#include <string>

#include "fuzz.hpp"
#include "jage/assets/model.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::Model model;
    std::string error;
    if (!jage::assets::load_fbx(input, model, error)) return 0;
    jage::assets::ModelImportSettings settings;
    settings.normals = jage::assets::NormalMode::Calculate;
    settings.smoothing = jage::assets::SmoothingSource::PreferGroups;
    settings.tangents = jage::assets::TangentMode::Calculate;
    jage::assets::apply_model_import_settings(model, settings);
    // what the importer writes after the settings is an intermediate the reader takes
    jage::assets::keep_finite_numbers(model, "fbx");
    jage::fuzz::Bytes written;
    JAGE_FUZZ_REQUIRE(jage::assets::serialize_model_checked(model, written, error));
    return 0;
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_fbx, run, nullptr);
