#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "jage/animation/rewind.hpp"
#include "jage/editor/session.hpp"
#include "jage/ui/canvas.hpp"

// What the editor looks back at: the figures of the play, or a file (manual chapter 32, "Rewind").
namespace jage::editor {

struct RewindDesk : CommandState {
    bool keeps = true;                     // every play is recorded
    std::shared_ptr<animation::rewind::Recording> look;  // null while the play runs on
    bool in_play = false;                  // `look` is of the world that plays, which draws its past frame itself
    std::string file;                      // the one `look` came from
    std::uint64_t world = 0;               // the play it saw last
    std::uint64_t figure = 0;              // the chosen one of the play, 0: the first
    std::ptrdiff_t frame = -1;             // the one shown, in `look`
    std::uint64_t revision = 0;            // counts what the window shows
    std::string note;                      // what the last button did
};
[[nodiscard]] RewindDesk& rewind_desk(Session& s);
[[nodiscard]] RewindDesk* find_rewind_desk(Session& s);
// The play's figure the window shows; invalid without one.
[[nodiscard]] ecs::Entity rewind_figure(Session& s);
// Stops the play where it is and takes its last seconds up, unless something is looked at already.
[[nodiscard]] bool rewind_look(Session& s, std::string& error);
// Shows a frame of what is looked at, clamped to its ends.
void rewind_seek(Session& s, std::ptrdiff_t frame);
// Ranks the rows of a tick of a look, or of every change of its take below 0; a capture may be copying it on another thread.
void rank_look(animation::rewind::Recording& r, std::ptrdiff_t tick);
// The last seconds of the chosen figure stay on the desk when its play ends.
void keep_rewind(Session& s);

struct RewindLine {
    schema::Vec3 a, b;
    float width = 1;
    ui::Color color;
};
// The shown frame in the Scene view: the path asked for, the take's, the feet's contacts, what the solvers aimed at, and of a file its bones.
[[nodiscard]] std::vector<RewindLine> rewind_lines(Session& s);

}  // namespace jage::editor
