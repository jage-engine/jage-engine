#pragma once
#include "jage/video/video.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include <map>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN


namespace jage::renderer { class Renderer; }
namespace jage::video {
struct VideoPlayer {
    jage::schema::StringId file{}, bus{}, alias{};
    float volume = 1;
    bool loop = false, playing = true;
    std::uint32_t play_serial = 0, seek_serial = 0;
    float seek_seconds = 0;
    std::uint64_t texture = 0;
    float seconds = 0, duration = 0;
    std::uint32_t loops = 0;
    bool finished = false, failed = false;
};
struct VideoStarted { jage::schema::EntityRef entity; };
struct VideoLooped { jage::schema::EntityRef entity; };
struct VideoFinished { jage::schema::EntityRef entity; };
struct VideoFailed { jage::schema::EntityRef entity; };
class Presentation {
public:
    void update(jage::ecs::World* world, jage::renderer::Renderer& renderer, double dt);
    void clear(jage::renderer::Renderer& renderer);
    [[nodiscard]] bool idle(jage::ecs::World* world) const;  // neither a film of the last update nor a VideoPlayer in `world`
    std::vector<VideoStarted> started;
    std::vector<VideoLooped> looped;
    std::vector<VideoFinished> finished;
    std::vector<VideoFailed> failed;
private:
    struct State {
        Player player{jage::audio::engine()};
        VideoPlayer request;
        Frame frame;
        std::uint64_t image = 0, target = 0;
        bool seen = false, ready = false, done = false;
        void release(jage::renderer::Renderer& renderer);
    };
    std::uint64_t world_ = 0;
    std::map<std::uint64_t, State> players_;
};
}
JAGE_SCHEMA_TRAITS_NAMED(jage::video::VideoPlayer, "VideoPlayer");
JAGE_SCHEMA_TRAITS_NAMED(jage::video::VideoStarted, "VideoStarted");
JAGE_SCHEMA_TRAITS_NAMED(jage::video::VideoLooped, "VideoLooped");
JAGE_SCHEMA_TRAITS_NAMED(jage::video::VideoFinished, "VideoFinished");
JAGE_SCHEMA_TRAITS_NAMED(jage::video::VideoFailed, "VideoFailed");

JAGE_FP_STRICT_END
