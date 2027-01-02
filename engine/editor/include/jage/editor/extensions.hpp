#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/json.hpp"
#include "jage/core/registry.hpp"
#include "jage/editor/mcp.hpp"

// What a library the editor does not link adds to every session, the Window menu and the debug channel (manual 14, "Extensions").
namespace jage::ecs { class World; }
namespace jage::renderer { class Renderer; struct RenderSettings; }
namespace jage::replication { class Session; }
namespace jage::ui { class Element; }

namespace jage::editor {

class Panel;

// Called on the frame's thread: open after a project opened, events per pass of asset events under the asset lock,
// tick at the start of each session tick without the lock, closing before a project closes and when a session with a project ends.
struct SessionHook {
    std::string_view name;
    void (*project_opened)(Session& session) = nullptr;
    void (*asset_events)(Session& session, std::span<const assets::ChangeEvent> events) = nullptr;
    void (*tick)(Session& session) = nullptr;
    void (*project_closing)(Session& session) = nullptr;
    void (*before_edit)(Session& session) = nullptr;  // before a command that records, edit.undo and edit.redo among them
    void (*after_edit)(Session& session, std::string_view command, const Session::EditMark& began) = nullptr;  // after one that succeeded; `began`: before it
    void (*play_starting)(Session& session) = nullptr;  // before each kind of Play, with the documents as they are edited
    void (*device_closing)(Session& session) = nullptr;  // the editor ends, its project still open: what a library made on the graphics device goes now
};
extern core::Registry<SessionHook> session_hook_registry;

// A panel id a built-in panel has is refused with an error.
struct PanelEntry {
    std::string_view id, title;
    std::unique_ptr<Panel> (*make)() = nullptr;
    std::string_view menu_beside{};  // a built-in panel whose group of the Window menu it joins; empty: the last group
    int chapter = 0;                 // the manual chapter its "?" opens; 0: no "?"
    std::string_view page{};         // in place of a chapter a page of a package of the project: "<package>/<file below its folder>"
};
extern core::Registry<PanelEntry> panel_registry;
[[nodiscard]] std::unique_ptr<Panel> make_registered_panel(std::string_view id);

// A layout a library brings, listed under Window > Layouts; one a person saves under its title takes its place.
struct LayoutEntry {
    std::string_view id, title;  // `layout.load` takes both
    std::string_view layout;     // JSON as `layout.save` writes it
};
extern core::Registry<LayoutEntry> layout_registry;

// The server session of multiplayer play, null while none plays.
[[nodiscard]] replication::Session* play_server_session(Session& session);

// The debug channel's class of a library's command (manual 44), registered beside the command; the editor's own are in its table.
struct ChannelClassEntry {
    std::string_view tool;
    ChannelClass cls = ChannelClass::None;
    std::string_view refused, reason;  // Checked: the argument it refuses; Full: why
};
extern core::Registry<ChannelClassEntry> channel_class_registry;

// An Image src "<scheme>:...", one picture per source text; `revision` returns at once and starts newer work off the frame
// (`wait` finishes it first), `render` copies the ready picture out; both on the frame thread (manual 14, "Extensions").
struct ImageSource {
    std::string_view scheme;  // without the colon
    std::uint64_t (*revision)(Session& session, std::string_view source, bool wait) = nullptr;
    bool (*render)(Session& session, std::string_view source, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& rgba) = nullptr;
};
extern core::Registry<ImageSource> image_source_registry;

// A view has a stable Image src. Its description costs no draw and does no work beyond reporting the size and revision.
struct ViewInfo {
    std::uint32_t width = 0, height = 0;
    std::uint64_t revision = 0;
    bool operator==(const ViewInfo&) const = default;
};

struct ViewAssets;
struct ViewFrame {
    renderer::Renderer& renderer;
    renderer::RenderSettings& settings;  // set view or frame_camera here
    bool first, wait;  // first use of this renderer, a picture that asks for finished work
    std::unique_ptr<CommandState>& state;  // optional, owned by this view until it closes
    ViewAssets& assets;
    // Keep the previous picture and ask again next frame while the project's meshes and materials load.
    [[nodiscard]] bool load(Session& session, std::span<const std::uint64_t> ids) const;
};

struct ViewSource {
    std::string_view scheme;
    ViewInfo (*describe)(Session& session, std::string_view source, bool has_device) = nullptr;
    // The world and settings.view stay the library's until the end of the frame. Null keeps the previous picture.
    ecs::World* (*prepare)(Session& session, std::string_view source, ViewFrame frame) = nullptr;
};
extern core::Registry<ViewSource> view_source_registry;

// A button the Inspector shows in a component's box: `params` gives the command's parameters, false hides the button.
struct InspectorAction {
    std::string_view component, id, label, command;
    bool (*params)(Session& session, std::string_view entity, const core::json::Value& component_value, core::json::Value& out) = nullptr;
};
extern core::Registry<InspectorAction> inspector_action_registry;

// What the Inspector shows of a library's own document (manual 14, "Extensions"), from `show_in_inspector` until an object or an asset is chosen.
struct InspectorContent {
    std::string_view id;
    std::uint64_t (*revision)(Session& session) = nullptr;  // another number builds the content again, 0: nothing to show now
    void (*build)(Session& session, ui::Element& parent) = nullptr;
};
extern core::Registry<InspectorContent> inspector_content_registry;
// Gives the Inspector to a registered content, the selection stays; an empty id gives it back. False for an unknown id.
bool show_in_inspector(Session& session, std::string_view id);

// A word of a library in the corner of the Scene view, asked each frame on the frame thread; empty: none (manual 14, "Extensions").
struct ViewNote {
    std::string_view id;
    std::string_view (*text)(Session& session) = nullptr;
};
extern core::Registry<ViewNote> view_note_registry;

}  // namespace jage::editor

#define JAGE_EDITOR_SESSION_HOOK(...) JAGE_REGISTER(::jage::editor::session_hook_registry, ::jage::editor::SessionHook{__VA_ARGS__})
#define JAGE_EDITOR_PANEL(...) JAGE_REGISTER(::jage::editor::panel_registry, ::jage::editor::PanelEntry{__VA_ARGS__})
#define JAGE_EDITOR_LAYOUT(...) JAGE_REGISTER(::jage::editor::layout_registry, ::jage::editor::LayoutEntry{__VA_ARGS__})
#define JAGE_EDITOR_CHANNEL_CLASS(...) JAGE_REGISTER(::jage::editor::channel_class_registry, ::jage::editor::ChannelClassEntry{__VA_ARGS__})
#define JAGE_EDITOR_IMAGE_SOURCE(...) JAGE_REGISTER(::jage::editor::image_source_registry, ::jage::editor::ImageSource{__VA_ARGS__})
#define JAGE_EDITOR_VIEW_SOURCE(...) JAGE_REGISTER(::jage::editor::view_source_registry, ::jage::editor::ViewSource{__VA_ARGS__})
#define JAGE_EDITOR_INSPECTOR_ACTION(...) JAGE_REGISTER(::jage::editor::inspector_action_registry, ::jage::editor::InspectorAction{__VA_ARGS__})
#define JAGE_EDITOR_VIEW_NOTE(...) JAGE_REGISTER(::jage::editor::view_note_registry, ::jage::editor::ViewNote{__VA_ARGS__})
#define JAGE_EDITOR_INSPECTOR_CONTENT(...) JAGE_REGISTER(::jage::editor::inspector_content_registry, ::jage::editor::InspectorContent{__VA_ARGS__})
