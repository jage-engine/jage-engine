#pragma once
// The rule on the processes an MCP call starts and on a jage started by one (manual 04, "Children of an MCP call").
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace jage::core {
struct Command;
}

namespace jage::platform {

enum class PathForm : std::uint8_t;
enum class ProgramClass : std::uint8_t;

// The variable a child of an MCP call carries: the folders it may reach, as JSON {"folders": [...], "read": [...], "no_code": true, "game": "...", "game_folders": [...]}.
inline constexpr std::string_view kConfineVariable = "JAGE_CONFINE";

// The folders an MCP call and its children may write and those they may only read, absolute; `no_code` keeps project code from loading.
struct Confinement {
    std::vector<std::string> folders;
    std::vector<std::string> read;
    bool no_code = false;
    std::optional<std::string> game = {};  // the one name the game's folders have for as long as the server lives; empty: no game folders
    std::vector<std::string> game_folders = {};  // they: open to the play alone (CallMarks::of_play, process_plays), never to a command, and without their annotations/
};

class EngineRootAccess;
namespace detail {
struct ConfinementNode;
}

// While one lives on a thread, the files that thread opens, the threads (Work) and jobs it starts and its processes are held to `given`,
// narrowed to the confinement this thread or process already holds.
class ConfinementScope {
public:
    explicit ConfinementScope(Confinement given);
    ~ConfinementScope();
    ConfinementScope(const ConfinementScope&) = delete;
    ConfinementScope& operator=(const ConfinementScope&) = delete;

private:
    std::shared_ptr<const detail::ConfinementNode> held_;
    const std::shared_ptr<const detail::ConfinementNode>* outer_;
};

// What an MCP call marks its thread with, its McpCallScope and confinement, kept for the work it leaves to a callback, a job, a thread or a later
// frame; false when the thread serves no call. The marks of this process (JAGE_MCP_CALLER, JAGE_CONFINE) hold on every thread and are no part of it.
class CallMarks {
public:
    [[nodiscard]] static CallMarks current() noexcept;
    // The same call for the play it runs, whose files are the game's folders too; stable: twice of one call are equal.
    [[nodiscard]] CallMarks of_play() const;
    [[nodiscard]] explicit operator bool() const noexcept { return calls_ != 0 || confinement_ != nullptr; }
    [[nodiscard]] bool operator==(const CallMarks&) const noexcept = default;

private:
    friend class CallMarksScope;
    std::shared_ptr<const detail::ConfinementNode> confinement_;
    int calls_ = 0;
};
// While one lives, its thread carries `marks` and nothing else: work runs as the one who started it, also a person's inside an MCP call.
class CallMarksScope {
public:
    explicit CallMarksScope(CallMarks marks) noexcept;
    ~CallMarksScope();
    CallMarksScope(const CallMarksScope&) = delete;
    CallMarksScope& operator=(const CallMarksScope&) = delete;

private:
    CallMarks marks_;
    const std::shared_ptr<const detail::ConfinementNode>* outer_;
    const EngineRootAccess* outer_engine_;
    int outer_calls_;
};

// The engine's own folders outside a project (manual 04, "Engine folders under a confinement").
enum class EngineRoot : std::uint8_t {
    Derived, ShaderCache, Pipelines, NativeCache, CodeCache, Verified, Loading, Content, CacheServerConfig, CacheToken,
    Preferences, NativeWork, AndroidKeystore, ReleaseKeys, Toolchain, System, Platform, GitMirror, DebugChannel, Packages, EditorState,
    FeedMemory, Engine, Crashes, McpTexts, MetalCache,
};

struct EngineFolderOnly {};  // the guard holds only when the folder lies in the engine's own cache or data folder of the user

struct EveryFolder {};  // looking and reading anywhere, for a search along the starter's own variables

// This thread may reach the engine's folder `folder` while one lives. It encloses only calls on paths the engine made itself, never one from
// an argument or a document; a job or a thread does not take it along. An empty folder admits nothing.
class EngineRootAccess {
public:
    EngineRootAccess(EngineRoot root, std::string_view folder, bool write = true);
    EngineRootAccess(EngineRoot root, std::string_view folder, EngineFolderOnly);
    EngineRootAccess(EngineRoot root, EveryFolder);
    ~EngineRootAccess();
    EngineRootAccess(const EngineRootAccess&) = delete;
    EngineRootAccess& operator=(const EngineRootAccess&) = delete;
    [[nodiscard]] EngineRoot root() const noexcept { return root_; }

private:
    friend struct detail::ConfinementNode;
    EngineRoot root_;
    bool write_;
    bool active_;
    bool everywhere_ = false;
    std::string folder_;
    const EngineRootAccess* outer_;
};

// Admits reading below a folder of the engine that holds nothing of the user, such as its SDK or the package store, for as long as the process runs.
// `without`: files directly in it that hold something of the user and stay refused.
void admit_engine_reads(std::string_view folder, std::initializer_list<std::string_view> without = {});

// A callable or a request handed to a Service thread with the marks of the thread that hands it over.
template <typename T>
class Carried {
public:
    Carried() = default;
    explicit Carried(T value) : value_(std::move(value)), marks_(CallMarks::current()) {}
    template <typename F>
    decltype(auto) run(F&& f) {
        const CallMarksScope as_asked(marks_);
        return std::forward<F>(f)(value_);
    }

private:
    T value_{};
    CallMarks marks_;
};

// The game folders an MCP server admits for `name`, resolved: one ordinary folder name of its own beside the engine's. False when it is none.
[[nodiscard]] bool admit_game(std::string_view name, Confinement& out);
[[nodiscard]] std::string game_folder_refusal(std::string_view name);
// The name a host gives set_application_name: the confinement's when it holds one, else the project's `product`; empty with `error` when none is admitted.
[[nodiscard]] std::string confined_game_name(std::string_view product, std::string& error);

// This thread's confinement, else this process's from JAGE_CONFINE; null when neither holds.
[[nodiscard]] const Confinement* confinement() noexcept;
[[nodiscard]] bool confined() noexcept;
// This process plays the game: its JAGE_CONFINE reaches the game's folders from here on. Without one nothing changes.
void process_plays() noexcept;
// Whether the last file call on this thread that failed did so by its confinement: such an answer is never cached.
[[nodiscard]] bool refused_by_confinement() noexcept;
// Reads JAGE_CONFINE into this process, once at its start: `confined` when it is set; false with `error` when it does not parse.
[[nodiscard]] bool adopt_confinement(bool& confined, std::string& error);
// JAGE_CONFINE's value for `given`.
[[nodiscard]] std::string confinement_value(const Confinement& given);
// The part of `inner` inside `outer`: a folder inside one of outer's, or one of outer's inside it.
[[nodiscard]] std::vector<std::string> narrowed(std::span<const std::string> inner, std::span<const std::string> outer);
// `path` (absolute) inside one of `folders`, links resolved and the folder itself included; else false with `error`. On POSIX a path with a
// backslash is inside only when it is so both as the system opens it and with the backslash read as a separator.
[[nodiscard]] bool inside_folders(std::string_view path, std::span<const std::string> folders, std::string& error);
// Whether this thread may write `path`, one the engine names itself as <project>/source: without a confinement() always, under one only inside its
// write folders, links resolved. Else false with one Warning and `error`, which names the link on the way and where it leads.
[[nodiscard]] bool confinement_admits_write(std::string_view path, std::string& error);
// The same for a read, which the read folders admit too; a refusal says nothing but `error`.
[[nodiscard]] bool confinement_admits_read(std::string_view path, std::string& error);
// Whether `path` has a segment `..` between separators of either kind.
[[nodiscard]] bool has_parent_segment(std::string_view path) noexcept;
// Whether `path` holds a backslash that is a letter of a name here: on POSIX any, on Windows none.
[[nodiscard]] bool backslash_in_name(std::string_view path) noexcept;
// Whether `text` is an address of the web: http:// or https:// in any case, then a host, with no space or control character.
[[nodiscard]] bool is_web_address(std::string_view text) noexcept;
// Checks paths from base (empty: the working folder), including undeclared arguments and the value after '='.
[[nodiscard]] std::string confined_argument_refusal(std::span<const std::string_view> args, std::span<const std::string> folders, std::string_view base = {},
                                                    const core::Command* command = nullptr);

namespace detail {
enum class FileUse : std::uint8_t { Look, LookLink, Read, Write, WriteLink };  // ...Link: on the entry itself, a link not followed
[[nodiscard]] std::string outside_text(std::string_view path);
// True, with one Warning for a read or a write, when the thread's confinement does not admit `path`; also, without a word, for a write of a job
// whose project has closed (open_folder.hpp).
[[nodiscard]] bool refused_path(std::string_view path, FileUse use);
// How often this thread has asked for a file: every look, read and write passes refused_path (tests count with it).
[[nodiscard]] std::uint64_t files_asked() noexcept;
// The same with a library's rule: under no_code only the engine's own files load.
[[nodiscard]] bool refused_library(std::string_view path, std::string& error);
// Windows looks for a library named without a folder in the working folder too, which a caller may write; not after this.
void leave_working_folder_out() noexcept;
// True with one Warning under a confinement: which program the system picks is not the engine's to say.
[[nodiscard]] bool refused_default_app(std::string_view path_or_url);
// True with one Warning when a confined thread starts a program that outlives it and is none the user's settings name.
[[nodiscard]] bool refused_detached(ProgramClass program_class, std::string_view program);
// The parts of `arg` a command could open as a file; a web address and a binding's control ("<Keyboard>/g") only where a folder can have such a name, so never on Windows.
[[nodiscard]] std::vector<std::string_view> argument_paths(std::string_view arg, PathForm form);
[[nodiscard]] std::string check_arguments(const core::Command* command, std::span<const std::string_view> args, PathForm form,
                                          const std::function<bool(std::string_view, std::string&)>& inside);
struct ChildStart {
    std::string program;
    std::string work_dir;
    std::vector<std::pair<std::string, std::string>> environment;
};
// The start under confinement() (manual 04, "Children of an MCP call"); `confined` false outside one, false and `error` when refused.
[[nodiscard]] bool confine_child(ProgramClass program_class, std::string_view program, std::string_view working_directory, std::span<const std::pair<std::string, std::string>> environment,
                                 bool& confined, ChildStart& out, std::string& error);
// While one lives on a thread, confine_child leaves starts as they are: the start it already confined runs.
class ConfinementApplied {
public:
    ConfinementApplied() noexcept;
    ~ConfinementApplied();
    ConfinementApplied(const ConfinementApplied&) = delete;
    ConfinementApplied& operator=(const ConfinementApplied&) = delete;

private:
    bool outer_;
};
// While one lives on a thread, its file calls belong to a call of this layer whose own path was checked, such as the parents of a folder it makes.
class PathChecked {
public:
    PathChecked() noexcept;
    ~PathChecked();
    PathChecked(const PathChecked&) = delete;
    PathChecked& operator=(const PathChecked&) = delete;

private:
    bool outer_;
};
}  // namespace detail

}  // namespace jage::platform
