#include "jage/audio/layout.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <iterator>

namespace jage::audio {
namespace {
constexpr float kMinus3dB = 0.70710678f;
constexpr std::uint32_t bits(Speaker a, Speaker b) noexcept { return speaker_bit(a) | speaker_bit(b); }
constexpr std::uint32_t kFront = bits(Speaker::FrontLeft, Speaker::FrontRight);
constexpr std::uint32_t kBack = bits(Speaker::BackLeft, Speaker::BackRight);
constexpr std::uint32_t kSide = bits(Speaker::SideLeft, Speaker::SideRight);
constexpr std::uint32_t kCenter = speaker_bit(Speaker::FrontCenter), kLfe = speaker_bit(Speaker::LowFrequency);
constexpr std::uint32_t kKnown = (std::uint32_t{1} << kSpeakers) - 1;

struct Name { std::string_view name; std::uint32_t channels; };
constexpr Name kNames[] = {{"auto", 0}, {"mono", 1}, {"stereo", 2}, {"quad", 4}, {"5.1", 6}, {"7.1", 8}};

// One source channel's row: where its sound goes among the speakers of `to`.
struct Row {
    std::uint32_t to, frame;
    float (&g)[kSpeakers];
    [[nodiscard]] bool has(Speaker s) const noexcept { return (to & speaker_bit(s)) != 0; }
    void add(Speaker s, float gain) noexcept { g[std::popcount(frame & (speaker_bit(s) - 1))] += gain; }
    void front(bool left, bool right, float gain) noexcept {
        if (left) add(Speaker::FrontLeft, gain);
        if (right) add(Speaker::FrontRight, gain);
    }
    void pair(Speaker own, Speaker other, bool left, float gain) noexcept {
        if (has(own)) add(own, gain);
        else if (has(other)) add(other, gain);
        else front(left, !left, gain * kMinus3dB);
    }
    void place(Speaker s, float gain) noexcept {
        switch (s) {
            case Speaker::FrontLeft: front(true, false, gain); return;
            case Speaker::FrontRight: front(false, true, gain); return;
            case Speaker::FrontCenter: if (has(s)) add(s, gain); else front(true, true, gain * kMinus3dB); return;
            case Speaker::LowFrequency: if (has(s)) add(s, gain); return;
            case Speaker::BackLeft: pair(s, Speaker::SideLeft, true, gain); return;
            case Speaker::BackRight: pair(s, Speaker::SideRight, false, gain); return;
            case Speaker::SideLeft: pair(s, Speaker::BackLeft, true, gain); return;
            case Speaker::SideRight: pair(s, Speaker::BackRight, false, gain); return;
            case Speaker::FrontLeftOfCenter: if (has(s)) add(s, gain); else front(true, false, gain); return;
            case Speaker::FrontRightOfCenter: if (has(s)) add(s, gain); else front(false, true, gain); return;
            case Speaker::BackCenter:
                if (has(s)) { add(s, gain); return; }
                pair(Speaker::BackLeft, Speaker::SideLeft, true, gain * kMinus3dB);
                pair(Speaker::BackRight, Speaker::SideRight, false, gain * kMinus3dB);
                return;
        }
    }
};
}  // namespace

std::uint32_t layout_mask(std::uint32_t channels) noexcept {
    switch (channels) {
        case 0: return 0;
        case 1: return kCenter;
        case 2: return kFront;
        case 3: return kFront | kCenter;
        case 4: return kFront | kBack;
        case 5: return kFront | kCenter | kBack;
        case 6: return kFront | kCenter | kLfe | kSide;
        case 7: return kFront | kCenter | kLfe | speaker_bit(Speaker::BackCenter) | kSide;
        default: return kFront | kCenter | kLfe | kBack | kSide;
    }
}

std::uint32_t device_mask(std::uint32_t mask, std::uint32_t channels) noexcept {
    const auto named = static_cast<std::uint32_t>(std::popcount(mask));
    return named != 0 && named <= channels && (mask & kKnown) != 0 ? mask : layout_mask(channels);
}

std::uint32_t mixer_channels(std::uint32_t mask, std::uint32_t channels) noexcept {
    const std::uint32_t m = device_mask(mask, channels);
    const bool back = (m & kBack) == kBack, side = (m & kSide) == kSide;
    if ((m & kFront) != kFront) return 1;
    if ((m & kCenter) != 0 && back && side) return 8;
    if ((m & kCenter) != 0 && (back || side)) return 6;
    return back || side ? 4 : 2;
}

std::string_view layout_name(std::uint32_t channels) noexcept {
    for (const Name& n : kNames) if (n.channels == channels && channels != 0) return n.name;
    static constexpr std::string_view kOther[] = {"no channels", "", "", "3 channels", "", "5 channels", "", "7 channels"};
    return channels < std::size(kOther) ? kOther[channels] : "more than 8 channels";
}

bool layout_from_name(std::string_view name, std::uint32_t& channels) noexcept {
    for (const Name& n : kNames) if (n.name == name) { channels = n.channels; return true; }
    return false;
}

Fold fold(std::uint32_t from, std::uint32_t to, std::uint32_t frame) noexcept {
    if (frame == 0) frame = to;
    from &= kKnown;
    Fold f;
    f.to = static_cast<std::uint32_t>(std::popcount(frame));
    const bool mono_out = (to & kFront) != kFront, mono_in = from == kCenter;
    for (std::uint32_t s = 0; s < kSpeakers && f.from < kMaxOutputChannels; ++s) {
        if ((from & (std::uint32_t{1} << s)) == 0) continue;
        float (&row)[kSpeakers] = f.g[f.from++];
        const auto speaker = static_cast<Speaker>(s);
        if (mono_out) {
            // no front pair: the mean of the stereo fold on the centre, or on the first channel of a frame without one
            float both[kSpeakers]{};
            Row{kFront, kFront, both}.place(speaker, 1);
            const std::uint32_t at = (frame & kCenter) != 0 ? static_cast<std::uint32_t>(std::popcount(frame & (kCenter - 1))) : 0;
            row[at] = mono_in ? 1.0f : 0.5f * (both[0] + both[1]);
        } else if (mono_in) {
            Row{to, frame, row}.front(true, true, 1);
        } else {
            Row{to, frame, row}.place(speaker, 1);
        }
    }
    f.straight = f.from == f.to;
    for (std::uint32_t i = 0; i < f.from && f.straight; ++i)
        for (std::uint32_t o = 0; o < kSpeakers; ++o) f.straight = f.straight && f.g[i][o] == (i == o ? 1.0f : 0.0f);
    return f;
}

Fold fold_choice(std::uint32_t channels, std::uint32_t speakers) noexcept {
    const std::uint32_t frame = layout_mask(channels);
    if (speakers != 1) return fold(frame, speakers == 2 ? kFront : speakers < 6 ? kFront | kBack : kFront | kCenter | kLfe | kBack, frame);
    Fold f = fold(frame, kFront, frame);
    for (std::uint32_t i = 0; i < f.from; ++i) f.g[i][0] = f.g[i][1] = 0.5f * (f.g[i][0] + f.g[i][1]);
    return f;
}

void fold_frames(const Fold& fold, const float* in, float* out, std::uint32_t frames, std::uint32_t out_channels) noexcept {
    const std::uint32_t heard = std::min(out_channels, kSpeakers);
    for (std::uint32_t f = 0; f < frames; ++f, in += fold.from, out += out_channels) {
        std::array<float, kSpeakers> sum{};
        for (std::uint32_t i = 0; i < fold.from; ++i)
            for (std::uint32_t o = 0; o < heard; ++o) sum[o] += in[i] * fold.g[i][o];
        for (std::uint32_t o = 0; o < out_channels; ++o) out[o] = o < heard ? sum[o] : 0.0f;
    }
}

PanGains bed_gains(std::uint32_t bed, std::uint32_t part, std::uint32_t out_channels, const Quat* head) noexcept {
    PanGains out;
    Vec3 direction{};
    if (part >= bed || part >= kMaxOutputChannels) return out;
    const Fold f = fold(layout_mask(bed), layout_mask(out_channels));
    for (std::uint32_t o = 0; o < std::min(out_channels, kMaxOutputChannels); ++o) out.g[o] = f.g[part][o];
    if (head == nullptr || out_channels < 2 || !speaker_direction(bed, part, direction)) return out;
    const Vec3 at = inverse_rotate(*head, direction);
    if (out_channels > 3) return pan(at, out_channels, 0);
    // the front pair stands at 30 degrees: a speaker there or beyond is one side's alone, at the level its fold has
    const float level = std::sqrt(out.g[0] * out.g[0] + out.g[1] * out.g[1] + out.g[2] * out.g[2]);
    const float side = (std::clamp(at.x * 2, -1.0f, 1.0f) + 1) * 0.78539816f;
    out = PanGains{};
    out.g[0] = level * std::cos(side);
    out.g[1] = level * std::sin(side);
    return out;
}

}  // namespace jage::audio
