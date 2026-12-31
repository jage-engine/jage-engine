#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/editor/csg.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/shader_wait.hpp"
#include "jage/platform/window.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::player::annotate { struct KeptDraft; }
namespace jage::player { class Host; struct FirstPicture; }
namespace jage::renderer { class RendererStart; }
namespace jage::rhi { class PipelineRecording; }

// The Game View (manual 14, "Game view"): the game's own frame drawn by an embedded player::Host on the editor's device, in Edit Mode
// from the edit mirror without game code, in Play Mode from the play world; the Game tab shows its target.
namespace jage::editor {

class IdPass;
class IdPrograms;

inline constexpr std::uint64_t kGameViewImageKey = 0x5f1e7d0a11ce0002ull;  // the canvas key the Game tab draws the target under

// A target shape: `free` fills the tab, `aspect` is the largest rect of width:height inside it, `resolution` is that many pixels.
struct GamePreset {
    std::string name, kind = "free";
    std::uint32_t width = 0, height = 0;  // aspect: the ratio; resolution: pixels
    float dpi_scale = 1;                  // resolution: the target's pixels per point
    platform::SafeArea safe_insets;       // points
    std::string orientation;              // empty, portrait or landscape
    bool builtin = false;
};
[[nodiscard]] const std::vector<GamePreset>& builtin_game_presets();
[[nodiscard]] core::json::Value preset_json(const GamePreset& p);
[[nodiscard]] bool preset_from_json(const core::json::Value& v, GamePreset& out, std::string& error);

class GameView final : public CommandState {
public:
    // The device frame's owner: `open` opens one unless one is open (the embedded host's render gate), `end` ends an open one.
    struct FrameOwner { void (*open)(void* user) = nullptr; void (*end)(void* user) = nullptr; void* user = nullptr; };
    struct Placement { float x = 0, y = 0, width = 0, height = 0; };  // the image inside the tab, window points
    struct Stats { std::uint64_t renders = 0, retargets = 0, binds = 0, releases = 0; double cpu_ms = 0, gpu_ms = 0; };

    explicit GameView(Session& session);
    ~GameView() override;
    GameView(const GameView&) = delete;
    GameView& operator=(const GameView&) = delete;

    // The editor app's device and frame owner; without one the view makes its own device at its first render and owns its frames.
    void use_device(rhi::Device* device, FrameOwner owner);
    [[nodiscard]] rhi::Device* device() const noexcept { return device_; }
    // The next host's renderer is made: in a window the first call starts it beside the frames, and a pressed Play waits for it.
    [[nodiscard]] bool renderer_ready();
    void record_pipelines(bool playing);
    void renderer_progress();
    [[nodiscard]] bool renderer_starts() const noexcept;  // it is being made beside the frames

    // The tab: shown (the active tab of its group), its window and that window's pixels per point, its image area in window points.
    void set_visible(bool visible);
    [[nodiscard]] bool visible() const noexcept { return visible_; }
    void set_window(platform::WindowId window, float pixels_per_point);
    void set_area(float x, float y, float width, float height);
    [[nodiscard]] bool has_area() const noexcept { return area_w_ > 0 && area_h_ > 0; }

    // Presets: the built-in list, then the user's (the preferences of the project); the chosen one by name.
    [[nodiscard]] std::vector<GamePreset> presets() const;
    [[nodiscard]] const GamePreset& preset() const;
    bool choose(std::string_view name, std::string& error);
    bool add_preset(const GamePreset& preset, std::string& error);
    bool remove_preset(std::string_view name, std::string& error);
    [[nodiscard]] const std::vector<GamePreset>& user_presets() JAGE_LIFETIMEBOUND { sync_choices(); return user_presets_; }
    void set_user_presets(std::vector<GamePreset> presets, std::string_view chosen);  // as an undo gives them back
    // The other choices game.configure sets; each is kept in the preferences.
    bool configure(const core::json::Value& params, std::string& error);
    [[nodiscard]] const std::string& source() const noexcept { return source_; }  // game or splash
    [[nodiscard]] bool show_on_play() const noexcept { return show_on_play_; }
    [[nodiscard]] bool focus_on_play() const noexcept { return focus_on_play_; }  // Play gives the view play focus at once
    [[nodiscard]] bool one_to_one() const noexcept { return one_to_one_; }
    // 1:1 on a target larger than the tab: the image moves by window points, kept inside its overflow.
    void pan(float dx, float dy);
    [[nodiscard]] float pan_x() const noexcept { return pan_x_; }
    [[nodiscard]] float pan_y() const noexcept { return pan_y_; }
    // A preset for one render only (game.render): nothing chosen or saved; null ends it.
    void set_override(const GamePreset* preset);
    bool cut_camera(std::string& error);  // the next frame is a camera cut, drawn in Edit Mode too
    [[nodiscard]] bool statistics() const noexcept { return statistics_; }
    [[nodiscard]] bool selecting() const noexcept { return select_; }
    [[nodiscard]] CommandResult pick(std::uint32_t x, std::uint32_t y, std::string_view mode = "replace");
    // Interact (Edit Mode): pointer and keys reach the UI documents, so hover, focus and pressed styles show; off releases them.
    [[nodiscard]] bool interact() const noexcept { return interact_; }

    // The target in pixels and its pixels per point; the image's place in the tab.
    void target_size(std::uint32_t& width, std::uint32_t& height, float& scale) const;
    [[nodiscard]] Placement placement() const;

    // The world the view shows now: the play world, else the edit mirror's; read at the time of use, never kept.
    [[nodiscard]] ecs::World* current_world() const;
    // Edit Mode with scene documents shown: seconds until the next look at their files (hot reload, every 0.25 s); 1e9 when none.
    [[nodiscard]] double look_wait() const;
    // Something the next frame shows changed (Edit Mode), or play mode runs.
    [[nodiscard]] bool stale() const { return !awake().empty(); }
    [[nodiscard]] std::string_view awake() const;  // why the next frame draws; empty at rest
    [[nodiscard]] const ShaderWait& shader_wait() const noexcept JAGE_LIFETIMEBOUND { return shader_wait_; }
    // The first picture of a running game lacks a draw whose shaders are being made: the game stands still behind it.
    [[nodiscard]] bool picture_waits() const noexcept;
    // The tab stays empty under the start's line: such a picture, or a streamed world whose ground is not in. A game that shows a screen of
    // its own meanwhile, its loading screen, is shown.
    [[nodiscard]] bool picture_hidden() const;
    [[nodiscard]] bool first_picture_comes() const;  // Edit Mode: the picture of `target` has no ambient light yet
    void redraw() noexcept { drawn_ = false; }  // the next Edit Mode frame draws (a reload outside an edit)
    // The meshes and materials the view's renderer awaits: read and decoded off the frame, drawn from the frame they bind.
    [[nodiscard]] std::size_t assets_loading() const;
    [[nodiscard]] bool asset_changes() const;
    // The host's targets went back to the device: the tab was hidden, or waits for a play, for kRestAfterNs (manual 14, "Views at rest").
    [[nodiscard]] bool asleep() const noexcept { return asleep_; }
    static constexpr std::int64_t kRestAfterNs = 3'000'000'000;
    [[nodiscard]] std::size_t impostors_left() const;  // still to be captured or baked: a picture taken now shows their meshes, and says so
    // The editor frame, outside the owner's device frame: a frame a stray gate call opened is ended, then the host's pump.
    void begin_frame();
    // Inside the owner's frame, once per editor frame while visible: Edit Mode syncs the mirror and runs the services' frame first.
    bool present(float dt, std::string& error);
    // In a device frame of its own, waited for (commands, tests, the headless editor); `capture` reads the frame back.
    bool render_now(std::string& error, std::vector<std::uint8_t>* capture = nullptr, std::uint32_t* width = nullptr, std::uint32_t* height = nullptr,
                    bool settle = true);  // settle off: the frame as it stands, no time passes in it
    // What the last frame lacks of what is still read or made beside it, by name; before the first frame it starts what draws it.
    [[nodiscard]] ViewLacks lacks();
    // render_now for a picture a command writes. Without a window it waits for the shaders and pipelines that are being made; in one nothing
    // waits here: the command runs once `lacks` names nothing (picture_later).
    bool render_whole(std::string& error, std::vector<std::uint8_t>& capture, std::uint32_t& width, std::uint32_t& height);
    // render_now for a picture of the window: what a source still makes off the frame is made here, as in every capture.
    bool render_whole(std::string& error);
    [[nodiscard]] rhi::TextureHandle target() const noexcept;
    [[nodiscard]] player::Host* host() noexcept { return host_.get(); }
    void release();  // the tab closed or the device goes: the host and its renderer go
    // Edit Mode with a streamed world open: its chunks are the Scene view's, so the tab draws and binds nothing and says so.
    [[nodiscard]] bool waits_for_play() const noexcept { return !s_.playing() && s_.world_editing() != nullptr; }
    // Edit Mode's frame shows no object, no sky and no screen document: the game makes them when it runs.
    [[nodiscard]] bool empty() const noexcept { return empty_ && !s_.playing() && !waits_for_play(); }
    [[nodiscard]] bool streams() const noexcept;  // the play world streams through the host: it stays while the tab is closed
    [[nodiscard]] bool annotate_overlay_open() const noexcept;
    [[nodiscard]] std::function<std::string()> annotate_draft_keeper(std::uint64_t& state);  // Host::annotate_draft_keeper, also of the host that ended
    bool discard_annotate_draft();  // false without one
    [[nodiscard]] std::string_view annotate_cursor_style() const noexcept;  // the canvas's `cursor` under the annotation overlay, "auto" without it

    // Play focus (manual 14, "Game view"): the game reads the bound window only while it holds; keys and pointer events go to the game first.
    bool set_focus(bool on);
    void pass_next_release() noexcept { pass_next_up_ = true; }  // the click that started the focus: its release goes to the editor too
    [[nodiscard]] bool focus_pending() const noexcept { return focus_pending_; }  // Play asked for focus, the tab has not shown yet
    [[nodiscard]] bool focused() const noexcept { return focused_; }
    // An event of the editor window the tab is in; true when the game took it (play focus) and the editor must not see it.
    bool take_event(const platform::Event& e);
    // A window event's pointer in target points, as the game and its annotation overlay read it.
    [[nodiscard]] platform::Event to_target(const platform::Event& e) const;
    // Each editor frame: in an editor's play the services read no input without play focus, host or not (manual 14, "Game view").
    void apply_gate();
    void present_observed(float dt);
    void bind_services();  // the scripting services answer for the session's project and assets, without a renderer too
    [[nodiscard]] bool preview_renderer_ready();
    // A target point to the bound window's points (the commands' injection).
    void to_window(float target_x, float target_y, float& window_x, float& window_y) const;
    [[nodiscard]] platform::WindowId window() const noexcept { return window_; }

    [[nodiscard]] core::json::Value status() const;
    [[nodiscard]] const Stats& stats() const noexcept JAGE_LIFETIMEBOUND { return stats_; }
    [[nodiscard]] const std::string& last_error() const noexcept JAGE_LIFETIMEBOUND { return error_; }

private:
    void store_pipelines();
    void end_recording(bool device_leaves);
    struct Want {
        ecs::World* world = nullptr;
        sim::Simulation* sim = nullptr;
        const scene::Document* document = nullptr;
        std::span<const std::shared_ptr<scene::Document>> persistent;  // of a play: the scenes beside it
        bool playing = false;
        std::uint64_t key = 0;
    };
    bool ensure_host(std::string& error);
    [[nodiscard]] std::string renderer_block() const;  // what a host reads of project.json once: the renderer and quality settings
    void drop_outdated_host();                         // the project's renderer block changed since the host was made
    bool want(Want& out, std::string& error);
    bool follow(const Want& w, std::string& error);
    void apply_size();
    void apply_input();
    void release_ui_states();
    void set_interact(bool on);
    [[nodiscard]] bool take_interact_event(const platform::Event& e);
    void save_choices();
    void load_choices();
    void reset_choices();
    void sync_choices();  // the choices of the session's project: read again once its project changed
    void on_view_event(Session::ViewEvent e);
    void start_before_code();
    void step_streaming();
    void stream_fault(const std::string& why);
    [[nodiscard]] std::uint64_t played_key() const;  // the played world shown, one key per play and world
    void rest_unseen();
    void take_pending_focus();
    void end_picture_wait() noexcept;
    [[nodiscard]] bool editor_chord(const platform::Event& e) const;  // a key the editor keeps while the game has focus
    [[nodiscard]] std::string streamed_world() const;  // the world the play streams, empty without one
    [[nodiscard]] std::uint64_t edit_key() const;
    [[nodiscard]] static std::uint64_t scene_reloads(const ecs::World* world);
    static constexpr std::int64_t kLookNs = 250'000'000;
    static constexpr std::int64_t kPictureWaitNs = 120'000'000'000;  // a frame that asks for new pipelines without end still shows
    static constexpr std::int64_t kSurfaceWaitNs = 500'000'000;      // a play's first picture waits so long for its surfaces' programs, then plain ones stand in
    static constexpr std::int64_t kSettleNs = 30'000'000'000;  // render_now waits this long at most for the assets a frame awaits
    static void own_open(void* user);
    static void own_end(void* user);

    Session& s_;
    std::uint64_t hook_ = 0;
    rhi::Device* device_ = nullptr;
    std::unique_ptr<rhi::Device> own_device_;
    bool own_open_ = false, started_jobs_ = false;
    FrameOwner owner_;
    std::unique_ptr<player::Host> host_;
    CallerMarks host_caller_;  // whom its threads serve
    bool host_plays_ = false;  // they serve a play
    [[nodiscard]] CallerMarks caller_for_host() const;
    std::map<std::uint64_t, std::unique_ptr<IdPass>> ids_;  // by screen camera entity
    std::shared_ptr<IdPrograms> id_programs_;               // made with the host's renderer
    bool select_ = false;
    std::shared_ptr<player::annotate::KeptDraft> annotate_draft_;  // of the host that ended, for the next one
    std::string project_;      // the project the host was made for
    std::string made_from_;    // its renderer_block then
    std::uint64_t features_seen_ = 0;  // the session's renderer feature revision it was compared at
    std::string error_;        // the host's last refusal, logged once
    std::uint64_t error_project_ = 0;  // the project revision it was refused at
    std::uint64_t stream_refused_ = 0;  // the played world (played_key) that does not stream, said once a showing
    bool visible_ = false, focused_ = false, one_to_one_ = false, statistics_ = false, show_on_play_ = true, focus_on_play_ = true, interact_ = false;
    bool focus_pending_ = false;
    std::string source_ = "game", profile_, tier_;
    std::vector<GamePreset> user_presets_;
    std::string chosen_ = "Free";
    std::optional<GamePreset> override_;
    std::uint64_t choices_project_ = 0;  // the project revision the choices were read at
    float pan_x_ = 0, pan_y_ = 0;
    bool pass_next_up_ = false;  // the click that started play focus: its release goes to the editor as well
    bool gate_closed_ = false;   // the gate this view closed
    std::int64_t next_look_ns_ = 0;               // Edit Mode: when the services frame looks at the documents' files again
    std::uint64_t reloads_seen_ = ~std::uint64_t{0};  // the documents' hot reloads the target shows
    platform::WindowId window_ = 0;
    float window_scale_ = 1;
    float area_x_ = 0, area_y_ = 0, area_w_ = 0, area_h_ = 0;
    std::uint32_t bound_w_ = 0, bound_h_ = 0;
    float bound_scale_ = 0;
    bool layout_due_ = false;  // a size was bound: Play Mode lays the documents out before the next draw
    std::uint64_t tried_for_ = 0;  // the play whose renderer start_before_code made or could not make
    bool services_due_ = false;  // a host made in Play Mode: the services sync the play world once before its first draw
    std::uint64_t world_key_ = 0, binding_ = ~std::uint64_t{0}, document_ = 0, volumes_seen_ = ~std::uint64_t{0}, particle_changes_seen_ = 0, documents_due_ = 0;
    bool volumes_wait_ = false;  // an edited profile's file is being read
    GreyboxBinding greybox_;
    std::uint64_t derived_ = ~std::uint64_t{0};  // the mirror revision and structure the CSG derivations ran for
    std::uint64_t drawn_key_ = 0;  // the Edit Mode key the target shows
    std::uint32_t converging_ = 0;
    bool whole_ = false;     // render_whole's frames
    bool arriving_ = false;  // the last frame's sources were unsettled (Renderer::unsettled)
    bool empty_ = false;
    bool environment_comes_ = false;  // the last frame's sky does not light its picture yet
    double exposure_clock_ = 0;    // real time of the Edit Mode frames drawn, a tenth of a second each at most
    double exposure_since_ = 0;    // that time when the picture last changed or still had something to come
    std::int64_t exposed_ns_ = 0;  // when the last one began
    bool reads_back_ = false;      // this frame is read back
    [[nodiscard]] ViewLoads loads() const;
    ViewLoadWatch load_watch_;
    std::size_t loading_ = 0;
    ShaderWait shader_wait_;
    bool waited_for_ = false;  // render_now's frame: its caller waits for the GPU
    std::size_t levels_ = 0;  // meshes whose levels still come after the last render
    bool programs_follow_ = false;                       // a first picture stands and its last programs are still made, on every lane
    std::int64_t picture_since_ns_ = 0;                  // a play's first picture waits for what it draws since then; 0: none waits
    std::uint64_t picture_left_ = 0, picture_most_ = 0;  // the shaders and pipelines it still waits for, and the most so far
    bool own_screen_ = false;                            // the game drew a document or a text of its own while it started
    std::uint64_t replaced_drawn_ = 0;               // the host's replaced assets the last draw showed
    std::uint64_t assets_seen_ = ~std::uint64_t{0};  // the session's asset revision the host's streamer read  // assets_loading after the last draw
    bool drawn_ = false;
    bool idle_released_ = false;
    bool opens_ = false;  // a streamed play's start: the host is still to be made
    Stats stats_;
    bool asleep_ = false;
    std::int64_t unseen_ns_ = 0;  // since when nobody sees the image, 0 while it is seen
    std::shared_ptr<player::FirstPicture> first_picture_;      // made on its thread
    std::unique_ptr<renderer::RendererStart> renderer_start_;  // the next host's renderer
    std::shared_ptr<rhi::PipelineRecording> pipelines_;
    std::uint64_t pipelines_sent_ = 0;
};

[[nodiscard]] GameView& game_view(Session& s);  // the session's, made on first use
void release_game_view(Session& s);              // before the device it renders on goes
[[nodiscard]] std::function<std::string()> game_view_draft_keeper(Session& s, std::uint64_t& state);  // of the view, null where none was made
bool discard_game_view_draft(Session& s);
void project_size(Session& s, std::uint32_t& w, std::uint32_t& h);  // the game's window: player.default_width and default_height of project.json, in points

}  // namespace jage::editor
