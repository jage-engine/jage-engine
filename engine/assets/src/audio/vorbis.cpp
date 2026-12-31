// Ogg Vorbis through stb_vorbis (public domain).
#include "jage/assets/audio.hpp"

#include <math.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <utility>

#include "jage/core/detmath.hpp"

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
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-value"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wcast-qual"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#elif defined(_MSC_VER)
#pragma warning(push, 0)
#pragma warning(disable : 4701 4703)  // code-generation warnings ignore the push level
#endif
#define STB_VORBIS_NO_STDIO
#define STB_VORBIS_NO_PUSHDATA_API
#define STB_VORBIS_NO_COMMENTS  // the vendor and comment strings are never read; their length-driven loops are the reader's slowest path
// its setup's tables and windows from the engine's trigonometry: each libm rounds cos and sin its own way, the decoded samples would differ
#define cos(x) jage::core::detmath::cos(x)
#define sin(x) jage::core::detmath::sin(x)
#define exp(x) jage::core::detmath::exp(x)
#define log(x) jage::core::detmath::log(x)
#define pow(x, y) jage::core::detmath::pow(x, y)
// every open refilled the CRC table that other threads' decoders read: the definition becomes crc32_init_void, each call crc32_init_
#define crc32_init(v) crc32_init_##v()
static void crc32_init_void();
static void crc32_init_() {
    static const bool filled = (crc32_init_void(), true);
    (void)filled;
}
#include "stb_vorbis.c"
#undef crc32_init
#undef cos
#undef sin
#undef exp
#undef log
#undef pow
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace jage::assets {
namespace {
// Where Vorbis keeps the WAVE order's channel: the specification's order puts the centre second and the LFE last.
std::uint32_t vorbis_place(std::uint32_t channels, std::uint32_t channel) noexcept {
    static constexpr std::uint8_t k3[3] = {0, 2, 1}, k5[5] = {0, 2, 1, 3, 4}, k6[6] = {0, 2, 1, 5, 3, 4}, k7[7] = {0, 2, 1, 6, 5, 3, 4}, k8[8] = {0, 2, 1, 7, 5, 6, 3, 4};
    switch (channels) {
        case 3: return k3[channel];
        case 5: return k5[channel];
        case 6: return k6[channel];
        case 7: return k7[channel];
        case 8: return k8[channel];
        default: return channel;
    }
}
}  // namespace

bool probe_vorbis(std::span<const std::uint8_t> bytes, AudioHeader& out, std::string& error) {
    if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) { error = "vorbis: larger than 2 GiB"; return false; }
    int err = 0;
    stb_vorbis* v = stb_vorbis_open_memory(bytes.data(), static_cast<int>(bytes.size()), &err, nullptr);
    if (v == nullptr) { error = "vorbis: cannot open stream (stb_vorbis error " + std::to_string(err) + ")"; return false; }
    const stb_vorbis_info info = stb_vorbis_get_info(v);
    out.sample_rate = info.sample_rate;
    out.channels = static_cast<std::uint16_t>(info.channels);
    out.frames = stb_vorbis_stream_length_in_samples(v);
    stb_vorbis_close(v);
    return true;
}

bool decode_vorbis(std::span<const std::uint8_t> bytes, AudioClip& out, std::string& error, std::size_t max_samples) {
    if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) { error = "vorbis: larger than 2 GiB"; return false; }
    int err = 0;
    stb_vorbis* v = stb_vorbis_open_memory(bytes.data(), static_cast<int>(bytes.size()), &err, nullptr);
    if (v == nullptr) { error = "vorbis: cannot open stream (stb_vorbis error " + std::to_string(err) + ")"; return false; }
    const stb_vorbis_info info = stb_vorbis_get_info(v);
    out.sample_rate = info.sample_rate;
    out.channels = static_cast<std::uint16_t>(info.channels);
    out.samples.clear();
    const std::size_t channels = static_cast<std::size_t>(info.channels);
    out.samples.reserve(std::min<std::size_t>(static_cast<std::size_t>(stb_vorbis_stream_length_in_samples(v)) * channels, std::size_t{1} << 22));
    std::vector<float> buf(static_cast<std::size_t>(4096) * channels);
    bool over = false;
    while (true) {
        const int n = stb_vorbis_get_samples_float_interleaved(v, info.channels, buf.data(), static_cast<int>(buf.size()));
        if (n <= 0) break;
        const std::size_t count = static_cast<std::size_t>(n) * channels;
        if (count > max_samples - out.samples.size()) { over = true; break; }
        if (channels <= 2) {
            out.samples.insert(out.samples.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(count));
            continue;
        }
        for (std::size_t f = 0; f < count; f += channels)
            for (std::uint32_t c = 0; c < channels; ++c) out.samples.push_back(buf[f + vorbis_place(static_cast<std::uint32_t>(channels), c)]);
    }
    stb_vorbis_close(v);
    if (over) { out.samples.clear(); error = "vorbis: more than " + std::to_string(max_samples) + " samples, the decode limit"; return false; }
    if (out.samples.empty()) { error = "vorbis: no samples"; return false; }
    for (float& s : out.samples) if (!std::isfinite(s) || std::fabs(s) > 64.0f) s = 0.0f;
    return true;
}

VorbisStream::~VorbisStream() { close(); }

VorbisStream::VorbisStream(VorbisStream&& o) noexcept
    : impl_(std::exchange(o.impl_, nullptr)),
      sample_rate_(std::exchange(o.sample_rate_, 0)),
      channels_(std::exchange(o.channels_, 0)),
      frames_(std::exchange(o.frames_, 0)),
      scratch_(std::move(o.scratch_)) {}

VorbisStream& VorbisStream::operator=(VorbisStream&& o) noexcept {
    if (this == &o) return *this;
    close();
    impl_ = std::exchange(o.impl_, nullptr);
    sample_rate_ = std::exchange(o.sample_rate_, 0);
    channels_ = std::exchange(o.channels_, 0);
    frames_ = std::exchange(o.frames_, 0);
    scratch_ = std::move(o.scratch_);
    return *this;
}

void VorbisStream::close() noexcept {
    if (impl_ != nullptr) {
        stb_vorbis_close(static_cast<stb_vorbis*>(impl_));
        impl_ = nullptr;
    }
    sample_rate_ = 0;
    channels_ = 0;
    frames_ = 0;
    scratch_.clear();
}

bool VorbisStream::open(std::span<const std::uint8_t> bytes, std::string& error) {
    close();
    if (bytes.empty()) { error = "vorbis: empty stream"; return false; }
    if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) { error = "vorbis: larger than 2 GiB"; return false; }
    int err = 0;
    stb_vorbis* v = stb_vorbis_open_memory(bytes.data(), static_cast<int>(bytes.size()), &err, nullptr);
    if (v == nullptr) { error = "vorbis: cannot open stream (stb_vorbis error " + std::to_string(err) + ")"; return false; }
    const stb_vorbis_info info = stb_vorbis_get_info(v);
    const std::uint64_t total = stb_vorbis_stream_length_in_samples(v);
    if (info.sample_rate < 1000 || info.sample_rate > 384000) {
        stb_vorbis_close(v);
        error = "vorbis: unsupported sample rate " + std::to_string(info.sample_rate);
        return false;
    }
    if (info.channels <= 0 || info.channels > 16) {
        stb_vorbis_close(v);
        error = "vorbis: unsupported channel count " + std::to_string(info.channels);
        return false;
    }
    if (total == 0 || total > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
        stb_vorbis_close(v);
        error = total == 0 ? "vorbis: stream has no frames" : "vorbis: frame count exceeds limit";
        return false;
    }
    impl_ = v;
    sample_rate_ = info.sample_rate;
    channels_ = static_cast<std::uint16_t>(info.channels);
    frames_ = total;
    return true;
}

bool VorbisStream::seek(std::uint64_t frame) noexcept {
    if (impl_ == nullptr || frame > static_cast<std::uint64_t>(std::numeric_limits<unsigned int>::max())) return false;
    return stb_vorbis_seek(static_cast<stb_vorbis*>(impl_), static_cast<unsigned int>(frame)) != 0;
}

std::uint32_t VorbisStream::read(float* out, std::uint32_t max_frames, std::uint32_t out_channels) {
    if (impl_ == nullptr || out == nullptr || max_frames == 0 || (out_channels != 1 && out_channels != 2)) return 0;
    auto* v = static_cast<stb_vorbis*>(impl_);
    auto clean = [](float s) noexcept { return std::isfinite(s) && std::fabs(s) <= 64.0f ? s : 0.0f; };
    if (channels_ == out_channels) {
        const int want = static_cast<int>(std::min<std::uint64_t>(static_cast<std::uint64_t>(max_frames) * channels_, static_cast<std::uint64_t>(std::numeric_limits<int>::max())));
        const int got = stb_vorbis_get_samples_float_interleaved(v, static_cast<int>(channels_), out, want);
        if (got <= 0) return 0;
        const std::size_t n = static_cast<std::size_t>(got) * channels_;
        for (std::size_t i = 0; i < n; ++i) out[i] = clean(out[i]);
        return static_cast<std::uint32_t>(got);
    }
    const std::uint32_t chunk = std::min<std::uint32_t>(max_frames, 4096);
    const std::size_t need = static_cast<std::size_t>(chunk) * channels_;
    if (scratch_.size() < need) scratch_.resize(need);
    const int got = stb_vorbis_get_samples_float_interleaved(v, static_cast<int>(channels_), scratch_.data(), static_cast<int>(need));
    if (got <= 0) return 0;
    if (channels_ == 1 && out_channels == 2) {
        for (int f = 0; f < got; ++f) {
            const float s = clean(scratch_[static_cast<std::size_t>(f)]);
            out[f * 2] = s;
            out[f * 2 + 1] = s;
        }
        return static_cast<std::uint32_t>(got);
    }
    for (int f = 0; f < got; ++f) {
        float l = 0.0f, r = 0.0f;
        for (std::uint16_t c = 0; c < channels_; ++c) {
            const float s = clean(scratch_[static_cast<std::size_t>(f) * channels_ + vorbis_place(channels_, c)]);
            const StereoShare share = stereo_share(channels_, c);
            l += s * share.left;
            r += s * share.right;
        }
        if (out_channels == 1) {
            out[f] = 0.5f * (l + r);
        } else {
            out[f * 2] = l;
            out[f * 2 + 1] = r;
        }
    }
    return static_cast<std::uint32_t>(got);
}

std::uint32_t VorbisStream::read_channel(float* out, std::uint32_t max_frames, std::uint32_t channel) {
    if (impl_ == nullptr || out == nullptr || max_frames == 0 || channel >= channels_) return 0;
    const std::uint32_t chunk = std::min<std::uint32_t>(max_frames, 4096);
    const std::size_t need = static_cast<std::size_t>(chunk) * channels_;
    if (scratch_.size() < need) scratch_.resize(need);
    const int got = stb_vorbis_get_samples_float_interleaved(static_cast<stb_vorbis*>(impl_), static_cast<int>(channels_), scratch_.data(), static_cast<int>(need));
    if (got <= 0) return 0;
    const std::size_t at = vorbis_place(channels_, channel);
    for (std::size_t f = 0; f < static_cast<std::size_t>(got); ++f) {
        const float s = scratch_[f * channels_ + at];
        out[f] = std::isfinite(s) && std::fabs(s) <= 64.0f ? s : 0.0f;
    }
    return static_cast<std::uint32_t>(got);
}

}  // namespace jage::assets
