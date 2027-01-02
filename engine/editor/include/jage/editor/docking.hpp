#pragma once
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/platform/window.hpp"

// Docking: a layout is a tree of splits whose leaves are tab groups; floating groups get their own OS windows.
namespace jage::editor {

enum class DockSplit : std::uint8_t { None, Horizontal, Vertical };  // Horizontal: children side by side

struct DockNode {
    DockSplit split = DockSplit::None;
    float ratio = 0.5f;                       // the first child's share
    std::vector<std::string> tabs;            // panel ids of a leaf group
    std::size_t active = 0;                   // active tab
    std::unique_ptr<DockNode> first, second;  // children of a split
    std::uint32_t id = 0;                     // stable per layout for markup names
    [[nodiscard]] bool leaf() const noexcept { return split == DockSplit::None; }
};

struct FloatingGroup {
    std::uint32_t window = 0;  // the group's number, by which its OS window finds it
    float x = 100, y = 100, width = 400, height = 300;
    std::string display;
    std::unique_ptr<DockNode> root;
};

enum class DockEdge : std::uint8_t { Left, Right, Top, Bottom, Center };
enum class DockDropKind : std::uint8_t { None, Left, Right, Top, Bottom, Tab, Floating };

// Live target highlighted while dragging a panel tab.
struct DockDropTarget {
    DockDropKind kind = DockDropKind::None;
    std::string target_panel;
    float x = 0, y = 0, width = 0, height = 0;
    bool bar = false;       // over the group's tab bar: a Tab at `index` among its tabs
    std::size_t index = 0;
};

[[nodiscard]] bool parse_dock_edge(std::string_view name, DockEdge& out) noexcept;  // tab (or nothing), left, right, top, bottom
[[nodiscard]] DockDropTarget compute_dock_drop_zone(float gx, float gy, float gw, float gh, float px, float py,
                                                    std::string_view target_panel, bool single_tab_self);
void place_floating_on_displays(FloatingGroup& group, std::span<const platform::DisplayInfo> displays);

class Session;
class DockLayout {
public:
    DockLayout();
    explicit DockLayout(const Session& session);
    [[nodiscard]] DockNode& root() noexcept JAGE_LIFETIMEBOUND { return *root_; }
    [[nodiscard]] const DockNode& root() const noexcept JAGE_LIFETIMEBOUND { return *root_; }
    [[nodiscard]] std::vector<FloatingGroup>& floating() noexcept JAGE_LIFETIMEBOUND { return floating_; }
    [[nodiscard]] const std::vector<FloatingGroup>& floating() const noexcept JAGE_LIFETIMEBOUND { return floating_; }
    // The default layout: hierarchy and scene with game above project, console, validation and profiler; inspector right.
    void reset_default();
    [[nodiscard]] DockNode* find_panel(std::string_view panel, DockNode** parent_out = nullptr) JAGE_LIFETIMEBOUND;
    [[nodiscard]] bool contains(std::string_view panel) const;
    [[nodiscard]] std::vector<std::string> panels() const;  // every docked and floating panel id
    // operations: every one keeps the tree normalised (no empty groups, no single-child splits)
    [[nodiscard]] bool activate(std::string_view panel);
    [[nodiscard]] bool close(std::string_view panel);
    [[nodiscard]] bool dock(std::string_view panel, std::string_view target_panel, DockEdge edge);  // next to a panel's group
    [[nodiscard]] bool dock_root(std::string_view panel, DockEdge edge);
    [[nodiscard]] bool dock_tab(std::string_view panel, std::string_view target_panel, std::size_t index);  // before tab `index` of the target's group, the own group too
    [[nodiscard]] bool undock(std::string_view panel, float x, float y, float width, float height, std::string_view display = {});  // into a floating group
    [[nodiscard]] bool redock_floating(std::size_t index, std::string_view target_panel, DockEdge edge);
    [[nodiscard]] bool set_ratio(std::uint32_t split_id, float ratio);
    [[nodiscard]] bool reopen(std::string_view panel);  // restores a closed panel to its natural dock group
    [[nodiscard]] const std::string& maximised() const noexcept JAGE_LIFETIMEBOUND { return maximised_; }
    [[nodiscard]] bool is_maximised() const noexcept { return !maximised_.empty(); }
    [[nodiscard]] bool maximise(std::string_view panel);  // toggles when already maximised on panel
    bool unmaximise() noexcept;
    [[nodiscard]] core::json::Value to_json() const;
    [[nodiscard]] bool from_json(const core::json::Value& v);
    [[nodiscard]] std::string text() const;  // one line per node for tests and the CLI
    [[nodiscard]] std::uint32_t next_id() noexcept { return ++ids_; }

private:
    void normalise(std::unique_ptr<DockNode>& node);
    std::unique_ptr<DockNode> root_;
    std::vector<FloatingGroup> floating_;
    std::string maximised_;
    std::uint32_t ids_ = 0;
    const Session* session_ = nullptr;
};

// Per-user named layouts (editor-layouts.json beside editor-state.json; JAGE_EDITOR_LAYOUTS overrides for tests).
[[nodiscard]] std::string layouts_file();
[[nodiscard]] std::vector<std::string> saved_layout_names();
[[nodiscard]] bool save_named_layout(std::string_view name, const core::json::Value& layout_json, std::string& error);
[[nodiscard]] bool load_named_layout(std::string_view name, core::json::Value& out_layout, std::string& error);
[[nodiscard]] bool delete_named_layout(std::string_view name, std::string& error);

// Panel descriptors: the shell instantiates panels by id.
struct PanelInfo { std::string_view id, title; std::string_view shortcut; bool singleton = true; bool overlay = false; };  // overlay: centred over the layout, never docked
[[nodiscard]] std::span<const PanelInfo> panel_infos() noexcept;
[[nodiscard]] const PanelInfo* panel_info(std::string_view id, const Session* session = nullptr) noexcept;
[[nodiscard]] std::vector<const PanelInfo*> window_panel_infos();  // the attribute windows of the registered types (manual 14, "Inspector attributes")

}  // namespace jage::editor
