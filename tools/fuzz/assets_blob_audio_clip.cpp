// The audio intermediate "JAGEAUD1": deserialize_audio on any bytes returns the float samples or false.
#include "fuzz.hpp"
#include "jage/assets/audio.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::AudioClip clip;
    if (!jage::assets::deserialize_audio(input, clip)) return 0;
    JAGE_FUZZ_REQUIRE(clip.channels == 0 ? clip.samples.empty() : clip.samples.size() % clip.channels == 0);
    const jage::fuzz::Bytes written = jage::assets::serialize_audio(clip);
    jage::assets::AudioClip again;
    JAGE_FUZZ_REQUIRE(jage::assets::deserialize_audio(written, again) && again.samples.size() == clip.samples.size() && again.channels == clip.channels && again.sample_rate == clip.sample_rate);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::assets::AudioClip clip;
    clip.sample_rate = 22050;
    clip.channels = 1;
    clip.samples = {0.0f, 0.25f, -0.25f, 0.5f, -0.5f};
    return {jage::assets::serialize_audio(clip)};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_blob_audio_clip, run, seeds);
