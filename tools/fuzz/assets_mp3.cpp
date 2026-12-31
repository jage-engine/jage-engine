// The MP3 reader: assets::decode_mp3 (minimp3 behind the engine's frame walk and limits) on any bytes returns the clip probe_mp3 describes or an error.
#include <string>

#include "fuzz.hpp"
#include "jage/assets/audio.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::AudioClip clip;
    jage::assets::Mp3Info info;
    std::string error;
    if (!jage::assets::decode_mp3(input, clip, error)) {
        JAGE_FUZZ_REQUIRE(!error.empty() && clip.samples.empty());
        return 0;
    }
    JAGE_FUZZ_REQUIRE(jage::assets::probe_mp3(input, info, error) && info.frames > 0 && info.frames == clip.frames());
    JAGE_FUZZ_REQUIRE(info.channels == clip.channels && info.sample_rate == clip.sample_rate);
    return 0;
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_mp3, run, nullptr);
