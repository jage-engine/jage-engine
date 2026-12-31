#include "jage/player/game_frame.hpp"

#include "jage/audio/audio.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/player/player.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/host.hpp"

namespace jage::player {

void GameFrame::begin(scripting::ScriptHost* scripts, sim::Simulation* clock) {
    if (scripts != nullptr) scripts->begin_frame();
    if (clock != nullptr) scripting::bindings::menu_boundary(*clock);
}

void GameFrame::services(float dt, double movie_seconds) {
    advance_movies(movie_seconds);
    scripting::bindings::frame(dt);
}

void GameFrame::end(scripting::ScriptHost* scripts, float dt) {
    if (scripts != nullptr) scripts->end_frame(dt);
}

void GameFrame::hear(ecs::World& world) {
    heard_ = world.id();
    hears_ = true;
}

void GameFrame::follow(ecs::World& shown, std::string_view project) {
    if (!hears_ || shown.id() == heard_) return;
    audio::switch_world(heard_, shown, project);
    heard_ = shown.id();
}

void GameFrame::world_ended(std::uint64_t world) {
    if (heard_ == world) heard_ = 0;
}

void GameFrame::silence() {
    if (heard_ != 0) audio::detach_world_id(heard_);
    heard_ = 0;
    hears_ = false;
}

}  // namespace jage::player
