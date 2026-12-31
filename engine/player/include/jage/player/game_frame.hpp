#pragma once

#include <cstdint>
#include <string_view>

namespace jage::ecs { class World; }
namespace jage::sim { class Simulation; }
namespace jage::scripting { class ScriptHost; }

namespace jage::player {

// What a frame of a game does beside its clock, its picture and its window, in the player's loop and in the editor's Play alike.
// A call every frame of a game needs belongs here, never into one of the two loops (manual 26, "The game's frame").
class GameFrame {
public:
    // Before the clock moves: the code hears the frame begin, then the menus open the first screen or ask for a pause.
    // Without a clock no menu is asked: a recording plays back what its game did.
    void begin(scripting::ScriptHost* scripts, sim::Simulation* clock);
    // After the clock's steps: the films of the shown world, `movie_seconds` further, then the engine's services, which run the game's
    // documents, menus and scene loads.
    void services(float dt, double movie_seconds);
    // The frame's last call into the game.
    void end(scripting::ScriptHost* scripts, float dt);

    // The game's sound is the one of the world that is shown: attached for the play at `world`, then once a frame before audio::host_frame at the
    // shown one, its clips under `project`.
    void hear(ecs::World& world);
    void follow(ecs::World& shown, std::string_view project);
    void world_ended(std::uint64_t world);
    void silence();
    [[nodiscard]] std::uint64_t heard() const noexcept { return heard_; }

private:
    std::uint64_t heard_ = 0;
    bool hears_ = false;
};

}  // namespace jage::player
