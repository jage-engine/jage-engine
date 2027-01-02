#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/editor/edit_marks.hpp"
#include "jage/editor/graph.hpp"
#include "jage/editor/helpers.hpp"
#include "jage/editor/view_look.hpp"
#include "jage/editor/ide.hpp"
#include "jage/core/sha256.hpp"
#include "jage/editor/lsp.hpp"
#include "jage/core/json.hpp"
#include "jage/core/engine_pin.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/work.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/sim/run.hpp"
#include "jage/sim/sim.hpp"
#include "jage/geo/geo.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/open_folder.hpp"
#include "jage/platform/operations.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/metered_exposure.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/kept_store.hpp"
#include "jage/editor/unsaved_work.hpp"
#include "jage/editor/console.hpp"
#include "jage/core/frame_budget.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/player/game_frame.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/references.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/host.hpp"
#include "jage/streaming/convert.hpp"
#include "jage/streaming/pack.hpp"

// The editing session; the windowed editor, `jage edit` and the MCP server drive the same class.
namespace jage::physics { struct ColliderMesh; }

namespace jage::player { struct PreparedWorld; struct WorldChunks; }
namespace jage::scripting::bindings { struct ProjectTexts; }

namespace jage::renderer { class QualitySettings; }

namespace jage::editor {
struct InspectorConditions;

// The viewport camera: position, yaw about world up, pitch, vertical fov in degrees, and the orbit pivot's distance in front.
// The Scene view's exposure and post-processing choice (manual 14, "Viewport exposure"); Scene takes the scene frame camera's.
enum class ExposureChoice : std::uint8_t { Scene, Fixed, Auto };
enum class PostChoice : std::uint8_t { Scene, On, Off };
inline constexpr std::string_view kExposureChoiceNames[] = {"scene", "fixed", "auto"};
inline constexpr std::string_view kPostChoiceNames[] = {"scene", "on", "off"};

enum class ViewAxis : std::uint8_t { Free, Front, Back, Right, Left, Top, Bottom };
inline constexpr std::string_view kViewAxisNames[] = {"free", "front", "back", "right", "left", "top", "bottom"};

struct Saved3DView {
    bool valid = false;
    float x = 0, y = 2, z = 6, yaw = 0, pitch = -0.3f, fov = 60, focus = 6, ortho_size = 5;
    bool orthographic = false;
    std::string tool;
};

struct Camera {
    float x = 0, y = 2, z = 6; float yaw = 0, pitch = -0.3f; float fov = 60; float focus = 6;
    bool orthographic = false; float ortho_size = 5;  // half-height in metres when orthographic
    bool mode_2d = false;
    Saved3DView saved_3d{};
    ExposureChoice exposure = ExposureChoice::Scene; float ev100 = 15; PostChoice post = PostChoice::Scene;
};

// Where a play from the view begins: at its camera, or at a point on the ground, looking the view's way.
struct PlayStart { Camera view; std::optional<schema::Vec3> point; };
// Before the world streams: the play world's main camera, or the character it belongs to, at the pose, which the game may read (play_from_view.cpp).
void place_play_start(ecs::World& world, const PlayStart& from);
// Before the first step, the ground there: the character stands on it, a start under the terrain on top of it. False when a character
// or a streamed world has none, below and above: it stays where it is.
bool ground_play_start(ecs::World& world, const PlayStart& from);
// play.start: compiles the project's C# first; with `replay` the play is that recording's playback.
[[nodiscard]] CommandResult start_play(Session& s, const CommandArgs& a, const std::optional<PlayStart>& from, std::unique_ptr<sim::Replay> replay = nullptr);
// Starts the compile whose end makes Play ready; false with the reason when none starts.
bool compile_for_play(Session& s, std::uint64_t& operation, std::string& error);
[[nodiscard]] schema::Quat camera_rotation(const Camera& camera) noexcept;  // looks along -z at yaw 0, turns to +x as the yaw grows

// Per chunk and terrain layer, the file's digest at the last save and now (manual 14, "Terrain in the change overview").
struct TerrainLayerState { core::Sha256 saved, current; };
struct TerrainChangeState {
    std::uint64_t material_revision = 0;
    std::map<std::string, std::map<std::string, TerrainLayerState>> chunks;
    void saved() { for (auto& chunk : chunks) for (auto& layer : chunk.second) layer.second.saved = layer.second.current; }
};

struct DocumentSave;
struct OpenNeighbour;  // document_files.hpp
struct VersionToKeep;
struct DiskCheck;  // unsaved_work.cpp
class DiskWork;    // kept_opening.hpp
struct RecoveryCopy;
struct KeptOpening;
struct Recovery;
struct WorldLook;
// What a save writes: scenes by name, the edited world, or all; `without` stays unsaved (manual 14, "Saving documents").
struct SaveRequest {
    std::vector<std::string> scenes = {};
    bool world = false, all = false, overwrite = false;
    std::vector<std::string> without = {};
    std::string reason = {};  // why it is only the rest of an earlier request
    std::string hash_of = {};  // the document whose written state SaveResult::hash names
    std::string refused = {};  // what an earlier look at the same request did not write, and why
};
struct SaveResult {
    bool ok = false;
    std::string error;
    std::vector<std::string> saved, unsaved;  // documents; unsaved: `without` and those that exchanged an object with one of it
    std::uint64_t hash = 0;                   // SaveRequest::hash_of as its files hold it
};

struct OpenDocument {
    struct HullPreview {
        scene::LocalId entity;
        std::uint64_t stable = 0;
        core::json::Value apply;
        std::vector<schema::Vec3> lines;
    };
    std::optional<HullPreview> hull_preview;
    OpenDocument() = default;
    ~OpenDocument() { if (undo != nullptr) undo->restart_journal(); }  // closed: only a killed process leaves its journal
    OpenDocument(const OpenDocument&) = delete;
    OpenDocument& operator=(const OpenDocument&) = delete;
    std::string name;
    std::unique_ptr<scene::Document> doc;
    std::unique_ptr<scene::UndoStack> undo;
    bool dirty = false;
    bool by_name = false;        // a person or a client opened it by its name; a pick or an edit elsewhere did not
    bool given_up = false;       // closing without a save: what it holds is not in its files
    std::uint64_t saves = 0;     // counts its writes to the project
    std::uint64_t revision = 0;  // moves with every content edit, undo and redo; selection steps leave it

    // The newest edits that only gave entities other values, by the revision they made; a revision without an entry changed more.
    struct ValueEdit { std::uint64_t revision = 0; std::vector<scene::LocalId> entities; bool environment = false; };
    std::deque<ValueEdit> value_edits;
    // After ++revision, with the command as applied and its inverse; true when names, marks and component sets stay as well.
    bool note_values(const scene::Command& applied, const scene::Command& inverse);
    scene::FileHashes known;                      // its files as this editor last read or wrote them
    std::optional<scene::FileHashes> overwrites;  // another program's version that Keep Mine allowed the next save to replace
    std::optional<scene::FileHashes> later;       // another program's version whose question Cancel put off
    std::map<std::string, SeenFile> seen;
    void note_loaded();                           // known and seen from the load of `doc`: its first save reads none of these files again
    std::uint64_t marks = 0;                      // every edit that leaves it unsaved: a save knows by it whether the copy it wrote is still the document
    std::vector<std::string> unread;              // object files its load left out: a save leaves them alone
    std::set<std::pair<std::string, std::uint64_t>> tried;  // files a failed save of this content wrote, 0 for one it removed
    scene::OlderForms older;                      // files a save leaves alone while their object is as loaded, though it would spell them otherwise
    std::set<std::string> moved_with;             // scenes that objects went to or came from since its last save
    Camera camera;  // the viewport camera of this scene while another one is active
    std::shared_ptr<TerrainChangeState> terrain_changes = std::make_shared<TerrainChangeState>();
    const std::uint64_t opened = next_opened();  // this opening of the document, another one after a close

private:
    static std::uint64_t next_opened() noexcept { static std::uint64_t n = 0; return ++n; }
};

// Networked play (manual 27): a server and clients in this process on one clock; the viewport, the inspector and the play commands see
// the viewed world. The net.* editor commands make one.
class Session;
class NetPlay {
public:
    virtual ~NetPlay() = default;
    virtual void frame(std::int64_t dt_ns) = 0;  // advances the shared clock and updates every world
    virtual void step() = 0;                     // one tick of the shared clock
    [[nodiscard]] virtual ecs::World& world() JAGE_LIFETIMEBOUND = 0;
    [[nodiscard]] virtual sim::Simulation& simulation() JAGE_LIFETIMEBOUND = 0;
    [[nodiscard]] virtual std::string_view kind() const noexcept = 0;  // which implementation: the editor's commands find theirs by it
    // Brings its worlds up, before it plays: for `slice_ns`, 0 all at once. True once they are up; false with `error` when they will not be.
    [[nodiscard]] virtual bool open(Session&, std::int64_t slice_ns, std::string& error) { (void)slice_ns; (void)error; return true; }
    [[nodiscard]] virtual bool waits() const noexcept { return false; }  // open() does nothing until a job ends
    virtual void started(Session&) {}  // it plays now
    bool paused = false;
};

// Terrain files a command, its undo or its redo wrote: the grid chunk (z * count_x + x) and the changed samples, half open, tile local.
inline constexpr std::uint8_t kTerrainSculptEdit = 1, kTerrainPaintEdit = 2, kTerrainHoleEdit = 4;
struct TerrainTileEdit { std::uint32_t chunk = 0, x0 = 0, z0 = 0, x1 = 0, z1 = 0; std::uint8_t layers = kTerrainSculptEdit; };  // paint and holes: quads

// A streamed world open in the editor (manual 14, "Streamed worlds"): the world document and its chunk documents "<world>/<unit>"
// share the camera and one undo history, each step naming the documents it changed in order; `edited` runs after an edit of one.
struct LandedEntity { std::string document; scene::LocalId id; };
struct WorldEditing {
    std::string world;
    std::vector<std::vector<std::string>> undo, redo;
    std::vector<std::uint64_t> undo_ids, redo_ids;
    std::size_t dropped = 0;  // steps the undo limit took from the front of `undo`
    std::vector<std::pair<std::string, std::uint64_t>> redo_parts;  // the undone steps of `redo` in their documents' stacks: document, step id
    std::uint64_t next_step_id = 0;
    bool ready = false;
    CallerMarks caller = CallerMarks::current();  // of the call that opened the world
    std::string read_only;  // why nothing of the world is edited or saved: a newer engine wrote some of its chunks
    // returns the id the created entity has after the edit; follow_selection lets a re-home switch active document and selection
    std::function<scene::LocalId(OpenDocument& d, const scene::Command& command, scene::LocalId created, bool follow_selection)> edited;
    std::map<scene::LocalId, LandedEntity> landed;  // where the last edit homed entities of its document, by their ids there
    std::string landed_from;                        // that document: the active one may be another since
    streaming::WorldNames names;                    // what the closed documents hold and name: as the world's open read them, or a later look
    std::map<std::string, std::uint64_t, std::less<>> names_closed;  // which of `names_closes` a closed chunk's part came from: a look begun before it is older
    std::uint64_t names_closes = 0;
};

// An object a command took out of a document, and a field that named one and is empty since.
struct TakenObject {
    std::uint64_t stable = 0;
    std::string name;
    std::vector<std::uint64_t> inner;  // the stable ids of a prefab instance's own objects, which only its expansion holds
};
struct EmptiedName {
    std::string document;
    scene::NamedField field;
};
// Where a name of what the last delete took may still stand.
struct UnreachedNames {
    std::vector<std::string> closed;  // documents that name it and did not open
    std::string why;                  // what the first of them answered
    std::vector<std::string> partly;  // documents the world's open did not read whole
    std::string world;                // open without its stream: nobody looked into its closed chunks
    [[nodiscard]] std::string hint() const;  // what to do about those after a delete; empty without them
    [[nodiscard]] bool none() const noexcept { return closed.empty() && partly.empty() && world.empty(); }
};
struct HeldPrefabs;
// The fields of a world, or of one scene, that name an object nobody has. What is in doubt is not among them: `kept` counts it, `doubts` say why.
struct DeadNames {
    struct In { std::string document; std::vector<scene::NamedField> fields; };
    std::vector<In> documents;
    std::vector<In> outside;  // documents that do not load with them
    std::size_t fields = 0, kept = 0;
    std::vector<std::string> doubts;
};

// The active document, its selection and primary at a moment: a pick that changes the document undoes back to it.
struct SelectionMark {
    std::string document;
    std::vector<scene::LocalId> ids;
    scene::LocalId primary;
};

// What a locked Inspector stays on while the selection moves (manual 14, "Lock"): entities of one scene, or materials, or a volume profile.
struct InspectorSubject {
    std::string document;  // empty for an asset
    std::vector<scene::LocalId> ids;
    scene::LocalId primary;
    std::vector<std::uint64_t> stables;  // of `ids`: a streamed world gives an entity it moves to another chunk another id
    std::vector<std::string> materials;
    std::string volume;
};
class InspectorScope;
// What is chosen in the Animation Graph panel; its settings stand in the Inspector while `shown`.
struct GraphChoice {
    bool shown = false;
    std::vector<std::string> boxes;               // of the canvas, by their keys
    std::pair<std::string, std::string> wire;     // the two boxes of a wire
    int clip = -1;                                // of the open blend tree
    int part = -1;                                // of the one state chosen
    std::uint64_t serial = 0;                     // counts the choices
    std::uint64_t view = 0;                       // counts the steps to another place that the settings took
    void clear() { shown = false; boxes.clear(); wire = {}; clip = part = -1; ++serial; }
};

// A side that works in a session: the person at the window, or an attached client with a document, selection and camera of its own (manual
// 14, "Two sides in one editor"). The client's is here while the window's stands in the session.
struct Seat {
    std::string name;    // the client's, unique in the session; empty for the window
    bool taken = false;  // it stood in the session before; a new seat starts at the window's document and camera with nothing selected
    SelectionMark at;
    Camera camera;
    std::map<std::string, Camera> cameras;  // its camera of each scene it left
    std::shared_ptr<std::string> away = std::make_shared<std::string>();  // its document while it is away; gone with the seat, emptied when the document closes
};

// State a command keeps between its calls (physics.raycast's bake world), dropped with the session.
struct CommandState {
    virtual ~CommandState() = default;
};


// How pictures of the views are taken (manual 14, "Taking a picture").
struct PictureOptions {
    bool aids = false;            // the Scene view's grid, icons, outlines and gizmos are in the picture
    std::uint32_t width = 0, height = 0;  // zero: as the view
    std::string folder;           // holds <project>/; empty: JAGE in the person's pictures folder
};

// The pause before the next try of an asset index that did not write, after `last` (0: the first): it is the whole index each time.
[[nodiscard]] constexpr std::int64_t next_index_pause(std::int64_t last) noexcept {
    constexpr std::int64_t kFirst = 5'000'000'000, kLongest = 60'000'000'000;
    return last == 0 ? kFirst : last > kLongest / 2 ? kLongest : 2 * last;
}

class ProfileTimeline;
class Session {
public:
    Session();
    ~Session();
    graph::Workspace graphs;
    // project and documents
    // `before_close` asks for what is unsaved once nothing about the new project can fail any more; false keeps the open one, as an annotation's draft no disk takes does without it.
    [[nodiscard]] bool open_project(std::string_view folder, std::string& error, const std::function<bool(std::string&)>& before_close = {});
    // open_project for a window: the former project closes, a job reads the new one's assets and scenes, and a later tick opens it.
    // Until then has_project is false and a command that needs the project says that it opens. Not in a window: open_project.
    [[nodiscard]] bool open_project_beside(std::string_view folder, std::string& error, const std::function<bool(std::string&)>& before_close = {});
    [[nodiscard]] const scene::Project* project_opening();  // the one that opens beside the frames; null without
    [[nodiscard]] bool writes_closed(std::string_view folder);  // a close of this folder still writes its manifest and index, or an opening of it still ends
    void close_project();
    [[nodiscard]] bool has_project() const noexcept { return project_ != nullptr; }
    // Raised by every open_project and close_project: the shell's one place a project changes compares it (EditorApp::project_changed).
    [[nodiscard]] std::uint64_t project_revision() const noexcept { return project_revision_; }
    // The project had no preferences file for this user when it opened.
    [[nodiscard]] bool first_open() const noexcept { return first_open_; }
    [[nodiscard]] scene::Project* project() noexcept JAGE_LIFETIMEBOUND { return project_.get(); }
    [[nodiscard]] const scene::Project* project() const noexcept JAGE_LIFETIMEBOUND { return project_.get(); }
    // The folder as opened, for display and messages; a path below it goes through resolved_root() or cache_root().
    [[nodiscard]] std::string project_folder() const { return project_ != nullptr ? std::string(project_->folder()) : std::string(); }
    [[nodiscard]] std::shared_ptr<const platform::ResolvedRoot> resolved_root() const noexcept { return project_ != nullptr ? project_->resolved_root() : nullptr; }
    [[nodiscard]] std::shared_ptr<const platform::ResolvedRoot> cache_root() const noexcept { return project_ != nullptr ? project_->cache_root() : nullptr; }
    // A file below the project's cache/, its folders made through the project root first; false with the reason.
    [[nodiscard]] bool cache_file(std::string_view relative, std::string& full, std::string& error);
    [[nodiscard]] assets::Database* assets() noexcept JAGE_LIFETIMEBOUND { return assets_.get(); }  // the project's asset database (opened lazily on first use)
    void poll_assets();  // one watcher pass
    // The watcher's pass with its walk over the folder on the job system: starts one, or begins to take the one that ended; a frame never waits for the disk.
    void poll_assets_in_background();
    void start_jobs();  // a window and an editor that serves clients work beside their frames; the pool ends with the session
    // The watcher has work for the next frame, or imports to look after soon: seconds a loop without events may sleep (0: none, 1e9: as long as it likes).
    [[nodiscard]] double asset_pass_wait() const;
    struct AssetScan {
        std::size_t records = 0, before = 0, after = 0;
        std::vector<std::string> unreadable, stale;
        std::string error;  // why it did not end
    };
    // Whether a command's long work runs beside the frames, answered later: a client's call in an open window.
    [[nodiscard]] bool client_beside() const noexcept;
    [[nodiscard]] bool rescans_beside() const noexcept;  // a client's rescan, and a person's in the window
    [[nodiscard]] bool answers_later() const noexcept { return client_beside() || (beside_ != 0 && rescans_beside()); }  // whoever runs a command waits for CommandResult::later
    // asset.scan beside the frames: reads, imports and the manifest's write on jobs, `then` between two frames.
    void scan_beside(std::function<void(Session&, const AssetScan&)> then, bool failed = false);  // failed: imports that failed run again
    [[nodiscard]] bool asset_walk_ended() const;
    void take_imports();  // the imports that ended become the records' state, between two passes of the watcher
    // `step` runs between two frames until it answers true; `closing`: for the last time, the project goes and its assets are still there.
    void until(std::function<bool(Session&, bool closing)> step) { steps_.push_back({std::move(step), CallerMarks::current()}); }
    // While one lives a command works beside the frames and answers through CommandResult::later, a client's file step as a person's.
    class Beside {
    public:
        explicit Beside(Session& s) noexcept : session_(s) { ++session_.beside_; }
        ~Beside() { --session_.beside_; }
        Beside(const Beside&) = delete;
        Beside& operator=(const Beside&) = delete;
    private:
        Session& session_;
    };
    [[nodiscard]] bool answers_now() const noexcept { return at_once_ != 0 || run_depth_ > 1; }  // whoever runs the command goes on with its result: another command too
    bool watch_in_background = false;  // which of the two the frame loop calls
    bool walk_in_background = false;   // an editor that serves clients without a window: the watcher alone leaves its frames
    [[nodiscard]] bool walks_beside() const noexcept { return watch_in_background || walk_in_background; }
    void request_asset_poll() noexcept { asset_poll_requested_ = true; }  // the frame loop's next frame runs the watcher's pass, not a second later
    [[nodiscard]] bool asset_poll_requested() const noexcept { return asset_poll_requested_; }  // until a pass begins: one asked for during a pass follows it
    void say_missing_tools();   // one Console line for each package of tools this engine lacks
    void write_index_beside();  // the index alone, for a watcher without a window: the manifest waits for a save or the close
    void take_asset_events();  // what the database did since the last call: its reports, the changed assets, the placed copies that follow a rebased model
    // The assets the polls imported again, changed or removed since the last call; a lone 0 when more than the list holds changed.
    [[nodiscard]] std::vector<std::uint64_t> take_asset_changes();
    [[nodiscard]] std::uint64_t asset_change_serial() const noexcept { return asset_change_serial_; }  // counts the changes recorded
    [[nodiscard]] std::uint64_t particle_asset_change_serial() const noexcept { return particle_asset_change_serial_; }  // counts modified particle assets rebound
    [[nodiscard]] bool reads_changed_effects() const { return !effects_changed_.empty() || background_running("vfx.changed"); }  // a window, on a job
    // Writes the manifest the session holds (Database::save_manifest), under the asset lock; no poll, no scan, no index. True without a database.
    [[nodiscard]] bool save_assets();
    // Held by every change to the asset database (poll, scan, retry): in play the engine services read it from managed threads.
    [[nodiscard]] std::unique_lock<scripting::bindings::ServicesMutex> asset_lock();
    // language server bridge (clangd for C++, the .NET server for C#; program from preferences or PATH)
    [[nodiscard]] bool start_language_server(std::string& error);
    void stop_language_server();
    [[nodiscard]] LanguageServer* language_server() noexcept JAGE_LIFETIMEBOUND { return lsp_.get(); }
    std::string language_server_command = "clangd";
    [[nodiscard]] OpenDocument* open_scene(std::string_view name, std::string& error) JAGE_LIFETIMEBOUND;
    // Opens a scene or chunk without making it active; `create`: a chunk of the edited world with no directory yet starts empty.
    [[nodiscard]] OpenDocument* load_scene(std::string_view name, bool create, std::string& error) JAGE_LIFETIMEBOUND;
    // Reads a document that is not open on a job, and load_scene takes it over; true once load_scene reads no file for it any more.
    [[nodiscard]] bool read_scene_beside(const std::string& name);
    [[nodiscard]] bool reading_scenes() const;
    void drop_scene_read(const std::string& name) { scene_reads_.erase(name); }
    // In a window `command` waits until scene `name` is read beside the frames, then runs again with `args`, in the order asked; without a name it
    // waits for those before it. A client's seat waits for its scene alone and runs at that seat. Its answer meanwhile, or nothing: go on now.
    [[nodiscard]] std::optional<CommandResult> after_read(std::string_view command, const core::json::Value& args, std::string_view name = {});
    [[nodiscard]] bool commands_wait() const;  // for a scene's files
    [[nodiscard]] bool play_waits() const;     // one of them starts Play
    // a scene starts with a camera and a directional light unless `camera_and_light` is false; a prefab starts empty
    [[nodiscard]] OpenDocument* create_scene(std::string_view name, bool prefab, std::string& error, bool camera_and_light = true) JAGE_LIFETIMEBOUND;
    [[nodiscard]] bool save_scene(OpenDocument& d, std::string& error, bool overwrite = false);  // a document of the edited world saves the world
    [[nodiscard]] bool save_all(std::string& error, bool overwrite = false);
    // The edited world's dirty documents with the moves journaled (manual 14, "Streamed worlds", bullet "Save").
    [[nodiscard]] bool save_world(std::vector<std::string>* saved, std::string& error, bool overwrite = false);
    [[nodiscard]] SaveResult save_now(SaveRequest request);  // over when it returns; a save that still runs beside the frame ends first
    // In a window the files are written beside the frame: edits and undo go on, and what they change stays unsaved. `done` hears the end.
    using SaveDone = std::function<void(Session&, const SaveResult&)>;
    void save_beside(SaveRequest request, SaveDone done);
    [[nodiscard]] bool saving() const noexcept;
    [[nodiscard]] bool saving(std::string_view document) const;
    bool finish_save(std::string* error = nullptr);  // waits for the save beside the frame and those that follow it, and asks nothing; false with the reasons when one failed
    // Before anything reads the project's folder: the saves asked for are in it and no file step is half way. False with the reason.
    [[nodiscard]] bool settle_project_files(std::string& error);
    [[nodiscard]] bool settle_work(std::string& error, std::string_view scope = {}, bool retry_failed = true);
    // A save the journal shows interrupted: an entity in both documents of a move leaves the one it moved from.
    [[nodiscard]] bool repair_world_save(std::string_view world, std::vector<std::string>& notes, std::string& error);
    void close_scene(std::string_view name);
    // A document goes on under another name, open or not: unsaved edits, history, cameras and a save that waits go along (asset.document.rename).
    void rename_document(std::string_view from, std::string_view to);
    [[nodiscard]] OpenDocument* active() noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const OpenDocument* active() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] OpenDocument* document(std::string_view name) noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const OpenDocument* document(std::string_view name) const noexcept JAGE_LIFETIMEBOUND;
    void set_active(std::string_view name);
    [[nodiscard]] const std::vector<std::unique_ptr<OpenDocument>>& documents() const noexcept JAGE_LIFETIMEBOUND { return documents_; }
    // selection (local ids in the active document; the primary is the gizmo and inspector target)
    [[nodiscard]] const std::vector<scene::LocalId>& selection() const noexcept JAGE_LIFETIMEBOUND { return selection_; }
    [[nodiscard]] scene::LocalId primary() const noexcept { return primary_; }
    void select(std::vector<scene::LocalId> ids, scene::LocalId primary = {});
    void clear_selection();
    void select_terrain();
    [[nodiscard]] bool terrain_selected() const noexcept;
    void survey_imported(OpenDocument& world, bool unlit);
    // The window's Inspector stays on what it shows or on the named entities, null while it follows the selection. No undo step, never saved.
    [[nodiscard]] const std::shared_ptr<const InspectorSubject>& inspector_lock() const noexcept JAGE_LIFETIMEBOUND { return inspector_lock_; }
    bool lock_inspector(std::string& error);
    bool lock_inspector(std::string_view scene_name, std::vector<scene::LocalId> ids, scene::LocalId primary, std::string& error);
    void unlock_inspector();
    void settle_inspector_lock();  // after edits: follows an entity to its new chunk, ends once the object is gone
    [[nodiscard]] const InspectorScope* inspector_scope() const noexcept JAGE_LIFETIMEBOUND { return inspector_scope_; }
    // A selection change the user made (selection.*, viewport.pick): one step on the active scene's undo stack that leaves the scene clean.
    void select_undoable(std::vector<scene::LocalId> ids, scene::LocalId primary = {}, const SelectionMark* before = nullptr);
    // A step of the view alone (hide, lock) on the same stack, which the caller carries out itself; answers why it cannot be one now.
    [[nodiscard]] std::string add_view_step(std::shared_ptr<scene::UndoEffect> effect);
    // The same for a change outside the scenes; without an open scene it is one of the project's own steps (project_steps).
    [[nodiscard]] std::string add_outside_step(std::shared_ptr<scene::UndoEffect> effect);
    [[nodiscard]] const scene::UndoEffect* newest_outside_step();  // of the newest step when it was made by add_outside_step, null when something can be redone
    [[nodiscard]] std::string outside_step_refusal() const;  // why nothing outside the scenes may be written now, empty when it may
    // The refusal of what may not cross the running step; in a window the command that says it waits for the step and runs again.
    [[nodiscard]] std::string files_refusal(std::string_view what = {}) const;
    // Takes in what another program changed in project.json (manual 14, "What an undo takes back"); false when no project can be read from it.
    [[nodiscard]] bool take_project_from_disk(std::string& error);
    std::uint64_t gesture = 0;  // counts the presses of a button or a key in the window: the values of one drag make one step
    [[nodiscard]] std::shared_ptr<scene::UndoEffect> newest_step_effect();  // of the newest step of all, null when something can be redone
    [[nodiscard]] std::string own_step_title(bool redo);  // the title of the caller's next step when it is one of the view alone, else empty
    // Takes back what a file step cut short left, before files are read or saved; false when a step stays open, so nothing may be saved.
    bool settle_open_steps(bool before_save = false);
    // Another program's step (a save, an undo of files) that changes this project's files now, empty when there is none. A window reads no
    // scene meanwhile and refuses to; a caller without one waits for its end.
    [[nodiscard]] std::string files_held_elsewhere() const;
    // After open_scene refused for that: the window opens `name` by itself when the step has ended, and its status bar says so. False: another reason refused.
    bool open_when_free(std::string_view name);
    void open_start_scene();  // the project's boot document, unless a scene is active or the preferences' world is on its way
    // File transactions of this project (manual 14, "File transactions"): their host, refused in play mode.
    [[nodiscard]] FileTransactionHost file_host();
    // Runs the plan and makes it one undo step, with `command` on the active scene when one is given; a refused command takes the files
    // back. Without a command the scene stays clean; without an open scene the step is one of the project's own (project_steps).

    // The same beside the frames of a window, with its count in the status bar, where `done` hears the end; without one it is over when this returns.
    using FilesDone = std::function<void(Session&, const scene::Result&, const FileResult&)>;
    // A client's step beside the frames; the person's undo of plain edits goes on meanwhile.
    void run_client_files(FilePlan plan, FilesDone done);
    void run_files(FilePlan plan, std::optional<scene::Command> command, FilesDone done);
    // The same with a command made when the files are in place, for the open scene `scene` as it is then; it may find nothing to change.
    using FilesCommand = std::function<std::optional<scene::Command>(const scene::Document& now)>;
    void run_files(FilePlan plan, std::string scene, FilesCommand command, FilesDone done);
    [[nodiscard]] scene::Result apply_files(const FilePlan& plan, FileResult& files, const scene::Command* command = nullptr);
    [[nodiscard]] scene::Result apply_files(const FilePlan& plan, FileResult& files, FilesCommand command);
    struct WaitingTurn;  // of a command that waits for another one's files (held_prefabs.hpp)
    std::vector<std::weak_ptr<WaitingTurn>> waiting_turns;
    // Each pending command keeps its own answer until the window or client takes it.
    struct FileTurn {
        std::string reason;
        std::shared_ptr<FileTransaction> ahead;  // only files that changed before the document
        OnChange on_change = OnChange::Refuse;
    };
    std::shared_ptr<FileTurn> file_turn;

    // A long look at the project's files on a background thread, with its count in the status bar and a Cancel; `then` runs on this thread.
    // Until it ends no save, no other file step and no pass of the asset watcher comes in between. Without a window it is over when this returns; `client`: a client's call goes beside too.
    [[nodiscard]] bool look_beside_frame(std::string title, std::function<void(core::Work&)> look, std::function<void(Session&, bool cancelled)> then, std::string& error, bool client = false);
    struct Aside {
        bool client = false;  // an attached client's call goes beside the frame too, and `then` runs at its seat while it is there
        bool edits = false;   // the documents stay as they are until `then`: an edit, an undo and a stroke are refused with the title, and wait in a window
        bool stops = true;    // its row in the status bar has a Cancel
        bool yields = false;  // a scene that closes or is read again ends it; else that waits for it
    };
    [[nodiscard]] bool look_beside_frame(std::string title, std::function<void(core::Work&)> look, std::function<void(Session&, bool cancelled)> then, std::string& error, Aside how);
    [[nodiscard]] bool goes_beside(Aside how) const noexcept;  // look_beside_frame leaves its frame; false: it is over when it returns
    [[nodiscard]] std::string edit_refusal() const;  // why nothing edits now: files change and the documents have to stay; empty when edits go on
    [[nodiscard]] bool beside_frame() const noexcept;  // a window with a person before it: what takes long does not hold its frame
    [[nodiscard]] bool step_beside() const noexcept { return files_on_job_ || beside_frame(); }  // for a FileParticipant on the files' thread: decided on the window's before the job starts
    // The step whose files change now, empty when none does. Other file steps, undo, redo and saves wait for it; edits too while edit_refusal() says so.
    [[nodiscard]] std::string files_running() const;
    [[nodiscard]] bool keeping_versions() const;
    void finish_edit_files();
    [[nodiscard]] bool pending_edit_file(std::string_view relative, std::string& bytes, std::optional<core::ContentHash>& hash) const;
    // For the undo step of a file transaction: the files of `run` change beside the frame, then `then` runs on this thread.
    // `client`: a client's own step, beside which the person's undo of plain edits goes on. `small`: shown as running work only once it takes a while.
    [[nodiscard]] bool start_file_run(std::unique_ptr<FileRun> run, bool turning, std::string title, std::function<void(Session&, FileRun&)> then, std::string& error, bool client = false, bool small = false);
    // A step's entry in the kept store that no undo step needs any more: its hold goes on a job in a window, never on a frame.
    void release_beside(std::shared_ptr<FileTransaction> files);
    static constexpr std::size_t kFilesBesideFrame = 64;  // steps of a plan a session without a person before its window makes at once
    // The steps made since undo_mark() become one: a command that runs several others is undone as a whole.
    [[nodiscard]] std::size_t undo_mark();  // a place in the history: steps the limit takes do not move it
    [[nodiscard]] std::shared_ptr<scene::UndoEffect> next_lead(bool redo);
    [[nodiscard]] std::vector<std::shared_ptr<scene::UndoEffect>> next_leads(bool redo);  // all of the step, in the order it turns
    void join_undo(std::size_t mark);
    // Before `count` steps of a history are joined: file steps that followed each other over the same files become one (FileTransaction::absorb).
    void join_files(scene::UndoStack& stack, std::size_t count);
    // An edit over the open scenes of the world `document` is of, or of that scene alone, made in parts between frames as one undo step of `side`'s.
    // Whatever edits, undoes, saves or loads before its end calls `finish` first, which makes the rest.
    [[nodiscard]] bool begin_open_edit(const std::string& document, const std::string& side, std::function<void()> finish, std::string& error);
    [[nodiscard]] scene::Result apply_open(OpenDocument& d, const scene::Command& command);  // as it is written: nothing goes to another chunk
    void end_open_edit();
    void finish_open_edit();
    void drop_open_edit();  // takes back what it made so far, with nothing left to redo
    // Runs `work` with the open scene `name` as the active one, then the one shown before is that again, with its selection.
    void in_scene(std::string_view name, const std::function<void()>& work);
    // Changes an open scene that need not be the active one, as a step of its own history.
    [[nodiscard]] scene::Result apply_in(std::string_view document, const scene::Command& command, std::shared_ptr<scene::UndoEffect> effect = nullptr);  // apply() in an open scene that need not be the one shown
    [[nodiscard]] scene::Result apply_beside(std::string_view document, const scene::Command& command, std::shared_ptr<scene::UndoEffect> effect = nullptr);
    // Undoes or redoes the step of this number there, past later steps that touch nothing it touches. `found` false: that history has it no more.
    [[nodiscard]] scene::Result turn_beside(std::string_view document, std::uint64_t step, bool redo, bool& found);
    void note_moved_between(std::string_view a, std::string_view b);  // objects went from one to the other: the question at a close names both until each is saved

    // Where a drag began. take_back undoes the steps its side made since, leaves none of them to redo and other sides' alone; a document
    // is saved again only when it holds what was saved at the press. Once Play began or ended since, there is nothing to take back.
    struct EditMark {
        struct Place { std::string document; std::uint64_t step = 0; std::size_t steps = 0; std::uint64_t saves = 0; bool saved = false; };
        std::string document, side;
        std::vector<Place> places;
        bool playing = false;
        std::uint64_t play = 0;
        std::uint64_t play_step = 0;
    };
    [[nodiscard]] EditMark edit_mark();
    void take_back(const EditMark& mark);
    [[nodiscard]] std::size_t steps_since(const EditMark& mark);  // the ones take_back takes
    [[nodiscard]] std::size_t steps_after(std::uint64_t step, bool any);  // of the history in use, the caller's or `any`'s newer than that number of UndoStack::last_step_id
    // The steps the mark's side made since become one, in the active document's history alone, past others' steps they share nothing with.
    void join_own(const EditMark& since);

    // What an undo does with a step whose files cannot simply go back: `files_choice` for one call of a command, else the window's question,
    // else it refuses. `edited`: they were edited since, so Leave and Replace help; Skip always does.
    std::optional<FilesChoice> files_choice;
    std::function<std::optional<FilesChoice>(const std::string& files, bool edited)> ask_changed_files;
    std::function<void(const std::string& text)> tell_recovered;  // a step an earlier session left half way; without it the log alone
    std::function<bool(const std::string& text)> ask_give_up;     // whether to give up a step whose journal cannot be read; without it the log names the command
    enum class EnginePinChoice : std::uint8_t { Update, OpenWithItsEngine, Cancel };
    std::function<EnginePinChoice(const core::EnginePinCheck&)> ask_engine_pin;
    // The box for a project of another engine: it offers what can succeed, its text names what each button does, and Return changes nothing.
    struct EnginePinQuestion { std::string text; platform::MessageButtons buttons = platform::MessageButtons::Ok; EnginePinChoice accept = EnginePinChoice::Cancel; };
    [[nodiscard]] static EnginePinQuestion engine_pin_question(const core::EnginePinCheck& check, bool can_update);
    bool handed_off_to_engine = false;
    // What a caller without a person reads when the project names another engine: both engines, and nothing to run.
    [[nodiscard]] static std::string other_engine_text(std::string_view folder, const core::EnginePin& pin);
    [[nodiscard]] bool settle_engine_pin(std::string_view folder, std::vector<FileTransaction::Recovered>& recovered, std::string& error, bool* updates = nullptr);
    std::string pin_command = "editor";  // the command a refusal of open_project over the project's engine names: editor, edit or mcp
    [[nodiscard]] SelectionMark selection_mark() const;
    // A create or duplicate that selects what it made, or a delete that selects nothing; its undo gives back the selection it replaced (one step with the edit).
    // `made`: each entity a batch created, in its order, where a streamed world homed it. The selection is those in the first one's document.
    [[nodiscard]] scene::Result apply_selecting(const scene::Command& command, std::vector<LandedEntity>* made = nullptr);
    // Selects what the last `apply` created, in the document it is in now, and returns its id there.
    scene::LocalId select_created(scene::LocalId id);
    // The same for several: their ids there in the same order; those in the first one's document are selected.
    std::vector<scene::LocalId> select_created(const std::vector<scene::LocalId>& ids);
    [[nodiscard]] LandedEntity landed(scene::LocalId id) const;  // where the last `apply` put an entity it was given by this id
    // The entity as the last `apply` made it, with the ids from before a re-home: what the log keeps, so a replay makes it from there again.
    [[nodiscard]] core::json::Value entity_as_made(const scene::Document& home, scene::LocalId id);
    // scene edits through the active document's undo stack; marks dirty and the autosave quiet period
    // `effect` carries the work outside the document (files a command wrote) that undo and redo repeat; play-mode edits take none; `as_written` keep the place on the Earth the command gives them.
    [[nodiscard]] scene::Result apply(const scene::Command& command, bool merge = false, std::shared_ptr<scene::UndoEffect> effect = nullptr, std::span<const scene::LocalId> as_written = {});
    // Both open documents stand in a level frame, and it is the same one.
    [[nodiscard]] bool same_earth_frame(std::string_view a, std::string_view b);
    [[nodiscard]] scene::Result undo();
    [[nodiscard]] scene::Result redo();
    // File steps made while no scene was open. Undo turns to them once the active scene has no step of its own; redo gives them back
    // before any step of a scene, and a new step of a scene ends what of them could be redone.
    [[nodiscard]] std::size_t project_steps(bool redo) const noexcept;
    [[nodiscard]] std::size_t project_steps_dropped() const noexcept;  // those its stack dropped past its most
    // The streamed world being edited, null when none; its documents' undo and redo go through its history.
    [[nodiscard]] WorldEditing* world_editing() noexcept JAGE_LIFETIMEBOUND { return world_editing_.get(); }
    WorldEditing& begin_world_editing(std::string_view world) JAGE_LIFETIMEBOUND;
    void end_world_editing();
    // A world document that became active without its stream opens streamed, with `at_start` at the world's start view; not in `jage edit`.
    void stream_active_world(bool at_start);
    [[nodiscard]] bool in_edited_world(std::string_view document) const noexcept;
    [[nodiscard]] std::string world_of(const std::string& document) const;  // empty: no world's
    [[nodiscard]] bool in_edited_chunk(std::string_view document) const noexcept;  // a chunk of it: its re-bake names what is broken, the always-loaded set has none
    // Closes a chunk document of the edited world that nothing holds: saved, not active on any side, no step but selections; those steps leave the world's history. False: it stays.
    bool close_idle_chunk(std::string_view document);
    // Why no edit or save touches the document, of a streamed world open read only; empty when it may.
    [[nodiscard]] std::string read_only_reason(std::string_view document) const;
    // After a terrain step wrote its files. `files_only`: the step leaves the world document's content and so its revision.
    void note_terrain_edit(std::span<const TerrainTileEdit> tiles, bool files_only);
    [[nodiscard]] std::vector<TerrainTileEdit> take_terrain_edits();  // since the last take, one entry a chunk

    // An edit of a world document added to the history's last step (a re-home's destroy and create); later merging edits join it too.
    // `as_written`: the command holds its places already (a re-home into another chunk): nothing is derived from its Transform.
    [[nodiscard]] scene::Result apply_joined(OpenDocument& d, const scene::Command& command, bool as_written = false);
    // The same as a step of its own in the edited world's history, whichever document is active.
    [[nodiscard]] scene::Result apply_in_world(OpenDocument& d, const scene::Command& command);
    [[nodiscard]] std::vector<std::string> edited_places() const;  // the active document, the window's while a client's call runs, the other clients'
    // The fields the last delete emptied because they named what it took, in the edited document and the world's others; the same undo step.
    [[nodiscard]] const std::vector<EmptiedName>& emptied_names() const noexcept JAGE_LIFETIMEBOUND { return emptied_; }
    [[nodiscard]] const UnreachedNames& unreached_names() const noexcept JAGE_LIFETIMEBOUND { return unreached_; }
    // One undo step, or nothing at all when a field is not as `dead` has it; names of what the newest delete took join that one's when they
    // stand in documents that do not load with it.
    [[nodiscard]] scene::Result empty_dead_names(const DeadNames& dead);
    // A document a job read: the next load_scene of it takes this one instead of its files.
    void keep_read(const std::string& name, std::unique_ptr<scene::Document> doc, std::vector<scene::Issue> issues);
    // Opens the closed documents of the edited document's world that name one of `ids`, but not those where an object has it. Answers where one may still stand.
    [[nodiscard]] UnreachedNames open_documents_naming(const std::string& edited, std::set<std::uint64_t>& ids);
    // Closed documents the next undo or redo opens.
    [[nodiscard]] std::vector<std::string> closed_in_step(bool redo) const;
    // Ids the next edits give a new name instead of deleting them: no field that names one is emptied and nothing advises to. Null ends it.
    void set_renamed(std::optional<std::set<std::uint64_t>> ids) { renamed_ = std::move(ids); }
    // The closed documents of the edited world that name one of `ids`.
    [[nodiscard]] std::set<std::string> closed_documents_naming(const std::set<std::uint64_t>& ids) const;
    // What the open of the edited world read: a delete finds the closed documents that name what it takes. One line says which hold names of no object.
    void take_world_names(streaming::WorldNames names);
    // What a look that began at `closes` (WorldEditing::names_closes) read of `world`; a chunk closed since keeps what its document held.
    void renew_world_names(const std::string& world, std::vector<streaming::WorldNames::Part> parts, std::uint64_t closes);
    [[nodiscard]] std::uint64_t assets_revision() const noexcept { return assets_revision_; }  // counts the asset index's changes
    [[nodiscard]] std::uint64_t annotations_revision() const noexcept { return annotations_revision_; }  // counts what the commands did to the annotations
    [[nodiscard]] std::uint64_t volumes_revision() const noexcept { return volumes_revision_; }  // counts volume profile edits
    // True when the index on disk is another than a reader's `seen`, which moves to it; in a window a change is written beside the frames.
    [[nodiscard]] bool publish_assets(std::uint64_t& seen);
    static constexpr std::string_view kCacheClearJob = "cache-clear";
    [[nodiscard]] bool clearing_cache() const;  // of the open project
    // Beside the frames; a project closed meanwhile does not wait for `clear`, and an opening of its folder does.
    [[nodiscard]] bool start_cache_clear(std::function<void()> clear, std::function<void(Session&)> finish, std::string& error);
    [[nodiscard]] bool writing_assets() const { return background_running("asset-index"); }
    [[nodiscard]] std::uint64_t assets_written() const noexcept { return assets_written_; }  // the revision of the index on the disk, all bits set for none
    void mark_files(player::PreparedWorld& prepared) const;  // what the disk holds now, before a world's files are read
    void join_moved(const std::map<scene::LocalId, scene::LocalId>& ids);  // the joined edit's entities took these ids
    // Defers streamed-world re-homing while a drag gesture is in progress; flush runs it once on the same undo step.
    void set_defer_world_rehome(bool defer) noexcept { defer_world_rehome_ = defer; }
    [[nodiscard]] bool defer_world_rehome() const noexcept { return defer_world_rehome_; }
    // A hand paints or drags in the Scene view: the autosave's copy, files that changed on the disk and a new layout wait for its end.
    void set_stroke_held(bool held) noexcept { stroke_held_ = held; }
    [[nodiscard]] bool stroke_held() const noexcept { return stroke_held_; }
    void set_pointer_drag_active(bool active) noexcept { pointer_drag_active_ = active; }
    [[nodiscard]] bool pointer_drag_active() const noexcept { return pointer_drag_active_; }
    [[nodiscard]] bool has_deferred_world_rehome() const noexcept { return deferred_rehomes_.contains(side_); }
    [[nodiscard]] const std::string& side() const noexcept JAGE_LIFETIMEBOUND { return side_; }  // whose steps are made now: a client's name, empty for the window
    [[nodiscard]] bool has_any_deferred_world_rehome() const noexcept { return !deferred_rehomes_.empty(); }
    void flush_world_rehome(bool follow_selection = true);
    void flush_all_world_rehomes(bool follow_selection = false);
    void flush_recovered_world_rehomes();
    void discard_deferred_world_rehome() noexcept { deferred_rehomes_.erase(side_); }
    // The caller's newest undo or redo step becomes the newest of all, past steps of others that touch nothing it touches; false: one does.
    [[nodiscard]] bool raise_own_step(bool redo, std::string& refusal, const EditMark* since = nullptr);  // since: a step of the drag that began there
    // Who is in the session: null for the window. Its camera while a client is in it.
    [[nodiscard]] const Seat* seat() const noexcept JAGE_LIFETIMEBOUND { return seat_; }
    [[nodiscard]] const Camera& window_camera() const noexcept JAGE_LIFETIMEBOUND { return seat_ != nullptr ? window_.camera : camera; }
    // editor commands
    [[nodiscard]] CommandResult run(std::string_view name, const core::json::Value& params = core::json::Value(core::json::Object{}));
    [[nodiscard]] const std::string& command_log() const noexcept JAGE_LIFETIMEBOUND { return recording_.path; }
    // Records to a new file, or appends to an empty one or a log of its own (first line a recorded command); "" stops. Any other file, a link at
    // the name and a file that cannot be opened for appending are refused and left unchanged, the current recording with them (manual 14, "Command log").
    [[nodiscard]] bool set_command_log(std::string_view file, std::string& error);
    bool set_command_log(std::string_view file);  // the same, a refusal on the console
    // The same for `relative` below `root`, checked and opened through folder handles, so a folder swapped for a link meanwhile is refused.
    [[nodiscard]] bool set_command_log(const platform::ResolvedRoot& root, std::string_view relative, std::string& error);
    void record_command(std::string_view name, const core::json::Value& params);  // for a gesture whose command ends beside the frame
    [[nodiscard]] std::string command_log_text() const;  // what is recorded so far, held entries included
    [[nodiscard]] bool replay(std::string_view log_file, std::size_t& applied, std::string& error);
    [[nodiscard]] bool replaying() const noexcept { return !paused_logs_.empty(); }  // each step ends before the next one
    [[nodiscard]] std::uint64_t edit_count() const noexcept { return edits_; }
    // console
    [[nodiscard]] const std::vector<ConsoleEntry>& console() const noexcept JAGE_LIFETIMEBOUND { return console_; }
    void clear_console() { console_.clear(); console_view.selected = 0; unread_error_ = 0; ++console_revision_; }
    ConsoleView console_view;  // read it; set_console_view changes it
    void set_console_view(ConsoleView view);  // a chosen entry its filters hide is no longer chosen
    // the newest line for the status bar: the editor's own, or a warning of any subsystem; its revision moves with each
    [[nodiscard]] const ConsoleEntry* last_said() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::uint64_t said_revision() const noexcept { return said_revision_; }
    // An attached client called a tool within the last seconds; the status bar says so once, however many calls come.
    static constexpr double kAgentSeconds = 4;
    [[nodiscard]] bool agent_working() const noexcept { return agent_quiet_ < kAgentSeconds; }
    [[nodiscard]] const ConsoleEntry* unread_error() const noexcept JAGE_LIFETIMEBOUND;  // the newest error until it is chosen in the Console or cleared
    void log_compile_error(std::string_view subsystem, std::string_view line);
    void compiled_well();  // the compile's errors leave the status bar; one of another kind that they covered shows again
    // Everything a person may wait for, the newest first: core::Work of any subsystem, the operations and the background jobs.
    struct RunningWork {
        std::string id, title, step;  // id: "work:3", "operation:5", "background:<key>"
        std::uint64_t done = 0, total = 0;
        bool cancellable = false, cancel_asked = false;
        double seconds = 0;
    };
    [[nodiscard]] std::vector<RunningWork> running_work() const;
    [[nodiscard]] bool cancel_work(std::string_view id, std::string& error);
    [[nodiscard]] std::uint64_t console_revision() const noexcept { return console_revision_; }  // moves with every entry and repeat
    void install_console_sink();   // routes core::emit into the console (restored on destruction)
    // An rhi error of a GPU that other work held (manual 14, "Console"): kept for the log file and counted, true; tick says it once in plain words.
    bool gpu_hold_line(std::string_view message);
    [[nodiscard]] std::uint64_t gpu_hold_revision() const noexcept { return gpu_hold_revision_; }  // moves with each such line of tick: a view draws again
    void append_console_line(core::Severity s, std::string_view subsystem, std::string_view message, bool engine_line);
    void log(core::Severity s, std::string_view subsystem, std::string_view message, bool engine_line = false);
    // Append to a new, empty or headed console log. A refusal closes the old mirror.
    [[nodiscard]] bool open_console_log(std::string_view file, std::string& error);
    // The editor's own log `<folder>/editor.log`, a log it wrote before moved to editor-prev.log, never a link; false writes none, a Warning says why.
    [[nodiscard]] bool open_editor_log(std::string_view folder);
    [[nodiscard]] const std::string& console_log_file() const noexcept JAGE_LIFETIMEBOUND { return console_log_path_; }
    bool console_stdout = false;
    // autosave and preferences
    float autosave_quiet_seconds = 5;
    bool autosave_enabled = true;
    bool world_busy = false;   // the last world.open was refused because another process packs the world
    bool opens_start_scene = false;  // a project opens with its start scene active, as in the editor (jage mcp)
    bool reopen_world = true;  // the preferences' streamed world opens with the project (the windowed editor, jage mcp; not jage edit)
    // That world's check of its files and packages runs in the background and the world opens once it ends (the windowed editor).
    bool open_world_in_background = false;
    // Everything the open of `world` reads, packs and derives, made in the background; `args` run as world.open once it is there, null
    // when the scene view opens it by itself (a new renderer). True also when it already runs.
    [[nodiscard]] bool prepare_world_open(const std::string& world, core::json::Value args, std::string& error);
    [[nodiscard]] bool world_prepared(std::string_view world) const;
    [[nodiscard]] std::unique_ptr<player::PreparedWorld> take_prepared_world(std::string_view world);  // once; null when there is none
    [[nodiscard]] bool world_checking() const;  // a background check of a world runs, or waits for the script types
    void tick(float dt);           // autosave debounce, play step when playing
    [[nodiscard]] float timer_due() const noexcept;  // seconds until tick has timed work (autosave); 1e9 when none
    [[nodiscard]] std::string preferences_file() const;
    [[nodiscard]] static std::string preferences_file(const scene::Project& project);
    [[nodiscard]] bool save_preferences(std::string& error);
    void save_preferences_beside();  // the same with the write beside the frames of a window; a failure goes to the console
    [[nodiscard]] bool load_preferences();
    core::json::Value layout;      // the dock layout the shell persists through the preferences
    std::string active_layout = "Default";  // last loaded or saved named layout
    std::function<void()> sync_layout_hook;          // EditorApp installs: pulls live floating geometry into layout
    std::function<bool(const platform::ClipboardPicture& picture, std::string& error)> copy_picture;  // the windowed EditorApp installs the system's clipboard
    // The Scene view's canvas with everything painted over it, at a size and its pixels per point; EditorApp installs it, false without a canvas.
    std::function<bool(std::uint32_t width, std::uint32_t height, float scale, std::vector<std::uint8_t>& rgba, std::string& error)> paint_scene_aids;
    PictureOptions picture_options;  // the user's, in the editor state
    // What the undo steps of all open documents may keep, the user's (edit.undo_limit): over it the oldest go, never one of a history's newest kUndoStepsKept.
    static constexpr std::size_t kUndoMegabytes = 1024, kUndoStepsKept = 100;
    std::size_t undo_megabytes = kUndoMegabytes;
    std::function<std::string()> maximise_target_hook;  // EditorApp installs: hovered or focused panel for Shift+Space
    std::string template_id;       // the template the project was created from, kept in its preferences (manual 14, "The first open")
    core::json::Value build_and_run;  // Build And Run's platform, device and options, kept in the preferences
    core::json::Value game_view;      // the Game View's presets, chosen preset and choices, kept in the preferences (manual 14, "Game view")
    core::json::Value project_window; // how the Project window shows the assets, kept in the preferences (manual 14, "Project window")
    std::string created_from;      // the template id of --created-from or project.new, applied once at the next first open
    std::shared_ptr<std::atomic<bool>> session_ends = std::make_shared<std::atomic<bool>>(false);  // set by shutdown: a job that writes a new project ends and leaves nothing
    bool persons_run = false;      // a windowed editor a person started: remember the projects it opens
    bool start_view = false;      // a person's run without a project shows the start view in place of the dock
    bool restartable = false;      // an open editor, which editor.restart closes and starts again
    std::string restart_with;      // the engine it goes on with once it is closed; empty without a restart
    enum class Restart : std::uint8_t { None, Settled, Closing };
    Restart restart = Restart::None;  // Settled: no attached client's request starts any more; Closing: none ends any more
    core::json::Value reopen_options;  // of world.open, for the world a restart opens again ("world" names it)
    [[nodiscard]] bool opens_world(std::string_view world) const noexcept;  // it is on its way: checked, or waited for
    [[nodiscard]] std::string_view opening_world() const;  // the world on its way into the Scene view, empty with none and after one that did not open
    std::string window_request;    // window.* commands leave their request here; the shell consumes it each frame
    std::vector<scripting::ToolInfo> project_tools;  // the project's [Tool] methods as tools.list or tools.menu last found them
    std::string project_tools_error;  // why the last tools.list or tools.menu found none; the Tools palette shows it
    // background work (manual 14, the Tools menu): `work` runs on its own thread, `finish` on the main thread in the tick after it ended
    std::int64_t play_waits_ns = 30'000'000'000;  // of a pressed Play for the strokes of scene tools, then it starts without them
    struct ProfilerView {
        std::string path, baseline, view, filter;
        std::int64_t from = 0, to = 0;
        std::uint64_t revision = 0;
    } profiler_view;
    std::shared_ptr<ProfileTimeline> profiler_capture;
    std::vector<std::string> profiler_files;
    std::string profiler_error;
    bool record_play_starts = true;
    bool debug_code = false;  // the compiles of Play and of the script types make Debug code (play.debug_code; manual 22, "Debug code"), kept per project
    void finish_play_trace(bool cancelled);
    [[nodiscard]] bool awaiting_profile_picture() const noexcept { return trace_picture_ >= 0; }
    void finish_picture_wait(bool drawn);
    void trace_stream_wait();
    bool frame_loop = false;  // an EditorApp ticks this session every frame, so a command may leave its long work to the background
    [[nodiscard]] bool in_window() const noexcept { return frame_loop && open_world_in_background; }  // someone looks at its frames: none waits for loading
    // Build: every panel is brought up to date as the job starts and as it ends. Leave: they show nothing of it, and what its `finish` changes that says itself, with touch() or build_panels().
    enum class JobPanels : std::uint8_t { Build, Leave };
    [[nodiscard]] bool start_background(std::string_view key, std::string title, std::function<void()> work, std::function<void(Session&)> finish, std::string& error, JobPanels panels = JobPanels::Build);
    [[nodiscard]] bool background_running(std::string_view key) const;
    struct BackgroundProgress { std::string key, title; double seconds = 0; };
    [[nodiscard]] std::vector<BackgroundProgress> background() const;  // the running jobs, oldest first
    void finish_ended_background() { poll_background(false); }  // what the tick does: the ended jobs' finish
    void finish_background_job(std::string_view key);  // waits for that job and runs its finish; without one nothing
    void finish_background();  // waits for every job and runs its finish: shutdown, the destructor, an EditorApp that ends
    // project.json under the project lock; with a frame loop a held lock queues the save on a background job that retries until it is free (manual 14, "Saving the project")
    [[nodiscard]] bool save_project(std::string& error, bool beside = false);
    // "saving project.json, waiting for <the holder's note>" while a queued save waits, "project.json is not saved: <why>" after one that was refused, else empty.
    [[nodiscard]] std::string project_save_state() const;
    [[nodiscard]] core::json::Value project_save_result() const;  // {"queued": false} or {"queued": true, "state"}: the member `save` of a command that saved
    [[nodiscard]] bool has_unsaved_project(std::string& holder) const;
    [[nodiscard]] std::string unsaved_project_message(std::string_view holder) const;
    [[nodiscard]] bool wait_project_save(std::string& error);
    void discard_project_save();
    [[nodiscard]] const std::string& last_project_save_error() const noexcept { return last_project_save_error_; }
    std::int64_t project_save_wait_ns = std::int64_t{600} * 1'000'000'000;  // how long a queued save waits before it fails
    // child runs with --progress (manual 14, "Operations"): one per group, the group's lock in <home>/locks, their diagnostics in this console
    [[nodiscard]] platform::Operations& operations() JAGE_LIFETIMEBOUND;
    // `ended` runs on the main thread in the tick or the wait that first sees the operation ended
    using OperationEnded = std::function<void(Session&, const platform::OperationState&)>;
    void after_operation(std::uint64_t id, OperationEnded ended);
    void finish_operations();
    std::string jage_program;  // the jage an operation and a package command run; empty: this program when it is jage
    // The program a package command starts; false with a sentence when this process is no jage and jage_program is empty (the Python surface).
    [[nodiscard]] bool tool_program(std::string& program, std::string& error) const;
    // packages (manual 14, "Packages"): the reader's refusal that opened the project without its packages, empty once they read
    [[nodiscard]] const std::string& package_refusal() const noexcept JAGE_LIFETIMEBOUND { return package_refusal_; }
    bool package_prompt_dismissed = false;  // "Open without them" answered the open's prompt
    bool material_migration_offered = false;  // the project's documents were checked once for colliders the migration still has to write (physics.material.migrate)
    std::string package_error;  // the last package.remove, link or unlink that failed off the UI thread; the Packages page shows it
    // After a package command changed the project: the packages read again, the assets scanned, the C# build started in a frame loop.
    void reload_packages();
    void refresh_package_list() { ++packages_revision_; touch("packages"); }  // a package command ended and changed no project file
    [[nodiscard]] std::uint64_t packages_revision() const noexcept { return packages_revision_; }
    Camera camera;  // the active scene's; each open scene keeps its own (OpenDocument::camera)
    void camera_moved() noexcept { ++camera_revision_; }  // a camera change repaints the viewport without rebuilding the panels
    // A move by hand from where the camera is: the Scene view's exposure follows it, after any other change it is taken at once.
    void camera_flew() noexcept { camera_moved(); ++camera_flights_; }
    [[nodiscard]] std::uint64_t camera_revision() const noexcept { return camera_revision_; }
    [[nodiscard]] std::uint64_t camera_flights() const noexcept { return camera_flights_; }
    // scene tools (tool.* and view.pivot, view.space): what a viewport drag does and where the gizmo sits, per user
    std::string tool = "select";   // hand, select, move, rotate, scale, rect, transform
    bool pivot_center = false;     // the gizmo at the selection's centre instead of the primary's pivot
    bool space_local = false;      // gizmo axes and the rotate tool in the primary's local space instead of world space
    struct Snap {
        bool enabled = false;
        float move = 0.25f, rotate = 15, scale = 0.1f;  // metres, degrees, a factor's step
        bool world = false;                             // moves land on the world's grid instead of counting from where they began
        bool surface = false, align = false;            // a free move sets the selection onto the surface under the pointer, upright or along its normal
        bool pixel = false, cell = false, neighbour = false;  // 2D plane snapping: artwork pixels, tile cells and nearby sprite edges/centres/pivots
    };
    Snap snap;                     // gizmo drags snap when enabled, or while Command (Ctrl) is held when not
    Helpers helpers;               // which helper wires the scene view draws (view.helpers)
    std::string unmoved;           // why the window's newest undo or redo did nothing (note_unmoved)
    std::uint64_t unmoved_count = 0;
    void note_unmoved(bool redo, std::string_view reason);
    void note_in_view(std::string text);  // one line in the Scene view for some seconds and in the status line
    EditMarks edit_marks;          // hidden and locked while editing (view.hide, view.lock)
    float fly_speed = 5;           // metres per second of the scene view's fly camera (view.fly_speed, the wheel while flying)
    bool fly_speed_set = false;    // a person or a command chose it; else it fits the open scene (fit_fly_speed)
    bool fly_hint_done = false;    // the wheel was used while flying: the view's line of fly keys stays away
    bool overlays = true;          // the scene view's grid and selection outline (view.overlays); off: only what the game's renderer draws
    struct ViewOverlays {
        bool tiles = true;         // tile layers dressed in Edit Mode
        bool lights_2d = true;     // 2D light range, direction and cone overlays and handles
        bool occluders_2d = true;  // 2D shadow edge overlays and endpoint handles
        bool camera_2d = true;     // 2D camera frame, offset and margins overlays and handles
        bool colliders_2d = true;  // XY collider outlines
        std::uint64_t revision = 0;
    };
    ViewOverlays view_overlays;    // per-kind toggles in the Scene view's overlay menu (view.overlays)
    bool component_icons = true;   // the scene view's icons of lights, cameras, sounds, probes and decals (gizmo.icons)
    bool camera_preview = true;    // the scene view shows the selected camera's picture in a corner (camera.preview)
    int view_scale = 0;            // the share of its pixels the scene view's scene draws at, in percent (view.scale): 0 Auto, else 100, 75 or 50
    bool view_frame_time = false;  // the scene view shows its frame's times, rate and scale in a corner (view.frame_time)
    bool edit_systems_on = true;   // the project's Edit Mode systems run in the Scene view (view.systems)
    std::vector<std::string> edit_systems_off;  // those switched off by name (view.system)
    bool view_animate = false;     // the scene view's clock runs while editing (view.animate)
    bool view_neutral = false;     // the scene view's lit draw modes show a fixed neutral light instead of the scene's (view.light)
    NeutralLight view_neutral_light;  // and where that light stands
    bool view_game_pixels = false; // the 2D Scene view draws at the 2D camera's reference resolution scaled by whole numbers (view.game_pixels)
    std::string view_game_pixels_preset = "Project";  // chosen resolution preset from the Game tab's list for Game Pixels
    int view_game_pixels_zoom = 0; // whole-number enlargement override while Game Pixels is on (0 = preset's own fit multiple)
    ViewLook view_look;            // the effects the scene view draws and its brightness (view.effects, view.brightness)
    std::string draw_mode = "shaded";  // scene view shading or debug draw mode (view.draw_mode), per project
    std::vector<std::string> folded_components;  // inspector foldouts the user collapsed (inspector.fold), by component type
    std::map<std::string, std::string> inspector_tabs;  // the chosen tab per "<type>/<strip>" (inspector.tab), kept with the preferences
    core::json::Value animation_graph_view;  // the graph the Animation Graph panel shows and where its boxes stand, per project and user
    GraphChoice graph_choice;
    std::map<std::string, core::json::Value> inspector_window_values;  // the values of attribute windows by type (inspector.window), kept with the preferences
    std::shared_ptr<InspectorConditions> inspector_condition_state;  // method condition answers and their worker (inspector_attributes.cpp)
    // the commands a person chose last in a menu or the palette, newest first, as {"command", "params"}; kept in the preferences
    std::vector<core::json::Value> recent_commands;
    void note_recent(std::string_view command, const core::json::Value& params);
    std::vector<std::string> expanded_mesh_materials;  // inline MeshRenderer material cards opened in this session (not persisted)
    std::string inspected_texture, inspected_texture_summary;
    std::string asset_selection;   // the asset the Project window selected, relative to assets/ (model.place's default)
    std::vector<std::string> asset_selections;  // all assets currently selected in the Project window (single or multi-select)
    std::string inspected_material;  // primary material shown in the Inspector while no entity is selected (material.inspect)
    std::vector<std::string> inspected_materials;  // all materials shown together in the Inspector (multi-material edit)
    std::string inspected_content;  // a library's content shown in the Inspector over the selection (extensions.hpp, show_in_inspector)
    std::string inspected_volume;  // volume profile shown in the Inspector while no entity is selected (volume.inspect)
    std::vector<std::string> expanded_volume_profiles;  // inline Volume profile cards opened in this session
    std::vector<std::string> folded_volume_effects;  // collapsed effect cards inside the Volume profile editor
    std::string material_preview_shape = "sphere";  // live material preview shape (sphere, cube, plane)
    float material_preview_yaw = 0.45f, material_preview_pitch = 0.25f;  // live material preview orbit angles (radians)
    struct MaterialOrbitDrag { bool active = false; float x = 0, y = 0, yaw0 = 0, pitch0 = 0; };
    MaterialOrbitDrag material_preview_drag;  // held orbit drag on the Inspector preview image
    std::uint64_t asset_reveals = 0;  // asset.show counts: the Project window opens the folder of asset_selection again
    // play mode: a world from the active scene, stepped by the time domain's clock (manual 17)
    [[nodiscard]] bool play(std::string& error);
    // play mode over the network: the session owns the play until stop
    [[nodiscard]] bool play_networked(std::unique_ptr<NetPlay> play, std::string& error);
    void open_networked(std::unique_ptr<NetPlay> play);  // in a window: its worlds come up in slices of the frames, then it plays
    [[nodiscard]] NetPlay* net_play() noexcept JAGE_LIFETIMEBOUND { return net_play_.get(); }
    void stop();  // the game hears its end first (Application.Ending, reason PlayModeEnded), unless it ended itself
    // The window system's logoff or shutdown: play mode ends as stop does and the unsaved edits get a recovery copy when autosave is on.
    void end_session();
    // What end_session did with the unsaved edits, for the window that says why the editor ends; empty when there were none.
    [[nodiscard]] const std::string& recovery_note() const noexcept JAGE_LIFETIMEBOUND { return recovery_note_; }
    [[nodiscard]] bool has_unsaved_changes() const;  // an open document differs from its file, or a registered kind of work is unsaved
    // The same for one scene, or for a streamed world with its chunk documents: the mark on its head, the toolbar and the window title.
    [[nodiscard]] bool has_unsaved_changes(std::string_view scene) const;
    // Work that is no document joins the unsaved mark, the questions and every real save; a second one of the same kind replaces the first.
    void add_unsaved_work(std::unique_ptr<UnsavedWork> work);
    // Before unsaved work goes: true when there is none, it was saved, or it was given up (`discard`, or the answer of ask_unsaved).
    [[nodiscard]] bool settle_unsaved(UnsavedScope scope, std::string_view scene, Closing& closing, std::string& error);
    // The two halves: ask_closing asks and saves and leaves a Discard to discard_unsaved, for a command that can still fail in between.
    [[nodiscard]] bool ask_closing(UnsavedScope scope, std::string_view scene, Closing& closing, std::string& error);
    [[nodiscard]] bool discard_unsaved(UnsavedScope scope, std::string_view scene, const Closing& closing, std::string& error);
    // The same beside the frames of a window (settled_first): asks, then a job writes what is saved, or keeps what is given up. `then` hears why nothing may
    // go, or nothing; asks_to_close says whether an edit made meanwhile has to be asked about, and discard_unsaved gives up.
    using Settled = std::function<void(Session&, const Closing&, const std::string& error)>;
    void settle_beside(UnsavedScope scope, const std::string& scene, Closing closing, Settled then);
    [[nodiscard]] bool asks_to_close(UnsavedScope scope, std::string_view scene, const Closing& closing);
    [[nodiscard]] std::vector<std::string> unsaved_in(UnsavedScope scope, std::string_view scene);  // what the closing question names
    // Whether a command's saves run beside the frames, and it goes on after them.
    [[nodiscard]] bool saves_beside() const noexcept { return frame_loop && watch_in_background && !answers_now(); }
    // save_beside, then project.json for a request of all, then with `assets` the asset manifest, as a build reads them; `then` hears what was not written.
    void save_files(SaveRequest request, bool assets, std::function<void(Session&, const std::string& error)> then);
    // The autosave: the changed documents beside the project's scenes, in cache/recovery/documents, the newest three copies kept.
    [[nodiscard]] bool write_recovery_copy(std::string& error);
    void renew_recovery_copy();  // beside the frames, without the quiet wait: names or places in the copy so far are no longer there
    [[nodiscard]] std::string recovery_folder() const;  // of this session's copies, empty before the first
    [[nodiscard]] std::string recovery_name();          // what that folder is called, known before there is one
    // For any thread: the documents that sessions whose process is gone left, and with `kept` the kept versions. add_other_work puts the other kinds behind them.
    [[nodiscard]] std::function<UnsavedLook()> unsaved_look(bool kept) const;
    void add_other_work(std::vector<FoundWork>& found);
    [[nodiscard]] std::vector<FoundWork> recoverable();  // what sessions whose process is gone left
    // keep: the found work comes back, still unsaved; else it is dropped. `kind` empty: every kind.
    [[nodiscard]] bool recover(bool keep, std::string_view kind, bool overwrite_outside, std::string& error);  // whole when it returns; a window asks through with_looks (kept_opening.hpp)
    [[nodiscard]] const CallerMarks& opened_by() const noexcept { return opened_by_; }  // who opened the project: its scenes and its world open for that caller
    void offer_recovery();  // asks through ask_recover, or logs one warning that names project.recover
    void clear_leftovers();  // beside the frames: the unfinished files of a killed save that lie beside the project's own (FileTransaction::leftovers)
    // The files as they are; the open changes go, and an unsaved move whose other end stays open is kept at both (manual 14, "Unsaved work").
    [[nodiscard]] bool reload_scene(std::string_view name, std::string& error);
    // Several read again together, all or none: a move between two of them goes. `tied`: open documents that have to come along, when that is why not.
    [[nodiscard]] bool reload_scenes(const std::vector<std::string>& names, std::vector<std::string>& tied, std::string& error);
    // The same beside the frame in a window, once no other step holds the files; at once without one. `error`: why it was not done.
    struct Reload;  // kept_opening.hpp
    using Reloaded = std::function<void(Session&, const std::vector<std::string>& tied, const std::string& error)>;
    void reload_beside(std::vector<std::string> names, Reloaded done, bool client = false);
    void reload_later(const std::string& name);  // after the file step that runs; one that is edited until then stays and says so
    // One question for every open document whose files another program changed; a window looks for them on a job. `again`: also for a version Cancel put off.
    void check_disk(bool again = true);
    // A write of one of a document's files that went past it (a palette edit): known from now on when `before` is what the editor knew.
    void note_own_write(std::string_view document, std::string_view file, std::uint64_t before, std::uint64_t after);
    void mark_unsaved(OpenDocument& d);  // its content changed without an edit of its own: a file step it did not follow alike
    void note_own_write_at(std::string_view path, std::uint64_t before, std::uint64_t after);  // the same for a file of whichever open document owns it
    // Copies `files` (absolute paths) into one kept entry; false when that fails: then nothing may replace them.
    [[nodiscard]] bool keep_files(std::string_view name, std::string_view what, const std::vector<std::string>& files, std::string& error);
    [[nodiscard]] std::vector<KeptEntry> kept_versions() const;  // the newest first, entries of file steps (document "files") included
    // Opens kept versions, unsaved; an entry of files is taken back. An object that stands in another document of its streamed world stays there. Look: `o.look()` on any thread, then again.
    enum class KeptAnswer : std::uint8_t { Opened, Refused, Look };
    [[nodiscard]] KeptAnswer open_kept(KeptOpening& o, std::string& error);
    // Brings the copies back or sets them aside. Of two sessions' copies each object of a streamed world opens once; one that cannot open beside the others is kept as a version and named.
    [[nodiscard]] KeptAnswer recover(Recovery& r, std::string& error);
    // Why nothing is written now: the drive the project was opened on is not there. Empty while it is.
    [[nodiscard]] std::string drive_away() const;
    // Work an autosave would copy, after `dt` more seconds without or with edits: what tick and the MCP server's wait call.
    void autosave_step(float dt);
    [[nodiscard]] bool autosave_due() const noexcept { return autosave_enabled && copy_due_; }
    // While one lives nobody is asked: an agent's command gets the refusal that names its argument.
    class Unattended {
    public:
        explicit Unattended(Session& s) noexcept : session_(s) { ++session_.unattended_; }
        ~Unattended() { --session_.unattended_; }
        Unattended(const Unattended&) = delete;
        Unattended& operator=(const Unattended&) = delete;
    private:
        Session& session_;
    };
    [[nodiscard]] bool unattended() const noexcept { return unattended_ != 0; }
    // No person answers a question: a client's command runs, or what one left for a later frame.
    [[nodiscard]] bool asks_nobody() const noexcept { return unattended() || static_cast<bool>(platform::CallMarks::current()); }
    [[nodiscard]] bool at_once() const noexcept { return at_once_ != 0; }
    // While one lives a command that runs others gets their answers at once: none of them goes on beside the frames.
    class AtOnce {
    public:
        explicit AtOnce(Session& s) noexcept : session_(s) { ++session_.at_once_; }
        ~AtOnce() { --session_.at_once_; }
        AtOnce(const AtOnce&) = delete;
        AtOnce& operator=(const AtOnce&) = delete;
    private:
        Session& session_;
    };
    // The shell's questions; without them a command refuses and names the argument that decides.
    std::function<UnsavedAnswer(const std::string& what)> ask_unsaved;
    std::function<RecoverAnswer(const std::string& what)> ask_recover;
    std::function<ReloadAnswer(const std::string& documents, bool unsaved)> ask_reload;
    core::FrameBudget* frame_budget = nullptr;  // what can wait asks it in a window's frame; null: nothing waits (manual 14, "The frame's budget")
    std::function<void(const std::string& text)> tell_save_failed;  // a person's save that ran beside the frame
    std::function<bool(const std::string& text)> ask_save_rest;  // true: save the world without the documents that cannot be written
    std::function<bool(const std::string& text)> ask_overwrite;  // true: write although files on disk go that the editor does not know
    std::function<bool(const std::string& text)> ask_drop_strokes;  // true: take away what an older corridor ground holds on top; false keeps it
    std::function<bool(const std::string& text)> ask_empty_names;  // true: empty the fields the text lists
    std::function<bool(const std::string& text)> ask_fit_bounds;   // true: set the box the text names
    std::function<bool(const std::string& text)> ask_delete_documents;  // true: the scenes and prefabs the text lists go to the trash
    std::function<bool(const std::string& text)> ask_clear_cache;  // true: delete what cache.clear takes, which the text names
    std::function<bool(const std::string& text)> ask_engine_part;  // true: download the parts of the engine the text names with their sizes
    std::uint64_t engine_parts_revision = 0;  // moves when parts of the engine came or went
    [[nodiscard]] const std::vector<std::unique_ptr<UnsavedWork>>& unsaved_work() const noexcept JAGE_LIFETIMEBOUND { return unsaved_work_; }
    void shutdown();  // play mode (game units, their networked worlds, audio) and the language server end while every static lives
    // The pause of the editor's own controls: a pause screen of the game stops the game beside it, with the game's sound going on.
    void pause(bool paused);
    void step() { step_once_ = true; }  // the next tick runs one base step instead of a frame
    [[nodiscard]] const CallerMarks& play_caller() const noexcept JAGE_LIFETIMEBOUND { return play_caller_; }  // who pressed Play or started this play
    [[nodiscard]] bool playing() const noexcept { return world_ != nullptr || replay_ != nullptr || net_play_ != nullptr; }
    [[nodiscard]] bool paused() const noexcept;
    [[nodiscard]] ecs::World* world() noexcept JAGE_LIFETIMEBOUND { return net_play_ != nullptr ? &net_play_->world() : replay_ != nullptr ? replay_->world() : world_.get(); }
    [[nodiscard]] sim::Simulation* simulation() noexcept JAGE_LIFETIMEBOUND {
        return net_play_ != nullptr ? &net_play_->simulation() : replay_ != nullptr ? replay_->simulation() : sim_.get();
    }
    // Plays a recording in a world of its own, paused at its first step: a scenario's, or a registered host's without a scene.
    [[nodiscard]] bool play_replay(std::unique_ptr<sim::Replay> replay, std::string& error);
    // The recording the starting play plays back: it takes the clock once the game's code is in, paused at its first step.
    void play_back(std::unique_ptr<sim::Replay> replay) noexcept { replay_next_ = std::move(replay); }
    [[nodiscard]] bool replay_waits() const noexcept { return replay_next_ != nullptr; }
    [[nodiscard]] sim::Replay* replay() noexcept JAGE_LIFETIMEBOUND { return replay_.get(); }
    // the play world's script units (manual 22): null outside play mode and during a replay
    [[nodiscard]] scripting::ScriptHost* scripts() JAGE_LIFETIMEBOUND;
    // Records the play's clock; a recording holds the game's systems, so in a window it begins once their code is in.
    [[nodiscard]] bool start_recording(const sim::RecordOptions& o, std::string& error);
    [[nodiscard]] bool recording_waits() const noexcept { return record_next_.has_value(); }
    [[nodiscard]] bool finish_recording(sim::Recording& out, std::string& error);
    [[nodiscard]] sim::Recorder* recorder() noexcept JAGE_LIFETIMEBOUND { return recorder_.get(); }
    // present when the scene places entities on the earth; nullptr otherwise
    [[nodiscard]] geo::FloatingOrigin* origin() noexcept JAGE_LIFETIMEBOUND { return origin_.get(); }
    void edit_origin(const std::function<void(geo::WorldOrigin&)>& edit);
    // the play world's entity of a document entity (kNullEntity when unknown or not playing)
    [[nodiscard]] ecs::Entity play_entity(const scene::LocalId& id) const;
    [[nodiscard]] bool play_camera_checked() const noexcept { return play_camera_checked_; }  // Start has run: a game that makes its camera has one
    // the name of the object an entity of Edit Mode's or the play's world stands for; empty for one that is no object of the scene
    [[nodiscard]] std::string object_name(const ecs::World& world, ecs::Entity entity);
    [[nodiscard]] const sim::FrameResult& last_frame() const noexcept JAGE_LIFETIMEBOUND { return last_frame_; }
    // the clock play mode starts with (sim.configure): base rate (the project's until it is configured) and simulated UTC epoch
    // The open project's settings as they stand, unsaved edits included, for this process (every start of play calls it); refusals go to the console.
    void load_project_settings();
    std::uint32_t sim_base_hz = sim::kDefaultBaseHz;
    std::int64_t sim_epoch_ns = 0;
    [[nodiscard]] std::uint64_t play_frames() const noexcept { return play_frames_; }
    // Play of a project with C# below source/ and no named assemblies compiles it first (manual 14, "Play compiles the game's code")
    [[nodiscard]] bool play_compiles() const;
    [[nodiscard]] bool project_has_csharp() const;
    [[nodiscard]] static bool folder_has_csharp(const std::string& project);  // any thread

    // false under `jage mcp --no-code` and in a process a call of such a server started: opening a project neither builds its C# nor loads
    // the assembly it built before.
    bool project_code = true;
    bool no_extensions = false;
    bool trust_on_open = false;
    std::function<bool(const std::string& folder)> ask_extensions;
    std::function<bool(const std::string&)> ask_editor_author;
    [[nodiscard]] bool extensions_trusted() const noexcept { return extension_trust_ == true; }
    [[nodiscard]] bool extensions_allowed() const noexcept { return extensions_trusted() && !no_extensions && project_code_open(); }
    [[nodiscard]] std::string extension_question();
    bool trust_extensions(bool allow, std::string& error);
    [[nodiscard]] std::string_view extension_build_reason() const;
    bool take_script_build(const scripting::CodeResult& build, std::string& error);
    // project_code, and no MCP call of a server started with --no-code on this thread
    [[nodiscard]] bool project_code_open() const noexcept;
    // Interactive windows compile stale C# in the background on open so own components are editable before Play.
    bool auto_compile_schemas = false;
    [[nodiscard]] std::uint64_t schema_build() const noexcept { return schema_build_; }
    // Moves with the compile and the load of the project's script types; 0 while neither runs.
    [[nodiscard]] std::uint64_t schema_work() const;
    static constexpr std::string_view kTypesWaitForGame = "the last game's code is still being unloaded: the script types load by themselves right after it";
    [[nodiscard]] bool script_types_loading() const { return background_running(kSchemasJob) || !schemas_next_.empty(); }  // beside the frame, after game_code_leaves()
    void wait_script_types() { while (background_running(kSchemasJob)) finish_background_job(kSchemasJob); }  // commands without a window and tests
    [[nodiscard]] bool game_code_leaves() const { return background_running(kCodeLeavesJob); }  // its end frees what scripts hold: no C# of the project starts before
    [[nodiscard]] const std::string& schema_error() const noexcept JAGE_LIFETIMEBOUND { return schema_error_; }
    [[nodiscard]] std::vector<std::string> edit_schema_assemblies() const;
    bool load_edit_schemas(std::span<const std::string> assemblies, std::string& error, std::string editor = {});
    void unload_edit_schemas();
    [[nodiscard]] const std::vector<scripting::SchemaUnit>& edit_schemas() const noexcept JAGE_LIFETIMEBOUND { return edit_schemas_; }
    bool refresh_edit_schemas_from_disk(std::string* error = nullptr);
    void refresh_edit_schemas_beside_frame();  // in a window: the runtime starts and the assembly loads on a thread, a later frame takes the types
    std::uint64_t start_schema_build(bool force = false, std::string* error = nullptr);
    void choose_debug_code(bool on);  // and compiles the script types again where the editor compiles them by itself
    [[nodiscard]] std::string debug_code_refusal() const;  // why the choice cannot change now; empty: it can
    // A new C# script's component comes to Add Component by itself: a tick compiles it once nothing else compiles or plays.
    void await_new_script() noexcept { new_script_ = new_script_ || (auto_compile_schemas && frame_loop); }
    void compile_new_scripts();
    void cancel_schema_build();
    void end_schema_build(const platform::OperationState& o);
    [[nodiscard]] std::uint64_t play_build() const noexcept { return play_build_; }  // the running compile's operation, 0 when none
    void begin_play_build(std::uint64_t operation) noexcept { play_build_ = operation; }
    // the compile's end: a written assembly makes Play ready, a failure or Cancel refuses Play with its sentence and the compiler's lines
    void end_play_build(const platform::OperationState& o);
    // a ready Play starts at the next frame boundary, as a pressed one; true when one was ready
    bool start_ready_play();
    [[nodiscard]] bool play_ready() const noexcept { return play_ready_; }
    // A start that waits until no debugger is attached: a second load of the code gets none of its breakpoints.
    [[nodiscard]] bool play_waits_for_debugger() const noexcept { return play_debugger_ && play_ready_; }
    void hold_play();        // a press without a compile: ready, started at a frame boundary once the shaders are compiled and the edits written
    // What a press of Play in a window writes first, beside the frames: the asset index, the open world's edits, the recovery copy.
    [[nodiscard]] bool play_written();  // true once a ready Play may start; each is written once a press, play() writes what came since
    [[nodiscard]] bool play_writing() const noexcept { return play_ready_ && play_write_ != PlayWrite::None; }
    bool cancel_play_start();  // ends a start at the step it is in, before play mode or in it; false when none starts
    // how the Play of a compile ended: 0 while it runs or waits for its frame, 1 play mode started, -1 refused or cancelled
    [[nodiscard]] int play_build_outcome(std::uint64_t operation) const noexcept;
    // Whether a client's Play fills its worlds over the frames and answers once it runs; the next step of a replay needs it at once.
    [[nodiscard]] bool play_opens_beside() const noexcept { return client_beside() && !answers_now() && !replaying(); }
    [[nodiscard]] bool play_waits_for_job() const noexcept;  // its start does nothing until a job ends
    [[nodiscard]] const std::string& play_refusal() const noexcept JAGE_LIFETIMEBOUND { return play_refusal_; }
    // A Play from the press to the game's first step, in an editor with windows (manual 14, "The start of Play"): the step it is in, shown in
    // the toolbar, the views and the status bar. A step that keeps the thread runs once a frame has shown its name.
    [[nodiscard]] bool play_starting() const noexcept { return play_start_ != nullptr; }
    bool start_step(std::string_view step, std::uint64_t done = 0, std::uint64_t total = 0);  // enters the step; true: it may run now
    static constexpr std::string_view kSavingEdits = "saving the edits", kShaders = "preparing the shaders", kDebuggerStep = "waiting until the debugger is detached in your code editor";
    static constexpr std::string_view kFirstPicture = "drawing the first picture";  // the start's last step, which the Game View ends
    static constexpr std::string_view kViewedWorld = "opening the viewed world";
    [[nodiscard]] std::string_view play_start_step() const noexcept { return play_start_ != nullptr ? std::string_view(play_start_->step) : std::string_view(); }
    void end_play_start();
    void begin_view_start();  // a networked play shows another of its worlds: a streamed one brings its ground in first
    [[nodiscard]] bool play_start_cancels() const noexcept { return play_start_ != nullptr && !play_start_->view; }
    void start_step_detail(std::string detail);  // its log line's end
    [[nodiscard]] std::string play_note() const;  // the start in words, a while after a refused one why; empty else
    // What a step of the play-mode clock waits for, its start or the ground under a source, in words; empty when it runs now.
    [[nodiscard]] std::string step_waits_for();
    // A start whose ground does not come: the views offer Start anyway. `missing` names the chunks, empty: it moves again.
    void play_start_stuck(std::string missing);
    [[nodiscard]] bool play_start_is_stuck() const noexcept;
    [[nodiscard]] bool take_start_anyway() noexcept { return std::exchange(start_anyway_, false); }
    bool start_anyway(std::string& error);  // play.start_anyway
    void fail_play(std::string why);  // a play that cannot go on ends, the views say why
    void note_play_pressed();  // the moment the start: lines measure from (manual 14, "Timed steps")
    [[nodiscard]] std::int64_t play_pressed_ns() const noexcept { return play_pressed_ns_; }
    [[nodiscard]] std::uint64_t plays() const noexcept { return plays_; }  // play modes this session started
    // Play's collider meshes are read on a background job ("play-colliders"); play's code and clock wait for them.
    [[nodiscard]] bool colliders_loading() const;
    // In an editor with windows its sound documents and clips too ("play-sounds").
    [[nodiscard]] bool sounds_loading() const;
    // And its runtime starts and its game's assemblies are read and compiled ("play-code").
    [[nodiscard]] bool code_preparing() const;
    [[nodiscard]] bool texts_loading() const;  // the project's terms and fonts are read for the play
    // The scripting services answer from this project's database while nothing plays; in a window a job reads its terms and fonts.
    void bind_script_assets();
    [[nodiscard]] bool view_texts_loading() const { return background_running(view_texts_); }
    [[nodiscard]] std::uint64_t texts_revision() const noexcept { return texts_revision_; }  // rises when terms and fonts came
    // play-first when this play mode's compile ran (without a compile: the project's first), else play-again (manual 14, "Timed steps")
    [[nodiscard]] bool play_first() const noexcept { return play_first_; }
    [[nodiscard]] const std::vector<std::string>& play_discarded() const noexcept JAGE_LIFETIMEBOUND { return play_discarded_; }  // edits made during play, discarded on stop
    [[nodiscard]] std::size_t play_steps(bool redo) const noexcept { return redo ? play_redo_.size() : play_undo_.size(); }
    void note_play_edit(std::string_view what) { play_discarded_.emplace_back(what); }
    // A value an edit of this Play gave: its object (none: the scene itself), component (none: the object's name) and field (none: a component Play added).
    struct PlayValue {
        scene::LocalId id;
        std::string type, field;
        [[nodiscard]] bool operator<(const PlayValue& o) const noexcept { return std::tie(id, type, field) < std::tie(o.id, o.type, o.field); }
    };
    struct PlayChange {
        core::json::Value value;
        std::string side;  // who marked it
        bool keep = false;
    };
    using PlayChanges = std::map<PlayValue, PlayChange>;
    using PlayTouched = std::map<PlayValue, std::optional<PlayChange>>;  // the values an edit gave, as they were before it
    [[nodiscard]] const PlayChanges& play_changes() const noexcept JAGE_LIFETIMEBOUND { return play_changes_; }  // other than the scene has them
    struct PlayMarks { std::size_t changed = 0, kept = 0; std::string value; };  // value: the text of the only one
    [[nodiscard]] PlayMarks play_marks(scene::LocalId id, std::string_view type, std::string_view field = {}) const;
    [[nodiscard]] std::size_t play_kept() const noexcept;  // how many values Stop would keep
    struct PlayKeep { std::size_t values = 0; std::vector<std::string> refused; };
    // Marks changed values to be kept at Stop, or takes the marks back; without a field all of the component, without a type all of the object.
    PlayKeep keep_play_values(scene::LocalId id, const std::optional<std::string>& type, std::string_view field, bool keep);
    [[nodiscard]] std::string play_keep_refusal(scene::LocalId id);  // why nothing of this object can be kept; empty when the scene has it
    struct KeptValues { std::size_t values = 0; std::vector<std::string> lost; std::string said; };
    [[nodiscard]] const KeptValues& kept_values() const noexcept JAGE_LIFETIMEBOUND { return kept_values_; }  // what the last Stop wrote into the scene
    [[nodiscard]] const scene::Document* inspected_document() noexcept JAGE_LIFETIMEBOUND;
    void refresh_play_transform(scene::LocalId id);
    // The running row of one component into the play document; kept as is when the component refers to entities.
    void refresh_play_component(scene::LocalId id, std::string_view name);
    [[nodiscard]] scene::Document* play_document() noexcept JAGE_LIFETIMEBOUND { return play_doc_.get(); }
    // The persistent scenes in the play's world, expanded, without the open one.
    [[nodiscard]] const std::vector<std::shared_ptr<scene::Document>>& play_persistent() const noexcept JAGE_LIFETIMEBOUND { return play_persistent_; }
    // The open streamed world this play runs; empty: another scene, which streams what the project's streaming.client.world names.
    [[nodiscard]] const std::string& play_streamed() const noexcept JAGE_LIFETIMEBOUND { return play_streamed_; }
    // What a view's automatic exposure was metered at last while editing the scene the views show, kept with the preferences (manual 14, "Viewport exposure").
    enum class ExposedView : std::uint8_t { Scene, Game };
    [[nodiscard]] renderer::MeteredExposure known_exposure(ExposedView view) const;
    void note_exposure(ExposedView view, const renderer::MeteredExposure& metered);
    // scripting
    // `file` at `line` with the project in the code editor `ide`, detached; `dry_run` only fills `launched` (manual 14, "Code editors")
    [[nodiscard]] bool open_in_ide(std::string_view file, int line, std::string& error, IdeLaunch* launched = nullptr, bool dry_run = false,
                                   bool project_written = false, int column = 0);
    std::string ide = "auto";  // one of kIdeChoices, or kOwnEditor: the program of ide_search.own
    bool cpp_scripts = engine_compiles_cpp();  // whether New Script offers C++
    // The file a message names, as it lies on this machine: a C# stack names /_/<project>/<file>, never a machine's path; empty when there is none.
    [[nodiscard]] std::string source_path(std::string_view named) const;
    IdeSearch ide_search = IdeSearch::of_this_machine();
    // Views of the play world hear: it exists, its code loads next (hold_play_start: asked again in the next tick), a tick is about to step it (a
    // hook may stop the play), the tick's frame of it runs next, it goes, the project's documents go, a project and its preferences opened (manual 14, "Game view"); a view removes its hook before it is destroyed.
    enum class ViewEvent : std::uint8_t { PlayPressed /* nothing of the play exists yet */, PlayStarted, PlayCode, PlayStep, PlayFrame, PlayStopping, ProjectClosing, ProjectOpened };
    // The editor app's: ends its open device frame, so a view that draws in a frame of its own never begins one inside it.
    std::function<void()> close_device_frame;
    [[nodiscard]] std::uint64_t add_view_hook(std::function<void(ViewEvent)> hook);
    void remove_view_hook(std::uint64_t id);
    // observers
    std::function<void(std::string_view event, const core::json::Value& detail)> on_event;
    [[nodiscard]] std::uint64_t commands_revision() const noexcept { return commands_revision_; }
    void commands_changed() { ++commands_revision_; touch("commands"); }
    [[nodiscard]] std::uint64_t version() const noexcept { return version_; }
    [[nodiscard]] std::uint64_t version_beyond_values() const noexcept { return beyond_values_; }  // the last one no touch_values made
    // The next play starts there (play.from_view); a play takes it, a refused one drops it.
    void play_from(const std::optional<PlayStart>& from) { play_from_ = from; }
    void play_not_started(const std::string& why);  // a pressed Play whose start failed: the views say why, the next press starts anew
    // What the game asks of its graphics settings, whichever host of its Game view draws and before one does (manual 22, "Graphics settings API").
    [[nodiscard]] renderer::QualitySettings& game_quality() JAGE_LIFETIMEBOUND;
    void open_game_quality(std::string_view profile, std::string_view tier);  // a play starts on the project's values
    bool game_hosted = false;  // a Game view's host draws with game_quality()
    // A view's answer to PlayStep: the first step is not due. While the view holds the clock the play's frames go on.
    void hold_play_start() noexcept { play_start_held_ = true; }
    bool hold_view_start() noexcept { return view_start_held_ = !play_waits_; }  // the shown client's world comes in while the clock runs; false before the first step
    // project.json settings.sprites changed (sorting_layers.*): views apply it to their renderers
    [[nodiscard]] std::uint64_t sprite_settings_revision() const noexcept { return sprite_settings_revision_; }
    void sprite_settings_changed() { ++sprite_settings_revision_; touch("sprites"); }
    // Moves with every change of project.json's renderer and quality settings: the Scene view and the Game View compare against it
    [[nodiscard]] std::uint64_t renderer_features_revision() const noexcept { return renderer_features_revision_; }
    void renderer_features_changed() { ++renderer_features_revision_; touch("renderer"); }
    // shader-globals.json (shader_globals.*, manual 21): read when the project opens, when a command writes it and when it changes on disk
    [[nodiscard]] const renderer::ShaderGlobals& shader_globals() const noexcept JAGE_LIFETIMEBOUND { return shader_globals_; }
    [[nodiscard]] std::uint64_t shader_globals_revision() const noexcept { return shader_globals_revision_; }
    void set_shader_globals(renderer::ShaderGlobals values);  // the values in force; writes no file
    void retry_shader_globals();  // looks again for the textures the Game view missed
    // live prefab tracking: open prefab documents take precedence over disk so edits reach every instance at once
    [[nodiscard]] std::uint64_t component_types() const noexcept { return component_types_; }  // moves when a type came or changed, events aside
    [[nodiscard]] std::uint64_t prefab_revision() const noexcept { return prefab_revision_; }
    [[nodiscard]] std::uint64_t prefab_global_revision() const noexcept { return prefab_global_revision_; }
    [[nodiscard]] const std::map<std::string, std::uint64_t, std::less<>>& prefab_path_revisions() const noexcept JAGE_LIFETIMEBOUND { return prefab_path_revisions_; }
    void touch_prefabs(std::string_view prefab_path = {}) {
        ++prefab_revision_;
        if (prefab_path.empty()) prefab_global_revision_ = prefab_revision_;
        else prefab_path_revisions_[std::string(prefab_path)] = prefab_revision_;
        touch("prefab");
    }
    [[nodiscard]] scene::PrefabLoader prefab_loader(scene::PrefabCache& cache) const;
    // The prefabs a window's edits and views expand, held so none of them reads a file there (manual 14, "Prefabs in memory"); on the window's thread alone.
    [[nodiscard]] scene::PrefabCache& held_prefabs();
    void hold_prefab(std::string_view path, std::unique_ptr<scene::Document> doc);  // as its files have it; nothing without a window
    // Files of closed prefabs may have changed: a job reads the held ones again, then the instances of what differs follow, with `follow` all.
    void check_prefab_files(bool follow = false);
    void read_prefabs_ahead(const std::vector<std::string>& paths);  // on a job, those not held
    void push_prefab_return(SelectionMark mark) { prefab_returns_.push_back(std::move(mark)); }
    [[nodiscard]] const SelectionMark* prefab_return_top() const noexcept JAGE_LIFETIMEBOUND { return prefab_returns_.empty() ? nullptr : &prefab_returns_.back(); }
    bool pop_prefab_return(SelectionMark& out) { if (prefab_returns_.empty()) return false; out = std::move(prefab_returns_.back()); prefab_returns_.pop_back(); return true; }
    void clear_prefab_returns() noexcept { prefab_returns_.clear(); }
    void touch(std::string_view event = "change");
    void touch_values();  // an edit that only gave entities other values: panels that show none stay as they are
    void build_panels() noexcept { beyond_values_ = ++version_; }  // each is brought up to date in the next frame, and no client hears of a change
    // The state a command keeps under its own key; empty until the command sets it.
    [[nodiscard]] const CommandState* find_command_state(std::string_view key) const noexcept JAGE_LIFETIMEBOUND {
        const auto it = command_states_.find(key);
        return it == command_states_.end() ? nullptr : it->second.get();
    }
    [[nodiscard]] std::unique_ptr<CommandState>& command_state(std::string_view key) JAGE_LIFETIMEBOUND { return command_states_[std::string(key)]; }

private:
    std::uint32_t vs_pid_ = 0;  // the Visual Studio open_in_ide started with the project
    // The person's own programs open_in_ide started: one that ends at once with an error gives its file to Automatic.
    struct StartedEditor {
        StartWatch watch;
        std::string program, file;  // empty where the call that opened it has heard its start
        int line = 0, column = 0;
        std::int64_t look_ns = 0;
        CallerMarks caller = {};  // of the call that opened the file
    };
    std::vector<StartedEditor> started_editors_;
    [[nodiscard]] bool open_with(std::string with, std::string_view file, int line, int column, std::string& error, IdeLaunch* launched, bool dry_run, bool project_written);
    std::string own_editor_failed(const std::string& program, const std::string& file, const std::string& why, bool dry_run);  // the console's line, with the way to the setting
    void step_started_editors();
    void open_automatic(const std::string& file, int line, int column);  // after a program of the person's own ended at its start
    friend class SelectionStep;
    friend class SeatScope;
    friend class WindowScope;
    friend class InspectorScope;
    void enter_seat(Seat& seat, bool back = false);  // back: the client's same call goes on
    void leave_seat();
    Seat* seat_ = nullptr;
    Seat window_;            // the window's side while a client is in the session
    std::string side_;       // seat_'s name: what a new undo step keeps
    void activate(std::string_view name);  // the active scene changes: its camera comes with it, the selection goes
    void load_scene_into(OpenDocument& d);
    [[nodiscard]] bool journal_file(std::string name, std::string& path, std::string& error);
    void raise_end();
    scene::Result apply_play_edit(const scene::Command& command, PlayTouched* touched = nullptr);
    void route_origin_edit(const scene::Command& command);  // play-mode edits of WorldOrigin through the floating origin
    scene::LocalId note_world_edit(OpenDocument& d, std::size_t steps_before, bool merge, const scene::Command& command, scene::LocalId created);
    void end_world_redo(const OpenDocument& edited);  // an edit: the world's undone steps leave its list and the other documents' stacks
    scene::Result step_world(bool redo);
    struct OpenEdit { std::function<void()> finish; bool world = false; std::uint64_t step = 0; std::size_t made = 0; std::string document, side; EditMark before; };
    void clean_again(const EditMark& mark, std::string_view document);  // after steps were taken back: a document is as saved as it was
    std::unique_ptr<OpenEdit> open_edit_;
    [[nodiscard]] static std::map<scene::LocalId, TakenObject> taken_by(const scene::Document& doc, const scene::Command& command, const scene::PrefabLoader& load);  // empty for a command that destroys nothing
    std::set<std::uint64_t> empty_names_of(OpenDocument& d, std::map<scene::LocalId, TakenObject>& taken);  // on the step just applied; `taken` keeps what is gone, the answer its stable ids
    void empty_names_elsewhere(const std::string& edited, std::set<std::uint64_t>& gone);  // takes out of `gone` what a closed document still holds
    void say_emptied(const std::map<scene::LocalId, TakenObject>& taken);
    std::vector<EmptiedName> emptied_;
    UnreachedNames unreached_;
    std::optional<std::set<std::uint64_t>> renamed_;
    std::unique_ptr<WorldEditing> world_editing_;
    std::vector<TerrainTileEdit> terrain_edits_;
    bool files_step_ = false;  // the step just applied, undone or redone changed files alone
    int beside_ = 0;
    struct DeferredStep { std::function<bool(Session&, bool closing)> run; CallerMarks caller; };
    std::vector<DeferredStep> steps_;
    std::uint64_t steps_round_ = 0;  // counts run_steps
    void run_steps(bool closing);
    struct AssetScanning;
    void begin_asset_scan();
    void walk_for_scan();
    void step_asset_scan();
    void end_asset_scan(std::string error, bool closing = false);
    std::shared_ptr<AssetScanning> asset_scan_;
    struct AskedScan { std::function<void(Session&, const AssetScan&)> then; CallerMarks caller; bool failed = false; };
    std::vector<AskedScan> scans_asked_;  // the next scan answers them
    struct AssetWalk;
    std::shared_ptr<AssetWalk> asset_walk_;
    void take_asset_pass(std::uint64_t folders, std::size_t polled, bool turns = false);
    void take_asset_turn(std::uint64_t folders, std::size_t raised);
    void step_asset_pass();
    void look_at_written_sets();
    struct SetLook;
    std::shared_ptr<SetLook> set_look_;
    std::vector<std::string> written_sets_;  // files of texture sets that are whole: the next walk takes them alone
    std::int64_t set_looked_ns_ = 0;
    void take_open_turn();
    std::int64_t asset_turn_ns_ = 0;      // the last turn's time
    bool tools_unsaid_ = false;           // say_missing_tools() waits until every file is listed
    std::int64_t index_retry_ns_ = 0;     // no write of the asset index before it
    std::int64_t index_pause_ns_ = 0;     // since the last write that failed, 0: the last one went well
    bool asset_turns_raised_ = false;     // the panels have not heard of it: by the turns of a pass that is still open, or by a reader
    std::uint64_t assets_revision_ = 0;
    std::uint64_t assets_written_ = ~std::uint64_t{0};
    bool assets_unwritten_ = false;  // the last write of the manifest and the index failed
    std::uint64_t volumes_revision_ = 0;
    std::uint64_t annotations_revision_ = 0;
    std::uint64_t sprite_settings_revision_ = 0;
    std::uint64_t renderer_features_revision_ = 0;
    renderer::ShaderGlobals shader_globals_;
    std::uint64_t shader_globals_revision_ = 0;
    std::uint64_t prefab_revision_ = 0;
    std::uint64_t prefab_global_revision_ = 0;
    std::map<std::string, std::uint64_t, std::less<>> prefab_path_revisions_;
    std::vector<SelectionMark> prefab_returns_;
    std::vector<std::uint64_t> asset_changes_;  // take_asset_changes's, unsorted
    bool asset_changes_overflowed_ = false;      // more changed than the list holds: the next take answers a lone 0
    std::uint64_t asset_change_serial_ = 0;
    bool asset_poll_requested_ = false;
    std::uint64_t particle_asset_change_serial_ = 0;
    std::map<std::uint64_t, std::string> effects_changed_;  // particle assets a window has yet to read again, id and path
    void open_world_here(const std::string& world);
    struct WorldCheck;
    struct SceneRead;
    void drop_unused_reads();  // one nobody opened within two seconds: its file may change
    std::map<std::string, std::shared_ptr<SceneRead>, std::less<>> scene_reads_;
    [[nodiscard]] std::shared_ptr<SceneRead> take_scene_read(std::string_view name);
    std::shared_ptr<WorldCheck> world_check_;       // the background check of the world that opens, its stop and its answer
    std::shared_ptr<WorldCheck> checked_world_;     // its answer, until the world's open takes it
    static constexpr std::string_view kWorldCheckJob = "world-check";
    static constexpr std::string_view kSchemasJob = "script-types";
    void end_cancelled_world();  // a Cancel of the open's progress row, or an open that failed after its start
    [[nodiscard]] bool start_world_check(std::shared_ptr<WorldCheck> check, std::string& error);
    [[nodiscard]] std::shared_ptr<WorldCheck> end_world_checks();
    void restart_world_check(const std::shared_ptr<WorldCheck>& ended);
    void stop_world_check();  // the check ends before its next directory or chunk, its answer dropped
    CallerMarks opened_by_;
    std::string waiting_world_;  // opens once the process that packs it is done
    CallerMarks waiting_world_caller_;
    void wait_for_world(const std::string& world);
    std::string refused_world_;  // did not validate when it was last opened: tried again when the script types change
    CallerMarks refused_world_caller_;
    std::map<std::uint64_t, std::uint64_t> seen_types_;  // the revision of every type but the events, as look_at_types last found it
    std::uint64_t types_seen_ = 0;
    std::size_t types_counted_ = 0;
    std::uint64_t component_types_ = 0;
    void look_at_types();
    void script_types_ended();  // their load beside the frame: what waited for it goes on
    void drop_waiting_types();
    void forget_edit_schemas();
    std::optional<Camera> world_camera_;  // the preferences' camera in the world that opens again, until it is open
    float waited_ = 0;
    [[nodiscard]] std::string shown_scene() const;  // the document or the streamed world the views show
    std::map<std::string, std::array<renderer::MeteredExposure, 2>> known_exposures_;  // by that name, then by ExposedView
    std::string stored_world_;  // the preferences' streamed world, kept by a session that does not reopen it
    bool join_merges_ = false;  // the last world step ended in a re-home: merging edits of the same fields continue it
    struct DeferredRehome { std::string document, side; scene::Command command; std::uint64_t step_id = 0; bool pointer_gesture = false; scene::Command raw; };  // raw: the edit as asked for
    const scene::Command* raw_edit_ = nullptr;  // the edit Session::apply was asked for, while it notes the one it made of it
    [[nodiscard]] scene::Command on_earth(OpenDocument& d, const scene::Command& command, bool merge, std::span<const scene::LocalId> kept = {});
    void renew_earth_prefabs();
    void step_held_prefabs();
    void step_changed_effects();
    void step_derived_use();
    [[nodiscard]] std::string_view use_kind() const noexcept;
    std::shared_ptr<HeldPrefabs> held_;
    std::unique_ptr<scene::PrefabCache> earth_prefabs_;  // without a window: prefab documents read for on_earth, until a prefab or the project changes
    std::uint64_t earth_prefabs_at_ = 0, earth_project_ = 0;
    std::optional<streaming::EarthFrame> earth_frame_;  // the level frame of the drag that goes on
    std::string earth_frame_of_, earth_frame_side_;
    struct RecoveredRehome { std::string document; std::vector<scene::LocalId> roots; };
    bool defer_world_rehome_ = false;
    bool pointer_drag_active_ = false;
    bool stroke_held_ = false;
    std::map<std::string, DeferredRehome> deferred_rehomes_;
    std::map<std::uint64_t, DeferredRehome> redo_rehomes_;
    std::vector<std::weak_ptr<std::string>> seats_away_;  // each living client's Seat::away, the document it stands in while away
    std::vector<RecoveredRehome> recovered_rehomes_;
    void flush_one_rehome(DeferredRehome dr, bool follow_selection);
    void flush_non_pointer_world_rehomes();
    scene::Command last_edit_, join_fields_;
    std::string join_side_;
    std::uint32_t project_hz_ = sim::kDefaultBaseHz;  // the project's own rate at its last load; sim.configure named another where sim_base_hz differs
    bool counted_play_ = false;                       // this session plays: the settings of the process stay its project's
    void count_play(bool plays);
    std::unique_ptr<platform::OpenFolder> open_folder_;  // the open project's; before what follows, so a session without frames that ends waits last for its jobs
    std::unique_ptr<scene::Project> project_;
    std::unique_ptr<assets::Database> assets_;
    std::unique_ptr<LanguageServer> lsp_;
    // the placed copies of models whose import rebased their roots, in every open document, as one undoable edit each; one look for all of them
    struct OpenRebases;
    bool step_open_rebases(std::int64_t until);  // false: its time is over
    void rebase_open_document(OpenDocument& d, assets::AssetId model, std::span<const scene::LocalId> roots);
    std::vector<assets::AssetId> rebases_asked_;
    std::shared_ptr<OpenRebases> open_rebases_;
    std::vector<std::unique_ptr<OpenDocument>> documents_;
    std::vector<std::unique_ptr<UnsavedWork>> unsaved_work_;
    enum class Asked : std::uint8_t { Nothing, Refused, Answered };
    void end_marked_play(UnsavedScope scope, std::string_view scene);
    [[nodiscard]] Asked ask_unsaved_in(UnsavedScope scope, std::string_view scene, Closing& closing, std::string& error);
    [[nodiscard]] std::optional<SaveRequest> closing_save(UnsavedScope scope, std::string_view scene, bool overwrite);
    std::vector<std::string> open_strokes(UnsavedScope scope, std::string_view scene, double wait_seconds = 0);
    [[nodiscard]] bool strokes_ended(UnsavedScope scope, std::string_view scene, std::string& error);
    void keep_beside(UnsavedScope scope, const std::string& scene, Closing closing, Settled then);
    [[nodiscard]] bool save_work(std::string_view scope, std::string& error, bool overwrite = false);
    [[nodiscard]] std::optional<std::string> work_scope(UnsavedScope scope, std::string_view scene);
    [[nodiscard]] KeptAnswer restore_files(KeptOpening& o, std::string& error);
    void leave_recovery();  // the project closes: what is unsaved keeps its copy for the next session
    [[nodiscard]] bool take_copy(RecoveryCopy& copy, bool own, std::string& error);
    [[nodiscard]] bool end_copy(const RecoveryCopy& copy, std::string& error);
    void write_copy_beside();
    void tell_copy(bool ok, const std::string& error);
    void after_save();  // nothing unsaved is left: the autosave copies go
    [[nodiscard]] bool take_group(DocumentSave& save, const std::string& name, const std::vector<OpenDocument*>& docs, bool copy, std::string& error);
    void take_save(const SaveRequest& request, DocumentSave& save, bool copy);
    [[nodiscard]] bool take_world(DocumentSave& save, bool copy, std::string& error);
    void end_group(DocumentSave& save, std::size_t group, std::vector<std::string>& saved);
    [[nodiscard]] std::string preferences_text();
    [[nodiscard]] std::string refused_name(const SaveRequest& request) const;
    void put_back(DocumentSave& save);  // it wrote nothing: what it took goes back to the documents
    [[nodiscard]] SaveResult end_save(const SaveRequest& request, DocumentSave& save, std::optional<SaveRequest>& rest);
    using DocumentFiles = std::vector<std::pair<std::string, scene::FileHashes>>;
    [[nodiscard]] DocumentFiles document_files() const;  // of the open documents, as they are on the disk
    void take_settled(const DocumentFiles& before, const std::vector<FileTransaction::Recovered>& recovered);
    struct SaveAgain { std::size_t tries; std::vector<std::string> saved; bool settled; };  // tries: over own writes during it; settled: an earlier step left open was taken back for it
    void write_beside(SaveRequest request, SaveDone done, SaveAgain again = {});
    void take_back_beside(SaveRequest request, SaveDone done, SaveAgain again);  // that step, then the save
    [[nodiscard]] bool restoring() const noexcept;  // a save has an earlier step taken back: files are read before it or after it
    void finish_restoring();
    void note_write_during_save(std::string_view document, const std::string& file, std::uint64_t before, std::uint64_t after);
    std::shared_ptr<DocumentSave> saving_;  // the save whose files are written beside the frame
    struct NextSave { SaveRequest request; SaveDone done; CallerMarks caller; std::int64_t since = 0; bool watched = false; };  // since, watched: it waits for a stroke, and a step looks each frame
    std::vector<NextSave> next_saves_;  // asked for while files change or a stroke of the Scene view goes into what they write
    void start_next_save();
    [[nodiscard]] bool save_ahead() const;  // one that writes documents runs or waits its turn; what only waits for such a one does not count
    std::string* failed_saves_ = nullptr;  // finish_save() hears of them here
    std::uint64_t saves_failed_ = 0;       // those beside the frame, for a command that waits for them
    std::string last_failed_save_;
    void note_failed_save(const std::string& error);
    bool quiet_save_ = false;
    bool copies_late_ = false;  // a save ended while a recovery copy was written: after_save() runs again after it
    std::shared_ptr<RecoveryCopy> copy_written_;  // the one a job writes now
    void write_due_copy();
    void finish_copy();    // waits for the copy a window writes
    void forget_copies();
    [[nodiscard]] bool may_replace(OpenDocument& d, const scene::FileHashes& now, const std::string& note, bool overwrite, std::string& error);
    [[nodiscard]] scene::FileHashes disk_files(std::string_view name, std::map<std::string, SeenFile>* seen, scene::FileHashes* others = nullptr) const;
    [[nodiscard]] VersionToKeep version_of(const OpenDocument& d, const std::function<std::shared_ptr<const scene::Document>(const OpenDocument&)>& copy_of) const;
    [[nodiscard]] KeptStore kept_store() const;  // of the open project
    [[nodiscard]] bool kept_entry(std::string_view name, std::string_view what, std::string& folder, std::string& error);
    // `known`: the files the new version was made on; `unsaved`: it differs from those there now, which are `disk` when they read. The caller has kept what it replaces.
    void replace_document(std::string_view name, std::unique_ptr<scene::Document> doc, scene::FileHashes known, bool unsaved, const scene::Document* disk);
    struct Reread { std::string name; std::unique_ptr<scene::Document> doc; scene::FileHashes known; std::vector<std::string> moves, lost; std::map<scene::LocalId, scene::LocalId> fresh; };  // `moves`: objects whose unsaved move it keeps; `fresh`: their ids that were taken
    [[nodiscard]] bool read_again(std::string_view name, DiskWork& disk, Reread& out, std::string& error) const;
    [[nodiscard]] bool steps_settled(DiskWork& disk);  // a step an earlier editor left open is taken back before anything is read; false until a look looked for one
    [[nodiscard]] KeptAnswer reload(Reload& r, DiskWork& disk, std::string& error);
    void reload_asked(std::vector<std::string> names);
    // The open version of `name` is in an entry, or in its files: Look while a job writes it.
    [[nodiscard]] KeptAnswer keep_replaced(DiskWork& disk, std::int64_t step, std::string_view name, std::string_view what, const scene::Document* by, std::string& error);
    void ask_for_recovery(const std::vector<FoundWork>& found, bool quiet);
    void take_disk_check(const std::shared_ptr<DiskCheck>& check);
    void end_disk_check(DiskCheck& check);
    void check_disk_again(bool again);
    using Stables = std::unordered_set<std::uint64_t>;
    // The objects a version of a world's document had deleted: of the files `base` it was made on, and of `by`, the version that took its place.
    [[nodiscard]] std::vector<OpenNeighbour> open_world_of(std::string_view name, const std::function<std::shared_ptr<const scene::Document>(const OpenDocument&)>& held) const;  // the open documents of its streamed world, itself too; empty for any other
    struct Version;  // unsaved_work.cpp
    using Versions = std::vector<std::unique_ptr<Version>>;
    struct Unfit { std::size_t which = 0; std::string object; std::vector<std::string> with; };  // the version that cannot open, and the object that hangs together with those documents
    // Fits versions that open together to what the project holds now, and replaces nothing. Refused without an object: `error` says why.
    [[nodiscard]] KeptAnswer fit_versions(Versions& set, WorldLook& l, Unfit& unfit, std::string& error);
    [[nodiscard]] VersionToKeep copy_to_keep(DiskWork& disk, const std::string& name, const std::shared_ptr<const scene::Document>& doc, const scene::FileHashes& base, const std::vector<std::string>& moved_with) const;
    [[nodiscard]] KeptAnswer end_recovery(Recovery& r, std::string& error);
    [[nodiscard]] KeptAnswer open_versions(Versions& set, WorldLook& l, std::string& error);
    std::int64_t next_step();
    std::int64_t kept_step_ = 0;  // the documents one step replaced are kept with its number
    std::uint64_t copied_edits_ = 0;  // edits_ of the newest recovery copy that stands
    void drop_copies(const std::string& folder, bool after_own);  // of another session, beside the frame; after_own: once this one's own copy stands
    [[nodiscard]] bool keep_moves(std::vector<Reread>& set, DiskWork& disk, std::vector<std::string>& tied, std::string& error) const;
    int unattended_ = 0;
    int at_once_ = 0;
    bool quiet_open_ = false;  // an agent opened the project: its finds are a warning, not a question
    float since_due_ = 0;
    std::string copy_error_;
    std::string recovery_note_;
    std::unique_ptr<SessionRecovery, SessionRecoveryDelete> recovery_;
    std::string next_recovery_;  // the name of the folder that the next first copy makes
    std::uint64_t saved_edits_ = 0;
    std::string active_;
    std::vector<scene::LocalId> selection_;
    std::uint64_t selected_terrain_ = 0;  // the opening of the world whose ground is selected
    scene::LocalId primary_;
    std::shared_ptr<const InspectorSubject> inspector_lock_;
    const InspectorScope* inspector_scope_ = nullptr;
    std::vector<ConsoleEntry> console_;
    struct Pending { core::Severity severity; std::string subsystem, message; bool file_only = false, engine_line = false; };
    std::uint64_t main_thread_ = 0;            // the thread that owns the console; other threads queue
    std::mutex pending_mutex_;
    std::vector<Pending> pending_;            // messages from other threads (job workers, managed threads), drained in tick
    std::atomic<std::uint32_t> gpu_holds_{0}, gpu_faults_{0};  // rhi errors since the last tick's line: the GPU's own recovery, any other failed buffer
    std::uint64_t gpu_hold_revision_ = 0;
    std::int64_t ticked_ns_ = 0;
    std::uint64_t console_sequence_ = 0, console_revision_ = 0, unread_error_ = 0, covered_error_ = 0, said_ = 0, said_revision_ = 0;
    std::map<std::string, std::uint64_t> client_rows_;  // the console row of each kind of line of the attached clients
    bool pictures_due_ = false;                          // pictures wait for what their views lack (take_due_pictures)
    bool client_rows_moved_ = false;                     // counts the Console does not show yet
    double client_rows_age_ = 0, agent_quiet_ = kAgentSeconds;  // seconds since it showed them, since a client's last tool call
    void count_client_line(std::string line);
    void append_console(ConsoleEntry e);
    platform::AppendFile console_log_;
    bool console_log_write_failed_ = false;
    std::string console_log_path_, console_log_resolved_;
    void mirror(core::Severity s, std::string_view subsystem, std::string_view message);
    bool sink_installed_ = false;
    std::string last_late_warning_;
    struct Recording {
        std::unique_ptr<platform::AppendFile> file;
        std::string path, resolved;
    };
    Recording recording_;
    std::vector<Recording> paused_logs_;
    void close_project_logs(const scene::Project& project);
    std::vector<std::string> held_log_lines_;   // recorded while a CommandLogHold lives
    std::vector<std::size_t> log_holds_;        // each live hold's start in held_log_lines_
    friend class CommandLogHold;
    [[nodiscard]] scene::Result step(bool redo);
    struct ProjectSteps;
    std::shared_ptr<ProjectSteps> project_steps_;
    void drop_old_steps();
    int run_depth_ = 0;  // commands within commands: a limit waits for the outermost
    void forget_project_steps();
    bool project_turning_ = false;  // a step of the project's turns: what its documents do meanwhile is no new edit
    [[nodiscard]] scene::UndoStack* project_stack(bool redo);  // the project's steps when the next undo or redo is one of them, else null
    [[nodiscard]] scene::UndoStack& project_stack();
    [[nodiscard]] bool begin_files_step(bool redo, scene::Result& r);  // an undo or redo whose files go ahead, or one that has to wait for files
    void end_files_step(bool redo, const std::shared_ptr<scene::UndoEffect>& effect, const std::string& in);
    void restore_files_step(bool redo, std::shared_ptr<FileTransaction> files);
    void finish_files_step();  // waits for the files of an undo or redo: its scene is not closed or read again before; a step that yields is stopped
    void stop_yielding_files();  // and what waits for it ends with the reason
    [[nodiscard]] std::unique_ptr<FileRun> begin_files(FilePlan plan, FileResult& files, bool with_command, scene::Result& r, bool settle);
    enum class FileJob { Start, Settled, Restore };
    [[nodiscard]] bool run_files_job(std::shared_ptr<FileRun> run, bool turning, std::string title, std::function<void(Session&, FileRun&)> then, std::string& error, bool client, bool small, FileJob job);
    bool files_went_ahead_ = false;  // the step that turns now had its files changed by a run, which looked for a step left open
    [[nodiscard]] scene::Result end_files(FileRun& run, FileResult& files, std::string_view scene, const FilesCommand& make, std::size_t weight);
    std::string files_title_;      // files_running()
    mutable bool files_refused_ = false;  // files_refusal() said no to the running command
    bool settling_ = false;        // settle_open_steps()
    std::string open_step_why_;    // what kept its last step open
    std::set<std::string, std::less<>> told_open_;  // steps that stay open and were named once
    bool closing_files_ = false;   // the project closes: a search that still runs leads to no step
    bool files_client_ = false;  // the running step is a client's
    bool files_small_ = false;   // it is over within a few frames as a rule: the status bar does not flash
    bool files_turning_ = false;   // it is an undo or redo, or a long edit: the documents have to stay as they are
    std::weak_ptr<core::Work> files_yield_;  // the running step, when a scene that closes ends it
    bool files_on_job_ = false;    // its files change on a job, which reads this: written only while none runs
    bool taking_back_ = false;     // take_back undoes a drag: that waits for no files
    [[nodiscard]] bool made_since(const EditMark& mark, const OpenDocument& d, std::size_t from_top) const;
    void mark_newest(EditMark& mark);  // an edit was folded into the newest step: it counts as made since the mark
    std::uint64_t commands_revision_ = 0;
    std::uint64_t edits_ = 0, version_ = 1, beyond_values_ = 1, camera_revision_ = 0, camera_flights_ = 0, project_revision_ = 0;
    bool first_open_ = false;
    float since_edit_ = 0;
    bool copy_due_ = false;  // an edit no recovery copy holds yet
    std::unique_ptr<ecs::World> world_;
    std::shared_ptr<scene::Document> play_doc_;
    std::vector<std::shared_ptr<scene::Document>> play_persistent_;
    struct PlayCopy { std::uint64_t opened = 0, revision = 0; std::shared_ptr<const scene::Document> doc; };
    std::map<std::string, PlayCopy, std::less<>> play_copies_;
    // An open document with unsaved changes for a scene the running game loads; null: it reads the files.
    [[nodiscard]] std::shared_ptr<const scene::Document> unsaved_document(std::string_view name);
    std::string play_streamed_;
    std::shared_ptr<player::WorldChunks> play_chunks_;
    void warn_unstreamed();
    SelectionMark play_return_;  // the document and selection a play of the open world left
    std::vector<std::string> play_discarded_;
    // The edits of this Play, taken back in the running world; the scene's own history rests until Stop.
    struct PlayStep {
        scene::Command forward, back;
        std::string side;
        std::uint64_t id = 0;
        std::vector<std::shared_ptr<scene::UndoEffect>> view = {};  // a step of the view alone (hide, lock)
        PlayTouched values = {};
        [[nodiscard]] scene::StepTouch touch() const;
    };
    std::vector<PlayStep> play_undo_, play_redo_;
    void note_play_step(scene::Command forward, scene::Command back, bool merge, PlayTouched values = {});
    // What this Play changed and what of it stays (play_keep.cpp).
    PlayChanges play_changes_;
    KeptValues kept_values_;
    std::uint64_t play_opened_ = 0;      // the opening of the document that plays
    scene::LocalId play_new_;            // the first id an object made in this Play can have
    core::geo::LocalFrame play_frame_{};  // the floating origin's as the play began: the scene's own
    using PlayBefore = std::map<std::pair<scene::LocalId, std::string>, core::json::Value>;
    void begin_play_changes();
    [[nodiscard]] OpenDocument* play_scene();
    [[nodiscard]] PlayBefore play_values_of(const scene::Command& command) const;
    void note_play_changes(const PlayBefore& before, const scene::Command& command, PlayTouched& touched);
    void swap_play_changes(PlayTouched& values);  // a step taken back, or made again
    struct KeptPart { std::string name; std::size_t values = 0; std::vector<scene::Command> commands = {}; std::string error = {}; };
    struct KeptStep { std::string side; std::vector<KeptPart> parts; };
    [[nodiscard]] KeptStep prepare_kept_values();  // while the game's types are registered
    void write_kept_values(KeptStep step);
    std::uint64_t play_turn_ = 0;  // which Play the steps are of
    std::uint64_t play_step_ids_ = 0;
    [[nodiscard]] bool raise_play_step(bool redo, std::string& refusal);
    void changed_beside(OpenDocument& d);
    void end_play_steps() { ++play_turn_; play_discarded_.clear(); play_undo_.clear(); play_redo_.clear(); play_changes_.clear(); }
    [[nodiscard]] scene::Result step_play(bool redo);
    std::unique_ptr<sim::Simulation> sim_;  // after world_: destroyed before the world it steps
    std::unique_ptr<geo::FloatingOrigin> origin_;  // after sim_: destroyed before the clock that runs its systems
    static void origin_shifted(const geo::OriginShift& shift, void* user);
    std::map<scene::LocalId, ecs::Entity> play_entities_;
    std::unique_ptr<sim::Recorder> recorder_;  // after sim_: detaches from the clock it records before the clock goes
    std::unique_ptr<sim::Replay> replay_;      // a playback owns its world and clock
    std::unique_ptr<sim::Replay> replay_next_;       // of the play that starts, dropped with its start
    std::optional<sim::RecordOptions> record_next_;  // of a play whose code is not in yet
    [[nodiscard]] bool attach_replay(std::string& error);
    void begin_playback();
    [[nodiscard]] bool begin_waiting_run();  // false: the playback did not begin and its play ended
    std::unique_ptr<scripting::ScriptHost> scripts_;  // after sim_: its units leave before the clock and world go
    std::unique_ptr<renderer::QualitySettings> game_quality_;
    bool quality_opens_ = false;  // a play started and its code has not asked yet
    bool play_hosted_ = false;    // a Game view had a renderer while this play ran
    void play_started();          // its graphics settings and the views, before the game's code loads
    void quality_opened();
    void quality_closed();
    std::unique_ptr<NetPlay> net_play_;
    std::unique_ptr<NetPlay> net_opening_;  // its worlds come up; a part of the start: it goes with it
    [[nodiscard]] bool step_networked_opening();  // true: it plays from this tick on
    struct PlayFilling;                    // the plain play's world as it comes up
    [[nodiscard]] bool fill_play_world();  // a slice of it, in a window and in an editor that serves clients; true: the play opens now
    [[nodiscard]] bool fetch_play_types(const std::string& compiled);  // once a press, for a world that lacks some; true: it fills anew with them
    bool play_gc_begun_ = false;  // SustainedLowLatency sent for this play session
    sim::FrameResult last_frame_{};
    bool step_once_ = false;
    player::GameFrame game_frame_;  // the played game's, as the player's loop runs it
    bool audio_held_ = false, audio_paused_before_ = false;  // play mode's pause holds the game's sound; the game's own pause it found
    bool stepped_ = false;  // paused after a step: frames present the stepped state (alpha 1)
    std::uint64_t play_frames_ = 0;
    void load_play_code();
    [[nodiscard]] bool play_code_waits() const noexcept { return !play_load_.empty() || !play_modules_.empty(); }
    std::uint64_t play_build_ = 0, plays_ = 0, project_plays_ = 0;
    std::uint64_t play_build_ended_ = 0, play_build_started_ = 0;  // the last compile that ended, and the last whose Play started
    bool play_held_ = false;  // the ready Play had no compile
    bool play_ready_ = false, play_built_ = false, play_first_ = false, play_types_asked_ = false, play_debugger_ = false;
    enum class PlayWrite : std::uint8_t { None, Strokes, Index, World, Copy };
    PlayWrite play_write_ = PlayWrite::None;
    std::int64_t play_strokes_ns_ = 0;  // when a pressed Play began to wait for the scene tools' strokes
    std::uint64_t play_index_ = 0;  // the asset index's revision at the press
    struct PlaySave { bool over = false; std::string error; };
    std::shared_ptr<PlaySave> play_save_;  // the world's save for the pressed Play
    [[nodiscard]] bool play_saves_world() const;
    std::int64_t play_pressed_ns_ = 0;
    std::int64_t trace_begin_ = -1, trace_wait_ = -1, trace_picture_ = -1;
    std::string trace_token_;
    // the assembly the compile wrote for the next play; the one the first tick of play mode loads; why the last Play did not start
    std::string play_code_, play_refusal_;
    std::vector<std::string> play_load_;  // the game's assemblies, loaded in play mode's first tick
    std::vector<std::string> play_modules_;  // its C++ modules, loaded before them
    std::function<void(Session&)> play_enter_;  // their module initialisers, while the last game's code is unloaded
    std::optional<PlayStart> play_from_, play_ground_;  // the next play's start; the running one's until its first step
    bool play_start_held_ = false, play_waits_ = false;  // a view's answer to the last PlayStep; before the first step
    bool view_start_held_ = false;  // the same answer for a world whose clock runs on
    struct PlayStarting {
        explicit PlayStarting(bool of_view);
        bool view = false;  // the ground of another world of a networked play, not the play's own start
        std::string step, detail, missing;
        std::uint64_t done = 0, total = 0;
        std::int64_t began_ns = 0, trace_start = -1;
        std::uint32_t ticks = 0;
        bool cancel_asked = false;  // of the compile, once
        core::Work work;
    };
    std::unique_ptr<PlayStarting> play_start_;
    std::unique_ptr<PlayFilling> play_filling_;
    std::int64_t play_refused_ns_ = 0;
    bool start_anyway_ = false;
    void begin_play_start(std::string_view step, bool client = false);  // client: of a call without a window too
    void drop_play_start();  // without a line: it was cancelled or refused
    void refuse_play(std::string why, core::Severity severity);
    void log_start_step();
    void trace_start_step();
    void say_code_check(const core::json::Value& result);
    bool tick_play_start();  // false: the status bar's Cancel ended it
    std::optional<bool> extension_trust_;
    std::string editor_next_, editor_game_;
    platform::FileInfo editor_game_stamp_;
    std::vector<std::string> script_files_;
    std::int64_t next_script_scan_ = 0;
    bool scripts_changed_ = false, editor_present_ = false, watch_code_ = false, source_present_ = false;
    bool scripts_saved_ = false;
    void watch_scripts();
    void offer_extensions();
    void call_extensions(bool start);
    std::vector<scripting::SchemaUnit> edit_schemas_;
    std::uint64_t schema_build_ = 0;
    bool new_script_ = false;  // written since the last compile for the Inspector began
    std::string schema_error_;
    std::vector<scene::Issue> waiting_issues_;  // components no type is known for while the project's C# still loads or compiles
    bool opening_project_ = false;
    bool first_build_pending_ = false;  // a session without an automatic compile can open a scene before the first build
    void report_issues(std::string_view document, const std::vector<scene::Issue>& issues);
    void report_unknown(std::vector<scene::Issue> issues);
    void settle_issues(bool code_failed = false);
    std::vector<std::string> schemas_next_;  // asked for while another load runs or the last game's code is unloaded
    CallerMarks schemas_next_caller_;
    std::optional<CallerMarks> refresh_next_;
    bool start_waiting_refresh();
    [[nodiscard]] std::vector<std::string> built_assemblies(std::string& editor) const;
    [[nodiscard]] bool schemas_current(const std::vector<std::string>& assemblies, const std::string& editor) const;
    void load_edit_schemas_beside_frame(std::vector<std::string> assemblies, std::string editor = {});
    void schemas_failed(std::string reason, bool of_compile = false);
    bool closing_project_ = false;
    bool play_camera_checked_ = false;  // the screen camera check of this play session ran
    std::map<std::string, std::unique_ptr<CommandState>, std::less<>> command_states_;
    std::vector<std::pair<std::uint64_t, std::function<void(ViewEvent)>>> view_hooks_;
    std::uint64_t next_view_hook_ = 1;
    void view_event(ViewEvent e);
    void play_open_world();
    struct Opening;
    [[nodiscard]] bool files_free(std::string& error);  // no step of another program runs; waits for that where no frame does
    [[nodiscard]] bool read_between_steps(const std::function<void()>& read, std::string& error);  // `read` again when such a step ran meanwhile
    void open_what_waited();
    void run_waiting();
    enum class Waiting : std::uint8_t { All, Plays, PlaysOfIt };  // PlaysOfIt: those of the scene the commands before them open
    void end_waiting(const std::string& why, Waiting which, std::size_t from = 0);  // they go without having run
    [[nodiscard]] CommandResult at_seat_after_read(std::string_view command, const core::json::Value& args, std::string_view name);
    void start_held_world();
    struct Openings;
    [[nodiscard]] Openings& openings();
    [[nodiscard]] std::shared_ptr<Opening> begin_opening(std::string_view folder, std::string& error, const std::function<bool(std::string&)>& before_close, bool beside);
    [[nodiscard]] bool take_opening(Opening& o, std::string& error);
    void drop_opening();
    [[nodiscard]] bool update_then_open(const std::shared_ptr<Opening>& o, bool by_command, std::string& error);
    void close_assets();
    void close_for_opening(Opening* next);
    [[nodiscard]] std::shared_ptr<std::atomic<bool>> note_database_job();
    friend struct StreamedWorld;
    void note_closing_pack(std::shared_ptr<streaming::PendingBakes> pack);
    std::vector<std::shared_ptr<streaming::PendingBakes>> closing_packs_;  // of closed worlds: each still writes what it has baked
    void stop_asset_walks();
    void check_material_migration();
    void stop_material_check();
    struct BackgroundJob;
    std::vector<std::unique_ptr<BackgroundJob>> background_;  // one without a title is not shown as running work
    static constexpr std::string_view kLeftoversJob = "leftover-files";
    std::shared_ptr<std::atomic<bool>> stop_leftovers_;
    void stop_leftovers() noexcept { if (stop_leftovers_ != nullptr) stop_leftovers_->store(true, std::memory_order_release); }
    std::unique_ptr<platform::Operations> operations_;
    struct OperationEnd { std::uint64_t id; OperationEnded ended; CallerMarks caller; };  // `ended` runs for the one who started it
    std::vector<OperationEnd> operation_ends_;
    std::string package_refusal_;
    std::uint64_t packages_revision_ = 0;
    bool package_code_pending_ = false;  // packages changed while the project's C# built: one more build follows
    CallerMarks package_code_caller_;
    CallerMarks play_caller_;  // who pressed Play: it starts and runs its frames for them
    std::optional<std::string> editor_name_;  // the application's own name while it has the played game's
    bool old_saves_asked_ = false;
    void take_game_name();
    void leave_game_name();
    void build_package_code();
    void poll_background(bool wait);
    void end_background(std::size_t at);              // joins that job and runs its finish
    void finish_background(const std::string& key);  // waits for the jobs of that key, those a finish starts too
    static constexpr std::string_view kCollidersJob = "play-colliders";
    static constexpr std::string_view kSoundsJob = "play-sounds";
    void read_play_sounds();
    static constexpr std::string_view kTextsJob = "play-texts";
    void read_play_texts();
    void read_view_texts(std::shared_ptr<scripting::bindings::ProjectTexts> texts);
    void read_texts_beside(std::shared_ptr<scripting::bindings::ProjectTexts> texts, std::string_view job);
    std::string view_texts_ = "view-texts";  // the running or last read of a view's texts
    std::uint64_t texts_revision_ = 0;
    static constexpr std::string_view kCodeJob = "play-code", kCodeLeavesJob = "play-code-leaves";
    void leave_code(std::string_view key, std::string_view title, const std::shared_ptr<scripting::LeavingCode>& code);
    void start_waiting_code();  // what waited for the last game's code to be unloaded
    bool debugger_holds_play();
    void unload_kept_code();    // what a debugger kept loaded goes once it is detached
    [[nodiscard]] std::string play_job(std::string_view job) const { return std::string(job) + "-" + std::to_string(plays_); }  // of this play
    void prepare_play_code(std::vector<std::string> assemblies, bool named);
    void bind_play_colliders(std::uint64_t play, std::string_view document, std::vector<physics::ColliderMesh>& meshes, bool behind);  // finishes the jobs that ended; `wait`: every job
    struct PendingProjectSave;
    [[nodiscard]] bool project_saved(PendingProjectSave& file, std::string& error) const;
    std::shared_ptr<PendingProjectSave> pending_save_;
    struct PendingEditFiles;
    std::shared_ptr<PendingEditFiles> edit_files_;
    std::string edit_files_title_;
    friend class EditStep;
    struct ProjectOnDisk;
    std::shared_ptr<ProjectOnDisk> on_disk_;  // project.json as this session read or wrote it last
    void note_project_on_disk(const scene::Project& project, std::string text);  // the file's text the project was read from or written as
    [[nodiscard]] static std::shared_ptr<ProjectOnDisk> make_project_on_disk(const scene::Project& project, std::string text);
    static void merge_into_project(const std::shared_ptr<ProjectOnDisk>& base, const std::shared_ptr<ProjectOnDisk>& disk, scene::Project& target, const std::vector<std::string>& open_docs);
    void apply_merged_project(const std::shared_ptr<ProjectOnDisk>& base, const std::shared_ptr<ProjectOnDisk>& disk);
    [[nodiscard]] static bool save_project_under_lock(const std::shared_ptr<ProjectOnDisk>& base, scene::Project& target, const FileTransactionHost& host,
                                                      const std::vector<std::string>& open_docs, std::string& written_text, std::string& holder, std::string& error,
                                                      bool keep_disk_copy, std::shared_ptr<ProjectOnDisk>* disk_out = nullptr);
    bool project_dirty_ = false;      // the last save of project.json failed: the change is in memory alone
    bool project_keep_disk_ = false;  // the user approved writing over a conflicting project.json: keep its copy on disk
    std::string project_dirty_holder_, last_project_save_error_;
    std::string project_unsaved_why_;  // why the last save of project.json wrote nothing though no writer held the lock: shown while it stays unsaved
    void stop_project_save(std::string_view reason, bool quiet = false);  // ends a queued save at once: saved if the lock is free, else its Error
};

// Scoped control of deferred streamed-world re-homing during a live drag gesture.
class DeferWorldRehomeScope {
public:
    DeferWorldRehomeScope(Session& session, bool defer) noexcept : session_(session), prev_(session.defer_world_rehome()) { session_.set_defer_world_rehome(defer); }
    ~DeferWorldRehomeScope() { session_.set_defer_world_rehome(prev_); }
    DeferWorldRehomeScope(const DeferWorldRehomeScope&) = delete;
    DeferWorldRehomeScope& operator=(const DeferWorldRehomeScope&) = delete;
private:
    Session& session_;
    bool prev_;
};

// The commands recorded while one lives wait beside the log: drop() takes them back, its end appends the rest.
class CommandLogHold {
public:
    explicit CommandLogHold(Session& session);
    ~CommandLogHold();
    CommandLogHold(const CommandLogHold&) = delete;
    CommandLogHold& operator=(const CommandLogHold&) = delete;
    void drop() noexcept;
private:
    Session& session_;
    std::size_t depth_;
};

// A client stands in the session for one command: its document, selection and camera, then the window's again.
class SeatScope {
public:
    SeatScope(Session& session, Seat* seat) : session_(session), entered_(seat != nullptr && session.seat() == nullptr) { if (entered_) session_.enter_seat(*seat); }
    ~SeatScope() { if (entered_) session_.leave_seat(); }
    SeatScope(const SeatScope&) = delete;
    SeatScope& operator=(const SeatScope&) = delete;
private:
    Session& session_;
    bool entered_;
};

// The window's own document, selection and camera inside a client's scope: what draws the person's view.
class WindowScope {
public:
    explicit WindowScope(Session& session) : session_(session), away_(session.seat_) { if (away_ != nullptr) session_.leave_seat(); }
    ~WindowScope() { if (away_ != nullptr) session_.enter_seat(*away_, true); }
    WindowScope(const WindowScope&) = delete;
    WindowScope& operator=(const WindowScope&) = delete;
private:
    Session& session_;
    Seat* away_;
};

// The subject stands as the selection in its own scene, for what the locked Inspector shows and runs; then the window's again, or what a
// command inside chose. Without a subject, or inside another scope, nothing changes.
class InspectorScope {
public:
    InspectorScope(Session& session, std::shared_ptr<const InspectorSubject> subject);
    ~InspectorScope();
    InspectorScope(const InspectorScope&) = delete;
    InspectorScope& operator=(const InspectorScope&) = delete;
    [[nodiscard]] bool holds() const noexcept { return holds_; }  // false: its scene is closed, or Play runs another one
    [[nodiscard]] bool elsewhere() const noexcept { return put_.document != window_.document; }
    [[nodiscard]] const std::shared_ptr<const InspectorSubject>& subject() const noexcept JAGE_LIFETIMEBOUND { return subject_; }
    [[nodiscard]] const SelectionMark& window() const noexcept JAGE_LIFETIMEBOUND { return window_; }
    [[nodiscard]] const std::string& document() const noexcept JAGE_LIFETIMEBOUND { return put_.document; }
private:
    Session& session_;
    std::shared_ptr<const InspectorSubject> subject_;
    bool holds_ = true;
    SelectionMark window_, put_;
    Camera camera_;
    std::string material_, volume_;
    std::vector<std::string> materials_;
};

// The folder of the editor's own logs, editor.log and editor-prev.log.
[[nodiscard]] std::string editor_log_folder();
// The session the CLI and the MCP server share in one process; every command calls shutdown() before it returns.
[[nodiscard]] Session& global_session();

// Only an executable named by the program that started the editor can be opened from File.
[[nodiscard]] std::string launcher_program();
[[nodiscard]] bool editor_persons_run(std::span<const std::string_view> editor_args);

// A project folder from one of the engine's templates (templates.hpp, manual 39); nothing in the folder is overwritten, and a failed call leaves it as it was.
// A given name is letters, digits and underscores; an empty one takes the folder's name through scripting::code_name.
using NewProjectStep = std::function<bool(std::string_view step, std::uint64_t done, std::uint64_t total)>;
bool new_project(std::string_view folder, std::string_view name, std::string_view template_name, std::string& error, bool framework = false);
bool new_project(std::string_view folder, std::string_view name, std::string_view template_name, std::string& error,
                 const NewProjectStep& on_step, bool framework = false);  // `on_step` false: cancelled, the folder stays as it was
// A template id names a folder of share/jage/templates: lower-case letters, digits, '-' and '_', a letter or digit first, at most 64; nothing a path could misread.
[[nodiscard]] bool valid_template_id(std::string_view id);
// The scene view's camera a template's descriptor (share/jage/templates/<id>/template.json, member editor_camera) gives a project's first open; yaw and pitch
// are written in degrees and come back in radians, a member it leaves out keeps the value `out` holds, as the whole camera does for a template without one. False with the reason for an unknown id.
[[nodiscard]] bool template_camera(std::string_view id, Camera& out, std::string& error);

// A command that starts an operation returns {"operation": <id>} at once, or with `wait` its result as operation.wait does; a session without
// a frame loop (jage edit) always waits (manual 14, "Operations"). `ended` runs once it ended, as Session::after_operation runs it.
[[nodiscard]] CommandResult start_operation(Session& s, const platform::OperationDesc& desc, bool wait, Session::OperationEnded ended = {}, const platform::OperationStop& stop = {});
// One operation as operation.list and operation.wait print it.
[[nodiscard]] core::json::Value operation_json(const platform::OperationState& o);

}  // namespace jage::editor
