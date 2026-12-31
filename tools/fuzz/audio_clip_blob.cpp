// The runtime reader of the audio blob: deserialize_audio_blob, make_clip over it, the memory read of PCM, float and ADPCM clips, and the Opus stream a looping voice opens
// (which decodes on the calling thread to prime its ring and on the streamer's thread after).
#include <cstdio>
#include <cmath>
#include <string>

#include "fuzz.hpp"
#include "internal.hpp"
#include "jage/assets/audio.hpp"
#include "jage/audio/audio.hpp"

namespace {

using jage::fuzz::Bytes;

int run(std::span<const std::uint8_t> input) {
    jage::assets::AudioBlob blob;
    if (!jage::assets::deserialize_audio_blob(input, blob)) return 0;
    std::string error;
    const jage::audio::ClipRef made = jage::audio::make_clip(blob, "fuzz", error);
    if (made == nullptr) return 0;
    const jage::audio::Clip& clip = *made;
    JAGE_FUZZ_REQUIRE(clip.info.frames == blob.frames && clip.info.frames > 0 && clip.info.channels >= 1 && clip.info.channels <= jage::audio::kMaxClipChannels);
    if (blob.format == jage::assets::AudioFormat::Opus) {
        JAGE_FUZZ_REQUIRE(!clip.packets.empty() && clip.info.frames + clip.preskip <= clip.packets.size() * std::uint64_t{jage::audio::kOpusMaxPacketFrames});
        jage::audio::Streamer streamer;
        jage::audio::Stream* stream = streamer.open(made, 0, true);
        if (stream != nullptr) streamer.close(stream);
        return 0;
    }
    std::vector<float> out(std::size_t{256} * clip.info.channels);
    std::uint64_t frame = 0;
    jage::audio::ImaState ima[2]{};
    bool valid = false;
    (void)jage::audio::read_memory(clip, frame, ima, valid, out.data(), 256, true);
    for (const float v : out) JAGE_FUZZ_REQUIRE(std::isfinite(v));
    // a read from the last frame starts at the last seek state and wraps
    frame = clip.info.frames - 1;
    valid = false;
    (void)jage::audio::read_memory(clip, frame, ima, valid, out.data(), 256, true);
    for (const float v : out) JAGE_FUZZ_REQUIRE(std::isfinite(v));
    return 0;
}

std::vector<Bytes> seeds() {
    jage::assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 1;
    for (int i = 0; i < 4800; ++i) pcm.samples.push_back(0.4f * std::sin(static_cast<float>(i) * 0.05f));
    std::vector<Bytes> out;
    for (const jage::assets::AudioFormat format : {jage::assets::AudioFormat::Pcm16, jage::assets::AudioFormat::AdpcmIma, jage::assets::AudioFormat::Float32, jage::assets::AudioFormat::Opus}) {
        jage::assets::AudioTarget target;
        target.format = format;
        jage::assets::AudioBlob blob;
        std::string error;
        if (!jage::assets::encode_audio(pcm, target, blob, error)) { std::fprintf(stderr, "audio_clip_blob: a seed does not encode: %s\n", error.c_str()); return {}; }
        out.push_back(jage::assets::serialize_audio_blob(blob));
    }
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(audio_clip_blob, run, seeds);
