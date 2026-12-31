#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>

#include "jage/assets/assets.hpp"
#include "jage/assets/audio.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace a = jage::assets;
namespace p = jage::platform;

namespace {
std::string fixtures() { std::string d; if (p::get_env("JAGE_ASSETS_FIXTURES", d)) return d; return p::normalize(p::join(p::executable_directory(), "../../../engine/assets/tests/fixtures")); }
bool load_clip(const char* name, a::AudioClip& clip) {
    std::vector<std::uint8_t> bytes;
    std::string error;
    if (!p::read_file(p::join(p::join(fixtures(), "audio"), name), bytes)) { std::printf("    missing %s\n", name); return false; }
    if (!a::decode_audio(bytes, clip, error)) { std::printf("    %s: %s\n", name, error.c_str()); return false; }
    return true;
}
// the fixtures are 0.25 s sines: 440 Hz left, 660 Hz right, amplitude 0.5
double max_error_vs_sine(const a::AudioClip& c, std::size_t skip_frames = 0) {
    double worst = 0;
    for (std::size_t f = skip_frames; f < c.frames() - skip_frames; ++f) for (std::uint16_t ch = 0; ch < c.channels; ++ch) {
        const double expect = std::sin(2.0 * 3.14159265358979 * (ch == 0 ? 440.0 : 660.0) * static_cast<double>(f) / c.sample_rate) * 0.5;
        worst = std::max(worst, std::fabs(expect - static_cast<double>(c.samples[f * c.channels + ch])));
    }
    return worst;
}
double snr_db(const a::AudioClip& ref, const a::AudioClip& test) {
    double sig = 0, noise = 0;
    const std::size_t n = std::min(ref.samples.size(), test.samples.size());
    for (std::size_t i = 0; i < n; ++i) { const double r = static_cast<double>(ref.samples[i]), t = static_cast<double>(test.samples[i]); sig += r * r; noise += (r - t) * (r - t); }
    return noise == 0 ? 120.0 : 10.0 * std::log10(sig / noise);
}
}  // namespace

JAGE_TEST(wav, every_sample_width_and_float) {
    a::AudioClip c;
    JAGE_CHECK(load_clip("tone16.wav", c) && c.sample_rate == 44100 && c.channels == 2 && c.frames() == 11025 && max_error_vs_sine(c) < 0.001);
    JAGE_CHECK(load_clip("tone8.wav", c) && c.sample_rate == 22050 && c.channels == 1 && max_error_vs_sine(c) < 0.02);  // 8-bit quantisation
    JAGE_CHECK(load_clip("tone24.wav", c) && c.sample_rate == 48000 && c.channels == 2 && max_error_vs_sine(c) < 0.0001);
    JAGE_CHECK(load_clip("tone32.wav", c) && c.channels == 1 && max_error_vs_sine(c) < 0.0001);
    JAGE_CHECK(load_clip("tonef32.wav", c) && c.channels == 2 && max_error_vs_sine(c) < 0.001);
    // the float reference written by ffmpeg matches our decode of the same file
    std::vector<std::uint8_t> ref;
    JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "audio"), "tone16.f32"), ref) && load_clip("tone16.wav", c) && ref.size() == c.samples.size() * 4);
    double worst = 0;
    for (std::size_t i = 0; i < c.samples.size(); ++i) { float v; std::memcpy(&v, ref.data() + i * 4, 4); worst = std::max(worst, static_cast<double>(std::fabs(v - c.samples[i]))); }
    JAGE_CHECK(worst < 0.0001);
    // our writer round-trips in 16-bit and float
    std::string error;
    a::AudioClip back;
    JAGE_CHECK(a::decode_wav(a::encode_wav(c, 16), back, error) && back.frames() == c.frames() && snr_db(c, back) > 80);
    JAGE_CHECK(a::decode_wav(a::encode_wav(c, 32), back, error) && back.samples == c.samples);
}

JAGE_TEST(flac, stereo_16_and_24_bit_decode_losslessly) {
    a::AudioClip f, w;
    JAGE_CHECK(load_clip("tone.flac", f) && load_clip("tone16.wav", w));
    JAGE_CHECK(f.sample_rate == 44100 && f.channels == 2 && f.frames() == w.frames());
    double worst = 0;
    for (std::size_t i = 0; i < std::min(f.samples.size(), w.samples.size()); ++i) worst = std::max(worst, static_cast<double>(std::fabs(f.samples[i] - w.samples[i])));
    std::printf("    flac 16-bit max difference %.6f\n", worst);
    JAGE_CHECK(worst < 1e-6);
    a::AudioClip f24, w24;
    JAGE_CHECK(load_clip("tone24.flac", f24) && load_clip("tone24.wav", w24) && f24.frames() == w24.frames() && f24.channels == 2);
    worst = 0;
    for (std::size_t i = 0; i < std::min(f24.samples.size(), w24.samples.size()); ++i) worst = std::max(worst, static_cast<double>(std::fabs(f24.samples[i] - w24.samples[i])));
    std::printf("    flac 24-bit max difference %.7f\n", worst);
    JAGE_CHECK(worst < 1e-6);
}

namespace {
// "fLaC", one STREAMINFO of `info_len` bytes (34 is whole), then `frames`
std::vector<std::uint8_t> flac_bytes(const std::vector<std::uint8_t>& frames, int channels = 1, std::uint64_t total = 0, std::uint8_t info_len = 34) {
    std::vector<std::uint8_t> b{'f', 'L', 'a', 'C', 0x80, 0, 0, info_len, 0x10, 0, 0x10, 0, 0, 0, 0, 0, 0, 0};
    const std::uint64_t v = std::uint64_t{44100} << 44 | static_cast<std::uint64_t>(channels - 1) << 41 | std::uint64_t{15} << 36 | total;
    for (int i = 7; i >= 0; --i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    b.resize(8 + std::size_t{info_len}, 0);
    b.insert(b.end(), frames.begin(), frames.end());
    return b;
}
// a bit string, most significant bit first, padded with zeros to whole bytes
std::vector<std::uint8_t> bits(const std::string& s) {
    std::vector<std::uint8_t> out((s.size() + 7) / 8, 0);
    for (std::size_t i = 0; i < s.size(); ++i) if (s[i] == '1') out[i / 8] = static_cast<std::uint8_t>(out[i / 8] | 0x80u >> (i % 8));
    return out;
}
// a frame header of one channel and `block` samples (8-bit block size code), frame number 0, a zero CRC
std::string flac_frame_header(std::uint32_t block) {
    std::string h = "11111111111110" "0" "0" "0110" "0000" "0000" "000" "0" "00000000";
    for (int i = 7; i >= 0; --i) h += (((block - 1) >> i) & 1u) != 0 ? '1' : '0';
    return h + "00000000";
}
std::string flac_refusal(const std::vector<std::uint8_t>& bytes) {
    a::AudioClip clip;
    std::string error;
    return a::decode_flac(bytes, clip, error) ? std::string("decoded") : error;
}
}  // namespace

JAGE_TEST(flac, flac_predictor_order_above_the_block_size_is_refused) {
    // block 1 with fixed order 4 and LPC order 32: the warm-up samples alone are 4 and 32 samples
    const std::string fixed4 = "0" "001100" "0" + std::string(4 * 16, '1'), lpc32 = "0" "111111" "0" + std::string(32 * 16, '1');
    JAGE_CHECK(flac_refusal(flac_bytes(bits(flac_frame_header(1) + fixed4 + std::string(64, '0')))) == "flac: predictor order above the block size");
    JAGE_CHECK(flac_refusal(flac_bytes(bits(flac_frame_header(1) + lpc32 + std::string(64, '0')))) == "flac: predictor order above the block size");
    JAGE_CHECK(flac_refusal(flac_bytes(bits(flac_frame_header(31) + lpc32 + std::string(64, '0')))) == "flac: predictor order above the block size");
    JAGE_CHECK(flac_refusal(flac_bytes(bits(flac_frame_header(32) + lpc32 + std::string(64, '0')))) != "flac: predictor order above the block size");
}

JAGE_TEST(flac, flac_wasted_bits_past_the_end_of_the_file_fail) {
    // the wasted-bits flag, then zeros to the end of the file
    const std::vector<std::uint8_t> hang = flac_bytes({0xFF, 0xF8, 0x10, 0x00, 0x00, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 0});
    JAGE_CHECK(flac_refusal(hang) == "flac: truncated frame");
    // a wasted count of the sample size: 16 of 16 bits
    const std::vector<std::uint8_t> all_wasted = flac_bytes({0xFF, 0xF8, 0x10, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF});
    JAGE_CHECK(flac_refusal(all_wasted) == "flac: wasted bits of the sample size or more");
}

JAGE_TEST(flac, flac_streaminfo_shorter_than_its_fields_is_refused) {
    JAGE_CHECK(flac_refusal(flac_bytes(std::vector<std::uint8_t>(24, 0), 1, 0, 18)) == "flac: STREAMINFO shorter than 34 bytes");
    // a sample count within the decode limit sizes nothing: the buffer grows with what the frames hold
    a::AudioClip clip;
    std::string error;
    JAGE_CHECK(a::decode_flac(flac_bytes({}, 8, std::uint64_t{1} << 27), clip, error) && clip.samples.empty() && clip.samples.capacity() < (1u << 20));
}

JAGE_TEST(flac, flac_stream_decoding_to_more_than_the_limit_is_refused) {
    // 30 frames of 65536 samples, each a 13-byte constant subframe: 390 bytes for 1966080 samples
    const std::string header = "11111111111110" "0" "0" "0111" "0000" "0000" "000" "0" "00000000" "1111111111111111" "00000000";
    std::string stream;
    for (int f = 0; f < 30; ++f) stream += header + "0" "000000" "0" "0000000000000001" + std::string(16, '0');
    const std::vector<std::uint8_t> bytes = flac_bytes(bits(stream));
    a::AudioClip clip;
    std::string error;
    JAGE_CHECK(!a::decode_flac(bytes, clip, error, 1000000) && error == "flac: more than 1000000 samples, the decode limit" && clip.samples.size() <= 1000000);
    JAGE_CHECK(a::decode_flac(bytes, clip, error) && clip.samples.size() == 1966080);
    // a sample count above the default limit is refused before a frame is read
    JAGE_CHECK(flac_refusal(flac_bytes({}, 8, (std::uint64_t{1} << 36) - 1)) == "flac: more than " + std::to_string(a::kMaxFlacSamples) + " samples, the decode limit");
}

JAGE_TEST(vorbis, ogg_decodes_the_tone_within_codec_tolerance) {
    a::AudioClip c, w;
    JAGE_CHECK(load_clip("tone.ogg", c) && load_clip("tone16.wav", w));
    JAGE_CHECK(c.sample_rate == 44100 && c.channels == 2);
    JAGE_CHECK(c.frames() > w.frames() - 256 && c.frames() < w.frames() + 256);
    // compare the steady middle of the tone (codec pre-echo at the edges)
    double worst = 0;
    for (std::size_t f = 2000; f < 9000 && f < c.frames(); ++f) for (int ch = 0; ch < 2; ++ch) {
        const double expect = std::sin(2.0 * 3.14159265358979 * (ch == 0 ? 440.0 : 660.0) * static_cast<double>(f) / 44100.0) * 0.5;
        worst = std::max(worst, std::fabs(expect - static_cast<double>(c.samples[f * 2 + static_cast<std::size_t>(ch)])));
    }
    std::printf("    vorbis max deviation %.4f\n", worst);
    JAGE_CHECK(worst < 0.05);
}

namespace {
// one Ogg page that holds one packet of fewer than 255 bytes (the stream's pages are not checksummed by the reader)
std::vector<std::uint8_t> ogg_page(std::uint8_t type, std::uint32_t sequence, const std::vector<std::uint8_t>& packet) {
    std::vector<std::uint8_t> b = {'O', 'g', 'g', 'S', 0, type, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0};
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(sequence >> (8 * i)));
    b.insert(b.end(), {0, 0, 0, 0, 1, static_cast<std::uint8_t>(packet.size())});
    b.insert(b.end(), packet.begin(), packet.end());
    return b;
}
}  // namespace

JAGE_TEST(vorbis, a_comment_header_that_names_two_billion_bytes_is_not_read) {
    // a stereo 44.1 kHz identification header, then a comment header whose vendor string claims 0x7FFFFFF0 bytes
    std::vector<std::uint8_t> id = {1, 'v', 'o', 'r', 'b', 'i', 's', 0, 0, 0, 0, 2, 0x44, 0xAC, 0, 0};  // type, "vorbis", version, channels, rate
    id.insert(id.end(), {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xB8, 1});                                  // three bitrates, block sizes 256 and 2048, framing flag
    JAGE_CHECK(id.size() == 30);
    std::vector<std::uint8_t> stream = ogg_page(2, 0, id);
    const std::vector<std::uint8_t> comment = ogg_page(0, 1, {3, 'v', 'o', 'r', 'b', 'i', 's', 0xF0, 0xFF, 0xFF, 0x7F});
    stream.insert(stream.end(), comment.begin(), comment.end());
    jage::test::timing_bound("assets.audio vorbis comment of 2 GiB claimed", jage::test::Bound::Below, 1.0, "s", [&] {
        a::AudioClip clip;
        std::string error;
        const auto start = std::chrono::steady_clock::now();
        JAGE_CHECK(!a::decode_vorbis(stream, clip, error));
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    });
}

JAGE_TEST(vorbis, a_stream_past_the_decode_limit_and_a_span_past_two_gib_are_refused) {
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "audio"), "tone.ogg"), bytes));
    a::AudioClip clip;
    std::string error;
    JAGE_CHECK(!a::decode_vorbis(bytes, clip, error, 5000) && error == "vorbis: more than 5000 samples, the decode limit" && clip.samples.empty());
    JAGE_CHECK(a::decode_vorbis(bytes, clip, error) && clip.channels == 2 && !clip.samples.empty());
    // a length that does not fit stb_vorbis's int is refused before a byte is read
    const std::uint8_t one = 'O';
    JAGE_CHECK(!a::decode_vorbis(std::span<const std::uint8_t>(&one, std::size_t{0x80000000u}), clip, error) && error == "vorbis: larger than 2 GiB");
}

// Bug: a codebook of 7 values was read as one of 8, because the portable pow(8, 1) is 7.999, and the file was refused.
JAGE_TEST(vorbis, a_codebook_one_entry_below_a_whole_power_is_read) {
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "audio"), "five_one.ogg"), bytes));
    a::AudioClip clip;
    std::string error;
    JAGE_CHECK(a::decode_vorbis(bytes, clip, error) && clip.channels == 6 && clip.sample_rate == 48000 && clip.frames() == 19200);
    a::VorbisStream stream;
    JAGE_CHECK(stream.open(bytes, error) && stream.channels() == 6 && stream.frames() == 19200);
    if (!error.empty()) std::printf("    %s\n", error.c_str());
}

// The references are mpg123's: `lame -b 192 -h tone16.wav tone.mp3`, then `mpg123 --gapless -e f32 -s tone.mp3`.
JAGE_TEST(mp3, a_file_with_a_lame_header_is_as_long_as_its_source_and_equals_the_reference_decode) {
    a::AudioClip c, w;
    JAGE_CHECK(load_clip("tone.mp3", c) && load_clip("tone16.wav", w));
    JAGE_CHECK(c.sample_rate == 44100 && c.channels == 2 && c.frames() == w.frames());
    std::vector<std::uint8_t> bytes, ref;
    JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "audio"), "tone_mp3.f32"), ref) && ref.size() == c.samples.size() * 4);
    double worst = 0;
    for (std::size_t i = 0; i < c.samples.size() && i * 4 + 4 <= ref.size(); ++i) { float v; std::memcpy(&v, ref.data() + i * 4, 4); worst = std::max(worst, static_cast<double>(std::fabs(v - c.samples[i]))); }
    // the source is a loop of whole periods, so a clip that starts or ends elsewhere is far from the sine at its seam
    const double from_sine = max_error_vs_sine(c);
    std::printf("    mp3: at most %.7f from mpg123's decode, %.4f from the source's sine\n", worst, from_sine);
    JAGE_CHECK(worst < 2.0 / 16384);  // two decoders within ISO 11172-4's 2^-14 of the exact decode
    JAGE_CHECK(from_sine < 0.02);
    a::Mp3Info info;
    std::string error;
    JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "audio"), "tone.mp3"), bytes) && a::probe_mp3(bytes, info, error));
    JAGE_CHECK(info.frames == 11025 && info.skipped == 576 + 529 && info.note.empty());
    // a cover and a title around the stream, with bytes that look like a frame's start, change nothing
    std::vector<std::uint8_t> tagged = {'I', 'D', '3', 4, 0, 0, 0, 0, 2, 0};  // 256 bytes follow
    for (int i = 0; i < 128; ++i) tagged.insert(tagged.end(), {0xFF, 0xFB});
    tagged.insert(tagged.end(), bytes.begin(), bytes.end());
    tagged.insert(tagged.end(), {'T', 'A', 'G'});
    tagged.resize(tagged.size() + 125, ' ');
    a::AudioClip same;
    JAGE_CHECK(a::decode_audio(tagged, same, error) && same.samples == c.samples);
}

JAGE_TEST(mp3, the_header_of_a_mono_file_with_checksums_is_found) {
    a::AudioClip c;
    JAGE_CHECK(load_clip("tone_mono_crc.mp3", c) && c.sample_rate == 22050 && c.channels == 1 && c.frames() == 5512);
    const double middle = max_error_vs_sine(c, 800);
    std::printf("    mp3 mono with checksums: at most %.4f from the sine\n", middle);
    JAGE_CHECK(middle < 0.05);  // one sample beside the source's start is 0.06
}

JAGE_TEST(mp3, a_file_whose_header_cannot_be_used_keeps_its_sound_and_says_why) {
    std::string error;
    a::Mp3Info info;
    a::AudioClip c;
    std::vector<std::uint8_t> plain, bytes;
    JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "audio"), "tone_plain.mp3"), plain) && p::read_file(p::join(p::join(fixtures(), "audio"), "tone.mp3"), bytes));
    // 12 frames of 576 without a header: the decoder's own delay goes, the encoder's silence stays
    JAGE_CHECK(a::probe_mp3(plain, info, error) && info.frames == 12 * 576 - 529 && info.skipped == 529 && info.note.starts_with("mp3: no LAME header"));
    JAGE_CHECK(a::decode_mp3(plain, c, error) && c.frames() == info.frames && error.empty());
    // the last frame lost: 10 of 11
    JAGE_CHECK(a::probe_mp3(std::span(bytes).first(bytes.size() - 100), info, error) && info.frames == 10 * 1152 - 1105 && info.note.starts_with("mp3: its header names 11 frames and the file holds 10"));
    // the header's 24 bits of delay and padding, behind the encoder's name at byte 156
    std::vector<std::uint8_t> edited = bytes;
    edited[178] = 0x00;
    edited[179] = 0x10;
    JAGE_CHECK(a::probe_mp3(edited, info, error) && info.frames == 11 * 1152 - 1105 && info.note.find("last 513 samples are missing") != std::string::npos);
    edited[178] = 0x0F;
    edited[179] = 0xFF;
    JAGE_CHECK(a::probe_mp3(std::span(edited).first(3 * 627), info, error) && info.note.find("the file holds 2") != std::string::npos);
    edited[177] = 0xFF;
    JAGE_CHECK(a::probe_mp3(std::span(edited).first(3 * 627), info, error) && info.frames == 2 * 1152 - 529 && info.note.find("a delay longer than the file") != std::string::npos);
    JAGE_CHECK(a::decode_mp3(std::span(edited).first(3 * 627), c, error) && c.frames() == info.frames);
}

JAGE_TEST(mp3, a_stream_past_the_limits_or_without_a_frame_is_refused) {
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "audio"), "tone.mp3"), bytes));
    a::AudioClip c;
    std::string error;
    JAGE_CHECK(!a::decode_mp3(bytes, c, error, 5000) && error == "mp3: more than 5000 samples, the decode limit" && c.samples.empty());
    const std::uint8_t one = 0xFF;
    JAGE_CHECK(!a::decode_mp3(std::span<const std::uint8_t>(&one, std::size_t{0x80000000u}), c, error) && error == "mp3: larger than 2 GiB");
    std::vector<std::uint8_t> empty = {'I', 'D', '3', 4, 0, 0, 0, 0, 0, 4, 0, 0, 0, 0, 0xFF, 0xFB, 0x90, 0x64};
    JAGE_CHECK(!a::decode_audio(empty, c, error) && error == "mp3: no layer III frame");
    // two files joined: the second one's frames were passed over without a word
    std::vector<std::uint8_t> joined = bytes, slower;
    JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "audio"), "tone_plain.mp3"), slower));
    joined.insert(joined.end(), slower.begin(), slower.end());
    JAGE_CHECK(!a::decode_mp3(joined, c, error) && error == "mp3: the sample rate changes from 44100 to 22050 Hz inside the file");
    // the last frame's header says mono in a stereo stream
    JAGE_CHECK(bytes[6895] == 0xFF && bytes[6896] == 0xFB);
    bytes[6898] = static_cast<std::uint8_t>(bytes[6898] | 0xC0);
    JAGE_CHECK(!a::decode_mp3(bytes, c, error) && error == "mp3: frame 10 changes the channel count");
}

JAGE_TEST(audio_derive, pcm_adpcm_resample_and_cache) {
    a::AudioClip c;
    JAGE_CHECK(load_clip("tone16.wav", c));
    a::AudioBlob blob;
    std::string error;
    a::AudioTarget t;
    t.format = a::AudioFormat::Pcm16;
    JAGE_CHECK(a::encode_audio(c, t, blob, error) && blob.bytes.size() == c.samples.size() * 2);
    a::AudioClip back;
    JAGE_CHECK(a::decode_audio_blob(blob, back, error) && snr_db(c, back) > 80);
    t.format = a::AudioFormat::AdpcmIma;
    JAGE_CHECK(a::encode_audio(c, t, blob, error) && blob.bytes.size() == c.samples.size() / 2);
    JAGE_CHECK(a::decode_audio_blob(blob, back, error) && back.frames() == c.frames());
    const double adpcm = snr_db(c, back);
    std::printf("    adpcm snr %.1f dB\n", adpcm);
    JAGE_CHECK(adpcm > 25);
    t.format = a::AudioFormat::Pcm16;
    t.sample_rate = 22050;
    JAGE_CHECK(a::encode_audio(c, t, blob, error) && blob.sample_rate == 22050 && blob.frames == c.frames() / 2);
    JAGE_CHECK(a::decode_audio_blob(blob, back, error) && max_error_vs_sine(back, 4) < 0.02);
    const jage::test::TempDir dir_tmp_1("audio-derive", false);
    const std::string& dir = dir_tmp_1.path();
    a::DerivationCache cache(dir);
    const jage::core::Sha256 h = jage::core::sha256(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(c.samples.data()), c.samples.size() * 4));
    a::AudioBlob d1, d2;
    JAGE_CHECK(a::derive_audio(cache, c, h, t, d1, error) && a::derive_audio(cache, c, h, t, d2, error) && cache.hits() == 1 && d1.bytes == d2.bytes);
    JAGE_CHECK(a::serialize_audio_blob(d1) == a::serialize_audio_blob(d2));
    a::AudioClip s;
    JAGE_CHECK(a::deserialize_audio(a::serialize_audio(c), s) && s.samples == c.samples && s.sample_rate == c.sample_rate);
    (void)p::remove_directory(dir);
}

JAGE_TEST(opus, stream_round_trip_keeps_the_tone) {
    a::AudioClip c;
    JAGE_CHECK(load_clip("tone16.wav", c));
    a::AudioTarget t;
    t.format = a::AudioFormat::Opus;
    t.bitrate = 96000;
    a::AudioBlob blob;
    std::string error;
    JAGE_CHECK(a::encode_audio(c, t, blob, error) && blob.sample_rate == 48000 && blob.channels == 2 && blob.bytes.size() < c.samples.size() * 2 / 4);
    a::AudioClip back;
    JAGE_CHECK(a::decode_audio_blob(blob, back, error) && back.sample_rate == 48000 && back.frames() == blob.frames);
    // compare the steady middle against the sine at 48 kHz (codec pre-skip and pre-echo at the start)
    double worst = 0;
    for (std::size_t f = 6000; f + 2000 < back.frames(); ++f) for (int ch = 0; ch < 2; ++ch) {
        const double expect = std::sin(2.0 * 3.14159265358979 * (ch == 0 ? 440.0 : 660.0) * static_cast<double>(f) / 48000.0) * 0.5;
        worst = std::max(worst, std::fabs(expect - static_cast<double>(back.samples[f * 2 + static_cast<std::size_t>(ch)])));
    }
    std::printf("    opus max deviation %.4f, %zu bytes for %.2f s\n", worst, blob.bytes.size(), c.seconds());
    JAGE_CHECK(worst < 0.08);
}

JAGE_TEST(audio_db, clips_import_with_metadata) {
    jage::jobs::start();
    const jage::test::TempDir root_tmp_2("assets-audio", false);
    const std::string& root = root_tmp_2.path();
    JAGE_CHECK(p::create_directories(p::join(root, "assets/sfx")));
    for (const char* f : {"tone16.wav", "tone.flac", "tone.ogg", "tone.mp3", "tone_plain.mp3"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "audio"), f), bytes) && p::write_file(p::join(p::join(root, "assets/sfx"), f), bytes));
    }
    a::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    for (const char* f : {"sfx/tone16.wav", "sfx/tone.flac", "sfx/tone.ogg", "sfx/tone.mp3"}) {
        const auto r = db.find_path(f);
        JAGE_CHECK(r != nullptr && r->imported && r->kind == a::Kind::Audio && r->metadata.find("sample_rate")->as_int() == 44100 && r->metadata.find("channels")->as_int() == 2 && r->metadata.find("warnings") == nullptr);
    }
    // an MP3 without its encoder's delay imports, and the project's issues say what that means for a loop
    const auto plain = db.find_path("sfx/tone_plain.mp3");
    JAGE_CHECK(plain != nullptr && plain->imported && plain->metadata.find("sample_rate")->as_int() == 22050 && plain->metadata.find("warnings") != nullptr);
    std::size_t said = 0;
    for (const a::Issue& i : db.issues()) if (i.path == "sfx/tone_plain.mp3" && i.reason.starts_with("mp3: no LAME header")) ++said;
    JAGE_CHECK(said == 1);
    (void)p::remove_directory(root);
    jage::jobs::stop();
}

JAGE_TEST(wav, layout_windowed_decode_extensible_guid_and_non_finite_sanitization) {
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "audio"), "tone16.wav"), bytes));
    a::AudioClip full;
    std::string error;
    JAGE_CHECK(a::decode_wav(bytes, full, error));
    a::WavLayout layout;
    JAGE_CHECK(a::parse_wav_layout(bytes, layout, error));
    JAGE_CHECK(layout.sample_rate == full.sample_rate && layout.channels == full.channels && layout.frames == full.frames());
    std::vector<float> window(1024u * 2u, 0.0f);
    JAGE_CHECK(a::decode_wav_frames(bytes, layout, 2000, 1024, window.data(), 2) == 1024);
    for (std::size_t i = 0; i < window.size(); ++i) JAGE_CHECK(std::fabs(window[i] - full.samples[2000u * 2u + i]) < 1e-6f);

    // WAVE_FORMAT_EXTENSIBLE: valid 16-byte PCM subtype GUID succeeds, a mutated tail byte is refused
    auto make_extensible_wav = [](std::uint8_t tail_byte) {
        std::vector<std::uint8_t> w;
        auto push_u16 = [&](std::uint16_t v) { w.push_back(static_cast<std::uint8_t>(v)); w.push_back(static_cast<std::uint8_t>(v >> 8)); };
        auto push_u32 = [&](std::uint32_t v) { for (int i = 0; i < 4; ++i) w.push_back(static_cast<std::uint8_t>(v >> (8 * i))); };
        w.insert(w.end(), {'R', 'I', 'F', 'F'});
        push_u32(4u + 8u + 40u + 8u + 8u);
        w.insert(w.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
        push_u32(40);
        push_u16(0xFFFE);
        push_u16(1);
        push_u32(48000);
        push_u32(96000);
        push_u16(2);
        push_u16(16);
        push_u16(22);
        push_u16(16);
        push_u32(4);
        const std::uint8_t guid[16] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, tail_byte};
        w.insert(w.end(), guid, guid + 16);
        w.insert(w.end(), {'d', 'a', 't', 'a'});
        push_u32(8);
        for (int i = 0; i < 4; ++i) push_u16(static_cast<std::uint16_t>(i * 4000));
        return w;
    };
    a::AudioClip ext_clip;
    JAGE_CHECK(a::decode_wav(make_extensible_wav(0x71), ext_clip, error) && ext_clip.frames() == 4);
    JAGE_CHECK(!a::decode_wav(make_extensible_wav(0x72), ext_clip, error) && error.find("unsupported") != std::string::npos);

    // 32-bit and 64-bit IEEE float WAV with NaN, Inf, and extreme finite values (> 64.0) decode to safe finite samples only
    std::vector<std::uint8_t> f32 = a::encode_wav(full, 32);
    a::WavLayout f32_layout;
    JAGE_CHECK(a::parse_wav_layout(f32, f32_layout, error));
    const float bad_f[5] = {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(), 3.0e38f, -3.0e38f};
    std::memcpy(f32.data() + f32_layout.data_offset, bad_f, sizeof(bad_f));
    a::AudioClip clean32;
    JAGE_CHECK(a::decode_wav(f32, clean32, error));
    for (int i = 0; i < 5; ++i) JAGE_CHECK(clean32.samples[static_cast<std::size_t>(i)] == 0.0f);

    std::vector<std::uint8_t> f64;
    auto push_u16 = [&](std::uint16_t v) { f64.push_back(static_cast<std::uint8_t>(v)); f64.push_back(static_cast<std::uint8_t>(v >> 8)); };
    auto push_u32 = [&](std::uint32_t v) { for (int i = 0; i < 4; ++i) f64.push_back(static_cast<std::uint8_t>(v >> (8 * i))); };
    f64.insert(f64.end(), {'R', 'I', 'F', 'F'});
    push_u32(4u + 24u + 8u + 40u);
    f64.insert(f64.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    push_u32(16);
    push_u16(3);
    push_u16(1);
    push_u32(48000);
    push_u32(48000 * 8);
    push_u16(8);
    push_u16(64);
    f64.insert(f64.end(), {'d', 'a', 't', 'a'});
    push_u32(40);
    const double vals[5] = {0.25, std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(), 1e300, -3.0e38};
    const auto* raw = reinterpret_cast<const std::uint8_t*>(vals);
    f64.insert(f64.end(), raw, raw + sizeof(vals));
    a::AudioClip clean64;
    JAGE_CHECK(a::decode_wav(f64, clean64, error) && clean64.frames() == 5);
    JAGE_CHECK(std::fabs(clean64.samples[0] - 0.25f) < 1e-6f && clean64.samples[1] == 0.0f && clean64.samples[2] == 0.0f && clean64.samples[3] == 0.0f && clean64.samples[4] == 0.0f);

    // Channel remixing in decode_wav_frames: mono->stereo, 4ch->stereo downmix, stereo->mono, and invalid out_channels refusal
    a::AudioClip mono;
    mono.sample_rate = 48000;
    mono.channels = 1;
    mono.samples = {0.25f, -0.5f, 0.75f, -0.125f};
    const std::vector<std::uint8_t> mono_wav = a::encode_wav(mono, 32);
    a::WavLayout mono_layout;
    JAGE_CHECK(a::parse_wav_layout(mono_wav, mono_layout, error));
    float upmix[8]{};
    JAGE_CHECK(a::decode_wav_frames(mono_wav, mono_layout, 0, 4, upmix, 2) == 4);
    for (std::size_t f = 0; f < 4; ++f) JAGE_CHECK(std::fabs(upmix[f * 2] - mono.samples[f]) < 1e-6f && std::fabs(upmix[f * 2 + 1] - mono.samples[f]) < 1e-6f);
    JAGE_CHECK(a::decode_wav_frames(mono_wav, mono_layout, 0, 4, upmix, 3) == 0);

    a::AudioClip quad;
    quad.sample_rate = 48000;
    quad.channels = 4;
    quad.samples = {0.8f, 0.2f, 0.4f, 0.6f, -0.4f, 0.8f, 0.0f, -0.2f};
    const std::vector<std::uint8_t> quad_wav = a::encode_wav(quad, 32);
    a::WavLayout quad_layout;
    JAGE_CHECK(a::parse_wav_layout(quad_wav, quad_layout, error) && quad_layout.channels == 4 && quad_layout.frames == 2);
    float down2[4]{};
    JAGE_CHECK(a::decode_wav_frames(quad_wav, quad_layout, 0, 2, down2, 2) == 2);
    JAGE_CHECK(std::fabs(down2[0] - 0.6f) < 1e-6f && std::fabs(down2[1] - 0.4f) < 1e-6f);
    JAGE_CHECK(std::fabs(down2[2] - (-0.2f)) < 1e-6f && std::fabs(down2[3] - 0.3f) < 1e-6f);
    float down1[2]{};
    JAGE_CHECK(a::decode_wav_frames(quad_wav, quad_layout, 0, 2, down1, 1) == 2);
    JAGE_CHECK(std::fabs(down1[0] - 0.5f) < 1e-6f && std::fabs(down1[1] - 0.05f) < 1e-6f);
}

namespace {
// how loud `hz` is in one channel of an interleaved clip, over whole tenths of a second past the codec's first blocks
double tone_level(const a::AudioClip& clip, std::size_t channel, double hz) {
    double c = 0, s = 0;
    const std::size_t from = clip.sample_rate / 20, n = clip.sample_rate / 5;
    for (std::size_t i = from; i < from + n && i < clip.frames(); ++i) {
        const double v = static_cast<double>(clip.samples[i * clip.channels + channel]), w = 2 * 3.14159265358979323846 * hz * static_cast<double>(i) / clip.sample_rate;
        c += v * std::cos(w);
        s += v * std::sin(w);
    }
    return 2 * std::sqrt(c * c + s * s) / static_cast<double>(n);
}
}  // namespace

// Bug: Vorbis's own order (centre second, LFE last) was taken for WAVE's, and its folds sorted the channels by even and odd.
JAGE_TEST(vorbis, a_51_files_channels_come_in_wave_order) {
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "audio"), "five_one.ogg"), bytes));
    constexpr double kTones[6] = {300, 500, 700, 60, 900, 1100};  // front left and right, centre, LFE, surround left and right
    constexpr double kLevels[6] = {0.25, 0.25, 0.25, 0.304, 0.25, 0.25};  // as ffmpeg decodes the file
    a::AudioClip clip, one, pair;
    std::string error;
    JAGE_CHECK(a::decode_vorbis(bytes, clip, error) && clip.channels == 6 && clip.sample_rate == 48000);
    a::VorbisStream vs;
    JAGE_CHECK(vs.open(bytes, error) && vs.channels() == 6);
    const auto stream = [&](a::AudioClip& out, std::uint16_t channels, auto&& read) {
        out = a::AudioClip{};
        out.sample_rate = 48000;
        out.channels = channels;
        JAGE_CHECK(vs.seek(0));
        std::vector<float> chunk(std::size_t{256} * channels);
        while (const std::uint32_t got = read(chunk.data())) out.samples.insert(out.samples.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(got * channels));
    };
    for (std::uint32_t c = 0; c < 6; ++c) {
        stream(one, 1, [&](float* to) { return vs.read_channel(to, 256, c); });
        JAGE_CHECK(one.frames() == clip.frames());
        for (std::size_t t = 0; t < 6; ++t) {
            const double decoded = tone_level(clip, c, kTones[t]), streamed = tone_level(one, 0, kTones[t]), want = t == c ? kLevels[t] : 0.0;
            if (std::fabs(decoded - want) > 0.02 || std::fabs(streamed - want) > 0.02) std::printf("    channel %u at %.0f Hz: %.3f decoded, %.3f streamed\n", c, kTones[t], decoded, streamed);
            JAGE_CHECK(std::fabs(decoded - want) <= 0.02 && std::fabs(streamed - want) <= 0.02);
        }
    }
    // the stream's stereo fold: the centre on both sides, each surround on its own, no LFE
    stream(pair, 2, [&](float* to) { return vs.read(to, 256, 2); });
    for (std::uint32_t c = 0; c < 6; ++c) {
        const a::StereoShare share = a::stereo_share(6, c);
        JAGE_CHECK(std::fabs(tone_level(pair, 0, kTones[c]) - kLevels[c] * static_cast<double>(share.left)) <= 0.02 && std::fabs(tone_level(pair, 1, kTones[c]) - kLevels[c] * static_cast<double>(share.right)) <= 0.02);
    }
}

JAGE_TEST(wav, a_stereo_fold_puts_each_speaker_on_its_side_and_cannot_clip) {
    const float k = 0.70710678f;
    struct Share { float left, right; };
    const std::vector<std::vector<Share>> layouts{{{1, 1}}, {{1, 0}, {0, 1}}, {{1, 0}, {0, 1}, {k, k}}, {{1, 0}, {0, 1}, {1, 0}, {0, 1}}, {{1, 0}, {0, 1}, {k, k}, {k, 0}, {0, k}}, {{1, 0}, {0, 1}, {k, k}, {0, 0}, {k, 0}, {0, k}},
                                                {{1, 0}, {0, 1}, {k, k}, {0, 0}, {0.5f, 0.5f}, {k, 0}, {0, k}}, {{1, 0}, {0, 1}, {k, k}, {0, 0}, {k, 0}, {0, k}, {k, 0}, {0, k}}};
    for (std::uint32_t channels = 1; channels <= 8; ++channels) {
        const std::vector<Share>& want = layouts[channels - 1];
        float left = 0, right = 0;
        for (const Share& s : want) { left += s.left; right += s.right; }
        for (std::uint32_t c = 0; c < channels; ++c) {
            const a::StereoShare got = a::stereo_share(channels, c);
            JAGE_CHECK(std::fabs(got.left - want[c].left / left) < 1e-6f && std::fabs(got.right - want[c].right / right) < 1e-6f);
        }
        const a::StereoShare past = a::stereo_share(channels, channels);
        JAGE_CHECK(past.left == 0 && past.right == 0);
    }
    // one channel of a file by itself, and none past its last
    a::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 6;
    for (int f = 0; f < 8; ++f) for (int c = 0; c < 6; ++c) pcm.samples.push_back(static_cast<float>(f * 6 + c) / 64);
    const std::vector<std::uint8_t> wav = a::encode_wav(pcm, 32);
    a::WavLayout layout;
    std::string error;
    JAGE_CHECK(a::parse_wav_layout(wav, layout, error));
    float one[8]{};
    JAGE_CHECK(a::decode_wav_channel(wav, layout, 2, 8, one, 3) == 6 && one[0] == pcm.samples[2 * 6 + 3] && one[5] == pcm.samples[7 * 6 + 3]);
    JAGE_CHECK(a::decode_wav_channel(wav, layout, 0, 8, one, 6) == 0 && a::decode_wav_channel(wav, layout, 8, 8, one, 0) == 0);
}

JAGE_TEST(audio_derive, a_beds_channels_are_encoded_each_by_itself_and_come_back) {
    a::AudioClip pcm;
    pcm.sample_rate = 48000;
    std::string error;
    for (const std::uint16_t channels : {std::uint16_t{6}, std::uint16_t{8}}) {
        pcm.channels = channels;
        pcm.samples.assign(std::size_t{24000} * channels, 0.0f);
        for (std::size_t f = 0; f < 24000; ++f) for (std::size_t c = 0; c < channels; ++c) pcm.samples[f * channels + c] = static_cast<float>(0.2 * std::sin(2 * 3.14159265358979323846 * 200 * static_cast<double>(c + 1) * static_cast<double>(f) / 48000));
        for (const a::AudioFormat format : {a::AudioFormat::Pcm16, a::AudioFormat::Float32, a::AudioFormat::AdpcmIma, a::AudioFormat::Opus}) {
            a::AudioTarget target;
            target.format = format;
            a::AudioBlob blob, read;
            JAGE_CHECK(a::encode_audio(pcm, target, blob, error) && blob.channels == channels && blob.frames == 24000);
            JAGE_CHECK(a::deserialize_audio_blob(a::serialize_audio_blob(blob), read));
            std::vector<a::AudioBlob> parts;
            JAGE_CHECK(a::split_bed_blob(read, parts, error) && parts.size() == channels);
            a::AudioClip back;
            JAGE_CHECK(a::decode_audio_blob(read, back, error) && back.channels == channels && back.frames() == 24000);
            for (std::uint32_t c = 0; c < channels && back.frames() == 24000; ++c)
                for (std::uint32_t t = 0; t < channels; ++t) {
                    const double level = tone_level(back, c, 200.0 * (t + 1)), want = t == c ? 0.2 : 0.0;
                    if (std::fabs(level - want) > 0.02) std::printf("    format %d, channel %u at %u Hz: %.3f\n", static_cast<int>(format), c, 200 * (t + 1), level);
                    JAGE_CHECK(std::fabs(level - want) <= 0.02);
                }
        }
    }
}

JAGE_TEST(vorbis, vorbis_stream_reads_and_seeks_matching_decode_vorbis) {
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(p::join(fixtures(), "audio"), "tone.ogg"), bytes));
    a::AudioClip full;
    std::string error;
    JAGE_CHECK(a::decode_vorbis(bytes, full, error));

    a::VorbisStream vs;
    JAGE_CHECK(vs.open(bytes, error) && vs.is_open());
    JAGE_CHECK(vs.sample_rate() == full.sample_rate && vs.channels() == full.channels && vs.frames() == full.frames());
    std::vector<float> streamed;
    streamed.reserve(full.samples.size());
    std::vector<float> chunk(257u * 2u, 0.0f);
    for (;;) {
        const std::uint32_t got = vs.read(chunk.data(), 257, 2);
        if (got == 0) break;
        streamed.insert(streamed.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(got * 2u));
    }
    JAGE_CHECK(streamed.size() == full.samples.size());
    double worst = 0.0;
    for (std::size_t i = 0; i < streamed.size(); ++i) worst = std::max(worst, std::fabs(static_cast<double>(streamed[i] - full.samples[i])));
    JAGE_CHECK(worst < 1e-5);

    JAGE_CHECK(vs.seek(3000));
    std::vector<float> seeked(1024u * 2u, 0.0f);
    const std::uint32_t got = vs.read(seeked.data(), 1024, 2);
    JAGE_CHECK(got == 1024);
    double seek_worst = 0.0;
    for (std::size_t i = 0; i < seeked.size(); ++i) seek_worst = std::max(seek_worst, std::fabs(static_cast<double>(seeked[i] - full.samples[3000u * 2u + i])));
    JAGE_CHECK(seek_worst < 1e-4);

    // Stereo-to-mono downmix and invalid out_channels refusal
    JAGE_CHECK(vs.seek(3000));
    std::vector<float> mono_down(256, 0.0f);
    JAGE_CHECK(vs.read(mono_down.data(), 256, 1) == 256);
    for (std::size_t f = 0; f < 256; ++f) {
        const float expected = 0.5f * (full.samples[(3000u + f) * 2u] + full.samples[(3000u + f) * 2u + 1u]);
        JAGE_CHECK(std::fabs(mono_down[f] - expected) < 1e-4f);
    }
    JAGE_CHECK(vs.read(mono_down.data(), 16, 3) == 0);

    a::VorbisStream bad;
    JAGE_CHECK(!bad.open({}, error) && !error.empty());
    const std::uint8_t garbage[8] = {'O', 'g', 'g', 'S', 1, 2, 3, 4};
    JAGE_CHECK(!bad.open(garbage, error) && !error.empty());
    JAGE_CHECK(!bad.open(std::span<const std::uint8_t>(garbage, std::size_t{0x80000000u}), error) && error.find("2 GiB") != std::string::npos);
}
