#pragma once
#include <map>
#include <set>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "jage/core/frame_budget.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/editor/crash_notice.hpp"
#include "jage/editor/asset_thumbs.hpp"
#include "jage/editor/docking.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/start_view.hpp"
#include "jage/platform/window.hpp"
#include "jage/player/player.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/menu.hpp"
#include "jage/ui/painter.hpp"
#include "jage/ui/renderer.hpp"
#include "jage/ui/window_host.hpp"

// The editor application on a ui::WindowHost: one OS window per undocked panel, each with a UI document built from the dock layout.
namespace jage::editor {

constexpr float kAssetPollInterval = 1.0f;  // seconds between two passes of the asset watcher over the assets folder
constexpr double kIdleHeartbeat = 0.5;  // the longest idle wait: the asset watcher, the language server and panel ticks run at least this often

class ViewImages;

// "asset:<relative path>" and "thumb:<pixels>:<relative path>" resolve to a small picture of a texture asset (asset_thumbs.hpp); other assets get none (type tile).
class EditorImageProvider : public ui::ImageProvider {
public:
    // `wait`: an asset's picture is decoded when it is asked for; else it comes with a later frame (pump)
    explicit EditorImageProvider(Session& session, bool wait = true);
    ~EditorImageProvider() override;
    [[nodiscard]] bool resolve(std::string_view source, ui::TextureRef& out, ui::ImagePixels* pixels) override;
    struct Pending { std::uint64_t key; std::uint32_t width, height; std::vector<std::uint8_t> rgba; bool replace = false; bool remove = false; };  // replace: new pixels for an existing key; remove: release GPU texture
    [[nodiscard]] std::vector<Pending> take_pending();
    [[nodiscard]] ViewImages& views() noexcept JAGE_LIFETIMEBOUND { return *views_; }
    [[nodiscard]] AssetThumbs& thumbs() noexcept JAGE_LIFETIMEBOUND { return thumbs_; }
    bool pump_material_previews();
    [[nodiscard]] bool has_ready_material_previews() const;
    void wait_material_previews();
    void set_sync_material_previews(bool sync) noexcept { sync_material_previews_ = sync; }
    void retain_material_previews(const std::set<std::uint64_t>& active, ui::DeviceTextures* textures);
    // A registered image source has a newer picture than the one shown (it finished work off the frame).
    [[nodiscard]] bool registered_sources_moved();
    void retain_registered_sources(const std::set<std::string, std::less<>>& active, ui::DeviceTextures* textures);
    static constexpr std::uint32_t kThumb = 64;
private:
    struct MaterialSlot { std::uint64_t shown_fp = 0, in_flight_fp = 0; ui::TextureRef ref; };
    struct PreviewAsync;
    struct PreviewPicture;
    bool take_preview(MaterialSlot& slot, PreviewPicture item);
    // `picture`, whose key and fingerprint are set, drawn by `draw` on a job in a window and at once without one.
    void draw_beside(MaterialSlot& slot, PreviewPicture picture, std::string_view job, std::function<void(PreviewPicture&)> draw);
    Session& session_;
    AssetThumbs thumbs_;
    std::unique_ptr<ViewImages> views_;
    std::map<std::string, ui::TextureRef> cache_;
    std::vector<Pending> pending_;
    std::string last_splash_;          // the Game panel's preview source ("splash:<time>:<W>x<H>") last drawn
    ui::TextureRef splash_ref_;
    std::uint64_t splash_version_ = 0;  // the session version the preview was drawn at (settings edits touch it)
    std::string last_vfx_;             // the Particle System panel's preview source ("vfx:<id>:<time>:<W>x<H>") last drawn
    ui::TextureRef vfx_ref_;
    std::uint64_t vfx_version_ = 0;
    struct SourceSlot { std::uint64_t revision = 0; ui::TextureRef ref; };
    std::map<std::string, SourceSlot, std::less<>> registered_;  // a registered image source's picture by source text
    std::map<std::uint64_t, MaterialSlot> material_refs_, annotation_refs_;
    std::vector<std::uint64_t> annotation_order_;
    std::shared_ptr<PreviewAsync> preview_async_;
    bool sync_material_previews_ = false;
};

[[nodiscard]] std::uint64_t sprite_sheet_decode_count() noexcept;

class EditorApp {
public:
    EditorApp(Session& session, bool headless);
    ~EditorApp();
    // platform, device, fonts, theme, main window; `starts` is told each part of it as it begins
    [[nodiscard]] bool init(std::string& error, const std::function<void(ui::HostStart)>& starts = {});
    [[nodiscard]] bool open_project(std::string_view folder, std::string& error);
    [[nodiscard]] bool open_project_beside(std::string_view folder, std::string& error);  // in a window the project comes in a later frame
    // the session's project opened or closed, whoever did it: data path, layout, boot scene, the first open's template (manual 14)
    void project_changed();
    // One frame: events, session tick, panel rebuilds, layout; renders and presents only the windows that changed. False: quit.
    // What can wait shares these milliseconds of a frame a person looks at: clients' calls, uploads. Null without a window: nothing waits then.
    static constexpr double kWaitingWorkMs = 4;
    [[nodiscard]] core::FrameBudget* budget() noexcept { return session_.frame_budget; }
    bool frame(float dt);
    // The line about an earlier run's crash, for a window in front of a person; `folder` holds the reports (manual 14, "After a crash").
    void look_for_crashes(std::string_view folder);
    // Seconds the loop may block in platform::wait_events before the next frame: 0 while anything changed, plays or animates.
    [[nodiscard]] double idle_wait() const;
    [[nodiscard]] std::uint64_t repaints() const noexcept { return host_.repaints(); }  // window paints so far (rendered and presented with a display)
    void request_quit() { host_.request_quit(); }
    // Asks about unsaved changes: Save, Don't Save, Cancel. Wait: what the answer writes is still on its way, beside the frames.
    enum class Quit : std::uint8_t { Go, Wait, Stay };
    [[nodiscard]] Quit may_quit();
    [[nodiscard]] Session& session() noexcept { return session_; }
    [[nodiscard]] DockLayout& layout() noexcept JAGE_LIFETIMEBOUND { return layout_; }
    [[nodiscard]] ui::HostWindow& main_window() noexcept JAGE_LIFETIMEBOUND { return host_.main_window(); }
    [[nodiscard]] rhi::Device* device() const noexcept { return host_.device(); }  // the windows' and the scene view's
    [[nodiscard]] const std::vector<std::unique_ptr<ui::HostWindow>>& windows() const noexcept JAGE_LIFETIMEBOUND { return host_.windows(); }
    [[nodiscard]] ui::WindowHost& host() noexcept JAGE_LIFETIMEBOUND { return host_; }
    [[nodiscard]] Panel* panel(std::string_view id) JAGE_LIFETIMEBOUND;
    // Why the editor's own graphics device was lost, empty while it works. The next frame makes a new one; without one the editor ends.
    [[nodiscard]] const std::string& device_lost() JAGE_LIFETIMEBOUND;
    void fit_game_to_tab();  // after layout on the frames leading up to a headless picture
    // headless: renders the main window to RGBA8 (the shell's reference image and `jage editor --screenshot`)
    [[nodiscard]] bool screenshot(std::vector<std::uint8_t>& out, std::string& error);
    void set_size(std::uint32_t width, std::uint32_t height);  // the main window's size in points
    void set_dpi(float scale);                                  // headless: pixels per point of the main window (a window takes its screen's)
    void handle_event(const platform::Event& e);                // one platform event: mouse positions in window points
    void handle_event(ui::HostWindow& w, const platform::Event& e);
    // window commands (also editor commands window.*)
    [[nodiscard]] bool show_panel(std::string_view id);
    // opens a menu of the menu bar, or a submenu ("File/Open Scene"), over the layout
    [[nodiscard]] bool open_menu(std::string_view path);
    // runs a command as a menu row does: one that needs a parameter asks the person for it (manual 14, "Menus")
    void invoke(std::string_view command, const core::json::Value& params);
    void show_annotated_picture(ui::CanvasRenderer& r, bool whole);
    [[nodiscard]] bool annotating();
    // opens the command palette over the layout, filtered by `query`
    [[nodiscard]] bool show_palette(std::string_view query);
    [[nodiscard]] bool undock_panel(std::string_view id);
    [[nodiscard]] bool undock_panel_at(std::string_view id, float x, float y, float width, float height);
    [[nodiscard]] bool dock_floating(std::size_t index, std::string_view target, DockEdge edge);
    [[nodiscard]] std::string window_title();  // "world* - My Game - JAGE": the active scene, its unsaved mark, the project, play mode
    [[nodiscard]] bool maximise_panel(std::string_view id);
    [[nodiscard]] const DockDropTarget& drag_preview() const noexcept { return drag_preview_; }
    void rebuild_all() { rebuild_ = true; }
    [[nodiscard]] std::string theme_text() const { return host_.theme_text(); }  // the loaded editor stylesheet (tokens + controls)
    [[nodiscard]] const std::string& theme_path() const noexcept JAGE_LIFETIMEBOUND { return theme_path_; }
    bool run_shortcut(const platform::Event& e) { return host_.run_shortcut(e); }  // key events against the command shortcuts; true when one ran

private:
    void make_images();
    void give_game_view_the_device();
    [[nodiscard]] bool renew_device();              // a lost device's successor (manual 14, "Device loss"); false: the editor ends
    void build_window(ui::HostWindow& w);
    void build_menu_row(ui::Element& root);         // where the system has no menu bar
    [[nodiscard]] std::vector<ui::MenuItem> rows_of(std::string_view menu);
    struct Typing { std::string field; std::size_t caret = 0, anchor = 0; };  // the text field typed into when a menu opens, and what is selected in it
    [[nodiscard]] std::optional<Typing> typing() const;
    [[nodiscard]] std::vector<ui::MenuItem> rows_of(std::string_view menu, const std::optional<Typing>& typed);
    void text_key(const Typing& typed, ui::Key key);
    [[nodiscard]] bool install_system_menus();      // macOS: the same menus in the system's menu bar
    void list_tools();
    void choose(std::string_view command, const core::json::Value& params);
    void open_overlay(std::string_view id, core::json::Value state);  // "palette", "picker", "files" or "about"
    void close_overlay();
    void build_overlay(ui::Element& root);
    void focus_overlay();
    void build_toolbar(ui::Element& bar);           // undo, redo, save and the title left, play, pause and step centred, palette and layout right
    [[nodiscard]] std::string play_wait_text() const;  // the toolbar's line while a pressed Play waits for the shaders
    [[nodiscard]] std::string title_text();          // the toolbar's: "My Game / world *"
    void build_node(ui::HostWindow& w, ui::Element& parent, DockNode& node);
    void build_tab_group(ui::HostWindow& w, ui::Element& parent, DockNode& node, bool maximised_view = false);
    void update_tab_drag_preview(ui::HostWindow& from, std::string_view pid, float x, float y);
    [[nodiscard]] ui::HostWindow& window_under_drag(ui::HostWindow& from, float& x, float& y);
    void remove_drop_preview(const ui::HostWindow* keep);
    void clear_tab_drag_preview();
    void capture_floating_geometry();
    void close_floating_windows();
    [[nodiscard]] FloatingGroup* floating_group(std::size_t number);
    [[nodiscard]] std::string panel_under_point(ui::HostWindow& w, float x, float y) const;
    bool refresh_panels(ui::HostWindow& w, float dt);  // true when a panel rebuilt
    void prune_material_previews();                  // releases preview GPU textures no longer shown in any Inspector
    void sync_schema_panels();                       // rebuilds schema-bound panels right after a safe-point registration
    void fly_camera(float dt);
    void sync_fly_pointer();  // the pointer hidden and captured while the right button flies, let go at its place after
    void sync_floating_windows();
    void sync_game_view();  // the Game tab's visibility, window and scale from the dock layout; a closed tab releases its host
    [[nodiscard]] bool scene_in_front() const;
    bool run_editor_shortcut(const ui::Shortcut& pressed);
    void finish_pending_release();
    bool host_event(ui::HostWindow* w, const platform::Event& e);  // the game's events with play focus and the fly keys before the host's
    // The editor's device frame: the Game View's render gate and the windows open it once, the frame's end closes it (manual 14, "Game view").
    static void open_device_frame(void* user);
    static void end_device_frame(void* user);
    [[nodiscard]] bool starts_empty() const noexcept { return session_.start_view && !session_.has_project(); }
    CrashNotice crash_notice_;
    void build_crash_notice(ui::Element& root);
    StartView start_;  // shown in place of the dock while no project is open (manual 14, "The start view")
    void build_tour(ui::Element& root);   // the tour's coach mark and the outline of its anchor (manual 14, "The tour")
    void place_tour(ui::HostWindow& w);   // beside its anchor, after a layout
    Session& session_;
    void bind_questions();       // the session's questions as native dialogs
    std::uint64_t parts_seen_ = 0;  // the session's engine_parts_revision the fonts know
    bool check_disk_ = false;    // a window got the focus: other programs may have written the open scenes
    bool came_back_ = false;     // and not from a box of the editor's own: a question that Cancel put off comes again
    std::int64_t box_seen_ = 0, box_until_ = 0;  // the newest box a frame knows of, and until when a focus is the one it gave back
    core::FrameBudget budget_{kWaitingWorkMs};
    bool headless_, rebuild_ = true, raised_ = false, inspector_locked_ = false;
    platform::WindowId fly_window_ = 0;  // where the button went down that may look around
    platform::MouseButton fly_button_ = platform::MouseButton::Right;
    bool fly_captured_ = false;
    // A press that may still be a click: at most the points a left click may move, and no longer than a double click may take.
    static constexpr float kClickPoints = 3, kClickSeconds = 0.5f, kClickFrame = 0.1f;  // a slow frame counts kClickFrame
    struct RightClick {
        platform::WindowId window = 0;
        platform::MouseButton button = platform::MouseButton::Right;  // the left one with Control on a Mac
        float x = 0, y = 0, dx = 0, dy = 0, held = 0;
        bool open = false;
    };
    RightClick right_click_;
    bool scene_menu_due_ = false;
    void open_scene_menu();
    std::uint64_t framed_project_ = 0;  // the session's project revision the window was built for
    const scene::Project* shown_opening_ = nullptr;  // the project whose opening the window shows; only compared
    std::uint64_t framed_tour_ = 0;     // the tour's revision the window was built for
    unsigned picture_frames_ = 0;
    std::uint64_t timed_plays_ = 0;     // the session's play modes whose start: line is written
    std::string view_error_;       // the scene view's last render error, logged once
    std::uint64_t framed_version_ = 0, framed_console_ = 0, framed_schema_ = 0;  // the session and schema as the last frame left them
    float asset_poll_ = kAssetPollInterval;  // seconds since the last asset watcher pass: the first frame polls
    bool frame_open_ = false;   // the device frame is open: under the services' lock
    bool scene_rendered_this_frame_ = false;  // SceneView::render_in_frame ran in this EditorApp::frame
    std::string game_error_;    // the Game View's last error, logged once
    const ui::HostWindow* game_host_window_ = nullptr;  // the window found last holding the Game tab (compared, never read)
    platform::WindowId game_window_ = 0;
    ui::WindowHost host_;
    std::string device_lost_;
    static constexpr std::int64_t kSecondLossNs = 60'000'000'000;  // a second loss within it ends the editor
    std::int64_t lost_at_ns_ = 0;  // the last loss a new device followed
    std::shared_ptr<EditorImageProvider> images_;
    std::shared_ptr<const std::vector<std::uint8_t>> annotated_picture_;  // the one the windows' renderer holds
    std::map<std::string, std::unique_ptr<Panel>> panels_;
    // the content element of every shown panel as build_window left it, per window: no frame walks the tree for one
    std::map<const ui::HostWindow*, std::vector<std::pair<std::string, ui::Element*>>> contents_;
    std::vector<std::string> stood_;  // the panels a window showed until the build that runs
    [[nodiscard]] ui::Element* content(const ui::HostWindow& w, std::string_view id) const noexcept;
    static constexpr double kStatusSeconds = 6;  // a message that is no error leaves the status bar after this long
    void show_status(ui::Element& bar);
    void build_work(ui::Element& parent, const Session::RunningWork& w, const std::string& name);
    [[nodiscard]] static std::string memory_text();  // "11.2 GB", the process's footprint
    [[nodiscard]] static std::string work_amount(const Session::RunningWork& w);  // "42 %", "12 s" without a known length
    [[nodiscard]] const ConsoleEntry* status_entry() const;  // the unread error, else the newest sentence for a few seconds; null: nothing to say
    [[nodiscard]] std::string status_key() const;  // what the bar shows: it is built again when this moves
    std::string status_key_;
    double status_age_ = 0;    // seconds since the console moved
    double memory_age_ = 0;    // seconds since the status bar read the footprint
    bool work_open_ = false;  // the list of everything that runs stands above the bar
    void fill_window(ui::HostWindow& w);  // the window's elements into its emptied root
    std::uint64_t status_revision_ = 0;  // the console revision the status bar shows
    DockLayout layout_{session_};
    std::uint64_t windows_revision_ = 0;
    std::vector<std::string> project_panels_;
    std::string theme_path_;
    std::uint64_t menu_preferences_ = 0;
    std::string settings_shortcut_;
    bool system_menus_ = false;  // the menus are in the system's menu bar: no row in the window
    std::string tools_shown_;    // the state the open Tools menu shows
    std::string overlay_;        // the overlay panel over the layout, empty for none
    struct Choice { std::string command; core::json::Value params; };
    std::unique_ptr<Choice> choice_;  // what an overlay handed over, taken in the next frame; an empty command only closes it
    bool scene_keys(ui::HostWindow* w);
    void follow_keys(ui::HostWindow& w, const platform::Event& e);  // where the keys go, and the one held down
    bool outline_key(ui::HostWindow* w, const platform::Event& e);
    bool release_pending_ = false;
    std::uint64_t framed_work_ = 0;  // core::work_revision of the last frame
    std::string window_title_;   // as the window shows it
    std::string toolbar_key_;  // title, play and pause state the toolbar was built for
    std::uint32_t drag_split_ = 0;
    std::string drag_tab_;
    bool drag_active_ = false;
    ui::HostWindow* drag_window_ = nullptr;
    DockDropTarget drag_preview_;
    float drag_start_x_ = 0, drag_start_y_ = 0;
    std::string last_tab_click_;
    std::int64_t last_tab_click_ns_ = 0;
    std::string hovered_panel_, pressed_panel_;  // pressed_panel_: the one the keys went to last
    LaterAnswer quit_answer_;  // the closing question's, while its save runs
};

// The project `jage editor` starts with, opened in `app`: 0, else the exit code after the reason went to stdout and, in a person's run, into a message box.
[[nodiscard]] int open_start_project(EditorApp& app, const Session& s, std::string_view project, bool persons, bool beside = false);
[[nodiscard]] std::string editor_theme_path();  // engine/editor/theme/editor.uss next to the binary or in the checkout

}  // namespace jage::editor
