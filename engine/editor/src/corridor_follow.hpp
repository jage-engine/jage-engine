#pragma once
#include <cstddef>

// The ground under a spline's corridor follows every edit of the spline, its sweep, its place or the corridor, wherever the edit came from
// (manual 14, "Spline tool"): in the edit's undo step, and live while a pointer drag runs.
namespace jage::editor {

class Session;

// The pointer drag is over: the ground is written in the drag's step, or stays as it was when the drag was taken back. With a frame loop a
// job builds it and the tick after it writes it; the view shows the drag's ground until then.
void corridor_follow_end(Session& s);
void corridor_follow_finish(Session& s);  // a ground still being built is written now: before the next edit, an undo, a save or play
[[nodiscard]] double corridor_follow_ms(Session& s);  // the last follow from its start to the files in ms, -1 when the last edit moved no ground

}  // namespace jage::editor
