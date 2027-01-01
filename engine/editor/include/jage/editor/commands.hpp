#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/command.hpp"
#include "jage/core/registry.hpp"
#include "jage/editor/unsaved_work.hpp"
#include "jage/platform/confine.hpp"
#include "jage/ui/shortcut.hpp"

// Editor commands: named actions with title, category, shortcut and a JSON-in JSON-out handler, registered statically.
namespace jage::platform {
class ResolvedRoot;
}

namespace jage::core {
struct Command;
}

namespace jage::scene {
struct Command;
struct Result;
class Document;
}

namespace jage::editor {

class FilePlan;
class Session;

struct CommandArgs {
    core::json::Value params;  // object; absent fields take the defaults the command documents
    std::string_view command = {};  // the one Session::run is at
    [[nodiscard]] std::string str(std::string_view key, std::string_view fallback = {}) const;
    [[nodiscard]] double num(std::string_view key, double fallback = 0) const;
    [[nodiscard]] bool flag(std::string_view key, bool fallback = false) const;
    [[nodiscard]] const core::json::Value* get(std::string_view key) const JAGE_LIFETIMEBOUND;
    [[nodiscard]] bool whole(std::string_view key, std::uint64_t fallback, std::uint64_t min, std::uint64_t max, std::uint64_t& out, std::string& error) const;
};
constexpr std::uint64_t kMaxWholeArg = std::uint64_t{1} << 53;

struct CommandResult;

// The part of a command that answers later. It holds its function while that runs: the answer it fills may be the result that carries it.
class LaterAnswer {
public:
    using Fn = std::function<bool(Session&, CommandResult&)>;
    LaterAnswer() = default;
    LaterAnswer(std::nullptr_t) {}
    template <class F> requires(!std::is_same_v<std::remove_cvref_t<F>, LaterAnswer> && std::is_constructible_v<Fn, F>)
    LaterAnswer(F&& f) {
        if (Fn fn(std::forward<F>(f)); fn) fn_ = std::make_shared<const Fn>(std::move(fn));
    }
    bool operator()(Session& s, CommandResult& out) const {
        const std::shared_ptr<const Fn> held = fn_;
        return (*held)(s, out);
    }
    explicit operator bool() const noexcept { return fn_ != nullptr; }
    friend bool operator==(const LaterAnswer& a, std::nullptr_t) noexcept { return a.fn_ == nullptr; }
private:
    std::shared_ptr<const Fn> fn_;
};

struct CommandResult {
    bool ok = true;
    std::string error;            // named reason when ok is false
    core::json::Value value;      // the command's result (object)
    core::json::Value resolved;   // the params with every assigned id filled in: what the command log records (null: the params as given)
    // set with a frame loop when the answer comes later: a caller that can wait asks between frames until it fills the answer and returns true
    LaterAnswer later;
    bool made = false;     // with `later`: the edit itself is made and logged, only its answer comes later
    bool unlogged = false;  // of a part that answered later: whoever runs it puts it into the command log
    bool refused = false;  // its reason is in the console already: a check of the arguments refused it before it ran, or its later answer told it
    bool no_step = false;  // it changed nothing that a replay of the command log would do again
    static CommandResult refusal(std::string reason) { CommandResult r = fail(std::move(reason)); r.refused = true; return r; }
    static CommandResult fail(std::string reason) { CommandResult r; r.ok = false; r.error = std::move(reason); return r; }
    static CommandResult success(core::json::Value v = core::json::Value(core::json::Object{})) { CommandResult r; r.value = std::move(v); return r; }
};

struct SaveRequest;
struct SaveResult;
// Runs a save: beside the frame in a window, where a client's call is answered at its end and a person's goes on at once.
[[nodiscard]] CommandResult save_command(Session& s, SaveRequest request, std::function<core::json::Value(Session&, const SaveResult&)> value);
// Saves `request`, with `assets` the asset manifest too, then `rest`: beside the frames of a window, where the answer comes later unless nothing was to write.
// A save that is refused or fails is the command's failure, and `rest` does not run.
[[nodiscard]] CommandResult saved_first(Session& s, std::string_view command, const CommandArgs& a, SaveRequest request, bool assets, std::function<CommandResult(Session&)> rest);
// `look` works on files, beside the frames of a window under `title`, then `rest`; a cancelled look is the command's failure. It waits for another step's files as files_first does.
[[nodiscard]] CommandResult looked_first(Session& s, std::string_view command, const CommandArgs& a, std::string title, std::function<void()> look, std::function<CommandResult(Session&)> rest);
// Changes a command's files as one step, with what `make` finds to change in the active scene once they are in place, then `rest`, which hears how it went.
// In a window all of it goes beside the frames; while another step's files change the whole command waits and runs again after them, of a drag (`merge`) the newest value alone.
[[nodiscard]] CommandResult files_first(Session& s, std::string_view command, const CommandArgs& a, FilePlan plan, std::function<CommandResult(Session&, const scene::Result&)> rest,
                                        std::function<std::optional<scene::Command>(const scene::Document&)> make = nullptr);
// An undo or redo with the files of its step, then `rest`, which hears how it went; in a window the files go back beside the frames, and of a held key two presses wait at most.
[[nodiscard]] CommandResult turned_first(Session& s, std::string_view command, const CommandArgs& a, bool redo, std::function<CommandResult(Session&, const scene::Result&)> rest);
// The same for a check that only reads and holds no file step back: the tools of a build, the devices, what is on a disk.
[[nodiscard]] CommandResult checked_first(Session& s, std::string_view command, const CommandArgs& a, std::string title, std::function<void()> check, std::function<CommandResult(Session&)> rest);
// The same for a command whose whole answer is work on files, touching nothing of the session: `work` makes it, `then` goes on from it on the window's thread.
[[nodiscard]] CommandResult answer_beside(Session& s, const CommandArgs& a, std::string title, std::function<CommandResult()> work,
                                          std::function<CommandResult(Session&, CommandResult)> then = {});
// A command made of others: `step` runs until it answers, in a window once a frame with everything it runs beside the frames. The command log takes the command, or its parts when it is none that records.
[[nodiscard]] CommandResult in_steps(Session& s, const CommandArgs& a, std::function<std::optional<CommandResult>(Session&)> step);
// One of those parts: runs the command the first time, then hears its answer; nothing while that is not there.
struct CommandPart {
    CommandResult asked;
    bool runs = false;
    [[nodiscard]] std::optional<CommandResult> run(Session& s, std::string_view command, const core::json::Value& params);
};
// saved_first for what is unsaved where a command closes something: asked about, then saved or given up, and once more for an edit made meanwhile.
// GivesUp::Rest: `rest` can still fail, and calls discard_unsaved itself when the answer is Discard.
enum class GivesUp : std::uint8_t { First, Rest };
[[nodiscard]] CommandResult settled_first(Session& s, std::string_view command, const CommandArgs& a, UnsavedScope scope, std::string scene, Closing closing, GivesUp gives_up,
                                          std::function<CommandResult(Session&, const Closing&)> rest);

struct CommandParam {
    std::string_view name, type /* string, number, integer, bool, object, array */, doc;
    bool required = false;
    bool names_id = false;  // the value is an id or a key that may start with '/', never a path: the checks on an MCP caller's paths leave it out
    bool single_precision = false;  // a C# float
};

using EditorCommandFn = CommandResult (*)(Session&, const CommandArgs&);

struct UndoAnswer {
    bool undone = false;
    std::string_view note;  // what comes back or why there is no undo
};

struct EditorCommand {
    std::string_view name;        // "scene.save", "entity.create"
    std::string_view title;       // "Save Scene"
    std::string_view category;    // "File", "Edit", "Entity", "View", "Play", "Session", "Script", "Tools", "Window", "Help"
    std::string_view shortcut;    // "Ctrl+S" (Cmd on macOS), "" for none
    std::string_view doc;
    std::span<const CommandParam> params;
    EditorCommandFn fn;
    bool needs_project = true;
    bool needs_scene = false;
    bool records = true;          // false for queries and view commands that the command log skips
    core::CodeUse code = core::CodeUse::Unstated;  // Unstated: the registry refuses the command
    std::optional<UndoAnswer> undo = {};
    bool extension = false;
};

extern core::Registry<EditorCommand> editor_command_registry;

[[nodiscard]] std::span<const EditorCommand> editor_commands() noexcept;  // sorted by name
[[nodiscard]] const EditorCommand* find_editor_command(std::string_view name) noexcept;
// Includes the project's commands. Views expire with the unit or a change to the enabled commands.
[[nodiscard]] std::span<const EditorCommand> editor_commands(const Session& s) noexcept;
[[nodiscard]] const EditorCommand* find_editor_command(const Session& s, std::string_view name) noexcept;
// Why `params` is refused: each name in it that is not among `known`, the nearest known one, and all of them; empty when it names no other.
[[nodiscard]] std::string undeclared_params(std::string_view command, std::span<const std::string_view> known, const core::json::Value& params);
[[nodiscard]] std::string undeclared_params(const EditorCommand& command, const core::json::Value& params);

// The next state of a switch: `key` sets it, `toggle` true turns it, a call with neither keeps `now` and only reads (manual 14, "Calls that only read").
[[nodiscard]] bool asked_state(const CommandArgs& a, std::string_view key, bool now, bool& next, std::string& error);
// The params of a person's choice in a menu, the palette, a button or by shortcut: a command with a `toggle` gets it when they set no state, component.add its `fit`.
[[nodiscard]] core::json::Value person_params(std::string_view command, const core::json::Value& params);

// A path a command resolves below a project folder: not absolute, no drive letter, no `~`, no segment of only dots and spaces with two dots or more.
[[nodiscard]] bool stays_below(std::string_view relative) noexcept;
// A path a command takes relative to the project, checked by the project's ResolvedRoot: an absolute path, a '..' that climbs out and a link
// that leads out are refused, naming `key` and the value (manual 14, "Paths a command takes").
[[nodiscard]] bool project_path(const Session& s, std::string_view key, std::string_view relative, std::string& full, std::string& error);
// The same below the project's assets/ (assets::project_file).
[[nodiscard]] bool assets_path(const Session& s, std::string_view key, std::string_view relative, std::string& full, std::string& error);
// project_path, then the write through folder handles from the project root; `full` names the file.
[[nodiscard]] bool write_project_path(const Session& s, std::string_view key, std::string_view relative, std::span<const std::uint8_t> data, std::string& full, std::string& error, bool make_folders = false);
[[nodiscard]] bool write_project_text(const Session& s, std::string_view key, std::string_view relative, std::string_view text, std::string& full, std::string& error, bool make_folders = false);
// An output a command writes: an absolute path as given (under an MCP call through caller_path), a relative one through project_path.
[[nodiscard]] bool project_file(const Session& s, std::string_view value, std::string& file, std::string& error);
// write_project_output's checks now, its write from any thread; empty with `error` when refused.
[[nodiscard]] std::function<bool(std::span<const std::uint8_t> data, std::string& file, std::string& error)> project_output_writer(const Session& s, std::string_view value, std::string& error, bool make_folders = false);
// Writes `data` to project_file's file: an absolute path as given (under an MCP call through the folder handles of the root it lies in),
// a relative one through write_project_path; `file` names it.
[[nodiscard]] bool write_project_output(const Session& s, std::string_view value, std::span<const std::uint8_t> data, std::string& file, std::string& error, bool make_folders = false);

// The folders an MCP server's callers reach besides the open project (manual 14, "What an MCP caller reaches"): its start project and --allow folders
// for reads and writes, its --allow-read folders and the engine's own docs and templates for reads.
struct McpRoots {
    std::vector<std::shared_ptr<const platform::ResolvedRoot>> write;
    std::vector<std::shared_ptr<const platform::ResolvedRoot>> read;
    bool attached = false;  // a client of an open editor: its cli.* tools run in the open project, not in the editor's working folder
    bool no_code = false;  // the starter's --no-code: a command that runs project code is refused
    platform::Confinement game;  // the start project's name and the folders its game writes
};
// While one lives on a thread, the MCP call that thread serves reaches `roots` besides the open project.
class McpRootsScope {
public:
    explicit McpRootsScope(const McpRoots* roots) noexcept;
    ~McpRootsScope();
    McpRootsScope(const McpRootsScope&) = delete;
    McpRootsScope& operator=(const McpRootsScope&) = delete;

private:
    const McpRoots* outer_;
};
[[nodiscard]] const McpRoots* mcp_roots() noexcept;
// Whom this thread serves, kept for what a command leaves to a finish callback, an ended operation or a later frame: an MCP call's marks and
// roots, or none for a person (false).
class CallerMarks {
public:
    [[nodiscard]] static CallerMarks current();
    [[nodiscard]] CallerMarks of_play() const;  // the same caller for the play it runs, which alone reaches the game's folders
    [[nodiscard]] explicit operator bool() const noexcept { return static_cast<bool>(call_); }
    [[nodiscard]] bool same_call(const CallerMarks& o) const noexcept { return call_ == o.call_; }

private:
    friend class CallerMarksScope;
    platform::CallMarks call_;
    std::shared_ptr<const McpRoots> roots_;
};
// While one lives, its thread serves the caller of `marks` and no other: a person's callback too, where an MCP call happens to run it.
class CallerMarksScope {
public:
    explicit CallerMarksScope(const CallerMarks& marks) noexcept : roots_(marks.roots_), call_(marks.call_), reach_(roots_.get()) {}

private:
    std::shared_ptr<const McpRoots> roots_;
    platform::CallMarksScope call_;
    McpRootsScope reach_;
};
// While one lives, its thread serves the caller of what it shows or steps (a play, an open world, a preview), unless it serves a call already.
// With `playing` that call serves the play: what it steps or ends writes the game's folders.
class StateMarksScope {
public:
    explicit StateMarksScope(const CallerMarks& state, bool playing = false) {
        if (!platform::CallMarks::current()) { if (state) held_.emplace(state); }
        else if (playing) held_.emplace(CallerMarks::current().of_play());
    }
    void end() { held_.reset(); }

private:
    std::optional<CallerMarksScope> held_;
};
enum class Reach : std::uint8_t { Read, Write };
// A path a command takes anywhere for a typed caller, as given; under an MCP call (mcp_call()) a relative one through project_path and an
// absolute one inside the open project or a root of the server for `reach`, else refused naming `key` and the value, emitted once.
[[nodiscard]] bool caller_path(const Session& s, std::string_view key, std::string_view value, Reach reach, std::string& full, std::string& error);
// A program a command starts and its caller names: as given for a typed caller, under an MCP call only one in a folder the server may read and not write.
[[nodiscard]] bool caller_program(const Session& s, std::string_view key, std::string_view value, std::string& full, std::string& error);
// Under an MCP call, the root an absolute `value` lies in for a write (the open project, else a write root of the server) and the part
// below it, refused as caller_path refuses.
[[nodiscard]] bool mcp_write_target(const Session& s, std::string_view key, std::string_view value, std::shared_ptr<const platform::ResolvedRoot>& root,
                                    std::string& relative, std::string& error);
// Under an MCP call of a server started with --no-code, why `tool` (an editor command or cli.<command>) is refused: it runs project code.
[[nodiscard]] std::string mcp_code_refusal(std::string_view tool);
// The same for an open tool whose arguments would start project code: `what` says what they do.
[[nodiscard]] std::string mcp_code_refusal(std::string_view tool, std::string_view what);
// Why `tool` may not leave the paused play running for this caller; empty when it stays paused, runs already or project code is open.
[[nodiscard]] std::string resume_refusal(const Session& s, std::string_view tool, bool paused);
// Under an MCP call, why the arguments of tool `tool` are refused before it runs: an absolute path outside the folders above, a '..'
// segment in a path; empty when they are not.
[[nodiscard]] std::string mcp_argument_refusal(const Session& s, std::string_view tool, const core::json::Value& args);
// Under an MCP call, why cli.<command> with `args` is refused: edit, editor and mcp; --sdk and --jdk; a path or the folder it runs in
// (the working folder, or `project` of an attached editor's client) outside the project and the --allow folders; empty when it runs.
[[nodiscard]] std::string mcp_cli_refusal(const Session& s, const core::Command& command, std::span<const std::string_view> args, const std::string* project = nullptr);
// cli.<command> with `parts` for the caller this thread serves: under an MCP call mcp_cli_refusal first, then an attached client's as a child
// jage in the open project; else in this process. `refused`: `error` says why and nothing ran; `value` holds exit_code and the output.
struct CliRun {
    bool refused = false;
    std::string error;
    int code = 0;
    core::json::Object value;
};
[[nodiscard]] CliRun run_cli_tool(const Session& s, const core::Command& command, std::vector<std::string> parts);
// What a command printed as the member `key` of an MCP answer: valid UTF-8, no secret of the environment or of a `named` variable in it, over 64 KiB
// its start, its end and the file of this user's alone that holds it whole (manual 14, "The answer of a cli.* tool"). Nothing for an empty text.
void add_mcp_text(core::json::Object& value, std::string_view key, std::string_view command, std::string printed, std::span<const std::string> named = {});
// An exporter option that names a tool folder (sdk, jdk): refused under an MCP call, which takes the platform module's or the environment's.
[[nodiscard]] bool exporter_tool_folder(std::string_view option) noexcept;
// The folders the processes of an MCP call may write (the open project and the write roots) and only read (the read roots).
[[nodiscard]] platform::Confinement mcp_child_confinement(const Session& s);

// Shortcuts are the UI toolkit's (jage/ui/shortcut.hpp): the editor's and every program's on ui::WindowHost read them alike.
using ui::Shortcut;
using ui::parse_shortcut;
using ui::shortcut_text;

// Palette search: fuzzy match on title, name and category, ranked, `limit` results: the title the query names, the category (a menu) it names,
// the titles that begin with it, then the others.
constexpr int kPaletteCategory = 1 << 20;
[[nodiscard]] int palette_score(std::string_view query, std::string_view title, std::string_view name, std::string_view category);
struct PaletteHit { const EditorCommand* command; int score; };
[[nodiscard]] std::vector<PaletteHit> palette_search(const Session& s, std::string_view query, std::size_t limit = 20);
[[nodiscard]] std::vector<PaletteHit> palette_search(std::string_view query, std::size_t limit = 20);

}  // namespace jage::editor

// Modules can supply an UndoAnswer after the code use (None or Runs).
#define JAGE_EDITOR_COMMAND(name, title, category, shortcut, doc, params, fn, needs_project, needs_scene, records, code_use, ...) \
    JAGE_REGISTER(::jage::editor::editor_command_registry, ::jage::editor::EditorCommand{name, title, category, shortcut, doc, params, fn, needs_project, needs_scene, records, ::jage::core::CodeUse::code_use, __VA_ARGS__})
