// MPEG audio layer III: the stream, its tags and its delay are read here, minimp3 (CC0) decodes one frame at a time.
#include "jage/assets/audio.hpp"

#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wcast-qual"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#elif defined(_MSC_VER)
#pragma warning(push, 0)
#pragma warning(disable : 4701 4703)  // code-generation warnings ignore the push level
#endif
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#define MINIMP3_FLOAT_OUTPUT
#define MINIMP3_NO_SIMD  // the one path that gives every machine the same samples
#include "minimp3.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace jage::assets {

namespace {

constexpr std::size_t kHeader = 4;               // bytes of a frame's header
constexpr std::uint32_t kDecoderDelay = 528 + 1;  // frames a layer III decoder gives before the encoder's first
constexpr int kLayer3 = 1;                        // the header's code of layer III

// An ID3v2 tag's bytes at the start, 0 without one.
std::size_t id3_bytes(std::span<const std::uint8_t> b) noexcept {
    if (b.size() < 10 || std::memcmp(b.data(), "ID3", 3) != 0) return 0;
    std::size_t n = 0;
    for (std::size_t i = 6; i < 10; ++i) n = n << 7 | (b[i] & 0x7Fu);
    return std::min(b.size(), n + ((b[5] & 0x10u) != 0 ? 20u : 10u));
}

// The frames of a stream in order; bytes that belong to none are passed over.
class Frames {
public:
    explicit Frames(std::span<const std::uint8_t> bytes) noexcept : bytes_(bytes) {
        while (const std::size_t tag = id3_bytes(bytes_)) bytes_ = bytes_.subspan(tag);
    }
    [[nodiscard]] bool next(std::span<const std::uint8_t>& frame) noexcept {
        while (bytes_.size() > kHeader) {
            const std::uint8_t* p = bytes_.data();
            const int left = static_cast<int>(bytes_.size());
            int skip = 0, size = 0;
            if (first_[0] != 0 && hdr_compare(first_.data(), p)) size = hdr_frame_bytes(p, free_format_) + hdr_padding(p);
            if (size <= static_cast<int>(kHeader)) skip = mp3d_find_frame(p, left, &free_format_, &size);
            if (size <= static_cast<int>(kHeader) || size > left - skip) return false;
            frame = bytes_.subspan(static_cast<std::size_t>(skip), static_cast<std::size_t>(size));
            bytes_ = bytes_.subspan(static_cast<std::size_t>(skip) + static_cast<std::size_t>(size));
            if (first_[0] == 0) std::memcpy(first_.data(), frame.data(), kHeader);
            if (hdr_compare(first_.data(), frame.data())) return true;
            const std::uint32_t rate = hdr_sample_rate_hz(frame.data());
            if (HDR_GET_LAYER(frame.data()) == kLayer3 && rate != hdr_sample_rate_hz(first_.data())) { other_rate_ = rate; ++others_; }
        }
        return false;
    }
    [[nodiscard]] int free_format() const noexcept { return free_format_; }
    // The rate of whole frames passed over because it is not the stream's; 0 for none, and one alone may be a tag's bytes.
    [[nodiscard]] std::uint32_t other_rate() const noexcept { return others_ > 1 ? other_rate_ : 0; }

private:
    std::span<const std::uint8_t> bytes_;
    std::array<std::uint8_t, kHeader> first_{};
    int free_format_ = 0;
    std::uint32_t other_rate_ = 0, others_ = 0;
};

// What the header frame before the sound says: an Info or Xing header, with LAME's delay and padding behind it, or a VBRI header.
struct HeaderFrame {
    bool found = false;
    bool gapless = false;  // it names the encoder's delay and padding
    std::uint32_t frames = 0;
    std::uint32_t delay = 0;
    std::uint32_t padding = 0;
};

HeaderFrame read_header_frame(std::span<const std::uint8_t> f) noexcept {
    HeaderFrame out;
    const std::uint8_t* h = f.data();
    const auto u32 = [&](std::size_t i) { return std::uint32_t{h[i]} << 24 | std::uint32_t{h[i + 1]} << 16 | std::uint32_t{h[i + 2]} << 8 | std::uint32_t{h[i + 3]}; };
    const auto is = [&](std::size_t i, const char* name) { return f.size() >= i + 8 && std::memcmp(h + i, name, 4) == 0; };
    const bool mono = HDR_IS_MONO(h), mpeg1 = HDR_TEST_MPEG1(h) != 0;
    const std::size_t side = mpeg1 ? (mono ? 17u : 32u) : (mono ? 9u : 17u);
    // LAME writes it as if a frame had no checksum; other readers look for it behind the checksum's two bytes
    for (const std::size_t at : {kHeader + side, kHeader + side + 2}) {
        if (!is(at, "Info") && !is(at, "Xing")) continue;
        out.found = true;
        const std::uint32_t flags = u32(at + 4);
        std::size_t p = at + 8;
        if ((flags & 1) != 0) {
            if (f.size() < p + 4) return out;
            out.frames = u32(p);
            p += 4;
        }
        p += ((flags & 2) != 0 ? 4u : 0u) + ((flags & 4) != 0 ? 100u : 0u) + ((flags & 8) != 0 ? 4u : 0u);
        // nine bytes of the encoder's name, twelve more, then twelve bits of delay and twelve of padding
        if (f.size() < p + 24 || h[p] == 0) return out;
        out.delay = std::uint32_t{h[p + 21]} << 4 | std::uint32_t{h[p + 22]} >> 4;
        out.padding = (std::uint32_t{h[p + 22]} & 0xFu) << 8 | std::uint32_t{h[p + 23]};
        out.gapless = out.delay != 0 || out.padding != 0;
        return out;
    }
    out.found = is(kHeader + 32, "VBRI");
    return out;
}

const char* const kLoopNote = ". A loop of it may be heard at its seam: encode it again with LAME, or use WAV, FLAC or Ogg Vorbis";

}  // namespace

bool is_mp3(std::span<const std::uint8_t> b) noexcept {
    return id3_bytes(b) != 0 || (b.size() > kHeader && hdr_valid(b.data()) != 0 && HDR_GET_LAYER(b.data()) == kLayer3);
}

bool probe_mp3(std::span<const std::uint8_t> bytes, Mp3Info& out, std::string& error) {
    out = Mp3Info{};
    if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) { error = "mp3: larger than 2 GiB"; return false; }
    Frames stream(bytes);
    std::span<const std::uint8_t> frame;
    if (!stream.next(frame)) { error = "mp3: no layer III frame"; return false; }
    if (HDR_GET_LAYER(frame.data()) != kLayer3) { error = "mp3: MPEG audio of layer I or II, not layer III"; return false; }
    const HeaderFrame header = read_header_frame(frame);
    const std::uint64_t per_frame = hdr_frame_samples(frame.data());
    const bool mono = HDR_IS_MONO(frame.data());
    out.sample_rate = hdr_sample_rate_hz(frame.data());
    out.channels = mono ? 1 : 2;
    std::uint64_t count = header.found ? 0 : 1;
    while (stream.next(frame)) {
        if (HDR_IS_MONO(frame.data()) != mono) { error = "mp3: frame " + std::to_string(count) + " changes the channel count"; return false; }
        ++count;
    }
    if (count == 0) { error = "mp3: no frame behind the header"; return false; }
    if (const std::uint32_t other = stream.other_rate(); other != 0) {
        error = "mp3: the sample rate changes from " + std::to_string(out.sample_rate) + " to " + std::to_string(other) + " Hz inside the file";
        return false;
    }
    const std::uint64_t decoded = count * per_frame;
    out.skipped = kDecoderDelay;
    out.frames = decoded - kDecoderDelay;
    if (!header.gapless) {
        out.note = std::string("mp3: no LAME header names the encoder's delay and padding, so silence stays at the start and the end") + kLoopNote;
        return true;
    }
    if (std::uint64_t{header.delay} + kDecoderDelay >= decoded) {
        out.note = std::string("mp3: its LAME header names a delay longer than the file, so silence stays at the start and the end") + kLoopNote;
        return true;
    }
    out.skipped = std::uint64_t{header.delay} + kDecoderDelay;
    out.frames = decoded - out.skipped;
    if (header.frames != 0 && header.frames != count) {
        out.note = "mp3: its header names " + std::to_string(header.frames) + " frames and the file holds " + std::to_string(count) + ", so its end is kept as it is" + kLoopNote;
        return true;
    }
    if (header.padding < kDecoderDelay) {
        out.note = "mp3: its padding is shorter than the decoder's delay, so the last " + std::to_string(kDecoderDelay - header.padding) + " samples are missing" + kLoopNote;
        return true;
    }
    const std::uint64_t cut = header.padding - kDecoderDelay;
    if (cut >= out.frames) {
        out.note = std::string("mp3: its LAME header names a padding longer than the file, so its end is kept as it is") + kLoopNote;
        return true;
    }
    out.frames -= cut;
    return true;
}

bool decode_mp3(std::span<const std::uint8_t> bytes, AudioClip& out, std::string& error, std::size_t max_samples) {
    out.samples.clear();
    Mp3Info info;
    if (!probe_mp3(bytes, info, error)) return false;
    const std::size_t channels = info.channels;
    if (info.frames > max_samples / channels) { error = "mp3: more than " + std::to_string(max_samples) + " samples, the decode limit"; return false; }
    out.sample_rate = info.sample_rate;
    out.channels = info.channels;
    const std::size_t want = static_cast<std::size_t>(info.frames) * channels;
    out.samples.reserve(std::min(want, std::size_t{1} << 22));
    Frames stream(bytes);
    std::span<const std::uint8_t> frame;
    std::size_t skip = static_cast<std::size_t>(info.skipped) * channels;
    mp3dec_t decoder{};
    std::array<float, MINIMP3_MAX_SAMPLES_PER_FRAME> pcm;
    for (bool first = true; out.samples.size() < want && stream.next(frame); first = false) {
        if (first && read_header_frame(frame).found) continue;
        // the frame's bounds are known: with the header set the decoder takes these bytes and looks for no other frame
        std::memcpy(decoder.header, frame.data(), kHeader);
        decoder.free_format_bytes = stream.free_format();
        mp3dec_frame_info_t said{};
        const std::size_t got = static_cast<std::size_t>(hdr_frame_samples(frame.data())) * channels;
        // a frame whose bits lie before the file's start decodes to nothing: silence keeps the time
        if (mp3dec_decode_frame(&decoder, frame.data(), static_cast<int>(frame.size()), pcm.data(), &said) == 0) pcm.fill(0.0f);
        const std::size_t from = std::min(skip, got), to = std::min(got, from + (want - out.samples.size()));
        skip -= from;
        out.samples.insert(out.samples.end(), pcm.begin() + static_cast<std::ptrdiff_t>(from), pcm.begin() + static_cast<std::ptrdiff_t>(to));
    }
    for (float& s : out.samples) if (!std::isfinite(s) || std::fabs(s) > 64.0f) s = 0.0f;
    return true;
}

}  // namespace jage::assets
