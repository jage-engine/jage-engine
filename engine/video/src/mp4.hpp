#pragma once
#include "jage/video/video.hpp"
#include <span>

namespace jage::video {
using Bytes = std::span<const std::uint8_t>;
struct Sample {
    Bytes bytes;
    double pts = 0;
    bool sync = false;
};
struct Tracks {
    std::vector<Sample> pictures, audio;
    unsigned skip = 0;  // sound frames before the first one heard
    double delay = 0;   // seconds of silence before it
};
bool demux(Bytes file, Tracks& tracks, Info& info);
struct TrackEdit {
    double delay = 0;  // leading gap in movie time
    double skip = 0;   // media start in track time
    double end = 0;    // end in movie time, zero without a duration
    bool understood = true;
    [[nodiscard]] double movie_time(double pts) const { return pts - skip + delay; }
    [[nodiscard]] double media_time(double seconds) const { return seconds - delay + skip; }
    [[nodiscard]] bool write_sound(jage::assets::AudioClip& pcm, double pts, Bytes packet) const;
};
[[nodiscard]] TrackEdit sound_edit(Bytes file);
[[nodiscard]] TrackEdit picture_edit(Bytes file);
// where each track names its edit list: the four bytes `edts` in the file
[[nodiscard]] std::vector<std::size_t> edit_lists(Bytes file);
}  // namespace jage::video
