// The audio derivation a cache server hands back (PCM16, IMA ADPCM, float or Opus): deserialize_audio_blob, then decode_audio_blob of what it read.
#include <cstdio>
#include <string>

#include "fuzz.hpp"
#include "jage/assets/audio.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::AudioBlob blob;
    if (!jage::assets::deserialize_audio_blob(input, blob)) return 0;
    JAGE_FUZZ_REQUIRE(jage::assets::deserialize_audio_blob(jage::assets::serialize_audio_blob(blob), blob));
    jage::assets::AudioClip clip;
    std::string error;
    if (!jage::assets::decode_audio_blob(blob, clip, error)) {
        JAGE_FUZZ_REQUIRE(!error.empty());
        return 0;
    }
    // the samples are the frames the header declares, and the formats that scale 16-bit codes (by 1/32767) stay inside [-1.0001, 1.0001]
    JAGE_FUZZ_REQUIRE(clip.channels == blob.channels && clip.sample_rate == blob.sample_rate && clip.samples.size() == std::size_t{blob.frames} * blob.channels);
    if (blob.format != jage::assets::AudioFormat::Float32) for (const float v : clip.samples) JAGE_FUZZ_REQUIRE(v >= -1.0001f && v <= 1.0001f);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::assets::AudioClip clip;
    clip.sample_rate = 48000;
    clip.channels = 2;
    for (int i = 0; i < 4800; ++i) clip.samples.push_back(static_cast<float>((i * 37) % 200 - 100) / 128.0f);
    std::vector<jage::fuzz::Bytes> out;
    for (const jage::assets::AudioFormat format : {jage::assets::AudioFormat::Pcm16, jage::assets::AudioFormat::AdpcmIma, jage::assets::AudioFormat::Float32, jage::assets::AudioFormat::Opus}) {
        jage::assets::AudioTarget target;
        target.format = format;
        jage::assets::AudioBlob blob;
        std::string error;
        if (!jage::assets::encode_audio(clip, target, blob, error)) { std::fprintf(stderr, "assets_blob_audio: a seed does not encode: %s\n", error.c_str()); return {}; }
        out.push_back(jage::assets::serialize_audio_blob(blob));
    }
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_blob_audio, run, seeds);
