#pragma once
#include <set>
#include "jage/build/editor_packages.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/menus.hpp"
#include "jage/ui/stylesheet.hpp"
#include "jage/ui/element.hpp"

namespace jage::editor {

struct ModelPreview;

// The last managed table. Listing tools needs no call into project code.
struct EditorCode final : CommandState {
    std::string path;
    std::uint64_t loads = 0, revision = 0;
    std::int64_t reload_ns = 0;
    std::int32_t active = 0, previous = 0;
    std::optional<bool> collected;
    struct Package {
        std::string name, version, path, error;
        std::int32_t handle = 0;
        bool loaded = false;
        std::optional<bool> collected;
        core::json::Array entries;
    };
    build::EditorPackages installed;
    std::vector<Package> packages;
    std::string conflict, package_notice;
    core::json::Array entries, disabled, project_entries;
    void start_packages(Session& s);
    void stop_packages(Session& s, std::string_view name = {});
    void rebuild(Session& s);
    void merge_entries();
    [[nodiscard]] Package* package(std::int32_t handle);
    [[nodiscard]] core::json::Value requirements() const;
    struct Command {
        core::json::Value schema;
        std::vector<CommandParam> params;
        std::vector<std::string> hints;
        std::vector<CommandAsk> asks;
    };
    std::vector<std::unique_ptr<Command>> commands;
    std::vector<EditorCommand> table;
    void update_commands(Session& s);
    void update_drawers(Session& s);
    struct Drawer;
    std::vector<std::shared_ptr<Drawer>> drawers;
    struct Section {
        std::string scope;
        std::uint64_t opened = 0;
        std::vector<std::string> paths;
        std::vector<scene::LocalId> selection;
        std::uint64_t version = 0;
        bool live = false;
        core::json::Array rows;
        std::vector<ui::Stylesheet> styles;
    };
    std::map<std::string, Section> sections;
    struct Window {
        using Previews = std::map<std::string, std::shared_ptr<ModelPreview>, std::less<>>;
        Previews previews;
        std::string title, corner, fault;
        PanelInfo info{};
        Section style;
        core::json::Value view;
        std::uint64_t version = 0;
    };
    std::map<std::string, Window, std::less<>> windows;
    std::map<std::string, core::json::Value> window_states;
    std::set<std::string, std::less<>> corners;
    std::uint64_t windows_revision = 0;
    void update_windows(Session& s);
    bool show_corner(Session& s, std::string_view id, bool show);
    [[nodiscard]] CommandResult invoke(Session& s, std::string_view action, core::json::Object args, std::int32_t handle = 0, std::span<const std::uint8_t> bytes = {});
    [[nodiscard]] core::json::Value list(const Session& s) const;
    void collection(std::int32_t handle, bool done);
};

EditorCode& editor_code(Session& s);
bool prepare_editor_code(std::string& error);
class Panel;
std::unique_ptr<Panel> make_project_panel(Session& s, std::string_view id);
void build_project_overlays(Session& s, ui::Element& stage);
std::string read_panel_styles(EditorCode::Section& section, const core::json::Array& styles);
void attach_panel_styles(ui::Element& root, const EditorCode::Section& section);

}  // namespace jage::editor
