#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "jage/build/engine_parts.hpp"
#include "jage/platform/operations.hpp"

namespace jage::editor {

class Session;

// From here on a part this engine lacks is asked for in the window, never fetched unasked: in this process and in the children it starts.
void ask_before_engine_parts();
// The build an operation just started runs; it starts again once the parts it lacked are there.
void note_build(const platform::OperationDesc& desc);
// An operation that failed for lack of an engine part: the next frame asks for it.
void note_missing_part(const platform::OperationState& o);
// An install of parts ended: the play, build or compile that waited for one goes on, unless its caller has no project code.
void parts_arrived(Session& s, const platform::OperationState& o);
struct PartChoice {
    std::vector<std::string> names;
    std::uint64_t download = 0;  // a held part counts too: it is fetched when it is damaged
};
// The parts Install Engine Parts fetches: the named ones, held or not, else every one the engine lacks. False with `error` when there is none.
[[nodiscard]] bool choose_parts(std::span<const build::EnginePart> parts, std::vector<std::string> names, PartChoice& out, std::string& error);

}  // namespace jage::editor
