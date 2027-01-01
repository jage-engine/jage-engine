#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/asset_references.hpp"
#include "jage/editor/file_transaction.hpp"

namespace jage::assets { struct AssetRecord; struct ManifestEntry; class Manifest; }

// The project's files as a person edits them in the Project window (manual 14, "Editing files"): each is one file transaction.
namespace jage::editor {

class Session;

// What a person does in the window: the questions in native boxes, the search and the step beside the frame. `then` hears on this thread
// whether it was done; the panel that asks lives longer than the session's work (EditorApp's end waits for it).
using AssetsDone = std::function<void(Session&, bool ok)>;
void ask_and_move(Session& s, const std::vector<std::string>& paths, const std::string& to, AssetsDone then = {});
void ask_and_rename(Session& s, const std::string& path, const std::string& name, AssetsDone then = {});
// Each beside its original, or into the folder `to`; `then` hears where the copies are.
void copy_assets(Session& s, const std::vector<std::string>& paths, const std::optional<std::string>& to, std::function<void(Session&, const std::vector<std::string>& created)> then);
void ask_and_delete(Session& s, const std::vector<std::string>& paths, AssetsDone then = {});
void ask_and_import(Session& s, const std::vector<std::string>& files, const std::string& folder);
// `then` hears a command's answer: at once, or between two frames when it comes later; never when the project goes before it.
void when_answered(Session& s, CommandResult r, std::function<void(Session&, const CommandResult&)> then);
// What a panel shows of a command that reads files: the last answer to these parameters, null while a window reads the first one beside its frames.
class HeldAnswer {
public:
    // Asks again when the parameters or `turn` changed; `changed` runs with an answer that came later.
    [[nodiscard]] const CommandResult* now(Session& s, std::string_view command, const core::json::Value& params, std::string_view turn, std::function<void()> changed) JAGE_LIFETIMEBOUND;

private:
    std::string of_, asked_;
    std::optional<CommandResult> answer_;
};

// The files and folders of assets as another program takes them (a drag out of the window), absolute; empty when one of them is no file
// on disk, as an asset of a mounted package.
[[nodiscard]] std::vector<std::string> asset_files_on_disk(Session& s, const std::vector<std::string>& paths);

// A model and the files it names, as steps of a plan. `clash`: files of its folder that hold other content and nobody said what to do.
struct ModelImport {
    std::string target;  // the model below assets/
    core::json::Array copied, missing, refused;
    std::vector<std::string> clash;
    std::vector<std::string> sources;  // the files outside it brings along, normalized
};
enum class OnClash : std::uint8_t { Refuse, Replace, Number };
// `taken`: the targets other files of the same plan have, folded; the model's own are added. Any thread may call it; `warnings` are the caller's to log.
[[nodiscard]] bool plan_model_import(Session& s, const std::string& file, const std::string& folder, OnClash on_clash, std::set<std::string>& taken, FilePlan& plan, ModelImport& out,
                                     std::vector<std::string>& warnings, std::string& error);

// The database follows files a step wrote or removed: a scan when there is no watcher or `now`, then the manifest is saved.
[[nodiscard]] bool settle_assets(Session& s, bool now, std::string& error);
// The same from any thread, without telling the window. `only`: the files and folders below assets/ the step touched, all a window looks
// at; empty: every one. The lock a frame waits for is held for the pass alone. Without `save` nothing is written.
[[nodiscard]] bool settle_files(Session& s, bool now, std::string& error, const std::vector<std::string>& only = {}, bool save = true);
// The database knows files a command wrote or removed on this thread, or whose import settings it changed, when this returns. In a window it
// looks at `paths` alone, their imports run on jobs unless `imported` waits for them, and the index is written beside the frames.
[[nodiscard]] bool take_in(Session& s, const std::vector<std::string>& paths, std::string& error, bool imported = false);
[[nodiscard]] bool importing(Session& s, const std::vector<std::string>& paths);
// The answer of a command that gave listed sources new import settings, which import again: in a window their bytes are read on a job, and
// a client hears the answer once the imports are over, with what `then` fills in from them.
[[nodiscard]] CommandResult import_again(Session& s, std::vector<std::string> paths, CommandResult r, std::function<void(Session&, CommandResult&)> then = {});
// Whether a sprite field takes this ordinary picture, which makes it a sprite (manual 46, "Own pictures on a sprite field").
[[nodiscard]] bool becomes_sprite(const assets::AssetRecord& record, const assets::Manifest* manifest);
// Runs `set`, which writes `given` (asset ids, in lists of any depth) into sprite fields; the ordinary pictures among them become sprites in its undo step.
[[nodiscard]] CommandResult set_with_sprites(Session& s, const core::json::Value& given, const std::function<CommandResult()>& set, std::string_view undo_companion = "the field");

// The database follows files a step brings, for FilePlan::with, once the plan holds all its steps: an undo takes their entries along, a redo gives them back.
[[nodiscard]] std::shared_ptr<FileParticipant> scanned_state(Session& s, const FilePlan& plan);
// `made`: the entries the new files get, when the step names their ids
[[nodiscard]] std::shared_ptr<FileParticipant> scanned_state(Session& s, const FilePlan& plan, std::vector<assets::ManifestEntry> made);

// Who names the ids a file shares with another one, before one of the two gets a new id (command asset.new_id).
struct SharedIdUsers {
    struct Document { std::string path; std::vector<std::string> uses; };  // below the project as asset.users names it; the files its ids reach while it keeps them
    std::vector<std::string> keeps;  // the files that keep the old id
    std::vector<Document> documents;
    std::vector<UncheckedFile> unchecked;
    std::string error;  // why there is no answer
};
// For the file at `path` below assets/, beside the frame of a window; `then` hears it on this thread.
void find_shared_id_users(Session& s, const std::string& path, std::function<void(Session&, const SharedIdUsers&)> then);
// Files and folders of assets go in the caller's step: a copy is kept for the undo, the system's trash gets them, their entries leave the
// manifest and an undo brings them back with their ids. It holds scanned_state's part too.
void plan_delete(Session& s, const std::vector<std::string>& paths, FilePlan& plan);
// The manifest after steps an earlier session left half way: it may have followed files that are back now.
void entries_recovered(Session& s, const std::vector<FileTransaction::Recovered>& recovered);

}  // namespace jage::editor
