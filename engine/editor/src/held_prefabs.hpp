#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/prefab.hpp"

namespace jage::assets::detail { struct ImportWait; }

namespace jage::editor {

// The prefab documents of a window's session (manual 14, "Prefabs in memory"), from the open of its project to the close.
struct HeldPrefabs {
    scene::PrefabCache cache;
    std::set<std::string, std::less<>> edited;  // closed with changes nobody saved: their files are read whatever they hold
    std::set<std::string, std::less<>> ahead;   // asked for before their first use
    bool asked = false, follow = false, reading = false;
    bool moved = false;  // one was put here while the job read
    std::map<std::string, std::uint64_t, std::less<>> stamps;  // of their files as the last look found them; the job's alone
    std::int64_t looked_ns = platform::monotonic_ns();         // when the last look by the clock began
};

// The prefabs an edit or a view expands: in a window the ones its session holds, without one the files as they are now.
struct PrefabsNow {
    explicit PrefabsNow(Session& s) : cache(s.in_window() ? s.held_prefabs() : own), load(s.prefab_loader(cache)) {}
    PrefabsNow(const PrefabsNow&) = delete;
    PrefabsNow& operator=(const PrefabsNow&) = delete;
    scene::PrefabCache own;
    scene::PrefabCache& cache;
    const scene::PrefabLoader load;
};

// The part of a plan that writes prefabs' files, for FilePlan::with; null for a plan that writes none and without a window.
[[nodiscard]] std::shared_ptr<FileParticipant> prefab_files_step(Session& s, const FilePlan& plan);

// A command of a window that is to answer with what a job reads first: nobody goes on with its result at once.
[[nodiscard]] bool may_wait(const Session& s);
// The command runs again on the active scene once `ready` says so, asked every frame; this answers it then.
[[nodiscard]] CommandResult run_when(Session& s, std::string_view command, const CommandArgs& a, std::function<bool(Session&)> ready);

[[nodiscard]] CommandResult after_import(Session& s, const CommandArgs& a, const assets::detail::ImportWait& imports);

// A command that waits for the files of the step before it; the next value of the same drag takes the place of the one that waits.
struct Session::WaitingTurn {
    std::string command;
    std::shared_ptr<core::json::Value> params;
    struct Wait;
    std::weak_ptr<Wait> wait;
    [[nodiscard]] CommandResult answer() const;
    CallerMarks caller;
    bool runs = false;
    std::string ended;  // why it does not run any more
};
[[nodiscard]] std::shared_ptr<Session::WaitingTurn> last_waiting(Session& s, std::string_view command, std::size_t* count = nullptr, const CallerMarks* caller = nullptr);
// The command runs again once no step's files change.
[[nodiscard]] CommandResult in_turn(Session& s, std::string_view command, const CommandArgs& a);

// The open documents whose files a command wrote are read again, one after another, before it answers; `refused` holds those that stay and why.
using ReloadsRefused = std::map<std::string, std::string>;
[[nodiscard]] CommandResult reloaded_first(Session& s, std::string_view command, const CommandArgs& a, std::vector<std::string> names, std::function<CommandResult(Session&, const ReloadsRefused& refused)> rest);

// Before a command places prefabs nobody has read yet: a window reads them on a job and runs the command again at its end, which this answers.
// Nothing where the command goes on at once.
[[nodiscard]] std::optional<CommandResult> prefabs_first(Session& s, std::string_view command, const CommandArgs& a, const std::vector<std::string>& paths);
// Before a command changes closed documents: a window reads them on jobs, opens each and runs the command again. Nothing where it goes on at once.
[[nodiscard]] std::optional<CommandResult> documents_first(Session& s, std::string_view command, const CommandArgs& a, std::vector<std::string> names);

}  // namespace jage::editor
