// The compressed animation clip a cache server hands back: deserialize_clip on any bytes returns the tracks, events and motion table or false.
#include "fuzz.hpp"
#include "jage/animation/clip.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::animation::Clip clip;
    (void)jage::animation::deserialize_clip(input, clip);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::animation::Clip clip;
    clip.name = "walk";
    clip.duration = 1.0f;
    clip.frames = 31;
    clip.bones = {"root", "spine"};
    jage::animation::Track track;
    track.bone = 1;
    track.kind = 1;
    track.frames = {0, 30};
    track.values = {1, 2, 3, 4, 5, 6};
    clip.tracks = {track};
    clip.properties = {{"intensity", {0, 30}, {0.0f, 1.0f}}};
    return {jage::animation::serialize_clip(clip), jage::animation::serialize_clip(jage::animation::Clip{})};
}

}  // namespace

JAGE_FUZZ_HARNESS(animation_clip, run, seeds);
