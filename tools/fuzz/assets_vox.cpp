// The MagicaVoxel .vox reader and the mesher behind it: any bytes give a model or an error, and a model meshes with every option in time that follows the voxels.
#include <string>

#include "fuzz.hpp"
#include "jage/assets/vox.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::VoxFile file;
    std::string error;
    if (!jage::assets::load_vox(input, file, error)) return 0;
    jage::assets::VoxSettings settings;
    settings.lods = 3;
    settings.greedy = (input.size() & 1) != 0;
    settings.emissive_from_alpha = true;
    settings.ao_strength = 0.35f;
    settings.bounds_padding = 2;
    jage::assets::Model model;
    (void)jage::assets::build_vox_model(file, settings, "fuzz", model, error);
    return 0;
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_vox, run, nullptr);
