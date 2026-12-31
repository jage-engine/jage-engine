#pragma once
#include <array>
#include <cstdint>
#include <string_view>

#include "jage/audio/spatial.hpp"

// Speaker layouts and the folds between them (manual chapter 30, "Speaker layouts").
namespace jage::audio {

// A speaker is a bit of a WAVE channel mask; a frame's channels lie in the order of their bits.
enum class Speaker : std::uint8_t {
    FrontLeft = 0, FrontRight = 1, FrontCenter = 2, LowFrequency = 3, BackLeft = 4, BackRight = 5,
    FrontLeftOfCenter = 6, FrontRightOfCenter = 7, BackCenter = 8, SideLeft = 9, SideRight = 10
};
constexpr std::uint32_t kSpeakers = 11;
[[nodiscard]] constexpr std::uint32_t speaker_bit(Speaker s) noexcept { return std::uint32_t{1} << static_cast<std::uint32_t>(s); }

// The mask of a channel count where nothing else names one: 6 channels carry the side pair, more than 8 are 7.1 with silent channels behind.
[[nodiscard]] std::uint32_t layout_mask(std::uint32_t channels) noexcept;
// `mask` when it names `channels` speakers or fewer, else the count's own mask.
[[nodiscard]] std::uint32_t device_mask(std::uint32_t mask, std::uint32_t channels) noexcept;
// The mixer layout for a device: 8, 6, 4, 2 or 1 channels, the widest the device's speakers can play.
[[nodiscard]] std::uint32_t mixer_channels(std::uint32_t mask, std::uint32_t channels) noexcept;
// "mono", "stereo", "quad", "5.1", "7.1", else "<n> channels".
[[nodiscard]] std::string_view layout_name(std::uint32_t channels) noexcept;
// The channel count of a name, 0 for "auto"; false for another word.
[[nodiscard]] bool layout_from_name(std::string_view name, std::uint32_t& channels) noexcept;

// What each channel of one layout adds to each channel of another. A speaker both have keeps its channel at 1; a missing centre and missing
// surrounds go to the front pair 3 dB down, a missing side or back pair to the other one, the LFE nowhere; mono is the mean of the stereo fold.
struct Fold {
    std::uint32_t from = 0, to = 0;
    bool straight = false;  // the same channels in the same places
    float g[kMaxOutputChannels][kSpeakers]{};
};
// `frame`: the mask that places the output channels when `to` names only some of its speakers; 0: `to` itself.
[[nodiscard]] Fold fold(std::uint32_t from, std::uint32_t to, std::uint32_t frame = 0) noexcept;
// A mixer frame of `channels` folded in place onto the player's speaker choice: 1 (the mean on both fronts), 2, 4 or 6.
[[nodiscard]] Fold fold_choice(std::uint32_t channels, std::uint32_t speakers) noexcept;
// `frames` interleaved frames of fold.from channels to `out_channels`; channels past the fold's are silent. `in` and `out` may be the same
// block when both have the same count.
void fold_frames(const Fold& fold, const float* in, float* out, std::uint32_t frames, std::uint32_t out_channels) noexcept;

// A bed's channel (6 or 8 of them) at every output channel: its fold row; with a head rotation, panned from where its speaker then is.
// A head that looks ahead changes nothing on a stereo output.
[[nodiscard]] PanGains bed_gains(std::uint32_t bed, std::uint32_t part, std::uint32_t out_channels, const Quat* head = nullptr) noexcept;

}  // namespace jage::audio
