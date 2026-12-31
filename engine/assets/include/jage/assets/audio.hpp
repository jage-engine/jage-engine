#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::assets {

// The audio intermediate: interleaved 32-bit float PCM at the source rate.
struct AudioClip {
    std::uint32_t sample_rate = 0;
    std::uint16_t channels = 0;
    std::vector<float> samples;  // interleaved
    [[nodiscard]] std::size_t frames() const noexcept { return channels == 0 ? 0 : samples.size() / channels; }
    [[nodiscard]] double seconds() const noexcept { return sample_rate == 0 ? 0 : static_cast<double>(frames()) / sample_rate; }
};
// Channels are in WAVE order: front left and right, centre, LFE, back left and right, side left and right; decode_vorbis puts them there.
// A clip of 6 (5.1) or 8 (7.1) channels is a bed and keeps them; every other count above two is folded to stereo.
[[nodiscard]] constexpr bool audio_bed(std::uint32_t channels) noexcept { return channels == 6 || channels == 8; }
// A channel's share of a stereo fold: centre and surrounds 3 dB under the front pair, no LFE, scaled so that the fold cannot clip.
struct StereoShare { float left = 0, right = 0; };
[[nodiscard]] StereoShare stereo_share(std::uint32_t channels, std::uint32_t channel) noexcept;
[[nodiscard]] bool decode_audio(std::span<const std::uint8_t> bytes, AudioClip& out, std::string& error);
[[nodiscard]] bool decode_wav(std::span<const std::uint8_t> bytes, AudioClip& out, std::string& error);
// The most interleaved samples FLAC decodes from one file: 2^30, 4 GiB of floats, over three hours of 48 kHz stereo.
inline constexpr std::size_t kMaxFlacSamples = std::size_t{1} << 30;
[[nodiscard]] bool decode_flac(std::span<const std::uint8_t> bytes, AudioClip& out, std::string& error, std::size_t max_samples = kMaxFlacSamples);
// The most interleaved samples Ogg Vorbis decodes from one file: the limit of FLAC.
inline constexpr std::size_t kMaxVorbisSamples = std::size_t{1} << 30;
[[nodiscard]] bool decode_vorbis(std::span<const std::uint8_t> bytes, AudioClip& out, std::string& error, std::size_t max_samples = kMaxVorbisSamples);
// The most interleaved samples an MP3 decodes to: the limit of FLAC.
inline constexpr std::size_t kMaxMp3Samples = std::size_t{1} << 30;
// The clip without the encoder's delay and padding, as `probe_mp3` found them.
[[nodiscard]] bool decode_mp3(std::span<const std::uint8_t> bytes, AudioClip& out, std::string& error, std::size_t max_samples = kMaxMp3Samples);
// An ID3 tag or a layer III frame at the start.
[[nodiscard]] bool is_mp3(std::span<const std::uint8_t> bytes) noexcept;
[[nodiscard]] std::vector<std::uint8_t> encode_wav(const AudioClip& clip, int bits = 16);  // PCM 16 or float 32
// What a source's header says without decoding its samples; `frames` 0 when the header does not say (a FLAC stream of unknown length).
struct AudioHeader {
    std::uint32_t sample_rate = 0;
    std::uint16_t channels = 0;
    std::uint64_t frames = 0;
    [[nodiscard]] double seconds() const noexcept { return sample_rate == 0 ? 0 : static_cast<double>(frames) / sample_rate; }
};
[[nodiscard]] bool probe_audio(std::span<const std::uint8_t> bytes, AudioHeader& out, std::string& error);
[[nodiscard]] bool probe_wav(std::span<const std::uint8_t> bytes, AudioHeader& out, std::string& error);
[[nodiscard]] bool probe_flac(std::span<const std::uint8_t> bytes, AudioHeader& out, std::string& error);
[[nodiscard]] bool probe_vorbis(std::span<const std::uint8_t> bytes, AudioHeader& out, std::string& error);
// An MP3's facts and the part of its decoded frames that is the source's sound.
struct Mp3Info : AudioHeader {
    std::uint64_t skipped = 0;  // decoded frames before the clip's first: the decoder's delay and, when the file names it, the encoder's
    std::string note;           // why a loop of it may be heard at its seam; empty for a clip as long as its source
};
[[nodiscard]] bool probe_mp3(std::span<const std::uint8_t> bytes, Mp3Info& out, std::string& error);

// Parsed WAV chunk layout for windowed or streaming decode directly from a mapped file.
struct WavLayout {
    std::uint32_t sample_rate = 0;
    std::uint16_t channels = 0;
    std::uint16_t bits = 0;
    std::uint16_t format = 0;  // 1 PCM, 3 IEEE float
    std::size_t data_offset = 0;
    std::size_t data_bytes = 0;
    std::uint64_t frames = 0;
};
// The cue markers of a WAV file (`cue ` and its labels), in the order of their frames; empty for another file.
struct WavMarker { std::uint64_t frame = 0; std::string label; };
[[nodiscard]] std::vector<WavMarker> wav_markers(std::span<const std::uint8_t> bytes);
[[nodiscard]] bool parse_wav_layout(std::span<const std::uint8_t> bytes, WavLayout& out, std::string& error);
// Decodes up to `max_frames` starting at `start_frame` into `out` (`out_channels` 1 or 2, downmixing >2ch and sanitising non-finite samples).
[[nodiscard]] std::uint32_t decode_wav_frames(std::span<const std::uint8_t> bytes, const WavLayout& layout, std::uint64_t start_frame,
                                              std::uint32_t max_frames, float* out, std::uint32_t out_channels) noexcept;
// One channel of the file as mono: a bed's part.
[[nodiscard]] std::uint32_t decode_wav_channel(std::span<const std::uint8_t> bytes, const WavLayout& layout, std::uint64_t start_frame,
                                               std::uint32_t max_frames, float* out, std::uint32_t channel) noexcept;

// Streaming Ogg Vorbis decoder over read-only memory (such as platform::MappedFile); owns one stb_vorbis instance and heap scratch.
class VorbisStream {
public:
    VorbisStream() = default;
    ~VorbisStream();
    VorbisStream(VorbisStream&& o) noexcept;
    VorbisStream& operator=(VorbisStream&& o) noexcept;
    VorbisStream(const VorbisStream&) = delete;
    VorbisStream& operator=(const VorbisStream&) = delete;

    [[nodiscard]] bool open(std::span<const std::uint8_t> bytes, std::string& error);
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept { return impl_ != nullptr; }
    [[nodiscard]] std::uint32_t sample_rate() const noexcept { return sample_rate_; }
    [[nodiscard]] std::uint16_t channels() const noexcept { return channels_; }
    [[nodiscard]] std::uint64_t frames() const noexcept { return frames_; }
    [[nodiscard]] bool seek(std::uint64_t frame) noexcept;
    // Reads up to `max_frames` into `out` (`out_channels` 1 or 2, downmixing >2ch and sanitising non-finite samples); 0 at EOF.
    [[nodiscard]] std::uint32_t read(float* out, std::uint32_t max_frames, std::uint32_t out_channels);
    // One channel of the file (WAVE order) as mono: a bed's part; 0 at EOF.
    [[nodiscard]] std::uint32_t read_channel(float* out, std::uint32_t max_frames, std::uint32_t channel);

private:
    void* impl_ = nullptr;
    std::uint32_t sample_rate_ = 0;
    std::uint16_t channels_ = 0;
    std::uint64_t frames_ = 0;
    std::vector<float> scratch_;
};

// The intermediate on disk: "JAGEAUD1" + rate + channels + frames + float samples.
[[nodiscard]] std::vector<std::uint8_t> serialize_audio(const AudioClip& clip);
[[nodiscard]] bool deserialize_audio(std::span<const std::uint8_t> bytes, AudioClip& out);

// Derivations: PCM16 or IMA ADPCM effects, Opus music and voice (48 kHz, 20 ms packets, 16-bit length prefix).
enum class AudioFormat : std::uint8_t { Pcm16, AdpcmIma, Float32, Opus };
struct AudioTarget { AudioFormat format = AudioFormat::Pcm16; std::uint32_t sample_rate = 0; /* 0: keep */ std::uint32_t bitrate = 96000; /* Opus bits per second */ };
inline constexpr std::uint32_t kAdpcmSeekFrames = 1024;  // frames between the ADPCM decoder states a blob carries
struct ImaSeek { std::int16_t predictor = 0; std::uint8_t index = 0; };
struct AudioBlob {
    AudioFormat format = AudioFormat::Pcm16;
    std::uint32_t sample_rate = 0;
    std::uint16_t channels = 0;
    std::uint32_t frames = 0;
    std::vector<std::uint8_t> bytes;
    std::vector<ImaSeek> seek;  // ADPCM: every channel's decoder state before each kAdpcmSeekFrames-th frame, channel by channel
};
// A bed's bytes are one mono blob per channel, each behind its 32-bit byte count, so every channel decodes by itself.
[[nodiscard]] bool split_bed_blob(const AudioBlob& bed, std::vector<AudioBlob>& parts, std::string& error);
[[nodiscard]] std::vector<std::uint8_t> serialize_audio_blob(const AudioBlob& blob);
[[nodiscard]] bool deserialize_audio_blob(std::span<const std::uint8_t> bytes, AudioBlob& out);
[[nodiscard]] bool encode_audio(const AudioClip& clip, const AudioTarget& target, AudioBlob& out, std::string& error);
// The most interleaved samples a blob decodes to: the limit of FLAC and Vorbis.
inline constexpr std::size_t kMaxAudioBlobSamples = std::size_t{1} << 30;
[[nodiscard]] bool decode_audio_blob(const AudioBlob& blob, AudioClip& out, std::string& error, std::size_t max_samples = kMaxAudioBlobSamples);
constexpr std::uint32_t kAudioEncoderVersion = 4;  // 4: JAGESND2, the ADPCM seek states in the blob
[[nodiscard]] core::Sha256 audio_derivation_key(const core::Sha256& intermediate_hash, const AudioTarget& target);
[[nodiscard]] bool derive_audio(DerivationCache& cache, const AudioClip& clip, const core::Sha256& intermediate_hash, const AudioTarget& target, AudioBlob& out, std::string& error);
// Linear resampling for the rate ladder (the mixer resamples at play time; this is for memory budgets).
[[nodiscard]] AudioClip resample(const AudioClip& clip, std::uint32_t rate);

}  // namespace jage::assets

JAGE_FP_STRICT_END
