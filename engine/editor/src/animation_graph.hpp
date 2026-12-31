#pragma once
#include <memory>
#include <string>
#include <string_view>

#include "jage/animation/graph.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"

// Animator graphs in the editor: the commands anim.graph.* and the Animation Graph panel (manual 32, "Editor").
namespace jage::editor {

// The graph as its file holds it, with `live` as the running game plays it while an edit of it waits for Keep.
[[nodiscard]] bool load_graph(Session& s, const std::string& path, bool live, animation::Graph& out, std::string& error);
[[nodiscard]] bool graph_waits_for_keep(Session& s, const std::string& path);
[[nodiscard]] std::string graph_path_of(Session& s, std::uint64_t id);  // below assets/, empty for a graph of no file
// One step back or forth among the edits that wait for Keep.
[[nodiscard]] CommandResult step_live_graph(Session& s, const std::string& path, bool undo);
void drop_live_graphs(Session& s);  // the play ends
void link_animation_graph_commands() noexcept;
[[nodiscard]] std::unique_ptr<Panel> make_animation_graph_panel();
// The settings of what is chosen in that panel, as the Inspector shows them.
class GraphSettings {
public:
    GraphSettings();
    ~GraphSettings();
    bool build(Session& s, ui::Element& root);  // false: nothing is chosen
private:
    struct Of;
    std::unique_ptr<Of> of_;
};

}  // namespace jage::editor
