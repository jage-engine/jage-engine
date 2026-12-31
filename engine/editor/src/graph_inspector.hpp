#pragma once
#include <span>
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"

namespace jage::editor {
void graph_color_to_picker(std::span<double> rgba);
void graph_inspector(Session& session, ui::Element& parent, scene::LocalId id);
// Binds a graph as the project holds it; in a window a job reads it and the bound one serves meanwhile. False with the reason while there
// is none: a `drawn` panel builds again after the read, a command answers through after_graphs. One another command waits on reads it here.
[[nodiscard]] bool hold_graph(Session& session, std::uint64_t id, bool drawn, std::string& error);
// Whether a graph a command or the preview went without is still being read.
[[nodiscard]] bool lacks_graphs(Session& session);
// The answer of a command: one that failed for want of such a graph runs again once it is in.
[[nodiscard]] CommandResult after_graphs(Session& session, std::string_view command, const CommandArgs& args, CommandResult answer);
void step_graph_reads(Session& session);  // every frame: starts the reads that waited for the asset index or for a read before
}
