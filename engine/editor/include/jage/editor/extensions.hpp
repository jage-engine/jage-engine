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
namespace jage::replication { class Session; }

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

// The server session of multiplayer play, null while none plays.
[[nodiscard]] replication::Session* play_server_session(Session& session);

// The debug channel's class of a library's command (manual 44), registered beside the command; the editor's own are in its table.
struct ChannelClassEntry {
    std::string_view tool;
    ChannelClass cls = ChannelClass::None;
    std::string_view refused, reason;  // Checked: the argument it refuses; Full: why
};
extern core::Registry<ChannelClassEntry> channel_class_registry;

// What Undo does with a library's recorded command (manual 14, "What an undo takes back"), registered beside the command; the editor's own are in its table.
struct UndoAnswerEntry {
    std::string_view command;
    bool undone = false;
    std::string_view note;  // undone: what comes back; else why no undo takes it back
};
extern core::Registry<UndoAnswerEntry> undo_answer_registry;

// An Image src "<scheme>:...", one picture per source text; `revision` returns at once and starts newer work off the frame
// (`wait` finishes it first), `render` copies the ready picture out; both on the frame thread (manual 14, "Extensions").
struct ImageSource {
    std::string_view scheme;  // without the colon
    std::uint64_t (*revision)(Session& session, std::string_view source, bool wait) = nullptr;
    bool (*render)(Session& session, std::string_view source, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& rgba) = nullptr;
};
extern core::Registry<ImageSource> image_source_registry;

// A button the Inspector shows in a component's box: `params` gives the command's parameters, false hides the button.
struct InspectorAction {
    std::string_view component, id, label, command;
    bool (*params)(Session& session, std::string_view entity, const core::json::Value& component_value, core::json::Value& out) = nullptr;
};
extern core::Registry<InspectorAction> inspector_action_registry;

}  // namespace jage::editor

#define JAGE_EDITOR_SESSION_HOOK(...) JAGE_REGISTER(::jage::editor::session_hook_registry, ::jage::editor::SessionHook{__VA_ARGS__})
#define JAGE_EDITOR_PANEL(...) JAGE_REGISTER(::jage::editor::panel_registry, ::jage::editor::PanelEntry{__VA_ARGS__})
#define JAGE_EDITOR_CHANNEL_CLASS(...) JAGE_REGISTER(::jage::editor::channel_class_registry, ::jage::editor::ChannelClassEntry{__VA_ARGS__})
#define JAGE_EDITOR_UNDO_ANSWER(...) JAGE_REGISTER(::jage::editor::undo_answer_registry, ::jage::editor::UndoAnswerEntry{__VA_ARGS__})
#define JAGE_EDITOR_IMAGE_SOURCE(...) JAGE_REGISTER(::jage::editor::image_source_registry, ::jage::editor::ImageSource{__VA_ARGS__})
#define JAGE_EDITOR_INSPECTOR_ACTION(...) JAGE_REGISTER(::jage::editor::inspector_action_registry, ::jage::editor::InspectorAction{__VA_ARGS__})
