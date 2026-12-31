// The WAV reader: assets::decode_wav on any bytes returns a clip or an error.
#include <string>

#include "fuzz.hpp"
#include "jage/assets/audio.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::AudioClip clip;
    std::string error;
    (void)jage::assets::decode_wav(input, clip, error);
    return 0;
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_wav, run, nullptr);
