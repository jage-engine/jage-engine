#include "fuzz.hpp"
#include "mp4.hpp"

namespace {
int run(jage::video::Bytes input) {
    (void)jage::video::sound_edit(input);
    (void)jage::video::picture_edit(input);
    jage::video::Tracks tracks;
    jage::video::Info info;
    if (!jage::video::demux(input, tracks, info)) return 0;
    if (!info.valid() || tracks.pictures.empty() || !tracks.pictures.front().sync) return 1;
    for (const auto& frame : tracks.pictures)
        if (frame.bytes.empty() || frame.pts < 0 || frame.pts >= info.duration) return 1;
    return 0;
}
}
JAGE_FUZZ_HARNESS(video_mp4, run, nullptr);
