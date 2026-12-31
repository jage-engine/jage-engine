#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

#include "jage/assets/audio.hpp"
#include "jage/core/saturate.hpp"

namespace jage::assets {
namespace {
std::uint32_t le32(const std::uint8_t* p) { return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 | static_cast<std::uint32_t>(p[2]) << 16 | static_cast<std::uint32_t>(p[3]) << 24; }
std::uint16_t le16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] | p[1] << 8); }

constexpr std::uint8_t kWavExtensibleTail[14] = {0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
// Safe finite ceiling (+36 dBFS): keeps normal audio bit-identical while preventing overflow in downmix, Hermite, biquad and reverb.
constexpr float kMaxFloatSample = 64.0f;

float sanitize_float(float v) noexcept { return std::isfinite(v) && std::fabs(v) <= kMaxFloatSample ? v : 0.0f; }

float decode_wav_sample(const std::uint8_t* s, std::uint16_t format, std::uint16_t bits) noexcept {
    if (format == 3) {
        if (bits == 32) {
            float v = 0.0f;
            std::memcpy(&v, s, 4);
            return sanitize_float(v);
        }
        double d = 0.0;
        std::memcpy(&d, s, 8);
        if (!std::isfinite(d) || std::fabs(d) > static_cast<double>(kMaxFloatSample)) return 0.0f;
        return sanitize_float(static_cast<float>(d));
    }
    if (bits == 8) return (static_cast<float>(s[0]) - 128.0f) / 128.0f;
    if (bits == 16) {
        std::int16_t x = 0;
        std::memcpy(&x, s, 2);
        return static_cast<float>(x) / 32768.0f;
    }
    if (bits == 24) {
        const std::int32_t x = static_cast<std::int32_t>(static_cast<std::uint32_t>(s[0]) << 8 | static_cast<std::uint32_t>(s[1]) << 16 | static_cast<std::uint32_t>(s[2]) << 24) >> 8;
        return static_cast<float>(x) / 8388608.0f;
    }
    std::int32_t x = 0;
    std::memcpy(&x, s, 4);
    return static_cast<float>(x) / 2147483648.0f;
}
}  // namespace

bool parse_wav_layout(std::span<const std::uint8_t> b, WavLayout& out, std::string& error) {
    out = {};
    if (b.size() < 12 || std::memcmp(b.data(), "RIFF", 4) != 0 || std::memcmp(b.data() + 8, "WAVE", 4) != 0) { error = "wav: bad header"; return false; }
    std::size_t p = 12;
    std::uint16_t format = 0, channels = 0, bits = 0;
    std::uint32_t rate = 0;
    std::size_t data_offset = 0, data_len = 0;
    bool has_data = false;
    while (p + 8 <= b.size()) {
        const std::uint32_t len = le32(b.data() + p + 4);
        const std::uint8_t* chunk = b.data() + p + 8;
        if (len > b.size() - (p + 8)) { error = "wav: truncated chunk"; return false; }
        if (std::memcmp(b.data() + p, "fmt ", 4) == 0) {
            if (len < 16) { error = "wav: short fmt"; return false; }
            format = le16(chunk);
            channels = le16(chunk + 2);
            rate = le32(chunk + 4);
            bits = le16(chunk + 14);
            if (format == 0xFFFE) {
                if (len < 40 || std::memcmp(chunk + 26, kWavExtensibleTail, sizeof kWavExtensibleTail) != 0) {
                    error = "wav: unsupported extensible sub-format";
                    return false;
                }
                format = le16(chunk + 24);
            }
        } else if (std::memcmp(b.data() + p, "data", 4) == 0) {
            has_data = true;
            data_offset = p + 8;
            data_len = len;
        }
        const std::size_t step = 8 + static_cast<std::size_t>(len) + (len & 1u);
        if (step > b.size() - p) break;
        p += step;
    }
    if (!has_data || channels == 0 || rate == 0) { error = "wav: no data or format"; return false; }
    if (!((format == 1 && (bits == 8 || bits == 16 || bits == 24 || bits == 32)) || (format == 3 && (bits == 32 || bits == 64)))) {
        error = "wav: unsupported format (PCM 8 to 32 bit and float only)";
        return false;
    }
    out.sample_rate = rate;
    out.channels = channels;
    out.bits = bits;
    out.format = format;
    out.data_offset = data_offset;
    out.data_bytes = data_len;
    out.frames = data_len / (static_cast<std::size_t>(bits) / 8) / channels;
    return true;
}

std::vector<WavMarker> wav_markers(std::span<const std::uint8_t> b) {
    std::vector<WavMarker> out;
    if (b.size() < 12 || std::memcmp(b.data(), "RIFF", 4) != 0 || std::memcmp(b.data() + 8, "WAVE", 4) != 0) return out;
    std::vector<std::uint32_t> ids;
    std::vector<std::pair<std::uint32_t, std::string>> labels;
    for (std::size_t p = 12; b.size() - p >= 8;) {
        const std::size_t len = std::min<std::size_t>(le32(b.data() + p + 4), b.size() - p - 8);
        const std::uint8_t* chunk = b.data() + p + 8;
        if (std::memcmp(b.data() + p, "cue ", 4) == 0 && len >= 4) {
            const std::size_t count = std::min<std::size_t>(le32(chunk), (len - 4) / 24);
            for (std::size_t i = 0; i < count; ++i) {
                const std::uint8_t* c = chunk + 4 + i * 24;
                ids.push_back(le32(c));
                out.push_back({le32(c + 20), {}});
            }
        } else if (std::memcmp(b.data() + p, "LIST", 4) == 0 && len >= 4 && std::memcmp(chunk, "adtl", 4) == 0) {
            for (std::size_t q = 4; len - q >= 12;) {
                const std::size_t size = std::min<std::size_t>(le32(chunk + q + 4), len - q - 8);
                if (std::memcmp(chunk + q, "labl", 4) == 0 && size >= 4) {
                    std::string text(reinterpret_cast<const char*>(chunk + q + 12), size - 4);
                    labels.emplace_back(le32(chunk + q + 8), text.substr(0, text.find('\0')));
                }
                const std::size_t step = 8 + size + (size & 1u);
                if (step > len - q) break;
                q += step;
            }
        }
        const std::size_t step = 8 + len + (len & 1u);
        if (step > b.size() - p) break;
        p += step;
    }
    for (std::size_t i = 0; i < out.size(); ++i)
        for (const auto& [id, text] : labels) if (id == ids[i]) out[i].label = text;
    std::ranges::stable_sort(out, {}, &WavMarker::frame);
    return out;
}

std::uint32_t decode_wav_frames(std::span<const std::uint8_t> bytes, const WavLayout& layout, std::uint64_t start_frame,
                                std::uint32_t max_frames, float* out, std::uint32_t out_channels) noexcept {
    if (out == nullptr || max_frames == 0 || layout.channels == 0 || (out_channels != 1 && out_channels != 2) || start_frame >= layout.frames) return 0;
    const std::size_t bytes_per = static_cast<std::size_t>(layout.bits) / 8;
    const std::size_t frame_bytes = bytes_per * layout.channels;
    if (frame_bytes == 0 || layout.data_offset > bytes.size()) return 0;
    if (start_frame > (bytes.size() - layout.data_offset) / frame_bytes) return 0;
    const std::uint64_t avail = layout.frames - start_frame;
    const std::uint32_t take = static_cast<std::uint32_t>(std::min<std::uint64_t>(avail, max_frames));
    const std::size_t base = layout.data_offset + static_cast<std::size_t>(start_frame) * frame_bytes;
    if (take > (bytes.size() - base) / frame_bytes) return 0;
    const std::uint8_t* src = bytes.data() + base;
    if (layout.channels == out_channels) {
        for (std::uint32_t f = 0; f < take; ++f) {
            for (std::uint32_t c = 0; c < out_channels; ++c) {
                out[f * out_channels + c] = decode_wav_sample(src + (static_cast<std::size_t>(f) * layout.channels + c) * bytes_per, layout.format, layout.bits);
            }
        }
        return take;
    }
    if (layout.channels == 1 && out_channels == 2) {
        for (std::uint32_t f = 0; f < take; ++f) {
            const float s = decode_wav_sample(src + static_cast<std::size_t>(f) * bytes_per, layout.format, layout.bits);
            out[f * 2] = s;
            out[f * 2 + 1] = s;
        }
        return take;
    }
    for (std::uint32_t f = 0; f < take; ++f) {
        float l = 0.0f, r = 0.0f;
        for (std::uint16_t c = 0; c < layout.channels; ++c) {
            const float s = decode_wav_sample(src + (static_cast<std::size_t>(f) * layout.channels + c) * bytes_per, layout.format, layout.bits);
            const StereoShare share = stereo_share(layout.channels, c);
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
    return take;
}

std::uint32_t decode_wav_channel(std::span<const std::uint8_t> bytes, const WavLayout& layout, std::uint64_t start_frame,
                                 std::uint32_t max_frames, float* out, std::uint32_t channel) noexcept {
    if (out == nullptr || max_frames == 0 || channel >= layout.channels || start_frame >= layout.frames) return 0;
    const std::size_t bytes_per = static_cast<std::size_t>(layout.bits) / 8;
    const std::size_t frame_bytes = bytes_per * layout.channels;
    if (frame_bytes == 0 || layout.data_offset > bytes.size() || start_frame > (bytes.size() - layout.data_offset) / frame_bytes) return 0;
    const std::uint32_t take = static_cast<std::uint32_t>(std::min<std::uint64_t>(layout.frames - start_frame, max_frames));
    const std::size_t base = layout.data_offset + static_cast<std::size_t>(start_frame) * frame_bytes;
    if (take > (bytes.size() - base) / frame_bytes) return 0;
    const std::uint8_t* src = bytes.data() + base + channel * bytes_per;
    for (std::uint32_t f = 0; f < take; ++f) out[f] = decode_wav_sample(src + static_cast<std::size_t>(f) * frame_bytes, layout.format, layout.bits);
    return take;
}

bool probe_wav(std::span<const std::uint8_t> b, AudioHeader& out, std::string& error) {
    WavLayout layout;
    if (!parse_wav_layout(b, layout, error)) return false;
    out.sample_rate = layout.sample_rate;
    out.channels = layout.channels;
    out.frames = layout.frames;
    return true;
}

bool decode_wav(std::span<const std::uint8_t> b, AudioClip& out, std::string& error) {
    WavLayout layout;
    if (!parse_wav_layout(b, layout, error)) return false;
    const std::size_t bytes_per = static_cast<std::size_t>(layout.bits) / 8;
    const std::size_t count = static_cast<std::size_t>(layout.frames) * layout.channels;
    out.sample_rate = layout.sample_rate;
    out.channels = layout.channels;
    out.samples.resize(count);
    const std::uint8_t* data = b.data() + layout.data_offset;
    for (std::size_t i = 0; i < count; ++i) {
        out.samples[i] = decode_wav_sample(data + i * bytes_per, layout.format, layout.bits);
    }
    return true;
}

std::vector<std::uint8_t> encode_wav(const AudioClip& clip, int bits) {
    const bool f32 = bits == 32;
    const std::uint32_t bytes_per = f32 ? 4 : 2;
    const std::uint32_t data_len = static_cast<std::uint32_t>(clip.samples.size() * bytes_per);
    std::vector<std::uint8_t> out;
    auto u32 = [&](std::uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i))); };
    auto u16 = [&](std::uint16_t v) { out.push_back(static_cast<std::uint8_t>(v)); out.push_back(static_cast<std::uint8_t>(v >> 8)); };
    out.insert(out.end(), {'R', 'I', 'F', 'F'}); u32(36 + data_len); out.insert(out.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '}); u32(16);
    u16(f32 ? 3 : 1); u16(clip.channels); u32(clip.sample_rate); u32(clip.sample_rate * clip.channels * bytes_per); u16(static_cast<std::uint16_t>(clip.channels * bytes_per)); u16(static_cast<std::uint16_t>(bytes_per * 8));
    out.insert(out.end(), {'d', 'a', 't', 'a'}); u32(data_len);
    for (const float v : clip.samples) {
        if (f32) { out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(&v), reinterpret_cast<const std::uint8_t*>(&v) + 4); }
        else { const auto x = static_cast<std::int16_t>(jage::core::saturate_cast<long>(std::round(std::fmax(-1.0f, std::fmin(1.0f, v)) * 32767.0f))); u16(static_cast<std::uint16_t>(x)); }
    }
    return out;
}

}  // namespace jage::assets
